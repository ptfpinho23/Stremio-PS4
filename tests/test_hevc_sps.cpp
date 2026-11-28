// The HEVC SPS reader against an SPS from an x265 encode (3840x2160, 10-bit,
// DPB 5, checked with an independent parser), as Annex B and as hvcC.
#include "../src/video/hevc_sps.h"
#include "test.h"

#include <cstring>
#include <vector>

namespace {

// x265 (bframes 4, b-pyramid) SPS, NAL header included.
const uint8_t SPS[] = { 0x42, 0x01, 0x01, 0x02, 0x20, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03,
	0x00, 0x96, 0xa0, 0x01, 0xe0, 0x20, 0x02, 0x1c, 0x4d, 0x96, 0x56, 0x64, 0xa4, 0xc2, 0xf0, 0x16, 0x80, 0x80, 0x00,
	0x00, 0x03, 0x00, 0x80, 0x00, 0x00, 0x0c, 0x04, 0x00, 0x00, 0x00, 0x01 };

std::vector<uint8_t> annex_b() {
	std::vector<uint8_t> v = { 0, 0, 0, 1, 0x40, 0x01, 0x0c, 0x01, 0xff, 0xff }; // a VPS stub first
	v.insert(v.end(), { 0, 0, 0, 1 });
	v.insert(v.end(), SPS, SPS + sizeof(SPS));
	v.insert(v.end(), { 0, 0, 1, 0x44, 0x01, 0xc0 }); // a PPS stub after
	return v;
}

std::vector<uint8_t> hvcc() {
	std::vector<uint8_t> v(22, 0);
	v[0] = 1;
	v.push_back(2); // numOfArrays
	v.insert(v.end(), { 0xA0, 0, 1, 0, 6, 0x40, 0x01, 0x0c, 0x01, 0xff, 0xff }); // VPS array
	v.insert(v.end(), { 0xA1, 0, 1 });
	v.push_back((uint8_t)(sizeof(SPS) >> 8));
	v.push_back((uint8_t)sizeof(SPS));
	v.insert(v.end(), SPS, SPS + sizeof(SPS));
	return v;
}

void check(const hevc::SpsInfo &s) {
	CHECK_EQ(s.max_dec_pic_buffering, 5);
	CHECK_EQ(s.max_num_reorder, 2);
	CHECK_EQ(s.width, 3840);
	CHECK_EQ(s.height, 2160);
	CHECK_EQ(s.bit_depth_luma, 10);
	CHECK_EQ(s.bit_depth_chroma, 10);
	CHECK_EQ(s.sub_layers, 1);
}

} // namespace

TEST(hevc_sps_annex_b) {
	const std::vector<uint8_t> v = annex_b();
	hevc::SpsInfo s;
	CHECK(hevc::parse_extradata(v.data(), v.size(), s));
	check(s);
}

TEST(hevc_sps_hvcc) {
	const std::vector<uint8_t> v = hvcc();
	hevc::SpsInfo s;
	CHECK(hevc::parse_extradata(v.data(), v.size(), s));
	check(s);
}

TEST(hevc_sps_rejects_garbage) {
	hevc::SpsInfo s;
	const uint8_t none[] = { 1, 2, 3, 4, 5, 6 };
	CHECK(!hevc::parse_extradata(none, sizeof(none), s));
	CHECK(!hevc::parse_extradata(nullptr, 0, s));
	// A truncated SPS must not read past its end.
	std::vector<uint8_t> v = { 0, 0, 1 };
	v.insert(v.end(), SPS, SPS + 12);
	CHECK(!hevc::parse_extradata(v.data(), v.size(), s));
}
