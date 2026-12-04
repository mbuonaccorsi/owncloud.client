#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 ownCloud GmbH
#
# Repeatable checks for the macOS File Provider packaging and the development signing,
# installing and branding scripts (W1-D): admin/osx/{sign_dev,install_dev,setup_dev_branding}.sh,
# cmake/modules/OCMacDevSign.cmake and the extension's Info.plist / entitlements wiring; the live
# gates' probe in the bundle and the guard of test/fileprovider/live_gate_l0.sh (W2-P) and
# live_gate_l1.sh (W3-P).
#
# Usage: test_dev_packaging.sh [stage...]
#   scripts     (default) sign_dev.sh, install_dev.sh, setup_dev_branding.sh and
#               live_gate_l0.sh / live_gate_l1.sh --dry-run against synthetic bundles and a
#               throwaway git worktree: seconds, needs nothing built
#   gate_l1     only live_gate_l1.sh --dry-run (the guard's refusals) against synthetic bundles
#   gate_l2     only live_gate_l2.sh --dry-run (the guard's refusals, the L2 checks) against synthetic bundles
#   configure   scratch CMake configures (no client build) and an xcodebuild of the extension
#               with exactly the command line CMake generated, for several team/identity
#               settings: Info.plist, entitlements, peer team: a minute or two
#   build       the real bundle in $OC_TEST_BUILD_DIR after the mac_sign_dev target (ad hoc only):
#               signed entitlements of the extension, the app, Finder Sync and the probe
#   toggle      BUILD_FILE_PROVIDER ON -> OFF, and BUILD_TESTING off, in $OC_TEST_BUILD_DIR:
#               leftovers are removed, and kept when "mac" is requested explicitly. REWRITES that
#               build dir's configuration (restored to ON at the end) and rebuilds: slow
#   all         every stage
#
# Env:
#   OC_TEST_BUILD_DIR  an already configured and built dir with BUILD_FILE_PROVIDER=ON and
#                      OC_CODESIGN_IDENTITY=- (default: <checkout>/build-fp); stages build, toggle
#   OC_DEPS_DIR        the shared Conan deps with oc-build.sh (default: <main checkout>/build-deps);
#                      stages configure, build, toggle
#   OC_TEST_KEEP=1     keep the scratch directory
#
# Nothing here launches an app or the probe, runs pluginkit, installs outside the scratch directory
# or signs with anything but the ad hoc identity: sign_dev.sh runs against a stub codesign when it
# is given an identity name. Exit status is the number of failed checks (capped at 100).
set -uo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
root="$(cd "$here/../.." && pwd -P)"
main_root="$(cd "$(git -C "$root" rev-parse --git-common-dir)/.." && pwd -P)"
deps="${OC_DEPS_DIR:-$main_root/build-deps}"
build_dir="${OC_TEST_BUILD_DIR:-$root/build-fp}"
work="$(mktemp -d "${TMPDIR:-/tmp}/oc-dev-packaging.XXXXXX")"
work="$(cd "$work" && pwd -P)"
worktree=""

cleanup() {
    if [ -n "$worktree" ]; then
        git -C "$root" worktree remove --force "$worktree" >/dev/null 2>&1
        git -C "$root" worktree prune
    fi
    if [ "${OC_TEST_KEEP:-0}" = 1 ]; then echo "kept $work"; else rm -rf "$work"; fi
}
trap cleanup EXIT

PB=/usr/libexec/PlistBuddy
passed=0; failed=0; skipped=0
RC=0; OUT=""

pass() { passed=$((passed + 1)); }
fail() { failed=$((failed + 1)); printf 'FAIL: %s\n' "$1" >&2; [ -z "${2:-}" ] || printf '      %s\n' "$2" >&2; }
skip() { skipped=$((skipped + 1)); printf 'SKIP: %s\n' "$1"; }
section() { printf '\n== %s\n' "$1"; }

# run <command...>: RC and OUT (stdout and stderr) of the command
run() { OUT="$("$@" 2>&1)"; RC=$?; }

assert_eq() { # name expected actual
    if [ "$2" = "$3" ]; then pass; else fail "$1" "expected '$2', got '$3'"; fi
}
assert_contains() { # name text needle
    case "$2" in *"$3"*) pass ;; *) fail "$1" "expected to contain '$3', got: $2" ;; esac
}
assert_not_contains() {
    case "$2" in *"$3"*) fail "$1" "must not contain '$3', got: $2" ;; *) pass ;; esac
}
assert_rc_ok() { if [ "$RC" -eq 0 ]; then pass; else fail "$1" "exit $RC: $OUT"; fi; }
assert_rc_refused() { # name [message fragment]
    if [ "$RC" -eq 0 ]; then fail "$1" "expected a refusal, exit 0: $OUT"; return; fi
    if [ -n "${2:-}" ]; then assert_contains "$1 (message)" "$OUT" "$2"; else pass; fi
}
assert_exists() { if [ -e "$2" ]; then pass; else fail "$1" "missing: $2"; fi; }
assert_absent() { if [ -e "$2" ] || [ -L "$2" ]; then fail "$1" "must not exist: $2"; else pass; fi; }

# plist_get <plist> <:Key:Path>: prints the value, status 1 when the key is absent
plist_get() { "$PB" -c "Print $2" "$1" 2>/dev/null; }
# plist_assert <name> <plist> <:Key:Path> <expected>: the key exists and has exactly this value
plist_assert() {
    local value
    if value="$(plist_get "$2" "$3")"; then assert_eq "$1" "$4" "$value"; else fail "$1" "$3 is missing in $2"; fi
}
# ent_dump <signed code> <out file>: its entitlements as a plist, empty file when it has none
ent_dump() { codesign -d --entitlements :- "$1" >"$2" 2>/dev/null; }

# ---------------------------------------------------------------------------------------------
# Synthetic bundles
# ---------------------------------------------------------------------------------------------

mkdir -p "$work/bin" "$work/stub" "$work/nolaunch"

# A Mach-O that records that it was started. It is every bundle's executable, so a test
# would notice an installer or signer launching the app.
LAUNCH_MARKER="$work/LAUNCHED"
cat > "$work/launcher.c" <<'C'
#include <stdio.h>
int main(void) { FILE *f = fopen(MARKER, "a"); if (f) { fputs("started\n", f); fclose(f); } return 0; }
C
cc -DMARKER="\"$LAUNCH_MARKER\"" -o "$work/bin/launcher" "$work/launcher.c" 2>"$work/cc.err" || { cat "$work/cc.err" >&2; echo "cannot compile the launcher stub (needs Xcode command line tools)" >&2; exit 100; }

# Commands that would start or register something: only recorded, and they fail.
for cmd in open launchctl pluginkit lsregister osascript killall fileproviderctl; do
    printf '#!/bin/sh\necho "%s $*" >> "%s"\nexit 1\n' "$cmd" "$work/LAUNCH_CALLS" > "$work/nolaunch/$cmd"
    chmod +x "$work/nolaunch/$cmd"
done

# lsregister and pluginkit for install_dev.sh --register: recorded; the ones in register-fail fail.
mkdir -p "$work/register" "$work/register-fail"
for cmd in lsregister pluginkit; do
    printf '#!/bin/sh\necho "%s $*" >> "%s"\nexit 0\n' "$cmd" "$work/REGISTER_CALLS" > "$work/register/$cmd"
    printf '#!/bin/sh\necho "%s $*" >> "%s"\nexit 1\n' "$cmd" "$work/REGISTER_CALLS" > "$work/register-fail/$cmd"
    chmod +x "$work/register/$cmd" "$work/register-fail/$cmd"
done

# codesign stand-in for sign_dev.sh: records every call; -dv reports $STUB_TEAM as the signed team.
cat > "$work/stub/codesign" <<'SH'
#!/bin/sh
echo "$*" >> "$STUB_LOG"
if [ "$1" = "-dv" ]; then
    echo "Executable=/stub" >&2
    echo "TeamIdentifier=${STUB_TEAM:-not set}" >&2
fi
exit 0
SH
chmod +x "$work/stub/codesign"

# mkbundle <dir> <name> <bundle id> <mode>
#   mode: plain       the app only
#         ext:<team>  with FileProviderExt.appex built for peer team <team> ("" = ad hoc), plus
#                     a Finder Sync appex, which has no OCFPTeamIdentifier, and a loose plugin
#         ext:NONE    FileProviderExt.appex without an OCFPTeamIdentifier key
# Creates <dir>/<name>.app and <dir>/ents (the entitlements dir sign_dev.sh expects).
write_entitlements() { # file sandbox(true|false) group
    {
        echo '<?xml version="1.0" encoding="UTF-8"?>'
        echo '<plist version="1.0"><dict>'
        if [ "$2" = true ]; then echo '<key>com.apple.security.app-sandbox</key><true/>'; fi
        echo "<key>com.apple.security.application-groups</key><array><string>$3</string></array>"
        echo '</dict></plist>'
    } > "$1"
}
mkapp_dir() { # dir bundle-name exec-name id
    mkdir -p "$1/Contents/MacOS"
    cp "$work/bin/launcher" "$1/Contents/MacOS/$3"
    "$PB" -c "Add :CFBundleExecutable string $3" -c "Add :CFBundleIdentifier string $4" \
        -c "Add :CFBundlePackageType string $5" "$1/Contents/Info.plist" >/dev/null
}
mkbundle() {
    local dir="$1" name="$2" id="$3" mode="$4" app
    app="$dir/$name.app"
    mkdir -p "$dir/ents"
    mkapp_dir "$app" "$name" "$name" "$id" APPL
    write_entitlements "$dir/ents/app.entitlements" false "ABCDE12345.$id"
    mkdir -p "$app/Contents/Resources"; echo data > "$app/Contents/Resources/data.txt"
    case "$mode" in
        plain) ;;
        ext:*)
            mkapp_dir "$app/Contents/PlugIns/FileProviderExt.appex" x FileProviderExt "$id.FileProviderExt" XPC!
            mkapp_dir "$app/Contents/PlugIns/FinderSyncExt.appex" x FinderSyncExt "$id.FinderSyncExt" XPC!
            if [ "${mode#ext:}" != NONE ]; then
                "$PB" -c "Add :OCFPTeamIdentifier string ${mode#ext:}" "$app/Contents/PlugIns/FileProviderExt.appex/Contents/Info.plist" >/dev/null
            fi
            cp "$work/bin/launcher" "$app/Contents/PlugIns/vfs_plugin.so"
            write_entitlements "$dir/ents/FileProviderExt.entitlements" true "ABCDE12345.$id"
            write_entitlements "$dir/ents/FinderSyncExt.entitlements" true "ABCDE12345.$id"
            ;;
        *) echo "bad mode $mode" >&2; exit 100 ;;
    esac
}

# add_probe <app>: the live gates' probe (test/fileprovider) in Contents/MacOS; the launcher stub,
# so a test would notice it being started
PROBE=owncloud-fpprobe
add_probe() { cp "$work/bin/launcher" "$1/Contents/MacOS/$PROBE"; }

# sign_log_calls: the codesign calls that sign (not -dv / --verify)
sign_calls() { grep -c -- '--sign' "$STUB_LOG" 2>/dev/null || true; }

# ---------------------------------------------------------------------------------------------
# sign_dev.sh
# ---------------------------------------------------------------------------------------------

