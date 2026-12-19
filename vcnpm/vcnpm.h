// Cleanroom userspace AMD PowerPlay client for VCN clock floor control on
// macOS x86_64.
//
// Communicates directly with AMDRadeonX6000/X5000/X4000 through the standard
// IOKit video context escape selector (sendPMCommand = 258), avoiding kernel
// hooks or HWLibs UUID pinning.

#ifndef VCNPM_VCNPM_H_
#define VCNPM_VCNPM_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Explicit opt-in environment variable required before any live GPU PowerPlay
// mutation command is issued from CLI tools.
#define VCNPM_ALLOW_GPU_ENV "VCNPM_ALLOW_GPU"
#define VCNPM_ALLOW_GPU_VAL "yes-i-know-it-can-hang"

// IOKit user client connection types and external method selector.
enum {
  VCNPM_IOKIT_CONN_VIDEO = 3,
  VCNPM_IOKIT_CONN_SHARED = 6,
  VCNPM_SEL_SEND_PM_COMMAND = 258,  // 0x102 on AMDAccelVideoContext
};

// CWDDE PowerPlay escape codes (0x00C00000 | escape_index), as numbered in
// HWLibs' PEM_CWDDEPM escape table. 0x05 is GetConfigurablePowerSources and
// 0x57 is OD6_GetMaxClockAdjust: neither is a temperature or a clock table,
// and no escape there returns the VCN DPM levels.
enum {
  VCNPM_ESC_BASE = 0x00C00000u,
  VCNPM_ESC_GET_TEMPERATURE =
      VCNPM_ESC_BASE | 0x10u,  // PEM_CWDDEPM_GetTemperature
  VCNPM_ESC_IS_GPU_ACCESSIBLE = VCNPM_ESC_BASE | 0x2Au,
  VCNPM_ESC_ACTIVATE_CLIENT = VCNPM_ESC_BASE | 0x34u,
  VCNPM_ESC_PM_REQUEST = VCNPM_ESC_BASE | 0x53u,
};

// PowerPlay client identifiers.
enum {
  VCNPM_CLIENT_JPEG = 21u,
  VCNPM_CLIENT_VCN0 = 28u,
  VCNPM_CLIENT_VCN1 = 33u,
};

// Default validated Navi 21 / Navi 23 clock floor (matches VCNEncodeFloor):
// 132297 in 10 kHz units -> VCLK 1322 MHz (rounds up to top level), low 16 bits
// 1225 MHz DCLK soft minimum.
enum {
  VCNPM_DEFAULT_FLOOR = 132297u,
  VCNPM_DEFAULT_MIN_MCLK = 40000u,  // 400 MHz in 10 kHz units (encoder hint)
  VCNPM_PM_REQ_TAG = 0x5Cu,
};

// Status codes returned by vcnpm functions.
typedef enum {
  VCNPM_OK = 0,
  VCNPM_ERR_INVALID_ARG = -1,
  VCNPM_ERR_NOT_ARMED = -2,
  VCNPM_ERR_NO_DEVICE = -3,
  VCNPM_ERR_IOKIT = -4,
  VCNPM_ERR_GPU_INACCESSIBLE = -5,
  VCNPM_ERR_FLOOR_OUT_OF_RANGE = -6,
  VCNPM_ERR_REJECTED = -7,
  VCNPM_ERR_OOM = -8,
} VcnPmStatus;

// ---- CWDDE PowerPlay wire structs (packed/exact layout) ---------------------

typedef struct {
  uint32_t size;      // 16
  uint32_t code;      // VCNPM_ESC_*
  uint64_t reserved;  // 0
} VcnPmHeader;

typedef struct {
  uint32_t size;        // 12
  uint32_t accessible;  // non-zero when GPU is awake and reachable
  uint32_t reserved;
} VcnPmAccessOut;

typedef struct {
  VcnPmHeader hdr;          // +0x00 (16B)
  uint32_t payloadSize;     // +0x10 (+0x00): 112
  uint32_t tag;             // +0x14 (+0x04): 0x5C
  uint64_t contextHandle;   // +0x18 (+0x08): caller-chosen non-zero token
  uint32_t clientType;      // +0x20 (+0x10): VCNPM_CLIENT_VCN0 / VCN1 / JPEG
  uint32_t requestId;       // +0x24 (+0x14): 1
  uint32_t pmFlags;         // +0x28 (+0x18): 1 (normal) or 4 (high priority)
  uint32_t reserved0[2];    // +0x2C (+0x1C..0x23)
  uint32_t minMclk;         // +0x34 (+0x24 = +36): min MCLK in 10 kHz units
  uint32_t reserved1[5];    // +0x38 (+0x28..0x3B)
  uint32_t vclkFloor;       // +0x4C (+0x3C = +60): VCLK floor (10 kHz units)
  uint32_t reserved2;       // +0x50 (+0x40 = +64)
  uint32_t dclkFloor;       // +0x54 (+0x44 = +68): DCLK floor (10 kHz units, 0 ok)
  uint32_t reserved3[10];   // +0x58..0x7F
} VcnPmRequestIn;

