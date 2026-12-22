#ifndef USB4_REGS_HPP
#define USB4_REGS_HPP

#include <stdint.h>
#include <stddef.h>

// Intel integrated Thunderbolt 4 / USB4 SW CM NHI & TRP platform table
// Verified against Linux drivers/thunderbolt/nhi.h, coreboot pci_ids.h, and pci.ids.
// Note: 10th Gen Ice Lake (8a17/8a0d) is intentionally excluded because Apple's native
// IOThunderboltFamily.kext already supports those controllers.
#define USB4_PCI_VENDOR_INTEL       0x8086

struct USB4PlatformEntry {
    uint16_t    vendorId;
    uint16_t    nhiDid;       // PCI NHI Device ID
    uint16_t    trpDid0;      // Paired Thunderbolt PCIe Root Port slot 0 (TRP0 / TRP2)
    uint16_t    trpDid1;      // Paired Thunderbolt PCIe Root Port slot 1 (TRP1 / TRP3)
    uint16_t    hrSwitchDid;  // Host Router ROUTER_CS_0 DID (0 if same as nhiDid)
    const char *modelName;    // Human-readable name for logs & System Information
};

static constexpr USB4PlatformEntry kUSB4PlatformTable[] = {
    // Tiger Lake (11th Gen)
    { USB4_PCI_VENDOR_INTEL, 0x9a1b, 0x9a23, 0x9a25, 0x0000, "Tiger Lake USB4 Host Router" },
    { USB4_PCI_VENDOR_INTEL, 0x9a1d, 0x9a27, 0x9a29, 0x0000, "Tiger Lake USB4 Host Router" },
    { USB4_PCI_VENDOR_INTEL, 0x9a1f, 0x9a2b, 0x9a2d, 0x0000, "Tiger Lake-H USB4 Host Router" },
    { USB4_PCI_VENDOR_INTEL, 0x9a21, 0x9a2f, 0x9a31, 0x0000, "Tiger Lake-H USB4 Host Router" },

    // Alder Lake (12th Gen) — verified on i7-12700H (0x463e)
    { USB4_PCI_VENDOR_INTEL, 0x463e, 0x466e, 0x463f, 0x0000, "Alder Lake USB4 Host Router" },
    { USB4_PCI_VENDOR_INTEL, 0x466d, 0x462f, 0x461f, 0x0000, "Alder Lake USB4 Host Router" },

    // Raptor Lake (13th/14th Gen)
    { USB4_PCI_VENDOR_INTEL, 0xa73e, 0xa76e, 0xa73f, 0x0000, "Raptor Lake USB4 Host Router" },
    { USB4_PCI_VENDOR_INTEL, 0xa76d, 0xa72f, 0xa71f, 0x0000, "Raptor Lake USB4 Host Router" },

    // Meteor Lake / Arrow Lake-S/H (shared IOE tile) — verified on Z890 Core Ultra 7 265K (0x7ec2)
    { USB4_PCI_VENDOR_INTEL, 0x7eb2, 0x7eb4, 0x7eb5, 0x0000, "Meteor Lake-M USB4 Host Router" },
    { USB4_PCI_VENDOR_INTEL, 0x7ec2, 0x7ec4, 0x7ec5, 0x0000, "Meteor Lake / Arrow Lake USB4 Host Router" },
    { USB4_PCI_VENDOR_INTEL, 0x7ec3, 0x7ec6, 0x7ec7, 0x0000, "Meteor Lake / Arrow Lake USB4 Host Router" },

    // Lunar Lake-M (Core Ultra 200V) — verified on H3C MegaBook 14 Core Ultra 5 228V (0xa833)
    { USB4_PCI_VENDOR_INTEL, 0xa833, 0xa84e, 0xa84f, 0xa000, "Lunar Lake USB4 Host Router" },
    { USB4_PCI_VENDOR_INTEL, 0xa834, 0xa860, 0xa837, 0xa000, "Lunar Lake USB4 Host Router" },

    // Panther Lake (Core Ultra Series 3)
    { USB4_PCI_VENDOR_INTEL, 0xe333, 0xe34e, 0xe34f, 0x0000, "Panther Lake-M USB4 Host Router" },
    { USB4_PCI_VENDOR_INTEL, 0xe334, 0xe360, 0xe337, 0x0000, "Panther Lake-M USB4 Host Router" },
    { USB4_PCI_VENDOR_INTEL, 0xe433, 0xe44e, 0xe44f, 0x0000, "Panther Lake-P USB4 Host Router" },
    { USB4_PCI_VENDOR_INTEL, 0xe434, 0xe460, 0xe437, 0x0000, "Panther Lake-P USB4 Host Router" },
};

