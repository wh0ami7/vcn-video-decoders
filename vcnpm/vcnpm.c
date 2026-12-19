// Cleanroom userspace AMD PowerPlay client implementation.

#include "vcnpm.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

int vcnpm_gpu_armed = 0;

struct VcnPmSession {
  VcnPmTransport transport;
  bool active;
  uint32_t activeClientType;
  uint32_t activeContextId;
  uint64_t activeContextHandle;
};

typedef struct {
  io_service_t service;
  io_connect_t shared;
  io_connect_t video;
} VcnPmIOKitCtx;

static void set_err(char* buf, size_t len, const char* msg) {
  if (!buf || !len) return;
  snprintf(buf, len, "%s", msg ? msg : "");
}

bool vcnpm_is_gpu_armed(void) {
  if (vcnpm_gpu_armed) return true;
  const char* env = getenv(VCNPM_ALLOW_GPU_ENV);
  return env && strcmp(env, VCNPM_ALLOW_GPU_VAL) == 0;
}

bool vcnpm_chip_levels_for_device(uint32_t pciDeviceId, VcnPmChipLevels* out) {
  if (!out) return false;
  if ((pciDeviceId & 0xFFF0u) == 0x73A0u || pciDeviceId == 0x73BFu) {
    out->family = "Navi 21";
    out->vclkMinMHz = 363;
    out->vclkTopMHz = 1400;
    out->dclkMinMHz = 317;
    out->dclkTopMHz = 1225;
    out->validatedDefault = true;
    return true;
  }
  if ((pciDeviceId & 0xFFF0u) == 0x73E0u || pciDeviceId == 0x73FFu) {
    out->family = "Navi 23";
    out->vclkMinMHz = 690;
    out->vclkTopMHz = 1429;
    out->dclkMinMHz = 572;
    out->dclkTopMHz = 1250;
    out->validatedDefault = true;
    return true;
  }
  // Navi 22 (RX 6700/6750) is left out until its VCN clock levels are read
  // from a real card: no values are guessed for it.
  if ((pciDeviceId & 0xFFF0u) == 0x7310u) {
    out->family = "Navi 10";
    out->vclkMinMHz = 363;
    out->vclkTopMHz = 1267;
    out->dclkMinMHz = 317;
    out->dclkTopMHz = 1086;
    out->validatedDefault = false;
    return true;
  }
  return false;
}

bool vcnpm_floor_fits_chip(uint32_t floor, const VcnPmChipLevels* levels) {
  if (!levels || floor == 0) return false;
  uint32_t vclk = vcnpm_floor_vclk_mhz(floor);
  uint32_t dclk = vcnpm_floor_dclk_mhz(floor);
  return vclk > levels->vclkMinMHz && vclk <= levels->vclkTopMHz &&
         dclk > levels->dclkMinMHz && dclk <= levels->dclkTopMHz;
}

uint32_t vcnpm_default_floor_for_device(uint32_t pciDeviceId) {
  VcnPmChipLevels levels;
  if (!vcnpm_chip_levels_for_device(pciDeviceId, &levels)) return 0;
  if (!levels.validatedDefault) return 0;
  return vcnpm_floor_fits_chip(VCNPM_DEFAULT_FLOOR, &levels)
             ? VCNPM_DEFAULT_FLOOR
             : 0;
}

uint32_t vcnpm_compute_safe_floor(const VcnPmChipLevels* levels) {
  if (!levels) return 0;
  if (levels->vclkTopMHz <= levels->vclkMinMHz ||
      levels->dclkTopMHz <= levels->dclkMinMHz) {
    return 0;
  }
  if (vcnpm_floor_fits_chip(VCNPM_DEFAULT_FLOOR, levels)) {
    return VCNPM_DEFAULT_FLOOR;
  }
  // Find highest floor = k*65536 + dclk where dclk in (dclkMin..dclkTop] and
  // vclk = floor/100 in (vclkMin..vclkTop].
  uint32_t maxFloor = (uint32_t)levels->vclkTopMHz * 100u + 99u;
  uint32_t maxK = maxFloor / 65536u;
  for (int32_t k = (int32_t)maxK; k >= 0; k--) {
    uint32_t base = (uint32_t)k * 65536u;
    uint32_t dLo = (uint32_t)levels->dclkMinMHz + 1u;
    uint32_t dHi = (uint32_t)levels->dclkTopMHz;
    if (dHi > 65535u) dHi = 65535u;
    if (base + dLo > maxFloor) continue;
    uint32_t dBest = dHi;
    if (base + dBest > maxFloor) dBest = maxFloor - base;
    if (dBest < dLo) continue;
    uint32_t cand = base + dBest;
    if (vcnpm_floor_fits_chip(cand, levels)) return cand;
  }
  return 0;
}

