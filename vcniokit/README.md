# vcniokit — Cleanroom Direct IOKit VCN Transport & Scheduler

Reusable cleanroom userspace VCN transport foundation for macOS x86_64:

- `vcniokit_abi.h`: `AMDRadeonX6000` shared/video user-client ABI structs
  (`sVideoContextCreateInfo`, `sHardwareInfo`, `sIOSurfaceAccelIdInfo`) and
  AMD MIT-derived VCN 2.0/3.0 ring & unified-queue IB packet constants.
- `vcn_sched.{h,c}`: VCN 2.0/3.0 device capability table and VCN0/VCN1
  scheduler enforcing the silicon invariant that **AV1 and legacy decode stay
  strictly pinned to VCN0**, while VP9/HEVC/H.264/LLQ load-balance across
  VCN0 and VCN1, plus sleep/wake generation tracking.
- `vcn_ib.{h,c}`: Bounded dword writer for legacy 3-ring encode commands,
  unified-queue checksummed IB headers, and encode session create/destroy IBs.
- `vcniokit.{h,c}`: Direct IOKit transport (`shared=6`, `video=3`,
  `IOConnectAddClient`, PowerPlay escape `258`) with injectable mock transport
  and explicit opt-in guard `VCNIOKIT_ALLOW_GPU=yes-i-know-it-can-hang`.

## Build & Host Tests

```sh
./vcniokit/build.sh
```
