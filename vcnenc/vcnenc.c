// Cleanroom AMD VCN 2.0/3.0 hardware encoder core implementation.

#include "vcnenc.h"

#include <stdlib.h>
#include <string.h>

#include "vcnenc_h264.h"
#include "vcnenc_hevc.h"

int vcnenc_gpu_armed = 0;

// Reconstructed pictures in the context buffer: the one being written and
// the one P pictures refer to.
enum { VCNENC_REC_PICTURES = 2 };
// HEVC: the smallest coding block, 2^(3 + this) (SPEC_MISC and the SPS)
enum { VCNENC_HEVC_MIN_CB_MINUS3 = 1 };

typedef struct {
  bool inFlight;
  uint32_t frameNumber;
  bool isKeyFrame;
  bool wasWakeRecovery;
  uint64_t fenceSeq;
  int64_t ptsValue;
  int32_t ptsTimescale;
  int64_t durValue;
  int32_t durTimescale;
  void* userContext;
  uint32_t ibStorage[VCNENC_IB_CAPACITY_DW];
  size_t ibLenDw;
} EncSlot;

struct VcnEnc {
  VcnEncConfig cfg;
  VcnEncBackend backend;
  VcnScheduler sched;
  VcnLease lease;
  bool hasLease;
  uint32_t sessionHandle;
  uint64_t sessionCtxAddr;
  uint64_t contextBufAddr;
  uint64_t bitstreamBufAddr[VCNENC_MAX_INFLIGHT];
  uint64_t feedbackBufAddr[VCNENC_MAX_INFLIGHT];
  uint64_t statsBufAddr[VCNENC_MAX_INFLIGHT];
  uint32_t bitstreamBufBytes;

  uint32_t frameIndex;
  uint64_t nextFence;
  bool sessionInitialized;
  bool rcDirty;  // RC_LAYER_INIT again in the next encode task
  bool qpDirty;  // RC_PER_PICTURE again
  bool presetDirty;
  bool forceNextIdr;
  uint32_t taskId;

  // Reconstructed pictures (Mesa's setup_dpb on VCN 3): pitch and plane sizes
  uint32_t recPitch, recLumaSize, recChromaSize, ctxBytes;
  uint8_t level;  // H.264 level_idc, the SPS's and SPEC_MISC's

  // H.264 picture state since the last IDR
  uint32_t picsSinceIdr;  // POC is twice this (pic_order_cnt_type 2)
  uint32_t idrCount;
  uint32_t lastRec;     // reconstructed picture slot of the reference
  uint32_t refPicType;  // RENCODE_PICTURE_TYPE_* of the reference
  uint32_t refPoc;

  EncSlot slots[VCNENC_MAX_INFLIGHT];
  uint32_t headSlot;  // oldest in-flight slot to collect
  uint32_t tailSlot;  // next slot to submit
  size_t inFlightCount;
};

bool vcnenc_is_gpu_armed(void) {
  if (vcnenc_gpu_armed) return true;
  const char* env = getenv(VCNENC_ALLOW_GPU_ENV);
  return env && strcmp(env, VCNENC_ALLOW_GPU_VAL) == 0;
}

void vcnenc_config_init(VcnEncConfig* cfg, VcnEncCodec codec, uint32_t width,
                        uint32_t height) {
  if (!cfg) return;
  memset(cfg, 0, sizeof(*cfg));
  cfg->codec = codec;
  cfg->width = width;
  cfg->height = height;
  cfg->tenBit = false;
  cfg->fullRange = false;
  cfg->hdrPqBt2020 = false;
  cfg->preset = VCNENC_PRESET_BALANCE;
  cfg->rcMode = VCNENC_RC_VBR;
  cfg->targetBitrateBps = 8000000u;
  cfg->peakBitrateBps = 12000000u;
  cfg->fpsNum = 30u;
  cfg->fpsDen = 1u;
  cfg->gopLength = 60u;
  cfg->qpI = 24u;
  cfg->qpP = 26u;
  cfg->hevcDeblockCbQpOffset = 0;
  cfg->hevcDeblockCrQpOffset = 0;
  cfg->hevcLoopFilterAcrossSlices = true;
  cfg->realTime = false;
  cfg->vclkFloor = 0u;
}

static uint32_t align_up(uint32_t v, uint32_t a) {
  return (v + a - 1u) & ~(a - 1u);
}

static uint32_t preset_opcode(VcnEncPreset preset) {
  switch (preset) {
    case VCNENC_PRESET_SPEED:
      return RENCODE_IB_OP_SET_SPEED_ENCODING_MODE;
    case VCNENC_PRESET_QUALITY:
      return RENCODE_IB_OP_SET_QUALITY_ENCODING_MODE;
    case VCNENC_PRESET_BALANCE:
    default:
      return RENCODE_IB_OP_SET_BALANCE_ENCODING_MODE;
  }
}

static uint32_t rc_method_code(VcnEncRcMode mode) {
  switch (mode) {
    case VCNENC_RC_CQP:
      return RENCODE_RATE_CONTROL_METHOD_NONE;
    case VCNENC_RC_VBR:
      return RENCODE_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR;
    case VCNENC_RC_CBR:
    case VCNENC_RC_LLRC_CBR:
      return RENCODE_RATE_CONTROL_METHOD_CBR;
  }
  return RENCODE_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR;
}

// ---- packets --------------------------------------------------------------
// Each packet is [size in bytes, id, payload]. A task is the packets after a
// SESSION_INFO: TASK_INFO first, whose first payload word is the size of the
// whole task (TASK_INFO included, SESSION_INFO not). The layouts are the VCN 3
// encode firmware's (interface 1.30), field for field as Mesa's
// radeon_vcn_enc_{1_2,2_0,3_0}.c send them on VCN 3; tests/mesa_vcnenc.sh
// compares whole IBs with Mesa's own code.

typedef struct {
  VcnIbWriter* w;
  size_t taskSlot;  // the dword holding the task's size
  uint32_t taskBytes;
  bool inTask;
} Ib;

static size_t pkt_begin(Ib* ib, uint32_t id) {
  size_t at = ib->w->lenDw;
  vcn_ib_put(ib->w, 0u);
  vcn_ib_put(ib->w, id);
  return at;
}
static void pkt_end(Ib* ib, size_t at) {
  if (ib->w->overflow) return;
  uint32_t bytes = (uint32_t)((ib->w->lenDw - at) * 4u);
  ib->w->buf[at] = bytes;
  if (ib->inTask) ib->taskBytes += bytes;
}
static void put(Ib* ib, uint32_t v) { vcn_ib_put(ib->w, v); }
static void put_addr(Ib* ib, uint64_t a) { vcn_ib_put_u64_hi_lo(ib->w, a); }

// The encode firmware macOS loads on VCN 3 is ENC 1.15: the version word of
// aucVcn3v0_Firmware in AMDRadeonX6000HWLibs (24H241), decoded as Linux's
// amdgpu_vcn_sw_init and Mesa's ac_query_gpu_info do (minor = bits 12-19).
// Apple's own encoder agrees: Vcn3Encoder::setSessionInfoParams declares
// 0x0001000F, and Vcn3EncCommand::addRateCtrlPerPicPacket sends packet 8 with
// 7 dwords, the per-picture packet Mesa picks below 1.29.
enum { VCNENC_MACOS_VCN3_FW_MINOR = 15 };