static inline const USB4PlatformEntry *usb4FindPlatformByNhi(uint16_t vendorId, uint16_t nhiDid) {
    for (size_t i = 0; i < sizeof(kUSB4PlatformTable) / sizeof(kUSB4PlatformTable[0]); i++) {
        if (kUSB4PlatformTable[i].vendorId == vendorId && kUSB4PlatformTable[i].nhiDid == nhiDid) {
            return &kUSB4PlatformTable[i];
        }
    }
    return nullptr;
}

static inline const char *usb4LookupHostRouterName(uint16_t vendorId, uint16_t switchDid) {
    if (vendorId != USB4_PCI_VENDOR_INTEL && vendorId != 0x8087U) {
        return nullptr;
    }
    for (size_t i = 0; i < sizeof(kUSB4PlatformTable) / sizeof(kUSB4PlatformTable[0]); i++) {
        if ((kUSB4PlatformTable[i].hrSwitchDid != 0 && kUSB4PlatformTable[i].hrSwitchDid == switchDid) ||
            kUSB4PlatformTable[i].nhiDid == switchDid) {
            return kUSB4PlatformTable[i].modelName;
        }
    }
    return nullptr;
}

// Intel Ice Lake+ (incl. Lunar Lake) NHI PCI Config Space offsets
#define NHI_CFG_VS_CAP_9            0xc8    // BIT(31) = FW_READY
#define NHI_CFG_VS_CAP_10           0xcc
#define NHI_CFG_VS_CAP_11           0xd0
#define NHI_CFG_VS_CAP_15           0xe0
#define NHI_CFG_VS_CAP_16           0xe4
#define NHI_CFG_VS_CAP_18           0xec
#define NHI_CFG_VS_CAP_19           0xf0
#define NHI_CFG_VS_CAP_22           0xfc    // BIT(1) = FORCE_POWER, [31:24] = DMA_DELAY

#define VS_CAP_9_FW_READY           (1U << 31)
#define VS_CAP_22_FORCE_POWER       (1U << 1)
#define VS_CAP_22_DMA_DELAY_SHIFT   24
#define VS_CAP_22_DMA_DELAY_MASK    0xff000000U

// USB4 Host Interface (NHI) BAR0 MMIO register offsets (Linux nhi_regs.h / USB4HI)
#define NHI_REG_TX_RING_BASE        0x00000 // 16 bytes per ring
#define NHI_REG_RX_RING_BASE        0x08000 // 16 bytes per ring
#define NHI_REG_TX_OPTIONS_BASE     0x19800 // 32 bytes per ring
#define NHI_REG_RX_OPTIONS_BASE     0x29800 // 32 bytes per ring
#define NHI_REG_RING_NOTIFY_BASE    0x37800 // Clear-on-read notify status (TX, RX, RX-ovf)
#define NHI_REG_RING_INTERRUPT_BASE 0x38200 // Interrupt mask (TX[0..h-1], RX[h..2h-1])
#define NHI_REG_INT_THROTTLING_RATE 0x38c00
#define NHI_REG_HOP_COUNT           0x39640 // [10:0] = hop/ring count, [23:16] = USB4HI version
#define NHI_REG_DMA_MISC            0x39864 // BIT(2) = INT_AUTO_CLEAR
#define NHI_REG_RESET               0x39898 // BIT(0) = HRR (USB4 v2+)
#define NHI_REG_OUTMAIL_CMD         0x3990c // [11:8] = OPMODE
#define NHI_REG_FW_STS              0x39944 // BIT(31) = NVM_AUTH_DONE
#define NHI_BAR0_MIN_LEN            0x39a00

