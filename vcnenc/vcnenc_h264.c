#include "vcnenc_h264.h"

#include <string.h>

#include "vcnenc_msg.h"

// ---- bit writer
// --------------------------------------------------------------

void vcn_bw_init(VcnBitWriter* w, uint8_t* buf, size_t cap, bool epb) {
  memset(w, 0, sizeof(*w));
  w->buf = buf;
  w->cap = cap;
  w->epb = epb;
}

static void put_byte(VcnBitWriter* w, uint8_t b) {
  if (w->epb && w->zeros >= 2 && b <= 3) {
    if (w->len >= w->cap) {
      w->overflow = true;
      return;
    }
    w->buf[w->len++] = 3;
    w->zeros = 0;
  }
  if (w->len >= w->cap) {
    w->overflow = true;
    return;
  }
  w->buf[w->len++] = b;
  w->zeros = b == 0 ? w->zeros + 1 : 0;
}

void vcn_bw_bits(VcnBitWriter* w, uint32_t value, uint32_t n) {
  while (n > 0) {
    uint32_t take = n > 8 ? 8 : n;
    uint32_t chunk = (value >> (n - take)) & ((1u << take) - 1u);
    n -= take;
    w->bits += take;
    w->acc = (w->acc << take) | chunk;
    w->nacc += take;
    while (w->nacc >= 8) {
      put_byte(w, (uint8_t)(w->acc >> (w->nacc - 8)));
      w->nacc -= 8;
      w->acc &= (1u << w->nacc) - 1u;
    }
  }
}

void vcn_bw_ue(VcnBitWriter* w, uint32_t v) {
  uint64_t code = (uint64_t)v + 1;
  uint32_t len = 0;
  while ((code >> len) > 1) len++;
  vcn_bw_bits(w, 0, len);  // leading zeros
  // the code itself, len + 1 bits, may be 33 bits for v = 2^32 - 1
  if (len + 1 > 32) {
    vcn_bw_bits(w, (uint32_t)(code >> 32), len + 1 - 32);
    vcn_bw_bits(w, (uint32_t)code, 32);
  } else {
    vcn_bw_bits(w, (uint32_t)code, len + 1);
  }
}

void vcn_bw_se(VcnBitWriter* w, int32_t v) {
  uint32_t k = v > 0 ? 2u * (uint32_t)v - 1u : 2u * (uint32_t)(-(int64_t)v);
  vcn_bw_ue(w, k);
}

void vcn_bw_flush(VcnBitWriter* w) {
  if (w->nacc) {
    put_byte(w, (uint8_t)(w->acc << (8 - w->nacc)));
    w->acc = 0;
    w->nacc = 0;
  }
}

void vcn_bw_trailing(VcnBitWriter* w) {
  vcn_bw_bits(w, 1, 1);
  if (w->nacc) vcn_bw_bits(w, 0, 8 - w->nacc);
}

// ---- levels (Table A-1)
// --------------------------------------------------------

typedef struct {
  uint8_t idc;
  uint32_t maxMbps, maxFs, maxBrKbps;
} Level;
static const Level kLevels[] = {
    {10, 1485, 99, 64},
    {11, 3000, 396, 192},
    {12, 6000, 396, 384},
    {13, 11880, 396, 768},
    {20, 11880, 396, 2000},
    {21, 19800, 792, 4000},
    {22, 20250, 1620, 4000},
    {30, 40500, 1620, 10000},
    {31, 108000, 3600, 14000},
    {32, 216000, 5120, 20000},
    {40, 245760, 8192, 20000},
    {41, 245760, 8192, 50000},
    {42, 522240, 8704, 50000},
    {50, 589824, 22080, 135000},
    {51, 983040, 36864, 240000},
    {52, 2073600, 36864, 240000},
    {60, 4177920, 139264, 240000},
    {61, 8355840, 139264, 480000},
    {62, 16711680, 139264, 800000},
};

uint8_t vcnenc_h264_pick_level(uint32_t width, uint32_t height, uint32_t fpsNum,
                               uint32_t fpsDen, uint32_t peakBitrateBps) {
  if (!width || !height) return 0;
  if (!fpsNum || !fpsDen) {
    fpsNum = 30;
    fpsDen = 1;
  }
  uint64_t wMbs = (width + 15) / 16, hMbs = (height + 15) / 16;
  uint64_t fs = wMbs * hMbs;
  uint64_t mbpsCeil = (fs * fpsNum + fpsDen - 1) / fpsDen;
  for (size_t i = 0; i < sizeof(kLevels) / sizeof(kLevels[0]); i++) {
    const Level* l = &kLevels[i];
    // A.3.1 f): each dimension at most sqrt(8 * MaxFS) macroblocks
    uint64_t lim = 8ull * l->maxFs;
    if (fs > l->maxFs || wMbs * wMbs > lim || hMbs * hMbs > lim) continue;
    if (mbpsCeil > l->maxMbps) continue;
    if (peakBitrateBps && peakBitrateBps > (uint64_t)l->maxBrKbps * 1000u)
      continue;
    return l->idc;
  }
  return 0;
}