static uint32_t fw_minor(const VcnEncConfig* cfg) {
  return cfg->fwInterfaceMinor ? cfg->fwInterfaceMinor
                               : (uint32_t)VCNENC_MACOS_VCN3_FW_MINOR;
}
// Mesa's radeon_enc_3_0_init: the session claims min(firmware minor, 30).
static uint32_t interface_minor(const VcnEncConfig* cfg) {
  uint32_t m = fw_minor(cfg);
  return m > 30u ? 30u : m;
}
// Mesa's radeon_create_encoder on VCN 3: the extended per-picture packet from
// firmware 1.29 on.
static bool rc_per_pic_ex(const VcnEncConfig* cfg) {
  return fw_minor(cfg) >= 29u;
}

static void task_begin(Ib* ib, const VcnEnc* enc, uint32_t taskId,
                       bool feedback) {
  // SESSION_INFO (VCN 3): interface version, session buffer, a padding word
  size_t p = pkt_begin(ib, RENCODE_IB_PARAM_SESSION_INFO);
  put(ib, (1u << 16) | interface_minor(&enc->cfg));
  put_addr(ib, enc->sessionCtxAddr);
  put(ib, 0u);
  pkt_end(ib, p);
  ib->inTask = true;
  ib->taskBytes = 0;
  p = pkt_begin(ib, RENCODE_IB_PARAM_TASK_INFO);
  ib->taskSlot = ib->w->lenDw;
  put(ib, 0u);  // total_size_of_all_packages, set by task_end
  put(ib, taskId);
  put(ib, feedback ? 1u : 0u);  // allowed_max_num_feedbacks
  pkt_end(ib, p);
}
static void task_end(Ib* ib) {
  if (!ib->w->overflow) ib->w->buf[ib->taskSlot] = ib->taskBytes;
  ib->inTask = false;
}
static void op(Ib* ib, uint32_t code) { pkt_end(ib, pkt_begin(ib, code)); }

static uint32_t codec_align(const VcnEncConfig* cfg) {
  return cfg->codec == VCNENC_CODEC_HEVC ? 64u : 16u;
}

// The coded size the session declares: H.264 to whole macroblocks, HEVC 64
// wide and 16 high (the encoder's width/height alignment, Mesa's caps). The
// SPS's coded size is this one; the reconstructed pictures are aligned to the
// CTB in both directions (codec_align).
static uint32_t coded_width(const VcnEncConfig* c) {
  return align_up(c->width, c->codec == VCNENC_CODEC_HEVC ? 64u : 16u);
}
static uint32_t coded_height(const VcnEncConfig* c) {
  return align_up(c->height, 16u);
}

static void session_init(Ib* ib, const VcnEncConfig* cfg) {
  size_t p = pkt_begin(ib, RENCODE_IB_PARAM_SESSION_INIT);
  put(ib, cfg->codec == VCNENC_CODEC_HEVC ? RENCODE_ENCODE_STANDARD_HEVC
                                          : RENCODE_ENCODE_STANDARD_H264);
  put(ib, coded_width(cfg));
  put(ib, coded_height(cfg));
  put(ib, coded_width(cfg) - cfg->width);    // padding_width
  put(ib, coded_height(cfg) - cfg->height);  // padding_height
  put(ib, 0u);                               // pre_encode_mode
  put(ib, 0u);                               // pre_encode_chroma_enabled
  put(ib, 0u);                               // slice_output_enabled
  put(ib, 0u);                               // display_remote
  pkt_end(ib, p);
}

static void layer_control(Ib* ib) {
  size_t p = pkt_begin(ib, RENCODE_IB_PARAM_LAYER_CONTROL);
  put(ib, 1u);  // max_num_temporal_layers
  put(ib, 1u);  // num_temporal_layers
  pkt_end(ib, p);
}
static void layer_select(Ib* ib) {
  size_t p = pkt_begin(ib, RENCODE_IB_PARAM_LAYER_SELECT);
  put(ib, 0u);
  pkt_end(ib, p);
}

static uint32_t fps_num(const VcnEncConfig* c) {
  return c->fpsNum && c->fpsDen ? c->fpsNum : 30u;
}
static uint32_t fps_den(const VcnEncConfig* c) {
  return c->fpsNum && c->fpsDen ? c->fpsDen : 1u;
}
static uint32_t target_bps(const VcnEncConfig* c) {
  // CQP: rate control is off and the layer carries what was given
  if (c->rcMode == VCNENC_RC_CQP) return c->targetBitrateBps;
  return c->targetBitrateBps ? c->targetBitrateBps : 8000000u;
}
static uint32_t peak_bps(const VcnEncConfig* c) {
  uint32_t t = target_bps(c);
  if (c->rcMode == VCNENC_RC_CBR || c->rcMode == VCNENC_RC_LLRC_CBR) return t;
  return c->peakBitrateBps >= t ? c->peakBitrateBps : t;
}
// Bits per picture: integer part, and the fraction in 1/2^32.
static uint32_t per_frame_int(uint32_t bps, uint32_t den, uint32_t num) {
  return (uint32_t)(((uint64_t)bps * den) / num);
}
static uint32_t per_frame_frac(uint32_t bps, uint32_t den, uint32_t num) {
  uint64_t rem = ((uint64_t)bps * den) % num;
  return (uint32_t)((rem << 32) / num);
}

static void rc_session_init(Ib* ib, const VcnEncConfig* cfg) {
  size_t p = pkt_begin(ib, RENCODE_IB_PARAM_RATE_CONTROL_SESSION_INIT);
  put(ib, rc_method_code(cfg->rcMode));
  // vbv_buffer_level: initial fullness in 1/64 of the buffer (64 = full,
  // radv's default)
  put(ib, 64u);
  pkt_end(ib, p);
}

static void rc_layer_init(Ib* ib, const VcnEncConfig* cfg) {
  uint32_t num = fps_num(cfg), den = fps_den(cfg), t = target_bps(cfg),
           pk = peak_bps(cfg);
  // LLRC: a one-picture buffer (the encoder never runs ahead of the link);
  // otherwise one second.
  uint32_t vbv =
      cfg->rcMode == VCNENC_RC_LLRC_CBR ? per_frame_int(t, den, num) : t;
  size_t p = pkt_begin(ib, RENCODE_IB_PARAM_RATE_CONTROL_LAYER_INIT);
  put(ib, t);
  put(ib, pk);
  put(ib, num);
  put(ib, den);
  put(ib, vbv);
  put(ib, per_frame_int(t, den, num));    // avg_target_bits_per_picture
  put(ib, per_frame_int(pk, den, num));   // peak_bits_per_picture_integer
  put(ib, per_frame_frac(pk, den, num));  // peak_bits_per_picture_fractional
  pkt_end(ib, p);
}

