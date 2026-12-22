#!/bin/zsh
# tests/mesa_vcnenc.sh <mesa dir> - every IB vcnenc/vcnenc.c submits for a set
# of H.264 streams (begin task, the encode task of each picture, destroy)
# against what Mesa's own VCN 3 encoder code submits for the same streams,
# word for word (tests/gen_mesa_vcnenc_oracle.py). Exit status 0 = all equal.
emulate -L zsh
setopt no_unset pipe_fail
HERE=${0:A:h}; ROOT=${HERE:h}; B=$HERE/build
MESA=${1:?mesa dir}
mkdir -p $B
python3 -I $HERE/gen_mesa_vcnenc_oracle.py $MESA $B/mesa_vcnenc_oracle.c > /dev/null || exit 1
COMMON=$(cd $MESA && git rev-parse --show-toplevel 2> /dev/null || print $MESA)/src/amd/common
xcrun clang -std=gnu11 -O1 -Wall -Werror -Wno-unused-function -Wno-unused-variable -I$COMMON \
  $B/mesa_vcnenc_oracle.c -o $B/mesa_vcnenc_oracle || exit 1
xcrun clang -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
  -I$ROOT/vcniokit -I$ROOT/vcnenc $ROOT/vcnenc/ib_dump.c $ROOT/vcnenc/vcnenc.c \
  $ROOT/vcnenc/vcnenc_h264.c $ROOT/vcnenc/vcnenc_hevc.c $ROOT/vcniokit/vcn_sched.c $ROOT/vcniokit/vcn_ib.c \
  $ROOT/vcniokit/vcniokit.c -framework CoreFoundation -framework IOKit -o $B/ib_dump || exit 1
fail=0 n=0
# codec tenBit w h fpsNum fpsDen rc target peak qpI qpP preset frames gop full hdr rt fwMinor ir
#   changeAt newTarget newPeak cb cr lfAcross
for s in "0 0 1920 1080 30 1 2 8000000 8000000 24 26 1 4 60 0 0 0 0 0 0 0 0 0 0 1" \
         "0 0 1920 1080 60 1 3 6000000 6000000 24 26 0 5 60 0 0 1 0 0 2 9000000 9000000 0 0 1" \
         "0 0 1280 720 30000 1001 1 4000000 6000000 22 25 2 6 3 1 0 0 0 0 0 0 0 0 0 1" \
         "0 0 3840 2160 60 1 1 40000000 60000000 24 26 2 3 60 0 1 0 0 0 0 0 0 0 0 1" \
         "0 0 1366 768 25 1 0 0 0 20 23 1 4 60 0 0 0 0 0 0 0 0 0 0 1" \
         "0 0 1920 1080 30 1 2 8000000 8000000 24 26 1 7 60 0 0 1 0 4 0 0 0 0 0 1" \
         "0 0 640 480 30 1 2 2000000 2000000 24 26 1 3 60 0 0 0 28 0 0 0 0 0 0 1" \
         "1 0 1920 1080 30 1 2 8000000 8000000 24 26 1 4 60 0 0 0 0 0 0 0 0 0 0 1" \
         "1 1 3840 2160 60 1 1 40000000 60000000 24 26 2 4 2 0 1 0 0 0 0 0 0 -2 3 1" \
         "1 1 5120 2880 30 1 3 20000000 20000000 24 26 0 3 60 0 1 1 0 0 2 30000000 30000000 0 0 1" \
         "1 0 1366 768 25 1 0 0 0 20 23 1 4 60 0 0 0 0 0 0 0 0 1 -1 0" \
         "1 0 1280 720 60 1 2 5000000 5000000 24 26 1 6 60 0 0 1 28 3 0 0 0 0 0 1" \
         "1 1 7680 4320 30 1 1 80000000 120000000 26 28 2 3 60 0 1 0 0 0 0 0 0 0 0 1" \
         "0 0 1920 1080 30 1 2 8000000 8000000 24 26 1 4 60 0 0 0 30 0 0 0 0 0 0 1" \
         "1 1 3840 2160 60 1 1 40000000 60000000 24 26 2 3 60 0 1 0 30 0 0 0 0 0 0 1"; do
  a=(${=s})
  addr=($($B/ib_dump addrs ${a[@]})) || { print "FAIL ours refused: $s"; fail=$((fail + 1)); continue; }
  # the oracle takes the stream with the level after gop, then the buffers
  bpe=$(( a[2] ? 2 : 1 ))
  o=(${a[1,14]} ${addr[8]} ${a[15,25]} ${addr[1,6]} ${addr[7]} 0x10000000 \
     $((0x10000000 + a[3] * bpe * a[4])) $((a[3] * bpe)) $((a[3] * bpe)))
  # fwMinor 0 is the firmware macOS loads, ENC 1.15 (vcnenc.c): Mesa's rule is
  # applied to that version, not to one it would read from a Linux kernel
  o[19]=$(( a[18] ? a[18] : 15 ))
  mine=$($B/ib_dump ibs ${a[@]}) || { print "FAIL ours refused: $s"; fail=$((fail + 1)); continue; }
  mesa=$($B/mesa_vcnenc_oracle ${o[@]}) || { print "FAIL Mesa refused: $s"; fail=$((fail + 1)); continue; }
  n=$((n + 1))
  if [[ $mine != $mesa ]]; then
    fail=$((fail + 1))
    print "FAIL differs from Mesa: $s"
    diff <(print -r -- $mesa) <(print -r -- $mine) | head -12
  fi
done
print "$n streams compared with Mesa's IBs, $fail differ"
(( fail == 0 ))
