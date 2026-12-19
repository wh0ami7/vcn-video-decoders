#!/usr/bin/env python3
"""gen_expect.py - generates vcnjpegkext/kext/hwlibs_expect.hpp for one or more
validated macOS builds (standalone KDK Mach-O binaries or SystemKernelExtensions.kc
MH_FILESET images).

Usage:
  gen_expect.py --out <hwlibs_expect.hpp> \
      --build "26.7.3 (25G342)" <KDK_HWLIBS> <KDK_X6000> \
      --kc    "15.8.2/15.8.3 (24H232/24H241)" /System/Library/KernelCollections/SystemKernelExtensions.kc

Legacy single-build form is also accepted:
  gen_expect.py <KDK AMDRadeonX6000HWLibs> <out hwlibs_expect.hpp> <KDK AMDRadeonX6000>
"""
import argparse, struct, subprocess, sys, uuid

DEFAULT_BUILD = "26.7.3 (25G342)"
# (enum name, symbol)
FUNCS = [
    ("kStartMM", "__ZN14AmdTtlServices19startMMEngineQueuesEv"),
    ("kCreateEngine", "__ZN14AmdTtlServices12createEngineE19AMD_SWIP_QUEUE_TYPEjP21_TtlCreateEngineInput"),
    ("kNotifyEngine", "__ZN14AmdTtlServices12notifyEngineE19AMD_SWIP_QUEUE_TYPEj20AMD_TTL_ENGINE_EVENT"),
    ("kQueryState", "__ZN14AmdTtlServices21queryEngineQueueStateE19AMD_SWIP_QUEUE_TYPEjP21AMD_SWIP_ENGINE_STATE"),
    ("kStopMM", "__ZN14AmdTtlServices18stopMMEngineQueuesEv"),
    ("kStopEngineQueue", "__ZN14AmdTtlServices15stopEngineQueueE19AMD_SWIP_QUEUE_TYPEj"),
    ("kTtlGetIpi", "_ttlGetIpi"),
    ("kIpiGetJpegContext", "_IpiGetJpegContext"),
    ("kJpegReadRegister", "_jpeg_internal_cgs_read_register"),
    ("kJpegCreateQueue", "_jpeg_create_queue"),
    ("kJpegStartQueue", "_jpeg_start_queue"),
    ("kJpegStopQueue", "_jpeg_stop_queue"),
    ("kJpegQueryQueueStatus", "_jpeg_query_queue_status"),
]
DECODE_FUNCS = [
    ("kSubmitFrame", "__ZN14AmdTtlServices11submitFrameE19AMD_SWIP_QUEUE_TYPEjPv"),
    ("kJpegAllocMemory", "_jpeg_internal_cgs_alloc_memory"),
    ("kJpegReleaseMemory", "_jpeg_internal_cgs_release_memory"),
    ("kQueueSubmitFrame", "_queue_jpeg_decode_2_0_submit_frame"),
    ("kJpegSubmitFrame", "_jpeg_submit_frame"),
]
POWER_FUNCS = [
    ("kSendPMCommand", "__ZN37AMDRadeonX6000_AMDGraphicsAccelerator13sendPMCommandEPv"),
]
APPS_FUNCS = [
    ("kVideoSendPM", "__ZN35AMDRadeonX6000_AMDAccelVideoContext13sendPMCommandEPvS0_yPy"),
]
HEAD = 16


def _parse_macho_at(d, base_off):
    magic, _, _, _, ncmds, _, _, _ = struct.unpack_from("<IiiIIIII", d, base_off)
    assert magic == 0xFEEDFACF, "not a 64-bit Mach-O at 0x%x" % base_off
    p = base_off + 32
    uid, segs, text, symtab = None, [], None, None
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", d, p)
        if cmd == 0x1B:
            uid = d[p + 8:p + 24]
        elif cmd == 0x19:
            name = d[p + 8:p + 24].split(b"\0")[0].decode("ascii", "ignore")
            vmaddr, vmsize, fileoff, _ = struct.unpack_from("<QQQQ", d, p + 24)
            segs.append((vmaddr, vmsize, fileoff))
            if name == "__TEXT":
                text = vmaddr
        elif cmd == 0x02:
            symoff, nsyms, stroff, strsize = struct.unpack_from("<IIII", d, p + 8)
            symtab = (symoff, nsyms, stroff, strsize)
        p += size
    return uid, text, segs, symtab