static void rc_per_pic(Ib* ib, const VcnEncConfig* cfg) {
  bool cbr = cfg->rcMode == VCNENC_RC_CBR || cfg->rcMode == VCNENC_RC_LLRC_CBR;
  uint32_t filler = cfg->rcMode == VCNENC_RC_CBR ? 1u : 0u;  // LLRC: none
  uint32_t hrd = cbr ? 1u : 0u;
  if (rc_per_pic_ex(cfg)) {
    size_t p = pkt_begin(ib, RENCODE_IB_PARAM_RATE_CONTROL_PER_PICTURE_EX);
    put(ib, cfg->qpI);
    put(ib, cfg->qpP);
    put(ib, cfg->qpP);             // qp_b: no B pictures
    for (int k = 0; k < 3; k++) {  // min_qp, max_qp for I, P, B
      put(ib, 0u);
      put(ib, 51u);
    }
    put(ib, 0u);  // max_au_size_i
    put(ib, 0u);  // max_au_size_p
    put(ib, 0u);  // max_au_size_b
    put(ib, filler);
    put(ib, 0u);  // skip_frame_enable: never drop a picture silently
    put(ib, hrd);
    put(ib, 0u);  // qvbr_quality_level
    pkt_end(ib, p);
  } else {
    size_t p = pkt_begin(ib, RENCODE_IB_PARAM_RATE_CONTROL_PER_PICTURE);
    put(ib, cfg->qpI);  // qp
    put(ib, 0u);        // min_qp_app
    put(ib, 51u);       // max_qp_app
    put(ib, 0u);        // max_au_size
    put(ib, filler);
    put(ib, 0u);  // skip_frame_enable
    put(ib, hrd);
    pkt_end(ib, p);
  }
}

static void encode_latency(Ib* ib, const VcnEncConfig* cfg) {
  size_t p = pkt_begin(ib, RENCODE_IB_PARAM_ENCODE_LATENCY);
  // in microseconds; 0 = the firmware's own pacing
  put(ib, cfg->realTime || cfg->rcMode == VCNENC_RC_LLRC_CBR ? 1000u : 0u);
  pkt_end(ib, p);
}

static void quality_params(Ib* ib, const VcnEncConfig* cfg) {
  size_t p = pkt_begin(ib, RENCODE_IB_PARAM_QUALITY_PARAMS);
  // VBAQ needs a rate control method, as the firmware's other users decide
  put(ib, cfg->preset == VCNENC_PRESET_QUALITY && cfg->rcMode != VCNENC_RC_CQP
              ? RENCODE_VBAQ_AUTO
              : RENCODE_VBAQ_NONE);
  put(ib, 0u);  // scene_change_sensitivity
  put(ib, 0u);  // scene_change_min_idr_interval
  put(ib, 0u);  // two_pass_search_center_map_mode
  put(ib, 0u);  // vbaq_strength
  pkt_end(ib, p);
}

static uint32_t blocks_w(const VcnEncConfig* c) {
  return (c->width + codec_align(c) - 1u) / codec_align(c);
}
static uint32_t blocks_h(const VcnEncConfig* c) {
  return (c->height + codec_align(c) - 1u) / codec_align(c);
}

static void slice_control(Ib* ib, const VcnEncConfig* cfg) {
  uint32_t n = blocks_w(cfg) * blocks_h(cfg);  // one slice
  if (cfg->codec == VCNENC_CODEC_HEVC) {
    size_t p = pkt_begin(ib, RENCODE_HEVC_IB_PARAM_SLICE_CONTROL);
    put(ib, 0u);  // FIXED_CTBS
    put(ib, n);   // num_ctbs_per_slice
    put(ib, n);   // num_ctbs_per_slice_segment
    pkt_end(ib, p);
    return;
  }
  size_t p = pkt_begin(ib, RENCODE_H264_IB_PARAM_SLICE_CONTROL);
  put(ib, 0u);  // FIXED_MBS
  put(ib, n);
  pkt_end(ib, p);
}

// Rate control (and VBAQ with it) change the QP inside a picture, as Mesa's
// cu_qp_delta_enabled_flag rule has it; the PPS says the same.
static uint32_t hevc_cu_qp_delta(const VcnEncConfig* cfg) {
  return cfg->rcMode != VCNENC_RC_CQP ? 1u : 0u;
}

static void spec_misc(Ib* ib, const VcnEnc* enc) {
  if (enc->cfg.codec == VCNENC_CODEC_HEVC) {
    size_t p = pkt_begin(ib, RENCODE_HEVC_IB_PARAM_SPEC_MISC);
    put(ib, VCNENC_HEVC_MIN_CB_MINUS3);  // 16x16 coding blocks at least
    put(ib, 0u);                         // amp_disabled
    put(ib, 1u);                         // strong_intra_smoothing_enabled
    put(ib, 0u);                         // constrained_intra_pred_flag
    put(ib, 0u);                         // cabac_init_flag
    put(ib, 1u);                         // half_pel_enabled
    put(ib, 1u);                         // quarter_pel_enabled
    // off on any firmware (the PPS says the same); Mesa takes it only from
    // firmware 1.23 on
    put(ib, 1u);  // transform_skip_disabled
    put(ib, hevc_cu_qp_delta(&enc->cfg));
    pkt_end(ib, p);
    return;
  }
  size_t p = pkt_begin(ib, RENCODE_H264_IB_PARAM_SPEC_MISC);
  put(ib, 0u);  // constrained_intra_pred_flag
  put(ib, 1u);  // cabac_enable
  put(ib, 0u);  // cabac_init_idc
  put(ib, 1u);  // half_pel_enabled
  put(ib, 1u);  // quarter_pel_enabled
  put(ib, VCNENC_H264_PROFILE_MAIN);
  put(ib, enc->level);
  put(ib, 0u);  // b_picture_enabled
  put(ib, 0u);  // weighted_bipred_idc
  pkt_end(ib, p);
}

static void deblocking_filter(Ib* ib, const VcnEncConfig* cfg) {
  if (cfg->codec == VCNENC_CODEC_HEVC) {
    size_t p = pkt_begin(ib, RENCODE_HEVC_IB_PARAM_DEBLOCKING_FILTER);
    put(ib, cfg->hevcLoopFilterAcrossSlices ? 1u : 0u);
    put(ib, 0u);  // deblocking_filter_disabled
    put(ib, 0u);  // beta_offset_div2
    put(ib, 0u);  // tc_offset_div2
    put(ib, (uint32_t)cfg->hevcDeblockCbQpOffset);
    put(ib, (uint32_t)cfg->hevcDeblockCrQpOffset);
    put(ib, 0u);  // disable_sao
    pkt_end(ib, p);
    return;
  }
  size_t p = pkt_begin(ib, RENCODE_H264_IB_PARAM_DEBLOCKING_FILTER);
  put(ib, 0u);  // disable_deblocking_filter_idc
  put(ib, 0u);  // alpha_c0_offset_div2
  put(ib, 0u);  // beta_offset_div2
  put(ib, 0u);  // cb_qp_offset
  put(ib, 0u);  // cr_qp_offset
  pkt_end(ib, p);
}

