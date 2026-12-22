// SPDX-License-Identifier: MIT
// gxfp_sigfm.cpp — Pure C++17 SIFT + SIGFM fingerprint matching engine.

#include "gxfp_sigfm.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <set>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>

namespace mbegxfp {

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoPi = 2.0f * kPi;

// SIFT parameters tuned for small capacitive fingerprint sensors (e.g. 64x80 / 54x176)
constexpr int   kNumOctaves         = 3;
constexpr int   kScalesPerOctave    = 3;
constexpr float kBaseSigma          = 1.6f;
constexpr float kInitSigma          = 0.5f;
constexpr float kContrastThreshold  = 0.025f;
constexpr float kEdgeThreshold      = 10.0f;
constexpr int   kMaxKeypoints       = 256;

// SIGFM geometric matching parameters (matching libfprint/sigfm/sigfm.cpp)
constexpr float kRatioTest          = 0.75f;
constexpr float kLengthTol          = 0.05f;
constexpr float kAngleTol           = 0.10f;
constexpr int   kMinMatches         = 5;

struct ImageF {
	int w = 0;
	int h = 0;
	std::vector<float> data;

	ImageF() = default;
	ImageF(int iw, int ih) : w(iw), h(ih), data(static_cast<size_t>(iw) * ih, 0.0f) {}

