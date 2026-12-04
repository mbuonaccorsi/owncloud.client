#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 ownCloud GmbH
#
# The logic of test/fileprovider/live_gate_l1.sh, without an app, a probe or a File Provider: the
# gate's own functions and step blocks are cut out of the script, after the definitions of the gates'
# library live_gate_lib.sh next to it (so a change of the gate is what is tested, not a copy of it), and
# run against a fake probe, a shell script that prints made-up events and quits, ignores quit or ignores
# SIGTERM as told.
#
# What it covers (the reviewer's per-step harness covered steps 6, 9 and 12 against made-up logs):
#   - step 1: READY, the READY timeout diagnostics, the probe exiting early, no ROOT_PATH, an
#     "ERROR adding the domain", DOMAIN_USER_DISABLED (and the skipped steps), a missing
#     DOMAIN_USER_ENABLED, a missing root directory
#   - step 8 (Q9): writes reach the server (the domain is writable since W4-A); a refused write, a write
#     the server never gets, a failed write call, a retry loop (repeated changes of one item, or more than 3
#     write calls of one item while idle) and a changed server file fail it; a folder's metadata-only
#     modifies after each child change (the live run's calls) are no loop
#   - step 9 (Q8) without the file's id: no claim, a failed check
#   - step 10 (Q7): OBSERVE only when no way to evict was available; a probe that answered with an error fails
#   - quit_probe: quit, SIGTERM, SIGKILL, an already exited probe, a failing exit status
#   - remove_domain: the retries, DOMAIN_NOT_FOUND with and without an addDomain still pending, a
#     removal that exits non-zero or times out, a hung --remove
#   - finish: the exit status is the failure count (failed steps, an interrupted run, an unconfirmed
#     removal), PASS never with a domain left behind, the cleanup after Ctrl-C/SIGTERM
#   - prompts only when stdin and stdout are terminals (a pty from script(1)), --no-prompt
#   - the guard's running-probe check (a stub pgrep)
#
# The gate itself is never run here, and nothing starts an app, the real probe or the File Provider.
# The dry-run guard (synthetic ad hoc signed bundles) is in admin/osx/test_dev_packaging.sh.
#
# Usage: test_live_gate_l1_logic.sh [path of live_gate_l1.sh]      (about a minute)
# Env:   OC_TEST_KEEP=1  keep the scratch directory
# Exit status: the number of failed checks (at most 100).
set -uo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
gate="${1:-$here/live_gate_l1.sh}"
[ -f "$gate" ] || { echo "no gate script at $gate" >&2; exit 100; }
# the library the gate sources, next to it
lib="$(cd "$(dirname "$gate")" && pwd -P)/live_gate_lib.sh"
[ -f "$lib" ] || { echo "no gate library at $lib" >&2; exit 100; }
work="$(mktemp -d "${TMPDIR:-/tmp}/oc-l1-logic.XXXXXX")"
work="$(cd "$work" && pwd -P)"

passed=0; failed=0
RC=0; OUT=""

cleanup() {
    # nothing may outlive the test: fake probes, their sleeps, a hung --remove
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
# cutting the gate apart
# ---------------------------------------------------------------------------------------------

# fn <name>: the function definition (one-liner or up to the closing brace on its own line), in the library or
# the gate (both, when the gate redefines it: the gate's comes last and wins)
fn() {
    awk -v n="$1" '
        !on && index($0, n "() {") == 1 { print; if ($0 ~ /\}[[:space:]]*$/ && $0 !~ /\{[[:space:]]*(#.*)?$/) { next } on = 1; next }
        on { print; if ($0 == "}") on = 0 }' "$lib" "$gate"
}
# rng <start regex> <end regex> [incl]: from the first line matching start to the first line after it matching end
# (not printed, unless incl)
rng() {
    S="$1" E="$2" I="${3:-}" awk '
        !on && $0 ~ ENVIRON["S"] { on = 1; print; next }
        on { if ($0 ~ ENVIRON["E"]) { if (ENVIRON["I"] != "") print; exit } print }' "$gate"
}
# step_block <n>: the step's code, from its begin to the banner of the next
step_block() {
    case "$1" in
        1)  rng '^begin 1 ' '^if \[ "\$user_disabled" = 1 \]; then$'
            rng '^if \[ "\$user_disabled" = 1 \]; then$' '^else$'
            echo 'fi' ;;
        *)  rng "^begin $1 " '^# -{20,}' ;;
    esac
}

# the gate's definitions, without its arguments, guard and report setup: the library (definitions and the run's state
# only), then the gate's constants and its own functions
build_prelude() {
    {
        echo 'set -uo pipefail'
        grep -qxF 'finished=0' "$lib" || { echo 'the library has no finished=0: this test needs updating' >&2; exit 100; }
        cat "$lib"
        rng '^GATE=' '^LOOP_THRESHOLD=' incl
        for f in say attach begin result note answer ask now_ms sha1_of field run_timed wait_line lines_of since count_since start_probe close_control \
            cmd_reply scan_space server_info wait_server wait_ls cat_check quit_probe pending_adds remove_domain removal_report check running spaces_inside_root finish \
            skip_rest answers_report finish_extra; do
            if [ -z "$(fn "$f")" ]; then echo "neither the gate nor its library has a function $f(): this test needs updating" >&2; exit 100; fi
        done
        fn finish_extra
    } > "$work/prelude.sh"
    # the gate's own timeouts take minutes: scaled down for the fake probe. A timeout of n seconds is a deadline at
    # SECONDS + n, and SECONDS counts whole seconds: the wait is between n-1 and n seconds, so n must be 2 or more
    # for anything the fake probe is to do in time
    cat >> "$work/prelude.sh" <<'EOF'
T_ROOT_PATH=3; T_USER_ENABLED=2; T_READY=3; T_CONNECT=2; T_CMD=2; T_EXIT=2; T_REMOVE=3; REMOVE_RETRY_WAITS="1 1"; T_LOG=5; T_PROMPT=1
sleep() { command sleep "$(awk -v s="${1:-0}" 'BEGIN { printf "%.3f", s / 10 }')"; }
log() { :; }   # finish's log show
EOF
}

# the fake probe: events from $FAKE_EVENTS, then FAKE_RUN: coop (quit ends it), ignore-quit (SIGTERM ends it),
# ignore-term (only SIGKILL does), exit-now (status FAKE_EXIT); --remove answers from FAKE_REMOVE_SEQ, one line a try
make_fake_app() {
    local app="$work/fakeapp"
    mkdir -p "$app/Contents/MacOS"
    cat > "$app/Contents/MacOS/owncloud-fpprobe" <<'EOF'
#!/usr/bin/env bash
if [ "${1:-}" = "--fake-server" ] && [ "${2:-}" = "--remove" ]; then
    f="$FAKE_DIR/remove-count"; n="$(cat "$f" 2>/dev/null || echo 0)"; n=$((n + 1)); echo "$n" > "$f"
    outcome="$(sed -n "${n}p" "$FAKE_REMOVE_SEQ")"; [ -n "$outcome" ] || outcome="$(tail -n 1 "$FAKE_REMOVE_SEQ")"
    case "$outcome" in
        removed) echo DOMAIN_REMOVED; exit 0 ;;
        notfound) echo DOMAIN_NOT_FOUND; exit 0 ;;
        error) echo "ERROR removing the domain: boom"; exit 1 ;;
        timeout) echo "ERROR removing the domain timed out"; exit 3 ;;
        removed-but-fails) echo DOMAIN_REMOVED; exit 1 ;;
        hang) exec sleep 100 ;;
    esac
    exit 9
