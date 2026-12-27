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
  VCNIOKIT_VIDEO_SEL_GET_HW_INFO = 0x100u,          // ScalarIStructO 0/280
  VCNIOKIT_VIDEO_SEL_GET_SURFACE_ACCEL_ID = 0x101u, // ScalarIStructO 0/4
  VCNIOKIT_VIDEO_SEL_SEND_PM = 0x102u,              // StructIStructO var/var
  VCNIOKIT_VIDEO_SEL_GET_CAPABILITIES = 0x103u,     // StructIStructO 0/104
  VCNIOKIT_VIDEO_SEL_NEW_CONTEXT = 0x104u,          // StructIStructO 80/4
  VCNIOKIT_VIDEO_SEL_REMOVE_CONTEXT = 0x105u,       // StructIStructO 8/0
  VCNIOKIT_VIDEO_SEL_START_ENGINE = 0x106u,         // StructIStructO 12/0
  VCNIOKIT_VIDEO_SEL_KERNEL_DEBUG_LOG = 0x111u,     // StructIStructO 520/0
  VCNIOKIT_VIDEO_SEL_MAX = 0x111u,
};

// Custom selector range on AMDAccelSharedUserClient (0x100..0x117).
// Verified on AMDRadeonX6000 (24H241, zword).
enum {
  VCNIOKIT_SHARED_SEL_MIN = 0x100u,
  VCNIOKIT_SHARED_SEL_CREATE_VCN_CTX = 0x107u,      // StructIStructO 80/4
  VCNIOKIT_SHARED_SEL_REMOVE_VCN_CTX = 0x108u,      // ScalarIScalarO 1/0
  VCNIOKIT_SHARED_SEL_SET_STABLE_CLOCK = 0x10Bu,    // StructIStructO 4/16 (entitlement-gated)
  VCNIOKIT_SHARED_SEL_POWER_FEATURES = 0x10Cu,      // StructIStructO 4/4
  VCNIOKIT_SHARED_SEL_MAX = 0x117u,
};

// Configurable selector table so driver-specific indices can be validated or
// injected in host tests without hardcoding unverified selectors.
typedef struct {
  uint32_t videoSendPm;            // 0x102 (verified)
  uint32_t videoGetHwInfo;         // 0x100 (read-only)
  uint32_t videoGetSurfaceAccelId; // 0x101 (read-only)
  uint32_t videoGetCapabilities;   // 0x103 (read-only, 104 B)
  uint32_t sharedCreateVcnCtx;     // 0x107 (0 = disabled by default)
  uint32_t sharedRemoveVcnCtx;     // 0x108 (0 = disabled by default)
} VcnIOKitSelectors;

// Read-only safe default: mutating context create/remove stay disabled until
// explicitly opted in with vcniokit_verified_selectors() + VCNIOKIT_ALLOW_GPU.
static inline VcnIOKitSelectors vcniokit_default_selectors(void) {
  VcnIOKitSelectors s = {
      .videoSendPm = VCNIOKIT_VIDEO_SEL_SEND_PM,
      .videoGetHwInfo = 0u,
      .videoGetSurfaceAccelId = 0u,
      .videoGetCapabilities = VCNIOKIT_VIDEO_SEL_GET_CAPABILITIES,
      .sharedCreateVcnCtx = 0u,
      .sharedRemoveVcnCtx = 0u,
  };
  return s;
}

