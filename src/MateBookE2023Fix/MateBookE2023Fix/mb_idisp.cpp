//
//  mb_idisp.cpp
//  MateBookE2023Fix
//
//  Enables Intel Alder Lake-P/U cAVS 2.5 (8086:51CC, 00:1f.3) Display Audio
//  (iDisp codec 0x8086:0x281c at HDA Address 2 / SDI2) alongside CX11970 + FS2119:
//
//  1. AppleHDAController hooks (local __TEXT,__text trampoline slots 1 & 2, zero Lilu pool):
//     - probeAudioLink: cycles Multi-Link #1 (iDisp @ 0x0C80) SPA 1->0->1 if STATESTS bit 2
//       is not yet latched before AppleHDAController scans.
//     - findValidDisplayCodec + probeAndInitDisplayCodec: dynamically attaches Address 2
//       on AppleHDAController's IOWorkLoop even when GPU PW2 comes up after boot.
//  2. AppleHDA hooks (vtable slot patches + local trampoline slot 0, zero Lilu pool):
//     - AppleHDAFunctionGroup::pathMapCanBeConstructedByDiscovery: returns true ONLY for
//       Intel iDisp 0x8086:0x28xx (CX11970 0x14F120D0 untouched).
//     - AppleHDAFunctionGroup::constructPathMapByDiscovery: dynamically enumerates real
//       hardware Converters & Output Pin Complexes + connection lists and constructs the
//       exact per-pin PathSet array expected by AppleHDAHDMI_DPDriver.
//     - AppleHDAHDMI_DPDriver::handleValidEDIDAction: defensive NULL-fCodec (+0x158) guard.
//  3. Exports real Address 2 HDA verb topology (NIDs, wcaps, connList, defCfg, pinSense)
//     to "MBE2023iDispCodecDump" and supports live root commands via "MBE2023iDispCtl".
//

#include "mb_idisp.hpp"
#include "mb_fs2119.hpp"

#include <Headers/kern_disasm.hpp>
#include <Headers/kern_util.hpp>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSString.h>

class MBE2023iDispCtl : public IOService {
    OSDeclareDefaultStructors(MBE2023iDispCtl)
public:
    IOReturn setProperties(OSObject *properties) override;
};

OSDefineMetaClassAndStructors(MBE2023iDispCtl, IOService)

// Dedicated executable trampoline slots inside our own __TEXT,__text (3 x 64 bytes).
extern "C" {
__attribute__((section("__TEXT,__text"), aligned(16), used))
static uint8_t mbeIdispTrampolinePool[192] = {
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
    0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90
};
}

