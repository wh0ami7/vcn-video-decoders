// Cleanroom direct IOKit VCN transport implementation.

#include "vcniokit.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int vcniokit_gpu_armed = 0;

struct VcnIOKitClient {
  VcnIOKitTransport transport;
  VcnScheduler sched;
  VcnWatchdog watchdog;
};

typedef struct {
  io_connect_t shared;
  io_connect_t video;
} RealIOKitCtx;

bool vcniokit_is_gpu_armed(void) {
  if (vcniokit_gpu_armed) return true;
  const char* env = getenv(VCNIOKIT_ALLOW_GPU_ENV);
  return env && strcmp(env, VCNIOKIT_ALLOW_GPU_VAL) == 0;
}

static int real_iokit_call(void* ctx, bool isSharedClient, uint32_t selector,
                           const void* inBuf, size_t inSize, void* outBuf,
                           size_t* outSize) {
  RealIOKitCtx* io = (RealIOKitCtx*)ctx;
  if (!io) return (int)kIOReturnNotOpen;
  io_connect_t conn = isSharedClient ? io->shared : io->video;
  if (!conn) return (int)kIOReturnNotOpen;
  size_t cap = outSize ? *outSize : 0;
  kern_return_t kr = IOConnectCallStructMethod(
      conn, selector, inBuf, inSize, outBuf, outSize ? &cap : NULL);
  if (outSize) *outSize = cap;
  return (int)kr;
}

static void real_iokit_close(void* ctx) {
  RealIOKitCtx* io = (RealIOKitCtx*)ctx;
  if (!io) return;
  if (io->video) IOServiceClose(io->video);
  if (io->shared) IOServiceClose(io->shared);
  free(io);
}

