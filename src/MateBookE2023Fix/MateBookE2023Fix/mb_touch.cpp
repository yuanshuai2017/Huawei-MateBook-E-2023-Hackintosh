//
//  mb_touch.cpp
//  MateBookE2023Fix
//
//  Huawei MateBook E 2023 (DRR-WXX) OLED Touchscreen (USB 12d1:10b8 IF0)
//  Full LnlI2CTouch v5.1 hybrid gesture engine + VoodooInput MT2 nub + sysctl controls.
//

#include "mb_touch.hpp"
#include "mb_touch_engine.hpp"

#include <Headers/kern_util.hpp>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSString.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

namespace {

static bool gTouchBootOff = false;
static bool gTouchNoMt2   = false;
static bool gDebugLog     = false;

// Live runtime sysctl tunables (matching LnlI2CTouch v5.1 defaults)
static int gTouchEnabled     = 1; // 1=enabled, 0=disabled
static int gMt2Enabled       = 1; // 1=VoodooInput native 2..5 finger gestures + iPad inertial scroll
static int gOneFingerScroll  = 1; // 1=iPad-style 1-finger inertial scroll, 0=classic 1-finger mouse drag
static int gRotation         = 0; // 0 / 90 / 180 / 270
static int gSwap90_270       = 0; // 0 / 1
static int gNaturalScroll    = 1; // 1=natural direction (wheel fallback when MT2 off)

static IOLock *gTouchLock = nullptr;
static IOService *gTouchMt2Nub = nullptr;
static thread_call_t gTouchMt2NubTimer = nullptr;

static mbtouch::TouchGestureEngine gEngine {};
static mbtouch::VoodooInputEvent gMt2ScratchEvt {}; // Protected by gTouchLock + serialized dispatch

// MBE2023TouchDiag (read-only IORegistry root property):
// [0]=if0DescPatched, [1]=if0DescOrigLen, [2]=if0DescNewLen, [3]=rid01Count,
// [4]=hidDispatched, [5]=mt2Dispatched, [6]=mt2NubReg|(mt2Client<<16),
// [7]=lastContacts, [8]=lastX, [9]=lastY,
// [10]=(dblSnapCnt<<16)|tapCnt, [11]=(twoFingerTapCnt<<16)|longPressCnt
static uint32_t gTouchDiag[12] {};

static uint64_t monotonicMs() {
    uint64_t abstime = 0, ns = 0;
    clock_get_uptime(&abstime);
    absolutetime_to_nanoseconds(abstime, &ns);
    return ns / 1000000ULL;
}

static bool isMt2Connected() {
    return gTouchMt2Nub != nullptr && gTouchMt2Nub->getClient() != nullptr;
}

static void startTouchMt2NubTick(thread_call_param_t, thread_call_param_t) {
    if (gTouchBootOff || gTouchNoMt2 || gTouchMt2Nub) return;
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
    setU32("Logical Max X", mbtouch::kMbeMaxX);
    setU32("Logical Max Y", mbtouch::kMbeMaxY);
    // 160.00 mm x 100.00 mm (0.01 mm units, exact 16:10 Magic Trackpad 2 proportions from LnlI2CTouch)
    setU32("Physical Max X", 16000);
    setU32("Physical Max Y", 10000);
    if (auto s = OSString::withCString("Huawei MateBook E Touchscreen")) {
        dict->setObject("Product", s);
        s->release();
    }

    auto nub = new IOService;
    if (nub) {
        if (nub->init(dict)) {
            nub->setName("MBETouchMt2Nub");
            if (nub->attach(plat)) {
                nub->registerService();
                gTouchMt2Nub = nub;
                gTouchDiag[6] |= 1U;
                IOLog("MBE23: MBETouchMt2Nub registered for VoodooInput (25600x16000 -> 160x100mm)\n");
            } else {
                nub->release();
            }
        } else {
            nub->release();
        }
    }
    dict->release();
}

// ---- sysctl debug.mbetouch.* ----

static int sysctlMbeTouchInfo(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    char buf[384] {};
    const int voodoo = isMt2Connected() ? 1 : 0;
    uint32_t tap = 0, dbl = 0, lp = 0, tf = 0;
    if (gTouchLock) {
        IOLockLock(gTouchLock);
        tap = gEngine.tapCount;
        dbl = gEngine.dblSnapCount;
        lp  = gEngine.longPressCount;
        tf  = gEngine.twoFingerTapCount;
        IOLockUnlock(gTouchLock);
    }
    snprintf(buf, sizeof(buf),
             "enabled=%d desc=%u(%u->%uB) pkt=%u hid=%u mt2=%d(nub=%d voodoo=%d cnt=%u) "
             "1fscroll=%d nat=%d rot=%d swap=%d tap=%u dbl=%u lp=%u 2ftap=%u",
             gTouchEnabled, gTouchDiag[0], gTouchDiag[1], gTouchDiag[2],
             gTouchDiag[3], gTouchDiag[4], gMt2Enabled,
             gTouchMt2Nub ? 1 : 0, voodoo, gTouchDiag[5],
             gOneFingerScroll, gNaturalScroll, gRotation, gSwap90_270,
             tap, dbl, lp, tf);
    return sysctl_handle_string(oidp, buf, sizeof(buf), req);
}

static int sysctlMbeTouchEnabled(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = gTouchEnabled;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    gTouchEnabled = v ? 1 : 0;
    return 0;
}

static int sysctlMbeTouchMt2(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = gMt2Enabled;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    gMt2Enabled = v ? 1 : 0;
    return 0;
}

static int sysctlMbeTouchOneFingerScroll(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = gOneFingerScroll;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    gOneFingerScroll = v ? 1 : 0;
    return 0;
}

static int sysctlMbeTouchRot(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = gRotation;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    if (v != 0 && v != 90 && v != 180 && v != 270) return EINVAL;
    gRotation = v;
    return 0;
}

static int sysctlMbeTouchSwap(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = gSwap90_270;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    gSwap90_270 = v ? 1 : 0;
    return 0;
}

static int sysctlMbeTouchNatScroll(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = gNaturalScroll;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    gNaturalScroll = v ? 1 : 0;
    return 0;
}

SYSCTL_NODE(_debug, OID_AUTO, mbetouch, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "MateBook E 2023 OLED touchscreen");
SYSCTL_PROC(_debug_mbetouch, OID_AUTO, info, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlMbeTouchInfo, "A", "OLED touchscreen status & gesture stats");
SYSCTL_PROC(_debug_mbetouch, OID_AUTO, enabled, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, sysctlMbeTouchEnabled, "I", "Enable OLED touchscreen dispatch (0/1)");
SYSCTL_PROC(_debug_mbetouch, OID_AUTO, mt2, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, sysctlMbeTouchMt2, "I", "Enable native VoodooInput MT2 multi-finger gestures (0/1)");
SYSCTL_PROC(_debug_mbetouch, OID_AUTO, one_finger_scroll, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, sysctlMbeTouchOneFingerScroll, "I", "iPad 1-finger inertial scroll (1=iPad scroll, 0=mouse drag)");
SYSCTL_PROC(_debug_mbetouch, OID_AUTO, rotation, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, sysctlMbeTouchRot, "I", "Display rotation angle (0/90/180/270)");
SYSCTL_PROC(_debug_mbetouch, OID_AUTO, swap_90_270, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, sysctlMbeTouchSwap, "I", "Swap 90/270 touch rotation mapping (0/1)");
SYSCTL_PROC(_debug_mbetouch, OID_AUTO, natural_scroll, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, sysctlMbeTouchNatScroll, "I", "Natural scroll direction for wheel fallback (0/1)");

static bool serTouchDiag(void *, void *, OSSerialize *s) {
    const uint32_t nubFlag = gTouchMt2Nub ? 1U : 0U;
    const uint32_t cliFlag = isMt2Connected() ? 1U : 0U;
    gTouchDiag[6] = nubFlag | (cliFlag << 16);
    auto d = OSData::withBytes(gTouchDiag, sizeof(gTouchDiag));
    if (!d) return false;
    const bool ok = d->serialize(s);
    d->release();
    return ok;
}

} // namespace

