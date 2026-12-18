// Cleanroom Metal compute post-processing & zero-copy IOSurface bridge.

#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>

#include "vcnmetal.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static NSString* const kVcnMetalShaders =
    @"#include <metal_stdlib>\n"
    @"using namespace metal;\n"
    @"struct ColorParams {\n"
    @"  uint width;\n"
    @"  uint height;\n"
    @"  uint fullRange;\n"
    @"  uint matrix;\n"
    @"};\n"
    @"static inline float3 ycbcr_to_rgb(float y, float cb, float cr, uint matrix, uint fullRange) {\n"
    @"  float yn = fullRange ? y : clamp((y - (16.0f / 255.0f)) * (255.0f / 219.0f), 0.0f, 1.0f);\n"
    @"  float cbn = fullRange ? (cb - 0.5f) : ((cb - (128.0f / 255.0f)) * (255.0f / 224.0f));\n"
    @"  float crn = fullRange ? (cr - 0.5f) : ((cr - (128.0f / 255.0f)) * (255.0f / 224.0f));\n"
    @"  float kr = 0.2126f, kb = 0.0722f;\n"
    @"  if (matrix == 6u) { kr = 0.2990f; kb = 0.1140f; }\n"
    @"  else if (matrix == 9u) { kr = 0.2627f; kb = 0.0593f; }\n"
    @"  float kg = 1.0f - kr - kb;\n"
    @"  float r = yn + 2.0f * (1.0f - kr) * crn;\n"
    @"  float b = yn + 2.0f * (1.0f - kb) * cbn;\n"
    @"  float g = yn - (2.0f * kb * (1.0f - kb) / kg) * cbn - (2.0f * kr * (1.0f - kr) / kg) * crn;\n"
    @"  return clamp(float3(r, g, b), 0.0f, 1.0f);\n"
    @"}\n"
    @"kernel void vcn_yuv_to_bgra(\n"
    @"    texture2d<float, access::read> yTex [[texture(0)]],\n"
    @"    texture2d<float, access::read> uvTex [[texture(1)]],\n"
    @"    texture2d<float, access::write> outTex [[texture(2)]],\n"
    @"    constant ColorParams& p [[buffer(0)]],\n"
    @"    uint2 gid [[thread_position_in_grid]]) {\n"
    @"  if (gid.x >= p.width || gid.y >= p.height) return;\n"
    @"  float y = yTex.read(gid).r;\n"
    @"  float2 uv = uvTex.read(gid / 2u).rg;\n"
    @"  float3 rgb = ycbcr_to_rgb(y, uv.x, uv.y, p.matrix, p.fullRange);\n"
    @"  outTex.write(float4(rgb.r, rgb.g, rgb.b, 1.0f), gid);\n"
    @"}\n"
    @"kernel void vcn_copy_plane(\n"
    @"    texture2d<float, access::read> srcTex [[texture(0)]],\n"
    @"    texture2d<float, access::write> dstTex [[texture(1)]],\n"
    @"    uint2 gid [[thread_position_in_grid]]) {\n"
    @"  if (gid.x >= dstTex.get_width() || gid.y >= dstTex.get_height()) return;\n"
    @"  dstTex.write(srcTex.read(gid), gid);\n"
    @"}\n"
    @"struct GrainParams {\n"
    @"  uint width;\n"
    @"  uint height;\n"
    @"  uint seed;\n"
    @"  uint scalingShift;\n"
    @"  uint clipRestricted;\n"
    @"};\n"
    @"static inline float grain_noise(uint x, uint y, uint seed) {\n"
    @"  uint h = (x * 374761393u) ^ (y * 668265263u) ^ (seed * 2246822519u);\n"
    @"  h = (h ^ (h >> 13u)) * 1274126177u;\n"
    @"  h ^= (h >> 16u);\n"
    @"  float u = float(h & 0xFFFFu) / 32767.5f - 1.0f;\n"
    @"  return u;\n"
    @"}\n"
    @"kernel void vcn_film_grain_y(\n"
    @"    texture2d<float, access::read> srcY [[texture(0)]],\n"
    @"    texture2d<float, access::write> dstY [[texture(1)]],\n"
    @"    constant GrainParams& gp [[buffer(0)]],\n"
    @"    constant uchar* lut [[buffer(1)]],\n"
    @"    uint2 gid [[thread_position_in_grid]]) {\n"
    @"  if (gid.x >= gp.width || gid.y >= gp.height) return;\n"
    @"  float yNorm = srcY.read(gid).r;\n"
    @"  uint y8 = min(255u, uint(yNorm * 255.0f + 0.5f));\n"
    @"  float scale = float(lut[y8]) / float(1u << gp.scalingShift);\n"
    @"  float delta = grain_noise(gid.x, gid.y, gp.seed) * scale * 64.0f;\n"
    @"  float lo = gp.clipRestricted ? 16.0f : 0.0f;\n"
    @"  float hi = gp.clipRestricted ? 235.0f : 255.0f;\n"
    @"  float outY = clamp(float(y8) + delta, lo, hi) / 255.0f;\n"
    @"  dstY.write(float4(outY, 0.0f, 0.0f, 1.0f), gid);\n"
    @"}\n";

