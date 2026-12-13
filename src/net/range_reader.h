// Random access to a remote file for the video decoder: HTTP Range requests
// in 1 MiB blocks, downloaded ahead of the read position by several threads
// in parallel (servers such as archive.org limit each connection to a few
// hundred KB/s). Each thread has its own connection and a 1 MiB stack
// (libSceHttp needs it on PS4). A read far from the current window (a seek)
// cancels the downloads that are no longer useful.
//
// A block is readable while it downloads: read() returns the bytes that have
// arrived, so a demuxer that needs the first kilobytes of a block (the file's
// header, an index at its end) doesn't wait for the whole megabyte. What a
// cancelled download already brought is kept and the block resumed later. A
// seek into the middle of a block downloads it from there on (the bytes
// before the seek target would only delay the ones wanted). The file's first
// block and its last two stay in memory, because demuxers come back to them
// (the header, Matroska's cues) between seeks.
#pragma once

#include "../platform/threads.h"
#include "byte_source.h"
#include "http.h"

#include <atomic>
#include <map>
#include <memory>
#include <string>
#include <vector>

class RangeReader : public ByteSource {
public:
	RangeReader(const std::string &url, const std::vector<std::string> &headers);
	~RangeReader() override; // stops and waits for the download threads

	// Parallel connections for the readers created from now on (1-8, default
	// 4): `range_connections` in player.cfg.
	static void set_connections(int count);

	// Connects and learns the size (blocking). False on failure; see error().
	bool open() override;
	// Copies up to `len` bytes at `pos` into `buf`, waiting for the download
	// if nothing has arrived there yet. Returns the byte count (often fewer
	// than asked), 0 at the end, -1 on error or abort.
	int read(uint64_t pos, uint8_t *buf, int len) override;
	uint64_t size() const override { return size_; }
	// Makes pending and future reads return -1 (e.g. the player is closing).
	void abort() override;
	std::string error() override;
	bool progress(Progress &out) override;

private:
	static const int MAX_WORKERS = 8;
	struct Worker {
		RangeReader *reader;
		int index;
		std::atomic<bool> cancel{ false };
		uint64_t fetching = UINT64_MAX; // guarded by mutex_
	};
	// `data` has its full size from the start and is never reallocated; the
	// bytes [start, filled) have arrived and don't change any more. `start`
	// is above 0 for a block first read in its middle (a seek).
	struct Block {
		std::vector<uint8_t> data;
		size_t start = 0;
		size_t filled = 0; // guarded by mutex_
		bool complete() const { return filled == data.size(); } // nothing left to download
	};

	static void *thread_entry(void *worker);
	void download_loop(Worker &w);
	bool in_window(uint64_t block) const;
	bool kept(uint64_t block) const;
	bool taken(uint64_t block) const;
	void fail(const std::string &message);
	void sample_rate(double now);

	std::string url_; // after open(): the final URL (redirects resolved)
	std::vector<std::string> headers_;
	std::atomic<uint64_t> size_{ 0 };
	int workers_count_;

	threads::Mutex mutex_;
	threads::CondVar wake_;    // download threads: new read position, abort
	threads::CondVar arrived_; // readers: bytes arrived, open finished, error
	std::map<uint64_t, std::shared_ptr<Block>> blocks_;
	uint64_t want_ = 0;         // block the reader needs (window start)
	uint64_t read_pos_ = 0;     // where the next read is expected
	uint64_t blocks_total_ = 0;
	bool opened_ = false;
	std::string error_;
	Worker workers_[MAX_WORKERS];
	std::atomic<bool> abort_{ false };
	std::atomic<int> running_{ 0 };
	int requests_ = 0;
	uint64_t bytes_ = 0;
	double started_ = 0;
	double response_wait_ = 0; // summed over requests_
	// Download speed, measured over the stretches where no worker idled.
	double rate_ = 0, rate_from_ = 0;
	uint64_t rate_bytes_ = 0;
	bool rate_idle_ = false;
};
