// SPDX-License-Identifier: MIT
// MbeGxfp5130.cpp — Pure IOKit eSPI/PCH Mailbox + GPIO Transport Driver for
// Goodix GXFP5130 Fingerprint Sensor (\_SB.WTFP) on Huawei MateBook E 2023 (DRR-WXX).
//
// Constraints & Design:
//  - 100% pure IOKit (zero Lilu dependency, zero Lilu trampoline usage, zero kernel hooks)
//  - Matches IOACPIPlatformDevice IONameMatch = "GXFP5130" (\_SB.WTFP, _STA=0x0F)
//  - Maps 4 KiB Mailbox MMIO window (0xFE0B1800: TX +0x000 [512 B], RX +0x200 [3584 B])
//  - Resolves all 3 Alder Lake-P INTC1055 GPIO pads via \_SB.GGRP / GNMB / GADR:
//      * GPIN (0x09070017): GpioInt Level Active-High (EC -> Host RX ready)
//      * SPIN (0x09080008): GpioIo Output Active-High (Host -> EC write-done strobe)
//      * CPIN (0x09070013): GpioIo Output Active-High (Host -> EC read-done strobe)
//  - Boot-time start() is strictly read-only (maps MMIO & GPIO pages, snapshots state)
//  - Zero idle timers, zero idle polling, zero idle interrupts (100% sleep/power friendly)
//  - Exposes privileged exclusive IOUserClient (MbeGxfpUserClient) + sysctl debug.mbegxfp.diag
//  - Boot-args:
//      -mbefpoff : completely disable driver (do not attach to WTFP)
//      -mbefp-ro : read-only mode (diagnostics only, block TX/strobe writes)
//      -mbefpdbg : verbose IOLog diagnostics

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/sysctl.h>

#include "MbeGxfpUserClient.h"

#define FPLOG(fmt, ...) IOLog("MbeGxfp5130: " fmt "\n", ##__VA_ARGS__)

namespace {

constexpr const char *kDriverVersion = "0.1.1";

// Exact Alder Lake-P GPIO_PAD IDs verified from DSDT.aml \_SB.WTFP._CRS & _INI
constexpr uint32_t kPadIrq       = 0x09070017u; // GPIN (GpioInt, Level, ActiveHigh)
constexpr uint32_t kPadWriteDone = 0x09080008u; // SPIN (GpioIo, OutputOnly, ActiveHigh)
constexpr uint32_t kPadReadDone  = 0x09070013u; // CPIN (GpioIo, OutputOnly, ActiveHigh)

// Strobe pulse timings matching gxfpmoc kernel/gxfp.c
constexpr uint32_t kWriteDonePreUs  = 50u;
constexpr uint32_t kWriteDoneHighMs = 4u;  // 4000 us via IOSleep(4) to avoid busy-spin
constexpr uint32_t kWriteDonePostUs = 200u;
constexpr uint32_t kReadDoneHighUs  = 50u;
constexpr uint32_t kReadDonePostUs  = 200u;

// Intel Alder Lake-P PCH GPIO PADCFG0 bits
constexpr uint32_t kPadCfg0TxState = (1u << 0);
constexpr uint32_t kPadCfg0RxState = (1u << 1);
constexpr uint32_t kPadCfg0TxDis   = (1u << 8);
constexpr uint32_t kPadCfg0RxDis   = (1u << 9);
constexpr uint32_t kPadCfg0Pmode   = (7u << 10);

constexpr size_t kSysctlBufCap = 2048u;

IOPMPowerState kPowerStates[2] = {
	{ kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ kIOPMPowerStateVersion1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
};

static uint64_t monotonicNs() {
	uint64_t abstime = 0, ns = 0;
	clock_get_uptime(&abstime);
	absolutetime_to_nanoseconds(abstime, &ns);
	return ns;
}

static uint64_t monotonicMs() {
	return monotonicNs() / 1000000ull;
}

static inline uint64_t readLE64Unaligned(const uint8_t *p) {
	uint64_t v = 0;
	memcpy(&v, p, sizeof(v));
	return v;
}

static inline void writeLE64Unaligned(uint8_t *p, uint64_t v) {
	memcpy(p, &v, sizeof(v));
}

struct GpioPadMap {
	uint32_t            padId = 0;
	uint64_t            padPhys = 0;
	IOMemoryDescriptor *md = nullptr;
	IOMemoryMap        *map = nullptr;
	volatile uint32_t  *cfg0 = nullptr;
	volatile uint32_t  *cfg1 = nullptr;
	uint32_t            cfg0Before = 0;

	void cleanup() {
		cfg0 = nullptr;
		cfg1 = nullptr;
		OSSafeReleaseNULL(map);
		OSSafeReleaseNULL(md);
		padPhys = 0;
	}

	bool mapPad(uint32_t id, uint64_t phys) {
		cleanup();
		padId = id;
		padPhys = phys;
		if (phys == 0 || (phys & 0x3ull) != 0) return false;
		const uint64_t pageBase = phys & ~0xFFFull;
		const uint32_t pageOff  = static_cast<uint32_t>(phys & 0xFFFull);
		if (pageOff + 8u > 0x1000u) return false;

		md = IOMemoryDescriptor::withPhysicalAddress(
		    static_cast<IOPhysicalAddress>(pageBase), 0x1000u, kIODirectionInOut);
		if (!md) return false;

		map = md->map(kIOMapInhibitCache);
		if (!map) {
			OSSafeReleaseNULL(md);
			return false;
		}

		const uintptr_t va = static_cast<uintptr_t>(map->getVirtualAddress());
		if (!va) {
			cleanup();
			return false;
		}
		cfg0 = reinterpret_cast<volatile uint32_t *>(va + pageOff);
		cfg1 = reinterpret_cast<volatile uint32_t *>(va + pageOff + 4u);
		cfg0Before = *cfg0;
		return true;
	}

	uint32_t readCfg0() const { return cfg0 ? *cfg0 : 0xFFFFFFFFu; }
	uint32_t readCfg1() const { return cfg1 ? *cfg1 : 0xFFFFFFFFu; }

	int readInputLevel(bool activeLow = false) const {
		if (!cfg0) return -1;
		// Intel PCH PADCFG0.GPIORXSTATE (bit 1) is the raw (non-RXINV) physical pin level.
		const uint32_t v = *cfg0;
		int bit = (v & kPadCfg0RxState) ? 1 : 0;
		return activeLow ? (bit ^ 1) : bit;
	}

	bool writeOutputLevel(bool high) {
		if (!cfg0) return false;
		const uint32_t cur = *cfg0;
		const uint32_t desired = (cur & ~(kPadCfg0Pmode | kPadCfg0TxDis | kPadCfg0TxState)) |
		                         (high ? kPadCfg0TxState : 0u);
		*cfg0 = desired;
		(void)*cfg0; // flush posted write before delay
		return true;
	}

	bool ensureInputEnabled() {
		if (!cfg0) return false;
		const uint32_t cur = *cfg0;
		const uint32_t desired = (cur & ~(kPadCfg0Pmode | kPadCfg0RxDis)) | kPadCfg0TxDis;
		if (desired != cur) {
			*cfg0 = desired;
			(void)*cfg0;
		}
		return true;
	}
};

} // namespace

class MbeGxfpUserClient;

class MbeGxfp5130 : public IOService {
	OSDeclareDefaultStructors(MbeGxfp5130)

private:
	IOACPIPlatformDevice *fAcpi = nullptr;
	IOMemoryMap          *fWindowMap = nullptr;
	volatile uint8_t     *fWindow = nullptr;
	uint64_t              fMmioPhys = 0;
	uint32_t              fMmioLen = 0;

