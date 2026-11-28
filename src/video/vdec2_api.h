// libSceVideodec2 declarations for OpenOrbis: the PS4's H.264 / HEVC decoder
// for applications (a CPU + GPU-compute decoder: libSceVdecSavc2 and
// libSceVdecShevc under the hood, dispatching through libSceGnmDriver).
//
// OpenOrbis' include/orbis/Videodec2.h only declares `void f()` stubs, so the
// real types are declared here. The layouts follow the shadPS4 emulator's
// reimplementation (src/core/libraries/videodec/videodec2.h, GPL-2.0, derived
// from how retail games call the library), with every struct size checked.
// Confirmed on a PS4 Slim, FW 11.02: the config / memory / input / output /
// frame-buffer structs, the HEVC codec type, the AVC and HEVC picture info
// (ptsData comes back as given) and the error codes seen (0x811D0203,
// 0x811D0111). vdec2.cpp still treats every call as fallible and falls
// back to software. The functions are resolved at run time with
// sceKernelDlsym, so nothing is linked against the library.

#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void *SceVideodec2Decoder;
typedef void *SceVideodec2ComputeQueue;

// codecType                                                          VERIFY
#define SCE_VIDEODEC2_CODEC_TYPE_AVC 1u
#define SCE_VIDEODEC2_CODEC_TYPE_HEVC 974921u // 0x000EE049, as shadPS4 lists it

typedef struct SceVideodec2DecoderConfigInfo {
	uint64_t thisSize;
	uint32_t resourceType;
	uint32_t codecType;
	uint32_t profile;
	uint32_t maxLevel;
	int32_t maxFrameWidth;
	int32_t maxFrameHeight;
	int32_t maxDpbFrameCount;
	uint32_t decodePipelineDepth; // 1..8
	SceVideodec2ComputeQueue computeQueue;
	uint64_t cpuAffinityMask;
	int32_t cpuThreadPriority; // -1 = default, else 256..767
	uint8_t optimizeProgressiveVideo;
	uint8_t checkMemoryType;
	uint8_t reserved0;
	uint8_t reserved1;
	void *extraConfigInfo;
} SceVideodec2DecoderConfigInfo;

typedef struct SceVideodec2DecoderMemoryInfo {
	uint64_t thisSize;
	uint64_t cpuMemorySize;
	void *cpuMemory;
	uint64_t gpuMemorySize;
	void *gpuMemory;
	uint64_t cpuGpuMemorySize;
	void *cpuGpuMemory;
	uint64_t maxFrameBufferSize; // a decoded picture plus its picture info
	uint32_t frameBufferAlignment;
	uint32_t reserved0;
} SceVideodec2DecoderMemoryInfo;

typedef struct SceVideodec2InputData {
	uint64_t thisSize;
	void *auData; // one access unit, Annex B byte stream
	uint64_t auSize;
	uint64_t ptsData;      // returned in the picture info
	uint64_t dtsData;
	uint64_t attachedData;
} SceVideodec2InputData;

typedef struct SceVideodec2OutputInfo {
	uint64_t thisSize; // 0x30 (older) or 0x38 (with frameFormat / framePitchInBytes)
	uint8_t isValid;
	uint8_t isErrorFrame;
	uint8_t pictureCount;
	uint32_t codecType;
	uint32_t frameWidth;  // coded size: width aligned to 16, pitch to 64, height to 16
	uint32_t framePitch;
	uint32_t frameHeight;
	void *frameBuffer;
	uint64_t frameBufferSize; // the picture: pitch * height * 3 / 2 for NV12
	uint32_t frameFormat;
	uint32_t framePitchInBytes;
} SceVideodec2OutputInfo;

typedef struct SceVideodec2FrameBuffer {
	uint64_t thisSize;
	void *frameBuffer;
	uint64_t frameBufferSize;
	uint8_t isAccepted; // set by the decoder: it keeps the buffer until it is output
} SceVideodec2FrameBuffer;

typedef struct SceVideodec2ComputeMemoryInfo {
	uint64_t thisSize;
	uint64_t cpuGpuMemorySize;
	void *cpuGpuMemory;
} SceVideodec2ComputeMemoryInfo;

typedef struct SceVideodec2ComputeConfigInfo {
	uint64_t thisSize;
	uint16_t computePipeId;  // 0..4 accepted by shadPS4
	uint16_t computeQueueId; // 0..7
	uint8_t checkMemoryType;
	uint8_t reserved0;
	uint16_t reserved1;
} SceVideodec2ComputeConfigInfo;

