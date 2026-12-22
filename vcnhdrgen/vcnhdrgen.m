// Cleanroom Metal HDR10+ (SMPTE ST 2094-40) analyzer & ITU-T T.35 packer.

#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>

#include "vcnhdrgen.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define HDR_HIST_BINS 1024

static NSString* const kVcnHdrGenShader =
    @"#include <metal_stdlib>\n"
    @"using namespace metal;\n"
    @"struct HdrParams {\n"
    @"  uint width;\n"
    @"  uint height;\n"
    @"  uint fullRange;\n"
    @"};\n"
    @"kernel void vcn_hdr10p_hist_p010(\n"
    @"    texture2d<float, access::read> yTex [[texture(0)]],\n"
    @"    texture2d<float, access::read> uvTex [[texture(1)]],\n"
    @"    device atomic_uint* hist [[buffer(0)]],\n"
    @"    constant HdrParams& p [[buffer(1)]],\n"
    @"    uint2 gid [[thread_position_in_grid]]) {\n"
    @"  if (gid.x >= p.width || gid.y >= p.height) return;\n"
    @"  float y = yTex.read(gid).r;\n"
    @"  float2 uv = uvTex.read(gid / 2u).rg;\n"
    @"  float yn = p.fullRange ? y : clamp((y - (16.0f / 255.0f)) * (255.0f / 219.0f), 0.0f, 1.0f);\n"
    @"  float cb = p.fullRange ? (uv.x - 0.5f) : ((uv.x - (128.0f / 255.0f)) * (255.0f / 224.0f));\n"
    @"  float cr = p.fullRange ? (uv.y - 0.5f) : ((uv.y - (128.0f / 255.0f)) * (255.0f / 224.0f));\n"
    @"  // BT.2020 non-constant luminance YCbCr -> R'G'B'\n"
    @"  float r = clamp(yn + 1.4746f * cr, 0.0f, 1.0f);\n"
    @"  float g = clamp(yn - 0.164553f * cb - 0.571353f * cr, 0.0f, 1.0f);\n"
    @"  float b = clamp(yn + 1.8814f * cb, 0.0f, 1.0f);\n"
    @"  float m = max(r, max(g, b));\n"
    @"  uint bin = min(1023u, uint(m * 1023.0f + 0.5f));\n"
    @"  atomic_fetch_add_explicit(&hist[bin], 1u, memory_order_relaxed);\n"
    @"}\n";

struct VcnHdrGen {
  id<MTLDevice> device;
  id<MTLCommandQueue> queue;
  id<MTLComputePipelineState> psoHist;
  bool metalActive;
};

static bool is_p010(OSType pf, bool* fullRange) {
  if (pf == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange) {
    if (fullRange) *fullRange = false;
    return true;
  }
  if (pf == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange) {
    if (fullRange) *fullRange = true;
    return true;
  }
  return false;
}

// SMPTE ST 2084 PQ EOTF: normalized signal E' in [0,1] -> luminance in cd/m^2 [0,10000].
static float pq_eotf_nits(float e) {
  if (e <= 0.0f) return 0.0f;
  if (e >= 1.0f) return 10000.0f;
  const double m1 = 2610.0 / 16384.0;
  const double m2 = 2523.0 / 32.0;
  const double c1 = 3424.0 / 4096.0;
  const double c2 = 2413.0 / 128.0;
  const double c3 = 2392.0 / 128.0;
  double ep = pow((double)e, 1.0 / m2);
  double num = ep - c1;
  if (num <= 0.0) return 0.0f;
  double den = c2 - c3 * ep;
  if (den <= 1e-9) return 10000.0f;
  double y = pow(num / den, 1.0 / m1);
  double nits = y * 10000.0;
  if (nits > 10000.0) nits = 10000.0;
  return (float)nits;
}

