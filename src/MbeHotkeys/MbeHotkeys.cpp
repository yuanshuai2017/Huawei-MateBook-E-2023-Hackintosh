// SPDX-License-Identifier: MIT
// MbeHotkeys.cpp — Standalone pure IOKit driver for Huawei MateBook E 2023 (DRR-WXX)
// tablet physical side buttons (PS2K i8042 + INTC1070 HIDD), Huawei WMI hotkeys
// (WMI1 / _WED), magnetic keyboard backlight (\GLIV / \SLIV via WMI1.WMAA),
// and on-demand read-only PCH GPIO diagnostics.
//
// Zero Lilu dependency, zero trampoline pool usage.
// Kill switch: -mbehotkeysoff | Debug logs: -mbehotkeysdbg

#include <architecture/i386/pio.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <IOKit/acpi/IOACPITypes.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/pwr_mgt/RootDomain.h>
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

#define HKLOG(fmt, ...) IOLog("MbeHotkeys: " fmt "\n", ##__VA_ARGS__)

namespace {

constexpr const char *kDriverVersion = "0.3.1";
constexpr uint32_t    kEventRingSize = 32;
constexpr uint32_t    kPs2RawRing    = 32;

// Report ID 1: Consumer Control (16-bit usage 0x0000..0x03FF)
// Report ID 2: Standard Keyboard (8-bit modifiers + 6-key rollover)
// Report ID 3: Generic Desktop System Control (Power Down 0x81, Sleep 0x82, Wake 0x83)
static const uint8_t kHidReportDesc[] = {
	// Consumer Control (Report ID 1, 3 bytes: [0x01, lo, hi])
	0x05, 0x0C,       // Usage Page (Consumer)
	0x09, 0x01,       // Usage (Consumer Control)
	0xA1, 0x01,       // Collection (Application)
	0x85, 0x01,       //   Report ID (1)
	0x19, 0x00,       //   Usage Minimum (0x0000)
	0x2A, 0xFF, 0x03, //   Usage Maximum (0x03FF)
	0x15, 0x00,       //   Logical Minimum (0)
	0x26, 0xFF, 0x03, //   Logical Maximum (0x03FF)
	0x75, 0x10,       //   Report Size (16)
	0x95, 0x01,       //   Report Count (1)
	0x81, 0x00,       //   Input (Data, Array, Abs)
	0xC0,             // End Collection

	// Standard Keyboard (Report ID 2, 9 bytes: [0x02, mods, 0, k0..k5])
	0x05, 0x01,       // Usage Page (Generic Desktop)
	0x09, 0x06,       // Usage (Keyboard)
	0xA1, 0x01,       // Collection (Application)
	0x85, 0x02,       //   Report ID (2)
	0x05, 0x07,       //   Usage Page (Keyboard/Keypad)
	0x19, 0xE0,       //   Usage Minimum (Left Control)
	0x29, 0xE7,       //   Usage Maximum (Right GUI)
	0x15, 0x00,       //   Logical Minimum (0)
	0x25, 0x01,       //   Logical Maximum (1)
	0x75, 0x01,       //   Report Size (1)
	0x95, 0x08,       //   Report Count (8)
	0x81, 0x02,       //   Input (Data, Var, Abs)
	0x75, 0x08,       //   Report Size (8)
	0x95, 0x01,       //   Report Count (1)
	0x81, 0x01,       //   Input (Const)
	0x19, 0x00,       //   Usage Minimum (0)
	0x29, 0x7F,       //   Usage Maximum (0x7F)
	0x15, 0x00,       //   Logical Minimum (0)
	0x25, 0x7F,       //   Logical Maximum (0x7F)
	0x75, 0x08,       //   Report Size (8)
	0x95, 0x06,       //   Report Count (6)
	0x81, 0x00,       //   Input (Data, Array, Abs)
	0xC0,             // End Collection

	// System Control (Report ID 3, 2 bytes: [0x03, bits: b0=PowerDown b1=Sleep b2=Wake])
	0x05, 0x01,       // Usage Page (Generic Desktop)
	0x09, 0x80,       // Usage (System Control)
	0xA1, 0x01,       // Collection (Application)
	0x85, 0x03,       //   Report ID (3)
	0x19, 0x81,       //   Usage Minimum (System Power Down)
	0x29, 0x83,       //   Usage Maximum (System Wake Up)
	0x15, 0x00,       //   Logical Minimum (0)
	0x25, 0x01,       //   Logical Maximum (1)
	0x75, 0x01,       //   Report Size (1)
	0x95, 0x03,       //   Report Count (3)
	0x81, 0x02,       //   Input (Data, Var, Abs)
	0x95, 0x05,       //   Report Count (5)
	0x81, 0x01,       //   Input (Const)
	0xC0              // End Collection
};

inline uint64_t nowUptimeMs() {
	uint64_t abstime = mach_absolute_time();
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(abstime, &ns);
	return ns / 1000000ULL;
}

struct EventRec {
	uint32_t ms;
	char     src;   // 'H' = HIDD (INTC1070), 'W' = WMI1, 'P' = PS2K (i8042)
	uint32_t code;  // ACPI notify code or PS2 prefix flags
	uint32_t extra; // HDEM, _WED value, or PS2 scancode byte
};

} // namespace

// ---- Virtual HID Device for emitting Consumer Control & Keyboard shortcuts ----

class MbeHotkeysHidDevice final : public IOHIDDevice {
	OSDeclareDefaultStructors(MbeHotkeysHidDevice)

public:
	bool handleStart(IOService *provider) override;
	void handleStop(IOService *provider) override;
	IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override;
	OSString *newTransportString() const override;
	OSString *newManufacturerString() const override;
	OSString *newProductString() const override;
	OSNumber *newVendorIDNumber() const override;
	OSNumber *newProductIDNumber() const override;
	OSNumber *newPrimaryUsagePageNumber() const override;
	OSNumber *newPrimaryUsageNumber() const override;

	void sendConsumer(uint16_t usage);
	void tapConsumer(uint16_t usage);
	void sendSystemCtrl(uint8_t bits);
	void tapSystemCtrl(uint8_t bits);
	void tapKeyCombo(uint8_t mods, uint8_t keycode);

private:
	IOLock *fHidLock = nullptr;
};

OSDefineMetaClassAndStructors(MbeHotkeysHidDevice, IOHIDDevice)

bool MbeHotkeysHidDevice::handleStart(IOService *provider) {
	if (!IOHIDDevice::handleStart(provider)) return false;
	fHidLock = IOLockAlloc();
	return fHidLock != nullptr;
}

void MbeHotkeysHidDevice::handleStop(IOService *provider) {
	if (fHidLock) {
		IOLockFree(fHidLock);
		fHidLock = nullptr;
	}
	IOHIDDevice::handleStop(provider);
}

