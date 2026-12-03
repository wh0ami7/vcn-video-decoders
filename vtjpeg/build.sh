#!/bin/zsh
# zsh is required: this is a macOS installer/build script. Google Shell
# Style permits a non-bash interpreter when the execution environment
# forces it (https://google.github.io/styleguide/shellguide.html).
#
# Builds JPEGVCNDecoder.bundle (VideoToolbox decoder plug-in for jpeg and dmb1
# on the JPEG block of the AMD VCN, through the VCNJpeg kext in ../vcnjpegkext),
# and the GPU test tools vtjpegtest and mkmjpeg422. Installs nothing.
set -e
cd "${0:A:h}"
B=build/JPEGVCNDecoder.bundle
rm -rf "${B}"
mkdir -p "${B}/Contents/MacOS"
cp Info.plist "${B}/Contents/Info.plist"
clang -arch x86_64 -O2 -g -bundle -fvisibility=hidden -Wall -Wextra -Wno-unused-parameter -Wno-unused-function \
  -fstack-protector-strong -D_FORTIFY_SOURCE=2 -Wformat -Werror=format-security \
  -fno-strict-overflow \
  -Wno-four-char-constants -Wno-deprecated-declarations -mmacosx-version-min=13.0 \
  -I../vcncommon -I../vcnjpeg JPEGVCNDecoder.c ../vcnjpeg/vcnjpeg.c ../vcnjpeg/jpegprep.c \
  -framework CoreFoundation -framework CoreMedia -framework CoreVideo \
  -framework VideoToolbox -framework IOKit -framework IOSurface \
  -o "${B}/Contents/MacOS/JPEGVCNDecoder"
codesign -f -s - "${B}"
nm -gU "${B}/Contents/MacOS/JPEGVCNDecoder" | grep -i createinstance
TF=(-arch x86_64 -O1 -g -Wall -Wextra -Wno-unused-parameter -Wno-four-char-constants
  -fstack-protector-strong -D_FORTIFY_SOURCE=2 -Wformat -Werror=format-security
  -fno-strict-overflow -Wno-deprecated-declarations -mmacosx-version-min=13.0)
# Motion JPEG through VideoToolbox, compared with FFmpeg: it can hang the GPU.
clang "${TF[@]}" vtjpegtest.c -framework CoreFoundation -framework CoreMedia \
  -framework CoreVideo -framework VideoToolbox -o vtjpegtest
# Motion JPEG sampled as webcams do (4:2:2, luma 2x1); CPU only.
clang "${TF[@]}" mkmjpeg422.c -o mkmjpeg422
codesign -f -s - vtjpegtest mkmjpeg422
echo "built ${B}, vtjpegtest and mkmjpeg422"
