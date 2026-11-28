// Reads what the PS4's decoder needs to be told about an HEVC stream from
// its sequence parameter set: the DPB size (sps_max_dec_pic_buffering), the
// bit depth and the coded size. The decoder's memory grows with the DPB it's
// configured for (tens of MB per 4K frame), and the budget on the console is
// small, so it's configured with the stream's own number instead of the
// level's maximum. Takes FFmpeg's extradata as hvcC (MP4/MKV) or Annex B.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace hevc {

struct SpsInfo {
	int max_dec_pic_buffering = 0; // frames, 0 = unknown
	int max_num_reorder = 0;
	int bit_depth_luma = 8, bit_depth_chroma = 8;
	int width = 0, height = 0; // coded size
	int sub_layers = 1;
};

namespace detail {

// NAL payload without emulation prevention bytes (00 00 03 -> 00 00).
inline std::vector<uint8_t> unescape(const uint8_t *p, size_t n) {
	std::vector<uint8_t> out;
	out.reserve(n);
	int zeros = 0;
	for (size_t i = 0; i < n; i++) {
		if (zeros >= 2 && p[i] == 3) {
			zeros = 0;
			continue;
		}
		out.push_back(p[i]);
		zeros = p[i] == 0 ? zeros + 1 : 0;
	}
	return out;
}

class BitReader {
public:
	BitReader(const uint8_t *data, size_t size) : data_(data), bits_(size * 8) {}
	bool ok() const { return !overrun_; }
	uint32_t u(int n) {
		uint32_t v = 0;
		for (int i = 0; i < n; i++) {
			if (pos_ >= bits_) {
				overrun_ = true;
				return 0;
			}
			v = (v << 1) | ((data_[pos_ >> 3] >> (7 - (pos_ & 7))) & 1);
			pos_++;
		}
		return v;
	}
	// Exp-Golomb, ue(v); capped so a broken stream can't run away.
	uint32_t ue() {
		int zeros = 0;
		while (u(1) == 0 && !overrun_) {
			if (++zeros > 31) {
				overrun_ = true;
				return 0;
			}
		}
		if (overrun_) return 0;
		return ((1u << zeros) - 1) + u(zeros);
	}

private:
	const uint8_t *data_;
	size_t bits_, pos_ = 0;
	bool overrun_ = false;
};

// profile_tier_level(1, max_sub_layers_minus1), skipped.
inline void skip_profile_tier_level(BitReader &r, int max_sub_layers_minus1) {
	r.u(2); // general_profile_space
	r.u(1); // tier
	r.u(5); // profile_idc
	r.u(32); // compatibility flags
	r.u(16); // progressive, interlaced, non-packed, frame-only + reserved (48 bits in all)
	r.u(32);
	r.u(8); // general_level_idc
	bool profile_present[8] = {}, level_present[8] = {};
	for (int i = 0; i < max_sub_layers_minus1; i++) {
		profile_present[i] = r.u(1);
		level_present[i] = r.u(1);
	}
	if (max_sub_layers_minus1 > 0) {
		for (int i = max_sub_layers_minus1; i < 8; i++) r.u(2);
	}
	for (int i = 0; i < max_sub_layers_minus1; i++) {
		if (profile_present[i]) {
			r.u(2);
			r.u(1);
			r.u(5);
			r.u(32);
			r.u(16);
			r.u(32);
		}
		if (level_present[i]) r.u(8);
	}
}

// Parses one SPS NAL unit (including its 2-byte header).
inline bool parse_sps_nal(const uint8_t *nal, size_t size, SpsInfo &out) {
	if (size < 4 || ((nal[0] >> 1) & 0x3F) != 33) return false;
	const std::vector<uint8_t> rbsp = unescape(nal + 2, size - 2);
	BitReader r(rbsp.data(), rbsp.size());
	r.u(4); // sps_video_parameter_set_id
	const int max_sub_layers_minus1 = (int)r.u(3);
	r.u(1); // temporal_id_nesting
	if (max_sub_layers_minus1 > 6) return false;
	skip_profile_tier_level(r, max_sub_layers_minus1);
	r.ue(); // sps_seq_parameter_set_id
	const uint32_t chroma_format_idc = r.ue();
	if (chroma_format_idc == 3) r.u(1); // separate_colour_plane_flag
	SpsInfo info;
	info.sub_layers = max_sub_layers_minus1 + 1;
	info.width = (int)r.ue();
	info.height = (int)r.ue();
	if (r.u(1)) { // conformance_window_flag
		r.ue();
		r.ue();
		r.ue();
		r.ue();
	}
	info.bit_depth_luma = (int)r.ue() + 8;
	info.bit_depth_chroma = (int)r.ue() + 8;
	r.ue(); // log2_max_pic_order_cnt_lsb_minus4
	const bool ordering_info_for_all = r.u(1);
	// The highest sub-layer's values are the stream's.
	for (int i = ordering_info_for_all ? 0 : max_sub_layers_minus1; i <= max_sub_layers_minus1; i++) {
		info.max_dec_pic_buffering = (int)r.ue() + 1;
		info.max_num_reorder = (int)r.ue();
		r.ue(); // sps_max_latency_increase_plus1
	}
	if (!r.ok() || info.max_dec_pic_buffering < 1 || info.max_dec_pic_buffering > 16 || info.width <= 0 || info.height <= 0 ||
			info.bit_depth_luma > 16) {
		return false;
	}
	out = info;
	return true;
}

} // namespace detail

// Finds the SPS in codec extradata, hvcC (MP4 / MKV CodecPrivate) or Annex B
// (start codes), and parses it. False when there is none or it's malformed.
inline bool parse_extradata(const uint8_t *data, size_t size, SpsInfo &out) {
	if (!data || size < 4) return false;
	const bool annex_b = (data[0] == 0 && data[1] == 0 && data[2] == 1) || (data[0] == 0 && data[1] == 0 && data[2] == 0 && data[3] == 1);
	if (!annex_b && data[0] == 1 && size > 23) {
		// hvcC: 22 header bytes, numOfArrays, then arrays of NAL units.
		size_t p = 22;
		const int arrays = data[p++];
		for (int a = 0; a < arrays && p + 3 <= size; a++) {
			const int type = data[p] & 0x3F;
			const int count = (data[p + 1] << 8) | data[p + 2];
			p += 3;
			for (int n = 0; n < count && p + 2 <= size; n++) {
				const size_t len = (size_t)((data[p] << 8) | data[p + 1]);
				p += 2;
				if (p + len > size) return false;
				if (type == 33 && detail::parse_sps_nal(data + p, len, out)) return true;
				p += len;
			}
		}
		return false;
	}
	// Annex B: each NAL unit after a start code.
	size_t i = 0;
	while (i + 3 <= size) {
		if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
			const size_t start = i + 3;
			size_t end = start;
			while (end + 3 <= size && !(data[end] == 0 && data[end + 1] == 0 && (data[end + 2] == 1 || (data[end + 2] == 0 && end + 3 < size && data[end + 3] == 1)))) end++;
			if (end + 3 > size) end = size;
			size_t len = end - start;
			while (len > 0 && data[start + len - 1] == 0) len--; // trailing zeros of the next start code
			if (len >= 2 && ((data[start] >> 1) & 0x3F) == 33 && detail::parse_sps_nal(data + start, len, out)) return true;
			i = end;
		} else {
			i++;
		}
	}
	return false;
}

} // namespace hevc