test_sign_dev() {
    section "sign_dev.sh"
    local sign="$here/sign_dev.sh" d app out
    export STUB_LOG="$work/stub.log"

    # stub_sign <app> <identity> <ents>: runs sign_dev.sh with the stub codesign first on PATH
    stub_sign() { : > "$STUB_LOG"; run env PATH="$work/stub:$PATH" "$sign" "$@"; }

    # -- usage and argument errors: nothing is signed
    d="$work/sd-usage"; mkbundle "$d" App com.example.dev plain; app="$d/App.app"
    stub_sign; assert_rc_refused "no arguments are refused" "usage"
    stub_sign "$app" "-"; assert_rc_refused "two arguments are refused" "usage"
    stub_sign "$d/Missing.app" - "$d/ents"; assert_rc_refused "a non-bundle is refused" "not an app bundle"
    rm "$d/ents/app.entitlements"
    stub_sign "$app" - "$d/ents"; assert_rc_refused "missing app.entitlements is refused" "missing"
    assert_eq "usage errors call no codesign" "0" "$(wc -l < "$STUB_LOG" | tr -d ' ')"

    # -- pre-flight refusals: all before the first codesign call
    d="$work/sd-adhoc-team"; mkbundle "$d" App com.example.dev ext:ABCDE12345; app="$d/App.app"
    stub_sign "$app" - "$d/ents"
    assert_rc_refused "ad hoc identity with an extension built for a team is refused" "built to require team ABCDE12345, but the identity is ad hoc"
    assert_eq "ad hoc vs team: no codesign call" "0" "$(wc -l < "$STUB_LOG" | tr -d ' ')"

    d="$work/sd-real-empty"; mkbundle "$d" App com.example.dev ext:""; app="$d/App.app"
    stub_sign "$app" "Fake Identity" "$d/ents"
    assert_rc_refused "a real identity with an extension built for ad hoc is refused" "built for ad hoc signing (no peer team), but the identity is 'Fake Identity'"
    assert_eq "real vs empty: no codesign call" "0" "$(wc -l < "$STUB_LOG" | tr -d ' ')"

    d="$work/sd-noent"; mkbundle "$d" App com.example.dev ext:""; app="$d/App.app"
    rm "$d/ents/FileProviderExt.entitlements"
    stub_sign "$app" - "$d/ents"
    assert_rc_refused "an appex without configured entitlements is refused" "no entitlements for FileProviderExt.appex"
    assert_eq "missing entitlements: no codesign call" "0" "$(wc -l < "$STUB_LOG" | tr -d ' ')"

    # the refusal is decided for every appex before any is signed: Finder Sync sorts after
    # FileProviderExt, so a pre-flight that signed as it went would already have signed one
    d="$work/sd-noent-2nd"; mkbundle "$d" App com.example.dev ext:""; app="$d/App.app"
    rm "$d/ents/FinderSyncExt.entitlements"
    stub_sign "$app" - "$d/ents"
    assert_rc_refused "a second appex without entitlements is refused" "no entitlements for FinderSyncExt.appex"
    assert_eq "second appex: still no codesign call" "0" "$(wc -l < "$STUB_LOG" | tr -d ' ')"

    # -- stubbed success: the order and shape of the signing calls
    d="$work/sd-ok"; mkbundle "$d" App com.example.dev ext:ABCDE12345; app="$d/App.app"
    STUB_TEAM=ABCDE12345 stub_sign "$app" "Fake Identity" "$d/ents"
    assert_rc_ok "real identity, matching signed team: success"
    assert_contains "success is reported" "$OUT" "Signed $app with 'Fake Identity'"
    local signs; signs="$(grep -- '--sign' "$STUB_LOG")"
    assert_eq "three components and the app are signed" "4" "$(printf '%s\n' "$signs" | wc -l | tr -d ' ')"
    assert_contains "extension signed first, with its own entitlements" \
        "$(printf '%s\n' "$signs" | sed -n 1p)" "--entitlements $d/ents/FileProviderExt.entitlements $app/Contents/PlugIns/FileProviderExt.appex"
    assert_contains "Finder Sync gets its entitlements back" \
        "$(printf '%s\n' "$signs" | sed -n 2p)" "--entitlements $d/ents/FinderSyncExt.entitlements $app/Contents/PlugIns/FinderSyncExt.appex"
    assert_eq "loose plugin signed after the extensions, without entitlements" \
        "--force --sign Fake Identity --timestamp=none $app/Contents/PlugIns/vfs_plugin.so" "$(printf '%s\n' "$signs" | sed -n 3p)"
    assert_contains "the app is signed last, with the app entitlements" \
        "$(printf '%s\n' "$signs" | sed -n 4p)" "--entitlements $d/ents/app.entitlements $app"
    assert_eq "the main executable is not signed on its own" "0" "$(grep -c -- "--sign.* $app/Contents/MacOS/App\$" "$STUB_LOG")"
    assert_eq "the appex executable is not signed on its own" "0" "$(grep -c -- "--sign.*/FileProviderExt.appex/Contents/MacOS" "$STUB_LOG")"
    assert_eq "no --deep and no hardened runtime while signing" "0" "$(printf '%s\n' "$signs" | grep -c -e '--deep' -e 'runtime' -e '--options')"
    assert_contains "the result is verified strictly at the end" "$(tail -1 "$STUB_LOG")" "--verify --strict --deep $app"

    # -- the probe: signed as the app (identifier, entitlements), after the loose code, before the app
    d="$work/sd-probe"; mkbundle "$d" App com.example.dev ext:ABCDE12345; app="$d/App.app"; add_probe "$app"
    STUB_TEAM=ABCDE12345 stub_sign "$app" "Fake Identity" "$d/ents"
    assert_rc_ok "with the probe: success"
    signs="$(grep -- '--sign' "$STUB_LOG")"
    assert_eq "with the probe: five signing calls" "5" "$(printf '%s\n' "$signs" | wc -l | tr -d ' ')"
    assert_eq "the probe is signed after the loose code, with the app's identifier and entitlements" \
        "--force --sign Fake Identity --timestamp=none --identifier com.example.dev --entitlements $d/ents/app.entitlements $app/Contents/MacOS/$PROBE" \
        "$(printf '%s\n' "$signs" | sed -n 4p)"
    assert_contains "with the probe: the app is still signed last" "$(printf '%s\n' "$signs" | sed -n 5p)" "--entitlements $d/ents/app.entitlements $app"
    assert_eq "the probe is signed exactly once (not as loose code)" "1" "$(grep -c -- "--sign.*/Contents/MacOS/$PROBE\$" "$STUB_LOG")"
    STUB_TEAM=ZZZZZ99999 stub_sign "$app" "Fake Identity" "$d/ents"
    assert_rc_refused "with the probe: the team mismatch is still refused" "signs with team 'ZZZZZ99999', but the build requires team 'ABCDE12345'"
    d="$work/sd-probe-adhoc-team"; mkbundle "$d" App com.example.dev ext:ABCDE12345; app="$d/App.app"; add_probe "$app"
    stub_sign "$app" - "$d/ents"
    assert_rc_refused "with the probe: ad hoc vs a team build is still refused before signing" "built to require team ABCDE12345, but the identity is ad hoc"
    assert_eq "with the probe: no codesign call" "0" "$(wc -l < "$STUB_LOG" | tr -d ' ')"
    d="$work/sd-ok"; app="$d/App.app"

    # trailing slash on the bundle
    STUB_TEAM=ABCDE12345 stub_sign "$app/" "Fake Identity" "$d/ents"
    assert_rc_ok "a trailing slash on the bundle is accepted"

    # -- post-sign TeamIdentifier check
    STUB_TEAM=ZZZZZ99999 stub_sign "$app" "Fake Identity" "$d/ents"
    assert_rc_refused "a signed team that differs from the peer team is refused" "signs with team 'ZZZZZ99999', but the build requires team 'ABCDE12345'"
    assert_eq "mismatch: the bundle was signed before the check" "4" "$(sign_calls)"
    assert_eq "mismatch: never reported as verified" "0" "$(grep -c -e '--verify' "$STUB_LOG")"
    assert_not_contains "mismatch: no success message" "$OUT" "Signed $app"

    STUB_TEAM="" stub_sign "$app" "Fake Identity" "$d/ents"   # codesign prints "not set"
    assert_rc_refused "a signature without a team when one is required is refused" "signs with team '', but the build requires team 'ABCDE12345'"

    d="$work/sd-ok-adhoc-stub"; mkbundle "$d" App com.example.dev ext:""; app="$d/App.app"
    STUB_TEAM="" stub_sign "$app" - "$d/ents"
    assert_rc_ok "ad hoc: an unset team matches the empty peer team"
    STUB_TEAM=ABCDE12345 stub_sign "$app" - "$d/ents"
    assert_rc_refused "ad hoc: a team in the signature is refused" "signs with team 'ABCDE12345', but the build requires team ''"

    # an app without a File Provider extension has no peer team to check, and no -dv call
    d="$work/sd-plain"; mkbundle "$d" App com.example.dev plain; app="$d/App.app"
    stub_sign "$app" "Fake Identity" "$d/ents"
    assert_rc_ok "no extension, real identity: signs without a team check"
    assert_eq "no extension: no -dv call" "0" "$(grep -c -e '^-dv' "$STUB_LOG")"

    # an appex without OCFPTeamIdentifier (Finder Sync, or an older extension) is not checked
    d="$work/sd-nokey"; mkbundle "$d" App com.example.dev ext:NONE; app="$d/App.app"
    stub_sign "$app" "Fake Identity" "$d/ents"
    assert_rc_ok "appexes without OCFPTeamIdentifier are not team-checked"

    # -- real ad hoc signing of a synthetic bundle
    d="$work/sd-real"; mkbundle "$d" App com.example.dev ext:""; app="$d/App.app"; add_probe "$app"
    run "$sign" "$app" - "$d/ents"
    assert_rc_ok "ad hoc signing of the synthetic bundle"
    run codesign --verify --strict --deep "$app"; assert_rc_ok "the ad hoc signed app verifies"
    run codesign --verify --strict "$app/Contents/PlugIns/FileProviderExt.appex"; assert_rc_ok "the ad hoc signed extension verifies"
    ent_dump "$app/Contents/PlugIns/FileProviderExt.appex" "$d/fp.ent"
    plist_assert "signed extension: sandbox on" "$d/fp.ent" ":com.apple.security.app-sandbox" true
    plist_assert "signed extension: app group" "$d/fp.ent" ":com.apple.security.application-groups:0" "ABCDE12345.com.example.dev"
    assert_absent_key() { if plist_get "$2" "$3" >/dev/null; then fail "$1" "$3 must not be in $2"; else pass; fi; }
    assert_absent_key "signed extension: no network client" "$d/fp.ent" ":com.apple.security.network.client"
    assert_absent_key "signed extension: no network server" "$d/fp.ent" ":com.apple.security.network.server"
    ent_dump "$app" "$d/app.ent"
    plist_assert "signed app: app group" "$d/app.ent" ":com.apple.security.application-groups:0" "ABCDE12345.com.example.dev"
    assert_absent_key "signed app: not sandboxed" "$d/app.ent" ":com.apple.security.app-sandbox"
    ent_dump "$app/Contents/PlugIns/FinderSyncExt.appex" "$d/fs.ent"
    plist_assert "signed Finder Sync: sandbox on" "$d/fs.ent" ":com.apple.security.app-sandbox" true
    plist_assert "signed Finder Sync: app group" "$d/fs.ent" ":com.apple.security.application-groups:0" "ABCDE12345.com.example.dev"
    run codesign -dv "$app"
    assert_contains "ad hoc signature has no team" "$OUT" "TeamIdentifier=not set"
    run codesign --verify --strict "$app/Contents/MacOS/$PROBE"; assert_rc_ok "the ad hoc signed probe verifies"
    run codesign -dv "$app/Contents/MacOS/$PROBE"
    assert_contains "the probe is signed with the app's identifier" "$OUT" "Identifier=com.example.dev"
    ent_dump "$app/Contents/MacOS/$PROBE" "$d/probe.ent"
    plist_assert "signed probe: app group" "$d/probe.ent" ":com.apple.security.application-groups:0" "ABCDE12345.com.example.dev"
    assert_absent_key "signed probe: not sandboxed" "$d/probe.ent" ":com.apple.security.app-sandbox"
    assert_absent "signing never started the app or the probe" "$LAUNCH_MARKER"
    unset -f assert_absent_key
}

