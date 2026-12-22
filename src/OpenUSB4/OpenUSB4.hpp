#ifndef OPENUSB4_HPP
#define OPENUSB4_HPP

#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>

#include "USB4Regs.hpp"
#include "TBReportNodes.hpp"

#define CTRL_TX_RING_SIZE   16
#define CTRL_RX_RING_SIZE   32
#define CTRL_FRAME_SIZE     256
#define MAX_USB4_PORTS      4

struct USB4PortSlot {
    uint8_t      lane0Port;      // Host Router Lane 0 port (e.g., 1 or 3)
    uint8_t      lane1Port;      // Host Router Lane 1 port (e.g., 2 or 4)
    uint8_t      lane0CapOff;    // Lane Adapter Cap (0x01) offset
    uint8_t      lane1CapOff;    // Lane Adapter Cap (0x01) offset
    uint8_t      usb4CapOff;     // USB4 Port Cap (0x06) offset on Lane 0
    uint8_t      hostPciePort;   // Paired Host PCIE_DOWN port (e.g., 8 or 9)
    uint8_t      hostPcieCapOff; // Protocol Adapter Cap (0x04) offset
    uint8_t      receptacleId;   // 1-based USB-C / TB4 receptacle ID (1 or 2)
    uint8_t      lastLaneState;  // Last observed Lane 0 state
    bool         tunnelActive;   // True if PCIe tunnel currently established
    bool         ltrDirty;       // True if a downstream PCIe device sent LTR since last TRP reset
    bool         bootResetDone;  // One-shot cold-boot/reboot DPR recovery attempted
    uint8_t      hotPlugRetries; // Training-state retry counter for MSI hotplug events
    uint32_t     lane0SupSpeed;  // Cached LANE_ADP_CS_0[19:16]
    uint32_t     lane0SupWidth;  // Cached LANE_ADP_CS_0[25:20]
    uint32_t     lane1SupSpeed;  // Cached LANE_ADP_CS_0[19:16]
    uint32_t     lane1SupWidth;  // Cached LANE_ADP_CS_0[25:20]
    IOPCIDevice *trpBridge;      // Paired PCIe Root Port (TRP0..TRP3)

    // System Information (SPThunderboltReporter) IORegistry nodes
    IOThunderboltPort       *hostLane0Node;
    IOThunderboltPort       *hostLane1Node;
    IOThunderboltPort       *dsLinkPortNode;
    IOThunderboltSwitchUSB4 *dsSwitchNode;
    IOThunderboltPort       *dsSwPort0Node;
    IOThunderboltPort       *dsSwPort1Node;
};

class OpenUSB4 : public IOService {
    OSDeclareDefaultStructors(OpenUSB4)

private:
    IOPCIDevice *fPCIDevice;
    IOMemoryMap *fBar0Map;
    volatile uint8_t *fBar0Base;
    uint32_t fBar0Len;
    bool fPCIOpened;
    uint32_t fHopCount;
    bool fForcePowerAsserted;
    UInt8 fPmCapOffset;

    // Control Ring 0 DMA buffers
    IOBufferMemoryDescriptor *fTxRingDescMem;
    IOBufferMemoryDescriptor *fRxRingDescMem;
    IOBufferMemoryDescriptor *fTxBufMem;
    IOBufferMemoryDescriptor *fRxBufMem;

    volatile NHIRingDesc *fTxRing;
    volatile NHIRingDesc *fRxRing;
    uint64_t fTxRingPhys;
    uint64_t fRxRingPhys;

    uint8_t *fTxBufVirt;
    uint8_t *fRxBufVirt;
    uint64_t fTxBufPhys;
    uint64_t fRxBufPhys;

    uint16_t fTxHead; // next TX descriptor slot to fill (written via 32-bit writeMMIO32(base+8, head<<16))
    uint16_t fRxCons; // last posted RX descriptor index (written via 32-bit writeMMIO32(base+8, cons))
    uint16_t fRxNext; // next RX descriptor index to inspect for COMPLETED
    uint8_t  fCfgSeq;
    bool     fRingsStarted;
    bool     fUseZeroSof;

    // Discovered Host Router USB4 port slots (Lane 0/1 paired with Host PCIE_DOWN)
    USB4PortSlot fPorts[MAX_USB4_PORTS];
    uint8_t      fPortCount;
    uint8_t      fHostVer;
    bool         fSleeping;
    uint32_t     fWakeCount;

    // Native macOS System Information (SPThunderboltReporter) IORegistry hierarchy
    IOThunderboltController *fTbController;
    IOThunderboltLocalNode  *fTbLocalNode;
    IOThunderboltSwitchUSB4 *fTbRootSwitch;
    uint32_t                 fTbGeneration;
    char                     fDomainUuid[40];

    // Interrupt & workloop for async Hot-Plug events
    IOWorkLoop *fWorkLoop;
    IOInterruptEventSource *fInterruptSource;
    IOTimerEventSource *fHotPlugTimer;
    IOTimerEventSource *fPollTimer;
    uint32_t fIrqCount;
    uint32_t fEventCount;
    uint32_t fPollRxCount;
    uint32_t fPendingProbeMask;
    bool     fBootSettling;
    uint8_t  fBootSettleTicks;
    uint32_t fWatchdogTicks;
    char     fLastCfgDiag[96];

    // MMIO helpers (USB4HI / Intel NHI requires 32-bit aligned MMIO accesses)
    uint32_t readMMIO32(uint32_t offset) const;
    void writeMMIO32(uint32_t offset, uint32_t val) const;

