// libSceVideodec2 (the PS4's H.264 / HEVC decoder) behind Vdec2Decoder. See
// vdec2.h and vdec2_api.h. Nothing is linked: the library is loaded and its
// functions resolved at run time, so a console without it (or a mistaken
// declaration) only costs a log line and software decoding.
//
// Tuning knobs, as `key=value` lines in /data/stremio_ps4/player.cfg, for
// trying things on the console without a rebuild:
//   vdec2_pipe, vdec2_queue   compute pipe / queue id (the defaults are tried
//                             first, then a few others)
//   vdec2_depth               decode pipeline depth to start from (default 3; shallower
//                             until the memory fits)
//   vdec2_dpb                 max DPB frames (default: the stream's SPS; else 16 up
//                             to 1080p, 6 above: memory scales with it)
//   vdec2_buffers             frame buffers handed to the decoder (default: depth + 1)
//   vdec2_priority            decoder thread priority (default 700; -1 = library default)
//   vdec2_affinity            CPU affinity mask, hex (default 3f)
//   vdec2_resource            resourceType (default 0)
//   vdec2_hevc_type           codecType for HEVC (default 974921)
#include "vdec2.h"

#if defined(STREMIO_PS4)

#include "../platform/platform.h"
#include "hevc_sps.h"
#include "vdec2_api.h"
#include "video_player.h"

#include <orbis/Sysmodule.h>
#include <orbis/libkernel.h>

#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
}