# ---------------------------------------------------------------------------------------------
# install_dev.sh
# ---------------------------------------------------------------------------------------------

# signed_app <dir> <name> <id>: a plain ad hoc signed app bundle <dir>/<name>.app
signed_app() {
    mkbundle "$1" "$2" "$3" plain
    codesign --force --deep --sign - "$1/$2.app" >/dev/null 2>&1
}

test_install_dev() {
    section "install_dev.sh"
    local inst="$here/install_dev.sh" d id=com.example.dev
    # ins <args...>: install_dev.sh with the launch-ish commands stubbed on PATH
    ins() { run env PATH="$work/nolaunch:$PATH" "$inst" "$@"; }
    : > "$work/LAUNCH_CALLS"

    # -- arguments, stock id, signature
    d="$work/in-args"; signed_app "$d" App $id; mkdir -p "$d/dest"
    ins; assert_rc_refused "no arguments are refused" "usage"
    ins a b c; assert_rc_refused "three arguments are refused" "usage"
    ins --register; assert_rc_refused "--register alone is refused" "usage"
    ins --register a b c; assert_rc_refused "--register with three arguments is refused" "usage"
    ins "$d/App.app" --register; assert_rc_refused "--register after the bundle is refused" "no such directory: --register"
    ins "$d/Nope.app" "$d/dest"; assert_rc_refused "a non-bundle is refused" "not an app bundle"
    ins "$d/App.app" "$d/no-such-dir"; assert_rc_refused "a missing destination directory is refused" "no such directory"

    d="$work/in-stock"; signed_app "$d" App com.owncloud.desktopclient; mkdir -p "$d/dest"
    ins "$d/App.app" "$d/dest"
    assert_rc_refused "the stock bundle id is refused" "stock bundle id com.owncloud.desktopclient"
    assert_absent "stock id: nothing installed" "$d/dest/App.app"

    d="$work/in-unsigned"; mkbundle "$d" App $id plain; mkdir -p "$d/dest"
    ins "$d/App.app" "$d/dest"
    assert_rc_refused "an unsigned app is refused" "not validly signed"
    assert_absent "unsigned: nothing installed" "$d/dest/App.app"

    # -- success into a scratch destination, bundle intact, signature kept
    d="$work/in-ok"; signed_app "$d" App $id; mkdir -p "$d/dest"
    ins "$d/App.app" "$d/dest"
    assert_rc_ok "install into an empty destination"
    assert_contains "install reports and does not start" "$OUT" "Installed $id to $d/dest/App.app (not started)"
    run codesign --verify --strict --deep "$d/dest/App.app"; assert_rc_ok "the installed copy verifies"
    assert_eq "the installed copy is identical" "$(codesign -dv "$d/App.app" 2>&1 | sed -n 's/^CDHash=//p')" "$(codesign -dv "$d/dest/App.app" 2>&1 | sed -n 's/^CDHash=//p')"
    ins "$d/App.app/" "$d/dest/"; assert_rc_ok "trailing slashes on both arguments are accepted when replacing the same id"

    # -- same source and destination, however it is spelled; the source survives each refusal
    d="$work/in-same"; signed_app "$d/Inst" App $id; mkdir -p "$d/real"; mv "$d/Inst/App.app" "$d/real/App.app"; rm -rf "$d/Inst"
    ins "$d/real/App.app" "$d/real"
    assert_rc_refused "same source and destination" "already at"
    ins "$d/real/App.app/" "$d/real/"
    assert_rc_refused "same source and destination, trailing slashes" "already at"
    ln -s real "$d/link"
    ins "$d/real/App.app" "$d/link"
    assert_rc_refused "destination reached through a symlinked parent" "already at"
    ins "$d/link/App.app" "$d/real"
    assert_rc_refused "source reached through a symlinked parent" "already at"
    mkdir -p "$d/Case"; mv "$d/real/App.app" "$d/Case/App.app"
    if [ -d "$d/CASE" ]; then   # case-insensitive volume
        ins "$d/Case/App.app" "$d/CASE"
        assert_rc_refused "destination spelled in a different case" "already at"
    else
        skip "different-case destination (case-sensitive volume)"
    fi
    run codesign --verify --strict --deep "$d/Case/App.app"; assert_rc_ok "the source survived every refused install"

    # -- only a destination with the same bundle id is replaced
    d="$work/in-replace"; signed_app "$d/src" App $id; signed_app "$d/other" App com.example.other
    mkdir -p "$d/dest"; cp -R "$d/other/App.app" "$d/dest/App.app"; echo keep > "$d/dest/App.app/Contents/Resources/mine.txt"
    ins "$d/src/App.app" "$d/dest"
    assert_rc_refused "a destination with another bundle id is not replaced" "exists and is not $id (it is 'com.example.other')"
    assert_exists "the other app is untouched" "$d/dest/App.app/Contents/Resources/mine.txt"

    rm -rf "$d/dest/App.app"; mkdir -p "$d/dest/App.app/Contents"; echo keep > "$d/dest/App.app/precious"
    ins "$d/src/App.app" "$d/dest"
    assert_rc_refused "a destination that is not a bundle is not replaced" "exists and is not $id"
    # (the id shown in that message is PlistBuddy's own "File Doesn't Exist" text: cosmetic, pinned as-is)
    assert_absent "the non-bundle destination gained no Info.plist" "$d/dest/App.app/Contents/Info.plist"
    assert_exists "the non-bundle destination is untouched" "$d/dest/App.app/precious"

    rm -rf "$d/dest/App.app"; cp -R "$d/src/App.app" "$d/dest/App.app"; echo stale > "$d/dest/App.app/Contents/Resources/stale.txt"
    ins "$d/src/App.app" "$d/dest"
    assert_rc_ok "a destination with the same bundle id is replaced"
    assert_absent "the replaced copy has no leftovers from the old one" "$d/dest/App.app/Contents/Resources/stale.txt"
    run codesign --verify --strict --deep "$d/dest/App.app"; assert_rc_ok "the replacement verifies"

    # -- --register: lsregister on the installed copy, then pluginkit -a on its extension; never without --register
    : > "$work/REGISTER_CALLS"
    d="$work/in-register"; mkbundle "$d" App $id ext:""; codesign --force --deep --sign - "$d/App.app" >/dev/null 2>&1; mkdir -p "$d/dest"
    run env PATH="$work/register:$PATH" "$inst" "$d/App.app" "$d/dest"
    assert_rc_ok "install without --register"
    assert_eq "without --register nothing is registered" "" "$(cat "$work/REGISTER_CALLS")"
    run env PATH="$work/register:$PATH" "$inst" --register "$d/App.app" "$d/dest"
    assert_rc_ok "install --register"
    assert_contains "--register still installs without starting" "$OUT" "Installed $id to $d/dest/App.app (not started)"
    assert_contains "--register reports the registration" "$OUT" "Registered $d/dest/App.app and its File Provider extension"
    assert_eq "--register registers the installed copy, then its extension" \
        "lsregister -f -R $d/dest/App.app|pluginkit -a $d/dest/App.app/Contents/PlugIns/FileProviderExt.appex" \
        "$(paste -sd '|' "$work/REGISTER_CALLS")"
    run codesign --verify --strict --deep "$d/dest/App.app"; assert_rc_ok "the registered copy verifies"

    : > "$work/REGISTER_CALLS"
    d="$work/in-register-plain"; signed_app "$d" App $id; mkdir -p "$d/dest"
    run env PATH="$work/register:$PATH" "$inst" --register "$d/App.app" "$d/dest"
    assert_rc_ok "install --register of an app without the extension"
    assert_contains "--register says there is no extension" "$OUT" "it has no File Provider extension"
    assert_eq "without the extension only lsregister runs" "lsregister -f -R $d/dest/App.app" "$(paste -sd '|' "$work/REGISTER_CALLS")"

    : > "$work/REGISTER_CALLS"
    d="$work/in-register-fail"; mkbundle "$d" App $id ext:""; codesign --force --deep --sign - "$d/App.app" >/dev/null 2>&1; mkdir -p "$d/dest"
    run env PATH="$work/register-fail:$PATH" "$inst" --register "$d/App.app" "$d/dest"
    assert_rc_refused "a failing lsregister fails the install" "lsregister -f -R $d/dest/App.app failed"
    assert_eq "after a failing lsregister pluginkit doesn't run" "lsregister -f -R $d/dest/App.app" "$(paste -sd '|' "$work/REGISTER_CALLS")"

    # -- never launched
    assert_absent "no installed or built app was started" "$LAUNCH_MARKER"
    assert_eq "no open, launchctl, pluginkit, lsregister, osascript, killall or fileproviderctl call" "" "$(cat "$work/LAUNCH_CALLS")"
}

# ---------------------------------------------------------------------------------------------
# live_gate_l0.sh --dry-run: arguments and guard only
# ---------------------------------------------------------------------------------------------

