// SPDX-License-Identifier: MIT
// mbeipu_camd.mm — Root daemon for Huawei MateBook E 2023 Intel IPU6EP Camera Stack (Phase 3).
//  - Connects to MbeIpu6Cam.kext (v0.4.0) via IOUserClient & zero-copy IOConnectMapMemory
//  - Authenticates ipu6ep_fw.bin once on startup
//  - Runs real-time Metal 2 Compute Shader SoftISP (Malvar-He-Cutler 5x5 Debayer + BLC +
//    smooth Gray-World AWB + 3x3 CCM + sRGB + BT.709 NV12 720p/1080p) with CPU fallback
//  - Runs closed-loop AE/AGC updating sensor exposure & gain live over I2C
//  - Serves NV12 frames over /var/run/mbeipu_camd.sock to CMIOExtension & MbeIpu6Camera.app
//  - Automatically powers down sensor, privacy LED & ISYS when no clients are streaming!

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <vector>

#include "MbeIpu6UserClient.h"
#include "MbeIpuCamProto.h"

namespace {

static std::atomic<bool> gRunning{true};

static void onSignal(int) {
	gRunning.store(false);
}

static uint64_t hostTimeNs() {
	static mach_timebase_info_data_t tb = {0, 0};
	if (tb.denom == 0) mach_timebase_info(&tb);
	return (mach_absolute_time() * tb.numer) / tb.denom;
}

static inline float clampf(float v, float lo, float hi) {
	return (v < lo) ? lo : ((v > hi) ? hi : v);
}

// ---- Embedded Metal 2 Compute Shader Source (compiled at runtime via MTLDevice) ----
static const char *kMetalSoftIspSource = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct IspParams {
    uint  srcWidth;
    uint  srcHeight;
    uint  srcStrideU16; // stride in uint16_t units
    uint  bayerOrder;   // 0=RGGB, 1=GRBG, 2=GBRG, 3=BGGR
    uint  outWidth;
    uint  outHeight;
    float cropX;
    float cropY;
    float cropW;
    float cropH;
    float blackLevel;   // in 0..1023 space (e.g. 64.0)
    float gainR;
    float gainG;
    float gainB;
    float digitalGain;  // subtle fine exposure trim
    uint  mirrorX;
};

struct IspStats {
    atomic_uint sumR;
    atomic_uint sumG;
    atomic_uint sumB;
    atomic_uint cntR;
    atomic_uint cntG;
    atomic_uint cntB;
    atomic_uint sumLuma;
    atomic_uint cntLuma;
    atomic_uint clipCnt;
};

inline uint bayerColor(uint order, uint x, uint y) {
    uint idx = ((y & 1u) << 1) | (x & 1u);
    // 0=R, 1=G, 2=B
    if (order == 0u) return (idx == 0u) ? 0u : ((idx == 3u) ? 2u : 1u); // RGGB
    if (order == 1u) return (idx == 1u) ? 0u : ((idx == 2u) ? 2u : 1u); // GRBG (S5K3L6)
    if (order == 2u) return (idx == 2u) ? 0u : ((idx == 1u) ? 2u : 1u); // GBRG (HI846)
    return (idx == 3u) ? 0u : ((idx == 0u) ? 2u : 1u);                  // BGGR
}

inline float sampleRaw(const device ushort *raw, int x, int y, constant IspParams &p) {
    int cx = clamp(x, 0, int(p.srcWidth) - 1);
    int cy = clamp(y, 0, int(p.srcHeight) - 1);
    float v = float(raw[uint(cy) * p.srcStrideU16 + uint(cx)]) - p.blackLevel;
    return max(v, 0.0f) * (1.0f / (1023.0f - p.blackLevel));
}

// Kernel 1: Fast 8x8 strided stats reduction for AE/AGC + AWB
kernel void softisp_stats(
    const device ushort *raw      [[buffer(0)]],
    constant IspParams  &p        [[buffer(1)]],
    device IspStats     *stats    [[buffer(2)]],
    uint2 gid                     [[thread_position_in_grid]])
{
    uint sx = gid.x * 8u;
    uint sy = gid.y * 8u;
    if (sx >= p.srcWidth || sy >= p.srcHeight) return;

    uint rawVal = uint(raw[sy * p.srcStrideU16 + sx]);
    uint lin    = (rawVal > uint(p.blackLevel)) ? (rawVal - uint(p.blackLevel)) : 0u;
    uint c      = bayerColor(p.bayerOrder, sx, sy);

    if (c == 0u) {
        atomic_fetch_add_explicit(&stats->sumR, lin, memory_order_relaxed);
        atomic_fetch_add_explicit(&stats->cntR, 1u, memory_order_relaxed);
    } else if (c == 1u) {
        atomic_fetch_add_explicit(&stats->sumG, lin, memory_order_relaxed);
        atomic_fetch_add_explicit(&stats->cntG, 1u, memory_order_relaxed);
    } else {
        atomic_fetch_add_explicit(&stats->sumB, lin, memory_order_relaxed);
        atomic_fetch_add_explicit(&stats->cntB, 1u, memory_order_relaxed);
    }

    // Center-weighted metering (middle 60% weighted 2x for natural face/subject exposure)
    bool inCenter = (sx > p.srcWidth / 5u && sx < (p.srcWidth * 4u) / 5u &&
                     sy > p.srcHeight / 5u && sy < (p.srcHeight * 4u) / 5u);
    uint w = inCenter ? 2u : 1u;
    atomic_fetch_add_explicit(&stats->sumLuma, lin * w, memory_order_relaxed);
    atomic_fetch_add_explicit(&stats->cntLuma, w, memory_order_relaxed);
    if (rawVal >= 950u) {
        atomic_fetch_add_explicit(&stats->clipCnt, 1u, memory_order_relaxed);
    }
}

// Malvar-He-Cutler 5x5 gradient-corrected linear Debayer at integer sensor coordinates (x, y)
inline float3 debayerMHC(const device ushort *raw, int x, int y, constant IspParams &p) {
    float C  = sampleRaw(raw, x, y, p);
    float N1 = sampleRaw(raw, x, y - 1, p);
    float S1 = sampleRaw(raw, x, y + 1, p);
    float W1 = sampleRaw(raw, x - 1, y, p);
    float E1 = sampleRaw(raw, x + 1, y, p);

    float NW = sampleRaw(raw, x - 1, y - 1, p);
    float NE = sampleRaw(raw, x + 1, y - 1, p);
    float SW = sampleRaw(raw, x - 1, y + 1, p);
    float SE = sampleRaw(raw, x + 1, y + 1, p);

    float N2 = sampleRaw(raw, x, y - 2, p);
    float S2 = sampleRaw(raw, x, y + 2, p);
    float W2 = sampleRaw(raw, x - 2, y, p);
    float E2 = sampleRaw(raw, x + 2, y, p);

    uint col = bayerColor(p.bayerOrder, uint(x), uint(y));
    float r, g, b;

    if (col == 0u) {
        // R pixel
        r = C;
        g = (4.0f * C + 2.0f * (N1 + S1 + W1 + E1) - (N2 + S2 + W2 + E2)) * 0.125f;
        b = (6.0f * C + 2.0f * (NW + NE + SW + SE) - 1.5f * (N2 + S2 + W2 + E2)) * 0.125f;
    } else if (col == 2u) {
        // B pixel
        b = C;
        g = (4.0f * C + 2.0f * (N1 + S1 + W1 + E1) - (N2 + S2 + W2 + E2)) * 0.125f;
        r = (6.0f * C + 2.0f * (NW + NE + SW + SE) - 1.5f * (N2 + S2 + W2 + E2)) * 0.125f;
    } else {
        // G pixel: determine whether horizontal neighbors are R or B
        g = C;
        uint rightCol = bayerColor(p.bayerOrder, uint(x + 1), uint(y));
        float hVal = (5.0f * C + 4.0f * (W1 + E1) - (NW + NE + SW + SE + W2 + E2) + 0.5f * (N2 + S2)) * 0.125f;
        float vVal = (5.0f * C + 4.0f * (N1 + S1) - (NW + NE + SW + SE + N2 + S2) + 0.5f * (W2 + E2)) * 0.125f;
        if (rightCol == 0u) {
            r = hVal;
            b = vVal;
        } else {
            b = hVal;
            r = vVal;
        }
    }
    return max(float3(r, g, b), float3(0.0f));
}

inline float3 applyColorPipeline(float3 rgb, constant IspParams &p) {
    // 1. White balance + gentle digital gain
    rgb.r *= p.gainR * p.digitalGain;
    rgb.g *= p.gainG * p.digitalGain;
    rgb.b *= p.gainB * p.digitalGain;

    // 2. 3x3 Color Correction Matrix (calibrated for natural skin tones & clean whites)
    float3 ccm;
    ccm.r =  1.32f * rgb.r - 0.22f * rgb.g - 0.10f * rgb.b;
    ccm.g = -0.14f * rgb.r + 1.26f * rgb.g - 0.12f * rgb.b;
    ccm.b = -0.04f * rgb.r - 0.30f * rgb.g + 1.34f * rgb.b;
    ccm = clamp(ccm, 0.0f, 1.0f);

    // 3. sRGB electro-optical transfer function
    float3 low  = 12.92f * ccm;
    float3 high = 1.055f * pow(max(ccm, float3(0.00001f)), float3(1.0f / 2.4f)) - 0.055f;
    float3 srgb = select(high, low, ccm <= float3(0.0031308f));
    return clamp(srgb, 0.0f, 1.0f);
}

inline float3 evalOutRgb(const device ushort *raw, uint ox, uint oy, constant IspParams &p) {
    uint effOx = p.mirrorX ? (p.outWidth - 1u - ox) : ox;
    float fx = p.cropX + (float(effOx) + 0.5f) * (p.cropW / float(p.outWidth));
    float fy = p.cropY + (float(oy)    + 0.5f) * (p.cropH / float(p.outHeight));
    int ix = clamp(int(fx), 2, int(p.srcWidth) - 3);
    int iy = clamp(int(fy), 2, int(p.srcHeight) - 3);
    // 2-tap anti-aliased sample for crisp downscale without aliasing shimmer
    float3 c0 = debayerMHC(raw, ix, iy, p);
    float3 c1 = debayerMHC(raw, min(ix + 1, int(p.srcWidth) - 3), min(iy + 1, int(p.srcHeight) - 3), p);
    return applyColorPipeline(0.5f * (c0 + c1), p);
}

// Kernel 2: Output 2x2 pixel block directly into NV12 (BT.709 video range Y + interleaved CbCr)
kernel void softisp_debayer_nv12(
    const device ushort *raw    [[buffer(0)]],
    constant IspParams  &p      [[buffer(1)]],
    device uchar        *outY   [[buffer(2)]],
    device uchar2       *outUV  [[buffer(3)]],
    uint2 gid                   [[thread_position_in_grid]])
{
    uint ox = gid.x * 2u;
    uint oy = gid.y * 2u;
    if (ox + 1u >= p.outWidth || oy + 1u >= p.outHeight) return;

    float3 rgb00 = evalOutRgb(raw, ox,      oy,      p);
    float3 rgb10 = evalOutRgb(raw, ox + 1u, oy,      p);
    float3 rgb01 = evalOutRgb(raw, ox,      oy + 1u, p);
    float3 rgb11 = evalOutRgb(raw, ox + 1u, oy + 1u, p);

    // BT.709 video range: Y = 16 + 219*(0.2126 R + 0.7152 G + 0.0722 B)
    auto toY = [](float3 c) -> uchar {
        float y = 16.0f + 219.0f * (0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b);
        return uchar(clamp(y + 0.5f, 16.0f, 235.0f));
    };

    outY[oy * p.outWidth + ox]              = toY(rgb00);
    outY[oy * p.outWidth + (ox + 1u)]       = toY(rgb10);
    outY[(oy + 1u) * p.outWidth + ox]       = toY(rgb01);
    outY[(oy + 1u) * p.outWidth + (ox + 1u)] = toY(rgb11);

    float3 avg = 0.25f * (rgb00 + rgb10 + rgb01 + rgb11);
    float cb = 128.0f + 224.0f * (-0.1146f * avg.r - 0.3854f * avg.g + 0.5000f * avg.b);
    float cr = 128.0f + 224.0f * ( 0.5000f * avg.r - 0.4542f * avg.g - 0.0458f * avg.b);
    outUV[gid.y * (p.outWidth / 2u) + gid.x] = uchar2(
        uchar(clamp(cb + 0.5f, 16.0f, 240.0f)),
        uchar(clamp(cr + 0.5f, 16.0f, 240.0f))
    );
}
)MSL";