    // IORegistry helpers
    void publishHexProp(const char *key, uint64_t val, unsigned int bits = 32);

    // Stage 1 probes
    void probePCIConfig();
    void probeMMIO();
    void probeACPI();

    // Stage 2 & 3: Force power, LTR, ACPI _PS0/_OSC, Control Ring 0, Config Read/Write
    bool assertForcePower(bool enable);
    void configureLTR();
    void evalTDM0PS0();
    void evalTDM0PS3();
    uint16_t setPCIPowerStateD3(bool toD3);
    void negotiateUSB4OSC();
    IOBufferMemoryDescriptor *allocDMABuffer(size_t bytes, uint64_t *outPhys, void **outVirt);
    bool initControlRings();
    void reprogramControlRings();
    void stopControlRings();

    bool txControlPacket(uint8_t pdf, const uint32_t *beWords, uint32_t wordCount);
    void sendNotifyAck(uint64_t route);
    void sendPlugEventAck(uint64_t route, uint8_t port, bool unplug);
    void repostRxSlot(uint16_t idx);
    void handleAsyncPacket(uint8_t pdf, const uint32_t *beWords, uint32_t wordCount);
    bool cfgRead(uint64_t route, uint8_t space, uint8_t port, uint16_t offset,
                 uint8_t dwordCount, uint32_t *outHostDwords, uint32_t timeoutMs = 300,
                 uint8_t *outRespPort = nullptr);
    bool cfgWrite(uint64_t route, uint8_t space, uint8_t port, uint16_t offset,
                  uint8_t dwordCount, const uint32_t *hostDwords, uint32_t timeoutMs = 300);

    void dumpCapList(uint64_t route, uint8_t space, uint8_t port, uint8_t firstCap,
                     char *outBuf, size_t outBufLen,
                     uint8_t *outLaneCapOff = nullptr,
                     uint8_t *outAdapCapOff = nullptr,
                     uint8_t *outUsb4CapOff = nullptr);
    bool configureHostRouter(uint32_t sw[7], uint8_t upstreamPort);
    bool enumerateHostRouter();

    // Stage 3 & 4: Downstream Unlock, Router Setup, Lane Bonding, and PCIe Tunnel
    USB4PortSlot *findSlotByLanePort(uint8_t port);
    bool unlockHostPort(uint8_t port);
    bool usb4PortReset(USB4PortSlot *slot);
    void usb4PortSetConfigured(USB4PortSlot *slot, bool configured);
    bool waitForRouterBit(uint64_t route, uint16_t regOff, uint32_t mask, uint32_t expected, uint32_t timeoutMs);
    uint8_t calcLaneCredits(uint64_t route, uint8_t lanePort, bool bonded);
    bool enableLaneBonding(USB4PortSlot *slot, uint64_t dsRoute,
                           uint8_t dsLane0, uint8_t dsLane0Cap,
                           uint8_t dsLane1, uint8_t dsLane1Cap);
    bool programHop(uint64_t route, uint8_t inPort, uint16_t inHop,
                    uint16_t nextHop, uint8_t outPort, bool enable,
                    bool isLaneIngress, uint8_t initialCredits,
                    bool ingressFc, bool egressFc);
    bool deactivateHop(uint64_t route, uint8_t inPort, uint16_t inHop);
    void discoverTRPBridges();
    bool trpHasPciChildren(USB4PortSlot *slot);
    void ensureTRPLtrEnabled();
    bool resetEmptyTRPLtr(USB4PortSlot *slot, const char *reason, bool allowD3Bounce);
    bool findLiveTRPChildPciId(USB4PortSlot *slot, uint16_t *outVid, uint16_t *outDid, uint8_t *outRev);
    void shrinkEmptyTRPSubordinate(USB4PortSlot *excludeSlot);
    bool bringUpDownstreamPCIe(USB4PortSlot *slot);
    void tearDownDownstreamPCIe(USB4PortSlot *slot);

    // Stage 6: Native macOS System Information (SPThunderboltReporter) topology reporting
    uint64_t readRouterUID(uint64_t route, uint16_t vid, uint16_t did, bool allowCfgRead = true);
    void readLaneLinkCaps(uint64_t route, uint8_t port, uint8_t capOff,
                          uint32_t *supSpeed, uint32_t *supWidth,
                          uint32_t *curSpeed, uint32_t *curWidth);
    void bumpTbGeneration();
    void publishHostTbTopology(uint16_t vid, uint16_t did, uint8_t rev, uint8_t upPort, uint8_t hrVer);
    void publishDownstreamTbNode(USB4PortSlot *slot, uint64_t dsRoute,
                                 uint16_t dsVid, uint16_t dsDid, uint8_t dsRev,
                                 uint8_t dsVer, uint8_t dsUpPort, uint8_t dsLane0Cap,
                                 uint8_t dsLane1Port, uint8_t dsLane1Cap);
    void removeDownstreamTbNode(USB4PortSlot *slot);
    void teardownHostTbTopology();

    // MSI interrupt handling & event-driven watchdog
    bool setupInterrupts();
    void enableInterruptsHardware();
    void setRx0InterruptMask(bool enable);
    void scheduleWatchdog();
    void teardownInterrupts();
    uint32_t drainRxRing();
    static void interruptOccurred(OSObject *owner, IOInterruptEventSource *src, int count);
    static void hotPlugTimerFired(OSObject *owner, IOTimerEventSource *sender);
    static void pollTimerFired(OSObject *owner, IOTimerEventSource *sender);

public:
    bool init(OSDictionary *dict = nullptr) override;
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;
};

#endif // OPENUSB4_HPP