static void slice_header(Ib* ib, const VcnSliceHeaderTemplate* t) {
  size_t p = pkt_begin(ib, RENCODE_IB_PARAM_SLICE_HEADER);
  for (int i = 0; i < VCNENC_SLICE_TEMPLATE_DWORDS; i++) put(ib, t->templ[i]);
  for (int i = 0; i < VCNENC_SLICE_TEMPLATE_INSTRUCTIONS; i++) {
    put(ib, t->instruction[i]);
    put(ib, t->numBits[i]);
  }
  pkt_end(ib, p);
}

static void encode_params(Ib* ib, const VcnEnc* enc, const VcnEncFrameInput* in,
                          uint32_t picType, uint32_t refIndex,
                          uint32_t recIndex) {
  size_t p = pkt_begin(ib, RENCODE_IB_PARAM_ENCODE_PARAMS);
  put(ib, picType);
  put(ib, enc->bitstreamBufBytes);  // allowed_max_bitstream_size
  put_addr(ib, in->lumaGpuAddr);
  put_addr(ib, in->chromaGpuAddr);
  // The pitches in samples (the surface's surf_pitch), not bytes: P010 has
  // two bytes per sample.
  uint32_t bps = enc->cfg.tenBit ? 2u : 1u;
  put(ib, in->lumaPitchBytes / bps);
  put(ib, in->chromaPitchBytes / bps);
  put(ib, 0u);  // input_pic_swizzle_mode: linear
  put(ib, refIndex);
  put(ib, recIndex);
  pkt_end(ib, p);
}

static void encode_params_h264(Ib* ib, uint32_t poc, bool haveRef,
                               uint32_t refPicType, uint32_t refPoc) {
  size_t p = pkt_begin(ib, RENCODE_H264_IB_PARAM_ENCODE_PARAMS);
  put(ib, RENCODE_H264_PICTURE_STRUCTURE_FRAME);  // input_picture_structure
  put(ib, poc);                                   // input_pic_order_cnt
  put(ib, RENCODE_H264_INTERLACING_MODE_PROGRESSIVE);
  // l0 reference 0
  put(ib, haveRef ? refPicType : 0u);
  put(ib, 0u);  // is_long_term
  put(ib, RENCODE_H264_PICTURE_STRUCTURE_FRAME);
  put(ib, haveRef ? refPoc : 0u);
  // l0 reference 1, l1 reference 0: none
  for (int k = 0; k < 2; k++) {
    put(ib, 0xFFFFFFFFu);
    put(ib, 0u);
    put(ib, 0u);
    put(ib, 0u);
    put(ib, 0u);
  }
  put(ib, 1u);  // is_reference
  pkt_end(ib, p);
}

static void context_buffer(Ib* ib, const VcnEnc* enc) {
  size_t p = pkt_begin(ib, RENCODE_IB_PARAM_ENCODE_CONTEXT_BUFFER);
  put_addr(ib, enc->contextBufAddr);
  put(ib, enc->cfg.tenBit ? RENCODE_REC_SWIZZLE_MODE_8x8_1D_THIN_12_24BPP
                          : RENCODE_REC_SWIZZLE_MODE_256B_S);
  put(ib, enc->recPitch);  // rec_luma_pitch
  put(ib, enc->recPitch);  // rec_chroma_pitch
  put(ib, VCNENC_REC_PICTURES);
  for (uint32_t i = 0; i < RENCODE_MAX_NUM_RECONSTRUCTED_PICTURES; i++) {
    bool used = i < VCNENC_REC_PICTURES;
    uint32_t base = i * (enc->recLumaSize + enc->recChromaSize);
    put(ib, used ? base : 0u);
    put(ib, used ? base + enc->recLumaSize : 0u);
  }
  put(ib, 0u);  // colloc_buffer_offset: no B pictures
  put(ib, 0u);  // pre_encode_picture_luma_pitch
  put(ib, 0u);  // pre_encode_picture_chroma_pitch
  for (uint32_t i = 0; i < RENCODE_MAX_NUM_RECONSTRUCTED_PICTURES; i++) {
    put(ib, 0u);  // pre-encode pictures: pre-encode is off
    put(ib, 0u);
  }
  put(ib, 0u);  // pre_encode_input_picture red / luma
  put(ib, 0u);  // green / chroma
  put(ib, 0u);  // blue
  put(ib, 0u);  // two_pass_search_center_map_offset
  put(ib, 0u);
  put(ib, 0u);
  pkt_end(ib, p);
}

static void bitstream_buffer(Ib* ib, const VcnEnc* enc, uint32_t slot) {
  size_t p = pkt_begin(ib, RENCODE_IB_PARAM_VIDEO_BITSTREAM_BUFFER);
  put(ib, RENCODE_VIDEO_BITSTREAM_BUFFER_MODE_LINEAR);
  put_addr(ib, enc->bitstreamBufAddr[slot]);
  put(ib, enc->bitstreamBufBytes);
  put(ib, 0u);  // video_bitstream_data_offset
  pkt_end(ib, p);
}

static void feedback_buffer(Ib* ib, const VcnEnc* enc, uint32_t slot) {
  size_t p = pkt_begin(ib, RENCODE_IB_PARAM_FEEDBACK_BUFFER);
  put(ib, RENCODE_FEEDBACK_BUFFER_MODE_LINEAR);
  put_addr(ib, enc->feedbackBufAddr[slot]);
  put(ib, 16u);  // feedback_buffer_size
  put(ib, 40u);  // feedback_data_size
  pkt_end(ib, p);
}

// pic: this picture's number since the IDR; band pic % period is refreshed
static void intra_refresh(Ib* ib, const VcnEnc* enc, bool key, uint32_t pic) {
  uint32_t mode = 0, offset = 0, size = 0, n = enc->cfg.intraRefreshFrames;
  if (n > 1 && !key) {
    uint32_t rows = blocks_h(&enc->cfg);
    size = (rows + n - 1) / n;
    offset = (pic % n) * size;
    if (offset < rows)
      mode = RENCODE_INTRA_REFRESH_MODE_CTB_MB_ROWS;
    else
      offset = size = 0;
  }
  size_t p = pkt_begin(ib, RENCODE_IB_PARAM_INTRA_REFRESH);
  put(ib, mode);
  put(ib, offset);
  put(ib, size);
  pkt_end(ib, p);
}

static void qp_map(Ib* ib, const VcnEnc* enc) {
  uint32_t type = enc->cfg.qpMapType;
  uint64_t addr = 0u;
  uint32_t pitch = 0u;
  if (type != RENCODE_QP_MAP_TYPE_NONE && enc->cfg.qpMapGpuAddr != 0u) {
    addr = enc->cfg.qpMapGpuAddr;
    pitch = enc->cfg.qpMapPitch ? enc->cfg.qpMapPitch : blocks_w(&enc->cfg);
  } else {
    type = RENCODE_QP_MAP_TYPE_NONE;
  }
  size_t p = pkt_begin(ib, RENCODE_IB_PARAM_QP_MAP);
  put(ib, type);
  put_addr(ib, addr);
  put(ib, pitch);
  pkt_end(ib, p);
}

