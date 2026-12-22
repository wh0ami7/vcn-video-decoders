#!/usr/bin/env python3
"""gen_mesa_vcnenc_oracle.py <mesa dir> <out.c>

Builds a C program that runs Mesa's own VCN 3 H.264 encoder command builder (radeonsi), so that the
IBs vcnenc/vcnenc.c submits can be compared word for word with what Mesa submits for the same
stream: the begin task (initialize, session init, rate control) and the encode task of every
picture, in Mesa's order, with Mesa's packet layouts and Mesa's reconstructed picture layout.

Taken from the Mesa files as they are, by position, never retyped:
  radeon_vcn_enc_1_2.c, _2_0.c, _3_0.c   the packet functions VCN 3 uses for H.264, begin, encode
                                         and radeon_enc_headers_h264; which file's version of each
                                         one VCN 3 uses is read from Mesa's own init chain
                                         (radeon_enc_3_0_init -> _2_0_init -> _1_2_init)
  radeon_vcn_enc.c                       radeon_enc_add_buffer, setup_dpb and its helpers,
                                         radeon_vcn_per_frame_integer / _frac
  radeon_vcn_enc.h                       RADEON_ENC_* macros
  radeon_bitstream.c / .h                the bit writer the slice header uses
Mesa's ac_vcn_enc.h is included as it is. Only the encoder object (the fields those functions
read), the buffer stand-ins and main are written here; main gives Mesa the stream vcnenc encodes.
Nothing here ends up in a plug-in."""
import os, re, sys

mesa, out = sys.argv[1], sys.argv[2]


def mesa_root(d):
    p = os.path.abspath(d)
    while True:
        if os.path.isdir(os.path.join(p, "src", "amd", "common")):
            return p
        if os.path.dirname(p) == p:
            sys.exit("gen_mesa_vcnenc_oracle: %s is not inside a Mesa checkout" % d)
        p = os.path.dirname(p)


root = mesa_root(mesa)
MM = os.path.join(root, "src/gallium/drivers/radeonsi/mm")
rd = lambda n: open(os.path.join(MM, n)).read()
F = {v: rd("radeon_vcn_enc_%s.c" % v) for v in ("1_2", "2_0", "3_0")}
enc_c = rd("radeon_vcn_enc.c")
# ac_vcn_enc.c: its parameter id macros and ac_vcn_enc_init_cmds, which picks the VCN 3 ids
acenc = open(os.path.join(root, "src/amd/common/ac_vcn_enc.c")).read()
init_cmds = acenc[acenc.index("#define RENCODE_IB_PARAM_SESSION_INFO"):
                  acenc.index("\n}\n", acenc.index("void ac_vcn_enc_init_cmds(")) + 3]


def function(text, name):
    m = re.search(r"^(?:static )?(?:void|int|unsigned|uint32_t|unsigned int)\s+%s\(" % re.escape(name), text, re.M)
    if not m:
        return None
    b = text.index("\n}\n", m.start()) + 3
    return text[m.start():b]


def init_body(v):
    m = re.search(r"void radeon_enc_%s_init\(struct radeon_encoder \*enc\)\n\{" % v, F[v])
    return F[v][m.end():F[v].index("\n}\n", m.end())]


# ---- Mesa's init chain for VCN 3, per codec and per rate control packet ----
RC_EX = True
CODEC = "avc"
assign = {}  # pointer -> (file version, function)


def run_init(v):
    lines = [l.strip() for l in init_body(v).split("\n")]
    i = 0
    stack = []  # [truth, an earlier branch was taken] of the enclosing braced ifs

    def active():
        return all(t for t, _ in stack)

    def cond(text):
        if "use_rc_per_pic_ex" in text:
            return RC_EX
        if "PIPE_VIDEO_FORMAT_MPEG4_AVC" in text:
            return CODEC == "avc"
        if "PIPE_VIDEO_FORMAT_HEVC" in text:
            return CODEC == "hevc"
        if "PIPE_VIDEO_FORMAT_AV1" in text:
            return False
        return True

    pending = None  # a braceless if/else: truth of the next statement
    last_if = None
    while i < len(lines):
        l = lines[i]
        i += 1
        if not l or l.startswith("//") or l.startswith("/*"):
            continue
        m = re.match(r"radeon_enc_(\w+)_init\(enc\);", l)
        if m and active():
            run_init(m.group(1))
            continue
        if l.startswith("if ("):
            c = cond(l)
            last_if = c
            if l.endswith("{"):
                stack.append([c, c])
            else:
                pending = c
            continue
        m = re.match(r"\} else if \((.*)\) \{$", l)
        if m:
            c = cond(m.group(1)) and not stack[-1][1]
            stack[-1] = [c, stack[-1][1] or c]
            continue
        if l.startswith("} else {"):
            stack[-1] = [not stack[-1][1], True]
            continue
        if l == "else":
            pending = not last_if
            continue
        if l == "}":
            stack.pop()
            continue
        m = re.match(r"enc->(\w+) = (radeon_enc_\w+|begin|encode|destroy);", l)
        if m:
            ok = active() and (pending is None or pending)
            pending = None
            if ok:
                assign[m.group(1)] = (v, m.group(2))
            continue
        pending = None