namespace {

const int MAX_WIDTH = 4096, MAX_HEIGHT = 2304;
const size_t DIRECT_ALIGN = 64 * 1024;
const int MAX_CONSECUTIVE_ERRORS = 30; // access units the decoder rejected in a row
const int MAX_WITHOUT_OUTPUT = 64;     // access units accepted without any picture coming out

struct Library {
	bool tried = false, ok = false;
	SceVideodec2QueryComputeMemoryInfoFn query_compute = nullptr;
	SceVideodec2AllocateComputeQueueFn allocate_queue = nullptr;
	SceVideodec2ReleaseComputeQueueFn release_queue = nullptr;
	SceVideodec2QueryDecoderMemoryInfoFn query_memory = nullptr, query_memory_hevc = nullptr;
	SceVideodec2CreateDecoderFn create = nullptr, create_hevc = nullptr;
	SceVideodec2DeleteDecoderFn destroy = nullptr;
	SceVideodec2DecodeFn decode = nullptr;
	SceVideodec2FlushFn flush = nullptr;
	SceVideodec2ResetFn reset = nullptr;
	SceVideodec2GetPictureInfoFn picture_info = nullptr, picture_info_avc = nullptr;
	SceVideodec2GetHevcPictureInfoFn picture_info_hevc = nullptr;
	// One compute queue for the process: allocated on the first decoder and kept.
	SceVideodec2ComputeQueue compute_queue = nullptr;
} g_lib;

std::string hex(int32_t code) {
	char buf[16];
	snprintf(buf, sizeof(buf), "0x%08X", (uint32_t)code);
	return buf;
}

long config_number(const char *key, long fallback, int base = 10) {
	const std::string v = VideoPlayer::config_value(key);
	if (v.empty()) return fallback;
	char *end = nullptr;
	const long n = strtol(v.c_str(), &end, base);
	return end && *end == '\0' ? n : fallback;
}

// --- Direct memory ----------------------------------------------------------------------
// The decoder's memory must be direct memory (physically contiguous pieces,
// GPU-visible). Homebrew gets a small budget of it and Piglet reserves 384 MB
// at start, so a block is built from whatever free pieces there are, mapped
// one after another into a reserved virtual range.

extern "C" int32_t available_direct_memory(off_t start, off_t end, size_t alignment, off_t *start_out,
		size_t *size_out) __asm__("sceKernelAvailableDirectMemorySize");
const int MAP_FIXED_FLAG = 0x10;
const size_t MIN_PIECE = 1024 * 1024;

using Block = Vdec2Decoder::Buffer;

void free_block(Block &b) {
	if (b.heap) {
		free(b.addr);
	} else if (b.addr) {
		sceKernelMunmap(b.addr, b.size);
		for (const auto &p : b.pieces) sceKernelReleaseDirectMemory((off_t)p.first, p.second);
	}
	b.addr = nullptr;
	b.pieces.clear();
	b.reserved = b.heap = false;
}

// Allocates `size` bytes of direct memory of `type` (WB_ONION / WC_GARLIC)
// as one virtual range.
bool alloc_block(Block &b, size_t size, int type, const char *what) {
	const int prot = ORBIS_KERNEL_PROT_CPU_RW | ORBIS_KERNEL_PROT_GPU_RW;
	const off_t total = (off_t)sceKernelGetDirectMemorySize();
	b.size = (size + DIRECT_ALIGN - 1) / DIRECT_ALIGN * DIRECT_ALIGN;
	b.pieces.clear();
	// One piece when there is one that large.
	off_t phys = 0;
	if (sceKernelAllocateDirectMemory(0, total, b.size, DIRECT_ALIGN, type, &phys) == 0) {
		void *addr = nullptr;
		const int rc = sceKernelMapDirectMemory(&addr, b.size, prot, 0, phys, DIRECT_ALIGN);
		if (rc != 0) {
			platform::log("vdec2: %s: sceKernelMapDirectMemory(%zu) -> %s", what, b.size, hex(rc).c_str());
			sceKernelReleaseDirectMemory(phys, b.size);
			return false;
		}
		b.addr = addr;
		b.pieces.push_back({ (int64_t)phys, b.size });
		return true;
	}
	// Otherwise the largest free pieces, mapped back to back.
	void *base = nullptr;
	int rc = sceKernelReserveVirtualRange(&base, b.size, 0, DIRECT_ALIGN);
	if (rc != 0 || !base) {
		platform::log("vdec2: %s: sceKernelReserveVirtualRange(%zu) -> %s", what, b.size, hex(rc).c_str());
		return false;
	}
	b.addr = base;
	b.reserved = true;
	size_t done = 0;
	while (done < b.size) {
		off_t at = 0;
		size_t avail = 0;
		if (available_direct_memory(0, total, DIRECT_ALIGN, &at, &avail) != 0 || avail < MIN_PIECE) {
			platform::log("vdec2: %s: %zu of %zu bytes placed, largest free piece %zu", what, done, b.size, avail);
			free_block(b);
			return false;
		}
		const size_t piece = std::min(avail / DIRECT_ALIGN * DIRECT_ALIGN, b.size - done);
		rc = sceKernelAllocateDirectMemory(at, at + (off_t)avail, piece, DIRECT_ALIGN, type, &phys);
		if (rc != 0) {
			platform::log("vdec2: %s: sceKernelAllocateDirectMemory(%zu in a %zu piece) -> %s", what, piece, avail, hex(rc).c_str());
			free_block(b);
			return false;
		}
		void *where = (uint8_t *)base + done;
		rc = sceKernelMapDirectMemory(&where, piece, prot, MAP_FIXED_FLAG, phys, DIRECT_ALIGN);
		if (rc != 0 || where != (uint8_t *)base + done) {
			platform::log("vdec2: %s: fixed sceKernelMapDirectMemory(%zu at +%zu) -> %s", what, piece, done, hex(rc).c_str());
			sceKernelReleaseDirectMemory(phys, piece);
			free_block(b);
			return false;
		}
		b.pieces.push_back({ (int64_t)phys, piece });
		done += piece;
	}
	platform::log("vdec2: %s: %zu bytes in %zu pieces", what, b.size, b.pieces.size());
	return true;
}

// --- Library ------------------------------------------------------------------------------

bool resolve(int handle, const char *name, void **fn, bool required, std::string &why) {
	*fn = nullptr;
	const int rc = sceKernelDlsym(handle, name, fn);
	if (rc != 0 || !*fn) {
		*fn = nullptr;
		if (required) why = std::string(name) + " isn't in libSceVideodec2 (" + hex(rc) + ")";
		platform::log("vdec2: %s%s", name, required ? " MISSING" : " not available (optional)");
		return !required;
	}
	return true;
}

bool load_library(std::string &why) {
	if (g_lib.tried) {
		if (!g_lib.ok) why = "libSceVideodec2 isn't available (see the log)";
		return g_lib.ok;
	}
	g_lib.tried = true;
	// The decoders dispatch GPU work through libSceGnmDriver, which a Piglet
	// app doesn't have loaded (same as AvPlayer's decoder).
	if (!platform::load_gnm_driver()) {
		why = "libSceGnmDriver couldn't be loaded";
		return false;
	}
	platform::log("vdec2: load VideoOut module -> %s", hex(sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_VIDEO_OUT)).c_str());
	platform::log("vdec2: sceSysmoduleLoadModule(VIDEODEC2) -> %s", hex(sceSysmoduleLoadModule(ORBIS_SYSMODULE_VIDEODEC2)).c_str());
	const std::string path = std::string("/") + sceKernelGetFsSandboxRandomWord() + "/common/lib/libSceVideodec2.sprx";
	int handle = (int)sceKernelLoadStartModule(path.c_str(), 0, nullptr, 0, nullptr, nullptr);
	platform::log("vdec2: load %s -> %s", path.c_str(), hex(handle).c_str());
	if (handle < 0) {
		handle = (int)sceKernelLoadStartModule("/system/common/lib/libSceVideodec2.sprx", 0, nullptr, 0, nullptr, nullptr);
		platform::log("vdec2: load /system/common/lib/libSceVideodec2.sprx -> %s", hex(handle).c_str());
	}
	if (handle < 0) {
		why = "libSceVideodec2 couldn't be loaded (" + hex(handle) + ")";
		return false;
	}
	bool ok = true;
	ok &= resolve(handle, "sceVideodec2QueryComputeMemoryInfo", (void **)&g_lib.query_compute, true, why);
	ok &= resolve(handle, "sceVideodec2AllocateComputeQueue", (void **)&g_lib.allocate_queue, true, why);
	ok &= resolve(handle, "sceVideodec2ReleaseComputeQueue", (void **)&g_lib.release_queue, true, why);
	ok &= resolve(handle, "sceVideodec2QueryDecoderMemoryInfo", (void **)&g_lib.query_memory, true, why);
	ok &= resolve(handle, "sceVideodec2CreateDecoder", (void **)&g_lib.create, true, why);
	ok &= resolve(handle, "sceVideodec2DeleteDecoder", (void **)&g_lib.destroy, true, why);
	ok &= resolve(handle, "sceVideodec2Decode", (void **)&g_lib.decode, true, why);
	ok &= resolve(handle, "sceVideodec2Flush", (void **)&g_lib.flush, true, why);
	ok &= resolve(handle, "sceVideodec2Reset", (void **)&g_lib.reset, true, why);
	ok &= resolve(handle, "sceVideodec2GetPictureInfo", (void **)&g_lib.picture_info, true, why);
	resolve(handle, "sceVideodec2QueryHevcDecoderMemoryInfo", (void **)&g_lib.query_memory_hevc, false, why);
	resolve(handle, "sceVideodec2CreateHevcDecoder", (void **)&g_lib.create_hevc, false, why);
	resolve(handle, "sceVideodec2GetAvcPictureInfo", (void **)&g_lib.picture_info_avc, false, why);
	resolve(handle, "sceVideodec2GetHevcPictureInfo", (void **)&g_lib.picture_info_hevc, false, why);
	g_lib.ok = ok;
	return ok;
}

