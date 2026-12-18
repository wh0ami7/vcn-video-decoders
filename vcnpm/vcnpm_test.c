// Host unit tests for vcnpm (no GPU or IOKit touched).

#include "vcnpm.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  int callCount;
  uint32_t lastSelectors[8];
  uint32_t lastEscapes[8];
  VcnPmRequestIn capturedPm;
  VcnPmActivateIn capturedAct[4];
  int actCount;
  bool accessible;
  int failOnCall;       // 1-based call index to fail with -1, 0 = none
  uint32_t ppResult;    // result field in VcnPmRequestOut
  bool supportTemp;
  int32_t tempMilliC;
  bool supportDpmTable;
  VcnPmDpmTableOut dpmTable;
  bool closed;
} MockPm;

static int mock_call(void* ctx, uint32_t selector, const void* inBuf,
                     size_t inSize, void* outBuf, size_t* outSize) {
  MockPm* m = (MockPm*)ctx;
  int idx = m->callCount++;
  assert(selector == VCNPM_SEL_SEND_PM_COMMAND);
  assert(inBuf != NULL && inSize >= sizeof(VcnPmHeader));
  const VcnPmHeader* hdr = (const VcnPmHeader*)inBuf;
  assert(hdr->size == sizeof(VcnPmHeader));
  if (idx < 8) {
    m->lastSelectors[idx] = selector;
    m->lastEscapes[idx] = hdr->code;
  }
  if (m->failOnCall && m->callCount == m->failOnCall) return -1;

  if (hdr->code == VCNPM_ESC_IS_GPU_ACCESSIBLE) {
    assert(inSize == sizeof(VcnPmHeader));
    assert(outBuf && outSize && *outSize >= sizeof(VcnPmAccessOut));
    VcnPmAccessOut* out = (VcnPmAccessOut*)outBuf;
    out->size = sizeof(VcnPmAccessOut);
    out->accessible = m->accessible ? 1u : 0u;
    out->reserved = 0;
    *outSize = sizeof(VcnPmAccessOut);
    return 0;
  }
  if (hdr->code == VCNPM_ESC_PM_REQUEST) {
    assert(inSize == sizeof(VcnPmRequestIn));
    memcpy(&m->capturedPm, inBuf, sizeof(m->capturedPm));
    assert(outBuf && outSize && *outSize >= sizeof(VcnPmRequestOut));
    VcnPmRequestOut* out = (VcnPmRequestOut*)outBuf;
    memset(out, 0, sizeof(*out));
    out->size = sizeof(VcnPmRequestOut);
    out->valid = 1u;
    out->resultSize = 56u;
    out->result = m->ppResult;
    *outSize = sizeof(VcnPmRequestOut);
    return 0;
  }
  if (hdr->code == VCNPM_ESC_ACTIVATE_CLIENT) {
    assert(inSize == sizeof(VcnPmActivateIn));
    if (m->actCount < 4) {
      memcpy(&m->capturedAct[m->actCount++], inBuf, sizeof(VcnPmActivateIn));
    }
    if (outSize) *outSize = 0;
    return 0;
  }
  if (hdr->code == VCNPM_ESC_GET_TEMPERATURE) {
    assert(inSize == sizeof(VcnPmTempIn));
    if (!m->supportTemp) return -1;
    assert(outBuf && outSize && *outSize >= sizeof(VcnPmTempOut));
    VcnPmTempOut* out = (VcnPmTempOut*)outBuf;
    out->size = sizeof(VcnPmTempOut);
    out->valid = 1u;
    out->tempMilliC = m->tempMilliC;
    out->reserved = 0u;
    *outSize = sizeof(VcnPmTempOut);
    return 0;
  }
  if (hdr->code == VCNPM_ESC_GET_DPM_TABLE) {
    assert(inSize == sizeof(VcnPmDpmTableIn));
    if (!m->supportDpmTable) return -1;
    assert(outBuf && outSize && *outSize >= sizeof(VcnPmDpmTableOut));
    memcpy(outBuf, &m->dpmTable, sizeof(VcnPmDpmTableOut));
    *outSize = sizeof(VcnPmDpmTableOut);
    return 0;
  }
  return -2;
}

static void mock_close(void* ctx) {
  MockPm* m = (MockPm*)ctx;
  m->closed = true;
}

static VcnPmSession* make_session(MockPm* m, uint32_t devId) {
  VcnPmTransport t;
  memset(&t, 0, sizeof(t));
  t.call = mock_call;
  t.close = mock_close;
  t.ctx = m;
  t.pciDeviceId = devId;
  snprintf(t.acceleratorName, sizeof(t.acceleratorName),
           "AMDRadeonX6000_AMDGraphicsAccelerator");
  VcnPmSession* s = NULL;
  assert(vcnpm_open_with_transport(&t, &s) == VCNPM_OK);
  assert(s != NULL);
  return s;
}