namespace {

static constexpr uint32_t kIntelAdlHdefId = 0x51CC8086U;

static constexpr uint32_t kHdaGcapOff     = 0x00;
static constexpr uint32_t kHdaGctlOff     = 0x08;
static constexpr uint32_t kHdaWakeenOff   = 0x0C;
static constexpr uint32_t kHdaStatestsOff = 0x0E;
static constexpr uint32_t kHdaLlchOff     = 0x14;
static constexpr uint32_t kHdaCorbctlOff  = 0x4C;
static constexpr uint32_t kHdaRirbctlOff  = 0x5C;
static constexpr uint32_t kHdaEm2Off      = 0x1030;

static constexpr uint32_t kMlCapId        = 2U;
static constexpr uint32_t kMlRegMlcd      = 0x04;
static constexpr uint32_t kMlRegLcap      = 0x00;
static constexpr uint32_t kMlRegLctl      = 0x04;
static constexpr uint32_t kMlRegLsdiid    = 0x0C;

static constexpr uint32_t kMlLctlSpa      = (1U << 16);
static constexpr uint32_t kMlLctlCpa      = (1U << 23);

// Verified object & vtable byte offsets in SimpleHDA's AppleHDA:
static constexpr size_t kFgOffCodecDev    = 0x10;  // AppleHDANode::fCodecDevice (IOHDACodecDevice*)
static constexpr size_t kNodeOffSuppPwr   = 0x24;  // AppleHDANode::fSupportedPowerStates (bit0=D0, bit3=D3, bit4=D3cold)
static constexpr size_t kNodeOffCurPwr    = 0x48;  // AppleHDANode::fCurrentPowerState
static constexpr size_t kFgOffRateMask    = 0x64;  // AppleHDANode::fSupportedSampleSizeRatesMask
static constexpr size_t kFgOffPowerRef    = 0xB0;  // AppleHDAFunctionGroup::fPowerOnRefCount
static constexpr size_t kFgOffVendorId    = 0xE0;  // DevIdStruct::vendorID inside AppleHDAFunctionGroup
static constexpr size_t kFgVtSetPower     = 0x188; // AppleHDAFunctionGroup::setPowerState(uint32_t, bool)
static constexpr size_t kFgVtWidgetCount  = 0x208; // AppleHDAFunctionGroup::getWidgetCount()
static constexpr size_t kFgVtWidgetAtIdx  = 0x210; // AppleHDAFunctionGroup::getWidgetForIndex(uint32_t)
static constexpr size_t kFgVtWidgetByNid  = 0x218; // AppleHDAFunctionGroup::getWidgetWithNodeID(uint16_t)
static constexpr size_t kFgVtLogPathMap   = 0x240; // AppleHDAFunctionGroup::logConstructedPathMap(OSArray*)
static constexpr size_t kFgVtHdmiCap      = 0x1B0; // AppleHDAFunctionGroup::hdmiCapable()
static constexpr size_t kFgVtDpCap        = 0x1B8; // AppleHDAFunctionGroup::displayPortCapable()
static constexpr size_t kFgVtExtUnsol     = 0x338; // AppleHDAFunctionGroup::externalDeviceUnsolicitedResponse(uint32_t)
static constexpr size_t kFgVtApplyHwInit  = 0x340; // AppleHDAFunctionGroup::applyCodecSpecificHardwareInitialization()
static constexpr size_t kFgVtGetPinType   = 0x348; // AppleHDAFunctionGroup::getPinWidgetForType(uint32_t)

static constexpr size_t kWgVtInitForNid   = 0x118; // AppleHDAWidget::initForNodeID(uint16_t, OSObject*, OSObject*)
static constexpr size_t kWgVtNodeID       = 0x130; // AppleHDANode::nodeID()
static constexpr size_t kWgVtSetPower     = 0x188; // AppleHDAWidget::setPowerState(uint32_t, bool)
static constexpr size_t kWgVtType         = 0x1A8; // AppleHDANode::type()
static constexpr size_t kWgVtConnCount    = 0x490; // AppleHDAWidget::connectionListCount()
static constexpr size_t kWgVtConnAtIdx    = 0x498; // AppleHDAWidget::nodeIdForConnectionListAtIndex(uint32_t)
static constexpr size_t kWgVtOutCapable   = 0x518; // AppleHDAWidget::outputCapable()
static constexpr size_t kWgOffRateCaps    = 0x28;  // AppleHDANode::fSupportedSampleSizeRates
static constexpr size_t kWgOffFmtCaps     = 0x2C;  // AppleHDANode::fSupportedStreamFormats
static constexpr size_t kWgOffRateMask    = 0x64;  // AppleHDANode::fSupportedSampleSizeRatesMask (0 in base class!)
static constexpr size_t kWgOffFuncGrp     = 0x78;  // AppleHDAWidget::fFunctionGroup (AppleHDAFunctionGroup*)
static constexpr size_t kWgOffHasConnList = 0xE9;  // AppleHDAWidget::fHasConnectionList (bit 0)
static constexpr size_t kWgOffConnList    = 0xF0;  // AppleHDAWidget::fConnectionList (OSArray* of OSNumber)
static constexpr size_t kWgOffPinSense    = 0x114; // AppleHDAWidget::fCachedPinSense
static constexpr size_t kWgOffDevListLen  = 0x11C; // AppleHDAWidget::fDeviceListLength
static constexpr size_t kWgOffDevSelect   = 0x120; // AppleHDAWidget::fDeviceSelect
static constexpr size_t kWgOffDipType     = 0x154; // AppleHDAWidget::fDipLayoutType (3=Intel DP, 4=generic)

static constexpr size_t kEngOffSampleRate  = 0x8C;  // IOAudioEngine::sampleRate.whole
static constexpr size_t kEngOffHdaStream   = 0x140; // AppleHDAEngine::fHDAStream (IOHDAStream*)
static constexpr size_t kEngOffAudioStream = 0x148; // AppleHDAEngine::fAudioStream (AppleHDAStream*)
static constexpr size_t kEngOffPathSets    = 0x150; // AppleHDAEngine::fPathSets (OSArray*)
static constexpr size_t kEngOffSelPathIdx  = 0x1A0; // AppleHDAEngine::fSelectedPathSetIndex
static constexpr size_t kEngOffHeadData    = 0x430; // AppleHDAEngineOutputDP::fHeadData

static constexpr size_t kHdmiDrvOffCurPwr  = 0xA8;  // IOAudioDevice::currentPowerState
static constexpr size_t kHdmiDrvOffPendPwr = 0xAC;  // IOAudioDevice::pendingPowerState
static constexpr size_t kHdmiDrvOffAudioEn = 0xB0;  // IOAudioDevice::audioEngines (OSArray*)
static constexpr size_t kHdmiDrvOffLayout  = 0x100; // AppleHDADriver::fLayoutDict
static constexpr size_t kHdmiDrvOffPathMap = 0x108; // AppleHDADriver::fPathMap (OSArray*)
static constexpr size_t kHdmiDrvOffCfgDict = 0x130; // AppleHDADriver::fConfigDict
static constexpr size_t kHdmiDrvOffCodec   = 0x158; // AppleHDAHDMI_DPDriver::fCodec
static constexpr size_t kHdmiDrvOffFuncGrp = 0x160; // AppleHDAHDMI_DPDriver::fFunctionGroup
static constexpr size_t kHdmiDrvOffEngArr  = 0x168; // AppleHDAHDMI_DPDriver::fEngineArray (OSArray*)
static constexpr size_t kHdmiDrvVtSetAct   = 0xA48; // AppleHDADriver::setPowerStateToActive()
static constexpr size_t kHdmiDrvVtActEngs  = 0xAE0; // AppleHDADriver::activateAudioEngines()
static constexpr size_t kHdmiDrvVtCreateDP = 0xBF8; // AppleHDAHDMI_DPDriver::createAudioOutputEngineDP()

// Verified HDAGFXHeadAssociationStruct offsets in SimpleHDA's AppleHDA:
static constexpr size_t kHeadOffEngine     = 0x18;
static constexpr size_t kHeadOffSadCount   = 0x30;
static constexpr size_t kHeadOffEdidFlags  = 0x38;
static constexpr size_t kHeadOffAvSigType  = 0x138;
static constexpr size_t kHeadOffPinNid     = 0x147;
static constexpr size_t kHeadOffAfgNid     = 0x148;
static constexpr size_t kHeadOffCodecAddr  = 0x149;

static bool gInitialized = false;
static bool gReadOnly = false;
static bool gDebugLog = false;
static thread_call_t gWorker = nullptr;
static uint32_t gPollAttempts = 0;
static uint32_t gLateAttachAttempts = 0;
static uint32_t gCmdSeq = 0;
static MBE2023iDispCtl *gCtlService = nullptr;
static bool gLiveSerializerPublished = false;

// Short negative cooldown (absolute time) if Address 2 ever times out,
// avoiding repeated 1.0s verb timeouts within the same modeset burst without
// ever deferring AppleHDAHDMI_DPDriver::message onto a background thread
// (which would invert the IOFramebuffer -> AppleHDAHDMI_DPDriver WorkLoop lock order).
static uint64_t gAddr2DeadUntilAbs = 0;

// Hook state & diagnostics
// gHookMask bits:
//   bit0(0x01)=fgApplyHwInit,  bit1(0x02)=probeAudioLink, bit2(0x04)=findValidDisplayCodec, bit3(0x08)=probeAndInitSym
//   bit4(0x10)=fgCanDiscover,  bit5(0x20)=fgConstructPathMap, bit6(0x40)=hdmiHandleValidEdidGuard
//   bit7(0x80)=createDP, bit8(0x100)=actEng, bit9(0x200)=widgetInit, bit10(0x400)=fgSetPwr, bit11(0x800)=wgSetPwr
static mach_vm_address_t gOrgProbeAudioLink = 0;
static mach_vm_address_t gOrgFindValidDisplayCodec = 0;
static mach_vm_address_t gProbeAndInitDisplayCodecAddr = 0;
static mach_vm_address_t gOrgApplyHwInit = 0;
static mach_vm_address_t gOrgConstructPathMapByDiscovery = 0;
static mach_vm_address_t gOrgHandleValidEDIDAction = 0;
static mach_vm_address_t gOrgCreateAudioOutputEngineDP = 0;
static mach_vm_address_t gOrgActivateAudioEngines = 0;
static mach_vm_address_t gOrgWidgetInitForNodeID = 0;
static mach_vm_address_t gOrgFgSetPowerState = 0;
static mach_vm_address_t gOrgWidgetSetPowerState = 0;

static uint32_t gHookMask = 0;
static uint32_t gProbeHookHits = 0;
static uint32_t gLateAttachCount = 0;
static uint32_t gCanDiscoverHits = 0;
static uint32_t gConstructHits = 0;
static uint32_t gValidEdidHits = 0;
static uint32_t gNullCodecGuardHits = 0;
static uint32_t gDeadCodecGuardHits = 0;
static uint32_t gVendorSkipHits = 0;
static uint32_t gFgD3BlockHits = 0;
static uint32_t gWgD3BlockHits = 0;
static uint32_t gAutoHotplugHits = 0;
static uint32_t gCreateDpHits = 0;
static uint32_t gCreateDpKr = 0xFFFFFFFFU;
static uint32_t gActEngHits = 0;
static uint32_t gActEngRet = 0xFFU;
static uint32_t gWidgetFixCount = 0;
static uint32_t gConnListFixCount = 0;
static uint32_t gPinOutEnFixCount = 0;
static uint32_t gLastConvRates = 0;
static uint32_t gLastConvFmts = 0;
static uint32_t gLastDipType = 0;
static bool gAllowIdispD3 = false;
static uint32_t gVendorUnlockHits = 0;
static uint32_t gVendorBefore = 0xFFFFFFFFU;
static uint32_t gVendorAfter = 0xFFFFFFFFU;
static uint32_t gAfgSubAfter = 0;
static int32_t  gInjectDisplayMask = 0;

// Latest handleValidEDIDAction diagnostic trace
static uint32_t gEdidA8Before = 0xFFU;
static uint32_t gEdidA8After  = 0xFFU;
static uint32_t gEdidAcBefore = 0xFFU;
static uint32_t gEdidAcAfter  = 0xFFU;
static uint32_t gEdidWakeKr   = 0;
static uint32_t gEdidSigType  = 0;
static uint32_t gEdidPinNid   = 0;
static uint32_t gEdidAfgNid   = 0;
static uint32_t gEdidAddr     = 0;
static uint32_t gEdidHadEng   = 0;
static uint32_t gEdidRetKr    = 0;

static uint32_t gEdidLayoutOk = 0;
static uint32_t gEdidCfgOk    = 0;
static uint32_t gEdidPmapCnt  = 0;
static uint32_t gEdidEngArrCnt = 0;
static uint32_t gEdidIoEngCnt = 0;
static uint32_t gEdidHdmiCap  = 0;
static uint32_t gEdidDpCap    = 0;
static uint32_t gEdidPinSense = 0;
static uint32_t gEdidDevLen   = 0;
static uint32_t gEdidDevSel   = 0;
static int32_t  gEdidSadCnt   = -1;
static uint32_t gEdidFlags    = 0;

// Snapshot of dynamically constructed PathMap for MBE2023iDispDiag
static uint32_t gBuiltPathCount = 0;
static uint16_t gBuiltPinNids[24] {};
static uint16_t gBuiltConvNids[24] {};
static uint32_t gBuiltVendor = 0;

static inline uint32_t rd32(uintptr_t base, uint32_t len, uint32_t off) {
    if (!base || off + 4U > len) return 0xFFFFFFFFU;
    return *reinterpret_cast<volatile uint32_t *>(base + off);
}

static inline uint16_t rd16(uintptr_t base, uint32_t len, uint32_t off) {
    if (!base || off + 2U > len) return 0xFFFFU;
    return *reinterpret_cast<volatile uint16_t *>(base + off);
}

static inline uint8_t rd8(uintptr_t base, uint32_t len, uint32_t off) {
    if (!base || off + 1U > len) return 0xFFU;
    return *reinterpret_cast<volatile uint8_t *>(base + off);
}

static inline void wr32(uintptr_t base, uint32_t len, uint32_t off, uint32_t val) {
    if (!base || off + 4U > len) return;
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
}

static void copyBytes(uint8_t *dst, const uint8_t *src, size_t n) {
    for (size_t i = 0; i < n; ++i) dst[i] = src[i];
}

static void writeU64LE(uint8_t *dst, uint64_t val) {
    for (size_t i = 0; i < 8; ++i) dst[i] = static_cast<uint8_t>((val >> (i * 8U)) & 0xFFU);
}

static size_t computeSafePrologLen(mach_vm_address_t target) {
    size_t off = 0;
    while (off < 14) {
        hde64s hs {};
        const size_t len = Disassembler::hdeDisasm(target + off, &hs);
        if (len == 0 || (hs.flags & F_ERROR)) return 0;
        if (hs.flags & F_RELATIVE) return 0;
        if ((hs.flags & F_MODRM) && hs.modrm_mod == 0 && hs.modrm_rm == 5) return 0;
        off += len;
        if (off > 32) return 0;
    }
    return off;
}

static bool routeLocalSlot(KernelPatcher &patcher, mach_vm_address_t target,
                           mach_vm_address_t replacement, uint32_t slot, mach_vm_address_t &orgOut) {
    if (!target || !replacement || slot >= 3U) return false;
    if (*reinterpret_cast<const uint16_t *>(target) == 0x25FFU) return false;

    const size_t prologLen = computeSafePrologLen(target);
    if (prologLen < 14 || prologLen > 32) return false;

    uint8_t trampBuf[48] {};
    copyBytes(trampBuf, reinterpret_cast<const uint8_t *>(target), prologLen);
    trampBuf[prologLen + 0] = 0xFF;
    trampBuf[prologLen + 1] = 0x25;
    trampBuf[prologLen + 2] = 0x00;
    trampBuf[prologLen + 3] = 0x00;
    trampBuf[prologLen + 4] = 0x00;
    trampBuf[prologLen + 5] = 0x00;
    writeU64LE(trampBuf + prologLen + 6, target + prologLen);

    const auto slotAddr = reinterpret_cast<mach_vm_address_t>(&mbeIdispTrampolinePool[slot * 64U]);
    patcher.routeBlock(slotAddr, trampBuf, prologLen + 14, false, true);
    if (patcher.getError() != KernelPatcher::Error::NoError) {
        patcher.clearError();
        return false;
    }

    uint8_t jmpBuf[14] { 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00 };
    writeU64LE(jmpBuf + 6, replacement);
    patcher.routeBlock(target, jmpBuf, sizeof(jmpBuf), false, true);
    if (patcher.getError() != KernelPatcher::Error::NoError) {
        patcher.clearError();
        return false;
    }

    orgOut = slotAddr;
    return true;
}

static bool patchVtableSlot(KernelPatcher &patcher, mach_vm_address_t vtableSym,
                            mach_vm_address_t origFn, mach_vm_address_t newFn) {
    if (!vtableSym || !origFn || !newFn) return false;
    // Itanium C++ ABI vtable starts at vtableSym + 0x10; scan up to +0x340 for unique match
    mach_vm_address_t matchAddr = 0;
    uint32_t hits = 0;
    for (size_t off = 0x10; off <= 0x340; off += 8) {
        const uint64_t val = *reinterpret_cast<const uint64_t *>(vtableSym + off);
        if (val == origFn) {
            matchAddr = vtableSym + off;
            ++hits;
        }
    }
    if (hits != 1U || !matchAddr) return false;

    uint8_t ptrBuf[8] {};
    writeU64LE(ptrBuf, newFn);
    patcher.routeBlock(matchAddr, ptrBuf, sizeof(ptrBuf), false, true);
    if (patcher.getError() != KernelPatcher::Error::NoError) {
        patcher.clearError();
        return false;
    }
    return true;
}

static void appendLine(OSArray *arr, const char *fmt, ...) {
    if (!arr) return;
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (auto s = OSString::withCString(buf)) {
        arr->setObject(s);
        s->release();
    }
    if (gDebugLog) {
        IOLog("MBE23-iDisp: %s\n", buf);
    }
}

static void publishRootArray(const char *key, OSArray *arr) {
    if (!key || !arr) return;
    if (auto root = IORegistryEntry::getRegistryRoot()) {
        if (auto copy = OSArray::withArray(arr)) {
            root->setProperty(key, copy);
            copy->release();
        }
    }
}

static IOPCIDevice *findHdefPciDevice() {
    auto matching = IOService::serviceMatching("IOPCIDevice");
    if (!matching) return nullptr;
    auto iter = IOService::getMatchingServices(matching);
    matching->release();
    if (!iter) return nullptr;
    IOPCIDevice *found = nullptr;
    while (auto obj = iter->getNextObject()) {
        if (auto pci = OSDynamicCast(IOPCIDevice, obj)) {
            if (pci->configRead32(0) == kIntelAdlHdefId) {
                found = pci;
                found->retain();
                break;
            }
        }
    }
    iter->release();
    return found;
}

static IOService *findAppleHDAController(IOPCIDevice *pci) {
    if (!pci) return nullptr;
    auto iter = pci->getChildIterator(gIOServicePlane);
    if (!iter) return nullptr;
    IOService *found = nullptr;
    while (auto obj = iter->getNextObject()) {
        if (auto svc = OSDynamicCast(IOService, obj)) {
            if (!svc->isInactive() && svc->metaCast("AppleHDAController")) {
                found = svc;
                found->retain();
                break;
            }
        }
    }
    iter->release();
    return found;
}

static IOService *findCodecAtAddress(IOService *ctrl, uint32_t wantAddr) {
    if (!ctrl) return nullptr;
    auto citer = ctrl->getChildIterator(gIOServicePlane);
    if (!citer) return nullptr;
    IOService *found = nullptr;
    while (auto cobj = citer->getNextObject()) {
        if (auto cdev = OSDynamicCast(IOService, cobj)) {
            if (!cdev->isInactive() && cdev->metaCast("IOHDACodecDevice")) {
                if (auto a = OSDynamicCast(OSNumber, cdev->getProperty("IOHDACodecAddress"))) {
                    if (a->unsigned32BitValue() == wantAddr) {
                        found = cdev;
                        found->retain();
                        break;
                    }
                }
            }
        }
    }
    citer->release();
    return found;
}

static IOService *findHdmiDpDriver() {
    auto matching = IOService::serviceMatching("AppleHDAHDMI_DPDriver");
    if (!matching) return nullptr;
    auto iter = IOService::getMatchingServices(matching);
    matching->release();
    if (!iter) return nullptr;
    IOService *found = nullptr;
    while (auto obj = iter->getNextObject()) {
        if (auto svc = OSDynamicCast(IOService, obj)) {
            if (!svc->isInactive()) {
                found = svc;
                found->retain();
                break;
            }
        }
    }
    iter->release();
    return found;
}

static bool hasExternalDpAudioReady() {
    auto matching = IOService::serviceMatching("AppleIntelFramebuffer");
    if (!matching) return false;
    auto iter = IOService::getMatchingServices(matching);
    matching->release();
    if (!iter) return false;
    bool ready = false;
    while (auto obj = iter->getNextObject()) {
        auto svc = OSDynamicCast(IOService, obj);
        if (!svc || svc->isInactive()) continue;
        OSObject *prop = svc->getProperty("audio-codec-info");
        if (!prop) continue;
        if (auto num = OSDynamicCast(OSNumber, prop)) {
            if (num->unsigned32BitValue() != 0U) {
                ready = true;
                break;
            }
        } else if (auto dat = OSDynamicCast(OSData, prop)) {
            if (dat->getLength() >= 4U) {
                const uint32_t v = *reinterpret_cast<const uint32_t *>(dat->getBytesNoCopy());
                if (v != 0U) {
                    ready = true;
                    break;
                }
            }
        }
    }
    iter->release();
    return ready;
}

static bool hasCodecAtAddress(IOService *ctrl, uint32_t wantAddr) {
    if (auto c = findCodecAtAddress(ctrl, wantAddr)) {
        c->release();
        return true;
    }
    return false;
}

static uint32_t findMlCapOffset(uintptr_t bar0, uint32_t len) {
    uint32_t off = rd32(bar0, len, kHdaLlchOff) & 0xFFFFU;
    for (int i = 0; i < 16 && off >= 0x40U && (off & 3U) == 0 && off + 8U <= len; ++i) {
        const uint32_t hdr = rd32(bar0, len, off);
        if (hdr == 0xFFFFFFFFU) break;
        const uint32_t capId = (hdr >> 16) & 0xFFFU;
        if (capId == kMlCapId) return off;
        off = hdr & 0xFFFFU;
    }
    return 0;
}

static uint32_t findIdispLinkBase(uintptr_t bar0, uint32_t len, uint32_t mlOff) {
    if (!mlOff) return 0;
    const uint32_t lcap80 = rd32(bar0, len, mlOff + 0x80U + kMlRegLcap);
    if (lcap80 != 0 && lcap80 != 0xFFFFFFFFU) return mlOff + 0x80U;
    const uint32_t lcap60 = rd32(bar0, len, mlOff + 0x60U + kMlRegLcap);
    if (lcap60 != 0 && lcap60 != 0xFFFFFFFFU) return mlOff + 0x60U;
    return 0;
}

static bool pollCpaState(uintptr_t bar0, uint32_t len, uint32_t linkBase, bool wantOn) {
    for (int w = 0; w < 25; ++w) {
        IOSleep(1);
        const bool isOn = (rd32(bar0, len, linkBase + kMlRegLctl) & kMlLctlCpa) != 0;
        if (isOn == wantOn) return true;
    }
    return false;
}

static uint8_t readPmState(IOPCIDevice *pci) {
    UInt8 pmOff = 0;
    if (pci->findPCICapability(kIOPCIPowerManagementCapability, &pmOff) && pmOff) {
        return static_cast<uint8_t>(pci->configRead16(pmOff + 4) & 3U);
    }
    return 0xFFU;
}

static uint16_t cycleIdispLinkAndReadStatests(IOPCIDevice *pci, uint32_t *outLctl = nullptr) {
    if (!pci || gReadOnly) return 0;
    const uint16_t cmd = pci->configRead16(0x04);
    if ((cmd & 0x02U) == 0 || readPmState(pci) != 0) return 0;
    IOMemoryMap *bar0Map = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    if (!bar0Map) return 0;

    const uintptr_t bar0 = static_cast<uintptr_t>(bar0Map->getVirtualAddress());
    const uint32_t barLen = static_cast<uint32_t>(bar0Map->getLength());
    uint16_t st = rd16(bar0, barLen, kHdaStatestsOff);
    const uint32_t gctl = rd32(bar0, barLen, kHdaGctlOff);
    const uint32_t mlOff = findMlCapOffset(bar0, barLen);
    const uint32_t idispBase = findIdispLinkBase(bar0, barLen, mlOff);

    if ((gctl & 1U) != 0 && idispBase && idispBase != mlOff + 0x40U) {
        const uint32_t lsdi = rd32(bar0, barLen, idispBase + kMlRegLsdiid);
        if ((lsdi & 1U) == 0) {
            const uint32_t lctl0 = rd32(bar0, barLen, idispBase + kMlRegLctl);
            if ((lctl0 & kMlLctlSpa) != 0) {
                wr32(bar0, barLen, idispBase + kMlRegLctl, lctl0 & ~kMlLctlSpa);
                pollCpaState(bar0, barLen, idispBase, false);
                IOSleep(5);
            }
            wr32(bar0, barLen, idispBase + kMlRegLctl, lctl0 | kMlLctlSpa);
            pollCpaState(bar0, barLen, idispBase, true);
            IOSleep(25);
            if (outLctl) *outLctl = rd32(bar0, barLen, idispBase + kMlRegLctl);
            st = rd16(bar0, barLen, kHdaStatestsOff);
        }
    }
    bar0Map->release();
    return st;
}

static bool ensureControllerAwake(IOPCIDevice *pci, IOService *ctrl,
                                  uint8_t *outCorbCtl = nullptr, uint8_t *outRirbCtl = nullptr) {
    uint8_t corb = 0xFFU, rirb = 0xFFU;
    if (!pci || !ctrl) {
        if (outCorbCtl) *outCorbCtl = corb;
        if (outRirbCtl) *outRirbCtl = rirb;
        return false;
    }

    const auto readCorbRirb = [&]() {
        const uint16_t cmd = pci->configRead16(0x04);
        if ((cmd & 0x02U) == 0 || readPmState(pci) != 0) return;
        if (IOMemoryMap *m = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0)) {
            const uintptr_t b = static_cast<uintptr_t>(m->getVirtualAddress());
            const uint32_t l = static_cast<uint32_t>(m->getLength());
            corb = rd8(b, l, kHdaCorbctlOff);
            rirb = rd8(b, l, kHdaRirbctlOff);
            m->release();
        }
    };