fi
echo "run $*" >> "$FAKE_DIR/runs"
if [ -n "${FAKE_EVENTS:-}" ]; then cat "$FAKE_EVENTS"; fi
case "${FAKE_RUN:-coop}" in
    exit-now) exit "${FAKE_EXIT:-0}" ;;
    coop)
        while IFS= read -r l; do
            if [ "$l" = quit ]; then echo BYE; echo "DISCONNECT_DOMAIN temporary=1 reason=Fake is not running"; echo DISCONNECTED; exit "${FAKE_QUIT_EXIT:-0}"; fi
        done
        exit 0 ;;
    ignore-quit) trap 'exit 0' TERM; while :; do read -r -t 0.1 l; command sleep 0.05; done ;;
    ignore-term) trap '' TERM; while :; do command sleep 0.05; done ;;
esac
EOF
    chmod +x "$app/Contents/MacOS/owncloud-fpprobe"
}

# runcase <name>: the body on stdin runs after the gate's definitions; RC and OUT (stdout and stderr)
runcase() {
    local d="$work/c-$1"
    mkdir -p "$d"
    {
        echo "CASE_DIR='$d'; export FAKE_DIR='$d'"
        echo "out=\"\$CASE_DIR/out\"; mkdir -p \"\$out\"; report=\"\$out/report.txt\"; : > \"\$report\"; state_dir=\"\$out/state\"; start_ts=now"
        echo "app='$work/fakeapp'; probe=\"\$app/Contents/MacOS/owncloud-fpprobe\"; bundle_id=com.example.l1logic; team=''; group=g; interactive=0; no_prompt=0"
        cat "$work/prelude.sh"
        cat
    } > "$d/case.sh"
    OUT="$(cd "$d" && perl -e 'alarm 120; exec @ARGV' bash "$d/case.sh" 2>&1)"; RC=$?
}
# a line of the output beginning with the given text
has_line() { printf '%s\n' "$OUT" | grep -qF -- "$1"; }
assert_line() { if has_line "$2"; then pass; else fail "$1" "no line with '$2' in: $OUT"; fi; }
assert_no_line() { if has_line "$2"; then fail "$1" "unexpected '$2' in: $OUT"; else pass; fi; }

build_prelude
make_fake_app
for needed in '^begin 1 ' '^begin 8 ' '^begin 9 ' '^begin 10 ' '^trap finish EXIT' '^\. "\$here/live_gate_lib\.sh"$'; do
    grep -qE "$needed" "$gate" || { echo "the gate has no line matching '$needed': this test needs updating" >&2; exit 100; }
done
bash -n "$work/prelude.sh" || { echo "the cut-out prelude doesn't parse" >&2; exit 100; }

# ---------------------------------------------------------------------------------------------
# step 1
# ---------------------------------------------------------------------------------------------

# step1 <name> <events> <FAKE_RUN> [extra shell before the block]: the events are written with $root known
step1() {
    local name="$1" events="$2" run="$3" extra="${4:-}"
    runcase "s1-$name" <<EOF
root="\$CASE_DIR/root"; mkdir -p "\$root/Alpha" "\$root/Beta"
cat > "\$CASE_DIR/events" <<EVENTS
$events
EVENTS
export FAKE_RUN=$run FAKE_EVENTS="\$CASE_DIR/events"
$extra
root=""
$(step_block 1)
echo "READY_FLAG=\$ready USER_DISABLED=\$user_disabled"
echo "RESULTS: \${step_results[*]}"
echo "STEPS: \${step_names[*]}"
quit_probe >/dev/null 2>&1
EOF
}
EV_OK='ROOT_PATH=$root/
DOMAIN_USER_ENABLED
ATTACHED space=alpha id=fpprobe-alpha path=$root/Alpha/
ATTACHED space=beta id=fpprobe-beta path=$root/Beta/
SPACE_STARTED space=alpha root=fpA
SPACE_STARTED space=beta root=fpB
READY'

