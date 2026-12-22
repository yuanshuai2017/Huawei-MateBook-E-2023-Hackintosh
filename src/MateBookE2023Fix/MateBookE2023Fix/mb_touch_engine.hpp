//
//  mb_touch_engine.hpp
//  MateBookE2023Fix
//
//  Pure C++17 (host-testable, zero kernel header dependencies) hybrid touchscreen
//  decoder & multi-touch gesture engine for Huawei MateBook E 2023 (DRR-WXX)
//  USB 12d1:10b8 IF0 OLED Touchscreen (25600 x 16000, 271 x 170 mm).
//
//  Full 1:1 port of LnlI2CTouch v5.1 TouchGestureEngine:
//  - Hardware Tip && Confidence palm/bezel rejection on IF0 RID 0x01 (32B, 5-finger)
//  - 450 ms / ~7.4 mm double-tap & triple-tap coordinate snapping + Tap-and-Drag
//  - iPad-style 1-finger inertial rubber-band scroll (via synthetic 2-finger MT2)
//    with runtime toggle back to classic mouse 1-finger drag
//  - Pause (>= 230 ms) then drag, Tap-and-Drag, and 650 ms long-press right-click
//  - Native 2..5 finger Magic Trackpad 2 gestures via VoodooInput (pinch, scroll,
//    Mission Control, Spaces, Show Desktop, synced with System Settings -> Trackpad)
//  - Live 4-way display rotation coordinate mapping (0 / 90 / 180 / 270 deg)
//

#ifndef MB_TOUCH_ENGINE_HPP
#define MB_TOUCH_ENGINE_HPP

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace mbtouch {

static constexpr uint16_t kMbeMaxX = 25600U;
static constexpr uint16_t kMbeMaxY = 16000U;
static constexpr uint8_t  kTouchOutReportId = 0x0EU; // Matches kIf0AbsMouse RID 0x0E

// Binary-verified VoodooInput 1.1.6 / 1.1.7 ABI (Apple Magic Trackpad 2 simulator)
static constexpr uint32_t kIOMessageVoodooInputMessage = 0x3039U;
static constexpr uint8_t  kVoodooInputMaxTransducers   = 10U;

enum VoodooMt2FingerType : uint32_t {
    kMt2FingerUndef  = 0,
    kMt2FingerThumb  = 1,
    kMt2FingerIndex  = 2,
    kMt2FingerMiddle = 3,
    kMt2FingerRing   = 4,
    kMt2FingerLittle = 5,
};

enum VoodooTransducerType : uint32_t {
    kVoodooTransducerNone   = 0,
    kVoodooTransducerFinger = 1,
    kVoodooTransducerStylus = 2,
};

struct VoodooInputCoordinates {
    uint32_t x;
    uint32_t y;
    uint8_t  pressure;
    uint8_t  width;
    uint8_t  pad[2];
};

struct VoodooInputTransducer {
    uint64_t timestamp;
    uint32_t fingerType;
    uint32_t secondaryId;
    uint32_t type;
    bool     isValid;
    bool     isPhysicalButtonDown;
    bool     isTransducerActive;
    bool     supportsPressure;
    VoodooInputCoordinates currentCoordinates;
    VoodooInputCoordinates previousCoordinates;
    uint64_t reserved;
};

struct VoodooInputEvent {
    uint8_t  contact_count;
    uint8_t  pad[7];
    uint64_t timestamp;
    VoodooInputTransducer transducers[kVoodooInputMaxTransducers];
};

static_assert(sizeof(VoodooInputCoordinates) == 12, "VoodooInputCoordinates size mismatch");
static_assert(sizeof(VoodooInputTransducer) == 0x38, "VoodooInputTransducer size mismatch");
static_assert(offsetof(VoodooInputTransducer, currentCoordinates) == 0x18, "currentCoordinates offset");
static_assert(offsetof(VoodooInputTransducer, previousCoordinates) == 0x24, "previousCoordinates offset");
static_assert(offsetof(VoodooInputEvent, contact_count) == 0x00, "contact_count offset");
static_assert(offsetof(VoodooInputEvent, timestamp) == 0x08, "timestamp offset");
static_assert(offsetof(VoodooInputEvent, transducers) == 0x10, "transducers offset");

static inline uint32_t defaultMt2FingerType(unsigned index) {
    static constexpr uint32_t kCycle[5] = {
        kMt2FingerIndex, kMt2FingerMiddle, kMt2FingerRing, kMt2FingerLittle, kMt2FingerThumb
    };
    return kCycle[index % 5U];
}

static inline uint16_t rdLe16(const uint8_t *p) {
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8));
}

