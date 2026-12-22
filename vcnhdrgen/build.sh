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
TFLAGS=(-arch x86_64 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wno-unused-function
  -Wno-deprecated-declarations -fsanitize=address,undefined
  -fno-sanitize-recover=undefined -mmacosx-version-min=13.0)
FW=(-framework Foundation -framework Metal -framework CoreVideo
    -framework CoreFoundation -framework IOSurface)

xcrun clang "${CFLAGS[@]}" -c vcnhdrgen.m -o "${B}/vcnhdrgen.o"
ar rcs "${B}/libvcnhdrgen.a" "${B}/vcnhdrgen.o"

xcrun clang "${TFLAGS[@]}" -I../vcnav1 vcnhdrgen_test.c vcnhdrgen.m   ../vcnav1/av1parse.c "${FW[@]}" -o "${B}/vcnhdrgen_test"
"${B}/vcnhdrgen_test"
echo "built ${B}/libvcnhdrgen.a and passed vcnhdrgen_test"
