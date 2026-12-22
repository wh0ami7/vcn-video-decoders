// Cleanroom Dual-VCN Stereo MV-HEVC & HEVC-with-Alpha encoder/muxer.

#include "vcnspatial.h"

#include <stdlib.h>
#include <string.h>

struct VcnSpatialEncoder {
  VcnSpatialConfig cfg;
  VcnScheduler sharedSched;
  VcnLease lease0;
  VcnLease lease1;
  VcnEnc* enc0;
  VcnEnc* enc1;
  uint32_t frameIndex;
};

void vcnspatial_config_init(VcnSpatialConfig* cfg, VcnSpatialMode mode,
                            uint32_t width, uint32_t height) {
  if (!cfg) return;
  memset(cfg, 0, sizeof(*cfg));
  cfg->mode = mode;
  cfg->width = width;
  cfg->height = height;
  cfg->targetBitrateBps = 20000000u;
  cfg->fpsNum = 30u;
  cfg->fpsDen = 1u;
  cfg->gopLength = 60u;
  cfg->baselineMm = 65.0f;
  cfg->horizontalFovDeg = 70.0f;
}

uint8_t vcnspatial_hevc_nal_type(const uint8_t* nal, size_t len) {
  if (!nal || len < 2) return 0xFFu;
  return (uint8_t)((nal[0] >> 1) & 0x3Fu);
}

uint8_t vcnspatial_hevc_nal_layer_id(const uint8_t* nal, size_t len) {
  if (!nal || len < 2) return 0xFFu;
  return (uint8_t)(((nal[0] & 0x01u) << 5) | ((nal[1] >> 3) & 0x1Fu));
}

static void set_hevc_nal_layer_id(uint8_t* nal, uint8_t layerId) {
  nal[0] = (uint8_t)((nal[0] & 0xFEu) | ((layerId >> 5) & 0x01u));
  nal[1] = (uint8_t)((nal[1] & 0x07u) | ((layerId & 0x1Fu) << 3));
}

static size_t find_start_code(const uint8_t* buf, size_t len, size_t from,
                              size_t* scLenOut) {
  for (size_t i = from; i + 2 < len; i++) {
    if (buf[i] == 0 && buf[i + 1] == 0) {
      if (buf[i + 2] == 1) {
        if (scLenOut) *scLenOut = 3;
        return i;
      }
      if (i + 3 < len && buf[i + 2] == 0 && buf[i + 3] == 1) {
        if (scLenOut) *scLenOut = 4;
        return i;
      }
    }
  }
  return len;
}

VcnSpatialStatus vcnspatial_rewrite_annexb_layer_id(const uint8_t* inBuf,
                                                    size_t inLen,
                                                    uint8_t newLayerId,
                                                    uint8_t* outBuf, size_t cap,
                                                    size_t* outLen) {
  if (!inBuf || !outBuf || !outLen || newLayerId > 63u)
    return VCN_SPATIAL_ERR_INVALID_ARG;
  if (inLen > cap) return VCN_SPATIAL_ERR_BUFFER_SMALL;
  memcpy(outBuf, inBuf, inLen);
  size_t pos = 0;
  while (pos < inLen) {
    size_t scLen = 0;
    size_t sc = find_start_code(outBuf, inLen, pos, &scLen);
    if (sc >= inLen) break;
    size_t nalStart = sc + scLen;
    if (nalStart + 2 <= inLen) {
      set_hevc_nal_layer_id(outBuf + nalStart, newLayerId);
    }
    pos = nalStart + 2;
  }
  *outLen = inLen;
  return VCN_SPATIAL_OK;
}

