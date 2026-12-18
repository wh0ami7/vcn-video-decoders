// Cleanroom Metal + CPU MCTF temporal denoiser & adaptive RC pre-filter.

#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>

#include "vcnmctf.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static NSString* const kVcnMctfShader =
    @"#include <metal_stdlib>\n"
    @"using namespace metal;\n"
    @"struct MctfParams {\n"
    @"  uint width;\n"
    @"  uint height;\n"
    @"  float strength;\n"
    @"  float madThreshold;\n"
    @"};\n"
    @"kernel void vcn_mctf_blend_y(\n"
    @"    texture2d<float, access::read> currY [[texture(0)]],\n"
    @"    texture2d<float, access::read> prevY [[texture(1)]],\n"
    @"    texture2d<float, access::write> outY [[texture(2)]],\n"
    @"    constant MctfParams& p [[buffer(0)]],\n"
    @"    uint2 gid [[thread_position_in_grid]]) {\n"
    @"  if (gid.x >= p.width || gid.y >= p.height) return;\n"
    @"  float c = currY.read(gid).r;\n"
    @"  float r = prevY.read(gid).r;\n"
    @"  float diff = abs(c - r) * 255.0f;\n"
    @"  float w = (diff < p.madThreshold) ? p.strength * (1.0f - diff / p.madThreshold) : 0.0f;\n"
    @"  float v = mix(c, r, w);\n"
    @"  outY.write(float4(v, 0.0f, 0.0f, 1.0f), gid);\n"
    @"}\n";

struct VcnMctf {
  VcnMctfConfig cfg;
  uint8_t* prevY;
  uint8_t* prevUV;
  bool hasPrev;
  uint64_t frameCount;
  id<MTLDevice> device;
  id<MTLCommandQueue> queue;
  id<MTLComputePipelineState> psoBlendY;
  bool metalActive;
};

static bool is_nv12(OSType pf) {
  return pf == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
         pf == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
}

void vcnmctf_config_init(VcnMctfConfig* cfg, uint32_t width, uint32_t height) {
  if (!cfg) return;
  memset(cfg, 0, sizeof(*cfg));
  cfg->width = width;
  cfg->height = height;
  cfg->strength = 0.65f;
  cfg->blockSize = 8u;
  cfg->searchRadius = 4;
  cfg->sadThreshold = 14.0f;
  cfg->sceneCutThreshold = 28.0f;
  cfg->preferMetal = true;
}

VcnMctfStatus vcnmctf_create(const VcnMctfConfig* cfg, VcnMctf** outMctf) {
  if (!cfg || !outMctf || cfg->width < 8 || cfg->height < 8)
    return VCNMCTF_ERR_INVALID_ARG;
  *outMctf = NULL;

  VcnMctf* m = (VcnMctf*)calloc(1, sizeof(*m));
  if (!m) return VCNMCTF_ERR_OOM;
  m->cfg = *cfg;
  if (m->cfg.strength < 0.0f) m->cfg.strength = 0.0f;
  if (m->cfg.strength > 0.85f) m->cfg.strength = 0.85f;
  if (m->cfg.blockSize < 4u || m->cfg.blockSize > 16u) m->cfg.blockSize = 8u;
  if (m->cfg.searchRadius < 0 || m->cfg.searchRadius > 8) m->cfg.searchRadius = 4;
  if (m->cfg.sadThreshold <= 0.0f) m->cfg.sadThreshold = 14.0f;
  if (m->cfg.sceneCutThreshold <= 0.0f) m->cfg.sceneCutThreshold = 28.0f;

  size_t yBytes = (size_t)m->cfg.width * m->cfg.height;
  size_t uvBytes = ((size_t)m->cfg.width * ((m->cfg.height + 1u) / 2u));
  m->prevY = (uint8_t*)calloc(1, yBytes);
  m->prevUV = (uint8_t*)calloc(1, uvBytes);
  if (!m->prevY || !m->prevUV) {
    vcnmctf_destroy(m);
    return VCNMCTF_ERR_OOM;
  }

  if (m->cfg.preferMetal) {
    @autoreleasepool {
      id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
      if (dev) {
        NSError* err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kVcnMctfShader
                                               options:nil
                                                 error:&err];
        if (lib) {
          id<MTLFunction> fn = [lib newFunctionWithName:@"vcn_mctf_blend_y"];
          id<MTLComputePipelineState> pso =
              fn ? [dev newComputePipelineStateWithFunction:fn error:&err] : nil;
          id<MTLCommandQueue> q = [dev newCommandQueue];
          if (pso && q) {
            m->device = dev;
            m->queue = q;
            m->psoBlendY = pso;
            m->metalActive = true;
          }
          [fn release];
          [lib release];
        }
        if (!m->metalActive) [dev release];
      }
    }
  }

  *outMctf = m;
  return VCNMCTF_OK;
}

