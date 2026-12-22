// Cleanroom Dual-VCN Stereo MV-HEVC (Spatial Video) & HEVC-with-Alpha
// hardware encoder/muxer for AMD VCN 2.0/3.0 GPUs on macOS x86_64.
//
// Schedules Layer 0 (Left Eye or Color) and Layer 1 (Right Eye or Alpha) across
// dual VCN engines (VCN0 + VCN1 on Navi 21), rewrites enhancement-layer HEVC
// NALU headers to nuh_layer_id=1 per ISO/IEC 23008-2 Annex G, and synthesizes
// spec-compliant PREFIX_SEI_NUT packets (payload type 176 for 3D Reference
// Displays Info, payload type 165 for Alpha Channel Info).

#ifndef VCNSPATIAL_VCNSPATIAL_H_
#define VCNSPATIAL_VCNSPATIAL_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../vcnenc/vcnenc.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  VCN_SPATIAL_STEREO_MVHEVC = 0,
  VCN_SPATIAL_HEVC_WITH_ALPHA = 1,
} VcnSpatialMode;

typedef enum {
  VCN_SPATIAL_OK = 0,
  VCN_SPATIAL_ERR_INVALID_ARG = -1,
  VCN_SPATIAL_ERR_UNSUPPORTED = -2,
  VCN_SPATIAL_ERR_BACKEND = -3,
  VCN_SPATIAL_ERR_BUFFER_SMALL = -4,
  VCN_SPATIAL_ERR_OOM = -5,
} VcnSpatialStatus;

typedef struct {
  VcnSpatialMode mode;
  uint32_t width;
  uint32_t height;
  bool tenBit;
  uint32_t targetBitrateBps;  // total bitrate split across base + enh layers
  uint32_t fpsNum;
  uint32_t fpsDen;
  uint32_t gopLength;
  float baselineMm;           // MV-HEVC stereo camera baseline (default 65.0)
  float horizontalFovDeg;     // MV-HEVC horizontal FOV degrees (default 70.0)
  bool premultipliedAlpha;    // HEVC-with-Alpha premultiplied flag
} VcnSpatialConfig;

typedef struct {
  uint32_t layer0Instance;    // VCN instance running base layer (0)
  uint32_t layer1Instance;    // VCN instance running enh/alpha layer (1 on dual-VCN)
  bool dualEngineActive;      // true when layer0 != layer1
  size_t totalBytes;
  size_t seiBytes;
  size_t layer0Bytes;
  size_t layer1Bytes;
  bool isKeyFrame;
} VcnSpatialOutputInfo;

typedef struct VcnSpatialEncoder VcnSpatialEncoder;

void vcnspatial_config_init(VcnSpatialConfig* cfg, VcnSpatialMode mode,
                            uint32_t width, uint32_t height);

// Cleanroom ISO/IEC 23008-2 NALU & SEI helpers.
uint8_t vcnspatial_hevc_nal_type(const uint8_t* nal, size_t len);
uint8_t vcnspatial_hevc_nal_layer_id(const uint8_t* nal, size_t len);
VcnSpatialStatus vcnspatial_rewrite_annexb_layer_id(const uint8_t* inBuf,
                                                    size_t inLen,
                                                    uint8_t newLayerId,
                                                    uint8_t* outBuf, size_t cap,
                                                    size_t* outLen);
VcnSpatialStatus vcnspatial_build_3d_ref_displays_sei(float baselineMm,
                                                      float horizontalFovDeg,
                                                      uint8_t* outAnnexB,
                                                      size_t cap,
                                                      size_t* outLen);
VcnSpatialStatus vcnspatial_build_alpha_channel_info_sei(bool premultiplied,
                                                         uint8_t* outAnnexB,
                                                         size_t cap,
                                                         size_t* outLen);

VcnSpatialStatus vcnspatial_create(const VcnSpatialConfig* cfg,
                                   const VcnEncBackend* backend,
                                   VcnSpatialEncoder** outEnc);
void vcnspatial_destroy(VcnSpatialEncoder* enc);

// Encodes a paired frame (Left+Right eye or Color+Alpha) across VCN0+VCN1 and
// muxes SEI + layer0 + rewritten layer1 into outAccessUnit.
VcnSpatialStatus vcnspatial_encode_pair(VcnSpatialEncoder* enc,
                                        const VcnEncFrameInput* layer0In,
                                        const VcnEncFrameInput* layer1In,
                                        uint8_t* outAccessUnit, size_t cap,
                                        VcnSpatialOutputInfo* outInfo);

#ifdef __cplusplus
}
#endif

#endif  // VCNSPATIAL_VCNSPATIAL_H_