tables, old_choice = {}, {}
for CODEC in ("avc", "hevc"):
    for RC_EX in (True, False):
        assign = {}
        run_init("3_0")
        if RC_EX:
            tables[CODEC] = assign
        else:
            old_choice[CODEC] = assign["rc_per_pic"]  # Mesa's choice below firmware 1.29
assign = dict(tables["avc"])
for p, vf in tables["hevc"].items():
    assign["hevc:" + p] = vf
for c in ("avc", "hevc"):
    assign["old:" + c] = old_choice[c]
need = {"begin", "encode", "destroy"}
missing = (need - set(tables["avc"])) | (need - set(tables["hevc"]))
if missing:
    sys.exit("gen_mesa_vcnenc_oracle: Mesa's init chain sets no %s" % ", ".join(sorted(missing)))

# every function the chosen pointers name, from the file whose init chose it; helpers they call
# (radeon_enc_headers_h264, radeon_enc_ref_swizzle_mode) come from the same file
bodies, seen = [], set()
for ptr, (v, fn) in assign.items():
    if fn in seen or fn == "radeon_enc_dummy":
        continue
    seen.add(fn)
    b = function(F[v], fn)
    if b is None:
        sys.exit("gen_mesa_vcnenc_oracle: %s is not in radeon_vcn_enc_%s.c" % (fn, v))
    bodies.append((v, fn, b))
helpers = []
for v, fn, b in list(bodies):
    for h in ("radeon_enc_ref_swizzle_mode",):
        if h in b and h not in seen:
            seen.add(h)
            helpers.append(function(F[v], h))
# pointer prototypes (static functions are defined below the pointer table)
order = ["1_2", "2_0", "3_0"]
bodies.sort(key=lambda t: order.index(t[0]))

dpb_parts = [function(enc_c, n) for n in ("get_rec_alignment", "radeon_vcn_per_frame_integer",
                                          "radeon_vcn_per_frame_frac", "radeon_enc_rec_offset",
                                          "radeon_enc_rec_meta_offset", "pre_encode_size",
                                          "setup_dpb", "radeon_enc_add_buffer")]
if any(p is None for p in dpb_parts):
    sys.exit("gen_mesa_vcnenc_oracle: a radeon_vcn_enc.c helper moved")
eh = rd("radeon_vcn_enc.h")
macros = "".join(re.search(r"#define %s\b.*?(?<!\\)\n" % n, eh, re.S).group(0)
                 for n in ("RADEON_ENC_CS", "RADEON_ENC_BEGIN", "RADEON_ENC_READ", "RADEON_ENC_WRITE",
                           "RADEON_ENC_READWRITE", "RADEON_ENC_END"))
bsc = rd("radeon_bitstream.c")
writer = bsc[bsc.index("static const uint32_t index_to_shifts"):bsc.index("\n}\n", bsc.index("void radeon_bs_code_se(")) + 3]
# HEVC slice headers name the short-term reference picture set writer
st_rps = bsc[bsc.index("uint32_t radeon_bs_hevc_st_ref_pic_set("):
             bsc.index("\n}\n", bsc.index("uint32_t radeon_bs_hevc_st_ref_pic_set(")) + 3]
bsh = rd("radeon_bitstream.h")
bs_struct = re.search(r"struct radeon_bitstream \{.*?\};", bsh, re.S).group(0)

shim = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ac_vcn_enc.h"

/* ---- written here: what the copied functions need around them ---- */
#define MIN2(a, b) ((a) < (b) ? (a) : (b))
#define MAX2(a, b) ((a) > (b) ? (a) : (b))
#define DIV_ROUND_UP(a, b) (((a) + (b) - 1) / (b))
#define UNREACHABLE(m) abort()
#define debug_warn_once(m) ((void)0)
#define mesa_loge(...) fprintf(stderr, __VA_ARGS__)
static inline uint32_t align(uint32_t v, uint32_t a) { return (v + a - 1) / a * a; }
enum radeon_bo_domain { RADEON_DOMAIN_GTT = 2, RADEON_DOMAIN_VRAM = 4 };
enum { RADEON_USAGE_READ = 1, RADEON_USAGE_WRITE = 2, RADEON_USAGE_READWRITE = 3,
       RADEON_USAGE_SYNCHRONIZED = 8 };
