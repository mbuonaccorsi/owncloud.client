#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 ownCloud GmbH
#
# The logic of test/fileprovider/live_gate_l2.sh, without an app, a probe or a File Provider: as
# test_live_gate_l1_logic.sh, the gate's own functions and step blocks are cut out of the script, after the
# definitions of the gates' library live_gate_lib.sh next to it, and run against a fake probe, a shell
# script that answers the control commands from a table of rules.
#
# What it covers:
#   - the parts shared with L1 that L2 numbers differently: skip_rest (steps 2-16), finish (17 steps,
#     the answers Q1-Q14, the oCIS checklist, the exit status), step 1 with the provider switched off
#   - the step numbers: 1-17, each begun once, in order; the constants the gate shares with the probe and
#     the extension (the action ids, the marker of the L2 commands) are theirs
#   - the guard's L2 checks: a probe without the L2 commands, an extension without the pin action
#   - step 1: the Space paths must be inside the domain root (the gate writes and deletes under them)
#   - the helpers of the write steps: content, wait_server (polling the probe), server_entries (with the
#     ids of the listing, and an older probe's listing without them), entry_names and entry_with_bytes
#     (names with spaces), settle (failed writes, ExcludedFromSync is
#     none, writes while idle), materialized_has and wait_materialized; step 5 settles before it asks
#   - step 2: a domain that refuses the folder is read-only and steps 3-8 are skipped
#   - step 4 (Q2): the conflict copy found by its bytes, the mode (app-made or VersionConflict), no copy
#   - step 6 (Q4): the collision (ruling 6a: the server's items keep name, id and bytes, one new item, no
#     FilenameCollision, both files locally; the ids from the listing, names with blanks too), .DS_Store, the
#     quota (ruling 6b: call_rate, watch_calls with the probe's times and without)
#   - step 7 (Q5): DeletionRejected passes, a deletion that went through fails, a deletion never held
#   - step 10 (Q8): the extension's plist, and the pin replies Unsupported, NotPermitted, None, nothing
#   - --exists-check (F1): the guard wants a probe with --exists-on-attach and passes it on; step 1 reports the probe's
#     main-thread look at Alpha's folder as the answer F1 (returned at once, stalled, no answer), never as a failure;
#     without the option nothing waits for it and F1 is not in the answers
#
# The gate itself is never run here, and nothing starts an app, the real probe or the File Provider.
#
# Usage: test_live_gate_l2_logic.sh [path of live_gate_l2.sh]      (about a minute)
# Env:   OC_TEST_KEEP=1  keep the scratch directory
# Exit status: the number of failed checks (at most 100).
set -uo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
gate="${1:-$here/live_gate_l2.sh}"
source_root="$(cd "$here/../.." && pwd -P)"
[ -f "$gate" ] || { echo "no gate script at $gate" >&2; exit 100; }
# the library the gate sources, next to it
lib="$(cd "$(dirname "$gate")" && pwd -P)/live_gate_lib.sh"
[ -f "$lib" ] || { echo "no gate library at $lib" >&2; exit 100; }
work="$(mktemp -d "${TMPDIR:-/tmp}/oc-l2-logic.XXXXXX")"
work="$(cd "$work" && pwd -P)"

passed=0; failed=0
RC=0; OUT=""

cleanup() {
    # nothing may outlive the test: fake probes and their sleeps
    local pids; pids="$(pgrep -f "$work" 2>/dev/null | grep -vx "$$" | tr '\n' ' ')"
    [ -z "$pids" ] || { kill -KILL $pids 2>/dev/null; true; }
    if [ "${OC_TEST_KEEP:-0}" = 1 ]; then echo "kept $work"; else rm -rf "$work"; fi
}
trap cleanup EXIT
trap 'exit 130' INT TERM

pass() { passed=$((passed + 1)); }
fail() { failed=$((failed + 1)); printf 'FAIL: %s\n' "$1" >&2; [ -z "${2:-}" ] || printf '      %s\n' "$(printf '%s' "$2" | head -c 1500)" >&2; }
section() { printf '\n== %s\n' "$1"; }
assert_eq() { if [ "$2" = "$3" ]; then pass; else fail "$1" "expected '$2', got '$3'"; fi; }
assert_contains() { case "$2" in *"$3"*) pass ;; *) fail "$1" "expected to contain '$3', got: $2" ;; esac; }
assert_not_contains() { case "$2" in *"$3"*) fail "$1" "must not contain '$3', got: $2" ;; *) pass ;; esac; }

# ---------------------------------------------------------------------------------------------
# cutting the gate apart (as test_live_gate_l1_logic.sh)
# ---------------------------------------------------------------------------------------------

# fn <name>: the function, in the library or the gate (the gate's comes last and wins)
fn() {
    awk -v n="$1" '
        !on && index($0, n "() {") == 1 { print; if ($0 ~ /\}[[:space:]]*$/ && $0 !~ /\{[[:space:]]*(#.*)?$/) { next } on = 1; next }
        on { print; if ($0 == "}") on = 0 }' "$lib" "$gate"
}
rng() {
    S="$1" E="$2" I="${3:-}" awk '
        !on && $0 ~ ENVIRON["S"] { on = 1; print; next }
        on { if ($0 ~ ENVIRON["E"]) { if (ENVIRON["I"] != "") print; exit } print }' "$gate"
}
# step_block <n>: the step's code, from its begin to the banner of the next, without the closing "fi # ..." of the
# blocks around the steps
step_block() {
    case "$1" in
        1)  rng '^begin 1 ' '^if \[ "\$user_disabled" = 1 \]; then$'
            rng '^if \[ "\$user_disabled" = 1 \]; then$' '^else$'
            echo 'fi' ;;
        2)  # up to step 3's banner: the step, then the open "if not writable ... else" around steps 3-8
            rng '^begin 2 ' '^# -{20,}'
            printf ':\nfi\n' ;;
        *)  rng "^begin $1 " '^# -{20,}' | grep -v '^fi # ' ;;
    esac
}

# the library (definitions and the run's state only), then the gate's constants and its own functions
build_prelude() {
    {
        echo 'set -uo pipefail'
        cat "$lib"
        rng '^GATE=' '^LOOP_THRESHOLD=' incl
        for f in say attach begin result note answer ask now_ms sha1_of field run_timed wait_line lines_of since count_since start_probe close_control \
            cmd_reply scan_space server_info wait_server wait_ls cat_check quit_probe pending_adds remove_domain removal_report check running spaces_inside_root finish \
            skip_rest answers_report; do
            if [ -z "$(fn "$f")" ]; then echo "neither the gate nor its library has a function $f(): this test needs updating" >&2; exit 100; fi
        done
        # the gate's own
        for f in finish_extra content local_write with_ids server_entries entry_names entry_with_bytes write_calls failed_writes settle watch_calls \
            call_rate server_ids changed_entries materialized_has wait_materialized dataless unlisted_folder; do
            if [ -z "$(fn "$f")" ]; then echo "the gate has no function $f(): this test needs updating" >&2; exit 100; fi
            fn "$f"
        done
        grep -E '^(CONTENT=|IDLE_WRITES=|RATE=)' "$gate"
    } > "$work/prelude.sh"
    # scaled down, as in the L1 test: a timeout n waits n-1 to n seconds, so n >= 2 for anything the fake probe does
    cat >> "$work/prelude.sh" <<'EOF'
T_ROOT_PATH=3; T_USER_ENABLED=2; T_READY=3; T_CONNECT=2; T_CMD=2; T_EXIT=2; T_REMOVE=3; REMOVE_RETRY_WAITS="1 1"; T_LOG=5; T_PROMPT=1
T_SYNC=3; T_VISIBLE=3; T_WRITE=3; T_SETTLE=7; T_MATERIALIZED=3; T_SCAN=3; T_LS=3; T_CAT=3; T_HOLD_MS=1000; T_QUOTA_WATCH=1; WATCH_POLL=0.1
log() { :; }
EOF
}

# the fake probe: FAKE_EVENTS at the start; then for every command line, the first rule of FAKE_RULES
# (lines "<ERE>\t<from>\t<reply>") whose ERE matches the line and whose from is at most the number of lines
# that ERE matched so far; quit ends it as in L1. A reply "-" prints nothing.
make_fake_app() {
    local app="$work/fakeapp"
    mkdir -p "$app/Contents/MacOS"
    cat > "$app/Contents/MacOS/owncloud-fpprobe" <<'EOF'
#!/usr/bin/env bash
if [ "${1:-}" = "--fake-server" ] && [ "${2:-}" = "--remove" ]; then echo DOMAIN_REMOVED; exit 0; fi
[ -z "${FAKE_ARGS:-}" ] || printf '%s\n' "$*" > "$FAKE_ARGS"
[ -z "${FAKE_EVENTS:-}" ] || cat "$FAKE_EVENTS"
# bash 3.2: no associative arrays; a line's count per ERE is kept in a file
while IFS= read -r l; do
    if [ "$l" = quit ]; then echo BYE; echo "DISCONNECT_DOMAIN temporary=1 reason=Fake is not running"; echo DISCONNECTED; exit 0; fi
    [ -f "${FAKE_RULES:-/nonexistent}" ] || continue
    counted=""
    while IFS=$'\t' read -r re from reply || [ -n "$re" ]; do
        [ -n "$re" ] || continue
        printf '%s\n' "$l" | grep -qE -- "$re" || continue
        key="$(printf '%s' "$re" | cksum | cut -d' ' -f1)"
        case " $counted " in
            *" $key "*) ;;
            *) n="$(cat "$FAKE_DIR/seen-$key" 2>/dev/null || echo 0)"; echo $((n + 1)) > "$FAKE_DIR/seen-$key"; counted="$counted $key" ;;
        esac
        if [ "$(cat "$FAKE_DIR/seen-$key")" -ge "$from" ]; then [ "$reply" = - ] || printf '%s\n' "$reply"; break; fi
    done < "$FAKE_RULES"
done
exit 0
EOF
    chmod +x "$app/Contents/MacOS/owncloud-fpprobe"
}

# runcase <name>: the body on stdin runs after the gate's definitions; RC and OUT
runcase() {
    local d="$work/c-$1"
    mkdir -p "$d"
    {
        echo "CASE_DIR='$d'; export FAKE_DIR='$d'"
        echo "out=\"\$CASE_DIR/out\"; mkdir -p \"\$out\"; report=\"\$out/report.txt\"; : > \"\$report\"; state_dir=\"\$out/state\"; start_ts=now"
        echo "app='$work/fakeapp'; probe=\"\$app/Contents/MacOS/owncloud-fpprobe\"; appex=\"\$CASE_DIR/ext.appex\"; bundle_id=com.example.l2logic; team=''; group=g"
        echo "interactive=0; no_prompt=0; with_apps=0"
        cat "$work/prelude.sh"
        cat
    } > "$d/case.sh"
    OUT="$(cd "$d" && perl -e 'alarm 120; exec @ARGV' bash "$d/case.sh" 2>&1)"; RC=$?
}
has_line() { printf '%s\n' "$OUT" | grep -qF -- "$1"; }
assert_line() { if has_line "$2"; then pass; else fail "$1" "no line with '$2' in: $OUT"; fi; }
assert_no_line() { if has_line "$2"; then fail "$1" "unexpected '$2' in: $OUT"; else pass; fi; }

