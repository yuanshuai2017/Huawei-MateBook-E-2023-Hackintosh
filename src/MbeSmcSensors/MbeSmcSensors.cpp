// SPDX-License-Identifier: MIT
// MbeSmcSensors.cpp — Pure IOKit + VirtualSMC 1.3.9 Hardware Sensor, Wingtech EC Telemetry,
// and Intel DPTF Watchdog (IETM.IMOK) Driver for Huawei MateBook E 2023 (DRR-WXX, i7-1260U).
//
// Zero Lilu hooks, zero trampoline pool usage.
// Combines:
//   1. Intel i7-1260U Package/Core MSR temperatures (0x1A2, 0x1B1, 0x19C) & RAPL power
//      (0x606, 0x611, 0x639, 0x641) -> TC0P/TC0D/TC0E/TC0F/TC0C, PCPT/PCPC/PCPG.
//   2. Wingtech EC ACPI telemetry via \_SB.WMI1.WMAA(0, 0, {mfid, sfid, idx, 0}):
//      - \GFNS(0)      -> real Fan RPM (FNum=1, F0Ac/F0Mn/F0Mx=6500/F0ID)
//      - \GTMP(idx)    -> 9 onboard thermal sensors (TCPU, DDRN, TCGN, TSSD, ABNT, TCPV, TCNC, TTC1/2)
//      - \GBAI(idx)    -> main battery telemetry (DCAP, FULC, RCAP, RSOC, PVOL, BANT, CYCC, SOHA, CEL1..3)
//      - \GADI(1)      -> real adapter wattage (WTEC.ACPW)
//      - \GFNM/\SFNM   -> EC fan/performance mode (WTEC.FWMD)
//   3. User-controlled 3-tier Power & Thermal Policy (debug.mbesmc.power_mode, default 0):
//      - Mode 0 (Default / Quiet <=10W): No IMOK timer (zero idle wakeups), EC native 7-10W limit + MCHBAR 10W/15W.
//      - Mode 1 (Balanced 15W, dual-display smooth): 30s IETM.IMOK(1) heartbeat + MCHBAR PL1=15W / PL2=22W (thermal guardrail >=82C -> 12W).
//      - Mode 2 (Performance 25W, burst/compile): 30s IETM.IMOK(1) heartbeat + MCHBAR PL1=25W / PL2=29W (thermal guardrail >=85C or TCPU>=68C -> 18W).
//      - Automatically pauses heartbeat on system sleep and re-arms 3s after wake (if mode 1/2).
//      - Kill switches: -mbesmcoff (disable kext), -mbesmc-no-imok (lock mode 0).

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSObject.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "MbeVsmcApi.h"

#define SMCLOG(fmt, ...) IOLog("MbeSmcSensors: " fmt "\n", ##__VA_ARGS__)

namespace {

constexpr const char *kDriverVersion = "0.2.2";
constexpr uint32_t    kImokWakeDelaySec    = 3;
constexpr uint32_t    kImokPeriodSec       = 30;
constexpr uint32_t    kPowerModeQuiet      = 0; // <=10W default, no IMOK heartbeat
constexpr uint32_t    kPowerModeBalanced   = 1; // 15W PL1 / 22W PL2 + IMOK + thermal guardrail
constexpr uint32_t    kPowerModePerf       = 2; // 25W PL1 / 29W PL2 + IMOK + thermal guardrail

// Intel MSR addresses (all verified safe on Alder Lake-U i7-1260U)
constexpr uint32_t kMsrPerfStatus         = 0x198;
constexpr uint32_t kMsrIa32ThermStatus    = 0x19C;
constexpr uint32_t kMsrTemperatureTarget  = 0x1A2;
constexpr uint32_t kMsrIa32PkgThermStatus = 0x1B1;
constexpr uint32_t kMsrPowerCtl           = 0x1FC;
constexpr uint32_t kMsrPkgC3Res           = 0x3F8;
constexpr uint32_t kMsrPkgC6Res           = 0x3F9;
constexpr uint32_t kMsrPkgC7Res           = 0x3FA;
constexpr uint32_t kMsrRaplPowerUnit      = 0x606;
constexpr uint32_t kMsrPkgC3Irtl          = 0x60A;
constexpr uint32_t kMsrPkgC6Irtl          = 0x60B;
constexpr uint32_t kMsrPkgC2Res           = 0x60D;
constexpr uint32_t kMsrPkgPowerLimit      = 0x610;
constexpr uint32_t kMsrPkgEnergyStatus    = 0x611;
constexpr uint32_t kMsrPkgC8Res           = 0x630;
constexpr uint32_t kMsrPkgC9Res           = 0x631;
constexpr uint32_t kMsrPkgC10Res          = 0x632;
constexpr uint32_t kMsrPkgC8Irtl          = 0x633;
constexpr uint32_t kMsrPkgC10Irtl         = 0x635;
constexpr uint32_t kMsrPp0EnergyStatus    = 0x639;
constexpr uint32_t kMsrPp1EnergyStatus    = 0x641;
constexpr uint32_t kMsrCorePerfLimit      = 0x64F;
constexpr uint32_t kMsrGtPerfLimit        = 0x6B0;
constexpr uint32_t kMsrHwpRequest         = 0x774;
constexpr uint64_t kAdlPwrmBasePhys       = 0xFE000000ULL;

// SMC data types
constexpr SMC_KEY_TYPE kTypeSp78 = vsmcMakeId('s', 'p', '7', '8');
constexpr SMC_KEY_TYPE kTypeFlt  = vsmcMakeId('f', 'l', 't', ' ');
constexpr SMC_KEY_TYPE kTypeFpe2 = vsmcMakeId('f', 'p', 'e', '2');
constexpr SMC_KEY_TYPE kTypeUi8  = vsmcMakeId('u', 'i', '8', ' ');
constexpr SMC_KEY_TYPE kTypeFds  = vsmcMakeId('{', 'f', 'd', 's');

inline uint64_t rdmsr64Safe(uint32_t msr) {
	uint32_t lo = 0, hi = 0;
	__asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
	return (static_cast<uint64_t>(hi) << 32) | lo;
}

inline uint64_t nowUptimeUs() {
	uint64_t abstime = mach_absolute_time();
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(abstime, &ns);
	return ns / 1000ULL;
}

// Pure-integer conversion of (num / den) to IEEE-754 single-precision float bits (zero FPU/SSE).
static uint32_t rationalToIeee754Bits(int64_t num, uint64_t den) {
	if (num == 0 || den == 0) return 0;
	uint32_t sign = 0;
	uint64_t a = 0;
	if (num < 0) {
		sign = 0x80000000U;
		a = static_cast<uint64_t>(-num);
	} else {
		a = static_cast<uint64_t>(num);
	}
	int exp = 0;
	uint64_t n = a;
	uint64_t d = den;
	while (n >= (d << 1)) {
		if (d <= (UINT64_MAX >> 1)) d <<= 1;
		else n >>= 1;
		exp++;
		if (exp > 127) return sign | 0x7F800000U;
	}
	while (n < d) {
		if (n <= (UINT64_MAX >> 1)) n <<= 1;
		else d >>= 1;
		exp--;
		if (exp < -126) return 0;
	}
	uint32_t mant = 0;
	for (int bit = 23; bit >= 0; --bit) {
		if (n >= d) {
			mant |= (1U << bit);
			n -= d;
		}
		n <<= 1;
	}
	if (n >= d) {
		mant++;
		if (mant >= (1U << 24)) {
			mant >>= 1;
			exp++;
		}
	}
	const uint32_t biased = static_cast<uint32_t>(exp + 127);
	return sign | ((biased & 0xFFU) << 23) | (mant & 0x7FFFFFU);
}

inline void writeSp78(SMC_DATA *dst, int32_t tempC_x256) {
	if (tempC_x256 < -32768) tempC_x256 = -32768;
	if (tempC_x256 > 32767) tempC_x256 = 32767;
	const uint16_t raw = static_cast<uint16_t>(static_cast<int16_t>(tempC_x256));
	dst[0] = static_cast<uint8_t>((raw >> 8) & 0xFFU);
	dst[1] = static_cast<uint8_t>(raw & 0xFFU);
}

inline void writeFpe2(SMC_DATA *dst, uint32_t rpm) {
	if (rpm > 16383U) rpm = 16383U;
	const uint16_t raw = static_cast<uint16_t>(rpm << 2);
	dst[0] = static_cast<uint8_t>((raw >> 8) & 0xFFU);
	dst[1] = static_cast<uint8_t>(raw & 0xFFU);
}

inline void writeFltMilli(SMC_DATA *dst, int64_t milliVal) {
	const uint32_t bits = rationalToIeee754Bits(milliVal, 1000ULL);
	dst[0] = static_cast<uint8_t>(bits & 0xFFU);
	dst[1] = static_cast<uint8_t>((bits >> 8) & 0xFFU);
	dst[2] = static_cast<uint8_t>((bits >> 16) & 0xFFU);
	dst[3] = static_cast<uint8_t>((bits >> 24) & 0xFFU);
}

static bool readMmio32(uint64_t phys, uint32_t &out) {
	out = 0xFFFFFFFFU;
	const uint64_t page = phys & ~0xFFFULL;
	const uint32_t off  = static_cast<uint32_t>(phys & 0xFFFULL);
	if (off > 0xFFCU) return false;
	IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
	    static_cast<IOPhysicalAddress>(page), 4096, kIODirectionIn);
	if (!md) return false;
	IOMemoryMap *map = md->map(kIOMapInhibitCache);
	bool ok = false;
	if (map) {
		volatile uint32_t *ptr = reinterpret_cast<volatile uint32_t *>(
		    static_cast<uintptr_t>(map->getVirtualAddress()) + off);
		out = *ptr;
		map->release();
		ok = true;
	}
	md->release();
	return ok;
}

static bool writeMmio32(uint64_t phys, uint32_t val) {
	const uint64_t page = phys & ~0xFFFULL;
	const uint32_t off  = static_cast<uint32_t>(phys & 0xFFFULL);
	if (off > 0xFFCU) return false;
	IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
	    static_cast<IOPhysicalAddress>(page), 4096, kIODirectionInOut);
	if (!md) return false;
	IOMemoryMap *map = md->map(kIOMapInhibitCache);
	bool ok = false;
	if (map) {
		volatile uint32_t *ptr = reinterpret_cast<volatile uint32_t *>(
		    static_cast<uintptr_t>(map->getVirtualAddress()) + off);
		*ptr = val;
		(void)*ptr; // posting flush
		map->release();
		ok = true;
	}
	md->release();
	return ok;
}

