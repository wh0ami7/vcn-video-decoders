// Host ASan/UBSan tests for vcniokit (scheduler, IB builders, mock transport).

#include "vcniokit.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  int calls;
  uint32_t nextCtxId;
  VcnContextCreateInfo lastCreate;
  uint32_t lastRemovedId;
  bool closed;
} MockIOKit;

static int mock_call(void* ctx, bool isShared, uint32_t selector,
                     const void* inBuf, size_t inSize, void* outBuf,
                     size_t* outSize) {
  MockIOKit* m = (MockIOKit*)ctx;
  m->calls++;
  if (isShared && selector == 0x110u) {
    assert(inSize == sizeof(VcnContextCreateInfo));
    memcpy(&m->lastCreate, inBuf, sizeof(m->lastCreate));
    VcnContextReturnInfo* ret = (VcnContextReturnInfo*)outBuf;
    assert(ret && outSize && *outSize >= sizeof(*ret));
    memset(ret, 0, sizeof(*ret));
    ret->contextId = ++m->nextCtxId;
    ret->assignedInstance = m->lastCreate.vcnInstance;
    *outSize = sizeof(*ret);
    return 0;
  }
  if (isShared && selector == 0x111u) {
    assert(inSize == sizeof(uint32_t));
    memcpy(&m->lastRemovedId, inBuf, sizeof(uint32_t));
    return 0;
  }
  if (!isShared && selector == 0x105u) {
    VcnHardwareInfo* hw = (VcnHardwareInfo*)outBuf;
    assert(hw && outSize && *outSize >= sizeof(*hw));
    hw->pciDeviceId = 0x73BFu;
    hw->vcnIpVersion = 3u;
    hw->numInstances = 2u;
    hw->unifiedQueue = 1u;
    *outSize = sizeof(*hw);
    return 0;
  }
  return -1;
}

static void mock_close(void* ctx) {
  ((MockIOKit*)ctx)->closed = true;
}

static void test_scheduler_av1_vcn0_invariant(void) {
  VcnDeviceCaps caps;
  assert(vcn_device_caps_for_pci(0x73BFu, &caps));  // Navi 21 dual-instance
  assert(caps.numInstances == 2u);
  assert((caps.vcn0CodecMask & VCN_CODEC_AV1_DEC) != 0);
  assert((caps.vcn1CodecMask & VCN_CODEC_AV1_DEC) == 0);

  // Even if caller mistakenly sets AV1 on vcn1CodecMask, vcn_sched_init strips it.
  caps.vcn1CodecMask |= VCN_CODEC_AV1_DEC | VCN_CODEC_LEGACY_DEC;
  VcnScheduler sched;
  vcn_sched_init(&sched, &caps);
  assert((sched.caps.vcn1CodecMask & VCN_CODEC_AV1_DEC) == 0);
  assert((sched.caps.vcn1CodecMask & VCN_CODEC_LEGACY_DEC) == 0);

  // Load VCN0 heavily; AV1 must STILL schedule strictly on VCN0.
  VcnLease l1, l2, l3, lAv1, lLlq;
  assert(vcn_sched_acquire(&sched, VCN_CODEC_AV1_DEC, 3840, 2160, false, &l1));
  assert(l1.instance == 0u);
  assert(vcn_sched_acquire(&sched, VCN_CODEC_AV1_DEC, 1920, 1080, false, &lAv1));
  assert(lAv1.instance == 0u);

  // VP9 / HEVC / H264 encode load-balance onto idle VCN1.
  assert(vcn_sched_acquire(&sched, VCN_CODEC_VP9_DEC, 3840, 2160, false, &l2));
  assert(l2.instance == 1u);
  assert(vcn_sched_acquire(&sched, VCN_CODEC_HEVC10_ENC, 5120, 2880, false, &l3));
  assert(l3.instance == 1u);
  assert(l3.channel == VCN_CHAN_UNIFIED);

  // Low-latency H.264 encode gets LLQ channel.
  assert(vcn_sched_acquire(&sched, VCN_CODEC_H264_ENC, 1920, 1080, true, &lLlq));
  assert(lLlq.channel == VCN_CHAN_ENC_LLQ);

  // Sleep/wake invalidates existing leases.
  assert(!vcn_sched_lease_stale(&sched, &l3));
  vcn_sched_notify_wake(&sched);
  assert(vcn_sched_lease_stale(&sched, &l3));

  vcn_sched_release(&sched, &l1);
  vcn_sched_release(&sched, &lAv1);
  vcn_sched_release(&sched, &l2);
  vcn_sched_release(&sched, &l3);
  vcn_sched_release(&sched, &lLlq);
  assert(sched.activeJobs[0] == 0u && sched.activeJobs[1] == 0u);

  // Navi 10 (VCN 2.0): rejects AV1 and >4K encode.
  VcnDeviceCaps n10;
  assert(vcn_device_caps_for_pci(0x731Fu, &n10));
  vcn_sched_init(&sched, &n10);
  assert(!vcn_sched_acquire(&sched, VCN_CODEC_AV1_DEC, 1920, 1080, false, &l1));
  assert(!vcn_sched_acquire(&sched, VCN_CODEC_HEVC_ENC, 5120, 2880, false, &l1));
  assert(vcn_sched_acquire(&sched, VCN_CODEC_HEVC_ENC, 4096, 2160, false, &l1));
  assert(l1.instance == 0u && l1.channel == VCN_CHAN_ENC);
}

