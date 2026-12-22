#!/usr/bin/env python3
"""gen_mesa_layout.py <mesa dir> <repo root> <out.c> [<linux dir>]

Builds a C program that checks the decode message blocks this project writes against Mesa's own
types (src/amd/common/ac_vcn_dec.h), field by field: offset and size of every field the two share
(nested ones too), the size of each block, the flag bits and the codec and message numbers.

Mesa's typedefs and RDECODE_* macros are copied from its header as they are, by position, never
retyped; ours are included from the project's headers. Fields that only one side has are listed,
not failed: our blocks name their reserved bytes differently in places. Bit-field words (Mesa's
MPEG-4 feature bits) are checked by setting each bit through Mesa's field and reading the word.
<mesa dir> is a Mesa checkout (its root or any folder inside it) or a flat folder of copies.
With <linux dir> (a Linux tree), the ring and IB numbers vcniokit/vcniokit_abi.h takes from
drivers/gpu/drm/amd/amdgpu/amdgpu_vcn.h are checked against that header the same way (its macros
copied renamed KERNEL_*).
Nothing from Mesa or Linux ends up in the plug-ins: this runs only in tests/run.sh."""
import os, re, sys

mesa, repo, out = sys.argv[1], sys.argv[2], sys.argv[3]
linux = sys.argv[4] if len(sys.argv) > 4 and sys.argv[4] else None


def mesa_root(d):
    p = os.path.abspath(d)
    while True:
        if os.path.isdir(os.path.join(p, "src", "amd", "common")):
            return p
        if os.path.dirname(p) == p:
            return None
        p = os.path.dirname(p)


root = mesa_root(mesa)
dirs = [mesa] + ([os.path.join(root, "src/amd/common")] if root else [])


def rd(n):
    for d in dirs:
        f = os.path.join(d, n)
        if os.path.isfile(f):
            return open(f).read()
    sys.exit("gen_mesa_layout: %s is in none of %s" % (n, ", ".join(dirs)))


def block(text, start):
    """The text from start up to the brace that closes the first one after it."""
    i = text.index("{", start)
    depth = 0
    for j in range(i, len(text)):
        depth += {"{": 1, "}": -1}.get(text[j], 0)
        if depth == 0:
            return text[start:text.index(";", j) + 1]
    raise ValueError("unbalanced braces")


def strip_comments(t):
    return re.sub(r"/\*.*?\*/|//[^\n]*", "", t, flags=re.S)


def mesa_typedef(h, name):
    for m in re.finditer(r"typedef\s+(?:struct|union|enum)\s*\w*\s*\{", h):
        b = block(h, m.start())
        if re.search(r"\}\s*%s\s*;$" % re.escape(name), b):
            return b
    sys.exit("gen_mesa_layout: no typedef %s in ac_vcn_dec.h" % name)


def our_typedef(text, name):
    for m in re.finditer(r"typedef\s+struct\s*\w*\s*\{", text):
        b = block(text, m.start())
        if re.search(r"\}\s*%s\s*;$" % re.escape(name), b):
            return b
    sys.exit("gen_mesa_layout: no typedef %s in our header" % name)


def fields(body):
    """Field paths of a struct body (one level of nested named structs; anonymous structs and
    unions are looked into, bit-fields left out)."""
    body = strip_comments(body)
    inner = body[body.index("{") + 1:body.rindex("}")]
    out, i = [], 0
    while i < len(inner):
        m = re.match(r"\s*(struct|union)\s*\w*\s*\{", inner[i:])
        if m:
            at = i + m.start(1)
            b = block(inner, at)
            name = re.search(r"\}\s*(\w*)\s*;$", b).group(1)
            sub = fields(b[:b.rindex("}") + 1])
            out += ["%s.%s" % (name, f) for f in sub] if name else sub
            if name:
                out.append(name)
            i = at + len(b)
            continue
        j = inner.find(";", i)
        if j < 0:
            break
        decl = inner[i:j].strip()
        i = j + 1
        if not decl or ":" in decl:
            continue
        decl = re.sub(r"\[[^\]]*\]", "", decl)
        names = [n.strip().split()[-1].lstrip("*") for n in decl.split(",")]
        out += [n for n in names if re.match(r"^\w+$", n)]
    return out


