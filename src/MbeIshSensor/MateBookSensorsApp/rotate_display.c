// SPDX-License-Identifier: MIT
// rotate_display.c — Built-in OLED display inspector & HiDPI-preserving rotation CLI
// for Huawei MateBook E 2023 (DRR-WXX, 2560x1600 OLED, WhateverXe).
// Always targets the built-in display by default so external monitors are untouched.

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/graphics/IOGraphicsLib.h>
#include <IOKit/graphics/IOGraphicsTypes.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static char gSelfPath[1024] = "";

#ifndef kIOFBSetTransform
#define kIOFBSetTransform 0x00000400u
#endif

typedef CGError (*SLSSetDisplayRotationFn)(CGDirectDisplayID display, int32_t rotation);

static CGDirectDisplayID findBuiltinDisplay(void) {
    CGDirectDisplayID displays[16];
    uint32_t count = 0;
    if (CGGetOnlineDisplayList(16, displays, &count) == kCGErrorSuccess) {
        for (uint32_t i = 0; i < count; i++) {
            if (CGDisplayIsBuiltin(displays[i])) return displays[i];
        }
    }
    return CGMainDisplayID();
}

static int readFbTransform(io_service_t fb, uint32_t *outTransform) {
    CFTypeRef val = IORegistryEntryCreateCFProperty(fb, CFSTR("IOFBTransform"), kCFAllocatorDefault, 0);
    if (!val) return 0;
    int ok = 0;
    if (CFGetTypeID(val) == CFNumberGetTypeID()) {
        int64_t v = 0;
        if (CFNumberGetValue((CFNumberRef)val, kCFNumberSInt64Type, &v)) {
            *outTransform = (uint32_t)v;
            ok = 1;
        }
    }
    CFRelease(val);
    return ok;
}

