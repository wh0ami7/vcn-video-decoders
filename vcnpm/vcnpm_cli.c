// CLI for cleanroom userspace AMD VCN PowerPlay clock floor management.
//
// Safe read-only subcommands:
//   vcnpm probe     Discover AMD accelerator, PCI device-id, validated floor
//   vcnpm dryrun    Build and dump the CWDDE PowerPlay request packets (no GPU)
//
// Live GPU subcommands (require VCNPM_ALLOW_GPU=yes-i-know-it-can-hang):
//   vcnpm hold [--floor N] [--client 28|33] [--seconds N] [--max-temp C]
//              [--force-chip]
//   vcnpm release [--client 28|33]   Releases a floor a dead `hold` left

#include "vcnpm.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
  (void)sig;
  g_stop = 1;
}

static void usage(void) {
  fprintf(stderr,
          "usage:\n"
          "  vcnpm probe\n"
          "  vcnpm dryrun [--floor N] [--client 28|33]\n"
          "  vcnpm hold [--floor N] [--client 28|33] [--seconds N] [--max-temp "
          "C] [--force-chip]\n"
          "  vcnpm release [--client 28|33]\n"
          "\n"
          "Live 'hold' requires %s=%s\n",
          VCNPM_ALLOW_GPU_ENV, VCNPM_ALLOW_GPU_VAL);
}

static int cmd_probe(void) {
  char err[256] = {0};
  VcnPmSession* s = NULL;
  VcnPmStatus st = vcnpm_open_iokit(&s, err, sizeof(err));
  if (st != VCNPM_OK) {
    fprintf(stderr, "probe failed: %s (%s)\n", vcnpm_status_string(st), err);
    return 1;
  }
  uint32_t devId = vcnpm_device_id(s);
  VcnPmChipLevels levels;
  // The fixed per-chip table: no PowerPlay escape returns the VCN DPM levels.
  bool known = vcnpm_chip_levels_for_device(devId, &levels);
  uint32_t defFloor = vcnpm_default_floor_for_device(devId);
  uint32_t autoFloor = known ? vcnpm_compute_safe_floor(&levels) : 0u;
  bool accessible = false;
  VcnPmStatus ast = vcnpm_check_gpu_accessible(s, &accessible);
  int32_t tempMilliC = 0;
  VcnPmStatus tst = vcnpm_query_temperature(s, 0u, &tempMilliC);

  printf("accelerator: %s\n", vcnpm_accelerator_name(s));
  printf("pci-device:  0x%04x (%s)\n", devId, known ? levels.family : "unknown");
  if (known) {
    printf(
        "clock-range: VCLK %u..%u MHz, DCLK %u..%u MHz (source=table, "
        "validated-default=%s)\n",
        levels.vclkMinMHz, levels.vclkTopMHz, levels.dclkMinMHz,
        levels.dclkTopMHz, levels.validatedDefault ? "yes" : "no");
  }
  printf("default-floor: %u (VCLK %u MHz, DCLK %u MHz); auto-safe-floor: %u\n",
         defFloor, vcnpm_floor_vclk_mhz(defFloor), vcnpm_floor_dclk_mhz(defFloor),
         autoFloor);
  printf("gpu-accessible: %s (status=%s)\n", accessible ? "yes" : "no",
         vcnpm_status_string(ast));
  if (tst == VCNPM_OK) {
    printf("gpu-temp: %.1f C\n", tempMilliC / 1000.0);
  } else {
    printf("gpu-temp: unavailable (status=%s)\n", vcnpm_status_string(tst));
  }
  vcnpm_close(s);
  return 0;
}

