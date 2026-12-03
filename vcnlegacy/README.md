# MPEG-2, VC-1 and MPEG-4 part 2 on the VCN (not in the installer)

Three more VideoToolbox decoder plug-ins for the same card:

| Plug-in | Codecs (`VTCodecType`) | Built by |
|---|---|---|
| `MPEG2VCNDecoder.bundle` | MPEG-2 video (`mp2v`) | `vtmpeg2/build.sh` |
| `VC1VCNDecoder.bundle` | VC-1 advanced, WMV3 simple/main (`vc-1`, `WVC1`, `WMV3`) | `vtvc1/build.sh` |
| `MPEG4VCNDecoder.bundle` | MPEG-4 part 2 Simple / Advanced Simple (`mp4v`) | `vtmpeg4/build.sh` |

**They are not in the installer, the DMG or the release workflow**, and the loader kext
does not list them. Copied into `/System/Library/Video/Plug-Ins` by hand they decode through
VideoToolbox on the GPU (see "Through VideoToolbox" below); wiring them into the installer is
left to it.

## How it works

Apple's driver has no VCN code for these codecs (its MPEG-2 and VC-1 classes build UVD
messages, and there is nothing for MPEG-4), but the VCN firmware it loads decodes all three.
Like the VP9 decoder, a session (`vcnlegacy.c`) keeps the driver's AV1 context for the
buffers and the submission and writes the decode message itself, laid out as Mesa does
for these codecs.

What made it work: no context buffer goes with the command. With one (ring command
`0x206`) the firmware skips the decode and reports nothing: no error, no feedback.
Mesa does not send it for these codecs either. Without it MPEG-2 decoded on the first
run. The firmware keeps the reference pictures in the DPB itself, so the session only
hands it the pictures in decoding order.

