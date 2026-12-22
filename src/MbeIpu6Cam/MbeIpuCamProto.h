// SPDX-License-Identifier: MIT
// MbeIpuCamProto.h — Shared IPC protocol between mbeipu_camd (root Metal SoftISP daemon)
// and clients (CMIOExtension systemextension & MbeIpu6Camera.app preview UI).

#pragma once

#include <stdint.h>
#include "MbeIpu6UserClient.h"

namespace mbeipu {

// Placed under /var/run so sandboxed CMIOExtension can connect via (allow network-outbound (subpath "/private/var/run"))
static constexpr const char *kMbeCamSocketPath = "/var/run/mbeipu_camd.sock";
static constexpr const char *kMbeCamSupportDir = "/Library/Application Support/MbeIpu6Cam";
static constexpr const char *kMbeCamFwPath     = "/Library/Application Support/MbeIpu6Cam/ipu6ep_fw.bin";

static constexpr uint32_t kMbeCamCmdMagic   = 0x4D42434Du; // 'MBCM'
static constexpr uint32_t kMbeCamFrameMagic = 0x4D424652u; // 'MBFR'

enum MbeCamCmdType : uint32_t {
	kMbeCamCmdStartStream = 1,
	kMbeCamCmdStopStream  = 2,
	kMbeCamCmdSetControls = 3,
	kMbeCamCmdPing        = 4,
};

struct MbeCamClientCmd {
	uint32_t magic;
	uint32_t cmd;       // MbeCamCmdType
	uint32_t camId;     // 0=Front HI846, 1=Rear S5K3L6
	uint32_t outWidth;  // e.g. 1280 or 1920
	uint32_t outHeight; // e.g. 720 or 1080
	uint32_t vcmPos;    // 0..1023 or 0xFFFFFFFF (no change)
	uint32_t flags;     // bit 0: mirrorX, bit 1: manualExp
	uint32_t manualExp; // optional manual exposure override
};

struct MbeCamFrameHdr {
	uint32_t magic;
	uint32_t camId;
	uint32_t width;
	uint32_t height;
	uint32_t strideY;
	uint32_t strideUV;
	uint32_t nv12Bytes; // width * height * 3 / 2
	uint32_t seq;
	uint32_t exposure;
	uint32_t gain;
	uint32_t vcmPos;
	uint32_t fpsX10;    // measured FPS * 10
	uint64_t timestampNs;
};

} // namespace mbeipu