IOReturn MbeHotkeysHidDevice::newReportDescriptor(IOMemoryDescriptor **descriptor) const {
	if (!descriptor) return kIOReturnBadArgument;
	IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::withBytes(
	    kHidReportDesc, sizeof(kHidReportDesc), kIODirectionNone);
	if (!buf) return kIOReturnNoMemory;
	*descriptor = buf;
	return kIOReturnSuccess;
}

OSString *MbeHotkeysHidDevice::newTransportString() const {
	return OSString::withCString("ACPI");
}

OSString *MbeHotkeysHidDevice::newManufacturerString() const {
	return OSString::withCString("Huawei");
}

OSString *MbeHotkeysHidDevice::newProductString() const {
	return OSString::withCString("MateBook E 2023 Hotkeys");
}

OSNumber *MbeHotkeysHidDevice::newVendorIDNumber() const {
	return OSNumber::withNumber(0x12D1ULL, 32);
}

OSNumber *MbeHotkeysHidDevice::newProductIDNumber() const {
	return OSNumber::withNumber(0x10B9ULL, 32);
}

OSNumber *MbeHotkeysHidDevice::newPrimaryUsagePageNumber() const {
	return OSNumber::withNumber(0x0CULL, 32);
}

OSNumber *MbeHotkeysHidDevice::newPrimaryUsageNumber() const {
	return OSNumber::withNumber(0x01ULL, 32);
}

void MbeHotkeysHidDevice::sendConsumer(uint16_t usage) {
	if (!fHidLock) return;
	uint8_t rep[3] = {
		0x01,
		static_cast<uint8_t>(usage & 0xFFU),
		static_cast<uint8_t>((usage >> 8) & 0xFFU),
	};
	IOLockLock(fHidLock);
	if (IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::withBytes(rep, sizeof(rep), kIODirectionOut)) {
		handleReport(md, kIOHIDReportTypeInput);
		md->release();
	}
	IOLockUnlock(fHidLock);
}

void MbeHotkeysHidDevice::tapConsumer(uint16_t usage) {
	sendConsumer(usage);
	IOSleep(15);
	sendConsumer(0);
}

void MbeHotkeysHidDevice::sendSystemCtrl(uint8_t bits) {
	if (!fHidLock) return;
	uint8_t rep[2] = { 0x03, static_cast<uint8_t>(bits & 0x07U) };
	IOLockLock(fHidLock);
	if (IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::withBytes(rep, sizeof(rep), kIODirectionOut)) {
		handleReport(md, kIOHIDReportTypeInput);
		md->release();
	}
	IOLockUnlock(fHidLock);
}

void MbeHotkeysHidDevice::tapSystemCtrl(uint8_t bits) {
	sendSystemCtrl(bits);
	IOSleep(25);
	sendSystemCtrl(0);
}

void MbeHotkeysHidDevice::tapKeyCombo(uint8_t mods, uint8_t keycode) {
	if (!fHidLock) return;
	uint8_t down[9] = { 0x02, mods, 0x00, keycode, 0, 0, 0, 0, 0 };
	uint8_t up[9]   = { 0x02, 0x00, 0x00, 0x00,    0, 0, 0, 0, 0 };
	IOLockLock(fHidLock);
	if (IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::withBytes(down, sizeof(down), kIODirectionOut)) {
		handleReport(md, kIOHIDReportTypeInput);
		md->release();
	}
	IOLockUnlock(fHidLock);
	IOSleep(20);
	IOLockLock(fHidLock);
	if (IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::withBytes(up, sizeof(up), kIODirectionOut)) {
		handleReport(md, kIOHIDReportTypeInput);
		md->release();
	}
	IOLockUnlock(fHidLock);
}

// ---- Shared Global State for HIDD + WMI1 + PS2K coordination & sysctls ----

class MbeHiddDriver;
class MbeWmiDriver;
class MbePs2Driver;

namespace {

IOLock              *gStateLock     = nullptr;
MbeHotkeysHidDevice *gHidDev        = nullptr;
MbeHiddDriver       *gHidd          = nullptr;
MbeWmiDriver        *gWmi           = nullptr;
MbePs2Driver        *gPs2           = nullptr;
bool                 gSysctlReg     = false;
bool                 gDebugLog      = false;
uint32_t             gWifiToggleSeq = 0;
// Power button mode (HIDD 0xCE press / 0xCF release):
// 0 (default) = short press (<900ms) -> native S0ix Sleep (kIOPMSleepNow), hold (~1.5s) -> native Shutdown dialog (0x0C/0x30)
// 1           = hold (~1.5s) -> native Shutdown dialog only (0x0C/0x30)
// 2           = short press (<900ms) -> Lock Screen (Ctrl+Cmd+Q), hold (~1.5s) -> native Shutdown dialog (0x0C/0x30)
int                  gPwrBtnMode    = 0;
uint64_t             gPwrBtnDownMs  = 0;
uint64_t             gLastWakeMs    = 0;
uint32_t             gPwrSleepCount = 0;
thread_call_t        gSleepCall     = nullptr;

void triggerSystemSleepTick(thread_call_param_t, thread_call_param_t) {
	if (IOPMrootDomain *rd = IOService::getPMRootDomain()) {
		gPwrSleepCount++;
		HKLOG("power button short-press -> receivePowerNotification(kIOPMSleepNow) #%u", gPwrSleepCount);
		(void)rd->receivePowerNotification(kIOPMSleepNow);
	}
}

void scheduleSystemSleep(uint32_t delayMs) {
	if (!gSleepCall) return;
	uint64_t deadline = 0;
	clock_interval_to_deadline(delayMs, kMillisecondScale, &deadline);
	thread_call_enter_delayed(gSleepCall, deadline);
}

EventRec             gEvents[kEventRingSize] {};
uint32_t             gEventCount  = 0;

void recordEvent(char src, uint32_t code, uint32_t extra) {
	if (!gStateLock) return;
	IOLockLock(gStateLock);
	const uint32_t slot = gEventCount % kEventRingSize;
	gEvents[slot].ms    = static_cast<uint32_t>(nowUptimeMs());
	gEvents[slot].src   = src;
	gEvents[slot].code  = code;
	gEvents[slot].extra = extra;
	gEventCount++;
	IOLockUnlock(gStateLock);
}

void emitConsumerPress(uint16_t usage) {
	MbeHotkeysHidDevice *dev = nullptr;
	if (gStateLock) {
		IOLockLock(gStateLock);
		dev = gHidDev;
		if (dev) dev->retain();
		IOLockUnlock(gStateLock);
	}
	if (dev) {
		dev->sendConsumer(usage);
		dev->release();
	}
}

void emitConsumerTap(uint16_t usage) {
	MbeHotkeysHidDevice *dev = nullptr;
	if (gStateLock) {
		IOLockLock(gStateLock);
		dev = gHidDev;
		if (dev) dev->retain();
		IOLockUnlock(gStateLock);
	}
	if (dev) {
		dev->tapConsumer(usage);
		dev->release();
	}
}

void emitKeyCombo(uint8_t mods, uint8_t keycode) {
	MbeHotkeysHidDevice *dev = nullptr;
	if (gStateLock) {
		IOLockLock(gStateLock);
		dev = gHidDev;
		if (dev) dev->retain();
		IOLockUnlock(gStateLock);
	}
	if (dev) {
		dev->tapKeyCombo(mods, keycode);
		dev->release();
	}
}

bool evalInt0(IOACPIPlatformDevice *dev, const char *name, uint64_t &out) {
	out = 0;
	if (!dev) return false;
	UInt64 v = 0;
	if (dev->evaluateInteger(name, &v) != kIOReturnSuccess) return false;
	out = static_cast<uint64_t>(v);
	return true;
}

IOReturn evalVoid1(IOACPIPlatformDevice *dev, const char *name, uint64_t arg) {
	if (!dev) return kIOReturnNotReady;
	OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(arg), 32);
	if (!n) return kIOReturnNoMemory;
	OSObject *params[1] = { n };
	OSObject *res = nullptr;
	IOReturn kr = dev->evaluateObject(name, &res, params, 1);
	n->release();
	OSSafeReleaseNULL(res);
	return kr;
}

} // namespace