h = rd("ac_vcn_dec.h")
hs = strip_comments(h)
defines = []
lines = h.split("\n")
i = 0
while i < len(lines):
    if re.match(r"#define RDECODE_", lines[i]):
        j = i
        while lines[j].rstrip().endswith("\\"):
            j += 1
        defines.append("\n".join(lines[i:j + 1]))
        i = j + 1
    else:
        i += 1
defnames = {re.match(r"#define (\w+)", d).group(1) for d in defines}

# ours, mesa, our header
PAIRS = [
    ("VcnMpeg2Msg", "rvcn_dec_message_mpeg2_vld_t", "vcnmpeg2/mpeg2msg.h"),
    ("VcnMpeg4Msg", "rvcn_dec_message_mpeg4_asp_vld_t", "vcnmpeg4/mpeg4msg.h"),
    ("VcnVc1Msg", "rvcn_dec_message_vc1_t", "vcnvc1/vc1msg.h"),
    ("VcnMsgVP9", "rvcn_dec_message_vp9_t", "vcnvp9/vp9msg.h"),
    ("VcnVP9NmvMask", "rvcn_dec_vp9_nmv_ctx_mask_t", "vcnvp9/vp9msg.h"),
    ("VcnVP9NmvComp", "rvcn_dec_vp9_nmv_component_t", "vcnvp9/vp9msg.h"),
    ("VcnVP9Probs", "rvcn_dec_vp9_probs_t", "vcnvp9/vp9msg.h"),
]
NEEDED = [m for _, m, _ in PAIRS] + ["rvcn_dec_vp9_probs_segment_t"]
mesa_types = "\n\n".join(mesa_typedef(hs, n) for n in NEEDED)

checks = []
for ours, theirs, hdr in PAIRS:
    of = fields(our_typedef(open(os.path.join(repo, hdr)).read(), ours))
    tf = fields(mesa_typedef(hs, theirs))
    checks.append('  size_eq("%s", sizeof(%s), "%s", sizeof(%s));' % (ours, ours, theirs, theirs))
    for f in of:
        if f in tf:
            checks.append('  field_eq("%s", "%s", offsetof(%s, %s), sizeof(((%s*)0)->%s), offsetof(%s, %s), sizeof(((%s*)0)->%s));'
                          % (ours, f, ours, f, ours, f, theirs, f, theirs, f))
        else:
            checks.append('  only("%s", "%s", "ours");' % (ours, f))
    for f in tf:
        if f not in of:
            checks.append('  only("%s", "%s", "Mesa");' % (theirs, f))

# VP9 segment part: ours sits at VCN_VP9_PROBS_DATA_SIZE in the same buffer
seg_f = fields(our_typedef(open(os.path.join(repo, "vcnvp9/vp9msg.h")).read(), "VcnVP9Seg"))
checks.append('  num_eq("VCN_VP9_PROBS_DATA_SIZE (segment part offset)", VCN_VP9_PROBS_DATA_SIZE, offsetof(rvcn_dec_vp9_probs_segment_t, seg));')
checks.append('  num_eq("probs + segment buffer size", VCN_VP9_PROBS_DATA_SIZE + 256, sizeof(rvcn_dec_vp9_probs_segment_t));')
for f in seg_f:
    checks.append('  field_eq("VcnVP9Seg", "%s", offsetof(VcnVP9Seg, %s), sizeof(((VcnVP9Seg*)0)->%s), '
                  'offsetof(rvcn_dec_vp9_probs_segment_t, seg.%s) - offsetof(rvcn_dec_vp9_probs_segment_t, seg), '
                  'sizeof(((rvcn_dec_vp9_probs_segment_t*)0)->seg.%s));' % (f, f, f, f, f))