struct IspParamsCpu {
	uint32_t srcWidth;
	uint32_t srcHeight;
	uint32_t srcStrideU16;
	uint32_t bayerOrder;
	uint32_t outWidth;
	uint32_t outHeight;
	float    cropX;
	float    cropY;
	float    cropW;
	float    cropH;
	float    blackLevel;
	float    gainR;
	float    gainG;
	float    gainB;
	float    digitalGain;
	uint32_t mirrorX;
};

struct IspStatsCpu {
	uint32_t sumR, sumG, sumB;
	uint32_t cntR, cntG, cntB;
	uint32_t sumLuma, cntLuma, clipCnt;
};

// ---- Metal 2 SoftISP Engine (with seamless CPU fallback) ----
class SoftIspEngine {
public:
	bool init() {
		@autoreleasepool {
			fDevice = MTLCreateSystemDefaultDevice();
			if (!fDevice) {
				fprintf(stderr, "[ISP] Metal device unavailable — using CPU SoftISP fallback\n");
				return true;
			}
			fQueue = [fDevice newCommandQueue];
			NSError *err = nil;
			NSString *src = [NSString stringWithUTF8String:kMetalSoftIspSource];
			id<MTLLibrary> lib = [fDevice newLibraryWithSource:src options:nil error:&err];
			if (!lib) {
				fprintf(stderr, "[ISP] Metal shader compile failed: %s — using CPU fallback\n",
				        err ? [[err localizedDescription] UTF8String] : "unknown");
				fDevice = nil;
				fQueue  = nil;
				return true;
			}
			id<MTLFunction> fnStats = [lib newFunctionWithName:@"softisp_stats"];
			id<MTLFunction> fnDebay = [lib newFunctionWithName:@"softisp_debayer_nv12"];
			fPipeStats = [fDevice newComputePipelineStateWithFunction:fnStats error:&err];
			fPipeDebay = [fDevice newComputePipelineStateWithFunction:fnDebay error:&err];
			if (!fPipeStats || !fPipeDebay) {
				fprintf(stderr, "[ISP] Metal pipeline creation failed: %s\n",
				        err ? [[err localizedDescription] UTF8String] : "unknown");
				fDevice = nil;
				return true;
			}
			fStatsBuf = [fDevice newBufferWithLength:sizeof(IspStatsCpu)
			                                 options:MTLResourceStorageModeShared];
			fUseMetal = true;
			fprintf(stderr, "[ISP] Metal 2 SoftISP initialized on GPU: %s\n",
			        [[fDevice name] UTF8String]);
		}
		return true;
	}

