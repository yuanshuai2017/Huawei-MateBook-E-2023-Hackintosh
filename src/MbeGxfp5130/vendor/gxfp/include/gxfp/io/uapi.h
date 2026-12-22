/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdint.h>

#define GXFP_TX_MAX 0x200u
#define GXFP_RX_MAX 0xE00u

struct gxfp_rx_record {
	uint32_t len;
	uint32_t reserved;
	uint64_t timestamp_ns;
	uint8_t  data[];
};

#define GXFP_RX_RECORD_SIZE (sizeof(struct gxfp_rx_record) + GXFP_RX_MAX)
