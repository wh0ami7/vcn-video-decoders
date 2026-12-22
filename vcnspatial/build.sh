#!/bin/zsh
# zsh is required: this is a macOS build script.
set -euo pipefail
cd "${0:A:h}"
B=build
mkdir -p "${B}"

CFLAGS=(-arch x86_64 -O2 -g -Wall -Wextra -Werror -Wno-unused-parameter
  -Wno-deprecated-declarations -fstack-protector-strong -D_FORTIFY_SOURCE=2
  -Wformat -Werror=format-security -fno-strict-overflow
  -mmacosx-version-min=13.0)
TFLAGS=(-arch x86_64 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter
  -Wno-deprecated-declarations -fsanitize=address,undefined
  -fno-sanitize-recover=undefined -mmacosx-version-min=13.0)
CORE=(../vcnenc/vcnenc.c ../vcnenc/vcnenc_h264.c ../vcnenc/vcnenc_hevc.c ../vcniokit/vcn_sched.c ../vcniokit/vcn_ib.c
      ../vcniokit/vcniokit.c)
FW=(-framework CoreFoundation -framework IOKit)

xcrun clang "${CFLAGS[@]}" -I../vcnenc -I../vcniokit -c vcnspatial.c   -o "${B}/vcnspatial.o"
ar rcs "${B}/libvcnspatial.a" "${B}/vcnspatial.o"

xcrun clang "${TFLAGS[@]}" -I../vcnenc -I../vcniokit vcnspatial_test.c   vcnspatial.c "${CORE[@]}" "${FW[@]}" -o "${B}/vcnspatial_test"
"${B}/vcnspatial_test"
echo "built ${B}/libvcnspatial.a and passed vcnspatial_test"
