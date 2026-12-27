// avdcaps: the per-codec limits AMD's video driver keeps for this GPU, the
// ones AppleGVA checks a stream against before it opens a hardware decoder.
//
//   avdcaps            prints them; opens a driver, sends no command to the GPU
//   avdcaps -ctx       also makes (and deletes at once) HEVC decode contexts at
//                      4K, 5K and 8K, before and after the driver parameter
//                      0xff; no picture is decoded and no command is sent
//
// AMDRadeonVADriver2 (24H241, read with zword): AvdVAInterface::
// GetContextParameter answers parameter 0xb of a decode function from the
// driver's capability object (*(driver + 0x10)): for HEVC (function 0x800) the
// smallest size at +0xb318, the widest at +0xb320 and the tallest at +0xb328.
// AvdCapability::checkCapabilityList refuses a context larger than those, and
// AppleGVA's HEVC decoder then logs "Couldn't set the stream resolution". The
// video engine itself goes to 8192x4352 for HEVC, VP9 and AV1 and 4096x4096
// for H.264 (Linux nv.c, sc_video_codecs_decode_array_vcn0).
#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>
#include <string.h>

#include <IOKit/IOKitLib.h>
#include <inttypes.h>

#include "vcndriver.h"

// Read-only AMDAccelVideoContext::getCapabilities (0x103, StructIStructO 0/104)
// verified on AMDRadeonX6000 24H241 (AMDNavi10VideoContext::getCapabilities).
static void probe_engine_caps(io_service_t svc) {
  io_connect_t video = IO_OBJECT_NULL, shared = IO_OBJECT_NULL;
  kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 6u, &shared);
  if (kr != KERN_SUCCESS || !shared) {
    printf("getCapabilities (0x103): IOServiceOpen(shared=6) -> 0x%x\n", kr);
    return;
  }
  kr = IOServiceOpen(svc, mach_task_self(), 3u, &video);
  if (kr != KERN_SUCCESS || !video) {
    IOServiceClose(shared);
    printf("getCapabilities (0x103): IOServiceOpen(video=3) -> 0x%x\n", kr);
    return;
  }
  kr = IOConnectAddClient(video, shared);
  if (kr != KERN_SUCCESS) {
    IOServiceClose(video);
    IOServiceClose(shared);
    printf("getCapabilities (0x103): IOConnectAddClient -> 0x%x\n", kr);
    return;
  }
  struct {
    uint64_t vcn0[4];
    uint64_t vcn1[4];
    uint64_t reserved[4];
    uint32_t engineFlags;
    uint32_t pad;
  } caps;
  memset(&caps, 0, sizeof(caps));
  size_t outSz = sizeof(caps);
  kr = IOConnectCallStructMethod(video, 0x103u, NULL, 0, &caps, &outSz);
  IOServiceClose(video);
  IOServiceClose(shared);
  if (kr != KERN_SUCCESS) {
    printf("getCapabilities (0x103): kr=0x%x (outSz=%zu)\n", kr, outSz);
    return;
  }
  printf("getCapabilities (0x103, %zu B):\n", outSz);
  printf("  VCN0: 0x%016" PRIx64 " 0x%016" PRIx64 " 0x%016" PRIx64 " 0x%016" PRIx64 "\n",
         caps.vcn0[0], caps.vcn0[1], caps.vcn0[2], caps.vcn0[3]);
  printf("  VCN1: 0x%016" PRIx64 " 0x%016" PRIx64 " 0x%016" PRIx64 " 0x%016" PRIx64 "\n",
         caps.vcn1[0], caps.vcn1[1], caps.vcn1[2], caps.vcn1[3]);
  // qwords reflect live allocated pixel area / pixel rate (AMDVCNHWEngine::requestCapability).
  if (!caps.vcn1[0] && !caps.vcn1[1] && !caps.vcn1[2] && !caps.vcn1[3])
    printf("  VCN1 note: 0 active capacity (or absent if hwInfo+0x88 == 0)\n");
  printf("  engineFlags (+0x60): 0x%x (%s)\n", caps.engineFlags,
         (caps.engineFlags & 1u) ? "unified queue" : "legacy 3-ring");
}

typedef struct {
  uint32_t kind;  // 1 = decode
  uint32_t pad0;
  uint64_t function;  // AVD_FUNC_*
  uint8_t pad1[16];
  uint32_t id;  // 0xb: the function's size limits
  uint32_t pad2;
  void* out;
} ParamEntry;  // 0x30 bytes, as GetContextParameter walks them
_Static_assert(sizeof(ParamEntry) == 0x30, "entry size");

typedef struct {
  uint32_t count, pad;
  ParamEntry* entries;
} ParamList;

typedef int (*GetContextParameter_fn)(void* driver, ParamList* list);

// AvdVAInterface::SetDriverParameter walks 16-byte entries: id, then a value.
// Id 0xff calls AvdCapability::signalInternalApp(true), which sets byte
// +0xb378 of the capability object; checkCapabilityList then holds an HEVC
// decode context to the second width limit (+0xb324, 8192) instead of the
// first (+0xb320, 4096).
typedef struct {
  uint32_t id, pad;
  uint64_t value;
} DriverParam;
typedef struct {
  uint32_t count, pad;
  DriverParam* entries;
} DriverParamList;
typedef int (*SetDriverParameter_fn)(void* driver, DriverParamList* list);

// AppleGVA's HEVC mode (avd.h): the decoders' own AV1 contexts use 4.
enum { kModeHevc = 5 };

