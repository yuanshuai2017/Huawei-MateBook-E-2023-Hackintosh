// SPDX-License-Identifier: MIT
// mbe_gxfp_probe.cpp — Phase 1/2 macOS Userspace Diagnostic & Handshake Tool
// for Goodix GXFP5130 via MbeGxfp5130.kext IOUserClient.

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <unistd.h>
#include <vector>

#include "MbeGxfpUserClient.h"

namespace {

constexpr uint8_t  kMpWrapperMagic = 0xF0u;
constexpr uint8_t  kMpTypeCmd      = 0x0Au;
constexpr uint8_t  kMpTypeTls      = 0x0Bu;
constexpr uint8_t  kMpTypeNotice   = 0x0Cu;
constexpr uint8_t  kGoodixCkSeed   = 0xAAu;
constexpr uint16_t kMpLenMax       = 0x6C00u;

constexpr uint8_t  kCmdSendNop         = 0x01u;
constexpr uint8_t  kCmdGetImage        = 0x20u;
constexpr uint8_t  kCmdRegRead         = 0x82u;
constexpr uint8_t  kCmdResetDevice     = 0xA2u;
constexpr uint8_t  kCmdReadOtp         = 0xA6u;
constexpr uint8_t  kCmdFirmwareVersion = 0xA8u;
constexpr uint8_t  kCmdQueryMcuState   = 0xAEu;
constexpr uint8_t  kCmdTriggerMcuState = 0xAFu;
constexpr uint8_t  kCmdAck             = 0xB0u;
constexpr uint8_t  kCmdPresetPskRead   = 0xE4u;

static uint64_t monoMs() {
	struct timespec ts {};
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return static_cast<uint64_t>(ts.tv_sec) * 1000ull + static_cast<uint64_t>(ts.tv_nsec) / 1000000ull;
}

static uint16_t seedSeq16() {
	struct timespec ts {};
	struct tm tm {};
	clock_gettime(CLOCK_REALTIME, &ts);
	localtime_r(&ts.tv_sec, &tm);
	return static_cast<uint16_t>((static_cast<uint32_t>(tm.tm_sec) * 1000u +
	                              static_cast<uint32_t>(ts.tv_nsec / 1000000L)) & 0xFFFFu);
}

static uint8_t goodixChecksum(uint8_t cmd, uint16_t declLen, const uint8_t *payload, size_t payloadLen) {
	uint32_t sum = cmd + (declLen & 0xFFu) + ((declLen >> 8) & 0xFFu);
	for (size_t i = 0; i < payloadLen; ++i) sum += payload[i];
	return static_cast<uint8_t>(kGoodixCkSeed - static_cast<uint8_t>(sum));
}

struct GoodixFrame {
	bool           valid = false;
	bool           ckOk = false;
	uint8_t        cmd = 0;
	uint16_t       declLen = 0;
	const uint8_t *payload = nullptr;
	uint16_t       payloadLen = 0;
};

static bool parseGoodixFrame(const uint8_t *buf, size_t len, GoodixFrame &out) {
	out = {};
	if (!buf || len < 4) return false;
	const uint8_t cmd = buf[0];
	const uint16_t declLen = static_cast<uint16_t>(buf[1] | (buf[2] << 8));
	if (declLen < 1) return false;
	const uint16_t payloadLen = static_cast<uint16_t>(declLen - 1u);
	if (3u + payloadLen + 1u > len) return false;
	out.cmd = cmd;
	out.declLen = declLen;
	out.payload = buf + 3;
	out.payloadLen = payloadLen;
	out.ckOk = (goodixChecksum(cmd, declLen, out.payload, payloadLen) == buf[3u + payloadLen]);
	out.valid = true;
	return true;
}

static bool mpCheckHead(const uint8_t *buf, size_t len, uint8_t &outType, uint16_t &outMpLen) {
	if (!buf || len < 4) return false;
	const uint8_t flags = buf[0];
	const uint8_t type = flags >> 4;
	if (type != kMpTypeCmd && type != kMpTypeTls && type != kMpTypeNotice) return false;
	const uint16_t mpLen = static_cast<uint16_t>(buf[1] | (buf[2] << 8));
	if (mpLen >= kMpLenMax) return false;
	const uint8_t ck = static_cast<uint8_t>(flags + buf[1] + buf[2]);
	if (buf[3] != ck) return false;
	outType = type;
	outMpLen = mpLen;
	return true;
}

class GxfpClient {
	io_connect_t fConn = IO_OBJECT_NULL;
	uint16_t     fSeq16 = 0;

public:
	~GxfpClient() { close(); }

