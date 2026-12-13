// Picks the video backend. FFmpeg plays everything (MKV, HEVC...) in
// software; on PS4, Settings can switch to the hardware decoder (MP4/H.264).
#include "video_player.h"

#include "../net/range_reader.h"
#include "../platform/platform.h"

#include <cstdlib>
#include <map>

std::unique_ptr<VideoPlayer> create_ffmpeg_player();
#if defined(STREMIO_PS4)
std::unique_ptr<VideoPlayer> create_avplayer_player();
#endif

namespace {

const char *PLAYER_CFG = "player.cfg";

// player.cfg: one `key=value` per line.
std::map<std::string, std::string> read_config() {
	std::map<std::string, std::string> cfg;
	std::string text;
	if (!platform::read_file(platform::data_dir() + PLAYER_CFG, text)) return cfg;
	size_t pos = 0;
	while (pos < text.size()) {
		size_t end = text.find('\n', pos);
		if (end == std::string::npos) end = text.size();
		std::string line = text.substr(pos, end - pos);
		pos = end + 1;
		while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
		const size_t eq = line.find('=');
		if (eq == std::string::npos || eq == 0) continue;
		cfg[line.substr(0, eq)] = line.substr(eq + 1);
	}
	return cfg;
}

void write_config(const std::map<std::string, std::string> &cfg) {
	const std::string path = platform::data_dir() + PLAYER_CFG;
	if (cfg.empty()) {
		platform::remove_file(path);
		return;
	}
	std::string text;
	for (const auto &kv : cfg) text += kv.first + "=" + kv.second + "\n";
	platform::write_file(path, text);
}

void set_config(const std::string &key, const std::string &value) {
	std::map<std::string, std::string> cfg = read_config();
	if (value.empty()) {
		cfg.erase(key);
	} else {
		cfg[key] = value;
	}
	write_config(cfg);
}

} // namespace

bool VideoPlayer::hardware_selected() {
	return config_value("backend") == "avplayer";
}

void VideoPlayer::select_hardware(bool hardware) {
	set_config("backend", hardware ? "avplayer" : "");
}

VideoPlayer::HardwareDecoding VideoPlayer::hardware_decoding() {
	const std::string v = config_value("hwdec");
	if (v == "off") return HW_OFF;
	if (v == "always") return HW_ALWAYS;
	return HW_ABOVE_1080P;
}

void VideoPlayer::select_hardware_decoding(HardwareDecoding mode) {
	set_config("hwdec", mode == HW_OFF ? "off" : mode == HW_ALWAYS ? "always" : "");
}

bool VideoPlayer::stats_enabled() {
	return config_value("stats") == "on";
}

void VideoPlayer::select_stats(bool on) {
	set_config("stats", on ? "on" : "");
}

std::string VideoPlayer::config_value(const std::string &key) {
	const std::map<std::string, std::string> cfg = read_config();
	const auto it = cfg.find(key);
	return it == cfg.end() ? std::string() : it->second;
}

std::unique_ptr<VideoPlayer> VideoPlayer::create() {
	// `range_connections=1..8` in player.cfg: parallel connections for HTTP
	// video (default 4), to try on connections that limit each one.
	const std::string connections = config_value("range_connections");
	RangeReader::set_connections(connections.empty() ? 4 : atoi(connections.c_str()));
#if defined(STREMIO_PS4)
	if (hardware_selected()) {
		platform::log("player: AvPlayer backend");
		return create_avplayer_player();
	}
#endif
	platform::log("player: FFmpeg backend");
	return create_ffmpeg_player();
}