struct RaplTracker {
	uint32_t msr = 0;
	uint32_t lastCounter = 0;
	uint64_t lastUs = 0;
	int32_t  cachedMw = 0;
	bool     valid = false;
};

struct EcSnapshot {
	bool     valid = false;
	bool     wtecFound = false;
	uint64_t updatedUs = 0;
	uint32_t refreshCount = 0;

	// Diagnostic probe of ACPI & direct physical read
	IOReturn gfnsKr = kIOReturnNotReady;
	IOReturn gtmpKr = kIOReturnNotReady;
	IOReturn gbaiKr = kIOReturnNotReady;
	uint32_t phys1800 = 0xFFFFFFFFU;
	uint32_t phys0434 = 0xFFFFFFFFU;

	// Power-limit diagnostics (MSR 0x610, MCHBAR + 0x58E0/0x5998..0x59D0, PERF_LIMIT_REASONS, EC FWMD/GRPL/GADI)
	uint64_t mchbarPhys = 0;
	uint64_t mmio58E0 = 0;
	uint64_t mmioSku = 0;
	uint64_t mmioRapl = 0;
	uint64_t mmio59A8 = 0;
	uint64_t mmio59B0 = 0;
	uint64_t mmio59C0 = 0;
	uint64_t mmio59D0 = 0;
	uint64_t msrRapl = 0;
	uint64_t msrCoreLim = 0;
	uint64_t msrGtLim = 0;
	uint64_t msrTherm = 0;
	uint64_t msrPkgTherm = 0;
	uint64_t msrPowerCtl = 0;
	uint64_t msrHwpReq = 0;
	uint64_t msrPerfSts = 0;
	uint8_t  ecFwmd = 0xFFU;
	uint8_t  ecChmd = 0xFFU;
	uint8_t  ecScpt = 0xFFU;
	uint8_t  ecStpt = 0xFFU;
	uint8_t  ecGrpl0 = 0xFFU;
	uint8_t  ecGrpl1 = 0xFFU;
	uint16_t ecAcpw = 0;
	uint8_t  ecOkts = 0xFFU;
	uint8_t  ecKbce = 0xFFU;
	int32_t  imokState = 0;
	uint32_t imokCount = 0;
	uint32_t ecGcplRaw = 0;

	// Fan (\GFNS)
	uint16_t fanRpm = 0;

	// Thermal sensors (\GTMP, deg C)
	int16_t tCpu = 0;   // idx 0  WTEC.TCPU
	int16_t tDdr = 0;   // idx 5  WTEC.DDRN
	int16_t tTc1 = 0;   // idx 7  WTEC.TTC1
	int16_t tCgn = 0;   // idx 8  WTEC.TCGN
	int16_t tSsd = 0;   // idx 9  WTEC.TSSD
	int16_t tAbnt = 0;  // idx 15 WTEC.ABNT
	int16_t tTc2 = 0;   // idx 21 WTEC.TTC2
	int16_t tCpv = 0;   // idx 22 WTEC.TCPV
	int16_t tCnc = 0;   // idx 43 WTEC.TCNC

	// Battery telemetry (\GBAI)
	uint16_t cel1 = 0;  // idx 0x09
	uint16_t cel2 = 0;  // idx 0x08
	uint16_t cel3 = 0;  // idx 0x07
	uint16_t soha = 0;  // idx 0x0A (%)
	uint16_t bant = 0;  // idx 0x15 (0.1K)
	uint16_t cycc = 0;  // idx 0x16
	uint16_t rcap = 0;  // idx 0x17 (mAh)
	uint16_t rsoc = 0;  // idx 0x18 (%)
	uint16_t pvol = 0;  // idx 0x19 (mV)
	uint16_t fulc = 0;  // idx 0x1A (mAh)
	uint16_t dcap = 0;  // idx 0x24 (mAh)
	int16_t  b1cu = 0;  // idx 0x01 (current mA)
	uint16_t bast = 0;  // idx 0x03 (status)
};

} // namespace

class MbeSmcSensors;

enum SensorKind : uint8_t {
	kSensCpuPkgTemp = 0,
	kSensCpuCoreTemp,
	kSensEcTemp,
	kSensEcBatTemp,
	kSensEcFanRpm,
	kSensRaplPkg,
	kSensRaplCore,
	kSensRaplGt,
	kSensEcVbat,
	kSensEcIbat,
	kSensEcPbat,
};

enum EcTempSlot : uint32_t {
	kTempSlotTssd = 0,
	kTempSlotDdrn,
	kTempSlotTcpv,
	kTempSlotTcgn,
	kTempSlotTcnc,
	kTempSlotAbnt,
};

class MbeSmcVal final : public VirtualSMCValue {
public:
	MbeSmcSensors *owner = nullptr;
	SensorKind     kind  = kSensCpuPkgTemp;
	uint32_t       param = 0;

	SMC_RESULT readAccess() override;
};

class MbeSmcSensors final : public IOService {
	OSDeclareDefaultStructors(MbeSmcSensors)

public:
	bool init(OSDictionary *dict) override;
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	void free() override;
	IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;

	int32_t readCpuPkgTempX256() const;
	int32_t readCpuCoreTempX256() const;
	int32_t readRaplMw(RaplTracker &tr);

	void    requestRefreshIfStale(uint64_t staleUs = 500000ULL);
	void    refreshSync(bool includePl1Diag = false);
	EcSnapshot copySnap();

	int formatInfo(char *buf, size_t cap);
	int formatBrief(char *buf, size_t cap);
	int formatCstate(char *buf, size_t cap, bool commitDelta);
	int getPciDevPmState(uint16_t vid, uint16_t did);
	int setMmioPl1Pl2Mw(uint32_t pl1Mw, uint32_t pl2Mw);
	int setMmioPl1Mw(uint32_t pl1Mw);
	uint32_t getMmioPl1Mw();
	int getPowerMode() const { return static_cast<int>(fPowerMode); }
	int setPowerMode(uint32_t mode);
	int getEcFwmd();
	int setEcFwmd(uint8_t mode);
	int getImokCount();
	int triggerImok(uint32_t arg);
	int getImokAuto() const { return fImokAuto ? 1 : 0; }
	int setImokAuto(bool en);
	int getEcTurbo();
	int setEcTurbo(uint8_t mode);
	int getEcSplvCached();
	int callEcSplv(uint32_t val);

	RaplTracker fRaplPkg  { kMsrPkgEnergyStatus, 0, 0, 0, false };
	RaplTracker fRaplCore { kMsrPp0EnergyStatus, 0, 0, 0, false };
	RaplTracker fRaplGt   { kMsrPp1EnergyStatus, 0, 0, 0, false };

private:
	static void refreshThunk(thread_call_param_t p0, thread_call_param_t);
	static void imokThunk(thread_call_param_t p0, thread_call_param_t);
	static bool vsmcNotificationHandler(void *target, void *, IOService *vsmc, IONotifier *);

	void ensureMchbar();
	void scheduleImokLocked(uint32_t delaySec);
	void applyThermalGuardrail();

	IOACPIPlatformDevice *ensureWmi();
	IOACPIPlatformDevice *ensureIetm();
	bool evalWmaa(IOACPIPlatformDevice *dev, uint8_t mfid, uint8_t sfid, uint8_t idx,
	              uint8_t *outBuf, size_t outCap, size_t &outLen, IOReturn &outKr);

	void registerVsmcKeys();
	void addDynKey(SMC_KEY key, SMC_DATA_SIZE sz, SMC_KEY_TYPE type,
	               SensorKind kind, uint32_t param = 0);

	IOLock               *fLock = nullptr;
	IOLock               *fAcpiLock = nullptr;
	IOACPIPlatformDevice *fWtec = nullptr;
	IOACPIPlatformDevice *fIetm = nullptr;
	thread_call_t         fRefreshCall = nullptr;
	thread_call_t         fImokCall = nullptr;
	volatile bool         fStopping = false;
	volatile bool         fAwake = true;
	volatile bool         fImokAuto = false;
	volatile uint32_t     fPowerMode = kPowerModeQuiet;
	volatile uint32_t     fAppliedPl1Mw = 10000U;
	bool                  fNoImokBootArg = false;
	bool                  fThermalThrottled = false;
	EcSnapshot            fSnap {};

	uint32_t              fTjMax = 100;
	uint32_t              fRaplPowerShift = 3;
	uint32_t              fRaplEnergyShift = 14;
	uint64_t              fMchbarPhys = 0;
	bool                  fDebug = false;
	bool                  fVsmcSubmitted = false;
	IONotifier           *fVsmcNotifier = nullptr;

	VirtualSMCAPI::Plugin fPlugin { "MbeSmcSensors", 0x000202, VirtualSMCAPI::Version, {}, {} };
	uint64_t              fLastCst[7] {};
	bool                  fHaveLastCst = false;
	static constexpr uint32_t kMaxVals = 24;
	MbeSmcVal             fVals[kMaxVals] {};
	uint32_t              fValCount = 0;
};

OSDefineMetaClassAndStructors(MbeSmcSensors, IOService)

static MbeSmcSensors *gInst = nullptr;

