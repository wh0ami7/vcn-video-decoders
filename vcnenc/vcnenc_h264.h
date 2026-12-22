// H.264 headers for the VCN encoder, written on the CPU: the sequence and
// picture parameter sets, and the slice header template the firmware fills in
// (ENCODE_IB_PARAM_SLICE_HEADER). Built from ITU-T H.264 (2021) 7.3 and E.1,
// and from the firmware's template contract (sixteen template dwords, sixteen
// instruction / bit-count pairs, each COPY run starting on a new dword, most
// significant byte first) as Mesa's VCN encoder documents it.
//
// The stream is I and P pictures only, one reference, no reordering:
//   - Main profile, CABAC, pic_order_cnt_type 2 (order follows frame_num), so
//     slice headers carry no POC and decoders need no reordering delay;
//   - VUI with the colour description, timing and bitstream_restriction
//     (max_num_reorder_frames 0, max_dec_frame_buffering 1), which lets a
//     decoder output each picture as soon as it is decoded.
#ifndef VCNENC_VCNENC_H264_H_
#define VCNENC_VCNENC_H264_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// RBSP writer. With emulation prevention on, 0x000000..0x000003 never comes
// out: a 0x03 goes in after two zero bytes (7.4.1).
typedef struct {
  uint8_t* buf;
  size_t cap;
  size_t len;     // bytes written
  uint32_t acc;   // pending bits, most significant first
  uint32_t nacc;  // how many
  uint64_t bits;  // payload bits written (no emulation prevention bytes)
  int zeros;      // zero bytes in a row, for emulation prevention
  bool epb;
  bool overflow;
} VcnBitWriter;

void vcn_bw_init(VcnBitWriter* w, uint8_t* buf, size_t cap, bool epb);
void vcn_bw_bits(VcnBitWriter* w, uint32_t value, uint32_t n);  // n <= 32
void vcn_bw_ue(VcnBitWriter* w, uint32_t v);
void vcn_bw_se(VcnBitWriter* w, int32_t v);
// rbsp_trailing_bits: a one, then zeros to the byte boundary.
void vcn_bw_trailing(VcnBitWriter* w);
// Pads the last partial byte with zeros (no stop bit) and writes it out.
void vcn_bw_flush(VcnBitWriter* w);

typedef struct {
  uint32_t width, height;  // shown size in samples (even)
  uint32_t fpsNum, fpsDen;
  uint32_t peakBitrateBps;  // for the level choice; 0 = not limiting
  bool fullRange;
  uint8_t colourPrimaries, transferCharacteristics, matrixCoefficients;
  uint8_t levelIdc;  // 0: the lowest level that fits (vcnenc_h264_pick_level)
  bool cabac;
} VcnH264StreamParams;

enum {
  VCNENC_H264_PROFILE_MAIN = 77,
  VCNENC_H264_LOG2_MAX_FRAME_NUM = 8,  // frame_num wraps at 256
};

// The lowest level of Table A-1 whose MaxFS, MaxMBPS, frame dimensions and
// MaxBR (Main: cpbBrVclFactor 1000) take the stream; 0 when none does.
uint8_t vcnenc_h264_pick_level(uint32_t width, uint32_t height, uint32_t fpsNum,
                               uint32_t fpsDen, uint32_t peakBitrateBps);

// The NAL units, header byte included, emulation prevention applied, no start
// code. Return the size, or 0 when they do not fit cap or the size is invalid.
size_t vcnenc_h264_write_sps(const VcnH264StreamParams* p, uint8_t* out,
                             size_t cap);
size_t vcnenc_h264_write_pps(const VcnH264StreamParams* p, uint8_t* out,
                             size_t cap);

// The SLICE_HEADER packet's payload.
enum {
  VCNENC_SLICE_TEMPLATE_DWORDS = 16,
  VCNENC_SLICE_TEMPLATE_INSTRUCTIONS = 16,
};
typedef struct {
  uint32_t templ[VCNENC_SLICE_TEMPLATE_DWORDS];
  uint32_t instruction[VCNENC_SLICE_TEMPLATE_INSTRUCTIONS];
  uint32_t numBits[VCNENC_SLICE_TEMPLATE_INSTRUCTIONS];
} VcnSliceHeaderTemplate;

// One slice per picture. idr: an IDR picture (nal_unit_type 5), else a P
// picture that is a reference (nal_unit_type 1). frameNum < 256.
bool vcnenc_h264_slice_header_template(bool idr, uint32_t frameNum,
                                       uint32_t idrPicId, bool cabac,
                                       VcnSliceHeaderTemplate* out);

// Annex B (start codes) to 4-byte big-endian length prefixes, as an avcC
// sample holds them. Parameter sets (7, 8) and access unit delimiters (9) are
// left out: they travel in the format description. Returns the size, or 0
// when out is too small or there is no NAL unit.
size_t vcnenc_annexb_to_avcc(const uint8_t* in, size_t n, uint8_t* out,
                             size_t cap);
// The same for an hvcC sample: VPS, SPS, PPS (32..34) and access unit
// delimiters (35) stay out.
size_t vcnenc_annexb_to_hvcc(const uint8_t* in, size_t n, uint8_t* out,
                             size_t cap);

#ifdef __cplusplus
}
#endif

#endif  // VCNENC_VCNENC_H264_H_
