// SPDX-License-Identifier: MIT
// MbeIpu6Cam.cpp — Pure IOKit PCI Driver for Intel IPU6EP (8086:465D)
// on Huawei MateBook E 2023 (DRR-WXX, Alder Lake-U i7-1260U, SSID 1EC9:3E65).
//
// Phase 1 (v0.1.0):
//  - Pure IOKit (zero Lilu dependency, zero Lilu trampoline usage)
//  - Attaches to \_SB.PC00.IPU0 (PCI 00:05.0, 8086:465D), keeping mb_pcid3 off IPU0
//  - Reads IPU6 Buttress status (BTRS_CTRL, PWR_STATE, SECURITY_CTL, SKU, CSE2IU)
//  - Dynamically parses live BIOS ACPI resources for IPU0, LNK0 (HYV0846 / HI846),
//    LNK1 (SSE5364 / S5K3L6 + DW9714), DSC0/DSC1 (INT3472), FLM1 (AWDZ3642), ICLK
//  - Maps INT3472 GPIO pins via \_SB.GINF / \_SB.GADR to exact PADCFG0 physical addrs
//  - Powers on each sensor via INT3472 sequence + IMGCLKOUT 19.2 MHz, wakes its LPSS
//    DesignWare I2C controller from D3, reads HI846 (0x0846) & S5K3L6 (0x30C6) Chip IDs
//    plus auxiliary I2C ACKs (DW9714 VCM / EEPROM), then powers off cleanly & restores D3.
//  - Boot-args:
//      -mbeipuoff        : completely disable driver (do not attach to IPU0)
//      -mbeipu-acpi-only : parse ACPI & read IPU0 BAR0 only (do not touch GPIO/ICLK/I2C)

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <stdarg.h>
#include <sys/sysctl.h>

#include "MbeIpu6Fw.h"
#include "MbeIpu6Regs.h"
#include "MbeIpu6SensorTables.h"
#include "MbeIpu6UserClient.h"

#define CLOG(fmt, ...) IOLog("MbeIpu6Cam: " fmt "\n", ##__VA_ARGS__)

namespace {

constexpr const char *kDriverVersion = "0.5.1-d3pm";
constexpr size_t kAcpiLogCap  = 16384;
constexpr size_t kProbeLogCap = 16384;
constexpr size_t kFwLogBufCap = 32768;
constexpr size_t kInfoBufCap  = 2048;

constexpr uint32_t kMaxI2cRes   = 12;
constexpr uint32_t kMaxGpioRes  = 8;
constexpr uint32_t kMaxGpclGrps = 18;

IOPMPowerState kPowerStates[2] = {
	{ kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ kIOPMPowerStateVersion1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
};

static inline uint32_t mmioRead32(volatile uint8_t *base, uint32_t off) {
	return *reinterpret_cast<volatile uint32_t *>(base + off);
}

static inline void mmioWrite32(volatile uint8_t *base, uint32_t off, uint32_t val) {
	*reinterpret_cast<volatile uint32_t *>(base + off) = val;
}

static inline uint16_t readLE16(const uint8_t *p) {
	return static_cast<uint16_t>(static_cast<uint32_t>(p[0]) |
	                             (static_cast<uint32_t>(p[1]) << 8));
}

static inline uint32_t readLE32(const uint8_t *p) {
	return static_cast<uint32_t>(p[0]) |
	       (static_cast<uint32_t>(p[1]) << 8) |
	       (static_cast<uint32_t>(p[2]) << 16) |
	       (static_cast<uint32_t>(p[3]) << 24);
}

static size_t safeStrlen(const char *s, size_t maxLen) {
	if (!s) return 0;
	size_t n = 0;
	while (n < maxLen && s[n] != '\0') ++n;
	return n;
}

static bool strEq(const char *a, const char *b) {
	if (!a || !b) return false;
	while (*a && *b) {
		if (*a != *b) return false;
		++a;
		++b;
	}
	return *a == *b;
}

static void strCopy(char *dst, size_t dstCap, const char *src) {
	if (!dst || dstCap == 0) return;
	if (!src) { dst[0] = '\0'; return; }
	size_t i = 0;
	while (i + 1 < dstCap && src[i] != '\0') {
		dst[i] = src[i];
		++i;
	}
	dst[i] = '\0';
}

struct LogBuf {
	char *data;
	size_t cap;
	size_t len;

	void reset() {
		len = 0;
		if (data && cap > 0) data[0] = '\0';
	}

	void appendf(const char *fmt, ...) __attribute__((format(printf, 2, 3))) {
		if (!data || cap == 0 || len + 1 >= cap) return;
		va_list ap;
		va_start(ap, fmt);
		int n = vsnprintf(data + len, cap - len, fmt, ap);
		va_end(ap);
		if (n > 0) {
			size_t add = static_cast<size_t>(n);
			if (len + add >= cap) len = cap - 1;
			else len += add;
		}
	}
};

static bool readPhys32(uint64_t phys, uint32_t *outVal) {
	if (!phys || !outVal) return false;
	IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
	    static_cast<IOPhysicalAddress>(phys), 4, kIODirectionIn);
	if (!md) return false;
	const size_t got = md->readBytes(0, outVal, 4);
	md->release();
	return got == 4;
}

static bool writePhys32(uint64_t phys, uint32_t val) {
	if (!phys) return false;
	IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
	    static_cast<IOPhysicalAddress>(phys), 4, kIODirectionOut);
	if (!md) return false;
	const size_t put = md->writeBytes(0, &val, 4);
	md->release();
	return put == 4;
}

static uint8_t findPmCapOffset(IOPCIDevice *pci) {
	if (!pci) return 0;
	const uint16_t sts = pci->configRead16(0x06);
	if ((sts & (1u << 4)) == 0) return 0;
	uint8_t cap = static_cast<uint8_t>(pci->configRead8(0x34) & 0xFCu);
	for (unsigned i = 0; i < 48 && cap >= 0x40; ++i) {
		const uint32_t hdr = pci->configRead32(cap);
		if (hdr == 0xFFFFFFFFu) break;
		if ((hdr & 0xFFu) == 0x01u) return cap;
		const uint8_t next = static_cast<uint8_t>((hdr >> 8) & 0xFCu);
		if (next == 0 || next == cap) break;
		cap = next;
	}
	return 0;
}

// Create 16-byte ACPI ToUUID() mixed-endian OSData
static OSData *makeAcpiUuid(uint32_t d1, uint16_t d2, uint16_t d3,
                            uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3,
                            uint8_t b4, uint8_t b5, uint8_t b6, uint8_t b7) {
	uint8_t raw[16];
	raw[0]  = static_cast<uint8_t>(d1 & 0xFFu);
	raw[1]  = static_cast<uint8_t>((d1 >> 8) & 0xFFu);
	raw[2]  = static_cast<uint8_t>((d1 >> 16) & 0xFFu);
	raw[3]  = static_cast<uint8_t>((d1 >> 24) & 0xFFu);
	raw[4]  = static_cast<uint8_t>(d2 & 0xFFu);
	raw[5]  = static_cast<uint8_t>((d2 >> 8) & 0xFFu);
	raw[6]  = static_cast<uint8_t>(d3 & 0xFFu);
	raw[7]  = static_cast<uint8_t>((d3 >> 8) & 0xFFu);
	raw[8]  = b0; raw[9]  = b1; raw[10] = b2; raw[11] = b3;
	raw[12] = b4; raw[13] = b5; raw[14] = b6; raw[15] = b7;
	return OSData::withBytes(raw, sizeof(raw));
}

// Evaluate ACPI _DSM(uuid, rev, func, arg3ArrayOrNull)
static IOReturn evalDsm(IOACPIPlatformDevice *dev, OSData *uuid, uint32_t rev,
                        uint32_t func, OSArray *arg3, OSObject **outObj) {
	if (!dev || !uuid) return kIOReturnBadArgument;
	OSNumber *nRev  = OSNumber::withNumber(static_cast<unsigned long long>(rev), 32);
	OSNumber *nFunc = OSNumber::withNumber(static_cast<unsigned long long>(func), 32);
	OSArray  *empty = arg3 ? nullptr : OSArray::withCapacity(1);
	if (!nRev || !nFunc || (!arg3 && !empty)) {
		OSSafeReleaseNULL(nRev);
		OSSafeReleaseNULL(nFunc);
		OSSafeReleaseNULL(empty);
		return kIOReturnNoMemory;
	}
	OSObject *params[4] = { uuid, nRev, nFunc, arg3 ? arg3 : empty };
	IOReturn r = dev->evaluateObject("_DSM", outObj, params, 4);
	nRev->release();
	nFunc->release();
	if (empty) empty->release();
	return r;
}

static IOACPIPlatformDevice *findAcpiDeviceByName(const char *name) {
	OSDictionary *matching = IOService::serviceMatching("IOACPIPlatformDevice");
	if (!matching) return nullptr;
	OSIterator *iter = IOService::getMatchingServices(matching);
	matching->release();
	if (!iter) return nullptr;
	IOACPIPlatformDevice *found = nullptr;
	while (OSObject *obj = iter->getNextObject()) {
		IOACPIPlatformDevice *acpi = OSDynamicCast(IOACPIPlatformDevice, obj);
		if (!acpi) continue;
		const char *n = acpi->getName();
		if (n && strEq(n, name)) {
			found = acpi;
			found->retain();
			break;
		}
	}
	iter->release();
	return found;
}

static IOACPIPlatformDevice *findAcpiAncestorWithMethod(IOACPIPlatformDevice *start, const char *method) {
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

static IOPCIDevice *findLpssI2cPci(int busIdx) {
	if (busIdx < 0 || busIdx >= 8) return nullptr;
	const uint32_t wantId = (static_cast<uint32_t>(mbeipu::kAdlI2cDid[busIdx]) << 16) | 0x8086u;
	OSDictionary *matching = IOService::serviceMatching("IOPCIDevice");
	if (!matching) return nullptr;
	OSIterator *iter = IOService::getMatchingServices(matching);
	matching->release();
	if (!iter) return nullptr;
	IOPCIDevice *found = nullptr;
	while (OSObject *obj = iter->getNextObject()) {
		IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, obj);
		if (!pci) continue;
		if (pci->configRead32(0x00) == wantId) {
			found = pci;
			found->retain();
			break;
		}
	}
	iter->release();
	return found;
}

// Parse "...I2C5" -> 5, or -1 if not matched
static int parseI2cBusIndex(const char *path) {
	if (!path) return -1;
	const size_t len = safeStrlen(path, 64);
	for (size_t i = 0; i + 3 < len; ++i) {
		if (path[i] == 'I' && path[i + 1] == '2' && path[i + 2] == 'C' &&
		    path[i + 3] >= '0' && path[i + 3] <= '7') {
			return static_cast<int>(path[i + 3] - '0');
		}
	}
	return -1;
}

static const char *int3472TypeName(uint8_t t) {
	switch (t) {
	case mbeipu::kInt3472GpioReset:       return "RESET";
	case mbeipu::kInt3472GpioPowerdown:   return "POWERDOWN";
	case mbeipu::kInt3472GpioPowerEnable: return "POWER_EN";
	case mbeipu::kInt3472GpioClkEnable:   return "CLK_EN";
	case mbeipu::kInt3472GpioPrivacyLed:  return "PRIV_LED";
	default:                              return "UNKNOWN";
	}
}

static const char *vcmTypeName(uint8_t v) {
	static const char *const kNames[] = {
		"none", "ad5823", "dw9714", "ad5816", "dw9719",
		"dw9718", "dw9806b", "wv517s", "lc898122xa", "lc898212axb"
	};
	if (v < sizeof(kNames) / sizeof(kNames[0])) return kNames[v];
	return "other";
}

// ---- Parsed ACPI Data Structures ----
struct GpclEntry {
	bool     valid;
	uint32_t padCount;
	uint32_t acpiBase;
	uint64_t padCfgBasePhys;
};

struct ParsedI2cRes {
	uint8_t  addr7;
	int8_t   busIdx;       // 0..7 or -1
	uint32_t speedHz;
	uint8_t  dsmType;      // from LNK._DSM 5815c5c8 (0=sensor, 1=vcm, 2=eeprom, 0xFF=unknown)
	char     controller[32];
};

struct ParsedGpioRes {
	uint16_t acpiPin;
	uint8_t  connType;     // 0=GpioInt, 1=GpioIo
	uint8_t  dsmType;      // INT3472 type (0x00/0x01/0x0B/0x0C/0x0D) or 0xFF
	uint8_t  dsmPin;
	uint8_t  dsmInitVal;
	uint8_t  sensorOnVal;  // physical level when sensor is ON (1=HIGH, 0=LOW)
	bool     dsmValid;
	int8_t   gpclGroup;    // 0..17 or -1
	uint16_t padIdx;
	uint64_t padCfg0Phys;
	uint32_t padCfgInitial;
	uint32_t padCfgOn;
	uint32_t padCfgOff;
	char     controller[24];
};

struct ParsedDsc {
	char     name[8];
	bool     found;
	uint32_t sta;
	bool     hasCldb;
	mbeipu::Int3472Cldb cldb;
	uint32_t dsmGpioCount;
	bool     dsmClkSupported;
	uint32_t gpioCount;
	ParsedGpioRes gpios[kMaxGpioRes];
};

struct ParsedLink {
	char     name[8];
	bool     found;
	uint32_t sta;
	char     hid[16];
	char     ddn[24];
	char     moduleId[24];
	bool     hasSsdb;
	mbeipu::IpuSensorSsdb ssdb;
	uint32_t i2cCount;
	ParsedI2cRes i2cs[kMaxI2cRes];
	uint32_t gpioCount;
	ParsedGpioRes gpios[kMaxGpioRes];

	// Probe results
	bool     probed;
	bool     chipIdOk;
	uint16_t chipId;
	uint16_t chipRev;
	uint32_t lastTxAbrt;
	uint8_t  auxAckMask;
	uint8_t  auxReadByte[kMaxI2cRes];
};

struct Ipu6HwState {
	bool     mapped;
	uint16_t vid;
	uint16_t did;
	uint16_t svid;
	uint16_t sdid;
	uint8_t  revId;
	uint8_t  pmCap;
	uint16_t cmdBefore;
	uint16_t pmcsrBefore;
	uint64_t bar0Phys;
	uint64_t bar0Len;
	uint32_t btrsCtrl;
	uint32_t isFreqCtl;
	uint32_t pwrState;
	uint32_t cameraMask;
	uint32_t isrStatus;
	uint32_t securityCtl;
	uint32_t sku;
	uint32_t cse2IuDb0;
	uint32_t cse2IuData0;
	uint32_t cse2IuCsr;
	uint32_t dsm9aFn1;
	uint32_t dsm9aFn2;
	uint32_t dsm71Fn1;
	uint32_t dsm71Fn2;
};

// ---- DesignWare LPSS I2C Polling Helper ----
struct DwI2cSession {
	IOPCIDevice        *pci;
	IOMemoryMap        *map;
	volatile uint8_t   *base;
	uint8_t             pmCap;
	uint16_t            cmdBefore;
	uint16_t            pmcsrBefore;
	uint32_t            compType;
	uint32_t            lpssClk;
	uint32_t            lpssRstBefore;
	uint32_t            lpssRstAfter;
	uint32_t            lpssCaps;
	uint32_t            lastTxAbrt;
	bool                active;

	void initZero() {
		pci = nullptr; map = nullptr; base = nullptr;
		pmCap = 0; cmdBefore = 0; pmcsrBefore = 0;
		compType = 0; lpssClk = 0; lpssRstBefore = 0;
		lpssRstAfter = 0; lpssCaps = 0; lastTxAbrt = 0;
		active = false;
	}

	bool openBus(int busIdx, LogBuf *log) {
		initZero();
		if (busIdx <= 0 || busIdx >= 8) {
			if (log) log->appendf("  [I2C] refusing busIdx=%d (I2C0 reserved for audio FS2119 or invalid)\n", busIdx);
			return false;
		}
		pci = findLpssI2cPci(busIdx);
		if (!pci) {
			if (log) log->appendf("  [I2C%d] PCI device 8086:%04x not found\n", busIdx, mbeipu::kAdlI2cDid[busIdx]);
			return false;
		}
		pmCap = findPmCapOffset(pci);
		cmdBefore = pci->configRead16(0x04);
		pmcsrBefore = pmCap ? pci->configRead16(pmCap + 4u) : 0;
		const uint32_t dBefore = pmcsrBefore & 3u;
		if (pmCap && dBefore != 0) {
			pci->configWrite16(pmCap + 4u, static_cast<uint16_t>(pmcsrBefore & ~3u));
			IOSleep(10);
		}
		pci->setMemoryEnable(true);
		map = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
		if (!map) {
			if (log) log->appendf("  [I2C%d] mapDeviceMemory BAR0 failed\n", busIdx);
			closeBus();
			return false;
		}
		base = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
		lpssRstBefore = mmioRead32(base, mbeipu::kLpssResets);
		if ((lpssRstBefore & 0x07u) != 0x07u) {
			mmioWrite32(base, mbeipu::kLpssResets, lpssRstBefore | 0x07u);
			IOSleep(5);
		}
		lpssRstAfter = mmioRead32(base, mbeipu::kLpssResets);
		lpssClk      = mmioRead32(base, mbeipu::kLpssClockParams);
		lpssCaps     = mmioRead32(base, mbeipu::kLpssCaps);
		compType     = mmioRead32(base, mbeipu::kIcCompType);

		if (log) {
			log->appendf("  [I2C%d] DID=%04x D%u->D0 bar0=0x%llx rst=%02x->%02x clk=0x%08x caps=0x%08x comp=0x%08x\n",
			             busIdx, mbeipu::kAdlI2cDid[busIdx], dBefore,
			             static_cast<unsigned long long>(map->getPhysicalAddress()),
			             lpssRstBefore, lpssRstAfter, lpssClk, lpssCaps, compType);
		}
		if (compType != mbeipu::kDwCompTypeMagic) {
			if (log) log->appendf("  [I2C%d] unexpected DW COMP_TYPE (expect 0x44570140)\n", busIdx);
			closeBus();
			return false;
		}
		active = true;
		return true;
	}

	void closeBus() {
		if (base && active) {
			dwDisable();
		}
		OSSafeReleaseNULL(map);
		base = nullptr;
		if (pci) {
			if ((cmdBefore & 0x0002u) == 0) {
				pci->setMemoryEnable(false);
			}
			if (pmCap && (pmcsrBefore & 3u) != 0) {
				const uint16_t cur = pci->configRead16(pmCap + 4u);
				pci->configWrite16(pmCap + 4u, static_cast<uint16_t>((cur & ~3u) | (pmcsrBefore & 3u)));
				IOSleep(2);
			}
			OSSafeReleaseNULL(pci);
		}
		active = false;
	}