    readCorbRirb();
    if (ctrl->getPowerState() < 2U || (corb & 0x02U) == 0) {
        ctrl->makeUsable();
        ctrl->activityTickle(kIOPMSuperclassPolicy1, 2U);
        ctrl->changePowerStateTo(2U);
        for (int w = 0; w < 20; ++w) {
            IOSleep(25);
            readCorbRirb();
            if (ctrl->getPowerState() >= 2U && (corb & 0x02U) != 0) break;
        }
    }

    if (outCorbCtl) *outCorbCtl = corb;
    if (outRirbCtl) *outRirbCtl = rirb;
    return (corb & 0x02U) != 0;
}

// --- AppleHDAFunctionGroup & AppleHDAHDMI_DPDriver hook wrappers ---

static bool execCodecVerb(IOService *codec, uint16_t nid, uint16_t verb, uint16_t param, uint32_t &resp) {
    resp = 0;
    const mach_vm_address_t fnAddr = MBFS2119::getExecuteVerbAddr();
    if (!codec || !fnAddr) return false;
    using ExecVerbFn = IOReturn (*)(IOService *, uint16_t, uint16_t, uint16_t, uint32_t *, bool);
    return reinterpret_cast<ExecVerbFn>(fnAddr)(codec, nid, verb, param, &resp, true) == kIOReturnSuccess;
}

static inline uint32_t readFgVendorId(void *fg) {
    if (!fg) return 0;
    return *reinterpret_cast<const uint32_t *>(reinterpret_cast<const uint8_t *>(fg) + kFgOffVendorId);
}

static inline bool isIntelIdispVendor(uint32_t vendorId) {
    return (vendorId & 0xFFFFFF00U) == 0x80862800U;
}

static inline bool isAddr2InDeadCooldown() {
    const uint64_t until = __atomic_load_n(&gAddr2DeadUntilAbs, __ATOMIC_ACQUIRE);
    if (until == 0) return false;
    uint64_t now = 0;
    clock_get_uptime(&now);
    return now < until;
}

static inline void markAddr2DeadCooldown(uint32_t ms) {
    uint64_t deadline = 0;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    __atomic_store_n(&gAddr2DeadUntilAbs, deadline, __ATOMIC_RELEASE);
}

static inline void clearAddr2DeadCooldown() {
    __atomic_store_n(&gAddr2DeadUntilAbs, 0ULL, __ATOMIC_RELEASE);
}

// Intel ICL/TGL/ADL-P (0x8086:0x281c) hidden vendor widget is NID 0x02:
// verb 0x781 param 0x03 = INTEL_EN_ALL_PIN_CVTS (0x01) | INTEL_EN_DP12 (0x02).
// Fail fast on first verb timeout so an unresponsive codec never stalls WindowServer.
static bool unlockIntelIdispAllPinsOnCodec(IOService *codec) {
    if (!codec) return false;
    uint32_t tmp = 0, before = 0xFFFFFFFFU, after = 0xFFFFFFFFU, afgSub = 0;
    const bool okBefore = execCodecVerb(codec, 0x02, 0xF81, 0x00, before);
    if (!okBefore) {
        gVendorBefore = 0xFFFFFFFFU;
        gVendorAfter  = 0xFFFFFFFFU;
        gAfgSubAfter  = 0;
        markAddr2DeadCooldown(5000);
        __atomic_fetch_add(&gVendorUnlockHits, 1U, __ATOMIC_RELAXED);
        IOLog("MBE23-iDisp: NID 0x02 read failed (codec unresponsive), aborting fast\n");
        return false;
    }
    clearAddr2DeadCooldown();
    const uint16_t setParam = (before != 0xFFFFFFFFU)
        ? static_cast<uint16_t>((before & 0xFFU) | 0x03U)
        : 0x0003U;
    if ((before & 0x03U) != 0x03U) {
        execCodecVerb(codec, 0x02, 0x781, setParam, tmp);
        IOSleep(2);
    }
    execCodecVerb(codec, 0x02, 0xF81, 0x00, after);
    execCodecVerb(codec, 0x01, 0xF00, 0x04, afgSub);

    gVendorBefore = before;
    gVendorAfter  = after;
    gAfgSubAfter  = afgSub;
    __atomic_fetch_add(&gVendorUnlockHits, 1U, __ATOMIC_RELAXED);
    IOLog("MBE23-iDisp: NID 0x02 vendor verb 0x%08x -> 0x%08x (set=0x%02x afgSub=0x%08x)\n",
          before, after, setParam, afgSub);
    return true;
}

static bool unlockIntelIdispAllPins() {
    IOPCIDevice *pci = findHdefPciDevice();
    if (!pci) return false;
    IOService *ctrl = findAppleHDAController(pci);
    pci->release();
    if (!ctrl) return false;
    IOService *codec = findCodecAtAddress(ctrl, 2U);
    ctrl->release();
    if (!codec) return false;
    const bool ok = unlockIntelIdispAllPinsOnCodec(codec);
    codec->release();
    return ok;
}

// Runs inside AppleHDAFunctionGroup::initForNodeID (after AFG D0, right before
// GET_PARAMETER SUBORDINATE_NODE_COUNT) AND inside performPowerRailRestore() on wake.
static IOReturn wrapApplyCodecSpecificHardwareInitialization(void *fg) {
    if (fg && isIntelIdispVendor(readFgVendorId(fg))) {
        auto *fgb = reinterpret_cast<uint8_t *>(fg);
        *reinterpret_cast<uint32_t *>(fgb + kFgOffRateMask) = 0xFFFFFFFFU;
        if (!gAllowIdispD3) {
            // Keep AFG D0-only in fSupportedPowerStates so AppleHDANode::setPowerState
            // and supportsD3Cold/supportsS3D3cold never emit SET_POWER_STATE(D3/D3cold).
            *reinterpret_cast<uint32_t *>(fgb + kNodeOffSuppPwr) &= 0x01U;
        }
        if (isAddr2InDeadCooldown()) {
            __atomic_fetch_add(&gVendorSkipHits, 1U, __ATOMIC_RELAXED);
        } else {
            auto *codec = *reinterpret_cast<IOService * const *>(fgb + kFgOffCodecDev);
            if (codec && codec->metaCast("IOHDACodecDevice")) {
                unlockIntelIdispAllPinsOnCodec(codec);
            } else {
                unlockIntelIdispAllPins();
            }
        }
    }
    if (gOrgApplyHwInit) {
        return FunctionCast(wrapApplyCodecSpecificHardwareInitialization, gOrgApplyHwInit)(fg);
    }
    return kIOReturnSuccess;
}

// Intel ADL-P iDisp (0x8086:0x281c) cannot wake from AFG D3 via HDA CORB/SPA alone
// without i915 SKL_AUD_CODEC_WAKE_SIGNAL (0x65F10 bit 15). Keep 0x8086:0x28xx in D0
// across display hotplug while keeping AppleHDAFunctionGroup's refcount (+0xB0) consistent.
static IOReturn wrapFgSetPowerState(void *fg, uint32_t state, bool force) {
    if (fg && !gAllowIdispD3 && isIntelIdispVendor(readFgVendorId(fg))) {
        auto *fgb = reinterpret_cast<uint8_t *>(fg);
        *reinterpret_cast<uint32_t *>(fgb + kNodeOffSuppPwr) &= 0x01U;
        if (state != 0U) {
            auto *pRef = reinterpret_cast<uint32_t *>(fgb + kFgOffPowerRef);
            if (force) {
                *pRef = 0U;
            } else if (*pRef > 0U) {
                --(*pRef);
            }
            *reinterpret_cast<uint32_t *>(fgb + kNodeOffCurPwr) = 0U;
            __atomic_fetch_add(&gFgD3BlockHits, 1U, __ATOMIC_RELAXED);
            return kIOReturnSuccess;
        }
    }
    return FunctionCast(wrapFgSetPowerState, gOrgFgSetPowerState)(fg, state, force);
}

static IOReturn wrapWidgetSetPowerState(void *self, uint32_t state, bool force) {
    if (self && !gAllowIdispD3) {
        auto *wb = reinterpret_cast<uint8_t *>(self);
        auto *fgObj = *reinterpret_cast<OSObject * const *>(wb + kWgOffFuncGrp);
        if (fgObj && fgObj->metaCast("AppleHDAFunctionGroup") && isIntelIdispVendor(readFgVendorId(fgObj))) {
            *reinterpret_cast<uint32_t *>(wb + kNodeOffSuppPwr) &= 0x01U;
            if (state != 0U) {
                *reinterpret_cast<uint32_t *>(wb + kNodeOffCurPwr) = 0U;
                __atomic_fetch_add(&gWgD3BlockHits, 1U, __ATOMIC_RELAXED);
                return kIOReturnSuccess;
            }
        }
    }
    return FunctionCast(wrapWidgetSetPowerState, gOrgWidgetSetPowerState)(self, state, force);
}

// Base AppleHDAWidget leaves fSupportedSampleSizeRatesMask (+0x64) = 0 and fDipLayoutType (+0x154) = 4.
// Subclasses like AppleHDAWidget_80862807 set +0x64 = 0xFFFFFFFF BEFORE super::initForNodeID (otherwise
// 0x36907 zeroes fSupportedSampleSizeRates +0x28!) and +0x154 = 3 (Intel DP Audio InfoFrame DIP layout).
static IOReturn wrapWidgetInitForNodeID(void *self, uint16_t nid, OSObject *parentFg, OSObject *codec) {
    const bool isIntelDisp = (self && parentFg && isIntelIdispVendor(readFgVendorId(parentFg)));
    if (isIntelDisp) {
        *reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(self) + kWgOffRateMask) = 0xFFFFFFFFU;
    }
    const IOReturn kr = FunctionCast(wrapWidgetInitForNodeID, gOrgWidgetInitForNodeID)(self, nid, parentFg, codec);
    if (isIntelDisp && kr == kIOReturnSuccess) {
        auto *wb = reinterpret_cast<uint8_t *>(self);
        *reinterpret_cast<uint32_t *>(wb + kWgOffDipType) = 3U;
        if (!gAllowIdispD3) {
            *reinterpret_cast<uint32_t *>(wb + kNodeOffSuppPwr) &= 0x01U;
        }
        __atomic_fetch_add(&gWidgetFixCount, 1U, __ATOMIC_RELAXED);
        auto **wVt = *reinterpret_cast<void ***>(self);
        using TypeFn = uint32_t (*)(void *);
        const uint32_t wtype = reinterpret_cast<TypeFn>(wVt[kWgVtType / 8])(self);
        if (wtype == 0U) {
            gLastConvRates = *reinterpret_cast<const uint32_t *>(wb + kWgOffRateCaps);
            gLastConvFmts  = *reinterpret_cast<const uint32_t *>(wb + kWgOffFmtCaps);
        }
        gLastDipType = *reinterpret_cast<const uint32_t *>(wb + kWgOffDipType);
    }
    return kr;
}

static bool wrapPathMapCanBeConstructedByDiscovery(void *fg) {
    const uint32_t ven = readFgVendorId(fg);
    if (isIntelIdispVendor(ven)) {
        __atomic_fetch_add(&gCanDiscoverHits, 1U, __ATOMIC_RELAXED);
        return true;
    }
    return false;
}

static OSArray *makeSinglePinConvPathSet(uint16_t pinNid, uint16_t convNid) {
    auto pathSet = OSArray::withCapacity(1);
    auto engine  = OSArray::withCapacity(1);
    auto path    = OSArray::withCapacity(2);
    auto pinDict = OSDictionary::withCapacity(1);
    auto cvDict  = OSDictionary::withCapacity(1);
    auto pinNum  = OSNumber::withNumber(static_cast<unsigned long long>(pinNid), 32);
    auto cvNum   = OSNumber::withNumber(static_cast<unsigned long long>(convNid), 32);

    bool ok = pathSet && engine && path && pinDict && cvDict && pinNum && cvNum;
    if (ok) ok = pinDict->setObject("NodeID", pinNum);
    if (ok) ok = cvDict->setObject("NodeID", cvNum);
    if (ok) ok = path->setObject(pinDict);
    if (ok) ok = path->setObject(cvDict);
    if (ok) ok = engine->setObject(path);
    if (ok) ok = pathSet->setObject(engine);

    if (pinNum)  pinNum->release();
    if (cvNum)   cvNum->release();
    if (pinDict) pinDict->release();
    if (cvDict)  cvDict->release();
    if (path)    path->release();
    if (engine)  engine->release();

    if (!ok) {
        if (pathSet) pathSet->release();
        return nullptr;
    }
    return pathSet;
}