static int runSelfApplyMode(CGDirectDisplayID target, size_t w, size_t h, size_t pw, size_t ph, double hz) {
    if (!gSelfPath[0]) return 1;
    pid_t pid = fork();
    if (pid < 0) return 1;
    if (pid == 0) {
        char sd[32], sw[32], sh[32], spw[32], sph[32], shz[32];
        snprintf(sd,  sizeof(sd),  "0x%x", (unsigned)target);
        snprintf(sw,  sizeof(sw),  "%zu", w);
        snprintf(sh,  sizeof(sh),  "%zu", h);
        snprintf(spw, sizeof(spw), "%zu", pw);
        snprintf(sph, sizeof(sph), "%zu", ph);
        snprintf(shz, sizeof(shz), "%.4f", hz);
        execl(gSelfPath, gSelfPath, "apply-mode", sd, sw, sh, spw, sph, shz, (char *)NULL);
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return 1;
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : 1;
}

static uint32_t degToScaleRotate(int deg) {
    switch (deg) {
    case 90:  return kIOScaleRotate90;
    case 180: return kIOScaleRotate180;
    case 270: return kIOScaleRotate270;
    default:  return kIOScaleRotate0;
    }
}

static io_service_t findFramebufferForDisplay(CGDirectDisplayID target) {
    uint32_t wantVendor = CGDisplayVendorNumber(target);
    uint32_t wantModel  = CGDisplayModelNumber(target);
    uint32_t wantSerial = CGDisplaySerialNumber(target);

    io_iterator_t iter = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOFramebuffer"), &iter) != KERN_SUCCESS)
        return IO_OBJECT_NULL;

    io_service_t found = IO_OBJECT_NULL;
    io_service_t fallbackBuiltin = IO_OBJECT_NULL;
    io_service_t fb;
    while ((fb = IOIteratorNext(iter)) != IO_OBJECT_NULL) {
        CFDictionaryRef info = IODisplayCreateInfoDictionary(fb, kIODisplayOnlyPreferredName);
        if (info) {
            CFNumberRef vRef = CFDictionaryGetValue(info, CFSTR(kDisplayVendorID));
            CFNumberRef mRef = CFDictionaryGetValue(info, CFSTR(kDisplayProductID));
            CFNumberRef sRef = CFDictionaryGetValue(info, CFSTR(kDisplaySerialNumber));
            uint32_t v = 0, m = 0, s = 0;
            if (vRef) CFNumberGetValue(vRef, kCFNumberSInt32Type, &v);
            if (mRef) CFNumberGetValue(mRef, kCFNumberSInt32Type, &m);
            if (sRef) CFNumberGetValue(sRef, kCFNumberSInt32Type, &s);
            CFRelease(info);

            if (v == wantVendor && m == wantModel && (wantSerial == 0 || s == wantSerial)) {
                found = fb;
                break;
            }
        }
        if (fallbackBuiltin == IO_OBJECT_NULL && CGDisplayIsBuiltin(target)) {
            fallbackBuiltin = fb;
            IOObjectRetain(fallbackBuiltin);
        }
        IOObjectRelease(fb);
    }
    IOObjectRelease(iter);
    if (found != IO_OBJECT_NULL) {
        if (fallbackBuiltin != IO_OBJECT_NULL) IOObjectRelease(fallbackBuiltin);
        return found;
    }
    return fallbackBuiltin;
}

static void printFramebufferProps(io_service_t fb) {
    if (fb == IO_OBJECT_NULL) {
        printf("    IOFramebuffer: <not matched>\n");
        return;
    }
    io_name_t cls;
    IOObjectGetClass(fb, cls);
    printf("    IOFramebuffer: %s\n", cls);

    uint32_t tr = 0;
    if (readFbTransform(fb, &tr)) {
        printf("    IOFBTransform: 0x%x (%u)\n", tr, tr);
    }

    CFTypeRef sc = IORegistryEntryCreateCFProperty(fb, CFSTR(kIOFBScalerInfoKey), kCFAllocatorDefault, 0);
    if (sc && CFGetTypeID(sc) == CFDataGetTypeID() &&
        CFDataGetLength((CFDataRef)sc) >= (CFIndex)sizeof(IODisplayScalerInformation)) {
        IODisplayScalerInformation si;
        CFDataGetBytes((CFDataRef)sc, CFRangeMake(0, sizeof(si)), (UInt8 *)&si);
        printf("    IOFBScalerInfo: features=0x%08x (Up=%d Down=%d CanRotate=%d) max=%ux%u\n",
               (unsigned)si.scalerFeatures,
               (si.scalerFeatures & kIOScaleCanUpSamplePixels) ? 1 : 0,
               (si.scalerFeatures & kIOScaleCanDownSamplePixels) ? 1 : 0,
               (si.scalerFeatures & kIOScaleCanRotate) ? 1 : 0,
               (unsigned)si.maxHorizontalPixels,
               (unsigned)si.maxVerticalPixels);
    }
    if (sc) CFRelease(sc);
}

static int cmdStatus(void) {
    CGDirectDisplayID list[16];
    uint32_t count = 0;
    CGError err = CGGetActiveDisplayList(16, list, &count);
    if (err != kCGErrorSuccess) {
        fprintf(stderr, "CGGetActiveDisplayList failed: %d\n", (int)err);
        return 1;
    }
    printf("Active displays: %u\n", count);
    for (uint32_t i = 0; i < count; i++) {
        CGDirectDisplayID d = list[i];
        CGDisplayModeRef mode = CGDisplayCopyDisplayMode(d);
        printf("[%u] ID=0x%08x main=%d builtin=%d logical=%zux%zu rotation=%.0f deg\n",
               i, (unsigned)d, CGDisplayIsMain(d), CGDisplayIsBuiltin(d),
               CGDisplayPixelsWide(d), CGDisplayPixelsHigh(d), CGDisplayRotation(d));
        if (mode) {
            printf("    CurrentMode: %zux%zu (px %zux%zu) @ %.2f Hz id=0x%08x flags=0x%08x\n",
                   CGDisplayModeGetWidth(mode), CGDisplayModeGetHeight(mode),
                   CGDisplayModeGetPixelWidth(mode), CGDisplayModeGetPixelHeight(mode),
                   CGDisplayModeGetRefreshRate(mode),
                   (unsigned)CGDisplayModeGetIODisplayModeID(mode),
                   (unsigned)CGDisplayModeGetIOFlags(mode));
            CGDisplayModeRelease(mode);
        }
        io_service_t fb = findFramebufferForDisplay(d);
        printFramebufferProps(fb);
        if (fb != IO_OBJECT_NULL) IOObjectRelease(fb);
    }
    return 0;
}

typedef struct {
    size_t w, h, pw, ph;
    double hz;
    int valid;
} SavedMode;

static SavedMode captureMode(CGDirectDisplayID d) {
    SavedMode s = {0};
    CGDisplayModeRef m = CGDisplayCopyDisplayMode(d);
    if (m) {
        s.w  = CGDisplayModeGetWidth(m);
        s.h  = CGDisplayModeGetHeight(m);
        s.pw = CGDisplayModeGetPixelWidth(m);
        s.ph = CGDisplayModeGetPixelHeight(m);
        s.hz = CGDisplayModeGetRefreshRate(m);
        s.valid = 1;
        CGDisplayModeRelease(m);
    }
    return s;
}

static int switchToMatchingMode(CGDirectDisplayID d, size_t w, size_t h, size_t pw, size_t ph, double hz) {
    CFStringRef keys[1] = { kCGDisplayShowDuplicateLowResolutionModes };
    CFBooleanRef vals[1] = { kCFBooleanTrue };
    CFDictionaryRef opts = CFDictionaryCreate(kCFAllocatorDefault, (const void **)keys, (const void **)vals, 1,
                                              &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(d, opts);
    if (opts) CFRelease(opts);
    if (!modes) return 1;

    CGDisplayModeRef best = NULL;
    double bestDiff = 1e9;
    CFIndex n = CFArrayGetCount(modes);
    for (CFIndex i = 0; i < n; i++) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        if (CGDisplayModeGetWidth(m) != w || CGDisplayModeGetHeight(m) != h) continue;
        if (pw && CGDisplayModeGetPixelWidth(m) != pw) continue;
        if (ph && CGDisplayModeGetPixelHeight(m) != ph) continue;
        double diff = CGDisplayModeGetRefreshRate(m) - hz;
        if (diff < 0) diff = -diff;
        if (diff < bestDiff) {
            bestDiff = diff;
            best = m;
        }
    }
    int rc = 1;
    if (best) {
        CGError e = CGDisplaySetDisplayMode(d, best, NULL);
        if (e == kCGErrorSuccess) {
            printf("[mode] switched to %zux%zu (px %zux%zu) @ %.2f Hz\n",
                   CGDisplayModeGetWidth(best), CGDisplayModeGetHeight(best),
                   CGDisplayModeGetPixelWidth(best), CGDisplayModeGetPixelHeight(best),
                   CGDisplayModeGetRefreshRate(best));
            rc = 0;
        } else {
            fprintf(stderr, "[mode] CGDisplaySetDisplayMode failed: %d\n", (int)e);
        }
    }
    CFRelease(modes);
    return rc;
}

static int cmdModes(CGDirectDisplayID d) {
    CFStringRef keys[1] = { kCGDisplayShowDuplicateLowResolutionModes };
    CFBooleanRef vals[1] = { kCFBooleanTrue };
    CFDictionaryRef opts = CFDictionaryCreate(kCFAllocatorDefault, (const void **)keys, (const void **)vals, 1,
                                              &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(d, opts);
    if (opts) CFRelease(opts);
    if (!modes) return 1;
    CFIndex n = CFArrayGetCount(modes);
    printf("Display 0x%08x (builtin=%d rot=%.0f deg): %ld modes\n",
           (unsigned)d, CGDisplayIsBuiltin(d), CGDisplayRotation(d), (long)n);
    for (CFIndex i = 0; i < n; i++) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        printf("  [%2ld] %4zux%-4zu (px %4zux%-4zu) @ %6.2f Hz id=0x%08x flags=0x%08x\n",
               (long)i, CGDisplayModeGetWidth(m), CGDisplayModeGetHeight(m),
               CGDisplayModeGetPixelWidth(m), CGDisplayModeGetPixelHeight(m),
               CGDisplayModeGetRefreshRate(m),
               (unsigned)CGDisplayModeGetIODisplayModeID(m),
               (unsigned)CGDisplayModeGetIOFlags(m));
    }
    CFRelease(modes);
    return 0;
}

static int applyRotation(CGDirectDisplayID d, int deg, const char *method) {
    int ok = 0;
    if (strcmp(method, "sls") == 0 || strcmp(method, "both") == 0) {
        void *sl = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
        SLSSetDisplayRotationFn fn = sl ? (SLSSetDisplayRotationFn)dlsym(sl, "SLSSetDisplayRotation") : NULL;
        if (fn) {
            CGError e = fn(d, (int32_t)deg);
            printf("[sls] SLSSetDisplayRotation(0x%08x, %d) -> %d (CGDisplayRotation now=%.0f)\n",
                   (unsigned)d, deg, (int)e, CGDisplayRotation(d));
            if (e == kCGErrorSuccess) {
                // Never double-fire IOKit on top of a succeeded SkyLight call
                ok = 1;
                usleep(250000);
            }
        }
        if (sl) dlclose(sl);
    }
    if (!ok && (strcmp(method, "iokit") == 0 || strcmp(method, "both") == 0)) {
        io_service_t fb = findFramebufferForDisplay(d);
        if (fb != IO_OBJECT_NULL) {
            uint32_t rot = degToScaleRotate(deg);
            IOOptionBits opts = kIOFBSetTransform | (rot << 16);
            kern_return_t kr = IOServiceRequestProbe(fb, opts);
            uint32_t curTf = 0xFFFFFFFFu;
            for (int t = 0; t < 30; t++) {
                if (readFbTransform(fb, &curTf) && (curTf & 0xF0u) == rot) break;
                usleep(100000);
            }
            if (kr == KERN_SUCCESS && (curTf & 0xF0u) == rot) {
                ok = 1;
                usleep(350000);
            }
            printf("[iokit] IOServiceRequestProbe(opts=0x%08x) -> 0x%08x (IOFBTransform=0x%x, want=0x%x)\n",
                   (unsigned)opts, (unsigned)kr, (unsigned)curTf, (unsigned)rot);
            IOObjectRelease(fb);
        }
    }
    return ok ? 0 : 1;
}

static const char *kSavedModePath = "/tmp/mbe23_rotate_saved_mode";

static void saveLandscapeModeFile(const SavedMode *m) {
    if (!m || !m->valid) return;
    FILE *f = fopen(kSavedModePath, "w");
    if (!f) return;
    fprintf(f, "%zu %zu %zu %zu %.4f\n", m->w, m->h, m->pw, m->ph, m->hz);
    fclose(f);
}

static SavedMode loadLandscapeModeFile(void) {
    SavedMode m = {0};
    FILE *f = fopen(kSavedModePath, "r");
    if (!f) return m;
    if (fscanf(f, "%zu %zu %zu %zu %lf", &m.w, &m.h, &m.pw, &m.ph, &m.hz) == 5 && m.w > 0 && m.h > 0)
        m.valid = 1;
    fclose(f);
    return m;
}

static int mainRotateFlow(CGDirectDisplayID target, int prevDeg, int deg, const char *method, int revertSec, int doApplyMode) {
    SavedMode prevMode = captureMode(target);
    printf("Target display 0x%08x (builtin=%d): %d -> %d deg (method=%s, applyMode=%d, revert=%ds)\n",
           (unsigned)target, CGDisplayIsBuiltin(target), prevDeg, deg, method, doApplyMode, revertSec);

    if (prevMode.valid && prevMode.pw > prevMode.w && prevMode.w > prevMode.h) {
        saveLandscapeModeFile(&prevMode);
    }

    int rc = applyRotation(target, deg, method);
    if (doApplyMode && rc == 0 && (deg == 90 || deg == 270)) {
        // MateBook E 2023 native 2560x1600 OLED -> portrait 2x HiDPI default 800x1280 (px 1600x2560)
        SavedMode want = (prevMode.valid && prevMode.pw > prevMode.w) ? prevMode : loadLandscapeModeFile();
        size_t pw = 800, ph = 1280, ppw = 1600, pph = 2560;
        double hz = 60.0;
        if (want.valid && want.pw > want.w) {
            pw  = (want.w  > want.h)  ? want.h  : want.w;
            ph  = (want.w  > want.h)  ? want.w  : want.h;
            ppw = (want.pw > want.ph) ? want.ph : want.pw;
            pph = (want.pw > want.ph) ? want.pw : want.ph;
            hz  = want.hz;
        }
        int switched = 0;
        for (int attempt = 0; attempt < 4 && !switched; attempt++) {
            if (attempt > 0) usleep(250000);
            if (runSelfApplyMode(target, pw, ph, ppw, pph, hz) == 0) {
                switched = 1;
            } else if ((pw != 800 || ph != 1280) && runSelfApplyMode(target, 800, 1280, 1600, 2560, hz) == 0) {
                switched = 1;
            }
        }
    } else if (doApplyMode && rc == 0 && (prevDeg == 90 || prevDeg == 270) && (deg == 0 || deg == 180)) {
        SavedMode saved = loadLandscapeModeFile();
        if (saved.valid && saved.pw > saved.w) {
            for (int attempt = 0; attempt < 4; attempt++) {
                if (attempt > 0) usleep(250000);
                if (runSelfApplyMode(target, saved.w, saved.h, saved.pw, saved.ph, saved.hz) == 0) break;
            }
        }
    }

    if (revertSec > 0 && deg != prevDeg) {
        printf("Auto-reverting to %d deg in %d seconds...\n", prevDeg, revertSec);
        fflush(stdout);
        sleep((unsigned)revertSec);
        applyRotation(target, prevDeg, method);
    }
    return rc;
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage:\n"
            "  %s status\n"
            "  %s modes [--display <hex_id>]\n"
            "  %s set <0|90|180|270> [--display <hex_id>] [--method sls|iokit|both] [--apply-mode] [--revert <sec>]\n",
            prog, prog, prog);
}

