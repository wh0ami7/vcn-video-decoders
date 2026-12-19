#!/bin/zsh
# zsh is required: this is a macOS installer script matching installer/engine.sh.
#
# vcn-extras.sh — Cleanroom CLI installer/uninstaller for the 3 optional AMD Navi 21
# hardware blocks not yet in the graphical DMG installer:
#
#   1. --jpeg     VCN Hardware JPEG block (JRBC):
#                   - builds/installs VCNJpeg.kext on OpenCore EFI (+ config.plist after Lilu)
#                   - installs JPEGVCNDecoder.bundle into /System/Library/Video/Plug-Ins (+ alias)
#                   - updates VCNVTLoader.kext CDHash allowlist on EFI (when KEXT_SDK present)
#   2. --legacy   VCN0 Hardware MPEG-2, VC-1, MPEG-4 Part 2 decode:
#                   - installs MPEG2VCNDecoder.bundle, VC1VCNDecoder.bundle, MPEG4VCNDecoder.bundle
#                     into /System/Library/Video/Plug-Ins (+ aliases) in one APFS snapshot
#                   - updates VCNVTLoader.kext CDHash allowlist on EFI (when KEXT_SDK present)
#   3. --hevc10   Userland vcnencodefix 1.7.0 + VCNEncodeFloor.kext 1.7.0 + -vcnhevc10 boot-arg:
#                   - installs/updates vcnencodefix service + VCNEncodeFloor.kext on OpenCore EFI
#                   - adds -vcnhevc10 to OpenCore NVRAM > Add > 7C436110-... > boot-args
#                     (and ensures boot-args in NVRAM > Delete so OpenCore applies it on reboot)
#
# Usage:
#   ./installer/cli/vcn-extras.sh check [--jpeg] [--legacy] [--hevc10] [--all] [--efi diskNsM] [--kext-sdk DIR]
#   ./installer/cli/vcn-extras.sh fetch-sdk [--kext-sdk DIR]
#   sudo ./installer/cli/vcn-extras.sh install [--jpeg] [--legacy] [--hevc10] [--all] [--efi diskNsM] [--kext-sdk DIR] [--yes]
#   sudo ./installer/cli/vcn-extras.sh uninstall [--jpeg] [--legacy] [--hevc10] [--all] [--efi diskNsM] [--remove-encodefix] [--yes]
#
# Options:
#   --all                select --jpeg, --legacy, and --hevc10 together
#   --jpeg               enable/remove VCN hardware JPEG block (VCNJpeg.kext + JPEGVCNDecoder.bundle)
#   --legacy             enable/remove MPEG-2, VC-1, MPEG-4 hardware decoder plug-ins
#   --hevc10             enable/remove vcnencodefix + VCNEncodeFloor.kext + -vcnhevc10 boot-arg
#   --efi diskNsM        OpenCore EFI partition (e.g. disk2s1); mounted & unmounted automatically
#   --efi-mount DIR      already-mounted OpenCore EFI mount point (e.g. /Volumes/EFI)
#   --kext-sdk DIR       folder containing Lilu.kext (DEBUG) and MacKernelSDK (default: $KEXT_SDK or build/kext-sdk)
#   --fetch-sdk          download official acidanthera/Lilu (DEBUG) + MacKernelSDK into --kext-sdk if missing
#   --remove-encodefix   with `uninstall --hevc10`, also uninstall VCNEncodeFix service & kext
#   --yes, -y            do not prompt before making changes
#   -h, --help           show this help
#
# Exit status: 0 success, 1 error/cancelled, 2 preflight check failed.
emulate -L zsh
setopt no_unset
export PATH=/usr/bin:/bin:/usr/sbin:/sbin

SCRIPT_PATH=${0:A}
CLI_DIR=${SCRIPT_PATH:h}
INST_DIR=${CLI_DIR:h}
ROOT_DIR=${INST_DIR:h}

PLUGDIR=System/Library/Video/Plug-Ins
ALIASDIR=System/Volumes/macOS/System/Library/Video/Plug-Ins
MNT=/System/Volumes/Update/mnt1
ROOTFS=/
LOG=/var/log/vcn-extras-installer.log
BUILDS_JSON=$INST_DIR/validated-builds.json
HWLIBS_EXPECT=$ROOT_DIR/vcnjpegkext/kext/hwlibs_expect.hpp

AV1_B=AV1VCNDecoder.bundle
VP9_B=VP9VCNDecoder.bundle
JPEG_B=JPEGVCNDecoder.bundle
MPEG2_B=MPEG2VCNDecoder.bundle
VC1_B=VC1VCNDecoder.bundle
MPEG4_B=MPEG4VCNDecoder.bundle
APPLE_NVRAM_GUID=7C436110-AB2A-4BBB-A880-FE41995C9F82

say()  { print -r -- "$@"; }
note() { print -r -- "$*"; print -r -- "$(date '+%F %T') $*" >> "$LOG" 2>/dev/null || true; }
die()  { print -r -- "error: $*" >&2; exit 1; }
step() { print -r -- ""; print -r -- "== $*"; }

# ---- CLI parsing ---------------------------------------------------------------------------
CMD=${1:-}
if [[ -z $CMD || $CMD == -h || $CMD == --help ]]; then
  awk 'NR > 1 && /^#/ { sub(/^# ?/, ""); print; next } NR > 1 { exit }' "$SCRIPT_PATH"
  exit 0
fi
shift

DO_JPEG=0 DO_LEGACY=0 DO_HEVC10=0
YES=0 FETCH_SDK=0 REMOVE_ENC=0
EFI_ID="" EFI_MOUNT=""
SDK_DIR=${KEXT_SDK:-$ROOT_DIR/build/kext-sdk}

PLIST_ARGS=()
if [[ $CMD == plist-helper ]]; then
  PLIST_ARGS=("$@")
  set --
fi

