// SPDX-License-Identifier: MIT
// mbeipu_cli.cpp — Userspace control, capture & software Debayer CLI for MbeIpu6Cam.kext (Stage 2B).

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "MbeIpu6UserClient.h"

namespace {

static io_connect_t openDriver() {
	CFMutableDictionaryRef matching = IOServiceMatching("MbeIpu6Cam");
	if (!matching) {
		fprintf(stderr, "ERROR: IOServiceMatching(MbeIpu6Cam) failed\n");
		return IO_OBJECT_NULL;
	}
	io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, matching);
	if (svc == IO_OBJECT_NULL) {
		fprintf(stderr, "ERROR: MbeIpu6Cam service not found (is MbeIpu6Cam.kext loaded?)\n");
		return IO_OBJECT_NULL;
	}
	io_connect_t conn = IO_OBJECT_NULL;
	kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
	IOObjectRelease(svc);
	if (kr != KERN_SUCCESS) {
		fprintf(stderr, "ERROR: IOServiceOpen failed: 0x%x (run with sudo!)\n", kr);
		return IO_OBJECT_NULL;
	}
	return conn;
}

static const char *bayerName(uint32_t b) {
	switch (b) {
	case mbeipu::kBayerRGGB: return "RGGB";
	case mbeipu::kBayerGRBG: return "GRBG";
	case mbeipu::kBayerGBRG: return "GBRG";
	case mbeipu::kBayerBGGR: return "BGGR";
	default:                 return "UNKNOWN";
	}
}

static void printStatus(const mbeipu::MbeIpuStatusOut &s) {
	printf("=== MbeIpu6Cam Status (ABI v%u) ===\n", s.abiVersion);
	printf("  FW upload : %u / %u bytes (pkgDate=0x%08x)\n", s.fwUploadedSize, s.fwTotalSize, s.fwPkgDate);
	printf("  State     : secureMode=%u cseAuthed=%u isysPowered=%u isysSyscomReady=%u\n",
	       s.secureMode, s.cseAuthed, s.isysPowered, s.isysSyscomReady);
	printf("  LastStep  : code=%u err=%u\n", s.lastStepCode, s.lastStepError);
	printf("  Buttress  : SEC_CTL=0x%08x PWR_STATE=0x%08x ISR=0x%08x BTRS_CTRL=0x%08x SKU=0x%08x\n",
	       s.securityCtl, s.pwrState, s.isrStatus, s.btrsCtrl, s.sku);
	printf("  FW/ISYS   : bootloaderSts=0x%08x spcStatus=0x%08x syscomState=0x%08x%s\n",
	       s.bootloaderSts, s.spcStatus, s.syscomState,
	       (s.syscomState == 0x57A7E001u) ? " [READY]" : "");
	printf("  Sensors   : Front(HI846)=0x%04x(%s) Rear(S5K3L6)=0x%04x(%s) auxAck=0x%02x\n",
	       s.frontChipId, s.frontOk ? "OK" : "FAIL",
	       s.rearChipId, s.rearOk ? "OK" : "FAIL",
	       s.rearAuxAckMask);
}

static void printCaptureInfo(const mbeipu::MbeIpuCaptureInfoOut &c) {
	printf("=== Capture Result (%s) ===\n", c.camId == mbeipu::kMbeIpuCamFront ? "Front HI846" : "Rear S5K3L6");
	printf("  Geometry  : %ux%u stride=%u frameBytes=%u bayer=%s bpp=%u\n",
	       c.width, c.height, c.stride, c.frameBytes, bayerName(c.bayerOrder), c.bitsPerPixel);
	printf("  Frames    : captured=%u/%u SOF=%u EOF=%u stage=%u err=%u\n",
	       c.framesCaptured, c.framesRequested, c.sofCount, c.eofCount, c.captureStage, c.captureError);
	printf("  Hardware  : csiErr=0x%08x csiSync=0x%08x fwErr=%u details=%u\n",
	       c.csiErrorMask, c.csiSyncMask, c.fwError, c.fwErrorDetails);
	printf("  Pixels    : nonZeroSamples=%u min=%u max=%u mean=%u\n",
	       c.nonZeroPixels, c.sampleMin, c.sampleMax, c.sampleMean);
}

