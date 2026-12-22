//
//  mb_cpufriend.cpp
//  MateBookE2023Fix
//
//  Zero-Lilu-trampoline-pool X86PlatformPlugin::configResourceCallback hook
//  for Huawei MateBook E 2023 (i7-1260U, Alder Lake-U, macOS Tahoe 26).
//
//  Why built-in instead of stock CPUFriend.kext:
//  On this platform, WhateverXe + SimpleHDA + AMFIAnchor + MateBookE2023Fix
//  exhaust Lilu's fixed 4096 B tempExecutableMemory trampoline pool before
//  X86PlatformPlugin loads, causing stock CPUFriend's routeMultiple() to fail
//  silently (identical to the AppleALC pool exhaustion bug).
//
//  This module tries Lilu's routeFunctionLong first (verifying 0x25FF was
//  actually written) and seamlessly falls back to a dedicated executable
//  trampoline slot inside MateBookE2023Fix's own __TEXT,__text section via
//  KernelPatcher::routeBlock(..., buildWrapper=false, kernelRoute=true),
//  consuming 0 bytes of Lilu's trampoline pool.
//
//  Reads "cf-frequency-data" from AppleACPICPU (injected by
//  CPUFriendDataProvider.kext or ACPI _DSM) and exposes live diagnostics via
//  IORegistry root property "MBE2023CPUFriendDiag".
//

#include "mb_cpufriend.hpp"

#include <Headers/kern_api.hpp>
#include <Headers/kern_disasm.hpp>
#include <Headers/kern_patcher.hpp>
#include <Headers/kern_util.hpp>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSerialize.h>

extern "C" uint8_t mbeCpuTrampolinePool[128];
asm(
    ".text\n"
    ".align 4\n"
    ".globl _mbeCpuTrampolinePool\n"
    "_mbeCpuTrampolinePool:\n"
    ".rept 128\n"
    ".byte 0x90\n"
    ".endr\n"
);

namespace {

// Diagnostics exported via IORegistry root property "MBE2023CPUFriendDiag" (16 x u32):
//  [0] = stage (0=init, 1=kextMatched, 2=symFound, 3=routedOK, 4=callbackReplaced, 0xE1..0xE5=err)
//  [1] = routeMode (0=none, 1=liluPool, 2=localTextTrampoline)
//  [2] = targetOrigFirst4 (expect 0xe5894855 for standard push rbp; mov rbp, rsp)
//  [3] = prologLen (bytes copied into local trampoline, >=14)
//  [4] = targetAfterFirst4 (expect low16 == 0x25ff)
//  [5] = targetLiveFirst4 (sampled live at ioreg read time)
//  [6] = callbackCalls (total calls to X86PlatformPlugin::configResourceCallback)
//  [7] = replacedCalls (calls where cf-frequency-data replaced resourceData)
//  [8] = origDataLen (last original Apple plist length)
//  [9] = customDataLen (length of cf-frequency-data injected)
// [10] = dataSource (0=none, 1=AppleACPICPU, 2=AppleACPICPU provider)
// [11] = lastResultIn (kern_return_t passed to callback)
// [12] = targetOffsetInKext
// [13] = liluRouteRetLo (low32 of routeFunctionLong return)
// [14] = reserved
// [15] = version (0x010400 = v1.4.0)
static uint32_t gDiag[16] {
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0x010400U
};

static bool gDebugLog = false;
static mach_vm_address_t gTargetAddr = 0;
static mach_vm_address_t gOrgCallback = 0;
static OSData *gCachedFreqData = nullptr;
static volatile int32_t gCacheLock = 0;

static inline void copyBytes(uint8_t *dst, const uint8_t *src, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        dst[i] = src[i];
    }
}

static inline void writeU64LE(uint8_t *dst, uint64_t v) {
    for (unsigned i = 0; i < 8; ++i) {
        dst[i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFU);
    }
}

