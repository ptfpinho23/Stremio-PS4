// PS4 hardware video decoding for the FFmpeg player: the console's H.264 /
// HEVC decoder (libSceVideodec2) fed with the access units FFmpeg demuxes, so
// MKV, subtitles, audio tracks and torrents work as with software decoding.
// Output pictures are NV12 (or 16-bit NV12 for 10-bit video) in frame buffers
// this class owns; the player converts them to RGBA like any other frame.
//
// Everything here can fail (the library is undocumented; see vdec2_api.h):
// open() returns null with a reason, decode() returns false on a fatal
// error, and the player then falls back to software decoding.
#pragma once

#if defined(STREMIO_PS4)

#include "../platform/threads.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <vector>

struct AVCodecParameters;
struct AVPacket;
struct AVBSFContext;

#include <deque>

// A decoded picture in one of the decoder's frame buffers. It stays valid
// until release_buffer(buffer) is called (from any thread), which the player
// does once the picture is converted.
struct HwPicture {
	void *buffer = nullptr;
	uint64_t ticket = 0; // for release_buffer: the hand-out this picture belongs to
	const uint8_t *y = nullptr, *uv = nullptr;
	size_t pitch_bytes = 0;    // of both planes
	int width = 0, height = 0; // visible picture (even)
	bool sixteen_bit = false;  // 16-bit words instead of NV12 bytes
	int sample_shift = 8;      // 16-bit: word >> this = the 8-bit value (2: 10 bits in the low bits)
	int64_t pts = 0;           // in the stream's time base
	bool has_pts = false;
};

class Vdec2Decoder {
public:
	using Output = std::function<void(const HwPicture &)>;

	// Opens the decoder for a stream; null with `why` set when it can't
	// (unsupported codec or size, library missing, the console refused...).
	// `time_base_num/den`: the stream's time base, for the bitstream filter.
	static std::unique_ptr<Vdec2Decoder> open(const AVCodecParameters &par, int time_base_num, int time_base_den,
			std::string &why);
	~Vdec2Decoder();

	// Decodes one demuxed packet (MP4/MKV length-prefixed or Annex B); the
	// pictures that come out (0 or more, roughly display order: sort them)
	// go to `out` during the call. False = fatal error: stop using the
	// decoder (after releasing every picture handed out).
	bool decode(const AVPacket *pkt, const Output &out);
	// Gives a picture's frame buffer back. Any thread; a release from before
	// a reset() (which freed everything) is ignored thanks to the ticket.
	void release_buffer(void *buffer, uint64_t ticket);
	// End of stream: the pictures still inside the decoder.
	bool flush(const Output &out);
	// After a seek: drops everything inside the decoder.
	void reset();

	// "HEVC 2160p · hardware".
	const std::string &status() const { return status_; }
	int pictures() const { return pictures_; }
	// Pictures come out in decoding order: this many may precede an earlier
	// one, so the player holds that many back and sorts them by time.
	int reorder() const { return reorder_; }

	// A block of direct memory: one virtual range, made of one or more
	// physical pieces (the budget left after Piglet is small and fragmented).
	struct Buffer {
		void *addr = nullptr;
		size_t size = 0;
		std::vector<std::pair<int64_t, size_t>> pieces; // physical address, size
		bool reserved = false; // addr came from sceKernelReserveVirtualRange
		bool heap = false;     // malloc, not direct memory
		bool busy = false;     // frame buffers: held by the decoder
		uint64_t last_used = 0; // frame buffers: handed out least recently first
	};

private:
	Vdec2Decoder() = default;
	bool create(const AVCodecParameters &par, std::string &why);
	Buffer *free_buffer();
	Buffer *wait_free_buffer();
	bool handle_output(const struct SceVideodec2OutputInfo &info, const Output &out);
	bool decode_au(const uint8_t *data, size_t size, int64_t pts, int64_t dts, const Output &out);
	void keep_au(AVPacket *&pkt);
	void drop_aus();
	void release_all();
	void destroy();

	void *decoder_ = nullptr;
	bool hevc_ = false;
	int width_ = 0, height_ = 0; // visible size, from the container
	int time_base_num_ = 1, time_base_den_ = 1;
	uint64_t output_info_size_ = 0; // SceVideodec2OutputInfo::thisSize the library accepts
	Buffer cpu_, gpu_, cpu_gpu_;
	std::vector<Buffer> pool_; // frame buffers; `busy` flags under pool_mutex_
	threads::Mutex pool_mutex_;
	size_t frame_buffer_size_ = 0, frame_buffer_align_ = 0;
	size_t pool_limit_ = 0;
	AVBSFContext *bsf_ = nullptr;
	// With a pipeline deeper than 1 the decoder reads an access unit after
	// the call returns (freeing it then crashed the console): the last ones
	// stay alive here.
	std::deque<AVPacket *> aus_;
	size_t keep_aus_ = 8;
	std::multiset<int64_t> pending_pts_; // of access units submitted and not yet output
	int consecutive_errors_ = 0, since_output_ = 0, submitted_ = 0, reorder_ = 2, sample_shift_ = 0;
	uint64_t hand_outs_ = 0;
	int pictures_ = 0, error_frames_ = 0;
	bool logged_first_ = false;
	std::string status_;
};

#endif