enum pipe_video_format { PIPE_VIDEO_FORMAT_MPEG4_AVC = 1, PIPE_VIDEO_FORMAT_HEVC, PIPE_VIDEO_FORMAT_AV1 };
enum pipe_h2645_enc_picture_type { PIPE_H2645_ENC_PICTURE_TYPE_P, PIPE_H2645_ENC_PICTURE_TYPE_B,
   PIPE_H2645_ENC_PICTURE_TYPE_I, PIPE_H2645_ENC_PICTURE_TYPE_IDR, PIPE_H2645_ENC_PICTURE_TYPE_SKIP };
struct pb_buffer_lean { uint64_t va; };
struct radeon_cmdbuf { struct { uint32_t *buf; unsigned cdw; } current; };
struct radeon_encoder;
struct radeon_winsys {
   void (*cs_add_buffer)(struct radeon_cmdbuf *cs, struct pb_buffer_lean *buf, unsigned usage,
                         enum radeon_bo_domain domain);
   uint64_t (*buffer_get_virtual_address)(struct pb_buffer_lean *buf);
};
struct si_resource { struct pb_buffer_lean *buf; enum radeon_bo_domain domains; };
struct radeon_enc_fb_buffer { struct si_resource *res; };
struct radeon_surf { uint8_t tile_swizzle; uint64_t meta_offset;
   struct { struct { uint64_t surf_offset; uint32_t surf_pitch; uint32_t swizzle_mode; } gfx9; } u; };
struct si_screen { struct { uint32_t vcn_ip_version; } info; };
enum vcn_version_shim { VCN_3_0_0_SHIM };
struct pipe_video_codec { uint32_t width, height; enum pipe_video_format profile; };
static enum pipe_video_format u_reduce_video_profile(enum pipe_video_format p) { return p; }
struct ac_video_enc_codec_caps { bool preenc_pitch_wa; struct { bool dependent_slice_segments; } hevc; };
struct pipe_h264_enc_seq_param { uint32_t log2_max_frame_num_minus4, pic_order_cnt_type,
   log2_max_pic_order_cnt_lsb_minus4, delta_pic_order_always_zero_flag; };
struct pipe_h264_enc_pic_control { uint32_t nal_ref_idc, nal_unit_type, redundant_pic_cnt_present_flag; };
struct pipe_h264_ref_list_mod_entry { uint32_t modification_of_pic_nums_idc, abs_diff_pic_num_minus1,
   long_term_pic_num; };
struct pipe_h264_ref_pic_marking_entry { uint32_t memory_management_control_operation,
   difference_of_pic_nums_minus1, long_term_pic_num, long_term_frame_idx,
   max_long_term_frame_idx_plus1; };
struct pipe_h264_enc_slice_param { uint32_t frame_num, idr_pic_id, pic_order_cnt_lsb, redundant_pic_cnt,
   num_ref_idx_l1_active_minus1, ref_pic_list_modification_flag_l0, num_ref_list0_mod_operations,
   ref_pic_list_modification_flag_l1, num_ref_list1_mod_operations, no_output_of_prior_pics_flag,
   long_term_reference_flag, adaptive_ref_pic_marking_mode_flag, num_ref_pic_marking_operations;
   int32_t delta_pic_order_cnt0;
   struct pipe_h264_ref_list_mod_entry ref_list0_mod_operations[32], ref_list1_mod_operations[32];
   struct pipe_h264_ref_pic_marking_entry ref_pic_marking_operations[32]; };
struct pipe_h264_enc_picture_desc { struct pipe_h264_enc_seq_param seq;
   struct pipe_h264_enc_pic_control pic_ctrl; struct pipe_h264_enc_slice_param slice; };
static inline unsigned util_logbase2_ceil(unsigned n) { unsigned l = 0; while ((1u << l) < n) l++; return l; }
struct pipe_h265_st_ref_pic_set { uint32_t inter_ref_pic_set_prediction_flag, delta_idx_minus1, delta_rps_sign,
   abs_delta_rps_minus1, used_by_curr_pic_flag[16], use_delta_flag[16], num_negative_pics, num_positive_pics,
   delta_poc_s0_minus1[16], used_by_curr_pic_s0_flag[16], delta_poc_s1_minus1[16], used_by_curr_pic_s1_flag[16]; };
