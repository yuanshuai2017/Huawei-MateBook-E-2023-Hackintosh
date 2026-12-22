// SPDX-License-Identifier: MIT
// MbeIshProto.h — Pure C++17 Intel ISH (Alder Lake-P 8086:51FC) IPC, ISHTP, HBM,
// HOSTIF-HID protocol definitions, dynamic HID Sensor (Usage Page 0x20) Report
// Descriptor parser, Feature Report RMW patcher, and Input Report decoder.
// Zero kernel dependencies so every piece can be unit-tested on the host with ASan/UBSan.

#ifndef MBE_ISH_PROTO_H
#define MBE_ISH_PROTO_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace mbeish {

// ---- Intel ISH PCI & MMIO Register Offsets (BXT / CNL / TGL / ADL-P) ----
constexpr uint16_t kIntelVendorId     = 0x8086u;
constexpr uint16_t kIshAdlPDeviceId   = 0x51FCu;

constexpr uint32_t kRegPimrBxt        = 0x0008u; // Peripheral Interrupt Mask Register
constexpr uint32_t kRegPisrBxt        = 0x000Cu; // Peripheral Interrupt Status Register
constexpr uint32_t kRegFwSts          = 0x0034u; // ISH Host Firmware Status
constexpr uint32_t kRegHostComm       = 0x0038u; // Host Communication Register
constexpr uint32_t kRegIshRst         = 0x0044u; // Reset Register
constexpr uint32_t kRegHost2IshDrbl   = 0x0048u; // Inbound Doorbell (Host -> ISH)
constexpr uint32_t kRegIsh2HostDrbl   = 0x0054u; // Outbound Doorbell (ISH -> Host)
constexpr uint32_t kRegIsh2HostMsg    = 0x0060u; // ISH -> Host Message Window (128 B)
constexpr uint32_t kRegHost2IshMsg    = 0x00E0u; // Host -> ISH Message Window (128 B)
constexpr uint32_t kRegIshRmp2        = 0x0368u; // REMAP2 DMA Enable (D3 RCR)
constexpr uint32_t kRegMinMapSize     = 0x0400u;

// ---- Register Bitmasks ----
constexpr uint32_t kPimrIntEnBitBxt          = (1u << 0);
constexpr uint32_t kPimrHost2IshBusyClrMask  = (1u << 8);
constexpr uint32_t kPisrIsh2HostBitBxt       = (1u << 0);

constexpr uint32_t kHostCommIlupBit          = (1u << 0);
constexpr uint32_t kHostCommBusyReadingBit   = (1u << 6);
constexpr uint32_t kHostCommReadyBit         = (1u << 7);

constexpr uint32_t kFwStsIlupBit             = (1u << 0);
constexpr uint32_t kFwStsIshtpReadyBit       = (1u << 1);
constexpr uint32_t kFwStsStateShift          = 12u;
constexpr uint32_t kFwStsStateMask           = 0x0000F000u;
constexpr uint32_t kFwStsInDmaMask           = 0x000F0000u;

constexpr uint32_t kRmp2DmaEnabled           = 0x00000001u;

constexpr uint32_t kDrblBusyBit              = (1u << 31);
constexpr uint32_t kDrblLenMask              = 0x03FFu;
constexpr uint32_t kDrblProtoShift           = 10u;
constexpr uint32_t kDrblProtoMask            = 0x0Fu;
constexpr uint32_t kDrblMngCmdShift          = 16u;
constexpr uint32_t kDrblMngCmdMask           = 0x0Fu;

constexpr size_t   kIpcMsgMaxSize            = 128u;
constexpr size_t   kIshtpMtu                 = kIpcMsgMaxSize - 4u; // 124 B payload per IPC fragment

// ---- IPC Protocols & Management Commands ----
constexpr uint32_t kIpcProtoIshtp            = 1u;
constexpr uint32_t kIpcProtoMng              = 3u;

constexpr uint32_t kMngRxCmplEnable          = 0u;
constexpr uint32_t kMngRxCmplDisable         = 1u;
constexpr uint32_t kMngRxCmplIndication      = 2u;
constexpr uint32_t kMngResetNotify           = 3u;
constexpr uint32_t kMngResetNotifyAck        = 4u;
constexpr uint32_t kMngSyncFwClock           = 5u;

constexpr uint32_t kFwStateAfterReset        = 0u;
constexpr uint32_t kFwStateWaitForHost       = 4u;
constexpr uint32_t kFwStateStartKernelDma    = 5u;
constexpr uint32_t kFwStateFwRunning         = 7u;
constexpr uint32_t kFwStateSensorAppLoaded   = 8u;
constexpr uint32_t kFwStateSensorAppRunning  = 15u;

static inline uint32_t fwStsState(uint32_t fwsts) {
	return (fwsts & kFwStsStateMask) >> kFwStsStateShift;
}

static inline bool fwStsIsReady(uint32_t fwsts) {
	return (fwsts & (kFwStsIlupBit | kFwStsIshtpReadyBit)) ==
	       (kFwStsIlupBit | kFwStsIshtpReadyBit);
}

static inline uint32_t ipcBuildHeader(uint32_t length, uint32_t protocol, bool busy = true) {
	return (busy ? kDrblBusyBit : 0u) |
	       ((protocol & kDrblProtoMask) << kDrblProtoShift) |
	       (length & kDrblLenMask);
}

