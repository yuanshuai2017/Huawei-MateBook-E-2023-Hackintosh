//
//  mb_fs2119.cpp
//  MateBookE2023Fix
//
//  Self-contained FourSemi FS2119 dual smart-amplifier driver for
//  Huawei MateBook E 2023 (DRR-WXX, SSID 1EC9:3E65):
//  1. Resolves all 4 HWSP0001 power/reset GPIOs via BIOS ACPI methods
//     (GGRP / GNMB / GADR / SGOV) and drives them OUTPUT HIGH (+60ms settle).
//  2. Talks directly to Intel Alder Lake LPSS DesignWare I2C0 (8086:51E8, 00:15.0)
//     in polling mode (zero VoodooI2C / VoodooGPIO dependency).
//  3. Verifies FS2119 chip ID 0x2019 on 0x69 (master/left) and 0x6b (slave/right),
//     runs the verified Huawei register init sequences (group2 + group3 + unmute).
//  4. Hooks IOAudioEngine::startAudioEngine / resumeAudioEngine to guarantee
//     FS2119 PLL lock 100ms after CX11970 48kHz BCLK begins, plus handles
//     system sleep mute & wake re-initialization.
//  5. Exports complete MBE2023FS2119Diag & MBE2023FS2119GPIOs IORegistry probes.
//

#include "mb_fs2119.hpp"
#include "mb_idisp.hpp"

#include <Headers/kern_patcher.hpp>
#include <Headers/kern_util.hpp>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSerialize.h>