	bool dwDisable() {
		mmioWrite32(base, mbeipu::kIcEnable, 0);
		for (int i = 0; i < 1000; ++i) {
			if ((mmioRead32(base, mbeipu::kIcEnableStatus) & 1u) == 0) return true;
			IODelay(10);
		}
		return false;
	}

	bool dwEnable() {
		mmioWrite32(base, mbeipu::kIcEnable, 1);
		for (int i = 0; i < 1000; ++i) {
			if ((mmioRead32(base, mbeipu::kIcEnableStatus) & 1u) != 0) return true;
			IODelay(10);
		}
		return false;
	}

	bool dwConfigure(uint8_t addr7, bool fastMode) {
		lastTxAbrt = 0;
		if (!dwDisable()) return false;
		mmioWrite32(base, mbeipu::kIcIntrMask, 0);
		const uint32_t spd = fastMode ? mbeipu::kIcConSpeedFast : mbeipu::kIcConSpeedStd;
		mmioWrite32(base, mbeipu::kIcCon,
		            mbeipu::kIcConMaster | spd | mbeipu::kIcConRestartEn | mbeipu::kIcConSlaveDisable);
		if (fastMode) {
			mmioWrite32(base, mbeipu::kIcFsSclHcnt, 0x60u);
			mmioWrite32(base, mbeipu::kIcFsSclLcnt, 0xD4u);
		} else {
			mmioWrite32(base, mbeipu::kIcSsSclHcnt, 0x1B0u);
			mmioWrite32(base, mbeipu::kIcSsSclLcnt, 0x1F0u);
		}
		mmioWrite32(base, mbeipu::kIcSdaHold, 0x28u);
		mmioWrite32(base, mbeipu::kIcTar, addr7 & 0x7Fu);
		(void)mmioRead32(base, mbeipu::kIcClrIntr);
		(void)mmioRead32(base, mbeipu::kIcClrTxAbrt);
		return dwEnable();
	}

	bool waitIdle() {
		for (int i = 0; i < 5000; ++i) {
			const uint32_t raw = mmioRead32(base, mbeipu::kIcRawIntrStat);
			if (raw & mbeipu::kIcIntrTxAbrt) {
				lastTxAbrt = mmioRead32(base, mbeipu::kIcTxAbrtSource);
				(void)mmioRead32(base, mbeipu::kIcClrTxAbrt);
				return false;
			}
			const uint32_t st = mmioRead32(base, mbeipu::kIcStatus);
			if ((st & mbeipu::kIcStatusTfe) && !(st & mbeipu::kIcStatusMstAct)) {
				return true;
			}
			IODelay(10);
		}
		lastTxAbrt = 0xDEAD0001u;
		return false;
	}

	bool readReg16(uint8_t addr7, uint16_t reg, uint8_t *rxBuf, size_t rxLen, bool fastMode = true) {
		if (!active || !rxBuf || rxLen == 0 || rxLen > 8) return false;
		if (!dwConfigure(addr7, fastMode)) return false;

		// Write 16-bit big-endian register address without STOP
		mmioWrite32(base, mbeipu::kIcDataCmd, (reg >> 8) & 0xFFu);
		mmioWrite32(base, mbeipu::kIcDataCmd, reg & 0xFFu);

		// Issue rxLen READ commands (first with RESTART, last with STOP)
		for (size_t i = 0; i < rxLen; ++i) {
			uint32_t cmd = mbeipu::kIcCmdRead;
			if (i == 0) cmd |= mbeipu::kIcCmdRestart;
			if (i + 1 == rxLen) cmd |= mbeipu::kIcCmdStop;
			mmioWrite32(base, mbeipu::kIcDataCmd, cmd);
		}

		for (size_t idx = 0; idx < rxLen; ++idx) {
			bool got = false;
			for (int t = 0; t < 5000; ++t) {
				if (mmioRead32(base, mbeipu::kIcRawIntrStat) & mbeipu::kIcIntrTxAbrt) {
					lastTxAbrt = mmioRead32(base, mbeipu::kIcTxAbrtSource);
					(void)mmioRead32(base, mbeipu::kIcClrTxAbrt);
					dwDisable();
					return false;
				}
				if (mmioRead32(base, mbeipu::kIcStatus) & mbeipu::kIcStatusRfne) {
					rxBuf[idx] = static_cast<uint8_t>(mmioRead32(base, mbeipu::kIcDataCmd) & 0xFFu);
					got = true;
					break;
				}
				IODelay(10);
			}
			if (!got) {
				lastTxAbrt = 0xDEAD0002u;
				dwDisable();
				return false;
			}
		}

		const bool ok = waitIdle();
		dwDisable();
		return ok;
	}

	// Non-destructive 1-byte read ACK probe (safe for VCM / EEPROM detection)
	bool probeReadByte(uint8_t addr7, uint8_t *outByte, bool fastMode = true) {
		if (!active) return false;
		if (!dwConfigure(addr7, fastMode)) return false;
		mmioWrite32(base, mbeipu::kIcDataCmd, mbeipu::kIcCmdRead | mbeipu::kIcCmdStop);
		bool got = false;
		uint8_t val = 0;
		for (int t = 0; t < 5000; ++t) {
			if (mmioRead32(base, mbeipu::kIcRawIntrStat) & mbeipu::kIcIntrTxAbrt) {
				lastTxAbrt = mmioRead32(base, mbeipu::kIcTxAbrtSource);
				(void)mmioRead32(base, mbeipu::kIcClrTxAbrt);
				dwDisable();
				return false;
			}
			if (mmioRead32(base, mbeipu::kIcStatus) & mbeipu::kIcStatusRfne) {
				val = static_cast<uint8_t>(mmioRead32(base, mbeipu::kIcDataCmd) & 0xFFu);
				got = true;
				break;
			}
			IODelay(10);
		}
		if (!got) {
			lastTxAbrt = 0xDEAD0003u;
			dwDisable();
			return false;
		}
		const bool ok = waitIdle();
		dwDisable();
		if (ok && outByte) *outByte = val;
		return ok;
	}

	bool writeBytes(uint8_t addr7, const uint8_t *txBuf, size_t txLen, bool fastMode = true) {
		if (!active || !txBuf || txLen == 0 || txLen > 8) return false;
		if (!dwConfigure(addr7, fastMode)) return false;
		for (size_t i = 0; i < txLen; ++i) {
			uint32_t cmd = txBuf[i];
			if (i + 1 == txLen) cmd |= mbeipu::kIcCmdStop;
			mmioWrite32(base, mbeipu::kIcDataCmd, cmd);
		}
		const bool ok = waitIdle();
		dwDisable();
		return ok;
	}

	bool writeReg16(uint8_t addr7, uint16_t reg, uint16_t val, uint8_t valSize, bool fastMode = true) {
		uint8_t tx[4];
		tx[0] = static_cast<uint8_t>((reg >> 8) & 0xFFu);
		tx[1] = static_cast<uint8_t>(reg & 0xFFu);
		size_t len = 3u;
		if (valSize == 1u) {
			tx[2] = static_cast<uint8_t>(val & 0xFFu);
			len = 3u;
		} else {
			tx[2] = static_cast<uint8_t>((val >> 8) & 0xFFu);
			tx[3] = static_cast<uint8_t>(val & 0xFFu);
			len = 4u;
		}
		return writeBytes(addr7, tx, len, fastMode);
	}

	bool writeRegTable(uint8_t addr7, const mbeipu::SensorReg *regs, size_t count,
	                   uint32_t *failedIdx = nullptr, bool fastMode = true) {
		if (!active || !regs || count == 0) return false;
		if (!dwConfigure(addr7, fastMode)) {
			if (failedIdx) *failedIdx = 0;
			return false;
		}
		for (size_t i = 0; i < count; ++i) {
			const mbeipu::SensorReg &r = regs[i];
			mmioWrite32(base, mbeipu::kIcDataCmd, (r.addr >> 8) & 0xFFu);
			mmioWrite32(base, mbeipu::kIcDataCmd, r.addr & 0xFFu);
			if (r.size == 1u) {
				mmioWrite32(base, mbeipu::kIcDataCmd, (r.val & 0xFFu) | mbeipu::kIcCmdStop);
			} else {
				mmioWrite32(base, mbeipu::kIcDataCmd, (r.val >> 8) & 0xFFu);
				mmioWrite32(base, mbeipu::kIcDataCmd, (r.val & 0xFFu) | mbeipu::kIcCmdStop);
			}
			if (!waitIdle()) {
				dwDisable();
				if (failedIdx) *failedIdx = static_cast<uint32_t>(i);
				return false;
			}
			if (r.delayUs > 0) {
				IODelay(r.delayUs);
			}
		}
		dwDisable();
		return true;
	}
};

} // namespace

// ---- Main Pure IOKit Driver Class ----
class MbeIpu6UserClient;

class MbeIpu6Cam : public IOService {
	OSDeclareDefaultStructors(MbeIpu6Cam)

private:
	IOPCIDevice        *fPCI       = nullptr;
	IOMemoryMap        *fIpuMap    = nullptr;
	volatile uint8_t   *fIpuRegs   = nullptr;
	IOLock             *fLock      = nullptr;
	thread_call_t       fWorker    = nullptr;
	thread_call_t       fWakeD3Call = nullptr;

	bool                fAcpiOnly  = false;
	bool                fNoIdleD3  = false;
	bool                fIpuInD3   = false;
	bool                fStopping  = false;
	bool                fSleeping  = false;
	bool                fRunDone   = false;
	uint32_t            fRunCount  = 0;
	uint32_t            fD3EnterCount  = 0;
	uint32_t            fD0WakeCount   = 0;
	uint32_t            fD0ReauthCount = 0;
	uint32_t            fSleepCount    = 0;
	uint32_t            fWakeCount     = 0;
	uint16_t            fLastPciCmd    = 0;
	uint16_t            fLastPmcsr     = 0;

	Ipu6HwState         fIpu6 {};
	GpclEntry           fGpcl[kMaxGpclGrps] {};
	uint32_t            fGpclValidCount = 0;
	uint64_t            fIclkBasePhys   = 0;

	ParsedDsc           fDsc[2] {};
	ParsedLink          fLnk[2] {};
	ParsedLink          fFlm1 {};

	LogBuf              fAcpiLog  { nullptr, 0, 0 };
	LogBuf              fProbeLog { nullptr, 0, 0 };
	mbeipu::MbeIpu6Fw   fFw {};

	// Phase 3 live streaming state
	bool                fLiveActive     = false;
	uint32_t            fLiveCamId      = 0;
	uint32_t            fLiveCsiPort    = 0;
	uint32_t            fLiveMclkHz     = 19200000u;
	uint8_t             fLiveDscId      = 0;
	uint8_t             fLiveSensorAddr = 0;
	uint8_t             fLiveVcmAddr    = 0;
	DwI2cSession        fLiveI2c {};
	MbeIpu6UserClient  *fLiveOwner      = nullptr;

	// ACPI & hardware helpers
	void initGpclTableLocked(IOACPIPlatformDevice *sb);
	void resolveGpioPadLocked(ParsedGpioRes *g);
	void parseCrsBufferLocked(const uint8_t *buf, size_t len,
	                          ParsedI2cRes *i2cs, uint32_t *i2cCnt,
	                          ParsedGpioRes *gpios, uint32_t *gpioCnt);
	void parseIpu0AcpiLocked();
	void parseDscLocked(IOACPIPlatformDevice *sb, const char *name, ParsedDsc *out);
	void parseLinkLocked(const char *name, ParsedLink *out, bool isFlash);
	void dumpAcpiSummaryLocked();

	bool setGpioOutputLocked(ParsedGpioRes *g, bool high, bool recordOn);
	bool setDscClockLocked(const char *dscName, uint8_t clkIdx, bool enable, uint32_t mclkHz);
	void powerSensorLocked(ParsedDsc *dsc, uint32_t mclkHz, bool on, bool enablePrivLed = false);
	void probeSingleCameraLocked(ParsedLink *lnk);
	bool initSensorForCaptureLocked(DwI2cSession *i2c, uint32_t camId, uint8_t sensorAddr,
	                                uint8_t vcmAddr, uint32_t exposure, uint32_t gain,
	                                uint32_t vcmPos, bool fullRes);
	bool setSensorStreamingLocked(DwI2cSession *i2c, uint32_t camId, uint8_t sensorAddr,
	                              uint8_t vcmAddr, bool enable);
	void stopLiveStreamLocked(bool stopIsysToo);

	bool ensureIpu0D0Locked(const char *reason);
	void enterIpu0D3HotLocked(const char *reason, bool allowMmioSnapshot = true);
	bool ensureAuthAfterWakeLocked(const char *reason);
	void wakeIdleD3Worker();
	void readIpu6ButtressLocked();
	void updateRegistrySummaryLocked();

	static void workerThunk(thread_call_param_t p0, thread_call_param_t p1);
	static void wakeD3Thunk(thread_call_param_t p0, thread_call_param_t p1);

public:
	bool init(OSDictionary *dict = nullptr) override;
	void free() override;
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	IOReturn setPowerState(unsigned long state, IOService *whatDevice) override;

	void runPhase1Bringup(bool forceProbe = false);
	void formatInfo(char *buf, size_t len);
	void copyLog(bool isAcpi, char *buf, size_t len);
	void copyFwLog(char *buf, size_t len);

	// IOUserClient dispatch endpoints (called under fLock)
	IOReturn ucGetStatus(mbeipu::MbeIpuStatusOut *out);
	IOReturn ucLoadFwChunk(uint32_t offset, uint32_t totalSize, const uint8_t *bytes, uint32_t len);
	IOReturn ucAuthFw(mbeipu::MbeIpuStatusOut *out);
	IOReturn ucStartIsys(mbeipu::MbeIpuStatusOut *out);
	IOReturn ucStopIsys(mbeipu::MbeIpuStatusOut *out);
	IOReturn ucProbeSensors(mbeipu::MbeIpuStatusOut *out);
	IOReturn ucCaptureFrame(uint32_t camId, uint32_t numFrames, uint32_t exposure,
	                        uint32_t gain, uint32_t vcmPos, uint32_t fullRes,
	                        mbeipu::MbeIpuCaptureInfoOut *out);
	IOReturn ucReadFrameChunk(uint32_t offset, uint32_t len, uint8_t *outBuf, uint32_t *outCopied);
	IOReturn ucStreamStart(MbeIpu6UserClient *client, uint32_t camId, uint32_t fullRes,
	                       uint32_t exposure, uint32_t gain, uint32_t vcmPos,
	                       mbeipu::MbeIpuStreamInfoOut *out);
	IOReturn ucStreamWaitFrame(uint32_t timeoutMs, mbeipu::MbeIpuFrameReadyOut *out);
	IOReturn ucStreamSetControls(uint32_t exposure, uint32_t gain, uint32_t vcmPos);
	IOReturn ucStreamStop(bool stopIsysToo, mbeipu::MbeIpuStatusOut *out);
	IOReturn ucGetRingMemory(IOMemoryDescriptor **outMem);
	void     ucClientClosed(MbeIpu6UserClient *client);

	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
	                       OSDictionary *properties, IOUserClient **handler) override;
};

class MbeIpu6UserClient : public IOUserClient {
	OSDeclareDefaultStructors(MbeIpu6UserClient)

private:
	MbeIpu6Cam *fOwner = nullptr;
	task_t      fTask  = nullptr;

public:
	bool initWithTask(task_t owningTask, void *securityToken, UInt32 type,
	                  OSDictionary *properties) override;
	bool start(IOService *provider) override;
	IOReturn clientClose() override;
	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
	                             IOMemoryDescriptor **memory) override;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	                        IOExternalMethodDispatch *dispatch, OSObject *target,
	                        void *reference) override;
};

OSDefineMetaClassAndStructors(MbeIpu6Cam, IOService)
OSDefineMetaClassAndStructors(MbeIpu6UserClient, IOUserClient)

static MbeIpu6Cam *gIpuInst = nullptr;

// ---- sysctl handlers ----
static int sysctlIpuInfo(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
	char *buf = static_cast<char *>(IOMalloc(kInfoBufCap));
	if (!buf) return ENOMEM;
	buf[0] = '\0';
	if (gIpuInst) gIpuInst->formatInfo(buf, kInfoBufCap);
	else snprintf(buf, kInfoBufCap, "not attached");
	const int err = sysctl_handle_string(oidp, buf, kInfoBufCap, req);
	IOFree(buf, kInfoBufCap);
	return err;
}

static int sysctlIpuAcpi(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
	char *buf = static_cast<char *>(IOMalloc(kAcpiLogCap));
	if (!buf) return ENOMEM;
	buf[0] = '\0';
	if (gIpuInst) gIpuInst->copyLog(true, buf, kAcpiLogCap);
	else snprintf(buf, kAcpiLogCap, "not attached");
	const int err = sysctl_handle_string(oidp, buf, kAcpiLogCap, req);
	IOFree(buf, kAcpiLogCap);
	return err;
}

static int sysctlIpuProbe(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
	char *buf = static_cast<char *>(IOMalloc(kProbeLogCap));
	if (!buf) return ENOMEM;
	buf[0] = '\0';
	if (gIpuInst) gIpuInst->copyLog(false, buf, kProbeLogCap);
	else snprintf(buf, kProbeLogCap, "not attached");
	const int err = sysctl_handle_string(oidp, buf, kProbeLogCap, req);
	IOFree(buf, kProbeLogCap);
	return err;
}

static int sysctlIpuFw(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
	char *buf = static_cast<char *>(IOMalloc(kFwLogBufCap));
	if (!buf) return ENOMEM;
	buf[0] = '\0';
	if (gIpuInst) gIpuInst->copyFwLog(buf, kFwLogBufCap);
	else snprintf(buf, kFwLogBufCap, "not attached");
	const int err = sysctl_handle_string(oidp, buf, kFwLogBufCap, req);
	IOFree(buf, kFwLogBufCap);
	return err;
}

static int sysctlIpuReprobe(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
	int val = 0;
	const int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err || !req->newptr) return err;
	if ((val == 1 || val == 2) && gIpuInst) {
		gIpuInst->runPhase1Bringup(val == 2);
	}
	return 0;
}

