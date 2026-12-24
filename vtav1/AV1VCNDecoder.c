// VideoToolbox decoder plugin for 'av01' on AMD VCN (macOS x86_64), built on
// vcnav1.
//
// ABI recovered from Apple's own plugins (AppleGVAVPXDecoder, AV1DecoderSW):
//   factory  OSStatus f(FourCharCode codec, CFAllocatorRef, VTVideoDecoderRef
//   *out) object   CMDerivedObjectCreate(alloc, &{0, &CMBaseClass,
//   &VTVideoDecoderClass}, VTVideoDecoderGetClassID(), &obj) CMBaseClass
//   (packed 4)  version 1, derivedStorageSize, equal, invalidate, finalize,
//                                   copyDebugDescription, copyProperty,
//                                   setProperty, notificationBarrier, handlers
//   VTVideoDecoderClass (packed 4)  version 3, startSession, decodeFrame,
//   copySupportedPropertyDictionary,
//                                   setProperties, copySerializableProperties,
//                                   canAcceptFormatDescription,
//                                   finishDelayedFrames, (tile-decoder entries)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <mach/mach_time.h>
#include <os/log.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "../vcnav1/vcnav1.h"
#include "../vcncommon/vtcolor.h"
#include "../vcncommon/vtglobal.h"
#include "../vcncommon/vtpool.h"

// ---- private CoreMedia / VideoToolbox plugin SPI
// -------------------------------------------
typedef const void* CMBaseClassID;
typedef struct OpaqueCMBaseObject* CMBaseObjectRef;
typedef struct OpaqueVTVideoDecoder* VTVideoDecoderRef;
typedef struct OpaqueVTVideoDecoderSession* VTVideoDecoderSession;
typedef struct OpaqueVTVideoDecoderFrame* VTVideoDecoderFrame;
typedef struct OpaqueVTTileDecoderSession* VTTileDecoderSession;
typedef struct OpaqueVTTileDecoderFrame* VTTileDecoderFrame;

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
} CMBaseClass;

typedef struct {
  uint32_t version;
  OSStatus (*startSession)(VTVideoDecoderRef, VTVideoDecoderSession,
                           CMVideoFormatDescriptionRef);
  OSStatus (*decodeFrame)(VTVideoDecoderRef, VTVideoDecoderFrame,
                          CMSampleBufferRef, VTDecodeFrameFlags,
                          VTDecodeInfoFlags*);
  OSStatus (*copySupportedPropertyDictionary)(VTVideoDecoderRef,
                                              CFDictionaryRef*);
  OSStatus (*setProperties)(VTVideoDecoderRef, CFDictionaryRef);
  OSStatus (*copySerializableProperties)(VTVideoDecoderRef, CFAllocatorRef,
                                         CFDictionaryRef*);
  Boolean (*canAcceptFormatDescription)(VTVideoDecoderRef,
                                        CMFormatDescriptionRef);
  OSStatus (*finishDelayedFrames)(VTVideoDecoderRef);
  OSStatus (*startTileSession)(VTVideoDecoderRef, VTTileDecoderSession,
                               CMVideoFormatDescriptionRef);
  // The tile's sample, two values VideoToolbox passes on from the client
  // (CMPhoto: 0, and the tile's width | height << 32), the destination
  // buffer, where in it the picture goes (x in the low 31 bits, y in the
  // high 32), the flags.
  OSStatus (*decodeTile)(VTVideoDecoderRef, VTTileDecoderFrame,
                         CMSampleBufferRef, uint64_t, uint64_t,
                         CVPixelBufferRef, uint64_t, VTDecodeFrameFlags,
                         VTDecodeInfoFlags*);
  void* reserved[4];
} VTVideoDecoderClass;
#pragma pack(pop)
_Static_assert(__builtin_offsetof(VTVideoDecoderClass, startTileSession) == 0x3C,
               "startTileSession vtable offset");
_Static_assert(__builtin_offsetof(VTVideoDecoderClass, decodeTile) == 0x44,
               "decodeTile vtable offset");

typedef struct {
  void* reserved;
  const CMBaseClass* baseClass;
  const VTVideoDecoderClass* decoderClass;
} VTVideoDecoderVTable;

extern OSStatus CMDerivedObjectCreate(CFAllocatorRef, const void* vtable,
                                      CMBaseClassID, CMBaseObjectRef*);
extern void* CMBaseObjectGetDerivedStorage(CMBaseObjectRef);
extern CMBaseClassID VTVideoDecoderGetClassID(void);
extern CMBaseObjectRef VTVideoDecoderGetCMBaseObject(VTVideoDecoderRef);
extern OSStatus VTDecoderSessionSetPixelBufferAttributes(VTVideoDecoderSession,
                                                         CFDictionaryRef);
// The destination pixel buffer attributes the client gave its session (not
// retained).
extern CFDictionaryRef VTDecoderSessionGetDestinationPixelBufferAttributes(
    VTVideoDecoderSession);
extern CVPixelBufferPoolRef VTDecoderSessionGetPixelBufferPool(
    VTVideoDecoderSession);
extern OSStatus VTDecoderSessionEmitDecodedFrame(VTVideoDecoderSession,
                                                 VTVideoDecoderFrame, OSStatus,
                                                 VTDecodeInfoFlags,
                                                 CVImageBufferRef);
// The first dictionary holds pixel buffer attributes for the destination
// buffers, the second the kVTTileDecoderRequirement_* values (none here).
extern OSStatus VTTileDecoderSessionSetTileDecodeRequirements(
    VTTileDecoderSession, CFDictionaryRef, CFDictionaryRef);
// The image is the destination buffer the tile was decoded into (NULL: the
// one VideoToolbox passed, which it retains until the tile is emitted).
extern OSStatus VTTileDecoderSessionEmitDecodedTile(VTTileDecoderSession,
                                                    VTTileDecoderFrame,
                                                    OSStatus, VTDecodeInfoFlags,
                                                    CVImageBufferRef);