static inline uint32_t ipcBuildMngMsg(uint32_t mngCmd, uint32_t length) {
	return kDrblBusyBit |
	       (kIpcProtoMng << kDrblProtoShift) |
	       ((mngCmd & kDrblMngCmdMask) << kDrblMngCmdShift) |
	       (length & kDrblLenMask);
}

static inline uint32_t drblLength(uint32_t drbl) { return drbl & kDrblLenMask; }
static inline uint32_t drblProtocol(uint32_t drbl) { return (drbl >> kDrblProtoShift) & kDrblProtoMask; }
static inline uint32_t drblMngCmd(uint32_t drbl) { return (drbl >> kDrblMngCmdShift) & kDrblMngCmdMask; }
static inline bool drblIsBusy(uint32_t drbl) { return (drbl & kDrblBusyBit) != 0u; }

// ---- ISHTP & HBM Protocol Definitions ----
constexpr uint8_t kHbmMajorVersion           = 1u;
constexpr uint8_t kHbmMinorVersion           = 0u;

constexpr uint8_t kHbmHostStartReq           = 0x01u;
constexpr uint8_t kHbmHostStartRes           = 0x81u;
constexpr uint8_t kHbmHostStopReq            = 0x02u;
constexpr uint8_t kHbmHostStopRes            = 0x82u;
constexpr uint8_t kHbmFwStopReq              = 0x03u;
constexpr uint8_t kHbmHostEnumReq            = 0x04u;
constexpr uint8_t kHbmHostEnumRes            = 0x84u;
constexpr uint8_t kHbmClientPropsReq         = 0x05u;
constexpr uint8_t kHbmClientPropsRes         = 0x85u;
constexpr uint8_t kHbmClientConnectReq       = 0x06u;
constexpr uint8_t kHbmClientConnectRes       = 0x86u;
constexpr uint8_t kHbmClientDisconnectReq    = 0x07u;
constexpr uint8_t kHbmClientDisconnectRes    = 0x87u;
constexpr uint8_t kHbmFlowControl            = 0x08u;

// System State Fixed Client
constexpr uint8_t  kSysStateClientAddr       = 13u;
constexpr uint32_t kSysStateSubscribe        = 0x01u;
constexpr uint32_t kSysStateStatus           = 0x02u;
constexpr uint32_t kSysStateQuerySubscribers = 0x03u;
constexpr uint32_t kSysStateConnectedStandby = (1u << 0);
constexpr uint32_t kSysStateSuspend          = (1u << 1);

// ISHTP-HID Client GUID: 33AECD58-B679-4E54-9BD9-A04D34F0C226 (Windows/Intel LE wire format)
constexpr uint8_t kHidClientGuid[16] = {
	0x58, 0xCD, 0xAE, 0x33,
	0x79, 0xB6,
	0x54, 0x4E,
	0x9B, 0xD9, 0xA0, 0x4D, 0x34, 0xF0, 0xC2, 0x26
};

struct __attribute__((packed)) IshtpMsgHdr {
	uint32_t fw_addr      : 8;
	uint32_t host_addr    : 8;
	uint32_t length       : 9;
	uint32_t reserved     : 6;
	uint32_t msg_complete : 1;
};
static_assert(sizeof(IshtpMsgHdr) == 4, "IshtpMsgHdr size mismatch");

static inline uint32_t ishtpPackHdr(uint8_t fwAddr, uint8_t hostAddr, uint16_t length, bool complete) {
	return (uint32_t)fwAddr |
	       ((uint32_t)hostAddr << 8) |
	       (((uint32_t)length & 0x1FFu) << 16) |
	       (complete ? (1u << 31) : 0u);
}

struct __attribute__((packed)) HbmVersion {
	uint8_t minor_version;
	uint8_t major_version;
};

struct __attribute__((packed)) HbmHostVersionReq {
	uint8_t    hbm_cmd;
	uint8_t    reserved;
	HbmVersion host_version;
};
static_assert(sizeof(HbmHostVersionReq) == 4, "HbmHostVersionReq size mismatch");

struct __attribute__((packed)) HbmHostVersionRes {
	uint8_t    hbm_cmd;
	uint8_t    host_version_supported;
	HbmVersion fw_max_version;
};
static_assert(sizeof(HbmHostVersionRes) == 4, "HbmHostVersionRes size mismatch");

struct __attribute__((packed)) HbmHostEnumReq {
	uint8_t hbm_cmd;
	uint8_t reserved[3];
};
static_assert(sizeof(HbmHostEnumReq) == 4, "HbmHostEnumReq size mismatch");

struct __attribute__((packed)) HbmHostEnumRes {
	uint8_t hbm_cmd;
	uint8_t reserved[3];
	uint8_t valid_addresses[32];
};
static_assert(sizeof(HbmHostEnumRes) == 36, "HbmHostEnumRes size mismatch");

