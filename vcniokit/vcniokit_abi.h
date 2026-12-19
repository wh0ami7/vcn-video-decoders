// Cleanroom AMD VCN 2.0/3.0 IOKit & ring/IB ABI definitions for macOS x86_64.
//
// Portions of the VCN ring command IDs and unified-queue IB header layout are
// derived from AMD's MIT-licensed Linux amdgpu driver headers
// (drivers/gpu/drm/amd/amdgpu/amdgpu_vcn.h, amdgpu_vcn.c, vcn_v2_0.c,
// vcn_v3_0.c, Copyright Advanced Micro Devices, Inc., MIT License).

#ifndef VCNIOKIT_VCNIOKIT_ABI_H_
#define VCNIOKIT_VCNIOKIT_ABI_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Explicit opt-in required for live GPU IOKit VCN calls.
#define VCNIOKIT_ALLOW_GPU_ENV "VCNIOKIT_ALLOW_GPU"
#define VCNIOKIT_ALLOW_GPU_VAL "yes-i-know-it-can-hang"

// IOKit connection types on AMDRadeonX6000/X5000/X4000_AMDGraphicsAccelerator.
enum {
  VCNIOKIT_CONN_VIDEO = 3u,
  VCNIOKIT_CONN_SHARED = 6u,
};

// Verified custom selector on AMDAccelVideoContext (custom range 0x100..0x111).
enum {
  VCNIOKIT_VIDEO_SEL_MIN = 0x100u,
  VCNIOKIT_VIDEO_SEL_SEND_PM = 0x102u,  // 258: sendPMCommand (verified)
  VCNIOKIT_VIDEO_SEL_MAX = 0x111u,
};

// Custom selector range on AMDAccelSharedUserClient (0x100..0x117).
enum {
  VCNIOKIT_SHARED_SEL_MIN = 0x100u,
  VCNIOKIT_SHARED_SEL_MAX = 0x117u,
};

// Configurable selector table so driver-specific indices can be validated or
// injected in host tests without hardcoding unverified selectors.
typedef struct {
  uint32_t videoSendPm;            // 0x102 (verified)
  uint32_t videoGetHwInfo;         // 0 = unset/disabled
  uint32_t videoGetSurfaceAccelId; // 0 = unset/disabled
  uint32_t sharedCreateVcnCtx;     // 0 = unset/disabled
  uint32_t sharedRemoveVcnCtx;     // 0 = unset/disabled
} VcnIOKitSelectors;

static inline VcnIOKitSelectors vcniokit_default_selectors(void) {
  VcnIOKitSelectors s = {
      .videoSendPm = VCNIOKIT_VIDEO_SEL_SEND_PM,
      .videoGetHwInfo = 0u,
      .videoGetSurfaceAccelId = 0u,
      .sharedCreateVcnCtx = 0u,
      .sharedRemoveVcnCtx = 0u,
  };
  return s;
}

// Cleanroom layout for VCN context creation payload (matches verified offsets
// read by AMDAccelVCNContext::init and AMDAccelShared::CreateVcnContext).
typedef struct {
  uint32_t version;        // +0x00
  uint32_t codecMask;      // +0x04
  uint32_t width;          // +0x08
  uint32_t height;         // +0x0C
  uint32_t reserved0[4];   // +0x10..0x1F
  uint64_t pmClientHandle; // +0x20: PowerPlay client handle
  uint32_t reserved1[2];   // +0x28..0x2F
  uint32_t vcnInstance;      // +0x30: 0 = VCN0 (engine 8), 1 = VCN1 (engine 9)
  uint32_t channelMode;      // +0x34: 0 = unified/default, 1 = dec, 2 = enc, 3 = llq
  uint32_t legacyVclkFloor;  // +0x38: 10 kHz units (legacy 0x00C00033 when pmClientHandle == 0)
  uint32_t minMclk;          // +0x3C: 10 kHz units (0x00C00053 & legacy 0x00C00033)
  uint32_t reserved2;      // +0x40
  uint32_t highPriority;   // +0x44: 1 -> pmFlags=4, else pmFlags=1
  uint32_t vclkFloor;      // +0x48: 10 kHz units (applied to VCLK & DCLK)
  uint32_t reserved3[5];   // +0x4C..0x5F
} VcnContextCreateInfo;

typedef struct {
  uint32_t contextId;
  uint32_t assignedInstance;
  uint32_t channelMask;
  uint32_t capabilities;
  uint64_t driverHandle;
  uint32_t reserved[4];
} VcnContextReturnInfo;

typedef struct {
  uint32_t pciDeviceId;
  uint32_t vcnIpVersion;
  uint32_t numInstances;
  uint32_t unifiedQueue;
  uint32_t reserved[12];
} VcnHardwareInfo;

typedef struct {
  uint32_t iosurfaceId;
  uint32_t accelResourceId;
  uint64_t gpuVirtualAddress;
  uint32_t pitchBytes;
  uint32_t heightAligned;
  uint32_t reserved[2];
} VcnIOSurfaceAccelIdInfo;