// ---- decoder instance
// ----------------------------------------------------------------------
// What the decode queue and the calls still inside the plug-in use. It lives
// apart from the CoreMedia storage, which CoreMedia frees as soon as finalize
// returns, and it is counted: the storage holds one reference, each queued
// frame one and each call in the plug-in one, and the last to let go frees
// it. finalize can run on the decode queue (a host that lets go of its session
// from inside its output callback), where it may wait for nothing: the frames
// still queued and a call waiting for the queue then find the state alive,
// closed, and emit nothing.
typedef struct {
  VTVideoDecoderSession session;
  // Set by a tile session start (AVIF stills); under lock.
  VTTileDecoderSession tileSession;
  CVPixelBufferPoolRef vtPool;
  bool vtPoolCompatible;
  bool realTime;
  uint32_t minPoolBuffers;
  // kVTDecompressionPropertyKey_PropagatePerFrameHDRDisplayMetadata set to
  // false: no HDR10+ on the pictures. Under meta.
  bool noPerFrameHDR;
  VcnAV1* vcn;
  int32_t width, height;
  bool tenBit;
  // What the format description of the running session says about colour;
  // under lock.
  VcnColor fmtColor;
  // Set by invalidate once the queue is drained, and by finalize: nothing is
  // emitted any more.
  bool invalidated;
  CVPixelBufferRef
      lastFrame;  // retained output of the temporal unit being decoded
  VcnGeometry lastGeom;
  pthread_mutex_t lock;
  // What canAcceptFormatDescription reads, under meta. A decode holds lock
  // for as long as the GPU takes; meta is never held across a driver call.
  pthread_mutex_t meta;
  CMVideoFormatDescriptionRef format;  // of the running session; NULL: none
  bool broken;  // the session failed as a device: it decodes nothing more
  // Also under meta. closing: invalidate or finalize has begun, frames are
  // refused. callers: decodeFrame calls from outside the decode queue that
  // are still in the plug-in (waiting for a slot, queuing, or decoding at
  // once); idle is signalled when the count drops to 0.
  bool closing;
  int callers;
  pthread_cond_t idle;
  dispatch_queue_t
      queue;  // serial: frames are decoded (and emitted) in submission order
  dispatch_semaphore_t slots;  // bounds frames queued but not yet decoded
  // stats, logged every STATS_EVERY frames: decode = vcnav1_decode time, queue
  // = enqueue -> start
  int st_n, st_over, st_depth_max, depth;
  double st_dec_sum, st_dec_max, st_q_sum, st_q_max, st_t0;
  // frame time of the stream (ms, 0 until known) and the last sample's time
  double st_frame_ms, st_frame_sum;
  CMTime st_last_pts;
  int refs;  // see above; changed with atomics only
} State;

// The CoreMedia storage of the decoder object.
typedef struct {
  State* state;  // NULL once finalized
} Storage;

#define STATS_EVERY 120

// Frames that may wait in the queue. The VCN still runs one command at a time
// (like AppleGVA); the queue only lets the caller keep feeding samples while
// the previous one decodes.
#define MAX_QUEUED 4

static os_log_t logger(void) {
  static os_log_t l;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    l = os_log_create("com.droga.vtav1vcn", "decoder");
  });
  return l;
}

// Driver sessions of this plug-in in this process, for the log: a host that
// keeps creating sessions without ending them shows up as a growing "live".
static long g_started, g_ended, g_live;

// Sets the format canAcceptFormatDescription compares with (NULL: none), for
// a session that starts or ends. Either way the session is not broken.
static void set_format(State* s, CMVideoFormatDescriptionRef fmt) {
  pthread_mutex_lock(&s->meta);
  CMVideoFormatDescriptionRef old = s->format;
  s->format = fmt ? (CMVideoFormatDescriptionRef)CFRetain(fmt) : NULL;
  s->broken = false;
  pthread_mutex_unlock(&s->meta);
  if (old) CFRelease(old);
}

// Ends the decoder session, if there is one, and logs it with the counts. The
// caller holds s->lock or is the only one left using s.
static void end_session(State* s, const char* why) {
  set_format(s, NULL);
  if (!s->vcn) return;
  vcnav1_destroy(s->vcn);
  s->vcn = NULL;
  long ended = __atomic_add_fetch(&g_ended, 1, __ATOMIC_RELAXED),
       live = __atomic_sub_fetch(&g_live, 1, __ATOMIC_RELAXED),
       started = __atomic_load_n(&g_started, __ATOMIC_RELAXED);
  os_log_info(logger(),
              "session %dx%d ended (%{public}s): %ld started, %ld ended, %ld "
              "live in this process",
              s->width, s->height, why, started, ended, live);
}

static State* state_retain(State* s) {
  __atomic_add_fetch(&s->refs, 1, __ATOMIC_RELAXED);
  return s;
}
// The last one frees the state. Nothing is queued and no call is inside the
// plug-in by then: no lock is held, nobody waits on the semaphore and every
// slot has been given back.
static void state_release(State* s) {
  if (__atomic_sub_fetch(&s->refs, 1, __ATOMIC_ACQ_REL)) return;
  end_session(s, "finalized");  // finalize ended it already: only the format
  if (s->lastFrame) CVPixelBufferRelease(s->lastFrame);
  if (s->vtPool) CVPixelBufferPoolRelease(s->vtPool);
  if (s->queue) dispatch_release(s->queue);
  if (s->slots) dispatch_release(s->slots);
  pthread_mutex_destroy(&s->lock);
  pthread_mutex_destroy(&s->meta);
  pthread_cond_destroy(&s->idle);
  free(s);
}

// The state of a decoder, without a reference: for calls that wait for
// nothing.
static State* state_of(VTVideoDecoderRef dec) {
  Storage* st =
      CMBaseObjectGetDerivedStorage(VTVideoDecoderGetCMBaseObject(dec));
  return __atomic_load_n(&st->state, __ATOMIC_ACQUIRE);
}
// The same with a reference, for a call that may wait for the decode queue:
// it keeps the state alive until the call lets go, also if the decoder is
// finalized meanwhile. NULL after finalize.
static State* state_enter(VTVideoDecoderRef dec) {
  State* s = state_of(dec);
  return s ? state_retain(s) : NULL;
}

// Marks the decode queue. The output callback runs on it, and a call made from
// inside the callback must not wait for the queue, which is busy running it.
static char kQueueKey;
static bool on_queue(State* s) {
  return dispatch_get_specific(&kQueueKey) == s;
}
// Waits until every queued frame has been emitted, also those queued from
// inside the callback while it waited. From inside the callback the frames
// queued after the running one cannot be waited for.
static void drain(State* s) {
  if (!s->queue || on_queue(s)) return;
  do
    dispatch_sync(s->queue, ^{
                  });
  while (__atomic_load_n(&s->depth, __ATOMIC_RELAXED) > 0);
}

// A decodeFrame call from outside the decode queue counts itself in callers
// for as long as it runs. Returns false, counting nothing, once invalidate or
// finalize has begun.
static bool enter_call(State* s, bool counted) {
  pthread_mutex_lock(&s->meta);
  bool open = !s->closing;
  if (open && counted) s->callers++;
  pthread_mutex_unlock(&s->meta);
  return open;
}
static void leave_call(State* s) {
  pthread_mutex_lock(&s->meta);
  if (--s->callers == 0) pthread_cond_broadcast(&s->idle);
  pthread_mutex_unlock(&s->meta);
}
static bool is_closing(State* s) {
  pthread_mutex_lock(&s->meta);
  bool closing = s->closing;
  pthread_mutex_unlock(&s->meta);
  return closing;
}
// Refuses frames from now on and waits for the decodeFrame calls still on
// their way in: drain() only sees frames already queued, and a call that
// waits for a slot has not queued its frame yet. From the decode queue (the
// output callback) nothing is waited for: a call waiting for a slot may be
// waiting for the frame whose callback this is. Such a call refuses its frame
// once it gets the slot. Its own reference keeps the state until it has
// left, as each queued frame's own does until the frame has run, also when
// finalize runs on the queue.
static void close_calls(State* s) {
  pthread_mutex_lock(&s->meta);
  s->closing = true;
  if (!on_queue(s))
    while (s->callers > 0) pthread_cond_wait(&s->idle, &s->meta);
  pthread_mutex_unlock(&s->meta);
}

