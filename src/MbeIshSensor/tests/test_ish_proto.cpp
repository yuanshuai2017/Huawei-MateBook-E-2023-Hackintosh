// SPDX-License-Identifier: MIT
// Host unit tests for MbeIshProto.h (compiled with -fsanitize=address,undefined).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../MbeIshProto.h"

static int gPass = 0;
static int gFail = 0;

#define CHECK(cond) do { \
	if (cond) { gPass++; } \
	else { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond); gFail++; } \
} while (0)

static void testDoorbellAndHeaders() {
	const uint32_t mng = mbeish::ipcBuildMngMsg(mbeish::kMngResetNotifyAck, 4);
	CHECK(mbeish::drblIsBusy(mng));
	CHECK(mbeish::drblProtocol(mng) == mbeish::kIpcProtoMng);
	CHECK(mbeish::drblMngCmd(mng) == mbeish::kMngResetNotifyAck);
	CHECK(mbeish::drblLength(mng) == 4);

	const uint32_t tp = mbeish::ipcBuildHeader(8, mbeish::kIpcProtoIshtp, true);
	CHECK(mbeish::drblIsBusy(tp));
	CHECK(mbeish::drblProtocol(tp) == mbeish::kIpcProtoIshtp);
	CHECK(mbeish::drblLength(tp) == 8);

	const uint32_t hdr = mbeish::ishtpPackHdr(0x05, 0x01, 124, true);
	mbeish::IshtpMsgHdr s = {};
	memcpy(&s, &hdr, 4);
	CHECK(s.fw_addr == 0x05);
	CHECK(s.host_addr == 0x01);
	CHECK(s.length == 124);
	CHECK(s.reserved == 0);
	CHECK(s.msg_complete == 1);

	CHECK(mbeish::fwStsState(0x0361F23Bu) == mbeish::kFwStateSensorAppRunning);
	CHECK(mbeish::fwStsIsReady(0x0361F23Bu));
	CHECK(!mbeish::fwStsIsReady(0x00004238u));
}

static void testGuidAndBitmap() {
	char str[40] = {};
	mbeish::formatGuid(mbeish::kHidClientGuid, str);
	CHECK(strcmp(str, "33AECD58-B679-4E54-9BD9-A04D34F0C226") == 0);
	CHECK(mbeish::guidEqual(mbeish::kHidClientGuid, mbeish::kHidClientGuid));

	uint8_t map[32] = {};
	map[0] = 0x3E; // real MateBook E 2023 bitmap: bits 1,2,3,4,5
	CHECK(mbeish::findNextSetBit256(map, 0) == 1);
	CHECK(mbeish::findNextSetBit256(map, 2) == 2);
	CHECK(mbeish::findNextSetBit256(map, 3) == 3);
	CHECK(mbeish::findNextSetBit256(map, 6) == -1);
}

static void testScalingAndUtf16() {
	// Accel micro-g (exp=-6) -> milli-g
	CHECK(mbeish::scaleSignedToMilli(-981000, -6) == -981);
	CHECK(mbeish::scaleSignedToMilli(1000500, -6) == 1001);
	CHECK(mbeish::scaleSignedToMilli(-1000500, -6) == -1001);
	// ALS milli-lux (exp=-3) -> milli-lux
	CHECK(mbeish::scaleUnsignedToMilli(125400, -3) == 125400);
	// exp=0 (whole lux) -> milli-lux
	CHECK(mbeish::scaleUnsignedToMilli(50, 0) == 50000);
	// exp=-2 (centi-lux) -> milli-lux
	CHECK(mbeish::scaleUnsignedToMilli(123, -2) == 1230);

	const uint8_t utf16[] = { 'I',0, 'S',0, 'H',0, ' ',0, 'A',0, 'L',0, 'S',0, 0,0, 'X',0 };
	char ascii[16] = {};
	mbeish::decodeUtf16LeToAscii(utf16, sizeof(utf16), ascii, sizeof(ascii));
	CHECK(strcmp(ascii, "ISH ALS") == 0);
}