struct VcnMetalContext {
  id<MTLDevice> device;
  id<MTLCommandQueue> queue;
  id<MTLComputePipelineState> psoYuvToBgra;
  id<MTLComputePipelineState> psoCopyPlane;
  id<MTLComputePipelineState> psoFilmGrainY;
  char deviceName[128];
  bool metalActive;
};

static bool is_nv12(OSType pf) {
  return pf == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
         pf == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
}

static bool is_p010(OSType pf) {
  return pf == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
         pf == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange;
}

static void build_scaling_lut(const VcnMetalFilmGrainParams* fg,
                              uint8_t lut[256]) {
  memset(lut, 0, 256);
  if (!fg || fg->numYPoints == 0) return;
  uint8_t n = fg->numYPoints > 14 ? 14 : fg->numYPoints;
  for (int i = 0; i < (int)fg->pointYValue[0]; i++) {
    lut[i] = fg->pointYScaling[0];
  }
  for (uint8_t p = 0; p + 1 < n; p++) {
    int x0 = fg->pointYValue[p];
    int x1 = fg->pointYValue[p + 1];
    int y0 = fg->pointYScaling[p];
    int y1 = fg->pointYScaling[p + 1];
    int dx = x1 - x0;
    if (dx <= 0) continue;
    for (int x = x0; x <= x1 && x < 256; x++) {
      int v = y0 + ((y1 - y0) * (x - x0) + dx / 2) / dx;
      if (v < 0) v = 0;
      if (v > 255) v = 255;
      lut[x] = (uint8_t)v;
    }
  }
  for (int i = fg->pointYValue[n - 1]; i < 256; i++) {
    lut[i] = fg->pointYScaling[n - 1];
  }
}

VcnMetalStatus vcnmetal_create(bool preferMetal, VcnMetalContext** outCtx) {
  if (!outCtx) return VCNMETAL_ERR_INVALID_ARG;
  *outCtx = NULL;
  VcnMetalContext* ctx = (VcnMetalContext*)calloc(1, sizeof(*ctx));
  if (!ctx) return VCNMETAL_ERR_OOM;
  snprintf(ctx->deviceName, sizeof(ctx->deviceName), "CPU-fallback");

  if (preferMetal) {
    @autoreleasepool {
      id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
      if (dev) {
        NSError* err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kVcnMetalShaders
                                               options:nil
                                                 error:&err];
        if (lib) {
          id<MTLFunction> fYuv = [lib newFunctionWithName:@"vcn_yuv_to_bgra"];
          id<MTLFunction> fCopy = [lib newFunctionWithName:@"vcn_copy_plane"];
          id<MTLFunction> fGrain = [lib newFunctionWithName:@"vcn_film_grain_y"];
          id<MTLComputePipelineState> pYuv =
              fYuv ? [dev newComputePipelineStateWithFunction:fYuv error:&err]
                   : nil;
          id<MTLComputePipelineState> pCopy =
              fCopy ? [dev newComputePipelineStateWithFunction:fCopy error:&err]
                    : nil;
          id<MTLComputePipelineState> pGrain =
              fGrain
                  ? [dev newComputePipelineStateWithFunction:fGrain error:&err]
                  : nil;
          id<MTLCommandQueue> q = [dev newCommandQueue];
          if (pYuv && pCopy && pGrain && q) {
            ctx->device = dev;
            ctx->queue = q;
            ctx->psoYuvToBgra = pYuv;
            ctx->psoCopyPlane = pCopy;
            ctx->psoFilmGrainY = pGrain;
            ctx->metalActive = true;
            const char* n = [[dev name] UTF8String];
            snprintf(ctx->deviceName, sizeof(ctx->deviceName), "%s",
                     n ? n : "Metal");
          }
          [fYuv release];
          [fCopy release];
          [fGrain release];
          [lib release];
        }
        if (!ctx->metalActive) {
          [dev release];
        }
      }
    }
  }
  *outCtx = ctx;
  return VCNMETAL_OK;
}

