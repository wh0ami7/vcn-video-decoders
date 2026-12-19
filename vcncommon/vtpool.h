// Shared VideoToolbox pixel buffer pool compatibility check & standard
// decoder property dictionary helpers for VCN VideoToolbox plug-ins.
//
// VideoToolbox may hand a decoder its own CVPixelBufferPoolRef via
// VTDecoderSessionGetPixelBufferPool(). Reusing that pool avoids an extra
// surface pool when its geometry satisfies AMD VCN's hardware alignment
// invariants (256-byte row pitch, 64-row height, IOSurface backing, optional
// kIOSurfaceIsGlobal, and for portrait AV1: luma pitch >= aligned height).
// When the pool does not satisfy those invariants, the decoder safely falls
// back to its own internal pool.

#ifndef VCNCOMMON_VTPOOL_H_
#define VCNCOMMON_VTPOOL_H_

#include <CoreFoundation/CoreFoundation.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurface.h>
#include <VideoToolbox/VideoToolbox.h>
#include <stdbool.h>
#include <stdint.h>

#include "vtglobal.h"

typedef struct {
  uint32_t width;
  uint32_t height;
  bool tenBit;
  bool wantGlobal;
  // AMD VCN AV1 firmware requires luma pitch >= aligned surface height on
  // portrait streams.
  bool requirePortraitPitchGeHeight;
} VcnPoolSpec;

static inline uint32_t vcn_pool_align_up(uint32_t v, uint32_t a) {
  return (v + a - 1u) & ~(a - 1u);
}

static inline OSType vcn_pool_expected_pixel_format(bool tenBit) {
  return tenBit ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
                : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
}

// Returns true iff pb meets every AMD VCN hardware surface invariant required
// by spec.
static inline bool vcn_pool_buffer_compatible(CVPixelBufferRef pb,
                                              const VcnPoolSpec* spec) {
  if (!pb || !spec || spec->width == 0 || spec->height == 0) return false;
  if (CVPixelBufferGetPixelFormatType(pb) !=
      vcn_pool_expected_pixel_format(spec->tenBit)) {
    return false;
  }
  if (CVPixelBufferGetPlaneCount(pb) < 2) return false;
  size_t w = CVPixelBufferGetWidth(pb);
  size_t h = CVPixelBufferGetHeight(pb);
  if (w < spec->width || h < spec->height) return false;

  IOSurfaceRef surf = CVPixelBufferGetIOSurface(pb);
  if (!surf) return false;

  size_t yPitch = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
  size_t uvPitch = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
  if (yPitch == 0 || uvPitch == 0) return false;
  if ((yPitch & 255u) != 0 || (uvPitch & 255u) != 0) return false;

  size_t minRowBytes = (size_t)spec->width * (spec->tenBit ? 2u : 1u);
  if (yPitch < minRowBytes || uvPitch < minRowBytes) return false;

  size_t alignedH = vcn_pool_align_up((uint32_t)h, 64u);
  if (spec->requirePortraitPitchGeHeight && h > w && yPitch < alignedH) {
    return false;
  }

  if (spec->wantGlobal) {
    // IOSurfaceGetID returns 0 when the surface is not globally lookupable.
    if (IOSurfaceGetID(surf) == 0) return false;
  }
  return true;
}

// Attempts to allocate a compatible buffer from a VideoToolbox-managed pool.
// Returns a retained CVPixelBufferRef on success, or NULL if the pool is NULL,
// allocation fails, or the buffer violates VCN hardware alignment invariants.
static inline CVPixelBufferRef vcn_pool_try_create_buffer(
    CVPixelBufferPoolRef pool, const VcnPoolSpec* spec) {
  if (!pool || !spec) return NULL;
  CVPixelBufferRef pb = NULL;
  if (CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &pb) != kCVReturnSuccess ||
      !pb) {
    return NULL;
  }
  if (!vcn_pool_buffer_compatible(pb, spec)) {
    CVPixelBufferRelease(pb);
    return NULL;
  }
  return pb;
}

static inline CFDictionaryRef vcn_vt_prop_desc(CFStringRef type,
                                               CFStringRef rw) {
  const void* k[] = {kVTPropertyTypeKey, kVTPropertyReadWriteStatusKey};
  const void* v[] = {type, rw};
  return CFDictionaryCreate(NULL, k, v, 2, &kCFTypeDictionaryKeyCallBacks,
                            &kCFTypeDictionaryValueCallBacks);
}

// Builds a standard CopySupportedPropertyDictionary for VCN hardware decoders.
// perFrameHDR: the decoder attaches per-frame HDR metadata (HDR10+) and
// answers kVTDecompressionPropertyKey_PropagatePerFrameHDRDisplayMetadata.
static inline CFDictionaryRef vcn_copy_decoder_supported_properties(
    bool perFrameHDR) {
  CFMutableDictionaryRef dict = CFDictionaryCreateMutable(
      NULL, 0, &kCFTypeDictionaryKeyCallBacks,
      &kCFTypeDictionaryValueCallBacks);
  if (!dict) return NULL;

  CFDictionaryRef roBool =
      vcn_vt_prop_desc(kVTPropertyType_Boolean, kVTPropertyReadWriteStatus_ReadOnly);
  CFDictionaryRef rwBool =
      vcn_vt_prop_desc(kVTPropertyType_Boolean, kVTPropertyReadWriteStatus_ReadWrite);
  CFDictionaryRef rwNum =
      vcn_vt_prop_desc(kVTPropertyType_Number, kVTPropertyReadWriteStatus_ReadWrite);
  CFDictionaryRef roNum =
      vcn_vt_prop_desc(kVTPropertyType_Number, kVTPropertyReadWriteStatus_ReadOnly);

  if (!roBool || !rwBool || !rwNum || !roNum) {
    if (roBool) CFRelease(roBool);
    if (rwBool) CFRelease(rwBool);
    if (rwNum) CFRelease(rwNum);
    if (roNum) CFRelease(roNum);
    CFRelease(dict);
    return NULL;
  }

  CFDictionarySetValue(
      dict, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
      roBool);
  CFDictionarySetValue(dict, kVTDecompressionPropertyKey_RealTime, rwBool);
  CFDictionarySetValue(
      dict, kVTDecompressionPropertyKey_OutputPoolRequestedMinimumBufferCount,
      rwNum);
  CFDictionarySetValue(dict, kVTDecompressionPropertyKey_ThreadCount, roNum);
  if (perFrameHDR) {
    CFDictionarySetValue(
        dict, kVTDecompressionPropertyKey_PropagatePerFrameHDRDisplayMetadata,
        rwBool);
  }

  CFRelease(roBool);
  CFRelease(rwBool);
  CFRelease(rwNum);
  CFRelease(roNum);
  return dict;
}

#endif  // VCNCOMMON_VTPOOL_H_