static OSData *lookupFrequencyData() {
    auto cached = __atomic_load_n(&gCachedFreqData, __ATOMIC_ACQUIRE);
    if (cached) return cached;

    // Spin briefly to serialize one-time lookup
    while (__atomic_exchange_n(&gCacheLock, 1, __ATOMIC_ACQUIRE) != 0) {
        IODelay(10);
    }
    cached = __atomic_load_n(&gCachedFreqData, __ATOMIC_RELAXED);
    if (cached) {
        __atomic_store_n(&gCacheLock, 0, __ATOMIC_RELEASE);
        return cached;
    }

    OSData *found = nullptr;
    uint32_t src = 0;
    if (auto matching = IOService::serviceMatching("AppleACPICPU")) {
        if (auto iter = IOService::getMatchingServices(matching)) {
            while (auto obj = iter->getNextObject()) {
                auto cpu = OSDynamicCast(IOService, obj);
                if (!cpu) continue;
                if (auto prop = OSDynamicCast(OSData, cpu->getProperty("cf-frequency-data"))) {
                    if (prop->getLength() > 0) {
                        prop->retain();
                        found = prop;
                        src = 1;
                        break;
                    }
                }
                if (auto prov = cpu->getProvider()) {
                    if (auto prop = OSDynamicCast(OSData, prov->getProperty("cf-frequency-data"))) {
                        if (prop->getLength() > 0) {
                            prop->retain();
                            found = prop;
                            src = 2;
                            break;
                        }
                    }
                }
            }
            iter->release();
        }
        matching->release();
    }

    if (found) {
        gDiag[9] = found->getLength();
        gDiag[10] = src;
        __atomic_store_n(&gCachedFreqData, found, __ATOMIC_RELEASE);
        IOLog("MBE23-CPUF: loaded cf-frequency-data (%u B, src=%u)\n", found->getLength(), src);
    } else {
        IOLog("MBE23-CPUF: cf-frequency-data not found on AppleACPICPU\n");
    }

    __atomic_store_n(&gCacheLock, 0, __ATOMIC_RELEASE);
    return found;
}

static void wrapConfigResourceCallback(uint32_t requestTag, kern_return_t result,
                                       const void *resourceData, uint32_t resourceDataLength,
                                       void *context) {
    __atomic_fetch_add(&gDiag[6], 1U, __ATOMIC_RELAXED);
    gDiag[8] = resourceDataLength;
    gDiag[11] = static_cast<uint32_t>(result);

    if (auto freq = lookupFrequencyData()) {
        const void *customPtr = freq->getBytesNoCopy();
        const uint32_t customLen = freq->getLength();
        if (customPtr && customLen > 0) {
            resourceData = customPtr;
            resourceDataLength = customLen;
            result = kOSReturnSuccess;
            __atomic_fetch_add(&gDiag[7], 1U, __ATOMIC_RELAXED);
            gDiag[0] = 4;
            IOLog("MBE23-CPUF: injected custom X86PlatformPlugin profile (%u B, orig=%u B)\n",
                  customLen, gDiag[8]);
        }
    } else if (gDebugLog) {
        IOLog("MBE23-CPUF: pass-through original profile (%u B, res=0x%x)\n",
              resourceDataLength, static_cast<unsigned>(result));
    }

    FunctionCast(wrapConfigResourceCallback, gOrgCallback)(
        requestTag, result, resourceData, resourceDataLength, context);
}

static size_t computeSafePrologLen(mach_vm_address_t target) {
    size_t off = 0;
    while (off < 14) {
        hde64s hs {};
        const size_t len = Disassembler::hdeDisasm(target + off, &hs);
        if (len == 0 || (hs.flags & F_ERROR)) {
            return 0;
        }
        // Reject relative branches/calls and RIP-relative ModRM ([rip+disp32])
        if (hs.flags & F_RELATIVE) {
            return 0;
        }
        if ((hs.flags & F_MODRM) && hs.modrm_mod == 0 && hs.modrm_rm == 5) {
            return 0;
        }
        off += len;
        if (off > 32) {
            return 0;
        }
    }
    return off;
}

