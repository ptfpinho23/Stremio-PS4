// Desktop tool: plays a file or URL through the app's video player without
// the UI and reports whether it keeps up with real time, so decoder and
// conversion changes can be checked against real 2160p / 10-bit files:
//
//   build/player_bench FILE_OR_URL [seconds] [frame.ppm] [at_seconds]
//
// Prints the player's state, position and decoder once a second (the
// position should advance one second per second), and the app's own log
// lines (frame conversion and decode times, frame dropping). With a .ppm
// path, the frame shown at `at_seconds` is saved (the picture as drawn,
// 1920x1080) for a look or a PSNR check against FFmpeg's own output.
//
// SDL_VIDEODRIVER=offscreen and SDL_AUDIODRIVER=dummy run it without a window
// or sound; `taskset -c 0` makes software decoding fall behind on purpose.
#include "../src/platform/platform.h"
#include "../src/render/renderer.h"
#include "../src/video/video_player.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

const int W = 1920, H = 1080;

bool save_ppm(const std::string &path) {
	int x, y, w, h;
	platform::viewport(x, y, w, h);
	std::vector<uint8_t> px((size_t)w * h * 4);
	glReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
	FILE *f = fopen(path.c_str(), "wb");
	if (!f) return false;
	fprintf(f, "P6\n%d %d\n255\n", w, h);
	for (int row = h - 1; row >= 0; row--) { // GL rows are bottom-up
		const uint8_t *src = px.data() + (size_t)row * w * 4;
		for (int col = 0; col < w; col++) fwrite(src + col * 4, 1, 3, f);
	}
	fclose(f);
	return true;
}

} // namespace

int main(int argc, char **argv) {
	if (argc < 2) {
		fprintf(stderr, "usage: player_bench FILE_OR_URL [seconds] [frame.ppm] [at_seconds]\n");
		return 2;
	}
	const std::string url = argv[1];
	const double seconds = argc > 2 ? atof(argv[2]) : 10.0;
	const std::string shot = argc > 3 ? argv[3] : "";
	const double shot_at = argc > 4 ? atof(argv[4]) : 3.0;

	if (!platform::init(W, H)) {
		fprintf(stderr, "platform init failed\n");
		return 1;
	}
	Renderer renderer;
	if (!renderer.init(W, H)) {
		fprintf(stderr, "renderer init failed\n");
		return 1;
	}
	std::unique_ptr<VideoPlayer> player = VideoPlayer::create();
	// PLAYER_BENCH_START=<seconds>: start there, like resuming a title (the
	// demuxer then reads its index and seeks before the first frame).
	const char *start_at = getenv("PLAYER_BENCH_START");
	player->open(url, {}, start_at ? atof(start_at) : 0);

	const double t0 = platform::now();
	double next_report = 0, play_started = -1;
	bool shot_done = shot.empty();
	int frames_drawn = 0, texture_changes = 0;
	GLuint last_texture = 0;
	uint32_t held = 0;
	while (platform::poll(held)) {
		player->update();
		const VideoPlayer::State state = player->state();
		const double elapsed = platform::now() - t0;
		if (state == VideoPlayer::PLAYING && play_started < 0) play_started = elapsed;
		const Texture &frame = player->frame();
		renderer.begin_frame(rgb(0x000000));
		if (frame.valid()) {
			// Fit, like the player screen.
			const float aspect = (float)frame.picture_width() / frame.height;
			float w = W, h = W / aspect;
			if (h > H) {
				h = H;
				w = H * aspect;
			}
			renderer.image_stretch(frame, (W - w) / 2, (H - h) / 2, w, h);
			if (frame.id != last_texture) texture_changes++;
			last_texture = frame.id;
			frames_drawn++;
		}
		renderer.end_frame();
		if (!shot_done && frame.valid() && player->position() >= shot_at) {
			glFinish();
			printf("frame at %.2f s saved to %s: %s (texture %dx%d, picture %d wide)\n", player->position(), shot.c_str(),
					save_ppm(shot) ? "ok" : "FAILED", frame.width, frame.height, frame.picture_width());
			shot_done = true;
		}
		platform::present();
		if (elapsed >= next_report) {
			next_report = elapsed + 1.0;
			const VideoPlayer::Stats s = player->stats();
			printf("%5.1f s  %-9s position %7.2f  %s%s", elapsed,
					state == VideoPlayer::PLAYING ? "playing" : state == VideoPlayer::BUFFERING ? "buffering" :
					state == VideoPlayer::OPENING ? "opening" : "other", player->position(),
					player->decoder_status().c_str(), frame.valid() ? "" : "  (no frame yet)");
			if (s.network) {
				printf("  %.1f fps shown, network %.2f MB/s, video %.2f MB/s, %.1f MB buffered, %d rebuffers", s.shown_fps,
						s.network_rate / 1048576.0, s.video_rate / 1048576.0, s.buffered / 1048576.0, s.rebuffers);
			}
			const std::string source = player->source_status();
			if (state == VideoPlayer::BUFFERING && !source.empty()) printf("  [%s]", source.c_str());
			printf("\n");
			fflush(stdout);
		}
		if (state == VideoPlayer::FAILED) {
			printf("FAILED: %s\n", player->error().c_str());
			return 1;
		}
		if (state == VideoPlayer::ENDED || elapsed >= seconds) break;
	}
	const double played = player->position();
	const double wall = play_started >= 0 ? platform::now() - t0 - play_started : 0;
	printf("played %.2f s of video in %.2f s of wall time after the first frame (%.0f%% of real time); %d frames drawn\n",
			played, wall, wall > 0 ? played / wall * 100 : 0, frames_drawn);
	fflush(stdout);
	player.reset();
	std::quick_exit(played > 0 ? 0 : 1);
}
