//
//  mb_keyboard.cpp
//  MateBookE2023Fix
//
//  Fixes Huawei MateBook E 2023 magnetic keyboard, 5-finger PTP trackpad & OLED
//  touchscreen (all on internal USB composite MCU 12d1:10b8):
//  1. USB layer: blocks SET_FEATURE(DEVICE_REMOTE_WAKEUP) -> CLEAR_FEATURE(RW),
//     rewrites SET_PROTOCOL -> SET_IDLE(0), replays Linux usbhid + hid-multitouch
//     PTP activation sequence (hot-plug aware when keyboard is detached/re-attached).
//  2. HID descriptor layer: dynamically scans and fixes signed LogicalMax overflow
//     (15 00 25 FF -> 15 00 25 7F) across any descriptor length, upgrades RID 0x0C
//     fallback mouse descriptor if present, reshapes IF0 Windows TouchScreen
//     (364B/483B, UP=0x0D U=0x04) into native Absolute Mouse + Wheel + AC Pan
//     (RID 0x0E, 25600x16000), and exports raw descriptor diagnostics.
//  3. Touchscreen layer: translates IF0 RID 0x01 (32B, 5-finger) in-place to
//     RID 0x0E (8B): 1-finger tap (with anti-jitter deadzone + double-tap snap),
//     1-finger drag, 1-finger long-press right-click (550ms), 2-finger tap right-click,
//     and 2-finger smooth vertical Wheel + horizontal AC Pan scrolling.
//  4. Trackpad layer: publishes MBETrackpadNub for VoodooInput 1.1.7 (native Apple
//     Magic Trackpad 2 5-finger gestures) with RID 0x0C fallback mouse/wheel/pan.
//  5. Full diagnostics: exports USB setup trace (first 16 requests), pipe open/IO
//     counters, raw HID descriptors, HID packet samples, touchscreen telemetry,
//     raw trackpad max X/Y, and VoodooInput attachment state to IORegistry root (MBE2023*).
//

#include "mb_keyboard.hpp"
#include "mb_touch.hpp"
#include "mb_xhci.hpp"

#include <Headers/kern_patcher.hpp>
#include <Headers/kern_util.hpp>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <pexpert/pexpert.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSString.h>