# VP9 frame header flags
VP9_FLAGS = [("VP9_HDR_FRAME_TYPE", "FRAME_TYPE"), ("VP9_HDR_ERROR_RES", "ERROR_RESILIENT_MODE"),
             ("VP9_HDR_INTRA_ONLY", "INTRA_ONLY"), ("VP9_HDR_ALLOW_HP", "ALLOW_HIGH_PRECISION_MV"),
             ("VP9_HDR_REFRESH_CTX", "REFRESH_FRAME_CONTEXT"), ("VP9_HDR_PARALLEL", "FRAME_PARALLEL_DECODING_MODE"),
             ("VP9_HDR_SEG_ENABLED", "SEGMENTATION_ENABLED"), ("VP9_HDR_SEG_UPDATE_MAP", "SEGMENTATION_UPDATE_MAP"),
             ("VP9_HDR_SEG_TEMPORAL", "SEGMENTATION_TEMPORAL_UPDATE"), ("VP9_HDR_SEG_UPDATE_DATA", "SEGMENTATION_UPDATE_DATA"),
             ("VP9_HDR_LF_DELTA_ENABLED", "MODE_REF_DELTA_ENABLED"), ("VP9_HDR_LF_DELTA_UPDATE", "MODE_REF_DELTA_UPDATE"),
             ("VP9_HDR_USE_PREV_MVS", "USE_PREV_IN_FIND_MV_REFS"), ("VP9_HDR_USE_UNCOMPRESSED", "USE_UNCOMPRESSED_HEADER")]
for ours, m in VP9_FLAGS:
    mm = "RDECODE_FRAME_HDR_INFO_VP9_%s_MASK" % m
    if mm not in defnames:
        sys.exit("gen_mesa_layout: Mesa has no %s" % mm)
    checks.append('  num_eq("%s", %s, %s);' % (ours, ours, mm))


# codec and message numbers: Mesa's names, whichever spelling this Mesa uses
def mesa_name(*cands):
    for c in cands:
        if c in defnames:
            return c
    sys.exit("gen_mesa_layout: Mesa has none of %s" % ", ".join(cands))


NUMS = [("VCN_CODEC_VP9", ["RDECODE_CODEC_VP9"]), ("VCN_CODEC_AV1", ["RDECODE_CODEC_AV1"]),
        ("VCN_CODEC_VC1", ["RDECODE_CODEC_VC1"]), ("VCN_CODEC_MPEG2_VLD", ["RDECODE_CODEC_MPEG2_VLD"]),
        ("VCN_CODEC_MPEG4", ["RDECODE_CODEC_MPEG4"]),
        # index entry numbers (RDECODE_MESSAGE_*), not the header's msg_type (RDECODE_MSG_*)
        ("VCN_MESSAGE_DECODE", ["RDECODE_MESSAGE_DECODE"]),
        ("VCN_MESSAGE_DRM", ["RDECODE_MESSAGE_DRM"]), ("VCN_MESSAGE_VP9", ["RDECODE_MESSAGE_VP9"]),
        ("VCN_MESSAGE_VC1", ["RDECODE_MESSAGE_VC1"]), ("VCN_MESSAGE_MPEG2_VLD", ["RDECODE_MESSAGE_MPEG2_VLD"]),
        ("VCN_MESSAGE_MPEG4_ASP_VLD", ["RDECODE_MESSAGE_MPEG4_ASP_VLD"]),
        ("VCN_VC1_SIMPLE", ["RDECODE_VC1_PROFILE_SIMPLE"]), ("VCN_VC1_MAIN", ["RDECODE_VC1_PROFILE_MAIN"]),
        ("VCN_VC1_ADVANCED", ["RDECODE_VC1_PROFILE_ADVANCED"])]
for ours, cands in NUMS:
    checks.append('  num_eq("%s", %s, %s);' % (ours, ours, mesa_name(*cands)))

# MPEG-4 feature word: each of our bits set through Mesa's bit-field
MP4 = [("VCN_MPEG4_SHORT_VIDEO_HEADER", "short_video_header"), ("VCN_MPEG4_OBMC_DISABLE", "obmc_disable"),
       ("VCN_MPEG4_INTERLACED", "interlaced"), ("VCN_MPEG4_LOAD_INTRA_QUANT_MAT", "load_intra_quant_mat"),
       ("VCN_MPEG4_LOAD_NONINTRA_QUANT_MAT", "load_nonintra_quant_mat"), ("VCN_MPEG4_QUARTER_SAMPLE", "quarter_sample"),
       ("VCN_MPEG4_COMPLEXITY_ESTIMATION_DISABLE", "complexity_estimation_disable"),
       ("VCN_MPEG4_RESYNC_MARKER_DISABLE", "resync_marker_disable"), ("VCN_MPEG4_DATA_PARTITIONED", "data_partitioned"),
       ("VCN_MPEG4_REVERSIBLE_VLC", "reversible_vlc")]
