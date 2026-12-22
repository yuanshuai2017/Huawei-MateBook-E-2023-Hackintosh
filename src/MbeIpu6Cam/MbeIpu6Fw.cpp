// SPDX-License-Identifier: MIT
// MbeIpu6Fw.cpp — Intel IPU6EP (8086:465D) CPD + MMU + Buttress CSE Auth + ISYS SYSCOM

#include "MbeIpu6Fw.h"
#include "MbeIpu6SensorTables.h"

#include <IOKit/IOLib.h>
#include <stdarg.h>
#include <string.h>

#define FWLOG(fmt, ...) IOLog("MbeIpu6Fw: " fmt "\n", ##__VA_ARGS__)

namespace mbeipu {

namespace {

constexpr size_t   kFwLogCap          = 32768u;
constexpr uint32_t kMaxPkgDirEntCnt   = 16u;
constexpr uint32_t kPkgDirEntQwords   = 2u;
constexpr uint32_t kPkgDirHeaderBytes = kMaxPkgDirEntCnt * kPkgDirEntQwords * 8u; // 256 bytes
constexpr uint32_t kMaxManifestSize   = 8192u;
constexpr uint32_t kMaxMetadataSize   = 65536u;
constexpr uint32_t kTrashRangeBytes   = (8u * 1024u * 1024u); // 8 MiB trash range (2048 pages)
constexpr uint32_t kNumIsysStreams    = 12u;                  // IPU6_NONSECURE_STREAM_ID_MAX

// Fixed non-overlapping PSYS MMU IOVA slots (safe across repeated D3/sleep re-authentication)
constexpr uint32_t kPsysIovaFw          = 0x01000000u; // up to 8 MiB
constexpr uint32_t kPsysIovaPkgDir      = 0x01800000u; // up to 1 MiB

// Fixed non-overlapping ISYS MMU IOVA slots (after 8 MiB trash range 0x00010000..0x00810000)
constexpr uint32_t kIsysIovaSyscom      = 0x01000000u; // up to 1 MiB
constexpr uint32_t kIsysIovaStreamCfg   = 0x01100000u; // 64 KiB
constexpr uint32_t kIsysIovaFrameBufSet = 0x01110000u; // 64 KiB
constexpr uint32_t kIsysIovaRawFrame    = 0x02000000u; // up to 64 MiB (covers 4208x3120 RAW16)

static inline uint32_t rd32(volatile uint8_t *base, uint32_t off) {
	return *reinterpret_cast<volatile uint32_t *>(base + off);
}

static inline void wr32(volatile uint8_t *base, uint32_t off, uint32_t val) {
	*reinterpret_cast<volatile uint32_t *>(base + off) = val;
}

static inline void clflushRange(const void *ptr, size_t len) {
	if (!ptr || len == 0) return;
	const uintptr_t start = reinterpret_cast<uintptr_t>(ptr) & ~static_cast<uintptr_t>(63u);
	const uintptr_t end   = reinterpret_cast<uintptr_t>(ptr) + len;
	__asm__ volatile("mfence" ::: "memory");
	for (uintptr_t p = start; p < end; p += 64u) {
		__asm__ volatile("clflush (%0)" :: "r"(p) : "memory");
	}
	__asm__ volatile("mfence" ::: "memory");
}

static inline size_t alignUp(size_t v, size_t a) {
	return (v + a - 1u) & ~(a - 1u);
}

} // namespace

// ---- FwLogBuf ----
void FwLogBuf::reset() {
	len = 0;
	if (data && cap > 0) data[0] = '\0';
}

void FwLogBuf::appendf(const char *fmt, ...) {
	if (!data || cap == 0 || len + 1u >= cap) return;
	va_list ap;
	va_start(ap, fmt);
	const int n = vsnprintf(data + len, cap - len, fmt, ap);
	va_end(ap);
	if (n > 0) {
		const size_t add = static_cast<size_t>(n);
		if (len + add >= cap) len = cap - 1u;
		else len += add;
	}
}

// ---- DmaBuf ----
bool DmaBuf::allocPages(size_t byteSize, bool contiguous) {
	freeBuf();
	if (byteSize == 0) return false;
	const size_t aligned = alignUp(byteSize, 4096u);
	IOOptionBits opts = kIODirectionInOut;
	if (contiguous) opts |= kIOMemoryPhysicallyContiguous;
	// 32-bit physical mask (< 4 GiB, 4 KiB page aligned) — proven KPI on Tahoe 26.7.1
	md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task, opts, aligned, 0x00000000FFFFF000ULL);
	if (!md) return false;
	if (md->prepare(kIODirectionInOut) != kIOReturnSuccess) {
		OSSafeReleaseNULL(md);
		return false;
	}
	prepared = true;
	virt = md->getBytesNoCopy();
	if (!virt) {
		freeBuf();
		return false;
	}
	memset(virt, 0, aligned);
	IOByteCount segLen = 0;
	phys0 = static_cast<uint64_t>(md->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone));
	if (!phys0 || (contiguous && segLen < aligned)) {
		freeBuf();
		return false;
	}
	size = aligned;
	iova = 0;
	flushCache();
	return true;
}

void DmaBuf::freeBuf() {
	if (md) {
		if (prepared) {
			md->complete(kIODirectionInOut);
			prepared = false;
		}
		OSSafeReleaseNULL(md);
	}
	virt  = nullptr;
	phys0 = 0;
	size  = 0;
	iova  = 0;
}

void DmaBuf::flushCache() const {
	if (virt && size > 0) {
		clflushRange(virt, size);
	}
}

// ---- Ipu6Mmu ----
void Ipu6Mmu::initZero() {
	fBar0        = nullptr;
	fInitialized = false;
	fHwReady     = false;
	fIsPsys      = false;
	fNrMmus      = 0;
	memset(fHw, 0, sizeof(fHw));
	fDummyPage.zero();
	fDummyL2Pt.zero();
	fL1Pt.zero();
	fTrashPage.zero();
	for (uint32_t i = 0; i < kMaxL2Slots; ++i) fL2Pts[i].zero();
	fDummyPagePte = 0;
	fDummyL2Pte   = 0;
	fL1Pfn        = 0;
	fNextIova     = 0x00010000u;
	fTrashIova    = 0;
}

bool Ipu6Mmu::setup(volatile uint8_t *bar0, bool isPsys, FwLogBuf *log) {
	if (fInitialized) {
		fBar0 = bar0;
		return true;
	}
	initZero();
	fBar0   = bar0;
	fIsPsys = isPsys;

	// Exact IPU6EP MMU hardware tables from Linux 6.12 ipu6.c
	if (!isPsys) {
		fNrMmus = 3u;
		// ISYS IOMMU0
		fHw[0].offset         = kIpu6IsysIommu0Off;
		fHw[0].infoBits       = kIpu6MmuInfoDestIosf;
		fHw[0].nrL1Streams    = 16;
		fHw[0].nrL2Streams    = 16;
		fHw[0].l1StreamRegOff = kIpu6MmuL1StreamOff;
		fHw[0].l2StreamRegOff = kIpu6MmuL2StreamOff;
		const uint8_t is0L1[16] = { 3, 8, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1 };
		for (int i = 0; i < 16; ++i) { fHw[0].l1BlockSz[i] = is0L1[i]; fHw[0].l2BlockSz[i] = 2; }

		// ISYS IOMMU1
		fHw[1].offset         = kIpu6IsysIommu1Off;
		fHw[1].infoBits       = 0;
		fHw[1].nrL1Streams    = 16;
		fHw[1].nrL2Streams    = 16;
		fHw[1].l1StreamRegOff = kIpu6MmuL1StreamOff;
		fHw[1].l2StreamRegOff = kIpu6MmuL2StreamOff;
		const uint8_t is1L1[16] = { 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1, 4 };
		for (int i = 0; i < 16; ++i) { fHw[1].l1BlockSz[i] = is1L1[i]; fHw[1].l2BlockSz[i] = 2; }

		// ISYS IOMMUI
		fHw[2].offset         = kIpu6IsysIommuIOff;
		fHw[2].infoBits       = 0;
		fHw[2].nrL1Streams    = 0;
		fHw[2].nrL2Streams    = 0;
	} else {
		fNrMmus = 4u;
		// PSYS IOMMU0
		fHw[0].offset         = kIpu6PsysIommu0Off;
		fHw[0].infoBits       = kIpu6MmuInfoDestIosf;
		fHw[0].nrL1Streams    = 16;
		fHw[0].nrL2Streams    = 16;
		fHw[0].l1StreamRegOff = kIpu6MmuL1StreamOff;
		fHw[0].l2StreamRegOff = kIpu6MmuL2StreamOff;
		for (int i = 0; i < 16; ++i) { fHw[0].l1BlockSz[i] = 2; fHw[0].l2BlockSz[i] = 2; }

		// PSYS IOMMU1 (32 streams, L2 offset 0x8C!)
		fHw[1].offset         = kIpu6PsysIommu1Off;
		fHw[1].infoBits       = 0;
		fHw[1].nrL1Streams    = 32;
		fHw[1].nrL2Streams    = 32;
		fHw[1].l1StreamRegOff = kIpu6MmuL1StreamOff;
		fHw[1].l2StreamRegOff = kIpu6PsysMmu1wL2Off;
		const uint8_t ps1L1[32] = {
			1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 10,
			5, 4, 14, 6, 4, 14, 6, 4, 8, 4, 2, 1, 1, 1, 1, 14
		};
		for (int i = 0; i < 32; ++i) { fHw[1].l1BlockSz[i] = ps1L1[i]; fHw[1].l2BlockSz[i] = 2; }

		// PSYS IOMMU1R
		fHw[2].offset         = kIpu6PsysIommu1ROff;
		fHw[2].infoBits       = 0;
		fHw[2].nrL1Streams    = 16;
		fHw[2].nrL2Streams    = 16;
		fHw[2].l1StreamRegOff = kIpu6MmuL1StreamOff;
		fHw[2].l2StreamRegOff = kIpu6MmuL2StreamOff;
		const uint8_t ps1rL1[16] = { 1, 4, 4, 4, 4, 16, 8, 4, 32, 16, 16, 2, 2, 2, 1, 12 };
		for (int i = 0; i < 16; ++i) { fHw[2].l1BlockSz[i] = ps1rL1[i]; fHw[2].l2BlockSz[i] = 2; }

		// PSYS IOMMUI
		fHw[3].offset         = kIpu6PsysIommuIOff;
		fHw[3].infoBits       = 0;
		fHw[3].nrL1Streams    = 0;
		fHw[3].nrL2Streams    = 0;
	}

	if (!fDummyPage.allocPages(kPageSize, true) ||
	    !fDummyL2Pt.allocPages(kPageSize, true) ||
	    !fL1Pt.allocPages(kPageSize, true) ||
	    !fTrashPage.allocPages(kPageSize, true)) {
		if (log) log->appendf("  [MMU %s] failed to allocate base page tables\n", isPsys ? "PSYS" : "ISYS");
		teardown();
		return false;
	}

	fDummyPagePte = static_cast<uint32_t>(fDummyPage.phys0 >> 12);
	fDummyL2Pte   = static_cast<uint32_t>(fDummyL2Pt.phys0 >> 12);
	fL1Pfn        = static_cast<uint32_t>(fL1Pt.phys0 >> 12);

	uint32_t *dummyL2 = static_cast<uint32_t *>(fDummyL2Pt.virt);
	uint32_t *l1      = static_cast<uint32_t *>(fL1Pt.virt);
	for (uint32_t i = 0; i < 1024u; ++i) {
		dummyL2[i] = fDummyPagePte;
		l1[i]      = fDummyL2Pte;
	}
	fDummyL2Pt.flushCache();
	fL1Pt.flushCache();

	// Reserve & map 8 MiB trash buffer (2048 pages all pointing to fTrashPage)
	fNextIova  = 0x00010000u;
	fTrashIova = fNextIova;
	const uint32_t trashPages = kTrashRangeBytes / kPageSize;
	for (uint32_t i = 0; i < trashPages; ++i) {
		if (!mapSinglePage(fTrashIova + i * kPageSize, fTrashPage.phys0)) {
			if (log) log->appendf("  [MMU %s] failed to map trash buffer at page %u\n",
			                      isPsys ? "PSYS" : "ISYS", i);
			teardown();
			return false;
		}
	}
	fNextIova += kTrashRangeBytes;
	fInitialized = true;

	if (log) {
		log->appendf("  [MMU %s] setup OK: l1Phys=0x%llx(pfn=0x%x) dummyL2=0x%llx trashIova=0x%x nextIova=0x%x\n",
		             isPsys ? "PSYS" : "ISYS",
		             static_cast<unsigned long long>(fL1Pt.phys0), fL1Pfn,
		             static_cast<unsigned long long>(fDummyL2Pt.phys0),
		             fTrashIova, fNextIova);
	}
	return true;
}

void Ipu6Mmu::teardown() {
	hwCleanup();
	for (uint32_t i = 0; i < kMaxL2Slots; ++i) {
		fL2Pts[i].freeBuf();
	}
	fTrashPage.freeBuf();
	fL1Pt.freeBuf();
	fDummyL2Pt.freeBuf();
	fDummyPage.freeBuf();
	fInitialized = false;
}

bool Ipu6Mmu::mapSinglePage(uint32_t iova, uint64_t phys) {
	const uint32_t l1Idx = iova >> 22;
	const uint32_t l2Idx = (iova >> 12) & 0x3FFu;
	if (l1Idx >= kMaxL2Slots) return false;

	uint32_t *l1 = static_cast<uint32_t *>(fL1Pt.virt);
	if (l1[l1Idx] == fDummyL2Pte) {
		if (!fL2Pts[l1Idx].allocPages(kPageSize, true)) return false;
		uint32_t *newL2 = static_cast<uint32_t *>(fL2Pts[l1Idx].virt);
		for (uint32_t i = 0; i < 1024u; ++i) newL2[i] = fDummyPagePte;
		fL2Pts[l1Idx].flushCache();
		l1[l1Idx] = static_cast<uint32_t>(fL2Pts[l1Idx].phys0 >> 12);
		clflushRange(&l1[l1Idx], sizeof(uint32_t));
	}
	uint32_t *l2 = static_cast<uint32_t *>(fL2Pts[l1Idx].virt);
	l2[l2Idx] = static_cast<uint32_t>(phys >> 12);
	clflushRange(&l2[l2Idx], sizeof(uint32_t));
	return true;
}