# rules <name> <rule lines with \t>: writes a rules file and exports it in the case (prints the shell for it)
rules() { printf 'printf %q > "$CASE_DIR/rules"; export FAKE_RULES="$CASE_DIR/rules"\n' "$(printf "$1")"; }

build_prelude
make_fake_app
bash -n "$work/prelude.sh" || { echo "the cut-out prelude doesn't parse" >&2; exit 100; }

# ---------------------------------------------------------------------------------------------
# structure and shared constants
# ---------------------------------------------------------------------------------------------

test_structure() {
    section "steps 1-17 and the constants shared with the probe and the extension"
    assert_eq "every step is begun once, in order" "$(seq 1 17 | tr '\n' ' ')" "$(sed -n 's/^begin \([0-9]*\) .*/\1/p' "$gate" | tr '\n' ' ')"
    assert_eq "last_step is 17" "last_step=17" "$(grep -m1 '^last_step=' "$gate")"
    for n in 3 4 5 6 7 8 9 10 11 12 13 14 15 16; do
        bash -n <(printf '%s\n' "$(step_block "$n")") 2>/dev/null && pass || fail "step $n's block parses on its own"
    done

    # a full quota refuses the upload, not the listing before it (a real server answers the PROPFIND)
    assert_eq "step 6 makes the server fail only the PUT of quota.bin" "1" \
        "$(step_block 6 | grep -cE 'cmd_reply "fail alpha l2/quota\.bin 507 PUT"')"

    local pin unpin
    pin="$(sed -n 's/^PIN_ACTION=\([^ ]*\).*/\1/p' "$gate")"; unpin="$(sed -n 's/^UNPIN_ACTION=\([^ ]*\).*/\1/p' "$gate")"
    local plist="$source_root/shell_integration/MacOSX/OwnCloudFileProvider/FileProviderExt/Info.plist"
    # the extension's Swift takes the identifiers from the shared header (W5-A)
    local keys="$source_root/shell_integration/MacOSX/OwnCloudFileProvider/Shared/OCFileProviderKeys.h"
    local probe_src="$source_root/test/fileprovider/probe/fakeserverprobe.cpp"
    for id in "$pin" "$unpin"; do
        grep -qF "<string>$id</string>" "$plist" && pass || fail "the extension's Info.plist declares $id"
        grep -qF "\"$id\"" "$keys" && pass || fail "OCFileProviderKeys.h names $id"
        grep -qF "\"$id\"" "$probe_src" && pass || fail "the probe's pin command uses $id"
    done
    local marker; marker="$(grep -o "grep -aq -- '[^']*' \"\$probe\" || die \"the probe at \$probe has no L2" "$gate" | sed "s/^grep -aq -- '\([^']*\)'.*/\1/")"
    [ -n "$marker" ] && pass || fail "the gate looks for the L2 commands in the probe"
    tr -d '\n' < "$source_root/test/fileprovider/probe/fpprobe.mm" | sed 's/" *"//g' | grep -qF -- "$marker" && pass \
        || fail "fpprobe.mm prints the marker the gate looks for: '$marker'"
}

test_guard() {
    section "the guard's L2 checks"
    local probe_line ext_line
    probe_line="$(grep -E "^grep -aq -- '.*' \"\\\$probe\" \|\| die \"the probe at \\\$probe has no L2" "$gate")"
    ext_line="$(rng '^"\$PB" -c .Print :NSExtension:NSExtensionFileProviderActions' '^ *\|\| die ' incl)"
    [ -n "$probe_line" ] && [ -n "$ext_line" ] && pass || { fail "the gate has both L2 guard lines" "$probe_line / $ext_line"; return; }
    local d="$work/guard"; mkdir -p "$d"
    printf 'usage: owncloud-fpprobe --fake-server\n' > "$d/old-probe"
    printf 'usage\n--fake-server commands (fakeserverprobe.h): add edit rename move delete scan offline online signout pause info list withheld stall fail hold evict download pin unpin materialized quit\n' > "$d/new-probe"
    /usr/libexec/PlistBuddy -c 'Add :NSExtension dict' "$d/old.plist" >/dev/null
    cp "$d/old.plist" "$d/new.plist"
    /usr/libexec/PlistBuddy -c 'Add :NSExtension:NSExtensionFileProviderActions array' -c 'Add :NSExtension:NSExtensionFileProviderActions:0 dict' \
        -c 'Add :NSExtension:NSExtensionFileProviderActions:0:NSExtensionFileProviderActionIdentifier string com.owncloud.fileprovider.action.pin' "$d/new.plist" >/dev/null
    guard() { # <probe file> <plist>
        OUT="$(bash -c "$(cat "$lib"; rng '^GATE=' '^PIN_ACTION=' incl)
probe='$1'; appex='$d/appex'; mkdir -p \"\$appex/Contents\"; cp '$2' \"\$appex/Contents/Info.plist\"
$probe_line
$ext_line
echo PASSED" 2>&1)"; RC=$?
    }
    guard "$d/new-probe" "$d/new.plist"; assert_eq "a probe with the L2 commands and an extension with the action pass" "0" "$RC"
    guard "$d/old-probe" "$d/new.plist"; assert_eq "an L1 probe is refused (100)" "100" "$RC"; assert_contains "... saying so" "$OUT" "has no L2 commands"
    guard "$d/new-probe" "$d/old.plist"; assert_eq "an extension without the pin action is refused (100)" "100" "$RC"
    assert_contains "... naming the action" "$OUT" "no \"Always Keep Downloaded\" action (com.owncloud.fileprovider.action.pin)"
    # before the dry-run exit
    local dry_exit check_line
    dry_exit="$(grep -n '^if \[ "\$dry_run" = 1 \]; then' "$gate" | head -1 | cut -d: -f1)"
    check_line="$(grep -n "has no L2 commands" "$gate" | head -1 | cut -d: -f1)"
    assert_eq "the L2 checks come before the --dry-run exit" "before" "$([ "$check_line" -lt "$dry_exit" ] && echo before || echo after)"
}

# ---------------------------------------------------------------------------------------------
# helpers
# ---------------------------------------------------------------------------------------------

test_helpers() {
    section "helpers: content, server_entries, entry_with_bytes"
    runcase helpers-entries <<'EOF'
content t 5 x; echo "SHA=$SHA BYTES=$(cat "$CONTENT")"
LINE='LIST space=alpha path=l2 count=3 entries=f/250/abc/def/fpC/conflict.txt|f/250/def/def/7a9/conflict (conflicted copy 2026-12-01 101010).txt|d/0/-/-/fpD/sub dir'
cmd_reply() { return 0; }
server_entries alpha l2 e; echo "STATUS=$?"
printf 'NAME=[%s]\n' "$(entry_names e | tr '\n' '|')"
printf 'COPY=[%s]\n' "$(entry_with_bytes e def conflict.txt)"
printf 'SERVED=[%s]\n' "$(entry_with_bytes e abc)"
printf 'NONE=[%s]\n' "$(entry_with_bytes e 999)"
server_info() { echo "INFO CALLED for a listing with ids: $2"; return 1; }
server_ids e; printf 'IDS=[%s]\n' "$(tr '\n' '|' < "$out/e.ids")"
# an older probe: no ids in the listing; info gives them, for the names without a blank
LINE='LIST space=alpha path=l2 count=2 entries=f/250/abc/def/conflict.txt|f/250/def/def/conflict (copy).txt'
server_entries alpha l2 old; printf 'OLD=[%s]\n' "$(tr '\n' '|' < "$out/old.entries")"
printf 'OLDNAME=[%s]\n' "$(entry_names old | tr '\n' '|')"
server_info() { LINE="INFO space=alpha path=$2 type=file size=1 sha1=x id=info-${2#l2/} etag=e"; echo "INFO CALLED $2"; return 0; }
server_ids old; printf 'OLDIDS=[%s]\n' "$(tr '\n' '|' < "$out/old.ids")"
LINE='LIST space=alpha path=empty count=0 entries='
server_entries alpha empty e2; printf 'EMPTY=%s [%s]\n' "$?" "$(entry_names e2)"
LINE='ERROR command list: no directory alpha/x'
server_entries alpha x e3; echo "ERRSTATUS=$?"
EOF
    assert_line "content: the bytes and their SHA1" "SHA=$(printf xxxxx | shasum -a 1 | cut -d' ' -f1) BYTES=xxxxx"
    assert_line "server_entries succeeds on LIST" "STATUS=0"
    assert_line "names with spaces and parentheses survive" "NAME=[conflict.txt|conflict (conflicted copy 2026-12-01 101010).txt|sub dir|]"
    assert_line "the ids come from the listing, names with blanks too" "IDS=[conflict.txt fpC|conflict (conflicted copy 2026-12-01 101010).txt 7a9|sub dir fpD|]"
    assert_no_line "... without an info call" "INFO CALLED for a listing with ids"
    assert_line "an older probe's listing gets '-' for the id" "OLD=[f/250/abc/def/-/conflict.txt|f/250/def/def/-/conflict (copy).txt|]"
    assert_line "... its names survive" "OLDNAME=[conflict.txt|conflict (copy).txt|]"
    assert_line "... the ids from info, for the names without a blank" "OLDIDS=[conflict.txt info-conflict.txt|]"
    assert_line "... info is asked for that name" "INFO CALLED l2/conflict.txt"
    assert_no_line "... and never for a name with a blank" "INFO CALLED l2/conflict (copy).txt"
    assert_line "the copy is found by its uploaded bytes, the original excepted" "COPY=[conflict (conflicted copy 2026-12-01 101010).txt]"
    assert_line "... or by its served bytes" "SERVED=[conflict.txt]"
    assert_line "no entry with other bytes" "NONE=[]"
    assert_line "an empty directory has no entries" "EMPTY=0 []"
    assert_line "an ERROR reply is a failure" "ERRSTATUS=1"

    section "helpers: wait_server polls the probe"
    runcase helpers-wait <<EOF
$(rules 'info alpha l2/a.txt\t3\tINFO space=alpha path=l2/a.txt type=file size=5 sha1=s id=X etag=e uploaded=GOOD\ninfo alpha l2/a.txt\t1\tINFO space=alpha path=l2/a.txt type=file size=5 sha1=s id=X etag=e uploaded=OLD\ninfo alpha l2/gone.txt\t1\tERROR command info: no alpha/l2/gone.txt\ninfo alpha l2/never.txt\t1\tINFO space=alpha path=l2/never.txt type=file size=1 sha1=s id=Y etag=e')
start_probe >/dev/null
wait_server 3 alpha l2/a.txt ' uploaded=GOOD\$'; echo "A=\$? \$LINE"
wait_server 3 alpha l2/gone.txt "\$GONE"; echo "GONE=\$?"
t0=\$SECONDS; wait_server 2 alpha l2/never.txt ' uploaded=GOOD\$'; echo "NEVER=\$? waited=\$((SECONDS - t0))"
quit_probe >/dev/null
EOF
    assert_line "the third reply matches: success with it" "A=0 INFO space=alpha path=l2/a.txt type=file size=5 sha1=s id=X etag=e uploaded=GOOD"
    assert_line "gone: the ERROR reply" "GONE=0"
    assert_contains "never: a failure after the timeout" "$OUT" "NEVER=1 waited="

    section "helpers: settle"
    # the two settle windows: events appended at each sleep T_SETTLE
    settle_case() {
        runcase "settle-$1" <<EOF
probe_out="\$out/probe.out"; printf '%s\n' 'CREATE parent=p name=a error=None' > "\$probe_out"
phase=0
sleep() { if [ "\${1:-}" = 7 ]; then phase=\$((phase + 1)); case \$phase in 1) printf '%s\n' $2 >> "\$probe_out" ;; 2) printf '%s\n' $3 >> "\$probe_out" ;; esac; else command sleep "\${1:-0}"; fi; }
step_ok=1
settle 0 "writes"; echo "STEP_OK=\$step_ok IDLE=\$IDLE_WRITES"
EOF
    }
    settle_case clean "'MODIFY id=a fields=1 error=None'" "''"
    assert_line "settle: all fine" "STEP_OK=1 IDLE=0"
    settle_case failed "'MODIFY id=a fields=1 error=CannotSynchronize'" "''"
    assert_line "settle: a failed write fails the step" "STEP_OK=0 IDLE=0"
    assert_contains "settle: ... naming it" "$OUT" "failed: MODIFY id=a fields=1 error=CannotSynchronize"
    settle_case retried "''" "'CREATE parent=p name=a error=None'"
    assert_line "settle: a write while idle is something pending" "STEP_OK=0 IDLE=1"
    settle_case excluded "'CREATE parent=p name=.DS_Store error=ExcludedFromSync' 'CREATE parent=p name=~\$doc.docx error=ExcludedFromSync'" "''"
    assert_line "settle: ExcludedFromSync (a .DS_Store, an Office lock file staying local) is no failed write" "STEP_OK=1 IDLE=0"

    section "step 5: the gate's saves settle before the user is asked"
    local block settle_at ask_at
    block="$(step_block 5)"
    settle_at="$(printf '%s\n' "$block" | grep -n '^settle "\$mark5"' | cut -d: -f1)"
    ask_at="$(printf '%s\n' "$block" | grep -n '^ask Q3 ' | cut -d: -f1)"
    assert_eq "settle (line ${settle_at:-none}) comes before the Q3 prompt (line ${ask_at:-none})" "before" \
        "$([ -n "$settle_at" ] && [ -n "$ask_at" ] && [ "$settle_at" -lt "$ask_at" ] && echo before || echo after)"
    assert_eq "step 5 settles once" "1" "$(printf '%s\n' "$block" | grep -c '^settle ')"

    section "helpers: materialized"
    runcase helpers-materialized <<EOF