SMC_RESULT MbeSmcVal::readAccess() {
	if (!owner) return 0;
	switch (kind) {
		case kSensCpuPkgTemp:
			writeSp78(data, owner->readCpuPkgTempX256());
			break;
		case kSensCpuCoreTemp:
			writeSp78(data, owner->readCpuCoreTempX256());
			break;
		case kSensRaplPkg:
			writeFltMilli(data, owner->readRaplMw(owner->fRaplPkg));
			break;
		case kSensRaplCore:
			writeFltMilli(data, owner->readRaplMw(owner->fRaplCore));
			break;
		case kSensRaplGt:
			writeFltMilli(data, owner->readRaplMw(owner->fRaplGt));
			break;
		case kSensEcTemp:
		case kSensEcBatTemp:
		case kSensEcFanRpm:
		case kSensEcVbat:
		case kSensEcIbat:
		case kSensEcPbat: {
			owner->requestRefreshIfStale(500000ULL);
			const EcSnapshot s = owner->copySnap();
			if (kind == kSensEcFanRpm) {
				writeFpe2(data, s.fanRpm);
			} else if (kind == kSensEcBatTemp) {
				int32_t x256 = 25 * 256;
				if (s.bant >= 5U && s.bant <= 95U) {
					// Wingtech \GBAI(0x15) returns battery temperature directly in deg C
					x256 = static_cast<int32_t>(s.bant) * 256;
				} else if (s.bant >= 2532U && s.bant <= 3682U) {
					x256 = (static_cast<int32_t>(s.bant) - 2732) * 256 / 10;
				}
				writeSp78(data, x256);
			} else if (kind == kSensEcTemp) {
				int16_t c = 0;
				switch (param) {
					case kTempSlotTssd: c = s.tSsd;  break;
					case kTempSlotDdrn: c = s.tDdr;  break;
					case kTempSlotTcpv: c = s.tCpv;  break;
					case kTempSlotTcgn: c = s.tCgn;  break;
					case kTempSlotTcnc: c = s.tCnc;  break;
					case kTempSlotAbnt: c = s.tAbnt; break;
					default: break;
				}
				if (c <= 0 || c >= 120) {
					writeSp78(data, owner->readCpuPkgTempX256());
				} else {
					writeSp78(data, static_cast<int32_t>(c) * 256);
				}
			} else {
				const int32_t mv = (s.pvol <= 20000U) ? static_cast<int32_t>(s.pvol) : 0;
				const int32_t ma = (s.b1cu >= -15000 && s.b1cu <= 15000) ? static_cast<int32_t>(s.b1cu) : 0;
				const int64_t absMa = (ma < 0) ? -static_cast<int64_t>(ma) : static_cast<int64_t>(ma);
				const int32_t mw = static_cast<int32_t>((static_cast<int64_t>(mv) * absMa) / 1000LL);
				if (kind == kSensEcVbat) writeFltMilli(data, mv);
				else if (kind == kSensEcIbat) writeFltMilli(data, ma);
				else writeFltMilli(data, mw);
			}
			break;
		}
	}
	return 0;
}

int32_t MbeSmcSensors::readCpuPkgTempX256() const {
	const uint64_t v = rdmsr64Safe(kMsrIa32PkgThermStatus);
	const uint32_t dts = static_cast<uint32_t>((v >> 16) & 0x7FU);
	int32_t c = static_cast<int32_t>(fTjMax) - static_cast<int32_t>(dts);
	if (c < 0) c = 0;
	if (c > 125) c = 125;
	return c * 256;
}

int32_t MbeSmcSensors::readCpuCoreTempX256() const {
	const uint64_t v = rdmsr64Safe(kMsrIa32ThermStatus);
	if ((v & (1ULL << 31)) == 0) return readCpuPkgTempX256();
	const uint32_t dts = static_cast<uint32_t>((v >> 16) & 0x7FU);
	int32_t c = static_cast<int32_t>(fTjMax) - static_cast<int32_t>(dts);
	if (c < 0) c = 0;
	if (c > 125) c = 125;
	return c * 256;
}

int32_t MbeSmcSensors::readRaplMw(RaplTracker &tr) {
	if (!fLock) return 0;
	IOLockLock(fLock);
	const uint64_t now = nowUptimeUs();
	const uint32_t cur = static_cast<uint32_t>(rdmsr64Safe(tr.msr) & 0xFFFFFFFFULL);
	if (!tr.valid) {
		tr.lastCounter = cur;
		tr.lastUs = now;
		tr.cachedMw = 0;
		tr.valid = true;
		IOLockUnlock(fLock);
		return 0;
	}
	const uint64_t dtUs = (now > tr.lastUs) ? (now - tr.lastUs) : 0;
	if (dtUs >= 50000ULL) {
		const uint32_t delta = cur - tr.lastCounter;
		tr.lastCounter = cur;
		tr.lastUs = now;
		if (dtUs < 600000000ULL) {
			const uint64_t num = static_cast<uint64_t>(delta) * 1000000ULL;
			const uint64_t perSec = (num / dtUs) * 1000ULL;
			uint64_t mw = (fRaplEnergyShift < 32U) ? (perSec >> fRaplEnergyShift) : 0;
			if (mw > 150000ULL) mw = 150000ULL;
			tr.cachedMw = static_cast<int32_t>(mw);
		} else {
			tr.cachedMw = 0;
		}
	}
	const int32_t out = tr.cachedMw;
	IOLockUnlock(fLock);
	return out;
}

IOACPIPlatformDevice *MbeSmcSensors::ensureWmi() {
	if (fWtec) return fWtec;
	OSDictionary *match = IOService::nameMatching("WMI1");
	if (!match) return nullptr;
	OSIterator *iter = IOService::getMatchingServices(match);
	match->release();
	if (!iter) return nullptr;
	IOACPIPlatformDevice *found = nullptr;
	while (OSObject *obj = iter->getNextObject()) {
		if (auto *dev = OSDynamicCast(IOACPIPlatformDevice, obj)) {
			dev->retain();
			found = dev;
			break;
		}
	}
	iter->release();
	if (found) fWtec = found;
	return fWtec;
}

IOACPIPlatformDevice *MbeSmcSensors::ensureIetm() {
	if (fIetm) return fIetm;
	OSDictionary *match = IOService::nameMatching("IETM");
	if (!match) return nullptr;
	OSIterator *iter = IOService::getMatchingServices(match);
	match->release();
	if (!iter) return nullptr;
	IOACPIPlatformDevice *found = nullptr;
	while (OSObject *obj = iter->getNextObject()) {
		if (auto *dev = OSDynamicCast(IOACPIPlatformDevice, obj)) {
			dev->retain();
			found = dev;
			break;
		}
	}
	iter->release();
	if (found) fIetm = found;
	return fIetm;
}

bool MbeSmcSensors::evalWmaa(IOACPIPlatformDevice *dev, uint8_t mfid, uint8_t sfid, uint8_t idx,
                             uint8_t *outBuf, size_t outCap, size_t &outLen, IOReturn &outKr) {
	outLen = 0;
	outKr = kIOReturnNotReady;
	if (!dev) return false;
	const uint8_t req[4] = { mfid, sfid, idx, 0 };
	OSNumber *a0 = OSNumber::withNumber(0ULL, 32);
	OSNumber *a1 = OSNumber::withNumber(0ULL, 32);
	OSData   *a2 = OSData::withBytes(req, sizeof(req));
	if (!a0 || !a1 || !a2) {
		OSSafeReleaseNULL(a0);
		OSSafeReleaseNULL(a1);
		OSSafeReleaseNULL(a2);
		outKr = kIOReturnNoMemory;
		return false;
	}
	OSObject *params[3] = { a0, a1, a2 };
	OSObject *res = nullptr;
	outKr = dev->evaluateObject("WMAA", &res, params, 3);
	a0->release();
	a1->release();
	a2->release();
	if (outKr != kIOReturnSuccess || !res) {
		OSSafeReleaseNULL(res);
		return false;
	}
	bool ok = false;
	OSData *dataObj = OSDynamicCast(OSData, res);
	if (!dataObj) {
		if (OSArray *arr = OSDynamicCast(OSArray, res)) {
			if (arr->getCount() >= 2) {
				dataObj = OSDynamicCast(OSData, arr->getObject(1));
			} else if (arr->getCount() == 1) {
				dataObj = OSDynamicCast(OSData, arr->getObject(0));
			}
		}
	}
	if (dataObj && dataObj->getBytesNoCopy()) {
		const size_t n = dataObj->getLength();
		const size_t cp = (n < outCap) ? n : outCap;
		if (cp > 0) {
			memcpy(outBuf, dataObj->getBytesNoCopy(), cp);
			outLen = cp;
			ok = true;
		}
	}
	res->release();
	return ok;
}