struct pipe_h265_enc_seq_param { uint32_t log2_max_pic_order_cnt_lsb_minus4, num_short_term_ref_pic_sets;
   struct pipe_h265_st_ref_pic_set st_ref_pic_set[65];
   uint32_t long_term_ref_pics_present_flag, num_long_term_ref_pics_sps; };
struct pipe_h265_enc_pic_param { uint32_t dependent_slice_segments_enabled_flag, output_flag_present_flag,
   cabac_init_present_flag, num_ref_idx_l0_default_active_minus1, num_ref_idx_l1_default_active_minus1,
   pps_slice_chroma_qp_offsets_present_flag, pps_loop_filter_across_slices_enabled_flag,
   deblocking_filter_override_enabled_flag, lists_modification_present_flag; };
struct pipe_h265_enc_slice_param { uint32_t no_output_of_prior_pics_flag, pic_output_flag,
   slice_pic_order_cnt_lsb, short_term_ref_pic_set_sps_flag, short_term_ref_pic_set_idx, num_long_term_sps,
   num_long_term_pics, lt_idx_sps[32], poc_lsb_lt[32], used_by_curr_pic_lt_flag[32],
   delta_poc_msb_present_flag[32], delta_poc_msb_cycle_lt[32], num_ref_idx_active_override_flag,
   num_ref_idx_l0_active_minus1, num_ref_idx_l1_active_minus1, max_num_merge_cand,
   deblocking_filter_override_flag, slice_deblocking_filter_disabled_flag;
   struct { uint32_t ref_pic_list_modification_flag_l0, list_entry_l0[16],
      ref_pic_list_modification_flag_l1, list_entry_l1[16]; } ref_pic_lists_modification; };
struct pipe_h265_enc_picture_desc { struct pipe_h265_enc_seq_param seq;
   struct pipe_h265_enc_pic_param pic; struct pipe_h265_enc_slice_param slice; };