def _read_symtab(d, symtab):
    out = {}
    if not symtab:
        return out
    symoff, nsyms, stroff, strsize = symtab
    strtab = d[stroff:stroff + strsize]
    for i in range(nsyms):
        n_strx, n_type, n_sect, n_desc, n_value = struct.unpack_from("<IBBHQ", d, symoff + i * 16)
        if (n_type & 0x0E) == 0x0E and n_strx < strsize:
            end = strtab.find(b"\0", n_strx)
            name = strtab[n_strx:end if end != -1 else strsize].decode("ascii", "ignore")
            if name and n_value:
                out[name] = n_value
    return out


def _read_at(d, segs, addr, n):
    for vmaddr, vmsize, fileoff in segs:
        if vmaddr <= addr < vmaddr + vmsize:
            return d[fileoff + addr - vmaddr:fileoff + addr - vmaddr + n]
    raise SystemExit("address 0x%x is in no segment" % addr)


def _rows_from_macho(d, uid, text, segs, syms, funcs, label):
    rows = []
    for enum, sym in funcs:
        if sym not in syms:
            raise SystemExit("symbol missing in %s: %s" % (label, sym))
        addr = syms[sym]
        rows.append((enum, sym, addr - text, _read_at(d, segs, addr, HEAD)))
    return uid, rows


def table_from_file(path, funcs):
    d = open(path, "rb").read()
    uid, text, segs, symtab = _parse_macho_at(d, 0)
    syms = _read_symtab(d, symtab)
    if not syms:
        for line in subprocess.run(["nm", path], capture_output=True, text=True).stdout.splitlines():
            parts = line.split()
            if len(parts) == 3 and parts[1] in "tTsSdD":
                syms[parts[2]] = int(parts[0], 16)
    return _rows_from_macho(d, uid, text, segs, syms, funcs, path)


def build_from_kc(name, kc_path):
    d = open(kc_path, "rb").read()
    magic, _, _, filetype, ncmds, _, _, _ = struct.unpack_from("<IiiIIIII", d, 0)
    assert magic == 0xFEEDFACF and filetype == 12, "not an MH_FILESET kernel collection"
    p = 32
    entries = {}
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", d, p)
        if cmd == 0x80000035:  # LC_FILESET_ENTRY
            vmaddr, fileoff, str_off, _ = struct.unpack_from("<QQII", d, p + 8)
            end = d.find(b"\0", p + str_off)
            entry_id = d[p + str_off:end].decode("ascii", "ignore")
            entries[entry_id] = (vmaddr, fileoff)
        p += size
    hw_id = "com.apple.kext.AMDRadeonX6000HWLibs"
    x6_id = "com.apple.kext.AMDRadeonX6000"
    if hw_id not in entries or x6_id not in entries:
        raise SystemExit("missing AMD kext entries in %s" % kc_path)
    hw_uid, hw_text, hw_segs, hw_symtab = _parse_macho_at(d, entries[hw_id][1])
    hw_syms = _read_symtab(d, hw_symtab)
    _, rows = _rows_from_macho(d, hw_uid, hw_text, hw_segs, hw_syms, FUNCS, hw_id)
    _, drows = _rows_from_macho(d, hw_uid, hw_text, hw_segs, hw_syms, DECODE_FUNCS, hw_id)
    x6_uid, x6_text, x6_segs, x6_symtab = _parse_macho_at(d, entries[x6_id][1])
    x6_syms = _read_symtab(d, x6_symtab)
    _, xrows = _rows_from_macho(d, x6_uid, x6_text, x6_segs, x6_syms, POWER_FUNCS, x6_id)
    _, arows = _rows_from_macho(d, x6_uid, x6_text, x6_segs, x6_syms, APPS_FUNCS, x6_id)
    return (name, hw_uid, x6_uid, rows, drows, xrows, arows)


def build_from_pair(name, hwlibs_path, x6000_path):
    hw_uid, rows = table_from_file(hwlibs_path, FUNCS)
    _, drows = table_from_file(hwlibs_path, DECODE_FUNCS)
    x6_uid, xrows = table_from_file(x6000_path, POWER_FUNCS)
    _, arows = table_from_file(x6000_path, APPS_FUNCS)
    return (name, hw_uid, x6_uid, rows, drows, xrows, arows)


def _fmt_bytes(bs):
    return ", ".join("0x%02x" % b for b in bs)


def _fmt_funcs(rows):
    lines = ["     {"]
    for _, sym, off, head in rows:
        lines.append('         {"%s",\n          0x%x,\n          {%s}},' % (sym, off, _fmt_bytes(head)))
    lines.append("     },")
    return "\n".join(lines)