bool Ipu6Mmu::mapDmaBufAt(DmaBuf *buf, uint32_t fixedIova, FwLogBuf *log) {
	if (!fInitialized || !buf || !buf->md || buf->size == 0 || (fixedIova & 0xFFFu) != 0) {
		return false;
	}
	const uint32_t nPages = static_cast<uint32_t>(buf->size / kPageSize);
	const uint32_t baseIova = fixedIova;

	for (uint32_t i = 0; i < nPages; ++i) {
		IOByteCount segLen = 0;
		const uint64_t phys = static_cast<uint64_t>(
		    buf->md->getPhysicalSegment(static_cast<IOByteCount>(i) * kPageSize,
		                                &segLen, kIOMemoryMapperNone));
		if (!phys || (phys & 0xFFFULL) != 0) {
			if (log) log->appendf("  [MMU %s] invalid phys segment at page %u (phys=0x%llx)\n",
			                      fIsPsys ? "PSYS" : "ISYS", i,
			                      static_cast<unsigned long long>(phys));
			unmapRange(baseIova, static_cast<size_t>(i) * kPageSize);
			return false;
		}
		if (!mapSinglePage(baseIova + i * kPageSize, phys)) {
			if (log) log->appendf("  [MMU %s] mapSinglePage failed at iova=0x%x\n",
			                      fIsPsys ? "PSYS" : "ISYS", baseIova + i * kPageSize);
			unmapRange(baseIova, static_cast<size_t>(i) * kPageSize);
			return false;
		}
	}
	buf->flushCache();
	buf->iova = baseIova;
	tlbInvalidate();

	if (log) {
		log->appendf("  [MMU %s] mapped %u pages (%zu B) -> IOVA 0x%08x..0x%08x (phys0=0x%llx)\n",
		             fIsPsys ? "PSYS" : "ISYS", nPages, buf->size,
		             baseIova, baseIova + nPages * kPageSize,
		             static_cast<unsigned long long>(buf->phys0));
	}
	return true;
}

bool Ipu6Mmu::mapDmaBuf(DmaBuf *buf, FwLogBuf *log) {
	if (!fInitialized || !buf || !buf->md || buf->size == 0) return false;
	const uint32_t nPages = static_cast<uint32_t>(buf->size / kPageSize);
	const uint32_t baseIova = fNextIova;
	if (!mapDmaBufAt(buf, baseIova, log)) return false;
	fNextIova += nPages * kPageSize;
	return true;
}

void Ipu6Mmu::unmapRange(uint32_t iova, size_t size) {
	if (!fInitialized || iova == 0 || size == 0) return;
	const uint32_t nPages = static_cast<uint32_t>(alignUp(size, kPageSize) / kPageSize);
	for (uint32_t i = 0; i < nPages; ++i) {
		const uint32_t cur = iova + i * kPageSize;
		const uint32_t l1Idx = cur >> 22;
		const uint32_t l2Idx = (cur >> 12) & 0x3FFu;
		if (l1Idx < kMaxL2Slots && fL2Pts[l1Idx].virt) {
			uint32_t *l2 = static_cast<uint32_t *>(fL2Pts[l1Idx].virt);
			l2[l2Idx] = fDummyPagePte;
			clflushRange(&l2[l2Idx], sizeof(uint32_t));
		}
	}
	tlbInvalidate();
}

bool Ipu6Mmu::hwInit(FwLogBuf *log) {
	if (!fInitialized || !fBar0) return false;
	for (uint32_t i = 0; i < fNrMmus; ++i) {
		const MmuHwDesc &h = fHw[i];
		wr32(fBar0, h.offset + kIpu6MmuRegL1Phys, fL1Pfn);
		wr32(fBar0, h.offset + kIpu6MmuRegInfo, h.infoBits);

		uint32_t blockAddr = 0;
		for (uint8_t j = 0; j < h.nrL1Streams; ++j) {
			wr32(fBar0, h.offset + h.l1StreamRegOff + static_cast<uint32_t>(j) * 4u, blockAddr);
			blockAddr += h.l1BlockSz[j];
		}
		blockAddr = 0;
		for (uint8_t j = 0; j < h.nrL2Streams; ++j) {
			wr32(fBar0, h.offset + h.l2StreamRegOff + static_cast<uint32_t>(j) * 4u, blockAddr);
			blockAddr += h.l2BlockSz[j];
		}
	}
	fHwReady = true;
	tlbInvalidate();
	if (log) {
		const uint32_t rb = rd32(fBar0, fHw[0].offset + kIpu6MmuRegL1Phys);
		log->appendf("  [MMU %s] hwInit OK (nr=%u, iommu0 L1_PHYS readback=0x%x expect=0x%x)\n",
		             fIsPsys ? "PSYS" : "ISYS", fNrMmus, rb, fL1Pfn);
	}
	return true;
}

void Ipu6Mmu::hwCleanup() {
	fHwReady = false;
}

void Ipu6Mmu::tlbInvalidate() {
	if (!fHwReady || !fBar0) return;
	for (uint32_t i = 0; i < fNrMmus; ++i) {
		wr32(fBar0, fHw[i].offset + kIpu6MmuRegTlbInv, 0xFFFFFFFFu);
		__asm__ volatile("mfence" ::: "memory");
	}
}

// ---- MbeIpu6Fw ----
void MbeIpu6Fw::initZero() {
	fBar0 = nullptr;
	fLog.data = nullptr; fLog.cap = 0; fLog.len = 0;
	fFwBuf.zero();
	fFwTotalSize = 0; fFwReceived = 0; fFwPkgDate = 0; fFwComplete = false;
	fPkgDirBuf.zero();
	fSyscomBuf.zero();
	fSyscomConfigIova  = 0;
	fSysInQ            = nullptr;
	fSysOutQ           = nullptr;
	fSysNumInQ         = 0;
	fSysNumOutQ        = 0;
	fStreamCfgBuf.zero();
	fFrameBufSetBuf.zero();
	fRawFrameBuf.zero();
	fCapturedWidth     = 0;
	fCapturedHeight    = 0;
	fCapturedStride    = 0;
	fCapturedBytes     = 0;
	fLiveSlotStride    = 0;
	fLiveFrameBytes    = 0;
	fLiveFrameSeq      = 0;
	fLiveSofCount      = 0;
	fLiveEofCount      = 0;
	fLiveHeldSlot      = -1;
	fSensorTypeCounter = kIsysSensorTypeStart;
	fStreamOpened      = false;
	fCsi2Active        = false;
	fMcdPhyPowered     = false;
	fPsysMmu.initZero();
	fIsysMmu.initZero();
	fCseIpcReady       = false;
	fCseAuthed         = false;
	fPsysPowered       = false;
	fIsysPowered       = false;
	fIsysSyscomReady   = false;
	fLastStepError     = 0;
	fLastStepCode      = 0;
	fLastBootloaderSts = 0;
	fCachedSecCtl      = 0;
	fCachedPwrState    = 0;
	fCachedBtrsCtrl    = 0;
	fCachedSku         = 0;
}

bool MbeIpu6Fw::allocateResources() {
	fLog.data = static_cast<char *>(IOMalloc(kFwLogCap));
	if (!fLog.data) return false;
	fLog.cap = kFwLogCap;
	fLog.reset();
	fLog.appendf("MbeIpu6Fw Stage 2B engine initialized (awaiting userspace command)\n");
	return true;
}

void MbeIpu6Fw::destroyResources() {
	if (fIsysSyscomReady || fIsysPowered) {
		(void)stopIsys();
	}
	freeCaptureBuffers();
	freePsysFwMaps();
	fIsysMmu.teardown();
	fPsysMmu.teardown();
	fFwBuf.freeBuf();
	if (fLog.data) {
		IOFree(fLog.data, kFwLogCap);
		fLog.data = nullptr;
		fLog.cap  = 0;
		fLog.len  = 0;
	}
}

void MbeIpu6Fw::attachBar0(volatile uint8_t *bar0) {
	fBar0 = bar0;
	fPsysMmu.setBar0(bar0);
	fIsysMmu.setBar0(bar0);
	if (fBar0) {
		snapshotButtressRegs();
		fCseAuthed = buttressAuthDone();
	}
}

void MbeIpu6Fw::snapshotButtressRegs() {
	if (!fBar0) return;
	const uint32_t sec = rd32(fBar0, kIpu6BtrsSecurityCtl);
	if (sec != 0xFFFFFFFFu) {
		fCachedSecCtl   = sec;
		fCachedPwrState = rd32(fBar0, kIpu6BtrsPwrState);
		fCachedBtrsCtrl = rd32(fBar0, kIpu6BtrsCtrl);
		fCachedSku      = rd32(fBar0, kIpu6BtrsSku);
	}
}

bool MbeIpu6Fw::uploadFwChunk(uint32_t offset, uint32_t totalSize,
                              const uint8_t *bytes, uint32_t chunkLen) {
	if (!bytes || chunkLen == 0 || totalSize < 64u || totalSize > kMbeIpuMaxFwSize) {
		fLastStepError = 1;
		fLastStepCode  = 101;
		return false;
	}
	if (offset > totalSize || chunkLen > totalSize - offset) {
		fLastStepError = 2;
		fLastStepCode  = 102;
		return false;
	}
	if (offset == 0) {
		// Starting a fresh firmware upload: release any previous PSYS maps first
		freePsysFwMaps();
		fFwBuf.freeBuf();
		fFwTotalSize = 0;
		fFwReceived  = 0;
		fFwPkgDate   = 0;
		fFwComplete  = false;
		if (!fFwBuf.allocPages(totalSize, false)) {
			fLastStepError = 3;
			fLastStepCode  = 103;
			fLog.appendf("[UPLOAD] failed to alloc %u bytes DmaBuf\n", totalSize);
			return false;
		}
		fFwTotalSize = totalSize;
		fLog.reset();
		fLog.appendf("[UPLOAD] allocated %zu B DmaBuf for fw (%u B)\n", fFwBuf.size, totalSize);
	} else {
		if (!fFwBuf.virt || totalSize != fFwTotalSize) {
			fLastStepError = 4;
			fLastStepCode  = 104;
			return false;
		}
	}

	uint8_t *dst = static_cast<uint8_t *>(fFwBuf.virt);
	memcpy(dst + offset, bytes, chunkLen);
	const uint32_t endOff = offset + chunkLen;
	if (endOff > fFwReceived) fFwReceived = endOff;
	if (fFwReceived == fFwTotalSize) {
		fFwBuf.flushCache();
		fFwComplete = true;
		fLog.appendf("[UPLOAD] complete (%u / %u B, cache flushed)\n", fFwReceived, fFwTotalSize);
	}
	fLastStepError = 0;
	fLastStepCode  = 100;
	return true;
}

bool MbeIpu6Fw::validateCpd(const uint8_t *data, size_t len) {
	if (!data || len < sizeof(Ipu6CpdHdr)) return false;
	const auto *hdr = reinterpret_cast<const Ipu6CpdHdr *>(data);
	if (hdr->hdr_mark != kCpdHdrMark || hdr->ent_cnt < 3u) {
		fLog.appendf("[CPD] bad magic=0x%08x or ent_cnt=%u\n", hdr->hdr_mark, hdr->ent_cnt);
		return false;
	}
	if (len < hdr->hdr_len || (len - hdr->hdr_len) / sizeof(Ipu6CpdEnt) < hdr->ent_cnt) {
		fLog.appendf("[CPD] header truncated\n");
		return false;
	}
	const auto *ents = reinterpret_cast<const Ipu6CpdEnt *>(data + hdr->hdr_len);
	for (uint32_t i = 0; i < hdr->ent_cnt; ++i) {
		if (ents[i].offset > len || ents[i].len > len - ents[i].offset) {
			fLog.appendf("[CPD] entry %u out of bounds\n", i);
			return false;
		}
	}
	// Manifest (0)
	if (ents[0].len > kMaxManifestSize) {
		fLog.appendf("[CPD] manifest too large (%u)\n", ents[0].len);
		return false;
	}
	// Metadata (1)
	const uint32_t metOff = ents[1].offset;
	const uint32_t metLen = ents[1].len;
	if (metLen < sizeof(Ipu6CpdMetaExtn) || metLen > kMaxMetadataSize) {
		fLog.appendf("[CPD] bad metadata size (%u)\n", metLen);
		return false;
	}
	const auto *extn = reinterpret_cast<const Ipu6CpdMetaExtn *>(data + metOff);
	if (extn->extn_type != kCpdMetaExtnTypeIunit || extn->img_type != kCpdMetaImgMainFw) {
		fLog.appendf("[CPD] bad metadata extn=0x%x img=%u\n", extn->extn_type, extn->img_type);
		return false;
	}
	if ((metLen - sizeof(Ipu6CpdMetaExtn)) % sizeof(Ipu6CpdMetaCmpnt) != 0) {
		fLog.appendf("[CPD] metadata component size mismatch\n");
		return false;
	}
	// Moduledata (2)
	const uint32_t modOff = ents[2].offset;
	const uint32_t modLen = ents[2].len;
	if (modLen < sizeof(Ipu6CpdModuleDataHdr)) {
		fLog.appendf("[CPD] moduledata too small\n");
		return false;
	}
	const auto *modHdr = reinterpret_cast<const Ipu6CpdModuleDataHdr *>(data + modOff);
	if (modLen < modHdr->hdr_len + sizeof(Ipu6CpdHdr)) {
		fLog.appendf("[CPD] moduledata hdr_len invalid\n");
		return false;
	}
	const auto *innerHdr = reinterpret_cast<const Ipu6CpdHdr *>(data + modOff + modHdr->hdr_len);
	const uint32_t nMetaCmpnt = static_cast<uint32_t>((metLen - sizeof(Ipu6CpdMetaExtn)) / sizeof(Ipu6CpdMetaCmpnt));
	if (innerHdr->ent_cnt == 0 || innerHdr->ent_cnt >= kMaxPkgDirEntCnt || innerHdr->ent_cnt > nMetaCmpnt) {
		fLog.appendf("[CPD] inner ent_cnt=%u vs meta=%u invalid\n", innerHdr->ent_cnt, nMetaCmpnt);
		return false;
	}
	fFwPkgDate = modHdr->fw_pkg_date;
	fLog.appendf("[CPD] VALID: pkgDate=0x%08x plat=%u man=%u B met=%u B mod=%u B innerCmpnts=%u\n",
	             fFwPkgDate, modHdr->target_platform_type, ents[0].len, metLen, modLen, innerHdr->ent_cnt);
	return true;
}

