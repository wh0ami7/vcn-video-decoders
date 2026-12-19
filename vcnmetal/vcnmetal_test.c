// Unit tests for vcnmetal (NV12/P010 -> BGRA, portrait stride unpadding,
// luma hash noise determinism & restricted-range clipping; the noise is not
// AV1 film grain).

#include "vcnmetal.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static CVPixelBufferRef make_pb(size_t w, size_t h, OSType pf, size_t bprAlign) {
  CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(
      NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  if (bprAlign > 0) {
    int32_t a = (int32_t)bprAlign;
    CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt32Type, &a);
    CFDictionarySetValue(attrs, kCVPixelBufferBytesPerRowAlignmentKey, n);
    CFRelease(n);
  }
  CVPixelBufferRef pb = NULL;
  CVReturn r = CVPixelBufferCreate(NULL, w, h, pf, attrs, &pb);
  CFRelease(attrs);
  assert(r == kCVReturnSuccess && pb != NULL);
  return pb;
}

static void fill_nv12(CVPixelBufferRef pb, uint8_t y, uint8_t cb, uint8_t cr) {
  CVPixelBufferLockBaseAddress(pb, 0);
  size_t w = CVPixelBufferGetWidth(pb);
  size_t h = CVPixelBufferGetHeight(pb);
  uint8_t* yb = (uint8_t*)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
  size_t yp = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
  for (size_t r = 0; r < h; r++) memset(yb + r * yp, y, w);
  uint8_t* uvb = (uint8_t*)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
  size_t uvp = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
  for (size_t r = 0; r < h / 2; r++) {
    for (size_t c = 0; c < w / 2; c++) {
      uvb[r * uvp + c * 2] = cb;
      uvb[r * uvp + c * 2 + 1] = cr;
    }
  }
  CVPixelBufferUnlockBaseAddress(pb, 0);
}

static void test_nv12_and_p010_to_bgra(VcnMetalContext* ctx) {
  // 1. Studio BT.709 neutral white (Y=235, Cb=128, Cr=128) -> BGRA ~(255,255,255,255)
  CVPixelBufferRef src = make_pb(64, 64, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 256);
  CVPixelBufferRef dst = make_pb(64, 64, kCVPixelFormatType_32BGRA, 64);
  fill_nv12(src, 235, 128, 128);
  assert(vcnmetal_convert_to_bgra(ctx, src, dst, VCNMETAL_MATRIX_BT709, false) ==
         VCNMETAL_OK);
  CVPixelBufferLockBaseAddress(dst, kCVPixelBufferLock_ReadOnly);
  const uint8_t* px = (const uint8_t*)CVPixelBufferGetBaseAddress(dst);
  assert(px[0] >= 253 && px[1] >= 253 && px[2] >= 253 && px[3] == 255);
  CVPixelBufferUnlockBaseAddress(dst, kCVPixelBufferLock_ReadOnly);

  // 2. Studio BT.709 black (Y=16, Cb=128, Cr=128) -> BGRA ~(0,0,0,255)
  fill_nv12(src, 16, 128, 128);
  assert(vcnmetal_convert_to_bgra(ctx, src, dst, VCNMETAL_MATRIX_BT709, false) ==
         VCNMETAL_OK);
  CVPixelBufferLockBaseAddress(dst, kCVPixelBufferLock_ReadOnly);
  px = (const uint8_t*)CVPixelBufferGetBaseAddress(dst);
  assert(px[0] <= 2 && px[1] <= 2 && px[2] <= 2 && px[3] == 255);
  CVPixelBufferUnlockBaseAddress(dst, kCVPixelBufferLock_ReadOnly);
  CVPixelBufferRelease(src);

  // 3. 10-bit P010 BT.2020 studio white (Y=235<<8, UV=128<<8).
  CVPixelBufferRef p010 =
      make_pb(64, 64, kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange, 256);
  CVPixelBufferLockBaseAddress(p010, 0);
  uint8_t* yb = (uint8_t*)CVPixelBufferGetBaseAddressOfPlane(p010, 0);
  size_t yp = CVPixelBufferGetBytesPerRowOfPlane(p010, 0);
  for (size_t r = 0; r < 64; r++) {
    uint16_t* row = (uint16_t*)(yb + r * yp);
    for (size_t c = 0; c < 64; c++) row[c] = (uint16_t)(235u << 8);
  }
  uint8_t* uvb = (uint8_t*)CVPixelBufferGetBaseAddressOfPlane(p010, 1);
  size_t uvp = CVPixelBufferGetBytesPerRowOfPlane(p010, 1);
  for (size_t r = 0; r < 32; r++) {
    uint16_t* row = (uint16_t*)(uvb + r * uvp);
    for (size_t c = 0; c < 64; c++) row[c] = (uint16_t)(128u << 8);
  }
  CVPixelBufferUnlockBaseAddress(p010, 0);

  assert(vcnmetal_convert_to_bgra(ctx, p010, dst, VCNMETAL_MATRIX_BT2020, false) ==
         VCNMETAL_OK);
  CVPixelBufferLockBaseAddress(dst, kCVPixelBufferLock_ReadOnly);
  px = (const uint8_t*)CVPixelBufferGetBaseAddress(dst);
  assert(px[0] >= 252 && px[1] >= 252 && px[2] >= 252 && px[3] == 255);
  CVPixelBufferUnlockBaseAddress(dst, kCVPixelBufferLock_ReadOnly);
  CVPixelBufferRelease(p010);
  CVPixelBufferRelease(dst);
}

