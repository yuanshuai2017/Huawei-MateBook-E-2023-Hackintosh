#include "TBReportNodes.hpp"
#include "USB4Regs.hpp"
#include <IOKit/IOLib.h>

OSDefineMetaClassAndStructors(IOThunderboltController, IOService)
OSDefineMetaClassAndStructors(IOThunderboltLocalNode, IOService)
OSDefineMetaClassAndStructors(IOThunderboltSwitch, IOService)
OSDefineMetaClassAndStructors(IOThunderboltSwitchOS, IOThunderboltSwitch)
OSDefineMetaClassAndStructors(IOThunderboltSwitchUSB4, IOThunderboltSwitchOS)
OSDefineMetaClassAndStructors(IOThunderboltPort, IOService)

bool IOThunderboltController::init(OSDictionary *dict) {
    return IOService::init(dict);
}

bool IOThunderboltLocalNode::init(OSDictionary *dict) {
    return IOService::init(dict);
}

bool IOThunderboltSwitch::init(OSDictionary *dict) {
    return IOService::init(dict);
}

bool IOThunderboltSwitchOS::init(OSDictionary *dict) {
    return IOThunderboltSwitch::init(dict);
}

bool IOThunderboltSwitchUSB4::init(OSDictionary *dict) {
    return IOThunderboltSwitchOS::init(dict);
}

bool IOThunderboltPort::init(OSDictionary *dict) {
    return IOService::init(dict);
}

void tbSetPowerStateProperty(IOService *node, uint32_t currentPowerState) {
    if (!node) {
        return;
    }
    OSDictionary *pm = OSDictionary::withCapacity(2);
    if (!pm) {
        return;
    }
    OSNumber *cur = OSNumber::withNumber(static_cast<unsigned long long>(currentPowerState), 32);
    if (cur) {
        pm->setObject("CurrentPowerState", cur);
        cur->release();
    }
    node->setProperty("IOPowerManagement", pm);
    pm->release();
    node->setProperty("RTPC", kOSBooleanTrue);
}

void tbSetPortLinkProperties(IOThunderboltPort *portNode,
                             uint8_t portNum,
                             uint8_t dualLinkPort,
                             uint8_t receptacleId,
                             uint32_t supSpeed,
                             uint32_t supWidth,
                             uint32_t curSpeed,
                             uint32_t curWidth) {
    if (!portNode) {
        return;
    }
    // Adapter Type = 1 (Lane / Null port) is strictly checked by SPThunderboltReporter
    portNode->setProperty("Adapter Type", static_cast<unsigned long long>(1), 32);
    portNode->setProperty("Port Number", static_cast<unsigned long long>(portNum), 32);
    if (dualLinkPort > 0) {
        portNode->setProperty("Dual-Link Port", static_cast<unsigned long long>(dualLinkPort), 32);
        portNode->setProperty("Dual-Link Port RID", static_cast<unsigned long long>(receptacleId), 32);
    }
    if (receptacleId > 0) {
        portNode->setProperty("Socket ID", static_cast<unsigned long long>(receptacleId), 32);
    }

    // USB4 register encodings match SPThunderboltReporter decoders directly:
    // Speed bits: 0x8 = 10 Gb/s (Gen2), 0x4 = 20 Gb/s (Gen3), 0x2 = 40 Gb/s (Gen4)
    // Width bits: 0x1 = x1 lane, 0x2 = x2 dual-lane bonded
    uint32_t effSupSpeed = (supSpeed != 0) ? supSpeed : 0x0cU; // Gen2 + Gen3 (up to 20 Gb/s/lane)
    uint32_t effSupWidth = (supWidth != 0) ? supWidth : 0x03U; // x1 + x2 (up to 40 Gb/s total)
    portNode->setProperty("Supported Link Speed", static_cast<unsigned long long>(effSupSpeed), 32);
    portNode->setProperty("Supported Link Width", static_cast<unsigned long long>(effSupWidth), 32);
    portNode->setProperty("Supported Link Modes", static_cast<unsigned long long>(0x01U), 32);
    portNode->setProperty("Current Link Speed", static_cast<unsigned long long>(curSpeed), 32);
    portNode->setProperty("Current Link Width", static_cast<unsigned long long>(curWidth), 32);
}

void tbSetSwitchProperties(IOThunderboltSwitchUSB4 *swNode,
                           uint32_t depth,
                           uint64_t route,
                           uint64_t uid,
                           uint16_t vendorId,
                           uint16_t deviceId,
                           uint8_t  revision,
                           uint32_t tbVersion,
                           uint8_t  upstreamPort,
                           const char *vendorName,
                           const char *modelName) {
    if (!swNode) {
        return;
    }
    swNode->setProperty("Depth", static_cast<unsigned long long>(depth), 32);
    swNode->setProperty("Route String", static_cast<unsigned long long>(route), 64);
    swNode->setProperty("UID", static_cast<unsigned long long>(uid), 64);
    swNode->setProperty("Vendor ID", static_cast<unsigned long long>(vendorId), 32);
    swNode->setProperty("Device ID", static_cast<unsigned long long>(deviceId), 32);
    swNode->setProperty("Device Vendor ID", static_cast<unsigned long long>(vendorId), 32);
    swNode->setProperty("Device Model ID", static_cast<unsigned long long>(deviceId), 32);
    swNode->setProperty("Device Model Revision", static_cast<unsigned long long>(revision), 32);
    swNode->setProperty("Thunderbolt Version", static_cast<unsigned long long>(tbVersion), 32);
    swNode->setProperty("Upstream Port Number", static_cast<unsigned long long>(upstreamPort), 32);
    if (vendorName && vendorName[0] != '\0') {
        swNode->setProperty("Device Vendor Name", vendorName);
    }
    if (modelName && modelName[0] != '\0') {
        swNode->setProperty("Device Model Name", modelName);
    }
    // CurrentPowerState=0 + RTPC=true makes SPThunderboltReporter report clean
    // Link Status 0x101 and "Up to 40 Gb/s" without requiring an Apple UserClient plugin
    tbSetPowerStateProperty(swNode, 0);
}

const char *tbLookupVendorName(uint16_t vid) {
    switch (vid) {
        case 0x8086:
        case 0x8087: return "Intel";
        case 0x174c:
        case 0x1b21: return "ASMedia";
        case 0x05ac: return "Apple Inc.";
        case 0x10ec: return "Realtek";
        case 0x2109: return "VIA Labs";
        case 0x0bda: return "Realtek";
        case 0x0451: return "Texas Instruments";
        case 0x1022: return "AMD";
        default:     return "USB4";
    }
}

const char *tbLookupModelName(uint16_t vid, uint16_t did) {
    if (const char *hostName = usb4LookupHostRouterName(vid, did)) {
        return hostName;
    }
    if ((vid == 0x174c || vid == 0x1b21) && (did == 0x2463 || did == 0x2464)) {
        return "ASM2464PD USB4 NVMe Enclosure";
    }
    if ((vid == 0x174c || vid == 0x1b21) && did == 0x2461) {
        return "ASM2464PDX USB4 Device";
    }
    if (vid == 0x8086 && (did == 0x0b26 || did == 0x0b27)) {
        return "Intel Goshen Ridge USB4 Hub";
    }
    if (vid == 0x8086 && (did == 0x5786 || did == 0x5787)) {
        return "Intel Barlow Ridge USB4 Hub";
    }
    if (vid == 0x8086 && did == 0x15ef) {
        return "Intel Titan Ridge Thunderbolt 3 Device";
    }
    return "USB4 Device";
}
