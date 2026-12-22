// SPDX-License-Identifier: MIT
// MateBookSensors.m — Native macOS Menu Bar Companion for Huawei MateBook E 2023 (DRR-WXX)
// Connects to MbeIshSensor.kext (Intel ISH 8086:51FC) and MbeSpiTouch.kext:
//  - Gravity auto-rotation (EMA filter + hysteresis + deadzone + HiDPI preservation)
//  - Smart pause locks when external display or Huawei magnetic keyboard (12D1:10B8) is attached
//  - Live touch coordinate rotation sync (debug.mbetouch.rotation)
//  - Native macOS VirtualSMC ALS status + optional App 60Hz silky auto-brightness (DisplayServices -> DCS 0x51)

#import <Carbon/Carbon.h>
#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef int32_t (*DisplayServicesGetBrightnessFn)(CGDirectDisplayID display, float *brightness);
typedef int32_t (*DisplayServicesSetBrightnessFn)(CGDirectDisplayID display, float brightness);
typedef int32_t (*DisplayServicesHasALCFn)(CGDirectDisplayID display);
typedef int32_t (*DisplayServicesALCEnabledFn)(CGDirectDisplayID display, bool *enabled);
typedef int32_t (*DisplayServicesEnableALCFn)(CGDirectDisplayID display, bool enable);

static NSString *const kBundleID         = @"org.matebooke.MateBookSensors";
static NSString *const kLaunchAgentLabel = @"org.matebooke.MateBookSensors";

typedef struct {
    int32_t x, y, z;
    uint32_t orient;
    int valid;
    uint32_t seq;
} AccelSample;

typedef struct {
    uint64_t mlux;
    int64_t  cctMk;
    uint64_t ch0Mlux;
    uint64_t ch1Mlux;
    int valid;
    uint32_t seq;
} AlsSample;

typedef struct {
    int kextOnline;
    int accelValid;
    int alsValid;
    int32_t ax, ay, az;
    uint32_t orient;
    int curDeg;
    int wantDeg;
    double lux;
    double emaLux;
    double cctK;
    float brightness;
    float targetBr;
    float userScale;
    int alsRamping;
    int nativeAlsAvailable;
    int nativeAlsEnabled;
    int extDisplayCount;
    int magKbAttached;
    int rotatePausedReason; // 0=none, 1=extDisplay, 2=magKb
} SensorSnapshot;

static atomic_int gRunning           = 1;
static atomic_int gEnableRotate      = 0; // Safe default OFF until DSI rotation freeze is resolved in WhateverXe
static atomic_int gEnableAppAls      = 0;
static atomic_int gSwapPortrait      = 0;
static atomic_int gInvertLandscape   = 0;
static atomic_int gLockOnExtDisplay  = 0;
static atomic_int gLockOnMagKb       = 0;
static atomic_int gResetScaleReq     = 0;
static atomic_int gManualDegReq      = -1;
static atomic_int gMenuOpen          = 0;

static pthread_mutex_t gWakeLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  gWakeCond = PTHREAD_COND_INITIALIZER;

static void wakeSensorEngine(void) {
    pthread_mutex_lock(&gWakeLock);
    pthread_cond_broadcast(&gWakeCond);
    pthread_mutex_unlock(&gWakeLock);
}

static void sleepEngineMs(int ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec  += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&gWakeLock);
    if (atomic_load(&gRunning)) {
        pthread_cond_timedwait(&gWakeCond, &gWakeLock, &ts);
    }
    pthread_mutex_unlock(&gWakeLock);
}

static pthread_mutex_t gSnapLock = PTHREAD_MUTEX_INITIALIZER;
static SensorSnapshot  gSnap = {0};
static char gRotateBin[1024] = "/Applications/MateBookSensors.app/Contents/MacOS/rotate_display";

static double nowSec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static int fileExistsC(const char *path) {
    struct stat st;
    return path && path[0] && stat(path, &st) == 0;
}

static int readSysctlStr(const char *name, char *buf, size_t len) {
    size_t sz = len - 1;
    if (sysctlbyname(name, buf, &sz, NULL, 0) != 0) return -1;
    buf[sz] = '\0';
    return 0;
}

static CGDirectDisplayID findBuiltinDisplay(int *outExtCount) {
    CGDirectDisplayID displays[16];
    uint32_t count = 0;
    CGDirectDisplayID builtin = CGMainDisplayID();
    int ext = 0;
    if (CGGetOnlineDisplayList(16, displays, &count) == kCGErrorSuccess) {
        for (uint32_t i = 0; i < count; i++) {
            if (CGDisplayIsBuiltin(displays[i])) builtin = displays[i];
            else ext++;
        }
    }
    if (outExtCount) *outExtCount = ext;
    return builtin;
}

// Detect Huawei MateBook E 2023 Magnetic Keyboard (USB VID 0x12D1, PID 0x10B8)
static int isMagneticKeyboardAttached(void) {
    CFMutableDictionaryRef match = IOServiceMatching("IOUSBHostDevice");
    if (!match) return 0;
    io_iterator_t iter = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter) != KERN_SUCCESS) return 0;
    int found = 0;
    io_service_t dev;
    while ((dev = IOIteratorNext(iter)) != IO_OBJECT_NULL) {
        CFNumberRef vRef = IORegistryEntryCreateCFProperty(dev, CFSTR("idVendor"), kCFAllocatorDefault, 0);
        CFNumberRef pRef = IORegistryEntryCreateCFProperty(dev, CFSTR("idProduct"), kCFAllocatorDefault, 0);
        int32_t vid = 0, pid = 0;
        if (vRef && CFGetTypeID(vRef) == CFNumberGetTypeID()) CFNumberGetValue(vRef, kCFNumberSInt32Type, &vid);
        if (pRef && CFGetTypeID(pRef) == CFNumberGetTypeID()) CFNumberGetValue(pRef, kCFNumberSInt32Type, &pid);
        if (vRef) CFRelease(vRef);
        if (pRef) CFRelease(pRef);
        IOObjectRelease(dev);
        if (vid == 0x12D1 && pid == 0x10B8) {
            found = 1;
            break;
        }
    }
    IOObjectRelease(iter);
    return found;
}

static int readAccel(AccelSample *a) {
    char buf[128];
    if (readSysctlStr("debug.mbeish.accel", buf, sizeof(buf)) != 0) return -1;
    if (sscanf(buf, "%d %d %d %u %d %u",
               &a->x, &a->y, &a->z, &a->orient, &a->valid, &a->seq) != 6)
        return -1;
    return a->valid ? 0 : -1;
}

static int readAls(AlsSample *l) {
    char buf[160];
    if (readSysctlStr("debug.mbeish.als", buf, sizeof(buf)) != 0) return -1;
    if (sscanf(buf, "%llu %lld %llu %llu %d %u",
               (unsigned long long *)&l->mlux,
               (long long *)&l->cctMk,
               (unsigned long long *)&l->ch0Mlux,
               (unsigned long long *)&l->ch1Mlux,
               &l->valid, &l->seq) != 6)
        return -1;
    return l->valid ? 0 : -1;
}

static int classifyOrientation(double dx, double dy, double dz, int swapPortrait, int invertLandscape) {
    const double mag = sqrt(dx * dx + dy * dy + dz * dz);
    if (mag < 700.0 || mag > 1350.0) return -1;
    if (fabs(dz) / mag > 0.85) return -1; // Flat-on-desk deadzone

    const double ax = fabs(dx), ay = fabs(dy);
    if (ay > ax * 1.55) {
        int deg = (dy < 0.0) ? 0 : 180;
        if (invertLandscape) deg = (deg == 0) ? 180 : 0;
        return deg;
    }
    if (ax > ay * 1.55) {
        int deg = (dx > 0.0) ? 90 : 270;
        if (swapPortrait) deg = (deg == 90) ? 270 : 90;
        return deg;
    }
    return -1;
}

static float baseBrightnessForLux(double lux) {
    if (lux < 0.0) lux = 0.0;
    double b = 0.15 + 0.37 * log10(lux + 1.0);
    if (b < 0.15) b = 0.15;
    if (b > 1.00) b = 1.00;
    return (float)b;
}

