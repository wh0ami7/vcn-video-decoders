// Cleanroom direct IOKit VCN transport combining shared+video user clients,
// PowerPlay clock floors (vcnpm), VCN0/VCN1 scheduling, and IB builders.

#ifndef VCNIOKIT_VCNIOKIT_H_
#define VCNIOKIT_VCNIOKIT_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "vcn_ib.h"
#include "vcn_sched.h"
#include "vcn_watchdog.h"
#include "vcniokit_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  VCNIOKIT_OK = 0,
  VCNIOKIT_ERR_INVALID_ARG = -1,
  VCNIOKIT_ERR_NOT_ARMED = -2,
  VCNIOKIT_ERR_NO_DEVICE = -3,
  VCNIOKIT_ERR_IOKIT = -4,
  VCNIOKIT_ERR_UNSUPPORTED = -5,
  VCNIOKIT_ERR_SELECTOR_UNSET = -6,
  VCNIOKIT_ERR_OOM = -7,
} VcnIOKitStatus;

typedef int (*VcnIOKitCallFn)(void* ctx, bool isSharedClient, uint32_t selector,
                              const void* inBuf, size_t inSize, void* outBuf,
                              size_t* outSize);
typedef void (*VcnIOKitCloseFn)(void* ctx);

typedef struct {
  VcnIOKitCallFn call;
  VcnIOKitCloseFn close;
  void* ctx;
  uint32_t pciDeviceId;
  char acceleratorName[128];
  VcnIOKitSelectors selectors;
} VcnIOKitTransport;

typedef struct VcnIOKitClient VcnIOKitClient;

typedef struct {
  uint32_t contextId;
  VcnLease lease;
  VcnContextReturnInfo retInfo;
} VcnIOKitContext;

extern int vcniokit_gpu_armed;
bool vcniokit_is_gpu_armed(void);

VcnIOKitStatus vcniokit_open_with_transport(const VcnIOKitTransport* transport,
                                            VcnIOKitClient** outClient);
VcnIOKitStatus vcniokit_open_iokit(const VcnIOKitSelectors* selectors,
                                   VcnIOKitClient** outClient, char* errBuf,
                                   size_t errLen);
void vcniokit_close(VcnIOKitClient* client);

const VcnDeviceCaps* vcniokit_device_caps(const VcnIOKitClient* client);
VcnScheduler* vcniokit_scheduler(VcnIOKitClient* client);
uint32_t vcniokit_device_id(const VcnIOKitClient* client);
const char* vcniokit_accelerator_name(const VcnIOKitClient* client);

// Query hardware info / IOSurface accel ID (requires matching selector set).
VcnIOKitStatus vcniokit_get_hw_info(VcnIOKitClient* client,
                                    VcnHardwareInfo* outInfo);
VcnIOKitStatus vcniokit_get_capabilities(VcnIOKitClient* client,
                                         VcnEngineCapabilities* outCaps);
VcnIOKitStatus vcniokit_get_surface_accel_id(VcnIOKitClient* client,
                                             uint32_t iosurfaceId,
                                             VcnIOSurfaceAccelIdInfo* outInfo);

// Scheduled VCN context creation/destruction with VCN0/VCN1 invariant checks
// and optional inline VCLK clock floor (+0x48).
VcnIOKitStatus vcniokit_create_context(VcnIOKitClient* client,
                                       VcnCodecBit codec, uint32_t width,
                                       uint32_t height, bool lowLatency,
                                       uint32_t vclkFloor,
                                       VcnIOKitContext* outCtx);
VcnIOKitStatus vcniokit_remove_context(VcnIOKitClient* client,
                                       VcnIOKitContext* ctx);

// Direct PowerPlay escape through AMDAccelVideoContext selector 258.
VcnIOKitStatus vcniokit_send_pm_escape(VcnIOKitClient* client,
                                       const void* inBuf, size_t inSize,
                                       void* outBuf, size_t* outSize);

// Per-client VCN hang watchdog access.
VcnWatchdog* vcniokit_watchdog(VcnIOKitClient* client);

// Cleanroom read-only probe for userspace VCN JPEG channel readiness vs
// vcnjpegkext fallback requirement.
typedef struct {
  bool hardwareHasJpegBlock;
  bool gpuAccessible;
  bool directUserspaceChannelReady;
  bool requiresKextFallback;
  char reason[128];
} VcnJpegProbeResult;

VcnIOKitStatus vcniokit_probe_jpeg_channel(VcnIOKitClient* client,
                                           VcnJpegProbeResult* out);

#ifdef __cplusplus
}
#endif

#endif  // VCNIOKIT_VCNIOKIT_H_
