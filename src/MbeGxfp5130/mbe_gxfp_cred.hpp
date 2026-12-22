// SPDX-License-Identifier: MIT
// mbe_gxfp_cred.hpp — Machine-bound AES-256-CBC + HMAC-SHA256 local unlock credential storage
// Used strictly by root (mbe_gxfp CLI & MbeGxfpAuth.bundle screensaver-verify) to unlock
// MobileKeyBag + login keychain after Goodix GXFP5130 hardware fingerprint verification.

#pragma once

#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonDigest.h>
#include <CommonCrypto/CommonHMAC.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

extern "C" int memset_s(void *s, size_t smax, int c, size_t n);

namespace mbegxfp {

constexpr const char *kCredsDir   = "/var/db/mbegxfp/creds";
constexpr const char *kPskKeyPath = "/var/db/mbegxfp/psk_raw32.bin";

inline void secureZero(void *ptr, size_t len) {
	if (ptr && len > 0) {
		(void)::memset_s(ptr, len, 0, len);
	}
}

inline bool readHardwarePlatformUuid(std::string &outUuid) {
	outUuid.clear();
	io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
	                                               IOServiceMatching("IOPlatformExpertDevice"));
	if (!svc) return false;
	CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, CFSTR(kIOPlatformUUIDKey),
	                                                 kCFAllocatorDefault, 0);
	IOObjectRelease(svc);
	if (!prop) return false;
	bool ok = false;
	if (CFGetTypeID(prop) == CFStringGetTypeID()) {
		char buf[128] = {};
		if (CFStringGetCString(static_cast<CFStringRef>(prop), buf, sizeof(buf), kCFStringEncodingUTF8)) {
			outUuid = buf;
			ok = !outUuid.empty();
		}
	}
	CFRelease(prop);
	return ok;
}

inline bool deriveCredKeys(const std::string &user, uint8_t encKey[32], uint8_t macKey[32]) {
	uint8_t psk[32] = {};
	FILE *f = fopen(kPskKeyPath, "rb");
	if (!f) return false;
	const size_t nr = fread(psk, 1, sizeof(psk), f);
	fclose(f);
	if (nr != sizeof(psk)) {
		secureZero(psk, sizeof(psk));
		return false;
	}

	std::string uuid;
	if (!readHardwarePlatformUuid(uuid)) {
		secureZero(psk, sizeof(psk));
		return false;
	}

	auto hashWithTag = [&](const char *tag, uint8_t out[32]) {
		CC_SHA256_CTX ctx;
		CC_SHA256_Init(&ctx);
		CC_SHA256_Update(&ctx, tag, static_cast<CC_LONG>(strlen(tag)));
		CC_SHA256_Update(&ctx, psk, sizeof(psk));
		CC_SHA256_Update(&ctx, ":", 1);
		CC_SHA256_Update(&ctx, uuid.data(), static_cast<CC_LONG>(uuid.size()));
		CC_SHA256_Update(&ctx, ":", 1);
		CC_SHA256_Update(&ctx, user.data(), static_cast<CC_LONG>(user.size()));
		CC_SHA256_Final(out, &ctx);
	};

	hashWithTag("MBCR-ENC-v1:", encKey);
	hashWithTag("MBCR-MAC-v1:", macKey);
	secureZero(psk, sizeof(psk));
	return true;
}

inline std::string credFilePath(const std::string &user) {
	return std::string(kCredsDir) + "/" + user + ".cred";
}