	GpioPadMap            fGpioIrq {};
	GpioPadMap            fGpioWriteDone {};
	GpioPadMap            fGpioReadDone {};

	uint8_t              *fTxBuf = nullptr;
	uint8_t              *fRxBuf = nullptr;

	IOLock               *fStateLock = nullptr;
	IOLock               *fTxLock = nullptr;
	IOLock               *fRxLock = nullptr;

	MbeGxfpUserClient    *fActiveClient = nullptr;

	bool                  fHwReady = false;
	bool                  fGpiosResolved = false;
	bool                  fGpiosConfigured = false;
	bool                  fReadOnly = false;
	bool                  fDebugLog = false;
	bool                  fStrobeActiveLow = true;  // Verified on MateBook E 2023: BIOS boots SPIN/CPIN = 0x84000201 (idle HIGH) & ACPICA GpioIo flags=0x02 -> active_low
	bool                  fIrqActiveLow = false;    // Verified on MateBook E 2023: DSDT GPIN is Level ActiveHigh & BIOS boots GPIORXSTATE=0
	volatile int32_t      fSuspended = 0;
	volatile int32_t      fStopping = 0;
	volatile int32_t      fInFlight = 0;
	unsigned long         fPowerState = 1;

	uint64_t              fTxCount = 0;
	uint64_t              fRxCount = 0;
	uint64_t              fFlushCount = 0;
	uint32_t              fSuspendCount = 0;
	uint32_t              fResumeCount = 0;

	uint8_t               fBootTxHead[16] = {};
	uint8_t               fBootRxHead[16] = {};

	static IOACPIPlatformDevice *findAcpiWithMethod(IOACPIPlatformDevice *start, const char *method) {
		IORegistryEntry *cur = start;
		while (cur) {
			if (IOACPIPlatformDevice *acpi = OSDynamicCast(IOACPIPlatformDevice, cur)) {
				if (acpi->validateObject(method) == kIOReturnSuccess) {
					acpi->retain();
					return acpi;
				}
			}
			cur = cur->getParentEntry(gIOACPIPlane);
		}
		return nullptr;
	}

	static uint64_t resolvePadPhys(IOACPIPlatformDevice *owner, uint32_t padId) {
		if (!owner) return 0;
		OSNumber *nPad  = OSNumber::withNumber(static_cast<unsigned long long>(padId), 32);
		OSNumber *nMode = OSNumber::withNumber(2ull, 32);
		if (!nPad || !nMode) {
			OSSafeReleaseNULL(nPad);
			OSSafeReleaseNULL(nMode);
			return 0;
		}
		OSObject *arg1[1] = { nPad };
		UInt64 grp = 0, num = 0, base = 0;
		uint64_t phys = 0;
		if (owner->evaluateInteger("GGRP", &grp, arg1, 1) == kIOReturnSuccess &&
		    owner->evaluateInteger("GNMB", &num, arg1, 1) == kIOReturnSuccess) {
			OSNumber *nGrp = OSNumber::withNumber(grp, 32);
			if (nGrp) {
				OSObject *argAdr[2] = { nGrp, nMode };
				if (owner->evaluateInteger("GADR", &base, argAdr, 2) == kIOReturnSuccess && base != 0) {
					phys = base + num * 0x10ull;
				}
				nGrp->release();
			}
		}
		nPad->release();
		nMode->release();
		return phys;
	}