static int try_ctx(VcnDriverSession* s, uint32_t w, uint32_t h) {
  AVD_ContextList list = {0};
  void* ctxOut[4] = {0};
  AVD_FunctionInfo* fis[1] = {&list.inlineInfo};
  list.count = 1;
  list.functions = fis;
  list.contextsOut = ctxOut;
  list.inlineInfo = (AVD_FunctionInfo){.kind = 1,
                                       .function = AVD_FUNC_HEVC,
                                       .mode = kModeHevc,
                                       .pixelRate = w * h * 30,
                                       .width = w,
                                       .height = h,
                                       .inFormat = 0x72617762,
                                       .inFormatCount = 1,
                                       .outFormat = 0x4e563132,
                                       .outFormatCount = 1};
  AVD_DriverContextInit ci = {.list = &list};
  int r = ((AVD_CreateContexts_fn)s->accel->fn[AVD_FN_CreateContexts])(s->drv,
                                                                        &ci);
  if (!r && ctxOut[0]) {
    AVD_DriverContextDelete del = {.count = 1, .contexts = ctxOut};
    ((AVD_DeleteContexts_fn)s->accel->fn[AVD_FN_DeleteContexts])(s->drv, &del);
  }
  return r ? r : (ctxOut[0] ? 0 : -1);
}

static void ctx_round(VcnDriverSession* s, const char* when) {
  static const uint32_t sizes[][2] = {{3840, 2160}, {5120, 2880}, {7680, 4320}};
  for (size_t i = 0; i < 3; i++)
    printf("  %s: HEVC context %ux%u -> %s\n", when, sizes[i][0], sizes[i][1],
           try_ctx(s, sizes[i][0], sizes[i][1]) ? "refused" : "made");
}

static const struct {
  const char* name;
  uint64_t function;
  unsigned engineW, engineH;  // Linux nv.c, Navi 21 VCN0
} kCodecs[] = {
    {"H.264", AVD_FUNC_H264, 4096, 4096},
    {"HEVC", AVD_FUNC_HEVC, 8192, 4352},
    {"AV1", AVD_FUNC_AV1, 8192, 4352},
};

int main(int argc, char** argv) {
  bool ctx = argc > 1 && !strcmp(argv[1], "-ctx");
  char err[256];
  VcnDriverLib lib;
  if (!vcn_driver_load(&lib, err, sizeof(err))) {
    fprintf(stderr, "%s\n", err);
    return 1;
  }
  io_service_t svc = vcn_find_accelerator();
  if (!svc) {
    fprintf(stderr, "no AMD accelerator\n");
    return 1;
  }
  VcnDriverSession s;
  if (!vcn_session_open(&s, &lib, svc, OS_LOG_DEFAULT, err, sizeof(err))) {
    fprintf(stderr, "%s\n", err);
    return 1;
  }
  printf("AMDRadeonVADriver2 %s\n", lib.uuid);
  GetContextParameter_fn get =
      (GetContextParameter_fn)s.accel->fn[AVD_FN_GetContextParameter];
  int rc = 0;
  for (size_t i = 0; i < sizeof(kCodecs) / sizeof(kCodecs[0]); i++) {
    uint32_t out[16] = {0};
    ParamEntry e = {.kind = 1, .function = kCodecs[i].function, .id = 0xb,
                    .out = out};
    ParamList l = {.count = 1, .entries = &e};
    int r = get ? get(s.drv, &l) : -1;
    printf("%-6s r=%d words:", kCodecs[i].name, r);
    for (int k = 0; k < 8; k++) printf(" %u", out[k]);
    printf("\n");
    if (r) rc = 2;
  }
  // The capability object's limit block, as checkCapabilityList reads it.
  const uint32_t* cap = *(const uint32_t* const*)((const uint8_t*)s.drv + 0x10);
  if (cap) {
    printf("limits at +0xb300 (u32 each):");
    for (int k = 0; k < 32; k++) printf("%s%u", k % 8 ? " " : "\n  ", cap[0x2cc0 + k]);
    printf("\n");
    printf("HEVC decode: widest %u (%u once the internal-app flag +0xb378, now %u, is set), tallest %u, "
           "area %u, smallest %ux%u; engine 8192x4352\n",
           cap[0x2cc8], cap[0x2cc9], ((const uint8_t*)cap)[0xb378], cap[0x2cca],
           cap[0x2cc1], cap[0x2cc6], cap[0x2cc7]);
    printf("H.264 decode: widest %u, tallest %u, area %u; engine 4096x4096\n",
           cap[0x2cc4], cap[0x2cc5], cap[0x2cc0]);
    printf("AV1 decode: widest %u, tallest %u, smallest %ux%u; engine 8192x4352\n",
           cap[0x2ccd], cap[0x2cce], cap[0x2ccb], cap[0x2ccc]);
    printf("encode (kind 0x20): H.264 %ux%u, HEVC %ux%u\n", cap[0x2cd4],
           cap[0x2cd5], cap[0x2cd6], cap[0x2cd7]);
  }
  probe_engine_caps(svc);
  if (ctx && cap) {
    ctx_round(&s, "as AppleGVA leaves it");
    DriverParam p = {.id = 0xff, .value = 1};
    DriverParamList pl = {.count = 1, .entries = &p};
    int r = ((SetDriverParameter_fn)s.accel->fn[AVD_FN_SetDriverParameter])(
        s.drv, &pl);
    printf("SetDriverParameter(0xff) -> %d, byte +0xb378 now %u\n", r,
           ((const uint8_t*)cap)[0xb378]);
    ctx_round(&s, "after 0xff");
  }
  vcn_session_close(&s);
  return rc;
}