static void encode_statistics(Ib* ib, const VcnEnc* enc, uint32_t slot) {
  if (!enc->cfg.encodeStatsEnabled) return;
  size_t p = pkt_begin(ib, RENCODE_IB_PARAM_ENCODE_STATISTICS);
  put(ib, RENCODE_STATISTICS_TYPE_0);
  put_addr(ib, enc->statsBufAddr[slot]);
  pkt_end(ib, p);
}

static void input_output_format(Ib* ib, const VcnEncConfig* cfg) {
  uint32_t depth = cfg->tenBit ? RENCODE_COLOR_BIT_DEPTH_10_BIT
                               : RENCODE_COLOR_BIT_DEPTH_8_BIT;
  uint32_t volume = cfg->hdrPqBt2020 ? RENCODE_COLOR_VOLUME_G2084_BT2020
                                     : RENCODE_COLOR_VOLUME_G22_BT709;
  uint32_t range =
      cfg->fullRange ? RENCODE_COLOR_RANGE_FULL : RENCODE_COLOR_RANGE_STUDIO;
  size_t p = pkt_begin(ib, RENCODE_IB_PARAM_INPUT_FORMAT);
  put(ib, volume);
  put(ib, 0u);  // input_color_space: YUV
  put(ib, range);
  put(ib, 0u);  // input_chroma_subsampling: 4:2:0
  put(ib, 0u);  // input_chroma_location: interstitial
  put(ib, depth);
  put(ib, cfg->tenBit ? RENCODE_COLOR_PACKING_FORMAT_P010
                      : RENCODE_COLOR_PACKING_FORMAT_NV12);
  pkt_end(ib, p);
  p = pkt_begin(ib, RENCODE_IB_PARAM_OUTPUT_FORMAT);
  put(ib, volume);
  put(ib, range);
  put(ib, 0u);  // output_chroma_location
  put(ib, depth);
  pkt_end(ib, p);
}

VcnEncStatus vcnenc_create(const VcnEncConfig* cfg,
                           const VcnEncBackend* backend, VcnEnc** outEnc) {
  if (!cfg || !backend || !backend->submitIb || !backend->waitFence || !outEnc)
    return VCNENC_ERR_INVALID_ARG;
  *outEnc = NULL;

  // The firmware's smallest pictures on VCN 2/3 (Mesa's caps): H.264
  // 128x128, HEVC 130x128.
  uint32_t minW = cfg->codec == VCNENC_CODEC_HEVC ? 130u : 128u;
  if (cfg->width < minW || cfg->height < 128u || (cfg->width & 1u) ||
      (cfg->height & 1u)) {
    return VCNENC_ERR_INVALID_ARG;
  }
  if (cfg->codec == VCNENC_CODEC_H264 && cfg->tenBit) {
    return VCNENC_ERR_UNSUPPORTED;  // H.264 hardware encoder is 8-bit only.
  }
  if (backend->requireArming && !vcnenc_is_gpu_armed()) {
    return VCNENC_ERR_NOT_ARMED;
  }

  VcnDeviceCaps caps;
  if (!vcn_device_caps_for_pci(backend->pciDeviceId, &caps)) {
    return VCNENC_ERR_UNSUPPORTED;
  }

  VcnEnc* enc = (VcnEnc*)calloc(1, sizeof(*enc));
  if (!enc) return VCNENC_ERR_OOM;

  enc->cfg = *cfg;
  enc->backend = *backend;
  vcn_sched_init(&enc->sched, &caps);

  VcnCodecBit codecBit = VCN_CODEC_H264_ENC;
  if (cfg->codec == VCNENC_CODEC_HEVC) {
    codecBit = cfg->tenBit ? VCN_CODEC_HEVC10_ENC : VCN_CODEC_HEVC_ENC;
  }
  bool lowLatency = (cfg->rcMode == VCNENC_RC_LLRC_CBR) || cfg->realTime;
  if (!vcn_sched_acquire(&enc->sched, codecBit, cfg->width, cfg->height,
                         lowLatency, &enc->lease)) {
    free(enc);
    return VCNENC_ERR_UNSUPPORTED;
  }
  enc->hasLease = true;

  enc->sessionHandle = (cfg->codec == VCNENC_CODEC_HEVC) ? 0x48455643u
                                                         : 0x48323634u;
  // Reconstructed pictures as Mesa's setup_dpb lays them out on VCN 3: the
  // coded size aligned to the codec's block, the pitch to 256, at least 256
  // rows, chroma half the luma, twice the bytes for 10-bit.
  uint32_t a = codec_align(cfg);
  uint32_t alignedW = align_up(cfg->width, a),
           alignedH = align_up(cfg->height, a);
  enc->recPitch = align_up(alignedW, 256u);
  uint32_t dpbH = alignedH > 256u ? alignedH : 256u;
  enc->recLumaSize = align_up(enc->recPitch * dpbH, 256u);
  enc->recChromaSize = align_up(enc->recLumaSize / 2u, 256u);
  if (cfg->tenBit) {
    enc->recLumaSize *= 2u;
    enc->recChromaSize *= 2u;
  }
  enc->ctxBytes = VCNENC_REC_PICTURES * (enc->recLumaSize + enc->recChromaSize);

  enc->level =
      cfg->codec == VCNENC_CODEC_H264
          ? vcnenc_h264_pick_level(cfg->width, cfg->height, fps_num(cfg),
                                   fps_den(cfg), peak_bps(cfg))
          : vcnenc_hevc_pick_level(coded_width(cfg), coded_height(cfg),
                                   fps_num(cfg), fps_den(cfg), peak_bps(cfg));
  {
    if (!enc->level) {
      vcn_sched_release(&enc->sched, &enc->lease);
      free(enc);
      return VCNENC_ERR_UNSUPPORTED;
    }
  }

  // Stand-in addresses until a backend allocates the buffers; each region
  // follows the last, 1 MiB aligned, so none overlaps for any size.
  enc->sessionCtxAddr = 0x0000001000010000ULL;
  enc->contextBufAddr = 0x0000001000100000ULL;
  enc->bitstreamBufBytes = 4u * 1024u * 1024u;
  uint64_t at =
      (enc->contextBufAddr + enc->ctxBytes + 0xFFFFFULL) & ~0xFFFFFULL;
  for (int i = 0; i < VCNENC_MAX_INFLIGHT; i++) {
    enc->bitstreamBufAddr[i] = at;
    at += enc->bitstreamBufBytes;
  }
  for (int i = 0; i < VCNENC_MAX_INFLIGHT; i++) {
    enc->feedbackBufAddr[i] = at;
    at += 0x10000ULL;
  }
  for (int i = 0; i < VCNENC_MAX_INFLIGHT; i++) {
    enc->statsBufAddr[i] = at;
    at += 0x10000ULL;
  }
  enc->rcDirty = true;
  enc->presetDirty = true;
  enc->forceNextIdr = true;
  enc->nextFence = 1u;

  *outEnc = enc;
  return VCNENC_OK;
}

