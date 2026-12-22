// SPDX-License-Identifier: MIT
// gxfp_io_macos.cpp — macOS IOKit IOUserClient backend for libgxfp (gxfp/io/dev.h).

#include "gxfp/io/dev.h"
#include "gxfp/io/uapi.h"
#include "gxfp/proto/mp_proto.h"

#include "MbeGxfpUserClient.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

namespace {

static int krToNegErrno(kern_return_t kr) {
	switch (kr) {
	case KERN_SUCCESS:            return 0;
	case kIOReturnNotPrivileged:  return -EPERM;
	case kIOReturnExclusiveAccess:return -EBUSY;
	case kIOReturnTimeout:
	case kIOReturnNotReady:       return -EAGAIN;
	case kIOReturnOffline:        return -EHOSTDOWN;
	case kIOReturnAborted:        return -EINTR;
	case kIOReturnBadArgument:    return -EINVAL;
	case kIOReturnNoMemory:       return -ENOMEM;
	case kIOReturnNotAttached:    return -ENODEV;
	default:                      return -EIO;
	}
}

static int seedHeadcount(uint16_t *out) {
	struct timespec ts {};
	struct tm tm {};
	if (!out) return -EINVAL;
	if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return -errno;
	if (localtime_r(&ts.tv_sec, &tm) == nullptr) return -EINVAL;
	*out = static_cast<uint16_t>(((static_cast<uint32_t>(tm.tm_sec) * 1000u +
	                               static_cast<uint32_t>(ts.tv_nsec / 1000000L)) & 0xFFFFu));
	return 0;
}

static int readChunkIoKit(struct gxfp_dev *dev, uint32_t timeoutMs, const struct gxfp_rx_record **out) {
	if (!dev || dev->fd <= 0 || !dev->rx_chunk || !out) return -EINVAL;
	const io_connect_t conn = static_cast<io_connect_t>(dev->fd);
	uint64_t inScalar[1] = { timeoutMs };
	size_t outSize = sizeof(mbegxfp::MbeGxfpRxRecord);

	const kern_return_t kr = IOConnectCallMethod(
	    conn, mbegxfp::kMbeGxfpSelReadRx,
	    inScalar, 1, nullptr, 0,
	    nullptr, nullptr, dev->rx_chunk, &outSize);
	if (kr != KERN_SUCCESS) return krToNegErrno(kr);
	if (outSize != GXFP_RX_RECORD_SIZE) return -EIO;

	const auto *rec = reinterpret_cast<const struct gxfp_rx_record *>(dev->rx_chunk);
	if (rec->reserved != 0 || rec->len == 0 || rec->len > GXFP_RX_MAX) return -EBADMSG;
	*out = rec;
	return 0;
}

} // namespace

extern "C" {

int gxfp_dev_open(struct gxfp_dev *dev, const char *path, int flags) {
	(void)path;
	(void)flags;
	if (!dev) return -EINVAL;

	memset(dev, 0, sizeof(*dev));
	dev->fd = -1;
	dev->irq_timeout_ms = 500;

	io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("MbeGxfp5130"));
	if (!svc) return -ENOENT;

	io_connect_t conn = IO_OBJECT_NULL;
	const kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
	IOObjectRelease(svc);
	if (kr != KERN_SUCCESS || conn == IO_OBJECT_NULL) {
		return krToNegErrno(kr);
	}

	dev->rx_chunk = static_cast<uint8_t *>(malloc(GXFP_RX_RECORD_SIZE));
	if (!dev->rx_chunk) {
		IOServiceClose(conn);
		return -ENOMEM;
	}

	const int rc = seedHeadcount(&dev->seq16);
	if (rc != 0) {
		free(dev->rx_chunk);
		dev->rx_chunk = nullptr;
		IOServiceClose(conn);
		return rc;
	}

	dev->fd = static_cast<int>(conn);
	return 0;
}

void gxfp_dev_close(struct gxfp_dev *dev) {
	if (!dev) return;
	if (dev->fd > 0) {
		IOServiceClose(static_cast<io_connect_t>(dev->fd));
		dev->fd = -1;
	}
	free(dev->rx_chunk);
	dev->rx_chunk = nullptr;
}

int gxfp_dev_poll_readable(struct gxfp_dev *dev, int timeout_ms) {
	if (!dev || dev->fd <= 0) return -EINVAL;
	const io_connect_t conn = static_cast<io_connect_t>(dev->fd);
	uint64_t inScalar[1] = { static_cast<uint64_t>(timeout_ms > 0 ? timeout_ms : 0) };
	uint64_t outScalar[1] = { 0 };
	uint32_t outCount = 1;

	const kern_return_t kr = IOConnectCallScalarMethod(
	    conn, mbegxfp::kMbeGxfpSelPollRx,
	    inScalar, 1, outScalar, &outCount);
	if (kr != KERN_SUCCESS) return krToNegErrno(kr);
	return (outScalar[0] != 0) ? 0 : -EAGAIN;
}

