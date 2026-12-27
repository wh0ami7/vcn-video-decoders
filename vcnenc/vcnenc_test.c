// Host ASan/UBSan unit tests for vcnenc core and VTVideoEncoder plug-ins.

#define VCNENC_TESTING 1

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Stand-in CoreMedia / VideoToolbox SPI for host testing without registering
// real VideoToolbox sessions.
typedef const void* CMBaseClassID;
typedef struct OpaqueCMBaseObject* CMBaseObjectRef;
typedef struct OpaqueVTVideoEncoder* VTVideoEncoderRef;
typedef struct OpaqueVTEncoderSession* VTEncoderSessionRef;
typedef struct OpaqueVTEncoderFrame* VTEncoderFrameRef;

typedef struct {
  const void* vtable;
  uint8_t storage[64];
} FakeCMObj;

static int g_setAttrsCalls = 0;
static int g_emittedFrames = 0;
static OSStatus g_lastEmitStatus = noErr;
static size_t g_lastEmitBytes = 0;
static CMSampleBufferRef g_lastSample = NULL;

static OSStatus CMDerivedObjectCreate(CFAllocatorRef alloc, const void* vtable,
                                      CMBaseClassID cls, CMBaseObjectRef* out) {
  (void)alloc;
  (void)cls;
  FakeCMObj* o = (FakeCMObj*)calloc(1, sizeof(*o));
  if (!o) return kVTAllocationFailedErr;
  o->vtable = vtable;
  *out = (CMBaseObjectRef)o;
  return noErr;
}
static void* CMBaseObjectGetDerivedStorage(CMBaseObjectRef obj) {
  return ((FakeCMObj*)obj)->storage;
}
static CMBaseClassID VTVideoEncoderGetClassID(void) { return (CMBaseClassID)0x1; }
static CMBaseObjectRef VTVideoEncoderGetCMBaseObject(VTVideoEncoderRef enc) {
  return (CMBaseObjectRef)enc;
}
static OSStatus VTEncoderSessionSetPixelBufferAttributes(VTEncoderSessionRef s,
                                                         CFDictionaryRef d) {
  (void)s;
  assert(d != NULL);
  g_setAttrsCalls++;
  return noErr;
}
static OSStatus VTEncoderSessionEmitEncodedFrame(VTEncoderSessionRef s,
                                                 VTEncoderFrameRef f,
                                                 OSStatus status,
                                                 VTEncodeInfoFlags flags,
                                                 CMSampleBufferRef sbuf) {
  (void)s;
  (void)f;
  (void)flags;
  g_emittedFrames++;
  g_lastEmitStatus = status;
  if (g_lastSample) CFRelease(g_lastSample);
  g_lastSample = sbuf ? (CMSampleBufferRef)CFRetain(sbuf) : NULL;
  if (sbuf) {
    CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sbuf);
    g_lastEmitBytes = bb ? CMBlockBufferGetDataLength(bb) : 0;
  } else {
    g_lastEmitBytes = 0;
  }
  return noErr;
}

#include "vcnenc_h264.h"
#include "vtenc_plugin.h"

// ---- Mock VCN backend capturing every submitted IB --------------------------

typedef struct {
  int submitCount;
  int waitCount;
  uint32_t lastInstance;
  VcnChannelType lastChannel;
  uint32_t lastSlot;
  uint64_t lastFence;
  uint32_t lastIb[VCNENC_IB_CAPACITY_DW];
  size_t lastIbLen;
  uint8_t fakeAnnexB[16];
  bool destroyed;
} MockBackend;

static int mock_submit(void* ctx, uint32_t instance, VcnChannelType channel,
                       uint32_t slotIndex, const uint32_t* ibDwords,
                       size_t lenDw, uint64_t fenceSeq) {
  MockBackend* m = (MockBackend*)ctx;
  m->submitCount++;
  m->lastInstance = instance;
  m->lastChannel = channel;
  m->lastSlot = slotIndex;
  m->lastFence = fenceSeq;
  assert(lenDw <= VCNENC_IB_CAPACITY_DW);
  memcpy(m->lastIb, ibDwords, lenDw * sizeof(uint32_t));
  m->lastIbLen = lenDw;
  return 0;
}

static int mock_wait(void* ctx, uint32_t slotIndex, uint64_t fenceSeq,
                     const uint8_t** outBs, size_t* outBytes) {
  (void)slotIndex;
  (void)fenceSeq;
  MockBackend* m = (MockBackend*)ctx;
  m->waitCount++;
  m->fakeAnnexB[0] = 0;
  m->fakeAnnexB[1] = 0;
  m->fakeAnnexB[2] = 0;
  m->fakeAnnexB[3] = 1;
  m->fakeAnnexB[4] = 0x65;  // IDR NAL
  *outBs = m->fakeAnnexB;
  *outBytes = sizeof(m->fakeAnnexB);
  return 0;
}

static void mock_destroy(void* ctx) { ((MockBackend*)ctx)->destroyed = true; }

static VcnEncBackend make_backend(MockBackend* m, uint32_t pciId,
                                  bool requireArm) {
  VcnEncBackend b = {
      .pciDeviceId = pciId,
      .requireArming = requireArm,
      .ctx = m,
      .submitIb = mock_submit,
      .waitFence = mock_wait,
      .destroy = mock_destroy,
  };
  return b;
}

// Helper: find an IB packet by its type ID and return pointer to payload after
// [size, type].
static const uint32_t* find_ib_param(const uint32_t* ib, size_t lenDw,
                                     uint32_t paramId) {
  size_t i = 0;
  // Skip unified-queue header if present.
  if (lenDw >= 8 && ib[1] == VCN_IB_TYPE_SIGNATURE &&
      ib[5] == VCN_IB_TYPE_ENGINE_INFO) {
    i = 8;
  }
  while (i + 2 <= lenDw) {
    uint32_t sizeBytes = ib[i];
    uint32_t type = ib[i + 1];
    if (sizeBytes < 8 || (sizeBytes % 4) != 0) break;
    size_t dw = sizeBytes / 4u;
    if (i + dw > lenDw) break;
    if (type == paramId) return &ib[i + 2];
    i += dw;
  }
  return NULL;
}