// 4-way normalized [0 .. maxX] x [0 .. maxY] touchscreen coordinate rotation
static inline void rotateTouchCoord(int deg, bool swap90_270, uint32_t x, uint32_t y,
                                    uint32_t maxX, uint32_t maxY, uint32_t *outX, uint32_t *outY) {
    if (!maxX || !maxY) { *outX = x; *outY = y; return; }
    if (x > maxX) x = maxX;
    if (y > maxY) y = maxY;
    int eff = deg;
    if (swap90_270) {
        if (eff == 90) eff = 270;
        else if (eff == 270) eff = 90;
    }
    switch (eff) {
    case 90:
        *outX = static_cast<uint32_t>((static_cast<uint64_t>(maxY - y) * maxX + maxY / 2) / maxY);
        *outY = static_cast<uint32_t>((static_cast<uint64_t>(x) * maxY + maxX / 2) / maxX);
        break;
    case 180:
        *outX = maxX - x;
        *outY = maxY - y;
        break;
    case 270:
        *outX = static_cast<uint32_t>((static_cast<uint64_t>(y) * maxX + maxY / 2) / maxY);
        *outY = static_cast<uint32_t>((static_cast<uint64_t>(maxX - x) * maxY + maxX / 2) / maxX);
        break;
    default:
        *outX = x;
        *outY = y;
        break;
    }
}

struct TouchContact {
    bool     tip;
    bool     confidence;
    uint8_t  id;
    uint16_t x;
    uint16_t y;
};

struct TouchFrame {
    TouchContact contacts[5];
    uint8_t      activeCount;
    uint8_t      reportedCount;
};

// Parse Huawei 12d1:10b8 IF0 TouchScreen Report ID 0x01 (32 bytes, 5 finger slots x 6 bytes + contactCount)
// Verified against actual MateBook E 2023 364B IF0 HID descriptor & live Windows 11 Raw Input captures:
//   buf[0]     = 0x01 (Report ID)
//   buf[1+k*6] = flags (bit0 = Tip Switch 0x42, bit1 = Confidence 0x47)
//   buf[2+k*6] = Contact ID (0x51)
//   buf[3..4+k*6] = X (uint16_le, 0..25600)
//   buf[5..6+k*6] = Y (uint16_le, 0..16000)
//   buf[31]    = Contact Count (0x54)
static inline bool parseUsbTouchReport(const uint8_t *buf, size_t len, TouchFrame *out) {
    if (!buf || !out || len < 32 || buf[0] != 0x01U) return false;
    out->activeCount = 0;
    out->reportedCount = buf[31];
    for (unsigned k = 0; k < 5U; ++k) {
        const uint8_t *s = buf + 1U + k * 6U;
        const uint8_t flags = s[0];
        const bool tip  = (flags & 0x01U) != 0;
        const bool conf = (flags & 0x02U) != 0;
        // Enforce hardware Confidence bit for palm/bezel rejection (verified: real touches are 0x03)
        if (tip && conf) {
            TouchContact &c = out->contacts[out->activeCount++];
            c.tip = true;
            c.confidence = true;
            c.id = s[1];
            uint16_t x = rdLe16(s + 2);
            uint16_t y = rdLe16(s + 4);
            if (x > kMbeMaxX) x = kMbeMaxX;
            if (y > kMbeMaxY) y = kMbeMaxY;
            c.x = x;
            c.y = y;
        }
    }
    return true;
}

// Output HID report for reshaped IF0 Absolute Pointer + 2-Axis Scroll (RID 0x0E, 8 bytes)
struct PointerHidReport {
    uint8_t  reportId;  // kTouchOutReportId (0x0E)
    uint8_t  buttons;   // bit0=Left, bit1=Right, bit2=Middle
    uint16_t x;         // 0 .. kMbeMaxX (25600)
    uint16_t y;         // 0 .. kMbeMaxY (16000)
    int8_t   wheel;     // vertical scroll (-127..127)
    int8_t   pan;       // horizontal AC Pan (-127..127)
};

