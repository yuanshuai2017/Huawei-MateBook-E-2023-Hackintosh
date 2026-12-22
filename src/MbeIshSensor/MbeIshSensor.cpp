// SPDX-License-Identifier: MIT
// MbeIshSensor.cpp — Intel Alder Lake-P Integrated Sensor Hub (ISH, 8086:51FC)
// Pure IOKit Kext (zero Lilu hooks) for Huawei MateBook E 2023 (DRR-WXX).
//
// Phase 2 (v0.2.0):
//  - Full IPC + ISHTP + HBM + SystemState + FW clock sync + HOSTIF-HID transport
//  - Dynamic HID Sensor (Usage Page 0x20) Report Descriptor parser
//  - Read-Modify-Write Feature Report activation for Accelerometer3D (0x73),
//    AmbientLight ALS (0x41, all instances), and SimpleOrientation (0x8F)
//  - Live async input streaming (PUBLISH_INPUT_REPORT + PUBLISH_INPUT_REPORT_LIST)
//    plus on-demand GET_INPUT_REPORT initial sample & poll
//  - VirtualSMC 1.3.9 native ALS bridge (AL!/ALI0/ALV0 + ACPI0008 nub for
//    AppleSMCLMU / corebrightnessd native auto-brightness, toggleable via -mbeish-no-vsmc)
//  - Clean S0ix/sleep sensor suspend (NoEvents + D3 + SYSTEM_STATE SUSPEND + RMP2=0)
//  - Live readings & full diagnostics via sysctl debug.mbeish.*

#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>

#include "MbeIshProto.h"
#include "MbeVsmcApi.h"

#define ISHLOG(fmt, ...) IOLog("MbeIshSensor: " fmt "\n", ##__VA_ARGS__)

// VirtualSMC custom value handlers for AL! (force bits) and ALV0 (live ISH lux)
class MbeForceBits final : public VirtualSMCValue {
public:
	SMC_RESULT readAccess() override { return 0; }
	SMC_RESULT writeAccess() override { return 0; }
};

class MbeAlv0Value final : public VirtualSMCValue {
	volatile uint32_t *fMilliLuxPtr = nullptr;
	VirtualSMCValue   *fForceBits = nullptr;
public:
	void bind(volatile uint32_t *mluxPtr, VirtualSMCValue *forceBits) {
		fMilliLuxPtr = mluxPtr;
		fForceBits = forceBits;
	}
	SMC_RESULT readAccess() override {
		const uint32_t mlux = fMilliLuxPtr ? *fMilliLuxPtr : 0xFFFFFFFFu;
		if (mlux == 0xFFFFFFFFu) {
			data[0] = 0; // valid = false
			return 0;
		}
		const uint8_t fb = fForceBits ? fForceBits->data[0] : 0;
		data[0] = 1; // valid = true
		if (!(fb & 0x08u)) {
			data[1] = 1; // highGain = true
		}
		if (!(fb & 0x02u)) {
			uint32_t lux = (mlux + 500u) / 1000u;
			if (lux > 65535u) lux = 65535u;
			data[2] = (uint8_t)(lux >> 8);
			data[3] = (uint8_t)(lux & 0xFFu);
		}
		if (!(fb & 0x04u)) {
			// 18.14 fixed-point lux: (mlux * 16384) / 1000
			uint64_t fp = ((uint64_t)mlux * 16384ull) / 1000ull;
			if (fp > 0xFFFFFFFFull) fp = 0xFFFFFFFFull;
			const uint32_t v = (uint32_t)fp;
			data[6] = (uint8_t)(v >> 24);
			data[7] = (uint8_t)(v >> 16);
			data[8] = (uint8_t)(v >> 8);
			data[9] = (uint8_t)(v & 0xFFu);
		}
		return 0;
	}
};

namespace {

constexpr const char *kDriverVersion = "0.2.2-lowpower";

constexpr size_t   kTxQueueDepth        = 64u;
constexpr size_t   kHidTxQueueDepth     = 16u;
constexpr size_t   kHidTxMaxMsgSize     = 512u;  // fits 6B hdr + 1B RID + up to 505B feature report
constexpr size_t   kHidRxBufSize        = 16384u;
constexpr size_t   kMaxFwClients        = 32u;
constexpr size_t   kMaxHidDevices       = 16u;
constexpr size_t   kMaxHidDescBytes     = 256u;
constexpr size_t   kMaxReportDescBytes  = 8192u;
constexpr size_t   kMaxActiveSensors    = 8u;
constexpr size_t   kMaxFeatCopyBytes    = 448u;
constexpr size_t   kTraceRingSize       = 64u;
constexpr size_t   kTraceLineLen        = 96u;
constexpr size_t   kSysctlScratchSize   = 24576u;
constexpr uint8_t  kHidHostClientId     = 1u;

constexpr uint32_t kTimerPollMs         = 20u;
constexpr uint32_t kPostResetMs         = 300u;
constexpr uint32_t kAccelIntervalMs     = 250u;  // 4 Hz active (0 Hz when stationary via ChangeSensAbs)
constexpr uint32_t kAlsIntervalMs       = 500u;  // 2 Hz active (0 Hz when light steady via ChangeSensAbs)
constexpr uint64_t kAccelChangeSensMg   = 40ull;   // 40 mg (~2.3 deg) deadband filters desk noise
constexpr uint64_t kAlsChangeSensMlux   = 1500ull; // 1.5 lux deadband filters +-1 lux quantization jitter

IOPMPowerState kPowerStates[2] = {
	{ kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ kIOPMPowerStateVersion1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
};

enum IshState : uint32_t {
	kStateIdle = 0,
	kStateReadOnly,
	kStateWaitFwReset,
	kStateSendResetAck,
	kStateWaitHostResetAck,
	kStateWaitFwReady,
	kStatePostResetSettle,
	kStateWaitHbmStart,
	kStateWaitHbmEnum,
	kStateWaitClientProps,
	kStateWaitHidConnect,
	kStateWaitHidEnum,
	kStateWaitHidDesc,
	kStateWaitReportDesc,
	kStateWaitSensorGetFeat,
	kStateWaitSensorSetFeat,
	kStateReady,
	kStateFailed,
};

static const char *stateName(IshState s) {
	switch (s) {
	case kStateIdle:              return "IDLE";
	case kStateReadOnly:          return "READ_ONLY";
	case kStateWaitFwReset:       return "WAIT_FW_RESET";
	case kStateSendResetAck:      return "SEND_RESET_ACK";
	case kStateWaitHostResetAck:  return "WAIT_HOST_RESET_ACK";
	case kStateWaitFwReady:       return "WAIT_FW_READY";
	case kStatePostResetSettle:   return "POST_RESET_SETTLE";
	case kStateWaitHbmStart:      return "WAIT_HBM_START";
	case kStateWaitHbmEnum:       return "WAIT_HBM_ENUM";
	case kStateWaitClientProps:   return "WAIT_CLIENT_PROPS";
	case kStateWaitHidConnect:    return "WAIT_HID_CONNECT";
	case kStateWaitHidEnum:       return "WAIT_HID_ENUM";
	case kStateWaitHidDesc:       return "WAIT_HID_DESC";
	case kStateWaitReportDesc:    return "WAIT_REPORT_DESC";
	case kStateWaitSensorGetFeat: return "SENSOR_GET_FEAT";
	case kStateWaitSensorSetFeat: return "SENSOR_SET_FEAT";
	case kStateReady:             return "READY";
	case kStateFailed:            return "FAILED";
	default:                      return "UNKNOWN";
	}
}

struct IpcTxSlot {
	uint32_t drbl;
	uint16_t payloadLen;
	uint8_t  payload[mbeish::kIpcMsgMaxSize];
};

struct HidTxSlot {
	uint16_t len;
	uint8_t  data[kHidTxMaxMsgSize];
};

struct FwClientRecord {
	uint8_t                  clientId;
	mbeish::IshtpClientProps props;
};

struct HidDeviceRecord {
	mbeish::IshHidDeviceInfo info;
	uint16_t                 hidDescLen;
	uint8_t                  hidDesc[kMaxHidDescBytes];
	uint16_t                 reportDescLen;
	uint8_t                 *reportDesc;
	uint32_t                 inputReportCount;
};

struct ActiveSensorEntry {
	uint32_t parsedIdx;
	uint32_t wantIntervalMs;
	uint64_t wantChangeSensMilli;
	bool     haveFeatCopy;
	bool     activated;
	uint16_t featLen;
	uint8_t  featBuf[kMaxFeatCopyBytes]; // [report_id, payload...]
	char     friendlyName[48];
	uint32_t minIntervalMs;
	uint32_t sampleCount;
	uint8_t  lastState;
	uint8_t  lastEvent;
	// Per-sensor latest decoded values (for ALS multi-channel & diagnostics)
	uint64_t lastMilliLux;
	int64_t  lastCctMilliK;
	int32_t  lastXmg;
	int32_t  lastYmg;
	int32_t  lastZmg;
	uint8_t  lastOrient;
	bool     valid;
};

static uint64_t nowUptimeMs() {
	uint64_t abstime = 0, ns = 0;
	clock_get_uptime(&abstime);
	absolutetime_to_nanoseconds(abstime, &ns);
	return ns / 1000000ull;
}

static uint64_t nowUptimeUs() {
	uint64_t abstime = 0, ns = 0;
	clock_get_uptime(&abstime);
	absolutetime_to_nanoseconds(abstime, &ns);
	return ns / 1000ull;
}

static int gAlsScale  = 1;   // ISH firmware already reports calibrated Lux (multiplier 1..100)
static int gAlsMinLux = 2;   // Floor lux reported to VirtualSMC ALV0 (0..100)
static int gAlsSource = 0;   // 0=auto, 1=first ALS (RID4), 2=second ALS (RID5)

} // namespace

class MbeIshSensor : public IOService {
	OSDeclareDefaultStructors(MbeIshSensor)

private:
	IOPCIDevice            *fPCI = nullptr;
	IOACPIPlatformDevice   *fAcpiCtrl = nullptr;
	IOMemoryMap            *fMMIO = nullptr;
	volatile uint8_t       *fRegs = nullptr;
	uint64_t                fBar0Phys = 0;
	uint64_t                fBar0Len = 0;

	IOWorkLoop             *fWL = nullptr;
	IOInterruptEventSource *fIrq = nullptr;
	IOTimerEventSource     *fTimer = nullptr;
	IOLock                 *fLock = nullptr;

	// Boot-args & lifecycle flags
	bool                    fDebugLog = false;
	bool                    fReadOnly = false;
	bool                    fNoVsmc = false;
	bool                    fAllSensors = false;
	volatile bool           fStopping = false;
	volatile bool           fSleeping = false;
	uint32_t                fPowerState = 1;
	uint32_t                fSuspendCount = 0;
	uint32_t                fResumeCount = 0;

	// PCI & initial BAR0 snapshot
	uint32_t                fPciId = 0;
	uint32_t                fPciSubsys = 0;
	uint32_t                fPciClassRev = 0;
	uint16_t                fPciCmdBefore = 0;
	uint16_t                fPciCmdAfter = 0;
	uint8_t                 fPmCapOff = 0;
	uint16_t                fPmcsrBefore = 0;
	uint16_t                fPmcsrAfter = 0;
	bool                    fPs0Called = false;

	uint32_t                fInitPisr = 0;
	uint32_t                fInitPimr = 0;
	uint32_t                fInitFwSts = 0;
	uint32_t                fInitHostComm = 0;
	uint32_t                fInitRst = 0;
	uint32_t                fInitH2iDrbl = 0;
	uint32_t                fInitI2hDrbl = 0;
	uint32_t                fInitRmp2 = 0;

	// IRQ & IPC diagnostics
	int                     fIrqIndex = -1;
	bool                    fIrqIsMsi = false;
	volatile uint32_t       fFilterHitCount = 0;
	uint32_t                fIrqCount = 0;
	uint32_t                fPollRxCount = 0;
	uint32_t                fIpcRxCount = 0;
	uint32_t                fIpcTxCount = 0;
	uint32_t                fIpcTxDropCount = 0;
	uint32_t                fMngRxCmplCount = 0;
	uint32_t                fResetNotifyCount = 0;
	uint32_t                fResetAckCount = 0;
	uint32_t                fClockSyncCount = 0;
	uint32_t                fSysStateSubCount = 0;
	uint64_t                fLastClockSyncMs = 0;

	// State machine
	IshState                fState = kStateIdle;
	uint64_t                fStateEnteredMs = 0;
	uint64_t                fStateDeadlineMs = 0;
	uint32_t                fResetId = 0;
	uint8_t                 fHostResetAttempts = 0;
	uint8_t                 fHidEnumAttempts = 0;
	uint64_t                fLastHidEnumSendMs = 0;
	bool                    fHostResetUsed = false;
	bool                    fSuspendAcked = false;
	char                    fLastError[96] = "none";

	// HBM state & clients
	bool                    fHbmStarted = false;
	bool                    fHbmReady = false;
	uint8_t                 fHbmVersionSupported = 0;
	uint8_t                 fFwMaxMajor = 0;
	uint8_t                 fFwMaxMinor = 0;
	uint8_t                 fValidAddrMap[32] = {};
	int                     fNextClientBit = 0;
	FwClientRecord          fClients[kMaxFwClients] = {};
	uint32_t                fClientCount = 0;

	// HID client state
	bool                    fHidClientFound = false;
	uint8_t                 fHidFwId = 0;
	uint32_t                fHidMaxMsgLen = 0;
	bool                    fHidConnected = false;
	uint32_t                fHidOutFcCreds = 0;
	uint32_t                fHidFwFcCreds = 0;
	uint32_t                fHidRxMsgCount = 0;
	uint32_t                fHidBadPktCount = 0;
	uint32_t                fHidPubReportCount = 0;
	uint32_t                fHidDevCount = 0;
	uint32_t                fCurHidDev = 0;
	HidDeviceRecord        *fHidDevs = nullptr;

	// Parsed & Active Sensors
	mbeish::ParsedHidSensor *fParsedSensors = nullptr; // [mbeish::kMaxParsedSensors]
	uint32_t                 fParsedSensorCount = 0;
	ActiveSensorEntry       *fActiveSensors = nullptr; // [kMaxActiveSensors]
	uint32_t                 fActiveSensorCount = 0;
	uint32_t                 fCurActIdx = 0;

	// Live aggregated sensor values
	bool                     fAccelValid = false;
	int32_t                  fAccXmg = 0;
	int32_t                  fAccYmg = 0;
	int32_t                  fAccZmg = 0;
	uint32_t                 fAccelSeq = 0;