static IOReturn wrapConstructPathMapByDiscovery(void *fg, OSArray **outPathMap) {
    const uint32_t ven = readFgVendorId(fg);
    if (!isIntelIdispVendor(ven)) {
        if (gOrgConstructPathMapByDiscovery) {
            return FunctionCast(wrapConstructPathMapByDiscovery, gOrgConstructPathMapByDiscovery)(fg, outPathMap);
        }
        return kIOReturnUnsupported;
    }

    if (!fg || !outPathMap) return kIOReturnBadArgument;
    __atomic_fetch_add(&gConstructHits, 1U, __ATOMIC_RELAXED);

    auto **fgVt = *reinterpret_cast<void ***>(fg);
    using GetCountFn   = uint32_t (*)(void *);
    using GetWidgetFn  = void *(*)(void *, uint32_t);
    using LogPathMapFn = void (*)(void *, OSArray *);
    using NodeIdFn     = uint16_t (*)(void *);
    using TypeFn       = uint32_t (*)(void *);
    using BoolFn       = bool (*)(void *);
    using ConnCntFn    = uint32_t (*)(void *);
    using ConnAtFn     = uint16_t (*)(void *, uint32_t);

    const auto getWidgetCount = reinterpret_cast<GetCountFn>(fgVt[kFgVtWidgetCount / 8]);
    const auto getWidgetAtIdx = reinterpret_cast<GetWidgetFn>(fgVt[kFgVtWidgetAtIdx / 8]);
    const auto logPathMap     = reinterpret_cast<LogPathMapFn>(fgVt[kFgVtLogPathMap / 8]);

    uint16_t convNids[24] {};
    uint32_t nConvs = 0;
    void    *pinWidgets[24] {};
    uint16_t pinNids[24] {};
    uint16_t pinFirstConn[24][8] {};
    uint8_t  pinConnCnt[24] {};
    uint32_t nPins = 0;

    const uint32_t wCount = getWidgetCount(fg);
    for (uint32_t i = 0; i < wCount && i < 64U; ++i) {
        void *w = getWidgetAtIdx(fg, i);
        if (!w) continue;
        auto **wVt = *reinterpret_cast<void ***>(w);
        const uint16_t nid  = reinterpret_cast<NodeIdFn>(wVt[kWgVtNodeID / 8])(w);
        const uint32_t type = reinterpret_cast<TypeFn>(wVt[kWgVtType / 8])(w);

        if (type == 0U && nConvs < 24U) {
            convNids[nConvs++] = nid;
        } else if (type == 4U && nPins < 24U) {
            const bool outCap = reinterpret_cast<BoolFn>(wVt[kWgVtOutCapable / 8])(w);
            if (outCap) {
                pinWidgets[nPins] = w;
                pinNids[nPins] = nid;
                const uint32_t cc = reinterpret_cast<ConnCntFn>(wVt[kWgVtConnCount / 8])(w);
                uint8_t saved = 0;
                for (uint32_t j = 0; j < cc && saved < 8U; ++j) {
                    const uint16_t cn = reinterpret_cast<ConnAtFn>(wVt[kWgVtConnAtIdx / 8])(w, j);
                    if (cn != 0) pinFirstConn[nPins][saved++] = cn;
                }
                pinConnCnt[nPins] = saved;
                ++nPins;
            }
        }
    }

    if (nConvs == 0 || nPins == 0) {
        IOLog("MBE23-iDisp: constructPathMapByDiscovery failed (ven=0x%08x convs=%u pins=%u)\n", ven, nConvs, nPins);
        return kIOReturnNotFound;
    }

    // Intel ADL-P iDisp (0x8086:0x281c) returns connList=[0,0,0,0] for any Pin whose
    // monitor is unplugged at boot. AppleHDAWidget caches that zero array at +0xF0, causing
    // AppleHDAWidget::setConnectionSelectNodeID() -> indexForConnectionListNodeID() to fail
    // on later hotplug and abort Pin OutEn (pctl stays 0x00 -> silent output!).
    // Repair any all-zero Pin fConnectionList (+0xF0) with the real AFG Converter list.
    for (uint32_t p = 0; p < nPins; ++p) {
        if (pinConnCnt[p] != 0 || !pinWidgets[p]) continue;
        auto *wb = reinterpret_cast<uint8_t *>(pinWidgets[p]);
        auto *connArr = *reinterpret_cast<OSArray **>(wb + kWgOffConnList);
        if (!connArr) {
            connArr = OSArray::withCapacity(nConvs);
            *reinterpret_cast<OSArray **>(wb + kWgOffConnList) = connArr;
        }
        if (connArr) {
            connArr->flushCollection();
            uint8_t saved = 0;
            for (uint32_t c = 0; c < nConvs; ++c) {
                if (auto *num = OSNumber::withNumber(static_cast<unsigned long long>(convNids[c]), 32)) {
                    connArr->setObject(num);
                    num->release();
                    if (saved < 8U) pinFirstConn[p][saved++] = convNids[c];
                }
            }
            pinConnCnt[p] = saved;
            wb[kWgOffHasConnList] |= 0x01U;
            __atomic_fetch_add(&gConnListFixCount, 1U, __ATOMIC_RELAXED);
        }
    }

    auto *top = OSArray::withCapacity(nPins);
    if (!top) return kIOReturnNoMemory;

    uint32_t convUsedMask = 0;
    uint32_t built = 0;
    gBuiltVendor = ven;

    for (uint32_t p = 0; p < nPins; ++p) {
        uint16_t chosenConv = 0;

        // 1. Prefer an unused Converter present in this Pin's hardware connection list
        for (uint8_t j = 0; j < pinConnCnt[p] && !chosenConv; ++j) {
            const uint16_t cand = pinFirstConn[p][j];
            for (uint32_t c = 0; c < nConvs; ++c) {
                if (convNids[c] == cand && (convUsedMask & (1U << c)) == 0) {
                    chosenConv = cand;
                    convUsedMask |= (1U << c);
                    break;
                }
            }
        }
        // 2. If all connected Converters were already used (more Pins than Converters), round-robin connected list
        if (!chosenConv && pinConnCnt[p] > 0) {
            chosenConv = pinFirstConn[p][p % pinConnCnt[p]];
        }
        // 3. Fallback: round-robin global Converter list
        if (!chosenConv) {
            chosenConv = convNids[p % nConvs];
        }

        if (auto *ps = makeSinglePinConvPathSet(pinNids[p], chosenConv)) {
            if (top->setObject(ps)) {
                gBuiltPinNids[built] = pinNids[p];
                gBuiltConvNids[built] = chosenConv;
                ++built;
            }
            ps->release();
        }
    }

    gBuiltPathCount = built;
    if (built == 0) {
        top->release();
        return kIOReturnNoMemory;
    }

    *outPathMap = top;
    logPathMap(fg, top);
    IOLog("MBE23-iDisp: built dynamic PathMap for 0x%08x (%u pins, %u convs, %u paths)\n",
          ven, nPins, nConvs, built);
    return kIOReturnSuccess;
}

static IOReturn wrapCreateAudioOutputEngineDP(void *self, OSArray *pathSet, int idx, void *headAssoc) {
    __atomic_fetch_add(&gCreateDpHits, 1U, __ATOMIC_RELAXED);
    const IOReturn kr = FunctionCast(wrapCreateAudioOutputEngineDP, gOrgCreateAudioOutputEngineDP)(self, pathSet, idx, headAssoc);
    gCreateDpKr = static_cast<uint32_t>(kr);
    return kr;
}

static bool wrapActivateAudioEngines(void *self) {
    __atomic_fetch_add(&gActEngHits, 1U, __ATOMIC_RELAXED);
    const bool ok = FunctionCast(wrapActivateAudioEngines, gOrgActivateAudioEngines)(self);
    gActEngRet = ok ? 1U : 0U;
    return ok;
}

static IOReturn wrapHandleValidEDIDAction(void *self, void *headAssoc) {
    if (!self) return kIOReturnBadArgument;
    auto *base = reinterpret_cast<uint8_t *>(self);
    void *fCodec = *reinterpret_cast<void * const *>(base + kHdmiDrvOffCodec);
    if (!fCodec) {
        __atomic_fetch_add(&gNullCodecGuardHits, 1U, __ATOMIC_RELAXED);
        IOLog("MBE23-iDisp: guarded handleValidEDIDAction with NULL fCodec\n");
        return kIOReturnNotReady;
    }
    __atomic_fetch_add(&gValidEdidHits, 1U, __ATOMIC_RELAXED);

    // Synchronous short-cooldown guard: if Address 2 just timed out within the last 5s,
    // fail in 0 ms without sending another 1.0s verb or inverting any lock order.
    if (isAddr2InDeadCooldown()) {
        __atomic_fetch_add(&gDeadCodecGuardHits, 1U, __ATOMIC_RELAXED);
        return kIOReturnSuccess;
    }

    // Unlock NID 0x02 (single fast-fail verb check if codec ever becomes unresponsive);
    // when healthy (WhateverXe AB2r23 keeps 0x48414 bit 31 enabled), this takes <1 ms.
    if (!unlockIntelIdispAllPins()) {
        __atomic_fetch_add(&gDeadCodecGuardHits, 1U, __ATOMIC_RELAXED);
        return kIOReturnSuccess;
    }

    auto *pCurPwr  = reinterpret_cast<uint32_t *>(base + kHdmiDrvOffCurPwr);
    auto *pPendPwr = reinterpret_cast<uint32_t *>(base + kHdmiDrvOffPendPwr);
    const uint32_t a8Before = *pCurPwr;
    const uint32_t acBefore = *pPendPwr;
    IOReturn wakeKr = kIOReturnSuccess;

    // AppleHDAHDMI_DPDriver starts with IOAudioPowerState=0 while IOPM CurrentPowerState=1;
    // its internal changePowerStateTo(1) is a no-op, leaving a8/ac == 0 so handleValidEDIDAction
    // silently skips handleValidEDID(). Wake it via official setPowerStateToActive() (+0xA48).
    if (a8Before == 0 || acBefore == 0) {
        using SetActiveFn = IOReturn (*)(void *);
        auto **vt = *reinterpret_cast<void ***>(self);
        wakeKr = reinterpret_cast<SetActiveFn>(vt[kHdmiDrvVtSetAct / 8])(self);
        if (wakeKr == kIOReturnSuccess) {
            if (*pPendPwr == 0) *pPendPwr = 2U;
            if (*pCurPwr == 0)  *pCurPwr  = 2U;
        }
    }

    const uint32_t a8After = *pCurPwr;
    const uint32_t acAfter = *pPendPwr;

    if (headAssoc) {
        const auto *hb = reinterpret_cast<const uint8_t *>(headAssoc);
        gEdidSadCnt  = *reinterpret_cast<const int32_t *>(hb + kHeadOffSadCount);
        gEdidFlags   = *reinterpret_cast<const uint32_t *>(hb + kHeadOffEdidFlags);
        gEdidSigType = *reinterpret_cast<const uint32_t *>(hb + kHeadOffAvSigType);
        gEdidPinNid  = hb[kHeadOffPinNid];
        gEdidAfgNid  = hb[kHeadOffAfgNid];
        gEdidAddr    = hb[kHeadOffCodecAddr];
        gEdidHadEng  = (*reinterpret_cast<void * const *>(hb + kHeadOffEngine) != nullptr) ? 1U : 0U;
    }

    const IOReturn kr = FunctionCast(wrapHandleValidEDIDAction, gOrgHandleValidEDIDAction)(self, headAssoc);

    // Ensure the active DP Pin has OutEn (0x40) enabled and output amp unmuted
    // after hotplug / port swap (belt-and-suspenders alongside repaired fConnectionList).
    if (kr == kIOReturnSuccess && gEdidPinNid >= 0x04U && gEdidPinNid <= 0x1FU && !isAddr2InDeadCooldown()) {
        if (IOPCIDevice *pci = findHdefPciDevice()) {
            if (IOService *ctrl = findAppleHDAController(pci)) {
                if (IOService *codec = findCodecAtAddress(ctrl, 2U)) {
                    uint32_t pctl = 0, amp = 0, tmp = 0;
                    const uint16_t pin = static_cast<uint16_t>(gEdidPinNid);
                    if (execCodecVerb(codec, pin, 0xF07, 0x0000, pctl)) {
                        if ((pctl & 0x40U) == 0) {
                            execCodecVerb(codec, pin, 0x707, 0x0040, tmp);
                            execCodecVerb(codec, pin, 0x003, 0xB000, tmp);
                            __atomic_fetch_add(&gPinOutEnFixCount, 1U, __ATOMIC_RELAXED);
                        } else if (execCodecVerb(codec, pin, 0xB00, 0x8000, amp) && (amp & 0x80U) != 0) {
                            execCodecVerb(codec, pin, 0x003, 0xB000, tmp);
                            __atomic_fetch_add(&gPinOutEnFixCount, 1U, __ATOMIC_RELAXED);
                        }
                    }
                    codec->release();
                }
                ctrl->release();
            }
            pci->release();
        }
    }

    // Snapshot post-call AppleHDAHDMI_DPDriver internals to pinpoint exact exit step
    gEdidLayoutOk = (*reinterpret_cast<void * const *>(base + kHdmiDrvOffLayout) != nullptr) ? 1U : 0U;
    gEdidCfgOk    = (*reinterpret_cast<void * const *>(base + kHdmiDrvOffCfgDict) != nullptr) ? 1U : 0U;
    if (auto *pm = *reinterpret_cast<OSArray * const *>(base + kHdmiDrvOffPathMap)) {
        gEdidPmapCnt = pm->getCount();
    } else {
        gEdidPmapCnt = 0;
    }
    if (auto *ea = *reinterpret_cast<OSArray * const *>(base + kHdmiDrvOffEngArr)) {
        gEdidEngArrCnt = ea->getCount();
    } else {
        gEdidEngArrCnt = 0;
    }
    if (auto *ie = *reinterpret_cast<OSArray * const *>(base + kHdmiDrvOffAudioEn)) {
        gEdidIoEngCnt = ie->getCount();
    } else {
        gEdidIoEngCnt = 0;
    }
    if (void *fg = *reinterpret_cast<void * const *>(base + kHdmiDrvOffFuncGrp)) {
        auto **fgVt = *reinterpret_cast<void ***>(fg);
        using BoolFn = bool (*)(void *);
        using GetByNidFn = void *(*)(void *, uint16_t);
        gEdidHdmiCap = reinterpret_cast<BoolFn>(fgVt[kFgVtHdmiCap / 8])(fg) ? 1U : 0U;
        gEdidDpCap   = reinterpret_cast<BoolFn>(fgVt[kFgVtDpCap / 8])(fg) ? 1U : 0U;
        if (gEdidPinNid > 0) {
            if (void *pw = reinterpret_cast<GetByNidFn>(fgVt[kFgVtWidgetByNid / 8])(fg, static_cast<uint16_t>(gEdidPinNid))) {
                const auto *pb = reinterpret_cast<const uint8_t *>(pw);
                gEdidPinSense = *reinterpret_cast<const uint32_t *>(pb + kWgOffPinSense);
                gEdidDevLen   = *reinterpret_cast<const uint32_t *>(pb + kWgOffDevListLen);
                gEdidDevSel   = *reinterpret_cast<const uint32_t *>(pb + kWgOffDevSelect);
            }
        }
    }

    gEdidA8Before = a8Before;
    gEdidA8After  = a8After;
    gEdidAcBefore = acBefore;
    gEdidAcAfter  = acAfter;
    gEdidWakeKr   = static_cast<uint32_t>(wakeKr);
    gEdidRetKr    = static_cast<uint32_t>(kr);
    return kr;
}