bool MbeIpu6Fw::createPkgDirOnPsys() {
	if (!fFwBuf.virt || !fFwComplete) return false;
	freePsysFwMaps();
	if (!fPsysMmu.mapDmaBufAt(&fFwBuf, kPsysIovaFw, &fLog)) return false;

	const uint8_t *src = static_cast<const uint8_t *>(fFwBuf.virt);
	const auto *hdr    = reinterpret_cast<const Ipu6CpdHdr *>(src);
	const auto *ents   = reinterpret_cast<const Ipu6CpdEnt *>(src + hdr->hdr_len);
	const auto &manEnt = ents[0];
	const auto &metEnt = ents[1];
	const auto &modEnt = ents[2];

	const size_t pkgDirSize = kPkgDirHeaderBytes + manEnt.len + metEnt.len;
	if (!fPkgDirBuf.allocPages(pkgDirSize, false)) {
		fLog.appendf("[CPD] failed to alloc pkg_dir (%zu B)\n", pkgDirSize);
		return false;
	}

	uint64_t *pkgDir = static_cast<uint64_t *>(fPkgDirBuf.virt);
	const uint8_t *modData = src + modEnt.offset;
	const auto *modHdr     = reinterpret_cast<const Ipu6CpdModuleDataHdr *>(modData);
	const auto *dirHdr     = reinterpret_cast<const Ipu6CpdHdr *>(modData + modHdr->hdr_len);
	const auto *dirEnts    = reinterpret_cast<const Ipu6CpdEnt *>(
	    reinterpret_cast<const uint8_t *>(dirHdr) + dirHdr->hdr_len);
	const uint8_t *metData = src + metEnt.offset;

	const uint64_t modBaseIova = static_cast<uint64_t>(fFwBuf.iova) + modEnt.offset;

	pkgDir[0] = kPkgDirHdrMark;
	pkgDir[1] = static_cast<uint64_t>(dirHdr->ent_cnt) + 1ULL;

	for (uint32_t i = 0; i < dirHdr->ent_cnt; ++i) {
		const auto *cmpnt = reinterpret_cast<const Ipu6CpdMetaCmpnt *>(
		    metData + sizeof(Ipu6CpdMetaExtn) + static_cast<size_t>(i) * sizeof(Ipu6CpdMetaCmpnt));
		const uint64_t entryAddr = modBaseIova + dirEnts[i].offset;
		const uint64_t entryMeta =
		    (static_cast<uint64_t>(dirEnts[i].len) & 0xFFFFFFULL) |
		    ((static_cast<uint64_t>(cmpnt->ver) & 0xFFFFULL) << 32) |
		    ((static_cast<uint64_t>(cmpnt->id) & 0x7FULL) << 48);
		pkgDir[2u * (1u + i) + 0u] = entryAddr;
		pkgDir[2u * (1u + i) + 1u] = entryMeta;
	}

	// Copy manifest right after 256-byte pkg_dir header, then metadata after manifest
	uint8_t *pos = static_cast<uint8_t *>(fPkgDirBuf.virt) + kPkgDirHeaderBytes;
	memcpy(pos, src + manEnt.offset, manEnt.len);
	pos += manEnt.len;
	memcpy(pos, src + metEnt.offset, metEnt.len);
	fPkgDirBuf.flushCache();

	if (!fPsysMmu.mapDmaBufAt(&fPkgDirBuf, kPsysIovaPkgDir, &fLog)) {
		fPkgDirBuf.freeBuf();
		return false;
	}
	fLog.appendf("[CPD] pkg_dir built (%zu B, %u entries) at PSYS IOVA 0x%08x\n",
	             pkgDirSize, dirHdr->ent_cnt, fPkgDirBuf.iova);
	return true;
}

void MbeIpu6Fw::freePsysFwMaps() {
	if (fPkgDirBuf.iova) {
		fPsysMmu.unmapRange(fPkgDirBuf.iova, fPkgDirBuf.size);
		fPkgDirBuf.iova = 0;
	}
	fPkgDirBuf.freeBuf();
	if (fFwBuf.iova) {
		fPsysMmu.unmapRange(fFwBuf.iova, fFwBuf.size);
		fFwBuf.iova = 0;
	}
}

bool MbeIpu6Fw::buttressPower(bool isPsys, bool on) {
	if (!fBar0) return false;
	const uint32_t freqReg  = isPsys ? kIpu6BtrsPsFreqCtl : kIpu6BtrsIsFreqCtl;
	const uint32_t freqVal  = on ? (isPsys ? kIpu6PsFreqCtlOnVal : kIpu6IsFreqCtlOnVal) : 0u;
	const uint32_t pwrMask  = isPsys ? kIpu6PwrStatePsMask : kIpu6PwrStateIsMask;
	const uint32_t pwrShift = isPsys ? kIpu6PwrStatePsShift : kIpu6PwrStateIsShift;
	const uint32_t wantSts  = (on ? kIpu6PwrStateUpDone : kIpu6PwrStateDnDone) << pwrShift;

	wr32(fBar0, freqReg, freqVal);

	uint32_t val = 0;
	for (int i = 0; i < 5000; ++i) {
		val = rd32(fBar0, kIpu6BtrsPwrState);
		if ((val & pwrMask) == wantSts) {
			if (isPsys) fPsysPowered = on;
			else        fIsysPowered = on;
			fLog.appendf("  [PWR %s] %s OK (freqCtl=0x%08x pwrState=0x%08x, %d polls)\n",
			             isPsys ? "PSYS" : "ISYS", on ? "ON" : "OFF", freqVal, val, i);
			return true;
		}
		IODelay(100);
	}
	fLog.appendf("  [PWR %s] %s TIMEOUT (freqCtl=0x%08x pwrState=0x%08x want=0x%x)\n",
	             isPsys ? "PSYS" : "ISYS", on ? "ON" : "OFF", freqVal, val, wantSts);
	return false;
}

bool MbeIpu6Fw::buttressAuthDone() const {
	if (!fBar0) return false;
	const uint32_t sec = rd32(fBar0, kIpu6BtrsSecurityCtl);
	if (sec == 0xFFFFFFFFu) return false;
	if ((sec & kIpu6SecFwSecureMode) == 0) return true;
	return (sec & kIpu6SecFwSetupMask) == kIpu6SecAuthDone;
}

// Exact Linux 6.12 ipu6_buttress_ipc_reset state machine
bool MbeIpu6Fw::cseIpcReset() {
	if (!fBar0) return false;
	const uint32_t sec = rd32(fBar0, kIpu6BtrsSecurityCtl);
	if ((sec & kIpu6SecFwSecureMode) == 0) {
		fCseIpcReady = true;
		return true;
	}

	constexpr uint32_t ENTRY = kIpu6CsrRstPhase1;
	constexpr uint32_t EXIT  = kIpu6CsrRstPhase2;
	constexpr uint32_t QUERY = kIpu6CsrQueryRstPhase;
	constexpr uint32_t kCsrClr = kIpu6CsrDeassertValid | kIpu6CsrAckValid |
	                             kIpu6CsrAssertValidReq | QUERY;

	for (int attempt = 0; attempt < 4; ++attempt) {
		// Clear-by-1 incoming CSR, then assert ENTRY on outgoing CSR
		uint32_t val = rd32(fBar0, kIpu6BtrsCse2IuCsr);
		wr32(fBar0, kIpu6BtrsCse2IuCsr, val);
		wr32(fBar0, kIpu6BtrsIu2CseCsr, ENTRY);

		for (int retry = 0; retry < 2000; ++retry) {
			IODelay(450);
			val = rd32(fBar0, kIpu6BtrsCse2IuCsr);
			switch (val) {
			case ENTRY | EXIT:
			case ENTRY | EXIT | QUERY:
				wr32(fBar0, kIpu6BtrsCse2IuCsr, ENTRY | EXIT);
				wr32(fBar0, kIpu6BtrsIu2CseCsr, QUERY);
				break;
			case ENTRY:
			case ENTRY | QUERY:
				wr32(fBar0, kIpu6BtrsCse2IuCsr, ENTRY | QUERY);
				wr32(fBar0, kIpu6BtrsIu2CseCsr, ENTRY);
				break;
			case EXIT:
			case EXIT | QUERY:
				wr32(fBar0, kIpu6BtrsCse2IuCsr, EXIT);
				wr32(fBar0, kIpu6BtrsCse2IuDb0, 0);
				wr32(fBar0, kIpu6BtrsCse2IuCsr, kCsrClr);
				wr32(fBar0, kIpu6BtrsIu2CseCsr, EXIT);
				IODelay(250);
				val = rd32(fBar0, kIpu6BtrsCse2IuCsr);
				if (val & QUERY) break;
				fCseIpcReady = true;
				fLog.appendf("  [CSE] IPC reset OK (attempt=%d polls=%d csr_in=0x%x)\n",
				             attempt, retry, val);
				return true;
			case QUERY:
				wr32(fBar0, kIpu6BtrsCse2IuCsr, QUERY);
				wr32(fBar0, kIpu6BtrsIu2CseCsr, ENTRY);
				break;
			default:
				break;
			}
		}
		fLog.appendf("  [CSE] IPC reset attempt %d timed out (csr_in=0x%x)\n", attempt, val);
	}
	return false;
}

bool MbeIpu6Fw::cseIpcValidityOpen() {
	wr32(fBar0, kIpu6BtrsIu2CseCsr, kIpu6CsrAssertValidReq);
	uint32_t val = 0;
	for (int i = 0; i < 5000; ++i) {
		val = rd32(fBar0, kIpu6BtrsCse2IuCsr);
		if (val & kIpu6CsrAckValid) return true;
		IODelay(200);
	}
	fLog.appendf("  [CSE] validity open timeout (csr_in=0x%x)\n", val);
	cseIpcValidityClose();
	return false;
}

void MbeIpu6Fw::cseIpcValidityClose() {
	wr32(fBar0, kIpu6BtrsIu2CseCsr, kIpu6CsrDeassertValid);
}

// Pure polling CSE IPC send/recv using raw BUTTRESS_REG_ISR_STATUS (ISR_ENABLE stays 0 = zero IRQ storm!)
bool MbeIpu6Fw::cseIpcSend(uint32_t cmd, uint32_t cmdSize, uint32_t expectedResp, uint32_t *outResp) {
	if (!cseIpcValidityOpen()) return false;

	// Clear any stale CSE ISR status bits before sending
	wr32(fBar0, kIpu6BtrsIsrEnable, 0);
	wr32(fBar0, kIpu6BtrsIsrClear, kIpu6IsrIpcDoneByCse | kIpu6IsrIpcFromCseWait);

	bool ok = false;
	for (int attempt = 0; attempt < 2 && !ok; ++attempt) {
		wr32(fBar0, kIpu6BtrsIu2CseData0, cmd);
		wr32(fBar0, kIpu6BtrsIu2CseDb0, kIpu6Iu2CseDb0Busy | cmdSize);

		// Wait up to 1000ms for IPC_EXEC_DONE_BY_CSE (and also notice if recv arrives together)
		bool txDone = false;
		bool rxDone = false;
		uint32_t rxData = 0;

		for (int t = 0; t < 2000; ++t) {
			const uint32_t isr = rd32(fBar0, kIpu6BtrsIsrStatus);
			if (isr & (kIpu6IsrIpcDoneByCse | kIpu6IsrIpcFromCseWait)) {
				wr32(fBar0, kIpu6BtrsIsrClear, isr & (kIpu6IsrIpcDoneByCse | kIpu6IsrIpcFromCseWait));
				if (isr & kIpu6IsrIpcDoneByCse) txDone = true;
				if (isr & kIpu6IsrIpcFromCseWait) {
					rxData = rd32(fBar0, kIpu6BtrsCse2IuData0);
					wr32(fBar0, kIpu6BtrsCse2IuDb0, 0);
					rxDone = true;
				}
				if (txDone && rxDone) break;
			}
			// Fallback check: DB0 busy cleared by CSE
			if (!txDone && (rd32(fBar0, kIpu6BtrsIu2CseDb0) & kIpu6Iu2CseDb0Busy) == 0) {
				txDone = true;
			}
			if (txDone && !rxDone && (rd32(fBar0, kIpu6BtrsCse2IuDb0) & kIpu6Iu2CseDb0Busy) != 0) {
				rxData = rd32(fBar0, kIpu6BtrsCse2IuData0);
				wr32(fBar0, kIpu6BtrsCse2IuDb0, 0);
				rxDone = true;
				break;
			}
			IODelay(500);
		}

		if (!txDone) {
			fLog.appendf("  [CSE] cmd=0x%x attempt=%d TX timeout (isr=0x%x db0=0x%x)\n",
			             cmd, attempt, rd32(fBar0, kIpu6BtrsIsrStatus), rd32(fBar0, kIpu6BtrsIu2CseDb0));
			wr32(fBar0, kIpu6BtrsIu2CseDb0, 0);
			continue;
		}
		if (!rxDone) {
			// Wait an additional 1000ms for response
			for (int t = 0; t < 2000; ++t) {
				const uint32_t isr = rd32(fBar0, kIpu6BtrsIsrStatus);
				if (isr & kIpu6IsrIpcFromCseWait) {
					wr32(fBar0, kIpu6BtrsIsrClear, kIpu6IsrIpcFromCseWait);
					rxData = rd32(fBar0, kIpu6BtrsCse2IuData0);
					wr32(fBar0, kIpu6BtrsCse2IuDb0, 0);
					rxDone = true;
					break;
				}
				if ((rd32(fBar0, kIpu6BtrsCse2IuDb0) & kIpu6Iu2CseDb0Busy) != 0) {
					rxData = rd32(fBar0, kIpu6BtrsCse2IuData0);
					wr32(fBar0, kIpu6BtrsCse2IuDb0, 0);
					rxDone = true;
					break;
				}
				IODelay(500);
			}
		}

		if (!rxDone) {
			fLog.appendf("  [CSE] cmd=0x%x RX timeout (isr=0x%x cseDb0=0x%x)\n",
			             cmd, rd32(fBar0, kIpu6BtrsIsrStatus), rd32(fBar0, kIpu6BtrsCse2IuDb0));
			break;
		}
		if (outResp) *outResp = rxData;
		if ((rxData & kIpu6IpcNackMask) == kIpu6IpcNack) {
			fLog.appendf("  [CSE] cmd=0x%x NACK (resp=0x%x)\n", cmd, rxData);
			break;
		}
		if (rxData != expectedResp) {
			fLog.appendf("  [CSE] cmd=0x%x unexpected resp=0x%x (expect=0x%x)\n", cmd, rxData, expectedResp);
			break;
		}
		fLog.appendf("  [CSE] cmd=0x%x -> resp=0x%x OK\n", cmd, rxData);
		ok = true;
	}

	cseIpcValidityClose();
	return ok;
}

void MbeIpu6Fw::configureVcMechanism() {
	if (!fBar0) return;
	uint32_t val = rd32(fBar0, kIpu6BtrsCtrl);
	val &= ~(kIpu6BtrsCtrlStallVc0 | kIpu6BtrsCtrlStallVc1);
	wr32(fBar0, kIpu6BtrsCtrl, val);
}