// Picture information of an output frame (sceVideodec2Get*PictureInfo). Only
// the common head (ptsData) and the crop offsets are used here.
typedef struct SceVideodec2AvcPictureInfo {
	uint64_t thisSize;
	uint8_t isValid;
	uint64_t ptsData;
	uint64_t dtsData;
	uint64_t attachedData;
	uint8_t idrPictureflag;
	uint8_t profile_idc;
	uint8_t level_idc;
	uint32_t pic_width_in_mbs_minus1;
	uint32_t pic_height_in_map_units_minus1;
	uint8_t frame_mbs_only_flag;
	uint8_t frame_cropping_flag;
	uint32_t frame_crop_left_offset;
	uint32_t frame_crop_right_offset;
	uint32_t frame_crop_top_offset;
	uint32_t frame_crop_bottom_offset;
	uint8_t aspect_ratio_info_present_flag;
	uint8_t aspect_ratio_idc;
	uint16_t sar_width;
	uint16_t sar_height;
	uint8_t video_signal_type_present_flag;
	uint8_t video_format;
	uint8_t video_full_range_flag;
	uint8_t colour_description_present_flag;
	uint8_t colour_primaries;
	uint8_t transfer_characteristics;
	uint8_t matrix_coefficients;
	uint8_t timing_info_present_flag;
	uint32_t num_units_in_tick;
	uint32_t time_scale;
	uint8_t fixed_frame_rate_flag;
	uint8_t bitstream_restriction_flag;
	uint8_t max_dec_frame_buffering;
	uint8_t pic_struct_present_flag;
	uint8_t pic_struct;
	uint8_t field_pic_flag;
	uint8_t bottom_field_flag;
	uint8_t sequence_parameter_set_present_flag;
	uint8_t picture_parameter_set_present_flag;
	uint8_t au_delimiter_present_flag;
	uint8_t end_of_sequence_present_flag;
	uint8_t end_of_stream_present_flag;
	uint8_t filler_data_present_flag;
	uint8_t picture_timing_sei_present_flag;
	uint8_t buffering_period_sei_present_flag;
	uint8_t constraint_set0_flag;
	uint8_t constraint_set1_flag;
	uint8_t constraint_set2_flag;
	uint8_t constraint_set3_flag;
	uint8_t constraint_set4_flag;
	uint8_t constraint_set5_flag;
} SceVideodec2AvcPictureInfo;

typedef struct SceVideodec2HevcPictureInfo {
	uint64_t thisSize;
	uint8_t isValid;
	uint64_t ptsData;
	uint64_t dtsData;
	uint64_t attachedData;
	uint32_t pic_width_in_luma_samples;
	uint32_t pic_height_in_luma_samples;
	uint8_t bit_depth_luma_minus8;
	uint8_t bit_depth_chroma_minus8;
	uint8_t timing_info_present_flag;
	uint32_t num_units_in_tick;
	uint32_t time_scale;
	uint32_t aspect_ratio_info_present_flag;
	uint8_t aspect_ratio_idc;
	uint16_t sar_width;
	uint16_t sar_height;
	uint8_t video_signal_type_present_flag;
	uint8_t video_format;
	uint8_t video_full_range_flag;
	uint8_t colour_description_present_flag;
	uint8_t colour_primaries;
	uint8_t transfer_characteristics;
	uint8_t matrix_coeffs;
	uint8_t frame_field_info_present_flag;
	uint32_t pic_struct;
	uint32_t source_scan_type;
	uint32_t duplicate_flag;
	uint32_t conformance_window_flag;
	uint32_t conf_win_left_offset;
	uint32_t conf_win_right_offset;
	uint32_t conf_win_top_offset;
	uint32_t conf_win_bottom_offset;
	uint32_t default_display_window_flag;
	uint32_t def_disp_win_left_offset;
	uint32_t def_disp_win_right_offset;
	uint32_t def_disp_win_top_offset;
	uint32_t def_disp_win_bottom_offset;
	uint8_t chroma_loc_info_present_flag;
	uint8_t chroma_sample_loc_type_top_field;
	uint8_t chroma_sample_loc_type_bottom_field;
	uint8_t field_seq_flag;
	uint8_t video_parameter_set_present_flag;
	uint8_t sequence_parameter_set_present_flag;
	uint8_t picture_parameter_set_present_flag;
	uint8_t au_delimiter_present_flag;
	uint8_t end_of_sequence_present_flag;
	uint8_t end_of_stream_present_flag;
	uint8_t filler_data_present_flag;
	uint8_t picture_timing_sei_present_flag;
	uint8_t buffering_period_sei_present_flag;
	uint8_t frame_packing_arrangement_sei_present_flag;
	uint8_t alternative_transfer_characteristics_sei_present_flag;
	uint8_t idr_pictureflag;
	uint8_t irap_picture_flag;
	uint8_t general_profile_space;
	uint8_t general_tier_flag;
	uint8_t general_profile_idc;
	uint8_t general_progressive_source_flag;
	uint8_t general_interlaced_source_flag;
	uint8_t general_frame_only_constraint_flag;
	uint8_t general_level_idc;
	uint8_t sub_layer_profile_present_flag;
	uint8_t sub_layer_level_present_flag;
	uint8_t sub_layer_profile_space;
	uint8_t sub_layer_tier_flag;
	uint8_t sub_layer_profile_idc;
	uint8_t sub_layer_level_idc;
	uint8_t sub_layer_ordering_info_present_flag;
	uint8_t max_dec_pic_buffering_minus1;
	uint8_t preferred_transfer_characteristics;
	uint8_t frame_cropping_flag;
	uint32_t frame_crop_left_offset;
	uint32_t frame_crop_right_offset;
	uint32_t frame_crop_top_offset;
	uint32_t frame_crop_bottom_offset;
} SceVideodec2HevcPictureInfo;