static uint32_t read_pci_device_id(io_service_t svc) {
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

VcnIOKitStatus vcniokit_open_with_transport(const VcnIOKitTransport* transport,
                                            VcnIOKitClient** outClient) {
  if (!transport || !transport->call || !outClient)
    return VCNIOKIT_ERR_INVALID_ARG;
  *outClient = NULL;

  VcnDeviceCaps caps;
  if (!vcn_device_caps_for_pci(transport->pciDeviceId, &caps)) {
    return VCNIOKIT_ERR_UNSUPPORTED;
  }

  VcnIOKitClient* c = (VcnIOKitClient*)calloc(1, sizeof(*c));
  if (!c) return VCNIOKIT_ERR_OOM;
  c->transport = *transport;
  vcn_sched_init(&c->sched, &caps);
  vcn_watchdog_init(&c->watchdog, VCN_WATCHDOG_DEFAULT_QUARANTINE_THRESHOLD);
  *outClient = c;
  return VCNIOKIT_OK;
}

VcnIOKitStatus vcniokit_open_iokit(const VcnIOKitSelectors* selectors,
                                   VcnIOKitClient** outClient, char* errBuf,
                                   size_t errLen) {
  if (!outClient) return VCNIOKIT_ERR_INVALID_ARG;
  *outClient = NULL;
  if (errBuf && errLen) errBuf[0] = '\0';

  CFMutableDictionaryRef match = IOServiceMatching("IOAccelerator");
  if (!match) return VCNIOKIT_ERR_OOM;
  io_iterator_t it = MACH_PORT_NULL;
  kern_return_t kr = IOServiceGetMatchingServices(kIOMainPortDefault, match, &it);
  if (kr != KERN_SUCCESS) return VCNIOKIT_ERR_IOKIT;

  io_service_t found = MACH_PORT_NULL;
  char accelName[128] = {0};
  io_service_t svc;
  while ((svc = IOIteratorNext(it)) != MACH_PORT_NULL) {
    io_name_t cls;
    if (IOObjectGetClass(svc, cls) == KERN_SUCCESS &&
        strncmp(cls, "AMDRadeon", 9) == 0) {
      snprintf(accelName, sizeof(accelName), "%s", cls);
      found = svc;
      break;
    }
    IOObjectRelease(svc);
  }
  IOObjectRelease(it);
  if (!found) {
    if (errBuf && errLen) snprintf(errBuf, errLen, "no AMD accelerator found");
    return VCNIOKIT_ERR_NO_DEVICE;
  }

  uint32_t devId = read_pci_device_id(found);
  RealIOKitCtx* io = (RealIOKitCtx*)calloc(1, sizeof(*io));
  if (!io) {
    IOObjectRelease(found);
    return VCNIOKIT_ERR_OOM;
  }

  kr = IOServiceOpen(found, mach_task_self(), VCNIOKIT_CONN_SHARED,
                     &io->shared);
  if (kr == KERN_SUCCESS) {
    kr = IOServiceOpen(found, mach_task_self(), VCNIOKIT_CONN_VIDEO,
                       &io->video);
  }
  IOObjectRelease(found);
  if (kr == KERN_SUCCESS) {
    kr = IOConnectAddClient(io->video, io->shared);
  }
  if (kr != KERN_SUCCESS) {
    real_iokit_close(io);
    if (errBuf && errLen)
      snprintf(errBuf, errLen, "IOKit open/link failed: 0x%x", kr);
    return VCNIOKIT_ERR_IOKIT;
  }

  VcnIOKitTransport t;
  memset(&t, 0, sizeof(t));
  t.call = real_iokit_call;
  t.close = real_iokit_close;
  t.ctx = io;
  t.pciDeviceId = devId;
  snprintf(t.acceleratorName, sizeof(t.acceleratorName), "%s", accelName);
  t.selectors = selectors ? *selectors : vcniokit_default_selectors();

  VcnIOKitStatus st = vcniokit_open_with_transport(&t, outClient);
  if (st != VCNIOKIT_OK) real_iokit_close(io);
  return st;
}

void vcniokit_close(VcnIOKitClient* client) {
  if (!client) return;
  if (client->transport.close) {
    client->transport.close(client->transport.ctx);
  }
  free(client);
}

const VcnDeviceCaps* vcniokit_device_caps(const VcnIOKitClient* client) {
  return client ? &client->sched.caps : NULL;
}

VcnScheduler* vcniokit_scheduler(VcnIOKitClient* client) {
  return client ? &client->sched : NULL;
}

uint32_t vcniokit_device_id(const VcnIOKitClient* client) {
  return client ? client->transport.pciDeviceId : 0;
}

const char* vcniokit_accelerator_name(const VcnIOKitClient* client) {
  return client ? client->transport.acceleratorName : "";
}

VcnIOKitStatus vcniokit_get_hw_info(VcnIOKitClient* client,
                                    VcnHardwareInfo* outInfo) {
  if (!client || !outInfo) return VCNIOKIT_ERR_INVALID_ARG;
  if (!client->transport.selectors.videoGetHwInfo)
    return VCNIOKIT_ERR_SELECTOR_UNSET;
  size_t outSize = sizeof(*outInfo);
  memset(outInfo, 0, sizeof(*outInfo));
  int kr = client->transport.call(client->transport.ctx, false,
                                  client->transport.selectors.videoGetHwInfo,
                                  NULL, 0, outInfo, &outSize);
  return kr == 0 ? VCNIOKIT_OK : VCNIOKIT_ERR_IOKIT;
}

VcnIOKitStatus vcniokit_get_capabilities(VcnIOKitClient* client,
                                         VcnEngineCapabilities* outCaps) {
  if (!client || !outCaps) return VCNIOKIT_ERR_INVALID_ARG;
  if (!client->transport.selectors.videoGetCapabilities)
    return VCNIOKIT_ERR_SELECTOR_UNSET;
  size_t outSize = sizeof(*outCaps);
  memset(outCaps, 0, sizeof(*outCaps));
  int kr = client->transport.call(
      client->transport.ctx, false,
      client->transport.selectors.videoGetCapabilities, NULL, 0, outCaps,
      &outSize);
  return (kr == 0 && outSize == sizeof(*outCaps)) ? VCNIOKIT_OK
                                                  : VCNIOKIT_ERR_IOKIT;
}

VcnIOKitStatus vcniokit_get_surface_accel_id(VcnIOKitClient* client,
                                             uint32_t iosurfaceId,
                                             VcnIOSurfaceAccelIdInfo* outInfo) {
  if (!client || !outInfo || iosurfaceId == 0) return VCNIOKIT_ERR_INVALID_ARG;
  if (!client->transport.selectors.videoGetSurfaceAccelId)
    return VCNIOKIT_ERR_SELECTOR_UNSET;
  size_t outSize = sizeof(*outInfo);
  memset(outInfo, 0, sizeof(*outInfo));
  int kr = client->transport.call(
      client->transport.ctx, false,
      client->transport.selectors.videoGetSurfaceAccelId, &iosurfaceId,
      sizeof(iosurfaceId), outInfo, &outSize);
  return (kr == 0 && outSize == sizeof(*outInfo)) ? VCNIOKIT_OK
                                                  : VCNIOKIT_ERR_IOKIT;
}

VcnIOKitStatus vcniokit_create_context(VcnIOKitClient* client,
                                       VcnCodecBit codec, uint32_t width,
                                       uint32_t height, bool lowLatency,
                                       uint32_t vclkFloor,
                                       VcnIOKitContext* outCtx) {
  if (!client || !outCtx) return VCNIOKIT_ERR_INVALID_ARG;
  if (!vcniokit_is_gpu_armed()) return VCNIOKIT_ERR_NOT_ARMED;
  if (!client->transport.selectors.sharedCreateVcnCtx)
    return VCNIOKIT_ERR_SELECTOR_UNSET;

  VcnLease lease;
  if (!vcn_sched_acquire(&client->sched, codec, width, height, lowLatency,
                         &lease)) {
    return VCNIOKIT_ERR_UNSUPPORTED;
  }

  VcnContextCreateInfo inInfo;
  memset(&inInfo, 0, sizeof(inInfo));
  inInfo.version = 1u;
  inInfo.codecMask = (uint32_t)codec;
  inInfo.width = width;
  inInfo.height = height;
  inInfo.vcnInstance = lease.instance;
  inInfo.channelMode = (uint32_t)lease.channel;
  inInfo.highPriority = lowLatency ? 1u : 0u;
  inInfo.legacyVclkFloor = vclkFloor;
  inInfo.vclkFloor = vclkFloor;
  inInfo.minMclk = vclkFloor ? 40000u : 0u;

  VcnContextReturnInfo retInfo;
  memset(&retInfo, 0, sizeof(retInfo));
  size_t outSize = sizeof(retInfo);
  int kr = client->transport.call(
      client->transport.ctx, true,
      client->transport.selectors.sharedCreateVcnCtx, &inInfo, sizeof(inInfo),
      &retInfo, &outSize);
  if (kr != 0) {
    vcn_sched_release(&client->sched, &lease);
    return VCNIOKIT_ERR_IOKIT;
  }

  memset(outCtx, 0, sizeof(*outCtx));
  outCtx->contextId = retInfo.contextId;
  outCtx->lease = lease;
  outCtx->retInfo = retInfo;
  return VCNIOKIT_OK;
}

VcnIOKitStatus vcniokit_remove_context(VcnIOKitClient* client,
                                       VcnIOKitContext* ctx) {
  if (!client || !ctx) return VCNIOKIT_ERR_INVALID_ARG;
  if (!client->transport.selectors.sharedRemoveVcnCtx)
    return VCNIOKIT_ERR_SELECTOR_UNSET;
  uint32_t id = ctx->contextId;
  size_t outSize = 0;
  int kr = client->transport.call(
      client->transport.ctx, true,
      client->transport.selectors.sharedRemoveVcnCtx, &id, sizeof(id), NULL,
      &outSize);
  vcn_sched_release(&client->sched, &ctx->lease);
  ctx->contextId = 0;
  return kr == 0 ? VCNIOKIT_OK : VCNIOKIT_ERR_IOKIT;
}

VcnIOKitStatus vcniokit_send_pm_escape(VcnIOKitClient* client,
                                       const void* inBuf, size_t inSize,
                                       void* outBuf, size_t* outSize) {
  if (!client || !inBuf || inSize == 0) return VCNIOKIT_ERR_INVALID_ARG;
  if (!client->transport.selectors.videoSendPm)
    return VCNIOKIT_ERR_SELECTOR_UNSET;
  int kr = client->transport.call(client->transport.ctx, false,
                                  client->transport.selectors.videoSendPm,
                                  inBuf, inSize, outBuf, outSize);
  return kr == 0 ? VCNIOKIT_OK : VCNIOKIT_ERR_IOKIT;
}

VcnWatchdog* vcniokit_watchdog(VcnIOKitClient* client) {
  return client ? &client->watchdog : NULL;
}

VcnIOKitStatus vcniokit_probe_jpeg_channel(VcnIOKitClient* client,
                                           VcnJpegProbeResult* out) {
  if (!client || !out) return VCNIOKIT_ERR_INVALID_ARG;
  memset(out, 0, sizeof(*out));
  const VcnDeviceCaps* caps = vcniokit_device_caps(client);
  out->hardwareHasJpegBlock =
      (caps && caps->ipGen >= VCN_IP_VCN2 &&
       (caps->vcn0CodecMask & VCN_CODEC_JPEG_DEC) != 0);
  if (!out->hardwareHasJpegBlock) {
    out->requiresKextFallback = true;
    snprintf(out->reason, sizeof(out->reason),
             "ASIC lacks VCN 2.0+ hardware JPEG block");
    return VCNIOKIT_OK;
  }

  // Read-only IsGPUAccessible check via selector 258.
  struct {
    uint32_t size, code;
    uint64_t reserved;
  } accessIn = {16u, 0x00C0002Au, 0u};
  struct {
    uint32_t size, accessible, reserved;
  } accessOut = {0, 0, 0};
  size_t outSz = sizeof(accessOut);
  if (vcniokit_send_pm_escape(client, &accessIn, sizeof(accessIn), &accessOut,
                              &outSz) == VCNIOKIT_OK &&
      outSz >= sizeof(accessOut) && accessOut.accessible != 0) {
    out->gpuAccessible = true;
  }

  // Direct userspace JPEG submission requires validated CreateVcnContext &
  // RemoveVcnContext selectors; otherwise vcnjpegkext remains the safe path.
  if (out->gpuAccessible && client->transport.selectors.sharedCreateVcnCtx &&
      client->transport.selectors.sharedRemoveVcnCtx) {
    out->directUserspaceChannelReady = true;
    out->requiresKextFallback = false;
    snprintf(out->reason, sizeof(out->reason),
             "%s JPEG block reachable via direct userspace context",
             caps->family);
  } else {
    out->directUserspaceChannelReady = false;
    out->requiresKextFallback = true;
    snprintf(out->reason, sizeof(out->reason),
             "Apple AMDRadeonX6000 gates direct JPEG ring; use vcnjpegkext");
  }
  return VCNIOKIT_OK;
}
