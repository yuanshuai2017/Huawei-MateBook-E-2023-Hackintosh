//
//  mb_pmdiag.cpp
//  MateBookE2023Fix
//
//  100% read-only on-demand CPU MSR & PCI Power/ASPM/L1SS/LTR diagnostic probe
//  for troubleshooting Package C3..C10 residency on Huawei MateBook E 2023.
//
//  Exports IORegistry root property "MBE2023PMDiag" (OSArray of strings).
//  Executes ONLY when queried via ioreg; performs zero hardware writes.
//

#include "mb_pmdiag.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <i386/cpuid.h>
#include <i386/proc_reg.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSString.h>

namespace {

static constexpr uint32_t kMsrPkgCstConfigCtrl = 0x000000E2U;
static constexpr uint32_t kMsrEnergyPerfBias   = 0x000001B0U;
static constexpr uint32_t kMsrPowerCtl         = 0x000001FCU;
static constexpr uint32_t kMsrPkgC3Res         = 0x000003F8U;
static constexpr uint32_t kMsrPkgC6Res         = 0x000003F9U;
static constexpr uint32_t kMsrPkgC7Res         = 0x000003FAU;
static constexpr uint32_t kMsrRaplPowerUnit    = 0x00000606U;
static constexpr uint32_t kMsrPkgC3Irtl        = 0x0000060AU;
static constexpr uint32_t kMsrPkgC6Irtl        = 0x0000060BU;
static constexpr uint32_t kMsrPkgC7Irtl        = 0x0000060CU;
static constexpr uint32_t kMsrPkgC2Res         = 0x0000060DU;
static constexpr uint32_t kMsrPkgPowerLimit    = 0x00000610U;
static constexpr uint32_t kMsrPkgC8Res         = 0x00000630U;
static constexpr uint32_t kMsrPkgC9Res         = 0x00000631U;
static constexpr uint32_t kMsrPkgC10Res        = 0x00000632U;
static constexpr uint32_t kMsrPkgC8Irtl        = 0x00000633U;
static constexpr uint32_t kMsrPkgC9Irtl        = 0x00000634U;
static constexpr uint32_t kMsrPkgC10Irtl       = 0x00000635U;
static constexpr uint32_t kMsrPmEnable         = 0x00000770U;
static constexpr uint32_t kMsrHwpCaps          = 0x00000771U;
static constexpr uint32_t kMsrHwpReq           = 0x00000774U;
static constexpr uint64_t kAdlPwrmBasePhys     = 0xFE000000ULL;

static void appendLine(OSArray *arr, const char *line) {
    if (!arr || !line) return;
    if (auto s = OSString::withCString(line)) {
        arr->setObject(s);
        s->release();
    }
}

static const char *pkgLimitName(uint32_t lim) {
    switch (lim) {
        case 0: return "C0/C1";
        case 1: return "C2";
        case 2: return "C3";
        case 3: return "C6";
        case 4: return "C7";
        case 5: return "C7s";
        case 6: return "C8";
        case 7: return "C9";
        case 8: return "C10";
        default: return "UNLIM/RSVD";
    }
}

static const char *aspmName(uint32_t v) {
    switch (v & 3U) {
        case 0: return "OFF";
        case 1: return "L0s";
        case 2: return "L1";
        case 3: return "L0s+L1";
        default: return "?";
    }
}

static void collectCpuMsrs(OSArray *out) {
    char line[220];

    uint32_t cp5[4] {}, cp6[4] {};
    do_cpuid(0x05, cp5);
    do_cpuid(0x06, cp6);
    snprintf(line, sizeof(line),
             "CPUID05(MWAIT): ecx=0x%08x edx=0x%08x (C0=%u C1=%u C2=%u C3=%u C4=%u C5=%u C6=%u C7=%u) | CPUID06: eax=0x%08x ecx=0x%08x",
             cp5[2], cp5[3],
             cp5[3] & 0xFU, (cp5[3] >> 4) & 0xFU, (cp5[3] >> 8) & 0xFU, (cp5[3] >> 12) & 0xFU,
             (cp5[3] >> 16) & 0xFU, (cp5[3] >> 20) & 0xFU, (cp5[3] >> 24) & 0xFU, (cp5[3] >> 28) & 0xFU,
             cp6[0], cp6[2]);
    appendLine(out, line);

    const uint64_t e2 = rdmsr64(kMsrPkgCstConfigCtrl);
    const uint32_t lim = static_cast<uint32_t>(e2 & 0xFU);
    snprintf(line, sizeof(line),
             "MSR_0xE2=0x%016llx pkg_lim=%u(%s) io_mwait=%u cfg_lock=%u c3_dem=%u c1_dem=%u c3_undem=%u c1_undem=%u",
             static_cast<unsigned long long>(e2),
             lim, pkgLimitName(lim),
             static_cast<unsigned>((e2 >> 10) & 1ULL),
             static_cast<unsigned>((e2 >> 15) & 1ULL),
             static_cast<unsigned>((e2 >> 25) & 1ULL),
             static_cast<unsigned>((e2 >> 26) & 1ULL),
             static_cast<unsigned>((e2 >> 27) & 1ULL),
             static_cast<unsigned>((e2 >> 28) & 1ULL));
    appendLine(out, line);

    const uint64_t pctl = rdmsr64(kMsrPowerCtl);
    const uint64_t epb  = rdmsr64(kMsrEnergyPerfBias);
    const uint64_t raplUnit = rdmsr64(kMsrRaplPowerUnit);
    const uint64_t pkgLim = rdmsr64(kMsrPkgPowerLimit);
    const uint32_t pwrShift = static_cast<uint32_t>(raplUnit & 0xFU);
    const uint32_t pl1Raw = static_cast<uint32_t>(pkgLim & 0x7FFFULL);
    const uint32_t pl2Raw = static_cast<uint32_t>((pkgLim >> 32) & 0x7FFFULL);
    const uint32_t pl1mW = (pwrShift < 16) ? ((pl1Raw * 1000U) >> pwrShift) : 0U;
    const uint32_t pl2mW = (pwrShift < 16) ? ((pl2Raw * 1000U) >> pwrShift) : 0U;
    snprintf(line, sizeof(line),
             "MSR_1FC=0x%llx(c1e=%u ee_dis=%u) EPB_1B0=%u | RAPL PL1=%umW(en=%u) PL2=%umW(en=%u) lock=%u",
             static_cast<unsigned long long>(pctl),
             static_cast<unsigned>((pctl >> 1) & 1ULL),
             static_cast<unsigned>((pctl >> 19) & 1ULL),
             static_cast<unsigned>(epb & 0xFULL),
             pl1mW, static_cast<unsigned>((pkgLim >> 15) & 1ULL),
             pl2mW, static_cast<unsigned>((pkgLim >> 47) & 1ULL),
             static_cast<unsigned>((pkgLim >> 63) & 1ULL));
    appendLine(out, line);

    const uint64_t pmEn = rdmsr64(kMsrPmEnable);
    if (pmEn & 1ULL) {
        const uint64_t caps = rdmsr64(kMsrHwpCaps);
        const uint64_t req  = rdmsr64(kMsrHwpReq);
        snprintf(line, sizeof(line),
                 "HWP(770=1): caps[hi=%u guar=%u eff=%u lo=%u] req[min=%u max=%u des=%u epp=0x%02x pkg=%u]",
                 static_cast<unsigned>(caps & 0xFFULL),
                 static_cast<unsigned>((caps >> 8) & 0xFFULL),
                 static_cast<unsigned>((caps >> 16) & 0xFFULL),
                 static_cast<unsigned>((caps >> 24) & 0xFFULL),
                 static_cast<unsigned>(req & 0xFFULL),
                 static_cast<unsigned>((req >> 8) & 0xFFULL),
                 static_cast<unsigned>((req >> 16) & 0xFFULL),
                 static_cast<unsigned>((req >> 24) & 0xFFULL),
                 static_cast<unsigned>((req >> 42) & 1ULL));
    } else {
        snprintf(line, sizeof(line), "HWP(770=0x%llx): disabled", static_cast<unsigned long long>(pmEn));
    }
    appendLine(out, line);

    const uint64_t c2  = rdmsr64(kMsrPkgC2Res);
    const uint64_t c3  = rdmsr64(kMsrPkgC3Res);
    const uint64_t c6  = rdmsr64(kMsrPkgC6Res);
    const uint64_t c7  = rdmsr64(kMsrPkgC7Res);
    const uint64_t c8  = rdmsr64(kMsrPkgC8Res);
    const uint64_t c9  = rdmsr64(kMsrPkgC9Res);
    const uint64_t c10 = rdmsr64(kMsrPkgC10Res);
    snprintf(line, sizeof(line),
             "PKG_CST_RAW: C2=%llu C3=%llu C6=%llu C7=%llu C8=%llu C9=%llu C10=%llu",
             static_cast<unsigned long long>(c2),
             static_cast<unsigned long long>(c3),
             static_cast<unsigned long long>(c6),
             static_cast<unsigned long long>(c7),
             static_cast<unsigned long long>(c8),
             static_cast<unsigned long long>(c9),
             static_cast<unsigned long long>(c10));
    appendLine(out, line);

    auto irtlUs = [](uint64_t m) -> int64_t {
        if ((m & (1ULL << 15)) == 0) return -1;
        const uint32_t sc = static_cast<uint32_t>((m >> 10) & 7U);
        const uint64_t val = m & 0x3FFULL;
        if (sc > 5U) return -2;
        uint64_t mult = 1ULL;
        for (uint32_t i = 0; i < sc; ++i) mult *= 32ULL;
        return static_cast<int64_t>((val * mult) / 1000ULL);
    };
    const uint64_t i3  = rdmsr64(kMsrPkgC3Irtl);
    const uint64_t i6  = rdmsr64(kMsrPkgC6Irtl);
    const uint64_t i7  = rdmsr64(kMsrPkgC7Irtl);
    const uint64_t i8  = rdmsr64(kMsrPkgC8Irtl);
    const uint64_t i9  = rdmsr64(kMsrPkgC9Irtl);
    const uint64_t i10 = rdmsr64(kMsrPkgC10Irtl);
    snprintf(line, sizeof(line),
             "PKG_IRTL(us): C3=%lld(0x%llx) C6=%lld(0x%llx) C7=%lld(0x%llx) C8=%lld(0x%llx) C9=%lld(0x%llx) C10=%lld(0x%llx)",
             static_cast<long long>(irtlUs(i3)), static_cast<unsigned long long>(i3 & 0xFFFFULL),
             static_cast<long long>(irtlUs(i6)), static_cast<unsigned long long>(i6 & 0xFFFFULL),
             static_cast<long long>(irtlUs(i7)), static_cast<unsigned long long>(i7 & 0xFFFFULL),
             static_cast<long long>(irtlUs(i8)), static_cast<unsigned long long>(i8 & 0xFFFFULL),
             static_cast<long long>(irtlUs(i9)), static_cast<unsigned long long>(i9 & 0xFFFFULL),
             static_cast<long long>(irtlUs(i10)), static_cast<unsigned long long>(i10 & 0xFFFFULL));
    appendLine(out, line);
}

static bool readPwrm32(uint32_t off, uint32_t &outVal) {
    auto md = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(kAdlPwrmBasePhys + off), 4, kIODirectionIn);
    if (!md) return false;
    const size_t got = md->readBytes(0, &outVal, 4);
    md->release();
    return got == 4;
}

