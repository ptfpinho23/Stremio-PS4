// FFmpeg video backend (desktop, and the default on PS4): demuxing and
// decoding on a thread, the audio output queue as the master clock, RGBA
// frames uploaded on the main thread. Plays what AvPlayer can't (MKV, HEVC,
// 10-bit, E-AC3...): pPlay showed the PS4's CPU keeps up with 1080p HEVC
// 10-bit.
//
// Video above 1080p is beyond the PS4's CPU, so on PS4 the video is handed to
// the console's own H.264 / HEVC decoder (vdec2.cpp) when Settings allow it
// (by default for video above 1080p), with software as the fallback. Its
// pictures come out in decoding order and are sorted by time here. Frames
// wider than 2560 pixels are halved while converting to RGBA (the screen is
// 1080p); software-decoded frames are converted on a thread of their own so
// the decode thread spends all its time decoding, and when software decoding
// still can't keep up, non-reference frames are dropped at the decoder so
// the audio keeps flowing.
//
// When the network can't keep up (the audio queue runs dry while the demuxer
// waits for bytes), the player stops the clock and shows "Buffering" until a
// few seconds of the stream are downloaded again, rather than showing the odd
// frame as bytes trickle in. Playback also starts that way.
//
// Network input goes through a ByteSource (RangeReader over our HTTP stack:
// curl / libSceHttp, or TorrentStream for magnet links) as a custom
// AVIOContext, the same on both platforms; FFmpeg's own network code isn't
// built for PS4.
#include "video_player.h"

#include "nv12.h"
#include "vdec2.h"

#include "../core/languages.h"
#include "../net/byte_source.h"
#include "../net/urls.h"
#include "../platform/platform.h"
#include "../platform/threads.h"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <deque>

#if defined(STREMIO_PS4)
#include <orbis/AudioOut.h>
#include <orbis/Sysmodule.h>
#else
#include <SDL2/SDL.h>
#endif

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace {

// Wider frames are halved by the SSE2 converter (2160p -> 1080p), or scaled
// by swscale (slow) in pixel formats it doesn't know. 2560 keeps common wide
// releases (e.g. 2160x1080) on the full-size path.
const int MAX_WIDTH = 2560;
const int TEXTURE_ALIGN = 32; // frame rows are padded to this many pixels (see the converter)
const size_t MAX_FRAMES = 6;
const double MAX_QUEUED_AUDIO = 1.0; // seconds
const int RATE = 48000, CHANNELS = 2;
const size_t THREAD_STACK = 1024 * 1024;
const int AVIO_BUFFER = 256 * 1024;
// Buffering: entered once the demuxer has waited this long for the network
// with nothing left to play; left with a few seconds of the stream downloaded
// ahead: few when the connection is clearly faster than the video, more when
// it's close, and as much as is sensible when it's slower (playback will stop
// again, so each run should at least be long). Bounded in bytes, since the
// bitrate is the file's average.
const double STALL_AFTER = 0.25; // seconds
const double BUFFER_SECONDS_FAST = 1.5, BUFFER_SECONDS = 4.0, BUFFER_SECONDS_SLOW = 8.0;
const uint64_t BUFFER_MIN = 1024 * 1024, BUFFER_MAX = 16 * 1024 * 1024; // bytes
// Containers that describe their streams in a header need little probing;
// FFmpeg's default reads 5 MB before playback starts.
const int64_t PROBE_BYTES = 2 * 1024 * 1024;

std::string megabits(double bytes_per_second) {
	char buf[32];
	snprintf(buf, sizeof(buf), "%.1f Mbit/s", bytes_per_second * 8 / 1e6);
	return buf;
}

std::string av_error(int err) {
	char buf[AV_ERROR_MAX_STRING_SIZE] = {};
	av_strerror(err, buf, sizeof(buf));
	return buf;
}

// "English · 5.1 E-AC3", "Commentary (English)"... for a stream.
std::string track_label(const AVStream *st, int ordinal) {
	const AVDictionaryEntry *lang = av_dict_get(st->metadata, "language", nullptr, 0);
	const AVDictionaryEntry *title = av_dict_get(st->metadata, "title", nullptr, 0);
	std::string name = lang && lang->value[0] ? language_name(lang->value) : "";
	if (name == "Unknown") name.clear();
	std::string label = name;
	if (title && title->value[0] && name.find(title->value) == std::string::npos) {
		label = label.empty() ? title->value : label + " \xC2\xB7 " + title->value;
	}
	const AVCodecParameters *par = st->codecpar;
	std::string details;
	if (par->codec_type == AVMEDIA_TYPE_AUDIO) {
		const int ch = par->ch_layout.nb_channels;
		details = ch == 6 ? "5.1" : ch == 8 ? "7.1" : ch == 2 ? "Stereo" : ch == 1 ? "Mono" : std::to_string(ch) + " ch";
		std::string codec = avcodec_get_name(par->codec_id);
		for (char &c : codec) c = (char)toupper((unsigned char)c);
		if (codec == "EAC3") codec = "E-AC3";
		details += " " + codec;
	} else if (par->codec_id == AV_CODEC_ID_HDMV_PGS_SUBTITLE || par->codec_id == AV_CODEC_ID_DVD_SUBTITLE) {
		details = "image";
	}
	if (st->disposition & AV_DISPOSITION_FORCED) details += details.empty() ? "forced" : ", forced";
	if (st->disposition & AV_DISPOSITION_HEARING_IMPAIRED) details += details.empty() ? "SDH" : ", SDH";
	if (label.empty()) label = "Track " + std::to_string(ordinal);
	return details.empty() ? label : label + " \xC2\xB7 " + details;
}

// The text of an ASS event ("ReadOrder,Layer,Style,Name,MarginL,MarginR,
// MarginV,Effect,Text") without override tags; \N = new line.
std::string ass_text(const char *ass) {
	if (!ass) return "";
	const char *p = ass;
	for (int commas = 0; *p && commas < 8; p++) {
		if (*p == ',') commas++;
	}
	std::string out;
	for (; *p; p++) {
		if (*p == '{') {
			while (*p && *p != '}') p++;
			if (!*p) break;
		} else if (*p == '\\' && (p[1] == 'N' || p[1] == 'n')) {
			out += '\n';
			p++;
		} else if (*p == '\\' && p[1] == 'h') {
			out += ' ';
			p++;
		} else {
			out += *p;
		}
	}
	while (!out.empty() && (out.back() == '\n' || out.back() == ' ' || out.back() == '\r')) out.pop_back();
	return out;
}

// --- Audio output: 48 kHz s16 stereo, queued -------------------------------------

#if defined(STREMIO_PS4)

// sceAudioOut on its own thread: sceAudioOutOutput blocks until the previous
// grain has played, which paces it.
class AudioOut {
public:
	bool open() {
		static bool initialised = false;
		if (!initialised) {
			initialised = true;
			sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_AUDIOOUT);
			const int rc = sceAudioOutInit();
			platform::log("ffmpeg: sceAudioOutInit -> 0x%08X", rc);
		}
		port_ = sceAudioOutOpen(ORBIS_USER_SERVICE_USER_ID_SYSTEM, ORBIS_AUDIO_OUT_PORT_TYPE_MAIN, 0, GRAIN, RATE,
				ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO);
		platform::log("ffmpeg: audio port %d", port_);
		if (port_ < 0) return false;
		stop_ = false;
		running_ = true;
		threads::start(entry, this, 256 * 1024, "stremio_audio_out");
		return true;
	}

	void close() {
		stop_ = true;
		while (running_) usleep(1000);
		if (port_ >= 0) sceAudioOutClose(port_);
		port_ = -1;
		clear();
	}

	void write(const int16_t *samples, int frames) {
		threads::Lock lock(mutex_);
		ring_.insert(ring_.end(), samples, samples + (size_t)frames * CHANNELS);
	}

	double queued() {
		threads::Lock lock(mutex_);
		return (ring_.size() / CHANNELS + in_flight_) / (double)RATE;
	}

	void set_paused(bool paused) { paused_ = paused; }

	void clear() {
		threads::Lock lock(mutex_);
		ring_.clear();
	}

private:
	static const int GRAIN = 1024;

	static void *entry(void *self) {
		static_cast<AudioOut *>(self)->loop();
		return nullptr;
	}

	void loop() {
		std::vector<int16_t> grain(GRAIN * CHANNELS);
		while (!stop_) {
			bool have = false;
			{
				threads::Lock lock(mutex_);
				if (!paused_ && ring_.size() >= grain.size()) {
					std::copy(ring_.begin(), ring_.begin() + grain.size(), grain.begin());
					ring_.erase(ring_.begin(), ring_.begin() + grain.size());
					in_flight_ = GRAIN;
					have = true;
				}
			}
			if (!have) {
				usleep(4000);
				continue;
			}
			sceAudioOutOutput(port_, grain.data());
			threads::Lock lock(mutex_);
			in_flight_ = 0;
		}
		running_ = false;
	}

	int port_ = -1;
	threads::Mutex mutex_;
	std::deque<int16_t> ring_;
	int in_flight_ = 0;
	std::atomic<bool> paused_{ true }, stop_{ false }, running_{ false };
};