static int runRotateCmd(const char *rotateBin, int deg) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        char degStr[16];
        snprintf(degStr, sizeof(degStr), "%d", deg);
        execl(rotateBin, rotateBin, "set", degStr, (char *)NULL);
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

static void syncTouchRotation(int deg) {
    if (deg != 0 && deg != 90 && deg != 180 && deg != 270) return;
    static int lastSynced = -1;
    if (deg == lastSynced) return;
    int v = deg;
    if (sysctlbyname("debug.mbetouch.rotation", NULL, NULL, &v, sizeof(v)) == 0) {
        lastSynced = deg;
    }
}

static void *sensorEngineThread(void *arg) {
    (void)arg;
    void *ds = dlopen("/System/Library/PrivateFrameworks/DisplayServices.framework/DisplayServices", RTLD_LAZY);
    DisplayServicesGetBrightnessFn dsGet      = ds ? (DisplayServicesGetBrightnessFn)dlsym(ds, "DisplayServicesGetBrightness") : NULL;
    DisplayServicesSetBrightnessFn dsSet      = ds ? (DisplayServicesSetBrightnessFn)dlsym(ds, "DisplayServicesSetBrightness") : NULL;
    DisplayServicesHasALCFn        dsHasAlc   = ds ? (DisplayServicesHasALCFn)dlsym(ds, "DisplayServicesHasAmbientLightCompensation") : NULL;
    DisplayServicesALCEnabledFn    dsAlcEn    = ds ? (DisplayServicesALCEnabledFn)dlsym(ds, "DisplayServicesAmbientLightCompensationEnabled") : NULL;

    int extCnt = 0;
    CGDirectDisplayID initDisp = findBuiltinDisplay(&extCnt);
    int curDeg = (int)CGDisplayRotation(initDisp);
    int lastGravityDeg = -1;
    int manualOverrideHold = 0;
    int pendingDeg = -1;
    double pendingSince = 0.0;
    double lastRotateAt = 0.0;
    double lastAccelTick = 0.0;
    double lastAlsTick = 0.0;
    double lastKbCheck = 0.0;
    int magKb = 0;

    AccelSample acc = {0};
    double emaAx = 0.0, emaAy = 0.0, emaAz = 0.0;
    int haveEmaAcc = 0;

    AlsSample lastAls = {0};
    uint32_t prevAlsSeq = 0;
    double emaLux = -1.0;
    float userScale = 1.0f;
    float lastSetBr = -1.0f;
    float curBr = -1.0f;
    float targetBr = -1.0f;
    int alsRamping = 0;
    double manualPauseUntil = 0.0;

    const char *home = getenv("HOME");
    char rotLockPath[512] = "", appAlsPath[512] = "";
    if (home && home[0]) {
        snprintf(rotLockPath, sizeof(rotLockPath), "%s/.config/mbe-sensors/rotate.lock", home);
        snprintf(appAlsPath,  sizeof(appAlsPath),  "%s/.config/mbe-sensors/app_als.on", home);
    }

    while (atomic_load(&gRunning)) {
        const double t = nowSec();
        if (rotLockPath[0]) atomic_store(&gEnableRotate, fileExistsC(rotLockPath) ? 0 : 1);
        if (appAlsPath[0])  atomic_store(&gEnableAppAls, fileExistsC(appAlsPath) ? 1 : 0);

        const int rotEn   = atomic_load(&gEnableRotate);
        const int appAls  = atomic_load(&gEnableAppAls);
        const int menuOn  = atomic_load(&gMenuOpen);
        int manualReq     = atomic_exchange(&gManualDegReq, -1);

        // Ultra-low-power idle path: when auto-rotate & App-ALS are both OFF and menu is closed,
        // skip all WindowServer/DisplayServices/IORegistry/sysctl polling completely (~0 wakeups/s).
        if (!rotEn && !appAls && !menuOn && manualReq < 0) {
            pendingDeg = -1;
            alsRamping = 0;
            sleepEngineMs(15000);
            continue;
        }

        // Only query WindowServer/DisplayServices when App-ALS or menu is active, or once every 2s for display sleep check
        static double lastDispCheck = 0.0;
        static CGDirectDisplayID cachedDisp = 0;
        static int cachedExtCnt = 0;
        if (cachedDisp == 0 || appAls || menuOn || manualReq >= 0 || (t - lastDispCheck) >= 2.0) {
            lastDispCheck = t;
            cachedDisp = findBuiltinDisplay(&cachedExtCnt);
        }
        CGDirectDisplayID mainDisp = cachedDisp;
        extCnt = cachedExtCnt;

        if ((t - lastKbCheck) >= 10.0) {
            lastKbCheck = t;
            magKb = isMagneticKeyboardAttached();
        }

        if (CGDisplayIsAsleep(mainDisp)) {
            pendingDeg = -1;
            alsRamping = 0;
            sleepEngineMs(2000);
            continue;
        }

        if (manualReq >= 0) {
            if (runRotateCmd(gRotateBin, manualReq) == 0) curDeg = manualReq;
            lastRotateAt = nowSec();
            pendingDeg = -1;
            syncTouchRotation(curDeg);
        }

        int accOk = 0;
        int wantDeg = -1;
        int pauseReason = 0;
        if (atomic_load(&gLockOnExtDisplay) && extCnt > 0) pauseReason = 1;
        else if (atomic_load(&gLockOnMagKb) && magKb)      pauseReason = 2;

        // ---- 1. Accelerometer & Auto-Rotation (5 Hz) ----
        if ((t - lastAccelTick) >= 0.20) {
            lastAccelTick = t;
            accOk = (readAccel(&acc) == 0);
            if (accOk) {
                if (!haveEmaAcc) {
                    emaAx = acc.x; emaAy = acc.y; emaAz = acc.z;
                    haveEmaAcc = 1;
                } else {
                    // Low-pass filter (alpha = 0.45) to damp hand vibration
                    emaAx = 0.45 * acc.x + 0.55 * emaAx;
                    emaAy = 0.45 * acc.y + 0.55 * emaAy;
                    emaAz = 0.45 * acc.z + 0.55 * emaAz;
                }
            }
            if (t - lastRotateAt > 1.5) {
                int liveDeg = (int)CGDisplayRotation(mainDisp);
                if (liveDeg != curDeg) {
                    curDeg = liveDeg;
                    manualOverrideHold = 1;
                    pendingDeg = -1;
                }
            }
            syncTouchRotation(curDeg);

            if (accOk) {
                wantDeg = classifyOrientation(emaAx, emaAy, emaAz,
                                              atomic_load(&gSwapPortrait),
                                              atomic_load(&gInvertLandscape));
                if (wantDeg >= 0) {
                    if (lastGravityDeg < 0) lastGravityDeg = wantDeg;
                    else if (wantDeg != lastGravityDeg) {
                        lastGravityDeg = wantDeg;
                        manualOverrideHold = 0;
                    }
                }
            }

            if (atomic_load(&gEnableRotate) && pauseReason == 0 && accOk && !manualOverrideHold) {
                if (wantDeg >= 0 && wantDeg != curDeg && (t - lastRotateAt) > 1.2) {
                    if (wantDeg != pendingDeg) {
                        pendingDeg = wantDeg;
                        pendingSince = t;
                    } else if ((t - pendingSince) >= 0.50) {
                        if (runRotateCmd(gRotateBin, wantDeg) == 0) {
                            curDeg = wantDeg;
                            syncTouchRotation(curDeg);
                        }
                        lastRotateAt = nowSec();
                        pendingDeg = -1;
                    }
                } else {
                    pendingDeg = -1;
                }
            } else {
                pendingDeg = -1;
            }
        } else {
            accOk = acc.valid;
            if (accOk && haveEmaAcc) {
                wantDeg = classifyOrientation(emaAx, emaAy, emaAz,
                                              atomic_load(&gSwapPortrait),
                                              atomic_load(&gInvertLandscape));
            }
        }

        // ---- 2. ALS Sample & Optional App 60Hz Silky Auto-Brightness ----
        // Skip ALS / DisplayServices IPC completely when App-ALS is OFF and menu is closed!
        float actualBr = 0.0f;
        int gotBr = 0;
        int nativeAlsAvail = 0, nativeAlsOn = 0;

        if (appAls || menuOn) {
            if ((t - lastAlsTick) >= 0.25) {
                lastAlsTick = t;
                if (readAls(&lastAls) == 0) {
                    const double lux = (double)lastAls.mlux / 1000.0;
                    if (emaLux < 0.0) {
                        emaLux = lux;
                        prevAlsSeq = lastAls.seq;
                    } else if (lastAls.seq != prevAlsSeq) {
                        prevAlsSeq = lastAls.seq;
                        emaLux = 0.65 * lux + 0.35 * emaLux;
                    }
                }
            }

            gotBr = (dsGet && dsGet(mainDisp, &actualBr) == 0);
            if (gotBr && curBr < 0.0f) curBr = actualBr;

            if (atomic_exchange(&gResetScaleReq, 0)) {
                userScale = 1.0f;
                manualPauseUntil = 0.0;
                if (gotBr) lastSetBr = curBr = actualBr;
            }

            if (dsHasAlc && dsHasAlc(mainDisp)) {
                nativeAlsAvail = 1;
                bool en = false;
                if (dsAlcEn && dsAlcEn(mainDisp, &en) == 0 && en) nativeAlsOn = 1;
            }
        } else {
            alsRamping = 0;
        }

        if (!nativeAlsOn && atomic_load(&gEnableAppAls) && dsGet && dsSet && gotBr && emaLux >= 0.0) {
            const float base = baseBrightnessForLux(emaLux);
            if (lastSetBr < 0.0f) {
                userScale = actualBr / base;
                if (userScale < 0.45f) userScale = 0.45f;
                if (userScale > 2.20f) userScale = 2.20f;
                lastSetBr = curBr = actualBr;
            } else if (fabsf(actualBr - lastSetBr) > 0.020f) {
                alsRamping = 0;
                userScale = actualBr / base;
                if (userScale < 0.45f) userScale = 0.45f;
                if (userScale > 2.20f) userScale = 2.20f;
                lastSetBr = curBr = actualBr;
                manualPauseUntil = t + 8.0;
            }

            targetBr = base * userScale;
            if (targetBr < 0.10f) targetBr = 0.10f;
            if (targetBr > 1.00f) targetBr = 1.00f;

            if (t >= manualPauseUntil) {
                if (!alsRamping && fabsf(targetBr - actualBr) >= 0.030f) {
                    alsRamping = 1;
                    curBr = actualBr;
                }
                if (alsRamping) {
                    const float diff = targetBr - curBr;
                    float step = diff * 0.065f;
                    if (step >  0.0070f) step =  0.0070f;
                    if (step < -0.0070f) step = -0.0070f;
                    if (fabsf(step) < 0.0010f) step = (diff > 0.0f) ? 0.0010f : -0.0010f;
                    if (fabsf(diff) <= fabsf(step) || fabsf(diff) < 0.0012f) {
                        curBr = targetBr;
                        alsRamping = 0;
                    } else {
                        curBr += step;
                    }
                    dsSet(mainDisp, curBr);
                    lastSetBr = curBr;
                }
            }
        } else {
            alsRamping = 0;
            if (gotBr) lastSetBr = curBr = actualBr;
        }

        pthread_mutex_lock(&gSnapLock);
        gSnap.kextOnline = (acc.valid || lastAls.valid) ? 1 : 0;
        gSnap.accelValid = acc.valid;
        gSnap.alsValid = lastAls.valid;
        gSnap.ax = acc.x; gSnap.ay = acc.y; gSnap.az = acc.z;
        gSnap.orient = acc.orient;
        gSnap.curDeg = curDeg;
        gSnap.wantDeg = wantDeg;
        gSnap.lux = (double)lastAls.mlux / 1000.0;
        gSnap.emaLux = emaLux < 0.0 ? 0.0 : emaLux;
        gSnap.cctK = (double)lastAls.cctMk / 1000.0;
        gSnap.brightness = gotBr ? (alsRamping ? curBr : actualBr) : 0.0f;
        gSnap.targetBr = targetBr < 0.0f ? gSnap.brightness : targetBr;
        gSnap.userScale = userScale;
        gSnap.alsRamping = alsRamping;
        gSnap.nativeAlsAvailable = nativeAlsAvail;
        gSnap.nativeAlsEnabled = nativeAlsOn;
        gSnap.extDisplayCount = extCnt;
        gSnap.magKbAttached = magKb;
        gSnap.rotatePausedReason = pauseReason;
        pthread_mutex_unlock(&gSnapLock);

        if (alsRamping) {
            usleep(16000);
        } else {
            sleepEngineMs(rotEn ? 200 : (appAls ? 500 : 1000));
        }
    }

    if (ds) dlclose(ds);
    return NULL;
}

