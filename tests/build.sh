#!/bin/zsh
# zsh is required: this is a macOS installer/build script. Google Shell
# Style permits a non-bash interpreter when the execution environment
# forces it (https://google.github.io/styleguide/shellguide.html).
#
# Builds the tests that need no GPU into tests/build/. They are built with the
# address and undefined-behaviour sanitizers, and a finding stops them. Nothing
# here opens the GPU or installs anything; tests/run.sh runs them.
set -e
cd "${0:A:h}"
B=build
mkdir -p "${B}"
TFLAGS=(-arch x86_64 -O1 -g -Wall -Wextra -Wno-unused-function
  -Wno-unused-parameter -fsanitize=address,undefined
  -fno-sanitize-recover=undefined)
xcrun clang "${TFLAGS[@]}" -I../vcnav1 -I../vcnvp9 parsedigest.c \
  ../vcnav1/av1parse.c ../vcnvp9/vp9parse.c -o "${B}/parsedigest"
xcrun clang "${TFLAGS[@]}" -I../vcnav1 av1state.c ../vcnav1/av1parse.c \
  -o "${B}/av1state"
xcrun clang "${TFLAGS[@]}" -I../vcncommon keeptest.c -o "${B}/keeptest"
xcrun clang "${TFLAGS[@]}" -I../vcnvp9 vp9state.c ../vcnvp9/vp9parse.c \
  -o "${B}/vp9state"
# The colour of the pictures: the parsers' colour fields, the HDR metadata and
# the attachments the plug-ins set (vcncommon/vtcolor.h), on a real pixel buffer.
xcrun clang "${TFLAGS[@]}" -I../vcnav1 -I../vcnvp9 -I../vcncommon colortest.c \
  ../vcnav1/av1parse.c ../vcnvp9/vp9parse.c -framework CoreFoundation \
  -framework CoreMedia -framework CoreVideo -o "${B}/colortest"
# The plug-ins' VideoToolbox side, with a stand-in for the decoder session.
for c in av1 vp9 jpeg; do
  xcrun clang "${TFLAGS[@]}" -DTEST_${(U)c} -I../vcncommon -I../vcnjpeg plugintest.c \
    -framework CoreFoundation -framework CoreMedia -framework CoreVideo \
    -framework VideoToolbox -framework IOSurface -o "${B}/plugintest-${c}"
done
xcrun clang "${TFLAGS[@]}" -I../vcncommon pooltiletest.c \
  -framework CoreFoundation -framework CoreMedia -framework CoreVideo \
  -framework VideoToolbox -framework IOSurface -o "${B}/pooltiletest" \
  2> "${B}/pooltile-build.txt" || { cat "${B}/pooltile-build.txt" >&2; exit 1; }
grep -v -E "pointer not aligned in '_k(Base|Decoder)Class'|disabling chained fixups" \
  "${B}/pooltile-build.txt" >&2 || true
for c in mpeg2 vc1 mpeg4; do
  xcrun clang "${TFLAGS[@]}" -DTEST_${(U)c} -I../vcncommon -I../vcnlegacy plugintest.c \
    -framework CoreFoundation -framework CoreMedia -framework CoreVideo \
    -framework VideoToolbox -o "${B}/plugintest-${c}"
done
# The MPEG-2, VC-1 and MPEG-4 parsers and the messages built from them, with
# made-up streams and the bytes Mesa sent to the same card on Linux.
LEGACY_INC=(-I../vcncommon -I../vcnlegacy -I../vcnmpeg2 -I../vcnvc1
  -I../vcnmpeg4)
xcrun clang "${TFLAGS[@]}" "${LEGACY_INC[@]}" legacyparse.c \
  ../vcnmpeg2/mpeg2parse.c ../vcnmpeg2/vcnmpeg2.c ../vcnvc1/vc1parse.c \
  ../vcnvc1/vcnvc1.c ../vcnmpeg4/mpeg4parse.c ../vcnmpeg4/vcnmpeg4.c \
  ../vcnlegacy/vcnlegacy.c ../vcncommon/vcndriver.c ../vcncommon/vcnsession.c \
  -framework CoreFoundation -framework CoreVideo -framework IOKit \
  -framework IOSurface -o "${B}/legacyparse"
