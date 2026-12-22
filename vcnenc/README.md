# vcnenc — Cleanroom AMD VCN Hardware VideoToolbox Encoders

**Experimental, not used by the installed decoders.** Nothing in the installer, the DMG or
the AV1/VP9 plug-ins builds or calls this code, and it has not been run on a GPU: its tests
run against a made-up transport. Treat every value here as unverified until a GPU run says
otherwise.

The two bundles are created without a backend, so every session ends in
`kVTVideoEncoderNotAvailableNowErr`: they encode nothing. The installer does
not install them; installed by hand they register as hardware `avc1` and
`hvc1` encoders that always fail. The working hardware encoding fix is
VCNEncodeFix (`vcnencodefix/`), which patches Apple's own encoder.

What the code contains, all exercised only against a test backend:

- H.264 (`H264VCNEncoder.bundle`) and HEVC (`HEVCVCNEncoder.bundle`)
  VideoToolbox plug-ins over an encoder core built on `vcniokit`.
- VCN 2/3 encode IB packets with Mesa's parameter IDs
  (`RENCODE_V2_IB_PARAM_*`) and encoding-mode ops.
- Speed, Balance and Quality presets, widths over 4096, HEVC Main10 (P010)
  with PQ/BT.2020 colour volume, H.264 low-latency rate control, a two-slot
  in-flight queue and a sleep/wake re-init path.

### Checked against Mesa (host only, no GPU)

H.264 and HEVC (Main, Main10) are complete on the host side, and checked against Mesa's
own code with `MESA_DIR=<Mesa checkout> tests/run.sh`:

- **IBs, word for word** (`tests/mesa_vcnenc.sh`): the begin task (initialize,
  session init, rate control, encode latency), the encode task of every picture
  and the destroy task equal what Mesa's VCN 3 encoder (`radeon_vcn_enc_{1_2,
  2_0,3_0}.c`, its init chain resolved from Mesa's source per codec) submits for
  the same stream: 13 streams, H.264 and HEVC 8/10-bit, CBR, VBR, CQP, LLRC with a
  bitrate change mid-stream, 4K/5K/8K PQ BT.2020, odd sizes, rolling intra refresh,
  and firmware below 1.29 (the old per-picture rate control packet).
- **Headers, bit for bit** (`tests/mesa_h264.sh`): the SPS, PPS and the
  SLICE_HEADER template (`vcnenc_h264.c`) equal Mesa's `radeon_bs_h264_sps/_pps`
  and `radeon_enc_slice_header` for the same stream; HEVC's VPS, SPS, PPS and
  template (`vcnenc_hevc.c`, `tests/mesa_hevc.sh`, 49 headers) equal Mesa's
  `radeon_enc_write_vps/_sps_hevc/_pps_hevc` and `radeon_enc_slice_header_hevc`.
  The parameter sets open sessions in Apple's own H.264 and HEVC decoders
  (`vcnenc_test`).
- The stream is low latency by construction: I and P pictures only, one
  reference, `pic_order_cnt_type` 2, `max_num_reorder_frames` 0 (decoders
  output each picture at once); `ENCODE_LATENCY` 1 ms for real-time and LLRC
  sessions; optional rolling intra refresh (`intraRefreshFrames`) instead of
  periodic key frames.
- The plug-ins hand VideoToolbox `avcC` / `hvcC` samples: a format description
  made from the encoder's parameter sets, 4-byte length prefixes, P pictures
  marked not-sync.
- Size limits per codec are Linux's (`amdgpu` `nv.c`): H.264 encode 4096x4096,
  HEVC encode 8192x4352 on VCN 3 (4096x4096 on VCN 2); Navi 24 has no encoder.

Still missing: a real backend
(buffers are stand-in addresses, `vcnenc_buffers` lists them), and a GPU run.
`fwInterfaceMinor` (default 30) must be set to the firmware's real encode
interface version once it is known.

## Build & Host Tests

```sh
./vcnenc/build.sh
```