// ---- Class 1: Intel HID Event Filter (INTC1070 / \_SB.HIDD) ----

class MbeHiddDriver final : public IOService {
	OSDeclareDefaultStructors(MbeHiddDriver)

public:
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	IOReturn message(UInt32 type, IOService *provider, void *argument = nullptr) override;
	IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;

	void armHidd();

	uint64_t fHdmm = 0, fHebc = 0, fH2bc = 0, fBtnc = 0, fBtns = 0, fVgbs = 0;
	IOReturn fBtnlKr = kIOReturnNotReady, fBtneKr = kIOReturnNotReady, fHdsmKr = kIOReturnNotReady;
	uint32_t fNotifyCount = 0;

private:
	IOACPIPlatformDevice *fAcpi = nullptr;
	MbeHotkeysHidDevice  *fLocalHid = nullptr;
	bool                  fAwake = true;
};

// ---- Class 2: Huawei WMI Hotkeys & Keyboard Backlight (PNP0C14 / \_SB.WMI1) ----

class MbeWmiDriver final : public IOService {
	OSDeclareDefaultStructors(MbeWmiDriver)

public:
	IOService *probe(IOService *provider, SInt32 *score) override;
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	IOReturn message(UInt32 type, IOService *provider, void *argument = nullptr) override;

	int getKbdBacklight();
	int setKbdBacklight(uint8_t level);

	uint32_t fNotifyCount = 0;
	uint32_t fLastWed = 0;

private:
	bool evalWmaa(uint8_t mfid, uint8_t sfid, uint8_t idx,
	              uint8_t *outBuf, size_t outCap, size_t &outLen, IOReturn &outKr);
	void handleWmiHotkey(uint32_t ev);

	IOACPIPlatformDevice *fAcpi = nullptr;
	IOLock               *fWmiLock = nullptr;
};

// ---- Class 3: Minimal EC-Emulated i8042 PS/2 Key Listener (MSFT0001 / PNP0303 / PS2K) ----

class MbePs2Driver final : public IOService {
	OSDeclareDefaultStructors(MbePs2Driver)

public:
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;

	void armPs2(bool recordInitDrain);
	void handleInterrupt(IOInterruptEventSource *src, int count);
	void feedScancode(uint8_t byte);

	uint8_t  fInitStat = 0xFF;
	uint8_t  fCmdBefore = 0xFF;
	uint8_t  fCmdAfter = 0xFF;
	bool     fTranslate = true;
	uint32_t fIrqCount = 0;
	uint32_t fByteCount = 0;
	uint32_t fInitDrainCount = 0;
	uint8_t  fInitDrain[16] {};
	uint8_t  fRawRing[kPs2RawRing] {};

private:
	static bool waitIbfClear();
	static bool waitObfSet();

	IOACPIPlatformDevice   *fAcpi = nullptr;
	IOWorkLoop             *fWorkLoop = nullptr;
	IOInterruptEventSource *fIntr = nullptr;
	bool                    fAwake = true;
	bool                    fSawE0 = false;
	bool                    fSawE1 = false;
	bool                    fSawF0 = false;
};

// ---- Read-only on-demand Intel Alder Lake-U PCH GPIO (INTC1055) input snapshot ----

static int formatGpioSnapshot(char *buf, size_t cap) {
	if (!buf || cap == 0) return 0;
	size_t off = 0;
	auto addOff = [&](int r) {
		if (r <= 0) return;
		const size_t n = static_cast<size_t>(r);
		off = (off + n < cap) ? (off + n) : (cap - 1);
	};

	static constexpr struct {
		const char *name;
		uint64_t    base;
	} kComms[4] = {
		{ "C0", 0xFD6E0000ULL },
		{ "C1", 0xFD6D0000ULL },
		{ "C4", 0xFD6A0000ULL },
		{ "C5", 0xFD690000ULL },
	};

	for (size_t c = 0; c < 4 && off + 32 < cap; ++c) {
		IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
		    kComms[c].base, 0x2000, kIODirectionIn);
		if (!md) {
			addOff(snprintf(buf + off, cap - off, "%s: md=null\n", kComms[c].name));
			continue;
		}
		IOMemoryMap *mm = md->map(kIOMapInhibitCache);
		if (!mm) {
			md->release();
			addOff(snprintf(buf + off, cap - off, "%s: map=null\n", kComms[c].name));
			continue;
		}
		const volatile uint32_t *regs =
		    reinterpret_cast<const volatile uint32_t *>(mm->getVirtualAddress());
		const uint32_t revId  = regs[0x00 / 4];
		const uint32_t padbar = regs[0x0C / 4];
		addOff(snprintf(buf + off, cap - off, "%s(0x%08llx rev=0x%08x padbar=0x%x):",
		                kComms[c].name, static_cast<unsigned long long>(kComms[c].base),
		                revId, padbar));

		if (padbar >= 0x100 && padbar <= 0x1400 && (padbar & 0x3U) == 0) {
			const uint32_t maxPads = (0x2000U - padbar) / 16U;
			const uint32_t nPads = maxPads < 160U ? maxPads : 160U;
			uint32_t gpioInputs = 0;
			for (uint32_t i = 0; i < nPads && off + 16 < cap; ++i) {
				const uint32_t dw0 = regs[(padbar + i * 16U) / 4U];
				if (dw0 == 0xFFFFFFFFU || dw0 == 0x00000000U) continue;
				const uint32_t pmode = (dw0 >> 10) & 0x7U;
				const bool rxDis     = (dw0 & (1U << 9)) != 0;
				const bool txDis     = (dw0 & (1U << 8)) != 0;
				if (pmode == 0 && !rxDis && txDis) {
					const uint32_t rx = (dw0 >> 1) & 1U;
					addOff(snprintf(buf + off, cap - off, " %u=%u", i, rx));
					gpioInputs++;
				}
			}
			if (gpioInputs == 0) {
				addOff(snprintf(buf + off, cap - off, " (none)"));
			}
		}
		addOff(snprintf(buf + off, cap - off, "\n"));
		mm->release();
		md->release();
	}
	return static_cast<int>(off);
}

