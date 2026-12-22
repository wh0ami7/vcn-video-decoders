// Unit tests for vcnhdrgen: PQ luminance accuracy, Metal/CPU histogram,
// ST 2094-40 packing, and round-trip verification against vcnav1/av1parse.c.

#include "vcnhdrgen.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../vcnav1/av1parse.h"

static size_t append_t35_obu(uint8_t* out, const uint8_t* t35, size_t len) {
  // OBU_METADATA (type 5) with has_size_field=1 -> header 0x2A, leb128 size,
  // leb128 metadata_type=4 (ITUT_T35), then payload.
  size_t payloadSz = 1 + len;
  assert(payloadSz < 128);
  out[0] = (5u << 3) | 2u;
  out[1] = (uint8_t)payloadSz;
  out[2] = 4u;  // METADATA_TYPE_ITUT_T35
  memcpy(out + 3, t35, len);
  return 3 + len;
}

static int no_frames(void* ctx, AV1Parser* p, AV1ParseResult k) {
  (void)ctx; (void)p; (void)k;
  return -1;
}

int main(void) {
  VcnHdrGen* gen = NULL;
  assert(vcnhdrgen_create(true, &gen) == VCNHDRGEN_OK && gen != NULL);
  printf("vcnhdrgen metal=%s\n", vcnhdrgen_is_metal_active(gen) ? "yes" : "no");

  // Create a 10-bit P010 PQ frame: half dark (~100 nits), half bright (~1000 nits).
  // PQ signal for ~100 nits is ~0.5081, for ~1000 nits is ~0.7518.
  CVPixelBufferRef pb = NULL;
  assert(CVPixelBufferCreate(NULL, 64, 64,
                             kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange,
                             NULL, &pb) == kCVReturnSuccess);
  CVPixelBufferLockBaseAddress(pb, 0);
  uint8_t* yb = (uint8_t*)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
  size_t yp = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
  uint16_t y100 = (uint16_t)((16.0f + 0.5081f * 219.0f) / 255.0f * 65535.0f);
  uint16_t y1000 = (uint16_t)((16.0f + 0.7518f * 219.0f) / 255.0f * 65535.0f);
  for (size_t r = 0; r < 64; r++) {
    uint16_t* row = (uint16_t*)(yb + r * yp);
    for (size_t c = 0; c < 64; c++) row[c] = (r < 32) ? y100 : y1000;
  }
  uint8_t* uvb = (uint8_t*)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
  size_t uvp = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
  for (size_t r = 0; r < 32; r++) {
    uint16_t* row = (uint16_t*)(uvb + r * uvp);
    for (size_t c = 0; c < 64; c++) row[c] = (uint16_t)(128u << 8);
  }
  CVPixelBufferUnlockBaseAddress(pb, 0);

  VcnHdr10PlusAnalysis a;
  assert(vcnhdrgen_attach_metadata(gen, pb, 400.0f, &a) == VCNHDRGEN_OK);
  printf("HDR10+ analysis: avg=%.1f nits, p50=%.1f, p99=%.1f, peak=%.1f\n",
         a.avgMaxRgbNits, a.percentilesNits[4], a.percentilesNits[8],
         a.maxSclNits[0]);
  assert(a.maxSclNits[0] > 900.0f && a.maxSclNits[0] < 1100.0f);
  assert(a.avgMaxRgbNits > 450.0f && a.avgMaxRgbNits < 650.0f);
  assert(a.percentilesNits[0] > 80.0f && a.percentilesNits[0] < 120.0f);
  assert(a.percentilesNits[8] > 900.0f && a.percentilesNits[8] < 1100.0f);

  // Verify CVBuffer attachment round-trips cleanly through vcnav1/av1parse.c!
  CFDataRef attached = (CFDataRef)CVBufferCopyAttachment(
      pb, CFSTR("HDR10PlusMetadata"), NULL);
  assert(attached != NULL);
  CFIndex len = CFDataGetLength(attached);
  assert(len >= 40 && len <= 128);

  uint8_t obu[256];
  size_t obuLen = append_t35_obu(obu, CFDataGetBytePtr(attached), (size_t)len);
  AV1Parser p;
  av1_parser_init(&p);
  assert(av1_parse_temporal_unit(&p, obu, obuLen, no_frames, NULL) == 0);
  uint8_t parsed[256];
  size_t parsedLen = 0;
  assert(av1_hdr_hdr10plus(&p.hdr, parsed, sizeof(parsed), &parsedLen));
  assert(parsedLen == (size_t)len);
  assert(memcmp(parsed, CFDataGetBytePtr(attached), parsedLen) == 0);
  av1_parser_free(&p);
  CFRelease(attached);
  CVPixelBufferRelease(pb);
  vcnhdrgen_destroy(gen);
  printf("PASS vcnhdrgen_test\n");
  return 0;
}
