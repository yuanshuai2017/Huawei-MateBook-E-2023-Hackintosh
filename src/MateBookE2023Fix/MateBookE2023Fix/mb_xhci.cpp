//
//  mb_xhci.cpp
//  MateBookE2023Fix
//
//  Monitors Intel Alder Lake-U PCH XHCI (8086:51ED, 00:14.0) hardware
//  interrupt registers and recovers automatically if XHCI stops delivering
//  hardware interrupts (MSI or IOAPIC INTx) while the controller is still
//  running in D0.
//
//  Zero Lilu inline hooks / zero trampolines: uses read-only symbol lookup
//  for AppleUSBXHCI::interruptOccurred and runs recovery strictly on the
//  controller's own IOWorkLoop via runAction().
//

#include "mb_xhci.hpp"
#include "mb_keyboard.hpp"

#include <IOKit/IOEventSource.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSerialize.h>
#include <pexpert/pexpert.h>

namespace {

static constexpr uint32_t kIntelAlderLakeXHCIId = 0x51ED8086U;
static constexpr uint32_t kNumTrackedRings      = 3; // Interrupter 0 (Primary), 1 (IO), 2 (Isoch)

static constexpr uint32_t kCapLengthOff   = 0x00;
static constexpr uint32_t kHcsParams1Off  = 0x04;
static constexpr uint32_t kRtsOffReg      = 0x18;

static constexpr uint32_t kOpUsbCmdOff    = 0x00;
static constexpr uint32_t kOpUsbStsOff    = 0x04;

static constexpr uint32_t kUsbCmdRS       = (1U << 0);
static constexpr uint32_t kUsbCmdINTE     = (1U << 2);
static constexpr uint32_t kUsbStsHCH      = (1U << 0);
static constexpr uint32_t kUsbStsHSE      = (1U << 2);
static constexpr uint32_t kUsbStsEINT     = (1U << 3);

// Interrupter i register offsets relative to Runtime Base:
// 0x20 + i*0x20: IMAN (bit 0 = IP RW1C, bit 1 = IE RW)
// 0x24 + i*0x20: IMOD
// 0x28 + i*0x20: ERSTSZ
// 0x38 + i*0x20: ERDP lo (bit 3 = EHB RW1C), 0x3C: ERDP hi
static constexpr uint32_t kIntrBaseOff    = 0x20;
static constexpr uint32_t kIntrStride     = 0x20;
static constexpr uint32_t kIntrImanOff    = 0x00;
static constexpr uint32_t kIntrImodOff    = 0x04;
static constexpr uint32_t kIntrErstszOff  = 0x08;
static constexpr uint32_t kIntrErdpLoOff  = 0x18;

static constexpr uint32_t kImanIP         = (1U << 0);
static constexpr uint32_t kImanIE         = (1U << 1);
static constexpr uint32_t kErdpEHB        = (1U << 3);

// PortSC register base relative to Operational Base:
// PORTSC[portNum-1] = opBase + 0x400 + (portNum - 1) * 0x10
static constexpr uint32_t kOpPortScBase   = 0x400;
static constexpr uint32_t kOpPortScStride = 0x10;
static constexpr uint32_t kPortScCCS      = (1U << 0);

using t_UsbPortForcePower = IOReturn (*)(void *port, uint32_t powerState, uint32_t timeoutMs);
using t_UsbPortReset = IOReturn (*)(void *port, uint32_t durationMs, uint32_t reason);

static mach_vm_address_t gPortForcePowerAddr = 0;
static mach_vm_address_t gPortResetAddr = 0;
static uint32_t gFoundIntSources = 0;

struct WorkLoopAccessor : public IOWorkLoop {
    IOEventSource *chainHead() const { return eventChain; }
};

struct EventSourceAccessor : public IOEventSource {
    OSObject *ownerPtr() const { return owner; }
    IOEventSource *nextPtr() const { return eventChainNext; }
};

static bool gDebugLog = false;
static IOPCIDevice *gPciDev = nullptr;
static IOService *gXhciDev = nullptr;
static IOWorkLoop *gWorkLoop = nullptr;
static IOMemoryMap *gBar0Map = nullptr;
static uintptr_t gBar0Virt = 0;
static uint32_t gBar0Len = 0;
static uint32_t gOpBase = 0;
static uint32_t gRtBase = 0;
static uint8_t gPmCapOff = 0;
static uint8_t gMsiCapOff = 0;
static uint32_t gAttachRetries = 0;

static thread_call_t gWatchdogCall = nullptr;
static thread_call_t gHs02WakeCall = nullptr;
static IONotifier   *gPmNotifier = nullptr;
static bool          gHs02WakeOff = false;
static volatile int32_t gSawSystemSleep = 0;
static uint32_t      gHs02WakeRetries = 0;
static uint32_t      gHs02WakeCount = 0;
static uint64_t gPrevErdp[kNumTrackedRings] {};
static uint32_t gStuckFlagTicks = 0;
static uint32_t gIdleTicksSinceProbe = 0;
static uint32_t gFastRescueTicksLeft = 0;
static uint32_t gConsecutiveSilentDrops = 0;
static uint32_t gNativeProgressCount = 0;
static bool gHwIrqDeadLatch = false;

// MBE2023XHCIDiag[24]:
//  [0]  = readyMask (bit0=symOK, bit1=pciFound, bit2=barMapped, bit3=xhciChild, bit4=workLoop -> 0x1F=all OK; bit7=cbFired)
//  [1]  = opBase | (rtBase << 16)
//  [2]  = pmCapOff | (msiCapOff << 8) | (activeRings << 16) | (hwIrqDeadLatch << 24)
//  [3]  = live USBCMD
//  [4]  = live USBSTS
//  [5]  = live PCI_CMD | (PCI_STS << 16)
//  [6]  = live PCI_PMCSR | (PCI_MSI_CTL << 16)
//  [7]  = live IMAN[0]
//  [8]  = live IMAN[1]
//  [9]  = live IMAN[2]
//  [10] = live IMOD[0]
//  [11] = live IMOD[1]
//  [12] = live ERDP_LO[0]
//  [13] = live ERDP_LO[1]
//  [14] = live ERDP_LO[2]
//  [15] = tickCount
//  [16] = stuckDetectCount
//  [17] = hwUnstickCount
//  [18] = drainMovedCount (times AppleUSBXHCI::interruptOccurred actually advanced ERDP!)
//  [19] = totalDrainCalls
//  [20] = lastStuckReason (bit0=INTE0, bit1=IntDis, bit2=IE0, bit3=FlagStuck, bit4=SilentDrop)
//  [21] = nativeProgressCount (times ERDP advanced on its own via hardware IRQ)
//  [22] = fastRescueTicksLeft
//  [23] = hcsParams1
static uint32_t gDiag[24] {};

// MBE2023XHCIStuckSnap[24]: exact hardware snapshot captured right BEFORE recovery
//  [0..11]: first stuck snapshot (reason, cmd, sts, pciCmdSts, pmMsi, iman0..2, erdpLo0..2, imod0)
//  [12..23]: latest stuck snapshot (same layout)
static uint32_t gStuckSnap[24] {};
static bool gHasFirstStuck = false;

// MBE2023XHCIPortDiag[16]: cold-boot external Type-C USB2 port (HS01/HS04) diagnostics & auto-recovery
//  [0]  = helperReadyMask (bit0=forcePower, bit1=reset, bit2=onPatcherLoad, bit3=onKextLoadUsbHost)
//  [1]  = initialPortsc[HS01]
//  [2]  = initialPortsc[HS04]
//  [3]  = livePortsc[HS01]
//  [4]  = livePortsc[HS04]
//  [5]  = livePortsc[HS02]
//  [6]  = recoveryAttempts
//  [7]  = lastRecoveredPortNum (1=HS01, 4=HS04)
//  [8]  = lastForceOffRet
//  [9]  = lastForceOnRet
//  [10] = lastResetRet
//  [11] = postRecoverPortsc
//  [12] = hs01HasChild
//  [13] = hs04HasChild
//  [14] = coldBootCheckState (0=pending, 1=clean, 2=attempt1_ran, 3=attempt2_ran, 4=recovered_ok)
//  [15] = maxPorts
static uint32_t gPortDiag[16] {};
static uint32_t gMaxPorts = 0;
static bool gAttempt1Done = false;
static bool gAttempt2Done = false;

static inline uint32_t mmioRead32(uint32_t off) {
    if (!gBar0Virt || off + 4 > gBar0Len) return 0xFFFFFFFFU;
    return *reinterpret_cast<volatile uint32_t *>(gBar0Virt + off);
}

static inline void mmioWrite32(uint32_t off, uint32_t val) {
    if (!gBar0Virt || off + 4 > gBar0Len) return;
    *reinterpret_cast<volatile uint32_t *>(gBar0Virt + off) = val;
}

static inline uint64_t mmioReadErdp(uint32_t ring) {
    const uint32_t off = gRtBase + kIntrBaseOff + ring * kIntrStride + kIntrErdpLoOff;
    const uint32_t lo = mmioRead32(off);
    const uint32_t hi = mmioRead32(off + 4);
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

static void scheduleWatchdog(uint32_t delayMs) {
    if (!gWatchdogCall) return;
    uint64_t deadline = 0;
    clock_interval_to_deadline(delayMs, kMillisecondScale, &deadline);
    thread_call_enter_delayed(gWatchdogCall, deadline);
}

static IOPCIDevice *findXhciPciDevice() {
    auto matching = IOService::serviceMatching("IOPCIDevice");
    if (!matching) return nullptr;
    auto iter = IOService::getMatchingServices(matching);
    matching->release();
    if (!iter) return nullptr;
    IOPCIDevice *found = nullptr;
    while (auto obj = iter->getNextObject()) {
        if (auto pci = OSDynamicCast(IOPCIDevice, obj)) {
            if (pci->configRead32(0) == kIntelAlderLakeXHCIId) {
                found = pci;
                found->retain();
                break;
            }
        }
    }
    iter->release();
    return found;
}

static IOService *findXhciDriverChild(IOPCIDevice *pci) {
    if (!pci) return nullptr;
    auto iter = pci->getChildIterator(gIOServicePlane);
    if (!iter) return nullptr;
    IOService *found = nullptr;
    while (auto obj = iter->getNextObject()) {
        if (auto svc = OSDynamicCast(IOService, obj)) {
            if (!svc->isInactive() && svc->metaCast("AppleUSBXHCI")) {
                found = svc;
                found->retain();
                break;
            }
        }
    }
    iter->release();
    return found;
}

static IOReturn drainOnWorkLoop(OSObject *target, void *, void *, void *, void *) {
    auto xhci = OSDynamicCast(IOService, target);
    if (!xhci || xhci->isInactive() || !gWorkLoop) return kIOReturnNotReady;

    // Verify controller is still active and running before draining Event Rings
    const uint32_t cmd = mmioRead32(gOpBase + kOpUsbCmdOff);
    const uint32_t sts = mmioRead32(gOpBase + kOpUsbStsOff);
    if (cmd == 0xFFFFFFFFU || (cmd & kUsbCmdRS) == 0 || (sts & kUsbStsHCH) != 0) {
        return kIOReturnNotReady;
    }

    // Invoke every enabled IOInterruptEventSource registered by AppleUSBXHCI on its own IOWorkLoop
    // (covers Primary ER0, IO ER1, Isoch ER2 in MSI mode and shared interruptOccurred in INTx mode,
    //  with zero Lilu kext-load callbacks and zero private symbol lookups).
    uint32_t invoked = 0;
    auto wl = static_cast<WorkLoopAccessor *>(gWorkLoop);
    IOEventSource *es = wl->chainHead();
    for (uint32_t guard = 0; es != nullptr && guard < 64U; ++guard) {
        auto esa = static_cast<EventSourceAccessor *>(es);
        IOEventSource *next = esa->nextPtr();
        if (auto intSrc = OSDynamicCast(IOInterruptEventSource, es)) {
            if (intSrc->isEnabled() && esa->ownerPtr() == xhci) {
                auto act = intSrc->getAction();
                const auto actAddr = reinterpret_cast<uintptr_t>(act);
                if (act != nullptr && actAddr >= 0xffffff8000000000ULL) {
                    auto fn = reinterpret_cast<IOInterruptEventSource::Action>(act);
                    fn(xhci, intSrc, 1);
                    ++invoked;
                }
            }
        }
        es = next;
    }

    if (invoked > 0) {
        gFoundIntSources = invoked;
        gDiag[0] |= 0x01U;
        return kIOReturnSuccess;
    }
    return kIOReturnNotFound;
}

static void recordStuckSnapshot(uint32_t reason, uint32_t cmd, uint32_t sts,
                                uint32_t pciCmdSts, uint32_t pmMsi,
                                const uint32_t iman[3], const uint32_t erdpLo[3],
                                uint32_t imod0) {
    auto fill = [&](uint32_t base) {
        gStuckSnap[base + 0]  = reason;
        gStuckSnap[base + 1]  = cmd;
        gStuckSnap[base + 2]  = sts;
        gStuckSnap[base + 3]  = pciCmdSts;
        gStuckSnap[base + 4]  = pmMsi;
        gStuckSnap[base + 5]  = iman[0];
        gStuckSnap[base + 6]  = iman[1];
        gStuckSnap[base + 7]  = iman[2];
        gStuckSnap[base + 8]  = erdpLo[0];
        gStuckSnap[base + 9]  = erdpLo[1];
        gStuckSnap[base + 10] = erdpLo[2];
        gStuckSnap[base + 11] = imod0;
    };
    if (!gHasFirstStuck) {
        gHasFirstStuck = true;
        fill(0);
    }
    fill(12);
}

static bool tryAttachXhci() {
    if (!gPciDev) {
        gPciDev = findXhciPciDevice();
        if (!gPciDev) return false;
        gDiag[0] |= 0x02U;
        UInt8 pmOff = 0;
        UInt8 msiOff = 0;
        if (gPciDev->findPCICapability(kIOPCIPowerManagementCapability, &pmOff)) gPmCapOff = pmOff;
        if (gPciDev->findPCICapability(kIOPCIMSICapability, &msiOff)) gMsiCapOff = msiOff;
    }
    if (!gBar0Map) {
        gBar0Map = gPciDev->mapDeviceMemoryWithIndex(0);
        if (!gBar0Map) return false;
        gBar0Virt = static_cast<uintptr_t>(gBar0Map->getVirtualAddress());
        gBar0Len = static_cast<uint32_t>(gBar0Map->getLength());
        if (!gBar0Virt || gBar0Len < 0x1000) {
            gBar0Map->release();
            gBar0Map = nullptr;
            gBar0Virt = 0;
            gBar0Len = 0;
            return false;
        }
        const uint32_t cap0 = mmioRead32(kCapLengthOff);
        const uint32_t hcsparams1 = mmioRead32(kHcsParams1Off);
        const uint32_t rtsoff = mmioRead32(kRtsOffReg) & ~0x1FU;
        const uint32_t capLen = cap0 & 0xFFU;
        if (cap0 == 0xFFFFFFFFU || capLen < 0x20 || capLen > 0x200 ||
            rtsoff < 0x100 || rtsoff + 0x100 > gBar0Len) {
            gBar0Map->release();
            gBar0Map = nullptr;
            gBar0Virt = 0;
            gBar0Len = 0;
            return false;
        }
        gOpBase = capLen;
        gRtBase = rtsoff;
        gMaxPorts = (hcsparams1 >> 24) & 0xFFU;
        gPortDiag[15] = gMaxPorts;
        gDiag[0] |= 0x04U;
        gDiag[1] = (gOpBase & 0xFFFFU) | ((gRtBase & 0xFFFFU) << 16);
        gDiag[23] = hcsparams1;
    }
    if (!gXhciDev) {
        gXhciDev = findXhciDriverChild(gPciDev);
        if (!gXhciDev) return false;
        gDiag[0] |= 0x08U;
    }
    if (!gWorkLoop) {
        gWorkLoop = gXhciDev->getWorkLoop();
        if (!gWorkLoop) return false;
        gWorkLoop->retain();
        gDiag[0] |= 0x10U;
    }

    for (uint32_t i = 0; i < kNumTrackedRings; ++i) {
        gPrevErdp[i] = mmioReadErdp(i) & ~0xFULL;
    }
    if (gMaxPorts >= 4) {
        gPortDiag[1] = mmioRead32(gOpBase + kOpPortScBase + 0 * kOpPortScStride);
        gPortDiag[2] = mmioRead32(gOpBase + kOpPortScBase + 3 * kOpPortScStride);
    }
    IOLog("MBE23-XHCI: attached 8086:51ED mask=0x%x opBase=0x%x rtBase=0x%x pmCap=0x%x msiCap=0x%x barLen=0x%x maxPorts=%u\n",
          gDiag[0], gOpBase, gRtBase, gPmCapOff, gMsiCapOff, gBar0Len, gMaxPorts);
    return true;
}

static uint32_t readPortSc(uint32_t portNum) {
    if (portNum == 0 || portNum > gMaxPorts) return 0xFFFFFFFFU;
    return mmioRead32(gOpBase + kOpPortScBase + (portNum - 1) * kOpPortScStride);
}

static bool portMatchesNumber(IOService *portSvc, uint32_t portNum) {
    if (!portSvc) return false;
    auto checkData = [&](const char *key) -> bool {
        auto obj = portSvc->getProperty(key);
        if (auto data = OSDynamicCast(OSData, obj)) {
            if (data->getLength() >= 4) {
                const uint8_t *b = static_cast<const uint8_t *>(data->getBytesNoCopy());
                const uint32_t val = static_cast<uint32_t>(b[0]) |
                                     (static_cast<uint32_t>(b[1]) << 8) |
                                     (static_cast<uint32_t>(b[2]) << 16) |
                                     (static_cast<uint32_t>(b[3]) << 24);
                return val == portNum;
            }
        }
        return false;
    };
    if (checkData("port") || checkData("usb-port-number")) return true;
    const char *name = portSvc->getName();
    if (name && portNum == 1 && strncmp(name, "HS01", 4) == 0) return true;
    if (name && portNum == 2 && strncmp(name, "HS02", 4) == 0) return true;
    if (name && portNum == 4 && strncmp(name, "HS04", 4) == 0) return true;
    return false;
}

static IOService *findUsb20Port(uint32_t portNum) {
    if (!gXhciDev || gXhciDev->isInactive()) return nullptr;
    auto iter = gXhciDev->getChildIterator(gIOServicePlane);
    if (!iter) return nullptr;
    IOService *found = nullptr;
    while (auto obj = iter->getNextObject()) {
        if (auto svc = OSDynamicCast(IOService, obj)) {
            if (!svc->isInactive() && svc->metaCast("AppleUSB20XHCIPort") && portMatchesNumber(svc, portNum)) {
                found = svc;
                found->retain();
                break;
            }
        }
    }
    iter->release();
    return found;
}

static bool portHasUsbDeviceChild(IOService *portSvc) {
    if (!portSvc || portSvc->isInactive()) return false;
    auto iter = portSvc->getChildIterator(gIOServicePlane);
    if (!iter) return false;
    bool hasDev = false;
    while (auto obj = iter->getNextObject()) {
        if (auto svc = OSDynamicCast(IOService, obj)) {
            if (!svc->isInactive() && svc->metaCast("IOUSBHostDevice")) {
                hasDev = true;
                break;
            }
        }
    }
    iter->release();
    return hasDev;
}

static void checkAndRecoverColdBootExternalPorts(bool isSecondAttempt) {
    static constexpr uint32_t kExtPorts[] { 1U, 4U }; // HS01, HS04 (Type-C external USB2)
    bool anyStuck = false;

    for (uint32_t idx = 0; idx < (sizeof(kExtPorts) / sizeof(kExtPorts[0])); ++idx) {
        const uint32_t p = kExtPorts[idx];
        const uint32_t portsc = readPortSc(p);
        IOService *portSvc = findUsb20Port(p);
        const bool hasChild = portHasUsbDeviceChild(portSvc);
        if (p == 1U) gPortDiag[12] = hasChild ? 1U : 0U;
        if (p == 4U) gPortDiag[13] = hasChild ? 1U : 0U;

        if (portSvc && portsc != 0xFFFFFFFFU && (portsc & kPortScCCS) != 0 && !hasChild) {
            anyStuck = true;
            ++gPortDiag[6];
            gPortDiag[7] = p;
            IOLog("MBE23-XHCI: cold-boot stuck external port HS0%u detected (attempt=%u portsc=0x%08x fp=%d rst=%d)\n",
                  p, isSecondAttempt ? 2U : 1U, portsc,
                  gPortForcePowerAddr ? 1 : 0, gPortResetAddr ? 1 : 0);

            if (!isSecondAttempt && gPortForcePowerAddr) {
                auto forcePowerFn = reinterpret_cast<t_UsbPortForcePower>(gPortForcePowerAddr);
                const IOReturn rOff = forcePowerFn(portSvc, 0U /* kPowerStateOff */, 5000U);
                gPortDiag[8] = static_cast<uint32_t>(rOff);
                IOSleep(350);
                const IOReturn rOn = forcePowerFn(portSvc, 3U /* kPowerStateOn */, 5000U);
                gPortDiag[9] = static_cast<uint32_t>(rOn);
                gPortDiag[11] = readPortSc(p);
                gPortDiag[14] = 2U;
                IOLog("MBE23-XHCI: HS0%u forcePower cycle done off=0x%x on=0x%x postPortsc=0x%08x\n",
                      p, rOff, rOn, gPortDiag[11]);
            } else if (gPortResetAddr) {
                auto resetFn = reinterpret_cast<t_UsbPortReset>(gPortResetAddr);
                const IOReturn rRst = resetFn(portSvc, 100U /* ms */, 0U);
                gPortDiag[10] = static_cast<uint32_t>(rRst);
                IOSleep(250);
                gPortDiag[11] = readPortSc(p);
                gPortDiag[14] = isSecondAttempt ? 3U : 2U;
                IOLog("MBE23-XHCI: HS0%u port reset done ret=0x%x postPortsc=0x%08x\n",
                      p, rRst, gPortDiag[11]);
            }
        }
        if (portSvc) portSvc->release();
    }

    if (!anyStuck) {
        gPortDiag[14] = (gPortDiag[6] > 0) ? 4U : 1U;
    }
}

static bool gAttached = false;

static void scheduleHs02WakeRecover(uint32_t delayMs) {
    if (!gHs02WakeCall) return;
    uint64_t deadline = 0;
    clock_interval_to_deadline(delayMs, kMillisecondScale, &deadline);
    thread_call_enter_delayed(gHs02WakeCall, deadline);
}

// Re-enumerate HS02 (12d1:10b8 composite OLED touchscreen + magnetic keyboard/trackpad)
// after Deep Idle / S0ix wake so mb_keyboard replays HID/PTP init & mb_touch re-patches IF0.
static void hs02WakeRecoverTick(thread_call_param_t, thread_call_param_t) {
    if (gHs02WakeOff || !gAttached || !gPciDev || !gXhciDev || gPciDev->isInactive() || gXhciDev->isInactive()) {
        return;
    }

    const uint16_t pciCmd = gPciDev->configRead16(0x04);
    const uint16_t pmcsr = gPmCapOff ? gPciDev->configRead16(gPmCapOff + 4) : 0;
    const uint32_t cmd = ((pciCmd & 0x06U) == 0x06U && (pmcsr & 0x03U) == 0) ? mmioRead32(gOpBase + kOpUsbCmdOff) : 0xFFFFFFFFU;
    if (cmd == 0xFFFFFFFFU || (cmd & kUsbCmdRS) == 0) {
        if (++gHs02WakeRetries < 10U) {
            scheduleHs02WakeRecover(250);
        }
        return;
    }

    IOService *portSvc = findUsb20Port(2U);
    if (!portSvc) {
        if (++gHs02WakeRetries < 10U) {
            scheduleHs02WakeRecover(250);
        }
        return;
    }

    const uint32_t prePortsc = readPortSc(2U);
    gPortDiag[5] = prePortsc;
    if (prePortsc == 0xFFFFFFFFU || (prePortsc & kPortScCCS) == 0) {
        portSvc->release();
        return;
    }

    // Clear gLastInitDev before power-cycling HS02 so even if kalloc reuses the exact
    // same IOUSBHostDevice* address, mb_keyboard is guaranteed to replay HID/PTP init.
    MBKeyboard::resetInitReplayState();
    ++gHs02WakeCount;
    ++gPortDiag[6];
    gPortDiag[7] = 2U;

    IOReturn rOff = kIOReturnUnsupported;
    IOReturn rOn = kIOReturnUnsupported;
    if (gPortForcePowerAddr) {
        auto forcePowerFn = reinterpret_cast<t_UsbPortForcePower>(gPortForcePowerAddr);
        rOff = forcePowerFn(portSvc, 0U /* kPowerStateOff */, 5000U);
        gPortDiag[8] = static_cast<uint32_t>(rOff);
        IOSleep(300);
        rOn = forcePowerFn(portSvc, 3U /* kPowerStateOn */, 5000U);
        gPortDiag[9] = static_cast<uint32_t>(rOn);
    } else if (gPortResetAddr) {
        auto resetFn = reinterpret_cast<t_UsbPortReset>(gPortResetAddr);
        rOn = resetFn(portSvc, 100U, 0U);
        gPortDiag[10] = static_cast<uint32_t>(rOn);
    }

    IOSleep(150);
    const uint32_t postPortsc = readPortSc(2U);
    gPortDiag[11] = postPortsc;
    portSvc->release();

    IOLog("MBE23-XHCI: post-wake HS02(12d1:10b8) recovery #%u off=0x%x on=0x%x portsc=0x%08x->0x%08x\n",
          gHs02WakeCount, rOff, rOn, prePortsc, postPortsc);
}

static IOReturn pmInterestCallback(void *, void *, UInt32 messageType,
                                   IOService *, void *, vm_size_t) {
    if (messageType == kIOMessageSystemWillSleep) {
        __atomic_store_n(&gSawSystemSleep, 1, __ATOMIC_RELEASE);
    } else if (messageType == kIOMessageSystemHasPoweredOn) {
        if (__atomic_exchange_n(&gSawSystemSleep, 0, __ATOMIC_ACQ_REL) != 0 && !gHs02WakeOff) {
            gHs02WakeRetries = 0;
            scheduleHs02WakeRecover(800);
        }
    }
    return kIOReturnSuccess;
}

static void registerPmInterestIfNeeded() {
    if (gPmNotifier || gHs02WakeOff) return;
    if (auto *rd = IOService::getPMRootDomain()) {
        gPmNotifier = rd->registerInterest(gIOGeneralInterest, pmInterestCallback, nullptr, nullptr);
        if (gPmNotifier) {
            IOLog("MBE23-XHCI: registered PMRootDomain wake interest for HS02(12d1:10b8)\n");
        }
    }
}

static void watchdogTick(thread_call_param_t, thread_call_param_t) {
    if (!gAttached) {
        if (!tryAttachXhci()) {
            if (++gAttachRetries < 30) {
                scheduleWatchdog(2000);
            } else {
                gDiag[0] |= 0x40U;
                IOLog("MBE23-XHCI: attach gave up mask=0x%x\n", gDiag[0]);
            }
            return;
        }
        gAttached = true;
        registerPmInterestIfNeeded();
        scheduleWatchdog(500);
        return;
    }
    registerPmInterestIfNeeded();

    ++gDiag[15];

    // If controller went inactive (e.g. driver reload), bail gracefully
    if (!gPciDev || gPciDev->isInactive() || !gXhciDev || gXhciDev->isInactive() || !gWorkLoop) {
        scheduleWatchdog(1000);
        return;
    }

    // Check PCI power state & bus access (skip cleanly during D3 sleep)
    const uint16_t pciCmd = gPciDev->configRead16(0x04);
    const uint16_t pciSts = gPciDev->configRead16(0x06);
    const uint16_t pmcsr = gPmCapOff ? gPciDev->configRead16(gPmCapOff + 4) : 0;
    const uint16_t msiCtl = gMsiCapOff ? gPciDev->configRead16(gMsiCapOff + 2) : 0;
    const uint32_t pciCmdSts = static_cast<uint32_t>(pciCmd) | (static_cast<uint32_t>(pciSts) << 16);
    const uint32_t pmMsi = static_cast<uint32_t>(pmcsr) | (static_cast<uint32_t>(msiCtl) << 16);

    gDiag[5] = pciCmdSts;
    gDiag[6] = pmMsi;

    if ((pciCmd & 0x06U) != 0x06U || (pmcsr & 0x03U) != 0) {
        gStuckFlagTicks = 0;
        gFastRescueTicksLeft = 0;
        gHwIrqDeadLatch = false;
        scheduleWatchdog(500);
        return;
    }

    const uint32_t cmd = mmioRead32(gOpBase + kOpUsbCmdOff);
    const uint32_t sts = mmioRead32(gOpBase + kOpUsbStsOff);
    gDiag[3] = cmd;
    gDiag[4] = sts;

    if (cmd == 0xFFFFFFFFU || (cmd & kUsbCmdRS) == 0 || (sts & kUsbStsHCH) != 0 || (sts & kUsbStsHSE) != 0) {
        gStuckFlagTicks = 0;
        gFastRescueTicksLeft = 0;
        scheduleWatchdog(500);
        return;
    }

    if (gMaxPorts >= 4) {
        gPortDiag[3] = readPortSc(1U);
        gPortDiag[4] = readPortSc(4U);
        gPortDiag[5] = readPortSc(2U);
    }

    // One-shot cold-boot recovery for external Type-C USB2 ports (HS01 / HS04)
    // that failed initial UEFI->macOS setAddress/GetDescriptor enumeration.
    if (!gAttempt1Done && gDiag[15] >= 12U) {
        gAttempt1Done = true;
        checkAndRecoverColdBootExternalPorts(false);
    } else if (gAttempt1Done && !gAttempt2Done && gPortDiag[6] > 0 && gDiag[15] >= 36U) {
        gAttempt2Done = true;
        checkAndRecoverColdBootExternalPorts(true);
    }

    const bool msiEnabled = (gMsiCapOff != 0) && ((msiCtl & 0x01U) != 0);

    uint32_t iman[kNumTrackedRings] {};
    uint32_t imod[kNumTrackedRings] {};
    uint32_t erdpLo[kNumTrackedRings] {};
    uint64_t erdpAddr[kNumTrackedRings] {};
    uint32_t activeMask = 0;
    bool erdpMovedNatively = false;
    // In MSI mode AppleUSBXHCIInterrupterMSI does not W1C USBSTS.EINT;
    // only check USBSTS.EINT as a stuck indicator in legacy INTx mode.
    bool anyFlagPending = (!msiEnabled && ((sts & kUsbStsEINT) != 0));
    bool anyIeCleared = false;

    for (uint32_t i = 0; i < kNumTrackedRings; ++i) {
        const uint32_t rbase = gRtBase + kIntrBaseOff + i * kIntrStride;
        const uint32_t erstsz = mmioRead32(rbase + kIntrErstszOff) & 0xFFFFU;
        iman[i] = mmioRead32(rbase + kIntrImanOff);
        imod[i] = mmioRead32(rbase + kIntrImodOff);
        const uint64_t erdp = mmioReadErdp(i);
        erdpLo[i] = static_cast<uint32_t>(erdp & 0xFFFFFFFFULL);
        erdpAddr[i] = erdp & ~0xFULL;

        if (erstsz > 0) {
            activeMask |= (1U << i);
            if ((iman[i] & kImanIE) == 0) anyIeCleared = true;
            if ((iman[i] & kImanIP) != 0 || (erdp & kErdpEHB) != 0) anyFlagPending = true;
            if (erdpAddr[i] != gPrevErdp[i]) {
                erdpMovedNatively = true;
            }
        }
    }

    gDiag[2] = static_cast<uint32_t>(gPmCapOff) |
               (static_cast<uint32_t>(gMsiCapOff) << 8) |
               (activeMask << 16) |
               ((gHwIrqDeadLatch ? 1U : 0U) << 24) |
               ((gFoundIntSources & 0xFU) << 28);
    gDiag[7]  = iman[0];
    gDiag[8]  = iman[1];
    gDiag[9]  = iman[2];
    gDiag[10] = imod[0];
    gDiag[11] = imod[1];
    gDiag[12] = erdpLo[0];
    gDiag[13] = erdpLo[1];
    gDiag[14] = erdpLo[2];

    if (erdpMovedNatively) {
        // Real hardware interrupts are actively advancing ERDP!
        ++gNativeProgressCount;
        gDiag[21] = gNativeProgressCount;
        gStuckFlagTicks = 0;
        gIdleTicksSinceProbe = 0;
        gConsecutiveSilentDrops = 0;
        gFastRescueTicksLeft = 0;
        gHwIrqDeadLatch = false;
        gDiag[22] = 0;
        for (uint32_t i = 0; i < kNumTrackedRings; ++i) gPrevErdp[i] = erdpAddr[i];
        scheduleWatchdog(250);
        return;
    }

    // ERDP did NOT advance natively since last tick. Check hardware interrupt state.
    uint32_t reason = 0;
    if ((cmd & kUsbCmdINTE) == 0) reason |= 0x01U;
    if (!msiEnabled && (pciCmd & (1U << 10)) != 0) reason |= 0x02U;
    if (anyIeCleared) reason |= 0x04U;
    if (anyFlagPending) reason |= 0x08U;

    bool doRecover = false;
    bool doProbeDrain = false;

    if (reason != 0) {
        if (++gStuckFlagTicks >= 2) {
            doRecover = true;
        }
    } else {
        gStuckFlagTicks = 0;
    }

    // Stage 2: Even if flags look clean, probe via interruptOccurred() every 2 idle ticks (~500ms),
    // or every tick while in Fast-Rescue Mode (10ms) to keep HID/BT 100% fluid if HW IRQ stays dead.
    if (!doRecover) {
        if (gFastRescueTicksLeft > 0) {
            --gFastRescueTicksLeft;
            doProbeDrain = true;
        } else if (++gIdleTicksSinceProbe >= (gHwIrqDeadLatch ? 1U : 2U)) {
            gIdleTicksSinceProbe = 0;
            doProbeDrain = true;
        }
    }

    if (doRecover || doProbeDrain) {
        if (doRecover) {
            ++gDiag[16];
            gDiag[20] = reason;
            recordStuckSnapshot(reason, cmd, sts, pciCmdSts, pmMsi, iman, erdpLo, imod[0]);
            IOLog("MBE23-XHCI: stuck HW IRQ detected! reason=0x%x cmd=0x%x sts=0x%x pci=0x%08x pmMsi=0x%08x iman=%x/%x/%x erdp=%x/%x/%x\n",
                  reason, cmd, sts, pciCmdSts, pmMsi,
                  iman[0], iman[1], iman[2], erdpLo[0], erdpLo[1], erdpLo[2]);

            // Attempt hardware interrupt re-arm
            if ((reason & 0x02U) != 0) {
                gPciDev->configWrite16(0x04, static_cast<uint16_t>(pciCmd & ~(1U << 10)));
            }
            if ((reason & 0x01U) != 0) {
                // Mask out self-clearing HCRST/CSS/CRS bits when re-enabling INTE
                mmioWrite32(gOpBase + kOpUsbCmdOff, (cmd & ~0x0302U) | kUsbCmdINTE);
            }
            if ((sts & kUsbStsEINT) != 0) {
                mmioWrite32(gOpBase + kOpUsbStsOff, kUsbStsEINT);
            }
            for (uint32_t i = 0; i < kNumTrackedRings; ++i) {
                if ((activeMask & (1U << i)) == 0) continue;
                const uint32_t imanOff = gRtBase + kIntrBaseOff + i * kIntrStride + kIntrImanOff;
                // Pulse IE 0 -> 1 while clearing IP (RW1C) to force hardware interrupt edge re-evaluation
                mmioWrite32(imanOff, kImanIP);
                mmioWrite32(imanOff, kImanIP | kImanIE);
            }
            ++gDiag[17];
            gStuckFlagTicks = 0;
        }

        // Capture exact pre-drain ERDP right before runAction to eliminate race window
        uint64_t preDrainErdp[kNumTrackedRings] {};
        for (uint32_t i = 0; i < kNumTrackedRings; ++i) {
            preDrainErdp[i] = mmioReadErdp(i) & ~0xFULL;
        }

        // Safely drain Event Rings on AppleUSBXHCI's own IOWorkLoop
        ++gDiag[19];
        gWorkLoop->runAction(drainOnWorkLoop, gXhciDev, nullptr, nullptr, nullptr, nullptr);

        // Check if our drain actually processed unread Event TRBs (meaning HW IRQ was dropped!)
        bool drainMoved = false;
        for (uint32_t i = 0; i < kNumTrackedRings; ++i) {
            const uint64_t after = mmioReadErdp(i) & ~0xFULL;
            if (after != preDrainErdp[i]) {
                drainMoved = true;
            }
            gPrevErdp[i] = after;
        }

        if (drainMoved) {
            ++gDiag[18];
            if (doRecover || ++gConsecutiveSilentDrops >= 2) {
                if (!doRecover && !gHwIrqDeadLatch) {
                    ++gDiag[16];
                    gDiag[20] = 0x10U;
                    recordStuckSnapshot(0x10U, cmd, sts, pciCmdSts, pmMsi, iman, erdpLo, imod[0]);
                    IOLog("MBE23-XHCI: silent IRQ drop caught! cmd=0x%x sts=0x%x pci=0x%08x pmMsi=0x%08x iman=%x/%x/%x erdp=%x/%x/%x\n",
                          cmd, sts, pciCmdSts, pmMsi,
                          iman[0], iman[1], iman[2], erdpLo[0], erdpLo[1], erdpLo[2]);

                    for (uint32_t i = 0; i < kNumTrackedRings; ++i) {
                        if ((activeMask & (1U << i)) == 0) continue;
                        const uint32_t imanOff = gRtBase + kIntrBaseOff + i * kIntrStride + kIntrImanOff;
                        mmioWrite32(imanOff, kImanIP);
                        mmioWrite32(imanOff, kImanIP | kImanIE);
                    }
                    ++gDiag[17];
                }
                gHwIrqDeadLatch = true;
                // Stay in smooth 10ms rescue mode for 5 seconds after each rescued event
                gFastRescueTicksLeft = 500;
            } else {
                // First isolated hit: re-check quickly (100ms) to confirm dead IRQ vs harmless race
                gDiag[22] = 0;
                scheduleWatchdog(100);
                return;
            }
        } else {
            gConsecutiveSilentDrops = 0;
        }
    }

    gDiag[22] = gFastRescueTicksLeft;
    if (gFastRescueTicksLeft > 0) {
        scheduleWatchdog(10);
    } else if (gHwIrqDeadLatch) {
        // Standby rescue: 50ms check so first keypress/mouse move wakes immediately to 10ms
        scheduleWatchdog(50);
    } else {
        scheduleWatchdog(250);
    }
}

static bool serializeBytes(const void *ptr, size_t sz, OSSerialize *s) {
    auto d = OSData::withBytes(ptr, static_cast<unsigned int>(sz));
    if (!d) return false;
    const bool ok = d->serialize(s);
    d->release();
    return ok;
}

static bool serDiag(void *, void *, OSSerialize *s) { return serializeBytes(gDiag, sizeof(gDiag), s); }
static bool serSnap(void *, void *, OSSerialize *s) { return serializeBytes(gStuckSnap, sizeof(gStuckSnap), s); }
static bool serPortDiag(void *, void *, OSSerialize *s) { return serializeBytes(gPortDiag, sizeof(gPortDiag), s); }

static void publishDiagnostics() {
    auto root = IORegistryEntry::getRegistryRoot();
    if (!root) return;
    if (auto s1 = OSSerializer::forTarget(nullptr, serDiag)) {
        root->setProperty("MBE2023XHCIDiag", s1);
        s1->release();
    }
    if (auto s2 = OSSerializer::forTarget(nullptr, serSnap)) {
        root->setProperty("MBE2023XHCIStuckSnap", s2);
        s2->release();
    }
    if (auto s3 = OSSerializer::forTarget(nullptr, serPortDiag)) {
        root->setProperty("MBE2023XHCIPortDiag", s3);
        s3->release();
    }
}

} // namespace

void MBXHCI::registerUsbHostPortSymbols(mach_vm_address_t forcePowerAddr, mach_vm_address_t resetAddr) {
    gPortDiag[0] |= 0x08U;
    if (forcePowerAddr) {
        gPortForcePowerAddr = forcePowerAddr;
        gPortDiag[0] |= 0x01U;
    }
    if (resetAddr) {
        gPortResetAddr = resetAddr;
        gPortDiag[0] |= 0x02U;
    }
}

void MBXHCI::init(bool debugLog) {
    gDebugLog = debugLog;
    char dummy[16];
    gHs02WakeOff = PE_parse_boot_argn("-mbe23nohs02wake", dummy, sizeof(dummy));
    publishDiagnostics();

    if (!gHs02WakeCall) {
        gHs02WakeCall = thread_call_allocate(hs02WakeRecoverTick, nullptr);
    }
    if (!gWatchdogCall) {
        gWatchdogCall = thread_call_allocate(watchdogTick, nullptr);
        if (gWatchdogCall) {
            scheduleWatchdog(6000);
        }
    }
}
