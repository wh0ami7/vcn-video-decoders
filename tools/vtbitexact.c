// vtbitexact: a stream for a bit-exact check of VideoToolbox's hardware
// H.264 / HEVC decoder against a CPU decoder (tools/diag/bitexact.py).
//
//   vtbitexact h264|hevc WIDTH HEIGHT FRAMES [-10] OUT.bit OUT.md5
//
// Encodes FRAMES pictures with the hardware encoder (no frame reordering, so
// decode order is display order), writes them as an Annex B elementary stream
// to OUT.bit, decodes the same samples with a hardware decoder required and
// writes one MD5 per decoded picture to OUT.md5: the Y, U and V planes as
// I420, 8-bit as bytes, 10-bit (-10, HEVC Main10, P010) as 16-bit
// little-endian samples. Exit 0 when every picture was encoded and decoded on
// the hardware, 2 otherwise. It opens the GPU.
#include <CommonCrypto/CommonDigest.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { kMaxFrames = 240 };

typedef struct {
  CMSampleBufferRef s[kMaxFrames];
  int n, err;
} Enc;

static void enc_cb(void* r, void* f, OSStatus st, VTEncodeInfoFlags fl,
                   CMSampleBufferRef sb) {
  (void)f, (void)fl;
  Enc* e = r;
  if (st || !sb) {
    e->err++;
    return;
  }
  if (e->n < kMaxFrames) e->s[e->n++] = (CMSampleBufferRef)CFRetain(sb);
}

typedef struct {
  FILE* md5;
  int ten, frames, err, sw;
} Dec;

static void dec_cb(void* r, void* f, OSStatus st, VTDecodeInfoFlags fl,
                   CVImageBufferRef img, CMTime pts, CMTime dur) {
  (void)f, (void)fl, (void)pts, (void)dur;
  Dec* d = r;
  if (st || !img) {
    d->err++;
    return;
  }
  CVPixelBufferLockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
  size_t w = CVPixelBufferGetWidth(img), h = CVPixelBufferGetHeight(img);
  CC_MD5_CTX m;
  CC_MD5_Init(&m);
  const uint8_t* y = CVPixelBufferGetBaseAddressOfPlane(img, 0);
  const uint8_t* uv = CVPixelBufferGetBaseAddressOfPlane(img, 1);
  size_t ys = CVPixelBufferGetBytesPerRowOfPlane(img, 0),
         uvs = CVPixelBufferGetBytesPerRowOfPlane(img, 1);
  size_t cw = (w + 1) / 2, ch = (h + 1) / 2;
  uint8_t* row = malloc(w * 2 + 16);
  for (size_t r = 0; r < h; r++) {
    if (!d->ten) {
      CC_MD5_Update(&m, y + r * ys, (CC_LONG)w);
    } else {
      const uint16_t* p = (const uint16_t*)(y + r * ys);
      for (size_t x = 0; x < w; x++) {
        uint16_t v = p[x] >> 6;
        row[2 * x] = v & 0xff;
        row[2 * x + 1] = v >> 8;
      }
      CC_MD5_Update(&m, row, (CC_LONG)(w * 2));
    }
  }
  for (int plane = 0; plane < 2; plane++)
    for (size_t r = 0; r < ch; r++) {
      if (!d->ten) {
        const uint8_t* p = uv + r * uvs;
        for (size_t x = 0; x < cw; x++) row[x] = p[2 * x + plane];
        CC_MD5_Update(&m, row, (CC_LONG)cw);
      } else {
        const uint16_t* p = (const uint16_t*)(uv + r * uvs);
        for (size_t x = 0; x < cw; x++) {
          uint16_t v = p[2 * x + plane] >> 6;
          row[2 * x] = v & 0xff;
          row[2 * x + 1] = v >> 8;
        }
        CC_MD5_Update(&m, row, (CC_LONG)(cw * 2));
      }
    }
  free(row);
  CVPixelBufferUnlockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
  uint8_t dg[16];
  CC_MD5_Final(dg, &m);
  for (int i = 0; i < 16; i++) fprintf(d->md5, "%02x", dg[i]);
  fprintf(d->md5, "\n");
  d->frames++;
}

