// h264_dump: what vcnenc_h264.c writes, in the format of the Mesa oracle
// (tests/gen_mesa_h264_oracle.py), so that tests/run.sh can compare them:
//   h264_dump sps w h fpsNum fpsDen fullRange primaries transfer matrix level
//   h264_dump pps cabac
//   h264_dump slice idr frameNum idrPicId cabac   (the whole SLICE_HEADER
//   packet)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vcnenc_h264.h"
#include "vcnenc_msg.h"

static void hex(const uint8_t* b, size_t n) {
  for (size_t i = 0; i < n; i++) printf("%02x", b[i]);
  printf("\n");
}

int main(int argc, char** argv) {
  uint32_t v[12] = {0};
  for (int i = 2; i < argc && i < 14; i++)
    v[i - 2] = (uint32_t)strtoul(argv[i], NULL, 0);
  if (argc < 2) return 2;
  uint8_t buf[512];
  VcnH264StreamParams p = {0};
  if (!strcmp(argv[1], "sps") && argc == 11) {
    p.width = v[0];
    p.height = v[1];
    p.fpsNum = v[2];
    p.fpsDen = v[3];
    p.fullRange = v[4] != 0;
    p.colourPrimaries = (uint8_t)v[5];
    p.transferCharacteristics = (uint8_t)v[6];
    p.matrixCoefficients = (uint8_t)v[7];
    p.levelIdc = (uint8_t)v[8];
    p.cabac = true;
    size_t n = vcnenc_h264_write_sps(&p, buf, sizeof(buf));
    if (!n) return 1;
    hex(buf, n);
    return 0;
  }
  if (!strcmp(argv[1], "pps") && argc == 3) {
    p.cabac = v[0] != 0;
    size_t n = vcnenc_h264_write_pps(&p, buf, sizeof(buf));
    if (!n) return 1;
    hex(buf, n);
    return 0;
  }
  if (!strcmp(argv[1], "slice") && argc == 6) {
    VcnSliceHeaderTemplate t;
    if (!vcnenc_h264_slice_header_template(v[0] != 0, v[1], v[2], v[3] != 0,
                                           &t))
      return 1;
    printf("%08x\n%08x\n",
           (2u + VCNENC_SLICE_TEMPLATE_DWORDS +
            2u * VCNENC_SLICE_TEMPLATE_INSTRUCTIONS) *
               4u,
           (unsigned)RENCODE_IB_PARAM_SLICE_HEADER);
    for (int i = 0; i < VCNENC_SLICE_TEMPLATE_DWORDS; i++)
      printf("%08x\n", t.templ[i]);
    for (int i = 0; i < VCNENC_SLICE_TEMPLATE_INSTRUCTIONS; i++)
      printf("%08x\n%08x\n", t.instruction[i], t.numBits[i]);
    return 0;
  }
  return 2;
}
