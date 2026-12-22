// SPDX-License-Identifier: MIT
// pam_gxfp.cpp — macOS PAM Authentication Module for Goodix GXFP5130 (sudo_local).
//
// Install:
//   /usr/local/lib/pam/pam_gxfp.so  (0755 root:wheel)
//   /etc/pam.d/sudo_local:
//     auth       sufficient     /usr/local/lib/pam/pam_gxfp.so
//
// Module options (optional):
//   threshold=N   SIGFM minimum match score (default: 15)
//   timeout=N     Per-attempt finger timeout in seconds (default: 8)
//   attempts=N    Max finger attempts before password fallback (default: 2)
//   allow_ssh     Do not auto-skip when SSH_CONNECTION / SSH_TTY is set
//   verbose       Print Chinese TTY progress prompts (silent by default)
//   quiet         Keep silent (default)

#define PAM_SM_AUTH
#include <security/pam_appl.h>
#include <security/pam_modules.h>

#include "gxfp_sigfm.hpp"

extern "C" {
#include "gxfp/algo/common.h"
#include "gxfp/tls/tls_constants.h"
#include "gxfp_tool.h"
}

#include <cerrno>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

constexpr const char *kPskPath          = "/var/db/mbegxfp/psk_raw32.bin";
constexpr const char *kUsersDir         = "/var/db/mbegxfp/users";
constexpr int         kDefaultThreshold = 15;
constexpr int         kDefaultTimeoutS  = 10;
constexpr int         kDefaultAttempts  = 2;

static volatile sig_atomic_t gPamCancel = 0;

static void pamSigHandler(int) {
	gPamCancel = 1;
}

class TtyPrompt {
public:
	explicit TtyPrompt(bool quiet) : quiet_(quiet) {
		if (quiet_) return;
		fd_ = open("/dev/tty", O_WRONLY | O_NOCTTY);
		if (fd_ >= 0) {
			owned_ = true;
		} else if (isatty(STDERR_FILENO)) {
			fd_ = STDERR_FILENO;
		}
	}
	~TtyPrompt() {
		if (owned_ && fd_ >= 0) close(fd_);
	}
	void printf(const char *fmt, ...) const __attribute__((format(printf, 2, 3))) {
		if (quiet_ || fd_ < 0 || !fmt) return;
		char buf[512];
		va_list ap;
		va_start(ap, fmt);
		int n = vsnprintf(buf, sizeof(buf), fmt, ap);
		va_end(ap);
		if (n <= 0) return;
		size_t len = (static_cast<size_t>(n) < sizeof(buf)) ? static_cast<size_t>(n) : (sizeof(buf) - 1);
		size_t off = 0;
		while (off < len) {
			ssize_t w = write(fd_, buf + off, len - off);
			if (w <= 0) break;
			off += static_cast<size_t>(w);
		}
	}

private:
	bool quiet_ = false;
	bool owned_ = false;
	int  fd_    = -1;
};

static bool isSafeUser(const char *u) {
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

static bool loadPsk32(uint8_t out[32]) {
	uint8_t *buf = nullptr;
	size_t len = 0;
	if (gxfp_read_file_all(kPskPath, &buf, &len) < 0) return false;
	const bool ok = (len == GXFP5130_PSK_LEN);
	if (ok) memcpy(out, buf, GXFP5130_PSK_LEN);
	if (buf) {
		memset(buf, 0, len);
		free(buf);
	}
	return ok;
}

} // namespace

