#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../MateBookE2023Fix/mb_touch_engine.hpp"

using namespace mbtouch;

static int gPassed = 0;
static int gFailed = 0;

#define CHECK(cond, msg) do { \
    if (cond) { ++gPassed; } \
    else { ++gFailed; std::fprintf(stderr, "[FAIL] line %d: %s\n", __LINE__, (msg)); } \
} while (0)

static void makeUsbPkt(uint8_t out[32], int n, const uint8_t flags[5], const uint8_t ids[5],
                       const uint16_t xs[5], const uint16_t ys[5]) {
    std::memset(out, 0, 32);
    out[0] = 0x01;
    for (int i = 0; i < n && i < 5; ++i) {
        uint8_t *s = out + 1 + i * 6;
        s[0] = flags[i];
        s[1] = ids[i];
        s[2] = static_cast<uint8_t>(xs[i] & 0xFF);
        s[3] = static_cast<uint8_t>(xs[i] >> 8);
        s[4] = static_cast<uint8_t>(ys[i] & 0xFF);
        s[5] = static_cast<uint8_t>(ys[i] >> 8);
    }
    out[31] = static_cast<uint8_t>(n);
}

int main() {
    // 1. Live Windows 11 captured packet from MateBook E 2023 12d1:10b8 IF0
    {
        const uint8_t livePkt[32] = {
            0x01, 0x03, 0x01, 0x5C, 0x28, 0x75, 0x13,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x01
        };
        TouchFrame tf {};
        CHECK(parseUsbTouchReport(livePkt, sizeof(livePkt), &tf), "live Win11 IF0 packet parses");
        CHECK(tf.activeCount == 1 && tf.contacts[0].id == 1 && tf.contacts[0].x == 0x285C && tf.contacts[0].y == 0x1375,
              "live Win11 IF0 X=10332 Y=4981 decoded exactly");
    }

    // 2. Palm rejection (Tip=1, Confidence=0) and Lift-off (Tip=0, Confidence=1)
    {
        uint8_t pkt[32];
        const uint8_t fl[5] = { 0x01, 0x02, 0x03, 0, 0 };
        const uint8_t ids[5] = { 1, 2, 3, 0, 0 };
        const uint16_t xs[5] = { 1000, 2000, 3000, 0, 0 };
        const uint16_t ys[5] = { 1000, 2000, 3000, 0, 0 };
        makeUsbPkt(pkt, 3, fl, ids, xs, ys);
        TouchFrame tf {};
        CHECK(parseUsbTouchReport(pkt, 32, &tf), "mixed flags packet parses");
        CHECK(tf.activeCount == 1 && tf.contacts[0].id == 3 && tf.contacts[0].x == 3000,
              "only Tip&&Confidence contact accepted (palm & lift-off filtered)");
    }

    // 3. Double-tap coordinate snap (second tap 5 mm away snaps to exact 1st tap pixel)
    {
        TouchGestureEngine eng;
        PointerHidReport reps[3] {};
        VoodooInputEvent mt2 {};
        bool hasMt2 = false;
        TouchFrame down1 {}, up {};
        down1.activeCount = 1;
        down1.contacts[0] = { true, true, 1, 12000, 8000 };

        unsigned n = eng.processTouch(down1, 100, 100000000ULL, 0, false, true, true, true, reps, 3, &mt2, &hasMt2);
        CHECK(n == 1 && reps[0].reportId == 0x0E && reps[0].buttons == 0 && reps[0].x == 12000 && reps[0].y == 8000,
              "tap1 down positions cursor without premature click");

        n = eng.processTouch(up, 150, 150000000ULL, 0, false, true, true, true, reps, 3, &mt2, &hasMt2);
        CHECK(n == 2 && reps[0].buttons == 1 && reps[1].buttons == 0 && reps[0].x == 12000 && reps[1].x == 12000,
              "tap1 lift emits Down+Up at exact anchor");

        // Second tap 200 ms later, offset by (+250, -200) -> Manhattan 450 <= 622
        TouchFrame down2 {};
        down2.activeCount = 1;
        down2.contacts[0] = { true, true, 2, 12250, 7800 };
        n = eng.processTouch(down2, 350, 350000000ULL, 0, false, true, true, true, reps, 3, &mt2, &hasMt2);
        CHECK(n == 1 && reps[0].x == 12000 && reps[0].y == 8000 && eng.dblSnapCount == 1,
              "tap2 snaps to exact tap1 pixel (12000, 8000)");

        n = eng.processTouch(up, 355, 355000000ULL, 0, false, true, true, true, reps, 3, &mt2, &hasMt2);
        CHECK(n == 2 && reps[0].buttons == 1 && reps[1].buttons == 0 && reps[0].x == 12000 && reps[0].y == 8000,
              "brisk tap2 lift (5 ms dwell) emits exact double-click at snapped anchor");
    }

    // 4. iPad 1-finger inertial scroll -> synthetic 2-finger MT2 + clean lift-off
    {
        TouchGestureEngine eng;
        PointerHidReport reps[3] {};
        VoodooInputEvent mt2 {};
        bool hasMt2 = false;
        TouchFrame f {}, up {};
        f.activeCount = 1;
        f.contacts[0] = { true, true, 1, 10000, 8000 };
        eng.processTouch(f, 100, 100000000ULL, 0, false, true, true, true, reps, 3, &mt2, &hasMt2);

        f.contacts[0].y = 8500; // moved 500 > 300 within 40 ms -> iPad scroll!
        unsigned n = eng.processTouch(f, 140, 140000000ULL, 0, false, true, true, true, reps, 3, &mt2, &hasMt2);
        CHECK(n == 0 && hasMt2 && mt2.contact_count == 2 && eng.mode == TouchGestureEngine::kSingleScroll,
              "quick 1-finger swipe enters iPad synthetic 2-finger MT2 scroll");

        n = eng.processTouch(up, 180, 180000000ULL, 0, false, true, true, true, reps, 3, &mt2, &hasMt2);
        CHECK(n == 0 && hasMt2 && mt2.contact_count == 2 && !mt2.transducers[0].isTransducerActive,
              "lift from iPad scroll sends clean MT2 lift-off");
    }

    // 5. Pause >= 230 ms then drag in iPad mode -> Left-button drag
    {
        TouchGestureEngine eng;
        PointerHidReport reps[3] {};
        VoodooInputEvent mt2 {};
        bool hasMt2 = false;
        TouchFrame f {}, up {};
        f.activeCount = 1;
        f.contacts[0] = { true, true, 1, 10000, 8000 };
        eng.processTouch(f, 100, 100000000ULL, 0, false, true, true, true, reps, 3, &mt2, &hasMt2);

        f.contacts[0].x = 10500;
        unsigned n = eng.processTouch(f, 360, 360000000ULL, 0, false, true, true, true, reps, 3, &mt2, &hasMt2);
        CHECK(n == 2 && !hasMt2 && reps[0].buttons == 1 && reps[0].x == 10000 && reps[1].buttons == 1 && reps[1].x == 10500,
              "pause >= 230ms then move enters left-button drag from anchor");

        n = eng.processTouch(up, 400, 400000000ULL, 0, false, true, true, true, reps, 3, &mt2, &hasMt2);
        CHECK(n == 1 && reps[0].buttons == 0 && reps[0].x == 10500, "drag lift releases left button cleanly");
    }

    // 6. Long-press 650 ms -> Right-Click with ZERO left-click
    {
        TouchGestureEngine eng;
        PointerHidReport reps[3] {};
        VoodooInputEvent mt2 {};
        bool hasMt2 = false;
        TouchFrame f {}, up {};
        f.activeCount = 1;
        f.contacts[0] = { true, true, 1, 10000, 8000 };
        eng.processTouch(f, 100, 100000000ULL, 0, false, true, true, true, reps, 3, &mt2, &hasMt2);

        unsigned n = eng.processTouch(f, 760, 760000000ULL, 0, false, true, true, true, reps, 3, &mt2, &hasMt2);
        CHECK(n == 2 && reps[0].buttons == 2 && reps[1].buttons == 0 && eng.longPressCount == 1,
              "650ms stationary hold emits clean right-click Down+Up");

        n = eng.processTouch(up, 850, 850000000ULL, 0, false, true, true, true, reps, 3, &mt2, &hasMt2);
        CHECK(n == 0, "lift after long-press emits no stray click");
    }

    // 7. 3-finger native MT2 gesture + staggered lift-off suppression (3 -> 1 -> 0)
    {
        TouchGestureEngine eng;
        PointerHidReport reps[3] {};
        VoodooInputEvent mt2 {};
        bool hasMt2 = false;
        TouchFrame f3 {}, f1 {}, up {};
        f3.activeCount = 3;
        f3.contacts[0] = { true, true, 1, 8000, 8000 };
        f3.contacts[1] = { true, true, 2, 10000, 8000 };
        f3.contacts[2] = { true, true, 3, 12000, 8000 };
        unsigned n = eng.processTouch(f3, 100, 100000000ULL, 0, false, true, true, true, reps, 3, &mt2, &hasMt2);
        CHECK(n == 0 && hasMt2 && mt2.contact_count == 3, "3-finger touch emits native 3-contact MT2 event");

        f1.activeCount = 1;
        f1.contacts[0] = { true, true, 1, 8000, 8000 };
        n = eng.processTouch(f1, 120, 120000000ULL, 0, false, true, true, true, reps, 3, &mt2, &hasMt2);
        CHECK(n == 0 && hasMt2 && !mt2.transducers[0].isTransducerActive && eng.mode == TouchGestureEngine::kSuppressUntilLift,
              "staggered 3->1 lift cancels MT2 cleanly and suppresses trailing finger");

        n = eng.processTouch(up, 140, 140000000ULL, 0, false, true, true, true, reps, 3, &mt2, &hasMt2);
        CHECK(n == 0 && !hasMt2 && eng.mode == TouchGestureEngine::kIdle, "full lift resets cleanly without stray click");
    }

    // 8. 4-way rotation check
    {
        uint32_t ox = 0, oy = 0;
        rotateTouchCoord(0, false, 6400, 4000, kMbeMaxX, kMbeMaxY, &ox, &oy);
        CHECK(ox == 6400 && oy == 4000, "rot 0 identity");
        rotateTouchCoord(180, false, 2560, 1600, kMbeMaxX, kMbeMaxY, &ox, &oy);
        CHECK(ox == 23040 && oy == 14400, "rot 180 flip");
        rotateTouchCoord(90, false, 0, 16000, kMbeMaxX, kMbeMaxY, &ox, &oy);
        CHECK(ox == 0 && oy == 0, "rot 90 bottom-left -> top-left");
        rotateTouchCoord(270, false, 25600, 0, kMbeMaxX, kMbeMaxY, &ox, &oy);
        CHECK(ox == 0 && oy == 0, "rot 270 top-right -> top-left");
    }

    std::printf("mb_touch_test: %d passed, %d failed\n", gPassed, gFailed);
    return gFailed == 0 ? 0 : 1;
}
