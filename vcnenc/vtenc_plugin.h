// Cleanroom VideoToolbox VTVideoEncoder plug-in implementation shared by
// H264VCNEncoder.bundle ('avc1') and HEVCVCNEncoder.bundle ('hvc1').
//
// Implements the CoreMedia/VideoToolbox VTVideoEncoderClass vtable verified
// against macOS x86_64 VideoToolbox.

#ifndef VCNENC_VTENC_PLUGIN_H_
#define VCNENC_VTENC_PLUGIN_H_

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "vcnenc.h"
#include "vcnenc_h264.h"

// ---- Cleanroom VideoToolbox VTVideoEncoder SPI ------------------------------

typedef const void* CMBaseClassID;
typedef struct OpaqueCMBaseObject* CMBaseObjectRef;
typedef struct OpaqueVTVideoEncoder* VTVideoEncoderRef;
typedef struct OpaqueVTEncoderSession* VTEncoderSessionRef;
typedef struct OpaqueVTEncoderFrame* VTEncoderFrameRef;

#pragma pack(push, 4)
typedef struct {
  uint32_t version;
  size_t derivedStorageSize;
  Boolean (*equal)(CMBaseObjectRef, CMBaseObjectRef);
  OSStatus (*invalidate)(CMBaseObjectRef);
  void (*finalize)(CMBaseObjectRef);
  CFStringRef (*copyDebugDescription)(CMBaseObjectRef);
  OSStatus (*copyProperty)(CMBaseObjectRef, CFStringRef, CFAllocatorRef, void*);
  OSStatus (*setProperty)(CMBaseObjectRef, CFStringRef, CFTypeRef);
  OSStatus (*notificationBarrier)(CMBaseObjectRef);
  const void* propertyHandlers;
} VTEncCMBaseClass;

typedef struct {
  uint32_t version;
  OSStatus (*beginSession)(VTVideoEncoderRef, VTEncoderSessionRef,
                           CFDictionaryRef encoderSpecification,
                           CFDictionaryRef sourceImageBufferAttributes);
  OSStatus (*encodeFrame)(VTVideoEncoderRef, VTEncoderFrameRef,
                          CVImageBufferRef imageBuffer,
                          CFDictionaryRef frameProperties,
                          VTEncodeInfoFlags* infoFlagsOut, CMTime pts,
                          CMTime duration);
  OSStatus (*completeFrames)(VTVideoEncoderRef, CMTime completeUntilPTS);
  OSStatus (*copySupportedPropertyDictionary)(VTVideoEncoderRef,
                                              CFDictionaryRef* outDict);
  OSStatus (*setProperties)(VTVideoEncoderRef, CFDictionaryRef properties);
  OSStatus (*copySerializableProperties)(VTVideoEncoderRef, CFAllocatorRef,
                                         CFDictionaryRef* outDict);
  OSStatus (*prepareToEncodeFrames)(VTVideoEncoderRef);
  // Reserved v2 slots (+0x3C .. +0x84, 10 pointers = 80 bytes).
  void* reservedV2[10];
  // Version 3 HEIF/HEIC hardware tiled encode slots (verified against macOS
  // VideoToolbox VTTileCompressionSession dispatch offsets).
  OSStatus (*prepareToEncodeTiles)(VTVideoEncoderRef, Boolean);
  OSStatus (*encodeTile)(VTVideoEncoderRef, VTEncoderFrameRef,
                         CVImageBufferRef tileBuffer,
                         CFDictionaryRef tileProperties,
                         VTEncodeInfoFlags* infoFlagsOut);
  OSStatus (*completeTiles)(VTVideoEncoderRef);
} VTVideoEncoderClass;
#pragma pack(pop)

typedef struct {
  void* reserved;
  const VTEncCMBaseClass* baseClass;
  const VTVideoEncoderClass* encoderClass;
} VTVideoEncoderVTable;

_Static_assert(__builtin_offsetof(VTVideoEncoderClass, beginSession) == 0x04,
               "beginSession offset");
_Static_assert(__builtin_offsetof(VTVideoEncoderClass, encodeFrame) == 0x0C,
               "encodeFrame offset");
_Static_assert(__builtin_offsetof(VTVideoEncoderClass, completeFrames) == 0x14,
               "completeFrames offset");
_Static_assert(__builtin_offsetof(VTVideoEncoderClass,
                                  copySupportedPropertyDictionary) == 0x1C,
               "copySupportedPropertyDictionary offset");
_Static_assert(__builtin_offsetof(VTVideoEncoderClass, setProperties) == 0x24,
               "setProperties offset");
_Static_assert(__builtin_offsetof(VTVideoEncoderClass,
                                  copySerializableProperties) == 0x2C,
               "copySerializableProperties offset");
_Static_assert(__builtin_offsetof(VTVideoEncoderClass,
                                  prepareToEncodeFrames) == 0x34,
               "prepareToEncodeFrames offset");
_Static_assert(__builtin_offsetof(VTVideoEncoderClass,
                                  prepareToEncodeTiles) == 0x8C,
               "prepareToEncodeTiles offset");
_Static_assert(__builtin_offsetof(VTVideoEncoderClass, encodeTile) == 0x94,
               "encodeTile offset");
_Static_assert(__builtin_offsetof(VTVideoEncoderClass, completeTiles) == 0x9C,
               "completeTiles offset");

extern OSStatus VTMultiPassStorageSetDataAtTimeStamp(
    VTMultiPassStorageRef storage, uint32_t dataType, CMTime timeStamp,
    CFDataRef data) __attribute__((weak_import));

#ifndef VCNENC_TESTING
extern OSStatus CMDerivedObjectCreate(CFAllocatorRef, const void* vtable,
                                      CMBaseClassID, CMBaseObjectRef*);