	bool open(uint32_t type = 0) {
		io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("MbeGxfp5130"));
		if (!svc) {
			fprintf(stderr, "MbeGxfp5130 IOService not found (is MbeGxfp5130.kext loaded?)\n");
			return false;
		}
		const kern_return_t kr = IOServiceOpen(svc, mach_task_self(), type, &fConn);
		IOObjectRelease(svc);
		if (kr != KERN_SUCCESS) {
			fprintf(stderr, "IOServiceOpen failed: 0x%08x (need sudo/root or device busy)\n", kr);
			fConn = IO_OBJECT_NULL;
			return false;
		}
		fSeq16 = seedSeq16();
		return true;
	}

	void close() {
		if (fConn != IO_OBJECT_NULL) {
			IOServiceClose(fConn);
			fConn = IO_OBJECT_NULL;
		}
	}

	bool getStatus(mbegxfp::MbeGxfpStatusOut &out) {
		size_t outSize = sizeof(out);
		const kern_return_t kr = IOConnectCallStructMethod(
		    fConn, mbegxfp::kMbeGxfpSelGetStatus, nullptr, 0, &out, &outSize);
		if (kr != KERN_SUCCESS) {
			fprintf(stderr, "GetStatus failed: 0x%08x\n", kr);
			return false;
		}
		return true;
	}

	bool flushRx(bool drainHw, uint32_t *outDrained = nullptr) {
		uint64_t inScalar[1] = { drainHw ? 1ull : 0ull };
		uint64_t outScalar[1] = { 0 };
		uint32_t outCount = 1;
		const kern_return_t kr = IOConnectCallScalarMethod(
		    fConn, mbegxfp::kMbeGxfpSelFlushRx, inScalar, 1, outScalar, &outCount);
		if (kr != KERN_SUCCESS) return false;
		if (outDrained) *outDrained = static_cast<uint32_t>(outScalar[0]);
		return true;
	}

	bool setConfig(uint32_t cfgFlags) {
		uint64_t inScalar[1] = { cfgFlags };
		return IOConnectCallScalarMethod(
		    fConn, mbegxfp::kMbeGxfpSelSetConfig, inScalar, 1, nullptr, nullptr) == KERN_SUCCESS;
	}

	bool peekMailbox(uint32_t offset, uint8_t *outBuf, size_t len) {
		uint64_t inScalar[1] = { offset };
		size_t outSize = len;
		return IOConnectCallMethod(
		    fConn, mbegxfp::kMbeGxfpSelPeekMailbox,
		    inScalar, 1, nullptr, 0,
		    nullptr, nullptr, outBuf, &outSize) == KERN_SUCCESS;
	}

	bool writeRaw(const uint8_t *buf, size_t len) {
		const kern_return_t kr = IOConnectCallStructMethod(
		    fConn, mbegxfp::kMbeGxfpSelWriteTx, buf, len, nullptr, nullptr);
		return kr == KERN_SUCCESS;
	}

	kern_return_t readChunk(uint32_t timeoutMs, mbegxfp::MbeGxfpRxRecord &rec) {
		uint64_t inScalar[1] = { timeoutMs };
		size_t outSize = sizeof(rec);
		return IOConnectCallMethod(
		    fConn, mbegxfp::kMbeGxfpSelReadRx,
		    inScalar, 1, nullptr, 0,
		    nullptr, nullptr, &rec, &outSize);
	}