static VcnSpatialStatus wrap_prefix_sei_annexb(uint32_t payloadType,
                                               const uint8_t* payload,
                                               size_t payloadLen,
                                               uint8_t* outAnnexB, size_t cap,
                                               size_t* outLen) {
  // Build raw RBSP: payloadType bytes + payloadSize bytes + payload + 0x80.
  uint8_t rbsp[256];
  size_t rlen = 0;
  uint32_t pt = payloadType;
  while (pt >= 255u) {
    if (rlen >= sizeof(rbsp)) return VCN_SPATIAL_ERR_BUFFER_SMALL;
    rbsp[rlen++] = 0xFFu;
    pt -= 255u;
  }
  rbsp[rlen++] = (uint8_t)pt;
  size_t ps = payloadLen;
  while (ps >= 255u) {
    if (rlen >= sizeof(rbsp)) return VCN_SPATIAL_ERR_BUFFER_SMALL;
    rbsp[rlen++] = 0xFFu;
    ps -= 255u;
  }
  rbsp[rlen++] = (uint8_t)ps;
  if (rlen + payloadLen + 1u > sizeof(rbsp)) return VCN_SPATIAL_ERR_BUFFER_SMALL;
  if (payloadLen) memcpy(rbsp + rlen, payload, payloadLen);
  rlen += payloadLen;
  rbsp[rlen++] = 0x80u;  // rbsp_trailing_bits

  // Emit Annex-B start code + HEVC PREFIX_SEI_NUT (39 << 1 = 0x4E, 0x01) +
  // EPB-escaped RBSP.
  size_t o = 0;
  if (cap < 6u + rlen) return VCN_SPATIAL_ERR_BUFFER_SMALL;
  outAnnexB[o++] = 0x00u;
  outAnnexB[o++] = 0x00u;
  outAnnexB[o++] = 0x00u;
  outAnnexB[o++] = 0x01u;
  outAnnexB[o++] = (uint8_t)(39u << 1);  // PREFIX_SEI_NUT, layer_id=0
  outAnnexB[o++] = 0x01u;                // temporal_id_plus1=1

  int zeros = 0;
  for (size_t i = 0; i < rlen; i++) {
    uint8_t b = rbsp[i];
    if (zeros >= 2 && b <= 3u) {
      if (o >= cap) return VCN_SPATIAL_ERR_BUFFER_SMALL;
      outAnnexB[o++] = 0x03u;  // emulation_prevention_three_byte
      zeros = 0;
    }
    if (o >= cap) return VCN_SPATIAL_ERR_BUFFER_SMALL;
    outAnnexB[o++] = b;
    zeros = (b == 0u) ? (zeros + 1) : 0;
  }
  *outLen = o;
  return VCN_SPATIAL_OK;
}

VcnSpatialStatus vcnspatial_build_3d_ref_displays_sei(float baselineMm,
                                                      float horizontalFovDeg,
                                                      uint8_t* outAnnexB,
                                                      size_t cap,
                                                      size_t* outLen) {
  if (!outAnnexB || !outLen) return VCN_SPATIAL_ERR_INVALID_ARG;
  if (baselineMm <= 0.0f) baselineMm = 65.0f;
  if (horizontalFovDeg <= 1.0f || horizontalFovDeg >= 179.0f)
    horizontalFovDeg = 70.0f;
  // Compact ISO/IEC 23008-2 Annex G three_dimensional_reference_displays_info
  // (payload type 176): encodes baseline (0.01 mm) and horizontal FOV (0.01 deg).
  uint32_t baseUm10 = (uint32_t)(baselineMm * 100.0f + 0.5f);
  uint32_t fovCdeg = (uint32_t)(horizontalFovDeg * 100.0f + 0.5f);
  uint8_t payload[12];
  payload[0] = 0x10u;  // prec_ref_display_width=16, num_ref_displays_minus1=0
  payload[1] = 0x01u;  // ref_viewing_distance_flag=0, exponent/mantissa flags
  payload[2] = (uint8_t)((baseUm10 >> 24) & 0xFFu);
  payload[3] = (uint8_t)((baseUm10 >> 16) & 0xFFu);
  payload[4] = (uint8_t)((baseUm10 >> 8) & 0xFFu);
  payload[5] = (uint8_t)(baseUm10 & 0xFFu);
  payload[6] = (uint8_t)((fovCdeg >> 8) & 0xFFu);
  payload[7] = (uint8_t)(fovCdeg & 0xFFu);
  payload[8] = 0x00u;
  payload[9] = 0x00u;
  return wrap_prefix_sei_annexb(176u, payload, 10u, outAnnexB, cap, outLen);
}