	float &at(int x, int y) { return data[static_cast<size_t>(y) * w + x]; }
	float  at(int x, int y) const { return data[static_cast<size_t>(y) * w + x]; }
	float  atClamp(int x, int y) const {
		x = std::clamp(x, 0, w - 1);
		y = std::clamp(y, 0, h - 1);
		return data[static_cast<size_t>(y) * w + x];
	}
};

static std::vector<float> makeGaussianKernel(float sigma) {
	int radius = static_cast<int>(std::ceil(3.0f * sigma));
	if (radius < 1) radius = 1;
	std::vector<float> k(static_cast<size_t>(2 * radius + 1));
	float sum = 0.0f;
	const float inv2s2 = 1.0f / (2.0f * sigma * sigma);
	for (int i = -radius; i <= radius; ++i) {
		const float v = std::exp(-static_cast<float>(i * i) * inv2s2);
		k[static_cast<size_t>(i + radius)] = v;
		sum += v;
	}
	for (float &v : k) v /= sum;
	return k;
}

static ImageF gaussianBlur(const ImageF &src, float sigma) {
	if (sigma <= 0.05f) return src;
	const std::vector<float> k = makeGaussianKernel(sigma);
	const int r = static_cast<int>(k.size() / 2);

	ImageF tmp(src.w, src.h);
	for (int y = 0; y < src.h; ++y) {
		const float *row = &src.data[static_cast<size_t>(y) * src.w];
		float *dstRow = &tmp.data[static_cast<size_t>(y) * src.w];
		for (int x = 0; x < src.w; ++x) {
			float acc = 0.0f;
			for (int i = -r; i <= r; ++i) {
				const int sx = std::clamp(x + i, 0, src.w - 1);
				acc += row[sx] * k[static_cast<size_t>(i + r)];
			}
			dstRow[x] = acc;
		}
	}

	ImageF dst(src.w, src.h);
	for (int y = 0; y < src.h; ++y) {
		float *dstRow = &dst.data[static_cast<size_t>(y) * src.w];
		for (int x = 0; x < src.w; ++x) {
			float acc = 0.0f;
			for (int i = -r; i <= r; ++i) {
				const int sy = std::clamp(y + i, 0, src.h - 1);
				acc += tmp.at(x, sy) * k[static_cast<size_t>(i + r)];
			}
			dstRow[x] = acc;
		}
	}
	return dst;
}

static ImageF upsample2x(const ImageF &src) {
	ImageF dst(src.w * 2, src.h * 2);
	for (int y = 0; y < dst.h; ++y) {
		const float fy = (static_cast<float>(y) + 0.5f) * 0.5f - 0.5f;
		const int y0 = std::clamp(static_cast<int>(std::floor(fy)), 0, src.h - 1);
		const int y1 = std::clamp(y0 + 1, 0, src.h - 1);
		const float wy = std::clamp(fy - y0, 0.0f, 1.0f);
		for (int x = 0; x < dst.w; ++x) {
			const float fx = (static_cast<float>(x) + 0.5f) * 0.5f - 0.5f;
			const int x0 = std::clamp(static_cast<int>(std::floor(fx)), 0, src.w - 1);
			const int x1 = std::clamp(x0 + 1, 0, src.w - 1);
			const float wx = std::clamp(fx - x0, 0.0f, 1.0f);
			const float v00 = src.at(x0, y0);
			const float v10 = src.at(x1, y0);
			const float v01 = src.at(x0, y1);
			const float v11 = src.at(x1, y1);
			dst.at(x, y) = (1.0f - wy) * ((1.0f - wx) * v00 + wx * v10) +
			               wy * ((1.0f - wx) * v01 + wx * v11);
		}
	}
	return dst;
}

static ImageF downsample2x(const ImageF &src) {
	const int nw = std::max(1, src.w / 2);
	const int nh = std::max(1, src.h / 2);
	ImageF dst(nw, nh);
	for (int y = 0; y < nh; ++y) {
		for (int x = 0; x < nw; ++x) {
			dst.at(x, y) = src.at(x * 2, y * 2);
		}
	}
	return dst;
}

struct RawKeypoint {
	int   octave;
	int   scale;
	float x;        // in octave coordinates
	float y;
	float sigmaOct; // sigma in octave coordinates
	float response;
	float angle;
};

static bool solve3x3(const float A[3][3], const float b[3], float x[3]) {
	const float det =
	    A[0][0] * (A[1][1] * A[2][2] - A[1][2] * A[2][1]) -
	    A[0][1] * (A[1][0] * A[2][2] - A[1][2] * A[2][0]) +
	    A[0][2] * (A[1][0] * A[2][1] - A[1][1] * A[2][0]);
	if (std::fabs(det) < 1e-10f) return false;
	const float invDet = 1.0f / det;

	float inv[3][3];
	inv[0][0] =  (A[1][1] * A[2][2] - A[1][2] * A[2][1]) * invDet;
	inv[0][1] = -(A[0][1] * A[2][2] - A[0][2] * A[2][1]) * invDet;
	inv[0][2] =  (A[0][1] * A[1][2] - A[0][2] * A[1][1]) * invDet;
	inv[1][0] = -(A[1][0] * A[2][2] - A[1][2] * A[2][0]) * invDet;
	inv[1][1] =  (A[0][0] * A[2][2] - A[0][2] * A[2][0]) * invDet;
	inv[1][2] = -(A[0][0] * A[1][2] - A[0][2] * A[1][0]) * invDet;
	inv[2][0] =  (A[1][0] * A[2][1] - A[1][1] * A[2][0]) * invDet;
	inv[2][1] = -(A[0][0] * A[2][1] - A[0][1] * A[2][0]) * invDet;
	inv[2][2] =  (A[0][0] * A[1][1] - A[0][1] * A[1][0]) * invDet;

	for (int i = 0; i < 3; ++i) {
		x[i] = -(inv[i][0] * b[0] + inv[i][1] * b[1] + inv[i][2] * b[2]);
	}
	return true;
}

static bool computeDescriptor(const ImageF &img, float fx, float fy, float sigmaOct,
                              float angle, uint8_t outDesc[128]) {
	constexpr int d = 4;
	constexpr int n = 8;
	const float cosT = std::cos(angle);
	const float sinT = std::sin(angle);
	const float histWidth = 3.0f * sigmaOct;
	const int radius = static_cast<int>(std::round(histWidth * 1.41421356f * (d + 1) * 0.5f));
	const int cx = static_cast<int>(std::round(fx));
	const int cy = static_cast<int>(std::round(fy));
	const float expScale = -1.0f / (0.5f * d * d);

	float hist[d + 2][d + 2][n + 2] = {};

	for (int dy = -radius; dy <= radius; ++dy) {
		const int py = cy + dy;
		if (py <= 0 || py >= img.h - 1) continue;
		for (int dx = -radius; dx <= radius; ++dx) {
			const int px = cx + dx;
			if (px <= 0 || px >= img.w - 1) continue;

			const float rx = (cosT * dx + sinT * dy) / histWidth;
			const float ry = (-sinT * dx + cosT * dy) / histWidth;
			const float rbin = ry + 0.5f * d - 0.5f;
			const float cbin = rx + 0.5f * d - 0.5f;

			if (rbin <= -1.0f || rbin >= static_cast<float>(d) ||
			    cbin <= -1.0f || cbin >= static_cast<float>(d)) {
				continue;
			}

			const float gx = img.at(px + 1, py) - img.at(px - 1, py);
			const float gy = img.at(px, py + 1) - img.at(px, py - 1);
			const float mag = std::sqrt(gx * gx + gy * gy);
			float ori = std::atan2(gy, gx) - angle;
			while (ori < 0.0f) ori += kTwoPi;
			while (ori >= kTwoPi) ori -= kTwoPi;

			const float obin = ori * (n / kTwoPi);
			const float w = std::exp((rx * rx + ry * ry) * expScale) * mag;

			const int r0 = static_cast<int>(std::floor(rbin));
			const int c0 = static_cast<int>(std::floor(cbin));
			const int o0 = static_cast<int>(std::floor(obin));
			const float dr = rbin - r0;
			const float dc = cbin - c0;
			const float do_ = obin - o0;

			for (int ir = 0; ir <= 1; ++ir) {
				const int ri = r0 + ir;
				if (ri < 0 || ri >= d) continue;
				const float wr = (ir == 0) ? (1.0f - dr) : dr;
				for (int ic = 0; ic <= 1; ++ic) {
					const int ci = c0 + ic;
					if (ci < 0 || ci >= d) continue;
					const float wc = wr * ((ic == 0) ? (1.0f - dc) : dc);
					for (int io = 0; io <= 1; ++io) {
						const int oi = (o0 + io) % n;
						const float wo = wc * ((io == 0) ? (1.0f - do_) : do_);
						hist[ri + 1][ci + 1][oi] += w * wo;
					}
				}
			}
		}
	}

	float vec[128];
	float normSq = 0.0f;
	int idx = 0;
	for (int r = 0; r < d; ++r) {
		for (int c = 0; c < d; ++c) {
			for (int o = 0; o < n; ++o) {
				const float v = hist[r + 1][c + 1][o];
				vec[idx++] = v;
				normSq += v * v;
			}
		}
	}
	if (normSq < 1e-12f) return false;
	const float invNorm = 1.0f / std::sqrt(normSq);
	float normSq2 = 0.0f;
	for (int i = 0; i < 128; ++i) {
		float v = vec[i] * invNorm;
		if (v > 0.2f) v = 0.2f;
		vec[i] = v;
		normSq2 += v * v;
	}
	if (normSq2 < 1e-12f) return false;
	const float scale = 512.0f / std::sqrt(normSq2);
	for (int i = 0; i < 128; ++i) {
		int q = static_cast<int>(std::round(vec[i] * scale));
		outDesc[i] = static_cast<uint8_t>(std::clamp(q, 0, 255));
	}
	return true;
}

} // namespace