// ---- Sysctl registration (shared across HIDD, WMI1 & PS2K) ----

static int formatAllInfo(char *buf, size_t cap) {
	if (!buf || cap == 0) return 0;
	size_t off = 0;
	auto addOff = [&](int r) {
		if (r <= 0) return;
		const size_t n = static_cast<size_t>(r);
		off = (off + n < cap) ? (off + n) : (cap - 1);
	};
	MbeHiddDriver *h = gHidd;
	MbeWmiDriver  *w = gWmi;
	MbePs2Driver  *p = gPs2;
	int kbl = w ? w->getKbdBacklight() : -1;

	addOff(snprintf(buf + off, cap - off,
	    "MbeHotkeys v%s hidDev=%d hidd=%d wmi=%d ps2=%d kbd_bl=%d wifiSeq=%u pwrMode=%d pwrSleeps=%u\n",
	    kDriverVersion, gHidDev ? 1 : 0, h ? 1 : 0, w ? 1 : 0, p ? 1 : 0, kbl, gWifiToggleSeq, gPwrBtnMode, gPwrSleepCount));

	if (h && off < cap - 1) {
		addOff(snprintf(buf + off, cap - off,
		    "HIDD(INTC1070): HDMM=0x%llx HEBC=0x%llx H2BC=0x%llx BTNC=0x%llx BTNS=0x%llx VGBS=0x%llx "
		    "kr(BTNL=0x%x BTNE=0x%x HDSM=0x%x) notifies=%u\n",
		    static_cast<unsigned long long>(h->fHdmm), static_cast<unsigned long long>(h->fHebc),
		    static_cast<unsigned long long>(h->fH2bc), static_cast<unsigned long long>(h->fBtnc),
		    static_cast<unsigned long long>(h->fBtns), static_cast<unsigned long long>(h->fVgbs),
		    h->fBtnlKr, h->fBtneKr, h->fHdsmKr, h->fNotifyCount));
	}
	if (w && off < cap - 1) {
		addOff(snprintf(buf + off, cap - off,
		    "WMI1(HWMI): notifies=%u lastWed=0x%04x\n",
		    w->fNotifyCount, w->fLastWed));
	}
	if (p && off < cap - 1) {
		const uint8_t curStat = inb(0x64);
		addOff(snprintf(buf + off, cap - off,
		    "PS2K(i8042): initSt=0x%02x curSt=0x%02x cmd=0x%02x->0x%02x xlate=%d irqs=%u bytes=%u drain=%u",
		    p->fInitStat, curStat, p->fCmdBefore, p->fCmdAfter, p->fTranslate ? 1 : 0,
		    p->fIrqCount, p->fByteCount, p->fInitDrainCount));
		if (p->fInitDrainCount > 0 && off + 12 < cap) {
			addOff(snprintf(buf + off, cap - off, " drainHex="));
			const uint32_t dn = p->fInitDrainCount < 16U ? p->fInitDrainCount : 16U;
			for (uint32_t i = 0; i < dn && off + 4 < cap; ++i) {
				addOff(snprintf(buf + off, cap - off, "%02x", p->fInitDrain[i]));
			}
		}
		if (p->fByteCount > 0 && off + 12 < cap) {
			addOff(snprintf(buf + off, cap - off, " raw="));
			const uint32_t rn = p->fByteCount < kPs2RawRing ? p->fByteCount : kPs2RawRing;
			const uint32_t rs = p->fByteCount > kPs2RawRing ? (p->fByteCount - kPs2RawRing) : 0;
			for (uint32_t i = 0; i < rn && off + 4 < cap; ++i) {
				addOff(snprintf(buf + off, cap - off, "%02x", p->fRawRing[(rs + i) % kPs2RawRing]));
			}
		}
		addOff(snprintf(buf + off, cap - off, "\n"));
	}
	if (gStateLock && off < cap - 1) {
		EventRec snap[kEventRingSize] {};
		uint32_t total = 0;
		IOLockLock(gStateLock);
		total = gEventCount;
		memcpy(snap, gEvents, sizeof(snap));
		IOLockUnlock(gStateLock);

		addOff(snprintf(buf + off, cap - off, "EVENTS(total=%u):", total));
		const uint32_t n = total < kEventRingSize ? total : kEventRingSize;
		const uint32_t startIdx = total > kEventRingSize ? (total - kEventRingSize) : 0;
		for (uint32_t i = 0; i < n && off + 40 < cap; ++i) {
			const EventRec &e = snap[(startIdx + i) % kEventRingSize];
			addOff(snprintf(buf + off, cap - off, " [%ums %c:0x%02x/0x%04x]",
			                e.ms, e.src, e.code, e.extra));
		}
		if (off + 2 < cap) {
			buf[off++] = '\n';
			buf[off] = '\0';
		}
	}
	return static_cast<int>(off);
}

static int sysctlInfoHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
	char *buf = static_cast<char *>(IOMalloc(2048));
	if (!buf) return ENOMEM;
	int n = formatAllInfo(buf, 2048);
	if (n < 0) n = 0;
	if (n > 2047) n = 2047;
	buf[n] = '\0';
	int err = SYSCTL_OUT(req, buf, static_cast<size_t>(n) + 1);
	IOFree(buf, 2048);
	return err;
}

static int sysctlGpioHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
	char *buf = static_cast<char *>(IOMalloc(4096));
	if (!buf) return ENOMEM;
	int n = formatGpioSnapshot(buf, 4096);
	if (n < 0) n = 0;
	if (n > 4095) n = 4095;
	buf[n] = '\0';
	int err = SYSCTL_OUT(req, buf, static_cast<size_t>(n) + 1);
	IOFree(buf, 4096);
	return err;
}