while (( $# )); do
  case $1 in
    --all) DO_JPEG=1; DO_LEGACY=1; DO_HEVC10=1 ;;
    --jpeg) DO_JPEG=1 ;;
    --legacy) DO_LEGACY=1 ;;
    --hevc10) DO_HEVC10=1 ;;
    --yes|-y) YES=1 ;;
    --fetch-sdk) FETCH_SDK=1 ;;
    --remove-encodefix) REMOVE_ENC=1 ;;
    --efi) (( $# >= 2 )) || die "--efi needs a partition such as disk2s1"
           [[ $2 == disk<->s<-> ]] || die "bad EFI partition name '$2' (expected diskNsM)"
           EFI_ID=$2; shift ;;
    --efi-mount) (( $# >= 2 )) || die "--efi-mount needs a directory path"
                 EFI_MOUNT=${2:A}; shift ;;
    --kext-sdk) (( $# >= 2 )) || die "--kext-sdk needs a directory path"
                SDK_DIR=${2:A}; shift ;;
    -h|--help) awk 'NR > 1 && /^#/ { sub(/^# ?/, ""); print; next } NR > 1 { exit }' "$SCRIPT_PATH"; exit 0 ;;
    *) die "unknown option '$1' (see --help)" ;;
  esac
  shift
done

if [[ $CMD != fetch-sdk && $CMD != plist-helper ]]; then
  if (( !DO_JPEG && !DO_LEGACY && !DO_HEVC10 )); then
    DO_JPEG=1; DO_LEGACY=1; DO_HEVC10=1
  fi
fi

# ---- Small helpers -------------------------------------------------------------------------
macos_product() { /usr/bin/sw_vers -productVersion 2>/dev/null; }
macos_build()   { print -r -- "${VCNVT_FAKE_BUILD:-$(/usr/bin/sw_vers -buildVersion 2>/dev/null)}"; }
plx() { /usr/bin/plutil -extract "$1" raw -o - "$BUILDS_JSON" 2>/dev/null; }
cdhash_of() { /usr/bin/codesign -dvvv --arch x86_64 "$1" 2>&1 | awk -F= '/^CDHash=/{print $2}'; }
authroot_disabled() { /usr/bin/csrutil authenticated-root status 2>/dev/null | grep -qi disabled; }
amfi_open() {
  /usr/sbin/nvram boot-args 2>/dev/null | grep -q 'amfi_get_out_of_my_way' && return 0
  /usr/sbin/kextstat 2>/dev/null | grep -qiE 'AMFIPass|VCNVTLoader' && return 0
  return 1
}

sdk_ready() {
  local d=${1:-$SDK_DIR}
  [[ -f "$d/Lilu.kext/Contents/Resources/Library/plugin_start.cpp" && -f "$d/MacKernelSDK/Library/x86_64/libkmod.a" ]]
}

# Downloads official acidanthera/Lilu (DEBUG) + MacKernelSDK into SDK_DIR.
do_fetch_sdk() {
  local dst=$SDK_DIR
  if sdk_ready "$dst"; then
    say "KEXT_SDK already ready at $dst"
    return 0
  fi
  step "Fetching Lilu (DEBUG) + MacKernelSDK into $dst"
  mkdir -p "$dst"
  local tmp=$(mktemp -d /tmp/vcn-kext-sdk.XXXXXX)
  trap "rm -rf '$tmp'" EXIT

  if [[ ! -f "$dst/Lilu.kext/Contents/Resources/Library/plugin_start.cpp" ]]; then
    local lilu_url
    lilu_url=$(/usr/bin/curl -fsSL https://api.github.com/repos/acidanthera/Lilu/releases/latest \
      | /usr/bin/python3 -c 'import json,sys
d=json.load(sys.stdin)
for a in d.get("assets",[]):
    n=a.get("name","")
    if "DEBUG" in n and n.endswith(".zip"):
        print(a["browser_download_url"]); break')
    [[ -n $lilu_url ]] || die "could not find Lilu DEBUG zip URL on GitHub"
    say "Downloading $lilu_url"
    /usr/bin/curl -fsSL -o "$tmp/lilu.zip" "$lilu_url" || die "Lilu download failed"
    /usr/bin/ditto -x -k "$tmp/lilu.zip" "$tmp/lilu" || die "Lilu extract failed"
    [[ -d "$tmp/lilu/Lilu.kext" ]] || die "Lilu.kext missing from archive"
    rm -rf "$dst/Lilu.kext"
    /usr/bin/ditto "$tmp/lilu/Lilu.kext" "$dst/Lilu.kext"
  fi

  if [[ ! -f "$dst/MacKernelSDK/Library/x86_64/libkmod.a" ]]; then
    local sdk_url="https://github.com/acidanthera/MacKernelSDK/archive/refs/heads/master.tar.gz"
    say "Downloading $sdk_url"
    /usr/bin/curl -fsSL -o "$tmp/mksdk.tar.gz" "$sdk_url" || die "MacKernelSDK download failed"
    mkdir -p "$tmp/mksdk"
    /usr/bin/tar -xzf "$tmp/mksdk.tar.gz" -C "$tmp/mksdk" --strip-components=1 || die "MacKernelSDK extract failed"
    rm -rf "$dst/MacKernelSDK"
    /usr/bin/ditto "$tmp/mksdk" "$dst/MacKernelSDK"
  fi

  rm -rf "$tmp"
  trap - EXIT
  sdk_ready "$dst" || die "KEXT_SDK incomplete in $dst after download"
  say "KEXT_SDK ready at $dst"
}

# ---- OpenCore config.plist editor (Python plistlib, atomic + backup + plutil lint) ---------
# Subcommands:
#   oc_plist_edit add-kext    <config.plist> <BundlePath> <ExecutablePath> <Comment>
#   oc_plist_edit remove-kext <config.plist> <BundlePath>
#   oc_plist_edit add-arg     <config.plist> <token>
#   oc_plist_edit remove-arg  <config.plist> <token>
#   oc_plist_edit status      <config.plist>
oc_plist_edit() {
  /usr/bin/python3 - "$@" <<'PY'
import copy, datetime, os, plistlib, shutil, subprocess, sys

APPLE_GUID = "7C436110-AB2A-4BBB-A880-FE41995C9F82"

def load_plist(path):
    with open(path, "rb") as f:
        return plistlib.load(f)

def save_plist(path, data):
    ts = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    backup = f"{path}.backup-{ts}"
    if not os.path.exists(backup):
        shutil.copy2(path, backup)
    tmp = f"{path}.vcn-tmp"
    with open(tmp, "wb") as f:
        plistlib.dump(data, f, fmt=plistlib.FMT_XML, sort_keys=False)
    rc = subprocess.run(["/usr/bin/plutil", "-lint", "-s", tmp]).returncode
    if rc != 0:
        os.unlink(tmp)
        raise SystemExit(f"plutil -lint failed on staged {path}; original untouched")
    os.replace(tmp, path)
    print(f"updated {path} (backup: {os.path.basename(backup)})")

def find_lilu_idx(adds):
    for i, item in enumerate(adds):
        if isinstance(item, dict) and item.get("BundlePath") == "Lilu.kext":
            return i
    return -1

def cmd_status(cfg_path):
    d = load_plist(cfg_path)
    adds = d.get("Kernel", {}).get("Add", [])
    by_bundle = {it.get("BundlePath"): it for it in adds if isinstance(it, dict)}
    for k in ("Lilu.kext", "VCNVTLoader.kext", "VCNEncodeFloor.kext", "VCNJpeg.kext"):
        it = by_bundle.get(k)
        if not it:
            print(f"  kext {k:22s}: missing")
        else:
            en = "enabled" if it.get("Enabled") else "disabled"
            print(f"  kext {k:22s}: listed ({en})")
    nv = d.get("NVRAM", {}).get("Add", {}).get(APPLE_GUID, {})
    bargs = nv.get("boot-args", "")
    has_h10 = "-vcnhevc10" in bargs.split()
    dels = d.get("NVRAM", {}).get("Delete", {}).get(APPLE_GUID, [])
    has_del = "boot-args" in dels if isinstance(dels, list) else False
    print(f"  boot-arg -vcnhevc10       : {'present' if has_h10 else 'absent'} (NVRAM>Delete boot-args: {'yes' if has_del else 'no'})")

def cmd_add_kext(cfg_path, bundle, exe_path, comment, min_kernel=""):
    d = load_plist(cfg_path)
    adds = d.setdefault("Kernel", {}).setdefault("Add", [])
    lilu_i = find_lilu_idx(adds)
    if lilu_i < 0 or not adds[lilu_i].get("Enabled"):
        raise SystemExit("Lilu.kext is not listed and enabled in Kernel > Add")
    entry = {
        "Arch": "x86_64",
        "BundlePath": bundle,
        "Comment": comment,
        "Enabled": True,
        "ExecutablePath": exe_path,
        "MaxKernel": "",
        "MinKernel": min_kernel,
        "PlistPath": "Contents/Info.plist",
    }
    existing = [i for i, it in enumerate(adds) if isinstance(it, dict) and it.get("BundlePath") == bundle]
    if existing:
        idx = existing[0]
        if idx < lilu_i:
            adds.pop(idx)
            lilu_i = find_lilu_idx(adds)
            adds.insert(lilu_i + 1, entry)
        else:
            adds[idx] = entry
    else:
        adds.insert(lilu_i + 1, entry)
    save_plist(cfg_path, d)

def cmd_remove_kext(cfg_path, bundle):
    d = load_plist(cfg_path)
    adds = d.get("Kernel", {}).get("Add", [])
    before = len(adds)
    adds[:] = [it for it in adds if not (isinstance(it, dict) and it.get("BundlePath") == bundle)]
    if len(adds) == before:
        print(f"{bundle} not listed in {cfg_path}; nothing removed")
        return
    save_plist(cfg_path, d)

def cmd_add_arg(cfg_path, token):
    d = load_plist(cfg_path)
    nv_add = d.setdefault("NVRAM", {}).setdefault("Add", {}).setdefault(APPLE_GUID, {})
    cur = nv_add.get("boot-args", "")
    tokens = cur.split()
    changed = False
    if token not in tokens:
        tokens.append(token)
        nv_add["boot-args"] = " ".join(tokens)
        changed = True
    nv_del = d.setdefault("NVRAM", {}).setdefault("Delete", {}).setdefault(APPLE_GUID, [])
    if isinstance(nv_del, list) and "boot-args" not in nv_del:
        nv_del.append("boot-args")
        changed = True
    if not changed:
        print(f"boot-arg {token} already present in {cfg_path}")
        return
    save_plist(cfg_path, d)

def cmd_remove_arg(cfg_path, token):
    d = load_plist(cfg_path)
    nv_add = d.get("NVRAM", {}).get("Add", {}).get(APPLE_GUID, {})
    cur = nv_add.get("boot-args", "")
    tokens = cur.split()
    if token not in tokens:
        print(f"boot-arg {token} not present in {cfg_path}")
        return
    nv_add["boot-args"] = " ".join(t for t in tokens if t != token)
    save_plist(cfg_path, d)

action = sys.argv[1]
if action == "status":
    cmd_status(sys.argv[2])
elif action == "add-kext":
    cmd_add_kext(sys.argv[2], sys.argv[3], sys.argv[4], sys.argv[5], sys.argv[6] if len(sys.argv) > 6 else "")
elif action == "remove-kext":
    cmd_remove_kext(sys.argv[2], sys.argv[3])
elif action == "add-arg":
    cmd_add_arg(sys.argv[2], sys.argv[3])
elif action == "remove-arg":
    cmd_remove_arg(sys.argv[2], sys.argv[3])
else:
    raise SystemExit(f"unknown plist action: {action}")
PY
}

# ---- EFI mount/unmount (atomic, verified OpenCore + Lilu) ----------------------------------
EFI_MP=""
EFI_MOUNTED_BY_US=0
efi_open() {
  if [[ -n $EFI_MOUNT ]]; then
    EFI_MP=$EFI_MOUNT
  elif [[ -n $EFI_ID ]]; then
    local info=$(/usr/sbin/diskutil info "$EFI_ID" 2>/dev/null)
    print -r -- "$info" | grep -qE 'Partition Type: +EFI$' || die "$EFI_ID is not an EFI partition"
    if ! print -r -- "$info" | grep -qE 'Mounted: +Yes'; then
      /usr/sbin/diskutil mount "$EFI_ID" >/dev/null || die "could not mount $EFI_ID"
      EFI_MOUNTED_BY_US=1
    fi
    EFI_MP=$(/usr/sbin/diskutil info "$EFI_ID" | awk -F': *' '/Mount Point:/{print $2; exit}')
  else
    die "OpenCore EFI required for this operation: pass --efi diskNsM (or --efi-mount /Volumes/EFI)"
  fi
  [[ -n $EFI_MP && -f "$EFI_MP/EFI/OC/config.plist" && -f "$EFI_MP/EFI/OC/OpenCore.efi" ]] \
    || { efi_close; die "$EFI_MP has no OpenCore (EFI/OC/config.plist and OpenCore.efi)"; }
  [[ -d "$EFI_MP/EFI/OC/Kexts/Lilu.kext" ]] \
    || { efi_close; die "$EFI_MP has no EFI/OC/Kexts/Lilu.kext"; }
  note "OpenCore EFI at $EFI_MP"
}

efi_close() {
  if (( EFI_MOUNTED_BY_US )) && [[ -n $EFI_ID ]]; then
    /usr/sbin/diskutil unmount "$EFI_ID" >/dev/null 2>&1 && note "unmounted $EFI_ID"
    EFI_MOUNTED_BY_US=0
  fi
}

install_kext_to_efi() { # src-kext-dir kext-name
  local src=$1 name=$2
  local dst="$EFI_MP/EFI/OC/Kexts/$name"
  [[ -d "$src" && -f "$src/Contents/Info.plist" ]] || die "missing kext $src"
  [[ ! -e "$dst" || ( -d "$dst" && ! -L "$dst" ) ]] || die "$dst is not a kext folder"
  rm -rf "$dst.new" "$dst.old"
  /usr/bin/ditto --norsrc --noextattr "$src" "$dst.new" || { rm -rf "$dst.new"; die "could not copy $name to EFI"; }
  trap '' INT TERM HUP
  if [[ -d "$dst" ]] && ! mv "$dst" "$dst.old"; then
    trap - INT TERM HUP; rm -rf "$dst.new"; die "could not stage existing $name"
  fi
  if ! mv "$dst.new" "$dst"; then
    [[ -d "$dst.old" ]] && mv "$dst.old" "$dst"
    trap - INT TERM HUP; rm -rf "$dst.new"; die "could not activate new $name"
  fi
  trap - INT TERM HUP
  rm -rf "$dst.old"
  note "installed $dst"
}

# ---- Sealed APFS /System volume helpers (mirrors installer/engine.sh safety invariants) ----
MOUNTED_SYS=0
system_volume() {
  local node
  node=$(/usr/sbin/diskutil info / | awk -F': *' '/Device Node/{print $2; exit}')
  if [[ "$node" =~ '^(/dev/disk[0-9]+s[0-9]+)s[0-9]+$' ]]; then print -r -- "$match[1]"
  elif [[ "$node" =~ '^/dev/disk[0-9]+s[0-9]+$' ]]; then print -r -- "$node"
  else echo "unexpected boot device '$node'" >&2; return 1
  fi
}

snapshot_list() {
  local j n=0 u
  j=$(/usr/sbin/diskutil apfs listSnapshots -plist "$1" 2>/dev/null)
  [[ -n "$j" ]] || j=$(/usr/sbin/diskutil apfs listSnapshots -plist / 2>/dev/null)
  [[ -n "$j" ]] || return 1
  local -a f
  while u=$(print -r -- "$j" | /usr/bin/plutil -extract Snapshots.$n.SnapshotUUID raw -o - - 2>/dev/null) && [[ -n "$u" ]]; do
    f=()
    local k
    for k in SnapshotName SnapshotXID RootTo Purgeable RevertTo; do
      f+=( "$(print -r -- "$j" | /usr/bin/plutil -extract Snapshots.$n.$k raw -o - - 2>/dev/null)" )
    done
    printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$u" "${f[1]}" "${f[2]}" "${f[3]}" "${f[4]}" "${f[5]}"
    n=$((n + 1))
  done
}
root_snapshot()   { snapshot_list "$1" | awk -F'\t' '$4 == "1" || $4 == "true" { print $1; exit }'; }
revert_snapshot() { snapshot_list "$1" | awk -F'\t' '$6 == "1" || $6 == "true" { print $1; exit }'; }
snapshot_name()   { snapshot_list "$1" | awk -F'\t' -v u="$2" '$1 == u { print $2; exit }'; }
booted_snapshot() { /usr/sbin/diskutil info / 2>/dev/null | awk -F': *' '/APFS Snapshot UUID/ { print $2; exit }'; }
update_staged()   { snapshot_list "$1" | awk -F'\t' '$2 == "com.apple.os.update-MSUPrepareUpdate" { found = 1 } END { exit !found }'; }

mount_snapshot() {
  local d
  d=$(mktemp -d /private/var/tmp/vcn-extras-snap.XXXXXX) || return 1
  /sbin/mount_apfs -s "$2" -o rdonly,nobrowse "$1" "$d" >/dev/null 2>&1 || { rmdir "$d"; return 1; }
  print -r -- "$d"
}
unmount_snapshot() { /sbin/umount "$1" 2>/dev/null; rmdir "$1" 2>/dev/null; return 0; }

volume_fingerprint() {
  (
    cd "$1" 2>/dev/null || exit 1
    /usr/bin/shasum -a 256 System/Library/CoreServices/SystemVersion.plist 2>/dev/null
    /usr/bin/stat -f '%N %z %m' System/Library/Video/Plug-Ins System/Library/Video/Plug-Ins/*(N) 2>/dev/null
    /usr/bin/stat -f '%N %z' System/Library/KernelCollections/*(N) 2>/dev/null
    /bin/ls -A System/Library/Extensions 2>/dev/null | /usr/bin/wc -l
  ) | /usr/bin/shasum -a 256 | awk '{ print $1 }'
}

mount_system() {
  local vol
  vol=$(system_volume) || return 1
  mkdir -p "$MNT"
  local mounted
  mounted=$(/sbin/mount | awk -v m=" on $MNT " 'index($0, m) { print; exit }')
  if [[ -n "$mounted" ]]; then
    [[ "${mounted%% on *}" == "$vol" ]] || die "$MNT mounted from ${mounted%% on *}, not $vol"
    [[ "$mounted" != *read-only* ]] || die "$MNT is mounted read-only; unmount first"
  else
    /sbin/mount -o nobrowse -t apfs "$vol" "$MNT" || return 1
    MOUNTED_SYS=1
  fi
  [[ -d "$MNT/System/Library/CoreServices" ]] || die "$MNT does not look like a system volume"
}

release_system() {
  if (( MOUNTED_SYS )); then
    MOUNTED_SYS=0
    /sbin/umount "$MNT" 2>/dev/null || true
  fi
  efi_close
}
trap release_system EXIT

require_volume_matches_root() {
  local vol=$1 base rv lv name live snap d
  base=$(root_snapshot "$vol"); [[ -n $base ]] || base=$(booted_snapshot)
  [[ -n $base ]] || die "cannot determine booted/root snapshot"
  rv=$(revert_snapshot "$vol")
  [[ -z $rv || $rv == $base ]] || die "volume is set to revert to another snapshot; aborting"
  lv=$(/usr/bin/plutil -extract ProductBuildVersion raw -o - "$MNT/System/Library/CoreServices/SystemVersion.plist" 2>/dev/null)
  [[ -z $lv || $lv == $(macos_build) ]] || die "system volume holds build $lv, not running $(macos_build)"
  name=$(snapshot_name "$vol" "$base")
  [[ -n $name ]] || die "snapshot $base not on $vol"
  live=$(volume_fingerprint "$MNT")
  if [[ $base == $(booted_snapshot) ]]; then
    snap=$(volume_fingerprint "$ROOTFS")
  else
    d=$(mount_snapshot "$vol" "$name") || die "could not mount snapshot $name"
    snap=$(volume_fingerprint "$d")
    unmount_snapshot "$d"
  fi
  [[ -n $live && $live == $snap ]] || die "live system volume diverged from root snapshot $name; refusing"
}

# Strictly allow deleting ONLY the 4 optional extra decoder bundles (never Apple, never AV1/VP9).
safe_rm_extra_bundle() {
  local p=$1
  case "$p" in
    */Video/Plug-Ins/JPEGVCNDecoder.bundle|\
    */Video/Plug-Ins/MPEG2VCNDecoder.bundle|\
    */Video/Plug-Ins/VC1VCNDecoder.bundle|\
    */Video/Plug-Ins/MPEG4VCNDecoder.bundle) ;;
    *) echo "REFUSING to delete unexpected path: '$p'" >&2; return 1 ;;
  esac
  rm -rf -- "$p"
}

safe_rm_extra_alias() {
  local p=$1
  case "$p" in
    */$ALIASDIR/JPEGVCNDecoder.bundle|\
    */$ALIASDIR/MPEG2VCNDecoder.bundle|\
    */$ALIASDIR/VC1VCNDecoder.bundle|\
    */$ALIASDIR/MPEG4VCNDecoder.bundle) ;;
    *) echo "REFUSING to delete unexpected alias: '$p'" >&2; return 1 ;;
  esac
  if [[ -L "$p" ]]; then rm -f -- "$p"
  elif [[ -e "$p" ]]; then echo "REFUSING to delete non-symlink '$p'" >&2; return 1
  fi
}