namespace {

static constexpr uint8_t kFS2119MasterAddr = 0x69;
static constexpr uint8_t kFS2119SlaveAddr  = 0x6b;
static constexpr uint16_t kFS2119ChipId    = 0x2019;
static constexpr uint32_t kDWCompType      = 0x44570140U; // 'DW\x01@'

// Exact 4 Intel Alder Lake-P GPIO_PAD IDs from DSDT.aml HWSP._CRS GNUM() calls
static constexpr uint32_t kHWSPPowerPads[4] {
    0x090E000CU, // GPIN (GBUF)
    0x09070011U, // UPIN (UBUF)
    0x09080013U, // PPIN (PBUF)
    0x09020008U, // QPIN (QBUF)
};

// DesignWare I2C register offsets (Intel LPSS BAR0)
static constexpr uint32_t kIC_CON            = 0x00;
static constexpr uint32_t kIC_TAR            = 0x04;
static constexpr uint32_t kIC_DATA_CMD       = 0x10;
static constexpr uint32_t kIC_FS_SCL_HCNT    = 0x1C;
static constexpr uint32_t kIC_FS_SCL_LCNT    = 0x20;
static constexpr uint32_t kIC_INTR_MASK      = 0x30;
static constexpr uint32_t kIC_RAW_INTR_STAT  = 0x34;
static constexpr uint32_t kIC_CLR_INTR       = 0x40;
static constexpr uint32_t kIC_CLR_TX_ABRT    = 0x54;
static constexpr uint32_t kIC_ENABLE         = 0x6C;
static constexpr uint32_t kIC_STATUS         = 0x70;
static constexpr uint32_t kIC_SDA_HOLD       = 0x7C;
static constexpr uint32_t kIC_TX_ABRT_SOURCE = 0x80;
static constexpr uint32_t kIC_ENABLE_STATUS  = 0x9C;
static constexpr uint32_t kIC_COMP_TYPE      = 0xFC;
static constexpr uint32_t kLPSS_CLOCK_PARAMS = 0x200;
static constexpr uint32_t kLPSS_RESETS       = 0x204;

static constexpr uint32_t kIC_CON_MASTER        = 0x01;
static constexpr uint32_t kIC_CON_SPEED_FAST    = 0x04; // 400 kHz
static constexpr uint32_t kIC_CON_RESTART_EN    = 0x20;
static constexpr uint32_t kIC_CON_SLAVE_DISABLE = 0x40;

static constexpr uint32_t kIC_STATUS_TFNF = (1U << 1);
static constexpr uint32_t kIC_STATUS_TFE  = (1U << 2);
static constexpr uint32_t kIC_STATUS_RFNE = (1U << 3);
static constexpr uint32_t kIC_STATUS_MST_ACT = (1U << 5);
static constexpr uint32_t kIC_INTR_TX_ABRT = (1U << 6);

struct FS2119RegWrite {
    uint8_t reg;
    uint8_t width;      // 2 or 4 bytes (big-endian)
    uint16_t delayMs;
    uint32_t value;
};

#define W16(r, v)       { (r), 2, 0, (v) }
#define W16D(r, v, d)   { (r), 2, (d), (v) }
#define W32(r, v)       { (r), 4, 0, (v) }

static constexpr FS2119RegWrite kFS2119Group2[] {
    W16D(0x10, 0x0002, 10),
    W16(0x28, 0x3891),
    W16(0x34, 0x0080),
    W16(0x3c, 0x0007),
    W16(0x17, 0x980b),
    W16(0x18, 0x110a),
    W16(0x19, 0x1406),
    W16(0x5c, 0x0303),
    W16(0x0b, 0x0091),
    W16(0xd7, 0x4000),
    W16(0xa1, 0x016c),
    W16(0xa2, 0x0090),
    W16(0xa3, 0x0003),
    W16D(0x11, 0x0100, 10),
    W16(0x15, 0x0003),
    W16(0x39, 0xf000),
    W16(0x3a, 0xf000),
};

static constexpr FS2119RegWrite kFS2119Group3[] {
    W16(0x46, 0x4001),
    W16(0x43, 0x0040),
    W16(0x46, 0x4003),
    W16(0x43, 0x0080),
    W16(0x46, 0x40ce),
    W16(0x43, 0x0040),
    W16(0x46, 0x40d9),
    W16(0x43, 0x0040),
    W16(0x46, 0x40de),
    W16(0x43, 0x0040),
    W16(0x46, 0x40f7),
    W16(0x43, 0x0040),
    W16(0x46, 0x411c),
    W16(0x43, 0x0040),
    W16(0x43, 0x0040),
    W16(0x43, 0x0000),
    W16(0x43, 0x0004),
    W16(0x46, 0x412b),
    W16(0x43, 0x0040),
    W16(0x46, 0x4133),
    W32(0x42, 0xffff03ffU),
    W16(0x46, 0x0000),
    W16(0x0b, 0x0000),
    W16(0x11, 0x0300),
};

static constexpr FS2119RegWrite kFS2119Unmute[] {
    W16(0x39, 0x0000),
    W16(0x3a, 0x0000),
    W16(0x11, 0x0300),
    W16(0x30, 0x221c),
    W16(0x3a, 0xf000),
};

#undef W16
#undef W16D
#undef W32

// Exact 48 CX11970 hidden-I2S + EAPD + SmartPA gate verbs for Huawei MateBook E 2023
// (from muyuawa/matebook-e-2023-linux Windows codec profile, SSID 1EC9:3E65).
// Encoding for IOHDACodecDevice::executeVerb(dev, nid, verb, param, &out, wait):
// - 12-bit verb (verb & 0xff0 != 0): verb=0x600..0x7ff, param=0x00..0xff
// - 4-bit verb  (verb & 0xff0 == 0): verb=0x0..0xf,     param=0x0000..0xffff
struct HDAVerbEntry {
    uint16_t nid;
    uint16_t verb;
    uint16_t param;
};

static constexpr HDAVerbEntry kCX11970InitVerbs[] {
    { 0x01, 0x705, 0x00 },

    // Headphone EAPD
    { 0x16, 0x70c, 0x02 },

    // First stereo converter/link (DAC 0x22 -> Pin 0x1d -> I2S block 1 -> FS2119 0x69)
    { 0x1d, 0x707, 0x40 },
    { 0x1d, 0x70c, 0x02 },
    { 0x1d, 0x705, 0x00 },
    { 0x22, 0x705, 0x00 },
    { 0x1e, 0x705, 0x00 },
    { 0x1e, 0x707, 0x20 },
    { 0x24, 0x705, 0x00 },
    { 0x24, 0x002, 0x0031 },
    { 0x24, 0x003, 0x704a },

    // Second stereo converter/link (DAC 0x23 -> Pin 0x26 -> I2S block 2 -> FS2119 0x6b)
    { 0x26, 0x707, 0x40 },
    { 0x26, 0x70c, 0x02 },
    { 0x26, 0x705, 0x00 },
    { 0x23, 0x705, 0x00 },
    { 0x27, 0x705, 0x00 },
    { 0x27, 0x707, 0x20 },
    { 0x25, 0x705, 0x00 },
    { 0x25, 0x002, 0x0031 },
    { 0x25, 0x003, 0x704a },

    // First hidden I2S block, 48 kHz and 64 BCLKs per frame
    { 0x1b, 0x632, 0x01 },
    { 0x1b, 0x600, 0x3f },
    { 0x1b, 0x601, 0x1f },
    { 0x1b, 0x602, 0x32 },
    { 0x1b, 0x603, 0x44 },
    { 0x1b, 0x604, 0x17 },
    { 0x1b, 0x606, 0x00 },
    { 0x1b, 0x607, 0x00 },
    { 0x1b, 0x60d, 0x44 },
    { 0x1b, 0x60e, 0x17 },
    { 0x1b, 0x610, 0x00 },
    { 0x1b, 0x611, 0x00 },
    { 0x1b, 0x002, 0x2c80 },
    { 0x1b, 0x628, 0x2f },
    { 0x1b, 0x628, 0xaf },
    { 0x1b, 0x62c, 0x03 },

    // Second hidden I2S block
    { 0x1b, 0x633, 0x01 },
    { 0x1b, 0x614, 0x3f },
    { 0x1b, 0x615, 0x1f },
    { 0x1b, 0x616, 0x32 },
    { 0x1b, 0x617, 0x44 },
    { 0x1b, 0x618, 0x17 },
    { 0x1b, 0x61a, 0x00 },
    { 0x1b, 0x61b, 0x00 },
    { 0x1b, 0x621, 0x44 },
    { 0x1b, 0x622, 0x17 },
    { 0x1b, 0x624, 0x00 },
    { 0x1b, 0x625, 0x00 },
    { 0x1b, 0x002, 0x2d80 },
    { 0x1b, 0x62d, 0x2f },
    { 0x1b, 0x62d, 0xaf },
    { 0x1b, 0x631, 0x03 },

    // Enable both stereo SmartPA I2S links
    { 0x1b, 0x60c, 0x0f },
    { 0x1b, 0x620, 0x0f },
};

static constexpr HDAVerbEntry kCX11970SmartPAGate { 0x1c, 0x003, 0x9100 };

// --- Diagnostics exposed via IORegistry root ---
// MBE2023FS2119Diag[16]:
// [0]=stage (0=init, 1=gpioDone, 2=pciFound, 3=barMapped, 4=idsVerified, 5=startedOK, 0xEE=err)
// [1]=hwspFound, [2]=i2cBar0Lo, [3]=dwCompType(expect 0x44570140),
// [4]=lpssClk, [5]=lpssResetAfter, [6]=id69(expect 0x2019), [7]=id6b(expect 0x2019),
// [8]=i2cWritesOK, [9]=i2cFailCount, [10]=lastTxAbrtSrc, [11]=lastFailAddrReg,
// [12]=audioHookMask, [13]=audioStartCalls, [14]=runCount, [15]=ampActive
static uint32_t gDiag[16] {};

// MBE2023FS2119GPIOs[16]: 4 entries * 4 u32: [padPhysLo, padCfgBefore, padCfgAfter, status]
static uint32_t gGPIODiag[16] {};

// MBE2023HDAVerbsDiag[8]:
// [0]=symStatus (1=resolved), [1]=codecFound, [2]=initVerbsOK, [3]=initVerbsFail,
// [4]=gateVerbsOK, [5]=lastFailNidVerb, [6]=lastFailRet, [7]=verbRunCount
static uint32_t gHdaDiag[8] {};

static bool gDebugLog = false;
static volatile int32_t gBusy = 0;
static volatile int32_t gPlaybackStartedOnce = 0;
static volatile int32_t gNeedReinitOnAudioStart = 1;
static thread_call_t gInitWorker = nullptr;
static thread_call_t gGateWorker = nullptr;

using t_ExecuteVerb = IOReturn (*)(void *codecDevice, uint16_t nid, uint16_t verb, uint16_t param, unsigned int *out, bool waitForSuccess);
static mach_vm_address_t gExecuteVerbAddr = 0;
static mach_vm_address_t gOrgStartAudioEngine = 0;
static mach_vm_address_t gOrgResumeAudioEngine = 0;

static inline uint32_t mmioRead32(uintptr_t base, uint32_t off) {
    return *reinterpret_cast<volatile uint32_t *>(base + off);
}

static inline void mmioWrite32(uintptr_t base, uint32_t off, uint32_t val) {
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
}

static bool readPhys32(uint64_t phys, uint32_t &outVal) {
    if (!phys) return false;
    auto md = IOMemoryDescriptor::withPhysicalAddress(static_cast<IOPhysicalAddress>(phys), 4, kIODirectionIn);
    if (!md) return false;
    const size_t got = md->readBytes(0, &outVal, 4);
    md->release();
    return got == 4;
}

static bool writePhys32(uint64_t phys, uint32_t val) {
    if (!phys) return false;
    auto md = IOMemoryDescriptor::withPhysicalAddress(static_cast<IOPhysicalAddress>(phys), 4, kIODirectionOut);
    if (!md) return false;
    const size_t put = md->writeBytes(0, &val, 4);
    md->release();
    return put == 4;
}

static IOACPIPlatformDevice *findHWSPDevice() {
    auto matching = IOService::nameMatching("HWSP");
    if (!matching) return nullptr;
    auto iter = IOService::getMatchingServices(matching);
    matching->release();
    if (!iter) return nullptr;
    IOACPIPlatformDevice *found = nullptr;
    while (auto obj = iter->getNextObject()) {
        if (auto acpi = OSDynamicCast(IOACPIPlatformDevice, obj)) {
            found = acpi;
            found->retain();
            break;
        }
    }
    iter->release();
    return found;
}

static IOPCIDevice *findI2C0Device() {
    auto matching = IOService::serviceMatching("IOPCIDevice");
    if (!matching) return nullptr;
    auto iter = IOService::getMatchingServices(matching);
    matching->release();
    if (!iter) return nullptr;
    IOPCIDevice *found = nullptr;
    while (auto obj = iter->getNextObject()) {
        if (auto pci = OSDynamicCast(IOPCIDevice, obj)) {
            if (pci->configRead32(0) == 0x51E88086U) {
                found = pci;
                found->retain();
                break;
            }
        }
    }
    iter->release();
    return found;
}

static IOACPIPlatformDevice *findACPIWithMethod(IOACPIPlatformDevice *start, const char *method) {
    // Walk up the ACPI plane (HWSP -> I2C0 -> PC00 -> _SB) to find the scope owning GGRP/SGOV
    IORegistryEntry *cur = start;
    while (cur) {
        if (auto acpi = OSDynamicCast(IOACPIPlatformDevice, cur)) {
            if (acpi->validateObject(method) == kIOReturnSuccess) {
                acpi->retain();
                return acpi;
            }
        }
        cur = cur->getParentEntry(gIOACPIPlane);
    }
    return nullptr;
}

static void setPowerGPIOs(bool on) {
    auto hwsp = findHWSPDevice();
    if (!hwsp) {
        gDiag[1] = 0;
        IOLog("MBE23-FS2119: HWSP ACPI device not found\n");
        return;
    }
    gDiag[1] = 1;

    auto acpiOwner = findACPIWithMethod(hwsp, "GGRP");
    auto sgovOwner = acpiOwner ? acpiOwner : findACPIWithMethod(hwsp, "SGOV");
    IOACPIPlatformDevice *evalDev = acpiOwner ? acpiOwner : (sgovOwner ? sgovOwner : hwsp);

    for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t pad = kHWSPPowerPads[i];
        auto nPad = OSNumber::withNumber(static_cast<unsigned long long>(pad), 32);
        auto nMode = OSNumber::withNumber(2ULL, 32);
        auto nVal = OSNumber::withNumber(on ? 1ULL : 0ULL, 32);
        if (!nPad || !nMode || !nVal) {
            if (nPad) nPad->release();
            if (nMode) nMode->release();
            if (nVal) nVal->release();
            gGPIODiag[i * 4 + 3] = 0xE1;
            continue;
        }

        // Resolve exact PADCFG0 physical address using Intel DSDT GGRP / GNMB / GADR on \_SB
        OSObject *arg1[1] { nPad };
        UInt64 grp = 0, num = 0, base = 0;
        IOReturn rGrp = evalDev->evaluateInteger("GGRP", &grp, arg1, 1);
        IOReturn rNum = evalDev->evaluateInteger("GNMB", &num, arg1, 1);
        IOReturn rAdr = kIOReturnError;
        if (rGrp == kIOReturnSuccess && rNum == kIOReturnSuccess) {
            auto nGrp = OSNumber::withNumber(grp, 32);
            if (nGrp) {
                OSObject *argAdr[2] { nGrp, nMode };
                rAdr = evalDev->evaluateInteger("GADR", &base, argAdr, 2);
                nGrp->release();
            }
        }

        if (rAdr == kIOReturnSuccess && base != 0) {
            const uint64_t phys = base + num * 0x10ULL;
            gGPIODiag[i * 4 + 0] = static_cast<uint32_t>(phys & 0xFFFFFFFFULL);
            uint32_t before = 0, after = 0;
            if (readPhys32(phys, before)) {
                gGPIODiag[i * 4 + 1] = before;
                // Clear PMODE[12:10] (0x1C00) & GPIOTXDIS[8] (0x0100); set/clear GPIOTXSTATE[0]
                uint32_t desired = (before & ~0x1D01U) | (on ? 1U : 0U);
                if (writePhys32(phys, desired)) {
                    readPhys32(phys, after);
                    gGPIODiag[i * 4 + 2] = after;
                    gGPIODiag[i * 4 + 3] = 1; // MMIO success
                } else {
                    gGPIODiag[i * 4 + 3] = 0xE3;
                }
            } else {
                gGPIODiag[i * 4 + 3] = 0xE2;
            }
        } else {
            // Fallback: invoke BIOS SGOV(pad, val) directly on \_SB
            OSObject *argSgov[2] { nPad, nVal };
            IOReturn rs = evalDev->evaluateObject("SGOV", nullptr, argSgov, 2);
            gGPIODiag[i * 4 + 3] = (rs == kIOReturnSuccess) ? 2U : static_cast<uint32_t>(rs);
        }

        nPad->release();
        nMode->release();
        nVal->release();
    }