test_step1() {
    section "step 1: start"
    step1 ready "$EV_OK" coop
    assert_line "ready: PASS" "-- Step 1: PASS - both Spaces attached and started"
    assert_line "ready: the flag is set" "READY_FLAG=1 USER_DISABLED=0"
    assert_line "ready: the Space paths are noted" "Alpha: "
    assert_no_line "ready: nothing is skipped" "SKIP"
    assert_eq "ready: no step beyond 1 ran" "STEPS: 1" "$(printf '%s\n' "$OUT" | grep '^STEPS:')"

    # the attach completes before the first listing: ATTACHED alone is not READY
    step1 timeout "$(printf '%s\n' "$EV_OK" | grep -v '^READY$' | grep -v 'SPACE_STARTED space=beta')
SPACE_START_FAILED space=beta error=ServerUnreachable message=Connection refused" coop
    assert_line "READY timeout: FAIL, never PASS" "-- Step 1: FAIL - not READY within 3s"
    assert_no_line "READY timeout: no PASS" "-- Step 1: PASS"
    assert_line "READY timeout: the diagnostics name the failed Space start" "SPACE_START_FAILED space=beta error=ServerUnreachable message=Connection refused"
    assert_contains "READY timeout: the diagnostics list the Space starts" "$OUT" "Space starts: ATTACHED space=alpha"
    assert_contains "READY timeout: the last line is the probe's last" "$OUT" "SPACE_START_FAILED space=beta"
    assert_no_line "READY timeout: the probe was still running" "(the probe exited)"
    assert_line "READY timeout: READY_FLAG stays 0" "READY_FLAG=0 USER_DISABLED=0"
    assert_contains "READY timeout: steps 2-13 are skipped with the reason" "$OUT" "-- Step 13: SKIP - the probe is not ready"
    assert_contains "READY timeout: step 2 is skipped too" "$OUT" "-- Step 2: SKIP - the probe is not ready"

    step1 exited "ROOT_PATH=\$root/
DOMAIN_USER_ENABLED
ATTACHED space=alpha id=fpprobe-alpha path=\$root/Alpha/" exit-now
    assert_line "the probe exits before READY: FAIL" "-- Step 1: FAIL - not READY within 3s"
    assert_contains "the probe exits before READY: says so" "$OUT" "(the probe exited)"

    step1 noroot "DOMAIN_ADDED" coop
    assert_line "no ROOT_PATH: FAIL" "-- Step 1: FAIL - no ROOT_PATH within 3s"
    assert_line "no ROOT_PATH: steps are skipped" "-- Step 2: SKIP - the probe is not ready"

    step1 adderror "ERROR adding the domain: boom" coop
    assert_contains "ERROR adding the domain: FAIL saying so, with the probe's text" "$OUT" "-- Step 1: FAIL - the domain could not be added after"
    assert_contains "ERROR adding the domain: the probe's text" "$OUT" ": ERROR adding the domain: boom"
    assert_no_line "ERROR adding the domain: not reported as a ROOT_PATH timeout" "-- Step 1: FAIL - no ROOT_PATH within 3s: ERROR adding the domain: boom"

    step1 disabled 'ROOT_PATH=$root/
DOMAIN_USER_DISABLED' coop
    assert_contains "switched off: FAIL at once" "$OUT" "-- Step 1: FAIL - the provider is switched off in System Settings"
    assert_line "switched off: user_disabled is set" "READY_FLAG=0 USER_DISABLED=1"
    assert_contains "switched off: how to switch it on" "$OUT" "System Settings > General > Login Items & Extensions > File Providers"
    assert_contains "switched off: step 13 is skipped with the reason" "$OUT" "-- Step 13: SKIP - the provider is switched off"
    assert_no_line "switched off: not 'probe is not ready'" "the probe is not ready"
    assert_eq "switched off: 13 results (1 + 12 skipped)" "STEPS: 1 2 3 4 5 6 7 8 9 10 11 12 13" "$(printf '%s\n' "$OUT" | grep '^STEPS:')"

    step1 nouserline 'ROOT_PATH=$root/
ATTACHED space=alpha id=fpprobe-alpha path=$root/Alpha/
ATTACHED space=beta id=fpprobe-beta path=$root/Beta/
READY' coop
    assert_contains "no DOMAIN_USER_* line: a note" "$OUT" "the probe reported neither DOMAIN_USER_ENABLED nor DOMAIN_USER_DISABLED within 2s"
    assert_line "no DOMAIN_USER_* line: the step goes on and passes" "-- Step 1: PASS"

    step1 noroot-dir 'ROOT_PATH=/nonexistent/l1/root/
DOMAIN_USER_ENABLED
ATTACHED space=alpha id=fpprobe-alpha path=/nonexistent/l1/root/Alpha/
ATTACHED space=beta id=fpprobe-beta path=/nonexistent/l1/root/Beta/
READY' coop
    assert_line "READY but no root dir: FAIL" "-- Step 1: FAIL - READY, but the root or a Space path is missing"

    step1 attacherror 'ROOT_PATH=$root/
DOMAIN_USER_ENABLED
ERROR attaching space=alpha: no store' coop
    assert_contains "ERROR attaching: FAIL with the line" "$OUT" "-- Step 1: FAIL - not READY within 3s: ERROR attaching space=alpha: no store"

    # step 8 writes and deletes under the Space paths: a probe reporting one outside the domain root must stop the gate
    local where
    for where in 'outside:$CASE_DIR/elsewhere/Alpha' 'sibling:$root-other/Alpha' 'dotdot:$root/../elsewhere/Alpha' 'empty:'; do
        step1 "alpha-${where%%:*}" "ROOT_PATH=\$root/
DOMAIN_USER_ENABLED
ATTACHED space=alpha id=fpprobe-alpha path=${where#*:}/
ATTACHED space=beta id=fpprobe-beta path=\$root/Beta/
READY" coop 'mkdir -p "$CASE_DIR/elsewhere/Alpha" "$CASE_DIR/root-other/Alpha"'
        assert_line "Alpha reported ${where%%:*} the domain root: FAIL" "-- Step 1: FAIL - READY, but the root or a Space path is missing or not inside the root"
        assert_line "... not ready" "READY_FLAG=0 USER_DISABLED=0"
        assert_contains "... steps 2-13 are skipped, so nothing is written there" "$OUT" "-- Step 8: SKIP - the probe is not ready"
    done
    step1 beta-outside "ROOT_PATH=\$root/
DOMAIN_USER_ENABLED
ATTACHED space=alpha id=fpprobe-alpha path=\$root/Alpha/
ATTACHED space=beta id=fpprobe-beta path=\$CASE_DIR/elsewhere/Beta/
READY" coop 'mkdir -p "$CASE_DIR/elsewhere/Beta"'
    assert_line "Beta outside the domain root: FAIL" "-- Step 1: FAIL - READY, but the root or a Space path is missing or not inside the root"
}

# ---------------------------------------------------------------------------------------------
# step 8 (Q9): writes reach the server
# ---------------------------------------------------------------------------------------------

# step8 <name> <paths the server never gets> <events of the settle window> [<report.txt's SHA1 after>] [shell before the block]
# [<events of the idle window>]: the local writes run for real in a scratch Alpha; info and the two sleeps are made up
step8() {
    runcase "s8-$1" <<EOF
alpha="\$CASE_DIR/alpha"; mkdir -p "\$alpha/docs"; echo data > "\$alpha/docs/report.txt"
probe_out="\$out/probe-1.out"; : > "\$probe_out"
LOOP_THRESHOLD=3; T_WRITE=5; T_SETTLE=7; T_SYNC=2; T_LS=5
n_info=0
server_info() { n_info=\$((n_info + 1)); local sha=abc; [ "\$n_info" = 1 ] || sha='${4:-abc}'; LINE="INFO space=alpha path=docs/report.txt type=file size=4096 sha1=\$sha id=R etag=e"; return 0; }
wait_server() { WAITED_MS=1; case " $2 " in *" \$3 "*) return 1 ;; esac; return 0; }
n_settle=0
sleep() {
    if [ "\${1:-}" != 7 ]; then command sleep "\${1:-0}"; return 0; fi
    n_settle=\$((n_settle + 1))
    if [ "\$n_settle" = 1 ]; then printf '%s\n' $3 >> "\$probe_out"; else printf '%s\n' ${6:-} >> "\$probe_out"; fi
    return 0
}
${5:-}
step_ok=1
$(step_block 8)
echo "STEP_OK=\$step_ok"
printf 'ANSWER: %s\n' "\${answers[@]}"
EOF
}