// --- AppleHDAController hook wrappers ---

static uint32_t wrapProbeAudioLink(void *ctrl) {
    __atomic_fetch_add(&gProbeHookHits, 1U, __ATOMIC_RELAXED);
    if (!gReadOnly) {
        if (IOPCIDevice *pci = findHdefPciDevice()) {
            const uint16_t cmd = pci->configRead16(0x04);
            if ((cmd & 0x02U) != 0 && readPmState(pci) == 0) {
                if (IOMemoryMap *m = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0)) {
                    const uint16_t st0 = rd16(static_cast<uintptr_t>(m->getVirtualAddress()),
                                              static_cast<uint32_t>(m->getLength()), kHdaStatestsOff);
                    m->release();
                    if ((st0 & 0x04U) == 0) {
                        const uint16_t st1 = cycleIdispLinkAndReadStatests(pci);
                        IOLog("MBE23-iDisp: probeAudioLink pre-cycle STATESTS 0x%04x -> 0x%04x\n", st0, st1);
                    }
                }
            }
            pci->release();
        }
    }
    return FunctionCast(wrapProbeAudioLink, gOrgProbeAudioLink)(ctrl);
}

static uint8_t wrapFindValidDisplayCodec(void *ctrl) {
    const int32_t injected = __atomic_exchange_n(&gInjectDisplayMask, 0, __ATOMIC_ACQ_REL);
    if (injected > 0 && injected <= 0x7F) {
        IOLog("MBE23-iDisp: findValidDisplayCodec returning injected mask=0x%02x\n", injected);
        return static_cast<uint8_t>(injected);
    }
    return FunctionCast(wrapFindValidDisplayCodec, gOrgFindValidDisplayCodec)(ctrl);
}

static IOReturn runProbeDisplayCodecAction(OSObject *owner, void *, void *, void *, void *) {
    if (!owner || !gProbeAndInitDisplayCodecAddr) return kIOReturnNotReady;
    using ProbeFn = void (*)(void *);
    reinterpret_cast<ProbeFn>(gProbeAndInitDisplayCodecAddr)(owner);
    return kIOReturnSuccess;
}

static bool tryAttachDisplayCodec(IOPCIDevice *pci, OSArray *lines) {
    if (!pci || gReadOnly) return false;
    IOService *ctrl = findAppleHDAController(pci);
    if (!ctrl) {
        if (lines) appendLine(lines, "ATTACH: AppleHDAController not found");
        return false;
    }

    if (hasCodecAtAddress(ctrl, 2U)) {
        if (lines) appendLine(lines, "ATTACH: Address 2 codec already present");
        ctrl->release();
        return true;
    }

    uint8_t corbCtl = 0xFFU, rirbCtl = 0xFFU;
    const bool corbAwake = ensureControllerAwake(pci, ctrl, &corbCtl, &rirbCtl);
    if (!corbAwake) {
        if (lines) appendLine(lines, "ATTACH: controller CORB not awake (CORBCTL=0x%02x RIRBCTL=0x%02x pm=%lu)",
                              corbCtl, rirbCtl, ctrl->getPowerState());
        ctrl->release();
        return false;
    }

    uint32_t lctl = 0;
    const uint16_t st = cycleIdispLinkAndReadStatests(pci, &lctl);
    if ((st & 0x04U) == 0) {
        if (lines) appendLine(lines, "ATTACH: iDisp SDI2 not ready yet (LCTL=0x%08x STATESTS=0x%04x)", lctl, st);
        ctrl->release();
        return false;
    }

    if (!gProbeAndInitDisplayCodecAddr || (gHookMask & 0x0CU) != 0x0CU) {
        if (lines) appendLine(lines, "ATTACH: hooks incomplete (mask=0x%x sym=0x%llx)", gHookMask, gProbeAndInitDisplayCodecAddr);
        ctrl->release();
        return false;
    }

    IOWorkLoop *wl = ctrl->getWorkLoop();
    if (!wl) {
        if (lines) appendLine(lines, "ATTACH: AppleHDAController workLoop is null");
        ctrl->release();
        return false;
    }

    __atomic_store_n(&gInjectDisplayMask, 0x04, __ATOMIC_RELEASE);
    const IOReturn kr = wl->runAction(runProbeDisplayCodecAction, ctrl, nullptr, nullptr, nullptr);
    __atomic_store_n(&gInjectDisplayMask, 0, __ATOMIC_RELEASE);
    __atomic_fetch_add(&gLateAttachCount, 1U, __ATOMIC_RELAXED);
    IOSleep(250);

    const bool attached = hasCodecAtAddress(ctrl, 2U);
    if (attached) {
        clearAddr2DeadCooldown();
    }
    if (lines) {
        appendLine(lines, "ATTACH: STATESTS=0x%04x corb=0x%02x pm=%lu runAction=0x%x addr2=%u",
                   st, corbCtl, ctrl->getPowerState(), kr, attached ? 1U : 0U);
    }
    IOLog("MBE23-iDisp: late attach result kr=0x%x addr2=%u\n", kr, attached ? 1U : 0U);
    ctrl->release();
    return attached;
}

// --- Real HDA Verb Topology Dump for Address 2 (0x8086:0x281c) ---

static void dumpAddress2CodecVerbs(IOPCIDevice *pci, OSArray *outLines) {
    IOService *ctrl = findAppleHDAController(pci);
    if (!ctrl) {
        if (outLines) appendLine(outLines, "DUMP: AppleHDAController not found");
        return;
    }
    ensureControllerAwake(pci, ctrl);
    IOService *codec = findCodecAtAddress(ctrl, 2U);
    ctrl->release();
    if (!codec) {
        if (outLines) appendLine(outLines, "DUMP: Address 2 codec not found");
        return;
    }

    auto dump = OSArray::withCapacity(48);
    if (!dump) {
        codec->release();
        return;
    }

    uint32_t ven = 0, rev = 0, rootSub = 0, afgSub = 0;
    execCodecVerb(codec, 0x00, 0xF00, 0x00, ven);
    execCodecVerb(codec, 0x00, 0xF00, 0x02, rev);
    execCodecVerb(codec, 0x00, 0xF00, 0x04, rootSub);
    execCodecVerb(codec, 0x01, 0xF00, 0x04, afgSub);

    const uint16_t startNid = static_cast<uint16_t>((afgSub >> 16) & 0xFFU);
    const uint16_t nodeCnt  = static_cast<uint16_t>(afgSub & 0xFFU);
    appendLine(dump, "Codec2 ven=0x%08x rev=0x%08x rootSub=0x%08x afgStart=0x%02x cnt=%u",
               ven, rev, rootSub, startNid, nodeCnt);

    for (uint16_t i = 0; i < nodeCnt && i < 32U; ++i) {
        const uint16_t nid = static_cast<uint16_t>(startNid + i);
        uint32_t wcaps = 0;
        if (!execCodecVerb(codec, nid, 0xF00, 0x09, wcaps)) continue;
        const uint32_t wtype = (wcaps >> 20) & 0xFU;

        if (wtype == 4U) {
            uint32_t clen = 0, conn0 = 0, conn1 = 0, defCfg = 0, ps = 0, pctl = 0;
            execCodecVerb(codec, nid, 0xF00, 0x0E, clen);
            execCodecVerb(codec, nid, 0xF02, 0x00, conn0);
            if ((clen & 0x7FU) > 4U) execCodecVerb(codec, nid, 0xF02, 0x04, conn1);
            execCodecVerb(codec, nid, 0xF1C, 0x00, defCfg);
            execCodecVerb(codec, nid, 0xF09, 0x00, ps);
            execCodecVerb(codec, nid, 0xF07, 0x00, pctl);
            appendLine(dump, "PIN  0x%02x: wcaps=0x%08x conn(n=%u)=0x%08x/0x%08x def=0x%08x pctl=0x%02x sense=0x%08x(PD=%u,ELDV=%u)",
                       nid, wcaps, clen & 0x7FU, conn0, conn1, defCfg, pctl & 0xFFU,
                       ps, (ps >> 31) & 1U, (ps >> 30) & 1U);
        } else if (wtype == 0U) {
            uint32_t convFmt = 0, convCh = 0;
            execCodecVerb(codec, nid, 0xA00, 0x00, convFmt);
            execCodecVerb(codec, nid, 0xF06, 0x00, convCh);
            appendLine(dump, "CONV 0x%02x: wcaps=0x%08x fmt=0x%04x streamCh=0x%02x",
                       nid, wcaps, convFmt & 0xFFFFU, convCh & 0xFFU);
        } else {
            appendLine(dump, "NODE 0x%02x: type=%u wcaps=0x%08x", nid, wtype, wcaps);
        }
    }

    publishRootArray("MBE2023iDispCodecDump", dump);
    if (outLines) {
        const unsigned int n = dump->getCount();
        for (unsigned int k = 0; k < n; ++k) {
            if (auto s = OSDynamicCast(OSString, dump->getObject(k))) {
                outLines->setObject(s);
            }
        }
    }
    dump->release();
    codec->release();
}

static void inspectControllerChildren(IOPCIDevice *pci, OSArray *lines) {
    IOService *ctrl = findAppleHDAController(pci);
    if (!ctrl) return;

    uint32_t statusMask = 0xFFFFFFFFU;
    if (auto n = OSDynamicCast(OSNumber, ctrl->getProperty("status-mask"))) {
        statusMask = n->unsigned32BitValue();
    }
    uint32_t codecMask = 0;
    uint32_t codecCount = 0;
    if (auto citer = ctrl->getChildIterator(gIOServicePlane)) {
        while (auto cobj = citer->getNextObject()) {
            if (auto cdev = OSDynamicCast(IOService, cobj)) {
                if (!cdev->isInactive() && cdev->metaCast("IOHDACodecDevice")) {
                    ++codecCount;
                    uint32_t addr = 0xFFU, ven = 0;
                    if (auto a = OSDynamicCast(OSNumber, cdev->getProperty("IOHDACodecAddress"))) {
                        addr = a->unsigned32BitValue();
                    }
                    if (auto v = OSDynamicCast(OSNumber, cdev->getProperty("IOHDACodecVendorID"))) {
                        ven = v->unsigned32BitValue();
                    }
                    if (addr < 16U) codecMask |= (1U << addr);
                    appendLine(lines, "Codec child: addr=%u vendor=0x%08x", addr, ven);
                }
            }
        }
        citer->release();
    }
    appendLine(lines, "AppleHDAController: status-mask=0x%04x codecs=%u mask=0x%04x pm=%lu",
               statusMask, codecCount, codecMask, ctrl->getPowerState());
    ctrl->release();
}

static void dumpLiveEngineState(OSArray *lines) {
    IOService *drv = findHdmiDpDriver();
    if (!drv) {
        appendLine(lines, "ENGINE: AppleHDAHDMI_DPDriver not found");
        return;
    }
    const auto *db = reinterpret_cast<const uint8_t *>(drv);
    const uint32_t a8 = *reinterpret_cast<const uint32_t *>(db + kHdmiDrvOffCurPwr);
    const uint32_t ac = *reinterpret_cast<const uint32_t *>(db + kHdmiDrvOffPendPwr);
    auto *ea = *reinterpret_cast<OSArray * const *>(db + kHdmiDrvOffEngArr);
    auto *ie = *reinterpret_cast<OSArray * const *>(db + kHdmiDrvOffAudioEn);
    auto *pm = *reinterpret_cast<OSArray * const *>(db + kHdmiDrvOffPathMap);
    void *fg = *reinterpret_cast<void * const *>(db + kHdmiDrvOffFuncGrp);
    appendLine(lines, "DRV: a8=%u ac=%u pmap=%u engArr=%u ioEng=%u fg=%u",
               a8, ac, pm ? pm->getCount() : 0U, ea ? ea->getCount() : 0U,
               ie ? ie->getCount() : 0U, fg ? 1U : 0U);

    if (ea) {
        const unsigned int n = ea->getCount();
        for (unsigned int i = 0; i < n && i < 8U; ++i) {
            OSObject *eobj = ea->getObject(i);
            if (!eobj) continue;
            const auto *eb = reinterpret_cast<const uint8_t *>(eobj);
            const char *cls = eobj->getMetaClass() ? eobj->getMetaClass()->getClassName() : "?";
            void *hs = *reinterpret_cast<void * const *>(eb + kEngOffHdaStream);
            void *as = *reinterpret_cast<void * const *>(eb + kEngOffAudioStream);
            auto *ps = *reinterpret_cast<OSArray * const *>(eb + kEngOffPathSets);
            const uint32_t sel = *reinterpret_cast<const uint32_t *>(eb + kEngOffSelPathIdx);
            const uint32_t sr  = *reinterpret_cast<const uint32_t *>(eb + kEngOffSampleRate);
            void *hd = *reinterpret_cast<void * const *>(eb + kEngOffHeadData);
            appendLine(lines, "ENG[%u] %s: hdaStr=%u audStr=%u ps=%u sel=%u sr=%u hd=%u",
                       i, cls, hs ? 1U : 0U, as ? 1U : 0U,
                       ps ? ps->getCount() : 0U, sel, sr, hd ? 1U : 0U);
        }
    }

    if (fg) {
        auto **fgVt = *reinterpret_cast<void ***>(fg);
        using GetCountFn  = uint32_t (*)(void *);
        using GetWidgetFn = void *(*)(void *, uint32_t);
        using NodeIdFn    = uint16_t (*)(void *);
        using TypeFn      = uint32_t (*)(void *);
        const uint32_t wc = reinterpret_cast<GetCountFn>(fgVt[kFgVtWidgetCount / 8])(fg);
        appendLine(lines, "FG ven=0x%08x rateMask=0x%08x widgets=%u",
                   readFgVendorId(fg),
                   *reinterpret_cast<const uint32_t *>(reinterpret_cast<const uint8_t *>(fg) + kFgOffRateMask),
                   wc);
        for (uint32_t i = 0; i < wc && i < 24U; ++i) {
            void *w = reinterpret_cast<GetWidgetFn>(fgVt[kFgVtWidgetAtIdx / 8])(fg, i);
            if (!w) continue;
            auto **wVt = *reinterpret_cast<void ***>(w);
            const uint16_t nid = reinterpret_cast<NodeIdFn>(wVt[kWgVtNodeID / 8])(w);
            const uint32_t typ = reinterpret_cast<TypeFn>(wVt[kWgVtType / 8])(w);
            const auto *wb = reinterpret_cast<const uint8_t *>(w);
            appendLine(lines, "W 0x%02x t=%u: rate=0x%08x fmt=0x%08x msk=0x%08x dip=%u ps=0x%08x",
                       nid, typ,
                       *reinterpret_cast<const uint32_t *>(wb + kWgOffRateCaps),
                       *reinterpret_cast<const uint32_t *>(wb + kWgOffFmtCaps),
                       *reinterpret_cast<const uint32_t *>(wb + kWgOffRateMask),
                       *reinterpret_cast<const uint32_t *>(wb + kWgOffDipType),
                       *reinterpret_cast<const uint32_t *>(wb + kWgOffPinSense));
        }
    }
    drv->release();
}

