# vcnenc — Cleanroom AMD VCN Hardware VideoToolbox Encoders

MIT-licensed cleanroom hardware H.264 (`H264VCNEncoder.bundle`) and HEVC
(`HEVCVCNEncoder.bundle`) encoder core and VideoToolbox plug-ins built on
`vcniokit`:

- **Native VCN presets**: Speed, Balance, Quality (`VCNPresetMode`).
- **>4096 px wide encode** on VCN 3.0 (up to 7680×4320 without a Metal compute
  width limit).
- **HEVC 10-bit Main10 (P010)** with `INPUT_FORMAT`/`OUTPUT_FORMAT` 10-bit
  packing, PQ/BT.2020 color volume, and slice/PPS Cb/Cr deblocking QP offsets.
- **H.264 LLRC CBR/1-frame VBV/HRD/no-filler** scheduled onto the VCN LLQ
  encode ring, with dynamic bitrate and framerate reconfiguration.
- **Double-buffered async in-flight queue** (2 slots) and automatic sleep/wake
  forced-IDR + session re-init recovery.

## Build & Host Tests

```sh
./vcnenc/build.sh
```
