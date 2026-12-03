#!/bin/bash
# Builds the MPEG-2, VC-1 and MPEG-4 test tools. Nothing here is installed,
# and both programs refuse to touch the GPU unless
# VCNLEGACY_ALLOW_GPU=yes-i-know-it-can-hang is set.
#
#   decode_legacy  the codec layers the plug-ins use, fed a whole elementary
#                  stream, without VideoToolbox
#   vtlegacytest   the three plug-ins linked in and registered with
#                  VideoToolbox for this process only (or, with
#                  VTLEGACY_DECODER=installed, the installed ones)
#   vc1info        what a VC-1 stream holds (field-interlaced frames or not);
#                  no driver and no GPU
#
# mkfield.py (no build) writes an MPEG-2 stream of field pictures.
set -euo pipefail
cd "$(dirname "$0")"
CFLAGS=(
  -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-unused-function
  -Wno-four-char-constants -Wno-deprecated-declarations -arch x86_64
  -mmacosx-version-min=13.0
  -fstack-protector-strong -D_FORTIFY_SOURCE=2 -Wformat -Werror=format-security
  -fno-strict-overflow
  -I. -I../vcncommon -I../vcnmpeg2 -I../vcnvc1 -I../vcnmpeg4
)
# The three codec layers, from the same sources as the plug-ins.
LEGACY=(
  vcnlegacy.c ../vcnmpeg2/vcnmpeg2.c ../vcnmpeg2/mpeg2parse.c
  ../vcnvc1/vcnvc1.c ../vcnvc1/vc1parse.c ../vcnmpeg4/vcnmpeg4.c
  ../vcnmpeg4/mpeg4parse.c ../vcncommon/vcndriver.c ../vcncommon/vcnsession.c
)
clang "${CFLAGS[@]}" decode_legacy.c "${LEGACY[@]}" -o decode_legacy \
  -framework CoreFoundation -framework CoreVideo -framework IOKit \
  -framework IOSurface
# The linker warns that pointers in kBaseClass are not aligned: CoreMedia
# declares CMBaseClass with 4-byte packing, so the warning is expected.
clang "${CFLAGS[@]}" vtlegacytest.c ../vtmpeg2/MPEG2VCNDecoder.c \
  ../vtvc1/VC1VCNDecoder.c ../vtmpeg4/MPEG4VCNDecoder.c "${LEGACY[@]}" \
  -o vtlegacytest -framework CoreFoundation -framework CoreMedia \
  -framework CoreVideo -framework VideoToolbox -framework IOKit \
  -framework IOSurface 2>&1 |
  { grep -v -E "pointer not aligned in '_kBaseClass'|disabling chained fixups" || true; }
clang "${CFLAGS[@]}" vc1info.c ../vcnvc1/vc1parse.c -o vc1info
codesign -f -s - decode_legacy vtlegacytest vc1info 2> /dev/null
echo built