// Walks the IB task by task; each TASK_INFO's size must be the sum of the
// packets from it to the next SESSION_INFO. Returns the number of tasks.
static int check_tasks(const uint32_t* ib, size_t lenDw) {
  size_t i = 0;
  if (lenDw >= 8 && ib[1] == VCN_IB_TYPE_SIGNATURE &&
      ib[5] == VCN_IB_TYPE_ENGINE_INFO)
    i = 8;
  int tasks = 0;
  uint32_t want = 0, got = 0;
  bool open = false;
  while (i + 2 <= lenDw && ib[i] >= 8 && ib[i] % 4 == 0) {
    uint32_t size = ib[i], id = ib[i + 1];
    if (id == RENCODE_IB_PARAM_SESSION_INFO) {
      if (open) assert(got == want);
      open = false;
    } else {
      if (id == RENCODE_IB_PARAM_TASK_INFO) {
        open = true;
        tasks++;
        want = ib[i + 2];
        got = 0;
      }
      assert(open);
      got += size;
    }
    i += size / 4;
  }
  if (open) assert(got == want);
  return tasks;
}

static bool has_ib_op(const uint32_t* ib, size_t lenDw, uint32_t opCode) {
  return find_ib_param(ib, lenDw, opCode) != NULL;
}

static void test_h264_llrc_and_dynamic_rc(void) {
  MockBackend m;
  memset(&m, 0, sizeof(m));
  VcnEncConfig cfg;
  vcnenc_config_init(&cfg, VCNENC_CODEC_H264, 1920, 1080);
  cfg.rcMode = VCNENC_RC_LLRC_CBR;
  cfg.targetBitrateBps = 6000000u;
  cfg.fpsNum = 60u;
  cfg.fpsDen = 1u;
  cfg.preset = VCNENC_PRESET_SPEED;

  VcnEncBackend b = make_backend(&m, 0x73BFu, false);
  VcnEnc* enc = NULL;
  assert(vcnenc_create(&cfg, &b, &enc) == VCNENC_OK);

  // LLRC must schedule on the LLQ channel.
  assert(vcnenc_active_lease(enc).channel == VCN_CHAN_ENC_LLQ);

  VcnEncFrameInput in;
  memset(&in, 0, sizeof(in));
  in.lumaGpuAddr = 0x10000000ULL;
  in.chromaGpuAddr = 0x10200000ULL;
  in.lumaPitchBytes = 1920u;
  in.chromaPitchBytes = 1920u;
  in.alignedHeight = 1088u;
  in.ptsValue = 0;
  in.ptsTimescale = 60;
  in.durValue = 1;
  in.durTimescale = 60;

  assert(vcnenc_submit_frame(enc, &in) == VCNENC_OK);
  assert(m.lastChannel == VCN_CHAN_ENC_LLQ);

  // Every task's TASK_INFO size is the sum of its packets, SESSION_INFO not
  // counted; the first IB has the begin task and the encode task.
  assert(check_tasks(m.lastIb, m.lastIbLen) == 2);
  const uint32_t* si =
      find_ib_param(m.lastIb, m.lastIbLen, RENCODE_IB_PARAM_SESSION_INFO);
  // No firmware version given: the one macOS loads, ENC 1.15 (vcnenc.c).
  assert(si && si[0] == 0x0001000Fu && si[3] == 0u);  // interface 1.15

  // RC_SESSION_INIT (CBR, buffer full), RC_LAYER_INIT (1-frame VBV = 100000
  // bits at 6 Mbps / 60 fps, Mesa's 8 fields), RC_PER_PICTURE (firmware below
  // 1.29: 7 fields, as Apple's Vcn3EncCommand sends; HRD on, no filler, no
  // skip), ENCODE_LATENCY 1 ms, SPEED op.
  const uint32_t* rcSess =
      find_ib_param(m.lastIb, m.lastIbLen, RENCODE_IB_PARAM_RATE_CONTROL_SESSION_INIT);
  assert(rcSess && rcSess[0] == RENCODE_RATE_CONTROL_METHOD_CBR &&
         rcSess[1] == 64u);

  const uint32_t* rcLayer =
      find_ib_param(m.lastIb, m.lastIbLen, RENCODE_IB_PARAM_RATE_CONTROL_LAYER_INIT);
  assert(rcLayer && rcLayer[-2] == 40u);  // 8 fields
  assert(rcLayer[0] == 6000000u && rcLayer[1] == 6000000u);
  assert(rcLayer[2] == 60u && rcLayer[3] == 1u);
  assert(rcLayer[4] == 100000u && rcLayer[5] == 100000u);
  assert(rcLayer[6] == 100000u && rcLayer[7] == 0u);

  assert(!find_ib_param(m.lastIb, m.lastIbLen,
                        RENCODE_IB_PARAM_RATE_CONTROL_PER_PICTURE_EX));
  const uint32_t* rcPic = find_ib_param(
      m.lastIb, m.lastIbLen, RENCODE_IB_PARAM_RATE_CONTROL_PER_PICTURE);
  assert(rcPic && rcPic[-2] == 36u);  // 7 fields
  assert(rcPic[4] == 0u);             // filler disabled for LLRC
  assert(rcPic[5] == 0u);             // skip disabled
  assert(rcPic[6] == 1u);             // enforce_hrd
  const uint32_t* lat =
      find_ib_param(m.lastIb, m.lastIbLen, RENCODE_IB_PARAM_ENCODE_LATENCY);
  assert(lat && lat[0] == 1000u);

  // H.264 picture: IDR, slice header template, both encode params.
  const uint32_t* ep =
      find_ib_param(m.lastIb, m.lastIbLen, RENCODE_IB_PARAM_ENCODE_PARAMS);
  assert(ep && ep[-2] == 52u && ep[0] == RENCODE_PICTURE_TYPE_I);
  assert(ep[9] == 0xFFFFFFFFu && ep[10] == 0u);  // no reference, rec slot 0
  const uint32_t* eph =
      find_ib_param(m.lastIb, m.lastIbLen, RENCODE_H264_IB_PARAM_ENCODE_PARAMS);
  assert(eph && eph[-2] == 80u && eph[1] == 0u && eph[17] == 1u);
  VcnSliceHeaderTemplate tmpl;
  assert(vcnenc_h264_slice_header_template(true, 0, 0, true, &tmpl));
  const uint32_t* sh =
      find_ib_param(m.lastIb, m.lastIbLen, RENCODE_IB_PARAM_SLICE_HEADER);
  assert(sh && sh[-2] == 200u && !memcmp(sh, tmpl.templ, sizeof(tmpl.templ)));
  const uint32_t* ctx = find_ib_param(m.lastIb, m.lastIbLen,
                                      RENCODE_IB_PARAM_ENCODE_CONTEXT_BUFFER);
  assert(ctx && ctx[-2] == 612u && ctx[5] == 2u);  // two reconstructed pictures
  assert(ctx[3] == 2048u && ctx[6] == 0u && ctx[8] == 2048u * 1088u * 3u / 2u);
  assert(vcnenc_context_buffer_bytes(enc) == 2048u * 1088u * 3u);

  assert(has_ib_op(m.lastIb, m.lastIbLen, RENCODE_IB_OP_INITIALIZE));
  assert(
      has_ib_op(m.lastIb, m.lastIbLen, RENCODE_IB_OP_SET_SPEED_ENCODING_MODE));
  assert(has_ib_op(m.lastIb, m.lastIbLen, RENCODE_IB_OP_ENCODE));

  // The parameter sets parse in CoreMedia (Apple's own H.264 parser).
  uint8_t sps[128], pps[32];
  size_t spsLen = 0, ppsLen = 0;
  assert(vcnenc_h264_parameter_sets(enc, sps, sizeof(sps), &spsLen, pps,
                                    sizeof(pps), &ppsLen));
  const uint8_t* sets[2] = {sps, pps};
  size_t sizes[2] = {spsLen, ppsLen};
  CMVideoFormatDescriptionRef fd = NULL;
  assert(CMVideoFormatDescriptionCreateFromH264ParameterSets(
             NULL, 2, sets, sizes, 4, &fd) == noErr);
  CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(fd);
  assert(dim.width == 1920 && dim.height == 1080);
  // and Apple's H.264 decoder opens a session on it (it checks the SPS, VUI
  // included, against what it decodes)
  VTDecompressionSessionRef ds = NULL;
  VTDecompressionOutputCallbackRecord cb = {NULL, NULL};
  OSStatus dst = VTDecompressionSessionCreate(NULL, fd, NULL, NULL, &cb, &ds);
  assert(dst == noErr && ds);
  VTDecompressionSessionInvalidate(ds);
  CFRelease(ds);
  CFRelease(fd);

  // A bitrate change mid-stream: the encode task carries RC_LAYER_INIT again,
  // with no INIT ops (as Mesa sends it), and the picture is a P picture
  // referring to the IDR.
  assert(vcnenc_set_bitrate(enc, 9000000u, 9000000u) == VCNENC_OK);
  in.ptsValue = 1;
  assert(vcnenc_submit_frame(enc, &in) == VCNENC_OK);
  assert(vcnenc_inflight_count(enc) == 2u);
  assert(!has_ib_op(m.lastIb, m.lastIbLen, RENCODE_IB_OP_INITIALIZE));
  assert(!has_ib_op(m.lastIb, m.lastIbLen, RENCODE_IB_OP_INIT_RC));
  assert(check_tasks(m.lastIb, m.lastIbLen) == 1);
  ep = find_ib_param(m.lastIb, m.lastIbLen, RENCODE_IB_PARAM_ENCODE_PARAMS);
  assert(ep && ep[0] == RENCODE_PICTURE_TYPE_P && ep[9] == 0u && ep[10] == 1u);
  eph =
      find_ib_param(m.lastIb, m.lastIbLen, RENCODE_H264_IB_PARAM_ENCODE_PARAMS);
  assert(eph && eph[1] == 2u && eph[3] == RENCODE_PICTURE_TYPE_I &&
         eph[6] == 0u);
  assert(vcnenc_h264_slice_header_template(false, 1, 0, true, &tmpl));
  sh = find_ib_param(m.lastIb, m.lastIbLen, RENCODE_IB_PARAM_SLICE_HEADER);
  assert(sh && !memcmp(sh, tmpl.templ, sizeof(tmpl.templ)));
  rcLayer = find_ib_param(m.lastIb, m.lastIbLen,
                          RENCODE_IB_PARAM_RATE_CONTROL_LAYER_INIT);
  assert(rcLayer && rcLayer[0] == 9000000u && rcLayer[4] == 150000u);

  // 3rd frame while 2 slots full returns BUSY.
  assert(vcnenc_submit_frame(enc, &in) == VCNENC_ERR_BUSY);

  // Drain both slots in submission order.
  VcnEncPacket p0, p1;
  assert(vcnenc_poll_complete(enc, &p0) == VCNENC_OK);
  assert(p0.frameNumber == 0u && p0.isKeyFrame && p0.slotIndex == 0u);
  assert(vcnenc_poll_complete(enc, &p1) == VCNENC_OK);
  assert(p1.frameNumber == 1u && !p1.isKeyFrame && p1.slotIndex == 1u);
  assert(vcnenc_inflight_count(enc) == 0u);

  // H.264 10-bit must be refused.
  cfg.tenBit = true;
  VcnEnc* bad = NULL;
  assert(vcnenc_create(&cfg, &b, &bad) == VCNENC_ERR_UNSUPPORTED);

  vcnenc_destroy(enc);
  assert(m.destroyed);
}