std::vector<uint8_t> normalizeImage12To8(const uint16_t *pixels12, int width, int height) {
	const size_t n = static_cast<size_t>(width) * height;
	std::vector<uint8_t> out(n, 0);
	if (!pixels12 || width <= 0 || height <= 0) return out;

	std::vector<uint16_t> sorted(pixels12, pixels12 + n);
	std::sort(sorted.begin(), sorted.end());
	const float pLo = static_cast<float>(sorted[n / 100]);
	const float pHi = static_cast<float>(sorted[n - 1 - (n / 100)]);
	const float span = (pHi > pLo + 1.0f) ? (pHi - pLo) : 4095.0f;

	ImageF norm(width, height);
	for (size_t i = 0; i < n; ++i) {
		norm.data[i] = std::clamp((static_cast<float>(pixels12[i]) - pLo) / span, 0.0f, 1.0f);
	}

	// Mild local contrast enhancement to equalize pressure/moisture across sensor area
	const ImageF localMean = gaussianBlur(norm, 5.0f);
	ImageF sqDiff(width, height);
	for (size_t i = 0; i < n; ++i) {
		const float d = norm.data[i] - localMean.data[i];
		sqDiff.data[i] = d * d;
	}
	const ImageF localVar = gaussianBlur(sqDiff, 5.0f);

	for (size_t i = 0; i < n; ++i) {
		const float sd = std::sqrt(std::max(localVar.data[i], 0.0025f));
		const float loc = 0.5f + 0.22f * ((norm.data[i] - localMean.data[i]) / sd);
		const float blended = 0.45f * norm.data[i] + 0.55f * std::clamp(loc, 0.0f, 1.0f);
		out[i] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::round(blended * 255.0f)), 0, 255));
	}
	return out;
}

