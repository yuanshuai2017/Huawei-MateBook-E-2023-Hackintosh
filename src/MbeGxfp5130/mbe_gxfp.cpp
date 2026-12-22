// SPDX-License-Identifier: MIT
// mbe_gxfp.cpp — All-in-one macOS CLI & GUI backend for Goodix GXFP5130 Fingerprint Sensor
// (info, diag, nav, reset, psk-init, psk-install, capture, enroll, verify, list, delete,
//  pam-enable, pam-disable, self-test).

#include "gxfp_sigfm.hpp"
#include "mbe_gxfp_cred.hpp"

extern "C" {
#include "gxfp/algo/common.h"
#include "gxfp/algo/image/decoder.h"
#include "gxfp/algo/payload/provision.h"
#include "gxfp/algo/sensor_cfg.h"
#include "gxfp/cmd/device_recovery_cmd.h"
#include "gxfp/cmd/mcu_state_cmd.h"
#include "gxfp/cmd/mode_cmd.h"
#include "gxfp/cmd/production_cmd.h"
#include "gxfp/cmd/register_cmd.h"
#include "gxfp/cmd/sensor_cfg_cmd.h"
#include "gxfp/cmd/version_cmd.h"
#include "gxfp/flow/device_recovery.h"
#include "gxfp/io/dev.h"
#include "gxfp/proto/sensor_variant.h"
#include "gxfp/tls/tls_constants.h"
#include "gxfp/tls/tls_session.h"
#include "gxfp_tool.h"
}

#include <cerrno>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <grp.h>
#include <libproc.h>
#include <poll.h>
#include <pwd.h>
#include <security/pam_appl.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <vector>