bool MbeIpu6Fw::authenticateFirmware() {
	fLastStepError = 0;
	fLastStepCode  = 200;
	if (!fBar0) {
		fLastStepError = 1; fLastStepCode = 201;
		return false;
	}
	if (!fFwComplete || !fFwBuf.virt) {
		fLog.appendf("[AUTH] no complete firmware uploaded yet\n");
		fLastStepError = 2; fLastStepCode = 202;
		return false;
	}

	fLog.appendf("\n=== Stage 2A-1: CPD Validation + CSE Authentication ===\n");
	if (!validateCpd(static_cast<const uint8_t *>(fFwBuf.virt), fFwTotalSize)) {
		fLastStepError = 3; fLastStepCode = 203;
		return false;
	}

	if (buttressAuthDone()) {
		fCseAuthed = true;
		configureVcMechanism();
		fLog.appendf("[AUTH] already authenticated (SEC_CTL=0x%08x)\n",
		             rd32(fBar0, kIpu6BtrsSecurityCtl));
		return true;
	}

	// Ensure Buttress ISR_ENABLE is 0 (polling mode, zero IRQ risk) and clear stale status
	wr32(fBar0, kIpu6BtrsIsrEnable, 0);
	wr32(fBar0, kIpu6BtrsIsrClear, 0xFFFFFFFFu);

	// Step 1: CSE IPC reset handshake
	if (!fCseIpcReady) {
		if (!cseIpcReset()) {
			fLastStepError = 4; fLastStepCode = 204;
			return false;
		}
	}

	// Step 2: Setup PSYS MMU & power up ISYS FIRST, then PSYS!
	// Matches Linux 6.12 ipu6.c where psys->dev.parent = &isys->auxdev.dev:
	// IPU6EP silicon requires ISYS power domain UP before PSYS UP/DOWN transitions.
	if (!fPsysMmu.setup(fBar0, true, &fLog)) {
		fLastStepError = 5; fLastStepCode = 205;
		return false;
	}
	if (!buttressPower(false, true)) {
		fLastStepError = 60; fLastStepCode = 206;
		return false;
	}
	if (!buttressPower(true, true)) {
		(void)buttressPower(false, false);
		fLastStepError = 6; fLastStepCode = 206;
		return false;
	}
	if (!fPsysMmu.hwInit(&fLog)) {
		(void)buttressPower(true, false);
		(void)buttressPower(false, false);
		fLastStepError = 7; fLastStepCode = 207;
		return false;
	}

	// Step 3: Map firmware + build/map pkg_dir in PSYS MMU
	if (!createPkgDirOnPsys()) {
		fPsysMmu.hwCleanup();
		(void)buttressPower(true, false);
		(void)buttressPower(false, false);
		fLastStepError = 8; fLastStepCode = 208;
		return false;
	}

	// Step 4: Write pkg_dir PSYS IOVA to FW_SOURCE_BASE_LO/HI
	wr32(fBar0, kIpu6BtrsFwSrcBaseLo, fPkgDirBuf.iova);
	wr32(fBar0, kIpu6BtrsFwSrcBaseHi, 0u);

	// Step 5: Send BOOT_LOAD
	uint32_t resp = 0;
	fLog.appendf("  [AUTH] Sending BOOT_LOAD (pkg_dir IOVA=0x%08x)...\n", fPkgDirBuf.iova);
	if (!cseIpcSend(kIpu6IpcBootLoad, 1u, kIpu6IpcBootLoadDone, &resp)) {
		fLastStepError = 9; fLastStepCode = 209;
		goto fail_psys;
	}

	// Step 6: Poll SECURITY_CTL for FW_SETUP_DONE (up to 5s)
	{
		uint32_t sec = 0;
		bool done = false;
		for (int i = 0; i < 10000; ++i) {
			sec = rd32(fBar0, kIpu6BtrsSecurityCtl);
			const uint32_t st = sec & kIpu6SecFwSetupMask;
			if (st == kIpu6SecFwSetupDone) { done = true; break; }
			if (st == kIpu6SecAuthFailed) {
				fLog.appendf("  [AUTH] BOOT_LOAD failed in SEC_CTL=0x%08x\n", sec);
				fLastStepError = 10; fLastStepCode = 210;
				goto fail_psys;
			}
			IODelay(500);
		}
		if (!done) {
			fLog.appendf("  [AUTH] BOOT_LOAD timeout SEC_CTL=0x%08x\n", sec);
			fLastStepError = 11; fLastStepCode = 211;
			goto fail_psys;
		}
		fLog.appendf("  [AUTH] FW_SETUP_DONE (SEC_CTL=0x%08x)\n", sec);
	}

	// Step 7: Poll BAR0 + 0x15c for BOOTLOADER_MAGIC_KEY (0xb00710ad, up to 5s)
	{
		uint32_t bl = 0;
		bool magicOk = false;
		for (int i = 0; i < 10000; ++i) {
			bl = rd32(fBar0, kIpu6BtrsBootloaderSts);
			if (bl == kIpu6BootloaderMagic) { magicOk = true; break; }
			IODelay(500);
		}
		fLastBootloaderSts = bl;
		if (!magicOk) {
			fLog.appendf("  [AUTH] unexpected bootloader magic=0x%08x (expect 0xb00710ad)\n", bl);
			fLastStepError = 12; fLastStepCode = 212;
			goto fail_psys;
		}
		fLog.appendf("  [AUTH] BOOTLOADER_MAGIC_KEY=0x%08x OK!\n", bl);
	}

	// Step 8: Send AUTH_RUN
	fLog.appendf("  [AUTH] Sending AUTH_RUN...\n");
	if (!cseIpcSend(kIpu6IpcAuthRun, 1u, kIpu6IpcAuthRunDone, &resp)) {
		fLastStepError = 13; fLastStepCode = 213;
		goto fail_psys;
	}

	// Step 9: Poll SECURITY_CTL for AUTH_DONE (up to 10s)
	{
		uint32_t sec = 0;
		bool done = false;
		for (int i = 0; i < 20000; ++i) {
			sec = rd32(fBar0, kIpu6BtrsSecurityCtl);
			const uint32_t st = sec & kIpu6SecFwSetupMask;
			if (st == kIpu6SecAuthDone) { done = true; break; }
			if (st == kIpu6SecAuthFailed) {
				fLog.appendf("  [AUTH] AUTH_RUN rejected by CSE (SEC_CTL=0x%08x)\n", sec);
				fLastStepError = 14; fLastStepCode = 214;
				goto fail_psys;
			}
			IODelay(500);
		}
		if (!done) {
			fLog.appendf("  [AUTH] AUTH_RUN timeout SEC_CTL=0x%08x\n", sec);
			fLastStepError = 15; fLastStepCode = 215;
			goto fail_psys;
		}
		fLog.appendf("  [AUTH] *** CSE AUTH_DONE PASS! *** (SEC_CTL=0x%08x PWR_STATE=0x%08x)\n",
		             sec, rd32(fBar0, kIpu6BtrsPwrState));
	}

	// Step 10: Power down PSYS while ISYS is still ON, then power down ISYS (matching Linux PM child->parent)
	fPsysMmu.hwCleanup();
	(void)buttressPower(true, false);
	(void)buttressPower(false, false);
	configureVcMechanism();
	snapshotButtressRegs();
	fCseAuthed     = true;
	fLastStepError = 0;
	fLastStepCode  = 299;
	FWLOG("CSE firmware authentication PASSED (pkgDate=0x%08x, SEC_CTL=0x%08x)",
	      fFwPkgDate, rd32(fBar0, kIpu6BtrsSecurityCtl));
	return true;

fail_psys:
	fPsysMmu.hwCleanup();
	(void)buttressPower(true, false);
	(void)buttressPower(false, false);
	snapshotButtressRegs();
	FWLOG("CSE firmware authentication FAILED (step=%u err=%u sec=0x%08x)",
	      fLastStepCode, fLastStepError, rd32(fBar0, kIpu6BtrsSecurityCtl));
	return false;
}

bool MbeIpu6Fw::ensureAuthenticatedAfterWake(bool *didReauth) {
	if (didReauth) *didReauth = false;
	if (!fBar0) return false;
	snapshotButtressRegs();
	if (buttressAuthDone()) {
		fCseAuthed = true;
		configureVcMechanism();
		return true;
	}
	fCseAuthed   = false;
	fCseIpcReady = false;
	if (!hasFwCached()) {
		fLog.appendf("[AUTH] Buttress auth lost after D3/sleep (SEC_CTL=0x%08x) and no cached fw\n",
		             fCachedSecCtl);
		return false;
	}
	fLog.appendf("[AUTH] Buttress auth lost after D3/sleep (SEC_CTL=0x%08x), auto re-authenticating...\n",
	             fCachedSecCtl);
	FWLOG("Buttress auth lost after D3/sleep (SEC_CTL=0x%08x), auto re-authenticating cached fw",
	      fCachedSecCtl);
	const bool ok = authenticateFirmware();
	if (ok && didReauth) *didReauth = true;
	return ok;
}

bool MbeIpu6Fw::startTscSync() {
	for (int trial = 0; trial < 10; ++trial) {
		wr32(fBar0, kIpu6BtrsFabricCmd, kIpu6FabricStartTscSync);
		uint32_t st = (rd32(fBar0, kIpu6BtrsPwrState) & kIpu6PwrStateHhMask) >> kIpu6PwrStateHhShift;
		if (st == kIpu6PwrStateHhErr) {
			fLog.appendf("  [ISYS] TSC sync error (pwrState=0x%08x)\n", rd32(fBar0, kIpu6BtrsPwrState));
			return false;
		}
		for (int i = 0; i < 10; ++i) {
			st = (rd32(fBar0, kIpu6BtrsPwrState) & kIpu6PwrStateHhMask) >> kIpu6PwrStateHhShift;
			if (st == kIpu6PwrStateHhDone) {
				fLog.appendf("  [ISYS] TSC sync OK (trial=%d pwrState=0x%08x)\n",
				             trial, rd32(fBar0, kIpu6BtrsPwrState));
				return true;
			}
			IODelay(500);
		}
		// Soft reset TSW and retry
		uint32_t tsw = rd32(fBar0, kIpu6BtrsTswCtl);
		wr32(fBar0, kIpu6BtrsTswCtl, tsw | kIpu6TswCtlSoftReset);
		wr32(fBar0, kIpu6BtrsTswCtl, tsw & ~kIpu6TswCtlSoftReset);
	}
	fLog.appendf("  [ISYS] TSC sync TIMEOUT\n");
	return false;
}

void MbeIpu6Fw::isysSetupHw() {
	// Enable CSI2 top IRQs for 4 ports (IPU6EP has 4 CSI-2 ports: 0..3)
	uint32_t csiIrqs = 0;
	for (uint32_t p = 0; p < 4u; ++p) {
		csiIrqs |= (0x3u << (p * 4u));
	}
	wr32(fBar0, kIpu6IsysCsiCtrl0Edge,   csiIrqs);
	wr32(fBar0, kIpu6IsysCsiCtrl0Lnp,    csiIrqs);
	wr32(fBar0, kIpu6IsysCsiCtrl0Mask,   csiIrqs);
	wr32(fBar0, kIpu6IsysCsiCtrl0Enable, csiIrqs);
	wr32(fBar0, kIpu6IsysCsiCtrl0Clear,  0x000FFFFFu);

	wr32(fBar0, kIpu6IsysUnispEdge,   kIpu6IsysUnispIrqs);
	wr32(fBar0, kIpu6IsysUnispLnp,    kIpu6IsysUnispIrqs);
	wr32(fBar0, kIpu6IsysUnispClear,  0x1FFFFFFFu);
	wr32(fBar0, kIpu6IsysUnispMask,   kIpu6IsysUnispIrqs);
	wr32(fBar0, kIpu6IsysUnispEnable, kIpu6IsysUnispIrqs);

	wr32(fBar0, kIpu6IsysSwIrqReg,    0u);
	wr32(fBar0, kIpu6IsysSwIrqMuxReg, 0u);

	// CDC FIFO thresholds for IPU6EP ISYS: {6, 8, 2}
	static constexpr uint32_t kCdcThd[3] = { 6u, 8u, 2u };
	for (uint32_t i = 0; i < 3u; ++i) {
		wr32(fBar0, kIpu6IsysCdcThreshold0 + i * 4u, kCdcThd[i]);
	}
	fLog.appendf("  [ISYS] isysSetupHw OK (csiIrqs=0x%x, cdc={6,8,2})\n", csiIrqs);
}

void MbeIpu6Fw::isysConfigureSpc() {
	uint32_t val = rd32(fBar0, kIpu6IsysSpcOff);
	val |= kIpu6SpcIcacheInv;
	wr32(fBar0, kIpu6IsysSpcOff, val);
	// In secure mode, CSE placed pkg_dir at IMR offset 0x40
	wr32(fBar0, kIpu6IsysDmemOff + kRegmemPkgDirAddr * 4u, kIpu6PkgDirImrOffset);
	fLog.appendf("  [ISYS] configureSpc OK (spcCtrl=0x%x, pkgDirImr=0x%x)\n", val, kIpu6PkgDirImrOffset);
}

bool MbeIpu6Fw::isysQuerySp() const {
	const uint32_t val = rd32(fBar0, kIpu6IsysSpcOff);
	return (val & (kIpu6SpcStatusReady | kIpu6SpcStatusStart)) == kIpu6SpcStatusReady;
}

void MbeIpu6Fw::isysStartSp() {
	const uint32_t val = kIpu6SpcStatusStart | kIpu6SpcStatusRun | kIpu6SpcIcacheInv;
	wr32(fBar0, kIpu6IsysSpcOff, val);
}

bool MbeIpu6Fw::fwComPrepareAndOpen() {
	// Queue layout matching Linux 6.12 ipu6_isys_fwcom_cfg_init (num_streams = 12)
	constexpr uint32_t kNumInQueues  = 1u + 1u + kNumIsysStreams; // 14 (1 proxy + 1 dev + 12 msg)
	constexpr uint32_t kNumOutQueues = 1u + 0u + 1u;              // 2  (1 proxy + 1 msg)

	const size_t confSize = alignUp(sizeof(Ipu6FwSyscomConfig), 8u);
	const size_t inqSize  = kNumInQueues * sizeof(Ipu6FwSysQueue);
	const size_t outqSize = kNumOutQueues * sizeof(Ipu6FwSysQueue);
	const size_t specSize = alignUp(sizeof(Ipu6FwIsysFwConfig), 8u);

	// Queue buffer sizes: (queue_size + 1) * token_size
	const size_t inBufBytes =
	    (5u + 1u) * kIsysProxySendTokSize +
	    (16u + 1u) * kIsysSendTokSize +
	    kNumIsysStreams * (40u + 1u) * kIsysSendTokSize;
	const size_t outBufBytes =
	    (5u + 1u) * kIsysProxyRecvTokSize +
	    (40u + 1u) * kIsysRespTokSize;
	const size_t totalBytes = confSize + inqSize + outqSize + specSize + inBufBytes + outBufBytes;

	if (fSyscomBuf.iova) {
		fIsysMmu.unmapRange(fSyscomBuf.iova, fSyscomBuf.size);
		fSyscomBuf.iova = 0;
	}
	if (!fSyscomBuf.allocPages(totalBytes, false)) {
		fLog.appendf("  [SYSCOM] failed to alloc %zu B\n", totalBytes);
		return false;
	}
	if (!fIsysMmu.mapDmaBufAt(&fSyscomBuf, kIsysIovaSyscom, &fLog)) {
		fSyscomBuf.freeBuf();
		return false;
	}

	uint8_t *baseVirt = static_cast<uint8_t *>(fSyscomBuf.virt);
	const uint32_t baseIova = fSyscomBuf.iova;
	fSyscomConfigIova = baseIova;

	auto *cfg  = reinterpret_cast<Ipu6FwSyscomConfig *>(baseVirt);
	size_t off = confSize;

	auto *inQ  = reinterpret_cast<Ipu6FwSysQueue *>(baseVirt + off);
	fSysInQ               = inQ;
	fSysNumInQ            = kNumInQueues;
	cfg->input_queue      = baseIova + static_cast<uint32_t>(off);
	cfg->num_input_queues = kNumInQueues;
	off += inqSize;

	auto *outQ = reinterpret_cast<Ipu6FwSysQueue *>(baseVirt + off);
	fSysOutQ               = outQ;
	fSysNumOutQ            = kNumOutQueues;
	cfg->output_queue      = baseIova + static_cast<uint32_t>(off);
	cfg->num_output_queues = kNumOutQueues;
	off += outqSize;

	auto *isysCfg = reinterpret_cast<Ipu6FwIsysFwConfig *>(baseVirt + off);
	cfg->specific_addr = baseIova + static_cast<uint32_t>(off);
	cfg->specific_size = sizeof(Ipu6FwIsysFwConfig);
	isysCfg->num_send_queues[0] = 1u;              // PROXY
	isysCfg->num_send_queues[1] = 1u;              // DEV
	isysCfg->num_send_queues[2] = kNumIsysStreams; // MSG
	isysCfg->num_recv_queues[0] = 1u;              // PROXY
	isysCfg->num_recv_queues[1] = 0u;              // DEV
	isysCfg->num_recv_queues[2] = 1u;              // MSG
	for (uint32_t i = 0; i < 16u; ++i) {
		isysCfg->num_gda_pages[i] = (i < kNumIsysStreams) ? ((128u * 32u) / kNumIsysStreams) : 0u;
	}
	off += specSize;

	// Initialize input queues
	uint64_t hostPos = reinterpret_cast<uint64_t>(baseVirt + off);
	uint32_t viedPos = baseIova + static_cast<uint32_t>(off);
	uint32_t regNum  = kRegmemSyscomQprBase;

	auto initOneQ = [&](Ipu6FwSysQueue *q, uint32_t qSize, uint32_t tokSize) {
		const uint32_t bufSz = (qSize + 1u) * tokSize;
		q->size         = qSize + 1u;
		q->token_size   = tokSize;
		q->host_address = hostPos;
		q->vied_address = viedPos;
		q->wr_reg       = regNum++;
		q->rd_reg       = regNum++;
		q->_align       = 0;
		hostPos += bufSz;
		viedPos += bufSz;
	};

	initOneQ(&inQ[0], 5u, kIsysProxySendTokSize);
	initOneQ(&inQ[1], 16u, kIsysSendTokSize);
	for (uint32_t i = 0; i < kNumIsysStreams; ++i) {
		initOneQ(&inQ[2u + i], 40u, kIsysSendTokSize);
	}
	// Initialize output queues
	initOneQ(&outQ[0], 5u, kIsysProxyRecvTokSize);
	initOneQ(&outQ[1], 40u, kIsysRespTokSize);

	fSyscomBuf.flushCache();

	// Open SYSCOM (exact ipu6_fw_com_open sequence)
	wr32(fBar0, kIpu6IsysDmemOff + kRegmemTunitCfg * 4u, kTunitMagicPattern);
	const uint32_t spcPre = rd32(fBar0, kIpu6IsysSpcOff);
	if (!isysQuerySp()) {
		fLog.appendf("  [SYSCOM] SP not ready before start (spcCtrl=0x%08x)\n", spcPre);
		return false;
	}
	wr32(fBar0, kIpu6IsysDmemOff + kRegmemSyscomCmd * 4u, kSyscomCmdUninit);
	wr32(fBar0, kIpu6BtrsFwBootParams0 + 4u, kSyscomStateUninit);
	wr32(fBar0, kIpu6BtrsFwBootParams0 + 0u, fSyscomConfigIova);

	isysStartSp();
	fLog.appendf("  [SYSCOM] SP started (cfgIova=0x%08x, total=%zu B), polling SYSCOM_STATE...\n",
	             fSyscomConfigIova, totalBytes);

	uint32_t state = 0;
	for (int retry = 0; retry < 2000; ++retry) {
		IODelay(450);
		state = rd32(fBar0, kIpu6BtrsFwBootParams0 + 4u);
		if (state == kSyscomStateReady) {
			fLog.appendf("  [SYSCOM] *** SYSCOM_STATE_READY (0x%08x) in %d polls! *** (spcCtrl=0x%08x)\n",
			             state, retry, rd32(fBar0, kIpu6IsysSpcOff));
			return true;
		}
	}
	fLog.appendf("  [SYSCOM] TIMEOUT waiting for READY (state=0x%08x spcCtrl=0x%08x isr=0x%08x)\n",
	             state, rd32(fBar0, kIpu6IsysSpcOff), rd32(fBar0, kIpu6BtrsIsrStatus));
	return false;
}