void MBTouch::init(bool debugLog) {
    gDebugLog = debugLog;
    gTouchBootOff = checkKernelArgument("-mbe23-no-touch");
    gTouchNoMt2   = checkKernelArgument("-mbe23-no-touch-mt2");
    if (checkKernelArgument("-mbe23-touch-mouse")) {
        gOneFingerScroll = 0;
    }

    gTouchLock = IOLockAlloc();

    if (auto root = IORegistryEntry::getRegistryRoot()) {
        if (auto ser = OSSerializer::forTarget(nullptr, serTouchDiag)) {
            root->setProperty("MBE2023TouchDiag", ser);
            ser->release();
        }
    }

    sysctl_register_oid(&sysctl__debug_mbetouch);
    sysctl_register_oid(&sysctl__debug_mbetouch_info);
    sysctl_register_oid(&sysctl__debug_mbetouch_enabled);
    sysctl_register_oid(&sysctl__debug_mbetouch_mt2);
    sysctl_register_oid(&sysctl__debug_mbetouch_one_finger_scroll);
    sysctl_register_oid(&sysctl__debug_mbetouch_rotation);
    sysctl_register_oid(&sysctl__debug_mbetouch_swap_90_270);
    sysctl_register_oid(&sysctl__debug_mbetouch_natural_scroll);

    if (!gTouchBootOff && !gTouchNoMt2 && !gTouchMt2NubTimer) {
        gTouchMt2NubTimer = thread_call_allocate(startTouchMt2NubTick, nullptr);
        if (gTouchMt2NubTimer) {
            uint64_t deadline = 0;
            clock_interval_to_deadline(3200, kMillisecondScale, &deadline);
            thread_call_enter_delayed(gTouchMt2NubTimer, deadline);
        }
    }

    IOLog("MBE23: MBTouch init (off=%d noMt2=%d 1fscroll=%d)\n",
          gTouchBootOff ? 1 : 0, gTouchNoMt2 ? 1 : 0, gOneFingerScroll);
}