| Folder | What it is |
|---|---|
| `vcnlegacy/` | The shared session (`vcnlegacy.c`), the shared VideoToolbox side (`vtlegacy.h`, included by each plug-in's source file), a bit reader, and the GPU test tools |
| `vcnmpeg2/`, `vcnvc1/`, `vcnmpeg4/` | Each codec's parser, codec block and codec layer on top of the session |
| `vtmpeg2/`, `vtvc1/`, `vtmpeg4/` | The plug-ins: factory, codec check, `Info.plist` |

The session only runs on the driver builds in its own `kValidatedDrivers`
(`vcnlegacy.c`: the 26.7.2 / 26.7.3 driver, `1181E2CA…`), the `"legacy"` column of
`installer/validated-builds.json`. On any other driver the plug-in refuses and macOS uses
software.

## What decoded on the GPU

RX 6800 XT, Tahoe 26.7.3 (25G342), with `decode_legacy` (the plug-ins' codec layers fed a
whole elementary stream, without VideoToolbox), each frame compared with FFmpeg's software
decode:

| Clip | Frames | Result |
|---|---|---|
| VC-1 advanced 1440x576, I/P/B | 44 | 44/44 bit-exact |
| VC-1 advanced 1080i (frame interlaced) | 16 | 16/16 bit-exact |
| VC-1 advanced 1080i (field interlaced, 6 field frames) | 13 | 13/13 bit-exact |
| VC-1 with skipped frames | 40 | 40/40 bit-exact |
| WMV3 main profile 1280x720 | 48 | 48/48 bit-exact |
| MPEG-2 720x576, I/P/B | 36 | luma 61.3-65 dB, max difference 3 |
| MPEG-2 720x576, own non-symmetric matrices | 36 | 61.9-65 dB, max 3 |
| MPEG-2 1920x1080, I/P/B | 36 | 63-66 dB, max 3 |
| MPEG-2 interlaced, field DCT + alternate scan | 36 | 60.2-68 dB, max 3 |
| MPEG-2 I/P, alternate scan | 36 | 58.8-66 dB, max 3 |
| MPEG-4 ASP 640x480, I/P | 36 | 59.4-67 dB, max 3 |

MPEG-2 is not bit-exact against FFmpeg: the standard leaves the IDCT's rounding to the
decoder. The firmware wants the quantiser matrices in the order the stream sends them
(zigzag), whatever the picture's scan. Mesa's VA-API path on Linux sends the zigzag of the
transposed matrix (read in Mesa's source, and it matches a capture of what Mesa sent on
Linux). Sent that way here, the same clips come out at 45.7-48 dB with the default
matrices and 23-26 dB with custom ones. On Linux (CachyOS, Mesa 26.3.1, same card), Mesa's
driver with that table put in stream order gave the same numbers as here on all four
frame-picture clips (stock Mesa: 23-49 dB). Not reported to Mesa.

The field-interlaced VC-1 clip is `ticket3262_cut.vc1` (FFmpeg trac ticket 3262, cut with
`vc1info`). Each field goes as a command of its own into the same picture, with the same
codec block, as Mesa does.

### Through VideoToolbox

RX 6800 XT, Tahoe 26.7.3, 2026-11-24, with `vtlegacytest`: the three plug-ins linked in and
registered for the test process, then the same bundles copied into
`/System/Library/Video/Plug-Ins` and picked by VideoToolbox itself
(`VTLEGACY_DECODER=installed`). All 9 clips decoded with "hardware decoder: yes": MPEG-2
(5 clips) 58.8-65 dB, max difference 3, VC-1 and WMV3 bit-exact, MPEG-4 I/P 59-67 dB. Apple's MPEG-2 and MPEG-4 decoders on this Mac are software ones, so a
hardware session is ours. The field-interlaced VC-1 clip is bit-exact this way too (13/13,
in-process registration). macOS has to accept the bundles as for AV1 and VP9: that run had
VCNVTLoader listing them. `vcnvtkext/build.sh` lists only AV1 and VP9 unless the bundles
are given to it (`vcnvtkext/build.sh vtmpeg2/build/MPEG2VCNDecoder.bundle ...`); AMFIPass and
the boot-arg were not tried with them. Players (QuickTime, IINA) were not tried.

## What does not work

**MPEG-4 B-VOPs.** Every B-VOP sent so far stalls the video engine for about two seconds
(the firmware's own watchdog) and comes back undecoded, even with status 0 in the feedback.
Three in a row hung the Mac. Tried: Mesa's exact codec block (numbered picture indices,
empty VOP part), zero indices, the VOP fields filled in, the temporal distances (TRB/TRD),
B-VOPs with I or P references. None of them decoded a B. Mesa on Linux does not expose
MPEG-4 on this card at all (Mesa 26 has no MPEG-4 case on the VCN; the old code was behind
`VAAPI_MPEG4_ENABLED`), so there is no Linux reference yet.

So the MPEG-4 plug-in refuses B-VOPs before anything reaches the GPU:

- at session start it reads the VOL in the format description, when there is one; a
  stream that can carry B-VOPs (anything but Simple profile or `low_delay` 1) is refused,
  and VideoToolbox tries the next decoder. That is Apple's AppleMP4V, which takes plain
  Simple profile only (codecBadDataErr for Advanced Simple, interlaced or MPEG
  quantisation), so such a stream gets no VideoToolbox decoder and the player uses its own
  (`tests/legacypick.c` checks this);
- a B-VOP that still arrives fails the frame, and nothing is sent.

`VCNMPEG4_ALLOW_B=1` lifts both, for experiments only: each B-VOP can hang the engine. A
B-VOP whose TRD is 0 is never sent, not even then (direct mode divides by it): it fails as a
missing reference.

The VOL block and the decode block carry the size aligned to 16, as Mesa's
`radeon_create_decoder` does for MPEG-4 (1920x1080 goes out as 1920x1088); the pictures keep
the real size. The quantiser matrices always go in stream order (the transposed zigzag order
gave 23-27 dB on MPEG-2).

**MPEG-2 field pictures.** With a stream of them (`mkfield.py`) the luma of both fields
comes out right, but the firmware writes the chroma of each field as zeros, also with the
target described as two field planes (`VCNLEGACY_FIELD_LAYOUT=1`) and with other bottom
offsets (`VCNLEGACY_BOTTOM`). Mesa on Linux does not decode them on this card either. So
field pictures (`picture_structure` 1 and 2) are refused before the GPU and the session
fails with "MPEG-2 field pictures are not decoded on this GPU yet";
`VCNMPEG2_ALLOW_FIELDS=1` sends them, for experiments. Frame pictures of interlaced video
(field DCT, alternate scan) are not affected: they are in the table above.

## What has not run

- MPEG-1, H.263, MPEG-4 GMC, data partitioning and packed B-frames.
- Players (QuickTime, IINA, mpv) with the installed plug-ins.
- Any card other than the RX 6800 XT, and any macOS other than 26.7.3.

## Test tools

`vcnlegacy/build.sh` builds `decode_legacy`, `vtlegacytest` and `vc1info` here. The first
two only touch the GPU with `VCNLEGACY_ALLOW_GPU=yes-i-know-it-can-hang`. **Both can hang
the GPU.** `vc1info` needs neither the driver nor the GPU.

```bash
VCNLEGACY_ALLOW_GPU=yes-i-know-it-can-hang ./vcnlegacy/decode_legacy mpeg2 clip.m2v out.nv12
VCNLEGACY_ALLOW_GPU=yes-i-know-it-can-hang ./vcnlegacy/vtlegacytest vc1 clip.vc1 out.nv12
ffmpeg -i clip.m2v -f rawvideo -pix_fmt nv12 ref.nv12
```

- Streams: `.m2v`, `.m4v` (with its VOL header), `.vc1` (advanced profile with start
  codes), `.rcv` (VC-1 simple/main as FFmpeg's `vc1test` muxer writes it,
  `ffmpeg -i x.wmv -c:v copy -f vc1test x.rcv`).
- The output is NV12 in display order, so it compares frame by frame with FFmpeg's.
- `vtlegacytest` links the three plug-ins in and registers them with VideoToolbox for its
  own process only (`VTRegisterVideoDecoderWithInfo`, with the VTRating 400 of their
  `Info.plist`); nothing is installed. Without the switch it prints how it cut the stream
  into samples and stops. It puts both fields of an MPEG-2 frame in one sample, as an MP4
  or a transport stream does.
- `VTLEGACY_DECODER` picks the decoder its session gets. `ours` (the default) asks for our
  plug-in by its DecoderID, with hardware required. `system` registers it as an installed
  copy is and lets VideoToolbox choose: an MPEG-4 stream our plug-in refuses goes on to the
  next decoder. `apple` uses Apple's AppleMP4V with the hardware off and ours not
  registered: CPU only, no switch needed, a reference for the MPEG-4 runs. `installed`
  registers nothing and asks for nothing, as a player's session does: VideoToolbox picks
  among the plug-ins installed in `/System/Library/Video/Plug-Ins`. It prints whether ours
  is listed and, after the frames, whether the process loaded the installed bundle.
- `vc1info clip.vc1 16` says what a VC-1 advanced profile stream holds, with the plug-in's
  own parser: the size, the interlace flag, and for each frame its coding mode and type
  (`p` progressive, `f` frame-interlaced, `F` field-interlaced, then `P`/`B`/`I`/`b` for
  BI/`S` for skipped, and for a field-interlaced frame the type of its second field). Exit
  status 0 when the first 16 frames (all, without the number) include a field-interlaced
  one, 3 when they do not, 1 when the parser stops on an error. `vc1info clip.vc1 16
  cut.vc1` also writes those frames with their headers to `cut.vc1`, so FFmpeg and the GPU
  decode the same short clip. Anything before the first sequence header is skipped.
- `mkfield.py` writes an MPEG-2 stream of field pictures from raw yuv420p frames (FFmpeg's
  encoder only writes frame pictures):
  ```bash
  ffmpeg -f lavfi -i testsrc2=size=720x576:rate=25 -frames:v 8 -pix_fmt yuv420p -f rawvideo src.yuv
  python3 -I vcnlegacy/mkfield.py src.yuv 720 576 8 mpeg2-720x576-fields.m2v
  ```
- Switches for experiments (`decode_legacy` documents them): `VCNMPEG2_INDEX`,
  `VCNMPEG2_MATRIX`, `VCNMPEG2_FIELD`, `VCNMPEG2_ALLOW_FIELDS`, `VCNMPEG4_INDEX`,
  `VCNMPEG4_BLOCK`, `VCNMPEG4_CUT`, `VCNMPEG4_ALLOW_B`, `VCNLEGACY_DB_HEIGHT`,
  `VCNLEGACY_CLEAR_DPB`, `VCNLEGACY_FIELD_LAYOUT`, `VCNLEGACY_BOTTOM`, `VCNLEGACY_FILL`
  (with `VCNLEGACY_DEBUG=1`: which parts of the target the firmware wrote), and
  `VCNLEGACY_TIMEOUT_MS` (the time limit of one command, 1000 ms by default).

Run one clip at a time, smallest first, after saving your work.