static int sysctlKbdBlHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
	MbeWmiDriver *w = gWmi;
	if (!w) return ENOENT;
	int val = w->getKbdBacklight();
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err == 0 && req->newptr != USER_ADDR_NULL) {
		if (val < 0 || val > 3) return EINVAL;
		err = w->setKbdBacklight(static_cast<uint8_t>(val));
	}
	return err;
}

static int sysctlTestConsumerHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
	int val = 0;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err == 0 && req->newptr != USER_ADDR_NULL && val > 0 && val <= 0x03FF) {
		emitConsumerTap(static_cast<uint16_t>(val));
	}
	return err;
}

static int sysctlPwrBtnModeHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
	int val = gPwrBtnMode;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err == 0 && req->newptr != USER_ADDR_NULL) {
		if (val < 0 || val > 2) return EINVAL;
		gPwrBtnMode = val;
	}
	return err;
}

SYSCTL_NODE(_debug, OID_AUTO, mbehotkeys, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "MbeHotkeys diagnostics");
SYSCTL_PROC(_debug_mbehotkeys, OID_AUTO, info, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlInfoHandler, "A", "MbeHotkeys HIDD/WMI1/PS2K state and live event log");
SYSCTL_PROC(_debug_mbehotkeys, OID_AUTO, gpio, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlGpioHandler, "A", "On-demand read-only INTC1055 GPIO input state snapshot");
SYSCTL_PROC(_debug_mbehotkeys, OID_AUTO, kbd_bl, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_ANYBODY,
            nullptr, 0, sysctlKbdBlHandler, "I", "Keyboard backlight level (0..3 via WMI1 GLIV/SLIV)");
SYSCTL_PROC(_debug_mbehotkeys, OID_AUTO, pwrbtn_mode, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_ANYBODY,
            nullptr, 0, sysctlPwrBtnModeHandler, "I", "Power button mode: 0=ShortSleep+LongDialog, 1=LongDialogOnly, 2=ShortLock+LongDialog");
SYSCTL_PROC(_debug_mbehotkeys, OID_AUTO, test_consumer, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlTestConsumerHandler, "IU", "Emit a test HID Consumer Control usage (0x0001..0x03FF)");

static void ensureSysctlsRegistered() {
	if (!gStateLock) return;
	IOLockLock(gStateLock);
	const bool need = !gSysctlReg;
	if (need) gSysctlReg = true;
	IOLockUnlock(gStateLock);
	if (need) {
		sysctl_register_oid(&sysctl__debug_mbehotkeys);
		sysctl_register_oid(&sysctl__debug_mbehotkeys_info);
		sysctl_register_oid(&sysctl__debug_mbehotkeys_gpio);
		sysctl_register_oid(&sysctl__debug_mbehotkeys_kbd_bl);
		sysctl_register_oid(&sysctl__debug_mbehotkeys_pwrbtn_mode);
		sysctl_register_oid(&sysctl__debug_mbehotkeys_test_consumer);
	}
}

static void maybeUnregisterSysctls() {
	if (!gStateLock) return;
	IOLockLock(gStateLock);
	const bool shouldUnreg = gSysctlReg && !gHidd && !gWmi && !gPs2;
	if (shouldUnreg) gSysctlReg = false;
	IOLockUnlock(gStateLock);
	if (shouldUnreg) {
		sysctl_unregister_oid(&sysctl__debug_mbehotkeys_test_consumer);
		sysctl_unregister_oid(&sysctl__debug_mbehotkeys_pwrbtn_mode);
		sysctl_unregister_oid(&sysctl__debug_mbehotkeys_kbd_bl);
		sysctl_unregister_oid(&sysctl__debug_mbehotkeys_gpio);
		sysctl_unregister_oid(&sysctl__debug_mbehotkeys_info);
		sysctl_unregister_oid(&sysctl__debug_mbehotkeys);
	}
}

// ---- MbeHiddDriver implementation ----

OSDefineMetaClassAndStructors(MbeHiddDriver, IOService)