// A picture with detail the encoder has to spend bits on: moving gradients,
// a checker that changes every frame and a little pseudo-random texture.
static CVPixelBufferRef make(int w, int h, int ten, int i) {
  CVPixelBufferRef pb = NULL;
  OSType pf = ten ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
                  : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
  const void* k[] = {kCVPixelBufferIOSurfacePropertiesKey};
  CFDictionaryRef empty =
      CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks,
                         &kCFTypeDictionaryValueCallBacks);
  const void* v[] = {empty};
  CFDictionaryRef attrs = CFDictionaryCreate(
      NULL, k, v, 1, &kCFTypeDictionaryKeyCallBacks,
      &kCFTypeDictionaryValueCallBacks);
  CVPixelBufferCreate(NULL, (size_t)w, (size_t)h, pf, attrs, &pb);
  CFRelease(attrs);
  CFRelease(empty);
  if (!pb) return NULL;
  CVPixelBufferLockBaseAddress(pb, 0);
  uint32_t seed = 0x9e3779b9u * (uint32_t)(i + 1);
  for (int p = 0; p < 2; p++) {
    size_t pw = CVPixelBufferGetWidthOfPlane(pb, p) * (p ? 2 : 1),
           ph = CVPixelBufferGetHeightOfPlane(pb, p),
           bpr = CVPixelBufferGetBytesPerRowOfPlane(pb, p);
    uint8_t* base = CVPixelBufferGetBaseAddressOfPlane(pb, p);
    for (size_t yy = 0; yy < ph; yy++)
      for (size_t x = 0; x < pw; x++) {
        seed = seed * 1664525u + 1013904223u;
        unsigned g = (unsigned)((x + (size_t)i * 6) * 160 / (pw ? pw : 1) +
                                yy * 60 / (ph ? ph : 1));
        unsigned c = (((x >> 5) + (yy >> 5) + (size_t)i) & 1) ? 24 : 0;
        unsigned val = (p ? 96 + (g >> 2) + (x & 1) * 30 : 40 + g + c) +
                       ((seed >> 28) & 3);
        if (ten)
          ((uint16_t*)(base + yy * bpr))[x] = (uint16_t)((val * 4 + 1) << 6);
        else
          base[yy * bpr + x] = (uint8_t)(val > 235 ? 235 : val);
      }
  }
  CVPixelBufferUnlockBaseAddress(pb, 0);
  return pb;
}

static void put_nal(FILE* f, const uint8_t* p, size_t n) {
  static const uint8_t sc[] = {0, 0, 0, 1};
  fwrite(sc, 1, 4, f);
  fwrite(p, 1, n, f);
}

