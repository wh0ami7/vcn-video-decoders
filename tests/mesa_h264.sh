#!/bin/zsh
# tests/mesa_h264.sh <mesa dir> - the H.264 headers vcnenc/vcnenc_h264.c writes
# (sequence and picture parameter sets, the SLICE_HEADER packet) against
# Mesa's own writers for the same stream, bit for bit
# (tests/gen_mesa_h264_oracle.py). Exit status 0 = all equal.
emulate -L zsh
setopt no_unset pipe_fail
HERE=${0:A:h}; ROOT=${HERE:h}; B=$HERE/build
mkdir -p $B
python3 -I $HERE/gen_mesa_h264_oracle.py ${1:?mesa dir} $B/mesa_h264_oracle.c > /dev/null || exit 1
xcrun clang -std=c11 -O1 -Wall -Wno-unused-function -Wno-unused-variable \
  $B/mesa_h264_oracle.c -o $B/mesa_h264_oracle || exit 1
xcrun clang -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
  -I$ROOT/vcniokit $ROOT/vcnenc/h264_dump.c $ROOT/vcnenc/vcnenc_h264.c \
  -o $B/h264_dump || exit 1
fail=0 n=0
run() {
  local a b
  a=$($B/mesa_h264_oracle "$@") || { print "FAIL Mesa's writer refused: $*"; fail=$((fail + 1)); return; }
  b=$($B/h264_dump "$@") || { print "FAIL ours refused: $*"; fail=$((fail + 1)); return; }
  n=$((n + 1))
  if [[ $a != $b ]]; then
    fail=$((fail + 1))
    print "FAIL differs from Mesa: $*"
    diff <(print -r -- $a) <(print -r -- $b) | head -8
  fi
}
# sps: width height fpsNum fpsDen fullRange primaries transfer matrix level
for a in "1920 1080 30 1 0 1 1 1 40" "1280 720 60 1 1 1 1 1 32" \
         "3840 2160 60000 1001 0 9 16 9 51" "720 480 30000 1001 0 6 6 6 30" \
         "64 64 1 1 0 2 2 2 10" "4096 2304 30 1 0 1 13 1 51" "1366 768 25 1 0 1 1 1 31"; do
  run sps ${=a}
done
for c in 0 1; do run pps $c; done
# slice: idr frameNum idrPicId cabac
for a in "1 0 0 1" "1 0 1 1" "1 0 65535 1" "0 1 0 1" "0 255 0 1" "0 17 0 0" "1 0 7 0"; do
  run slice ${=a}
done
print "$n headers compared with Mesa's, $fail differ"
(( fail == 0 ))