$(rules 'materialized alpha\t3\tMATERIALIZED_SET space=alpha count=2 paths=/|docs/report.txt\nmaterialized alpha\t1\tMATERIALIZED_SET space=alpha count=1 paths=docs/report.txt.bak')
start_probe >/dev/null
materialized_has docs/report.txt; echo "FIRST=\$?"
wait_materialized docs/report.txt yes 4; echo "YES=\$?"
wait_materialized docs/report.txt no 2; echo "NO=\$?"
quit_probe >/dev/null
EOF
    assert_line "a path is matched whole, not as a prefix" "FIRST=1"
    assert_line "wait_materialized waits until it is listed" "YES=0"
    assert_line "... and fails while it stays listed" "NO=1"
}

# ---------------------------------------------------------------------------------------------
# steps
# ---------------------------------------------------------------------------------------------

test_skip_and_finish() {
    section "step 1 switched off, skip_rest and finish"
    runcase s1-disabled <<EOF
root="\$CASE_DIR/root"; mkdir -p "\$root"
printf 'ROOT_PATH=%s/\nDOMAIN_USER_DISABLED\n' "\$root" > "\$CASE_DIR/events"; export FAKE_EVENTS="\$CASE_DIR/events"
root=""
$(step_block 1)
echo "STEPS: \${step_names[*]}"
quit_probe >/dev/null 2>&1
EOF
    assert_eq "switched off: steps 2-16 are skipped" "STEPS: $(seq 1 16 | tr '\n' ' ' | sed 's/ $//')" "$(printf '%s\n' "$OUT" | grep '^STEPS:')"
    assert_contains "... with the reason" "$OUT" "-- Step 16: SKIP - the provider is switched off"

    # the gate writes and deletes under the Space paths: they must be inside the domain root
    step1_paths() { # <name> <alpha path> <beta path>
        runcase "s1-paths-$1" <<EOF
root="\$CASE_DIR/root"; mkdir -p "\$root/Alpha" "\$root/Beta" "\$CASE_DIR/elsewhere"
printf 'ROOT_PATH=%s/\nDOMAIN_USER_ENABLED\nATTACHED space=alpha id=a path=%s/\nATTACHED space=beta id=b path=%s/\nREADY\n' "\$root" "$2" "$3" > "\$CASE_DIR/events"
export FAKE_EVENTS="\$CASE_DIR/events"
root=""
$(step_block 1)
echo "READY_FLAG=\$ready"
quit_probe >/dev/null 2>&1
EOF
    }
    step1_paths inside '$root/Alpha' '$root/Beta'
    assert_line "Space paths inside the root: PASS" "-- Step 1: PASS"
    step1_paths outside '$CASE_DIR/elsewhere' '$root/Beta'
    assert_line "Alpha outside the root: FAIL" "-- Step 1: FAIL - READY, but the root or a Space path is missing or not inside the root"
    assert_line "... and not ready" "READY_FLAG=0"
    step1_paths prefix '$root-other/Alpha' '$root/Beta'
    assert_line "a sibling dir that only starts with the root's name: FAIL" "-- Step 1: FAIL - READY, but the root or a Space path"
    step1_paths dotdot '$root/../elsewhere' '$root/Beta'
    assert_line "a path that leaves the root through ..: FAIL" "-- Step 1: FAIL - READY, but the root or a Space path is missing or not inside the root"
    step1_paths beta-outside '$root/Alpha' '$CASE_DIR/elsewhere'
    assert_line "Beta outside the root: FAIL" "-- Step 1: FAIL - READY, but the root or a Space path is missing or not inside the root"

    finish_case() { # <name> <results> <domain_removed>
        runcase "f-$1" <<EOF
i=0; for r in $2; do i=\$((i + 1)); step_names+=(\$i); step_results+=("\$r - made up"); done
current_step=\$i; removal=removed; domain_removed=$3; removal_attempted=1
answer Q13 "measured"
finish
EOF
    }
    local all; all="$(for i in $(seq 1 17); do printf 'PASS '; done)"
    finish_case pass "$all" 1
    assert_eq "17 passes, removed: exit 0" "0" "$RC"
    assert_line "Live Gate L2: PASS" "Live Gate L2: PASS"
    assert_line "the answers run to Q14" "Q14: (no answer: its step did not run)"
    assert_line "a given answer is listed" "Q13: measured"
    assert_line "the oCIS checklist is in the report" "== By hand against oCIS"
    assert_contains "... with the mode switch" "$OUT" "Q12: classic -> virtual files"
    finish_case short "$(for i in $(seq 1 14); do printf 'PASS '; done)" 1
    assert_eq "14 of 17 steps: interrupted, exit 1" "1" "$RC"
    finish_case failed "FAIL $(for i in $(seq 2 17); do printf 'INFO '; done)" 0
    assert_eq "a failed step and the domain left behind: exit 2" "2" "$RC"
    assert_no_line "never PASS then" "Live Gate L2: PASS"
}

test_step2() {
    section "step 2: a read-only domain skips the write steps"
    step2() { # <name> <mkdir works: 0|1> <rules>
        runcase "s2-$1" <<EOF
root="\$CASE_DIR/root"; alpha="\$root/Alpha"; beta="\$root/Beta"; mkdir -p "\$alpha" "\$beta"
printf 'CONNECTED\nHELLO version=1 ok=1 error=None\n' > "\$CASE_DIR/events"; export FAKE_EVENTS="\$CASE_DIR/events"
$(rules "$3")
start_probe >/dev/null
$([ "$2" = 1 ] && echo 'mkdir() { return 1; }')
$(step_block 2)
echo "WRITABLE=\$writable STEPS: \${step_names[*]}"
quit_probe >/dev/null 2>&1
EOF
    }
    step2 writable 0 'info alpha l2\t1\tINFO space=alpha path=l2 type=dir size=0 sha1=- id=D etag=e'
    assert_line "the folder reaches the server: writable, PASS" "-- Step 2: PASS"
    assert_contains "... nothing skipped" "$OUT" "WRITABLE=1 STEPS: 2"
    step2 refused 1 'info alpha l2\t1\tERROR command info: no alpha/l2'
    assert_line "mkdir refused: FAIL" "-- Step 2: FAIL"
    assert_contains "... steps 3-8 skipped" "$OUT" "WRITABLE=0 STEPS: 2 3 4 5 6 7 8"
    assert_contains "... with the reason" "$OUT" "-- Step 8: SKIP - the domain is not writable (step 2)"
    step2 neveruploaded 0 'info alpha l2\t1\tERROR command info: no alpha/l2'
    assert_contains "mkdir works locally but never reaches the server: read-only too" "$OUT" "WRITABLE=0"
    assert_contains "... saying why" "$OUT" "this build lacks W4-A's writes"
}

# stubs for the step cases: local writes succeed; the server answers from $SERVER_LINE (info) and $ENTRIES (list)
STUBS='
local_write() { RC=0; return 0; }
cat_check() { RC=0; case "$1" in *"${CAT_FAIL_ON:-/no-such-file}") return 1 ;; esac; [ "${CAT_OK:-1}" = 1 ]; }
scan_space() { return 0; }
wait_ls() { WAITED_MS=1; [ "${LS_OK:-1}" = 1 ]; }
sleep() { :; }
'