SYSCTL_NODE(_debug, OID_AUTO, mbeipu, CTLFLAG_RW | CTLFLAG_LOCKED, 0,
            "Huawei MateBook E 2023 Intel IPU6EP Camera Driver");
SYSCTL_PROC(_debug_mbeipu, OID_AUTO, info, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlIpuInfo, "A", "IPU6 & camera sensor probe summary");
SYSCTL_PROC(_debug_mbeipu, OID_AUTO, acpi, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlIpuAcpi, "A", "Full live ACPI parse report (IPU0/LNK0/LNK1/DSC0/DSC1/FLM1)");
SYSCTL_PROC(_debug_mbeipu, OID_AUTO, probe, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlIpuProbe, "A", "Phase 1 INT3472 power-on & I2C Chip ID probe trace");
SYSCTL_PROC(_debug_mbeipu, OID_AUTO, fw, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlIpuFw, "A", "Phase 2A CPD/CSE Auth/MMU/ISYS SYSCOM trace");
SYSCTL_PROC(_debug_mbeipu, OID_AUTO, reprobe, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlIpuReprobe, "I", "Write 1 to re-run Phase 1 sensor probe");

// ---- Lifecycle ----
bool MbeIpu6Cam::init(OSDictionary *dict) {
	if (!IOService::init(dict)) return false;
	fFw.initZero();
	fLock = IOLockAlloc();
	if (!fLock) return false;
	fAcpiLog.data  = static_cast<char *>(IOMalloc(kAcpiLogCap));
	fAcpiLog.cap   = fAcpiLog.data ? kAcpiLogCap : 0;
	fAcpiLog.reset();
	fProbeLog.data = static_cast<char *>(IOMalloc(kProbeLogCap));
	fProbeLog.cap  = fProbeLog.data ? kProbeLogCap : 0;
	fProbeLog.reset();
	if (!fAcpiLog.data || !fProbeLog.data) return false;
	if (!fFw.allocateResources()) return false;
	return true;
}

void MbeIpu6Cam::free() {
	if (fWakeD3Call) {
		thread_call_free(fWakeD3Call);
		fWakeD3Call = nullptr;
	}
	if (fWorker) {
		thread_call_free(fWorker);
		fWorker = nullptr;
	}
	fFw.destroyResources();
	if (fAcpiLog.data) {
		IOFree(fAcpiLog.data, kAcpiLogCap);
		fAcpiLog.data = nullptr;
	}
	if (fProbeLog.data) {
		IOFree(fProbeLog.data, kProbeLogCap);
		fProbeLog.data = nullptr;
	}
	if (fLock) {
		IOLockFree(fLock);
		fLock = nullptr;
	}
	IOService::free();
}

void MbeIpu6Cam::workerThunk(thread_call_param_t p0, thread_call_param_t) {
	MbeIpu6Cam *self = static_cast<MbeIpu6Cam *>(p0);
	if (self && !self->fStopping) {
		self->runPhase1Bringup();
	}
}

void MbeIpu6Cam::wakeD3Thunk(thread_call_param_t p0, thread_call_param_t) {
	MbeIpu6Cam *self = static_cast<MbeIpu6Cam *>(p0);
	if (self && !self->fStopping) {
		self->wakeIdleD3Worker();
	}
}

void MbeIpu6Cam::wakeIdleD3Worker() {
	IOLockLock(fLock);
	if (!fStopping && !fSleeping &&
	    !fLiveActive && !fFw.isIsysReady() && !fFw.isIsysPowered() && !fFw.isPsysPowered()) {
		enterIpu0D3HotLocked("wake-idle", false);
		updateRegistrySummaryLocked();
	}
	IOLockUnlock(fLock);
}

bool MbeIpu6Cam::start(IOService *provider) {
	char dummy[16];
	if (PE_parse_boot_argn("-mbeipuoff", dummy, sizeof(dummy))) {
		CLOG("disabled by -mbeipuoff boot-arg");
		return false;
	}
	fAcpiOnly = PE_parse_boot_argn("-mbeipu-acpi-only", dummy, sizeof(dummy));
	fNoIdleD3 = PE_parse_boot_argn("-mbeipu-no-d3", dummy, sizeof(dummy));

	if (!IOService::start(provider)) return false;
	fPCI = OSDynamicCast(IOPCIDevice, provider);
	if (!fPCI) return false;
	if (!fPCI->open(this)) {
		fPCI = nullptr;
		return false;
	}

	// Read PCI config & Buttress state immediately
	IOLockLock(fLock);
	(void)ensureIpu0D0Locked("start");
	readIpu6ButtressLocked();
	fFw.attachBar0(fIpuRegs);
	IOLockUnlock(fLock);

	PMinit();
	provider->joinPMtree(this);
	registerPowerDriver(this, kPowerStates, 2);

	gIpuInst = this;
	sysctl_register_oid(&sysctl__debug_mbeipu);
	sysctl_register_oid(&sysctl__debug_mbeipu_info);
	sysctl_register_oid(&sysctl__debug_mbeipu_acpi);
	sysctl_register_oid(&sysctl__debug_mbeipu_probe);
	sysctl_register_oid(&sysctl__debug_mbeipu_fw);
	sysctl_register_oid(&sysctl__debug_mbeipu_reprobe);

	setProperty("MbeIpu6Phase", "Phase3-LiveStream+ZeroCopyRing+IdleD3");
	setProperty("MbeIpu6Version", kDriverVersion);
	setProperty("IOUserClientClass", "MbeIpu6UserClient");

	fWorker = thread_call_allocate(&MbeIpu6Cam::workerThunk, this);
	fWakeD3Call = thread_call_allocate(&MbeIpu6Cam::wakeD3Thunk, this);
	if (fWorker) {
		uint64_t deadline = 0;
		clock_interval_to_deadline(3, NSEC_PER_SEC, &deadline);
		thread_call_enter_delayed(fWorker, deadline);
	}

	registerService();
	CLOG("started v%s on PCI %04x:%04x (subsys %04x:%04x, rev 0x%02x, bar0=0x%llx len=0x%llx, acpiOnly=%d, noD3=%d)",
	     kDriverVersion, fIpu6.vid, fIpu6.did, fIpu6.svid, fIpu6.sdid, fIpu6.revId,
	     static_cast<unsigned long long>(fIpu6.bar0Phys),
	     static_cast<unsigned long long>(fIpu6.bar0Len),
	     fAcpiOnly ? 1 : 0, fNoIdleD3 ? 1 : 0);
	return true;
}

IOReturn MbeIpu6Cam::setPowerState(unsigned long state, IOService *) {
	if (state == 0 && fWakeD3Call) {
		thread_call_cancel_wait(fWakeD3Call);
	}
	IOLockLock(fLock);
	if (state == 0) {
		++fSleepCount;
		if (fLiveActive) {
			stopLiveStreamLocked(true);
		} else if (!fIpuInD3 && (fFw.isIsysReady() || fFw.isIsysPowered())) {
			(void)fFw.stopIsys();
		}
		// Never touch BAR0 MMIO during sleep transition; detach BAR0 and put idle IPU0 in D3hot via config space
		enterIpu0D3HotLocked("sleep", false);
		fSleeping = true;
		CLOG("setPowerState(0) sleep #%u complete (inD3=%d)", fSleepCount, fIpuInD3 ? 1 : 0);
	} else {
		++fWakeCount;
		fSleeping = false;
		// Do NOT touch PCI PMCSR or BAR0 synchronously during S3 wake!
		// Detach BAR0 so any subsequent camera open must go through ensureIpu0D0Locked(),
		// and defer idle D3hot re-entry by 3s after macOS finishes PCI bus resume.
		fFw.attachBar0(nullptr);
		fIpuInD3 = false;
		if (fWakeD3Call && !fStopping && !fNoIdleD3 &&
		    !fLiveActive && !fFw.isIsysReady() && !fFw.isIsysPowered() && !fFw.isPsysPowered()) {
			uint64_t deadline = 0;
			clock_interval_to_deadline(3, NSEC_PER_SEC, &deadline);
			thread_call_enter_delayed(fWakeD3Call, deadline);
		}
		CLOG("setPowerState(1) wake #%u complete (deferred idle D3hot in 3s)", fWakeCount);
	}
	IOLockUnlock(fLock);
	return kIOPMAckImplied;
}

void MbeIpu6Cam::stop(IOService *provider) {
	fStopping = true;
	if (fWakeD3Call) {
		thread_call_cancel_wait(fWakeD3Call);
	}
	if (fWorker) {
		thread_call_cancel_wait(fWorker);
	}
	if (gIpuInst == this) {
		sysctl_unregister_oid(&sysctl__debug_mbeipu_reprobe);
		sysctl_unregister_oid(&sysctl__debug_mbeipu_fw);
		sysctl_unregister_oid(&sysctl__debug_mbeipu_probe);
		sysctl_unregister_oid(&sysctl__debug_mbeipu_acpi);
		sysctl_unregister_oid(&sysctl__debug_mbeipu_info);
		sysctl_unregister_oid(&sysctl__debug_mbeipu);
		gIpuInst = nullptr;
	}
	IOLockLock(fLock);
	if (fLiveActive) {
		stopLiveStreamLocked(true);
	} else if (!fIpuInD3 && (fFw.isIsysReady() || fFw.isIsysPowered())) {
		(void)fFw.stopIsys();
	}
	fFw.attachBar0(nullptr);
	fFw.destroyResources();
	IOLockUnlock(fLock);
	PMstop();
	OSSafeReleaseNULL(fIpuMap);
	fIpuRegs = nullptr;
	if (fPCI) {
		fPCI->close(this);
		fPCI = nullptr;
	}
	IOService::stop(provider);
}

// ---- IPU0 PCI Power Management (D3hot <-> D0) ----
bool MbeIpu6Cam::ensureIpu0D0Locked(const char *reason) {
	if (!fPCI) return false;
	if (!fIpu6.pmCap) {
		fIpu6.pmCap = findPmCapOffset(fPCI);
	}
	const uint16_t pmcsrBefore = fIpu6.pmCap ? fPCI->configRead16(fIpu6.pmCap + 4u) : 0;
	const uint32_t dBefore     = pmcsrBefore & 3u;
	const bool     wasD3       = fIpuInD3 || (dBefore != 0u);

	if (fIpu6.pmCap && dBefore != 0u) {
		fPCI->configWrite16(fIpu6.pmCap + 4u, static_cast<uint16_t>(pmcsrBefore & ~3u));
		IOSleep(10); // PCI PM spec D3hot -> D0 recovery time
		++fD0WakeCount;
	}

	fPCI->setMemoryEnable(true);
	fPCI->setBusMasterEnable(true);

	fLastPciCmd = fPCI->configRead16(0x04);
	fLastPmcsr  = fIpu6.pmCap ? fPCI->configRead16(fIpu6.pmCap + 4u) : 0;
	fIpuInD3    = ((fLastPmcsr & 3u) != 0u);

	if (fIpuInD3) {
		CLOG("IPU0 wake D%u->D0 FAILED (%s): cmd=0x%04x pmcsr=0x%04x",
		     dBefore, reason ? reason : "?", fLastPciCmd, fLastPmcsr);
		return false;
	}

	if (!fIpuMap) {
		fIpuMap = fPCI->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
		if (fIpuMap) {
			fIpu6.bar0Phys = static_cast<uint64_t>(fIpuMap->getPhysicalAddress());
			fIpu6.bar0Len  = static_cast<uint64_t>(fIpuMap->getLength());
			fIpuRegs       = reinterpret_cast<volatile uint8_t *>(fIpuMap->getVirtualAddress());
		}
	}
	if (!fIpuRegs) return false;

	fFw.attachBar0(fIpuRegs);
	if (wasD3) {
		const uint32_t sec = mmioRead32(fIpuRegs, mbeipu::kIpu6BtrsSecurityCtl);
		const uint32_t pwr = mmioRead32(fIpuRegs, mbeipu::kIpu6BtrsPwrState);
		fIpu6.securityCtl  = sec;
		fIpu6.pwrState     = pwr;
		CLOG("IPU0 wake D%u->D0 (%s): cmd=0x%04x pmcsr=0x%04x sec=0x%08x pwr=0x%08x (wakes=%u)",
		     dBefore, reason ? reason : "?", fLastPciCmd, fLastPmcsr, sec, pwr, fD0WakeCount);
	}
	return true;
}

void MbeIpu6Cam::enterIpu0D3HotLocked(const char *reason, bool allowMmioSnapshot) {
	if (fNoIdleD3 || !fPCI) return;
	// Never enter D3hot while any camera stream, ISYS, or PSYS power rail is active
	if (fLiveActive || fFw.isIsysReady() || fFw.isIsysPowered() || fFw.isPsysPowered()) {
		return;
	}
	if (!fIpu6.pmCap) {
		fIpu6.pmCap = findPmCapOffset(fPCI);
	}
	if (!fIpu6.pmCap) return;

	const uint16_t cmdBefore   = fPCI->configRead16(0x04);
	const uint16_t pmcsrBefore = fPCI->configRead16(fIpu6.pmCap + 4u);
	const uint32_t dBefore     = pmcsrBefore & 3u;

	// Only snapshot Buttress MMIO if explicitly allowed AND live PCI config proves D0 + Memory Space Enable!
	if (allowMmioSnapshot && !fIpuInD3 && fIpuRegs &&
	    dBefore == 0u && (cmdBefore & 0x0002u) != 0u) {
		fFw.snapshotButtressRegs();
		const uint32_t sec = mmioRead32(fIpuRegs, mbeipu::kIpu6BtrsSecurityCtl);
		if (sec != 0xFFFFFFFFu) {
			fIpu6.securityCtl = sec;
			fIpu6.pwrState    = mmioRead32(fIpuRegs, mbeipu::kIpu6BtrsPwrState);
			fIpu6.btrsCtrl    = mmioRead32(fIpuRegs, mbeipu::kIpu6BtrsCtrl);
		}
	}

	// Detach BAR0 from MbeIpu6Fw so nothing can touch MMIO while in D3hot
	fFw.attachBar0(nullptr);

	// Disable IO / MEM / BusMaster decode before entering D3hot (proven mb_pcid3 sequence)
	if ((cmdBefore & 0x0007u) != 0u) {
		fPCI->configWrite16(0x04, static_cast<uint16_t>(cmdBefore & ~0x0007u));
	}
	if (dBefore != 3u) {
		fPCI->configWrite16(fIpu6.pmCap + 4u, static_cast<uint16_t>((pmcsrBefore & ~3u) | 3u));
		IOSleep(1);
	}

	fLastPciCmd = fPCI->configRead16(0x04);
	fLastPmcsr  = fPCI->configRead16(fIpu6.pmCap + 4u);
	const uint32_t dAfter = fLastPmcsr & 3u;
	fIpuInD3 = (dAfter == 3u);

	if (dBefore != 3u && dAfter == 3u) {
		++fD3EnterCount;
		CLOG("IPU0 idle D%u->D%u (%s): pmCap=0x%02x cmd=%04x->%04x (d3=%u)",
		     dBefore, dAfter, reason ? reason : "?",
		     fIpu6.pmCap, cmdBefore, fLastPciCmd, fD3EnterCount);
	}
}

bool MbeIpu6Cam::ensureAuthAfterWakeLocked(const char *reason) {
	bool didReauth = false;
	const bool ok = fFw.ensureAuthenticatedAfterWake(&didReauth);
	if (didReauth) {
		++fD0ReauthCount;
		if (fIpuRegs) {
			fIpu6.securityCtl = mmioRead32(fIpuRegs, mbeipu::kIpu6BtrsSecurityCtl);
		}
		CLOG("IPU0 auto CSE re-auth PASS after D3/sleep (%s, reauths=%u, sec=0x%08x)",
		     reason ? reason : "?", fD0ReauthCount, fIpu6.securityCtl);
	}
	return ok;
}

// ---- IPU6 PCI & Buttress Diagnostics ----
void MbeIpu6Cam::readIpu6ButtressLocked() {
	if (!fPCI) return;
	const uint32_t id   = fPCI->configRead32(0x00);
	const uint32_t sub  = fPCI->configRead32(0x2C);
	fIpu6.vid   = static_cast<uint16_t>(id & 0xFFFFu);
	fIpu6.did   = static_cast<uint16_t>((id >> 16) & 0xFFFFu);
	fIpu6.svid  = static_cast<uint16_t>(sub & 0xFFFFu);
	fIpu6.sdid  = static_cast<uint16_t>((sub >> 16) & 0xFFFFu);
	fIpu6.revId = fPCI->configRead8(0x08);
	fIpu6.pmCap = findPmCapOffset(fPCI);
	fIpu6.cmdBefore   = fPCI->configRead16(0x04);
	fIpu6.pmcsrBefore = fIpu6.pmCap ? fPCI->configRead16(fIpu6.pmCap + 4u) : 0;

	if (fIpu6.pmCap && (fIpu6.pmcsrBefore & 3u) != 0) {
		fPCI->configWrite16(fIpu6.pmCap + 4u, static_cast<uint16_t>(fIpu6.pmcsrBefore & ~3u));
		IOSleep(10);
	}
	fPCI->setMemoryEnable(true);

	if (!fIpuMap) {
		fIpuMap = fPCI->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
	}
	if (fIpuMap) {
		fIpu6.bar0Phys = static_cast<uint64_t>(fIpuMap->getPhysicalAddress());
		fIpu6.bar0Len  = static_cast<uint64_t>(fIpuMap->getLength());
		fIpuRegs       = reinterpret_cast<volatile uint8_t *>(fIpuMap->getVirtualAddress());
		if (fIpuRegs && fIpu6.bar0Len >= 0x400u) {
			fIpu6.mapped      = true;
			fIpu6.btrsCtrl    = mmioRead32(fIpuRegs, mbeipu::kIpu6BtrsCtrl);
			fIpu6.isFreqCtl   = mmioRead32(fIpuRegs, mbeipu::kIpu6BtrsIsFreqCtl);
			fIpu6.pwrState    = mmioRead32(fIpuRegs, mbeipu::kIpu6BtrsPwrState);
			fIpu6.cameraMask  = mmioRead32(fIpuRegs, mbeipu::kIpu6BtrsCameraMask);
			fIpu6.isrStatus   = mmioRead32(fIpuRegs, mbeipu::kIpu6BtrsIsrStatus);
			fIpu6.securityCtl = mmioRead32(fIpuRegs, mbeipu::kIpu6BtrsSecurityCtl);
			fIpu6.sku         = mmioRead32(fIpuRegs, mbeipu::kIpu6BtrsSku);
			fIpu6.cse2IuDb0   = mmioRead32(fIpuRegs, mbeipu::kIpu6BtrsCse2IuDb0);
			fIpu6.cse2IuData0 = mmioRead32(fIpuRegs, mbeipu::kIpu6BtrsCse2IuData0);
			fIpu6.cse2IuCsr   = mmioRead32(fIpuRegs, mbeipu::kIpu6BtrsCse2IuCsr);
		}
	}
}

