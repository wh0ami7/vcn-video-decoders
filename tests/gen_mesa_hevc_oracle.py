#!/usr/bin/env python3
"""gen_mesa_hevc_oracle.py <mesa dir> <out.c>

Builds a C program around Mesa's own HEVC encoder header writers, so that what vcnenc/vcnenc_hevc.c
writes (VPS, SPS, PPS, the SLICE_HEADER packet's template) can be compared bit for bit with what Mesa
writes on VCN 3 for the same stream.

Taken from the Mesa files as they are, by position, never retyped:
  radeon_bitstream.c   from "index_to_shifts" to the end of radeon_bs_hevc_pps (the RBSP writer,
                       profile_tier_level, HRD, st_ref_pic_set, VPS, SPS, PPS)
  radeon_bitstream.h   struct radeon_bitstream and its prototypes
  radeon_vcn_enc_1_2.c radeon_enc_write_vps, radeon_enc_write_sps_hevc (it moves the size to the
                       session's aligned one and derives the block sizes and SAO from the firmware's
                       packets), radeon_enc_write_pps_hevc, radeon_enc_slice_header_hevc
  radeon_vcn_enc.h     RADEON_ENC_CS, RADEON_ENC_BEGIN, RADEON_ENC_END
Mesa's ac_vcn_enc.h is included as it is. Only the pipe input structures (the fields those functions
read), the encoder object and main are written here; main gives Mesa the stream vcnenc writes, with
VCN 3's caps (no dependent slice segments of its own, Mesa's dependent_slice_supported).
Nothing here ends up in a plug-in."""
import os, re, sys

mesa, out = sys.argv[1], sys.argv[2]


def mesa_root(d):
    p = os.path.abspath(d)
    while True:
        if os.path.isdir(os.path.join(p, "src", "amd", "common")):
            return p
        if os.path.dirname(p) == p:
            sys.exit("gen_mesa_hevc_oracle: %s is not inside a Mesa checkout" % d)
        p = os.path.dirname(p)


root = mesa_root(mesa)
MM = os.path.join(root, "src/gallium/drivers/radeonsi/mm")
rd = lambda n: open(os.path.join(MM, n)).read()


def function(text, sig):
    a = text.index(sig)
    return text[a:text.index("\n}\n", a) + 3]


bs = rd("radeon_bitstream.c")
writer = bs[bs.index("static const uint32_t index_to_shifts"):
            bs.index("\n}\n", bs.index("void radeon_bs_hevc_pps(")) + 3]
bsh = rd("radeon_bitstream.h")
bs_struct = re.search(r"struct radeon_bitstream \{.*?\};", bsh, re.S).group(0)
protos = [l for l in re.findall(r"^(?:void|uint32_t) radeon_bs_[^;]*;", bsh, re.M | re.S) if "av1" not in l]
v12 = rd("radeon_vcn_enc_1_2.c")
mesa_fns = [function(v12, s) for s in (
    "unsigned int radeon_enc_write_sps_hevc(", "unsigned int radeon_enc_write_pps_hevc(",
    "unsigned int radeon_enc_write_vps(", "static void radeon_enc_slice_header_hevc(")]
eh = rd("radeon_vcn_enc.h")
macros = "".join(re.search(r"#define %s\b.*?(?<!\\)\n" % n, eh, re.S).group(0)
                 for n in ("RADEON_ENC_CS", "RADEON_ENC_BEGIN", "RADEON_ENC_END"))

shim = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ac_vcn_enc.h"

/* ---- written here: the fields Mesa's functions read ---- */
#define PIPE_H2645_EXTENDED_SAR 255
static inline unsigned util_logbase2_ceil(unsigned n) { unsigned l = 0; while ((1u << l) < n) l++; return l; }
struct radeon_cmdbuf { struct { uint32_t *buf; unsigned cdw; } current; };
enum pipe_h2645_enc_picture_type { PIPE_H2645_ENC_PICTURE_TYPE_P, PIPE_H2645_ENC_PICTURE_TYPE_B,
   PIPE_H2645_ENC_PICTURE_TYPE_I, PIPE_H2645_ENC_PICTURE_TYPE_IDR, PIPE_H2645_ENC_PICTURE_TYPE_SKIP };
