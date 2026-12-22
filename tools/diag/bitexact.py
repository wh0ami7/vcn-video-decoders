#!/usr/bin/env python3
"""Bit-exact check of the hardware H.264 and HEVC decoders against FFmpeg's (PyAV).

For each case, tools/vtbitexact encodes a clip with the hardware encoder, writes it as an Annex B stream,
decodes it with a hardware decoder required and writes one MD5 per picture; PyAV (FFmpeg's CPU decoder) decodes
the same stream and the two lists are compared picture by picture.

  bitexact.py [--only h264,hevc,10bit,5k,8k] [--frames N]

  BIT-EXACT  every picture equal to the CPU decode
  FAIL       a picture differed, or the hardware did not decode every picture
  REFUSED    the hardware decoder would not open the stream (no session); HEVC wider than 4096 needs
             vcnencodefix's widedec fix in the decoder service
Needs PyAV (python3 -m pip install av). It opens the GPU.
"""
from __future__ import annotations

import argparse
import hashlib
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TOOL = ROOT / "tools" / "vtbitexact"

CASES = [  # codec, width, height, 10-bit, tags
    ("h264", 1280, 720, False, "h264"),
    ("h264", 1920, 1080, False, "h264"),
    ("h264", 3840, 2160, False, "h264 4k"),
    ("hevc", 1280, 720, False, "hevc"),
    ("hevc", 1920, 1080, False, "hevc"),
    ("hevc", 3840, 2160, False, "hevc 4k"),
    ("hevc", 5120, 2880, False, "hevc 5k"),
    ("hevc", 7680, 4320, False, "hevc 8k"),
    ("hevc", 1280, 720, True, "hevc 10bit"),
    ("hevc", 3840, 2160, True, "hevc 10bit 4k"),
    ("hevc", 7680, 4320, True, "hevc 10bit 8k"),
]


def cpu_md5s(path, codec, w, h):
    import av  # type: ignore
    out = []
    with av.open(str(path), format=codec) as c:
        for fr in c.decode(video=0):
            ten = "10" in fr.format.name
            f = fr.reformat(format="yuv420p10le" if ten else "yuv420p")
            m = hashlib.md5()
            for i, pl in enumerate(f.planes):
                pw, ph = (w, h) if i == 0 else ((w + 1) // 2, (h + 1) // 2)
                row = pw * (2 if ten else 1)
                buf = bytes(pl)
                for y in range(ph):
                    m.update(buf[y * pl.line_size: y * pl.line_size + row])
            out.append(m.hexdigest())
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--only", default="")
    ap.add_argument("--frames", type=int, default=0, help="pictures per case (default 30, 10 above 4K)")
    args = ap.parse_args()
    if not TOOL.exists():
        sys.exit(f"{TOOL} is missing: run vcnav1/build.sh")
    only = [o for o in args.only.split(",") if o]
    rc = 0
    with tempfile.TemporaryDirectory(prefix="bitexact_") as td:
        for codec, w, h, ten, tags in CASES:
            if only and not all(any(o == t for t in tags.split()) for o in only):
                continue
            n = args.frames or (10 if w * h > 3840 * 2160 else 30)
            name = f"{codec.upper()} {w}x{h}{' 10-bit' if ten else ''}"
            bit, md5 = Path(td) / "s.bit", Path(td) / "s.md5"
            cmd = [str(TOOL), codec, str(w), str(h), str(n)] + (["-10"] if ten else []) + [str(bit), str(md5)]
            p = subprocess.run(cmd, capture_output=True, text=True, timeout=600)
            out = (p.stdout + p.stderr).strip()
            if "hardware decoder session" in out:
                print(f"  {'REFUSED':9}  {name}: no hardware decoder session ({out.splitlines()[-1]})")
                rc = rc or (2 if w <= 4096 else 0)
                continue
            if p.returncode:
                print(f"  {'FAIL':9}  {name}: {out.splitlines()[-1] if out else p.returncode}")
                rc = 2
                continue
            hw = md5.read_text().split()
            cpu = cpu_md5s(bit, codec, w, h)
            bad = [i for i, (a, b) in enumerate(zip(hw, cpu)) if a != b]
            if len(hw) != len(cpu) or bad or len(hw) != n:
                print(f"  {'FAIL':9}  {name}: hardware {len(hw)} pictures, CPU {len(cpu)}, "
                      f"differ at {bad[:8]}{'...' if len(bad) > 8 else ''}")
                rc = 2
            else:
                print(f"  {'BIT-EXACT':9}  {name}: {n} pictures equal to FFmpeg's decode "
                      f"({bit.stat().st_size // 1024} KiB stream)")
    return rc


if __name__ == "__main__":
    sys.exit(main())