test_live_gate_l0() {
    section "live_gate_l0.sh --dry-run"
    local l0="$root/test/fileprovider/live_gate_l0.sh" d apps app id=com.example.dev
    # l0 <args...>: with the launch-ish commands stubbed on PATH, and no stand-in for /Applications
    l0() { run env -u OC_L0_DRY_RUN_APPS_DIR PATH="$work/nolaunch:$PATH" "$l0" "$@"; }
    # l0_in <apps dir> <args...>: with <apps dir> standing in for /Applications
    l0_in() { local a="$1"; shift; run env OC_L0_DRY_RUN_APPS_DIR="$a" PATH="$work/nolaunch:$PATH" "$l0" "$@"; }
    : > "$work/LAUNCH_CALLS"

    # a complete, ad hoc signed dev bundle in a stand-in Applications dir
    d="$work/l0"; apps="$d/Applications"; mkdir -p "$apps"
    mkbundle "$d/build" App $id ext:""; add_probe "$d/build/App.app"
    "$PB" -c "Add :NSExtension dict" -c "Add :NSExtension:NSExtensionFileProviderDocumentGroup string ABCDE12345.$id" \
        "$d/build/App.app/Contents/PlugIns/FileProviderExt.appex/Contents/Info.plist" >/dev/null
    run "$here/sign_dev.sh" "$d/build/App.app" - "$d/build/ents"; assert_rc_ok "the dry-run bundle is signed"
    ditto "$d/build/App.app" "$apps/App.app"; app="$apps/App.app"

    l0; assert_rc_refused "no arguments are refused" "usage"
    assert_eq "a usage error exits 100 (never a number of failed steps)" "100" "$RC"
    l0 --dry-run; assert_rc_refused "--dry-run alone is refused" "usage"
    l0 --dry-run "$app" "$app"; assert_rc_refused "two bundles are refused" "usage"
    l0 --bogus "$app"; assert_rc_refused "an unknown option is refused" "unknown option"
    l0 --dry-run "$d/Missing.app"; assert_rc_refused "a non-bundle is refused" "not an app bundle"

    # the guard
    mkbundle "$d/stock" Stock com.owncloud.desktopclient plain
    l0_in "$d/stock" --dry-run "$d/stock/Stock.app"; assert_rc_refused "the stock bundle id is refused, wherever it is" "stock bundle id com.owncloud.desktopclient"
    assert_eq "a guard refusal exits 100" "100" "$RC"
    l0 --dry-run "$app"; assert_rc_refused "a bundle outside /Applications is refused" "is not under /Applications"
    l0_in "$apps" --dry-run "$d/build/App.app"; assert_rc_refused "a bundle outside the stand-in is refused" "is not under $apps"
    ln -s "$apps" "$d/link"
    l0_in "$apps" --dry-run "$d/link/App.app/"; assert_rc_ok "a bundle reached through a symlink and with a trailing slash is resolved"
    l0_in "$apps" "$app"; assert_rc_refused "the stand-in is refused without --dry-run" "with --dry-run only"

    l0_in "$apps" --dry-run "$app"
    assert_rc_ok "the complete dev bundle passes the guard"
    assert_contains "the dry run says what it would do" "$OUT" "DRY RUN: guard passed for $app"
    assert_contains "the dry run reports the bundle id and the ad hoc team" "$OUT" "bundle id $id, team 'none: ad hoc, informational only', app group ABCDE12345.$id"
    l0_in "$apps" --dry-run --out "$d/report" "$app"; assert_rc_ok "--out is accepted"
    assert_absent "a dry run writes no report" "$d/report"

    # broken bundles
    local b
    b="$apps/NoProbe.app"; ditto "$d/build/App.app" "$b"; rm "$b/Contents/MacOS/$PROBE"; codesign --force --sign - --entitlements "$d/build/ents/app.entitlements" "$b" >/dev/null 2>&1
    l0_in "$apps" --dry-run "$b"; assert_rc_refused "a bundle without the probe is refused" "no probe"
    b="$apps/NoExt.app"; ditto "$d/build/App.app" "$b"; rm -rf "$b/Contents/PlugIns/FileProviderExt.appex"; codesign --force --sign - --entitlements "$d/build/ents/app.entitlements" "$b" >/dev/null 2>&1
    l0_in "$apps" --dry-run "$b"; assert_rc_refused "a bundle without the extension is refused" "no File Provider extension"
    b="$apps/Unsigned.app"; ditto "$d/build/App.app" "$b"; echo changed > "$b/Contents/Resources/data.txt"
    l0_in "$apps" --dry-run "$b"; assert_rc_refused "a bundle whose signature doesn't verify is refused" "not validly signed"
    b="$apps/ProbeAsItself.app"; ditto "$d/build/App.app" "$b"
    codesign --force --sign - --entitlements "$d/build/ents/app.entitlements" "$b/Contents/MacOS/$PROBE" >/dev/null 2>&1
    codesign --force --sign - --entitlements "$d/build/ents/app.entitlements" "$b" >/dev/null 2>&1
    l0_in "$apps" --dry-run "$b"; assert_rc_refused "a probe not signed as the app is refused" "the probe is signed as '$PROBE"
    assert_contains "a probe not signed as the app: the message names the app's id" "$OUT" "not as the app ($id)"
    b="$apps/ProbeNoGroup.app"; ditto "$d/build/App.app" "$b"
    codesign --force --sign - --identifier $id "$b/Contents/MacOS/$PROBE" >/dev/null 2>&1
    codesign --force --sign - --entitlements "$d/build/ents/app.entitlements" "$b" >/dev/null 2>&1
    l0_in "$apps" --dry-run "$b"; assert_rc_refused "a probe without the app group is refused" "the probe's app group entitlement is ''"

    # the help is the header
    l0 --help; assert_rc_ok "--help"; assert_contains "--help shows the steps" "$OUT" "bell: kill this app's extension process"
    assert_contains "--help says a switched-off provider fails step 1" "$OUT" "reports DOMAIN_USER_DISABLED"

    assert_absent "the dry runs started neither an app nor the probe" "$LAUNCH_MARKER"
    assert_eq "no open, launchctl, pluginkit, lsregister, osascript, killall or fileproviderctl call" "" "$(cat "$work/LAUNCH_CALLS")"
    unset -f l0 l0_in
}

# live_gate_l1.sh --dry-run: arguments and guard only
# ---------------------------------------------------------------------------------------------

# add_probe_fake_server <app>: a probe stub that has the usage text of the real one (the gate looks
# for --fake-server in the binary instead of running it) and, like the launcher, records a start
add_probe_fake_server() {
    if [ ! -x "$work/bin/probe-fake-server" ]; then
        cat > "$work/probe-fake-server.c" <<'C'
#include <stdio.h>
static const char usage[] = "usage: owncloud-fpprobe --static | --remove | --fake-server [--state-dir <dir>] | --fake-server --remove\n";
int main(void) { FILE *f = fopen(MARKER, "a"); if (f) { fputs(usage, f); fclose(f); } return 0; }
C
        cc -DMARKER="\"$LAUNCH_MARKER\"" -o "$work/bin/probe-fake-server" "$work/probe-fake-server.c" 2>"$work/cc.err" || { cat "$work/cc.err" >&2; return 1; }
    fi
    cp "$work/bin/probe-fake-server" "$1/Contents/MacOS/$PROBE"
}

test_live_gate_l1() {
    section "live_gate_l1.sh --dry-run"
    local l1="$root/test/fileprovider/live_gate_l1.sh" d apps app b id=com.example.dev
    # l1 <args...>: with the launch-ish commands stubbed on PATH, and no stand-in for /Applications
    l1() { run env -u OC_L1_DRY_RUN_APPS_DIR PATH="$work/nolaunch:$PATH" "$l1" "$@"; }
    # l1_in <apps dir> <args...>: with <apps dir> standing in for /Applications
    l1_in() { local a="$1"; shift; run env OC_L1_DRY_RUN_APPS_DIR="$a" PATH="$work/nolaunch:$PATH" "$l1" "$@"; }
    : > "$work/LAUNCH_CALLS"

    # a complete, ad hoc signed dev bundle with the --fake-server probe, in a stand-in Applications dir
    d="$work/l1"; apps="$d/Applications"; mkdir -p "$apps" "$d/tmp"
    mkbundle "$d/build" App $id ext:""; add_probe_fake_server "$d/build/App.app" || { fail "cannot compile the probe stub"; return; }
    "$PB" -c "Add :NSExtension dict" -c "Add :NSExtension:NSExtensionFileProviderDocumentGroup string ABCDE12345.$id" \
        "$d/build/App.app/Contents/PlugIns/FileProviderExt.appex/Contents/Info.plist" >/dev/null
    run "$here/sign_dev.sh" "$d/build/App.app" - "$d/build/ents"; assert_rc_ok "the dry-run bundle is signed"
    ditto "$d/build/App.app" "$apps/App.app"; app="$apps/App.app"
    local sign_ents="$d/build/ents/app.entitlements"

    l1; assert_rc_refused "no arguments are refused" "usage"
    assert_eq "a usage error exits 100 (never a number of failed steps)" "100" "$RC"
    l1 --dry-run; assert_rc_refused "--dry-run alone is refused" "usage"
    l1 --dry-run "$app" "$app"; assert_rc_refused "two bundles are refused" "usage"
    l1 --bogus "$app"; assert_rc_refused "an unknown option is refused" "unknown option"
    l1 --dry-run --out; assert_rc_refused "--out without a directory is refused" "--out needs a directory"
    l1 --dry-run "$d/Missing.app"; assert_rc_refused "a non-bundle is refused" "not an app bundle"

    # the guard
    mkbundle "$d/stock" Stock com.owncloud.desktopclient plain
    l1_in "$d/stock" --dry-run "$d/stock/Stock.app"; assert_rc_refused "the stock bundle id is refused, wherever it is" "stock bundle id com.owncloud.desktopclient"
    assert_eq "a guard refusal exits 100" "100" "$RC"
    l1 --dry-run "$app"; assert_rc_refused "a bundle outside /Applications is refused" "is not under /Applications"
    l1_in "$apps" --dry-run "$d/build/App.app"; assert_rc_refused "a bundle outside the stand-in is refused" "is not under $apps"
    ln -s "$apps" "$d/link"
    l1_in "$apps" --dry-run "$d/link/App.app/"; assert_rc_ok "a bundle reached through a symlink and with a trailing slash is resolved"
    mkdir -p "$d/outside"; ditto "$d/build/App.app" "$d/outside/Moved.app"; ln -s "$d/outside/Moved.app" "$apps/Linked.app"
    l1_in "$apps" --dry-run "$apps/Linked.app"; assert_rc_refused "a symlink in Applications to a bundle elsewhere is refused" "is not under $apps"
    l1_in "$apps" "$app"; assert_rc_refused "the stand-in is refused without --dry-run" "with --dry-run only"
    assert_eq "... before anything else (exit 100)" "100" "$RC"
    l1_in "$d/no-such-dir" --dry-run "$app"; assert_rc_refused "a stand-in that doesn't exist is refused" "no such directory"

    TMPDIR="$d/tmp" l1_in "$apps" --dry-run "$app"
    assert_rc_ok "the complete dev bundle passes the guard"
    assert_contains "the dry run says what it would do" "$OUT" "DRY RUN: guard passed for $app"
    assert_contains "the dry run reports the bundle id and the ad hoc team" "$OUT" "bundle id $id, team 'none: ad hoc, informational only', app group ABCDE12345.$id"
    assert_contains "the dry run names the probe mode and the domain" "$OUT" "--fake-server (domain fpprobe-fake)"
    assert_contains "not on a terminal: the observations are OBSERVE" "$OUT" "recording the manual observations as OBSERVE"
    l1_in "$apps" --dry-run --out "$d/report" "$app"; assert_rc_ok "--out is accepted"
    assert_absent "a dry run writes no report" "$d/report"
    assert_eq "a dry run leaves nothing in TMPDIR" "" "$(ls -A "$d/tmp")"
    l1_in "$apps" --dry-run --no-prompt "$app"; assert_rc_ok "--no-prompt is accepted"
    assert_contains "--no-prompt: the observations are OBSERVE" "$OUT" "recording the manual observations as OBSERVE"

    # broken bundles
    b="$apps/NoProbe.app"; ditto "$d/build/App.app" "$b"; rm "$b/Contents/MacOS/$PROBE"; codesign --force --sign - --entitlements "$sign_ents" "$b" >/dev/null 2>&1
    l1_in "$apps" --dry-run "$b"; assert_rc_refused "a bundle without the probe is refused" "no probe"
    b="$apps/L0Probe.app"; ditto "$d/build/App.app" "$b"; add_probe "$b"
    codesign --force --sign - --identifier $id --entitlements "$sign_ents" "$b/Contents/MacOS/$PROBE" >/dev/null 2>&1
    codesign --force --sign - --entitlements "$sign_ents" "$b" >/dev/null 2>&1
    l1_in "$apps" --dry-run "$b"; assert_rc_refused "a probe without --fake-server (an older one) is refused" "has no --fake-server mode"
    b="$apps/NoExt.app"; ditto "$d/build/App.app" "$b"; rm -rf "$b/Contents/PlugIns/FileProviderExt.appex"; codesign --force --sign - --entitlements "$sign_ents" "$b" >/dev/null 2>&1
    l1_in "$apps" --dry-run "$b"; assert_rc_refused "a bundle without the extension is refused" "no File Provider extension"
    b="$apps/Unsigned.app"; ditto "$d/build/App.app" "$b"; echo changed > "$b/Contents/Resources/data.txt"
    l1_in "$apps" --dry-run "$b"; assert_rc_refused "a bundle whose signature doesn't verify is refused" "not validly signed"
    b="$apps/ProbeChanged.app"; ditto "$d/build/App.app" "$b"; printf 'x' >> "$b/Contents/MacOS/$PROBE"
    l1_in "$apps" --dry-run "$b"; assert_rc_refused "a probe changed after signing is refused" "not validly signed"
    b="$apps/ProbeAsItself.app"; ditto "$d/build/App.app" "$b"
    codesign --force --sign - --entitlements "$sign_ents" "$b/Contents/MacOS/$PROBE" >/dev/null 2>&1
    codesign --force --sign - --entitlements "$sign_ents" "$b" >/dev/null 2>&1
    l1_in "$apps" --dry-run "$b"; assert_rc_refused "a probe not signed as the app is refused" "the probe is signed as '$PROBE"
    assert_contains "a probe not signed as the app: the message names the app's id" "$OUT" "not as the app ($id)"
    b="$apps/ProbeNoGroup.app"; ditto "$d/build/App.app" "$b"
    codesign --force --sign - --identifier $id "$b/Contents/MacOS/$PROBE" >/dev/null 2>&1
    codesign --force --sign - --entitlements "$sign_ents" "$b" >/dev/null 2>&1
    l1_in "$apps" --dry-run "$b"; assert_rc_refused "a probe without the app group is refused" "the probe's app group entitlement is ''"
    b="$apps/ProbeOtherGroup.app"; ditto "$d/build/App.app" "$b"
    write_entitlements "$d/other.entitlements" false "ABCDE12345.com.example.other"
    codesign --force --sign - --identifier $id --entitlements "$d/other.entitlements" "$b/Contents/MacOS/$PROBE" >/dev/null 2>&1
    codesign --force --sign - --entitlements "$sign_ents" "$b" >/dev/null 2>&1
    l1_in "$apps" --dry-run "$b"; assert_rc_refused "a probe with another app group is refused" "app group entitlement is 'ABCDE12345.com.example.other'"
    b="$apps/NoGroupInExt.app"; ditto "$d/build/App.app" "$b"
    "$PB" -c "Delete :NSExtension:NSExtensionFileProviderDocumentGroup" "$b/Contents/PlugIns/FileProviderExt.appex/Contents/Info.plist" >/dev/null
    codesign --force --sign - --entitlements "$d/build/ents/FileProviderExt.entitlements" "$b/Contents/PlugIns/FileProviderExt.appex" >/dev/null 2>&1
    codesign --force --sign - --entitlements "$sign_ents" "$b" >/dev/null 2>&1
    l1_in "$apps" --dry-run "$b"; assert_rc_refused "an extension without a document group is refused" "NSExtensionFileProviderDocumentGroup"

    # the help is the header
    l1 --help; assert_rc_ok "--help"; assert_contains "--help shows the steps" "$OUT" "(Q5) quit the probe"
    assert_contains "--help shows the guard" "$OUT" "plus a probe without"

    assert_absent "the dry runs started neither an app nor the probe" "$LAUNCH_MARKER"
    assert_eq "no open, launchctl, pluginkit, lsregister, osascript, killall or fileproviderctl call" "" "$(cat "$work/LAUNCH_CALLS")"
    unset -f l1 l1_in
}