void vcnpm_build_temp_req(uint32_t controllerIdx, VcnPmTempIn* out) {
  if (!out) return;
  memset(out, 0, sizeof(*out));
  out->hdr.size = (uint32_t)sizeof(VcnPmHeader);
  out->hdr.code = VCNPM_ESC_GET_TEMPERATURE;
  out->payloadSize = (uint32_t)(sizeof(VcnPmTempIn) - sizeof(VcnPmHeader));
  out->controller = controllerIdx;
}

void vcnpm_build_access_req(VcnPmHeader* out) {
  if (!out) return;
  memset(out, 0, sizeof(*out));
  out->size = (uint32_t)sizeof(VcnPmHeader);
  out->code = VCNPM_ESC_IS_GPU_ACCESSIBLE;
}

static uint64_t default_context_handle(uint32_t contextId) {
  uint64_t pid = (uint64_t)(uint32_t)getpid();
  uint64_t h = (0x56434E50ULL << 32) | ((pid & 0xFFFFULL) << 16) |
               (uint64_t)(contextId & 0xFFFFu);
  return h ? h : 1ULL;
}

VcnPmStatus vcnpm_build_pm_request(const VcnPmFloorRequest* req,
                                   VcnPmRequestIn* out) {
  if (!req || !out || req->vclkFloor == 0) return VCNPM_ERR_INVALID_ARG;
  uint32_t client = req->clientType ? req->clientType : VCNPM_CLIENT_VCN0;
  if (client != VCNPM_CLIENT_VCN0 && client != VCNPM_CLIENT_VCN1 &&
      client != VCNPM_CLIENT_JPEG) {
    return VCNPM_ERR_INVALID_ARG;
  }
  uint32_t pmFlags = req->pmFlags ? req->pmFlags : 1u;
  if (pmFlags != 1u && pmFlags != 4u) return VCNPM_ERR_INVALID_ARG;

  uint32_t contextId = req->contextId ? req->contextId : 1u;
  uint64_t handle =
      req->contextHandle ? req->contextHandle : default_context_handle(contextId);

  memset(out, 0, sizeof(*out));
  out->hdr.size = (uint32_t)sizeof(VcnPmHeader);
  out->hdr.code = VCNPM_ESC_PM_REQUEST;
  out->payloadSize = (uint32_t)(sizeof(VcnPmRequestIn) - sizeof(VcnPmHeader));
  out->tag = VCNPM_PM_REQ_TAG;
  out->contextHandle = handle;
  out->clientType = client;
  out->requestId = 1u;
  out->pmFlags = pmFlags;
  out->minMclk = req->minMclk ? req->minMclk : VCNPM_DEFAULT_MIN_MCLK;
  out->vclkFloor = req->vclkFloor;
  out->dclkFloor = req->dclkFloor;
  return VCNPM_OK;
}

void vcnpm_build_activate_req(uint32_t clientType, uint32_t contextId,
                              uint64_t contextHandle, bool activate,
                              uint32_t flags, VcnPmActivateIn* out) {
  if (!out) return;
  memset(out, 0, sizeof(*out));
  out->hdr.size = (uint32_t)sizeof(VcnPmHeader);
  out->hdr.code = VCNPM_ESC_ACTIVATE_CLIENT;
  out->payloadSize = (uint32_t)(sizeof(VcnPmActivateIn) - sizeof(VcnPmHeader));
  out->clientType = clientType ? clientType : VCNPM_CLIENT_VCN0;
  out->contextId = contextId ? contextId : 1u;
  out->activate = activate ? 1u : 0u;
  out->flags = flags;
  out->contextLow = (uint32_t)(contextHandle & 0xFFFFFFFFu);
  out->contextHigh = (uint32_t)(contextHandle >> 32);
}

