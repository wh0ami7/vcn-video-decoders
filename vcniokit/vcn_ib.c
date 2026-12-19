// Cleanroom VCN 2.0/3.0 ring and unified-queue IB packet builder.

#include "vcn_ib.h"

#include <string.h>

void vcn_ib_init(VcnIbWriter* w, uint32_t* storage, size_t capacityDw) {
  if (!w) return;
  w->buf = storage;
  w->capacityDw = capacityDw;
  w->lenDw = 0;
  w->overflow = false;
}

bool vcn_ib_put(VcnIbWriter* w, uint32_t dw) {
  if (!w || !w->buf || w->overflow) return false;
  if (w->lenDw >= w->capacityDw) {
    w->overflow = true;
    return false;
  }
  w->buf[w->lenDw++] = dw;
  return true;
}

bool vcn_ib_put_u64_lo_hi(VcnIbWriter* w, uint64_t addr) {
  return vcn_ib_put(w, (uint32_t)(addr & 0xFFFFFFFFu)) &&
         vcn_ib_put(w, (uint32_t)(addr >> 32));
}

bool vcn_ib_put_u64_hi_lo(VcnIbWriter* w, uint64_t addr) {
  return vcn_ib_put(w, (uint32_t)(addr >> 32)) &&
         vcn_ib_put(w, (uint32_t)(addr & 0xFFFFFFFFu));
}

bool vcn_ib_pad_align(VcnIbWriter* w, size_t alignDw, uint32_t fillDw) {
  if (!w || alignDw == 0) return false;
  while ((w->lenDw % alignDw) != 0) {
    if (!vcn_ib_put(w, fillDw)) return false;
  }
  return true;
}

bool vcn_ring_emit_nop(VcnIbWriter* w, uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    if (!vcn_ib_put(w, VCN_ENC_CMD_NO_OP)) return false;
  }
  return true;
}

bool vcn_ring_emit_end(VcnIbWriter* w) {
  return vcn_ib_put(w, VCN_ENC_CMD_END);
}

bool vcn_ring_emit_ib(VcnIbWriter* w, uint32_t vmid, uint64_t gpuAddr,
                      uint32_t sizeDw) {
  return vcn_ib_put(w, VCN_ENC_CMD_IB) && vcn_ib_put(w, vmid) &&
         vcn_ib_put_u64_lo_hi(w, gpuAddr) && vcn_ib_put(w, sizeDw);
}

bool vcn_ring_emit_fence(VcnIbWriter* w, uint64_t fenceAddr, uint32_t seq,
                         bool trap) {
  bool ok = vcn_ib_put(w, VCN_ENC_CMD_FENCE) &&
            vcn_ib_put_u64_lo_hi(w, fenceAddr) && vcn_ib_put(w, seq);
  if (ok && trap) ok = vcn_ib_put(w, VCN_ENC_CMD_TRAP);
  return ok;
}

bool vcn_ring_emit_reg_write(VcnIbWriter* w, uint32_t regByteOffset,
                             uint32_t value) {
  return vcn_ib_put(w, VCN_ENC_CMD_REG_WRITE) &&
         vcn_ib_put(w, regByteOffset) && vcn_ib_put(w, value);
}

bool vcn_ring_emit_reg_wait(VcnIbWriter* w, uint32_t regByteOffset,
                            uint32_t refValue, uint32_t mask) {
  return vcn_ib_put(w, VCN_ENC_CMD_REG_WAIT) && vcn_ib_put(w, regByteOffset) &&
         vcn_ib_put(w, refValue) && vcn_ib_put(w, mask);
}

uint32_t vcn_uq_compute_checksum(const uint32_t* dwords, size_t countDw) {
  uint32_t sum = 0;
  for (size_t i = 0; i < countDw; i++) {
    sum += dwords[i];
  }
  return sum;
}

bool vcn_uq_begin(VcnIbWriter* w, uint32_t engineType, VcnUnifiedIbMark* mark) {
  if (!w || !mark) return false;
  mark->headerStartDw = w->lenDw;
  // Signature packet (4 dwords): [16B, IB_TYPE_SIGNATURE, checksum, ib_pack_dw]
  if (!vcn_ib_put(w, 0x00000010u)) return false;
  if (!vcn_ib_put(w, VCN_IB_TYPE_SIGNATURE)) return false;
  mark->checksumSlotDw = w->lenDw;
  if (!vcn_ib_put(w, 0u)) return false;
  mark->packSizeSlotDw = w->lenDw;
  if (!vcn_ib_put(w, 0u)) return false;

  // Engine info packet (4 dwords): [16B, IB_TYPE_ENGINE_INFO, engineType, bytes]
  if (!vcn_ib_put(w, 0x00000010u)) return false;
  if (!vcn_ib_put(w, VCN_IB_TYPE_ENGINE_INFO)) return false;
  if (!vcn_ib_put(w, engineType)) return false;
  mark->payloadBytesSlotDw = w->lenDw;
  if (!vcn_ib_put(w, 0u)) return false;

  mark->payloadStartDw = w->lenDw;
  return true;
}

bool vcn_uq_end(VcnIbWriter* w, const VcnUnifiedIbMark* mark,
                uint32_t* outChecksum) {
  if (!w || !mark || w->overflow || w->lenDw < mark->payloadStartDw)
    return false;
  // Per amdgpu_vcn.c (amdgpu_vcn_unified_ring_ib_header): ib_pack_in_dw
  // covers everything from the engine-info header onward (the dwords after
  // the 4-dword signature packet), the engine-info packet carries the same
  // count in bytes (ib_pack_in_dw * 4, no signature), and the checksum sums
  // those dwords.
  size_t packDw = w->lenDw - (mark->headerStartDw + 4u);
  w->buf[mark->packSizeSlotDw] = (uint32_t)packDw;
  w->buf[mark->payloadBytesSlotDw] = (uint32_t)(packDw * 4u);
  uint32_t csum = vcn_uq_compute_checksum(&w->buf[mark->headerStartDw + 4u],
                                          packDw);
  w->buf[mark->checksumSlotDw] = csum;
  if (outChecksum) *outChecksum = csum;
  return true;
}