#define NHI_REG_HOP_COUNT_MASK      0x000007ffU
#define NHI_REG_FW_STS_NVM_AUTH     (1U << 31)
#define NHI_REG_FW_STS_CIO_RESET    (1U << 30)
#define NHI_REG_FW_STS_ICM_EN_CPU   (1U << 2)
#define NHI_REG_FW_STS_ICM_EN_INV   (1U << 1)
#define NHI_REG_FW_STS_ICM_EN       (1U << 0)

// Ring option register flags
#define NHI_RING_FLAG_ISOCH         (1U << 27)
#define NHI_RING_FLAG_E2E_FC        (1U << 28)
#define NHI_RING_FLAG_NO_SNOOP      (1U << 29)
#define NHI_RING_FLAG_RAW           (1U << 30)
#define NHI_RING_FLAG_ENABLE        (1U << 31)

// Ring descriptor flags (bits [31:20] of DWORD 2 of ring_desc)
#define NHI_DESC_FLAG_ISOCH         0x001U
#define NHI_DESC_FLAG_COMPLETED     0x002U
#define NHI_DESC_FLAG_POSTED        0x004U
#define NHI_DESC_FLAG_INTERRUPT     0x008U

// Hardware 16-byte DMA ring descriptor (little-endian in host memory)
struct __attribute__((packed)) NHIRingDesc {
    uint64_t phys;
    uint32_t meta; // [11:0]=length, [15:12]=eof, [19:16]=sof, [31:20]=flags
    uint32_t time; // write 0
};
static_assert(sizeof(NHIRingDesc) == 16, "NHIRingDesc must be 16 bytes");

static inline uint32_t nhiMakeDescMeta(uint32_t length, uint8_t eof, uint8_t sof, uint16_t flags) {
    return (length & 0xfffU)
         | ((static_cast<uint32_t>(eof) & 0xfU) << 12)
         | ((static_cast<uint32_t>(sof) & 0xfU) << 16)
         | ((static_cast<uint32_t>(flags) & 0xfffU) << 20);
}

static inline uint32_t nhiDescLength(uint32_t meta) { return meta & 0xfffU; }
static inline uint8_t  nhiDescEOF(uint32_t meta)    { return static_cast<uint8_t>((meta >> 12) & 0xfU); }
static inline uint8_t  nhiDescSOF(uint32_t meta)    { return static_cast<uint8_t>((meta >> 16) & 0xfU); }
static inline uint16_t nhiDescFlags(uint32_t meta)  { return static_cast<uint16_t>((meta >> 20) & 0xfffU); }

// USB4 Router Configuration Space offsets (in dwords)
#define USB4_ROUTER_CS_0            0x00
#define USB4_ROUTER_CS_1            0x01
#define USB4_ROUTER_CS_2            0x02
#define USB4_ROUTER_CS_3            0x03
#define USB4_ROUTER_CS_4            0x04
#define USB4_ROUTER_CS_5            0x05
#define USB4_ROUTER_CS_6            0x06
#define USB4_ROUTER_CS_7            0x07
#define USB4_ROUTER_CS_8            0x08

#define USB4_ROUTER_CS_3_V          (1U << 31)  // Valid / Enabled
#define USB4_ROUTER_CS_5_CNS        (1U << 23)  // TBT3 Not Supported by CM
#define USB4_ROUTER_CS_5_PTO        (1U << 24)  // PCIe Tunneling On
#define USB4_ROUTER_CS_5_UTO        (1U << 25)  // USB3 Tunneling On
#define USB4_ROUTER_CS_5_HCO        (1U << 26)  // Host Controller On
#define USB4_ROUTER_CS_5_CV         (1U << 31)  // Configuration Valid
#define USB4_ROUTER_CS_6_TNS        (1U << 1)   // TBT3 Not Supported
#define USB4_ROUTER_CS_6_HCI        (1U << 18)  // Host Controller Implemented
#define USB4_ROUTER_CS_6_RR         (1U << 24)  // Router Ready
#define USB4_ROUTER_CS_6_CR         (1U << 25)  // Configuration Ready