	bool resolveAndMapGpios() {
		IOACPIPlatformDevice *owner = findAcpiWithMethod(fAcpi, "GGRP");
		if (!owner) {
			FPLOG("failed to locate ACPI ancestor owning GGRP/GNMB/GADR");
			return false;
		}

		const uint64_t pIrq = resolvePadPhys(owner, kPadIrq);
		const uint64_t pWr  = resolvePadPhys(owner, kPadWriteDone);
		const uint64_t pRd  = resolvePadPhys(owner, kPadReadDone);
		owner->release();

		const bool okIrq = fGpioIrq.mapPad(kPadIrq, pIrq);
		const bool okWr  = fGpioWriteDone.mapPad(kPadWriteDone, pWr);
		const bool okRd  = fGpioReadDone.mapPad(kPadReadDone, pRd);

		FPLOG("GPIO pads: IRQ(0x%08x)->0x%llx cfg0=0x%08x | WD(0x%08x)->0x%llx cfg0=0x%08x | RD(0x%08x)->0x%llx cfg0=0x%08x",
		      kPadIrq, (unsigned long long)pIrq, fGpioIrq.cfg0Before,
		      kPadWriteDone, (unsigned long long)pWr, fGpioWriteDone.cfg0Before,
		      kPadReadDone, (unsigned long long)pRd, fGpioReadDone.cfg0Before);

		return okIrq && okWr && okRd;
	}

	void setStrobeLogical(GpioPadMap &pad, bool asserted) {
		const bool physHigh = fStrobeActiveLow ? !asserted : asserted;
		(void)pad.writeOutputLevel(physHigh);
	}

	int readIrqAsserted() const {
		return fGpioIrq.readInputLevel(fIrqActiveLow);
	}

	void configureGpiosLocked() {
		if (fReadOnly || !fGpiosResolved || fGpiosConfigured) return;
		setStrobeLogical(fGpioWriteDone, false);
		setStrobeLogical(fGpioReadDone, false);
		(void)fGpioIrq.ensureInputEnabled();
		fGpiosConfigured = true;
		if (fDebugLog) {
			FPLOG("configured GPIOs: IRQ=0x%08x WD=0x%08x RD=0x%08x (strobeAL=%d irqAL=%d)",
			      fGpioIrq.readCfg0(), fGpioWriteDone.readCfg0(), fGpioReadDone.readCfg0(),
			      fStrobeActiveLow ? 1 : 0, fIrqActiveLow ? 1 : 0);
		}
	}

	void pulseWriteDone() {
		setStrobeLogical(fGpioWriteDone, false);
		IODelay(kWriteDonePreUs);
		setStrobeLogical(fGpioWriteDone, true);
		IOSleep(kWriteDoneHighMs);
		setStrobeLogical(fGpioWriteDone, false);
		IODelay(kWriteDonePostUs);
	}

	void pulseReadDone() {
		setStrobeLogical(fGpioReadDone, true);
		IODelay(kReadDoneHighUs);
		setStrobeLogical(fGpioReadDone, false);
		IODelay(kReadDonePostUs);
	}

	void readRxWindowTo(uint8_t *dst) {
		volatile uint8_t *rxBase = fWindow + mbegxfp::kGxfpRxOffset;
		for (uint32_t off = 0; off < mbegxfp::kGxfpRxMax; off += 8u) {
			const uint64_t val = *reinterpret_cast<volatile uint64_t *>(rxBase + off);
			writeLE64Unaligned(dst + off, val);
		}
		OSSynchronizeIO();
	}

	void writeTxWindowFrom(const uint8_t *src, uint32_t alignedLen) {
		volatile uint8_t *txBase = fWindow + mbegxfp::kGxfpTxOffset;
		for (uint32_t off = 0; off < alignedLen; off += 8u) {
			const uint64_t val = readLE64Unaligned(src + off);
			*reinterpret_cast<volatile uint64_t *>(txBase + off) = val;
		}
		OSSynchronizeIO();
	}

	bool enterOp() {
		IOLockLock(fStateLock);
		if (fStopping || fSuspended || !fHwReady) {
			IOLockUnlock(fStateLock);
			return false;
		}
		fInFlight++;
		IOLockUnlock(fStateLock);
		return true;
	}

	void leaveOp() {
		IOLockLock(fStateLock);
		if (fInFlight > 0) fInFlight--;
		IOLockUnlock(fStateLock);
	}

	void publishIoRegProperties() {
		setProperty("MbeGxfpVersion", kDriverVersion);
		setProperty("MbeGxfpMmioPhys", static_cast<unsigned long long>(fMmioPhys), 64);
		setProperty("MbeGxfpMmioLen", static_cast<unsigned long long>(fMmioLen), 32);
		setProperty("MbeGxfpGpiosResolved", fGpiosResolved ? kOSBooleanTrue : kOSBooleanFalse);
		setProperty("MbeGxfpReadOnly", fReadOnly ? kOSBooleanTrue : kOSBooleanFalse);
		setProperty("MbeGxfpIrqPadPhys", static_cast<unsigned long long>(fGpioIrq.padPhys), 64);
		setProperty("MbeGxfpWriteDonePadPhys", static_cast<unsigned long long>(fGpioWriteDone.padPhys), 64);
		setProperty("MbeGxfpReadDonePadPhys", static_cast<unsigned long long>(fGpioReadDone.padPhys), 64);
		setProperty("MbeGxfpIrqCfg0Boot", static_cast<unsigned long long>(fGpioIrq.cfg0Before), 32);
		setProperty("MbeGxfpWriteDoneCfg0Boot", static_cast<unsigned long long>(fGpioWriteDone.cfg0Before), 32);
		setProperty("MbeGxfpReadDoneCfg0Boot", static_cast<unsigned long long>(fGpioReadDone.cfg0Before), 32);
	}

public:
	IOService *probe(IOService *provider, SInt32 *score) override;
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
	                       OSDictionary *properties, IOUserClient **handler) override;

