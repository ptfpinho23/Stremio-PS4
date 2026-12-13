#include "range_reader.h"

#include "../platform/platform.h"
#include "urls.h"

#include <unistd.h>

#include <algorithm>
#include <cstring>

namespace {
const uint64_t BLOCK = 1024 * 1024;
const uint64_t AHEAD = 24;  // blocks downloaded ahead of the read position
const uint64_t BEHIND = 2;  // blocks kept behind it (small backward seeks)
const uint64_t TAIL = 2;    // blocks kept at the end of the file (indexes)
const int RETRIES = 3;
// A block first read at an offset is downloaded from there (rounded down),
// unless the offset is this close to its start.
const uint64_t SKIP_FROM = 64 * 1024, SKIP_ALIGN = 4096;
std::atomic<int> g_connections{ 4 };
} // namespace

void RangeReader::set_connections(int count) {
	g_connections = std::max(1, std::min(count, (int)MAX_WORKERS));
}

RangeReader::RangeReader(const std::string &url, const std::vector<std::string> &headers)
	: url_(url), headers_(headers), workers_count_(g_connections) {
	for (int i = 0; i < MAX_WORKERS; i++) {
		workers_[i].reader = this;
		workers_[i].index = i;
	}
}

RangeReader::~RangeReader() {
	abort();
	while (running_ > 0) usleep(2000);
}

bool RangeReader::open() {
	started_ = platform::now();
	// Worker 0 connects first (resolving redirects); the others start once
	// the final URL is known, so they don't each go through the redirect.
	running_ = 1;
	if (!threads::start(thread_entry, &workers_[0], 1024 * 1024, "stremio_range0")) {
		running_ = 0;
		fail("Couldn't start the download thread");
		return false;
	}
	{
		threads::Lock lock(mutex_);
		while (!opened_ && error_.empty() && !abort_) arrived_.wait(mutex_);
		if (!opened_) return false;
	}
	for (int i = 1; i < workers_count_; i++) {
		running_++;
		if (!threads::start(thread_entry, &workers_[i], 1024 * 1024, "stremio_range")) running_--;
	}
	return true;
}

void RangeReader::abort() {
	abort_ = true;
	for (Worker &w : workers_) w.cancel = true;
	threads::Lock lock(mutex_);
	wake_.notify_all();
	arrived_.notify_all();
}

std::string RangeReader::error() {
	threads::Lock lock(mutex_);
	return error_;
}

void RangeReader::fail(const std::string &message) {
	threads::Lock lock(mutex_);
	if (error_.empty()) error_ = message;
	platform::log("range: %s", message.c_str());
	arrived_.notify_all();
}

bool RangeReader::in_window(uint64_t block) const {
	return block + BEHIND >= want_ && block < want_ + AHEAD;
}

// Blocks that stay in memory: the window, and the two ends of the file.
bool RangeReader::kept(uint64_t block) const {
	return in_window(block) || block == 0 || block + TAIL >= blocks_total_;
}

bool RangeReader::taken(uint64_t block) const {
	for (const Worker &w : workers_) {
		if (w.fetching == block) return true;
	}
	return false;
}

// Call with mutex_ held, as bytes arrive. The speed only counts stretches
// where every worker had something to download: once the window is full the
// workers idle, and that says nothing about the connection.
void RangeReader::sample_rate(double now) {
	if (rate_from_ == 0) {
		rate_from_ = now;
		rate_bytes_ = bytes_;
		rate_idle_ = false;
		return;
	}
	const double dt = now - rate_from_;
	if (dt < 1.0) return;
	if (!rate_idle_) {
		const double sample = (bytes_ - rate_bytes_) / dt;
		rate_ = rate_ > 0 ? rate_ * 0.5 + sample * 0.5 : sample;
	}
	rate_from_ = now;
	rate_bytes_ = bytes_;
	rate_idle_ = false;
}