	bool                     fOrientValid = false;
	uint8_t                  fSimpleOrient = 0;
	uint32_t                 fOrientSeq = 0;

	bool                     fAlsValid = false;
	uint64_t                 fAlsMilliLux = 0;
	int64_t                  fAlsCctMilliK = 0;
	uint32_t                 fAlsSeq = 0;
	uint64_t                 fAlsChanMlux[2] = { 0, 0 };
	bool                     fAlsChanValid[2] = { false, false };
	uint64_t                 fLastSmcNotifyMs = 0;
	uint32_t                 fLastSmcNotifiedMlux = 0xFFFFFFFFu;
	uint32_t                 fSmcNotifyCount = 0;
	bool                     fPendingSmcInterrupt = false;

	// VirtualSMC 1.3.9 native ALS bridge + ACPI0008 nub
	volatile uint32_t        fSmcMilliLux = 0xFFFFFFFFu;
	VirtualSMCAPI::Plugin    fVsmcPlugin { "MbeIshSensor", 0x0202, VirtualSMCAPI::Version, {}, {} };
	MbeForceBits             fVsmcForceBits {};
	MbeAlv0Value             fVsmcAlv0 {};
	IONotifier              *fVsmcNotifier = nullptr;
	IOService               *fAlsNub = nullptr;
	bool                     fVsmcKeysAdded = false;
	bool                     fVsmcSubmitted = false;

	// Heap-allocated queues & scratch buffers
	IpcTxSlot               *fTxQueue = nullptr;
	uint32_t                 fTxHead = 0;
	uint32_t                 fTxTail = 0;
	uint32_t                 fTxCount = 0;

	HidTxSlot               *fHidTxQueue = nullptr;
	uint32_t                 fHidTxHead = 0;
	uint32_t                 fHidTxTail = 0;
	uint32_t                 fHidTxCount = 0;

	uint8_t                 *fHidRxBuf = nullptr;
	size_t                   fHidRxLen = 0;

	uint8_t                 *fSetFeatScratch = nullptr; // kHidTxMaxMsgSize

	char                    *fTraceBuf = nullptr;
	uint32_t                 fTraceHead = 0;
	uint32_t                 fTraceTotal = 0;

	uint32_t rd(uint32_t off) const { return *(volatile uint32_t *)(fRegs + off); }
	void wr(uint32_t off, uint32_t v) { *(volatile uint32_t *)(fRegs + off) = v; }

	void traceLocked(const char *fmt, ...) __attribute__((format(printf, 2, 3))) {
		if (!fTraceBuf) return;
		char line[kTraceLineLen];
		const uint64_t ms = nowUptimeMs();
		int prefix = snprintf(line, sizeof(line), "[%llu.%03llu] ",
		                      (unsigned long long)(ms / 1000ull),
		                      (unsigned long long)(ms % 1000ull));
		if (prefix < 0) prefix = 0;
		if ((size_t)prefix < sizeof(line) - 1) {
			va_list ap;
			va_start(ap, fmt);
			vsnprintf(line + prefix, sizeof(line) - (size_t)prefix, fmt, ap);
			va_end(ap);
		}
		line[sizeof(line) - 1] = '\0';
		const uint32_t idx = fTraceHead % kTraceRingSize;
		memcpy(fTraceBuf + (size_t)idx * kTraceLineLen, line, kTraceLineLen);
		fTraceHead = (fTraceHead + 1u) % kTraceRingSize;
		fTraceTotal++;
		if (fDebugLog) ISHLOG("%s", line);
	}

	void setStateLocked(IshState next, uint32_t timeoutMs = 0) {
		const uint64_t now = nowUptimeMs();
		fState = next;
		fStateEnteredMs = now;
		fStateDeadlineMs = timeoutMs ? (now + timeoutMs) : 0;
		traceLocked("state -> %s (timeout=%ums)", stateName(next), timeoutMs);
	}

	void setErrorLocked(const char *msg) {
		snprintf(fLastError, sizeof(fLastError), "%s", msg ? msg : "unknown");
		traceLocked("ERROR: %s", fLastError);
		ISHLOG("error: %s", fLastError);
	}

	void freeHidDescriptorsLocked() {
		if (fHidDevs) {
			for (size_t i = 0; i < kMaxHidDevices; ++i) {
				if (fHidDevs[i].reportDesc) {
					IOFree(fHidDevs[i].reportDesc, fHidDevs[i].reportDescLen);
					fHidDevs[i].reportDesc = nullptr;
				}
			}
			memset(fHidDevs, 0, sizeof(HidDeviceRecord) * kMaxHidDevices);
		}
		fHidDevCount = 0;
		fCurHidDev = 0;
		fParsedSensorCount = 0;
		fActiveSensorCount = 0;
		fCurActIdx = 0;
		if (fActiveSensors) memset(fActiveSensors, 0, sizeof(ActiveSensorEntry) * kMaxActiveSensors);
	}

	void resetProtocolStateLocked() {
		fTxHead = fTxTail = fTxCount = 0;
		fHidTxHead = fHidTxTail = fHidTxCount = 0;
		fHidRxLen = 0;
		fHbmStarted = false;
		fHbmReady = false;
		fHbmVersionSupported = 0;
		fFwMaxMajor = fFwMaxMinor = 0;
		memset(fValidAddrMap, 0, sizeof(fValidAddrMap));
		fNextClientBit = 0;
		fClientCount = 0;
		fHidClientFound = false;
		fHidFwId = 0;
		fHidMaxMsgLen = 0;
		fHidConnected = false;
		fHidOutFcCreds = 0;
		fHidFwFcCreds = 0;
		fHidEnumAttempts = 0;
		fLastHidEnumSendMs = 0;
		freeHidDescriptorsLocked();
	}

	void pciWakeD0Locked() {
		if (fAcpiCtrl) {
			if (fAcpiCtrl->evaluateObject("_PS0") == kIOReturnSuccess) fPs0Called = true;
		}
		if (!fPCI) return;
		fPciId        = fPCI->configRead32(kIOPCIConfigVendorID);
		fPciClassRev  = fPCI->configRead32(kIOPCIConfigRevisionID);
		fPciSubsys    = fPCI->configRead32(kIOPCIConfigSubSystemVendorID);
		fPciCmdBefore = fPCI->configRead16(kIOPCIConfigCommand);

		if (!fPmCapOff) {
			UInt8 off = 0;
			if (fPCI->findPCICapability(kIOPCIPowerManagementCapability, &off) && off && off < 0xFCu) {
				fPmCapOff = off;
			}
		}
		if (fPmCapOff) {
			fPmcsrBefore = fPCI->configRead16(fPmCapOff + 4u);
			if ((fPmcsrBefore & 0x3u) != 0u) {
				fPCI->configWrite16(fPmCapOff + 4u, (uint16_t)(fPmcsrBefore & ~0x3u));
				IOSleep(10);
			}
			fPmcsrAfter = fPCI->configRead16(fPmCapOff + 4u);
		}
		fPCI->setMemoryEnable(true);
		fPCI->setBusMasterEnable(true);
		fPciCmdAfter = fPCI->configRead16(kIOPCIConfigCommand);
	}

	void snapshotInitialRegsLocked() {
		if (!fRegs) return;
		fInitPimr     = rd(mbeish::kRegPimrBxt);
		fInitPisr     = rd(mbeish::kRegPisrBxt);
		fInitFwSts    = rd(mbeish::kRegFwSts);
		fInitHostComm = rd(mbeish::kRegHostComm);
		fInitRst      = rd(mbeish::kRegIshRst);
		fInitH2iDrbl  = rd(mbeish::kRegHost2IshDrbl);
		fInitI2hDrbl  = rd(mbeish::kRegIsh2HostDrbl);
		fInitRmp2     = rd(mbeish::kRegIshRmp2);
	}

	// ---- VirtualSMC Native ALS Bridge ----
	void updateSmcLuxLocked() {
		if (!fAlsValid) {
			fSmcMilliLux = 0xFFFFFFFFu;
			return;
		}
		const uint64_t scale = (gAlsScale > 0) ? (uint64_t)gAlsScale : 1ull;
		const uint64_t scaled = fAlsMilliLux * scale;
		const uint64_t floorMlux = (gAlsMinLux > 0) ? ((uint64_t)gAlsMinLux * 1000ull) : 0ull;
		const uint64_t clamped = (scaled < floorMlux) ? floorMlux : scaled;
		const uint32_t nextVal = (clamped >= 0xFFFFFFFEull) ? 0xFFFFFFFEu : (uint32_t)clamped;
		fSmcMilliLux = nextVal;

		if (fVsmcSubmitted) {
			const uint64_t nowMs = nowUptimeMs();
			const uint32_t diff = (fLastSmcNotifiedMlux == 0xFFFFFFFFu)
			                      ? 0xFFFFFFFFu
			                      : ((nextVal > fLastSmcNotifiedMlux)
			                         ? (nextVal - fLastSmcNotifiedMlux)
			                         : (fLastSmcNotifiedMlux - nextVal));
			if (fLastSmcNotifiedMlux == 0xFFFFFFFFu ||
			    (diff >= 500u && (nowMs - fLastSmcNotifyMs) >= 400ull)) {
				fLastSmcNotifyMs = nowMs;
				fLastSmcNotifiedMlux = nextVal;
				fPendingSmcInterrupt = true;
			}
		}
	}

	void flushPendingSmcInterruptUnlocked() {
		bool notify = false;
		if (fLock) {
			IOLockLock(fLock);
			notify = fPendingSmcInterrupt && fVsmcSubmitted && !fSleeping && !fStopping;
			fPendingSmcInterrupt = false;
			IOLockUnlock(fLock);
		}
		if (notify) {
			OSIncrementAtomic(&fSmcNotifyCount);
			VirtualSMCAPI::postInterrupt(VirtualSMCAPI::SmcEventALSChange, nullptr, 0);
		}
	}

	void publishAlsNub() {
		if (fAlsNub) return;
		IOService *nub = new IOService;
		if (!nub) return;
		if (!nub->init()) {
			nub->release();
			return;
		}
		nub->setName("ACPI0008");
		if (OSData *compat = OSData::withBytes("ACPI0008", 9)) {
			nub->setProperty("compatible", compat);
			compat->release();
		}
		if (nub->attach(this)) {
			fAlsNub = nub;
			nub->registerService();
			ISHLOG("published ACPI0008 child nub for AppleSMCLMU");
		} else {
			nub->release();
		}
	}

	static bool vsmcNotificationHandler(void *target, void *, IOService *vsmc, IONotifier *) {
		MbeIshSensor *me = static_cast<MbeIshSensor *>(target);
		if (!me || !vsmc) return false;
		const IOReturn rr = vsmc->callPlatformFunction(VirtualSMCAPI::SubmitPlugin, true,
		                                               me, &me->fVsmcPlugin, nullptr, nullptr);
		if (rr == kIOReturnSuccess) {
			me->fVsmcSubmitted = true;
			ISHLOG("submitted ALS keys to VirtualSMC 1.3.9");
			me->publishAlsNub();
			return true;
		}
		if (rr != kIOReturnUnsupported) {
			ISHLOG("VirtualSMC plugin submission failed: 0x%x", (unsigned)rr);
		}
		return false;
	}

	void registerVsmcAls() {
		if (fNoVsmc || fReadOnly || fVsmcKeysAdded) return;

		fVsmcAlv0.bind(&fSmcMilliLux, &fVsmcForceBits);

		const uint8_t forceZero[2] = { 0x00, 0x00 };
		const uint8_t ali0[4]      = { 0x07, 0x01, 0x06, 0x00 }; // SensorType=7, valid=1, room=6
		const uint8_t ali1[4]      = { 0x00, 0x00, 0x00, 0x00 };
		const uint8_t alrv[2]      = { 0x00, 0x01 };             // Revision 1 (BE)
		const uint8_t alvInit[10]  = { 0x00, 0x01, 0, 0, 0, 0, 0, 0, 0, 0 };
		const uint8_t lksb[2]      = { 0x00, 0x01 };
		const uint8_t lkss[2]      = { 0x00, 0x01 };
		const uint8_t msld[1]      = { 0x00 };

		constexpr SMC_KEY_TYPE kTypeUi16 = vsmcMakeId('u', 'i', '1', '6');
		constexpr SMC_KEY_TYPE kTypeUi8  = vsmcMakeId('u', 'i', '8', ' ');
		constexpr SMC_KEY_TYPE kTypeAli  = vsmcMakeId('{', 'a', 'l', 'i');
		constexpr SMC_KEY_TYPE kTypeAlv  = vsmcMakeId('{', 'a', 'l', 'v');
		constexpr SMC_KEY_TYPE kTypeLkb  = vsmcMakeId('{', 'l', 'k', 'b');
		constexpr SMC_KEY_TYPE kTypeLks  = vsmcMakeId('{', 'l', 'k', 's');

		VirtualSMCAPI::addKey(vsmcMakeId('A', 'L', '!', ' '), fVsmcPlugin.data,
		    VirtualSMCAPI::valueWithData(forceZero, 2, kTypeUi16, &fVsmcForceBits, 0xC0));
		VirtualSMCAPI::addKey(vsmcMakeId('A', 'L', 'I', '0'), fVsmcPlugin.data,
		    VirtualSMCAPI::valueWithData(ali0, 4, kTypeAli, nullptr, 0x88));
		VirtualSMCAPI::addKey(vsmcMakeId('A', 'L', 'I', '1'), fVsmcPlugin.data,
		    VirtualSMCAPI::valueWithData(ali1, 4, kTypeAli, nullptr, 0x88));
		VirtualSMCAPI::addKey(vsmcMakeId('A', 'L', 'R', 'V'), fVsmcPlugin.data,
		    VirtualSMCAPI::valueWithData(alrv, 2, kTypeUi16, nullptr, 0x88));
		VirtualSMCAPI::addKey(vsmcMakeId('A', 'L', 'V', '0'), fVsmcPlugin.data,
		    VirtualSMCAPI::valueWithData(alvInit, 10, kTypeAlv, &fVsmcAlv0, 0xC0));
		VirtualSMCAPI::addKey(vsmcMakeId('A', 'L', 'V', '1'), fVsmcPlugin.data,
		    VirtualSMCAPI::valueWithData(alvInit, 10, kTypeAlv, nullptr, 0xC0));
		VirtualSMCAPI::addKey(vsmcMakeId('L', 'K', 'S', 'B'), fVsmcPlugin.data,
		    VirtualSMCAPI::valueWithData(lksb, 2, kTypeLkb, nullptr, 0xC0));
		VirtualSMCAPI::addKey(vsmcMakeId('L', 'K', 'S', 'S'), fVsmcPlugin.data,
		    VirtualSMCAPI::valueWithData(lkss, 2, kTypeLks, nullptr, 0xC0));
		VirtualSMCAPI::addKey(vsmcMakeId('M', 'S', 'L', 'D'), fVsmcPlugin.data,
		    VirtualSMCAPI::valueWithData(msld, 1, kTypeUi8, nullptr, 0x80));

		fVsmcKeysAdded = true;
		fVsmcNotifier = VirtualSMCAPI::registerHandler(&MbeIshSensor::vsmcNotificationHandler, this);
	}