static void test_chip_tables(void) {
  assert(vcnpm_default_floor_for_device(0x73BF) == VCNPM_DEFAULT_FLOOR);
  assert(vcnpm_default_floor_for_device(0x73A5) == VCNPM_DEFAULT_FLOOR);
  assert(vcnpm_default_floor_for_device(0x73FF) == VCNPM_DEFAULT_FLOOR);
  assert(vcnpm_default_floor_for_device(0x73EF) == VCNPM_DEFAULT_FLOOR);
  // Navi 33 (0x73F0) and Navi 22 (0x73DF) and Navi 10 (0x731F) have no
  // validated default floor.
  assert(vcnpm_default_floor_for_device(0x73F0) == 0);
  assert(vcnpm_default_floor_for_device(0x73DF) == 0);
  assert(vcnpm_default_floor_for_device(0x731F) == 0);

  VcnPmChipLevels n10;
  assert(vcnpm_chip_levels_for_device(0x731F, &n10));
  assert(!vcnpm_floor_fits_chip(VCNPM_DEFAULT_FLOOR, &n10));
  // 1200 MHz VCLK, 1000 MHz DCLK: 1*65536 + ... wait: 120000 -> 1200 MHz VCLK,
  // low 16 bits = 120000 & 0xFFFF = 54464 (too high); test realistic floor:
  // 1 * 65536 + 1000 = 66536 -> VCLK 665 MHz (>363, <=1267), DCLK 1000 MHz
  // (>317, <=1086).
  assert(vcnpm_floor_fits_chip(66536u, &n10));
}

static void test_guard_and_acquire_release(void) {
  unsetenv(VCNPM_ALLOW_GPU_ENV);
  vcnpm_gpu_armed = 0;

  MockPm m;
  memset(&m, 0, sizeof(m));
  m.accessible = true;
  VcnPmSession* s = make_session(&m, 0x73BF);

  VcnPmFloorRequest req;
  memset(&req, 0, sizeof(req));
  req.clientType = VCNPM_CLIENT_VCN0;
  req.contextId = 7u;
  req.contextHandle = 0x1122334455667788ULL;
  req.vclkFloor = VCNPM_DEFAULT_FLOOR;

  // Must refuse when not armed.
  assert(vcnpm_acquire_floor(s, &req, NULL) == VCNPM_ERR_NOT_ARMED);
  assert(m.callCount == 0);

  // Arm and verify full sequence: IsGPUAccessible -> PMRequest -> Activate(1).
  vcnpm_gpu_armed = 1;
  VcnPmRequestOut out;
  assert(vcnpm_acquire_floor(s, &req, &out) == VCNPM_OK);
  assert(vcnpm_is_floor_active(s));
  assert(m.callCount == 3);
  assert(m.lastEscapes[0] == VCNPM_ESC_IS_GPU_ACCESSIBLE);
  assert(m.lastEscapes[1] == VCNPM_ESC_PM_REQUEST);
  assert(m.lastEscapes[2] == VCNPM_ESC_ACTIVATE_CLIENT);
  assert(m.capturedPm.payloadSize == 112u);
  assert(m.capturedPm.tag == VCNPM_PM_REQ_TAG);
  assert(m.capturedPm.clientType == VCNPM_CLIENT_VCN0);
  assert(m.capturedPm.minMclk == VCNPM_DEFAULT_MIN_MCLK);
  assert(m.capturedPm.vclkFloor == VCNPM_DEFAULT_FLOOR);
  assert(m.capturedPm.contextHandle == 0x1122334455667788ULL);
  assert(m.actCount == 1);
  assert(m.capturedAct[0].activate == 1u);
  assert(m.capturedAct[0].contextId == 7u);
  assert(m.capturedAct[0].contextLow == 0x55667788u);
  assert(m.capturedAct[0].contextHigh == 0x11223344u);

  // Closing an active session automatically deactivates the PM client.
  vcnpm_close(s);
  assert(m.closed);
  assert(m.actCount == 2);
  assert(m.capturedAct[1].activate == 0u);
  assert(m.capturedAct[1].flags == 0u);
}