    if (acpiOwner) acpiOwner->release();
    else if (sgovOwner) sgovOwner->release();
    hwsp->release();
    if (on) {
        IOSleep(60);
    }
    gDiag[0] = 1;
}

static bool dwDisable(uintptr_t base) {
    mmioWrite32(base, kIC_ENABLE, 0);
    for (int i = 0; i < 1000; ++i) {
        if ((mmioRead32(base, kIC_ENABLE_STATUS) & 1U) == 0) return true;
        IODelay(10);
    }
    return false;
}

static bool dwEnable(uintptr_t base) {
    mmioWrite32(base, kIC_ENABLE, 1);
    for (int i = 0; i < 1000; ++i) {
        if ((mmioRead32(base, kIC_ENABLE_STATUS) & 1U) != 0) return true;
        IODelay(10);
    }
    return false;
}

static bool dwConfigure(uintptr_t base, uint8_t slaveAddr) {
    if (!dwDisable(base)) return false;
    mmioWrite32(base, kIC_INTR_MASK, 0);
    mmioWrite32(base, kIC_CON, kIC_CON_MASTER | kIC_CON_SPEED_FAST | kIC_CON_RESTART_EN | kIC_CON_SLAVE_DISABLE);
    mmioWrite32(base, kIC_FS_SCL_HCNT, 0x60);
    mmioWrite32(base, kIC_FS_SCL_LCNT, 0xD4);
    mmioWrite32(base, kIC_SDA_HOLD, 0x28);
    mmioWrite32(base, kIC_TAR, slaveAddr & 0x7FU);
    (void)mmioRead32(base, kIC_CLR_INTR);
    (void)mmioRead32(base, kIC_CLR_TX_ABRT);
    return dwEnable(base);
}