static IOReturn runRetryActivateAction(OSObject *owner, void *arg0, void *, void *, void *) {
    if (!owner || !arg0) return kIOReturnBadArgument;
    auto *outOk = reinterpret_cast<uint32_t *>(arg0);
    auto **vt = *reinterpret_cast<void ***>(owner);
    using SetActiveFn = IOReturn (*)(void *);
    using ActEngFn    = bool (*)(void *);
    reinterpret_cast<SetActiveFn>(vt[kHdmiDrvVtSetAct / 8])(owner);
    const bool ok = reinterpret_cast<ActEngFn>(vt[kHdmiDrvVtActEngs / 8])(owner);
    *outOk = ok ? 1U : 0U;
    return kIOReturnSuccess;
}

static void retryActivateLive(IOPCIDevice *pci, OSArray *lines) {
    if (IOService *ctrl = findAppleHDAController(pci)) {
        ensureControllerAwake(pci, ctrl);
        ctrl->release();
    }
    IOService *drv = findHdmiDpDriver();
    if (!drv) {
        appendLine(lines, "RETRY: AppleHDAHDMI_DPDriver not found");
        return;
    }
    IOWorkLoop *wl = drv->getWorkLoop();
    if (!wl) {
        appendLine(lines, "RETRY: workLoop is null");
        drv->release();
        return;
    }
    uint32_t ok = 0;
    const IOReturn kr = wl->runAction(runRetryActivateAction, drv, &ok, nullptr, nullptr);
    const auto *db = reinterpret_cast<const uint8_t *>(drv);
    auto *ea = *reinterpret_cast<OSArray * const *>(db + kHdmiDrvOffEngArr);
    auto *ie = *reinterpret_cast<OSArray * const *>(db + kHdmiDrvOffAudioEn);
    appendLine(lines, "RETRY: kr=0x%x actOk=%u engArr=%u ioEng=%u",
               kr, ok, ea ? ea->getCount() : 0U, ie ? ie->getCount() : 0U);
    drv->release();
}

static void patchWidgetLive(uint32_t off, uint32_t val, OSArray *lines) {
    // off = (dipType << 16) | nid, val = rateCaps (0xFFFFFFFF to keep current)
    const uint16_t nid = static_cast<uint16_t>(off & 0xFFU);
    const uint32_t dip = (off >> 16) & 0xFFU;
    IOService *drv = findHdmiDpDriver();
    if (!drv) {
        appendLine(lines, "PATCH_WIDGET: AppleHDAHDMI_DPDriver not found");
        return;
    }
    void *fg = *reinterpret_cast<void * const *>(reinterpret_cast<const uint8_t *>(drv) + kHdmiDrvOffFuncGrp);
    if (!fg) {
        appendLine(lines, "PATCH_WIDGET: fFunctionGroup is null");
        drv->release();
        return;
    }
    auto **fgVt = *reinterpret_cast<void ***>(fg);
    using GetByNidFn = void *(*)(void *, uint16_t);
    void *w = reinterpret_cast<GetByNidFn>(fgVt[kFgVtWidgetByNid / 8])(fg, nid);
    if (!w) {
        appendLine(lines, "PATCH_WIDGET: widget 0x%02x not found", nid);
        drv->release();
        return;
    }
    auto *wb = reinterpret_cast<uint8_t *>(w);
    *reinterpret_cast<uint32_t *>(wb + kWgOffRateMask) = 0xFFFFFFFFU;
    if (val != 0xFFFFFFFFU) {
        *reinterpret_cast<uint32_t *>(wb + kWgOffRateCaps) = val;
    }
    if (dip != 0U) {
        *reinterpret_cast<uint32_t *>(wb + kWgOffDipType) = dip;
    }
    appendLine(lines, "PATCH_WIDGET 0x%02x: rate=0x%08x fmt=0x%08x msk=0x%08x dip=%u",
               nid,
               *reinterpret_cast<const uint32_t *>(wb + kWgOffRateCaps),
               *reinterpret_cast<const uint32_t *>(wb + kWgOffFmtCaps),
               *reinterpret_cast<const uint32_t *>(wb + kWgOffRateMask),
               *reinterpret_cast<const uint32_t *>(wb + kWgOffDipType));
    drv->release();
}

static bool serializeIdispLive(void *, void *, OSSerialize *serializer) {
    if (!serializer) return false;
    char buf[320];
    snprintf(buf, sizeof(buf),
             "v1.8.4 hooks=0x%x edid=%u null=%u dead=%u fgBlk=%u wgBlk=%u vHits=%u vSkip=%u connFix=%u outFix=%u autoHP=%u createDP=%u actEng=%u(%u)",
             __atomic_load_n(&gHookMask, __ATOMIC_RELAXED),
             __atomic_load_n(&gValidEdidHits, __ATOMIC_RELAXED),
             __atomic_load_n(&gNullCodecGuardHits, __ATOMIC_RELAXED),
             __atomic_load_n(&gDeadCodecGuardHits, __ATOMIC_RELAXED),
             __atomic_load_n(&gFgD3BlockHits, __ATOMIC_RELAXED),
             __atomic_load_n(&gWgD3BlockHits, __ATOMIC_RELAXED),
             __atomic_load_n(&gVendorUnlockHits, __ATOMIC_RELAXED),
             __atomic_load_n(&gVendorSkipHits, __ATOMIC_RELAXED),
             __atomic_load_n(&gConnListFixCount, __ATOMIC_RELAXED),
             __atomic_load_n(&gPinOutEnFixCount, __ATOMIC_RELAXED),
             __atomic_load_n(&gAutoHotplugHits, __ATOMIC_RELAXED),
             __atomic_load_n(&gCreateDpHits, __ATOMIC_RELAXED),
             __atomic_load_n(&gActEngHits, __ATOMIC_RELAXED),
             __atomic_load_n(&gActEngRet, __ATOMIC_RELAXED));
    auto *str = OSString::withCString(buf);
    if (!str) return false;
    const bool ok = str->serialize(serializer);
    str->release();
    return ok;
}

static void publishLiveSerializerOnce() {
    if (gLiveSerializerPublished) return;
    if (auto *root = IORegistryEntry::getRegistryRoot()) {
        if (auto *ser = OSSerializer::forTarget(nullptr, serializeIdispLive)) {
            root->setProperty("MBE2023iDispLive", ser);
            ser->release();
            gLiveSerializerPublished = true;
        }
    }
}

static void ensureCtlServiceRegistered() {
    publishLiveSerializerOnce();
    if (gCtlService) return;
    auto plat = IOService::getPlatform();
    if (!plat) return;
    auto svc = new MBE2023iDispCtl;
    if (!svc) return;
    if (svc->init()) {
        svc->setName("MBE2023iDispCtl");
        svc->setProperty("Version", "1.8.4");
        if (svc->attach(plat)) {
            svc->registerService();
            gCtlService = svc;
            IOLog("MBE23-iDisp: MBE2023iDispCtl registered for live commands\n");
            return;
        }
    }
    svc->release();
}

static void runFullProbe(IOPCIDevice *pci, OSArray *lines) {
    const uint16_t cmdNow = pci->configRead16(0x04);
    const uint8_t pmNow = readPmState(pci);
    const uint32_t pgctl = pci->configRead32(0x44);
    const uint32_t cgctl = pci->configRead32(0x48);
    appendLine(lines, "PCI 8086:51CC cmd=0x%04x PM=D%u PGCTL=0x%08x CGCTL=0x%08x ro=%u tries=%u",
               cmdNow, pmNow, pgctl, cgctl, gReadOnly ? 1U : 0U, gPollAttempts);
    appendLine(lines, "Hooks=0x%x probe=%u late=%u canDisc=%u built=%u edid=%u nullGuard=%u",
               gHookMask, gProbeHookHits, gLateAttachCount, gCanDiscoverHits,
               gConstructHits, gValidEdidHits, gNullCodecGuardHits);
    appendLine(lines, "D3Guard: allowD3=%u fgBlk=%u wgBlk=%u deadGuard=%u vSkip=%u autoHotplug=%u",
               gAllowIdispD3 ? 1U : 0U, gFgD3BlockHits, gWgD3BlockHits,
               gDeadCodecGuardHits, gVendorSkipHits, gAutoHotplugHits);
    appendLine(lines, "VendorUnlock: hits=%u nid02=0x%08x->0x%08x afgSub=0x%08x",
               gVendorUnlockHits, gVendorBefore, gVendorAfter, gAfgSubAfter);
    appendLine(lines, "WidgetFix: cnt=%u connFix=%u outFix=%u convRates=0x%08x convFmts=0x%08x dip=%u",
               gWidgetFixCount, gConnListFixCount, gPinOutEnFixCount, gLastConvRates, gLastConvFmts, gLastDipType);
    if (gValidEdidHits > 0) {
        appendLine(lines, "EdidTrace: a8=%u->%u ac=%u->%u wake=0x%x sig=0x%x pin=0x%02x afg=0x%02x addr=%u eng=%u kr=0x%x",
                   gEdidA8Before, gEdidA8After, gEdidAcBefore, gEdidAcAfter,
                   gEdidWakeKr, gEdidSigType, gEdidPinNid, gEdidAfgNid,
                   gEdidAddr, gEdidHadEng, gEdidRetKr);
        appendLine(lines, "EdidDetail: lay=%u cfg=%u pmap=%u engArr=%u ioEng=%u h/dp=%u/%u ps=0x%08x dev=%u/%u sad=%d flg=0x%x",
                   gEdidLayoutOk, gEdidCfgOk, gEdidPmapCnt, gEdidEngArrCnt, gEdidIoEngCnt,
                   gEdidHdmiCap, gEdidDpCap, gEdidPinSense, gEdidDevLen, gEdidDevSel,
                   gEdidSadCnt, gEdidFlags);
        appendLine(lines, "EdidCalls: createDP=%u(kr=0x%x) actEng=%u(ret=%u)",
                   gCreateDpHits, gCreateDpKr, gActEngHits, gActEngRet);
    }

    if (gBuiltPathCount > 0) {
        char pbuf[152];
        size_t pos = static_cast<size_t>(snprintf(pbuf, sizeof(pbuf), "PathMap(0x%08x):", gBuiltVendor));
        for (uint32_t i = 0; i < gBuiltPathCount && i < 24U && pos + 10 < sizeof(pbuf); ++i) {
            pos += static_cast<size_t>(snprintf(pbuf + pos, sizeof(pbuf) - pos, " %02x->%02x",
                                                gBuiltPinNids[i], gBuiltConvNids[i]));
        }
        appendLine(lines, "%s", pbuf);
    }

    if ((cmdNow & 0x02U) == 0 || pmNow != 0) {
        appendLine(lines, "ABORT: HDEF not in D0 with Mem decode");
        return;
    }

    IOMemoryMap *bar0Map = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    if (!bar0Map) {
        appendLine(lines, "ABORT: BAR0 map failed");
        return;
    }

    const uintptr_t bar0 = static_cast<uintptr_t>(bar0Map->getVirtualAddress());
    const uint32_t barLen = static_cast<uint32_t>(bar0Map->getLength());
    const uint16_t gcap = rd16(bar0, barLen, kHdaGcapOff);
    const uint32_t gctl = rd32(bar0, barLen, kHdaGctlOff);
    const uint16_t wakeen = rd16(bar0, barLen, kHdaWakeenOff);
    const uint16_t statests0 = rd16(bar0, barLen, kHdaStatestsOff);
    const uint32_t llch = rd32(bar0, barLen, kHdaLlchOff);
    const uint8_t corbctl = rd8(bar0, barLen, kHdaCorbctlOff);
    const uint8_t rirbctl = rd8(bar0, barLen, kHdaRirbctlOff);
    const uint32_t em2 = rd32(bar0, barLen, kHdaEm2Off);

    appendLine(lines, "BAR0 GCAP=0x%04x GCTL=0x%08x WAKEEN=0x%04x STATESTS=0x%04x CORB=0x%02x RIRB=0x%02x LLCH=0x%08x EM2=0x%08x",
               gcap, gctl, wakeen, statests0, corbctl, rirbctl, llch, em2);

    const uint32_t mlOff = findMlCapOffset(bar0, barLen);
    if (mlOff) {
        const uint32_t mlcd = rd32(bar0, barLen, mlOff + kMlRegMlcd);
        const uint32_t l0Base = mlOff + 0x40U;
        const uint32_t l1Base = findIdispLinkBase(bar0, barLen, mlOff);
        appendLine(lines, "MLCAP@0x%04x MLCD=0x%08x Link0 LCTL=0x%08x LSDIID=0x%08x",
                   mlOff, mlcd,
                   rd32(bar0, barLen, l0Base + kMlRegLctl),
                   rd32(bar0, barLen, l0Base + kMlRegLsdiid));
        if (l1Base) {
            const uint32_t lctl = rd32(bar0, barLen, l1Base + kMlRegLctl);
            appendLine(lines, "iDisp@0x%04x LCAP=0x%08x LCTL=0x%08x (SPA=%u CPA=%u SCF=%u) LSDIID=0x%08x",
                       l1Base,
                       rd32(bar0, barLen, l1Base + kMlRegLcap),
                       lctl,
                       (lctl & kMlLctlSpa) ? 1U : 0U,
                       (lctl & kMlLctlCpa) ? 1U : 0U,
                       lctl & 0xFU,
                       rd32(bar0, barLen, l1Base + kMlRegLsdiid));
        }
    }

    bar0Map->release();
    inspectControllerChildren(pci, lines);
}

