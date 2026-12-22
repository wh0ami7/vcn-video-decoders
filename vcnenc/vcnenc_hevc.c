#include "vcnenc_hevc.h"

#include <string.h>

#include "vcnenc_msg.h"

// ---- levels (Table A.8, Main tier)
// -------------------------------------------

typedef struct {
  uint8_t idc;  // 30 x level
  uint64_t maxLumaPs, maxLumaSr;
  uint32_t maxBrKbps;
} HevcLevel;
static const HevcLevel kLevels[] = {
    {30, 36864, 552960, 128},
    {60, 122880, 3686400, 1500},
    {63, 245760, 7372800, 3000},
    {90, 552960, 16588800, 6000},
    {93, 983040, 33177600, 10000},
    {120, 2228224, 66846720, 12000},
    {123, 2228224, 133693440, 20000},
    {150, 8912896, 267386880, 25000},
    {153, 8912896, 534773760, 40000},
    {156, 8912896, 1069547520, 60000},
    {180, 35651584, 1069547520, 60000},
    {183, 35651584, 2139095040, 120000},
    {186, 35651584, 4278190080ull, 240000},
};

uint8_t vcnenc_hevc_pick_level(uint32_t codedWidth, uint32_t codedHeight,
                               uint32_t fpsNum, uint32_t fpsDen,
                               uint32_t peakBitrateBps) {
  if (!codedWidth || !codedHeight) return 0;
  if (!fpsNum || !fpsDen) {
    fpsNum = 30;
    fpsDen = 1;
  }
  uint64_t ps = (uint64_t)codedWidth * codedHeight;
  uint64_t srCeil = (ps * fpsNum + fpsDen - 1) / fpsDen;
  for (size_t i = 0; i < sizeof(kLevels) / sizeof(kLevels[0]); i++) {
    const HevcLevel* l = &kLevels[i];
    uint64_t lim = 8ull * l->maxLumaPs;  // A.4.1: each dimension <= sqrt(lim)
    if (ps > l->maxLumaPs || (uint64_t)codedWidth * codedWidth > lim ||
        (uint64_t)codedHeight * codedHeight > lim)
      continue;
    if (srCeil > l->maxLumaSr) continue;
    if (peakBitrateBps && peakBitrateBps > (uint64_t)l->maxBrKbps * 1000u)
      continue;
    return l->idc;
  }
  return 0;
}

// ---- parameter sets --------------------------------------------------------

static bool params_ok(const VcnHevcStreamParams* p) {
  return p && p->width >= 16 && p->height >= 16 && !(p->width & 1) &&
         !(p->height & 1) && p->codedWidth >= p->width &&
         p->codedHeight >= p->height && !(p->codedWidth & 7) &&
         !(p->codedHeight & 7) && p->codedWidth <= 8192 &&
         p->codedHeight <= 8192 && p->log2MinCbMinus3 <= 3;
}

static uint8_t level_of(const VcnHevcStreamParams* p) {
  return p->levelIdc
             ? p->levelIdc
             : vcnenc_hevc_pick_level(p->codedWidth, p->codedHeight, p->fpsNum,
                                      p->fpsDen, p->peakBitrateBps);
}

// profile_tier_level(1, 0): Main or Main10, Main tier, progressive frames
static void ptl(VcnBitWriter* w, const VcnHevcStreamParams* p, uint8_t level) {
  vcn_bw_bits(w, 0, 2);                  // general_profile_space
  vcn_bw_bits(w, 0, 1);                  // general_tier_flag: Main
  vcn_bw_bits(w, p->tenBit ? 2 : 1, 5);  // general_profile_idc
  // general_profile_compatibility_flag[0..31], flag j at bit 31 - j: Main is
  // also Main10-compatible (A.3.2)
  vcn_bw_bits(w, p->tenBit ? 0x20000000u : 0x60000000u, 32);
  vcn_bw_bits(w, 1, 1);   // general_progressive_source_flag
  vcn_bw_bits(w, 0, 1);   // general_interlaced_source_flag
  vcn_bw_bits(w, 0, 1);   // general_non_packed_constraint_flag
  vcn_bw_bits(w, 1, 1);   // general_frame_only_constraint_flag
  vcn_bw_bits(w, 0, 32);  // general_reserved_zero_43bits, general_inbld_flag
  vcn_bw_bits(w, 0, 12);
  vcn_bw_bits(w, level, 8);  // general_level_idc
}