extern void* CMBaseObjectGetDerivedStorage(CMBaseObjectRef);
extern CMBaseClassID VTVideoEncoderGetClassID(void);
extern CMBaseObjectRef VTVideoEncoderGetCMBaseObject(VTVideoEncoderRef);
extern OSStatus VTEncoderSessionSetPixelBufferAttributes(VTEncoderSessionRef,
                                                         CFDictionaryRef);
extern OSStatus VTEncoderSessionEmitEncodedFrame(VTEncoderSessionRef,
                                                 VTEncoderFrameRef, OSStatus,
                                                 VTEncodeInfoFlags,
                                                 CMSampleBufferRef);
#endif

// Plug-in custom property key for native VCN encode presets (0=speed, 1=bal, 2=qual).
#define kVCNProp_PresetMode CFSTR("VCNPresetMode")
#define kVCNProp_EnableLowLatencyRateControl CFSTR("EnableLowLatencyRateControl")
#define kVCNProp_DeblockCbQpOffset CFSTR("VCNHEVCDeblockCbQpOffset")
#define kVCNProp_DeblockCrQpOffset CFSTR("VCNHEVCDeblockCrQpOffset")
#define kVCNProp_TileEncoderSupported CFSTR("TileEncoderSupported")
#define kVCNProp_MultiPassStorage CFSTR("MultiPassStorage")
#define kVCNProp_MultiPassPhase CFSTR("VCNMultiPassPhase")

typedef struct {
  VcnEncCodec codec;
  FourCharCode fourcc;
  const char* name;
  VTEncoderSessionRef session;
  VcnEncConfig cfg;
  VcnEnc* enc;
  VcnEncBackend backend;
  bool hasBackend;
  bool prepared;
  bool tileMode;
  bool invalidated;
  VTMultiPassStorageRef multiPassStorage;
  VcnEncMultiPassPlan multiPassPlan;
  size_t pass2Cursor;
  uint32_t tilesEncoded;
  // avcC / hvcC from the encoder's parameter sets, made once per encoder
  CMVideoFormatDescriptionRef h264Format;
  pthread_mutex_t lock;
  dispatch_queue_t queue;
} VcnVTEncState;

typedef struct {
  VcnVTEncState* state;
} VcnVTEncStorage;

static VcnVTEncState* vtenc_state_of(VTVideoEncoderRef enc) {
  if (!enc) return NULL;
  VcnVTEncStorage* st = (VcnVTEncStorage*)CMBaseObjectGetDerivedStorage(
      VTVideoEncoderGetCMBaseObject(enc));
  return st ? st->state : NULL;
}

static bool vtenc_cf_get_int32(CFTypeRef val, int32_t* out) {
  if (!val || CFGetTypeID(val) != CFNumberGetTypeID()) return false;
  return CFNumberGetValue((CFNumberRef)val, kCFNumberSInt32Type, out);
}

static bool vtenc_cf_get_bool(CFTypeRef val, bool* out) {
  if (!val) return false;
  if (CFGetTypeID(val) == CFBooleanGetTypeID()) {
    *out = CFBooleanGetValue((CFBooleanRef)val);
    return true;
  }
  int32_t v = 0;
  if (vtenc_cf_get_int32(val, &v)) {
    *out = (v != 0);
    return true;
  }
  return false;
}

static CFDictionaryRef vtenc_copy_pixel_buffer_attrs(uint32_t w, uint32_t h,
                                                     bool tenBit) {
  OSType fmt = tenBit ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
                      : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
  int32_t iw = (int32_t)w, ih = (int32_t)h, ifmt = (int32_t)fmt;
  int32_t align = 64;
  CFNumberRef cfW = CFNumberCreate(NULL, kCFNumberSInt32Type, &iw);
  CFNumberRef cfH = CFNumberCreate(NULL, kCFNumberSInt32Type, &ih);
  CFNumberRef cfFmt = CFNumberCreate(NULL, kCFNumberSInt32Type, &ifmt);
  CFNumberRef cfAlign = CFNumberCreate(NULL, kCFNumberSInt32Type, &align);
  CFDictionaryRef emptyIo = CFDictionaryCreate(
      NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks,
      &kCFTypeDictionaryValueCallBacks);
  if (!cfW || !cfH || !cfFmt || !cfAlign || !emptyIo) {
    if (cfW) CFRelease(cfW);
    if (cfH) CFRelease(cfH);
    if (cfFmt) CFRelease(cfFmt);
    if (cfAlign) CFRelease(cfAlign);
    if (emptyIo) CFRelease(emptyIo);
    return NULL;
  }
  const void* keys[] = {
      kCVPixelBufferPixelFormatTypeKey,
      kCVPixelBufferWidthKey,
      kCVPixelBufferHeightKey,
      kCVPixelBufferBytesPerRowAlignmentKey,
      kCVPixelBufferIOSurfacePropertiesKey,
  };
  const void* vals[] = {cfFmt, cfW, cfH, cfAlign, emptyIo};
  CFDictionaryRef dict = CFDictionaryCreate(
      NULL, keys, vals, 5, &kCFTypeDictionaryKeyCallBacks,
      &kCFTypeDictionaryValueCallBacks);
  CFRelease(cfW);
  CFRelease(cfH);
  CFRelease(cfFmt);
  CFRelease(cfAlign);
  CFRelease(emptyIo);
  return dict;
}