static void test_portrait_stride_unpad(VcnMetalContext* ctx) {
  // Portrait frame (64x128) with widened 512B pitch -> tight 64B pitch.
  CVPixelBufferRef src = make_pb(64, 128, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 512);
  CVPixelBufferRef dst = make_pb(64, 128, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 64);
  CVPixelBufferLockBaseAddress(src, 0);
  uint8_t* sy = (uint8_t*)CVPixelBufferGetBaseAddressOfPlane(src, 0);
  size_t syp = CVPixelBufferGetBytesPerRowOfPlane(src, 0);
  assert(syp >= 512);
  for (size_t r = 0; r < 128; r++) {
    for (size_t c = 0; c < 64; c++) sy[r * syp + c] = (uint8_t)((r + c) & 0xFF);
  }
  CVPixelBufferUnlockBaseAddress(src, 0);

  assert(vcnmetal_unpad_biplanar(ctx, src, dst) == VCNMETAL_OK);
  CVPixelBufferLockBaseAddress(dst, kCVPixelBufferLock_ReadOnly);
  const uint8_t* dy = (const uint8_t*)CVPixelBufferGetBaseAddressOfPlane(dst, 0);
  size_t dyp = CVPixelBufferGetBytesPerRowOfPlane(dst, 0);
  for (size_t r = 0; r < 128; r++) {
    for (size_t c = 0; c < 64; c++) {
      assert(dy[r * dyp + c] == (uint8_t)((r + c) & 0xFF));
    }
  }
  CVPixelBufferUnlockBaseAddress(dst, kCVPixelBufferLock_ReadOnly);
  CVPixelBufferRelease(src);
  CVPixelBufferRelease(dst);
}

static void test_hash_noise(VcnMetalContext* ctx) {
  CVPixelBufferRef src = make_pb(64, 64, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 64);
  CVPixelBufferRef outA = make_pb(64, 64, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 64);
  CVPixelBufferRef outB = make_pb(64, 64, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 64);
  fill_nv12(src, 128, 128, 128);

  VcnMetalNoiseParams fg;
  memset(&fg, 0, sizeof(fg));
  fg.grainSeed = 0x1234u;
  fg.numYPoints = 2;
  fg.pointYValue[0] = 0;
  fg.pointYScaling[0] = 64;
  fg.pointYValue[1] = 255;
  fg.pointYScaling[1] = 64;
  fg.scalingShift = 8;
  fg.clipToRestrictedRange = true;

  assert(vcnmetal_apply_hash_noise_nv12(ctx, src, outA, &fg) == VCNMETAL_OK);
  assert(vcnmetal_apply_hash_noise_nv12(ctx, src, outB, &fg) == VCNMETAL_OK);

  CVPixelBufferLockBaseAddress(outA, kCVPixelBufferLock_ReadOnly);
  CVPixelBufferLockBaseAddress(outB, kCVPixelBufferLock_ReadOnly);
  const uint8_t* ya = (const uint8_t*)CVPixelBufferGetBaseAddressOfPlane(outA, 0);
  const uint8_t* yb = (const uint8_t*)CVPixelBufferGetBaseAddressOfPlane(outB, 0);
  size_t pa = CVPixelBufferGetBytesPerRowOfPlane(outA, 0);
  int nonConstant = 0;
  for (size_t r = 0; r < 64; r++) {
    for (size_t c = 0; c < 64; c++) {
      uint8_t va = ya[r * pa + c];
      uint8_t vb = yb[r * pa + c];
      assert(va == vb);  // deterministic for same seed
      assert(va >= 16 && va <= 235);  // studio range clamped
      if (va != 128) nonConstant++;
    }
  }
  assert(nonConstant > 1000);
  CVPixelBufferUnlockBaseAddress(outB, kCVPixelBufferLock_ReadOnly);
  CVPixelBufferUnlockBaseAddress(outA, kCVPixelBufferLock_ReadOnly);

  CVPixelBufferRelease(src);
  CVPixelBufferRelease(outA);
  CVPixelBufferRelease(outB);
}

int main(void) {
  VcnMetalContext* ctx = NULL;
  assert(vcnmetal_create(true, &ctx) == VCNMETAL_OK && ctx != NULL);
  printf("vcnmetal device: %s (metal=%s)\n", vcnmetal_device_name(ctx),
         vcnmetal_is_metal_active(ctx) ? "yes" : "no");
  test_nv12_and_p010_to_bgra(ctx);
  test_portrait_stride_unpad(ctx);
  test_hash_noise(ctx);
  vcnmetal_destroy(ctx);
  printf("PASS vcnmetal_test\n");
  return 0;
}