static void test_hevc10_gt4k_and_wake_recovery(void) {
  MockBackend m;
  memset(&m, 0, sizeof(m));
  VcnEncConfig cfg;
  vcnenc_config_init(&cfg, VCNENC_CODEC_HEVC, 5120, 2880);
  cfg.tenBit = true;
  cfg.hdrPqBt2020 = true;
  cfg.preset = VCNENC_PRESET_QUALITY;
  cfg.hevcDeblockCbQpOffset = -2;
  cfg.hevcDeblockCrQpOffset = 3;

  // VCN 2.0 (Navi 10) must reject >4096 wide encode.
  VcnEncBackend bN10 = make_backend(&m, 0x731Fu, false);
  VcnEnc* bad = NULL;
  assert(vcnenc_create(&cfg, &bN10, &bad) == VCNENC_ERR_UNSUPPORTED);

  // VCN 3.0 (Navi 21) accepts 5120x2880 (and 7680x4320) HEVC 10-bit P010.
  VcnEncBackend b = make_backend(&m, 0x73BFu, false);
  VcnEnc* enc = NULL;
  assert(vcnenc_create(&cfg, &b, &enc) == VCNENC_OK);
  assert(vcnenc_active_lease(enc).channel == VCN_CHAN_UNIFIED);

  VcnEncFrameInput in;
  memset(&in, 0, sizeof(in));
  in.lumaGpuAddr = 0x20000000ULL;
  in.chromaGpuAddr = 0x22000000ULL;
  in.lumaPitchBytes = 10240u;  // 5120 * 2 bytes (P010)
  in.chromaPitchBytes = 10240u;
  in.alignedHeight = 2880u;
  in.ptsValue = 0;
  in.ptsTimescale = 30;

  assert(vcnenc_submit_frame(enc, &in) == VCNENC_OK);
  // Verify unified-queue signature & checksum on submitted IB.
  assert(m.lastIb[1] == VCN_IB_TYPE_SIGNATURE);
  assert(m.lastIb[2] == vcn_uq_compute_checksum(&m.lastIb[4], m.lastIb[3]));

  // The IDs are VCN 2/3's (Mesa RENCODE_V2_IB_PARAM_*): feedback 0x15, not
  // VCN 1's 0x10 (intra refresh on VCN 2/3), context 0x11, not 0x0D (output
  // format on VCN 2/3).
  _Static_assert(RENCODE_IB_PARAM_DIRECT_OUTPUT_NALU == 0x0A, "nalu");
  _Static_assert(RENCODE_IB_PARAM_SLICE_HEADER == 0x0B, "slice header");
  _Static_assert(RENCODE_IB_PARAM_INPUT_FORMAT == 0x0C, "input format");
  _Static_assert(RENCODE_IB_PARAM_OUTPUT_FORMAT == 0x0D, "output format");
  _Static_assert(RENCODE_IB_PARAM_ENCODE_PARAMS == 0x0F, "encode params");
  _Static_assert(RENCODE_IB_PARAM_ENCODE_CONTEXT_BUFFER == 0x11, "context");
  _Static_assert(RENCODE_IB_PARAM_VIDEO_BITSTREAM_BUFFER == 0x12, "bitstream");
  _Static_assert(RENCODE_IB_PARAM_FEEDBACK_BUFFER == 0x15, "feedback");
  _Static_assert(RENCODE_COLOR_VOLUME_G2084_BT2020 == 514, "PQ BT.2020");
  _Static_assert(RENCODE_IB_OP_SET_QUALITY_ENCODING_MODE == 0x01000008,
                 "quality mode");
  assert(find_ib_param(m.lastIb, m.lastIbLen, 0x15u));
  assert(find_ib_param(m.lastIb, m.lastIbLen, 0x11u));
  assert(find_ib_param(m.lastIb, m.lastIbLen, 0x12u));
  assert(!find_ib_param(m.lastIb, m.lastIbLen, 0x20u));
  assert(!find_ib_param(m.lastIb, m.lastIbLen, 0x21u));
  assert(!find_ib_param(m.lastIb, m.lastIbLen, 0x22u));

  // Verify 10-bit P010 input/output formats & PQ/BT.2020 color volume.
  const uint32_t* inFmt =
      find_ib_param(m.lastIb, m.lastIbLen, RENCODE_IB_PARAM_INPUT_FORMAT);
  assert(inFmt);
  assert(inFmt[0] == RENCODE_COLOR_VOLUME_G2084_BT2020);
  assert(inFmt[5] == RENCODE_COLOR_BIT_DEPTH_10_BIT);
  assert(inFmt[6] == RENCODE_COLOR_PACKING_FORMAT_P010);

  const uint32_t* outFmt =
      find_ib_param(m.lastIb, m.lastIbLen, RENCODE_IB_PARAM_OUTPUT_FORMAT);
  assert(outFmt && outFmt[3] == RENCODE_COLOR_BIT_DEPTH_10_BIT);

  // Verify HEVC deblocking Cb/Cr QP offsets.
  const uint32_t* deblock = find_ib_param(
      m.lastIb, m.lastIbLen, RENCODE_HEVC_IB_PARAM_DEBLOCKING_FILTER);
  assert(deblock);
  assert(deblock[0] == 1u);
  assert((int32_t)deblock[4] == -2);
  assert((int32_t)deblock[5] == 3);
  assert(has_ib_op(m.lastIb, m.lastIbLen,
                   RENCODE_IB_OP_SET_QUALITY_ENCODING_MODE));

  VcnEncPacket pkt;
  assert(vcnenc_poll_complete(enc, &pkt) == VCNENC_OK);
  assert(pkt.isKeyFrame && !pkt.wasWakeRecovery);

  // Trigger wake -> next frame must force IDR + full session re-init!
  vcnenc_notify_wake(enc);
  in.ptsValue = 1;
  in.forceKeyFrame = false;
  assert(vcnenc_submit_frame(enc, &in) == VCNENC_OK);
  assert(has_ib_op(m.lastIb, m.lastIbLen, RENCODE_IB_OP_INITIALIZE));
  assert(vcnenc_poll_complete(enc, &pkt) == VCNENC_OK);
  assert(pkt.isKeyFrame && pkt.wasWakeRecovery);

  vcnenc_destroy(enc);
}