	bool processFrame(const uint8_t *rawSlot, uint32_t slotBytes,
	                  const IspParamsCpu &params,
	                  uint8_t *outNv12, IspStatsCpu *outStats) {
		if (fUseMetal) {
			return processMetal(rawSlot, slotBytes, params, outNv12, outStats);
		}
		return processCpu(rawSlot, params, outNv12, outStats);
	}

private:
	bool processMetal(const uint8_t *rawSlot, uint32_t slotBytes,
	                  const IspParamsCpu &params,
	                  uint8_t *outNv12, IspStatsCpu *outStats) {
		@autoreleasepool {
			const uint32_t yBytes  = params.outWidth * params.outHeight;
			const uint32_t uvBytes = yBytes / 2u;

			// Reuse shared Metal staging buffers if sizes match
			if (!fOutYBuf || [fOutYBuf length] < yBytes) {
				fOutYBuf  = [fDevice newBufferWithLength:yBytes  options:MTLResourceStorageModeShared];
				fOutUVBuf = [fDevice newBufferWithLength:uvBytes options:MTLResourceStorageModeShared];
			}

			// Try zero-copy Metal wrapping of page-aligned IOKit DMA slot; fallback to shared copy if rejected
			id<MTLBuffer> rawBuf = nil;
			if ((reinterpret_cast<uintptr_t>(rawSlot) & 0xFFFu) == 0 && (slotBytes & 0xFFFu) == 0) {
				rawBuf = [fDevice newBufferWithBytesNoCopy:const_cast<uint8_t *>(rawSlot)
				                                    length:slotBytes
				                                   options:MTLResourceStorageModeShared
				                               deallocator:nil];
			}
			if (!rawBuf) {
				if (!fRawStagingBuf || [fRawStagingBuf length] < slotBytes) {
					fRawStagingBuf = [fDevice newBufferWithLength:slotBytes
					                                      options:MTLResourceStorageModeShared];
				}
				memcpy([fRawStagingBuf contents], rawSlot, slotBytes);
				rawBuf = fRawStagingBuf;
			}

			memset([fStatsBuf contents], 0, sizeof(IspStatsCpu));

			id<MTLCommandBuffer> cmd = [fQueue commandBuffer];

			// Pass 1: Stats reduction
			{
				id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
				[enc setComputePipelineState:fPipeStats];
				[enc setBuffer:rawBuf offset:0 atIndex:0];
				[enc setBytes:&params length:sizeof(params) atIndex:1];
				[enc setBuffer:fStatsBuf offset:0 atIndex:2];
				MTLSize grid = MTLSizeMake((params.srcWidth + 7u) / 8u, (params.srcHeight + 7u) / 8u, 1);
				MTLSize tg   = MTLSizeMake(16, 16, 1);
				[enc dispatchThreads:grid threadsPerThreadgroup:tg];
				[enc endEncoding];
			}

			// Pass 2: Malvar-He-Cutler 5x5 Debayer + CCM + sRGB + BT.709 NV12
			{
				id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
				[enc setComputePipelineState:fPipeDebay];
				[enc setBuffer:rawBuf offset:0 atIndex:0];
				[enc setBytes:&params length:sizeof(params) atIndex:1];
				[enc setBuffer:fOutYBuf offset:0 atIndex:2];
				[enc setBuffer:fOutUVBuf offset:0 atIndex:3];
				MTLSize grid = MTLSizeMake(params.outWidth / 2u, params.outHeight / 2u, 1);
				MTLSize tg   = MTLSizeMake(16, 16, 1);
				[enc dispatchThreads:grid threadsPerThreadgroup:tg];
				[enc endEncoding];
			}

			[cmd commit];
			[cmd waitUntilCompleted];

			if (outStats) {
				memcpy(outStats, [fStatsBuf contents], sizeof(IspStatsCpu));
			}
			memcpy(outNv12,          [fOutYBuf contents],  yBytes);
			memcpy(outNv12 + yBytes, [fOutUVBuf contents], uvBytes);
			return true;
		}
	}

	static inline int bayerCol(uint32_t order, uint32_t x, uint32_t y) {
		static const int kPat[4][4] = {
			{0, 1, 1, 2}, {1, 0, 2, 1}, {1, 2, 0, 1}, {2, 1, 1, 0}
		};
		return kPat[order & 3u][((y & 1u) << 1) | (x & 1u)];
	}