int main(int argc, char **argv) {
    if (argc > 0 && argv[0]) strlcpy(gSelfPath, argv[0], sizeof(gSelfPath));
    if (argc < 2 || strcmp(argv[1], "status") == 0) return cmdStatus();
    if (strcmp(argv[1], "modes") == 0) {
        CGDirectDisplayID target = findBuiltinDisplay();
        if (argc >= 4 && strcmp(argv[2], "--display") == 0) {
            target = (CGDirectDisplayID)strtoul(argv[3], NULL, 0);
        }
        return cmdModes(target);
    }
    if (strcmp(argv[1], "apply-mode") == 0 && argc == 8) {
        CGDirectDisplayID target = (CGDirectDisplayID)strtoul(argv[2], NULL, 0);
        size_t w  = (size_t)strtoull(argv[3], NULL, 10);
        size_t h  = (size_t)strtoull(argv[4], NULL, 10);
        size_t pw = (size_t)strtoull(argv[5], NULL, 10);
        size_t ph = (size_t)strtoull(argv[6], NULL, 10);
        double hz = strtod(argv[7], NULL);
        return switchToMatchingMode(target, w, h, pw, ph, hz);
    }
    if (strcmp(argv[1], "set") != 0 || argc < 3) {
        usage(argv[0]);
        return 2;
    }
    int deg = atoi(argv[2]);
    if (deg != 0 && deg != 90 && deg != 180 && deg != 270) {
        fprintf(stderr, "Invalid angle %d (must be 0, 90, 180, or 270)\n", deg);
        return 2;
    }
    CGDirectDisplayID target = findBuiltinDisplay();
    const char *method = "both";
    int revertSec = 0;
    int doApplyMode = 0;

    for (int i = 3; i < argc; i++) {
        if (strcmp(argv[i], "--display") == 0 && i + 1 < argc) {
            target = (CGDirectDisplayID)strtoul(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "--method") == 0 && i + 1 < argc) {
            method = argv[++i];
        } else if (strcmp(argv[i], "--revert") == 0 && i + 1 < argc) {
            revertSec = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--apply-mode") == 0) {
            doApplyMode = 1;
        } else {
            usage(argv[0]);
            return 2;
        }
    }

    int prevDeg = (int)CGDisplayRotation(target);
    return mainRotateFlow(target, prevDeg, deg, method, revertSec, doApplyMode);
}