// The compute queue the decoders run their GPU work on. Which pipe / queue
// ids a Piglet app may use isn't documented: the configured one is tried
// first, then a few others.
bool ensure_compute_queue(std::string &why) {
	if (g_lib.compute_queue) return true;
	SceVideodec2ComputeMemoryInfo mem;
	memset(&mem, 0, sizeof(mem));
	mem.thisSize = sizeof(mem);
	int rc = g_lib.query_compute(&mem);
	if (rc != 0) {
		why = "sceVideodec2QueryComputeMemoryInfo failed (" + hex(rc) + ")";
		return false;
	}
	platform::log("vdec2: compute queue needs %llu bytes", (unsigned long long)mem.cpuGpuMemorySize);
	static Block memory; // kept with the queue
	if (!alloc_block(memory, (size_t)std::max<uint64_t>(mem.cpuGpuMemorySize, 1), ORBIS_KERNEL_WB_ONION, "compute queue")) {
		why = "no memory for the decoder's compute queue";
		return false;
	}
	mem.cpuGpuMemory = memory.addr;
	const long cfg_pipe = config_number("vdec2_pipe", -1), cfg_queue = config_number("vdec2_queue", -1);
	std::vector<std::pair<int, int>> candidates;
	if (cfg_pipe >= 0) candidates.push_back({ (int)cfg_pipe, cfg_queue >= 0 ? (int)cfg_queue : 0 });
	for (int pipe : { 1, 2, 3, 4, 0 }) {
		for (int queue : { 0, 1 }) candidates.push_back({ pipe, queue });
	}
	for (const auto &c : candidates) {
		SceVideodec2ComputeConfigInfo cfg;
		memset(&cfg, 0, sizeof(cfg));
		cfg.thisSize = sizeof(cfg);
		cfg.computePipeId = (uint16_t)c.first;
		cfg.computeQueueId = (uint16_t)c.second;
		cfg.checkMemoryType = 0;
		SceVideodec2ComputeQueue queue = nullptr;
		rc = g_lib.allocate_queue(&cfg, &mem, &queue);
		platform::log("vdec2: sceVideodec2AllocateComputeQueue(pipe %d, queue %d) -> %s", c.first, c.second, hex(rc).c_str());
		if (rc == 0 && queue) {
			g_lib.compute_queue = queue;
			return true;
		}
	}
	free_block(memory);
	why = "the decoder's compute queue couldn't be allocated (" + hex(rc) + ")";
	return false;
}

bool is_stream_error(int32_t rc) {
	return (uint32_t)rc >= SCE_VIDEODEC2_ERROR_NEW_SEQUENCE && (uint32_t)rc <= SCE_VIDEODEC2_ERROR_INVALID_SEQUENCE;
}

} // namespace

// --- Vdec2Decoder -------------------------------------------------------------------------

std::unique_ptr<Vdec2Decoder> Vdec2Decoder::open(const AVCodecParameters &par, int time_base_num, int time_base_den,
		std::string &why) {
	if (par.codec_id != AV_CODEC_ID_H264 && par.codec_id != AV_CODEC_ID_HEVC) {
		why = std::string("the console decodes H.264 and HEVC only, not ") + avcodec_get_name(par.codec_id);
		return nullptr;
	}
	if (par.format != AV_PIX_FMT_YUV420P && par.format != AV_PIX_FMT_YUVJ420P && par.format != AV_PIX_FMT_YUV420P10LE &&
			par.format != AV_PIX_FMT_NONE) {
		why = "only 8- and 10-bit 4:2:0 video is supported by the console decoder";
		return nullptr;
	}
	if (par.width <= 0 || par.height <= 0 || par.width > MAX_WIDTH || par.height > MAX_HEIGHT) {
		why = "video size " + std::to_string(par.width) + "x" + std::to_string(par.height) + " isn't supported";
		return nullptr;
	}
	if (par.field_order != AV_FIELD_UNKNOWN && par.field_order != AV_FIELD_PROGRESSIVE) {
		why = "interlaced video";
		return nullptr;
	}
	if (!load_library(why)) return nullptr;
	if (!ensure_compute_queue(why)) return nullptr;
	std::unique_ptr<Vdec2Decoder> d(new Vdec2Decoder());
	d->time_base_num_ = time_base_num;
	d->time_base_den_ = time_base_den > 0 ? time_base_den : 1;
	if (!d->create(par, why)) return nullptr;
	return d;
}

Vdec2Decoder::~Vdec2Decoder() {
	destroy();
}

