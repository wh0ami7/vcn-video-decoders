// Cleanroom per-engine VCN hang watchdog & clean-destroy recovery state machine.
//
// Tracks submission latency, consecutive command timeouts, and clean-destroy
// recoveries across VCN0/VCN1 instances without requiring kernel patches.

#ifndef VCNIOKIT_VCN_WATCHDOG_H_
#define VCNIOKIT_VCN_WATCHDOG_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  VCN_WATCHDOG_MAX_INSTANCES = 2,
  VCN_WATCHDOG_DEFAULT_QUARANTINE_THRESHOLD = 3,
};

typedef enum {
  VCN_ENGINE_HEALTHY = 0,
  VCN_ENGINE_DEGRADED = 1,
  VCN_ENGINE_QUARANTINED = 2,
} VcnEngineHealth;

typedef struct {
  uint64_t totalSubmits;
  uint64_t totalCompletions;
  uint64_t totalTimeouts;
  uint64_t destroyRecoveries;
  uint32_t consecutiveTimeouts;
  VcnEngineHealth health;
} VcnInstanceTelemetry;

typedef struct {
  uint32_t quarantineThreshold;
  VcnInstanceTelemetry inst[VCN_WATCHDOG_MAX_INSTANCES];
} VcnWatchdog;

typedef int (*VcnWatchdogDestroyFn)(void* ctx, uint32_t instance,
                                    uint32_t sessionHandle);

static inline void vcn_watchdog_init(VcnWatchdog* wd,
                                     uint32_t quarantineThreshold) {
  if (!wd) return;
  memset(wd, 0, sizeof(*wd));
  wd->quarantineThreshold =
      quarantineThreshold ? quarantineThreshold
                          : VCN_WATCHDOG_DEFAULT_QUARANTINE_THRESHOLD;
}

static inline void vcn_watchdog_record_submit(VcnWatchdog* wd,
                                              uint32_t instance) {
  if (!wd || instance >= VCN_WATCHDOG_MAX_INSTANCES) return;
  wd->inst[instance].totalSubmits++;
}

static inline void vcn_watchdog_record_complete(VcnWatchdog* wd,
                                                uint32_t instance) {
  if (!wd || instance >= VCN_WATCHDOG_MAX_INSTANCES) return;
  VcnInstanceTelemetry* t = &wd->inst[instance];
  t->totalCompletions++;
  t->consecutiveTimeouts = 0u;
  if (t->health == VCN_ENGINE_DEGRADED) {
    t->health = VCN_ENGINE_HEALTHY;
  }
}

static inline int vcn_watchdog_handle_timeout(
    VcnWatchdog* wd, uint32_t instance, uint32_t sessionHandle,
    VcnWatchdogDestroyFn destroyFn, void* ctx) {
  if (!wd || instance >= VCN_WATCHDOG_MAX_INSTANCES) return -1;
  VcnInstanceTelemetry* t = &wd->inst[instance];
  t->totalTimeouts++;
  t->consecutiveTimeouts++;
  int rc = 0;
  if (destroyFn) {
    rc = destroyFn(ctx, instance, sessionHandle);
    if (rc == 0) t->destroyRecoveries++;
  }
  if (t->consecutiveTimeouts >= wd->quarantineThreshold) {
    t->health = VCN_ENGINE_QUARANTINED;
  } else {
    t->health = VCN_ENGINE_DEGRADED;
  }
  return rc;
}

static inline void vcn_watchdog_on_wake_reset(VcnWatchdog* wd) {
  if (!wd) return;
  for (uint32_t i = 0; i < VCN_WATCHDOG_MAX_INSTANCES; i++) {
    wd->inst[i].consecutiveTimeouts = 0u;
    wd->inst[i].health = VCN_ENGINE_HEALTHY;
  }
}

static inline bool vcn_watchdog_instance_usable(const VcnWatchdog* wd,
                                                uint32_t instance) {
  if (!wd || instance >= VCN_WATCHDOG_MAX_INSTANCES) return false;
  return wd->inst[instance].health != VCN_ENGINE_QUARANTINED;
}

#ifdef __cplusplus
}
#endif

#endif  // VCNIOKIT_VCN_WATCHDOG_H_