test_step4() {
    section "step 4 (Q2): the conflict"
    step4() { # <name> <entries> <MODIFY events>
        runcase "s4-$1" <<EOF
alpha="\$CASE_DIR/alpha"; l2="\$alpha/l2"; mkdir -p "\$l2"; T_SYNC=2
probe_out="\$out/probe.out"; : > "\$probe_out"
$STUBS
content q2-local 250 L; local_sha="\$SHA"; content q2-server 300 S; server_sha="\$SHA"
wait_server() { LINE="INFO space=alpha path=l2/conflict.txt type=file size=300 sha1=\$server_sha id=CID etag=e"; return 0; }
cmd_reply() { case "\$1" in edit*) LINE="CHANGED edit alpha/l2/conflict.txt"; printf '%s\n' $3 >> "\$probe_out" ;; esac; return 0; }
server_entries() { printf '%s\n' $2 | sed "s/LOCAL/\$local_sha/g; s/SERVER/\$server_sha/g" | with_ids > "\$out/\$3.entries"; }
step_ok=1
$(step_block 4)
printf 'ANSWER: %s\n' "\${answers[@]}"
EOF
    }
    step4 appcopy "'f/300/SERVER/-/conflict.txt' 'f/250/LOCAL/LOCAL/conflict (conflicted copy).txt'" "'MODIFY id=CID fields=1 error=None'"
    assert_line "the app's conflict copy: PASS, saying how" "-- Step 4: PASS - the app uploaded the conflict copy"
    assert_contains "the answer names the copy" "$OUT" "conflict copy \"conflict (conflicted copy).txt\" on the server with the local bytes"
    step4 system "'f/300/SERVER/-/conflict.txt' 'f/250/LOCAL/LOCAL/conflict 2.txt'" "'MODIFY id=CID fields=1 error=VersionConflict'"
    assert_line "VersionConflict, the system's copy: PASS, saying so" "-- Step 4: PASS - the system resolved it"
    step4 lost "'f/300/SERVER/-/conflict.txt'" "'MODIFY id=CID fields=1 error=None'"
    assert_line "no copy with the local bytes: FAIL" "-- Step 4: FAIL"
    assert_contains "... data lost" "$OUT" "the local bytes are on the server as \"nothing\""
    step4 overwritten "'f/250/LOCAL/LOCAL/conflict.txt'" "'MODIFY id=CID fields=1 error=None'"
    assert_line "the local edit overwrote the server's version (no other name): FAIL" "-- Step 4: FAIL"
}

test_step7() {
    section "step 7 (Q5): the held deletion"
    step7() { # <name> <events after HOLD> <HELD seen: 1|0>
        runcase "s7-$1" <<EOF
alpha="\$CASE_DIR/alpha"; l2="\$alpha/l2"; mkdir -p "\$l2"; T_SYNC=2
probe_out="\$out/probe.out"; : > "\$probe_out"
$STUBS
wait_server() { LINE="INFO space=alpha path=l2/keep.txt type=file size=200 sha1=\$(content x 200 R; echo "\$SHA") id=KID etag=e"; return 0; }
cmd_reply() {
    case "\$1" in
        hold\ delete\ 0) LINE="HOLD call=delete ms=0" ;;
        hold*) LINE="HOLD call=delete ms=1000"; [ "$3" = 1 ] && echo "HELD call=delete id=KID ms=1000" >> "\$probe_out" ;;
        edit*) LINE="CHANGED edit alpha/l2/keep.txt"; printf '%s\n' $2 >> "\$probe_out" ;;
    esac; return 0
}
step_ok=1
$(step_block 7)
printf 'ANSWER: %s\n' "\${answers[@]}"
EOF
    }
    step7 rejected "'DELETE id=KID error=DeletionRejected'" 1
    assert_line "DeletionRejected: PASS" "-- Step 7: PASS"
    step7 deleted "'DELETE id=KID error=None'" 1
    assert_line "the deletion went through: FAIL" "-- Step 7: FAIL"
    assert_contains "... the answer says so" "$OUT" "ANSWER: Q5|NO: DELETE id=KID error=None"
    step7 notheld "'DELETE id=KID error=None'" 0
    assert_line "never held: FAIL" "-- Step 7: FAIL"
    assert_contains "... saying the deletion never came" "$OUT" "the deletion reaches the probe within 2s"
}

test_step10() {
    section "step 10 (Q8): the pin action"
    step10() { # <name> <pin reply> [plist: full|nobadge]
        runcase "s10-$1" <<EOF
alpha="\$CASE_DIR/alpha"; mkdir -p "\$alpha/docs"; probe_out="\$out/probe.out"; : > "\$probe_out"
mkdir -p "\$appex/Contents"; p="\$appex/Contents/Info.plist"
/usr/libexec/PlistBuddy -c 'Add :CFBundleIdentifier string com.example.l2logic.FileProviderExt' -c 'Add :NSExtension dict' \
    -c 'Add :NSExtension:NSExtensionFileProviderActions array' \
    -c 'Add :NSExtension:NSExtensionFileProviderActions:0 dict' -c "Add :NSExtension:NSExtensionFileProviderActions:0:NSExtensionFileProviderActionIdentifier string \$PIN_ACTION" \
    -c 'Add :NSExtension:NSExtensionFileProviderActions:0:NSExtensionFileProviderActionActivationRule string x.userInfo.pinned != YES' \
    -c 'Add :NSExtension:NSExtensionFileProviderActions:1 dict' -c "Add :NSExtension:NSExtensionFileProviderActions:1:NSExtensionFileProviderActionIdentifier string \$UNPIN_ACTION" \
    -c 'Add :NSExtension:NSExtensionFileProviderActions:1:NSExtensionFileProviderActionActivationRule string x.userInfo.pinned == YES' \
    -c 'Add :NSExtension:NSFileProviderDecorations array' -c 'Add :NSExtension:NSFileProviderDecorations:0 dict' \
    -c "Add :NSExtension:NSFileProviderDecorations:0:Identifier string com.example.l2logic.FileProviderExt$([ "${3:-full}" = nobadge ] && echo .other || echo .pinned)" "\$p" >/dev/null
cmd_reply() { case "\$1" in pin*) LINE='$2' ;; unpin*) LINE='UNPIN space=alpha path=docs/report.txt id=R error=Unsupported message=x' ;; esac; [ -n "\$LINE" ]; }
step_ok=1
$(step_block 10)
EOF
    }
    step10 unsupported 'PIN space=alpha path=docs/report.txt id=R error=Unsupported message=not yet'
    assert_line "Unsupported: PASS, not supported yet" "-- Step 10: PASS - not supported yet (Unsupported)"
    step10 notpermitted 'PIN space=alpha path=docs/report.txt id=R error=NotPermitted message=no'
    assert_line "NotPermitted (the Wave 3 backend): PASS" "-- Step 10: PASS - not supported yet (NotPermitted)"
    step10 pinned 'PIN space=alpha path=docs/report.txt id=R error=None message='
    assert_line "None: PASS, pinned" "-- Step 10: PASS - pinned"
    step10 other 'PIN space=alpha path=docs/report.txt id=R error=CannotSynchronize message=boom'
    assert_line "another error: FAIL" "-- Step 10: FAIL"
    step10 nobadge 'PIN space=alpha path=docs/report.txt id=R error=Unsupported message=x' nobadge
    assert_line "a badge with another identifier: FAIL" "-- Step 10: FAIL"
    assert_contains "... naming the expected one" "$OUT" "the pinned badge is com.example.l2logic.FileProviderExt.pinned"
}

# ---------------------------------------------------------------------------------------------
# W4-D test additions: steps 5, 6, 9, 11, 12, 13 and the cleanup, each with made-up probe replies for both outcomes.
# Nothing here may reach a tty (read is stubbed) or the real osascript.
# ---------------------------------------------------------------------------------------------

# no tty, no TextEdit, in every case below
SAFE='
read() { return 1; }
osascript() { echo "OSASCRIPT RAN" >&2; return 99; }
'

test_step5() {
    section "step 5 (Q3): safe-save, the temp file and the prompt"
    # step5 <name> <saved version on the server: 1|0> <entries of Alpha/l2> <interactive: 0|1> [a write event after the rename]
    step5() {
        runcase "s5-$1" <<EOF
alpha="\$CASE_DIR/alpha"; l2="\$alpha/l2"; mkdir -p "\$l2"; T_SYNC=2; interactive=$4
probe_out="\$out/probe.out"; : > "\$probe_out"
$STUBS
$SAFE
local_write() { local label="\$1"; shift 2; "\$@" > /dev/null 2>&1; RC=\$?; [ "\$label" != q3-rename ] || { [ -z '${5:-}' ] || printf '%s\n' '${5:-}' >> "\$probe_out"; }; return \$RC; }
wait_server() { WAITED_MS=1; LINE="INFO space=alpha path=\$3 type=file size=1 sha1=x id=DOC etag=e"; case "\$4" in *" sha1="*) [ "$2" = 1 ];; *) return 0;; esac; }
server_entries() { printf '%s\n' $3 | with_ids > "\$out/\$3.entries"; }
step_ok=1
$(step_block 5)
printf 'ANSWER: %s\n' "\${answers[@]}"
EOF
    }
    step5 clean 1 "'f/300/a/a/doc.txt'" 0
    assert_line "saved, no temp file: PASS" "-- Step 5: PASS"
    assert_line "not interactive: the question is not asked, an OBSERVE answer" "Q3: OBSERVE (not asked, not interactive)"
    assert_no_line "TextEdit never ran without --apps" "OSASCRIPT RAN"
    assert_contains "... and says so" "$OUT" "TextEdit: SKIP (run with --apps"
    step5 notsaved 0 "'f/300/a/a/doc.txt'" 0
    assert_line "the saved version never reached the server: FAIL" "-- Step 5: FAIL"
    step5 temp 1 "'f/300/a/a/doc.txt' 'f/400/s/s/.doc.txt.l2-save.tmp'" 0
    assert_line "a safe-save temp file left on the server: FAIL" "-- Step 5: FAIL"
    assert_contains "... naming it" "$OUT" "no temp file on the server: .doc.txt.l2-save.tmp"
    step5 lock 1 "'f/300/a/a/doc.txt' 'f/1/a/a/.~lock.doc.txt#'" 0
    assert_line "a LibreOffice lock file left on the server: FAIL" "-- Step 5: FAIL"
    step5 office 1 "'f/300/a/a/doc.txt' 'f/1/a/a/~\$doc.docx'" 0
    assert_line "an Office lock file left on the server: FAIL" "-- Step 5: FAIL"
    step5 legit 1 "'f/300/a/a/doc.txt' 'f/1/a/a/notes~.txt' 'f/1/a/a/report.tmp.txt'" 0
    assert_line "names that merely look like temp files are not: PASS" "-- Step 5: PASS"
    step5 failedwrite 1 "'f/300/a/a/doc.txt'" 0 "MODIFY id=DOC fields=1 error=CannotSynchronize"
    assert_line "a write that failed during the saves: FAIL" "-- Step 5: FAIL"
    # the user is asked and never answers: bounded by T_PROMPT, an OBSERVE answer, the step is not failed by it
    step5 silent 1 "'f/300/a/a/doc.txt'" 1
    assert_line "asked, no answer within the prompt timeout: PASS" "-- Step 5: PASS"
    assert_contains "... recorded as OBSERVE with the timeout" "$OUT" "Q3: OBSERVE (no answer within 1s)"
    assert_contains "... the question was shown" "$OUT" ">>> If Pages, Numbers, Keynote or Word is installed"
}