	// ---- Low-level IPC MMIO helpers ----
	void ishSetHostRdyLocked() {
		wr(mbeish::kRegHostComm, rd(mbeish::kRegHostComm) | mbeish::kHostCommReadyBit);
	}

	void ishEnableIrqMaskLocked() {
		uint32_t pimr = rd(mbeish::kRegPimrBxt);
		pimr |= mbeish::kPimrIntEnBitBxt;
		pimr &= ~mbeish::kPimrHost2IshBusyClrMask;
		wr(mbeish::kRegPimrBxt, pimr);
	}

	void ishDisableIrqMaskLocked() {
		wr(mbeish::kRegPimrBxt, rd(mbeish::kRegPimrBxt) & ~mbeish::kPimrIntEnBitBxt);
	}

	void ishWakeupLocked() {
		wr(mbeish::kRegIshRmp2, mbeish::kRmp2DmaEnabled);
		wr(mbeish::kRegHost2IshDrbl, mbeish::kDrblBusyBit);
		(void)rd(mbeish::kRegFwSts);
	}

	bool ishIsInputReadyLocked() const {
		return !mbeish::drblIsBusy(rd(mbeish::kRegHost2IshDrbl));
	}

	void drainTxQueueLocked() {
		if (!fRegs || fSleeping || fReadOnly || !fTxQueue) return;
		if (fTxCount == 0 || !ishIsInputReadyLocked()) return;

		const IpcTxSlot &slot = fTxQueue[fTxHead];
		const size_t fullDwords = slot.payloadLen / 4u;
		const size_t remBytes   = slot.payloadLen & 3u;
		uint32_t regOff = mbeish::kRegHost2IshMsg;

		for (size_t i = 0; i < fullDwords; ++i, regOff += 4u) {
			uint32_t dw = 0;
			memcpy(&dw, slot.payload + i * 4u, 4u);
			wr(regOff, dw);
		}
		if (remBytes > 0) {
			uint32_t dw = 0;
			memcpy(&dw, slot.payload + fullDwords * 4u, remBytes);
			wr(regOff, dw);
		}

		wr(mbeish::kRegHost2IshDrbl, slot.drbl);
		(void)rd(mbeish::kRegFwSts);

		fTxHead = (fTxHead + 1u) % kTxQueueDepth;
		fTxCount--;
		fIpcTxCount++;
	}

	bool enqueueIpcLocked(uint32_t drbl, const void *payload, size_t payloadLen) {
		if (!fTxQueue || payloadLen > mbeish::kIpcMsgMaxSize) {
			fIpcTxDropCount++;
			return false;
		}
		if (fTxCount >= kTxQueueDepth) {
			fIpcTxDropCount++;
			traceLocked("TX queue full! drop drbl=0x%08x", drbl);
			return false;
		}
		IpcTxSlot &slot = fTxQueue[fTxTail];
		slot.drbl = drbl;
		slot.payloadLen = (uint16_t)payloadLen;
		if (payload && payloadLen > 0) memcpy(slot.payload, payload, payloadLen);
		fTxTail = (fTxTail + 1u) % kTxQueueDepth;
		fTxCount++;
		drainTxQueueLocked();
		return true;
	}

	bool sendMngMsgLocked(uint32_t mngCmd, const void *data, size_t len) {
		return enqueueIpcLocked(mbeish::ipcBuildMngMsg(mngCmd, (uint32_t)len), data, len);
	}

	bool sendIshtpPacketLocked(uint8_t fwAddr, uint8_t hostAddr, bool complete,
	                           const void *data, size_t len) {
		if (len > mbeish::kIshtpMtu) return false;
		uint8_t buf[mbeish::kIpcMsgMaxSize];
		const uint32_t hdr = mbeish::ishtpPackHdr(fwAddr, hostAddr, (uint16_t)len, complete);
		memcpy(buf, &hdr, 4u);
		if (data && len > 0) memcpy(buf + 4u, data, len);
		const uint32_t drbl = mbeish::ipcBuildHeader((uint32_t)(len + 4u), mbeish::kIpcProtoIshtp, true);
		return enqueueIpcLocked(drbl, buf, len + 4u);
	}

	void maybeSyncFwClockLocked() {
		const uint64_t nowMs = nowUptimeMs();
		if (fLastClockSyncMs != 0 && (nowMs - fLastClockSyncMs) < 20000ull) return;
		fLastClockSyncMs = nowMs;
		const uint64_t usec = nowUptimeUs();
		if (sendMngMsgLocked(mbeish::kMngSyncFwClock, &usec, sizeof(usec))) {
			fClockSyncCount++;
		}
	}

	// ---- HBM & SystemState Requests ----
	void sendHbmStartReqLocked() {
		mbeish::HbmHostVersionReq req = {};
		req.hbm_cmd = mbeish::kHbmHostStartReq;
		req.host_version.minor_version = mbeish::kHbmMinorVersion;
		req.host_version.major_version = mbeish::kHbmMajorVersion;
		traceLocked("TX HBM HOST_START_REQ v%u.%u", req.host_version.major_version, req.host_version.minor_version);
		(void)sendIshtpPacketLocked(0, 0, true, &req, sizeof(req));
		setStateLocked(kStateWaitHbmStart, 5000);
	}

	void sendSysStateQueryLocked() {
		mbeish::IshSysStateQuery q = {};
		q.hdr.cmd = mbeish::kSysStateQuerySubscribers;
		(void)sendIshtpPacketLocked(mbeish::kSysStateClientAddr, 0, true, &q, sizeof(q));
	}

	void sendSysStateStatusLocked(bool suspend) {
		mbeish::IshSysStateStatus st = {};
		st.hdr.cmd = mbeish::kSysStateStatus;
		st.supported_states = mbeish::kSysStateSuspend | mbeish::kSysStateConnectedStandby;
		st.states_status = suspend ? (mbeish::kSysStateSuspend | mbeish::kSysStateConnectedStandby) : 0u;
		(void)sendIshtpPacketLocked(mbeish::kSysStateClientAddr, 0, true, &st, sizeof(st));
	}

	void sendHbmEnumReqLocked() {
		mbeish::HbmHostEnumReq req = {};
		req.hbm_cmd = mbeish::kHbmHostEnumReq;
		traceLocked("TX HBM HOST_ENUM_REQ");
		(void)sendIshtpPacketLocked(0, 0, true, &req, sizeof(req));
		setStateLocked(kStateWaitHbmEnum, 5000);
	}

	void requestNextClientPropsLocked() {
		const int bit = mbeish::findNextSetBit256(fValidAddrMap, fNextClientBit);
		if (bit < 0 || fClientCount >= kMaxFwClients) {
			fHbmReady = true;
			traceLocked("HBM enum complete: %u clients, hidFound=%d (fwId=%u)",
			            fClientCount, fHidClientFound ? 1 : 0, fHidFwId);
			if (fHidClientFound) {
				mbeish::HbmClientConnReq req = {};
				req.hbm_cmd = mbeish::kHbmClientConnectReq;
				req.fw_addr = fHidFwId;
				req.host_addr = kHidHostClientId;
				traceLocked("TX HBM CLIENT_CONNECT_REQ fw=%u host=%u", req.fw_addr, req.host_addr);
				(void)sendIshtpPacketLocked(0, 0, true, &req, sizeof(req));
				setStateLocked(kStateWaitHidConnect, 5000);
			} else {
				setStateLocked(kStateReady, 0);
				publishDiagPropertyLocked();
			}
			return;
		}
		fNextClientBit = bit;
		mbeish::HbmPropsReq req = {};
		req.hbm_cmd = mbeish::kHbmClientPropsReq;
		req.address = (uint8_t)bit;
		(void)sendIshtpPacketLocked(0, 0, true, &req, sizeof(req));
		setStateLocked(kStateWaitClientProps, 3000);
	}

	void sendHidFlowControlLocked() {
		if (!fHidConnected || fHidOutFcCreds > 0) return;
		mbeish::HbmFlowControl fc = {};
		fc.hbm_cmd = mbeish::kHbmFlowControl;
		fc.fw_addr = fHidFwId;
		fc.host_addr = kHidHostClientId;
		if (sendIshtpPacketLocked(0, 0, true, &fc, sizeof(fc))) {
			fHidOutFcCreds = 1;
		}
	}

	// ---- HID Client TX Queue ----
	void drainHidTxQueueLocked() {
		if (!fHidConnected || !fHidTxQueue || fHidTxCount == 0 || fHidFwFcCreds == 0) return;

		const HidTxSlot &slot = fHidTxQueue[fHidTxHead];
		fHidFwFcCreds--;

		size_t off = 0;
		while (off < slot.len) {
			const size_t rem = slot.len - off;
			const size_t chunk = (rem <= mbeish::kIshtpMtu) ? rem : mbeish::kIshtpMtu;
			const bool last = (off + chunk >= slot.len);
			(void)sendIshtpPacketLocked(fHidFwId, kHidHostClientId, last, slot.data + off, chunk);
			off += chunk;
		}

		fHidTxHead = (fHidTxHead + 1u) % kHidTxQueueDepth;
		fHidTxCount--;
	}

	bool hidClientSendLocked(const void *data, size_t len) {
		if (!fHidConnected || !fHidTxQueue || len == 0 || len > kHidTxMaxMsgSize) return false;
		if (fHidTxCount >= kHidTxQueueDepth) return false;
		HidTxSlot &slot = fHidTxQueue[fHidTxTail];
		slot.len = (uint16_t)len;
		memcpy(slot.data, data, len);
		fHidTxTail = (fHidTxTail + 1u) % kHidTxQueueDepth;
		fHidTxCount++;
		drainHidTxQueueLocked();
		return true;
	}

	void sendHidEnumDevicesLocked() {
		mbeish::HostifMsgHdr msg = {};
		msg.command = mbeish::kHostifDmEnumDevices;
		fHidEnumAttempts++;
		fLastHidEnumSendMs = nowUptimeMs();
		traceLocked("TX HOSTIF_DM_ENUM_DEVICES (try=%u fwFc=%u)", fHidEnumAttempts, fHidFwFcCreds);
		(void)hidClientSendLocked(&msg, sizeof(msg));
	}

	void sendHidGetDescriptorLocked(uint32_t devIdx, bool reportDesc) {
		if (!fHidDevs || devIdx >= fHidDevCount) return;
		mbeish::HostifMsgHdr msg = {};
		msg.command = reportDesc ? mbeish::kHostifGetReportDescriptor : mbeish::kHostifGetHidDescriptor;
		msg.device_id = (uint8_t)(fHidDevs[devIdx].info.dev_id & 0xFFu);
		traceLocked("TX HOSTIF_%s devIdx=%u devId=%u",
		            reportDesc ? "GET_REPORT_DESC" : "GET_HID_DESC", devIdx, msg.device_id);
		(void)hidClientSendLocked(&msg, sizeof(msg));
		setStateLocked(reportDesc ? kStateWaitReportDesc : kStateWaitHidDesc, 4000);
	}

	void sendHidGetReportLocked(uint8_t devId, uint8_t reportId, bool isFeature) {
		mbeish::HostifMsgToSensor msg = {};
		msg.hdr.command = isFeature ? mbeish::kHostifGetFeatureReport : mbeish::kHostifGetInputReport;
		msg.hdr.device_id = devId;
		msg.report_id = reportId;
		(void)hidClientSendLocked(&msg, sizeof(msg));
	}

	void sendHidSetFeatureLocked(uint8_t devId, const uint8_t *featBuf, size_t featLen) {
		if (!fSetFeatScratch || !featBuf || featLen == 0) return;
		const size_t total = sizeof(mbeish::HostifMsgHdr) + featLen;
		if (total > kHidTxMaxMsgSize) return;
		memset(fSetFeatScratch, 0, sizeof(mbeish::HostifMsgHdr));
		mbeish::HostifMsgHdr hdr = {};
		hdr.command = mbeish::kHostifSetFeatureReport;
		hdr.device_id = devId;
		memcpy(fSetFeatScratch, &hdr, sizeof(hdr));
		memcpy(fSetFeatScratch + sizeof(hdr), featBuf, featLen);
		(void)hidClientSendLocked(fSetFeatScratch, total);
	}

