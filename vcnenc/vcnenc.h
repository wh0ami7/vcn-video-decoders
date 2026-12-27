// Cleanroom AMD VCN 2.0/3.0 hardware encoder core (H.264 & HEVC 8/10-bit).
//
// Features:
//  - H.264 & HEVC hardware encode IB generation over VCN 2.0/3.0 rings/unified Q
//  - Native VCN presets (speed / balance / quality)
//  - >4096 px wide encode on VCN 3.0 (up to 7680x4320, no Metal thread cap)
//  - HEVC 10-bit Main10 (P010) with slice & PPS deblocking QP offsets
//  - H.264 Low-Latency Rate Control (LLRC) CBR/1-frame VBV/HRD on VCN LLQ ring
//  - Dynamic bitrate / framerate reconfiguration mid-stream
//  - Async double-buffered (2-slot) in-flight encode ring
//  - Automatic sleep/wake forced-IDR + session re-init recovery

#ifndef VCNENC_VCNENC_H_
#define VCNENC_VCNENC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../vcniokit/vcniokit.h"
#include "vcnenc_msg.h"
#include "vcnenc_multipass.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VCNENC_ALLOW_GPU_ENV "VCNENC_ALLOW_GPU"
#define VCNENC_ALLOW_GPU_VAL "yes-i-know-it-can-hang"

enum {
  VCNENC_MAX_INFLIGHT = 2,
  // A first frame carries the begin task and the encode task; the context
  // buffer packet alone is 153 dwords.
  VCNENC_IB_CAPACITY_DW = 1024,
};

typedef enum {
  VCNENC_CODEC_H264 = 0,
  VCNENC_CODEC_HEVC = 1,
} VcnEncCodec;

typedef enum {
  VCNENC_RC_CQP = 0,
  VCNENC_RC_VBR = 1,
  VCNENC_RC_CBR = 2,
  VCNENC_RC_LLRC_CBR = 3,  // 1-frame VBV + HRD + no-filler on VCN LLQ
} VcnEncRcMode;

typedef enum {
  VCNENC_OK = 0,
  VCNENC_ERR_INVALID_ARG = -1,
  VCNENC_ERR_NOT_ARMED = -2,
  VCNENC_ERR_UNSUPPORTED = -3,
  VCNENC_ERR_BACKEND = -4,
  VCNENC_ERR_IB_OVERFLOW = -5,
  VCNENC_ERR_BUSY = -6,
  VCNENC_ERR_OOM = -7,
} VcnEncStatus;

typedef struct {
  VcnEncCodec codec;
  uint32_t width;
  uint32_t height;
  bool tenBit;               // HEVC Main10 P010 (refused for H.264)
  bool fullRange;
  bool hdrPqBt2020;          // sets PQ/BT.2020 color volume in input/output fmt
  VcnEncPreset preset;       // SPEED / BALANCE / QUALITY
  VcnEncRcMode rcMode;
  uint32_t targetBitrateBps; // bits/sec (used for VBR/CBR/LLRC)
  uint32_t peakBitrateBps;   // bits/sec (0 -> defaults from target)
  uint32_t fpsNum;           // default 30
  uint32_t fpsDen;           // default 1
  uint32_t gopLength;        // keyframe interval (default 60)
  uint32_t qpI;              // default 24
  uint32_t qpP;              // default 26
  int32_t hevcDeblockCbQpOffset;  // HEVC slice+PPS Cb deblock QP offset
  int32_t hevcDeblockCrQpOffset;  // HEVC slice+PPS Cr deblock QP offset
  bool hevcLoopFilterAcrossSlices;
  bool realTime;
  bool stillImageTileMode;   // HEIC intra-only still-image tile encoding
  VcnEncMultiPassPhase multiPassPhase;
  uint32_t vclkFloor;        // optional PowerPlay floor (10 kHz units)
  // The encode firmware's interface minor version (VCN 3: 1.x). The session
  // claims min(this, 30), and from 29 on the per-picture rate control is the
  // extended packet, as Mesa decides both. 0 = 15, the firmware macOS loads
  // (AMDRadeonX6000HWLibs aucVcn3v0_Firmware: ENC 1.15).
  uint32_t fwInterfaceMinor;
  // Rolling intra refresh instead of periodic key frames: every
  // intraRefreshFrames pictures refresh all macroblock rows once, a band per
  // picture, so no picture is much larger than the others (lower latency on a
  // constant-bitrate link). 0 = off.
  uint32_t intraRefreshFrames;
  // Optional ROI / delta QP map (RENCODE_IB_PARAM_QP_MAP 0x14).
  // qpMapType == 0 (RENCODE_QP_MAP_TYPE_NONE) keeps default IB unchanged.
  uint32_t qpMapType;
  uint64_t qpMapGpuAddr;     // 32-bit per coding unit (CTB=64 px, MB=16 px)
  uint32_t qpMapPitch;       // units per row (0 -> coded width in units)
  // Optional per-frame firmware statistics (RENCODE_IB_PARAM_ENCODE_STATISTICS 0x19).
  // false keeps default IB unchanged for word-exact Mesa oracle parity.
  bool encodeStatsEnabled;
} VcnEncConfig;

typedef struct {
  uint64_t lumaGpuAddr;
  uint64_t chromaGpuAddr;
  uint32_t lumaPitchBytes;
  uint32_t chromaPitchBytes;
  uint32_t alignedHeight;
  int64_t ptsValue;
  int32_t ptsTimescale;
  int64_t durValue;
  int32_t durTimescale;
  bool forceKeyFrame;
  void* userContext;
} VcnEncFrameInput;

