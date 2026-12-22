#!/bin/zsh
# zsh is required: this is a macOS build script.
# Builds H264VCNEncoder.bundle, HEVCVCNEncoder.bundle, and runs ASan/UBSan
# host unit tests (no GPU touched).
set -euo pipefail
cd "${0:A:h}"
B=build
mkdir -p "${B}"

CFLAGS=(-arch x86_64 -O2 -g -bundle -fvisibility=hidden -Wall -Wextra -Werror
  -Wno-unused-parameter -Wno-unused-function -Wno-four-char-constants
  -Wno-deprecated-declarations -fstack-protector-strong -D_FORTIFY_SOURCE=2
  -Wformat -Werror=format-security -fno-strict-overflow
  -mmacosx-version-min=13.0)
TFLAGS=(-arch x86_64 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter
  -Wno-unused-function -Wno-four-char-constants -Wno-deprecated-declarations
  -fsanitize=address,undefined -fno-sanitize-recover=undefined
  -mmacosx-version-min=13.0)
CORE=(vcnenc.c vcnenc_h264.c vcnenc_hevc.c ../vcniokit/vcn_sched.c ../vcniokit/vcn_ib.c ../vcniokit/vcniokit.c)
FW=(-framework CoreFoundation -framework CoreMedia -framework CoreVideo
    -framework VideoToolbox -framework IOKit)

# 1. H264VCNEncoder.bundle
H264B="${B}/H264VCNEncoder.bundle"
rm -rf "${H264B}"
mkdir -p "${H264B}/Contents/MacOS"
cp Info-h264.plist "${H264B}/Contents/Info.plist"
xcrun clang "${CFLAGS[@]}" -I../vcniokit VTVCNH264Encoder.c "${CORE[@]}" \
  "${FW[@]}" -o "${H264B}/Contents/MacOS/H264VCNEncoder"
codesign -f -s - "${H264B}"
nm -gU "${H264B}/Contents/MacOS/H264VCNEncoder" | grep -q H264VCN_VTEncoder_CreateInstance

# 2. HEVCVCNEncoder.bundle
HEVCB="${B}/HEVCVCNEncoder.bundle"
rm -rf "${HEVCB}"
mkdir -p "${HEVCB}/Contents/MacOS"
cp Info-hevc.plist "${HEVCB}/Contents/Info.plist"
xcrun clang "${CFLAGS[@]}" -I../vcniokit VTVCNHEVCEncoder.c "${CORE[@]}" \
  "${FW[@]}" -o "${HEVCB}/Contents/MacOS/HEVCVCNEncoder"
codesign -f -s - "${HEVCB}"
nm -gU "${HEVCB}/Contents/MacOS/HEVCVCNEncoder" | grep -q HEVCVCN_VTEncoder_CreateInstance

# 3. Host ASan/UBSan test suite (suppressing expected 4-byte CMBaseClass pack ld noise)
xcrun clang "${TFLAGS[@]}" -I../vcniokit vcnenc_test.c "${CORE[@]}" \
  "${FW[@]}" -o "${B}/vcnenc_test" 2> "${B}/test-build.txt" ||
  { cat "${B}/test-build.txt" >&2; exit 1; }
grep -v -E "pointer not aligned in '_kVTEnc(Base|Encoder)Class'|disabling chained fixups" \
  "${B}/test-build.txt" >&2 || true

"${B}/vcnenc_test"
echo "built ${H264B}, ${HEVCB}, and passed vcnenc_test"
