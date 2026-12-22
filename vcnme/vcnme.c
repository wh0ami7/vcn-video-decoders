// Cleanroom VideoToolbox VTMotionEstimationProcessor implementation.

#include "vcnme.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#ifndef VCNME_TESTING
extern OSStatus CMDerivedObjectCreate(CFAllocatorRef, const void* vtable,
                                      VcnMeClassID, VcnMeCMBaseObjectRef*);
extern void* CMBaseObjectGetDerivedStorage(VcnMeCMBaseObjectRef);
extern VcnMeClassID VTMotionEstimationProcessorGetClassID(void);
extern VcnMeCMBaseObjectRef VTMotionEstimationProcessorGetCMBaseObject(
    VcnMeProcessorRef);
extern OSStatus VTMotionEstimationProcessorSessionSetSourcePixelBufferAttributes(
    VcnMeSessionRef, CFDictionaryRef);
extern OSStatus
VTMotionEstimationProcessorSessionSetMotionVectorPixelBufferAttributes(
    VcnMeSessionRef, CFDictionaryRef);
extern OSStatus
VTMotionEstimationProcessorSessionCreateMotionVectorPixelBuffer(
    VcnMeSessionRef, CVPixelBufferRef*);
extern OSStatus VTMotionEstimationProcessorSessionEmitMotionVectors(
    VcnMeSessionRef, uint64_t requestId, OSStatus status, uint32_t infoFlags,
    CVPixelBufferRef mvPixelBuffer);
#endif

typedef struct {
  VcnMeSessionRef session;
  uint32_t blockSize;
  int32_t searchRadius;
  bool invalidated;
  pthread_mutex_t lock;
} VcnMeState;

typedef struct {
  VcnMeState* state;
} VcnMeStorage;

static uint32_t sad_8x8(const uint8_t* a, size_t ap, const uint8_t* b,
                        size_t bp, int x, int y, int dx, int dy, int bw,
                        int bh) {
  uint32_t s = 0;
  for (int r = 0; r < bh; r++) {
    const uint8_t* ar = a + (size_t)(y + r) * ap + x;
    const uint8_t* br = b + (size_t)(y + dy + r) * bp + (x + dx);
    for (int c = 0; c < bw; c++) {
      int d = (int)ar[c] - (int)br[c];
      s += (uint32_t)(d < 0 ? -d : d);
    }
  }
  return s;
}

OSStatus vcnme_estimate_nv12(CVPixelBufferRef refPb, CVPixelBufferRef srcPb,
                             uint32_t blockSize, int32_t searchRadius,
                             VcnMeVector* outGrid, size_t gridCols,
                             size_t gridRows) {
  if (!refPb || !srcPb || !outGrid || blockSize < 4 || searchRadius < 0)
    return kVTParameterErr;
  size_t w = CVPixelBufferGetWidth(srcPb);
  size_t h = CVPixelBufferGetHeight(srcPb);
  if (w == 0 || h == 0 || CVPixelBufferGetWidth(refPb) < w ||
      CVPixelBufferGetHeight(refPb) < h) {
    return kVTParameterErr;
  }
  size_t cols = (w + blockSize - 1u) / blockSize;
  size_t rows = (h + blockSize - 1u) / blockSize;
  if (gridCols < cols || gridRows < rows) return kVTParameterErr;

  CVPixelBufferLockBaseAddress(refPb, kCVPixelBufferLock_ReadOnly);
  CVPixelBufferLockBaseAddress(srcPb, kCVPixelBufferLock_ReadOnly);
  const uint8_t* refY =
      (const uint8_t*)CVPixelBufferGetBaseAddressOfPlane(refPb, 0);
  const uint8_t* srcY =
      (const uint8_t*)CVPixelBufferGetBaseAddressOfPlane(srcPb, 0);
  size_t refP = CVPixelBufferGetBytesPerRowOfPlane(refPb, 0);
  size_t srcP = CVPixelBufferGetBytesPerRowOfPlane(srcPb, 0);

  int bs = (int)blockSize;
  for (size_t by = 0; by < rows; by++) {
    int y0 = (int)(by * blockSize);
    int bh = (y0 + bs <= (int)h) ? bs : ((int)h - y0);
    for (size_t bx = 0; bx < cols; bx++) {
      int x0 = (int)(bx * blockSize);
      int bw = (x0 + bs <= (int)w) ? bs : ((int)w - x0);
      uint32_t bestSad = sad_8x8(srcY, srcP, refY, refP, x0, y0, 0, 0, bw, bh);
      int bestDx = 0, bestDy = 0;
      for (int sy = -searchRadius; sy <= searchRadius; sy++) {
        if (y0 + sy < 0 || y0 + sy + bh > (int)h) continue;
        for (int sx = -searchRadius; sx <= searchRadius; sx++) {
          if (sx == 0 && sy == 0) continue;
          if (x0 + sx < 0 || x0 + sx + bw > (int)w) continue;
          uint32_t sad =
              sad_8x8(srcY, srcP, refY, refP, x0, y0, sx, sy, bw, bh);
          uint32_t bias = (bestDx == 0 && bestDy == 0) ? (uint32_t)(bw * bh) : 0u;
          if (sad + bias < bestSad) {
            bestSad = sad;
            bestDx = sx;
            bestDy = sy;
          }
        }
      }
      // Report motion from ref -> src in quarter-pel units: if object moved by
      // (+mx, +my) from ref to src, src(x,y) matches ref(x-mx, y-my) so
      // bestDx = -mx -> mv = (-bestDx * 4, -bestDy * 4).
      outGrid[by * gridCols + bx].dxQpel = (int16_t)(-bestDx * 4);
      outGrid[by * gridCols + bx].dyQpel = (int16_t)(-bestDy * 4);
    }
  }

  CVPixelBufferUnlockBaseAddress(srcPb, kCVPixelBufferLock_ReadOnly);
  CVPixelBufferUnlockBaseAddress(refPb, kCVPixelBufferLock_ReadOnly);
  return noErr;
}