static CFDataRef copy_av1C(CMFormatDescriptionRef fmt) {
  CFDictionaryRef atoms = CMFormatDescriptionGetExtension(
      fmt, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
  if (!atoms || CFGetTypeID(atoms) != CFDictionaryGetTypeID()) return NULL;
  CFTypeRef v = CFDictionaryGetValue(atoms, CFSTR("av1C"));
  if (!v) return NULL;
  if (CFGetTypeID(v) == CFDataGetTypeID()) return CFRetain(v);
  if (CFGetTypeID(v) == CFArrayGetTypeID() && CFArrayGetCount(v) > 0) {
    CFTypeRef e = CFArrayGetValueAtIndex(v, 0);
    if (CFGetTypeID(e) == CFDataGetTypeID()) return CFRetain(e);
  }
  return NULL;
}

// ---- CMBaseClass
// ---------------------------------------------------------------------------
static OSStatus base_invalidate(CMBaseObjectRef obj) {
  Storage* st = CMBaseObjectGetDerivedStorage(obj);
  State* s = __atomic_load_n(&st->state, __ATOMIC_ACQUIRE);
  if (!s) return noErr;
  state_retain(s);
  // Frames handed in from now on are refused; the ones already queued are
  // still emitted.
  close_calls(s);
  drain(s);
  pthread_mutex_lock(&s->lock);
  // None is emitted any more.
  __atomic_store_n(&s->invalidated, true, __ATOMIC_RELAXED);
  end_session(s, "invalidated");
  pthread_mutex_unlock(&s->lock);
  state_release(s);
  return noErr;
}

// Off the decode queue this waits, as invalidate does, for the calls still on
// their way in and for every queued frame. On the queue (the host let go of
// the decoder from inside its output callback) it waits for neither: the
// frames queued behind the running one and a call waiting for the queue on
// another thread still hold the state, run after this returns and emit
// nothing. Either way the session ends here, once, under lock: a decode holds
// lock for as long as the GPU works on its frame, and on the queue the frame
// whose callback this is has finished with the GPU before it emits.
static void base_finalize(CMBaseObjectRef obj) {
  Storage* st = CMBaseObjectGetDerivedStorage(obj);
  State* s = __atomic_exchange_n(&st->state, NULL, __ATOMIC_ACQ_REL);
  if (!s) return;
  close_calls(s);
  drain(s);
  pthread_mutex_lock(&s->lock);
  __atomic_store_n(&s->invalidated, true, __ATOMIC_RELAXED);
  end_session(s, "finalized");  // releases the format too
  pthread_mutex_unlock(&s->lock);
  state_release(s);  // the storage's reference: the last one frees the state
}

static CFStringRef base_copy_debug_description(CMBaseObjectRef obj) {
  return CFStringCreateWithFormat(NULL, NULL, CFSTR("<AV1 VCN Decoder %p>"),
                                  obj);
}

static OSStatus base_copy_property(CMBaseObjectRef obj, CFStringRef key,
                                   CFAllocatorRef alloc, void* out) {
  if (!key || !out) return kVTParameterErr;
  if (CFEqual(
          key,
          kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder)) {
    *(CFTypeRef*)out = CFRetain(kCFBooleanTrue);
    return noErr;
  }
  if (CFEqual(key, kVTDecompressionPropertyKey_ThreadCount)) {
    int32_t one = 1;
    *(CFTypeRef*)out = CFNumberCreate(alloc, kCFNumberSInt32Type, &one);
    return *(CFTypeRef*)out ? noErr : kVTAllocationFailedErr;
  }
  Storage* st = CMBaseObjectGetDerivedStorage(obj);
  State* s = st ? __atomic_load_n(&st->state, __ATOMIC_ACQUIRE) : NULL;
  if (!s) return kVTPropertyNotSupportedErr;
  if (CFEqual(key, kVTDecompressionPropertyKey_RealTime)) {
    pthread_mutex_lock(&s->meta);
    bool rt = s->realTime;
    pthread_mutex_unlock(&s->meta);
    *(CFTypeRef*)out = CFRetain(rt ? kCFBooleanTrue : kCFBooleanFalse);
    return noErr;
  }
  if (CFEqual(key,
              kVTDecompressionPropertyKey_OutputPoolRequestedMinimumBufferCount)) {
    pthread_mutex_lock(&s->meta);
    int32_t cnt = (int32_t)s->minPoolBuffers;
    pthread_mutex_unlock(&s->meta);
    *(CFTypeRef*)out = CFNumberCreate(alloc, kCFNumberSInt32Type, &cnt);
    return *(CFTypeRef*)out ? noErr : kVTAllocationFailedErr;
  }
  if (CFEqual(
          key,
          kVTDecompressionPropertyKey_PropagatePerFrameHDRDisplayMetadata)) {
    pthread_mutex_lock(&s->meta);
    bool off = s->noPerFrameHDR;
    pthread_mutex_unlock(&s->meta);
    *(CFTypeRef*)out = CFRetain(off ? kCFBooleanFalse : kCFBooleanTrue);
    return noErr;
  }
  return kVTPropertyNotSupportedErr;
}

static OSStatus base_set_property(CMBaseObjectRef obj, CFStringRef key,
                                  CFTypeRef value) {
  if (!key) return kVTParameterErr;
  Storage* st = CMBaseObjectGetDerivedStorage(obj);
  State* s = st ? __atomic_load_n(&st->state, __ATOMIC_ACQUIRE) : NULL;
  if (!s) return kVTInvalidSessionErr;
  if (CFEqual(key, kVTDecompressionPropertyKey_RealTime)) {
    if (!value || CFGetTypeID(value) != CFBooleanGetTypeID())
      return kVTParameterErr;
    pthread_mutex_lock(&s->meta);
    s->realTime = CFBooleanGetValue((CFBooleanRef)value);
    pthread_mutex_unlock(&s->meta);
    return noErr;
  }
  if (CFEqual(key,
              kVTDecompressionPropertyKey_OutputPoolRequestedMinimumBufferCount)) {
    int32_t cnt = 0;
    if (!value || CFGetTypeID(value) != CFNumberGetTypeID() ||
        !CFNumberGetValue((CFNumberRef)value, kCFNumberSInt32Type, &cnt) ||
        cnt < 0) {
      return kVTParameterErr;
    }
    pthread_mutex_lock(&s->meta);
    s->minPoolBuffers = (uint32_t)cnt;
    pthread_mutex_unlock(&s->meta);
    return noErr;
  }
  // Default true, as VideoToolbox documents it.
  if (CFEqual(
          key,
          kVTDecompressionPropertyKey_PropagatePerFrameHDRDisplayMetadata)) {
    if (!value || CFGetTypeID(value) != CFBooleanGetTypeID())
      return kVTParameterErr;
    pthread_mutex_lock(&s->meta);
    s->noPerFrameHDR = !CFBooleanGetValue((CFBooleanRef)value);
    pthread_mutex_unlock(&s->meta);
    return noErr;
  }
  return kVTPropertyNotSupportedErr;
}

// ---- VTVideoDecoderClass
// -------------------------------------------------------------------
static OSStatus start_session(State* s, VTVideoDecoderSession session,
                              CMVideoFormatDescriptionRef fmt) {
  if (!fmt) return kVTParameterErr;
  CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(fmt);
  if (dim.width <= 0 || dim.height <= 0)
    return kVTVideoDecoderUnsupportedDataFormatErr;
  // A second start replaces the decoder of the first one. Ending it drops its
  // format too: a start that fails must leave none that
  // canAcceptFormatDescription could match.
  drain(s);
  pthread_mutex_lock(&s->lock);
  end_session(s, "replaced by a new start");
  s->session = session;
  pthread_mutex_unlock(&s->lock);
  int32_t width = dim.width, height = dim.height;
  bool tenBit = false;
  VcnColor fmtColor;
  vt_color_from_format(fmt, &fmtColor);

  CFDataRef av1C = copy_av1C(fmt);
  const uint8_t* cfg = av1C ? CFDataGetBytePtr(av1C) : NULL;
  CFIndex cfgLen = av1C ? CFDataGetLength(av1C) : 0;
  if (cfg && cfgLen >= 4) {
    // av1C: marker|version, profile|level,
    // tier|high_bitdepth|twelve_bit|mono|ss_x|ss_y|csp, delay
    int profile = cfg[1] >> 5, high = (cfg[2] >> 6) & 1,
        twelve = (cfg[2] >> 5) & 1, mono = (cfg[2] >> 4) & 1;
    int ssx = (cfg[2] >> 3) & 1, ssy = (cfg[2] >> 2) & 1;
    if (profile != 0 || twelve || mono || !ssx || !ssy) {
      os_log_error(logger(),
                   "unsupported av1C profile %d twelve %d mono %d ss %d%d",
                   profile, twelve, mono, ssx, ssy);
      CFRelease(av1C);
      return kVTVideoDecoderUnsupportedDataFormatErr;
    }
    tenBit = high;
  }
  int32_t maxW = width > 4096 ? width : 4096,
          maxH = height > 2304 ? height : 2304;
  // Over the driver's AV1 limit: unsupported, so VideoToolbox picks another
  // decoder instead of failing in CreateContexts.
  if (width > VCNAV1_MAX_WIDTH || height > VCNAV1_MAX_HEIGHT) {
    if (av1C) CFRelease(av1C);
    return kVTVideoDecoderUnsupportedDataFormatErr;
  }
  char err[256] = "";
  __atomic_store_n(&vcnav1_gpu_armed, 1, __ATOMIC_RELAXED);
  VcnAV1* vcn = vcnav1_create(maxW, maxH, err, sizeof(err));
  if (!vcn) {
    os_log_error(logger(), "vcnav1_create: %{public}s", err);
    if (av1C) CFRelease(av1C);
    return kVTVideoDecoderNotAvailableNowErr;
  }
  // The new session is set up before anything else can see it: until it is
  // published below, neither invalidate nor a decode can reach it.
  int cr = cfg && cfgLen > 4 ? vcnav1_configure(vcn, cfg + 4, cfgLen - 4) : 0;
  if (cr)
    os_log_error(logger(), "configOBUs rejected: %{public}s",
                 vcnav1_last_error(vcn));
  if (av1C) CFRelease(av1C);
  // A sequence header the engine cannot decode: VideoToolbox can pick another
  // decoder.
  if (cr == VCNAV1_UNSUPPORTED) {
    vcnav1_destroy(vcn);
    return kVTVideoDecoderUnsupportedDataFormatErr;
  }

  CFDictionaryRef attrs =
      vcnav1_copy_pixel_buffer_attributes(width, height, tenBit);
  // Firefox asks for IOSurfaces its GPU process can look up by ID: without
  // them it shows a black picture (vtglobal.h).
  bool global = vcn_attrs_want_global(
      session ? VTDecoderSessionGetDestinationPixelBufferAttributes(session)
              : NULL);
  if (attrs && global) {
    CFDictionaryRef g = vcn_copy_attrs_global(attrs);
    CFRelease(attrs);
    attrs = g;
  }
  if (!attrs) {  // out of memory: no session rather than one with no attributes
    vcnav1_destroy(vcn);
    return kVTAllocationFailedErr;
  }
  vcnav1_set_global_surfaces(vcn, global);
  if (session) VTDecoderSessionSetPixelBufferAttributes(session, attrs);
  CFRelease(attrs);
  CVPixelBufferPoolRef vtPool =
      session ? VTDecoderSessionGetPixelBufferPool(session) : NULL;
  bool vtPoolOk = false;
  if (vtPool) {
    VcnPoolSpec poolSpec = {
        .width = (uint32_t)width,
        .height = (uint32_t)height,
        .tenBit = tenBit,
        .wantGlobal = global,
        .requirePortraitPitchGeHeight = true,
    };
    CVPixelBufferRef probe = vcn_pool_try_create_buffer(vtPool, &poolSpec);
    if (probe) {
      vtPoolOk = true;
      CVPixelBufferRelease(probe);
    }
    CVPixelBufferPoolRetain(vtPool);
  }
  pthread_mutex_lock(&s->lock);
  if (__atomic_load_n(&s->invalidated, __ATOMIC_RELAXED)) {
    // Invalidated while the session was being made: nothing may stay open.
    pthread_mutex_unlock(&s->lock);
    if (vtPool) CVPixelBufferPoolRelease(vtPool);
    vcnav1_destroy(vcn);
    return kVTInvalidSessionErr;
  }
  end_session(s, "replaced by a new start");  // a start that ran alongside
  if (s->vtPool) CVPixelBufferPoolRelease(s->vtPool);
  s->vtPool = vtPool;
  s->vtPoolCompatible = vtPoolOk;
  s->vcn = vcn;
  s->st_frame_ms = 0;  // a new stream: learn its frame time again
  s->st_last_pts = kCMTimeInvalid;
  s->width = width;
  s->height = height;
  s->tenBit = tenBit;
  s->fmtColor = fmtColor;
  long started = __atomic_add_fetch(&g_started, 1, __ATOMIC_RELAXED),
       live = __atomic_add_fetch(&g_live, 1, __ATOMIC_RELAXED),
       ended = __atomic_load_n(&g_ended, __ATOMIC_RELAXED);
  set_format(s, fmt);
  pthread_mutex_unlock(&s->lock);
  os_log(logger(),
         "session %dx%d %{public}s: %ld started, %ld ended, %ld live in this "
         "process",
         width, height, tenBit ? "10-bit" : "8-bit", started, ended, live);
  return noErr;
}
static OSStatus dec_start_session(VTVideoDecoderRef dec,
                                  VTVideoDecoderSession session,
                                  CMVideoFormatDescriptionRef fmt) {
  State* s = state_enter(dec);  // it waits for the queue
  if (!s) return kVTInvalidSessionErr;
  OSStatus r = start_session(s, session, fmt);
  state_release(s);
  return r;
}

static void on_output(void* ctx, CVPixelBufferRef frame, const AV1Parser* p,
                      int64_t tag) {
  State* s = ctx;
  // A temporal unit has exactly one shown frame; keep the last one if a stream
  // breaks that rule.
  if (s->lastFrame) CVPixelBufferRelease(s->lastFrame);
  s->lastFrame = CVPixelBufferRetain(frame);
  memset(&s->lastGeom, 0, sizeof(s->lastGeom));
  if (p) {
    s->lastGeom.frameW =
        (uint32_t)(p->fh.UpscaledWidth ? p->fh.UpscaledWidth : p->fh.FrameWidth);
    s->lastGeom.frameH = (uint32_t)p->fh.FrameHeight;
    s->lastGeom.renderW = (uint32_t)p->fh.RenderWidth;
    s->lastGeom.renderH = (uint32_t)p->fh.RenderHeight;
  }
}

static double now_ms(void) {
  static mach_timebase_info_data_t tb;
  if (!tb.denom) mach_timebase_info(&tb);
  return (double)mach_absolute_time() * tb.numer / tb.denom / 1e6;
}

// The stream's frame time: the sample's duration, or the step from the
// previous sample's presentation time when the caller gives none. The last good
// value is kept for samples with no timing; 60 fps is assumed until one is
// known. It is the stream's time, so at 2x playback each frame really has half
// of it.
static double frame_ms(State* s, CMSampleBufferRef sbuf) {
  if (!sbuf) return s->st_frame_ms > 0 ? s->st_frame_ms : 1000.0 / 60;
  CMTime d = CMSampleBufferGetDuration(sbuf);
  CMTime pts = CMSampleBufferGetPresentationTimeStamp(sbuf);
  double ms = 0;
  if (CMTIME_IS_NUMERIC(d) && d.value > 0) {
    ms = CMTimeGetSeconds(d) * 1000;
  } else if (CMTIME_IS_NUMERIC(pts) && CMTIME_IS_NUMERIC(s->st_last_pts)) {
    // A step longer than 100 ms is a seek, not a frame.
    ms = CMTimeGetSeconds(CMTimeSubtract(pts, s->st_last_pts)) * 1000;
    if (ms > 100) ms = 0;
  }
  if (CMTIME_IS_NUMERIC(pts)) s->st_last_pts = pts;
  if (ms >= 1 && ms <= 1000) s->st_frame_ms = ms;
  return s->st_frame_ms > 0 ? s->st_frame_ms : 1000.0 / 60;
}

// A frame counts as slow when its decode alone took longer than the stream's
// frame time. Time in the queue is not counted: frames wait there by design,
// up to the queue depth, while the one ahead decodes.
static void stats_add(State* s, double queued, double decode, double frame) {
  if (!s->st_n) s->st_t0 = now_ms();
  s->st_n++;
  s->st_dec_sum += decode;
  if (decode > s->st_dec_max) s->st_dec_max = decode;
  s->st_q_sum += queued;
  if (queued > s->st_q_max) s->st_q_max = queued;
  s->st_frame_sum += frame;
  if (decode > frame) s->st_over++;
  if (s->st_n >= STATS_EVERY) {
    os_log(logger(),
           "stats %dx%d: %d frames in %.0f ms, decode avg %.2f max %.2f ms, "
           "queue avg %.2f max %.2f ms, "
           "decode over frame time (avg %.1f ms) %d, max depth %d, "
           "firmware errors %u",
           s->width, s->height, s->st_n, now_ms() - s->st_t0,
           s->st_dec_sum / s->st_n, s->st_dec_max, s->st_q_sum / s->st_n,
           s->st_q_max, s->st_frame_sum / s->st_n, s->st_over, s->st_depth_max,
           vcnav1_firmware_errors(s->vcn));
    s->st_n = s->st_over = s->st_depth_max = 0;
    s->st_dec_sum = s->st_dec_max = s->st_q_sum = s->st_q_max = 0;
    s->st_frame_sum = 0;
  }
}

// A sample larger than one bitstream buffer of the driver pool (BS_SIZE in
// the session code) cannot be decoded: refuse it before copying anything.
enum { kMaxSampleBytes = 0x1800000 };

// What VideoToolbox is told when a sample fails. A broken session (a driver
// call failed, or the GPU did not finish a command) is a malfunction, so that
// the host can fall back to another decoder; bad data is kept for streams
// that cannot be decoded as they are.
static OSStatus decode_status(int failure) {
  switch (failure) {
    case VCNAV1_FAIL_DEVICE:
      return kVTVideoDecoderMalfunctionErr;
    case VCNAV1_FAIL_MEMORY:
      return kVTAllocationFailedErr;
    // VideoToolbox's own code for it: FFmpeg goes on with the next frame on
    // this one, and makes a new session on any other error.
    case VCNAV1_FAIL_REFERENCE:
      return kVTVideoDecoderReferenceMissingErr;
    default:
      return kVTVideoDecoderBadDataErr;
  }
}

// Decode one temporal unit and hand its shown frame to VideoToolbox.
static void decode_and_emit(State* s, VTVideoDecoderFrame frame,
                            CMSampleBufferRef sbuf, double enqueued) {
  double started = now_ms();
  CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sbuf);
  size_t len = bb ? CMBlockBufferGetDataLength(bb) : 0;
  OSStatus status = noErr;
  uint8_t* copy = NULL;
  char* ptr = NULL;
  if (!len || len > kMaxSampleBytes)
    status = kVTVideoDecoderBadDataErr;
  else if (CMBlockBufferIsRangeContiguous(bb, 0, len) &&
           !CMBlockBufferGetDataPointer(bb, 0, NULL, NULL, &ptr) && ptr) {
  } else {
    copy = malloc(len);
    if (!copy)
      status = kVTAllocationFailedErr;
    else if (CMBlockBufferCopyDataBytes(bb, 0, len, copy))
      status = kVTVideoDecoderBadDataErr;
    ptr = (char*)copy;
  }
  pthread_mutex_lock(&s->lock);
  int depth = __atomic_load_n(&s->depth, __ATOMIC_RELAXED);
  if (depth > s->st_depth_max) s->st_depth_max = depth;
  bool invalidated = s->invalidated;
  if (!status && !s->vcn) status = kVTInvalidSessionErr;
  if (!status &&
      vcnav1_decode(s->vcn, (const uint8_t*)ptr, len, 0, on_output, s)) {
    os_log_error(logger(), "decode: %{public}s", vcnav1_last_error(s->vcn));
    int failure = vcnav1_failure(s->vcn);
    status = decode_status(failure);
    // The session takes no more frames: canAcceptFormatDescription says no
    // from now on, so VideoToolbox makes a new decoder.
    if (failure == VCNAV1_FAIL_DEVICE) {
      pthread_mutex_lock(&s->meta);
      s->broken = true;
      pthread_mutex_unlock(&s->meta);
    }
  }
  CVPixelBufferRef out = s->lastFrame;
  s->lastFrame = NULL;
  // A sample that holds only a hidden frame (a caller that sends frames one by
  // one, as FFmpeg does) hands back that frame's picture. FFmpeg makes a new
  // session whenever a decode returns no picture, and the new session has
  // lost the references. A temporal unit or superframe always shows one frame,
  // so Safari and Chrome never get here.
  bool shown = out != NULL;
  if (!status && !out && s->vcn) {
    CVPixelBufferRef hidden = vcnav1_hidden_picture(s->vcn);
    if (hidden) out = CVPixelBufferRetain(hidden);
  }
  // Colour tags on what is handed back, under lock: the session's parser is
  // read here.
  if (!status && out && s->vcn) {
    VcnColor c;
    vcnav1_color(s->vcn, &c);
    // The sequence header first: it is the stream's own word, the
    // container only repeats it, when it says anything.
    vt_color_merge(&c, &c, &s->fmtColor);
    pthread_mutex_lock(&s->meta);
    if (s->noPerFrameHDR) {
      c.has_hdr10plus = false;
      c.has_dvrpu = false;
    }
    pthread_mutex_unlock(&s->meta);
    vt_color_attach(out, &c);
    vt_geometry_attach(out, &s->lastGeom);
  }
  double decode = now_ms() - started;
  // A sample with only a hidden frame carries another frame's time: it is
  // measured against the known frame time and does not change it.
  stats_add(s, started - enqueued, decode, frame_ms(s, shown ? sbuf : NULL));
  pthread_mutex_unlock(&s->lock);
  free(copy);
  // A sample that failed hands back no picture, even one it showed before. A
  // sample that decoded nothing to show (none of its frames was decoded) is
  // emitted as dropped, with no error.
  if (status && out) {
    CVPixelBufferRelease(out);
    out = NULL;
  }
  if (!invalidated)
    VTDecoderSessionEmitDecodedFrame(s->session, frame, status,
                                     out ? 0 : kVTDecodeInfo_FrameDropped, out);
  if (out) CVPixelBufferRelease(out);
}