struct __attribute__((packed)) IshtpClientProps {
	uint8_t  protocol_name[16];
	uint8_t  protocol_version;
	uint8_t  max_number_of_connections;
	uint8_t  fixed_address;
	uint8_t  single_recv_buf;
	uint32_t max_msg_length;
	uint8_t  dma_hdr_len;
	uint8_t  reserved4;
	uint8_t  reserved5;
	uint8_t  reserved6;
};
static_assert(sizeof(IshtpClientProps) == 28, "IshtpClientProps size mismatch");

struct __attribute__((packed)) HbmPropsReq {
	uint8_t hbm_cmd;
	uint8_t address;
	uint8_t reserved[2];
};
static_assert(sizeof(HbmPropsReq) == 4, "HbmPropsReq size mismatch");

struct __attribute__((packed)) HbmPropsRes {
	uint8_t          hbm_cmd;
	uint8_t          address;
	uint8_t          status;
	uint8_t          reserved;
	IshtpClientProps props;
};
static_assert(sizeof(HbmPropsRes) == 32, "HbmPropsRes size mismatch");

struct __attribute__((packed)) HbmClientConnReq {
	uint8_t hbm_cmd;
	uint8_t fw_addr;
	uint8_t host_addr;
	uint8_t reserved;
};
static_assert(sizeof(HbmClientConnReq) == 4, "HbmClientConnReq size mismatch");

struct __attribute__((packed)) HbmClientConnRes {
	uint8_t hbm_cmd;
	uint8_t fw_addr;
	uint8_t host_addr;
	uint8_t status;
};
static_assert(sizeof(HbmClientConnRes) == 4, "HbmClientConnRes size mismatch");

struct __attribute__((packed)) HbmFlowControl {
	uint8_t hbm_cmd;
	uint8_t fw_addr;
	uint8_t host_addr;
	uint8_t reserved[5];
};
static_assert(sizeof(HbmFlowControl) == 8, "HbmFlowControl size mismatch");

struct __attribute__((packed)) IshSysStateHeader {
	uint32_t cmd;
	uint32_t cmd_status;
};
static_assert(sizeof(IshSysStateHeader) == 8, "IshSysStateHeader size mismatch");

struct __attribute__((packed)) IshSysStateStatus {
	IshSysStateHeader hdr;
	uint32_t          supported_states;
	uint32_t          states_status;
};
static_assert(sizeof(IshSysStateStatus) == 16, "IshSysStateStatus size mismatch");

struct __attribute__((packed)) IshSysStateQuery {
	IshSysStateHeader hdr;
};
static_assert(sizeof(IshSysStateQuery) == 8, "IshSysStateQuery size mismatch");

// ---- ISHTP-HID HOSTIF Protocol Definitions ----
constexpr uint8_t kHostifCmdMask                = 0x7Fu;
constexpr uint8_t kHostifIsResponse             = 0x80u;

constexpr uint8_t kHostifGetHidDescriptor       = 0u;
constexpr uint8_t kHostifGetReportDescriptor    = 1u;
constexpr uint8_t kHostifGetFeatureReport       = 2u;
constexpr uint8_t kHostifSetFeatureReport       = 3u;
constexpr uint8_t kHostifGetInputReport         = 4u;
constexpr uint8_t kHostifPublishInputReport     = 5u;
constexpr uint8_t kHostifPublishInputReportList = 6u;
constexpr uint8_t kHostifDmEnumDevices          = 33u;
constexpr uint8_t kHostifDmAddDevice            = 34u;

struct __attribute__((packed)) HostifMsgHdr {
	uint8_t  command;
	uint8_t  device_id;
	uint8_t  status;
	uint8_t  flags;
	uint16_t size;
};
static_assert(sizeof(HostifMsgHdr) == 6, "HostifMsgHdr size mismatch");

struct __attribute__((packed)) HostifMsgToSensor {
	HostifMsgHdr hdr;
	uint8_t      report_id;
};
static_assert(sizeof(HostifMsgToSensor) == 7, "HostifMsgToSensor size mismatch");

struct __attribute__((packed)) IshHidDeviceInfo {
	uint32_t dev_id;
	uint8_t  dev_class;
	uint16_t pid;
	uint16_t vid;
};
static_assert(sizeof(IshHidDeviceInfo) == 9, "IshHidDeviceInfo size mismatch");

struct __attribute__((packed)) HostifReportListHdr {
	uint16_t total_size;
	uint8_t  num_of_reports;
	uint8_t  flags;
};
static_assert(sizeof(HostifReportListHdr) == 4, "HostifReportListHdr size mismatch");