test_step6() {
    section "step 6 (Q4): collision, .DS_Store, the quota (507 on the PUT only)"
    # step6 <name> <quota events> <.DS_Store events> <entries of Alpha/l2 after the create> <.DS_Store on the server: 1|0>
    #       <quota.bin on the server: 1|0> [<clash.txt events>] [<names whose id differs after the create>]
    # Before the create the server has BEFORE (the server's clash.txt S1 and an older file O1, plus BEFORE_EXTRA; entries
    # with ids, as the probe lists them); with OLD_LIST=1 the entries have no ids (an older probe) and info answers
    # "id-<name>", or "new-<name>" after the create for the names in the 8th argument.
    step6() {
        runcase "s6-$1" <<EOF
alpha="\$CASE_DIR/alpha"; l2="\$alpha/l2"; mkdir -p "\$l2"; T_SYNC=2
probe_out="\$out/probe.out"; : > "\$probe_out"; : > "\$CASE_DIR/cmds"
$STUBS
$SAFE
# server_ids reads the entries; ask never reads here (not interactive)
read() { builtin read "\$@"; }
cmd_reply() { printf '%s\n' "\$1" >> "\$CASE_DIR/cmds"; case "\$1" in add*) LINE="CHANGED \$1" ;; fail*) LINE="FAIL x" ;; *) LINE="" ;; esac; return 0; }
local_write() { local label="\$1"; shift 2; "\$@" > /dev/null 2>&1; RC=\$?; case "\$label" in q4-create) touch "\$CASE_DIR/created"; printf '%s\n' ${7:-} >> "\$probe_out" ;; q4-dsstore) printf '%s\n' $3 >> "\$probe_out" ;; q4-quota) printf '%s\n' $2 >> "\$probe_out" ;; esac; return \$RC; }
wait_server() { WAITED_MS=1; if [ "\$4" = "\$GONE" ]; then case "\$3" in l2/.DS_Store) [ "$5" = 0 ] ;; l2/quota.bin) [ "$6" = 0 ] ;; *) return 0 ;; esac; else return 0; fi; }
server_entries() { printf '%s\n' "server_entries \$3" >> "\$CASE_DIR/cmds"; if [ -e "\$CASE_DIR/created" ]; then printf '%s\n' $4; else printf '%s\n' "\$BEFORE"; fi | sed "s/LOCAL/\${local_clash_sha:-}/g" | with_ids > "\$out/\$3.entries"; }
server_info() { printf '%s\n' "info alpha \$2" >> "\$CASE_DIR/cmds"; local name="\${2#l2/}" id; id="id-\$name"; if [ -e "\$CASE_DIR/created" ]; then case " ${8:-} " in *" \$name "*) id="new-\$name" ;; esac; fi; LINE="INFO space=alpha path=\$2 type=file size=1 sha1=x id=\$id etag=e"; return 0; }
if [ "${OLD_LIST:-0}" = 1 ]; then
BEFORE='f/100/S/-/clash.txt
f/300/O/-/older.txt'
else
BEFORE='f/100/S/-/S1/clash.txt
f/300/O/-/O1/older.txt${BEFORE_EXTRA:+
$BEFORE_EXTRA}'
fi
step_ok=1
$(step_block 6)
sed 's/^/CMD: /' "\$CASE_DIR/cmds"
EOF
    }
    local quota_ok="'CREATE parent=p name=quota.bin error=InsufficientQuota'" ds_ok="'CREATE parent=p name=.DS_Store error=ExcludedFromSync'"
    local quota4 quota7
    quota4="$(for i in 1 2 3 4; do printf "'CREATE parent=p name=quota.bin error=InsufficientQuota' "; done)"
    quota7="$(for i in 1 2 3 4 5 6 7; do printf "'CREATE parent=p name=quota.bin error=InsufficientQuota' "; done)"
    local copy="'f/100/S/-/S1/clash.txt' 'f/120/LOCAL/LOCAL/N1/clash (conflicted copy).txt' 'f/300/O/-/O1/older.txt'"
    local created="'CREATE parent=p name=clash.txt fields=5c7 error=None'"
    step6 clean "$quota_ok" "$ds_ok" "$copy" 0 0 "$created"
    assert_line "all as it should be: PASS" "-- Step 6: PASS"
    assert_line "... the local file under its new name" 'the local clash.txt reached the server under another name: "clash (conflicted copy).txt"'
    assert_line "... nothing else changed" "ok   no server item other than the new one changed name, id or bytes"
    assert_line "... one new item" "ok   one new item on the server (1)"
    assert_line "... no FilenameCollision" "ok   no write call answered FilenameCollision (0)"
    assert_line "... both files locally" 'ok   locally: clash.txt and "clash (conflicted copy).txt" are listed'
    assert_line "... the rate of the quota calls" "ok   quota.bin: no retry loop: 1 call(s), at most 1 in a minute (allowed 6), intervals (ms): none"
    assert_line "the server is told to fail the PUT only" "CMD: fail alpha l2/quota.bin 507 PUT"
    assert_eq "no failure without the verb is ever set (a listing before the PUT must work)" "0" "$(printf '%s\n' "$OUT" | grep -cE '^CMD: fail alpha l2/quota\.bin 507$')"
    assert_eq "the failure is lifted afterwards, once" "1" "$(printf '%s\n' "$OUT" | grep -cE '^CMD: fail alpha l2/quota\.bin off$')"
    assert_eq "... after the one that set it" "507 PUT|off" "$(printf '%s\n' "$OUT" | sed -n 's/^CMD: fail alpha l2\/quota\.bin \(.*\)$/\1/p' | paste -sd '|' -)"
    assert_eq "the server is listed before the create, then after it" "q4-before|q4-after" \
        "$(printf '%s\n' "$OUT" | sed -nE 's/^CMD: server_entries (q4-before|q4-after)$/\1/p' | paste -sd '|' -)"
    assert_eq "the ids come from the listing: no info call for them" "0" "$(printf '%s\n' "$OUT" | grep -cE '^CMD: info alpha l2/(clash|older)')"
    # an older probe's listing has no ids: info gives them, for the names without blanks
    OLD_LIST=1 step6 old-probe "$quota_ok" "$ds_ok" "'f/100/S/-/clash.txt' 'f/120/LOCAL/LOCAL/clash (conflicted copy).txt' 'f/300/O/-/older.txt'" 0 0 "$created"
    assert_line "an older probe's listing: PASS all the same" "-- Step 6: PASS"
    assert_eq "... the ids are asked before and after the create, of the names without blanks" "4" "$(printf '%s\n' "$OUT" | grep -cE '^CMD: info alpha l2/(clash|older)\.txt$')"
    assert_eq "... never of a name with blanks (the probe's info takes none)" "0" "$(printf '%s\n' "$OUT" | grep -cE '^CMD: info alpha l2/clash \(')"
    OLD_LIST=1 step6 old-probe-id-changed "$quota_ok" "$ds_ok" "'f/100/S/-/clash.txt' 'f/120/LOCAL/LOCAL/clash (conflicted copy).txt' 'f/300/O/-/older.txt'" 0 0 "$created" "clash.txt"
    assert_line "an older probe, the server's clash.txt replaced: FAIL" "-- Step 6: FAIL"
    assert_line "... naming it with info's ids" "(changed: clash.txt id-clash.txt;)"
    step6 collision-lost "$quota_ok" "$ds_ok" "'f/100/S/-/S1/clash.txt' 'f/300/O/-/O1/older.txt'" 0 0 "$created"
    assert_line "the local clash.txt never reached the server: FAIL" "-- Step 6: FAIL"
    # L2 run 1: the system renamed the server's file ("clash 2.txt") and created the local one under the name
    step6 server-renamed "$quota_ok" "$ds_ok" "'f/100/S/-/S1/clash 2.txt' 'f/120/LOCAL/LOCAL/N1/clash.txt' 'f/300/O/-/O1/older.txt'" 0 0 \
        "'CREATE parent=p name=clash.txt fields=5c7 error=FilenameCollision' 'MODIFY id=S fields=2 error=None' $created"
    assert_line "the server's file renamed (L2 run 1): FAIL" "-- Step 6: FAIL"
    assert_line "... naming what changed" "FAIL no server item other than the new one changed name, id or bytes (changed: f/100/S/clash.txt;clash.txt S1;)"
    assert_line "... and the FilenameCollision" "FAIL no write call answered FilenameCollision (1)"
    step6 id-changed "$quota_ok" "$ds_ok" "'f/100/S/-/X9/clash.txt' 'f/120/LOCAL/LOCAL/N1/clash (conflicted copy).txt' 'f/300/O/-/O1/older.txt'" 0 0 "$created"
    assert_line "the server's clash.txt replaced by another item of the same name and bytes: FAIL" "-- Step 6: FAIL"
    assert_line "... naming it" "(changed: clash.txt S1;)"
    # a name with blanks: its id is compared too (info could not be asked for it)
    BEFORE_EXTRA='f/5/B/-/B1/notes copy.txt' step6 blank-name-id-changed "$quota_ok" "$ds_ok" "$copy 'f/5/B/-/B2/notes copy.txt'" 0 0 "$created"
    assert_line "a server file with blanks in its name replaced (another id): FAIL" "-- Step 6: FAIL"
    assert_line "... naming it" "(changed: notes copy.txt B1;)"
    assert_line "... still one new item" "ok   one new item on the server (1)"
    step6 older-changed "$quota_ok" "$ds_ok" "'f/100/S/-/S1/clash.txt' 'f/120/LOCAL/LOCAL/N1/clash (conflicted copy).txt' 'f/301/P/-/O1/older.txt'" 0 0 "$created"
    assert_line "another server file changed its bytes: FAIL" "-- Step 6: FAIL"
    step6 two-new "$quota_ok" "$ds_ok" "$copy 'f/120/LOCAL/LOCAL/N2/clash (conflicted copy) (2).txt'" 0 0 "$created"
    assert_line "two new items for one create: FAIL" "-- Step 6: FAIL"
    assert_line "... counted" "FAIL one new item on the server (2)"
    CAT_OK=0 step6 local-not-converged "$quota_ok" "$ds_ok" "$copy" 0 0 "$created"
    assert_line "the local files don't have the bytes: FAIL" "-- Step 6: FAIL"
    # the server is as it should be (name, id, bytes, one new item, no FilenameCollision) and the local files are not
    CAT_FAIL_ON='clash (conflicted copy).txt' step6 local-copy-not-converged "$quota_ok" "$ds_ok" "$copy" 0 0 "$created"
    assert_line "the server's clash.txt untouched, the local renamed copy without the local bytes: FAIL" "-- Step 6: FAIL"
    assert_line "... the server side is all ok (nothing changed)" "ok   no server item other than the new one changed name, id or bytes"
    assert_line "... (the new item)" "ok   one new item on the server (1)"
    assert_line "... (no FilenameCollision)" "ok   no write call answered FilenameCollision (0)"
    assert_line "... (the server's clash.txt keeps its bytes)" "ok   the server's clash.txt keeps its bytes"
    assert_line "... (the local clash.txt has the server's bytes)" "ok   locally: clash.txt has the server's bytes (exit 0)"
    assert_line "... the renamed copy named" 'FAIL locally: "clash (conflicted copy).txt" has the local bytes (exit 0)'
    CAT_FAIL_ON='/clash.txt' step6 local-original-not-converged "$quota_ok" "$ds_ok" "$copy" 0 0 "$created"
    assert_line "the local clash.txt without the server's bytes (the system kept the local file there): FAIL" "-- Step 6: FAIL"
    assert_line "... named" "FAIL locally: clash.txt has the server's bytes (exit 0)"
    assert_line "... the copy is fine" 'ok   locally: "clash (conflicted copy).txt" has the local bytes (exit 0)'
    LS_OK=0 step6 local-copy-not-listed "$quota_ok" "$ds_ok" "$copy" 0 0 "$created"
    assert_line "the server as it should be, the local folder lacks a name: FAIL" "-- Step 6: FAIL"
    assert_line "... named" 'FAIL locally: clash.txt and "clash (conflicted copy).txt" are listed'
    step6 quota-ok "'CREATE parent=p name=quota.bin error=None'" "$ds_ok" "$copy" 0 0 "$created"
    assert_line "quota.bin accepted although the PUT is refused: FAIL (no InsufficientQuota)" "-- Step 6: FAIL"
    assert_eq "... the failure is lifted all the same" "1" "$(printf '%s\n' "$OUT" | grep -cE '^CMD: fail alpha l2/quota\.bin off$')"
    # ruling 6b: four calls within a minute (L2 run 1) are the system's backoff; more than six a minute are a loop
    step6 quota-four "$quota4" "$ds_ok" "$copy" 0 0 "$created"
    assert_line "four createItem calls in a minute: PASS" "-- Step 6: PASS"
    step6 quota-loop "$quota7" "$ds_ok" "$copy" 0 0 "$created"
    assert_line "seven createItem calls in a minute: FAIL (a loop)" "-- Step 6: FAIL"
    assert_contains "... saying so" "$OUT" "FAIL quota.bin: no retry loop: 7 call(s), at most 7 in a minute (allowed 6)"
    step6 quota-onserver "$quota_ok" "$ds_ok" "$copy" 0 1 "$created"
    assert_line "quota.bin on the server although the PUT failed: FAIL" "-- Step 6: FAIL"
    step6 ds-onserver "$quota_ok" "$ds_ok" "$copy" 1 0 "$created"
    assert_line ".DS_Store uploaded: FAIL" "-- Step 6: FAIL"
    step6 ds-loop "$quota_ok" "'CREATE parent=p name=.DS_Store error=CannotSynchronize' 'CREATE parent=p name=.DS_Store error=CannotSynchronize' 'CREATE parent=p name=.DS_Store error=CannotSynchronize' 'CREATE parent=p name=.DS_Store error=CannotSynchronize'" "$copy" 0 0 "$created"
    assert_line ".DS_Store createItem retried in a loop: FAIL" "-- Step 6: FAIL"

    section "step 6: call_rate (ruling 6b) and watch_calls"
    local rates=0
    rate() { # <times...>: RATE and the status
        rates=$((rates + 1))
        runcase "rate-$rates" <<EOF
printf '%s\n' $* | grep . > "\$out/t.times"
call_rate "\$out/t.times"; echo "STATUS=\$? RATE=\$RATE"
EOF
    }
    rate; assert_line "no call: fine" "STATUS=0 RATE=0 call(s), at most 0 in a minute (allowed 6), intervals (ms): none"
    rate 0; assert_line "one call: fine" "STATUS=0 RATE=1 call(s), at most 1 in a minute (allowed 6), intervals (ms): none"
    rate 0 1000 5000 20000; assert_line "growing intervals (L2 run 1 had four calls): fine" "STATUS=0 RATE=4 call(s), at most 4 in a minute (allowed 6), intervals (ms): 1000 4000 15000"
    rate 0 0 0; assert_line "calls seen in one look (interval 0) don't shrink" "STATUS=0 RATE=3 call(s), at most 3 in a minute (allowed 6), intervals (ms): 0 0"
    rate 0 3000 5500; assert_line "shorter by less than the polling's jitter: fine" "STATUS=0 RATE=3 call(s), at most 3 in a minute (allowed 6), intervals (ms): 3000 2500"
    rate 0 10000 12000; assert_line "a shrinking interval: a loop" "STATUS=1 RATE=3 call(s), at most 3 in a minute (allowed 6), intervals (ms): 10000 2000, shrinking: 10000->2000"
    rate 0 1000 3000 7000 15000 31000 50000; assert_contains "seven in a minute: a loop" "$OUT" "STATUS=1 RATE=7 call(s), at most 7 in a minute (allowed 6)"
    rate 0 1000 3000 7000 15000 31000 63000; assert_contains "seven, never more than six in a minute, growing: fine" "$OUT" "STATUS=0 RATE=7 call(s), at most 6 in a minute (allowed 6)"
    # the boundaries: six calls in a minute are allowed, a seventh inside it is a loop; an interval may be shorter than the one
    # before by the polling's jitter (1000 ms), not by more
    rate 0 1000 3000 7000 15000 31000; assert_line "six in a minute, growing: fine" "STATUS=0 RATE=6 call(s), at most 6 in a minute (allowed 6), intervals (ms): 1000 2000 4000 8000 16000"
    rate 0 1000 3000 7000 15000 31000 60000; assert_contains "a seventh exactly a minute after the first: not in its minute" "$OUT" "STATUS=0 RATE=7 call(s), at most 6 in a minute (allowed 6)"
    rate 0 1000 3000 7000 15000 31000 59999; assert_contains "a seventh a millisecond sooner: a loop" "$OUT" "STATUS=1 RATE=7 call(s), at most 7 in a minute (allowed 6), intervals (ms): 1000 2000 4000 8000 16000 28999"
    rate 0 0 0 0 0 0 0; assert_contains "seven calls seen in one look: a loop (the rate, not a shrinking interval)" "$OUT" "STATUS=1 RATE=7 call(s), at most 7 in a minute (allowed 6), intervals (ms): 0 0 0 0 0 0"
    rate 0 4000 7000; assert_line "shorter by exactly the jitter: fine" "STATUS=0 RATE=3 call(s), at most 3 in a minute (allowed 6), intervals (ms): 4000 3000"
    rate 0 4000 6999; assert_line "shorter by a millisecond more: shrinking" "STATUS=1 RATE=3 call(s), at most 3 in a minute (allowed 6), intervals (ms): 4000 2999, shrinking: 4000->2999"
    rate 0 4000 8000 11000 13999 15000; assert_contains "only the pair that shrinks by more than the jitter is named" "$OUT" "intervals (ms): 4000 4000 3000 2999 1001, shrinking: 2999->1001"
    # as it is: each interval is compared with the one before it only, so a slow decay never trips the check (the rate alone stops a loop)
    rate 0 10000 19100 27300 34600 41000; assert_line "intervals shrinking by less than the jitter every time: passes (pinned)" "STATUS=0 RATE=6 call(s), at most 6 in a minute (allowed 6), intervals (ms): 10000 9100 8200 7300 6400"
    unset -f rate

    # the times are when the gate saw the lines: two calls about 0.3 s and 1.2 s after the watch began
    runcase watch <<'EOF'
