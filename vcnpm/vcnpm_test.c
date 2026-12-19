// Host unit tests for vcnpm (no GPU or IOKit touched).

#include "vcnpm.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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
    // The request AtiPowerPlayServices::getTemperature sends: code 0x00C00010,
    // in {8, controller}, out {size 8 set by the caller, millidegrees at +4}.
    assert(hdr->code == 0x00C00010u);
    assert(inSize == 24 && hdr->size == 16);
    const VcnPmTempIn* in = (const VcnPmTempIn*)inBuf;
    assert(in->payloadSize == 8 && in->controller == 0);
    if (!m->supportTemp) return -1;
    assert(outBuf && outSize && *outSize == 8);
    VcnPmTempOut* out = (VcnPmTempOut*)outBuf;
    assert(out->size == 8);
    out->tempMilliC = m->tempMilliC;
    *outSize = 8;
    return 0;
  }
  return -2;
}

static MockPm g_watchMock;
static void mock_close(void* ctx) {
  MockPm* m = (MockPm*)ctx;
  m->closed = true;
  // The release watcher's session (in the watcher process) sent exactly one
  // deactivate, of the hold handle; an assert here kills the watcher, which
  // its exit status shows.
  if (m == &g_watchMock) {
    assert(m->actCount == 1);
    const VcnPmActivateIn* d = &m->capturedAct[0];
    assert(d->activate == 0 && d->clientType == VCNPM_CLIENT_VCN0);
    assert(((uint64_t)d->contextHigh << 32 | d->contextLow) ==
           VCNPM_HOLD_HANDLE);
  }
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
  // validated default floor, and Navi 22 has no clock levels at all.
  assert(vcnpm_default_floor_for_device(0x73F0) == 0);
  assert(vcnpm_default_floor_for_device(0x73DF) == 0);
  assert(vcnpm_default_floor_for_device(0x731F) == 0);
  VcnPmChipLevels none;
  assert(!vcnpm_chip_levels_for_device(0x73DF, &none));
  assert(!vcnpm_chip_levels_for_device(0x73C3, &none));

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

static void test_temperature_and_thermal_guard(void) {
  MockPm m;
  memset(&m, 0, sizeof(m));
  m.accessible = true;
  m.supportTemp = true;
  m.tempMilliC = 72000;

  VcnPmSession* s = make_session(&m, 0x73BF);  // Navi 21
  int32_t milli = 0;
  assert(vcnpm_query_temperature(s, 0u, &milli) == VCNPM_OK);
  assert(milli == 72000);
  // Out of range or not answered: no temperature.
  m.tempMilliC = 200000;
  assert(vcnpm_query_temperature(s, 0u, &milli) == VCNPM_ERR_REJECTED);
  m.supportTemp = false;
  assert(vcnpm_query_temperature(s, 0u, &milli) == VCNPM_ERR_IOKIT);
  m.supportTemp = true;
  m.tempMilliC = 72000;

  VcnPmChipLevels levels;
  assert(vcnpm_chip_levels_for_device(0x73BF, &levels));
  uint32_t safeFloor = vcnpm_compute_safe_floor(&levels);
  assert(safeFloor != 0);
  assert(vcnpm_floor_fits_chip(safeFloor, &levels));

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

// The watcher's own session; mock_close checks what it sent.
static VcnPmStatus open_watch_mock(void* ctx, VcnPmSession** out) {
  (void)ctx;
  memset(&g_watchMock, 0, sizeof(g_watchMock));
  *out = make_session(&g_watchMock, 0x73BF);
  return VCNPM_OK;
}

static void test_hold_handle_and_watcher(void) {
  MockPm m;
  memset(&m, 0, sizeof(m));
  m.accessible = true;
  vcnpm_gpu_armed = 1;
  VcnPmSession* s = make_session(&m, 0x73BF);
  VcnPmFloorRequest req;
  memset(&req, 0, sizeof(req));
  req.clientType = VCNPM_CLIENT_VCN0;
  req.contextId = 1u;
  req.contextHandle = VCNPM_HOLD_HANDLE;
  req.vclkFloor = VCNPM_DEFAULT_FLOOR;
  assert(vcnpm_acquire_floor(s, &req, NULL) == VCNPM_OK);
  assert(m.capturedPm.contextHandle == VCNPM_HOLD_HANDLE);
  // Released by handle, as another process would: the deactivate names the
  // same client and handle, and the session knows its floor is gone.
  int before = m.actCount;
  assert(vcnpm_release_handle(s, VCNPM_CLIENT_VCN0, 1u, VCNPM_HOLD_HANDLE) ==
         VCNPM_OK);
  assert(m.actCount == before + 1);
  const VcnPmActivateIn* d = &m.capturedAct[m.actCount - 1];
  assert(d->activate == 0 && d->clientType == VCNPM_CLIENT_VCN0 &&
         d->contextId == 1u);
  assert(((uint64_t)d->contextHigh << 32 | d->contextLow) == VCNPM_HOLD_HANDLE);
  assert(!vcnpm_is_floor_active(s));
  assert(vcnpm_release_handle(s, VCNPM_CLIENT_VCN0, 1u, 0) ==
         VCNPM_ERR_INVALID_ARG);
  vcnpm_close(s);
  vcnpm_gpu_armed = 0;

  // The holder says it released: the watcher sends nothing.
  int fd = -1;
  int pid = vcnpm_start_release_watcher(VCNPM_CLIENT_VCN0, open_watch_mock,
                                        NULL, &fd);
  assert(pid > 0 && fd >= 0);
  assert(vcnpm_watcher_done(pid, fd) == 0);
  // The holder dies (its end of the pipe closes with no word): the watcher
  // opens its own session and releases the hold handle.
  pid = vcnpm_start_release_watcher(VCNPM_CLIENT_VCN0, open_watch_mock, NULL,
                                    &fd);
  assert(pid > 0 && fd >= 0);
  close(fd);
  assert(vcnpm_watcher_done(pid, -1) == 1);
}

int main(void) {
  test_chip_tables();
  test_guard_and_acquire_release();
  test_error_paths();
  test_temperature_and_thermal_guard();
  test_hold_handle_and_watcher();
  printf("PASS vcnpm_test\n");
  return 0;
}