	bool processCpu(const uint8_t *rawSlot, const IspParamsCpu &p,
	                uint8_t *outNv12, IspStatsCpu *outStats) {
		const uint16_t *raw = reinterpret_cast<const uint16_t *>(rawSlot);
		IspStatsCpu st {};
		for (uint32_t y = 0; y < p.srcHeight; y += 8u) {
			for (uint32_t x = 0; x < p.srcWidth; x += 8u) {
				uint32_t rv  = raw[y * p.srcStrideU16 + x];
				uint32_t lin = (rv > static_cast<uint32_t>(p.blackLevel)) ? (rv - static_cast<uint32_t>(p.blackLevel)) : 0u;
				int c = bayerCol(p.bayerOrder, x, y);
				if (c == 0)      { st.sumR += lin; st.cntR++; }
				else if (c == 1) { st.sumG += lin; st.cntG++; }
				else             { st.sumB += lin; st.cntB++; }
				st.sumLuma += lin; st.cntLuma++;
				if (rv >= 950u) st.clipCnt++;
			}
		}
		if (outStats) *outStats = st;

		const float invSpan = 1.0f / (1023.0f - p.blackLevel);
		auto sample = [&](int x, int y) -> float {
			if (x < 0) x = 0; else if (x >= static_cast<int>(p.srcWidth)) x = p.srcWidth - 1;
			if (y < 0) y = 0; else if (y >= static_cast<int>(p.srcHeight)) y = p.srcHeight - 1;
			float v = static_cast<float>(raw[y * p.srcStrideU16 + x]) - p.blackLevel;
			return (v > 0.0f) ? (v * invSpan) : 0.0f;
		};
		auto evalRgb = [&](uint32_t ox, uint32_t oy, float &rOut, float &gOut, float &bOut) {
			uint32_t eox = p.mirrorX ? (p.outWidth - 1u - ox) : ox;
			int ix = static_cast<int>(p.cropX + (eox + 0.5f) * (p.cropW / p.outWidth));
			int iy = static_cast<int>(p.cropY + (oy  + 0.5f) * (p.cropH / p.outHeight));
			int col = bayerCol(p.bayerOrder, ix, iy);
			float r = 0, g = 0, b = 0;
			if (col == 0) {
				r = sample(ix, iy);
				g = 0.25f * (sample(ix - 1, iy) + sample(ix + 1, iy) + sample(ix, iy - 1) + sample(ix, iy + 1));
				b = 0.25f * (sample(ix - 1, iy - 1) + sample(ix + 1, iy - 1) + sample(ix - 1, iy + 1) + sample(ix + 1, iy + 1));
			} else if (col == 2) {
				b = sample(ix, iy);
				g = 0.25f * (sample(ix - 1, iy) + sample(ix + 1, iy) + sample(ix, iy - 1) + sample(ix, iy + 1));
				r = 0.25f * (sample(ix - 1, iy - 1) + sample(ix + 1, iy - 1) + sample(ix - 1, iy + 1) + sample(ix + 1, iy + 1));
			} else {
				g = sample(ix, iy);
				float h = 0.5f * (sample(ix - 1, iy) + sample(ix + 1, iy));
				float v = 0.5f * (sample(ix, iy - 1) + sample(ix, iy + 1));
				if (bayerCol(p.bayerOrder, ix + 1, iy) == 0) { r = h; b = v; } else { b = h; r = v; }
			}
			r *= p.gainR * p.digitalGain;
			g *= p.gainG * p.digitalGain;
			b *= p.gainB * p.digitalGain;
			rOut = powf(clampf(r, 0.0f, 1.0f), 1.0f / 2.2f);
			gOut = powf(clampf(g, 0.0f, 1.0f), 1.0f / 2.2f);
			bOut = powf(clampf(b, 0.0f, 1.0f), 1.0f / 2.2f);
		};

		uint8_t *outY  = outNv12;
		uint8_t *outUV = outNv12 + p.outWidth * p.outHeight;
		for (uint32_t oy = 0; oy < p.outHeight; oy += 2u) {
			for (uint32_t ox = 0; ox < p.outWidth; ox += 2u) {
				float r[4], g[4], b[4];
				evalRgb(ox,      oy,      r[0], g[0], b[0]);
				evalRgb(ox + 1u, oy,      r[1], g[1], b[1]);
				evalRgb(ox,      oy + 1u, r[2], g[2], b[2]);
				evalRgb(ox + 1u, oy + 1u, r[3], g[3], b[3]);
				auto toY = [](float R, float G, float B) -> uint8_t {
					return static_cast<uint8_t>(clampf(16.0f + 219.0f * (0.2126f * R + 0.7152f * G + 0.0722f * B) + 0.5f, 16.0f, 235.0f));
				};
				outY[oy * p.outWidth + ox]               = toY(r[0], g[0], b[0]);
				outY[oy * p.outWidth + (ox + 1u)]        = toY(r[1], g[1], b[1]);
				outY[(oy + 1u) * p.outWidth + ox]        = toY(r[2], g[2], b[2]);
				outY[(oy + 1u) * p.outWidth + (ox + 1u)] = toY(r[3], g[3], b[3]);
				float aR = 0.25f * (r[0] + r[1] + r[2] + r[3]);
				float aG = 0.25f * (g[0] + g[1] + g[2] + g[3]);
				float aB = 0.25f * (b[0] + b[1] + b[2] + b[3]);
				uint32_t uvIdx = ((oy / 2u) * (p.outWidth / 2u) + (ox / 2u)) * 2u;
				outUV[uvIdx + 0u] = static_cast<uint8_t>(clampf(128.0f + 224.0f * (-0.1146f * aR - 0.3854f * aG + 0.5000f * aB) + 0.5f, 16.0f, 240.0f));
				outUV[uvIdx + 1u] = static_cast<uint8_t>(clampf(128.0f + 224.0f * ( 0.5000f * aR - 0.4542f * aG - 0.0458f * aB) + 0.5f, 16.0f, 240.0f));
			}
		}
		return true;
	}

	bool                        fUseMetal = false;
	id<MTLDevice>               fDevice   = nil;
	id<MTLCommandQueue>         fQueue    = nil;
	id<MTLComputePipelineState> fPipeStats = nil;
	id<MTLComputePipelineState> fPipeDebay = nil;
	id<MTLBuffer>               fStatsBuf  = nil;
	id<MTLBuffer>               fOutYBuf   = nil;
	id<MTLBuffer>               fOutUVBuf  = nil;
	id<MTLBuffer>               fRawStagingBuf = nil;
};

// ---- Kernel IOKit Driver Session ----
class KernelCamDriver {
public:
	~KernelCamDriver() { closeDriver(); }