bool MBTouch::isTouchScreenIf0Desc(const uint8_t *buf, size_t len) {
    return buf && len >= 64 &&
           buf[0] == 0x05 && buf[1] == 0x0D &&
           buf[2] == 0x09 && buf[3] == 0x04 &&
           buf[4] == 0xA1 && buf[5] == 0x01;
}

__attribute__((noinline))
bool MBTouch::tryReshapeDescriptor(void *dev, const uint8_t *raw, size_t len, uint32_t options,
                                   ParseReportDescFn orgFn, uint32_t *setPropCounter, IOReturn &outRet) {
    if (gTouchBootOff || !dev || !orgFn || !isTouchScreenIf0Desc(raw, len)) return false;

    static constexpr uint8_t kIf0AbsMouse[75] {
        0x05, 0x01, 0x09, 0x02, 0xA1, 0x01,             // UsagePage(GD), Usage(Mouse), Coll(App)
        0x85, mbtouch::kTouchOutReportId,               // ReportID(0x0E)
        0x09, 0x01, 0xA1, 0x00,                         // Usage(Pointer), Coll(Phys)
        0x05, 0x09, 0x19, 0x01, 0x29, 0x03,             // UsagePage(Button), Min(1), Max(3)
        0x15, 0x00, 0x25, 0x01,                         // LogMin(0), LogMax(1)
        0x75, 0x01, 0x95, 0x03, 0x81, 0x02,             // 3x1b Data,Var,Abs (Buttons)
        0x95, 0x05, 0x81, 0x01,                         // 5x1b Const (Pad)
        0x05, 0x01,                                     // UsagePage(GD)
        0x15, 0x00, 0x26, 0x00, 0x64,                   // LogMin(0), LogMax(25600)
        0x75, 0x10, 0x95, 0x01, 0x09, 0x30, 0x81, 0x02, // 1x16b X (Abs)
        0x26, 0x80, 0x3E, 0x09, 0x31, 0x81, 0x02,       // LogMax(16000), 1x16b Y (Abs)
        0x09, 0x38,                                     // Usage(Wheel)
        0x15, 0x81, 0x25, 0x7F,                         // LogMin(-127), LogMax(127)
        0x75, 0x08, 0x95, 0x01, 0x81, 0x06,             // 1x8b Wheel (Rel)
        0x05, 0x0C, 0x0A, 0x38, 0x02, 0x81, 0x06,       // Consumer / AC Pan (Rel)
        0xC0, 0xC0                                      // EndColl, EndColl
    };

    uint8_t reshaped[194] {};
    size_t newLen = sizeof(kIf0AbsMouse);
    lilu_os_memcpy(reshaped, kIf0AbsMouse, sizeof(kIf0AbsMouse));
    if (len == 483 &&
        raw[364] == 0x05 && raw[365] == 0x0D &&
        raw[366] == 0x09 && raw[367] == 0x02) {
        lilu_os_memcpy(reshaped + sizeof(kIf0AbsMouse), raw + 364, 119);
        newLen = sizeof(kIf0AbsMouse) + 119;
    }

    __atomic_fetch_add(&gTouchDiag[0], 1, __ATOMIC_RELAXED);
    gTouchDiag[1] = static_cast<uint32_t>(len);
    gTouchDiag[2] = static_cast<uint32_t>(newLen);
    IOLog("MBE23: parseReportDescriptor 12d1:10b8 IF0 TouchScreen %luB -> %luB AbsMouse(RID 0x0E)\n",
          static_cast<unsigned long>(len), static_cast<unsigned long>(newLen));

    if (auto osd = OSData::withBytes(reshaped, static_cast<unsigned int>(newLen))) {
        static_cast<IOService *>(dev)->setProperty("ReportDescriptor", osd);
        osd->release();
        if (setPropCounter) __atomic_fetch_add(setPropCounter, 1, __ATOMIC_RELAXED);
    }
    if (auto md = IOBufferMemoryDescriptor::withBytes(reshaped, newLen, kIODirectionOut)) {
        md->prepare(kIODirectionOut);
        outRet = orgFn(dev, md, options);
        md->complete(kIODirectionOut);
        md->release();
        return true;
    }
    return false;
}