// Error codes (shadPS4's videodec_error.h).
#define SCE_VIDEODEC2_ERROR_API_FAIL 0x811D0100
#define SCE_VIDEODEC2_ERROR_STRUCT_SIZE 0x811D0101
#define SCE_VIDEODEC2_ERROR_ARGUMENT_POINTER 0x811D0102
#define SCE_VIDEODEC2_ERROR_DECODER_INSTANCE 0x811D0103
#define SCE_VIDEODEC2_ERROR_MEMORY_SIZE 0x811D0104
#define SCE_VIDEODEC2_ERROR_MEMORY_POINTER 0x811D0105
#define SCE_VIDEODEC2_ERROR_FRAME_BUFFER_SIZE 0x811D0106
#define SCE_VIDEODEC2_ERROR_FRAME_BUFFER_POINTER 0x811D0107
#define SCE_VIDEODEC2_ERROR_FRAME_BUFFER_ALIGNMENT 0x811D0108
#define SCE_VIDEODEC2_ERROR_NOT_ONION_MEMORY 0x811D0109
#define SCE_VIDEODEC2_ERROR_NOT_GARLIC_MEMORY 0x811D010A
#define SCE_VIDEODEC2_ERROR_NOT_DIRECT_MEMORY 0x811D010B
#define SCE_VIDEODEC2_ERROR_MEMORY_INFO 0x811D010C
#define SCE_VIDEODEC2_ERROR_ACCESS_UNIT_SIZE 0x811D010D
#define SCE_VIDEODEC2_ERROR_ACCESS_UNIT_POINTER 0x811D010E
#define SCE_VIDEODEC2_ERROR_OUTPUT_INFO 0x811D010F
#define SCE_VIDEODEC2_ERROR_COMPUTE_QUEUE 0x811D0110
#define SCE_VIDEODEC2_ERROR_FATAL_STATE 0x811D0111
#define SCE_VIDEODEC2_ERROR_PRESET_VALUE 0x811D0112
#define SCE_VIDEODEC2_ERROR_CONFIG_INFO 0x811D0200
#define SCE_VIDEODEC2_ERROR_COMPUTE_PIPE_ID 0x811D0201
#define SCE_VIDEODEC2_ERROR_COMPUTE_QUEUE_ID 0x811D0202
#define SCE_VIDEODEC2_ERROR_RESOURCE_TYPE 0x811D0203
#define SCE_VIDEODEC2_ERROR_CODEC_TYPE 0x811D0204
#define SCE_VIDEODEC2_ERROR_PROFILE_LEVEL 0x811D0205
#define SCE_VIDEODEC2_ERROR_PIPELINE_DEPTH 0x811D0206
#define SCE_VIDEODEC2_ERROR_AFFINITY_MASK 0x811D0207
#define SCE_VIDEODEC2_ERROR_THREAD_PRIORITY 0x811D0208
#define SCE_VIDEODEC2_ERROR_DPB_FRAME_COUNT 0x811D0209
#define SCE_VIDEODEC2_ERROR_FRAME_WIDTH_HEIGHT 0x811D020A
#define SCE_VIDEODEC2_ERROR_EXTRA_CONFIG_INFO 0x811D020B
#define SCE_VIDEODEC2_ERROR_NEW_SEQUENCE 0x811D0300
#define SCE_VIDEODEC2_ERROR_ACCESS_UNIT 0x811D0301
#define SCE_VIDEODEC2_ERROR_OVERSIZE_DECODE 0x811D0302
#define SCE_VIDEODEC2_ERROR_INVALID_SEQUENCE 0x811D0303
#define SCE_VIDEODEC2_ERROR_FATAL_STREAM 0x811D0304