namespace {

static constexpr uint32_t kHuaweiVid = 0x12d1U;
static constexpr uint32_t kHuaweiKbPid = 0x10b8U;

static bool gDebugLog = false;

// --- Diagnostic Probes (read-only OSSerializer properties on IORegistry root) ---

// MBE2023HIDDiag:
// [0]=patched25FFCount, [1]=rid0cUpgraded, [2]=usbMemHits, [3]=usbBufHits,
// [4]=hidRoutedMask, [5]=usbRoutedMask, [6]=parseDescHits, [7]=setPropHits
static uint32_t gHIDDiag[8] {};

// MBE2023HIDDescMeta:
// [0]=capturedCount, [1..4]=lengths[0..3], [5..7]=reserved
static uint32_t gHIDDescMeta[8] {};
static uint8_t gHIDDescRaw0[768] {};
static uint32_t gHIDDescRaw0Len = 0;
static uint8_t gHIDDescRaw1[768] {};
static uint32_t gHIDDescRaw1Len = 0;

// MBE2023HIDPkt:
// [0]=totalRepTime, [1]=totalRepAsync, [2]=12d1Calls, [3]=rid07Count,
// [4]=otherRidCount, [5]=lastRid07Len, [6]=(lastOtherRid<<16)|len, [7]=ifaceHandleRep12d1,
// [8..11]=lastRid07First16B, [12..15]=lastOtherFirst16B
static uint32_t gHIDPkt[16] {};

// MBE2023TrackpadDiag:
// [0]=nubRegistered, [1]=viClientAttachedLive, [2]=viEventsSent, [3]=fallbackRid0cSent,
// [4]=lastContactCount, [5]=lastRawX, [6]=lastRawY, [7]=lastPhysBtn,
// [8]=maxRawXSeen, [9]=maxRawYSeen
static uint32_t gTrackpadDiag[10] {};

// MBE2023USBDiag:
// [0]=routedIfaceMask, [1]=routedDevMask, [2]=devReqHits, [3]=ifaceReqHits,
// [4]=rwBlocked, [5]=protoBlocked, [6]=idleFixed, [7]=initReplayCount,
// [8..11]=last4Reqs, [12..15]=initRets(idle0,get08,set0A,set0B)
static uint32_t gUSBDiag[16] {};

// MBE2023USBInitDetail:
// [0]=devStatBefore, [1]=clrRwRet, [2]=devStatAfter, [3]=ep81_83Stat,
// [4]=get02Ret, [5]=rep02Val, [6]=rep08Val, [7]=get09Ret,
// [8]=get09Xfer, [9]=initWIndex, [10]=set0A_altRet, [11]=set0B_altRet
static uint32_t gUSBInitDetail[12] {};
static uint8_t gRep09Buf[260] {};

// MBE2023USBTrace: first 16 USB setup packets on 12d1:10b8 (8 bytes each = 128B)
struct USBTraceEntry {
    uint8_t bmRequestType;
    uint8_t bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
} __attribute__((packed));
static USBTraceEntry gUSBTrace[16] {};
static uint32_t gUSBTraceCount = 0;

// MBE2023USBPipes: tracks up to 4 pipes opened on 12d1:10b8
// [0]=pipeHooksMask (1=copyPipe, 2=pipeIO), [1]=pipeCount, [2]=totalPipeIO, [3]=reserved
// For slot s in 0..3 at offset 4 + s*3: [0]=epAddr, [1]=ioCount, [2]=lastIORet
static uint32_t gUSBPipeDiag[16] {};
static void *gTrackedPipes[4] {};

static void *gLastInitDev = nullptr;
static volatile int32_t gInInitReplay = 0;
static bool gHotkeysOff = false;
static uint8_t gPrevKbdMods = 0;
static uint8_t gRemappedHold = 0; // 1=F7 Lock, 2=F8 Display

// Original function pointers
static mach_vm_address_t gOrgParseReportDesc = 0;
static mach_vm_address_t gOrgHandleRepTime = 0;
static mach_vm_address_t gOrgHandleRepAsync = 0;
static mach_vm_address_t gOrgIfaceHandleRep = 0;
static mach_vm_address_t gOrgUSBDevReqMem = 0;
static mach_vm_address_t gOrgUSBDevReqBuf = 0;
static mach_vm_address_t gOrgUSBDevReqAsyncMem = 0;
static mach_vm_address_t gOrgUSBDevReqAsyncBuf = 0;
static mach_vm_address_t gOrgDevDevReqAsyncBuf = 0;
static mach_vm_address_t gOrgDevDevReqAsyncMem = 0;
static mach_vm_address_t gOrgDevDevReqSyncBuf = 0;
static mach_vm_address_t gOrgDevDevReqSyncMem = 0;
static mach_vm_address_t gOrgUSBCopyPipe = 0;

struct USBSetupReq {
    uint8_t bmRequestType;
    uint8_t bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
} __attribute__((packed));

// Binary-verified VoodooInput 1.1.7 ABI (Apple Magic Trackpad 2 simulator)
static constexpr uint32_t kVoodooTrackpadMsg = 0x3039U;

struct VoodooDims {
    uint32_t x;
    uint32_t y;
    uint8_t pressure;
    uint8_t width;
    uint8_t pad[2];
};

struct VoodooTransducer {
    uint64_t timestamp;
    uint32_t fingerType;        // 2=Index, 3=Middle, 4=Ring, 5=Little, 1=Thumb
    uint32_t secondaryId;       // Contact ID (0..14)
    uint32_t type;              // 1 = Finger
    bool isValid;
    bool isPhysicalButtonDown;
    bool isTransducerActive;
    bool supportsPressure;
    VoodooDims currentCoordinates;
    VoodooDims previousCoordinates;
    uint32_t padTail[2];
};
static_assert(sizeof(VoodooTransducer) == 0x38, "VoodooInputTransducer must be 0x38 bytes");

struct VoodooEvent {
    uint8_t contact_count;
    uint8_t pad[7];
    uint64_t timestamp;
    VoodooTransducer transducers[10];
};
static_assert(offsetof(VoodooEvent, timestamp) == 0x08, "VoodooInputEvent timestamp offset");
static_assert(offsetof(VoodooEvent, transducers) == 0x10, "VoodooInputEvent transducers offset");

static IOService *gTrackpadNub = nullptr;
static thread_call_t gTrackpadNubTimer = nullptr;

// Trackpad finger state for clean VoodooInput touch-up transitions
struct ViFinger {
    bool active;
    uint8_t cid;
    uint32_t x;
    uint32_t y;
    uint32_t ftype;
};
static ViFinger gViPrev[5] {};
static bool gViPrevPhysBtn = false;

// Fallback RID 0x0C mouse+wheel+pan state (used only if VoodooInput is not attached)
static int gPadPrevN = 0;
static uint8_t gPadPrevCid = 0xFF;
static int gPadPrevX = 0;
static int gPadPrevY = 0;
static int gPadPrevCx = 0;
static int gPadPrevCy = 0;
static int gPadAccX = 0;
static int gPadAccY = 0;
static int gPadScrollAccX = 0;
static int gPadScrollAccY = 0;
static uint8_t gPadHeldBtn = 0;
static uint8_t gPadLastSentBtn = 0;
static bool gPadPrevPhysBtn = false;

static inline int8_t clampI8(int v) {
    return static_cast<int8_t>(v < -127 ? -127 : (v > 127 ? 127 : v));
}

static bool matchVidPidProps(IOService *svc, const char *vidKey, const char *pidKey) {
    if (!svc) return false;
    auto vid = OSDynamicCast(OSNumber, svc->getProperty(vidKey));
    auto pid = OSDynamicCast(OSNumber, svc->getProperty(pidKey));
    return vid && pid &&
           vid->unsigned32BitValue() == kHuaweiVid &&
           pid->unsigned32BitValue() == kHuaweiKbPid;
}

static bool isHuawei12d1USB(void *obj) {
    if (!obj) return false;
    auto svc = static_cast<IOService *>(obj);
    if (matchVidPidProps(svc, "idVendor", "idProduct")) return true;
    auto prov = svc->getProvider();
    return matchVidPidProps(prov, "idVendor", "idProduct");
}

static bool isHuawei12d1HID(void *obj) {
    if (!obj) return false;
    auto svc = static_cast<IOService *>(obj);
    if (matchVidPidProps(svc, "VendorID", "ProductID")) return true;
    if (matchVidPidProps(svc, "idVendor", "idProduct")) return true;
    auto prov = svc->getProvider();
    if (matchVidPidProps(prov, "idVendor", "idProduct")) return true;
    if (prov) {
        auto gp = prov->getProvider();
        if (matchVidPidProps(gp, "idVendor", "idProduct")) return true;
    }
    return false;
}

static void recordUSBTrace(const USBSetupReq *r) {
    if (!r) return;
    const uint32_t slot = __atomic_fetch_add(&gUSBTraceCount, 1, __ATOMIC_RELAXED);
    if (slot < 16U) {
        gUSBTrace[slot].bmRequestType = r->bmRequestType;
        gUSBTrace[slot].bRequest = r->bRequest;
        gUSBTrace[slot].wValue = r->wValue;
        gUSBTrace[slot].wIndex = r->wIndex;
        gUSBTrace[slot].wLength = r->wLength;
    }
}

static void recordRawDescriptor(const uint8_t *buf, size_t len) {
    if (!buf || len == 0) return;
    const uint32_t idx = __atomic_fetch_add(&gHIDDescMeta[0], 1, __ATOMIC_RELAXED);
    if (idx < 4U) {
        gHIDDescMeta[1 + idx] = static_cast<uint32_t>(len);
    }
    if (gHIDDescRaw0Len == 0) {
        const size_t copyLen = len < sizeof(gHIDDescRaw0) ? len : sizeof(gHIDDescRaw0);
        lilu_os_memcpy(gHIDDescRaw0, buf, copyLen);
        gHIDDescRaw0Len = static_cast<uint32_t>(copyLen);
    } else if (gHIDDescRaw1Len == 0 && len != gHIDDescRaw0Len) {
        const size_t copyLen = len < sizeof(gHIDDescRaw1) ? len : sizeof(gHIDDescRaw1);
        lilu_os_memcpy(gHIDDescRaw1, buf, copyLen);
        gHIDDescRaw1Len = static_cast<uint32_t>(copyLen);
    }
}

// Generic scanner + DRC RID 0x0C mouse upgrade
static bool patchHIDDescriptorBuf(uint8_t *buf, size_t len) {
    if (!buf || len < 4) return false;
    bool modified = false;

    // 1. Generic fix: Huawei firmware encodes Logical Maximum 255 as 1-byte signed 0x25 0xFF (-1 < 0),
    //    causing macOS IOHIDDevice::parseReportDescriptor to reject the entire collection.
    for (size_t i = 0; i + 3 < len; ++i) {
        if (buf[i] == 0x15 && buf[i + 1] == 0x00 && buf[i + 2] == 0x25 && buf[i + 3] == 0xFF) {
            buf[i + 3] = 0x7F;
            __atomic_fetch_add(&gHIDDiag[0], 1, __ATOMIC_RELAXED);
            modified = true;
        }
    }

    // 2. If exact DRC-WXX 679B descriptor with 62B RID 0x0C mouse at offset 126,
    //    upgrade RID 0x0C to 6B Mouse + Vertical Wheel + Horizontal AC Pan (fallback if VoodooInput absent).
    if (len == 679 &&
        buf[126] == 0x05 && buf[127] == 0x01 && buf[128] == 0x09 && buf[129] == 0x02 &&
        buf[130] == 0xA1 && buf[131] == 0x01 && buf[132] == 0x85 && buf[133] == 0x0C) {
        static constexpr uint8_t kRid0cPatch[62] {
            0x05, 0x01, 0x09, 0x02, 0xA1, 0x01,       // UsagePage(GD), Usage(Mouse), Coll(App)
            0x85, 0x0C,                               // ReportID(0x0C)
            0x09, 0x01, 0xA1, 0x00,                   // Usage(Pointer), Coll(Phys)
            0x05, 0x09, 0x19, 0x01, 0x29, 0x05,       // UsagePage(Button), Min(1), Max(5)
            0x15, 0x00, 0x25, 0x01,                   // LogMin(0), LogMax(1)
            0x75, 0x01, 0x95, 0x05, 0x81, 0x02,       // 5x1b Data,Var,Abs (Buttons)
            0x95, 0x03, 0x81, 0x01,                   // 3x1b Const (Pad)
            0x05, 0x01,                               // UsagePage(GD)
            0x09, 0x30, 0x09, 0x31, 0x09, 0x38,       // Usage(X), Usage(Y), Usage(Wheel)
            0x16, 0x81, 0xFF, 0x25, 0x7F,             // LogMin(-127), LogMax(127)
            0x75, 0x08, 0x95, 0x03, 0x81, 0x06,       // 3x8b Data,Var,Rel (dx, dy, wheel)
            0x05, 0x0C, 0x0A, 0x38, 0x02,             // UsagePage(Consumer), Usage(AC Pan)
            0x95, 0x01, 0x81, 0x06,                   // 1x8b Data,Var,Rel (ac_pan)
            0xC0, 0xC0                                // EndColl, EndColl
        };
        lilu_os_memcpy(buf + 126, kRid0cPatch, sizeof(kRid0cPatch));
        __atomic_fetch_add(&gHIDDiag[1], 1, __ATOMIC_RELAXED);
        modified = true;
    }

    return modified;
}

static bool patchHIDDescriptorMem(IOMemoryDescriptor *mem, size_t len) {
    if (!mem || len < 4 || len > 2048) return false;
    auto *tmp = static_cast<uint8_t *>(IOMalloc(len));
    if (!tmp) return false;
    bool modified = false;
    if (mem->readBytes(0, tmp, len) == len) {
        recordRawDescriptor(tmp, len);
        modified = patchHIDDescriptorBuf(tmp, len);
        if (modified) {
            mem->writeBytes(0, tmp, len);
        }
    }
    IOFree(tmp, len);
    return modified;
}

// Forward declarations for wrapped hooks
static IOReturn wrapHandleRepTime(void *dev, uint64_t ts, IOMemoryDescriptor *report, uint32_t rtype, uint32_t opts);
static IOReturn wrapDevDevReqSyncBuf(void *dev, IOService *client, void *req, void *buf, uint32_t &xfer, uint32_t timeout);

static IOReturn wrapParseReportDesc(void *dev, IOMemoryDescriptor *report, uint32_t options) {
    if (dev && report && isHuawei12d1HID(dev)) {
        const size_t len = static_cast<size_t>(report->getLength());
        __atomic_fetch_add(&gHIDDiag[6], 1, __ATOMIC_RELAXED);
        if (len >= 4 && len <= 2048) {
            auto *tmp = static_cast<uint8_t *>(IOMalloc(len));
            if (tmp) {
                if (report->readBytes(0, tmp, len) == len) {
                    recordRawDescriptor(tmp, len);

                    // Reshape IF0 Windows TouchScreen (364B on DRR-WXX 2023, or 483B with M-Pencil)
                    // into native macOS Absolute Mouse + Vertical Wheel + Horizontal AC Pan (RID 0x0E).
                    IOReturn touchRet = kIOReturnSuccess;
                    if (MBTouch::tryReshapeDescriptor(dev, tmp, len, options,
                                                      FunctionCast(wrapParseReportDesc, gOrgParseReportDesc),
                                                      &gHIDDiag[7], touchRet)) {
                        IOFree(tmp, len);
                        return touchRet;
                    }

                    const bool patched = patchHIDDescriptorBuf(tmp, len);
                    IOLog("MBE23: parseReportDescriptor 12d1:10b8 len=%lu patched=%d\n",
                          static_cast<unsigned long>(len), patched ? 1 : 0);
                    if (patched) {
                        report->writeBytes(0, tmp, len);
                        if (auto osd = OSData::withBytes(tmp, static_cast<unsigned int>(len))) {
                            static_cast<IOService *>(dev)->setProperty("ReportDescriptor", osd);
                            osd->release();
                            __atomic_fetch_add(&gHIDDiag[7], 1, __ATOMIC_RELAXED);
                        }
                    }
                }
                IOFree(tmp, len);
            }
        }
    }
    return FunctionCast(wrapParseReportDesc, gOrgParseReportDesc)(dev, report, options);
}

static void startTrackpadNubTick(thread_call_param_t, thread_call_param_t) {
    if (gTrackpadNub) return;
    auto plat = IOService::getPlatform();
    if (!plat) return;
    auto dict = OSDictionary::withCapacity(8);
    if (!dict) return;

    dict->setObject("VoodooInputSupported", kOSBooleanTrue);
    auto setU32 = [&](const char *k, uint32_t v) {
        if (auto n = OSNumber::withNumber(static_cast<unsigned long long>(v), 32)) {
            dict->setObject(k, n);
            n->release();
        }
    };
    setU32("IOFBTransform", 0);
    setU32("Logical Max X", 1480);
    setU32("Logical Max Y", 800);
    setU32("Physical Max X", 11250); // 112.50 mm
    setU32("Physical Max Y", 5510);  //  55.10 mm
    if (auto s = OSString::withCString("Huawei MateBook E Trackpad")) {
        dict->setObject("Product", s);
        s->release();
    }

    auto nub = new IOService;
    if (nub) {
        if (nub->init(dict)) {
            nub->setName("MBETrackpadNub");
            if (nub->attach(plat)) {
                nub->registerService();
                gTrackpadNub = nub;
                gTrackpadDiag[0] = 1;
                IOLog("MBE23: MBETrackpadNub registered for VoodooInput 1.1.7\n");
            } else {
                nub->release();
            }
        } else {
            nub->release();
        }
    }
    dict->release();
}

static bool translate12d1Report(void *dev, uint64_t ts, IOMemoryDescriptor *report, uint32_t rtype, uint32_t opts, IOReturn &outRet) {
    if (!dev || !report || rtype != 0) return false;
    if (!isHuawei12d1HID(dev)) return false;

    __atomic_fetch_add(&gHIDPkt[2], 1, __ATOMIC_RELAXED);
    const size_t len = static_cast<size_t>(report->getLength());
    if (len == 0 || len > 64) return false;

    uint8_t buf[64] {};
    if (report->readBytes(0, buf, len) != len) return false;

    uint32_t first16[4] {};
    const size_t copyLen = len < 16 ? len : 16;
    lilu_os_memcpy(first16, buf, copyLen);

    // OLED Touchscreen report (IF0): RID 0x01 (32B, 5-finger 25600x16000)
    // Delegated to MBTouch (full LnlI2CTouch v5.1 hybrid pointer + VoodooInput MT2 gesture engine)
    if (buf[0] == 0x01 && len >= 32) {
        if (MBTouch::tryHandleReport(dev, ts, report, rtype, opts, buf, len,
                                     FunctionCast(wrapHandleRepTime, gOrgHandleRepTime), outRet)) {
            return true;
        }
    }

    // Trackpad Precision Touchpad report: RID 0x07 (30B, 5-finger)
    if (buf[0] == 0x07 && len >= 30) {
        __atomic_fetch_add(&gHIDPkt[3], 1, __ATOMIC_RELAXED);
        gHIDPkt[5] = static_cast<uint32_t>(len);
        for (int i = 0; i < 4; ++i) gHIDPkt[8 + i] = first16[i];

        int n = 0;
        uint8_t cids[5] {};
        int fx[5] {}, fy[5] {};
        for (int k = 0; k < 5; ++k) {
            const size_t off = 1 + static_cast<size_t>(k) * 5;
            const bool conf = (buf[off] & 0x01) != 0;
            const bool tip  = (buf[off] & 0x02) != 0;
            if (tip && conf) {
                cids[n] = (buf[off] >> 2) & 0x0F;
                const uint32_t rawX = static_cast<uint32_t>(buf[off + 1] | (uint16_t(buf[off + 2]) << 8));
                const uint32_t rawY = static_cast<uint32_t>(buf[off + 3] | (uint16_t(buf[off + 4]) << 8));
                if (rawX > gTrackpadDiag[8]) gTrackpadDiag[8] = rawX;
                if (rawY > gTrackpadDiag[9]) gTrackpadDiag[9] = rawY;
                if (n == 0) {
                    gTrackpadDiag[5] = rawX;
                    gTrackpadDiag[6] = rawY;
                }
                fx[n] = static_cast<int>(rawX > 1480U ? 1480U : rawX);
                fy[n] = static_cast<int>(rawY > 800U ? 800U : rawY);
                ++n;
            }
        }
        const bool physBtn = (buf[29] & 0x01) != 0;
        gTrackpadDiag[4] = static_cast<uint32_t>(n);
        gTrackpadDiag[7] = physBtn ? 1U : 0U;

        // Primary path: Native Apple Magic Trackpad 2 via VoodooInput 1.1.7
        if (gTrackpadNub && gTrackpadNub->getClient() != nullptr) {
            VoodooEvent evt {};
            clock_get_uptime(&evt.timestamp);
            uint8_t cnt = 0;
            static constexpr uint32_t kFtypes[5] { 2, 3, 4, 5, 1 };
            ViFinger cur[5] {};
            for (int i = 0; i < n && cnt < 10; ++i) {
                uint32_t ft = kFtypes[i];
                for (int p = 0; p < 5; ++p) {
                    if (gViPrev[p].active && gViPrev[p].cid == cids[i]) {
                        ft = gViPrev[p].ftype;
                        break;
                    }
                }
                cur[i] = { true, cids[i], static_cast<uint32_t>(fx[i]), static_cast<uint32_t>(fy[i]), ft };
                auto &t = evt.transducers[cnt++];
                t.timestamp = evt.timestamp;
                t.fingerType = ft;
                t.secondaryId = cids[i];
                t.type = 1;
                t.isValid = true;
                t.isPhysicalButtonDown = physBtn;
                t.isTransducerActive = true;
                t.supportsPressure = false;
                t.currentCoordinates.x = static_cast<uint32_t>(fx[i]);
                t.currentCoordinates.y = static_cast<uint32_t>(fy[i]);
            }
            // Emit clean touch-up transitions for fingers that just lifted
            for (int p = 0; p < 5 && cnt < 10; ++p) {
                if (!gViPrev[p].active) continue;
                bool stillHere = false;
                for (int i = 0; i < n; ++i) {
                    if (cids[i] == gViPrev[p].cid) { stillHere = true; break; }
                }
                if (!stillHere) {
                    auto &t = evt.transducers[cnt++];
                    t.timestamp = evt.timestamp;
                    t.fingerType = gViPrev[p].ftype;
                    t.secondaryId = gViPrev[p].cid;
                    t.type = 1;
                    t.isValid = true;
                    t.isPhysicalButtonDown = physBtn;
                    t.isTransducerActive = false;
                    t.supportsPressure = false;
                    t.currentCoordinates.x = gViPrev[p].x;
                    t.currentCoordinates.y = gViPrev[p].y;
                }
            }
            for (int i = 0; i < 5; ++i) gViPrev[i] = cur[i];
            evt.contact_count = cnt;
            if (cnt == 0) evt.transducers[0].isPhysicalButtonDown = physBtn;
            if (cnt > 0 || physBtn != gViPrevPhysBtn) {
                gViPrevPhysBtn = physBtn;
                gTrackpadNub->messageClients(kVoodooTrackpadMsg, &evt);
                __atomic_fetch_add(&gTrackpadDiag[2], 1, __ATOMIC_RELAXED);
            }
            outRet = kIOReturnSuccess;
            return true;
        }

        // Fallback path if VoodooInput did not attach: translate to RID 0x0C mouse+wheel+pan
        if (physBtn && !gPadPrevPhysBtn) {
            if (n >= 2 || (n == 1 && fx[0] > 1050 && fy[0] > 550)) gPadHeldBtn = 2;
            else gPadHeldBtn = 1;
        } else if (!physBtn && gPadPrevPhysBtn) {
            gPadHeldBtn = 0;
        }
        gPadPrevPhysBtn = physBtn;

        int outDx = 0, outDy = 0, outWheel = 0, outPan = 0;
        if (gPadPrevN == 0 && n > 0) {
            gPadAccX = 0; gPadAccY = 0;
            gPadScrollAccX = 0; gPadScrollAccY = 0;
        }
        if (n == 1) {
            if (gPadPrevN == 1 && cids[0] == gPadPrevCid) {
                const int rdx = fx[0] - gPadPrevX;
                const int rdy = fy[0] - gPadPrevY;
                if (rdx > -260 && rdx < 260 && rdy > -260 && rdy < 260) {
                    gPadAccX += rdx * 14;
                    gPadAccY += rdy * 14;
                    outDx = gPadAccX / 10;
                    outDy = gPadAccY / 10;
                    gPadAccX -= outDx * 10;
                    gPadAccY -= outDy * 10;
                }
            } else {
                gPadAccX = 0; gPadAccY = 0;
            }
            gPadPrevCid = cids[0];
            gPadPrevX = fx[0];
            gPadPrevY = fy[0];
        } else if (n == 2) {
            const int cx = (fx[0] + fx[1]) / 2;
            const int cy = (fy[0] + fy[1]) / 2;
            if (gPadPrevN == 2) {
                const int dcx = cx - gPadPrevCx;
                const int dcy = cy - gPadPrevCy;
                if (dcx > -200 && dcx < 200 && dcy > -200 && dcy < 200) {
                    gPadScrollAccY += dcy;
                    gPadScrollAccX += dcx;
                    while (gPadScrollAccY >= 14)  { ++outWheel; gPadScrollAccY -= 14; }
                    while (gPadScrollAccY <= -14) { --outWheel; gPadScrollAccY += 14; }
                    while (gPadScrollAccX >= 18)  { --outPan;   gPadScrollAccX -= 18; }
                    while (gPadScrollAccX <= -18) { ++outPan;   gPadScrollAccX += 18; }
                }
            } else {
                gPadScrollAccX = 0; gPadScrollAccY = 0;
            }
            gPadPrevCx = cx;
            gPadPrevCy = cy;
        } else if (n == 0) {
            gPadPrevCid = 0xFF;
        }
        gPadPrevN = n;

        if (gPadHeldBtn != gPadLastSentBtn || outDx != 0 || outDy != 0 || outWheel != 0 || outPan != 0) {
            uint8_t out[64] {};
            out[0] = 0x0C;
            out[1] = gPadHeldBtn;
            out[2] = static_cast<uint8_t>(clampI8(outDx));
            out[3] = static_cast<uint8_t>(clampI8(outDy));
            out[4] = static_cast<uint8_t>(clampI8(outWheel));
            out[5] = static_cast<uint8_t>(clampI8(outPan));
            gPadLastSentBtn = gPadHeldBtn;
            report->writeBytes(0, out, len);
            __atomic_fetch_add(&gTrackpadDiag[3], 1, __ATOMIC_RELAXED);
            outRet = FunctionCast(wrapHandleRepTime, gOrgHandleRepTime)(dev, ts, report, rtype, opts);
        } else {
            outRet = kIOReturnSuccess;
        }
        return true;
    }

    // All other reports (keyboard keys, consumer/Fn keys, etc.): record telemetry first
    __atomic_fetch_add(&gHIDPkt[4], 1, __ATOMIC_RELAXED);
    gHIDPkt[6] = (uint32_t(buf[0]) << 16) | static_cast<uint32_t>(len & 0xFFFFU);
    for (int i = 0; i < 4; ++i) gHIDPkt[12 + i] = first16[i];

    // Huawei MateBook E 2023 (12d1:10b8) magnetic keyboard top-row hotkey translation (RID 0x02, 9B)
    // Disable via boot-arg: -mbe23nohotkeys
    if (!gHotkeysOff && buf[0] == 0x02 && len >= 9) {
        const uint8_t origMods = buf[1];
        const uint8_t origK0   = buf[3];
        const bool singleKey   = (buf[4] == 0 && buf[5] == 0 && buf[6] == 0 && buf[7] == 0 && buf[8] == 0);
        const uint8_t prevMods = gPrevKbdMods;
        gPrevKbdMods = origMods;

        // Swallow firmware dummy bytes: 0xB0 (Keypad 00 trailing Voice key) & 0x92 (LANG3 accompanying WMI F9/F10)
        if (origMods == 0x00 && singleKey && (origK0 == 0xB0 || origK0 == 0x92)) {
            outRet = kIOReturnSuccess;
            return true;
        }

        // Dedicated Voice key (between F6 & F7): sends Ctrl+Win+F18 (02 09 00 6d) -> Consumer Voice Command (0x00CF)
        if (origMods == 0x09 && origK0 == 0x6D && singleKey) {
            uint8_t cDown[3] { 0x03, 0xCF, 0x00 };
            uint8_t cUp[3]   { 0x03, 0x00, 0x00 };
            if (auto *md = IOBufferMemoryDescriptor::withBytes(cDown, sizeof(cDown), kIODirectionOut)) {
                (void)FunctionCast(wrapHandleRepTime, gOrgHandleRepTime)(dev, ts, md, rtype, opts);
                md->release();
            }
            if (auto *md = IOBufferMemoryDescriptor::withBytes(cUp, sizeof(cUp), kIODirectionOut)) {
                (void)FunctionCast(wrapHandleRepTime, gOrgHandleRepTime)(dev, ts + 10000000ULL, md, rtype, opts);
                md->release();
            }
            outRet = kIOReturnSuccess;
            return true;
        }

        bool rewrite = false;
        if (origMods == 0x00 && origK0 == 0x3C && singleKey) {
            // F3 (blank cap) -> Mission Control (Ctrl + Up Arrow)
            buf[1] = 0x01;
            buf[3] = 0x52;
            rewrite = true;
        } else if (prevMods == 0x00 && origMods == 0x08 && origK0 == 0x0F && singleKey) {
            // F7 (Lock icon): atomic Win+L from idle -> Lock Screen (Ctrl + Cmd + Q)
            // Leaves human Cmd+L (where prevMods == 0x08) completely untouched!
            buf[1] = 0x09;
            buf[3] = 0x14;
            gRemappedHold = 1;
            rewrite = true;
        } else if (prevMods == 0x00 && origMods == 0x08 && origK0 == 0x13 && singleKey) {
            // F8 (Display Switch icon): atomic Win+P from idle -> Mirror/Extend toggle (Cmd + F1)
            // Leaves human Cmd+P (where prevMods == 0x08) completely untouched!
            buf[1] = 0x08;
            buf[3] = 0x3A;
            gRemappedHold = 2;
            rewrite = true;
        } else if (gRemappedHold != 0 && origMods == 0x08 && origK0 == 0x00 && singleKey) {
            // Cleanly suppress bare Win/Cmd trailer when F7/F8 releases key before modifier
            buf[1] = 0x00;
            gRemappedHold = 0;
            rewrite = true;
        } else if (origMods == 0x00 && origK0 == 0x46 && singleKey) {
            // F11 (PrtSc) -> Area Screenshot (Shift + Cmd + 4)
            buf[1] = 0x0A;
            buf[3] = 0x21;
            rewrite = true;
        } else if (origMods == 0x02 && origK0 == 0x46 && singleKey) {
            // Shift + F11 (PrtSc) -> Full Screenshot (Shift + Cmd + 3)
            buf[1] = 0x0A;
            buf[3] = 0x20;
            rewrite = true;
        } else if (origMods == 0x00 && origK0 == 0x00) {
            gRemappedHold = 0;
        }

        if (rewrite) {
            report->writeBytes(0, buf, 9);
        }
    }
    return false;
}

static IOReturn wrapHandleRepTime(void *dev, uint64_t ts, IOMemoryDescriptor *report, uint32_t rtype, uint32_t opts) {
    __atomic_fetch_add(&gHIDPkt[0], 1, __ATOMIC_RELAXED);
    IOReturn tr = kIOReturnSuccess;
    if (translate12d1Report(dev, ts, report, rtype, opts, tr)) return tr;
    return FunctionCast(wrapHandleRepTime, gOrgHandleRepTime)(dev, ts, report, rtype, opts);
}

static IOReturn wrapHandleRepAsync(void *dev, uint64_t ts, IOMemoryDescriptor *report, uint32_t rtype, uint32_t opts, uint32_t timeout, void *comp) {
    __atomic_fetch_add(&gHIDPkt[1], 1, __ATOMIC_RELAXED);
    return FunctionCast(wrapHandleRepAsync, gOrgHandleRepAsync)(dev, ts, report, rtype, opts, timeout, comp);
}

static void wrapIfaceHandleRep(void *iface, uint64_t ts, IOMemoryDescriptor *report, uint32_t rtype, uint32_t opts) {
    if (isHuawei12d1HID(iface)) {
        __atomic_fetch_add(&gHIDPkt[7], 1, __ATOMIC_RELAXED);
    }
    FunctionCast(wrapIfaceHandleRep, gOrgIfaceHandleRep)(iface, ts, report, rtype, opts);
}

static void recordAndFixIfaceReq(void *iface, void *reqPtr) {
    if (!reqPtr || !isHuawei12d1USB(iface)) return;
    auto *r = static_cast<USBSetupReq *>(reqPtr);
    recordUSBTrace(r);
    const uint32_t idx = __atomic_fetch_add(&gUSBDiag[3], 1, __ATOMIC_RELAXED);
    gUSBDiag[8 + (idx & 3)] = (uint32_t(r->bmRequestType) << 24) | (uint32_t(r->bRequest) << 16) | uint32_t(r->wValue);

    // Never allow SET_PROTOCOL on 12d1:10b8; rewrite to SET_IDLE(0)
    if (r->bmRequestType == 0x21 && r->bRequest == 0x0B && r->wLength == 0) {
        r->bRequest = 0x0A;
        r->wValue = 0;
        __atomic_fetch_add(&gUSBDiag[5], 1, __ATOMIC_RELAXED);
        return;
    }
    // Force SET_IDLE duration = 0 (matches Linux usbhid)
    if (r->bmRequestType == 0x21 && r->bRequest == 0x0A && r->wValue != 0) {
        r->wValue = 0;
        __atomic_fetch_add(&gUSBDiag[6], 1, __ATOMIC_RELAXED);
    }
}

static bool isHidReportDescGet(const void *reqPtr) {
    if (!reqPtr) return false;
    auto *r = static_cast<const USBSetupReq *>(reqPtr);
    return r->bmRequestType == 0x81 && r->bRequest == 0x06 && ((r->wValue >> 8) == 0x22);
}

static IOReturn wrapUSBDevReqMem(void *iface, void *req, IOMemoryDescriptor *buf, uint32_t &transferred, uint32_t timeout) {
    const bool isTarget = isHuawei12d1USB(iface);
    const bool isRepDesc = isTarget && isHidReportDescGet(req);
    if (isTarget) recordAndFixIfaceReq(iface, req);
    const IOReturn r = FunctionCast(wrapUSBDevReqMem, gOrgUSBDevReqMem)(iface, req, buf, transferred, timeout);
    if (r == kIOReturnSuccess && isRepDesc && buf && transferred >= 4 && transferred <= 2048) {
        __atomic_fetch_add(&gHIDDiag[2], 1, __ATOMIC_RELAXED);
        patchHIDDescriptorMem(buf, transferred);
    }
    return r;
}

static IOReturn wrapUSBDevReqBuf(void *iface, void *req, void *buf, uint32_t &transferred, uint32_t timeout) {
    const bool isTarget = isHuawei12d1USB(iface);
    const bool isRepDesc = isTarget && isHidReportDescGet(req);
    if (isTarget) recordAndFixIfaceReq(iface, req);
    const IOReturn r = FunctionCast(wrapUSBDevReqBuf, gOrgUSBDevReqBuf)(iface, req, buf, transferred, timeout);
    if (r == kIOReturnSuccess && isRepDesc && buf && transferred >= 4 && transferred <= 2048) {
        __atomic_fetch_add(&gHIDDiag[3], 1, __ATOMIC_RELAXED);
        recordRawDescriptor(static_cast<const uint8_t *>(buf), transferred);
        patchHIDDescriptorBuf(static_cast<uint8_t *>(buf), transferred);
    }
    return r;
}

static IOReturn wrapUSBDevReqAsyncMem(void *iface, void *req, IOMemoryDescriptor *buf, void *comp, uint32_t timeout) {
    recordAndFixIfaceReq(iface, req);
    return FunctionCast(wrapUSBDevReqAsyncMem, gOrgUSBDevReqAsyncMem)(iface, req, buf, comp, timeout);
}

static IOReturn wrapUSBDevReqAsyncBuf(void *iface, void *req, void *buf, void *comp, uint32_t timeout) {
    recordAndFixIfaceReq(iface, req);
    return FunctionCast(wrapUSBDevReqAsyncBuf, gOrgUSBDevReqAsyncBuf)(iface, req, buf, comp, timeout);
}

static void *wrapUSBCopyPipe(void *iface, uint8_t addr) {
    void *pipe = FunctionCast(wrapUSBCopyPipe, gOrgUSBCopyPipe)(iface, addr);
    if (pipe && isHuawei12d1USB(iface)) {
        // Track up to 4 pipes for 12d1:10b8
        for (uint32_t s = 0; s < 4; ++s) {
            if (gTrackedPipes[s] == pipe || gUSBPipeDiag[4 + s * 3] == addr) {
                gTrackedPipes[s] = pipe;
                gUSBPipeDiag[4 + s * 3] = addr;
                return pipe;
            }
            if (gTrackedPipes[s] == nullptr) {
                gTrackedPipes[s] = pipe;
                gUSBPipeDiag[4 + s * 3] = addr;
                __atomic_fetch_add(&gUSBPipeDiag[1], 1, __ATOMIC_RELAXED);
                IOLog("MBE23: 12d1:10b8 copyPipe slot=%u ep=0x%02x\n", s, addr);
                return pipe;
            }
        }
    }
    return pipe;
}

static void recordAndFixDevReq(void *dev, IOService *client, void *reqPtr) {
    if (!reqPtr || !isHuawei12d1USB(dev)) return;
    if (__atomic_load_n(&gInInitReplay, __ATOMIC_ACQUIRE) != 0) return;

    auto *r = static_cast<USBSetupReq *>(reqPtr);
    recordUSBTrace(r);
    const uint32_t idx = __atomic_fetch_add(&gUSBDiag[2], 1, __ATOMIC_RELAXED);
    gUSBDiag[8 + (idx & 3)] = (uint32_t(r->bmRequestType) << 24) | (uint32_t(r->bRequest) << 16) | uint32_t(r->wValue);

    // Fix #1: NEVER send SET_FEATURE(DEVICE_REMOTE_WAKEUP) during active U0 enumeration!
    // Convert SET_FEATURE(RW=1) -> CLEAR_FEATURE(RW=1) in-place (safe for sync & async).
    if (r->bmRequestType == 0x00 && r->bRequest == 0x03 && r->wValue == 0x0001 && r->wIndex == 0 && r->wLength == 0) {
        r->bRequest = 0x01;
        __atomic_fetch_add(&gUSBDiag[4], 1, __ATOMIC_RELAXED);
        if (gDebugLog) IOLog("MBE23: 12d1:10b8 blocked SET_FEATURE(REMOTE_WAKEUP) -> CLEAR_FEATURE\n");
        return;
    }

    // Fix #2: Rewrite SET_PROTOCOL(1) -> SET_IDLE(0)
    if (r->bmRequestType == 0x21 && r->bRequest == 0x0B && r->wLength == 0) {
        r->bRequest = 0x0A;
        r->wValue = 0;
        __atomic_fetch_add(&gUSBDiag[5], 1, __ATOMIC_RELAXED);
        return;
    }

    // Fix #3: Force SET_IDLE(0) and replay Linux usbhid + hid-multitouch PTP activation
    // once per IOUSBHostDevice instance (automatically re-runs on magnetic detach/re-attach!).
    if (r->bmRequestType == 0x21 && r->bRequest == 0x0A) {
        if (r->wValue != 0) {
            r->wValue = 0;
            __atomic_fetch_add(&gUSBDiag[6], 1, __ATOMIC_RELAXED);
        }
        if (dev != gLastInitDev && dev && client && gOrgDevDevReqSyncBuf) {
            int32_t expected = 0;
            if (__atomic_compare_exchange_n(&gInInitReplay, &expected, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                gLastInitDev = dev;
                const uint16_t seenIf = r->wIndex;
                gUSBInitDetail[9] = seenIf;

                auto sendReq = [&](USBSetupReq &req, void *buf, uint32_t &xfer) -> IOReturn {
                    return FunctionCast(wrapDevDevReqSyncBuf, gOrgDevDevReqSyncBuf)(dev, client, &req, buf, xfer, 1000);
                };

                uint32_t xfer = 0;
                uint16_t st0 = 0xFFFF, st1 = 0xFFFF, ep81st = 0xFFFF, ep83st = 0xFFFF;
                USBSetupReq getDevSt { 0x80, 0x00, 0, 0, 2 };
                xfer = 0; sendReq(getDevSt, &st0, xfer); gUSBInitDetail[0] = st0;
                USBSetupReq clrRW { 0x00, 0x01, 1, 0, 0 };
                xfer = 0; gUSBInitDetail[1] = static_cast<uint32_t>(sendReq(clrRW, nullptr, xfer));
                xfer = 0; sendReq(getDevSt, &st1, xfer); gUSBInitDetail[2] = st1;

                USBSetupReq getEp81 { 0x82, 0x00, 0, 0x81, 2 };
                USBSetupReq getEp83 { 0x82, 0x00, 0, 0x83, 2 };
                xfer = 0; sendReq(getEp81, &ep81st, xfer);
                xfer = 0; sendReq(getEp83, &ep83st, xfer);
                gUSBInitDetail[3] = (uint32_t(ep83st) << 16) | ep81st;

                // Linux usbhid + hid-multitouch init sequence
                USBSetupReq idle0 { 0x21, 0x0A, 0x0000, 0, 0 };
                xfer = 0; gUSBDiag[12] = static_cast<uint32_t>(sendReq(idle0, nullptr, xfer));

                uint8_t rep02[2] {};
                USBSetupReq get02 { 0xA1, 0x01, 0x0302, 0, 2 };
                xfer = 0; gUSBInitDetail[4] = static_cast<uint32_t>(sendReq(get02, rep02, xfer));
                gUSBInitDetail[5] = (uint32_t(rep02[0]) << 8) | rep02[1];

                // Try PTP activation on IF2 (proven on DRC-WXX)
                uint8_t rep08[2] {};
                USBSetupReq get08 { 0xA1, 0x01, 0x0308, 2, 2 };
                xfer = 0; gUSBDiag[13] = static_cast<uint32_t>(sendReq(get08, rep08, xfer));
                gUSBInitDetail[6] = (uint32_t(rep08[0]) << 8) | rep08[1];

                USBSetupReq get09 { 0xA1, 0x01, 0x0309, 2, 257 };
                xfer = 0; gUSBInitDetail[7] = static_cast<uint32_t>(sendReq(get09, gRep09Buf, xfer));
                gUSBInitDetail[8] = xfer;

                uint8_t feat0A[2] { 0x0A, 0x03 };
                USBSetupReq set0A { 0x21, 0x09, 0x030A, 2, 2 };
                xfer = 0; gUSBDiag[14] = static_cast<uint32_t>(sendReq(set0A, feat0A, xfer));

                uint8_t feat0B[2] { 0x0B, 0x03 };
                USBSetupReq set0B { 0x21, 0x09, 0x030B, 2, 2 };
                xfer = 0; gUSBDiag[15] = static_cast<uint32_t>(sendReq(set0B, feat0B, xfer));

                // If 2023 keyboard exposes PTP on a different interface (e.g. IF1), try seenIf too when IF2 failed
                if (gUSBDiag[14] != kIOReturnSuccess && seenIf != 2 && seenIf <= 4) {
                    uint8_t alt0A[2] { 0x0A, 0x03 };
                    USBSetupReq reqAlt0A { 0x21, 0x09, 0x030A, seenIf, 2 };
                    xfer = 0; gUSBInitDetail[10] = static_cast<uint32_t>(sendReq(reqAlt0A, alt0A, xfer));
                    uint8_t alt0B[2] { 0x0B, 0x03 };
                    USBSetupReq reqAlt0B { 0x21, 0x09, 0x030B, seenIf, 2 };
                    xfer = 0; gUSBInitDetail[11] = static_cast<uint32_t>(sendReq(reqAlt0B, alt0B, xfer));
                }

                __atomic_fetch_add(&gUSBDiag[7], 1, __ATOMIC_RELAXED);
                IOLog("MBE23: 12d1:10b8 USB init replay #%u (seenIf=%u st=0x%x->0x%x set0A=0x%x set0B=0x%x)\n",
                      gUSBDiag[7], seenIf, st0, st1, gUSBDiag[14], gUSBDiag[15]);
                __atomic_store_n(&gInInitReplay, 0, __ATOMIC_RELEASE);
            }
        }
    }
}

static IOReturn wrapDevDevReqAsyncBuf(void *dev, IOService *client, void *req, void *buf, void *comp, uint32_t timeout) {
    recordAndFixDevReq(dev, client, req);
    return FunctionCast(wrapDevDevReqAsyncBuf, gOrgDevDevReqAsyncBuf)(dev, client, req, buf, comp, timeout);
}

static IOReturn wrapDevDevReqAsyncMem(void *dev, IOService *client, void *req, IOMemoryDescriptor *buf, void *comp, uint32_t timeout) {
    recordAndFixDevReq(dev, client, req);
    return FunctionCast(wrapDevDevReqAsyncMem, gOrgDevDevReqAsyncMem)(dev, client, req, buf, comp, timeout);
}

static IOReturn wrapDevDevReqSyncBuf(void *dev, IOService *client, void *req, void *buf, uint32_t &xfer, uint32_t timeout) {
    recordAndFixDevReq(dev, client, req);
    return FunctionCast(wrapDevDevReqSyncBuf, gOrgDevDevReqSyncBuf)(dev, client, req, buf, xfer, timeout);
}

static IOReturn wrapDevDevReqSyncMem(void *dev, IOService *client, void *req, IOMemoryDescriptor *buf, uint32_t &xfer, uint32_t timeout) {
    recordAndFixDevReq(dev, client, req);
    return FunctionCast(wrapDevDevReqSyncMem, gOrgDevDevReqSyncMem)(dev, client, req, buf, xfer, timeout);
}

// IORegistry serializers for live diagnostics
static bool serializeBytes(const void *ptr, size_t sz, OSSerialize *s) {
    auto d = OSData::withBytes(ptr, static_cast<unsigned int>(sz));
    if (!d) return false;
    const bool ok = d->serialize(s);
    d->release();
    return ok;
}

static bool serHIDDiag(void *, void *, OSSerialize *s) { return serializeBytes(gHIDDiag, sizeof(gHIDDiag), s); }
static bool serHIDDescMeta(void *, void *, OSSerialize *s) { return serializeBytes(gHIDDescMeta, sizeof(gHIDDescMeta), s); }
static bool serHIDDesc0(void *, void *, OSSerialize *s) { return serializeBytes(gHIDDescRaw0, gHIDDescRaw0Len ? gHIDDescRaw0Len : 4, s); }
static bool serHIDDesc1(void *, void *, OSSerialize *s) { return serializeBytes(gHIDDescRaw1, gHIDDescRaw1Len ? gHIDDescRaw1Len : 4, s); }
static bool serHIDPkt(void *, void *, OSSerialize *s) { return serializeBytes(gHIDPkt, sizeof(gHIDPkt), s); }
static bool serUSBDiag(void *, void *, OSSerialize *s) { return serializeBytes(gUSBDiag, sizeof(gUSBDiag), s); }
static bool serUSBInitDetail(void *, void *, OSSerialize *s) { return serializeBytes(gUSBInitDetail, sizeof(gUSBInitDetail), s); }
static bool serUSBTrace(void *, void *, OSSerialize *s) { return serializeBytes(gUSBTrace, sizeof(gUSBTrace), s); }
static bool serUSBPipes(void *, void *, OSSerialize *s) { return serializeBytes(gUSBPipeDiag, sizeof(gUSBPipeDiag), s); }
static bool serTrackpadDiag(void *, void *, OSSerialize *s) {
    gTrackpadDiag[1] = (gTrackpadNub && gTrackpadNub->getClient() != nullptr) ? 1U : 0U;
    return serializeBytes(gTrackpadDiag, sizeof(gTrackpadDiag), s);
}

static void publishDiagnostics() {
    auto root = IORegistryEntry::getRegistryRoot();
    if (!root) return;
    auto bind = [&](const char *name, OSSerializerCallback cb) {
        if (auto ser = OSSerializer::forTarget(nullptr, cb)) {
            root->setProperty(name, ser);
            ser->release();
        }
    };
    bind("MBE2023HIDDiag", serHIDDiag);
    bind("MBE2023HIDDescMeta", serHIDDescMeta);
    bind("MBE2023HIDDesc0", serHIDDesc0);
    bind("MBE2023HIDDesc1", serHIDDesc1);
    bind("MBE2023HIDPkt", serHIDPkt);
    bind("MBE2023TrackpadDiag", serTrackpadDiag);
    bind("MBE2023USBDiag", serUSBDiag);
    bind("MBE2023USBInitDetail", serUSBInitDetail);
    bind("MBE2023USBTrace", serUSBTrace);
    bind("MBE2023USBPipes", serUSBPipes);
}

static const char *kHIDPaths[] { "/System/Library/Extensions/IOHIDFamily.kext/Contents/MacOS/IOHIDFamily" };
static const char *kUSBPaths[] { "/System/Library/Extensions/IOUSBHostFamily.kext/Contents/MacOS/IOUSBHostFamily" };

static KernelPatcher::KextInfo kTargetKexts[] {
    { "com.apple.iokit.IOHIDFamily", kHIDPaths, 1, {true}, {}, KernelPatcher::KextInfo::Unloaded },
    { "com.apple.iokit.IOUSBHostFamily", kUSBPaths, 1, {true}, {}, KernelPatcher::KextInfo::Unloaded },
};

static void processKext(void *, KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size) {
    if (index == kTargetKexts[0].loadIndex) {
        KernelPatcher::RouteRequest r1("__ZN11IOHIDDevice21parseReportDescriptorEP18IOMemoryDescriptorj", wrapParseReportDesc, gOrgParseReportDesc);
        if (patcher.routeMultiple(index, &r1, 1, address, size)) gHIDDiag[4] |= 1U;
        patcher.clearError();

        KernelPatcher::RouteRequest r2("__ZN11IOHIDDevice20handleReportWithTimeEyP18IOMemoryDescriptor15IOHIDReportTypej", wrapHandleRepTime, gOrgHandleRepTime);
        if (patcher.routeMultiple(index, &r2, 1, address, size)) gHIDDiag[4] |= 2U;
        patcher.clearError();

        KernelPatcher::RouteRequest r3("__ZN11IOHIDDevice25handleReportWithTimeAsyncEyP18IOMemoryDescriptor15IOHIDReportTypejjP15IOHIDCompletion", wrapHandleRepAsync, gOrgHandleRepAsync);
        if (patcher.routeMultiple(index, &r3, 1, address, size)) gHIDDiag[4] |= 4U;
        patcher.clearError();

        KernelPatcher::RouteRequest r4("__ZN14IOHIDInterface12handleReportEyP18IOMemoryDescriptor15IOHIDReportTypej", wrapIfaceHandleRep, gOrgIfaceHandleRep);
        if (patcher.routeMultiple(index, &r4, 1, address, size)) gHIDDiag[4] |= 8U;
        patcher.clearError();

        IOLog("MBE23: IOHIDFamily routed mask=0x%x\n", gHIDDiag[4]);
    } else if (index == kTargetKexts[1].loadIndex) {
        KernelPatcher::RouteRequest u1("__ZN18IOUSBHostInterface13deviceRequestERN11StandardUSB13DeviceRequestEP18IOMemoryDescriptorRjj", wrapUSBDevReqMem, gOrgUSBDevReqMem);
        if (patcher.routeMultiple(index, &u1, 1, address, size)) { gHIDDiag[5] |= 1U; gUSBDiag[0] |= 1U; }
        patcher.clearError();

        KernelPatcher::RouteRequest u2("__ZN18IOUSBHostInterface13deviceRequestERN11StandardUSB13DeviceRequestEPvRjj", wrapUSBDevReqBuf, gOrgUSBDevReqBuf);
        if (patcher.routeMultiple(index, &u2, 1, address, size)) { gHIDDiag[5] |= 2U; gUSBDiag[0] |= 2U; }
        patcher.clearError();

        KernelPatcher::RouteRequest u3("__ZN18IOUSBHostInterface13deviceRequestERN11StandardUSB13DeviceRequestEP18IOMemoryDescriptorP19IOUSBHostCompletionj", wrapUSBDevReqAsyncMem, gOrgUSBDevReqAsyncMem);
        if (patcher.routeMultiple(index, &u3, 1, address, size)) gUSBDiag[0] |= 4U;
        patcher.clearError();

        KernelPatcher::RouteRequest u4("__ZN18IOUSBHostInterface13deviceRequestERN11StandardUSB13DeviceRequestEPvP19IOUSBHostCompletionj", wrapUSBDevReqAsyncBuf, gOrgUSBDevReqAsyncBuf);
        if (patcher.routeMultiple(index, &u4, 1, address, size)) gUSBDiag[0] |= 8U;
        patcher.clearError();

        KernelPatcher::RouteRequest d1("__ZN15IOUSBHostDevice13deviceRequestEP9IOServiceRN11StandardUSB13DeviceRequestEPvP19IOUSBHostCompletionj", wrapDevDevReqAsyncBuf, gOrgDevDevReqAsyncBuf);
        if (patcher.routeMultiple(index, &d1, 1, address, size)) gUSBDiag[1] |= 1U;
        patcher.clearError();

        KernelPatcher::RouteRequest d2("__ZN15IOUSBHostDevice13deviceRequestEP9IOServiceRN11StandardUSB13DeviceRequestEP18IOMemoryDescriptorP19IOUSBHostCompletionj", wrapDevDevReqAsyncMem, gOrgDevDevReqAsyncMem);
        if (patcher.routeMultiple(index, &d2, 1, address, size)) gUSBDiag[1] |= 2U;
        patcher.clearError();

        KernelPatcher::RouteRequest d3("__ZN15IOUSBHostDevice13deviceRequestEP9IOServiceRN11StandardUSB13DeviceRequestEPvRjj", wrapDevDevReqSyncBuf, gOrgDevDevReqSyncBuf);
        if (patcher.routeMultiple(index, &d3, 1, address, size)) gUSBDiag[1] |= 4U;
        patcher.clearError();

        KernelPatcher::RouteRequest d4("__ZN15IOUSBHostDevice13deviceRequestEP9IOServiceRN11StandardUSB13DeviceRequestEP18IOMemoryDescriptorRjj", wrapDevDevReqSyncMem, gOrgDevDevReqSyncMem);
        if (patcher.routeMultiple(index, &d4, 1, address, size)) gUSBDiag[1] |= 8U;
        patcher.clearError();

        KernelPatcher::RouteRequest p1("__ZN18IOUSBHostInterface8copyPipeEh", wrapUSBCopyPipe, gOrgUSBCopyPipe);
        if (patcher.routeMultiple(index, &p1, 1, address, size)) gUSBPipeDiag[0] |= 1U;
        patcher.clearError();

        // NOTE: Do NOT hook IOUSBHostPipe::io here — it was diagnostic-only and collides
        // with BTLEAdvFixup >= 0.9.1 (which aborts all USB hooks if IOUSBHostPipe::io has 0xE9).

        // Read-only lookup for MBXHCI cold-boot external port recovery (reuses this single
        // IOUSBHostFamily registration to avoid duplicate Lilu kinfo collisions).
        const auto fpSym = patcher.solveSymbol(index, "__ZN16AppleUSBHostPort10forcePowerENS_11tPowerStateEj");
        patcher.clearError();
        const auto rstSym = patcher.solveSymbol(index, "__ZN16AppleUSBHostPort5resetEjNS_37AppleUSBHostPortTerminateDeviceReasonE");
        patcher.clearError();
        MBXHCI::registerUsbHostPortSymbols(fpSym, rstSym);

        IOLog("MBE23: IOUSBHostFamily routed iface=0x%x dev=0x%x pipes=0x%x\n",
              gUSBDiag[0], gUSBDiag[1], gUSBPipeDiag[0]);
    }
}

} // namespace

void MBKeyboard::resetInitReplayState() {
    __atomic_store_n(&gLastInitDev, nullptr, __ATOMIC_RELEASE);
}

void MBKeyboard::init(bool debugLog) {
    gDebugLog = debugLog;
    char dummy[16];
    gHotkeysOff = PE_parse_boot_argn("-mbe23nohotkeys", dummy, sizeof(dummy));
    publishDiagnostics();

    lilu.onKextLoadForce(kTargetKexts, arrsize(kTargetKexts), processKext, nullptr);

    if (!gTrackpadNubTimer) {
        gTrackpadNubTimer = thread_call_allocate(startTrackpadNubTick, nullptr);
        if (gTrackpadNubTimer) {
            uint64_t deadline = 0;
            clock_interval_to_deadline(3000, kMillisecondScale, &deadline);
            thread_call_enter_delayed(gTrackpadNubTimer, deadline);
        }
    }
}
