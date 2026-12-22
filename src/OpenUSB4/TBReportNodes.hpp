#ifndef TB_REPORT_NODES_HPP
#define TB_REPORT_NODES_HPP

#include <IOKit/IOService.h>

// Lightweight IOKit reporting classes that publish native Thunderbolt/USB4
// topology and link properties in IORegistry for macOS System Information
// (SPThunderboltReporter / system_profiler SPThunderboltDataType).
//
// Class hierarchy required by SPThunderboltReporter:
//   IOThunderboltController : IOService
//     ├── IOThunderboltLocalNode : IOService
//     └── IOThunderboltSwitchUSB4 : IOThunderboltSwitchOS : IOThunderboltSwitch : IOService
//           └── IOThunderboltPort : IOService
//                 └── (when connected) IOThunderboltPort : IOService
//                       └── IOThunderboltSwitchUSB4 (Depth = 1)
//                             └── IOThunderboltPort : IOService

class IOThunderboltController : public IOService {
    OSDeclareDefaultStructors(IOThunderboltController)
public:
    bool init(OSDictionary *dict = nullptr) override;
};

class IOThunderboltLocalNode : public IOService {
    OSDeclareDefaultStructors(IOThunderboltLocalNode)
public:
    bool init(OSDictionary *dict = nullptr) override;
};

class IOThunderboltSwitch : public IOService {
    OSDeclareDefaultStructors(IOThunderboltSwitch)
public:
    bool init(OSDictionary *dict = nullptr) override;
};

class IOThunderboltSwitchOS : public IOThunderboltSwitch {
    OSDeclareDefaultStructors(IOThunderboltSwitchOS)
public:
    bool init(OSDictionary *dict = nullptr) override;
};

class IOThunderboltSwitchUSB4 : public IOThunderboltSwitchOS {
    OSDeclareDefaultStructors(IOThunderboltSwitchUSB4)
public:
    bool init(OSDictionary *dict = nullptr) override;
};

class IOThunderboltPort : public IOService {
    OSDeclareDefaultStructors(IOThunderboltPort)
public:
    bool init(OSDictionary *dict = nullptr) override;
};

// Helper utilities for populating SPThunderboltReporter-compatible properties
void tbSetPowerStateProperty(IOService *node, uint32_t currentPowerState);
void tbSetPortLinkProperties(IOThunderboltPort *portNode,
                             uint8_t portNum,
                             uint8_t dualLinkPort,
                             uint8_t receptacleId,
                             uint32_t supSpeed,
                             uint32_t supWidth,
                             uint32_t curSpeed,
                             uint32_t curWidth);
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
                           const char *modelName);
const char *tbLookupVendorName(uint16_t vid);
const char *tbLookupModelName(uint16_t vid, uint16_t did);

#endif // TB_REPORT_NODES_HPP