// H.264 samples as VideoToolbox clients take them: an avcC format
// description (the SPS and PPS the encoder wrote) and 4-byte length prefixes
// instead of start codes; parameter sets stay out of the samples.
static CMVideoFormatDescriptionRef vtenc_h264_format(VcnVTEncState* s) {
  if (s->h264Format || !s->enc) return s->h264Format;
  uint8_t a[256], b[256], c[64];
  size_t an = 0, bn = 0, cn = 0;
  OSStatus r = -1;
  if (s->codec == VCNENC_CODEC_H264) {
    if (vcnenc_h264_parameter_sets(s->enc, a, sizeof(a), &an, c, sizeof(c),
                                   &cn)) {
      const uint8_t* sets[2] = {a, c};
      size_t sizes[2] = {an, cn};
      r = CMVideoFormatDescriptionCreateFromH264ParameterSets(
          kCFAllocatorDefault, 2, sets, sizes, 4, &s->h264Format);
    }
  } else if (vcnenc_hevc_parameter_sets(s->enc, a, sizeof(a), &an, b, sizeof(b),
                                        &bn, c, sizeof(c), &cn)) {
    const uint8_t* sets[3] = {a, b, c};
    size_t sizes[3] = {an, bn, cn};
    r = CMVideoFormatDescriptionCreateFromHEVCParameterSets(
        kCFAllocatorDefault, 3, sets, sizes, 4, NULL, &s->h264Format);
  }
  if (r != noErr) s->h264Format = NULL;
  return s->h264Format;
}

static void vtenc_drop_format(VcnVTEncState* s) {
  if (s->h264Format) {
    CFRelease(s->h264Format);
    s->h264Format = NULL;
  }
}

static void vtenc_emit_packet(VcnVTEncState* s, const VcnEncPacket* pkt) {
  if (!s || !pkt) return;
  VTEncoderFrameRef frameHandle = (VTEncoderFrameRef)pkt->userContext;
  if (s->invalidated) return;
  if (pkt->status != VCNENC_OK) {
    VTEncoderSessionEmitEncodedFrame(s->session, frameHandle,
                                     kVTVideoEncoderMalfunctionErr, 0, NULL);
    return;
  }
  // HEVC still images (the tile path) keep the raw bitstream: HEIF takes
  // its own item configuration
  if (s->codec == VCNENC_CODEC_H264 || !s->tileMode) {
    CMVideoFormatDescriptionRef fmt = vtenc_h264_format(s);
    size_t cap = pkt->bitstreamBytes * 2u + 16u, n = 0;
    uint8_t* avcc = fmt && pkt->bitstreamData ? malloc(cap) : NULL;
    if (avcc)
      n = s->codec == VCNENC_CODEC_H264
              ? vcnenc_annexb_to_avcc(pkt->bitstreamData, pkt->bitstreamBytes,
                                      avcc, cap)
              : vcnenc_annexb_to_hvcc(pkt->bitstreamData, pkt->bitstreamBytes,
                                      avcc, cap);
    CMBlockBufferRef bb = NULL;
    CMSampleBufferRef sbuf = NULL;
    if (n && CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, avcc, cap,
                                                kCFAllocatorMalloc, NULL, 0, n,
                                                0, &bb) == noErr) {
      avcc = NULL;  // the block buffer frees it
      CMSampleTimingInfo timing = {
          .duration = CMTimeMake(pkt->durValue,
                                 pkt->durTimescale ? pkt->durTimescale : 1),
          .presentationTimeStamp = CMTimeMake(
              pkt->ptsValue, pkt->ptsTimescale ? pkt->ptsTimescale : 1),
          .decodeTimeStamp = kCMTimeInvalid,
      };
      if (CMSampleBufferCreateReady(kCFAllocatorDefault, bb, fmt, 1, 1, &timing,
                                    1, &n, &sbuf) == noErr &&
          !pkt->isKeyFrame) {
        CFArrayRef att = CMSampleBufferGetSampleAttachmentsArray(sbuf, true);
        CFMutableDictionaryRef d =
            att && CFArrayGetCount(att)
                ? (CFMutableDictionaryRef)CFArrayGetValueAtIndex(att, 0)
                : NULL;
        if (d) {
          CFDictionarySetValue(d, kCMSampleAttachmentKey_NotSync,
                               kCFBooleanTrue);
          CFDictionarySetValue(d, kCMSampleAttachmentKey_DependsOnOthers,
                               kCFBooleanTrue);
        }
      }
      CFRelease(bb);
    }
    free(avcc);
    VTEncoderSessionEmitEncodedFrame(
        s->session, frameHandle, sbuf ? noErr : kVTVideoEncoderMalfunctionErr,
        sbuf ? kVTEncodeInfo_Asynchronous : 0, sbuf);
    if (sbuf) CFRelease(sbuf);
    return;
  }

  // In Pass 1, record cleanroom frame stats into the in-memory plan and (when
  // present) into VideoToolbox's VTMultiPassStorageRef.
  if (s->cfg.multiPassPhase == VCNENC_MP_PASS1) {
    VcnEncPass1Record rec;
    vcnenc_packet_to_pass1_record(pkt, &rec);
    (void)vcnenc_mp_plan_add(&s->multiPassPlan, &rec);
    if (s->multiPassStorage && VTMultiPassStorageSetDataAtTimeStamp) {
      CFDataRef data = CFDataCreate(kCFAllocatorDefault, (const UInt8*)&rec,
                                    (CFIndex)sizeof(rec));
      if (data) {
        CMTime ts = CMTimeMake(pkt->ptsValue,
                               pkt->ptsTimescale ? pkt->ptsTimescale : 1);
        (void)VTMultiPassStorageSetDataAtTimeStamp(
            s->multiPassStorage, VCNENC_MP_MAGIC, ts, data);
        CFRelease(data);
      }
    }
  }

  CMSampleBufferRef sbuf = NULL;
  if (pkt->bitstreamData && pkt->bitstreamBytes > 0) {
    CMBlockBufferRef bb = NULL;
    OSStatus br = CMBlockBufferCreateWithMemoryBlock(
        kCFAllocatorDefault, NULL, pkt->bitstreamBytes, kCFAllocatorDefault,
        NULL, 0, pkt->bitstreamBytes, kCMBlockBufferAssureMemoryNowFlag, &bb);
    if (br == noErr && bb) {
      br = CMBlockBufferReplaceDataBytes(pkt->bitstreamData, bb, 0,
                                         pkt->bitstreamBytes);
      if (br == noErr) {
        CMSampleTimingInfo timing = {
            .duration = CMTimeMake(pkt->durValue,
                                   pkt->durTimescale ? pkt->durTimescale : 1),
            .presentationTimeStamp =
                CMTimeMake(pkt->ptsValue,
                           pkt->ptsTimescale ? pkt->ptsTimescale : 1),
            .decodeTimeStamp = kCMTimeInvalid,
        };
        size_t sz = pkt->bitstreamBytes;
        (void)CMSampleBufferCreateReady(kCFAllocatorDefault, bb, NULL, 1, 1,
                                        &timing, 1, &sz, &sbuf);
      }
      CFRelease(bb);
    }
  }
  VTEncoderSessionEmitEncodedFrame(s->session, frameHandle, noErr,
                                   kVTEncodeInfo_Asynchronous, sbuf);
  if (sbuf) CFRelease(sbuf);
}

