#!/bin/zsh
# zsh is required: this is a macOS build script.
set -euo pipefail
cd "${0:A:h}"
B=build
mkdir -p "${B}"

CFLAGS=(-arch x86_64 -O2 -g -bundle -fvisibility=hidden -Wall -Wextra -Werror
  -Wno-unused-parameter -Wno-deprecated-declarations -fstack-protector-strong
  -D_FORTIFY_SOURCE=2 -Wformat -Werror=format-security -fno-strict-overflow
  -mmacosx-version-min=13.0)
TFLAGS=(-arch x86_64 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter
  -Wno-deprecated-declarations -fsanitize=address,undefined
  -fno-sanitize-recover=undefined -mmacosx-version-min=13.0)
FW=(-framework CoreFoundation -framework CoreMedia -framework CoreVideo
    -framework VideoToolbox)

BUND="${B}/VCNMotionEstimator.bundle"
rm -rf "${BUND}"
mkdir -p "${BUND}/Contents/MacOS"
xcrun clang "${CFLAGS[@]}" vcnme.c "${FW[@]}"   -Wl,-undefined,dynamic_lookup   -o "${BUND}/Contents/MacOS/VCNMotionEstimator"
codesign -f -s - "${BUND}"
nm -gU "${BUND}/Contents/MacOS/VCNMotionEstimator" | grep -q VCNME_VTMotionEstimationProcessor_CreateInstance

xcrun clang "${TFLAGS[@]}" vcnme_test.c "${FW[@]}" -o "${B}/vcnme_test"   2> "${B}/test-build.txt" || { cat "${B}/test-build.txt" >&2; exit 1; }
grep -v -E "pointer not aligned in '_kVcnMeBaseClass'|disabling chained fixups"   "${B}/test-build.txt" >&2 || true
"${B}/vcnme_test"
echo "built ${BUND} and passed vcnme_test"
