// Host ASan/UBSan tests for Track 4 decoder polish:
//   1. vcncommon/vtpool.h compatibility checks & portrait AV1 pitch>=height
//      invariant + VideoToolbox pool fallback;
//   2. Expanded CopySupportedPropertyDictionary + RealTime / MinBufferCount;
//   3. AVIF / tiled decode vtable slots (startTileSession @ +0x3C,
//      decodeTile @ +0x44) in vtav1/AV1VCNDecoder.c against a stand-in
//      VTTileDecoderSession.

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurface.h>
#include <VideoToolbox/VideoToolbox.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../vtav1/AV1VCNDecoder.c"

// ---- Stand-in CoreMedia / VideoToolbox / vcnav1 hooks -----------------------

OSStatus CMDerivedObjectCreate(CFAllocatorRef alloc, const void* vtable,
                               CMBaseClassID id, CMBaseObjectRef* out) {
  (void)alloc;
  (void)vtable;
  (void)id;
  *out = (CMBaseObjectRef)calloc(1, sizeof(Storage));
  return *out ? noErr : kVTAllocationFailedErr;
}
void* CMBaseObjectGetDerivedStorage(CMBaseObjectRef obj) { return obj; }
CMBaseClassID VTVideoDecoderGetClassID(void) { return NULL; }
CMBaseObjectRef VTVideoDecoderGetCMBaseObject(VTVideoDecoderRef dec) {
  return (CMBaseObjectRef)dec;
}
OSStatus VTDecoderSessionSetPixelBufferAttributes(VTVideoDecoderSession s,
                                                  CFDictionaryRef a) {
  (void)s;
  (void)a;
  return noErr;
}
static CVPixelBufferPoolRef g_mockVtPool = NULL;
CVPixelBufferPoolRef VTDecoderSessionGetPixelBufferPool(
    VTVideoDecoderSession s) {
  (void)s;
  return g_mockVtPool;
}
OSStatus VTDecoderSessionEmitDecodedFrame(VTVideoDecoderSession s,
                                          VTVideoDecoderFrame f, OSStatus st,
                                          VTDecodeInfoFlags fl,
                                          CVImageBufferRef img) {
  (void)s;
  (void)f;
  (void)st;
  (void)fl;
  (void)img;
  return noErr;
}

static int g_tileReqCalls = 0;
static int g_tileEmitCalls = 0;
static OSStatus g_lastTileStatus = noErr;
static bool g_lastTileHadImage = false;

OSStatus VTTileDecoderSessionSetTileDecodeRequirements(
    VTTileDecoderSession s, CFDictionaryRef req, CFDictionaryRef opt) {
  (void)s;
  (void)opt;
  assert(req != NULL);
  g_tileReqCalls++;
  return noErr;
}
OSStatus VTTileDecoderSessionEmitDecodedTile(VTTileDecoderSession s,
                                             VTTileDecoderFrame f, OSStatus st,
                                             VTDecodeInfoFlags fl,
                                             CVImageBufferRef img) {
  (void)s;
  (void)f;
  (void)fl;
  g_tileEmitCalls++;
  g_lastTileStatus = st;
  g_lastTileHadImage = (img != NULL);
  return noErr;
}

