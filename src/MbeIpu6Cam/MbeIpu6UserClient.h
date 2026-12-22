// SPDX-License-Identifier: MIT
// MbeIpu6UserClient.h — Shared kernel/userspace IOUserClient ABI for MbeIpu6Cam (Phase 3).

#pragma once

#include <stdint.h>

namespace mbeipu {

constexpr uint32_t kMbeIpuUserClientAbiVersion = 3u;

// Maximum firmware binary size accepted (2 MiB; ipu6ep_fw.bin is 456 KiB)
constexpr uint32_t kMbeIpuMaxFwSize            = (2u * 1024u * 1024u);
// Chunk size per IOConnectCallMethod call (<= 4096 inline limit)
constexpr uint32_t kMbeIpuFwChunkMax           = 3584u;
constexpr uint32_t kMbeIpuFrameChunkMax        = 3584u;

// Triple-buffered zero-copy ring constants (Phase 3 live streaming)
constexpr uint32_t kMbeIpuRingSlots            = 3u;
constexpr uint32_t kMbeIpuMemTypeRingBuf       = 0u;
constexpr uint32_t kMbeIpuCtrlNoChange         = 0xFFFFFFFFu;

enum MbeIpuCamId : uint32_t {
	kMbeIpuCamFront = 0, // LNK0: HI846 (3280x2464 SGBRG10, CSI port 1, 4 lanes)
	kMbeIpuCamRear  = 1, // LNK1: S5K3L6 (2072x1552 or 4208x3120 SGRBG10, CSI port 2, 4 lanes)
};

enum MbeIpuBayerOrder : uint32_t {
	kBayerRGGB = 0,
	kBayerGRBG = 1, // S5K3L6
	kBayerGBRG = 2, // HI846
	kBayerBGGR = 3,
};

enum MbeIpuSelector : uint32_t {
	kMbeIpuSelGetStatus          = 0,  // out: MbeIpuStatusOut
	kMbeIpuSelLoadFwChunk        = 1,  // inScalar[0]=offset, [1]=totalSize; inStruct=bytes
	kMbeIpuSelAuthFw             = 2,  // out: MbeIpuStatusOut
	kMbeIpuSelStartIsys          = 3,  // out: MbeIpuStatusOut
	kMbeIpuSelStopIsys           = 4,  // out: MbeIpuStatusOut
	kMbeIpuSelProbeSensors       = 5,  // out: MbeIpuStatusOut
	kMbeIpuSelCaptureFrame       = 6,  // inScalar[0..5]; out: MbeIpuCaptureInfoOut
	kMbeIpuSelReadFrameChunk     = 7,  // inScalar[0]=offset, [1]=len; outStruct=raw bytes
	kMbeIpuSelStreamStart        = 8,  // inScalar[0]=camId, [1]=fullRes, [2]=exp, [3]=gain, [4]=vcm; out: MbeIpuStreamInfoOut
	kMbeIpuSelStreamWaitFrame    = 9,  // inScalar[0]=timeoutMs; out: MbeIpuFrameReadyOut
	kMbeIpuSelStreamSetControls  = 10, // inScalar[0]=exp, [1]=gain, [2]=vcm (0xFFFFFFFF = unchanged)
	kMbeIpuSelStreamStop         = 11, // inScalar[0]=stopIsysToo; out: MbeIpuStatusOut
	kMbeIpuSelCount              = 12,
};

struct MbeIpuStatusOut {
	uint32_t abiVersion;
	uint32_t fwUploadedSize;
	uint32_t fwTotalSize;
	uint32_t fwPkgDate;

	uint32_t secureMode;
	uint32_t cseAuthed;
	uint32_t isysPowered;
	uint32_t isysSyscomReady;

	uint32_t lastStepError;
	uint32_t lastStepCode;

	uint32_t securityCtl;
	uint32_t pwrState;
	uint32_t isrStatus;
	uint32_t btrsCtrl;
	uint32_t spcStatus;
	uint32_t syscomState;
	uint32_t bootloaderSts;
	uint32_t sku;

	uint16_t frontChipId;
	uint16_t rearChipId;
	uint8_t  frontOk;
	uint8_t  rearOk;
	uint8_t  rearAuxAckMask;
	uint8_t  streamActive;
};

struct MbeIpuCaptureInfoOut {
	uint32_t abiVersion;
	uint32_t camId;
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint32_t frameBytes;
	uint32_t bayerOrder;
	uint32_t bitsPerPixel;

	uint32_t framesRequested;
	uint32_t framesCaptured;
	uint32_t sofCount;
	uint32_t eofCount;

	uint32_t csiErrorMask;
	uint32_t csiSyncMask;
	uint32_t fwError;
	uint32_t fwErrorDetails;
	uint32_t captureStage;
	uint32_t captureError;

	uint32_t nonZeroPixels;
	uint32_t sampleMin;
	uint32_t sampleMax;
	uint32_t sampleMean;
};

struct MbeIpuStreamInfoOut {
	uint32_t abiVersion;
	uint32_t camId;
	uint32_t width;
	uint32_t height;
	uint32_t stride;       // bytes per line (64-byte aligned RAW16)
	uint32_t frameBytes;   // stride * height
	uint32_t slotStride;   // byte offset between ring slots (4 KiB aligned)
	uint32_t numSlots;     // kMbeIpuRingSlots (3)
	uint32_t mapBytes;     // total shared memory size for IOConnectMapMemory
	uint32_t bayerOrder;   // MbeIpuBayerOrder
	uint32_t bitsPerPixel; // 10
	uint32_t stage;
	uint32_t error;        // 0 = OK
};

struct MbeIpuFrameReadyOut {
	uint32_t slotIndex;    // 0 .. numSlots-1
	uint32_t frameSeq;
	uint32_t sofCount;
	uint32_t eofCount;
	uint32_t csiErrorMask;
	uint32_t fwError;
	uint32_t error;        // 0 = OK, 1 = timeout, 2 = stream not active
	uint32_t reserved;
	uint64_t timestampRaw; // IPU6 TSC ticks
};

} // namespace mbeipu