namespace {

constexpr const char *kDbRoot           = "/var/db/mbegxfp";
constexpr const char *kUsersDir         = "/var/db/mbegxfp/users";
constexpr const char *kAuthBackupDir    = "/var/db/mbegxfp/authdb_backup";
constexpr const char *kAuthTokenPath    = "/var/db/mbegxfp/.auth_token";
constexpr const char *kAdminFlagPath    = "/var/db/mbegxfp/.admin_auth_on";
constexpr const char *kScreenFlagPath   = "/var/db/mbegxfp/.screensaver_auth_on";
constexpr const char *kDefaultPskPath   = "/var/db/mbegxfp/psk_raw32.bin";
constexpr const char *kMetaPath         = "/var/db/mbegxfp/meta.txt";
constexpr const char *kSudoLocalPath    = "/etc/pam.d/sudo_local";
constexpr int         kDefaultThreshold = 15;
constexpr int         kMinKeypoints     = 12;

static volatile sig_atomic_t gCancel = 0;
static std::string gUiLogPath;
static std::string gPreviewPath;
static std::string gCancelFilePath;

static void onSignal(int) {
	gCancel = 1;
}

static void uiEvent(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void uiEvent(const char *fmt, ...) {
	if (gUiLogPath.empty()) return;
	FILE *f = fopen(gUiLogPath.c_str(), "a");
	if (!f) return;
	va_list ap;
	va_start(ap, fmt);
	vfprintf(f, fmt, ap);
	va_end(ap);
	fputc('\n', f);
	fflush(f);
	fclose(f);
	chmod(gUiLogPath.c_str(), 0644);
}

static bool checkCanceled() {
	if (gCancel) return true;
	if (!gCancelFilePath.empty()) {
		struct stat st {};
		if (stat(gCancelFilePath.c_str(), &st) == 0) {
			gCancel = 1;
			return true;
		}
	}
	return false;
}

static int waitFingerWithCancel(struct gxfp_tool *tool, int present, int timeoutMs) {
	int elapsed = 0;
	const int stepMs = 150;
	while (!checkCanceled()) {
		const int rem = timeoutMs - elapsed;
		if (rem <= 0) return -ETIMEDOUT;
		const int chunk = (rem < stepMs) ? rem : stepMs;
		const int r = gxfp_tool_wait_finger_cancelable(tool, present, chunk, &gCancel);
		if (r == 0) return 0;
		if (r != -ETIMEDOUT) return r;
		elapsed += chunk;
	}
	return -EINTR;
}

static bool ensureDbDirs() {
	if (mkdir(kDbRoot, 0711) != 0 && errno != EEXIST) return false;
	chmod(kDbRoot, 0711); // traversable for non-sensitive meta.txt, not listable
	if (mkdir(kUsersDir, 0700) != 0 && errno != EEXIST) return false;
	chmod(kUsersDir, 0700);
	return true;
}

static void updatePublicMeta() {
	if (!ensureDbDirs()) return;
	struct stat ps {};
	const bool hasPsk = (stat(kDefaultPskPath, &ps) == 0 && ps.st_size == 32);

	std::string content = hasPsk ? "psk=1\n" : "psk=0\n";
	struct stat fl {};
	content += (stat(kAdminFlagPath, &fl) == 0) ? "admin_auth=1\n" : "admin_auth=0\n";
	content += (stat(kScreenFlagPath, &fl) == 0) ? "screensaver_auth=1\n" : "screensaver_auth=0\n";
	if (DIR *d = opendir(kUsersDir)) {
		while (struct dirent *de = readdir(d)) {
			const std::string name = de->d_name;
			if (name.size() > 5 && name.substr(name.size() - 5) == ".gxfp") {
				const std::string user = name.substr(0, name.size() - 5);
				std::vector<mbegxfp::SigfmTemplate> t;
				if (mbegxfp::sigfmLoadUserTemplates(std::string(kUsersDir) + "/" + name, t)) {
					content += "user=" + user + ":" + std::to_string(t.size()) + "\n";
				}
			}
		}
		closedir(d);
	}
	if (DIR *cd = opendir(mbegxfp::kCredsDir)) {
		while (struct dirent *de = readdir(cd)) {
			const std::string name = de->d_name;
			if (name.size() > 5 && name.substr(name.size() - 5) == ".cred") {
				const std::string user = name.substr(0, name.size() - 5);
				content += "cred=" + user + ":1\n";
			}
		}
		closedir(cd);
	}

	const std::string tmp = std::string(kMetaPath) + ".tmp";
	FILE *f = fopen(tmp.c_str(), "wb");
	if (!f) return;
	fwrite(content.data(), 1, content.size(), f);
	fflush(f);
	fclose(f);
	chmod(tmp.c_str(), 0644);
	rename(tmp.c_str(), kMetaPath);
}

static void savePreviewIfWanted(const uint8_t *gray8, int cols, int rows) {
	if (gPreviewPath.empty() || !gray8) return;
	const std::string tmp = gPreviewPath + ".tmp";
	if (mbegxfp::saveGray8Pgm(tmp, gray8, cols, rows)) {
		chmod(tmp.c_str(), 0644);
		rename(tmp.c_str(), gPreviewPath.c_str());
	}
}

static bool isValidUsername(const char *u) {
	if (!u || !u[0]) return false;
	for (const char *p = u; *p; ++p) {
		const unsigned char c = static_cast<unsigned char>(*p);
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		      (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')) {
			return false;
		}
	}
	return strcmp(u, ".") != 0 && strcmp(u, "..") != 0;
}

static std::string userTemplatePath(const char *user) {
	return std::string(kUsersDir) + "/" + user + ".gxfp";
}

static bool fillRandom(uint8_t *buf, size_t len) {
	const int fd = open("/dev/urandom", O_RDONLY);
	if (fd < 0) return false;
	size_t off = 0;
	while (off < len) {
		const ssize_t n = read(fd, buf + off, len - off);
		if (n <= 0) {
			if (n < 0 && errno == EINTR) continue;
			close(fd);
			return false;
		}
		off += static_cast<size_t>(n);
	}
	close(fd);
	return true;
}

static bool loadPskFile(const char *path, uint8_t out[32]) {
	uint8_t *buf = nullptr;
	size_t len = 0;
	if (gxfp_read_file_all(path, &buf, &len) < 0) return false;
	const bool ok = (len == GXFP5130_PSK_LEN);
	if (ok) memcpy(out, buf, GXFP5130_PSK_LEN);
	if (buf) {
		memset(buf, 0, len);
		free(buf);
	}
	return ok;
}

static bool saveFile0600(const char *path, const uint8_t *data, size_t len) {
	const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) return false;
	size_t off = 0;
	while (off < len) {
		const ssize_t n = write(fd, data + off, len - off);
		if (n <= 0) {
			if (n < 0 && errno == EINTR) continue;
			close(fd);
			return false;
		}
		off += static_cast<size_t>(n);
	}
	fsync(fd);
	close(fd);
	chmod(path, 0600);
	return true;
}

static bool writePgm16(const std::string &path, int cols, int rows, const uint16_t *pixels) {
	FILE *f = fopen(path.c_str(), "wb");
	if (!f) return false;
	fprintf(f, "P5\n%d %d\n4095\n", cols, rows);
	std::vector<uint8_t> row(static_cast<size_t>(cols) * 2);
	for (int r = 0; r < rows; ++r) {
		for (int c = 0; c < cols; ++c) {
			const uint16_t v = pixels[r * cols + c];
			row[static_cast<size_t>(c) * 2]     = static_cast<uint8_t>((v >> 8) & 0xFF);
			row[static_cast<size_t>(c) * 2 + 1] = static_cast<uint8_t>(v & 0xFF);
		}
		if (fwrite(row.data(), 1, row.size(), f) != row.size()) {
			fclose(f);
			return false;
		}
	}
	fclose(f);
	return true;
}

static int cmdInfo() {
	updatePublicMeta();
	struct gxfp_dev dev {};
	int r = gxfp_dev_open(&dev, "/dev/gxfp", O_RDWR);
	if (r < 0) {
		fprintf(stderr, "open MbeGxfp5130 failed: %s (run with sudo)\n", strerror(-r));
		return 1;
	}
	(void)gxfp_dev_flush_rxq(&dev);

	uint16_t chipId = 0;
	for (int a = 0; a < 3; ++a) {
		(void)gxfp_cmd_reset_device(&dev, 0x01);
		(void)gxfp_cmd_get_image(&dev);
		usleep(2000);
		(void)gxfp_dev_flush_rxq(&dev);
		if (gxfp_cmd_read_chip_id(&dev, &chipId) == 0 && chipId != 0 && chipId != 0xFFFF) break;
		for (int i = 0; i < 3; ++i) (void)gxfp_cmd_send_nop(&dev);
	}

	const enum gxfp_sensor_variant var = gxfp_sensor_variant_from_chip_id(chipId);
	printf("Chip ID:    0x%04x (%s)\n", chipId, gxfp_sensor_variant_name(var));

	uint8_t otp[256] = {};
	uint16_t otpLen = 0;
	if (gxfp_cmd_read_otp(&dev, otp, sizeof(otp), &otpLen) == 0) {
		struct gxfp_sensor_cfg cfg {};
		if (gxfp_sensor_parse_otp(var, otp, otpLen, &cfg) == 0) {
			printf("OTP:        valid (%u bytes) tcode=0x%04x fdt_delta=0x%04x dac=[",
			       otpLen, cfg.tcode, cfg.fdt_delta);
			for (uint8_t i = 0; i < cfg.dac_count; ++i) {
				printf("%s0x%04x", i ? ", " : "", cfg.dac[i]);
			}
			printf("]\n");
		} else {
			printf("OTP:        read %u bytes (parse unsupported/invalid)\n", otpLen);
		}
	}

	char fw[GXFP_EVK_VERSION_MAX + 1] = {};
	size_t fwLen = 0;
	if (gxfp_cmd_read_firmware_version(&dev, fw, sizeof(fw), &fwLen) == 0) {
		printf("Firmware:   %s\n", fw);
	}

	struct gxfp_mcu_state st {};
	if (gxfp_mcu_state_query(&dev, &st) == 0) {
		printf("MCU State:  ver=%u pov_valid=%u tls=%u locked=%u captured=%u(%u) byte9=0x%02x\n",
		       st.version, st.is_pov_image_valid, st.is_tls_connected,
		       st.is_locked, st.captured_num_hi, st.captured_num_lo, st.byte9_raw);
	}

	struct stat ps {};
	printf("Local PSK:  %s (%s)\n", kDefaultPskPath,
	       (stat(kDefaultPskPath, &ps) == 0 && ps.st_size == 32) ? "present, 32B" : "not configured");

	(void)gxfp_cmd_set_idle(&dev);
	gxfp_dev_close(&dev);
	return 0;
}

static int cmdReset(bool resetMcu, bool resetSensor) {
	struct gxfp_dev dev {};
	int r = gxfp_dev_open(&dev, "/dev/gxfp", O_RDWR);
	if (r < 0) {
		fprintf(stderr, "open MbeGxfp5130 failed: %s\n", strerror(-r));
		uiEvent("ERROR:打开指纹驱动失败 (%s)", strerror(-r));
		return 1;
	}
	r = gxfp_device_recovery(&dev, 1, resetMcu ? 1 : 0, resetSensor ? 1 : 0);
	gxfp_dev_close(&dev);
	if (r < 0) {
		fprintf(stderr, "recovery failed: %s\n", strerror(-r));
		uiEvent("ERROR:芯片恢复失败 (%s)", strerror(-r));
		return 1;
	}
	printf("Recovery complete (mcu=%d sensor=%d)\n", resetMcu ? 1 : 0, resetSensor ? 1 : 0);
	uiEvent("DONE:芯片已恢复就绪");
	return 0;
}

static int cmdNav(int frames, const char *outDir) {
	struct gxfp_tool tool {};
	int r = gxfp_tool_open(&tool, "/dev/gxfp", nullptr, 0);
	if (r < 0) {
		fprintf(stderr, "gxfp_tool_open (NAV) failed: %s (%d)\n", strerror(-r), r);
		return 1;
	}
	printf("Sensor bootstrapped & config verified cleanly! Capturing %d NAV frame(s)...\n", frames);
	int saved = 0;
	for (int i = 0; i < frames; ++i) {
		struct gxfp_decoded_image img {};
		r = gxfp_tool_nav_frame(&tool, i == 0 ? 1 : 0, 1000, &img);
		if (r < 0) {
			fprintf(stderr, "nav[%d] failed: %s (%d)\n", i, strerror(-r), r);
			break;
		}
		uint16_t mn = 65535, mx = 0;
		uint64_t sum = 0;
		const size_t n = static_cast<size_t>(img.rows) * img.cols;
		for (size_t k = 0; k < n; ++k) {
			mn = std::min(mn, img.pixels[k]);
			mx = std::max(mx, img.pixels[k]);
			sum += img.pixels[k];
		}
		printf("nav[%d]: %dx%d pixels min=%u max=%u mean=%llu\n",
		       i, img.cols, img.rows, mn, mx, (unsigned long long)(sum / (n ? n : 1)));
		if (outDir) {
			char p[512];
			snprintf(p, sizeof(p), "%s/nav-%03d.pgm", outDir, i);
			writePgm16(p, img.cols, img.rows, img.pixels);
		}
		gxfp_decoded_image_free(&img);
		++saved;
		usleep(20000);
	}
	gxfp_tool_close(&tool);
	return saved > 0 ? 0 : 1;
}

static int cmdPskInit(bool force) {
	if (!ensureDbDirs()) {
		fprintf(stderr, "Cannot create %s (need sudo)\n", kDbRoot);
		return 1;
	}
	struct stat st {};
	if (!force && stat(kDefaultPskPath, &st) == 0 && st.st_size == 32) {
		fprintf(stderr, "PSK already exists at %s. Pass --force to overwrite MCU PSK.\n", kDefaultPskPath);
		return 1;
	}

	uint8_t psk[32] = {};
	uint8_t seed8[8] = {};
	if (!fillRandom(psk, sizeof(psk)) || !fillRandom(seed8, sizeof(seed8))) {
		fprintf(stderr, "Failed to generate random bytes\n");
		return 1;
	}

	uint8_t *wb = nullptr, *inner = nullptr, *bb = nullptr;
	size_t wbLen = 0, innerLen = 0, bbLen = 0;
	int r = gxfp_payload_build_bb010003(psk, gxfp_payload_seed32_runtime, &wb, &wbLen, &inner, &innerLen);
	free(inner);
	if (r < 0) {
		fprintf(stderr, "build bb010003 failed: %s\n", strerror(-r));
		free(wb);
		return 1;
	}
	r = gxfp_payload_build_bb010002(nullptr, 0, seed8, wb, wbLen, 1, &bb, &bbLen);
	free(wb);
	if (r < 0) {
		fprintf(stderr, "build bb010002 failed: %s\n", strerror(-r));
		free(bb);
		return 1;
	}
	r = gxfp_align_blob(&bb, &bbLen);
	if (r < 0) {
		fprintf(stderr, "align blob failed: %s\n", strerror(-r));
		free(bb);
		return 1;
	}

	struct gxfp_dev dev {};
	r = gxfp_dev_open(&dev, "/dev/gxfp", O_RDWR);
	if (r < 0) {
		fprintf(stderr, "open MbeGxfp5130 failed: %s\n", strerror(-r));
		free(bb);
		return 1;
	}
	(void)gxfp_dev_flush_rxq(&dev);

	uint32_t mcuRet = 0xFFFFFFFFu;
	r = gxfp_cmd_production_write_mcu(&dev, bb, static_cast<uint16_t>(bbLen), &mcuRet);
	(void)gxfp_cmd_set_idle(&dev);
	gxfp_dev_close(&dev);
	free(bb);

	if (r < 0 || mcuRet != 0) {
		fprintf(stderr, "Upload BB010002 to MCU failed: rc=%d mcuRet=0x%x\n", r, mcuRet);
		return 1;
	}

	if (!saveFile0600(kDefaultPskPath, psk, sizeof(psk))) {
		fprintf(stderr, "MCU updated, but failed to save %s\n", kDefaultPskPath);
		return 1;
	}
	memset(psk, 0, sizeof(psk));
	updatePublicMeta();
	printf("Provisioned new 32-byte TLS-PSK to MCU (BB010002, %zu bytes) and saved %s\n",
	       bbLen, kDefaultPskPath);
	return 0;
}

static int cmdPskInstall(const char *srcPath) {
	if (!ensureDbDirs()) {
		fprintf(stderr, "Cannot create %s (need sudo)\n", kDbRoot);
		uiEvent("ERROR:无法创建目录 %s", kDbRoot);
		return 1;
	}
	uint8_t psk[32] = {};
	if (!loadPskFile(srcPath, psk)) {
		fprintf(stderr, "Invalid 32-byte PSK file: %s\n", srcPath);
		uiEvent("ERROR:无效的 32 字节 PSK 文件");
		return 1;
	}
	const bool ok = saveFile0600(kDefaultPskPath, psk, sizeof(psk));
	memset(psk, 0, sizeof(psk));
	if (!ok) {
		fprintf(stderr, "Failed to write %s\n", kDefaultPskPath);
		uiEvent("ERROR:写入 PSK 失败");
		return 1;
	}
	updatePublicMeta();
	printf("Installed 32-byte PSK to %s\n", kDefaultPskPath);
	uiEvent("DONE:已导入 32 字节双系统共享 PSK");
	return 0;
}

static int cmdDiag(const char *pskPath) {
	uint8_t psk[32] = {};
	if (!loadPskFile(pskPath, psk)) {
		fprintf(stderr, "Missing or invalid PSK at %s\n", pskPath);
		return 1;
	}
	struct gxfp_tool tool {};
	printf("[1] gxfp_tool_open...\n");
	int r = gxfp_tool_open(&tool, "/dev/gxfp", psk, sizeof(psk));
	memset(psk, 0, sizeof(psk));
	if (r < 0) {
		fprintf(stderr, "  open FAILED: %s (%d)\n", strerror(-r), r);
		return 1;
	}
	printf("[2] gxfp_tool_connect (TLS-PSK handshake)...\n");
	r = gxfp_tool_connect(&tool, 8000);
	if (r < 0) {
		char errbuf[128] = {};
		gxfp_tls_session_strerror(r, errbuf, sizeof(errbuf));
		fprintf(stderr, "  connect FAILED: %s (rc=%d / -0x%x)\n", errbuf, r, r < 0 ? -r : r);
		gxfp_tool_close(&tool);
		return 1;
	}
	printf("  TLS-PSK HANDSHAKE SUCCEEDED!\n");
	fflush(stdout);

	printf("[3] gxfp_tool_capture (dark reference frame)...\n");
	fflush(stdout);
	struct gxfp_decoded_image img {};
	r = gxfp_tool_capture(&tool, 5000, &img);
	if (r == 0) {
		uint16_t mn = 65535, mx = 0;
		uint64_t sum = 0;
		const size_t n = static_cast<size_t>(img.rows) * img.cols;
		for (size_t i = 0; i < n; ++i) {
			mn = std::min(mn, img.pixels[i]);
			mx = std::max(mx, img.pixels[i]);
			sum += img.pixels[i];
		}
		printf("  DARK FRAME CAPTURED: %dx%d pixels min=%u max=%u mean=%llu\n",
		       img.cols, img.rows, mn, mx, (unsigned long long)(sum / (n ? n : 1)));
		gxfp_decoded_image_free(&img);
	} else {
		fprintf(stderr, "  dark capture FAILED: %s (%d)\n", strerror(-r), r);
	}

	printf("[4] gxfp_tool_wait_finger(0) (FDT UP)...\n");
	fflush(stdout);
	r = gxfp_tool_wait_finger(&tool, 0, 3000);
	if (r < 0) {
		fprintf(stderr, "  FDT UP FAILED: %s (%d)\n", strerror(-r), r);
	} else {
		printf("  FDT UP SUCCEEDED!\n");
	}
	gxfp_tool_close(&tool);
	return 0;
}

static int cmdCapture(const char *outDir, const char *pskPath) {
	uint8_t psk[32] = {};
	if (!loadPskFile(pskPath, psk)) {
		fprintf(stderr, "Missing or invalid PSK at %s (run 'sudo mbe_gxfp psk-init' first)\n", pskPath);
		return 1;
	}

	struct gxfp_tool tool {};
	int r = gxfp_tool_open(&tool, "/dev/gxfp", psk, sizeof(psk));
	memset(psk, 0, sizeof(psk));
	if (r < 0) {
		fprintf(stderr, "gxfp_tool_open failed: %s (%d)\n", strerror(-r), r);
		return 1;
	}

	printf("Connecting TLS-PSK & calibrating dark frame (do not touch sensor)...\n");
	r = gxfp_tool_activate(&tool, 15000);
	if (r < 0) {
		fprintf(stderr, "activate (TLS-PSK + dark frame) failed: %s (%d)\n", strerror(-r), r);
		gxfp_tool_close(&tool);
		return 1;
	}
	printf("TLS-PSK connected & dark frame calibrated! Place finger on sensor...\n");
	fflush(stdout);

	r = waitFingerWithCancel(&tool, 1, 15000);
	if (r < 0) {
		fprintf(stderr, "wait finger down failed: %s (%d)\n", strerror(-r), r);
		gxfp_tool_close(&tool);
		return 1;
	}

	struct gxfp_decoded_image img {};
	r = gxfp_tool_capture(&tool, 10000, &img);
	gxfp_tool_close(&tool);
	if (r < 0) {
		fprintf(stderr, "capture failed: %s (%d)\n", strerror(-r), r);
		return 1;
	}

	auto gray8 = mbegxfp::normalizeImage12To8(img.pixels, img.cols, img.rows);
	auto tpl = mbegxfp::sigfmExtract(gray8.data(), img.cols, img.rows);

	const std::string p16 = std::string(outDir) + "/finger_raw16.pgm";
	const std::string p8  = std::string(outDir) + "/finger_norm8.pgm";
	writePgm16(p16, img.cols, img.rows, img.pixels);
	mbegxfp::saveGray8Pgm(p8, gray8.data(), img.cols, img.rows);
	savePreviewIfWanted(gray8.data(), img.cols, img.rows);

	printf("Captured %dx%d image -> %s & %s (SIFT keypoints=%zu)\n",
	       img.cols, img.rows, p16.c_str(), p8.c_str(), tpl.keypoints.size());
	gxfp_decoded_image_free(&img);
	return 0;
}

static int cmdEnroll(const char *user, int samples, bool append, const char *pskPath) {
	if (!isValidUsername(user)) {
		fprintf(stderr, "Invalid username: %s\n", user);
		uiEvent("ERROR:无效用户名");
		return 1;
	}
	if (!ensureDbDirs()) {
		fprintf(stderr, "Cannot create %s (need sudo)\n", kDbRoot);
		uiEvent("ERROR:无法创建指纹库目录");
		return 1;
	}
	uint8_t psk[32] = {};
	if (!loadPskFile(pskPath, psk)) {
		fprintf(stderr, "Missing or invalid PSK at %s\n", pskPath);
		uiEvent("ERROR:未找到双系统共享 PSK，请先导入 psk_raw32.bin");
		return 1;
	}

	std::vector<mbegxfp::SigfmTemplate> templates;
	const std::string tplPath = userTemplatePath(user);
	if (append) {
		(void)mbegxfp::sigfmLoadUserTemplates(tplPath, templates);
		printf("Appending to %zu existing impression(s) for '%s'.\n", templates.size(), user);
	}

	uiEvent("STAGE:CALIBRATING");
	struct gxfp_tool tool {};
	int r = gxfp_tool_open(&tool, "/dev/gxfp", psk, sizeof(psk));
	memset(psk, 0, sizeof(psk));
	if (r < 0) {
		fprintf(stderr, "gxfp_tool_open failed: %s (%d)\n", strerror(-r), r);
		uiEvent("ERROR:打开传感器失败 (%s)", strerror(-r));
		return 1;
	}

	printf("Calibrating sensor (keep finger off sensor)...\n");
	r = gxfp_tool_activate(&tool, 15000);
	if (r < 0) {
		fprintf(stderr, "activate failed: %s (%d)\n", strerror(-r), r);
		uiEvent("ERROR:TLS-PSK 握手或暗场校准失败 (%s)", strerror(-r));
		gxfp_tool_close(&tool);
		return 1;
	}

	int collected = 0;
	while (collected < samples && !checkCanceled()) {
		printf("[%d/%d] Place finger on sensor (slightly shift angle/position each touch)...\n",
		       collected + 1, samples);
		fflush(stdout);
		uiEvent("PLACE:%d:%d", collected + 1, samples);

		r = waitFingerWithCancel(&tool, 1, 25000);
		if (r < 0) {
			if (checkCanceled()) {
				uiEvent("CANCELED");
			} else {
				fprintf(stderr, "wait finger down: %s\n", strerror(-r));
				uiEvent("ERROR:等待手指超时");
			}
			break;
		}

		struct gxfp_decoded_image img {};
		r = gxfp_tool_capture(&tool, 10000, &img);
		if (r < 0) {
			fprintf(stderr, "capture failed: %s (retrying)\n", strerror(-r));
			uiEvent("LOWQ:%d:%d:0", collected, samples);
			(void)waitFingerWithCancel(&tool, 0, 5000);
			continue;
		}

		auto gray8 = mbegxfp::normalizeImage12To8(img.pixels, img.cols, img.rows);
		savePreviewIfWanted(gray8.data(), img.cols, img.rows);
		auto tpl = mbegxfp::sigfmExtract(gray8.data(), img.cols, img.rows);
		gxfp_decoded_image_free(&img);

		if (static_cast<int>(tpl.keypoints.size()) < kMinKeypoints) {
			printf("  Low quality (%zu keypoints < %d), lift and try again.\n",
			       tpl.keypoints.size(), kMinKeypoints);
			uiEvent("LOWQ:%d:%d:%zu", collected, samples, tpl.keypoints.size());
		} else {
			int selfScore = 0;
			if (!templates.empty()) {
				selfScore = mbegxfp::sigfmMatchCollection(tpl, templates).bestScore;
			}
			templates.push_back(std::move(tpl));
			++collected;
			printf("  OK! keypoints=%zu (best match vs previous=%d)\n",
			       templates.back().keypoints.size(), selfScore);
			uiEvent("CAPTURED:%d:%d:%zu:%d", collected, samples,
			        templates.back().keypoints.size(), selfScore);
		}

		if (collected < samples && !checkCanceled()) {
			printf("  Lift finger...\n");
			fflush(stdout);
			uiEvent("LIFT:%d:%d", collected, samples);
			(void)waitFingerWithCancel(&tool, 0, 10000);
		}
	}

	gxfp_tool_close(&tool);

	if (collected == 0) {
		fprintf(stderr, "No samples enrolled.\n");
		return 1;
	}
	if (!mbegxfp::sigfmSaveUserTemplates(tplPath, templates)) {
		fprintf(stderr, "Failed to save %s\n", tplPath.c_str());
		uiEvent("ERROR:保存指纹模板失败");
		return 1;
	}
	updatePublicMeta();
	printf("Enrolled %zu total impression(s) for '%s' -> %s\n",
	       templates.size(), user, tplPath.c_str());
	uiEvent("DONE:录入完成！共保存 %zu 枚指纹样本", templates.size());
	return 0;
}

static int cmdVerify(const char *user, int threshold, int timeoutSec, int maxAttempts, const char *pskPath) {
	if (!isValidUsername(user)) {
		fprintf(stderr, "Invalid username: %s\n", user);
		uiEvent("ERROR:无效用户名");
		return 1;
	}
	uint8_t psk[32] = {};
	if (!loadPskFile(pskPath, psk)) {
		fprintf(stderr, "Missing or invalid PSK at %s\n", pskPath);
		uiEvent("ERROR:未找到双系统共享 PSK");
		return 1;
	}
	std::vector<mbegxfp::SigfmTemplate> enrolled;
	if (!mbegxfp::sigfmLoadUserTemplates(userTemplatePath(user), enrolled) || enrolled.empty()) {
		fprintf(stderr, "No enrolled fingerprints for '%s'\n", user);
		uiEvent("ERROR:用户 %s 尚未录入指纹", user);
		return 1;
	}

	uiEvent("STAGE:CALIBRATING");
	struct gxfp_tool tool {};
	int r = gxfp_tool_open(&tool, "/dev/gxfp", psk, sizeof(psk));
	memset(psk, 0, sizeof(psk));
	if (r < 0) {
		fprintf(stderr, "gxfp_tool_open failed: %s (%d)\n", strerror(-r), r);
		uiEvent("ERROR:打开传感器失败 (%s)", strerror(-r));
		return 1;
	}

	r = gxfp_tool_activate(&tool, 10000);
	if (r < 0) {
		fprintf(stderr, "activate failed: %s (%d)\n", strerror(-r), r);
		uiEvent("ERROR:传感器初始化失败 (%s)", strerror(-r));
		gxfp_tool_close(&tool);
		return 1;
	}

	bool matched = false;
	for (int attempt = 1; attempt <= maxAttempts && !checkCanceled(); ++attempt) {
		printf("Place finger on Goodix sensor (attempt %d/%d)...\n", attempt, maxAttempts);
		fflush(stdout);
		uiEvent("VERIFY_PLACE:%d:%d", attempt, maxAttempts);

		r = waitFingerWithCancel(&tool, 1, timeoutSec * 1000);
		if (r < 0) {
			if (checkCanceled()) {
				uiEvent("CANCELED");
			} else {
				fprintf(stderr, "wait finger: %s\n", strerror(-r));
				uiEvent("ERROR:等待手指超时");
			}
			break;
		}

		struct gxfp_decoded_image img {};
		r = gxfp_tool_capture(&tool, 8000, &img);
		if (r < 0) {
			fprintf(stderr, "capture error: %s\n", strerror(-r));
			continue;
		}

		auto gray8 = mbegxfp::normalizeImage12To8(img.pixels, img.cols, img.rows);
		savePreviewIfWanted(gray8.data(), img.cols, img.rows);
		auto probe = mbegxfp::sigfmExtract(gray8.data(), img.cols, img.rows);
		gxfp_decoded_image_free(&img);

		auto res = mbegxfp::sigfmMatchCollection(probe, enrolled);
		printf("  probe_kp=%d best_score=%d (idx=%d, threshold=%d)\n",
		       res.probeKeypoints, res.bestScore, res.bestIndex, threshold);
		if (res.bestScore >= threshold) {
			matched = true;
			printf("MATCHED user '%s'!\n", user);
			uiEvent("VERIFY_OK:%d:%d:%d", res.bestScore, threshold, res.probeKeypoints);
			break;
		}
		uiEvent("VERIFY_FAIL:%d:%d:%d", res.bestScore, threshold, res.probeKeypoints);
		if (attempt < maxAttempts && !checkCanceled()) {
			printf("  No match, lift finger and try again...\n");
			(void)waitFingerWithCancel(&tool, 0, 4000);
		}
	}

	gxfp_tool_close(&tool);
	return matched ? 0 : 1;
}

static int cmdList() {
	updatePublicMeta();
	DIR *d = opendir(kUsersDir);
	if (!d) {
		printf("No enrolled users (%s does not exist)\n", kUsersDir);
		return 0;
	}
	int n = 0;
	while (struct dirent *de = readdir(d)) {
		const std::string name = de->d_name;
		if (name.size() > 5 && name.substr(name.size() - 5) == ".gxfp") {
			const std::string user = name.substr(0, name.size() - 5);
			std::vector<mbegxfp::SigfmTemplate> t;
			if (mbegxfp::sigfmLoadUserTemplates(std::string(kUsersDir) + "/" + name, t)) {
				printf("  %s: %zu impression(s)\n", user.c_str(), t.size());
				++n;
			}
		}
	}
	closedir(d);
	if (n == 0) printf("No enrolled users.\n");
	return 0;
}

static int cmdDelete(const char *user) {
	if (!isValidUsername(user)) return 1;
	const std::string p = userTemplatePath(user);
	if (unlink(p.c_str()) != 0 && errno != ENOENT) {
		fprintf(stderr, "Delete %s failed: %s\n", p.c_str(), strerror(errno));
		uiEvent("ERROR:删除指纹失败 (%s)", strerror(errno));
		return 1;
	}
	updatePublicMeta();
	printf("Deleted enrolled fingerprints for '%s'\n", user);
	uiEvent("DONE:已清空用户 %s 的指纹数据", user);
	return 0;
}

static int cmdPamSet(bool enable, int threshold, int timeoutS, int attempts) {
	if (threshold < 5) threshold = 5;
	if (threshold > 100) threshold = 100;
	if (timeoutS < 2) timeoutS = 2;
	if (timeoutS > 30) timeoutS = 30;
	if (attempts < 1) attempts = 1;
	if (attempts > 5) attempts = 5;

	const std::string tmp = "/etc/pam.d/sudo_local.tmp";
	FILE *f = fopen(tmp.c_str(), "wb");
	if (!f) {
		fprintf(stderr, "Cannot write %s: %s\n", tmp.c_str(), strerror(errno));
		uiEvent("ERROR:无法写入 /etc/pam.d/sudo_local");
		return 1;
	}
	fprintf(f,
	        "# sudo_local: local config file which survives system update and is included for sudo\n"
	        "# Goodix GXFP5130 fingerprint auth (MateBook E 2023)\n");
	if (enable) {
		fprintf(f, "auth       sufficient     /usr/local/lib/pam/pam_gxfp.so threshold=%d timeout=%d attempts=%d\n",
		        threshold, timeoutS, attempts);
	} else {
		fprintf(f, "#auth      sufficient     /usr/local/lib/pam/pam_gxfp.so threshold=%d timeout=%d attempts=%d\n",
		        threshold, timeoutS, attempts);
	}
	fflush(f);
	fclose(f);
	chown(tmp.c_str(), 0, 0);
	chmod(tmp.c_str(), 0444);
	if (rename(tmp.c_str(), kSudoLocalPath) != 0) {
		unlink(tmp.c_str());
		fprintf(stderr, "rename to %s failed: %s\n", kSudoLocalPath, strerror(errno));
		uiEvent("ERROR:更新 /etc/pam.d/sudo_local 失败");
		return 1;
	}
	printf("Updated %s (enabled=%d threshold=%d timeout=%d attempts=%d)\n",
	       kSudoLocalPath, enable ? 1 : 0, threshold, timeoutS, attempts);
	uiEvent("DONE:sudo 指纹认证已%s（阈值 %d）", enable ? "启用" : "关闭", threshold);
	return 0;
}

static int readConfiguredThreshold() {
	FILE *f = fopen(kSudoLocalPath, "r");
	if (!f) return kDefaultThreshold;
	int th = kDefaultThreshold;
	char line[512];
	while (fgets(line, sizeof(line), f)) {
		const char *p = strstr(line, "threshold=");
		if (p) {
			int v = atoi(p + 10);
			if (v >= 5 && v <= 100) th = v;
		}
	}
	fclose(f);
	return th;
}

static bool userIsAdmin(const char *user) {
	struct passwd *pw = getpwnam(user);
	struct group *gr = getgrnam("admin");
	if (!pw || !gr) return false;
	if (pw->pw_gid == gr->gr_gid) return true;
	int groups[64];
	int ngroups = 64;
	if (getgrouplist(user, static_cast<int>(pw->pw_gid), groups, &ngroups) >= 0) {
		for (int i = 0; i < ngroups; ++i) {
			if (static_cast<gid_t>(groups[i]) == gr->gr_gid) return true;
		}
	}
	return false;
}

static void sockSendLine(int fd, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sockSendLine(int fd, const char *fmt, ...) {
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n <= 0) return;
	size_t len = (static_cast<size_t>(n) < sizeof(buf)) ? static_cast<size_t>(n) : (sizeof(buf) - 1);
	size_t off = 0;
	while (off < len) {
		ssize_t w = write(fd, buf + off, len - off);
		if (w <= 0) break;
		off += static_cast<size_t>(w);
	}
}

static bool sockPeerDisconnected(int fd) {
	struct pollfd pfd {};
	pfd.fd = fd;
	pfd.events = POLLIN | POLLHUP | POLLERR;
	if (poll(&pfd, 1, 0) > 0) {
		if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) return true;
		if (pfd.revents & POLLIN) {
			char b[64];
			ssize_t n = read(fd, b, sizeof(b));
			if (n <= 0) return true; // EOF or cancel byte
			return true;
		}
	}
	return false;
}