	// ---- Sensor Selection & Activation ----
	void buildSensorListAndActivateLocked() {
		fParsedSensorCount = 0;
		fActiveSensorCount = 0;
		fCurActIdx = 0;
		if (fActiveSensors) memset(fActiveSensors, 0, sizeof(ActiveSensorEntry) * kMaxActiveSensors);

		if (!fHidDevs || !fParsedSensors || !fActiveSensors) {
			setStateLocked(kStateReady, 0);
			return;
		}

		for (uint32_t d = 0; d < fHidDevCount; ++d) {
			if (fHidDevs[d].reportDesc && fHidDevs[d].reportDescLen > 0) {
				mbeish::parseHidSensors((uint8_t)d, (uint8_t)(fHidDevs[d].info.dev_id & 0xFFu),
				                        fHidDevs[d].reportDesc, fHidDevs[d].reportDescLen,
				                        fParsedSensors, (uint32_t)mbeish::kMaxParsedSensors,
				                        &fParsedSensorCount);
			}
		}

		// Pick target sensors to activate.
		// Default low-power mode (v0.2.1): 1 Accelerometer3D + 1 pure ALS (preferring non-CCT RID 4
		// to avoid chromaticity jitter wakeups) with hardware ChangeSensAbs deadbands.
		// Pass -mbeish-all-sensors boot-arg to activate all Accel/ALS/Orient instances with sens=0.
		if (fAllSensors) {
			for (uint32_t i = 0; i < fParsedSensorCount && fActiveSensorCount < kMaxActiveSensors; ++i) {
				const mbeish::ParsedHidSensor &s = fParsedSensors[i];
				if (s.usagePage != mbeish::kHidUsagePageSensor) continue;
				uint32_t wantMs = 0;
				if (s.usage == mbeish::kSensorUsageAccel3D || s.usage == mbeish::kSensorUsageSimpleOrient) {
					wantMs = kAccelIntervalMs;
				} else if (s.usage == mbeish::kSensorUsageAls) {
					wantMs = kAlsIntervalMs;
				} else {
					continue;
				}
				ActiveSensorEntry &a = fActiveSensors[fActiveSensorCount++];
				a.parsedIdx = i;
				a.wantIntervalMs = wantMs;
				a.wantChangeSensMilli = 0ull;
				traceLocked("Select[all] sensor[%u]: dev=%u rid=%u usage=0x%04x(%s) feat=%uB in=%uB",
				            fActiveSensorCount - 1u, s.devId, s.reportId, s.usage,
				            mbeish::sensorUsageName(s.usagePage, s.usage),
				            s.featureBytes, s.inputBytes);
			}
		} else {
			int bestAlsIdx = -1;
			int fallbackAlsIdx = -1;
			int bestAccelIdx = -1;
			for (uint32_t i = 0; i < fParsedSensorCount; ++i) {
				const mbeish::ParsedHidSensor &s = fParsedSensors[i];
				if (s.usagePage != mbeish::kHidUsagePageSensor) continue;
				if (s.usage == mbeish::kSensorUsageAls) {
					if (fallbackAlsIdx < 0) fallbackAlsIdx = (int)i;
					if (bestAlsIdx < 0 && !mbeish::fieldValid(s.inCct)) bestAlsIdx = (int)i;
				} else if (s.usage == mbeish::kSensorUsageAccel3D && bestAccelIdx < 0) {
					bestAccelIdx = (int)i;
				}
			}
			const int chosenAlsIdx = (bestAlsIdx >= 0) ? bestAlsIdx : fallbackAlsIdx;
			if (chosenAlsIdx >= 0 && fActiveSensorCount < kMaxActiveSensors) {
				const mbeish::ParsedHidSensor &s = fParsedSensors[chosenAlsIdx];
				ActiveSensorEntry &a = fActiveSensors[fActiveSensorCount++];
				a.parsedIdx = (uint32_t)chosenAlsIdx;
				a.wantIntervalMs = kAlsIntervalMs;
				a.wantChangeSensMilli = kAlsChangeSensMlux;
				traceLocked("Select sensor[%u]: dev=%u rid=%u ALS int=%ums sens=%llumlux",
				            fActiveSensorCount - 1u, s.devId, s.reportId,
				            a.wantIntervalMs, (unsigned long long)a.wantChangeSensMilli);
			}
			if (bestAccelIdx >= 0 && fActiveSensorCount < kMaxActiveSensors) {
				const mbeish::ParsedHidSensor &s = fParsedSensors[bestAccelIdx];
				ActiveSensorEntry &a = fActiveSensors[fActiveSensorCount++];
				a.parsedIdx = (uint32_t)bestAccelIdx;
				a.wantIntervalMs = kAccelIntervalMs;
				a.wantChangeSensMilli = kAccelChangeSensMg;
				traceLocked("Select sensor[%u]: dev=%u rid=%u Accel3D int=%ums sens=%llumg",
				            fActiveSensorCount - 1u, s.devId, s.reportId,
				            a.wantIntervalMs, (unsigned long long)a.wantChangeSensMilli);
			}
		}

		if (fActiveSensorCount == 0) {
			traceLocked("No target Accel/ALS sensors parsed (total=%u)", fParsedSensorCount);
			setStateLocked(kStateReady, 0);
			if (fTimer && fVsmcSubmitted && !fStopping && !fSleeping) {
				fTimer->setTimeoutMS(1000u);
			}
			publishDiagPropertyLocked();
			return;
		}

		fCurActIdx = 0;
		startNextSensorGetFeatureLocked();
	}

	void startNextSensorGetFeatureLocked() {
		if (!fActiveSensors || !fParsedSensors || fCurActIdx >= fActiveSensorCount) {
			// All target sensors activated! Request immediate initial input sample from each
			for (uint32_t i = 0; i < fActiveSensorCount; ++i) {
				const mbeish::ParsedHidSensor &s = fParsedSensors[fActiveSensors[i].parsedIdx];
				sendHidGetReportLocked(s.devId, s.reportId, false);
			}
			setStateLocked(kStateReady, 0);
			if (fTimer && fVsmcSubmitted && !fStopping && !fSleeping) {
				fTimer->setTimeoutMS(1000u);
			}
			publishDiagPropertyLocked();
			ISHLOG("Phase 2 ready: parsed=%u active=%u irq=%u(%s) vsmc=%d",
			       fParsedSensorCount, fActiveSensorCount, fIrqCount,
			       fIrqIsMsi ? "MSI" : "INTx", fVsmcSubmitted ? 1 : 0);
			return;
		}
		const ActiveSensorEntry &a = fActiveSensors[fCurActIdx];
		const mbeish::ParsedHidSensor &s = fParsedSensors[a.parsedIdx];
		traceLocked("TX GET_FEATURE act[%u] dev=%u rid=%u", fCurActIdx, s.devId, s.reportId);
		sendHidGetReportLocked(s.devId, s.reportId, true);
		setStateLocked(kStateWaitSensorGetFeat, 3000);
	}

	void selectBestAlsLocked() {
		// Recompute aggregated ALS from active ALS channels according to gAlsSource (0=auto, 1=chan0, 2=chan1)
		int chosen = -1;
		if (gAlsSource == 1 && fAlsChanValid[0]) chosen = 0;
		else if (gAlsSource == 2 && fAlsChanValid[1]) chosen = 1;
		else {
			// Auto: prefer channel 0 (RID 4) if valid and non-zero, or channel 1 (RID 5) if channel 0 is 0 and channel 1 > 0
			if (fAlsChanValid[0] && fAlsChanValid[1]) {
				chosen = (fAlsChanMlux[0] == 0 && fAlsChanMlux[1] > 0) ? 1 : 0;
			} else if (fAlsChanValid[0]) {
				chosen = 0;
			} else if (fAlsChanValid[1]) {
				chosen = 1;
			}
		}
		if (chosen >= 0) {
			fAlsMilliLux = fAlsChanMlux[chosen];
			fAlsValid = true;
			fAlsSeq++;
			updateSmcLuxLocked();
		}
	}

	void handleInputReportLocked(uint8_t devId, const uint8_t *payload, size_t payloadLen) {
		if (!payload || payloadLen < 2u || !fActiveSensors || !fParsedSensors) return;
		const uint8_t rid = payload[0];
		const uint8_t *data = payload + 1u;
		const size_t dataLen = payloadLen - 1u;

		int alsSlot = 0;
		for (uint32_t i = 0; i < fActiveSensorCount; ++i) {
			ActiveSensorEntry &a = fActiveSensors[i];
			const mbeish::ParsedHidSensor &s = fParsedSensors[a.parsedIdx];
			const bool isAls = (s.usage == mbeish::kSensorUsageAls);
			const int myAlsSlot = isAls ? alsSlot++ : -1;

			if (s.devId != devId || s.reportId != rid) continue;

			a.sampleCount++;
			uint64_t stVal = 0, evVal = 0;
			if (mbeish::readFieldUnsigned(data, dataLen, s.inState, &stVal)) a.lastState = (uint8_t)stVal;
			if (mbeish::readFieldUnsigned(data, dataLen, s.inEvent, &evVal)) a.lastEvent = (uint8_t)evVal;

			if (s.usage == mbeish::kSensorUsageAccel3D) {
				int64_t rx = 0, ry = 0, rz = 0;
				if (mbeish::readFieldSigned(data, dataLen, s.inAccelX, &rx) &&
				    mbeish::readFieldSigned(data, dataLen, s.inAccelY, &ry) &&
				    mbeish::readFieldSigned(data, dataLen, s.inAccelZ, &rz)) {
					a.lastXmg = (int32_t)mbeish::scaleSignedToMilli(rx, s.inAccelX.unitExp);
					a.lastYmg = (int32_t)mbeish::scaleSignedToMilli(ry, s.inAccelY.unitExp);
					a.lastZmg = (int32_t)mbeish::scaleSignedToMilli(rz, s.inAccelZ.unitExp);
					a.valid = true;
					fAccXmg = a.lastXmg;
					fAccYmg = a.lastYmg;
					fAccZmg = a.lastZmg;
					const bool firstAccel = !fAccelValid;
					fAccelValid = true;
					fAccelSeq++;
					if (firstAccel) publishDiagPropertyLocked();
				}
			} else if (isAls) {
				uint64_t rlux = 0;
				if (mbeish::readFieldUnsigned(data, dataLen, s.inLux, &rlux)) {
					a.lastMilliLux = mbeish::scaleUnsignedToMilli(rlux, s.inLux.unitExp);
					a.valid = true;
					int64_t rcct = 0;
					if (mbeish::readFieldSigned(data, dataLen, s.inCct, &rcct)) {
						a.lastCctMilliK = mbeish::scaleSignedToMilli(rcct, s.inCct.unitExp);
						fAlsCctMilliK = a.lastCctMilliK;
					}
					if (myAlsSlot >= 0 && myAlsSlot < 2) {
						fAlsChanMlux[myAlsSlot] = a.lastMilliLux;
						fAlsChanValid[myAlsSlot] = true;
					}
					const bool firstAls = !fAlsValid;
					selectBestAlsLocked();
					if (firstAls && fAlsValid) publishDiagPropertyLocked();
				}
			} else if (s.usage == mbeish::kSensorUsageSimpleOrient) {
				uint64_t ori = 0;
				if (mbeish::readFieldUnsigned(data, dataLen, s.inOrient, &ori)) {
					a.lastOrient = (uint8_t)ori;
					a.valid = true;
					fSimpleOrient = a.lastOrient;
					fOrientValid = true;
					fOrientSeq++;
				}
			}
			break;
		}
	}

	// ---- HID Client RX Dispatch ----
	void processHidMessageLocked(const uint8_t *buf, size_t totalLen) {
		fHidRxMsgCount++;
		size_t curPos = 0;

		while (curPos < totalLen) {
			if (curPos + sizeof(mbeish::HostifMsgHdr) > totalLen) {
				fHidBadPktCount++;
				traceLocked("HID bad short msg total=%zu pos=%zu", totalLen, curPos);
				break;
			}
			mbeish::HostifMsgHdr hdr = {};
			memcpy(&hdr, buf + curPos, sizeof(hdr));
			const size_t payloadLen = hdr.size;
			if (curPos + sizeof(hdr) + payloadLen > totalLen) {
				fHidBadPktCount++;
				traceLocked("HID bad payload len=%zu total=%zu pos=%zu cmd=0x%02x",
				            payloadLen, totalLen, curPos, hdr.command);
				break;
			}
			const uint8_t *payload = buf + curPos + sizeof(hdr);
			const uint8_t cmd = hdr.command & mbeish::kHostifCmdMask;
			const bool isResp = (hdr.command & mbeish::kHostifIsResponse) != 0u;

			switch (cmd) {
			case mbeish::kHostifDmEnumDevices:
				if (isResp && payloadLen >= 1u && fHidDevs) {
					const uint8_t rawCount = payload[0];
					const uint32_t count = (rawCount > kMaxHidDevices) ? (uint32_t)kMaxHidDevices : (uint32_t)rawCount;
					freeHidDescriptorsLocked();
					for (uint32_t i = 0; i < count; ++i) {
						const size_t off = 1u + (size_t)i * sizeof(mbeish::IshHidDeviceInfo);
						if (off + sizeof(mbeish::IshHidDeviceInfo) > payloadLen) break;
						memcpy(&fHidDevs[i].info, payload + off, sizeof(mbeish::IshHidDeviceInfo));
						fHidDevCount++;
						traceLocked("HID dev[%u]: id=%u cls=0x%02x %04x:%04x",
						            i, fHidDevs[i].info.dev_id, fHidDevs[i].info.dev_class,
						            fHidDevs[i].info.vid, fHidDevs[i].info.pid);
					}
					fCurHidDev = 0;
					if (fHidDevCount > 0) sendHidGetDescriptorLocked(0, false);
					else { setStateLocked(kStateReady, 0); publishDiagPropertyLocked(); }
				}
				break;

			case mbeish::kHostifGetHidDescriptor:
				if (isResp && fHidDevs && fCurHidDev < fHidDevCount) {
					const size_t cp = (payloadLen > kMaxHidDescBytes) ? kMaxHidDescBytes : payloadLen;
					memcpy(fHidDevs[fCurHidDev].hidDesc, payload, cp);
					fHidDevs[fCurHidDev].hidDescLen = (uint16_t)cp;
					sendHidGetDescriptorLocked(fCurHidDev, true);
				}
				break;

			case mbeish::kHostifGetReportDescriptor:
				if (isResp && fHidDevs && fCurHidDev < fHidDevCount) {
					const size_t cp = (payloadLen > kMaxReportDescBytes) ? kMaxReportDescBytes : payloadLen;
					HidDeviceRecord &rec = fHidDevs[fCurHidDev];
					if (rec.reportDesc) {
						IOFree(rec.reportDesc, rec.reportDescLen);
						rec.reportDesc = nullptr;
						rec.reportDescLen = 0;
					}
					if (cp > 0) {
						rec.reportDesc = (uint8_t *)IOMalloc(cp);
						if (rec.reportDesc) {
							memcpy(rec.reportDesc, payload, cp);
							rec.reportDescLen = (uint16_t)cp;
						}
					}
					traceLocked("RX REPORT_DESC dev[%u] len=%zu", fCurHidDev, payloadLen);
					fCurHidDev++;
					if (fCurHidDev < fHidDevCount) {
						sendHidGetDescriptorLocked(fCurHidDev, false);
					} else {
						buildSensorListAndActivateLocked();
					}
				}
				break;

			case mbeish::kHostifGetFeatureReport:
				if (isResp && fState == kStateWaitSensorGetFeat &&
				    fActiveSensors && fParsedSensors && fCurActIdx < fActiveSensorCount) {
					ActiveSensorEntry &a = fActiveSensors[fCurActIdx];
					const mbeish::ParsedHidSensor &s = fParsedSensors[a.parsedIdx];
					if (hdr.device_id == s.devId && payloadLen >= 2u && payload[0] == s.reportId) {
						const size_t cp = (payloadLen > kMaxFeatCopyBytes) ? kMaxFeatCopyBytes : payloadLen;
						memcpy(a.featBuf, payload, cp);
						a.featLen = (uint16_t)cp;
						a.haveFeatCopy = true;
						if (mbeish::fieldValid(s.fFriendlyName) &&
						    1u + (size_t)s.fFriendlyName.byteOff + s.fFriendlyName.byteSize <= cp) {
							mbeish::decodeUtf16LeToAscii(a.featBuf + 1u + s.fFriendlyName.byteOff,
							                             s.fFriendlyName.byteSize,
							                             a.friendlyName, sizeof(a.friendlyName));
						}
						uint64_t minInt = 0;
						if (mbeish::readFieldUnsigned(a.featBuf + 1u, cp - 1u, s.fMinInterval, &minInt)) {
							a.minIntervalMs = (uint32_t)minInt;
						}
						traceLocked("RX GET_FEAT act[%u] len=%zu name='%s' minInt=%ums",
						            fCurActIdx, cp, a.friendlyName, a.minIntervalMs);
						// Patch and send SET_FEATURE_REPORT to activate!
						if (mbeish::patchSensorFeatureReport(s, a.featBuf, a.featLen, true,
						                                     a.wantIntervalMs, a.wantChangeSensMilli)) {
							traceLocked("TX SET_FEAT act[%u] dev=%u rid=%u int=%ums sens=%llu",
							            fCurActIdx, s.devId, s.reportId, a.wantIntervalMs,
							            (unsigned long long)a.wantChangeSensMilli);
							sendHidSetFeatureLocked(s.devId, a.featBuf, a.featLen);
							setStateLocked(kStateWaitSensorSetFeat, 3000);
						} else {
							fCurActIdx++;
							startNextSensorGetFeatureLocked();
						}
					}
				}
				break;

			case mbeish::kHostifSetFeatureReport:
				if (isResp && fState == kStateWaitSensorSetFeat &&
				    fActiveSensors && fCurActIdx < fActiveSensorCount) {
					fActiveSensors[fCurActIdx].activated = (hdr.status == 0);
					traceLocked("RX SET_FEAT act[%u] status=%u", fCurActIdx, hdr.status);
					fCurActIdx++;
					startNextSensorGetFeatureLocked();
				}
				break;

			case mbeish::kHostifGetInputReport:
			case mbeish::kHostifPublishInputReport:
				fHidPubReportCount++;
				if (fHidDevs) {
					for (uint32_t i = 0; i < fHidDevCount; ++i) {
						if ((uint8_t)(fHidDevs[i].info.dev_id & 0xFFu) == hdr.device_id) {
							fHidDevs[i].inputReportCount++;
							break;
						}
					}
				}
				handleInputReportLocked(hdr.device_id, payload, payloadLen);
				break;

			case mbeish::kHostifPublishInputReportList:
				if (payloadLen >= sizeof(mbeish::HostifReportListHdr)) {
					mbeish::HostifReportListHdr listHdr = {};
					memcpy(&listHdr, payload, sizeof(listHdr));
					size_t off = sizeof(listHdr);
					for (uint8_t j = 0; j < listHdr.num_of_reports; ++j) {
						if (off + 2u > payloadLen) break;
						const uint16_t repLen = mbeish::rdLe16(payload + off);
						off += 2u;
						if (repLen < sizeof(mbeish::HostifMsgHdr) || off + repLen > payloadLen) break;
						mbeish::HostifMsgHdr subHdr = {};
						memcpy(&subHdr, payload + off, sizeof(subHdr));
						const uint8_t *subData = payload + off + sizeof(subHdr);
						const size_t subDataLen = repLen - sizeof(subHdr);
						fHidPubReportCount++;
						if (fHidDevs) {
							for (uint32_t i = 0; i < fHidDevCount; ++i) {
								if ((uint8_t)(fHidDevs[i].info.dev_id & 0xFFu) == subHdr.device_id) {
									fHidDevs[i].inputReportCount++;
									break;
								}
							}
						}
						handleInputReportLocked(subHdr.device_id, subData, subDataLen);
						off += repLen;
					}
				}
				break;

			default:
				traceLocked("RX HID cmd=0x%02x dev=%u st=%u len=%zu",
				            hdr.command, hdr.device_id, hdr.status, payloadLen);
				break;
			}

			curPos += sizeof(hdr) + payloadLen;
		}
	}

