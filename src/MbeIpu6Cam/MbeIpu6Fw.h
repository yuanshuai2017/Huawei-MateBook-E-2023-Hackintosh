// SPDX-License-Identifier: MIT
// MbeIpu6Fw.h — Intel IPU6EP (Alder Lake-U 8086:465D) CPD parser, internal MMU,
// Buttress CSE secure-mode authentication, ISYS SYSCOM, MCD D-PHY & CSI-2 capture engine.

#pragma once

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <stdint.h>
#include <stddef.h>

#include "MbeIpu6Regs.h"
#include "MbeIpu6UserClient.h"

namespace mbeipu {

// Simple append-only log helper (heap-backed to keep kernel stack tiny)
struct FwLogBuf {
	char  *data;
	size_t cap;
	size_t len;

	void reset();
	void appendf(const char *fmt, ...) __attribute__((format(printf, 2, 3)));
};

// DMA buffer backed by IOBufferMemoryDescriptor (< 4 GiB physical pages)
struct DmaBuf {
	IOBufferMemoryDescriptor *md;
	void                     *virt;
	uint64_t                  phys0;   // valid for single-page / contiguous allocs
	size_t                    size;
	uint32_t                  iova;    // mapped IPU6 MMU 32-bit IOVA (0 if unmapped)
	bool                      prepared;

	void zero() {
		md = nullptr; virt = nullptr; phys0 = 0;
		size = 0; iova = 0; prepared = false;
	}
	bool allocPages(size_t byteSize, bool contiguous);
	void freeBuf();
	void flushCache() const;
};

struct MmuHwDesc {
	uint32_t offset;
	uint32_t infoBits;
	uint8_t  nrL1Streams;
	uint8_t  nrL2Streams;
	uint32_t l1StreamRegOff;
	uint32_t l2StreamRegOff;
	uint8_t  l1BlockSz[32];
	uint8_t  l2BlockSz[32];
};

// Internal 2-level IPU6 MMU (L1 1024 entries x L2 1024 entries x 4 KiB pages)
class Ipu6Mmu {
public:
	static constexpr uint32_t kPageSize   = 4096u;
	static constexpr uint32_t kMaxL2Slots = 64u; // covers first 256 MiB of IOVA

	void initZero();
	bool setup(volatile uint8_t *bar0, bool isPsys, FwLogBuf *log);
	void setBar0(volatile uint8_t *bar0) { fBar0 = bar0; }
	void teardown();

	bool hwInit(FwLogBuf *log);
	void hwCleanup();
	void tlbInvalidate();

	// Map a DmaBuf (scatter-gather 4 KiB pages) into contiguous 32-bit IOVA
	bool mapDmaBuf(DmaBuf *buf, FwLogBuf *log);
	bool mapDmaBufAt(DmaBuf *buf, uint32_t fixedIova, FwLogBuf *log);
	void unmapRange(uint32_t iova, size_t size);

	bool isInitialized() const { return fInitialized; }
	uint32_t l1Pfn() const { return fL1Pfn; }

private:
	bool mapSinglePage(uint32_t iova, uint64_t phys);

	volatile uint8_t *fBar0;
	bool              fInitialized;
	bool              fHwReady;
	bool              fIsPsys;
	uint32_t          fNrMmus;
	MmuHwDesc         fHw[4];

	DmaBuf            fDummyPage;
	DmaBuf            fDummyL2Pt;
	DmaBuf            fL1Pt;
	DmaBuf            fTrashPage;
	DmaBuf            fL2Pts[kMaxL2Slots];

	uint32_t          fDummyPagePte;
	uint32_t          fDummyL2Pte;
	uint32_t          fL1Pfn;
	uint32_t          fNextIova;
	uint32_t          fTrashIova;
};

// Top-level IPU6EP firmware, ISYS SYSCOM, MCD D-PHY & CSI-2 capture manager
class MbeIpu6Fw {
public:
	void initZero();
	bool allocateResources();
	void destroyResources();