// ---- IOKit transport --------------------------------------------------------

static int iokit_call(void* ctx, uint32_t selector, const void* inBuf,
                      size_t inSize, void* outBuf, size_t* outSize) {
  VcnPmIOKitCtx* io = (VcnPmIOKitCtx*)ctx;
  if (!io || !io->video) return (int)kIOReturnNotOpen;
  size_t cap = outSize ? *outSize : 0;
  kern_return_t kr = IOConnectCallStructMethod(
      io->video, selector, inBuf, inSize, outBuf, outSize ? &cap : NULL);
  if (outSize) *outSize = cap;
  return (int)kr;
}

static int iokit_read_temp_millic(void* ctx, int32_t* outMilliC) {
  VcnPmIOKitCtx* io = (VcnPmIOKitCtx*)ctx;
  if (!io || !io->service || !outMilliC) return (int)kIOReturnBadArgument;
  CFTypeRef stats = IORegistryEntryCreateCFProperty(
      io->service, CFSTR("PerformanceStatistics"), kCFAllocatorDefault, 0);
  if (!stats) return (int)kIOReturnNotFound;
  int rc = (int)kIOReturnNotFound;
  if (CFGetTypeID(stats) == CFDictionaryGetTypeID()) {
    CFTypeRef val =
        CFDictionaryGetValue((CFDictionaryRef)stats, CFSTR("Temperature(C)"));
    if (val && CFGetTypeID(val) == CFNumberGetTypeID()) {
      double c = 0.0;
      if (CFNumberGetValue((CFNumberRef)val, kCFNumberDoubleType, &c)) {
        *outMilliC = (int32_t)(c * 1000.0);
        rc = (int)kIOReturnSuccess;
      }
    }
  }
  CFRelease(stats);
  return rc;
}

static void iokit_close(void* ctx) {
  VcnPmIOKitCtx* io = (VcnPmIOKitCtx*)ctx;
  if (!io) return;
  if (io->video) IOServiceClose(io->video);
  if (io->shared) IOServiceClose(io->shared);
  if (io->service) IOObjectRelease(io->service);
  free(io);
}

static uint32_t read_pci_device_id(io_service_t svc) {
  // Walk up to the IOPCIDevice parent to read "device-id".
  io_registry_entry_t cur = svc;
  IOObjectRetain(cur);
  uint32_t devId = 0;
  for (int depth = 0; depth < 6 && cur; depth++) {
    CFTypeRef prop = IORegistryEntryCreateCFProperty(
        cur, CFSTR("device-id"), kCFAllocatorDefault, 0);
    if (prop) {
      if (CFGetTypeID(prop) == CFDataGetTypeID() &&
          CFDataGetLength((CFDataRef)prop) >= 2) {
        const uint8_t* b = CFDataGetBytePtr((CFDataRef)prop);
        devId = (uint32_t)b[0] | ((uint32_t)b[1] << 8);
      }
      CFRelease(prop);
      if (devId) break;
    }
    io_registry_entry_t parent = MACH_PORT_NULL;
    kern_return_t kr = IORegistryEntryGetParentEntry(cur, kIOServicePlane, &parent);
    IOObjectRelease(cur);
    if (kr != KERN_SUCCESS) {
      cur = MACH_PORT_NULL;
      break;
    }
    cur = parent;
  }
  if (cur) IOObjectRelease(cur);
  return devId;
}

static bool service_is_amd_accelerator(io_service_t svc, char* nameOut,
                                       size_t nameLen) {
  io_name_t cls;
  if (IOObjectGetClass(svc, cls) != KERN_SUCCESS) return false;
  bool amd = strncmp(cls, "AMDRadeon", 9) == 0;
  if (!amd) {
    CFTypeRef codec = IORegistryEntryCreateCFProperty(
        svc, CFSTR("IOGVACodec"), kCFAllocatorDefault, 0);
    if (codec) {
      if (CFGetTypeID(codec) == CFStringGetTypeID()) {
        char buf[64] = {0};
        if (CFStringGetCString((CFStringRef)codec, buf, sizeof(buf),
                               kCFStringEncodingUTF8) &&
            strncmp(buf, "AMD", 3) == 0) {
          amd = true;
        }
      }
      CFRelease(codec);
    }
  }
  if (amd && nameOut && nameLen) snprintf(nameOut, nameLen, "%s", cls);
  return amd;
}