void MbeSmcSensors::refreshSync(bool includePl1Diag) {
	if (fStopping || !fAcpiLock || !fLock) return;
	// Never probe EC ACPI or MCHBAR during early boot (< 20s uptime)
	if (!includePl1Diag && nowUptimeUs() < 20000000ULL) return;

	IOLockLock(fAcpiLock);
	EcSnapshot next = copySnap();
	next.updatedUs = nowUptimeUs();
	next.refreshCount++;

	if (includePl1Diag) {
		// Discover MCHBAR from Host Bridge PCI 00:00.0 (8086:4602) config 0x48..0x4F
		if (fMchbarPhys == 0) {
			if (OSDictionary *pm = IOService::serviceMatching("IOPCIDevice")) {
				if (OSIterator *it = IOService::getMatchingServices(pm)) {
					while (OSObject *obj = it->getNextObject()) {
						if (auto *pci = OSDynamicCast(IOPCIDevice, obj)) {
							if (pci->getBusNumber() == 0 && pci->getDeviceNumber() == 0 && pci->getFunctionNumber() == 0) {
								const uint32_t lo = pci->configRead32(0x48);
								const uint32_t hi = pci->configRead32(0x4C);
								const uint64_t raw = (static_cast<uint64_t>(hi) << 32) | lo;
								const uint64_t base = raw & ~0x7FFFULL;
								if ((raw & 1ULL) != 0 && base >= 0x80000000ULL && base < 0xFFF00000ULL) {
									fMchbarPhys = base;
								}
								break;
							}
						}
					}
					it->release();
				}
				pm->release();
			}
		}
		next.mchbarPhys = fMchbarPhys;
		if (fMchbarPhys != 0) {
			auto read64 = [&](uint32_t off) -> uint64_t {
				uint32_t lo = 0, hi = 0;
				if (readMmio32(fMchbarPhys + off, lo) && readMmio32(fMchbarPhys + off + 4U, hi)) {
					return (static_cast<uint64_t>(hi) << 32) | lo;
				}
				return 0;
			};
			next.mmio58E0 = read64(0x58E0U);
			next.mmioSku  = read64(0x5998U);
			next.mmioRapl = read64(0x59A0U);
			next.mmio59A8 = read64(0x59A8U);
			next.mmio59B0 = read64(0x59B0U);
			next.mmio59C0 = read64(0x59C0U);
			next.mmio59D0 = read64(0x59D0U);
		}
		next.msrRapl     = rdmsr64Safe(kMsrPkgPowerLimit);
		next.msrCoreLim  = rdmsr64Safe(kMsrCorePerfLimit);
		next.msrGtLim    = rdmsr64Safe(kMsrGtPerfLimit);
		next.msrTherm    = rdmsr64Safe(kMsrIa32ThermStatus);
		next.msrPkgTherm = rdmsr64Safe(kMsrIa32PkgThermStatus);
		next.msrPowerCtl = rdmsr64Safe(kMsrPowerCtl);
		next.msrHwpReq   = rdmsr64Safe(kMsrHwpRequest);
		next.msrPerfSts  = rdmsr64Safe(kMsrPerfStatus);
	}

	IOACPIPlatformDevice *wmi = ensureWmi();
	next.wtecFound = (wmi != nullptr);
	if (wmi) {
		uint8_t buf[16] {};
		size_t len = 0;
		IOReturn kr = kIOReturnError;

		// 1. Fan RPM via WMAA(0x02, 0x08, 0) -> \GFNS
		if (evalWmaa(wmi, 0x02, 0x08, 0, buf, sizeof(buf), len, kr) && len >= 3 && buf[0] == 0) {
			const uint16_t rpm = static_cast<uint16_t>(buf[1] | (static_cast<uint16_t>(buf[2]) << 8));
			if (rpm <= 12000U) next.fanRpm = rpm;
			next.valid = true;
		}
		next.gfnsKr = kr;

		// 2. Thermal sensors via WMAA(0x02, 0x02, idx) -> \GTMP
		auto readTemp = [&](uint8_t idx, int16_t &dst) {
			uint8_t tb[8] {};
			size_t tl = 0;
			IOReturn tkr = kIOReturnError;
			if (evalWmaa(wmi, 0x02, 0x02, idx, tb, sizeof(tb), tl, tkr) && tl >= 3 && tb[0] == 0) {
				int16_t c = static_cast<int16_t>(tb[2]);
				if (tb[1] != 0) c = static_cast<int16_t>(-c);
				dst = c;
			}
			if (idx == 0) next.gtmpKr = tkr;
		};
		readTemp(0,  next.tCpu);
		readTemp(5,  next.tDdr);
		readTemp(7,  next.tTc1);
		readTemp(8,  next.tCgn);
		readTemp(9,  next.tSsd);
		readTemp(15, next.tAbnt);
		readTemp(21, next.tTc2);
		readTemp(22, next.tCpv);
		readTemp(43, next.tCnc);

		// 3. Battery details via WMAA(0x02, 0x0C, idx) -> \GBAI
		auto readGbai16 = [&](uint8_t idx, uint16_t &dst, bool recordKr = false) {
			uint8_t bb[8] {};
			size_t bl = 0;
			IOReturn bkr = kIOReturnError;
			if (evalWmaa(wmi, 0x02, 0x0C, idx, bb, sizeof(bb), bl, bkr) && bl >= 3 && bb[0] == 0) {
				dst = static_cast<uint16_t>(bb[1] | (static_cast<uint16_t>(bb[2]) << 8));
			}
			if (recordKr) next.gbaiKr = bkr;
		};
		uint16_t b1cuRaw = 0;
		readGbai16(0x01, b1cuRaw, true);
		next.b1cu = static_cast<int16_t>(b1cuRaw);
		readGbai16(0x03, next.bast);
		readGbai16(0x08, next.cel2);
		readGbai16(0x09, next.cel1);
		readGbai16(0x0A, next.cel3);
		readGbai16(0x0B, next.soha);
		readGbai16(0x15, next.bant);
		readGbai16(0x16, next.cycc);
		readGbai16(0x17, next.rcap);
		readGbai16(0x18, next.rsoc);
		readGbai16(0x19, next.pvol);
		readGbai16(0x1A, next.fulc);
		readGbai16(0x24, next.dcap);

		// 4. Fan/Perf (\GFNM), Turbo (\GTUB), Keyboard (\GTHM), Charge (\GBCM), Power Limit (\GRPL), Adapter (\GADI(1))
		uint8_t mbuf[8] {};
		size_t mlen = 0;
		IOReturn mkr = kIOReturnError;
		if (evalWmaa(wmi, 0x04, 0x0C, 0, mbuf, sizeof(mbuf), mlen, mkr) && mlen >= 2 && mbuf[0] == 0) {
			next.ecFwmd = mbuf[1];
		}
		if (evalWmaa(wmi, 0x04, 0x0E, 0, mbuf, sizeof(mbuf), mlen, mkr) && mlen >= 2 && mbuf[0] == 0) {
			next.ecOkts = mbuf[1];
		}
		if (evalWmaa(wmi, 0x06, 0x2C, 0, mbuf, sizeof(mbuf), mlen, mkr) && mlen >= 2 && mbuf[0] == 0) {
			next.ecKbce = mbuf[1];
		}
		if (evalWmaa(wmi, 0x03, 0x16, 0, mbuf, sizeof(mbuf), mlen, mkr) && mlen >= 5 && mbuf[0] == 0) {
			next.ecChmd = mbuf[1];
			next.ecScpt = mbuf[3];
			next.ecStpt = mbuf[4];
		}
		if (evalWmaa(wmi, 0x03, 0x17, 0, mbuf, sizeof(mbuf), mlen, mkr) && mlen >= 3 && mbuf[0] == 0) {
			next.ecGrpl0 = mbuf[1];
			next.ecGrpl1 = mbuf[2];
		}
		if (evalWmaa(wmi, 0x02, 0x0E, 1, mbuf, sizeof(mbuf), mlen, mkr) && mlen >= 3 && mbuf[0] == 0) {
			next.ecAcpw = static_cast<uint16_t>(mbuf[1] | (static_cast<uint16_t>(mbuf[2]) << 8));
		}
	}

	IOLockLock(fLock);
	fSnap = next;
	IOLockUnlock(fLock);
	IOLockUnlock(fAcpiLock);
}

void MbeSmcSensors::ensureMchbar() {
	if (fMchbarPhys != 0) return;
	if (OSDictionary *pm = IOService::serviceMatching("IOPCIDevice")) {
		if (OSIterator *it = IOService::getMatchingServices(pm)) {
			while (OSObject *obj = it->getNextObject()) {
				if (auto *pci = OSDynamicCast(IOPCIDevice, obj)) {
					if (pci->getBusNumber() == 0 && pci->getDeviceNumber() == 0 && pci->getFunctionNumber() == 0) {
						const uint32_t lo = pci->configRead32(0x48);
						const uint32_t hi = pci->configRead32(0x4C);
						const uint64_t raw = (static_cast<uint64_t>(hi) << 32) | lo;
						const uint64_t base = raw & ~0x7FFFULL;
						if ((raw & 1ULL) != 0 && base >= 0x80000000ULL && base < 0xFFF00000ULL) {
							fMchbarPhys = base;
						}
						break;
					}
				}
			}
			it->release();
		}
		pm->release();
	}
}