for ours, f in MP4:
    checks.append('  { rvcn_dec_message_mpeg4_asp_vld_t m; memset(&m, 0, sizeof(m)); m.%s = 1; uint32_t w; '
                  'memcpy(&w, (uint8_t*)&m + offsetof(VcnMpeg4Msg, feature_flags), 4); num_eq("%s", %s, w); }'
                  % (f, ours, ours))

# Encoder: every RENCODE_* number vcnenc/vcnenc_msg.h names, against Mesa's. Mesa's macros
# (ac_vcn_enc.h, and the parameter IDs at the top of ac_vcn_enc.c) are copied renamed MESA_RENCODE_*,
# so that both sets can be in one file. For a parameter ID Mesa's VCN 2 value (RENCODE_V2_*) counts
# where it has one, as ac_vcn_enc_init_cmds picks it for VCN_2_0_0 and later.
def rencode_defines(text):
    got = []
    for line in text.split("\n"):
        if re.match(r"#define RENCODE_\w+\s+\S", line):
            got.append(re.sub(r"\bRENCODE_", "MESA_RENCODE_", line))
    return got


enc_c = rd("ac_vcn_enc.c")
enc_defs = rencode_defines(rd("ac_vcn_enc.h")) + rencode_defines(enc_c[:enc_c.index("void ac_vcn_enc_init_cmds")])
enc_names = {re.match(r"#define (\w+)", d).group(1) for d in enc_defs}
ours_enc = re.findall(r"^\s*(RENCODE_\w+)\s*=", open(os.path.join(repo, "vcnenc/vcnenc_msg.h")).read(), re.M)
for n in ours_enc:
    v2 = "MESA_" + n.replace("RENCODE_IB_PARAM_", "RENCODE_V2_IB_PARAM_", 1)
    m = v2 if v2 in enc_names else "MESA_" + n
    if m not in enc_names:
        checks.append('  only("vcnenc_msg.h", "%s", "ours");' % n)
        continue
    checks.append('  num_eq("%s", %s, %s);' % (n, n, m))

# Kernel: vcniokit's ring and unified-queue numbers against amdgpu_vcn.h
kern_defs = []
if linux:
    kh = open(os.path.join(linux, "drivers/gpu/drm/amd/amdgpu/amdgpu_vcn.h")).read()
    for line in kh.split("\n"):
        if re.match(r"#define (VCN_|RADEON_VCN_)\w+\s+\(?0x[0-9a-fA-F]+\)?\s*$", line):
            kern_defs.append(re.sub(r"#define (\w+)", r"#define KERNEL_\1", line, count=1))
    kern_names = {re.match(r"#define (\w+)", d).group(1) for d in kern_defs}
    abi = open(os.path.join(repo, "vcniokit/vcniokit_abi.h")).read()
    for n in re.findall(r"^\s*(VCN_(?:ENC_CMD_\w+|DEC_KMD_CMD|DEC_CMD_\w+))\s*=", abi, re.M):
        k = "KERNEL_" + n
        if k in kern_names:
            checks.append('  num_eq("%s", %s, %s);' % (n, n, k))
        else:
            checks.append('  only("vcniokit_abi.h", "%s", "ours (not in amdgpu_vcn.h)");' % n)
    # the decode codec numbers vcniokit names are Mesa's RDECODE_CODEC_*
    for n, m in (("VCN_DEC_CODEC_H264", "RDECODE_CODEC_H264_PERF"), ("VCN_DEC_CODEC_HEVC", "RDECODE_CODEC_H265"),
                 ("VCN_DEC_CODEC_VP9", "RDECODE_CODEC_VP9"), ("VCN_DEC_CODEC_AV1", "RDECODE_CODEC_AV1")):
        checks.append('  num_eq("%s", %s, %s);' % (n, n, mesa_name(m)))