	bool sendMpPacket(uint8_t mpType, const uint8_t *payload, uint16_t payloadLen) {
		const size_t mpLen = 4u + payloadLen;
		const size_t pad = (8u - (mpLen & 7u)) & 7u;
		const size_t txLen = 8u + mpLen + pad;
		if (txLen > mbegxfp::kGxfpTxMax) return false;

		uint8_t tx[mbegxfp::kGxfpTxMax] = {};
		fSeq16 = static_cast<uint16_t>((fSeq16 + 1u) & 0xFFFFu);

		// 8-byte eSPI wrapper
		tx[0] = kMpWrapperMagic;
		tx[1] = static_cast<uint8_t>(mpLen & 0xFFu);
		tx[2] = static_cast<uint8_t>((mpLen >> 8) & 0xFFu);
		tx[3] = static_cast<uint8_t>(tx[0] + tx[1] + tx[2]);
		tx[4] = static_cast<uint8_t>(fSeq16 & 0xFFu);
		tx[5] = static_cast<uint8_t>((fSeq16 >> 8) & 0xFFu);

		// 4-byte MP header
		tx[8]  = static_cast<uint8_t>((mpType & 0x0Fu) << 4);
		tx[9]  = static_cast<uint8_t>(payloadLen & 0xFFu);
		tx[10] = static_cast<uint8_t>((payloadLen >> 8) & 0xFFu);
		tx[11] = static_cast<uint8_t>(tx[8] + tx[9] + tx[10]);
		if (payloadLen && payload) {
			memcpy(tx + 12, payload, payloadLen);
		}
		return writeRaw(tx, txLen);
	}

	bool readMpRecord(uint32_t timeoutMs, uint8_t &outType, std::vector<uint8_t> &outPayload) {
		mbegxfp::MbeGxfpRxRecord rec {};
		const kern_return_t kr = readChunk(timeoutMs, rec);
		if (kr != KERN_SUCCESS) return false;

		uint16_t mpLen = 0;
		if (!mpCheckHead(rec.data, rec.len, outType, mpLen)) {
			return false;
		}
		const size_t total = 4u + mpLen;
		std::vector<uint8_t> frame(total);
		size_t copied = (total < rec.len) ? total : rec.len;
		memcpy(frame.data(), rec.data, copied);

		while (copied < total) {
			mbegxfp::MbeGxfpRxRecord nextRec {};
			if (readChunk(500, nextRec) != KERN_SUCCESS) return false;
			size_t need = total - copied;
			if (need > nextRec.len) need = nextRec.len;
			memcpy(frame.data() + copied, nextRec.data, need);
			copied += need;
		}

		outPayload.assign(frame.begin() + 4, frame.end());
		return true;
	}

	bool sendGoodixCmd(uint8_t cmd, const uint8_t *payload, uint16_t payloadLen) {
		std::vector<uint8_t> buf(4u + payloadLen);
		const uint16_t declLen = static_cast<uint16_t>(1u + payloadLen);
		buf[0] = cmd;
		buf[1] = static_cast<uint8_t>(declLen & 0xFFu);
		buf[2] = static_cast<uint8_t>((declLen >> 8) & 0xFFu);
		if (payloadLen && payload) memcpy(buf.data() + 3, payload, payloadLen);
		buf[3u + payloadLen] = goodixChecksum(cmd, declLen, payload, payloadLen);
		return sendMpPacket(kMpTypeCmd, buf.data(), static_cast<uint16_t>(buf.size()));
	}

	bool goodixRequest(uint8_t reqCmd, uint8_t expectCmd, const uint8_t *payload, uint16_t payloadLen,
	                   std::vector<uint8_t> &outBody, int tries = 3, uint32_t timeoutMs = 500) {
		for (int attempt = 0; attempt < tries; ++attempt) {
			if (!sendGoodixCmd(reqCmd, payload, payloadLen)) return false;
			const uint64_t deadline = monoMs() + timeoutMs;
			while (monoMs() < deadline) {
				const uint64_t rem = deadline - monoMs();
				uint8_t mpType = 0;
				std::vector<uint8_t> rec;
				if (!readMpRecord(static_cast<uint32_t>(rem), mpType, rec)) {
					break;
				}
				if (mpType != kMpTypeCmd) continue;
				GoodixFrame f;
				if (!parseGoodixFrame(rec.data(), rec.size(), f) || !f.valid) continue;
				if (f.cmd == expectCmd) {
					outBody = std::move(rec);
					return true;
				}
			}
		}
		return false;
	}
};