void vcnmetal_destroy(VcnMetalContext* ctx) {
  if (!ctx) return;
  @autoreleasepool {
    [ctx->psoFilmGrainY release];
    [ctx->psoCopyPlane release];
    [ctx->psoYuvToBgra release];
    [ctx->queue release];
    [ctx->device release];
  }
  free(ctx);
}

bool vcnmetal_is_metal_active(const VcnMetalContext* ctx) {
  return ctx ? ctx->metalActive : false;
}

const char* vcnmetal_device_name(const VcnMetalContext* ctx) {
  return ctx ? ctx->deviceName : "";
}

static void dispatch_2d(id<MTLComputeCommandEncoder> enc,
                        id<MTLComputePipelineState> pso, size_t w, size_t h) {
  NSUInteger tw = 16, th = 16;
  MTLSize tg = MTLSizeMake(tw, th, 1);
  MTLSize grid = MTLSizeMake((w + tw - 1) / tw, (h + th - 1) / th, 1);
  [enc setComputePipelineState:pso];
  [enc dispatchThreadgroups:grid threadsPerThreadgroup:tg];
}

static inline uint8_t clamp_u8(float v) {
  if (v <= 0.0f) return 0;
  if (v >= 255.0f) return 255;
  return (uint8_t)(v + 0.5f);
}

static void cpu_yuv_to_bgra(CVPixelBufferRef srcPb, CVPixelBufferRef dstPb,
                            bool tenBit, VcnMetalMatrix matrix,
                            bool fullRange) {
  size_t w = CVPixelBufferGetWidth(dstPb);
  size_t h = CVPixelBufferGetHeight(dstPb);
  CVPixelBufferLockBaseAddress(srcPb, kCVPixelBufferLock_ReadOnly);
  CVPixelBufferLockBaseAddress(dstPb, 0);

  const uint8_t* yBase =
      (const uint8_t*)CVPixelBufferGetBaseAddressOfPlane(srcPb, 0);
  const uint8_t* uvBase =
      (const uint8_t*)CVPixelBufferGetBaseAddressOfPlane(srcPb, 1);
  size_t yPitch = CVPixelBufferGetBytesPerRowOfPlane(srcPb, 0);
  size_t uvPitch = CVPixelBufferGetBytesPerRowOfPlane(srcPb, 1);

  uint8_t* dstBase = (uint8_t*)CVPixelBufferGetBaseAddress(dstPb);
  size_t dstPitch = CVPixelBufferGetBytesPerRow(dstPb);

  float kr = 0.2126f, kb = 0.0722f;
  if (matrix == VCNMETAL_MATRIX_BT601) {
    kr = 0.2990f;
    kb = 0.1140f;
  } else if (matrix == VCNMETAL_MATRIX_BT2020) {
    kr = 0.2627f;
    kb = 0.0593f;
  }
  float kg = 1.0f - kr - kb;

  for (size_t row = 0; row < h; row++) {
    uint8_t* drow = dstBase + row * dstPitch;
    for (size_t col = 0; col < w; col++) {
      float yf, cbf, crf;
      if (tenBit) {
        const uint16_t* yr = (const uint16_t*)(yBase + row * yPitch);
        const uint16_t* uvr = (const uint16_t*)(uvBase + (row / 2) * uvPitch);
        yf = (float)yr[col] / 65535.0f;
        cbf = (float)uvr[(col / 2) * 2] / 65535.0f;
        crf = (float)uvr[(col / 2) * 2 + 1] / 65535.0f;
      } else {
        const uint8_t* yr = yBase + row * yPitch;
        const uint8_t* uvr = uvBase + (row / 2) * uvPitch;
        yf = (float)yr[col] / 255.0f;
        cbf = (float)uvr[(col / 2) * 2] / 255.0f;
        crf = (float)uvr[(col / 2) * 2 + 1] / 255.0f;
      }
      float yn = fullRange ? yf : (yf - 16.0f / 255.0f) * (255.0f / 219.0f);
      if (yn < 0.0f) yn = 0.0f;
      if (yn > 1.0f) yn = 1.0f;
      float cbn =
          fullRange ? (cbf - 0.5f) : (cbf - 128.0f / 255.0f) * (255.0f / 224.0f);
      float crn =
          fullRange ? (crf - 0.5f) : (crf - 128.0f / 255.0f) * (255.0f / 224.0f);

      float r = yn + 2.0f * (1.0f - kr) * crn;
      float b = yn + 2.0f * (1.0f - kb) * cbn;
      float g = yn - (2.0f * kb * (1.0f - kb) / kg) * cbn -
                (2.0f * kr * (1.0f - kr) / kg) * crn;
      drow[col * 4 + 0] = clamp_u8(b * 255.0f);
      drow[col * 4 + 1] = clamp_u8(g * 255.0f);
      drow[col * 4 + 2] = clamp_u8(r * 255.0f);
      drow[col * 4 + 3] = 255u;
    }
  }
  CVPixelBufferUnlockBaseAddress(dstPb, 0);
  CVPixelBufferUnlockBaseAddress(srcPb, kCVPixelBufferLock_ReadOnly);
}