static int cmd_dryrun(uint32_t floor, uint32_t client) {
  VcnPmFloorRequest req;
  memset(&req, 0, sizeof(req));
  req.clientType = client;
  req.contextId = 1u;
  req.contextHandle = 0x56434E5000000001ULL;
  req.vclkFloor = floor ? floor : VCNPM_DEFAULT_FLOOR;
  req.minMclk = VCNPM_DEFAULT_MIN_MCLK;
  req.pmFlags = 1u;

  VcnPmRequestIn pmIn;
  VcnPmStatus st = vcnpm_build_pm_request(&req, &pmIn);
  if (st != VCNPM_OK) {
    fprintf(stderr, "dryrun failed: %s\n", vcnpm_status_string(st));
    return 1;
  }
  VcnPmActivateIn actIn;
  vcnpm_build_activate_req(pmIn.clientType, req.contextId, pmIn.contextHandle,
                           true, 0u, &actIn);
  printf("selector:   %u (0x%x)\n", VCNPM_SEL_SEND_PM_COMMAND,
         VCNPM_SEL_SEND_PM_COMMAND);
  printf("PMRequest:  size=%zu code=0x%08x payload=%u tag=0x%x client=%u "
         "minMclk=%u vclkFloor=%u (%u MHz / DCLK %u MHz)\n",
         sizeof(pmIn), pmIn.hdr.code, pmIn.payloadSize, pmIn.tag,
         pmIn.clientType, pmIn.minMclk, pmIn.vclkFloor,
         vcnpm_floor_vclk_mhz(pmIn.vclkFloor),
         vcnpm_floor_dclk_mhz(pmIn.vclkFloor));
  printf("Activate:   size=%zu code=0x%08x payload=%u client=%u ctxId=%u "
         "handle=0x%08x%08x activate=%u\n",
         sizeof(actIn), actIn.hdr.code, actIn.payloadSize, actIn.clientType,
         actIn.contextId, actIn.contextHigh, actIn.contextLow, actIn.activate);
  return 0;
}

static VcnPmStatus open_iokit(void* ctx, VcnPmSession** out) {
  (void)ctx;
  char err[256] = {0};
  return vcnpm_open_iokit(out, err, sizeof(err));
}

static int cmd_release(uint32_t client) {
  if (!vcnpm_is_gpu_armed()) {
    fprintf(stderr, "refused: %s\n", vcnpm_status_string(VCNPM_ERR_NOT_ARMED));
    return 2;
  }
  char err[256] = {0};
  VcnPmSession* s = NULL;
  VcnPmStatus st = vcnpm_open_iokit(&s, err, sizeof(err));
  if (st != VCNPM_OK) {
    fprintf(stderr, "open failed: %s (%s)\n", vcnpm_status_string(st), err);
    return 1;
  }
  st = vcnpm_release_handle(s, client, 1u, VCNPM_HOLD_HANDLE);
  printf("hold floor released (status=%s)\n", vcnpm_status_string(st));
  vcnpm_close(s);
  return st == VCNPM_OK ? 0 : 1;
}

