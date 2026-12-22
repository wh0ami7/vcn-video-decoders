#!/bin/zsh
# zsh is required: this is a macOS installer/build script. Google Shell
# Style permits a non-bash interpreter when the execution environment
# forces it (https://google.github.io/styleguide/shellguide.html).
#
# Builds and runs every decoder test that needs no GPU.
#
#   tests/run.sh            all of it
#   tests/run.sh --quick    fewer damaged copies per stream (about ten times
#                           faster)
#
# Nothing here opens the GPU, loads a kext or changes the system. The programs
# that do talk to the GPU are listed in tests/README.md and are run by hand.
# Exit status 0 = every test passed.
#
# MESA_DIR=<Mesa checkout> adds a check of the decode message blocks, the
# encoder's numbers and the unified-queue packets against Mesa's own headers
# (tests/gen_mesa_layout.py); LINUX_DIR=<Linux tree> adds vcniokit's ring
# commands against amdgpu_vcn.h. Without MESA_DIR that check is skipped.
set -u -o pipefail
cd "${0:A:h}"
rounds=300
[[ ${1:-} == --quick ]] && rounds=30
failed=()
passed=0
check() {  # check <name> <command...>
  local name=$1
  shift
  if "$@"; then
    echo "PASS ${name}"
    passed=$((passed + 1))
  else
    echo "FAIL ${name}"
    failed+=("${name}")
  fi
}

./build.sh > /dev/null || { echo "FAIL the tests do not build"; exit 1; }
./fetch_media.sh || { echo "FAIL no test media"; exit 1; }
B=build
PD=${B}/parsedigest