def emit_header(builds, out_path):
    o = []
    o.append("// Generated by tools/gen_expect.py from validated macOS KDK / KernelCollection")
    o.append("// AMDRadeonX6000HWLibs and AMDRadeonX6000 binaries. Do not edit by hand.")
    o.append("#ifndef KEXT_HWLIBS_EXPECT_HPP_")
    o.append("#define KEXT_HWLIBS_EXPECT_HPP_\n")
    o.append("#include <stddef.h>")
    o.append("#include <stdint.h>")
    o.append("#include <string.h>\n")
    o.append("namespace hwx {\n")
    o.append("enum Index : size_t {")
    for enum, _ in FUNCS:
        o.append("  %s," % enum)
    o.append("  kCount\n};\n")
    o.append("// the decode job\nenum DecodeIndex : size_t {")
    for enum, _ in DECODE_FUNCS:
        o.append("  %s," % enum)
    o.append("  kDecodeCount\n};\n")
    o.append("// the power request: AMDRadeonX6000 of the same macOS build\nenum PowerIndex : size_t {")
    for enum, _ in POWER_FUNCS:
        o.append("  %s," % enum)
    o.append("  kPowerCount\n};\n")
    o.append("// the door for apps: also in AMDRadeonX6000\nenum AppsIndex : size_t {")
    for enum, _ in APPS_FUNCS:
        o.append("  %s," % enum)
    o.append("  kAppsCount\n};\n")
    o.append("struct Function {\n  const char* symbol;\n  size_t offset;     // from the image header\n"
             "  uint8_t head[%d];  // the function's first bytes\n};\n" % HEAD)
    o.append("struct Build {\n  const char* name;\n  uint8_t hwlibsUuid[16];\n  uint8_t x6000Uuid[16];\n"
             "  Function functions[kCount];\n  Function decodeFunctions[kDecodeCount];\n"
             "  Function powerFunctions[kPowerCount];\n  Function appsFunctions[kAppsCount];\n};\n")
    o.append("constexpr Build kBuilds[]{")
    for name, hw_uid, x6_uid, rows, drows, xrows, arows in builds:
        o.append("    // macOS %s" % name)
        o.append("    // HWLibs LC_UUID %s" % str(uuid.UUID(bytes=hw_uid)).upper())
        o.append("    // X6000  LC_UUID %s" % str(uuid.UUID(bytes=x6_uid)).upper())
        o.append('    {"%s",' % name)
        o.append("     {%s}," % _fmt_bytes(hw_uid))
        o.append("     {%s}," % _fmt_bytes(x6_uid))
        o.append(_fmt_funcs(rows))
        o.append(_fmt_funcs(drows))
        o.append(_fmt_funcs(xrows))
        o.append(_fmt_funcs(arows).rstrip(",") + "},")
    o.append("};\n")
    o.append("constexpr size_t kBuildCount = sizeof(kBuilds) / sizeof(kBuilds[0]);\n")
    o.append("inline const Build* findByHwLibsUuid(const uint8_t uuid[16]) {\n"
             "  if (uuid == nullptr) return nullptr;\n"
             "  for (size_t i = 0; i < kBuildCount; i++) {\n"
             "    if (memcmp(kBuilds[i].hwlibsUuid, uuid, 16) == 0) return &kBuilds[i];\n"
             "  }\n  return nullptr;\n}\n")
    o.append("inline const Build* findByX6000Uuid(const uint8_t uuid[16]) {\n"
             "  if (uuid == nullptr) return nullptr;\n"
             "  for (size_t i = 0; i < kBuildCount; i++) {\n"
             "    if (memcmp(kBuilds[i].x6000Uuid, uuid, 16) == 0) return &kBuilds[i];\n"
             "  }\n  return nullptr;\n}\n")
    o.append("}  // namespace hwx\n\n#endif  // KEXT_HWLIBS_EXPECT_HPP_")
    open(out_path, "w").write("\n".join(o) + "\n")
    print("wrote %s: %d build(s)" % (out_path, len(builds)))


if __name__ == "__main__":
    if len(sys.argv) == 4 and not sys.argv[1].startswith("-"):
        emit_header([build_from_pair(DEFAULT_BUILD, sys.argv[1], sys.argv[3])], sys.argv[2])
    else:
        ap = argparse.ArgumentParser()
        ap.add_argument("--out", required=True)
        ap.add_argument("--build", action="append", nargs=3, metavar=("NAME", "HWLIBS", "X6000"), default=[])
        ap.add_argument("--kc", action="append", nargs=2, metavar=("NAME", "KC"), default=[])
        ns = ap.parse_args()
        builds = [build_from_pair(n, h, x) for n, h, x in ns.build]
        builds += [build_from_kc(n, kc) for n, kc in ns.kc]
        if not builds:
            raise SystemExit("specify at least one --build or --kc")
        emit_header(builds, ns.out)
