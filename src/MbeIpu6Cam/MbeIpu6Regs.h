// SPDX-License-Identifier: MIT
// MbeIpu6Regs.h — Hardware register, ACPI SSDB/CLDB, INT3472, CPD, MMU,
// and IPU6EP ISYS/PSYS Buttress + SYSCOM definitions for Huawei MateBook E 2023 (DRR-WXX).

#pragma once

#include <stdint.h>

namespace mbeipu {

// ---- Intel IPU6EP (Alder Lake-U, PCI 00:05.0, 8086:465D) Buttress Registers (BAR0 + off) ----
constexpr uint32_t kIpu6BtrsWdt            = 0x008u;
constexpr uint32_t kIpu6BtrsCtrl           = 0x00Cu;
constexpr uint32_t kIpu6BtrsFwResetCtl     = 0x030u;
constexpr uint32_t kIpu6BtrsIsFreqCtl      = 0x034u;
constexpr uint32_t kIpu6BtrsPsFreqCtl      = 0x038u;
constexpr uint32_t kIpu6BtrsPwrState       = 0x05Cu;
constexpr uint32_t kIpu6BtrsFabricCtrl     = 0x068u;
constexpr uint32_t kIpu6BtrsFwSrcBaseLo    = 0x078u;
constexpr uint32_t kIpu6BtrsFwSrcBaseHi    = 0x07Cu;
constexpr uint32_t kIpu6BtrsFwSrcSize      = 0x080u;
constexpr uint32_t kIpu6BtrsCameraMask     = 0x084u;
constexpr uint32_t kIpu6BtrsFabricCmd      = 0x088u;
constexpr uint32_t kIpu6BtrsIsrStatus      = 0x090u;
constexpr uint32_t kIpu6BtrsIsrEnabledSts  = 0x094u;
constexpr uint32_t kIpu6BtrsIsrEnable      = 0x098u;
constexpr uint32_t kIpu6BtrsIsrClear       = 0x09Cu;
constexpr uint32_t kIpu6BtrsIu2CseDb0      = 0x100u;
constexpr uint32_t kIpu6BtrsIu2CseData0    = 0x104u;
constexpr uint32_t kIpu6BtrsIu2CseCsr      = 0x108u;
constexpr uint32_t kIpu6BtrsTswCtl         = 0x120u;
constexpr uint32_t kIpu6BtrsBootloaderSts  = 0x15Cu;
constexpr uint32_t kIpu6BtrsTscLo          = 0x164u;
constexpr uint32_t kIpu6BtrsTscHi          = 0x168u;
constexpr uint32_t kIpu6BtrsSecurityCtl    = 0x300u;
constexpr uint32_t kIpu6BtrsCse2IuDb0      = 0x304u;
constexpr uint32_t kIpu6BtrsCse2IuData0    = 0x308u;
constexpr uint32_t kIpu6BtrsCse2IuCsr      = 0x30Cu;
constexpr uint32_t kIpu6BtrsSku            = 0x314u;
constexpr uint32_t kIpu6BtrsSecurityTouch  = 0x318u;
constexpr uint32_t kIpu6BtrsFwBootParams0  = 0x4000u;

// Buttress bits
constexpr uint32_t kIpu6BtrsCtrlStallVc0   = (1u << 0);
constexpr uint32_t kIpu6BtrsCtrlStallVc1   = (1u << 1);

constexpr uint32_t kIpu6FwResetCtlStart    = (1u << 0);
constexpr uint32_t kIpu6FwResetCtlDone     = (1u << 1);

constexpr uint32_t kIpu6FreqCtlStart       = (1u << 31);
constexpr uint32_t kIpu6FreqCtlIccMax      = (0xFu << 16);
constexpr uint32_t kIpu6IsFreqCtlOnVal     = kIpu6FreqCtlStart | kIpu6FreqCtlIccMax | (0x10u << 8) | 0x08u;
constexpr uint32_t kIpu6PsFreqCtlOnVal     = kIpu6FreqCtlStart | kIpu6FreqCtlIccMax | (0x08u << 8) | 0x0Du;

constexpr uint32_t kIpu6PwrStateIsShift    = 3u;
constexpr uint32_t kIpu6PwrStateIsMask     = (3u << 3);
constexpr uint32_t kIpu6PwrStatePsShift    = 6u;
constexpr uint32_t kIpu6PwrStatePsMask     = (3u << 6);
constexpr uint32_t kIpu6PwrStateDnDone     = 0x0u;
constexpr uint32_t kIpu6PwrStateUpDone     = 0x3u;
constexpr uint32_t kIpu6PwrStateHhShift    = 11u;
constexpr uint32_t kIpu6PwrStateHhMask     = (3u << 11);
constexpr uint32_t kIpu6PwrStateHhDone     = 0x2u;
constexpr uint32_t kIpu6PwrStateHhErr      = 0x3u;

constexpr uint32_t kIpu6FabricStartTscSync = (1u << 0);
constexpr uint32_t kIpu6TswCtlSoftReset    = (1u << 8);

constexpr uint32_t kIpu6SecFwSecureMode    = (1u << 16);
constexpr uint32_t kIpu6SecFwSetupMask     = 0x1Fu;
constexpr uint32_t kIpu6SecFwSetupDone     = (1u << 0);
constexpr uint32_t kIpu6SecAuthDone        = (1u << 1);
constexpr uint32_t kIpu6SecAuthFailed      = (1u << 3);
constexpr uint32_t kIpu6BootloaderMagic    = 0xB00710ADu;

// Buttress ISR bits
constexpr uint32_t kIpu6IsrIsIrq           = (1u << 0);
constexpr uint32_t kIpu6IsrPsIrq           = (1u << 1);
constexpr uint32_t kIpu6IsrIpcDoneByCse    = (1u << 2);
constexpr uint32_t kIpu6IsrIpcFromCseWait  = (1u << 4);
constexpr uint32_t kIpu6IsrSaiViolation    = (1u << 11);
constexpr uint32_t kIpu6IsrIrqsEnable      = kIpu6IsrIpcFromCseWait | kIpu6IsrIpcDoneByCse |
                                             kIpu6IsrIsIrq | kIpu6IsrPsIrq;

// CSE IPC registers & commands
constexpr uint32_t kIpu6Iu2CseDb0Busy      = (1u << 31);
constexpr uint32_t kIpu6IpcBootLoad        = 1u;
constexpr uint32_t kIpu6IpcAuthRun         = 2u;
constexpr uint32_t kIpu6IpcBootLoadDone    = (1u << 0);
constexpr uint32_t kIpu6IpcAuthRunDone     = (1u << 1);
constexpr uint32_t kIpu6IpcNack            = 0x0F20u;
constexpr uint32_t kIpu6IpcNackMask        = 0xFFFFu;

constexpr uint32_t kIpu6CsrRstPhase1       = (1u << 0); // ENTRY
constexpr uint32_t kIpu6CsrRstPhase2       = (1u << 1); // EXIT
constexpr uint32_t kIpu6CsrQueryRstPhase   = (1u << 2); // QUERY
constexpr uint32_t kIpu6CsrAssertValidReq  = (1u << 3);
constexpr uint32_t kIpu6CsrAckValid        = (1u << 4);
constexpr uint32_t kIpu6CsrDeassertValid   = (1u << 5);

// ---- IPU6EP Unified BAR0 Subsystem Offsets ----
constexpr uint32_t kIpu6IsysIommu0Off      = 0x2E0000u;
constexpr uint32_t kIpu6IsysIommu1Off      = 0x2E0500u;
constexpr uint32_t kIpu6IsysIommuIOff      = 0x2E0A00u;

constexpr uint32_t kIpu6PsysIommu0Off      = 0x1B0000u;
constexpr uint32_t kIpu6PsysIommu1Off      = 0x1B0700u;
constexpr uint32_t kIpu6PsysIommu1ROff     = 0x1B0E00u;
constexpr uint32_t kIpu6PsysIommuIOff      = 0x1B1500u;

constexpr uint32_t kIpu6MmuRegTlbInv       = 0x00u;
constexpr uint32_t kIpu6MmuRegL1Phys       = 0x04u;
constexpr uint32_t kIpu6MmuRegInfo         = 0x08u;
constexpr uint32_t kIpu6MmuL1StreamOff     = 0x0Cu;
constexpr uint32_t kIpu6MmuL2StreamOff     = 0x4Cu;
constexpr uint32_t kIpu6PsysMmu1wL2Off     = 0x8Cu;
constexpr uint32_t kIpu6MmuInfoDestIosf    = (1u << 9);

constexpr uint32_t kIpu6IsysDmemOff        = 0x200000u;
constexpr uint32_t kIpu6IsysSpcOff         = 0x210000u;
constexpr uint32_t kIpu6PkgDirImrOffset    = 0x40u;

constexpr uint32_t kIpu6SpcStatusStart     = (1u << 1);
constexpr uint32_t kIpu6SpcStatusRun       = (1u << 3);
constexpr uint32_t kIpu6SpcStatusReady     = (1u << 5);
constexpr uint32_t kIpu6SpcIcacheInv       = (1u << 12);

// ISYS CSI2 top & UNISPART IRQ + CDC thresholds
constexpr uint32_t kIpu6IsysCsiCtrl0Edge   = 0x238200u;
constexpr uint32_t kIpu6IsysCsiCtrl0Mask   = 0x238204u;
constexpr uint32_t kIpu6IsysCsiCtrl0Status = 0x238208u;
constexpr uint32_t kIpu6IsysCsiCtrl0Clear  = 0x23820Cu;
constexpr uint32_t kIpu6IsysCsiCtrl0Enable = 0x238210u;
constexpr uint32_t kIpu6IsysCsiCtrl0Lnp    = 0x238214u;

constexpr uint32_t kIpu6IsysUnispEdge      = 0x27C000u;
constexpr uint32_t kIpu6IsysUnispMask      = 0x27C004u;
constexpr uint32_t kIpu6IsysUnispStatus    = 0x27C008u;
constexpr uint32_t kIpu6IsysUnispClear     = 0x27C00Cu;
constexpr uint32_t kIpu6IsysUnispEnable    = 0x27C010u;
constexpr uint32_t kIpu6IsysUnispLnp       = 0x27C014u;
constexpr uint32_t kIpu6IsysCdcThreshold0  = 0x27C400u;
constexpr uint32_t kIpu6IsysSwIrqReg       = 0x27C414u;
constexpr uint32_t kIpu6IsysSwIrqMuxReg    = 0x27C418u;
constexpr uint32_t kIpu6IsysUnispIrqs      = (1u << 2) | (1u << 3) | (1u << 22);

// ---- SYSCOM Firmware Communication ABI ----
constexpr uint32_t kSyscomStateUninit      = 0x57A7E000u;
constexpr uint32_t kSyscomStateReady       = 0x57A7E001u;
constexpr uint32_t kSyscomStateInactive    = 0x57A7E002u;
constexpr uint32_t kSyscomCmdUninit        = 0x57A7F000u;
constexpr uint32_t kSyscomCmdInactive      = 0x57A7F001u;
constexpr uint32_t kTunitMagicPattern      = 0x5A5A5A5Au;

constexpr uint32_t kRegmemPkgDirAddr       = 0u;
constexpr uint32_t kRegmemTunitCfg         = 1u;
constexpr uint32_t kRegmemSyscomCmd        = 2u;
constexpr uint32_t kRegmemSyscomIrq        = 3u;
constexpr uint32_t kRegmemSyscomQprBase    = 4u;

struct __attribute__((packed)) Ipu6FwSysQueue {
	uint64_t host_address;
	uint32_t vied_address;
	uint32_t size;
	uint32_t token_size;
	uint32_t wr_reg;
	uint32_t rd_reg;
	uint32_t _align;
};
static_assert(sizeof(Ipu6FwSysQueue) == 32, "Ipu6FwSysQueue must be 32 bytes");

struct Ipu6FwSyscomConfig {
	uint32_t firmware_address;
	uint32_t num_input_queues;
	uint32_t num_output_queues;
	uint32_t input_queue;
	uint32_t output_queue;
	uint32_t specific_addr;
	uint32_t specific_size;
};
static_assert(sizeof(Ipu6FwSyscomConfig) == 28, "Ipu6FwSyscomConfig must be 28 bytes");

struct Ipu6FwIsysFwConfig {
	uint32_t num_gda_pages[16];
	uint32_t num_send_queues[3];
	uint32_t num_recv_queues[3];
};
static_assert(sizeof(Ipu6FwIsysFwConfig) == 88, "Ipu6FwIsysFwConfig must be 88 bytes");

// Token sizes matching ipu6-fw-isys.h
constexpr uint32_t kIsysProxySendTokSize   = 16u;
constexpr uint32_t kIsysSendTokSize        = 16u;
constexpr uint32_t kIsysProxyRecvTokSize   = 12u;
constexpr uint32_t kIsysRespTokSize        = 48u; // sizeof(ipu6_fw_isys_resp_info_abi): 8+16+8+8+4+4 = 48

// ---- ISYS CSI-2 RX & MCD D-PHY Registers (BAR0 + off) ----
constexpr uint32_t kIpu6McdPhyBase0        = 0x10000u; // PHY 0 (16 KiB)
constexpr uint32_t kIpu6CsiRegBase         = 0x220000u;
constexpr uint32_t kIpu6CsiPortStride      = 0x1000u;

constexpr uint32_t kCsiPortGpregSrst       = 0x000u;
constexpr uint32_t kCsiPortIrqCsiBase      = 0x080u;
constexpr uint32_t kCsiPortIrqSyncBase     = 0x0A0u;
constexpr uint32_t kCsiIrqEdgeOff          = 0x00u;
constexpr uint32_t kCsiIrqMaskOff          = 0x04u;
constexpr uint32_t kCsiIrqStatusOff        = 0x08u;
constexpr uint32_t kCsiIrqClearOff         = 0x0Cu;
constexpr uint32_t kCsiIrqEnableOff        = 0x10u;
constexpr uint32_t kCsiIrqLnpOff           = 0x14u;
constexpr uint32_t kCsiRxErrorIrqMask      = 0x000FFFFFu;

constexpr uint32_t kCsiPpi2CsiEnable       = 0x200u;
constexpr uint32_t kCsiPpi2CsiCfgIntf      = 0x204u;
constexpr uint32_t kCsiFeEnable            = 0x280u;
constexpr uint32_t kCsiFeMode              = 0x284u;
constexpr uint32_t kCsiFeMuxCtrl           = 0x288u;
constexpr uint32_t kCsiFeSyncCntrSel       = 0x290u;

// CSI HUB registers (offset from BAR0)
constexpr uint32_t kCsiHubPhyCtl0          = kIpu6CsiRegBase + 0x18008u;
constexpr uint32_t kCsiHubPhyStatus0       = kIpu6CsiRegBase + 0x1800Cu;
constexpr uint32_t kCsiHubPhyCtlPwrEn      = (1u << 0);
constexpr uint32_t kCsiHubPhyCtlReset      = (1u << 4);
constexpr uint32_t kCsiHubPhyStsPwrAck     = (1u << 0);
constexpr uint32_t kCsiHubPhyStsReady      = (1u << 4);
constexpr uint32_t kCsiHubDrvAccessPort0   = kIpu6CsiRegBase + 0x18018u;
constexpr uint32_t kCsiHubFwAccessPort0    = kIpu6CsiRegBase + 0x17000u;

// ---- ISYS Firmware Stream / Frame ABI (matches Linux 6.12 ipu6-fw-isys.h) ----
constexpr uint32_t kIsysMaxIpins           = 4u;
constexpr uint32_t kIsysMaxOpins           = 5u;
constexpr uint32_t kIsysBaseProxySendQ     = 0u;
constexpr uint32_t kIsysBaseDevSendQ       = 1u;
constexpr uint32_t kIsysBaseMsgSendQ       = 2u;
constexpr uint32_t kIsysBaseProxyRecvQ     = 0u;
constexpr uint32_t kIsysBaseMsgRecvQ       = 1u;

constexpr uint8_t  kMipiDtRaw10            = 0x2Bu;
constexpr uint8_t  kIsysPinTypeMipi        = 0u;
constexpr uint8_t  kIsysPinTypeRawSoc      = 3u;
constexpr uint8_t  kIsysFrameFmtRaw16      = 24u;
constexpr uint32_t kIsysRemapNone          = 0xE4u;
constexpr uint32_t kIsysSensorTypeStart    = 14u;

enum IsysSendType : uint16_t {
	kIsysSendStreamOpen            = 0,
	kIsysSendStreamStart           = 1,
	kIsysSendStreamStartAndCapture = 2,
	kIsysSendStreamCapture         = 3,
	kIsysSendStreamStop            = 4,
	kIsysSendStreamFlush           = 5,
	kIsysSendStreamClose           = 6,
};

enum IsysRespType : uint8_t {
	kIsysRespStreamOpenDone            = 0,
	kIsysRespStreamStartAck            = 1,
	kIsysRespStreamStartAndCaptureAck  = 2,
	kIsysRespStreamCaptureAck          = 3,
	kIsysRespStreamStopAck             = 4,
	kIsysRespStreamFlushAck            = 5,
	kIsysRespStreamCloseAck            = 6,
	kIsysRespPinDataReady              = 7,
	kIsysRespPinDataWatermark          = 8,
	kIsysRespFrameSof                  = 9,
	kIsysRespFrameEof                  = 10,
	kIsysRespStreamStartAndCaptureDone = 11,
	kIsysRespStreamCaptureDone         = 12,
	kIsysRespPinDataSkipped            = 13,
	kIsysRespStreamCaptureSkipped      = 14,
	kIsysRespFrameSofDiscarded         = 15,
	kIsysRespFrameEofDiscarded         = 16,
	kIsysRespStatsDataReady            = 17,
};

struct Ipu6FwIsysResolutionAbi {
	uint32_t width;
	uint32_t height;
};

struct Ipu6FwIsysOutputPinPayloadAbi {
	uint64_t out_buf_id;
	uint32_t addr;
	uint32_t compress;
};
static_assert(sizeof(Ipu6FwIsysOutputPinPayloadAbi) == 16, "OutputPinPayloadAbi must be 16 B");

struct Ipu6FwIsysOutputPinInfoAbi {
	Ipu6FwIsysResolutionAbi output_res;
	uint32_t stride;
	uint32_t watermark_in_lines;
	uint32_t payload_buf_size;
	uint32_t ts_offsets[4];
	uint32_t s2m_pixel_soc_pixel_remapping;
	uint32_t csi_be_soc_pixel_remapping;
	uint8_t  send_irq;
	uint8_t  input_pin_id;
	uint8_t  pt;
	uint8_t  ft;
	uint8_t  reserved;
	uint8_t  reserve_compression;
	uint8_t  snoopable;
	uint8_t  error_handling_enable;
	uint32_t sensor_type;
};
static_assert(sizeof(Ipu6FwIsysOutputPinInfoAbi) == 56, "OutputPinInfoAbi must be 56 B");

struct Ipu6FwIsysInputPinInfoAbi {
	Ipu6FwIsysResolutionAbi input_res;
	uint8_t dt;
	uint8_t mipi_store_mode;
	uint8_t bits_per_pix;
	uint8_t mapped_dt;
	uint8_t mipi_decompression;
	uint8_t crop_first_and_last_lines;
	uint8_t capture_mode;
	uint8_t reserved;
};
static_assert(sizeof(Ipu6FwIsysInputPinInfoAbi) == 16, "InputPinInfoAbi must be 16 B");

struct Ipu6FwIsysCroppingAbi {
	int32_t top_offset;
	int32_t left_offset;
	int32_t bottom_offset;
	int32_t right_offset;
};

struct Ipu6FwIsysStreamCfgDataAbi {
	Ipu6FwIsysCroppingAbi      crop;
	Ipu6FwIsysInputPinInfoAbi  input_pins[kIsysMaxIpins];
	Ipu6FwIsysOutputPinInfoAbi output_pins[kIsysMaxOpins];
	uint32_t compfmt;
	uint8_t  nof_input_pins;
	uint8_t  nof_output_pins;
	uint8_t  send_irq_sof_discarded;
	uint8_t  send_irq_eof_discarded;
	uint8_t  send_resp_sof_discarded;
	uint8_t  send_resp_eof_discarded;
	uint8_t  src;
	uint8_t  vc;
	uint8_t  isl_use;
	uint8_t  sensor_type;
	uint8_t  reserved;
	uint8_t  reserved2;
};
static_assert(sizeof(Ipu6FwIsysStreamCfgDataAbi) == 376, "StreamCfgDataAbi must be 376 B");

struct Ipu6FwIsysFrameBuffSetAbi {
	Ipu6FwIsysOutputPinPayloadAbi output_pins[kIsysMaxOpins];
	uint8_t send_irq_sof;
	uint8_t send_irq_eof;
	uint8_t send_irq_capture_ack;
	uint8_t send_irq_capture_done;
	uint8_t send_resp_sof;
	uint8_t send_resp_eof;
	uint8_t send_resp_capture_ack;
	uint8_t send_resp_capture_done;
	uint8_t reserved[8];
};
static_assert(sizeof(Ipu6FwIsysFrameBuffSetAbi) == 96, "FrameBuffSetAbi must be 96 B");

struct Ipu6FwIsysErrorInfoAbi {
	uint32_t error;
	uint32_t error_details;
};

struct Ipu6FwIsysRespInfoAbi {
	uint64_t                      buf_id;
	Ipu6FwIsysOutputPinPayloadAbi pin;
	Ipu6FwIsysErrorInfoAbi        error_info;
	uint32_t                      timestamp[2];
	uint8_t                       stream_handle;
	uint8_t                       type;
	uint8_t                       pin_id;
	uint8_t                       reserved;
	uint32_t                      reserved2;
};
static_assert(sizeof(Ipu6FwIsysRespInfoAbi) == kIsysRespTokSize, "RespInfoAbi must be 48 B");

struct Ipu6FwSendQueueToken {
	uint64_t buf_handle;
	uint32_t payload;
	uint16_t send_type;
	uint16_t stream_id;
};
static_assert(sizeof(Ipu6FwSendQueueToken) == kIsysSendTokSize, "SendQueueToken must be 16 B");

struct Ipu6FwProxySendQueueToken {
	uint32_t request_id;
	uint32_t region_index;
	uint32_t offset;
	uint32_t value;
};
static_assert(sizeof(Ipu6FwProxySendQueueToken) == kIsysProxySendTokSize, "ProxySendToken must be 16 B");

struct Ipu6FwProxyRespQueueToken {
	uint32_t request_id;
	uint32_t error;
	uint32_t error_details;
};
static_assert(sizeof(Ipu6FwProxyRespQueueToken) == kIsysProxyRecvTokSize, "ProxyRespToken must be 12 B");

// ---- CPD Signed Firmware Structures ----
constexpr uint32_t kCpdHdrMark             = 0x44504324u; // '$CPD'
constexpr uint64_t kPkgDirHdrMark          = 0x5F4955504B44525FULL; // '_IUPKDR_'
constexpr uint32_t kCpdMetaExtnTypeIunit   = 0x10u;
constexpr uint32_t kCpdMetaImgMainFw       = 2u;

struct __attribute__((packed)) Ipu6CpdHdr {
	uint32_t hdr_mark;
	uint32_t ent_cnt;
	uint8_t  hdr_ver;
	uint8_t  ent_ver;
	uint8_t  hdr_len;
};

struct __attribute__((packed)) Ipu6CpdEnt {
	uint8_t  name[12];
	uint32_t offset;
	uint32_t len;
	uint8_t  rsvd[4];
};
static_assert(sizeof(Ipu6CpdEnt) == 24, "Ipu6CpdEnt must be 24 bytes");

struct __attribute__((packed)) Ipu6CpdModuleDataHdr {
	uint32_t hdr_len;
	uint32_t endian;
	uint32_t fw_pkg_date;
	uint32_t hive_sdk_date;
	uint32_t compiler_date;
	uint32_t target_platform_type;
	uint8_t  sys_ver[11];
	uint8_t  fw_arch_ver[7];
	uint8_t  rsvd[2];
};
static_assert(sizeof(Ipu6CpdModuleDataHdr) == 44, "Ipu6CpdModuleDataHdr must be 44 bytes");

struct __attribute__((packed)) Ipu6CpdMetaExtn {
	uint32_t extn_type;
	uint32_t len;
	uint32_t img_type;
	uint8_t  rsvd[16];
};
static_assert(sizeof(Ipu6CpdMetaExtn) == 28, "Ipu6CpdMetaExtn must be 28 bytes");

struct __attribute__((packed)) Ipu6CpdMetaCmpnt {
	uint32_t id;
	uint32_t size;
	uint32_t ver;
	uint8_t  sha2_hash[48];
	uint32_t entry_point;
	uint32_t icache_base_offs;
	uint8_t  attrs[16];
};
static_assert(sizeof(Ipu6CpdMetaCmpnt) == 84, "Ipu6CpdMetaCmpnt must be 84 bytes");

// ---- Intel Alder Lake-P LPSS DesignWare I2C Registers (BAR0 + off) ----
constexpr uint32_t kDwCompTypeMagic        = 0x44570140u; // 'DW\x01@'

constexpr uint32_t kIcCon                  = 0x00u;
constexpr uint32_t kIcTar                  = 0x04u;
constexpr uint32_t kIcDataCmd              = 0x10u;
constexpr uint32_t kIcSsSclHcnt            = 0x14u;
constexpr uint32_t kIcSsSclLcnt            = 0x18u;
constexpr uint32_t kIcFsSclHcnt            = 0x1Cu;
constexpr uint32_t kIcFsSclLcnt            = 0x20u;
constexpr uint32_t kIcIntrMask             = 0x30u;
constexpr uint32_t kIcRawIntrStat          = 0x34u;
constexpr uint32_t kIcClrIntr              = 0x40u;
constexpr uint32_t kIcClrTxAbrt            = 0x54u;
constexpr uint32_t kIcEnable               = 0x6Cu;
constexpr uint32_t kIcStatus               = 0x70u;
constexpr uint32_t kIcTxflr                = 0x74u;
constexpr uint32_t kIcRxflr                = 0x78u;
constexpr uint32_t kIcSdaHold              = 0x7Cu;
constexpr uint32_t kIcTxAbrtSource         = 0x80u;
constexpr uint32_t kIcEnableStatus         = 0x9Cu;
constexpr uint32_t kIcCompType             = 0xFCu;

constexpr uint32_t kLpssClockParams        = 0x200u;
constexpr uint32_t kLpssResets             = 0x204u;
constexpr uint32_t kLpssCaps               = 0x2FCu;

constexpr uint32_t kIcConMaster            = 0x01u;
constexpr uint32_t kIcConSpeedStd          = 0x02u; // 100 kHz
constexpr uint32_t kIcConSpeedFast         = 0x04u; // 400 kHz
constexpr uint32_t kIcConRestartEn         = 0x20u;
constexpr uint32_t kIcConSlaveDisable      = 0x40u;

constexpr uint32_t kIcCmdRead              = (1u << 8);
constexpr uint32_t kIcCmdStop              = (1u << 9);
constexpr uint32_t kIcCmdRestart           = (1u << 10);

constexpr uint32_t kIcStatusTfnf           = (1u << 1);
constexpr uint32_t kIcStatusTfe            = (1u << 2);
constexpr uint32_t kIcStatusRfne           = (1u << 3);
constexpr uint32_t kIcStatusMstAct         = (1u << 5);
constexpr uint32_t kIcIntrTxAbrt           = (1u << 6);

// Intel Alder Lake-P LPSS I2C PCI Device IDs (VID = 0x8086)
constexpr uint16_t kAdlI2cDid[8] = {
	0x51E8u, // I2C0 (00:15.0) - Audio FS2119 (do not disturb!)
	0x51E9u, // I2C1 (00:15.1)
	0x51EAu, // I2C2 (00:15.2)
	0x51EBu, // I2C3 (00:15.3)
	0x51C5u, // I2C4 (00:19.0)
	0x51C6u, // I2C5 (00:19.1)
	0x51D8u, // I2C6 (00:10.0)
	0x51D9u, // I2C7 (00:10.1)
};

// ---- INT3472 Discrete Control Logic Definitions ----
constexpr uint8_t kInt3472GpioReset        = 0x00u;
constexpr uint8_t kInt3472GpioPowerdown    = 0x01u;
constexpr uint8_t kInt3472GpioPowerEnable  = 0x0Bu;
constexpr uint8_t kInt3472GpioClkEnable    = 0x0Cu;
constexpr uint8_t kInt3472GpioPrivacyLed   = 0x0Du;

struct __attribute__((packed)) Int3472Cldb {
	uint8_t version;
	uint8_t control_logic_type; // 1 = DISCRETE (CRD-D)
	uint8_t control_logic_id;
	uint8_t sensor_card_sku;
	uint8_t reserved[10];
	uint8_t clock_source;       // offset 0x0E: IMGCLK index (0..5)
	uint8_t reserved2[17];
};
static_assert(sizeof(Int3472Cldb) == 0x20, "Int3472Cldb must be 32 bytes");

struct __attribute__((packed)) IpuSensorSsdb {
	uint8_t  version;
	uint8_t  sku;
	uint8_t  guid_csi2[16];
	uint8_t  devfunction;
	uint8_t  bus;
	uint32_t dphylinkenfuses;
	uint32_t clockdiv;
	uint8_t  link;
	uint8_t  lanes;
	uint32_t csiparams[10];
	uint32_t maxlanespeed;
	uint8_t  sensorcalibfileidx;
	uint8_t  sensorcalibfileidxInMBZ[3];
	uint8_t  romtype;
	uint8_t  vcmtype;
	uint8_t  platforminfo;
	uint8_t  platformsubinfo;
	uint8_t  flash;
	uint8_t  privacyled;
	uint8_t  degree;
	uint8_t  mipilinkdefined;
	uint32_t mclkspeed;
	uint8_t  controllogicid;
	uint8_t  reserved1[3];
	uint8_t  mclkport;
	uint8_t  reserved2[13];
};
static_assert(sizeof(IpuSensorSsdb) == 0x6C, "IpuSensorSsdb must be 108 bytes");

// ---- Sensor Chip ID Constants ----
constexpr uint16_t kHi846RegChipIdL        = 0x0F16u;
constexpr uint16_t kHi846RegChipIdH        = 0x0F17u;
constexpr uint16_t kHi846ExpectedChipId    = 0x0846u;

constexpr uint16_t kS5k3l6RegChipId        = 0x0000u;
constexpr uint16_t kS5k3l6RegRevision      = 0x0002u;
constexpr uint16_t kS5k3l6ExpectedChipId   = 0x30C6u;

} // namespace mbeipu