static void timing(VcnBitWriter* w, const VcnHevcStreamParams* p) {
  uint32_t num = p->fpsNum ? p->fpsNum : 30, den = p->fpsDen ? p->fpsDen : 1;
  vcn_bw_bits(w, den, 32);  // num_units_in_tick
  vcn_bw_bits(w, num, 32);  // time_scale: one tick per picture
  vcn_bw_bits(w, 0, 1);     // poc_proportional_to_timing_flag
}

// the DPB: the picture being decoded and its reference; nothing reordered
static void ordering(VcnBitWriter* w) {
  vcn_bw_bits(w, 1, 1);  // sub_layer_ordering_info_present_flag
  vcn_bw_ue(w, 1);       // max_dec_pic_buffering_minus1
  vcn_bw_ue(w, 0);       // max_num_reorder_pics
  vcn_bw_ue(w, 0);       // max_latency_increase_plus1
}

size_t vcnenc_hevc_write_vps(const VcnHevcStreamParams* p, uint8_t* out,
                             size_t cap) {
  uint8_t level;
  if (!params_ok(p) || !out || !(level = level_of(p))) return 0;
  VcnBitWriter w;
  vcn_bw_init(&w, out, cap, false);
  vcn_bw_bits(&w, 0x4001, 16);  // nal_unit_type 32, layer 0, temporal id 0
  w.epb = true;
  vcn_bw_bits(&w, 0, 4);        // vps_video_parameter_set_id
  vcn_bw_bits(&w, 1, 1);        // vps_base_layer_internal_flag
  vcn_bw_bits(&w, 1, 1);        // vps_base_layer_available_flag
  vcn_bw_bits(&w, 0, 6);        // vps_max_layers_minus1
  vcn_bw_bits(&w, 0, 3);        // vps_max_sub_layers_minus1
  vcn_bw_bits(&w, 1, 1);        // vps_temporal_id_nesting_flag
  vcn_bw_bits(&w, 0xffff, 16);  // vps_reserved_0xffff_16bits
  ptl(&w, p, level);
  ordering(&w);
  vcn_bw_bits(&w, 0, 6);  // vps_max_layer_id
  vcn_bw_ue(&w, 0);       // vps_num_layer_sets_minus1
  vcn_bw_bits(&w, 1, 1);  // vps_timing_info_present_flag
  timing(&w, p);
  vcn_bw_ue(&w, 0);       // vps_num_hrd_parameters
  vcn_bw_bits(&w, 0, 1);  // vps_extension_flag
  vcn_bw_trailing(&w);
  return w.overflow ? 0 : w.len;
}