/* H.264 types the shared bit writer names (not used here) */
struct pipe_h264_enc_hrd_params { uint32_t cpb_cnt_minus1, bit_rate_scale, cpb_size_scale,
   bit_rate_value_minus1[32], cpb_size_value_minus1[32], cbr_flag[32],
   initial_cpb_removal_delay_length_minus1, cpb_removal_delay_length_minus1,
   dpb_output_delay_length_minus1, time_offset_length; };
struct pipe_h264_enc_seq_param {
   uint32_t profile_idc, enc_constraint_set_flags, level_idc, log2_max_frame_num_minus4,
      pic_order_cnt_type, log2_max_pic_order_cnt_lsb_minus4, delta_pic_order_always_zero_flag;
   int32_t offset_for_non_ref_pic, offset_for_top_to_bottom_field, offset_for_ref_frame[256];
   uint32_t num_ref_frames_in_pic_order_cnt_cycle, max_num_ref_frames,
      gaps_in_frame_num_value_allowed_flag, pic_width_in_mbs_minus1, pic_height_in_map_units_minus1,
      enc_frame_cropping_flag, enc_frame_crop_left_offset, enc_frame_crop_right_offset,
      enc_frame_crop_top_offset, enc_frame_crop_bottom_offset, vui_parameters_present_flag;
   struct { uint32_t aspect_ratio_info_present_flag, overscan_info_present_flag,
      overscan_appropriate_flag, video_signal_type_present_flag, colour_description_present_flag,
      chroma_loc_info_present_flag, timing_info_present_flag, fixed_frame_rate_flag,
      nal_hrd_parameters_present_flag, vcl_hrd_parameters_present_flag, low_delay_hrd_flag,
      pic_struct_present_flag, bitstream_restriction_flag; } vui_flags;
   uint32_t aspect_ratio_idc, sar_width, sar_height, video_format, video_full_range_flag,
      colour_primaries, transfer_characteristics, matrix_coefficients,
      chroma_sample_loc_type_top_field, chroma_sample_loc_type_bottom_field, num_units_in_tick,
      time_scale, max_num_reorder_frames, max_dec_frame_buffering;
   struct pipe_h264_enc_hrd_params nal_hrd_parameters, vcl_hrd_parameters;
};
struct pipe_h264_enc_pic_control {
   uint32_t enc_cabac_enable, num_ref_idx_l0_default_active_minus1,
      num_ref_idx_l1_default_active_minus1, weighted_bipred_idc, deblocking_filter_control_present_flag,
      constrained_intra_pred_flag, redundant_pic_cnt_present_flag, more_rbsp_data,
      transform_8x8_mode_flag;
   int32_t chroma_qp_index_offset, second_chroma_qp_index_offset;
};
/* HEVC */
struct pipe_h265_profile_tier { uint32_t general_profile_space, general_tier_flag, general_profile_idc,
   general_profile_compatibility_flag, general_progressive_source_flag, general_interlaced_source_flag,
   general_non_packed_constraint_flag, general_frame_only_constraint_flag; };
struct pipe_h265_profile_tier_level { struct pipe_h265_profile_tier profile_tier; uint32_t general_level_idc;
   uint32_t sub_layer_profile_present_flag[7], sub_layer_level_present_flag[7];
   struct pipe_h265_profile_tier sub_layer_profile_tier[7]; uint32_t sub_layer_level_idc[7]; };
struct pipe_h265_enc_sublayer_hrd_params { uint32_t bit_rate_value_minus1[32], cpb_size_value_minus1[32],
   cpb_size_du_value_minus1[32], bit_rate_du_value_minus1[32], cbr_flag[32]; };
struct pipe_h265_enc_hrd_params { uint32_t nal_hrd_parameters_present_flag, vcl_hrd_parameters_present_flag,
   sub_pic_hrd_params_present_flag, tick_divisor_minus2, du_cpb_removal_delay_increment_length_minus1,
   sub_pic_cpb_params_in_pic_timing_sei_flag, dpb_output_delay_du_length_minus1, bit_rate_scale,
   cpb_rate_scale, cpb_size_du_scale, initial_cpb_removal_delay_length_minus1,
   au_cpb_removal_delay_length_minus1, dpb_output_delay_length_minus1,
   fixed_pic_rate_general_flag[7], fixed_pic_rate_within_cvs_flag[7], elemental_duration_in_tc_minus1[7],
   low_delay_hrd_flag[7], cpb_cnt_minus1[7];
   struct pipe_h265_enc_sublayer_hrd_params nal_hrd_parameters[7], vlc_hrd_parameters[7]; };