struct radeon_enc_pic {
   enum pipe_h2645_enc_picture_type picture_type;
   struct { struct pipe_h264_enc_picture_desc *desc; } h264;
   struct { struct pipe_h265_enc_picture_desc *desc; } hevc;
   uint32_t nal_unit_type;
   rvcn_enc_hevc_slice_control_t hevc_slice_ctrl;
   rvcn_enc_hevc_slice_info_var_t hevc_slice_info_var;
   rvcn_enc_hevc_spec_misc_t hevc_spec_misc;
   rvcn_enc_hevc_deblocking_filter_t hevc_deblock;
   uint32_t num_temporal_layers, temporal_id, bit_depth_luma_minus8, bit_depth_chroma_minus8,
      total_coloc_bytes;
   rvcn_enc_quality_modes_t quality_modes;
   rvcn_enc_session_info_t session_info;
   rvcn_enc_task_info_t task_info;
   rvcn_enc_session_init_t session_init;
   rvcn_enc_layer_control_t layer_ctrl;
   rvcn_enc_layer_select_t layer_sel;
   rvcn_enc_h264_slice_control_t slice_ctrl;
   rvcn_enc_h264_slice_info_var_t h264_slice_info_var;
   rvcn_enc_h264_spec_misc_t spec_misc;
   rvcn_enc_rate_ctl_session_init_t rc_session_init;
   rvcn_enc_rate_ctl_layer_init_t rc_layer_init[RENCODE_MAX_NUM_TEMPORAL_LAYERS];
   rvcn_enc_h264_encode_params_t h264_enc_params;
   rvcn_enc_h264_deblocking_filter_t h264_deblock;
   rvcn_enc_rate_ctl_per_picture_t rc_per_pic;
   rvcn_enc_quality_params_t quality_params;
   rvcn_enc_encode_context_buffer_t ctx_buf;
   rvcn_enc_video_bitstream_buffer_t bit_buf;
   rvcn_enc_feedback_buffer_t fb_buf;
   rvcn_enc_intra_refresh_t intra_refresh;
   rvcn_enc_encode_params_t enc_params;
   rvcn_enc_qp_map_t enc_qp_map;
   rvcn_enc_latency_t enc_latency;
   rvcn_enc_stats_t enc_statistics;
   rvcn_enc_input_format_t enc_input_format;
   rvcn_enc_output_format_t enc_output_format;
};
typedef void (*enc_fn)(struct radeon_encoder *enc);
struct radeon_encoder {
   struct pipe_video_codec base;
   struct radeon_winsys *ws;
   struct si_screen *screen;
   struct ac_video_enc_codec_caps *caps;
   struct radeon_cmdbuf cs;
   rvcn_enc_cmd_t cmd;
   struct radeon_enc_pic enc_pic;
   uint32_t total_task_size, *p_task_size, alignment, dpb_size, dpb_slots, metadata_size,
      bs_size, bs_offset;
   bool need_feedback, need_rate_control, need_rc_per_pic, error;
   struct si_resource *si, *dpb, *roi;
   struct pb_buffer_lean *stats;
   struct radeon_enc_fb_buffer *fb;
   struct pb_buffer_lean *bs_handle, *handle;
   struct radeon_surf *luma, *chroma;
   enc_fn begin, encode, destroy, session_info, layer_control, layer_select, rc_session_init,
      rc_layer_init, quality_params, ctx, bitstream, feedback, intra_refresh, rc_per_pic,
      encode_params, op_init, op_close, op_enc, op_init_rc, op_init_rc_vbv, op_preset, session_init,
      encode_statistics, qp_map, encode_latency, input_format, output_format, ctx_override, metadata,
      slice_control, spec_misc, deblocking_filter, slice_header, encode_params_codec_spec,
      encode_headers;
   void (*task_info)(struct radeon_encoder *enc, bool need_feedback);
};
#define RADEON_ENC_ERR(fmt, ...) do { enc->error = true; } while (0)
static void radeon_enc_dummy(struct radeon_encoder *enc) { (void)enc; }
static void ws_add(struct radeon_cmdbuf *cs, struct pb_buffer_lean *b, unsigned u, enum radeon_bo_domain d)
{ (void)cs; (void)b; (void)u; (void)d; }
static uint64_t ws_va(struct pb_buffer_lean *b) { return b->va; }
unsigned int radeon_enc_h2645_picture_type(enum pipe_h2645_enc_picture_type type);
"""

main = r"""
/* ---- written here: the stream vcnenc encodes, given to Mesa's code ---- */
static uint32_t ib[8192];
static struct pb_buffer_lean bufs[8];
unsigned int radeon_enc_h2645_picture_type(enum pipe_h2645_enc_picture_type type)
{
   return type == PIPE_H2645_ENC_PICTURE_TYPE_P ? RENCODE_PICTURE_TYPE_P :
          type == PIPE_H2645_ENC_PICTURE_TYPE_B ? RENCODE_PICTURE_TYPE_B : RENCODE_PICTURE_TYPE_I;
}
/* args: codec(0 H.264, 1 HEVC) tenBit w h fpsNum fpsDen rc target peak qpI qpP preset frames gop level
         fullRange hdr realTime fwMinor intraRefresh changeAt newTarget newPeak cbQpOffset crQpOffset
         loopFilterAcrossSlices
         session ctx bs0 bs1 fb0 fb1 bsBytes luma chroma lumaPitchBytes chromaPitchBytes */
