# Tests that need no GPU

```bash
./tests/run.sh           # builds and runs all of them
./tests/run.sh --quick   # fewer damaged copies per stream
```

`tests/fetch_media.sh` (run by `run.sh`) downloads the public test streams into
`tests/media/` and checks each one against `tests/media-sha256.txt`: AV1 vectors
from the AOM test data, VP9 vectors from libvpx, and libvpx's damaged VP9
streams. Nothing here opens the GPU, loads a kext or installs anything. The
programs are built with the address and undefined-behaviour sanitizers.

| Program | What it checks |
|---|---|
| `parsedigest` | The AV1 and VP9 header parsers read every stream exactly as recorded in `expected-digests.txt`, survive libvpx's invalid streams, and survive thousands of copies damaged at random (`--mutate`) |
| `acceltest` | The rule that picks the accelerator handed to AMD's driver (only a codec whose name starts with "AMD"), then lists this machine's `IOAccelerator` services and says which one the decoders take. Read-only |
| `av1state` | A refused AV1 sample or frame header leaves the parser as it was: no frame from a half-written header, reference state restored, tile groups in order; more than 14 luma or 10 chroma film grain points are refused with the references unchanged; a sequence header cut short is refused and the stored one kept, a different valid one replaces it; across a change to a 10-bit sequence header the parser hands over the new depth with the reference still at 8 |
| `vp9state` | A refused VP9 frame header restores the parser state it changed (colour config, loop filter deltas, segmentation); a frame with no tile data is refused; a 65536 wide key frame with more than 64 tile columns is refused with the state unchanged; a frame whose profile does not match the stream's bit depth is refused |
| `colortest` | The colour of the pictures: the AV1 and VP9 parsers' colour fields, AV1's HDR_MDCV and HDR_CLL metadata OBUs (cut or unknown ones change nothing), AV1's HDR10+ (ITU-T T.35) OBU read without its trailing bits and kept only for the frame shown with it (on `media/av1/av1-1-b8-01-size-16x16.ivf`), and the pixel buffer attachments set from them, HDR10+ under CoreVideo's `HDR10PlusData` key (`vcncommon/vtcolor.h`): stream colour before container colour for AV1, the other way round for VP9, made-up CoreVideo names count as none, a missing value removes the attachment |
| `plugintest-av1`, `plugintest-vp9` | Each plug-in's VideoToolbox side, with the decoder session replaced by a stand-in: factory and session start, codec check, shown and dropped frames, a sample of only a hidden frame (its picture, no error), a missing reference (`kVTVideoDecoderReferenceMissingErr`), calls made from inside the output callback, invalidate, finalize from the output callback; AV1's `PropagatePerFrameHDRDisplayMetadata` (on until set, HDR10+ only on the frame that has it), which VP9 does not offer |
| `plugintest-jpeg` | The same checks for the JPEG plug-in (`vtjpeg/`) |
| `jpegtest` | The JPEG plug-in's preparer and session (`vcnjpeg/`) against a made-up VCNJpeg kext: what is accepted (baseline 4:2:0 and 4:2:2, Motion JPEG without its own Huffman tables gets the standard ones) and refused (progressive, 4:4:4, grey, CMYK, sizes past the buffer, a picture whose own headers disagree), and a stuck decoder refuses new sessions |
| `plugintest-mpeg2`, `plugintest-vc1`, `plugintest-mpeg4` | The same checks for the three plug-ins on `vcnlegacy/vtlegacy.h`; they have no hidden frames, so that case is one more shown frame |
| `legacyparse` | The MPEG-2, VC-1 and MPEG-4 parsers and the messages built from them: made-up streams come out as the right pictures, MPEG-1 and 4:2:2 are refused, the MPEG-2 and VC-1 codec blocks and the decode message equal, byte for byte, what Mesa sent to the same card on Linux; every prefix of every stream and thousands of damaged copies parse without reading outside the buffer |
| `layertest` | The MPEG-2, VC-1 and MPEG-4 codec layers on a stand-in session: a session from before a system sleep drops the pictures up to the next intra picture and reopens there, and the leading pictures of an open GOP after it are dropped too; MPEG-4 B-VOPs are refused (also one with TRD 0 when B-VOPs are allowed), the session size is aligned to 16; a VC-1 skipped frame sends nothing and shows the reference again; MPEG-2 field pictures are refused before any command, and with `VCNMPEG2_ALLOW_FIELDS=1` the two field pictures of a frame become one picture with two commands, numbered as `VCNMPEG2_FIELD` says |
| `legacypick` | Which decoder VideoToolbox gives an MPEG-4 stream, with the MPEG-4 plug-in registered as an installed copy is (on a stand-in session): Simple profile goes to ours; a stream whose VOL allows B-VOPs is refused by ours at session start and VideoToolbox goes on to Apple's AppleMP4V, which refuses it too; with ours unable to start, a Simple stream goes to AppleMP4V |
| `staletest` | Two plug-ins in one process (`stalelib.c` built twice, each with its own copy of `vcncommon/vcnsession.c`) and a made-up sleep: the other plug-in sees a session one of them opened before the sleep, and opens its own anyway |
| `waittest` | The wait for one decode command (`vcn_wait_command`) against a made-up driver: done, firmware error, driver error, and a command that never finishes, which must time out |
| `sessiontest-av1`, `sessiontest-vp9` | Both decoder sessions against a made-up driver: everything is released once and in Apple's order (DeleteContexts, FreeBitstreamBufferPool, DeleteDriver, AVD_DestroyAVDAccelerator, the service), also after each failed create step, after a stuck command and on a driver without the destroy export. With a second clip: a hidden frame sent alone keeps its picture for the plug-in, and a frame whose reference was never decoded is a reference failure. A made-up system sleep: a session from before it keeps decoding and replaces its driver objects at the next key frame that refreshes every reference; one that fails after the wake is rebuilt at once and drops frames up to a key frame; the old accelerator is closed without the driver's own teardown, in the background |
| `mutants.sh` | `sessiontest-vp9` fails on each of three damaged copies of `vcnvp9.c`: the 2x-smaller-reference check removed, the emptying of a failed frame's slots removed, and the check made to refuse a 2x reference |
| `enginetest.sh` | `installer/engine.sh` against a made-up system volume, its snapshots and stand-ins for diskutil, mount, bless and the rest (no root, the real volume is never touched): install and uninstall leave the Mac booting a new snapshot that holds what was asked, a volume that is not the system the Mac boots next is refused, a bad bless is undone; install links both bundles from `System/Volumes/macOS/System/Library/Video/Plug-Ins` (for apps that also encode) and leaves the links out beside something not ours, uninstall takes them away |
| `check_lists.sh` | Only the build the VCNJpeg kext's table was made from (`vcnjpegkext/kext/hwlibs_expect.hpp`) may have `"jpeg"` other than `false`. `installer/validated-builds.json` names the same drivers as `kValidatedDrivers` in `vcnav1/vcnav1.c`, `vcnvp9/vcnvp9.c` and `vcnlegacy/vcnlegacy.c` (the `"legacy"` column): a build marked usable must be in the C lists, a driver in the C lists must be marked usable, and one driver may not be usable for one build and `false` for another |