// ---- parameter sets --------------------------------------------------------

static bool sizes_ok(const VcnH264StreamParams* p) {
  return p && p->width >= 16 && p->height >= 16 && !(p->width & 1) &&
         !(p->height & 1) && p->width <= 8192 && p->height <= 8192;
}

static void vui(VcnBitWriter* w, const VcnH264StreamParams* p) {
  vcn_bw_bits(w, 1, 1);  // aspect_ratio_info_present_flag
  vcn_bw_bits(w, 1, 8);  // aspect_ratio_idc 1: square samples
  vcn_bw_bits(w, 0, 1);  // overscan_info_present_flag
  vcn_bw_bits(w, 1, 1);  // video_signal_type_present_flag
  vcn_bw_bits(w, 5, 3);  // video_format: unspecified
  vcn_bw_bits(w, p->fullRange ? 1 : 0, 1);
  vcn_bw_bits(w, 1, 1);  // colour_description_present_flag
  vcn_bw_bits(w, p->colourPrimaries, 8);
  vcn_bw_bits(w, p->transferCharacteristics, 8);
  vcn_bw_bits(w, p->matrixCoefficients, 8);
  vcn_bw_bits(w, 0, 1);  // chroma_loc_info_present_flag
  uint32_t num = p->fpsNum ? p->fpsNum : 30, den = p->fpsDen ? p->fpsDen : 1;
  vcn_bw_bits(w, 1, 1);          // timing_info_present_flag
  vcn_bw_bits(w, den, 32);       // num_units_in_tick
  vcn_bw_bits(w, 2u * num, 32);  // time_scale: two ticks per frame
  vcn_bw_bits(w, 1, 1);          // fixed_frame_rate_flag
  vcn_bw_bits(w, 0, 1);          // nal_hrd_parameters_present_flag
  vcn_bw_bits(w, 0, 1);          // vcl_hrd_parameters_present_flag
  vcn_bw_bits(w, 0, 1);          // pic_struct_present_flag
  vcn_bw_bits(w, 1, 1);          // bitstream_restriction_flag
  vcn_bw_bits(w, 1, 1);          // motion_vectors_over_pic_boundaries_flag
  vcn_bw_ue(w, 0);               // max_bytes_per_pic_denom: no limit
  vcn_bw_ue(w, 0);               // max_bits_per_mb_denom: no limit
  // E.2.1: 0..16, 16 when absent. Less would promise a smaller vector range
  // than the encoder may use.
  vcn_bw_ue(w, 16);  // log2_max_mv_length_horizontal
  vcn_bw_ue(w, 16);  // log2_max_mv_length_vertical
  vcn_bw_ue(w, 0);   // max_num_reorder_frames: output at once
  vcn_bw_ue(w, 1);   // max_dec_frame_buffering: the one reference
}

