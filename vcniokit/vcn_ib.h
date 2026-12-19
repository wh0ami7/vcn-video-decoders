// Cleanroom VCN 2.0/3.0 ring and unified-queue IB packet builder.
//
// Unified-queue signature/checksum and encode ring command encoding follow
// AMD's MIT-licensed amdgpu_vcn.c / vcn_v2_0.c / vcn_sw_ring.c specifications.

#ifndef VCNIOKIT_VCN_IB_H_
#define VCNIOKIT_VCN_IB_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "vcniokit_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  uint32_t* buf;
  size_t capacityDw;
  size_t lenDw;
  bool overflow;
} VcnIbWriter;

typedef struct {
  size_t headerStartDw;
  size_t checksumSlotDw;
  size_t packSizeSlotDw;
  size_t payloadBytesSlotDw;
  size_t payloadStartDw;
} VcnUnifiedIbMark;

void vcn_ib_init(VcnIbWriter* w, uint32_t* storage, size_t capacityDw);
bool vcn_ib_put(VcnIbWriter* w, uint32_t dw);
bool vcn_ib_put_u64_lo_hi(VcnIbWriter* w, uint64_t addr);
bool vcn_ib_put_u64_hi_lo(VcnIbWriter* w, uint64_t addr);
bool vcn_ib_pad_align(VcnIbWriter* w, size_t alignDw, uint32_t fillDw);

// Legacy VCN 2.0/3.0 encode ring commands.
bool vcn_ring_emit_nop(VcnIbWriter* w, uint32_t count);
bool vcn_ring_emit_end(VcnIbWriter* w);
bool vcn_ring_emit_ib(VcnIbWriter* w, uint32_t vmid, uint64_t gpuAddr,
                      uint32_t sizeDw);
bool vcn_ring_emit_fence(VcnIbWriter* w, uint64_t fenceAddr, uint32_t seq,
                         bool trap);
bool vcn_ring_emit_reg_write(VcnIbWriter* w, uint32_t regByteOffset,
                             uint32_t value);
bool vcn_ring_emit_reg_wait(VcnIbWriter* w, uint32_t regByteOffset,
                            uint32_t refValue, uint32_t mask);

// Unified queue IB header + checksum (AMD VCN 3.0+ SW ring / unified queue).
bool vcn_uq_begin(VcnIbWriter* w, uint32_t engineType, VcnUnifiedIbMark* mark);
bool vcn_uq_end(VcnIbWriter* w, const VcnUnifiedIbMark* mark,
                uint32_t* outChecksum);
uint32_t vcn_uq_compute_checksum(const uint32_t* dwords, size_t countDw);

// Encode session create / destroy IB packets (matching amdgpu_vcn.c).
bool vcn_enc_emit_session_info(VcnIbWriter* w, uint32_t sessionHandle,
                               uint64_t sessionCtxAddr);
bool vcn_enc_emit_task_info(VcnIbWriter* w, uint32_t totalBytes,
                            uint32_t taskId, uint32_t maxFeedbacks);
bool vcn_enc_emit_op(VcnIbWriter* w, uint32_t opCode);
bool vcn_enc_build_create_ib(VcnIbWriter* w, uint32_t sessionHandle,
                             uint64_t sessionCtxAddr, bool unifiedQueue);
bool vcn_enc_build_destroy_ib(VcnIbWriter* w, uint32_t sessionHandle,
                              uint64_t sessionCtxAddr, bool unifiedQueue);

// Cleanroom AMD VCN 2.0/3.0 JPEG PACKETJ helpers (Linux amdgpu jpeg_v2_0.h /
// jpeg_v3_0.c, MIT License).
enum {
  VCN_JPEG_PACKETJ_TYPE0 = 0u,  // direct register write
  VCN_JPEG_PACKETJ_TYPE3 = 3u,  // conditional/nop
  VCN_JPEG_PACKETJ_TYPE6 = 6u,  // NOP / pad
  VCN_JPEG_REG_PITCH_INTERNAL = 0x401Fu,
};
uint32_t vcn_jpeg_make_packetj_hdr(uint32_t regOffset, uint32_t type,
                                   uint32_t cond, uint32_t r);
bool vcn_jpeg_emit_reg_write(VcnIbWriter* w, uint32_t regOffset,
                             uint32_t value);
// countDw must be even: each NOP is (header, 0).
bool vcn_jpeg_emit_nop(VcnIbWriter* w, uint32_t countDw);

#ifdef __cplusplus
}
#endif

#endif  // VCNIOKIT_VCN_IB_H_