test_step8() {
    section "step 8 (Q9): writes reach the server"
    local clean="'CREATE parent=fpD name=l1-local.txt fields=1 error=None' 'CREATE parent=fpD name=l1-dir fields=1 error=None' 'MODIFY id=fpL fields=6 error=None' 'DELETE id=fpL error=None' 'DELETE id=fpDIR error=None'"
    step8 clean "" "$clean"
    assert_line "every write on the server, nothing failed or retried: PASS" "-- Step 8: PASS"
    assert_line "... the create" "ok   docs/l1-local.txt is on the server after 1ms"
    assert_line "... the move" "ok   moved: docs/l1-dir/l1-moved.txt is on the server after 1ms"
    assert_line "... the delete" "ok   deleted: docs/l1-dir is gone from the server after 1ms"
    assert_line "... nothing left locally" "ok   after 7s: report.txt still there, no l1-local.txt or l1-dir"
    assert_contains "... Q9 says writable" "$OUT" "ANSWER: Q9|writable (W4-A): touch, mkdir, mv and rm reached the server"
    assert_contains "... and counts the calls" "$OUT" "5 write calls"
    assert_no_line "... never 'refused' (the read-only domain of Wave 3 is gone)" "is refused"

    step8 notuploaded "docs/l1-local.txt" "$clean"
    assert_line "a file the server never gets: FAIL" "-- Step 8: FAIL"
    assert_line "... naming it" "FAIL docs/l1-local.txt is on the server after 1ms"
    assert_contains "... Q9 says so" "$OUT" "ANSWER: Q9|writes NOT clean: see step 8"
    step8 notdeleted "docs/l1-dir" "$clean"
    assert_line "a folder the server keeps: FAIL" "FAIL deleted: docs/l1-dir is gone from the server after 1ms"

    step8 refused "" "" "" 'touch() { echo "touch: Operation not permitted" >&2; return 1; }'
    assert_line "a refused write (the read-only domain): FAIL" "-- Step 8: FAIL"
    assert_line "... naming the command and its error" "FAIL touch docs/l1-local.txt (exit 1: touch: Operation not permitted)"

    step8 failedcall "" "'CREATE parent=fpD name=l1-local.txt fields=1 error=CannotSynchronize' 'DELETE id=fpDIR error=None'"
    assert_line "a failed write call: FAIL" "-- Step 8: FAIL"
    assert_contains "... naming it" "$OUT" "FAIL no write call failed (failed: CREATE parent=fpD name=l1-local.txt fields=1 error=CannotSynchronize;)"
    step8 excluded "" "'CREATE parent=fpD name=.DS_Store fields=1 error=ExcludedFromSync' $clean"
    assert_line "ExcludedFromSync (a .DS_Store staying local) is no failed write: PASS" "-- Step 8: PASS"

    step8 loop "" "'MODIFY id=fpL fields=1 error=None' 'MODIFY id=fpL fields=1 error=None' 'MODIFY id=fpL fields=1 error=None' 'MODIFY id=fpL fields=1 error=None'"
    assert_line "four calls for one item: a retry loop, FAIL" "FAIL no retry loop (at most 3 calls per item that create, change or delete it; metadata-only modifies not counted)"

    # the write calls of the live run on macOS 27.2.1: fileproviderd sends the folder's new date (fields=80,
    # ContentModificationDate) once per child change, four times for docs; no loop
    local live="'MODIFY id=fp1f448fcb403b2bba fields=80 error=None' 'CREATE parent=fp1f448fcb403b2bba name=l1-local.txt fields=5c7 error=None'"
    live="$live 'MODIFY id=fp1f448fcb403b2bba fields=80 error=None' 'CREATE parent=fp1f448fcb403b2bba name=l1-dir fields=5c6 error=None'"
    live="$live 'MODIFY id=fp1f448fcb403b2bba fields=80 error=None' 'MODIFY id=c06c248d fields=80 error=None' 'MODIFY id=e12bc6d7 fields=6 error=None'"
    live="$live 'MODIFY id=fp1f448fcb403b2bba fields=80 error=None' 'DELETE id=c06c248d error=None'"
    step8 live "" "$live"
    assert_line "the live run's calls (four fields=80 modifies of docs): PASS" "-- Step 8: PASS"
    assert_line "... no retry loop" "ok   no retry loop (at most 3 calls per item that create, change or delete it; metadata-only modifies not counted)"
    assert_line "... nothing while idle" "ok   no retry loop while idle (at most 3 write calls per item in 7s: 0)"
    assert_contains "... the metadata-only modifies are counted apart" "$OUT" "9 write calls (5 metadata-only)"

    local meta6="" i
    for i in 1 2 3 4 5 6; do meta6="$meta6 'MODIFY id=fpD fields=88 error=None'"; done
    step8 metasettle "" "$clean $meta6"
    assert_line "six metadata-only modifies of the folder right after the writes, none idle: PASS" "-- Step 8: PASS"

    step8 metaidle "" "$clean" "" "" "'MODIFY id=fpD fields=80 error=None' 'MODIFY id=fpD fields=80 error=None' 'MODIFY id=fpD fields=80 error=None' 'MODIFY id=fpD fields=80 error=None'"
    assert_line "four metadata-only modifies of one folder while idle: a loop, FAIL" "FAIL no retry loop while idle (at most 3 write calls per item in 7s: 4)"
    assert_line "... the step fails" "-- Step 8: FAIL"
    step8 metaidle3 "" "$clean" "" "" "'MODIFY id=fpD fields=80 error=None' 'MODIFY id=fpD fields=80 error=None' 'MODIFY id=fpD fields=80 error=None'"
    assert_line "three while idle: at the threshold, PASS" "-- Step 8: PASS"

    local content5=""
    for i in 1 2 3 4 5; do content5="$content5 'MODIFY id=fpL fields=81 error=None'"; done
    step8 contentidle "" "$clean" "" "" "$content5"
    assert_line "the same content modify five times while idle: FAIL" "-- Step 8: FAIL"
    assert_line "... a retry loop" "FAIL no retry loop (at most 3 calls per item that create, change or delete it; metadata-only modifies not counted)"
    assert_line "... while idle" "FAIL no retry loop while idle (at most 3 write calls per item in 7s: 5)"

    local failing5=""
    for i in 1 2 3 4 5; do failing5="$failing5 'CREATE parent=fpD name=l1-local.txt fields=5c7 error=CannotSynchronize'"; done
    step8 failingcreates "" "$failing5"
    assert_line "five failing creates of one file: FAIL" "-- Step 8: FAIL"
    assert_contains "... as failed calls" "$OUT" "FAIL no write call failed (failed: CREATE parent=fpD name=l1-local.txt fields=5c7 error=CannotSynchronize;"
    assert_line "... and a retry loop" "FAIL no retry loop (at most 3 calls per item that create, change or delete it; metadata-only modifies not counted)"

    step8 serverchanged "" "$clean" other
    assert_line "the server's report.txt changed: FAIL" "FAIL the server's docs/report.txt is unchanged (SHA1)"
}

# ---------------------------------------------------------------------------------------------
# step 9 (Q8) without the file's id
# ---------------------------------------------------------------------------------------------