	bool openAndAuth(const char *fwPath) {
		if (fConn != IO_OBJECT_NULL) return true;
		CFMutableDictionaryRef matching = IOServiceMatching("MbeIpu6Cam");
		if (!matching) return false;
		io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, matching);
		if (svc == IO_OBJECT_NULL) {
			fprintf(stderr, "[CAMD] MbeIpu6Cam service not found\n");
			return false;
		}
		kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &fConn);
		IOObjectRelease(svc);
		if (kr != KERN_SUCCESS) {
			fprintf(stderr, "[CAMD] IOServiceOpen failed: 0x%x\n", kr);
			fConn = IO_OBJECT_NULL;
			return false;
		}

		// Check if already CSE authenticated
		mbeipu::MbeIpuStatusOut st {};
		size_t outSz = sizeof(st);
		if (IOConnectCallMethod(fConn, mbeipu::kMbeIpuSelGetStatus, nullptr, 0, nullptr, 0,
		                        nullptr, nullptr, &st, &outSz) == KERN_SUCCESS && st.cseAuthed) {
			fprintf(stderr, "[CAMD] IPU6EP already CSE-authenticated (SEC_CTL=0x%08x)\n", st.securityCtl);
			return true;
		}

		// Upload firmware & authenticate
		FILE *fp = fopen(fwPath, "rb");
		if (!fp) {
			fprintf(stderr, "[CAMD] cannot open firmware %s\n", fwPath);
			return false;
		}
		fseek(fp, 0, SEEK_END);
		long fsz = ftell(fp);
		fseek(fp, 0, SEEK_SET);
		if (fsz < 64 || static_cast<uint64_t>(fsz) > mbeipu::kMbeIpuMaxFwSize) {
			fclose(fp);
			return false;
		}
		std::vector<uint8_t> fw(static_cast<size_t>(fsz));
		if (fread(fw.data(), 1, fw.size(), fp) != fw.size()) {
			fclose(fp);
			return false;
		}
		fclose(fp);

		uint32_t off = 0;
		const uint32_t total = static_cast<uint32_t>(fw.size());
		while (off < total) {
			uint32_t chunk = (total - off > mbeipu::kMbeIpuFwChunkMax) ? mbeipu::kMbeIpuFwChunkMax : (total - off);
			uint64_t sc[2] = { off, total };
			kr = IOConnectCallMethod(fConn, mbeipu::kMbeIpuSelLoadFwChunk,
			                         sc, 2, fw.data() + off, chunk,
			                         nullptr, nullptr, nullptr, nullptr);
			if (kr != KERN_SUCCESS) {
				fprintf(stderr, "[CAMD] LoadFwChunk failed at %u: 0x%x\n", off, kr);
				return false;
			}
			off += chunk;
		}

		outSz = sizeof(st);
		kr = IOConnectCallMethod(fConn, mbeipu::kMbeIpuSelAuthFw, nullptr, 0, nullptr, 0,
		                         nullptr, nullptr, &st, &outSz);
		if (kr != KERN_SUCCESS) {
			fprintf(stderr, "[CAMD] AuthFw failed: 0x%x\n", kr);
			return false;
		}
		fprintf(stderr, "[CAMD] IPU6EP CSE authentication PASS (pkgDate=0x%08x)\n", st.fwPkgDate);
		return true;
	}

	bool startStream(uint32_t camId, uint32_t exposure, uint32_t gain, uint32_t vcmPos,
	                 mbeipu::MbeIpuStreamInfoOut *outInfo) {
		if (fConn == IO_OBJECT_NULL) return false;
		unmapRing();
		uint64_t sc[5] = { camId, 0u /*binned for rear = 30fps*/, exposure, gain, vcmPos };
		mbeipu::MbeIpuStreamInfoOut info {};
		size_t outSz = sizeof(info);
		kern_return_t kr = IOConnectCallMethod(fConn, mbeipu::kMbeIpuSelStreamStart,
		                                       sc, 5, nullptr, 0,
		                                       nullptr, nullptr, &info, &outSz);
		if (kr != KERN_SUCCESS || info.error != 0) {
			fprintf(stderr, "[CAMD] StreamStart cam=%u failed: kr=0x%x stage=%u err=%u\n",
			        camId, kr, info.stage, info.error);
			return false;
		}

		mach_vm_address_t addr = 0;
		mach_vm_size_t    sz   = 0;
		kr = IOConnectMapMemory64(fConn, mbeipu::kMbeIpuMemTypeRingBuf, mach_task_self(),
		                          &addr, &sz, kIOMapAnywhere | kIOMapReadOnly);
		if (kr != KERN_SUCCESS || addr == 0 || sz < info.slotStride * info.numSlots) {
			fprintf(stderr, "[CAMD] IOConnectMapMemory64 failed: kr=0x%x sz=%llu\n",
			        kr, static_cast<unsigned long long>(sz));
			stopStream(false);
			return false;
		}
		fRingAddr   = addr;
		fRingBytes  = static_cast<size_t>(sz);
		fStreamInfo = info;
		fStreaming  = true;
		if (outInfo) *outInfo = info;
		fprintf(stderr, "[CAMD] Stream STARTED cam=%u %ux%u (mapped %zu B zero-copy ring)\n",
		        camId, info.width, info.height, fRingBytes);
		return true;
	}

	bool waitNextFrame(uint32_t timeoutMs, mbeipu::MbeIpuFrameReadyOut *out) {
		if (!fStreaming || fConn == IO_OBJECT_NULL) return false;
		uint64_t sc[1] = { timeoutMs };
		size_t outSz = sizeof(*out);
		kern_return_t kr = IOConnectCallMethod(fConn, mbeipu::kMbeIpuSelStreamWaitFrame,
		                                       sc, 1, nullptr, 0,
		                                       nullptr, nullptr, out, &outSz);
		return (kr == KERN_SUCCESS && out->error == 0);
	}

	void setControls(uint32_t exposure, uint32_t gain, uint32_t vcmPos) {
		if (!fStreaming || fConn == IO_OBJECT_NULL) return;
		uint64_t sc[3] = { exposure, gain, vcmPos };
		(void)IOConnectCallMethod(fConn, mbeipu::kMbeIpuSelStreamSetControls,
		                          sc, 3, nullptr, 0, nullptr, nullptr, nullptr, nullptr);
	}

	void stopStream(bool stopIsysToo) {
		unmapRing();
		if (fConn != IO_OBJECT_NULL && (fStreaming || stopIsysToo)) {
			uint64_t sc[1] = { stopIsysToo ? 1ULL : 0ULL };
			mbeipu::MbeIpuStatusOut st {};
			size_t outSz = sizeof(st);
			(void)IOConnectCallMethod(fConn, mbeipu::kMbeIpuSelStreamStop,
			                          sc, 1, nullptr, 0, nullptr, nullptr, &st, &outSz);
		}
		if (fStreaming) {
			fprintf(stderr, "[CAMD] Stream STOPPED (stopIsys=%d)\n", stopIsysToo ? 1 : 0);
		}
		fStreaming = false;
	}

	void closeDriver() {
		stopStream(true);
		if (fConn != IO_OBJECT_NULL) {
			IOServiceClose(fConn);
			fConn = IO_OBJECT_NULL;
		}
	}

	const uint8_t *slotPtr(uint32_t slotIdx) const {
		if (!fRingAddr || slotIdx >= fStreamInfo.numSlots) return nullptr;
		return reinterpret_cast<const uint8_t *>(fRingAddr) + static_cast<size_t>(slotIdx) * fStreamInfo.slotStride;
	}

	const mbeipu::MbeIpuStreamInfoOut &streamInfo() const { return fStreamInfo; }
	bool isStreaming() const { return fStreaming; }