void vcnenc_destroy(VcnEnc* enc) {
  if (!enc) return;
  // Drain any in-flight slots before tearing down.
  VcnEncPacket pkt;
  while (enc->inFlightCount > 0) {
    if (vcnenc_poll_complete(enc, &pkt) != VCNENC_OK) break;
  }
  if (enc->sessionInitialized && enc->backend.submitIb) {
    // Mesa's destroy task: session info, task info, close.
    uint32_t closeIb[64];
    VcnIbWriter w;
    vcn_ib_init(&w, closeIb, 64);
    bool unified = (enc->lease.channel == VCN_CHAN_UNIFIED);
    VcnUnifiedIbMark mark;
    Ib ib = {&w, 0, 0, false};
    bool ok = !unified || vcn_uq_begin(&w, VCN_ENGINE_TYPE_ENCODE, &mark);
    if (ok) {
      task_begin(&ib, enc, enc->taskId + 1u, false);
      op(&ib, RENCODE_IB_OP_CLOSE_SESSION);
      task_end(&ib);
      ok = !w.overflow;
    }
    if (ok && unified)
      ok = vcn_ib_pad_align(&w, 16u, VCN_ENC_CMD_NO_OP) &&
           vcn_uq_end(&w, &mark, NULL);
    if (ok) {
      (void)enc->backend.submitIb(enc->backend.ctx, enc->lease.instance,
                                  enc->lease.channel, 0u, closeIb, w.lenDw,
                                  enc->nextFence++);
    }
  }
  if (enc->hasLease) {
    vcn_sched_release(&enc->sched, &enc->lease);
  }
  if (enc->backend.destroy) {
    enc->backend.destroy(enc->backend.ctx);
  }
  free(enc);
}

VcnEncStatus vcnenc_set_bitrate(VcnEnc* enc, uint32_t targetBitrateBps,
                                uint32_t peakBitrateBps) {
  if (!enc || targetBitrateBps == 0) return VCNENC_ERR_INVALID_ARG;
  enc->cfg.targetBitrateBps = targetBitrateBps;
  enc->cfg.peakBitrateBps = peakBitrateBps;
  enc->rcDirty = true;
  return VCNENC_OK;
}

VcnEncStatus vcnenc_set_framerate(VcnEnc* enc, uint32_t fpsNum,
                                  uint32_t fpsDen) {
  if (!enc || fpsNum == 0 || fpsDen == 0) return VCNENC_ERR_INVALID_ARG;
  enc->cfg.fpsNum = fpsNum;
  enc->cfg.fpsDen = fpsDen;
  enc->rcDirty = true;
  return VCNENC_OK;
}

VcnEncStatus vcnenc_set_preset(VcnEnc* enc, VcnEncPreset preset) {
  if (!enc) return VCNENC_ERR_INVALID_ARG;
  enc->cfg.preset = preset;
  enc->presetDirty = true;
  return VCNENC_OK;
}

VcnEncStatus vcnenc_set_gop_length(VcnEnc* enc, uint32_t gopLength) {
  if (!enc || gopLength == 0) return VCNENC_ERR_INVALID_ARG;
  enc->cfg.gopLength = gopLength;
  return VCNENC_OK;
}

VcnEncStatus vcnenc_set_qp(VcnEnc* enc, uint32_t qpI, uint32_t qpP) {
  if (!enc || qpI > 51u || qpP > 51u) return VCNENC_ERR_INVALID_ARG;
  enc->cfg.qpI = qpI;
  enc->cfg.qpP = qpP;
  enc->qpDirty = true;
  return VCNENC_OK;
}

VcnEncStatus vcnenc_set_multipass_phase(VcnEnc* enc,
                                        VcnEncMultiPassPhase phase) {
  if (!enc) return VCNENC_ERR_INVALID_ARG;
  enc->cfg.multiPassPhase = phase;
  enc->rcDirty = true;
  return VCNENC_OK;
}

void vcnenc_packet_to_pass1_record(const VcnEncPacket* pkt,
                                   VcnEncPass1Record* outRec) {
  if (!pkt || !outRec) return;
  uint32_t bytes =
      (pkt->bitstreamBytes > UINT32_MAX) ? UINT32_MAX : (uint32_t)pkt->bitstreamBytes;
  vcnenc_mp_record_init(outRec, pkt->frameNumber, pkt->isKeyFrame,
                        pkt->sceneCutDetected, bytes, pkt->avgQp, pkt->ptsValue,
                        pkt->ptsTimescale, pkt->durValue, pkt->durTimescale);
}

void vcnenc_notify_wake(VcnEnc* enc) {
  if (!enc) return;
  vcn_sched_notify_wake(&enc->sched);
}