	IOReturn ucAttachClient(MbeGxfpUserClient *client);
	void     ucDetachClient(MbeGxfpUserClient *client);
	IOReturn ucGetStatus(mbegxfp::MbeGxfpStatusOut *out);
	IOReturn ucWriteTx(const uint8_t *data, uint32_t len);
	IOReturn ucReadRx(uint32_t timeoutMs, mbegxfp::MbeGxfpRxRecord *outRec);
	IOReturn ucPollRx(uint32_t timeoutMs, uint32_t *outReady);
	IOReturn ucFlushRx(bool drainHw, uint32_t *outDrained);
	IOReturn ucSetConfig(uint32_t cfgFlags);
	IOReturn ucPeekMailbox(uint32_t offset, uint8_t *outBuf, uint32_t len);

	size_t formatDiag(char *buf, size_t cap);
};

class MbeGxfpUserClient : public IOUserClient {
	OSDeclareDefaultStructors(MbeGxfpUserClient)

private:
	MbeGxfp5130 *fOwner = nullptr;
	task_t       fTask = nullptr;
	bool         fOwnedExclusive = false;

public:
	bool initWithTask(task_t owningTask, void *securityToken, UInt32 type,
	                  OSDictionary *properties) override;
	bool start(IOService *provider) override;
	IOReturn clientClose() override;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	                        IOExternalMethodDispatch *dispatch, OSObject *target,
	                        void *reference) override;
};

OSDefineMetaClassAndStructors(MbeGxfp5130, IOService)
OSDefineMetaClassAndStructors(MbeGxfpUserClient, IOUserClient)

// ---- sysctl debug.mbegxfp.diag ----
static MbeGxfp5130 *gGxfpInst = nullptr;

static int sysctlDiagHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
	MbeGxfp5130 *inst = gGxfpInst;
	if (!inst) return ENODEV;
	char *buf = static_cast<char *>(IOMalloc(kSysctlBufCap));
	if (!buf) return ENOMEM;
	const size_t n = inst->formatDiag(buf, kSysctlBufCap);
	const int err = SYSCTL_OUT(req, buf, n + 1u);
	IOFree(buf, kSysctlBufCap);
	return err;
}

SYSCTL_NODE(_debug, OID_AUTO, mbegxfp, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "MbeGxfp5130 diagnostics");
SYSCTL_PROC(_debug_mbegxfp, OID_AUTO, diag,
            CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlDiagHandler, "A", "MbeGxfp5130 status and register snapshot");

// ---- MbeGxfp5130 lifecycle ----

IOService *MbeGxfp5130::probe(IOService *provider, SInt32 *score) {
	int dummy = 0;
	if (PE_parse_boot_argn("-mbefpoff", &dummy, sizeof(dummy))) {
		FPLOG("disabled by -mbefpoff boot-arg");
		return nullptr;
	}
	return IOService::probe(provider, score);
}

bool MbeGxfp5130::start(IOService *provider) {
	int dummy = 0;
	if (PE_parse_boot_argn("-mbefpoff", &dummy, sizeof(dummy))) {
		return false;
	}
	fReadOnly = PE_parse_boot_argn("-mbefp-ro", &dummy, sizeof(dummy));
	fDebugLog = PE_parse_boot_argn("-mbefpdbg", &dummy, sizeof(dummy));

	if (!IOService::start(provider)) return false;

	fAcpi = OSDynamicCast(IOACPIPlatformDevice, provider);
	if (!fAcpi) {
		FPLOG("provider is not IOACPIPlatformDevice");
		return false;
	}
	fAcpi->retain();

	fStateLock = IOLockAlloc();
	fTxLock    = IOLockAlloc();
	fRxLock    = IOLockAlloc();
	fTxBuf     = static_cast<uint8_t *>(IOMalloc(mbegxfp::kGxfpTxMax));
	fRxBuf     = static_cast<uint8_t *>(IOMalloc(mbegxfp::kGxfpRxMax));
	if (!fStateLock || !fTxLock || !fRxLock || !fTxBuf || !fRxBuf) {
		FPLOG("failed to allocate locks or buffers");
		stop(provider);
		return false;
	}
	memset(fTxBuf, 0, mbegxfp::kGxfpTxMax);
	memset(fRxBuf, 0, mbegxfp::kGxfpRxMax);

	// Map 4 KiB eSPI/PCH Mailbox MMIO window from ACPI IODeviceMemory[0]
	fWindowMap = fAcpi->mapDeviceMemoryWithIndex(0, kIOMapInhibitCache);
	if (!fWindowMap) {
		FPLOG("mapDeviceMemoryWithIndex(0) failed");
		stop(provider);
		return false;
	}
	fMmioPhys = static_cast<uint64_t>(fWindowMap->getPhysicalAddress());
	fMmioLen  = static_cast<uint32_t>(fWindowMap->getLength());
	fWindow   = reinterpret_cast<volatile uint8_t *>(fWindowMap->getVirtualAddress());
	if (!fWindow || fMmioLen < mbegxfp::kGxfpWindowSize) {
		FPLOG("invalid mailbox window phys=0x%llx len=0x%x",
		      (unsigned long long)fMmioPhys, fMmioLen);
		stop(provider);
		return false;
	}

	// Strictly read-only boot snapshot of first 16 bytes of TX and RX windows
	for (uint32_t off = 0; off < 16u; off += 8u) {
		writeLE64Unaligned(fBootTxHead + off,
		                   *reinterpret_cast<volatile uint64_t *>(fWindow + mbegxfp::kGxfpTxOffset + off));
		writeLE64Unaligned(fBootRxHead + off,
		                   *reinterpret_cast<volatile uint64_t *>(fWindow + mbegxfp::kGxfpRxOffset + off));
	}
	OSSynchronizeIO();

	// Resolve and map all 3 ACPI GPIO pads read-only at boot
	fGpiosResolved = resolveAndMapGpios();
	fHwReady = (fWindow != nullptr) && fGpiosResolved;

	publishIoRegProperties();

	// Register Power Management (2 states: 0=sleep, 1=active; zero timers/polling when idle)
	PMinit();
	provider->joinPMtree(this);
	registerPowerDriver(this, kPowerStates, 2);

	gGxfpInst = this;
	sysctl_register_oid(&sysctl__debug_mbegxfp);
	sysctl_register_oid(&sysctl__debug_mbegxfp_diag);

	FPLOG("v%s started: mmio=0x%llx (len=0x%x) gpios=%d irqLevel=%d ro=%d strobeAL=%d",
	      kDriverVersion, (unsigned long long)fMmioPhys, fMmioLen,
	      fGpiosResolved ? 1 : 0, readIrqAsserted(), fReadOnly ? 1 : 0, fStrobeActiveLow ? 1 : 0);

	registerService();
	return true;
}