VcnPmStatus vcnpm_open_with_transport(const VcnPmTransport* transport,
                                      VcnPmSession** outSession) {
  if (!transport || !transport->call || !outSession)
    return VCNPM_ERR_INVALID_ARG;
  *outSession = NULL;
  VcnPmSession* s = (VcnPmSession*)calloc(1, sizeof(*s));
  if (!s) return VCNPM_ERR_OOM;
  s->transport = *transport;
  *outSession = s;
  return VCNPM_OK;
}

VcnPmStatus vcnpm_open_iokit(VcnPmSession** outSession, char* errBuf,
                             size_t errLen) {
  if (!outSession) return VCNPM_ERR_INVALID_ARG;
  *outSession = NULL;
  set_err(errBuf, errLen, "");

  CFMutableDictionaryRef match = IOServiceMatching("IOAccelerator");
  if (!match) {
    set_err(errBuf, errLen, "IOServiceMatching(IOAccelerator) failed");
    return VCNPM_ERR_OOM;
  }
  io_iterator_t it = MACH_PORT_NULL;
  kern_return_t kr = IOServiceGetMatchingServices(kIOMainPortDefault, match, &it);
  if (kr != KERN_SUCCESS) {
    set_err(errBuf, errLen, "IOServiceGetMatchingServices failed");
    return VCNPM_ERR_IOKIT;
  }

  io_service_t found = MACH_PORT_NULL;
  char accelName[128] = {0};
  io_service_t svc;
  while ((svc = IOIteratorNext(it)) != MACH_PORT_NULL) {
    if (service_is_amd_accelerator(svc, accelName, sizeof(accelName))) {
      found = svc;
      break;
    }
    IOObjectRelease(svc);
  }
  IOObjectRelease(it);

  if (!found) {
    set_err(errBuf, errLen, "no AMD IOAccelerator found");
    return VCNPM_ERR_NO_DEVICE;
  }

  uint32_t pciDevId = read_pci_device_id(found);
  VcnPmIOKitCtx* io = (VcnPmIOKitCtx*)calloc(1, sizeof(*io));
  if (!io) {
    IOObjectRelease(found);
    set_err(errBuf, errLen, "out of memory");
    return VCNPM_ERR_OOM;
  }

  kr = IOServiceOpen(found, mach_task_self(), VCNPM_IOKIT_CONN_SHARED,
                     &io->shared);
  if (kr != KERN_SUCCESS) {
    IOObjectRelease(found);
    iokit_close(io);
    if (errBuf && errLen) {
      snprintf(errBuf, errLen, "IOServiceOpen(shared=6) failed: 0x%x", kr);
    }
    return VCNPM_ERR_IOKIT;
  }

  kr = IOServiceOpen(found, mach_task_self(), VCNPM_IOKIT_CONN_VIDEO,
                     &io->video);
  if (kr != KERN_SUCCESS) {
    IOObjectRelease(found);
    iokit_close(io);
    if (errBuf && errLen) {
      snprintf(errBuf, errLen, "IOServiceOpen(video=3) failed: 0x%x", kr);
    }
    return VCNPM_ERR_IOKIT;
  }
  io->service = found;  // ownership transferred to VcnPmIOKitCtx

  // Binding video context to shared client runs contextStart() so selector 258
  // is armed (otherwise calls fail with kIOReturnNotReady = 0xE00002D8).
  kr = IOConnectAddClient(io->video, io->shared);
  if (kr != KERN_SUCCESS) {
    iokit_close(io);
    if (errBuf && errLen) {
      snprintf(errBuf, errLen, "IOConnectAddClient(video, shared) failed: 0x%x",
               kr);
    }
    return VCNPM_ERR_IOKIT;
  }

  VcnPmTransport t;
  memset(&t, 0, sizeof(t));
  t.call = iokit_call;
  t.close = iokit_close;
  t.readTempMilliC = iokit_read_temp_millic;
  t.ctx = io;
  t.pciDeviceId = pciDevId;
  snprintf(t.acceleratorName, sizeof(t.acceleratorName), "%s", accelName);

  VcnPmStatus st = vcnpm_open_with_transport(&t, outSession);
  if (st != VCNPM_OK) {
    iokit_close(io);
    set_err(errBuf, errLen, "out of memory");
  }
  return st;
}