install_extra_bundle() { # src-bundle name
  local src=$1 name=$2
  local dest="$MNT/$PLUGDIR/$name"
  [[ -d "$src" ]] || die "missing bundle $src"
  safe_rm_extra_bundle "$dest" || return 1
  /usr/bin/ditto "$src" "$dest" || return 1
  local d
  for d in "$dest"/Contents/MacOS/*.dSYM(N); do rm -rf -- "$d"; done
  /usr/bin/xattr -drs com.apple.quarantine "$dest" 2>/dev/null || true
  /usr/sbin/chown -R root:wheel "$dest"
  /bin/chmod -R go-w "$dest"
  [[ -f "$dest/Contents/Info.plist" && "$(cdhash_of "$dest")" == "$(cdhash_of "$src")" ]] \
    || die "CDHash verification failed for $dest"
  local alias="$MNT/$ALIASDIR/$name"
  if [[ -d "$MNT/$ALIASDIR" || ! -e "$MNT/System/Volumes/macOS" ]]; then
    ( umask 022; mkdir -p "$MNT/$ALIASDIR" )
    safe_rm_extra_alias "$alias" || return 1
    ln -s "/$PLUGDIR/$name" "$alias"
  fi
  note "installed $dest (cdhash $(cdhash_of "$dest"))"
}

bless_and_verify() { # what
  local what=$1 vol prev new name d rc=0
  vol=$(system_volume) || return 1
  prev=$(root_snapshot "$vol"); [[ -n $prev ]] || prev=$(booted_snapshot)
  note "blessing new APFS snapshot for $what..."
  /usr/sbin/bless --folder "$MNT/System/Library/CoreServices" --bootefi --create-snapshot \
    || die "bless failed; Mac continues booting current snapshot"
  new=$(root_snapshot "$vol")
  if [[ -z $new || $new == $prev ]]; then
    /usr/sbin/bless --mount "$MNT" --snapshot "$prev" 2>/dev/null || true
    die "bless did not advance root snapshot; restored $prev"
  fi
  name=$(snapshot_name "$vol" "$new")
  d=$(mount_snapshot "$vol" "$name") || { /usr/sbin/bless --mount "$MNT" --snapshot "$prev" 2>/dev/null || true; die "could not mount new snapshot $name"; }
  [[ -f "$d/System/Library/CoreServices/boot.efi" && -d "$d/$PLUGDIR/AppleGVAHEVCDecoder.bundle" ]] || rc=1
  unmount_snapshot "$d"
  if (( rc != 0 )); then
    /usr/sbin/bless --mount "$MNT" --snapshot "$prev" 2>/dev/null || true
    die "new snapshot $name failed verification; rolled back to $prev"
  fi
  /bin/sync
  note "verified new boot snapshot: $name"
}

# ---- Preflight helpers ---------------------------------------------------------------------
jpeg_build_supported() {
  local b=$(macos_build)
  awk '/^    \{"[^"]*\([0-9A-Z\/]+\)",$/ { s=$0; sub(/.*\(/,"",s); sub(/\).*/,"",s); n=split(s,a,"/"); for(i=1;i<=n;i++) print a[i] }' "$HWLIBS_EXPECT" 2>/dev/null \
    | grep -qx "$b"
}

