#!/bin/zsh
# zsh is required: this is a macOS installer/build script. Google Shell
# Style permits a non-bash interpreter when the execution environment
# forces it (https://google.github.io/styleguide/shellguide.html).
#
# Builds MPEG4VCNDecoder.bundle (MPEG-4 part 2, 'mp4v', on the VCN). Installs
# nothing. The MPEG-2, VC-1 and MPEG-4 plug-ins share one decoder session
# (vcnlegacy/vcnlegacy.c) and one VideoToolbox side (vcnlegacy/vtlegacy.h,
# included by the plug-in's own source file).
set -e
cd "${0:A:h}"
NAME=MPEG4VCNDecoder
CODEC=mpeg4
B=build/${NAME}.bundle
rm -rf "${B}"
mkdir -p "${B}/Contents/MacOS"
cp Info.plist "${B}/Contents/Info.plist"
clang -arch x86_64 -O2 -g -bundle -fvisibility=hidden -Wall -Wextra -Wno-unused-parameter -Wno-unused-function \
  -fstack-protector-strong -D_FORTIFY_SOURCE=2 -Wformat -Werror=format-security \
  -fno-strict-overflow \
  -Wno-four-char-constants -Wno-deprecated-declarations -mmacosx-version-min=13.0 \
  -I../vcncommon -I../vcnlegacy "${NAME}.c" "../vcn${CODEC}/vcn${CODEC}.c" \
  "../vcn${CODEC}/${CODEC}parse.c" ../vcnlegacy/vcnlegacy.c \
  ../vcncommon/vcndriver.c ../vcncommon/vcnsession.c \
  -framework CoreFoundation -framework CoreMedia -framework CoreVideo \
  -framework VideoToolbox -framework IOKit -framework IOSurface \
  -o "${B}/Contents/MacOS/${NAME}"
codesign -f -s - "${B}"
nm -gU "${B}/Contents/MacOS/${NAME}" | grep -i createinstance
echo "built ${B}"