// An HEVC access unit as the firmware writes it: an AUD, then an IDR slice
// (IDR_W_RADL, 2-byte NAL header 26 01).
static const uint8_t kHevcAnnexB[] = {0, 0, 0, 1,    0x46, 0x01, 0x10, 0,
                                      0, 0, 1, 0x26, 0x01, 0xaf, 0x1c, 0x40};
static int hevc_wait(void* ctx, uint32_t slotIndex, uint64_t fenceSeq,
                     const uint8_t** outBs, size_t* outBytes) {
  (void)ctx, (void)slotIndex, (void)fenceSeq;
  *outBs = kHevcAnnexB;
  *outBytes = sizeof(kHevcAnnexB);
  return 0;
}

static void test_vt_plugin_lifecycle(void) {
  MockBackend m;
  memset(&m, 0, sizeof(m));
  VcnEncBackend b = make_backend(&m, 0x73BFu, false);
  b.waitFence = hevc_wait;

  VTVideoEncoderRef enc = NULL;
  assert(vtenc_create_common(VCNENC_CODEC_HEVC, kCMVideoCodecType_HEVC,
                             "Test HEVC VCN", kCMVideoCodecType_H264, NULL, &b,
                             &enc) == kVTCouldNotFindVideoEncoderErr);

  assert(vtenc_create_common(VCNENC_CODEC_HEVC, kCMVideoCodecType_HEVC,
                             "Test HEVC VCN", kCMVideoCodecType_HEVC, NULL, &b,
                             &enc) == noErr);
  assert(enc != NULL);

  FakeCMObj* fobj = (FakeCMObj*)enc;
  const VTVideoEncoderVTable* vt = (const VTVideoEncoderVTable*)fobj->vtable;

  // Check supported properties dictionary.
  CFDictionaryRef sup = NULL;
  assert(vt->encoderClass->copySupportedPropertyDictionary(enc, &sup) == noErr);
  assert(sup != NULL);
  assert(CFDictionaryContainsKey(
      sup, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder));
  assert(CFDictionaryContainsKey(
      sup, kVCNProp_EnableLowLatencyRateControl));
  assert(CFDictionaryContainsKey(sup, kVCNProp_DeblockCbQpOffset));
  CFRelease(sup);

  // Set HEVC Main10 + bitrate + deblocking offsets before beginSession/prepare.
  assert(vt->baseClass->setProperty((CMBaseObjectRef)enc,
                                    kVTCompressionPropertyKey_ProfileLevel,
                                    kVTProfileLevel_HEVC_Main10_AutoLevel) ==
         noErr);
  int32_t br = 12000000;
  CFNumberRef cfBr = CFNumberCreate(NULL, kCFNumberSInt32Type, &br);
  assert(vt->baseClass->setProperty((CMBaseObjectRef)enc,
                                    kVTCompressionPropertyKey_AverageBitRate,
                                    cfBr) == noErr);
  CFRelease(cfBr);

  // Hardware acceleration read-only property returns true.
  CFBooleanRef hw = NULL;
  assert(vt->baseClass->copyProperty(
             (CMBaseObjectRef)enc,
             kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
             NULL, &hw) == noErr);
  assert(hw == kCFBooleanTrue);

  // beginSession + prepareToEncodeFrames + encode 3 frames + completeFrames.
  g_setAttrsCalls = 0;
  g_emittedFrames = 0;
  assert(vt->encoderClass->beginSession(enc, (VTEncoderSessionRef)0x1234, NULL,
                                        NULL) == noErr);
  assert(g_setAttrsCalls == 1);
  assert(vt->encoderClass->prepareToEncodeFrames(enc) == noErr);

  CVPixelBufferRef pb = NULL;
  assert(CVPixelBufferCreate(NULL, 64, 64,
                             kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange,
                             NULL, &pb) == kCVReturnSuccess);
  for (int i = 0; i < 3; i++) {
    VTEncodeInfoFlags info = 0;
    assert(vt->encoderClass->encodeFrame(enc, (VTEncoderFrameRef)(uintptr_t)(i + 1),
                                         pb, NULL, &info, CMTimeMake(i, 30),
                                         CMTimeMake(1, 30)) == noErr);
    assert((info & kVTEncodeInfo_Asynchronous) != 0);
  }
  assert(vt->encoderClass->completeFrames(enc, kCMTimeInvalid) == noErr);
  assert(g_emittedFrames == 3);
  // the slice behind its length; the AUD stays out
  assert(g_lastEmitStatus == noErr && g_lastEmitBytes == 4 + 5);
  uint8_t hs[9];
  assert(CMBlockBufferCopyDataBytes(CMSampleBufferGetDataBuffer(g_lastSample),
                                    0, 9, hs) == noErr);
  static const uint8_t hwant[] = {0, 0, 0, 5, 0x26, 0x01, 0xaf, 0x1c, 0x40};
  assert(!memcmp(hs, hwant, 9));
  // hvcC from the encoder's VPS, SPS and PPS: CoreMedia parses them (Main10,
  // 1920x1080 shown, coded 1920x1088) and Apple's HEVC decoder opens a
  // session on them
  CMFormatDescriptionRef hfd = CMSampleBufferGetFormatDescription(g_lastSample);
  assert(hfd &&
         CMFormatDescriptionGetMediaSubType(hfd) == kCMVideoCodecType_HEVC);
  CMVideoDimensions hdim = CMVideoFormatDescriptionGetDimensions(hfd);
  assert(hdim.width == 1920 && hdim.height == 1080);
  size_t hcount = 0;
  int hlen = 0;
  assert(CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(
             hfd, 0, NULL, NULL, &hcount, &hlen) == noErr);
  assert(hcount == 3 && hlen == 4);
  VTDecompressionSessionRef hds = NULL;
  VTDecompressionOutputCallbackRecord hcb = {NULL, NULL};
  assert(VTDecompressionSessionCreate(NULL, hfd, NULL, NULL, &hcb, &hds) ==
         noErr);
  VTDecompressionSessionInvalidate(hds);
  CFRelease(hds);

  // Invalidate + finalize cleanly.
  assert(vt->baseClass->invalidate((CMBaseObjectRef)enc) == noErr);
  vt->baseClass->finalize((CMBaseObjectRef)enc);
  free(fobj);
  CVPixelBufferRelease(pb);
}