digests() {
  "${PD}" media/av1/*.ivf media/vp9/*.ivf > "${B}/digests.txt" || return 1
  diff expected-digests.txt "${B}/digests.txt"
}
check "valid streams are read as recorded" digests
invalid() { "${PD}" media/vp9-invalid/*.ivf > "${B}/invalid.txt"; }
check "libvpx's invalid streams are survived" invalid
damaged() {
  "${PD}" --mutate "${rounds}" media/av1/*.ivf media/vp9/*.ivf \
    > "${B}/damaged.txt"
}
check "${rounds} damaged copies of each stream are survived" damaged

av1state() {
  "${B}/av1state" media/av1/av1-1-b8-01-size-16x16.ivf > "${B}/av1state.txt" ||
    { cat "${B}/av1state.txt"; return 1; }
}
check "a refused AV1 sample leaves the parser consistent" av1state
keeptest() {
  "${B}/keeptest" > "${B}/keeptest.txt" ||
    { cat "${B}/keeptest.txt"; return 1; }
}
check "rebuild keep-list restores pictures on OOM" keeptest
vp9state() {
  "${B}/vp9state" media/vp9/vp90-2-05-resize.ivf > "${B}/vp9state.txt" ||
    { cat "${B}/vp9state.txt"; return 1; }
}
check "a refused VP9 header leaves the parser consistent" vp9state
colors() {
  "${B}/colortest" media/av1/av1-1-b8-01-size-16x16.ivf \
    > "${B}/colortest.txt" ||
    { cat "${B}/colortest.txt"; return 1; }
}
check "the pictures' colour: stream and container colour, HDR metadata, attachments" colors
plugins() {
  local c
  for c in av1 vp9 jpeg mpeg2 vc1 mpeg4; do
    "${B}/plugintest-${c}" > "${B}/plugintest-${c}.txt" ||
      { cat "${B}/plugintest-${c}.txt"; return 1; }
  done
}
check "the plug-ins' VideoToolbox side, with a stand-in decoder" plugins
pooltile() {
  "${B}/pooltiletest" > "${B}/pooltiletest.txt" ||
    { cat "${B}/pooltiletest.txt"; return 1; }
}
check "VT pool invariants, decoder properties, and AVIF tile decode" pooltile
jpeg_session() {
  "${B}/jpegtest" > "${B}/jpegtest.txt" ||
    { grep -v ^PASS "${B}/jpegtest.txt"; return 1; }
}
check "the JPEG plug-in's preparer and session, against a made-up kext" jpeg_session
legacyparse() {
  "${B}/legacyparse" > "${B}/legacyparse.txt" ||
    { cat "${B}/legacyparse.txt"; return 1; }
}
check "the MPEG-2, VC-1 and MPEG-4 parsers and messages, with made-up and \
damaged streams" legacyparse
layers() {
  "${B}/layertest" > "${B}/layertest.txt" ||
    { cat "${B}/layertest.txt"; return 1; }
}
check "the MPEG-2, VC-1 and MPEG-4 codec layers send the firmware only what it decodes" \
  layers
pick() {
  "${B}/legacypick" > "${B}/legacypick.txt" ||
    { cat "${B}/legacypick.txt"; return 1; }
}
check "VideoToolbox gives our MPEG-4 plug-in the streams it takes, and Apple's \
the rest" pick

lists() {
  ./check_lists.sh > "${B}/check_lists.txt" ||
    { cat "${B}/check_lists.txt"; return 1; }
}
check "installer/validated-builds.json agrees with the decoders' driver lists" \
  lists
check "only AMD's accelerator is taken" "${B}/acceltest"
check "a decode command that never finishes times out" "${B}/waittest"
stale() {
  "${B}/staletest" "${B}"/libstale-{a,b}.dylib > "${B}/staletest.txt" ||
    { cat "${B}/staletest.txt"; return 1; }
}
check "two plug-ins of one process: a session from before a sleep is seen, new ones open anyway" stale
check "the loader kext lets through only the listed plug-ins" "${B}/loadertest"
sessions() {
  "${B}/sessiontest-av1" media/av1/av1-1-b8-01-size-16x16.ivf \
    media/av1/av1-1-b8-05-mv.ivf > "${B}/sessiontest-av1.txt" &&
    "${B}/sessiontest-vp9" media/vp9/vp90-2-12-droppable_1.ivf \
      media/vp9-invalid/invalid-vp90-2-09-aq2.webm.ivf.s3984_r01-05_b6-.ivf \
      media/vp9/vp90-2-22-svc_1280x720_3.ivf \
      media/vp9/vp90-2-13-mv-with-scaling.ivf \
      > "${B}/sessiontest-vp9.txt" ||
    { cat "${B}/sessiontest-av1.txt" "${B}/sessiontest-vp9.txt" 2>/dev/null |
        grep -v ^PASS; return 1; }
}
check "decoder sessions release the driver once, also after failures and a \
stuck GPU; a sleep: decode on, rebuild at a key frame; hidden frames keep their \
picture; a VP9 reference more than 2x \
smaller is refused and a failed frame empties its slots (made-up driver)" sessions
check "sessiontest notices when those VP9 rules are broken (3 damaged builds)" ./mutants.sh
check "the installer engine refuses a volume that is not the running system, checks the snapshot it blesses and puts the root back when it is wrong, links the decoders for apps that also encode (made-up volume)" ./enginetest.sh
mesa_layout() {
  python3 -I ./gen_mesa_layout.py "${MESA_DIR}" .. "${B}/mesa_layout.c" \
    "${LINUX_DIR:-}" > /dev/null &&
    xcrun clang -std=c11 -Wall -Wextra -Werror -I.. "${B}/mesa_layout.c" \
      -o "${B}/mesa_layout" &&
    "${B}/mesa_layout" > "${B}/mesa_layout.txt" ||
    { grep -v '^note ' "${B}/mesa_layout.txt" 2>/dev/null; return 1; }
}
mesa_h264() {
  zsh ./mesa_h264.sh "${MESA_DIR}" > "${B}/mesa_h264.txt" 2>&1 ||
    { cat "${B}/mesa_h264.txt"; return 1; }
}
mesa_hevc() {
  zsh ./mesa_hevc.sh "${MESA_DIR}" > "${B}/mesa_hevc.txt" 2>&1 ||
    { cat "${B}/mesa_hevc.txt"; return 1; }
}
mesa_vcnenc() {
  zsh ./mesa_vcnenc.sh "${MESA_DIR}" > "${B}/mesa_vcnenc.txt" 2>&1 ||
    { cat "${B}/mesa_vcnenc.txt"; return 1; }
}
if [[ -n ${MESA_DIR:-} ]]; then
  check "the decode message blocks, the encoder's numbers and the unified-queue \
packets equal Mesa's headers${LINUX_DIR:+, the ring commands Linux's amdgpu_vcn.h}" mesa_layout
  check "the H.264 parameter sets and slice header template equal Mesa's, bit \
for bit" mesa_h264
  check "the HEVC VPS, SPS, PPS and slice header template equal Mesa's, bit \
for bit" mesa_hevc
  check "every IB the H.264 and HEVC encoder submits equals what Mesa's VCN 3 \
encoder code submits for the same stream, word for word" mesa_vcnenc
else
  echo "skip the message blocks against Mesa (set MESA_DIR to a Mesa checkout)"
fi

if (( ${#failed} )); then
  echo "FAILED: ${(j:, :)failed}"
  exit 1
fi
echo "all ${passed} tests passed"