void vcnpm_close(VcnPmSession* session) {
  if (!session) return;
  if (session->active) {
    (void)vcnpm_release_floor(session);
  }
  if (session->transport.close) {
    session->transport.close(session->transport.ctx);
  }
  free(session);
}

uint32_t vcnpm_device_id(const VcnPmSession* session) {
  return session ? session->transport.pciDeviceId : 0;
}

const char* vcnpm_accelerator_name(const VcnPmSession* session) {
  return session ? session->transport.acceleratorName : "";
}

bool vcnpm_is_floor_active(const VcnPmSession* session) {
  return session ? session->active : false;
}

VcnPmStatus vcnpm_check_gpu_accessible(VcnPmSession* session,
                                       bool* accessible) {
  if (!session || !accessible) return VCNPM_ERR_INVALID_ARG;
  *accessible = false;
  VcnPmHeader req;
  vcnpm_build_access_req(&req);
  VcnPmAccessOut out;
  memset(&out, 0, sizeof(out));
  size_t outSize = sizeof(out);
  int kr = session->transport.call(session->transport.ctx,
                                   VCNPM_SEL_SEND_PM_COMMAND, &req, sizeof(req),
                                   &out, &outSize);
  if (kr != 0) return VCNPM_ERR_IOKIT;
  if (outSize < sizeof(out)) return VCNPM_ERR_REJECTED;
  *accessible = out.accessible != 0;
  return VCNPM_OK;
}

VcnPmStatus vcnpm_acquire_floor(VcnPmSession* session,
                                const VcnPmFloorRequest* req,
                                VcnPmRequestOut* pmOut) {
  if (!session || !req) return VCNPM_ERR_INVALID_ARG;
  if (!vcnpm_is_gpu_armed()) return VCNPM_ERR_NOT_ARMED;

  // Validate floor bounds against known chip clock tables unless explicitly
  // overridden by the caller.
  VcnPmChipLevels levels;
  bool known = vcnpm_chip_levels_for_device(session->transport.pciDeviceId,
                                            &levels);
  if (known) {
    if (!vcnpm_floor_fits_chip(req->vclkFloor, &levels)) {
      return VCNPM_ERR_FLOOR_OUT_OF_RANGE;
    }
  } else if (!req->allowUnvalidatedChip) {
    return VCNPM_ERR_FLOOR_OUT_OF_RANGE;
  }

  VcnPmRequestIn pmIn;
  VcnPmStatus st = vcnpm_build_pm_request(req, &pmIn);
  if (st != VCNPM_OK) return st;

  bool accessible = false;
  st = vcnpm_check_gpu_accessible(session, &accessible);
  if (st != VCNPM_OK) return st;
  if (!accessible) return VCNPM_ERR_GPU_INACCESSIBLE;

  // If a floor is already active on this session, release it first so we never
  // leak a stale client entry in PowerPlay.
  if (session->active) {
    (void)vcnpm_release_floor(session);
  }

  VcnPmRequestOut localOut;
  memset(&localOut, 0, sizeof(localOut));
  size_t outSize = sizeof(localOut);
  int kr = session->transport.call(session->transport.ctx,
                                   VCNPM_SEL_SEND_PM_COMMAND, &pmIn,
                                   sizeof(pmIn), &localOut, &outSize);
  if (kr != 0) return VCNPM_ERR_IOKIT;
  if (pmOut) *pmOut = localOut;
  if (outSize < sizeof(localOut) || !localOut.valid || localOut.result != 0) {
    return VCNPM_ERR_REJECTED;
  }

  uint32_t ctxId = req->contextId ? req->contextId : 1u;
  VcnPmActivateIn actIn;
  vcnpm_build_activate_req(pmIn.clientType, ctxId, pmIn.contextHandle, true, 0u,
                           &actIn);
  size_t actOutSize = 0;
  kr = session->transport.call(session->transport.ctx,
                               VCNPM_SEL_SEND_PM_COMMAND, &actIn, sizeof(actIn),
                               NULL, &actOutSize);
  if (kr != 0) {
    // Best-effort deactivate/free in case PowerPlay registered the handle.
    VcnPmActivateIn deactIn;
    vcnpm_build_activate_req(pmIn.clientType, ctxId, pmIn.contextHandle, false,
                             0u, &deactIn);
    size_t z = 0;
    (void)session->transport.call(session->transport.ctx,
                                  VCNPM_SEL_SEND_PM_COMMAND, &deactIn,
                                  sizeof(deactIn), NULL, &z);
    return VCNPM_ERR_IOKIT;
  }

  session->active = true;
  session->activeClientType = pmIn.clientType;
  session->activeContextId = ctxId;
  session->activeContextHandle = pmIn.contextHandle;
  return VCNPM_OK;
}