VcnHdrGenStatus vcnhdrgen_create(bool preferMetal, VcnHdrGen** outCtx) {
  if (!outCtx) return VCNHDRGEN_ERR_INVALID_ARG;
  *outCtx = NULL;
  VcnHdrGen* ctx = (VcnHdrGen*)calloc(1, sizeof(*ctx));
  if (!ctx) return VCNHDRGEN_ERR_OOM;

  if (preferMetal) {
    @autoreleasepool {
      id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
      if (dev) {
        NSError* err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kVcnHdrGenShader
                                               options:nil
                                                 error:&err];
        if (lib) {
          id<MTLFunction> fn = [lib newFunctionWithName:@"vcn_hdr10p_hist_p010"];
          id<MTLComputePipelineState> pso =
              fn ? [dev newComputePipelineStateWithFunction:fn error:&err] : nil;
          id<MTLCommandQueue> q = [dev newCommandQueue];
          if (pso && q) {
            ctx->device = dev;
            ctx->queue = q;
            ctx->psoHist = pso;
            ctx->metalActive = true;
          }
          [fn release];
          [lib release];
        }
        if (!ctx->metalActive) [dev release];
      }
    }
  }
  *outCtx = ctx;
  return VCNHDRGEN_OK;
}

void vcnhdrgen_destroy(VcnHdrGen* ctx) {
  if (!ctx) return;
  @autoreleasepool {
    [ctx->psoHist release];
    [ctx->queue release];
    [ctx->device release];
  }
  free(ctx);
}

bool vcnhdrgen_is_metal_active(const VcnHdrGen* ctx) {
  return ctx ? ctx->metalActive : false;
}

static void finalize_analysis_from_hist(const uint32_t hist[HDR_HIST_BINS],
                                        uint64_t totalPixels,
                                        float maxR, float maxG, float maxB,
                                        float targetDisplayNits,
                                        VcnHdr10PlusAnalysis* out) {
  memset(out, 0, sizeof(*out));
  out->targetDisplayNits =
      (targetDisplayNits > 10.0f && targetDisplayNits <= 10000.0f)
          ? targetDisplayNits
          : 400.0f;

  static const double kPct[9] = {0.01, 0.05, 0.10, 0.25, 0.50,
                                 0.75, 0.90, 0.95, 0.9998};
  double sumNits = 0.0;
  uint64_t cum = 0;
  int pIdx = 0;
  uint32_t maxBin = 0;
  for (uint32_t b = 0; b < HDR_HIST_BINS; b++) {
    uint32_t c = hist[b];
    if (c == 0) continue;
    maxBin = b;
    float nits = pq_eotf_nits((float)b / 1023.0f);
    sumNits += (double)c * (double)nits;
    cum += c;
    while (pIdx < 9 &&
           (double)cum >= kPct[pIdx] * (double)(totalPixels ? totalPixels : 1u)) {
      out->percentilesNits[pIdx++] = nits;
    }
  }
  float peakFromHist = pq_eotf_nits((float)maxBin / 1023.0f);
  while (pIdx < 9) out->percentilesNits[pIdx++] = peakFromHist;

  out->maxSclNits[0] = (maxR > 0.0f) ? maxR : peakFromHist;
  out->maxSclNits[1] = (maxG > 0.0f) ? maxG : peakFromHist;
  out->maxSclNits[2] = (maxB > 0.0f) ? maxB : peakFromHist;
  out->avgMaxRgbNits =
      totalPixels ? (float)(sumNits / (double)totalPixels) : 0.0f;

  // Compute smooth Bezier knee point & 9 anchors compressing peak -> target.
  float peak = peakFromHist > 1.0f ? peakFromHist : 1.0f;
  float ratio = out->targetDisplayNits / peak;
  if (ratio > 1.0f) ratio = 1.0f;
  float kx = 0.5f * ratio;
  float ky = 0.5f * ratio;
  out->kneePointX = (uint16_t)(kx * 4095.0f + 0.5f);
  out->kneePointY = (uint16_t)(ky * 4095.0f + 0.5f);
  for (int i = 0; i < 9; i++) {
    double t = (double)(i + 1) / 10.0;
    // Concave roll-off curve: y = 1 - (1 - t)^(1 + (1 - ratio))
    double curved = 1.0 - pow(1.0 - t, 1.0 + 0.7 * (1.0 - (double)ratio));
    if (curved < 0.0) curved = 0.0;
    if (curved > 1.0) curved = 1.0;
    out->bezierAnchors[i] = (uint16_t)(curved * 1023.0 + 0.5);
  }
}