static int waitFingerOrDisconnect(struct gxfp_tool *tool, int present, int timeoutMs, int sockFd) {
	int elapsed = 0;
	const int stepMs = 100;
	while (!gCancel && !sockPeerDisconnected(sockFd)) {
		const int rem = timeoutMs - elapsed;
		if (rem <= 0) return -ETIMEDOUT;
		const int chunk = (rem < stepMs) ? rem : stepMs;
		const int r = gxfp_tool_wait_finger_cancelable(tool, present, chunk, &gCancel);
		if (r == 0) return 0;
		if (r != -ETIMEDOUT) return r;
		elapsed += chunk;
	}
	return -EINTR;
}

static int cmdAuthHelper(const char *pskPath) {
	// Socket-activated root helper invoked on demand by launchd (inetdCompatibility Wait=false).
	// Stdin/Stdout (fd 0) is the connected client Unix domain socket.
	signal(SIGPIPE, SIG_IGN);
	const int fd = STDIN_FILENO;

	uid_t peerUid = static_cast<uid_t>(-1);
	gid_t peerGid = static_cast<gid_t>(-1);
	if (getpeereid(fd, &peerUid, &peerGid) != 0) {
		sockSendLine(fd, "FAIL:peer\n");
		return 1;
	}
	bool peerIsSecurityAgent = (peerUid == 0);
	bool peerIsLockWatch = false;
	if (!peerIsSecurityAgent) {
		struct passwd *saPw = getpwnam("_securityagent");
		if (saPw && peerUid == saPw->pw_uid) {
			peerIsSecurityAgent = true;
		}
	}
	pid_t peerPid = 0;
	socklen_t pidLen = sizeof(peerPid);
	if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &peerPid, &pidLen) == 0 && peerPid > 0) {
		char pbuf[PROC_PIDPATHINFO_MAXSIZE] = {};
		if (proc_pidpath(peerPid, pbuf, sizeof(pbuf)) > 0) {
			if (strstr(pbuf, "/SecurityAgent.bundle/Contents/XPCServices/SecurityAgentHelper") != nullptr ||
			    strstr(pbuf, "/SecurityAgent.bundle/Contents/MacOS/SecurityAgent") != nullptr) {
				peerIsSecurityAgent = true;
			} else if (strcmp(pbuf, "/Applications/MateBookFingerprint.app/Contents/MacOS/MateBookFingerprint") == 0) {
				peerIsLockWatch = true;
			}
		}
	}
	if (!peerIsSecurityAgent && !peerIsLockWatch) {
		sockSendLine(fd, "FAIL:eperm\n");
		return 1;
	}

	// Read request line: "AUTH <user> <admin|any>\n" or "LOCK_UNLOCK <user>\n"
	struct pollfd pfd { fd, POLLIN, 0 };
	if (poll(&pfd, 1, 3000) <= 0) {
		sockSendLine(fd, "FAIL:timeout\n");
		return 1;
	}
	char req[256] = {};
	ssize_t rn = read(fd, req, sizeof(req) - 1);
	if (rn <= 0) return 1;
	req[rn] = '\0';

	char verb[32] = {}, user[128] = {}, mode[32] = {};
	if (sscanf(req, "%31s %127s %31s", verb, user, mode) < 2 || !isValidUsername(user)) {
		sockSendLine(fd, "FAIL:badreq\n");
		return 1;
	}
	const bool isLockUnlock = (strcmp(verb, "LOCK_UNLOCK") == 0);
	const bool isAuth       = (strcmp(verb, "AUTH") == 0);
	if ((!isAuth && !isLockUnlock) ||
	    (isAuth && !peerIsSecurityAgent) ||
	    (isLockUnlock && !peerIsLockWatch && peerUid != 0)) {
		sockSendLine(fd, "FAIL:eperm\n");
		return 1;
	}
	struct passwd *targetPw = getpwnam(user);
	if (!targetPw) {
		sockSendLine(fd, "FAIL:nouser\n");
		return 1;
	}
	if (isLockUnlock && peerUid != 0 && peerUid != targetPw->pw_uid) {
		sockSendLine(fd, "FAIL:eperm\n");
		return 1;
	}
	const bool requireAdmin = isAuth && (strcmp(mode, "admin") == 0);
	if (requireAdmin && !userIsAdmin(user)) {
		sockSendLine(fd, "FAIL:notadmin\n");
		return 1;
	}
	if (isLockUnlock) {
		struct stat cs {};
		if (stat(kScreenFlagPath, &cs) != 0 || stat(mbegxfp::credFilePath(user).c_str(), &cs) != 0) {
			sockSendLine(fd, "FAIL:nocred\n");
			return 1;
		}
	}

	uint8_t psk[32] = {};
	if (!loadPskFile(pskPath, psk)) {
		sockSendLine(fd, "FAIL:nopsk\n");
		return 1;
	}
	std::vector<mbegxfp::SigfmTemplate> enrolled;
	if (!mbegxfp::sigfmLoadUserTemplates(userTemplatePath(user), enrolled) || enrolled.empty()) {
		memset(psk, 0, sizeof(psk));
		sockSendLine(fd, "FAIL:notenrolled\n");
		return 1;
	}

	const int threshold = readConfiguredThreshold();
	struct gxfp_tool tool {};
	int r = -EBUSY;
	for (int openTry = 0; openTry < 15; ++openTry) {
		r = gxfp_tool_open(&tool, "/dev/gxfp", psk, sizeof(psk));
		if (r == 0 || r != -EBUSY || sockPeerDisconnected(fd)) break;
		usleep(100000);
	}
	memset(psk, 0, sizeof(psk));
	if (r < 0) {
		sockSendLine(fd, "FAIL:busy\n");
		return 1;
	}

	r = gxfp_tool_activate(&tool, 8000);
	if (r < 0) {
		gxfp_tool_close(&tool);
		sockSendLine(fd, "FAIL:sensor\n");
		return 1;
	}

	sockSendLine(fd, "READY\n");

	int exitCode = 1;
	const int maxAtt = isLockUnlock ? 5 : 3;
	const int waitMs = isLockUnlock ? 120000 : 30000;
	for (int att = 1; att <= maxAtt; ++att) {
		r = waitFingerOrDisconnect(&tool, 1, waitMs, fd);
		if (r < 0) {
			if (r == -ETIMEDOUT) sockSendLine(fd, "FAIL:timeout\n");
			break;
		}

		struct gxfp_decoded_image img {};
		r = gxfp_tool_capture(&tool, 6000, &img);
		if (r < 0) {
			sockSendLine(fd, "RETRY:0:%d\n", threshold);
			continue;
		}

		auto gray8 = mbegxfp::normalizeImage12To8(img.pixels, img.cols, img.rows);
		auto probe = mbegxfp::sigfmExtract(gray8.data(), img.cols, img.rows);
		gxfp_decoded_image_free(&img);

		const auto res = mbegxfp::sigfmMatchCollection(probe, enrolled);
		if (res.bestScore >= threshold) {
			if (isLockUnlock) {
				std::string pw;
				if (!mbegxfp::loadEncryptedUnlockCred(user, pw) || pw.empty()) {
					sockSendLine(fd, "FAIL:nocred\n");
					break;
				}
				std::string hex;
				hex.resize(pw.size() * 2);
				static const char kHex[] = "0123456789abcdef";
				for (size_t i = 0; i < pw.size(); ++i) {
					const uint8_t b = static_cast<uint8_t>(pw[i]);
					hex[i * 2]     = kHex[b >> 4];
					hex[i * 2 + 1] = kHex[b & 0x0F];
				}
				mbegxfp::secureZero(pw.data(), pw.size());
				sockSendLine(fd, "UNLOCK:%d:%s\n", res.bestScore, hex.c_str());
				mbegxfp::secureZero(hex.data(), hex.size());
				exitCode = 0;
				break;
			}
			uint8_t rnd[32] = {};
			if (!fillRandom(rnd, sizeof(rnd))) {
				sockSendLine(fd, "FAIL:rng\n");
				break;
			}
			char hex[65] = {};
			for (int i = 0; i < 32; ++i) snprintf(hex + i * 2, 3, "%02x", rnd[i]);
			mbegxfp::secureZero(rnd, sizeof(rnd));

			const std::string tmpTok = std::string(kAuthTokenPath) + ".tmp";
			int tfd = open(tmpTok.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
			if (tfd >= 0) {
				char tbuf[256];
				int tn = snprintf(tbuf, sizeof(tbuf), "%s %s %lld %d\n",
				                  hex, user, static_cast<long long>(time(nullptr)),
				                  requireAdmin ? 1 : 0);
				if (tn > 0) (void)write(tfd, tbuf, static_cast<size_t>(tn));
				fchown(tfd, 0, 0);
				fchmod(tfd, 0600);
				close(tfd);
				rename(tmpTok.c_str(), kAuthTokenPath);
				sockSendLine(fd, "OK:%d:%s\n", res.bestScore, hex);
				exitCode = 0;
			} else {
				sockSendLine(fd, "FAIL:token\n");
			}
			break;
		}

		sockSendLine(fd, "RETRY:%d:%d\n", res.bestScore, threshold);
		if (att < maxAtt) {
			if (waitFingerOrDisconnect(&tool, 0, 4000, fd) < 0) break;
		} else {
			sockSendLine(fd, "FAIL:nomatch\n");
		}
	}

	gxfp_tool_close(&tool);
	return exitCode;
}