struct pipe_h265_st_ref_pic_set { uint32_t inter_ref_pic_set_prediction_flag, delta_idx_minus1, delta_rps_sign,
   abs_delta_rps_minus1, used_by_curr_pic_flag[16], use_delta_flag[16], num_negative_pics, num_positive_pics,
   delta_poc_s0_minus1[16], used_by_curr_pic_s0_flag[16], delta_poc_s1_minus1[16], used_by_curr_pic_s1_flag[16]; };
struct pipe_h265_enc_vid_param { uint32_t vps_base_layer_internal_flag, vps_base_layer_available_flag,
   vps_max_sub_layers_minus1, vps_temporal_id_nesting_flag;
   struct pipe_h265_profile_tier_level profile_tier_level;
   uint32_t vps_sub_layer_ordering_info_present_flag, vps_max_dec_pic_buffering_minus1[7],
   vps_max_num_reorder_pics[7], vps_max_latency_increase_plus1[7], vps_timing_info_present_flag,
   vps_num_units_in_tick, vps_time_scale, vps_poc_proportional_to_timing_flag,
   vps_num_ticks_poc_diff_one_minus1; };
struct pipe_h265_enc_seq_param { uint32_t sps_max_sub_layers_minus1, sps_temporal_id_nesting_flag;
   struct pipe_h265_profile_tier_level profile_tier_level;
   uint32_t chroma_format_idc, pic_width_in_luma_samples, pic_height_in_luma_samples, conformance_window_flag,
   conf_win_left_offset, conf_win_right_offset, conf_win_top_offset, conf_win_bottom_offset,
   bit_depth_luma_minus8, bit_depth_chroma_minus8, log2_max_pic_order_cnt_lsb_minus4,
   sps_sub_layer_ordering_info_present_flag, sps_max_dec_pic_buffering_minus1[7], sps_max_num_reorder_pics[7],
   sps_max_latency_increase_plus1[7], log2_min_luma_coding_block_size_minus3,
   log2_diff_max_min_luma_coding_block_size, log2_min_transform_block_size_minus2,
   log2_diff_max_min_transform_block_size, max_transform_hierarchy_depth_inter,
   max_transform_hierarchy_depth_intra, amp_enabled_flag, sample_adaptive_offset_enabled_flag,
   num_short_term_ref_pic_sets; struct pipe_h265_st_ref_pic_set st_ref_pic_set[65];
   uint32_t long_term_ref_pics_present_flag, num_long_term_ref_pics_sps, lt_ref_pic_poc_lsb_sps[32],
   used_by_curr_pic_lt_sps_flag[32], strong_intra_smoothing_enabled_flag, vui_parameters_present_flag;
   struct { uint32_t aspect_ratio_info_present_flag, overscan_info_present_flag, overscan_appropriate_flag,
      video_signal_type_present_flag, colour_description_present_flag, chroma_loc_info_present_flag,
      timing_info_present_flag, poc_proportional_to_timing_flag, hrd_parameters_present_flag; } vui_flags;
   uint32_t aspect_ratio_idc, sar_width, sar_height, video_format, video_full_range_flag, colour_primaries,
   transfer_characteristics, matrix_coefficients, chroma_sample_loc_type_top_field,
   chroma_sample_loc_type_bottom_field, num_units_in_tick, time_scale, num_ticks_poc_diff_one_minus1;
   struct pipe_h265_enc_hrd_params hrd_parameters; };
struct pipe_h265_enc_pic_param { uint32_t dependent_slice_segments_enabled_flag, output_flag_present_flag,
   cabac_init_present_flag, num_ref_idx_l0_default_active_minus1, num_ref_idx_l1_default_active_minus1,
   constrained_intra_pred_flag, transform_skip_enabled_flag, cu_qp_delta_enabled_flag,
   pps_slice_chroma_qp_offsets_present_flag, transquant_bypass_enabled_flag,
   pps_loop_filter_across_slices_enabled_flag, deblocking_filter_control_present_flag,
   deblocking_filter_override_enabled_flag, pps_deblocking_filter_disabled_flag,
   lists_modification_present_flag, log2_parallel_merge_level_minus2;
   int32_t pps_cb_qp_offset, pps_cr_qp_offset, pps_beta_offset_div2, pps_tc_offset_div2; };