static const char *variantName(uint16_t chipId) {
	switch (chipId) {
	case 0x2208: return "MilanG";
	case 0x2205: return "MilanL";
	case 0x2503:
	case 0x2504: return "ChicagoHS";
	case 0x2507:
	case 0x2508:
	case 0x2510: return "ChicagoT";
	default:     return "Unknown";
	}
}

static void printStatus(const mbegxfp::MbeGxfpStatusOut &st) {
	printf("MbeGxfp5130 Status (ABI v%u):\n", st.abiVersion);
	printf("  flags:         0x%02x (hwReady=%u gpiosResolved=%u gpiosConfigured=%u ro=%u susp=%u clientOpen=%u strobeAL=%u irqAL=%u)\n",
	       st.flags, (st.flags >> 0) & 1, (st.flags >> 1) & 1, (st.flags >> 2) & 1,
	       (st.flags >> 3) & 1, (st.flags >> 4) & 1, (st.flags >> 5) & 1,
	       (st.flags >> 6) & 1, (st.flags >> 7) & 1);
	printf("  mmio:          0x%08llx (len=0x%x)\n", (unsigned long long)st.mmioPhys, st.mmioLen);
	printf("  irqLevelLive:  %u\n", st.irqLevelLive);
	printf("  GPIN (irq):    pad=0x%08x phys=0x%08llx boot=0x%08x live=0x%08x cfg1=0x%08x\n",
	       st.gpioIrq.padId, (unsigned long long)st.gpioIrq.padPhys,
	       st.gpioIrq.padCfgBefore, st.gpioIrq.padCfgLive, st.gpioIrq.padCfg1Live);
	printf("  SPIN (wdone):  pad=0x%08x phys=0x%08llx boot=0x%08x live=0x%08x cfg1=0x%08x\n",
	       st.gpioWriteDone.padId, (unsigned long long)st.gpioWriteDone.padPhys,
	       st.gpioWriteDone.padCfgBefore, st.gpioWriteDone.padCfgLive, st.gpioWriteDone.padCfg1Live);
	printf("  CPIN (rdone):  pad=0x%08x phys=0x%08llx boot=0x%08x live=0x%08x cfg1=0x%08x\n",
	       st.gpioReadDone.padId, (unsigned long long)st.gpioReadDone.padPhys,
	       st.gpioReadDone.padCfgBefore, st.gpioReadDone.padCfgLive, st.gpioReadDone.padCfg1Live);
	printf("  counters:      tx=%llu rx=%llu flush=%llu suspend=%u resume=%u\n",
	       (unsigned long long)st.txCount, (unsigned long long)st.rxCount,
	       (unsigned long long)st.flushCount, st.suspendCount, st.resumeCount);
	printf("  bootTxHead:   ");
	for (int i = 0; i < 16; ++i) printf(" %02x", st.bootTxHead[i]);
	printf("\n  bootRxHead:   ");
	for (int i = 0; i < 16; ++i) printf(" %02x", st.bootRxHead[i]);
	printf("\n");
}

