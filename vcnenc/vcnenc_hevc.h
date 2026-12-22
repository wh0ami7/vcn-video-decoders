// HEVC headers for the VCN encoder, written on the CPU: VPS, SPS, PPS and the
// SLICE_HEADER template the firmware fills in. From ITU-T H.265 (2023) 7.3,
// A.4 and E.2, and from the VCN 3 firmware's template contract as Mesa's
// encoder documents it (its FIRST_SLICE, SLICE_SEGMENT, DEPENDENT_SLICE_END,
// SAO_ENABLE, SLICE_QP_DELTA and LOOP_FILTER_ACROSS_SLICES_ENABLE fields).
//
// The stream is I and P pictures only, one reference, no reordering: one
// short-term reference picture set in the SPS (the previous picture), so a
// P slice names it with a single flag; max_num_reorder_pics 0 and
// max_dec_pic_buffering 2, so decoders output each picture at once.
//
// VCN 3 has no dependent slice segments of its own (Mesa's
// dependent_slice_supported is VCN 4 and later): the PPS enables them and the
// firmware writes the segment fields (SLICE_SEGMENT).
#ifndef VCNENC_VCNENC_HEVC_H_
#define VCNENC_VCNENC_HEVC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "vcnenc_h264.h"  // VcnBitWriter, VcnSliceHeaderTemplate

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  uint32_t width, height;            // shown size in samples
  uint32_t codedWidth, codedHeight;  // the session's aligned size (64 / 16)
  uint32_t fpsNum, fpsDen;
  uint32_t peakBitrateBps;  // for the level; 0 = not limiting
  bool tenBit;              // Main10, else Main
  bool fullRange;
  uint8_t colourPrimaries, transferCharacteristics, matrixCoefficients;
  uint8_t levelIdc;         // general_level_idc (30 x level); 0 = pick
  uint8_t log2MinCbMinus3;  // the firmware's SPEC_MISC value
  bool amp, sao, strongIntraSmoothing;
  bool cuQpDelta;  // rate control or VBAQ is on
  bool loopFilterAcrossSlices;
  int8_t cbQpOffset, crQpOffset;  // pps_cb_qp_offset, pps_cr_qp_offset
} VcnHevcStreamParams;

enum {
  VCNENC_HEVC_LOG2_MAX_POC_LSB = 8,  // slice_pic_order_cnt_lsb is 8 bits
  VCNENC_HEVC_NAL_TRAIL_R = 1,
  VCNENC_HEVC_NAL_IDR_W_RADL = 19,
};

// general_level_idc of the lowest Main-tier level of Table A.8 whose
// MaxLumaPs, picture dimensions (sqrt(8 x MaxLumaPs)), MaxLumaSr and MaxBR
// (CpbVclFactor 1000) take the stream; 0 when none does.
uint8_t vcnenc_hevc_pick_level(uint32_t codedWidth, uint32_t codedHeight,
                               uint32_t fpsNum, uint32_t fpsDen,
                               uint32_t peakBitrateBps);

// NAL units with their 2-byte header, emulation prevention applied, no start
// code. The size, or 0 when out is too small or the parameters are invalid.
size_t vcnenc_hevc_write_vps(const VcnHevcStreamParams* p, uint8_t* out,
                             size_t cap);
size_t vcnenc_hevc_write_sps(const VcnHevcStreamParams* p, uint8_t* out,
                             size_t cap);
size_t vcnenc_hevc_write_pps(const VcnHevcStreamParams* p, uint8_t* out,
                             size_t cap);

// One slice per picture: an IDR (IDR_W_RADL) or a P picture (TRAIL_R)
// referring to the previous one. pocLsb: PicOrderCntVal mod 256.
bool vcnenc_hevc_slice_header_template(bool idr, uint32_t pocLsb, bool sao,
                                       bool loopFilterAcrossSlices,
                                       VcnSliceHeaderTemplate* out);

#ifdef __cplusplus
}
#endif

#endif  // VCNENC_VCNENC_HEVC_H_