`vcnresolve/tests/run.sh [ffmpeg]` tests the DaVinci Resolve part: its Matroska/VP9 reader
(built-in cases, and files made with ffmpeg when it has libvpx-vp9), `loadcmd` on a universal
program, and `vcnresolve/install.sh` on a made-up Resolve in a temporary folder (no root).

The VCNJpeg kext has its own host tests: `KEXT_SDK=<folder> vcnjpegkext/build.sh tests`, then
`vcnjpegkext/tests/run.sh` (its commands, the door, when the block is powered; with `KDK=` and
`MESA_DIR=` also against Apple's and Mesa's own code). See `vcnjpegkext/README.md`.

## Programs that talk to the driver or the GPU

`tests/run.sh` never runs these. Run them by hand on a machine with the card,
one at a time, smallest clip first, after saving your work: a wrong message to
the video block can hang the GPU and the Mac then has to be reset.

| Program | Built by | Can hang the GPU | Armed by |
|---|---|---|---|
| `vcnav1/decode_ivf` | `vcnav1/build.sh` | yes | `VCNAV1_ALLOW_GPU=yes-i-know-it-can-hang` |
| `vcnvp9/decode_vp9` | `vcnvp9/build.sh` | yes | `VCNVP9_SESSION=vp9` and `VCNVP9_ALLOW_GPU=yes-i-know-it-can-hang` |
| `vtav1/vtav1test`, `vtvp9/vtvp9test` | `vcnav1/build.sh`, `vtvp9/build.sh` | yes | nothing: a decode run is armed |
| `vcnlegacy/decode_legacy`, `vcnlegacy/vtlegacytest` | `vcnlegacy/build.sh` | yes | `VCNLEGACY_ALLOW_GPU=yes-i-know-it-can-hang` (see `vcnlegacy/README.md`) |
| `vtjpeg/vtjpegtest` | `vtjpeg/build.sh` | yes (needs the VCNJpeg kext) | nothing: a decode run is armed |
| `vtjpeg/mkmjpeg422` | `vtjpeg/build.sh` | no: it only writes a Motion JPEG file | nothing |
| `vcnlegacy/vc1info` | `vcnlegacy/build.sh` | no: it only reads a VC-1 stream | nothing |
| `tools/vtchurn` | `vcnav1/build.sh` | yes | nothing: every session decodes |
| `tools/diag/selftest.py --gpu` | the decoders' integration test: every stream in `tests/media` on the GPU with the freshly built plug-ins, each required to be `BIT-EXACT` against a CPU decode (PyAV), the spatial-SVC stream `REFUSED` | yes | nothing; exit 3 when PyAV is missing |
| `tools/vtdiag` | `clang -O1 tools/vtdiag.c -framework VideoToolbox -framework CoreMedia -framework CoreVideo -framework CoreFoundation -o tools/vtdiag` | low: hardware H.264 and HEVC encodes (up to 7680x4320) and an AV1 decoder session; `-psnr10` adds a Main10 round trip | nothing; exit 2 when a path that is offered fails |
| `vcnav1/probe_ctx` | `vcnav1/build.sh` | low: it opens one AV1 context on the first VCN instance and decodes nothing | nothing |
| `tools/driveruuid` | `vcnav1/build.sh` | no: it only loads the driver's code to read its UUID | nothing |
| `tools/dryrun.py`, `tools/dryrun_vp9.py` | lldb scripts | the driver's own session setup goes out; our commands are stopped before the kernel | the scripts arm the program themselves |

