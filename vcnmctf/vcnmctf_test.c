// Unit tests for vcnmctf (temporal denoising PSNR gain, motion-compensated
// tracking without ghosting, scene-cut detection & adaptive RC hints).

#include "vcnmctf.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static CVPixelBufferRef make_nv12(size_t w, size_t h) {
  CVPixelBufferRef pb = NULL;
  assert(CVPixelBufferCreate(NULL, w, h,
                             kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                             NULL, &pb) == kCVReturnSuccess);
  return pb;
}

static uint32_t prng(uint32_t* s) {
  *s = *s * 1664525u + 1013904223u;
  return *s;
}

static double y_psnr(CVPixelBufferRef clean, CVPixelBufferRef test) {
  CVPixelBufferLockBaseAddress(clean, kCVPixelBufferLock_ReadOnly);
  CVPixelBufferLockBaseAddress(test, kCVPixelBufferLock_ReadOnly);
  size_t w = CVPixelBufferGetWidth(clean), h = CVPixelBufferGetHeight(clean);
  const uint8_t* a = (const uint8_t*)CVPixelBufferGetBaseAddressOfPlane(clean, 0);
  const uint8_t* b = (const uint8_t*)CVPixelBufferGetBaseAddressOfPlane(test, 0);
  size_t pa = CVPixelBufferGetBytesPerRowOfPlane(clean, 0);
  size_t pb = CVPixelBufferGetBytesPerRowOfPlane(test, 0);
  double sse = 0.0;
  for (size_t r = 0; r < h; r++) {
    for (size_t c = 0; c < w; c++) {
      double d = (double)a[r * pa + c] - (double)b[r * pb + c];
      sse += d * d;
    }
  }
  CVPixelBufferUnlockBaseAddress(test, kCVPixelBufferLock_ReadOnly);
  CVPixelBufferUnlockBaseAddress(clean, kCVPixelBufferLock_ReadOnly);
  double mse = sse / (double)(w * h);
  return mse > 0.0 ? 10.0 * log10(255.0 * 255.0 / mse) : 99.0;
}

static void fill_scene(CVPixelBufferRef pb, uint8_t baseY, int boxX, int boxY,
                       uint32_t* rng, int noiseAmp) {
  CVPixelBufferLockBaseAddress(pb, 0);
  size_t w = CVPixelBufferGetWidth(pb), h = CVPixelBufferGetHeight(pb);
  uint8_t* y = (uint8_t*)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
  size_t yp = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
  for (size_t r = 0; r < h; r++) {
    for (size_t c = 0; c < w; c++) {
      int v = (int)baseY;
      if ((int)c >= boxX && (int)c < boxX + 16 && (int)r >= boxY &&
          (int)r < boxY + 16) {
        v = 210;
      }
      if (noiseAmp > 0) {
        int n = (int)(prng(rng) % (uint32_t)(2 * noiseAmp + 1)) - noiseAmp;
        v += n;
      }
      if (v < 16) v = 16;
      if (v > 235) v = 235;
      y[r * yp + c] = (uint8_t)v;
    }
  }
  uint8_t* uv = (uint8_t*)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
  size_t uvp = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
  for (size_t r = 0; r < h / 2; r++) memset(uv + r * uvp, 128, w);
  CVPixelBufferUnlockBaseAddress(pb, 0);
}

int main(void) {
  const uint32_t w = 64, h = 64;
  VcnMctfConfig cfg;
  vcnmctf_config_init(&cfg, w, h);
  VcnMctf* m = NULL;
  assert(vcnmctf_create(&cfg, &m) == VCNMCTF_OK && m != NULL);
  printf("vcnmctf metal=%s\n", vcnmctf_is_metal_active(m) ? "yes" : "no");

  CVPixelBufferRef clean = make_nv12(w, h);
  CVPixelBufferRef noisy = make_nv12(w, h);
  CVPixelBufferRef out = make_nv12(w, h);
  uint32_t rng = 0xC0FFEEu;

  // 1. Static noisy sequence: temporal filter must improve PSNR significantly.
  fill_scene(clean, 100, 24, 24, &rng, 0);
  double rawPsnr = 0.0, filtPsnr = 0.0;
  VcnMctfStats st;
  for (int i = 0; i < 8; i++) {
    fill_scene(noisy, 100, 24, 24, &rng, 9);
    rawPsnr = y_psnr(clean, noisy);
    assert(vcnmctf_filter_nv12(m, noisy, out, &st) == VCNMCTF_OK);
    filtPsnr = y_psnr(clean, out);
  }
  printf("static noisy PSNR: raw=%.2f dB -> mctf=%.2f dB (scale=%.2f)\n",
         rawPsnr, filtPsnr, st.suggestedBitrateScale);
  assert(filtPsnr > rawPsnr + 3.0);
  assert(!st.sceneCut);
  assert(st.suggestedBitrateScale < 1.0f);

  // 2. Translating block (+2 px/frame): ME tracks block cleanly with high PSNR.
  vcnmctf_reset(m);
  fill_scene(clean, 80, 16, 20, &rng, 0);
  assert(vcnmctf_filter_nv12(m, clean, out, &st) == VCNMCTF_OK);
  fill_scene(clean, 80, 18, 20, &rng, 0);
  assert(vcnmctf_filter_nv12(m, clean, out, &st) == VCNMCTF_OK);
  double trackPsnr = y_psnr(clean, out);
  printf("motion-tracked PSNR: %.2f dB (motionRatio=%.2f)\n", trackPsnr,
         st.motionRatio);
  assert(trackPsnr > 45.0);
  assert(!st.sceneCut);

  // 3. Hard scene cut (bright scene -> dark scene): must detect cut & zero ghost.
  fill_scene(clean, 210, 4, 4, &rng, 0);
  assert(vcnmctf_filter_nv12(m, clean, out, &st) == VCNMCTF_OK);
  printf("scene-cut MAD=%.2f cut=%d forceIDR=%d scale=%.2f\n", st.meanBlockMad,
         st.sceneCut, st.forceKeyFrame, st.suggestedBitrateScale);
  assert(st.sceneCut && st.forceKeyFrame);
  assert(st.suggestedBitrateScale > 1.2f);
  assert(y_psnr(clean, out) > 90.0);

  CVPixelBufferRelease(clean);
  CVPixelBufferRelease(noisy);
  CVPixelBufferRelease(out);
  vcnmctf_destroy(m);
  printf("PASS vcnmctf_test\n");
  return 0;
}