// H.264 through the plug-in: the samples carry an avcC format description
// made from the encoder's parameter sets, 4-byte length prefixes instead of
// start codes, no parameter sets inside, and P pictures are not sync samples.
static const uint8_t kAnnexB[] = {0, 0, 0, 1,    0x09, 0xf0,              // AUD
                                  0, 0, 0, 1,    0x67, 0x4d, 0x40, 0x28,  // SPS
                                  0, 0, 1, 0x68, 0xee,                    // PPS
                                  0, 0, 0, 1,    0x65, 0x88, 0x84, 0x00, 0x33,
                                  0, 0, 1, 0x41, 0x9a, 0x02, 0x00};  // 2 slices
static int h264_wait(void* ctx, uint32_t slotIndex, uint64_t fenceSeq,
                     const uint8_t** outBs, size_t* outBytes) {
  (void)ctx, (void)slotIndex, (void)fenceSeq;
  *outBs = kAnnexB;
  *outBytes = sizeof(kAnnexB);
  return 0;
}

static void test_h264_vt_samples(void) {
  MockBackend m;
  memset(&m, 0, sizeof(m));
  VcnEncBackend b = make_backend(&m, 0x73BFu, false);
  b.waitFence = h264_wait;
  VTVideoEncoderRef enc = NULL;
  assert(vtenc_create_common(VCNENC_CODEC_H264, kCMVideoCodecType_H264,
                             "Test H264 VCN", kCMVideoCodecType_H264, NULL, &b,
                             &enc) == noErr);
  FakeCMObj* fobj = (FakeCMObj*)enc;
  const VTVideoEncoderVTable* vt = (const VTVideoEncoderVTable*)fobj->vtable;
  assert(vt->encoderClass->beginSession(enc, (VTEncoderSessionRef)0x1234, NULL,
                                        NULL) == noErr);
  assert(vt->encoderClass->prepareToEncodeFrames(enc) == noErr);
  CVPixelBufferRef pb = NULL;
  assert(CVPixelBufferCreate(NULL, 64, 64,
                             kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                             NULL, &pb) == kCVReturnSuccess);
  for (int i = 0; i < 2; i++) {
    VTEncodeInfoFlags info = 0;
    assert(vt->encoderClass->encodeFrame(
               enc, (VTEncoderFrameRef)(uintptr_t)(i + 1), pb, NULL, &info,
               CMTimeMake(i, 30), CMTimeMake(1, 30)) == noErr);
    // drain each picture so that the sample checked is that picture's
    assert(vt->encoderClass->completeFrames(enc, kCMTimeInvalid) == noErr);
    assert(g_lastEmitStatus == noErr && g_lastSample);
    CMFormatDescriptionRef fd =
        CMSampleBufferGetFormatDescription(g_lastSample);
    assert(fd &&
           CMFormatDescriptionGetMediaSubType(fd) == kCMVideoCodecType_H264);
    CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(fd);
    assert(dim.width == 1920 && dim.height == 1080);  // the session's size
    size_t count = 0;
    int nalLen = 0;
    assert(CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
               fd, 0, NULL, NULL, &count, &nalLen) == noErr);
    assert(count == 2 && nalLen == 4);
    // the IDR slice and the P slice, each behind its length; the AUD, SPS
    // and PPS are not in the sample, and the zero byte after the last slice
    // is trailing_zero_8bits (7.4.1: no NAL unit ends in 0x00)
    static const uint8_t want[] = {0,    0, 0, 5, 0x65, 0x88, 0x84, 0x00,
                                   0x33, 0, 0, 0, 3,    0x41, 0x9a, 0x02};
    CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(g_lastSample);
    uint8_t got[sizeof(want)];
    assert(CMBlockBufferGetDataLength(bb) == sizeof(want));
    assert(CMBlockBufferCopyDataBytes(bb, 0, sizeof(want), got) == noErr);
    assert(!memcmp(got, want, sizeof(want)));
    CFArrayRef att =
        CMSampleBufferGetSampleAttachmentsArray(g_lastSample, false);
    CFDictionaryRef d =
        att && CFArrayGetCount(att) ? CFArrayGetValueAtIndex(att, 0) : NULL;
    bool notSync =
        d && CFDictionaryGetValue(d, kCMSampleAttachmentKey_NotSync) ==
                 kCFBooleanTrue;
    assert(notSync == (i != 0));  // the first picture is the IDR
  }
  assert(vt->baseClass->invalidate((CMBaseObjectRef)enc) == noErr);
  vt->baseClass->finalize((CMBaseObjectRef)enc);
  free(fobj);
  CVPixelBufferRelease(pb);
  if (g_lastSample) CFRelease(g_lastSample);
  g_lastSample = NULL;
}