static bool runSecurityAuthDb(const std::string &cmd) {
	int rc = system(cmd.c_str());
	return rc == 0;
}

static bool writeTextFile(const std::string &path, const std::string &data, mode_t mode) {
	FILE *f = fopen(path.c_str(), "wb");
	if (!f) return false;
	fwrite(data.data(), 1, data.size(), f);
	fflush(f);
	fclose(f);
	chmod(path.c_str(), mode);
	return true;
}

static bool wrapRightWithKofN(const std::string &right, const std::string &gxfpRule) {
	mkdir(kAuthBackupDir, 0700);
	const std::string backupPath = std::string(kAuthBackupDir) + "/" + right + ".plist";
	struct stat st {};
	if (stat(backupPath.c_str(), &st) != 0) {
		if (!runSecurityAuthDb("/usr/bin/security authorizationdb read '" + right + "' > '" + backupPath + "' 2>/dev/null")) {
			unlink(backupPath.c_str());
			return false;
		}
		chmod(backupPath.c_str(), 0600);
	}
	const std::string origRule = right + ".gxfp-orig";
	if (!runSecurityAuthDb("/usr/bin/security authorizationdb write '" + origRule + "' < '" + backupPath + "' >/dev/null 2>&1")) {
		return false;
	}
	const std::string tmpPlist = "/tmp/mbegxfp_wrap_" + right + ".plist";
	const std::string xml =
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
	    "<plist version=\"1.0\"><dict>\n"
	    "<key>class</key><string>rule</string>\n"
	    "<key>k-of-n</key><integer>1</integer>\n"
	    "<key>rule</key><array>\n"
	    "  <string>" + gxfpRule + "</string>\n"
	    "  <string>" + origRule + "</string>\n"
	    "</array>\n"
	    "</dict></plist>\n";
	if (!writeTextFile(tmpPlist, xml, 0600)) return false;
	const bool ok = runSecurityAuthDb("/usr/bin/security authorizationdb write '" + right + "' < '" + tmpPlist + "' >/dev/null 2>&1");
	unlink(tmpPlist.c_str());
	return ok;
}