static bool dwWaitIdleAndCheckAbort(uintptr_t base) {
    for (int i = 0; i < 5000; ++i) {
        const uint32_t raw = mmioRead32(base, kIC_RAW_INTR_STAT);
        if (raw & kIC_INTR_TX_ABRT) {
            gDiag[10] = mmioRead32(base, kIC_TX_ABRT_SOURCE);
            (void)mmioRead32(base, kIC_CLR_TX_ABRT);
            return false;
        }
        const uint32_t st = mmioRead32(base, kIC_STATUS);
        if ((st & kIC_STATUS_TFE) && !(st & kIC_STATUS_MST_ACT)) {
            return true;
        }
        IODelay(10);
    }
    return false;
}

static bool dwWriteBytes(uintptr_t base, uint8_t slaveAddr, const uint8_t *data, size_t len) {
    if (!dwConfigure(base, slaveAddr)) return false;
    for (size_t i = 0; i < len; ++i) {
        bool ready = false;
        for (int t = 0; t < 2000; ++t) {
            if (mmioRead32(base, kIC_STATUS) & kIC_STATUS_TFNF) { ready = true; break; }
            IODelay(5);
        }
        if (!ready) return false;
        uint32_t cmd = data[i];
        if (i + 1 == len) cmd |= (1U << 9); // STOP
        mmioWrite32(base, kIC_DATA_CMD, cmd);
    }
    const bool ok = dwWaitIdleAndCheckAbort(base);
    dwDisable(base);
    return ok;
}