private:
	void unmapRing() {
		if (fRingAddr && fConn != IO_OBJECT_NULL) {
			IOConnectUnmapMemory64(fConn, mbeipu::kMbeIpuMemTypeRingBuf, mach_task_self(), fRingAddr);
		}
		fRingAddr  = 0;
		fRingBytes = 0;
	}

	io_connect_t                fConn       = IO_OBJECT_NULL;
	mach_vm_address_t           fRingAddr   = 0;
	size_t                      fRingBytes  = 0;
	mbeipu::MbeIpuStreamInfoOut fStreamInfo {};
	bool                        fStreaming  = false;
};

// ---- Socket Client Tracking ----
struct CamClient {
	int      fd        = -1;
	bool     streaming = false;
	uint32_t camId     = 0;
	uint32_t outWidth  = 1280;
	uint32_t outHeight = 720;
	uint32_t vcmPos    = 350;
	uint32_t flags     = 0;
	uint32_t manualExp = 0;
	uint64_t activateSeq = 0;
};

static bool sendAll(int fd, const void *buf, size_t len) {
	const uint8_t *p = static_cast<const uint8_t *>(buf);
	size_t sent = 0;
	while (sent < len) {
		ssize_t n = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
		if (n > 0) {
			sent += static_cast<size_t>(n);
		} else if (n < 0 && errno == EINTR) {
			continue;
		} else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			// Slow client — wait briefly (up to 15 ms) then drop frame rather than stalling daemon
			struct pollfd pfd { fd, POLLOUT, 0 };
			if (poll(&pfd, 1, 15) <= 0) return false;
		} else {
			return false;
		}
	}
	return true;
}