static int runProbeInfo() {
	GxfpClient cli;
	if (!cli.open(0)) return 1;

	mbegxfp::MbeGxfpStatusOut st {};
	if (cli.getStatus(st)) {
		printStatus(st);
		printf("\n");
	}

	uint32_t drained = 0;
	cli.flushRx(true, &drained);
	printf("Flushed %u pending RX chunk(s)\n", drained);

	// 1. Read MCU Firmware Version (0xA8)
	{
		const uint8_t req[2] = { 0x00, 0x00 };
		std::vector<uint8_t> body;
		if (cli.goodixRequest(kCmdFirmwareVersion, kCmdFirmwareVersion, req, sizeof(req), body, 3, 600)) {
			GoodixFrame f;
			if (parseGoodixFrame(body.data(), body.size(), f) && f.payloadLen > 0) {
				std::string fw(reinterpret_cast<const char *>(f.payload), f.payloadLen);
				while (!fw.empty() && fw.back() == '\0') fw.pop_back();
				printf("Firmware Version: %s (ckOk=%d len=%u)\n", fw.c_str(), f.ckOk ? 1 : 0, f.payloadLen);
			}
		} else {
			printf("Firmware Version: TIMEOUT/FAIL\n");
		}
	}

	// 2. Query MCU State (0xAF -> 0xAE)
	{
		struct timespec ts {};
		clock_gettime(CLOCK_REALTIME, &ts);
		const uint16_t tsu16 = static_cast<uint16_t>((ts.tv_sec % 60) * 1000u + ts.tv_nsec / 1000000u);
		const uint8_t trig[5] = { 0x55, static_cast<uint8_t>(tsu16 & 0xFFu),
		                          static_cast<uint8_t>((tsu16 >> 8) & 0xFFu), 0x00, 0x00 };
		std::vector<uint8_t> body;
		if (cli.goodixRequest(kCmdTriggerMcuState, kCmdQueryMcuState, trig, sizeof(trig), body, 2, 600)) {
			GoodixFrame f;
			if (parseGoodixFrame(body.data(), body.size(), f) && f.payloadLen >= 20) {
				const uint8_t *p = f.payload;
				printf("MCU State (len=%u ckOk=%d):\n", f.payloadLen, f.ckOk ? 1 : 0);
				printf("  version=%u pov_valid=%u tls_connected=%u locked=%u captured=%u(%u)\n",
				       p[0], (p[1] >> 0) & 1, (p[1] >> 1) & 1, (p[1] >> 3) & 1,
				       (p[2] >> 4) & 0xF, p[2] & 0xF);
				printf("  byte9=0x%02x (pba=%u tls_session=%u pov=%u) byte15=0x%02x\n",
				       p[9], (p[9] >> 4) & 1, (p[9] >> 5) & 1, (p[9] >> 6) & 1, p[15]);
			}
		} else {
			printf("MCU State: TIMEOUT/FAIL\n");
		}
	}

	// 3. Read Chip ID (soft sensor reset 0xA2 + 0x20 + reg read 0x0000)
	uint16_t chipId = 0;
	for (int attempt = 0; attempt < 3; ++attempt) {
		const uint8_t rst[2] = { 0x01, 0x14 }; // reset sensor, delay=0x14
		std::vector<uint8_t> ack;
		(void)cli.goodixRequest(kCmdResetDevice, kCmdAck, rst, sizeof(rst), ack, 1, 500);
		const uint8_t gi[2] = { 0x01, 0x00 };
		(void)cli.sendGoodixCmd(kCmdGetImage, gi, sizeof(gi));
		usleep(2000);
		cli.flushRx(true);

		const uint8_t regReq[5] = { 0x00, 0x00, 0x00, 0x04, 0x00 };
		std::vector<uint8_t> body;
		if (cli.goodixRequest(kCmdRegRead, kCmdRegRead, regReq, sizeof(regReq), body, 2, 500)) {
			GoodixFrame f;
			if (parseGoodixFrame(body.data(), body.size(), f) && f.payloadLen >= 4) {
				chipId = static_cast<uint16_t>(f.payload[1] | (f.payload[2] << 8));
				if (chipId != 0x0000 && chipId != 0xFFFF) break;
			}
		}
		const uint8_t nop[8] = { kCmdSendNop, 0x05, 0x00, 0, 0, 0, 0, 0x88 };
		for (int i = 0; i < 3; ++i) cli.sendMpPacket(kMpTypeCmd, nop, sizeof(nop));
	}
	if (chipId != 0 && chipId != 0xFFFF) {
		printf("Chip ID: 0x%04x (%s)\n", chipId, variantName(chipId));
	} else {
		printf("Chip ID: FAILED (0x%04x)\n", chipId);
	}

	// 4. Read OTP (0xA6)
	{
		const uint8_t req[2] = { 0x00, 0x00 };
		std::vector<uint8_t> body;
		if (cli.goodixRequest(kCmdReadOtp, kCmdReadOtp, req, sizeof(req), body, 4, 500)) {
			GoodixFrame f;
			if (parseGoodixFrame(body.data(), body.size(), f)) {
				printf("OTP (%u bytes, ckOk=%d):", f.payloadLen, f.ckOk ? 1 : 0);
				for (uint16_t i = 0; i < f.payloadLen; ++i) {
					if ((i % 16) == 0) printf("\n  %02x:", i);
					printf(" %02x", f.payload[i]);
				}
				printf("\n");
			}
		} else {
			printf("OTP: TIMEOUT/FAIL\n");
		}
	}

	// 5. Read Preset PSK metadata presence (0xE4 for BB010002)
	{
		const uint8_t req[4] = { 0x02, 0x00, 0x01, 0xBB }; // LE32 0xBB010002
		std::vector<uint8_t> body;
		if (cli.goodixRequest(kCmdPresetPskRead, kCmdPresetPskRead, req, sizeof(req), body, 2, 600)) {
			GoodixFrame f;
			if (parseGoodixFrame(body.data(), body.size(), f) && f.payloadLen >= 9) {
				const uint8_t status = f.payload[0];
				const uint32_t dt = static_cast<uint32_t>(f.payload[1]) |
				                    (static_cast<uint32_t>(f.payload[2]) << 8) |
				                    (static_cast<uint32_t>(f.payload[3]) << 16) |
				                    (static_cast<uint32_t>(f.payload[4]) << 24);
				const uint32_t plen = static_cast<uint32_t>(f.payload[5]) |
				                      (static_cast<uint32_t>(f.payload[6]) << 8) |
				                      (static_cast<uint32_t>(f.payload[7]) << 16) |
				                      (static_cast<uint32_t>(f.payload[8]) << 24);
				printf("Preset PSK BB010002: status=0x%02x dt=0x%08x payload_len=%u (frame_len=%u)\n",
				       status, dt, plen, f.payloadLen);
			}
		} else {
			printf("Preset PSK BB010002: TIMEOUT/FAIL\n");
		}
	}

	return 0;
}

} // namespace