static void vtenc_drain_locked(VcnVTEncState* s) {
  if (!s || !s->enc) return;
  while (vcnenc_inflight_count(s->enc) > 0) {
    VcnEncPacket pkt;
    if (vcnenc_poll_complete(s->enc, &pkt) == VCNENC_OK) {
      vtenc_emit_packet(s, &pkt);
    } else {
      vtenc_emit_packet(s, &pkt);
      break;
    }
  }
}

static OSStatus vtenc_apply_property_locked(VcnVTEncState* s, CFStringRef key,
                                            CFTypeRef val) {
  if (!s || !key) return kVTParameterErr;
  int32_t i32 = 0;
  bool b = false;

  if (CFEqual(key, kVTCompressionPropertyKey_AverageBitRate)) {
    if (!vtenc_cf_get_int32(val, &i32) || i32 <= 0) return kVTParameterErr;
    s->cfg.targetBitrateBps = (uint32_t)i32;
    if (s->enc) (void)vcnenc_set_bitrate(s->enc, s->cfg.targetBitrateBps,
                                         s->cfg.peakBitrateBps);
    return noErr;
  }
  if (CFEqual(key, kVTCompressionPropertyKey_ExpectedFrameRate)) {
    if (!vtenc_cf_get_int32(val, &i32) || i32 <= 0) return kVTParameterErr;
    s->cfg.fpsNum = (uint32_t)i32;
    s->cfg.fpsDen = 1u;
    if (s->enc) (void)vcnenc_set_framerate(s->enc, s->cfg.fpsNum, 1u);
    return noErr;
  }
  if (CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameInterval)) {
    if (!vtenc_cf_get_int32(val, &i32) || i32 <= 0) return kVTParameterErr;
    s->cfg.gopLength = (uint32_t)i32;
    if (s->enc) (void)vcnenc_set_gop_length(s->enc, s->cfg.gopLength);
    return noErr;
  }
  if (CFEqual(key, kVTCompressionPropertyKey_RealTime)) {
    if (!vtenc_cf_get_bool(val, &b)) return kVTParameterErr;
    s->cfg.realTime = b;
    return noErr;
  }
  if (CFEqual(key, kVCNProp_EnableLowLatencyRateControl)) {
    if (!vtenc_cf_get_bool(val, &b)) return kVTParameterErr;
    if (b) s->cfg.rcMode = VCNENC_RC_LLRC_CBR;
    return noErr;
  }
  if (CFEqual(key, kVTCompressionPropertyKey_ProfileLevel)) {
    if (val && CFGetTypeID(val) == CFStringGetTypeID()) {
      if (CFEqual(val, kVTProfileLevel_HEVC_Main10_AutoLevel)) {
        if (s->codec != VCNENC_CODEC_HEVC) return kVTPropertyNotSupportedErr;
        s->cfg.tenBit = true;
      } else if (CFEqual(val, kVTProfileLevel_HEVC_Main_AutoLevel)) {
        s->cfg.tenBit = false;
      }
      return noErr;
    }
    return kVTParameterErr;
  }
  if (CFEqual(key, kVCNProp_PresetMode)) {
    if (!vtenc_cf_get_int32(val, &i32) || i32 < 0 || i32 > 2)
      return kVTParameterErr;
    s->cfg.preset = (VcnEncPreset)i32;
    if (s->enc) (void)vcnenc_set_preset(s->enc, s->cfg.preset);
    return noErr;
  }
  if (CFEqual(key, kVCNProp_DeblockCbQpOffset)) {
    if (!vtenc_cf_get_int32(val, &i32)) return kVTParameterErr;
    s->cfg.hevcDeblockCbQpOffset = i32;
    return noErr;
  }
  if (CFEqual(key, kVCNProp_DeblockCrQpOffset)) {
    if (!vtenc_cf_get_int32(val, &i32)) return kVTParameterErr;
    s->cfg.hevcDeblockCrQpOffset = i32;
    return noErr;
  }
  if (CFEqual(key, kVCNProp_MultiPassStorage)) {
    if (s->multiPassStorage) {
      CFRelease(s->multiPassStorage);
      s->multiPassStorage = NULL;
    }
    if (val) {
      s->multiPassStorage = (VTMultiPassStorageRef)CFRetain(val);
      if (s->cfg.multiPassPhase == VCNENC_MP_OFF) {
        s->cfg.multiPassPhase = VCNENC_MP_PASS1;
      }
    } else {
      s->cfg.multiPassPhase = VCNENC_MP_OFF;
    }
    return noErr;
  }
  if (CFEqual(key, kVCNProp_MultiPassPhase)) {
    if (!vtenc_cf_get_int32(val, &i32) || i32 < 0 || i32 > 2)
      return kVTParameterErr;
    s->cfg.multiPassPhase = (VcnEncMultiPassPhase)i32;
    if (s->cfg.multiPassPhase == VCNENC_MP_PASS2) {
      s->pass2Cursor = 0;
    }
    if (s->enc) {
      (void)vcnenc_set_multipass_phase(s->enc, s->cfg.multiPassPhase);
    }
    return noErr;
  }
  return kVTPropertyNotSupportedErr;
}

