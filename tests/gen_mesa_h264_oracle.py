#!/usr/bin/env python3
"""gen_mesa_h264_oracle.py <mesa dir> <out.c>

Builds a C program around Mesa's own H.264 encoder header writers, so that what vcnenc/vcnenc_h264.c
writes (sequence and picture parameter sets, the SLICE_HEADER packet's template) can be compared bit
for bit with what Mesa writes for the same stream.

Taken from the Mesa files as they are, by position, never retyped:
  radeon_bitstream.c   from "index_to_shifts" to the end of radeon_bs_h264_pps (the RBSP writer,
                       radeon_bs_h264_sps, radeon_bs_h264_pps)
  radeon_bitstream.h   struct radeon_bitstream
  radeon_vcn_enc_1_2.c radeon_enc_slice_header
  radeon_vcn_enc.h     RADEON_ENC_CS, RADEON_ENC_BEGIN, RADEON_ENC_END
  ac_vcn_enc.h         the RENCODE_* macros
Only the input structures (the fields those functions read) and main are written here.
<mesa dir> is a Mesa checkout (its root or any folder inside it). Nothing here ends up in a plug-in."""
import os, re, sys

mesa, out = sys.argv[1], sys.argv[2]


def mesa_root(d):
    p = os.path.abspath(d)
    while True:
        if os.path.isdir(os.path.join(p, "src", "amd", "common")):
            return p
        if os.path.dirname(p) == p:
            sys.exit("gen_mesa_h264_oracle: %s is not inside a Mesa checkout" % d)
        p = os.path.dirname(p)


root = mesa_root(mesa)
MM = os.path.join(root, "src/gallium/drivers/radeonsi/mm")
rd = lambda p: open(p).read()


def function(text, signature):
    a = text.index(signature)
    b = text.index("\n}\n", a) + 3
    return text[a:b]


bs = rd(os.path.join(MM, "radeon_bitstream.c"))
a = bs.index("static const uint32_t index_to_shifts")
b = bs.index("\n}\n", bs.index("void radeon_bs_h264_pps(")) + 3
writer = bs[a:b]
bsh = rd(os.path.join(MM, "radeon_bitstream.h"))
bs_struct = re.search(r"struct radeon_bitstream \{.*?\};", bsh, re.S).group(0)
# its prototypes, but those that name the HEVC and AV1 types (not written here)
protos = [l for l in re.findall(r"^(?:void|uint32_t) radeon_bs_[^;]*;", bsh, re.M | re.S)
          if not re.search(r"h265|av1", l)]
slice_header = function(rd(os.path.join(MM, "radeon_vcn_enc_1_2.c")),
                       "static void radeon_enc_slice_header(struct radeon_encoder *enc)")
eh = rd(os.path.join(MM, "radeon_vcn_enc.h"))
macros = []
for name in ("RADEON_ENC_CS", "RADEON_ENC_BEGIN", "RADEON_ENC_END"):
    m = re.search(r"#define %s\b.*?(?<!\\)\n" % name, eh, re.S)
    macros.append(m.group(0))
ench = rd(os.path.join(root, "src/amd/common/ac_vcn_enc.h"))
rencode = [l for l in ench.split("\n") if re.match(r"#define RENCODE_\w+\s+\S", l)]

shim = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- written here: the fields Mesa's functions read ---- */
#define MIN2(a, b) ((a) < (b) ? (a) : (b))
#define PIPE_H2645_EXTENDED_SAR 255
struct radeon_cmdbuf { struct { uint32_t *buf; unsigned cdw; } current; };
enum pipe_h2645_enc_picture_type { PIPE_H2645_ENC_PICTURE_TYPE_P, PIPE_H2645_ENC_PICTURE_TYPE_B,
   PIPE_H2645_ENC_PICTURE_TYPE_I, PIPE_H2645_ENC_PICTURE_TYPE_IDR, PIPE_H2645_ENC_PICTURE_TYPE_SKIP };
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
      transform_8x8_mode_flag, nal_ref_idc, nal_unit_type;
   int32_t chroma_qp_index_offset, second_chroma_qp_index_offset;
};
struct pipe_h264_ref_list_mod_entry { uint32_t modification_of_pic_nums_idc, abs_diff_pic_num_minus1,
   long_term_pic_num; };