static inline void encodePointerReport(const PointerHidReport &r, uint8_t out[8]) {
    out[0] = r.reportId;
    out[1] = r.buttons;
    out[2] = static_cast<uint8_t>(r.x & 0xFFU);
    out[3] = static_cast<uint8_t>(r.x >> 8);
    out[4] = static_cast<uint8_t>(r.y & 0xFFU);
    out[5] = static_cast<uint8_t>(r.y >> 8);
    out[6] = static_cast<uint8_t>(r.wheel);
    out[7] = static_cast<uint8_t>(r.pan);
}

// Hybrid macOS pointer + native MT2 gesture engine (calibrated for 25600 x 16000 12.6" OLED)
class TouchGestureEngine {
public:
    enum Mode : uint8_t {
        kIdle = 0,
        kSinglePending,      // finger down: cursor positioned without premature click
        kSingleDrag,         // active left-button drag
        kSingleScroll,       // iPad-style 1-finger inertial scroll (synthetic 2-finger MT2 or wheel fallback)
        kSingleLongPressed,  // held still >= 650 ms -> fired clean right-click
        kTwoFinger,          // fallback 2+ fingers when MT2 disabled/disconnected
        kMt2Gesture,         // native VoodooInput MT2 multi-finger gesture (2..5 fingers)
        kSuppressUntilLift,  // trailing finger after multi-finger gesture lifted
    };

    struct TrackedMt2Finger {
        uint8_t  id;
        uint32_t fingerType;
        uint32_t x;
        uint32_t y;
    };

    static constexpr uint8_t  kSynthScrollId0 = 13U;
    static constexpr uint8_t  kSynthScrollId1 = 14U;
    static constexpr uint32_t kSynthHalfGap   = 1244U; // 2488 units (~15.5 mm on 160x100mm virtual MT2)
    static constexpr uint32_t kSynthMarginX   = 1960U;
    static constexpr uint32_t kSynthMarginY   = 1070U;

    Mode     mode = kIdle;
    uint64_t downTimeMs = 0;
    uint32_t anchorX = 0, anchorY = 0;
    uint32_t lastX = kMbeMaxX / 2, lastY = kMbeMaxY / 2;
    int32_t  scrollAccX = 0, scrollAccY = 0;
    int32_t  totalTwoFingerMove = 0;
    uint8_t  primaryId = 0xFF;

    // Double-tap snap & Tap-and-Drag memory
    uint64_t lastTapUpMs = 0;
    uint32_t lastTapX = 0, lastTapY = 0;
    bool     tapDragArmed = false;

    TrackedMt2Finger mt2Prev[kVoodooInputMaxTransducers] = {};
    uint8_t mt2PrevCount = 0;

    // Live gesture telemetry counters
    uint32_t tapCount = 0;
    uint32_t dblSnapCount = 0;
    uint32_t longPressCount = 0;
    uint32_t twoFingerTapCount = 0;

    void reset() {
        mode = kIdle;
        downTimeMs = 0;
        scrollAccX = scrollAccY = 0;
        totalTwoFingerMove = 0;
        primaryId = 0xFF;
        tapDragArmed = false;
        mt2PrevCount = 0;
    }

    bool hasActiveMt2() const { return mt2PrevCount > 0; }

    static uint32_t clampU32(uint32_t v, uint32_t lo, uint32_t hi) {
        return v < lo ? lo : (v > hi ? hi : v);
    }

    static int32_t iabs32(int32_t v) { return v < 0 ? -v : v; }