bool vcn_enc_emit_session_info(VcnIbWriter* w, uint32_t sessionHandle,
                               uint64_t sessionCtxAddr) {
  // 24 bytes (6 dwords): size, type=1, handle, addr_hi, addr_lo, padding=0.
  return vcn_ib_put(w, 0x00000018u) &&
         vcn_ib_put(w, VCN_ENC_IB_PARAM_SESSION_INFO) &&
         vcn_ib_put(w, sessionHandle) &&
         vcn_ib_put_u64_hi_lo(w, sessionCtxAddr) && vcn_ib_put(w, 0u);
}

bool vcn_enc_emit_task_info(VcnIbWriter* w, uint32_t totalBytes,
                            uint32_t taskId, uint32_t maxFeedbacks) {
  // 20 bytes (5 dwords): size, type=2, totalBytes, taskId, maxFeedbacks.
  return vcn_ib_put(w, 0x00000014u) &&
         vcn_ib_put(w, VCN_ENC_IB_PARAM_TASK_INFO) &&
         vcn_ib_put(w, totalBytes) && vcn_ib_put(w, taskId) &&
         vcn_ib_put(w, maxFeedbacks);
}

bool vcn_enc_emit_op(VcnIbWriter* w, uint32_t opCode) {
  // 8 bytes (2 dwords): size=8, opCode.
  return vcn_ib_put(w, 0x00000008u) && vcn_ib_put(w, opCode);
}

static bool build_session_op_ib(VcnIbWriter* w, uint32_t sessionHandle,
                                uint64_t sessionCtxAddr, uint32_t opCode,
                                bool unifiedQueue) {
  VcnUnifiedIbMark mark;
  if (unifiedQueue) {
    if (!vcn_uq_begin(w, VCN_ENGINE_TYPE_ENCODE, &mark)) return false;
  }
  if (!vcn_enc_emit_session_info(w, sessionHandle, sessionCtxAddr))
    return false;
  // The task's size counts the task-info packet and the ops after it, not
  // the session info: 0x1C for one op, as in amdgpu_vcn_enc_get_create_msg.
  size_t taskStart = w->lenDw;
  size_t taskInfoBytesSlot = w->lenDw + 2u;
  if (!vcn_enc_emit_task_info(w, 0u, 0u, 0u)) return false;
  if (!vcn_enc_emit_op(w, opCode)) return false;
  w->buf[taskInfoBytesSlot] = (uint32_t)((w->lenDw - taskStart) * 4u);

  if (unifiedQueue) {
    if (!vcn_uq_end(w, &mark, NULL)) return false;
  }
  // Zeros up to 16 dwords after the packets, outside every size above: the
  // firmware would read zeros inside them as packets of size 0.
  return vcn_ib_pad_align(w, 16u, VCN_ENC_CMD_NO_OP);
}

bool vcn_enc_build_create_ib(VcnIbWriter* w, uint32_t sessionHandle,
                             uint64_t sessionCtxAddr, bool unifiedQueue) {
  return build_session_op_ib(w, sessionHandle, sessionCtxAddr,
                             VCN_ENC_IB_OP_INITIALIZE, unifiedQueue);
}

bool vcn_enc_build_destroy_ib(VcnIbWriter* w, uint32_t sessionHandle,
                              uint64_t sessionCtxAddr, bool unifiedQueue) {
  return build_session_op_ib(w, sessionHandle, sessionCtxAddr,
                             VCN_ENC_IB_OP_CLOSE_SESSION, unifiedQueue);
}

uint32_t vcn_jpeg_make_packetj_hdr(uint32_t regOffset, uint32_t type,
                                   uint32_t cond, uint32_t r) {
  // Linux amdgpu PACKETJ(reg, r, cond, type) (soc15d.h):
  //   bits [17:0]  = regOffset
  //   bits [23:18] = r
  //   bits [27:24] = cond
  //   bits [31:28] = type
  // so the NOP, PACKETJ(0, 0, 0, PACKETJ_TYPE6), is 0x60000000.
  return (regOffset & 0x3FFFFu) | ((r & 0x3Fu) << 18) | ((cond & 0xFu) << 24) |
         ((type & 0xFu) << 28);
}

bool vcn_jpeg_emit_reg_write(VcnIbWriter* w, uint32_t regOffset,
                             uint32_t value) {
  uint32_t hdr =
      vcn_jpeg_make_packetj_hdr(regOffset, VCN_JPEG_PACKETJ_TYPE0, 0u, 0u);
  return vcn_ib_put(w, hdr) && vcn_ib_put(w, value);
}

bool vcn_jpeg_emit_nop(VcnIbWriter* w, uint32_t countDw) {
  // A NOP is a pair, header and a zero dword, as Linux pads JPEG rings
  // (jpeg_v2_0_dec_ring_nop): an odd count cannot be filled.
  if (countDw & 1u) return false;
  uint32_t hdr = vcn_jpeg_make_packetj_hdr(0u, VCN_JPEG_PACKETJ_TYPE6, 0u, 0u);
  for (uint32_t i = 0; i < countDw; i += 2) {
    if (!vcn_ib_put(w, hdr) || !vcn_ib_put(w, 0u)) return false;
  }
  return true;
}