void MbeIpu6Fw::fwComCloseAndRelease(bool force) {
	if (fBar0 && fIsysPowered) {
		const uint32_t st = rd32(fBar0, kIpu6BtrsFwBootParams0 + 4u);
		if (st == kSyscomStateReady) {
			wr32(fBar0, kIpu6IsysDmemOff + kRegmemSyscomCmd * 4u, kSyscomCmdInactive);
			for (int i = 0; i < 2000; ++i) {
				IODelay(450);
				if (isysQuerySp()) {
					fLog.appendf("  [SYSCOM] SP halted cleanly in %d polls (state=0x%08x)\n",
					             i, rd32(fBar0, kIpu6BtrsFwBootParams0 + 4u));
					break;
				}
			}
		} else if (!force) {
			fLog.appendf("  [SYSCOM] close skipped (state=0x%08x)\n", st);
		}
	}
	if (fSyscomBuf.iova) {
		fIsysMmu.unmapRange(fSyscomBuf.iova, fSyscomBuf.size);
		fSyscomBuf.iova = 0;
	}
	fSyscomBuf.freeBuf();
	fSyscomConfigIova = 0;
	fSysInQ           = nullptr;
	fSysOutQ          = nullptr;
	fSysNumInQ        = 0;
	fSysNumOutQ       = 0;
}

bool MbeIpu6Fw::startIsys() {
	fLastStepError = 0;
	fLastStepCode  = 300;
	if (!fBar0) {
		fLastStepError = 1; fLastStepCode = 301;
		return false;
	}
	if (!buttressAuthDone()) {
		fLog.appendf("[ISYS] cannot start: firmware not CSE-authenticated yet (SEC_CTL=0x%08x)\n",
		             rd32(fBar0, kIpu6BtrsSecurityCtl));
		fLastStepError = 2; fLastStepCode = 302;
		return false;
	}
	if (fIsysSyscomReady) {
		fLog.appendf("[ISYS] already running & SYSCOM_STATE_READY\n");
		return true;
	}

	fLog.appendf("\n=== Stage 2A-2: ISYS Power Up + Internal MMU + SYSCOM Start ===\n");
	if (!fIsysMmu.setup(fBar0, false, &fLog)) {
		fLastStepError = 3; fLastStepCode = 303;
		return false;
	}
	if (!buttressPower(false, true)) {
		fLastStepError = 4; fLastStepCode = 304;
		return false;
	}
	if (!fIsysMmu.hwInit(&fLog)) {
		buttressPower(false, false);
		fLastStepError = 5; fLastStepCode = 305;
		return false;
	}
	if (!startTscSync()) {
		fIsysMmu.hwCleanup();
		buttressPower(false, false);
		fLastStepError = 6; fLastStepCode = 306;
		return false;
	}
	isysSetupHw();
	isysConfigureSpc();
	if (!fwComPrepareAndOpen()) {
		fwComCloseAndRelease(true);
		fIsysMmu.hwCleanup();
		buttressPower(false, false);
		fLastStepError = 7; fLastStepCode = 307;
		FWLOG("ISYS SYSCOM start FAILED (state=0x%08x)", rd32(fBar0, kIpu6BtrsFwBootParams0 + 4u));
		return false;
	}

	fIsysSyscomReady = true;
	fLastStepError   = 0;
	fLastStepCode    = 399;
	FWLOG("ISYS SYSCOM_STATE_READY! (spc=0x%08x pwr=0x%08x)",
	      rd32(fBar0, kIpu6IsysSpcOff), rd32(fBar0, kIpu6BtrsPwrState));
	return true;
}

bool MbeIpu6Fw::stopIsys() {
	fLog.appendf("\n=== Stopping ISYS ===\n");
	unmapCaptureBuffers();
	fwComCloseAndRelease(true);
	fIsysSyscomReady = false;
	fStreamOpened    = false;
	fCsi2Active      = false;
	fMcdPhyPowered   = false;
	fIsysMmu.hwCleanup();
	if (fIsysPowered) {
		(void)buttressPower(false, false);
	}
	snapshotButtressRegs();
	fLastStepError = 0;
	fLastStepCode  = 400;
	FWLOG("ISYS stopped & powered down cleanly");
	return true;
}

// ---- Stage 2B: SYSCOM Queue Primitives ----
void *MbeIpu6Fw::syscomSendGetToken(uint32_t qIdx) {
	if (!fBar0 || !fSysInQ || qIdx >= fSysNumInQ) return nullptr;
	const Ipu6FwSysQueue &q = fSysInQ[qIdx];
	const uint32_t qDmem = kIpu6IsysDmemOff + q.wr_reg * 4u;
	const uint32_t wr = rd32(fBar0, qDmem + 0u);
	const uint32_t rd = rd32(fBar0, qDmem + 4u);
	if (wr >= q.size || rd >= q.size) {
		fLog.appendf("  [SYSCOM] sendQ[%u] invalid wr=%u rd=%u size=%u\n", qIdx, wr, rd, q.size);
		return nullptr;
	}
	const uint32_t avail = (wr < rd) ? (rd - wr - 1u) : (q.size - (wr - rd + 1u));
	if (avail == 0) return nullptr;
	return reinterpret_cast<void *>(q.host_address + static_cast<uint64_t>(wr) * q.token_size);
}

void MbeIpu6Fw::syscomSendPutToken(uint32_t qIdx, void *tok) {
	if (!fBar0 || !fSysInQ || qIdx >= fSysNumInQ) return;
	const Ipu6FwSysQueue &q = fSysInQ[qIdx];
	if (tok) clflushRange(tok, q.token_size);
	const uint32_t qDmem = kIpu6IsysDmemOff + q.wr_reg * 4u;
	uint32_t wr = rd32(fBar0, qDmem + 0u) + 1u;
	if (wr >= q.size) wr = 0;
	wr32(fBar0, qDmem + 0u, wr);
}

void *MbeIpu6Fw::syscomRecvGetToken(uint32_t qIdx) {
	if (!fBar0 || !fSysOutQ || qIdx >= fSysNumOutQ) return nullptr;
	const Ipu6FwSysQueue &q = fSysOutQ[qIdx];
	const uint32_t qDmem = kIpu6IsysDmemOff + q.wr_reg * 4u;
	const uint32_t wr = rd32(fBar0, qDmem + 0u);
	const uint32_t rd = rd32(fBar0, qDmem + 4u);
	if (wr >= q.size || rd >= q.size) {
		fLog.appendf("  [SYSCOM] recvQ[%u] invalid wr=%u rd=%u size=%u\n", qIdx, wr, rd, q.size);
		return nullptr;
	}
	if (wr == rd) return nullptr;
	void *tok = reinterpret_cast<void *>(q.host_address + static_cast<uint64_t>(rd) * q.token_size);
	clflushRange(tok, q.token_size);
	return tok;
}

void MbeIpu6Fw::syscomRecvPutToken(uint32_t qIdx) {
	if (!fBar0 || !fSysOutQ || qIdx >= fSysNumOutQ) return;
	const Ipu6FwSysQueue &q = fSysOutQ[qIdx];
	const uint32_t qDmem = kIpu6IsysDmemOff + q.wr_reg * 4u;
	uint32_t rd = rd32(fBar0, qDmem + 4u) + 1u;
	if (rd >= q.size) rd = 0;
	wr32(fBar0, qDmem + 4u, rd);
}

bool MbeIpu6Fw::sendProxyToken(uint32_t reqId, uint32_t regionIdx, uint32_t offset, uint32_t value) {
	auto *tok = static_cast<Ipu6FwProxySendQueueToken *>(syscomSendGetToken(kIsysBaseProxySendQ));
	if (!tok) {
		fLog.appendf("  [PROXY] send queue full (idx=%u)\n", regionIdx);
		return false;
	}
	tok->request_id   = reqId;
	tok->region_index = regionIdx;
	tok->offset       = offset;
	tok->value        = value;
	syscomSendPutToken(kIsysBaseProxySendQ, tok);

	for (int i = 0; i < 1000; ++i) {
		auto *resp = static_cast<Ipu6FwProxyRespQueueToken *>(syscomRecvGetToken(kIsysBaseProxyRecvQ));
		if (resp) {
			const uint32_t rId  = resp->request_id;
			const uint32_t rErr = resp->error;
			const uint32_t rDet = resp->error_details;
			syscomRecvPutToken(kIsysBaseProxyRecvQ);
			if (rId == reqId && rErr == 0) {
				return true;
			}
			fLog.appendf("  [PROXY] resp mismatch/err req=%u got=%u err=%u det=%u\n",
			             reqId, rId, rErr, rDet);
			return false;
		}
		IODelay(100);
	}
	fLog.appendf("  [PROXY] timeout waiting for resp (idx=%u val=0x%x)\n", regionIdx, value);
	return false;
}

void MbeIpu6Fw::configureSafeIwake() {
	// Disable iWake & set static 75% critical threshold (96 pages), matching Linux force_iwake_disable
	uint32_t fc = rd32(fBar0, kIpu6BtrsFabricCtrl);
	fc &= 0xC0000000u; // preserve keep_power_in_D0 / keep_power_override
	fc |= (20u) | (2u << 10) | (20u << 16) | (2u << 26); // LTR_IWAKE_OFF (20us, scale=2)
	wr32(fBar0, kIpu6BtrsFabricCtrl, fc);
	const bool okEn  = sendProxyToken(2u, 2u /*GDA_ENABLE_IWAKE*/, 0u, 0u);
	const bool okThd = sendProxyToken(0u, 0u /*GDA_IRQ_CRITICAL_THRESHOLD*/, 0u, 96u);
	fLog.appendf("  [ISYS] safe iWake config: fabricCtrl=0x%08x gdaDisable=%d critThd96=%d\n",
	             fc, okEn ? 1 : 0, okThd ? 1 : 0);
}

bool MbeIpu6Fw::sendIsysComplexCmd(uint32_t streamHandle, void *cpuBuf, uint32_t iova,
                                   size_t size, uint16_t sendType) {
	if (cpuBuf && size > 0) {
		clflushRange(cpuBuf, size);
	}
	const uint32_t qIdx = kIsysBaseMsgSendQ + streamHandle;
	auto *tok = static_cast<Ipu6FwSendQueueToken *>(syscomSendGetToken(qIdx));
	if (!tok) {
		fLog.appendf("  [ISYS] sendQ[%u] full for cmd=%u\n", qIdx, sendType);
		return false;
	}
	tok->buf_handle = reinterpret_cast<uint64_t>(cpuBuf);
	tok->payload    = iova;
	tok->send_type  = sendType;
	tok->stream_id  = static_cast<uint16_t>(streamHandle);
	syscomSendPutToken(qIdx, tok);
	return true;
}

bool MbeIpu6Fw::sendIsysSimpleCmd(uint32_t streamHandle, uint16_t sendType) {
	return sendIsysComplexCmd(streamHandle, nullptr, 0u, 0u, sendType);
}

bool MbeIpu6Fw::pollIsysResp(Ipu6FwIsysRespInfoAbi *outResp, uint32_t timeoutMs) {
	const uint32_t loops = timeoutMs * 5u; // 200us per poll
	for (uint32_t i = 0; i < loops; ++i) {
		auto *tok = static_cast<Ipu6FwIsysRespInfoAbi *>(syscomRecvGetToken(kIsysBaseMsgRecvQ));
		if (tok) {
			if (outResp) memcpy(outResp, tok, sizeof(*outResp));
			syscomRecvPutToken(kIsysBaseMsgRecvQ);
			return true;
		}
		IODelay(200);
	}
	return false;
}

void MbeIpu6Fw::drainPendingIsysResps() {
	for (int i = 0; i < 64; ++i) {
		auto *tok = static_cast<Ipu6FwIsysRespInfoAbi *>(syscomRecvGetToken(kIsysBaseMsgRecvQ));
		if (!tok) break;
		syscomRecvPutToken(kIsysBaseMsgRecvQ);
	}
}

