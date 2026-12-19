// colortest: the colour of the decoded pictures, without the GPU. It checks:
//
//   1. CoreVideo names the H.273 code points the plug-ins use (BT.709,
//      BT.2020, PQ, HLG) and has no name for "unspecified";
//   2. AV1: the parser reads the colour config of a 10-bit sequence header,
//      and keeps the HDR_MDCV and HDR_CLL metadata OBUs; av1_hdr_mdcv and
//      av1_hdr_cll give the HEVC SEI layout CoreVideo takes (primaries
//      green, blue, red; 0.00002 and 0.0001 cd/m2 units);
//   3. AV1: a metadata OBU cut short, one of another type and one with a
//      broken type field change nothing and are not errors; a later one
//      replaces the earlier one; an HDR10+ (ITU-T T.35) OBU gives its payload
//      without the OBU's trailing bits, and it holds for the frame shown in
//      its temporal unit only (a real stream, file.ivf);
//   4. VP9: a profile 2 key frame header gives color_space BT.2020 and
//      video range; a refused header leaves them as they were; color_space
//      names primaries and matrix, never the transfer; vpcC version 1 gives
//      its three code points, version 0 none;
//   5. the format description's colour extensions are read back into code
//      points, and the attachments set on a real pixel buffer are the names
//      and bytes asked for, HDR10+ under CoreVideo's own key, and are taken
//      off again.
//
// usage: colortest file.ivf   (a single-tile AV1 stream whose first two
//                              temporal units each show a frame;
//                              exit status 0 = pass)
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "av1parse.h"
#include "obuwrite.h"
#include "vp9parse.h"
#include "vtcolor.h"

static int failures;
static void expect(const char* what, bool ok) {
  printf("%s %s\n", ok ? "PASS" : "FAIL", what);
  if (!ok) failures++;
}
static bool same(CFTypeRef a, CFTypeRef b) {
  return a == b || (a && b && CFEqual(a, b));
}

// Typical HDR10 mastering display (P3 primaries, D65, 1000 / 0.005 cd/m2),
// in AV1's fixed point, red, green, blue.
static const uint16_t kPX[3] = {44564, 17367, 9830};
static const uint16_t kPY[3] = {20972, 45220, 3932};
// The same in the HEVC SEI layout: G, B, R, white point, max, min.
static const uint8_t kMdcv[24] = {
    0x33, 0xc2, 0x86, 0xc4, 0x1d, 0x4c, 0x0b, 0xb8, 0x84, 0xd0, 0x3e, 0x80,
    0x3d, 0x13, 0x40, 0x42, 0x00, 0x98, 0x96, 0x80, 0x00, 0x00, 0x00, 0x32};

static int no_frames(void* ctx, AV1Parser* p, AV1ParseResult kind) {
  (void)ctx, (void)p, (void)kind;
  return -1;
}

static void test_names(void) {
  expect(
      "CoreVideo names H.273 primaries 1 and 9",
      same(vt_primaries_name(1), kCVImageBufferColorPrimaries_ITU_R_709_2) &&
          same(vt_primaries_name(9), kCVImageBufferColorPrimaries_ITU_R_2020));
  expect(
      "CoreVideo names transfer 1, 16 (PQ) and 18 (HLG)",
      same(vt_transfer_name(1), kCVImageBufferTransferFunction_ITU_R_709_2) &&
          same(vt_transfer_name(16),
               kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ) &&
          same(vt_transfer_name(18),
               kCVImageBufferTransferFunction_ITU_R_2100_HLG));
  expect("CoreVideo names matrix 1, 6 and 9",
         same(vt_matrix_name(1), kCVImageBufferYCbCrMatrix_ITU_R_709_2) &&
             same(vt_matrix_name(6), kCVImageBufferYCbCrMatrix_ITU_R_601_4) &&
             same(vt_matrix_name(9), kCVImageBufferYCbCrMatrix_ITU_R_2020));
  expect("matrix 5 (BT.470BG) is BT.601 too",
         same(vt_matrix_name(5), kCVImageBufferYCbCrMatrix_ITU_R_601_4));
  expect("a code point CoreVideo has only a made-up name for has none",
         !vt_primaries_name(4) && !vt_transfer_name(4) && !vt_matrix_name(8) &&
             vt_transfer_name(14));  // 14: BT.2020 10-bit, named as BT.709
  expect("unspecified (2) and not given (-1) have no name",
         !vt_primaries_name(2) && !vt_transfer_name(2) && !vt_matrix_name(2) &&
             !vt_primaries_name(-1) && !vt_transfer_name(-1) &&
             !vt_matrix_name(-1));
}