static NSString *cfgDirPath(void) {
    NSString *dir = [NSHomeDirectory() stringByAppendingPathComponent:@".config/mbe-sensors"];
    [[NSFileManager defaultManager] createDirectoryAtPath:dir
                              withIntermediateDirectories:YES
                                               attributes:nil
                                                    error:nil];
    return dir;
}

static NSString *cfgFilePath(NSString *name) {
    return [cfgDirPath() stringByAppendingPathComponent:name];
}

static void setFlagFile(NSString *name, BOOL present) {
    NSString *path = cfgFilePath(name);
    NSFileManager *fm = [NSFileManager defaultManager];
    if (present) [fm createFileAtPath:path contents:[NSData data] attributes:nil];
    else         [fm removeItemAtPath:path error:nil];
}

static NSString *launchAgentPlistPath(void) {
    return [NSHomeDirectory() stringByAppendingPathComponent:
            [NSString stringWithFormat:@"Library/LaunchAgents/%@.plist", kLaunchAgentLabel]];
}

static BOOL isLaunchAgentEnabled(void) {
    return [[NSFileManager defaultManager] fileExistsAtPath:launchAgentPlistPath()];
}

static void setLaunchAgentEnabled(BOOL enabled) {
    NSString *plistPath = launchAgentPlistPath();
    NSString *uid = [NSString stringWithFormat:@"%u", (unsigned)getuid()];
    NSFileManager *fm = [NSFileManager defaultManager];

    if (!enabled) {
        NSTask *t = [[NSTask alloc] init];
        t.executableURL = [NSURL fileURLWithPath:@"/bin/launchctl"];
        t.arguments = @[@"bootout", [NSString stringWithFormat:@"gui/%@/%@", uid, kLaunchAgentLabel]];
        @try { [t launchAndReturnError:nil]; [t waitUntilExit]; } @catch (NSException *e) {}
        [fm removeItemAtPath:plistPath error:nil];
        return;
    }

    [fm createDirectoryAtPath:[plistPath stringByDeletingLastPathComponent]
  withIntermediateDirectories:YES attributes:nil error:nil];
    NSDictionary *plist = @{
        @"Label": kLaunchAgentLabel,
        @"ProgramArguments": @[ [[NSBundle mainBundle] executablePath] ],
        @"RunAtLoad": @YES,
        @"KeepAlive": @NO,
        @"ProcessType": @"Interactive"
    };
    [plist writeToFile:plistPath atomically:YES];
}

static void setNativeAlcEnabled(bool enable) {
    void *ds = dlopen("/System/Library/PrivateFrameworks/DisplayServices.framework/DisplayServices", RTLD_LAZY);
    if (!ds) return;
    DisplayServicesEnableALCFn fn = (DisplayServicesEnableALCFn)dlsym(ds, "DisplayServicesEnableAmbientLightCompensation");
    if (fn) fn(findBuiltinDisplay(NULL), enable);
    dlclose(ds);
}

