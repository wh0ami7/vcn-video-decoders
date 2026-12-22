// Unit tests for vcnspatial: Dual-VCN (VCN0+VCN1) Stereo MV-HEVC &
// HEVC-with-Alpha scheduling, nuh_layer_id=1 rewriting, and Annex G/D SEI.

#include "vcnspatial.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

// Synthetic HEVC IDR_W_RADL Annex-B NALU (type 19 -> 0x26, 0x01).
static const uint8_t kFakeHevcIdr[] = {0x00, 0x00, 0x00, 0x01, 0x26,
                                       0x01, 0xAF, 0x01, 0x02, 0x03};

typedef struct {
  int submits;
} MockSpatialCtx;

static int mock_submit(void* ctx, uint32_t inst, VcnChannelType ch,
                       uint32_t slot, const uint32_t* ib, size_t lenDw,
                       uint64_t fence) {
  (void)inst; (void)ch; (void)slot; (void)ib; (void)lenDw; (void)fence;
  ((MockSpatialCtx*)ctx)->submits++;
  return 0;
}

static int mock_wait(void* ctx, uint32_t slot, uint64_t fence,
                     const uint8_t** outBs, size_t* outBytes) {
  (void)ctx; (void)slot; (void)fence;
  *outBs = kFakeHevcIdr;
  *outBytes = sizeof(kFakeHevcIdr);
  return 0;
}

int main(void) {
  // 1. Verify HEVC nuh_layer_id=1 rewrite preserves NAL type (19) & TID (1).
  uint8_t rewritten[32];
  size_t rwLen = 0;
  assert(vcnspatial_rewrite_annexb_layer_id(kFakeHevcIdr, sizeof(kFakeHevcIdr),
                                            1u, rewritten, sizeof(rewritten),
                                            &rwLen) == VCN_SPATIAL_OK);
  assert(rwLen == sizeof(kFakeHevcIdr));
  assert(vcnspatial_hevc_nal_type(rewritten + 4, rwLen - 4) == 19u);
  assert(vcnspatial_hevc_nal_layer_id(rewritten + 4, rwLen - 4) == 1u);
  assert((rewritten[5] & 0x07u) == 1u);  // temporal_id_plus1 preserved

  // 2. Dual-VCN Stereo MV-HEVC on Navi 21 (0x73BF): VCN0 + VCN1 active!
  MockSpatialCtx m = {0};
  VcnEncBackend b = {.pciDeviceId = 0x73BFu,
                     .requireArming = false,
                     .ctx = &m,
                     .submitIb = mock_submit,
                     .waitFence = mock_wait,
                     .destroy = NULL};
  VcnSpatialConfig cfg;
  vcnspatial_config_init(&cfg, VCN_SPATIAL_STEREO_MVHEVC, 1920, 1080);
  cfg.tenBit = true;
  VcnSpatialEncoder* enc = NULL;
  assert(vcnspatial_create(&cfg, &b, &enc) == VCN_SPATIAL_OK && enc != NULL);

  VcnEncFrameInput l0 = {.lumaGpuAddr = 0x10000,
                         .chromaGpuAddr = 0x20000,
                         .lumaPitchBytes = 3840,
                         .chromaPitchBytes = 3840,
                         .alignedHeight = 1088};
  VcnEncFrameInput l1 = l0;
  uint8_t au[256];
  VcnSpatialOutputInfo info;
  assert(vcnspatial_encode_pair(enc, &l0, &l1, au, sizeof(au), &info) ==
         VCN_SPATIAL_OK);
  assert(info.dualEngineActive);
  assert(info.layer0Instance == 0u && info.layer1Instance == 1u);
  assert(info.isKeyFrame && info.seiBytes > 10u);
  // First NALU in keyframe AU must be PREFIX_SEI_NUT (type 39, payload 176).
  assert(vcnspatial_hevc_nal_type(au + 4, info.seiBytes - 4) == 39u);
  assert(au[6] == 176u);
  // Layer 0 NALU has layer_id=0; Layer 1 NALU has layer_id=1!
  assert(vcnspatial_hevc_nal_layer_id(au + info.seiBytes + 4, 2) == 0u);
  assert(vcnspatial_hevc_nal_layer_id(au + info.seiBytes + info.layer0Bytes + 4,
                                      2) == 1u);
  vcnspatial_destroy(enc);

  // 3. Dual-VCN HEVC-with-Alpha (payload type 165 alpha_channel_info SEI).
  vcnspatial_config_init(&cfg, VCN_SPATIAL_HEVC_WITH_ALPHA, 1920, 1080);
  cfg.premultipliedAlpha = true;
  assert(vcnspatial_create(&cfg, &b, &enc) == VCN_SPATIAL_OK && enc != NULL);
  assert(vcnspatial_encode_pair(enc, &l0, &l1, au, sizeof(au), &info) ==
         VCN_SPATIAL_OK);
  assert(info.dualEngineActive);
  assert(vcnspatial_hevc_nal_type(au + 4, info.seiBytes - 4) == 39u);
  assert(au[6] == 165u);  // alpha_channel_info SEI
  {
    // The whole NAL, byte for byte (H.265 F.14.2.8): premultiplied (use_idc
    // 1), 8-bit alpha, transparent 0, opaque 255, payloadSize 4.
    static const uint8_t want[] = {0x00, 0x00, 0x00, 0x01, 0x4E, 0x01, 0xA5,
                                   0x04, 0x10, 0x00, 0x7F, 0x90, 0x80};
    assert(info.seiBytes == sizeof(want));
    assert(!memcmp(au, want, sizeof(want)));
    uint8_t straight[32];
    size_t n = 0;
    assert(vcnspatial_build_alpha_channel_info_sei(false, straight,
                                                   sizeof(straight), &n) ==
           VCN_SPATIAL_OK);
    assert(n == sizeof(want) && straight[8] == 0x00 &&
           !memcmp(straight + 9, want + 9, sizeof(want) - 9));
  }
  assert(vcnspatial_hevc_nal_layer_id(au + info.seiBytes + info.layer0Bytes + 4,
                                      2) == 1u);
  vcnspatial_destroy(enc);

  printf("PASS vcnspatial_test\n");
  return 0;
}