# The MPEG-2, VC-1 and MPEG-4 codec layers on a stand-in for the session: what
# each stream sends to the firmware and which picture comes back.
xcrun clang "${TFLAGS[@]}" "${LEGACY_INC[@]}" layertest.c \
  ../vcnmpeg2/mpeg2parse.c ../vcnmpeg2/vcnmpeg2.c ../vcnvc1/vc1parse.c \
  ../vcnvc1/vcnvc1.c ../vcnmpeg4/mpeg4parse.c ../vcnmpeg4/vcnmpeg4.c \
  -framework CoreFoundation -framework CoreVideo -o "${B}/layertest"
# Which decoder VideoToolbox gives an MPEG-4 stream: the MPEG-4 plug-in (on a
# stand-in session) next to Apple's AppleMP4V. The linker warns that pointers
# in kBaseClass and kDecoderClass are not aligned (CoreMedia packs CMBaseClass
# to 4 bytes); those lines are left out, anything else is shown.
xcrun clang "${TFLAGS[@]}" "${LEGACY_INC[@]}" legacypick.c \
  ../vcnmpeg4/vcnmpeg4.c ../vcnmpeg4/mpeg4parse.c -framework CoreFoundation \
  -framework CoreMedia -framework CoreVideo -framework VideoToolbox \
  -o "${B}/legacypick" 2> "${B}/legacypick-build.txt" ||
  { cat "${B}/legacypick-build.txt" >&2; exit 1; }
LD_NOISE="pointer not aligned in '_k(Base|Decoder)Class'|disabling chained fixups"
grep -v -E "${LD_NOISE}" "${B}/legacypick-build.txt" >&2 || true
xcrun clang "${TFLAGS[@]}" -I../vcncommon acceltest.c ../vcncommon/vcndriver.c \
  -framework CoreFoundation -framework IOKit -o "${B}/acceltest"
# vcndriver.c for vcn_sleep_mark, which vcnsession.c reads when a session opens
# or closes.
xcrun clang "${TFLAGS[@]}" -I../vcncommon waittest.c ../vcncommon/vcnsession.c \
  ../vcncommon/vcndriver.c -framework CoreFoundation -framework IOKit \
  -o "${B}/waittest"
# Two plug-ins in one process, each with its own copy of the session code
# (stalelib.c built twice), and a made-up sleep: the other sees a session from
# before the sleep and opens anyway.
for l in a b; do
  xcrun clang "${TFLAGS[@]}" -dynamiclib -fvisibility=hidden -I../vcncommon \
    stalelib.c ../vcncommon/vcnsession.c -framework CoreFoundation \
    -framework IOKit -install_name @rpath/libstale-${l}.dylib \
    -o "${B}/libstale-${l}.dylib"
done
xcrun clang "${TFLAGS[@]}" -I../vcncommon staletest.c -o "${B}/staletest"
# The decoder sessions against a made-up driver: sessiontest.c stands in for
# vcncommon/vcndriver.c.
for c in av1 vp9; do
  xcrun clang "${TFLAGS[@]}" -DTEST_${(U)c} -I../vcncommon -I../vcn${c} \
    sessiontest.c ../vcn${c}/vcn${c}.c ../vcn${c}/${c}parse.c \
    ../vcncommon/vcnsession.c -framework CoreFoundation -framework CoreVideo \
    -framework IOKit -framework IOSurface -o "${B}/sessiontest-${c}"
done
# The JPEG plug-in's preparer and session against a made-up kext.
xcrun clang "${TFLAGS[@]}" -I../vcnjpeg jpegtest.c ../vcnjpeg/vcnjpeg.c \
  ../vcnjpeg/jpegprep.c -framework CoreFoundation -framework CoreVideo \
  -framework CoreGraphics -framework ImageIO -framework IOKit -o "${B}/jpegtest"
# The loader kext's decisions (vcnvtkext/allow_logic.hpp), in a normal program.
xcrun clang++ -std=c++17 "${TFLAGS[@]}" -I../vcnvtkext loadertest.cpp \
  -o "${B}/loadertest"
echo "built the tests in tests/${B}"