static bool restoreRightFromBackup(const std::string &right) {
	const std::string backupPath = std::string(kAuthBackupDir) + "/" + right + ".plist";
	struct stat st {};
	bool ok = true;
	if (stat(backupPath.c_str(), &st) == 0 && st.st_size > 32) {
		ok = runSecurityAuthDb("/usr/bin/security authorizationdb write '" + right + "' < '" + backupPath + "' >/dev/null 2>&1");
	}
	(void)runSecurityAuthDb("/usr/bin/security authorizationdb remove '" + right + ".gxfp-orig' >/dev/null 2>&1");
	return ok;
}

static bool installGxfpMechanismRule(const std::string &ruleName, const std::vector<std::string> &mechs) {
	const std::string tmpPlist = "/tmp/mbegxfp_rule_" + ruleName + ".plist";
	std::string xml =
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
	    "<plist version=\"1.0\"><dict>\n"
	    "<key>class</key><string>evaluate-mechanisms</string>\n"
	    "<key>mechanisms</key><array>\n";
	for (const auto &m : mechs) {
		xml += "  <string>" + m + "</string>\n";
	}
	xml +=
	    "</array>\n"
	    "<key>tries</key><integer>1</integer>\n"
	    "</dict></plist>\n";
	if (!writeTextFile(tmpPlist, xml, 0600)) return false;
	const bool ok = runSecurityAuthDb("/usr/bin/security authorizationdb write '" + ruleName + "' < '" + tmpPlist + "' >/dev/null 2>&1");
	unlink(tmpPlist.c_str());
	return ok;
}