// The caller holds a reference to s for as long as this runs.
static OSStatus decode_frame(State* s, VTVideoDecoderFrame frame,
                             CMSampleBufferRef sbuf, VTDecodeFrameFlags flags,
                             VTDecodeInfoFlags* infoOut) {
  if (!sbuf) return kVTParameterErr;
  // From inside the output callback the queue is already running this code,
  // and invalidate run from there waits for no call (see close_calls).
  bool counted = !on_queue(s);
  if (!enter_call(s, counted)) return kVTInvalidSessionErr;
  if (!(flags & kVTDecodeFrame_EnableAsynchronousDecompression)) {
    double t = now_ms();
    if (!counted)
      decode_and_emit(s, frame, sbuf, t);
    else
      dispatch_sync(s->queue, ^{
        decode_and_emit(s, frame, sbuf, t);
      });  // keeps order with queued work
    if (counted) leave_call(s);
    return noErr;
  }
  // From inside the output callback the running frame still holds its slot,
  // so waiting for one could wait for ever: queue the frame without one.
  if (counted) {
    dispatch_semaphore_wait(s->slots, DISPATCH_TIME_FOREVER);
    // An invalidate that began during the wait refuses the frame.
    if (is_closing(s)) {
      dispatch_semaphore_signal(s->slots);
      leave_call(s);
      return kVTInvalidSessionErr;
    }
  }
  CFRetain(sbuf);
  double t = now_ms();
  __atomic_add_fetch(&s->depth, 1, __ATOMIC_RELAXED);
  state_retain(s);  // the frame's own reference, let go of last
  dispatch_async(s->queue, ^{
    decode_and_emit(s, frame, sbuf, t);
    __atomic_sub_fetch(&s->depth, 1, __ATOMIC_RELAXED);
    CFRelease(sbuf);
    if (counted) dispatch_semaphore_signal(s->slots);
    state_release(s);
  });
  if (infoOut) *infoOut = kVTDecodeInfo_Asynchronous;
  // Queued and counted in depth: from here on drain() waits for the frame.
  // Until then the call is counted in callers, so an invalidate or finalize
  // off the queue, which waits for callers before it drains, cannot miss it.
  // On the queue they wait for no frame queued behind the running one.
  if (counted) leave_call(s);
  return noErr;
}
static OSStatus dec_decode_frame(VTVideoDecoderRef dec,
                                 VTVideoDecoderFrame frame,
                                 CMSampleBufferRef sbuf,
                                 VTDecodeFrameFlags flags,
                                 VTDecodeInfoFlags* infoOut) {
  if (infoOut) *infoOut = 0;
  State* s = state_enter(dec);
  if (!s) return kVTInvalidSessionErr;
  OSStatus r = decode_frame(s, frame, sbuf, flags, infoOut);
  state_release(s);
  return r;
}