size_t vcnenc_hevc_write_sps(const VcnHevcStreamParams* p, uint8_t* out,
                             size_t cap) {
  uint8_t level;
  if (!params_ok(p) || !out || !(level = level_of(p))) return 0;
  VcnBitWriter w;
  vcn_bw_init(&w, out, cap, false);
  vcn_bw_bits(&w, 0x4201, 16);  // nal_unit_type 33
  w.epb = true;
  vcn_bw_bits(&w, 0, 4);  // sps_video_parameter_set_id
  vcn_bw_bits(&w, 0, 3);  // sps_max_sub_layers_minus1
  vcn_bw_bits(&w, 1, 1);  // sps_temporal_id_nesting_flag
  ptl(&w, p, level);
  vcn_bw_ue(&w, 0);               // sps_seq_parameter_set_id
  vcn_bw_ue(&w, 1);               // chroma_format_idc: 4:2:0
  vcn_bw_ue(&w, p->codedWidth);   // pic_width_in_luma_samples
  vcn_bw_ue(&w, p->codedHeight);  // pic_height_in_luma_samples
  // the conformance window crops the coded size to the shown one, in chroma
  // units (SubWidthC = SubHeightC = 2)
  uint32_t cropR = (p->codedWidth - p->width) / 2,
           cropB = (p->codedHeight - p->height) / 2;
  vcn_bw_bits(&w, cropR || cropB ? 1 : 0, 1);
  if (cropR || cropB) {
    vcn_bw_ue(&w, 0);
    vcn_bw_ue(&w, cropR);
    vcn_bw_ue(&w, 0);
    vcn_bw_ue(&w, cropB);
  }
  vcn_bw_ue(&w, p->tenBit ? 2 : 0);  // bit_depth_luma_minus8
  vcn_bw_ue(&w, p->tenBit ? 2 : 0);  // bit_depth_chroma_minus8
  vcn_bw_ue(&w, VCNENC_HEVC_LOG2_MAX_POC_LSB - 4);
  ordering(&w);
  // coding blocks from the firmware's minimum up to the 64x64 CTB, transform
  // blocks from 2^(minCb - 1) to 32, the hierarchy as deep as that allows
  uint32_t minCb = p->log2MinCbMinus3, diffCb = 6 - (minCb + 3);
  vcn_bw_ue(&w, minCb);       // log2_min_luma_coding_block_size_minus3
  vcn_bw_ue(&w, diffCb);      // log2_diff_max_min_luma_coding_block_size
  vcn_bw_ue(&w, minCb);       // log2_min_luma_transform_block_size_minus2
  vcn_bw_ue(&w, diffCb);      // log2_diff_max_min_luma_transform_block_size
  vcn_bw_ue(&w, diffCb + 1);  // max_transform_hierarchy_depth_inter
  vcn_bw_ue(&w, diffCb + 1);  // max_transform_hierarchy_depth_intra
  vcn_bw_bits(&w, 0, 1);      // scaling_list_enabled_flag
  vcn_bw_bits(&w, p->amp ? 1 : 0, 1);
  vcn_bw_bits(&w, p->sao ? 1 : 0, 1);  // sample_adaptive_offset_enabled_flag
  vcn_bw_bits(&w, 0, 1);               // pcm_enabled_flag
  // one short-term set: the previous picture, used by the current one
  vcn_bw_ue(&w, 1);       // num_short_term_ref_pic_sets
  vcn_bw_ue(&w, 1);       // num_negative_pics
  vcn_bw_ue(&w, 0);       // num_positive_pics
  vcn_bw_ue(&w, 0);       // delta_poc_s0_minus1[0]
  vcn_bw_bits(&w, 1, 1);  // used_by_curr_pic_s0_flag[0]
  vcn_bw_bits(&w, 0, 1);  // long_term_ref_pics_present_flag
  vcn_bw_bits(&w, 0, 1);  // sps_temporal_mvp_enabled_flag
  vcn_bw_bits(&w, p->strongIntraSmoothing ? 1 : 0, 1);
  vcn_bw_bits(&w, 1, 1);  // vui_parameters_present_flag
  vcn_bw_bits(&w, 1, 1);  // aspect_ratio_info_present_flag
  vcn_bw_bits(&w, 1, 8);  // aspect_ratio_idc 1: square samples
  vcn_bw_bits(&w, 0, 1);  // overscan_info_present_flag
  vcn_bw_bits(&w, 1, 1);  // video_signal_type_present_flag
  vcn_bw_bits(&w, 5, 3);  // video_format: unspecified
  vcn_bw_bits(&w, p->fullRange ? 1 : 0, 1);
  vcn_bw_bits(&w, 1, 1);  // colour_description_present_flag
  vcn_bw_bits(&w, p->colourPrimaries, 8);
  vcn_bw_bits(&w, p->transferCharacteristics, 8);
  vcn_bw_bits(&w, p->matrixCoefficients, 8);
  vcn_bw_bits(&w, 0, 1);  // chroma_loc_info_present_flag
  vcn_bw_bits(&w, 0, 1);  // neutral_chroma_indication_flag
  vcn_bw_bits(&w, 0, 1);  // field_seq_flag
  vcn_bw_bits(&w, 0, 1);  // frame_field_info_present_flag
  vcn_bw_bits(&w, 0, 1);  // default_display_window_flag
  vcn_bw_bits(&w, 1, 1);  // vui_timing_info_present_flag
  timing(&w, p);
  vcn_bw_bits(&w, 0, 1);  // vui_hrd_parameters_present_flag
  vcn_bw_bits(&w, 0, 1);  // bitstream_restriction_flag
  vcn_bw_bits(&w, 0, 1);  // sps_extension_present_flag
  vcn_bw_trailing(&w);
  return w.overflow ? 0 : w.len;
}