@interface AppDelegate : NSObject <NSApplicationDelegate, NSMenuDelegate>
@property (strong) NSStatusItem *statusItem;
@property (strong) NSMenu *menu;
@property (strong) NSMenuItem *statusHeaderItem;
@property (strong) NSMenuItem *sensorMetricsItem;
@property (strong) NSMenuItem *accelDetailItem;
@property (strong) NSMenuItem *autoRotateItem;
@property (strong) NSMenuItem *autoAlsItem;
@property (strong) NSMenuItem *appAlsItem;
@property (strong) NSMenuItem *touchEnableItem;
@property (strong) NSMenuItem *touchOneFingerScrollItem;
@property (strong) NSMenuItem *touchMt2Item;
@property (strong) NSMenuItem *rot0Item;
@property (strong) NSMenuItem *rot90Item;
@property (strong) NSMenuItem *rot180Item;
@property (strong) NSMenuItem *rot270Item;
@property (strong) NSMenuItem *powerSepItem;
@property (strong) NSMenuItem *powerHeaderItem;
@property (strong) NSMenuItem *powerQuietItem;
@property (strong) NSMenuItem *powerBalancedItem;
@property (strong) NSMenuItem *powerPerfItem;
@property (strong) NSMenuItem *lockExtItem;
@property (strong) NSMenuItem *lockKbItem;
@property (strong) NSMenuItem *swapPortraitItem;
@property (strong) NSMenuItem *invertLandItem;
@property (strong) NSMenuItem *launchAtLoginItem;
@property (strong) NSTimer *menuTimer;
@property (assign) pthread_t engineThread;
@property (assign) BOOL engineStarted;
@end

static EventHotKeyRef gWifiHotKeyRef = NULL;

static void toggleWifiPowerAsync(void) {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        @autoreleasepool {
            NSTask *q = [[NSTask alloc] init];
            q.executableURL = [NSURL fileURLWithPath:@"/usr/sbin/networksetup"];
            q.arguments = @[@"-getairportpower", @"en0"];
            NSPipe *pipe = [NSPipe pipe];
            q.standardOutput = pipe;
            q.standardError = [NSPipe pipe];
            if (![q launchAndReturnError:nil]) return;
            [q waitUntilExit];
            NSData *data = [[pipe fileHandleForReading] readDataToEndOfFile];
            NSString *out = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] ?: @"";
            BOOL isOn = ([out rangeOfString:@"On" options:NSCaseInsensitiveSearch].location != NSNotFound);
            NSString *target = isOn ? @"off" : @"on";

            NSTask *s = [[NSTask alloc] init];
            s.executableURL = [NSURL fileURLWithPath:@"/usr/sbin/networksetup"];
            s.arguments = @[@"-setairportpower", @"en0", target];
            if ([s launchAndReturnError:nil]) {
                [s waitUntilExit];
            }
        }
    });
}

static OSStatus wifiHotKeyHandler(EventHandlerCallRef nextHandler, EventRef theEvent, void *userData) {
    (void)nextHandler; (void)userData;
    EventHotKeyID hkID;
    if (GetEventParameter(theEvent, kEventParamDirectObject, typeEventHotKeyID, NULL,
                          sizeof(hkID), NULL, &hkID) == noErr &&
        hkID.signature == 'MBEW' && hkID.id == 1) {
        toggleWifiPowerAsync();
    }
    return noErr;
}

static void registerWifiHotKey(void) {
    EventTypeSpec spec = { kEventClassKeyboard, kEventHotKeyPressed };
    InstallApplicationEventHandler(&wifiHotKeyHandler, 1, &spec, NULL, NULL);
    EventHotKeyID hkID = { 'MBEW', 1 };
    // kVK_F19 = 0x50 (emitted by MbeHotkeys.kext on WMI1 0x0289 / F9 Wi-Fi key)
    RegisterEventHotKey(kVK_F19, 0, hkID, GetApplicationEventTarget(), 0, &gWifiHotKeyRef);
}

@implementation AppDelegate

- (void)loadInitialFlags {
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *lockPath = cfgFilePath(@"rotate.lock");
    NSString *onPath   = cfgFilePath(@"rotate.on");
    if (![fm fileExistsAtPath:lockPath] && ![fm fileExistsAtPath:onPath]) {
        // Fresh install: start with auto-rotation safely locked (compatible with rotate.lock)
        setFlagFile(@"rotate.lock", YES);
    }
    atomic_store(&gEnableRotate,     [fm fileExistsAtPath:lockPath] ? 0 : 1);
    atomic_store(&gEnableAppAls,     [fm fileExistsAtPath:cfgFilePath(@"app_als.on")] ? 1 : 0);
    atomic_store(&gSwapPortrait,     [fm fileExistsAtPath:cfgFilePath(@"swap_portrait")] ? 1 : 0);
    atomic_store(&gInvertLandscape,  [fm fileExistsAtPath:cfgFilePath(@"invert_landscape")] ? 1 : 0);
    atomic_store(&gLockOnExtDisplay, [fm fileExistsAtPath:cfgFilePath(@"lock_ext")] ? 1 : 0);
    atomic_store(&gLockOnMagKb,      [fm fileExistsAtPath:cfgFilePath(@"lock_kb")] ? 1 : 0);

    NSString *bundledRotate = [[NSBundle mainBundle] pathForAuxiliaryExecutable:@"rotate_display"];
    if (bundledRotate && fileExistsC([bundledRotate UTF8String])) {
        strlcpy(gRotateBin, [bundledRotate UTF8String], sizeof(gRotateBin));
    }
}

- (NSImage *)symbolImage:(NSString *)primary fallback:(NSString *)fallback {
    NSImage *img = [NSImage imageWithSystemSymbolName:primary accessibilityDescription:@"MateBook Sensors"];
    if (!img && fallback) img = [NSImage imageWithSystemSymbolName:fallback accessibilityDescription:@"MateBook Sensors"];
    if (img) {
        NSImageSymbolConfiguration *cfg = [NSImageSymbolConfiguration configurationWithPointSize:14 weight:NSFontWeightMedium];
        img = [img imageWithSymbolConfiguration:cfg];
        [img setTemplate:YES];
    }
    return img;
}

- (void)updateStatusIcon {
    NSStatusBarButton *btn = self.statusItem.button;
    if (!btn) return;
    SensorSnapshot s;
    pthread_mutex_lock(&gSnapLock);
    s = gSnap;
    pthread_mutex_unlock(&gSnapLock);
    int rotOn = atomic_load(&gEnableRotate) && (s.rotatePausedReason == 0);
    int alsOn = s.nativeAlsEnabled || atomic_load(&gEnableAppAls);

    NSImage *icon = nil;
    if (!rotOn && !alsOn) icon = [self symbolImage:@"lock.fill" fallback:@"lock"];
    else if (!rotOn)      icon = [self symbolImage:@"lock.rotation" fallback:@"sun.max"];
    else                  icon = [self symbolImage:@"rectangle.portrait.rotate" fallback:@"rotate.right"];

    if (icon) { btn.image = icon; btn.title = @""; }
    else      { btn.title = rotOn ? @"⟳" : @"🔒"; }

    NSString *alsDesc = s.nativeAlsEnabled ? @"原生开" : (atomic_load(&gEnableAppAls) ? @"App 60Hz" : @"关");
    int pm = -1;
    size_t pmsz = sizeof(pm);
    NSString *pmDesc = @"";
    if (sysctlbyname("debug.mbesmc.power_mode", &pm, &pmsz, NULL, 0) == 0) {
        pmDesc = (pm == 2) ? @" · 高能25W" : ((pm == 1) ? @" · 均衡15W" : @" · 省电≤10W");
    }
    btn.toolTip = [NSString stringWithFormat:@"MateBook E 助手 (旋转:%@ · 亮度:%@%@)",
                   rotOn ? @"开" : @"锁", alsDesc, pmDesc];
}