// ---- ACPI GPCL Table Resolution (\_SB.GINF + \_SB.GADR) ----
void MbeIpu6Cam::initGpclTableLocked(IOACPIPlatformDevice *sb) {
	fGpclValidCount = 0;
	for (uint32_t g = 0; g < kMaxGpclGrps; ++g) {
		fGpcl[g].valid = false;
		if (!sb) continue;
		OSNumber *nG   = OSNumber::withNumber(static_cast<unsigned long long>(g), 32);
		OSNumber *nIdx1 = OSNumber::withNumber(1ULL, 32);
		OSNumber *nIdx2 = OSNumber::withNumber(2ULL, 32);
		OSNumber *nIdx8 = OSNumber::withNumber(8ULL, 32);
		if (!nG || !nIdx1 || !nIdx2 || !nIdx8) {
			OSSafeReleaseNULL(nG); OSSafeReleaseNULL(nIdx1);
			OSSafeReleaseNULL(nIdx2); OSSafeReleaseNULL(nIdx8);
			continue;
		}
		UInt64 padCnt = 0, acpiBase = 0xFFFF, padBase = 0;
		OSObject *aCnt[2]  = { nG, nIdx1 };
		OSObject *aBase[2] = { nG, nIdx8 };
		OSObject *aAdr[2]  = { nG, nIdx2 };

		const IOReturn r1 = sb->evaluateInteger("GINF", &padCnt, aCnt, 2);
		const IOReturn r2 = sb->evaluateInteger("GINF", &acpiBase, aBase, 2);
		const IOReturn r3 = sb->evaluateInteger("GADR", &padBase, aAdr, 2);

		nG->release(); nIdx1->release(); nIdx2->release(); nIdx8->release();

		if (r1 == kIOReturnSuccess && r2 == kIOReturnSuccess && r3 == kIOReturnSuccess &&
		    acpiBase != 0xFFFFu && padBase != 0 && padCnt > 0) {
			fGpcl[g].valid          = true;
			fGpcl[g].padCount       = static_cast<uint32_t>(padCnt);
			fGpcl[g].acpiBase       = static_cast<uint32_t>(acpiBase);
			fGpcl[g].padCfgBasePhys = static_cast<uint64_t>(padBase);
			++fGpclValidCount;
		}
	}
	fIclkBasePhys = 0;
	if (sb) {
		UInt64 sbrg = 0, ickp = 0;
		if (sb->evaluateInteger("SBRG", &sbrg) == kIOReturnSuccess &&
		    sb->evaluateInteger("ICKP", &ickp) == kIOReturnSuccess &&
		    sbrg != 0 && ickp != 0) {
			fIclkBasePhys = static_cast<uint64_t>(sbrg) +
			                (static_cast<uint64_t>(ickp) << 16) + 0x8000ULL;
		}
	}
}

void MbeIpu6Cam::resolveGpioPadLocked(ParsedGpioRes *g) {
	g->gpclGroup   = -1;
	g->padIdx      = 0;
	g->padCfg0Phys = 0;
	g->padCfgInitial = 0;
	for (uint32_t i = 0; i < kMaxGpclGrps; ++i) {
		if (!fGpcl[i].valid) continue;
		if (g->acpiPin >= fGpcl[i].acpiBase &&
		    g->acpiPin < fGpcl[i].acpiBase + fGpcl[i].padCount) {
			g->gpclGroup   = static_cast<int8_t>(i);
			g->padIdx      = static_cast<uint16_t>(g->acpiPin - fGpcl[i].acpiBase);
			g->padCfg0Phys = fGpcl[i].padCfgBasePhys + static_cast<uint64_t>(g->padIdx) * 0x10ULL;
			(void)readPhys32(g->padCfg0Phys, &g->padCfgInitial);
			return;
		}
	}
}

// ---- ACPI _CRS Binary Resource Parser (I2cSerialBusV2 + GpioIo/GpioInt) ----
void MbeIpu6Cam::parseCrsBufferLocked(const uint8_t *buf, size_t len,
                                      ParsedI2cRes *i2cs, uint32_t *i2cCnt,
                                      ParsedGpioRes *gpios, uint32_t *gpioCnt) {
	if (!buf || len == 0) return;
	size_t pos = 0;
	while (pos < len) {
		const uint8_t tag = buf[pos];
		if ((tag & 0x80u) == 0) {
			// Small Resource Item
			const size_t sz = 1u + (tag & 0x07u);
			if (tag == 0x79u) break; // End Tag
			pos += sz;
			continue;
		}
		// Large Resource Item
		if (pos + 3 > len) break;
		const uint16_t payloadLen = readLE16(buf + pos + 1);
		const size_t itemLen = 3u + payloadLen;
		if (pos + itemLen > len) break;

		const uint8_t *item = buf + pos;
		if (tag == 0x8Eu && i2cs && i2cCnt && *i2cCnt < kMaxI2cRes) {
			// Generic Serial Bus Connection Descriptor (I2cSerialBusV2)
			if (itemLen >= 18u && item[5] == 0x01u) { // SerialBusType == 1 (I2C)
				const uint16_t typeDataLen = readLE16(item + 10);
				ParsedI2cRes &r = i2cs[*i2cCnt];
				r.speedHz = readLE32(item + 12);
				r.addr7   = static_cast<uint8_t>(readLE16(item + 16) & 0x7Fu);
				r.dsmType = 0xFFu;
				r.controller[0] = '\0';
				const size_t srcOff = 12u + typeDataLen;
				if (srcOff < itemLen) {
					size_t copyLen = itemLen - srcOff;
					if (copyLen >= sizeof(r.controller)) copyLen = sizeof(r.controller) - 1;
					for (size_t k = 0; k < copyLen; ++k) {
						char c = static_cast<char>(item[srcOff + k]);
						r.controller[k] = c;
						if (c == '\0') break;
					}
					r.controller[copyLen] = '\0';
				}
				r.busIdx = static_cast<int8_t>(parseI2cBusIndex(r.controller));
				(*i2cCnt)++;
			}
		} else if (tag == 0x8Cu && gpios && gpioCnt && *gpioCnt < kMaxGpioRes) {
			// GPIO Connection Descriptor (GpioIo / GpioInt)
			if (itemLen >= 25u) {
				const uint16_t pinOff = readLE16(item + 14);
				const uint16_t srcOff = readLE16(item + 17);
				if (pinOff + 2u <= itemLen) {
					ParsedGpioRes &g = gpios[*gpioCnt];
					g.connType      = item[4];
					g.acpiPin       = readLE16(item + pinOff);
					g.dsmType       = 0xFFu;
					g.dsmPin        = 0;
					g.dsmInitVal    = 0;
					g.sensorOnVal   = 1;
					g.dsmValid      = false;
					g.gpclGroup     = -1;
					g.padIdx        = 0;
					g.padCfg0Phys   = 0;
					g.padCfgInitial = 0;
					g.padCfgOn      = 0;
					g.padCfgOff     = 0;
					g.controller[0] = '\0';
					if (srcOff < itemLen) {
						size_t copyLen = itemLen - srcOff;
						if (copyLen >= sizeof(g.controller)) copyLen = sizeof(g.controller) - 1;
						for (size_t k = 0; k < copyLen; ++k) {
							char c = static_cast<char>(item[srcOff + k]);
							g.controller[k] = c;
							if (c == '\0') break;
						}
						g.controller[copyLen] = '\0';
					}
					resolveGpioPadLocked(&g);
					(*gpioCnt)++;
				}
			}
		}
		pos += itemLen;
	}
}

void MbeIpu6Cam::parseIpu0AcpiLocked() {
	IOACPIPlatformDevice *ipu0 = findAcpiDeviceByName("IPU0");
	if (!ipu0) return;

	if (OSData *u9a = makeAcpiUuid(0x9a9e6ab4u, 0xe3fcu, 0x475du,
	                               0xad, 0x1c, 0xc4, 0x78, 0x9e, 0x4c, 0xfe, 0x90)) {
		OSObject *o1 = nullptr, *o2 = nullptr;
		if (evalDsm(ipu0, u9a, 0, 1, nullptr, &o1) == kIOReturnSuccess && o1) {
			if (OSNumber *n = OSDynamicCast(OSNumber, o1)) fIpu6.dsm9aFn1 = n->unsigned32BitValue();
			o1->release();
		}
		if (evalDsm(ipu0, u9a, 0, 2, nullptr, &o2) == kIOReturnSuccess && o2) {
			if (OSNumber *n = OSDynamicCast(OSNumber, o2)) fIpu6.dsm9aFn2 = n->unsigned32BitValue();
			o2->release();
		}
		u9a->release();
	}
	if (OSData *u71 = makeAcpiUuid(0x7192a970u, 0x2410u, 0x4423u,
	                               0xac, 0xc6, 0x66, 0xc0, 0x9d, 0xb4, 0x85, 0x42)) {
		OSObject *o1 = nullptr, *o2 = nullptr;
		if (evalDsm(ipu0, u71, 0, 1, nullptr, &o1) == kIOReturnSuccess && o1) {
			if (OSNumber *n = OSDynamicCast(OSNumber, o1)) fIpu6.dsm71Fn1 = n->unsigned32BitValue();
			o1->release();
		}
		if (evalDsm(ipu0, u71, 0, 2, nullptr, &o2) == kIOReturnSuccess && o2) {
			if (OSNumber *n = OSDynamicCast(OSNumber, o2)) fIpu6.dsm71Fn2 = n->unsigned32BitValue();
			o2->release();
		}
		u71->release();
	}
	ipu0->release();
}

void MbeIpu6Cam::parseDscLocked(IOACPIPlatformDevice *, const char *name, ParsedDsc *out) {
	memset(out, 0, sizeof(*out));
	strCopy(out->name, sizeof(out->name), name);

	IOACPIPlatformDevice *dsc = findAcpiDeviceByName(name);
	if (!dsc) return;
	out->found = true;

	UInt64 sta = 0;
	if (dsc->evaluateInteger("_STA", &sta) == kIOReturnSuccess) {
		out->sta = static_cast<uint32_t>(sta);
	}

	// CLDB (32 bytes)
	OSObject *cldbObj = nullptr;
	if (dsc->evaluateObject("CLDB", &cldbObj) == kIOReturnSuccess && cldbObj) {
		if (OSData *d = OSDynamicCast(OSData, cldbObj)) {
			if (d->getLength() >= sizeof(mbeipu::Int3472Cldb)) {
				memcpy(&out->cldb, d->getBytesNoCopy(), sizeof(mbeipu::Int3472Cldb));
				out->hasCldb = true;
			}
		}
		cldbObj->release();
	}

	// _CRS (GpioIo list)
	OSObject *crsObj = nullptr;
	if (dsc->evaluateObject("_CRS", &crsObj) == kIOReturnSuccess && crsObj) {
		if (OSData *d = OSDynamicCast(OSData, crsObj)) {
			parseCrsBufferLocked(static_cast<const uint8_t *>(d->getBytesNoCopy()),
			                     d->getLength(), nullptr, nullptr,
			                     out->gpios, &out->gpioCount);
		}
		crsObj->release();
	}

	// _DSM 79234640-9e10-4fea-a5c1-b5aa8b19756f (GPIO function/pin/polarity table)
	if (OSData *uGpio = makeAcpiUuid(0x79234640u, 0x9e10u, 0x4feau,
	                                 0xa5, 0xc1, 0xb5, 0xaa, 0x8b, 0x19, 0x75, 0x6f)) {
		OSObject *cntObj = nullptr;
		if (evalDsm(dsc, uGpio, 0, 1, nullptr, &cntObj) == kIOReturnSuccess && cntObj) {
			if (OSNumber *n = OSDynamicCast(OSNumber, cntObj)) {
				out->dsmGpioCount = n->unsigned32BitValue();
			}
			cntObj->release();
		}
		const uint32_t nEntries = (out->gpioCount < kMaxGpioRes) ? out->gpioCount : kMaxGpioRes;
		for (uint32_t i = 0; i < nEntries; ++i) {
			OSObject *pinObj = nullptr;
			if (evalDsm(dsc, uGpio, 0, 2u + i, nullptr, &pinObj) == kIOReturnSuccess && pinObj) {
				if (OSNumber *n = OSDynamicCast(OSNumber, pinObj)) {
					const uint32_t v = n->unsigned32BitValue();
					out->gpios[i].dsmType     = static_cast<uint8_t>(v & 0xFFu);
					out->gpios[i].dsmPin      = static_cast<uint8_t>((v >> 8) & 0xFFu);
					out->gpios[i].dsmInitVal  = static_cast<uint8_t>((v >> 16) & 0xFFu);
					out->gpios[i].sensorOnVal = static_cast<uint8_t>((v >> 24) & 0xFFu);
					out->gpios[i].dsmValid    = true;
				}
				pinObj->release();
			}
		}
		uGpio->release();
	}

	// _DSM 82c0d13a-78c5-4244-9bb1-eb8b539a8d11 (IMGCLKOUT support probe, fn=0)
	if (OSData *uClk = makeAcpiUuid(0x82c0d13au, 0x78c5u, 0x4244u,
	                                0x9b, 0xb1, 0xeb, 0x8b, 0x53, 0x9a, 0x8d, 0x11)) {
		OSObject *maskObj = nullptr;
		if (evalDsm(dsc, uClk, 0, 0, nullptr, &maskObj) == kIOReturnSuccess && maskObj) {
			if (OSData *d = OSDynamicCast(OSData, maskObj)) {
				if (d->getLength() >= 1) {
					const uint8_t b = *static_cast<const uint8_t *>(d->getBytesNoCopy());
					out->dsmClkSupported = ((b & 0x03u) == 0x03u);
				}
			}
			maskObj->release();
		}
		uClk->release();
	}

	dsc->release();
}

void MbeIpu6Cam::parseLinkLocked(const char *name, ParsedLink *out, bool isFlash) {
	memset(out, 0, sizeof(*out));
	strCopy(out->name, sizeof(out->name), name);

	IOACPIPlatformDevice *dev = findAcpiDeviceByName(name);
	if (!dev) return;
	out->found = true;

	UInt64 sta = 0;
	if (dev->evaluateInteger("_STA", &sta) == kIOReturnSuccess) {
		out->sta = static_cast<uint32_t>(sta);
	}

	OSObject *hidObj = nullptr;
	if (dev->evaluateObject("_HID", &hidObj) == kIOReturnSuccess && hidObj) {
		if (OSString *s = OSDynamicCast(OSString, hidObj)) {
			strCopy(out->hid, sizeof(out->hid), s->getCStringNoCopy());
		}
		hidObj->release();
	}
	OSObject *ddnObj = nullptr;
	if (dev->evaluateObject("_DDN", &ddnObj) == kIOReturnSuccess && ddnObj) {
		if (OSString *s = OSDynamicCast(OSString, ddnObj)) {
			strCopy(out->ddn, sizeof(out->ddn), s->getCStringNoCopy());
		}
		ddnObj->release();
	}

	// _CRS
	OSObject *crsObj = nullptr;
	if (dev->evaluateObject("_CRS", &crsObj) == kIOReturnSuccess && crsObj) {
		if (OSData *d = OSDynamicCast(OSData, crsObj)) {
			parseCrsBufferLocked(static_cast<const uint8_t *>(d->getBytesNoCopy()),
			                     d->getLength(),
			                     out->i2cs, &out->i2cCount,
			                     out->gpios, &out->gpioCount);
		}
		crsObj->release();
	}

	if (!isFlash) {
		// SSDB (108 bytes)
		OSObject *ssdbObj = nullptr;
		if (dev->evaluateObject("SSDB", &ssdbObj) == kIOReturnSuccess && ssdbObj) {
			if (OSData *d = OSDynamicCast(OSData, ssdbObj)) {
				if (d->getLength() >= sizeof(mbeipu::IpuSensorSsdb)) {
					memcpy(&out->ssdb, d->getBytesNoCopy(), sizeof(mbeipu::IpuSensorSsdb));
					out->hasSsdb = true;
				}
			}
			ssdbObj->release();
		}

		// _DSM 822ace8f-2814-4174-a56b-5f029fe079ee (Module ID string)
		if (OSData *uMod = makeAcpiUuid(0x822ace8fu, 0x2814u, 0x4174u,
		                                0xa5, 0x6b, 0x5f, 0x02, 0x9f, 0xe0, 0x79, 0xee)) {
			OSObject *mObj = nullptr;
			if (evalDsm(dev, uMod, 0, 1, nullptr, &mObj) == kIOReturnSuccess && mObj) {
				if (OSString *s = OSDynamicCast(OSString, mObj)) {
					strCopy(out->moduleId, sizeof(out->moduleId), s->getCStringNoCopy());
				}
				mObj->release();
			}
			uMod->release();
		}

		// _DSM 5815c5c8-c47d-477b-9a8d-76173176414b (I2C device table: type/addr/bus)
		if (OSData *uI2c = makeAcpiUuid(0x5815c5c8u, 0xc47du, 0x477bu,
		                                0x9a, 0x8d, 0x76, 0x17, 0x31, 0x76, 0x41, 0x4b)) {
			OSObject *dObj = nullptr;
			if (evalDsm(dev, uI2c, 0, 1, nullptr, &dObj) == kIOReturnSuccess && dObj) {
				if (OSData *d = OSDynamicCast(OSData, dObj)) {
					const uint8_t *p = static_cast<const uint8_t *>(d->getBytesNoCopy());
					const size_t n = d->getLength();
					if (n >= 4u) {
						const uint32_t cnt = readLE32(p);
						for (uint32_t i = 0; i < cnt && i < out->i2cCount && (4u + (i + 1u) * 4u) <= n; ++i) {
							const uint32_t entry = readLE32(p + 4u + i * 4u);
							out->i2cs[i].dsmType = static_cast<uint8_t>(entry & 0xFFu);
						}
					}
				}
				dObj->release();
			}
			uI2c->release();
		}
	}

	dev->release();
}

