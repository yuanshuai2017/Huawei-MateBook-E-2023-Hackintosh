// SPDX-License-Identifier: MIT
// gxfp_sigfm.hpp — Self-contained C++17 SIFT + SIGFM fingerprint feature extractor,
// geometric matcher, and template store (zero OpenCV dependency).

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace mbegxfp {

struct SigfmKeypoint {
	float   x = 0.0f;
	float   y = 0.0f;
	uint8_t desc[128] = {};
};

struct SigfmTemplate {
	uint16_t                   width = 0;
	uint16_t                   height = 0;
	std::vector<SigfmKeypoint> keypoints;
};

struct SigfmMatchResult {
	int bestScore = 0;
	int bestIndex = -1;
	int probeKeypoints = 0;
	std::vector<int> scores;
};

// Convert 12-bit FPN-corrected sensor image (0..4095) into normalized 8-bit grayscale.
std::vector<uint8_t> normalizeImage12To8(const uint16_t *pixels12, int width, int height);

// Extract SIFT keypoints & 128-dim descriptors from 8-bit grayscale image.
SigfmTemplate sigfmExtract(const uint8_t *gray8, int width, int height);

// Compute SIGFM geometric consistency score between two templates (0 = no match).
int sigfmMatchPair(const SigfmTemplate &probe, const SigfmTemplate &enrolled);

// Match a probe template against all enrolled impressions of a user.
SigfmMatchResult sigfmMatchCollection(const SigfmTemplate &probe,
                                      const std::vector<SigfmTemplate> &enrolled);

// Save / load a user's enrolled template collection to disk (mode 0600).
bool sigfmSaveUserTemplates(const std::string &path, const std::vector<SigfmTemplate> &templates);
bool sigfmLoadUserTemplates(const std::string &path, std::vector<SigfmTemplate> &outTemplates);

// Read 8-bit or 16-bit binary PGM (P5) for offline benchmarking/self-test.
bool loadPgmAsGray8(const std::string &path, std::vector<uint8_t> &outGray, int &outW, int &outH);

// Write 8-bit binary PGM (P5).
bool saveGray8Pgm(const std::string &path, const uint8_t *gray, int w, int h);

} // namespace mbegxfp