void MbeSmcSensors::scheduleImokLocked(uint32_t delaySec) {
	if (fStopping || !fAwake || !fImokAuto || !fImokCall) return;
	uint64_t deadline = 0;
	clock_interval_to_deadline(delaySec, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(fImokCall, deadline);
}

void MbeSmcSensors::applyThermalGuardrail() {
	const uint32_t mode = fPowerMode;
	if (mode == kPowerModeQuiet) return;
	const int32_t pkgC = readCpuPkgTempX256() / 256;
	const EcSnapshot s = copySnap();
	const int16_t tCpu = s.tCpu;
	if (mode == kPowerModeBalanced) {
		if (!fThermalThrottled && pkgC >= 82) {
			fThermalThrottled = true;
			(void)setMmioPl1Pl2Mw(12000U, 18000U);
			SMCLOG("thermal guardrail (mode=1): Pkg=%dC -> PL1=12W", pkgC);
		} else if (fThermalThrottled && pkgC <= 72) {
			fThermalThrottled = false;
			(void)setMmioPl1Pl2Mw(15000U, 22000U);
			SMCLOG("thermal guardrail recovered (mode=1): Pkg=%dC -> PL1=15W", pkgC);
		}
	} else if (mode == kPowerModePerf) {
		if (!fThermalThrottled && (pkgC >= 85 || (tCpu > 0 && tCpu >= 68))) {
			fThermalThrottled = true;
			(void)setMmioPl1Pl2Mw(18000U, 24000U);
			SMCLOG("thermal guardrail (mode=2): Pkg=%dC TCPU=%dC -> PL1=18W", pkgC, tCpu);
		} else if (fThermalThrottled && pkgC <= 75 && (tCpu <= 0 || tCpu <= 60)) {
			fThermalThrottled = false;
			(void)setMmioPl1Pl2Mw(25000U, 29000U);
			SMCLOG("thermal guardrail recovered (mode=2): Pkg=%dC TCPU=%dC -> PL1=25W", pkgC, tCpu);
		}
	}
}

void MbeSmcSensors::imokThunk(thread_call_param_t p0, thread_call_param_t) {
	MbeSmcSensors *me = static_cast<MbeSmcSensors *>(p0);
	if (!me || me->fStopping || !me->fAwake || !me->fImokAuto) return;
	(void)me->triggerImok(1U);
	me->applyThermalGuardrail();
	if (!me->fStopping && me->fAwake && me->fImokAuto && me->fLock) {
		IOLockLock(me->fLock);
		me->scheduleImokLocked(kImokPeriodSec);
		IOLockUnlock(me->fLock);
	}
}

void MbeSmcSensors::refreshThunk(thread_call_param_t p0, thread_call_param_t) {
	MbeSmcSensors *me = static_cast<MbeSmcSensors *>(p0);
	if (me && !me->fStopping) {
		me->refreshSync(false);
	}
}

void MbeSmcSensors::requestRefreshIfStale(uint64_t staleUs) {
	if (fStopping || !fRefreshCall || !fLock) return;
	const uint64_t now = nowUptimeUs();
	bool need = false;
	IOLockLock(fLock);
	if (fSnap.updatedUs == 0 || (now > fSnap.updatedUs && (now - fSnap.updatedUs) >= staleUs)) {
		need = true;
	}
	IOLockUnlock(fLock);
	if (need) {
		thread_call_enter(fRefreshCall);
	}
}

EcSnapshot MbeSmcSensors::copySnap() {
	EcSnapshot s {};
	if (!fLock) return s;
	IOLockLock(fLock);
	s = fSnap;
	IOLockUnlock(fLock);
	return s;
}

void MbeSmcSensors::addDynKey(SMC_KEY key, SMC_DATA_SIZE sz, SMC_KEY_TYPE type,
                              SensorKind kind, uint32_t param) {
	if (fValCount >= kMaxVals) return;
	MbeSmcVal *v = &fVals[fValCount++];
	v->owner = this;
	v->kind = kind;
	v->param = param;
	uint8_t zero[8] {};
	VirtualSMCAPI::addKey(key, fPlugin.data,
	    VirtualSMCAPI::valueWithData(zero, sz, type, v, 0x80));
}

void MbeSmcSensors::registerVsmcKeys() {
	// STRICT ascending ASCII order required by VirtualSMC binary search:
	// F0Ac < F0ID < F0Mn < F0Mx < FNum < IBAT < PBAT < PCPC < PCPG < PCPT
	// < TB0T < TB1T < TB2T < TC0C < TC0D < TC0E < TC0F < TC0P < TCGC
	// < TH0A < TM0P < TPCD < Ta0P < Ts0P < VBAT
	const uint8_t fnum[1] = { 1 };
	const uint8_t fmin[2] = { 0, 0 };
	uint8_t fmax[2] = { 0, 0 };
	writeFpe2(fmax, 6500U);
	const uint8_t fid[16] = { 0, 0, 0, 0, 'S', 'y', 's', 't', 'e', 'm', ' ', 'F', 'a', 'n', 0, 0 };

	addDynKey(vsmcMakeId('F', '0', 'A', 'c'), 2, kTypeFpe2, kSensEcFanRpm);
	VirtualSMCAPI::addKey(vsmcMakeId('F', '0', 'I', 'D'), fPlugin.data,
	    VirtualSMCAPI::valueWithData(fid, 16, kTypeFds, nullptr, 0x80));
	VirtualSMCAPI::addKey(vsmcMakeId('F', '0', 'M', 'n'), fPlugin.data,
	    VirtualSMCAPI::valueWithData(fmin, 2, kTypeFpe2, nullptr, 0x80));
	VirtualSMCAPI::addKey(vsmcMakeId('F', '0', 'M', 'x'), fPlugin.data,
	    VirtualSMCAPI::valueWithData(fmax, 2, kTypeFpe2, nullptr, 0x80));
	VirtualSMCAPI::addKey(vsmcMakeId('F', 'N', 'u', 'm'), fPlugin.data,
	    VirtualSMCAPI::valueWithData(fnum, 1, kTypeUi8, nullptr, 0x80));

	addDynKey(vsmcMakeId('I', 'B', 'A', 'T'), 4, kTypeFlt, kSensEcIbat);
	addDynKey(vsmcMakeId('P', 'B', 'A', 'T'), 4, kTypeFlt, kSensEcPbat);
	addDynKey(vsmcMakeId('P', 'C', 'P', 'C'), 4, kTypeFlt, kSensRaplCore);
	addDynKey(vsmcMakeId('P', 'C', 'P', 'G'), 4, kTypeFlt, kSensRaplGt);
	addDynKey(vsmcMakeId('P', 'C', 'P', 'T'), 4, kTypeFlt, kSensRaplPkg);

	addDynKey(vsmcMakeId('T', 'B', '0', 'T'), 2, kTypeSp78, kSensEcBatTemp);
	addDynKey(vsmcMakeId('T', 'B', '1', 'T'), 2, kTypeSp78, kSensEcBatTemp);
	addDynKey(vsmcMakeId('T', 'B', '2', 'T'), 2, kTypeSp78, kSensEcBatTemp);
	addDynKey(vsmcMakeId('T', 'C', '0', 'C'), 2, kTypeSp78, kSensCpuCoreTemp);
	addDynKey(vsmcMakeId('T', 'C', '0', 'D'), 2, kTypeSp78, kSensCpuPkgTemp);
	addDynKey(vsmcMakeId('T', 'C', '0', 'E'), 2, kTypeSp78, kSensCpuPkgTemp);
	addDynKey(vsmcMakeId('T', 'C', '0', 'F'), 2, kTypeSp78, kSensCpuPkgTemp);
	addDynKey(vsmcMakeId('T', 'C', '0', 'P'), 2, kTypeSp78, kSensCpuPkgTemp);
	addDynKey(vsmcMakeId('T', 'C', 'G', 'C'), 2, kTypeSp78, kSensEcTemp, kTempSlotTcgn);
	addDynKey(vsmcMakeId('T', 'H', '0', 'A'), 2, kTypeSp78, kSensEcTemp, kTempSlotTssd);
	addDynKey(vsmcMakeId('T', 'M', '0', 'P'), 2, kTypeSp78, kSensEcTemp, kTempSlotDdrn);
	addDynKey(vsmcMakeId('T', 'P', 'C', 'D'), 2, kTypeSp78, kSensEcTemp, kTempSlotTcpv);
	addDynKey(vsmcMakeId('T', 'a', '0', 'P'), 2, kTypeSp78, kSensEcTemp, kTempSlotTcnc);
	addDynKey(vsmcMakeId('T', 's', '0', 'P'), 2, kTypeSp78, kSensEcTemp, kTempSlotAbnt);
	addDynKey(vsmcMakeId('V', 'B', 'A', 'T'), 4, kTypeFlt, kSensEcVbat);

	fVsmcNotifier = VirtualSMCAPI::registerHandler(&MbeSmcSensors::vsmcNotificationHandler, this);
}

bool MbeSmcSensors::vsmcNotificationHandler(void *target, void *, IOService *vsmc, IONotifier *) {
	MbeSmcSensors *me = static_cast<MbeSmcSensors *>(target);
	if (!me || !vsmc) return false;
	const IOReturn rr = vsmc->callPlatformFunction(VirtualSMCAPI::SubmitPlugin, true,
	                                               me, &me->fPlugin, nullptr, nullptr);
	if (rr == kIOReturnSuccess) {
		me->fVsmcSubmitted = true;
		SMCLOG("submitted %u dynamic SMC keys + fan to VirtualSMC", me->fValCount);
		return true;
	}
	SMCLOG("VirtualSMC SubmitPlugin failed: 0x%x", rr);
	return false;
}

int MbeSmcSensors::formatInfo(char *buf, size_t cap) {
	if (!buf || cap == 0) return 0;
	refreshSync(true);
	const EcSnapshot s = copySnap();
	const int32_t pkgC = readCpuPkgTempX256() / 256;
	const int32_t coreC = readCpuCoreTempX256() / 256;
	const int32_t pkgMw = readRaplMw(fRaplPkg);
	const int32_t coreMw = readRaplMw(fRaplCore);
	const int32_t gtMw = readRaplMw(fRaplGt);
	const int32_t batC10 = (s.bant >= 5U && s.bant <= 95U) ? (static_cast<int32_t>(s.bant) * 10)
	                     : ((s.bant >= 2532U && s.bant <= 3682U) ? (static_cast<int32_t>(s.bant) - 2732) : -999);

	auto raplMw = [&](uint64_t reg, uint32_t shiftBits) -> uint32_t {
		const uint64_t raw = (reg >> shiftBits) & 0x7FFFULL;
		return static_cast<uint32_t>((raw * 1000ULL) >> fRaplPowerShift);
	};

	return snprintf(buf, cap,
	    "MbeSmcSensors v%s vsmc=%d wmi=%d refreshes=%u mode=%u imokAuto=%d imokCount=%u thermClamp=%d\n"
	    "WMI_EC: kr(GFNS=0x%x GTMP=0x%x GBAI=0x%x) FWMD=0x%02x OKTS=0x%02x KBCE=0x%02x ACPW=%uW GRPL=%u/%u CHMD=0x%02x(%u%%..%u%%) IMOK=%d GCPL=0x%08x\n"
	    "PL1_MSR610: raw=0x%016llx PL1=%umW(en=%u,cl=%u) PL2=%umW(en=%u) lock=%u\n"
	    "PL1_MCHBAR: base=0x%llx +59A0=0x%016llx PL1=%umW(en=%u,cl=%u) PL2=%umW(en=%u) lock=%u\n"
	    "MCHBAR_EXT: +58E0=0x%016llx +59A8=0x%016llx +59B0=0x%016llx +59C0=0x%016llx +59D0=0x%016llx\n"
	    "PERF_LIMIT: core64F=0x%08x gt6B0=0x%08x | perfRatio=%u hwpReq=0x%08x(min=%u,max=%u,des=%u,epp=0x%02x)\n"
	    "THERM: therm=0x%08x pkgTherm=0x%08x pwrCtl=0x%08x | TjMax=%uC Pkg=%dC Core=%dC RAPL(mW) Pkg=%d Core=%d GT=%d\n"
	    "FAN: %u RPM\n"
	    "TEMPS(C): TCPU=%d TCNC=%d TCGN=%d TCPV=%d DDRN=%d TTC1=%d TTC2=%d ABNT=%d TSSD=%d\n"
	    "BAT1(GBAI): DCAP=%u FULC=%u RCAP=%u RSOC=%u%% SOHA=%u PVOL=%umV B1CU=%dmA CYCC=%u BAST=0x%04x BANT=%u(%d.%dC)\n"
	    "CELLS(mV): CEL1=%u CEL2=%u CEL3=%u (sum=%u)\n",
	    kDriverVersion, fVsmcSubmitted ? 1 : 0, s.wtecFound ? 1 : 0, s.refreshCount,
	    static_cast<unsigned>(fPowerMode), fImokAuto ? 1 : 0, s.imokCount, fThermalThrottled ? 1 : 0,
	    s.gfnsKr, s.gtmpKr, s.gbaiKr, s.ecFwmd, s.ecOkts, s.ecKbce, s.ecAcpw, s.ecGrpl0, s.ecGrpl1,
	    s.ecChmd, s.ecScpt, s.ecStpt, s.imokState, s.ecGcplRaw,
	    static_cast<unsigned long long>(s.msrRapl),
	    raplMw(s.msrRapl, 0), static_cast<unsigned>((s.msrRapl >> 15) & 1U), static_cast<unsigned>((s.msrRapl >> 16) & 1U),
	    raplMw(s.msrRapl, 32), static_cast<unsigned>((s.msrRapl >> 47) & 1U), static_cast<unsigned>((s.msrRapl >> 63) & 1U),
	    static_cast<unsigned long long>(s.mchbarPhys), static_cast<unsigned long long>(s.mmioRapl),
	    raplMw(s.mmioRapl, 0), static_cast<unsigned>((s.mmioRapl >> 15) & 1U), static_cast<unsigned>((s.mmioRapl >> 16) & 1U),
	    raplMw(s.mmioRapl, 32), static_cast<unsigned>((s.mmioRapl >> 47) & 1U), static_cast<unsigned>((s.mmioRapl >> 63) & 1U),
	    static_cast<unsigned long long>(s.mmio58E0), static_cast<unsigned long long>(s.mmio59A8),
	    static_cast<unsigned long long>(s.mmio59B0), static_cast<unsigned long long>(s.mmio59C0),
	    static_cast<unsigned long long>(s.mmio59D0),
	    static_cast<unsigned>(s.msrCoreLim & 0xFFFFFFFFU), static_cast<unsigned>(s.msrGtLim & 0xFFFFFFFFU),
	    static_cast<unsigned>((s.msrPerfSts >> 8) & 0xFFU),
	    static_cast<unsigned>(s.msrHwpReq & 0xFFFFFFFFU),
	    static_cast<unsigned>(s.msrHwpReq & 0xFFU), static_cast<unsigned>((s.msrHwpReq >> 8) & 0xFFU),
	    static_cast<unsigned>((s.msrHwpReq >> 16) & 0xFFU), static_cast<unsigned>((s.msrHwpReq >> 24) & 0xFFU),
	    static_cast<unsigned>(s.msrTherm & 0xFFFFFFFFU),
	    static_cast<unsigned>(s.msrPkgTherm & 0xFFFFFFFFU),
	    static_cast<unsigned>(s.msrPowerCtl & 0xFFFFFFFFU),
	    fTjMax, pkgC, coreC, pkgMw, coreMw, gtMw,
	    s.fanRpm,
	    s.tCpu, s.tCnc, s.tCgn, s.tCpv, s.tDdr, s.tTc1, s.tTc2, s.tAbnt, s.tSsd,
	    s.dcap, s.fulc, s.rcap, s.rsoc, s.soha, s.pvol, s.b1cu, s.cycc, s.bast,
	    s.bant, batC10 / 10, (batC10 < 0 ? -batC10 : batC10) % 10,
	    s.cel1, s.cel2, s.cel3, static_cast<unsigned>(s.cel1) + s.cel2 + s.cel3);
}

int MbeSmcSensors::getImokCount() {
	return static_cast<int>(copySnap().imokCount);
}

int MbeSmcSensors::setImokAuto(bool en) {
	if (!fLock) return ENXIO;
	IOLockLock(fLock);
	fImokAuto = en;
	if (!en && fImokCall) {
		thread_call_cancel(fImokCall);
	} else if (en && fAwake && !fStopping) {
		scheduleImokLocked(1U);
	}
	IOLockUnlock(fLock);
	SMCLOG("automatic IETM.IMOK heartbeat %s", en ? "enabled (30s)" : "disabled");
	return 0;
}

int MbeSmcSensors::triggerImok(uint32_t arg) {
	if (!fAcpiLock || !fLock) return ENXIO;
	IOLockLock(fAcpiLock);
	IOACPIPlatformDevice *ietm = ensureIetm();
	IOReturn kr = kIOReturnNotFound;
	if (ietm) {
		OSNumber *a0 = OSNumber::withNumber(static_cast<unsigned long long>(arg), 32);
		if (a0) {
			OSObject *params[1] = { a0 };
			OSObject *res = nullptr;
			kr = ietm->evaluateObject("IMOK", &res, params, 1);
			a0->release();
			OSSafeReleaseNULL(res);
		}
	}
	IOLockLock(fLock);
	fSnap.imokState = (kr == kIOReturnSuccess) ? 1 : static_cast<int32_t>(kr);
	if (kr == kIOReturnSuccess) fSnap.imokCount++;
	const uint32_t cnt = fSnap.imokCount;
	IOLockUnlock(fLock);
	IOLockUnlock(fAcpiLock);
	if (fDebug || cnt <= 2U || kr != kIOReturnSuccess) {
		SMCLOG("IETM.IMOK(%u) -> 0x%x (count=%u)", arg, kr, cnt);
	}
	return (kr == kIOReturnSuccess) ? 0 : EIO;
}

int MbeSmcSensors::getEcTurbo() {
	if (!fAcpiLock) return -1;
	IOLockLock(fAcpiLock);
	IOACPIPlatformDevice *wmi = ensureWmi();
	uint8_t mbuf[8] {};
	size_t mlen = 0;
	IOReturn mkr = kIOReturnError;
	int out = -1;
	if (wmi && evalWmaa(wmi, 0x04, 0x0E, 0, mbuf, sizeof(mbuf), mlen, mkr) && mlen >= 2 && mbuf[0] == 0) {
		out = static_cast<int>(mbuf[1]);
	}
	IOLockUnlock(fAcpiLock);
	return out;
}

int MbeSmcSensors::setEcTurbo(uint8_t mode) {
	if (mode > 3U) return EINVAL;
	if (!fAcpiLock) return ENXIO;
	IOLockLock(fAcpiLock);
	IOACPIPlatformDevice *wmi = ensureWmi();
	uint8_t mbuf[8] {};
	size_t mlen = 0;
	IOReturn mkr = kIOReturnError;
	bool ok = (wmi && evalWmaa(wmi, 0x04, 0x0F, mode, mbuf, sizeof(mbuf), mlen, mkr) && mlen >= 1 && mbuf[0] == 0);
	IOLockUnlock(fAcpiLock);
	if (!ok) return EIO;
	SMCLOG("set EC CWMD/Turbo -> %u via WMI1.WMAA(0x04,0x0F)", mode);
	return 0;
}

int MbeSmcSensors::getEcSplvCached() {
	return static_cast<int>(copySnap().ecGcplRaw);
}

int MbeSmcSensors::callEcSplv(uint32_t val) {
	if (!fAcpiLock || !fLock) return ENXIO;
	IOLockLock(fAcpiLock);
	IOACPIPlatformDevice *wmi = ensureWmi();
	uint8_t mbuf[16] {};
	size_t mlen = 0;
	IOReturn mkr = kIOReturnError;
	bool ok = false;
	if (wmi) {
		if (val == 0) {
			ok = evalWmaa(wmi, 0x03, 0x0C, 0, mbuf, sizeof(mbuf), mlen, mkr); // \GCPL
		} else if (val <= 4U) {
			ok = evalWmaa(wmi, 0x03, 0x0D, static_cast<uint8_t>(val), mbuf, sizeof(mbuf), mlen, mkr); // \SPLV
		}
	}
	uint32_t raw = 0xFFFFFFFFU;
	if (ok && mlen >= 4) {
		raw = static_cast<uint32_t>(mbuf[0]) | (static_cast<uint32_t>(mbuf[1]) << 8) |
		      (static_cast<uint32_t>(mbuf[2]) << 16) | (static_cast<uint32_t>(mbuf[3]) << 24);
	}
	IOLockLock(fLock);
	fSnap.ecGcplRaw = raw;
	IOLockUnlock(fLock);
	IOLockUnlock(fAcpiLock);
	SMCLOG("WMAA GCPL/SPLV(%u) ok=%d kr=0x%x raw=0x%08x", val, ok ? 1 : 0, mkr, raw);
	return ok ? 0 : EIO;
}

int MbeSmcSensors::getEcFwmd() {
	if (!fAcpiLock) return -1;
	IOLockLock(fAcpiLock);
	IOACPIPlatformDevice *wmi = ensureWmi();
	uint8_t mbuf[8] {};
	size_t mlen = 0;
	IOReturn mkr = kIOReturnError;
	int out = -1;
	if (wmi && evalWmaa(wmi, 0x04, 0x0C, 0, mbuf, sizeof(mbuf), mlen, mkr) && mlen >= 2 && mbuf[0] == 0) {
		out = static_cast<int>(mbuf[1]);
	}
	IOLockUnlock(fAcpiLock);
	return out;
}

int MbeSmcSensors::setEcFwmd(uint8_t mode) {
	if (mode > 3U) return EINVAL;
	if (!fAcpiLock) return ENXIO;
	IOLockLock(fAcpiLock);
	IOACPIPlatformDevice *wmi = ensureWmi();
	uint8_t mbuf[8] {};
	size_t mlen = 0;
	IOReturn mkr = kIOReturnError;
	bool ok = (wmi && evalWmaa(wmi, 0x04, 0x0D, mode, mbuf, sizeof(mbuf), mlen, mkr) && mlen >= 1 && mbuf[0] == 0);
	IOLockUnlock(fAcpiLock);
	if (!ok) return EIO;
	SMCLOG("set EC FWMD -> %u via WMI1.WMAA(0x04,0x0D)", mode);
	return 0;
}

int MbeSmcSensors::formatBrief(char *buf, size_t cap) {
	if (!buf || cap == 0) return 0;
	requestRefreshIfStale(1500000ULL);
	const EcSnapshot s = copySnap();
	const int32_t pkgC = readCpuPkgTempX256() / 256;
	const int32_t pkgMw = readRaplMw(fRaplPkg);
	const int32_t batC = (s.bant >= 5U && s.bant <= 95U) ? static_cast<int32_t>(s.bant) : 0;
	return snprintf(buf, cap,
	    "mode=%u pkgC=%d pkgMw=%d fan=%u batC=%d tcpu=%d abnt=%d acpw=%u pl1Mw=%u imok=%u clamp=%d",
	    static_cast<unsigned>(fPowerMode), pkgC, pkgMw, static_cast<unsigned>(s.fanRpm),
	    batC, static_cast<int>(s.tCpu), static_cast<int>(s.tAbnt), static_cast<unsigned>(s.ecAcpw),
	    static_cast<unsigned>(fAppliedPl1Mw), static_cast<unsigned>(s.imokCount),
	    fThermalThrottled ? 1 : 0);
}

int MbeSmcSensors::formatCstate(char *buf, size_t cap, bool commitDelta) {
	if (!buf || cap == 0) return 0;
	const uint64_t cur[7] = {
		rdmsr64Safe(kMsrPkgC2Res),
		rdmsr64Safe(kMsrPkgC3Res),
		rdmsr64Safe(kMsrPkgC6Res),
		rdmsr64Safe(kMsrPkgC7Res),
		rdmsr64Safe(kMsrPkgC8Res),
		rdmsr64Safe(kMsrPkgC9Res),
		rdmsr64Safe(kMsrPkgC10Res),
	};
	uint64_t d[7] {};
	if (fLock) IOLockLock(fLock);
	if (fHaveLastCst) {
		for (int i = 0; i < 7; ++i) d[i] = cur[i] - fLastCst[i];
	}
	if (commitDelta) {
		for (int i = 0; i < 7; ++i) fLastCst[i] = cur[i];
		fHaveLastCst = true;
	}
	if (fLock) IOLockUnlock(fLock);

	uint32_t curPlt = 0, curAslt = 0, ltrIgn = 0, slpS0 = 0;
	uint32_t lXhci = 0, lMe = 0, lAz = 0, lIsh = 0, lCnv = 0;
	(void)readMmio32(kAdlPwrmBasePhys + 0x1B50ULL, curPlt);
	(void)readMmio32(kAdlPwrmBasePhys + 0x1B54ULL, curAslt);
	(void)readMmio32(kAdlPwrmBasePhys + 0x1B04ULL, ltrIgn);
	(void)readMmio32(kAdlPwrmBasePhys + 0x193CULL, slpS0);
	(void)readMmio32(kAdlPwrmBasePhys + 0x1B70ULL, lXhci);
	(void)readMmio32(kAdlPwrmBasePhys + 0x1B78ULL, lMe);
	(void)readMmio32(kAdlPwrmBasePhys + 0x1B84ULL, lAz);
	(void)readMmio32(kAdlPwrmBasePhys + 0x1BA4ULL, lIsh);
	(void)readMmio32(kAdlPwrmBasePhys + 0x1BF0ULL, lCnv);

	const int ipuD  = getPciDevPmState(0x8086U, 0x465DU);
	const int tdmD  = getPciDevPmState(0x8086U, 0x463EU);
	const int txhcD = getPciDevPmState(0x8086U, 0x461EU);
	const int pkgMw = readRaplMw(fRaplPkg);
	const uint64_t i3  = rdmsr64Safe(kMsrPkgC3Irtl) & 0xFFFFULL;
	const uint64_t i6  = rdmsr64Safe(kMsrPkgC6Irtl) & 0xFFFFULL;
	const uint64_t i8  = rdmsr64Safe(kMsrPkgC8Irtl) & 0xFFFFULL;
	const uint64_t i10 = rdmsr64Safe(kMsrPkgC10Irtl) & 0xFFFFULL;

	return snprintf(buf, cap,
	    "CST_DELTA: C2=%llu C3=%llu C6=%llu C7=%llu C8=%llu C9=%llu C10=%llu | Pkg=%dmW\n"
	    "CST_TOTAL: C2=%llu C3=%llu C6=%llu C7=%llu C8=%llu C9=%llu C10=%llu\n"
	    "IRTL: C3=0x%04llx C6=0x%04llx C8=0x%04llx C10=0x%04llx | PCI_D: IPU0=D%d TDM0=D%d TXHC=D%d\n"
	    "PWRM: PLT=0x%08x ASLT=0x%08x LTR_IGN=0x%08x SLP_S0=%u | XHCI=0x%08x ME=0x%08x AZ=0x%08x ISH=0x%08x CNV=0x%08x\n",
	    static_cast<unsigned long long>(d[0]), static_cast<unsigned long long>(d[1]),
	    static_cast<unsigned long long>(d[2]), static_cast<unsigned long long>(d[3]),
	    static_cast<unsigned long long>(d[4]), static_cast<unsigned long long>(d[5]),
	    static_cast<unsigned long long>(d[6]), pkgMw,
	    static_cast<unsigned long long>(cur[0]), static_cast<unsigned long long>(cur[1]),
	    static_cast<unsigned long long>(cur[2]), static_cast<unsigned long long>(cur[3]),
	    static_cast<unsigned long long>(cur[4]), static_cast<unsigned long long>(cur[5]),
	    static_cast<unsigned long long>(cur[6]),
	    static_cast<unsigned long long>(i3), static_cast<unsigned long long>(i6),
	    static_cast<unsigned long long>(i8), static_cast<unsigned long long>(i10),
	    ipuD, tdmD, txhcD,
	    curPlt, curAslt, ltrIgn, slpS0, lXhci, lMe, lAz, lIsh, lCnv);
}

static uint8_t findPciPmCap(IOPCIDevice *pci) {
	const uint16_t sts = pci->configRead16(0x06);
	if ((sts & (1U << 4)) == 0) return 0;
	uint8_t cap = static_cast<uint8_t>(pci->configRead8(0x34) & 0xFCU);
	for (unsigned i = 0; i < 48 && cap >= 0x40; ++i) {
		const uint32_t hdr = pci->configRead32(cap);
		if (hdr == 0xFFFFFFFFU) break;
		if ((hdr & 0xFFU) == 0x01U) return cap;
		const uint8_t next = static_cast<uint8_t>((hdr >> 8) & 0xFCU);
		if (next == 0 || next == cap) break;
		cap = next;
	}
	return 0;
}

int MbeSmcSensors::getPciDevPmState(uint16_t vid, uint16_t did) {
	int state = -1;
	if (OSDictionary *pm = IOService::serviceMatching("IOPCIDevice")) {
		if (OSIterator *it = IOService::getMatchingServices(pm)) {
			while (OSObject *obj = it->getNextObject()) {
				if (auto *pci = OSDynamicCast(IOPCIDevice, obj)) {
					const uint32_t id = pci->configRead32(0x00);
					if ((id & 0xFFFFU) == vid && ((id >> 16) & 0xFFFFU) == did) {
						const uint8_t cap = findPciPmCap(pci);
						if (cap) {
							state = static_cast<int>(pci->configRead16(cap + 4U) & 3U);
						}
						break;
					}
				}
			}
			it->release();
		}
		pm->release();
	}
	return state;
}

int MbeSmcSensors::setMmioPl1Pl2Mw(uint32_t pl1Mw, uint32_t pl2Mw) {
	if (pl1Mw < 5000U || pl1Mw > 28000U) return EINVAL;
	if (pl2Mw < pl1Mw) pl2Mw = pl1Mw;
	if (pl2Mw > 30000U) pl2Mw = 30000U;
	ensureMchbar();
	if (fMchbarPhys == 0) return ENXIO;
	uint32_t lo = 0, hi = 0;
	if (!readMmio32(fMchbarPhys + 0x59A0ULL, lo) || !readMmio32(fMchbarPhys + 0x59A4ULL, hi)) {
		return EIO;
	}
	if ((hi & (1U << 31)) != 0) {
		SMCLOG("MCHBAR +0x59A0 is locked (hi=0x%08x)", hi);
		return EACCES;
	}
	const uint32_t pl1Raw = static_cast<uint32_t>(((static_cast<uint64_t>(pl1Mw) << fRaplPowerShift) + 500ULL) / 1000ULL) & 0x7FFFU;
	const uint32_t pl2Raw = static_cast<uint32_t>(((static_cast<uint64_t>(pl2Mw) << fRaplPowerShift) + 500ULL) / 1000ULL) & 0x7FFFU;
	const uint32_t newLo = (lo & ~0x7FFFU) | pl1Raw | (1U << 15) | (1U << 16);
	const uint32_t newHi = (hi & ~0x7FFFU) | pl2Raw | (1U << 15);
	if (!writeMmio32(fMchbarPhys + 0x59A0ULL, newLo) || !writeMmio32(fMchbarPhys + 0x59A4ULL, newHi)) {
		return EIO;
	}
	fAppliedPl1Mw = pl1Mw;
	SMCLOG("updated MCHBAR+0x59A0 PL1=%umW PL2=%umW (lo: 0x%08x->0x%08x hi: 0x%08x->0x%08x)",
	       pl1Mw, pl2Mw, lo, newLo, hi, newHi);
	return 0;
}

int MbeSmcSensors::setPowerMode(uint32_t mode) {
	if (mode > kPowerModePerf) return EINVAL;
	if (fNoImokBootArg && mode != kPowerModeQuiet) return EPERM;
	fPowerMode = mode;
	fThermalThrottled = false;

	if (mode == kPowerModeQuiet) {
		if (fLock) {
			IOLockLock(fLock);
			fImokAuto = false;
			if (fImokCall) thread_call_cancel(fImokCall);
			IOLockUnlock(fLock);
		}
		(void)setMmioPl1Pl2Mw(10000U, 15000U);
		SMCLOG("power_mode -> 0 (Quiet <=10W, IMOK stopped)");
		return 0;
	}

	if (mode == kPowerModeBalanced) {
		(void)setMmioPl1Pl2Mw(15000U, 22000U);
	} else {
		(void)setMmioPl1Pl2Mw(25000U, 29000U);
	}
	(void)triggerImok(1U);
	if (fLock) {
		IOLockLock(fLock);
		fImokAuto = true;
		if (fAwake && !fStopping) scheduleImokLocked(kImokPeriodSec);
		IOLockUnlock(fLock);
	}
	SMCLOG("power_mode -> %u (%s, PL1=%umW, IMOK 30s active)",
	       mode, mode == kPowerModeBalanced ? "Balanced 15W" : "Performance 25W",
	       static_cast<unsigned>(fAppliedPl1Mw));
	return 0;
}

uint32_t MbeSmcSensors::getMmioPl1Mw() {
	ensureMchbar();
	if (fMchbarPhys == 0) return 0;
	uint32_t lo = 0;
	if (!readMmio32(fMchbarPhys + 0x59A0ULL, lo)) return 0;
	const uint64_t raw = lo & 0x7FFFULL;
	return static_cast<uint32_t>((raw * 1000ULL) >> fRaplPowerShift);
}

int MbeSmcSensors::setMmioPl1Mw(uint32_t pl1Mw) {
	const uint32_t pl2Mw = (pl1Mw + 8000U <= 30000U) ? (pl1Mw + 8000U) : 30000U;
	return setMmioPl1Pl2Mw(pl1Mw, pl2Mw);
}

static int sysctlInfoHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
	MbeSmcSensors *me = gInst;
	if (!me) return ENOENT;
	char *buf = static_cast<char *>(IOMalloc(1536));
	if (!buf) return ENOMEM;
	int n = me->formatInfo(buf, 1536);
	if (n < 0) n = 0;
	if (n > 1535) n = 1535;
	buf[n] = '\0';
	int err = SYSCTL_OUT(req, buf, static_cast<size_t>(n) + 1);
	IOFree(buf, 1536);
	return err;
}