void MbeIpu6Cam::dumpAcpiSummaryLocked() {
	fAcpiLog.reset();
	fAcpiLog.appendf("=== IPU0 (PCI %04x:%04x subsys %04x:%04x rev 0x%02x) ===\n",
	                 fIpu6.vid, fIpu6.did, fIpu6.svid, fIpu6.sdid, fIpu6.revId);
	fAcpiLog.appendf("  PM: pmCap=0x%02x cmdBefore=0x%04x pmcsrBefore=0x%04x (D%u)\n",
	                 fIpu6.pmCap, fIpu6.cmdBefore, fIpu6.pmcsrBefore, fIpu6.pmcsrBefore & 3u);
	fAcpiLog.appendf("  BAR0: phys=0x%llx len=0x%llx mapped=%d\n",
	                 static_cast<unsigned long long>(fIpu6.bar0Phys),
	                 static_cast<unsigned long long>(fIpu6.bar0Len),
	                 fIpu6.mapped ? 1 : 0);
	if (fIpu6.mapped) {
		fAcpiLog.appendf("  BUTTRESS: BTRS_CTRL=0x%08x (refClk=%u) IS_FREQ=0x%08x PWR_STATE=0x%08x CAM_MASK=0x%08x\n",
		                 fIpu6.btrsCtrl, (fIpu6.btrsCtrl >> 8) & 3u,
		                 fIpu6.isFreqCtl, fIpu6.pwrState, fIpu6.cameraMask);
		fAcpiLog.appendf("  SECURITY: SEC_CTL=0x%08x (secureMode=%u) SKU=0x%08x ISR=0x%08x\n",
		                 fIpu6.securityCtl, (fIpu6.securityCtl & mbeipu::kIpu6SecFwSecureMode) ? 1u : 0u,
		                 fIpu6.sku, fIpu6.isrStatus);
		fAcpiLog.appendf("  CSE2IU:   DB0=0x%08x DATA0=0x%08x CSR=0x%08x\n",
		                 fIpu6.cse2IuDb0, fIpu6.cse2IuData0, fIpu6.cse2IuCsr);
	}
	fAcpiLog.appendf("  IPU0._DSM: 9a9e=(0x%08x, 0x%08x) 7192=(0x%08x, 0x%08x)\n",
	                 fIpu6.dsm9aFn1, fIpu6.dsm9aFn2, fIpu6.dsm71Fn1, fIpu6.dsm71Fn2);
	fAcpiLog.appendf("  GPCL resolved groups: %u / %u\n\n", fGpclValidCount, kMaxGpclGrps);

	for (int i = 0; i < 2; ++i) {
		const ParsedDsc &d = fDsc[i];
		fAcpiLog.appendf("=== %s (found=%d _STA=0x%x) ===\n", d.name, d.found ? 1 : 0, d.sta);
		if (d.hasCldb) {
			fAcpiLog.appendf("  CLDB: ver=%u type=%u(1=discrete) id=%u sku=%u clock_source(imgclk)=%u dsmClk=%d\n",
			                 d.cldb.version, d.cldb.control_logic_type, d.cldb.control_logic_id,
			                 d.cldb.sensor_card_sku, d.cldb.clock_source, d.dsmClkSupported ? 1 : 0);
		}
		fAcpiLog.appendf("  GPIOs: crsCount=%u dsmCount=%u\n", d.gpioCount, d.dsmGpioCount);
		for (uint32_t j = 0; j < d.gpioCount; ++j) {
			const ParsedGpioRes &g = d.gpios[j];
			fAcpiLog.appendf("    [%u] acpiPin=%u(0x%03x) %s -> grp=%d pad=%u phys=0x%llx initCfg=0x%08x | dsm=%d type=0x%02x(%s) dsmPin=0x%02x init=%u onVal=%u\n",
			                 j, g.acpiPin, g.acpiPin, g.controller,
			                 static_cast<int>(g.gpclGroup), g.padIdx,
			                 static_cast<unsigned long long>(g.padCfg0Phys), g.padCfgInitial,
			                 g.dsmValid ? 1 : 0, g.dsmType, int3472TypeName(g.dsmType),
			                 g.dsmPin, g.dsmInitVal, g.sensorOnVal);
		}
		fAcpiLog.appendf("\n");
	}

	for (int i = 0; i < 2; ++i) {
		const ParsedLink &l = fLnk[i];
		fAcpiLog.appendf("=== %s (found=%d _STA=0x%x _HID=%s _DDN=%s modId=%s) ===\n",
		                 l.name, l.found ? 1 : 0, l.sta, l.hid, l.ddn, l.moduleId);
		if (l.hasSsdb) {
			const auto &s = l.ssdb;
			fAcpiLog.appendf("  SSDB: ver=%u sku=%u csiPort(link)=%u lanes=%u mclk=%u Hz ctrlLogicId=%u(DSC%u)\n",
			                 s.version, s.sku, s.link, s.lanes, s.mclkspeed,
			                 s.controllogicid, s.controllogicid);
			fAcpiLog.appendf("        romtype=%u vcmtype=%u(%s) flash=%u privled=%u deg=%u mclkport=%u raw5F=%u\n",
			                 s.romtype, s.vcmtype, vcmTypeName(s.vcmtype),
			                 s.flash, s.privacyled, s.degree, s.mclkport, s.reserved2[0]);
		}
		fAcpiLog.appendf("  I2C resources (%u):\n", l.i2cCount);
		for (uint32_t j = 0; j < l.i2cCount; ++j) {
			const ParsedI2cRes &r = l.i2cs[j];
			fAcpiLog.appendf("    [%u] %s (bus=%d) addr7=0x%02x speed=%u Hz dsmType=%u\n",
			                 j, r.controller, static_cast<int>(r.busIdx),
			                 r.addr7, r.speedHz, r.dsmType);
		}
		fAcpiLog.appendf("\n");
	}

	fAcpiLog.appendf("=== %s (found=%d _STA=0x%x _HID=%s _DDN=%s) ===\n",
	                 fFlm1.name, fFlm1.found ? 1 : 0, fFlm1.sta, fFlm1.hid, fFlm1.ddn);
	for (uint32_t j = 0; j < fFlm1.i2cCount; ++j) {
		const ParsedI2cRes &r = fFlm1.i2cs[j];
		fAcpiLog.appendf("  I2C[%u] %s (bus=%d) addr7=0x%02x speed=%u Hz\n",
		                 j, r.controller, static_cast<int>(r.busIdx), r.addr7, r.speedHz);
	}
	for (uint32_t j = 0; j < fFlm1.gpioCount; ++j) {
		const ParsedGpioRes &g = fFlm1.gpios[j];
		fAcpiLog.appendf("  GPIO[%u] acpiPin=%u grp=%d pad=%u phys=0x%llx initCfg=0x%08x\n",
		                 j, g.acpiPin, static_cast<int>(g.gpclGroup), g.padIdx,
		                 static_cast<unsigned long long>(g.padCfg0Phys), g.padCfgInitial);
	}
}

// ---- INT3472 GPIO & IMGCLKOUT Control ----
bool MbeIpu6Cam::setGpioOutputLocked(ParsedGpioRes *g, bool high, bool recordOn) {
	if (!g || !g->padCfg0Phys) return false;
	uint32_t before = 0, after = 0;
	if (!readPhys32(g->padCfg0Phys, &before) || before == 0xFFFFFFFFu) return false;
	// Same proven Alder Lake PADCFG0 manipulation as mb_fs2119.cpp:
	// Clear PMODE[12:10] (0x1C00), GPIOTXDIS[8] (0x0100), GPIOTXSTATE[0] (0x0001)
	const uint32_t desired = (before & ~0x1D01u) | (high ? 1u : 0u);
	if (!writePhys32(g->padCfg0Phys, desired)) return false;
	(void)readPhys32(g->padCfg0Phys, &after);
	if (recordOn) g->padCfgOn = after;
	else          g->padCfgOff = after;
	fProbeLog.appendf("    GPIO %s (pin=%u phys=0x%llx) -> %s (0x%08x -> 0x%08x)\n",
	                  int3472TypeName(g->dsmType), g->acpiPin,
	                  static_cast<unsigned long long>(g->padCfg0Phys),
	                  high ? "HIGH" : "LOW", before, after);
	return true;
}

bool MbeIpu6Cam::setDscClockLocked(const char *dscName, uint8_t clkIdx, bool enable, uint32_t mclkHz) {
	IOACPIPlatformDevice *dsc = findAcpiDeviceByName(dscName);
	if (!dsc) return false;
	OSData *uClk = makeAcpiUuid(0x82c0d13au, 0x78c5u, 0x4244u,
	                            0x9b, 0xb1, 0xeb, 0x8b, 0x53, 0x9a, 0x8d, 0x11);
	OSArray *pkg = OSArray::withCapacity(3);
	// Intel PCH ISCLK CLKF: 1 = 19.2 MHz, 0 = 24 MHz (matches Linux int3472_clk_and_regulator.c)
	const uint32_t freqSel = (mclkHz == 24000000u) ? 0u : 1u;
	OSNumber *a0 = OSNumber::withNumber(static_cast<unsigned long long>(clkIdx), 32);
	OSNumber *a1 = OSNumber::withNumber(enable ? 1ULL : 0ULL, 32);
	OSNumber *a2 = OSNumber::withNumber(static_cast<unsigned long long>(freqSel), 32);
	bool ok = false;
	if (uClk && pkg && a0 && a1 && a2) {
		uint32_t regBefore = 0, regAfter = 0;
		const uint64_t clkPhys = (fIclkBasePhys && clkIdx < 6)
		                             ? (fIclkBasePhys + static_cast<uint64_t>(clkIdx) * 0x0CULL)
		                             : 0;
		if (clkPhys) (void)readPhys32(clkPhys, &regBefore);
		pkg->setObject(a0);
		pkg->setObject(a1);
		pkg->setObject(a2);
		OSObject *res = nullptr;
		const IOReturn r = evalDsm(dsc, uClk, 0, 1, pkg, &res);
		if (res) res->release();
		ok = (r == kIOReturnSuccess);
		if (clkPhys) (void)readPhys32(clkPhys, &regAfter);
		fProbeLog.appendf("    IMGCLK %s._DSM(idx=%u en=%u freqSel=%u[%uHz]) -> ret=0x%x (iclk@0x%llx: 0x%02x->0x%02x)\n",
		                  dscName, clkIdx, enable ? 1u : 0u, freqSel, mclkHz, r,
		                  static_cast<unsigned long long>(clkPhys),
		                  regBefore & 0xFFu, regAfter & 0xFFu);
	}
	OSSafeReleaseNULL(a0);
	OSSafeReleaseNULL(a1);
	OSSafeReleaseNULL(a2);
	OSSafeReleaseNULL(pkg);
	OSSafeReleaseNULL(uClk);
	dsc->release();
	return ok;
}

void MbeIpu6Cam::powerSensorLocked(ParsedDsc *dsc, uint32_t mclkHz, bool on, bool enablePrivLed) {
	if (!dsc || !dsc->found) return;
	bool hasClkGpio = false;
	for (uint32_t i = 0; i < dsc->gpioCount; ++i) {
		if (dsc->gpios[i].dsmValid && dsc->gpios[i].dsmType == mbeipu::kInt3472GpioClkEnable) {
			hasClkGpio = true;
		}
	}

	if (on) {
		fProbeLog.appendf("  [PWR ON via %s]\n", dsc->name);
		// Step 1: Ensure RESET & POWERDOWN start in OFF (asserted) state
		for (uint32_t i = 0; i < dsc->gpioCount; ++i) {
			ParsedGpioRes &g = dsc->gpios[i];
			if (!g.dsmValid) continue;
			if (g.dsmType == mbeipu::kInt3472GpioReset || g.dsmType == mbeipu::kInt3472GpioPowerdown) {
				setGpioOutputLocked(&g, (g.sensorOnVal == 0), false);
			}
		}
		// Step 2: Enable POWER_ENABLE regulator GPIOs (and PRIV_LED if capturing)
		for (uint32_t i = 0; i < dsc->gpioCount; ++i) {
			ParsedGpioRes &g = dsc->gpios[i];
			if (!g.dsmValid) continue;
			if (g.dsmType == mbeipu::kInt3472GpioPowerEnable) {
				setGpioOutputLocked(&g, (g.sensorOnVal != 0), true);
			} else if (enablePrivLed && g.dsmType == mbeipu::kInt3472GpioPrivacyLed) {
				setGpioOutputLocked(&g, (g.sensorOnVal != 0), true);
			}
		}
		IOSleep(2);

		// Step 3: Enable sensor clock (GPIO CLK_EN or ACPI _DSM IMGCLKOUT)
		if (hasClkGpio) {
			for (uint32_t i = 0; i < dsc->gpioCount; ++i) {
				ParsedGpioRes &g = dsc->gpios[i];
				if (g.dsmValid && g.dsmType == mbeipu::kInt3472GpioClkEnable) {
					setGpioOutputLocked(&g, (g.sensorOnVal != 0), true);
				}
			}
		} else if (dsc->dsmClkSupported && dsc->hasCldb) {
			setDscClockLocked(dsc->name, dsc->cldb.clock_source, true, mclkHz);
		}
		IOSleep(2);

		// Step 4: Deassert POWERDOWN (drive to sensorOnVal)
		for (uint32_t i = 0; i < dsc->gpioCount; ++i) {
			ParsedGpioRes &g = dsc->gpios[i];
			if (g.dsmValid && g.dsmType == mbeipu::kInt3472GpioPowerdown) {
				setGpioOutputLocked(&g, (g.sensorOnVal != 0), true);
			}
		}
		IOSleep(2);

		// Step 5: Deassert RESET (drive to sensorOnVal), wait 12ms (HI846>=5ms, S5K3L6>=10ms)
		for (uint32_t i = 0; i < dsc->gpioCount; ++i) {
			ParsedGpioRes &g = dsc->gpios[i];
			if (g.dsmValid && g.dsmType == mbeipu::kInt3472GpioReset) {
				setGpioOutputLocked(&g, (g.sensorOnVal != 0), true);
			}
		}
		IOSleep(12);
	} else {
		fProbeLog.appendf("  [PWR OFF via %s]\n", dsc->name);
		// Reverse order: RESET OFF -> POWERDOWN OFF -> CLK OFF -> PRIV_LED OFF -> POWER_ENABLE OFF
		for (uint32_t i = 0; i < dsc->gpioCount; ++i) {
			ParsedGpioRes &g = dsc->gpios[i];
			if (g.dsmValid && g.dsmType == mbeipu::kInt3472GpioReset) {
				setGpioOutputLocked(&g, (g.sensorOnVal == 0), false);
			}
		}
		for (uint32_t i = 0; i < dsc->gpioCount; ++i) {
			ParsedGpioRes &g = dsc->gpios[i];
			if (g.dsmValid && g.dsmType == mbeipu::kInt3472GpioPowerdown) {
				setGpioOutputLocked(&g, (g.sensorOnVal == 0), false);
			}
		}
		if (hasClkGpio) {
			for (uint32_t i = 0; i < dsc->gpioCount; ++i) {
				ParsedGpioRes &g = dsc->gpios[i];
				if (g.dsmValid && g.dsmType == mbeipu::kInt3472GpioClkEnable) {
					setGpioOutputLocked(&g, (g.sensorOnVal == 0), false);
				}
			}
		} else if (dsc->dsmClkSupported && dsc->hasCldb) {
			setDscClockLocked(dsc->name, dsc->cldb.clock_source, false, mclkHz);
		}
		IOSleep(2);
		for (uint32_t i = 0; i < dsc->gpioCount; ++i) {
			ParsedGpioRes &g = dsc->gpios[i];
			if (!g.dsmValid) continue;
			if (g.dsmType == mbeipu::kInt3472GpioPowerEnable ||
			    g.dsmType == mbeipu::kInt3472GpioPrivacyLed) {
				setGpioOutputLocked(&g, (g.sensorOnVal == 0), false);
			}
		}
	}
}

