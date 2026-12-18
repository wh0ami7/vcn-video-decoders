#!/bin/zsh
# zsh is required: this is a macOS build script.
# Builds the cleanroom userspace PowerPlay client (vcnpm) and runs ASan/UBSan
# host unit tests (no GPU touched).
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

xcrun clang "${CFLAGS[@]}" vcnpm.c vcnpm_cli.c \
  -framework CoreFoundation -framework IOKit -o "${B}/vcnpm"
xcrun clang "${TFLAGS[@]}" vcnpm.c vcnpm_test.c \
  -framework CoreFoundation -framework IOKit -o "${B}/vcnpm_test"

"${B}/vcnpm_test"
"${B}/vcnpm" dryrun > "${B}/dryrun.txt"
echo "built ${B}/vcnpm and passed vcnpm_test"