`vtav1test` and `vtvp9test` take `-loop N` (the file N times in one session, a line
with the time after each pass) and `-renew` (a new session for every pass, in the
same process); with `-pace 30` across `pmset sleepnow` they make the sleep test.
They also take `-attach`: it prints the colour attachments of
the first picture (pixel format, primaries, transfer function, matrix, mastering
display, light level) and again whenever they change. `vtvp9test -color P,T,M`
gives the format description the colour a container would (the vpcC record and
the colour extensions, H.273 code points; `9,16,9` = BT.2020 PQ), as Safari
passes a WebM Colour element; `-hdr` adds a typical HDR10 mastering display and
light level. `vtav1test -sw` decodes in software only. `vtvp9test -dump <dir>` writes
every picture as `<dir>/f<N>_<W>x<H>.yuv` (tight I420), only with `SVC_TEST_GO=1` in the
environment, to compare pixels with a reference decoder.

### HDR test clips

FFmpeg makes the clips. Its libaom wrapper writes the colour of the sequence
header but no HDR metadata OBUs, so `vcnav1/av1hdr.py` adds an HDR_MDCV and an
HDR_CLL OBU to every temporal unit with a sequence header (P3 primaries, D65,
1000 / 0.005 cd/m2, MaxCLL 1000, MaxFALL 400):

```sh
SP=setparams=color_primaries=bt2020:color_trc=smpte2084:colorspace=bt2020nc:range=tv
ffmpeg -f lavfi -i testsrc2=size=1280x720:rate=30 -t 2 -vf $SP,format=yuv420p10le \
  -c:v libaom-av1 -cpu-used 8 -row-mt 1 -g 30 -f ivf av1-pq.ivf
python3 -I vcnav1/av1hdr.py av1-pq.ivf av1-hdr10.ivf
ffmpeg -f lavfi -i testsrc2=size=1280x720:rate=30 -t 2 -vf $SP,format=yuv420p10le \
  -c:v libvpx-vp9 -profile:v 2 -deadline realtime -cpu-used 8 -g 30 vp9-hdr10.webm
vtav1/vtav1test -load vtav1/build/AV1VCNDecoder.bundle av1-hdr10.ivf -n -attach \
  -id <decoder ID from list>
vtvp9/vtvp9test -load vtvp9/build/VP9VCNDecoder.bundle vp9-hdr10.webm -n -attach \
  -color 9,16,9 -hdr -id <decoder ID from list>
```

The setparams filter matters: without it FFmpeg 9.1 writes the matrix but leaves
the primaries and the transfer function unspecified. Expected for both clips:
`x420`, `ITU_R_2020`, `SMPTE_ST_2084_PQ`, `ITU_R_2020`, the 24 mastering display
bytes `33c286c4 1d4c0bb8 84d03e80 3d134042 00989680 00000032` and the light level
`03e80190`.

`tools/vtchurn -load vtav1/build/AV1VCNDecoder.bundle av1 clip.ivf -n 50`
opens 50 sessions in one process and prints the process's Mach ports and IOKit
user clients before, during and after; a session that leaks shows as growth
per session after the first.