# ---------------------------------------------------------------------------------------------
# live_gate_l2.sh --dry-run: arguments and the guard, with the L2 checks (the probe's L2 commands, the pin action)
# ---------------------------------------------------------------------------------------------

# add_probe_l2 <app> [l1|partial]: a probe stub whose usage text is the real one's (the gate looks for it in the binary
# instead of running it); "l1": the usage of an L1-era probe, which has --fake-server and none of the L2 commands;
# "partial": one with the commands up to evict only
add_probe_l2() {
    local kind="${2:-l2}"
    if [ ! -x "$work/bin/probe-$kind" ]; then
        local extra='"--fake-server commands (fakeserverprobe.h): add edit rename move delete scan offline online signout pause info list withheld stall fail hold evict download pin unpin materialized quit\n"'
        [ "$kind" != l1 ] || extra='"--fake-server commands: add edit rename move delete scan offline online info withheld stall quit\n"'
        [ "$kind" != partial ] || extra='"--fake-server commands (fakeserverprobe.h): add edit rename move delete scan offline online info list withheld stall fail hold evict quit\n"'
        cat > "$work/probe-$kind.c" <<C
#include <stdio.h>
static const char usage[] = "usage: owncloud-fpprobe --static | --remove | --fake-server [--state-dir <dir>] | --fake-server --remove\n";
static const char commands[] = $extra;
int main(void) { FILE *f = fopen(MARKER, "a"); if (f) { fputs(usage, f); fputs(commands, f); fclose(f); } return 0; }
C
        cc -DMARKER="\"$LAUNCH_MARKER\"" -o "$work/bin/probe-$kind" "$work/probe-$kind.c" 2>"$work/cc.err" || { cat "$work/cc.err" >&2; return 1; }
    fi
    cp "$work/bin/probe-$kind" "$1/Contents/MacOS/$PROBE"
}

# add_actions <app> <ids...>: the extension's Info.plist declares those Finder actions
add_actions() {
    local app="$1" i=0 id plist; shift
    plist="$app/Contents/PlugIns/FileProviderExt.appex/Contents/Info.plist"
    "$PB" -c "Delete :NSExtension:NSExtensionFileProviderActions" "$plist" >/dev/null 2>&1
    "$PB" -c "Add :NSExtension:NSExtensionFileProviderActions array" "$plist" >/dev/null
    for id in "$@"; do
        "$PB" -c "Add :NSExtension:NSExtensionFileProviderActions:$i dict" \
            -c "Add :NSExtension:NSExtensionFileProviderActions:$i:NSExtensionFileProviderActionIdentifier string $id" "$plist" >/dev/null
        i=$((i + 1))
    done
}

test_live_gate_l2() {
    section "live_gate_l2.sh --dry-run"
    local l2="$root/test/fileprovider/live_gate_l2.sh" d apps app b id=com.example.dev sign_ents
    local pin=com.owncloud.fileprovider.action.pin unpin=com.owncloud.fileprovider.action.unpin
    # g <args...>: with the launch-ish commands stubbed on PATH, and no stand-in for /Applications
    g() { run env -u OC_L2_DRY_RUN_APPS_DIR PATH="$work/nolaunch:$PATH" "$l2" "$@"; }
    # g_in <apps dir> <args...>: with <apps dir> standing in for /Applications
    g_in() { local a="$1"; shift; run env OC_L2_DRY_RUN_APPS_DIR="$a" PATH="$work/nolaunch:$PATH" "$l2" "$@"; }
    # resign <bundle>: the extension's Info.plist changed, so its signature and the app's are made again (ad hoc only)
    resign() {
        codesign --force --sign - --entitlements "$d/build/ents/FileProviderExt.entitlements" "$1/Contents/PlugIns/FileProviderExt.appex" >/dev/null 2>&1
        codesign --force --sign - --identifier $id --entitlements "$sign_ents" "$1/Contents/MacOS/$PROBE" >/dev/null 2>&1
        codesign --force --sign - --entitlements "$sign_ents" "$1" >/dev/null 2>&1
    }
    : > "$work/LAUNCH_CALLS"

    d="$work/l2"; apps="$d/Applications"; mkdir -p "$apps" "$d/tmp"
    mkbundle "$d/build" App $id ext:""; add_probe_l2 "$d/build/App.app" || { fail "cannot compile the probe stub"; return; }
    "$PB" -c "Add :NSExtension dict" -c "Add :NSExtension:NSExtensionFileProviderDocumentGroup string ABCDE12345.$id" \
        "$d/build/App.app/Contents/PlugIns/FileProviderExt.appex/Contents/Info.plist" >/dev/null
    add_actions "$d/build/App.app" $pin $unpin
    run "$here/sign_dev.sh" "$d/build/App.app" - "$d/build/ents"; assert_rc_ok "the dry-run bundle is signed"
    ditto "$d/build/App.app" "$apps/App.app"; app="$apps/App.app"
    sign_ents="$d/build/ents/app.entitlements"

    g; assert_rc_refused "no arguments are refused" "usage"
    assert_eq "a usage error exits 100" "100" "$RC"
    g --dry-run "$app" "$app"; assert_rc_refused "two bundles are refused" "usage"
    g --bogus "$app"; assert_rc_refused "an unknown option is refused" "unknown option"
    g --dry-run --out; assert_rc_refused "--out without a directory is refused" "--out needs a directory"
    g --dry-run "$d/Missing.app"; assert_rc_refused "a non-bundle is refused" "not an app bundle"

    # the stock bundle id, whatever else is right with the bundle
    mkbundle "$d/stock" Stock com.owncloud.desktopclient plain
    g_in "$d/stock" --dry-run "$d/stock/Stock.app"; assert_rc_refused "the stock bundle id is refused" "stock bundle id com.owncloud.desktopclient"
    assert_eq "... exit 100" "100" "$RC"
    b="$apps/StockFull.app"; ditto "$d/build/App.app" "$b"
    "$PB" -c "Set :CFBundleIdentifier com.owncloud.desktopclient" "$b/Contents/Info.plist" >/dev/null
    g_in "$apps" --dry-run "$b"; assert_rc_refused "a complete bundle with the stock id is refused too" "stock bundle id"

    # outside /Applications
    g --dry-run "$app"; assert_rc_refused "a bundle outside /Applications is refused" "is not under /Applications"
    g_in "$apps" --dry-run "$d/build/App.app"; assert_rc_refused "a bundle outside the stand-in is refused" "is not under $apps"
    mkdir -p "$d/outside"; ditto "$d/build/App.app" "$d/outside/Moved.app"; ln -s "$d/outside/Moved.app" "$apps/Linked.app"
    g_in "$apps" --dry-run "$apps/Linked.app"; assert_rc_refused "a symlink in Applications to a bundle elsewhere is refused" "is not under $apps"
    mkdir -p "$d/Apps-evil"; ditto "$d/build/App.app" "$d/Apps-evil/Sibling.app"
    g_in "$apps" --dry-run "$d/Apps-evil/Sibling.app"; assert_rc_refused "a sibling whose directory name starts like the stand-in is refused" "is not under $apps"
    g_in "$apps" "$app"; assert_rc_refused "the stand-in is refused without --dry-run" "with --dry-run only"
    assert_eq "... exit 100" "100" "$RC"
    run env OC_L1_DRY_RUN_APPS_DIR="$apps" OC_L0_DRY_RUN_APPS_DIR="$apps" PATH="$work/nolaunch:$PATH" "$l2" --dry-run "$app"
    assert_rc_refused "the L0 and L1 stand-ins are not L2's: still /Applications" "is not under /Applications"
    g_in "$d/no-such-dir" --dry-run "$app"; assert_rc_refused "a stand-in that doesn't exist is refused" "no such directory"

    # the complete bundle
    TMPDIR="$d/tmp" g_in "$apps" --dry-run "$app"
    assert_rc_ok "the complete dev bundle passes the guard"
    assert_contains "the dry run says what it would do" "$OUT" "DRY RUN: guard passed for $app"
    assert_contains "... steps 1-17" "$OUT" "would run steps 1-17"
    assert_contains "... reports the bundle id and the ad hoc team" "$OUT" "bundle id $id, team 'none: ad hoc, informational only', app group ABCDE12345.$id"
    assert_contains "... names the probe mode and the domain" "$OUT" "--fake-server (domain fpprobe-fake)"
    assert_contains "... TextEdit only with --apps" "$OUT" "TextEdit in step 5: no (without --apps)"
    g_in "$apps" --dry-run --apps --no-prompt "$app"; assert_rc_ok "--apps and --no-prompt are accepted"
    assert_contains "--apps: TextEdit in step 5" "$OUT" "TextEdit in step 5: yes (--apps)"
    assert_contains "--no-prompt: the observations are OBSERVE" "$OUT" "recording the manual observations as OBSERVE"
    g_in "$apps" --dry-run --out "$d/report" "$app"; assert_rc_ok "--out is accepted"
    assert_absent "a dry run writes no report" "$d/report"
    assert_eq "a dry run leaves nothing in TMPDIR" "" "$(ls -A "$d/tmp")"

    # the L2 guard: an L1-era probe (--fake-server, none of the L2 commands)
    b="$apps/L1Probe.app"; ditto "$d/build/App.app" "$b"; add_probe_l2 "$b" l1; resign "$b"
    g_in "$apps" --dry-run "$b"; assert_rc_refused "an L1-era probe is refused" "has no L2 commands"
    assert_eq "... exit 100" "100" "$RC"
    # a probe with only part of the commands
    b="$apps/PartialProbe.app"; ditto "$d/build/App.app" "$b"
    add_probe_l2 "$b" partial; resign "$b"
    g_in "$apps" --dry-run "$b"; assert_rc_refused "a probe without pin/materialized is refused" "has no L2 commands"

    # an extension without the pin action
    b="$apps/NoPin.app"; ditto "$d/build/App.app" "$b"; add_actions "$b"; resign "$b"
    g_in "$apps" --dry-run "$b"; assert_rc_refused "an extension without any action is refused" "no \"Always Keep Downloaded\" action ($pin)"
    b="$apps/OnlyUnpin.app"; ditto "$d/build/App.app" "$b"; add_actions "$b" $unpin; resign "$b"
    g_in "$apps" --dry-run "$b"; assert_rc_refused "an extension with only the unpin action is refused" "no \"Always Keep Downloaded\" action"
    b="$apps/OtherAction.app"; ditto "$d/build/App.app" "$b"; add_actions "$b" com.example.other; resign "$b"
    g_in "$apps" --dry-run "$b"; assert_rc_refused "an extension with another action is refused" "no \"Always Keep Downloaded\" action"
    b="$apps/PinOnly.app"; ditto "$d/build/App.app" "$b"; add_actions "$b" $pin; resign "$b"
    g_in "$apps" --dry-run "$b"; assert_rc_ok "the pin action alone is enough for the guard"

    # signatures
    b="$apps/Unsigned.app"; ditto "$d/build/App.app" "$b"; echo changed > "$b/Contents/Resources/data.txt"
    g_in "$apps" --dry-run "$b"; assert_rc_refused "a bundle whose signature doesn't verify is refused" "not validly signed"
    b="$apps/ProbeChanged.app"; ditto "$d/build/App.app" "$b"; printf 'x' >> "$b/Contents/MacOS/$PROBE"
    g_in "$apps" --dry-run "$b"; assert_rc_refused "a probe changed after signing is refused" "not validly signed"
    b="$apps/PlistChanged.app"; ditto "$d/build/App.app" "$b"
    "$PB" -c "Set :NSExtension:NSExtensionFileProviderActions:0:NSExtensionFileProviderActionIdentifier $pin" "$b/Contents/PlugIns/FileProviderExt.appex/Contents/Info.plist" >/dev/null
    printf '\n' >> "$b/Contents/PlugIns/FileProviderExt.appex/Contents/Info.plist"
    g_in "$apps" --dry-run "$b"; assert_rc_refused "an extension's Info.plist changed after signing is refused" "not validly signed"
    b="$apps/NotSigned.app"; ditto "$d/build/App.app" "$b"; codesign --remove-signature "$b" >/dev/null 2>&1; rm -rf "$b/Contents/_CodeSignature"
    g_in "$apps" --dry-run "$b"; assert_rc_refused "an unsigned bundle is refused" "not validly signed"
    b="$apps/ProbeAsItself.app"; ditto "$d/build/App.app" "$b"
    codesign --force --sign - --entitlements "$sign_ents" "$b/Contents/MacOS/$PROBE" >/dev/null 2>&1
    codesign --force --sign - --entitlements "$sign_ents" "$b" >/dev/null 2>&1
    g_in "$apps" --dry-run "$b"; assert_rc_refused "a probe not signed as the app is refused" "the probe is signed as '$PROBE"
    b="$apps/ProbeOtherGroup.app"; ditto "$d/build/App.app" "$b"
    write_entitlements "$d/other.entitlements" false "ABCDE12345.com.example.other"
    codesign --force --sign - --identifier $id --entitlements "$d/other.entitlements" "$b/Contents/MacOS/$PROBE" >/dev/null 2>&1
    codesign --force --sign - --entitlements "$sign_ents" "$b" >/dev/null 2>&1
    g_in "$apps" --dry-run "$b"; assert_rc_refused "a probe with another app group is refused" "app group entitlement is 'ABCDE12345.com.example.other'"
    b="$apps/NoProbe.app"; ditto "$d/build/App.app" "$b"; rm "$b/Contents/MacOS/$PROBE"; codesign --force --sign - --entitlements "$sign_ents" "$b" >/dev/null 2>&1
    g_in "$apps" --dry-run "$b"; assert_rc_refused "a bundle without the probe is refused" "no probe"
    b="$apps/NoExt.app"; ditto "$d/build/App.app" "$b"; rm -rf "$b/Contents/PlugIns/FileProviderExt.appex"; codesign --force --sign - --entitlements "$sign_ents" "$b" >/dev/null 2>&1
    g_in "$apps" --dry-run "$b"; assert_rc_refused "a bundle without the extension is refused" "no File Provider extension"

    # the help is the header
    g --help; assert_rc_ok "--help"; assert_contains "--help shows the usage" "$OUT" "Usage: live_gate_l2.sh"

    assert_absent "the dry runs started neither an app nor the probe" "$LAUNCH_MARKER"
    assert_eq "no open, launchctl, pluginkit, lsregister, osascript, killall or fileproviderctl call" "" "$(cat "$work/LAUNCH_CALLS")"
    unset -f g g_in resign
}