static void test_heic_tile_encode_and_multipass_vbr(void) {
  // 1. Cleanroom two-pass stats & rate-distortion allocator checks.
  VcnEncMultiPassPlan plan;
  vcnenc_mp_plan_init(&plan);
  VcnEncPass1Record r0, r1, r2;
  vcnenc_mp_record_init(&r0, 0, true, false, 12000, 24, 0, 30, 1, 30);
  vcnenc_mp_record_init(&r1, 1, false, false, 4000, 26, 1, 30, 1, 30);
  vcnenc_mp_record_init(&r2, 2, false, true, 36000, 30, 2, 30, 1, 30);
  assert(vcnenc_mp_record_valid(&r0));
  assert(vcnenc_mp_record_valid(&r1));
  assert(vcnenc_mp_record_valid(&r2));
  // Corruption detection via checksum.
  VcnEncPass1Record corrupt = r2;
  corrupt.encodedBytes ^= 1u;
  assert(!vcnenc_mp_record_valid(&corrupt));

  assert(vcnenc_mp_plan_add(&plan, &r0));
  assert(vcnenc_mp_plan_add(&plan, &r1));
  assert(vcnenc_mp_plan_add(&plan, &r2));
  VcnEncPass2Decision d1, d2;
  assert(vcnenc_mp_plan_decide(&plan, 1, 8000000u, 12000000u, &d1));
  assert(vcnenc_mp_plan_decide(&plan, 2, 8000000u, 12000000u, &d2));
  assert(d2.targetBitrateBps > d1.targetBitrateBps);
  assert(d2.targetBitrateBps <= 12000000u);
  assert(d2.forceKeyFrame && !d1.forceKeyFrame);
  vcnenc_mp_plan_free(&plan);

  // 2. HEIC hardware tiled encode through VTVideoEncoderClass v3 slots.
  MockBackend m;
  memset(&m, 0, sizeof(m));
  VcnEncBackend b = make_backend(&m, 0x73BFu, false);
  VTVideoEncoderRef enc = NULL;
  assert(vtenc_create_common(VCNENC_CODEC_HEVC, kCMVideoCodecType_HEVC,
                             "Test HEIC Tile VCN", kCMVideoCodecType_HEVC, NULL,
                             &b, &enc) == noErr);
  FakeCMObj* fobj = (FakeCMObj*)enc;
  const VTVideoEncoderVTable* vt = (const VTVideoEncoderVTable*)fobj->vtable;
  assert(vt->encoderClass->version == 3u);
  assert(vt->encoderClass->prepareToEncodeTiles != NULL);
  assert(vt->encoderClass->encodeTile != NULL);
  assert(vt->encoderClass->completeTiles != NULL);

  CFDictionaryRef sup = NULL;
  assert(vt->encoderClass->copySupportedPropertyDictionary(enc, &sup) == noErr);
  assert(CFDictionaryContainsKey(sup, kVCNProp_TileEncoderSupported));
  assert(CFDictionaryContainsKey(sup, kVCNProp_MultiPassStorage));
  CFRelease(sup);

  g_emittedFrames = 0;
  assert(vt->encoderClass->beginSession(enc, (VTEncoderSessionRef)0x5678, NULL,
                                        NULL) == noErr);
  assert(vt->encoderClass->prepareToEncodeTiles(enc, true) == noErr);

  CVPixelBufferRef tilePb = NULL;
  assert(CVPixelBufferCreate(NULL, 512, 512,
                             kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                             NULL, &tilePb) == kCVReturnSuccess);
  for (int i = 0; i < 4; i++) {
    VTEncodeInfoFlags info = 0;
    assert(vt->encoderClass->encodeTile(
               enc, (VTEncoderFrameRef)(uintptr_t)(100 + i), tilePb, NULL,
               &info) == noErr);
  }
  assert(vt->encoderClass->completeTiles(enc) == noErr);
  assert(g_emittedFrames == 4);
  assert(vt->baseClass->invalidate((CMBaseObjectRef)enc) == noErr);
  vt->baseClass->finalize((CMBaseObjectRef)enc);
  free(fobj);

  // 3. End-to-end 2-pass VTMultiPassStorage round-trip via plugin properties.
  VTMultiPassStorageRef storage = NULL;
  assert(VTMultiPassStorageCreate(NULL, NULL, kCMTimeRangeInvalid, NULL,
                                  &storage) == noErr);
  assert(storage != NULL);
  memset(&m, 0, sizeof(m));
  b = make_backend(&m, 0x73BFu, false);
  enc = NULL;
  assert(vtenc_create_common(VCNENC_CODEC_HEVC, kCMVideoCodecType_HEVC,
                             "Test 2-Pass VCN", kCMVideoCodecType_HEVC, NULL,
                             &b, &enc) == noErr);
  fobj = (FakeCMObj*)enc;
  vt = (const VTVideoEncoderVTable*)fobj->vtable;
  assert(vt->baseClass->setProperty((CMBaseObjectRef)enc,
                                    kVCNProp_MultiPassStorage, storage) == noErr);
  assert(vt->encoderClass->beginSession(enc, (VTEncoderSessionRef)0x9999, NULL,
                                        NULL) == noErr);
  assert(vt->encoderClass->prepareToEncodeFrames(enc) == noErr);
  g_emittedFrames = 0;
  for (int i = 0; i < 3; i++) {
    VTEncodeInfoFlags info = 0;
    assert(vt->encoderClass->encodeFrame(
               enc, (VTEncoderFrameRef)(uintptr_t)(200 + i), tilePb, NULL,
               &info, CMTimeMake(i, 30), CMTimeMake(1, 30)) == noErr);
  }
  assert(vt->encoderClass->completeFrames(enc, kCMTimeInvalid) == noErr);
  assert(g_emittedFrames == 3);

  // Switch to Pass 2 and encode again using recorded pass-1 plan.
  int32_t pass2 = (int32_t)VCNENC_MP_PASS2;
  CFNumberRef cfP2 = CFNumberCreate(NULL, kCFNumberSInt32Type, &pass2);
  assert(vt->baseClass->setProperty((CMBaseObjectRef)enc,
                                    kVCNProp_MultiPassPhase, cfP2) == noErr);
  CFRelease(cfP2);
  for (int i = 0; i < 3; i++) {
    VTEncodeInfoFlags info = 0;
    assert(vt->encoderClass->encodeFrame(
               enc, (VTEncoderFrameRef)(uintptr_t)(300 + i), tilePb, NULL,
               &info, CMTimeMake(i, 30), CMTimeMake(1, 30)) == noErr);
  }
  assert(vt->encoderClass->completeFrames(enc, kCMTimeInvalid) == noErr);
  assert(g_emittedFrames == 6);

  assert(vt->baseClass->invalidate((CMBaseObjectRef)enc) == noErr);
  vt->baseClass->finalize((CMBaseObjectRef)enc);
  free(fobj);
  VTMultiPassStorageClose(storage);
  CFRelease(storage);
  CVPixelBufferRelease(tilePb);
}