static uint64_t decodeLtrHalfNs(uint16_t half, bool &req) {
    req = ((half & 0x8000U) != 0);
    if (!req) return 0;
    const uint32_t sc = (half >> 10) & 7U;
    const uint64_t val = half & 0x3FFULL;
    if (sc > 5U) return 0;
    uint64_t mult = 1ULL;
    for (uint32_t i = 0; i < sc; ++i) mult *= 32ULL;
    return val * mult;
}

static void collectPchPwrm(OSArray *out) {
    uint32_t curPlt = 0, curAslt = 0, ltrIgn = 0, slpS0 = 0, lpmEn = 0, lpmSts = 0;
    if (!readPwrm32(0x1B50U, curPlt) || curPlt == 0xFFFFFFFFU) {
        appendLine(out, "PCH_PWRM(0xFE000000): unreadable");
        return;
    }
    readPwrm32(0x1B54U, curAslt);
    readPwrm32(0x1B04U, ltrIgn);
    readPwrm32(0x193CU, slpS0);
    readPwrm32(0x1C78U, lpmEn);
    readPwrm32(0x1C3CU, lpmSts);

    char line[220];
    bool sReq = false, nsReq = false;
    const uint64_t pS = decodeLtrHalfNs(static_cast<uint16_t>(curPlt & 0xFFFFU), sReq);
    const uint64_t pN = decodeLtrHalfNs(static_cast<uint16_t>((curPlt >> 16) & 0xFFFFU), nsReq);
    bool aSReq = false, aNReq = false;
    const uint64_t aS = decodeLtrHalfNs(static_cast<uint16_t>(curAslt & 0xFFFFU), aSReq);
    const uint64_t aN = decodeLtrHalfNs(static_cast<uint16_t>((curAslt >> 16) & 0xFFFFU), aNReq);

    snprintf(line, sizeof(line),
             "PCH_PWRM: CUR_PLT=0x%08x(s=%u:%lluus ns=%u:%lluus) CUR_ASLT=0x%08x(s=%u:%lluus ns=%u:%lluus) LTR_IGN=0x%08x SLP_S0=%u LPM_EN=0x%x LPM_STS=0x%x",
             curPlt, sReq ? 1U : 0U, static_cast<unsigned long long>(pS / 1000ULL),
             nsReq ? 1U : 0U, static_cast<unsigned long long>(pN / 1000ULL),
             curAslt, aSReq ? 1U : 0U, static_cast<unsigned long long>(aS / 1000ULL),
             aNReq ? 1U : 0U, static_cast<unsigned long long>(aN / 1000ULL),
             ltrIgn, slpS0, lpmEn, lpmSts);
    appendLine(out, line);

    struct LtrReg { uint32_t off; const char *name; };
    static constexpr LtrReg kLtrRegs[] {
        { 0x1B60U, "SPA"  },
        { 0x1B64U, "SPB"  },
        { 0x1B68U, "SATA" },
        { 0x1B6CU, "GBE"  },
        { 0x1B70U, "XHCI" },
        { 0x1B78U, "ME"   },
        { 0x1B80U, "SPC"  },
        { 0x1B84U, "AZ"   },
        { 0x1B8CU, "LPSS" },
        { 0x1B9CU, "ESPI" },
        { 0x1BA4U, "ISH"  },
        { 0x1BF0U, "CNV"  },
        { 0x1BF4U, "PMC"  },
    };
    for (size_t i = 0; i < sizeof(kLtrRegs) / sizeof(kLtrRegs[0]); ++i) {
        uint32_t raw = 0;
        if (!readPwrm32(kLtrRegs[i].off, raw)) continue;
        bool sr = false, nsr = false;
        const uint64_t sns = decodeLtrHalfNs(static_cast<uint16_t>(raw & 0xFFFFU), sr);
        const uint64_t nsns = decodeLtrHalfNs(static_cast<uint16_t>((raw >> 16) & 0xFFFFU), nsr);
        if (sr || nsr || raw != 0) {
            snprintf(line, sizeof(line),
                     "PCH_LTR %-4s(0x%04x)=0x%08x snoop=%u(%lluus) nonsnoop=%u(%lluus)",
                     kLtrRegs[i].name, kLtrRegs[i].off, raw,
                     sr ? 1U : 0U, static_cast<unsigned long long>(sns / 1000ULL),
                     nsr ? 1U : 0U, static_cast<unsigned long long>(nsns / 1000ULL));
            appendLine(out, line);
        }
    }
}