bool Vdec2Decoder::create(const AVCodecParameters &par, std::string &why) {
	hevc_ = par.codec_id == AV_CODEC_ID_HEVC;
	width_ = par.width & ~1;
	height_ = par.height & ~1;
	const bool ten_bit = par.format == AV_PIX_FMT_YUV420P10LE;
	const bool big = par.width > 1920 || par.height > 1088;

	SceVideodec2DecoderConfigInfo cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.thisSize = sizeof(cfg);
	cfg.codecType = hevc_ ? (uint32_t)config_number("vdec2_hevc_type", SCE_VIDEODEC2_CODEC_TYPE_HEVC) : SCE_VIDEODEC2_CODEC_TYPE_AVC;
	// FFmpeg's profile values are the streams' own idc (HEVC: 1 Main, 2 Main
	// 10; H.264: 100 High, 110 High 10 plus flag bits above the idc).
	int profile = par.profile;
	if (profile <= 0) profile = hevc_ ? (ten_bit ? 2 : 1) : (ten_bit ? 110 : 100);
	cfg.profile = (uint32_t)(hevc_ ? profile : profile & 0xFF);
	int level = par.level;
	if (level <= 0) level = hevc_ ? (big ? 153 : 123) : (big ? 51 : 41);
	cfg.maxLevel = (uint32_t)level;
	cfg.maxFrameWidth = (par.width + 15) & ~15;
	cfg.maxFrameHeight = (par.height + 15) & ~15;
	// Memory scales with the DPB and the pipeline (tens of MB per 4K frame
	// each), so the DPB is what the stream's SPS asks for; without one, the
	// HEVC level 5.x limit of 6 above 1080p.
	int dpb = big ? 6 : 16;
	reorder_ = hevc_ ? 2 : 3;
	hevc::SpsInfo sps;
	if (hevc_ && hevc::parse_extradata(par.extradata, (size_t)std::max(0, par.extradata_size), sps)) {
		dpb = sps.max_dec_pic_buffering;
		reorder_ = std::max(sps.max_num_reorder, 1);
		platform::log("vdec2: SPS: %dx%d, %d-bit, DPB %d, reorder %d, %d sub-layer(s)", sps.width, sps.height, sps.bit_depth_luma,
				sps.max_dec_pic_buffering, sps.max_num_reorder, sps.sub_layers);
	} else if (hevc_) {
		platform::log("vdec2: no SPS in the extradata (%d bytes)", par.extradata_size);
	}
	cfg.maxDpbFrameCount = (int32_t)config_number("vdec2_dpb", dpb);
	// The pipeline depth is how many access units decode at once: at depth
	// 1 a 4K call blocks for 20-50 ms, which is too slow. It costs ~30 MB of
	// cpu+gpu memory and a frame buffer per step, so the deepest that fits
	// is chosen below.
	const long wanted_depth = std::clamp<long>(config_number("vdec2_depth", 3), 1, 8);
	cfg.decodePipelineDepth = (uint32_t)wanted_depth;
	cfg.computeQueue = g_lib.compute_queue;
	cfg.optimizeProgressiveVideo = 1;
	cfg.checkMemoryType = 0;

	SceVideodec2DecoderMemoryInfo mem;
	memset(&mem, 0, sizeof(mem));
	mem.thisSize = sizeof(mem);
	SceVideodec2QueryDecoderMemoryInfoFn query = hevc_ && g_lib.query_memory_hevc ? g_lib.query_memory_hevc : g_lib.query_memory;
	// Values the library may be picky about are tried in turn.
	std::vector<uint32_t> resources = { (uint32_t)config_number("vdec2_resource", 0), 0, 1 };
	std::vector<uint64_t> affinities = { (uint64_t)config_number("vdec2_affinity", 0x3F, 16), 0x3F, 0, 0x7F };
	std::vector<int32_t> priorities = { (int32_t)config_number("vdec2_priority", 700), 700, -1 };
	int rc = SCE_VIDEODEC2_ERROR_API_FAIL;
	bool done = false;
	for (uint32_t resource : resources) {
		for (uint64_t affinity : affinities) {
			for (int32_t priority : priorities) {
				cfg.resourceType = resource;
				cfg.cpuAffinityMask = affinity;
				cfg.cpuThreadPriority = priority;
				rc = query(&cfg, &mem);
				const bool retry = (uint32_t)rc == SCE_VIDEODEC2_ERROR_RESOURCE_TYPE ||
						(uint32_t)rc == SCE_VIDEODEC2_ERROR_AFFINITY_MASK || (uint32_t)rc == SCE_VIDEODEC2_ERROR_THREAD_PRIORITY;
				if (rc == 0 || !retry) done = true;
				if (done) break;
			}
			if (done) break;
		}
		if (done) break;
	}
	platform::log("vdec2: %s %dx%d profile %u level %u dpb %d depth %u resource %u affinity 0x%llx priority %d: "
				  "sceVideodec2QueryDecoderMemoryInfo -> %s",
			hevc_ ? "HEVC" : "H.264", cfg.maxFrameWidth, cfg.maxFrameHeight, cfg.profile, cfg.maxLevel, cfg.maxDpbFrameCount,
			cfg.decodePipelineDepth, cfg.resourceType, (unsigned long long)cfg.cpuAffinityMask, cfg.cpuThreadPriority,
			hex(rc).c_str());
	if (rc != 0) {
		why = "the console's decoder refused this video (" + hex(rc) + ")";
		return false;
	}
	// Shallower pipelines until the memory fits (the frame buffers in flight
	// are depth + 2, see below).
	size_t total, free_bytes, largest;
	platform::direct_memory(total, free_bytes, largest);
	// Every block is direct memory: the "cpu" one included (taken from the
	// heap, the decoder crashed inside its third call on FW 11.02; the GPU
	// evidently touches it). The decoder doesn't keep frame buffers across
	// calls (none was ever accepted without a picture coming out), so the
	// buffers in flight are one per pipeline step plus the one being
	// converted.
	auto needed = [&](const SceVideodec2DecoderMemoryInfo &m) {
		return (size_t)m.gpuMemorySize + (size_t)m.cpuGpuMemorySize + (size_t)m.cpuMemorySize +
				(size_t)m.maxFrameBufferSize * (cfg.decodePipelineDepth + 1);
	};
	while (needed(mem) + 8 * 1024 * 1024 > free_bytes && cfg.decodePipelineDepth > 1) {
		platform::log("vdec2: depth %u needs %zu MB, %zu MB free: trying a shallower pipeline", cfg.decodePipelineDepth,
				needed(mem) >> 20, free_bytes >> 20);
		cfg.decodePipelineDepth--;
		memset(&mem, 0, sizeof(mem));
		mem.thisSize = sizeof(mem);
		rc = query(&cfg, &mem);
		if (rc != 0) {
			why = "the console's decoder refused this video (" + hex(rc) + ")";
			return false;
		}
	}
	platform::log("vdec2: memory: cpu %llu, gpu %llu, cpu+gpu %llu, frame buffer %llu (align %u)",
			(unsigned long long)mem.cpuMemorySize, (unsigned long long)mem.gpuMemorySize,
			(unsigned long long)mem.cpuGpuMemorySize, (unsigned long long)mem.maxFrameBufferSize, mem.frameBufferAlignment);
	if (mem.maxFrameBufferSize == 0 || mem.maxFrameBufferSize > (uint64_t)256 * 1024 * 1024) {
		why = "the console's decoder reported an unusable frame size";
		return false;
	}
	frame_buffer_size_ = (size_t)mem.maxFrameBufferSize;
	frame_buffer_align_ = std::max<size_t>(mem.frameBufferAlignment, DIRECT_ALIGN);
	// For the record: what the other resource types would need.
	for (uint32_t other : { 2u, 3u }) {
		SceVideodec2DecoderConfigInfo alt = cfg;
		SceVideodec2DecoderMemoryInfo alt_mem;
		memset(&alt_mem, 0, sizeof(alt_mem));
		alt_mem.thisSize = sizeof(alt_mem);
		alt.resourceType = other;
		const int arc = query(&alt, &alt_mem);
		platform::log("vdec2: (resource type %u: %s, cpu %llu gpu %llu cpu+gpu %llu frame %llu)", other, hex(arc).c_str(),
				(unsigned long long)alt_mem.cpuMemorySize, (unsigned long long)alt_mem.gpuMemorySize,
				(unsigned long long)alt_mem.cpuGpuMemorySize, (unsigned long long)alt_mem.maxFrameBufferSize);
	}
	// Does it fit in the direct memory left (see `needed` above)?
	const size_t initial_buffers = (size_t)std::clamp<long>(config_number("vdec2_buffers", (long)cfg.decodePipelineDepth + 1), 2, 12);
	platform::direct_memory(total, free_bytes, largest);
	const size_t need = (size_t)mem.gpuMemorySize + (size_t)mem.cpuGpuMemorySize + (size_t)mem.cpuMemorySize +
			frame_buffer_size_ * initial_buffers;
	platform::log("vdec2: needs %zu MB of direct memory (depth %u, %zu frame buffers); %zu MB free in pieces of up to %zu MB (of %zu MB)",
			need >> 20, cfg.decodePipelineDepth, initial_buffers, free_bytes >> 20, largest >> 20, total >> 20);
	if (need + 8 * 1024 * 1024 > free_bytes) {
		why = "the console's decoder needs " + std::to_string(need >> 20) + " MB of memory and " +
				std::to_string(free_bytes >> 20) + " MB are free";
		return false;
	}
	if (mem.cpuMemorySize) {
		if (!alloc_block(cpu_, (size_t)mem.cpuMemorySize, ORBIS_KERNEL_WB_ONION, "cpu memory")) {
			why = "not enough memory for the console's decoder (cpu)";
			return false;
		}
		mem.cpuMemory = cpu_.addr;
	}
	if (mem.gpuMemorySize) {
		if (!alloc_block(gpu_, (size_t)mem.gpuMemorySize, ORBIS_KERNEL_WC_GARLIC, "gpu memory")) {
			why = "not enough memory for the console's decoder (gpu)";
			return false;
		}
		mem.gpuMemory = gpu_.addr;
	}
	if (mem.cpuGpuMemorySize) {
		if (!alloc_block(cpu_gpu_, (size_t)mem.cpuGpuMemorySize, ORBIS_KERNEL_WB_ONION, "cpu+gpu memory")) {
			why = "not enough memory for the console's decoder (cpu+gpu)";
			return false;
		}
		mem.cpuGpuMemory = cpu_gpu_.addr;
	}
	SceVideodec2CreateDecoderFn create = hevc_ && g_lib.create_hevc ? g_lib.create_hevc : g_lib.create;
	rc = create(&cfg, &mem, &decoder_);
	platform::log("vdec2: sceVideodec2Create%sDecoder -> %s", hevc_ && g_lib.create_hevc ? "Hevc" : "", hex(rc).c_str());
	if (rc != 0 || !decoder_) {
		decoder_ = nullptr;
		why = "the console's decoder couldn't be created (" + hex(rc) + ")";
		return false;
	}
	// Frame buffers, handed out least recently used first, so one isn't
	// given back to the decoder right after it came out of it. More are
	// added if the decoder holds on to them all.
	pool_limit_ = initial_buffers + 6;
	pool_.reserve(pool_limit_); // Buffer pointers stay valid while the pool grows
	for (size_t i = 0; i < initial_buffers; i++) {
		Buffer b;
		if (!alloc_block(b, frame_buffer_size_, ORBIS_KERNEL_WB_ONION, "frame buffer")) {
			why = "not enough memory for the decoded frames";
			return false;
		}
		pool_.push_back(std::move(b));
	}
	// MP4 / MKV carry length-prefixed NAL units and the parameter sets out
	// of band; the decoder wants an Annex B byte stream.
	const AVBitStreamFilter *filter = av_bsf_get_by_name(hevc_ ? "hevc_mp4toannexb" : "h264_mp4toannexb");
	if (!filter || av_bsf_alloc(filter, &bsf_) < 0) {
		why = "FFmpeg's Annex B filter is missing";
		return false;
	}
	avcodec_parameters_copy(bsf_->par_in, &par);
	bsf_->time_base_in.num = time_base_num_;
	bsf_->time_base_in.den = time_base_den_;
	if (av_bsf_init(bsf_) < 0) {
		why = "FFmpeg's Annex B filter couldn't start";
		return false;
	}
	output_info_size_ = sizeof(SceVideodec2OutputInfo);
	status_ = std::string(hevc_ ? "HEVC" : "H.264") + " " + std::to_string(height_) + "p \xC2\xB7 hardware";
	// Access units may be read until their picture has been output: after
	// a DPB's worth plus the pipeline they can't be.
	keep_aus_ = (size_t)cfg.maxDpbFrameCount + cfg.decodePipelineDepth + 2;
	platform::log("vdec2: ready: %s, pipeline depth %u, %zu frame buffers of %zu bytes, reorder %d, keeping %zu access units",
			status_.c_str(), cfg.decodePipelineDepth, pool_.size(), frame_buffer_size_, reorder_, keep_aus_);
	return true;
}

