// Cleanroom AMD VCN 2.0/3.0 hardware encoder core implementation.

#include "vcnenc.h"

#include <stdlib.h>
#include <string.h>

int vcnenc_gpu_armed = 0;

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
  uint32_t bitstreamBufBytes;

  uint32_t frameIndex;
  uint64_t nextFence;
  bool sessionInitialized;
  bool rcDirty;
  bool presetDirty;
  bool forceNextIdr;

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
      return VCN_ENC_IB_OP_SET_SPEED_ENCODING_MODE;
    case VCNENC_PRESET_QUALITY:
      return VCN_ENC_IB_OP_SET_QUALITY_ENCODING_MODE;
    case VCNENC_PRESET_BALANCE:
    default:
      return VCN_ENC_IB_OP_SET_BALANCE_ENCODING_MODE;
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

static bool emit_session_init(VcnIbWriter* w, const VcnEncConfig* cfg) {
  uint32_t align = (cfg->codec == VCNENC_CODEC_HEVC) ? 64u : 16u;
  uint32_t alignedW = align_up(cfg->width, align);
  uint32_t alignedH = align_up(cfg->height, align);
  uint32_t std = (cfg->codec == VCNENC_CODEC_HEVC)
                     ? RENCODE_ENCODE_STANDARD_HEVC
                     : RENCODE_ENCODE_STANDARD_H264;
  // 11 dwords (44 bytes).
  return vcn_ib_put(w, 44u) && vcn_ib_put(w, RENCODE_IB_PARAM_SESSION_INIT) &&
         vcn_ib_put(w, std) && vcn_ib_put(w, alignedW) &&
         vcn_ib_put(w, alignedH) && vcn_ib_put(w, 0u) /* preencode */ &&
         vcn_ib_put(w, 0u) /* preencode chroma */ &&
         vcn_ib_put(w, 0u) /* slice_output_enabled */ &&
         vcn_ib_put(w, alignedW - cfg->width) /* crop right */ &&
         vcn_ib_put(w, alignedH - cfg->height) /* crop bottom */ &&
         vcn_ib_put(w, 0u) /* display remote */;
}

static bool emit_layer_control(VcnIbWriter* w) {
  return vcn_ib_put(w, 16u) && vcn_ib_put(w, RENCODE_IB_PARAM_LAYER_CONTROL) &&
         vcn_ib_put(w, 1u) /* max_num_temporal_layers */ &&
         vcn_ib_put(w, 1u) /* num_temporal_layers */;
}

static bool emit_layer_select(VcnIbWriter* w) {
  return vcn_ib_put(w, 12u) && vcn_ib_put(w, RENCODE_IB_PARAM_LAYER_SELECT) &&
         vcn_ib_put(w, 0u) /* temporal_layer_index */;
}

static bool emit_slice_control(VcnIbWriter* w, const VcnEncConfig* cfg) {
  uint32_t block = (cfg->codec == VCNENC_CODEC_HEVC) ? 64u : 16u;
  uint32_t blocksPerFrame =
      ((cfg->width + block - 1u) / block) * ((cfg->height + block - 1u) / block);
  uint32_t paramId = (cfg->codec == VCNENC_CODEC_HEVC)
                         ? RENCODE_HEVC_IB_PARAM_SLICE_CONTROL
                         : RENCODE_H264_IB_PARAM_SLICE_CONTROL;
  return vcn_ib_put(w, 16u) && vcn_ib_put(w, paramId) &&
         vcn_ib_put(w, 0u) /* FIXED_MBS / FIXED_CTBS */ &&
         vcn_ib_put(w, blocksPerFrame);
}