static void testRealMateBookIshAccelAndAlsDesc() {
	// Exact byte-for-byte slice of MateBook E 2023 dev[1] RID 1 (Accelerometer3D, 0x73) + RID 2 (SimpleOrient, 0x8F)
	// wrapped in top-level SensorCollection (05 20 09 01 A1 00 ... C0)
	const uint8_t desc[] = {
		0x05, 0x20, 0x09, 0x01, 0xa1, 0x00,
		// RID 1: Accelerometer3D
		0x85, 0x01, 0x05, 0x20, 0x09, 0x73, 0xa1, 0x00, 0x05, 0x20,
		// Prop_ReportingState (0x0316), byteOff=0, min=1, max=3
		0x0a, 0x16, 0x03, 0x15, 0x01, 0x25, 0x03, 0x75, 0x08, 0x95, 0x01,
		0xa1, 0x02, 0x0a, 0x40, 0x08, 0x0a, 0x41, 0x08, 0x0a, 0x42, 0x08, 0xb1, 0x00, 0xc0,
		// SensorState (0x0201), byteOff=1
		0x0a, 0x01, 0x02, 0x15, 0x01, 0x25, 0x07, 0x75, 0x08, 0x95, 0x01,
		0xa1, 0x02, 0x0a, 0x00, 0x08, 0x0a, 0x01, 0x08, 0xb1, 0x00, 0xc0,
		// Prop_ConnectionType (0x0309), byteOff=2
		0x0a, 0x09, 0x03, 0x15, 0x01, 0x25, 0x03, 0x75, 0x08, 0x95, 0x01,
		0xa1, 0x02, 0x0a, 0x30, 0x08, 0x0a, 0x31, 0x08, 0xb1, 0x00, 0xc0,
		// Prop_PowerState (0x0319), byteOff=3, min=1, max=6
		0x0a, 0x19, 0x03, 0x15, 0x01, 0x25, 0x06, 0x75, 0x08, 0x95, 0x01,
		0xa1, 0x02, 0x0a, 0x50, 0x08, 0x0a, 0x51, 0x08, 0xb1, 0x00, 0xc0,
		// Prop_MinReportInterval (0x0304), byteOff=4, u32
		0x0a, 0x04, 0x03, 0x15, 0x00, 0x27, 0xff, 0xff, 0xff, 0xff, 0x75, 0x20, 0x95, 0x01, 0x55, 0x00, 0xb1, 0x02,
		// Prop_ReportInterval (0x030e), byteOff=8, u32
		0x0a, 0x0e, 0x03, 0x15, 0x00, 0x27, 0xff, 0xff, 0xff, 0xff, 0x75, 0x20, 0x95, 0x01, 0x55, 0x00, 0xb1, 0x02,
		// Mod_ChangeSensAbs_Accel (0x1452), byteOff=12, u32, exp=-6 (0x0a)
		0x0a, 0x52, 0x14, 0x17, 0x00, 0x00, 0x00, 0x00, 0x27, 0xff, 0xff, 0xff, 0xff, 0x75, 0x20, 0x95, 0x01, 0x55, 0x0a, 0xb1, 0x02,
		// INPUT: SensorState (0x0201) byteOff=0, SensorEvent (0x0202) byteOff=1
		0x05, 0x20,
		0x0a, 0x01, 0x02, 0x15, 0x01, 0x25, 0x07, 0x75, 0x08, 0x95, 0x01, 0xa1, 0x02, 0x0a, 0x00, 0x08, 0x81, 0x00, 0xc0,
		0x0a, 0x02, 0x02, 0x15, 0x01, 0x25, 0x06, 0x75, 0x08, 0x95, 0x01, 0xa1, 0x02, 0x0a, 0x10, 0x08, 0x81, 0x00, 0xc0,
		// AccelX/Y/Z: byteOff=2, 6, 10, i32, exp=-6 (0x0a)
		0x0a, 0x53, 0x04, 0x17, 0x00, 0x00, 0x00, 0x80, 0x27, 0xff, 0xff, 0xff, 0x7f, 0x75, 0x20, 0x95, 0x01, 0x55, 0x0a, 0x81, 0x02,
		0x0a, 0x54, 0x04, 0x17, 0x00, 0x00, 0x00, 0x80, 0x27, 0xff, 0xff, 0xff, 0x7f, 0x75, 0x20, 0x95, 0x01, 0x55, 0x0a, 0x81, 0x02,
		0x0a, 0x55, 0x04, 0x17, 0x00, 0x00, 0x00, 0x80, 0x27, 0xff, 0xff, 0xff, 0x7f, 0x75, 0x20, 0x95, 0x01, 0x55, 0x0a, 0x81, 0x02,
		0xc0,
		// RID 4: AmbientLight (0x0041)
		0x85, 0x04, 0x05, 0x20, 0x09, 0x41, 0xa1, 0x00, 0x05, 0x20,
		0x0a, 0x16, 0x03, 0x15, 0x01, 0x25, 0x03, 0x75, 0x08, 0x95, 0x01, 0xa1, 0x02, 0x0a, 0x40, 0x08, 0xb1, 0x00, 0xc0,
		0x0a, 0x19, 0x03, 0x15, 0x01, 0x25, 0x06, 0x75, 0x08, 0x95, 0x01, 0xa1, 0x02, 0x0a, 0x50, 0x08, 0xb1, 0x00, 0xc0,
		// INPUT: Lux (0x04d1) u32 exp=-3 (0x0d), CCT (0x04d2) i32 exp=-3 (0x0d)
		0x0a, 0xd1, 0x04, 0x17, 0x00, 0x00, 0x00, 0x00, 0x27, 0xff, 0xff, 0xff, 0xff, 0x75, 0x20, 0x95, 0x01, 0x55, 0x0d, 0x81, 0x02,
		0x0a, 0xd2, 0x04, 0x17, 0x00, 0x00, 0x00, 0x80, 0x27, 0xff, 0xff, 0xff, 0x7f, 0x75, 0x20, 0x95, 0x01, 0x55, 0x0d, 0x81, 0x02,
		0xc0, 0xc0
	};

	mbeish::ParsedHidSensor sensors[8] = {};
	uint32_t cnt = 0;
	mbeish::parseHidSensors(1, 1, desc, sizeof(desc), sensors, 8, &cnt);
	CHECK(cnt == 2u);

	// Verify Accel3D parsed offsets & exponents
	const auto &acc = sensors[0];
	CHECK(acc.reportId == 1u);
	CHECK(acc.usage == mbeish::kSensorUsageAccel3D);
	CHECK(acc.featureBytes == 16u);
	CHECK(acc.inputBytes == 14u);
	CHECK(mbeish::fieldValid(acc.fReportingState) && acc.fReportingState.byteOff == 0u && acc.fReportingState.logicalMin == 1);
	CHECK(mbeish::fieldValid(acc.fPowerState) && acc.fPowerState.byteOff == 3u && acc.fPowerState.logicalMin == 1);
	CHECK(mbeish::fieldValid(acc.fMinInterval) && acc.fMinInterval.byteOff == 4u);
	CHECK(mbeish::fieldValid(acc.fReportInterval) && acc.fReportInterval.byteOff == 8u);
	CHECK(mbeish::fieldValid(acc.fChangeSensAbs) && acc.fChangeSensAbs.byteOff == 12u);
	CHECK(mbeish::fieldValid(acc.inAccelX) && acc.inAccelX.byteOff == 2u && acc.inAccelX.unitExp == -6 && mbeish::fieldSigned(acc.inAccelX));
	CHECK(mbeish::fieldValid(acc.inAccelY) && acc.inAccelY.byteOff == 6u && acc.inAccelY.unitExp == -6);
	CHECK(mbeish::fieldValid(acc.inAccelZ) && acc.inAccelZ.byteOff == 10u && acc.inAccelZ.unitExp == -6);

	// Test Feature Report RMW patcher (enable + minInterval clamping + disable)
	uint8_t feat[17] = {};
	feat[0] = 1; // reportId
	mbeish::wrLe32(feat + 1 + 4, 50u);    // minInterval = 50ms
	mbeish::wrLe32(feat + 1 + 12, 9999u); // old sensitivity
	CHECK(mbeish::patchSensorFeatureReport(acc, feat, sizeof(feat), true, 200u));
	CHECK(feat[1 + 0] == 2u); // ReportingState = AllEvents (1+1)
	CHECK(feat[1 + 3] == 2u); // PowerState = D0 (1+1)
	CHECK(mbeish::rdLe32(feat + 1 + 8) == 200u);
	CHECK(mbeish::rdLe32(feat + 1 + 12) == 0u);

	// Low-power non-zero change sensitivity (40 mg @ exp=-6 -> 40000 micro-g)
	CHECK(mbeish::scaleMilliToRaw(40ull, -6) == 40000u);
	CHECK(mbeish::scaleMilliToRaw(1500ull, -3) == 1500u);
	CHECK(mbeish::scaleMilliToRaw(40ull, -2) == 4u);
	CHECK(mbeish::scaleMilliToRaw(1500ull, 0) == 2u);
	CHECK(mbeish::scaleMilliToRaw(0ull, -6) == 0u);
	CHECK(mbeish::patchSensorFeatureReport(acc, feat, sizeof(feat), true, 250u, 40ull));
	CHECK(mbeish::rdLe32(feat + 1 + 8) == 250u);
	CHECK(mbeish::rdLe32(feat + 1 + 12) == 40000u);

	CHECK(mbeish::patchSensorFeatureReport(acc, feat, sizeof(feat), false, 0u));
	CHECK(feat[1 + 0] == 1u); // NoEvents
	CHECK(feat[1 + 3] == 5u); // D3 Sleep

	// Test Accel Input decoding
	uint8_t accIn[14] = {};
	accIn[0] = 2; accIn[1] = 4;
	mbeish::wrLe32(accIn + 2, (uint32_t)(int32_t)12000);     // +12 mg
	mbeish::wrLe32(accIn + 6, (uint32_t)(int32_t)(-998000)); // -998 mg
	mbeish::wrLe32(accIn + 10, (uint32_t)(int32_t)(-45000)); // -45 mg
	int64_t vx = 0, vy = 0, vz = 0;
	CHECK(mbeish::readFieldSigned(accIn, sizeof(accIn), acc.inAccelX, &vx));
	CHECK(mbeish::readFieldSigned(accIn, sizeof(accIn), acc.inAccelY, &vy));
	CHECK(mbeish::readFieldSigned(accIn, sizeof(accIn), acc.inAccelZ, &vz));
	CHECK(mbeish::scaleSignedToMilli(vx, acc.inAccelX.unitExp) == 12);
	CHECK(mbeish::scaleSignedToMilli(vy, acc.inAccelY.unitExp) == -998);
	CHECK(mbeish::scaleSignedToMilli(vz, acc.inAccelZ.unitExp) == -45);

	// Verify ALS parsed fields
	const auto &als = sensors[1];
	CHECK(als.reportId == 4u);
	CHECK(als.usage == mbeish::kSensorUsageAls);
	CHECK(mbeish::fieldValid(als.inLux) && als.inLux.byteOff == 0u && als.inLux.unitExp == -3 && !mbeish::fieldSigned(als.inLux));
	CHECK(mbeish::fieldValid(als.inCct) && als.inCct.byteOff == 4u && als.inCct.unitExp == -3 && mbeish::fieldSigned(als.inCct));

	uint8_t alsIn[8] = {};
	mbeish::wrLe32(alsIn + 0, 245000u);    // 245.000 lux
	mbeish::wrLe32(alsIn + 4, 6500000u);   // 6500.000 K
	uint64_t rlux = 0;
	int64_t rcct = 0;
	CHECK(mbeish::readFieldUnsigned(alsIn, sizeof(alsIn), als.inLux, &rlux));
	CHECK(mbeish::readFieldSigned(alsIn, sizeof(alsIn), als.inCct, &rcct));
	CHECK(mbeish::scaleUnsignedToMilli(rlux, als.inLux.unitExp) == 245000u);
	CHECK(mbeish::scaleSignedToMilli(rcct, als.inCct.unitExp) == 6500000);
}

int main() {
	testDoorbellAndHeaders();
	testGuidAndBitmap();
	testScalingAndUtf16();
	testRealMateBookIshAccelAndAlsDesc();
	printf("MbeIshProto host tests: %d passed, %d failed\n", gPass, gFail);
	return gFail ? 1 : 0;
}