static OSStatus vtenc_base_invalidate(CMBaseObjectRef obj) {
  VcnVTEncStorage* st = (VcnVTEncStorage*)CMBaseObjectGetDerivedStorage(obj);
  if (!st || !st->state) return noErr;
  VcnVTEncState* s = st->state;
  pthread_mutex_lock(&s->lock);
  s->invalidated = true;
  vtenc_drain_locked(s);
  if (s->enc) {
    vcnenc_destroy(s->enc);
    s->enc = NULL;
  }
  pthread_mutex_unlock(&s->lock);
  return noErr;
}

static void vtenc_base_finalize(CMBaseObjectRef obj) {
  VcnVTEncStorage* st = (VcnVTEncStorage*)CMBaseObjectGetDerivedStorage(obj);
  if (!st || !st->state) return;
  VcnVTEncState* s = st->state;
  st->state = NULL;
  if (s->enc) {
    vcnenc_destroy(s->enc);
    s->enc = NULL;
  }
  if (s->multiPassStorage) {
    CFRelease(s->multiPassStorage);
    s->multiPassStorage = NULL;
  }
  vcnenc_mp_plan_free(&s->multiPassPlan);
  vtenc_drop_format(s);
  if (s->queue) dispatch_release(s->queue);
  pthread_mutex_destroy(&s->lock);
  free(s);
}

static CFStringRef vtenc_base_copy_debug_desc(CMBaseObjectRef obj) {
  VcnVTEncStorage* st = (VcnVTEncStorage*)CMBaseObjectGetDerivedStorage(obj);
  const char* name = (st && st->state) ? st->state->name : "VCNVideoEncoder";
  return CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
}

static OSStatus vtenc_base_copy_property(CMBaseObjectRef obj, CFStringRef key,
                                         CFAllocatorRef alloc, void* out) {
  if (!key || !out) return kVTParameterErr;
  VcnVTEncStorage* st = (VcnVTEncStorage*)CMBaseObjectGetDerivedStorage(obj);
  if (!st || !st->state) return kVTInvalidSessionErr;
  VcnVTEncState* s = st->state;

  if (CFEqual(key, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder)) {
    *(CFBooleanRef*)out = kCFBooleanTrue;
    return noErr;
  }
  pthread_mutex_lock(&s->lock);
  OSStatus r = kVTPropertyNotSupportedErr;
  if (CFEqual(key, kVTCompressionPropertyKey_AverageBitRate)) {
    int32_t v = (int32_t)s->cfg.targetBitrateBps;
    *(CFNumberRef*)out = CFNumberCreate(alloc, kCFNumberSInt32Type, &v);
    r = *(CFNumberRef*)out ? noErr : kVTAllocationFailedErr;
  } else if (CFEqual(key, kVTCompressionPropertyKey_RealTime)) {
    *(CFBooleanRef*)out = s->cfg.realTime ? kCFBooleanTrue : kCFBooleanFalse;
    r = noErr;
  } else if (CFEqual(key, kVCNProp_EnableLowLatencyRateControl)) {
    *(CFBooleanRef*)out = (s->cfg.rcMode == VCNENC_RC_LLRC_CBR)
                              ? kCFBooleanTrue
                              : kCFBooleanFalse;
    r = noErr;
  }
  pthread_mutex_unlock(&s->lock);
  return r;
}

static OSStatus vtenc_base_set_property(CMBaseObjectRef obj, CFStringRef key,
                                        CFTypeRef val) {
  VcnVTEncStorage* st = (VcnVTEncStorage*)CMBaseObjectGetDerivedStorage(obj);
  if (!st || !st->state) return kVTInvalidSessionErr;
  VcnVTEncState* s = st->state;
  pthread_mutex_lock(&s->lock);
  OSStatus r = vtenc_apply_property_locked(s, key, val);
  pthread_mutex_unlock(&s->lock);
  return r;
}

static OSStatus vtenc_begin_session(VTVideoEncoderRef enc,
                                    VTEncoderSessionRef session,
                                    CFDictionaryRef encoderSpec,
                                    CFDictionaryRef srcAttrs) {
  (void)encoderSpec;
  VcnVTEncState* s = vtenc_state_of(enc);
  if (!s || !session) return kVTParameterErr;

  pthread_mutex_lock(&s->lock);
  s->session = session;
  s->invalidated = false;
  s->prepared = false;

  if (srcAttrs) {
    int32_t w = 0, h = 0, pf = 0;
    if (vtenc_cf_get_int32(CFDictionaryGetValue(srcAttrs, kCVPixelBufferWidthKey),
                           &w) &&
        w > 0) {
      s->cfg.width = (uint32_t)w;
    }
    if (vtenc_cf_get_int32(
            CFDictionaryGetValue(srcAttrs, kCVPixelBufferHeightKey), &h) &&
        h > 0) {
      s->cfg.height = (uint32_t)h;
    }
    if (vtenc_cf_get_int32(
            CFDictionaryGetValue(srcAttrs, kCVPixelBufferPixelFormatTypeKey),
            &pf)) {
      if (pf == (int32_t)kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange &&
          s->codec == VCNENC_CODEC_HEVC) {
        s->cfg.tenBit = true;
      }
    }
  }
  if (s->cfg.width == 0) s->cfg.width = 1920u;
  if (s->cfg.height == 0) s->cfg.height = 1080u;

  CFDictionaryRef attrs =
      vtenc_copy_pixel_buffer_attrs(s->cfg.width, s->cfg.height, s->cfg.tenBit);
  pthread_mutex_unlock(&s->lock);

  if (!attrs) return kVTAllocationFailedErr;
  VTEncoderSessionSetPixelBufferAttributes(session, attrs);
  CFRelease(attrs);
  return noErr;
}