static bool emit_spec_misc(VcnIbWriter* w, const VcnEncConfig* cfg) {
  if (cfg->codec == VCNENC_CODEC_HEVC) {
    return vcn_ib_put(w, 36u) &&
           vcn_ib_put(w, RENCODE_HEVC_IB_PARAM_SPEC_MISC) &&
           vcn_ib_put(w, 1u) /* log2_min_luma_coding_block_size_minus3 = 8x8 */ &&
           vcn_ib_put(w, 0u) /* amp_disabled */ &&
           vcn_ib_put(w, 1u) /* strong_intra_smoothing_enabled */ &&
           vcn_ib_put(w, 0u) /* constrained_intra_pred_flag */ &&
           vcn_ib_put(w, 0u) /* cabac_init_flag */ &&
           vcn_ib_put(w, 0u) /* half_pel_enabled */ &&
           vcn_ib_put(w, 1u) /* quarter_pel_enabled */;
  }
  return vcn_ib_put(w, 36u) &&
         vcn_ib_put(w, RENCODE_H264_IB_PARAM_SPEC_MISC) &&
         vcn_ib_put(w, 0u) /* constrained_intra_pred_flag */ &&
         vcn_ib_put(w, 1u) /* cabac_enable */ &&
         vcn_ib_put(w, 0u) /* cabac_init_idc */ &&
         vcn_ib_put(w, 0u) /* half_pel_enabled */ &&
         vcn_ib_put(w, 1u) /* quarter_pel_enabled */ &&
         vcn_ib_put(w, 0u) /* profile_idc_override */ &&
         vcn_ib_put(w, 0u) /* level_idc_override */;
}

static bool emit_deblocking_filter(VcnIbWriter* w, const VcnEncConfig* cfg) {
  if (cfg->codec == VCNENC_CODEC_HEVC) {
    // HEVC deblocking filter: carries loop_filter_across_slices_enabled plus
    // explicit Cb/Cr QP offsets (applied to both PPS and slice headers so
    // 10-bit Main10 chroma matches reference decoders).
    return vcn_ib_put(w, 32u) &&
           vcn_ib_put(w, RENCODE_HEVC_IB_PARAM_DEBLOCKING_FILTER) &&
           vcn_ib_put(w, cfg->hevcLoopFilterAcrossSlices ? 1u : 0u) &&
           vcn_ib_put(w, 0u) /* deblocking_filter_disabled */ &&
           vcn_ib_put(w, 0u) /* beta_offset_div2 */ &&
           vcn_ib_put(w, 0u) /* tc_offset_div2 */ &&
           vcn_ib_put(w, (uint32_t)cfg->hevcDeblockCbQpOffset) &&
           vcn_ib_put(w, (uint32_t)cfg->hevcDeblockCrQpOffset);
  }
  return vcn_ib_put(w, 20u) &&
         vcn_ib_put(w, RENCODE_H264_IB_PARAM_DEBLOCKING_FILTER) &&
         vcn_ib_put(w, 0u) /* disable_deblocking_filter_idc */ &&
         vcn_ib_put(w, 0u) /* alpha_c0_offset_div2 */ &&
         vcn_ib_put(w, 0u) /* beta_offset_div2 */;
}

static bool emit_rc_session_and_layer(VcnIbWriter* w, const VcnEncConfig* cfg) {
  bool llrc = (cfg->rcMode == VCNENC_RC_LLRC_CBR);
  uint32_t method = rc_method_code(cfg->rcMode);
  uint32_t target = cfg->targetBitrateBps ? cfg->targetBitrateBps : 8000000u;
  uint32_t peak = (cfg->rcMode == VCNENC_RC_CBR || llrc)
                      ? target
                      : (cfg->peakBitrateBps >= target ? cfg->peakBitrateBps
                                                       : target);
  uint32_t fpsNum = cfg->fpsNum ? cfg->fpsNum : 30u;
  uint32_t fpsDen = cfg->fpsDen ? cfg->fpsDen : 1u;

  // VBV buffer size: 1-frame VBV for LLRC (strict low-latency CBR), else 1 sec.
  uint64_t frameBits = ((uint64_t)target * (uint64_t)fpsDen) / (uint64_t)fpsNum;
  if (frameBits < 16384u) frameBits = 16384u;
  uint32_t vbvSize = llrc ? (uint32_t)frameBits : target;
  uint32_t vbvInitLevel = llrc ? (vbvSize / 2u) : ((vbvSize * 3u) / 4u);

  // RC_SESSION_INIT (4 dwords = 16B).
  if (!vcn_ib_put(w, 16u) ||
      !vcn_ib_put(w, RENCODE_IB_PARAM_RATE_CONTROL_SESSION_INIT) ||
      !vcn_ib_put(w, method) ||
      !vcn_ib_put(w, vbvInitLevel)) {
    return false;
  }

  // RC_LAYER_INIT (11 dwords = 44B).
  return vcn_ib_put(w, 44u) &&
         vcn_ib_put(w, RENCODE_IB_PARAM_RATE_CONTROL_LAYER_INIT) &&
         vcn_ib_put(w, target) && vcn_ib_put(w, peak) &&
         vcn_ib_put(w, fpsNum) && vcn_ib_put(w, fpsDen) &&
         vcn_ib_put(w, vbvSize) &&
         vcn_ib_put(w, (uint32_t)frameBits) /* avg_target_bits_per_picture */ &&
         vcn_ib_put(w, llrc ? (uint32_t)frameBits : 0u) /* peak_bits_per_pic_idx */ &&
         vcn_ib_put(w, 0u) /* peak_bits_per_pic_frac */ &&
         vcn_ib_put(w, llrc ? 1u : 0u) /* llrc_flag */;
}