static void test_qp_map_and_encode_statistics(void) {
  VcnEncConfig cfg;
  vcnenc_config_init(&cfg, VCNENC_CODEC_HEVC, 1920, 1080);

  uint32_t cols = 0, rows = 0, pitch = 0;
  uint32_t bytes = vcnenc_qp_map_grid(&cfg, &cols, &rows, &pitch);
  assert(cols == 30u && rows == 17u && pitch == 30u);
  assert(bytes == 30u * 17u * 4u);
  assert(vcnenc_stats_buffer_bytes(&cfg) >= sizeof(VcnEncStatsType0));
  assert(vcnenc_stats_buffer_bytes(&cfg) == 2048u);

  // H.264 uses 16x16 MB grid.
  VcnEncConfig h264Cfg;
  vcnenc_config_init(&h264Cfg, VCNENC_CODEC_H264, 1920, 1080);
  assert(vcnenc_qp_map_grid(&h264Cfg, &cols, &rows, &pitch) == 120u * 68u * 4u);
  assert(cols == 120u && rows == 68u && pitch == 120u);

  // Default IB: qp_map is zeroed NONE and encode statistics packet is omitted.
  MockBackend m;
  memset(&m, 0, sizeof(m));
  VcnEncBackend be = make_backend(&m, 0x73BFu, false);
  VcnEnc* enc = NULL;
  assert(vcnenc_create(&cfg, &be, &enc) == VCNENC_OK);
  VcnEncFrameInput in;
  memset(&in, 0, sizeof(in));
  in.lumaGpuAddr = 0x200000ULL;
  in.chromaGpuAddr = 0x400000ULL;
  in.lumaPitchBytes = 1920u;
  in.chromaPitchBytes = 1920u;
  in.alignedHeight = 1088u;
  in.ptsTimescale = 30;
  in.durValue = 1;
  in.durTimescale = 30;
  assert(vcnenc_submit_frame(enc, &in) == VCNENC_OK);
  assert(check_tasks(m.lastIb, m.lastIbLen) == 2);
  const uint32_t* qpP =
      find_ib_param(m.lastIb, m.lastIbLen, RENCODE_IB_PARAM_QP_MAP);
  assert(qpP && qpP[0] == RENCODE_QP_MAP_TYPE_NONE && qpP[1] == 0u &&
         qpP[2] == 0u && qpP[3] == 0u);
  assert(find_ib_param(m.lastIb, m.lastIbLen,
                       RENCODE_IB_PARAM_ENCODE_STATISTICS) == NULL);
  VcnEncPacket out;
  assert(vcnenc_poll_complete(enc, &out) == VCNENC_OK);
  vcnenc_destroy(enc);

  // Active QP map (DELTA) + Type 0 encode statistics.
  cfg.qpMapType = RENCODE_QP_MAP_TYPE_DELTA;
  cfg.qpMapGpuAddr = 0x00000012ABCD0000ULL;
  cfg.encodeStatsEnabled = true;
  memset(&m, 0, sizeof(m));
  assert(vcnenc_create(&cfg, &be, &enc) == VCNENC_OK);
  VcnEncBuffers bufs;
  assert(vcnenc_buffers(enc, &bufs));
  assert(bufs.stats[0] != 0u && bufs.stats[1] != bufs.stats[0]);
  assert(vcnenc_submit_frame(enc, &in) == VCNENC_OK);
  assert(check_tasks(m.lastIb, m.lastIbLen) == 2);
  qpP = find_ib_param(m.lastIb, m.lastIbLen, RENCODE_IB_PARAM_QP_MAP);
  assert(qpP && qpP[0] == RENCODE_QP_MAP_TYPE_DELTA);
  assert(qpP[1] == 0x00000012u && qpP[2] == 0xABCD0000u && qpP[3] == 30u);
  const uint32_t* stP =
      find_ib_param(m.lastIb, m.lastIbLen, RENCODE_IB_PARAM_ENCODE_STATISTICS);
  assert(stP && stP[0] == RENCODE_STATISTICS_TYPE_0);
  assert(stP[1] == (uint32_t)(bufs.stats[0] >> 32));
  assert(stP[2] == (uint32_t)(bufs.stats[0] & 0xFFFFFFFFu));
  // Runtime reject invalid / null-address QP map.
  assert(vcnenc_set_qp_map(enc, RENCODE_QP_MAP_TYPE_DELTA, 0u, 0u) ==
         VCNENC_ERR_INVALID_ARG);
  assert(vcnenc_set_qp_map(enc, 99u, 0x1000ULL, 0u) == VCNENC_ERR_INVALID_ARG);
  assert(vcnenc_set_qp_map(enc, RENCODE_QP_MAP_TYPE_NONE, 0u, 0u) == VCNENC_OK);
  assert(vcnenc_poll_complete(enc, &out) == VCNENC_OK);
  vcnenc_destroy(enc);
}

int main(void) {
  test_h264_llrc_and_dynamic_rc();
  test_hevc10_gt4k_and_wake_recovery();
  test_vt_plugin_lifecycle();
  test_h264_vt_samples();
  test_heic_tile_encode_and_multipass_vbr();
  test_qp_map_and_encode_statistics();
  printf("PASS vcnenc_test\n");
  return 0;
}