static OSStatus vtenc_prepare_locked(VcnVTEncState* s) {
  if (s->prepared && s->enc) return noErr;
  if (!s->hasBackend) return kVTVideoEncoderNotAvailableNowErr;
  if (s->enc) {
    vcnenc_destroy(s->enc);
    s->enc = NULL;
  }
  vtenc_drop_format(s);  // a new encoder may write other parameter sets
  VcnEncStatus st = vcnenc_create(&s->cfg, &s->backend, &s->enc);
  if (st != VCNENC_OK) {
    if (st == VCNENC_ERR_UNSUPPORTED) return kVTParameterErr;
    if (st == VCNENC_ERR_NOT_ARMED) return kVTVideoEncoderNotAvailableNowErr;
    return kVTVideoEncoderMalfunctionErr;
  }
  s->prepared = true;
  return noErr;
}

static OSStatus vtenc_prepare_to_encode(VTVideoEncoderRef enc) {
  VcnVTEncState* s = vtenc_state_of(enc);
  if (!s) return kVTInvalidSessionErr;
  pthread_mutex_lock(&s->lock);
  OSStatus r = s->invalidated ? kVTInvalidSessionErr : vtenc_prepare_locked(s);
  pthread_mutex_unlock(&s->lock);
  return r;
}

static OSStatus vtenc_encode_frame(VTVideoEncoderRef enc,
                                   VTEncoderFrameRef frameHandle,
                                   CVImageBufferRef imageBuffer,
                                   CFDictionaryRef frameProperties,
                                   VTEncodeInfoFlags* infoFlagsOut, CMTime pts,
                                   CMTime duration) {
  if (infoFlagsOut) *infoFlagsOut = 0;
  VcnVTEncState* s = vtenc_state_of(enc);
  if (!s || !imageBuffer) return kVTParameterErr;

  pthread_mutex_lock(&s->lock);
  if (s->invalidated) {
    pthread_mutex_unlock(&s->lock);
    return kVTInvalidSessionErr;
  }
  OSStatus r = vtenc_prepare_locked(s);
  if (r != noErr) {
    pthread_mutex_unlock(&s->lock);
    return r;
  }

  // If both async slots are occupied, retire the oldest slot first to maintain
  // bounded double-buffered pipelining without stalling on a single frame.
  if (vcnenc_inflight_count(s->enc) >= VCNENC_MAX_INFLIGHT) {
    VcnEncPacket done;
    (void)vcnenc_poll_complete(s->enc, &done);
    vtenc_emit_packet(s, &done);
  }

  VcnEncFrameInput in;
  memset(&in, 0, sizeof(in));
  in.lumaPitchBytes = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(imageBuffer, 0);
  in.chromaPitchBytes = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(imageBuffer, 1);
  if (in.lumaPitchBytes == 0) in.lumaPitchBytes = s->cfg.width * (s->cfg.tenBit ? 2u : 1u);
  if (in.chromaPitchBytes == 0) in.chromaPitchBytes = in.lumaPitchBytes;
  in.alignedHeight = (uint32_t)CVPixelBufferGetHeight(imageBuffer);
  in.lumaGpuAddr = (uint64_t)(uintptr_t)imageBuffer;
  in.chromaGpuAddr = in.lumaGpuAddr + (uint64_t)in.lumaPitchBytes * in.alignedHeight;
  in.ptsValue = pts.value;
  in.ptsTimescale = pts.timescale;
  in.durValue = duration.value;
  in.durTimescale = duration.timescale;
  in.userContext = frameHandle;
  if (frameProperties) {
    bool forceKey = false;
    if (vtenc_cf_get_bool(
            CFDictionaryGetValue(frameProperties,
                                 kVTEncodeFrameOptionKey_ForceKeyFrame),
            &forceKey)) {
      in.forceKeyFrame = forceKey;
    }
  }

  // In Pass 2, apply the cleanroom rate-distortion budget decision for this
  // frame before submitting its VCN encode IB.
  if (s->cfg.multiPassPhase == VCNENC_MP_PASS2) {
    VcnEncPass2Decision dec;
    if (vcnenc_mp_plan_decide(&s->multiPassPlan, s->pass2Cursor,
                              s->cfg.targetBitrateBps, s->cfg.peakBitrateBps,
                              &dec)) {
      (void)vcnenc_set_bitrate(s->enc, dec.targetBitrateBps,
                               dec.peakBitrateBps);
      (void)vcnenc_set_qp(s->enc, dec.qpInit, dec.qpInit);
      if (dec.forceKeyFrame) in.forceKeyFrame = true;
    }
    s->pass2Cursor++;
  }

  VcnEncStatus st = vcnenc_submit_frame(s->enc, &in);
  pthread_mutex_unlock(&s->lock);
  if (st != VCNENC_OK) return kVTVideoEncoderMalfunctionErr;
  if (infoFlagsOut) *infoFlagsOut = kVTEncodeInfo_Asynchronous;
  return noErr;
}

static OSStatus vtenc_complete_frames(VTVideoEncoderRef enc,
                                      CMTime completeUntilPTS) {
  (void)completeUntilPTS;
  VcnVTEncState* s = vtenc_state_of(enc);
  if (!s) return kVTInvalidSessionErr;
  pthread_mutex_lock(&s->lock);
  vtenc_drain_locked(s);
  pthread_mutex_unlock(&s->lock);
  return noErr;
}