static OSStatus dec_copy_supported_properties(VTVideoDecoderRef dec,
                                              CFDictionaryRef* out) {
  (void)dec;
  if (!out) return kVTParameterErr;
  *out = vcn_copy_decoder_supported_properties(true);
  return *out ? noErr : kVTAllocationFailedErr;
}

static Boolean dec_can_accept_format(VTVideoDecoderRef dec,
                                     CMFormatDescriptionRef fmt) {
  State* s = state_of(dec);
  if (!s || !fmt) return false;
  // A decoder whose start failed, whose session broke or whose invalidate has
  // begun takes no format: VideoToolbox must make a new one. Read under meta,
  // not lock: a decode holds lock while the GPU works on its frame.
  pthread_mutex_lock(&s->meta);
  CMFormatDescriptionRef cur =
      s->format && !s->broken && !s->closing ? CFRetain(s->format) : NULL;
  pthread_mutex_unlock(&s->meta);
  if (!cur) return false;
  Boolean same = false;
  CMVideoDimensions a = CMVideoFormatDescriptionGetDimensions(cur),
                    b = CMVideoFormatDescriptionGetDimensions(fmt);
  if (CMFormatDescriptionGetMediaSubType(fmt) ==
          CMFormatDescriptionGetMediaSubType(cur) &&
      a.width == b.width && a.height == b.height) {
    CFDataRef x = copy_av1C(cur), y = copy_av1C(fmt);
    same = (!x && !y) || (x && y && CFEqual(x, y));
    if (x) CFRelease(x);
    if (y) CFRelease(y);
  }
  CFRelease(cur);
  return same;
}