// Function types, resolved with sceKernelDlsym.
typedef int32_t (*SceVideodec2QueryComputeMemoryInfoFn)(SceVideodec2ComputeMemoryInfo *computeMemInfo);
typedef int32_t (*SceVideodec2AllocateComputeQueueFn)(const SceVideodec2ComputeConfigInfo *computeCfgInfo,
		const SceVideodec2ComputeMemoryInfo *computeMemInfo, SceVideodec2ComputeQueue *computeQueue);
typedef int32_t (*SceVideodec2ReleaseComputeQueueFn)(SceVideodec2ComputeQueue computeQueue);
typedef int32_t (*SceVideodec2QueryDecoderMemoryInfoFn)(const SceVideodec2DecoderConfigInfo *decoderCfgInfo,
		SceVideodec2DecoderMemoryInfo *decoderMemInfo);
typedef int32_t (*SceVideodec2CreateDecoderFn)(const SceVideodec2DecoderConfigInfo *decoderCfgInfo,
		const SceVideodec2DecoderMemoryInfo *decoderMemInfo, SceVideodec2Decoder *decoder);
typedef int32_t (*SceVideodec2DeleteDecoderFn)(SceVideodec2Decoder decoder);
typedef int32_t (*SceVideodec2DecodeFn)(SceVideodec2Decoder decoder, const SceVideodec2InputData *inputData,
		SceVideodec2FrameBuffer *frameBuffer, SceVideodec2OutputInfo *outputInfo);
typedef int32_t (*SceVideodec2FlushFn)(SceVideodec2Decoder decoder, SceVideodec2FrameBuffer *frameBuffer,
		SceVideodec2OutputInfo *outputInfo);
typedef int32_t (*SceVideodec2ResetFn)(SceVideodec2Decoder decoder);
typedef int32_t (*SceVideodec2GetPictureInfoFn)(const SceVideodec2OutputInfo *outputInfo, void *p1stPictureInfo,
		void *p2ndPictureInfo); // also sceVideodec2GetAvcPictureInfo
typedef int32_t (*SceVideodec2GetHevcPictureInfoFn)(const SceVideodec2OutputInfo *outputInfo,
		SceVideodec2HevcPictureInfo *pictureInfo);

#ifdef __cplusplus
}

static_assert(sizeof(SceVideodec2DecoderConfigInfo) == 0x48, "SceVideodec2DecoderConfigInfo layout");
static_assert(sizeof(SceVideodec2DecoderMemoryInfo) == 0x48, "SceVideodec2DecoderMemoryInfo layout");
static_assert(sizeof(SceVideodec2InputData) == 0x30, "SceVideodec2InputData layout");
static_assert(sizeof(SceVideodec2OutputInfo) == 0x38, "SceVideodec2OutputInfo layout");
static_assert(sizeof(SceVideodec2FrameBuffer) == 0x20, "SceVideodec2FrameBuffer layout");
static_assert(sizeof(SceVideodec2ComputeMemoryInfo) == 0x18, "SceVideodec2ComputeMemoryInfo layout");
static_assert(sizeof(SceVideodec2ComputeConfigInfo) == 0x10, "SceVideodec2ComputeConfigInfo layout");
static_assert(sizeof(SceVideodec2AvcPictureInfo) == 0x78, "SceVideodec2AvcPictureInfo layout");
static_assert(sizeof(SceVideodec2HevcPictureInfo) == 0xB8, "SceVideodec2HevcPictureInfo layout");
static_assert(offsetof(SceVideodec2AvcPictureInfo, ptsData) == 16 && offsetof(SceVideodec2HevcPictureInfo, ptsData) == 16,
		"picture info head");
#endif
