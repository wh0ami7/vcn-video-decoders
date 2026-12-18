// Cleanroom two-pass VBR statistics & rate-distortion budget allocator for
// AMD VCN hardware encoders, interoperable with VideoToolbox VTMultiPassStorage.
//
// Pass 1 records per-frame encoded byte counts, QP, and complexity scores into
// a versioned little-endian binary record (VcnEncPass1Record) that can be
// persisted via VTMultiPassStorageSetDataAtTimeStamp or kept in memory.
// Pass 2 reads all Pass-1 records and computes per-frame bitrate & QP targets
// using power-law complexity allocation (gamma = 0.6) clamped to VBV peak bounds.

#ifndef VCNENC_VCNENC_MULTIPASS_H_
#define VCNENC_VCNENC_MULTIPASS_H_

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VCNENC_MP_MAGIC 0x314E4356u  // 'VCN1'
#define VCNENC_MP_VERSION 1u

typedef enum {
  VCNENC_MP_OFF = 0,
  VCNENC_MP_PASS1 = 1,
  VCNENC_MP_PASS2 = 2,
} VcnEncMultiPassPhase;

typedef struct {
  uint32_t magic;
  uint32_t version;
  uint32_t frameNumber;
  uint32_t flags;         // bit 0 = isKeyFrame, bit 1 = sceneCut
  uint32_t encodedBytes;
  uint32_t avgQp;         // 0..51
  uint32_t complexity;    // normalized complexity (encodedBytes * qscale)
  uint32_t reserved;
  int64_t ptsValue;
  int32_t ptsTimescale;
  int32_t durTimescale;
  int64_t durValue;
  uint32_t checksum;
  uint32_t pad;
} VcnEncPass1Record;

_Static_assert(sizeof(VcnEncPass1Record) == 64, "VcnEncPass1Record must be 64B");

typedef struct {
  uint32_t targetBitrateBps;
  uint32_t peakBitrateBps;
  uint32_t qpMin;
  uint32_t qpMax;
  uint32_t qpInit;
  bool forceKeyFrame;
} VcnEncPass2Decision;

typedef struct {
  VcnEncPass1Record* records;
  size_t count;
  size_t capacity;
  double totalComplexityPow;
  double gamma;  // default 0.6
} VcnEncMultiPassPlan;

static inline uint32_t vcnenc_mp_checksum(const VcnEncPass1Record* r) {
  const uint32_t* w = (const uint32_t*)r;
  uint32_t h = 0x811C9DC5u;
  // Hash first 14 dwords (before checksum & pad).
  for (size_t i = 0; i < 14; i++) {
    h ^= w[i];
    h *= 0x01000193u;
  }
  return h;
}

static inline uint32_t vcnenc_mp_qscale_x16(uint32_t qp) {
  if (qp > 51u) qp = 51u;
  // Standard H.264/HEVC exponential QP-to-Qstep approximation: 2^((qp-12)/6).
  double q = pow(2.0, ((double)qp - 12.0) / 6.0) * 16.0;
  if (q < 1.0) q = 1.0;
  if (q > 65535.0) q = 65535.0;
  return (uint32_t)(q + 0.5);
}

static inline void vcnenc_mp_record_init(VcnEncPass1Record* r,
                                         uint32_t frameNumber, bool isKeyFrame,
                                         bool sceneCut, uint32_t encodedBytes,
                                         uint32_t avgQp, int64_t ptsVal,
                                         int32_t ptsScale, int64_t durVal,
                                         int32_t durScale) {
  memset(r, 0, sizeof(*r));
  r->magic = VCNENC_MP_MAGIC;
  r->version = VCNENC_MP_VERSION;
  r->frameNumber = frameNumber;
  r->flags = (isKeyFrame ? 1u : 0u) | (sceneCut ? 2u : 0u);
  r->encodedBytes = encodedBytes;
  r->avgQp = avgQp > 51u ? 51u : avgQp;
  uint64_t comp =
      (uint64_t)(encodedBytes ? encodedBytes : 1u) * vcnenc_mp_qscale_x16(r->avgQp);
  r->complexity = (comp > UINT32_MAX) ? UINT32_MAX : (uint32_t)comp;
  r->ptsValue = ptsVal;
  r->ptsTimescale = ptsScale;
  r->durValue = durVal;
  r->durTimescale = durScale;
  r->checksum = vcnenc_mp_checksum(r);
}