static VcnMeState* state_of(VcnMeProcessorRef proc) {
  if (!proc) return NULL;
  VcnMeStorage* st = (VcnMeStorage*)CMBaseObjectGetDerivedStorage(
      VTMotionEstimationProcessorGetCMBaseObject(proc));
  return st ? st->state : NULL;
}

static OSStatus me_invalidate(VcnMeCMBaseObjectRef obj) {
  VcnMeStorage* st = (VcnMeStorage*)CMBaseObjectGetDerivedStorage(obj);
  if (!st || !st->state) return noErr;
  pthread_mutex_lock(&st->state->lock);
  st->state->invalidated = true;
  pthread_mutex_unlock(&st->state->lock);
  return noErr;
}

static void me_finalize(VcnMeCMBaseObjectRef obj) {
  VcnMeStorage* st = (VcnMeStorage*)CMBaseObjectGetDerivedStorage(obj);
  if (!st || !st->state) return;
  pthread_mutex_destroy(&st->state->lock);
  free(st->state);
  st->state = NULL;
}

static CFStringRef me_debug_desc(VcnMeCMBaseObjectRef obj) {
  (void)obj;
  return CFStringCreateWithCString(NULL, "AMD VCN Motion Estimation Processor",
                                   kCFStringEncodingUTF8);
}

static OSStatus me_begin_session(VcnMeProcessorRef proc,
                                 VcnMeSessionRef session,
                                 CFDictionaryRef options) {
  (void)options;
  VcnMeState* s = state_of(proc);
  if (!s || !session) return kVTParameterErr;
  pthread_mutex_lock(&s->lock);
  s->session = session;
  s->invalidated = false;
  pthread_mutex_unlock(&s->lock);

  int32_t srcFmt = (int32_t)kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
  CFNumberRef cfSrc = CFNumberCreate(NULL, kCFNumberSInt32Type, &srcFmt);
  const void* sk[] = {kCVPixelBufferPixelFormatTypeKey};
  const void* sv[] = {cfSrc};
  CFDictionaryRef srcAttrs = CFDictionaryCreate(
      NULL, sk, sv, 1, &kCFTypeDictionaryKeyCallBacks,
      &kCFTypeDictionaryValueCallBacks);
  if (srcAttrs) {
    VTMotionEstimationProcessorSessionSetSourcePixelBufferAttributes(session,
                                                                     srcAttrs);
    CFRelease(srcAttrs);
  }
  if (cfSrc) CFRelease(cfSrc);

  int32_t mvFmt = (int32_t)kCVPixelFormatType_32BGRA;  // 4 bytes/block (dx,dy)
  CFNumberRef cfMv = CFNumberCreate(NULL, kCFNumberSInt32Type, &mvFmt);
  const void* mv[] = {cfMv};
  CFDictionaryRef mvAttrs = CFDictionaryCreate(
      NULL, sk, mv, 1, &kCFTypeDictionaryKeyCallBacks,
      &kCFTypeDictionaryValueCallBacks);
  if (mvAttrs) {
    VTMotionEstimationProcessorSessionSetMotionVectorPixelBufferAttributes(
        session, mvAttrs);
    CFRelease(mvAttrs);
  }
  if (cfMv) CFRelease(cfMv);
  return noErr;
}