VcnHdrGenStatus vcnhdrgen_analyze_p010(VcnHdrGen* ctx, CVPixelBufferRef pb,
                                       float targetDisplayNits,
                                       VcnHdr10PlusAnalysis* out) {
  if (!ctx || !pb || !out) return VCNHDRGEN_ERR_INVALID_ARG;
  bool fullRange = false;
  if (!is_p010(CVPixelBufferGetPixelFormatType(pb), &fullRange)) {
    return VCNHDRGEN_ERR_UNSUPPORTED;
  }
  size_t w = CVPixelBufferGetWidth(pb);
  size_t h = CVPixelBufferGetHeight(pb);
  if (w == 0 || h == 0) return VCNHDRGEN_ERR_INVALID_ARG;

  uint32_t hist[HDR_HIST_BINS];
  memset(hist, 0, sizeof(hist));
  float maxR = 0.0f, maxG = 0.0f, maxB = 0.0f;
  bool usedMetal = false;

  IOSurfaceRef surf = CVPixelBufferGetIOSurface(pb);
  if (ctx->metalActive && surf) {
    @autoreleasepool {
      MTLTextureDescriptor* yDesc = [MTLTextureDescriptor
          texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Unorm
                                       width:w
                                      height:h
                                   mipmapped:NO];
      yDesc.usage = MTLTextureUsageShaderRead;
      MTLTextureDescriptor* uvDesc = [MTLTextureDescriptor
          texture2DDescriptorWithPixelFormat:MTLPixelFormatRG16Unorm
                                       width:(w + 1) / 2
                                      height:(h + 1) / 2
                                   mipmapped:NO];
      uvDesc.usage = MTLTextureUsageShaderRead;
      id<MTLTexture> yTex = [ctx->device newTextureWithDescriptor:yDesc
                                                        iosurface:surf
                                                            plane:0];
      id<MTLTexture> uvTex = [ctx->device newTextureWithDescriptor:uvDesc
                                                         iosurface:surf
                                                             plane:1];
      id<MTLBuffer> histBuf =
          [ctx->device newBufferWithLength:sizeof(hist)
                                   options:MTLResourceStorageModeShared];
      if (yTex && uvTex && histBuf) {
        memset([histBuf contents], 0, sizeof(hist));
        struct {
          uint32_t width, height, fullRange;
        } params = {(uint32_t)w, (uint32_t)h, fullRange ? 1u : 0u};
        id<MTLCommandBuffer> cb = [ctx->queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:ctx->psoHist];
        [enc setTexture:yTex atIndex:0];
        [enc setTexture:uvTex atIndex:1];
        [enc setBuffer:histBuf offset:0 atIndex:0];
        [enc setBytes:&params length:sizeof(params) atIndex:1];
        MTLSize tg = MTLSizeMake(16, 16, 1);
        MTLSize grid = MTLSizeMake((w + 15) / 16, (h + 15) / 16, 1);
        [enc dispatchThreadgroups:grid threadsPerThreadgroup:tg];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status == MTLCommandBufferStatusCompleted) {
          memcpy(hist, [histBuf contents], sizeof(hist));
          usedMetal = true;
        }
      }
      [histBuf release];
      [yTex release];
      [uvTex release];
    }
  }

  if (!usedMetal) {
    CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    const uint8_t* yBase =
        (const uint8_t*)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
    const uint8_t* uvBase =
        (const uint8_t*)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    size_t yp = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    size_t uvp = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    for (size_t r = 0; r < h; r++) {
      const uint16_t* yr = (const uint16_t*)(yBase + r * yp);
      const uint16_t* uvr = (const uint16_t*)(uvBase + (r / 2) * uvp);
      for (size_t c = 0; c < w; c++) {
        float y = (float)yr[c] / 65535.0f;
        float cb = (float)uvr[(c / 2) * 2] / 65535.0f;
        float cr = (float)uvr[(c / 2) * 2 + 1] / 65535.0f;
        float yn = fullRange ? y : (y - 16.0f / 255.0f) * (255.0f / 219.0f);
        if (yn < 0.0f) yn = 0.0f;
        if (yn > 1.0f) yn = 1.0f;
        float cbn =
            fullRange ? (cb - 0.5f) : (cb - 128.0f / 255.0f) * (255.0f / 224.0f);
        float crn =
            fullRange ? (cr - 0.5f) : (cr - 128.0f / 255.0f) * (255.0f / 224.0f);
        float rf = yn + 1.4746f * crn;
        float gf = yn - 0.164553f * cbn - 0.571353f * crn;
        float bf = yn + 1.8814f * cbn;
        if (rf < 0.0f) rf = 0.0f;
        if (rf > 1.0f) rf = 1.0f;
        if (gf < 0.0f) gf = 0.0f;
        if (gf > 1.0f) gf = 1.0f;
        if (bf < 0.0f) bf = 0.0f;
        if (bf > 1.0f) bf = 1.0f;
        float rn = pq_eotf_nits(rf);
        float gn = pq_eotf_nits(gf);
        float bn = pq_eotf_nits(bf);
        if (rn > maxR) maxR = rn;
        if (gn > maxG) maxG = gn;
        if (bn > maxB) maxB = bn;
        float mf = rf > gf ? (rf > bf ? rf : bf) : (gf > bf ? gf : bf);
        uint32_t bin = (uint32_t)(mf * 1023.0f + 0.5f);
        if (bin > 1023u) bin = 1023u;
        hist[bin]++;
      }
    }
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
  }

  finalize_analysis_from_hist(hist, (uint64_t)w * (uint64_t)h, maxR, maxG, maxB,
                              targetDisplayNits, out);
  return VCNHDRGEN_OK;
}