VcnMetalStatus vcnmetal_convert_to_bgra(VcnMetalContext* ctx,
                                        CVPixelBufferRef srcPb,
                                        CVPixelBufferRef dstPb,
                                        VcnMetalMatrix matrix, bool fullRange) {
  if (!ctx || !srcPb || !dstPb) return VCNMETAL_ERR_INVALID_ARG;
  OSType spf = CVPixelBufferGetPixelFormatType(srcPb);
  OSType dpf = CVPixelBufferGetPixelFormatType(dstPb);
  if ((!is_nv12(spf) && !is_p010(spf)) || dpf != kCVPixelFormatType_32BGRA) {
    return VCNMETAL_ERR_UNSUPPORTED;
  }
  size_t w = CVPixelBufferGetWidth(dstPb);
  size_t h = CVPixelBufferGetHeight(dstPb);
  if (w == 0 || h == 0 || CVPixelBufferGetWidth(srcPb) < w ||
      CVPixelBufferGetHeight(srcPb) < h) {
    return VCNMETAL_ERR_INVALID_ARG;
  }
  bool tenBit = is_p010(spf);

  IOSurfaceRef srcSurf = CVPixelBufferGetIOSurface(srcPb);
  IOSurfaceRef dstSurf = CVPixelBufferGetIOSurface(dstPb);
  if (ctx->metalActive && srcSurf && dstSurf) {
    @autoreleasepool {
      MTLTextureDescriptor* yDesc = [MTLTextureDescriptor
          texture2DDescriptorWithPixelFormat:(tenBit ? MTLPixelFormatR16Unorm
                                                     : MTLPixelFormatR8Unorm)
                                       width:w
                                      height:h
                                   mipmapped:NO];
      yDesc.usage = MTLTextureUsageShaderRead;
      MTLTextureDescriptor* uvDesc = [MTLTextureDescriptor
          texture2DDescriptorWithPixelFormat:(tenBit ? MTLPixelFormatRG16Unorm
                                                     : MTLPixelFormatRG8Unorm)
                                       width:(w + 1) / 2
                                      height:(h + 1) / 2
                                   mipmapped:NO];
      uvDesc.usage = MTLTextureUsageShaderRead;
      MTLTextureDescriptor* dDesc = [MTLTextureDescriptor
          texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                       width:w
                                      height:h
                                   mipmapped:NO];
      dDesc.usage = MTLTextureUsageShaderWrite;

      id<MTLTexture> yTex = [ctx->device newTextureWithDescriptor:yDesc
                                                        iosurface:srcSurf
                                                            plane:0];
      id<MTLTexture> uvTex = [ctx->device newTextureWithDescriptor:uvDesc
                                                         iosurface:srcSurf
                                                             plane:1];
      id<MTLTexture> outTex = [ctx->device newTextureWithDescriptor:dDesc
                                                          iosurface:dstSurf
                                                              plane:0];
      if (yTex && uvTex && outTex) {
        struct {
          uint32_t width, height, fullRange, matrix;
        } params = {(uint32_t)w, (uint32_t)h, fullRange ? 1u : 0u,
                    (uint32_t)matrix};
        id<MTLCommandBuffer> cb = [ctx->queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setTexture:yTex atIndex:0];
        [enc setTexture:uvTex atIndex:1];
        [enc setTexture:outTex atIndex:2];
        [enc setBytes:&params length:sizeof(params) atIndex:0];
        dispatch_2d(enc, ctx->psoYuvToBgra, w, h);
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        [yTex release];
        [uvTex release];
        [outTex release];
        if (cb.status == MTLCommandBufferStatusCompleted) {
          return VCNMETAL_OK;
        }
      } else {
        [yTex release];
        [uvTex release];
        [outTex release];
      }
    }
  }

  cpu_yuv_to_bgra(srcPb, dstPb, tenBit, matrix, fullRange);
  return VCNMETAL_OK;
}