static inline bool vcnenc_mp_record_valid(const VcnEncPass1Record* r) {
  if (!r) return false;
  if (r->magic != VCNENC_MP_MAGIC || r->version != VCNENC_MP_VERSION)
    return false;
  return r->checksum == vcnenc_mp_checksum(r);
}

static inline void vcnenc_mp_plan_init(VcnEncMultiPassPlan* plan) {
  if (!plan) return;
  memset(plan, 0, sizeof(*plan));
  plan->gamma = 0.6;
}

static inline void vcnenc_mp_plan_free(VcnEncMultiPassPlan* plan) {
  if (!plan) return;
  free(plan->records);
  memset(plan, 0, sizeof(*plan));
}

static inline bool vcnenc_mp_plan_add(VcnEncMultiPassPlan* plan,
                                      const VcnEncPass1Record* rec) {
  if (!plan || !vcnenc_mp_record_valid(rec)) return false;
  if (plan->count == plan->capacity) {
    size_t nextCap = plan->capacity ? plan->capacity * 2u : 64u;
    VcnEncPass1Record* nr = (VcnEncPass1Record*)realloc(
        plan->records, nextCap * sizeof(VcnEncPass1Record));
    if (!nr) return false;
    plan->records = nr;
    plan->capacity = nextCap;
  }
  plan->records[plan->count++] = *rec;
  double c = rec->complexity ? (double)rec->complexity : 1.0;
  double g = (plan->gamma > 0.0 && plan->gamma <= 1.0) ? plan->gamma : 0.6;
  plan->totalComplexityPow += pow(c, g);
  return true;
}

static inline bool vcnenc_mp_plan_decide(const VcnEncMultiPassPlan* plan,
                                         size_t frameIdx,
                                         uint32_t avgBitrateBps,
                                         uint32_t peakBitrateBps,
                                         VcnEncPass2Decision* out) {
  if (!plan || !out || frameIdx >= plan->count || avgBitrateBps == 0 ||
      plan->totalComplexityPow <= 0.0) {
    return false;
  }
  const VcnEncPass1Record* rec = &plan->records[frameIdx];
  double g = (plan->gamma > 0.0 && plan->gamma <= 1.0) ? plan->gamma : 0.6;
  double c = rec->complexity ? (double)rec->complexity : 1.0;
  double meanPow = plan->totalComplexityPow / (double)plan->count;
  double scale = pow(c, g) / (meanPow > 0.0 ? meanPow : 1.0);
  if (scale < 0.25) scale = 0.25;
  if (scale > 2.5) scale = 2.5;

  double effPeak = peakBitrateBps ? (double)peakBitrateBps
                                  : (double)avgBitrateBps * 1.5;
  double target = (double)avgBitrateBps * scale;
  if (target > effPeak) target = effPeak;
  if (target < 100000.0) target = 100000.0;

  memset(out, 0, sizeof(*out));
  out->targetBitrateBps = (uint32_t)(target + 0.5);
  out->peakBitrateBps = (uint32_t)(effPeak + 0.5);
  // Higher complexity frames get wider QP headroom; simpler frames tighten max QP.
  out->qpMin = (scale >= 1.25) ? 14u : 18u;
  out->qpMax = (scale <= 0.75) ? 34u : 44u;
  int32_t qpAdj = (int32_t)rec->avgQp - (int32_t)lround(4.0 * log2(scale));
  if (qpAdj < (int32_t)out->qpMin) qpAdj = (int32_t)out->qpMin;
  if (qpAdj > (int32_t)out->qpMax) qpAdj = (int32_t)out->qpMax;
  out->qpInit = (uint32_t)qpAdj;
  out->forceKeyFrame = ((rec->flags & 2u) != 0);
  return true;
}

#ifdef __cplusplus
}
#endif

#endif  // VCNENC_VCNENC_MULTIPASS_H_