typedef struct {
  uint32_t slotIndex;
  uint32_t frameNumber;
  bool isKeyFrame;
  bool wasWakeRecovery;
  uint64_t fenceSeq;
  const uint8_t* bitstreamData;
  size_t bitstreamBytes;
  int64_t ptsValue;
  int32_t ptsTimescale;
  int64_t durValue;
  int32_t durTimescale;
  uint32_t avgQp;            // feedback/estimated frame average QP
  bool sceneCutDetected;     // heuristic scene-cut flag for pass-1 stats
  void* userContext;
  VcnEncStatus status;
} VcnEncPacket;

// Backend interface (real VCN IOKit/AVD driver or deterministic host mock).
typedef struct {
  uint32_t pciDeviceId;
  bool requireArming;
  void* ctx;
  int (*submitIb)(void* ctx, uint32_t instance, VcnChannelType channel,
                  uint32_t slotIndex, const uint32_t* ibDwords, size_t lenDw,
                  uint64_t fenceSeq);
  int (*waitFence)(void* ctx, uint32_t slotIndex, uint64_t fenceSeq,
                   const uint8_t** outBitstream, size_t* outBytes);
  void (*destroy)(void* ctx);
} VcnEncBackend;

typedef struct VcnEnc VcnEnc;

extern int vcnenc_gpu_armed;
bool vcnenc_is_gpu_armed(void);

void vcnenc_config_init(VcnEncConfig* cfg, VcnEncCodec codec, uint32_t width,
                        uint32_t height);

VcnEncStatus vcnenc_create(const VcnEncConfig* cfg,
                           const VcnEncBackend* backend, VcnEnc** outEnc);
void vcnenc_destroy(VcnEnc* enc);

// Dynamic runtime reconfiguration (applied on next frame's IB).
VcnEncStatus vcnenc_set_bitrate(VcnEnc* enc, uint32_t targetBitrateBps,
                                uint32_t peakBitrateBps);
VcnEncStatus vcnenc_set_framerate(VcnEnc* enc, uint32_t fpsNum,
                                  uint32_t fpsDen);
VcnEncStatus vcnenc_set_preset(VcnEnc* enc, VcnEncPreset preset);
VcnEncStatus vcnenc_set_gop_length(VcnEnc* enc, uint32_t gopLength);
VcnEncStatus vcnenc_set_qp(VcnEnc* enc, uint32_t qpI, uint32_t qpP);
VcnEncStatus vcnenc_set_qp_map(VcnEnc* enc, uint32_t qpMapType,
                               uint64_t qpMapGpuAddr, uint32_t qpMapPitch);
VcnEncStatus vcnenc_set_multipass_phase(VcnEnc* enc, VcnEncMultiPassPhase phase);

// Coding-unit grid dimensions for legacy VCN 2/3 QP maps (1 uint32 per unit:
// 64x64 CTB for HEVC, 16x16 MB for H.264). Returns buffer bytes required.
uint32_t vcnenc_qp_map_grid(const VcnEncConfig* cfg, uint32_t* outCols,
                            uint32_t* outRows, uint32_t* outPitch);
// Bytes required for per-frame encode statistics buffer (at least 56 B Type 0;
// aligns CTB/MB row pitch matching AMDRadeonVADriver2 Vcn3Encoder::configStatsBuffer).
uint32_t vcnenc_stats_buffer_bytes(const VcnEncConfig* cfg);
void vcnenc_packet_to_pass1_record(const VcnEncPacket* pkt,
                                   VcnEncPass1Record* outRec);

// Notify encoder of a system wake event -> forces IDR + full re-init on next
// submitted frame.
void vcnenc_notify_wake(VcnEnc* enc);

// Async double-buffered frame submission & completion.
// If both slots are full, vcnenc_submit_frame returns VCNENC_ERR_BUSY until
// vcnenc_poll_complete() collects the oldest in-flight slot.
VcnEncStatus vcnenc_submit_frame(VcnEnc* enc, const VcnEncFrameInput* input);
VcnEncStatus vcnenc_poll_complete(VcnEnc* enc, VcnEncPacket* outPacket);
size_t vcnenc_inflight_count(const VcnEnc* enc);
VcnLease vcnenc_active_lease(const VcnEnc* enc);

// Bytes the encode context buffer needs (the two reconstructed pictures), for
// the backend that allocates it.
uint32_t vcnenc_context_buffer_bytes(const VcnEnc* enc);

// The GPU addresses the IBs name, and the H.264 level of the stream.
typedef struct {
  uint64_t session, context;
  uint64_t bitstream[VCNENC_MAX_INFLIGHT], feedback[VCNENC_MAX_INFLIGHT];
  uint64_t stats[VCNENC_MAX_INFLIGHT];
  uint32_t bitstreamBytes, contextBytes;
  uint8_t level;  // H.264 level_idc or HEVC general_level_idc
} VcnEncBuffers;
bool vcnenc_buffers(const VcnEnc* enc, VcnEncBuffers* out);

// H.264: the sequence and picture parameter sets of the stream (NAL units,
// no start code), for the format description. False for HEVC or when a
// buffer is too small.
// HEVC: the VPS, SPS and PPS of the stream (NAL units, no start code), for
// the hvcC format description. False for H.264 or when a buffer is too small.
bool vcnenc_hevc_parameter_sets(const VcnEnc* enc, uint8_t* vps, size_t vpsCap,
                                size_t* vpsLen, uint8_t* sps, size_t spsCap,
                                size_t* spsLen, uint8_t* pps, size_t ppsCap,
                                size_t* ppsLen);
bool vcnenc_h264_parameter_sets(const VcnEnc* enc, uint8_t* sps, size_t spsCap,
                                size_t* spsLen, uint8_t* pps, size_t ppsCap,
                                size_t* ppsLen);

#ifdef __cplusplus
}
#endif

#endif  // VCNENC_VCNENC_H_