SigfmTemplate sigfmExtract(const uint8_t *gray8, int width, int height) {
	SigfmTemplate tpl;
	if (!gray8 || width < 16 || height < 16) return tpl;
	tpl.width = static_cast<uint16_t>(width);
	tpl.height = static_cast<uint16_t>(height);

	ImageF base(width, height);
	for (int i = 0; i < width * height; ++i) {
		base.data[static_cast<size_t>(i)] = static_cast<float>(gray8[i]) / 255.0f;
	}

	// Upsample 2x (Lowe's octave -1) for rich ridge detail on compact fingerprint sensors
	ImageF octBase = upsample2x(base);
	const float sigDiff = std::sqrt(std::max(kBaseSigma * kBaseSigma - 4.0f * kInitSigma * kInitSigma, 0.01f));
	octBase = gaussianBlur(octBase, sigDiff);

	const int numGauss = kScalesPerOctave + 3;
	const float k = std::pow(2.0f, 1.0f / kScalesPerOctave);
	std::vector<float> sigmas(numGauss);
	sigmas[0] = kBaseSigma;
	for (int s = 1; s < numGauss; ++s) {
		const float sPrev = kBaseSigma * std::pow(k, static_cast<float>(s - 1));
		const float sCur  = sPrev * k;
		sigmas[s] = std::sqrt(std::max(sCur * sCur - sPrev * sPrev, 0.01f));
	}

	std::vector<std::vector<ImageF>> gaussPyr(kNumOctaves);
	std::vector<std::vector<ImageF>> dogPyr(kNumOctaves);

	for (int o = 0; o < kNumOctaves; ++o) {
		if (octBase.w < 16 || octBase.h < 16) break;
		gaussPyr[o].resize(numGauss);
		gaussPyr[o][0] = octBase;
		for (int s = 1; s < numGauss; ++s) {
			gaussPyr[o][s] = gaussianBlur(gaussPyr[o][s - 1], sigmas[s]);
		}
		dogPyr[o].resize(numGauss - 1);
		for (int s = 0; s < numGauss - 1; ++s) {
			ImageF dog(gaussPyr[o][s].w, gaussPyr[o][s].h);
			const size_t n = dog.data.size();
			for (size_t i = 0; i < n; ++i) {
				dog.data[i] = gaussPyr[o][s + 1].data[i] - gaussPyr[o][s].data[i];
			}
			dogPyr[o][s] = std::move(dog);
		}
		octBase = downsample2x(gaussPyr[o][kScalesPerOctave]);
	}

	const float prelimThresh = 0.5f * kContrastThreshold / kScalesPerOctave;
	const float edgeLimit = ((kEdgeThreshold + 1.0f) * (kEdgeThreshold + 1.0f)) / kEdgeThreshold;

	std::vector<RawKeypoint> rawKps;
	rawKps.reserve(512);

	for (int o = 0; o < static_cast<int>(dogPyr.size()); ++o) {
		if (dogPyr[o].empty()) continue;
		const int w = dogPyr[o][0].w;
		const int h = dogPyr[o][0].h;

		for (int s = 1; s <= kScalesPerOctave; ++s) {
			const ImageF &prev = dogPyr[o][s - 1];
			const ImageF &curr = dogPyr[o][s];
			const ImageF &next = dogPyr[o][s + 1];

			for (int y = 4; y < h - 4; ++y) {
				for (int x = 4; x < w - 4; ++x) {
					const float val = curr.at(x, y);
					if (std::fabs(val) < prelimThresh) continue;

					bool isMax = true, isMin = true;
					for (int dy = -1; dy <= 1 && (isMax || isMin); ++dy) {
						for (int dx = -1; dx <= 1 && (isMax || isMin); ++dx) {
							const float vp = prev.at(x + dx, y + dy);
							const float vc = curr.at(x + dx, y + dy);
							const float vn = next.at(x + dx, y + dy);
							if (vp >= val || vn >= val || ((dx != 0 || dy != 0) && vc >= val)) isMax = false;
							if (vp <= val || vn <= val || ((dx != 0 || dy != 0) && vc <= val)) isMin = false;
						}
					}
					if (!isMax && !isMin) continue;

					// Subpixel 3D quadratic refinement
					int rx = x, ry = y, rs = s;
					float off[3] = { 0, 0, 0 };
					bool converged = false;
					for (int iter = 0; iter < 5; ++iter) {
						if (rs < 1 || rs > kScalesPerOctave || rx < 3 || rx >= w - 3 || ry < 3 || ry >= h - 3) {
							break;
						}
						const ImageF &dp = dogPyr[o][rs - 1];
						const ImageF &dc = dogPyr[o][rs];
						const ImageF &dn = dogPyr[o][rs + 1];

						const float c = dc.at(rx, ry);
						const float grad[3] = {
							0.5f * (dc.at(rx + 1, ry) - dc.at(rx - 1, ry)),
							0.5f * (dc.at(rx, ry + 1) - dc.at(rx, ry - 1)),
							0.5f * (dn.at(rx, ry) - dp.at(rx, ry)),
						};
						const float dxx = dc.at(rx + 1, ry) + dc.at(rx - 1, ry) - 2.0f * c;
						const float dyy = dc.at(rx, ry + 1) + dc.at(rx, ry - 1) - 2.0f * c;
						const float dss = dn.at(rx, ry) + dp.at(rx, ry) - 2.0f * c;
						const float dxy = 0.25f * (dc.at(rx + 1, ry + 1) - dc.at(rx - 1, ry + 1) -
						                           dc.at(rx + 1, ry - 1) + dc.at(rx - 1, ry - 1));
						const float dxs = 0.25f * (dn.at(rx + 1, ry) - dn.at(rx - 1, ry) -
						                           dp.at(rx + 1, ry) + dp.at(rx - 1, ry));
						const float dys = 0.25f * (dn.at(rx, ry + 1) - dn.at(rx, ry - 1) -
						                           dp.at(rx, ry + 1) + dp.at(rx, ry - 1));
						const float H[3][3] = {
							{ dxx, dxy, dxs },
							{ dxy, dyy, dys },
							{ dxs, dys, dss },
						};
						if (!solve3x3(H, grad, off)) break;

						if (std::fabs(off[0]) < 0.5f && std::fabs(off[1]) < 0.5f && std::fabs(off[2]) < 0.5f) {
							const float resp = c + 0.5f * (grad[0] * off[0] + grad[1] * off[1] + grad[2] * off[2]);
							if (std::fabs(resp) * kScalesPerOctave < kContrastThreshold) break;
							const float tr = dxx + dyy;
							const float det = dxx * dyy - dxy * dxy;
							if (det <= 0.0f || (tr * tr / det) >= edgeLimit) break;

							const float fx = rx + off[0];
							const float fy = ry + off[1];
							const float fs = rs + off[2];
							if (fx < 3 || fx >= w - 3 || fy < 3 || fy >= h - 3) break;

							const float sigOct = kBaseSigma * std::pow(2.0f, fs / kScalesPerOctave);
							// Dominant orientation histogram (36 bins)
							const ImageF &gImg = gaussPyr[o][rs];
							const float oriSigma = 1.5f * sigOct;
							const int oriRad = static_cast<int>(std::round(3.0f * oriSigma));
							float hist[36] = {};
							const float expf = -1.0f / (2.0f * oriSigma * oriSigma);
							for (int dy = -oriRad; dy <= oriRad; ++dy) {
								const int py = ry + dy;
								if (py <= 0 || py >= h - 1) continue;
								for (int dx = -oriRad; dx <= oriRad; ++dx) {
									const int px = rx + dx;
									if (px <= 0 || px >= w - 1) continue;
									const float gx = gImg.at(px + 1, py) - gImg.at(px - 1, py);
									const float gy = gImg.at(px, py + 1) - gImg.at(px, py - 1);
									const float mag = std::sqrt(gx * gx + gy * gy);
									float ang = std::atan2(gy, gx);
									if (ang < 0.0f) ang += kTwoPi;
									int bin = static_cast<int>(std::round(ang * 36.0f / kTwoPi)) % 36;
									hist[bin] += mag * std::exp(static_cast<float>(dx * dx + dy * dy) * expf);
								}
							}
							// Smooth orientation histogram twice
							for (int sm = 0; sm < 2; ++sm) {
								float tmp[36];
								for (int b = 0; b < 36; ++b) {
									tmp[b] = (hist[(b + 35) % 36] + hist[b] + hist[(b + 1) % 36]) / 3.0f;
								}
								memcpy(hist, tmp, sizeof(hist));
							}
							float maxH = 0.0f;
							for (int b = 0; b < 36; ++b) maxH = std::max(maxH, hist[b]);
							const float peakThresh = 0.8f * maxH;
							for (int b = 0; b < 36; ++b) {
								const float hL = hist[(b + 35) % 36];
								const float hC = hist[b];
								const float hR = hist[(b + 1) % 36];
								if (hC > hL && hC > hR && hC >= peakThresh) {
									const float denom = hL - 2.0f * hC + hR;
									float binF = static_cast<float>(b);
									if (std::fabs(denom) > 1e-8f) {
										binF += 0.5f * (hL - hR) / denom;
									}
									if (binF < 0.0f) binF += 36.0f;
									if (binF >= 36.0f) binF -= 36.0f;
									RawKeypoint rk {};
									rk.octave = o;
									rk.scale = rs;
									rk.x = fx;
									rk.y = fy;
									rk.sigmaOct = sigOct;
									rk.response = std::fabs(resp);
									rk.angle = binF * (kTwoPi / 36.0f);
									rawKps.push_back(rk);
								}
							}
							converged = true;
							break;
						}
						rx += static_cast<int>(std::round(off[0]));
						ry += static_cast<int>(std::round(off[1]));
						rs += static_cast<int>(std::round(off[2]));
					}
					(void)converged;
				}
			}
		}
	}

	// Keep top strongest keypoints
	if (rawKps.size() > kMaxKeypoints) {
		std::nth_element(rawKps.begin(), rawKps.begin() + kMaxKeypoints, rawKps.end(),
		                 [](const RawKeypoint &a, const RawKeypoint &b) {
			                 return a.response > b.response;
		                 });
		rawKps.resize(kMaxKeypoints);
	}

	tpl.keypoints.reserve(rawKps.size());
	for (const auto &rk : rawKps) {
		SigfmKeypoint kp {};
		if (!computeDescriptor(gaussPyr[rk.octave][rk.scale], rk.x, rk.y, rk.sigmaOct, rk.angle, kp.desc)) {
			continue;
		}
		// Convert back from upsampled octave coordinates to original image coordinates
		const float coordScale = std::pow(2.0f, static_cast<float>(rk.octave - 1));
		kp.x = rk.x * coordScale;
		kp.y = rk.y * coordScale;
		tpl.keypoints.push_back(kp);
	}
	return tpl;
}