static bool emit_rc_per_picture(VcnIbWriter* w, const VcnEncConfig* cfg,
                                bool isKeyFrame) {
  bool llrc = (cfg->rcMode == VCNENC_RC_LLRC_CBR);
  bool cbr = (cfg->rcMode == VCNENC_RC_CBR || llrc);
  uint32_t qp = isKeyFrame ? cfg->qpI : cfg->qpP;
  uint32_t minQp = 10u;
  uint32_t maxQp = 51u;
  uint32_t enforceHrd = (cbr || llrc) ? 1u : 0u;
  uint32_t fillerEnable = (cfg->rcMode == VCNENC_RC_CBR) ? 1u : 0u;  // LLRC: no filler!
  uint32_t skipEnable = 0u;  // LLRC never skips frames silently.

  // 11 dwords (44B).
  return vcn_ib_put(w, 44u) &&
         vcn_ib_put(w, RENCODE_IB_PARAM_RATE_CONTROL_PER_PICTURE) &&
         vcn_ib_put(w, qp) && vcn_ib_put(w, minQp) && vcn_ib_put(w, maxQp) &&
         vcn_ib_put(w, 0u) /* max_au_size */ &&
         vcn_ib_put(w, 0u) /* enabled_qp_map */ &&
         vcn_ib_put(w, 0u) /* qp_map_type */ &&
         vcn_ib_put(w, skipEnable) && vcn_ib_put(w, enforceHrd) &&
         vcn_ib_put(w, fillerEnable);
}

static bool emit_input_output_format(VcnIbWriter* w, const VcnEncConfig* cfg) {
  uint32_t bitDepth = cfg->tenBit ? RENCODE_COLOR_BIT_DEPTH_10_BIT
                                  : RENCODE_COLOR_BIT_DEPTH_8_BIT;
  uint32_t packing = cfg->tenBit ? RENCODE_COLOR_PACKING_FORMAT_P010
                                 : RENCODE_COLOR_PACKING_FORMAT_NV12;
  uint32_t volume = cfg->hdrPqBt2020 ? RENCODE_COLOR_VOLUME_G2084_BT2020
                                     : RENCODE_COLOR_VOLUME_G22_BT709;
  uint32_t range = cfg->fullRange ? RENCODE_COLOR_RANGE_FULL
                                  : RENCODE_COLOR_RANGE_STUDIO;

  // INPUT_FORMAT (9 dwords = 36B).
  if (!vcn_ib_put(w, 36u) || !vcn_ib_put(w, RENCODE_IB_PARAM_INPUT_FORMAT) ||
      !vcn_ib_put(w, volume) || !vcn_ib_put(w, 0u) /* color_space */ ||
      !vcn_ib_put(w, range) || !vcn_ib_put(w, 0u) /* chroma_subsampling 4:2:0 */ ||
      !vcn_ib_put(w, 0u) /* chroma_location */ ||
      !vcn_ib_put(w, bitDepth) || !vcn_ib_put(w, packing)) {
    return false;
  }

  // OUTPUT_FORMAT (8 dwords = 32B).
  return vcn_ib_put(w, 32u) && vcn_ib_put(w, RENCODE_IB_PARAM_OUTPUT_FORMAT) &&
         vcn_ib_put(w, volume) && vcn_ib_put(w, range) &&
         vcn_ib_put(w, 0u) /* chroma_location */ &&
         vcn_ib_put(w, bitDepth) && vcn_ib_put(w, bitDepth) &&
         vcn_ib_put(w, 0u);
}