void Vdec2Decoder::keep_au(AVPacket *&pkt) {
	aus_.push_back(pkt);
	pkt = nullptr;
	while (aus_.size() > keep_aus_) {
		av_packet_free(&aus_.front());
		aus_.pop_front();
	}
}

// Only once the decoder can't be reading them (deleted, reset or flushed).
void Vdec2Decoder::drop_aus() {
	for (AVPacket *&p : aus_) av_packet_free(&p);
	aus_.clear();
}

void Vdec2Decoder::destroy() {
	if (bsf_) av_bsf_free(&bsf_);
	if (decoder_) {
		const int rc = g_lib.destroy(decoder_);
		platform::log("vdec2: sceVideodec2DeleteDecoder -> %s (%d pictures, %d error frames)", hex(rc).c_str(), pictures_,
				error_frames_);
		decoder_ = nullptr;
	}
	drop_aus();
	for (Buffer &b : pool_) free_block(b);
	pool_.clear();
	free_block(cpu_);
	free_block(gpu_);
	free_block(cpu_gpu_);
}

// The free frame buffer handed out longest ago, allocating one when all are
// busy. Decode thread.
Vdec2Decoder::Buffer *Vdec2Decoder::free_buffer() {
	{
		threads::Lock lock(pool_mutex_);
		Buffer *oldest = nullptr;
		for (Buffer &b : pool_) {
			if (!b.busy && (!oldest || b.last_used < oldest->last_used)) oldest = &b;
		}
		if (oldest) {
			oldest->last_used = ++hand_outs_;
			return oldest;
		}
	}
	if (pool_.size() >= pool_limit_) return nullptr;
	Buffer b;
	if (!alloc_block(b, frame_buffer_size_, ORBIS_KERNEL_WB_ONION, "frame buffer")) return nullptr;
	if (((uintptr_t)b.addr % frame_buffer_align_) != 0) { // can't happen with 64 KiB mappings
		free_block(b);
		return nullptr;
	}
	b.last_used = ++hand_outs_;
	threads::Lock lock(pool_mutex_);
	pool_.push_back(std::move(b)); // reserved: the others don't move
	platform::log("vdec2: %zu frame buffers now", pool_.size());
	return &pool_.back();
}