static int sysctlMmioPl1Handler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
	MbeSmcSensors *me = gInst;
	if (!me) return ENOENT;
	int val = static_cast<int>(me->getMmioPl1Mw());
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err == 0 && req->newptr != USER_ADDR_NULL) {
		err = me->setMmioPl1Mw(static_cast<uint32_t>(val));
	}
	return err;
}

static int sysctlEcFwmdHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
	MbeSmcSensors *me = gInst;
	if (!me) return ENOENT;
	int val = me->getEcFwmd();
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err == 0 && req->newptr != USER_ADDR_NULL) {
		err = me->setEcFwmd(static_cast<uint8_t>(val));
	}
	return err;
}

static int sysctlImokHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
	MbeSmcSensors *me = gInst;
	if (!me) return ENOENT;
	int val = me->getImokCount();
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err == 0 && req->newptr != USER_ADDR_NULL) {
		err = me->triggerImok(static_cast<uint32_t>(val));
	}
	return err;
}

static int sysctlImokAutoHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
	MbeSmcSensors *me = gInst;
	if (!me) return ENOENT;
	int val = me->getImokAuto();
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err == 0 && req->newptr != USER_ADDR_NULL) {
		err = me->setImokAuto(val != 0);
	}
	return err;
}

static int sysctlEcTurboHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
	MbeSmcSensors *me = gInst;
	if (!me) return ENOENT;
	int val = me->getEcTurbo();
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err == 0 && req->newptr != USER_ADDR_NULL) {
		err = me->setEcTurbo(static_cast<uint8_t>(val));
	}
	return err;
}