static void printKernelFwLog() {
	size_t len = 0;
	if (sysctlbyname("debug.mbeipu.fw", nullptr, &len, nullptr, 0) != 0 || len == 0) {
		return;
	}
	char *buf = static_cast<char *>(malloc(len + 1));
	if (!buf) return;
	if (sysctlbyname("debug.mbeipu.fw", buf, &len, nullptr, 0) == 0) {
		buf[len] = '\0';
		printf("\n--- Kernel debug.mbeipu.fw ---\n%s\n", buf);
	}
	free(buf);
}

static bool callStatusMethod(io_connect_t conn, uint32_t sel, mbeipu::MbeIpuStatusOut *out, kern_return_t *outKr) {
	size_t outSz = sizeof(*out);
	memset(out, 0, sizeof(*out));
	kern_return_t kr = IOConnectCallMethod(conn, sel, nullptr, 0, nullptr, 0,
	                                       nullptr, nullptr, out, &outSz);
	if (outKr) *outKr = kr;
	return kr == KERN_SUCCESS;
}

static bool uploadFirmwareFile(io_connect_t conn, const char *path) {
	FILE *fp = fopen(path, "rb");
	if (!fp) {
		fprintf(stderr, "ERROR: cannot open firmware file: %s\n", path);
		return false;
	}
	fseek(fp, 0, SEEK_END);
	long fsz = ftell(fp);
	fseek(fp, 0, SEEK_SET);
	if (fsz < 64 || static_cast<uint64_t>(fsz) > mbeipu::kMbeIpuMaxFwSize) {
		fprintf(stderr, "ERROR: invalid firmware size: %ld\n", fsz);
		fclose(fp);
		return false;
	}
	const uint32_t total = static_cast<uint32_t>(fsz);
	uint8_t *buf = static_cast<uint8_t *>(malloc(total));
	if (!buf) {
		fclose(fp);
		return false;
	}
	if (fread(buf, 1, total, fp) != total) {
		fprintf(stderr, "ERROR: short read on %s\n", path);
		free(buf);
		fclose(fp);
		return false;
	}
	fclose(fp);

	printf("[CLI] Uploading %s (%u bytes)...\n", path, total);
	uint32_t off = 0;
	while (off < total) {
		uint32_t chunk = total - off;
		if (chunk > mbeipu::kMbeIpuFwChunkMax) chunk = mbeipu::kMbeIpuFwChunkMax;
		uint64_t scalars[2] = { off, total };
		kern_return_t kr = IOConnectCallMethod(conn, mbeipu::kMbeIpuSelLoadFwChunk,
		                                       scalars, 2, buf + off, chunk,
		                                       nullptr, nullptr, nullptr, nullptr);
		if (kr != KERN_SUCCESS) {
			fprintf(stderr, "ERROR: LoadFwChunk failed at off=%u: 0x%x\n", off, kr);
			free(buf);
			return false;
		}
		off += chunk;
	}
	free(buf);
	printf("[CLI] Upload complete (%u bytes).\n", total);
	return true;
}

static bool readFrameFromKernel(io_connect_t conn, uint32_t totalBytes, uint8_t *dst) {
	uint32_t off = 0;
	while (off < totalBytes) {
		uint32_t chunk = totalBytes - off;
		if (chunk > mbeipu::kMbeIpuFrameChunkMax) chunk = mbeipu::kMbeIpuFrameChunkMax;
		uint64_t scalars[2] = { off, chunk };
		size_t outSz = chunk;
		kern_return_t kr = IOConnectCallMethod(conn, mbeipu::kMbeIpuSelReadFrameChunk,
		                                       scalars, 2, nullptr, 0,
		                                       nullptr, nullptr, dst + off, &outSz);
		if (kr != KERN_SUCCESS || outSz == 0) {
			fprintf(stderr, "ERROR: ReadFrameChunk failed at off=%u: kr=0x%x outSz=%zu\n",
			        off, kr, outSz);
			return false;
		}
		off += static_cast<uint32_t>(outSz);
	}
	return true;
}