# ---------------------------------------------------------------------------------------------
# setup_dev_branding.sh, in a throwaway detached worktree
# ---------------------------------------------------------------------------------------------

test_branding() {
    section "setup_dev_branding.sh"
    worktree="$work/wt"
    if ! git -C "$root" worktree add --detach "$worktree" HEAD >/dev/null 2>&1; then
        fail "cannot create the throwaway worktree"; return
    fi
    # the script under test, even when it has uncommitted changes
    cp "$here/setup_dev_branding.sh" "$worktree/admin/osx/setup_dev_branding.sh"
    local setup="$worktree/admin/osx/setup_dev_branding.sh" b="$worktree/branding" dom=com.example.owncloud-dev

    # -- refusals leave nothing behind
    run "$setup"; assert_rc_refused "no argument is refused" "usage"
    run "$setup" a.b c.d; assert_rc_refused "two arguments are refused" "usage"
    run "$setup" com.owncloud.desktopclient; assert_rc_refused "the stock domain is refused" "stock identity"
    local bad
    for bad in "" foo "a..b" ".a.b" "a.b." "a b.c" "a.b/c" 'a.b"c' 'a.b;touch x' 'a.$(x)' "a.b_c" "-" "a.b
c.d"; do
        run "$setup" "$bad"; assert_rc_refused "malformed domain '$(printf %s "$bad" | tr '\n' ' ')' is refused" "not a reverse domain"
    done
    assert_absent "refusals write no branding" "$b"

    # -- what is written
    run "$setup" $dom; assert_rc_ok "setup with $dom"
    local oem="$b/OEM.cmake"
    assert_eq "OEM.cmake starts with the ownership marker" "# Written by admin/osx/setup_dev_branding.sh" "$(sed -n 1p "$oem")"
    assert_contains "OEM.cmake: the stock values are the base" "$(cat "$oem")" 'include("${CMAKE_SOURCE_DIR}/OWNCLOUD.cmake")'
    local want
    for want in 'APPLICATION_NAME       "ownCloud Dev"' 'APPLICATION_SHORTNAME  "ownCloudDev"' 'APPLICATION_EXECUTABLE "owncloud-dev"' "APPLICATION_REV_DOMAIN \"$dom\""; do
        if grep -qxF "set($want)" "$oem"; then pass; else fail "OEM.cmake sets $want"; fi
    done
    if grep -qxF "set(WITHOUT_AUTO_UPDATER ON)" "$oem"; then pass; else fail "OEM.cmake disables the updater (WITHOUT_AUTO_UPDATER ON)"; fi
    assert_eq "APPLICATION_ICON_NAME is not overridden" "0" "$(grep -c APPLICATION_ICON_NAME "$oem" | tr -d ' ' | sed 's/^[1-9].*/0/')"
    assert_eq "git ignores the branding" "" "$(git -C "$worktree" status --porcelain -- branding)"

    # -- the theme: relative symlinks, every one resolving, every qrc alias present
    local theme="$b/theme" expected_aliases links
    expected_aliases="$(grep -c '<file alias="theme/' "$worktree/src/resources/core_theme.qrc" | tr -d ' ')"
    assert_contains "the script reports the alias count" "$OUT" "($expected_aliases aliases)"
    [ "$expected_aliases" -gt 0 ] && pass || fail "core_theme.qrc has aliases"
    assert_eq "no dangling symlink in the theme" "" "$(find -L "$theme" -type l)"
    assert_eq "no absolute symlink in the theme" "" "$(find "$theme" -type l -lname '/*')"
    assert_eq "no regular file in the theme except the marker" ".written-by-setup_dev_branding" "$(find "$theme" -type f ! -type l | sed "s|^$theme/||")"
    links="$(find "$theme" -type l | wc -l | tr -d ' ')"
    assert_eq "one link per stock file and per alias" "$(( $(find "$worktree/src/resources/theme" -type f | wc -l) + expected_aliases ))" "$links"
    assert_exists "an alias resolves to the stock file (theme/colored/state-ok.svg)" "$theme/colored/state-ok.svg"
    assert_eq "an alias is the stock file's content" "$(cat "$worktree/src/resources/theme/colored/ui-light-plain-color-state-checkmark.svg")" "$(cat "$theme/colored/state-ok.svg")"

    # -- idempotent, and replaces only its own output
    local sum1 sum2
    sum1="$( (cat "$oem"; cd "$theme" && find . -type l | sort | while read -r l; do echo "$l $(readlink "$l")"; done) | shasum)"
    run "$setup" $dom; assert_rc_ok "second run with the same domain"
    sum2="$( (cat "$oem"; cd "$theme" && find . -type l | sort | while read -r l; do echo "$l $(readlink "$l")"; done) | shasum)"
    assert_eq "second run changes nothing" "$sum1" "$sum2"
    echo stray > "$theme/stray.txt"; mkdir "$theme/strayd"
    run "$setup" com.example.other-dev; assert_rc_ok "a run with another domain"
    assert_contains "the new domain replaces the old one" "$(cat "$oem")" 'set(APPLICATION_REV_DOMAIN "com.example.other-dev")'
    assert_not_contains "the old domain is gone" "$(cat "$oem")" "$dom"
    assert_absent "files the script didn't write are removed from its theme" "$theme/stray.txt"
    assert_eq "still no dangling symlink" "" "$(find -L "$theme" -type l)"

    # -- never replaces what it didn't write; a refusal writes nothing
    rm -rf "$b"; mkdir -p "$b"; echo "# mine" > "$oem"
    run "$setup" $dom; assert_rc_refused "a foreign OEM.cmake is not replaced" "not written by this script"
    assert_eq "the foreign OEM.cmake is intact" "# mine" "$(cat "$oem")"
    assert_absent "no theme was created next to a foreign OEM.cmake" "$theme"
    rm -rf "$b"; mkdir -p "$theme"; echo mine > "$theme/own.txt"
    run "$setup" $dom; assert_rc_refused "a foreign theme directory is not replaced" "not written by this script"
    assert_exists "the foreign theme is intact" "$theme/own.txt"
    assert_absent "no OEM.cmake was written next to a foreign theme" "$oem"
    rm -rf "$b"; mkdir -p "$b"; ln -s /nonexistent "$theme"
    run "$setup" $dom; assert_rc_ok "a symlink in place of the theme is replaced (documented: only dirs without the marker are protected)"
    rm -rf "$b"
}

