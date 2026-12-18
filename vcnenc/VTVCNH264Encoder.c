// VideoToolbox hardware H.264 ('avc1') encoder plug-in for AMD VCN.

#include "vtenc_plugin.h"

__attribute__((visibility("default"))) OSStatus H264VCN_VTEncoder_CreateInstance(
    FourCharCode codec, CFAllocatorRef alloc, VTVideoEncoderRef* out) {
  return vtenc_create_common(VCNENC_CODEC_H264, kCMVideoCodecType_H264,
                             "AMD VCN H.264 Encoder", codec, alloc, NULL, out);
}