# step9 <name> <INFO reply> <phase 2 events>: the step's block with a made-up server_info; the settle sleeps (7 s) are
# where the system "does" things: events of phase 1 (after the writes) and 2 (the idle window) are appended there
step9() {
    local name="$1" info="$2" phase1="${3:-}" phase2="${4:-}"
    runcase "s9-$name" <<EOF
alpha="\$CASE_DIR/alpha"; docs="\$alpha/docs"; mkdir -p "\$docs"; echo data > "\$docs/report.txt"
probe_out="\$out/probe-1.out"; : > "\$probe_out"
LOOP_THRESHOLD=3; T_WRITE=5; T_SETTLE=7; T_CAT=5
server_info() { LINE='$info'; [ "\${LINE#INFO }" != "\$LINE" ]; }
cat_check() { RC=0; return 0; }
phase=0
sleep() {
    if [ "\${1:-}" = 7 ]; then
        phase=\$((phase + 1))
        case \$phase in 1) printf '%s\n' '$phase1' >> "\$probe_out" ;; 2) printf '%s\n' '$phase2' >> "\$probe_out" ;; esac
    else
        command sleep "\${1:-0}"
    fi
    return 0
}
step_ok=1
$(step_block 9)
echo "STEP_OK=\$step_ok"
printf 'ANSWER: %s\n' "\${answers[@]}"
echo "RESULTS: \${step_results[*]}"
EOF
}

test_step9() {
    section "step 9 (Q8): the file's id"
    step9 noid 'ERROR command info: no alpha/docs/report.txt'
    assert_contains "no id: the check fails, with the reason" "$OUT" "FAIL retry loop: unknown, the probe gave no id for docs/report.txt (ERROR command info: no alpha/docs/report.txt)"
    assert_line "no id: the step FAILs" "-- Step 9: FAIL"
    assert_contains "no id: Q8 makes no loop claim" "$OUT" "retry loop: unknown (no id for report.txt)"
    assert_not_contains "no id: Q8 doesn't say 'no retry loop'" "$(printf '%s\n' "$OUT" | grep '^ANSWER: Q8')" "no retry loop"
    assert_line "no id: the step is not ok" "STEP_OK=0"

    local id='INFO space=alpha path=docs/report.txt type=file size=4096 sha1=abc id=fpREPORT etag=e'
    step9 quiet "$id" 'ITEM id=fpREPORT error=None ms=1
ITEM id=fpREPORT error=None ms=1
ITEM id=fpREPORT error=None ms=1
ITEM id=fpREPORT error=None ms=1
ITEM id=fpREPORT error=None ms=1' ''
    assert_line "id, many ITEM calls right after the writes, none idle: INFO, no loop" "-- Step 9: INFO - xattr kept: "
    assert_contains "id: the answer counts them apart" "$OUT" "item(for:) of the file: 5 after the writes, 0 while idle (no retry loop)"

    step9 loop "$id" '' 'ITEM id=fpREPORT error=None ms=1
ITEM id=fpREPORT error=None ms=1
ITEM id=fpREPORT error=None ms=1
ITEM id=fpREPORT error=None ms=1'
    assert_line "id, 4 ITEM calls while idle: FAIL" "-- Step 9: FAIL"
    assert_contains "id, a loop: the answer says RETRY LOOP" "$OUT" "RETRY LOOP"

    step9 other "$id" '' 'ITEM id=fpOTHER error=None ms=1
ITEM id=fpOTHER error=None ms=1
ITEM id=fpOTHER error=None ms=1
ITEM id=fpOTHER error=None ms=1
ITEM id=fpREPORT2 error=None ms=1'
    assert_line "ITEM calls of other files (and of an id with the same prefix) don't count" "-- Step 9: INFO - xattr kept: "
}

# ---------------------------------------------------------------------------------------------
# step 10 (Q7): which way evicted, and when not evicting is no finding
# ---------------------------------------------------------------------------------------------

# step10 <name> <probe reply to evict> <fileproviderctl exit> <evicts: 1|0>: the step's block with made-up replies;
# ls -lO reports the file dataless once something evicted it (the probe when evicts is 1, fileproviderctl when it exits 0)
step10() {
    runcase "s10-$1" <<EOF
alpha="\$CASE_DIR/alpha"; target="\$alpha/docs/report.txt"; mkdir -p "\$alpha/docs"; echo data > "\$target"
probe_out="\$out/probe-1.out"; : > "\$probe_out"; report_sha=abc
mkdir -p "\$CASE_DIR/bin"
printf '#!/bin/sh\n[ %s = 0 ] && touch "%s/evicted"\nexit %s\n' "$3" "\$CASE_DIR" "$3" > "\$CASE_DIR/bin/fileproviderctl"
chmod +x "\$CASE_DIR/bin/fileproviderctl"; PATH="\$CASE_DIR/bin:\$PATH"
cmd_reply() { LINE='$2'; case "\$LINE" in "EVICT "*) [ "$4" = 1 ] && touch "\$CASE_DIR/evicted" ;; esac; [ -n "\$LINE" ]; }
ls() { if [ -e "\$CASE_DIR/evicted" ]; then echo "-rw-r--r-- 1 u s dataless 4096 report.txt"; else echo "-rw-r--r-- 1 u s - 4096 report.txt"; fi; }
cat_check() { ${5:-echo "FETCH id=R" >> "\$probe_out"; RC=0; return 0}; }
${6:-}
step_ok=1
$(step_block 10)
printf 'ANSWER: %s\n' "\${answers[@]}"
EOF
}

test_step10() {
    section "step 10 (Q7): the eviction"
    step10 probe-error 'EVICT space=alpha path=docs/report.txt id=R error=CannotSynchronize message=boom' 64 0
    assert_line "the probe answered with an error, not evicted, not interactive: FAIL, never OBSERVE" "-- Step 10: FAIL - not evicted"
    assert_no_line "... no OBSERVE" "-- Step 10: OBSERVE"
    step10 no-way 'ERROR command evict: unknown command (add, edit)' 64 0
    assert_line "an older probe and fileproviderctl without evict: OBSERVE" "-- Step 10: OBSERVE - fileproviderctl evict could not evict and nobody was asked to"
    step10 fpctl-evicts 'ERROR command evict: unknown command (add, edit)' 0 0
    assert_line "an older probe, fileproviderctl evicts: PASS" "-- Step 10: PASS"
    assert_contains "... by fileproviderctl" "$OUT" "evicted by fileproviderctl evict"
    step10 probe-evicts 'EVICT space=alpha path=docs/report.txt id=R error=None message=' 64 1
    assert_line "the probe evicts: PASS" "-- Step 10: PASS"
    assert_contains "... by the probe" "$OUT" "evicted by the probe's evict (NSFileProviderManager), re-fetched"

    # W4-D test additions: the other branches of evict_way
    step10 probe-says-none 'EVICT space=alpha path=docs/report.txt id=R error=None message=' 64 0
    assert_line "the probe says None but the file stays downloaded: FAIL, never OBSERVE (the probe was the way)" "-- Step 10: FAIL - not evicted"
    assert_contains "... the answer names the probe and its exit" "$OUT" "NOT evicted (the probe's evict (NSFileProviderManager): exit 0"
    step10 probe-evicts-cat-fails 'EVICT space=alpha path=docs/report.txt id=R error=None message=' 64 1 'echo "FETCH id=R" >> "$probe_out"; RC=1; return 1'
    assert_line "evicted, but cat fails afterwards: FAIL" "-- Step 10: FAIL"
    assert_contains "... the answer says the re-fetch failed" "$OUT" "evicted by the probe's evict (NSFileProviderManager), but the re-fetch FAILED"
    step10 probe-evicts-no-fetch 'EVICT space=alpha path=docs/report.txt id=R error=None message=' 64 1 'RC=0; return 0'
    assert_line "evicted, cat works from nowhere (no new FETCH event): FAIL" "-- Step 10: FAIL"
    step10 probe-silent '' 64 0
    assert_line "no reply from the probe at all and fileproviderctl without evict: OBSERVE (no way was available)" "-- Step 10: OBSERVE"
    # asked, and nobody removes the download: a bounded FAIL, never OBSERVE
    step10 asked 'ERROR command evict: unknown command (add, edit)' 64 0 '' 'interactive=1; read() { return 1; }'
    assert_line "interactive, nothing evicted by any way and not by hand: FAIL" "-- Step 10: FAIL - not evicted"
    assert_contains "... the user was told what to do" "$OUT" "In Finder, right-click"
    assert_contains "... the answer says Finder did not either" "$OUT" "and not by Finder Remove Download either"
    assert_no_line "... no OBSERVE" "-- Step 10: OBSERVE"
}