static void inspectOnePci(IOPCIDevice *pci, OSArray *out) {
    if (!pci || !out) return;

    const uint32_t bus  = pci->getBusNumber();
    const uint32_t dev  = pci->getDeviceNumber();
    const uint32_t func = pci->getFunctionNumber();
    const uint32_t id   = pci->configRead32(0x00);
    const uint16_t vid  = static_cast<uint16_t>(id & 0xFFFFU);
    const uint16_t did  = static_cast<uint16_t>((id >> 16) & 0xFFFFU);
    const uint16_t cmd  = pci->configRead16(0x04);
    const uint16_t sts  = pci->configRead16(0x06);

    int pmState = -1;
    uint32_t pmcsrVal = 0;
    bool hasPcie = false;
    uint32_t aspmSup = 0, aspmCur = 0, clkPm = 0, ltrEn = 0;
    bool hasL1ss = false;
    uint32_t l1ssSup = 0, l1ssEn = 0;

    if (sts & (1U << 4)) {
        uint8_t cap = static_cast<uint8_t>(pci->configRead8(0x34) & 0xFCU);
        for (unsigned i = 0; i < 48 && cap >= 0x40; ++i) {
            const uint32_t hdr = pci->configRead32(cap);
            if (hdr == 0xFFFFFFFFU) break;
            const uint8_t cid = static_cast<uint8_t>(hdr & 0xFFU);
            if (cid == 0x01U && pmState < 0) {
                pmcsrVal = pci->configRead16(cap + 4U);
                pmState = static_cast<int>(pmcsrVal & 3U);
            } else if (cid == 0x10U && !hasPcie) {
                hasPcie = true;
                const uint32_t lnkCap = pci->configRead32(cap + 0x0CU);
                const uint16_t lnkCtl = pci->configRead16(cap + 0x10U);
                const uint16_t devCtl2 = pci->configRead16(cap + 0x28U);
                aspmSup = (lnkCap >> 10) & 3U;
                aspmCur = lnkCtl & 3U;
                clkPm   = (lnkCtl >> 8) & 1U;
                ltrEn   = (devCtl2 >> 10) & 1U;
            }
            const uint8_t next = static_cast<uint8_t>((hdr >> 8) & 0xFCU);
            if (next == 0 || next == cap) break;
            cap = next;
        }
    }

    if (hasPcie && pmState == 0) {
        uint16_t ecap = 0x100U;
        for (unsigned i = 0; i < 32 && ecap >= 0x100U && ecap < 0xFF0U; ++i) {
            const uint32_t ehdr = pci->configRead32(ecap);
            if (ehdr == 0 || ehdr == 0xFFFFFFFFU) break;
            const uint16_t ecid = static_cast<uint16_t>(ehdr & 0xFFFFU);
            if (ecid == 0x001EU) {
                hasL1ss = true;
                l1ssSup = pci->configRead32(ecap + 4U) & 0x1FU;
                l1ssEn  = pci->configRead32(ecap + 8U) & 0x0FU;
                break;
            }
            const uint16_t next = static_cast<uint16_t>((ehdr >> 20) & 0xFFCU);
            if (next == 0 || next == ecap) break;
            ecap = next;
        }
    }

    const char *drvName = "NONE";
    if (auto iter = pci->getChildIterator(gIOServicePlane)) {
        if (auto child = iter->getNextObject()) {
            if (auto mc = child->getMetaClass()) {
                if (auto cname = mc->getClassName()) drvName = cname;
            }
        }
        iter->release();
    }

    const char *devName = pci->getName() ? pci->getName() : "?";
    char pmBuf[8];
    if (pmState >= 0) {
        snprintf(pmBuf, sizeof(pmBuf), "D%d", pmState);
    } else {
        snprintf(pmBuf, sizeof(pmBuf), "-");
    }

    char line[220];
    if (hasPcie) {
        snprintf(line, sizeof(line),
                 "PCI %02x:%02x.%x %-8s %04x:%04x cmd=%04x pm=%-2s aspm=%s(sup=%s) clkpm=%u ltr=%u l1ss=%x/%x drv=%s",
                 bus, dev, func, devName, vid, did, cmd, pmBuf,
                 aspmName(aspmCur), aspmName(aspmSup), clkPm, ltrEn,
                 hasL1ss ? l1ssEn : 0U, hasL1ss ? l1ssSup : 0U, drvName);
    } else {
        snprintf(line, sizeof(line),
                 "PCI %02x:%02x.%x %-8s %04x:%04x cmd=%04x pm=%-2s drv=%s",
                 bus, dev, func, devName, vid, did, cmd, pmBuf, drvName);
    }
    appendLine(out, line);
}

static bool serPMDiag(void *, void *, OSSerialize *s) {
    auto arr = OSArray::withCapacity(64);
    if (!arr) return false;

    collectCpuMsrs(arr);
    collectPchPwrm(arr);

    if (auto matching = IOService::serviceMatching("IOPCIDevice")) {
        if (auto iter = IOService::getMatchingServices(matching)) {
            while (auto obj = iter->getNextObject()) {
                if (auto pci = OSDynamicCast(IOPCIDevice, obj)) {
                    inspectOnePci(pci, arr);
                }
            }
            iter->release();
        }
        matching->release();
    }

    const bool ok = arr->serialize(s);
    arr->release();
    return ok;
}

} // namespace

void MBPMDiag::init() {
    auto root = IORegistryEntry::getRegistryRoot();
    if (!root) return;
    if (auto s = OSSerializer::forTarget(nullptr, serPMDiag)) {
        root->setProperty("MBE2023PMDiag", s);
        s->release();
    }
}