struct pipe_h264_ref_pic_marking_entry { uint32_t memory_management_control_operation,
   difference_of_pic_nums_minus1, long_term_pic_num, long_term_frame_idx,
   max_long_term_frame_idx_plus1; };
struct pipe_h264_enc_slice_param {
   uint32_t frame_num, idr_pic_id, pic_order_cnt_lsb, redundant_pic_cnt,
      num_ref_idx_l1_active_minus1, ref_pic_list_modification_flag_l0,
      num_ref_list0_mod_operations, ref_pic_list_modification_flag_l1,
      num_ref_list1_mod_operations, no_output_of_prior_pics_flag, long_term_reference_flag,
      adaptive_ref_pic_marking_mode_flag, num_ref_pic_marking_operations;
   int32_t delta_pic_order_cnt0;
   struct pipe_h264_ref_list_mod_entry ref_list0_mod_operations[32], ref_list1_mod_operations[32];
   struct pipe_h264_ref_pic_marking_entry ref_pic_marking_operations[32];
};
struct pipe_h264_enc_picture_desc { struct pipe_h264_enc_seq_param seq;
   struct pipe_h264_enc_pic_control pic_ctrl; struct pipe_h264_enc_slice_param slice; };
struct radeon_encoder {
   struct radeon_cmdbuf cs;
   uint32_t total_task_size;
   struct { uint32_t slice_header; } cmd;
   struct {
      enum pipe_h2645_enc_picture_type picture_type;
      struct { struct pipe_h264_enc_picture_desc *desc; } h264;
      struct { uint32_t input_picture_structure, l0_reference_picture1_index, is_reference; } h264_enc_params;
      struct { uint32_t cabac_enable, cabac_init_idc, deblocking_filter_control_present_flag; } spec_misc;
      struct { uint32_t disable_deblocking_filter_idc; int32_t alpha_c0_offset_div2, beta_offset_div2; } h264_deblock;
   } enc_pic;
};
"""

main = r"""
/* ---- written here: the stream vcnenc_h264.c writes, given to Mesa's functions ---- */
static struct pipe_h264_enc_picture_desc desc;
static void stream(uint32_t w, uint32_t h, uint32_t num, uint32_t den, uint32_t full, uint32_t prim,
                   uint32_t trc, uint32_t mat, uint32_t level, uint32_t cabac) {
   struct pipe_h264_enc_seq_param *s = &desc.seq;
   uint32_t wm = (w + 15) / 16, hm = (h + 15) / 16;
   s->profile_idc = 77; s->enc_constraint_set_flags = 0x10; s->level_idc = level;
   s->log2_max_frame_num_minus4 = 4; s->pic_order_cnt_type = 2; s->max_num_ref_frames = 1;
   s->pic_width_in_mbs_minus1 = wm - 1; s->pic_height_in_map_units_minus1 = hm - 1;
   s->enc_frame_crop_right_offset = (wm * 16 - w) / 2; s->enc_frame_crop_bottom_offset = (hm * 16 - h) / 2;
   s->enc_frame_cropping_flag = s->enc_frame_crop_right_offset || s->enc_frame_crop_bottom_offset;
   s->vui_parameters_present_flag = 1;
   s->vui_flags.aspect_ratio_info_present_flag = 1; s->aspect_ratio_idc = 1;
   s->vui_flags.video_signal_type_present_flag = 1; s->video_format = 5; s->video_full_range_flag = full;
   s->vui_flags.colour_description_present_flag = 1;
   s->colour_primaries = prim; s->transfer_characteristics = trc; s->matrix_coefficients = mat;
   s->vui_flags.timing_info_present_flag = 1; s->num_units_in_tick = den; s->time_scale = 2 * num;
   s->vui_flags.fixed_frame_rate_flag = 1;
   s->vui_flags.bitstream_restriction_flag = 1; s->max_num_reorder_frames = 0; s->max_dec_frame_buffering = 1;
   desc.pic_ctrl.enc_cabac_enable = cabac;
}
static void hex(const uint8_t *b, unsigned n) { for (unsigned i = 0; i < n; i++) printf("%02x", b[i]); printf("\n"); }
int main(int argc, char **argv) {
   uint32_t v[12] = {0};
   for (int i = 2; i < argc && i < 14; i++) v[i - 2] = strtoul(argv[i], NULL, 0);
   if (argc < 2) return 2;
   struct radeon_bitstream bs;
   uint8_t buf[512];
   if (!strcmp(argv[1], "sps") && argc == 11) {  /* w h num den full prim trc mat level */
      stream(v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], 1);
      radeon_bs_reset(&bs, buf, NULL);
      radeon_bs_h264_sps(&bs, 0x67, &desc.seq);
      hex(buf + 4, bs.bits_output / 8 - 4); /* no start code */
      return 0;
   }
   if (!strcmp(argv[1], "pps") && argc == 3) {
      desc.pic_ctrl.enc_cabac_enable = v[0];
      radeon_bs_reset(&bs, buf, NULL);
      radeon_bs_h264_pps(&bs, 0x68, &desc.pic_ctrl);
      hex(buf + 4, bs.bits_output / 8 - 4);
      return 0;
   }
   if (!strcmp(argv[1], "slice") && argc == 6) {  /* idr frameNum idrPicId cabac */
      static uint32_t ib[256];
      struct radeon_encoder e = {0}, *enc = &e;
      e.cs.current.buf = ib;
      e.cmd.slice_header = 0x0000000b;
      e.enc_pic.h264.desc = &desc;
      desc.seq.log2_max_frame_num_minus4 = 4;
      desc.seq.pic_order_cnt_type = 2;
      e.enc_pic.picture_type = v[0] ? PIPE_H2645_ENC_PICTURE_TYPE_IDR : PIPE_H2645_ENC_PICTURE_TYPE_P;
      desc.pic_ctrl.nal_ref_idc = v[0] ? 3 : 2;
      desc.pic_ctrl.nal_unit_type = v[0] ? 5 : 1;
      desc.slice.frame_num = v[1];
      desc.slice.idr_pic_id = v[2];
      e.enc_pic.h264_enc_params.input_picture_structure = RENCODE_H264_PICTURE_STRUCTURE_FRAME;
      e.enc_pic.h264_enc_params.l0_reference_picture1_index = 0xffffffff;
      e.enc_pic.h264_enc_params.is_reference = 1;
      e.enc_pic.spec_misc.cabac_enable = v[3];
      radeon_enc_slice_header(enc);
      for (unsigned i = 0; i < e.cs.current.cdw; i++) printf("%08x\n", ib[i]);
      return 0;
   }
   return 2;
}
"""
src = ("/* Generated by tests/gen_mesa_h264_oracle.py. The middle part is Mesa's code (MIT), copied as it is. */\n"
       + shim + "\n/* ---- from Mesa ac_vcn_enc.h ---- */\n" + "\n".join(rencode)
       + "\n\n/* ---- from Mesa radeon_bitstream.h ---- */\n" + bs_struct
       + "\n" + "\n".join(protos) + "\n"
       + "\n/* ---- from Mesa radeon_bitstream.c ---- */\n" + writer
       + "\n/* ---- from Mesa radeon_vcn_enc.h ---- */\n" + "".join(macros)
       + "\n/* ---- from Mesa radeon_vcn_enc_1_2.c ---- */\n" + slice_header + main)
open(out, "w").write(src)
print("wrote %s" % out)