void MbeIpu6Cam::probeSingleCameraLocked(ParsedLink *lnk) {
	if (!lnk || !lnk->found || lnk->sta == 0) return;
	lnk->probed     = true;
	lnk->chipIdOk   = false;
	lnk->chipId     = 0;
	lnk->chipRev    = 0;
	lnk->lastTxAbrt = 0;
	lnk->auxAckMask = 0;

	fProbeLog.appendf("=== Probing %s (%s / %s) ===\n", lnk->name, lnk->hid, lnk->ddn);
	if (!lnk->hasSsdb || lnk->i2cCount == 0) {
		fProbeLog.appendf("  skipped: missing SSDB (%d) or I2C CRS (%u)\n\n",
		                  lnk->hasSsdb ? 1 : 0, lnk->i2cCount);
		return;
	}

	const uint8_t dscId = lnk->ssdb.controllogicid;
	if (dscId >= 2 || !fDsc[dscId].found) {
		fProbeLog.appendf("  skipped: invalid controllogicid=%u\n\n", dscId);
		return;
	}
	ParsedDsc *dsc = &fDsc[dscId];
	uint32_t sensorI2cIdx = 0;
	for (uint32_t j = 0; j < lnk->i2cCount; ++j) {
		if (lnk->i2cs[j].dsmType == 0) {
			sensorI2cIdx = j;
			break;
		}
	}
	const int busIdx = lnk->i2cs[sensorI2cIdx].busIdx;
	const uint8_t sensorAddr = lnk->i2cs[sensorI2cIdx].addr7;
	const uint32_t mclkHz = lnk->ssdb.mclkspeed ? lnk->ssdb.mclkspeed : 19200000u;

	DwI2cSession i2c;
	if (!i2c.openBus(busIdx, &fProbeLog)) {
		fProbeLog.appendf("  ABORT: cannot open I2C%d\n\n", busIdx);
		return;
	}

	// Power on sensor via INT3472
	powerSensorLocked(dsc, mclkHz, true);

	const bool isHi846  = strEq(lnk->hid, "HYV0846");
	const bool isS5k3l6 = strEq(lnk->hid, "SSE5364");

	if (isHi846) {
		uint8_t lo = 0, hi = 0;
		bool okLo = i2c.readReg16(sensorAddr, mbeipu::kHi846RegChipIdL, &lo, 1, true);
		bool okHi = okLo && i2c.readReg16(sensorAddr, mbeipu::kHi846RegChipIdH, &hi, 1, true);
		if (!okHi) {
			// Retry at 100 kHz Standard Mode in case bus timing needs relaxation
			fProbeLog.appendf("  HI846 400kHz failed (abrt=0x%x), retrying 100kHz...\n", i2c.lastTxAbrt);
			okLo = i2c.readReg16(sensorAddr, mbeipu::kHi846RegChipIdL, &lo, 1, false);
			okHi = okLo && i2c.readReg16(sensorAddr, mbeipu::kHi846RegChipIdH, &hi, 1, false);
		}
		lnk->lastTxAbrt = i2c.lastTxAbrt;
		if (okHi) {
			lnk->chipId   = static_cast<uint16_t>((static_cast<uint16_t>(hi) << 8) | lo);
			lnk->chipIdOk = (lnk->chipId == mbeipu::kHi846ExpectedChipId);
			fProbeLog.appendf("  [HI846 @ I2C%d 0x%02x] ChipID=0x%04x (lo=0x%02x hi=0x%02x) -> %s\n",
			                  busIdx, sensorAddr, lnk->chipId, lo, hi,
			                  lnk->chipIdOk ? "PASS (MATCH 0x0846)" : "MISMATCH");
		} else {
			fProbeLog.appendf("  [HI846 @ I2C%d 0x%02x] READ FAILED (okLo=%d okHi=%d abrt=0x%x)\n",
			                  busIdx, sensorAddr, okLo ? 1 : 0, okHi ? 1 : 0, lnk->lastTxAbrt);
		}
	} else if (isS5k3l6) {
		uint8_t idBuf[2] = { 0, 0 };
		uint8_t revBuf[2] = { 0, 0 };
		bool okId = i2c.readReg16(sensorAddr, mbeipu::kS5k3l6RegChipId, idBuf, 2, true);
		if (!okId) {
			fProbeLog.appendf("  S5K3L6 400kHz failed (abrt=0x%x), retrying 100kHz...\n", i2c.lastTxAbrt);
			okId = i2c.readReg16(sensorAddr, mbeipu::kS5k3l6RegChipId, idBuf, 2, false);
		}
		lnk->lastTxAbrt = i2c.lastTxAbrt;
		if (okId) {
			lnk->chipId   = static_cast<uint16_t>((static_cast<uint16_t>(idBuf[0]) << 8) | idBuf[1]);
			lnk->chipIdOk = (lnk->chipId == mbeipu::kS5k3l6ExpectedChipId);
			if (i2c.readReg16(sensorAddr, mbeipu::kS5k3l6RegRevision, revBuf, 2, true)) {
				lnk->chipRev = static_cast<uint16_t>((static_cast<uint16_t>(revBuf[0]) << 8) | revBuf[1]);
			}
			fProbeLog.appendf("  [S5K3L6 @ I2C%d 0x%02x] ChipID=0x%04x rev=0x%04x -> %s\n",
			                  busIdx, sensorAddr, lnk->chipId, lnk->chipRev,
			                  lnk->chipIdOk ? "PASS (MATCH 0x30C6)" : "MISMATCH");
		} else {
			fProbeLog.appendf("  [S5K3L6 @ I2C%d 0x%02x] READ FAILED (abrt=0x%x)\n",
			                  busIdx, sensorAddr, lnk->lastTxAbrt);
		}
	} else {
		uint8_t b = 0;
		const bool ack = i2c.probeReadByte(sensorAddr, &b, true);
		lnk->lastTxAbrt = i2c.lastTxAbrt;
		fProbeLog.appendf("  [UNKNOWN %s @ I2C%d 0x%02x] 1B probe ack=%d val=0x%02x abrt=0x%x\n",
		                  lnk->hid, busIdx, sensorAddr, ack ? 1 : 0, b, lnk->lastTxAbrt);
	}

	// Probe auxiliary I2C devices listed in _CRS (e.g., DW9714 VCM / EEPROM) while powered on
	for (uint32_t j = 0; j < lnk->i2cCount; ++j) {
		if (j == sensorI2cIdx) continue;
		const uint8_t auxAddr = lnk->i2cs[j].addr7;
		if (lnk->i2cs[j].busIdx != busIdx) {
			fProbeLog.appendf("  [AUX #%u @ I2C%d 0x%02x dsmType=%u] different bus (skipped)\n",
			                  j, static_cast<int>(lnk->i2cs[j].busIdx), auxAddr, lnk->i2cs[j].dsmType);
			continue;
		}
		uint8_t rx = 0;
		const bool ack = i2c.probeReadByte(auxAddr, &rx, true);
		if (ack && j < 8) {
			lnk->auxAckMask |= static_cast<uint8_t>(1u << j);
			lnk->auxReadByte[j] = rx;
		}
		fProbeLog.appendf("  [AUX #%u @ I2C%d 0x%02x dsmType=%u] 1B read ack=%d byte=0x%02x abrt=0x%x\n",
		                  j, busIdx, auxAddr, lnk->i2cs[j].dsmType, ack ? 1 : 0, rx, i2c.lastTxAbrt);
	}

	// Always power off sensor cleanly and restore LPSS I2C to its original D3 state
	powerSensorLocked(dsc, mclkHz, false);
	i2c.closeBus();
	fProbeLog.appendf("  [I2C%d] closed & restored PM state (D%u)\n\n", busIdx, i2c.pmcsrBefore & 3u);
}

void MbeIpu6Cam::updateRegistrySummaryLocked() {
	char summary[256];
	snprintf(summary, sizeof(summary),
	         "v=%s run=%u ipu=%04x:%04x pm=D%u(d3=%u,d0=%u,ra=%u) sec=%u | LNK0(%s)=0x%04x(%s) | LNK1(%s)=0x%04x(%s) auxAck=0x%02x",
	         kDriverVersion, fRunCount, fIpu6.vid, fIpu6.did,
	         fIpuInD3 ? 3u : 0u, fD3EnterCount, fD0WakeCount, fD0ReauthCount,
	         (fIpu6.securityCtl & mbeipu::kIpu6SecFwSecureMode) ? 1u : 0u,
	         fLnk[0].hid, fLnk[0].chipId, fLnk[0].chipIdOk ? "OK" : "FAIL",
	         fLnk[1].hid, fLnk[1].chipId, fLnk[1].chipIdOk ? "OK" : "FAIL",
	         fLnk[1].auxAckMask);
	setProperty("MbeIpu6Summary", summary);
}

void MbeIpu6Cam::runPhase1Bringup(bool forceProbe) {
	IOLockLock(fLock);
	if (fStopping || fSleeping) {
		IOLockUnlock(fLock);
		return;
	}
	++fRunCount;
	const bool doHwProbe = (!fAcpiOnly || forceProbe);
	fProbeLog.reset();
	fProbeLog.appendf("MbeIpu6Cam Phase 1 Probe (v%s, run=%u, acpiOnly=%d, forceProbe=%d)\n\n",
	                  kDriverVersion, fRunCount, fAcpiOnly ? 1 : 0, forceProbe ? 1 : 0);

	// Wake IPU0 to D0 temporarily if idle in D3hot, then refresh Buttress registers
	(void)ensureIpu0D0Locked("phase1");
	readIpu6ButtressLocked();
	parseIpu0AcpiLocked();

	// Resolve \_SB GPCL GPIO mapping table
	IOACPIPlatformDevice *dsc0 = findAcpiDeviceByName("DSC0");
	IOACPIPlatformDevice *sb   = dsc0 ? findAcpiAncestorWithMethod(dsc0, "GINF") : nullptr;
	if (!sb) {
		IOACPIPlatformDevice *lnk0 = findAcpiDeviceByName("LNK0");
		if (lnk0) {
			sb = findAcpiAncestorWithMethod(lnk0, "GINF");
			lnk0->release();
		}
	}
	OSSafeReleaseNULL(dsc0);

	initGpclTableLocked(sb);
	parseDscLocked(sb, "DSC0", &fDsc[0]);
	parseDscLocked(sb, "DSC1", &fDsc[1]);
	parseLinkLocked("LNK0", &fLnk[0], false);
	parseLinkLocked("LNK1", &fLnk[1], false);
	parseLinkLocked("FLM1", &fFlm1, true);
	OSSafeReleaseNULL(sb);

	dumpAcpiSummaryLocked();

	if (doHwProbe) {
		probeSingleCameraLocked(&fLnk[0]);
		probeSingleCameraLocked(&fLnk[1]);
	} else {
		fProbeLog.appendf("Skipped GPIO/ICLK/I2C probe due to -mbeipu-acpi-only (run `sudo sysctl debug.mbeipu.reprobe=2` to probe live).\n");
	}

	fRunDone = true;
	if (!fLiveActive && !fFw.isIsysReady() && !fFw.isIsysPowered() && !fFw.isPsysPowered()) {
		enterIpu0D3HotLocked("phase1-idle");
	}
	updateRegistrySummaryLocked();

	CLOG("Phase1 run=%u done: IPU6 pm=D%u sec=%u sku=0x%x | LNK0(%s I2C%d@0x%02x)=0x%04x(%s) | LNK1(%s I2C%d@0x%02x)=0x%04x(%s) aux=0x%02x",
	     fRunCount,
	     fIpuInD3 ? 3u : 0u,
	     (fIpu6.securityCtl & mbeipu::kIpu6SecFwSecureMode) ? 1u : 0u,
	     fIpu6.sku,
	     fLnk[0].hid, fLnk[0].i2cCount ? static_cast<int>(fLnk[0].i2cs[0].busIdx) : -1,
	     fLnk[0].i2cCount ? fLnk[0].i2cs[0].addr7 : 0,
	     fLnk[0].chipId, fLnk[0].chipIdOk ? "PASS" : "FAIL",
	     fLnk[1].hid, fLnk[1].i2cCount ? static_cast<int>(fLnk[1].i2cs[0].busIdx) : -1,
	     fLnk[1].i2cCount ? fLnk[1].i2cs[0].addr7 : 0,
	     fLnk[1].chipId, fLnk[1].chipIdOk ? "PASS" : "FAIL",
	     fLnk[1].auxAckMask);

	IOLockUnlock(fLock);
}

void MbeIpu6Cam::formatInfo(char *buf, size_t len) {
	if (!buf || len == 0) return;
	IOLockLock(fLock);
	// PCI config-space reads are safe in D3hot and do NOT wake IPU0
	const uint16_t liveCmd   = fPCI ? fPCI->configRead16(0x04) : fLastPciCmd;
	const uint16_t livePmcsr = (fPCI && fIpu6.pmCap) ? fPCI->configRead16(fIpu6.pmCap + 4u) : fLastPmcsr;
	const uint32_t liveD     = livePmcsr & 3u;
	snprintf(buf, len,
	         "version=%s runDone=%d runCount=%u acpiOnly=%d noD3=%d\n"
	         "ipu6: %04x:%04x subsys=%04x:%04x rev=0x%02x bar0=0x%llx(len=0x%llx) pwr=0x%08x sec=0x%08x(secure=%u) sku=0x%08x btrs=0x%08x\n"
	         "pm: state=D%u inD3=%d cmd=0x%04x pmcsr=0x%04x pmCap=0x%02x d3Enter=%u d0Wake=%u reauth=%u sleep=%u wake=%u live=%d isys=%d authed=%d\n"
	         "LNK0 (Front): found=%d sta=0x%x hid=%s mod=%s csiPort=%u lanes=%u mclk=%u dsc=DSC%u i2c=I2C%d@0x%02x probed=%d chipId=0x%04x ok=%d abrt=0x%x\n"
	         "LNK1 (Rear):  found=%d sta=0x%x hid=%s mod=%s csiPort=%u lanes=%u mclk=%u dsc=DSC%u i2c=I2C%d@0x%02x vcm=%s probed=%d chipId=0x%04x rev=0x%04x ok=%d auxAck=0x%02x abrt=0x%x\n"
	         "DSC0: found=%d sta=0x%x imgclk=%u gpios=%u dsmClk=%d | DSC1: found=%d sta=0x%x imgclk=%u gpios=%u dsmClk=%d\n"
	         "FLM1: found=%d sta=0x%x hid=%s i2c=I2C%d@0x%02x gpios=%u\n",
	         kDriverVersion, fRunDone ? 1 : 0, fRunCount, fAcpiOnly ? 1 : 0, fNoIdleD3 ? 1 : 0,
	         fIpu6.vid, fIpu6.did, fIpu6.svid, fIpu6.sdid, fIpu6.revId,
	         static_cast<unsigned long long>(fIpu6.bar0Phys),
	         static_cast<unsigned long long>(fIpu6.bar0Len),
	         fIpu6.pwrState, fIpu6.securityCtl,
	         (fIpu6.securityCtl & mbeipu::kIpu6SecFwSecureMode) ? 1u : 0u,
	         fIpu6.sku, fIpu6.btrsCtrl,
	         liveD, fIpuInD3 ? 1 : 0, liveCmd, livePmcsr, fIpu6.pmCap,
	         fD3EnterCount, fD0WakeCount, fD0ReauthCount, fSleepCount, fWakeCount,
	         fLiveActive ? 1 : 0, fFw.isIsysReady() ? 1 : 0, fFw.isAuthed() ? 1 : 0,
	         fLnk[0].found ? 1 : 0, fLnk[0].sta, fLnk[0].hid, fLnk[0].moduleId,
	         fLnk[0].ssdb.link, fLnk[0].ssdb.lanes, fLnk[0].ssdb.mclkspeed, fLnk[0].ssdb.controllogicid,
	         fLnk[0].i2cCount ? static_cast<int>(fLnk[0].i2cs[0].busIdx) : -1,
	         fLnk[0].i2cCount ? fLnk[0].i2cs[0].addr7 : 0,
	         fLnk[0].probed ? 1 : 0, fLnk[0].chipId, fLnk[0].chipIdOk ? 1 : 0, fLnk[0].lastTxAbrt,
	         fLnk[1].found ? 1 : 0, fLnk[1].sta, fLnk[1].hid, fLnk[1].moduleId,
	         fLnk[1].ssdb.link, fLnk[1].ssdb.lanes, fLnk[1].ssdb.mclkspeed, fLnk[1].ssdb.controllogicid,
	         fLnk[1].i2cCount ? static_cast<int>(fLnk[1].i2cs[0].busIdx) : -1,
	         fLnk[1].i2cCount ? fLnk[1].i2cs[0].addr7 : 0,
	         vcmTypeName(fLnk[1].ssdb.vcmtype),
	         fLnk[1].probed ? 1 : 0, fLnk[1].chipId, fLnk[1].chipRev,
	         fLnk[1].chipIdOk ? 1 : 0, fLnk[1].auxAckMask, fLnk[1].lastTxAbrt,
	         fDsc[0].found ? 1 : 0, fDsc[0].sta, fDsc[0].cldb.clock_source, fDsc[0].gpioCount, fDsc[0].dsmClkSupported ? 1 : 0,
	         fDsc[1].found ? 1 : 0, fDsc[1].sta, fDsc[1].cldb.clock_source, fDsc[1].gpioCount, fDsc[1].dsmClkSupported ? 1 : 0,
	         fFlm1.found ? 1 : 0, fFlm1.sta, fFlm1.hid,
	         fFlm1.i2cCount ? static_cast<int>(fFlm1.i2cs[0].busIdx) : -1,
	         fFlm1.i2cCount ? fFlm1.i2cs[0].addr7 : 0,
	         fFlm1.gpioCount);
	IOLockUnlock(fLock);
}

void MbeIpu6Cam::copyLog(bool isAcpi, char *buf, size_t len) {
	if (!buf || len == 0) return;
	IOLockLock(fLock);
	const LogBuf &src = isAcpi ? fAcpiLog : fProbeLog;
	if (src.data && src.len > 0) {
		size_t n = (src.len < len - 1) ? src.len : (len - 1);
		memcpy(buf, src.data, n);
		buf[n] = '\0';
	} else {
		snprintf(buf, len, "(empty - waiting for Phase 1 worker)");
	}
	IOLockUnlock(fLock);
}

void MbeIpu6Cam::copyFwLog(char *buf, size_t len) {
	if (!buf || len == 0) return;
	IOLockLock(fLock);
	fFw.copyFwLog(buf, len);
	IOLockUnlock(fLock);
}