VcnEncStatus vcnenc_submit_frame(VcnEnc* enc, const VcnEncFrameInput* input) {
  if (!enc || !input) return VCNENC_ERR_INVALID_ARG;
  if (enc->inFlightCount >= VCNENC_MAX_INFLIGHT) return VCNENC_ERR_BUSY;

  bool wakeRecovery = vcn_sched_lease_stale(&enc->sched, &enc->lease);
  if (wakeRecovery) {
    enc->lease.sleepGeneration = enc->sched.sleepGeneration;
    enc->sessionInitialized = false;
    enc->rcDirty = true;
    enc->presetDirty = true;
    enc->forceNextIdr = true;
  }

  uint32_t gop = enc->cfg.gopLength ? enc->cfg.gopLength : 60u;
  bool isKeyFrame =
      enc->cfg.stillImageTileMode || enc->forceNextIdr ||
      input->forceKeyFrame ||
      // rolling intra refresh replaces the periodic key frames
      (enc->cfg.intraRefreshFrames < 2 && (enc->frameIndex % gop) == 0u);
  bool h264 = enc->cfg.codec == VCNENC_CODEC_H264;

  // The picture: an IDR, or a P picture referring to the last one.
  uint32_t n = isKeyFrame ? 0u : enc->picsSinceIdr + 1u;
  uint32_t picType =
      isKeyFrame ? RENCODE_PICTURE_TYPE_I : RENCODE_PICTURE_TYPE_P;
  uint32_t recIndex = isKeyFrame ? 0u : enc->lastRec ^ 1u;
  uint32_t refIndex = isKeyFrame ? 0xFFFFFFFFu : enc->lastRec;
  uint32_t poc =
      2u * n;  // H.264 pic_order_cnt_type 2, every picture a reference

  uint32_t slotIdx = enc->tailSlot;
  EncSlot* slot = &enc->slots[slotIdx];
  memset(slot, 0, sizeof(*slot));

  VcnIbWriter w;
  vcn_ib_init(&w, slot->ibStorage, VCNENC_IB_CAPACITY_DW);

  bool unified = (enc->lease.channel == VCN_CHAN_UNIFIED);
  VcnUnifiedIbMark mark;
  if (unified) {
    if (!vcn_uq_begin(&w, VCN_ENGINE_TYPE_ENCODE, &mark))
      return VCNENC_ERR_IB_OVERFLOW;
  }
  Ib ib = {&w, 0, 0, false};
  uint32_t taskId = enc->taskId;

  // Begin task, once per session: initialize, then rate control.
  bool begin = !enc->sessionInitialized;
  if (begin) {
    task_begin(&ib, enc, ++taskId, false);
    op(&ib, RENCODE_IB_OP_INITIALIZE);
    session_init(&ib, &enc->cfg);
    layer_control(&ib);
    rc_session_init(&ib, &enc->cfg);
    encode_latency(&ib, &enc->cfg);
    layer_select(&ib);
    rc_layer_init(&ib, &enc->cfg);
    layer_select(&ib);
    rc_per_pic(&ib, &enc->cfg);
    op(&ib, RENCODE_IB_OP_INIT_RC);
    op(&ib, RENCODE_IB_OP_INIT_RC_VBV_BUFFER_LEVEL);
    task_end(&ib);
  }

  // Encode task. A bitrate, frame rate or QP change since the begin task goes
  // in as the layer's packets again (no INIT_RC op).
  bool needRc = !begin && enc->rcDirty, needPic = !begin && enc->qpDirty;
  task_begin(&ib, enc, ++taskId, true);
  slice_control(&ib, &enc->cfg);
  if (needRc || needPic) {
    layer_control(&ib);
    if (needRc) {
      layer_select(&ib);
      rc_layer_init(&ib, &enc->cfg);
    }
    if (needPic) {
      layer_select(&ib);
      rc_per_pic(&ib, &enc->cfg);
    }
  }
  layer_select(&ib);
  quality_params(&ib, &enc->cfg);
  slice_control(&ib, &enc->cfg);
  spec_misc(&ib, enc);
  deblocking_filter(&ib, &enc->cfg);
  if (h264) {
    VcnSliceHeaderTemplate t;
    if (!vcnenc_h264_slice_header_template(
            isKeyFrame, n % (1u << VCNENC_H264_LOG2_MAX_FRAME_NUM),
            enc->idrCount & 0xFFFFu, true, &t))
      return VCNENC_ERR_INVALID_ARG;
    slice_header(&ib, &t);
  } else {
    VcnSliceHeaderTemplate t;  // HEVC: POC n, 8 bits of it in the slice
    if (!vcnenc_hevc_slice_header_template(
            isKeyFrame, n % (1u << VCNENC_HEVC_LOG2_MAX_POC_LSB), true,
            enc->cfg.hevcLoopFilterAcrossSlices, &t))
      return VCNENC_ERR_INVALID_ARG;
    slice_header(&ib, &t);
  }
  encode_params(&ib, enc, input, picType, refIndex, recIndex);
  if (h264)
    encode_params_h264(&ib, poc, !isKeyFrame, enc->refPicType, enc->refPoc);
  context_buffer(&ib, enc);
  bitstream_buffer(&ib, enc, slotIdx);
  feedback_buffer(&ib, enc, slotIdx);
  intra_refresh(&ib, enc, isKeyFrame, n);
  qp_map(&ib, enc);
  encode_statistics(&ib, enc, slotIdx);
  input_output_format(&ib, &enc->cfg);
  op(&ib, preset_opcode(enc->cfg.preset));
  op(&ib, RENCODE_IB_OP_ENCODE);
  task_end(&ib);
  if (w.overflow) return VCNENC_ERR_IB_OVERFLOW;

  if (unified) {
    if (!vcn_ib_pad_align(&w, 16u, VCN_ENC_CMD_NO_OP) ||
        !vcn_uq_end(&w, &mark, NULL)) {
      return VCNENC_ERR_IB_OVERFLOW;
    }
  }

  uint64_t fence = enc->nextFence++;
  int rc = enc->backend.submitIb(enc->backend.ctx, enc->lease.instance,
                                 enc->lease.channel, slotIdx, slot->ibStorage,
                                 w.lenDw, fence);
  if (rc != 0) return VCNENC_ERR_BACKEND;

  slot->inFlight = true;
  slot->frameNumber = enc->frameIndex++;
  slot->isKeyFrame = isKeyFrame;
  slot->wasWakeRecovery = wakeRecovery;
  slot->fenceSeq = fence;
  slot->ptsValue = input->ptsValue;
  slot->ptsTimescale = input->ptsTimescale;
  slot->durValue = input->durValue;
  slot->durTimescale = input->durTimescale;
  slot->userContext = input->userContext;
  slot->ibLenDw = w.lenDw;

  enc->sessionInitialized = true;
  enc->rcDirty = false;
  enc->qpDirty = false;
  enc->presetDirty = false;
  enc->forceNextIdr = false;
  enc->taskId = taskId;
  enc->picsSinceIdr = n;
  if (isKeyFrame) enc->idrCount++;
  enc->lastRec = recIndex;
  enc->refPicType = picType;
  enc->refPoc = poc;
  enc->tailSlot = (enc->tailSlot + 1u) % VCNENC_MAX_INFLIGHT;
  enc->inFlightCount++;
  return VCNENC_OK;
}

VcnEncStatus vcnenc_poll_complete(VcnEnc* enc, VcnEncPacket* outPacket) {
  if (!enc || !outPacket) return VCNENC_ERR_INVALID_ARG;
  if (enc->inFlightCount == 0) return VCNENC_ERR_INVALID_ARG;

  uint32_t slotIdx = enc->headSlot;
  EncSlot* slot = &enc->slots[slotIdx];
  const uint8_t* bs = NULL;
  size_t bsLen = 0;
  int rc = enc->backend.waitFence(enc->backend.ctx, slotIdx, slot->fenceSeq,
                                  &bs, &bsLen);

  memset(outPacket, 0, sizeof(*outPacket));
  outPacket->slotIndex = slotIdx;
  outPacket->frameNumber = slot->frameNumber;
  outPacket->isKeyFrame = slot->isKeyFrame;
  outPacket->wasWakeRecovery = slot->wasWakeRecovery;
  outPacket->fenceSeq = slot->fenceSeq;
  outPacket->bitstreamData = bs;
  outPacket->bitstreamBytes = bsLen;
  outPacket->avgQp = slot->isKeyFrame ? enc->cfg.qpI : enc->cfg.qpP;
  outPacket->sceneCutDetected = slot->isKeyFrame && slot->frameNumber > 0u;
  outPacket->ptsValue = slot->ptsValue;
  outPacket->ptsTimescale = slot->ptsTimescale;
  outPacket->durValue = slot->durValue;
  outPacket->durTimescale = slot->durTimescale;
  outPacket->userContext = slot->userContext;
  outPacket->status = (rc == 0) ? VCNENC_OK : VCNENC_ERR_BACKEND;

  slot->inFlight = false;
  enc->headSlot = (enc->headSlot + 1u) % VCNENC_MAX_INFLIGHT;
  enc->inFlightCount--;
  return outPacket->status;
}

size_t vcnenc_inflight_count(const VcnEnc* enc) {
  return enc ? enc->inFlightCount : 0;
}

uint32_t vcnenc_context_buffer_bytes(const VcnEnc* enc) {
  return enc ? enc->ctxBytes : 0u;
}

bool vcnenc_buffers(const VcnEnc* enc, VcnEncBuffers* out) {
  if (!enc || !out) return false;
  memset(out, 0, sizeof(*out));
  out->session = enc->sessionCtxAddr;
  out->context = enc->contextBufAddr;
  for (int i = 0; i < VCNENC_MAX_INFLIGHT; i++) {
    out->bitstream[i] = enc->bitstreamBufAddr[i];
    out->feedback[i] = enc->feedbackBufAddr[i];
    out->stats[i] = enc->statsBufAddr[i];
  }
  out->bitstreamBytes = enc->bitstreamBufBytes;
  out->contextBytes = enc->ctxBytes;
  out->level = enc->level;
  return true;
}