ssize_t gxfp_dev_read_record(struct gxfp_dev *dev,
                             void *buf,
                             size_t buf_cap,
                             struct gxfp_tap_hdr *out_hdr,
                             const uint8_t **out_payload,
                             size_t *out_payload_len) {
	if (!dev || dev->fd <= 0 || !dev->rx_chunk || !buf || !out_hdr) return -EINVAL;
	if (buf_cap < sizeof(*out_hdr) + GXFP_MP_CHUNK_MAX) return -EMSGSIZE;

	const struct gxfp_rx_record *rec = nullptr;
	int rc = readChunkIoKit(dev, 0, &rec);
	if (rc != 0) return rc;

	uint16_t mp_len = 0;
	if (!gxfp_mp_check_head(rec->data, rec->len, &mp_len)) {
		return -EAGAIN;
	}

	const size_t total = 4u + static_cast<size_t>(mp_len);
	if (total > buf_cap - sizeof(*out_hdr)) return -EMSGSIZE;

	uint8_t *frame = static_cast<uint8_t *>(buf) + sizeof(*out_hdr);
	size_t copied = gxfp_mp_rx_chunk(total);
	if (copied > rec->len) copied = rec->len;
	memcpy(frame, rec->data, copied);

	while (copied < total) {
		size_t chunk = gxfp_mp_rx_chunk(total - copied);
		rc = readChunkIoKit(dev, dev->irq_timeout_ms ? dev->irq_timeout_ms : 500u, &rec);
		if (rc != 0) return rc;
		if (chunk > rec->len) chunk = rec->len;
		memcpy(frame + copied, rec->data, chunk);
		copied += chunk;
	}

	struct gxfp_tap_hdr hdr {};
	hdr.len = mp_len;
	hdr.type = frame[0] >> 4;
	struct timespec ts {};
	clock_gettime(CLOCK_MONOTONIC, &ts);
	hdr.ts_ns = static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
	memcpy(hdr.head16, frame + 4, mp_len < sizeof(hdr.head16) ? mp_len : sizeof(hdr.head16));

	*out_hdr = hdr;
	if (out_payload) *out_payload = frame + 4;
	if (out_payload_len) *out_payload_len = mp_len;
	return static_cast<ssize_t>(sizeof(hdr) + mp_len);
}

int gxfp_dev_send_packet(struct gxfp_dev *dev,
                         uint8_t mp_type,
                         const void *payload,
                         uint16_t payload_len) {
	if (!dev || dev->fd <= 0) return -EINVAL;
	if (payload_len && !payload) return -EINVAL;
	if (payload_len > GXFP_MP_MAX_PAYLOAD) return -EMSGSIZE;

	uint8_t mp[4u + GXFP_MP_MAX_PAYLOAD];
	uint8_t tx[GXFP_MP_TX_BUFFER_SIZE];

	const int mp_len = gxfp_mp_build(mp_type, static_cast<const uint8_t *>(payload),
	                                 payload_len, mp, sizeof(mp));
	if (mp_len < 0) return mp_len;

	const int tx_len = gxfp_mp_wrap(mp, static_cast<size_t>(mp_len),
	                                &dev->seq16, tx, sizeof(tx));
	if (tx_len < 0) return tx_len;

	if (getenv("MBE_GXFP_DEBUG")) {
		fprintf(stderr, "  [TX] mp_type=0x%x payload_len=%u tx_len=%d head:",
		        mp_type, payload_len, tx_len);
		const uint8_t *p = static_cast<const uint8_t *>(payload);
		for (uint16_t i = 0; i < payload_len && i < 20; ++i) fprintf(stderr, " %02x", p[i]);
		fprintf(stderr, "\n");
	}

	const io_connect_t conn = static_cast<io_connect_t>(dev->fd);
	const kern_return_t kr = IOConnectCallStructMethod(
	    conn, mbegxfp::kMbeGxfpSelWriteTx, tx, static_cast<size_t>(tx_len), nullptr, nullptr);
	return krToNegErrno(kr);
}

int gxfp_dev_flush_rxq(struct gxfp_dev *dev) {
	if (!dev || dev->fd <= 0) return -EINVAL;
	const io_connect_t conn = static_cast<io_connect_t>(dev->fd);
	uint64_t inScalar[1] = { 1 }; // drain pending HW RX chunks
	uint64_t outScalar[1] = { 0 };
	uint32_t outCount = 1;
	const kern_return_t kr = IOConnectCallScalarMethod(
	    conn, mbegxfp::kMbeGxfpSelFlushRx, inScalar, 1, outScalar, &outCount);
	return krToNegErrno(kr);
}

} // extern "C"