static int sysctlEcSplvHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
	MbeSmcSensors *me = gInst;
	if (!me) return ENOENT;
	int val = me->getEcSplvCached();
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err == 0 && req->newptr != USER_ADDR_NULL) {
		err = me->callEcSplv(static_cast<uint32_t>(val));
	}
	return err;
}

static int sysctlBriefHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
	MbeSmcSensors *me = gInst;
	if (!me) return ENOENT;
	char buf[256];
	int n = me->formatBrief(buf, sizeof(buf));
	if (n < 0) n = 0;
	if (n >= static_cast<int>(sizeof(buf))) n = static_cast<int>(sizeof(buf)) - 1;
	buf[n] = '\0';
	return SYSCTL_OUT(req, buf, static_cast<size_t>(n) + 1);
}

static int sysctlPowerModeHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
	MbeSmcSensors *me = gInst;
	if (!me) return ENOENT;
	int val = me->getPowerMode();
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err == 0 && req->newptr != USER_ADDR_NULL) {
		err = me->setPowerMode(static_cast<uint32_t>(val));
	}
	return err;
}

static int sysctlCstateHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
	MbeSmcSensors *me = gInst;
	if (!me) return ENOENT;
	char *buf = static_cast<char *>(IOMalloc(768));
	if (!buf) return ENOMEM;
	const bool commitDelta = (req->oldptr != USER_ADDR_NULL);
	int n = me->formatCstate(buf, 768, commitDelta);
	if (n < 0) n = 0;
	if (n > 767) n = 767;
	buf[n] = '\0';
	int err = SYSCTL_OUT(req, buf, static_cast<size_t>(n) + 1);
	IOFree(buf, 768);
	return err;
}