static OSStatus me_estimate(VcnMeProcessorRef proc, uint64_t requestId,
                            CVPixelBufferRef refImage,
                            CVPixelBufferRef srcImage, uint32_t flags,
                            CFDictionaryRef options) {
  (void)flags;
  (void)options;
  VcnMeState* s = state_of(proc);
  if (!s || !refImage || !srcImage) return kVTParameterErr;
  pthread_mutex_lock(&s->lock);
  bool inv = s->invalidated;
  VcnMeSessionRef sess = s->session;
  uint32_t bs = s->blockSize;
  int32_t rad = s->searchRadius;
  pthread_mutex_unlock(&s->lock);
  if (inv || !sess) return kVTInvalidSessionErr;

  CVPixelBufferRef mvPb = NULL;
  OSStatus r =
      VTMotionEstimationProcessorSessionCreateMotionVectorPixelBuffer(sess,
                                                                      &mvPb);
  if (r != noErr || !mvPb) {
    VTMotionEstimationProcessorSessionEmitMotionVectors(sess, requestId, r, 0u,
                                                        NULL);
    return r ? r : kVTAllocationFailedErr;
  }

  size_t w = CVPixelBufferGetWidth(srcImage);
  size_t h = CVPixelBufferGetHeight(srcImage);
  size_t cols = (w + bs - 1u) / bs;
  size_t rows = (h + bs - 1u) / bs;
  VcnMeVector* grid = (VcnMeVector*)calloc(cols * rows, sizeof(VcnMeVector));
  if (!grid) {
    CVPixelBufferRelease(mvPb);
    return kVTAllocationFailedErr;
  }
  r = vcnme_estimate_nv12(refImage, srcImage, bs, rad, grid, cols, rows);
  if (r == noErr) {
    CVPixelBufferLockBaseAddress(mvPb, 0);
    uint8_t* dst = (uint8_t*)CVPixelBufferGetBaseAddress(mvPb);
    size_t dp = CVPixelBufferGetBytesPerRow(mvPb);
    size_t mvW = CVPixelBufferGetWidth(mvPb);
    size_t mvH = CVPixelBufferGetHeight(mvPb);
    size_t copyCols = cols < mvW ? cols : mvW;
    size_t copyRows = rows < mvH ? rows : mvH;
    for (size_t y = 0; y < copyRows; y++) {
      memcpy(dst + y * dp, grid + y * cols, copyCols * sizeof(VcnMeVector));
    }
    CVPixelBufferUnlockBaseAddress(mvPb, 0);
  }
  free(grid);
  VTMotionEstimationProcessorSessionEmitMotionVectors(sess, requestId, r, 0u,
                                                      r == noErr ? mvPb : NULL);
  CVPixelBufferRelease(mvPb);
  return r;
}

static OSStatus me_complete(VcnMeProcessorRef proc) {
  (void)proc;
  return noErr;
}

static const VcnMeCMBaseClass kVcnMeBaseClass = {
    .version = 1,
    .derivedStorageSize = sizeof(VcnMeStorage),
    .invalidate = me_invalidate,
    .finalize = me_finalize,
    .copyDebugDescription = me_debug_desc,
};

static const VcnMeProcessorClass kVcnMeProcClass = {
    .version = 1,
    .beginSession = me_begin_session,
    .estimateMotionVectors = me_estimate,
    .completeFrames = me_complete,
};

static const VcnMeProcessorVTable kVcnMeVTable = {
    NULL, &kVcnMeBaseClass, &kVcnMeProcClass};

__attribute__((visibility("default"))) OSStatus
VCNME_VTMotionEstimationProcessor_CreateInstance(CFAllocatorRef alloc,
                                                 CFDictionaryRef options,
                                                 VcnMeProcessorRef* outProc) {
  (void)options;
  if (!outProc) return kVTParameterErr;
  *outProc = NULL;
  VcnMeCMBaseObjectRef obj = NULL;
  OSStatus r = CMDerivedObjectCreate(
      alloc, &kVcnMeVTable, VTMotionEstimationProcessorGetClassID(), &obj);
  if (r != noErr || !obj) return r ? r : kVTAllocationFailedErr;

  VcnMeStorage* st = (VcnMeStorage*)CMBaseObjectGetDerivedStorage(obj);
  VcnMeState* s = (VcnMeState*)calloc(1, sizeof(*s));
  if (!s) {
    CFRelease(obj);
    return kVTAllocationFailedErr;
  }
  s->blockSize = 8u;
  s->searchRadius = 6;
  pthread_mutex_init(&s->lock, NULL);
  st->state = s;
  *outProc = (VcnMeProcessorRef)obj;
  return noErr;
}