static void test_av1(void) {
  AV1Parser p;
  av1_parser_init(&p);
  uint8_t tu[512];
  size_t n = obu_sequence_header(tu, 0, 0, 10, 9, 16, 9, 0);
  n = obu_mdcv(tu, n, kPX, kPY, 20493, 21561, 1000 << 8, 82, 0);
  n = obu_cll(tu, n, 1000, 400);
  expect("AV1: a sequence header and HDR metadata parse",
         !av1_parse_temporal_unit(&p, tu, n, no_frames, NULL));
  expect("AV1: 10 bits, BT.2020 PQ, video range",
         p.seq.valid && p.seq.BitDepth == 10 &&
             p.seq.color_description_present_flag &&
             p.seq.color_primaries == 9 &&
             p.seq.transfer_characteristics == 16 &&
             p.seq.matrix_coefficients == 9 && p.seq.color_range == 0);
  uint8_t m[24], c[4];
  expect("AV1: the mastering display in the HEVC SEI layout",
         av1_hdr_mdcv(&p.hdr, m) && !memcmp(m, kMdcv, 24));
  static const uint8_t kCll[4] = {0x03, 0xe8, 0x01, 0x90};
  expect("AV1: the content light level in the HEVC SEI layout",
         av1_hdr_cll(&p.hdr, c) && !memcmp(c, kCll, 4));

  // Damaged or other metadata: nothing changes, no error.
  AV1HdrMetadata before = p.hdr;
  n = obu_mdcv(tu, 0, kPX, kPY, 1, 1, 1, 1, 1);  // one byte short
  uint8_t other[3] = {4, 0xb5, 0};               // ITU-T T.35
  n = obu_append(tu, n, 5, other, sizeof(other));
  uint8_t badType[2] = {0x80, 0x80};  // leb128 that never ends
  n = obu_append(tu, n, 5, badType, sizeof(badType));
  uint8_t cutCll[4] = {1, 0, 1, 0};  // type + 3 bytes
  n = obu_append(tu, n, 5, cutCll, sizeof(cutCll));
  n = obu_append(tu, n, 5, other, 0);  // no payload at all
  expect("AV1: cut, unknown and broken metadata OBUs are not errors",
         !av1_parse_temporal_unit(&p, tu, n, no_frames, NULL));
  expect("AV1: ... and change nothing",
         !memcmp(&before, &p.hdr, sizeof(before)));
  n = obu_cll(tu, 0, 4000, 1000);
  av1_parse_temporal_unit(&p, tu, n, no_frames, NULL);
  expect(
      "AV1: a later light level replaces the earlier, the mastering "
      "display stays",
      p.hdr.max_cll == 4000 && p.hdr.max_fall == 1000 && p.hdr.has_mdcv);
  AV1HdrMetadata none = {0};
  expect("AV1: no metadata, no bytes",
         !av1_hdr_mdcv(&none, m) && !av1_hdr_cll(&none, c));
  // Rounding and limits: 1.0 in 0.16 is over HEVC's 50000; 0.5 is 25000.
  AV1HdrMetadata edge = {.has_mdcv = true,
                         .primary_x = {65535, 32768, 0},
                         .luminance_max = UINT32_MAX,
                         .luminance_min = UINT32_MAX};
  av1_hdr_mdcv(&edge, m);
  expect("AV1: chromaticity stays within 0..50000, luminance within 32 bits",
         m[8] == 0xc3 && m[9] == 0x4f &&        // red x 65535 -> 49999
             m[0] == 0x61 && m[1] == 0xa8 &&    // green x 0.5 -> 25000
             m[16] == 0xff && m[19] == 0xff &&  // max saturates
             m[20] == 0x9c && m[23] == 0xff);   // min fits: 0x9c3fffff
  av1_parser_free(&p);

  // SMPTE ST 2094-40 (HDR10+) ITU-T T.35 OBUs: the payload without the
  // OBU's trailing bits (a 0x80 byte, then zero bytes), as AV1 5.3.4 and
  // dav1d read it.
  static const uint8_t kHp[] = {
      0xB5, 0x00, 0x3C,        // USA / Samsung HDR10+ LLC
      0x00, 0x01, 0x04, 0x01,  // oriented=1, app_id=4, app_ver=1
      0x40, 0x00, 0x01, 0x02   // dynamic tone-mapping payload bytes
  };
  static const struct {
    const char* what;
    uint8_t tail[3];
    size_t tailLen;
    size_t want;  // payload bytes kept
  } kTails[] = {
      {"AV1: HDR10+ with trailing bits gives the 11-byte payload, no 0x80",
       {0x80},
       1,
       sizeof(kHp)},
      {"AV1: ... with trailing zero bytes after the 0x80 too",
       {0x80, 0, 0},
       3,
       sizeof(kHp)},
      {"AV1: ... an OBU written without trailing bits keeps every byte",
       {0},
       0,
       sizeof(kHp)},
      {"AV1: ... a payload that ends in 0x80 keeps it, only the trailing "
       "byte goes",
       {0x80, 0x80},
       2,
       sizeof(kHp) + 1},
  };
  for (size_t i = 0; i < sizeof(kTails) / sizeof(kTails[0]); i++) {
    av1_parser_init(&p);
    uint8_t obu[64] = {4};  // METADATA_TYPE_ITUT_T35
    memcpy(obu + 1, kHp, sizeof(kHp));
    memcpy(obu + 1 + sizeof(kHp), kTails[i].tail, kTails[i].tailLen);
    n = obu_append(tu, 0, 5, obu, 1 + sizeof(kHp) + kTails[i].tailLen);
    uint8_t hpOut[64] = {0};
    size_t hpLen = 0;
    expect(kTails[i].what,
           !av1_parse_temporal_unit(&p, tu, n, no_frames, NULL) &&
               av1_hdr_hdr10plus(&p.hdr, hpOut, sizeof(hpOut), &hpLen) &&
               hpLen == kTails[i].want && !memcmp(hpOut, kHp, sizeof(kHp)) &&
               (hpLen == sizeof(kHp) || hpOut[sizeof(kHp)] == 0x80));
    av1_parser_free(&p);
  }

  // A 12-bit profile 2 header reads as 12 bits (vcnav1.c refuses it).
  av1_parser_init(&p);
  n = obu_sequence_header(tu, 0, 2, 12, 9, 16, 9, 0);
  expect("AV1: a 12-bit profile 2 header reads as 12 bits",
         !av1_parse_temporal_unit(&p, tu, n, no_frames, NULL) &&
             p.seq.BitDepth == 12 && p.seq.seq_profile == 2);
  av1_parser_free(&p);
}