static int verifyMacPasswordPamConv(int numMsg, const struct pam_message **msg,
                                    struct pam_response **resp, void *appdataPtr) {
	if (numMsg <= 0 || !resp) return PAM_CONV_ERR;
	auto *out = static_cast<struct pam_response *>(calloc(static_cast<size_t>(numMsg), sizeof(struct pam_response)));
	if (!out) return PAM_BUF_ERR;
	const char *pw = static_cast<const char *>(appdataPtr);
	for (int i = 0; i < numMsg; ++i) {
		if (msg[i]->msg_style == PAM_PROMPT_ECHO_OFF && pw) {
			out[i].resp = strdup(pw);
		}
	}
	*resp = out;
	return PAM_SUCCESS;
}

static bool verifyMacUserPassword(const char *user, const std::string &password) {
	struct pam_conv conv { verifyMacPasswordPamConv, const_cast<char *>(password.c_str()) };
	pam_handle_t *pamh = nullptr;
	if (pam_start("authorization", user, &conv, &pamh) != PAM_SUCCESS || !pamh) {
		return false;
	}
	(void)pam_set_item(pamh, PAM_AUTHTOK, password.c_str());
	const int rc = pam_authenticate(pamh, PAM_SILENT);
	pam_end(pamh, rc);
	return rc == PAM_SUCCESS;
}