	// ---- HBM RX Dispatch ----
	void processHbmMessageLocked(const uint8_t *msg, size_t len) {
		if (len < 1u) return;
		const uint8_t cmd = msg[0];

		switch (cmd) {
		case mbeish::kHbmHostStartRes:
			if (len >= sizeof(mbeish::HbmHostVersionRes)) {
				mbeish::HbmHostVersionRes res = {};
				memcpy(&res, msg, sizeof(res));
				fHbmVersionSupported = res.host_version_supported;
				fFwMaxMajor = res.fw_max_version.major_version;
				fFwMaxMinor = res.fw_max_version.minor_version;
				traceLocked("RX HBM HOST_START_RES sup=0x%02x fwVer=%u.%u",
				            fHbmVersionSupported, fFwMaxMajor, fFwMaxMinor);
				if (fHbmVersionSupported) {
					fHbmStarted = true;
					sendHbmEnumReqLocked();
					sendSysStateQueryLocked();
				} else {
					setErrorLocked("HBM host version unsupported");
					setStateLocked(kStateFailed, 0);
				}
			}
			break;

		case mbeish::kHbmHostEnumRes:
			if (len >= sizeof(mbeish::HbmHostEnumRes)) {
				mbeish::HbmHostEnumRes res = {};
				memcpy(&res, msg, sizeof(res));
				memcpy(fValidAddrMap, res.valid_addresses, 32u);
				fClientCount = 0;
				fNextClientBit = 0;
				requestNextClientPropsLocked();
			}
			break;

		case mbeish::kHbmClientPropsRes:
			if (len >= sizeof(mbeish::HbmPropsRes)) {
				mbeish::HbmPropsRes res = {};
				memcpy(&res, msg, sizeof(res));
				if (res.status == 0 && fClientCount < kMaxFwClients) {
					FwClientRecord &rec = fClients[fClientCount++];
					rec.clientId = res.address;
					rec.props = res.props;
					if (!rec.props.fixed_address &&
					    mbeish::guidEqual(rec.props.protocol_name, mbeish::kHidClientGuid)) {
						fHidClientFound = true;
						fHidFwId = rec.clientId;
						fHidMaxMsgLen = rec.props.max_msg_length;
					}
				}
				fNextClientBit = (int)res.address + 1;
				requestNextClientPropsLocked();
			}
			break;

		case mbeish::kHbmClientConnectRes:
			if (len >= sizeof(mbeish::HbmClientConnRes)) {
				mbeish::HbmClientConnRes res = {};
				memcpy(&res, msg, sizeof(res));
				if (res.fw_addr == fHidFwId && res.host_addr == kHidHostClientId) {
					if (res.status == 0) {
						fHidConnected = true;
						fHidOutFcCreds = 0;
						sendHidFlowControlLocked();
						setStateLocked(kStateWaitHidEnum, 6000);
						sendHidEnumDevicesLocked();
					} else {
						setErrorLocked("HID client connect rejected");
						setStateLocked(kStateFailed, 0);
					}
				}
			}
			break;

		case mbeish::kHbmFlowControl:
			if (len >= sizeof(mbeish::HbmFlowControl)) {
				mbeish::HbmFlowControl fc = {};
				memcpy(&fc, msg, sizeof(fc));
				if (fc.fw_addr == fHidFwId && fc.host_addr == kHidHostClientId) {
					fHidFwFcCreds++;
					drainHidTxQueueLocked();
				}
			}
			break;

		case mbeish::kHbmClientDisconnectReq:
			if (len >= sizeof(mbeish::HbmClientConnReq)) {
				mbeish::HbmClientConnReq req = {};
				memcpy(&req, msg, sizeof(req));
				mbeish::HbmClientConnRes res = {};
				res.hbm_cmd = mbeish::kHbmClientDisconnectRes;
				res.fw_addr = req.fw_addr;
				res.host_addr = req.host_addr;
				res.status = 0;
				if (req.fw_addr == fHidFwId && req.host_addr == kHidHostClientId) fHidConnected = false;
				(void)sendIshtpPacketLocked(0, 0, true, &res, sizeof(res));
			}
			break;

		default:
			traceLocked("RX HBM cmd=0x%02x len=%zu", cmd, len);
			break;
		}
	}

	// ---- Hardware RX Drain ----
	void pollHardwareRxLocked(bool fromIrq) {
		if (!fRegs || fSleeping) return;

		uint32_t pisr = rd(mbeish::kRegPisrBxt);
		if (pisr != 0) wr(mbeish::kRegPisrBxt, pisr);

		for (unsigned iter = 0; iter < 16u; ++iter) {
			const uint32_t drbl = rd(mbeish::kRegIsh2HostDrbl);
			if (!mbeish::drblIsBusy(drbl)) break;

			if (!fromIrq) fPollRxCount++;
			fIpcRxCount++;

			const uint32_t ipcLen   = mbeish::drblLength(drbl);
			const uint32_t protocol = mbeish::drblProtocol(drbl);
			const uint32_t mngCmd   = mbeish::drblMngCmd(drbl);

			uint8_t msgBuf[mbeish::kIpcMsgMaxSize];
			const size_t readLen = (ipcLen > mbeish::kIpcMsgMaxSize) ? mbeish::kIpcMsgMaxSize : ipcLen;
			const size_t readDwords = (readLen + 3u) / 4u;
			const size_t nDw = (readDwords == 0) ? 1u : readDwords;
			for (size_t i = 0; i < nDw; ++i) {
				const uint32_t dw = rd(mbeish::kRegIsh2HostMsg + (uint32_t)(i * 4u));
				memcpy(msgBuf + i * 4u, &dw, 4u);
			}

			wr(mbeish::kRegIsh2HostDrbl, 0u);
			(void)rd(mbeish::kRegFwSts);

			if (ipcLen > mbeish::kIpcMsgMaxSize) continue;

			if (protocol == mbeish::kIpcProtoMng) {
				switch (mngCmd) {
				case mbeish::kMngRxCmplIndication:
					fMngRxCmplCount++;
					fSuspendAcked = true;
					drainTxQueueLocked();
					break;

				case mbeish::kMngResetNotify:
					fResetId = mbeish::rdLe32(msgBuf) & 0xFFFFu;
					fResetNotifyCount++;
					traceLocked("RX MNG_RESET_NOTIFY id=%u fwsts=0x%08x", fResetId, rd(mbeish::kRegFwSts));
					resetProtocolStateLocked();
					setStateLocked(kStateSendResetAck, 2000);
					trySendResetAckLocked();
					break;

				case mbeish::kMngResetNotifyAck:
					fResetAckCount++;
					if (fState == kStateWaitHostResetAck || fState == kStateWaitFwReset) {
						fHostResetUsed = true;
						setStateLocked(kStatePostResetSettle, kPostResetMs);
					}
					break;

				default: break;
				}
			} else if (protocol == mbeish::kIpcProtoIshtp && ipcLen >= 4u) {
				const uint32_t rawHdr = mbeish::rdLe32(msgBuf);
				const uint8_t  fwAddr   = (uint8_t)(rawHdr & 0xFFu);
				const uint8_t  hostAddr = (uint8_t)((rawHdr >> 8) & 0xFFu);
				const uint16_t fragLen  = (uint16_t)((rawHdr >> 16) & 0x1FFu);
				const uint8_t  resv     = (uint8_t)((rawHdr >> 25) & 0x3Fu);
				const bool     complete = ((rawHdr >> 31) & 1u) != 0u;

				maybeSyncFwClockLocked();

				if (resv != 0 || fragLen > mbeish::kIshtpMtu || (size_t)fragLen + 4u > readLen) continue;
				const uint8_t *payload = msgBuf + 4u;

				if (hostAddr == 0 && fwAddr == 0) {
					processHbmMessageLocked(payload, fragLen);
				} else if (hostAddr == 0 && fwAddr == mbeish::kSysStateClientAddr) {
					if (fragLen >= sizeof(mbeish::IshSysStateHeader) &&
					    mbeish::rdLe32(payload) == mbeish::kSysStateSubscribe) {
						fSysStateSubCount++;
						sendSysStateStatusLocked(false);
					}
				} else if (hostAddr == kHidHostClientId && fwAddr == fHidFwId && fHidConnected && fHidRxBuf) {
					if (fHidRxLen + fragLen <= kHidRxBufSize) {
						memcpy(fHidRxBuf + fHidRxLen, payload, fragLen);
						fHidRxLen += fragLen;
						if (complete) {
							const size_t doneLen = fHidRxLen;
							fHidRxLen = 0;
							if (fHidOutFcCreds > 0) fHidOutFcCreds--;
							sendHidFlowControlLocked();
							processHidMessageLocked(fHidRxBuf, doneLen);
						}
					} else {
						fHidBadPktCount++;
						fHidRxLen = 0;
						if (fHidOutFcCreds > 0) fHidOutFcCreds--;
						sendHidFlowControlLocked();
					}
				}
			}

			pisr = rd(mbeish::kRegPisrBxt);
			if (pisr != 0) wr(mbeish::kRegPisrBxt, pisr);
		}
	}

	void trySendResetAckLocked() {
		if (fState != kStateSendResetAck || !ishIsInputReadyLocked()) return;
		ishSetHostRdyLocked();
		uint32_t payload = fResetId & 0xFFFFu;
		traceLocked("TX MNG_RESET_NOTIFY_ACK id=%u", payload);
		(void)sendMngMsgLocked(mbeish::kMngResetNotifyAck, &payload, sizeof(payload));
		setStateLocked(kStateWaitFwReady, 2500);
	}

	void startHwHandshakeLocked() {
		resetProtocolStateLocked();
		fHostResetAttempts = 0;
		fHostResetUsed = false;
		snprintf(fLastError, sizeof(fLastError), "none");

		if (fReadOnly) {
			setStateLocked(kStateReadOnly, 0);
			publishDiagPropertyLocked();
			return;
		}

		ishSetHostRdyLocked();
		ishEnableIrqMaskLocked();
		ishWakeupLocked();
		setStateLocked(kStateWaitFwReset, 2500);
		if (fTimer) fTimer->setTimeoutMS(kTimerPollMs);
	}