#define USB4_VERSION_1_0            0x10U
#define USB4_VERSION_2_0            0x20U

// Adapter Configuration Space offsets & bits
#define USB4_ADP_CS_4               0x04
#define USB4_ADP_CS_4_NFC_MASK      0x000003ffU
#define USB4_ADP_CS_4_TOTAL_SHIFT   20
#define USB4_ADP_CS_4_TOTAL_MASK    0x3ff00000U
#define USB4_ADP_CS_4_LCK           (1U << 31)

// Lane Adapter Capability (Cap ID 0x01)
#define USB4_LANE_ADP_CS_0          0x00
#define USB4_LANE_ADP_CS_1          0x01
#define USB4_LANE_TARGET_W_SHIFT    4
#define USB4_LANE_TARGET_W_MASK     (0x3U << 4)
#define USB4_LANE_TARGET_W_DUAL     0x3U
#define USB4_LANE_CS_1_LD           (1U << 14)  // Link Disable
#define USB4_LANE_CS_1_LB           (1U << 15)  // Lane Bonding

// USB4 Port Capability (Cap ID 0x06, e.g. offset 0x9c on Host Router Lane 0)
#define USB4_PORT_CS_18             0x12
#define USB4_PORT_CS_18_BE          (1U << 8)   // Bonding Enabled
#define USB4_PORT_CS_18_TCM         (1U << 9)   // TBT3-Compatible Mode
#define USB4_PORT_CS_18_CPS         (1U << 10)  // CLx Supported
#define USB4_PORT_CS_19             0x13
#define USB4_PORT_CS_19_DPR         (1U << 0)   // Downstream Port Reset (drives SBTX low, USB4 §6.9)
#define USB4_PORT_CS_19_PC          (1U << 3)   // Port Configured
#define USB4_PORT_CS_19_PID         (1U << 4)   // Prevent Illegal Disconnect

// PCIe Protocol Adapter Capability (Cap ID 0x04)
#define USB4_ADP_PCIE_CS_0          0x00
#define USB4_ADP_PCIE_CS_0_PE       (1U << 31)  // Path Enable

// PCIe Tunnel HopID & QoS (matches Linux drivers/thunderbolt/tunnel.c)
#define USB4_PCI_HOPID              8U
#define USB4_PCI_PRIORITY           3U
#define USB4_PCI_WEIGHT             1U
#define USB4_MIN_PCIE_CREDITS       6U

// Build/update Path Configuration Space (TB_CFG_HOPS) 2-DWORD entry
// DW0: [10:0]=next_hop, [16:11]=out_port, [23:17]=initial_credits, [24]=pmps, [30:25]=0, [31]=enable
// DW1: [3:0]=weight, [7:4]=0, [10:8]=priority, [11]=drop, [22:12]=counter, [23]=cnt_en,
//      [24]=ing_fc, [25]=egr_fc, [26]=ing_sb, [27]=egr_sb, [28]=pending, [31:29]=0
static inline void usb4BuildHopEntry(uint32_t hop[2],
                                     uint16_t nextHop,
                                     uint8_t outPort,
                                     bool enable,
                                     bool isLaneIngress,
                                     uint8_t initialCredits,
                                     bool ingressFc,
                                     bool egressFc) {
    uint32_t dw0 = hop[0];
    uint32_t dw1 = hop[1];

    // Preserve initial_credits on USB4 protocol adapters (per USB4 spec & Linux path.c)
    uint32_t credits = isLaneIngress ? (static_cast<uint32_t>(initialCredits) & 0x7fU)
                                     : ((dw0 >> 17) & 0x7fU);
    dw0 = (static_cast<uint32_t>(nextHop) & 0x7ffU)
        | ((static_cast<uint32_t>(outPort) & 0x3fU) << 11)
        | (credits << 17)
        | (enable ? (1U << 31) : 0U);

    uint32_t ingFcBit = isLaneIngress ? (ingressFc ? (1U << 24) : 0U) : (dw1 & (1U << 24));
    uint32_t ingSbBit = isLaneIngress ? 0U : (dw1 & (1U << 26));
    dw1 = (USB4_PCI_WEIGHT & 0xfU)
        | ((USB4_PCI_PRIORITY & 0x7U) << 8)
        | ingFcBit
        | (egressFc ? (1U << 25) : 0U)
        | ingSbBit;

    hop[0] = dw0;
    hop[1] = dw1;
}