// Channel code: 0=R, 1=G, 2=B
static inline int bayerColorAt(uint32_t bayerOrder, uint32_t x, uint32_t y) {
	const uint32_t idx = ((y & 1u) << 1) | (x & 1u);
	// table[order][idx]: idx = 0:(0,0), 1:(1,0), 2:(0,1), 3:(1,1)
	static const int kPat[4][4] = {
		{ 0, 1, 1, 2 }, // RGGB
		{ 1, 0, 2, 1 }, // GRBG (S5K3L6)
		{ 1, 2, 0, 1 }, // GBRG (HI846)
		{ 2, 1, 1, 0 }, // BGGR
	};
	return kPat[bayerOrder & 3u][idx];
}

static inline float clampf(float v, float lo, float hi) {
	return (v < lo) ? lo : ((v > hi) ? hi : v);
}

// Software SoftISP Preview: auto bit-shift + black level + Gray-World AWB + bilinear Debayer + sRGB gamma
static bool debayerToPpm(const uint8_t *raw, uint32_t width, uint32_t height,
                         uint32_t stride, uint32_t bayerOrder, const char *ppmPath) {
	if (!raw || width < 4 || height < 4) return false;

	// Pass 1: Determine raw dynamic range and bit alignment
	uint32_t rawMin = 0xFFFFu;
	uint32_t rawMax = 0u;
	uint64_t rawSum = 0;
	for (uint32_t y = 0; y < height; ++y) {
		const uint16_t *row = reinterpret_cast<const uint16_t *>(raw + static_cast<size_t>(y) * stride);
		for (uint32_t x = 0; x < width; ++x) {
			const uint32_t v = row[x];
			if (v < rawMin) rawMin = v;
			if (v > rawMax) rawMax = v;
			rawSum += v;
		}
	}
	uint32_t shift = 0;
	if (rawMax > 4095u)      shift = 6u; // 10-bit left-aligned in 16-bit
	else if (rawMax > 1023u) shift = 2u; // 12-bit
	else                     shift = 0u; // 10-bit right-aligned [9:0]

	// Build 1024-bin histogram for black level (1%) & white level (99.5%)
	uint64_t hist[1024];
	memset(hist, 0, sizeof(hist));
	uint64_t chSum[3] = { 0, 0, 0 };
	uint64_t chCnt[3] = { 0, 0, 0 };

	for (uint32_t y = 0; y < height; ++y) {
		const uint16_t *row = reinterpret_cast<const uint16_t *>(raw + static_cast<size_t>(y) * stride);
		for (uint32_t x = 0; x < width; ++x) {
			uint32_t v = row[x] >> shift;
			if (v > 1023u) v = 1023u;
			hist[v]++;
		}
	}

	const uint64_t totalPx = static_cast<uint64_t>(width) * height;
	uint32_t p01 = 0, p995 = 1023u;
	uint64_t acc = 0;
	bool got01 = false;
	for (uint32_t i = 0; i < 1024u; ++i) {
		acc += hist[i];
		if (!got01 && acc * 100u >= totalPx) { p01 = i; got01 = true; }
		if (acc * 1000u >= totalPx * 995u)   { p995 = i; break; }
	}
	// Black level: use min(p01, 80) to avoid crushing intentionally dark scenes
	const float blackLevel = static_cast<float>((p01 < 80u) ? p01 : 64u);

	for (uint32_t y = 0; y < height; ++y) {
		const uint16_t *row = reinterpret_cast<const uint16_t *>(raw + static_cast<size_t>(y) * stride);
		for (uint32_t x = 0; x < width; ++x) {
			float v = static_cast<float>(row[x] >> shift) - blackLevel;
			if (v < 0.0f) v = 0.0f;
			const int c = bayerColorAt(bayerOrder, x, y);
			chSum[c] += static_cast<uint64_t>(v);
			chCnt[c]++;
		}
	}

	const float meanR = chCnt[0] ? (static_cast<float>(chSum[0]) / chCnt[0]) : 1.0f;
	const float meanG = chCnt[1] ? (static_cast<float>(chSum[1]) / chCnt[1]) : 1.0f;
	const float meanB = chCnt[2] ? (static_cast<float>(chSum[2]) / chCnt[2]) : 1.0f;

	const float gainR = clampf((meanR > 1.0f) ? (meanG / meanR) : 1.0f, 0.5f, 3.0f);
	const float gainG = 1.0f;
	const float gainB = clampf((meanB > 1.0f) ? (meanG / meanB) : 1.0f, 0.5f, 3.0f);

	const float dynSpan = (static_cast<float>(p995) > blackLevel + 8.0f)
	                          ? (static_cast<float>(p995) - blackLevel)
	                          : 1023.0f;
	const float expScale = 0.92f / dynSpan;

	printf("[SoftISP] rawMin=%u rawMax=%u rawMean=%.1f shift=%u p01=%u p995=%u BL=%.0f AWB=(%.2f, %.2f, %.2f)\n",
	       rawMin, rawMax, static_cast<double>(rawSum) / static_cast<double>(totalPx),
	       shift, p01, p995, blackLevel, gainR, gainG, gainB);

	// Precompute sRGB 8-bit LUT for 4096 linear steps
	uint8_t gammaLut[4096];
	for (int i = 0; i < 4096; ++i) {
		const float lin = static_cast<float>(i) / 4095.0f;
		const float srgb = (lin <= 0.0031308f)
		                       ? (12.92f * lin)
		                       : (1.055f * powf(lin, 1.0f / 2.4f) - 0.055f);
		int q = static_cast<int>(srgb * 255.0f + 0.5f);
		if (q < 0) q = 0;
		if (q > 255) q = 255;
		gammaLut[i] = static_cast<uint8_t>(q);
	}

	auto sampleLin = [&](uint32_t x, uint32_t y) -> float {
		const uint16_t *row = reinterpret_cast<const uint16_t *>(raw + static_cast<size_t>(y) * stride);
		float v = static_cast<float>(row[x] >> shift) - blackLevel;
		return (v > 0.0f) ? v : 0.0f;
	};

	FILE *fp = fopen(ppmPath, "wb");
	if (!fp) {
		fprintf(stderr, "ERROR: cannot write %s\n", ppmPath);
		return false;
	}
	fprintf(fp, "P6\n%u %u\n255\n", width, height);

	uint8_t *rgbRow = static_cast<uint8_t *>(malloc(static_cast<size_t>(width) * 3u));
	if (!rgbRow) {
		fclose(fp);
		return false;
	}

	for (uint32_t y = 0; y < height; ++y) {
		const uint32_t ym = (y > 0) ? (y - 1u) : 1u;
		const uint32_t yp = (y + 1u < height) ? (y + 1u) : (height - 2u);

		for (uint32_t x = 0; x < width; ++x) {
			const uint32_t xm = (x > 0) ? (x - 1u) : 1u;
			const uint32_t xp = (x + 1u < width) ? (x + 1u) : (width - 2u);

			const int c = bayerColorAt(bayerOrder, x, y);
			float r = 0.0f, g = 0.0f, b = 0.0f;

			if (c == 0) {
				// Red pixel
				r = sampleLin(x, y);
				g = 0.25f * (sampleLin(xm, y) + sampleLin(xp, y) + sampleLin(x, ym) + sampleLin(x, yp));
				b = 0.25f * (sampleLin(xm, ym) + sampleLin(xp, ym) + sampleLin(xm, yp) + sampleLin(xp, yp));
			} else if (c == 2) {
				// Blue pixel
				b = sampleLin(x, y);
				g = 0.25f * (sampleLin(xm, y) + sampleLin(xp, y) + sampleLin(x, ym) + sampleLin(x, yp));
				r = 0.25f * (sampleLin(xm, ym) + sampleLin(xp, ym) + sampleLin(xm, yp) + sampleLin(xp, yp));
			} else {
				// Green pixel: check whether horizontal neighbors are R or B
				g = sampleLin(x, y);
				const float hAvg = 0.5f * (sampleLin(xm, y) + sampleLin(xp, y));
				const float vAvg = 0.5f * (sampleLin(x, ym) + sampleLin(x, yp));
				if (bayerColorAt(bayerOrder, xp, y) == 0) {
					r = hAvg;
					b = vAvg;
				} else {
					b = hAvg;
					r = vAvg;
				}
			}

			const float rn = clampf(r * gainR * expScale, 0.0f, 1.0f);
			const float gn = clampf(g * gainG * expScale, 0.0f, 1.0f);
			const float bn = clampf(b * gainB * expScale, 0.0f, 1.0f);

			rgbRow[x * 3u + 0u] = gammaLut[static_cast<int>(rn * 4095.0f)];
			rgbRow[x * 3u + 1u] = gammaLut[static_cast<int>(gn * 4095.0f)];
			rgbRow[x * 3u + 2u] = gammaLut[static_cast<int>(bn * 4095.0f)];
		}
		fwrite(rgbRow, 1, static_cast<size_t>(width) * 3u, fp);
	}

	free(rgbRow);
	fclose(fp);
	return true;
}

