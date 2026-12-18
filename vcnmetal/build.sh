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
FW=(-framework Foundation -framework Metal -framework CoreVideo
    -framework CoreFoundation -framework IOSurface)

xcrun clang "${CFLAGS[@]}" -c vcnmetal.m -o "${B}/vcnmetal.o"
ar rcs "${B}/libvcnmetal.a" "${B}/vcnmetal.o"

xcrun clang "${TFLAGS[@]}" vcnmetal_test.c vcnmetal.m "${FW[@]}"   -o "${B}/vcnmetal_test"
"${B}/vcnmetal_test"
echo "built ${B}/libvcnmetal.a and passed vcnmetal_test"