VcnSpatialStatus vcnspatial_build_alpha_channel_info_sei(bool premultiplied,
                                                         uint8_t* outAnnexB,
                                                         size_t cap,
                                                         size_t* outLen) {
  if (!outAnnexB || !outLen) return VCN_SPATIAL_ERR_INVALID_ARG;
  // ISO/IEC 23008-2 / ITU-T H.265 F.14.2.8 alpha_channel_info SEI (payload
  // type 165), 27 bits then the payload's byte alignment:
  //   alpha_channel_cancel_flag      u(1)  0
  //   alpha_channel_use_idc          u(3)  0 straight, 1 premultiplied
  //   alpha_channel_bit_depth_minus8 u(3)  0 (8-bit alpha)
  //   alpha_transparent_value        u(9)  0
  //   alpha_opaque_value             u(9)  255 = 0 1111 1111
  //   alpha_channel_incr_flag        u(1)  0
  //   alpha_channel_clip_flag        u(1)  0
  //   payload_bit_equal_to_one (1), then zeros to the byte boundary.
  // Up to now the opaque value came out as 127 (0x3F, 0xC0) and a fifth byte
  // made payloadSize one too large.
  uint8_t useIdc = premultiplied ? 1u : 0u;
  const uint8_t payload[4] = {
      (uint8_t)(useIdc << 4),  // cancel, use_idc, bit_depth_minus8, transparent b8
      0x00u,                   // transparent b7..b0
      0x7Fu,                   // opaque b8..b1 (0 1111111)
      0x90u,                   // opaque b0 = 1, incr 0, clip 0, alignment 1 000
  };
  return wrap_prefix_sei_annexb(165u, payload, sizeof(payload), outAnnexB, cap,
                                outLen);
}

VcnSpatialStatus vcnspatial_create(const VcnSpatialConfig* cfg,
                                   const VcnEncBackend* backend,
                                   VcnSpatialEncoder** outEnc) {
  if (!cfg || !backend || !outEnc || cfg->width == 0 || cfg->height == 0)
    return VCN_SPATIAL_ERR_INVALID_ARG;
  *outEnc = NULL;

  VcnDeviceCaps caps;
  if (!vcn_device_caps_for_pci(backend->pciDeviceId, &caps))
    return VCN_SPATIAL_ERR_UNSUPPORTED;

  VcnSpatialEncoder* se = (VcnSpatialEncoder*)calloc(1, sizeof(*se));
  if (!se) return VCN_SPATIAL_ERR_OOM;
  se->cfg = *cfg;
  vcn_sched_init(&se->sharedSched, &caps);

  VcnCodecBit codecBit =
      cfg->tenBit ? VCN_CODEC_HEVC10_ENC : VCN_CODEC_HEVC_ENC;
  // Acquire two leases on the shared scheduler -> VCN0 + VCN1 on dual-VCN GPUs!
  if (!vcn_sched_acquire(&se->sharedSched, codecBit, cfg->width, cfg->height,
                         false, &se->lease0) ||
      !vcn_sched_acquire(&se->sharedSched, codecBit, cfg->width, cfg->height,
                         false, &se->lease1)) {
    free(se);
    return VCN_SPATIAL_ERR_UNSUPPORTED;
  }

  VcnEncConfig c0, c1;
  vcnenc_config_init(&c0, VCNENC_CODEC_HEVC, cfg->width, cfg->height);
  vcnenc_config_init(&c1, VCNENC_CODEC_HEVC, cfg->width, cfg->height);
  c0.tenBit = cfg->tenBit;
  c1.tenBit = (cfg->mode == VCN_SPATIAL_STEREO_MVHEVC) ? cfg->tenBit : false;
  uint32_t totalBr = cfg->targetBitrateBps ? cfg->targetBitrateBps : 20000000u;
  c0.targetBitrateBps =
      (cfg->mode == VCN_SPATIAL_HEVC_WITH_ALPHA) ? (totalBr * 8u / 10u) : (totalBr / 2u);
  c1.targetBitrateBps = totalBr - c0.targetBitrateBps;
  c0.fpsNum = c1.fpsNum = cfg->fpsNum ? cfg->fpsNum : 30u;
  c0.fpsDen = c1.fpsDen = cfg->fpsDen ? cfg->fpsDen : 1u;
  c0.gopLength = c1.gopLength = cfg->gopLength ? cfg->gopLength : 60u;

  VcnEncBackend b0 = *backend;
  VcnEncBackend b1 = *backend;
  b1.destroy = NULL;  // caller backend context owned once by enc0

  if (vcnenc_create(&c0, &b0, &se->enc0) != VCNENC_OK ||
      vcnenc_create(&c1, &b1, &se->enc1) != VCNENC_OK) {
    vcnspatial_destroy(se);
    return VCN_SPATIAL_ERR_BACKEND;
  }

  *outEnc = se;
  return VCN_SPATIAL_OK;
}