IOReturn MbeGxfp5130::setPowerState(unsigned long powerStateOrdinal, IOService *) {
	if (powerStateOrdinal == fPowerState) {
		return kIOPMAckImplied;
	}

	if (powerStateOrdinal == 0) {
		// Entering sleep: signal any active waiter to abort immediately
		IOLockLock(fStateLock);
		fSuspended = 1;
		IOLockUnlock(fStateLock);

		// Wait briefly for any in-flight register transaction to finish cleanly
		for (int i = 0; i < 50; ++i) {
			IOLockLock(fStateLock);
			const int32_t inflight = fInFlight;
			IOLockUnlock(fStateLock);
			if (inflight == 0) break;
			IOSleep(2);
		}

		// Ensure strobe outputs are idle (deasserted) before sleep
		if (fGpiosConfigured && !fReadOnly) {
			setStrobeLogical(fGpioWriteDone, false);
			setStrobeLogical(fGpioReadDone, false);
		}

		IOLockLock(fStateLock);
		fPowerState = 0;
		fSuspendCount++;
		IOLockUnlock(fStateLock);
		FPLOG("suspended (count=%u)", fSuspendCount);
	} else {
		IOLockLock(fStateLock);
		fPowerState = 1;
		fResumeCount++;
		fGpiosConfigured = false; // re-verify GPIO directions on next I/O after resume
		fSuspended = 0;
		IOLockUnlock(fStateLock);
		FPLOG("resumed (count=%u irqLevel=%d)", fResumeCount, readIrqAsserted());
	}

	return kIOPMAckImplied;
}

void MbeGxfp5130::stop(IOService *provider) {
	if (fStateLock) {
		IOLockLock(fStateLock);
		fStopping = 1;
		IOLockUnlock(fStateLock);

		for (int i = 0; i < 50; ++i) {
			IOLockLock(fStateLock);
			const int32_t inflight = fInFlight;
			IOLockUnlock(fStateLock);
			if (inflight == 0) break;
			IOSleep(2);
		}
	} else {
		fStopping = 1;
	}

	if (gGxfpInst == this) {
		sysctl_unregister_oid(&sysctl__debug_mbegxfp_diag);
		sysctl_unregister_oid(&sysctl__debug_mbegxfp);
		gGxfpInst = nullptr;
	}

	PMstop();

	if (fGpiosConfigured && !fReadOnly) {
		setStrobeLogical(fGpioWriteDone, false);
		setStrobeLogical(fGpioReadDone, false);
	}

	fGpioIrq.cleanup();
	fGpioWriteDone.cleanup();
	fGpioReadDone.cleanup();

	fWindow = nullptr;
	OSSafeReleaseNULL(fWindowMap);
	OSSafeReleaseNULL(fAcpi);

	if (fTxBuf) { IOFree(fTxBuf, mbegxfp::kGxfpTxMax); fTxBuf = nullptr; }
	if (fRxBuf) { IOFree(fRxBuf, mbegxfp::kGxfpRxMax); fRxBuf = nullptr; }

	if (fRxLock)    { IOLockFree(fRxLock);    fRxLock = nullptr; }
	if (fTxLock)    { IOLockFree(fTxLock);    fTxLock = nullptr; }
	if (fStateLock) { IOLockFree(fStateLock); fStateLock = nullptr; }

	IOService::stop(provider);
}

// ---- UserClient operations ----

IOReturn MbeGxfp5130::ucAttachClient(MbeGxfpUserClient *client) {
	if (!client) return kIOReturnBadArgument;
	IOLockLock(fStateLock);
	if (fStopping) {
		IOLockUnlock(fStateLock);
		return kIOReturnNotAttached;
	}
	if (fActiveClient != nullptr) {
		IOLockUnlock(fStateLock);
		return kIOReturnExclusiveAccess;
	}
	fActiveClient = client;
	IOLockUnlock(fStateLock);
	return kIOReturnSuccess;
}

void MbeGxfp5130::ucDetachClient(MbeGxfpUserClient *client) {
	if (!fStateLock) return;
	IOLockLock(fStateLock);
	if (fActiveClient == client) {
		fActiveClient = nullptr;
	}
	IOLockUnlock(fStateLock);
}