static bool routeWithLocalTrampoline(KernelPatcher &patcher, mach_vm_address_t target,
                                     mach_vm_address_t replacement, mach_vm_address_t &orgOut) {
    if (!target || !replacement) return false;

    const auto origFirst4 = *reinterpret_cast<const uint32_t *>(target);
    gDiag[2] = origFirst4;

    // 1. Try Lilu's standard routeFunctionLong first, but strictly verify 0x25FF was written
    const auto tramp = patcher.routeFunctionLong(target, replacement, true, true, true);
    patcher.clearError();
    gDiag[13] = static_cast<uint32_t>(tramp & 0xFFFFFFFFULL);

    if (tramp >= 0x1001ULL && *reinterpret_cast<const uint16_t *>(target) == 0x25FFU) {
        orgOut = tramp;
        gDiag[1] = 1;
        gDiag[4] = *reinterpret_cast<const uint32_t *>(target);
        return true;
    }

    // Abort if target was partially modified in an unexpected way
    if (*reinterpret_cast<const uint16_t *>(target) == 0x25FFU) {
        gDiag[0] = 0xE2;
        return false;
    }

    // 2. Lilu 4KB trampoline pool exhausted -> use our own __TEXT,__text trampoline slot
    const size_t prologLen = computeSafePrologLen(target);
    gDiag[3] = static_cast<uint32_t>(prologLen);
    if (prologLen < 14 || prologLen > 32) {
        gDiag[0] = 0xE3;
        IOLog("MBE23-CPUF: unsafe prologue at 0x%llx (len=%zu orig=0x%08x)\n",
              target, prologLen, origFirst4);
        return false;
    }

    uint8_t trampBuf[48] {};
    copyBytes(trampBuf, reinterpret_cast<const uint8_t *>(target), prologLen);
    trampBuf[prologLen + 0] = 0xFF;
    trampBuf[prologLen + 1] = 0x25;
    trampBuf[prologLen + 2] = 0x00;
    trampBuf[prologLen + 3] = 0x00;
    trampBuf[prologLen + 4] = 0x00;
    trampBuf[prologLen + 5] = 0x00;
    writeU64LE(trampBuf + prologLen + 6, target + prologLen);

    const auto poolAddr = reinterpret_cast<mach_vm_address_t>(&mbeCpuTrampolinePool[0]);
    patcher.routeBlock(poolAddr, trampBuf, prologLen + 14, false, true);
    if (patcher.getError() != KernelPatcher::Error::NoError) {
        patcher.clearError();
        gDiag[0] = 0xE4;
        IOLog("MBE23-CPUF: routeBlock failed writing local trampoline\n");
        return false;
    }

    uint8_t jmpBuf[14] { 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00 };
    writeU64LE(jmpBuf + 6, replacement);

    patcher.routeBlock(target, jmpBuf, sizeof(jmpBuf), false, true);
    if (patcher.getError() != KernelPatcher::Error::NoError ||
        *reinterpret_cast<const uint16_t *>(target) != 0x25FFU) {
        patcher.clearError();
        gDiag[0] = 0xE5;
        IOLog("MBE23-CPUF: routeBlock failed patching target entry\n");
        return false;
    }

    orgOut = poolAddr;
    gDiag[1] = 2;
    gDiag[4] = *reinterpret_cast<const uint32_t *>(target);
    return true;
}

static const char *kX86PPPaths[] {
    "/System/Library/Extensions/IOPlatformPluginFamily.kext/Contents/PlugIns/X86PlatformPlugin.kext/Contents/MacOS/X86PlatformPlugin"
};

static KernelPatcher::KextInfo kX86PPKext[] {
    { "com.apple.driver.X86PlatformPlugin", kX86PPPaths, 1, {true}, {}, KernelPatcher::KextInfo::Unloaded },
};

static void processX86PP(void *, KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size) {
    if (index != kX86PPKext[0].loadIndex) return;
    gDiag[0] = 1;

    const auto sym = patcher.solveSymbol(index, "__ZN17X86PlatformPlugin22configResourceCallbackEjiPKvjPv");
    patcher.clearError();
    if (!sym || sym < address || sym + 32 > address + size) {
        gDiag[0] = 0xE1;
        IOLog("MBE23-CPUF: failed to resolve X86PlatformPlugin::configResourceCallback\n");
        return;
    }

    gDiag[0] = 2;
    gTargetAddr = sym;
    gDiag[12] = static_cast<uint32_t>(sym - address);

    if (routeWithLocalTrampoline(
            patcher, sym, reinterpret_cast<mach_vm_address_t>(wrapConfigResourceCallback), gOrgCallback)) {
        gDiag[0] = 3;
        IOLog("MBE23-CPUF: routed X86PlatformPlugin::configResourceCallback (mode=%u prolog=%u orig=0x%08x after=0x%08x)\n",
              gDiag[1], gDiag[3], gDiag[2], gDiag[4]);
    }
}

static bool serDiag(void *, void *, OSSerialize *s) {
    uint32_t copy[16];
    for (unsigned i = 0; i < 16; ++i) copy[i] = gDiag[i];
    if (gTargetAddr) {
        copy[5] = *reinterpret_cast<const uint32_t *>(gTargetAddr);
    }
    auto d = OSData::withBytes(copy, sizeof(copy));
    if (!d) return false;
    const bool ok = d->serialize(s);
    d->release();
    return ok;
}

static void publishDiagnostics() {
    auto root = IORegistryEntry::getRegistryRoot();
    if (!root) return;
    if (auto s = OSSerializer::forTarget(nullptr, serDiag)) {
        root->setProperty("MBE2023CPUFriendDiag", s);
        s->release();
    }
}

} // namespace

void MBCPUFriend::init(bool debugLog) {
    gDebugLog = debugLog;
    publishDiagnostics();
    lilu.onKextLoadForce(kX86PPKext, arrsize(kX86PPKext), processX86PP, nullptr);
}