    void emitSynthTwoFingerMt2(uint32_t rx, uint32_t ry, uint64_t nowAbs, VoodooInputEvent *mt2Out) {
        const uint32_t cx = clampU32(rx, kSynthMarginX, kMbeMaxX - kSynthMarginX);
        const uint32_t cy = clampU32(ry, kSynthMarginY, kMbeMaxY - kSynthMarginY);
        const uint32_t x0 = cx - kSynthHalfGap;
        const uint32_t x1 = cx + kSynthHalfGap;

        uint32_t prevX0 = x0, prevY0 = cy, prevX1 = x1, prevY1 = cy;
        for (uint8_t p = 0; p < mt2PrevCount; ++p) {
            if (mt2Prev[p].id == kSynthScrollId0) { prevX0 = mt2Prev[p].x; prevY0 = mt2Prev[p].y; }
            else if (mt2Prev[p].id == kSynthScrollId1) { prevX1 = mt2Prev[p].x; prevY1 = mt2Prev[p].y; }
        }

        memset(mt2Out, 0, sizeof(*mt2Out));
        mt2Out->timestamp = nowAbs;
        mt2Out->contact_count = 2;

        VoodooInputTransducer &t0 = mt2Out->transducers[0];
        t0.timestamp = nowAbs;
        t0.fingerType = kMt2FingerIndex;
        t0.secondaryId = kSynthScrollId0;
        t0.type = kVoodooTransducerFinger;
        t0.isValid = true;
        t0.isTransducerActive = true;
        t0.currentCoordinates.x = x0;
        t0.currentCoordinates.y = cy;
        t0.previousCoordinates.x = prevX0;
        t0.previousCoordinates.y = prevY0;

        VoodooInputTransducer &t1 = mt2Out->transducers[1];
        t1.timestamp = nowAbs;
        t1.fingerType = kMt2FingerMiddle;
        t1.secondaryId = kSynthScrollId1;
        t1.type = kVoodooTransducerFinger;
        t1.isValid = true;
        t1.isTransducerActive = true;
        t1.currentCoordinates.x = x1;
        t1.currentCoordinates.y = cy;
        t1.previousCoordinates.x = prevX1;
        t1.previousCoordinates.y = prevY1;

        mt2Prev[0] = { kSynthScrollId0, kMt2FingerIndex, x0, cy };
        mt2Prev[1] = { kSynthScrollId1, kMt2FingerMiddle, x1, cy };
        mt2PrevCount = 2;
    }

    bool buildMt2LiftOff(uint64_t nowAbs, VoodooInputEvent *mt2Out) {
        if (!mt2Out || mt2PrevCount == 0) return false;
        memset(mt2Out, 0, sizeof(*mt2Out));
        mt2Out->timestamp = nowAbs;
        const uint8_t cnt = (mt2PrevCount <= kVoodooInputMaxTransducers) ? mt2PrevCount : kVoodooInputMaxTransducers;
        mt2Out->contact_count = cnt;
        for (uint8_t i = 0; i < cnt; ++i) {
            VoodooInputTransducer &t = mt2Out->transducers[i];
            t.timestamp = nowAbs;
            t.fingerType = mt2Prev[i].fingerType;
            t.secondaryId = mt2Prev[i].id;
            t.type = kVoodooTransducerFinger;
            t.isValid = true;
            t.isPhysicalButtonDown = false;
            t.isTransducerActive = false;
            t.supportsPressure = false;
            t.currentCoordinates.x = mt2Prev[i].x;
            t.currentCoordinates.y = mt2Prev[i].y;
            t.previousCoordinates = t.currentCoordinates;
        }
        mt2PrevCount = 0;
        return true;
    }

