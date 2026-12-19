#!/bin/zsh
# Host unit tests for installer/cli/vcn-extras.sh (OpenCore config.plist edits,
# kext ordering after Lilu, -vcnhevc10 NVRAM Add/Delete, idempotency, backups,
# and strict bundle-deletion safety guards). Touches no live system or EFI.
emulate -L zsh
setopt err_exit no_unset pipe_fail

ROOT=${0:A:h:h}
EXTRAS=$ROOT/installer/cli/vcn-extras.sh
fails=0
pass() { print -r -- "PASS $1"; }
fail() { print -r -- "FAIL $1"; fails=$((fails + 1)); }

zsh -n "$EXTRAS" && pass "vcn-extras.sh syntax check" || fail "vcn-extras.sh syntax check"

TMP=$(mktemp -d /tmp/vcn-extrastest.XXXXXX)
trap "rm -rf '$TMP'" EXIT

# Create a minimal valid OpenCore config.plist
CFG=$TMP/config.plist
python3 - "$CFG" <<'PY'
import plistlib, sys
cfg = {
    "Kernel": {
        "Add": [
            {"Arch": "x86_64", "BundlePath": "Lilu.kext", "Enabled": True, "ExecutablePath": "Contents/MacOS/Lilu", "PlistPath": "Contents/Info.plist"},
            {"Arch": "x86_64", "BundlePath": "WhateverGreen.kext", "Enabled": True, "ExecutablePath": "Contents/MacOS/WhateverGreen", "PlistPath": "Contents/Info.plist"},
        ]
    },
    "NVRAM": {
        "Add": {
            "7C436110-AB2A-4BBB-A880-FE41995C9F82": {
                "boot-args": "-v agdpmod=pikera amfi_get_out_of_my_way=0x1"
            }
        },
        "Delete": {
            "7C436110-AB2A-4BBB-A880-FE41995C9F82": ["UIScale"]
        }
    }
}
with open(sys.argv[1], "wb") as f:
    plistlib.dump(cfg, f)
PY

# 1. Add VCNJpeg.kext & VCNVTLoader.kext -> both enabled and strictly after Lilu.kext
/bin/zsh "$EXTRAS" plist-helper add-kext "$CFG" "VCNJpeg.kext" "Contents/MacOS/VCNJpeg" "AMD VCN JPEG" >/dev/null
/bin/zsh "$EXTRAS" plist-helper add-kext "$CFG" "VCNVTLoader.kext" "Contents/MacOS/VCNVTLoader" "AMD VCN Loader" >/dev/null
# Idempotent re-add
/bin/zsh "$EXTRAS" plist-helper add-kext "$CFG" "VCNJpeg.kext" "Contents/MacOS/VCNJpeg" "AMD VCN JPEG" >/dev/null

python3 - "$CFG" <<'PY' && pass "add-kext places VCNJpeg and VCNVTLoader after Lilu without duplicates" || fail "add-kext ordering/dedup"
import plistlib, sys
d = plistlib.load(open(sys.argv[1], "rb"))
names = [x["BundlePath"] for x in d["Kernel"]["Add"]]
assert names.count("VCNJpeg.kext") == 1, names
assert names.count("VCNVTLoader.kext") == 1, names
assert names.index("Lilu.kext") < names.index("VCNJpeg.kext"), names
assert names.index("Lilu.kext") < names.index("VCNVTLoader.kext"), names
for x in d["Kernel"]["Add"]:
    if x["BundlePath"] in ("VCNJpeg.kext", "VCNVTLoader.kext"):
        assert x["Enabled"] is True
PY

# 2. Add -vcnhevc10 boot-arg + NVRAM>Delete boot-args, idempotent on second call
/bin/zsh "$EXTRAS" plist-helper add-arg "$CFG" "-vcnhevc10" >/dev/null
/bin/zsh "$EXTRAS" plist-helper add-arg "$CFG" "-vcnhevc10" >/dev/null