// A buffer may be in the converter's hands for a few milliseconds: wait for
// it rather than fail.
Vdec2Decoder::Buffer *Vdec2Decoder::wait_free_buffer() {
	for (int i = 0; i < 300; i++) {
		Buffer *b = free_buffer();
		if (b) return b;
		if (pool_.size() < pool_limit_) break; // allocation failed: no point waiting
		usleep(1000);
	}
	return nullptr;
}

void Vdec2Decoder::release_buffer(void *buffer, uint64_t ticket) {
	threads::Lock lock(pool_mutex_);
	for (Buffer &b : pool_) {
		if (b.addr == buffer && b.last_used == ticket) b.busy = false;
	}
}

void Vdec2Decoder::release_all() {
	{
		threads::Lock lock(pool_mutex_);
		for (Buffer &b : pool_) b.busy = false;
	}
	pending_pts_.clear();
	since_output_ = 0;
}

// An output picture: hands it to the player, then frees its buffer.
bool Vdec2Decoder::handle_output(const SceVideodec2OutputInfo &info, const Output &out) {
	since_output_ = 0;
	Buffer *buffer = nullptr;
	for (Buffer &b : pool_) {
		if (b.addr == info.frameBuffer) buffer = &b;
	}
	if (!buffer) {
		platform::log("vdec2: output in an unknown frame buffer %p", info.frameBuffer);
		return false;
	}
	if (info.isErrorFrame) error_frames_++;
	// The picture's timestamp: the one given with its access unit, read back
	// from the picture info when that works, else the earliest still pending
	// (output is in display order).
	int64_t pts = 0;
	bool has_pts = false;
	if (info.pictureCount > 0) {
		union {
			SceVideodec2AvcPictureInfo avc;
			SceVideodec2HevcPictureInfo hevc;
		} pic;
		memset(&pic, 0, sizeof(pic));
		int rc;
		if (hevc_) {
			pic.hevc.thisSize = sizeof(pic.hevc);
			rc = g_lib.picture_info_hevc ? g_lib.picture_info_hevc(&info, &pic.hevc) : g_lib.picture_info(&info, &pic.hevc, nullptr);
		} else {
			pic.avc.thisSize = sizeof(pic.avc);
			rc = g_lib.picture_info_avc ? g_lib.picture_info_avc(&info, &pic.avc, nullptr) : g_lib.picture_info(&info, &pic.avc, nullptr);
		}
		const uint8_t valid = hevc_ ? pic.hevc.isValid : pic.avc.isValid;
		const int64_t reported = (int64_t)(hevc_ ? pic.hevc.ptsData : pic.avc.ptsData);
		if (rc == 0 && valid) {
			auto it = pending_pts_.find(reported);
			if (it != pending_pts_.end()) {
				pts = reported;
				has_pts = true;
				pending_pts_.erase(it);
			}
		}
		if (pictures_ < 3) {
			platform::log("vdec2: picture info #%d -> %s, valid %d, pts %lld (%s; %zu pending, earliest %lld)", pictures_ + 1,
					hex(rc).c_str(), valid, (long long)reported, has_pts ? "matches an access unit" : "unmatched: using submission order",
					pending_pts_.size(), pending_pts_.empty() ? -1LL : (long long)*pending_pts_.begin());
		}
	}
	if (!has_pts && !pending_pts_.empty()) {
		pts = *pending_pts_.begin();
		has_pts = true;
		pending_pts_.erase(pending_pts_.begin());
	}
	if (has_pts) {
		// Entries older than 2 s can't be waiting for reordering: the decoder
		// dropped those access units.
		const int64_t stale = pts - (int64_t)(2.0 * time_base_den_ / time_base_num_);
		while (!pending_pts_.empty() && *pending_pts_.begin() < stale) pending_pts_.erase(pending_pts_.begin());
	}

	const uint32_t pitch_px = info.framePitch ? info.framePitch : info.frameWidth;
	size_t pitch_bytes = output_info_size_ == sizeof(SceVideodec2OutputInfo) && info.framePitchInBytes ? info.framePitchInBytes : pitch_px;
	if (pitch_bytes < pitch_px) pitch_bytes = pitch_px;
	HwPicture p;
	p.buffer = buffer->addr;
	p.ticket = buffer->last_used;
	p.sixteen_bit = pitch_bytes >= (size_t)pitch_px * 2;
	// An older output info has no byte pitch: a picture twice the NV12 size
	// is 16-bit samples.
	if (!p.sixteen_bit && info.frameBufferSize >= (uint64_t)pitch_px * info.frameHeight * 3) {
		p.sixteen_bit = true;
		pitch_bytes = (size_t)pitch_px * 2;
	}
	p.pitch_bytes = pitch_bytes;
	p.width = std::min<int>(width_, (int)info.frameWidth) & ~1;
	p.height = std::min<int>(height_, (int)info.frameHeight) & ~1;
	p.y = (const uint8_t *)info.frameBuffer;
	p.uv = p.y + pitch_bytes * info.frameHeight;
	p.pts = pts;
	p.has_pts = has_pts;
	if (p.sixteen_bit) {
		// Where the sample sits in the word: in the high bits (P010: even
		// black is 64 << 6 = 4096) or the low bits (10-bit: all words below
		// 1024, 12-bit: below 4096). Decided on the first picture.
		if (sample_shift_ == 0) {
			uint16_t peak = 0;
			for (int row = 0; row < std::min(p.height, 16); row++) {
				const uint16_t *w = (const uint16_t *)(p.y + (size_t)row * pitch_bytes);
				for (int col = 0; col < p.width; col++) peak = std::max(peak, w[col]);
			}
			sample_shift_ = peak < 1024 ? 2 : peak < 4096 ? 4 : 8;
			platform::log("vdec2: 16-bit samples peak at %u: %d-bit values in the %s bits", peak,
					sample_shift_ == 8 ? 16 : sample_shift_ + 8, sample_shift_ == 8 ? "high" : "low");
		}
		p.sample_shift = sample_shift_;
	}
	if (!logged_first_) {
		logged_first_ = true;
		platform::log("vdec2: first picture: %ux%u, pitch %u px / %zu bytes, format %u, %llu bytes%s, shown %dx%d",
				info.frameWidth, info.frameHeight, pitch_px, pitch_bytes, info.frameFormat, (unsigned long long)info.frameBufferSize,
				p.sixteen_bit ? ", 16-bit" : "", p.width, p.height);
	}
	// A picture must fit in its buffer, or the layout isn't what's assumed.
	const size_t needed = pitch_bytes * (size_t)info.frameHeight * 3 / 2;
	if (p.width <= 0 || p.height <= 0 || needed > buffer->size) {
		platform::log("vdec2: picture layout doesn't fit its buffer (%zu > %zu)", needed, buffer->size);
		return false;
	}
	pictures_++;
	if (pictures_ <= 3) platform::log("vdec2: picture #%d: %dx%d pts %lld -> handed over", pictures_, p.width, p.height, (long long)pts);
	// The player releases the buffer once the picture is converted.
	{
		threads::Lock lock(pool_mutex_);
		buffer->busy = true;
	}
	out(p);
	return true;
}