VcnMetalStatus vcnmetal_unpad_biplanar(VcnMetalContext* ctx,
                                       CVPixelBufferRef srcPb,
                                       CVPixelBufferRef dstPb) {
  if (!ctx || !srcPb || !dstPb) return VCNMETAL_ERR_INVALID_ARG;
  OSType spf = CVPixelBufferGetPixelFormatType(srcPb);
  OSType dpf = CVPixelBufferGetPixelFormatType(dstPb);
  if (spf != dpf || (!is_nv12(spf) && !is_p010(spf))) {
    return VCNMETAL_ERR_UNSUPPORTED;
  }
  size_t w = CVPixelBufferGetWidth(dstPb);
  size_t h = CVPixelBufferGetHeight(dstPb);
  if (w == 0 || h == 0 || CVPixelBufferGetWidth(srcPb) < w ||
      CVPixelBufferGetHeight(srcPb) < h) {
    return VCNMETAL_ERR_INVALID_ARG;
  }
  bool tenBit = is_p010(spf);

  IOSurfaceRef srcSurf = CVPixelBufferGetIOSurface(srcPb);
  IOSurfaceRef dstSurf = CVPixelBufferGetIOSurface(dstPb);
  if (ctx->metalActive && srcSurf && dstSurf) {
    @autoreleasepool {
      size_t cw = (w + 1) / 2, ch = (h + 1) / 2;
      MTLTextureDescriptor* yDesc = [MTLTextureDescriptor
          texture2DDescriptorWithPixelFormat:(tenBit ? MTLPixelFormatR16Unorm
                                                     : MTLPixelFormatR8Unorm)
                                       width:w
                                      height:h
                                   mipmapped:NO];
      yDesc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
      MTLTextureDescriptor* uvDesc = [MTLTextureDescriptor
          texture2DDescriptorWithPixelFormat:(tenBit ? MTLPixelFormatRG16Unorm
                                                     : MTLPixelFormatRG8Unorm)
                                       width:cw
                                      height:ch
                                   mipmapped:NO];
      uvDesc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;

      id<MTLTexture> sY = [ctx->device newTextureWithDescriptor:yDesc
                                                      iosurface:srcSurf
                                                          plane:0];
      id<MTLTexture> dY = [ctx->device newTextureWithDescriptor:yDesc
                                                      iosurface:dstSurf
                                                          plane:0];
      id<MTLTexture> sUV = [ctx->device newTextureWithDescriptor:uvDesc
                                                       iosurface:srcSurf
                                                           plane:1];
      id<MTLTexture> dUV = [ctx->device newTextureWithDescriptor:uvDesc
                                                       iosurface:dstSurf
                                                           plane:1];
      if (sY && dY && sUV && dUV) {
        id<MTLCommandBuffer> cb = [ctx->queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setTexture:sY atIndex:0];
        [enc setTexture:dY atIndex:1];
        dispatch_2d(enc, ctx->psoCopyPlane, w, h);
        [enc setTexture:sUV atIndex:0];
        [enc setTexture:dUV atIndex:1];
        dispatch_2d(enc, ctx->psoCopyPlane, cw, ch);
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        [sY release];
        [dY release];
        [sUV release];
        [dUV release];
        if (cb.status == MTLCommandBufferStatusCompleted) {
          return VCNMETAL_OK;
        }
      } else {
        [sY release];
        [dY release];
        [sUV release];
        [dUV release];
      }
    }
  }

  // Deterministic CPU plane copy fallback.
  CVPixelBufferLockBaseAddress(srcPb, kCVPixelBufferLock_ReadOnly);
  CVPixelBufferLockBaseAddress(dstPb, 0);
  size_t elem = tenBit ? 2u : 1u;
  const uint8_t* sy = (const uint8_t*)CVPixelBufferGetBaseAddressOfPlane(srcPb, 0);
  uint8_t* dy = (uint8_t*)CVPixelBufferGetBaseAddressOfPlane(dstPb, 0);
  size_t syp = CVPixelBufferGetBytesPerRowOfPlane(srcPb, 0);
  size_t dyp = CVPixelBufferGetBytesPerRowOfPlane(dstPb, 0);
  for (size_t r = 0; r < h; r++) {
    memcpy(dy + r * dyp, sy + r * syp, w * elem);
  }
  const uint8_t* suv = (const uint8_t*)CVPixelBufferGetBaseAddressOfPlane(srcPb, 1);
  uint8_t* duv = (uint8_t*)CVPixelBufferGetBaseAddressOfPlane(dstPb, 1);
  size_t suvp = CVPixelBufferGetBytesPerRowOfPlane(srcPb, 1);
  size_t duvp = CVPixelBufferGetBytesPerRowOfPlane(dstPb, 1);
  size_t ch = (h + 1) / 2;
  size_t uvRowBytes = ((w + 1) / 2) * 2u * elem;
  for (size_t r = 0; r < ch; r++) {
    memcpy(duv + r * duvp, suv + r * suvp, uvRowBytes);
  }
  CVPixelBufferUnlockBaseAddress(dstPb, 0);
  CVPixelBufferUnlockBaseAddress(srcPb, kCVPixelBufferLock_ReadOnly);
  return VCNMETAL_OK;
}

