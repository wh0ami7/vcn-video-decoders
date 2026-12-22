#!/bin/zsh
# tests/mesa_hevc.sh <mesa dir> - the HEVC headers vcnenc/vcnenc_hevc.c writes
# (VPS, SPS, PPS, the SLICE_HEADER packet) against Mesa's own writers for the
# same stream on VCN 3, bit for bit (tests/gen_mesa_hevc_oracle.py).
# Exit status 0 = all equal.
emulate -L zsh
setopt no_unset pipe_fail
HERE=${0:A:h}; ROOT=${HERE:h}; B=$HERE/build
MESA=${1:?mesa dir}
mkdir -p $B
python3 -I $HERE/gen_mesa_hevc_oracle.py $MESA $B/mesa_hevc_oracle.c > /dev/null || exit 1
COMMON=$(cd $MESA && git rev-parse --show-toplevel 2> /dev/null || print $MESA)/src/amd/common
xcrun clang -std=gnu11 -O1 -Wall -Werror -Wno-unused-function -Wno-unused-variable -I$COMMON \
  $B/mesa_hevc_oracle.c -o $B/mesa_hevc_oracle || exit 1
xcrun clang -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
  -I$ROOT/vcniokit $ROOT/vcnenc/hevc_dump.c $ROOT/vcnenc/vcnenc_hevc.c $ROOT/vcnenc/vcnenc_h264.c \
  -o $B/hevc_dump || exit 1
fail=0 n=0
run() {
  local a b
  a=$($B/mesa_hevc_oracle "$@") || { print "FAIL Mesa's writer refused: $*"; fail=$((fail + 1)); return; }
  b=$($B/hevc_dump "$@") || { print "FAIL ours refused: $*"; fail=$((fail + 1)); return; }
  n=$((n + 1))
  if [[ $a != $b ]]; then
    fail=$((fail + 1))
    print "FAIL differs from Mesa: $*"
    diff <(print -r -- $a) <(print -r -- $b) | head -8
  fi
}
# w h fpsNum fpsDen tenBit full prim trc mat level minCb sao cuQpDelta lfAcross cb cr
for s in "1920 1080 30 1 0 0 1 1 1 123 1 1 1 1 0 0" \
         "1280 720 60 1 0 1 1 1 1 120 1 1 0 0 0 0" \
         "3840 2160 60 1 1 0 9 16 9 153 1 1 1 1 -2 3" \
         "7680 4320 30 1 1 0 9 18 9 183 0 1 1 1 0 0" \
         "1366 768 30000 1001 0 0 6 6 6 120 1 0 1 1 1 -1" \
         "130 128 25 1 0 0 2 2 2 60 2 1 0 0 0 0" \
         "5120 2880 30 1 1 0 9 16 9 153 1 0 0 0 0 0"; do
  a=(${=s})
  for kind in vps sps pps slice-idr; do run $kind ${a[@]}; done
  for poc in 1 2 255; do run slice-p ${a[@]} $poc; done
done
print "$n headers compared with Mesa's, $fail differ"
(( fail == 0 ))