int main(int argc, char** argv) {
  int ten = 0, a = 1;
  if (argc != 7 && argc != 8) goto usage;
  int hevc = !strcmp(argv[1], "hevc");
  if (!hevc && strcmp(argv[1], "h264")) goto usage;
  int w = atoi(argv[2]), h = atoi(argv[3]), frames = atoi(argv[4]);
  a = 5;
  if (argc == 8) {
    if (strcmp(argv[5], "-10") || !hevc) goto usage;
    ten = 1;
    a = 6;
  }
  if (w < 64 || h < 64 || w > 8192 || h > 8192 || frames < 1 ||
      frames > kMaxFrames)
    goto usage;
  FILE* bit = fopen(argv[a], "wb");
  FILE* md5 = fopen(argv[a + 1], "w");
  if (!bit || !md5) {
    perror("output");
    return 1;
  }

  CMVideoCodecType codec = hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264;
  CFMutableDictionaryRef espec = CFDictionaryCreateMutable(
      NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CFDictionarySetValue(
      espec, kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder,
      kCFBooleanTrue);
  Enc e = {.n = 0};
  VTCompressionSessionRef es = NULL;
  OSStatus st = VTCompressionSessionCreate(NULL, w, h, codec, espec, NULL, NULL,
                                           enc_cb, &e, &es);
  CFRelease(espec);
  if (st || !es) {
    fprintf(stderr, "encoder session %d\n", (int)st);
    return 2;
  }
  VTSessionSetProperty(es, kVTCompressionPropertyKey_AllowFrameReordering,
                       kCFBooleanFalse);
  VTSessionSetProperty(es, kVTCompressionPropertyKey_RealTime, kCFBooleanFalse);
  if (ten)
    VTSessionSetProperty(es, kVTCompressionPropertyKey_ProfileLevel,
                         kVTProfileLevel_HEVC_Main10_AutoLevel);
  int gop = 30;
  CFNumberRef g = CFNumberCreate(NULL, kCFNumberIntType, &gop);
  VTSessionSetProperty(es, kVTCompressionPropertyKey_MaxKeyFrameInterval, g);
  CFRelease(g);
  for (int i = 0; i < frames; i++) {
    CVPixelBufferRef pb = make(w, h, ten, i);
    if (!pb ||
        VTCompressionSessionEncodeFrame(es, pb, CMTimeMake(i, 30),
                                        CMTimeMake(1, 30), NULL, NULL, NULL))
      e.err++;
    if (pb) CVPixelBufferRelease(pb);
  }
  VTCompressionSessionCompleteFrames(es, kCMTimeInvalid);
  VTCompressionSessionInvalidate(es);
  CFRelease(es);
  if (e.n != frames || e.err) {
    fprintf(stderr, "encoded %d of %d (%d errors)\n", e.n, frames, e.err);
    return 2;
  }

  // Annex B: the parameter sets, then every sample's NAL units.
  CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(e.s[0]);
  size_t count = 0;
  int nalLen = 4;
  if (hevc)
    CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fd, 0, NULL, NULL, &count,
                                                       &nalLen);
  else
    CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fd, 0, NULL, NULL, &count,
                                                       &nalLen);
  for (size_t i = 0; i < count; i++) {
    const uint8_t* p = NULL;
    size_t n = 0;
    if (hevc)
      CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fd, i, &p, &n, NULL,
                                                         NULL);
    else
      CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fd, i, &p, &n, NULL,
                                                         NULL);
    if (p) put_nal(bit, p, n);
  }
  for (int i = 0; i < e.n; i++) {
    CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(e.s[i]);
    size_t len = CMBlockBufferGetDataLength(bb);
    uint8_t* buf = malloc(len);
    CMBlockBufferCopyDataBytes(bb, 0, len, buf);
    for (size_t o = 0; o + (size_t)nalLen <= len;) {
      size_t n = 0;
      for (int k = 0; k < nalLen; k++) n = n << 8 | buf[o + (size_t)k];
      o += (size_t)nalLen;
      if (o + n > len) break;
      put_nal(bit, buf + o, n);
      o += n;
    }
    free(buf);
  }
  fclose(bit);

  // Decode the same samples, a hardware decoder required.
  CFMutableDictionaryRef dspec = CFDictionaryCreateMutable(
      NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CFDictionarySetValue(
      dspec, kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder,
      kCFBooleanTrue);
  int pfv = ten ? (int)kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
                : (int)kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
  CFNumberRef pfn = CFNumberCreate(NULL, kCFNumberIntType, &pfv);
  const void* ak[] = {kCVPixelBufferPixelFormatTypeKey};
  const void* av[] = {pfn};
  CFDictionaryRef dattrs = CFDictionaryCreate(
      NULL, ak, av, 1, &kCFTypeDictionaryKeyCallBacks,
      &kCFTypeDictionaryValueCallBacks);
  CFRelease(pfn);
  Dec d = {.md5 = md5, .ten = ten};
  VTDecompressionOutputCallbackRecord cb = {dec_cb, &d};
  VTDecompressionSessionRef ds = NULL;
  st = VTDecompressionSessionCreate(NULL, (CMVideoFormatDescriptionRef)fd, dspec,
                                    dattrs, &cb, &ds);
  CFRelease(dspec);
  CFRelease(dattrs);
  if (st || !ds) {
    fprintf(stderr, "hardware decoder session %d\n", (int)st);
    return 2;
  }
  CFBooleanRef hw = NULL;
  VTSessionCopyProperty(
      ds, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL,
      &hw);
  for (int i = 0; i < e.n; i++)
    if (VTDecompressionSessionDecodeFrame(ds, e.s[i], 0, NULL, NULL)) d.err++;
  VTDecompressionSessionWaitForAsynchronousFrames(ds);
  VTDecompressionSessionInvalidate(ds);
  CFRelease(ds);
  fclose(md5);
  printf("%s %dx%d%s: encoded %d, decoded %d on %s, %d errors\n", argv[1], w, h,
         ten ? " 10-bit" : "", e.n, d.frames,
         hw == kCFBooleanTrue ? "hardware" : "SOFTWARE", d.err);
  for (int i = 0; i < e.n; i++) CFRelease(e.s[i]);
  return hw == kCFBooleanTrue && d.frames == frames && !d.err ? 0 : 2;
usage:
  fprintf(stderr,
          "usage: vtbitexact h264|hevc WIDTH HEIGHT FRAMES [-10] OUT.bit "
          "OUT.md5\nIt opens the GPU.\n");
  return 1;
}