typedef struct {
  uint8_t* buf;
  size_t cap;
  size_t bitPos;
  bool overflow;
} HdrBitWriter;

static void bw_put(HdrBitWriter* bw, uint32_t val, int bits) {
  for (int i = bits - 1; i >= 0; i--) {
    size_t byteIdx = bw->bitPos >> 3;
    if (byteIdx >= bw->cap) {
      bw->overflow = true;
      return;
    }
    if ((val >> i) & 1u) {
      bw->buf[byteIdx] |= (uint8_t)(0x80u >> (bw->bitPos & 7));
    }
    bw->bitPos++;
  }
}

static uint32_t nits_to_st2094_u17(float nits) {
  // ST 2094-40 maxscl / average_maxrgb / percentile units: 0.0001 cd/m^2? No,
  // 0.1 cd/m^2 (10 * nits, clamped to 17 bits = 100000 for 10000 cd/m^2).
  if (nits < 0.0f) nits = 0.0f;
  if (nits > 10000.0f) nits = 10000.0f;
  uint32_t v = (uint32_t)(nits * 10.0f + 0.5f);
  return v > 100000u ? 100000u : v;
}

VcnHdrGenStatus vcnhdrgen_pack_st2094_40(const VcnHdr10PlusAnalysis* a,
                                         uint8_t* outBuf, size_t cap,
                                         size_t* outLen) {
  if (!a || !outBuf || !outLen) return VCNHDRGEN_ERR_INVALID_ARG;
  if (cap < 64u) return VCNHDRGEN_ERR_BUFFER_SMALL;
  memset(outBuf, 0, cap);

  HdrBitWriter bw = {.buf = outBuf, .cap = cap, .bitPos = 0, .overflow = false};
  // ITU-T T.35 SMPTE ST 2094-40 header (7 bytes):
  bw_put(&bw, 0xB5u, 8);    // country_code (USA)
  bw_put(&bw, 0x003Cu, 16); // terminal_provider_code (HDR10+ LLC)
  bw_put(&bw, 0x0001u, 16); // terminal_provider_oriented_code
  bw_put(&bw, 0x04u, 8);    // application_identifier (ST 2094-40)
  bw_put(&bw, 0x01u, 8);    // application_version (1)

  // Window & targeted system display metadata:
  bw_put(&bw, 1u, 2);  // num_windows = 1
  bw_put(&bw, (uint32_t)(a->targetDisplayNits + 0.5f), 27);
  bw_put(&bw, 0u, 1);  // targeted_system_display_actual_peak_luminance_flag

  // Per-window luminance stats (window 0):
  for (int c = 0; c < 3; c++) {
    bw_put(&bw, nits_to_st2094_u17(a->maxSclNits[c]), 17);
  }
  bw_put(&bw, nits_to_st2094_u17(a->avgMaxRgbNits), 17);
  bw_put(&bw, 9u, 4);  // num_distribution_maxrgb_percentiles
  static const uint8_t kDistPct[9] = {1, 5, 10, 25, 50, 75, 90, 95, 99};
  for (int i = 0; i < 9; i++) {
    bw_put(&bw, kDistPct[i], 7);
    bw_put(&bw, nits_to_st2094_u17(a->percentilesNits[i]), 17);
  }
  bw_put(&bw, 0u, 10); // fraction_bright_pixels
  bw_put(&bw, 0u, 1);  // mastering_display_actual_peak_luminance_flag

  // Tone mapping Bezier curve (window 0):
  bw_put(&bw, 1u, 1);  // tone_mapping_flag
  bw_put(&bw, a->kneePointX & 0xFFFu, 12);
  bw_put(&bw, a->kneePointY & 0xFFFu, 12);
  bw_put(&bw, 9u, 4);  // num_bezier_curve_anchors
  for (int i = 0; i < 9; i++) {
    bw_put(&bw, a->bezierAnchors[i] & 0x3FFu, 10);
  }
  bw_put(&bw, 0u, 1);  // color_saturation_mapping_flag

  // Byte-align with zero bits.
  while (bw.bitPos & 7u) bw_put(&bw, 0u, 1);
  if (bw.overflow) return VCNHDRGEN_ERR_BUFFER_SMALL;
  *outLen = bw.bitPos >> 3;
  return VCNHDRGEN_OK;
}

VcnHdrGenStatus vcnhdrgen_attach_metadata(VcnHdrGen* ctx, CVPixelBufferRef pb,
                                          float targetDisplayNits,
                                          VcnHdr10PlusAnalysis* outAnalysis) {
  VcnHdr10PlusAnalysis local;
  VcnHdrGenStatus st = vcnhdrgen_analyze_p010(ctx, pb, targetDisplayNits, &local);
  if (st != VCNHDRGEN_OK) return st;
  uint8_t payload[128];
  size_t len = 0;
  st = vcnhdrgen_pack_st2094_40(&local, payload, sizeof(payload), &len);
  if (st != VCNHDRGEN_OK) return st;
  CFDataRef data = CFDataCreate(kCFAllocatorDefault, payload, (CFIndex)len);
  if (!data) return VCNHDRGEN_ERR_OOM;
  CVBufferSetAttachment(pb, CFSTR("HDR10PlusMetadata"), data,
                        kCVAttachmentMode_ShouldPropagate);
  CFRelease(data);
  if (outAnalysis) *outAnalysis = local;
  return VCNHDRGEN_OK;
}
