// Cleanroom Metal HDR10+ (SMPTE ST 2094-40) Per-Frame Dynamic Metadata
// Analyzer & ITU-T T.35 Payload Generator for macOS x86_64 AMD GPUs.
//
// Computes real per-frame SMPTE ST 2084 PQ maxRGB luminance histograms,
// 9-percentile luminance distributions, and Bezier tone-mapping curves from
// 10-bit BT.2020 P010 CVPixelBuffers, packing compliant ITU-T T.35 ST 2094-40
// payloads (country=0xB5, provider=0x003C, oriented=0x0001, app_id=0x04).

#ifndef VCNHDRGEN_VCNHDRGEN_H_
#define VCNHDRGEN_VCNHDRGEN_H_

#include <CoreVideo/CoreVideo.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  VCNHDRGEN_OK = 0,
  VCNHDRGEN_ERR_INVALID_ARG = -1,
  VCNHDRGEN_ERR_UNSUPPORTED = -2,
  VCNHDRGEN_ERR_BUFFER_SMALL = -3,
  VCNHDRGEN_ERR_OOM = -4,
} VcnHdrGenStatus;

typedef struct {
  float maxSclNits[3];       // R, G, B peak luminance (cd/m^2, 0..10000)
  float avgMaxRgbNits;       // mean max(R,G,B) luminance (cd/m^2)
  float percentilesNits[9];  // 1, 5, 10, 25, 50, 75, 90, 95, 99.98 %
  uint16_t kneePointX;       // 12-bit normalized [0..4095]
  uint16_t kneePointY;       // 12-bit normalized [0..4095]
  uint16_t bezierAnchors[9]; // 10-bit normalized [0..1023]
  float targetDisplayNits;   // e.g. 400.0 or 1000.0
} VcnHdr10PlusAnalysis;

typedef struct VcnHdrGen VcnHdrGen;

VcnHdrGenStatus vcnhdrgen_create(bool preferMetal, VcnHdrGen** outCtx);
void vcnhdrgen_destroy(VcnHdrGen* ctx);
bool vcnhdrgen_is_metal_active(const VcnHdrGen* ctx);

// Analyzes a 10-bit BT.2020 PQ P010 CVPixelBuffer ('x420'/'xf20').
VcnHdrGenStatus vcnhdrgen_analyze_p010(VcnHdrGen* ctx, CVPixelBufferRef pb,
                                       float targetDisplayNits,
                                       VcnHdr10PlusAnalysis* out);

// Packs a cleanroom ITU-T T.35 SMPTE ST 2094-40 payload (country 0xB5 +
// provider 0x003C + oriented 0x0001 + app_id 0x04 + app_ver 0x01 + bit-packed
// window/luminance/percentile/Bezier fields).
VcnHdrGenStatus vcnhdrgen_pack_st2094_40(const VcnHdr10PlusAnalysis* a,
                                         uint8_t* outBuf, size_t cap,
                                         size_t* outLen);

// One-shot helper: analyzes pb, packs ST 2094-40 payload, and attaches
// "HDR10PlusMetadata" (kCVAttachmentMode_ShouldPropagate) onto pb.
VcnHdrGenStatus vcnhdrgen_attach_metadata(VcnHdrGen* ctx, CVPixelBufferRef pb,
                                          float targetDisplayNits,
                                          VcnHdr10PlusAnalysis* outAnalysis);

#ifdef __cplusplus
}
#endif

#endif  // VCNHDRGEN_VCNHDRGEN_H_