static void test_ib_builders_and_checksum(void) {
  uint32_t storage[64];
  VcnIbWriter w;
  vcn_ib_init(&w, storage, 64);

  // Unified-queue encode create IB.
  assert(vcn_enc_build_create_ib(&w, 0xABCD0001u, 0x0000001020000000ULL, true));
  assert(!w.overflow);
  assert((w.lenDw % 16u) == 0u);
  assert(storage[0] == 0x10u);
  assert(storage[1] == VCN_IB_TYPE_SIGNATURE);
  uint32_t packDw = storage[3];
  assert(packDw == w.lenDw - 4u);
  assert(storage[2] == vcn_uq_compute_checksum(&storage[4], packDw));
  assert(storage[4] == 0x10u);
  assert(storage[5] == VCN_IB_TYPE_ENGINE_INFO);
  assert(storage[6] == VCN_ENGINE_TYPE_ENCODE);
  assert(storage[7] == w.lenDw * 4u);
  // Session info packet right after 8-dword unified header.
  assert(storage[8] == 0x18u);
  assert(storage[9] == VCN_ENC_IB_PARAM_SESSION_INFO);
  assert(storage[10] == 0xABCD0001u);
  assert(storage[11] == 0x00000010u);
  assert(storage[12] == 0x20000000u);
  // Task info total bytes = (6 + 5 + 2) * 4 = 52 bytes.
  assert(storage[14] == 0x14u);
  assert(storage[15] == VCN_ENC_IB_PARAM_TASK_INFO);
  assert(storage[16] == 52u);
  assert(storage[19] == 0x08u);
  assert(storage[20] == VCN_ENC_IB_OP_INITIALIZE);

  // Legacy ring commands.
  vcn_ib_init(&w, storage, 64);
  assert(vcn_ring_emit_ib(&w, 0u, 0x123456789ABCDEF0ULL, 32u));
  assert(vcn_ring_emit_fence(&w, 0x0000000100002000ULL, 42u, true));
  assert(vcn_ring_emit_end(&w));
  assert(w.lenDw == 5u + 5u + 1u);
  assert(storage[0] == VCN_ENC_CMD_IB);
  assert(storage[2] == 0x9ABCDEF0u);
  assert(storage[3] == 0x12345678u);
  assert(storage[5] == VCN_ENC_CMD_FENCE);
  assert(storage[9] == VCN_ENC_CMD_TRAP);
  assert(storage[10] == VCN_ENC_CMD_END);

  // Overflow detection.
  uint32_t tiny[4];
  vcn_ib_init(&w, tiny, 4);
  assert(!vcn_enc_build_create_ib(&w, 1u, 0x1000ULL, true));
  assert(w.overflow);
}

static void test_mock_transport_and_guard(void) {
  unsetenv(VCNIOKIT_ALLOW_GPU_ENV);
  vcniokit_gpu_armed = 0;

  MockIOKit m;
  memset(&m, 0, sizeof(m));
  VcnIOKitTransport t;
  memset(&t, 0, sizeof(t));
  t.call = mock_call;
  t.close = mock_close;
  t.ctx = &m;
  t.pciDeviceId = 0x73BFu;
  snprintf(t.acceleratorName, sizeof(t.acceleratorName),
           "AMDRadeonX6000_AMDGraphicsAccelerator");
  t.selectors = vcniokit_default_selectors();
  t.selectors.videoGetHwInfo = 0x105u;
  t.selectors.sharedCreateVcnCtx = 0x110u;
  t.selectors.sharedRemoveVcnCtx = 0x111u;

  VcnIOKitClient* c = NULL;
  assert(vcniokit_open_with_transport(&t, &c) == VCNIOKIT_OK);

  VcnHardwareInfo hw;
  assert(vcniokit_get_hw_info(c, &hw) == VCNIOKIT_OK);
  assert(hw.pciDeviceId == 0x73BFu && hw.numInstances == 2u);

  // Context creation refused until armed.
  VcnIOKitContext ctx;
  assert(vcniokit_create_context(c, VCN_CODEC_HEVC10_ENC, 5120, 2880, false,
                                 132297u, &ctx) == VCNIOKIT_ERR_NOT_ARMED);

  vcniokit_gpu_armed = 1;
  assert(vcniokit_create_context(c, VCN_CODEC_HEVC10_ENC, 5120, 2880, false,
                                 132297u, &ctx) == VCNIOKIT_OK);
  assert(ctx.contextId == 1u);
  assert(m.lastCreate.vclkFloor == 132297u);
  assert(m.lastCreate.minMclk == 40000u);
  assert(m.lastCreate.vcnInstance == 0u);

  assert(vcniokit_remove_context(c, &ctx) == VCNIOKIT_OK);
  assert(m.lastRemovedId == 1u);
  assert(vcniokit_scheduler(c)->activeJobs[0] == 0u);

  vcniokit_close(c);
  assert(m.closed);
  vcniokit_gpu_armed = 0;
}

int main(void) {
  test_scheduler_av1_vcn0_invariant();
  test_ib_builders_and_checksum();
  test_mock_transport_and_guard();
  printf("PASS vcniokit_test\n");
  return 0;
}