int sigfmMatchPair(const SigfmTemplate &probe, const SigfmTemplate &enrolled) {
	if (probe.keypoints.size() < static_cast<size_t>(kMinMatches) ||
	    enrolled.keypoints.size() < static_cast<size_t>(kMinMatches)) {
		return 0;
	}

	struct MatchPt {
		int x1, y1, x2, y2;
		bool operator<(const MatchPt &o) const {
			return std::tie(y1, x1, y2, x2) < std::tie(o.y1, o.x1, o.y2, o.x2);
		}
	};

	const float ratioSq = kRatioTest * kRatioTest;
	std::set<MatchPt> uniqueMatches;

	for (const auto &kp1 : probe.keypoints) {
		uint32_t best1 = 0xFFFFFFFFu;
		uint32_t best2 = 0xFFFFFFFFu;
		size_t bestIdx = 0;

		for (size_t j = 0; j < enrolled.keypoints.size(); ++j) {
			const uint8_t *d1 = kp1.desc;
			const uint8_t *d2 = enrolled.keypoints[j].desc;
			uint32_t distSq = 0;
			for (int k = 0; k < 128; ++k) {
				const int diff = static_cast<int>(d1[k]) - static_cast<int>(d2[k]);
				distSq += static_cast<uint32_t>(diff * diff);
			}
			if (distSq < best1) {
				best2 = best1;
				best1 = distSq;
				bestIdx = j;
			} else if (distSq < best2) {
				best2 = distSq;
			}
		}

		if (best2 > 0 && static_cast<float>(best1) < ratioSq * static_cast<float>(best2)) {
			const auto &kp2 = enrolled.keypoints[bestIdx];
			uniqueMatches.insert(MatchPt{
			    static_cast<int>(std::lround(kp1.x)),
			    static_cast<int>(std::lround(kp1.y)),
			    static_cast<int>(std::lround(kp2.x)),
			    static_cast<int>(std::lround(kp2.y)),
			});
		}
	}

	if (uniqueMatches.size() < static_cast<size_t>(kMinMatches)) {
		return 0;
	}

	std::vector<MatchPt> matches(uniqueMatches.begin(), uniqueMatches.end());

	struct AngleVec {
		double cosVal;
		double sinVal;
	};
	std::vector<AngleVec> angles;
	angles.reserve(matches.size() * matches.size() / 2);

	for (size_t j = 0; j < matches.size(); ++j) {
		for (size_t k = j + 1; k < matches.size(); ++k) {
			const double v1x = matches[j].x1 - matches[k].x1;
			const double v1y = matches[j].y1 - matches[k].y1;
			const double v2x = matches[j].x2 - matches[k].x2;
			const double v2y = matches[j].y2 - matches[k].y2;

			const double l1 = std::hypot(v1x, v1y);
			const double l2 = std::hypot(v2x, v2y);
			if (l1 < 2.0 || l2 < 2.0) continue;

			if (1.0 - std::min(l1, l2) / std::max(l1, l2) <= kLengthTol) {
				const double prod = l1 * l2;
				const double cosA = std::clamp((v1x * v2x + v1y * v2y) / prod, -1.0, 1.0);
				const double sinA = std::clamp((v1x * v2y - v1y * v2x) / prod, -1.0, 1.0);
				angles.push_back(AngleVec{
				    M_PI * 0.5 + std::asin(cosA),
				    std::acos(sinA),
				});
			}
		}
	}

	if (angles.size() < static_cast<size_t>(kMinMatches)) {
		return 0;
	}

	int count = 0;
	for (size_t j = 0; j < angles.size(); ++j) {
		for (size_t k = j + 1; k < angles.size(); ++k) {
			if (std::fabs(angles[j].sinVal - angles[k].sinVal) <= kAngleTol &&
			    std::fabs(angles[j].cosVal - angles[k].cosVal) <= kAngleTol) {
				++count;
			}
		}
	}
	return count;
}