static bool emit_quality_params(VcnIbWriter* w, const VcnEncConfig* cfg) {
  uint32_t vbaq = (cfg->preset == VCNENC_PRESET_QUALITY) ? 1u : 0u;
  uint32_t sceneChange = (cfg->rcMode != VCNENC_RC_LLRC_CBR) ? 1u : 0u;
  return vcn_ib_put(w, 24u) && vcn_ib_put(w, RENCODE_IB_PARAM_QUALITY_PARAMS) &&
         vcn_ib_put(w, vbaq) && vcn_ib_put(w, sceneChange) &&
         vcn_ib_put(w, 0u) /* scene_change_sensitivity */ &&
         vcn_ib_put(w, 0u) /* vbaq_strength */;
}

static bool emit_encode_buffers_and_params(VcnIbWriter* w, VcnEnc* enc,
                                           uint32_t slotIndex,
                                           const VcnEncFrameInput* in,
                                           bool isKeyFrame) {
  uint32_t picType = isKeyFrame ? RENCODE_PICTURE_TYPE_I : RENCODE_PICTURE_TYPE_P;

  // ENCODE_CONTEXT_BUFFER (6 dwords = 24B).
  if (!vcn_ib_put(w, 24u) ||
      !vcn_ib_put(w, RENCODE_IB_PARAM_ENCODE_CONTEXT_BUFFER) ||
      !vcn_ib_put_u64_hi_lo(w, enc->contextBufAddr) ||
      !vcn_ib_put(w, 0u) /* swizzle_mode */ ||
      !vcn_ib_put(w, 1u) /* dpb_num_slots */) {
    return false;
  }

  // VIDEO_BITSTREAM_BUFFER (7 dwords = 28B).
  if (!vcn_ib_put(w, 28u) ||
      !vcn_ib_put(w, RENCODE_IB_PARAM_VIDEO_BITSTREAM_BUFFER) ||
      !vcn_ib_put(w, 0u) /* LINEAR */ ||
      !vcn_ib_put_u64_hi_lo(w, enc->bitstreamBufAddr[slotIndex]) ||
      !vcn_ib_put(w, enc->bitstreamBufBytes) ||
      !vcn_ib_put(w, 0u) /* data_offset */) {
    return false;
  }

  // FEEDBACK_BUFFER (7 dwords = 28B).
  if (!vcn_ib_put(w, 28u) ||
      !vcn_ib_put(w, RENCODE_IB_PARAM_FEEDBACK_BUFFER) ||
      !vcn_ib_put(w, 0u) /* LINEAR */ ||
      !vcn_ib_put_u64_hi_lo(w, enc->feedbackBufAddr[slotIndex]) ||
      !vcn_ib_put(w, 4096u) /* feedback_size */ ||
      !vcn_ib_put(w, 0u) /* data_offset */) {
    return false;
  }

  // ENCODE_PARAMS (12 dwords = 48B).
  return vcn_ib_put(w, 48u) && vcn_ib_put(w, RENCODE_IB_PARAM_ENCODE_PARAMS) &&
         vcn_ib_put(w, picType) &&
         vcn_ib_put(w, enc->bitstreamBufBytes) /* allowed_max_bitstream_size */ &&
         vcn_ib_put_u64_hi_lo(w, in->lumaGpuAddr) &&
         vcn_ib_put_u64_hi_lo(w, in->chromaGpuAddr) &&
         vcn_ib_put(w, in->lumaPitchBytes) &&
         vcn_ib_put(w, in->chromaPitchBytes) &&
         vcn_ib_put(w, 0u) /* input_pic_swizzle_mode */ &&
         vcn_ib_put(w, isKeyFrame ? 0u : 1u) /* reference_picture_index */;
}