void vcnmctf_destroy(VcnMctf* m) {
  if (!m) return;
  @autoreleasepool {
    [m->psoBlendY release];
    [m->queue release];
    [m->device release];
  }
  free(m->prevY);
  free(m->prevUV);
  free(m);
}

void vcnmctf_reset(VcnMctf* m) {
  if (!m) return;
  m->hasPrev = false;
  m->frameCount = 0;
}

bool vcnmctf_is_metal_active(const VcnMctf* m) {
  return m ? m->metalActive : false;
}

static uint32_t block_sad(const uint8_t* curr, size_t currPitch,
                          const uint8_t* prev, size_t prevPitch, int x, int y,
                          int dx, int dy, int bw, int bh) {
  uint32_t sad = 0;
  for (int r = 0; r < bh; r++) {
    const uint8_t* cr = curr + (size_t)(y + r) * currPitch + x;
    const uint8_t* pr = prev + (size_t)(y + dy + r) * prevPitch + (x + dx);
    for (int c = 0; c < bw; c++) {
      int d = (int)cr[c] - (int)pr[c];
      sad += (uint32_t)(d < 0 ? -d : d);
    }
  }
  return sad;
}

VcnMctfStatus vcnmctf_filter_nv12(VcnMctf* m, CVPixelBufferRef currPb,
                                  CVPixelBufferRef dstPb,
                                  VcnMctfStats* outStats) {
  if (!m || !currPb || !dstPb) return VCNMCTF_ERR_INVALID_ARG;
  if (!is_nv12(CVPixelBufferGetPixelFormatType(currPb)) ||
      !is_nv12(CVPixelBufferGetPixelFormatType(dstPb))) {
    return VCNMCTF_ERR_UNSUPPORTED;
  }
  uint32_t w = m->cfg.width, h = m->cfg.height;
  if (CVPixelBufferGetWidth(currPb) < w || CVPixelBufferGetHeight(currPb) < h ||
      CVPixelBufferGetWidth(dstPb) < w || CVPixelBufferGetHeight(dstPb) < h) {
    return VCNMCTF_ERR_INVALID_ARG;
  }

  VcnMctfStats st;
  memset(&st, 0, sizeof(st));
  st.suggestedBitrateScale = 1.0f;

  CVPixelBufferLockBaseAddress(currPb, kCVPixelBufferLock_ReadOnly);
  CVPixelBufferLockBaseAddress(dstPb, 0);

  const uint8_t* cy =
      (const uint8_t*)CVPixelBufferGetBaseAddressOfPlane(currPb, 0);
  const uint8_t* cuv =
      (const uint8_t*)CVPixelBufferGetBaseAddressOfPlane(currPb, 1);
  size_t cyp = CVPixelBufferGetBytesPerRowOfPlane(currPb, 0);
  size_t cuvp = CVPixelBufferGetBytesPerRowOfPlane(currPb, 1);

  uint8_t* dy = (uint8_t*)CVPixelBufferGetBaseAddressOfPlane(dstPb, 0);
  uint8_t* duv = (uint8_t*)CVPixelBufferGetBaseAddressOfPlane(dstPb, 1);
  size_t dyp = CVPixelBufferGetBytesPerRowOfPlane(dstPb, 0);
  size_t duvp = CVPixelBufferGetBytesPerRowOfPlane(dstPb, 1);
  uint32_t ch = (h + 1u) / 2u;

  if (!m->hasPrev) {
    for (uint32_t r = 0; r < h; r++) {
      memcpy(dy + r * dyp, cy + r * cyp, w);
      memcpy(m->prevY + r * w, cy + r * cyp, w);
    }
    for (uint32_t r = 0; r < ch; r++) {
      memcpy(duv + r * duvp, cuv + r * cuvp, w);
      memcpy(m->prevUV + r * w, cuv + r * cuvp, w);
    }
    m->hasPrev = true;
    m->frameCount++;
    CVPixelBufferUnlockBaseAddress(dstPb, 0);
    CVPixelBufferUnlockBaseAddress(currPb, kCVPixelBufferLock_ReadOnly);
    if (outStats) *outStats = st;
    return VCNMCTF_OK;
  }

  int bs = (int)m->cfg.blockSize;
  int rad = m->cfg.searchRadius;
  int cols = (int)((w + (uint32_t)bs - 1u) / (uint32_t)bs);
  int rows = (int)((h + (uint32_t)bs - 1u) / (uint32_t)bs);
  int totalBlocks = cols * rows;

  int* mvX = (int*)calloc((size_t)totalBlocks, sizeof(int));
  int* mvY = (int*)calloc((size_t)totalBlocks, sizeof(int));
  float* blkMad = (float*)calloc((size_t)totalBlocks, sizeof(float));
  if (!mvX || !mvY || !blkMad) {
    free(mvX);
    free(mvY);
    free(blkMad);
    CVPixelBufferUnlockBaseAddress(dstPb, 0);
    CVPixelBufferUnlockBaseAddress(currPb, kCVPixelBufferLock_ReadOnly);
    return VCNMCTF_ERR_OOM;
  }

  double sumMad = 0.0;
  int movingBlocks = 0;
  for (int by = 0; by < rows; by++) {
    int y0 = by * bs;
    int bh = (y0 + bs <= (int)h) ? bs : ((int)h - y0);
    for (int bx = 0; bx < cols; bx++) {
      int x0 = bx * bs;
      int bw = (x0 + bs <= (int)w) ? bs : ((int)w - x0);
      int idx = by * cols + bx;

      // Start at (0,0) so static blocks prefer zero motion vector on ties.
      uint32_t bestSad =
          block_sad(cy, cyp, m->prevY, w, x0, y0, 0, 0, bw, bh);
      int bestDx = 0, bestDy = 0;
      for (int sy = -rad; sy <= rad; sy++) {
        if (y0 + sy < 0 || y0 + sy + bh > (int)h) continue;
        for (int sx = -rad; sx <= rad; sx++) {
          if (sx == 0 && sy == 0) continue;
          if (x0 + sx < 0 || x0 + sx + bw > (int)w) continue;
          uint32_t sad =
              block_sad(cy, cyp, m->prevY, w, x0, y0, sx, sy, bw, bh);
          // Require a non-zero MV to beat (0,0) by at least 2 MAD/pixel so
          // sensor noise on static backgrounds does not induce spurious MVs.
          uint32_t mvBias = (bestDx == 0 && bestDy == 0) ? (uint32_t)(bw * bh * 2) : 0u;
          if (sad + mvBias < bestSad) {
            bestSad = sad;
            bestDx = sx;
            bestDy = sy;
          }
        }
      }
      float mad = (float)bestSad / (float)(bw * bh);
      mvX[idx] = bestDx;
      mvY[idx] = bestDy;
      blkMad[idx] = mad;
      sumMad += mad;
      if (bestDx != 0 || bestDy != 0 || mad >= m->cfg.sadThreshold) {
        movingBlocks++;
      }
    }
  }

  st.meanBlockMad = (float)(sumMad / (double)totalBlocks);
  st.motionRatio = (float)movingBlocks / (float)totalBlocks;
  st.sceneCut = (st.meanBlockMad >= m->cfg.sceneCutThreshold);
  st.forceKeyFrame = st.sceneCut;

  if (st.sceneCut) {
    // Scene cut: bypass temporal history completely to avoid ghosting.
    for (uint32_t r = 0; r < h; r++) {
      memcpy(dy + r * dyp, cy + r * cyp, w);
      memcpy(m->prevY + r * w, cy + r * cyp, w);
    }
    for (uint32_t r = 0; r < ch; r++) {
      memcpy(duv + r * duvp, cuv + r * cuvp, w);
      memcpy(m->prevUV + r * w, cuv + r * cuvp, w);
    }
    st.suggestedQpDelta = -3;
    st.suggestedBitrateScale = 1.45f;
  } else {
    // Motion-compensated adaptive IIR blend per block.
    for (int by = 0; by < rows; by++) {
      int y0 = by * bs;
      int bh = (y0 + bs <= (int)h) ? bs : ((int)h - y0);
      for (int bx = 0; bx < cols; bx++) {
        int x0 = bx * bs;
        int bw = (x0 + bs <= (int)w) ? bs : ((int)w - x0);
        int idx = by * cols + bx;
        float mad = blkMad[idx];
        float alpha = 0.0f;
        if (mad < m->cfg.sadThreshold) {
          float ratio = 1.0f - (mad / m->cfg.sadThreshold);
          alpha = m->cfg.strength * ratio;
        }
        int dx = mvX[idx], dyOff = mvY[idx];
        for (int r = 0; r < bh; r++) {
          const uint8_t* cr = cy + (size_t)(y0 + r) * cyp + x0;
          const uint8_t* pr = m->prevY + (size_t)(y0 + dyOff + r) * w + (x0 + dx);
          uint8_t* outRow = dy + (size_t)(y0 + r) * dyp + x0;
          for (int c = 0; c < bw; c++) {
            float v = (1.0f - alpha) * (float)cr[c] + alpha * (float)pr[c];
            outRow[c] = (uint8_t)(v + 0.5f);
          }
        }
      }
    }
    // Update temporal reference from filtered output (recursive MCTF).
    for (uint32_t r = 0; r < h; r++) {
      memcpy(m->prevY + r * w, dy + r * dyp, w);
    }
    // Mild chroma temporal blend on low-motion frames.
    float uvAlpha =
        (st.motionRatio < 0.25f) ? (m->cfg.strength * 0.5f) : 0.0f;
    for (uint32_t r = 0; r < ch; r++) {
      const uint8_t* cr = cuv + r * cuvp;
      uint8_t* pr = m->prevUV + r * w;
      uint8_t* outR = duv + r * duvp;
      for (uint32_t c = 0; c < w; c++) {
        float v = (1.0f - uvAlpha) * (float)cr[c] + uvAlpha * (float)pr[c];
        uint8_t u = (uint8_t)(v + 0.5f);
        outR[c] = u;
        pr[c] = u;
      }
    }

    // Adaptive rate-control hint: static scenes save bits; high-motion scenes
    // request more bitrate headroom.
    if (st.motionRatio < 0.15f) {
      st.suggestedQpDelta = +2;
      st.suggestedBitrateScale = 0.78f;
    } else if (st.motionRatio > 0.65f) {
      st.suggestedQpDelta = -2;
      st.suggestedBitrateScale = 1.25f;
    } else {
      st.suggestedQpDelta = 0;
      st.suggestedBitrateScale = 1.0f;
    }
  }

  free(mvX);
  free(mvY);
  free(blkMad);
  m->frameCount++;
  CVPixelBufferUnlockBaseAddress(dstPb, 0);
  CVPixelBufferUnlockBaseAddress(currPb, kCVPixelBufferLock_ReadOnly);
  if (outStats) *outStats = st;
  return VCNMCTF_OK;
}