static const char *resolveFwPath(const char *explicitPath) {
	if (explicitPath && explicitPath[0] != '\0') return explicitPath;
	if (access("ipu6ep_fw.bin", R_OK) == 0) return "ipu6ep_fw.bin";
	if (access("firmware/ipu6ep_fw.bin", R_OK) == 0) return "firmware/ipu6ep_fw.bin";
	return "ipu6ep_fw.bin";
}

static void usage(const char *prog) {
	printf("Usage: sudo %s <command> [args...]\n"
	       "Commands:\n"
	       "  status                                    Show live IPU6EP & sensor status\n"
	       "  auth [fw.bin]                             Upload firmware & run CSE authentication\n"
	       "  isys-start                                Power up ISYS -> SYSCOM READY\n"
	       "  boot [fw.bin]                             Upload + CSE auth + start ISYS (leave ready)\n"
	       "  stop                                      Gracefully close SYSCOM & power down ISYS\n"
	       "  cycle [fw.bin]                            Full Stage 2A test: upload -> auth -> READY -> stop\n"
	       "  capture <front|rear> [out_prefix] [opts]  Capture Bayer RAW10 & Debayer to PPM!\n"
	       "     Options: --frames N (default 4) --exp E --gain G --vcm P --full --fw <path>\n",
	       prog);
}

} // namespace