// ---- Stage 2B: Intel IPU6EP Alder Lake MCD D-PHY & CSI-2 RX ----
bool MbeIpu6Fw::mcdPhySetPower(uint32_t phyId, bool on) {
	if (!fBar0 || phyId != 0u) return false;
	const uint32_t phyCtlReg = kCsiHubPhyCtl0 + phyId * 8u;
	const uint32_t phyStsReg = kCsiHubPhyStatus0 + phyId * 8u;
	const uint32_t phyBase   = kIpu6McdPhyBase0 + phyId * 0x4000u;

	if (!on) {
		wr32(fBar0, phyCtlReg, 0u);
		uint32_t st = 0;
		for (int i = 0; i < 1000; ++i) {
			st = rd32(fBar0, phyStsReg);
			if ((st & kCsiHubPhyStsPwrAck) == 0) {
				fMcdPhyPowered = false;
				fLog.appendf("  [PHY0] power down OK (sts=0x%08x, %d polls)\n", st, i);
				return true;
			}
			IODelay(200);
		}
		fMcdPhyPowered = false;
		fLog.appendf("  [PHY0] power down TIMEOUT (sts=0x%08x)\n", st);
		return false;
	}

	// 1. Power up PHY and wait for POWER_ACK
	uint32_t ctl = rd32(fBar0, phyCtlReg);
	ctl |= kCsiHubPhyCtlPwrEn;
	wr32(fBar0, phyCtlReg, ctl);
	uint32_t st = 0;
	bool ack = false;
	for (int i = 0; i < 1000; ++i) {
		st = rd32(fBar0, phyStsReg);
		if (st & kCsiHubPhyStsPwrAck) { ack = true; break; }
		IODelay(200);
	}
	if (!ack) {
		fLog.appendf("  [PHY0] power up ACK timeout (ctl=0x%x sts=0x%08x)\n", ctl, st);
		return false;
	}

	// 2. Clear PHY reset bit (0) before writing PHY registers (Linux ipu6_isys_mcd_phy_reset(..., 0))
	ctl = rd32(fBar0, phyCtlReg) & ~kCsiHubPhyCtlReset;
	wr32(fBar0, phyCtlReg, ctl);

	// 3. Write common_init_regs + both 4-lane port configs (Port 1->PHY0, Port 2->PHY2)
	for (size_t i = 0; i < sizeof(kMcdPhyCommonInit) / sizeof(kMcdPhyCommonInit[0]); ++i) {
		wr32(fBar0, phyBase + kMcdPhyCommonInit[i].reg, kMcdPhyCommonInit[i].val);
	}
	for (size_t i = 0; i < sizeof(kMcdPhyX4Port0) / sizeof(kMcdPhyX4Port0[0]); ++i) {
		wr32(fBar0, phyBase + kMcdPhyX4Port0[i].reg, kMcdPhyX4Port0[i].val);
	}
	for (size_t i = 0; i < sizeof(kMcdPhyX4Port2) / sizeof(kMcdPhyX4Port2[0]); ++i) {
		wr32(fBar0, phyBase + kMcdPhyX4Port2[i].reg, kMcdPhyX4Port2[i].val);
	}

	// 4. Set PHY reset bit (1) and wait for PHY_READY
	ctl = rd32(fBar0, phyCtlReg) | kCsiHubPhyCtlReset;
	wr32(fBar0, phyCtlReg, ctl);

	bool ready = false;
	int polls = 0;
	for (; polls < 1000; ++polls) {
		st = rd32(fBar0, phyStsReg);
		if (st & kCsiHubPhyStsReady) { ready = true; break; }
		IODelay(200);
	}
	if (!ready) {
		fLog.appendf("  [PHY0] READY timeout (ctl=0x%x sts=0x%08x)\n", ctl, st);
		return false;
	}
	fMcdPhyPowered = true;
	fLog.appendf("  [PHY0] MCD D-PHY powerup + x4(port0+port2) config READY! (sts=0x%08x, %d polls)\n", st, polls);
	return true;
}

uint32_t MbeIpu6Fw::readAndClearCsi2Errors(uint32_t port) {
	if (!fBar0 || port >= 4u) return 0u;
	const uint32_t pBase = kIpu6CsiRegBase + port * kIpu6CsiPortStride;
	const uint32_t irq = rd32(fBar0, pBase + kCsiPortIrqCsiBase + kCsiIrqStatusOff) & kCsiRxErrorIrqMask;
	if (irq) {
		wr32(fBar0, pBase + kCsiPortIrqCsiBase + kCsiIrqClearOff, irq);
	}
	return irq;
}

uint32_t MbeIpu6Fw::readAndClearCsi2Sync(uint32_t port) {
	if (!fBar0 || port >= 4u) return 0u;
	const uint32_t pBase = kIpu6CsiRegBase + port * kIpu6CsiPortStride;
	const uint32_t sync = rd32(fBar0, pBase + kCsiPortIrqSyncBase + kCsiIrqStatusOff);
	if (sync) {
		wr32(fBar0, pBase + kCsiPortIrqSyncBase + kCsiIrqClearOff, sync);
	}
	return sync;
}

bool MbeIpu6Fw::csi2SetStream(uint32_t port, uint32_t nlanes, bool enable) {
	if (!fBar0 || port >= 4u || (nlanes != 1u && nlanes != 2u && nlanes != 4u)) return false;
	const uint32_t pBase = kIpu6CsiRegBase + port * kIpu6CsiPortStride;

	if (!enable) {
		wr32(fBar0, pBase + kCsiFeEnable, 0u);
		wr32(fBar0, pBase + kCsiPpi2CsiEnable, 0u);
		wr32(fBar0, pBase + kCsiPortIrqCsiBase + kCsiIrqEnableOff, 0u);
		wr32(fBar0, pBase + kCsiPortIrqCsiBase + kCsiIrqClearOff, kCsiRxErrorIrqMask);
		wr32(fBar0, pBase + kCsiPortIrqSyncBase + kCsiIrqEnableOff, 0u);
		wr32(fBar0, pBase + kCsiPortIrqSyncBase + kCsiIrqClearOff, 0xFFFFFFFFu);
		if (fMcdPhyPowered) {
			(void)mcdPhySetPower(0u, false);
		}
		wr32(fBar0, kCsiHubFwAccessPort0 + port * 4u, 0u);
		wr32(fBar0, kCsiHubDrvAccessPort0 + port * 4u, 0u);
		fCsi2Active = false;
		fLog.appendf("  [CSI2-%u] disabled cleanly\n", port);
		return true;
	}

	// 1. Soft reset port
	wr32(fBar0, pBase + kCsiPortGpregSrst, 1u);
	IODelay(150);
	wr32(fBar0, pBase + kCsiPortGpregSrst, 0u);

	// 2. Enable port clocks for all 4 ports (matches Linux ipu6_isys_csi2_set_stream)
	for (uint32_t i = 0; i < 4u; ++i) {
		wr32(fBar0, kCsiHubDrvAccessPort0 + i * 4u, 1u);
		wr32(fBar0, kCsiHubFwAccessPort0 + i * 4u, 1u);
	}

	// 3. Arm port error & sync status latches (Buttress host ISR_ENABLE remains 0 = polling)
	wr32(fBar0, pBase + kCsiPortIrqCsiBase + kCsiIrqStatusOff, kCsiRxErrorIrqMask);
	wr32(fBar0, pBase + kCsiPortIrqCsiBase + kCsiIrqMaskOff, kCsiRxErrorIrqMask);
	wr32(fBar0, pBase + kCsiPortIrqCsiBase + kCsiIrqClearOff, kCsiRxErrorIrqMask);
	wr32(fBar0, pBase + kCsiPortIrqCsiBase + kCsiIrqLnpOff, kCsiRxErrorIrqMask);
	wr32(fBar0, pBase + kCsiPortIrqCsiBase + kCsiIrqEnableOff, kCsiRxErrorIrqMask);

	wr32(fBar0, pBase + kCsiPortIrqSyncBase + kCsiIrqStatusOff, 0xFFFFFFFFu);
	wr32(fBar0, pBase + kCsiPortIrqSyncBase + kCsiIrqMaskOff, 0u);
	wr32(fBar0, pBase + kCsiPortIrqSyncBase + kCsiIrqClearOff, 0xFFFFFFFFu);
	wr32(fBar0, pBase + kCsiPortIrqSyncBase + kCsiIrqLnpOff, 0u);
	wr32(fBar0, pBase + kCsiPortIrqSyncBase + kCsiIrqEnableOff, 0xFFFFFFFFu);

	// 4. Configure CSI_FE + PPI2CSI (D-PHY mode, sensor input, sensor line/frame IDs, lanes-1)
	wr32(fBar0, pBase + kCsiFeMode, 0u);
	wr32(fBar0, pBase + kCsiFeMuxCtrl, 0u);
	wr32(fBar0, pBase + kCsiFeSyncCntrSel, 0x3u);
	wr32(fBar0, pBase + kCsiPpi2CsiCfgIntf, ((nlanes - 1u) & 0x3u) << 3);

	wr32(fBar0, pBase + kCsiPpi2CsiEnable, 1u);
	wr32(fBar0, pBase + kCsiFeEnable, 1u);

	// 5. Power up & configure MCD D-PHY 0
	if (!mcdPhySetPower(0u, true)) {
		wr32(fBar0, pBase + kCsiFeEnable, 0u);
		wr32(fBar0, pBase + kCsiPpi2CsiEnable, 0u);
		return false;
	}
	fCsi2Active = true;
	fLog.appendf("  [CSI2-%u] enabled (%u lanes, PPI_INTF=0x%x)\n", port, nlanes, ((nlanes - 1u) & 0x3u) << 3);
	return true;
}

// ---- Stage 2B: Capture Buffers & Stream Capture ----
bool MbeIpu6Fw::ensureCaptureBuffers(uint32_t width, uint32_t height,
                                     uint32_t *outStride, uint32_t *outFrameBytes) {
	const uint32_t stride     = static_cast<uint32_t>(alignUp(static_cast<size_t>(width) * 2u, 64u));
	const uint32_t frameBytes = stride * height;
	const uint32_t overshoot  = (stride > 4096u) ? stride : 4096u;
	const size_t   allocBytes = alignUp(static_cast<size_t>(frameBytes) + overshoot, 4096u);

	if (outStride) *outStride = stride;
	if (outFrameBytes) *outFrameBytes = frameBytes;

	if (!fStreamCfgBuf.virt) {
		if (!fStreamCfgBuf.allocPages(4096u, false)) return false;
	}
	if (!fStreamCfgBuf.iova) {
		if (!fIsysMmu.mapDmaBufAt(&fStreamCfgBuf, kIsysIovaStreamCfg, &fLog)) return false;
	}

	if (!fFrameBufSetBuf.virt) {
		if (!fFrameBufSetBuf.allocPages(4096u, false)) return false;
	}
	if (!fFrameBufSetBuf.iova) {
		if (!fIsysMmu.mapDmaBufAt(&fFrameBufSetBuf, kIsysIovaFrameBufSet, &fLog)) return false;
	}

	if (fRawFrameBuf.size < allocBytes) {
		if (fRawFrameBuf.iova) {
			fIsysMmu.unmapRange(fRawFrameBuf.iova, fRawFrameBuf.size);
			fRawFrameBuf.iova = 0;
		}
		fRawFrameBuf.freeBuf();
		if (!fRawFrameBuf.allocPages(allocBytes, false)) {
			fLog.appendf("  [CAP] failed to allocate %zu B raw frame buffer\n", allocBytes);
			return false;
		}
	}
	if (!fRawFrameBuf.iova) {
		if (!fIsysMmu.mapDmaBufAt(&fRawFrameBuf, kIsysIovaRawFrame, &fLog)) return false;
	}

	// Clear & flush frame buffer so stale pixels never masquerade as fresh data
	memset(fRawFrameBuf.virt, 0, frameBytes);
	clflushRange(fRawFrameBuf.virt, frameBytes);
	return true;
}

void MbeIpu6Fw::unmapCaptureBuffers() {
	if (fStreamCfgBuf.iova) {
		fIsysMmu.unmapRange(fStreamCfgBuf.iova, fStreamCfgBuf.size);
		fStreamCfgBuf.iova = 0;
	}
	if (fFrameBufSetBuf.iova) {
		fIsysMmu.unmapRange(fFrameBufSetBuf.iova, fFrameBufSetBuf.size);
		fFrameBufSetBuf.iova = 0;
	}
	if (fRawFrameBuf.iova) {
		fIsysMmu.unmapRange(fRawFrameBuf.iova, fRawFrameBuf.size);
		fRawFrameBuf.iova = 0;
	}
}

void MbeIpu6Fw::freeCaptureBuffers() {
	unmapCaptureBuffers();
	fStreamCfgBuf.freeBuf();
	fFrameBufSetBuf.freeBuf();
	fRawFrameBuf.freeBuf();
	fCapturedWidth  = 0;
	fCapturedHeight = 0;
	fCapturedStride = 0;
	fCapturedBytes  = 0;
}

static const char *isysRespName(uint8_t t) {
	switch (t) {
	case kIsysRespStreamOpenDone:            return "STREAM_OPEN_DONE";
	case kIsysRespStreamStartAck:            return "STREAM_START_ACK";
	case kIsysRespStreamStartAndCaptureAck:  return "STREAM_START_AND_CAPTURE_ACK";
	case kIsysRespStreamCaptureAck:          return "STREAM_CAPTURE_ACK";
	case kIsysRespStreamStopAck:             return "STREAM_STOP_ACK";
	case kIsysRespStreamFlushAck:            return "STREAM_FLUSH_ACK";
	case kIsysRespStreamCloseAck:            return "STREAM_CLOSE_ACK";
	case kIsysRespPinDataReady:              return "PIN_DATA_READY";
	case kIsysRespFrameSof:                  return "FRAME_SOF";
	case kIsysRespFrameEof:                  return "FRAME_EOF";
	case kIsysRespStreamStartAndCaptureDone: return "STREAM_START_AND_CAPTURE_DONE";
	case kIsysRespStreamCaptureDone:         return "STREAM_CAPTURE_DONE";
	case kIsysRespPinDataSkipped:            return "PIN_DATA_SKIPPED";
	case kIsysRespStreamCaptureSkipped:      return "STREAM_CAPTURE_SKIPPED";
	case kIsysRespFrameSofDiscarded:         return "FRAME_SOF_DISCARDED";
	case kIsysRespFrameEofDiscarded:         return "FRAME_EOF_DISCARDED";
	default:                                 return "OTHER";
	}
}