static IOPMPowerState kHiddPowerStates[2] = {
	{ 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ 1, kIOPMPowerOn, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
};

void MbeHiddDriver::armHidd() {
	if (!fAcpi) return;
	(void)evalInt0(fAcpi, "HDMM", fHdmm);
	(void)evalInt0(fAcpi, "HEBC", fHebc);
	(void)evalInt0(fAcpi, "H2BC", fH2bc);
	(void)evalInt0(fAcpi, "BTNC", fBtnc);
	(void)evalInt0(fAcpi, "VGBS", fVgbs);

	OSObject *res = nullptr;
	fBtnlKr = fAcpi->evaluateObject("BTNL", &res);
	OSSafeReleaseNULL(res);

	const uint64_t btneArg = (fBtnc != 0) ? fBtnc : 1ULL;
	fBtneKr = evalVoid1(fAcpi, "BTNE", btneArg);
	fHdsmKr = evalVoid1(fAcpi, "HDSM", 1ULL);
	(void)evalInt0(fAcpi, "BTNS", fBtns);
}

bool MbeHiddDriver::start(IOService *provider) {
	char dummy[16];
	if (PE_parse_boot_argn("-mbehotkeysoff", dummy, sizeof(dummy))) {
		return false;
	}
	gDebugLog = PE_parse_boot_argn("-mbehotkeysdbg", dummy, sizeof(dummy));
	if (!IOService::start(provider)) return false;

	fAcpi = OSDynamicCast(IOACPIPlatformDevice, provider);
	if (!fAcpi) return false;

	armHidd();

	// Publish virtual HID device for emitting system media / shortcut keys
	fLocalHid = OSTypeAlloc(MbeHotkeysHidDevice);
	if (fLocalHid) {
		if (fLocalHid->init() && fLocalHid->attach(this)) {
			if (fLocalHid->start(this)) {
				if (gStateLock) {
					IOLockLock(gStateLock);
					gHidDev = fLocalHid;
					IOLockUnlock(gStateLock);
				}
			} else {
				fLocalHid->detach(this);
				OSSafeReleaseNULL(fLocalHid);
			}
		} else {
			OSSafeReleaseNULL(fLocalHid);
		}
	}

	PMinit();
	provider->joinPMtree(this);
	registerPowerDriver(this, kHiddPowerStates, 2);

	gHidd = this;
	ensureSysctlsRegistered();
	setProperty("MbeHotkeysVersion", kDriverVersion);
	registerService();

	HKLOG("HIDD(INTC1070) started v%s: HDMM=0x%llx HEBC=0x%llx BTNC=0x%llx BTNS=0x%llx kr(BTNL=0x%x BTNE=0x%x HDSM=0x%x)",
	      kDriverVersion,
	      static_cast<unsigned long long>(fHdmm), static_cast<unsigned long long>(fHebc),
	      static_cast<unsigned long long>(fBtnc), static_cast<unsigned long long>(fBtns),
	      fBtnlKr, fBtneKr, fHdsmKr);
	return true;
}

IOReturn MbeHiddDriver::setPowerState(unsigned long state, IOService *) {
	const bool awake = (state != 0);
	if (awake && !fAwake) {
		gLastWakeMs = nowUptimeMs();
		gPwrBtnDownMs = 0;
		if (fAcpi) {
			(void)evalVoid1(fAcpi, "BTNE", (fBtnc != 0) ? fBtnc : 1ULL);
			(void)evalVoid1(fAcpi, "HDSM", 1ULL);
		}
	}
	fAwake = awake;
	return kIOPMAckImplied;
}

IOReturn MbeHiddDriver::message(UInt32 type, IOService *provider, void *argument) {
	if (type == kIOACPIMessageDeviceNotification) {
		const uint32_t code = argument ? *static_cast<uint32_t *>(argument) : 0;
		fNotifyCount++;
		uint32_t extra = 0;

		if (code == 0xC0 && fAcpi) {
			uint64_t hdem = 0;
			if (evalInt0(fAcpi, "HDEM", hdem)) {
				extra = static_cast<uint32_t>(hdem);
			}
		}
		recordEvent('H', code, extra);
		if (gDebugLog || fNotifyCount <= 8) {
			HKLOG("HIDD notify 0x%02x (extra=0x%04x)", code, extra);
		}

		switch (code) {
			case 0xC4: // Volume Up press
				emitConsumerPress(0x00E9);
				break;
			case 0xC5: // Volume Up release
				emitConsumerPress(0x0000);
				break;
			case 0xC6: // Volume Down press
				emitConsumerPress(0x00EA);
				break;
			case 0xC7: // Volume Down release
				emitConsumerPress(0x0000);
				break;
			case 0xC2: // Windows/Home button press -> Mission Control
				emitKeyCombo(0x01, 0x52); // Ctrl + Up Arrow
				break;
			case 0xCE: { // Physical Power Button pressed (DSDT _Q38)
				const uint64_t now = nowUptimeMs();
				// Ignore power button events within 2.5s of waking from Deep Idle
				// so a power-button wake doesn't immediately re-sleep the tablet.
				if (gLastWakeMs != 0 && (now - gLastWakeMs) < 2500ULL) {
					gPwrBtnDownMs = 0;
					HKLOG("HIDD 0xCE ignored within post-wake grace window");
					break;
				}
				gPwrBtnDownMs = now;
				// Hold Consumer Power (0x0C/0x30) so holding ~1.5s pops native Shutdown dialog
				emitConsumerPress(0x0030);
				break;
			}
			case 0xCF: { // Physical Power Button released (DSDT _Q3A)
				emitConsumerPress(0x0000);
				const uint64_t downMs = gPwrBtnDownMs;
				gPwrBtnDownMs = 0;
				if (downMs == 0) break;
				const uint64_t now = nowUptimeMs();
				if (gLastWakeMs != 0 && (now - gLastWakeMs) < 2500ULL) break;
				const uint64_t heldMs = (now >= downMs) ? (now - downMs) : 0;
				if (heldMs < 900ULL) {
					if (gPwrBtnMode == 0) {
						scheduleSystemSleep(50);
					} else if (gPwrBtnMode == 2) {
						emitKeyCombo(0x09, 0x14); // Ctrl+Cmd+Q (Lock Screen)
					}
				}
				break;
			}
			default:
				break;
		}
		return kIOReturnSuccess;
	}
	return IOService::message(type, provider, argument);
}

void MbeHiddDriver::stop(IOService *provider) {
	PMstop();
	if (fAcpi) {
		(void)evalVoid1(fAcpi, "HDSM", 0ULL);
	}
	if (gStateLock) {
		IOLockLock(gStateLock);
		if (gHidDev == fLocalHid) gHidDev = nullptr;
		IOLockUnlock(gStateLock);
	}
	if (fLocalHid) {
		fLocalHid->terminate();
		OSSafeReleaseNULL(fLocalHid);
	}
	if (gHidd == this) gHidd = nullptr;
	maybeUnregisterSysctls();
	fAcpi = nullptr;
	IOService::stop(provider);
}

// ---- MbeWmiDriver implementation ----

OSDefineMetaClassAndStructors(MbeWmiDriver, IOService)

IOService *MbeWmiDriver::probe(IOService *provider, SInt32 *score) {
	char dummy[16];
	if (PE_parse_boot_argn("-mbehotkeysoff", dummy, sizeof(dummy))) {
		return nullptr;
	}
	auto *acpi = OSDynamicCast(IOACPIPlatformDevice, provider);
	if (!acpi) return nullptr;
	OSString *uid = OSDynamicCast(OSString, acpi->getProperty("_UID"));
	if (!uid || !uid->isEqualTo("HWMI")) {
		return nullptr;
	}
	if (score) *score = 1000;
	return this;
}

bool MbeWmiDriver::start(IOService *provider) {
	if (!IOService::start(provider)) return false;
	fAcpi = OSDynamicCast(IOACPIPlatformDevice, provider);
	if (!fAcpi) return false;
	fWmiLock = IOLockAlloc();
	if (!fWmiLock) return false;

	gWmi = this;
	ensureSysctlsRegistered();
	setProperty("MbeHotkeysVersion", kDriverVersion);
	registerService();

	HKLOG("WMI1(HWMI) started v%s, kbd_bl=%d", kDriverVersion, getKbdBacklight());
	return true;
}

bool MbeWmiDriver::evalWmaa(uint8_t mfid, uint8_t sfid, uint8_t idx,
                            uint8_t *outBuf, size_t outCap, size_t &outLen, IOReturn &outKr) {
	outLen = 0;
	outKr = kIOReturnNotReady;
	if (!fAcpi || !fWmiLock) return false;

	IOLockLock(fWmiLock);
	uint8_t inBytes[4] = { mfid, sfid, idx, 0 };
	OSNumber *a0 = OSNumber::withNumber(0ULL, 32);
	OSNumber *a1 = OSNumber::withNumber(0ULL, 32);
	OSData   *a2 = OSData::withBytes(inBytes, sizeof(inBytes));
	bool ok = false;
	if (a0 && a1 && a2) {
		OSObject *params[3] = { a0, a1, a2 };
		OSObject *res = nullptr;
		outKr = fAcpi->evaluateObject("WMAA", &res, params, 3);
		if (outKr == kIOReturnSuccess && res) {
			OSData *data = OSDynamicCast(OSData, res);
			if (!data) {
				if (OSArray *arr = OSDynamicCast(OSArray, res)) {
					if (arr->getCount() >= 2) {
						data = OSDynamicCast(OSData, arr->getObject(1));
					} else if (arr->getCount() == 1) {
						data = OSDynamicCast(OSData, arr->getObject(0));
					}
				}
			}
			if (data && data->getLength() > 0) {
				const size_t n = data->getLength() < outCap ? data->getLength() : outCap;
				memcpy(outBuf, data->getBytesNoCopy(), n);
				outLen = n;
				ok = true;
			}
		}
		OSSafeReleaseNULL(res);
	}
	OSSafeReleaseNULL(a0);
	OSSafeReleaseNULL(a1);
	OSSafeReleaseNULL(a2);
	IOLockUnlock(fWmiLock);
	return ok;
}

int MbeWmiDriver::getKbdBacklight() {
	uint8_t buf[8] {};
	size_t len = 0;
	IOReturn kr = kIOReturnError;
	if (evalWmaa(0x02, 0x06, 0, buf, sizeof(buf), len, kr) && len >= 2 && buf[0] == 0) {
		return static_cast<int>(buf[1]);
	}
	return -1;
}

int MbeWmiDriver::setKbdBacklight(uint8_t level) {
	if (level > 3U) return EINVAL;
	uint8_t buf[8] {};
	size_t len = 0;
	IOReturn kr = kIOReturnError;
	if (evalWmaa(0x02, 0x07, level, buf, sizeof(buf), len, kr) && len >= 1 && buf[0] == 0) {
		HKLOG("keyboard backlight -> %u", level);
		return 0;
	}
	return EIO;
}

void MbeWmiDriver::handleWmiHotkey(uint32_t ev) {
	switch (ev) {
		case 0x0281: // Brightness Down
			emitConsumerTap(0x0070);
			break;
		case 0x0282: // Brightness Up
			emitConsumerTap(0x006F);
			break;
		case 0x0289: // F9 Wi-Fi key (DSDT _Q22 WFST) -> emit F19 (0x6E) + bump wifiSeq
			gWifiToggleSeq++;
			emitKeyCombo(0x00, 0x6E);
			break;
		case 0x028A: // F10 Huawei PC Manager |M| (DSDT _Q22 PCMG) -> Spotlight (Cmd+Space)
			emitKeyCombo(0x08, 0x2C);
			break;
		default:
			break;
	}
}

IOReturn MbeWmiDriver::message(UInt32 type, IOService *provider, void *argument) {
	if (type == kIOACPIMessageDeviceNotification) {
		const uint32_t code = argument ? *static_cast<uint32_t *>(argument) : 0;
		fNotifyCount++;
		uint32_t wedVal = 0;
		if (fAcpi) {
			OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(code), 32);
			if (n) {
				OSObject *params[1] = { n };
				OSObject *res = nullptr;
				if (fAcpi->evaluateObject("_WED", &res, params, 1) == kIOReturnSuccess && res) {
					if (OSNumber *num = OSDynamicCast(OSNumber, res)) {
						wedVal = static_cast<uint32_t>(num->unsigned64BitValue());
					} else if (OSData *dat = OSDynamicCast(OSData, res)) {
						const uint8_t *p = static_cast<const uint8_t *>(dat->getBytesNoCopy());
						const size_t l = dat->getLength();
						if (l >= 4) {
							wedVal = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
							         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
						} else if (l >= 2) {
							wedVal = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8);
						} else if (l == 1) {
							wedVal = p[0];
						}
					}
				}
				n->release();
				OSSafeReleaseNULL(res);
			}
		}
		fLastWed = wedVal;
		recordEvent('W', code, wedVal);
		if (gDebugLog || fNotifyCount <= 12) {
			HKLOG("WMI1 notify 0x%02x -> _WED=0x%04x", code, wedVal);
		}
		if (wedVal != 0) {
			handleWmiHotkey(wedVal);
		}
		return kIOReturnSuccess;
	}
	return IOService::message(type, provider, argument);
}