static void stream_params(const VcnEnc* enc, VcnH264StreamParams* p) {
  memset(p, 0, sizeof(*p));
  p->width = enc->cfg.width;
  p->height = enc->cfg.height;
  p->fpsNum = fps_num(&enc->cfg);
  p->fpsDen = fps_den(&enc->cfg);
  p->peakBitrateBps = peak_bps(&enc->cfg);
  p->fullRange = enc->cfg.fullRange;
  // ISO/IEC 23091-2: BT.709, or BT.2020 with PQ
  p->colourPrimaries = enc->cfg.hdrPqBt2020 ? 9 : 1;
  p->transferCharacteristics = enc->cfg.hdrPqBt2020 ? 16 : 1;
  p->matrixCoefficients = enc->cfg.hdrPqBt2020 ? 9 : 1;
  p->levelIdc = enc->level;
  p->cabac = true;
}

bool vcnenc_h264_parameter_sets(const VcnEnc* enc, uint8_t* sps, size_t spsCap,
                                size_t* spsLen, uint8_t* pps, size_t ppsCap,
                                size_t* ppsLen) {
  if (!enc || enc->cfg.codec != VCNENC_CODEC_H264 || !spsLen || !ppsLen)
    return false;
  VcnH264StreamParams p;
  stream_params(enc, &p);
  *spsLen = vcnenc_h264_write_sps(&p, sps, spsCap);
  *ppsLen = vcnenc_h264_write_pps(&p, pps, ppsCap);
  return *spsLen && *ppsLen;
}

static void hevc_params(const VcnEnc* enc, VcnHevcStreamParams* p) {
  memset(p, 0, sizeof(*p));
  p->width = enc->cfg.width;
  p->height = enc->cfg.height;
  p->codedWidth = coded_width(&enc->cfg);
  p->codedHeight = coded_height(&enc->cfg);
  p->fpsNum = fps_num(&enc->cfg);
  p->fpsDen = fps_den(&enc->cfg);
  p->peakBitrateBps = peak_bps(&enc->cfg);
  p->tenBit = enc->cfg.tenBit;
  p->fullRange = enc->cfg.fullRange;
  p->colourPrimaries = enc->cfg.hdrPqBt2020 ? 9 : 1;
  p->transferCharacteristics = enc->cfg.hdrPqBt2020 ? 16 : 1;
  p->matrixCoefficients = enc->cfg.hdrPqBt2020 ? 9 : 1;
  p->levelIdc = enc->level;
  p->log2MinCbMinus3 = VCNENC_HEVC_MIN_CB_MINUS3;
  p->amp = true;  // SPEC_MISC amp_disabled 0
  p->sao = true;  // DEBLOCKING_FILTER disable_sao 0
  p->strongIntraSmoothing = true;
  p->cuQpDelta = hevc_cu_qp_delta(&enc->cfg) != 0;
  p->loopFilterAcrossSlices = enc->cfg.hevcLoopFilterAcrossSlices;
  p->cbQpOffset = (int8_t)enc->cfg.hevcDeblockCbQpOffset;
  p->crQpOffset = (int8_t)enc->cfg.hevcDeblockCrQpOffset;
}

bool vcnenc_hevc_parameter_sets(const VcnEnc* enc, uint8_t* vps, size_t vpsCap,
                                size_t* vpsLen, uint8_t* sps, size_t spsCap,
                                size_t* spsLen, uint8_t* pps, size_t ppsCap,
                                size_t* ppsLen) {
  if (!enc || enc->cfg.codec != VCNENC_CODEC_HEVC || !vpsLen || !spsLen ||
      !ppsLen)
    return false;
  VcnHevcStreamParams p;
  hevc_params(enc, &p);
  *vpsLen = vcnenc_hevc_write_vps(&p, vps, vpsCap);
  *spsLen = vcnenc_hevc_write_sps(&p, sps, spsCap);
  *ppsLen = vcnenc_hevc_write_pps(&p, pps, ppsCap);
  return *vpsLen && *spsLen && *ppsLen;
}

VcnEncStatus vcnenc_set_qp_map(VcnEnc* enc, uint32_t qpMapType,
                               uint64_t qpMapGpuAddr, uint32_t qpMapPitch) {
  if (!enc) return VCNENC_ERR_INVALID_ARG;
  if (qpMapType != RENCODE_QP_MAP_TYPE_NONE &&
      qpMapType != RENCODE_QP_MAP_TYPE_DELTA &&
      qpMapType != RENCODE_QP_MAP_TYPE_MAP_PA) {
    return VCNENC_ERR_INVALID_ARG;
  }
  if (qpMapType != RENCODE_QP_MAP_TYPE_NONE && qpMapGpuAddr == 0u) {
    return VCNENC_ERR_INVALID_ARG;
  }
  enc->cfg.qpMapType = qpMapType;
  enc->cfg.qpMapGpuAddr = qpMapGpuAddr;
  enc->cfg.qpMapPitch = qpMapPitch;
  return VCNENC_OK;
}

uint32_t vcnenc_qp_map_grid(const VcnEncConfig* cfg, uint32_t* outCols,
                            uint32_t* outRows, uint32_t* outPitch) {
  if (!cfg || cfg->width == 0 || cfg->height == 0) return 0u;
  uint32_t unit = (cfg->codec == VCNENC_CODEC_HEVC) ? 64u : 16u;
  uint32_t cols = (cfg->width + unit - 1u) / unit;
  uint32_t rows = (cfg->height + unit - 1u) / unit;
  uint32_t pitch = cfg->qpMapPitch ? cfg->qpMapPitch : cols;
  if (outCols) *outCols = cols;
  if (outRows) *outRows = rows;
  if (outPitch) *outPitch = pitch;
  return pitch * rows * (uint32_t)sizeof(uint32_t);
}

uint32_t vcnenc_stats_buffer_bytes(const VcnEncConfig* cfg) {
  if (!cfg || cfg->width == 0 || cfg->height == 0) return 0u;
  uint32_t unit = (cfg->codec == VCNENC_CODEC_HEVC) ? 64u : 16u;
  uint32_t cols = (cfg->width + unit - 1u) / unit;
  uint32_t rows = (cfg->height + unit - 1u) / unit;
  // Matches Vcn3Encoder::configStatsBuffer (0x7ffb086520ac):
  // HEVC uses 64x64 CTBs with row pitch ((h+63)>>4)&~3; H.264 uses MB*4.
  uint32_t gridBytes = cols * rows * 4u;
  uint32_t headerBytes = (uint32_t)sizeof(VcnEncStatsType0);
  uint32_t total = headerBytes > gridBytes ? headerBytes : gridBytes;
  return (total + 63u) & ~63u;
}

VcnLease vcnenc_active_lease(const VcnEnc* enc) {
  VcnLease z = {0, VCN_CHAN_UNIFIED, 0};
  return (enc && enc->hasLease) ? enc->lease : z;
}