__attribute__((noinline))
bool MBTouch::tryHandleReport(void *dev, uint64_t ts, IOMemoryDescriptor *report, uint32_t rtype, uint32_t opts,
                              const uint8_t *buf, size_t len, HandleReportTimeFn orgFn, IOReturn &outRet) {
    if (gTouchBootOff || !dev || !report || !orgFn || !buf || len < 32 || buf[0] != 0x01U) return false;

    __atomic_fetch_add(&gTouchDiag[3], 1, __ATOMIC_RELAXED);

    mbtouch::TouchFrame tf {};
    if (!mbtouch::parseUsbTouchReport(buf, len, &tf)) return false;

    mbtouch::PointerHidReport outReps[3] {};
    unsigned nOut = 0;
    bool hasMt2Evt = false;
    const bool mt2Active = (gMt2Enabled != 0) && isMt2Connected();
    uint64_t nowAbs = 0;
    clock_get_uptime(&nowAbs);
    const uint64_t nowMs = monotonicMs();

    if (gTouchLock) IOLockLock(gTouchLock);
    if (gTouchEnabled != 0) {
        nOut = gEngine.processTouch(tf, nowMs, nowAbs, gRotation, gSwap90_270 != 0,
                                    gNaturalScroll != 0, mt2Active, gOneFingerScroll != 0,
                                    outReps, 3, &gMt2ScratchEvt, &hasMt2Evt);
    } else if (gEngine.hasActiveMt2()) {
        hasMt2Evt = gEngine.buildMt2LiftOff(nowAbs, &gMt2ScratchEvt);
        gEngine.reset();
    }
    gTouchDiag[7] = tf.activeCount;
    gTouchDiag[8] = gEngine.lastX;
    gTouchDiag[9] = gEngine.lastY;
    gTouchDiag[10] = (gEngine.dblSnapCount << 16) | (gEngine.tapCount & 0xFFFFU);
    gTouchDiag[11] = (gEngine.twoFingerTapCount << 16) | (gEngine.longPressCount & 0xFFFFU);

    // Send MT2 event while gMt2ScratchEvt is valid (VoodooInput::message copies synchronously)
    // Wait: copy pointer locally and dispatch outside lock only if we copy the event; to keep stack
    // tiny (< 1024B), allocate? No — heap alloc on every 100Hz frame is wasteful.
    // Instead, VoodooInput::messageClients does NOT re-enter MBTouch::tryHandleReport, so keeping
    // a tiny 64B stack + dispatching MT2 under a separate non-sleeping path or unlocking first?
    // Even safer: copy gMt2ScratchEvt onto local stack inside this dedicated noinline function!
    // sizeof(VoodooInputEvent) == 576B, leaving > 350B headroom under 1024B!
    mbtouch::VoodooInputEvent localMt2 {};
    if (hasMt2Evt) {
        lilu_os_memcpy(&localMt2, &gMt2ScratchEvt, sizeof(localMt2));
    }
    if (gTouchLock) IOLockUnlock(gTouchLock);

    outRet = kIOReturnSuccess;
    if (nOut > 0) {
        uint8_t raw[64] {};
        for (unsigned i = 0; i < nOut; ++i) {
            // Give synthetic tap / right-click button-down -> button-up a realistic 6 ms press duration
            // so macOS WindowServer & Electron apps (e.g. Finder & titlebar double-click) never coalesce 0-us clicks!
            if (i > 0 && outReps[i - 1].buttons != 0 && outReps[i].buttons == 0) {
                IOSleep(6);
            }
            memset(raw, 0, sizeof(raw));
            mbtouch::encodePointerReport(outReps[i], raw);
            uint64_t repTs = ts;
            if (i > 0) clock_get_uptime(&repTs);
            report->writeBytes(0, raw, len);
            outRet = orgFn(dev, repTs, report, rtype, opts);
            __atomic_fetch_add(&gTouchDiag[4], 1, __ATOMIC_RELAXED);
        }
    }

    if (hasMt2Evt && gTouchMt2Nub && gTouchMt2Nub->getClient() != nullptr) {
        gTouchMt2Nub->messageClients(mbtouch::kIOMessageVoodooInputMessage, &localMt2);
        __atomic_fetch_add(&gTouchDiag[5], 1, __ATOMIC_RELAXED);
    }

    return true;
}