// HDR10+ across the temporal units of a real stream: it holds for the frame
// shown with it and not for the frames after.
// The first max frames of an IVF file, one after another in the buffer
// returned (free it), their sizes in sizes; *n is how many were read.
static uint8_t* ivf_frames(const char* path, size_t* sizes, int max, int* n) {
  *n = 0;
  FILE* f = fopen(path, "rb");
  if (!f) return NULL;
  uint8_t h[32];
  uint8_t* out = NULL;
  size_t used = 0;
  if (fread(h, 1, 32, f) == 32 && !memcmp(h, "DKIF", 4) &&
      !fseek(f, h[6] | h[7] << 8, SEEK_SET)) {
    uint8_t fh[12];
    while (*n < max && fread(fh, 1, 12, f) == 12) {
      size_t sz = fh[0] | (size_t)fh[1] << 8 | (size_t)fh[2] << 16 |
                  (size_t)fh[3] << 24;
      uint8_t* grown = sz <= (1 << 20) ? realloc(out, used + sz) : NULL;
      if (!grown) break;
      out = grown;
      if (fread(out + used, 1, sz, f) != sz) break;
      used += sz;
      sizes[(*n)++] = sz;
    }
  }
  fclose(f);
  return out;
}
static int shown_frames;
static int count_shown(void* ctx, AV1Parser* p, AV1ParseResult kind) {
  (void)ctx;
  if (kind == AV1_PARSE_SHOW_EXISTING || p->fh.show_frame) shown_frames++;
  av1_reference_update(p, 0);
  return 0;
}
// tu with an HDR10+ OBU (payload last byte `tag`, trailing bits) put after its
// temporal delimiter; returns the new length.
static size_t with_hdr10plus(uint8_t* out, const uint8_t* tu, size_t n,
                             uint8_t tag) {
  const uint8_t obu[] = {4,    0xB5, 0x00, 0x3C, 0x00, 0x01, 0x04,
                         0x01, 0x40, 0x00, 0x01, tag,  0x80};
  size_t td = n >= 2 && tu[0] == 0x12 && tu[1] == 0 ? 2 : 0;
  memcpy(out, tu, td);
  size_t len = obu_append(out, td, 5, obu, sizeof(obu));
  memcpy(out + len, tu + td, n - td);
  return len + n - td;
}
static bool hdr10plus_is(const AV1Parser* p, int tag) {
  uint8_t b[64];
  size_t len = 0;
  bool has = av1_hdr_hdr10plus(&p->hdr, b, sizeof(b), &len);
  if (tag < 0) return !has;
  return has && len == 11 && b[0] == 0xB5 && b[10] == tag;
}
static void test_av1_hdr10plus_frames(const char* path) {
  size_t sizes[2];
  int n = 0;
  uint8_t* d = path ? ivf_frames(path, sizes, 2, &n) : NULL;
  if (!d || n < 2) {
    expect("AV1 HDR10+ across frames: the stream reads", false);
    free(d);
    return;
  }
  const uint8_t* tu0 = d;
  const uint8_t* tu1 = d + sizes[0];
  uint8_t buf[4096];
  if (sizes[0] + 32 > sizeof(buf) || sizes[1] + 32 > sizeof(buf)) {
    expect("AV1 HDR10+ across frames: the stream is small", false);
    free(d);
    return;
  }
  AV1Parser p;
  av1_parser_init(&p);
  shown_frames = 0;
  size_t len = with_hdr10plus(buf, tu0, sizes[0], 0x11);
  expect("AV1: a shown frame with HDR10+ has it",
         !av1_parse_temporal_unit(&p, buf, len, count_shown, NULL) &&
             shown_frames == 1 && hdr10plus_is(&p, 0x11));
  shown_frames = 0;
  expect("AV1: the next temporal unit, without HDR10+, has none",
         !av1_parse_temporal_unit(&p, tu1, sizes[1], count_shown, NULL) &&
             shown_frames == 1 && hdr10plus_is(&p, -1));
  av1_parser_free(&p);

  // A caller that splits a temporal unit (the metadata and a hidden frame in
  // one sample, the shown frame in the next, as FFmpeg sends them): the
  // payload waits for the frame that is shown.
  av1_parser_init(&p);
  shown_frames = 0;
  av1_parse_temporal_unit(&p, tu0, sizes[0], count_shown, NULL);
  uint8_t td[] = {0x12, 0};
  len = with_hdr10plus(buf, td, sizeof(td), 0x22);
  shown_frames = 0;
  bool alone = !av1_parse_temporal_unit(&p, buf, len, count_shown, NULL) &&
               shown_frames == 0 && hdr10plus_is(&p, 0x22);
  bool kept =
      !av1_parse_temporal_unit(&p, tu1 + 2, sizes[1] - 2, count_shown, NULL) &&
      shown_frames == 1 && hdr10plus_is(&p, 0x22);
  bool gone = !av1_parse_temporal_unit(&p, td, sizeof(td), count_shown, NULL) &&
              hdr10plus_is(&p, -1);
  expect(
      "AV1: HDR10+ in a sample with no shown frame waits for the next shown "
      "frame, then goes",
      alone && kept && gone);
  av1_parser_free(&p);
  free(d);
}