int main(int argc, char **argv) {
	if (argc < 2) {
		usage(argv[0]);
		return 1;
	}
	const char *cmd = argv[1];
	io_connect_t conn = openDriver();
	if (conn == IO_OBJECT_NULL) return 2;

	mbeipu::MbeIpuStatusOut st {};
	kern_return_t kr = KERN_SUCCESS;
	int exitCode = 0;

	if (strcmp(cmd, "status") == 0) {
		if (!callStatusMethod(conn, mbeipu::kMbeIpuSelGetStatus, &st, &kr)) {
			fprintf(stderr, "ERROR: GetStatus failed: 0x%x\n", kr);
			exitCode = 3;
		} else {
			printStatus(st);
			printKernelFwLog();
		}
	} else if (strcmp(cmd, "auth") == 0) {
		const char *fw = resolveFwPath(argc > 2 ? argv[2] : nullptr);
		if (!uploadFirmwareFile(conn, fw)) {
			exitCode = 4;
		} else {
			printf("[CLI] Running CSE authentication...\n");
			if (!callStatusMethod(conn, mbeipu::kMbeIpuSelAuthFw, &st, &kr)) {
				fprintf(stderr, "ERROR: AuthFw returned 0x%x\n", kr);
				(void)callStatusMethod(conn, mbeipu::kMbeIpuSelGetStatus, &st, nullptr);
				exitCode = 5;
			}
			printStatus(st);
			printKernelFwLog();
		}
	} else if (strcmp(cmd, "isys-start") == 0) {
		printf("[CLI] Starting ISYS...\n");
		if (!callStatusMethod(conn, mbeipu::kMbeIpuSelStartIsys, &st, &kr)) {
			fprintf(stderr, "ERROR: StartIsys returned 0x%x\n", kr);
			(void)callStatusMethod(conn, mbeipu::kMbeIpuSelGetStatus, &st, nullptr);
			exitCode = 6;
		}
		printStatus(st);
		printKernelFwLog();
	} else if (strcmp(cmd, "stop") == 0) {
		printf("[CLI] Stopping ISYS...\n");
		if (!callStatusMethod(conn, mbeipu::kMbeIpuSelStopIsys, &st, &kr)) {
			fprintf(stderr, "ERROR: StopIsys returned 0x%x\n", kr);
			(void)callStatusMethod(conn, mbeipu::kMbeIpuSelGetStatus, &st, nullptr);
			exitCode = 7;
		}
		printStatus(st);
		printKernelFwLog();
	} else if (strcmp(cmd, "boot") == 0 || strcmp(cmd, "cycle") == 0) {
		const bool doStop = (strcmp(cmd, "cycle") == 0);
		const char *fw = resolveFwPath(argc > 2 ? argv[2] : nullptr);
		if (!uploadFirmwareFile(conn, fw)) {
			exitCode = 4;
		} else {
			printf("[CLI] Step 1/2: CSE authentication...\n");
			if (!callStatusMethod(conn, mbeipu::kMbeIpuSelAuthFw, &st, &kr)) {
				fprintf(stderr, "ERROR: AuthFw failed: 0x%x\n", kr);
				(void)callStatusMethod(conn, mbeipu::kMbeIpuSelGetStatus, &st, nullptr);
				exitCode = 5;
			} else {
				printf("[CLI] Step 2/2: Starting ISYS + MMU + SYSCOM...\n");
				if (!callStatusMethod(conn, mbeipu::kMbeIpuSelStartIsys, &st, &kr)) {
					fprintf(stderr, "ERROR: StartIsys failed: 0x%x\n", kr);
					(void)callStatusMethod(conn, mbeipu::kMbeIpuSelGetStatus, &st, nullptr);
					exitCode = 6;
				} else if (doStop) {
					printf("[CLI] Step 3/3 (cycle): Stopping ISYS cleanly...\n");
					if (!callStatusMethod(conn, mbeipu::kMbeIpuSelStopIsys, &st, &kr)) {
						fprintf(stderr, "ERROR: StopIsys failed: 0x%x\n", kr);
						(void)callStatusMethod(conn, mbeipu::kMbeIpuSelGetStatus, &st, nullptr);
						exitCode = 7;
					}
				}
			}
			printStatus(st);
			printKernelFwLog();
		}
	} else if (strcmp(cmd, "capture") == 0) {
		if (argc < 3) {
			usage(argv[0]);
			IOServiceClose(conn);
			return 1;
		}
		uint32_t camId = mbeipu::kMbeIpuCamRear;
		if (strcmp(argv[2], "front") == 0 || strcmp(argv[2], "0") == 0) {
			camId = mbeipu::kMbeIpuCamFront;
		} else if (strcmp(argv[2], "rear") == 0 || strcmp(argv[2], "1") == 0) {
			camId = mbeipu::kMbeIpuCamRear;
		} else {
			fprintf(stderr, "ERROR: camera must be 'front' or 'rear' (got '%s')\n", argv[2]);
			IOServiceClose(conn);
			return 1;
		}

		const char *outPrefix = (camId == mbeipu::kMbeIpuCamFront) ? "front_hi846" : "rear_s5k3l6";
		const char *fwPath    = nullptr;
		uint32_t numFrames = 4u;
		uint32_t exposure  = 0u;
		uint32_t gain      = 0u;
		uint32_t vcmPos    = 0u;
		uint32_t fullRes   = 0u;

		int argi = 3;
		if (argi < argc && argv[argi][0] != '-') {
			outPrefix = argv[argi++];
		}
		for (; argi < argc; ++argi) {
			if (strcmp(argv[argi], "--frames") == 0 && argi + 1 < argc) {
				numFrames = static_cast<uint32_t>(strtoul(argv[++argi], nullptr, 0));
			} else if (strcmp(argv[argi], "--exp") == 0 && argi + 1 < argc) {
				exposure = static_cast<uint32_t>(strtoul(argv[++argi], nullptr, 0));
			} else if (strcmp(argv[argi], "--gain") == 0 && argi + 1 < argc) {
				gain = static_cast<uint32_t>(strtoul(argv[++argi], nullptr, 0));
			} else if (strcmp(argv[argi], "--vcm") == 0 && argi + 1 < argc) {
				vcmPos = static_cast<uint32_t>(strtoul(argv[++argi], nullptr, 0));
			} else if (strcmp(argv[argi], "--full") == 0) {
				fullRes = 1u;
			} else if (strcmp(argv[argi], "--fw") == 0 && argi + 1 < argc) {
				fwPath = argv[++argi];
			}
		}

		// Auto-auth & start ISYS if not yet ready
		if (callStatusMethod(conn, mbeipu::kMbeIpuSelGetStatus, &st, &kr)) {
			if (!st.cseAuthed) {
				const char *fw = resolveFwPath(fwPath);
				if (!uploadFirmwareFile(conn, fw) ||
				    !callStatusMethod(conn, mbeipu::kMbeIpuSelAuthFw, &st, &kr)) {
					fprintf(stderr, "ERROR: auto CSE authentication failed (kr=0x%x)\n", kr);
					printKernelFwLog();
					IOServiceClose(conn);
					return 5;
				}
			}
			if (!st.isysSyscomReady) {
				if (!callStatusMethod(conn, mbeipu::kMbeIpuSelStartIsys, &st, &kr)) {
					fprintf(stderr, "ERROR: auto StartIsys failed (kr=0x%x)\n", kr);
					printKernelFwLog();
					IOServiceClose(conn);
					return 6;
				}
			}
		}

		printf("[CLI] Capturing %s (%u frames, fullRes=%u, exp=%u, gain=%u, vcm=%u)...\n",
		       camId == mbeipu::kMbeIpuCamFront ? "front (HI846)" : "rear (S5K3L6)",
		       numFrames, fullRes, exposure, gain, vcmPos);

		uint64_t inScalars[6] = { camId, numFrames, exposure, gain, vcmPos, fullRes };
		mbeipu::MbeIpuCaptureInfoOut cap {};
		size_t outSz = sizeof(cap);
		kr = IOConnectCallMethod(conn, mbeipu::kMbeIpuSelCaptureFrame,
		                         inScalars, 6, nullptr, 0,
		                         nullptr, nullptr, &cap, &outSz);
		if (kr != KERN_SUCCESS) {
			fprintf(stderr, "ERROR: CaptureFrame IOConnect failed: 0x%x\n", kr);
			printKernelFwLog();
			IOServiceClose(conn);
			return 8;
		}
		printCaptureInfo(cap);

		if (cap.captureError != 0 || cap.framesCaptured == 0 || cap.frameBytes == 0) {
			fprintf(stderr, "ERROR: Capture did not complete (stage=%u err=%u)\n",
			        cap.captureStage, cap.captureError);
			printKernelFwLog();
			IOServiceClose(conn);
			return 9;
		}

		uint8_t *rawBuf = static_cast<uint8_t *>(malloc(cap.frameBytes));
		if (!rawBuf) {
			fprintf(stderr, "ERROR: malloc(%u) failed\n", cap.frameBytes);
			IOServiceClose(conn);
			return 10;
		}
		printf("[CLI] Reading %u bytes from kernel frame buffer...\n", cap.frameBytes);
		if (!readFrameFromKernel(conn, cap.frameBytes, rawBuf)) {
			free(rawBuf);
			IOServiceClose(conn);
			return 11;
		}

		char rawPath[512];
		char ppmPath[512];
		snprintf(rawPath, sizeof(rawPath), "%s.raw", outPrefix);
		snprintf(ppmPath, sizeof(ppmPath), "%s.ppm", outPrefix);

		FILE *rfp = fopen(rawPath, "wb");
		if (rfp) {
			fwrite(rawBuf, 1, cap.frameBytes, rfp);
			fclose(rfp);
			printf("[CLI] Saved raw Bayer frame: %s (%u bytes)\n", rawPath, cap.frameBytes);
		}
		if (debayerToPpm(rawBuf, cap.width, cap.height, cap.stride, cap.bayerOrder, ppmPath)) {
			printf("[CLI] Saved Debayered preview: %s\n", ppmPath);
		} else {
			exitCode = 12;
		}
		free(rawBuf);
		printKernelFwLog();
	} else {
		usage(argv[0]);
		exitCode = 1;
	}

	IOServiceClose(conn);
	return exitCode;
}