#else

class AudioOut {
public:
	bool open() {
		if (!SDL_WasInit(SDL_INIT_AUDIO)) SDL_InitSubSystem(SDL_INIT_AUDIO);
		SDL_AudioSpec want = {}, have = {};
		want.freq = RATE;
		want.format = AUDIO_S16SYS;
		want.channels = CHANNELS;
		want.samples = 1024;
		dev_ = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
		return dev_ != 0;
	}
	void close() {
		if (dev_) SDL_CloseAudioDevice(dev_);
		dev_ = 0;
	}
	void write(const int16_t *samples, int frames) { SDL_QueueAudio(dev_, samples, (Uint32)(frames * CHANNELS * 2)); }
	double queued() { return SDL_GetQueuedAudioSize(dev_) / (double)(RATE * CHANNELS * 2); }
	void set_paused(bool paused) { SDL_PauseAudioDevice(dev_, paused ? 1 : 0); }
	void clear() { SDL_ClearQueuedAudio(dev_); }

private:
	SDL_AudioDeviceID dev_ = 0;
};

#endif

// --- Decoded pictures -------------------------------------------------------------------

// A decoded 4:2:0 picture from either decoder, before RGBA conversion.
struct Picture {
	enum Format { I420, NV12, P10, P010, OTHER } format = OTHER;
	const uint8_t *data[3] = { nullptr, nullptr, nullptr };
	size_t stride[3] = { 0, 0, 0 }; // bytes
	int width = 0, height = 0;      // visible, even
	bool bt709 = false, full = false;
	int shift = 8;                  // P010: word >> shift = 8-bit value
	double pts = -1;
	const AVFrame *avframe = nullptr; // for swscale when the format is OTHER
};

bool is_bt709(AVColorSpace space, int height) {
	// BT.2020 (HDR) gets the nearest matrix available; its PQ transfer isn't
	// tone-mapped yet.
	return space == AVCOL_SPC_BT709 || space == AVCOL_SPC_BT2020_NCL || space == AVCOL_SPC_BT2020_CL ||
			(space == AVCOL_SPC_UNSPECIFIED && height >= 720);
}

Picture picture_of(const AVFrame *f, double pts) {
	Picture p;
	p.avframe = f;
	p.pts = pts;
	p.width = f->width & ~1;
	p.height = f->height & ~1;
	switch (f->format) {
		case AV_PIX_FMT_YUV420P:
		case AV_PIX_FMT_YUVJ420P: p.format = Picture::I420; break;
		case AV_PIX_FMT_NV12: p.format = Picture::NV12; break;
		case AV_PIX_FMT_YUV420P10LE: p.format = Picture::P10; break;
		case AV_PIX_FMT_P010LE: p.format = Picture::P010; break;
		default: p.format = Picture::OTHER; break;
	}
	for (int i = 0; i < 3; i++) {
		p.data[i] = f->data[i];
		p.stride[i] = (size_t)std::max(0, f->linesize[i]);
	}
	p.bt709 = is_bt709(f->colorspace, f->height);
	p.full = f->color_range == AVCOL_RANGE_JPEG || f->format == AV_PIX_FMT_YUVJ420P;
	return p;
}

// Decides when the software decoder should drop frames: the time it spends
// per packet against the packets' duration, over windows of a second of
// video. Tier 1 drops non-reference frames (no visible damage, fewer frames
// shown). Dropping B-frames too was tried and corrupts the picture on
// x265 encodes (B-frames reference each other), so it stays at one tier. It
// steps back down once there is ample headroom, and never more often than
// every few seconds.
class DropControl {
public:
	explicit DropControl(int max_tier = 1) : max_tier_(max_tier) {}
	// True when the tier changed; `ratio` then holds the measured load.
	bool update(double busy, double media, double now, double &ratio) {
		busy_ += busy;
		media_ += media;
		if (media_ < 1.0) return false;
		ratio = busy_ / media_;
		busy_ = media_ = 0;
		int t = tier_;
		if (ratio > 1.0 && tier_ < max_tier_ && now - changed_ >= 1.0) t++;
		if (ratio < 0.45 && tier_ > 0 && now - changed_ >= 4.0) t--;
		if (t == tier_) return false;
		tier_ = t;
		changed_ = now;
		return true;
	}
	int tier() const { return tier_; }
	static AVDiscard skip_frame(int tier) { return tier <= 0 ? AVDISCARD_DEFAULT : AVDISCARD_NONREF; }

private:
	int max_tier_, tier_ = 0;
	double busy_ = 0, media_ = 0, changed_ = 0;
};

// --- Player ---------------------------------------------------------------------------

class FfmpegPlayer : public VideoPlayer {
public:
	~FfmpegPlayer() override { close(); }

	void open(const std::string &url, const std::vector<std::string> &headers, double start) override {
		close();
		state_ = OPENING;
		error_.clear();
		abort_ = false;
		eof_ = false;
		has_audio_ = false;
		has_video_ = false;
		duration_ = 0;
		audio_end_ = start;
		wall_pts_ = start;
		wall_running_ = false;
		want_playing_ = true;
		io_wait_since_ = 0;
		bitrate_ = 0;
		rebuffers_ = 0;
		stats_logged_ = platform::now();
		url_ = url;
		headers_ = headers;
		start_ = start;
		audio_ok_ = audio_.open();
		conv_stop_ = false;
		conv_running_ = true;
		if (!threads::start(convert_entry, this, THREAD_STACK, "stremio_convert")) {
			conv_running_ = false;
			state_ = FAILED;
			error_ = "Couldn't start the player";
			return;
		}
		running_ = true;
		if (!threads::start(decode_entry, this, THREAD_STACK, "stremio_decode")) {
			running_ = false;
			state_ = FAILED;
			error_ = "Couldn't start the player";
		}
		stats_time_ = platform::now();
	}

	void play() override {
		want_playing_ = true;
		if (state_ == PAUSED) {
			wall_running_ = true;
			wall_start_ = platform::now();
			if (audio_ok_) audio_.set_paused(false);
			state_ = PLAYING;
		}
	}

	void pause() override {
		want_playing_ = false;
		if (state_ == PLAYING || state_ == BUFFERING) {
			wall_pts_ = clock();
			wall_running_ = false;
			if (audio_ok_) audio_.set_paused(true);
			state_ = PAUSED;
		}
	}

	void seek(double seconds) override {
		if (state_ == IDLE || state_ == FAILED) return;
		double target = std::max(0.0, seconds);
		if (duration_ > 0) target = std::min(target, std::max(0.0, duration_.load() - 1.0));
		{
			threads::Lock lock(mutex_);
			recycle_all();
			generation_++;
			seek_target_ = target;
			seek_requested_ = true;
			eof_ = false;
			if (audio_ok_) audio_.clear();
			audio_end_ = target;
		}
		wall_pts_ = target;
		wall_start_ = platform::now();
		show_next_ = true;
	}