static void scheduleNext(uint32_t delayMs) {
    if (!gWorker) return;
    uint64_t deadline = 0;
    clock_interval_to_deadline(delayMs, kMillisecondScale, &deadline);
    thread_call_enter_delayed(gWorker, deadline);
}

static void probeAndBringupTick(thread_call_param_t, thread_call_param_t) {
    ensureCtlServiceRegistered();

    IOPCIDevice *pci = findHdefPciDevice();
    if (!pci) {
        if (++gPollAttempts < 120U) scheduleNext(1000);
        return;
    }

    const uint16_t cmd = pci->configRead16(0x04);
    const uint8_t pm = readPmState(pci);
    const bool memReady = ((cmd & 0x06U) == 0x06U) && (pm == 0);
    IOService *ctrl = memReady ? findAppleHDAController(pci) : nullptr;
    const bool hdaReady = ctrl && (ctrl->getProperty("status-mask") != nullptr);
    const bool hasAddr2 = ctrl && hasCodecAtAddress(ctrl, 2U);
    if (ctrl) ctrl->release();

    // Always wait until AppleHDAController finishes probeAudioLink() (publishes status-mask)
    // up to 120s — never bail out early before HDA enumeration completes.
    if ((!memReady || !hdaReady) && gPollAttempts < 120U) {
        ++gPollAttempts;
        pci->release();
        scheduleNext(1000);
        return;
    }

    bool attachedNow = hasAddr2;
    const bool inHotplugWatch = (hdaReady && !hasAddr2 && !gReadOnly && gLateAttachAttempts >= 15U);

    // After initial 15 boot attempts (~30s), switch to a zero-MMIO IORegistry watch
    // waiting for an external DP monitor (audio-codec-info != 0 on FB1) before attaching.
    if (inHotplugWatch && !hasExternalDpAudioReady()) {
        pci->release();
        scheduleNext(2000);
        return;
    }

    if (inHotplugWatch) {
        IOSleep(300);
    }

    auto lines = OSArray::withCapacity(28);

    if (hdaReady && !hasAddr2 && !gReadOnly) {
        attachedNow = tryAttachDisplayCodec(pci, lines);
        if (attachedNow && inHotplugWatch) {
            __atomic_fetch_add(&gAutoHotplugHits, 1U, __ATOMIC_RELAXED);
            IOLog("MBE23-iDisp: auto-attached Address 2 after external DP hotplug\n");
        }
    }

    if (attachedNow) {
        IOSleep(300);
        dumpAddress2CodecVerbs(pci, nullptr);
    }

    if (lines) {
        runFullProbe(pci, lines);
        publishRootArray("MBE2023iDispDiag", lines);
        if (gCtlService) {
            gCtlService->setProperty("LastResult", lines);
        }
        lines->release();
    }

    pci->release();

    if (hdaReady && !attachedNow && !gReadOnly) {
        if (gLateAttachAttempts < 15U) {
            ++gLateAttachAttempts;
        }
        scheduleNext(2000);
    }
}

} // namespace

IOReturn MBE2023iDispCtl::setProperties(OSObject *properties) {
    if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess) {
        return kIOReturnNotPrivileged;
    }

    auto dict = OSDynamicCast(OSDictionary, properties);
    if (!dict) return kIOReturnBadArgument;
    auto opStr = OSDynamicCast(OSString, dict->getObject("op"));
    if (!opStr) return kIOReturnBadArgument;
    const char *op = opStr->getCStringNoCopy();
    if (!op) return kIOReturnBadArgument;

    uint32_t off = 0, val = 0;
    if (auto n = OSDynamicCast(OSNumber, dict->getObject("off"))) off = n->unsigned32BitValue();
    if (auto n = OSDynamicCast(OSNumber, dict->getObject("val"))) val = n->unsigned32BitValue();

    auto lines = OSArray::withCapacity(36);
    if (!lines) return kIOReturnNoMemory;

    IOPCIDevice *pci = findHdefPciDevice();
    if (!pci) {
        appendLine(lines, "ERR: HDEF 8086:51CC not found");
    } else if (strcmp(op, "probe") == 0) {
        runFullProbe(pci, lines);
        publishRootArray("MBE2023iDispDiag", lines);
    } else if (strcmp(op, "dump_codec") == 0) {
        dumpAddress2CodecVerbs(pci, lines);
    } else if (strcmp(op, "dump_engine") == 0) {
        dumpLiveEngineState(lines);
    } else if (strcmp(op, "retry_activate") == 0) {
        retryActivateLive(pci, lines);
    } else if (strcmp(op, "patch_widget") == 0) {
        patchWidgetLive(off, val, lines);
    } else if (strcmp(op, "unmute_pin") == 0) {
        IOService *ctrl = findAppleHDAController(pci);
        if (ctrl) ensureControllerAwake(pci, ctrl);
        IOService *codec = ctrl ? findCodecAtAddress(ctrl, 2U) : nullptr;
        if (ctrl) ctrl->release();
        if (!codec) {
            appendLine(lines, "ERR: Address 2 codec not found");
        } else {
            const uint16_t nid = static_cast<uint16_t>(val & 0xFFU);
            uint32_t r1 = 0, r2 = 0, pctl = 0, amp = 0;
            execCodecVerb(codec, nid, 0x707, 0x0040, r1);
            execCodecVerb(codec, nid, 0x003, 0xB000, r2);
            execCodecVerb(codec, nid, 0xF07, 0x0000, pctl);
            execCodecVerb(codec, nid, 0xB00, 0x8000, amp);
            appendLine(lines, "UNMUTE_PIN 0x%02x: pctl=0x%02x ampL=0x%02x", nid, pctl & 0xFFU, amp & 0xFFU);
            codec->release();
        }
    } else if (strcmp(op, "verb") == 0) {
        // off = (nid << 16) | verb, val = param
        IOService *ctrl = findAppleHDAController(pci);
        if (ctrl) ensureControllerAwake(pci, ctrl);
        IOService *codec = ctrl ? findCodecAtAddress(ctrl, 2U) : nullptr;
        if (ctrl) ctrl->release();
        if (!codec) {
            appendLine(lines, "ERR: Address 2 codec not found");
        } else {
            const uint16_t nid = static_cast<uint16_t>((off >> 16) & 0xFFU);
            const uint16_t v   = static_cast<uint16_t>(off & 0xFFFFU);
            const uint16_t p   = static_cast<uint16_t>(val & 0xFFFFU);
            uint32_t resp = 0;
            const bool ok = execCodecVerb(codec, nid, v, p, resp);
            appendLine(lines, "VERB nid=0x%02x verb=0x%03x param=0x%04x -> ok=%u resp=0x%08x",
                       nid, v, p, ok ? 1U : 0U, resp);
            codec->release();
        }
    } else if (strcmp(op, "attach") == 0) {
        if (tryAttachDisplayCodec(pci, lines)) {
            IOSleep(200);
            dumpAddress2CodecVerbs(pci, nullptr);
        }
        runFullProbe(pci, lines);
        publishRootArray("MBE2023iDispDiag", lines);
    } else if (strcmp(op, "pcird") == 0) {
        if ((off & 3U) != 0 || off > 0xFCU) {
            appendLine(lines, "ERR: invalid PCI off=0x%x", off);
        } else {
            appendLine(lines, "PCI[0x%02x] = 0x%08x", off, pci->configRead32(off));
        }
    } else if (strcmp(op, "pciwr") == 0) {
        if ((off & 3U) != 0 || off < 0x40U || off > 0xFCU) {
            appendLine(lines, "ERR: invalid/protected PCI write off=0x%x", off);
        } else {
            const uint32_t before = pci->configRead32(off);
            pci->configWrite32(off, val);
            const uint32_t after = pci->configRead32(off);
            appendLine(lines, "PCI[0x%02x]: 0x%08x -> wr 0x%08x -> rd 0x%08x", off, before, val, after);
        }
    } else {
        const uint16_t cmd = pci->configRead16(0x04);
        const uint8_t pm = readPmState(pci);
        IOMemoryMap *bar0Map = ((cmd & 0x02U) != 0 && pm == 0)
            ? pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0)
            : nullptr;
        if (!bar0Map) {
            appendLine(lines, "ERR: BAR0 unavailable (cmd=0x%04x PM=D%u)", cmd, pm);
        } else {
            const uintptr_t bar0 = static_cast<uintptr_t>(bar0Map->getVirtualAddress());
            const uint32_t barLen = static_cast<uint32_t>(bar0Map->getLength());
            const uint32_t mlOff = findMlCapOffset(bar0, barLen);
            const uint32_t idispBase = findIdispLinkBase(bar0, barLen, mlOff);

            if (strcmp(op, "rd") == 0) {
                if ((off & 3U) != 0 || off + 4U > barLen) {
                    appendLine(lines, "ERR: invalid BAR0 off=0x%x (len=0x%x)", off, barLen);
                } else {
                    appendLine(lines, "BAR0[0x%04x] = 0x%08x", off, rd32(bar0, barLen, off));
                }
            } else if (strcmp(op, "wr") == 0) {
                if ((off & 3U) != 0 || off + 4U > barLen) {
                    appendLine(lines, "ERR: invalid BAR0 off=0x%x (len=0x%x)", off, barLen);
                } else {
                    const uint32_t before = rd32(bar0, barLen, off);
                    wr32(bar0, barLen, off, val);
                    IOSleep(2);
                    const uint32_t after = rd32(bar0, barLen, off);
                    appendLine(lines, "BAR0[0x%04x]: 0x%08x -> wr 0x%08x -> rd 0x%08x", off, before, val, after);
                }
            } else if (strcmp(op, "spa") == 0) {
                const uint32_t lsdi0 = idispBase ? rd32(bar0, barLen, idispBase + kMlRegLsdiid) : 0;
                if (!idispBase || idispBase == mlOff + 0x40U || (lsdi0 & 1U) != 0) {
                    appendLine(lines, "ERR: unsafe/missing iDisp base=0x%x lsdi=0x%x", idispBase, lsdi0);
                } else {
                    const uint32_t lctl0 = rd32(bar0, barLen, idispBase + kMlRegLctl);
                    if (val == 0U) {
                        wr32(bar0, barLen, idispBase + kMlRegLctl, lctl0 & ~kMlLctlSpa);
                        const bool ok = pollCpaState(bar0, barLen, idispBase, false);
                        appendLine(lines, "SPA=0: ok=%u LCTL=0x%08x LSDIID=0x%08x STATESTS=0x%04x",
                                   ok ? 1U : 0U, rd32(bar0, barLen, idispBase + kMlRegLctl),
                                   rd32(bar0, barLen, idispBase + kMlRegLsdiid), rd16(bar0, barLen, kHdaStatestsOff));
                    } else if (val == 1U) {
                        wr32(bar0, barLen, idispBase + kMlRegLctl, lctl0 | kMlLctlSpa);
                        const bool ok = pollCpaState(bar0, barLen, idispBase, true);
                        IOSleep(30);
                        appendLine(lines, "SPA=1: ok=%u LCTL=0x%08x LSDIID=0x%08x STATESTS=0x%04x",
                                   ok ? 1U : 0U, rd32(bar0, barLen, idispBase + kMlRegLctl),
                                   rd32(bar0, barLen, idispBase + kMlRegLsdiid), rd16(bar0, barLen, kHdaStatestsOff));
                    } else {
                        wr32(bar0, barLen, idispBase + kMlRegLctl, lctl0 & ~kMlLctlSpa);
                        const bool ok0 = pollCpaState(bar0, barLen, idispBase, false);
                        IOSleep(10);
                        wr32(bar0, barLen, idispBase + kMlRegLctl, lctl0 | kMlLctlSpa);
                        const bool ok1 = pollCpaState(bar0, barLen, idispBase, true);
                        IOSleep(30);
                        appendLine(lines, "SPA cycle: off=%u on=%u LCTL=0x%08x LSDIID=0x%08x STATESTS=0x%04x",
                                   ok0 ? 1U : 0U, ok1 ? 1U : 0U, rd32(bar0, barLen, idispBase + kMlRegLctl),
                                   rd32(bar0, barLen, idispBase + kMlRegLsdiid), rd16(bar0, barLen, kHdaStatestsOff));
                    }
                }
            } else if (strcmp(op, "scf") == 0) {
                const uint32_t lsdi0 = idispBase ? rd32(bar0, barLen, idispBase + kMlRegLsdiid) : 0;
                if (!idispBase || idispBase == mlOff + 0x40U || (lsdi0 & 1U) != 0 || val > 5U) {
                    appendLine(lines, "ERR: unsafe/invalid scf=%u base=0x%x", val, idispBase);
                } else {
                    const uint32_t lctl0 = rd32(bar0, barLen, idispBase + kMlRegLctl);
                    wr32(bar0, barLen, idispBase + kMlRegLctl, lctl0 & ~kMlLctlSpa);
                    const bool ok0 = pollCpaState(bar0, barLen, idispBase, false);
                    IOSleep(5);
                    const uint32_t next = (lctl0 & ~(0xFU | kMlLctlSpa)) | (val & 0xFU);
                    wr32(bar0, barLen, idispBase + kMlRegLctl, next);
                    IOSleep(2);
                    wr32(bar0, barLen, idispBase + kMlRegLctl, next | kMlLctlSpa);
                    const bool ok1 = pollCpaState(bar0, barLen, idispBase, true);
                    IOSleep(30);
                    appendLine(lines, "SCF=%u: off=%u on=%u LCTL=0x%08x->0x%08x LSDIID=0x%08x STATESTS=0x%04x",
                               val, ok0 ? 1U : 0U, ok1 ? 1U : 0U, lctl0,
                               rd32(bar0, barLen, idispBase + kMlRegLctl),
                               rd32(bar0, barLen, idispBase + kMlRegLsdiid),
                               rd16(bar0, barLen, kHdaStatestsOff));
                }
            } else if (strcmp(op, "hda_reset") == 0) {
                const uint32_t pgBefore = pci->configRead32(0x44);
                const uint32_t cgBefore = pci->configRead32(0x48);
                if (val == 1U) {
                    pci->configWrite32(0x44, 0x00000000U);
                    pci->configWrite32(0x48, 0x00fb09bfU);
                }
                *reinterpret_cast<volatile uint16_t *>(bar0 + kHdaStatestsOff) = 0x7FFFU;
                const uint32_t gctl0 = rd32(bar0, barLen, kHdaGctlOff);
                wr32(bar0, barLen, kHdaGctlOff, gctl0 & ~1U);
                for (int w = 0; w < 20 && (rd32(bar0, barLen, kHdaGctlOff) & 1U) != 0; ++w) IOSleep(1);
                IOSleep(10);
                wr32(bar0, barLen, kHdaGctlOff, (gctl0 & ~1U) | 1U);
                for (int w = 0; w < 20 && (rd32(bar0, barLen, kHdaGctlOff) & 1U) == 0; ++w) IOSleep(1);
                if (val == 1U) {
                    pci->configWrite32(0x48, 0x00fb09ffU);
                }
                IOSleep(1);
                const uint16_t st1 = rd16(bar0, barLen, kHdaStatestsOff);
                IOSleep(9);
                const uint16_t st10 = rd16(bar0, barLen, kHdaStatestsOff);
                IOSleep(40);
                const uint16_t st50 = rd16(bar0, barLen, kHdaStatestsOff);
                appendLine(lines, "HDA_RESET(mode=%u): PGCTL=0x%08x->0x%08x CGCTL=0x%08x->0x%08x",
                           val, pgBefore, pci->configRead32(0x44), cgBefore, pci->configRead32(0x48));
                appendLine(lines, "HDA_RESET: GCTL=0x%08x->0x%08x STATESTS@1ms=0x%04x @10ms=0x%04x @50ms=0x%04x",
                           gctl0, rd32(bar0, barLen, kHdaGctlOff), st1, st10, st50);
            } else {
                appendLine(lines, "ERR: unknown op '%s' (valid: probe, dump_codec, attach, rd, wr, pcird, pciwr, spa, scf, hda_reset)", op);
            }
            bar0Map->release();
        }
    }

    if (pci) pci->release();

    ++gCmdSeq;
    setProperty("Seq", static_cast<unsigned long long>(gCmdSeq), 32);
    setProperty("LastOp", op);
    setProperty("LastResult", lines);
    lines->release();
    return kIOReturnSuccess;
}

