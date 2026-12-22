// Cleanroom VideoToolbox VTMotionEstimationProcessor plug-in & Metal/CPU
// block-matching motion vector engine for macOS x86_64.
//
// Implements the CoreMedia/VideoToolbox VTMotionEstimationProcessorClass vtable
// verified against macOS VideoToolbox (vtable[2]+0x08 beginSession,
// +0x10 estimateMotionVectors, +0x18 completeFrames), outputting 2-component
// SInt16 quarter-pel (dx, dy) motion vector CVPixelBuffers.

#ifndef VCNME_VCNME_H_
#define VCNME_VCNME_H_

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef const void* VcnMeClassID;
typedef struct OpaqueCMBaseObject* VcnMeCMBaseObjectRef;
typedef struct OpaqueVTMotionEstimationProcessor* VcnMeProcessorRef;
typedef struct OpaqueVTMotionEstimationProcessorSession* VcnMeSessionRef;

#pragma pack(push, 4)
typedef struct {
  uint32_t version;
  size_t derivedStorageSize;
  Boolean (*equal)(VcnMeCMBaseObjectRef, VcnMeCMBaseObjectRef);
  OSStatus (*invalidate)(VcnMeCMBaseObjectRef);
  void (*finalize)(VcnMeCMBaseObjectRef);
  CFStringRef (*copyDebugDescription)(VcnMeCMBaseObjectRef);
  OSStatus (*copyProperty)(VcnMeCMBaseObjectRef, CFStringRef, CFAllocatorRef,
                           void*);
  OSStatus (*setProperty)(VcnMeCMBaseObjectRef, CFStringRef, CFTypeRef);
  OSStatus (*notificationBarrier)(VcnMeCMBaseObjectRef);
  const void* propertyHandlers;
} VcnMeCMBaseClass;
#pragma pack(pop)

// Verified against VideoToolbox VTMotionEstimationSessionEstimateMotionVectors:
// calls vtable[2] + 0x10 with (proc, reqId, refImage, srcImage, flags, opts).
typedef struct {
  uint64_t version;
  OSStatus (*beginSession)(VcnMeProcessorRef proc, VcnMeSessionRef session,
                           CFDictionaryRef options);
  OSStatus (*estimateMotionVectors)(VcnMeProcessorRef proc, uint64_t requestId,
                                    CVPixelBufferRef refImage,
                                    CVPixelBufferRef srcImage, uint32_t flags,
                                    CFDictionaryRef options);
  OSStatus (*completeFrames)(VcnMeProcessorRef proc);
} VcnMeProcessorClass;

typedef struct {
  void* reserved;
  const VcnMeCMBaseClass* baseClass;
  const VcnMeProcessorClass* processorClass;
} VcnMeProcessorVTable;

_Static_assert(__builtin_offsetof(VcnMeProcessorClass, beginSession) == 0x08,
               "beginSession offset");
_Static_assert(__builtin_offsetof(VcnMeProcessorClass, estimateMotionVectors) ==
                   0x10,
               "estimateMotionVectors offset");
_Static_assert(__builtin_offsetof(VcnMeProcessorClass, completeFrames) == 0x18,
               "completeFrames offset");

typedef struct {
  int16_t dxQpel;  // horizontal motion vector in 1/4-pixel units
  int16_t dyQpel;  // vertical motion vector in 1/4-pixel units
} VcnMeVector;

// Standalone block-matching motion vector estimation (8x8 blocks -> MV grid).
OSStatus vcnme_estimate_nv12(CVPixelBufferRef refPb, CVPixelBufferRef srcPb,
                             uint32_t blockSize, int32_t searchRadius,
                             VcnMeVector* outGrid, size_t gridCols,
                             size_t gridRows);

// VideoToolbox CMBaseObject factory entry point.
OSStatus VCNME_VTMotionEstimationProcessor_CreateInstance(
    CFAllocatorRef alloc, CFDictionaryRef options, VcnMeProcessorRef* outProc);

#ifdef __cplusplus
}
#endif

#endif  // VCNME_VCNME_H_
