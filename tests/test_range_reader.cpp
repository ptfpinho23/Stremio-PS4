// The HTTP range reader against a fake server (an in-memory file): reading
// while a block downloads, resuming broken downloads, the kept ends of the
// file, servers that ignore ranges.
#include "test.h"

#include "../src/net/range_reader.h"

#include <unistd.h>

#include <atomic>
#include <cstring>
#include <mutex>

namespace {

const uint64_t MB = 1024 * 1024;

struct FakeServer {
	std::vector<uint8_t> file;
	std::mutex mutex;
	std::vector<std::pair<uint64_t, uint64_t>> requests; // [start, end] of each range request
	std::atomic<uint64_t> hold_after{ UINT64_MAX };      // bodies stop here until released (bytes into the request)
	std::atomic<uint64_t> break_at{ UINT64_MAX };        // the first request crossing this file offset fails there, once
	std::atomic<bool> ignore_ranges{ false };            // always answers 200 with the whole file

	void reset(size_t size) {
		file.resize(size);
		uint32_t x = 12345;
		for (uint8_t &b : file) {
			x = x * 1664525u + 1013904223u;
			b = (uint8_t)(x >> 24);
		}
		std::lock_guard<std::mutex> lock(mutex);
		requests.clear();
		hold_after = UINT64_MAX;
		break_at = UINT64_MAX;
		ignore_ranges = false;
	}
	int count_from(uint64_t start) { return count_in(start, start + 1); }
	// Requests starting in [from, to).
	int count_in(uint64_t from, uint64_t to) {
		std::lock_guard<std::mutex> lock(mutex);
		int n = 0;
		for (const auto &r : requests) n += r.first >= from && r.first < to;
		return n;
	}
} server;

class FakeRange : public http::RangeConnection {
public:
	int fetch(uint64_t start, uint64_t end, std::vector<uint8_t> &out, uint64_t *total, const std::atomic<bool> &cancel,
			std::string &error, const Sink *sink) override {
		out.clear();
		if (total) *total = server.file.size();
		if (!sink) { // the size probe
			out.push_back(server.file[start]);
			return 206;
		}
		{
			std::lock_guard<std::mutex> lock(server.mutex);
			server.requests.push_back({ start, end });
		}
		if (server.ignore_ranges && start != 0) return 200;
		const size_t piece = 16 * 1024;
		for (uint64_t at = start; at <= end;) {
			while (at - start >= server.hold_after && !cancel) usleep(1000);
			if (cancel) {
				error = "cancelled";
				return -1;
			}
			size_t n = (size_t)std::min<uint64_t>(piece, end - at + 1);
			const uint64_t stop = server.break_at;
			if (at <= stop && stop < at + n) {
				server.break_at = UINT64_MAX;
				if (stop > at) (*sink)(server.file.data() + at, (size_t)(stop - at));
				error = "connection reset";
				return -1;
			}
			(*sink)(server.file.data() + at, n);
			at += n;
		}
		return server.ignore_ranges ? 200 : 206;
	}
	std::string url() const override { return "https://cdn.example/video.mkv"; }
};

// Reads [pos, pos + len) fully; false if the reader fails.
bool read_all(RangeReader &r, uint64_t pos, size_t len, std::vector<uint8_t> &out) {
	out.resize(len);
	size_t got = 0;
	while (got < len) {
		const int n = r.read(pos + got, out.data() + got, (int)std::min<size_t>(len - got, 300 * 1000));
		if (n <= 0) return false;
		got += (size_t)n;
	}
	return true;
}

bool same(const std::vector<uint8_t> &got, uint64_t pos) {
	return pos + got.size() <= server.file.size() && memcmp(got.data(), server.file.data() + pos, got.size()) == 0;
}

} // namespace

std::unique_ptr<http::RangeConnection> http::open_range(const std::string &, const std::vector<std::string> &) {
	return std::unique_ptr<http::RangeConnection>(new FakeRange());
}

TEST(range_reader_reads_the_file) {
	server.reset(5 * MB + 12345);
	RangeReader r("https://cdn.example/video.mkv", {});
	CHECK(r.open());
	CHECK_EQ(r.size(), (uint64_t)server.file.size());
	std::vector<uint8_t> got;
	CHECK(read_all(r, 0, server.file.size(), got));
	CHECK(same(got, 0));
	uint8_t byte;
	CHECK_EQ(r.read(server.file.size(), &byte, 1), 0); // the end
	// A seek back into the middle of a block, across a block boundary.
	CHECK(read_all(r, 3 * MB - 1000, 5000, got));
	CHECK(same(got, 3 * MB - 1000));
}

