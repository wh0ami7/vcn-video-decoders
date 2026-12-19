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

## Build & Host Tests

```sh
./vcnenc/build.sh
```