# ---------------------------------------------------------------------------------------------
# configure: Info.plist, entitlements and peer team as CMake wires them
# ---------------------------------------------------------------------------------------------

need_deps() {
    [ -f "$deps/generators/conan_toolchain.cmake" ] && [ -x "$deps/oc-build.sh" ] && return 0
    skip "$1: no shared deps in $deps (set OC_DEPS_DIR)"; return 1
}

# configure_only <src> <build dir> <cmake args...>: what oc-build.sh configures, without building
configure_only() {
    local src="$1" b="$2"; shift 2
    (
        # shellcheck disable=SC1091
        source "$deps/generators/conanbuild.sh" >/dev/null 2>&1
        cmake -S "$src" -B "$b" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$deps/generators/conan_toolchain.cmake" \
            -DCMAKE_POLICY_DEFAULT_CMP0091=NEW -DCMAKE_BUILD_TYPE=Debug -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
            -DFORCE_ASSERTS=ON -DWITH_AUTO_UPDATER=ON "$@"
    )
}

# plist_case <label> <src> <expected rev domain> <expected group> <expected peer team> <cmake args...>
# Configures a scratch build dir, builds the extension with the xcodebuild command line CMake
# generated for the mac_fileprovider target, and checks the appex.
plist_case() {
    local label="$1" src="$2" rev="$3" group="$4" team="$5"; shift 5
    local b="$work/cfg-$(printf %s "$label" | tr -c 'A-Za-z0-9\n' _)"
    configure_only "$src" "$b" "$@" >"$work/cfg.out" 2>&1
    if [ $? -ne 0 ]; then fail "$label: configure" "$(tail -5 "$work/cfg.out")"; return; fi
    pass
    CFG_OUT="$(cat "$work/cfg.out")"
    local cmd; cmd="$(cd "$b" && ninja -t commands mac_fileprovider | grep -e '-target FileProviderExt' | head -1)"
    [ -n "$cmd" ] && pass || { fail "$label: no xcodebuild command for mac_fileprovider"; return; }
    if ! (cd "$b" && bash -c "$cmd" >"$work/xcb.out" 2>&1); then fail "$label: xcodebuild of the extension" "$(tail -15 "$work/xcb.out")"; return; fi
    local appex="$b/shell_integration/MacOSX/OwnCloudFileProvider/Debug/FileProviderExt.appex" plist
    plist="$appex/Contents/Info.plist"
    plist_assert "$label: CFBundleIdentifier" "$plist" ":CFBundleIdentifier" "$rev.FileProviderExt"
    plist_assert "$label: NSExtensionPointIdentifier" "$plist" ":NSExtension:NSExtensionPointIdentifier" "com.apple.fileprovider-nonui"
    plist_assert "$label: NSExtensionPrincipalClass" "$plist" ":NSExtension:NSExtensionPrincipalClass" "FileProviderExt.FileProviderExtension"
    plist_assert "$label: NSExtensionFileProviderDocumentGroup" "$plist" ":NSExtension:NSExtensionFileProviderDocumentGroup" "$group"
    plist_assert "$label: NSExtensionFileProviderSupportsEnumeration" "$plist" ":NSExtension:NSExtensionFileProviderSupportsEnumeration" true
    plist_assert "$label: OCFPAppBundleIdentifier" "$plist" ":OCFPAppBundleIdentifier" "$rev"
    plist_assert "$label: OCFPTeamIdentifier (peer team)" "$plist" ":OCFPTeamIdentifier" "$team"
    # the same value in the client's mac VFS plugin
    local def
    def="$(grep -o 'OC_FP_TEAM_ID=[^ ]*' "$b/compile_commands.json" | head -1 | tr -d '\\"')"
    assert_eq "$label: OC_FP_TEAM_ID of the VFS plugin" "OC_FP_TEAM_ID=$team" "$def"
    def="$(grep -o 'OC_FP_EXTENSION_BUNDLE_ID=[^ ]*' "$b/compile_commands.json" | head -1 | tr -d '\\"')"
    assert_eq "$label: OC_FP_EXTENSION_BUNDLE_ID of the VFS plugin" "OC_FP_EXTENSION_BUNDLE_ID=$rev.FileProviderExt" "$def"
    def="$(grep -o 'OC_FP_APP_GROUP=[^ ]*' "$b/compile_commands.json" | head -1 | tr -d '\\"')"
    assert_eq "$label: OC_FP_APP_GROUP of the VFS plugin" "OC_FP_APP_GROUP=$group" "$def"

    # entitlements written by the configure for mac_sign_dev
    local e="$b/mac_sign_dev" k
    plist_assert "$label: extension entitlements: sandbox" "$e/FileProviderExt.entitlements" ":com.apple.security.app-sandbox" true
    plist_assert "$label: extension entitlements: group" "$e/FileProviderExt.entitlements" ":com.apple.security.application-groups:0" "$group"
    plist_assert "$label: app entitlements: group" "$e/app.entitlements" ":com.apple.security.application-groups:0" "$group"
    plist_assert "$label: Finder Sync entitlements: group" "$e/FinderSyncExt.entitlements" ":com.apple.security.application-groups:0" "$group"
    plist_assert "$label: Finder Sync entitlements: sandbox" "$e/FinderSyncExt.entitlements" ":com.apple.security.app-sandbox" true
    for k in :com.apple.security.network.client :com.apple.security.network.server; do
        if plist_get "$e/FileProviderExt.entitlements" "$k" >/dev/null; then fail "$label: extension entitlements must not have $k"; else pass; fi
    done
    if plist_get "$e/app.entitlements" ":com.apple.security.app-sandbox" >/dev/null; then fail "$label: the app must not be sandboxed"; else pass; fi
    assert_eq "$label: no unexpanded Xcode variable in the entitlements" "" "$(grep -l '\$(' "$e"/*.entitlements)"
    assert_eq "$label: no unexpanded @variable@ in the entitlements" "" "$(grep -l '@[A-Z_]*@' "$e"/*.entitlements)"

    # Finder Sync's xcodebuild gets a team only when one is configured
    FS_CMD="$(cd "$b" && ninja -t commands mac_overlayplugin | grep -e '-target FinderSyncExt' | head -1)"
    CFG_DIR="$b"
}

test_configure() {
    section "configure + extension build (Info.plist, entitlements, peer team)"
    need_deps configure || return
    local rev=com.owncloud.desktopclient cmd

    plist_case "empty prefix, ad hoc" "$root" $rev "$rev" "" -DBUILD_FILE_PROVIDER=ON
    assert_not_contains "empty prefix: Finder Sync keeps the project's team" "$FS_CMD" "DEVELOPMENT_TEAM="

    plist_case "prefix ABCDE12345., ad hoc" "$root" $rev "ABCDE12345.$rev" "" \
        -DBUILD_FILE_PROVIDER=ON -DSOCKETAPI_TEAM_IDENTIFIER_PREFIX=ABCDE12345.
    assert_contains "prefix: Finder Sync gets the effective team" "$FS_CMD" "DEVELOPMENT_TEAM=ABCDE12345"

    plist_case "prefix ABCDE12345., identity configured only" "$root" $rev "ABCDE12345.$rev" "ABCDE12345" \
        -DBUILD_FILE_PROVIDER=ON -DSOCKETAPI_TEAM_IDENTIFIER_PREFIX=ABCDE12345. "-DOC_CODESIGN_IDENTITY=Fake Identity"
    assert_not_contains "identity configured: nothing is signed with it at build time" "$(cd "$CFG_DIR" && ninja -t commands mac_fileprovider | grep -e '-target FileProviderExt')" "Fake Identity"
    assert_not_contains "identity configured: the extension is still built ad hoc" "$(cd "$CFG_DIR" && ninja -t commands mac_fileprovider | grep -e '-target FileProviderExt')" "CODE_SIGN_IDENTITY=Fake"
    if [ "$(codesign -dv "$CFG_DIR/shell_integration/MacOSX/OwnCloudFileProvider/Debug/FileProviderExt.appex" 2>&1 | sed -n 's/^TeamIdentifier=//p')" = "not set" ]; then pass; else fail "identity configured: the built extension is ad hoc signed (no team)"; fi

    plist_case "OC_DEVELOPMENT_TEAM wins over the prefix" "$root" $rev "ABCDE12345.$rev" "ZYXWV98765" \
        -DBUILD_FILE_PROVIDER=ON -DSOCKETAPI_TEAM_IDENTIFIER_PREFIX=ABCDE12345. "-DOC_CODESIGN_IDENTITY=Fake Identity" -DOC_DEVELOPMENT_TEAM=ZYXWV98765

    plist_case "identity without any team" "$root" $rev "$rev" "" -DBUILD_FILE_PROVIDER=ON "-DOC_CODESIGN_IDENTITY=Fake Identity"
    assert_contains "identity without a team warns at configure time" "$CFG_OUT" "no development team is set"

    # -- a branded dev build: the branding script's output configures, and carries its domain
    if [ -z "$worktree" ]; then
        worktree="$work/wt"
        git -C "$root" worktree add --detach "$worktree" HEAD >/dev/null 2>&1 || { fail "cannot create the throwaway worktree"; return; }
        cp "$here/setup_dev_branding.sh" "$worktree/admin/osx/setup_dev_branding.sh"
    fi
    run "$worktree/admin/osx/setup_dev_branding.sh" com.example.owncloud-dev; assert_rc_ok "branding for the configure"
    plist_case "branded dev build" "$worktree" com.example.owncloud-dev "ABCDE12345.com.example.owncloud-dev" "" \
        -DBUILD_FILE_PROVIDER=ON -DSOCKETAPI_TEAM_IDENTIFIER_PREFIX=ABCDE12345.
    assert_contains "branded build: the theme disables the updater" "$CFG_OUT" "WITHOUT_AUTO_UPDATER was defined in the theme"
    assert_contains "branded build: the app is bin/owncloud-dev.app" "$(cd "$CFG_DIR" && ninja -t targets all | grep -e '^bin/owncloud-dev.app/Contents/MacOS/owncloud-dev:')" "owncloud-dev.app/Contents/MacOS/owncloud-dev"
    rm -rf "$worktree/branding"
}

# ---------------------------------------------------------------------------------------------
# build: the real bundle after mac_sign_dev, ad hoc
# ---------------------------------------------------------------------------------------------

need_build_dir() {
    need_deps "$1" || return 1
    [ -f "$build_dir/CMakeCache.txt" ] || { skip "$1: no configured build dir at $build_dir (set OC_TEST_BUILD_DIR)"; return 1; }
    local ident; ident="$(sed -n 's/^OC_CODESIGN_IDENTITY:STRING=//p' "$build_dir/CMakeCache.txt")"
    if [ "$ident" != "-" ]; then fail "$1: $build_dir is configured with identity '$ident'; these checks only ever sign ad hoc"; return 1; fi
    return 0
}