IOReturn MbeGxfp5130::ucGetStatus(mbegxfp::MbeGxfpStatusOut *out) {
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));

	IOLockLock(fStateLock);
	out->abiVersion = mbegxfp::kMbeGxfpAbiVersion;
	uint32_t flags = 0;
	if (fHwReady)         flags |= (1u << 0);
	if (fGpiosResolved)   flags |= (1u << 1);
	if (fGpiosConfigured) flags |= (1u << 2);
	if (fReadOnly)        flags |= (1u << 3);
	if (fSuspended)       flags |= (1u << 4);
	if (fActiveClient)    flags |= (1u << 5);
	if (fStrobeActiveLow) flags |= (1u << 6);
	if (fIrqActiveLow)    flags |= (1u << 7);
	out->flags = flags;

	out->mmioPhys = fMmioPhys;
	out->mmioLen  = fMmioLen;
	const int lvl = readIrqAsserted();
	out->irqLevelLive = (lvl < 0) ? 0xFFFFFFFFu : static_cast<uint32_t>(lvl);

	auto fillGpio = [](mbegxfp::MbeGxfpGpioInfo &dst, const GpioPadMap &src) {
		dst.padId        = src.padId;
		dst.padCfgBefore = src.cfg0Before;
		dst.padCfgLive   = src.readCfg0();
		dst.padCfg1Live  = src.readCfg1();
		dst.padPhys      = src.padPhys;
	};
	fillGpio(out->gpioIrq, fGpioIrq);
	fillGpio(out->gpioWriteDone, fGpioWriteDone);
	fillGpio(out->gpioReadDone, fGpioReadDone);

	out->txCount      = fTxCount;
	out->rxCount      = fRxCount;
	out->flushCount   = fFlushCount;
	out->suspendCount = fSuspendCount;
	out->resumeCount  = fResumeCount;
	memcpy(out->bootTxHead, fBootTxHead, sizeof(out->bootTxHead));
	memcpy(out->bootRxHead, fBootRxHead, sizeof(out->bootRxHead));
	IOLockUnlock(fStateLock);
	return kIOReturnSuccess;
}

IOReturn MbeGxfp5130::ucWriteTx(const uint8_t *data, uint32_t len) {
	if (!data || len == 0 || len > mbegxfp::kGxfpTxMax) return kIOReturnBadArgument;
	if (fReadOnly) return kIOReturnNotWritable;
	if (!enterOp()) return fSuspended ? kIOReturnOffline : kIOReturnNotReady;

	IOLockLock(fTxLock);
	configureGpiosLocked();

	memset(fTxBuf, 0, mbegxfp::kGxfpTxMax);
	memcpy(fTxBuf, data, len);
	const uint32_t alignedLen = (len + 7u) & ~7u;

	writeTxWindowFrom(fTxBuf, alignedLen);
	pulseWriteDone();

	IOLockLock(fStateLock);
	fTxCount++;
	IOLockUnlock(fStateLock);

	IOLockUnlock(fTxLock);
	leaveOp();
	return kIOReturnSuccess;
}

IOReturn MbeGxfp5130::ucPollRx(uint32_t timeoutMs, uint32_t *outReady) {
	if (!outReady) return kIOReturnBadArgument;
	*outReady = 0;
	if (!enterOp()) return fSuspended ? kIOReturnOffline : kIOReturnNotReady;

	if (timeoutMs > mbegxfp::kGxfpMaxTimeoutMs) {
		timeoutMs = mbegxfp::kGxfpMaxTimeoutMs;
	}

	IOLockLock(fRxLock);
	configureGpiosLocked();
	IOLockUnlock(fRxLock);

	const uint64_t startMs = monotonicMs();
	const uint64_t deadlineMs = startMs + timeoutMs;

	for (;;) {
		if (fStopping) {
			leaveOp();
			return kIOReturnAborted;
		}
		if (fSuspended) {
			leaveOp();
			return kIOReturnOffline;
		}
		if (readIrqAsserted() == 1) {
			*outReady = 1u;
			leaveOp();
			return kIOReturnSuccess;
		}
		const uint64_t now = monotonicMs();
		if (timeoutMs == 0 || now >= deadlineMs) {
			leaveOp();
			return kIOReturnSuccess;
		}
		const uint64_t elapsed = now - startMs;
		if (elapsed < 2ull) {
			IODelay(200);
		} else if (elapsed < 50ull) {
			IOSleep(1);
		} else {
			IOSleep(5);
		}
	}
}

IOReturn MbeGxfp5130::ucReadRx(uint32_t timeoutMs, mbegxfp::MbeGxfpRxRecord *outRec) {
	if (!outRec) return kIOReturnBadArgument;
	if (fReadOnly) return kIOReturnNotWritable;
	if (!enterOp()) return fSuspended ? kIOReturnOffline : kIOReturnNotReady;

	if (timeoutMs > mbegxfp::kGxfpMaxTimeoutMs) {
		timeoutMs = mbegxfp::kGxfpMaxTimeoutMs;
	}

	IOLockLock(fRxLock);
	configureGpiosLocked();

	const uint64_t startMs = monotonicMs();
	const uint64_t deadlineMs = startMs + timeoutMs;

	for (;;) {
		if (fStopping) {
			IOLockUnlock(fRxLock);
			leaveOp();
			return kIOReturnAborted;
		}
		if (fSuspended) {
			IOLockUnlock(fRxLock);
			leaveOp();
			return kIOReturnOffline;
		}

		if (readIrqAsserted() == 1) {
			outRec->len          = mbegxfp::kGxfpRxMax;
			outRec->reserved     = 0;
			outRec->timestamp_ns = monotonicNs();

			readRxWindowTo(fRxBuf);
			pulseReadDone();
			memcpy(outRec->data, fRxBuf, mbegxfp::kGxfpRxMax);

			IOLockLock(fStateLock);
			fRxCount++;
			IOLockUnlock(fStateLock);

			IOLockUnlock(fRxLock);
			leaveOp();
			return kIOReturnSuccess;
		}

		const uint64_t now = monotonicMs();
		if (timeoutMs == 0 || now >= deadlineMs) {
			IOLockUnlock(fRxLock);
			leaveOp();
			return kIOReturnTimeout;
		}

		IOLockUnlock(fRxLock);
		const uint64_t elapsed = now - startMs;
		if (elapsed < 2ull) {
			IODelay(200);
		} else if (elapsed < 50ull) {
			IOSleep(1);
		} else {
			IOSleep(5);
		}
		IOLockLock(fRxLock);
	}
}

