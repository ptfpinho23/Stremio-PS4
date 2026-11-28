// The SSE2 YUV -> RGBA conversion against the scalar reference, for every
// source layout, odd widths (SIMD + scalar tail) and both colour matrices.
#include "../src/video/nv12.h"
#include "test.h"

#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

const int TOLERANCE = 3; // SIMD uses 6-bit coefficients, the reference 8-bit

struct Picture {
	int w, h;
	std::vector<uint8_t> y, u, v, uv; // 8-bit planes (+ interleaved UV for NV12)
	std::vector<uint16_t> y10, u10, v10;
	std::vector<uint16_t> y16, uv16; // P010: the 8-bit value in the high byte
};

Picture random_picture(int w, int h, unsigned seed) {
	srand(seed);
	Picture p{ w, h };
	const int cw = (w + 1) / 2, ch = (h + 1) / 2;
	p.y.resize((size_t)w * h + 64);
	p.u.resize((size_t)cw * ch + 64);
	p.v.resize(p.u.size());
	for (auto &b : p.y) b = (uint8_t)(rand() & 0xFF);
	for (auto &b : p.u) b = (uint8_t)(rand() & 0xFF);
	for (auto &b : p.v) b = (uint8_t)(rand() & 0xFF);
	p.uv.resize((size_t)cw * 2 * ch + 64);
	for (int i = 0; i < cw * ch; i++) {
		p.uv[i * 2] = p.u[i];
		p.uv[i * 2 + 1] = p.v[i];
	}
	// 10-bit: the 8-bit value << 2 plus noise in the low bits, which the
	// conversion drops.
	auto widen = [](const std::vector<uint8_t> &src, std::vector<uint16_t> &dst) {
		dst.resize(src.size());
		for (size_t i = 0; i < src.size(); i++) dst[i] = (uint16_t)((src[i] << 2) | (rand() & 3));
	};
	widen(p.y, p.y10);
	widen(p.u, p.u10);
	widen(p.v, p.v10);
	auto high = [](const std::vector<uint8_t> &src, std::vector<uint16_t> &dst) {
		dst.resize(src.size());
		for (size_t i = 0; i < src.size(); i++) dst[i] = (uint16_t)((src[i] << 8) | (rand() & 0xFF));
	};
	high(p.y, p.y16);
	high(p.uv, p.uv16);
	return p;
}

nv12::Nv12 as_nv12(const Picture &p) {
	return nv12::Nv12{ p.y.data(), p.uv.data(), (size_t)p.w, (size_t)((p.w + 1) / 2) * 2 };
}
nv12::I420 as_i420(const Picture &p) {
	return nv12::I420{ p.y.data(), p.u.data(), p.v.data(), (size_t)p.w, (size_t)((p.w + 1) / 2) };
}
nv12::P10 as_p10(const Picture &p) {
	return nv12::P10{ (const uint8_t *)p.y10.data(), (const uint8_t *)p.u10.data(), (const uint8_t *)p.v10.data(),
		(size_t)p.w * 2, (size_t)((p.w + 1) / 2) * 2 };
}
nv12::P010 as_p010(const Picture &p) {
	return nv12::P010{ (const uint8_t *)p.y16.data(), (const uint8_t *)p.uv16.data(), (size_t)p.w * 2,
		(size_t)((p.w + 1) / 2) * 4, 8 };
}
// 10-bit samples in the low bits of 16-bit words (the PS4 decoder's layout),
// interleaving the planar 10-bit chroma.
struct Lsb10 {
	std::vector<uint16_t> uv;
	nv12::P010 src;
};
Lsb10 as_lsb10(const Picture &p) {
	Lsb10 l;
	l.uv.resize(p.u10.size() * 2);
	for (size_t i = 0; i < p.u10.size(); i++) {
		l.uv[i * 2] = p.u10[i];
		l.uv[i * 2 + 1] = p.v10[i];
	}
	l.src = nv12::P010{ (const uint8_t *)p.y10.data(), (const uint8_t *)l.uv.data(), (size_t)p.w * 2,
		(size_t)((p.w + 1) / 2) * 4, 2 };
	return l;
}

template <class Src>
int max_difference(const Src &src, int w, int h, bool bt709, bool full) {
	std::vector<uint8_t> simd((size_t)w * h * 4), ref((size_t)w * h * 4);
	nv12::convert_rows(src, w, 0, h, bt709, full, simd.data());
	nv12::scalar_columns(src, 0, w, 0, h, nv12::coefficients(bt709, full, 8), ref.data());
	int worst = 0;
	for (size_t i = 0; i < simd.size(); i++) worst = std::max(worst, std::abs((int)simd[i] - (int)ref[i]));
	return worst;
}