static int cmd_hold(uint32_t floor, uint32_t client, int seconds,
                    int maxTempC, bool forceChip) {
  if (!vcnpm_is_gpu_armed()) {
    fprintf(stderr, "refused: %s\n", vcnpm_status_string(VCNPM_ERR_NOT_ARMED));
    return 2;
  }
  // Before anything is asked of the GPU: a process that releases the floor
  // if this one dies holding it.
  int notifyFd = -1;
  int watcher =
      vcnpm_start_release_watcher(client, open_iokit, NULL, &notifyFd);
  if (watcher < 0) {
    fprintf(stderr, "refused: cannot start the release watcher\n");
    return 1;
  }
  char err[256] = {0};
  VcnPmSession* s = NULL;
  VcnPmStatus st = vcnpm_open_iokit(&s, err, sizeof(err));
  if (st != VCNPM_OK) {
    fprintf(stderr, "open failed: %s (%s)\n", vcnpm_status_string(st), err);
    vcnpm_watcher_done(watcher, notifyFd);
    return 1;
  }
  int rc = 1;
  uint32_t effFloor = floor ? floor : vcnpm_default_floor_for_device(vcnpm_device_id(s));
  if (!effFloor) {
    fprintf(stderr,
            "no validated default floor for PCI device 0x%04x; pass --floor\n",
            vcnpm_device_id(s));
    goto out;
  }
  // The thermal guard needs a real temperature: without one, no floor.
  if (maxTempC > 0) {
    int32_t t0 = 0;
    st = vcnpm_query_temperature(s, 0u, &t0);
    if (st != VCNPM_OK) {
      fprintf(stderr,
              "refused: the GPU temperature cannot be read (%s); "
              "--max-temp 0 holds without the thermal guard\n",
              vcnpm_status_string(st));
      goto out;
    }
    if (t0 >= maxTempC * 1000) {
      fprintf(stderr, "refused: GPU at %.1f C, at or over --max-temp %d\n",
              t0 / 1000.0, maxTempC);
      goto out;
    }
  }
  // A floor a dead holder left under the same handle goes first.
  vcnpm_release_handle(s, client, 1u, VCNPM_HOLD_HANDLE);

  VcnPmFloorRequest req;
  memset(&req, 0, sizeof(req));
  req.clientType = client;
  req.contextId = 1u;
  req.contextHandle = VCNPM_HOLD_HANDLE;
  req.vclkFloor = effFloor;
  req.minMclk = VCNPM_DEFAULT_MIN_MCLK;
  req.pmFlags = 1u;
  req.allowUnvalidatedChip = forceChip;

  VcnPmRequestOut pmOut;
  memset(&pmOut, 0, sizeof(pmOut));
  st = vcnpm_acquire_floor(s, &req, &pmOut);
  if (st != VCNPM_OK) {
    fprintf(stderr, "acquire failed: %s (pp-result=%u)\n",
            vcnpm_status_string(st), pmOut.result);
    goto out;
  }

  signal(SIGINT, on_signal);
  signal(SIGTERM, on_signal);
  signal(SIGHUP, on_signal);
  printf("floor active on %s (0x%04x): floor=%u (VCLK %u MHz, DCLK %u MHz), "
         "client=%u\n",
         vcnpm_accelerator_name(s), vcnpm_device_id(s), effFloor,
         vcnpm_floor_vclk_mhz(effFloor), vcnpm_floor_dclk_mhz(effFloor),
         client);
  fflush(stdout);

  VcnPmThermalGuard guard;
  vcnpm_thermal_guard_init(&guard, maxTempC > 0 ? maxTempC * 1000 : 0,
                           maxTempC > 10 ? (maxTempC - 10) * 1000 : 0, &req);
  int elapsed = 0;
  rc = 0;
  while (!g_stop && (seconds <= 0 || elapsed < seconds)) {
    sleep(1);
    elapsed++;
    if (maxTempC > 0) {
      int32_t tMilliC = 0;
      bool wasThrottled = guard.throttled;
      st = vcnpm_thermal_guard_step(&guard, s, &tMilliC);
      if (st != VCNPM_OK) {
        // The guard released the floor; holding on blind is not an option.
        fprintf(stderr, "thermal-guard: %s, floor released\n",
                vcnpm_status_string(st));
        rc = 1;
        break;
      }
      if (guard.throttled != wasThrottled) {
        printf("thermal-guard: %s at %.1f C\n",
               guard.throttled ? "RELEASED floor (over temp)"
                               : "RE-ACQUIRED floor (cooled)",
               tMilliC / 1000.0);
        fflush(stdout);
      }
    }
  }

  st = vcnpm_release_floor(s);
  printf("floor released (status=%s)\n", vcnpm_status_string(st));
  if (st != VCNPM_OK) rc = 1;
out:
  vcnpm_close(s);
  vcnpm_watcher_done(watcher, notifyFd);
  return rc;
}

int main(int argc, char** argv) {
  if (argc < 2) {
    usage();
    return 2;
  }
  const char* cmd = argv[1];
  uint32_t floor = 0;
  uint32_t client = VCNPM_CLIENT_VCN0;
  int seconds = 0;
  int maxTempC = 95;
  bool forceChip = false;

  for (int i = 2; i < argc; i++) {
    if (strcmp(argv[i], "--floor") == 0 && i + 1 < argc) {
      floor = (uint32_t)strtoul(argv[++i], NULL, 0);
    } else if (strcmp(argv[i], "--client") == 0 && i + 1 < argc) {
      client = (uint32_t)strtoul(argv[++i], NULL, 0);
    } else if (strcmp(argv[i], "--seconds") == 0 && i + 1 < argc) {
      seconds = (int)strtol(argv[++i], NULL, 10);
    } else if (strcmp(argv[i], "--max-temp") == 0 && i + 1 < argc) {
      maxTempC = (int)strtol(argv[++i], NULL, 10);
    } else if (strcmp(argv[i], "--force-chip") == 0) {
      forceChip = true;
    } else {
      usage();
      return 2;
    }
  }

  if (strcmp(cmd, "probe") == 0) return cmd_probe();
  if (strcmp(cmd, "dryrun") == 0) return cmd_dryrun(floor, client);
  if (strcmp(cmd, "hold") == 0)
    return cmd_hold(floor, client, seconds, maxTempC, forceChip);
  if (strcmp(cmd, "release") == 0) return cmd_release(client);
  usage();
  return 2;
}