	void attachBar0(volatile uint8_t *bar0);
	void snapshotButtressRegs();

	// Upload firmware bytes in chunks from userspace
	bool uploadFwChunk(uint32_t offset, uint32_t totalSize, const uint8_t *bytes, uint32_t chunkLen);

	// Stage 2A-1: Validate CPD + ISYS/PSYS power + PSYS MMU + CSE BOOT_LOAD + AUTH_RUN -> AUTH_DONE
	bool authenticateFirmware();
	// Check live hardware Buttress SEC_CTL after D3hot->D0 or S3 wake; auto-reauth if cached fw exists
	bool ensureAuthenticatedAfterWake(bool *didReauth = nullptr);

	// Stage 2A-2: ISYS power + ISYS MMU + TSC sync + isys_setup_hw + SPC + SYSCOM READY
	bool startIsys();

	// Graceful ISYS SYSCOM close + ISYS power down
	bool stopIsys();

	// Stage 2B: Single-shot capture
	bool beginStreamCapture(uint32_t csiPort, uint32_t nlanes,
	                        uint32_t width, uint32_t height,
	                        MbeIpuCaptureInfoOut *info);
	bool waitAndCaptureFrames(uint32_t csiPort, uint32_t numFrames,
	                          MbeIpuCaptureInfoOut *info);
	void stopStreamFlushAndPhy(uint32_t csiPort, MbeIpuCaptureInfoOut *info);
	void stopStreamClose(MbeIpuCaptureInfoOut *info);

	// Phase 3: Triple-buffered zero-copy 30 fps live streaming
	bool beginLiveStream(uint32_t csiPort, uint32_t nlanes,
	                     uint32_t width, uint32_t height,
	                     MbeIpuStreamInfoOut *info);
	void primeLiveStreamSlots();
	bool waitNextLiveFrame(uint32_t csiPort, uint32_t timeoutMs, MbeIpuFrameReadyOut *out);
	void stopLiveFlushAndPhy(uint32_t csiPort);
	void stopLiveClose();
	IOBufferMemoryDescriptor *rawFrameMemoryDescriptor() const { return fRawFrameBuf.md; }

	// Read captured frame bytes out to userspace
	bool readCapturedFrameChunk(uint32_t offset, uint8_t *dst, uint32_t len, uint32_t *outCopied) const;
	uint32_t capturedFrameBytes() const { return fCapturedBytes; }

	void fillStatus(MbeIpuStatusOut *out, bool bar0Accessible = true) const;
	void copyFwLog(char *dst, size_t dstCap) const;
	FwLogBuf *logBuf() { return &fLog; }

	bool isIsysReady() const { return fIsysSyscomReady; }
	bool isIsysPowered() const { return fIsysPowered; }
	bool isPsysPowered() const { return fPsysPowered; }
	bool isAuthed() const { return fCseAuthed; }
	bool hasFwCached() const { return fFwComplete && (fFwBuf.virt != nullptr); }

private:
	bool validateCpd(const uint8_t *data, size_t len);
	bool createPkgDirOnPsys();
	void freePsysFwMaps();

	bool buttressPower(bool isPsys, bool on);
	bool cseIpcReset();
	bool cseIpcValidityOpen();
	void cseIpcValidityClose();
	bool cseIpcSend(uint32_t cmd, uint32_t cmdSize, uint32_t expectedResp, uint32_t *outResp);
	bool buttressAuthDone() const;
	bool startTscSync();
	void configureVcMechanism();
	void isysSetupHw();
	void isysConfigureSpc();
	bool isysQuerySp() const;
	void isysStartSp();
	bool fwComPrepareAndOpen();
	void fwComCloseAndRelease(bool force);