python3 - "$CFG" <<'PY' && pass "add-arg appends -vcnhevc10 once and adds boot-args to NVRAM>Delete" || fail "add-arg check"
import plistlib, sys
g = "7C436110-AB2A-4BBB-A880-FE41995C9F82"
d = plistlib.load(open(sys.argv[1], "rb"))
tokens = d["NVRAM"]["Add"][g]["boot-args"].split()
assert tokens.count("-vcnhevc10") == 1, tokens
assert "agdpmod=pikera" in tokens
assert "boot-args" in d["NVRAM"]["Delete"][g]
PY

# 3. Backup created & valid plist
plutil -lint -s "$CFG" && [[ -n $(print -r -- $TMP/config.plist.backup-*(N)) ]] \
  && pass "backup file created and updated config.plist passes plutil -lint" \
  || fail "backup/plutil check"

# 4. Remove VCNJpeg.kext and -vcnhevc10 cleanly
/bin/zsh "$EXTRAS" plist-helper remove-kext "$CFG" "VCNJpeg.kext" >/dev/null
/bin/zsh "$EXTRAS" plist-helper remove-arg "$CFG" "-vcnhevc10" >/dev/null

python3 - "$CFG" <<'PY' && pass "remove-kext and remove-arg cleanly restore config.plist" || fail "remove check"
import plistlib, sys
g = "7C436110-AB2A-4BBB-A880-FE41995C9F82"
d = plistlib.load(open(sys.argv[1], "rb"))
names = [x["BundlePath"] for x in d["Kernel"]["Add"]]
assert "VCNJpeg.kext" not in names and "Lilu.kext" in names and "WhateverGreen.kext" in names
tokens = d["NVRAM"]["Add"][g]["boot-args"].split()
assert "-vcnhevc10" not in tokens and "agdpmod=pikera" in tokens
PY

# 5. Refuse config.plist without enabled Lilu.kext
CFG_NOLILU=$TMP/nolilu.plist
python3 - "$CFG_NOLILU" <<'PY'
import plistlib, sys
plistlib.dump({"Kernel": {"Add": []}}, open(sys.argv[1], "wb"))
PY
if /bin/zsh "$EXTRAS" plist-helper add-kext "$CFG_NOLILU" "VCNJpeg.kext" "Contents/MacOS/VCNJpeg" "x" >/dev/null 2>&1; then
  fail "should refuse OpenCore config without Lilu.kext"
else
  pass "refuses OpenCore config without enabled Lilu.kext"
fi

# 6. Verify safe_rm_extra_bundle refuses Apple and AV1/VP9 paths
zsh -c '
  source <(awk "/^safe_rm_extra_bundle\\(\\)/,/^}/" "'"$EXTRAS"'")
  ! safe_rm_extra_bundle "/System/Library/Video/Plug-Ins" 2>/dev/null &&
  ! safe_rm_extra_bundle "/System/Library/Video/Plug-Ins/AppleGVAHEVCDecoder.bundle" 2>/dev/null &&
  ! safe_rm_extra_bundle "/System/Library/Video/Plug-Ins/AV1VCNDecoder.bundle" 2>/dev/null &&
  ! safe_rm_extra_bundle "/System/Library/Video/Plug-Ins/VP9VCNDecoder.bundle" 2>/dev/null
' && pass "safe_rm_extra_bundle refuses Apple, directory, and AV1/VP9 paths" \
  || fail "safe_rm_extra_bundle guard"

# 7. Normalize VCNEncodeFloor.kext MinKernel -> 23.0.0 so vcnencodefix efi-check accepts it
/bin/zsh "$EXTRAS" plist-helper add-kext "$CFG" "VCNEncodeFloor.kext" "Contents/MacOS/VCNEncodeFloor" "VCNEncodeFix: VCN encode clock floor" "23.0.0" >/dev/null
if [[ -x "$ROOT/vcnencodefix/dist/VCNEncodeFix-1.7.0/bin/vcnencodefix" ]]; then
  "$ROOT/vcnencodefix/dist/VCNEncodeFix-1.7.0/bin/vcnencodefix" efi-check "$CFG" | grep -q 'settings as expected'     && pass "VCNEncodeFloor.kext normalized to MinKernel 23.0.0 passes vcnencodefix efi-check"     || fail "VCNEncodeFloor.kext efi-check"
fi

(( fails == 0 )) && { print "all vcn-extras tests passed"; exit 0; }
print "$fails test(s) failed"
exit 1