legacy_build_supported() {
  local b=$(macos_build) n=$(plx validated) i=0 v=""
  while (( i < ${n:-0} )); do
    if [[ $(plx validated.$i.build) == $b ]]; then v=$(plx validated.$i.legacy); break; fi
    ((i++))
  done
  [[ $v == true || $v == untested-on-gpu ]]
}

do_check() {
  local fail=0
  local build=$(macos_build)
  say "macOS $(macos_product) ($build)"
  say "Authenticated-root disabled : $(authroot_disabled && echo yes || echo NO)"
  say "AMFI open / VCNVTLoader     : $(amfi_open && echo yes || echo NO)"
  say "KEXT_SDK ($SDK_DIR) : $(sdk_ready && echo READY || echo 'missing (pass --kext-sdk DIR or --fetch-sdk)')"

  if (( DO_JPEG )); then
    step "Block 1: VCN Hardware JPEG (JRBC)"
    if jpeg_build_supported; then say "  [ok  ] hwlibs_expect.hpp supports $build"
    else say "  [FAIL] $build is not in vcnjpegkext/kext/hwlibs_expect.hpp"; fail=1; fi
    [[ -d "$ROOT_DIR/vtjpeg/build/$JPEG_B" ]] \
      && say "  [ok  ] $JPEG_B built ($(/usr/bin/plutil -extract CFBundleShortVersionString raw "$ROOT_DIR/vtjpeg/build/$JPEG_B/Contents/Info.plist" 2>/dev/null))" \
      || say "  [WARN] $JPEG_B not built yet (install will run vtjpeg/build.sh)"
    [[ -d "/$PLUGDIR/$JPEG_B" ]] && say "  [info] /System: installed" || say "  [info] /System: not installed"
    local jpeg_bin="$ROOT_DIR/vcnjpegkext/build/VCNJpeg.kext/Contents/MacOS/VCNJpeg"
    local jpeg_has_build=0
    [[ -f "$jpeg_bin" ]] && /usr/bin/strings "$jpeg_bin" 2>/dev/null | grep -q "$build" && jpeg_has_build=1
    if /usr/sbin/kextstat -l -b com.droga.VCNJpeg 2>/dev/null | grep -q VCNJpeg; then
      say "  [ok  ] VCNJpeg.kext loaded"
    elif (( jpeg_has_build )); then
      say "  [ok  ] VCNJpeg.kext built for $build (not loaded yet)"
    elif sdk_ready; then
      say "  [ok  ] VCNJpeg.kext will be compiled for $build from KEXT_SDK"
    elif [[ -f "$jpeg_bin" ]]; then
      say "  [FAIL] VCNJpeg.kext binary is stale (lacks $build) and KEXT_SDK missing (run with --fetch-sdk or --kext-sdk DIR)"
      fail=1
    else
      say "  [FAIL] VCNJpeg.kext not built and KEXT_SDK missing (run with --fetch-sdk or --kext-sdk DIR)"
      fail=1
    fi
  fi

  if (( DO_LEGACY )); then
    step "Block 2: VCN0 Legacy Hardware Decoders (MPEG-2, VC-1, MPEG-4)"
    if legacy_build_supported; then say "  [ok  ] $build validated for legacy decoders"
    else say "  [FAIL] $build not validated for legacy decoders in validated-builds.json"; fail=1; fi
    for pair in "vtmpeg2:$MPEG2_B" "vtvc1:$VC1_B" "vtmpeg4:$MPEG4_B"; do
      local dir=${pair%%:*} b=${pair##*:}
      local st_sys="not installed"; [[ -d "/$PLUGDIR/$b" ]] && st_sys="installed"
      local st_repo="will build"; [[ -d "$ROOT_DIR/$dir/build/$b" ]] && st_repo="built"
      say "  [ok  ] $b: /System=$st_sys, repo=$st_repo"
    done
  fi

  if (( DO_HEVC10 )); then
    step "Block 3: VCNEncodeFix 1.7.0 + VCNHEVC10 (-vcnhevc10)"
    local enc_res="$ROOT_DIR/installer/build/AMD VCN Video Decoders.app/Contents/Resources"
    if [[ -d "$enc_res/VCNEncodeFix" ]]; then
      local ej=$(/bin/zsh "$INST_DIR/encode-engine.sh" check --res "$enc_res" 2>/dev/null || true)
      local esum=$(print -r -- "$ej" | /usr/bin/python3 -c 'import json,sys; d=json.load(sys.stdin); print("canInstall=%s, service=%s, kext=%s" % (d.get("canInstall"), d.get("service"), d.get("kext")))' 2>/dev/null || echo unavailable)
      say "  [info] encode-engine: $esum"
    fi
    local h10=$(/usr/sbin/ioreg -rd1 -c IOResources -k VCNHEVC10 2>/dev/null | awk -F'"' '$2 == "VCNHEVC10" {print $4}')
    say "  [info] IOResources VCNHEVC10: ${h10:-not published}"
    if /usr/sbin/nvram boot-args 2>/dev/null | grep -qw -- '-vcnhevc10'; then
      say "  [ok  ] live NVRAM boot-args contains -vcnhevc10"
    else
      say "  [WARN] live NVRAM boot-args missing -vcnhevc10 (install --hevc10 --efi diskNsM adds it to OpenCore)"
    fi
  fi

  if [[ -n $EFI_MOUNT && -f "$EFI_MOUNT/EFI/OC/config.plist" ]]; then
    step "OpenCore config.plist ($EFI_MOUNT/EFI/OC/config.plist)"
    oc_plist_edit status "$EFI_MOUNT/EFI/OC/config.plist"
  else
    step "Available EFI Partitions"
    /usr/sbin/diskutil list 2>/dev/null | awk '$2 == "EFI" { print "  " $0 }'
  fi

  return $fail
}

# ---- Rebuild VCNVTLoader.kext covering ALL bundles installed on /System --------------------
update_loader_kext_on_efi() {
  (( !DO_JPEG && !DO_LEGACY )) && return 0
  if ! sdk_ready; then
    say "note: KEXT_SDK not present; skipping VCNVTLoader.kext rebuild (ensure amfi_get_out_of_my_way=0x1 or AMFIPass is active, or re-run with --fetch-sdk --efi ...)"
    return 0
  fi
  local -a bundles=()
  local b
  for b in $AV1_B $VP9_B $JPEG_B $MPEG2_B $VC1_B $MPEG4_B; do
    if [[ -d "$MNT/$PLUGDIR/$b" ]]; then bundles+=("$MNT/$PLUGDIR/$b")
    elif [[ -d "/$PLUGDIR/$b" ]]; then bundles+=("/$PLUGDIR/$b")
    fi
  done
  step "Rebuilding VCNVTLoader.kext for AV1, VP9, and ${#bundles} extra bundle(s)"
  KEXT_SDK="$SDK_DIR" /bin/zsh "$ROOT_DIR/vcnvtkext/build.sh" "${bundles[@]}" || die "VCNVTLoader.kext build failed"
  install_kext_to_efi "$ROOT_DIR/vcnvtkext/build/VCNVTLoader.kext" "VCNVTLoader.kext"
  oc_plist_edit add-kext "$EFI_MP/EFI/OC/config.plist" "VCNVTLoader.kext" "Contents/MacOS/VCNVTLoader" "AMD VCN VideoToolbox plug-in loader"
}

# ---- Install -------------------------------------------------------------------------------
do_install() {
  if (( FETCH_SDK )); then do_fetch_sdk; fi
  do_check || { (( DO_JPEG || DO_LEGACY || DO_HEVC10 )) && die "preflight failed (see FAIL lines above)"; }

  if (( !YES )); then
    [[ -t 0 ]] || die "not a terminal: pass --yes to install without prompting"
    local a; read -r "a?Apply selected changes now? [y/N] "; [[ $a == [yY]* ]] || { say "Cancelled."; exit 1; }
  fi
  if (( EUID != 0 )); then
    say "Administrator rights required; re-running with sudo..."
    exec /usr/bin/sudo /bin/zsh "$SCRIPT_PATH" install \
      $( (( DO_JPEG )) && print -- --jpeg ) \
      $( (( DO_LEGACY )) && print -- --legacy ) \
      $( (( DO_HEVC10 )) && print -- --hevc10 ) \
      $( [[ -n $EFI_ID ]] && print -- --efi "$EFI_ID" ) \
      $( [[ -n $EFI_MOUNT ]] && print -- --efi-mount "$EFI_MOUNT" ) \
      --kext-sdk "$SDK_DIR" --yes
  fi

  # 1. Build missing bundles & kexts before touching /System or EFI
  if (( DO_JPEG )); then
    [[ -d "$ROOT_DIR/vtjpeg/build/$JPEG_B" ]] || /bin/zsh "$ROOT_DIR/vtjpeg/build.sh" || die "vtjpeg/build.sh failed"
    if sdk_ready; then
      step "Building VCNJpeg.kext"
      KEXT_SDK="$SDK_DIR" /bin/zsh "$ROOT_DIR/vcnjpegkext/build.sh" || die "vcnjpegkext/build.sh failed"
    else
      local jb="$ROOT_DIR/vcnjpegkext/build/VCNJpeg.kext/Contents/MacOS/VCNJpeg"
      [[ -f "$jb" ]] && /usr/bin/strings "$jb" 2>/dev/null | grep -q "$(macos_build)" \
        || die "VCNJpeg.kext is missing or stale for $(macos_build); pass --fetch-sdk or --kext-sdk DIR"
    fi
  fi
  if (( DO_LEGACY )); then
    [[ -d "$ROOT_DIR/vtmpeg2/build/$MPEG2_B" ]] || /bin/bash "$ROOT_DIR/vtmpeg2/build.sh" || die "vtmpeg2/build.sh failed"
    [[ -d "$ROOT_DIR/vtvc1/build/$VC1_B" ]] || /bin/bash "$ROOT_DIR/vtvc1/build.sh" || die "vtvc1/build.sh failed"
    [[ -d "$ROOT_DIR/vtmpeg4/build/$MPEG4_B" ]] || /bin/bash "$ROOT_DIR/vtmpeg4/build.sh" || die "vtmpeg4/build.sh failed"
  fi

  # 2. System volume bundles (single APFS snapshot for both --jpeg and --legacy)
  if (( DO_JPEG || DO_LEGACY )); then
    authroot_disabled || die "authenticated-root must be disabled to install into /System"
    step "Installing extra VideoToolbox decoder bundles into /System"
    mount_system || die "could not mount system volume"
    local vol=$(system_volume)
    require_volume_matches_root "$vol"
    update_staged "$vol" && die "a macOS update is staged; clear it before installing"
    (( DO_JPEG )) && install_extra_bundle "$ROOT_DIR/vtjpeg/build/$JPEG_B" "$JPEG_B"
    if (( DO_LEGACY )); then
      install_extra_bundle "$ROOT_DIR/vtmpeg2/build/$MPEG2_B" "$MPEG2_B"
      install_extra_bundle "$ROOT_DIR/vtvc1/build/$VC1_B" "$VC1_B"
      install_extra_bundle "$ROOT_DIR/vtmpeg4/build/$MPEG4_B" "$MPEG4_B"
    fi
    bless_and_verify "extra VCN decoders"
  fi

  # 3. OpenCore EFI updates (VCNJpeg.kext, VCNVTLoader.kext, VCNEncodeFloor.kext, -vcnhevc10)
  if [[ -n $EFI_ID || -n $EFI_MOUNT ]]; then
    efi_open
    if (( DO_JPEG )); then
      step "Installing VCNJpeg.kext to OpenCore EFI"
      install_kext_to_efi "$ROOT_DIR/vcnjpegkext/build/VCNJpeg.kext" "VCNJpeg.kext"
      oc_plist_edit add-kext "$EFI_MP/EFI/OC/config.plist" "VCNJpeg.kext" "Contents/MacOS/VCNJpeg" "AMD VCN hardware JPEG block"
    fi
    update_loader_kext_on_efi
  elif (( DO_JPEG || DO_HEVC10 )); then
    say "note: no --efi / --efi-mount given; OpenCore EFI kexts and -vcnhevc10 boot-arg were not updated"
  fi

  # 4. Block 3: VCNEncodeFix 1.7.0 service + kext + -vcnhevc10 boot-arg
  if (( DO_HEVC10 )); then
    step "Installing VCNEncodeFix 1.7.0 + enabling -vcnhevc10"
    local enc_ver=$(<"$ROOT_DIR/vcnencodefix/VERSION")
    local enc_pkg="$ROOT_DIR/vcnencodefix/dist/VCNEncodeFix-$enc_ver"
    local enc_tmp=""
    if [[ ! -d "$enc_pkg" ]]; then
      local enc_zip="$ROOT_DIR/vcnencodefix/prebuilt/VCNEncodeFix-$enc_ver.zip"
      [[ -f "$enc_zip" ]] || die "missing $enc_pkg and $enc_zip"
      enc_tmp=$(mktemp -d /tmp/vcn-encfix.XXXXXX)
      /usr/bin/ditto -x -k "$enc_zip" "$enc_tmp" || { rm -rf "$enc_tmp"; die "could not unpack $enc_zip"; }
      enc_pkg="$enc_tmp/VCNEncodeFix-$enc_ver"
    fi
    if [[ -n $EFI_MP ]]; then
      # Normalize any manually-added VCNEncodeFloor.kext entry (e.g. empty MinKernel) to 23.0.0 expected by vcnencodefix 1.7.0
      oc_plist_edit add-kext "$EFI_MP/EFI/OC/config.plist" "VCNEncodeFloor.kext" "Contents/MacOS/VCNEncodeFloor" "VCNEncodeFix: VCN encode clock floor" "23.0.0"
      /bin/zsh "$enc_pkg/install.sh" --efi "$EFI_MP" || { [[ -n $enc_tmp ]] && rm -rf "$enc_tmp"; die "VCNEncodeFix install failed"; }
      oc_plist_edit add-arg "$EFI_MP/EFI/OC/config.plist" "-vcnhevc10"
    else
      /bin/zsh "$enc_pkg/install.sh" || { [[ -n $enc_tmp ]] && rm -rf "$enc_tmp"; die "VCNEncodeFix install failed"; }
    fi
    [[ -n $enc_tmp ]] && rm -rf "$enc_tmp" 
  fi

  step "Done"
  say "Reboot to activate all installed kexts, /System decoder bundles, and -vcnhevc10."
}

# ---- Uninstall -----------------------------------------------------------------------------
do_uninstall() {
  if (( !YES )); then
    [[ -t 0 ]] || die "not a terminal: pass --yes to uninstall without prompting"
    local a; read -r "a?Remove selected extra VCN components now? [y/N] "; [[ $a == [yY]* ]] || { say "Cancelled."; exit 1; }
  fi
  if (( EUID != 0 )); then
    say "Administrator rights required; re-running with sudo..."
    exec /usr/bin/sudo /bin/zsh "$SCRIPT_PATH" uninstall \
      $( (( DO_JPEG )) && print -- --jpeg ) \
      $( (( DO_LEGACY )) && print -- --legacy ) \
      $( (( DO_HEVC10 )) && print -- --hevc10 ) \
      $( (( REMOVE_ENC )) && print -- --remove-encodefix ) \
      $( [[ -n $EFI_ID ]] && print -- --efi "$EFI_ID" ) \
      $( [[ -n $EFI_MOUNT ]] && print -- --efi-mount "$EFI_MOUNT" ) \
      --yes
  fi

  if (( DO_JPEG || DO_LEGACY )); then
    authroot_disabled || die "authenticated-root must be disabled to modify /System"
    step "Removing extra decoder bundles from /System"
    mount_system || die "could not mount system volume"
    local vol=$(system_volume)
    require_volume_matches_root "$vol"
    local removed=0 b
    local -a targets=()
    (( DO_JPEG )) && targets+=($JPEG_B)
    (( DO_LEGACY )) && targets+=($MPEG2_B $VC1_B $MPEG4_B)
    for b in "${targets[@]}"; do
      if [[ -e "$MNT/$PLUGDIR/$b" ]]; then
        safe_rm_extra_bundle "$MNT/$PLUGDIR/$b" || die "failed removing $b"
        removed=1
      fi
      if [[ -e "$MNT/$ALIASDIR/$b" || -L "$MNT/$ALIASDIR/$b" ]]; then
        safe_rm_extra_alias "$MNT/$ALIASDIR/$b" || die "failed removing alias $b"
        removed=1
      fi
    done
    if (( removed )); then
      bless_and_verify "removal of extra VCN decoders"
    else
      say "none of the selected extra decoder bundles were present on /System"
    fi
  fi

  if [[ -n $EFI_ID || -n $EFI_MOUNT ]]; then
    efi_open
    if (( DO_JPEG )); then
      step "Removing VCNJpeg.kext from OpenCore EFI"
      oc_plist_edit remove-kext "$EFI_MP/EFI/OC/config.plist" "VCNJpeg.kext"
      rm -rf "$EFI_MP/EFI/OC/Kexts/VCNJpeg.kext"
    fi
    if (( DO_HEVC10 )); then
      step "Removing -vcnhevc10 from OpenCore config.plist"
      oc_plist_edit remove-arg "$EFI_MP/EFI/OC/config.plist" "-vcnhevc10"
      if (( REMOVE_ENC )); then
        local enc_ver=$(<"$ROOT_DIR/vcnencodefix/VERSION")
        /bin/zsh "$ROOT_DIR/vcnencodefix/dist/VCNEncodeFix-$enc_ver/uninstall.sh" --efi "$EFI_MP"
      fi
    fi
  elif (( DO_HEVC10 && REMOVE_ENC )); then
    local enc_ver=$(<"$ROOT_DIR/vcnencodefix/VERSION")
    /bin/zsh "$ROOT_DIR/vcnencodefix/dist/VCNEncodeFix-$enc_ver/uninstall.sh"
  fi

  step "Done"
  say "Reboot to apply snapshot and OpenCore changes."
}

case "$CMD" in
  check)        do_check ;;
  fetch-sdk)    do_fetch_sdk ;;
  install)      do_install ;;
  uninstall)    do_uninstall ;;
  plist-helper) oc_plist_edit "${PLIST_ARGS[@]}" ;;
  *) die "unknown command '$CMD' (expected check, fetch-sdk, install, or uninstall)" ;;
esac