probe_out="$out/probe.out"; printf '%s\n' 'CREATE parent=p name=quota.bin error=InsufficientQuota' > "$probe_out"
mark="$(lines_of "$probe_out")"
( sleep 0.3; echo 'CREATE parent=p name=quota.bin error=InsufficientQuota' >> "$probe_out"; echo 'CREATE parent=p name=other error=None' >> "$probe_out"
  sleep 0.9; echo 'CREATE parent=p name=quota.bin error=InsufficientQuota' >> "$probe_out" ) &
watch_calls "$mark" '^CREATE .* name=quota\.bin ' 3 w
wait
awk 'NR == 1 { a = $1 } NR == 2 { b = $1 } END { d = b - a; print "COUNT=" NR " GAP_OK=" ((d >= 600 && d <= 1600) ? 1 : 0) " FIRST_OK=" ((a >= 150 && a <= 1000) ? 1 : 0) }' "$out/w.times"
EOF
    assert_line "watch_calls: the calls after the mark that match, one line each" "COUNT=2"
    assert_contains "... time-stamped as they arrive (the first after about 0.3 s, the next 0.9 s later)" "$OUT" "GAP_OK=1 FIRST_OK=1"

    # with the probe's own times (--event-times, probe_times): those, not when the gate saw the lines; a call before the
    # watch began is negative, one printed after the watch ended doesn't count
    runcase watch-times <<'EOF'
probe_out="$out/probe.out"; probe_times="$out/probe.times"
t="$(now_ms)"
printf '%s\n' 'CREATE parent=p name=quota.bin error=InsufficientQuota' > "$probe_out"
printf '%s %s\n' "$((t - 5000))" 'CREATE parent=p name=quota.bin error=InsufficientQuota' > "$probe_times"
mark="$(lines_of "$probe_out")"
for e in "$((t - 2000)) CREATE parent=p name=quota.bin error=InsufficientQuota" "$((t - 1500)) CREATE parent=p name=other error=None" \
    "$((t + 300)) CREATE parent=p name=quota.bin error=InsufficientQuota" "$((t + 900000)) CREATE parent=p name=quota.bin error=InsufficientQuota"; do
    printf '%s\n' "${e#* }" >> "$probe_out"; printf '%s\n' "$e" >> "$probe_times"