size_t vcnenc_h264_write_sps(const VcnH264StreamParams* p, uint8_t* out,
                             size_t cap) {
  if (!sizes_ok(p) || !out) return 0;
  uint8_t level = p->levelIdc
                      ? p->levelIdc
                      : vcnenc_h264_pick_level(p->width, p->height, p->fpsNum,
                                               p->fpsDen, p->peakBitrateBps);
  if (!level) return 0;
  uint32_t wMbs = (p->width + 15) / 16, hMbs = (p->height + 15) / 16;
  VcnBitWriter w;
  vcn_bw_init(&w, out, cap, false);
  vcn_bw_bits(&w, 0x67, 8);  // nal_ref_idc 3, nal_unit_type 7
  w.epb = true;
  vcn_bw_bits(&w, VCNENC_H264_PROFILE_MAIN, 8);
  vcn_bw_bits(&w, 0x40, 8);  // constraint_set1_flag (Main), reserved_zero_2bits
  vcn_bw_bits(&w, level, 8);
  vcn_bw_ue(&w, 0);  // seq_parameter_set_id
  vcn_bw_ue(&w, VCNENC_H264_LOG2_MAX_FRAME_NUM - 4);
  vcn_bw_ue(&w, 2);       // pic_order_cnt_type
  vcn_bw_ue(&w, 1);       // max_num_ref_frames
  vcn_bw_bits(&w, 0, 1);  // gaps_in_frame_num_value_allowed_flag
  vcn_bw_ue(&w, wMbs - 1);
  vcn_bw_ue(&w, hMbs - 1);  // pic_height_in_map_units_minus1 (frames only)
  vcn_bw_bits(&w, 1, 1);    // frame_mbs_only_flag
  vcn_bw_bits(&w, 1, 1);    // direct_8x8_inference_flag
  uint32_t cropR = (wMbs * 16 - p->width) / 2,
           cropB = (hMbs * 16 - p->height) / 2;
  vcn_bw_bits(&w, cropR || cropB ? 1 : 0, 1);  // frame_cropping_flag
  if (cropR || cropB) {  // CropUnitX = CropUnitY = 2 for 4:2:0 frames
    vcn_bw_ue(&w, 0);
    vcn_bw_ue(&w, cropR);
    vcn_bw_ue(&w, 0);
    vcn_bw_ue(&w, cropB);
  }
  vcn_bw_bits(&w, 1, 1);  // vui_parameters_present_flag
  vui(&w, p);
  vcn_bw_trailing(&w);
  return w.overflow ? 0 : w.len;
}

size_t vcnenc_h264_write_pps(const VcnH264StreamParams* p, uint8_t* out,
                             size_t cap) {
  if (!p || !out) return 0;
  VcnBitWriter w;
  vcn_bw_init(&w, out, cap, false);
  vcn_bw_bits(&w, 0x68, 8);  // nal_ref_idc 3, nal_unit_type 8
  w.epb = true;
  vcn_bw_ue(&w, 0);                      // pic_parameter_set_id
  vcn_bw_ue(&w, 0);                      // seq_parameter_set_id
  vcn_bw_bits(&w, p->cabac ? 1 : 0, 1);  // entropy_coding_mode_flag
  vcn_bw_bits(&w, 0, 1);  // bottom_field_pic_order_in_frame_present_flag
  vcn_bw_ue(&w, 0);       // num_slice_groups_minus1
  vcn_bw_ue(&w, 0);       // num_ref_idx_l0_default_active_minus1
  vcn_bw_ue(&w, 0);       // num_ref_idx_l1_default_active_minus1
  vcn_bw_bits(&w, 0, 1);  // weighted_pred_flag
  vcn_bw_bits(&w, 0, 2);  // weighted_bipred_idc
  vcn_bw_se(&w, 0);       // pic_init_qp_minus26
  vcn_bw_se(&w, 0);       // pic_init_qs_minus26
  vcn_bw_se(&w, 0);       // chroma_qp_index_offset
  // Off: the slice headers then carry no deblocking fields, and the filter
  // runs with the defaults the DEBLOCKING_FILTER packet also gives (idc 0,
  // offsets 0).
  vcn_bw_bits(&w, 0, 1);  // deblocking_filter_control_present_flag
  vcn_bw_bits(&w, 0, 1);  // constrained_intra_pred_flag
  vcn_bw_bits(&w, 0, 1);  // redundant_pic_cnt_present_flag
  vcn_bw_trailing(&w);
  return w.overflow ? 0 : w.len;
}

// ---- slice header template
// ---------------------------------------------------

typedef struct {
  VcnSliceHeaderTemplate* t;
  uint32_t dword;  // next free template dword
  uint32_t inst;   // next instruction
  bool ok;
} Tmpl;

// Ends a COPY run: its bytes go in from the next free dword, most significant
// byte first, and the run's real bit count goes with the instruction.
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

