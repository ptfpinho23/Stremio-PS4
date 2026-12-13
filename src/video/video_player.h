// Video playback behind one interface:
//   video_ffmpeg.cpp   FFmpeg software decoding (default, desktop and PS4)
//   video_avplayer.cpp PS4 only: sceAvPlayer (hardware decoder, MP4/H.264)
// Frames are delivered as an RGBA texture (the PS4 has no YUV shader, so
// NV12 -> RGBA happens on a CPU thread).
#pragma once

#include "../render/renderer.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

class VideoPlayer {
public:
	enum State { IDLE, OPENING, BUFFERING, PLAYING, PAUSED, ENDED, FAILED };

	// An audio or embedded subtitle track of the open stream.
	struct Track {
		int id = -1;         // backend's stream id
		std::string lang;    // ISO 639 code from the file, may be empty
		std::string label;   // e.g. "English · 5.1 E-AC3", "English (SDH)"
	};
	// The embedded subtitle showing now: text, or an image (PGS/DVD).
	struct Subtitle {
		std::string text;               // lines separated by '\n'
		const Texture *image = nullptr; // when bitmap
		float x = 0, y = 0, w = 0, h = 0; // image rect as fractions of the video frame
	};

	static std::unique_ptr<VideoPlayer> create();
	// The backend choice from Settings (PS4): the AvPlayer backend instead of
	// FFmpeg. Stored as `backend=avplayer` in <data dir>/player.cfg.
	static bool hardware_selected();
	static void select_hardware(bool hardware);
	// Hardware decoding inside the FFmpeg player (PS4): the console's H.264 /
	// HEVC decoder (libSceVideodec2) instead of software, for every video,
	// only for those above 1080p (the default; software can't keep up with
	// them), or never. `hwdec=always|4k|off` in player.cfg.
	enum HardwareDecoding { HW_OFF, HW_ABOVE_1080P, HW_ALWAYS };
	static HardwareDecoding hardware_decoding();
	static void select_hardware_decoding(HardwareDecoding mode);
	// Any `key=value` line of player.cfg ("" if absent): decoder tuning knobs
	// that can be tried on the console without a rebuild (see vdec2.cpp).
	static std::string config_value(const std::string &key);
	// The player's on-screen stats (fps, decode and conversion times), toggled
	// with Square in the player or in Settings; `stats=on` in player.cfg.
	static bool stats_enabled();
	static void select_stats(bool on);

	// Decoding and presentation figures, sampled once a second.
	struct Stats {
		double decode_fps = 0;  // pictures the decoder produced per second
		double shown_fps = 0;   // frames uploaded to the screen per second
		double decode_ms = 0;   // decoder time per video packet (decode thread)
		double convert_ms = 0;  // YUV -> RGBA time per frame
		int dropped = 0;        // frames discarded because they were late
		bool dropping = false;  // the decoder is skipping frames to keep up
		// Network sources (HTTP): download speed against what the video needs.
		bool network = false;
		double network_rate = 0; // bytes per second while downloading flat out (0: not measured yet)
		double video_rate = 0;   // bytes per second the stream takes on average (0: unknown)
		uint64_t buffered = 0;   // bytes downloaded ahead of the demuxer
		int rebuffers = 0;       // times playback stopped to buffer
	};
	virtual ~VideoPlayer() = default;

	// `headers`: extra HTTP request headers ("Name: value").
	virtual void open(const std::string &url, const std::vector<std::string> &headers, double start_seconds) = 0;
	virtual void play() = 0;
	virtual void pause() = 0;
	virtual void seek(double seconds) = 0;

	// Main thread, once per frame: uploads the newest frame, advances state.
	virtual void update() = 0;

	virtual State state() const = 0;
	virtual double position() const = 0; // seconds
	virtual double duration() const = 0; // seconds, 0 if unknown
	virtual std::string error() const = 0;
	virtual const Texture &frame() const = 0; // invalid until the first frame

	// Tracks (known once playing). Selecting one refills the buffers at the
	// current position. Backends without track support keep the defaults.
	virtual std::vector<Track> audio_tracks() const { return {}; }
	virtual int audio_track() const { return -1; }
	virtual void set_audio_track(int) {}
	virtual std::vector<Track> subtitle_tracks() const { return {}; }
	virtual void set_subtitle_track(int) {} // -1 = off
	// The embedded subtitle to show now (main thread). False if none.
	virtual bool current_subtitle(Subtitle &) { return false; }
	// What the input is doing while the player waits (torrent peers and
	// speed); empty when there's nothing to add to "Buffering…".
	virtual std::string source_status() const { return std::string(); }
	// How the video is being decoded, for the player's overlay: e.g.
	// "HEVC 2160p · hardware" or "H.264 1080p · software". Empty until known.
	virtual std::string decoder_status() const { return std::string(); }
	virtual Stats stats() const { return Stats(); }
};
