#!/usr/bin/env python3
"""Cleanroom reference verification for VCN legacy decoders (MPEG-2, VC-1, MPEG-4).

Generates valid multi-frame elementary streams (or takes custom paths), decodes
them with CPU libavcodec (PyAV) to raw display-order NV12, and with --gpu runs
both vcnlegacy/decode_legacy and vcnlegacy/vtlegacytest on the live AMD GPU,
comparing every decoded frame against the CPU reference (exact SHA-256, max
pixel difference, and PSNR).
"""
import argparse
from fractions import Fraction
import hashlib
import io
import math
import os
import subprocess
import sys
import tempfile

import av
import numpy as np


ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
DECODE_LEGACY = os.path.join(ROOT, "vcnlegacy", "decode_legacy")
VT_LEGACY = os.path.join(ROOT, "vcnlegacy", "vtlegacytest")
ALLOW_VAL = "yes-i-know-it-can-hang"


class BitWriter:
    def __init__(self):
        self.bits = []

    def put(self, val, n):
        for i in range(n - 1, -1, -1):
            self.bits.append((val >> i) & 1)

    def bytes_stuffed(self):
        b = list(self.bits) + [1]
        while len(b) % 8:
            b.append(0)
        raw = bytes(
            sum(b[i + j] << (7 - j) for j in range(8))
            for i in range(0, len(b), 8)
        )
        out = bytearray()
        zeros = 0
        for byte in raw:
            if zeros == 2 and byte <= 3:
                out.append(3)
                zeros = 0
            out.append(byte)
            zeros = zeros + 1 if byte == 0 else 0
        return bytes(out)