done
watch_calls "$mark" '^CREATE .* name=quota\.bin ' 2 w
awk 'NR == 1 { a = $1 } NR == 2 { b = $1 } END { print "COUNT=" NR " BEFORE_OK=" ((a >= -2600 && a <= -1900) ? 1 : 0) " AFTER_OK=" ((b >= -300 && b <= 300) ? 1 : 0) }' "$out/w.times"
EOF
    assert_line "watch_calls with the probe's times: the matching calls after the mark, none after the watch" "COUNT=2"
    assert_contains "... at the probe's times (2 s before the watch, 0.3 s into it), not when the gate saw them" "$OUT" "BEFORE_OK=1 AFTER_OK=1"
}

test_step9() {
    section "step 9 (Q7): evict through the probe, cat, the materialised set"
    # step9 <name> <evict error> <the file becomes dataless: 1|0> <the set drops it: 1|0> <cat fetches: 1|0> <download fetches: 1|0>
    step9() {
        runcase "s9-$1" <<EOF
alpha="\$CASE_DIR/alpha"; mkdir -p "\$alpha/docs"; probe_out="\$out/probe.out"; : > "\$probe_out"
$STUBS
$SAFE
mat="\$CASE_DIR/mat"; dl="\$CASE_DIR/dataless"
dataless() { [ -e "\$dl" ]; }
server_info() { LINE="INFO space=alpha path=\$2 type=file size=4096 sha1=REPORTSHA id=R etag=e"; return 0; }
cat_check() { RC=0; touch "\$mat"; rm -f "\$dl"; [ "$5" != 1 ] || echo "FETCH id=R" >> "\$probe_out"; return 0; }
wait_materialized() { WAITED_MS=1; case "\$2" in yes) [ -e "\$mat" ] ;; no) [ ! -e "\$mat" ] ;; esac; }
cmd_reply() {
    case "\$1" in
        evict*) LINE="EVICT space=alpha path=docs/report.txt id=R error=$2 message="; [ "$3" != 1 ] || touch "\$dl"; [ "$4" != 1 ] || rm -f "\$mat" ;;
        download*) LINE="DOWNLOAD space=alpha path=docs/notes.txt id=N"; [ "$6" != 1 ] || echo "FETCHED id=N bytes=1" >> "\$probe_out" ;;
    esac
    return 0
}
step_ok=1
$(step_block 9)
printf 'ANSWER: %s\n' "\${answers[@]}"
EOF
    }
    step9 pass None 1 1 1 1
    assert_line "evicted, dataless, set follows, fetched again: PASS" "-- Step 9: PASS"
    assert_contains "... the answer says the download fetched" "$OUT" "requestDownload fetched it"
    step9 unsupported Unsupported 0 1 1 1
    assert_line "the probe's evict failed (Unsupported): FAIL" "-- Step 9: FAIL"
    step9 errorbutgone Unsupported 1 1 1 1
    assert_line "the probe's evict answered an error although the file went dataless (something else evicted it): FAIL" "-- Step 9: FAIL"
    step9 nothing None 0 1 1 1
    assert_line "evict says None but the file stays downloaded: FAIL (bounded)" "-- Step 9: FAIL"
    assert_contains "... the check names it" "$OUT" "docs/report.txt is dataless"
    step9 setstays None 1 0 1 1
    assert_line "the materialised set still lists the evicted file: FAIL" "-- Step 9: FAIL"
    step9 nofetch None 1 1 0 1
    assert_line "cat after the eviction without a new FETCH: FAIL" "-- Step 9: FAIL"
    step9 nodownload None 1 1 1 0
    assert_line "requestDownload without a fetch is a note, not a failure: PASS" "-- Step 9: PASS"
    assert_contains "... noted" "$OUT" "requestDownload: no fetch within"
}

test_step11_to_13() {
    section "steps 11-13 (Q9-Q11): sign-out, pause, the provider switched off"
    # step11 <name> <unlisted folder ok: 1|0> <signout disconnects: 1|0> <ls exit status> <reconnected: 1|0> <resolved: 1|0> <lists after online: 1|0> <interactive>
    step11() {
        runcase "s11-$1" <<EOF
alpha="\$CASE_DIR/alpha"; root="\$CASE_DIR/root"; mkdir -p "\$alpha" "\$root"; probe_out="\$out/probe.out"; : > "\$probe_out"; interactive=$8
$STUBS
$SAFE
unlisted_folder() { [ "$2" = 1 ]; }
run_timed() { RC=$4; echo "ls: made up" > "\$out/\$2.txt"; }
wait_ls() { WAITED_MS=1; [ "$7" = 1 ]; }
cmd_reply() {
    case "\$1" in
        signout) LINE="HOST_STATE space=alpha state=SignedOut"; [ "$3" != 1 ] || echo "DISCONNECT_DOMAIN temporary=0 reason=Signed out" >> "\$probe_out" ;;
        online) LINE="HOST_STATE space=alpha state=Online"; [ "$5" != 1 ] || echo RECONNECT_DOMAIN >> "\$probe_out"; [ "$6" != 1 ] || echo "ERROR_RESOLVED code=NotAuthenticated" >> "\$probe_out" ;;
    esac
    return 0
}
step_ok=1
$(step_block 11)
printf 'ANSWER: %s\n' "\${answers[@]}"
EOF
    }
    step11 pass 1 1 0 1 1 1 0
    assert_line "disconnected, no hang, reconnected, resolved, listing: PASS" "-- Step 11: PASS"
    step11 nodisconnect 1 0 0 1 1 1 0
    assert_line "signout without DISCONNECT_DOMAIN: FAIL" "-- Step 11: FAIL"
    step11 hang 1 1 124 1 1 1 0
    assert_line "ls hangs while signed out (timeout): FAIL" "-- Step 11: FAIL"
    step11 noreconnect 1 1 0 0 1 1 0
    assert_line "online without RECONNECT_DOMAIN: FAIL" "-- Step 11: FAIL"
    step11 unresolved 1 1 0 1 0 1 0
    assert_line "NotAuthenticated never resolved: FAIL" "-- Step 11: FAIL"
    step11 nolisting 1 1 0 1 1 0 0
    assert_line "the folder does not list after online: FAIL" "-- Step 11: FAIL"
    step11 nofolder 0 1 0 1 1 1 0
    assert_line "the unlisted folder cannot be set up: FAIL, not a pass by default" "-- Step 11: FAIL"
    assert_no_line "... and no signout was sent" "-- Step 11: PASS"
    step11 silent 1 1 0 1 1 1 1
    assert_line "the user is asked and never answers: still PASS" "-- Step 11: PASS"
    assert_contains "... the question is an OBSERVE after the prompt timeout" "$OUT" "Q9: OBSERVE (no answer within 1s)"

    # step12 <name> <unlisted ok: 1|0> <beta lists: 1|0> <disconnects while paused: 1|0> <ls exit status> <alpha lists after online: 1|0>
    step12() {
        runcase "s12-$1" <<EOF
alpha="\$CASE_DIR/alpha"; beta="\$CASE_DIR/beta"; mkdir -p "\$alpha" "\$beta"; probe_out="\$out/probe.out"; : > "\$probe_out"
$STUBS
$SAFE
unlisted_folder() { [ "$2" = 1 ]; }
run_timed() { RC=$5; echo "ls: made up" > "\$out/\$2.txt"; }
wait_ls() { WAITED_MS=1; case "\$1" in *beta*) [ "$3" = 1 ] ;; *) [ "$6" = 1 ] ;; esac; }
cmd_reply() {
    case "\$1" in
        "pause alpha") LINE="HOST_STATE space=alpha state=Paused"; [ "$4" != 1 ] || echo "DISCONNECT_DOMAIN temporary=0 reason=x" >> "\$probe_out" ;;
        "online alpha") LINE="HOST_STATE space=alpha state=Online" ;;
    esac
    return 0
}
step_ok=1
$(step_block 12)
EOF
    }
    step12 pass 1 1 0 0 1
    assert_line "Beta usable, connected, no hang, Alpha back: PASS" "-- Step 12: PASS"
    step12 betadown 1 0 0 0 1
    assert_line "Beta unusable while Alpha is paused: FAIL" "-- Step 12: FAIL"
    step12 disconnect 1 1 1 0 1
    assert_line "the whole domain disconnected by a pause of one Space: FAIL" "-- Step 12: FAIL"
    step12 hang 1 1 0 124 1
    assert_line "ls hangs in the paused Space: FAIL" "-- Step 12: FAIL"
    step12 alphastays 1 1 0 0 0
    assert_line "Alpha does not list after online: FAIL" "-- Step 12: FAIL"
    step12 nofolders 0 1 0 0 1
    assert_line "the folders cannot be set up: FAIL" "-- Step 12: FAIL"

    # step13 <name> <interactive> <DOMAIN_USER_DISABLED seen> <DisabledByUser reported> <DOMAIN_USER_ENABLED seen> <reconnected> <ls works>
    step13() {
        runcase "s13-$1" <<EOF
alpha="\$CASE_DIR/alpha"; root="\$CASE_DIR/root"; mkdir -p "\$alpha/docs" "\$root"; probe_out="\$out/probe.out"; : > "\$probe_out"; interactive=$2
$STUBS
$SAFE
wait_line() { LINE=x; case "\$2" in *DOMAIN_USER_DISABLED*) [ "$3" = 1 ] ;; *DisabledByUser*) [ "$4" = 1 ] ;; *DOMAIN_USER_ENABLED*) [ "$5" = 1 ] ;; *RECONNECT_DOMAIN*) [ "$6" = 1 ] ;; *) return 1 ;; esac; }
run_timed() { RC=0; if [ "$7" = 1 ]; then echo report.txt > "\$out/\$2.txt"; else : > "\$out/\$2.txt"; fi; }
$(step_block 13)
printf 'ANSWER: %s\n' "\${answers[@]}"
EOF
    }
    step13 notasked 0 1 1 1 1 1
    assert_line "not interactive: OBSERVE, the user is not asked" "-- Step 13: OBSERVE - needs the user to switch the provider off and on"
    assert_no_line "... no instruction is printed" ">>> System Settings"
    step13 pass 1 1 1 1 1 1
    assert_line "switched off and on, DisabledByUser, reconnected, listing: PASS" "-- Step 13: PASS"
    step13 neverswitched 1 0 1 1 1 1
    assert_line "the user never switches it off: a bounded FAIL after the prompt timeout" "-- Step 13: FAIL"
    assert_contains "... naming the timeout" "$OUT" "DOMAIN_USER_DISABLED within 1s"
    step13 neveron 1 1 1 0 1 1
    assert_line "switched off, never on again: FAIL" "-- Step 13: FAIL"
    step13 nostate 1 1 0 1 1 1
    assert_line "the Spaces do not report DisabledByUser: FAIL" "-- Step 13: FAIL"
    step13 noreconnect 1 1 1 1 0 1
    assert_line "no reconnect after switching on: FAIL" "-- Step 13: FAIL"
    step13 nols 1 1 1 1 1 0
    assert_line "ls Alpha/docs does not work again: FAIL" "-- Step 13: FAIL"
}