	void update() override {
		if (state_ == IDLE || state_ == FAILED || state_ == ENDED) return;
		if (failed_) {
			threads::Lock lock(mutex_);
			error_ = thread_error_;
			state_ = FAILED;
			return;
		}
		// Playback starts (and restarts) from BUFFERING: the clock runs once
		// there is something to play.
		if (state_ == OPENING && opened_) state_ = want_playing_ ? BUFFERING : PAUSED;
		update_buffering();
		// Present the newest frame that is due.
		bool have = false, ended = false;
		{
			threads::Lock lock(mutex_);
			const double now = clock();
			const bool show_first = show_next_ && !frames_.empty();
			while (frames_.size() >= 2 && frames_[1].pts <= now) {
				recycle(frames_.front());
				frames_.pop_front();
				dropped_late_++;
			}
			if (!frames_.empty() && (show_first || frames_.front().pts <= now + 0.01)) {
				recycle(shown_);
				shown_ = std::move(frames_.front());
				frames_.pop_front();
				show_next_ = false;
				have = true;
			}
			const bool audio_drained = !has_audio_ || audio_.queued() < 0.03;
			ended = state_ == PLAYING && eof_ && frames_.empty() && conv_pending_ == 0 && audio_drained;
		}
		if (have) upload(shown_);
		if (ended) state_ = ENDED;
		sample_stats();
	}

	// PLAYING <-> BUFFERING (main thread).
	void update_buffering() {
		if (state_ != PLAYING && state_ != BUFFERING) return;
		size_t frames;
		double audio_queued;
		{
			threads::Lock lock(mutex_);
			frames = frames_.size();
			audio_queued = audio_ok_ ? audio_.queued() : 0;
		}
		if (state_ == PLAYING) {
			const double waiting = io_wait_since_;
			const bool stalled = waiting > 0 && platform::now() - waiting > STALL_AFTER;
			// Out of pictures or out of sound: stop both together (the audio
			// queue is the longer one, and would play on over a frozen picture).
			const bool nothing_to_play = (has_video_ && frames == 0) || (has_audio_ && audio_queued < 0.05);
			if (stalled && nothing_to_play && !eof_) {
				wall_pts_ = clock();
				wall_running_ = false;
				if (audio_ok_) audio_.set_paused(true);
				state_ = BUFFERING;
				if (uploads_ > 0) rebuffers_++;
			}
			return;
		}
		// The decode thread fills its queues and then idles (see `full` in
		// its loop); the source goes on downloading ahead meanwhile.
		const bool queues_full = frames >= MAX_FRAMES || (has_audio_ && audio_queued >= MAX_QUEUED_AUDIO * 0.9);
		bool source_ready = true;
		{
			threads::Lock lock(mutex_);
			ByteSource::Progress p;
			if (reader_ && reader_->progress(p)) {
				const double need = bitrate_;
				const double seconds = p.rate <= 0 || need <= 0 ? BUFFER_SECONDS :
						p.rate >= need * 1.3 ? BUFFER_SECONDS_FAST : p.rate >= need ? BUFFER_SECONDS : BUFFER_SECONDS_SLOW;
				const uint64_t target = need > 0 ? std::min(BUFFER_MAX, std::max(BUFFER_MIN, (uint64_t)(need * seconds))) : BUFFER_MIN;
				source_ready = p.complete || p.buffered >= target;
			}
		}
		if (eof_ || (queues_full && source_ready)) {
			wall_running_ = true;
			wall_start_ = platform::now();
			if (audio_ok_) audio_.set_paused(false);
			state_ = PLAYING;
		}
	}

	Stats stats() const override {
		threads::Lock lock(stats_mutex_);
		return stats_;
	}

	State state() const override { return state_; }
	double position() const override { return std::max(0.0, clock()); }
	double duration() const override { return duration_; }
	std::string error() const override { return error_; }
	const Texture &frame() const override { return texture_; }
	std::string source_status() const override {
		threads::Lock lock(mutex_);
		if (!reader_) return std::string();
		const std::string status = reader_->status(); // torrents: peers and speed
		if (!status.empty()) return status;
		// HTTP: the download speed, against what the video needs when it's short.
		ByteSource::Progress p;
		if (!reader_->progress(p) || p.rate <= 0) return std::string();
		const double need = bitrate_;
		if (need > 0 && p.rate < need) {
			return "The connection is too slow for this video: " + megabits(p.rate) + " of the " + megabits(need) + " it needs";
		}
		return "Downloading at " + megabits(p.rate);
	}
	std::string decoder_status() const override {
		threads::Lock lock(mutex_);
		return decoder_status_;
	}

	std::vector<Track> audio_tracks() const override {
		threads::Lock lock(mutex_);
		return audio_tracks_;
	}
	int audio_track() const override { return audio_sel_; }
	void set_audio_track(int id) override {
		if (id == audio_sel_ || state_ == IDLE || state_ == FAILED) return;
		want_audio_ = id;
		seek(position()); // refill with the new audio from here
	}
	std::vector<Track> subtitle_tracks() const override {
		threads::Lock lock(mutex_);
		return sub_tracks_;
	}
	void set_subtitle_track(int id) override {
		if (id == sub_sel_ || state_ == IDLE || state_ == FAILED) return;
		want_sub_ = id;
		sub_sel_ = id;
		{
			threads::Lock lock(mutex_);
			cues_.clear();
		}
		// The packets around the current position were already read: read them
		// again so the new track's current line shows.
		if (id >= 0) seek(position());
	}

	bool current_subtitle(Subtitle &out) override {
		if (sub_sel_ < 0) return false;
		const double t = position();
		threads::Lock lock(mutex_);
		while (!cues_.empty() && cues_.front().end < t - 2) cues_.pop_front();
		const Cue *now = nullptr;
		for (const Cue &c : cues_) {
			if (c.start <= t && t < c.end) now = &c; // the latest one wins
		}
		if (!now) return false;
		if (now->rgba.empty()) {
			out.text = now->text;
			return !out.text.empty();
		}
		if (now->id != sub_texture_cue_) {
			if (sub_texture_.valid()) glDeleteTextures(1, &sub_texture_.id);
			sub_texture_ = make_texture(now->w, now->h, now->rgba.data());
			sub_texture_cue_ = now->id;
		}
		out.image = &sub_texture_;
		out.x = now->x;
		out.y = now->y;
		out.w = now->fw;
		out.h = now->fh;
		return true;
	}

private:
	struct Cue {
		uint32_t id = 0;
		double start = 0, end = INFINITY; // INFINITY: until the next image cue
		std::string text;
		std::vector<uint8_t> rgba; // image cues
		int w = 0, h = 0;
		float x = 0, y = 0, fw = 0, fh = 0; // fractions of the video frame
	};

	struct Frame {
		double pts = 0;
		int width = 0, height = 0; // of the buffer (and texture): width padded to TEXTURE_ALIGN
		int shown_width = 0;       // of the picture
		std::vector<uint8_t> rgba;
	};

	double clock() const {
		if (has_audio_) return audio_end_ - const_cast<AudioOut &>(audio_).queued();
		return wall_running_ ? wall_pts_ + (platform::now() - wall_start_) : wall_pts_.load();
	}

	// Frame buffers are reused: a 1080p frame is 8 MB. Call with mutex_ held.
	void recycle(Frame &f) {
		if (f.rgba.capacity() > 0 && pool_.size() < MAX_FRAMES + 2) pool_.push_back(std::move(f.rgba));
		f.rgba = std::vector<uint8_t>();
	}
	void recycle_all() {
		for (Frame &f : frames_) recycle(f);
		frames_.clear();
	}