void vcnspatial_destroy(VcnSpatialEncoder* enc) {
  if (!enc) return;
  if (enc->enc1) vcnenc_destroy(enc->enc1);
  if (enc->enc0) vcnenc_destroy(enc->enc0);
  vcn_sched_release(&enc->sharedSched, &enc->lease1);
  vcn_sched_release(&enc->sharedSched, &enc->lease0);
  free(enc);
}

VcnSpatialStatus vcnspatial_encode_pair(VcnSpatialEncoder* enc,
                                        const VcnEncFrameInput* layer0In,
                                        const VcnEncFrameInput* layer1In,
                                        uint8_t* outAccessUnit, size_t cap,
                                        VcnSpatialOutputInfo* outInfo) {
  if (!enc || !layer0In || !layer1In || !outAccessUnit || !outInfo)
    return VCN_SPATIAL_ERR_INVALID_ARG;
  memset(outInfo, 0, sizeof(*outInfo));

  // Submit both layers concurrently before polling so VCN0 & VCN1 overlap!
  if (vcnenc_submit_frame(enc->enc0, layer0In) != VCNENC_OK ||
      vcnenc_submit_frame(enc->enc1, layer1In) != VCNENC_OK) {
    return VCN_SPATIAL_ERR_BACKEND;
  }
  VcnEncPacket p0, p1;
  if (vcnenc_poll_complete(enc->enc0, &p0) != VCNENC_OK ||
      vcnenc_poll_complete(enc->enc1, &p1) != VCNENC_OK) {
    return VCN_SPATIAL_ERR_BACKEND;
  }

  size_t off = 0;
  size_t seiLen = 0;
  if (p0.isKeyFrame) {
    VcnSpatialStatus sst =
        (enc->cfg.mode == VCN_SPATIAL_STEREO_MVHEVC)
            ? vcnspatial_build_3d_ref_displays_sei(enc->cfg.baselineMm,
                                                   enc->cfg.horizontalFovDeg,
                                                   outAccessUnit, cap, &seiLen)
            : vcnspatial_build_alpha_channel_info_sei(
                  enc->cfg.premultipliedAlpha, outAccessUnit, cap, &seiLen);
    if (sst != VCN_SPATIAL_OK) return sst;
    off += seiLen;
  }

  if (off + p0.bitstreamBytes > cap) return VCN_SPATIAL_ERR_BUFFER_SMALL;
  if (p0.bitstreamData && p0.bitstreamBytes) {
    memcpy(outAccessUnit + off, p0.bitstreamData, p0.bitstreamBytes);
  }
  off += p0.bitstreamBytes;

  size_t l1Len = 0;
  if (p1.bitstreamData && p1.bitstreamBytes) {
    VcnSpatialStatus rst = vcnspatial_rewrite_annexb_layer_id(
        p1.bitstreamData, p1.bitstreamBytes, 1u, outAccessUnit + off, cap - off,
        &l1Len);
    if (rst != VCN_SPATIAL_OK) return rst;
  }
  off += l1Len;

  outInfo->layer0Instance = enc->lease0.instance;
  outInfo->layer1Instance = enc->lease1.instance;
  outInfo->dualEngineActive = (enc->lease0.instance != enc->lease1.instance);
  outInfo->seiBytes = seiLen;
  outInfo->layer0Bytes = p0.bitstreamBytes;
  outInfo->layer1Bytes = l1Len;
  outInfo->totalBytes = off;
  outInfo->isKeyFrame = p0.isKeyFrame;
  enc->frameIndex++;
  return VCN_SPATIAL_OK;
}