IOReturn MbeGxfp5130::ucFlushRx(bool drainHw, uint32_t *outDrained) {
	if (outDrained) *outDrained = 0;
	if (!enterOp()) return fSuspended ? kIOReturnOffline : kIOReturnNotReady;

	uint32_t drained = 0;
	if (drainHw && !fReadOnly) {
		IOLockLock(fRxLock);
		configureGpiosLocked();
		for (uint32_t i = 0; i < 64u; ++i) {
			if (fStopping || fSuspended) break;
			if (readIrqAsserted() != 1) break;
			readRxWindowTo(fRxBuf);
			pulseReadDone();
			drained++;
			IODelay(300);
		}
		IOLockUnlock(fRxLock);
	}

	IOLockLock(fStateLock);
	fFlushCount += drained;
	IOLockUnlock(fStateLock);

	if (outDrained) *outDrained = drained;
	leaveOp();
	return kIOReturnSuccess;
}

IOReturn MbeGxfp5130::ucSetConfig(uint32_t cfgFlags) {
	if (fReadOnly) return kIOReturnNotWritable;
	if (!enterOp()) return fSuspended ? kIOReturnOffline : kIOReturnNotReady;
	IOLockLock(fTxLock);
	IOLockLock(fRxLock);
	fStrobeActiveLow = (cfgFlags & 1u) != 0;
	fIrqActiveLow    = (cfgFlags & 2u) != 0;
	fGpiosConfigured = false;
	configureGpiosLocked();
	IOLockUnlock(fRxLock);
	IOLockUnlock(fTxLock);
	leaveOp();
	return kIOReturnSuccess;
}

IOReturn MbeGxfp5130::ucPeekMailbox(uint32_t offset, uint8_t *outBuf, uint32_t len) {
	if (!outBuf || len == 0 || len > 256u || offset >= mbegxfp::kGxfpWindowSize ||
	    offset + len > mbegxfp::kGxfpWindowSize) {
		return kIOReturnBadArgument;
	}
	if (!enterOp()) return fSuspended ? kIOReturnOffline : kIOReturnNotReady;
	for (uint32_t i = 0; i < len; ++i) {
		outBuf[i] = fWindow[offset + i];
	}
	OSSynchronizeIO();
	leaveOp();
	return kIOReturnSuccess;
}

size_t MbeGxfp5130::formatDiag(char *buf, size_t cap) {
	if (!buf || cap == 0) return 0;
	mbegxfp::MbeGxfpStatusOut st {};
	(void)ucGetStatus(&st);

	const int n = snprintf(
	    buf, cap,
	    "MbeGxfp5130 v%s flags=0x%x mmio=0x%llx+0x%x irqLive=%u\n"
	    "GPIN(irq)   pad=0x%08x phys=0x%llx boot=0x%08x live=0x%08x cfg1=0x%08x\n"
	    "SPIN(wdone) pad=0x%08x phys=0x%llx boot=0x%08x live=0x%08x cfg1=0x%08x\n"
	    "CPIN(rdone) pad=0x%08x phys=0x%llx boot=0x%08x live=0x%08x cfg1=0x%08x\n"
	    "counts: tx=%llu rx=%llu flush=%llu susp=%u res=%u\n"
	    "bootTx0..7: %02x %02x %02x %02x %02x %02x %02x %02x | bootRx0..7: %02x %02x %02x %02x %02x %02x %02x %02x\n",
	    kDriverVersion, st.flags, (unsigned long long)st.mmioPhys, st.mmioLen, st.irqLevelLive,
	    st.gpioIrq.padId, (unsigned long long)st.gpioIrq.padPhys, st.gpioIrq.padCfgBefore, st.gpioIrq.padCfgLive, st.gpioIrq.padCfg1Live,
	    st.gpioWriteDone.padId, (unsigned long long)st.gpioWriteDone.padPhys, st.gpioWriteDone.padCfgBefore, st.gpioWriteDone.padCfgLive, st.gpioWriteDone.padCfg1Live,
	    st.gpioReadDone.padId, (unsigned long long)st.gpioReadDone.padPhys, st.gpioReadDone.padCfgBefore, st.gpioReadDone.padCfgLive, st.gpioReadDone.padCfg1Live,
	    (unsigned long long)st.txCount, (unsigned long long)st.rxCount, (unsigned long long)st.flushCount, st.suspendCount, st.resumeCount,
	    st.bootTxHead[0], st.bootTxHead[1], st.bootTxHead[2], st.bootTxHead[3],
	    st.bootTxHead[4], st.bootTxHead[5], st.bootTxHead[6], st.bootTxHead[7],
	    st.bootRxHead[0], st.bootRxHead[1], st.bootRxHead[2], st.bootRxHead[3],
	    st.bootRxHead[4], st.bootRxHead[5], st.bootRxHead[6], st.bootRxHead[7]);
	if (n <= 0) {
		buf[0] = '\0';
		return 0;
	}
	return (static_cast<size_t>(n) >= cap) ? (cap - 1u) : static_cast<size_t>(n);
}

IOReturn MbeGxfp5130::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                    OSDictionary *properties, IOUserClient **handler) {
	if (!handler) return kIOReturnBadArgument;
	MbeGxfpUserClient *uc = new MbeGxfpUserClient;
	if (!uc) return kIOReturnNoMemory;
	if (!uc->initWithTask(owningTask, securityID, type, properties)) {
		uc->release();
		return kIOReturnNotPrivileged;
	}
	if (!uc->attach(this)) {
		uc->release();
		return kIOReturnError;
	}
	if (!uc->start(this)) {
		uc->detach(this);
		uc->release();
		return kIOReturnExclusiveAccess;
	}
	*handler = uc;
	return kIOReturnSuccess;
}