	void tickStateMachineLocked() {
		if (!fRegs || fSleeping || fStopping || fReadOnly) return;

		const uint64_t now = nowUptimeMs();

		// Steady-state 1 Hz software heartbeat for VirtualSMC / AppleLMUController / corebrightnessd
		// (zero ISH hardware MMIO/IPC traffic; keeps macOS dimming filter fed when room light is steady).
		if (fState == kStateReady) {
			if (fVsmcSubmitted && fAlsValid && (now - fLastSmcNotifyMs) >= 1000ull) {
				fLastSmcNotifyMs = now;
				fLastSmcNotifiedMlux = fSmcMilliLux;
				fPendingSmcInterrupt = true;
			}
			if (fTimer && fVsmcSubmitted && !fStopping && !fSleeping) {
				fTimer->setTimeoutMS(1000u);
			}
			return;
		}

		pollHardwareRxLocked(false);
		drainTxQueueLocked();
		drainHidTxQueueLocked();

		switch (fState) {
		case kStateWaitFwReset:
			if (fStateDeadlineMs && now >= fStateDeadlineMs) {
				ishEnableIrqMaskLocked();
				wr(mbeish::kRegIsh2HostDrbl, 0u);
				(void)rd(mbeish::kRegFwSts);
				uint32_t rstPayload = 1u;
				fHostResetAttempts++;
				(void)sendMngMsgLocked(mbeish::kMngResetNotify, &rstPayload, sizeof(rstPayload));
				setStateLocked(kStateWaitHostResetAck, 2500);
			}
			break;

		case kStateSendResetAck:
			trySendResetAckLocked();
			if (fState == kStateSendResetAck && fStateDeadlineMs && now >= fStateDeadlineMs) {
				setErrorLocked("HOST2ISH_DRBL busy before RESET_NOTIFY_ACK");
				setStateLocked(kStateFailed, 0);
				publishDiagPropertyLocked();
			}
			break;

		case kStateWaitHostResetAck:
			if (fStateDeadlineMs && now >= fStateDeadlineMs) {
				const uint32_t fwsts = rd(mbeish::kRegFwSts);
				if (mbeish::fwStsIsReady(fwsts) && fHostResetAttempts == 1u) {
					setStateLocked(kStatePostResetSettle, kPostResetMs);
				} else {
					setErrorLocked("Timeout waiting for FW reset");
					setStateLocked(kStateFailed, 0);
					publishDiagPropertyLocked();
				}
			}
			break;

		case kStateWaitFwReady:
			if (mbeish::fwStsIsReady(rd(mbeish::kRegFwSts))) {
				setStateLocked(kStatePostResetSettle, kPostResetMs);
			} else if (fStateDeadlineMs && now >= fStateDeadlineMs) {
				setErrorLocked("Timeout waiting for FWSTS ready");
				setStateLocked(kStateFailed, 0);
				publishDiagPropertyLocked();
			}
			break;

		case kStatePostResetSettle:
			if (fStateDeadlineMs && now >= fStateDeadlineMs) sendHbmStartReqLocked();
			break;

		case kStateWaitHidEnum:
			if (fHidEnumAttempts < 3u && fHidFwFcCreds > 0 && (now - fLastHidEnumSendMs) >= 1500ull) {
				sendHidEnumDevicesLocked();
			} else if (fStateDeadlineMs && now >= fStateDeadlineMs) {
				setErrorLocked("Timeout waiting for HOSTIF_DM_ENUM_DEVICES");
				setStateLocked(kStateFailed, 0);
				publishDiagPropertyLocked();
			}
			break;

		case kStateWaitSensorGetFeat:
		case kStateWaitSensorSetFeat:
			if (fStateDeadlineMs && now >= fStateDeadlineMs) {
				traceLocked("Sensor act[%u] timeout in %s, skipping", fCurActIdx, stateName(fState));
				fCurActIdx++;
				startNextSensorGetFeatureLocked();
			}
			break;

		case kStateWaitHbmStart:
		case kStateWaitHbmEnum:
		case kStateWaitClientProps:
		case kStateWaitHidConnect:
		case kStateWaitHidDesc:
		case kStateWaitReportDesc:
			if (fStateDeadlineMs && now >= fStateDeadlineMs) {
				char err[80];
				snprintf(err, sizeof(err), "Timeout in state %s", stateName(fState));
				setErrorLocked(err);
				setStateLocked(kStateFailed, 0);
				publishDiagPropertyLocked();
			}
			break;

		default: break;
		}

		if (fTimer && !fStopping && !fSleeping) {
			const bool active = (fState != kStateReady &&
			                     fState != kStateFailed &&
			                     fState != kStateReadOnly &&
			                     fState != kStateIdle);
			if (active) fTimer->setTimeoutMS(kTimerPollMs);
			else if (fState == kStateReady && fVsmcSubmitted) fTimer->setTimeoutMS(1000u);
		}
	}

	void publishDiagPropertyLocked() {
		char buf[240];
		const uint32_t fwsts = fRegs ? rd(mbeish::kRegFwSts) : 0;
		snprintf(buf, sizeof(buf),
		         "ver=%s state=%s fwsts=0x%08x(%s) irq=%u(%s) sensors=%u/%u accel=%d als=%d vsmc=%d nub=%d err=%s",
		         kDriverVersion, stateName(fState), fwsts, mbeish::fwStateName(mbeish::fwStsState(fwsts)),
		         fIrqCount, fIrqIsMsi ? "MSI" : "INTx", fActiveSensorCount, fParsedSensorCount,
		         fAccelValid ? 1 : 0, fAlsValid ? 1 : 0, fVsmcSubmitted ? 1 : 0, fAlsNub ? 1 : 0, fLastError);
		setProperty("MbeIshDiag", buf);
	}

	// ---- WorkLoop Callbacks ----
	static bool onInterruptFilter(OSObject *owner, IOFilterInterruptEventSource *) {
		MbeIshSensor *self = OSDynamicCast(MbeIshSensor, owner);
		if (!self || !self->fRegs || self->fSleeping || self->fStopping) return false;
		if (self->rd(mbeish::kRegPisrBxt) == 0) return false;
		self->wr(mbeish::kRegPimrBxt, self->rd(mbeish::kRegPimrBxt) & ~mbeish::kPimrIntEnBitBxt);
		OSIncrementAtomic(&self->fFilterHitCount);
		return true;
	}

	static void onInterrupt(OSObject *owner, IOInterruptEventSource *, int) {
		MbeIshSensor *self = OSDynamicCast(MbeIshSensor, owner);
		if (!self || !self->fLock) return;
		IOLockLock(self->fLock);
		self->fIrqCount++;
		if (!self->fSleeping && !self->fStopping && self->fRegs) {
			self->pollHardwareRxLocked(true);
			self->drainTxQueueLocked();
			self->drainHidTxQueueLocked();
			if (!self->fIrqIsMsi && !self->fReadOnly) {
				self->ishEnableIrqMaskLocked();
			}
		}
		IOLockUnlock(self->fLock);
		self->flushPendingSmcInterruptUnlocked();
	}

	static void onTimer(OSObject *owner, IOTimerEventSource *) {
		MbeIshSensor *self = OSDynamicCast(MbeIshSensor, owner);
		if (!self || !self->fLock) return;
		IOLockLock(self->fLock);
		if (self->fState == kStateIdle && !self->fSleeping && !self->fStopping) {
			self->startHwHandshakeLocked();
		} else {
			self->tickStateMachineLocked();
		}
		IOLockUnlock(self->fLock);
		self->flushPendingSmcInterruptUnlocked();
	}

	static IOReturn reprobeAction(OSObject *owner, void *, void *, void *, void *) {
		MbeIshSensor *self = OSDynamicCast(MbeIshSensor, owner);
		if (!self || !self->fLock) return kIOReturnError;
		IOLockLock(self->fLock);
		if (!self->fSleeping && !self->fStopping && self->fRegs) {
			self->startHwHandshakeLocked();
		}
		IOLockUnlock(self->fLock);
		return kIOReturnSuccess;
	}

	static IOReturn pollSensorsAction(OSObject *owner, void *, void *, void *, void *) {
		MbeIshSensor *self = OSDynamicCast(MbeIshSensor, owner);
		if (!self || !self->fLock) return kIOReturnError;
		IOLockLock(self->fLock);
		if (self->fState == kStateReady && self->fHidConnected &&
		    self->fActiveSensors && self->fParsedSensors && !self->fSleeping) {
			for (uint32_t i = 0; i < self->fActiveSensorCount; ++i) {
				const mbeish::ParsedHidSensor &s = self->fParsedSensors[self->fActiveSensors[i].parsedIdx];
				self->sendHidGetReportLocked(s.devId, s.reportId, false);
			}
			self->drainHidTxQueueLocked();
			self->drainTxQueueLocked();
		}
		IOLockUnlock(self->fLock);
		return kIOReturnSuccess;
	}

	static IOReturn suspendSourcesAction(OSObject *owner, void *, void *, void *, void *) {
		MbeIshSensor *self = OSDynamicCast(MbeIshSensor, owner);
		if (!self) return kIOReturnError;
		if (self->fTimer) self->fTimer->cancelTimeout();
		if (self->fIrq)   self->fIrq->disable();
		return kIOReturnSuccess;
	}

	static IOReturn resumeSourcesAction(OSObject *owner, void *, void *, void *, void *) {
		MbeIshSensor *self = OSDynamicCast(MbeIshSensor, owner);
		if (!self) return kIOReturnError;
		if (self->fIrq) self->fIrq->enable();
		if (self->fTimer && !self->fReadOnly) self->fTimer->setTimeoutMS(100);
		return kIOReturnSuccess;
	}

public:
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;