typedef struct {
  uint32_t size;         // 72
  uint32_t valid;        // non-zero when populated
  uint32_t reserved;
  uint32_t resultSize;   // 56
  uint32_t result;       // 0 on PowerPlay success
  uint32_t words[13];
} VcnPmRequestOut;

typedef struct {
  VcnPmHeader hdr;         // +0x00 (16B)
  uint32_t payloadSize;    // +0x10 (+0x00): 32
  uint32_t clientType;     // +0x14 (+0x04): VCNPM_CLIENT_VCN0 / VCN1
  uint32_t contextId;      // +0x18 (+0x08)
  uint32_t activate;       // +0x1C (+0x0C): 1 = activate, 0 = deactivate
  uint32_t flags;          // +0x20 (+0x10): 0 on deactivate frees client entry
  uint32_t contextLow;     // +0x24 (+0x14): low 32 bits of contextHandle
  uint32_t contextHigh;    // +0x28 (+0x18): high 32 bits of contextHandle
  uint32_t pad;            // +0x2C (+0x1C): 0
} VcnPmActivateIn;

_Static_assert(sizeof(VcnPmHeader) == 16, "VcnPmHeader must be 16 bytes");
_Static_assert(sizeof(VcnPmAccessOut) == 12, "VcnPmAccessOut must be 12 bytes");
_Static_assert(sizeof(VcnPmRequestIn) == 128, "VcnPmRequestIn must be 128 bytes");
_Static_assert(sizeof(VcnPmRequestOut) == 72, "VcnPmRequestOut must be 72 bytes");
// GetTemperature (0x10): 8 bytes in, 8 out, as AMD's own
// AtiPowerPlayServices::getTemperature sends it (in {8, 0}, out size 8 set
// before the call, the temperature in millidegrees at +4).
typedef struct {
  VcnPmHeader hdr;       // +0x00 (16B)
  uint32_t payloadSize;  // +0x10: 8
  uint32_t controller;   // +0x14: thermal controller index (0 = primary)
} VcnPmTempIn;

typedef struct {
  uint32_t size;         // 8, set before the call
  int32_t tempMilliC;    // temperature in millidegrees Celsius
} VcnPmTempOut;

_Static_assert(sizeof(VcnPmActivateIn) == 48, "VcnPmActivateIn must be 48 bytes");
_Static_assert(sizeof(VcnPmTempIn) == 24, "VcnPmTempIn must be 24 bytes");
_Static_assert(sizeof(VcnPmTempOut) == 8, "VcnPmTempOut must be 8 bytes");
_Static_assert(__builtin_offsetof(VcnPmRequestIn, clientType) == 16 + 16,
               "clientType offset");
_Static_assert(__builtin_offsetof(VcnPmRequestIn, minMclk) == 16 + 36,
               "minMclk offset");
_Static_assert(__builtin_offsetof(VcnPmRequestIn, vclkFloor) == 16 + 60,
               "vclkFloor offset");
_Static_assert(__builtin_offsetof(VcnPmRequestIn, dclkFloor) == 16 + 68,
               "dclkFloor offset");

// ---- Chip clock bounds & helpers --------------------------------------------

typedef struct {
  const char* family;
  uint16_t vclkMinMHz;
  uint16_t vclkTopMHz;
  uint16_t dclkMinMHz;
  uint16_t dclkTopMHz;
  bool validatedDefault;
} VcnPmChipLevels;

static inline uint32_t vcnpm_floor_vclk_mhz(uint32_t floor) {
  return floor / 100u;
}
static inline uint32_t vcnpm_floor_dclk_mhz(uint32_t floor) {
  return floor & 0xFFFFu;
}

bool vcnpm_chip_levels_for_device(uint32_t pciDeviceId, VcnPmChipLevels* out);
bool vcnpm_floor_fits_chip(uint32_t floor, const VcnPmChipLevels* levels);
uint32_t vcnpm_default_floor_for_device(uint32_t pciDeviceId);
// Computes a safe packed clock floor strictly inside (min..top] for both
// VCLK and DCLK (returns VCNPM_DEFAULT_FLOOR when it fits).
uint32_t vcnpm_compute_safe_floor(const VcnPmChipLevels* levels);

// ---- Transport abstraction (real IOKit or host test mock) -------------------

typedef int (*VcnPmCallFn)(void* ctx, uint32_t selector, const void* inBuf,
                           size_t inSize, void* outBuf, size_t* outSize);
typedef void (*VcnPmCloseFn)(void* ctx);
typedef int (*VcnPmTempFallbackFn)(void* ctx, int32_t* outMilliC);

typedef struct {
  VcnPmCallFn call;
  VcnPmCloseFn close;
  VcnPmTempFallbackFn readTempMilliC;
  void* ctx;
  uint32_t pciDeviceId;
  char acceleratorName[128];
} VcnPmTransport;

typedef struct VcnPmSession VcnPmSession;

