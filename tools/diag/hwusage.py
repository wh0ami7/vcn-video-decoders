#!/usr/bin/env python3
"""Which hardware block of the GPU each video feature runs on, measured.

For every workload below, the AMD driver's own per-channel command counters
(ioreg, AMDRadeonX6000_AMDNavi21GraphicsAccelerator "PerformanceStatistics":
HWChannel VCN0Dec / VCN1Dec / VCN0Enc / VCN1Enc / VCN0EncLLQ / VCN1EncLLQ) are
sampled every 0.2 s while it runs, and the JPEG block's job count
(IOResources "VCNJpeg" Jobs, from VCNJpeg.kext) is read before and after. A
feature counts as on the GPU only when the block it should use moved.

The driver publishes per-interval samples, not totals: the numbers printed are
the sum of the non-zero samples seen, a lower bound of the commands sent.

  hwusage.py [--only NAME,...]
Needs PyAV (python3 -m pip install av) for the MPEG-2, MPEG-4 and JPEG streams
it makes. Every workload decodes or encodes on the GPU.
"""
from __future__ import annotations

import argparse
import io
import os
import re
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
MEDIA = ROOT / "tests" / "media"
ACCEL = "AMDRadeonX6000_AMDNavi21GraphicsAccelerator"
CHAN = re.compile(r'"HWChannel (VCN\d\w*) \| Commands Submitted"=(\d+)')


def ioreg(cls):
    return subprocess.run(["/usr/sbin/ioreg", "-l", "-w0", "-r", "-c", cls],
                          capture_output=True, text=True).stdout


def vcn_sample():
    out = ioreg(ACCEL)
    m = re.search(r'"PerformanceStatistics" = \{(.*?)\}', out)
    return {k: int(v) for k, v in CHAN.findall(m.group(1))} if m else {}


def jpeg_state():
    """(Jobs, PowerOns, block idle) of VCNJpeg.kext, or None without the kext."""
    m = re.search(r'"VCNJpeg" = \{([^}]*)\}', ioreg("IOResources"))
    if not m:
        return None
    d = m.group(1)
    jobs = re.search(r'"Jobs"=(\d+)', d)
    ons = re.search(r'"PowerOns"=(\d+)', d)
    return (int(jobs.group(1)) if jobs else 0, int(ons.group(1)) if ons else 0, "block off" in d)


def jpeg_jobs(settle=0.0):
    """The kext publishes Jobs when the block powers down after a decode: wait for that (up to settle s).
    Returns jobs + power-ons, so a decode that has not been published yet still counts."""
    end = time.time() + settle
    st = jpeg_state()
    while st and not st[2] and time.time() < end:
        time.sleep(0.5)
        st = jpeg_state()
    return None if st is None else st[0] + st[1]


def measure(cmd, env=None, timeout=300):
    """Runs cmd while sampling; returns (rc, output, {channel: commands}, jpeg jobs)."""
    seen, stop = {}, threading.Event()

    def poll():
        while not stop.is_set():
            for k, v in vcn_sample().items():
                if v:
                    seen[k] = seen.get(k, 0) + v
            stop.wait(0.2)

    j0 = jpeg_jobs()
    t = threading.Thread(target=poll)
    t.start()
    try:
        p = subprocess.run([str(c) for c in cmd], capture_output=True, text=True,
                           timeout=timeout, env={**os.environ, **(env or {})})
        rc, out = p.returncode, p.stdout + p.stderr
    except subprocess.TimeoutExpired:
        rc, out = 124, "timeout"
    time.sleep(1.2)  # the next sample still holds the last commands
    stop.set()
    t.join()
    j1 = jpeg_jobs(settle=15.0)
    return rc, out, seen, (None if j0 is None or j1 is None else j1 - j0)


def legacy_stream(td, codec):
    sys.path.insert(0, str(HERE))
    import legacy_ref  # needs PyAV
    # long enough to span several of the driver's sampling intervals
    data = (legacy_ref.encode_elementary("mpeg2video", 640, 480, 120, 2) if codec == "mpeg2"
            else legacy_ref.encode_elementary("mpeg4", 640, 480, 120, 0))
    p = Path(td) / f"t.{'m2v' if codec == 'mpeg2' else 'm4v'}"
    p.write_bytes(data)
    return p


