// SPDX-License-Identifier: MIT
// MbeGxfpUserClient.h — Shared kernel/userspace IOUserClient ABI for MbeGxfp5130.

#pragma once

#include <stdint.h>

namespace mbegxfp {

constexpr uint32_t kMbeGxfpAbiVersion   = 2u;

// eSPI / PCH Mailbox window geometry (DSDT \_SB.WTFP._CRS: 0xFE0B1800, 4 KiB)
constexpr uint32_t kGxfpWindowSize      = 0x1000u;
constexpr uint32_t kGxfpTxOffset        = 0x000u;
constexpr uint32_t kGxfpTxMax           = 0x200u;  // 512 B TX window
constexpr uint32_t kGxfpRxOffset        = 0x200u;
constexpr uint32_t kGxfpRxMax           = 0xE00u;  // 3584 B RX window
constexpr uint32_t kGxfpMaxTimeoutMs    = 30000u;

enum MbeGxfpSelector : uint32_t {
	kMbeGxfpSelGetStatus    = 0, // outStruct: MbeGxfpStatusOut
	kMbeGxfpSelWriteTx      = 1, // inStruct: 1..512 bytes raw TX frame
	kMbeGxfpSelReadRx       = 2, // inScalar[0]=timeoutMs; outStruct: MbeGxfpRxRecord (3600 B)
	kMbeGxfpSelPollRx       = 3, // inScalar[0]=timeoutMs; outScalar[0]=ready (0/1)
	kMbeGxfpSelFlushRx      = 4, // inScalar[0]=drainHw (0/1); outScalar[0]=drainedCount
	kMbeGxfpSelSetConfig    = 5, // inScalar[0]=cfgFlags (bit0=strobeActiveLow, bit1=irqActiveLow)
	kMbeGxfpSelPeekMailbox  = 6, // inScalar[0]=offset (0..0xF00); outStruct: up to 256 B raw MMIO read
	kMbeGxfpSelCount        = 7,
};

struct MbeGxfpGpioInfo {
	uint32_t padId;        // Intel ADL-P GPIO_PAD ID (from DSDT GNUM())
	uint32_t padCfgBefore; // PADCFG0 read-only snapshot at kext start()
	uint32_t padCfgLive;   // Live PADCFG0 at GetStatus time
	uint32_t padCfg1Live;  // Live PADCFG1 at GetStatus time
	uint64_t padPhys;      // Resolved physical PADCFG0 address (0 if unresolved)
};

struct MbeGxfpStatusOut {
	uint32_t abiVersion;
	uint32_t flags;        // bit0=hwReady, bit1=gpiosResolved, bit2=gpiosConfigured, bit3=readOnly, bit4=suspended, bit5=clientOpen, bit6=strobeActiveLow, bit7=irqActiveLow
	uint64_t mmioPhys;
	uint32_t mmioLen;
	uint32_t irqLevelLive; // 0=LOW, 1=HIGH, 0xFFFFFFFF=unresolved

	MbeGxfpGpioInfo gpioIrq;       // GPIN 0x09070017 (GpioInt, Level, ActiveHigh)
	MbeGxfpGpioInfo gpioWriteDone; // SPIN 0x09080008 (GpioIo, OutputOnly, ActiveHigh)
	MbeGxfpGpioInfo gpioReadDone;  // CPIN 0x09070013 (GpioIo, OutputOnly, ActiveHigh)

	uint64_t txCount;
	uint64_t rxCount;
	uint64_t flushCount;
	uint32_t suspendCount;
	uint32_t resumeCount;

	uint8_t  bootTxHead[16]; // Read-only snapshot of window + 0x000 at start()
	uint8_t  bootRxHead[16]; // Read-only snapshot of window + 0x200 at start()
};

// Matches Linux uapi/linux/gxfp.h struct gxfp_rx_record (16 + 3584 = 3600 bytes <= 4096 inline limit)
struct MbeGxfpRxRecord {
	uint32_t len;
	uint32_t reserved;
	uint64_t timestamp_ns;
	uint8_t  data[kGxfpRxMax];
};

static_assert(sizeof(MbeGxfpRxRecord) == 16u + kGxfpRxMax, "MbeGxfpRxRecord layout mismatch");
static_assert(sizeof(MbeGxfpRxRecord) <= 4096u, "MbeGxfpRxRecord must fit inline IOConnectCallMethod limit");

} // namespace mbegxfp