typedef struct {
  uint32_t clientType;     // VCNPM_CLIENT_VCN0 (default if 0) or VCN1
  uint32_t contextId;      // caller-assigned ID (1 if 0)
  uint64_t contextHandle;  // non-zero unique handle (auto-generated if 0)
  uint32_t vclkFloor;      // 10 kHz units (e.g. 132297); required > 0
  uint32_t dclkFloor;      // optional explicit DCLK field (0 matches Apple)
  uint32_t minMclk;        // 10 kHz units (defaults to VCNPM_DEFAULT_MIN_MCLK)
  uint32_t pmFlags;        // 1 (default if 0) or 4
  bool allowUnvalidatedChip;
} VcnPmFloorRequest;

// In-process opt-in flag (for callers without env var, e.g. libraries/tests).
extern int vcnpm_gpu_armed;
bool vcnpm_is_gpu_armed(void);

// Packet builders (pure functions; safe to test without hardware).
void vcnpm_build_access_req(VcnPmHeader* out);
VcnPmStatus vcnpm_build_pm_request(const VcnPmFloorRequest* req,
                                   VcnPmRequestIn* out);
void vcnpm_build_activate_req(uint32_t clientType, uint32_t contextId,
                              uint64_t contextHandle, bool activate,
                              uint32_t flags, VcnPmActivateIn* out);

// Session lifecycle.
VcnPmStatus vcnpm_open_with_transport(const VcnPmTransport* transport,
                                      VcnPmSession** outSession);
VcnPmStatus vcnpm_open_iokit(VcnPmSession** outSession, char* errBuf,
                             size_t errLen);
void vcnpm_close(VcnPmSession* session);

uint32_t vcnpm_device_id(const VcnPmSession* session);
const char* vcnpm_accelerator_name(const VcnPmSession* session);
bool vcnpm_is_floor_active(const VcnPmSession* session);

// Low-level and high-level PowerPlay calls.
VcnPmStatus vcnpm_check_gpu_accessible(VcnPmSession* session, bool* accessible);
VcnPmStatus vcnpm_acquire_floor(VcnPmSession* session,
                                const VcnPmFloorRequest* req,
                                VcnPmRequestOut* pmOut);
VcnPmStatus vcnpm_release_floor(VcnPmSession* session);

// The kernel deactivates only a VCN context's own PowerPlay client when the
// context stops, not one a process made up a handle for. `hold` therefore
// uses one fixed handle, so that a floor left by a holder that died can be
// found and released: by the watcher below, by the next `hold` before it
// asks for its own, or by `vcnpm release`.
#define VCNPM_HOLD_HANDLE 0x56434E50484F4C44ULL  // "VCNPHOLD"

// Deactivates the client with that handle, whoever activated it.
VcnPmStatus vcnpm_release_handle(VcnPmSession* session, uint32_t clientType,
                                 uint32_t contextId, uint64_t contextHandle);

// Starts a process that releases the floor of `clientType` under
// VCNPM_HOLD_HANDLE (through a session of its own, from `openSession`) when
// the caller dies without saying it released it, SIGKILL included: it waits
// on a pipe, and the end of the pipe without a word means the holder died.
// Returns the watcher's pid and the descriptor to tell it with, or -1.
// vcnpm_watcher_done() tells it the floor is released and waits for it.
// Its exit status: 0 told so, 1 released a leftover, 2 could not.
typedef VcnPmStatus (*VcnPmOpenFn)(void* ctx, VcnPmSession** outSession);
int vcnpm_start_release_watcher(uint32_t clientType, VcnPmOpenFn openSession,
                                void* openCtx, int* notifyFd);
int vcnpm_watcher_done(int watcherPid, int notifyFd);

// Read-only telemetry (safe without arming).
void vcnpm_build_temp_req(uint32_t controllerIdx, VcnPmTempIn* out);
VcnPmStatus vcnpm_query_temperature(VcnPmSession* session,
                                    uint32_t controllerIdx,
                                    int32_t* outMilliC);

// Hysteresis thermal guard for active clock floors.
typedef struct {
  int32_t tripMilliC;     // release floor at or above this temp (e.g. 95000)
  int32_t resumeMilliC;   // re-acquire at or below this temp (e.g. 85000)
  bool throttled;         // currently backed off due to thermal trip
  uint32_t tripCount;     // number of thermal back-offs observed
  int32_t lastTempMilliC; // last measured temperature
  VcnPmFloorRequest savedReq;
} VcnPmThermalGuard;

void vcnpm_thermal_guard_init(VcnPmThermalGuard* g, int32_t tripMilliC,
                              int32_t resumeMilliC,
                              const VcnPmFloorRequest* req);
VcnPmStatus vcnpm_thermal_guard_step(VcnPmThermalGuard* g,
                                     VcnPmSession* session,
                                     int32_t* outTempMilliC);

const char* vcnpm_status_string(VcnPmStatus status);

#ifdef __cplusplus
}
#endif

#endif  // VCNPM_VCNPM_H_