bool Vdec2Decoder::decode_au(const uint8_t *data, size_t size, int64_t pts, int64_t dts, const Output &out) {
	Buffer *buffer = wait_free_buffer();
	if (!buffer) {
		platform::log("vdec2: all %zu frame buffers are in use", pool_.size());
		return false;
	}
	SceVideodec2InputData in;
	memset(&in, 0, sizeof(in));
	in.thisSize = sizeof(in);
	in.auData = (void *)data;
	in.auSize = size;
	in.ptsData = (uint64_t)pts;
	in.dtsData = (uint64_t)(dts == AV_NOPTS_VALUE ? pts : dts);
	SceVideodec2FrameBuffer fb;
	memset(&fb, 0, sizeof(fb));
	fb.thisSize = sizeof(fb);
	fb.frameBuffer = buffer->addr;
	fb.frameBufferSize = buffer->size;
	SceVideodec2OutputInfo info;
	memset(&info, 0, sizeof(info));
	info.thisSize = output_info_size_;
	if (pts != AV_NOPTS_VALUE) pending_pts_.insert(pts);
	// Breadcrumbs for the first calls: a crash inside the library leaves the
	// last line in the log (it's flushed per line).
	const bool trace = submitted_ < 3;
	if (trace) platform::log("vdec2: decode #%d: %zu bytes, pts %lld, buffer %p", submitted_, size, (long long)pts, buffer->addr);
	submitted_++;
	int rc = g_lib.decode(decoder_, &in, &fb, &info);
	if (trace) {
		platform::log("vdec2: decode #%d -> %s, accepted %d, valid %d, error frame %d, pictures %u, %ux%u pitch %u, buffer %p",
				submitted_ - 1, hex(rc).c_str(), fb.isAccepted, info.isValid, info.isErrorFrame, info.pictureCount, info.frameWidth,
				info.frameHeight, info.framePitch, info.frameBuffer);
	}
	if ((uint32_t)rc == SCE_VIDEODEC2_ERROR_STRUCT_SIZE && output_info_size_ == sizeof(SceVideodec2OutputInfo)) {
		// An older library: the output info without frameFormat / framePitchInBytes.
		output_info_size_ = 0x30;
		memset(&info, 0, sizeof(info));
		info.thisSize = output_info_size_;
		platform::log("vdec2: retrying with the 0x30 output info");
		rc = g_lib.decode(decoder_, &in, &fb, &info);
	}
	if (fb.isAccepted) {
		threads::Lock lock(pool_mutex_);
		buffer->busy = true;
	}
	if (rc != 0) {
		if (!fb.isAccepted && pts != AV_NOPTS_VALUE) {
			auto it = pending_pts_.find(pts);
			if (it != pending_pts_.end()) pending_pts_.erase(it);
		}
		consecutive_errors_++;
		if (consecutive_errors_ <= 3 || consecutive_errors_ % 100 == 0) {
			platform::log("vdec2: sceVideodec2Decode -> %s (%d in a row, %zu bytes)", hex(rc).c_str(), consecutive_errors_, size);
		}
		if (!is_stream_error(rc) || consecutive_errors_ >= MAX_CONSECUTIVE_ERRORS) return false;
	} else {
		consecutive_errors_ = 0;
	}
	if (info.isValid && info.frameBuffer) {
		if (!handle_output(info, out)) return false;
	} else if (++since_output_ > MAX_WITHOUT_OUTPUT) {
		platform::log("vdec2: no picture after %d access units", since_output_);
		return false;
	}
	return true;
}