static bool readPasswordFromStdinOrTty(bool fromStdin, std::string &outPw) {
	outPw.clear();
	char buf[512] = {};
	if (!fromStdin && isatty(STDIN_FILENO)) {
		fprintf(stderr, "Enter macOS login password to bind for Keybag unlock: ");
		fflush(stderr);
		struct termios oldt {}, newt {};
		bool haveTerm = (tcgetattr(STDIN_FILENO, &oldt) == 0);
		if (haveTerm) {
			newt = oldt;
			newt.c_lflag &= ~static_cast<tcflag_t>(ECHO);
			tcsetattr(STDIN_FILENO, TCSANOW, &newt);
		}
		char *got = fgets(buf, sizeof(buf), stdin);
		if (haveTerm) tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
		fprintf(stderr, "\n");
		if (!got) {
			mbegxfp::secureZero(buf, sizeof(buf));
			return false;
		}
	} else {
		if (!fgets(buf, sizeof(buf), stdin)) {
			mbegxfp::secureZero(buf, sizeof(buf));
			return false;
		}
	}
	size_t len = strlen(buf);
	while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) {
		buf[--len] = '\0';
	}
	outPw.assign(buf, len);
	mbegxfp::secureZero(buf, sizeof(buf));
	return !outPw.empty();
}

static int cmdUnlockCredSet(const char *user, bool fromStdin, bool skipVerify) {
	if (!isValidUsername(user) || !getpwnam(user)) {
		fprintf(stderr, "Invalid user: %s\n", user ? user : "");
		uiEvent("ERROR:无效用户名");
		return 1;
	}
	if (!ensureDbDirs()) {
		fprintf(stderr, "Need root privileges\n");
		uiEvent("ERROR:需要管理员权限");
		return 1;
	}
	std::string pw;
	if (!readPasswordFromStdinOrTty(fromStdin, pw)) {
		fprintf(stderr, "Empty password\n");
		uiEvent("ERROR:密码不能为空");
		return 1;
	}
	if (!skipVerify && !verifyMacUserPassword(user, pw)) {
		mbegxfp::secureZero(pw.data(), pw.size());
		fprintf(stderr, "Password verification failed for user '%s'\n", user);
		uiEvent("ERROR:登录密码校验失败，未保存");
		return 1;
	}
	const bool ok = mbegxfp::saveEncryptedUnlockCred(user, pw);
	mbegxfp::secureZero(pw.data(), pw.size());
	if (!ok) {
		fprintf(stderr, "Failed to save encrypted unlock credential (check PSK & root perms)\n");
		uiEvent("ERROR:加密保存解锁凭据失败");
		return 1;
	}
	updatePublicMeta();
	printf("Saved machine-bound encrypted Keybag unlock credential for '%s'\n", user);
	uiEvent("DONE:已绑定锁屏 Keybag 解锁凭据（AES-256 加密存储）");
	return 0;
}

static int cmdUnlockCredClear(const char *user) {
	if (!isValidUsername(user)) return 1;
	if (!mbegxfp::removeEncryptedUnlockCred(user)) {
		fprintf(stderr, "Failed to remove unlock credential\n");
		uiEvent("ERROR:清除解锁凭据失败");
		return 1;
	}
	updatePublicMeta();
	printf("Cleared Keybag unlock credential for '%s'\n", user);
	uiEvent("DONE:已清除锁屏解锁凭据");
	return 0;
}

static int cmdAuthDbSet(const char *scope, bool enable) {
	if (!ensureDbDirs()) {
		uiEvent("ERROR:需要管理员权限修改授权策略");
		return 1;
	}
	const bool doAdmin = (strcmp(scope, "admin") == 0 || strcmp(scope, "all") == 0);
	const bool doScreen = (strcmp(scope, "screensaver") == 0 || strcmp(scope, "all") == 0);
	if (!doAdmin && !doScreen) {
		fprintf(stderr, "Unknown scope '%s' (use admin|screensaver|all)\n", scope);
		return 2;
	}

	const std::vector<std::string> adminRights = {
		"system.privilege.admin",
		"system.preferences",
		"system.preferences.security",
		"system.preferences.accounts",
		"system.preferences.network",
		"system.preferences.startupdisk",
		"system.install.software",
		"system.install.apple-software",
		"com.apple.SoftwareUpdate.modify-settings",
	};

	if (doAdmin) {
		if (enable) {
			if (!installGxfpMechanismRule("org.matebooke.gxfp.admin", {
			        "MbeGxfpAuth:admin-ui",
			        "MbeGxfpAuth:admin-verify,privileged",
			    })) {
				uiEvent("ERROR:注册管理员指纹规则失败");
				return 1;
			}
			for (const auto &r : adminRights) {
				if (!wrapRightWithKofN(r, "org.matebooke.gxfp.admin")) {
					fprintf(stderr, "Warning: failed to wrap %s\n", r.c_str());
				}
			}
			writeTextFile(kAdminFlagPath, "1\n", 0600);
		} else {
			for (const auto &r : adminRights) {
				(void)restoreRightFromBackup(r);
			}
			(void)runSecurityAuthDb("/usr/bin/security authorizationdb remove 'org.matebooke.gxfp.admin' >/dev/null 2>&1");
			unlink(kAdminFlagPath);
		}
	}

	if (doScreen) {
		// Always keep Apple's native use-login-window-ui intact so loginwindow itself unlocks
		// MobileKeyBag (MKBGetDeviceLockState == 0) and desktop widgets work normally!
		(void)restoreRightFromBackup("system.login.screensaver");
		(void)runSecurityAuthDb("/usr/bin/security authorizationdb remove 'org.matebooke.gxfp.screensaver' >/dev/null 2>&1");
		if (enable) {
			writeTextFile(kScreenFlagPath, "1\n", 0600);
		} else {
			unlink(kScreenFlagPath);
		}
	}

	updatePublicMeta();
	printf("Updated authorizationdb scope=%s enabled=%d\n", scope, enable ? 1 : 0);
	uiEvent("DONE:系统指纹授权策略已更新");
	return 0;
}