// Half size: SIMD against the scalar reference, rows `out_w` pixels apart.
template <class Src>
int max_half_difference(const Src &src, int w, int h, bool bt709, bool full, int out_w = 0) {
	const int ow = w / 2, oh = h / 2;
	if (out_w <= 0) out_w = ow;
	std::vector<uint8_t> simd((size_t)out_w * oh * 4, 0), ref((size_t)out_w * oh * 4, 0);
	nv12::convert_rows_half(src, w, 0, h, bt709, full, simd.data(), out_w);
	nv12::scalar_half_columns(src, 0, ow, 0, h, nv12::coefficients(bt709, full, 8), ref.data(), out_w);
	int worst = 0;
	for (size_t i = 0; i < simd.size(); i++) worst = std::max(worst, std::abs((int)simd[i] - (int)ref[i]));
	return worst;
}

} // namespace

TEST(nv12_simd_matches_reference) {
	for (int w : { 16, 34, 64, 158 }) {
		const int h = 6;
		const Picture p = random_picture(w, h, (unsigned)w);
		const int cw = (w + 1) / 2;
		for (int m = 0; m < 4; m++) {
			const bool bt709 = m & 1, full = m & 2;
			const int nv = max_difference(nv12::Nv12{ p.y.data(), p.uv.data(), (size_t)w, (size_t)cw * 2 }, w, h, bt709, full);
			const int i420 = max_difference(nv12::I420{ p.y.data(), p.u.data(), p.v.data(), (size_t)w, (size_t)cw }, w, h, bt709, full);
			const int p10 = max_difference(nv12::P10{ (const uint8_t *)p.y10.data(), (const uint8_t *)p.u10.data(),
					(const uint8_t *)p.v10.data(), (size_t)w * 2, (size_t)cw * 2 }, w, h, bt709, full);
			const int p010 = max_difference(as_p010(p), w, h, bt709, full);
			if (nv > TOLERANCE || i420 > TOLERANCE || p10 > TOLERANCE || p010 > TOLERANCE) {
				test::fail(__FILE__, __LINE__, "w=" + std::to_string(w) + " matrix=" + std::to_string(m) +
						": max difference nv12 " + std::to_string(nv) + ", i420 " + std::to_string(i420) + ", p10 " +
						std::to_string(p10) + ", p010 " + std::to_string(p010));
			}
		}
	}
}

// P010 reads the high byte of each word and ignores the low one.
TEST(nv12_p010_matches_8bit) {
	const int w = 48, h = 4;
	const Picture p = random_picture(w, h, 11);
	std::vector<uint8_t> a((size_t)w * h * 4), b((size_t)w * h * 4);
	nv12::convert_rows(as_nv12(p), w, 0, h, true, false, a.data());
	nv12::convert_rows(as_p010(p), w, 0, h, true, false, b.data());
	CHECK(a == b);
}

// 10-bit in the low bits of 16-bit NV12 words converts exactly like planar
// 10-bit, at full size and halved.
TEST(nv12_p010_low_bits_matches_planar) {
	const int w = 64, h = 4;
	const Picture p = random_picture(w, h, 23);
	const Lsb10 l = as_lsb10(p);
	std::vector<uint8_t> a((size_t)w * h * 4), b((size_t)w * h * 4);
	nv12::convert_rows(as_p10(p), w, 0, h, true, false, a.data());
	nv12::convert_rows(l.src, w, 0, h, true, false, b.data());
	CHECK(a == b);
	std::vector<uint8_t> ha((size_t)(w / 2) * (h / 2) * 4), hb((size_t)(w / 2) * (h / 2) * 4);
	nv12::convert_rows_half(as_p10(p), w, 0, h, false, true, ha.data());
	nv12::convert_rows_half(l.src, w, 0, h, false, true, hb.data());
	CHECK(ha == hb);
}