bool vcnenc_h264_slice_header_template(bool idr, uint32_t frameNum,
                                       uint32_t idrPicId, bool cabac,
                                       VcnSliceHeaderTemplate* out) {
  if (!out || frameNum >= (1u << VCNENC_H264_LOG2_MAX_FRAME_NUM) ||
      (idr && frameNum) || idrPicId > 65535)
    return false;
  memset(out, 0, sizeof(*out));
  Tmpl t = {out, 0, 0, true};
  uint8_t buf[64];
  VcnBitWriter w;

  // nal_unit_header: forbidden_zero_bit, nal_ref_idc, nal_unit_type
  vcn_bw_init(&w, buf, sizeof(buf), false);
  vcn_bw_bits(&w, 0, 1);
  vcn_bw_bits(&w, idr ? 3 : 2, 2);
  vcn_bw_bits(&w, idr ? 5 : 1, 5);
  copy_run(&t, &w);
  instr(&t, RENCODE_H264_HEADER_INSTRUCTION_FIRST_MB);  // first_mb_in_slice

  vcn_bw_init(&w, buf, sizeof(buf), false);
  vcn_bw_ue(&w, idr ? 7 : 5);  // slice_type: I or P, all slices alike
  vcn_bw_ue(&w, 0);            // pic_parameter_set_id
  vcn_bw_bits(&w, frameNum, VCNENC_H264_LOG2_MAX_FRAME_NUM);
  if (idr) vcn_bw_ue(&w, idrPicId);
  // pic_order_cnt_type 2: no POC fields
  if (!idr) {
    vcn_bw_bits(&w, 0, 1);  // num_ref_idx_active_override_flag
    vcn_bw_bits(&w, 0, 1);  // ref_pic_list_modification_flag_l0
  }
  // dec_ref_pic_marking (every picture is a reference)
  if (idr) {
    vcn_bw_bits(&w, 0, 1);  // no_output_of_prior_pics_flag
    vcn_bw_bits(&w, 0, 1);  // long_term_reference_flag
  } else {
    vcn_bw_bits(&w, 0, 1);  // adaptive_ref_pic_marking_mode_flag: sliding
  }
  if (cabac && !idr) vcn_bw_ue(&w, 0);  // cabac_init_idc
  copy_run(&t, &w);
  instr(&t, RENCODE_H264_HEADER_INSTRUCTION_SLICE_QP_DELTA);
  // deblocking_filter_control_present_flag is 0 in the PPS: the last run is
  // empty, a COPY of 0 bits, as the firmware's other users send it.
  vcn_bw_init(&w, buf, sizeof(buf), false);
  copy_run(&t, &w);
  instr(&t, RENCODE_HEADER_INSTRUCTION_END);
  return t.ok;
}

// ---- Annex B to length prefixes
// -----------------------------------------------

// The next start code at or after i: its position, *scLen its length (3/4).
static size_t next_start(const uint8_t* b, size_t n, size_t i, size_t* scLen) {
  for (; i + 3 <= n; i++) {
    if (b[i] == 0 && b[i + 1] == 0) {
      if (b[i + 2] == 1) {
        *scLen = 3;
        return i;
      }
      if (i + 4 <= n && b[i + 2] == 0 && b[i + 3] == 1) {
        *scLen = 4;
        return i;
      }
    }
  }
  *scLen = 0;
  return n;
}

static bool out_of_band(const uint8_t* nal, bool hevc) {
  if (hevc) {
    uint8_t type = (nal[0] >> 1) & 0x3f;
    return type >= 32 && type <= 35;  // VPS, SPS, PPS, AUD
  }
  uint8_t type = nal[0] & 0x1f;
  return type == 7 || type == 8 || type == 9;  // SPS, PPS, AUD
}

static size_t annexb_to_lengths(const uint8_t* in, size_t n, uint8_t* out,
                                size_t cap, bool hevc);

size_t vcnenc_annexb_to_avcc(const uint8_t* in, size_t n, uint8_t* out,
                             size_t cap) {
  return annexb_to_lengths(in, n, out, cap, false);
}
size_t vcnenc_annexb_to_hvcc(const uint8_t* in, size_t n, uint8_t* out,
                             size_t cap) {
  return annexb_to_lengths(in, n, out, cap, true);
}

static size_t annexb_to_lengths(const uint8_t* in, size_t n, uint8_t* out,
                                size_t cap, bool hevc) {
  if (!in || !out) return 0;
  size_t sc, pos = next_start(in, n, 0, &sc), o = 0;
  bool any = false;
  while (pos < n) {
    size_t start = pos + sc, nsc;
    size_t next = next_start(in, n, start, &nsc);
    size_t end = next;
    // trailing_zero_8bits belong to no NAL unit
    while (end > start && in[end - 1] == 0) end--;
    // an HEVC NAL unit has a 2-byte header
    if (end > start + (hevc ? 1u : 0u)) {
      if (!out_of_band(in + start, hevc)) {
        size_t len = end - start;
        if (len > UINT32_MAX || o + 4 + len > cap) return 0;
        out[o++] = (uint8_t)(len >> 24);
        out[o++] = (uint8_t)(len >> 16);
        out[o++] = (uint8_t)(len >> 8);
        out[o++] = (uint8_t)len;
        memcpy(out + o, in + start, len);
        o += len;
        any = true;
      }
    }
    pos = next;
    sc = nsc;
  }
  return any ? o : 0;
}