SigfmMatchResult sigfmMatchCollection(const SigfmTemplate &probe,
                                      const std::vector<SigfmTemplate> &enrolled) {
	SigfmMatchResult res;
	res.probeKeypoints = static_cast<int>(probe.keypoints.size());
	res.scores.reserve(enrolled.size());
	for (size_t i = 0; i < enrolled.size(); ++i) {
		const int sc = sigfmMatchPair(probe, enrolled[i]);
		res.scores.push_back(sc);
		if (sc > res.bestScore) {
			res.bestScore = sc;
			res.bestIndex = static_cast<int>(i);
		}
	}
	return res;
}

bool sigfmSaveUserTemplates(const std::string &path, const std::vector<SigfmTemplate> &templates) {
	const std::string tmpPath = path + ".tmp";
	const int fd = open(tmpPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) return false;
	FILE *f = fdopen(fd, "wb");
	if (!f) { close(fd); unlink(tmpPath.c_str()); return false; }

	const uint8_t magic[4] = { 'M', 'B', 'F', 'P' };
	const uint32_t ver = 1u;
	const uint32_t count = static_cast<uint32_t>(templates.size());
	bool ok = fwrite(magic, 1, 4, f) == 4 &&
	          fwrite(&ver, sizeof(ver), 1, f) == 1 &&
	          fwrite(&count, sizeof(count), 1, f) == 1;

	for (const auto &t : templates) {
		if (!ok) break;
		const uint32_t nkp = static_cast<uint32_t>(t.keypoints.size());
		ok = fwrite(&t.width, sizeof(t.width), 1, f) == 1 &&
		     fwrite(&t.height, sizeof(t.height), 1, f) == 1 &&
		     fwrite(&nkp, sizeof(nkp), 1, f) == 1;
		for (const auto &kp : t.keypoints) {
			if (!ok) break;
			ok = fwrite(&kp.x, sizeof(kp.x), 1, f) == 1 &&
			     fwrite(&kp.y, sizeof(kp.y), 1, f) == 1 &&
			     fwrite(kp.desc, 1, 128, f) == 128;
		}
	}

	if (fflush(f) != 0) ok = false;
	fclose(f);
	if (!ok) {
		unlink(tmpPath.c_str());
		return false;
	}
	chmod(tmpPath.c_str(), 0600);
	if (rename(tmpPath.c_str(), path.c_str()) != 0) {
		unlink(tmpPath.c_str());
		return false;
	}
	return true;
}