SYSCTL_NODE(_debug, OID_AUTO, mbesmc, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "MbeSmcSensors diagnostics");
SYSCTL_PROC(_debug_mbesmc, OID_AUTO, info, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlInfoHandler, "A", "MbeSmcSensors live CPU/EC/Battery telemetry");
SYSCTL_PROC(_debug_mbesmc, OID_AUTO, brief, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlBriefHandler, "A", "MbeSmcSensors compact 1-line UI telemetry");
SYSCTL_PROC(_debug_mbesmc, OID_AUTO, cstate, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlCstateHandler, "A", "Live Package C2..C10 deltas and PCH PWRM LTR status");
SYSCTL_PROC(_debug_mbesmc, OID_AUTO, power_mode, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_ANYBODY,
            nullptr, 0, sysctlPowerModeHandler, "I", "Power mode: 0=Quiet(<=10W default), 1=Balanced(15W), 2=Perf(25W)");
SYSCTL_PROC(_debug_mbesmc, OID_AUTO, mmio_pl1_mw, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlMmioPl1Handler, "IU", "Read/write MCHBAR+0x59A0 PL1 limit in mW (5000..28000)");
SYSCTL_PROC(_debug_mbesmc, OID_AUTO, ec_fwmd, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlEcFwmdHandler, "I", "Read/write Wingtech EC FWMD performance mode (0..3)");
SYSCTL_PROC(_debug_mbesmc, OID_AUTO, imok, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlImokHandler, "I", "IMOK heartbeat count; write 1 to invoke IETM.IMOK(1) immediately");
SYSCTL_PROC(_debug_mbesmc, OID_AUTO, imok_auto, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlImokAutoHandler, "I", "Enable/disable automatic 30s IETM.IMOK(1) EC watchdog heartbeat");
SYSCTL_PROC(_debug_mbesmc, OID_AUTO, ec_turbo, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlEcTurboHandler, "I", "Read WTEC.OKTS / write WTEC.CWMD via GTUB/STUB");
SYSCTL_PROC(_debug_mbesmc, OID_AUTO, ec_splv, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlEcSplvHandler, "IU", "Write 0 for GCPL query or 1..4 for SPLV power level");

bool MbeSmcSensors::init(OSDictionary *dict) {
	if (!IOService::init(dict)) return false;
	fLock = IOLockAlloc();
	fAcpiLock = IOLockAlloc();
	return (fLock != nullptr && fAcpiLock != nullptr);
}

static IOPMPowerState kPowerStates[2] = {
	{ 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },                                    // 0: Sleep
	{ 1, kIOPMPowerOn, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },   // 1: Awake
};

IOReturn MbeSmcSensors::setPowerState(unsigned long powerStateOrdinal, IOService *) {
	if (!fLock) return kIOPMAckImplied;
	const bool awake = (powerStateOrdinal != 0);
	IOLockLock(fLock);
	const bool prev = fAwake;
	fAwake = awake;
	if (!awake) {
		if (fImokCall) thread_call_cancel(fImokCall);
	} else if (!prev && fImokAuto && !fStopping) {
		scheduleImokLocked(kImokWakeDelaySec);
	}
	IOLockUnlock(fLock);
	return kIOPMAckImplied;
}

bool MbeSmcSensors::start(IOService *provider) {
	char dummy[16];
	if (PE_parse_boot_argn("-mbesmcoff", dummy, sizeof(dummy))) {
		SMCLOG("disabled by -mbesmcoff");
		return false;
	}
	fDebug = PE_parse_boot_argn("-mbesmcdbg", dummy, sizeof(dummy));
	fNoImokBootArg = PE_parse_boot_argn("-mbesmc-no-imok", dummy, sizeof(dummy));
	// Safe power-saving default at boot: Mode 0 (Quiet <=10W, zero IMOK timer wakeups)
	fPowerMode = kPowerModeQuiet;
	fImokAuto  = false;

	if (!IOService::start(provider)) return false;

	const uint64_t ttarget = rdmsr64Safe(kMsrTemperatureTarget);
	const uint32_t tj = static_cast<uint32_t>((ttarget >> 16) & 0xFFU);
	fTjMax = (tj >= 70U && tj <= 115U) ? tj : 100U;

	const uint64_t raplUnit = rdmsr64Safe(kMsrRaplPowerUnit);
	fRaplPowerShift = static_cast<uint32_t>(raplUnit & 0x0FU);
	if (fRaplPowerShift > 8U) fRaplPowerShift = 3U;
	fRaplEnergyShift = static_cast<uint32_t>((raplUnit >> 8) & 0x1FU);
	if (fRaplEnergyShift == 0 || fRaplEnergyShift > 24U) fRaplEnergyShift = 14U;

	(void)readRaplMw(fRaplPkg);
	(void)readRaplMw(fRaplCore);
	(void)readRaplMw(fRaplGt);

	fRefreshCall = thread_call_allocate(&MbeSmcSensors::refreshThunk, this);
	fImokCall    = thread_call_allocate(&MbeSmcSensors::imokThunk, this);

	PMinit();
	if (IOService *pmRoot = getPMRootDomain()) {
		pmRoot->joinPMtree(this);
	} else {
		provider->joinPMtree(this);
	}
	registerPowerDriver(this, kPowerStates, 2);

	gInst = this;
	sysctl_register_oid(&sysctl__debug_mbesmc);
	sysctl_register_oid(&sysctl__debug_mbesmc_info);
	sysctl_register_oid(&sysctl__debug_mbesmc_brief);
	sysctl_register_oid(&sysctl__debug_mbesmc_cstate);
	sysctl_register_oid(&sysctl__debug_mbesmc_power_mode);
	sysctl_register_oid(&sysctl__debug_mbesmc_mmio_pl1_mw);
	sysctl_register_oid(&sysctl__debug_mbesmc_ec_fwmd);
	sysctl_register_oid(&sysctl__debug_mbesmc_imok);
	sysctl_register_oid(&sysctl__debug_mbesmc_imok_auto);
	sysctl_register_oid(&sysctl__debug_mbesmc_ec_turbo);
	sysctl_register_oid(&sysctl__debug_mbesmc_ec_splv);

	registerVsmcKeys();

	setProperty("MbeSmcVersion", kDriverVersion);
	setProperty("CpuTjMax", static_cast<unsigned long long>(fTjMax), 32);
	setProperty("RaplEnergyShift", static_cast<unsigned long long>(fRaplEnergyShift), 32);
	setProperty("DefaultPowerMode", static_cast<unsigned long long>(fPowerMode), 32);
	registerService();

	SMCLOG("started v%s (TjMax=%uC raplShift=%u keys=%u mode=%u default Quiet<=10W)",
	       kDriverVersion, fTjMax, fRaplEnergyShift, fValCount, static_cast<unsigned>(fPowerMode));
	return true;
}

void MbeSmcSensors::stop(IOService *provider) {
	fStopping = true;
	PMstop();
	if (fImokCall) {
		thread_call_cancel_wait(fImokCall);
		thread_call_free(fImokCall);
		fImokCall = nullptr;
	}
	if (fRefreshCall) {
		thread_call_cancel_wait(fRefreshCall);
		thread_call_free(fRefreshCall);
		fRefreshCall = nullptr;
	}
	if (fVsmcNotifier) {
		fVsmcNotifier->remove();
		fVsmcNotifier = nullptr;
	}
	if (gInst == this) {
		sysctl_unregister_oid(&sysctl__debug_mbesmc_ec_splv);
		sysctl_unregister_oid(&sysctl__debug_mbesmc_ec_turbo);
		sysctl_unregister_oid(&sysctl__debug_mbesmc_imok_auto);
		sysctl_unregister_oid(&sysctl__debug_mbesmc_imok);
		sysctl_unregister_oid(&sysctl__debug_mbesmc_ec_fwmd);
		sysctl_unregister_oid(&sysctl__debug_mbesmc_mmio_pl1_mw);
		sysctl_unregister_oid(&sysctl__debug_mbesmc_power_mode);
		sysctl_unregister_oid(&sysctl__debug_mbesmc_cstate);
		sysctl_unregister_oid(&sysctl__debug_mbesmc_brief);
		sysctl_unregister_oid(&sysctl__debug_mbesmc_info);
		sysctl_unregister_oid(&sysctl__debug_mbesmc);
		gInst = nullptr;
	}
	OSSafeReleaseNULL(fIetm);
	OSSafeReleaseNULL(fWtec);
	IOService::stop(provider);
}

void MbeSmcSensors::free() {
	if (fAcpiLock) {
		IOLockFree(fAcpiLock);
		fAcpiLock = nullptr;
	}
	if (fLock) {
		IOLockFree(fLock);
		fLock = nullptr;
	}
	IOService::free();
}

extern "C" {
kern_return_t MbeSmcSensors_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t MbeSmcSensors_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