static OSStatus dec_finish_delayed_frames(VTVideoDecoderRef dec) {
  State* s = state_enter(dec);
  if (!s) return noErr;
  drain(s);  // every queued frame has been emitted when this returns
  state_release(s);
  return noErr;
}

// ---- Tile decode (VTTileDecompressionSession: AVIF stills in CMPhoto) -----
// What VideoToolbox 25G429 does (VTTileDecompressionSessionDecodeTile, and
// Apple's GVA decoder, which implements the same entry): it keeps the
// destination buffer of each tile until the tile is emitted, calls the
// decoder, and ignores what the decoder returns. The decoder decodes the
// tile's sample, writes the picture into the destination with its top left
// corner at the point it was given, and emits the tile; VideoToolbox then
// hands the destination to the client. A tile that is never emitted is
// waited for forever (ImageIO hangs), so every path below emits it once.

// The destination formats the picture can be copied into as it is: 4:2:0
// biplanar of the decoder's depth, video or full range (the range only tags
// the same sample values). CMPhoto takes the first one, and reads the samples
// in the range that format names, so the image's own range goes first, as
// Apple's GVA decoder orders it (FullRangeVideo of the format description).
static CFDictionaryRef copy_tile_attributes(bool tenBit, bool fullRange) {
  int32_t video =
      (int32_t)(tenBit ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
                       : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
  int32_t full =
      (int32_t)(tenBit ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
                       : kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
  int32_t f[2] = {fullRange ? full : video, fullRange ? video : full};
  CFNumberRef n[2] = {CFNumberCreate(NULL, kCFNumberSInt32Type, &f[0]),
                      CFNumberCreate(NULL, kCFNumberSInt32Type, &f[1])};
  CFArrayRef formats = n[0] && n[1] ? CFArrayCreate(NULL, (const void**)n, 2,
                                                    &kCFTypeArrayCallBacks)
                                    : NULL;
  CFDictionaryRef io =
      CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks,
                         &kCFTypeDictionaryValueCallBacks);
  CFDictionaryRef d = NULL;
  if (formats && io) {
    const void* k[] = {kCVPixelBufferPixelFormatTypeKey,
                       kCVPixelBufferIOSurfacePropertiesKey};
    const void* v[] = {formats, io};
    d = CFDictionaryCreate(NULL, k, v, 2, &kCFTypeDictionaryKeyCallBacks,
                           &kCFTypeDictionaryValueCallBacks);
  }
  for (int i = 0; i < 2; i++)
    if (n[i]) CFRelease(n[i]);
  if (formats) CFRelease(formats);
  if (io) CFRelease(io);
  return d;
}

// Bytes per sample of a 4:2:0 biplanar format the tile copy takes; 0 for any
// other format.
static size_t tile_sample_bytes(OSType f) {
  switch (f) {
    case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange:
    case kCVPixelFormatType_420YpCbCr8BiPlanarFullRange:
      return 1;
    case kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange:
    case kCVPixelFormatType_420YpCbCr10BiPlanarFullRange:
      return 2;
    default:
      return 0;
  }
}

// Writes the decoded picture into dst with its top left corner at (x, y),
// clipped to dst, sample for sample. Both must be 4:2:0 biplanar with the
// same sample size, and the corner must sit on a chroma sample.
static OSStatus tile_copy(CVPixelBufferRef pic, CVPixelBufferRef dst,
                          uint64_t x, uint64_t y) {
  size_t bps = tile_sample_bytes(CVPixelBufferGetPixelFormatType(pic));
  if (!bps || bps != tile_sample_bytes(CVPixelBufferGetPixelFormatType(dst)) ||
      CVPixelBufferGetPlaneCount(pic) != 2 ||
      CVPixelBufferGetPlaneCount(dst) != 2)
    return kVTVideoDecoderUnsupportedDataFormatErr;
  size_t dw = CVPixelBufferGetWidthOfPlane(dst, 0),
         dh = CVPixelBufferGetHeightOfPlane(dst, 0);
  if (x >= dw || y >= dh || (x & 1) || (y & 1)) return kVTParameterErr;
  size_t w = CVPixelBufferGetWidthOfPlane(pic, 0),
         h = CVPixelBufferGetHeightOfPlane(pic, 0);
  if (w > dw - x) w = dw - x;
  if (h > dh - y) h = dh - y;
  // Chroma: the pairs that cover the luma copied, within both buffers.
  size_t cw = (w + 1) / 2, ch = (h + 1) / 2;
  if (cw > CVPixelBufferGetWidthOfPlane(pic, 1)) return kVTParameterErr;
  if (ch > CVPixelBufferGetHeightOfPlane(pic, 1)) return kVTParameterErr;
  if (x / 2 + cw > CVPixelBufferGetWidthOfPlane(dst, 1) ||
      y / 2 + ch > CVPixelBufferGetHeightOfPlane(dst, 1))
    return kVTParameterErr;
  if (CVPixelBufferLockBaseAddress(pic, kCVPixelBufferLock_ReadOnly))
    return kVTVideoDecoderMalfunctionErr;
  if (CVPixelBufferLockBaseAddress(dst, 0)) {
    CVPixelBufferUnlockBaseAddress(pic, kCVPixelBufferLock_ReadOnly);
    return kVTVideoDecoderMalfunctionErr;
  }
  OSStatus r = noErr;
  const uint8_t* sy = CVPixelBufferGetBaseAddressOfPlane(pic, 0);
  const uint8_t* sc = CVPixelBufferGetBaseAddressOfPlane(pic, 1);
  uint8_t* ty = CVPixelBufferGetBaseAddressOfPlane(dst, 0);
  uint8_t* tc = CVPixelBufferGetBaseAddressOfPlane(dst, 1);
  if (!sy || !sc || !ty || !tc) {
    r = kVTVideoDecoderMalfunctionErr;
  } else {
    size_t sp = CVPixelBufferGetBytesPerRowOfPlane(pic, 0),
           scp = CVPixelBufferGetBytesPerRowOfPlane(pic, 1),
           tp = CVPixelBufferGetBytesPerRowOfPlane(dst, 0),
           tcp = CVPixelBufferGetBytesPerRowOfPlane(dst, 1);
    for (size_t row = 0; row < h; row++)
      memcpy(ty + (y + row) * tp + x * bps, sy + row * sp, w * bps);
    for (size_t row = 0; row < ch; row++)
      memcpy(tc + (y / 2 + row) * tcp + x * bps, sc + row * scp, cw * 2 * bps);
  }
  CVPixelBufferUnlockBaseAddress(dst, 0);
  CVPixelBufferUnlockBaseAddress(pic, kCVPixelBufferLock_ReadOnly);
  return r;
}

static OSStatus dec_start_tile_session(VTVideoDecoderRef dec,
                                       VTTileDecoderSession tileSession,
                                       CMVideoFormatDescriptionRef fmt) {
  if (!tileSession || !fmt) return kVTParameterErr;
  State* s = state_enter(dec);
  if (!s) return kVTInvalidSessionErr;
  // The same checks as a video session: a format the engine cannot decode
  // (4:4:4, monochrome, 12-bit) is refused here, and VideoToolbox gives the
  // tile session to the next decoder.
  OSStatus r = start_session(s, NULL, fmt);
  if (!r) {
    pthread_mutex_lock(&s->lock);
    s->tileSession = tileSession;
    bool tenBit = s->tenBit;
    pthread_mutex_unlock(&s->lock);
    CFBooleanRef fr = CMFormatDescriptionGetExtension(
        fmt, kCMFormatDescriptionExtension_FullRangeVideo);
    bool fullRange =
        fr && CFGetTypeID(fr) == CFBooleanGetTypeID() && CFBooleanGetValue(fr);
    CFDictionaryRef attrs = copy_tile_attributes(tenBit, fullRange);
    if (attrs) {
      VTTileDecoderSessionSetTileDecodeRequirements(tileSession, attrs, NULL);
      CFRelease(attrs);
    }
  }
  state_release(s);
  return r;
}

static OSStatus dec_decode_tile(VTVideoDecoderRef dec, VTTileDecoderFrame tile,
                                CMSampleBufferRef sbuf, uint64_t unused1,
                                uint64_t unused2, CVPixelBufferRef dst,
                                uint64_t dstOrigin, VTDecodeFrameFlags flags,
                                VTDecodeInfoFlags* infoOut) {
  (void)unused1;
  (void)unused2;
  (void)flags;  // decoded before this returns, also when asked for async
  if (infoOut) *infoOut = 0;
  State* s = state_enter(dec);
  if (!s) return kVTInvalidSessionErr;  // finalized: no session to emit to
  pthread_mutex_lock(&s->lock);
  VTTileDecoderSession ts = s->tileSession;
  pthread_mutex_unlock(&s->lock);
  if (!ts) {
    state_release(s);
    return kVTInvalidSessionErr;
  }
  bool entered = enter_call(s, true);
  OSStatus status = entered ? noErr : kVTInvalidSessionErr;
  CMBlockBufferRef bb = sbuf ? CMSampleBufferGetDataBuffer(sbuf) : NULL;
  size_t len = bb ? CMBlockBufferGetDataLength(bb) : 0;
  uint8_t* copy = NULL;
  char* ptr = NULL;
  if (!status && !dst) status = kVTParameterErr;
  if (!status && (!len || len > kMaxSampleBytes))
    status = kVTVideoDecoderBadDataErr;
  if (!status) {
    if (!CMBlockBufferIsRangeContiguous(bb, 0, len) ||
        CMBlockBufferGetDataPointer(bb, 0, NULL, NULL, &ptr) || !ptr) {
      copy = malloc(len);
      if (!copy)
        status = kVTAllocationFailedErr;
      else if (CMBlockBufferCopyDataBytes(bb, 0, len, copy))
        status = kVTVideoDecoderBadDataErr;
      ptr = (char*)copy;
    }
  }
  pthread_mutex_lock(&s->lock);
  if (!status && (!s->vcn || s->invalidated)) status = kVTInvalidSessionErr;
  if (!status &&
      vcnav1_decode(s->vcn, (const uint8_t*)ptr, len, 0, on_output, s)) {
    os_log_error(logger(), "tile: %{public}s", vcnav1_last_error(s->vcn));
    int failure = vcnav1_failure(s->vcn);
    status = decode_status(failure);
    if (failure == VCNAV1_FAIL_DEVICE) {
      pthread_mutex_lock(&s->meta);
      s->broken = true;
      pthread_mutex_unlock(&s->meta);
    }
  }
  CVPixelBufferRef pic = s->lastFrame;
  s->lastFrame = NULL;
  pthread_mutex_unlock(&s->lock);
  free(copy);
  if (!status && !pic) status = kVTVideoDecoderBadDataErr;  // nothing shown
  if (!status)
    status = tile_copy(pic, dst, dstOrigin & 0x7FFFFFFF, dstOrigin >> 32);
  if (pic) CVPixelBufferRelease(pic);
  VTTileDecoderSessionEmitDecodedTile(ts, tile, status, 0, dst);
  if (entered) leave_call(s);
  state_release(s);
  return status;
}

static const CMBaseClass kBaseClass = {
    .version = 1,
    .derivedStorageSize = sizeof(Storage),
    .invalidate = base_invalidate,
    .finalize = base_finalize,
    .copyDebugDescription = base_copy_debug_description,
    .copyProperty = base_copy_property,
    .setProperty = base_set_property,
};

static const VTVideoDecoderClass kDecoderClass = {
    .version = 3,
    .startSession = dec_start_session,
    .decodeFrame = dec_decode_frame,
    .copySupportedPropertyDictionary = dec_copy_supported_properties,
    .canAcceptFormatDescription = dec_can_accept_format,
    .finishDelayedFrames = dec_finish_delayed_frames,
    .startTileSession = dec_start_tile_session,
    .decodeTile = dec_decode_tile,
};

static const VTVideoDecoderVTable kVTable = {NULL, &kBaseClass, &kDecoderClass};

__attribute__((visibility("default"))) OSStatus AV1VCN_VTDecoder_CreateInstance(
    FourCharCode codec, CFAllocatorRef alloc, VTVideoDecoderRef* out) {
  if (!out) return kVTParameterErr;
  *out = NULL;
  if (codec != kCMVideoCodecType_AV1) return kVTCouldNotFindVideoDecoderErr;
  CMBaseObjectRef obj = NULL;
  OSStatus r =
      CMDerivedObjectCreate(alloc, &kVTable, VTVideoDecoderGetClassID(), &obj);
  if (r || !obj) return r ? r : kVTAllocationFailedErr;
  Storage* st = CMBaseObjectGetDerivedStorage(obj);
  memset(st, 0, sizeof(*st));
  State* s = calloc(1, sizeof(*s));
  if (!s) {
    CFRelease(obj);
    return kVTAllocationFailedErr;
  }
  s->refs = 1;  // the storage's
  pthread_mutex_init(&s->lock, NULL);
  pthread_mutex_init(&s->meta, NULL);
  pthread_cond_init(&s->idle, NULL);
  s->queue = dispatch_queue_create(
      "com.droga.vtav1vcn.decode",
      dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,
                                              QOS_CLASS_USER_INTERACTIVE, 0));
  s->slots = dispatch_semaphore_create(MAX_QUEUED);
  if (!s->queue || !s->slots) {
    state_release(s);  // the only reference: frees what was made
    CFRelease(obj);    // finalize finds no state
    return kVTAllocationFailedErr;
  }
  dispatch_queue_set_specific(s->queue, &kQueueKey, s, NULL);
  // Published with release once it is set up; from here on finalize frees
  // it.
  __atomic_store_n(&st->state, s, __ATOMIC_RELEASE);
  *out = (VTVideoDecoderRef)obj;
  return noErr;
}