bool sigfmLoadUserTemplates(const std::string &path, std::vector<SigfmTemplate> &outTemplates) {
	outTemplates.clear();
	FILE *f = fopen(path.c_str(), "rb");
	if (!f) return false;

	uint8_t magic[4] = {};
	uint32_t ver = 0, count = 0;
	if (fread(magic, 1, 4, f) != 4 || memcmp(magic, "MBFP", 4) != 0 ||
	    fread(&ver, sizeof(ver), 1, f) != 1 || ver != 1u ||
	    fread(&count, sizeof(count), 1, f) != 1 || count > 64u) {
		fclose(f);
		return false;
	}

	outTemplates.reserve(count);
	for (uint32_t i = 0; i < count; ++i) {
		SigfmTemplate t;
		uint32_t nkp = 0;
		if (fread(&t.width, sizeof(t.width), 1, f) != 1 ||
		    fread(&t.height, sizeof(t.height), 1, f) != 1 ||
		    fread(&nkp, sizeof(nkp), 1, f) != 1 || nkp > 2048u) {
			fclose(f);
			outTemplates.clear();
			return false;
		}
		t.keypoints.resize(nkp);
		for (uint32_t j = 0; j < nkp; ++j) {
			if (fread(&t.keypoints[j].x, sizeof(float), 1, f) != 1 ||
			    fread(&t.keypoints[j].y, sizeof(float), 1, f) != 1 ||
			    fread(t.keypoints[j].desc, 1, 128, f) != 128) {
				fclose(f);
				outTemplates.clear();
				return false;
			}
		}
		outTemplates.push_back(std::move(t));
	}
	fclose(f);
	return true;
}