- (void)refreshMenuUI {
    SensorSnapshot s;
    pthread_mutex_lock(&gSnapLock);
    s = gSnap;
    pthread_mutex_unlock(&gSnapLock);

    int rotOn = atomic_load(&gEnableRotate);
    int appAlsOn = atomic_load(&gEnableAppAls);

    int touchEn = 0;
    size_t tsz = sizeof(touchEn);
    int hasTouch = (sysctlbyname("debug.mbetouch.enabled", &touchEn, &tsz, NULL, 0) == 0);

    if (s.kextOnline) {
        NSString *pauseStr = (s.rotatePausedReason == 1) ? @" · 外屏锁定中"
                           : (s.rotatePausedReason == 2) ? @" · 键盘锁定中"
                           : (s.alsRamping ? @"（调光中）" : @"");
        self.statusHeaderItem.title = [NSString stringWithFormat:@"MateBook E 2023 · 运行正常%@", pauseStr];
        self.sensorMetricsItem.title = [NSString stringWithFormat:@"方向 %d°   ·   光线 %.1f lux   ·   亮度 %d%%",
                                        s.curDeg, s.lux, (int)lroundf(s.brightness * 100.0f)];
        NSString *alsLabel = s.nativeAlsEnabled ? @"系统原生"
                           : (appAlsOn ? [NSString stringWithFormat:@"App 60Hz (%.2fx)", s.userScale] : @"手动");
        NSString *touchLabel = hasTouch ? (touchEn ? @"开" : @"关") : @"未加载";
        self.accelDetailItem.title = [NSString stringWithFormat:@"调光: %@   ·   触摸屏: %@", alsLabel, touchLabel];
    } else {
        self.statusHeaderItem.title = @"MateBook E 2023 · 未检测到传感器驱动";
        self.sensorMetricsItem.title = @"请确认 MbeIshSensor.kext 已加载";
        self.accelDetailItem.title = @"";
    }

    self.autoRotateItem.state = rotOn ? NSControlStateValueOn : NSControlStateValueOff;
    if (s.nativeAlsAvailable) {
        self.autoAlsItem.title = @"自动调节亮度（系统原生）";
        self.autoAlsItem.state = s.nativeAlsEnabled ? NSControlStateValueOn : NSControlStateValueOff;
    } else {
        self.autoAlsItem.title = @"自动调节亮度 (App 60Hz)";
        self.autoAlsItem.state = appAlsOn ? NSControlStateValueOn : NSControlStateValueOff;
    }
    self.appAlsItem.state = appAlsOn ? NSControlStateValueOn : NSControlStateValueOff;

    self.touchEnableItem.hidden = !hasTouch;
    if (hasTouch) self.touchEnableItem.state = touchEn ? NSControlStateValueOn : NSControlStateValueOff;

    int mt2En = 0; size_t msz = sizeof(mt2En);
    if (sysctlbyname("debug.mbetouch.mt2", &mt2En, &msz, NULL, 0) == 0) {
        self.touchMt2Item.hidden = NO;
        self.touchMt2Item.state = mt2En ? NSControlStateValueOn : NSControlStateValueOff;
    } else {
        self.touchMt2Item.hidden = YES;
    }

    int scroll1f = 0; size_t ssz = sizeof(scroll1f);
    if (sysctlbyname("debug.mbetouch.one_finger_scroll", &scroll1f, &ssz, NULL, 0) == 0) {
        self.touchOneFingerScrollItem.hidden = NO;
        self.touchOneFingerScrollItem.state = scroll1f ? NSControlStateValueOn : NSControlStateValueOff;
    } else {
        self.touchOneFingerScrollItem.hidden = YES;
    }

    self.rot0Item.state   = (s.curDeg == 0)   ? NSControlStateValueOn : NSControlStateValueOff;
    self.rot90Item.state  = (s.curDeg == 90)  ? NSControlStateValueOn : NSControlStateValueOff;
    self.rot180Item.state = (s.curDeg == 180) ? NSControlStateValueOn : NSControlStateValueOff;
    self.rot270Item.state = (s.curDeg == 270) ? NSControlStateValueOn : NSControlStateValueOff;

    int powerMode = -1;
    size_t pmsz = sizeof(powerMode);
    int hasPowerCtl = (sysctlbyname("debug.mbesmc.power_mode", &powerMode, &pmsz, NULL, 0) == 0);
    self.powerSepItem.hidden      = !hasPowerCtl;
    self.powerHeaderItem.hidden   = !hasPowerCtl;
    self.powerQuietItem.hidden    = !hasPowerCtl;
    self.powerBalancedItem.hidden = !hasPowerCtl;
    self.powerPerfItem.hidden     = !hasPowerCtl;
    if (hasPowerCtl) {
        char brief[256] = "";
        unsigned int bMode = (unsigned int)powerMode, bFan = 0, bAcpw = 0, bPl1 = 10000, bImok = 0;
        int bPkgC = 0, bPkgMw = 0, bBatC = 0, bTcpu = 0, bAbnt = 0, bClamp = 0;
        if (readSysctlStr("debug.mbesmc.brief", brief, sizeof(brief)) == 0 &&
            sscanf(brief, "mode=%u pkgC=%d pkgMw=%d fan=%u batC=%d tcpu=%d abnt=%d acpw=%u pl1Mw=%u imok=%u clamp=%d",
                   &bMode, &bPkgC, &bPkgMw, &bFan, &bBatC, &bTcpu, &bAbnt, &bAcpw, &bPl1, &bImok, &bClamp) >= 5) {
            NSString *clampTag = bClamp ? @" [温控回落]" : @"";
            self.powerHeaderItem.title = [NSString stringWithFormat:@"功耗 %.1fW (上限%uW) · CPU %d°C · 风扇 %u RPM%@",
                                          (double)bPkgMw / 1000.0, bPl1 / 1000U, bPkgC, bFan, clampTag];
        } else {
            self.powerHeaderItem.title = @"性能与功耗模式";
        }
        self.powerQuietItem.state    = (powerMode == 0) ? NSControlStateValueOn : NSControlStateValueOff;
        self.powerBalancedItem.state = (powerMode == 1) ? NSControlStateValueOn : NSControlStateValueOff;
        self.powerPerfItem.state     = (powerMode == 2) ? NSControlStateValueOn : NSControlStateValueOff;
    }

    self.lockExtItem.state      = atomic_load(&gLockOnExtDisplay) ? NSControlStateValueOn : NSControlStateValueOff;
    self.lockKbItem.state       = atomic_load(&gLockOnMagKb) ? NSControlStateValueOn : NSControlStateValueOff;
    self.swapPortraitItem.state = atomic_load(&gSwapPortrait) ? NSControlStateValueOn : NSControlStateValueOff;
    self.invertLandItem.state   = atomic_load(&gInvertLandscape) ? NSControlStateValueOn : NSControlStateValueOff;
    self.launchAtLoginItem.state = isLaunchAgentEnabled() ? NSControlStateValueOn : NSControlStateValueOff;
    [self updateStatusIcon];
}