size_t vcnenc_hevc_write_pps(const VcnHevcStreamParams* p, uint8_t* out,
                             size_t cap) {
  if (!p || !out) return 0;
  VcnBitWriter w;
  vcn_bw_init(&w, out, cap, false);
  vcn_bw_bits(&w, 0x4401, 16);  // nal_unit_type 34
  w.epb = true;
  vcn_bw_ue(&w, 0);       // pps_pic_parameter_set_id
  vcn_bw_ue(&w, 0);       // pps_seq_parameter_set_id
  vcn_bw_bits(&w, 1, 1);  // dependent_slice_segments_enabled_flag (VCN 3)
  vcn_bw_bits(&w, 0, 1);  // output_flag_present_flag
  vcn_bw_bits(&w, 0, 3);  // num_extra_slice_header_bits
  vcn_bw_bits(&w, 0, 1);  // sign_data_hiding_enabled_flag
  vcn_bw_bits(&w, 0, 1);  // cabac_init_present_flag
  vcn_bw_ue(&w, 0);       // num_ref_idx_l0_default_active_minus1
  vcn_bw_ue(&w, 0);       // num_ref_idx_l1_default_active_minus1
  vcn_bw_se(&w, 0);       // init_qp_minus26
  vcn_bw_bits(&w, 0, 1);  // constrained_intra_pred_flag
  vcn_bw_bits(&w, 0, 1);  // transform_skip_enabled_flag (off: any firmware)
  vcn_bw_bits(&w, p->cuQpDelta ? 1 : 0, 1);
  if (p->cuQpDelta) vcn_bw_ue(&w, 0);  // diff_cu_qp_delta_depth
  vcn_bw_se(&w, p->cbQpOffset);        // pps_cb_qp_offset
  vcn_bw_se(&w, p->crQpOffset);        // pps_cr_qp_offset
  vcn_bw_bits(&w, 0, 1);  // pps_slice_chroma_qp_offsets_present_flag
  vcn_bw_bits(&w, 0, 1);  // weighted_pred_flag
  vcn_bw_bits(&w, 0, 1);  // weighted_bipred_flag
  vcn_bw_bits(&w, 0, 1);  // transquant_bypass_enabled_flag
  vcn_bw_bits(&w, 0, 1);  // tiles_enabled_flag
  vcn_bw_bits(&w, 0, 1);  // entropy_coding_sync_enabled_flag
  vcn_bw_bits(&w, p->loopFilterAcrossSlices ? 1 : 0, 1);
  vcn_bw_bits(&w, 0, 1);  // deblocking_filter_control_present_flag
  vcn_bw_bits(&w, 0, 1);  // pps_scaling_list_data_present_flag
  vcn_bw_bits(&w, 0, 1);  // lists_modification_present_flag
  vcn_bw_ue(&w, 0);       // log2_parallel_merge_level_minus2
  vcn_bw_bits(&w, 0, 1);  // slice_segment_header_extension_present_flag
  vcn_bw_bits(&w, 0, 1);  // pps_extension_present_flag
  vcn_bw_trailing(&w);
  return w.overflow ? 0 : w.len;
}

// ---- slice header template -------------------------------------------------

typedef struct {
  VcnSliceHeaderTemplate* t;
  uint32_t dword, inst;
  bool ok;
} Tmpl;

// as in vcnenc_h264.c: a COPY run from the next free dword, most significant
// byte first, with its real bit count
static void copy_run(Tmpl* t, VcnBitWriter* w) {
  uint64_t bits = w->bits;
  vcn_bw_flush(w);
  uint32_t dwords = (uint32_t)((w->len + 3) / 4);
  if (w->overflow || t->dword + dwords > VCNENC_SLICE_TEMPLATE_DWORDS ||
      t->inst >= VCNENC_SLICE_TEMPLATE_INSTRUCTIONS) {
    t->ok = false;
    return;
  }
  for (size_t i = 0; i < w->len; i++)
    t->t->templ[t->dword + i / 4] |= (uint32_t)w->buf[i] << (24 - 8 * (i % 4));
  t->dword += dwords;
  t->t->instruction[t->inst] = RENCODE_HEADER_INSTRUCTION_COPY;
  t->t->numBits[t->inst] = (uint32_t)bits;
  t->inst++;
}
static void instr(Tmpl* t, uint32_t op) {
  if (t->inst >= VCNENC_SLICE_TEMPLATE_INSTRUCTIONS) {
    t->ok = false;
    return;
  }
  t->t->instruction[t->inst++] = op;
}