extern "C" {

PAM_EXTERN int pam_sm_authenticate(pam_handle_t *pamh, int flags, int argc, const char **argv) {
	int threshold = kDefaultThreshold;
	int timeoutS  = kDefaultTimeoutS;
	int attempts  = kDefaultAttempts;
	bool allowSsh = false;
	bool quiet    = false;
	bool verbose  = false;

	for (int i = 0; i < argc; ++i) {
		if (!argv[i]) continue;
		if (strncmp(argv[i], "threshold=", 10) == 0) {
			const int v = atoi(argv[i] + 10);
			if (v > 0) threshold = v;
		} else if (strncmp(argv[i], "timeout=", 8) == 0) {
			const int v = atoi(argv[i] + 8);
			if (v >= 1 && v <= 60) timeoutS = v;
		} else if (strncmp(argv[i], "attempts=", 9) == 0) {
			const int v = atoi(argv[i] + 9);
			if (v >= 1 && v <= 5) attempts = v;
		} else if (strcmp(argv[i], "allow_ssh") == 0) {
			allowSsh = true;
		} else if (strcmp(argv[i], "verbose") == 0) {
			verbose = true;
			quiet = false;
		} else if (strcmp(argv[i], "quiet") == 0) {
			quiet = true;
		}
	}

	// Skip remote SSH sessions automatically so sudo over SSH falls straight through to password
	if (!allowSsh && (getenv("SSH_CONNECTION") || getenv("SSH_CLIENT") || getenv("SSH_TTY"))) {
		return PAM_IGNORE;
	}

	const char *user = nullptr;
	if (pam_get_user(pamh, &user, nullptr) != PAM_SUCCESS || !isSafeUser(user)) {
		return PAM_IGNORE;
	}

	// Fast-path check: if PSK or user templates don't exist, return PAM_IGNORE immediately (<1 ms)
	const std::string tplPath = std::string(kUsersDir) + "/" + user + ".gxfp";
	struct stat st {};
	if (stat(kPskPath, &st) != 0 || st.st_size != 32 || stat(tplPath.c_str(), &st) != 0) {
		return PAM_IGNORE;
	}

	uint8_t psk[32] = {};
	if (!loadPsk32(psk)) {
		return PAM_IGNORE;
	}

	std::vector<mbegxfp::SigfmTemplate> enrolled;
	if (!mbegxfp::sigfmLoadUserTemplates(tplPath, enrolled) || enrolled.empty()) {
		memset(psk, 0, sizeof(psk));
		return PAM_IGNORE;
	}

	struct gxfp_tool tool {};
	int r = gxfp_tool_open(&tool, "/dev/gxfp", psk, sizeof(psk));
	memset(psk, 0, sizeof(psk));
	if (r < 0) {
		return PAM_IGNORE;
	}

	// Install temporary SIGINT handler (and unmask SIGINT) so Ctrl+C cancels cleanly to password prompt
	gPamCancel = 0;
	struct sigaction sa {}, oldSa {};
	sa.sa_handler = pamSigHandler;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	sigaction(SIGINT, &sa, &oldSa);
	sigset_t sigSet, oldMask;
	sigemptyset(&sigSet);
	sigaddset(&sigSet, SIGINT);
	sigprocmask(SIG_UNBLOCK, &sigSet, &oldMask);

	TtyPrompt tty(quiet);
	if (verbose) {
		tty.printf("正在准备指纹传感器...");
	}

	int pamRet = PAM_AUTH_ERR;
	r = gxfp_tool_activate(&tool, 8000);
	if (r < 0) {
		if (verbose) tty.printf("\r\033[K");
		pamRet = PAM_IGNORE;
	} else {
		for (int att = 1; att <= attempts && !gPamCancel; ++att) {
			if (att == 1) {
				tty.printf("\r请按指纹: \033[K");
			} else {
				tty.printf("\r请再按一次指纹: \033[K");
			}

			r = gxfp_tool_wait_finger_cancelable(&tool, 1, timeoutS * 1000, &gPamCancel);
			if (r < 0) {
				tty.printf("\r\033[K");
				if (gPamCancel) {
					pamRet = PAM_IGNORE;
				}
				break;
			}

			struct gxfp_decoded_image img {};
			r = gxfp_tool_capture(&tool, 6000, &img);
			if (r < 0) {
				continue;
			}

			auto gray8 = mbegxfp::normalizeImage12To8(img.pixels, img.cols, img.rows);
			auto probe = mbegxfp::sigfmExtract(gray8.data(), img.cols, img.rows);
			gxfp_decoded_image_free(&img);

			const auto res = mbegxfp::sigfmMatchCollection(probe, enrolled);
			if (res.bestScore >= threshold) {
				if (verbose) {
					tty.printf("\r✓ 指纹通过（得分 %d）\033[K\n", res.bestScore);
				} else {
					tty.printf("\r\033[K");
				}
				pamRet = PAM_SUCCESS;
				break;
			}

			if (att < attempts && !gPamCancel) {
				if (verbose) {
					tty.printf("\r未匹配（%d/%d），请重试: \033[K", res.bestScore, threshold);
				} else {
					tty.printf("\r未识别，请再试: \033[K");
				}
				(void)gxfp_tool_wait_finger_cancelable(&tool, 0, 3000, &gPamCancel);
			} else {
				tty.printf("\r\033[K");
			}
		}
	}

	gxfp_tool_close(&tool);
	sigprocmask(SIG_SETMASK, &oldMask, nullptr);
	sigaction(SIGINT, &oldSa, nullptr);
	return pamRet;
}

PAM_EXTERN int pam_sm_setcred(pam_handle_t *, int, int, const char **) {
	return PAM_SUCCESS;
}

} // extern "C"