// A VP9 profile 2 key frame, 64x64, 10 bits, color_space BT.2020.
typedef struct {
  uint8_t d[64];
  size_t pos;
} BW;
static void put(BW* w, uint32_t v, int n) {
  for (int i = n - 1; i >= 0; i--, w->pos++)
    if (v >> i & 1) w->d[w->pos >> 3] |= (uint8_t)(0x80 >> (w->pos & 7));
}
static size_t vp9_key_frame(uint8_t* out, int color_space, int range) {
  BW w = {{0}, 0};
  put(&w, 2, 2);          // frame_marker
  put(&w, 0, 1);          // profile_low_bit
  put(&w, 1, 1);          // profile_high_bit: profile 2
  put(&w, 0, 1);          // show_existing_frame
  put(&w, 0, 1);          // key frame
  put(&w, 1, 1);          // show_frame
  put(&w, 0, 1);          // error_resilient_mode
  put(&w, 0x498342, 24);  // sync code
  put(&w, 0, 1);          // ten_or_twelve_bit: 10
  put(&w, (uint32_t)color_space, 3);
  put(&w, (uint32_t)range, 1);
  put(&w, 63, 16);  // frame_width_minus_1
  put(&w, 63, 16);  // frame_height_minus_1
  put(&w, 0, 1);    // no render size
  put(&w, 1, 1);    // refresh_frame_context
  put(&w, 1, 1);    // frame_parallel_decoding_mode
  put(&w, 0, 2);    // frame_context_idx
  put(&w, 10, 6);   // filter_level
  put(&w, 0, 3);    // sharpness
  put(&w, 0, 1);    // loop_filter_delta_enabled
  put(&w, 60, 8);   // base_q_idx
  put(&w, 0, 3);    // no delta_q
  put(&w, 0, 1);    // segmentation_enabled
  put(&w, 0, 1);    // log2_tile_rows 0 (64 wide: no tile column bits)
  put(&w, 1, 16);   // header_size_in_bytes
  size_t n = (w.pos + 7) >> 3;
  memcpy(out, w.d, n);
  out[n] = 0;      // compressed header
  out[n + 1] = 0;  // tile data
  return n + 2;
}

static void test_vp9(void) {
  VP9Parser p;
  vp9_parser_init(&p);
  expect("VP9: no colour config read yet",
         p.color_space == -1 && p.color_range == -1);
  uint8_t f[64];
  size_t n = vp9_key_frame(f, 5, 0);
  int r = vp9_parse_frame_header(&p, f, n);
  if (r) printf("  (%s)\n", p.err);
  expect("VP9: a profile 2 BT.2020 key frame header parses, 10 bits",
         !r && p.fh.bit_depth == 10 && p.fh.profile == 2);
  expect("VP9: color_space BT.2020, video range",
         p.color_space == 5 && p.color_range == 0);
  n = vp9_key_frame(f, 2, 1);
  expect("VP9: a header cut after its colour config is refused",
         vp9_parse_frame_header(&p, f, 12) != 0);
  expect("VP9: ... and keeps the earlier colour",
         p.color_space == 5 && p.color_range == 0);
  VcnColor c;
  vcn_color_from_vp9(5, &c);
  expect("VP9: BT.2020 names primaries and matrix 9, no transfer",
         c.primaries == 9 && c.matrix == 9 && c.transfer == -1 && !c.has_mdcv &&
             !c.has_cll);
  vcn_color_from_vp9(1, &c);
  expect("VP9: BT.601 names the matrix only",
         c.matrix == 6 && c.primaries == -1 && c.transfer == -1);
  vcn_color_from_vp9(7, &c);
  expect("VP9: RGB and unknown name nothing",
         c.matrix == -1 && c.primaries == -1);
  const uint8_t v1[12] = {1, 0, 0, 0, 2, 51, 0xa0, 9, 16, 9, 0, 0};
  vcn_color_from_vpcC(v1, sizeof(v1), &c);
  expect("vpcC version 1 gives its code points",
         c.primaries == 9 && c.transfer == 16 && c.matrix == 9);
  const uint8_t v0[12] = {0, 0, 0, 0, 2, 51, 0xa0, 9, 16, 9, 0, 0};
  vcn_color_from_vpcC(v0, sizeof(v0), &c);
  VcnColor e;
  vcn_color_from_vpcC(v1, 9, &e);  // too short for the matrix
  expect("vpcC version 0 or cut short gives nothing",
         c.primaries == -1 && c.transfer == -1 && c.matrix == -1 &&
             e.primaries == -1);
}