struct pipe_h265_enc_slice_param { uint32_t no_output_of_prior_pics_flag, pic_output_flag,
   slice_pic_order_cnt_lsb, short_term_ref_pic_set_sps_flag, short_term_ref_pic_set_idx, num_long_term_sps,
   num_long_term_pics, lt_idx_sps[32], poc_lsb_lt[32], used_by_curr_pic_lt_flag[32],
   delta_poc_msb_present_flag[32], delta_poc_msb_cycle_lt[32], num_ref_idx_active_override_flag,
   num_ref_idx_l0_active_minus1, num_ref_idx_l1_active_minus1, max_num_merge_cand,
   deblocking_filter_override_flag, slice_deblocking_filter_disabled_flag;
   struct { uint32_t ref_pic_list_modification_flag_l0, list_entry_l0[16],
      ref_pic_list_modification_flag_l1, list_entry_l1[16]; } ref_pic_lists_modification; };
struct pipe_h265_enc_picture_desc { struct pipe_h265_enc_vid_param vid; struct pipe_h265_enc_seq_param seq;
   struct pipe_h265_enc_pic_param pic; struct pipe_h265_enc_slice_param slice; };
struct ac_video_enc_codec_caps { struct { bool dependent_slice_segments; } hevc; };
struct radeon_encoder {
   struct radeon_cmdbuf cs;
   uint32_t total_task_size;
   rvcn_enc_cmd_t cmd;
   struct ac_video_enc_codec_caps *caps;
   struct {
      enum pipe_h2645_enc_picture_type picture_type;
      uint32_t nal_unit_type, temporal_id;
      struct { struct pipe_h265_enc_picture_desc *desc; } hevc;
      rvcn_enc_session_init_t session_init;
      rvcn_enc_hevc_spec_misc_t hevc_spec_misc;
      rvcn_enc_hevc_deblocking_filter_t hevc_deblock;
   } enc_pic;
};
"""
main = r"""
/* ---- written here: the stream vcnenc_hevc.c writes, given to Mesa's code ---- */
static struct pipe_h265_enc_picture_desc d;
static struct ac_video_enc_codec_caps caps; /* VCN 3: no dependent slice segments */
static struct radeon_encoder e;
static void hex(const uint8_t *b, unsigned n) { for (unsigned i = 0; i < n; i++) printf("%02x", b[i]); printf("\n"); }
/* stream: w h fpsNum fpsDen tenBit full prim trc mat level minCb sao cuQpDelta lfAcross cb cr */
static void stream(const uint32_t *v) {
   uint32_t w = v[0], h = v[1], aw = (w + 63) / 64 * 64, ah = (h + 15) / 16 * 16;
   struct pipe_h265_profile_tier_level ptl = {0};
   ptl.profile_tier.general_profile_idc = v[4] ? 2 : 1;
   ptl.profile_tier.general_profile_compatibility_flag = v[4] ? 0x20000000u : 0x60000000u;
   ptl.profile_tier.general_progressive_source_flag = 1;
   ptl.profile_tier.general_frame_only_constraint_flag = 1;
   ptl.general_level_idc = v[9];
   d.vid.vps_base_layer_internal_flag = 1; d.vid.vps_base_layer_available_flag = 1;
   d.vid.vps_temporal_id_nesting_flag = 1; d.vid.profile_tier_level = ptl;
   d.vid.vps_sub_layer_ordering_info_present_flag = 1; d.vid.vps_max_dec_pic_buffering_minus1[0] = 1;
   d.vid.vps_timing_info_present_flag = 1; d.vid.vps_num_units_in_tick = v[3]; d.vid.vps_time_scale = v[2];
   struct pipe_h265_enc_seq_param *s = &d.seq;
   s->sps_temporal_id_nesting_flag = 1; s->profile_tier_level = ptl; s->chroma_format_idc = 1;
   s->pic_width_in_luma_samples = w; s->pic_height_in_luma_samples = h;  /* Mesa moves them to the aligned size */
   s->bit_depth_luma_minus8 = s->bit_depth_chroma_minus8 = v[4] ? 2 : 0;
   s->log2_max_pic_order_cnt_lsb_minus4 = 4; s->sps_sub_layer_ordering_info_present_flag = 1;
   s->sps_max_dec_pic_buffering_minus1[0] = 1;
   s->amp_enabled_flag = 1; s->num_short_term_ref_pic_sets = 1;
   s->st_ref_pic_set[0].num_negative_pics = 1; s->st_ref_pic_set[0].used_by_curr_pic_s0_flag[0] = 1;
   s->strong_intra_smoothing_enabled_flag = 1; s->vui_parameters_present_flag = 1;
   s->vui_flags.aspect_ratio_info_present_flag = 1; s->aspect_ratio_idc = 1;
   s->vui_flags.video_signal_type_present_flag = 1; s->video_format = 5; s->video_full_range_flag = v[5];
   s->vui_flags.colour_description_present_flag = 1;
   s->colour_primaries = v[6]; s->transfer_characteristics = v[7]; s->matrix_coefficients = v[8];
   s->vui_flags.timing_info_present_flag = 1; s->num_units_in_tick = v[3]; s->time_scale = v[2];
   d.pic.cu_qp_delta_enabled_flag = v[12];
   d.pic.pps_loop_filter_across_slices_enabled_flag = v[13];
   d.pic.pps_cb_qp_offset = (int32_t)v[14]; d.pic.pps_cr_qp_offset = (int32_t)v[15];
   e.caps = &caps; e.enc_pic.hevc.desc = &d;
   e.enc_pic.session_init.aligned_picture_width = aw; e.enc_pic.session_init.aligned_picture_height = ah;
   e.enc_pic.hevc_spec_misc.log2_min_luma_coding_block_size_minus3 = v[10];
   e.enc_pic.hevc_spec_misc.transform_skip_disabled = 1;
   e.enc_pic.hevc_spec_misc.cu_qp_delta_enabled_flag = v[12];
   e.enc_pic.hevc_deblock.disable_sao = !v[11];
   e.enc_pic.hevc_deblock.loop_filter_across_slices_enabled = v[13];
}
int main(int argc, char **argv) {
   uint32_t v[16] = {0};
   if (argc != 18 && argc != 19) { fprintf(stderr, "usage: mesa_hevc_oracle vps|sps|pps|slice-idr|slice-p <16 values> [poc]\n"); return 2; }
   for (int i = 0; i < 16; i++) v[i] = (uint32_t)strtol(argv[i + 2], NULL, 0);
   stream(v);
   static uint8_t buf[1024];
   unsigned n = 0;
   if (!strcmp(argv[1], "vps")) n = radeon_enc_write_vps(&e, buf);
   else if (!strcmp(argv[1], "sps")) n = radeon_enc_write_sps_hevc(&e, buf);
   else if (!strcmp(argv[1], "pps")) n = radeon_enc_write_pps_hevc(&e, buf);
   if (n) { hex(buf + 4, n - 4); return 0; } /* no start code */
   bool idr = !strcmp(argv[1], "slice-idr");
   if (!idr && strcmp(argv[1], "slice-p")) return 2;
   static uint32_t ib[256];
   struct radeon_encoder *enc = &e;
   e.cs.current.buf = ib;
   e.cmd.slice_header = 0x0000000b;
   e.enc_pic.picture_type = idr ? PIPE_H2645_ENC_PICTURE_TYPE_IDR : PIPE_H2645_ENC_PICTURE_TYPE_P;
   e.enc_pic.nal_unit_type = idr ? 19 : 1;
   d.slice.slice_pic_order_cnt_lsb = argc == 19 ? (uint32_t)strtoul(argv[18], NULL, 0) : 0;
   d.slice.short_term_ref_pic_set_sps_flag = 1;
   d.slice.max_num_merge_cand = 5;
   radeon_enc_slice_header_hevc(enc);
   for (unsigned i = 0; i < e.cs.current.cdw; i++) printf("%08x\n", ib[i]);
   return 0;
}
"""
src = ("/* Generated by tests/gen_mesa_hevc_oracle.py. The middle part is Mesa's code (MIT), copied as it is. */\n"
       + shim + "\n/* ---- from Mesa radeon_bitstream.h ---- */\n" + bs_struct + "\n" + "\n".join(protos)
       + "\n\n/* ---- from Mesa radeon_bitstream.c ---- */\n" + writer
       + "\n/* ---- from Mesa radeon_vcn_enc.h ---- */\n" + macros
       + "\n/* ---- from Mesa radeon_vcn_enc_1_2.c ---- */\n" + "\n".join(mesa_fns) + main)
open(out, "w").write(src)
print("wrote %s" % out)