// USB4 Control Packet PDF types (enum tb_cfg_pkg_type)
enum USB4CfgPkgType : uint8_t {
    kUSB4PkgRead        = 1,
    kUSB4PkgWrite       = 2,
    kUSB4PkgError       = 3,
    kUSB4PkgNotifyAck   = 4,
    kUSB4PkgEvent       = 5,
    kUSB4PkgXDomainReq  = 6,
    kUSB4PkgXDomainResp = 7,
    kUSB4PkgOverride    = 8,
    kUSB4PkgReset       = 9,
    kUSB4PkgIcmEvent    = 10,
    kUSB4PkgIcmCmd      = 11,
    kUSB4PkgIcmResp     = 12,
};

// USB4 Configuration Spaces (enum tb_cfg_space)
enum USB4CfgSpace : uint8_t {
    kUSB4SpaceHops      = 0,
    kUSB4SpacePort      = 1,
    kUSB4SpaceSwitch    = 2,
    kUSB4SpaceCounters  = 3,
};

// USB4 Port / Adapter Types (enum tb_port_type)
enum USB4PortType : uint32_t {
    kUSB4PortInactive   = 0x000000,
    kUSB4PortLane       = 0x000001,
    kUSB4PortNHI        = 0x000002,
    kUSB4PortEthernet   = 0x000101,
    kUSB4PortSATA       = 0x000102,
    kUSB4PortDPIn       = 0x0e0101,
    kUSB4PortDPOut      = 0x0e0102,
    kUSB4PortPCIeDown   = 0x100101,
    kUSB4PortPCIeUp     = 0x100102,
    kUSB4PortUSB3Down   = 0x200101,
    kUSB4PortUSB3Up     = 0x200102,
};

static inline const char *usb4PortTypeName(uint32_t type) {
    switch (type) {
        case kUSB4PortInactive: return "INACTIVE";
        case kUSB4PortLane:     return "LANE";
        case kUSB4PortNHI:      return "NHI";
        case kUSB4PortEthernet: return "ETH";
        case kUSB4PortSATA:     return "SATA";
        case kUSB4PortDPIn:     return "DP_IN";
        case kUSB4PortDPOut:    return "DP_OUT";
        case kUSB4PortPCIeDown: return "PCIE_DOWN";
        case kUSB4PortPCIeUp:   return "PCIE_UP";
        case kUSB4PortUSB3Down: return "USB3_DOWN";
        case kUSB4PortUSB3Up:   return "USB3_UP";
        default:                return "OTHER";
    }
}

static inline const char *usb4LaneStateName(uint32_t state) {
    switch (state) {
        case 0:  return "DISABLED";
        case 1:  return "TRAINING";
        case 2:  return "CL0";
        case 3:  return "TX_CL0s";
        case 4:  return "RX_CL0s";
        case 5:  return "CL1";
        case 6:  return "CL2";
        case 7:  return "CLd";
        default: return "UNK";
    }
}

// Castagnoli CRC-32C (polynomial 0x82f63b78 reflected), matching Linux ~crc32c(~0, data, len)
static inline uint32_t usb4Crc32c(const uint8_t *data, size_t len) {
    uint32_t crc = 0xffffffffU;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            uint32_t mask = -(crc & 1U);
            crc = (crc >> 1) ^ (0x82f63b78U & mask);
        }
    }
    return ~crc;
}

#endif // USB4_REGS_HPP