static float cpu_grain_noise(uint32_t x, uint32_t y, uint32_t seed) {
  uint32_t h = (x * 374761393u) ^ (y * 668265263u) ^ (seed * 2246822519u);
  h = (h ^ (h >> 13u)) * 1274126177u;
  h ^= (h >> 16u);
  return (float)(h & 0xFFFFu) / 32767.5f - 1.0f;
}

VcnMetalStatus vcnmetal_apply_film_grain_nv12(
    VcnMetalContext* ctx, CVPixelBufferRef srcPb, CVPixelBufferRef dstPb,
    const VcnMetalFilmGrainParams* fg) {
  if (!ctx || !srcPb || !dstPb || !fg) return VCNMETAL_ERR_INVALID_ARG;
  if (!is_nv12(CVPixelBufferGetPixelFormatType(srcPb)) ||
      !is_nv12(CVPixelBufferGetPixelFormatType(dstPb))) {
    return VCNMETAL_ERR_UNSUPPORTED;
  }
  size_t w = CVPixelBufferGetWidth(dstPb);
  size_t h = CVPixelBufferGetHeight(dstPb);
  if (w == 0 || h == 0 || CVPixelBufferGetWidth(srcPb) < w ||
      CVPixelBufferGetHeight(srcPb) < h) {
    return VCNMETAL_ERR_INVALID_ARG;
  }
  uint8_t lut[256];
  build_scaling_lut(fg, lut);
  uint32_t shift =
      (fg->scalingShift >= 8 && fg->scalingShift <= 11) ? fg->scalingShift : 8u;

  IOSurfaceRef srcSurf = CVPixelBufferGetIOSurface(srcPb);
  IOSurfaceRef dstSurf = CVPixelBufferGetIOSurface(dstPb);
  if (ctx->metalActive && srcSurf && dstSurf) {
    @autoreleasepool {
      size_t cw = (w + 1) / 2, ch = (h + 1) / 2;
      MTLTextureDescriptor* yDesc = [MTLTextureDescriptor
          texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                       width:w
                                      height:h
                                   mipmapped:NO];
      yDesc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
      MTLTextureDescriptor* uvDesc = [MTLTextureDescriptor
          texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Unorm
                                       width:cw
                                      height:ch
                                   mipmapped:NO];
      uvDesc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;

      id<MTLTexture> sY = [ctx->device newTextureWithDescriptor:yDesc
                                                      iosurface:srcSurf
                                                          plane:0];
      id<MTLTexture> dY = [ctx->device newTextureWithDescriptor:yDesc
                                                      iosurface:dstSurf
                                                          plane:0];
      id<MTLTexture> sUV = [ctx->device newTextureWithDescriptor:uvDesc
                                                       iosurface:srcSurf
                                                           plane:1];
      id<MTLTexture> dUV = [ctx->device newTextureWithDescriptor:uvDesc
                                                       iosurface:dstSurf
                                                           plane:1];
      if (sY && dY && sUV && dUV) {
        struct {
          uint32_t width, height, seed, scalingShift, clipRestricted;
        } gp = {(uint32_t)w, (uint32_t)h, (uint32_t)fg->grainSeed, shift,
                fg->clipToRestrictedRange ? 1u : 0u};
        id<MTLCommandBuffer> cb = [ctx->queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setTexture:sY atIndex:0];
        [enc setTexture:dY atIndex:1];
        [enc setBytes:&gp length:sizeof(gp) atIndex:0];
        [enc setBytes:lut length:sizeof(lut) atIndex:1];
        dispatch_2d(enc, ctx->psoFilmGrainY, w, h);
        [enc setTexture:sUV atIndex:0];
        [enc setTexture:dUV atIndex:1];
        dispatch_2d(enc, ctx->psoCopyPlane, cw, ch);
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        [sY release];
        [dY release];
        [sUV release];
        [dUV release];
        if (cb.status == MTLCommandBufferStatusCompleted) {
          return VCNMETAL_OK;
        }
      } else {
        [sY release];
        [dY release];
        [sUV release];
        [dUV release];
      }
    }
  }

  CVPixelBufferLockBaseAddress(srcPb, kCVPixelBufferLock_ReadOnly);
  CVPixelBufferLockBaseAddress(dstPb, 0);
  const uint8_t* sy = (const uint8_t*)CVPixelBufferGetBaseAddressOfPlane(srcPb, 0);
  uint8_t* dy = (uint8_t*)CVPixelBufferGetBaseAddressOfPlane(dstPb, 0);
  size_t syp = CVPixelBufferGetBytesPerRowOfPlane(srcPb, 0);
  size_t dyp = CVPixelBufferGetBytesPerRowOfPlane(dstPb, 0);
  float lo = fg->clipToRestrictedRange ? 16.0f : 0.0f;
  float hi = fg->clipToRestrictedRange ? 235.0f : 255.0f;
  float invShift = 1.0f / (float)(1u << shift);
  for (size_t r = 0; r < h; r++) {
    for (size_t c = 0; c < w; c++) {
      uint8_t y8 = sy[r * syp + c];
      float scale = (float)lut[y8] * invShift;
      float delta =
          cpu_grain_noise((uint32_t)c, (uint32_t)r, fg->grainSeed) * scale * 64.0f;
      float outY = (float)y8 + delta;
      if (outY < lo) outY = lo;
      if (outY > hi) outY = hi;
      dy[r * dyp + c] = (uint8_t)(outY + 0.5f);
    }
  }
  const uint8_t* suv = (const uint8_t*)CVPixelBufferGetBaseAddressOfPlane(srcPb, 1);
  uint8_t* duv = (uint8_t*)CVPixelBufferGetBaseAddressOfPlane(dstPb, 1);
  size_t suvp = CVPixelBufferGetBytesPerRowOfPlane(srcPb, 1);
  size_t duvp = CVPixelBufferGetBytesPerRowOfPlane(dstPb, 1);
  size_t ch = (h + 1) / 2;
  size_t uvRowBytes = ((w + 1) / 2) * 2u;
  for (size_t r = 0; r < ch; r++) {
    memcpy(duv + r * duvp, suv + r * suvp, uvRowBytes);
  }
  CVPixelBufferUnlockBaseAddress(dstPb, 0);
  CVPixelBufferUnlockBaseAddress(srcPb, kCVPixelBufferLock_ReadOnly);
  return VCNMETAL_OK;
}
