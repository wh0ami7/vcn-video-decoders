// ib_dump: the IBs vcnenc submits for a stream, in the format of the Mesa
// oracle (tests/gen_mesa_vcnenc_oracle.py), so that tests/mesa_vcnenc.sh can
// compare them word for word.
//   ib_dump addrs <stream...>   the addresses and level the oracle needs
//   ib_dump ibs <stream...>     "frame N" and its IB per picture, then the
//                               destroy IB
// <stream>: codec tenBit w h fpsNum fpsDen rc target peak qpI qpP preset
//           frames gop fullRange hdr realTime fwMinor intraRefresh changeAt
//           newTarget newPeak cbQpOffset crQpOffset loopFilterAcrossSlices
// codec: 0 H.264, 1 HEVC. rc: 0 CQP, 1 VBR, 2 CBR, 3 LLRC. Input picture:
// luma 0x10000000, chroma right after it, pitch = width x bytes per sample.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vcnenc.h"

typedef struct {
  uint32_t ib[VCNENC_IB_CAPACITY_DW];
  size_t len;
} Last;

static int submit(void* ctx, uint32_t instance, VcnChannelType channel,
                  uint32_t slot, const uint32_t* ib, size_t len,
                  uint64_t fence) {
  (void)instance, (void)channel, (void)slot, (void)fence;
  Last* l = ctx;
  memcpy(l->ib, ib, len * 4);
  l->len = len;
  return 0;
}
static uint8_t gBs[16] = {0, 0, 0, 1, 0x65};
static int wait_fence(void* ctx, uint32_t slot, uint64_t fence,
                      const uint8_t** bs, size_t* n) {
  (void)ctx, (void)slot, (void)fence;
  *bs = gBs;
  *n = sizeof(gBs);
  return 0;
}

static void print_ib(const Last* l) {
  size_t i = 0, n = l->len;
  // a unified-queue header is the transport's, not the encoder's
  if (n >= 8 && l->ib[1] == VCN_IB_TYPE_SIGNATURE) i = 8;
  for (; i < n && l->ib[i]; i += l->ib[i] / 4)
    for (size_t k = 0; k < l->ib[i] / 4; k++) printf("%08x\n", l->ib[i + k]);
}

int main(int argc, char** argv) {
  if (argc != 27) return 2;
  long x[25];
  for (int i = 0; i < 25; i++) x[i] = strtol(argv[i + 2], NULL, 0);
  uint32_t v[20];  // the stream after codec and tenBit
  for (int i = 0; i < 20; i++) v[i] = (uint32_t)x[i + 2];
  VcnEncConfig cfg;
  vcnenc_config_init(&cfg, x[0] ? VCNENC_CODEC_HEVC : VCNENC_CODEC_H264, v[0],
                     v[1]);
  cfg.tenBit = x[1] != 0;
  cfg.hevcDeblockCbQpOffset = (int32_t)x[22];
  cfg.hevcDeblockCrQpOffset = (int32_t)x[23];
  cfg.hevcLoopFilterAcrossSlices = x[24] != 0;
  cfg.fpsNum = v[2];
  cfg.fpsDen = v[3];
  cfg.rcMode = (VcnEncRcMode)v[4];
  cfg.targetBitrateBps = v[5];
  cfg.peakBitrateBps = v[6];
  cfg.qpI = v[7];
  cfg.qpP = v[8];
  cfg.preset = (VcnEncPreset)v[9];
  uint32_t frames = v[10];
  cfg.gopLength = v[11];
  cfg.fullRange = v[12] != 0;
  cfg.hdrPqBt2020 = v[13] != 0;
  cfg.realTime = v[14] != 0;
  cfg.fwInterfaceMinor = v[15];
  cfg.intraRefreshFrames = v[16];
  uint32_t changeAt = v[17], newTarget = v[18], newPeak = v[19];
  static Last last;
  VcnEncBackend b = {.pciDeviceId = 0x73BFu,
                     .ctx = &last,
                     .submitIb = submit,
                     .waitFence = wait_fence};
  VcnEnc* enc = NULL;
  if (vcnenc_create(&cfg, &b, &enc) != VCNENC_OK) return 1;
  VcnEncBuffers bu;
  vcnenc_buffers(enc, &bu);
  if (!strcmp(argv[1], "addrs")) {
    printf("0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx %u %u\n",
           (unsigned long long)bu.session, (unsigned long long)bu.context,
           (unsigned long long)bu.bitstream[0],
           (unsigned long long)bu.bitstream[1],
           (unsigned long long)bu.feedback[0],
           (unsigned long long)bu.feedback[1], bu.bitstreamBytes, bu.level);
    vcnenc_destroy(enc);
    return 0;
  }
  VcnEncFrameInput in;
  memset(&in, 0, sizeof(in));
  in.lumaGpuAddr = 0x10000000ull;
  uint32_t bpe = cfg.tenBit ? 2u : 1u;
  in.chromaGpuAddr = in.lumaGpuAddr + (uint64_t)v[0] * bpe * v[1];
  in.lumaPitchBytes = in.chromaPitchBytes = v[0] * bpe;
  in.alignedHeight = v[1];
  for (uint32_t f = 0; f < frames; f++) {
    if (f && f == changeAt) vcnenc_set_bitrate(enc, newTarget, newPeak);
    in.ptsValue = f;
    if (vcnenc_submit_frame(enc, &in) != VCNENC_OK) return 1;
    printf("frame %u\n", f);
    print_ib(&last);
    VcnEncPacket pkt;
    vcnenc_poll_complete(enc, &pkt);
  }
  last.len = 0;
  vcnenc_destroy(enc);
  printf("destroy\n");
  print_ib(&last);
  return 0;
}