static int cmdSelfTest(const char *imgA, const char *imgB) {
	std::vector<uint8_t> ga, gb;
	int wa = 0, ha = 0, wb = 0, hb = 0;
	if (!mbegxfp::loadPgmAsGray8(imgA, ga, wa, ha)) {
		fprintf(stderr, "Failed to read %s\n", imgA);
		return 1;
	}
	if (!mbegxfp::loadPgmAsGray8(imgB, gb, wb, hb)) {
		fprintf(stderr, "Failed to read %s\n", imgB);
		return 1;
	}
	auto ta = mbegxfp::sigfmExtract(ga.data(), wa, ha);
	auto tb = mbegxfp::sigfmExtract(gb.data(), wb, hb);
	const int score = mbegxfp::sigfmMatchPair(ta, tb);
	printf("A=%s (%dx%d, kp=%zu) vs B=%s (%dx%d, kp=%zu) -> SIGFM score = %d\n",
	       imgA, wa, ha, ta.keypoints.size(), imgB, wb, hb, tb.keypoints.size(), score);
	return 0;
}

static void usage(const char *prog) {
	fprintf(stderr,
	        "Usage: %s [--ui-log PATH] [--preview PATH] [--cancel-file PATH] <command> [options]\n"
	        "Commands:\n"
	        "  info                                     Show Chip ID, OTP, FW version, MCU state, PSK status\n"
	        "  diag                                     Run full TLS-PSK + dark frame + FDT UP self-test\n"
	        "  reset [--mcu] [--sensor]                 Run MCU/sensor recovery\n"
	        "  nav [frames] [outdir]                    Plaintext NAV capture (no PSK needed)\n"
	        "  psk-init [--force]                       Generate & upload new TLS-PSK (BB010002) to MCU\n"
	        "  psk-install <psk_raw32.bin>              Install existing 32-byte PSK file\n"
	        "  capture [outdir]                         Capture one TLS-PSK FPN-corrected fingerprint image\n"
	        "  enroll <user> [samples] [--append]       Enroll fingerprint impressions for <user>\n"
	        "  verify <user> [threshold] [timeout_s]    Verify finger against enrolled impressions\n"
	        "  list                                     List enrolled users\n"
	        "  delete <user>                            Remove enrolled fingerprints for <user>\n"
	        "  pam-enable [threshold] [timeout] [att]   Enable pam_gxfp.so in /etc/pam.d/sudo_local\n"
	        "  pam-disable [threshold]                  Disable pam_gxfp.so in /etc/pam.d/sudo_local\n"
	        "  auth-helper                              Socket-activated root verifier for MbeGxfpAuth.bundle\n"
	        "  authdb-enable <admin|screensaver|all>    Enable fingerprint for GUI admin / lockscreen\n"
	        "  authdb-disable <admin|screensaver|all>   Restore Apple default authorizationdb rules\n"
	        "  unlock-cred-set <user> [--stdin]         Bind encrypted login credential for Keybag unlock\n"
	        "  unlock-cred-clear <user>                 Remove bound Keybag unlock credential\n"
	        "  self-test <a.pgm> <b.pgm>                Offline SIGFM match score test\n",
	        prog);
}

} // namespace

int main(int argc, char **argv) {
	signal(SIGINT, onSignal);
	signal(SIGTERM, onSignal);

	std::vector<const char *> args;
	for (int i = 1; i < argc; ++i) {
		if (strcmp(argv[i], "--ui-log") == 0 && i + 1 < argc) {
			gUiLogPath = argv[++i];
		} else if (strcmp(argv[i], "--preview") == 0 && i + 1 < argc) {
			gPreviewPath = argv[++i];
		} else if (strcmp(argv[i], "--cancel-file") == 0 && i + 1 < argc) {
			gCancelFilePath = argv[++i];
		} else {
			args.push_back(argv[i]);
		}
	}

	if (args.empty()) {
		usage(argv[0]);
		return 2;
	}
	const char *cmd = args[0];
	const char *pskEnv = getenv("MBE_GXFP_PSK");
	const char *pskPath = (pskEnv && pskEnv[0]) ? pskEnv : kDefaultPskPath;

	if (strcmp(cmd, "info") == 0) return cmdInfo();
	if (strcmp(cmd, "diag") == 0) return cmdDiag(pskPath);
	if (strcmp(cmd, "list") == 0) return cmdList();
	if (strcmp(cmd, "reset") == 0) {
		bool mcu = false, sensor = false;
		for (size_t i = 1; i < args.size(); ++i) {
			if (strcmp(args[i], "--mcu") == 0) mcu = true;
			else if (strcmp(args[i], "--sensor") == 0) sensor = true;
		}
		return cmdReset(mcu, sensor);
	}
	if (strcmp(cmd, "nav") == 0) {
		int frames = (args.size() >= 2) ? atoi(args[1]) : 3;
		if (frames < 1) frames = 1;
		const char *outDir = (args.size() >= 3) ? args[2] : nullptr;
		return cmdNav(frames, outDir);
	}
	if (strcmp(cmd, "psk-init") == 0) {
		bool force = (args.size() >= 2 && strcmp(args[1], "--force") == 0);
		return cmdPskInit(force);
	}
	if (strcmp(cmd, "psk-install") == 0 && args.size() >= 2) {
		return cmdPskInstall(args[1]);
	}
	if (strcmp(cmd, "capture") == 0) {
		const char *outDir = (args.size() >= 2) ? args[1] : "/tmp";
		return cmdCapture(outDir, pskPath);
	}
	if (strcmp(cmd, "enroll") == 0 && args.size() >= 2) {
		const char *user = args[1];
		int samples = 12;
		bool append = false;
		for (size_t i = 2; i < args.size(); ++i) {
			if (strcmp(args[i], "--append") == 0) append = true;
			else if (atoi(args[i]) > 0) samples = atoi(args[i]);
		}
		return cmdEnroll(user, samples, append, pskPath);
	}
	if (strcmp(cmd, "verify") == 0 && args.size() >= 2) {
		const char *user = args[1];
		int threshold = (args.size() >= 3) ? atoi(args[2]) : kDefaultThreshold;
		int timeoutSec = (args.size() >= 4) ? atoi(args[3]) : 10;
		return cmdVerify(user, threshold, timeoutSec, 3, pskPath);
	}
	if (strcmp(cmd, "delete") == 0 && args.size() >= 2) {
		return cmdDelete(args[1]);
	}
	if (strcmp(cmd, "pam-enable") == 0) {
		int th = (args.size() >= 2) ? atoi(args[1]) : kDefaultThreshold;
		int to = (args.size() >= 3) ? atoi(args[2]) : 8;
		int at = (args.size() >= 4) ? atoi(args[3]) : 2;
		return cmdPamSet(true, th, to, at);
	}
	if (strcmp(cmd, "pam-disable") == 0) {
		int th = (args.size() >= 2) ? atoi(args[1]) : kDefaultThreshold;
		return cmdPamSet(false, th, 8, 2);
	}
	if (strcmp(cmd, "auth-helper") == 0) {
		return cmdAuthHelper(pskPath);
	}
	if (strcmp(cmd, "authdb-enable") == 0 && args.size() >= 2) {
		return cmdAuthDbSet(args[1], true);
	}
	if (strcmp(cmd, "authdb-disable") == 0 && args.size() >= 2) {
		return cmdAuthDbSet(args[1], false);
	}
	if (strcmp(cmd, "unlock-cred-set") == 0 && args.size() >= 2) {
		bool fromStdin = false, skipVerify = false;
		for (size_t i = 2; i < args.size(); ++i) {
			if (strcmp(args[i], "--stdin") == 0) fromStdin = true;
			else if (strcmp(args[i], "--no-verify") == 0) skipVerify = true;
		}
		return cmdUnlockCredSet(args[1], fromStdin, skipVerify);
	}
	if (strcmp(cmd, "unlock-cred-clear") == 0 && args.size() >= 2) {
		return cmdUnlockCredClear(args[1]);
	}
	if (strcmp(cmd, "apply-policy") == 0 && args.size() >= 5) {
		const bool sudoOn   = atoi(args[1]) != 0;
		const bool adminOn  = atoi(args[2]) != 0;
		const bool screenOn = atoi(args[3]) != 0;
		const int  th       = atoi(args[4]);
		int rc = cmdPamSet(sudoOn, th, 8, 2);
		if (rc == 0) rc = cmdAuthDbSet("admin", adminOn);
		if (rc == 0) rc = cmdAuthDbSet("screensaver", screenOn);
		if (rc == 0) {
			uiEvent("DONE:指纹策略已更新（sudo:%s 管理员弹窗:%s 锁屏:%s 阈值:%d）",
			        sudoOn ? "开" : "关", adminOn ? "开" : "关", screenOn ? "开" : "关", th);
		}
		return rc;
	}
	if (strcmp(cmd, "self-test") == 0 && args.size() >= 3) {
		return cmdSelfTest(args[1], args[2]);
	}

	usage(argv[0]);
	return 2;
}