bool MbeIpu6Fw::beginStreamCapture(uint32_t csiPort, uint32_t nlanes,
                                   uint32_t width, uint32_t height,
                                   MbeIpuCaptureInfoOut *info) {
	fCapturedWidth  = 0;
	fCapturedHeight = 0;
	fCapturedStride = 0;
	fCapturedBytes  = 0;
	fStreamOpened   = false;

	if (!fIsysSyscomReady || !fBar0) {
		if (info) { info->captureStage = 601; info->captureError = 1; }
		return false;
	}

	uint32_t stride = 0, frameBytes = 0;
	if (!ensureCaptureBuffers(width, height, &stride, &frameBytes)) {
		if (info) { info->captureStage = 602; info->captureError = 2; }
		return false;
	}
	if (info) {
		info->width        = width;
		info->height       = height;
		info->stride       = stride;
		info->frameBytes   = frameBytes;
		info->bitsPerPixel = 10u;
	}

	drainPendingIsysResps();
	configureSafeIwake();

	// 1. Build STREAM_OPEN payload (exact match to Linux 6.12 ipu6_isys_fw_pin_cfg)
	auto *sc = static_cast<Ipu6FwIsysStreamCfgDataAbi *>(fStreamCfgBuf.virt);
	memset(sc, 0, sizeof(*sc));
	sc->src             = static_cast<uint8_t>(csiPort); // IPU6_FW_ISYS_STREAM_SRC_CSI2_PORT0 + port
	sc->vc              = 0u;
	sc->isl_use         = 0u;
	sc->sensor_type     = 0u; // IPU6_FW_ISYS_SENSOR_MODE_NORMAL
	sc->nof_input_pins  = 1u;
	sc->nof_output_pins = 1u;

	sc->input_pins[0].input_res.width            = width;
	sc->input_pins[0].input_res.height           = height;
	sc->input_pins[0].dt                         = kMipiDtRaw10; // 0x2B RAW10
	sc->input_pins[0].mipi_store_mode            = 0u;           // NORMAL (unpacked SoC path)
	sc->input_pins[0].bits_per_pix               = 10u;
	sc->input_pins[0].mapped_dt                  = 0x40u;        // invalid mipi dt (Linux default)
	sc->input_pins[0].mipi_decompression         = 0u;
	sc->input_pins[0].crop_first_and_last_lines  = 0u;
	sc->input_pins[0].capture_mode               = 0u;           // REGULAR

	sc->output_pins[0].output_res.width              = width;
	sc->output_pins[0].output_res.height             = height;
	sc->output_pins[0].stride                        = stride;
	sc->output_pins[0].s2m_pixel_soc_pixel_remapping = kIsysRemapNone;
	sc->output_pins[0].csi_be_soc_pixel_remapping    = kIsysRemapNone;
	sc->output_pins[0].send_irq                      = 1u;
	sc->output_pins[0].input_pin_id                  = 0u;
	sc->output_pins[0].pt                            = kIsysPinTypeRawSoc;
	sc->output_pins[0].ft                            = kIsysFrameFmtRaw16;
	sc->output_pins[0].snoopable                     = 1u;
	sc->output_pins[0].error_handling_enable         = 0u;
	sc->output_pins[0].sensor_type                   = fSensorTypeCounter++;
	if (fSensorTypeCounter > 19u) fSensorTypeCounter = kIsysSensorTypeStart;

	fLog.appendf("  [CAP] STREAM_OPEN port=%u lanes=%u %ux%u stride=%u dt=0x%02x pt=%u ft=%u bufIova=0x%08x\n",
	             csiPort, nlanes, width, height, stride, kMipiDtRaw10, kIsysPinTypeRawSoc,
	             kIsysFrameFmtRaw16, fRawFrameBuf.iova);

	if (!sendIsysComplexCmd(0u, sc, fStreamCfgBuf.iova, sizeof(*sc), kIsysSendStreamOpen)) {
		if (info) { info->captureStage = 610; info->captureError = 10; }
		return false;
	}

	Ipu6FwIsysRespInfoAbi resp {};
	bool opened = false;
	for (int tries = 0; tries < 8; ++tries) {
		if (!pollIsysResp(&resp, 1500u)) break;
		fLog.appendf("  [CAP] FW resp type=%u(%s) stream=%u err=%u det=%u\n",
		             resp.type, isysRespName(resp.type), resp.stream_handle,
		             resp.error_info.error, resp.error_info.error_details);
		if (resp.type == kIsysRespStreamOpenDone) {
			if (resp.error_info.error != 0) {
				if (info) {
					info->fwError        = resp.error_info.error;
					info->fwErrorDetails = resp.error_info.error_details;
					info->captureStage   = 612;
					info->captureError   = 12;
				}
				return false;
			}
			opened = true;
			break;
		}
	}
	if (!opened) {
		fLog.appendf("  [CAP] STREAM_OPEN timeout\n");
		if (info) { info->captureStage = 611; info->captureError = 11; }
		return false;
	}
	fStreamOpened = true;

	// 2. Build STREAM_START_AND_CAPTURE payload
	auto *fb = static_cast<Ipu6FwIsysFrameBuffSetAbi *>(fFrameBufSetBuf.virt);
	memset(fb, 0, sizeof(*fb));
	fb->output_pins[0].out_buf_id = 1ULL;
	fb->output_pins[0].addr       = fRawFrameBuf.iova;
	fb->output_pins[0].compress   = 0u;
	fb->send_irq_sof              = 1u;
	fb->send_resp_sof             = 1u;
	fb->send_irq_eof              = 0u;
	fb->send_resp_eof             = 1u;
	fb->send_irq_capture_ack      = 1u;
	fb->send_resp_capture_ack     = 1u;
	fb->send_irq_capture_done     = 0u;
	fb->send_resp_capture_done    = 1u;

	if (!sendIsysComplexCmd(0u, fb, fFrameBufSetBuf.iova, sizeof(*fb), kIsysSendStreamStartAndCapture)) {
		if (info) { info->captureStage = 620; info->captureError = 20; }
		return false;
	}

	bool started = false;
	for (int tries = 0; tries < 8; ++tries) {
		if (!pollIsysResp(&resp, 1500u)) break;
		fLog.appendf("  [CAP] FW resp type=%u(%s) stream=%u err=%u det=%u\n",
		             resp.type, isysRespName(resp.type), resp.stream_handle,
		             resp.error_info.error, resp.error_info.error_details);
		if (resp.type == kIsysRespStreamStartAndCaptureAck || resp.type == kIsysRespStreamStartAck) {
			if (resp.error_info.error != 0) {
				if (info) {
					info->fwError        = resp.error_info.error;
					info->fwErrorDetails = resp.error_info.error_details;
					info->captureStage   = 622;
					info->captureError   = 22;
				}
				return false;
			}
			started = true;
			break;
		}
	}
	if (!started) {
		fLog.appendf("  [CAP] STREAM_START_AND_CAPTURE timeout\n");
		if (info) { info->captureStage = 621; info->captureError = 21; }
		return false;
	}

	// 3. Enable CSI-2 RX port + MCD D-PHY
	if (!csi2SetStream(csiPort, nlanes, true)) {
		if (info) { info->captureStage = 630; info->captureError = 30; }
		return false;
	}

	if (info) info->captureStage = 640;
	return true;
}

void MbeIpu6Fw::computeFrameStats(uint32_t width, uint32_t height, uint32_t stride,
                                  MbeIpuCaptureInfoOut *info) {
	if (!fRawFrameBuf.virt || !info || width == 0 || height == 0) return;
	const uint8_t *base = static_cast<const uint8_t *>(fRawFrameBuf.virt);
	uint32_t minV = 0xFFFFu;
	uint32_t maxV = 0u;
	uint64_t sum  = 0;
	uint32_t cnt  = 0;
	uint32_t nz   = 0;
	// Subsample stride=8x8 across frame for fast kernel stats
	for (uint32_t y = 0; y < height; y += 8u) {
		const uint16_t *row = reinterpret_cast<const uint16_t *>(base + static_cast<size_t>(y) * stride);
		for (uint32_t x = 0; x < width; x += 8u) {
			const uint32_t v = row[x];
			if (v != 0) ++nz;
			if (v < minV) minV = v;
			if (v > maxV) maxV = v;
			sum += v;
			++cnt;
		}
	}
	info->nonZeroPixels = nz;
	info->sampleMin     = cnt ? minV : 0u;
	info->sampleMax     = maxV;
	info->sampleMean    = cnt ? static_cast<uint32_t>(sum / cnt) : 0u;
}

bool MbeIpu6Fw::waitAndCaptureFrames(uint32_t csiPort, uint32_t numFrames,
                                     MbeIpuCaptureInfoOut *info) {
	if (numFrames == 0) numFrames = 1u;
	if (numFrames > 16u) numFrames = 16u;
	if (info) info->framesRequested = numFrames;

	uint32_t captured = 0;
	uint32_t sofCnt   = 0;
	uint32_t eofCnt   = 0;
	uint32_t csiErr   = 0;
	uint32_t csiSync  = 0;

	// Total wait budget: up to (2000 + numFrames * 1000) ms
	const uint32_t maxWaitMs = 2000u + numFrames * 1000u;
	uint32_t elapsedMs = 0;
	Ipu6FwIsysRespInfoAbi resp {};

	while (captured < numFrames && elapsedMs < maxWaitMs) {
		if (pollIsysResp(&resp, 50u)) {
			csiErr  |= readAndClearCsi2Errors(csiPort);
			csiSync |= readAndClearCsi2Sync(csiPort);
			if (resp.error_info.error != 0 && info) {
				info->fwError        = resp.error_info.error;
				info->fwErrorDetails = resp.error_info.error_details;
			}
			fLog.appendf("  [CAP] resp=%u(%s) pin=%u bufId=%llu addr=0x%x err=%u/%u ts=0x%x%08x\n",
			             resp.type, isysRespName(resp.type), resp.pin_id,
			             static_cast<unsigned long long>(resp.pin.out_buf_id),
			             resp.pin.addr, resp.error_info.error, resp.error_info.error_details,
			             resp.timestamp[1], resp.timestamp[0]);

			if (resp.type == kIsysRespFrameSof) {
				++sofCnt;
			} else if (resp.type == kIsysRespFrameEof) {
				++eofCnt;
			} else if (resp.type == kIsysRespPinDataReady) {
				++captured;
				if (captured < numFrames) {
					auto *fb = static_cast<Ipu6FwIsysFrameBuffSetAbi *>(fFrameBufSetBuf.virt);
					memset(fb, 0, sizeof(*fb));
					fb->output_pins[0].out_buf_id = static_cast<uint64_t>(captured + 1u);
					fb->output_pins[0].addr       = fRawFrameBuf.iova;
					fb->output_pins[0].compress   = 0u;
					fb->send_irq_sof              = 1u;
					fb->send_resp_sof             = 1u;
					fb->send_irq_eof              = 0u;
					fb->send_resp_eof             = 1u;
					fb->send_irq_capture_ack      = 0u;
					fb->send_resp_capture_ack     = 1u;
					fb->send_irq_capture_done     = 0u;
					fb->send_resp_capture_done    = 1u;
					(void)sendIsysComplexCmd(0u, fb, fFrameBufSetBuf.iova, sizeof(*fb),
					                         kIsysSendStreamCapture);
				}
			}
		} else {
			elapsedMs += 50u;
			csiErr  |= readAndClearCsi2Errors(csiPort);
			csiSync |= readAndClearCsi2Sync(csiPort);
		}
	}

	// Final register sample
	csiErr  |= readAndClearCsi2Errors(csiPort);
	csiSync |= readAndClearCsi2Sync(csiPort);

	if (info) {
		info->framesCaptured = captured;
		info->sofCount       = sofCnt;
		info->eofCount       = eofCnt;
		info->csiErrorMask   = csiErr;
		info->csiSyncMask    = csiSync;
	}

	if (captured > 0 && info) {
		// Invalidate CPU cache lines before reading DMA-written Bayer pixels
		clflushRange(fRawFrameBuf.virt, info->frameBytes);
		computeFrameStats(info->width, info->height, info->stride, info);
		fCapturedWidth  = info->width;
		fCapturedHeight = info->height;
		fCapturedStride = info->stride;
		fCapturedBytes  = info->frameBytes;
		info->captureStage = 699;
		info->captureError = 0;
		fLog.appendf("  [CAP] *** CAPTURED %u/%u FRAMES! *** (SOF=%u EOF=%u csiErr=0x%x sync=0x%x min=%u max=%u mean=%u nz=%u)\n",
		             captured, numFrames, sofCnt, eofCnt, csiErr, csiSync,
		             info->sampleMin, info->sampleMax, info->sampleMean, info->nonZeroPixels);
		return true;
	}

	fLog.appendf("  [CAP] TIMEOUT: 0/%u frames (SOF=%u EOF=%u csiErr=0x%x sync=0x%x)\n",
	             numFrames, sofCnt, eofCnt, csiErr, csiSync);
	if (info) {
		info->captureStage = 650;
		info->captureError = 50;
	}
	return false;
}

void MbeIpu6Fw::stopStreamFlushAndPhy(uint32_t csiPort, MbeIpuCaptureInfoOut *info) {
	if (fStreamOpened && fIsysSyscomReady) {
		if (sendIsysSimpleCmd(0u, kIsysSendStreamFlush)) {
			Ipu6FwIsysRespInfoAbi resp {};
			for (int i = 0; i < 16; ++i) {
				if (!pollIsysResp(&resp, 250u)) break;
				if (resp.type == kIsysRespStreamFlushAck || resp.type == kIsysRespStreamStopAck) {
					fLog.appendf("  [CAP] STREAM_FLUSH ACK (err=%u)\n", resp.error_info.error);
					break;
				}
			}
		}
	}
	if (fCsi2Active) {
		const uint32_t err  = readAndClearCsi2Errors(csiPort);
		const uint32_t sync = readAndClearCsi2Sync(csiPort);
		if (info) {
			info->csiErrorMask |= err;
			info->csiSyncMask  |= sync;
		}
		(void)csi2SetStream(csiPort, 4u, false);
	}
}

void MbeIpu6Fw::stopStreamClose(MbeIpuCaptureInfoOut *info) {
	(void)info;
	if (fStreamOpened && fIsysSyscomReady) {
		if (sendIsysSimpleCmd(0u, kIsysSendStreamClose)) {
			Ipu6FwIsysRespInfoAbi resp {};
			for (int i = 0; i < 16; ++i) {
				if (!pollIsysResp(&resp, 250u)) break;
				if (resp.type == kIsysRespStreamCloseAck) {
					fLog.appendf("  [CAP] STREAM_CLOSE ACK (err=%u)\n", resp.error_info.error);
					break;
				}
			}
		}
	}
	fStreamOpened = false;
	drainPendingIsysResps();
}

bool MbeIpu6Fw::readCapturedFrameChunk(uint32_t offset, uint8_t *dst, uint32_t len, uint32_t *outCopied) const {
	if (!dst || !outCopied) return false;
	*outCopied = 0;
	if (!fRawFrameBuf.virt || fCapturedBytes == 0 || offset >= fCapturedBytes || len == 0) {
		return false;
	}
	uint32_t toCopy = fCapturedBytes - offset;
	if (toCopy > len) toCopy = len;
	if (toCopy > kMbeIpuFrameChunkMax) toCopy = kMbeIpuFrameChunkMax;
	memcpy(dst, static_cast<const uint8_t *>(fRawFrameBuf.virt) + offset, toCopy);
	*outCopied = toCopy;
	return true;
}