# ---------------------------------------------------------------------------------------------
# quit_probe
# ---------------------------------------------------------------------------------------------

# quit_case <name> <FAKE_RUN> [FAKE_QUIT_EXIT]: starts the fake probe, quits it; QUIT_RC and whether the process is gone
quit_case() {
    runcase "q-$1" <<EOF
export FAKE_RUN=$2 FAKE_QUIT_EXIT=${3:-0}
start_probe > /dev/null
p=\$probe_pid
command sleep 0.4
quit_probe; echo "QUIT_RC=\$?"
command sleep 0.2
if kill -0 "\$p" 2>/dev/null; then echo "ALIVE=1"; else echo "ALIVE=0"; fi
echo "PID_CLEARED=\${probe_pid:-yes}"
EOF
}

test_quit_probe() {
    section "quit_probe"
    quit_case coop coop
    assert_line "quit ends it: status 0" "QUIT_RC=0"
    assert_contains "quit ends it: the note" "$OUT" "exited with status 0 after quit"
    assert_line "quit ends it: gone" "ALIVE=0"
    assert_line "quit ends it: the pid is forgotten" "PID_CLEARED=yes"

    quit_case badstatus coop 3
    assert_line "exit status 3 after quit: failure" "QUIT_RC=1"
    assert_contains "exit status 3 after quit: the note" "$OUT" "exited with status 3 after quit"

    quit_case ignorequit ignore-quit
    assert_line "ignoring quit: SIGTERM ends it, still a failure" "QUIT_RC=1"
    assert_contains "ignoring quit: the note" "$OUT" "ignored quit for 2s, exited with 0 after SIGTERM"
    assert_line "ignoring quit: gone" "ALIVE=0"

    quit_case ignoreterm ignore-term
    assert_line "ignoring SIGTERM: SIGKILL, a failure" "QUIT_RC=1"
    assert_contains "ignoring SIGTERM: the note" "$OUT" "ignored quit and SIGTERM: killed"
    assert_line "ignoring SIGTERM: really gone" "ALIVE=0"
    assert_no_line "ignoring SIGTERM: not reported as stuck" "WARNING: processes that ignored SIGKILL"

    quit_case exited exit-now 5
    assert_line "already exited: a failure" "QUIT_RC=1"
    assert_contains "already exited: the note with its status" "$OUT" "had already exited with status 0"

    runcase q-nopid <<'EOF'
probe_pid=""
quit_probe; echo "QUIT_RC=$?"
EOF
    assert_line "no probe: nothing to do" "QUIT_RC=0"
}

# ---------------------------------------------------------------------------------------------
# remove_domain
# ---------------------------------------------------------------------------------------------

# remove_case <name> <sequence of outcomes> <addDomain reported: 1|0> [T_REMOVE]
remove_case() {
    runcase "r-$1" <<EOF
T_REMOVE=${4:-3}
printf '%s\n' $2 > "\$FAKE_DIR/seq"; export FAKE_REMOVE_SEQ="\$FAKE_DIR/seq"
$([ "$3" = 1 ] && echo 'echo DOMAIN_ADDED > "$out/probe-1.out"' || echo ': > "$out/probe-1.out"')
remove_domain remove; echo "REMOVE_RC=\$? removal=\$removal domain_removed=\$domain_removed attempted=\$removal_attempted tries=\$(cat "\$FAKE_DIR/remove-count")"
EOF
}

test_remove_domain() {
    section "remove_domain"
    remove_case removed "removed" 1
    assert_line "removed at once" "REMOVE_RC=0 removal=removed domain_removed=1 attempted=1 tries=1"

    remove_case retry "notfound removed" 1
    assert_line "DOMAIN_NOT_FOUND, then DOMAIN_REMOVED on the retry: removed" "REMOVE_RC=0 removal=removed domain_removed=1 attempted=1 tries=2"
    assert_contains "the wait before the retry is stated" "$OUT" "waiting 1s before trying --remove again"

    remove_case errorsthenok "error timeout removed" 1
    assert_line "errors, a timeout, then removed" "REMOVE_RC=0 removal=removed domain_removed=1 attempted=1 tries=3"

    # unlike L0 (status 0 only for DOMAIN_REMOVED): a confirmed-absent domain is gone, step 14 passes
    remove_case absent "notfound" 1
    assert_line "never found, every addDomain reported: absent, confirmed (status 0)" "REMOVE_RC=0 removal=absent domain_removed=1 attempted=1 tries=3"
    assert_contains "absent: says why" "$OUT" "every addDomain had reported, so none is pending"

    remove_case pending "notfound" 0
    assert_line "never found, an addDomain never reported: uncertain, NOT confirmed" "REMOVE_RC=1 removal=uncertain domain_removed=0 attempted=1 tries=3"
    assert_contains "uncertain: names the pending probe" "$OUT" "the addDomain of probe-1 never reported"

    remove_case failed "error" 1
    assert_line "--remove fails every time: failed" "REMOVE_RC=1 removal=failed domain_removed=0 attempted=1 tries=3"

    remove_case exitcode "removed-but-fails" 1
    assert_line "DOMAIN_REMOVED with a non-zero exit is no confirmation" "REMOVE_RC=1 removal=failed domain_removed=0 attempted=1 tries=3"

    remove_case timeout "timeout" 1
    assert_line "the probe's own removal timeout (exit 3): failed" "REMOVE_RC=1 removal=failed domain_removed=0 attempted=1 tries=3"

    remove_case hang "hang" 1 1
    assert_line "a hung --remove is killed at T_REMOVE and counted as failed" "REMOVE_RC=1 removal=failed domain_removed=0 attempted=1 tries=3"
    assert_contains "a hung --remove: exit 124 in the note" "$OUT" "--remove try 1 failed (exit 124)"
}

# ---------------------------------------------------------------------------------------------
# finish: exit status, summary, cleanup
# ---------------------------------------------------------------------------------------------