void MBiDisp::onIOHDAFamilyLoaded(KernelPatcher &, size_t, mach_vm_address_t, size_t) {
    // Keep real Intel ADL-P iDisp codec ID (0x8086:0x281c) unspoofed.
}

void MBiDisp::onAppleHDAControllerLoaded(KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size) {
    if (!gInitialized) return;

    const auto probeSym = patcher.solveSymbol(index, "__ZN18AppleHDAController14probeAudioLinkEv");
    patcher.clearError();
    if (probeSym >= address && probeSym + 24 <= address + size) {
        if (routeLocalSlot(patcher, probeSym, reinterpret_cast<mach_vm_address_t>(wrapProbeAudioLink), 1U, gOrgProbeAudioLink)) {
            gHookMask |= 0x02U;
            IOLog("MBE23-iDisp: routed AppleHDAController::probeAudioLink via slot 1\n");
        }
    }

    const auto findDispSym = patcher.solveSymbol(index, "__ZN18AppleHDAController21findValidDisplayCodecEv");
    patcher.clearError();
    if (findDispSym >= address && findDispSym + 24 <= address + size) {
        if (routeLocalSlot(patcher, findDispSym, reinterpret_cast<mach_vm_address_t>(wrapFindValidDisplayCodec), 2U, gOrgFindValidDisplayCodec)) {
            gHookMask |= 0x04U;
            IOLog("MBE23-iDisp: routed AppleHDAController::findValidDisplayCodec via slot 2\n");
        }
    }

    const auto initDispSym = patcher.solveSymbol(index, "__ZN18AppleHDAController24probeAndInitDisplayCodecEv");
    patcher.clearError();
    if (initDispSym >= address && initDispSym + 24 <= address + size) {
        gProbeAndInitDisplayCodecAddr = initDispSym;
        gHookMask |= 0x08U;
        IOLog("MBE23-iDisp: resolved AppleHDAController::probeAndInitDisplayCodec\n");
    }
}

void MBiDisp::onAppleHDALoaded(KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size) {
    if (!gInitialized) return;

    const auto fgVtable = patcher.solveSymbol(index, "__ZTV21AppleHDAFunctionGroup");
    patcher.clearError();
    const auto extUnsolSym = patcher.solveSymbol(
        index, "__ZN21AppleHDAFunctionGroup33externalDeviceUnsolicitedResponseEj");
    patcher.clearError();
    const auto getPinTypeSym = patcher.solveSymbol(
        index, "__ZN21AppleHDAFunctionGroup19getPinWidgetForTypeEj");
    patcher.clearError();
    const auto canDiscSym = patcher.solveSymbol(index, "__ZN21AppleHDAFunctionGroup34pathMapCanBeConstructedByDiscoveryEv");
    patcher.clearError();
    const auto constructSym = patcher.solveSymbol(index, "__ZN21AppleHDAFunctionGroup27constructPathMapByDiscoveryEPP7OSArray");
    patcher.clearError();

    // Locate AppleHDAFunctionGroup::applyCodecSpecificHardwareInitialization() (+0x340)
    // by verifying both adjacent named vtable slots (+0x338 and +0x348).
    if (fgVtable && extUnsolSym && getPinTypeSym) {
        const mach_vm_address_t vtBase = fgVtable + 0x10U;
        const uint64_t prevSlot = *reinterpret_cast<const uint64_t *>(vtBase + kFgVtExtUnsol);
        const uint64_t nextSlot = *reinterpret_cast<const uint64_t *>(vtBase + kFgVtGetPinType);
        if (prevSlot == extUnsolSym && nextSlot == getPinTypeSym) {
            const mach_vm_address_t slotAddr = vtBase + kFgVtApplyHwInit;
            gOrgApplyHwInit = *reinterpret_cast<const uint64_t *>(slotAddr);
            uint8_t ptrBuf[8] {};
            writeU64LE(ptrBuf, reinterpret_cast<uint64_t>(wrapApplyCodecSpecificHardwareInitialization));
            patcher.routeBlock(slotAddr, ptrBuf, sizeof(ptrBuf), false, true);
            if (patcher.getError() == KernelPatcher::Error::NoError) {
                gHookMask |= 0x01U;
                IOLog("MBE23-iDisp: patched AppleHDAFunctionGroup::applyCodecSpecificHardwareInitialization (+0x340)\n");
            } else {
                patcher.clearError();
            }
        }
    }

    if (fgVtable && canDiscSym &&
        patchVtableSlot(patcher, fgVtable, canDiscSym,
                        reinterpret_cast<mach_vm_address_t>(wrapPathMapCanBeConstructedByDiscovery))) {
        gHookMask |= 0x10U;
        IOLog("MBE23-iDisp: patched AppleHDAFunctionGroup::pathMapCanBeConstructedByDiscovery vtable slot\n");
    }

    if (fgVtable && constructSym) {
        gOrgConstructPathMapByDiscovery = constructSym;
        if (patchVtableSlot(patcher, fgVtable, constructSym,
                            reinterpret_cast<mach_vm_address_t>(wrapConstructPathMapByDiscovery))) {
            gHookMask |= 0x20U;
            IOLog("MBE23-iDisp: patched AppleHDAFunctionGroup::constructPathMapByDiscovery vtable slot\n");
        }
    }

    const auto validEdidSym = patcher.solveSymbol(
        index, "__ZN21AppleHDAHDMI_DPDriver21handleValidEDIDActionEP27HDAGFXHeadAssociationStruct");
    patcher.clearError();
    if (validEdidSym >= address && validEdidSym + 24 <= address + size) {
        if (routeLocalSlot(patcher, validEdidSym,
                           reinterpret_cast<mach_vm_address_t>(wrapHandleValidEDIDAction),
                           0U, gOrgHandleValidEDIDAction)) {
            gHookMask |= 0x40U;
            IOLog("MBE23-iDisp: routed AppleHDAHDMI_DPDriver::handleValidEDIDAction NULL guard via slot 0\n");
        }
    }

    const auto hdmiVtable = patcher.solveSymbol(index, "__ZTV21AppleHDAHDMI_DPDriver");
    patcher.clearError();
    const auto createDpSym = patcher.solveSymbol(
        index, "__ZN21AppleHDAHDMI_DPDriver25createAudioOutputEngineDPEP7OSArrayiP27HDAGFXHeadAssociationStruct");
    patcher.clearError();
    const auto actEngSym = patcher.solveSymbol(index, "__ZN14AppleHDADriver20activateAudioEnginesEv");
    patcher.clearError();
    if (hdmiVtable && createDpSym) {
        const mach_vm_address_t slotAddr = hdmiVtable + 0x10U + kHdmiDrvVtCreateDP;
        if (*reinterpret_cast<const uint64_t *>(slotAddr) == createDpSym) {
            gOrgCreateAudioOutputEngineDP = createDpSym;
            uint8_t ptrBuf[8] {};
            writeU64LE(ptrBuf, reinterpret_cast<uint64_t>(wrapCreateAudioOutputEngineDP));
            patcher.routeBlock(slotAddr, ptrBuf, sizeof(ptrBuf), false, true);
            if (patcher.getError() == KernelPatcher::Error::NoError) {
                gHookMask |= 0x80U;
            } else {
                patcher.clearError();
            }
        }
    }
    if (hdmiVtable && actEngSym) {
        const mach_vm_address_t slotAddr = hdmiVtable + 0x10U + kHdmiDrvVtActEngs;
        if (*reinterpret_cast<const uint64_t *>(slotAddr) == actEngSym) {
            gOrgActivateAudioEngines = actEngSym;
            uint8_t ptrBuf[8] {};
            writeU64LE(ptrBuf, reinterpret_cast<uint64_t>(wrapActivateAudioEngines));
            patcher.routeBlock(slotAddr, ptrBuf, sizeof(ptrBuf), false, true);
            if (patcher.getError() == KernelPatcher::Error::NoError) {
                gHookMask |= 0x100U;
            } else {
                patcher.clearError();
            }
        }
    }

    const auto widgetVtable = patcher.solveSymbol(index, "__ZTV14AppleHDAWidget");
    patcher.clearError();
    const auto widgetInitSym = patcher.solveSymbol(
        index, "__ZN14AppleHDAWidget13initForNodeIDEtP8OSObjectS1_");
    patcher.clearError();
    if (widgetVtable && widgetInitSym) {
        const mach_vm_address_t slotAddr = widgetVtable + 0x10U + kWgVtInitForNid;
        if (*reinterpret_cast<const uint64_t *>(slotAddr) == widgetInitSym) {
            gOrgWidgetInitForNodeID = widgetInitSym;
            uint8_t ptrBuf[8] {};
            writeU64LE(ptrBuf, reinterpret_cast<uint64_t>(wrapWidgetInitForNodeID));
            patcher.routeBlock(slotAddr, ptrBuf, sizeof(ptrBuf), false, true);
            if (patcher.getError() == KernelPatcher::Error::NoError) {
                gHookMask |= 0x200U;
                IOLog("MBE23-iDisp: patched AppleHDAWidget::initForNodeID (+0x118) for Intel iDisp rateMask & DIP layout\n");
            } else {
                patcher.clearError();
            }
        }
    }

    const auto fgSetPwrSym = patcher.solveSymbol(
        index, "__ZN21AppleHDAFunctionGroup13setPowerStateEjb");
    patcher.clearError();
    if (fgVtable && fgSetPwrSym) {
        const mach_vm_address_t slotAddr = fgVtable + 0x10U + kFgVtSetPower;
        if (*reinterpret_cast<const uint64_t *>(slotAddr) == fgSetPwrSym) {
            gOrgFgSetPowerState = fgSetPwrSym;
            uint8_t ptrBuf[8] {};
            writeU64LE(ptrBuf, reinterpret_cast<uint64_t>(wrapFgSetPowerState));
            patcher.routeBlock(slotAddr, ptrBuf, sizeof(ptrBuf), false, true);
            if (patcher.getError() == KernelPatcher::Error::NoError) {
                gHookMask |= 0x400U;
                IOLog("MBE23-iDisp: patched AppleHDAFunctionGroup::setPowerState (+0x188) to block Intel iDisp D3\n");
            } else {
                patcher.clearError();
            }
        }
    }

    const auto wgSetPwrSym = patcher.solveSymbol(
        index, "__ZN14AppleHDAWidget13setPowerStateEjb");
    patcher.clearError();
    if (widgetVtable && wgSetPwrSym) {
        const mach_vm_address_t slotAddr = widgetVtable + 0x10U + kWgVtSetPower;
        if (*reinterpret_cast<const uint64_t *>(slotAddr) == wgSetPwrSym) {
            gOrgWidgetSetPowerState = wgSetPwrSym;
            uint8_t ptrBuf[8] {};
            writeU64LE(ptrBuf, reinterpret_cast<uint64_t>(wrapWidgetSetPowerState));
            patcher.routeBlock(slotAddr, ptrBuf, sizeof(ptrBuf), false, true);
            if (patcher.getError() == KernelPatcher::Error::NoError) {
                gHookMask |= 0x800U;
                IOLog("MBE23-iDisp: patched AppleHDAWidget::setPowerState (+0x188) to block Intel iDisp D3\n");
            } else {
                patcher.clearError();
            }
        }
    }
}

void MBiDisp::init(bool readOnly, bool debugLog) {
    gInitialized = true;
    gReadOnly = readOnly;
    gDebugLog = debugLog;
    gAllowIdispD3 = checkKernelArgument("-mbe23-idisp-allow-d3");
    if (!gWorker) {
        gWorker = thread_call_allocate(probeAndBringupTick, nullptr);
        if (gWorker) {
            scheduleNext(2000);
        }
    }
}