static void test_error_paths(void) {
  vcnpm_gpu_armed = 1;

  // 1. Floor out of range for Navi 10.
  MockPm m;
  memset(&m, 0, sizeof(m));
  m.accessible = true;
  VcnPmSession* s = make_session(&m, 0x731F);
  VcnPmFloorRequest req;
  memset(&req, 0, sizeof(req));
  req.vclkFloor = VCNPM_DEFAULT_FLOOR;
  assert(vcnpm_acquire_floor(s, &req, NULL) == VCNPM_ERR_FLOOR_OUT_OF_RANGE);
  assert(m.callCount == 0);
  vcnpm_close(s);

  // 2. GPU inaccessible.
  memset(&m, 0, sizeof(m));
  m.accessible = false;
  s = make_session(&m, 0x73BF);
  assert(vcnpm_acquire_floor(s, &req, NULL) == VCNPM_ERR_GPU_INACCESSIBLE);
  assert(m.callCount == 1);
  vcnpm_close(s);

  // 3. PowerPlay rejects request.
  memset(&m, 0, sizeof(m));
  m.accessible = true;
  m.ppResult = 5u;
  s = make_session(&m, 0x73BF);
  assert(vcnpm_acquire_floor(s, &req, NULL) == VCNPM_ERR_REJECTED);
  assert(!vcnpm_is_floor_active(s));
  assert(m.callCount == 2);
  vcnpm_close(s);

  // 4. Activate fails -> triggers rollback deactivate call.
  memset(&m, 0, sizeof(m));
  m.accessible = true;
  m.failOnCall = 3;  // fail Activate(1)
  s = make_session(&m, 0x73BF);
  assert(vcnpm_acquire_floor(s, &req, NULL) == VCNPM_ERR_IOKIT);
  assert(!vcnpm_is_floor_active(s));
  assert(m.callCount == 4);
  assert(m.lastEscapes[3] == VCNPM_ESC_ACTIVATE_CLIENT);
  assert(m.actCount == 1 && m.capturedAct[0].activate == 0u);
  vcnpm_close(s);

  vcnpm_gpu_armed = 0;
}

static void test_dpm_discovery_and_thermal_guard(void) {
  MockPm m;
  memset(&m, 0, sizeof(m));
  m.accessible = true;
  m.supportTemp = true;
  m.tempMilliC = 72000;
  m.supportDpmTable = true;
  m.dpmTable.size = sizeof(VcnPmDpmTableOut);
  m.dpmTable.valid = 1u;
  m.dpmTable.vclkMin10kHz = 50000u;
  m.dpmTable.vclkMax10kHz = 135000u;
  m.dpmTable.dclkMin10kHz = 40000u;
  m.dpmTable.dclkMax10kHz = 115000u;

  VcnPmSession* s = make_session(&m, 0x73DF);  // Navi 22
  VcnPmChipLevels levels;
  bool fromHw = false;
  assert(vcnpm_query_dpm_levels(s, &levels, &fromHw) == VCNPM_OK);
  assert(fromHw);
  assert(levels.vclkMinMHz == 500 && levels.vclkTopMHz == 1350);
  assert(levels.dclkMinMHz == 400 && levels.dclkTopMHz == 1150);

  uint32_t safeFloor = vcnpm_compute_safe_floor(&levels);
  assert(safeFloor != 0);
  assert(vcnpm_floor_fits_chip(safeFloor, &levels));

  // Fallback to static table when hardware escape is unsupported.
  m.supportDpmTable = false;
  assert(vcnpm_query_dpm_levels(s, &levels, &fromHw) == VCNPM_OK);
  assert(!fromHw);
  assert(levels.vclkTopMHz == 1350);

  // Hysteresis thermal guard: arm, acquire, trip at 96 C, stay throttled at
  // 88 C, re-acquire at 84 C.
  vcnpm_gpu_armed = 1;
  VcnPmFloorRequest req;
  memset(&req, 0, sizeof(req));
  req.clientType = VCNPM_CLIENT_VCN0;
  req.contextId = 3u;
  req.vclkFloor = safeFloor;
  assert(vcnpm_acquire_floor(s, &req, NULL) == VCNPM_OK);
  assert(vcnpm_is_floor_active(s));

  VcnPmThermalGuard g;
  vcnpm_thermal_guard_init(&g, 95000, 85000, &req);
  int32_t t = 0;
  assert(vcnpm_thermal_guard_step(&g, s, &t) == VCNPM_OK);
  assert(t == 72000 && !g.throttled && vcnpm_is_floor_active(s));

  m.tempMilliC = 96000;
  assert(vcnpm_thermal_guard_step(&g, s, &t) == VCNPM_OK);
  assert(g.throttled && g.tripCount == 1 && !vcnpm_is_floor_active(s));

  // Still inside hysteresis band -> stays released.
  m.tempMilliC = 88000;
  assert(vcnpm_thermal_guard_step(&g, s, &t) == VCNPM_OK);
  assert(g.throttled && !vcnpm_is_floor_active(s));

  // Cooled below resume threshold -> re-acquires floor.
  m.tempMilliC = 84000;
  assert(vcnpm_thermal_guard_step(&g, s, &t) == VCNPM_OK);
  assert(!g.throttled && vcnpm_is_floor_active(s));

  vcnpm_close(s);
  vcnpm_gpu_armed = 0;
}

int main(void) {
  test_chip_tables();
  test_guard_and_acquire_release();
  test_error_paths();
  test_dpm_discovery_and_thermal_guard();
  printf("PASS vcnpm_test\n");
  return 0;
}
