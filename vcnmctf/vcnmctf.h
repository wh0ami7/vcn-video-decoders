// Cleanroom Metal Motion-Compensated Temporal Filter (MCTF) & adaptive
// rate-control pre-filter for AMD VCN encoders (OBS / WebRTC / LLRC).
//
// Operates on NV12 CVPixelBuffers before vcnenc submission:
//  - 8x8 block-matching motion estimation (SAD over [-searchRadius, +searchRadius])
//  - Variance-weighted temporal IIR blending (strong denoising on static blocks,
//    automatic bypass on high-motion edges to eliminate ghosting)
//  - Frame-level motion ratio & scene-cut detection feeding vcnenc dynamic RC
//    (proactive IDR + bitrate headroom on scene cuts; bitrate savings on static)

#ifndef VCNMCTF_VCNMCTF_H_
#define VCNMCTF_VCNMCTF_H_

#include <CoreVideo/CoreVideo.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  VCNMCTF_OK = 0,
  VCNMCTF_ERR_INVALID_ARG = -1,
  VCNMCTF_ERR_UNSUPPORTED = -2,
  VCNMCTF_ERR_OOM = -3,
} VcnMctfStatus;

typedef struct {
  uint32_t width;
  uint32_t height;
  float strength;            // 0.0..0.85 temporal blend weight (default 0.65)
  uint32_t blockSize;        // default 8
  int32_t searchRadius;      // default 4 pixels
  float sadThreshold;        // per-pixel MAD bypass threshold (default 14.0)
  float sceneCutThreshold;   // mean per-pixel MAD for scene cut (default 28.0)
  bool preferMetal;
} VcnMctfConfig;

typedef struct {
  float meanBlockMad;        // mean per-pixel absolute diff after ME
  float motionRatio;         // fraction of blocks with non-zero MV or bypass
  bool sceneCut;             // true when frame triggered scene-cut reset
  int32_t suggestedQpDelta;  // -4..+4 QP adjustment for encoder RC
  float suggestedBitrateScale; // 0.70..1.50 multiplier for target bitrate
  bool forceKeyFrame;        // true on scene cut after frame 0
} VcnMctfStats;

typedef struct VcnMctf VcnMctf;

void vcnmctf_config_init(VcnMctfConfig* cfg, uint32_t width, uint32_t height);
VcnMctfStatus vcnmctf_create(const VcnMctfConfig* cfg, VcnMctf** outMctf);
void vcnmctf_destroy(VcnMctf* mctf);
void vcnmctf_reset(VcnMctf* mctf);

bool vcnmctf_is_metal_active(const VcnMctf* mctf);

// Filters an 8-bit NV12 frame into dstPb (may alias currPb if desired, though
// distinct buffers avoid extra copies) and emits motion/scene-cut RC hints.
VcnMctfStatus vcnmctf_filter_nv12(VcnMctf* mctf, CVPixelBufferRef currPb,
                                  CVPixelBufferRef dstPb,
                                  VcnMctfStats* outStats);

#ifdef __cplusplus
}
#endif

#endif  // VCNMCTF_VCNMCTF_H_
