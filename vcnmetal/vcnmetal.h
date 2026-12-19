// Cleanroom Metal compute post-processing & zero-copy IOSurface bridge for
// AMD VCN decoders on macOS x86_64.
//
// Capabilities:
//  - Zero-copy IOSurface NV12 / P010 -> BGRA color-matrix conversion
//    (BT.601 / BT.709 / BT.2020, studio & full range)
//  - Zero-copy plane stride unpadding (e.g. portrait AV1 widened pitch into
//    arbitrary client-aligned NV12 / P010 CVPixelBuffers)
//  - A luma noise effect: hash noise scaled by a piecewise-linear table, with
//    range clipping. It is NOT AV1 film grain synthesis (no Gaussian
//    sequence, no auto-regressive filter, no 32x32 blocks, no chroma grain)
//    and must not be used to render an AV1 stream's grain: the decoders hand
//    the grain parameters to the VCN, which applies them.
//  - Automatic CPU fallback when CVPixelBuffer is not IOSurface-backed or
//    no Metal device is available (e.g. headless CI / unit tests)

#ifndef VCNMETAL_VCNMETAL_H_
#define VCNMETAL_VCNMETAL_H_

#include <CoreVideo/CoreVideo.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  VCNMETAL_OK = 0,
  VCNMETAL_ERR_INVALID_ARG = -1,
  VCNMETAL_ERR_UNSUPPORTED = -2,
  VCNMETAL_ERR_METAL = -3,
  VCNMETAL_ERR_OOM = -4,
} VcnMetalStatus;

typedef enum {
  VCNMETAL_MATRIX_BT709 = 1,
  VCNMETAL_MATRIX_BT601 = 6,
  VCNMETAL_MATRIX_BT2020 = 9,
} VcnMetalMatrix;

typedef struct {
  uint16_t grainSeed;
  uint8_t numYPoints;
  uint8_t pointYValue[14];
  uint8_t pointYScaling[14];
  uint8_t scalingShift;  // 8..11 (grain_scaling_minus_8 + 8)
  bool clipToRestrictedRange;
} VcnMetalNoiseParams;

typedef struct VcnMetalContext VcnMetalContext;

VcnMetalStatus vcnmetal_create(bool preferMetal, VcnMetalContext** outCtx);
void vcnmetal_destroy(VcnMetalContext* ctx);

bool vcnmetal_is_metal_active(const VcnMetalContext* ctx);
const char* vcnmetal_device_name(const VcnMetalContext* ctx);

// Converts 8-bit NV12 ('420v'/'420f') or 10-bit P010 ('x420'/'xf20') to
// 32-bit BGRA ('BGRA'), using Metal zero-copy IOSurface textures when both
// buffers are IOSurface-backed and Metal is active, else CPU fallback.
VcnMetalStatus vcnmetal_convert_to_bgra(VcnMetalContext* ctx,
                                        CVPixelBufferRef srcPb,
                                        CVPixelBufferRef dstPb,
                                        VcnMetalMatrix matrix, bool fullRange);

// Copies/unpads bi-planar NV12 or P010 between arbitrary row pitches (e.g.
// VCN portrait widened pitch >= alignedHeight -> tight client pool pitch).
VcnMetalStatus vcnmetal_unpad_biplanar(VcnMetalContext* ctx,
                                       CVPixelBufferRef srcPb,
                                       CVPixelBufferRef dstPb);

// Adds the luma hash noise above to an 8-bit NV12 frame (not AV1 film grain).
VcnMetalStatus vcnmetal_apply_hash_noise_nv12(VcnMetalContext* ctx,
                                              CVPixelBufferRef srcPb,
                                              CVPixelBufferRef dstPb,
                                              const VcnMetalNoiseParams* fg);

#ifdef __cplusplus
}
#endif

#endif  // VCNMETAL_VCNMETAL_H_