# Unified-queue packet numbers (Linux writes them as literals in amdgpu_vcn_unified_ring_ib_header;
# Mesa names them RADEON_VCN_* in ac_vcn.h)
uq_defs = [re.sub(r"#define (\w+)", r"#define MESA_\1", l, count=1)
           for l in rd("ac_vcn.h").split("\n") if re.match(r"#define RADEON_VCN_\w+\s+\(?0x[0-9a-fA-F]+\)?", l)]
uq_names = {re.match(r"#define (\w+)", d).group(1) for d in uq_defs}
for n, m in (("VCN_IB_TYPE_ENGINE_INFO", "RADEON_VCN_ENGINE_INFO"), ("VCN_IB_TYPE_SIGNATURE", "RADEON_VCN_SIGNATURE"),
             ("VCN_ENGINE_TYPE_ENCODE", "RADEON_VCN_ENGINE_TYPE_ENCODE"),
             ("VCN_ENGINE_TYPE_DECODE", "RADEON_VCN_ENGINE_TYPE_DECODE")):
    if "MESA_" + m in uq_names:
        checks.append('  num_eq("%s", %s, MESA_%s);' % (n, n, m))
    else:
        checks.append('  only("vcniokit_abi.h", "%s", "ours (Mesa has no %s)");' % (n, m))

src = r"""/* Generated by tests/gen_mesa_layout.py. The Mesa part is Mesa's code (MIT), copied as it is. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "vcnmpeg2/mpeg2msg.h"
#include "vcnmpeg4/mpeg4msg.h"
#include "vcnvc1/vc1msg.h"
#include "vcnvp9/vp9msg.h"
#include "vcnlegacy/vcnlegacy.h"
#include "vcnenc/vcnenc_msg.h"
#include "vcniokit/vcniokit_abi.h"

/* ---- from Mesa ac_vcn_dec.h ---- */
typedef struct { unsigned int viewOrderIndex, viewId, numOfAnchorRefsInL0, viewIdOfAnchorRefsInL0[15],
                 numOfAnchorRefsInL1, viewIdOfAnchorRefsInL1[15], numOfNonAnchorRefsInL0,
                 viewIdOfNonAnchorRefsInL0[15], numOfNonAnchorRefsInL1, viewIdOfNonAnchorRefsInL1[15]; }
   radeon_mvcElement_t; /* written here: only named, never compared */
""" + "\n".join(defines) + "\n\n" + mesa_types + \
       "\n\n/* ---- from Mesa ac_vcn_enc.h and ac_vcn_enc.c, renamed MESA_RENCODE_* ---- */\n" + "\n".join(enc_defs) + \
       "\n\n/* ---- from Linux amdgpu_vcn.h, renamed KERNEL_* ---- */\n" + "\n".join(kern_defs) + \
       "\n\n/* ---- from Mesa ac_vcn.h, renamed MESA_* ---- */\n" + "\n".join(uq_defs) + r"""

/* ---- written here: the checks ---- */
static int fails, oks, onlys;
static void size_eq(const char* a, size_t sa, const char* b, size_t sb) {
  if (sa == sb) { oks++; return; }
  printf("FAIL size %s %zu, Mesa %s %zu\n", a, sa, b, sb); fails++;
}
static void field_eq(const char* t, const char* f, size_t oo, size_t os, size_t mo, size_t ms) {
  if (oo == mo && os == ms) { oks++; return; }
  printf("FAIL %s.%s at +%zu (%zu bytes), Mesa +%zu (%zu bytes)\n", t, f, oo, os, mo, ms); fails++;
}
static void num_eq(const char* n, unsigned long long a, unsigned long long b) {
  if (a == b) { oks++; return; }
  printf("FAIL %s = 0x%llx, Mesa 0x%llx\n", n, a, b); fails++;
}
static void only(const char* t, const char* f, const char* who) {
  printf("note %s.%s only in %s\n", t, f, who); onlys++;
}
int main(void) {
""" + "\n".join(checks) + r"""
  printf("%s: %d checks equal Mesa's, %d differ, %d fields named on one side only\n",
         fails ? "LAYOUT FAILED" : "LAYOUT PASSED", oks, fails, onlys);
  return fails != 0;
}
"""
open(out, "w").write(src)
print("wrote %s (%d checks)" % (out, len(checks)))