    unsigned processTouch(const TouchFrame &f, uint64_t nowMs, uint64_t nowAbs, int rotDeg, bool swap90_270,
                          bool naturalScroll, bool mt2Enabled, bool oneFingerScroll,
                          PointerHidReport *out, unsigned maxOut,
                          VoodooInputEvent *mt2Out, bool *hasMt2Out) {
        if (hasMt2Out) *hasMt2Out = false;
        if (!out || maxOut == 0) return 0;
        unsigned nOut = 0;

        if (f.activeCount == 0) {
            if (mode == kMt2Gesture || mode == kSingleScroll) {
                if (mt2Out && hasMt2Out && buildMt2LiftOff(nowAbs, mt2Out)) {
                    *hasMt2Out = true;
                }
                lastTapUpMs = 0;
            } else if (mode == kSinglePending) {
                const uint64_t dwell = (nowMs >= downTimeMs) ? (nowMs - downTimeMs) : 0;
                const uint64_t minDwell = tapDragArmed ? 0ULL : 8ULL;
                if (dwell >= minDwell && dwell <= 450ULL && maxOut >= 2) {
                    out[nOut++] = { kTouchOutReportId, 0x01, static_cast<uint16_t>(anchorX), static_cast<uint16_t>(anchorY), 0, 0 };
                    out[nOut++] = { kTouchOutReportId, 0x00, static_cast<uint16_t>(anchorX), static_cast<uint16_t>(anchorY), 0, 0 };
                    lastTapUpMs = nowMs;
                    lastTapX = anchorX;
                    lastTapY = anchorY;
                    ++tapCount;
                }
            } else if (mode == kSingleDrag) {
                out[nOut++] = { kTouchOutReportId, 0x00, static_cast<uint16_t>(lastX), static_cast<uint16_t>(lastY), 0, 0 };
                lastTapUpMs = 0;
            } else if (mode == kTwoFinger) {
                if (nowMs >= downTimeMs && (nowMs - downTimeMs) <= 280ULL && totalTwoFingerMove < 310 && maxOut >= 2) {
                    out[nOut++] = { kTouchOutReportId, 0x02, static_cast<uint16_t>(lastX), static_cast<uint16_t>(lastY), 0, 0 };
                    out[nOut++] = { kTouchOutReportId, 0x00, static_cast<uint16_t>(lastX), static_cast<uint16_t>(lastY), 0, 0 };
                    ++twoFingerTapCount;
                }
                lastTapUpMs = 0;
            }
            reset();
            return nOut;
        }

        if (f.activeCount == 1) {
            if (mode == kMt2Gesture) {
                if (mt2Out && hasMt2Out && buildMt2LiftOff(nowAbs, mt2Out)) {
                    *hasMt2Out = true;
                }
                mode = kSuppressUntilLift;
                lastTapUpMs = 0;
                return 0;
            }

            uint32_t rx = 0, ry = 0;
            rotateTouchCoord(rotDeg, swap90_270, f.contacts[0].x, f.contacts[0].y,
                             kMbeMaxX, kMbeMaxY, &rx, &ry);

            if (mode == kIdle) {
                mode = kSinglePending;
                downTimeMs = nowMs;
                primaryId = f.contacts[0].id;
                // Double-tap coordinate snap & Tap-and-Drag window (450 ms, <= 622 units / ~6.6 mm Manhattan)
                const int32_t tapDist = iabs32(static_cast<int32_t>(rx) - static_cast<int32_t>(lastTapX)) +
                                        iabs32(static_cast<int32_t>(ry) - static_cast<int32_t>(lastTapY));
                tapDragArmed = (lastTapUpMs != 0 && nowMs >= lastTapUpMs && (nowMs - lastTapUpMs) <= 450ULL && tapDist <= 622);
                if (tapDragArmed) {
                    rx = lastTapX;
                    ry = lastTapY;
                    ++dblSnapCount;
                }
                anchorX = lastX = rx;
                anchorY = lastY = ry;
                out[nOut++] = { kTouchOutReportId, 0x00, static_cast<uint16_t>(rx), static_cast<uint16_t>(ry), 0, 0 };
                return nOut;
            }
            if (mode == kSinglePending) {
                lastX = rx;
                lastY = ry;
                const int32_t dist = iabs32(static_cast<int32_t>(rx) - static_cast<int32_t>(anchorX)) +
                                     iabs32(static_cast<int32_t>(ry) - static_cast<int32_t>(anchorY));
                const uint64_t dwell = (nowMs >= downTimeMs) ? (nowMs - downTimeMs) : 0;
                const int32_t moveThresh = tapDragArmed ? 375 : 300;
                if (dist > moveThresh) {
                    const bool wantDrag = (!oneFingerScroll) || tapDragArmed || (dwell >= 230ULL);
                    if (wantDrag && dwell >= 30ULL) {
                        mode = kSingleDrag;
                        lastTapUpMs = 0;
                        out[nOut++] = { kTouchOutReportId, 0x01, static_cast<uint16_t>(anchorX), static_cast<uint16_t>(anchorY), 0, 0 };
                        if (maxOut >= 2) {
                            out[nOut++] = { kTouchOutReportId, 0x01, static_cast<uint16_t>(rx), static_cast<uint16_t>(ry), 0, 0 };
                        }
                        return nOut;
                    }
                    if (!wantDrag && dwell >= 16ULL) {
                        mode = kSingleScroll;
                        lastTapUpMs = 0;
                        scrollAccX = scrollAccY = 0;
                        if (mt2Enabled && mt2Out && hasMt2Out) {
                            emitSynthTwoFingerMt2(rx, ry, nowAbs, mt2Out);
                            *hasMt2Out = true;
                        }
                        return 0;
                    }
                }
                if (dwell >= 650ULL && maxOut >= 2) {
                    mode = kSingleLongPressed;
                    lastTapUpMs = 0;
                    ++longPressCount;
                    out[nOut++] = { kTouchOutReportId, 0x02, static_cast<uint16_t>(anchorX), static_cast<uint16_t>(anchorY), 0, 0 };
                    out[nOut++] = { kTouchOutReportId, 0x00, static_cast<uint16_t>(anchorX), static_cast<uint16_t>(anchorY), 0, 0 };
                    return nOut;
                }
                return 0;
            }
            if (mode == kSingleScroll) {
                const int32_t dx = static_cast<int32_t>(rx) - static_cast<int32_t>(lastX);
                const int32_t dy = static_cast<int32_t>(ry) - static_cast<int32_t>(lastY);
                lastX = rx;
                lastY = ry;
                if (mt2Enabled && mt2Out && hasMt2Out) {
                    emitSynthTwoFingerMt2(rx, ry, nowAbs, mt2Out);
                    *hasMt2Out = true;
                    return 0;
                }
                constexpr int32_t kScrollStep = 160;
                scrollAccX += dx;
                scrollAccY += dy;
                int32_t vTicks = scrollAccY / kScrollStep;
                int32_t hTicks = scrollAccX / kScrollStep;
                scrollAccY -= vTicks * kScrollStep;
                scrollAccX -= hTicks * kScrollStep;
                if (!naturalScroll) { vTicks = -vTicks; hTicks = -hTicks; }
                if (vTicks > 15) vTicks = 15; else if (vTicks < -15) vTicks = -15;
                if (hTicks > 15) hTicks = 15; else if (hTicks < -15) hTicks = -15;
                if ((vTicks != 0 || hTicks != 0) && nOut < maxOut) {
                    out[nOut++] = { kTouchOutReportId, 0x00, static_cast<uint16_t>(anchorX), static_cast<uint16_t>(anchorY),
                                    static_cast<int8_t>(vTicks), static_cast<int8_t>(hTicks) };
                }
                return nOut;
            }
            if (mode == kSingleDrag) {
                lastX = rx;
                lastY = ry;
                out[nOut++] = { kTouchOutReportId, 0x01, static_cast<uint16_t>(rx), static_cast<uint16_t>(ry), 0, 0 };
                return nOut;
            }
            return 0;
        }

        // 2+ fingers: native VoodooInput MT2 multi-touch gestures
        if (mt2Enabled && mt2Out && hasMt2Out) {
            if (mode == kSingleDrag) {
                out[nOut++] = { kTouchOutReportId, 0x00, static_cast<uint16_t>(lastX), static_cast<uint16_t>(lastY), 0, 0 };
            }
            const bool hadMt2 = (mode == kMt2Gesture || mode == kSingleScroll);
            mode = kMt2Gesture;
            lastTapUpMs = 0;
            if (!hadMt2) {
                downTimeMs = nowMs;
                mt2PrevCount = 0;
            }

            memset(mt2Out, 0, sizeof(*mt2Out));
            mt2Out->timestamp = nowAbs;

            const uint8_t curCount = (f.activeCount <= kVoodooInputMaxTransducers)
                                     ? f.activeCount : kVoodooInputMaxTransducers;
            TrackedMt2Finger nextPrev[kVoodooInputMaxTransducers] = {};
            uint8_t nextPrevCount = 0;
            uint8_t outIdx = 0;

            for (uint8_t i = 0; i < curCount; ++i) {
                uint32_t rx = 0, ry = 0;
                rotateTouchCoord(rotDeg, swap90_270, f.contacts[i].x, f.contacts[i].y,
                                 kMbeMaxX, kMbeMaxY, &rx, &ry);

                uint32_t prevX = rx, prevY = ry;
                uint32_t ftype = defaultMt2FingerType(i);
                for (uint8_t p = 0; p < mt2PrevCount; ++p) {
                    if (mt2Prev[p].id == f.contacts[i].id) {
                        prevX = mt2Prev[p].x;
                        prevY = mt2Prev[p].y;
                        ftype = mt2Prev[p].fingerType;
                        break;
                    }
                }

                VoodooInputTransducer &t = mt2Out->transducers[outIdx++];
                t.timestamp = nowAbs;
                t.fingerType = ftype;
                t.secondaryId = f.contacts[i].id;
                t.type = kVoodooTransducerFinger;
                t.isValid = true;
                t.isPhysicalButtonDown = false;
                t.isTransducerActive = true;
                t.supportsPressure = false;
                t.currentCoordinates.x = rx;
                t.currentCoordinates.y = ry;
                t.previousCoordinates.x = prevX;
                t.previousCoordinates.y = prevY;

                nextPrev[nextPrevCount++] = { f.contacts[i].id, ftype, rx, ry };
            }

            for (uint8_t p = 0; p < mt2PrevCount && outIdx < kVoodooInputMaxTransducers; ++p) {
                bool stillDown = false;
                for (uint8_t i = 0; i < curCount; ++i) {
                    if (f.contacts[i].id == mt2Prev[p].id) { stillDown = true; break; }
                }
                if (!stillDown) {
                    VoodooInputTransducer &t = mt2Out->transducers[outIdx++];
                    t.timestamp = nowAbs;
                    t.fingerType = mt2Prev[p].fingerType;
                    t.secondaryId = mt2Prev[p].id;
                    t.type = kVoodooTransducerFinger;
                    t.isValid = true;
                    t.isPhysicalButtonDown = false;
                    t.isTransducerActive = false;
                    t.supportsPressure = false;
                    t.currentCoordinates.x = mt2Prev[p].x;
                    t.currentCoordinates.y = mt2Prev[p].y;
                    t.previousCoordinates = t.currentCoordinates;
                }
            }

            mt2Out->contact_count = outIdx;
            for (uint8_t i = 0; i < nextPrevCount; ++i) mt2Prev[i] = nextPrev[i];
            mt2PrevCount = nextPrevCount;
            *hasMt2Out = (outIdx > 0);
            return nOut;
        }

        // Fallback when MT2 bridge is disabled/unavailable
        uint32_t rx0 = 0, ry0 = 0, rx1 = 0, ry1 = 0;
        rotateTouchCoord(rotDeg, swap90_270, f.contacts[0].x, f.contacts[0].y,
                         kMbeMaxX, kMbeMaxY, &rx0, &ry0);
        rotateTouchCoord(rotDeg, swap90_270, f.contacts[1].x, f.contacts[1].y,
                         kMbeMaxX, kMbeMaxY, &rx1, &ry1);
        const uint32_t cx = (rx0 + rx1) / 2;
        const uint32_t cy = (ry0 + ry1) / 2;

        if (mode != kTwoFinger) {
            if (mode == kSingleDrag) {
                out[nOut++] = { kTouchOutReportId, 0x00, static_cast<uint16_t>(lastX), static_cast<uint16_t>(lastY), 0, 0 };
            }
            mode = kTwoFinger;
            downTimeMs = nowMs;
            anchorX = lastX = cx;
            anchorY = lastY = cy;
            scrollAccX = scrollAccY = 0;
            totalTwoFingerMove = 0;
            return nOut;
        }

        const int32_t dx = static_cast<int32_t>(cx) - static_cast<int32_t>(lastX);
        const int32_t dy = static_cast<int32_t>(cy) - static_cast<int32_t>(lastY);
        lastX = cx;
        lastY = cy;
        totalTwoFingerMove += iabs32(dx) + iabs32(dy);

        constexpr int32_t kScrollStep = 180;
        scrollAccX += dx;
        scrollAccY += dy;
        int32_t vTicks = scrollAccY / kScrollStep;
        int32_t hTicks = scrollAccX / kScrollStep;
        scrollAccY -= vTicks * kScrollStep;
        scrollAccX -= hTicks * kScrollStep;
        if (!naturalScroll) { vTicks = -vTicks; hTicks = -hTicks; }
        if (vTicks > 15) vTicks = 15; else if (vTicks < -15) vTicks = -15;
        if (hTicks > 15) hTicks = 15; else if (hTicks < -15) hTicks = -15;

        if ((vTicks != 0 || hTicks != 0) && nOut < maxOut) {
            out[nOut++] = { kTouchOutReportId, 0x00, static_cast<uint16_t>(cx), static_cast<uint16_t>(cy),
                            static_cast<int8_t>(vTicks), static_cast<int8_t>(hTicks) };
        }
        return nOut;
    }
};

} // namespace mbtouch

#endif // MB_TOUCH_ENGINE_HPP
