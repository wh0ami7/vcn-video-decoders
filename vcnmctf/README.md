# vcnmctf

**Experimental, not used by the installed decoders.** Nothing in the installer, the DMG or
the AV1/VP9 plug-ins builds or calls this code, and it has not been run on a GPU: its tests
run against a made-up transport. Treat every value here as unverified until a GPU run says
otherwise.

A Metal motion-compensated temporal filter meant to run before `vcnenc`
(8x8 block matching, temporal blending, scene-cut detection). `vcnenc` has
no backend, so nothing feeds it.

`build.sh` builds the library and runs `vcnmctf_test`; like `vcnmetal`, the
tests take the CPU path and dispatch no Metal work.