// ---- Version 3 HEIF/HEIC hardware tiled encode callbacks --------------------

static OSStatus vtenc_prepare_to_encode_tiles(VTVideoEncoderRef enc,
                                              Boolean tileEncode) {
  VcnVTEncState* s = vtenc_state_of(enc);
  if (!s) return kVTInvalidSessionErr;
  if (s->codec != VCNENC_CODEC_HEVC) return kVTPropertyNotSupportedErr;
  pthread_mutex_lock(&s->lock);
  if (s->invalidated) {
    pthread_mutex_unlock(&s->lock);
    return kVTInvalidSessionErr;
  }
  s->tileMode = (tileEncode != 0);
  s->cfg.stillImageTileMode = true;
  s->cfg.gopLength = 1u;
  s->cfg.rcMode = VCNENC_RC_CQP;
  s->tilesEncoded = 0u;
  OSStatus r = vtenc_prepare_locked(s);
  pthread_mutex_unlock(&s->lock);
  return r;
}

static OSStatus vtenc_encode_tile(VTVideoEncoderRef enc,
                                  VTEncoderFrameRef tileHandle,
                                  CVImageBufferRef tileBuffer,
                                  CFDictionaryRef tileProperties,
                                  VTEncodeInfoFlags* infoFlagsOut) {
  if (infoFlagsOut) *infoFlagsOut = 0;
  VcnVTEncState* s = vtenc_state_of(enc);
  if (!s || !tileBuffer) return kVTParameterErr;
  if (s->codec != VCNENC_CODEC_HEVC) return kVTPropertyNotSupportedErr;

  pthread_mutex_lock(&s->lock);
  if (s->invalidated) {
    pthread_mutex_unlock(&s->lock);
    return kVTInvalidSessionErr;
  }
  if (!s->tileMode) {
    s->tileMode = true;
    s->cfg.stillImageTileMode = true;
    s->cfg.gopLength = 1u;
    s->cfg.rcMode = VCNENC_RC_CQP;
  }
  uint32_t tileIdx = s->tilesEncoded++;
  pthread_mutex_unlock(&s->lock);

  // Encode each still-image tile as an independent intra HEVC picture.
  return vtenc_encode_frame(enc, tileHandle, tileBuffer, tileProperties,
                            infoFlagsOut, CMTimeMake((int64_t)tileIdx, 1),
                            CMTimeMake(1, 1));
}

static OSStatus vtenc_complete_tiles(VTVideoEncoderRef enc) {
  return vtenc_complete_frames(enc, kCMTimeInvalid);
}

static CFDictionaryRef vtenc_prop_desc(CFStringRef type, CFStringRef rw) {
  const void* k[] = {kVTPropertyTypeKey, kVTPropertyReadWriteStatusKey};
  const void* v[] = {type, rw};
  return CFDictionaryCreate(NULL, k, v, 2, &kCFTypeDictionaryKeyCallBacks,
                            &kCFTypeDictionaryValueCallBacks);
}

static OSStatus vtenc_copy_supported_properties(VTVideoEncoderRef enc,
                                                CFDictionaryRef* outDict) {
  if (!outDict) return kVTParameterErr;
  *outDict = NULL;
  VcnVTEncState* s = vtenc_state_of(enc);
  if (!s) return kVTInvalidSessionErr;

  CFMutableDictionaryRef d = CFDictionaryCreateMutable(
      NULL, 0, &kCFTypeDictionaryKeyCallBacks,
      &kCFTypeDictionaryValueCallBacks);
  if (!d) return kVTAllocationFailedErr;

  CFDictionaryRef roBool =
      vtenc_prop_desc(kVTPropertyType_Boolean, kVTPropertyReadWriteStatus_ReadOnly);
  CFDictionaryRef rwBool = vtenc_prop_desc(
      kVTPropertyType_Boolean, kVTPropertyReadWriteStatus_ReadWrite);
  CFDictionaryRef rwNum = vtenc_prop_desc(
      kVTPropertyType_Number, kVTPropertyReadWriteStatus_ReadWrite);
  CFDictionaryRef rwStr = vtenc_prop_desc(
      kVTPropertyType_Enumeration, kVTPropertyReadWriteStatus_ReadWrite);

  if (!roBool || !rwBool || !rwNum || !rwStr) {
    if (roBool) CFRelease(roBool);
    if (rwBool) CFRelease(rwBool);
    if (rwNum) CFRelease(rwNum);
    if (rwStr) CFRelease(rwStr);
    CFRelease(d);
    return kVTAllocationFailedErr;
  }

  CFDictionarySetValue(
      d, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, roBool);
  CFDictionarySetValue(d, kVTCompressionPropertyKey_RealTime, rwBool);
  CFDictionarySetValue(d, kVTCompressionPropertyKey_AverageBitRate, rwNum);
  CFDictionarySetValue(d, kVTCompressionPropertyKey_ExpectedFrameRate, rwNum);
  CFDictionarySetValue(d, kVTCompressionPropertyKey_MaxKeyFrameInterval, rwNum);
  CFDictionarySetValue(d, kVTCompressionPropertyKey_ProfileLevel, rwStr);
  CFDictionarySetValue(d, kVCNProp_EnableLowLatencyRateControl,
                       rwBool);
  CFDictionarySetValue(d, kVCNProp_PresetMode, rwNum);
  CFDictionarySetValue(d, kVCNProp_MultiPassStorage, rwStr);
  CFDictionarySetValue(d, kVCNProp_MultiPassPhase, rwNum);
  if (s->codec == VCNENC_CODEC_HEVC) {
    CFDictionarySetValue(d, kVCNProp_DeblockCbQpOffset, rwNum);
    CFDictionarySetValue(d, kVCNProp_DeblockCrQpOffset, rwNum);
    CFDictionarySetValue(d, kVCNProp_TileEncoderSupported, roBool);
  }

  CFRelease(roBool);
  CFRelease(rwBool);
  CFRelease(rwNum);
  CFRelease(rwStr);
  *outDict = d;
  return noErr;
}