// Full verified selector table for AMDRadeonX6000 (24H241, Navi 21).
static inline VcnIOKitSelectors vcniokit_verified_selectors(void) {
  VcnIOKitSelectors s = {
      .videoSendPm = VCNIOKIT_VIDEO_SEL_SEND_PM,
      .videoGetHwInfo = VCNIOKIT_VIDEO_SEL_GET_HW_INFO,
      .videoGetSurfaceAccelId = VCNIOKIT_VIDEO_SEL_GET_SURFACE_ACCEL_ID,
      .videoGetCapabilities = VCNIOKIT_VIDEO_SEL_GET_CAPABILITIES,
      .sharedCreateVcnCtx = VCNIOKIT_SHARED_SEL_CREATE_VCN_CTX,
      .sharedRemoveVcnCtx = VCNIOKIT_SHARED_SEL_REMOVE_VCN_CTX,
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
  uint32_t reserved3;      // +0x4C..0x4F
} VcnContextCreateInfo;

// Matches AMDAccelVCNContext::requestCapability (0xbe816a6): writes *rsi = rdi[0x14].
typedef struct {
  uint32_t contextId;      // +0x00 (4 B, StructIStructO 80/4)
} VcnContextReturnInfo;

// Matches AMDNavi10VideoContext::getCapabilities (0xbe820fa): 13 qwords (104 B).
// vcn0[0..3] from ctx+0x1240, vcn1[0..3] from ctx+0x1248, engineFlags at +0x60
// (byte +0x2d0 of active VCN engine; VCN1 overwrites VCN0 if present).
typedef struct {
  uint64_t vcn0[4];        // +0x00..0x1F
  uint64_t vcn1[4];        // +0x20..0x3F
  uint64_t reserved[4];    // +0x40..0x5F
  uint32_t engineFlags;    // +0x60
  uint32_t pad;            // +0x64
} VcnEngineCapabilities;

// Matches AMDAccelVideoContext::getHWInfo (0x100): ScalarIStructO 0/280.
typedef struct {
  uint32_t pciDeviceId;
  uint32_t vcnIpVersion;
  uint32_t numInstances;
  uint32_t unifiedQueue;
  uint32_t reserved[66];
} VcnHardwareInfo;

// Matches AMDAccelVideoContext::getIOSurfaceAccelId (0x101): ScalarIStructO 0/4.
typedef struct {
  uint32_t accelResourceId;
} VcnIOSurfaceAccelIdInfo;

_Static_assert(sizeof(VcnContextCreateInfo) == 0x50,
               "VcnContextCreateInfo size (sVideoContextCreateInfo = 80 B)");
_Static_assert(sizeof(VcnContextReturnInfo) == 4,
               "VcnContextReturnInfo size (sVideoContextReturnInfo = 4 B)");
_Static_assert(sizeof(VcnEngineCapabilities) == 104,
               "VcnEngineCapabilities size (sAMDHWEngineCapability = 104 B)");
_Static_assert(sizeof(VcnHardwareInfo) == 280,
               "VcnHardwareInfo size (getHWInfo = 280 B)");
_Static_assert(sizeof(VcnIOSurfaceAccelIdInfo) == 4,
               "VcnIOSurfaceAccelIdInfo size (getIOSurfaceAccelId = 4 B)");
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
  VCN_ENC_CMD_REG_WRITE = 0x0000000Bu,
  VCN_ENC_CMD_REG_WAIT = 0x0000000Cu,
};

// VCN decode ring commands (amdgpu_vcn.h): VCN_DEC_KMD_CMD | (cmd << 1) goes
// to the GPCOM_VCPU_CMD register. Every name here is the kernel's; the encode
// ring above has only the kernel's commands too (checked by
// tests/gen_mesa_layout.py with a Linux tree).
enum {
  VCN_DEC_KMD_CMD = 0x80000000u,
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
};

// VCN encode IB session control packets, as Linux's ring test sends them
// (amdgpu_vcn.c, amdgpu_vcn_enc_get_create_msg / _get_destroy_msg). Linux has
// no other op; the encoder's frame ops are Mesa's (vcnenc/vcnenc_msg.h,
// RENCODE_IB_OP_*, 0x0100000N), checked by tests/gen_mesa_layout.py.
enum {
  VCN_ENC_IB_PARAM_SESSION_INFO = 0x00000001u,
  VCN_ENC_IB_PARAM_TASK_INFO = 0x00000002u,
  VCN_ENC_IB_OP_INITIALIZE = 0x08000001u,
  VCN_ENC_IB_OP_CLOSE_SESSION = 0x08000002u,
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