_Static_assert(sizeof(VcnContextCreateInfo) == 0x60,
               "VcnContextCreateInfo size");
_Static_assert(__builtin_offsetof(VcnContextCreateInfo, pmClientHandle) == 0x20,
               "pmClientHandle offset");
_Static_assert(__builtin_offsetof(VcnContextCreateInfo, vcnInstance) == 0x30,
               "vcnInstance offset");
_Static_assert(__builtin_offsetof(VcnContextCreateInfo, legacyVclkFloor) == 0x38,
               "legacyVclkFloor offset");
_Static_assert(__builtin_offsetof(VcnContextCreateInfo, minMclk) == 0x3C,
               "minMclk offset");
_Static_assert(__builtin_offsetof(VcnContextCreateInfo, highPriority) == 0x44,
               "highPriority offset");
_Static_assert(__builtin_offsetof(VcnContextCreateInfo, vclkFloor) == 0x48,
               "vclkFloor offset");

// ---- AMD VCN 2.0 / 3.0 Ring & Unified Queue Packet Constants (MIT) ----------

// Legacy VCN 2.0/3.0 encode ring command opcodes (amdgpu_vcn.h).
enum {
  VCN_ENC_CMD_NO_OP = 0x00000000u,
  VCN_ENC_CMD_END = 0x00000001u,
  VCN_ENC_CMD_IB = 0x00000002u,
  VCN_ENC_CMD_FENCE = 0x00000003u,
  VCN_ENC_CMD_TRAP = 0x00000004u,
  VCN_ENC_CMD_IB_AUTO = 0x00000005u,
  VCN_ENC_CMD_SEMAPHORE = 0x00000006u,
  VCN_ENC_CMD_FENCE_WAIT = 0x00000007u,
  VCN_ENC_CMD_REG_WRITE = 0x0000000Bu,
  VCN_ENC_CMD_REG_WAIT = 0x0000000Cu,
};

// VCN decode KMD command types (amdgpu_vcn.h).
enum {
  VCN_DEC_KMD_CMD_DATA0 = 0x81000000u,
  VCN_DEC_KMD_CMD_GPCOM_VCPU_CMD = 0x80000000u,
  VCN_DEC_KMD_CMD_GPCOM_VCPU_DATA0 = 0x80000001u,
  VCN_DEC_KMD_CMD_GPCOM_VCPU_DATA1 = 0x80000002u,
  VCN_DEC_KMD_CMD_REG_RANGE = 0x00000001u,
  VCN_DEC_CMD_FENCE = 0x00000000u,
  VCN_DEC_CMD_TRAP = 0x00000001u,
  VCN_DEC_CMD_WRITE_REG = 0x00000004u,
  VCN_DEC_CMD_REG_READ_COND_WAIT = 0x00000006u,
  VCN_DEC_CMD_PACKET_START = 0x0000000Au,
  VCN_DEC_CMD_PACKET_END = 0x0000000Bu,
};

// VCN software / unified queue IB header constants (amdgpu_vcn.h / vcn_sw_ring.c).
enum {
  VCN_IB_TYPE_ENGINE_INFO = 0x30000001u,
  VCN_IB_TYPE_SIGNATURE = 0x30000002u,
  VCN_ENGINE_TYPE_ENCODE = 0x00000002u,
  VCN_ENGINE_TYPE_DECODE = 0x00000003u,
  VCN_ENGINE_TYPE_ENCODE_QUEUE = 0x00000004u,
};

// VCN encode IB session control packet headers (amdgpu_vcn.c).
enum {
  VCN_ENC_IB_PARAM_SESSION_INFO = 0x00000001u,
  VCN_ENC_IB_PARAM_TASK_INFO = 0x00000002u,
  VCN_ENC_IB_OP_INITIALIZE = 0x08000001u,
  VCN_ENC_IB_OP_CLOSE_SESSION = 0x08000002u,
  VCN_ENC_IB_OP_ENCODE = 0x08000003u,
  VCN_ENC_IB_OP_INIT_RC = 0x08000004u,
  VCN_ENC_IB_OP_INIT_RC_VBV_BUFFER_LEVEL = 0x08000005u,
  VCN_ENC_IB_OP_SET_SPEED_ENCODING_MODE = 0x08000006u,
  VCN_ENC_IB_OP_SET_BALANCE_ENCODING_MODE = 0x08000007u,
  VCN_ENC_IB_OP_SET_QUALITY_ENCODING_MODE = 0x08000008u,
};

// VCN decode codec message types (vcn_v3_0.c: vcn_v3_0_dec_msg).
enum {
  VCN_DEC_CODEC_H264 = 0x00000007u,
  VCN_DEC_CODEC_HEVC = 0x00000010u,
  VCN_DEC_CODEC_VP9 = 0x00000011u,
  VCN_DEC_CODEC_AV1 = 0x00000013u,
};

#ifdef __cplusplus
}
#endif

#endif  // VCNIOKIT_VCNIOKIT_ABI_H_