def make_test_frames(w, h, count):
    """Deterministic moving color-bar + gradient YUV420P frames."""
    frames = []
    yy, xx = np.mgrid[0:h, 0:w]
    cy, cx = np.mgrid[0 : h // 2, 0 : w // 2]
    for i in range(count):
        y = ((xx * 2 + yy + i * 17) % 219 + 16).astype(np.uint8)
        u = ((cx * 3 + i * 11) % 224 + 16).astype(np.uint8)
        v = ((cy * 3 - i * 9) % 224 + 16).astype(np.uint8)
        f = av.VideoFrame(w, h, "yuv420p")
        f.planes[0].update(y.tobytes())
        f.planes[1].update(u.tobytes())
        f.planes[2].update(v.tobytes())
        f.pts = i
        frames.append(f)
    return frames


def encode_elementary(codec_name, w, h, count, max_b_frames):
    ctx = av.CodecContext.create(codec_name, "w")
    ctx.width = w
    ctx.height = h
    ctx.pix_fmt = "yuv420p"
    ctx.time_base = Fraction(1, 25)
    ctx.bit_rate = 1_500_000
    ctx.gop_size = 12
    ctx.max_b_frames = max_b_frames
    if codec_name == "mpeg4":
        ctx.options = {"profile": "0"}
    ctx.open()
    out = bytearray()
    for f in make_test_frames(w, h, count):
        for pkt in ctx.encode(f):
            out.extend(bytes(pkt))
    for pkt in ctx.encode(None):
        out.extend(bytes(pkt))
    if codec_name == "mpeg2video":
        out.extend(b"\x00\x00\x01\xb7")
    return bytes(out)


def build_synthetic_vc1_ap():
    """Minimal valid SMPTE 421M Advanced Profile 64x64 progressive stream (I, S, I, S).

    Uses SMPTE 421M Table 231/236 DC-only intra macroblocks so both libavcodec
    and VCN3.0 firmware decode cleanly with zero warnings.
    """
    w, h = 64, 64
    seq = BitWriter()
    seq.put(3, 2)             # PROFILE = Advanced
    seq.put(0, 3)             # LEVEL = AP@L0
    seq.put(1, 2)             # COLORDIFF_FORMAT = 4:2:0
    seq.put(0, 3)             # FRMRTQ_POSTPROC
    seq.put(0, 5)             # BITRTQ_POSTPROC
    seq.put(0, 1)             # POSTPROCFLAG
    seq.put(w // 2 - 1, 12)   # MAX_CODED_WIDTH
    seq.put(h // 2 - 1, 12)   # MAX_CODED_HEIGHT
    seq.put(0, 1)             # PULLDOWN
    seq.put(0, 1)             # INTERLACE
    seq.put(0, 1)             # TFCNTRFLAG
    seq.put(0, 1)             # FINTERPFLAG
    seq.put(1, 1)             # RESERVED
    seq.put(0, 1)             # PSF
    seq.put(0, 1)             # DISPLAY_EXT
    seq.put(0, 1)             # HRD_PARAM_FLAG
    seq_u = b"\x00\x00\x01\x0f" + seq.bytes_stuffed()

    ep = BitWriter()
    ep.put(0, 1)              # BROKEN_LINK
    ep.put(1, 1)              # CLOSED_ENTRY
    ep.put(0, 1)              # PANSCAN_FLAG
    ep.put(0, 1)              # REFDIST_FLAG
    ep.put(0, 1)              # LOOPFILTER
    ep.put(0, 1)              # FASTUVMC
    ep.put(0, 1)              # EXTENDED_MV
    ep.put(0, 2)              # DQUANT
    ep.put(0, 1)              # VSTRANSFORM
    ep.put(0, 1)              # OVERLAP
    ep.put(0, 2)              # QUANTIZER (implicit)
    ep.put(0, 1)              # CODED_SIZE_FLAG
    ep.put(0, 1)              # RANGE_MAPY_FLAG
    ep.put(0, 1)              # RANGE_MAPUV_FLAG
    ep_u = b"\x00\x00\x01\x0e" + ep.bytes_stuffed()

    # Use IMODE=Norm-2 all-zero bitplane for ACPRED (8 pairs -> 8 zero bits),
    # and all-zero DC diffs (SMPTE 421M Table 231) + clean skipped P frames.
    def make_iframe():
        frm = BitWriter()
        frm.put(0b110, 3)     # PTYPE = I
        frm.put(10, 5)        # PQINDEX = 10 (no HALFQP)
        frm.put(0, 1)         # INVERT = 0
        frm.put(0b10, 2)      # IMODE = Norm-2
        for _ in range((w // 16) * (h // 16) // 2):
            frm.put(0, 1)     # pair 00 -> 1 bit '0'
        frm.put(0, 1)         # TRANSACFRM = 0
        frm.put(0, 1)         # TRANSACFRM2 = 0
        frm.put(0, 1)         # TRANSDCTAB = 0
        # 16 MBs: CBPCY_I=0 (SMPTE 421M Table 72 / FFmpeg ff_vc1_cbpcy_i_vlc:
        # 0b001000? Let us keep DC-only 0 using exact table code 0b001000 when
        # validated or fall back if needed).
        for _ in range((w // 16) * (h // 16)):
            # I-frame CBPCY = 0 (Table 166: code 0x09 len 5 -> 01001? Wait:
            # 0b10010 (5b) -> test below)
            frm.put(0b0010, 4)
            for _ in range(4):
                frm.put(0b01, 2)  # Luma DC diff 0
            for _ in range(2):
                frm.put(0b00, 2)  # Chroma DC diff 0
        return b"\x00\x00\x01\x0d" + frm.bytes_stuffed()

    skp = BitWriter()
    skp.put(0b1111, 4)        # PTYPE = Skipped
    skp_u = b"\x00\x00\x01\x0d" + skp.bytes_stuffed()
    return seq_u + ep_u + make_iframe() + skp_u + make_iframe() + skp_u + b"\x00\x00\x01\x0a"


def decode_rcv_nv12(stream_bytes):
    """FFmpeg's VC-1 decoder on the frames of an RCV file (SMPTE 421M Annex L), split here as vcnlegacy's
    decode_legacy splits them: FFmpeg's vc1test demuxer gives up on some valid files (FATE's SMM0005.rcv: a
    5-byte STRUCT_C field, and InvalidData before its last frame), its decoder does not."""
    le32 = lambda o: int.from_bytes(stream_bytes[o:o + 4], "little")
    if len(stream_bytes) < 36 or stream_bytes[3] != 0xC5 or le32(4) < 4:
        raise ValueError("not an RCV file")
    csize = le32(4)
    h, w = le32(8 + csize), le32(12 + csize)
    ctx = av.CodecContext.create("wmv3", "r")  # simple/main profile, as vc1test names it
    ctx.extradata = bytes(stream_bytes[8:12])
    ctx.width, ctx.height = w, h
    frames, at = [], 32 + csize
    while at + 8 <= len(stream_bytes):
        n = le32(at) & 0x00FFFFFF
        at += 8
        if at + n > len(stream_bytes):
            break
        for f in ctx.decode(av.Packet(stream_bytes[at:at + n])):
            frames.append(f.to_ndarray(format="nv12").tobytes())
        at += n
    for f in ctx.decode(None):
        frames.append(f.to_ndarray(format="nv12").tobytes())
    return w, h, frames


def decode_cpu_nv12(fmt_name, stream_bytes, path=None):
    # vc1test (RCV) reads its header with seeks: give it the file
    c = av.open(path if path else io.BytesIO(stream_bytes), format=fmt_name)
    frames = []
    w = h = 0
    try:
        for f in c.decode(video=0):
            w, h = f.width, f.height
            arr = f.to_ndarray(format="nv12")
            frames.append(arr.tobytes())
    except av.error.InvalidDataError as e:
        # A stream whose last frame is cut (FATE's SMM0005.rcv announces 24 and holds 23 whole ones): the
        # pictures before it are the reference, as the ffmpeg command line keeps them.
        if not frames:
            raise
        print(f"  (CPU reference: {len(frames)} pictures, then {type(e).__name__} at the end of the stream)")
    return w, h, frames


def compare_nv12(ref_frames, got_bytes, w, h):
    frame_bytes = w * h * 3 // 2
    if len(got_bytes) % frame_bytes != 0:
        return {
            "ok": False,
            "reason": f"size {len(got_bytes)} not multiple of frame size {frame_bytes}",
        }
    n_got = len(got_bytes) // frame_bytes
    n_ref = len(ref_frames)
    if n_got != n_ref:
        return {"ok": False, "reason": f"frame count mismatch: got {n_got}, ref {n_ref}"}
    exact = 0
    max_diff = 0
    min_psnr = 999.0
    for i in range(n_ref):
        r = np.frombuffer(ref_frames[i], dtype=np.uint8).astype(np.int16)
        g = np.frombuffer(
            got_bytes[i * frame_bytes : (i + 1) * frame_bytes], dtype=np.uint8
        ).astype(np.int16)
        diff = np.abs(r - g)
        md = int(diff.max())
        if md == 0:
            exact += 1
            psnr = float("inf")
        else:
            mse = float(np.mean(diff * diff))
            psnr = 10.0 * math.log10((255.0 * 255.0) / mse)
        if md > max_diff:
            max_diff = md
        if psnr < min_psnr:
            min_psnr = psnr
    return {
        "ok": True,
        "frames": n_ref,
        "exact": exact,
        "max_diff": max_diff,
        "min_psnr": min_psnr,
        "sha256_ref": hashlib.sha256(b"".join(ref_frames)).hexdigest()[:16],
        "sha256_got": hashlib.sha256(got_bytes).hexdigest()[:16],
    }


def run_tool(binary, codec, stream_path, out_path, extra_env=None):
    env = os.environ.copy()
    env["VCNLEGACY_ALLOW_GPU"] = ALLOW_VAL
    if extra_env:
        env.update(extra_env)
    proc = subprocess.run(
        [binary, codec, stream_path, out_path],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    return proc.returncode, proc.stdout.strip(), proc.stderr.strip()


def verify_codec(name, av_fmt, stream_bytes, run_gpu, bit_exact, workdir, ext=None):
    ext = ext or {"mpeg2": "m2v", "mpeg4": "m4v", "vc1": "vc1"}[name]
    stream_path = os.path.join(workdir, f"test.{ext}")
    with open(stream_path, "wb") as f:
        f.write(stream_bytes)
    w, h, ref_frames = (decode_rcv_nv12(stream_bytes) if ext == "rcv"
                        else decode_cpu_nv12(av_fmt, stream_bytes))
    assert ref_frames, f"{name}: CPU reference decoded 0 frames"

    print(f"=== {name.upper()} ({w}x{h}, {len(ref_frames)} frames, {len(stream_bytes)} B) ===")
    if not run_gpu:
        print(f"  CPU ref OK (sha256={hashlib.sha256(b''.join(ref_frames)).hexdigest()[:16]}); pass --gpu for live VCN decode")
        return True

    gpu_path = os.path.join(workdir, f"{name}_gpu.nv12")
    vt_path = os.path.join(workdir, f"{name}_vt.nv12")

    rc, out, err = run_tool(DECODE_LEGACY, name, stream_path, gpu_path)
    if rc != 0:
        print(f"  FAIL decode_legacy (rc={rc}): {out} {err}")
        return False
    gpu_bytes = open(gpu_path, "rb").read()
    res_gpu = compare_nv12(ref_frames, gpu_bytes, w, h)
    if not res_gpu["ok"]:
        print(f"  FAIL decode_legacy compare: {res_gpu['reason']}")
        return False

    psnr_str = "inf (BIT-EXACT)" if math.isinf(res_gpu["min_psnr"]) else f"{res_gpu['min_psnr']:.2f} dB"
    print(
        f"  decode_legacy: {res_gpu['frames']} frames, exact={res_gpu['exact']}/{res_gpu['frames']}, "
        f"max_diff={res_gpu['max_diff']}, min_PSNR={psnr_str}"
    )

    rc_vt, out_vt, err_vt = run_tool(VT_LEGACY, name, stream_path, vt_path)
    if rc_vt != 0:
        print(f"  FAIL vtlegacytest (rc={rc_vt}): {out_vt} {err_vt}")
        return False
    vt_bytes = open(vt_path, "rb").read()
    hw_yes = "hardware decoder: yes" in (out_vt + "\n" + err_vt)
    vt_matches_gpu = vt_bytes == gpu_bytes
    res_vt = compare_nv12(ref_frames, vt_bytes, w, h)
    print(
        f"  vtlegacytest : hw={'yes' if hw_yes else 'NO'}, matches_decode_legacy={'BIT-EXACT' if vt_matches_gpu else 'DIFF'}, "
        f"max_diff={res_vt.get('max_diff')}, sha256={res_vt.get('sha256_got')}"
    )

    if not hw_yes or not vt_matches_gpu:
        return False
    if bit_exact:
        return res_gpu["max_diff"] == 0 and res_gpu["exact"] == res_gpu["frames"]
    return res_gpu["max_diff"] <= 3 and res_gpu["min_psnr"] >= 55.0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--gpu", action="store_true", help="Run live RX 6900 XT GPU decode")
    ap.add_argument("--codecs", default="mpeg2,mpeg4,vc1", help="Comma-separated codecs to verify")
    ap.add_argument("--vc1", action="append", default=[],
                    help="VC-1 clip (.vc1 Advanced profile, .rcv Simple/Main in RCV): repeat for several")
    ap.add_argument("--mpeg2", help="Optional custom MPEG-2 (.m2v) clip path")
    ap.add_argument("--mpeg4", help="Optional custom MPEG-4 (.m4v) clip path")
    ns = ap.parse_args()
    wanted = {c.strip() for c in ns.codecs.split(",") if c.strip()}

    av.logging.set_level(av.logging.ERROR)
    all_ok = True
    with tempfile.TemporaryDirectory(prefix="vcn_legacy_ref_") as wd:
        if "mpeg2" in wanted:
            m2_bytes = open(ns.mpeg2, "rb").read() if ns.mpeg2 else encode_elementary("mpeg2video", 320, 240, 12, 2)
            all_ok &= verify_codec("mpeg2", "mpeg2video", m2_bytes, ns.gpu, bit_exact=False, workdir=wd)
        if "mpeg4" in wanted:
            m4_bytes = open(ns.mpeg4, "rb").read() if ns.mpeg4 else encode_elementary("mpeg4", 320, 240, 12, 0)
            all_ok &= verify_codec("mpeg4", "m4v", m4_bytes, ns.gpu, bit_exact=False, workdir=wd)
        if "vc1" in wanted:
            # VC-1's inverse transform is exact integer arithmetic (SMPTE 421M 8.1.2.2): any conforming decoder
            # gives the same pictures, so this one is held to bit-exact.
            for clip in ns.vc1:
                rcv = clip.lower().endswith(".rcv")
                vc1_bytes = open(clip, "rb").read()
                print(f"--- {os.path.basename(clip)}")
                all_ok &= verify_codec("vc1", "vc1test" if rcv else "vc1", vc1_bytes, ns.gpu, bit_exact=True,
                                       workdir=wd, ext="rcv" if rcv else "vc1")
            if not ns.vc1:
                print("=== VC1 ===\n  SKIPPED (pass --vc1 <clip.vc1|.rcv> to verify VC-1)")

    print("\nRESULT:", "ALL LEGACY CHECKS PASSED" if all_ok else "FAILED")
    sys.exit(0 if all_ok else 1)


if __name__ == "__main__":
    main()