bool vcnenc_hevc_slice_header_template(bool idr, uint32_t pocLsb, bool sao,
                                       bool loopFilterAcrossSlices,
                                       VcnSliceHeaderTemplate* out) {
  if (!out || pocLsb >= (1u << VCNENC_HEVC_LOG2_MAX_POC_LSB) || (idr && pocLsb))
    return false;
  memset(out, 0, sizeof(*out));
  Tmpl t = {out, 0, 0, true};
  uint8_t buf[64];
  VcnBitWriter w;

  // nal_unit_header
  vcn_bw_init(&w, buf, sizeof(buf), false);
  vcn_bw_bits(&w, 0, 1);  // forbidden_zero_bit
  vcn_bw_bits(&w, idr ? VCNENC_HEVC_NAL_IDR_W_RADL : VCNENC_HEVC_NAL_TRAIL_R,
              6);
  vcn_bw_bits(&w, 0, 6);  // nuh_layer_id
  vcn_bw_bits(&w, 1, 3);  // nuh_temporal_id_plus1
  copy_run(&t, &w);
  instr(
      &t,
      RENCODE_HEVC_HEADER_INSTRUCTION_FIRST_SLICE);  // first_slice_segment_in_pic_flag

  vcn_bw_init(&w, buf, sizeof(buf), false);
  if (idr) vcn_bw_bits(&w, 0, 1);  // no_output_of_prior_pics_flag (IRAP)
  vcn_bw_ue(&w, 0);                // slice_pic_parameter_set_id
  copy_run(&t, &w);
  // dependent_slice_segment_flag and slice_segment_address: the firmware's
  instr(&t, RENCODE_HEVC_HEADER_INSTRUCTION_SLICE_SEGMENT);
  instr(&t, RENCODE_HEVC_HEADER_INSTRUCTION_DEPENDENT_SLICE_END);

  vcn_bw_init(&w, buf, sizeof(buf), false);
  vcn_bw_ue(&w, idr ? 2 : 1);  // slice_type: I or P
  if (!idr) {
    vcn_bw_bits(&w, pocLsb, VCNENC_HEVC_LOG2_MAX_POC_LSB);
    vcn_bw_bits(&w, 1, 1);  // short_term_ref_pic_set_sps_flag: the SPS's one
  }
  if (sao) {  // slice_sao_luma_flag, slice_sao_chroma_flag: the firmware's
    copy_run(&t, &w);
    instr(&t, RENCODE_HEVC_HEADER_INSTRUCTION_SAO_ENABLE);
    vcn_bw_init(&w, buf, sizeof(buf), false);
  }
  if (!idr) {
    vcn_bw_bits(&w, 0, 1);  // num_ref_idx_active_override_flag
    vcn_bw_ue(&w, 0);       // five_minus_max_num_merge_cand: 5 candidates
  }
  copy_run(&t, &w);
  instr(&t, RENCODE_HEVC_HEADER_INSTRUCTION_SLICE_QP_DELTA);
  // no slice chroma offsets, no deblocking override; with SAO on, the
  // firmware writes slice_loop_filter_across_slices_enabled_flag itself
  if (loopFilterAcrossSlices) {
    vcn_bw_init(&w, buf, sizeof(buf), false);
    if (!sao)
      vcn_bw_bits(&w, 1, 1);  // slice_loop_filter_across_slices_enabled_flag
    copy_run(&t, &w);
    if (sao)
      instr(&t,
            RENCODE_HEVC_HEADER_INSTRUCTION_LOOP_FILTER_ACROSS_SLICES_ENABLE);
  }
  instr(&t, RENCODE_HEADER_INSTRUCTION_END);
  return t.ok;
}