- (void)buildMenu {
    self.menu = [[NSMenu alloc] initWithTitle:@"MateBook Sensors"];
    self.menu.delegate = self;

    self.statusHeaderItem = [[NSMenuItem alloc] initWithTitle:@"MateBook E 传感器" action:nil keyEquivalent:@""];
    self.statusHeaderItem.enabled = NO;
    [self.menu addItem:self.statusHeaderItem];

    self.sensorMetricsItem = [[NSMenuItem alloc] initWithTitle:@"读取中..." action:nil keyEquivalent:@""];
    self.sensorMetricsItem.enabled = NO;
    [self.menu addItem:self.sensorMetricsItem];

    self.accelDetailItem = [[NSMenuItem alloc] initWithTitle:@"" action:nil keyEquivalent:@""];
    self.accelDetailItem.enabled = NO;
    [self.menu addItem:self.accelDetailItem];

    [self.menu addItem:[NSMenuItem separatorItem]];

    self.autoRotateItem = [[NSMenuItem alloc] initWithTitle:@"自动旋转屏幕" action:@selector(toggleAutoRotate:) keyEquivalent:@"r"];
    self.autoRotateItem.target = self;
    [self.menu addItem:self.autoRotateItem];

    self.autoAlsItem = [[NSMenuItem alloc] initWithTitle:@"自动调节亮度" action:@selector(toggleAutoAls:) keyEquivalent:@"b"];
    self.autoAlsItem.target = self;
    [self.menu addItem:self.autoAlsItem];

    self.touchEnableItem = [[NSMenuItem alloc] initWithTitle:@"启用触摸屏" action:@selector(toggleTouch:) keyEquivalent:@"t"];
    self.touchEnableItem.target = self;
    [self.menu addItem:self.touchEnableItem];

    self.touchOneFingerScrollItem = [[NSMenuItem alloc] initWithTitle:@"单指滑动滚动（iPad 模式）" action:@selector(toggleTouch1f:) keyEquivalent:@""];
    self.touchOneFingerScrollItem.target = self;
    [self.menu addItem:self.touchOneFingerScrollItem];

    [self.menu addItem:[NSMenuItem separatorItem]];

    NSMenuItem *rotHeader = [[NSMenuItem alloc] initWithTitle:@"手动方向（点击后将锁定方向）" action:nil keyEquivalent:@""];
    rotHeader.enabled = NO;
    [self.menu addItem:rotHeader];

    self.rot0Item   = [[NSMenuItem alloc] initWithTitle:@"标准横屏 (0°)" action:@selector(selectManualRotation:) keyEquivalent:@"0"];
    self.rot0Item.tag = 0; self.rot0Item.target = self; [self.menu addItem:self.rot0Item];
    self.rot90Item  = [[NSMenuItem alloc] initWithTitle:@"竖屏 (90°)" action:@selector(selectManualRotation:) keyEquivalent:@"9"];
    self.rot90Item.tag = 90; self.rot90Item.target = self; [self.menu addItem:self.rot90Item];
    self.rot180Item = [[NSMenuItem alloc] initWithTitle:@"倒置横屏 (180°)" action:@selector(selectManualRotation:) keyEquivalent:@""];
    self.rot180Item.tag = 180; self.rot180Item.target = self; [self.menu addItem:self.rot180Item];
    self.rot270Item = [[NSMenuItem alloc] initWithTitle:@"竖屏 (270°)" action:@selector(selectManualRotation:) keyEquivalent:@""];
    self.rot270Item.tag = 270; self.rot270Item.target = self; [self.menu addItem:self.rot270Item];

    self.powerSepItem = [NSMenuItem separatorItem];
    [self.menu addItem:self.powerSepItem];

    self.powerHeaderItem = [[NSMenuItem alloc] initWithTitle:@"性能与功耗模式" action:nil keyEquivalent:@""];
    self.powerHeaderItem.enabled = NO;
    [self.menu addItem:self.powerHeaderItem];

    self.powerQuietItem = [[NSMenuItem alloc] initWithTitle:@"静音省电 (≤10W，默认)" action:@selector(selectPowerMode:) keyEquivalent:@""];
    self.powerQuietItem.tag = 0; self.powerQuietItem.target = self; [self.menu addItem:self.powerQuietItem];

    self.powerBalancedItem = [[NSMenuItem alloc] initWithTitle:@"均衡流畅 (15W，适合双屏)" action:@selector(selectPowerMode:) keyEquivalent:@""];
    self.powerBalancedItem.tag = 1; self.powerBalancedItem.target = self; [self.menu addItem:self.powerBalancedItem];

    self.powerPerfItem = [[NSMenuItem alloc] initWithTitle:@"高能性能 (25W，带温控保护)" action:@selector(selectPowerMode:) keyEquivalent:@""];
    self.powerPerfItem.tag = 2; self.powerPerfItem.target = self; [self.menu addItem:self.powerPerfItem];

    [self.menu addItem:[NSMenuItem separatorItem]];

    NSMenuItem *advItem = [[NSMenuItem alloc] initWithTitle:@"高级选项" action:nil keyEquivalent:@""];
    NSMenu *advMenu = [[NSMenu alloc] initWithTitle:@"高级选项"];

    self.lockExtItem = [[NSMenuItem alloc] initWithTitle:@"外接显示器时暂停自动旋转" action:@selector(toggleLockExt:) keyEquivalent:@""];
    self.lockExtItem.target = self; [advMenu addItem:self.lockExtItem];

    self.lockKbItem = [[NSMenuItem alloc] initWithTitle:@"连接磁吸键盘时暂停自动旋转" action:@selector(toggleLockKb:) keyEquivalent:@""];
    self.lockKbItem.target = self; [advMenu addItem:self.lockKbItem];

    [advMenu addItem:[NSMenuItem separatorItem]];

    self.swapPortraitItem = [[NSMenuItem alloc] initWithTitle:@"交换左右竖屏 (90° ↔ 270°)" action:@selector(toggleSwapPortrait:) keyEquivalent:@""];
    self.swapPortraitItem.target = self; [advMenu addItem:self.swapPortraitItem];

    self.invertLandItem = [[NSMenuItem alloc] initWithTitle:@"翻转上下横屏 (0° ↔ 180°)" action:@selector(toggleInvertLand:) keyEquivalent:@""];
    self.invertLandItem.target = self; [advMenu addItem:self.invertLandItem];

    self.touchMt2Item = [[NSMenuItem alloc] initWithTitle:@"触摸屏原生触控板多指手势 (MT2)" action:@selector(toggleTouchMt2:) keyEquivalent:@""];
    self.touchMt2Item.target = self; [advMenu addItem:self.touchMt2Item];

    self.appAlsItem = [[NSMenuItem alloc] initWithTitle:@"使用 App 60Hz 快速调光（替代系统原生）" action:@selector(toggleAppAls:) keyEquivalent:@""];
    self.appAlsItem.target = self; [advMenu addItem:self.appAlsItem];

    NSMenuItem *resetScaleItem = [[NSMenuItem alloc] initWithTitle:@"重置 App 调光偏好 (1.0x)" action:@selector(resetBrightnessScale:) keyEquivalent:@""];
    resetScaleItem.target = self; [advMenu addItem:resetScaleItem];

    NSMenuItem *infoItem = [[NSMenuItem alloc] initWithTitle:@"查看驱动状态详情..." action:@selector(showDriverInfo:) keyEquivalent:@""];
    infoItem.target = self; [advMenu addItem:infoItem];

    advItem.submenu = advMenu;
    [self.menu addItem:advItem];

    self.launchAtLoginItem = [[NSMenuItem alloc] initWithTitle:@"开机自动启动" action:@selector(toggleLaunchAtLogin:) keyEquivalent:@""];
    self.launchAtLoginItem.target = self;
    [self.menu addItem:self.launchAtLoginItem];

    [self.menu addItem:[NSMenuItem separatorItem]];

    NSMenuItem *quitItem = [[NSMenuItem alloc] initWithTitle:@"退出 MateBook Sensors" action:@selector(terminate:) keyEquivalent:@"q"];
    quitItem.target = NSApp;
    [self.menu addItem:quitItem];
}

- (void)toggleAutoRotate:(id)sender {
    (void)sender;
    int next = atomic_load(&gEnableRotate) ? 0 : 1;
    atomic_store(&gEnableRotate, next);
    setFlagFile(@"rotate.lock", next == 0);
    setFlagFile(@"rotate.on",   next == 1);
    wakeSensorEngine();
    [self refreshMenuUI];
}

- (void)toggleAutoAls:(id)sender {
    (void)sender;
    SensorSnapshot s;
    pthread_mutex_lock(&gSnapLock);
    s = gSnap;
    pthread_mutex_unlock(&gSnapLock);
    if (s.nativeAlsAvailable) {
        bool next = !s.nativeAlsEnabled;
        if (next) { atomic_store(&gEnableAppAls, 0); setFlagFile(@"app_als.on", NO); }
        setNativeAlcEnabled(next);
        pthread_mutex_lock(&gSnapLock); gSnap.nativeAlsEnabled = next ? 1 : 0; pthread_mutex_unlock(&gSnapLock);
    } else {
        int next = atomic_load(&gEnableAppAls) ? 0 : 1;
        atomic_store(&gEnableAppAls, next);
        setFlagFile(@"app_als.on", next == 1);
    }
    [self refreshMenuUI];
}

- (void)toggleAppAls:(id)sender {
    (void)sender;
    int next = atomic_load(&gEnableAppAls) ? 0 : 1;
    if (next) {
        setNativeAlcEnabled(false);
        pthread_mutex_lock(&gSnapLock); gSnap.nativeAlsEnabled = 0; pthread_mutex_unlock(&gSnapLock);
    }
    atomic_store(&gEnableAppAls, next);
    setFlagFile(@"app_als.on", next == 1);
    wakeSensorEngine();
    [self refreshMenuUI];
}