VcnPmStatus vcnpm_release_handle(VcnPmSession* session, uint32_t clientType,
                                 uint32_t contextId, uint64_t contextHandle) {
  if (!session || !contextHandle) return VCNPM_ERR_INVALID_ARG;
  VcnPmActivateIn deactIn;
  vcnpm_build_activate_req(clientType, contextId, contextHandle, false, 0u,
                           &deactIn);
  size_t outSize = 0;
  int kr =
      session->transport.call(session->transport.ctx, VCNPM_SEL_SEND_PM_COMMAND,
                              &deactIn, sizeof(deactIn), NULL, &outSize);
  if (session->active && session->activeContextHandle == contextHandle) {
    session->active = false;
    session->activeClientType = 0;
    session->activeContextId = 0;
    session->activeContextHandle = 0;
  }
  return kr == 0 ? VCNPM_OK : VCNPM_ERR_IOKIT;
}

int vcnpm_start_release_watcher(uint32_t clientType, VcnPmOpenFn openSession,
                                void* openCtx, int* notifyFd) {
  if (!openSession || !notifyFd) return -1;
  int fds[2];
  if (pipe(fds) != 0) return -1;
  fflush(NULL);
  pid_t pid = fork();
  if (pid < 0) {
    close(fds[0]);
    close(fds[1]);
    return -1;
  }
  if (pid == 0) {
    // The watcher outlives the signals that stop the holder (Ctrl-C reaches
    // the whole process group); only the pipe tells it what happened.
    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    close(fds[1]);
    char word = 0;
    ssize_t n;
    do n = read(fds[0], &word, 1);
    while (n < 0 && errno == EINTR);
    close(fds[0]);
    if (n == 1 && word == 'R') _exit(0);
    VcnPmSession* s = NULL;
    if (openSession(openCtx, &s) != VCNPM_OK || !s) _exit(2);
    VcnPmStatus st = vcnpm_release_handle(s, clientType, 1u, VCNPM_HOLD_HANDLE);
    vcnpm_close(s);
    _exit(st == VCNPM_OK ? 1 : 2);
  }
  close(fds[0]);
  *notifyFd = fds[1];
  return (int)pid;
}