test_exists_check() {
    section "--exists-check (F1): the guard, step 1's answer, the answers list"
    local guard_block
    guard_block="$(rng '^if \[ "\$exists_check" = 1 \]; then$' '^fi$' incl)"
    [ -n "$guard_block" ] && pass || { fail "the gate has the --exists-check guard block"; return; }
    local d="$work/exists-guard"; mkdir -p "$d"
    printf 'usage: owncloud-fpprobe --fake-server [--state-dir <dir>] [--event-times <file>]\n' > "$d/old-probe"
    printf 'usage: owncloud-fpprobe --fake-server [--state-dir <dir>] [--event-times <file>] [--exists-on-attach <space>]\n' > "$d/new-probe"
    exists_guard() { # <exists_check> <probe file>
        OUT="$(bash -c "$(cat "$lib"; rng '^GATE=' '^PIN_ACTION=' incl)
exists_check=$1; probe='$2'
$guard_block
echo \"PASSED probe_args=[\$probe_args]\"" 2>&1)"; RC=$?
    }
    exists_guard 1 "$d/new-probe"; assert_eq "--exists-check with a probe that has --exists-on-attach passes" "0" "$RC"
    assert_contains "... and asks the probe to look at Alpha's folder" "$OUT" "PASSED probe_args=[--exists-on-attach alpha]"
    exists_guard 1 "$d/old-probe"; assert_eq "--exists-check with an older probe is refused (100)" "100" "$RC"
    assert_contains "... saying so" "$OUT" "has no --exists-on-attach"
    exists_guard 0 "$d/old-probe"; assert_eq "without --exists-check an older probe passes" "0" "$RC"
    assert_contains "... with no extra argument" "$OUT" "PASSED probe_args=[]"
    local dry_exit guard_at
    dry_exit="$(grep -n '^if \[ "\$dry_run" = 1 \]; then' "$gate" | head -1 | cut -d: -f1)"
    guard_at="$(grep -n '^if \[ "\$exists_check" = 1 \]; then' "$gate" | head -1 | cut -d: -f1)"
    assert_eq "the --exists-check guard comes before the --dry-run exit" "before" "$([ -n "$guard_at" ] && [ "$guard_at" -lt "$dry_exit" ] && echo before || echo after)"

    # step 1: <name> <exists_check> <EXISTS line or empty> [disabled]
    step1_exists() {
        local exists_cmd="" enabled=DOMAIN_USER_ENABLED args_cmd=""
        [ -z "$3" ] || exists_cmd="printf '%s\\n' '$3'"
        [ "${4:-}" != disabled ] || enabled=DOMAIN_USER_DISABLED
        [ "$2" != 1 ] || args_cmd='probe_args="--exists-on-attach alpha"'
        runcase "s1-exists-$1" <<EOF
root="\$CASE_DIR/root"; mkdir -p "\$root/Alpha" "\$root/Beta"
{
    printf 'ROOT_PATH=%s/\n$enabled\nATTACHED space=alpha id=a path=%s/Alpha/\n' "\$root" "\$root"
    $exists_cmd
    printf 'ATTACHED space=beta id=b path=%s/Beta/\nREADY\n' "\$root"
} > "\$CASE_DIR/events"
export FAKE_EVENTS="\$CASE_DIR/events" FAKE_ARGS="\$CASE_DIR/args"
exists_check=$2; T_EXISTS=2
$args_cmd
root=""
$(step_block 1)
echo "ARGS=[\$(cat "\$CASE_DIR/args")]"
quit_probe >/dev/null 2>&1
finish_extra
EOF
    }
    step1_exists fast 1 'EXISTS space=alpha exists=1 ms=12 when=attach path=/x/Probe Fake/Alpha/'
    assert_line "returned at once: step 1 passes" "-- Step 1: PASS"
    assert_line "... the answer F1 gives the time, INFO" "F1: INFO: QFileInfo::exists() on Alpha's folder from the main thread right after the attach took 12 ms (exists=1): it returned at once, F1 is a clean-up on this macOS"
    assert_contains "... the probe was asked for it" "$OUT" "ARGS=[--fake-server --state-dir"
    assert_contains "... with --exists-on-attach alpha" "$OUT" "--exists-on-attach alpha]"
    step1_exists slow 1 'EXISTS space=alpha exists=0 ms=45000 when=attach path=/x/Alpha/'
    assert_line "stalled: step 1 still passes" "-- Step 1: PASS"
    assert_line "... the answer F1 says it stalled" "F1: INFO: QFileInfo::exists() on Alpha's folder from the main thread right after the attach took 45000 ms (exists=0): it stalled, F1 and F2 are confirmed on this macOS"
    step1_exists command 1 'EXISTS space=alpha exists=1 ms=7 when=command path=/x/Alpha/'
    assert_line "an EXISTS of a command is not the one at the attach: no answer" "F1: INFO: no answer of QFileInfo::exists() on Alpha's folder from the main thread within 2s"
    assert_line "... step 1 still passes" "-- Step 1: PASS"
    step1_exists none 1 ''
    assert_line "no EXISTS line: the answer F1 says it stalls" "F1: INFO: no answer of QFileInfo::exists() on Alpha's folder from the main thread within 2s of the start: it stalls, F1 and F2 are confirmed on this macOS"
    assert_line "... step 1 still passes" "-- Step 1: PASS"
    assert_line "... the answers list it" "== L2 answers"
    step1_exists off 0 'EXISTS space=alpha exists=1 ms=12 when=attach path=/x/Alpha/'
    assert_line "without --exists-check step 1 passes" "-- Step 1: PASS"
    assert_no_line "... no answer F1, not even in the answers list" "F1:"
    assert_line "... and the probe gets no extra argument" "ARGS=[--fake-server --state-dir"
    assert_not_contains "... none" "$OUT" "--exists-on-attach"
    step1_exists disabled 1 '' disabled
    assert_line "switched off: step 1 fails as before" "-- Step 1: FAIL - the provider is switched off"
    assert_no_line "... nothing waits for the look, no answer" "F1: INFO"
    assert_line "... F1 is listed without an answer" "F1: (no answer: its step did not run)"
    unset -f exists_guard step1_exists
}

test_cleanup_and_exit_status() {
    section "cleanup and the exit status"
    # a run: <results> <domain_removed> <removal_attempted>; the fake probe's --remove answers DOMAIN_REMOVED
    run_finish() { # <name> <results...>; env DR (domain_removed), RA (removal_attempted), PROBE (1: a probe is running)
        local name="$1"; shift
        runcase "fin-$name" <<EOF
$SAFE
i=0; for r in $*; do i=\$((i + 1)); step_names+=(\$i); step_results+=("\$r - made up"); done
current_step=\$i; domain_removed=${DR:-1}; removal_attempted=${RA:-1}; removal=$([ "${DR:-1}" = 1 ] && echo removed || echo failed)
if [ "${PROBE:-0}" = 1 ]; then start_probe >/dev/null; echo "\$probe_pid" > "\$CASE_DIR/pid"; fi
finish
EOF
    }
    local seventeen; seventeen="$(for i in $(seq 1 17); do printf 'PASS '; done)"
    DR=1 RA=1 run_finish allpass "$seventeen"
    assert_eq "17 passes, domain removed: exit 0" "0" "$RC"
    DR=0 RA=1 run_finish leftdomain "$seventeen"
    assert_eq "17 passes but the domain is not confirmed gone: exit 1" "1" "$RC"
    assert_no_line "... never PASS with a domain left" "Live Gate L2: PASS"
    assert_line "... and says so" "CLEANUP FAILED: domain fpprobe-fake is not confirmed gone"
    DR=1 RA=1 run_finish mixed "PASS FAIL PASS FAIL $(for i in $(seq 5 17); do printf 'PASS '; done)"
    assert_eq "two failed steps: exit 2" "2" "$RC"
    assert_line "... FAIL (2)" "Live Gate L2: FAIL (2)"
    DR=0 RA=1 run_finish mixedleft "PASS FAIL PASS FAIL $(for i in $(seq 5 17); do printf 'PASS '; done)"
    assert_eq "two failed steps and the domain left: exit 3" "3" "$RC"
    DR=1 RA=1 run_finish notfailures "PASS INFO OBSERVE SKIP $(for i in $(seq 5 17); do printf 'PASS '; done)"
    assert_eq "INFO, OBSERVE and SKIP are no failures: exit 0" "0" "$RC"
    DR=1 RA=1 run_finish interrupted "PASS PASS PASS"
    assert_eq "interrupted after step 3 with the domain removed: exit 1" "1" "$RC"
    assert_line "... says where" "(interrupted after step 3)"
    # the cleanup removes the domain itself when step 17 never ran, and stops a probe that still runs
    DR=0 RA=0 PROBE=1 run_finish cleanup "PASS PASS PASS"
    assert_eq "interrupted with the probe running: the cleanup's --remove confirms the domain, exit 1 (the interruption only)" "1" "$RC"
    assert_line "... the domain was removed by the cleanup" "domain fpprobe-fake: removed"
    assert_no_line "... no leftover domain reported" "CLEANUP FAILED"
    local pid; pid="$(cat "$work/c-fin-cleanup/pid" 2>/dev/null)"
    if [ -n "$pid" ] && ! kill -0 "$pid" 2>/dev/null; then pass; else fail "the probe the cleanup found running is stopped" "pid=$pid"; fi
    DR=0 RA=1 run_finish alreadytried "PASS PASS PASS"
    assert_line "the removal already tried in step 17 is not repeated by the cleanup" "removal already tried in step 17"
    unset -f run_finish
}

test_structure
test_guard
test_helpers
test_skip_and_finish
test_step2
test_step4
test_step7
test_step10
test_step5
test_step6
test_step9
test_step11_to_13
test_exists_check
test_cleanup_and_exit_status

section "nothing left behind"
assert_eq "no process of this test is left" "" "$(pgrep -f "$work" | grep -vx "$$" | tr '\n' ' ')"

printf '\n%d passed, %d failed\n' "$passed" "$failed"
[ "$failed" -le 100 ] || failed=100
exit "$failed"