build_target() { # target [cmake args...]: oc-build.sh builds one target (reconfigures when args are given)
    local target="$1"; shift
    OC_BUILD_TARGET="$target" "$deps/oc-build.sh" "$root" "$build_dir" "$@" >"$work/build.out" 2>&1
}

check_real_bundle_entitlements() { # label
    local app="$build_dir/bin/owncloud.app" label="$1" prefix rev group k
    prefix="$(sed -n 's/^SOCKETAPI_TEAM_IDENTIFIER_PREFIX:STRING=//p' "$build_dir/CMakeCache.txt")"
    rev="$(plist_get "$app/Contents/Info.plist" :CFBundleIdentifier)"
    group="$prefix$rev"
    run codesign --verify --strict --deep "$app"; assert_rc_ok "$label: the signed app verifies"
    run codesign --verify --strict "$app/Contents/PlugIns/FinderSyncExt.appex"; assert_rc_ok "$label: Finder Sync verifies"
    local t="$work/real-ent"; mkdir -p "$t"
    ent_dump "$app" "$t/app"
    plist_assert "$label: app group" "$t/app" ":com.apple.security.application-groups:0" "$group"
    assert_eq "$label: app has only the group entitlement" "1" "$(plutil -convert json -o - "$t/app" | tr ',' '\n' | grep -c 'com.apple')"
    ent_dump "$app/Contents/PlugIns/FinderSyncExt.appex" "$t/fs"
    plist_assert "$label: Finder Sync sandbox" "$t/fs" ":com.apple.security.app-sandbox" true
    plist_assert "$label: Finder Sync group" "$t/fs" ":com.apple.security.application-groups:0" "$group"
    assert_eq "$label: Finder Sync has exactly sandbox and group" "2" "$(plutil -convert json -o - "$t/fs" | tr ',' '\n' | grep -c 'com.apple')"
    if [ -d "$app/Contents/PlugIns/FileProviderExt.appex" ]; then
        run codesign --verify --strict "$app/Contents/PlugIns/FileProviderExt.appex"; assert_rc_ok "$label: the extension verifies"
        ent_dump "$app/Contents/PlugIns/FileProviderExt.appex" "$t/fp"
        plist_assert "$label: extension sandbox" "$t/fp" ":com.apple.security.app-sandbox" true
        plist_assert "$label: extension group" "$t/fp" ":com.apple.security.application-groups:0" "$group"
        for k in :com.apple.security.network.client :com.apple.security.network.server; do
            if plist_get "$t/fp" "$k" >/dev/null; then fail "$label: the extension must not have $k"; else pass; fi
        done
        assert_eq "$label: extension has exactly sandbox and group" "2" "$(plutil -convert json -o - "$t/fp" | tr ',' '\n' | grep -c 'com.apple')"
        local plist="$app/Contents/PlugIns/FileProviderExt.appex/Contents/Info.plist"
        plist_assert "$label: copied appex CFBundleIdentifier" "$plist" ":CFBundleIdentifier" "$rev.FileProviderExt"
        plist_assert "$label: copied appex has no peer team (ad hoc)" "$plist" ":OCFPTeamIdentifier" ""
        plist_assert "$label: copied appex document group" "$plist" ":NSExtension:NSExtensionFileProviderDocumentGroup" "$group"
        run codesign -dv "$app/Contents/PlugIns/FileProviderExt.appex"
        assert_contains "$label: extension signature has no team" "$OUT" "TeamIdentifier=not set"
    fi
    run codesign -dv "$app"; assert_contains "$label: app signature has no team" "$OUT" "TeamIdentifier=not set"
    local probe="$app/Contents/MacOS/$PROBE"
    if [ -f "$probe" ]; then
        run codesign --verify --strict "$probe"; assert_rc_ok "$label: the probe verifies"
        run codesign -dv "$probe"
        assert_contains "$label: the probe is signed with the app's identifier" "$OUT" "Identifier=$rev"
        assert_contains "$label: the probe signature has no team" "$OUT" "TeamIdentifier=not set"
        ent_dump "$probe" "$t/probe"
        plist_assert "$label: probe group" "$t/probe" ":com.apple.security.application-groups:0" "$group"
        assert_eq "$label: probe has only the group entitlement" "1" "$(plutil -convert json -o - "$t/probe" | tr ',' '\n' | grep -c 'com.apple')"
        # live_gate_l0.sh compares hello.txt with its own copy of the probe's bytes
        local hello; hello="$(sed -n "s/^HELLO_CONTENTS='\(.*\)'.*/\1/p" "$root/test/fileprovider/live_gate_l0.sh")"
        if [ -n "$hello" ] && strings "$probe" | grep -qxF "$hello"; then pass; else fail "$label: the probe serves the bytes live_gate_l0.sh expects ('$hello')"; fi
    fi
}

test_build() {
    section "real bundle after mac_sign_dev ($build_dir)"
    need_build_dir build || return
    if [ "$(sed -n 's/^BUILD_FILE_PROVIDER:BOOL=//p' "$build_dir/CMakeCache.txt")" != ON ]; then skip "build: BUILD_FILE_PROVIDER is not ON in $build_dir"; return; fi
    build_target mac_sign_dev; if [ $? -eq 0 ]; then pass; else fail "build: mac_sign_dev" "$(tail -15 "$work/build.out")"; return; fi
    [ -d "$build_dir/bin/owncloud.app/Contents/PlugIns/FileProviderExt.appex" ] && pass || fail "build: FileProviderExt.appex is in the bundle"
    # System Settings names the File Provider after the bundle
    local name; name="$(plist_get "$build_dir/bin/owncloud.app/Contents/Info.plist" :CFBundleName)"
    if [ -n "$name" ]; then pass; else fail "build: the app has a CFBundleName"; fi
    plist_assert "build: CFBundleDisplayName is CFBundleName" "$build_dir/bin/owncloud.app/Contents/Info.plist" :CFBundleDisplayName "$name"
    if [ "$(sed -n 's/^BUILD_TESTING:BOOL=//p' "$build_dir/CMakeCache.txt")" = ON ]; then
        assert_exists "build: the probe is in Contents/MacOS" "$build_dir/bin/owncloud.app/Contents/MacOS/$PROBE"
    else
        skip "build: BUILD_TESTING is off, no probe"
    fi
    check_real_bundle_entitlements "ON"
    run "$root/test/fileprovider/live_gate_l0.sh" --dry-run "$build_dir/bin/owncloud.app"
    assert_rc_refused "build: live_gate_l0.sh refuses the stock-identity build" "stock bundle id com.owncloud.desktopclient"
}

# ---------------------------------------------------------------------------------------------
# toggle: BUILD_FILE_PROVIDER ON -> OFF
# ---------------------------------------------------------------------------------------------

test_toggle() {
    section "BUILD_FILE_PROVIDER ON -> OFF ($build_dir; reconfigures it, restores ON)"
    need_build_dir toggle || return
    local app="$build_dir/bin/owncloud.app" plug=ownCloud_vfs_macfileprovider.so
    build_target mac_sign_dev -DBUILD_FILE_PROVIDER=ON "-DVIRTUAL_FILE_SYSTEM_PLUGINS=off;win"
    if [ $? -ne 0 ]; then fail "toggle: ON build" "$(tail -15 "$work/build.out")"; return; fi
    assert_exists "ON: the extension is in the bundle" "$app/Contents/PlugIns/FileProviderExt.appex"
    assert_exists "ON: the mac plugin is in the bundle" "$app/Contents/PlugIns/$plug"
    assert_exists "ON: the mac plugin is in bin" "$build_dir/bin/$plug"

    build_target mac_sign_dev -DBUILD_FILE_PROVIDER=OFF
    if [ $? -ne 0 ]; then fail "toggle: OFF build" "$(tail -15 "$work/build.out")"; else
        pass
        assert_absent "OFF: the extension is removed from the bundle" "$app/Contents/PlugIns/FileProviderExt.appex"
        assert_absent "OFF: the mac plugin is removed from the bundle" "$app/Contents/PlugIns/$plug"
        assert_absent "OFF: the mac plugin is removed from bin" "$build_dir/bin/$plug"
        assert_absent "OFF: no entitlements for the extension" "$build_dir/mac_sign_dev/FileProviderExt.entitlements"
        assert_absent "OFF: the probe is removed from the bundle" "$app/Contents/MacOS/$PROBE"
        assert_exists "OFF: Finder Sync stays" "$app/Contents/PlugIns/FinderSyncExt.appex"
        check_real_bundle_entitlements "OFF (signing succeeded without the extension)"
    fi

    # the explicit exception: "mac" requested by hand keeps the plugin (not the extension)
    build_target mac_sign_dev -DBUILD_FILE_PROVIDER=OFF "-DVIRTUAL_FILE_SYSTEM_PLUGINS=off;win;mac"
    if [ $? -ne 0 ]; then fail "toggle: OFF + explicit mac build" "$(tail -15 "$work/build.out")"; else
        pass
        assert_exists "OFF + explicit mac: the plugin is kept in the bundle" "$app/Contents/PlugIns/$plug"
        assert_exists "OFF + explicit mac: the plugin is kept in bin" "$build_dir/bin/$plug"
        assert_absent "OFF + explicit mac: still no extension" "$app/Contents/PlugIns/FileProviderExt.appex"
    fi

    # BUILD_TESTING off (test/ isn't processed): the probe goes, the extension stays
    build_target mac_sign_dev -DBUILD_FILE_PROVIDER=ON "-DVIRTUAL_FILE_SYSTEM_PLUGINS=off;win" -DBUILD_TESTING=OFF
    if [ $? -ne 0 ]; then fail "toggle: ON without BUILD_TESTING build" "$(tail -15 "$work/build.out")"; else
        pass
        assert_absent "ON without BUILD_TESTING: the probe is removed from the bundle" "$app/Contents/MacOS/$PROBE"
        assert_exists "ON without BUILD_TESTING: the extension stays" "$app/Contents/PlugIns/FileProviderExt.appex"
        run codesign --verify --strict --deep "$app"; assert_rc_ok "ON without BUILD_TESTING: the signed app verifies"
    fi

    build_target mac_sign_dev -DBUILD_FILE_PROVIDER=ON "-DVIRTUAL_FILE_SYSTEM_PLUGINS=off;win" -DBUILD_TESTING=ON
    if [ $? -eq 0 ]; then pass; assert_exists "restored: the extension is back" "$app/Contents/PlugIns/FileProviderExt.appex"
        assert_exists "restored: the probe is back" "$app/Contents/MacOS/$PROBE"
    else fail "toggle: restoring ON" "$(tail -15 "$work/build.out")"; fi
}

# ---------------------------------------------------------------------------------------------

stages=("$@"); [ ${#stages[@]} -gt 0 ] || stages=(scripts)
for s in "${stages[@]}"; do
    case "$s" in
        scripts) test_sign_dev; test_install_dev; test_live_gate_l0; test_live_gate_l1; test_live_gate_l2; test_branding ;;
        gate_l1) test_live_gate_l1 ;;
        gate_l2) test_live_gate_l2 ;;
        configure) test_configure ;;
        build) test_build ;;
        toggle) test_toggle ;;
        all) test_sign_dev; test_install_dev; test_live_gate_l0; test_live_gate_l1; test_live_gate_l2; test_branding; test_configure; test_build; test_toggle ;;
        -h|--help) sed -n '2,/^set -uo/p' "$0" | sed 's/^# \{0,1\}//' | head -n -1; exit 0 ;;
        *) echo "unknown stage: $s" >&2; exit 100 ;;
    esac
done

printf '\n%d passed, %d failed, %d skipped\n' "$passed" "$failed" "$skipped"
[ "$failed" -le 100 ] && exit "$failed" || exit 100