static void vtenc_apply_dict_cb(const void* key, const void* val, void* ctx) {
  VcnVTEncState* s = (VcnVTEncState*)ctx;
  if (key && CFGetTypeID(key) == CFStringGetTypeID()) {
    (void)vtenc_apply_property_locked(s, (CFStringRef)key, (CFTypeRef)val);
  }
}

static OSStatus vtenc_set_properties(VTVideoEncoderRef enc,
                                     CFDictionaryRef props) {
  VcnVTEncState* s = vtenc_state_of(enc);
  if (!s) return kVTInvalidSessionErr;
  if (!props) return noErr;
  pthread_mutex_lock(&s->lock);
  CFDictionaryApplyFunction(props, vtenc_apply_dict_cb, s);
  pthread_mutex_unlock(&s->lock);
  return noErr;
}

static OSStatus vtenc_copy_serializable_properties(VTVideoEncoderRef enc,
                                                   CFAllocatorRef alloc,
                                                   CFDictionaryRef* outDict) {
  if (!outDict) return kVTParameterErr;
  *outDict = NULL;
  VcnVTEncState* s = vtenc_state_of(enc);
  if (!s) return kVTInvalidSessionErr;
  pthread_mutex_lock(&s->lock);
  int32_t br = (int32_t)s->cfg.targetBitrateBps;
  int32_t fps = (int32_t)s->cfg.fpsNum;
  pthread_mutex_unlock(&s->lock);

  CFNumberRef cfBr = CFNumberCreate(alloc, kCFNumberSInt32Type, &br);
  CFNumberRef cfFps = CFNumberCreate(alloc, kCFNumberSInt32Type, &fps);
  if (!cfBr || !cfFps) {
    if (cfBr) CFRelease(cfBr);
    if (cfFps) CFRelease(cfFps);
    return kVTAllocationFailedErr;
  }
  const void* k[] = {kVTCompressionPropertyKey_AverageBitRate,
                     kVTCompressionPropertyKey_ExpectedFrameRate};
  const void* v[] = {cfBr, cfFps};
  *outDict = CFDictionaryCreate(alloc, k, v, 2, &kCFTypeDictionaryKeyCallBacks,
                                &kCFTypeDictionaryValueCallBacks);
  CFRelease(cfBr);
  CFRelease(cfFps);
  return *outDict ? noErr : kVTAllocationFailedErr;
}

static const VTEncCMBaseClass kVTEncBaseClass = {
    .version = 1,
    .derivedStorageSize = sizeof(VcnVTEncStorage),
    .invalidate = vtenc_base_invalidate,
    .finalize = vtenc_base_finalize,
    .copyDebugDescription = vtenc_base_copy_debug_desc,
    .copyProperty = vtenc_base_copy_property,
    .setProperty = vtenc_base_set_property,
};

static const VTVideoEncoderClass kVTEncEncoderClass = {
    .version = 3,
    .beginSession = vtenc_begin_session,
    .encodeFrame = vtenc_encode_frame,
    .completeFrames = vtenc_complete_frames,
    .copySupportedPropertyDictionary = vtenc_copy_supported_properties,
    .setProperties = vtenc_set_properties,
    .copySerializableProperties = vtenc_copy_serializable_properties,
    .prepareToEncodeFrames = vtenc_prepare_to_encode,
    .prepareToEncodeTiles = vtenc_prepare_to_encode_tiles,
    .encodeTile = vtenc_encode_tile,
    .completeTiles = vtenc_complete_tiles,
};

static const VTVideoEncoderVTable kVTEncVTable = {
    NULL, &kVTEncBaseClass, &kVTEncEncoderClass};

static OSStatus vtenc_create_common(VcnEncCodec codec, FourCharCode expected,
                                    const char* name, FourCharCode requested,
                                    CFAllocatorRef alloc,
                                    const VcnEncBackend* optionalBackend,
                                    VTVideoEncoderRef* out) {
  if (!out) return kVTParameterErr;
  *out = NULL;
  if (requested != expected) return kVTCouldNotFindVideoEncoderErr;

  CMBaseObjectRef obj = NULL;
  OSStatus r = CMDerivedObjectCreate(alloc, &kVTEncVTable,
                                     VTVideoEncoderGetClassID(), &obj);
  if (r || !obj) return r ? r : kVTAllocationFailedErr;

  VcnVTEncStorage* st = (VcnVTEncStorage*)CMBaseObjectGetDerivedStorage(obj);
  memset(st, 0, sizeof(*st));

  VcnVTEncState* s = (VcnVTEncState*)calloc(1, sizeof(*s));
  if (!s) {
    CFRelease(obj);
    return kVTAllocationFailedErr;
  }
  s->codec = codec;
  s->fourcc = expected;
  s->name = name;
  vcnenc_config_init(&s->cfg, codec, 1920u, 1080u);
  vcnenc_mp_plan_init(&s->multiPassPlan);
  if (optionalBackend) {
    s->backend = *optionalBackend;
    s->hasBackend = true;
  }
  pthread_mutex_init(&s->lock, NULL);
  s->queue = dispatch_queue_create("com.droga.vtvcnenc.encode",
                                   DISPATCH_QUEUE_SERIAL);
  st->state = s;
  *out = (VTVideoEncoderRef)obj;
  return noErr;
}

#endif  // VCNENC_VTENC_PLUGIN_H_