	// SYSCOM queue primitives
	void *syscomSendGetToken(uint32_t qIdx);
	void  syscomSendPutToken(uint32_t qIdx, void *tok);
	void *syscomRecvGetToken(uint32_t qIdx);
	void  syscomRecvPutToken(uint32_t qIdx);
	bool  sendProxyToken(uint32_t reqId, uint32_t regionIdx, uint32_t offset, uint32_t value);
	bool  sendIsysComplexCmd(uint32_t streamHandle, void *cpuBuf, uint32_t iova, size_t size, uint16_t sendType);
	bool  sendIsysSimpleCmd(uint32_t streamHandle, uint16_t sendType);
	bool  pollIsysResp(Ipu6FwIsysRespInfoAbi *outResp, uint32_t timeoutMs);
	void  drainPendingIsysResps();
	void  configureSafeIwake();

	// MCD D-PHY & CSI-2 RX
	bool     mcdPhySetPower(uint32_t phyId, bool on);
	bool     csi2SetStream(uint32_t port, uint32_t nlanes, bool enable);
	uint32_t readAndClearCsi2Errors(uint32_t port);
	uint32_t readAndClearCsi2Sync(uint32_t port);

	// Capture DMA buffers
	bool ensureCaptureBuffers(uint32_t width, uint32_t height, uint32_t *outStride, uint32_t *outFrameBytes);
	bool ensureLiveRingBuffers(uint32_t width, uint32_t height, uint32_t *outStride,
	                           uint32_t *outFrameBytes, uint32_t *outSlotStride);
	bool queueLiveSlot(uint32_t slotIdx, bool isStart);
	void unmapCaptureBuffers();
	void freeCaptureBuffers();
	void computeFrameStats(uint32_t width, uint32_t height, uint32_t stride, MbeIpuCaptureInfoOut *info);

	volatile uint8_t *fBar0;
	FwLogBuf          fLog;

	// Firmware staging buffer (DmaBuf mapped into PSYS MMU during CSE auth)
	DmaBuf            fFwBuf;
	uint32_t          fFwTotalSize;
	uint32_t          fFwReceived;
	uint32_t          fFwPkgDate;
	bool              fFwComplete;

	// PSYS pkg_dir buffer (for CSE BOOT_LOAD)
	DmaBuf            fPkgDirBuf;

	// ISYS SYSCOM shared DMA buffer
	DmaBuf            fSyscomBuf;
	uint32_t          fSyscomConfigIova;
	Ipu6FwSysQueue   *fSysInQ;
	Ipu6FwSysQueue   *fSysOutQ;
	uint32_t          fSysNumInQ;
	uint32_t          fSysNumOutQ;

	// Stage 2B / Phase 3 ISYS capture & live ring DMA buffers
	DmaBuf            fStreamCfgBuf;
	DmaBuf            fFrameBufSetBuf;
	DmaBuf            fRawFrameBuf;
	uint32_t          fCapturedWidth;
	uint32_t          fCapturedHeight;
	uint32_t          fCapturedStride;
	uint32_t          fCapturedBytes;
	uint32_t          fLiveSlotStride;
	uint32_t          fLiveFrameBytes;
	uint32_t          fLiveFrameSeq;
	uint32_t          fLiveSofCount;
	uint32_t          fLiveEofCount;
	int32_t           fLiveHeldSlot;
	uint32_t          fSensorTypeCounter;
	bool              fStreamOpened;
	bool              fCsi2Active;
	bool              fMcdPhyPowered;

	Ipu6Mmu           fPsysMmu;
	Ipu6Mmu           fIsysMmu;

	bool              fCseIpcReady;
	bool              fCseAuthed;
	bool              fPsysPowered;
	bool              fIsysPowered;
	bool              fIsysSyscomReady;

	uint32_t          fLastStepError;
	uint32_t          fLastStepCode;
	uint32_t          fLastBootloaderSts;

	// Cached Buttress MMIO snapshot for safe status reads while IPU0 is in PCI D3hot
	uint32_t          fCachedSecCtl;
	uint32_t          fCachedPwrState;
	uint32_t          fCachedBtrsCtrl;
	uint32_t          fCachedSku;
};

} // namespace mbeipu