IOReturn MbeIpu6Cam::ucGetStatus(mbeipu::MbeIpuStatusOut *out) {
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	IOLockLock(fLock);
	fFw.fillStatus(out, !fIpuInD3);
	out->frontChipId    = fLnk[0].chipId;
	out->rearChipId     = fLnk[1].chipId;
	out->frontOk        = fLnk[0].chipIdOk ? 1u : 0u;
	out->rearOk         = fLnk[1].chipIdOk ? 1u : 0u;
	out->rearAuxAckMask = fLnk[1].auxAckMask;
	out->streamActive   = fLiveActive ? 1u : 0u;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn MbeIpu6Cam::ucLoadFwChunk(uint32_t offset, uint32_t totalSize,
                                   const uint8_t *bytes, uint32_t len) {
	IOLockLock(fLock);
	if (fStopping || fSleeping) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	const bool ok = fFw.uploadFwChunk(offset, totalSize, bytes, len);
	IOLockUnlock(fLock);
	return ok ? kIOReturnSuccess : kIOReturnBadArgument;
}

IOReturn MbeIpu6Cam::ucAuthFw(mbeipu::MbeIpuStatusOut *out) {
	IOLockLock(fLock);
	if (fStopping || fSleeping || !fPCI || !ensureIpu0D0Locked("auth")) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	const bool ok = fFw.authenticateFirmware();
	if (out) {
		memset(out, 0, sizeof(*out));
		fFw.fillStatus(out, true);
		out->frontChipId    = fLnk[0].chipId;
		out->rearChipId     = fLnk[1].chipId;
		out->frontOk        = fLnk[0].chipIdOk ? 1u : 0u;
		out->rearOk         = fLnk[1].chipIdOk ? 1u : 0u;
		out->rearAuxAckMask = fLnk[1].auxAckMask;
	}
	if (!fLiveActive && !fFw.isIsysReady() && !fFw.isIsysPowered() && !fFw.isPsysPowered()) {
		enterIpu0D3HotLocked("auth-idle");
	}
	updateRegistrySummaryLocked();
	IOLockUnlock(fLock);
	return ok ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn MbeIpu6Cam::ucStartIsys(mbeipu::MbeIpuStatusOut *out) {
	IOLockLock(fLock);
	if (fStopping || fSleeping || !fPCI || !ensureIpu0D0Locked("start-isys")) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	bool ok = ensureAuthAfterWakeLocked("start-isys");
	if (ok) {
		ok = fFw.startIsys();
	}
	if (out) {
		memset(out, 0, sizeof(*out));
		fFw.fillStatus(out, true);
		out->frontChipId    = fLnk[0].chipId;
		out->rearChipId     = fLnk[1].chipId;
		out->frontOk        = fLnk[0].chipIdOk ? 1u : 0u;
		out->rearOk         = fLnk[1].chipIdOk ? 1u : 0u;
		out->rearAuxAckMask = fLnk[1].auxAckMask;
	}
	if (!ok && !fLiveActive && !fFw.isIsysReady() && !fFw.isIsysPowered() && !fFw.isPsysPowered()) {
		enterIpu0D3HotLocked("start-isys-fail");
	}
	updateRegistrySummaryLocked();
	IOLockUnlock(fLock);
	return ok ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn MbeIpu6Cam::ucStopIsys(mbeipu::MbeIpuStatusOut *out) {
	IOLockLock(fLock);
	bool ok = true;
	if (!fIpuInD3 && (fFw.isIsysReady() || fFw.isIsysPowered())) {
		ok = fFw.stopIsys();
	}
	if (out) {
		memset(out, 0, sizeof(*out));
		fFw.fillStatus(out, !fIpuInD3);
		out->frontChipId    = fLnk[0].chipId;
		out->rearChipId     = fLnk[1].chipId;
		out->frontOk        = fLnk[0].chipIdOk ? 1u : 0u;
		out->rearOk         = fLnk[1].chipIdOk ? 1u : 0u;
		out->rearAuxAckMask = fLnk[1].auxAckMask;
	}
	enterIpu0D3HotLocked("stop-isys");
	updateRegistrySummaryLocked();
	IOLockUnlock(fLock);
	return ok ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn MbeIpu6Cam::ucProbeSensors(mbeipu::MbeIpuStatusOut *out) {
	runPhase1Bringup(true);
	return ucGetStatus(out);
}

bool MbeIpu6Cam::initSensorForCaptureLocked(DwI2cSession *i2c, uint32_t camId, uint8_t sensorAddr,
                                            uint8_t vcmAddr, uint32_t exposure, uint32_t gain,
                                            uint32_t vcmPos, bool fullRes) {
	mbeipu::FwLogBuf *log = fFw.logBuf();
	uint32_t failIdx = 0;

	if (camId == mbeipu::kMbeIpuCamFront) {
		// Front: SK Hynix HI846 (3280x2464 SGBRG10, 4 lanes, 19.2 MHz)
		if (!i2c->writeRegTable(sensorAddr, mbeipu::kHi846Init,
		                        sizeof(mbeipu::kHi846Init) / sizeof(mbeipu::kHi846Init[0]), &failIdx)) {
			log->appendf("  [SENSOR HI846] init table failed at idx=%u (abrt=0x%x)\n",
			             failIdx, i2c->lastTxAbrt);
			return false;
		}
		if (!i2c->writeRegTable(sensorAddr, mbeipu::kHi846Full,
		                        sizeof(mbeipu::kHi846Full) / sizeof(mbeipu::kHi846Full[0]), &failIdx)) {
			log->appendf("  [SENSOR HI846] full table failed at idx=%u (abrt=0x%x)\n",
			             failIdx, i2c->lastTxAbrt);
			return false;
		}
		const uint16_t fll  = 2526u;
		uint32_t expVal     = exposure ? exposure : 2200u;
		if (expVal < 6u) expVal = 6u;
		if (expVal > fll - 6u) expVal = fll - 6u;
		uint32_t gainVal    = gain ? gain : 0x40u; // ~5x analog gain for indoor scenes
		if (gainVal > 240u) gainVal = 240u;

		bool ok = i2c->writeReg16(sensorAddr, 0x0006u, fll, 2u) &&
		          i2c->writeReg16(sensorAddr, 0x0074u, static_cast<uint16_t>(expVal), 2u) &&
		          i2c->writeReg16(sensorAddr, 0x0077u, static_cast<uint16_t>(gainVal), 1u) &&
		          i2c->writeReg16(sensorAddr, 0x0078u, 512u, 2u) &&
		          i2c->writeReg16(sensorAddr, 0x007Au, 512u, 2u) &&
		          i2c->writeReg16(sensorAddr, 0x007Cu, 512u, 2u) &&
		          i2c->writeReg16(sensorAddr, 0x007Eu, 512u, 2u);
		log->appendf("  [SENSOR HI846] init+3280x2464 OK=%d (exp=%u gain=%u abrt=0x%x)\n",
		             ok ? 1 : 0, expVal, gainVal, i2c->lastTxAbrt);
		return ok;
	}

	// Rear: Samsung S5K3L6 (2072x1552 binned or 4208x3120 full SGRBG10, 4 lanes, 19.2 MHz)
	bool ok = i2c->writeReg16(sensorAddr, 0x0100u, 0x0000u, 2u) &&
	          i2c->writeReg16(sensorAddr, 0x0000u, 0x0060u, 2u) &&
	          i2c->writeReg16(sensorAddr, 0x0000u, 0x30C6u, 2u);
	if (!ok) {
		log->appendf("  [SENSOR S5K3L6] header reset failed (abrt=0x%x)\n", i2c->lastTxAbrt);
		return false;
	}
	IOSleep(10);
	ok = i2c->writeReg16(sensorAddr, 0x0A02u, 0x3400u, 2u) &&
	     i2c->writeReg16(sensorAddr, 0x3242u, 0x2020u, 2u) &&
	     i2c->writeReg16(sensorAddr, 0x0114u, 0x0330u, 2u) &&
	     i2c->writeReg16(sensorAddr, 0x0110u, 0x0002u, 2u) &&
	     i2c->writeReg16(sensorAddr, 0x0300u, 0x0006u, 2u);
	if (!ok) {
		log->appendf("  [SENSOR S5K3L6] pre-init regs failed (abrt=0x%x)\n", i2c->lastTxAbrt);
		return false;
	}
	if (!i2c->writeRegTable(sensorAddr, mbeipu::kS5k3l6Init,
	                        sizeof(mbeipu::kS5k3l6Init) / sizeof(mbeipu::kS5k3l6Init[0]), &failIdx)) {
		log->appendf("  [SENSOR S5K3L6] init table failed at idx=%u (abrt=0x%x)\n",
		             failIdx, i2c->lastTxAbrt);
		return false;
	}
	const mbeipu::SensorReg *modeTbl = fullRes ? mbeipu::kS5k3l6Full : mbeipu::kS5k3l6Binned;
	const size_t modeCnt = fullRes
	    ? (sizeof(mbeipu::kS5k3l6Full) / sizeof(mbeipu::kS5k3l6Full[0]))
	    : (sizeof(mbeipu::kS5k3l6Binned) / sizeof(mbeipu::kS5k3l6Binned[0]));
	if (!i2c->writeRegTable(sensorAddr, modeTbl, modeCnt, &failIdx)) {
		log->appendf("  [SENSOR S5K3L6] mode table failed at idx=%u (abrt=0x%x)\n",
		             failIdx, i2c->lastTxAbrt);
		return false;
	}

	const uint16_t fll = 3253u;
	uint32_t expVal    = exposure ? exposure : 1600u;
	if (expVal < 4u) expVal = 4u;
	if (expVal > fll - 8u) expVal = fll - 8u;
	uint32_t gainVal   = gain ? gain : 128u; // 4x analog gain (32 = 1x, max 512 = 16x)
	if (gainVal < 32u) gainVal = 32u;
	if (gainVal > 512u) gainVal = 512u;

	ok = i2c->writeReg16(sensorAddr, 0x0340u, fll, 2u) &&
	     i2c->writeReg16(sensorAddr, 0x0202u, static_cast<uint16_t>(expVal), 2u) &&
	     i2c->writeReg16(sensorAddr, 0x0204u, static_cast<uint16_t>(gainVal), 2u);
	if (!ok) {
		log->appendf("  [SENSOR S5K3L6] exposure/gain failed (abrt=0x%x)\n", i2c->lastTxAbrt);
		return false;
	}

	// Set DW9714 VCM focus position if present
	if (vcmAddr != 0) {
		uint32_t pos = vcmPos ? vcmPos : 350u;
		if (pos > 1023u) pos = 1023u;
		const uint16_t vcmWord = static_cast<uint16_t>(pos << 4);
		const uint8_t vcmBytes[2] = {
			static_cast<uint8_t>((vcmWord >> 8) & 0xFFu),
			static_cast<uint8_t>(vcmWord & 0xFFu),
		};
		const bool vcmOk = i2c->writeBytes(vcmAddr, vcmBytes, 2u);
		if (vcmOk) IOSleep(15);
		log->appendf("  [VCM DW9714@0x%02x] pos=%u (word=0x%04x) -> %s\n",
		             vcmAddr, pos, vcmWord, vcmOk ? "OK" : "FAIL");
	}
	log->appendf("  [SENSOR S5K3L6] init+%s OK (exp=%u gain=%u)\n",
	             fullRes ? "4208x3120" : "2072x1552", expVal, gainVal);
	return true;
}

bool MbeIpu6Cam::setSensorStreamingLocked(DwI2cSession *i2c, uint32_t camId, uint8_t sensorAddr,
                                          uint8_t vcmAddr, bool enable) {
	mbeipu::FwLogBuf *log = fFw.logBuf();
	if (camId == mbeipu::kMbeIpuCamFront) {
		const bool ok = i2c->writeReg16(sensorAddr, 0x0A00u, enable ? 0x01u : 0x00u, 1u);
		if (!enable) IOSleep(20);
		log->appendf("  [SENSOR HI846] STREAM_%s -> %s (abrt=0x%x)\n",
		             enable ? "ON" : "OFF", ok ? "OK" : "FAIL", i2c->lastTxAbrt);
		return ok;
	}
	if (enable) {
		const bool ok = i2c->writeReg16(sensorAddr, 0x3C1Eu, 0x0100u, 2u) &&
		                i2c->writeReg16(sensorAddr, 0x0100u, 0x0100u, 2u) &&
		                i2c->writeReg16(sensorAddr, 0x3C1Eu, 0x0000u, 2u);
		log->appendf("  [SENSOR S5K3L6] STREAM_ON -> %s (abrt=0x%x)\n",
		             ok ? "OK" : "FAIL", i2c->lastTxAbrt);
		return ok;
	}
	const bool ok = i2c->writeReg16(sensorAddr, 0x0100u, 0x0000u, 2u);
	IOSleep(35);
	if (vcmAddr != 0) {
		const uint8_t zero[2] = { 0, 0 };
		(void)i2c->writeBytes(vcmAddr, zero, 2u);
	}
	log->appendf("  [SENSOR S5K3L6] STREAM_OFF -> %s (abrt=0x%x)\n",
	             ok ? "OK" : "FAIL", i2c->lastTxAbrt);
	return ok;
}

IOReturn MbeIpu6Cam::ucCaptureFrame(uint32_t camId, uint32_t numFrames, uint32_t exposure,
                                    uint32_t gain, uint32_t vcmPos, uint32_t fullRes,
                                    mbeipu::MbeIpuCaptureInfoOut *out) {
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	out->abiVersion      = mbeipu::kMbeIpuUserClientAbiVersion;
	out->camId           = camId;
	out->framesRequested = numFrames ? numFrames : 4u;

	IOLockLock(fLock);
	if (fLiveActive) {
		stopLiveStreamLocked(false);
	}
	if (fStopping || fSleeping || !fPCI || !fIpuRegs || camId > 1u) {
		out->captureStage = 500;
		out->captureError = 1;
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}

	ParsedLink &lnk = fLnk[camId];
	if (!lnk.found || !lnk.hasSsdb || lnk.i2cCount == 0 || lnk.ssdb.controllogicid >= 2u) {
		out->captureStage = 501;
		out->captureError = 2;
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}

	mbeipu::FwLogBuf *log = fFw.logBuf();
	log->appendf("\n=== Stage 2B Capture: %s (%s, camId=%u, frames=%u, fullRes=%u) ===\n",
	             lnk.name, lnk.hid, camId, out->framesRequested, fullRes ? 1u : 0u);

	if (!ensureIpu0D0Locked("capture")) {
		out->captureStage = 500;
		out->captureError = 1;
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}

	if (!ensureAuthAfterWakeLocked("capture")) {
		log->appendf("  [CAP] ERROR: CSE firmware not authenticated yet!\n");
		out->captureStage = 502;
		out->captureError = 3;
		enterIpu0D3HotLocked("capture-noauth");
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}
	if (!fFw.isIsysReady()) {
		if (!fFw.startIsys()) {
			out->captureStage = 503;
			out->captureError = 4;
			enterIpu0D3HotLocked("capture-isys-fail");
			IOLockUnlock(fLock);
			return kIOReturnSuccess;
		}
	}

	// Resolve sensor I2C bus, addr, optional VCM addr, CSI port, lanes, mode geometry
	uint32_t sensorI2cIdx = 0;
	uint8_t  vcmAddr = 0;
	for (uint32_t j = 0; j < lnk.i2cCount; ++j) {
		if (lnk.i2cs[j].dsmType == 0) sensorI2cIdx = j;
		else if (lnk.i2cs[j].dsmType == 1) vcmAddr = lnk.i2cs[j].addr7;
	}
	const int      busIdx     = lnk.i2cs[sensorI2cIdx].busIdx;
	const uint8_t  sensorAddr = lnk.i2cs[sensorI2cIdx].addr7;
	const uint32_t mclkHz     = lnk.ssdb.mclkspeed ? lnk.ssdb.mclkspeed : 19200000u;
	const uint32_t csiPort    = lnk.ssdb.link;
	const uint32_t nlanes     = lnk.ssdb.lanes ? lnk.ssdb.lanes : 4u;
	ParsedDsc     *dsc        = &fDsc[lnk.ssdb.controllogicid];

	uint32_t width  = 0;
	uint32_t height = 0;
	if (camId == mbeipu::kMbeIpuCamFront) {
		width           = 3280u;
		height          = 2464u;
		out->bayerOrder = mbeipu::kBayerGBRG;
	} else {
		width           = fullRes ? 4208u : 2072u;
		height          = fullRes ? 3120u : 1552u;
		out->bayerOrder = mbeipu::kBayerGRBG;
	}

	DwI2cSession i2c;
	if (!i2c.openBus(busIdx, nullptr)) {
		log->appendf("  [CAP] ERROR: failed to open I2C%d\n", busIdx);
		out->captureStage = 510;
		out->captureError = 10;
		if (fFw.isIsysReady() || fFw.isIsysPowered()) {
			(void)fFw.stopIsys();
		}
		enterIpu0D3HotLocked("capture-i2c-fail");
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}

	// 1. Power on sensor (with privacy LED ON) & program init + mode regs (in STANDBY)
	powerSensorLocked(dsc, mclkHz, true, true);

	bool sensorStreaming = false;
	bool ok = initSensorForCaptureLocked(&i2c, camId, sensorAddr, vcmAddr,
	                                     exposure, gain, vcmPos, fullRes != 0);
	if (!ok) {
		out->captureStage = 520;
		out->captureError = 20;
	}

	// 2. ISYS STREAM_OPEN -> STREAM_START_AND_CAPTURE -> CSI-2 RX + MCD D-PHY enable
	if (ok) {
		ok = fFw.beginStreamCapture(csiPort, nlanes, width, height, out);
	}

	// 3. Sensor STREAM_ON via I2C!
	if (ok) {
		sensorStreaming = setSensorStreamingLocked(&i2c, camId, sensorAddr, vcmAddr, true);
		if (!sensorStreaming) {
			out->captureStage = 645;
			out->captureError = 45;
			ok = false;
		}
	}

	// 4. Wait for real Bayer frames via ISYS SYSCOM!
	if (ok) {
		(void)fFw.waitAndCaptureFrames(csiPort, out->framesRequested, out);
	}

	// 5. Clean teardown (exact reverse order matching Linux ipu6_isys_video_set_streaming(0))
	fFw.stopStreamFlushAndPhy(csiPort, out);
	if (sensorStreaming) {
		(void)setSensorStreamingLocked(&i2c, camId, sensorAddr, vcmAddr, false);
	}
	fFw.stopStreamClose(out);
	powerSensorLocked(dsc, mclkHz, false, false);
	i2c.closeBus();
	if (fFw.isIsysReady() || fFw.isIsysPowered()) {
		(void)fFw.stopIsys();
	}
	enterIpu0D3HotLocked("capture-idle");
	updateRegistrySummaryLocked();

	CLOG("Capture cam=%u (%ux%u): frames=%u/%u SOF=%u EOF=%u csiErr=0x%x min=%u max=%u mean=%u nz=%u stage=%u err=%u",
	     camId, out->width, out->height, out->framesCaptured, out->framesRequested,
	     out->sofCount, out->eofCount, out->csiErrorMask,
	     out->sampleMin, out->sampleMax, out->sampleMean, out->nonZeroPixels,
	     out->captureStage, out->captureError);

	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn MbeIpu6Cam::ucReadFrameChunk(uint32_t offset, uint32_t len, uint8_t *outBuf, uint32_t *outCopied) {
	if (!outBuf || !outCopied) return kIOReturnBadArgument;
	IOLockLock(fLock);
	const bool ok = fFw.readCapturedFrameChunk(offset, outBuf, len, outCopied);
	IOLockUnlock(fLock);
	return ok ? kIOReturnSuccess : kIOReturnBadArgument;
}

// ---- Phase 3 Live Triple-Buffer Streaming Endpoints ----
void MbeIpu6Cam::stopLiveStreamLocked(bool stopIsysToo) {
	if (fLiveActive) {
		fFw.stopLiveFlushAndPhy(fLiveCsiPort);
		if (fLiveI2c.active) {
			(void)setSensorStreamingLocked(&fLiveI2c, fLiveCamId, fLiveSensorAddr, fLiveVcmAddr, false);
		}
		fFw.stopLiveClose();
		if (fLiveDscId < 2u) {
			powerSensorLocked(&fDsc[fLiveDscId], fLiveMclkHz, false, false);
		}
		fLiveI2c.closeBus();
		fLiveActive = false;
		fLiveOwner  = nullptr;
		CLOG("Live stream stopped cleanly (cam=%u stopIsys=%d)", fLiveCamId, stopIsysToo ? 1 : 0);
	}
	if (stopIsysToo) {
		if (!fIpuInD3 && (fFw.isIsysReady() || fFw.isIsysPowered())) {
			(void)fFw.stopIsys();
		}
		enterIpu0D3HotLocked("stream-stop");
		updateRegistrySummaryLocked();
	}
}

IOReturn MbeIpu6Cam::ucStreamStart(MbeIpu6UserClient *client, uint32_t camId, uint32_t fullRes,
                                   uint32_t exposure, uint32_t gain, uint32_t vcmPos,
                                   mbeipu::MbeIpuStreamInfoOut *out) {
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	out->abiVersion = mbeipu::kMbeIpuUserClientAbiVersion;
	out->camId      = camId;

	IOLockLock(fLock);
	if (fLiveActive) {
		stopLiveStreamLocked(false);
	}
	if (fStopping || fSleeping || !fPCI || camId > 1u) {
		out->stage = 700; out->error = 1;
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}

	ParsedLink &lnk = fLnk[camId];
	if (!lnk.found || !lnk.hasSsdb || lnk.i2cCount == 0 || lnk.ssdb.controllogicid >= 2u) {
		out->stage = 701; out->error = 2;
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}

	if (!ensureIpu0D0Locked("stream-start")) {
		out->stage = 700; out->error = 1;
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}

	if (!ensureAuthAfterWakeLocked("stream-start")) {
		out->stage = 702; out->error = 3;
		enterIpu0D3HotLocked("stream-start-noauth");
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}
	if (!fFw.isIsysReady()) {
		if (!fFw.startIsys()) {
			out->stage = 703; out->error = 4;
			enterIpu0D3HotLocked("stream-start-isys-fail");
			IOLockUnlock(fLock);
			return kIOReturnSuccess;
		}
	}

	uint32_t sensorI2cIdx = 0;
	uint8_t  vcmAddr = 0;
	for (uint32_t j = 0; j < lnk.i2cCount; ++j) {
		if (lnk.i2cs[j].dsmType == 0) sensorI2cIdx = j;
		else if (lnk.i2cs[j].dsmType == 1) vcmAddr = lnk.i2cs[j].addr7;
	}
	const int      busIdx     = lnk.i2cs[sensorI2cIdx].busIdx;
	const uint8_t  sensorAddr = lnk.i2cs[sensorI2cIdx].addr7;
	const uint32_t mclkHz     = lnk.ssdb.mclkspeed ? lnk.ssdb.mclkspeed : 19200000u;
	const uint32_t csiPort    = lnk.ssdb.link;
	const uint32_t nlanes     = lnk.ssdb.lanes ? lnk.ssdb.lanes : 4u;
	const uint8_t  dscId      = lnk.ssdb.controllogicid;

	uint32_t width = 0, height = 0;
	if (camId == mbeipu::kMbeIpuCamFront) {
		width           = 3280u;
		height          = 2464u;
		out->bayerOrder = mbeipu::kBayerGBRG;
	} else {
		width           = fullRes ? 4208u : 2072u;
		height          = fullRes ? 3120u : 1552u;
		out->bayerOrder = mbeipu::kBayerGRBG;
	}

	if (!fLiveI2c.openBus(busIdx, nullptr)) {
		out->stage = 705; out->error = 5;
		if (fFw.isIsysReady() || fFw.isIsysPowered()) (void)fFw.stopIsys();
		enterIpu0D3HotLocked("stream-i2c-fail");
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}

	powerSensorLocked(&fDsc[dscId], mclkHz, true, true);

	if (!initSensorForCaptureLocked(&fLiveI2c, camId, sensorAddr, vcmAddr,
	                                exposure, gain, vcmPos, fullRes != 0)) {
		powerSensorLocked(&fDsc[dscId], mclkHz, false, false);
		fLiveI2c.closeBus();
		if (fFw.isIsysReady() || fFw.isIsysPowered()) (void)fFw.stopIsys();
		enterIpu0D3HotLocked("stream-sensor-fail");
		out->stage = 706; out->error = 6;
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}

	if (!fFw.beginLiveStream(csiPort, nlanes, width, height, out)) {
		fFw.stopLiveFlushAndPhy(csiPort);
		fFw.stopLiveClose();
		powerSensorLocked(&fDsc[dscId], mclkHz, false, false);
		fLiveI2c.closeBus();
		if (fFw.isIsysReady() || fFw.isIsysPowered()) (void)fFw.stopIsys();
		enterIpu0D3HotLocked("stream-open-fail");
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}

	if (!setSensorStreamingLocked(&fLiveI2c, camId, sensorAddr, vcmAddr, true)) {
		fFw.stopLiveFlushAndPhy(csiPort);
		fFw.stopLiveClose();
		powerSensorLocked(&fDsc[dscId], mclkHz, false, false);
		fLiveI2c.closeBus();
		if (fFw.isIsysReady() || fFw.isIsysPowered()) (void)fFw.stopIsys();
		enterIpu0D3HotLocked("stream-on-fail");
		out->stage = 745; out->error = 45;
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}

	// Queue slots 1 & 2 right after STREAM_ON so all 3 buffers stay in flight
	fFw.primeLiveStreamSlots();

	fLiveActive     = true;
	fLiveCamId      = camId;
	fLiveCsiPort    = csiPort;
	fLiveMclkHz     = mclkHz;
	fLiveDscId      = dscId;
	fLiveSensorAddr = sensorAddr;
	fLiveVcmAddr    = vcmAddr;
	fLiveOwner      = client;
	out->stage      = 799;
	out->error      = 0;

	CLOG("Live stream STARTED cam=%u (%ux%u, port=%u, slots=%u, mapBytes=%u)",
	     camId, width, height, csiPort, out->numSlots, out->mapBytes);
	updateRegistrySummaryLocked();
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn MbeIpu6Cam::ucStreamWaitFrame(uint32_t timeoutMs, mbeipu::MbeIpuFrameReadyOut *out) {
	if (!out) return kIOReturnBadArgument;
	IOLockLock(fLock);
	if (!fLiveActive || fStopping || fSleeping) {
		memset(out, 0, sizeof(*out));
		out->error = 2u;
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}
	(void)fFw.waitNextLiveFrame(fLiveCsiPort, timeoutMs, out);
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn MbeIpu6Cam::ucStreamSetControls(uint32_t exposure, uint32_t gain, uint32_t vcmPos) {
	IOLockLock(fLock);
	if (!fLiveActive || !fLiveI2c.active) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	bool ok = true;
	if (fLiveCamId == mbeipu::kMbeIpuCamFront) {
		if (exposure != mbeipu::kMbeIpuCtrlNoChange) {
			uint32_t e = exposure;
			if (e < 6u) e = 6u;
			if (e > 2520u) e = 2520u;
			ok = ok && fLiveI2c.writeReg16(fLiveSensorAddr, 0x0074u, static_cast<uint16_t>(e), 2u);
		}
		if (gain != mbeipu::kMbeIpuCtrlNoChange) {
			uint32_t g = (gain > 240u) ? 240u : gain;
			ok = ok && fLiveI2c.writeReg16(fLiveSensorAddr, 0x0077u, static_cast<uint16_t>(g), 1u);
		}
	} else {
		if (exposure != mbeipu::kMbeIpuCtrlNoChange) {
			uint32_t e = exposure;
			if (e < 4u) e = 4u;
			if (e > 3245u) e = 3245u;
			ok = ok && fLiveI2c.writeReg16(fLiveSensorAddr, 0x0202u, static_cast<uint16_t>(e), 2u);
		}
		if (gain != mbeipu::kMbeIpuCtrlNoChange) {
			uint32_t g = gain;
			if (g < 32u) g = 32u;
			if (g > 512u) g = 512u;
			ok = ok && fLiveI2c.writeReg16(fLiveSensorAddr, 0x0204u, static_cast<uint16_t>(g), 2u);
		}
		if (vcmPos != mbeipu::kMbeIpuCtrlNoChange && fLiveVcmAddr != 0) {
			uint32_t p = (vcmPos > 1023u) ? 1023u : vcmPos;
			const uint16_t w = static_cast<uint16_t>(p << 4);
			const uint8_t b[2] = { static_cast<uint8_t>(w >> 8), static_cast<uint8_t>(w & 0xFFu) };
			ok = ok && fLiveI2c.writeBytes(fLiveVcmAddr, b, 2u);
		}
	}
	IOLockUnlock(fLock);
	return ok ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn MbeIpu6Cam::ucStreamStop(bool stopIsysToo, mbeipu::MbeIpuStatusOut *out) {
	IOLockLock(fLock);
	stopLiveStreamLocked(stopIsysToo);
	if (out) {
		memset(out, 0, sizeof(*out));
		fFw.fillStatus(out, !fIpuInD3);
		out->frontChipId    = fLnk[0].chipId;
		out->rearChipId     = fLnk[1].chipId;
		out->frontOk        = fLnk[0].chipIdOk ? 1u : 0u;
		out->rearOk         = fLnk[1].chipIdOk ? 1u : 0u;
		out->rearAuxAckMask = fLnk[1].auxAckMask;
		out->streamActive   = 0u;
	}
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn MbeIpu6Cam::ucGetRingMemory(IOMemoryDescriptor **outMem) {
	if (!outMem) return kIOReturnBadArgument;
	IOLockLock(fLock);
	IOBufferMemoryDescriptor *md = fFw.rawFrameMemoryDescriptor();
	if (!md) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	md->retain();
	*outMem = md;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

void MbeIpu6Cam::ucClientClosed(MbeIpu6UserClient *client) {
	IOLockLock(fLock);
	if (fLiveActive && fLiveOwner == client) {
		CLOG("Streaming client disconnected — auto-stopping stream & powering off sensor/ISYS");
		stopLiveStreamLocked(true);
	}
	IOLockUnlock(fLock);
}

IOReturn MbeIpu6Cam::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                   OSDictionary *properties, IOUserClient **handler) {
	if (!handler) return kIOReturnBadArgument;
	MbeIpu6UserClient *uc = new MbeIpu6UserClient;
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
		return kIOReturnError;
	}
	*handler = uc;
	return kIOReturnSuccess;
}

// ---- MbeIpu6UserClient ----
bool MbeIpu6UserClient::initWithTask(task_t owningTask, void *securityToken, UInt32 type,
                                     OSDictionary *properties) {
	if (!IOUserClient::initWithTask(owningTask, securityToken, type, properties)) {
		return false;
	}
	if (clientHasPrivilege(securityToken, kIOClientPrivilegeAdministrator) != kIOReturnSuccess) {
		CLOG("MbeIpu6UserClient rejected non-admin client");
		return false;
	}
	fTask = owningTask;
	return true;
}

bool MbeIpu6UserClient::start(IOService *provider) {
	if (!IOUserClient::start(provider)) return false;
	fOwner = OSDynamicCast(MbeIpu6Cam, provider);
	return fOwner != nullptr;
}

IOReturn MbeIpu6UserClient::clientClose() {
	if (fOwner) {
		fOwner->ucClientClosed(this);
		fOwner = nullptr;
	}
	terminate();
	return kIOReturnSuccess;
}

IOReturn MbeIpu6UserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                                IOMemoryDescriptor **memory) {
	if (!fOwner || !memory) return kIOReturnNotAttached;
	if (type != mbeipu::kMbeIpuMemTypeRingBuf) return kIOReturnUnsupported;
	if (options) *options = kIOMapReadOnly;
	return fOwner->ucGetRingMemory(memory);
}

IOReturn MbeIpu6UserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                           IOExternalMethodDispatch *, OSObject *, void *) {
	if (!fOwner || !args) return kIOReturnNotAttached;

	switch (selector) {
	case mbeipu::kMbeIpuSelGetStatus:
		if (!args->structureOutput || args->structureOutputSize < sizeof(mbeipu::MbeIpuStatusOut)) {
			return kIOReturnBadArgument;
		}
		args->structureOutputSize = sizeof(mbeipu::MbeIpuStatusOut);
		return fOwner->ucGetStatus(static_cast<mbeipu::MbeIpuStatusOut *>(args->structureOutput));

	case mbeipu::kMbeIpuSelLoadFwChunk:
		if (args->scalarInputCount < 2 || !args->structureInput ||
		    args->structureInputSize == 0 || args->structureInputSize > mbeipu::kMbeIpuFwChunkMax) {
			return kIOReturnBadArgument;
		}
		return fOwner->ucLoadFwChunk(static_cast<uint32_t>(args->scalarInput[0]),
		                             static_cast<uint32_t>(args->scalarInput[1]),
		                             static_cast<const uint8_t *>(args->structureInput),
		                             static_cast<uint32_t>(args->structureInputSize));

	case mbeipu::kMbeIpuSelAuthFw:
		if (args->structureOutput && args->structureOutputSize >= sizeof(mbeipu::MbeIpuStatusOut)) {
			args->structureOutputSize = sizeof(mbeipu::MbeIpuStatusOut);
			return fOwner->ucAuthFw(static_cast<mbeipu::MbeIpuStatusOut *>(args->structureOutput));
		}
		return fOwner->ucAuthFw(nullptr);

	case mbeipu::kMbeIpuSelStartIsys:
		if (args->structureOutput && args->structureOutputSize >= sizeof(mbeipu::MbeIpuStatusOut)) {
			args->structureOutputSize = sizeof(mbeipu::MbeIpuStatusOut);
			return fOwner->ucStartIsys(static_cast<mbeipu::MbeIpuStatusOut *>(args->structureOutput));
		}
		return fOwner->ucStartIsys(nullptr);

	case mbeipu::kMbeIpuSelStopIsys:
		if (args->structureOutput && args->structureOutputSize >= sizeof(mbeipu::MbeIpuStatusOut)) {
			args->structureOutputSize = sizeof(mbeipu::MbeIpuStatusOut);
			return fOwner->ucStopIsys(static_cast<mbeipu::MbeIpuStatusOut *>(args->structureOutput));
		}
		return fOwner->ucStopIsys(nullptr);

	case mbeipu::kMbeIpuSelProbeSensors:
		if (args->structureOutput && args->structureOutputSize >= sizeof(mbeipu::MbeIpuStatusOut)) {
			args->structureOutputSize = sizeof(mbeipu::MbeIpuStatusOut);
			return fOwner->ucProbeSensors(static_cast<mbeipu::MbeIpuStatusOut *>(args->structureOutput));
		}
		return fOwner->ucProbeSensors(nullptr);

	case mbeipu::kMbeIpuSelCaptureFrame:
		if (args->scalarInputCount < 1 || !args->structureOutput ||
		    args->structureOutputSize < sizeof(mbeipu::MbeIpuCaptureInfoOut)) {
			return kIOReturnBadArgument;
		}
		args->structureOutputSize = sizeof(mbeipu::MbeIpuCaptureInfoOut);
		return fOwner->ucCaptureFrame(
		    static_cast<uint32_t>(args->scalarInput[0]),
		    (args->scalarInputCount >= 2) ? static_cast<uint32_t>(args->scalarInput[1]) : 4u,
		    (args->scalarInputCount >= 3) ? static_cast<uint32_t>(args->scalarInput[2]) : 0u,
		    (args->scalarInputCount >= 4) ? static_cast<uint32_t>(args->scalarInput[3]) : 0u,
		    (args->scalarInputCount >= 5) ? static_cast<uint32_t>(args->scalarInput[4]) : 0u,
		    (args->scalarInputCount >= 6) ? static_cast<uint32_t>(args->scalarInput[5]) : 0u,
		    static_cast<mbeipu::MbeIpuCaptureInfoOut *>(args->structureOutput));

	case mbeipu::kMbeIpuSelReadFrameChunk: {
		if (args->scalarInputCount < 2 || !args->structureOutput ||
		    args->structureOutputSize == 0) {
			return kIOReturnBadArgument;
		}
		uint32_t reqLen = static_cast<uint32_t>(args->scalarInput[1]);
		if (reqLen > args->structureOutputSize) reqLen = static_cast<uint32_t>(args->structureOutputSize);
		if (reqLen > mbeipu::kMbeIpuFrameChunkMax) reqLen = mbeipu::kMbeIpuFrameChunkMax;
		uint32_t copied = 0;
		const IOReturn r = fOwner->ucReadFrameChunk(
		    static_cast<uint32_t>(args->scalarInput[0]), reqLen,
		    static_cast<uint8_t *>(args->structureOutput), &copied);
		args->structureOutputSize = copied;
		return r;
	}

	case mbeipu::kMbeIpuSelStreamStart:
		if (args->scalarInputCount < 1 || !args->structureOutput ||
		    args->structureOutputSize < sizeof(mbeipu::MbeIpuStreamInfoOut)) {
			return kIOReturnBadArgument;
		}
		args->structureOutputSize = sizeof(mbeipu::MbeIpuStreamInfoOut);
		return fOwner->ucStreamStart(
		    this,
		    static_cast<uint32_t>(args->scalarInput[0]),
		    (args->scalarInputCount >= 2) ? static_cast<uint32_t>(args->scalarInput[1]) : 0u,
		    (args->scalarInputCount >= 3) ? static_cast<uint32_t>(args->scalarInput[2]) : 0u,
		    (args->scalarInputCount >= 4) ? static_cast<uint32_t>(args->scalarInput[3]) : 0u,
		    (args->scalarInputCount >= 5) ? static_cast<uint32_t>(args->scalarInput[4]) : 0u,
		    static_cast<mbeipu::MbeIpuStreamInfoOut *>(args->structureOutput));

	case mbeipu::kMbeIpuSelStreamWaitFrame:
		if (!args->structureOutput || args->structureOutputSize < sizeof(mbeipu::MbeIpuFrameReadyOut)) {
			return kIOReturnBadArgument;
		}
		args->structureOutputSize = sizeof(mbeipu::MbeIpuFrameReadyOut);
		return fOwner->ucStreamWaitFrame(
		    (args->scalarInputCount >= 1) ? static_cast<uint32_t>(args->scalarInput[0]) : 100u,
		    static_cast<mbeipu::MbeIpuFrameReadyOut *>(args->structureOutput));

	case mbeipu::kMbeIpuSelStreamSetControls:
		if (args->scalarInputCount < 3) return kIOReturnBadArgument;
		return fOwner->ucStreamSetControls(
		    static_cast<uint32_t>(args->scalarInput[0]),
		    static_cast<uint32_t>(args->scalarInput[1]),
		    static_cast<uint32_t>(args->scalarInput[2]));

	case mbeipu::kMbeIpuSelStreamStop: {
		const bool stopIsys = (args->scalarInputCount >= 1) ? (args->scalarInput[0] != 0) : true;
		if (args->structureOutput && args->structureOutputSize >= sizeof(mbeipu::MbeIpuStatusOut)) {
			args->structureOutputSize = sizeof(mbeipu::MbeIpuStatusOut);
			return fOwner->ucStreamStop(stopIsys, static_cast<mbeipu::MbeIpuStatusOut *>(args->structureOutput));
		}
		return fOwner->ucStreamStop(stopIsys, nullptr);
	}

	default:
		return kIOReturnUnsupported;
	}
}

extern "C" {
kern_return_t MbeIpu6Cam_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t MbeIpu6Cam_stop(kmod_info_t *, void *)  { return KERN_SUCCESS; }
}