// ---- Byte-Order & Basic Helpers ----
static inline uint16_t rdLe16(const uint8_t *p) {
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t rdLe32(const uint8_t *p) {
	return (uint32_t)p[0] |
	       ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

static inline void wrLe32(uint8_t *p, uint32_t v) {
	p[0] = (uint8_t)(v & 0xFFu);
	p[1] = (uint8_t)((v >> 8) & 0xFFu);
	p[2] = (uint8_t)((v >> 16) & 0xFFu);
	p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline bool guidEqual(const uint8_t a[16], const uint8_t b[16]) {
	return memcmp(a, b, 16) == 0;
}

static inline void formatGuid(const uint8_t g[16], char out[40]) {
	static constexpr char kHex[] = "0123456789ABCDEF";
	const uint32_t d1 = rdLe32(g + 0);
	const uint16_t d2 = rdLe16(g + 4);
	const uint16_t d3 = rdLe16(g + 6);
	int p = 0;
	for (int s = 28; s >= 0; s -= 4) out[p++] = kHex[(d1 >> s) & 0xFu];
	out[p++] = '-';
	for (int s = 12; s >= 0; s -= 4) out[p++] = kHex[(d2 >> s) & 0xFu];
	out[p++] = '-';
	for (int s = 12; s >= 0; s -= 4) out[p++] = kHex[(d3 >> s) & 0xFu];
	out[p++] = '-';
	for (int i = 8; i < 10; ++i) {
		out[p++] = kHex[(g[i] >> 4) & 0xFu];
		out[p++] = kHex[g[i] & 0xFu];
	}
	out[p++] = '-';
	for (int i = 10; i < 16; ++i) {
		out[p++] = kHex[(g[i] >> 4) & 0xFu];
		out[p++] = kHex[g[i] & 0xFu];
	}
	out[p] = '\0';
}

static inline int findNextSetBit256(const uint8_t map[32], int startBit) {
	if (startBit < 0) startBit = 0;
	for (int b = startBit; b < 256; ++b) {
		if ((map[b >> 3] & (1u << (b & 7))) != 0u) return b;
	}
	return -1;
}

static inline const char *fwStateName(uint32_t st) {
	switch (st) {
	case kFwStateAfterReset:       return "AFTER_RESET";
	case kFwStateWaitForHost:      return "WAIT_FOR_HOST";
	case kFwStateStartKernelDma:   return "START_KERNEL_DMA";
	case kFwStateFwRunning:        return "FW_RUNNING";
	case kFwStateSensorAppLoaded:  return "SENSOR_APP_LOADED";
	case kFwStateSensorAppRunning: return "SENSOR_APP_RUNNING";
	default:                       return "OTHER";
	}
}

// ---- HID Sensor Usage Page (0x0020) Definitions ----
constexpr uint16_t kHidUsagePageSensor      = 0x0020u;
constexpr uint16_t kSensorUsageAls          = 0x0041u;
constexpr uint16_t kSensorUsageAccel3D      = 0x0073u;
constexpr uint16_t kSensorUsageGyro3D       = 0x0076u;
constexpr uint16_t kSensorUsageCompass3D    = 0x0083u;
constexpr uint16_t kSensorUsageInclin       = 0x0086u;
constexpr uint16_t kSensorUsageDeviceOri    = 0x008Au;
constexpr uint16_t kSensorUsageGravity      = 0x008Eu;
constexpr uint16_t kSensorUsageSimpleOrient = 0x008Fu;
constexpr uint16_t kSensorUsageCustom       = 0x00E1u;

// Feature & Input field usages
constexpr uint16_t kUsageSensorState        = 0x0201u;
constexpr uint16_t kUsageSensorEvent        = 0x0202u;
constexpr uint16_t kUsagePropFriendlyName   = 0x0301u;
constexpr uint16_t kUsagePropMinInterval    = 0x0304u;
constexpr uint16_t kUsagePropModel          = 0x0306u;
constexpr uint16_t kUsagePropReportInterval = 0x030Eu;
constexpr uint16_t kUsagePropReportingState = 0x0316u;
constexpr uint16_t kUsagePropPowerState     = 0x0319u;

constexpr uint16_t kUsageDataAccelX         = 0x0453u;
constexpr uint16_t kUsageDataAccelY         = 0x0454u;
constexpr uint16_t kUsageDataAccelZ         = 0x0455u;
constexpr uint16_t kUsageDataGyroX          = 0x0457u;
constexpr uint16_t kUsageDataGyroY          = 0x0458u;
constexpr uint16_t kUsageDataGyroZ          = 0x0459u;
constexpr uint16_t kUsageDataSimpleOrient   = 0x0489u;
constexpr uint16_t kUsageDataLightLux       = 0x04D1u;
constexpr uint16_t kUsageDataLightCct       = 0x04D2u;

// Change-sensitivity modifier usages (modifier nibble in bits 15:12)
constexpr uint16_t kUsageModSensAbsAccel    = 0x1452u;
constexpr uint16_t kUsageModSensAbsGyro     = 0x1456u;
constexpr uint16_t kUsageModSensAbsOrient   = 0x1489u;
constexpr uint16_t kUsageModSensAbsLux      = 0x14D1u;
constexpr uint16_t kUsageModSensRelPctLux   = 0xE4D1u;

static inline const char *sensorUsageName(uint16_t usagePage, uint16_t usage) {
	if (usagePage != kHidUsagePageSensor) return "NON_SENSOR";
	switch (usage) {
	case 0x0001u:                return "SensorCollection";
	case kSensorUsageAls:        return "AmbientLight(ALS)";
	case kSensorUsageAccel3D:    return "Accelerometer3D";
	case kSensorUsageGyro3D:     return "Gyrometer3D";
	case kSensorUsageCompass3D:  return "Compass3D";
	case kSensorUsageInclin:     return "Inclinometer3D";
	case kSensorUsageDeviceOri:  return "DeviceOrientation";
	case kSensorUsageGravity:    return "GravityVector";
	case kSensorUsageSimpleOrient: return "SimpleOrientation";
	case kSensorUsageCustom:     return "CustomSensor";
	default:                     return "SensorOther";
	}
}

// ---- Dynamic Field Descriptor & Parsed Sensor Collection ----
struct HidFieldLoc {
	uint16_t byteOff;   // byte offset within report payload (AFTER 1-byte Report ID)
	uint16_t byteSize;  // total byte width (1, 2, 4, or N for UTF-16LE strings)
	int8_t   unitExp;   // signed HID 4-bit Unit Exponent (-8..+7)
	uint8_t  flags;     // bit 0: valid, bit 1: signed
	int32_t  logicalMin;
	int32_t  logicalMax;
};

constexpr uint8_t kFieldValid  = (1u << 0);
constexpr uint8_t kFieldSigned = (1u << 1);

static inline bool fieldValid(const HidFieldLoc &f) { return (f.flags & kFieldValid) != 0u; }
static inline bool fieldSigned(const HidFieldLoc &f) { return (f.flags & kFieldSigned) != 0u; }

struct ParsedHidSensor {
	uint8_t     devIdx;
	uint8_t     devId;
	uint8_t     reportId;
	uint8_t     reserved;
	uint16_t    usagePage;
	uint16_t    usage;
	uint16_t    featureBytes; // payload bytes AFTER 1-byte Report ID
	uint16_t    inputBytes;   // payload bytes AFTER 1-byte Report ID

	// Feature fields
	HidFieldLoc fReportingState;
	HidFieldLoc fPowerState;
	HidFieldLoc fMinInterval;
	HidFieldLoc fReportInterval;
	HidFieldLoc fFriendlyName;
	HidFieldLoc fChangeSensAbs;
	HidFieldLoc fChangeSensRelPct;

	// Input fields
	HidFieldLoc inState;
	HidFieldLoc inEvent;
	HidFieldLoc inAccelX;
	HidFieldLoc inAccelY;
	HidFieldLoc inAccelZ;
	HidFieldLoc inLux;
	HidFieldLoc inCct;
	HidFieldLoc inOrient;
	HidFieldLoc inGyroX;
	HidFieldLoc inGyroY;
	HidFieldLoc inGyroZ;
};

constexpr size_t kMaxParsedSensors = 24u;

static inline int8_t decodeHidUnitExponent(uint32_t raw) {
	const uint32_t nib = raw & 0x0Fu;
	return (nib >= 8u) ? (int8_t)((int)nib - 16) : (int8_t)nib;
}

static inline int32_t signExtendHid(uint32_t raw, size_t dataLen) {
	if (dataLen == 1u) return (int32_t)(int8_t)(raw & 0xFFu);
	if (dataLen == 2u) return (int32_t)(int16_t)(raw & 0xFFFFu);
	return (int32_t)raw;
}

static inline void storeFieldLoc(HidFieldLoc *dst, uint32_t bitOff, uint32_t bitTotal,
                                 int8_t unitExp, int32_t lmin, int32_t lmax) {
	if ((bitOff & 7u) != 0u || (bitTotal & 7u) != 0u || bitTotal == 0u) return;
	dst->byteOff    = (uint16_t)(bitOff >> 3);
	dst->byteSize   = (uint16_t)(bitTotal >> 3);
	dst->unitExp    = unitExp;
	dst->flags      = kFieldValid | ((lmin < 0) ? kFieldSigned : 0u);
	dst->logicalMin = lmin;
	dst->logicalMax = lmax;
}

// Parse all depth-2 sensor collections from a HID Sensor Hub Report Descriptor.
// Appends entries into out[0..maxOut-1] starting at *ioCount.
static inline void parseHidSensors(uint8_t devIdx, uint8_t devId,
                                   const uint8_t *desc, size_t len,
                                   ParsedHidSensor *out, uint32_t maxOut, uint32_t *ioCount) {
	if (!desc || len == 0 || !out || !ioCount) return;

	uint16_t usagePage = 0;
	uint8_t  reportId = 0;
	uint32_t reportSize = 0;
	uint32_t reportCount = 0;
	int8_t   unitExp = 0;
	int32_t  logicalMin = 0;
	int32_t  logicalMax = 0;

	// Track usages: for depth-3 named-array collections (e.g. ReportingState/PowerState/SensorState),
	// the property usage appears right BEFORE the depth-3 Collection(Logical), followed by enum value usages.
	uint16_t localFirstUsage = 0;
	uint16_t localLastUsage = 0;
	bool     haveLocalUsage = false;
	uint16_t enumParentUsage = 0;

	int      depth = 0;
	int      curIdx = -1;
	uint32_t curFeatBits = 0;
	uint32_t curInBits = 0;

	struct GlobalState {
		uint16_t usagePage;
		uint8_t  reportId;
		uint32_t reportSize;
		uint32_t reportCount;
		int8_t   unitExp;
		int32_t  logicalMin;
		int32_t  logicalMax;
	};
	GlobalState stack[4] = {};
	int sp = 0;

	size_t i = 0;
	while (i < len) {
		const uint8_t b = desc[i++];
		if (b == 0xFEu) {
			if (i + 2 > len) break;
			const uint8_t dsz = desc[i];
			i += 2u + dsz;
			continue;
		}
		const uint8_t sizeCode = b & 0x03u;
		const size_t  dataLen  = (sizeCode == 3u) ? 4u : sizeCode;
		const uint8_t type     = (b >> 2) & 0x03u;
		const uint8_t tag      = (b >> 4) & 0x0Fu;
		if (i + dataLen > len) break;

		uint32_t raw = 0;
		for (size_t k = 0; k < dataLen; ++k) {
			raw |= ((uint32_t)desc[i + k] << (8u * k));
		}
		i += dataLen;

		if (type == 1u) {
			// Global items
			switch (tag) {
			case 0x0u: usagePage = (uint16_t)(raw & 0xFFFFu); break;
			case 0x1u: logicalMin = (dataLen > 0) ? signExtendHid(raw, dataLen) : 0; break;
			case 0x2u: logicalMax = (dataLen > 0) ? signExtendHid(raw, dataLen) : 0; break;
			case 0x5u: unitExp = decodeHidUnitExponent(raw); break;
			case 0x7u: reportSize = raw; break;
			case 0x8u:
				reportId = (uint8_t)(raw & 0xFFu);
				if (curIdx >= 0 && out[curIdx].reportId == 0) {
					out[curIdx].reportId = reportId;
				}
				break;
			case 0x9u: reportCount = raw; break;
			case 0xAu:
				if (sp < 4) {
					stack[sp++] = { usagePage, reportId, reportSize, reportCount, unitExp, logicalMin, logicalMax };
				}
				break;
			case 0xBu:
				if (sp > 0) {
					const GlobalState &g = stack[--sp];
					usagePage = g.usagePage;
					reportId = g.reportId;
					reportSize = g.reportSize;
					reportCount = g.reportCount;
					unitExp = g.unitExp;
					logicalMin = g.logicalMin;
					logicalMax = g.logicalMax;
				}
				break;
			default: break;
			}
		} else if (type == 2u) {
			// Local items
			if (tag == 0x0u) {
				uint16_t u = (uint16_t)(raw & 0xFFFFu);
				if (dataLen == 4u) {
					usagePage = (uint16_t)((raw >> 16) & 0xFFFFu);
				}
				if (!haveLocalUsage) localFirstUsage = u;
				localLastUsage = u;
				haveLocalUsage = true;
			}
		} else if (type == 0u) {
			// Main items
			if (tag == 0xAu) {
				// Collection
				depth++;
				if (depth == 2) {
					if (*ioCount < maxOut) {
						curIdx = (int)(*ioCount)++;
						memset(&out[curIdx], 0, sizeof(out[curIdx]));
						out[curIdx].devIdx    = devIdx;
						out[curIdx].devId     = devId;
						out[curIdx].reportId  = reportId;
						out[curIdx].usagePage = usagePage;
						out[curIdx].usage     = haveLocalUsage ? localLastUsage : 0u;
						curFeatBits = 0;
						curInBits = 0;
					} else {
						curIdx = -1;
					}
					enumParentUsage = 0;
				} else if (depth == 3) {
					enumParentUsage = haveLocalUsage ? localFirstUsage : 0u;
				}
				haveLocalUsage = false;
				localFirstUsage = localLastUsage = 0;
			} else if (tag == 0xCu) {
				// End Collection
				if (depth == 3) {
					enumParentUsage = 0;
				} else if (depth == 2 && curIdx >= 0) {
					out[curIdx].featureBytes = (uint16_t)((curFeatBits + 7u) >> 3);
					out[curIdx].inputBytes   = (uint16_t)((curInBits + 7u) >> 3);
					curIdx = -1;
				}
				if (depth > 0) depth--;
				haveLocalUsage = false;
				localFirstUsage = localLastUsage = 0;
			} else if ((tag == 0x8u || tag == 0xBu) && curIdx >= 0) {
				// Input (0x8) or Feature (0xB)
				const bool isInput = (tag == 0x8u);
				const uint32_t bits = reportSize * reportCount;
				const uint32_t bitOff = isInput ? curInBits : curFeatBits;
				const uint16_t u = (depth >= 3 && enumParentUsage != 0u)
				                   ? enumParentUsage
				                   : (haveLocalUsage ? localFirstUsage : 0u);

				if (out[curIdx].reportId == 0 && reportId != 0) {
					out[curIdx].reportId = reportId;
				}

				if (usagePage == kHidUsagePageSensor) {
					ParsedHidSensor &s = out[curIdx];
					if (!isInput) {
						switch (u) {
						case kUsagePropReportingState:
							storeFieldLoc(&s.fReportingState, bitOff, bits, unitExp, logicalMin, logicalMax);
							break;
						case kUsagePropPowerState:
							storeFieldLoc(&s.fPowerState, bitOff, bits, unitExp, logicalMin, logicalMax);
							break;
						case kUsagePropMinInterval:
							storeFieldLoc(&s.fMinInterval, bitOff, bits, unitExp, logicalMin, logicalMax);
							break;
						case kUsagePropReportInterval:
							storeFieldLoc(&s.fReportInterval, bitOff, bits, unitExp, logicalMin, logicalMax);
							break;
						case kUsagePropFriendlyName:
							storeFieldLoc(&s.fFriendlyName, bitOff, bits, unitExp, logicalMin, logicalMax);
							break;
						case kUsageModSensAbsAccel:
						case kUsageModSensAbsGyro:
						case kUsageModSensAbsOrient:
						case kUsageModSensAbsLux:
							storeFieldLoc(&s.fChangeSensAbs, bitOff, bits, unitExp, logicalMin, logicalMax);
							break;
						case kUsageModSensRelPctLux:
							storeFieldLoc(&s.fChangeSensRelPct, bitOff, bits, unitExp, logicalMin, logicalMax);
							break;
						default: break;
						}
					} else {
						switch (u) {
						case kUsageSensorState:
							storeFieldLoc(&s.inState, bitOff, bits, unitExp, logicalMin, logicalMax);
							break;
						case kUsageSensorEvent:
							storeFieldLoc(&s.inEvent, bitOff, bits, unitExp, logicalMin, logicalMax);
							break;
						case kUsageDataAccelX:
							storeFieldLoc(&s.inAccelX, bitOff, bits, unitExp, logicalMin, logicalMax);
							break;
						case kUsageDataAccelY:
							storeFieldLoc(&s.inAccelY, bitOff, bits, unitExp, logicalMin, logicalMax);
							break;
						case kUsageDataAccelZ:
							storeFieldLoc(&s.inAccelZ, bitOff, bits, unitExp, logicalMin, logicalMax);
							break;
						case kUsageDataLightLux:
							storeFieldLoc(&s.inLux, bitOff, bits, unitExp, logicalMin, logicalMax);
							break;
						case kUsageDataLightCct:
							storeFieldLoc(&s.inCct, bitOff, bits, unitExp, logicalMin, logicalMax);
							break;
						case kUsageDataSimpleOrient:
							storeFieldLoc(&s.inOrient, bitOff, bits, unitExp, logicalMin, logicalMax);
							break;
						case kUsageDataGyroX:
							storeFieldLoc(&s.inGyroX, bitOff, bits, unitExp, logicalMin, logicalMax);
							break;
						case kUsageDataGyroY:
							storeFieldLoc(&s.inGyroY, bitOff, bits, unitExp, logicalMin, logicalMax);
							break;
						case kUsageDataGyroZ:
							storeFieldLoc(&s.inGyroZ, bitOff, bits, unitExp, logicalMin, logicalMax);
							break;
						default: break;
						}
					}
				}

				if (isInput) curInBits += bits;
				else         curFeatBits += bits;

				haveLocalUsage = false;
				localFirstUsage = localLastUsage = 0;
			} else if (tag == 0x9u) {
				haveLocalUsage = false;
				localFirstUsage = localLastUsage = 0;
			}
		}
	}
}

// ---- Field Extraction & Unit Scaling Helpers ----
static inline bool readFieldSigned(const uint8_t *payload, size_t payloadLen,
                                   const HidFieldLoc &f, int64_t *outVal) {
	if (!fieldValid(f) || !payload || !outVal) return false;
	if ((size_t)f.byteOff + (size_t)f.byteSize > payloadLen) return false;
	const uint8_t *p = payload + f.byteOff;
	if (f.byteSize == 1u) {
		*outVal = fieldSigned(f) ? (int64_t)(int8_t)p[0] : (int64_t)p[0];
		return true;
	}
	if (f.byteSize == 2u) {
		const uint16_t v = rdLe16(p);
		*outVal = fieldSigned(f) ? (int64_t)(int16_t)v : (int64_t)v;
		return true;
	}
	if (f.byteSize == 4u) {
		const uint32_t v = rdLe32(p);
		*outVal = fieldSigned(f) ? (int64_t)(int32_t)v : (int64_t)v;
		return true;
	}
	return false;
}

static inline bool readFieldUnsigned(const uint8_t *payload, size_t payloadLen,
                                     const HidFieldLoc &f, uint64_t *outVal) {
	if (!fieldValid(f) || !payload || !outVal) return false;
	if ((size_t)f.byteOff + (size_t)f.byteSize > payloadLen) return false;
	const uint8_t *p = payload + f.byteOff;
	if (f.byteSize == 1u) { *outVal = p[0]; return true; }
	if (f.byteSize == 2u) { *outVal = rdLe16(p); return true; }
	if (f.byteSize == 4u) { *outVal = rdLe32(p); return true; }
	return false;
}

// Convert raw value with HID Unit Exponent (10^exp) into milli-units (raw * 10^(exp+3)).
// E.g. Accel exp=-6 (micro-g) -> raw / 1000 (milli-g).
//      ALS   exp=-3 (milli-lux) -> raw * 1 (milli-lux).
static inline int64_t scaleSignedToMilli(int64_t raw, int8_t unitExp) {
	const int shift = (int)unitExp + 3;
	if (shift == 0) return raw;
	if (shift > 0) {
		int64_t v = raw;
		for (int i = 0; i < shift && i < 9; ++i) v *= 10;
		return v;
	} else {
		int64_t div = 1;
		for (int i = 0; i < -shift && i < 9; ++i) div *= 10;
		// Rounded integer division toward nearest
		return (raw >= 0) ? ((raw + div / 2) / div) : ((raw - div / 2) / div);
	}
}

static inline uint64_t scaleUnsignedToMilli(uint64_t raw, int8_t unitExp) {
	const int shift = (int)unitExp + 3;
	if (shift == 0) return raw;
	if (shift > 0) {
		uint64_t v = raw;
		for (int i = 0; i < shift && i < 9; ++i) v *= 10ull;
		return v;
	} else {
		uint64_t div = 1;
		for (int i = 0; i < -shift && i < 9; ++i) div *= 10ull;
		return (raw + div / 2ull) / div;
	}
}

// Inverse of scaleUnsignedToMilli: convert desired milli-units into raw HID units with 10^unitExp.
// E.g. Accel 40 mg with exp=-6 (micro-g) -> 40000.
//      ALS   1500 mlux with exp=-3 (milli-lux) -> 1500.
static inline uint32_t scaleMilliToRaw(uint64_t milliVal, int8_t unitExp) {
	if (milliVal == 0ull) return 0u;
	const int shift = -((int)unitExp + 3);
	uint64_t raw = milliVal;
	if (shift > 0) {
		for (int i = 0; i < shift && i < 9; ++i) {
			if (raw > 0xFFFFFFFFull / 10ull) return 0xFFFFFFFFu;
			raw *= 10ull;
		}
	} else if (shift < 0) {
		uint64_t div = 1;
		for (int i = 0; i < -shift && i < 9; ++i) div *= 10ull;
		raw = (milliVal + div / 2ull) / div;
		if (raw == 0ull) raw = 1ull;
	}
	return (raw > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)raw;
}

static inline void decodeUtf16LeToAscii(const uint8_t *src, size_t srcBytes, char *dst, size_t dstCap) {
	if (!dst || dstCap == 0) return;
	dst[0] = '\0';
	if (!src || srcBytes < 2u) return;
	size_t out = 0;
	for (size_t i = 0; i + 1u < srcBytes && out + 1u < dstCap; i += 2u) {
		const uint16_t ch = rdLe16(src + i);
		if (ch == 0u) break;
		dst[out++] = (ch >= 32u && ch < 127u) ? (char)ch : '?';
	}
	dst[out] = '\0';
}

// Read-Modify-Write helper for HID Sensor Feature Report buffer (buf[0] == reportId, payload at buf+1).
static inline bool patchSensorFeatureReport(const ParsedHidSensor &s,
                                            uint8_t *buf, size_t bufLen,
                                            bool enable, uint32_t wantIntervalMs,
                                            uint64_t changeSensMilli = 0ull) {
	if (!buf || bufLen < 2u || buf[0] != s.reportId) return false;
	uint8_t *p = buf + 1u;
	const size_t pLen = bufLen - 1u;

	// PowerState: logicalMin + 1 = D0_FullPower (0x0851 -> val 2), logicalMin + 4 = D3_Sleep (0x0854 -> val 5)
	if (fieldValid(s.fPowerState) && s.fPowerState.byteSize == 1u &&
	    (size_t)s.fPowerState.byteOff < pLen) {
		const int32_t base = s.fPowerState.logicalMin;
		p[s.fPowerState.byteOff] = (uint8_t)(enable ? (base + 1) : (base + 4));
	}

	// ReportingState: logicalMin = NoEvents (0x0840 -> val 1), logicalMin + 1 = AllEvents (0x0841 -> val 2)
	if (fieldValid(s.fReportingState) && s.fReportingState.byteSize == 1u &&
	    (size_t)s.fReportingState.byteOff < pLen) {
		const int32_t base = s.fReportingState.logicalMin;
		p[s.fReportingState.byteOff] = (uint8_t)(enable ? (base + 1) : base);
	}

	// ReportInterval: clamp to >= MinReportInterval
	if (enable && fieldValid(s.fReportInterval) && s.fReportInterval.byteSize == 4u &&
	    (size_t)s.fReportInterval.byteOff + 4u <= pLen) {
		uint32_t minInt = 0;
		if (fieldValid(s.fMinInterval) && s.fMinInterval.byteSize == 4u &&
		    (size_t)s.fMinInterval.byteOff + 4u <= pLen) {
			minInt = rdLe32(p + s.fMinInterval.byteOff);
		}
		uint32_t chosen = (wantIntervalMs < minInt) ? minInt : wantIntervalMs;
		if (chosen == 0u) chosen = wantIntervalMs;
		wrLe32(p + s.fReportInterval.byteOff, chosen);
	}

	// Change sensitivity: non-zero deadband avoids idle IRQ storms while still firing immediately on real motion/light change
	if (enable && fieldValid(s.fChangeSensAbs) && s.fChangeSensAbs.byteSize == 4u &&
	    (size_t)s.fChangeSensAbs.byteOff + 4u <= pLen) {
		const uint32_t rawSens = (changeSensMilli > 0ull)
		                         ? scaleMilliToRaw(changeSensMilli, s.fChangeSensAbs.unitExp)
		                         : 0u;
		wrLe32(p + s.fChangeSensAbs.byteOff, rawSens);
	}
	if (enable && fieldValid(s.fChangeSensRelPct) && s.fChangeSensRelPct.byteSize == 4u &&
	    (size_t)s.fChangeSensRelPct.byteOff + 4u <= pLen) {
		wrLe32(p + s.fChangeSensRelPct.byteOff, 0u);
	}
	return true;
}

} // namespace mbeish

#endif // MBE_ISH_PROTO_H
