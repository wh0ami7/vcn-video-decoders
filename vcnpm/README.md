# vcnpm — Cleanroom Userspace VCN PowerPlay Client

Pure userspace AMD PowerPlay client for macOS x86_64 (`AMDRadeonX6000` /
`X5000` / `X4000`). Opens an `AMDAccelSharedUserClient` (type `6`) and an
`AMDAccelVideoContext` (type `3`), links them with `IOConnectAddClient`, and
issues CWDDE PowerPlay escapes (`0x2A` GPU accessibility, `0x53` PM request,
`0x34` client activate/deactivate) over selector `258` (`sendPMCommand`) — no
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