	void upload(const Frame &f) {
		const double t0 = platform::now();
		if (uploads_ == 0) platform::log("ffmpeg: first frame: %dx%d texture (%d shown)", f.width, f.height, f.shown_width);
		if (texture_.valid() && texture_.width == f.width && texture_.height == f.height) {
			glBindTexture(GL_TEXTURE_2D, texture_.id);
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, f.width, f.height, GL_RGBA, GL_UNSIGNED_BYTE, f.rgba.data());
		} else {
			if (texture_.valid()) glDeleteTextures(1, &texture_.id);
			texture_ = make_texture(f.width, f.height, f.rgba.data());
		}
		texture_.shown_width = f.shown_width;
		upload_time_ += platform::now() - t0;
		uploads_++;
	}

	void close() {
		abort_ = true;
		{
			threads::Lock lock(mutex_);
			if (reader_) reader_->abort();
		}
		{
			threads::Lock lock(conv_mutex_);
			conv_space_.notify_all(); // a decode thread waiting for queue space
		}
		while (running_) usleep(2000);
		{
			threads::Lock lock(conv_mutex_);
			conv_stop_ = true;
			conv_wake_.notify_all();
		}
		while (conv_running_) usleep(2000);
		if (audio_ok_) audio_.close();
		audio_ok_ = false;
		{
			threads::Lock lock(mutex_);
			recycle_all();
			recycle(shown_);
			pool_.clear();
		}
		if (texture_.valid()) {
			glDeleteTextures(1, &texture_.id);
			texture_ = Texture();
		}
		if (sub_texture_.valid()) {
			glDeleteTextures(1, &sub_texture_.id);
			sub_texture_ = Texture();
		}
		sub_texture_cue_ = 0;
		{
			threads::Lock lock(mutex_);
			cues_.clear();
			audio_tracks_.clear();
			sub_tracks_.clear();
		}
		audio_sel_ = -1;
		sub_sel_ = -1;
		want_audio_ = -2;
		want_sub_ = -2;
		{
			threads::Lock lock(mutex_);
			decoder_status_.clear();
		}
		{
			threads::Lock lock(stats_mutex_);
			stats_ = Stats();
			acc_ = StatAcc();
		}
		dropped_late_ = 0;
		io_wait_since_ = 0;
		reorder_late_ = 0;
		reorder_last_ = -1;
		opened_ = false;
		failed_ = false;
		state_ = IDLE;
	}

	// --- Frames into the queue ----------------------------------------------------------

	void queue_frame(Frame &f, uint32_t gen) {
		threads::Lock lock(mutex_);
		if (gen == generation_) {
			frames_.push_back(std::move(f));
		} else {
			recycle(f);
		}
	}

	// Decoded pictures are converted on their own thread: the decode thread
	// hands them over (a reference to a software frame, or a picture in one
	// of the console decoder's buffers) and only waits when two are queued.
	// The console decoder's pictures also get sorted into display order
	// there (`reorder_`), since it outputs some of them early.
	struct ConvItem {
		AVFrame *frame = nullptr; // software frame, or
		Picture picture;          // a picture in the console decoder's buffer...
		void *hw_buffer = nullptr;
		uint64_t hw_ticket = 0;
		uint32_t gen = 0;
		bool flush = false; // ...or a marker: release every reordered frame (end of stream)
	};
	static const size_t CONV_QUEUE = 2;

	// False when the player is closing (the item wasn't taken).
	bool enqueue_item(ConvItem &item) {
		threads::Lock lock(conv_mutex_);
		while (conv_queue_.size() >= CONV_QUEUE && !abort_ && !conv_stop_) conv_space_.wait(conv_mutex_);
		if (abort_ || conv_stop_) return false;
		conv_queue_.push_back(item);
		conv_pending_++;
		conv_wake_.notify_one();
		return true;
	}

	void enqueue_convert(const AVFrame *frame, double pts, uint32_t gen) {
		AVFrame *copy = av_frame_alloc();
		if (!copy || av_frame_ref(copy, frame) < 0) {
			av_frame_free(&copy);
			return;
		}
		ConvItem item;
		item.frame = copy;
		item.picture.pts = pts;
		item.gen = gen;
		if (!enqueue_item(item)) av_frame_free(&copy);
	}

	// Waits until the converter has handled everything queued (before the
	// console decoder's buffers go away).
	void drain_converter() {
		while (conv_pending_ > 0 && conv_running_) usleep(1000);
	}

	static void *convert_entry(void *self) {
		static_cast<FfmpegPlayer *>(self)->convert_loop();
		return nullptr;
	}

	void convert_loop() {
		for (;;) {
			ConvItem item;
			{
				threads::Lock lock(conv_mutex_);
				while (conv_queue_.empty() && !conv_stop_) conv_wake_.wait(conv_mutex_);
				if (conv_queue_.empty()) break;
				item = conv_queue_.front();
				conv_queue_.pop_front();
				conv_space_.notify_all();
			}
			if (item.flush) {
				reorder_release(true);
				conv_pending_--;
				continue;
			}
			Frame f;
			const double t0 = platform::now();
			const bool stale = abort_ || item.gen != generation_;
			const bool ok = !stale && convert(item.frame ? picture_of(item.frame, item.picture.pts) : item.picture, f);
			if (item.frame) av_frame_free(&item.frame);
#if defined(STREMIO_PS4)
			if (item.hw_buffer) {
				Vdec2Decoder *owner = hw_owner_.load();
				if (owner) owner->release_buffer(item.hw_buffer, item.hw_ticket);
			}
#endif
			if (ok) {
				account_convert(platform::now() - t0);
				if (item.hw_buffer) {
					reorder_push(f, item.gen);
				} else {
					queue_frame(f, item.gen);
				}
			} else {
				threads::Lock lock(mutex_);
				recycle(f);
			}
			conv_pending_--;
		}
		reorder_release(true);
		sws_freeContext(sws_);
		sws_ = nullptr;
		conv_running_ = false;
	}

	// --- Display-order sorting of the console decoder's pictures (converter thread) ----

	struct Pending {
		Frame frame;
		uint32_t gen;
	};

	void reorder_push(Frame &f, uint32_t gen) {
		if (gen != reorder_gen_) { // after a seek: what's waiting is stale
			threads::Lock lock(mutex_);
			for (Pending &p : reorder_) recycle(p.frame);
			reorder_.clear();
			reorder_last_ = -1;
			reorder_gen_ = gen;
		}
		reorder_.push_back({ std::move(f), gen });
		reorder_release(false);
	}

	// Lets the earliest frame go once `reorder_depth_` later ones wait
	// behind it (or all of them).
	void reorder_release(bool all) {
		while (!reorder_.empty() && (all || (int)reorder_.size() > reorder_depth_)) {
			size_t best = 0;
			for (size_t i = 1; i < reorder_.size(); i++) {
				if (reorder_[i].frame.pts < reorder_[best].frame.pts) best = i;
			}
			Pending p = std::move(reorder_[best]);
			reorder_.erase(reorder_.begin() + best);
			if (p.frame.pts >= 0 && p.frame.pts < reorder_last_) {
				// Later than its turn: the reorder depth was too small.
				if (++reorder_late_ <= 3) platform::log("ffmpeg: a frame came out of the decoder too late (%.3f after %.3f)", p.frame.pts, reorder_last_);
				threads::Lock lock(mutex_);
				recycle(p.frame);
				continue;
			}
			reorder_last_ = p.frame.pts;
			queue_frame(p.frame, p.gen);
		}
	}

	// --- Stats -----------------------------------------------------------------------------

	struct StatAcc {
		double decode_time = 0, convert_time = 0;
		int packets = 0, converted = 0, decoded = 0;
		bool dropping = false;
	};
	void account_decode(double seconds, int decoded_pictures) {
		threads::Lock lock(stats_mutex_);
		acc_.decode_time += seconds;
		acc_.packets++;
		acc_.decoded += decoded_pictures;
	}
	void account_convert(double seconds) {
		threads::Lock lock(stats_mutex_);
		acc_.convert_time += seconds;
		acc_.converted++;
	}
	void set_dropping(bool dropping) {
		threads::Lock lock(stats_mutex_);
		acc_.dropping = dropping;
	}
	// Main thread, once a second: turns the counters into rates.
	void sample_stats() {
		const double now = platform::now();
		const double dt = now - stats_time_;
		if (dt < 1.0) return;
		threads::Lock lock(stats_mutex_);
		Stats s;
		s.decode_fps = acc_.decoded / dt;
		s.shown_fps = (uploads_ - stats_uploads_) / dt;
		s.decode_ms = acc_.packets ? acc_.decode_time * 1000 / acc_.packets : 0;
		s.convert_ms = acc_.converted ? acc_.convert_time * 1000 / acc_.converted : 0;
		s.dropped = dropped_late_;
		s.dropping = acc_.dropping;
		s.rebuffers = rebuffers_;
		s.video_rate = bitrate_;
		{
			threads::Lock source_lock(mutex_);
			ByteSource::Progress p;
			if (reader_ && reader_->progress(p)) {
				s.network = true;
				s.network_rate = p.rate;
				s.buffered = p.buffered;
			}
		}
		stats_ = s;
		// The same in the log every 10 s, so a session can be read afterwards.
		if (now - stats_logged_ >= 10.0 && (state_ == PLAYING || state_ == BUFFERING)) {
			stats_logged_ = now;
			char net[112] = "";
			if (s.network) {
				snprintf(net, sizeof(net), "; network %.2f MB/s, video %.2f MB/s, %.1f MB buffered", s.network_rate / 1048576.0,
						s.video_rate / 1048576.0, s.buffered / 1048576.0);
			}
			platform::log("ffmpeg: %s at %.0f s: %.1f fps decoded, %.1f shown, decode %.1f ms, convert %.1f ms, %d late, %d rebuffers%s",
					state_ == PLAYING ? "playing" : "buffering", std::max(0.0, clock()), s.decode_fps, s.shown_fps, s.decode_ms,
					s.convert_ms, s.dropped, s.rebuffers, net);
		}
		acc_.decode_time = acc_.convert_time = 0;
		acc_.packets = acc_.converted = acc_.decoded = 0;
		stats_uploads_ = uploads_;
		stats_time_ = now;
	}

	// RGBA conversion of a decoded picture into `f` (a frame buffer from the
	// pool). Known 4:2:0 layouts go through the SSE2 converter, halved when
	// wider than MAX_WIDTH; anything else through swscale.
	bool convert(const Picture &p, Frame &f) {
		int w = p.width, h = p.height;
		if (w <= 0 || h <= 0) return false;
		const bool fast = p.format != Picture::OTHER;
		const bool half = fast && w > MAX_WIDTH;
		int ow = half ? w / 2 : w, oh = half ? h / 2 : h;
		if (!fast) {
			if (!p.avframe) return false;
			if (ow > MAX_WIDTH) {
				oh = (int)((int64_t)oh * MAX_WIDTH / ow) & ~1;
				ow = MAX_WIDTH;
			}
			sws_ = sws_getCachedContext(sws_, p.avframe->width, p.avframe->height, (AVPixelFormat)p.avframe->format, ow, oh,
					AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
			if (!sws_) return false;
		}
		// Rows padded to a multiple of 32 pixels: on PS4, uploading a
		// 1436-wide frame took ~50 ms, and 1.7 ms once padded to 1440
		// (Piglet has a slow path for other row widths).
		const int tw = (ow + TEXTURE_ALIGN - 1) & ~(TEXTURE_ALIGN - 1);
		f.pts = p.pts;
		f.width = tw;
		f.shown_width = ow;
		f.height = oh;
		{
			threads::Lock lock(mutex_);
			if (!pool_.empty()) {
				f.rgba = std::move(pool_.back());
				pool_.pop_back();
			}
		}
		f.rgba.resize((size_t)tw * oh * 4);
		uint8_t *out = f.rgba.data();
		if (fast) {
			// Our SSE2 converter (swscale took ~20 ms per 1080p 10-bit frame on PS4).
			const bool bt709 = p.bt709, full = p.full;
			switch (p.format) {
				case Picture::NV12: {
					const nv12::Nv12 src{ p.data[0], p.data[1], p.stride[0], p.stride[1] };
					half ? nv12::convert_rows_half(src, w, 0, h, bt709, full, out, tw) : nv12::convert_rows(src, w, 0, h, bt709, full, out, tw);
					break;
				}
				case Picture::P10: {
					const nv12::P10 src{ p.data[0], p.data[1], p.data[2], p.stride[0], p.stride[1] };
					half ? nv12::convert_rows_half(src, w, 0, h, bt709, full, out, tw) : nv12::convert_rows(src, w, 0, h, bt709, full, out, tw);
					break;
				}
				case Picture::P010: {
					const nv12::P010 src{ p.data[0], p.data[1], p.stride[0], p.stride[1], p.shift };
					half ? nv12::convert_rows_half(src, w, 0, h, bt709, full, out, tw) : nv12::convert_rows(src, w, 0, h, bt709, full, out, tw);
					break;
				}
				default: {
					const nv12::I420 src{ p.data[0], p.data[1], p.data[2], p.stride[0], p.stride[1] };
					half ? nv12::convert_rows_half(src, w, 0, h, bt709, full, out, tw) : nv12::convert_rows(src, w, 0, h, bt709, full, out, tw);
					break;
				}
			}
		} else {
			uint8_t *dst[4] = { out, nullptr, nullptr, nullptr };
			int stride[4] = { tw * 4, 0, 0, 0 };
			sws_scale(sws_, p.avframe->data, p.avframe->linesize, 0, p.avframe->height, dst, stride);
		}
		// The padding repeats each row's last pixel, so filtering at the
		// picture's right edge doesn't pull in garbage.
		if (tw > ow) {
			for (int y = 0; y < oh; y++) {
				uint32_t *row = (uint32_t *)(out + (size_t)y * tw * 4);
				std::fill(row + ow, row + tw, row[ow - 1]);
			}
		}
		return true;
	}

	static int interrupt(void *self) { return static_cast<FfmpegPlayer *>(self)->abort_.load(); }

	// AVIOContext callbacks over the RangeReader.
	static int avio_read(void *self, uint8_t *buf, int size) {
		FfmpegPlayer *p = static_cast<FfmpegPlayer *>(self);
		p->io_wait_since_ = platform::now(); // returns at once when the bytes are there
		const int n = p->reader_->read(p->io_pos_, buf, size);
		p->io_wait_since_ = 0;
		if (n == 0) return AVERROR_EOF;
		if (n < 0) return p->abort_ ? AVERROR_EXIT : AVERROR(EIO);
		p->io_pos_ += n;
		return n;
	}

	static int64_t avio_seek(void *self, int64_t offset, int whence) {
		FfmpegPlayer *p = static_cast<FfmpegPlayer *>(self);
		const int64_t size = (int64_t)p->reader_->size();
		switch (whence & ~AVSEEK_FORCE) {
			case AVSEEK_SIZE: return size;
			case SEEK_SET: p->io_pos_ = offset; break;
			case SEEK_CUR: p->io_pos_ += offset; break;
			case SEEK_END: p->io_pos_ = size + offset; break;
			default: return -1;
		}
		return p->io_pos_;
	}

	void fail(const std::string &message) {
		platform::log("ffmpeg: failed: %s", message.c_str());
		threads::Lock lock(mutex_);
		thread_error_ = message;
		failed_ = true;
	}

	static void *decode_entry(void *self) {
		FfmpegPlayer *p = static_cast<FfmpegPlayer *>(self);
		p->decode_loop();
		p->running_ = false;
		return nullptr;
	}

	void decode_loop() {
		const bool network = ByteSource::supports(url_);
		AVFormatContext *fmt = avformat_alloc_context();
		fmt->interrupt_callback.callback = &FfmpegPlayer::interrupt;
		fmt->interrupt_callback.opaque = this;
		AVIOContext *io = nullptr;
		if (network) {
			{
				threads::Lock lock(mutex_);
				reader_ = ByteSource::create(url_, headers_);
			}
			if (abort_) return;
			if (!reader_->open()) {
				if (!abort_) fail(reader_->error().empty() ? "Couldn't open the stream" : reader_->error());
				avformat_free_context(fmt);
				free_io(nullptr);
				return;
			}
			io_pos_ = 0;
			uint8_t *buffer = (uint8_t *)av_malloc(AVIO_BUFFER);
			io = avio_alloc_context(buffer, AVIO_BUFFER, 0, this, avio_read, nullptr, avio_seek);
			fmt->pb = io;
			fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
		}
		const double t_open = platform::now();
		int err = avformat_open_input(&fmt, url_.c_str(), nullptr, nullptr);
		if (err < 0) {
			if (!abort_) fail("Couldn't open the stream: " + av_error(err));
			free_io(io);
			return;
		}
		AVCodecContext *vdec = nullptr, *adec = nullptr;
		SwrContext *swr = nullptr;
		AVPacket *pkt = av_packet_alloc();
		AVFrame *frame = av_frame_alloc();
		double offset = 0, skip_until = start_, start = start_;
		uint32_t gen = generation_;
		int vi = -1, ai = -1, si = -1;
		AVCodecContext *sdec = nullptr;
		int frames_converted = 0, video_packets = 0, drop_tier = 0, decoded_in_packet = 0;
		double decode_time = 0, frame_duration = 1.0 / 25;
		std::unique_ptr<DropControl> drops;
		std::string status; // the decoder line without the "too slow" suffix
#if defined(STREMIO_PS4)
		std::unique_ptr<Vdec2Decoder> hw;
		bool hw_bt709 = true, hw_full = false;
#endif

		auto open_decoder = [&](int index, AVCodecContext *&ctx) {
			const AVCodecParameters *par = fmt->streams[index]->codecpar;
			const AVCodec *codec = avcodec_find_decoder(par->codec_id);
			if (!codec) return false;
			ctx = avcodec_alloc_context3(codec);
			avcodec_parameters_to_context(ctx, par);
			ctx->pkt_timebase = fmt->streams[index]->time_base;
#if defined(STREMIO_PS4)
			// 6 usable cores; the rest of the app is light. Above 1080p every
			// core counts.
			ctx->thread_count = par->codec_type == AVMEDIA_TYPE_VIDEO && (par->width > 1920 || par->height > 1088) ? 6 : 5;
#else
			ctx->thread_count = 0;
#endif
			return avcodec_open2(ctx, codec, nullptr) >= 0;
		};
		auto set_decoder_status = [&](const std::string &s) {
			status = s;
			threads::Lock lock(mutex_);
			decoder_status_ = s;
		};
		// "HEVC 2160p · software"
		auto software_status = [&](int index) {
			const AVCodecParameters *par = fmt->streams[index]->codecpar;
			std::string codec = avcodec_get_name(par->codec_id);
			if (codec == "h264") codec = "H.264";
			else if (codec == "hevc") codec = "HEVC";
			else for (char &c : codec) c = (char)toupper((unsigned char)c);
			return codec + " " + std::to_string(par->height) + "p \xC2\xB7 software";
		};
		auto pts_of = [&](int index) {
			int64_t ts = frame->best_effort_timestamp != AV_NOPTS_VALUE ? frame->best_effort_timestamp : frame->pts;
			return ts == AV_NOPTS_VALUE ? -1.0 : ts * av_q2d(fmt->streams[index]->time_base) - offset;
		};
		auto do_seek = [&](double target) {
			const int64_t ts = (int64_t)((target + offset) * AV_TIME_BASE);
			avformat_seek_file(fmt, -1, INT64_MIN, ts, ts, 0);
#if defined(STREMIO_PS4)
			if (hw) hw->reset(); // frames still being converted are stale (generation) and get dropped
#endif
			if (vdec) avcodec_flush_buffers(vdec);
			if (adec) avcodec_flush_buffers(adec);
			if (sdec) avcodec_flush_buffers(sdec);
			{
				threads::Lock lock(mutex_);
				cues_.clear();
			}
			skip_until = target;
		};
		auto log_progress = [&]() {
			if (++frames_converted % 300 == 0) {
				platform::log("ffmpeg: %d frames, upload %.1f ms, decode %.1f ms/packet (%s%s)", frames_converted,
						upload_time_ * 1000 / std::max(1, uploads_.load()), decode_time * 1000 / std::max(1, video_packets),
						decoder_status().c_str(), drop_tier > 0 ? ", dropping frames" : "");
			}
		};
		// A software-decoded frame: off to the converter thread.
		auto on_video = [&]() {
			const double pts = pts_of(vi);
			decoded_in_packet++;
			if (pts >= 0 && pts < skip_until - 0.04) return;
			enqueue_convert(frame, pts, gen);
			log_progress();
		};
#if defined(STREMIO_PS4)
		// A picture from the console's decoder: off to the converter thread,
		// which releases the buffer and sorts the frame into display order.
		auto on_hw_picture = [&](const HwPicture &hp) {
			decoded_in_packet++;
			ConvItem item;
			Picture &p = item.picture;
			p.format = hp.sixteen_bit ? Picture::P010 : Picture::NV12;
			p.data[0] = hp.y;
			p.data[1] = hp.uv;
			p.stride[0] = p.stride[1] = hp.pitch_bytes;
			p.width = hp.width;
			p.height = hp.height;
			p.bt709 = hw_bt709;
			p.full = hw_full;
			p.shift = hp.sample_shift;
			p.pts = hp.has_pts ? hp.pts * av_q2d(fmt->streams[vi]->time_base) - offset : -1.0;
			item.hw_buffer = hp.buffer;
			item.hw_ticket = hp.ticket;
			item.gen = gen;
			const bool skip = p.pts >= 0 && p.pts < skip_until - 0.04;
			if (skip || !enqueue_item(item)) {
				hw->release_buffer(hp.buffer, hp.ticket);
				return;
			}
			log_progress();
		};
		// End of the console decoder's pictures (end of stream, fallback):
		// what waits to be reordered can go.
		auto hw_flush_reorder = [&]() {
			ConvItem marker;
			marker.flush = true;
			marker.gen = gen;
			enqueue_item(marker);
		};
		// The console's decoder gave up: continue in software from here.
		auto hw_fallback = [&]() {
			platform::log("ffmpeg: hardware decoding failed after %d pictures; switching to software", hw ? hw->pictures() : 0);
			hw_flush_reorder();
			drain_converter();
			hw_owner_ = nullptr;
			hw.reset();
			if (!open_decoder(vi, vdec)) {
				vi = -1;
				has_video_ = false;
				if (ai < 0) fail("This video can't be decoded");
				return;
			}
			set_decoder_status(software_status(vi));
			do_seek(std::max(0.0, clock()));
		};
#endif
		std::vector<int16_t> audio_buf;
		auto on_audio = [&]() {
			const double pts = pts_of(ai);
			if (!swr) {
				AVChannelLayout out = AV_CHANNEL_LAYOUT_STEREO;
				if (swr_alloc_set_opts2(&swr, &out, AV_SAMPLE_FMT_S16, RATE, &frame->ch_layout,
							(AVSampleFormat)frame->format, frame->sample_rate, 0, nullptr) < 0 || swr_init(swr) < 0) {
					swr_free(&swr);
					return;
				}
			}
			const int max_out = swr_get_out_samples(swr, frame->nb_samples);
			if (max_out <= 0) return;
			audio_buf.resize((size_t)max_out * CHANNELS);
			uint8_t *out[1] = { reinterpret_cast<uint8_t *>(audio_buf.data()) };
			const int got = swr_convert(swr, out, max_out, (const uint8_t **)frame->extended_data, frame->nb_samples);
			if (got <= 0) return;
			const double end = pts + got / (double)RATE;
			if (pts >= 0 && end < skip_until) return;
			threads::Lock lock(mutex_);
			if (gen != generation_ || !audio_ok_) return;
			audio_.write(audio_buf.data(), got);
			audio_end_ = end;
		};
		auto on_subtitle = [&]() {
			AVSubtitle sub;
			int got = 0;
			if (avcodec_decode_subtitle2(sdec, &sub, &got, pkt) < 0 || !got) return;
			const double tb = av_q2d(fmt->streams[si]->time_base);
			const double pts = (sub.pts != AV_NOPTS_VALUE ? sub.pts / (double)AV_TIME_BASE : pkt->pts * tb) - offset;
			Cue cue;
			cue.start = pts + sub.start_display_time / 1000.0;
			if (sub.end_display_time > sub.start_display_time && sub.end_display_time != UINT32_MAX) {
				cue.end = pts + sub.end_display_time / 1000.0;
			} else if (pkt->duration > 0) {
				cue.end = pts + pkt->duration * tb;
			}
			bool bitmap = false;
			int x0 = INT32_MAX, y0 = INT32_MAX, x1 = 0, y1 = 0;
			for (unsigned i = 0; i < sub.num_rects; i++) {
				const AVSubtitleRect *r = sub.rects[i];
				if (r->type == SUBTITLE_BITMAP && r->w > 0 && r->h > 0) {
					bitmap = true;
					x0 = std::min(x0, r->x);
					y0 = std::min(y0, r->y);
					x1 = std::max(x1, r->x + r->w);
					y1 = std::max(y1, r->y + r->h);
				} else {
					const std::string line = r->type == SUBTITLE_ASS ? ass_text(r->ass) : (r->text ? r->text : "");
					if (!line.empty()) cue.text += (cue.text.empty() ? "" : "\n") + line;
				}
			}
			if (bitmap) {
				// Composite the palette images into one RGBA image.
				cue.w = x1 - x0;
				cue.h = y1 - y0;
				cue.rgba.assign((size_t)cue.w * cue.h * 4, 0);
				for (unsigned i = 0; i < sub.num_rects; i++) {
					const AVSubtitleRect *r = sub.rects[i];
					if (r->type != SUBTITLE_BITMAP || r->w <= 0 || r->h <= 0) continue;
					const uint32_t *pal = (const uint32_t *)r->data[1]; // 0xAARRGGBB
					for (int y = 0; y < r->h; y++) {
						const uint8_t *src = r->data[0] + (size_t)y * r->linesize[0];
						uint8_t *dst = cue.rgba.data() + ((size_t)(r->y - y0 + y) * cue.w + (r->x - x0)) * 4;
						for (int x = 0; x < r->w; x++, dst += 4) {
							const uint32_t c = pal[src[x]];
							dst[0] = (uint8_t)(c >> 16);
							dst[1] = (uint8_t)(c >> 8);
							dst[2] = (uint8_t)c;
							dst[3] = (uint8_t)(c >> 24);
						}
					}
				}
				const AVCodecParameters *vpar = vi >= 0 ? fmt->streams[vi]->codecpar : nullptr;
				const int fw = sdec->width > 0 ? sdec->width : (vpar && vpar->width > 0 ? vpar->width : 1920);
				const int fh = sdec->height > 0 ? sdec->height : (vpar && vpar->height > 0 ? vpar->height : 1080);
				cue.x = (float)x0 / fw;
				cue.y = (float)y0 / fh;
				cue.fw = (float)cue.w / fw;
				cue.fh = (float)cue.h / fh;
			}
			avsubtitle_free(&sub);
			threads::Lock lock(mutex_);
			if (gen != generation_) return;
			// An image cue (or an empty "clear" event) ends the open-ended one before.
			for (Cue &c : cues_) {
				if (std::isinf(c.end) && c.start < cue.start) c.end = cue.start;
			}
			if (cue.text.empty() && cue.rgba.empty()) return;
			cue.id = ++cue_ids_;
			cues_.push_back(std::move(cue));
		};
		auto open_subtitles = [&](int index) {
			avcodec_free_context(&sdec);
			si = -1;
			if (index < 0 || index >= (int)fmt->nb_streams) return;
			const AVCodec *codec = avcodec_find_decoder(fmt->streams[index]->codecpar->codec_id);
			if (!codec) return;
			sdec = avcodec_alloc_context3(codec);
			avcodec_parameters_to_context(sdec, fmt->streams[index]->codecpar);
			sdec->pkt_timebase = fmt->streams[index]->time_base;
			if (avcodec_open2(sdec, codec, nullptr) < 0) {
				avcodec_free_context(&sdec);
				return;
			}
			si = index;
		};
		auto drain = [&](AVCodecContext *ctx, bool video) {
			while (avcodec_receive_frame(ctx, frame) >= 0) {
				video ? on_video() : on_audio();
				av_frame_unref(frame);
			}
		};

		if (network && fmt->iformat && (strstr(fmt->iformat->name, "matroska") || strstr(fmt->iformat->name, "mp4"))) {
			fmt->probesize = PROBE_BYTES;
			fmt->max_analyze_duration = 2 * AV_TIME_BASE;
		}
		if ((err = avformat_find_stream_info(fmt, nullptr)) < 0) {
			fail("Couldn't read the stream: " + av_error(err));
			goto done;
		}
		if (fmt->start_time != AV_NOPTS_VALUE) offset = fmt->start_time / (double)AV_TIME_BASE;
		if (fmt->duration > 0) duration_ = fmt->duration / (double)AV_TIME_BASE;
		if (network && duration_ > 0 && reader_->size() > 0) {
			bitrate_ = reader_->size() / duration_.load(); // bytes per second, the file's average
		}
		vi = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
		// Audio: the track marked default, else the first (FFmpeg's "best" picks
		// the most channels, e.g. a dubbed 5.1 over the original stereo).
		for (unsigned i = 0; i < fmt->nb_streams; i++) {
			const AVStream *st = fmt->streams[i];
			if (st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) continue;
			if (ai < 0) ai = (int)i;
			if (st->disposition & AV_DISPOSITION_DEFAULT) {
				ai = (int)i;
				break;
			}
		}
		if (vi >= 0) {
			const AVStream *vs = fmt->streams[vi];
			const AVCodecParameters *par = vs->codecpar;
			if (vs->avg_frame_rate.num > 0 && vs->avg_frame_rate.den > 0) frame_duration = 1.0 / av_q2d(vs->avg_frame_rate);
			const bool big = par->width > 1920 || par->height > 1088;
			(void)big;
#if defined(STREMIO_PS4)
			const HardwareDecoding mode = hardware_decoding();
			if (mode == HW_ALWAYS || (mode == HW_ABOVE_1080P && big)) {
				std::string why;
				hw = Vdec2Decoder::open(*par, vs->time_base.num, vs->time_base.den, why);
				if (hw) {
					hw_bt709 = is_bt709(par->color_space, par->height);
					hw_full = par->color_range == AVCOL_RANGE_JPEG;
					reorder_depth_ = hw->reorder();
					hw_owner_ = hw.get();
					set_decoder_status(hw->status());
				} else {
					platform::log("ffmpeg: hardware decoding unavailable: %s", why.c_str());
				}
			} else {
				platform::log("ffmpeg: hardware decoding %s", mode == HW_OFF ? "is off" : "is for video above 1080p only");
			}
			if (!hw) {
#endif
				if (open_decoder(vi, vdec)) {
					set_decoder_status(software_status(vi));
					drops.reset(new DropControl()); // drops frames when it falls behind
				} else {
					vi = -1;
				}
#if defined(STREMIO_PS4)
			}
#endif
		}
		if (ai >= 0 && !open_decoder(ai, adec)) ai = -1;
		if (vi < 0 && ai < 0) {
			fail("No playable video or audio in this stream");
			goto done;
		}
		platform::log("ffmpeg: opened %s in %.1f s: %s, video %s %dx%d (%s), audio %s %d ch, %.0f s", urls::for_log(url_).c_str(),
				platform::now() - t_open, fmt->iformat->name, vi >= 0 ? avcodec_get_name(fmt->streams[vi]->codecpar->codec_id) : "-",
				vi >= 0 ? fmt->streams[vi]->codecpar->width : 0, vi >= 0 ? fmt->streams[vi]->codecpar->height : 0,
				vi >= 0 ? decoder_status().c_str() : "-", ai >= 0 ? avcodec_get_name(adec->codec_id) : "-",
				ai >= 0 ? adec->ch_layout.nb_channels : 0, duration_.load());
		has_audio_ = ai >= 0 && audio_ok_;
		has_video_ = vi >= 0;
		{
			threads::Lock lock(mutex_);
			for (unsigned i = 0; i < fmt->nb_streams; i++) {
				const AVStream *st = fmt->streams[i];
				const AVDictionaryEntry *lang = av_dict_get(st->metadata, "language", nullptr, 0);
				Track t;
				t.id = (int)i;
				t.lang = lang ? lang->value : "";
				if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
					t.label = track_label(st, (int)audio_tracks_.size() + 1);
					audio_tracks_.push_back(t);
				}
				if (st->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE && avcodec_find_decoder(st->codecpar->codec_id)) {
					t.label = track_label(st, (int)sub_tracks_.size() + 1);
					sub_tracks_.push_back(t);
				}
			}
		}
		audio_sel_ = ai;
		// A saved position past the end (e.g. from a longer stream of the same
		// title) would leave nothing to play: start over instead.
		if (duration_ > 0 && start > duration_ - 5) {
			platform::log("ffmpeg: resume at %.0f s is past the end (%.0f s); starting over", start, duration_.load());
			start = 0;
			skip_until = 0;
			audio_end_ = 0;
			wall_pts_ = 0;
		}
		if (start > 0) do_seek(start);
		opened_ = true;

		while (!abort_ && !failed_) {
			const int wa = want_audio_.exchange(-2);
			if (wa >= 0 && wa != ai) {
				avcodec_free_context(&adec);
				swr_free(&swr); // the new track may have another layout / rate
				ai = wa;
				if (!open_decoder(ai, adec)) ai = -1;
				audio_sel_ = ai;
				has_audio_ = ai >= 0 && audio_ok_;
				platform::log("ffmpeg: audio track %d", ai);
			}
			const int ws = want_sub_.exchange(-2);
			if (ws != -2) {
				open_subtitles(ws);
				platform::log("ffmpeg: subtitle track %d", si);
			}
			if (seek_requested_.exchange(false)) {
				gen = generation_;
				do_seek(seek_target_);
			}
			bool full;
			{
				threads::Lock lock(mutex_);
				const double queued = audio_ok_ ? audio_.queued() : 0;
				full = frames_.size() >= MAX_FRAMES || (has_audio_ && queued >= MAX_QUEUED_AUDIO);
			}
			if (full || eof_) {
				usleep(5000);
				continue;
			}
			err = av_read_frame(fmt, pkt);
			if (err < 0) {
				if (err == AVERROR_EOF || avio_feof(fmt->pb)) {
#if defined(STREMIO_PS4)
					if (hw) {
						if (!hw->flush(on_hw_picture)) platform::log("ffmpeg: hardware decoder flush failed");
						hw_flush_reorder();
					}
#endif
					if (vdec) { avcodec_send_packet(vdec, nullptr); drain(vdec, true); avcodec_flush_buffers(vdec); }
					if (adec) { avcodec_send_packet(adec, nullptr); drain(adec, false); avcodec_flush_buffers(adec); }
					eof_ = true;
					continue;
				}
				if (!abort_) {
					const std::string why = reader_ ? reader_->error() : "";
					fail("Stream interrupted: " + (why.empty() ? av_error(err) : why));
				}
				break;
			}
			if (pkt->stream_index == vi) {
				const double t0 = platform::now();
				video_packets++;
				decoded_in_packet = 0;
#if defined(STREMIO_PS4)
				if (hw) {
					if (!hw->decode(pkt, on_hw_picture)) hw_fallback();
				} else
#endif
				if (vdec) {
					if (avcodec_send_packet(vdec, pkt) >= 0) drain(vdec, true);
					const double busy = platform::now() - t0;
					decode_time += busy;
					const double dur = pkt->duration > 0 ? pkt->duration * av_q2d(fmt->streams[vi]->time_base) : frame_duration;
					double ratio = 0;
					if (drops && drops->update(busy, std::min(std::max(dur, 0.001), 1.0), platform::now(), ratio)) {
						drop_tier = drops->tier();
						vdec->skip_frame = DropControl::skip_frame(drop_tier);
						platform::log("ffmpeg: decoding takes %.0f%% of real time: %s", ratio * 100,
								drop_tier == 0 ? "showing every frame again" : "dropping non-reference frames");
						{
							threads::Lock lock(mutex_);
							decoder_status_ = drop_tier > 0 ? status + " \xC2\xB7 too slow" : status;
						}
						set_dropping(drop_tier > 0);
					}
				}
				if (!vdec) decode_time += platform::now() - t0;
				account_decode(platform::now() - t0, decoded_in_packet);
			} else if (pkt->stream_index == ai && avcodec_send_packet(adec, pkt) >= 0) {
				drain(adec, false);
			} else if (pkt->stream_index == si && sdec) {
				on_subtitle();
			}
			av_packet_unref(pkt);
		}
	done:
#if defined(STREMIO_PS4)
		if (hw) {
			drain_converter(); // pictures still in its buffers
			hw_owner_ = nullptr;
			hw.reset();
		}
#endif
		swr_free(&swr);
		avcodec_free_context(&vdec);
		avcodec_free_context(&adec);
		avcodec_free_context(&sdec);
		avformat_close_input(&fmt);
		av_packet_free(&pkt);
		av_frame_free(&frame);
		free_io(io);
	}

	void free_io(AVIOContext *io) {
		if (io) {
			av_freep(&io->buffer);
			avio_context_free(&io);
		}
		threads::Lock lock(mutex_);
		reader_.reset();
	}

	std::atomic<State> state_{ IDLE };
	std::string error_;
	std::atomic<bool> want_playing_{ true };
	Texture texture_;
	AudioOut audio_;
	bool audio_ok_ = false;

	std::string url_;
	std::vector<std::string> headers_;
	double start_ = 0;
	std::unique_ptr<ByteSource> reader_; // guarded by mutex_ for reset/abort
	int64_t io_pos_ = 0;
	std::atomic<double> io_wait_since_{ 0 };  // when the demuxer began waiting for the source; 0 = it isn't
	std::atomic<double> bitrate_{ 0 };        // bytes per second of the stream (network sources)
	int rebuffers_ = 0;       // main thread
	double stats_logged_ = 0; // main thread

	std::atomic<bool> running_{ false };
	mutable threads::Mutex mutex_;
	std::deque<Frame> frames_;
	Frame shown_;
	std::vector<std::vector<uint8_t>> pool_;
	std::atomic<bool> abort_{ false }, opened_{ false }, failed_{ false }, eof_{ false }, has_audio_{ false },
			has_video_{ false };
	std::atomic<bool> seek_requested_{ false };
	std::atomic<double> seek_target_{ 0 }, duration_{ 0 }, audio_end_{ 0 };
	std::atomic<uint32_t> generation_{ 0 };
	// Tracks: lists guarded by mutex_; selections are stream indexes.
	std::vector<Track> audio_tracks_, sub_tracks_;
	std::atomic<int> audio_sel_{ -1 }, sub_sel_{ -1 };
	std::atomic<int> want_audio_{ -2 }, want_sub_{ -2 }; // -2: no change requested
	std::deque<Cue> cues_; // embedded subtitles, guarded by mutex_
	uint32_t cue_ids_ = 0, sub_texture_cue_ = 0;
	Texture sub_texture_;
	std::string thread_error_;
	std::string decoder_status_; // guarded by mutex_
	SwsContext *sws_ = nullptr;  // converter thread only
	bool show_next_ = true;
	// Converter thread.
	threads::Mutex conv_mutex_;
	threads::CondVar conv_wake_, conv_space_;
	std::deque<ConvItem> conv_queue_;
	std::atomic<int> conv_pending_{ 0 }; // queued or being converted
	std::atomic<bool> conv_stop_{ false }, conv_running_{ false };
#if defined(STREMIO_PS4)
	std::atomic<Vdec2Decoder *> hw_owner_{ nullptr }; // whose buffers the converter releases
#endif
	std::vector<Pending> reorder_; // converter thread only
	std::atomic<int> reorder_depth_{ 2 };
	uint32_t reorder_gen_ = 0;
	double reorder_last_ = -1;
	int reorder_late_ = 0;
	// Stats (stats_mutex_), sampled by the main thread.
	mutable threads::Mutex stats_mutex_;
	StatAcc acc_;
	Stats stats_;
	double stats_time_ = 0;
	int stats_uploads_ = 0;
	int dropped_late_ = 0; // main thread
	// Wall clock, for media without audio.
	std::atomic<double> wall_pts_{ 0 };
	double wall_start_ = 0;
	std::atomic<bool> wall_running_{ false };
	// Timing stats.
	double upload_time_ = 0;
	std::atomic<int> uploads_{ 0 };
};

} // namespace

std::unique_ptr<VideoPlayer> create_ffmpeg_player() {
	return std::unique_ptr<VideoPlayer>(new FfmpegPlayer());
}