bool RangeReader::progress(Progress &out) {
	threads::Lock lock(mutex_);
	if (!opened_) return false;
	out.rate = rate_;
	out.buffered = 0;
	out.complete = false;
	const uint64_t first = read_pos_ / BLOCK;
	for (uint64_t b = first;; b++) {
		if (b >= blocks_total_ || b >= want_ + AHEAD) {
			out.complete = true; // the end of the file, or of what the window holds
			break;
		}
		const auto it = blocks_.find(b);
		if (it == blocks_.end()) break;
		const uint64_t skip = b == first ? read_pos_ - b * BLOCK : 0;
		if (it->second->start > skip) break; // its front is missing
		if (it->second->filled > skip) out.buffered += it->second->filled - skip;
		if (!it->second->complete()) break;
	}
	return true;
}

int RangeReader::read(uint64_t pos, uint8_t *buf, int len) {
	if (pos >= size_ || len <= 0) return 0;
	const uint64_t block = pos / BLOCK;
	const uint64_t offset = pos - block * BLOCK;
	std::shared_ptr<Block> data;
	size_t available = 0;
	{
		threads::Lock lock(mutex_);
		if (want_ != block) {
			want_ = block;
			// Downloads that are no longer useful are dropped (a seek).
			for (Worker &w : workers_) {
				if (w.fetching != UINT64_MAX && !in_window(w.fetching)) w.cancel = true;
			}
			wake_.notify_all();
		}
		read_pos_ = pos;
		double waited_from = 0;
		for (;;) {
			auto it = blocks_.find(block);
			if (it != blocks_.end() && it->second->start > offset) {
				// Only the part after an earlier seek target is there: download
				// the block again, from here (rare: a short seek backwards, or
				// playback reaching the end of the file).
				for (Worker &w : workers_) {
					if (w.fetching == block) w.cancel = true;
				}
				blocks_.erase(it);
				wake_.notify_all();
			} else if (it != blocks_.end() && it->second->filled > offset) {
				data = it->second;
				available = data->filled - offset;
				break;
			}
			if (abort_ || !error_.empty()) return -1;
			if (waited_from == 0) waited_from = platform::now();
			arrived_.wait(mutex_);
		}
		// Playback had to wait for the network (a stall, unless it was a seek).
		if (waited_from > 0 && platform::now() - waited_from > 0.2) {
			platform::log("range: waited %.1f s for block %llu", platform::now() - waited_from, (unsigned long long)block);
		}
		const int n = (int)std::min<uint64_t>((uint64_t)len, available);
		read_pos_ = pos + (uint64_t)n;
	}
	// The bytes below `filled` are final: copied without the lock.
	const int n = (int)std::min<uint64_t>((uint64_t)len, available);
	memcpy(buf, data->data.data() + offset, (size_t)n);
	return n;
}

void *RangeReader::thread_entry(void *worker) {
	Worker *w = static_cast<Worker *>(worker);
	w->reader->download_loop(*w);
	w->reader->running_--;
	return nullptr;
}