- (void)toggleLockExt:(id)sender {
    (void)sender;
    int next = atomic_load(&gLockOnExtDisplay) ? 0 : 1;
    atomic_store(&gLockOnExtDisplay, next);
    setFlagFile(@"lock_ext", next == 1);
    [self refreshMenuUI];
}

- (void)toggleLockKb:(id)sender {
    (void)sender;
    int next = atomic_load(&gLockOnMagKb) ? 0 : 1;
    atomic_store(&gLockOnMagKb, next);
    setFlagFile(@"lock_kb", next == 1);
    [self refreshMenuUI];
}

- (void)toggleSwapPortrait:(id)sender {
    (void)sender;
    int next = atomic_load(&gSwapPortrait) ? 0 : 1;
    atomic_store(&gSwapPortrait, next);
    setFlagFile(@"swap_portrait", next == 1);
    [self refreshMenuUI];
}

- (void)toggleInvertLand:(id)sender {
    (void)sender;
    int next = atomic_load(&gInvertLandscape) ? 0 : 1;
    atomic_store(&gInvertLandscape, next);
    setFlagFile(@"invert_landscape", next == 1);
    [self refreshMenuUI];
}

- (void)toggleTouch:(id)sender {
    (void)sender;
    int cur = 1; size_t sz = sizeof(cur);
    if (sysctlbyname("debug.mbetouch.enabled", &cur, &sz, NULL, 0) == 0) {
        int next = cur ? 0 : 1;
        sysctlbyname("debug.mbetouch.enabled", NULL, NULL, &next, sizeof(next));
    }
    [self refreshMenuUI];
}

- (void)toggleTouchMt2:(id)sender {
    (void)sender;
    int cur = 1; size_t sz = sizeof(cur);
    if (sysctlbyname("debug.mbetouch.mt2", &cur, &sz, NULL, 0) == 0) {
        int next = cur ? 0 : 1;
        sysctlbyname("debug.mbetouch.mt2", NULL, NULL, &next, sizeof(next));
    }
    [self refreshMenuUI];
}

- (void)toggleTouch1f:(id)sender {
    (void)sender;
    int cur = 1; size_t sz = sizeof(cur);
    if (sysctlbyname("debug.mbetouch.one_finger_scroll", &cur, &sz, NULL, 0) == 0) {
        int next = cur ? 0 : 1;
        sysctlbyname("debug.mbetouch.one_finger_scroll", NULL, NULL, &next, sizeof(next));
    }
    [self refreshMenuUI];
}

- (void)selectManualRotation:(NSMenuItem *)sender {
    atomic_store(&gEnableRotate, 0);
    setFlagFile(@"rotate.lock", YES);
    atomic_store(&gManualDegReq, (int)sender.tag);
    wakeSensorEngine();
    [self refreshMenuUI];
}

- (void)selectPowerMode:(NSMenuItem *)sender {
    int mode = (int)sender.tag;
    if (mode < 0 || mode > 2) return;
    sysctlbyname("debug.mbesmc.power_mode", NULL, NULL, &mode, sizeof(mode));
    [self refreshMenuUI];
}

- (void)resetBrightnessScale:(id)sender {
    (void)sender;
    atomic_store(&gResetScaleReq, 1);
}

- (void)toggleLaunchAtLogin:(id)sender {
    (void)sender;
    setLaunchAgentEnabled(!isLaunchAgentEnabled());
    [self refreshMenuUI];
}

static int parseUintAfter(const char *hay, const char *needle, unsigned int *out) {
    if (!hay || !needle || !out) return 0;
    const char *p = strstr(hay, needle);
    if (!p) return 0;
    p += strlen(needle);
    return sscanf(p, "%u", out) == 1;
}

static int parsePairAfter(const char *hay, const char *needle, unsigned int *a, unsigned int *b) {
    if (!hay || !needle || !a || !b) return 0;
    const char *p = strstr(hay, needle);
    if (!p) return 0;
    p += strlen(needle);
    return sscanf(p, "%u/%u", a, b) == 2;
}

static int readWexDcsBacklight(uint32_t *calls, uint32_t *blVal, uint32_t *dcsCur, uint32_t *dcsMax) {
    io_registry_entry_t root = IORegistryGetRootEntry(kIOMainPortDefault);
    if (root == IO_OBJECT_NULL) return 0;
    CFTypeRef val = IORegistryEntryCreateCFProperty(root, CFSTR("WEXDSIDCSBacklight"), kCFAllocatorDefault, 0);
    IOObjectRelease(root);
    if (!val) return 0;
    int ok = 0;
    if (CFGetTypeID(val) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)val) >= 44) {
        uint32_t u[11] = {0};
        CFDataGetBytes((CFDataRef)val, CFRangeMake(0, sizeof(u)), (UInt8 *)u);
        if (calls)  *calls  = u[1];
        if (blVal)  *blVal  = u[5];
        if (dcsCur) *dcsCur = u[7];
        if (dcsMax) *dcsMax = u[9];
        ok = 1;
    }
    CFRelease(val);
    return ok;
}

