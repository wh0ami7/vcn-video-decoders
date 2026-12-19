# vcnmetal

**Experimental, not used by the installed decoders.** Nothing in the installer, the DMG or
the AV1/VP9 plug-ins builds or calls this code, and it has not been run on a GPU: its tests
run against a made-up transport. Treat every value here as unverified until a GPU run says
otherwise.

Metal compute helpers for decoded NV12/P010 pictures: colour conversion to
BGRA, removing the widened pitch of portrait AV1 surfaces, and a luma hash
noise effect. The noise is not AV1 film grain synthesis; the decoders hand
AV1 grain parameters to the VCN, which applies them.

`build.sh` builds `libvcnmetal.a` and runs `vcnmetal_test`. The test buffers
have no IOSurface, so the tests take the CPU path; the Metal device is
created and the shaders compile, but no Metal work is dispatched.