void RangeReader::download_loop(Worker &w) {
	std::string url;
	{
		threads::Lock lock(mutex_);
		url = url_;
	}
	std::unique_ptr<http::RangeConnection> conn = http::open_range(url, headers_);
	std::string err;
	if (w.index == 0) {
		std::vector<uint8_t> probe;
		uint64_t total = 0;
		const int status = conn->fetch(0, 0, probe, &total, w.cancel, err);
		if (status < 0) {
			fail(err.empty() ? "Network error" : err);
			return;
		}
		if (status >= 400) {
			fail("The server answered HTTP " + std::to_string(status));
			return;
		}
		if (total == 0) {
			fail("The server didn't say how big the video is");
			return;
		}
		size_ = total;
		threads::Lock lock(mutex_);
		blocks_total_ = (total + BLOCK - 1) / BLOCK;
		headers_ = urls::redirect_headers(url_, conn->url(), headers_); // before the other workers start
		url_ = conn->url(); // the other workers skip the redirects
		platform::log("range: %s: %llu bytes (HTTP %d), %d connections", urls::for_log(url_).c_str(), (unsigned long long)total, status,
				workers_count_);
		opened_ = true;
		arrived_.notify_all();
	}

	while (!abort_) {
		uint64_t next = UINT64_MAX;
		std::shared_ptr<Block> block;
		{
			threads::Lock lock(mutex_);
			// Forget blocks outside the window (but the ends of the file).
			for (auto it = blocks_.begin(); it != blocks_.end();) {
				it = kept(it->first) ? std::next(it) : blocks_.erase(it);
			}
			for (uint64_t b = want_; b < want_ + AHEAD && b < blocks_total_; b++) {
				const auto it = blocks_.find(b);
				if ((it == blocks_.end() || !it->second->complete()) && !taken(b)) {
					next = b;
					break;
				}
			}
			if (next == UINT64_MAX) {
				rate_idle_ = true; // nothing to download: not a speed measurement
				wake_.wait(mutex_);
				continue;
			}
			std::shared_ptr<Block> &slot = blocks_[next];
			if (!slot) {
				slot = std::make_shared<Block>();
				slot->data.resize((size_t)(std::min((next + 1) * BLOCK, (uint64_t)size_) - next * BLOCK));
				// The reader is waiting in the middle of this block: start there.
				const uint64_t offset = read_pos_ / BLOCK == next ? read_pos_ - next * BLOCK : 0;
				if (offset >= SKIP_FROM) slot->start = slot->filled = (size_t)(offset & ~(SKIP_ALIGN - 1));
			}
			block = slot;
			w.fetching = next;
			w.cancel = false;
		}
		// Bytes go into the block as they arrive, and readers are told.
		const http::RangeConnection::Sink sink = [&](const uint8_t *data, size_t len) {
			threads::Lock lock(mutex_);
			const size_t take = std::min(len, block->data.size() - block->filled);
			memcpy(block->data.data() + block->filled, data, take);
			block->filled += take;
			bytes_ += take;
			sample_rate(platform::now());
			arrived_.notify_all();
		};
		const uint64_t end = next * BLOCK + block->data.size() - 1;
		std::vector<uint8_t> unused;
		bool done = false, unseekable = false;
		const double t0 = platform::now();
		for (int attempt = 0; attempt < RETRIES && !abort_ && !w.cancel; attempt++) {
			size_t filled;
			{
				threads::Lock lock(mutex_);
				filled = block->filled;
			}
			// What a cancelled or broken download left is kept: ask for the rest.
			const int got = conn->fetch(next * BLOCK + filled, end, unused, nullptr, w.cancel, err, &sink);
			size_t now_filled;
			{
				threads::Lock lock(mutex_);
				now_filled = block->filled;
				done = block->complete();
				if (got == 206 || got == 200) {
					requests_++;
					response_wait_ += conn->last_response_wait();
				}
			}
			if (done || w.cancel || abort_) break;
			if (got == 200 && attempt == RETRIES - 1) { // range ignored every time: can't seek in this file
				unseekable = true;
				break;
			}
			// (A CDN may answer the first request with the whole file while it
			// fills its cache, then ranges: retry.)
			platform::log("range: block %llu stopped at %zu of %zu bytes (%d %s), retrying", (unsigned long long)next, now_filled,
					block->data.size(), got, got < 0 ? err.c_str() : "");
			if (now_filled > filled) attempt = -1; // it made progress: start counting again
			usleep(300 * 1000);
		}
		threads::Lock lock(mutex_);
		w.fetching = UINT64_MAX;
		if (abort_ || !error_.empty()) break;
		if (unseekable) {
			error_ = "This server doesn't support seeking in the video";
			platform::log("range: %s", error_.c_str());
			arrived_.notify_all();
			break;
		}
		if (!done) {
			if (w.cancel) continue; // the reader moved elsewhere
			error_ = err.empty() ? "The video download stopped" : err;
			platform::log("range: %s", error_.c_str());
			arrived_.notify_all();
			break;
		}
		if (requests_ > 0 && requests_ % 32 == 0) {
			platform::log("range: %llu MB in %.0f s (%.1f MB/s now), last block %.2f s, responses start after %.0f ms on average",
					(unsigned long long)(bytes_ >> 20), platform::now() - started_, rate_ / 1048576.0, platform::now() - t0,
					response_wait_ * 1000 / requests_);
		}
		wake_.notify_all(); // another worker may be waiting for work
	}
	if (w.index == 0) platform::log("range: done after %d requests, %llu bytes", requests_, (unsigned long long)bytes_);
}