static bool dwRead16BE(uintptr_t base, uint8_t slaveAddr, uint8_t reg, uint16_t &outVal) {
    if (!dwConfigure(base, slaveAddr)) return false;
    // Write 1-byte register address without STOP, then 2 READ commands (last with STOP)
    mmioWrite32(base, kIC_DATA_CMD, reg);
    mmioWrite32(base, kIC_DATA_CMD, (1U << 8));               // READ
    mmioWrite32(base, kIC_DATA_CMD, (1U << 8) | (1U << 9));   // READ + STOP

    uint8_t rx[2] {};
    for (int idx = 0; idx < 2; ++idx) {
        bool got = false;
        for (int t = 0; t < 5000; ++t) {
            if (mmioRead32(base, kIC_RAW_INTR_STAT) & kIC_INTR_TX_ABRT) {
                gDiag[10] = mmioRead32(base, kIC_TX_ABRT_SOURCE);
                (void)mmioRead32(base, kIC_CLR_TX_ABRT);
                dwDisable(base);
                return false;
            }
            if (mmioRead32(base, kIC_STATUS) & kIC_STATUS_RFNE) {
                rx[idx] = static_cast<uint8_t>(mmioRead32(base, kIC_DATA_CMD) & 0xFFU);
                got = true;
                break;
            }
            IODelay(10);
        }
        if (!got) {
            dwDisable(base);
            return false;
        }
    }
    const bool ok = dwWaitIdleAndCheckAbort(base);
    dwDisable(base);
    if (!ok) return false;
    outVal = static_cast<uint16_t>((uint16_t(rx[0]) << 8) | rx[1]);
    return true;
}

static bool fs2119WriteReg(uintptr_t base, uint8_t addr, const FS2119RegWrite &w) {
    uint8_t buf[5] {};
    buf[0] = w.reg;
    size_t total = 0;
    if (w.width == 2) {
        buf[1] = static_cast<uint8_t>((w.value >> 8) & 0xFFU);
        buf[2] = static_cast<uint8_t>(w.value & 0xFFU);
        total = 3;
    } else if (w.width == 4) {
        buf[1] = static_cast<uint8_t>((w.value >> 24) & 0xFFU);
        buf[2] = static_cast<uint8_t>((w.value >> 16) & 0xFFU);
        buf[3] = static_cast<uint8_t>((w.value >> 8) & 0xFFU);
        buf[4] = static_cast<uint8_t>(w.value & 0xFFU);
        total = 5;
    } else {
        return false;
    }
    if (!dwWriteBytes(base, addr, buf, total)) {
        __atomic_fetch_add(&gDiag[9], 1, __ATOMIC_RELAXED);
        gDiag[11] = (uint32_t(addr) << 8) | w.reg;
        return false;
    }
    __atomic_fetch_add(&gDiag[8], 1, __ATOMIC_RELAXED);
    if (w.delayMs > 0) IOSleep(w.delayMs);
    return true;
}

static bool fs2119RunSeq(uintptr_t base, uint8_t addr, const FS2119RegWrite *seq, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        if (!fs2119WriteReg(base, addr, seq[i])) return false;
    }
    return true;
}

static IOService *findCX11970CodecDevice() {
    auto matching = IOService::serviceMatching("IOHDACodecDevice");
    if (!matching) return nullptr;
    auto iter = IOService::getMatchingServices(matching);
    matching->release();
    if (!iter) return nullptr;
    IOService *found = nullptr;
    while (auto obj = iter->getNextObject()) {
        if (auto svc = OSDynamicCast(IOService, obj)) {
            if (auto ven = OSDynamicCast(OSNumber, svc->getProperty("IOHDACodecVendorID"))) {
                if (ven->unsigned32BitValue() == 0x14F120D0U) {
                    found = svc;
                    found->retain();
                    break;
                }
            }
        }
    }
    iter->release();
    return found;
}

static void runCX11970Verbs(bool fullInit) {
    if (!gExecuteVerbAddr) return;
    auto codec = findCX11970CodecDevice();
    if (!codec) {
        gHdaDiag[1] = 0;
        return;
    }
    gHdaDiag[1] = 1;
    __atomic_fetch_add(&gHdaDiag[7], 1, __ATOMIC_RELAXED);

    auto execFn = reinterpret_cast<t_ExecuteVerb>(gExecuteVerbAddr);
    unsigned int out = 0;

    if (fullInit) {
        for (size_t i = 0; i < arrsize(kCX11970InitVerbs); ++i) {
            const auto &v = kCX11970InitVerbs[i];
            // Vendor widget 0x1b uses verb 0x2 as a vendor register (not standard SET_STREAM_FORMAT),
            // so pass waitForSuccess=false to avoid Apple's GET_STREAM_FORMAT readback mismatch.
            const bool waitOk = !(v.nid == 0x1b && v.verb == 0x002);
            const IOReturn r = execFn(codec, v.nid, v.verb, v.param, &out, waitOk);
            if (r == kIOReturnSuccess) {
                __atomic_fetch_add(&gHdaDiag[2], 1, __ATOMIC_RELAXED);
            } else {
                __atomic_fetch_add(&gHdaDiag[3], 1, __ATOMIC_RELAXED);
                gHdaDiag[5] = (uint32_t(v.nid) << 16) | v.verb;
                gHdaDiag[6] = static_cast<uint32_t>(r);
            }
        }
    }

    // Always assert SmartPA gate 0x1c 0x3 0x9100 (Linux { 0x1c, 0x390, 0x0100 })
    {
        const IOReturn r = execFn(codec, kCX11970SmartPAGate.nid, kCX11970SmartPAGate.verb,
                                  kCX11970SmartPAGate.param, &out, true);
        if (r == kIOReturnSuccess) {
            __atomic_fetch_add(&gHdaDiag[4], 1, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&gHdaDiag[3], 1, __ATOMIC_RELAXED);
            gHdaDiag[5] = (uint32_t(kCX11970SmartPAGate.nid) << 16) | kCX11970SmartPAGate.verb;
            gHdaDiag[6] = static_cast<uint32_t>(r);
        }
    }

    codec->release();
}