int main(int argc, char **argv) {
   if (argc != 38) { fprintf(stderr, "usage: see gen_mesa_vcnenc_oracle.py\\n"); return 2; }
   int64_t a[37];
   for (int i = 1; i < argc; i++) a[i - 1] = strtoll(argv[i], NULL, 0);
   uint32_t codec = a[0], ten = a[1], w = a[2], h = a[3], num = a[4], den = a[5], rc = a[6],
      target = a[7], peak = a[8], qpI = a[9], qpP = a[10], preset = a[11], frames = a[12], gop = a[13],
      level = a[14], full = a[15], hdr = a[16], rt = a[17], fwMinor = a[18] ? a[18] : 30, ir = a[19],
      changeAt = a[20], newTarget = a[21], newPeak = a[22], lfAcross = a[25], bsBytes = a[32];
   int32_t cb = (int32_t)a[23], cr = (int32_t)a[24];
   bufs[0].va = a[26]; bufs[1].va = a[27]; bufs[2].va = a[28]; bufs[3].va = a[29];
   bufs[4].va = a[30]; bufs[5].va = a[31]; bufs[6].va = a[33];
   uint64_t chroma = a[34]; uint32_t bpe = ten ? 2 : 1, lumaPitch = a[35] / bpe, chromaPitch = a[36] / bpe;

   static struct radeon_encoder e; struct radeon_encoder *enc = &e;
   static struct radeon_winsys ws = { ws_add, ws_va };
   static struct si_screen scr; static struct ac_video_enc_codec_caps caps; /* VCN 3 */
   static struct si_resource si = { &bufs[0], RADEON_DOMAIN_VRAM }, dpb = { &bufs[1], RADEON_DOMAIN_VRAM },
      fbres[2] = { { &bufs[4], RADEON_DOMAIN_GTT }, { &bufs[5], RADEON_DOMAIN_GTT } };
   static struct radeon_enc_fb_buffer fb[2] = { { &fbres[0] }, { &fbres[1] } };
   static struct radeon_surf luma, chr;
   static struct pipe_h264_enc_picture_desc desc;
   static struct pipe_h265_enc_picture_desc hdesc;
   e.ws = &ws; e.screen = &scr; e.caps = &caps; e.alignment = 256;
   scr.info.vcn_ip_version = VCN_3_0_0;
   e.base.width = w; e.base.height = h;
   e.base.profile = codec ? PIPE_VIDEO_FORMAT_HEVC : PIPE_VIDEO_FORMAT_MPEG4_AVC;
   e.cs.current.buf = ib;
   ac_vcn_enc_init_cmds(&e.cmd, VCN_3_0_0);
"""
# the pointer tables, as Mesa's init chain chose them (filled in below)
main += "@@TABLE@@" + r"""
   e.si = &si; e.dpb = &dpb; e.handle = &bufs[6]; e.luma = &luma; e.chroma = &chr;
   luma.u.gfx9.surf_pitch = lumaPitch; chr.u.gfx9.surf_pitch = chromaPitch;
   chr.u.gfx9.surf_offset = chroma - bufs[6].va;
   e.bs_size = bsBytes;

   struct radeon_enc_pic *p = &e.enc_pic;
   p->h264.desc = &desc; p->hevc.desc = &hdesc;
   desc.seq.log2_max_frame_num_minus4 = 4; desc.seq.pic_order_cnt_type = 2;
   hdesc.seq.log2_max_pic_order_cnt_lsb_minus4 = 4; hdesc.seq.num_short_term_ref_pic_sets = 1;
   hdesc.pic.pps_loop_filter_across_slices_enabled_flag = lfAcross;
   p->num_temporal_layers = 1;
   p->bit_depth_luma_minus8 = p->bit_depth_chroma_minus8 = ten ? 2 : 0;
   p->session_info.interface_version = (1u << 16) | (fwMinor > 30 ? 30 : fwMinor);
   uint32_t aw = align(w, codec ? 64 : 16), ah = align(h, 16);
   p->session_init.encode_standard = codec ? RENCODE_ENCODE_STANDARD_HEVC : RENCODE_ENCODE_STANDARD_H264;
   p->session_init.aligned_picture_width = aw; p->session_init.aligned_picture_height = ah;
   p->session_init.padding_width = aw - w; p->session_init.padding_height = ah - h;
   p->quality_modes.preset_mode = preset;
   uint32_t method = rc == 0 ? RENCODE_RATE_CONTROL_METHOD_NONE :
                     rc == 1 ? RENCODE_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR :
                               RENCODE_RATE_CONTROL_METHOD_CBR;
   p->rc_session_init.rate_control_method = method;
   p->rc_session_init.vbv_buffer_level = 64;
   p->enc_latency.encode_latency = (rt || rc == 3) ? 1000 : 0;
   #define LAYER(T, P) do { uint32_t t_ = (T), p_ = (rc >= 2) ? t_ : ((P) >= t_ ? (P) : t_); \
      rvcn_enc_rate_ctl_layer_init_t *l = &p->rc_layer_init[0]; \
      l->target_bit_rate = t_; l->peak_bit_rate = p_; l->frame_rate_num = num; l->frame_rate_den = den; \
      l->avg_target_bits_per_picture = radeon_vcn_per_frame_integer(t_, den, num); \
      l->vbv_buffer_size = rc == 3 ? l->avg_target_bits_per_picture : t_; \
      l->peak_bits_per_picture_integer = radeon_vcn_per_frame_integer(p_, den, num); \
      l->peak_bits_per_picture_fractional = radeon_vcn_per_frame_frac(p_, den, num); } while (0)
   LAYER(target, peak);
   rvcn_enc_rate_ctl_per_picture_t *pp = &p->rc_per_pic;
   pp->qp_obs = qpI; pp->min_qp_app_obs = 0; pp->max_qp_app_obs = 51; pp->max_au_size_obs = 0;
   pp->qp_i = qpI; pp->qp_p = qpP; pp->qp_b = qpP;
   pp->min_qp_i = pp->min_qp_p = pp->min_qp_b = 0; pp->max_qp_i = pp->max_qp_p = pp->max_qp_b = 51;
   pp->enabled_filler_data = rc == 2; pp->skip_frame_enable = 0; pp->enforce_hrd = rc >= 2;
   pp->qvbr_quality_level = 0;
   uint32_t blk = codec ? 64 : 16, nblocks = ((w + blk - 1) / blk) * ((h + blk - 1) / blk);
   p->slice_ctrl.slice_control_mode = RENCODE_H264_SLICE_CONTROL_MODE_FIXED_MBS;
   p->slice_ctrl.num_mbs_per_slice = nblocks;
   p->hevc_slice_ctrl.slice_control_mode = RENCODE_HEVC_SLICE_CONTROL_MODE_FIXED_CTBS;
   p->hevc_slice_ctrl.fixed_ctbs_per_slice.num_ctbs_per_slice = nblocks;
   p->hevc_slice_ctrl.fixed_ctbs_per_slice.num_ctbs_per_slice_segment = nblocks;
   p->quality_params.vbaq_mode = (preset == 2 && rc != 0) ? RENCODE_VBAQ_AUTO : RENCODE_VBAQ_NONE;
   p->spec_misc.cabac_enable = 1; p->spec_misc.half_pel_enabled = 1; p->spec_misc.quarter_pel_enabled = 1;
   p->spec_misc.profile_idc = 77; p->spec_misc.level_idc = level;
   rvcn_enc_hevc_spec_misc_t *hs = &p->hevc_spec_misc;
   hs->log2_min_luma_coding_block_size_minus3 = 1; hs->amp_disabled = 0; hs->strong_intra_smoothing_enabled = 1;
   hs->half_pel_enabled = 1; hs->quarter_pel_enabled = 1; hs->transform_skip_disabled = 1;
   hs->cu_qp_delta_enabled_flag = rc != 0;
   rvcn_enc_hevc_deblocking_filter_t *hd = &p->hevc_deblock;
   hd->loop_filter_across_slices_enabled = lfAcross; hd->cb_qp_offset = cb; hd->cr_qp_offset = cr;
   p->enc_params.allowed_max_bitstream_size = bsBytes;
   p->enc_qp_map.qp_map_type = RENCODE_QP_MAP_TYPE_NONE;
   p->enc_input_format.input_color_volume = hdr ? RENCODE_COLOR_VOLUME_G2084_BT2020 : RENCODE_COLOR_VOLUME_G22_BT709;
   p->enc_input_format.input_color_range = full ? RENCODE_COLOR_RANGE_FULL : RENCODE_COLOR_RANGE_STUDIO;
   p->enc_input_format.input_color_bit_depth = ten ? RENCODE_COLOR_BIT_DEPTH_10_BIT : RENCODE_COLOR_BIT_DEPTH_8_BIT;
   p->enc_input_format.input_color_packing_format = ten ? RENCODE_COLOR_PACKING_FORMAT_P010 : RENCODE_COLOR_PACKING_FORMAT_NV12;
   p->enc_output_format.output_color_volume = p->enc_input_format.input_color_volume;
   p->enc_output_format.output_color_range = p->enc_input_format.input_color_range;
   p->enc_output_format.output_color_bit_depth = p->enc_input_format.input_color_bit_depth;
   setup_dpb(enc, 2);

   uint32_t n = 0, idrCount = 0, lastRec = 0, refType = 0, refPoc = 0, rows = (h + blk - 1) / blk;
   for (uint32_t f = 0; f < frames; f++) {
      bool key = ir < 2 && f % (gop ? gop : 60) == 0;
      if (f == 0) key = true;
      n = key ? 0 : n + 1;
      uint32_t poc = 2 * n, rec = key ? 0 : lastRec ^ 1;
      e.need_rate_control = false; e.need_rc_per_pic = false;
      if (f && f == changeAt) { LAYER(newTarget, newPeak); e.need_rate_control = true; }
      p->picture_type = key ? PIPE_H2645_ENC_PICTURE_TYPE_IDR : PIPE_H2645_ENC_PICTURE_TYPE_P;
      /* H.264 */
      desc.pic_ctrl.nal_ref_idc = key ? 3 : 2; desc.pic_ctrl.nal_unit_type = key ? 5 : 1;
      desc.slice.frame_num = n % 256; desc.slice.idr_pic_id = idrCount & 0xffff;
      /* HEVC: POC n */
      p->nal_unit_type = key ? 19 : 1;
      hdesc.slice.slice_pic_order_cnt_lsb = n % 256;
      hdesc.slice.short_term_ref_pic_set_sps_flag = 1; hdesc.slice.max_num_merge_cand = 5;
      p->enc_params.reference_picture_index = key ? 0xffffffff : lastRec;
      p->enc_params.reconstructed_picture_index = rec;
      rvcn_enc_h264_encode_params_t *hp = &p->h264_enc_params;
      hp->input_pic_order_cnt = poc;
      hp->picture_info_l0_reference_picture0.pic_type = key ? 0 : refType;
      hp->picture_info_l0_reference_picture0.pic_order_cnt = key ? 0 : refPoc;
      hp->l0_reference_picture1_index = 0xffffffff; hp->l1_reference_picture0_index = 0xffffffff;
      hp->is_reference = 1;
      p->intra_refresh.intra_refresh_mode = 0; p->intra_refresh.offset = 0; p->intra_refresh.region_size = 0;
      if (ir > 1 && !key) {
         uint32_t size = (rows + ir - 1) / ir, off = (n % ir) * size;
         if (off < rows) { p->intra_refresh.intra_refresh_mode = RENCODE_INTRA_REFRESH_MODE_CTB_MB_ROWS;
            p->intra_refresh.offset = off; p->intra_refresh.region_size = size; }
      }
      e.bs_handle = &bufs[2 + (f % 2)]; e.fb = &fb[f % 2];
      e.cs.current.cdw = 0;
      if (f == 0) { e.need_feedback = false; e.begin(enc); }
      e.need_feedback = true;
      e.encode(enc);
      printf("frame %u\n", f);
      for (unsigned i = 0; i < e.cs.current.cdw; i++) printf("%08x\n", ib[i]);
      if (key) idrCount++;
      lastRec = rec; refType = key ? RENCODE_PICTURE_TYPE_I : RENCODE_PICTURE_TYPE_P; refPoc = poc;
   }
   e.cs.current.cdw = 0; e.need_feedback = false; e.destroy(enc);
   printf("destroy\n");
   for (unsigned i = 0; i < e.cs.current.cdw; i++) printf("%08x\n", ib[i]);
   return e.error;
}
"""

def ptable(t):
    return "".join("      e.%s = %s;\n" % (p, fn) for p, (v, fn) in sorted(t.items()))


table = ("   if (codec == 0) {\n" + ptable(tables["avc"]) + "   } else {\n" + ptable(tables["hevc"]) + "   }\n")
# as radeon_create_encoder decides use_rc_per_pic_ex on VCN 3: firmware minor 29 and later
table += "   if (fwMinor < 29) e.rc_per_pic = codec ? %s : %s;\n" % (old_choice["hevc"][1], old_choice["avc"][1])
main = main.replace("@@TABLE@@", table)
src = ("/* Generated by tests/gen_mesa_vcnenc_oracle.py. The middle part is Mesa's code (MIT), copied as it is. */\n"
       + shim + "\n/* ---- from Mesa radeon_bitstream.h / .c ---- */\n" + bs_struct + "\n"
       + "void radeon_bs_reset(struct radeon_bitstream *bs, uint8_t *out, struct radeon_cmdbuf *cs);\n"
       + "void radeon_bs_set_emulation_prevention(struct radeon_bitstream *bs, bool set);\n"
       + "void radeon_bs_flush_headers(struct radeon_bitstream *bs);\n"
       + "void radeon_bs_code_fixed_bits(struct radeon_bitstream *bs, uint32_t value, uint32_t num_bits);\n"
       + "void radeon_bs_code_ue(struct radeon_bitstream *bs, uint32_t value);\n"
       + "void radeon_bs_code_se(struct radeon_bitstream *bs, int32_t value);\n"
       + writer + "\n" + st_rps + "\n/* ---- from Mesa ac_vcn_enc.c ---- */\n" + init_cmds
       + "\n/* ---- from Mesa radeon_vcn_enc.h ---- */\n" + macros
       + "\n/* ---- from Mesa radeon_vcn_enc.c ---- */\n"
       + "void radeon_enc_add_buffer(struct radeon_encoder *enc, struct pb_buffer_lean *buf, unsigned usage, enum radeon_bo_domain domain, signed offset);\n"
       + "\n".join(dpb_parts)
       + "\n/* ---- from Mesa radeon_vcn_enc_{1_2,2_0,3_0}.c, the versions VCN 3 uses ---- */\n"
       + "\n".join(helpers) + "\n"
       + "\n".join("/* radeon_vcn_enc_%s.c */\n%s" % (v, b) for v, fn, b in bodies) + main)
open(out, "w").write(src)
print("wrote %s (%d Mesa functions)" % (out, len(bodies)))
for c in ("avc", "hevc"):
    print("  %s: %s" % (c, ", ".join("%s=%s:%s" % (p, v, fn) for p, (v, fn) in sorted(tables[c].items()))))