TEST(nv12_half_simd_matches_reference) {
	// Widths: SIMD only (multiples of 32), scalar tail, odd output width.
	for (int w : { 32, 64, 66, 100, 158, 320 }) {
		const int h = 8;
		const Picture p = random_picture(w, h, (unsigned)w + 1000);
		for (int m = 0; m < 4; m++) {
			const bool bt709 = m & 1, full = m & 2;
			const int nv = max_half_difference(as_nv12(p), w, h, bt709, full);
			const int i420 = max_half_difference(as_i420(p), w, h, bt709, full);
			const int p10 = max_half_difference(as_p10(p), w, h, bt709, full);
			const int p010 = max_half_difference(as_p010(p), w, h, bt709, full);
			if (nv > TOLERANCE || i420 > TOLERANCE || p10 > TOLERANCE || p010 > TOLERANCE) {
				test::fail(__FILE__, __LINE__, "half w=" + std::to_string(w) + " matrix=" + std::to_string(m) +
						": max difference nv12 " + std::to_string(nv) + ", i420 " + std::to_string(i420) + ", p10 " +
						std::to_string(p10) + ", p010 " + std::to_string(p010));
			}
		}
	}
}

// Halving a picture: each output pixel is the mean of its 2x2 luma block with
// the chroma of that block, so a flat picture converts exactly as at full
// size, and a 2x2 checkerboard of Y 100 / 200 becomes Y 150. Padded rows are
// left alone.
TEST(nv12_half_pixels) {
	const int w = 64, h = 4, out_w = 40;
	std::vector<uint8_t> y((size_t)w * h, 0), u((size_t)(w / 2) * (h / 2), 90), v(u.size(), 170);
	for (int row = 0; row < h; row++) {
		for (int col = 0; col < w; col++) y[(size_t)row * w + col] = ((row + col) & 1) ? 200 : 100;
	}
	const nv12::I420 src{ y.data(), u.data(), v.data(), (size_t)w, (size_t)w / 2 };
	std::vector<uint8_t> half((size_t)out_w * (h / 2) * 4, 0xAB);
	nv12::convert_rows_half(src, w, 0, h, true, false, half.data(), out_w);
	// Reference: a 1x1 picture of Y 150 with the same chroma.
	const uint8_t y1[16] = { 150, 150, 150, 150, 150, 150, 150, 150, 150, 150, 150, 150, 150, 150, 150, 150 };
	const uint8_t u1[8] = { 90, 90, 90, 90, 90, 90, 90, 90 }, v1[8] = { 170, 170, 170, 170, 170, 170, 170, 170 };
	std::vector<uint8_t> ref(16 * 2 * 4);
	nv12::convert_rows(nv12::I420{ y1, u1, v1, 16, 8 }, 16, 0, 2, true, false, ref.data());
	for (int row = 0; row < h / 2; row++) {
		for (int col = 0; col < w / 2; col++) {
			for (int ch = 0; ch < 4; ch++) CHECK_NEAR(half[((size_t)row * out_w + col) * 4 + ch], ref[ch], 1);
		}
		CHECK_EQ((int)half[((size_t)row * out_w + w / 2) * 4], 0xAB);
	}
}

TEST(nv12_known_colours) {
	// Limited range: Y 16 = black, Y 235 = white; neutral chroma = grey.
	const int w = 16, h = 2;
	for (const auto &c : { std::make_pair(16, 0), std::make_pair(235, 255), std::make_pair(126, 128) }) {
		std::vector<uint8_t> y(w * h + 16, (uint8_t)c.first), uv(w * 2 + 16, 128), out(w * h * 4);
		nv12::convert_rows(nv12::Nv12{ y.data(), uv.data(), (size_t)w, (size_t)w }, w, 0, h, true, false, out.data());
		for (int ch = 0; ch < 3; ch++) CHECK_NEAR(out[ch], c.second, 2);
		CHECK_EQ((int)out[3], 255);
	}
}

TEST(nv12_padded_rows) {
	// Rows written `out_w` pixels apart (video frames padded for upload) hold
	// the same pixels as a tightly packed conversion, and the padding is untouched.
	const int w = 34, h = 4, out_w = 64;
	const Picture p = random_picture(w, h, 7);
	const nv12::I420 src{ p.y.data(), p.u.data(), p.v.data(), (size_t)w, (size_t)(w + 1) / 2 };
	std::vector<uint8_t> packed((size_t)w * h * 4), padded((size_t)out_w * h * 4, 0xAB);
	nv12::convert_rows(src, w, 0, h, true, false, packed.data());
	nv12::convert_rows(src, w, 0, h, true, false, padded.data(), out_w);
	for (int y = 0; y < h; y++) {
		CHECK(memcmp(packed.data() + (size_t)y * w * 4, padded.data() + (size_t)y * out_w * 4, (size_t)w * 4) == 0);
		CHECK_EQ((int)padded[((size_t)y * out_w + w) * 4], 0xAB);
	}
}