	size_t formatInfo(char *out, size_t cap);
	size_t formatSensors(char *out, size_t cap);
	size_t formatAccel(char *out, size_t cap);
	size_t formatAls(char *out, size_t cap);
	size_t formatClients(char *out, size_t cap);
	size_t formatHid(char *out, size_t cap);
	size_t formatRdesc(char *out, size_t cap);
	size_t formatTrace(char *out, size_t cap);
	void   triggerReprobe();
	void   triggerPoll();
	void   refreshAlsConfig();
};

OSDefineMetaClassAndStructors(MbeIshSensor, IOService)

static MbeIshSensor *gIshInst = nullptr;

// ---- Sysctl Formatters ----
size_t MbeIshSensor::formatInfo(char *out, size_t cap) {
	if (!fLock || !out || cap < 64) return 0;
	IOLockLock(fLock);
	const uint32_t curPimr     = fRegs ? rd(mbeish::kRegPimrBxt) : 0;
	const uint32_t curPisr     = fRegs ? rd(mbeish::kRegPisrBxt) : 0;
	const uint32_t curFwSts    = fRegs ? rd(mbeish::kRegFwSts) : 0;
	const uint32_t curHostComm = fRegs ? rd(mbeish::kRegHostComm) : 0;
	const uint32_t curRmp2     = fRegs ? rd(mbeish::kRegIshRmp2) : 0;

	int n = snprintf(out, cap,
		"MbeIshSensor %s\n"
		"pci: id=0x%08x subsys=0x%08x cmd=0x%04x->0x%04x pmcsr=0x%04x->0x%04x bar0=0x%llx(%lluK)\n"
		"irq: idx=%d type=%s filterHits=%u irqCnt=%u pollRxCnt=%u\n"
		"regs: init_fwsts=0x%08x(%s) live_fwsts=0x%08x(%s) pimr=0x%08x pisr=0x%08x hc=0x%08x rmp2=0x%08x\n"
		"state: %s hbmReady=%d fwVer=%u.%u clients=%u hidDevs=%u parsed=%u active=%u err=%s\n"
		"ipc: tx=%u txDrop=%u rx=%u rxCmpl=%u pubReps=%u badPkts=%u\n"
		"accel: valid=%d xyz=(%d,%d,%d)mg seq=%u orient=%u(valid=%d,seq=%u)\n"
		"als: valid=%d mlux=%llu cct=%lldmK ch0=%llu(%d) ch1=%llu(%d) seq=%u scale=%d min=%d src=%d\n"
		"vsmc: submitted=%d nub=%d smcMlux=%u notifies=%u | pm: pwr=%u susp=%u/%u\n",
		kDriverVersion,
		fPciId, fPciSubsys, fPciCmdBefore, fPciCmdAfter, fPmcsrBefore, fPmcsrAfter,
		(unsigned long long)fBar0Phys, (unsigned long long)(fBar0Len >> 10),
		fIrqIndex, fIrqIsMsi ? "MSI" : "LegacyINTx", (unsigned)fFilterHitCount, fIrqCount, fPollRxCount,
		fInitFwSts, mbeish::fwStateName(mbeish::fwStsState(fInitFwSts)),
		curFwSts, mbeish::fwStateName(mbeish::fwStsState(curFwSts)), curPimr, curPisr, curHostComm, curRmp2,
		stateName(fState), fHbmReady ? 1 : 0, fFwMaxMajor, fFwMaxMinor,
		fClientCount, fHidDevCount, fParsedSensorCount, fActiveSensorCount, fLastError,
		fIpcTxCount, fIpcTxDropCount, fIpcRxCount, fMngRxCmplCount, fHidPubReportCount, fHidBadPktCount,
		fAccelValid ? 1 : 0, fAccXmg, fAccYmg, fAccZmg, fAccelSeq,
		fSimpleOrient, fOrientValid ? 1 : 0, fOrientSeq,
		fAlsValid ? 1 : 0, (unsigned long long)fAlsMilliLux, (long long)fAlsCctMilliK,
		(unsigned long long)fAlsChanMlux[0], fAlsChanValid[0] ? 1 : 0,
		(unsigned long long)fAlsChanMlux[1], fAlsChanValid[1] ? 1 : 0,
		fAlsSeq, gAlsScale, gAlsMinLux, gAlsSource,
		fVsmcSubmitted ? 1 : 0, fAlsNub ? 1 : 0, (unsigned)fSmcMilliLux, (unsigned)fSmcNotifyCount,
		fPowerState, fSuspendCount, fResumeCount);
	IOLockUnlock(fLock);
	if (n < 0) return 0;
	return ((size_t)n >= cap) ? (cap - 1u) : (size_t)n;
}

size_t MbeIshSensor::formatSensors(char *out, size_t cap) {
	if (!fLock || !out || cap < 64) return 0;
	IOLockLock(fLock);
	size_t pos = 0;
	int w = snprintf(out, cap, "Parsed HID Sensors: %u | Active: %u\n", fParsedSensorCount, fActiveSensorCount);
	if (w > 0) pos = ((size_t)w >= cap) ? (cap - 1u) : (size_t)w;

	if (fParsedSensors) {
		for (uint32_t i = 0; i < fParsedSensorCount && pos + 160 < cap; ++i) {
			const mbeish::ParsedHidSensor &s = fParsedSensors[i];
			w = snprintf(out + pos, cap - pos,
			             "  P[%2u] dev=%u rid=%2u usage=0x%04x(%-18s) feat=%3uB in=%3uB\n",
			             i, s.devId, s.reportId, s.usage,
			             mbeish::sensorUsageName(s.usagePage, s.usage),
			             s.featureBytes, s.inputBytes);
			if (w <= 0) break;
			pos += ((size_t)w >= (cap - pos)) ? (cap - pos - 1u) : (size_t)w;
		}
	}
	if (fActiveSensors && fParsedSensors) {
		w = snprintf(out + pos, cap - pos, "Active Sensors:\n");
		if (w > 0) pos += ((size_t)w >= (cap - pos)) ? (cap - pos - 1u) : (size_t)w;
		for (uint32_t i = 0; i < fActiveSensorCount && pos + 200 < cap; ++i) {
			const ActiveSensorEntry &a = fActiveSensors[i];
			const mbeish::ParsedHidSensor &s = fParsedSensors[a.parsedIdx];
			if (s.usage == mbeish::kSensorUsageAccel3D) {
				w = snprintf(out + pos, cap - pos,
				             "  A[%u] dev=%u rid=%u Accel3D name='%s' act=%d int=%u/%ums sens=%llumg cnt=%u st=%u ev=%u xyz=(%d,%d,%d)mg\n",
				             i, s.devId, s.reportId, a.friendlyName, a.activated ? 1 : 0,
				             a.wantIntervalMs, a.minIntervalMs, (unsigned long long)a.wantChangeSensMilli,
				             a.sampleCount, a.lastState, a.lastEvent, a.lastXmg, a.lastYmg, a.lastZmg);
			} else if (s.usage == mbeish::kSensorUsageAls) {
				w = snprintf(out + pos, cap - pos,
				             "  A[%u] dev=%u rid=%u ALS     name='%s' act=%d int=%u/%ums sens=%llumlux cnt=%u st=%u ev=%u mlux=%llu cct=%lldmK\n",
				             i, s.devId, s.reportId, a.friendlyName, a.activated ? 1 : 0,
				             a.wantIntervalMs, a.minIntervalMs, (unsigned long long)a.wantChangeSensMilli,
				             a.sampleCount, a.lastState, a.lastEvent,
				             (unsigned long long)a.lastMilliLux, (long long)a.lastCctMilliK);
			} else {
				w = snprintf(out + pos, cap - pos,
				             "  A[%u] dev=%u rid=%u Orient  name='%s' act=%d minInt=%ums cnt=%u st=%u ev=%u ori=%u\n",
				             i, s.devId, s.reportId, a.friendlyName, a.activated ? 1 : 0, a.minIntervalMs,
				             a.sampleCount, a.lastState, a.lastEvent, a.lastOrient);
			}
			if (w <= 0) break;
			pos += ((size_t)w >= (cap - pos)) ? (cap - pos - 1u) : (size_t)w;
		}
	}
	IOLockUnlock(fLock);
	return pos;
}

size_t MbeIshSensor::formatAccel(char *out, size_t cap) {
	if (!fLock || !out || cap < 32) return 0;
	IOLockLock(fLock);
	int n = snprintf(out, cap, "%d %d %d %u %d %u",
	                 fAccXmg, fAccYmg, fAccZmg, (unsigned)fSimpleOrient,
	                 fAccelValid ? 1 : 0, fAccelSeq);
	IOLockUnlock(fLock);
	if (n < 0) return 0;
	return ((size_t)n >= cap) ? (cap - 1u) : (size_t)n;
}

size_t MbeIshSensor::formatAls(char *out, size_t cap) {
	if (!fLock || !out || cap < 32) return 0;
	IOLockLock(fLock);
	int n = snprintf(out, cap, "%llu %lld %llu %llu %d %u",
	                 (unsigned long long)fAlsMilliLux, (long long)fAlsCctMilliK,
	                 (unsigned long long)fAlsChanMlux[0], (unsigned long long)fAlsChanMlux[1],
	                 fAlsValid ? 1 : 0, fAlsSeq);
	IOLockUnlock(fLock);
	if (n < 0) return 0;
	return ((size_t)n >= cap) ? (cap - 1u) : (size_t)n;
}

size_t MbeIshSensor::formatClients(char *out, size_t cap) {
	if (!fLock || !out || cap < 64) return 0;
	IOLockLock(fLock);
	size_t pos = 0;
	int w = snprintf(out, cap, "ISH Firmware Clients: %u\n", fClientCount);
	if (w > 0) pos = ((size_t)w >= cap) ? (cap - 1u) : (size_t)w;
	for (uint32_t i = 0; i < fClientCount && pos + 96 < cap; ++i) {
		const FwClientRecord &c = fClients[i];
		char gstr[40];
		mbeish::formatGuid(c.props.protocol_name, gstr);
		const bool isHid = mbeish::guidEqual(c.props.protocol_name, mbeish::kHidClientGuid);
		w = snprintf(out + pos, cap - pos,
		             "[%2u] id=%2u guid={%s} ver=%u maxMsg=%u%s\n",
		             i, c.clientId, gstr, c.props.protocol_version,
		             c.props.max_msg_length, isHid ? "  <-- HID_SENSOR_HUB" : "");
		if (w <= 0) break;
		pos += ((size_t)w >= (cap - pos)) ? (cap - pos - 1u) : (size_t)w;
	}
	IOLockUnlock(fLock);
	return pos;
}

size_t MbeIshSensor::formatHid(char *out, size_t cap) {
	if (!fLock || !out || cap < 64) return 0;
	IOLockLock(fLock);
	size_t pos = 0;
	int w = snprintf(out, cap, "ISHTP-HID Devices: %u (connected=%d fwId=%u)\n",
	                 fHidDevCount, fHidConnected ? 1 : 0, fHidFwId);
	if (w > 0) pos = ((size_t)w >= cap) ? (cap - 1u) : (size_t)w;
	if (fHidDevs) {
		for (uint32_t i = 0; i < fHidDevCount && pos + 128 < cap; ++i) {
			const HidDeviceRecord &d = fHidDevs[i];
			w = snprintf(out + pos, cap - pos,
			             "[%u] dev_id=%u class=0x%02x vid=0x%04x pid=0x%04x hidDesc=%uB rdesc=%uB inReps=%u\n",
			             i, d.info.dev_id, d.info.dev_class, d.info.vid, d.info.pid,
			             d.hidDescLen, d.reportDescLen, d.inputReportCount);
			if (w <= 0) break;
			pos += ((size_t)w >= (cap - pos)) ? (cap - pos - 1u) : (size_t)w;
		}
	}
	IOLockUnlock(fLock);
	return pos;
}

size_t MbeIshSensor::formatRdesc(char *out, size_t cap) {
	if (!fLock || !out || cap < 64) return 0;
	static constexpr char kHex[] = "0123456789abcdef";
	IOLockLock(fLock);
	size_t pos = 0;
	if (!fHidDevs || fHidDevCount == 0) {
		int w = snprintf(out, cap, "No HID report descriptors.\n");
		IOLockUnlock(fLock);
		return (w > 0) ? (size_t)w : 0;
	}
	for (uint32_t i = 0; i < fHidDevCount && pos + 64 < cap; ++i) {
		const HidDeviceRecord &d = fHidDevs[i];
		int w = snprintf(out + pos, cap - pos,
		                 "--- dev[%u] dev_id=%u vid=%04x pid=%04x rdesc_len=%u ---\n",
		                 i, d.info.dev_id, d.info.vid, d.info.pid, d.reportDescLen);
		if (w <= 0) break;
		pos += ((size_t)w >= (cap - pos)) ? (cap - pos - 1u) : (size_t)w;
		if (d.reportDesc && d.reportDescLen > 0) {
			for (uint16_t b = 0; b < d.reportDescLen && pos + 4 < cap; ++b) {
				const uint8_t v = d.reportDesc[b];
				out[pos++] = kHex[(v >> 4) & 0xFu];
				out[pos++] = kHex[v & 0xFu];
				out[pos++] = ((b & 15u) == 15u || b + 1u == d.reportDescLen) ? '\n' : ' ';
			}
		}
	}
	out[pos] = '\0';
	IOLockUnlock(fLock);
	return pos;
}

size_t MbeIshSensor::formatTrace(char *out, size_t cap) {
	if (!fLock || !out || cap < 64) return 0;
	IOLockLock(fLock);
	size_t pos = 0;
	const uint32_t avail = (fTraceTotal < kTraceRingSize) ? fTraceTotal : (uint32_t)kTraceRingSize;
	const uint32_t start = (fTraceTotal < kTraceRingSize) ? 0u : fTraceHead;
	int w = snprintf(out, cap, "Trace events: %u (showing last %u)\n", fTraceTotal, avail);
	if (w > 0) pos = ((size_t)w >= cap) ? (cap - 1u) : (size_t)w;
	if (fTraceBuf) {
		for (uint32_t i = 0; i < avail && pos + kTraceLineLen + 2 < cap; ++i) {
			const uint32_t idx = (start + i) % kTraceRingSize;
			const char *line = fTraceBuf + (size_t)idx * kTraceLineLen;
			w = snprintf(out + pos, cap - pos, "%s\n", line);
			if (w <= 0) break;
			pos += ((size_t)w >= (cap - pos)) ? (cap - pos - 1u) : (size_t)w;
		}
	}
	IOLockUnlock(fLock);
	return pos;
}

void MbeIshSensor::triggerReprobe() {
	if (fWL) (void)fWL->runAction(&MbeIshSensor::reprobeAction, this);
}

void MbeIshSensor::triggerPoll() {
	if (fWL) (void)fWL->runAction(&MbeIshSensor::pollSensorsAction, this);
}

void MbeIshSensor::refreshAlsConfig() {
	if (!fLock) return;
	IOLockLock(fLock);
	selectBestAlsLocked();
	IOLockUnlock(fLock);
	flushPendingSmcInterruptUnlocked();
}

namespace {

static int sysctlEmitString(struct sysctl_req *req, size_t (MbeIshSensor::*fn)(char *, size_t), size_t bufSz) {
	MbeIshSensor *inst = gIshInst;
	if (!inst) return ENOENT;
	char *buf = (char *)IOMalloc(bufSz);
	if (!buf) return ENOMEM;
	const size_t len = (inst->*fn)(buf, bufSz);
	const int err = SYSCTL_OUT(req, buf, len + 1u);
	IOFree(buf, bufSz);
	return err;
}

static int sysctlInfoHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
	return sysctlEmitString(req, &MbeIshSensor::formatInfo, 2048u);
}
static int sysctlSensorsHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
	return sysctlEmitString(req, &MbeIshSensor::formatSensors, 4096u);
}
static int sysctlAccelHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
	char buf[96] = "0 0 0 0 0 0";
	if (gIshInst) gIshInst->formatAccel(buf, sizeof(buf));
	return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}
static int sysctlAlsHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
	char buf[128] = "0 0 0 0 0 0";
	if (gIshInst) gIshInst->formatAls(buf, sizeof(buf));
	return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}
static int sysctlClientsHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
	return sysctlEmitString(req, &MbeIshSensor::formatClients, 4096u);
}
static int sysctlHidHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
	return sysctlEmitString(req, &MbeIshSensor::formatHid, 2048u);
}
static int sysctlRdescHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
	return sysctlEmitString(req, &MbeIshSensor::formatRdesc, kSysctlScratchSize);
}
static int sysctlTraceHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
	return sysctlEmitString(req, &MbeIshSensor::formatTrace, 8192u);
}

static int sysctlReprobeHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
	int val = 0;
	const int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
	if (!err && req->newptr && val != 0 && gIshInst) gIshInst->triggerReprobe();
	return err;
}
static int sysctlPollHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
	int val = 0;
	const int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
	if (!err && req->newptr && val != 0 && gIshInst) gIshInst->triggerPoll();
	return err;
}
static int sysctlAlsScaleHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
	int val = gAlsScale;
	const int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
	if (err || !req->newptr) return err;
	if (val < 1 || val > 100) return EINVAL;
	gAlsScale = val;
	if (gIshInst) gIshInst->refreshAlsConfig();
	return 0;
}
static int sysctlAlsMinLuxHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
	int val = gAlsMinLux;
	const int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
	if (err || !req->newptr) return err;
	if (val < 0 || val > 100) return EINVAL;
	gAlsMinLux = val;
	if (gIshInst) gIshInst->refreshAlsConfig();
	return 0;
}
static int sysctlAlsSourceHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
	int val = gAlsSource;
	const int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
	if (err || !req->newptr) return err;
	if (val < 0 || val > 2) return EINVAL;
	gAlsSource = val;
	if (gIshInst) gIshInst->refreshAlsConfig();
	return 0;
}

SYSCTL_NODE(_debug, OID_AUTO, mbeish, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "MateBook E 2023 Intel ISH");
SYSCTL_PROC(_debug_mbeish, OID_AUTO, info, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlInfoHandler, "A", "ISH driver summary");
SYSCTL_PROC(_debug_mbeish, OID_AUTO, sensors, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlSensorsHandler, "A", "Parsed & active HID sensors");
SYSCTL_PROC(_debug_mbeish, OID_AUTO, accel, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlAccelHandler, "A", "x_mg y_mg z_mg orient valid seq");
SYSCTL_PROC(_debug_mbeish, OID_AUTO, als, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlAlsHandler, "A", "mlux cct_mK ch0_mlux ch1_mlux valid seq");
SYSCTL_PROC(_debug_mbeish, OID_AUTO, clients, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlClientsHandler, "A", "Enumerated ISH firmware clients");
SYSCTL_PROC(_debug_mbeish, OID_AUTO, hid, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlHidHandler, "A", "Enumerated ISHTP-HID devices");
SYSCTL_PROC(_debug_mbeish, OID_AUTO, rdesc, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlRdescHandler, "A", "Raw HID Report Descriptors (hex)");
SYSCTL_PROC(_debug_mbeish, OID_AUTO, trace, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlTraceHandler, "A", "Recent ISH trace ring");
SYSCTL_PROC(_debug_mbeish, OID_AUTO, reprobe, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlReprobeHandler, "I", "Write 1 to re-run ISH handshake");
SYSCTL_PROC(_debug_mbeish, OID_AUTO, poll, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, sysctlPollHandler, "I", "Write 1 to request GET_INPUT_REPORT refresh");
SYSCTL_PROC(_debug_mbeish, OID_AUTO, als_scale, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, sysctlAlsScaleHandler, "I", "VirtualSMC ALS lux multiplier (1..100, default 1)");
SYSCTL_PROC(_debug_mbeish, OID_AUTO, als_min_lux, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, sysctlAlsMinLuxHandler, "I", "Minimum lux reported to VirtualSMC ALV0 (0..100, default 2)");
SYSCTL_PROC(_debug_mbeish, OID_AUTO, als_source, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, sysctlAlsSourceHandler, "I", "ALS source channel (0=auto, 1=RID4, 2=RID5)");

} // namespace