bool Vdec2Decoder::decode(const AVPacket *pkt, const Output &out) {
	if (!decoder_ || !bsf_) return false;
	AVPacket *copy = av_packet_clone(pkt);
	if (!copy) return false;
	int rc = av_bsf_send_packet(bsf_, copy); // takes the reference
	av_packet_free(&copy);
	if (rc < 0) {
		platform::log("vdec2: bitstream filter refused a packet (%d)", rc);
		return false;
	}
	bool ok = true;
	for (;;) {
		AVPacket *filtered = av_packet_alloc();
		if (!filtered || av_bsf_receive_packet(bsf_, filtered) != 0) {
			av_packet_free(&filtered);
			break;
		}
		if (filtered->size > 0) ok = decode_au(filtered->data, (size_t)filtered->size, filtered->pts, filtered->dts, out);
		keep_au(filtered); // the decoder may still read it
		if (!ok) break;
	}
	return ok;
}

bool Vdec2Decoder::flush(const Output &out) {
	if (!decoder_ || !bsf_) return false;
	// What the bitstream filter still holds, then the decoder's own pictures.
	av_bsf_send_packet(bsf_, nullptr);
	bool ok = true;
	for (;;) {
		AVPacket *filtered = av_packet_alloc();
		if (!filtered || av_bsf_receive_packet(bsf_, filtered) != 0) {
			av_packet_free(&filtered);
			break;
		}
		if (filtered->size > 0) ok = decode_au(filtered->data, (size_t)filtered->size, filtered->pts, filtered->dts, out);
		keep_au(filtered);
		if (!ok) break;
	}
	for (size_t i = 0; ok && i < pool_limit_ + 8; i++) {
		Buffer *buffer = free_buffer();
		if (!buffer) break;
		SceVideodec2FrameBuffer fb;
		memset(&fb, 0, sizeof(fb));
		fb.thisSize = sizeof(fb);
		fb.frameBuffer = buffer->addr;
		fb.frameBufferSize = buffer->size;
		SceVideodec2OutputInfo info;
		memset(&info, 0, sizeof(info));
		info.thisSize = output_info_size_;
		const int rc = g_lib.flush(decoder_, &fb, &info);
		if (fb.isAccepted) {
			threads::Lock lock(pool_mutex_);
			buffer->busy = true;
		}
		if (rc != 0) {
			platform::log("vdec2: sceVideodec2Flush -> %s", hex(rc).c_str());
			break;
		}
		if (!info.isValid || !info.frameBuffer) break;
		ok = handle_output(info, out);
	}
	av_bsf_flush(bsf_);
	pending_pts_.clear();
	since_output_ = 0;
	drop_aus(); // the pipeline has run dry
	return ok;
}

void Vdec2Decoder::reset() {
	if (!decoder_) return;
	if (bsf_) av_bsf_flush(bsf_);
	const int rc = g_lib.reset(decoder_);
	if (rc != 0) platform::log("vdec2: sceVideodec2Reset -> %s", hex(rc).c_str());
	release_all();
	drop_aus();
	consecutive_errors_ = 0;
}

#endif