- (void)showDriverInfo:(id)sender {
    (void)sender;
    SensorSnapshot s;
    pthread_mutex_lock(&gSnapLock);
    s = gSnap;
    pthread_mutex_unlock(&gSnapLock);

    char ishInfo[2048] = "";
    char ishSens[2048] = "";
    char touchInfo[1024] = "";
    char smcInfo[1536] = "";
    char smcBrief[256] = "";
    int hasIsh   = (readSysctlStr("debug.mbeish.info", ishInfo, sizeof(ishInfo)) == 0);
    int hasSens  = (readSysctlStr("debug.mbeish.sensors", ishSens, sizeof(ishSens)) == 0);
    int hasTouch = (readSysctlStr("debug.mbetouch.info", touchInfo, sizeof(touchInfo)) == 0);
    int hasSmc   = (readSysctlStr("debug.mbesmc.info", smcInfo, sizeof(smcInfo)) == 0);
    int hasBrief = (readSysctlStr("debug.mbesmc.brief", smcBrief, sizeof(smcBrief)) == 0);

    NSMutableArray<NSString *> *lines = [NSMutableArray array];

    // 1. Intel ISH Accelerometer & ALS (MbeIshSensor)
    if (hasIsh) {
        unsigned int irqCnt = 0, txDrop = 0, badPkts = 0, activeCnt = 0;
        unsigned int vsmc = 0, nub = 0, suspS = 0, resS = 0;
        parseUintAfter(ishInfo, "irqCnt=", &irqCnt);
        parseUintAfter(ishInfo, "txDrop=", &txDrop);
        parseUintAfter(ishInfo, "badPkts=", &badPkts);
        parseUintAfter(ishInfo, "active=", &activeCnt);
        parseUintAfter(ishInfo, "submitted=", &vsmc);
        parseUintAfter(ishInfo, "nub=", &nub);
        parsePairAfter(ishInfo, "susp=", &suspS, &resS);

        [lines addObject:[NSString stringWithFormat:@"【重力传感器】 %@ · Intel ISH (8086:51FC)",
                          s.accelValid ? @"✓ 正常" : @"✗ 未就绪"]];
        [lines addObject:[NSString stringWithFormat:@"    屏幕方向 %d° · 重力 (%d, %d, %d) mg · 异常 %u 次",
                          s.curDeg, s.ax, s.ay, s.az, txDrop + badPkts]];

        NSString *alsMode = s.nativeAlsEnabled ? @"系统原生自动亮度"
                          : (atomic_load(&gEnableAppAls) ? @"App 60Hz 快速调光" : @"手动亮度");
        [lines addObject:[NSString stringWithFormat:@"【光线传感器】 %@ · ISH ALS（%@）",
                          s.alsValid ? @"✓ 正常" : @"✗ 未就绪", (vsmc && nub) ? @"已接入系统原生" : @"独立模式"]];
        [lines addObject:[NSString stringWithFormat:@"    当前光线 %.1f lux · 调光模式: %@",
                          s.lux, alsMode]];
        [lines addObject:[NSString stringWithFormat:@"    活跃传感器 %u 路 · 中断 %u 次 · 休眠/唤醒 %u/%u 次",
                          activeCnt, irqCnt, suspS, resS]];
    } else {
        [lines addObject:@"【重力 / 光线传感器】 ✗ 驱动未加载 (MbeIshSensor.kext)"];
    }

    // 2. Touchscreen & Stylus (MbeSpiTouch)
    if (hasTouch) {
        unsigned int tOk = 0, hidOk = 0, pkt = 0, tErr = 0, tRot = 0, suspT = 0, resT = 0;
        unsigned int mt2En = 0, voodooOk = 0, mt2Cnt = 0, scroll1f = 0;
        parseUintAfter(touchInfo, "touch=", &tOk);
        parseUintAfter(touchInfo, "hid=", &hidOk);
        parseUintAfter(touchInfo, "pkt=", &pkt);
        parseUintAfter(touchInfo, "err=", &tErr);
        parseUintAfter(touchInfo, "rot=", &tRot);
        parsePairAfter(touchInfo, "susp=", &suspT, &resT);
        const int hasMt2Info = parseUintAfter(touchInfo, "mt2=", &mt2En);
        const int has1fInfo  = parseUintAfter(touchInfo, "1fscroll=", &scroll1f);
        if (hasMt2Info) {
            parseUintAfter(touchInfo, "voodoo=", &voodooOk);
            const char *mt2Part = strstr(touchInfo, "mt2=");
            if (mt2Part) parseUintAfter(mt2Part, "cnt=", &mt2Cnt);
        }
        int touchEn = 1;
        size_t tsz = sizeof(touchEn);
        (void)sysctlbyname("debug.mbetouch.enabled", &touchEn, &tsz, NULL, 0);

        NSString *tState = (!tOk || !hidOk) ? @"✗ 未就绪" : (touchEn ? @"✓ 正常（已启用）" : @"⏸ 已停用");
        NSString *mt2Str = !hasMt2Info ? @"基础双指滚动"
                         : (mt2En && voodooOk ? [NSString stringWithFormat:@"原生 MT2 已接入 (%u 帧)", mt2Cnt]
                                              : (mt2En ? @"等待 VoodooInput" : @"基础双指滚动（已关闭 MT2）"));
        NSString *modeStr = has1fInfo ? (scroll1f ? @"iPad 单指滚动" : @"鼠标单指拖拽") : @"鼠标单指拖拽";
        [lines addObject:[NSString stringWithFormat:@"【触摸屏与触控笔】 %@ · Goodix GT7986U (SPI2)", tState]];
        [lines addObject:[NSString stringWithFormat:@"    手势: %@ · 单指模式: %@ · 坐标 %u°", mt2Str, modeStr, tRot]];
        [lines addObject:[NSString stringWithFormat:@"    触控包 %u · 休眠/唤醒 %u/%u · 异常 %u 次",
                          pkt, suspT, resT, tErr]];
    } else {
        [lines addObject:@"【触摸屏与触控笔】 ✗ 驱动未加载 (MbeSpiTouch.kext)"];
    }

    // 3. Built-in OLED Backlight (WhateverXe Dual-Link MIPI DSI DCS 0x51)
    uint32_t dcsCalls = 0, dcsBl = 0, dcsCur = 0, dcsMax = 0;
    if (readWexDcsBacklight(&dcsCalls, &dcsBl, &dcsCur, &dcsMax)) {
        [lines addObject:@"【内建屏背光】 ✓ 正常 · 双路 MIPI DSI OLED (DCS 0x51)"];
        [lines addObject:[NSString stringWithFormat:@"    当前亮度 %d%% · DCS 0x%x / 0x%x · 调光 %u 次",
                          (int)lroundf(s.brightness * 100.0f), dcsCur, dcsMax, dcsCalls]];
    }

    // 4. Power, Fan & Wingtech EC Sensors (MbeSmcSensors)
    if (hasBrief) {
        unsigned int bMode = 0, bFan = 0, bAcpw = 0, bPl1 = 10000, bImok = 0;
        int bPkgC = 0, bPkgMw = 0, bBatC = 0, bTcpu = 0, bAbnt = 0, bClamp = 0;
        if (sscanf(smcBrief, "mode=%u pkgC=%d pkgMw=%d fan=%u batC=%d tcpu=%d abnt=%d acpw=%u pl1Mw=%u imok=%u clamp=%d",
                   &bMode, &bPkgC, &bPkgMw, &bFan, &bBatC, &bTcpu, &bAbnt, &bAcpw, &bPl1, &bImok, &bClamp) >= 9) {
            NSString *mName = (bMode == 2) ? @"高能性能 (25W)"
                            : ((bMode == 1) ? @"均衡流畅 (15W)" : @"静音省电 (≤10W)");
            [lines addObject:[NSString stringWithFormat:@"【功耗与散热】 ✓ 正常 · %@%@",
                              mName, bClamp ? @" [温控回落中]" : @""]];
            [lines addObject:[NSString stringWithFormat:@"    整机功耗 %.1fW (PL1 %uW) · CPU %d°C · 风扇 %u RPM",
                              (double)bPkgMw / 1000.0, bPl1 / 1000U, bPkgC, bFan]];
            [lines addObject:[NSString stringWithFormat:@"    主板 %d°C · 机身 %d°C · 电池 %d°C · 适配器 %uW",
                              bTcpu, bAbnt, bBatC, bAcpw]];
        }
    }

    NSAlert *alert = [[NSAlert alloc] init];
    alert.messageText = @"MateBook E 2023 硬件与驱动状态";
    alert.informativeText = [lines componentsJoinedByString:@"\n"];
    [alert addButtonWithTitle:@"好"];
    [alert addButtonWithTitle:@"复制原始调试信息"];
    [NSApp activateIgnoringOtherApps:YES];
    if ([alert runModal] == NSAlertSecondButtonReturn) {
        NSString *raw = [NSString stringWithFormat:@"mbeish.info:\n%s\nmbeish.sensors:\n%s\nmbetouch.info:\n%s\nmbesmc.info:\n%s\ndcs_bl: calls=%u bl=%u dcs=0x%x/0x%x\n",
                         hasIsh ? ishInfo : "(not loaded)",
                         hasSens ? ishSens : "(not loaded)",
                         hasTouch ? touchInfo : "(not loaded)",
                         hasSmc ? smcInfo : "(not loaded)",
                         dcsCalls, dcsBl, dcsCur, dcsMax];
        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        [pb setString:raw forType:NSPasteboardTypeString];
    }
}

- (void)menuWillOpen:(NSMenu *)menu {
    (void)menu;
    atomic_store(&gMenuOpen, 1);
    wakeSensorEngine();
    [self refreshMenuUI];
    [self.menuTimer invalidate];
    self.menuTimer = [NSTimer timerWithTimeInterval:0.50 target:self selector:@selector(refreshMenuUI) userInfo:nil repeats:YES];
    [[NSRunLoop mainRunLoop] addTimer:self.menuTimer forMode:NSEventTrackingRunLoopMode];
}

- (void)menuDidClose:(NSMenu *)menu {
    (void)menu;
    atomic_store(&gMenuOpen, 0);
    [self.menuTimer invalidate];
    self.menuTimer = nil;
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    (void)notification;
    NSArray<NSRunningApplication *> *running = [NSRunningApplication runningApplicationsWithBundleIdentifier:kBundleID];
    if (running.count > 1) {
        [NSApp terminate:nil];
        return;
    }
    [self loadInitialFlags];
    self.statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    [self buildMenu];
    self.statusItem.menu = self.menu;
    [self updateStatusIcon];
    registerWifiHotKey();

    if (pthread_create(&_engineThread, NULL, sensorEngineThread, NULL) == 0) {
        self.engineStarted = YES;
    }
}

- (void)applicationWillTerminate:(NSNotification *)notification {
    (void)notification;
    atomic_store(&gRunning, 0);
    wakeSensorEngine();
    if (self.engineStarted) {
        pthread_join(_engineThread, NULL);
        self.engineStarted = NO;
    }
}

@end

int main(int argc, const char *argv[]) {
    (void)argc; (void)argv;
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
        AppDelegate *delegate = [[AppDelegate alloc] init];
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