// ---- IOService Lifecycle ----
bool MbeIshSensor::start(IOService *provider) {
	int dummy = 0;
	if (PE_parse_boot_argn("-mbeishoff", &dummy, sizeof(dummy))) {
		ISHLOG("disabled via -mbeishoff boot-arg");
		return false;
	}
	if (PE_parse_boot_argn("-mbeishdbg", &dummy, sizeof(dummy))) fDebugLog = true;
	if (PE_parse_boot_argn("-mbeish-ro", &dummy, sizeof(dummy))) fReadOnly = true;
	if (PE_parse_boot_argn("-mbeish-no-vsmc", &dummy, sizeof(dummy))) fNoVsmc = true;
	if (PE_parse_boot_argn("-mbeish-all-sensors", &dummy, sizeof(dummy))) fAllSensors = true;

	if (!IOService::start(provider)) return false;

	fPCI = OSDynamicCast(IOPCIDevice, provider);
	if (!fPCI) return false;
	if (!fPCI->open(this)) {
		fPCI = nullptr;
		return false;
	}

	fLock           = IOLockAlloc();
	fTxQueue        = (IpcTxSlot *)IOMalloc(sizeof(IpcTxSlot) * kTxQueueDepth);
	fHidTxQueue     = (HidTxSlot *)IOMalloc(sizeof(HidTxSlot) * kHidTxQueueDepth);
	fHidRxBuf       = (uint8_t *)IOMalloc(kHidRxBufSize);
	fHidDevs        = (HidDeviceRecord *)IOMalloc(sizeof(HidDeviceRecord) * kMaxHidDevices);
	fParsedSensors  = (mbeish::ParsedHidSensor *)IOMalloc(sizeof(mbeish::ParsedHidSensor) * mbeish::kMaxParsedSensors);
	fActiveSensors  = (ActiveSensorEntry *)IOMalloc(sizeof(ActiveSensorEntry) * kMaxActiveSensors);
	fSetFeatScratch = (uint8_t *)IOMalloc(kHidTxMaxMsgSize);
	fTraceBuf       = (char *)IOMalloc(kTraceRingSize * kTraceLineLen);

	if (!fLock || !fTxQueue || !fHidTxQueue || !fHidRxBuf || !fHidDevs ||
	    !fParsedSensors || !fActiveSensors || !fSetFeatScratch || !fTraceBuf) {
		ISHLOG("memory allocation failed");
		stop(provider);
		return false;
	}
	memset(fTxQueue, 0, sizeof(IpcTxSlot) * kTxQueueDepth);
	memset(fHidTxQueue, 0, sizeof(HidTxSlot) * kHidTxQueueDepth);
	memset(fHidDevs, 0, sizeof(HidDeviceRecord) * kMaxHidDevices);
	memset(fParsedSensors, 0, sizeof(mbeish::ParsedHidSensor) * mbeish::kMaxParsedSensors);
	memset(fActiveSensors, 0, sizeof(ActiveSensorEntry) * kMaxActiveSensors);
	memset(fTraceBuf, 0, kTraceRingSize * kTraceLineLen);

	if (OSObject *prop = fPCI->copyProperty("acpi-device")) {
		fAcpiCtrl = OSDynamicCast(IOACPIPlatformDevice, prop);
		if (!fAcpiCtrl) prop->release();
	}

	IOLockLock(fLock);
	pciWakeD0Locked();
	IOLockUnlock(fLock);

	fMMIO = fPCI->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
	if (!fMMIO || fMMIO->getLength() < mbeish::kRegMinMapSize) {
		ISHLOG("failed to map BAR0");
		stop(provider);
		return false;
	}
	fBar0Phys = fMMIO->getPhysicalAddress();
	fBar0Len  = fMMIO->getLength();
	fRegs     = (volatile uint8_t *)fMMIO->getVirtualAddress();

	IOLockLock(fLock);
	snapshotInitialRegsLocked();
	traceLocked("BAR0 mapped phys=0x%llx len=0x%llx fwsts=0x%08x",
	            (unsigned long long)fBar0Phys, (unsigned long long)fBar0Len, fInitFwSts);
	IOLockUnlock(fLock);

	fWL = IOWorkLoop::workLoop();
	if (!fWL) {
		stop(provider);
		return false;
	}

	int msiIdx = -1, legacyIdx = -1;
	for (int idx = 0; idx < 8; ++idx) {
		int intType = 0;
		if (fPCI->getInterruptType(idx, &intType) != kIOReturnSuccess) break;
		if ((intType & kIOInterruptTypePCIMessaged) != 0) { if (msiIdx < 0) msiIdx = idx; }
		else                                             { if (legacyIdx < 0) legacyIdx = idx; }
	}

	if (msiIdx >= 0) {
		fIrqIndex = msiIdx;
		fIrqIsMsi = true;
		fIrq = IOInterruptEventSource::interruptEventSource(this, &MbeIshSensor::onInterrupt, fPCI, msiIdx);
	} else if (legacyIdx >= 0) {
		fIrqIndex = legacyIdx;
		fIrqIsMsi = false;
		fIrq = IOFilterInterruptEventSource::filterInterruptEventSource(
			this, &MbeIshSensor::onInterrupt, &MbeIshSensor::onInterruptFilter, fPCI, legacyIdx);
	}

	if (fIrq) {
		if (fWL->addEventSource(fIrq) == kIOReturnSuccess) {
			if (!fReadOnly) fIrq->enable();
		} else {
			OSSafeReleaseNULL(fIrq);
		}
	}

	fTimer = IOTimerEventSource::timerEventSource(this, &MbeIshSensor::onTimer);
	if (!fTimer || fWL->addEventSource(fTimer) != kIOReturnSuccess) {
		stop(provider);
		return false;
	}

	PMinit();
	provider->joinPMtree(this);
	registerPowerDriver(this, kPowerStates, 2);

	// Register VirtualSMC 1.3.9 native ALS keys early during boot before VirtualSMC locks keys
	registerVsmcAls();

	gIshInst = this;
	sysctl_register_oid(&sysctl__debug_mbeish);
	sysctl_register_oid(&sysctl__debug_mbeish_info);
	sysctl_register_oid(&sysctl__debug_mbeish_sensors);
	sysctl_register_oid(&sysctl__debug_mbeish_accel);
	sysctl_register_oid(&sysctl__debug_mbeish_als);
	sysctl_register_oid(&sysctl__debug_mbeish_clients);
	sysctl_register_oid(&sysctl__debug_mbeish_hid);
	sysctl_register_oid(&sysctl__debug_mbeish_rdesc);
	sysctl_register_oid(&sysctl__debug_mbeish_trace);
	sysctl_register_oid(&sysctl__debug_mbeish_reprobe);
	sysctl_register_oid(&sysctl__debug_mbeish_poll);
	sysctl_register_oid(&sysctl__debug_mbeish_als_scale);
	sysctl_register_oid(&sysctl__debug_mbeish_als_min_lux);
	sysctl_register_oid(&sysctl__debug_mbeish_als_source);

	setProperty("MbeIshVersion", kDriverVersion);
	IOLockLock(fLock);
	publishDiagPropertyLocked();
	IOLockUnlock(fLock);

	registerService();
	ISHLOG("started %s (id=0x%08x bar0=0x%llx irq=%d/%s vsmc=%d)",
	       kDriverVersion, fPciId, (unsigned long long)fBar0Phys,
	       fIrqIndex, fIrqIsMsi ? "MSI" : "INTx", fVsmcSubmitted ? 1 : 0);

	fTimer->setTimeoutMS(200);
	return true;
}

IOReturn MbeIshSensor::setPowerState(unsigned long powerStateOrdinal, IOService *) {
	if (fStopping || !fLock) return kIOPMAckImplied;
	if (powerStateOrdinal == fPowerState) return kIOPMAckImplied;

	if (powerStateOrdinal == 0) {
		fSleeping = true;
		if (fWL) (void)fWL->runAction(&MbeIshSensor::suspendSourcesAction, this);

		IOLockLock(fLock);
		if (fRegs && !fReadOnly) {
			// Pause active sensors cleanly (NoEvents + D3) before sleep
			if (fHidConnected && fActiveSensors && fParsedSensors) {
				for (uint32_t i = 0; i < fActiveSensorCount; ++i) {
					ActiveSensorEntry &a = fActiveSensors[i];
					if (!a.haveFeatCopy) continue;
					const mbeish::ParsedHidSensor &s = fParsedSensors[a.parsedIdx];
					if (mbeish::patchSensorFeatureReport(s, a.featBuf, a.featLen, false, 0)) {
						sendHidSetFeatureLocked(s.devId, a.featBuf, a.featLen);
					}
				}
				drainHidTxQueueLocked();
				drainTxQueueLocked();
				for (int i = 0; i < 4 && fTxCount > 0; ++i) {
					IOLockUnlock(fLock);
					IOSleep(5);
					IOLockLock(fLock);
					drainTxQueueLocked();
				}
			}
			if (fHbmReady) {
				fSuspendAcked = false;
				sendSysStateStatusLocked(true);
				for (int i = 0; i < 5 && !fSuspendAcked; ++i) {
					IOLockUnlock(fLock);
					IOSleep(5);
					IOLockLock(fLock);
					if (fRegs) {
						const uint32_t drbl = rd(mbeish::kRegIsh2HostDrbl);
						if (mbeish::drblIsBusy(drbl)) {
							wr(mbeish::kRegIsh2HostDrbl, 0u);
							(void)rd(mbeish::kRegFwSts);
							if (mbeish::drblProtocol(drbl) == mbeish::kIpcProtoMng &&
							    mbeish::drblMngCmd(drbl) == mbeish::kMngRxCmplIndication) {
								fSuspendAcked = true;
							}
						}
					}
				}
			}
			ishDisableIrqMaskLocked();
			wr(mbeish::kRegIshRmp2, 0u);
			(void)rd(mbeish::kRegFwSts);
			for (int i = 0; i < 10 && (rd(mbeish::kRegFwSts) & mbeish::kFwStsInDmaMask) != 0; ++i) {
				IOLockUnlock(fLock);
				IOSleep(5);
				IOLockLock(fLock);
			}
		}
		fPowerState = 0;
		fSuspendCount++;
		traceLocked("suspended (count=%u ack=%d)", fSuspendCount, fSuspendAcked ? 1 : 0);
		IOLockUnlock(fLock);
		ISHLOG("suspended (count=%u)", fSuspendCount);
	} else {
		IOLockLock(fLock);
		pciWakeD0Locked();
		fPowerState = 1;
		fResumeCount++;
		fSleeping = false;
		fLastSmcNotifiedMlux = 0xFFFFFFFFu;
		fLastSmcNotifyMs = 0;
		fState = kStateIdle;
		traceLocked("resumed (count=%u fwsts=0x%08x)", fResumeCount, fRegs ? rd(mbeish::kRegFwSts) : 0);
		IOLockUnlock(fLock);

		if (fWL) (void)fWL->runAction(&MbeIshSensor::resumeSourcesAction, this);
		ISHLOG("resumed (count=%u)", fResumeCount);
	}

	return kIOPMAckImplied;
}

void MbeIshSensor::stop(IOService *provider) {
	fStopping = true;

	if (gIshInst == this) {
		sysctl_unregister_oid(&sysctl__debug_mbeish_als_source);
		sysctl_unregister_oid(&sysctl__debug_mbeish_als_min_lux);
		sysctl_unregister_oid(&sysctl__debug_mbeish_als_scale);
		sysctl_unregister_oid(&sysctl__debug_mbeish_poll);
		sysctl_unregister_oid(&sysctl__debug_mbeish_reprobe);
		sysctl_unregister_oid(&sysctl__debug_mbeish_trace);
		sysctl_unregister_oid(&sysctl__debug_mbeish_rdesc);
		sysctl_unregister_oid(&sysctl__debug_mbeish_hid);
		sysctl_unregister_oid(&sysctl__debug_mbeish_clients);
		sysctl_unregister_oid(&sysctl__debug_mbeish_als);
		sysctl_unregister_oid(&sysctl__debug_mbeish_accel);
		sysctl_unregister_oid(&sysctl__debug_mbeish_sensors);
		sysctl_unregister_oid(&sysctl__debug_mbeish_info);
		sysctl_unregister_oid(&sysctl__debug_mbeish);
		gIshInst = nullptr;
	}

	if (fVsmcNotifier) {
		fVsmcNotifier->remove();
		fVsmcNotifier = nullptr;
	}
	if (fAlsNub) {
		fAlsNub->detach(this);
		OSSafeReleaseNULL(fAlsNub);
	}

	if (fWL) {
		(void)fWL->runAction(&MbeIshSensor::suspendSourcesAction, this);
		if (fIrq)   fWL->removeEventSource(fIrq);
		if (fTimer) fWL->removeEventSource(fTimer);
	}
	OSSafeReleaseNULL(fIrq);
	OSSafeReleaseNULL(fTimer);
	OSSafeReleaseNULL(fWL);

	PMstop();

	if (fLock) {
		IOLockLock(fLock);
		if (fRegs && !fReadOnly && !fSleeping) {
			ishDisableIrqMaskLocked();
			wr(mbeish::kRegIshRmp2, 0u);
			(void)rd(mbeish::kRegFwSts);
		}
		freeHidDescriptorsLocked();
		IOLockUnlock(fLock);
		IOLockFree(fLock);
		fLock = nullptr;
	}

	if (fTraceBuf)       { IOFree(fTraceBuf, kTraceRingSize * kTraceLineLen); fTraceBuf = nullptr; }
	if (fSetFeatScratch) { IOFree(fSetFeatScratch, kHidTxMaxMsgSize); fSetFeatScratch = nullptr; }
	if (fActiveSensors)  { IOFree(fActiveSensors, sizeof(ActiveSensorEntry) * kMaxActiveSensors); fActiveSensors = nullptr; }
	if (fParsedSensors)  { IOFree(fParsedSensors, sizeof(mbeish::ParsedHidSensor) * mbeish::kMaxParsedSensors); fParsedSensors = nullptr; }
	if (fHidDevs)        { IOFree(fHidDevs, sizeof(HidDeviceRecord) * kMaxHidDevices); fHidDevs = nullptr; }
	if (fHidRxBuf)       { IOFree(fHidRxBuf, kHidRxBufSize); fHidRxBuf = nullptr; }
	if (fHidTxQueue)     { IOFree(fHidTxQueue, sizeof(HidTxSlot) * kHidTxQueueDepth); fHidTxQueue = nullptr; }
	if (fTxQueue)        { IOFree(fTxQueue, sizeof(IpcTxSlot) * kTxQueueDepth); fTxQueue = nullptr; }

	OSSafeReleaseNULL(fMMIO);
	OSSafeReleaseNULL(fAcpiCtrl);
	fRegs = nullptr;

	if (fPCI) {
		fPCI->close(this);
		fPCI = nullptr;
	}

	IOService::stop(provider);
}

extern "C" {
kern_return_t MbeIshSensor_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t MbeIshSensor_stop(kmod_info_t *, void *)  { return KERN_SUCCESS; }
}
