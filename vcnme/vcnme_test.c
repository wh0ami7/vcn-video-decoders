// Host ASan/UBSan test for VCNMotionEstimator VTMotionEstimationProcessor SPI.

#define VCNME_TESTING 1
#include "vcnme.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  const void* vtable;
  uint8_t storage[64];
} FakeMeObj;

static int g_srcAttrsSet, g_mvAttrsSet, g_emitted;
static CVPixelBufferRef g_lastMvPb;
static uint64_t g_lastReqId;

OSStatus CMDerivedObjectCreate(CFAllocatorRef alloc, const void* vtable,
                               VcnMeClassID cid, VcnMeCMBaseObjectRef* out) {
  (void)alloc; (void)cid;
  FakeMeObj* o = (FakeMeObj*)calloc(1, sizeof(*o));
  o->vtable = vtable;
  *out = (VcnMeCMBaseObjectRef)o;
  return noErr;
}
void* CMBaseObjectGetDerivedStorage(VcnMeCMBaseObjectRef obj) {
  return ((FakeMeObj*)obj)->storage;
}
VcnMeClassID VTMotionEstimationProcessorGetClassID(void) { return (VcnMeClassID)1; }
VcnMeCMBaseObjectRef VTMotionEstimationProcessorGetCMBaseObject(VcnMeProcessorRef p) {
  return (VcnMeCMBaseObjectRef)p;
}
OSStatus VTMotionEstimationProcessorSessionSetSourcePixelBufferAttributes(
    VcnMeSessionRef s, CFDictionaryRef d) {
  (void)s; (void)d;
  g_srcAttrsSet++;
  return noErr;
}
OSStatus VTMotionEstimationProcessorSessionSetMotionVectorPixelBufferAttributes(
    VcnMeSessionRef s, CFDictionaryRef d) {
  (void)s; (void)d;
  g_mvAttrsSet++;
  return noErr;
}
OSStatus VTMotionEstimationProcessorSessionCreateMotionVectorPixelBuffer(
    VcnMeSessionRef s, CVPixelBufferRef* out) {
  (void)s;
  return CVPixelBufferCreate(NULL, 8, 8, kCVPixelFormatType_32BGRA, NULL, out);
}
OSStatus VTMotionEstimationProcessorSessionEmitMotionVectors(
    VcnMeSessionRef s, uint64_t reqId, OSStatus st, uint32_t flags,
    CVPixelBufferRef mvPb) {
  (void)s; (void)flags;
  assert(st == noErr && mvPb != NULL);
  g_emitted++;
  g_lastReqId = reqId;
  if (g_lastMvPb) CVPixelBufferRelease(g_lastMvPb);
  g_lastMvPb = CVPixelBufferRetain(mvPb);
  return noErr;
}

#include "vcnme.c"

static CVPixelBufferRef make_box_nv12(int bx, int by) {
  CVPixelBufferRef pb = NULL;
  assert(CVPixelBufferCreate(NULL, 64, 64,
                             kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                             NULL, &pb) == kCVReturnSuccess);
  CVPixelBufferLockBaseAddress(pb, 0);
  uint8_t* y = (uint8_t*)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
  size_t yp = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
  for (int r = 0; r < 64; r++) {
    for (int c = 0; c < 64; c++) {
      uint8_t v = 40;
      if (c >= bx && c < bx + 16 && r >= by && r < by + 16) {
        // Textured block so motion vector is uniquely identifiable.
        v = (uint8_t)(160 + ((c - bx) * 3 + (r - by) * 2) % 60);
      }
      y[r * yp + c] = v;
    }
  }
  CVPixelBufferUnlockBaseAddress(pb, 0);
  return pb;
}

int main(void) {
  VcnMeProcessorRef proc = NULL;
  assert(VCNME_VTMotionEstimationProcessor_CreateInstance(NULL, NULL, &proc) ==
         noErr);
  FakeMeObj* f = (FakeMeObj*)proc;
  const VcnMeProcessorVTable* vt = (const VcnMeProcessorVTable*)f->vtable;

  assert(vt->processorClass->beginSession(proc, (VcnMeSessionRef)0x42, NULL) ==
         noErr);
  assert(g_srcAttrsSet == 1 && g_mvAttrsSet == 1);

  // Translate 16x16 textured block from (24,24) -> (28,22): true MV = (+4, -2) px
  // -> (+16, -8) quarter-pel!
  CVPixelBufferRef refPb = make_box_nv12(24, 24);
  CVPixelBufferRef srcPb = make_box_nv12(28, 22);
  assert(vt->processorClass->estimateMotionVectors(proc, 77ULL, refPb, srcPb,
                                                   0u, NULL) == noErr);
  assert(g_emitted == 1 && g_lastReqId == 77ULL && g_lastMvPb != NULL);

  CVPixelBufferLockBaseAddress(g_lastMvPb, kCVPixelBufferLock_ReadOnly);
  const uint8_t* base = (const uint8_t*)CVPixelBufferGetBaseAddress(g_lastMvPb);
  size_t pitch = CVPixelBufferGetBytesPerRow(g_lastMvPb);
  // Block (4,3) covers pixels [32..39, 24..31], fully inside src box [28..43, 22..37].
  const VcnMeVector* mv = (const VcnMeVector*)(base + 3 * pitch + 4 * sizeof(VcnMeVector));
  printf("vcnme estimated MV at block (4,3): dx=%.2f px, dy=%.2f px\n",
         mv->dxQpel / 4.0, mv->dyQpel / 4.0);
  assert(mv->dxQpel == 16 && mv->dyQpel == -8);
  CVPixelBufferUnlockBaseAddress(g_lastMvPb, kCVPixelBufferLock_ReadOnly);

  assert(vt->processorClass->completeFrames(proc) == noErr);
  assert(vt->baseClass->invalidate((VcnMeCMBaseObjectRef)proc) == noErr);
  vt->baseClass->finalize((VcnMeCMBaseObjectRef)proc);
  free(f);
  CVPixelBufferRelease(g_lastMvPb);
  CVPixelBufferRelease(refPb);
  CVPixelBufferRelease(srcPb);
  printf("PASS vcnme_test\n");
  return 0;
}
