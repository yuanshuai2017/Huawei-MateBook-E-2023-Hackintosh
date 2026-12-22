//
//  mb_pcid3.cpp
//  MateBookE2023Fix
//
//  Transitions known undriven Alder Lake-U CPU-die / PCH PCI devices on
//  Huawei MateBook E 2023 from D0 to D3hot so they stop blocking SoC
//  Package C3/C6/C8/C10 entry, WITHOUT disabling them in ACPI (_STA=0).
//
//  Safety guarantees:
//  - Runs 15s after boot (after all IOKit drivers have matched).
//  - Strict VID:DID allowlist (TDM0, IPU0, GNA0, TCPU, ISHD, PCH SRAM).
//  - NEVER touches a device that has any attached IOKit child driver or open
//    client, so future drivers (IPU6, ISH, etc.) automatically take priority.
//  - Controlled by boot-args: -mbe23-no-d3 (disable all), -mbe23-no-tdm-d3
//    (leave USB4 host router TDM0 in D0).
//  - Exports live IORegistry root property "MBE2023PciD3Diag".
//

#include "mb_pcid3.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSString.h>

namespace {

struct TargetPciDev {
    uint16_t vid;
    uint16_t did;
    const char *label;
    bool isTdm0;
};

static constexpr TargetPciDev kTargets[] {
    { 0x8086U, 0x463EU, "TDM0", false }, // USB4 / Thunderbolt 4 Host Router (00:0d.2) -> marked isTdm0 below
    { 0x8086U, 0x465DU, "IPU0", false }, // Intel IPU6 Camera ISP (00:05.0)
    { 0x8086U, 0x464FU, "GNA0", false }, // Intel GNA Accelerator (00:08.0)
    { 0x8086U, 0x461DU, "TCPU", false }, // Intel DPTF Processor Participant (00:04.0)
    { 0x8086U, 0x51FCU, "ISHD", false }, // Intel Integrated Sensor Hub (00:12.0)
    { 0x8086U, 0x51EFU, "SRAM", false }, // Intel PCH Shared SRAM (00:14.2)
};

struct DevDiagEntry {
    char text[128];
};

static constexpr size_t kMaxDiagEntries = 8;
static DevDiagEntry gEntries[kMaxDiagEntries] {};
static uint32_t gEntryCount = 0;
static bool gDone = false;
static bool gSkipTdm0 = false;
static bool gDebugLog = false;
static thread_call_t gWorker = nullptr;

static void recordEntry(const char *msg) {
    if (!msg) return;
    const uint32_t idx = __atomic_fetch_add(&gEntryCount, 1U, __ATOMIC_RELAXED);
    if (idx < kMaxDiagEntries) {
        snprintf(gEntries[idx].text, sizeof(gEntries[idx].text), "%s", msg);
    }
}

static bool hasAttachedChildOrOpen(IOPCIDevice *pci) {
    if (!pci) return true;
    if (pci->isOpen()) return true;
    bool hasChild = false;
    if (auto iter = pci->getChildIterator(gIOServicePlane)) {
        if (iter->getNextObject() != nullptr) {
            hasChild = true;
        }
        iter->release();
    }
    return hasChild;
}

static uint8_t findPmCapOffset(IOPCIDevice *pci) {
    const uint16_t sts = pci->configRead16(0x06);
    if ((sts & (1U << 4)) == 0) return 0;
    uint8_t cap = static_cast<uint8_t>(pci->configRead8(0x34) & 0xFCU);
    for (unsigned i = 0; i < 48 && cap >= 0x40; ++i) {
        const uint32_t hdr = pci->configRead32(cap);
        if (hdr == 0xFFFFFFFFU) break;
        if ((hdr & 0xFFU) == 0x01U) return cap;
        const uint8_t next = static_cast<uint8_t>((hdr >> 8) & 0xFCU);
        if (next == 0 || next == cap) break;
        cap = next;
    }
    return 0;
}

static void runPciD3Pass(thread_call_param_t, thread_call_param_t) {
    uint32_t putD3 = 0, skipped = 0;

    if (auto matching = IOService::serviceMatching("IOPCIDevice")) {
        if (auto iter = IOService::getMatchingServices(matching)) {
            while (auto obj = iter->getNextObject()) {
                auto pci = OSDynamicCast(IOPCIDevice, obj);
                if (!pci) continue;

                const uint32_t id = pci->configRead32(0x00);
                const uint16_t vid = static_cast<uint16_t>(id & 0xFFFFU);
                const uint16_t did = static_cast<uint16_t>((id >> 16) & 0xFFFFU);

                const TargetPciDev *hit = nullptr;
                for (size_t i = 0; i < sizeof(kTargets) / sizeof(kTargets[0]); ++i) {
                    if (kTargets[i].vid == vid && kTargets[i].did == did) {
                        hit = &kTargets[i];
                        break;
                    }
                }
                if (!hit) continue;

                char line[128];
                if (did == 0x463EU && gSkipTdm0) {
                    snprintf(line, sizeof(line), "%s (%04x:%04x) skipped by -mbe23-no-tdm-d3",
                             hit->label, vid, did);
                    recordEntry(line);
                    ++skipped;
                    continue;
                }

                if (hasAttachedChildOrOpen(pci)) {
                    snprintf(line, sizeof(line), "%s (%04x:%04x) skipped: driver attached or open",
                             hit->label, vid, did);
                    recordEntry(line);
                    ++skipped;
                    continue;
                }

                const uint8_t pmCap = findPmCapOffset(pci);
                if (pmCap == 0) {
                    snprintf(line, sizeof(line), "%s (%04x:%04x) skipped: no PM cap",
                             hit->label, vid, did);
                    recordEntry(line);
                    ++skipped;
                    continue;
                }

                const uint16_t cmdBefore = pci->configRead16(0x04);
                const uint16_t pmcsrBefore = pci->configRead16(pmCap + 4U);
                const uint32_t dBefore = pmcsrBefore & 3U;

                // Disable IO / MEM / BusMaster decode before entering D3hot
                if ((cmdBefore & 0x0007U) != 0) {
                    pci->configWrite16(0x04, static_cast<uint16_t>(cmdBefore & ~0x0007U));
                }

                if (dBefore != 3U) {
                    const uint16_t pmcsrNew = static_cast<uint16_t>((pmcsrBefore & ~3U) | 3U);
                    pci->configWrite16(pmCap + 4U, pmcsrNew);
                    IOSleep(1);
                }

                const uint16_t cmdAfter = pci->configRead16(0x04);
                const uint16_t pmcsrAfter = pci->configRead16(pmCap + 4U);
                const uint32_t dAfter = pmcsrAfter & 3U;

                if (dAfter == 3U) ++putD3;
                snprintf(line, sizeof(line), "%s (%04x:%04x) pmCap=0x%02x cmd=%04x->%04x D%u->D%u",
                         hit->label, vid, did, pmCap, cmdBefore, cmdAfter, dBefore, dAfter);
                recordEntry(line);
                if (gDebugLog || dAfter != 3U) {
                    IOLog("MBE23-PCID3: %s\n", line);
                }
            }
            iter->release();
        }
        matching->release();
    }

    __atomic_store_n(&gDone, true, __ATOMIC_RELEASE);
    IOLog("MBE23-PCID3: pass complete (d3=%u skipped=%u)\n", putD3, skipped);
}

static bool serDiag(void *, void *, OSSerialize *s) {
    auto arr = OSArray::withCapacity(kMaxDiagEntries + 1);
    if (!arr) return false;

    char hdr[96];
    const uint32_t count = __atomic_load_n(&gEntryCount, __ATOMIC_ACQUIRE);
    const bool done = __atomic_load_n(&gDone, __ATOMIC_ACQUIRE);
    snprintf(hdr, sizeof(hdr), "done=%u skipTdm0=%u entries=%u", done ? 1U : 0U, gSkipTdm0 ? 1U : 0U, count);
    if (auto hs = OSString::withCString(hdr)) {
        arr->setObject(hs);
        hs->release();
    }
    const uint32_t n = (count < kMaxDiagEntries) ? count : static_cast<uint32_t>(kMaxDiagEntries);
    for (uint32_t i = 0; i < n; ++i) {
        if (auto es = OSString::withCString(gEntries[i].text)) {
            arr->setObject(es);
            es->release();
        }
    }

    const bool ok = arr->serialize(s);
    arr->release();
    return ok;
}

} // namespace

void MBPciD3::init(bool skipTdm0, bool debugLog) {
    gSkipTdm0 = skipTdm0;
    gDebugLog = debugLog;

    if (auto root = IORegistryEntry::getRegistryRoot()) {
        if (auto s = OSSerializer::forTarget(nullptr, serDiag)) {
            root->setProperty("MBE2023PciD3Diag", s);
            s->release();
        }
    }

    if (!gWorker) {
        gWorker = thread_call_allocate(runPciD3Pass, nullptr);
        if (gWorker) {
            uint64_t deadline = 0;
            clock_interval_to_deadline(15, NSEC_PER_SEC, &deadline);
            thread_call_enter_delayed(gWorker, deadline);
        }
    }
}