bool loadPgmAsGray8(const std::string &path, std::vector<uint8_t> &outGray, int &outW, int &outH) {
	FILE *f = fopen(path.c_str(), "rb");
	if (!f) return false;
	char magic[4] = {};
	if (fscanf(f, "%3s", magic) != 1 || strcmp(magic, "P5") != 0) {
		fclose(f);
		return false;
	}
	auto skipComments = [f]() {
		int c;
		while ((c = fgetc(f)) != EOF) {
			if (c == '#') {
				while ((c = fgetc(f)) != EOF && c != '\n') {}
			} else if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
				ungetc(c, f);
				break;
			}
		}
	};
	int w = 0, h = 0, maxval = 0;
	skipComments(); if (fscanf(f, "%d", &w) != 1) { fclose(f); return false; }
	skipComments(); if (fscanf(f, "%d", &h) != 1) { fclose(f); return false; }
	skipComments(); if (fscanf(f, "%d", &maxval) != 1) { fclose(f); return false; }
	(void)fgetc(f); // single whitespace
	if (w <= 0 || h <= 0 || w > 1024 || h > 1024 || maxval <= 0 || maxval > 65535) {
		fclose(f);
		return false;
	}
	const size_t n = static_cast<size_t>(w) * h;
	if (maxval <= 255) {
		outGray.resize(n);
		if (fread(outGray.data(), 1, n, f) != n) { fclose(f); return false; }
	} else {
		std::vector<uint8_t> raw(n * 2);
		if (fread(raw.data(), 1, n * 2, f) != n * 2) { fclose(f); return false; }
		std::vector<uint16_t> u16(n);
		for (size_t i = 0; i < n; ++i) {
			u16[i] = static_cast<uint16_t>((raw[i * 2] << 8) | raw[i * 2 + 1]);
		}
		outGray = normalizeImage12To8(u16.data(), w, h);
	}
	fclose(f);
	outW = w;
	outH = h;
	return true;
}

bool saveGray8Pgm(const std::string &path, const uint8_t *gray, int w, int h) {
	if (!gray || w <= 0 || h <= 0) return false;
	FILE *f = fopen(path.c_str(), "wb");
	if (!f) return false;
	fprintf(f, "P5\n%d %d\n255\n", w, h);
	const size_t n = static_cast<size_t>(w) * h;
	const bool ok = fwrite(gray, 1, n, f) == n;
	fclose(f);
	return ok;
}

} // namespace mbegxfp