static void test_attach(void) {
  CFMutableDictionaryRef ext =
      CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
                                &kCFTypeDictionaryValueCallBacks);
  CFDictionarySetValue(ext, kCMFormatDescriptionExtension_ColorPrimaries,
                       kCMFormatDescriptionColorPrimaries_ITU_R_2020);
  CFDictionarySetValue(ext, kCMFormatDescriptionExtension_TransferFunction,
                       kCMFormatDescriptionTransferFunction_ITU_R_2100_HLG);
  CFDictionarySetValue(ext, kCMFormatDescriptionExtension_YCbCrMatrix,
                       CFSTR("not a matrix CoreVideo knows"));
  CFDataRef md = CFDataCreate(NULL, kMdcv, 24);
  CFDataRef shortCll = CFDataCreate(NULL, kMdcv, 3);
  CFDictionarySetValue(
      ext, kCMFormatDescriptionExtension_MasteringDisplayColorVolume, md);
  CFDictionarySetValue(ext, kCMFormatDescriptionExtension_ContentLightLevelInfo,
                       shortCll);
  CMVideoFormatDescriptionRef fmt = NULL;
  CMVideoFormatDescriptionCreate(NULL, kCMVideoCodecType_AV1, 64, 64, ext,
                                 &fmt);
  VcnColor c;
  vt_color_from_format(fmt, &c);
  expect("format: primaries 9, transfer 18 (HLG), an unknown matrix is none",
         c.primaries == 9 && c.transfer == 18 && !vt_matrix_name(c.matrix));
  expect(
      "format: a 24-byte mastering display is taken, a 3-byte light "
      "level is not",
      c.has_mdcv && !memcmp(c.mdcv, kMdcv, 24) && !c.has_cll);

  CVPixelBufferRef pb = NULL;
  CVPixelBufferCreate(NULL, 16, 16,
                      kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange, NULL,
                      &pb);
  c.matrix = 9;
  c.has_cll = true;
  memcpy(c.cll, "\x03\xe8\x01\x90", 4);
  c.has_ambient = true;
  memcpy(c.ambient, "\x00\x04\xc4\xb4\x3d\x13\x40\x42", 8);
  c.has_hdr10plus = true;
  static const uint8_t kHpBytes[] = {0xB5, 0x00, 0x3C, 0x00, 0x01, 0x04, 0x01, 0x40};
  memcpy(c.hdr10plus, kHpBytes, sizeof(kHpBytes));
  c.hdr10plus_len = sizeof(kHpBytes);
  vt_color_attach(pb, &c);
  CFTypeRef amv = CVBufferCopyAttachment(pb, kVCNColorKey_AmbientViewingEnvironment, NULL);
  // CoreVideo's key, read back through the string it holds.
  CFTypeRef h10p = CVBufferCopyAttachment(pb, CFSTR("HDR10PlusData"), NULL);
  CFTypeRef old = CVBufferCopyAttachment(pb, CFSTR("HDR10PlusMetadata"), NULL);
  expect(
      "attach: ambient viewing environment, and HDR10+ as CoreVideo's "
      "HDR10PlusData with its bytes",
      vt_hdr10plus_key() &&
          CFEqual(vt_hdr10plus_key(), CFSTR("HDR10PlusData")) && amv &&
          CFDataGetLength((CFDataRef)amv) == 8 && h10p &&
          CFGetTypeID(h10p) == CFDataGetTypeID() &&
          CFDataGetLength((CFDataRef)h10p) == (CFIndex)sizeof(kHpBytes) &&
          !memcmp(CFDataGetBytePtr((CFDataRef)h10p), kHpBytes,
                  sizeof(kHpBytes)) &&
          !old);
  if (amv) CFRelease(amv);
  if (h10p) CFRelease(h10p);
  if (old) CFRelease(old);
  // The same buffer for a picture with no HDR10+: it is taken off.
  VcnColor noHp = c;
  noHp.has_hdr10plus = false;
  noHp.hdr10plus_len = 0;
  vt_color_attach(pb, &noHp);
  h10p = CVBufferCopyAttachment(pb, CFSTR("HDR10PlusData"), NULL);
  amv =
      CVBufferCopyAttachment(pb, kVCNColorKey_AmbientViewingEnvironment, NULL);
  expect("attach: a picture without HDR10+ loses the earlier one's",
         !h10p && amv);
  if (h10p) CFRelease(h10p);
  if (amv) CFRelease(amv);
  vt_color_attach(pb, &c);
  CFTypeRef p = CVBufferCopyAttachment(pb, kCVImageBufferColorPrimariesKey,
                                       NULL),
            t = CVBufferCopyAttachment(pb, kCVImageBufferTransferFunctionKey,
                                       NULL),
            mx = CVBufferCopyAttachment(pb, kCVImageBufferYCbCrMatrixKey, NULL),
            mm = CVBufferCopyAttachment(
                pb, kCVImageBufferMasteringDisplayColorVolumeKey, NULL),
            cl = CVBufferCopyAttachment(
                pb, kCVImageBufferContentLightLevelInfoKey, NULL);
  expect("attach: BT.2020, HLG, BT.2020 on the pixel buffer",
         same(p, kCVImageBufferColorPrimaries_ITU_R_2020) &&
             same(t, kCVImageBufferTransferFunction_ITU_R_2100_HLG) &&
             same(mx, kCVImageBufferYCbCrMatrix_ITU_R_2020));
  expect("attach: the 24 and 4 bytes as given",
         same(mm, md) && cl && CFDataGetLength(cl) == 4);
  CFDictionaryRef prop =
      CVBufferCopyAttachments(pb, kCVAttachmentMode_ShouldPropagate);
  expect("attach: they propagate",
         prop && CFDictionaryGetValue(prop, kCVImageBufferColorPrimariesKey) &&
             CFDictionaryGetValue(
                 prop, kCVImageBufferMasteringDisplayColorVolumeKey));
  if (prop) CFRelease(prop);
  for (CFTypeRef *v = (CFTypeRef[]){p, t, mx, mm, cl}, *end = v + 5; v < end;
       v++)
    if (*v) CFRelease(*v);
  VcnColor none;
  vcn_color_clear(&none);
  vt_color_attach(pb, &none);
  prop = CVBufferCopyAttachments(pb, kCVAttachmentMode_ShouldPropagate);
  expect("attach: nothing given takes every colour attachment off",
         !prop ||
             (!CFDictionaryGetValue(prop, kCVImageBufferColorPrimariesKey) &&
              !CFDictionaryGetValue(prop, kCVImageBufferTransferFunctionKey) &&
              !CFDictionaryGetValue(prop, kCVImageBufferYCbCrMatrixKey) &&
              !CFDictionaryGetValue(
                  prop, kCVImageBufferMasteringDisplayColorVolumeKey) &&
              !CFDictionaryGetValue(prop,
                                    kCVImageBufferContentLightLevelInfoKey) &&
              !CFDictionaryGetValue(prop,
                                    kVCNColorKey_AmbientViewingEnvironment) &&
              !CFDictionaryGetValue(prop, CFSTR("HDR10PlusData"))));
  if (prop) CFRelease(prop);
  CVPixelBufferRelease(pb);
  CFRelease(fmt);
  CFRelease(md);
  CFRelease(shortCll);
  CFRelease(ext);
}

