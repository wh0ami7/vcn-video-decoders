# vcnpm — Cleanroom Userspace VCN PowerPlay Client

**Experimental, not used by the installed decoders.** Nothing in the installer, the DMG or
the AV1/VP9 plug-ins builds or calls this code, and it has not been run on a GPU: its tests
run against a made-up transport. Treat every value here as unverified until a GPU run says
otherwise.

Pure userspace AMD PowerPlay client for macOS x86_64 (`AMDRadeonX6000` /
`X5000` / `X4000`). Opens an `AMDAccelSharedUserClient` (type `6`) and an
`AMDAccelVideoContext` (type `3`), links them with `IOConnectAddClient`, and
issues CWDDE PowerPlay escapes (`0x2A` GPU accessibility, `0x53` PM request,
`0x34` client activate/deactivate, `0x10` temperature) over selector `258`
(`sendPMCommand`) — no
Lilu kext, no EFI edit, and no HWLibs UUID pinning.

## Build & Host Tests

```sh
./vcnpm/build.sh
```

`build.sh` compiles `vcnpm/build/vcnpm` and runs the ASan/UBSan unit test suite
(`vcnpm_test`, mock transport, no GPU touched).

## Usage

- Safe read-only commands:
  - `./vcnpm/build/vcnpm probe`
  - `./vcnpm/build/vcnpm dryrun`
- Live GPU clock floor (explicit opt-in required):
  - `VCNPM_ALLOW_GPU=yes-i-know-it-can-hang ./vcnpm/build/vcnpm hold --seconds 10`
  - `hold` refuses to start when it cannot read the GPU temperature (unless
    `--max-temp 0`), uses one fixed PowerPlay handle, and leaves a watcher
    process that releases the floor if `hold` dies without doing it.
  - `VCNPM_ALLOW_GPU=yes-i-know-it-can-hang ./vcnpm/build/vcnpm release`
    releases a floor a dead `hold` left.

The per-chip clock table covers Navi 21 and Navi 23 (from VCNEncodeFloor)
and Navi 10; Navi 22 has no entry until its levels are read from a card. No
PowerPlay escape returns the VCN DPM levels, so there is no live table.