VcnEncStatus vcnenc_create(const VcnEncConfig* cfg,
                           const VcnEncBackend* backend, VcnEnc** outEnc) {
  if (!cfg || !backend || !backend->submitIb || !backend->waitFence || !outEnc)
    return VCNENC_ERR_INVALID_ARG;
  *outEnc = NULL;

  if (cfg->width < 64u || cfg->height < 64u || (cfg->width & 1u) ||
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
  enc->sessionCtxAddr = 0x0000001000010000ULL;
  enc->contextBufAddr = 0x0000001000100000ULL;
  enc->bitstreamBufBytes = 4u * 1024u * 1024u;
  for (int i = 0; i < VCNENC_MAX_INFLIGHT; i++) {
    enc->bitstreamBufAddr[i] = 0x0000001001000000ULL + (uint64_t)i * 0x00400000ULL;
    enc->feedbackBufAddr[i] = 0x0000001002000000ULL + (uint64_t)i * 0x00010000ULL;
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
    uint32_t closeIb[64];
    VcnIbWriter w;
    vcn_ib_init(&w, closeIb, 64);
    bool unified = (enc->lease.channel == VCN_CHAN_UNIFIED);
    if (vcn_enc_build_destroy_ib(&w, enc->sessionHandle, enc->sessionCtxAddr,
                                 unified)) {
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
  enc->rcDirty = true;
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
  bool isKeyFrame = enc->cfg.stillImageTileMode || enc->forceNextIdr ||
                    input->forceKeyFrame || (enc->frameIndex % gop) == 0u;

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

  size_t payloadStart = w.lenDw;
  if (!vcn_enc_emit_session_info(&w, enc->sessionHandle, enc->sessionCtxAddr))
    return VCNENC_ERR_IB_OVERFLOW;
  size_t taskBytesSlot = w.lenDw + 2u;
  if (!vcn_enc_emit_task_info(&w, 0u, enc->frameIndex + 1u, 1u))
    return VCNENC_ERR_IB_OVERFLOW;

  bool needInit = !enc->sessionInitialized;
  if (needInit) {
    if (!emit_session_init(&w, &enc->cfg) || !emit_layer_control(&w) ||
        !emit_slice_control(&w, &enc->cfg) || !emit_spec_misc(&w, &enc->cfg) ||
        !emit_deblocking_filter(&w, &enc->cfg) ||
        !emit_input_output_format(&w, &enc->cfg) ||
        !emit_quality_params(&w, &enc->cfg)) {
      return VCNENC_ERR_IB_OVERFLOW;
    }
  }

  if (needInit || enc->rcDirty) {
    if (!emit_layer_select(&w) || !emit_rc_session_and_layer(&w, &enc->cfg)) {
      return VCNENC_ERR_IB_OVERFLOW;
    }
  }

  if (!emit_rc_per_picture(&w, &enc->cfg, isKeyFrame) ||
      !emit_encode_buffers_and_params(&w, enc, slotIdx, input, isKeyFrame)) {
    return VCNENC_ERR_IB_OVERFLOW;
  }

  if (needInit) {
    if (!vcn_enc_emit_op(&w, VCN_ENC_IB_OP_INITIALIZE))
      return VCNENC_ERR_IB_OVERFLOW;
  }
  if (needInit || enc->rcDirty) {
    if (!vcn_enc_emit_op(&w, VCN_ENC_IB_OP_INIT_RC) ||
        !vcn_enc_emit_op(&w, VCN_ENC_IB_OP_INIT_RC_VBV_BUFFER_LEVEL)) {
      return VCNENC_ERR_IB_OVERFLOW;
    }
  }
  if (needInit || enc->presetDirty) {
    if (!vcn_enc_emit_op(&w, preset_opcode(enc->cfg.preset))) {
      return VCNENC_ERR_IB_OVERFLOW;
    }
  }
  if (!vcn_enc_emit_op(&w, VCN_ENC_IB_OP_ENCODE)) {
    return VCNENC_ERR_IB_OVERFLOW;
  }

  w.buf[taskBytesSlot] = (uint32_t)((w.lenDw - payloadStart) * 4u);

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
  enc->presetDirty = false;
  enc->forceNextIdr = false;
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

VcnLease vcnenc_active_lease(const VcnEnc* enc) {
  VcnLease z = {0, VCN_CHAN_UNIFIED, 0};
  return (enc && enc->hasLease) ? enc->lease : z;
}
