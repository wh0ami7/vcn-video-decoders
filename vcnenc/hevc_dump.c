// hevc_dump: what vcnenc_hevc.c writes, in the format of the Mesa oracle
// (tests/gen_mesa_hevc_oracle.py), so that tests/mesa_hevc.sh can compare
// them:
//   hevc_dump vps|sps|pps|slice-idr|slice-p <stream> [pocLsb]
// <stream>: w h fpsNum fpsDen tenBit fullRange primaries transfer matrix
//           level minCb sao cuQpDelta loopFilterAcrossSlices cbQpOffset
//           crQpOffset (coded size: width to 64, height to 16, as the session)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vcnenc_hevc.h"
#include "vcnenc_msg.h"

static void hex(const uint8_t* b, size_t n) {
  for (size_t i = 0; i < n; i++) printf("%02x", b[i]);
  printf("\n");
}

int main(int argc, char** argv) {
  if (argc != 18 && argc != 19) return 2;
  long v[16];
  for (int i = 0; i < 16; i++) v[i] = strtol(argv[i + 2], NULL, 0);
  VcnHevcStreamParams p = {0};
  p.width = (uint32_t)v[0];
  p.height = (uint32_t)v[1];
  p.codedWidth = (p.width + 63) / 64 * 64;
  p.codedHeight = (p.height + 15) / 16 * 16;
  p.fpsNum = (uint32_t)v[2];
  p.fpsDen = (uint32_t)v[3];
  p.tenBit = v[4] != 0;
  p.fullRange = v[5] != 0;
  p.colourPrimaries = (uint8_t)v[6];
  p.transferCharacteristics = (uint8_t)v[7];
  p.matrixCoefficients = (uint8_t)v[8];
  p.levelIdc = (uint8_t)v[9];
  p.log2MinCbMinus3 = (uint8_t)v[10];
  p.sao = v[11] != 0;
  p.cuQpDelta = v[12] != 0;
  p.loopFilterAcrossSlices = v[13] != 0;
  p.cbQpOffset = (int8_t)v[14];
  p.crQpOffset = (int8_t)v[15];
  p.amp = p.strongIntraSmoothing = true;
  uint8_t buf[512];
  size_t n = 0;
  if (!strcmp(argv[1], "vps"))
    n = vcnenc_hevc_write_vps(&p, buf, sizeof(buf));
  else if (!strcmp(argv[1], "sps"))
    n = vcnenc_hevc_write_sps(&p, buf, sizeof(buf));
  else if (!strcmp(argv[1], "pps"))
    n = vcnenc_hevc_write_pps(&p, buf, sizeof(buf));
  if (n) {
    hex(buf, n);
    return 0;
  }
  bool idr = !strcmp(argv[1], "slice-idr");
  if (!idr && strcmp(argv[1], "slice-p")) return 1;
  uint32_t poc = argc == 19 ? (uint32_t)strtoul(argv[18], NULL, 0) : 0;
  VcnSliceHeaderTemplate t;
  if (!vcnenc_hevc_slice_header_template(idr, poc, p.sao,
                                         p.loopFilterAcrossSlices, &t))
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
