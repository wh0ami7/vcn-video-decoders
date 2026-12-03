#!/bin/zsh
# zsh is required: this is a macOS installer/build script. Google Shell
# Style permits a non-bash interpreter when the execution environment
# forces it (https://google.github.io/styleguide/shellguide.html).
# Builds the AV1 test tools: decode_ivf (VCN directly) and ../vtav1/vtav1test (through VideoToolbox),
# plus probe_ctx (asks the driver for one AV1 context, decodes nothing) and ../tools/driveruuid (prints
# the driver build). Installs nothing. decode_ivf refuses to touch the GPU unless VCNAV1_ALLOW_GPU is set.
set -e
cd "${0:A:h}"
CF=(-arch x86_64 -O1 -g -mmacosx-version-min=13.0 -Wall -Wextra -Wno-unused-parameter
  -fstack-protector-strong -D_FORTIFY_SOURCE=2 -Wformat -Werror=format-security
  -fno-strict-overflow -Wno-four-char-constants -Wno-deprecated-declarations
  -Wno-unused-function)
# -DVCN_DRYRUN_TOOLS adds the memory dump helpers tools/dryrun.py calls; the
# plug-in is built without them.
clang "${CF[@]}" -DVCN_DRYRUN_TOOLS -I../vcncommon av1parse.c vcnav1.c \
  ../vcncommon/vcndriver.c ../vcncommon/vcnsession.c decode_ivf.c \
  -framework IOKit -framework IOSurface -framework CoreFoundation -framework CoreVideo -o decode_ivf
clang "${CF[@]}" -I. -I../vcncommon ../vtav1/vtav1test.c av1parse.c \
  -framework CoreFoundation -framework CoreMedia -framework CoreVideo -framework VideoToolbox -o ../vtav1/vtav1test
clang "${CF[@]}" -I../vcncommon probe_ctx.c ../vcncommon/vcndriver.c \
  -framework CoreFoundation -framework IOKit -o probe_ctx
clang "${CF[@]}" -I../vcncommon ../tools/driveruuid.c ../vcncommon/vcndriver.c \
  -framework CoreFoundation -framework IOKit -o ../tools/driveruuid
# vtchurn opens many AV1 or VP9 sessions in one process and counts its ports and
# IOKit connections. Every session decodes: it can hang the GPU like vtav1test.
clang "${CF[@]}" ../tools/vtchurn.c -framework CoreFoundation -framework CoreMedia \
  -framework CoreVideo -framework VideoToolbox -o ../tools/vtchurn
codesign -f -s - decode_ivf ../vtav1/vtav1test probe_ctx ../tools/driveruuid ../tools/vtchurn
echo "built decode_ivf, probe_ctx, ../tools/driveruuid, ../tools/vtchurn and ../vtav1/vtav1test"