# finish_case <name> <step results, space separated "PASS|FAIL|..." for steps 1..n> <removal state> [extra]
# removal state: removed | absent | failed | uncertain | none (no --remove ran yet)
finish_case() {
    local name="$1" results="$2" removal="$3" extra="${4:-}" setup=""
    case "$removal" in
        removed) setup='removal=removed; domain_removed=1; removal_attempted=1' ;;
        absent) setup='removal=absent; domain_removed=1; removal_attempted=1' ;;
        failed) setup='removal=failed; domain_removed=0; removal_attempted=1' ;;
        uncertain) setup='removal=uncertain; domain_removed=0; removal_attempted=1' ;;
        none) setup='removal=""; domain_removed=0; removal_attempted=0' ;;
    esac
    runcase "f-$name" <<EOF
export FAKE_REMOVE_SEQ="\$FAKE_DIR/seq"; echo removed > "\$FAKE_DIR/seq"
i=0; for r in $results; do i=\$((i + 1)); step_names+=(\$i); step_results+=("\$r - made up"); done
current_step=\$i
$setup
$extra
finish
EOF
}
all14() { local n="$1" i out=""; shift; for i in $(seq 1 "$n"); do out="$out PASS"; done; echo "$out"; }

test_finish() {
    section "finish: exit status and summary"
    local ok14; ok14="$(all14 14)"
    finish_case allpass "$ok14" removed
    assert_eq "14 passes and the domain removed: exit 0" "0" "$RC"
    assert_line "PASS" "Live Gate L1: PASS"
    assert_line "the status line" "Exit status: 0"

    finish_case absent "$ok14" absent
    assert_eq "removal absent (confirmed): exit 0" "0" "$RC"
    assert_line "the domain line says so" "Domain fpprobe-fake: absent"

    finish_case info "PASS PASS INFO OBSERVE PASS PASS PASS PASS INFO PASS PASS PASS PASS PASS" removed
    assert_eq "INFO and OBSERVE count as passed" "0" "$RC"

    finish_case failedstep "PASS FAIL PASS PASS PASS PASS PASS PASS PASS PASS PASS PASS PASS PASS" removed
    assert_eq "one failed step: exit 1" "1" "$RC"
    assert_line "FAIL (1)" "Live Gate L1: FAIL (1)"

    finish_case threefailed "FAIL PASS FAIL PASS PASS PASS PASS PASS PASS PASS PASS PASS FAIL PASS" removed
    assert_eq "three failed steps: exit 3" "3" "$RC"

    finish_case leftbehind "$ok14" failed
    assert_eq "every step passed, the removal failed: exit 1, never 0" "1" "$RC"
    assert_no_line "no PASS with a domain left behind" "Live Gate L1: PASS"
    assert_line "FAIL (1) with a domain left behind" "Live Gate L1: FAIL (1)"
    assert_contains "CLEANUP FAILED with what to do" "$OUT" "CLEANUP FAILED: domain fpprobe-fake is not confirmed gone (failed)"
    assert_contains "the manual removal command" "$OUT" "--fake-server --remove   (until it prints DOMAIN_REMOVED or DOMAIN_NOT_FOUND)"

    finish_case uncertain "$ok14" uncertain
    assert_eq "removal uncertain: exit 1" "1" "$RC"
    assert_no_line "removal uncertain: no PASS" "Live Gate L1: PASS"

    finish_case both "FAIL PASS PASS PASS PASS PASS PASS PASS PASS PASS PASS PASS PASS PASS" failed
    assert_eq "a failed step and a removal that failed: exit 2" "2" "$RC"

    finish_case interrupted "PASS PASS PASS PASS PASS PASS PASS" removed
    assert_eq "interrupted after step 7, removed: exit 1" "1" "$RC"
    assert_contains "interrupted: says where" "$OUT" "(interrupted after step 7)"
    assert_no_line "interrupted: no PASS" "Live Gate L1: PASS"

    finish_case interruptedleft "PASS FAIL PASS" failed
    assert_eq "interrupted + a failed step + removal failed: exit 3" "3" "$RC"

    section "finish: the cleanup runs the removal when no step did"
    finish_case cleanupremoves "PASS PASS PASS" none 'export FAKE_RUN=coop; start_probe >/dev/null; command sleep 0.3'
    assert_eq "interrupted, probe running, removal not yet tried: quit, --remove, exit 1 (the interruption only)" "1" "$RC"
    assert_contains "the probe is quit first" "$OUT" "exited with status 0 after quit"
    assert_contains "--remove ran in the cleanup" "$OUT" "--remove try 1: DOMAIN_REMOVED"
    assert_contains "the removal is reported" "$OUT" "domain fpprobe-fake: removed"
    assert_no_line "no 'already tried' note" "removal already tried in step 14"

    finish_case cleanupfails "PASS PASS PASS" none 'echo error > "$FAKE_DIR/seq"; export FAKE_RUN=coop; start_probe >/dev/null; command sleep 0.3'
    assert_eq "cleanup removal fails too: exit 2" "2" "$RC"
    assert_contains "cleanup removal fails: says so" "$OUT" "CLEANUP FAILED"

    finish_case alreadytried "$ok14" removed
    assert_contains "step 14 already removed it: no second --remove" "$OUT" "removal already tried in step 14"

    finish_case stuck "$ok14" removed 'stuck=" 999999"'
    assert_contains "a process that ignored SIGKILL is reported" "$OUT" "WARNING: processes that ignored SIGKILL (blocked on the File Provider): 999999"

    section "signals: the trap runs the cleanup"
    for sig in TERM INT; do
        local d="$work/c-sig-$sig"
        mkdir -p "$d"
        {
            echo "CASE_DIR='$d'; export FAKE_DIR='$d'"
            echo "out=\"\$CASE_DIR/out\"; mkdir -p \"\$out\"; report=\"\$out/report.txt\"; : > \"\$report\"; state_dir=\"\$out/state\"; start_ts=now"
            echo "app='$work/fakeapp'; probe=\"\$app/Contents/MacOS/owncloud-fpprobe\"; bundle_id=com.example.l1logic; team=''; group=g; interactive=0; no_prompt=0"
            cat "$work/prelude.sh"
            grep -E "^trap (finish EXIT|'say)" "$gate"
            cat <<'EOF'
export FAKE_REMOVE_SEQ="$FAKE_DIR/seq"; echo removed > "$FAKE_DIR/seq"; export FAKE_RUN=coop
begin 1 "waiting"
start_probe
step_names+=(1); step_results+=("PASS - x")
echo "WAITING"
while :; do sleep 1; done
EOF
        } > "$d/case.sh"
        # in the background SIGINT is ignored: the wrapper makes it a normal one again
        ( cd "$d" && exec perl -e '$SIG{INT} = "DEFAULT"; alarm 60; exec @ARGV' bash "$d/case.sh" > "$d/stdout" 2>&1 ) &
        local pid=$!
        local i=0
        while ! grep -q '^WAITING$' "$d/stdout" 2>/dev/null && [ $i -lt 100 ]; do command sleep 0.1; i=$((i + 1)); done
        kill "-$sig" "$pid" 2>/dev/null
        # a gate that doesn't handle the signal must fail this test, not hang it
        local waited=0
        while kill -0 "$pid" 2>/dev/null && [ $waited -lt 150 ]; do command sleep 0.1; waited=$((waited + 1)); done
        kill -KILL "$pid" 2>/dev/null
        wait "$pid" 2>/dev/null; RC=$?
        OUT="$(cat "$d/stdout")"
        assert_line "SIG$sig: the run says it was interrupted" "Interrupted"
        assert_line "SIG$sig: the cleanup ran" "== Cleanup"
        assert_line "SIG$sig: the domain was removed" "domain fpprobe-fake: removed"
        assert_line "SIG$sig: summary says interrupted" "(interrupted after step 1)"
        assert_eq "SIG$sig: exit status 1 (the interruption)" "1" "$RC"
        assert_eq "SIG$sig: the probe is gone" "" "$(pgrep -f "$d" | head -3 | tr '\n' ' ')"
    done
}