int vcnpm_watcher_done(int watcherPid, int notifyFd) {
  if (notifyFd >= 0) {
    ssize_t w = write(notifyFd, "R", 1);
    (void)w;
    close(notifyFd);
  }
  int status = 0;
  if (watcherPid <= 0) return -1;
  while (waitpid((pid_t)watcherPid, &status, 0) < 0)
    if (errno != EINTR) return -1;
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

VcnPmStatus vcnpm_release_floor(VcnPmSession* session) {
  if (!session) return VCNPM_ERR_INVALID_ARG;
  if (!session->active) return VCNPM_OK;

  VcnPmActivateIn deactIn;
  vcnpm_build_activate_req(session->activeClientType, session->activeContextId,
                           session->activeContextHandle, false, 0u, &deactIn);
  size_t outSize = 0;
  int kr = session->transport.call(session->transport.ctx,
                                   VCNPM_SEL_SEND_PM_COMMAND, &deactIn,
                                   sizeof(deactIn), NULL, &outSize);
  session->active = false;
  session->activeClientType = 0;
  session->activeContextId = 0;
  session->activeContextHandle = 0;
  return kr == 0 ? VCNPM_OK : VCNPM_ERR_IOKIT;
}

VcnPmStatus vcnpm_query_temperature(VcnPmSession* session,
                                    uint32_t controllerIdx,
                                    int32_t* outMilliC) {
  if (!session || !outMilliC) return VCNPM_ERR_INVALID_ARG;
  *outMilliC = 0;
  VcnPmTempIn req;
  vcnpm_build_temp_req(controllerIdx, &req);
  VcnPmTempOut out = {.size = (uint32_t)sizeof(VcnPmTempOut)};
  size_t outSize = sizeof(out);
  int kr = session->transport.call(session->transport.ctx,
                                   VCNPM_SEL_SEND_PM_COMMAND, &req, sizeof(req),
                                   &out, &outSize);
  int32_t temp = 0;
  if (kr == 0 && outSize >= sizeof(out) && out.size == sizeof(out)) {
    temp = out.tempMilliC;
  } else if (session->transport.readTempMilliC &&
             session->transport.readTempMilliC(session->transport.ctx, &temp) ==
                 0) {
    // Fallback to IORegistry PerformanceStatistics["Temperature(C)"].
  } else {
    return kr != 0 ? VCNPM_ERR_IOKIT : VCNPM_ERR_REJECTED;
  }
  // Sanity-check temperature range (-40 C .. 150 C).
  if (temp < -40000 || temp > 150000) {
    return VCNPM_ERR_REJECTED;
  }
  *outMilliC = temp;
  return VCNPM_OK;
}

void vcnpm_thermal_guard_init(VcnPmThermalGuard* g, int32_t tripMilliC,
                              int32_t resumeMilliC,
                              const VcnPmFloorRequest* req) {
  if (!g) return;
  memset(g, 0, sizeof(*g));
  if (tripMilliC <= 0) tripMilliC = 95000;
  if (resumeMilliC <= 0 || resumeMilliC >= tripMilliC) {
    resumeMilliC = tripMilliC - 10000;
  }
  g->tripMilliC = tripMilliC;
  g->resumeMilliC = resumeMilliC;
  if (req) g->savedReq = *req;
}

VcnPmStatus vcnpm_thermal_guard_step(VcnPmThermalGuard* g,
                                     VcnPmSession* session,
                                     int32_t* outTempMilliC) {
  if (!g || !session) return VCNPM_ERR_INVALID_ARG;
  int32_t temp = 0;
  VcnPmStatus st = vcnpm_query_temperature(session, 0u, &temp);
  if (st != VCNPM_OK) {
    // No temperature, no guard: the floor does not stay up unguarded.
    if (vcnpm_is_floor_active(session)) vcnpm_release_floor(session);
    return st;
  }
  g->lastTempMilliC = temp;
  if (outTempMilliC) *outTempMilliC = temp;

  if (!g->throttled && temp >= g->tripMilliC) {
    g->throttled = true;
    g->tripCount++;
    if (vcnpm_is_floor_active(session)) {
      return vcnpm_release_floor(session);
    }
    return VCNPM_OK;
  }
  if (g->throttled && temp <= g->resumeMilliC) {
    if (g->savedReq.vclkFloor != 0) {
      VcnPmStatus ast = vcnpm_acquire_floor(session, &g->savedReq, NULL);
      if (ast != VCNPM_OK) return ast;
    }
    g->throttled = false;
  }
  return VCNPM_OK;
}

const char* vcnpm_status_string(VcnPmStatus status) {
  switch (status) {
    case VCNPM_OK:
      return "ok";
    case VCNPM_ERR_INVALID_ARG:
      return "invalid argument";
    case VCNPM_ERR_NOT_ARMED:
      return "GPU PowerPlay mutation not armed (set " VCNPM_ALLOW_GPU_ENV
             "=" VCNPM_ALLOW_GPU_VAL ")";
    case VCNPM_ERR_NO_DEVICE:
      return "no AMD accelerator found";
    case VCNPM_ERR_IOKIT:
      return "IOKit call failed";
    case VCNPM_ERR_GPU_INACCESSIBLE:
      return "GPU reported inaccessible";
    case VCNPM_ERR_FLOOR_OUT_OF_RANGE:
      return "requested clock floor outside validated chip clock levels";
    case VCNPM_ERR_REJECTED:
      return "PowerPlay rejected request";
    case VCNPM_ERR_OOM:
      return "out of memory";
  }
  return "unknown";
}