int main(int argc, char **argv) {
	const char *cmd = (argc >= 2) ? argv[1] : "status";
	if (strcmp(cmd, "status") == 0) {
		GxfpClient cli;
		if (!cli.open(1)) return 1;
		mbegxfp::MbeGxfpStatusOut st {};
		if (!cli.getStatus(st)) return 1;
		printStatus(st);
		return 0;
	}
	if (strcmp(cmd, "info") == 0 || strcmp(cmd, "probe") == 0) {
		return runProbeInfo();
	}
	if (strcmp(cmd, "flush") == 0) {
		GxfpClient cli;
		if (!cli.open(0)) return 1;
		uint32_t drained = 0;
		if (!cli.flushRx(true, &drained)) {
			fprintf(stderr, "Flush failed\n");
			return 1;
		}
		printf("Drained %u RX chunk(s)\n", drained);
		return 0;
	}
	if (strcmp(cmd, "peek") == 0) {
		GxfpClient cli;
		if (!cli.open(1)) return 1;
		uint8_t tx[64] = {}, rx[64] = {};
		cli.peekMailbox(0x000, tx, sizeof(tx));
		cli.peekMailbox(0x200, rx, sizeof(rx));
		printf("TX[0..63]:");
		for (int i = 0; i < 64; ++i) { if ((i % 16) == 0) printf("\n  %03x:", i); printf(" %02x", tx[i]); }
		printf("\nRX[0..63]:");
		for (int i = 0; i < 64; ++i) { if ((i % 16) == 0) printf("\n  %03x:", 0x200 + i); printf(" %02x", rx[i]); }
		printf("\n");
		return 0;
	}
	fprintf(stderr, "Usage: %s [status | info | flush | peek]\n", argv[0]);
	return 2;
}
