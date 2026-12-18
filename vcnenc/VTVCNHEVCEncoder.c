// VideoToolbox hardware HEVC ('hvc1') 8-bit/10-bit encoder plug-in for AMD VCN.

#include "vtenc_plugin.h"

__attribute__((visibility("default"))) OSStatus HEVCVCN_VTEncoder_CreateInstance(
    FourCharCode codec, CFAllocatorRef alloc, VTVideoEncoderRef* out) {
  return vtenc_create_common(VCNENC_CODEC_HEVC, kCMVideoCodecType_HEVC,
                             "AMD VCN HEVC Encoder", codec, alloc, NULL, out);
}