static void gateWorkerTick(thread_call_param_t, thread_call_param_t) {
    runCX11970Verbs(false);
}

static void runFS2119Bringup(bool isWakeOrAudioStart) {
    int32_t expected = 0;
    if (!__atomic_compare_exchange_n(&gBusy, &expected, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        return;
    }
    __atomic_fetch_add(&gDiag[14], 1, __ATOMIC_RELAXED);

    // 0. Program CX11970 hidden I2S links + SmartPA gate BEFORE waking/unmuting FS2119 amps
    runCX11970Verbs(true);

    // 1. Ensure all 4 HWSP0001 power GPIOs are HIGH
    setPowerGPIOs(true);

    // 2. Locate I2C0 PCI device (00:15.0, 8086:51E8)
    auto pci = findI2C0Device();
    if (!pci) {
        gDiag[0] = 0xE2;
        IOLog("MBE23-FS2119: I2C0 (8086:51E8) PCI device not found\n");
        __atomic_store_n(&gBusy, 0, __ATOMIC_RELEASE);
        return;
    }
    gDiag[0] = 2;

    // Force D0 power state (PMCSR at cap 0x80 + 4 = 0x84) and enable Memory space
    uint32_t pmcsr = pci->configRead32(0x84);
    if ((pmcsr & 3U) != 0) {
        pci->configWrite32(0x84, pmcsr & ~3U);
        IOSleep(10);
    }
    pci->setMemoryEnable(true);

    auto map = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    if (!map) {
        gDiag[0] = 0xE3;
        IOLog("MBE23-FS2119: failed to map I2C0 BAR0\n");
        pci->release();
        __atomic_store_n(&gBusy, 0, __ATOMIC_RELEASE);
        return;
    }

    gDiag[0] = 3;
    gDiag[2] = static_cast<uint32_t>(map->getPhysicalAddress() & 0xFFFFFFFFULL);
    const uintptr_t base = static_cast<uintptr_t>(map->getVirtualAddress());

    // Release Intel LPSS host + DMA reset if asserted
    uint32_t rst = mmioRead32(base, kLPSS_RESETS);
    if ((rst & 0x07U) != 0x07U) {
        mmioWrite32(base, kLPSS_RESETS, rst | 0x07U);
        IOSleep(5);
    }
    gDiag[4] = mmioRead32(base, kLPSS_CLOCK_PARAMS);
    gDiag[5] = mmioRead32(base, kLPSS_RESETS);
    gDiag[3] = mmioRead32(base, kIC_COMP_TYPE);

    if (gDiag[3] != kDWCompType) {
        gDiag[0] = 0xE4;
        IOLog("MBE23-FS2119: unexpected DW COMP_TYPE=0x%08x (bar0=0x%08x rst=0x%x)\n",
              gDiag[3], gDiag[2], gDiag[5]);
        map->release();
        pci->release();
        __atomic_store_n(&gBusy, 0, __ATOMIC_RELEASE);
        return;
    }

    // 3. Verify Chip ID 0x2019 on BOTH 0x69 and 0x6b
    uint16_t id69 = 0, id6b = 0;
    const bool ok69 = dwRead16BE(base, kFS2119MasterAddr, 0x03, id69);
    const bool ok6b = dwRead16BE(base, kFS2119SlaveAddr, 0x03, id6b);
    gDiag[6] = id69;
    gDiag[7] = id6b;

    if (!ok69 || !ok6b || id69 != kFS2119ChipId || id6b != kFS2119ChipId) {
        gDiag[0] = 0xE5;
        IOLog("MBE23-FS2119: chip ID mismatch id69=0x%04x(%d) id6b=0x%04x(%d) abrt=0x%x\n",
              id69, ok69 ? 1 : 0, id6b, ok6b ? 1 : 0, gDiag[10]);
        map->release();
        pci->release();
        __atomic_store_n(&gBusy, 0, __ATOMIC_RELEASE);
        return;
    }
    gDiag[0] = 4;

    // 4. Execute verified Huawei FS2119 init sequence: group2 -> group3 -> 10ms -> unmute
    bool ok = fs2119RunSeq(base, kFS2119MasterAddr, kFS2119Group2, arrsize(kFS2119Group2));
    if (ok) ok = fs2119RunSeq(base, kFS2119SlaveAddr, kFS2119Group2, arrsize(kFS2119Group2));
    if (ok) ok = fs2119RunSeq(base, kFS2119MasterAddr, kFS2119Group3, arrsize(kFS2119Group3));
    if (ok) ok = fs2119RunSeq(base, kFS2119SlaveAddr, kFS2119Group3, arrsize(kFS2119Group3));
    if (ok) {
        IOSleep(10);
        ok = fs2119RunSeq(base, kFS2119MasterAddr, kFS2119Unmute, arrsize(kFS2119Unmute));
    }
    if (ok) ok = fs2119RunSeq(base, kFS2119SlaveAddr, kFS2119Unmute, arrsize(kFS2119Unmute));

    if (ok) {
        gDiag[0] = 5;
        gDiag[15] = 1;
        IOLog("MBE23-FS2119: BOTH amps (0x69 & 0x6b, ID=0x2019) initialized & unmuted! (run=%u trigger=%d)\n",
              gDiag[14], isWakeOrAudioStart ? 1 : 0);
    } else {
        gDiag[0] = 0xE6;
        gDiag[15] = 0;
        IOLog("MBE23-FS2119: init sequence failed at addrReg=0x%04x abrt=0x%x\n", gDiag[11], gDiag[10]);
    }

    map->release();

    // Return I2C0 (8086:51E8) to D3hot once FS2119 programming is complete
    // so LPSS I2C0 matches I2C1/4/5/6/7 (D3) and does not block Package C3+.
    pci->setMemoryEnable(false);
    const uint32_t pmcsrEnd = pci->configRead32(0x84);
    if ((pmcsrEnd & 3U) != 3U) {
        pci->configWrite32(0x84, (pmcsrEnd & ~3U) | 3U);
    }

    pci->release();
    __atomic_store_n(&gBusy, 0, __ATOMIC_RELEASE);
}

static void initWorkerTick(thread_call_param_t param, thread_call_param_t) {
    runFS2119Bringup(param != nullptr);
}

static void scheduleFS2119Start(uint32_t delayMs, bool isTrigger) {
    if (!gInitWorker) return;
    uint64_t deadline = 0;
    clock_interval_to_deadline(delayMs, kMillisecondScale, &deadline);
    thread_call_enter1_delayed(gInitWorker, isTrigger ? reinterpret_cast<thread_call_param_t>(1) : nullptr, deadline);
}

static IOReturn wrapStartAudioEngine(void *engine) {
    const IOReturn r = FunctionCast(wrapStartAudioEngine, gOrgStartAudioEngine)(engine);
    __atomic_fetch_add(&gDiag[13], 1, __ATOMIC_RELAXED);
    if (r == kIOReturnSuccess) {
        // Re-run full CX11970 I2S + FS2119 init 100ms after first playback start (and after any wake/resume)
        // so FS2119 PLL locks cleanly to active 48kHz CX11970 I2S BCLK.
        int32_t expected = 1;
        if (__atomic_compare_exchange_n(&gNeedReinitOnAudioStart, &expected, 0, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            __atomic_store_n(&gPlaybackStartedOnce, 1, __ATOMIC_RELEASE);
            scheduleFS2119Start(100, true);
        } else if (gGateWorker) {
            // Re-assert SmartPA gate 0x1c 0x3 0x9100 asynchronously on every playback start
            uint64_t deadline = 0;
            clock_interval_to_deadline(20, kMillisecondScale, &deadline);
            thread_call_enter_delayed(gGateWorker, deadline);
        }
    }
    return r;
}

static IOReturn wrapResumeAudioEngine(void *engine) {
    const IOReturn r = FunctionCast(wrapResumeAudioEngine, gOrgResumeAudioEngine)(engine);
    if (r == kIOReturnSuccess) {
        // After sleep/wake resume, re-arm start reinit and schedule full bringup 250ms later
        __atomic_store_n(&gNeedReinitOnAudioStart, 1, __ATOMIC_RELEASE);
        scheduleFS2119Start(250, true);
    }
    return r;
}

static const char *kAudioPaths[] { "/System/Library/Extensions/IOAudioFamily.kext/Contents/MacOS/IOAudioFamily" };
static const char *kIOHDAPaths[] { "/System/Library/Extensions/AppleHDA.kext/Contents/PlugIns/IOHDAFamily.kext/Contents/MacOS/IOHDAFamily" };
static const char *kHDACtrlPaths[] { "/System/Library/Extensions/AppleHDA.kext/Contents/PlugIns/AppleHDAController.kext/Contents/MacOS/AppleHDAController" };
static const char *kAppleHDAPaths[] { "/System/Library/Extensions/AppleHDA.kext/Contents/MacOS/AppleHDA" };
static KernelPatcher::KextInfo kAudioKext[] {
    { "com.apple.iokit.IOAudioFamily",       kAudioPaths,    1, {true},         {}, KernelPatcher::KextInfo::Unloaded },
    { "com.apple.iokit.IOHDAFamily",         kIOHDAPaths,    1, {false, false}, {}, KernelPatcher::KextInfo::Unloaded },
    { "com.apple.driver.AppleHDAController", kHDACtrlPaths,  1, {false, false}, {}, KernelPatcher::KextInfo::Unloaded },
    { "com.apple.driver.AppleHDA",           kAppleHDAPaths, 1, {false, false}, {}, KernelPatcher::KextInfo::Unloaded },
};

// Unique 24-byte prologue of IOHDACodecDevice::executeVerb in SimpleHDA's IOHDAFamily
static constexpr uint8_t kExecVerbSig24[24] = {
    0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56,0x41,0x55,0x41,0x54,0x53,0x48,0x83,0xec,0x18,0x44,0x89,0x4d,0xd0,0x4c,0x89,0x45
};

static bool memEqBytes(const uint8_t *a, const uint8_t *b, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (a[i] != b[i]) return false;
    }
    return true;
}

static mach_vm_address_t findUniqueSig24(mach_vm_address_t base, size_t size, const uint8_t *sig) {
    if (!base || size < 24) return 0;
    const auto *p = reinterpret_cast<const uint8_t *>(base);
    mach_vm_address_t hit = 0;
    size_t cnt = 0;
    const size_t limit = size - 24;
    for (size_t i = 0; i <= limit; ++i) {
        if (p[i] == sig[0] && p[i + 1] == sig[1] && memEqBytes(p + i, sig, 24)) {
            hit = base + i;
            if (++cnt > 1) return 0;
        }
    }
    return (cnt == 1) ? hit : 0;
}

static bool onHDACodecMatched(void *, void *, IOService *newService, IONotifier *) {
    if (!newService) return true;
    if (auto ven = OSDynamicCast(OSNumber, newService->getProperty("IOHDACodecVendorID"))) {
        if (ven->unsigned32BitValue() == 0x14F120D0U) {
            IOLog("MBE23-FS2119: CX11970 IOHDACodecDevice published -> scheduling verbs + FS2119 bringup\n");
            scheduleFS2119Start(500, true);
        }
    }
    return true;
}

static IONotifier *gCodecNotifier = nullptr;

static void processAudioKext(void *, KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size) {
    if (index == kAudioKext[0].loadIndex) {
        KernelPatcher::RouteRequest r1("__ZN13IOAudioEngine16startAudioEngineEv", wrapStartAudioEngine, gOrgStartAudioEngine);
        if (patcher.routeMultiple(index, &r1, 1, address, size)) gDiag[12] |= 1U;
        patcher.clearError();

        KernelPatcher::RouteRequest r2("__ZN13IOAudioEngine17resumeAudioEngineEv", wrapResumeAudioEngine, gOrgResumeAudioEngine);
        if (patcher.routeMultiple(index, &r2, 1, address, size)) gDiag[12] |= 2U;
        patcher.clearError();

        IOLog("MBE23-FS2119: IOAudioFamily routed mask=0x%x\n", gDiag[12]);
    } else if (index == kAudioKext[1].loadIndex) {
        const auto sym = patcher.solveSymbol(index, "__ZN16IOHDACodecDevice11executeVerbEtttPjb");
        patcher.clearError();
        if (sym >= address && sym + 24 <= address + size &&
            memEqBytes(reinterpret_cast<const uint8_t *>(sym), kExecVerbSig24, 24)) {
            gExecuteVerbAddr = sym;
            gHdaDiag[0] = 1;
            IOLog("MBE23-FS2119: verified IOHDACodecDevice::executeVerb via symbol\n");
        } else if (auto found = findUniqueSig24(address, size, kExecVerbSig24)) {
            gExecuteVerbAddr = found;
            gHdaDiag[0] = 2;
            IOLog("MBE23-FS2119: verified IOHDACodecDevice::executeVerb via pattern fallback\n");
        } else {
            gHdaDiag[0] = 0xE2;
            IOLog("MBE23-FS2119: executeVerb signature mismatch (sym=0x%llx)\n", sym);
        }
        MBiDisp::onIOHDAFamilyLoaded(patcher, index, address, size);
    } else if (index == kAudioKext[2].loadIndex) {
        MBiDisp::onAppleHDAControllerLoaded(patcher, index, address, size);
    } else if (index == kAudioKext[3].loadIndex) {
        MBiDisp::onAppleHDALoaded(patcher, index, address, size);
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
static bool serGPIOs(void *, void *, OSSerialize *s) { return serializeBytes(gGPIODiag, sizeof(gGPIODiag), s); }
static bool serHda(void *, void *, OSSerialize *s) { return serializeBytes(gHdaDiag, sizeof(gHdaDiag), s); }

static void publishDiagnostics() {
    auto root = IORegistryEntry::getRegistryRoot();
    if (!root) return;
    if (auto s1 = OSSerializer::forTarget(nullptr, serDiag)) {
        root->setProperty("MBE2023FS2119Diag", s1);
        s1->release();
    }
    if (auto s2 = OSSerializer::forTarget(nullptr, serGPIOs)) {
        root->setProperty("MBE2023FS2119GPIOs", s2);
        s2->release();
    }
    if (auto s3 = OSSerializer::forTarget(nullptr, serHda)) {
        root->setProperty("MBE2023HDAVerbsDiag", s3);
        s3->release();
    }
}

} // namespace

mach_vm_address_t MBFS2119::getExecuteVerbAddr() {
    return gExecuteVerbAddr;
}

void MBFS2119::init(bool debugLog) {
    gDebugLog = debugLog;
    publishDiagnostics();

    lilu.onKextLoadForce(kAudioKext, arrsize(kAudioKext), processAudioKext, nullptr);

    if (!gGateWorker) {
        gGateWorker = thread_call_allocate(gateWorkerTick, nullptr);
    }
    if (!gInitWorker) {
        gInitWorker = thread_call_allocate(initWorkerTick, nullptr);
        if (gInitWorker) {
            // Initial bringup 4s after boot; codec match notification will re-trigger once CX11970 appears
            scheduleFS2119Start(4000, false);
        }
    }
    if (!gCodecNotifier) {
        if (auto match = IOService::serviceMatching("IOHDACodecDevice")) {
            gCodecNotifier = IOService::addMatchingNotification(
                gIOPublishNotification, match, onHDACodecMatched, nullptr, nullptr, 0);
            match->release();
        }
    }
}