TEST(range_reader_reads_while_a_block_downloads) {
	server.reset(4 * MB);
	server.hold_after = 64 * 1024; // every response stalls after 64 KB
	RangeReader r("https://cdn.example/video.mkv", {});
	CHECK(r.open());
	std::vector<uint8_t> got;
	CHECK(read_all(r, 0, 40 * 1000, got)); // would hang if it waited for the whole block
	CHECK(same(got, 0));
	ByteSource::Progress p;
	CHECK(r.progress(p));
	CHECK(p.buffered >= 24 * 1024 && p.buffered < MB);
	CHECK(!p.complete);
	server.hold_after = UINT64_MAX;
	CHECK(read_all(r, 0, 4 * MB, got));
	CHECK(same(got, 0));
	for (int i = 0; i < 2000 && !(r.progress(p) && p.complete); i++) usleep(1000);
	CHECK(p.complete); // the end of the file is buffered
}

TEST(range_reader_keeps_the_ends_of_the_file) {
	server.reset(60 * MB + 777); // larger than the window
	RangeReader r("https://cdn.example/video.mkv", {});
	CHECK(r.open());
	std::vector<uint8_t> got;
	// A demuxer's opening moves: the header, the index at the end, the header
	// again, a seek into the middle, the index again.
	CHECK(read_all(r, 0, 100 * 1000, got));
	CHECK(same(got, 0));
	CHECK(read_all(r, 60 * MB - 5000, 5777, got));
	CHECK(same(got, 60 * MB - 5000));
	CHECK(read_all(r, 50 * 1000, 20 * 1000, got));
	CHECK(same(got, 50 * 1000));
	CHECK(read_all(r, 30 * MB + 5, 2 * MB, got));
	CHECK(same(got, 30 * MB + 5));
	CHECK(read_all(r, 60 * MB - 5000, 5777, got));
	CHECK(same(got, 60 * MB - 5000));
	CHECK(read_all(r, 0, 100 * 1000, got));
	CHECK(same(got, 0));
	CHECK_EQ(server.count_from(0), 1); // the header was downloaded once
	// ...and so was the index, from where it was first read rather than from
	// the start of its block.
	CHECK_EQ(server.count_in(59 * MB, 60 * MB), 1);
	CHECK_EQ(server.count_from(60 * MB - 8192), 1);
	CHECK_EQ(server.count_from(60 * MB), 1);
	// The seek into the middle started at its block's first byte (5 bytes in).
	CHECK_EQ(server.count_from(30 * MB), 1);
}

TEST(range_reader_seeks_into_the_middle_of_a_block) {
	server.reset(40 * MB);
	server.hold_after = 128 * 1024; // every response stalls after 128 KB
	RangeReader r("https://cdn.example/video.mkv", {});
	CHECK(r.open());
	std::vector<uint8_t> got;
	// 900 KB into block 20: the download starts there, not 900 KB earlier
	// (which would never arrive, here).
	CHECK(read_all(r, 20 * MB + 900 * 1000, 100 * 1000, got));
	CHECK(same(got, 20 * MB + 900 * 1000));
	CHECK_EQ(server.count_from(20 * MB), 0);
	server.hold_after = UINT64_MAX;
	// On through the following blocks.
	CHECK(read_all(r, 20 * MB + 1000 * 1000, 3 * MB, got));
	CHECK(same(got, 20 * MB + 1000 * 1000));
	// A little back, before the part that was downloaded: the block again.
	CHECK(read_all(r, 20 * MB + 100 * 1000, 2 * MB, got));
	CHECK(same(got, 20 * MB + 100 * 1000));
	// And all the way through it from the block before.
	CHECK(read_all(r, 19 * MB + 5, 3 * MB, got));
	CHECK(same(got, 19 * MB + 5));
}

TEST(range_reader_resumes_a_broken_download) {
	server.reset(3 * MB);
	server.break_at = MB + 300 * 1000;
	RangeReader r("https://cdn.example/video.mkv", {});
	CHECK(r.open());
	std::vector<uint8_t> got;
	CHECK(read_all(r, 0, 3 * MB, got));
	CHECK(same(got, 0));
	CHECK_EQ(server.count_from(MB + 300 * 1000), 1); // the rest of the block, not the block again
	CHECK_EQ(server.count_from(MB), 1);
}

TEST(range_reader_reports_a_server_without_ranges) {
	server.reset(3 * MB);
	server.ignore_ranges = true;
	RangeReader r("https://cdn.example/video.mkv", {});
	CHECK(r.open());
	std::vector<uint8_t> got;
	CHECK(read_all(r, 0, 1000, got)); // the start of the file is what a 200 carries
	CHECK(same(got, 0));
	CHECK(!read_all(r, 2 * MB, 1000, got));
	CHECK(r.error().find("seeking") != std::string::npos);
}