int vcnav1_gpu_armed = 0;
static CVPixelBufferRef g_fakePic = NULL;
struct VcnAV1 {
  int dummy;
};
VcnAV1* vcnav1_create(uint32_t w, uint32_t h, char* err, size_t n) {
  (void)w;
  (void)h;
  (void)err;
  (void)n;
  return (VcnAV1*)calloc(1, sizeof(VcnAV1));
}
void vcnav1_destroy(VcnAV1* d) { free(d); }
void vcnav1_set_global_surfaces(VcnAV1* d, bool on) {
  (void)d;
  (void)on;
}
int vcnav1_configure(VcnAV1* d, const uint8_t* o, size_t n) {
  (void)d;
  (void)o;
  (void)n;
  return 0;
}
const char* vcnav1_last_error(VcnAV1* d) {
  (void)d;
  return "";
}
unsigned vcnav1_firmware_errors(VcnAV1* d) {
  (void)d;
  return 0;
}
int vcnav1_failure(VcnAV1* d) {
  (void)d;
  return VCNAV1_FAIL_STREAM;
}
CVPixelBufferRef vcnav1_hidden_picture(VcnAV1* d) {
  (void)d;
  return NULL;
}
void vcnav1_color(VcnAV1* d, VcnColor* c) {
  (void)d;
  memset(c, 0, sizeof(*c));
}
CFDictionaryRef vcnav1_copy_pixel_buffer_attributes(uint32_t w, uint32_t h,
                                                    bool t) {
  int32_t iw = (int32_t)w, ih = (int32_t)h;
  int32_t pf = (int32_t)(t ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
                           : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
  CFNumberRef cfW = CFNumberCreate(NULL, kCFNumberSInt32Type, &iw);
  CFNumberRef cfH = CFNumberCreate(NULL, kCFNumberSInt32Type, &ih);
  CFNumberRef cfPf = CFNumberCreate(NULL, kCFNumberSInt32Type, &pf);
  const void* k[] = {kCVPixelBufferWidthKey, kCVPixelBufferHeightKey,
                     kCVPixelBufferPixelFormatTypeKey};
  const void* v[] = {cfW, cfH, cfPf};
  CFDictionaryRef d = CFDictionaryCreate(NULL, k, v, 3,
                                         &kCFTypeDictionaryKeyCallBacks,
                                         &kCFTypeDictionaryValueCallBacks);
  CFRelease(cfW);
  CFRelease(cfH);
  CFRelease(cfPf);
  return d;
}
int vcnav1_decode(VcnAV1* d, const uint8_t* tu, size_t size, int64_t tag,
                  VcnAV1OutputFn fn, void* ctx) {
  (void)d;
  if (!tu || size == 0 || tu[0] == 0xFF) return -1;
  fn(ctx, g_fakePic, NULL, tag);
  return 0;
}

static CVPixelBufferPoolRef make_pool(uint32_t w, uint32_t h, OSType fmt,
                                      uint32_t pitchAlign, bool ioSurf) {
  int32_t iw = (int32_t)w, ih = (int32_t)h, ifmt = (int32_t)fmt;
  int32_t ialign = (int32_t)pitchAlign;
  CFNumberRef cfW = CFNumberCreate(NULL, kCFNumberSInt32Type, &iw);
  CFNumberRef cfH = CFNumberCreate(NULL, kCFNumberSInt32Type, &ih);
  CFNumberRef cfF = CFNumberCreate(NULL, kCFNumberSInt32Type, &ifmt);
  CFNumberRef cfA = CFNumberCreate(NULL, kCFNumberSInt32Type, &ialign);
  CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(
      NULL, 0, &kCFTypeDictionaryKeyCallBacks,
      &kCFTypeDictionaryValueCallBacks);
  CFDictionarySetValue(attrs, kCVPixelBufferWidthKey, cfW);
  CFDictionarySetValue(attrs, kCVPixelBufferHeightKey, cfH);
  CFDictionarySetValue(attrs, kCVPixelBufferPixelFormatTypeKey, cfF);
  CFDictionarySetValue(attrs, kCVPixelBufferBytesPerRowAlignmentKey, cfA);
  if (ioSurf) {
    CFDictionaryRef io = CFDictionaryCreate(NULL, NULL, NULL, 0,
                                            &kCFTypeDictionaryKeyCallBacks,
                                            &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(attrs, kCVPixelBufferIOSurfacePropertiesKey, io);
    CFRelease(io);
  }
  CVPixelBufferPoolRef pool = NULL;
  CVReturn r = CVPixelBufferPoolCreate(NULL, NULL, attrs, &pool);
  assert(r == kCVReturnSuccess && pool != NULL);
  CFRelease(cfW);
  CFRelease(cfH);
  CFRelease(cfF);
  CFRelease(cfA);
  CFRelease(attrs);
  return pool;
}

static void test_vtpool_invariants(void) {
  // 1. Compatible 256B-aligned NV12 IOSurface pool -> accepted.
  CVPixelBufferPoolRef okPool =
      make_pool(512, 256, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 256,
                true);
  VcnPoolSpec spec = {
      .width = 512,
      .height = 256,
      .tenBit = false,
      .wantGlobal = false,
      .requirePortraitPitchGeHeight = true,
  };
  CVPixelBufferRef pb = vcn_pool_try_create_buffer(okPool, &spec);
  assert(pb != NULL);
  CVPixelBufferRelease(pb);

  // 2. Non-IOSurface pool -> rejected (falls back to internal pool).
  CVPixelBufferPoolRef noIoPool =
      make_pool(512, 256, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 256,
                false);
  assert(vcn_pool_try_create_buffer(noIoPool, &spec) == NULL);

  // 3. Wrong pixel format (10-bit requested vs 8-bit pool) -> rejected.
  VcnPoolSpec spec10 = spec;
  spec10.tenBit = true;
  assert(vcn_pool_try_create_buffer(okPool, &spec10) == NULL);

  // 4. Portrait AV1 invariant: 256x512 with pitch=256 < alignedHeight=512 ->
  // MUST be rejected when requirePortraitPitchGeHeight is true, accepted when
  // false (VP9).
  CVPixelBufferPoolRef portraitPool =
      make_pool(256, 512, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 256,
                true);
  VcnPoolSpec av1Portrait = {
      .width = 256,
      .height = 512,
      .tenBit = false,
      .wantGlobal = false,
      .requirePortraitPitchGeHeight = true,
  };
  assert(vcn_pool_try_create_buffer(portraitPool, &av1Portrait) == NULL);
  VcnPoolSpec vp9Portrait = av1Portrait;
  vp9Portrait.requirePortraitPitchGeHeight = false;
  pb = vcn_pool_try_create_buffer(portraitPool, &vp9Portrait);
  assert(pb != NULL);
  CVPixelBufferRelease(pb);

  CVPixelBufferPoolRelease(okPool);
  CVPixelBufferPoolRelease(noIoPool);
  CVPixelBufferPoolRelease(portraitPool);
}

static void test_properties_and_avif_tile_decode(void) {
  assert(CVPixelBufferCreate(NULL, 64, 64,
                             kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                             NULL, &g_fakePic) == kCVReturnSuccess);

  VTVideoDecoderRef dec = NULL;
  assert(AV1VCN_VTDecoder_CreateInstance(kCMVideoCodecType_AV1, NULL, &dec) ==
         noErr);
  assert(dec != NULL);

  // Verify enhanced CopySupportedPropertyDictionary.
  CFDictionaryRef sup = NULL;
  assert(kDecoderClass.copySupportedPropertyDictionary(dec, &sup) == noErr);
  assert(sup != NULL);
  assert(CFDictionaryContainsKey(
      sup, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder));
  assert(CFDictionaryContainsKey(sup, kVTDecompressionPropertyKey_RealTime));
  assert(CFDictionaryContainsKey(
      sup, kVTDecompressionPropertyKey_OutputPoolRequestedMinimumBufferCount));
  assert(CFDictionaryContainsKey(sup, CFSTR("TileDecoderSupported")));
  CFRelease(sup);

  // Set/copy RealTime & OutputPoolRequestedMinimumBufferCount.
  assert(kBaseClass.setProperty((CMBaseObjectRef)dec,
                                kVTDecompressionPropertyKey_RealTime,
                                kCFBooleanTrue) == noErr);
  CFBooleanRef rtVal = NULL;
  assert(kBaseClass.copyProperty((CMBaseObjectRef)dec,
                                 kVTDecompressionPropertyKey_RealTime, NULL,
                                 &rtVal) == noErr);
  assert(rtVal == kCFBooleanTrue);
  CFRelease(rtVal);

  int32_t minBufs = 6;
  CFNumberRef cfMin = CFNumberCreate(NULL, kCFNumberSInt32Type, &minBufs);
  assert(kBaseClass.setProperty(
             (CMBaseObjectRef)dec,
             kVTDecompressionPropertyKey_OutputPoolRequestedMinimumBufferCount,
             cfMin) == noErr);
  CFRelease(cfMin);
  CFNumberRef gotMin = NULL;
  assert(kBaseClass.copyProperty(
             (CMBaseObjectRef)dec,
             kVTDecompressionPropertyKey_OutputPoolRequestedMinimumBufferCount,
             NULL, &gotMin) == noErr);
  int32_t gotInt = 0;
  assert(CFNumberGetValue(gotMin, kCFNumberSInt32Type, &gotInt) && gotInt == 6);
  CFRelease(gotMin);

  // Start AVIF tile session via vtable slot +0x3C.
  CMVideoFormatDescriptionRef fmt = NULL;
  assert(CMVideoFormatDescriptionCreate(NULL, kCMVideoCodecType_AV1, 512, 512,
                                        NULL, &fmt) == noErr);
  g_tileReqCalls = 0;
  g_tileEmitCalls = 0;
  assert(kDecoderClass.startTileSession(dec, (VTTileDecoderSession)0x5678,
                                        fmt) == noErr);
  assert(g_tileReqCalls == 1);

  // Decode a valid tile slice at offset 4, length 8.
  uint8_t tileBytes[16] = {0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 0, 0, 0, 0};
  CMBlockBufferRef bb = NULL;
  assert(CMBlockBufferCreateWithMemoryBlock(
             NULL, tileBytes, sizeof(tileBytes), kCFAllocatorNull, NULL, 0,
             sizeof(tileBytes), 0, &bb) == noErr);
  VTDecodeInfoFlags info = 0;
  assert(kDecoderClass.decodeTile(dec, (VTTileDecoderFrame)0x1, bb, 4, 8, NULL,
                                  NULL, 0, &info) == noErr);
  assert(g_tileEmitCalls == 1 && g_lastTileStatus == noErr && g_lastTileHadImage);

  // Out-of-bounds offset/length rejected cleanly before touching decoder.
  assert(kDecoderClass.decodeTile(dec, (VTTileDecoderFrame)0x2, bb, 12, 8, NULL,
                                  NULL, 0, &info) == kVTVideoDecoderBadDataErr);
  assert(g_tileEmitCalls == 1);

  // Invalidate -> subsequent decodeTile refused.
  assert(kBaseClass.invalidate((CMBaseObjectRef)dec) == noErr);
  assert(kDecoderClass.decodeTile(dec, (VTTileDecoderFrame)0x3, bb, 4, 8, NULL,
                                  NULL, 0, &info) == kVTInvalidSessionErr);
  assert(g_tileEmitCalls == 1);

  kBaseClass.finalize((CMBaseObjectRef)dec);
  free(dec);
  CFRelease(bb);
  CFRelease(fmt);
  CVPixelBufferRelease(g_fakePic);
  g_fakePic = NULL;
}

int main(void) {
  test_vtpool_invariants();
  test_properties_and_avif_tile_decode();
  printf("PASS pooltiletest\n");
  return 0;
}
