//
//  kern_start.cpp
//  MateBookE2023Fix
//
//  Standalone Lilu plugin for Huawei MateBook E 2023 (DRR-WXX).
//  Phase 1: Original magnetic keyboard & 5-finger PTP trackpad (12d1:10b8).
//

#include <Headers/plugin_start.hpp>
#include <Headers/kern_api.hpp>
#include <IOKit/IOLib.h>

#include "mb_keyboard.hpp"
#include "mb_touch.hpp"
#include "mb_fs2119.hpp"
#include "mb_cpufriend.hpp"
#include "mb_xhci.hpp"
#include "mb_pmdiag.hpp"
#include "mb_pcid3.hpp"
#include "mb_idisp.hpp"

static const char *bootargOff[] {
    "-mbe23off"
};

static const char *bootargDebug[] {
    "-mbe23dbg"
};

static const char *bootargBeta[] {
    "-mbe23beta"
};

PluginConfiguration ADDPR(config) {
    xStringify(PRODUCT_NAME),
    parseModuleVersion(xStringify(MODULE_VERSION)),
    LiluAPI::AllowNormal | LiluAPI::AllowInstallerRecovery | LiluAPI::AllowSafeMode,
    bootargOff,
    arrsize(bootargOff),
    bootargDebug,
    arrsize(bootargDebug),
    bootargBeta,
    arrsize(bootargBeta),
    KernelVersion::BigSur,
    KernelVersion::Tahoe,
    []() {
        const bool dbg = checkKernelArgument("-mbe23dbg");
        const bool noAmp = checkKernelArgument("-mbe23-no-amp");
        const bool noCpuf = checkKernelArgument("-mbe23-no-cpuf");
        const bool noXhci = checkKernelArgument("-mbe23-no-xhci");
        const bool noPmDiag = checkKernelArgument("-mbe23-no-pmdiag");
        const bool noD3 = checkKernelArgument("-mbe23-no-d3");
        const bool noTdmD3 = checkKernelArgument("-mbe23-no-tdm-d3");
        const bool noIdisp = checkKernelArgument("-mbe23-no-idisp");
        const bool idispRo = checkKernelArgument("-mbe23-idisp-ro");
        IOLog("MBE23: MateBookE2023Fix %s init (dbg=%d noAmp=%d noCpuf=%d noXhci=%d noD3=%d noIdisp=%d)\n",
              xStringify(MODULE_VERSION), dbg ? 1 : 0, noAmp ? 1 : 0, noCpuf ? 1 : 0, noXhci ? 1 : 0, noD3 ? 1 : 0, noIdisp ? 1 : 0);
        MBTouch::init(dbg);
        MBKeyboard::init(dbg);
        if (!noAmp) {
            MBFS2119::init(dbg);
        }
        if (!noCpuf) {
            MBCPUFriend::init(dbg);
        }
        if (!noXhci) {
            MBXHCI::init(dbg);
        }
        if (!noPmDiag) {
            MBPMDiag::init();
        }
        if (!noD3) {
            MBPciD3::init(noTdmD3, dbg);
        }
        if (!noIdisp) {
            MBiDisp::init(idispRo, dbg);
        }
    }
};

extern "C" {
extern kern_return_t _start(kmod_info_t *, void *);
extern kern_return_t _stop(kmod_info_t *, void *);
extern kern_return_t MateBookE2023Fix_kern_start(kmod_info_t *, void *);
extern kern_return_t MateBookE2023Fix_kern_stop(kmod_info_t *, void *);
__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(org.matebooke.MateBookE2023Fix, "1.8.4", _start, _stop)
__attribute__((visibility("hidden"))) kmod_start_func_t *_realmain = MateBookE2023Fix_kern_start;
__attribute__((visibility("hidden"))) kmod_stop_func_t *_antimain = MateBookE2023Fix_kern_stop;
__attribute__((visibility("hidden"))) int _kext_apple_cc = __APPLE_CC__;
}