// ---- MbeGxfpUserClient ----

bool MbeGxfpUserClient::initWithTask(task_t owningTask, void *securityToken, UInt32 type,
                                     OSDictionary *properties) {
	if (!IOUserClient::initWithTask(owningTask, securityToken, type, properties)) {
		return false;
	}
	// type 0 = exclusive R/W transport (requires administrator); type 1 = read-only status query (requires administrator)
	if (clientHasPrivilege(securityToken, kIOClientPrivilegeAdministrator) != kIOReturnSuccess) {
		FPLOG("MbeGxfpUserClient rejected non-admin client");
		return false;
	}
	fTask = owningTask;
	fOwnedExclusive = (type == 0);
	return true;
}

bool MbeGxfpUserClient::start(IOService *provider) {
	if (!IOUserClient::start(provider)) return false;
	fOwner = OSDynamicCast(MbeGxfp5130, provider);
	if (!fOwner) return false;
	if (fOwnedExclusive) {
		if (fOwner->ucAttachClient(this) != kIOReturnSuccess) {
			fOwner = nullptr;
			return false;
		}
	}
	return true;
}

IOReturn MbeGxfpUserClient::clientClose() {
	if (fOwner) {
		if (fOwnedExclusive) {
			fOwner->ucDetachClient(this);
		}
		fOwner = nullptr;
	}
	terminate();
	return kIOReturnSuccess;
}

IOReturn MbeGxfpUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                           IOExternalMethodDispatch *, OSObject *, void *) {
	if (!fOwner || !args) return kIOReturnNotAttached;

	switch (selector) {
	case mbegxfp::kMbeGxfpSelGetStatus:
		if (!args->structureOutput || args->structureOutputSize < sizeof(mbegxfp::MbeGxfpStatusOut)) {
			return kIOReturnBadArgument;
		}
		args->structureOutputSize = sizeof(mbegxfp::MbeGxfpStatusOut);
		return fOwner->ucGetStatus(static_cast<mbegxfp::MbeGxfpStatusOut *>(args->structureOutput));

	case mbegxfp::kMbeGxfpSelWriteTx:
		if (!fOwnedExclusive) return kIOReturnNotPrivileged;
		if (!args->structureInput || args->structureInputSize == 0 ||
		    args->structureInputSize > mbegxfp::kGxfpTxMax) {
			return kIOReturnBadArgument;
		}
		return fOwner->ucWriteTx(static_cast<const uint8_t *>(args->structureInput),
		                         static_cast<uint32_t>(args->structureInputSize));

	case mbegxfp::kMbeGxfpSelReadRx: {
		if (!fOwnedExclusive) return kIOReturnNotPrivileged;
		if (!args->structureOutput || args->structureOutputSize < sizeof(mbegxfp::MbeGxfpRxRecord)) {
			return kIOReturnBadArgument;
		}
		const uint32_t timeoutMs = (args->scalarInputCount >= 1)
		    ? static_cast<uint32_t>(args->scalarInput[0]) : 0u;
		const IOReturn r = fOwner->ucReadRx(
		    timeoutMs, static_cast<mbegxfp::MbeGxfpRxRecord *>(args->structureOutput));
		args->structureOutputSize = (r == kIOReturnSuccess) ? sizeof(mbegxfp::MbeGxfpRxRecord) : 0;
		return r;
	}

	case mbegxfp::kMbeGxfpSelPollRx: {
		if (!fOwnedExclusive) return kIOReturnNotPrivileged;
		if (args->scalarOutputCount < 1) return kIOReturnBadArgument;
		const uint32_t timeoutMs = (args->scalarInputCount >= 1)
		    ? static_cast<uint32_t>(args->scalarInput[0]) : 0u;
		uint32_t ready = 0;
		const IOReturn r = fOwner->ucPollRx(timeoutMs, &ready);
		args->scalarOutput[0] = ready;
		return r;
	}

	case mbegxfp::kMbeGxfpSelFlushRx: {
		if (!fOwnedExclusive) return kIOReturnNotPrivileged;
		const bool drainHw = (args->scalarInputCount >= 1) ? (args->scalarInput[0] != 0) : true;
		uint32_t drained = 0;
		const IOReturn r = fOwner->ucFlushRx(drainHw, &drained);
		if (args->scalarOutputCount >= 1) {
			args->scalarOutput[0] = drained;
		}
		return r;
	}

	case mbegxfp::kMbeGxfpSelSetConfig: {
		if (!fOwnedExclusive) return kIOReturnNotPrivileged;
		if (args->scalarInputCount < 1) return kIOReturnBadArgument;
		return fOwner->ucSetConfig(static_cast<uint32_t>(args->scalarInput[0]));
	}

	case mbegxfp::kMbeGxfpSelPeekMailbox: {
		if (args->scalarInputCount < 1 || !args->structureOutput ||
		    args->structureOutputSize == 0 || args->structureOutputSize > 256u) {
			return kIOReturnBadArgument;
		}
		const uint32_t off = static_cast<uint32_t>(args->scalarInput[0]);
		const uint32_t len = static_cast<uint32_t>(args->structureOutputSize);
		return fOwner->ucPeekMailbox(off, static_cast<uint8_t *>(args->structureOutput), len);
	}

	default:
		return kIOReturnBadArgument;
	}
}

extern "C" {
kern_return_t MbeGxfp5130_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t MbeGxfp5130_stop(kmod_info_t *, void *)  { return KERN_SUCCESS; }
}