inline bool saveEncryptedUnlockCred(const std::string &user, const std::string &password) {
	if (user.empty() || password.empty() || password.size() > 384) return false;
	if (mkdir(kCredsDir, 0700) != 0 && errno != EEXIST) return false;
	chown(kCredsDir, 0, 0);
	chmod(kCredsDir, 0700);

	uint8_t encKey[32] = {};
	uint8_t macKey[32] = {};
	if (!deriveCredKeys(user, encKey, macKey)) return false;

	uint8_t iv[16] = {};
	int rfd = open("/dev/urandom", O_RDONLY);
	if (rfd < 0 || read(rfd, iv, sizeof(iv)) != static_cast<ssize_t>(sizeof(iv))) {
		if (rfd >= 0) close(rfd);
		secureZero(encKey, sizeof(encKey));
		secureZero(macKey, sizeof(macKey));
		return false;
	}
	close(rfd);

	std::vector<uint8_t> ct(password.size() + kCCBlockSizeAES128);
	size_t outLen = 0;
	CCCryptorStatus st = CCCrypt(kCCEncrypt, kCCAlgorithmAES, kCCOptionPKCS7Padding,
	                             encKey, sizeof(encKey), iv,
	                             password.data(), password.size(),
	                             ct.data(), ct.size(), &outLen);
	secureZero(encKey, sizeof(encKey));
	if (st != kCCSuccess || outLen == 0 || outLen > 512) {
		secureZero(macKey, sizeof(macKey));
		return false;
	}
	ct.resize(outLen);

	std::vector<uint8_t> blob;
	blob.reserve(4 + 4 + 16 + 4 + outLen + 32);
	const uint8_t hdr[8] = { 'M', 'B', 'C', 'R', 1, 0, 0, 0 };
	blob.insert(blob.end(), hdr, hdr + 8);
	blob.insert(blob.end(), iv, iv + 16);
	const uint32_t ctLen32 = static_cast<uint32_t>(outLen);
	blob.push_back(static_cast<uint8_t>(ctLen32 & 0xFF));
	blob.push_back(static_cast<uint8_t>((ctLen32 >> 8) & 0xFF));
	blob.push_back(static_cast<uint8_t>((ctLen32 >> 16) & 0xFF));
	blob.push_back(static_cast<uint8_t>((ctLen32 >> 24) & 0xFF));
	blob.insert(blob.end(), ct.begin(), ct.end());

	uint8_t mac[32] = {};
	CCHmac(kCCHmacAlgSHA256, macKey, sizeof(macKey), blob.data(), blob.size(), mac);
	secureZero(macKey, sizeof(macKey));
	blob.insert(blob.end(), mac, mac + 32);

	const std::string path = credFilePath(user);
	const std::string tmp  = path + ".tmp";
	int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) return false;
	const ssize_t nw = write(fd, blob.data(), blob.size());
	fchown(fd, 0, 0);
	fchmod(fd, 0600);
	close(fd);
	if (nw != static_cast<ssize_t>(blob.size())) {
		unlink(tmp.c_str());
		return false;
	}
	if (rename(tmp.c_str(), path.c_str()) != 0) {
		unlink(tmp.c_str());
		return false;
	}
	return true;
}

inline bool loadEncryptedUnlockCred(const std::string &user, std::string &outPassword) {
	outPassword.clear();
	if (user.empty()) return false;
	const std::string path = credFilePath(user);
	struct stat st {};
	if (stat(path.c_str(), &st) != 0 || st.st_size < 4 + 4 + 16 + 4 + 16 + 32 || st.st_size > 1024) {
		return false;
	}
	// Enforce root-owned, non-world/group-readable
	if (st.st_uid != 0 || (st.st_mode & 0077) != 0) {
		return false;
	}

	std::vector<uint8_t> blob(static_cast<size_t>(st.st_size));
	FILE *f = fopen(path.c_str(), "rb");
	if (!f) return false;
	const size_t nr = fread(blob.data(), 1, blob.size(), f);
	fclose(f);
	if (nr != blob.size()) return false;

	if (memcmp(blob.data(), "MBCR", 4) != 0 || blob[4] != 1) return false;
	const uint32_t ctLen = static_cast<uint32_t>(blob[24]) |
	                       (static_cast<uint32_t>(blob[25]) << 8) |
	                       (static_cast<uint32_t>(blob[26]) << 16) |
	                       (static_cast<uint32_t>(blob[27]) << 24);
	const size_t payloadLen = 28 + static_cast<size_t>(ctLen);
	if (ctLen == 0 || ctLen > 512 || payloadLen + 32 != blob.size()) return false;

	uint8_t encKey[32] = {};
	uint8_t macKey[32] = {};
	if (!deriveCredKeys(user, encKey, macKey)) return false;

	uint8_t expectedMac[32] = {};
	CCHmac(kCCHmacAlgSHA256, macKey, sizeof(macKey), blob.data(), payloadLen, expectedMac);
	secureZero(macKey, sizeof(macKey));

	unsigned char diff = 0;
	for (size_t i = 0; i < 32; ++i) {
		diff |= static_cast<unsigned char>(expectedMac[i] ^ blob[payloadLen + i]);
	}
	secureZero(expectedMac, sizeof(expectedMac));
	if (diff != 0) {
		secureZero(encKey, sizeof(encKey));
		return false;
	}

	std::vector<uint8_t> plain(ctLen + kCCBlockSizeAES128, 0);
	size_t outLen = 0;
	CCCryptorStatus cst = CCCrypt(kCCDecrypt, kCCAlgorithmAES, kCCOptionPKCS7Padding,
	                              encKey, sizeof(encKey), blob.data() + 8,
	                              blob.data() + 28, ctLen,
	                              plain.data(), plain.size(), &outLen);
	secureZero(encKey, sizeof(encKey));
	if (cst != kCCSuccess || outLen == 0 || outLen > 384) {
		secureZero(plain.data(), plain.size());
		return false;
	}
	outPassword.assign(reinterpret_cast<const char *>(plain.data()), outLen);
	secureZero(plain.data(), plain.size());
	return true;
}

inline bool removeEncryptedUnlockCred(const std::string &user) {
	if (user.empty()) return false;
	const std::string path = credFilePath(user);
	return unlink(path.c_str()) == 0 || errno == ENOENT;
}

} // namespace mbegxfp
