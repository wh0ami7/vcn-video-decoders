// Host ASan/UBSan tests for Track 4 decoder polish:
//   1. vcncommon/vtpool.h compatibility checks & portrait AV1 pitch>=height
//      invariant + VideoToolbox pool fallback;
//   2. Expanded CopySupportedPropertyDictionary + RealTime / MinBufferCount;
//   3. AV1 tile decode (AVIF stills, startTileSession @ +0x3C, decodeTile @
//      +0x44): the picture lands in VideoToolbox's destination at the point
//      it gives, clipped to the buffer, and every tile is emitted once, also
//      when it fails (VideoToolbox waits for it otherwise).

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

// What the tile entries hand back to VideoToolbox.
static CFDictionaryRef g_tileAttrs = NULL;
OSStatus VTTileDecoderSessionSetTileDecodeRequirements(VTTileDecoderSession s,
                                                       CFDictionaryRef attrs,
                                                       CFDictionaryRef reqs) {
  (void)s;
  assert(reqs == NULL);
  if (g_tileAttrs) CFRelease(g_tileAttrs);
  g_tileAttrs = attrs ? CFRetain(attrs) : NULL;
  return noErr;
}
static int g_tileEmits = 0;
static OSStatus g_tileStatus = 0;
static VTTileDecoderFrame g_tileFrame = NULL;
static CVImageBufferRef g_tileImage = NULL;
OSStatus VTTileDecoderSessionEmitDecodedTile(VTTileDecoderSession s,
                                             VTTileDecoderFrame f, OSStatus st,
                                             VTDecodeInfoFlags fl,
                                             CVImageBufferRef img) {
  (void)s;
  (void)fl;
  g_tileEmits++;
  g_tileFrame = f;
  g_tileStatus = st;
  g_tileImage = img;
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

static void test_properties(void) {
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
  assert(!CFDictionaryContainsKey(sup, CFSTR("TileDecoderSupported")));
  CFRelease(sup);
  CFTypeRef tiles = NULL;
  assert(kBaseClass.copyProperty((CMBaseObjectRef)dec,
                                 CFSTR("TileDecoderSupported"), NULL,
                                 &tiles) == kVTPropertyNotSupportedErr);
  assert(tiles == NULL);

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

  kBaseClass.finalize((CMBaseObjectRef)dec);
  free(dec);
  CVPixelBufferRelease(g_fakePic);
  g_fakePic = NULL;
}

// ---- Tile decode ------------------------------------------------------------

static CVPixelBufferRef make_buffer(size_t w, size_t h, OSType f, int fill) {
  CVPixelBufferRef pb = NULL;
  assert(CVPixelBufferCreate(NULL, w, h, f, NULL, &pb) == kCVReturnSuccess);
  CVPixelBufferLockBaseAddress(pb, 0);
  for (size_t p = 0; p < 2; p++) {
    uint8_t* b = CVPixelBufferGetBaseAddressOfPlane(pb, p);
    size_t bpr = CVPixelBufferGetBytesPerRowOfPlane(pb, p);
    for (size_t y = 0; y < CVPixelBufferGetHeightOfPlane(pb, p); y++)
      for (size_t x = 0; x < bpr; x++)
        b[y * bpr + x] = fill < 0 ? (uint8_t)(x * 7 + y * 13 + p * 101) : fill;
  }
  CVPixelBufferUnlockBaseAddress(pb, 0);
  return pb;
}

// The picture's samples are in dst at (ox, oy), clipped to dst; every other
// byte of dst is still `fill`.
static void check_tile(CVPixelBufferRef pic, CVPixelBufferRef dst, size_t ox,
                       size_t oy, size_t bps, uint8_t fill) {
  CVPixelBufferLockBaseAddress(pic, kCVPixelBufferLock_ReadOnly);
  CVPixelBufferLockBaseAddress(dst, kCVPixelBufferLock_ReadOnly);
  for (size_t p = 0; p < 2; p++) {
    const uint8_t* s = CVPixelBufferGetBaseAddressOfPlane(pic, p);
    const uint8_t* d = CVPixelBufferGetBaseAddressOfPlane(dst, p);
    size_t sbpr = CVPixelBufferGetBytesPerRowOfPlane(pic, p),
           dbpr = CVPixelBufferGetBytesPerRowOfPlane(dst, p);
    size_t div = p ? 2 : 1, px = ox / div, py = oy / div;
    // Bytes of one row of the plane, and of the picture's rows within dst.
    size_t drow = CVPixelBufferGetWidthOfPlane(dst, p) * (p ? 2 : 1) * bps;
    size_t prow = CVPixelBufferGetWidthOfPlane(pic, p) * (p ? 2 : 1) * bps;
    size_t ph = CVPixelBufferGetHeightOfPlane(pic, p);
    size_t x0 = px * (p ? 2 : 1) * bps;
    for (size_t y = 0; y < CVPixelBufferGetHeightOfPlane(dst, p); y++)
      for (size_t x = 0; x < drow; x++) {
        bool in = y >= py && y < py + ph && x >= x0 && x < x0 + prow;
        uint8_t want = in ? s[(y - py) * sbpr + (x - x0)] : fill;
        assert(d[y * dbpr + x] == want);
      }
  }
  CVPixelBufferUnlockBaseAddress(dst, kCVPixelBufferLock_ReadOnly);
  CVPixelBufferUnlockBaseAddress(pic, kCVPixelBufferLock_ReadOnly);
}

static CMSampleBufferRef make_sample(uint8_t first) {
  uint8_t* data = malloc(16);
  memset(data, 0x12, 16);
  data[0] = first;
  CMBlockBufferRef bb = NULL;
  assert(CMBlockBufferCreateWithMemoryBlock(NULL, data, 16, kCFAllocatorMalloc,
                                            NULL, 0, 16, 0, &bb) == noErr);
  CMSampleBufferRef sb = NULL;
  size_t size = 16;
  assert(CMSampleBufferCreate(NULL, bb, true, NULL, NULL, NULL, 1, 0, NULL, 1,
                              &size, &sb) == noErr);
  CFRelease(bb);
  return sb;
}

static OSStatus decode_tile(VTVideoDecoderRef dec, CMSampleBufferRef sb,
                            CVPixelBufferRef dst, uint64_t x, uint64_t y) {
  g_tileEmits = 0;
  g_tileImage = NULL;
  g_tileFrame = NULL;
  VTDecodeInfoFlags info = 1;
  OSStatus r = kDecoderClass.decodeTile(dec, (VTTileDecoderFrame)0x77, sb, 0, 0,
                                        dst, x | y << 32, 0, &info);
  // One emit for the tile, of the destination it was given, with the status
  // decodeTile returns.
  assert(g_tileEmits == 1);
  assert(g_tileFrame == (VTTileDecoderFrame)0x77);
  assert(g_tileImage == dst);
  assert(g_tileStatus == r);
  assert(info == 0);
  return r;
}

static void test_tile_decode(void) {
  assert(kDecoderClass.version == 3);
  assert(kDecoderClass.startTileSession != NULL);
  assert(kDecoderClass.decodeTile != NULL);

  VTVideoDecoderRef dec = NULL;
  assert(AV1VCN_VTDecoder_CreateInstance(kCMVideoCodecType_AV1, NULL, &dec) ==
         noErr);
  CMVideoFormatDescriptionRef fmt = NULL;
  assert(CMVideoFormatDescriptionCreate(NULL, kCMVideoCodecType_AV1, 64, 48,
                                        NULL, &fmt) == noErr);
  assert(kDecoderClass.startTileSession(dec, (VTTileDecoderSession)0x55, fmt) ==
         noErr);
  // 8-bit 4:2:0 biplanar destinations, video range first for an image that
  // says nothing about its range.
  assert(g_tileAttrs != NULL);
  CFArrayRef formats =
      CFDictionaryGetValue(g_tileAttrs, kCVPixelBufferPixelFormatTypeKey);
  assert(formats && CFArrayGetCount(formats) == 2);
  OSType f0 = 0, f1 = 0;
  CFNumberGetValue(CFArrayGetValueAtIndex(formats, 0), kCFNumberSInt32Type,
                   &f0);
  CFNumberGetValue(CFArrayGetValueAtIndex(formats, 1), kCFNumberSInt32Type,
                   &f1);
  assert(f0 == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
  assert(f1 == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);

  g_fakePic =
      make_buffer(64, 48, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, -1);
  CMSampleBufferRef good = make_sample(0x12), bad = make_sample(0xFF);

  // Inside the canvas, into a full range buffer (same samples).
  CVPixelBufferRef dst = make_buffer(
      160, 96, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange, 0xEE);
  assert(decode_tile(dec, good, dst, 32, 16) == noErr);
  check_tile(g_fakePic, dst, 32, 16, 1, 0xEE);
  CVPixelBufferRelease(dst);

  // Past the right and bottom edges: clipped to the buffer.
  dst = make_buffer(100, 70, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                    0xEE);
  assert(decode_tile(dec, good, dst, 64, 40) == noErr);
  CVPixelBufferRef clip = NULL;  // the part of the picture that fits
  assert(CVPixelBufferCreate(NULL, 36, 30,
                             kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                             NULL, &clip) == kCVReturnSuccess);
  CVPixelBufferLockBaseAddress(clip, 0);
  CVPixelBufferLockBaseAddress(g_fakePic, kCVPixelBufferLock_ReadOnly);
  for (size_t p = 0; p < 2; p++)
    for (size_t y = 0; y < CVPixelBufferGetHeightOfPlane(clip, p); y++)
      memcpy((uint8_t*)CVPixelBufferGetBaseAddressOfPlane(clip, p) +
                 y * CVPixelBufferGetBytesPerRowOfPlane(clip, p),
             (uint8_t*)CVPixelBufferGetBaseAddressOfPlane(g_fakePic, p) +
                 y * CVPixelBufferGetBytesPerRowOfPlane(g_fakePic, p),
             36);
  CVPixelBufferUnlockBaseAddress(g_fakePic, kCVPixelBufferLock_ReadOnly);
  CVPixelBufferUnlockBaseAddress(clip, 0);
  check_tile(clip, dst, 64, 40, 1, 0xEE);
  CVPixelBufferRelease(clip);

  // Every failure is emitted too, and leaves the buffer as it was: a sample
  // the engine rejects, a corner off the chroma grid or outside the buffer,
  // a destination of another depth.
  CVPixelBufferRelease(dst);
  dst = make_buffer(100, 70, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                    0xEE);
  assert(decode_tile(dec, bad, dst, 0, 0) != noErr);
  assert(decode_tile(dec, good, dst, 1, 0) == kVTParameterErr);
  assert(decode_tile(dec, good, dst, 0, 3) == kVTParameterErr);
  assert(decode_tile(dec, good, dst, 100, 0) == kVTParameterErr);
  CVPixelBufferRef ten = make_buffer(
      64, 48, kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange, 0xEE);
  assert(decode_tile(dec, good, ten, 0, 0) ==
         kVTVideoDecoderUnsupportedDataFormatErr);
  CVPixelBufferRelease(ten);
  CVPixelBufferRef blank = make_buffer(
      100, 70, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 0xEE);
  CVPixelBufferLockBaseAddress(blank, kCVPixelBufferLock_ReadOnly);
  CVPixelBufferLockBaseAddress(dst, kCVPixelBufferLock_ReadOnly);
  for (size_t p = 0; p < 2; p++)
    assert(memcmp(CVPixelBufferGetBaseAddressOfPlane(blank, p),
                  CVPixelBufferGetBaseAddressOfPlane(dst, p),
                  CVPixelBufferGetBytesPerRowOfPlane(dst, p) *
                      CVPixelBufferGetHeightOfPlane(dst, p)) == 0);
  CVPixelBufferUnlockBaseAddress(dst, kCVPixelBufferLock_ReadOnly);
  CVPixelBufferUnlockBaseAddress(blank, kCVPixelBufferLock_ReadOnly);
  CVPixelBufferRelease(blank);
  CVPixelBufferRelease(dst);

  // A format the engine cannot decode is refused at the start, so
  // VideoToolbox takes the next decoder: 4:4:4 (profile 1) in av1C.
  const uint8_t av1C444[4] = {0x81, 0x20, 0x00, 0x00};
  CFDataRef cfg = CFDataCreate(NULL, av1C444, sizeof(av1C444));
  const void* ak[] = {CFSTR("av1C")};
  const void* av[] = {cfg};
  CFDictionaryRef atoms =
      CFDictionaryCreate(NULL, ak, av, 1, &kCFTypeDictionaryKeyCallBacks,
                         &kCFTypeDictionaryValueCallBacks);
  const void* ek[] = {
      kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms};
  const void* ev[] = {atoms};
  CFDictionaryRef ext =
      CFDictionaryCreate(NULL, ek, ev, 1, &kCFTypeDictionaryKeyCallBacks,
                         &kCFTypeDictionaryValueCallBacks);
  CMVideoFormatDescriptionRef fmt444 = NULL;
  assert(CMVideoFormatDescriptionCreate(NULL, kCMVideoCodecType_AV1, 64, 48,
                                        ext, &fmt444) == noErr);
  assert(
      kDecoderClass.startTileSession(dec, (VTTileDecoderSession)0x55, fmt444) ==
      kVTVideoDecoderUnsupportedDataFormatErr);
  CFRelease(fmt444);
  CFRelease(ext);
  CFRelease(atoms);
  CFRelease(cfg);

  CFRelease(good);
  CFRelease(bad);
  CFRelease(fmt);
  kBaseClass.finalize((CMBaseObjectRef)dec);
  free(dec);
  CVPixelBufferRelease(g_fakePic);
  g_fakePic = NULL;
  CFRelease(g_tileAttrs);
  g_tileAttrs = NULL;
}

int main(void) {
  test_vtpool_invariants();
  test_properties();
  test_tile_decode();
  printf("PASS pooltiletest\n");
  return 0;
}