typedef struct {
  uint8_t* out;
  size_t cap;
  size_t bitPos;
} BitW;
static void bw_put(BitW* w, uint32_t v, int n) {
  for (int i = n - 1; i >= 0; i--) {
    size_t bi = w->bitPos >> 3;
    if (bi < w->cap) {
      if ((w->bitPos & 7) == 0) w->out[bi] = 0;
      if ((v >> i) & 1u) w->out[bi] |= (uint8_t)(1u << (7 - (w->bitPos & 7)));
    }
    w->bitPos++;
  }
}

static size_t build_dvrpu_obu(uint8_t* dst, size_t cap, const uint8_t* rpu,
                              size_t rpuLen) {
  uint8_t payload[2048];
  memset(payload, 0, sizeof(payload));
  payload[0] = 4;     // METADATA_TYPE_ITUT_T35
  payload[1] = 0xB5;  // country_code = USA
  BitW w = {payload + 2, sizeof(payload) - 2, 0};
  bw_put(&w, 0x003Bu, 16);       // terminal_provider_code = Dolby
  bw_put(&w, 0x00000800u, 32);   // provider_oriented_code
  bw_put(&w, 0u, 2);             // emdf_version = 0
  bw_put(&w, 6u, 3);             // key_id = 6
  bw_put(&w, 31u, 5);            // payload_id = 31 (ext)
  bw_put(&w, 6u, 5);             // ext1 = 6
  bw_put(&w, 1u, 1);             // more = 1
  bw_put(&w, 1u, 5);             // ext2 = 1
  bw_put(&w, 0u, 1);             // more = 0
  bw_put(&w, 0u, 4);             // smploffste/duratione/groupide/codecdatae
  bw_put(&w, 1u, 1);             // discard_unknown_payload = 1
  if (rpuLen < 256) {
    bw_put(&w, (uint32_t)rpuLen, 8);
    bw_put(&w, 0u, 1);
  } else {
    uint32_t hi = (uint32_t)((rpuLen - 256) >> 8);
    uint32_t lo = (uint32_t)((rpuLen - 256) & 0xFFu);
    bw_put(&w, hi, 8);
    bw_put(&w, 1u, 1);
    bw_put(&w, lo, 8);
    bw_put(&w, 0u, 1);
  }
  for (size_t i = 0; i < rpuLen; i++) bw_put(&w, rpu[i], 8);
  bw_put(&w, 0u, 5);  // end payload_id = 0
  bw_put(&w, 1u, 2);  // protection_length_primary = 1
  bw_put(&w, 0u, 2);  // protection_length_secondary = 0
  bw_put(&w, 0u, 8);  // protection_bits_primary = 0
  bw_put(&w, 1u, 1);  // OBU trailing one bit
  while (w.bitPos & 7) bw_put(&w, 0u, 1);
  size_t plen = 2 + (w.bitPos >> 3);
  if (plen + 8 > cap) return 0;
  // Build OBU_METADATA (type 5) with LEB128 size (handles >=128 bytes).
  size_t o = 0;
  dst[o++] = (5u << 3) | 2u;
  size_t rem = plen;
  do {
    uint8_t b = (uint8_t)(rem & 0x7Fu);
    rem >>= 7;
    if (rem) b |= 0x80u;
    dst[o++] = b;
  } while (rem);
  memcpy(dst + o, payload, plen);
  return o + plen;
}