# ---------------------------------------------------------------------------------------------
# prompts
# ---------------------------------------------------------------------------------------------

test_prompts() {
    section "prompts only on a terminal"
    local decide; decide="$(rng '^interactive=0$' '^$')"
    case "$decide" in *"-t 0"*"-t 1"*) pass ;; *) fail "the gate decides on stdin and stdout both being terminals" "$decide" ;; esac

    local script="$work/decide.sh"
    printf 'no_prompt=${1:-0}\n%s\necho "interactive=$interactive"\n' "$decide" > "$script"
    run_with() { OUT="$("$@" 2>&1)"; RC=$?; }
    # neither a terminal
    run_with bash "$script" 0 < /dev/null
    assert_line "stdin and stdout not terminals: no prompts" "interactive=0"
    # both terminals: script(1) gives the command a pty for stdin, stdout and stderr
    OUT="$(script -q /dev/null bash "$script" 0 < /dev/null 2>&1 | tr -d '\r')"
    local on_pty; on_pty="$(printf '%s\n' "$OUT" | grep -o 'interactive=[01]' | head -1)"
    if [ "$on_pty" = "interactive=1" ]; then
        pass
        OUT="$(script -q /dev/null bash "$script" 1 < /dev/null 2>&1 | tr -d '\r')"
        assert_line "both terminals but --no-prompt: no prompts" "interactive=0"
        # stdout a pipe, stdin a terminal
        OUT="$(script -q /dev/null bash -c "bash '$script' 0 | cat" < /dev/null 2>&1 | tr -d '\r')"
        assert_line "stdin a terminal, stdout a pipe: no prompts" "interactive=0"
        # stdin a pipe, stdout a terminal
        OUT="$(script -q /dev/null bash -c "echo x | bash '$script' 0" < /dev/null 2>&1 | tr -d '\r')"
        assert_line "stdout a terminal, stdin a pipe: no prompts" "interactive=0"
    else
        fail "script(1) did not give the gate's test a pty on stdin and stdout" "$OUT"
    fi

    # ask: not interactive -> OBSERVE, and it never reads
    runcase ask-observe <<'EOF'
interactive=0
ask Q9 "does Finder show a badge?" < /dev/null
printf 'ANSWER: %s\n' "${answers[@]}"
EOF
    assert_line "not interactive: the question is recorded as OBSERVE" "ANSWER: Q9|OBSERVE (not asked, not interactive): does Finder show a badge?"
    assert_no_line "not interactive: no prompt is printed" ">>> your answer"

    # ask on a terminal: an answer, and no answer within T_PROMPT
    local d="$work/c-ask-tty"; mkdir -p "$d"
    {
        echo "CASE_DIR='$d'; out=\"\$CASE_DIR/out\"; mkdir -p \"\$out\"; report=\"\$out/report.txt\"; : > \"\$report\""
        cat "$work/prelude.sh"
        cat <<'EOF'
interactive=1; T_PROMPT=1
ask Q9 "does Finder show a badge?"
printf 'ANSWER: %s\n' "${answers[@]}"
EOF
    } > "$d/case.sh"
    OUT="$(script -q /dev/null perl -e 'alarm 30; exec @ARGV' bash "$d/case.sh" < /dev/null 2>&1 | tr -d '\r')"
    assert_contains "interactive, nobody answers: the prompt was shown" "$OUT" ">>> does Finder show a badge?"
    assert_contains "interactive, nobody answers: recorded after T_PROMPT" "$OUT" "ANSWER: Q9|OBSERVE (no answer within 1s): does Finder show a badge?"
    # the answers file of this ask is the report
    assert_contains "interactive: the question is in the report" "$(cat "$d/out/report.txt")" ">>> does Finder show a badge?"
}

# ---------------------------------------------------------------------------------------------
# the guard's running-probe check
# ---------------------------------------------------------------------------------------------

test_running_probe_guard() {
    section "guard: a probe that is already running"
    local line; line="$(grep -E 'pgrep -f "/Contents/MacOS/\$PROBE_NAME".*die ' "$gate" | head -1)"
    if [ -z "$line" ]; then fail "the gate has no running-probe check (pgrep ... && die ...)"; return; fi
    runcase guard-running <<EOF
PROBE_NAME=owncloud-fpprobe
pgrep() { return 0; }
$line
echo "NOT REFUSED"
EOF
    assert_eq "a running probe is refused with exit 100" "100" "$RC"
    assert_contains "the message tells how to find it" "$OUT" "is already running (pgrep -fl owncloud-fpprobe); stop it first"
    assert_no_line "nothing went on" "NOT REFUSED"
    runcase guard-none <<EOF
PROBE_NAME=owncloud-fpprobe
pgrep() { return 1; }
$line
echo "NOT REFUSED"
EOF
    assert_line "no probe running: not refused" "NOT REFUSED"
    # the check comes before the dry-run exit: --dry-run reports a running probe too
    local dry_exit running_check
    dry_exit="$(grep -n '^if \[ "\$dry_run" = 1 \]; then' "$gate" | head -1 | cut -d: -f1)"
    running_check="$(grep -nE 'pgrep -f "/Contents/MacOS/\$PROBE_NAME"' "$gate" | head -1 | cut -d: -f1)"
    assert_eq "the running-probe check (line $running_check) comes before the --dry-run exit (line $dry_exit)" "before" \
        "$([ -n "$running_check" ] && [ -n "$dry_exit" ] && [ "$running_check" -lt "$dry_exit" ] && echo before || echo after)"
}

test_step1
test_step8
test_step9
test_step10
test_quit_probe
test_remove_domain
test_finish
test_prompts
test_running_probe_guard

section "nothing left behind"
assert_eq "no process of this test is left" "" "$(pgrep -f "$work" | grep -vx "$$" | tr '\n' ' ')"

printf '\n%d passed, %d failed\n' "$passed" "$failed"
[ "$failed" -le 100 ] || failed=100
exit "$failed"