void MbeWmiDriver::stop(IOService *provider) {
	if (gWmi == this) gWmi = nullptr;
	maybeUnregisterSysctls();
	if (fWmiLock) {
		IOLockFree(fWmiLock);
		fWmiLock = nullptr;
	}
	fAcpi = nullptr;
	IOService::stop(provider);
}

// ---- MbePs2Driver implementation (PS2K / MSFT0001 / PNP0303) ----

OSDefineMetaClassAndStructors(MbePs2Driver, IOService)

static IOPMPowerState kPs2PowerStates[2] = {
	{ 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ 1, kIOPMPowerOn, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
};

bool MbePs2Driver::waitIbfClear() {
	for (int i = 0; i < 5000; ++i) {
		const uint8_t st = inb(0x64);
		if (st == 0xFF) return false;
		if ((st & 0x02U) == 0) return true;
		IODelay(10);
	}
	return false;
}

bool MbePs2Driver::waitObfSet() {
	for (int i = 0; i < 5000; ++i) {
		const uint8_t st = inb(0x64);
		if (st == 0xFF) return false;
		if ((st & 0x01U) != 0) return true;
		IODelay(10);
	}
	return false;
}

void MbePs2Driver::armPs2(bool recordInitDrain) {
	const uint8_t st0 = inb(0x64);
	if (recordInitDrain) fInitStat = st0;
	if (st0 == 0xFF) return;

	// Drain any stale bytes already queued in the i8042 output buffer
	for (int i = 0; i < 32; ++i) {
		const uint8_t st = inb(0x64);
		if (st == 0xFF || (st & 0x01U) == 0) break;
		const uint8_t d = inb(0x60);
		if (recordInitDrain && fInitDrainCount < 16U) {
			fInitDrain[fInitDrainCount] = d;
		}
		if (recordInitDrain) fInitDrainCount++;
		IODelay(20);
	}

	// Read i8042 command byte (0x20) without issuing 0xAA/0xFF reset
	if (waitIbfClear()) {
		outb(0x64, 0x20);
		if (waitObfSet()) {
			const uint8_t cmd = inb(0x60);
			fCmdBefore = cmd;
			// Enable IRQ1 (bit 0) and keyboard clock (clear bit 4); preserve translation bit 6
			const uint8_t nextCmd = static_cast<uint8_t>((cmd | 0x01U) & ~0x10U);
			fCmdAfter = nextCmd;
			fTranslate = ((nextCmd & 0x40U) != 0);
			if (nextCmd != cmd && waitIbfClear()) {
				outb(0x64, 0x60);
				if (waitIbfClear()) {
					outb(0x60, nextCmd);
				}
			}
		}
	}

	// Enable first PS/2 keyboard port (0xAE)
	if (waitIbfClear()) {
		outb(0x64, 0xAE);
	}
}

void MbePs2Driver::feedScancode(uint8_t byte) {
	if (byte == 0xE0) {
		fSawE0 = true;
		return;
	}
	if (byte == 0xE1) {
		fSawE1 = true;
		return;
	}
	if (byte == 0xF0) {
		fSawF0 = true;
		return;
	}

	const bool e0 = fSawE0;
	const bool e1 = fSawE1;
	const bool f0 = fSawF0;
	fSawE0 = false;
	fSawE1 = false;
	fSawF0 = false;

	const uint32_t flags = (e0 ? 1U : 0U) | (f0 ? 2U : 0U) | (e1 ? 4U : 0U);
	recordEvent('P', flags, byte);
	if (gDebugLog || fByteCount <= 24) {
		HKLOG("PS2K scancode flags=0x%02x byte=0x%02x (xlate=%d)", flags, byte, fTranslate ? 1 : 0);
	}

	if (!e0) return;

	if (fTranslate) {
		// Standard PS/2 Set 1 (translated by i8042 bit 6)
		switch (byte) {
			case 0x30: emitConsumerPress(0x00E9); break; // Volume Up press
			case 0xB0: emitConsumerPress(0x0000); break; // Volume Up release
			case 0x2E: emitConsumerPress(0x00EA); break; // Volume Down press
			case 0xAE: emitConsumerPress(0x0000); break; // Volume Down release
			case 0x20: emitConsumerPress(0x00E2); break; // Mute press
			case 0xA0: emitConsumerPress(0x0000); break; // Mute release
			case 0x22: emitConsumerPress(0x00CD); break; // Play/Pause press
			case 0xA2: emitConsumerPress(0x0000); break; // Play/Pause release
			case 0x10: emitConsumerPress(0x00B6); break; // Prev Track press
			case 0x90: emitConsumerPress(0x0000); break; // Prev Track release
			case 0x19: emitConsumerPress(0x00B5); break; // Next Track press
			case 0x99: emitConsumerPress(0x0000); break; // Next Track release
			default: break;
		}
	} else {
		// Raw PS/2 Set 2
		if (f0) {
			if (byte == 0x32 || byte == 0x21 || byte == 0x23 ||
			    byte == 0x34 || byte == 0x15 || byte == 0x4D) {
				emitConsumerPress(0x0000);
			}
		} else {
			switch (byte) {
				case 0x32: emitConsumerPress(0x00E9); break; // Volume Up
				case 0x21: emitConsumerPress(0x00EA); break; // Volume Down
				case 0x23: emitConsumerPress(0x00E2); break; // Mute
				case 0x34: emitConsumerPress(0x00CD); break; // Play/Pause
				case 0x15: emitConsumerPress(0x00B6); break; // Prev Track
				case 0x4D: emitConsumerPress(0x00B5); break; // Next Track
				default: break;
			}
		}
	}
}

void MbePs2Driver::handleInterrupt(IOInterruptEventSource *, int) {
	fIrqCount++;
	for (int i = 0; i < 32; ++i) {
		const uint8_t st = inb(0x64);
		if (st == 0xFF || (st & 0x01U) == 0) break;
		const uint8_t b = inb(0x60);
		if ((st & 0x20U) != 0) {
			// AUX / mouse byte — ignore
			continue;
		}
		fRawRing[fByteCount % kPs2RawRing] = b;
		fByteCount++;
		feedScancode(b);
	}
}

bool MbePs2Driver::start(IOService *provider) {
	char dummy[16];
	if (PE_parse_boot_argn("-mbehotkeysoff", dummy, sizeof(dummy))) {
		return false;
	}
	if (!IOService::start(provider)) return false;

	fAcpi = OSDynamicCast(IOACPIPlatformDevice, provider);
	if (!fAcpi) return false;

	if (inb(0x64) == 0xFF) {
		HKLOG("PS2K: i8042 status=0xFF, skipping");
		return false;
	}

	fWorkLoop = IOWorkLoop::workLoop();
	if (!fWorkLoop) return false;

	fIntr = IOInterruptEventSource::interruptEventSource(
	    this,
	    OSMemberFunctionCast(IOInterruptEventAction, this, &MbePs2Driver::handleInterrupt),
	    provider, 0);
	if (!fIntr) {
		OSSafeReleaseNULL(fWorkLoop);
		return false;
	}
	if (fWorkLoop->addEventSource(fIntr) != kIOReturnSuccess) {
		OSSafeReleaseNULL(fIntr);
		OSSafeReleaseNULL(fWorkLoop);
		return false;
	}

	armPs2(true);
	fIntr->enable();

	PMinit();
	provider->joinPMtree(this);
	registerPowerDriver(this, kPs2PowerStates, 2);

	gPs2 = this;
	ensureSysctlsRegistered();
	setProperty("MbeHotkeysVersion", kDriverVersion);
	registerService();

	HKLOG("PS2K(i8042) started v%s: initSt=0x%02x cmd=0x%02x->0x%02x xlate=%d drain=%u",
	      kDriverVersion, fInitStat, fCmdBefore, fCmdAfter, fTranslate ? 1 : 0, fInitDrainCount);
	return true;
}

IOReturn MbePs2Driver::setPowerState(unsigned long state, IOService *) {
	const bool awake = (state != 0);
	if (awake && !fAwake) {
		fSawE0 = false;
		fSawE1 = false;
		fSawF0 = false;
		armPs2(false);
	}
	fAwake = awake;
	return kIOPMAckImplied;
}

void MbePs2Driver::stop(IOService *provider) {
	PMstop();
	if (gPs2 == this) gPs2 = nullptr;
	maybeUnregisterSysctls();
	if (fIntr) {
		fIntr->disable();
		if (fWorkLoop) fWorkLoop->removeEventSource(fIntr);
		OSSafeReleaseNULL(fIntr);
	}
	OSSafeReleaseNULL(fWorkLoop);
	fAcpi = nullptr;
	IOService::stop(provider);
}

extern "C" {

kern_return_t MbeHotkeys_start(kmod_info_t *, void *) {
	gStateLock = IOLockAlloc();
	if (!gStateLock) return KERN_RESOURCE_SHORTAGE;
	gSleepCall = thread_call_allocate(triggerSystemSleepTick, nullptr);
	return KERN_SUCCESS;
}

kern_return_t MbeHotkeys_stop(kmod_info_t *, void *) {
	if (gSleepCall) {
		thread_call_cancel_wait(gSleepCall);
		thread_call_free(gSleepCall);
		gSleepCall = nullptr;
	}
	if (gStateLock) {
		IOLockFree(gStateLock);
		gStateLock = nullptr;
	}
	return KERN_SUCCESS;
}

}