static void test_av1_coremedia_parity_and_geometry(void) {
  typedef OSStatus (*CopyHpFn)(const uint8_t*, size_t, CFDataRef*);
  typedef OSStatus (*CopyDvFn)(const uint8_t*, size_t, size_t*, CFDataRef*);
  CopyHpFn cmCopyHp = (CopyHpFn)dlsym(
      RTLD_DEFAULT, "FigAV1Bridge_CopyITU_T_T35MetadataHDR10PlusMetadata");
  CopyDvFn cmCopyDv = (CopyDvFn)dlsym(
      RTLD_DEFAULT,
      "FigAV1Bridge_CopyITU_T_T35MetadataDolbyVisionRPURawByteSequence");

  // 1. HDR10+ >256 bytes (300 bytes) + strict header validation + live
  //    CoreMedia byte-for-byte parity.
  uint8_t hpBig[300];
  hpBig[0] = 0xB5;
  hpBig[1] = 0x00;
  hpBig[2] = 0x3C;
  hpBig[3] = 0x00;
  hpBig[4] = 0x01;
  hpBig[5] = 0x04;
  hpBig[6] = 0x01;
  hpBig[7] = 0x40;
  for (size_t i = 8; i < sizeof(hpBig); i++) hpBig[i] = (uint8_t)(i * 7u + 3u);
  uint8_t hpObu[512], hpObuRaw[512];
  size_t hpObuLen = 0, hpObuRawLen = 0;
  {
    uint8_t pld[304];
    pld[0] = 4;
    memcpy(pld + 1, hpBig, sizeof(hpBig));
    pld[1 + sizeof(hpBig)] = 0x80;
    size_t plen = 2 + sizeof(hpBig);
    hpObu[hpObuLen++] = (5u << 3) | 2u;
    hpObu[hpObuLen++] = (uint8_t)((plen & 0x7Fu) | 0x80u);
    hpObu[hpObuLen++] = (uint8_t)(plen >> 7);
    memcpy(hpObu + hpObuLen, pld, plen);
    hpObuLen += plen;

    size_t plenRaw = 1 + sizeof(hpBig);
    hpObuRaw[hpObuRawLen++] = (5u << 3) | 2u;
    hpObuRaw[hpObuRawLen++] = (uint8_t)((plenRaw & 0x7Fu) | 0x80u);
    hpObuRaw[hpObuRawLen++] = (uint8_t)(plenRaw >> 7);
    memcpy(hpObuRaw + hpObuRawLen, pld, plenRaw);
    hpObuRawLen += plenRaw;
  }
  AV1Parser p;
  av1_parser_init(&p);
  uint8_t hpOut[512] = {0};
  size_t hpOutLen = 0;
  bool parsedBig =
      !av1_parse_temporal_unit(&p, hpObu, hpObuLen, no_frames, NULL) &&
      av1_hdr_hdr10plus(&p.hdr, hpOut, sizeof(hpOut), &hpOutLen) &&
      hpOutLen == sizeof(hpBig) && !memcmp(hpOut, hpBig, sizeof(hpBig));
  if (cmCopyHp) {
    CFDataRef cmData = NULL;
    OSStatus sr = cmCopyHp(hpObuRaw, hpObuRawLen, &cmData);
    parsedBig = parsedBig && sr == noErr && cmData &&
                CFDataGetLength(cmData) == (CFIndex)hpOutLen &&
                !memcmp(CFDataGetBytePtr(cmData), hpOut, hpOutLen);
    if (cmData) CFRelease(cmData);
  }
  expect("AV1: 300-byte HDR10+ OBU matches CoreMedia byte-for-byte", parsedBig);
  av1_parser_free(&p);

  // Invalid HDR10+ header (wrong app_ver / wrong num_windows / too short):
  // refused cleanly.
  static const uint8_t kBadHp[3][9] = {
      {0xB5, 0x00, 0x3C, 0x00, 0x01, 0x04, 0x02, 0x40, 0x00},  // app_ver=2
      {0xB5, 0x00, 0x3C, 0x00, 0x01, 0x04, 0x01, 0x80, 0x00},  // num_win=2
      {0xB5, 0x00, 0x3C, 0x00, 0x01, 0x04, 0x01, 0x40, 0x00},  // len=8 below
  };
  bool badRejected = true;
  for (int i = 0; i < 3; i++) {
    av1_parser_init(&p);
    uint8_t obu[32] = {4}, tu[64];
    size_t sz = (i == 2) ? 8 : 9;
    memcpy(obu + 1, kBadHp[i], sz);
    obu[1 + sz] = 0x80;
    size_t tn = obu_append(tu, 0, 5, obu, 2 + sz);
    av1_parse_temporal_unit(&p, tu, tn, no_frames, NULL);
    if (av1_hdr_hdr10plus(&p.hdr, hpOut, sizeof(hpOut), &hpOutLen))
      badRejected = false;
    av1_parser_free(&p);
  }
  expect("AV1: malformed HDR10+ header (app_ver/num_windows/short) is refused",
         badRejected);

  // 2. Dolby Vision RPU (Profile 10) EMDF: short with EPB patterns + 300-byte
  //    (2-chunk variable_bits(8)), compared byte-for-byte with CoreMedia.
  static const uint8_t kRpuShort[] = {
      0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00,
      0x00, 0x02, 0x00, 0x00, 0x03, 0x00, 0x00, 0x04,
      0xAA, 0x55};
  uint8_t rpuLong[300];
  for (size_t i = 0; i < sizeof(rpuLong); i++)
    rpuLong[i] = (i % 19 == 0 || i % 19 == 1) ? 0x00 : (uint8_t)(i & 0xFFu);
  const uint8_t* rpus[2] = {kRpuShort, rpuLong};
  const size_t rpuLens[2] = {sizeof(kRpuShort), sizeof(rpuLong)};
  for (int i = 0; i < 2; i++) {
    uint8_t dvObu[1024];
    size_t dvObuLen = build_dvrpu_obu(dvObu, sizeof(dvObu), rpus[i], rpuLens[i]);
    av1_parser_init(&p);
    uint8_t dvOut[AV1_MAX_DVRPU_BYTES] = {0};
    size_t dvOutLen = 0;
    bool ok = dvObuLen > 0 &&
              !av1_parse_temporal_unit(&p, dvObu, dvObuLen, no_frames, NULL) &&
              av1_hdr_dvrpu(&p.hdr, dvOut, sizeof(dvOut), &dvOutLen) &&
              dvOutLen > rpuLens[i] && dvOut[0] == 0x19;
    if (cmCopyDv) {
      size_t cmLen = 0;
      CFDataRef cmData = NULL;
      OSStatus sr = cmCopyDv(dvObu, dvObuLen, &cmLen, &cmData);
      ok = ok && sr == noErr && cmData && cmLen == dvOutLen &&
           CFDataGetLength(cmData) == (CFIndex)dvOutLen &&
           !memcmp(CFDataGetBytePtr(cmData), dvOut, dvOutLen);
      if (cmData) CFRelease(cmData);
    }
    expect(i == 0
               ? "AV1: Dolby Vision RPU (EPB edge cases) matches CoreMedia "
                 "byte-for-byte"
               : "AV1: 300-byte Dolby Vision RPU (varbits8) matches CoreMedia "
                 "byte-for-byte",
           ok);
    av1_parser_free(&p);
  }

  // 3. Dolby Vision RPU + CleanAperture + PixelAspectRatio CVPixelBuffer
  //    attachment & pool-reuse clearing.
  CVPixelBufferRef pb = NULL;
  assert(CVPixelBufferCreate(NULL, 64, 48,
                             kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                             NULL, &pb) == kCVReturnSuccess);
  VcnColor c;
  vcn_color_clear(&c);
  static const uint8_t kDvSample[] = {0x19, 0x01, 0x00, 0x00, 0x03, 0x00};
  c.has_dvrpu = true;
  memcpy(c.dvrpu, kDvSample, sizeof(kDvSample));
  c.dvrpu_len = sizeof(kDvSample);
  vt_color_attach(pb, &c);
  CFTypeRef dvAtt =
      CVBufferCopyAttachment(pb, CFSTR("DolbyVisionRPUData"), NULL);
  expect("attach: DolbyVisionRPUData attached with exact bytes",
         vt_dvrpu_key() &&
             CFEqual(vt_dvrpu_key(), CFSTR("DolbyVisionRPUData")) && dvAtt &&
             CFGetTypeID(dvAtt) == CFDataGetTypeID() &&
             CFDataGetLength((CFDataRef)dvAtt) == (CFIndex)sizeof(kDvSample) &&
             !memcmp(CFDataGetBytePtr((CFDataRef)dvAtt), kDvSample,
                     sizeof(kDvSample)));
  if (dvAtt) CFRelease(dvAtt);
  c.has_dvrpu = false;
  c.dvrpu_len = 0;
  vt_color_attach(pb, &c);
  dvAtt = CVBufferCopyAttachment(pb, CFSTR("DolbyVisionRPUData"), NULL);
  expect("attach: DolbyVisionRPUData removed on pool reuse", !dvAtt);
  if (dvAtt) CFRelease(dvAtt);

  VcnGeometry g = {.frameW = 48, .frameH = 36, .renderW = 64, .renderH = 36};
  vt_geometry_attach(pb, &g);
  CFDictionaryRef ca = (CFDictionaryRef)CVBufferCopyAttachment(
      pb, kCVImageBufferCleanApertureKey, NULL);
  CFDictionaryRef par = (CFDictionaryRef)CVBufferCopyAttachment(
      pb, kCVImageBufferPixelAspectRatioKey, NULL);
  int32_t caW = 0, caH = 0, parH = 0, parV = 0;
  if (ca) {
    CFNumberGetValue(
        CFDictionaryGetValue(ca, kCVImageBufferCleanApertureWidthKey),
        kCFNumberSInt32Type, &caW);
    CFNumberGetValue(
        CFDictionaryGetValue(ca, kCVImageBufferCleanApertureHeightKey),
        kCFNumberSInt32Type, &caH);
  }
  if (par) {
    CFNumberGetValue(
        CFDictionaryGetValue(
            par, kCVImageBufferPixelAspectRatioHorizontalSpacingKey),
        kCFNumberSInt32Type, &parH);
    CFNumberGetValue(
        CFDictionaryGetValue(
            par, kCVImageBufferPixelAspectRatioVerticalSpacingKey),
        kCFNumberSInt32Type, &parV);
  }
  expect("attach: CleanAperture 48x36 and reduced PAR 4:3",
         ca && par && caW == 48 && caH == 36 && parH == 4 && parV == 3);
  if (ca) CFRelease(ca);
  if (par) CFRelease(par);

  VcnGeometry sq = {.frameW = 64, .frameH = 48, .renderW = 64, .renderH = 48};
  vt_geometry_attach(pb, &sq);
  ca = (CFDictionaryRef)CVBufferCopyAttachment(
      pb, kCVImageBufferCleanApertureKey, NULL);
  par = (CFDictionaryRef)CVBufferCopyAttachment(
      pb, kCVImageBufferPixelAspectRatioKey, NULL);
  expect("attach: full square-pixel frame clears CleanAperture and PAR",
         !ca && !par);
  if (ca) CFRelease(ca);
  if (par) CFRelease(par);
  CVPixelBufferRelease(pb);
}

int main(int argc, char** argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  test_names();
  test_av1();
  test_av1_hdr10plus_frames(argc > 1 ? argv[1] : NULL);
  test_vp9();
  test_attach();
  test_av1_coremedia_parity_and_geometry();
  printf("%s\n", failures ? "FAIL" : "PASS colortest");
  return failures ? 1 : 0;
}
