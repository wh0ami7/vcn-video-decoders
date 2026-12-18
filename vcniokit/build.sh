#!/bin/zsh
# zsh is required: this is a macOS build script.
# Builds libvcniokit.a and runs ASan/UBSan host unit tests (no GPU touched).
set -euo pipefail
cd "${0:A:h}"
B=build
mkdir -p "${B}"

CFLAGS=(-arch x86_64 -O2 -g -Wall -Wextra -Werror
  -fstack-protector-strong -D_FORTIFY_SOURCE=2 -Wformat -Werror=format-security
  -fno-strict-overflow -mmacosx-version-min=13.0)
TFLAGS=(-arch x86_64 -O1 -g -Wall -Wextra -Werror
  -fsanitize=address,undefined -fno-sanitize-recover=undefined
  -mmacosx-version-min=13.0)

for src in vcn_sched vcn_ib vcniokit; do
  xcrun clang "${CFLAGS[@]}" -c "${src}.c" -o "${B}/${src}.o"
done
ar rcs "${B}/libvcniokit.a" "${B}/vcn_sched.o" "${B}/vcn_ib.o" "${B}/vcniokit.o"

xcrun clang "${TFLAGS[@]}" vcn_sched.c vcn_ib.c vcniokit.c vcniokit_test.c \
  -framework CoreFoundation -framework IOKit -o "${B}/vcniokit_test"

"${B}/vcniokit_test"
echo "built ${B}/libvcniokit.a and passed vcniokit_test"