class CamDaemon {
public:
	int run(const char *fwPath) {
		fFwPath = fwPath;
		fIsp.init();

		// Pre-authenticate IPU6EP firmware once if driver is already loaded
		(void)fDrv.openAndAuth(fFwPath.c_str());

		if (!openListenSocket()) {
			return 1;
		}
		fprintf(stderr, "[CAMD] Listening on %s (ready for CMIOExtension & MbeIpu6Camera.app)\n",
		        mbeipu::kMbeCamSocketPath);

		pthread_t capThread {};
		pthread_create(&capThread, nullptr, &CamDaemon::captureThreadThunk, this);

		while (gRunning.load()) {
			pollClients();
		}

		fClientsCv.notify_all();
		pthread_join(capThread, nullptr);
		closeAllClients();
		if (fListenFd >= 0) {
			close(fListenFd);
			unlink(mbeipu::kMbeCamSocketPath);
		}
		fDrv.closeDriver();
		fprintf(stderr, "[CAMD] Shutdown complete.\n");
		return 0;
	}

private:
	bool openListenSocket() {
		unlink(mbeipu::kMbeCamSocketPath);
		fListenFd = socket(AF_UNIX, SOCK_STREAM, 0);
		if (fListenFd < 0) {
			perror("[CAMD] socket");
			return false;
		}
		int fl = fcntl(fListenFd, F_GETFL, 0);
		fcntl(fListenFd, F_SETFL, fl | O_NONBLOCK);

		struct sockaddr_un addr {};
		addr.sun_family = AF_UNIX;
		snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", mbeipu::kMbeCamSocketPath);
		if (bind(fListenFd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
			perror("[CAMD] bind");
			close(fListenFd);
			fListenFd = -1;
			return false;
		}
		// Allow sandboxed _cmiodalassistants CMIOExtension & GUI app to connect
		chmod(mbeipu::kMbeCamSocketPath, 0666);
		if (listen(fListenFd, 16) != 0) {
			perror("[CAMD] listen");
			close(fListenFd);
			fListenFd = -1;
			return false;
		}
		return true;
	}

	void pollClients() {
		std::vector<struct pollfd> pfds;
		{
			std::lock_guard<std::mutex> lk(fClientsMtx);
			pfds.push_back({ fListenFd, POLLIN, 0 });
			for (const auto &c : fClients) {
				pfds.push_back({ c.fd, POLLIN, 0 });
			}
		}
		int r = poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 2000);
		if (r <= 0) return;

		if (pfds[0].revents & POLLIN) {
			while (true) {
				int cfd = accept(fListenFd, nullptr, nullptr);
				if (cfd < 0) break;
				int fl = fcntl(cfd, F_GETFL, 0);
				fcntl(cfd, F_SETFL, fl | O_NONBLOCK);
				int nosig = 1;
				setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
				int sndbuf = 4 * 1024 * 1024;
				setsockopt(cfd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
				std::lock_guard<std::mutex> lk(fClientsMtx);
				CamClient nc;
				nc.fd = cfd;
				fClients.push_back(nc);
			}
		}

		bool changed = false;
		std::lock_guard<std::mutex> lk(fClientsMtx);
		for (size_t i = 1; i < pfds.size() && (i - 1) < fClients.size(); ++i) {
			if (pfds[i].revents & (POLLHUP | POLLERR | POLLNVAL)) {
				close(fClients[i - 1].fd);
				fClients[i - 1].fd = -1;
				changed = true;
				continue;
			}
			if (pfds[i].revents & POLLIN) {
				mbeipu::MbeCamClientCmd cmd {};
				ssize_t n = recv(fClients[i - 1].fd, &cmd, sizeof(cmd), 0);
				if (n <= 0) {
					close(fClients[i - 1].fd);
					fClients[i - 1].fd = -1;
					changed = true;
					continue;
				}
				if (n == sizeof(cmd) && cmd.magic == mbeipu::kMbeCamCmdMagic) {
					handleClientCmdLocked(fClients[i - 1], cmd);
					changed = true;
				}
			}
		}
		fClients.erase(std::remove_if(fClients.begin(), fClients.end(),
		                              [](const CamClient &c) { return c.fd < 0; }),
		               fClients.end());
		if (changed) fClientsCv.notify_all();
	}

	void handleClientCmdLocked(CamClient &c, const mbeipu::MbeCamClientCmd &cmd) {
		if (cmd.cmd == mbeipu::kMbeCamCmdStartStream) {
			c.streaming   = true;
			c.camId       = (cmd.camId <= 1u) ? cmd.camId : 0u;
			c.outWidth    = (cmd.outWidth == 1920u) ? 1920u : 1280u;
			c.outHeight   = (cmd.outWidth == 1920u) ? 1080u : 720u;
			if (cmd.vcmPos <= 1023u) c.vcmPos = cmd.vcmPos;
			c.flags       = cmd.flags;
			c.manualExp   = cmd.manualExp;
			c.activateSeq = ++fActivateSeq;
			fprintf(stderr, "[CAMD] Client fd=%d START cam=%u %ux%u vcm=%u\n",
			        c.fd, c.camId, c.outWidth, c.outHeight, c.vcmPos);
		} else if (cmd.cmd == mbeipu::kMbeCamCmdStopStream) {
			c.streaming = false;
			fprintf(stderr, "[CAMD] Client fd=%d STOP\n", c.fd);
		} else if (cmd.cmd == mbeipu::kMbeCamCmdSetControls) {
			if (cmd.vcmPos <= 1023u) {
				c.vcmPos = cmd.vcmPos;
				fDesiredVcm.store(cmd.vcmPos);
				fVcmDirty.store(true);
			}
		}
	}

	void closeAllClients() {
		std::lock_guard<std::mutex> lk(fClientsMtx);
		for (auto &c : fClients) {
			if (c.fd >= 0) close(c.fd);
		}
		fClients.clear();
	}

	static void *captureThreadThunk(void *arg) {
		static_cast<CamDaemon *>(arg)->captureLoop();
		return nullptr;
	}

	void resetAeAwb(uint32_t camId) {
		if (camId == mbeipu::kMbeIpuCamFront) {
			fCurExp   = 1800.0f;
			fCurGain  = 48.0f;
			fMaxExp   = 2510.0f;
			fMinExp   = 20.0f;
			fMinGain  = 0.0f;
			fMaxGain  = 220.0f;
			fGainR    = 1.65f;
			fGainB    = 1.35f;
		} else {
			fCurExp   = 1600.0f;
			fCurGain  = 128.0f;
			fMaxExp   = 3200.0f;
			fMinExp   = 16.0f;
			fMinGain  = 32.0f;
			fMaxGain  = 448.0f;
			fGainR    = 1.85f;
			fGainB    = 1.38f;
		}
		fAeCounter = 0;
	}

	void updateAeAwb(uint32_t camId, const IspStatsCpu &st) {
		// 1. Smooth Gray-World AWB
		if (st.cntR > 32 && st.cntG > 32 && st.cntB > 32) {
			float mR = static_cast<float>(st.sumR) / st.cntR;
			float mG = static_cast<float>(st.sumG) / st.cntG;
			float mB = static_cast<float>(st.sumB) / st.cntB;
			if (mR > 4.0f && mG > 4.0f && mB > 4.0f) {
				float tR = clampf(mG / mR, 0.75f, 2.75f);
				float tB = clampf(mG / mB, 0.75f, 2.50f);
				fGainR = 0.88f * fGainR + 0.12f * tR;
				fGainB = 0.88f * fGainB + 0.12f * tB;
			}
		}

		// 2. Smooth AE/AGC closed loop (update sensor every 2 frames to match 2-frame pipeline latency)
		++fAeCounter;
		if ((fAeCounter & 1u) != 0 || st.cntLuma < 64) return;

		float meanLuma = static_cast<float>(st.sumLuma) / st.cntLuma; // linear post-BLC (0..959)
		float clipFrac = static_cast<float>(st.clipCnt) / static_cast<float>(st.cntR + st.cntG + st.cntB + 1u);
		const float targetLuma = 175.0f;

		float ratio = 1.0f;
		if (clipFrac > 0.04f) {
			ratio = 0.86f; // highlight protection
		} else if (meanLuma < targetLuma * 0.88f || meanLuma > targetLuma * 1.12f) {
			float rawRatio = targetLuma / (meanLuma > 5.0f ? meanLuma : 5.0f);
			// Damp step to prevent hunting
			ratio = clampf(1.0f + (rawRatio - 1.0f) * 0.35f, 0.75f, 1.35f);
		} else {
			return; // inside deadband
		}

		if (camId == mbeipu::kMbeIpuCamFront) {
			// HI846 analog gain formula: gainMultiplier = 1 + analogGain / 16.0
			float gMult = 1.0f + fCurGain / 16.0f;
			float total = fCurExp * gMult * ratio;
			if (total <= fMaxExp) {
				fCurExp  = clampf(total, fMinExp, fMaxExp);
				fCurGain = 0.0f;
			} else {
				fCurExp  = fMaxExp;
				float ng = (total / fMaxExp - 1.0f) * 16.0f;
				fCurGain = clampf(ng, fMinGain, fMaxGain);
			}
			fDrv.setControls(static_cast<uint32_t>(fCurExp + 0.5f),
			                 static_cast<uint32_t>(fCurGain + 0.5f),
			                 mbeipu::kMbeIpuCtrlNoChange);
		} else {
			// S5K3L6 analog gain: 32 = 1.0x
			float gMult = fCurGain / 32.0f;
			float total = fCurExp * gMult * ratio;
			if (total <= fMaxExp) {
				fCurExp  = clampf(total, fMinExp, fMaxExp);
				fCurGain = 32.0f;
			} else {
				fCurExp  = fMaxExp;
				float ng = (total / fMaxExp) * 32.0f;
				fCurGain = clampf(ng, fMinGain, fMaxGain);
			}
			uint32_t vcmArg = mbeipu::kMbeIpuCtrlNoChange;
			if (fVcmDirty.exchange(false)) {
				vcmArg = fDesiredVcm.load();
			}
			fDrv.setControls(static_cast<uint32_t>(fCurExp + 0.5f),
			                 static_cast<uint32_t>(fCurGain + 0.5f),
			                 vcmArg);
		}
	}

	void captureLoop() {
		uint32_t activeCam   = 0xFFFFFFFFu;
		uint32_t activeW     = 1280u;
		uint32_t activeH     = 720u;
		uint64_t idleSinceNs = 0;
		uint32_t seq         = 0;
		uint64_t fpsWinStart = hostTimeNs();
		uint32_t fpsWinCnt   = 0;
		uint32_t curFpsX10   = 300u;

		std::vector<uint8_t> nv12Buf(1920u * 1080u * 3u / 2u);

		while (gRunning.load()) {
			bool     wantStream = false;
			uint32_t wantCam    = 0;
			uint32_t wantW      = 1280;
			uint32_t wantH      = 720;
			uint32_t wantVcm    = 350;
			uint32_t wantFlags  = 0;
			uint64_t bestSeq    = 0;

			{
				std::lock_guard<std::mutex> lk(fClientsMtx);
				for (const auto &c : fClients) {
					if (c.streaming && c.activateSeq >= bestSeq) {
						bestSeq    = c.activateSeq;
						wantStream = true;
						wantCam    = c.camId;
						wantW      = c.outWidth;
						wantH      = c.outHeight;
						wantVcm    = c.vcmPos;
						wantFlags  = c.flags;
					}
				}
			}

			if (!wantStream) {
				if (fDrv.isStreaming()) {
					if (idleSinceNs == 0) idleSinceNs = hostTimeNs();
					// 500 ms idle grace period so quick app camera switches don't power-cycle ISYS
					if (hostTimeNs() - idleSinceNs > 500000000ULL) {
						fDrv.stopStream(true);
						activeCam   = 0xFFFFFFFFu;
						idleSinceNs = 0;
					} else {
						usleep(100000);
						continue;
					}
				}
				std::unique_lock<std::mutex> lk(fClientsMtx);
				fClientsCv.wait_for(lk, std::chrono::seconds(5), [&]() {
					if (!gRunning.load()) return true;
					for (const auto &c : fClients) {
						if (c.streaming) return true;
					}
					return false;
				});
				continue;
			}
			idleSinceNs = 0;

			// Start or switch camera if needed
			if (!fDrv.isStreaming() || activeCam != wantCam) {
				if (fDrv.isStreaming()) {
					fDrv.stopStream(false);
				}
				if (!fDrv.openAndAuth(fFwPath.c_str())) {
					usleep(250000);
					continue;
				}
				resetAeAwb(wantCam);
				fDesiredVcm.store(wantVcm);
				mbeipu::MbeIpuStreamInfoOut sinfo {};
				if (!fDrv.startStream(wantCam,
				                      static_cast<uint32_t>(fCurExp),
				                      static_cast<uint32_t>(fCurGain),
				                      wantVcm, &sinfo)) {
					usleep(250000);
					continue;
				}
				activeCam   = wantCam;
				activeW     = wantW;
				activeH     = wantH;
				fpsWinStart = hostTimeNs();
				fpsWinCnt   = 0;
			} else {
				activeW = wantW;
				activeH = wantH;
				if (wantCam == mbeipu::kMbeIpuCamRear && fVcmDirty.exchange(false)) {
					fDrv.setControls(mbeipu::kMbeIpuCtrlNoChange,
					                 mbeipu::kMbeIpuCtrlNoChange,
					                 fDesiredVcm.load());
				}
			}

			// Wait for next completed triple-buffered Bayer frame (zero-copy!)
			mbeipu::MbeIpuFrameReadyOut fr {};
			if (!fDrv.waitNextFrame(100u, &fr)) {
				continue;
			}

			const auto &sinfo = fDrv.streamInfo();
			const uint8_t *slot = fDrv.slotPtr(fr.slotIndex);
			if (!slot) continue;

			// Compute centered 16:9 crop inside 4:3 sensor active area
			IspParamsCpu ip {};
			ip.srcWidth     = sinfo.width;
			ip.srcHeight    = sinfo.height;
			ip.srcStrideU16 = sinfo.stride / 2u;
			ip.bayerOrder   = sinfo.bayerOrder;
			ip.outWidth     = activeW;
			ip.outHeight    = activeH;
			ip.cropW        = static_cast<float>(sinfo.width);
			ip.cropH        = ip.cropW * (static_cast<float>(activeH) / static_cast<float>(activeW));
			if (ip.cropH > static_cast<float>(sinfo.height)) {
				ip.cropH = static_cast<float>(sinfo.height);
				ip.cropW = ip.cropH * (static_cast<float>(activeW) / static_cast<float>(activeH));
			}
			ip.cropX        = 0.5f * (static_cast<float>(sinfo.width) - ip.cropW);
			ip.cropY        = 0.5f * (static_cast<float>(sinfo.height) - ip.cropH);
			ip.blackLevel   = 64.0f;
			ip.gainR        = fGainR;
			ip.gainG        = 1.0f;
			ip.gainB        = fGainB;
			ip.digitalGain  = 1.05f;
			ip.mirrorX      = (wantFlags & 1u) ? 1u : 0u;

			const uint32_t nv12Bytes = activeW * activeH * 3u / 2u;
			if (nv12Buf.size() < nv12Bytes) nv12Buf.resize(nv12Bytes);

			IspStatsCpu stats {};
			fIsp.processFrame(slot, sinfo.slotStride, ip, nv12Buf.data(), &stats);
			updateAeAwb(activeCam, stats);

			++fpsWinCnt;
			const uint64_t nowNs = hostTimeNs();
			if (nowNs - fpsWinStart >= 1000000000ULL) {
				curFpsX10   = static_cast<uint32_t>((static_cast<uint64_t>(fpsWinCnt) * 10000000000ULL) / (nowNs - fpsWinStart));
				fpsWinStart = nowNs;
				fpsWinCnt   = 0;
			}

			mbeipu::MbeCamFrameHdr hdr {};
			hdr.magic       = mbeipu::kMbeCamFrameMagic;
			hdr.camId       = activeCam;
			hdr.width       = activeW;
			hdr.height      = activeH;
			hdr.strideY     = activeW;
			hdr.strideUV    = activeW;
			hdr.nv12Bytes   = nv12Bytes;
			hdr.seq         = ++seq;
			hdr.exposure    = static_cast<uint32_t>(fCurExp + 0.5f);
			hdr.gain        = static_cast<uint32_t>(fCurGain + 0.5f);
			hdr.vcmPos      = fDesiredVcm.load();
			hdr.fpsX10      = curFpsX10;
			hdr.timestampNs = nowNs;

			// Broadcast finished NV12 frame to subscribed clients matching activeCam
			std::vector<int> targets;
			{
				std::lock_guard<std::mutex> lk(fClientsMtx);
				for (const auto &c : fClients) {
					if (c.streaming && c.camId == activeCam && c.fd >= 0) {
						targets.push_back(c.fd);
					}
				}
			}
			for (int fd : targets) {
				if (!sendAll(fd, &hdr, sizeof(hdr)) || !sendAll(fd, nv12Buf.data(), nv12Bytes)) {
					// Will be cleaned up on next poll if disconnected
				}
			}
		}

		fDrv.stopStream(true);
	}

	std::string             fFwPath;
	int                     fListenFd = -1;
	SoftIspEngine           fIsp;
	KernelCamDriver         fDrv;
	std::mutex              fClientsMtx;
	std::condition_variable fClientsCv;
	std::vector<CamClient>  fClients;
	uint64_t                fActivateSeq = 0;

	// AE / AWB state
	float                   fCurExp  = 1800.0f;
	float                   fCurGain = 48.0f;
	float                   fMinExp  = 20.0f;
	float                   fMaxExp  = 2510.0f;
	float                   fMinGain = 0.0f;
	float                   fMaxGain = 220.0f;
	float                   fGainR   = 1.65f;
	float                   fGainB   = 1.35f;
	uint32_t                fAeCounter = 0;
	std::atomic<uint32_t>   fDesiredVcm{350};
	std::atomic<bool>       fVcmDirty{false};
};

} // namespace

int main(int argc, char **argv) {
	signal(SIGINT,  onSignal);
	signal(SIGTERM, onSignal);
	signal(SIGPIPE, SIG_IGN);

	const char *fwPath = mbeipu::kMbeCamFwPath;
	for (int i = 1; i < argc; ++i) {
		if (strcmp(argv[i], "--fw") == 0 && i + 1 < argc) {
			fwPath = argv[++i];
		}
	}
	if (access(fwPath, R_OK) != 0 && access("ipu6ep_fw.bin", R_OK) == 0) {
		fwPath = "ipu6ep_fw.bin";
	}

	CamDaemon daemon;
	return daemon.run(fwPath);
}