// ---- Phase 3: Triple-Buffered Zero-Copy 30 fps Live Streaming ----
bool MbeIpu6Fw::ensureLiveRingBuffers(uint32_t width, uint32_t height, uint32_t *outStride,
                                      uint32_t *outFrameBytes, uint32_t *outSlotStride) {
	const uint32_t stride     = static_cast<uint32_t>(alignUp(static_cast<size_t>(width) * 2u, 64u));
	const uint32_t frameBytes = stride * height;
	const uint32_t overshoot  = (stride > 4096u) ? stride : 4096u;
	const uint32_t slotStride = static_cast<uint32_t>(alignUp(static_cast<size_t>(frameBytes) + overshoot, 4096u));
	// Pre-size ring for at least 3x HI846 (3280x2464 -> 48.75 MiB) so Front<->Rear switching never reallocates
	constexpr size_t kMinRingAlloc = 3u * 16252928u;
	size_t allocBytes = static_cast<size_t>(slotStride) * kMbeIpuRingSlots;
	if (allocBytes < kMinRingAlloc) allocBytes = kMinRingAlloc;
	allocBytes = alignUp(allocBytes, 4096u);

	if (outStride)     *outStride     = stride;
	if (outFrameBytes) *outFrameBytes = frameBytes;
	if (outSlotStride) *outSlotStride = slotStride;

	if (!fStreamCfgBuf.virt) {
		if (!fStreamCfgBuf.allocPages(4096u, false)) return false;
	}
	if (!fStreamCfgBuf.iova) {
		if (!fIsysMmu.mapDmaBufAt(&fStreamCfgBuf, kIsysIovaStreamCfg, &fLog)) return false;
	}

	if (!fFrameBufSetBuf.virt) {
		if (!fFrameBufSetBuf.allocPages(4096u, false)) return false;
	}
	if (!fFrameBufSetBuf.iova) {
		if (!fIsysMmu.mapDmaBufAt(&fFrameBufSetBuf, kIsysIovaFrameBufSet, &fLog)) return false;
	}

	if (fRawFrameBuf.size < allocBytes) {
		if (fRawFrameBuf.iova) {
			fIsysMmu.unmapRange(fRawFrameBuf.iova, fRawFrameBuf.size);
			fRawFrameBuf.iova = 0;
		}
		fRawFrameBuf.freeBuf();
		if (!fRawFrameBuf.allocPages(allocBytes, false)) {
			fLog.appendf("  [LIVE] failed to allocate %zu B triple-buffer ring\n", allocBytes);
			return false;
		}
	}
	if (!fRawFrameBuf.iova) {
		if (!fIsysMmu.mapDmaBufAt(&fRawFrameBuf, kIsysIovaRawFrame, &fLog)) return false;
	}
	return true;
}

bool MbeIpu6Fw::queueLiveSlot(uint32_t slotIdx, bool isStart) {
	if (slotIdx >= kMbeIpuRingSlots || !fFrameBufSetBuf.virt || !fRawFrameBuf.iova) return false;
	// Each slot uses its own 256-byte sub-region inside fFrameBufSetBuf (96 B struct)
	const uint32_t fbOff = slotIdx * 256u;
	auto *fb = reinterpret_cast<Ipu6FwIsysFrameBuffSetAbi *>(
	    static_cast<uint8_t *>(fFrameBufSetBuf.virt) + fbOff);
	memset(fb, 0, sizeof(*fb));
	fb->output_pins[0].out_buf_id = static_cast<uint64_t>(slotIdx + 1u);
	fb->output_pins[0].addr       = fRawFrameBuf.iova + slotIdx * fLiveSlotStride;
	fb->output_pins[0].compress   = 0u;
	fb->send_irq_sof              = 1u;
	fb->send_resp_sof             = 1u;
	fb->send_irq_eof              = 0u;
	fb->send_resp_eof             = 0u;
	fb->send_irq_capture_ack      = isStart ? 1u : 0u;
	fb->send_resp_capture_ack     = isStart ? 1u : 0u;
	fb->send_irq_capture_done     = 0u;
	fb->send_resp_capture_done    = 0u;

	const uint16_t cmd = isStart ? kIsysSendStreamStartAndCapture : kIsysSendStreamCapture;
	return sendIsysComplexCmd(0u, fb, fFrameBufSetBuf.iova + fbOff, sizeof(*fb), cmd);
}

bool MbeIpu6Fw::beginLiveStream(uint32_t csiPort, uint32_t nlanes,
                                uint32_t width, uint32_t height,
                                MbeIpuStreamInfoOut *info) {
	fStreamOpened = false;
	fLiveHeldSlot = -1;
	fLiveFrameSeq = 0;
	fLiveSofCount = 0;
	fLiveEofCount = 0;

	if (!fIsysSyscomReady || !fBar0) {
		if (info) { info->stage = 701; info->error = 1; }
		return false;
	}

	uint32_t stride = 0, frameBytes = 0, slotStride = 0;
	if (!ensureLiveRingBuffers(width, height, &stride, &frameBytes, &slotStride)) {
		if (info) { info->stage = 702; info->error = 2; }
		return false;
	}
	fLiveSlotStride = slotStride;
	fLiveFrameBytes = frameBytes;
	if (info) {
		info->width        = width;
		info->height       = height;
		info->stride       = stride;
		info->frameBytes   = frameBytes;
		info->slotStride   = slotStride;
		info->numSlots     = kMbeIpuRingSlots;
		info->mapBytes     = static_cast<uint32_t>(fRawFrameBuf.size);
		info->bitsPerPixel = 10u;
	}

	drainPendingIsysResps();
	configureSafeIwake();

	// 1. STREAM_OPEN
	auto *sc = static_cast<Ipu6FwIsysStreamCfgDataAbi *>(fStreamCfgBuf.virt);
	memset(sc, 0, sizeof(*sc));
	sc->src             = static_cast<uint8_t>(csiPort);
	sc->vc              = 0u;
	sc->isl_use         = 0u;
	sc->sensor_type     = 0u;
	sc->nof_input_pins  = 1u;
	sc->nof_output_pins = 1u;

	sc->input_pins[0].input_res.width           = width;
	sc->input_pins[0].input_res.height          = height;
	sc->input_pins[0].dt                        = kMipiDtRaw10;
	sc->input_pins[0].mipi_store_mode           = 0u;
	sc->input_pins[0].bits_per_pix              = 10u;
	sc->input_pins[0].mapped_dt                 = 0x40u;
	sc->input_pins[0].mipi_decompression        = 0u;
	sc->input_pins[0].crop_first_and_last_lines = 0u;
	sc->input_pins[0].capture_mode              = 0u;

	sc->output_pins[0].output_res.width              = width;
	sc->output_pins[0].output_res.height             = height;
	sc->output_pins[0].stride                        = stride;
	sc->output_pins[0].s2m_pixel_soc_pixel_remapping = kIsysRemapNone;
	sc->output_pins[0].csi_be_soc_pixel_remapping    = kIsysRemapNone;
	sc->output_pins[0].send_irq                      = 1u;
	sc->output_pins[0].input_pin_id                  = 0u;
	sc->output_pins[0].pt                            = kIsysPinTypeRawSoc;
	sc->output_pins[0].ft                            = kIsysFrameFmtRaw16;
	sc->output_pins[0].snoopable                     = 1u;
	sc->output_pins[0].error_handling_enable         = 0u;
	sc->output_pins[0].sensor_type                   = fSensorTypeCounter++;
	if (fSensorTypeCounter > 19u) fSensorTypeCounter = kIsysSensorTypeStart;

	fLog.appendf("  [LIVE] STREAM_OPEN port=%u %ux%u stride=%u slotStride=%u ringBytes=%zu\n",
	             csiPort, width, height, stride, slotStride, fRawFrameBuf.size);

	if (!sendIsysComplexCmd(0u, sc, fStreamCfgBuf.iova, sizeof(*sc), kIsysSendStreamOpen)) {
		if (info) { info->stage = 710; info->error = 10; }
		return false;
	}

	Ipu6FwIsysRespInfoAbi resp {};
	bool opened = false;
	for (int tries = 0; tries < 8; ++tries) {
		if (!pollIsysResp(&resp, 1500u)) break;
		if (resp.type == kIsysRespStreamOpenDone) {
			if (resp.error_info.error != 0) {
				fLog.appendf("  [LIVE] STREAM_OPEN err=%u/%u\n",
				             resp.error_info.error, resp.error_info.error_details);
				if (info) { info->stage = 712; info->error = 12; }
				return false;
			}
			opened = true;
			break;
		}
	}
	if (!opened) {
		fLog.appendf("  [LIVE] STREAM_OPEN timeout\n");
		if (info) { info->stage = 711; info->error = 11; }
		return false;
	}
	fStreamOpened = true;

	// 2. STREAM_START_AND_CAPTURE with slot 0
	if (!queueLiveSlot(0u, true)) {
		if (info) { info->stage = 720; info->error = 20; }
		return false;
	}

	bool started = false;
	for (int tries = 0; tries < 8; ++tries) {
		if (!pollIsysResp(&resp, 1500u)) break;
		if (resp.type == kIsysRespStreamStartAndCaptureAck || resp.type == kIsysRespStreamStartAck) {
			if (resp.error_info.error != 0) {
				fLog.appendf("  [LIVE] START_AND_CAPTURE err=%u/%u\n",
				             resp.error_info.error, resp.error_info.error_details);
				if (info) { info->stage = 722; info->error = 22; }
				return false;
			}
			started = true;
			break;
		}
	}
	if (!started) {
		fLog.appendf("  [LIVE] START_AND_CAPTURE timeout\n");
		if (info) { info->stage = 721; info->error = 21; }
		return false;
	}

	// 3. Enable CSI-2 RX + MCD D-PHY
	if (!csi2SetStream(csiPort, nlanes, true)) {
		if (info) { info->stage = 730; info->error = 30; }
		return false;
	}

	if (info) { info->stage = 740; info->error = 0; }
	return true;
}

void MbeIpu6Fw::primeLiveStreamSlots() {
	// Queue slots 1 and 2 right after sensor STREAM_ON so all 3 slots stay in flight (zero suspension!)
	for (uint32_t s = 1u; s < kMbeIpuRingSlots; ++s) {
		(void)queueLiveSlot(s, false);
	}
}

bool MbeIpu6Fw::waitNextLiveFrame(uint32_t csiPort, uint32_t timeoutMs, MbeIpuFrameReadyOut *out) {
	if (!out) return false;
	memset(out, 0, sizeof(*out));
	if (!fStreamOpened || !fIsysSyscomReady) {
		out->error = 2u;
		return false;
	}

	// Return previously held userspace slot back to IPU6 ISYS before waiting for next completed frame
	if (fLiveHeldSlot >= 0 && static_cast<uint32_t>(fLiveHeldSlot) < kMbeIpuRingSlots) {
		(void)queueLiveSlot(static_cast<uint32_t>(fLiveHeldSlot), false);
		fLiveHeldSlot = -1;
	}

	if (timeoutMs == 0) timeoutMs = 100u;
	if (timeoutMs > 2000u) timeoutMs = 2000u;

	uint32_t elapsedMs = 0;
	while (elapsedMs < timeoutMs) {
		// Drain all immediately available responses without sleeping
		bool gotAny = false;
		while (true) {
			auto *tok = static_cast<Ipu6FwIsysRespInfoAbi *>(syscomRecvGetToken(kIsysBaseMsgRecvQ));
			if (!tok) break;
			gotAny = true;
			Ipu6FwIsysRespInfoAbi resp {};
			memcpy(&resp, tok, sizeof(resp));
			syscomRecvPutToken(kIsysBaseMsgRecvQ);

			if (resp.error_info.error != 0) {
				out->fwError = resp.error_info.error;
			}
			if (resp.type == kIsysRespFrameSof) {
				++fLiveSofCount;
			} else if (resp.type == kIsysRespFrameEof) {
				++fLiveEofCount;
			} else if (resp.type == kIsysRespPinDataReady) {
				uint32_t slotIdx = 0;
				if (resp.pin.out_buf_id >= 1ULL && resp.pin.out_buf_id <= kMbeIpuRingSlots) {
					slotIdx = static_cast<uint32_t>(resp.pin.out_buf_id - 1ULL);
				}
				// Ensure CPU cache is coherent for the newly completed DMA slot
				uint8_t *slotPtr = static_cast<uint8_t *>(fRawFrameBuf.virt) +
				                   static_cast<size_t>(slotIdx) * fLiveSlotStride;
				clflushRange(slotPtr, fLiveFrameBytes);

				fLiveHeldSlot     = static_cast<int32_t>(slotIdx);
				out->slotIndex    = slotIdx;
				out->frameSeq     = ++fLiveFrameSeq;
				out->sofCount     = fLiveSofCount;
				out->eofCount     = fLiveEofCount;
				out->csiErrorMask = readAndClearCsi2Errors(csiPort);
				out->timestampRaw = (static_cast<uint64_t>(resp.timestamp[1]) << 32) |
				                    static_cast<uint64_t>(resp.timestamp[0]);
				out->error        = 0u;
				return true;
			}
		}
		if (!gotAny) {
			IOSleep(1);
			++elapsedMs;
		}
	}

	out->sofCount     = fLiveSofCount;
	out->eofCount     = fLiveEofCount;
	out->csiErrorMask = readAndClearCsi2Errors(csiPort);
	out->error        = 1u; // timeout
	return false;
}

void MbeIpu6Fw::stopLiveFlushAndPhy(uint32_t csiPort) {
	fLiveHeldSlot = -1;
	stopStreamFlushAndPhy(csiPort, nullptr);
}

void MbeIpu6Fw::stopLiveClose() {
	stopStreamClose(nullptr);
}

void MbeIpu6Fw::fillStatus(MbeIpuStatusOut *out, bool bar0Accessible) const {
	if (!out) return;
	out->abiVersion      = kMbeIpuUserClientAbiVersion;
	out->fwUploadedSize  = fFwReceived;
	out->fwTotalSize     = fFwTotalSize;
	out->fwPkgDate       = fFwPkgDate;
	out->cseAuthed       = fCseAuthed ? 1u : 0u;
	out->isysPowered     = fIsysPowered ? 1u : 0u;
	out->isysSyscomReady = fIsysSyscomReady ? 1u : 0u;
	out->lastStepError   = fLastStepError;
	out->lastStepCode    = fLastStepCode;
	out->bootloaderSts   = fLastBootloaderSts;
	if (fBar0 && bar0Accessible) {
		out->securityCtl = rd32(fBar0, kIpu6BtrsSecurityCtl);
		out->secureMode  = (out->securityCtl & kIpu6SecFwSecureMode) ? 1u : 0u;
		out->pwrState    = rd32(fBar0, kIpu6BtrsPwrState);
		out->isrStatus   = rd32(fBar0, kIpu6BtrsIsrStatus);
		out->btrsCtrl    = rd32(fBar0, kIpu6BtrsCtrl);
		out->sku         = rd32(fBar0, kIpu6BtrsSku);
		out->syscomState = rd32(fBar0, kIpu6BtrsFwBootParams0 + 4u);
		out->spcStatus   = fIsysPowered ? rd32(fBar0, kIpu6IsysSpcOff) : 0u;
	} else {
		out->securityCtl = fCachedSecCtl;
		out->secureMode  = (fCachedSecCtl & kIpu6SecFwSecureMode) ? 1u : 0u;
		out->pwrState    = fCachedPwrState;
		out->isrStatus   = 0u;
		out->btrsCtrl    = fCachedBtrsCtrl;
		out->sku         = fCachedSku;
		out->syscomState = 0u;
		out->spcStatus   = 0u;
	}
}

void MbeIpu6Fw::copyFwLog(char *dst, size_t dstCap) const {
	if (!dst || dstCap == 0) return;
	if (fLog.data && fLog.len > 0) {
		const size_t n = (fLog.len < dstCap - 1u) ? fLog.len : (dstCap - 1u);
		memcpy(dst, fLog.data, n);
		dst[n] = '\0';
	} else {
		snprintf(dst, dstCap, "(empty)");
	}
}

} // namespace mbeipu