def jpeg_clip(td, w=1920, h=1080, n=48):
    import av  # type: ignore
    import numpy as np
    buf = io.BytesIO()
    out = av.open(buf, "w", format="mjpeg")
    st = out.add_stream("mjpeg", rate=30)
    st.codec_context.width, st.codec_context.height, st.codec_context.pix_fmt = w, h, "yuvj420p"
    yy, xx = np.mgrid[0:h, 0:w]
    ref = bytearray()
    for i in range(n):
        img = np.stack([(xx + i * 4) % 256, yy % 256, ((xx + yy) // 2) % 256], -1).astype(np.uint8)
        f = av.VideoFrame.from_ndarray(img, format="rgb24").reformat(format="yuvj420p")
        for pk in st.encode(f):
            out.mux(pk)
    for pk in st.encode():
        out.mux(pk)
    out.close()
    clip = Path(td) / "t.mjpeg"
    clip.write_bytes(buf.getvalue())
    for fr in av.open(io.BytesIO(buf.getvalue()), format="mjpeg").decode(video=0):
        for k, (pw, ph) in enumerate([(w, h), (w // 2, h // 2), (w // 2, h // 2)]):
            pl = fr.planes[k]
            arr = np.frombuffer(bytes(pl), np.uint8).reshape(-1, pl.line_size)[:ph, :pw]
            ref += arr.tobytes()
    refp = Path(td) / "t.yuv"
    refp.write_bytes(bytes(ref))
    return clip, refp, w, h


def biggest(codec):
    d = MEDIA / codec
    files = sorted((p for p in d.glob("*.ivf")), key=lambda p: p.stat().st_size) if d.is_dir() else []
    return files[-1] if files else None


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--only", default="")
    args = ap.parse_args()
    only = {x for x in args.only.split(",") if x}
    allow = {"VCNLEGACY_ALLOW_GPU": "yes-i-know-it-can-hang"}
    results = []
    with tempfile.TemporaryDirectory(prefix="hwusage_") as td:
        av1, vp9 = biggest("av1"), biggest("vp9")
        work = []
        if av1:
            work.append(("AV1 decode", [ROOT / "vtav1/vtav1test", av1, "-n", "-loop", "20"], None, {"VCN0Dec"}))
        if vp9:
            work.append(("VP9 decode", [ROOT / "vtvp9/vtvp9test", vp9, "-n", "-loop", "10"], None, {"VCN0Dec", "VCN1Dec"}))
        for c in ("mpeg2", "mpeg4"):
            try:
                s = legacy_stream(td, c)
                work.append((f"{c.upper()} decode", [ROOT / "vcnlegacy/vtlegacytest", c, s, Path(td) / f"{c}.nv12"],
                             allow, {"VCN0Dec", "VCN1Dec"}))
            except Exception as e:  # no PyAV
                results.append((f"{c.upper()} decode", "SKIPPED", f"no stream: {e}"))
        try:
            clip, ref, w, h = jpeg_clip(td)
            work.append(("JPEG decode", [ROOT / "vtjpeg/vtjpegtest", "-system", clip, ref, w, h, "420"], None, {"JPEG"}))
        except Exception as e:
            results.append(("JPEG decode", "SKIPPED", f"no clip: {e}"))
        work.append(("H.264/HEVC encode + decode (vtdiag)", [ROOT / "tools/vtdiag", "-psnr10"], None,
                     {"VCN0Dec", "VCN1Dec", "VCN0Enc", "VCN1Enc", "VCN0EncLLQ", "VCN1EncLLQ"}))
        for name, cmd, env, want in work:
            if only and not any(o.lower() in name.lower() for o in only):
                continue
            rc, out, seen, jobs = measure(cmd, env)
            used = set(seen)
            if jobs:
                used.add("JPEG")
            ok = rc == 0 and bool(used & want)
            detail = ", ".join(f"{k} {v}" for k, v in sorted(seen.items())) or "no VCN commands seen"
            if jobs is not None and "JPEG" in want:
                detail += f"; JPEG block jobs and power-ons +{jobs}"
            if rc:
                detail += f"; rc={rc}: " + " | ".join(out.strip().splitlines()[-2:])
            results.append((name, "ON GPU" if ok else "NOT SEEN", detail))
    w = max(len(r[0]) for r in results)
    for name, verdict, detail in results:
        print(f"  {name:{w}}  {verdict:8}  {detail}")
    return 0 if all(r[1] in ("ON GPU", "SKIPPED") for r in results) else 2


if __name__ == "__main__":
    sys.exit(main())
