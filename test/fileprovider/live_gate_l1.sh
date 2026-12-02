#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 ownCloud GmbH
#
# Live Gate L1 of the macOS File Provider work: the real DomainController and SpaceBackend behind a
# real domain, served by owncloud-fpprobe --fake-server (test/fileprovider/probe, fakeserverprobe.h)
# from an installed, branded, signed development build. Answers the ten L1 questions of
# plans/macos-file-provider-execution.md ("What L1 must answer"); each step names its question.
#
# Usage: live_gate_l1.sh [--dry-run] [--no-prompt] [--out <dir>] <app bundle>
#   <app bundle>  the installed dev build, e.g. /Applications/owncloud-dev.app: built with
#                 BUILD_FILE_PROVIDER=ON and BUILD_TESTING, signed by the mac_sign_dev target after
#                 the last build, installed by admin/osx/install_dev.sh
#   --dry-run     check the arguments and the guard below, then stop: runs nothing, writes nothing
#   --no-prompt   never ask: the manual observations are recorded as OBSERVE (the default when
#                 stdin or stdout is not a terminal)
#   --out <dir>   where the report goes (default: a new live_gate_l1.<time> dir in $TMPDIR)
#
# Guard: as live_gate_l0.sh (refuses the stock bundle id com.owncloud.desktopclient, a bundle not
# under /Applications, a bundle without the probe or the extension, a signature that doesn't
# verify, a probe not signed as the app, a probe that is already running), plus a probe without
# --fake-server.
#
# The fake server: two Spaces, Alpha and Beta (folders of the domain root); Alpha has a folder
# "big" with 5,000 files and a folder "clash" with two pairs of names that clash by case and by
# Unicode normalisation; every item is read-only. The gate changes it through the probe's control
# channel (a FIFO on its stdin: add, edit, rename, move, delete, scan, offline, online, info,
# withheld, stall, evict, quit) and reads the probe's events on its stdout.
#
# Steps (each PASS/FAIL/SKIP, INFO for a measured answer, OBSERVE for a manual observation that was
# not asked; every wait has a timeout):
#    1  start the probe, wait for ROOT_PATH, DOMAIN_USER_ENABLED and READY (both Spaces attached);
#       DOMAIN_USER_DISABLED fails at once with how to switch the provider on, and steps 2-13 are skipped
#    2  (Q1, Q4) ls the domain root: Alpha and Beta; CONNECTED and HELLO ok=1 with isRestricted = true
#    3  (Q1) ls Alpha/big: 5,000 entries; wall time, pages, per-page times, the probe's main-thread
#       stall (longest gap between 20 ms heartbeats), and a second, cached ls
#    4  (Q1) cat three files, compared with the fake server's SHA1 (the download validates it too)
#    5  (Q2) remote add, edit, rename, move, delete, each followed by scan: visible in the domain, with
#       the latency; the order of currentSyncAnchor and working-set calls with the moving anchor
#    6  (Q3) enumerateChanges of a folder container answered SyncAnchorExpired: never asked, one
#       re-enumeration, or a loop (30 s idle watch)
#    7  (Q10) ls Alpha/clash: one name of each clashing pair, two withheld, no error
#    8  (Q9) touch, rm, mkdir, append, mv in the read-only domain: all refused, nothing changed or
#       retried after 15 s; Finder's pending state is a manual observation
#    9  (Q8) an xattr and a Finder tag on a downloaded file: kept? a retry loop (item lookups of the file)?
#   10  (Q7) evict a downloaded file (the probe's evict command, else fileproviderctl evict, else by
#       hand in Finder), then cat: fetched again
#   11  offline Alpha: an unlisted folder fails fast; online: it lists (reconnect, error resolved)
#   12  (Q5) quit the probe: the disconnect reason, listed and downloaded content without the
#       probe, relaunch on the same state: reconnects, and converges without action on the restarted
#       (seeded) server: Alpha/l1-offline (step 11) gone, Alpha/docs/notes.txt back to 300 bytes (step 5)
#   13  (Q6) registration without manual steps (the probe's log), the provider's name in System
#       Settings (manual)
#   14  remove the domain (owncloud-fpprobe --fake-server --remove): the CloudStorage dir is gone
# Whatever fails, the probe is stopped and the domain removed at the end (also on Ctrl-C), as in L0.
# The report ends with the answers to Q1-Q10, then the File Provider and TCC logs as in L0.
#
# Duration: a passing run takes about 10 minutes plus the time to answer the prompts. Every wait
# running into its timeout adds up to about an hour.
#
# The script runs only the probe, ls/cat/stat/touch/rm/mkdir/mv/xattr/plutil/xxd and, for a probe
# without an evict command, fileproviderctl evict: it never starts the app and never runs pluginkit or lsregister itself (the probe's host
# registers the extension the way the app does). Run it from a normal Terminal session: it needs
# ~/Library/CloudStorage, the File Provider daemon and the unified log. A permission dialog may
# appear at the first access (step 2 waits up to 180 s for it): click Allow.
#
# Exit status:
#   0       every step passed (INFO and OBSERVE count as passed) and the domain is removed
#   1..99   the number of failures: failed steps, plus 1 for an interrupted run, plus 1 when
#           the cleanup could not confirm the domain is gone
#   100     usage or guard error (nothing was run)
#
# Env: OC_L1_DRY_RUN_APPS_DIR  stands in for /Applications, with --dry-run only
set -uo pipefail

PB=/usr/libexec/PlistBuddy
PROBE_NAME=owncloud-fpprobe
STOCK_ID=com.owncloud.desktopclient
DOMAIN_ID=fpprobe-fake
WS=NSFileProviderWorkingSetContainerItemIdentifier
ROOT_CONTAINER=NSFileProviderRootContainerItemIdentifier
BIG_ENTRIES=5000   # FakeServerProbe::bigFolderEntries

# timeouts, seconds
T_ROOT_PATH=60     # step 1: the first addDomain may take a while
T_USER_ENABLED=10  # step 1: DOMAIN_USER_ENABLED/DISABLED, after ROOT_PATH
T_READY=120        # step 1 and 12: both Spaces attached and started
T_FIRST_LS=180     # step 2: the first access may wait for a TCC dialog
T_SLOW_FIRST_LS=10
T_LS=60
T_BIG_LS=300       # step 3: 5,000 entries
T_CAT=60
T_CMD=10           # the probe's reply to a command
T_SCAN=60          # a scan pass of the fake server
T_VISIBLE=60       # a remote change to show in the domain after its scan
T_ANCHOR_WATCH=30  # step 6: idle watch for SyncAnchorExpired loops
T_WRITE=30         # step 8: one refused write
T_SETTLE=15        # steps 8, 9: retries after a refused write or an xattr
T_EVICT=60
T_EXIT=10          # the probe to exit after quit / SIGTERM
T_CONNECT=15
T_REMOVE=90        # one --remove (the probe's own watchdog is 60 s)
REMOVE_RETRY_WAITS="10 20"
T_GONE=30
T_LOG=180
T_PROMPT=600       # an answer to a prompt

LOOP_THRESHOLD=3   # more calls than this for one item in a settle window: a retry loop

die() { echo "live_gate_l1.sh: $*" >&2; exit 100; }

# ---------------------------------------------------------------------------------------------
# arguments and guard
# ---------------------------------------------------------------------------------------------

dry_run=0; no_prompt=0; out=""; app=""
usage_line="usage: live_gate_l1.sh [--dry-run] [--no-prompt] [--out <dir>] <app bundle>"
while [ $# -gt 0 ]; do
    case "$1" in
        --dry-run) dry_run=1 ;;
        --no-prompt) no_prompt=1 ;;
        --out) [ $# -ge 2 ] || die "--out needs a directory"; out="$2"; shift ;;
        -h|--help) sed -n '2,/^set -uo/p' "$0" | sed 's/^# \{0,1\}//' | sed '$d'; exit 0 ;;
        -*) die "unknown option $1" ;;
        *) [ -z "$app" ] || die "$usage_line"; app="${1%/}" ;;
    esac
    shift
done
[ -n "$app" ] || die "$usage_line"

apps_dir=/Applications
if [ -n "${OC_L1_DRY_RUN_APPS_DIR:-}" ]; then
    [ "$dry_run" = 1 ] || die "OC_L1_DRY_RUN_APPS_DIR is honoured with --dry-run only"
    apps_dir="${OC_L1_DRY_RUN_APPS_DIR%/}"
fi

[ -f "$app/Contents/Info.plist" ] || die "not an app bundle: $app"
bundle_id="$("$PB" -c 'Print :CFBundleIdentifier' "$app/Contents/Info.plist" 2>/dev/null)" || die "$app has no CFBundleIdentifier"
[ "$bundle_id" != "$STOCK_ID" ] || die "$app has the stock bundle id $STOCK_ID: it would share File Provider domains with an installed ownCloud client; use a branded dev build (admin/osx/setup_dev_branding.sh)"
app="$(cd "$app" && pwd -P)"
apps_real="$(cd "$apps_dir" 2>/dev/null && pwd -P)" || die "no such directory: $apps_dir"
case "$app" in
    "$apps_real"/*) ;;
    *) die "$app is not under $apps_dir: the File Provider refuses translocated apps; install it with admin/osx/install_dev.sh" ;;
esac
probe="$app/Contents/MacOS/$PROBE_NAME"
appex="$app/Contents/PlugIns/FileProviderExt.appex"
[ -x "$probe" ] || die "no probe at $probe: build with BUILD_TESTING=ON and BUILD_FILE_PROVIDER=ON, then mac_sign_dev, then install"
# the probe is not run here: its usage text is in the binary
grep -aq -- '--fake-server' "$probe" || die "the probe at $probe has no --fake-server mode: build and install a newer one"
[ -d "$appex" ] || die "no File Provider extension at $appex: build with BUILD_FILE_PROVIDER=ON"
codesign --verify --strict --deep "$app" >/dev/null 2>&1 || die "$app is not validly signed: build the mac_sign_dev target after the last build, then install again"
probe_identifier="$(codesign -dv "$probe" 2>&1 | sed -n 's/^Identifier=//p')"
[ "$probe_identifier" = "$bundle_id" ] || die "the probe is signed as '$probe_identifier', not as the app ($bundle_id): sign with the mac_sign_dev target"
group="$("$PB" -c 'Print :NSExtension:NSExtensionFileProviderDocumentGroup' "$appex/Contents/Info.plist" 2>/dev/null)" || die "the extension has no NSExtensionFileProviderDocumentGroup"
probe_entitlements="$(codesign -d --entitlements :- "$probe" 2>/dev/null)"
# a here-string, not a pipe: PlistBuddy reads an empty pipe when it is faster than codesign
probe_group="$("$PB" -c 'Print :com.apple.security.application-groups:0' /dev/stdin <<< "$probe_entitlements" 2>/dev/null)"
[ "$probe_group" = "$group" ] || die "the probe's app group entitlement is '$probe_group', the extension's document group '$group': sign with the mac_sign_dev target"
team="$(codesign -dv "$app" 2>&1 | sed -n 's/^TeamIdentifier=//p')"
[ "$team" != "not set" ] || team=""

# before the dry-run exit, so that a dry run reports it too
pgrep -f "/Contents/MacOS/$PROBE_NAME" >/dev/null 2>&1 && die "an $PROBE_NAME is already running (pgrep -fl $PROBE_NAME); stop it first"

interactive=0
if [ "$no_prompt" = 0 ] && [ -t 0 ] && [ -t 1 ]; then interactive=1; fi

if [ "$dry_run" = 1 ]; then
    echo "DRY RUN: guard passed for $app"
    echo "  bundle id $bundle_id, team '${team:-none: ad hoc, informational only}', app group $group"
    echo "  would run steps 1-14 with $probe --fake-server (domain $DOMAIN_ID), $([ "$interactive" = 1 ] && echo "asking for the manual observations" || echo "recording the manual observations as OBSERVE")"
    echo "  and write the report to ${out:-a new live_gate_l1.<time> dir in ${TMPDIR:-/tmp}}"
    exit 0
fi


# ---------------------------------------------------------------------------------------------
# report
# ---------------------------------------------------------------------------------------------

if [ -z "$out" ]; then
    out="$(mktemp -d "${TMPDIR:-/tmp}/live_gate_l1.$(date +%Y%m%d-%H%M%S).XXXXXX")" || die "cannot create a report directory"
else
    mkdir -p "$out" || die "cannot create $out"
fi
out="$(cd "$out" && pwd -P)"
report="$out/report.txt"
state_dir="$out/state"
: > "$report"
start_ts="$(date '+%Y-%m-%d %H:%M:%S')"

say() { printf '%s\n' "$*" | tee -a "$report"; }
attach() { { printf '\n---- %s (%s)\n' "$1" "$(basename "$2")"; if [ -s "$2" ]; then cat "$2"; else echo "(empty)"; fi; } >> "$report"; }

step_names=(); step_results=()
current_step=0
last_step=14
begin() { current_step="$1"; say ""; say "== Step $1: $2"; }
result() { # PASS|FAIL|SKIP|INFO|OBSERVE <detail>
    step_names+=("$current_step"); step_results+=("$1${2:+ - $2}")
    say "-- Step $current_step: $1${2:+ - $2}"
}
note() { say "   $*"; }

# answers to the L1 questions, for the summary: answer <Qn> <text>
answers=()
answer() { answers+=("$1|$2"); note "$1: $2"; }

# ask <Q> <question>: the user's answer when run interactively, else an OBSERVE line
ask() {
    local q="$1" question="$2" reply=""
    if [ "$interactive" = 1 ]; then
        say ""
        say ">>> $question"
        printf '>>> your answer (Enter when done): '
        if read -r -t "$T_PROMPT" reply < /dev/tty; then
            echo "$reply" >> "$report"
            answer "$q" "observed: $question -> ${reply:-(no answer)}"
        else
            echo >> "$report"
            answer "$q" "OBSERVE (no answer within ${T_PROMPT}s): $question"
        fi
    else
        answer "$q" "OBSERVE (not asked, not interactive): $question"
    fi
}

say "Live Gate L1 - $(date '+%Y-%m-%d %H:%M:%S %Z')"
say "app        $app"
say "bundle id  $bundle_id"
say "team       ${team:-none (ad hoc: informational only)}"
say "app group  $group"
say "probe      $probe --fake-server --state-dir $state_dir"
say "macOS      $(sw_vers -productVersion) ($(sw_vers -buildVersion))"
say "prompts    $([ "$interactive" = 1 ] && echo yes || echo "no (manual observations are OBSERVE)")"
say "report     $report"
if pgrep -f "$app/Contents/MacOS/" >/dev/null 2>&1; then
    note "NOTE: a process of $app is running: $(pgrep -fl "$app/Contents/MacOS/" | tr '\n' ';')"
fi

# ---------------------------------------------------------------------------------------------
# helpers
# ---------------------------------------------------------------------------------------------

RC=0; LINE=""; CMD_MARK=0
probe_pid=""; probe_out=""; probe_err=""; probe_run=0; probe_started=0; control_open=0
user_disabled=0
stuck=""
domain_removed=0; root=""; alpha=""; beta=""
removal=""; removal_attempted=0

now_ms() {
    if [ -n "${EPOCHREALTIME:-}" ]; then
        local t="${EPOCHREALTIME/[.,]/}"
        echo $((t / 1000))
    else
        perl -MTime::HiRes=time -e 'printf("%d\n", time * 1000)' 2>/dev/null || echo $(($(date +%s) * 1000))
    fi
}

sha1_of() { # <file>: the hex SHA1, empty when unreadable
    if command -v shasum >/dev/null 2>&1; then
        shasum -a 1 "$1" 2>/dev/null | cut -d' ' -f1
    else
        openssl sha1 -r "$1" 2>/dev/null | cut -d' ' -f1
    fi
}

# field <line> <name>: the value of name=<value> in an event line (values without spaces)
field() { printf '%s\n' "$1" | tr ' ' '\n' | sed -n "s/^$2=//p" | head -1; }

# run_timed <seconds> <label> <command...>: RC (124 when timed out); stdout+stderr in $out/<label>.txt
run_timed() {
    local secs="$1" label="$2" pid deadline
    shift 2
    "$@" > "$out/$label.txt" 2>&1 &
    pid=$!
    deadline=$((SECONDS + secs))
    while kill -0 "$pid" 2>/dev/null; do
        if [ "$SECONDS" -ge "$deadline" ]; then
            kill -TERM "$pid" 2>/dev/null; sleep 1; kill -KILL "$pid" 2>/dev/null
            local i=0
            while kill -0 "$pid" 2>/dev/null && [ $i -lt 10 ]; do sleep 0.2; i=$((i + 1)); done
            if kill -0 "$pid" 2>/dev/null; then stuck="$stuck $pid"; else wait "$pid" 2>/dev/null; fi
            echo "(timed out after ${secs}s)" >> "$out/$label.txt"
            RC=124; return
        fi
        sleep 0.1
    done
    wait "$pid"; RC=$?
}

# wait_line <file> <extended regex> <seconds> [after line n]: LINE = the first matching line after
# line n; status 1 on timeout or when the probe exits
wait_line() {
    local file="$1" regex="$2" deadline=$((SECONDS + $3)) after="${4:-0}"
    while :; do
        LINE="$(tail -n +"$((after + 1))" "$file" 2>/dev/null | grep -m1 -E "$regex")"
        [ -z "$LINE" ] || return 0
        if [ -n "$probe_pid" ] && ! kill -0 "$probe_pid" 2>/dev/null; then
            LINE="$(tail -n +"$((after + 1))" "$file" 2>/dev/null | grep -m1 -E "$regex")"
            [ -n "$LINE" ] && return 0 || return 1
        fi
        [ "$SECONDS" -lt "$deadline" ] || return 1
        sleep 0.2
    done
}
lines_of() { if [ -f "$1" ]; then wc -l < "$1" | tr -d ' '; else echo 0; fi; }
# since <mark> <regex>: the probe's event lines after line mark matching regex
since() { tail -n +"$(($1 + 1))" "$probe_out" 2>/dev/null | grep -E "$2"; }
count_since() { since "$1" "$2" | grep -c . | tr -d ' '; }

start_probe() {
    probe_run=$((probe_run + 1))
    probe_out="$out/probe-$probe_run.out"; probe_err="$out/probe-$probe_run.err"
    local fifo="$out/control-$probe_run"
    rm -f "$fifo"
    mkfifo "$fifo" || { note "cannot create the control FIFO $fifo"; return 1; }
    : > "$probe_out"
    # the real File Provider, never the unit tests' loopback host; stdin is the control FIFO
    env -u OWNCLOUD_FILEPROVIDER_TEST_ROOT "$probe" --fake-server --state-dir "$state_dir" < "$fifo" > "$probe_out" 2> "$probe_err" &
    probe_pid=$!
    # opens once the probe's side is open; the probe quits at the end of its stdin
    exec 3> "$fifo"
    control_open=1
    probe_started=$SECONDS
    note "started $PROBE_NAME --fake-server (run $probe_run, pid $probe_pid)"
}

close_control() { if [ "$control_open" = 1 ]; then exec 3>&-; control_open=0; fi; }

# cmd_reply <command> <regex> [seconds]: sends a control line; LINE = the reply matching regex
cmd_reply() {
    CMD_MARK="$(lines_of "$probe_out")"
    # in a subshell: a write to the FIFO of a probe that died ends the subshell (SIGPIPE), not the gate
    if [ "$control_open" = 0 ] || ! (printf '%s\n' "$1" >&3) 2>/dev/null; then
        LINE=""; note "could not send '$1': the probe's control channel is closed"; return 1
    fi
    wait_line "$probe_out" "$2" "${3:-$T_CMD}" "$CMD_MARK"
}

# scan_space <space>: scan, then the SCAN_DONE of the pass that saw everything changed before
scan_space() {
    cmd_reply "scan $1" "^(SCAN_REQUESTED space=$1 |ERROR command scan)" || return 1
    local n; n="$(field "$LINE" wait_for)"
    [ -n "$n" ] || return 1
    wait_line "$probe_out" "^SCAN_DONE space=$1 n=$n " "$T_SCAN" "$CMD_MARK" || return 1
    case "$LINE" in *" error=None") return 0 ;; *) return 1 ;; esac
}

# server_info <space> <path>: LINE = the probe's INFO line about the fake server's item
server_info() { cmd_reply "info $1 $2" "^(INFO space=$1 path=$2 |ERROR command info)" && [ "${LINE#INFO }" != "$LINE" ]; }

# wait_ls <dir> <label> <seconds> {+name|-name}...: polls ls until every +name is listed and no
# -name is; WAITED_MS = how long it took
WAITED_MS=0
wait_ls() {
    local dir="$1" label="$2" deadline=$((SECONDS + $3)) t0 spec ok
    shift 3
    t0="$(now_ms)"
    while :; do
        run_timed "$T_LS" "$label" ls -1A "$dir"
        ok=0
        if [ "$RC" = 0 ]; then
            ok=1
            for spec in "$@"; do
                case "$spec" in
                    +*) grep -qxF "${spec#+}" "$out/$label.txt" || ok=0 ;;
                    -*) grep -qxF "${spec#-}" "$out/$label.txt" && ok=0 ;;
                esac
            done
        fi
        WAITED_MS=$(($(now_ms) - t0))
        [ "$ok" = 1 ] && return 0
        [ "$SECONDS" -lt "$deadline" ] || return 1
        sleep 0.5
    done
}

# cat_check <path> <expected sha1> <label>: RC of cat; status 0 when the bytes match
cat_check() {
    run_timed "$T_CAT" "$3" sh -c 'cat "$1" > "$2"' sh "$1" "$out/$3.bytes"
    local rc="$RC" got
    got="$(sha1_of "$out/$3.bytes")"
    RC="$rc"
    [ "$rc" = 0 ] && [ -n "$2" ] && [ "$got" = "$2" ]
}

# quit_probe: the quit command, the end of stdin, then SIGTERM, then SIGKILL; status 0 when it
# exited with 0 on quit within T_EXIT
quit_probe() {
    [ -n "$probe_pid" ] || return 0
    local pid="$probe_pid" deadline=$((SECONDS + T_EXIT)) status
    if ! kill -0 "$pid" 2>/dev/null; then
        probe_pid=""; close_control
        wait "$pid" 2>/dev/null; status=$?
        note "the probe (pid $pid) had already exited with status $status"
        return 1
    fi
    [ "$control_open" = 1 ] && (printf 'quit\n' >&3) 2>/dev/null
    close_control
    while kill -0 "$pid" 2>/dev/null && [ "$SECONDS" -lt "$deadline" ]; do sleep 0.2; done
    probe_pid=""
    if kill -0 "$pid" 2>/dev/null; then
        kill -TERM "$pid" 2>/dev/null
        deadline=$((SECONDS + T_EXIT))
        while kill -0 "$pid" 2>/dev/null && [ "$SECONDS" -lt "$deadline" ]; do sleep 0.2; done
        if kill -0 "$pid" 2>/dev/null; then
            kill -KILL "$pid" 2>/dev/null
            note "the probe (pid $pid) ignored quit and SIGTERM: killed"
            sleep 0.5; kill -0 "$pid" 2>/dev/null && stuck="$stuck $pid" || wait "$pid" 2>/dev/null
            return 1
        fi
        wait "$pid" 2>/dev/null; status=$?
        note "the probe (pid $pid) ignored quit for ${T_EXIT}s, exited with $status after SIGTERM"
        return 1
    fi
    wait "$pid" 2>/dev/null; status=$?
    note "the probe (pid $pid) exited with status $status after quit"
    [ "$status" = 0 ]
}

pending_adds() {
    local f
    for f in "$out"/probe-*.out; do
        [ -f "$f" ] || continue
        grep -qE '^(DOMAIN_ADDED$|ERROR adding the domain)' "$f" || printf '%s ' "$(basename "$f" .out)"
    done
}

# remove_domain <label>: owncloud-fpprobe --fake-server --remove, until DOMAIN_REMOVED, at most 3 tries.
# Sets removal and domain_removed (1 for removed or absent); status 0 when the domain is confirmed
# gone: DOMAIN_REMOVED, or absent (never found, and no addDomain can still be pending). Unlike L0,
# where only DOMAIN_REMOVED counts, an absent domain is a success here, as it is for the cleanup.
remove_domain() {
    local label="$1" try=0 last="" pause pending
    for pause in 0 $REMOVE_RETRY_WAITS; do
        if [ "$pause" -gt 0 ]; then
            note "waiting ${pause}s before trying --remove again (an addDomain may still be in flight)"
            sleep "$pause"
        fi
        try=$((try + 1))
        run_timed "$T_REMOVE" "$label-$try" env -u OWNCLOUD_FILEPROVIDER_TEST_ROOT "$probe" --fake-server --remove
        attach "$PROBE_NAME --fake-server --remove, try $try (exit $RC)" "$out/$label-$try.txt"
        if [ "$RC" = 0 ] && grep -q '^DOMAIN_REMOVED$' "$out/$label-$try.txt"; then
            last=removed; note "--remove try $try: DOMAIN_REMOVED"; break
        elif [ "$RC" = 0 ] && grep -q '^DOMAIN_NOT_FOUND$' "$out/$label-$try.txt"; then
            last=not-found; note "--remove try $try: DOMAIN_NOT_FOUND"
        else
            last=error; note "--remove try $try failed (exit $RC): $(tail -1 "$out/$label-$try.txt" 2>/dev/null)"
        fi
    done
    removal_attempted=1
    case "$last" in
        removed) removal=removed; domain_removed=1; return 0 ;;
        not-found)
            pending="$(pending_adds)"; pending="${pending% }"
            if [ -z "$pending" ]; then
                removal=absent; domain_removed=1
                note "not found in $try tries; every addDomain had reported, so none is pending: the domain is absent"
                return 0
            else
                removal=uncertain
                note "not found in $try tries, but the addDomain of $pending never reported: it may still register the domain"
            fi
            ;;
        *) removal=failed ;;
    esac
    return 1
}

removal_report() {
    case "$removal" in
        removed) note "domain $DOMAIN_ID: removed" ;;
        absent) note "domain $DOMAIN_ID: absent (never found by --remove, no add pending)" ;;
        *)
            note "CLEANUP FAILED: domain $DOMAIN_ID is not confirmed gone (${removal:-no --remove ran})"
            note "  check: ls ~/Library/CloudStorage (an entry for \"Probe Fake\"), or fileproviderctl dump"
            note "  then:  '$probe' --fake-server --remove   (until it prints DOMAIN_REMOVED or DOMAIN_NOT_FOUND)"
            ;;
    esac
}

check() { # <description> <0|1>: one sub-check of a step; sets step_ok=0 on failure
    if [ "$2" = 0 ]; then note "ok   $1"; else note "FAIL $1"; step_ok=0; fi
}

running() { [ -n "$probe_pid" ] && kill -0 "$probe_pid" 2>/dev/null; }

# ---------------------------------------------------------------------------------------------
# finish: always runs, also on failure and Ctrl-C
# ---------------------------------------------------------------------------------------------

finished=0
finish() {
    [ "$finished" = 0 ] || return
    finished=1
    trap - INT TERM EXIT
    say ""
    say "== Cleanup"
    if [ -n "$probe_pid" ]; then quit_probe; fi
    close_control
    if [ "$removal_attempted" = 0 ]; then
        remove_domain cleanup-remove
    else
        note "removal already tried in step 14"
    fi
    removal_report
    if [ -n "$stuck" ]; then
        note "WARNING: processes that ignored SIGKILL (blocked on the File Provider):$stuck"
        note "         $(ps -o pid=,stat=,command= -p "$(echo $stuck | tr ' ' ',')" 2>/dev/null | tr '\n' ';')"
    fi

    say ""
    say "== Logs"
    local predicate='subsystem CONTAINS[c] "fileprovider" OR process == "FileProviderExt" OR process == "fileproviderd" OR process == "'"$PROBE_NAME"'"'
    run_timed "$T_LOG" log-fileprovider log show --info --style compact --start "$start_ts" --predicate "$predicate"
    note "File Provider log since $start_ts: $out/log-fileprovider.txt ($(lines_of "$out/log-fileprovider.txt") lines, log show exit $RC)"
    local tcc='subsystem == "com.apple.TCC" AND (eventMessage CONTAINS[c] "'"$bundle_id"'" OR eventMessage CONTAINS[c] "'"$PROBE_NAME"'" OR eventMessage CONTAINS[c] "fileprovider" OR eventMessage CONTAINS[c] "CloudStorage")'
    run_timed "$T_LOG" log-tcc log show --info --style compact --start "$start_ts" --predicate "$tcc"
    note "TCC log: $out/log-tcc.txt ($(lines_of "$out/log-tcc.txt") lines, log show exit $RC)"
    local prompts; prompts="$(grep -iE 'prompt|AUTHREQ' "$out/log-tcc.txt" 2>/dev/null | head -20)"
    if [ -n "$prompts" ]; then note "TCC prompt lines:"; printf '%s\n' "$prompts" | sed 's/^/     /' | tee -a "$report"; else note "no TCC prompt in the log"; fi
    note "extension errors (FileProviderExt, first 20):"
    grep -E 'FileProviderExt' "$out/log-fileprovider.txt" 2>/dev/null | grep -iE 'error|fail|denied|refus|invalid' | head -20 | sed 's/^/     /' | tee -a "$report"
    note "the disconnect reason in the system's log (first 5):"
    grep -iE 'not running|disconnect' "$out/log-fileprovider.txt" 2>/dev/null | grep -iE 'owncloud|fpprobe|reason' | head -5 | sed 's/^/     /' | tee -a "$report"

    say ""
    say "== Registration, user switch, dial routes and bell (probe stderr)"
    local f
    for f in "$out"/probe-*.err; do
        [ -f "$f" ] || continue
        note "$(basename "$f"):"
        grep -E 'Registering the File Provider extension|pluginkit -a|lsregister -f|No File Provider extension at|registering the app and its extension again|Adding the domain failed|is switched (on|off)|Got a connection to the extension through|Dialling the extension|rang the bell|Connecting to the extension failed|code signature is not checked|Connected to the extension|stalled for' "$f" \
            | sed 's/^/     /' | tee -a "$report"
    done

    for f in "$out"/probe-*.out "$out"/probe-*.err; do [ -f "$f" ] && attach "probe output" "$f"; done

    say ""
    say "== L1 answers"
    local q a
    for q in Q1 Q2 Q3 Q4 Q5 Q6 Q7 Q8 Q9 Q10; do
        local any=0
        for a in "${answers[@]+"${answers[@]}"}"; do
            if [ "${a%%|*}" = "$q" ]; then say "$q: ${a#*|}"; any=1; fi
        done
        [ "$any" = 1 ] || say "$q: (no answer: its step did not run)"
    done

    say ""
    say "== Summary"
    local i failed=0
    for i in "${!step_names[@]}"; do
        say "Step ${step_names[$i]}: ${step_results[$i]}"
        case "${step_results[$i]}" in FAIL*) failed=$((failed + 1)) ;; esac
    done
    if [ "${#step_names[@]}" -lt "$last_step" ]; then
        say "(interrupted after step $current_step)"; failed=$((failed + 1))
    fi
    if [ "$domain_removed" = 0 ]; then say "CLEANUP FAILED: domain $DOMAIN_ID is not confirmed gone (${removal:-no --remove ran}; see Cleanup)"; failed=$((failed + 1)); fi
    say "Domain $DOMAIN_ID: ${removal:-not removed (no --remove ran)}"
    say "Live Gate L1: $([ "$failed" = 0 ] && echo PASS || echo "FAIL ($failed)")"
    say "Exit status: $failed (0 pass; 1..99 failures; 100 is reserved for usage/guard errors)"
    say "Report: $report"
    exit "$failed"
}
trap 'say ""; say "Interrupted"; finish' INT TERM
trap finish EXIT

# skip_rest <from> <reason>: SKIP every step from <from> to 13
skip_rest() { local s; for s in $(seq "$1" 13); do begin "$s" "skipped"; result SKIP "$2"; done; }

# ---------------------------------------------------------------------------------------------
# step 1: start
# ---------------------------------------------------------------------------------------------

begin 1 "start $PROBE_NAME --fake-server: ROOT_PATH (${T_ROOT_PATH}s), DOMAIN_USER_ENABLED (${T_USER_ENABLED}s), READY (${T_READY}s)"
start_probe
ready=0
if wait_line "$probe_out" '^(ROOT_PATH=|ERROR )' "$T_ROOT_PATH" && [ "${LINE#ROOT_PATH=}" != "$LINE" ]; then
    root="${LINE#ROOT_PATH=}"; root="${root%/}"
    note "root: $root"
    if ! wait_line "$probe_out" '^DOMAIN_USER_(EN|DIS)ABLED$' "$T_USER_ENABLED"; then
        note "NOTE: the probe reported neither DOMAIN_USER_ENABLED nor DOMAIN_USER_DISABLED within ${T_USER_ENABLED}s (see its stderr)"
    elif [ "$LINE" = DOMAIN_USER_DISABLED ]; then
        user_disabled=1
    fi
    if [ "$user_disabled" = 1 ]; then
        result FAIL "the provider is switched off in System Settings (DOMAIN_USER_DISABLED): every access would time out"
    elif wait_line "$probe_out" '^(READY$|ERROR attaching)' "$T_READY" && [ "$LINE" = READY ]; then
        alpha="$(grep -m1 '^ATTACHED space=alpha ' "$probe_out" | sed 's/.* path=//')"; alpha="${alpha%/}"
        beta="$(grep -m1 '^ATTACHED space=beta ' "$probe_out" | sed 's/.* path=//')"; beta="${beta%/}"
        note "Alpha: $alpha"
        note "Beta:  $beta"
        if [ -d "$root" ] && [ -n "$alpha" ] && [ -n "$beta" ]; then
            ready=1
            result PASS "both Spaces attached and started after about $((SECONDS - probe_started))s"
        else
            result FAIL "READY, but the root or a Space path is missing (root '$root', Alpha '$alpha', Beta '$beta')"
        fi
    else
        # the attach completes before the Space's first listing; a failed start is retried in the background
        note "Space starts: $(grep -E '^(ATTACHED|SPACE_STARTED|SPACE_START_FAILED|SPACE_STATE) ' "$probe_out" | tr '\n' ';')"
        result FAIL "not READY within ${T_READY}s: ${LINE:-$(tail -1 "$probe_out" 2>/dev/null)}$(running || echo ' (the probe exited)')"
    fi
elif [ "${LINE#ERROR adding the domain}" != "$LINE" ]; then
    result FAIL "the domain could not be added after $((SECONDS - probe_started))s: $LINE"
    root=""
else
    result FAIL "no ROOT_PATH within ${T_ROOT_PATH}s: ${LINE:-$(tail -1 "$probe_out" 2>/dev/null)}$(running || echo ' (the probe exited)')"
    root=""
fi

if [ "$user_disabled" = 1 ]; then
    provider_name="$(basename "$app" .app)"
    say ""
    say ">>> The File Provider of \"$provider_name\" is switched off. macOS starts third-party providers"
    say ">>> switched off; it stays on once the user switches it on. To switch it on:"
    say ">>>   1. start the probe, so that System Settings lists the provider:  '$probe' --fake-server"
    say ">>>   2. System Settings > General > Login Items & Extensions > File Providers: switch on"
    say ">>>      \"$provider_name\" (the probe prints DOMAIN_USER_ENABLED), then type quit (or Ctrl-C)"
    say ">>>   3. run this gate again (it removes the domain at the end)"
    skip_rest 2 "the provider is switched off"
elif [ "$ready" = 0 ]; then
    skip_rest 2 "the probe is not ready"
else

# ---------------------------------------------------------------------------------------------
# step 2: root listing, dial and hello (Q1, Q4)
# ---------------------------------------------------------------------------------------------

app_name="$("$PB" -c 'Print :CFBundleName' "$app/Contents/Info.plist" 2>/dev/null || basename "$app" .app)"
say ""
say ">>> If macOS asks whether ${TERM_PROGRAM:-this terminal} may access files in \"$(basename "$root")\" (from \"$app_name\"),"
say ">>> click Allow now. Step 2 waits up to ${T_FIRST_LS}s for it."
begin 2 "(Q1, Q4) ls the domain root, the first access (${T_FIRST_LS}s): Alpha and Beta; the dial and hello"
step_ok=1
t0="$(now_ms)"
run_timed "$T_FIRST_LS" ls-root ls -1A "$root"
first_ls_ms=$(($(now_ms) - t0))
attach "ls root" "$out/ls-root.txt"
[ "$first_ls_ms" -le $((T_SLOW_FIRST_LS * 1000)) ] || note "NOTE: the first access took ${first_ls_ms}ms: a permission dialog, or a slow first enumeration"
check "ls root lists Alpha and Beta (exit $RC, ${first_ls_ms}ms)" "$([ "$RC" = 0 ] && grep -qx 'Alpha' "$out/ls-root.txt" && grep -qx 'Beta' "$out/ls-root.txt"; echo $?)"
wait_line "$probe_out" '^CONNECTED$' "$T_CONNECT"; connected=$?
check "CONNECTED (ping: app -> extension)" "$connected"
wait_line "$probe_out" '^HELLO version=' "$T_CONNECT"
hello_line="$LINE"
check "HELLO ok=1 (extension -> app): ${hello_line:-none}" "$(case "$hello_line" in (*" ok=1 "*) echo 0 ;; (*) echo 1 ;; esac)"
route="$(grep -m1 -E 'Got a connection to the extension through|Connected to the extension' "$probe_err" | sed 's/^[^ ]* //')"
note "dial: ${route:-not logged by the probe}"
if [ "$connected" = 0 ] && [ "${hello_line#*ok=1}" != "$hello_line" ]; then
    answer Q4 "yes: the dial connects and hello is accepted with isRestricted = true (${route:-route not logged})"
else
    answer Q4 "NO: connected=$([ "$connected" = 0 ] && echo yes || echo no), hello '${hello_line:-none}' (revert isRestricted to false?)"
fi
note "order of the first calls: $(grep -nE '^(ANCHOR|ENUMERATE|CHANGES) ' "$probe_out" | head -8 | sed 's/ anchor=[^ ]*//' | tr '\n' ';')"
if [ "$step_ok" = 1 ]; then result PASS "lists Alpha and Beta (${first_ls_ms}ms); connected, hello accepted"; else result FAIL; fi

# ---------------------------------------------------------------------------------------------
# step 3: the 5,000-entry folder (Q1)
# ---------------------------------------------------------------------------------------------

begin 3 "(Q1) ls Alpha/big: $BIG_ENTRIES entries (${T_BIG_LS}s), timings and the probe's main-thread stall"
step_ok=1
big_id=""
if server_info alpha big; then big_id="$(field "$LINE" id)"; fi
note "big: id ${big_id:-unknown}"
cmd_reply stall '^STALL ' >/dev/null
mark="$(lines_of "$probe_out")"
t0="$(now_ms)"
run_timed "$T_BIG_LS" ls-big ls -1A "$alpha/big"
big_ms=$(($(now_ms) - t0))
big_rc="$RC"
big_count="$(grep -c . "$out/ls-big.txt" | tr -d ' ')"
cmd_reply stall '^STALL '; stall_line="$LINE"
stall_ms="$(field "$stall_line" max_gap_ms)"
check "ls Alpha/big lists $BIG_ENTRIES entries (exit $big_rc, listed $big_count, ${big_ms}ms)" "$([ "$big_rc" = 0 ] && [ "$big_count" = "$BIG_ENTRIES" ]; echo $?)"
if [ -n "$big_id" ]; then
    pages="$(since "$mark" "^ENUMERATED container=$big_id ")"
    page_count="$(printf '%s\n' "$pages" | grep -c . | tr -d ' ')"
    page_items="$(printf '%s\n' "$pages" | sed -n 's/.* items=\([0-9]*\) .*/\1/p' | awk '{s += $1} END {print s + 0}')"
    page_ms_sum="$(printf '%s\n' "$pages" | sed -n 's/.* ms=\([0-9]*\)$/\1/p' | awk '{s += $1} END {print s + 0}')"
    page_ms_max="$(printf '%s\n' "$pages" | sed -n 's/.* ms=\([0-9]*\)$/\1/p' | sort -n | tail -1)"
    first_page_ms="$(printf '%s\n' "$pages" | head -1 | sed -n 's/.* ms=\([0-9]*\)$/\1/p')"
    page_errors="$(printf '%s\n' "$pages" | grep -vc ' error=None ' | tr -d ' ')"
    note "pages: $page_count, items served: $page_items, backend time: ${page_ms_sum}ms (first page ${first_page_ms:-?}ms: PROPFIND of the fake server + store upserts; slowest ${page_ms_max:-?}ms), pages with errors: $page_errors"
    check "the backend served $BIG_ENTRIES items without errors" "$([ "$page_items" -ge "$BIG_ENTRIES" ] && [ "$page_errors" = 0 ]; echo $?)"
else
    page_count="?"; page_ms_sum="?"; first_page_ms="?"
fi
note "main-thread stall: longest heartbeat gap ${stall_ms:-?}ms during the listing ($stall_line)"
[ -z "$stall_ms" ] || [ "$stall_ms" -lt 1000 ] || note "NOTE: the main thread stalled for ${stall_ms}ms (XPC calls of every Space wait that long)"
t0="$(now_ms)"
run_timed "$T_BIG_LS" ls-big-again ls -1A "$alpha/big"
again_ms=$(($(now_ms) - t0))
note "a second ls: ${again_ms}ms, exit $RC, $(grep -c . "$out/ls-big-again.txt" | tr -d ' ') entries, $(count_since "$mark" "^ENUMERATE container=${big_id:-none} page=first$") first-page enumerations in all"
answer Q1 "5,000-entry folder: ls ${big_ms}ms wall (cached ls ${again_ms}ms), $page_count pages, backend ${page_ms_sum}ms (first page ${first_page_ms}ms), main-thread stall max ${stall_ms:-?}ms"
if [ "$step_ok" = 1 ]; then result PASS "$big_count entries in ${big_ms}ms, stall ${stall_ms:-?}ms"; else result FAIL; fi

# ---------------------------------------------------------------------------------------------
# step 4: cat with checksums (Q1)
# ---------------------------------------------------------------------------------------------

begin 4 "(Q1) cat files, compared with the fake server's SHA1"
step_ok=1
for spec in "alpha readme.txt" "alpha media/large.bin" "beta deep/a/b/c/leaf.txt"; do
    space="${spec%% *}"; rel="${spec#* }"
    dir="$alpha"; [ "$space" = beta ] && dir="$beta"
    label="cat-$space-$(echo "$rel" | tr '/' '_')"
    if ! server_info "$space" "$rel"; then check "info $space $rel: ${LINE:-no reply}" 1; continue; fi
    want="$(field "$LINE" sha1)"
    t0="$(now_ms)"
    cat_check "$dir/$rel" "$want" "$label"; ok=$?
    check "cat $space/$rel: SHA1 $want (exit $RC, $(($(now_ms) - t0))ms)" "$ok"
done
note "fetches: $(grep -E '^FETCHED ' "$probe_out" | sed 's/^FETCHED //' | tr '\n' ';')"
check "no FETCHED with an error" "$(grep -E '^FETCHED ' "$probe_out" | grep -vq ' error=None '; [ $? = 1 ]; echo $?)"
if [ "$step_ok" = 1 ]; then
    answer Q1 "read chain: both Spaces listed, 5,000 entries paged, three files read with matching SHA1 (the download checks OC-Checksum too)"
    result PASS "bytes match the server's checksums"
else
    answer Q1 "read chain FAILED in step 4 (see the report)"
    result FAIL
fi

# ---------------------------------------------------------------------------------------------
# step 5: remote changes after scan, anchor order (Q2)
# ---------------------------------------------------------------------------------------------

begin 5 "(Q2) remote add, edit, rename, move, delete, each followed by scan: visible within ${T_VISIBLE}s"
step_ok=1
mark5="$(lines_of "$probe_out")"
run_timed "$T_LS" ls-docs ls -1A "$alpha/docs"
check "ls Alpha/docs, so the scanner walks it (exit $RC)" "$RC"

remote_change() { # <command> <description> <check command...>: sends, scans, waits for the check
    local cmd="$1" what="$2" t_scan
    shift 2
    if ! cmd_reply "$cmd" '^(CHANGED |ERROR command )' || [ "${LINE#CHANGED }" = "$LINE" ]; then
        check "$what: the probe replied '${LINE:-nothing}'" 1; return
    fi
    t_scan="$(now_ms)"
    if ! scan_space alpha; then check "$what: scan: ${LINE:-no SCAN_DONE within ${T_SCAN}s}" 1; return; fi
    local scan_ms=$(($(now_ms) - t_scan))
    if "$@"; then
        check "$what: visible ${WAITED_MS}ms after the scan (scan ${scan_ms}ms)" 0
    else
        check "$what: not visible within ${T_VISIBLE}s after the scan" 1
    fi
}
added_visible() { wait_ls "$alpha/docs" q2-add "$T_VISIBLE" +l1-added.txt; }
renamed_visible() { wait_ls "$alpha/docs" q2-rename "$T_VISIBLE" +l1-renamed.txt -l1-added.txt; }
moved_visible() {
    local first
    wait_ls "$alpha" q2-move "$T_VISIBLE" +l1-renamed.txt || return 1
    first="$WAITED_MS"
    wait_ls "$alpha/docs" q2-move-from "$T_LS" -l1-renamed.txt || return 1
    WAITED_MS=$((first + WAITED_MS))
}
deleted_visible() { wait_ls "$alpha" q2-delete "$T_VISIBLE" -l1-renamed.txt; }
edited_visible() {
    local want_size="$1" deadline=$((SECONDS + T_VISIBLE)) t0 size
    t0="$(now_ms)"
    while :; do
        size="$(stat -f %z "$alpha/docs/notes.txt" 2>/dev/null)"
        WAITED_MS=$(($(now_ms) - t0))
        [ "$size" = "$want_size" ] && return 0
        [ "$SECONDS" -lt "$deadline" ] || return 1
        sleep 0.5
    done
}

remote_change "add alpha docs/l1-added.txt 100 a" "add docs/l1-added.txt" added_visible
server_info alpha docs/notes.txt; old_notes_size="$(field "$LINE" size)"
remote_change "edit alpha docs/notes.txt" "edit docs/notes.txt (size ${old_notes_size:-?} -> $((${old_notes_size:-0} + 1)))" edited_visible "$((${old_notes_size:-0} + 1))"
if server_info alpha docs/notes.txt; then
    cat_check "$alpha/docs/notes.txt" "$(field "$LINE" sha1)" cat-notes-edited
    check "cat docs/notes.txt after the edit: the new bytes (exit $RC)" $?
fi
remote_change "rename alpha docs/l1-added.txt l1-renamed.txt" "rename to docs/l1-renamed.txt" renamed_visible
remote_change "move alpha docs/l1-renamed.txt /" "move to Alpha/l1-renamed.txt" moved_visible
remote_change "delete alpha l1-renamed.txt" "delete Alpha/l1-renamed.txt" deleted_visible

# the working-set calls of this step, in order, with the moving anchor
since "$mark5" "^(ANCHOR container=$WS |ENUMERATE container=$WS |CHANGES container=$WS |SIGNAL container=$WS)" > "$out/q2-working-set-calls.txt"
attach "working-set calls during step 5, in order" "$out/q2-working-set-calls.txt"
anchors="$(sed -En 's/.* (anchor|to)=([^ ]*).*/\2/p' "$out/q2-working-set-calls.txt" | sed 's/.*|//' | sort -n | uniq | tr '\n' ' ')"
first_anchor="$(grep -nE "^ANCHOR container=$WS " "$probe_out" | head -1 | cut -d: -f1)"
first_ws_enum="$(grep -nE "^ENUMERATE container=$WS " "$probe_out" | head -1 | cut -d: -f1)"
order="unknown (the system made no such call)"
if [ -n "$first_anchor" ] && [ -n "$first_ws_enum" ]; then
    if [ "$first_anchor" -lt "$first_ws_enum" ]; then order="currentSyncAnchor first (line $first_anchor), then the working-set enumeration (line $first_ws_enum)"
    else order="the working-set enumeration first (line $first_ws_enum), currentSyncAnchor after (line $first_anchor)"; fi
elif [ -n "$first_ws_enum" ]; then order="working-set enumeration without currentSyncAnchor"
elif [ -n "$first_anchor" ]; then order="currentSyncAnchor without a working-set enumeration"
fi
note "working-set anchors seen (store seq): ${anchors:-none}"
note "order at the first enumeration: $order"
expired_ws="$(since "$mark5" "^CHANGES container=$WS .* error=SyncAnchorExpired" | grep -c . | tr -d ' ')"
note "working-set CHANGES answered SyncAnchorExpired in this step: $expired_ws"
if [ "$step_ok" = 1 ]; then
    answer Q2 "add/edit/rename/move/delete visible after scan (see step 5 for latencies); anchor order: $order; anchors seen: ${anchors:-none}"
    result PASS "five remote changes visible after their scans"
else
    answer Q2 "FAILED for some changes (see step 5); anchor order: $order"
    result FAIL
fi

# ---------------------------------------------------------------------------------------------
# step 6: SyncAnchorExpired for a folder container (Q3)
# ---------------------------------------------------------------------------------------------

begin 6 "(Q3) enumerateChanges of folder containers answered SyncAnchorExpired: one re-enumeration or a loop (${T_ANCHOR_WATCH}s idle watch)"
folder_expired() { grep -E '^CHANGES ' "$probe_out" | grep -v " container=$WS " | grep -c ' error=SyncAnchorExpired ' | tr -d ' '; }
before="$(folder_expired)"
mark6="$(lines_of "$probe_out")"
run_timed "$T_LS" q3-ls-docs ls -1A "$alpha/docs"
run_timed "$T_LS" q3-ls-beta ls -1A "$beta"
sleep "$T_ANCHOR_WATCH"
after="$(folder_expired)"
in_watch=$((after - before))
grep -E '^CHANGES ' "$probe_out" | grep -v " container=$WS " > "$out/q3-folder-changes.txt"
attach "enumerateChanges of folder containers (all so far)" "$out/q3-folder-changes.txt"
containers="$(sed -n 's/^CHANGES container=\([^ ]*\) .*/\1/p' "$out/q3-folder-changes.txt" | sort | uniq -c | sort -rn | head -5 | sed 's/^ *//' | tr '\n' ';')"
# per container: a loop is one container answered SyncAnchorExpired again and again
max_in_watch=0; loop_container=""; per_container=""; all_reenumerated=1
for c in $(sed -n 's/^CHANGES container=\([^ ]*\) .* error=SyncAnchorExpired .*/\1/p' "$out/q3-folder-changes.txt" | sort -u); do
    expired_c="$(grep -F "CHANGES container=$c " "$probe_out" | grep -c ' error=SyncAnchorExpired ' | tr -d ' ')"
    watch_c="$(since "$mark6" '^CHANGES ' | grep -F "CHANGES container=$c " | grep -c ' error=SyncAnchorExpired ' | tr -d ' ')"
    first_c="$(grep -nF "CHANGES container=$c " "$probe_out" | grep ' error=SyncAnchorExpired ' | head -1 | cut -d: -f1)"
    # first-page enumerations of the container after its first expired reply
    enum_c="$(tail -n +"$first_c" "$probe_out" | grep -cxF "ENUMERATE container=$c page=first" | tr -d ' ')"
    per_container="$per_container $c: $expired_c expired ($watch_c while idle), $enum_c re-enumerations after;"
    [ "$enum_c" -ge "$expired_c" ] || all_reenumerated=0
    if [ "$watch_c" -gt "$max_in_watch" ]; then max_in_watch="$watch_c"; loop_container="$c"; fi
done
note "folder-container enumerateChanges: $after expired replies in all, $in_watch during the idle watch; calls per container: ${containers:-none}"
[ -z "$per_container" ] || note "per container:$per_container"
if [ "$after" = 0 ]; then
    answer Q3 "never asked: fileproviderd made no enumerateChanges call for a folder container that was answered SyncAnchorExpired (working set only), so no loop"
    result INFO "no SyncAnchorExpired for a folder container"
elif [ "$max_in_watch" -gt "$LOOP_THRESHOLD" ]; then
    answer Q3 "LOOP: container $loop_container answered SyncAnchorExpired $max_in_watch times in ${T_ANCHOR_WATCH}s while idle ($per_container)"
    result FAIL "a SyncAnchorExpired loop on folder container $loop_container"
elif [ "$all_reenumerated" = 1 ]; then
    answer Q3 "no loop, one re-enumeration per expiry:$per_container"
    result INFO "$after expired replies, at most $max_in_watch per container while idle, each followed by a re-enumeration"
else
    answer Q3 "no loop, but NOT re-enumerated after every expiry:$per_container"
    result INFO "$after expired replies, at most $max_in_watch per container while idle, fewer re-enumerations than expiries"
fi

# ---------------------------------------------------------------------------------------------
# step 7: name clashes (Q10)
# ---------------------------------------------------------------------------------------------

begin 7 "(Q10) ls Alpha/clash: one name of each clashing pair, the other withheld without errors"
step_ok=1
mark7="$(lines_of "$probe_out")"
run_timed "$T_LS" ls-clash ls -1A "$alpha/clash"
attach "ls Alpha/clash" "$out/ls-clash.txt"
clash_count="$(grep -c . "$out/ls-clash.txt" | tr -d ' ')"
check "ls Alpha/clash lists 2 names (exit $RC, listed $clash_count: $(tr '\n' ' ' < "$out/ls-clash.txt"))" "$([ "$RC" = 0 ] && [ "$clash_count" = 2 ]; echo $?)"
cmd_reply "withheld alpha" '^(WITHHELD space=alpha |ERROR command withheld)'
note "$LINE"
check "the backend withheld 2 names" "$([ "$(field "$LINE" count)" = 2 ]; echo $?)"
errors7="$(since "$mark7" '^(ERROR |ENUMERATED )' | grep -v ' error=None ' | head -5 | tr '\n' ';')"
check "no error events while listing it${errors7:+: $errors7}" "$([ -z "$errors7" ]; echo $?)"
note "names as listed (bytes): $(od -An -c "$out/ls-clash.txt" | tr -s ' ' | tr '\n' ' ')"
if [ "$step_ok" = 1 ]; then
    answer Q10 "yes: one of each clashing pair listed, the second withheld ($(field "$LINE" names)), no errors"
    result PASS
else
    answer Q10 "NO: see step 7"
    result FAIL
fi

# ---------------------------------------------------------------------------------------------
# step 8: read-only domain (Q9)
# ---------------------------------------------------------------------------------------------

begin 8 "(Q9) writes in the read-only domain are refused cleanly, nothing is left pending"
step_ok=1
mark8="$(lines_of "$probe_out")"
docs="$alpha/docs"
server_info alpha docs/report.txt; report_sha_before="$(field "$LINE" sha1)"
refused() { # <label> <description> <command...>: the command must fail
    local label="$1" what="$2"
    shift 2
    run_timed "$T_WRITE" "$label" "$@"
    check "$what is refused (exit $RC: $(head -1 "$out/$label.txt" | tr -d '\n'))" "$([ "$RC" != 0 ]; echo $?)"
}
refused q9-touch "touch docs/l1-local.txt" touch "$docs/l1-local.txt"
refused q9-mkdir "mkdir docs/l1-dir" mkdir "$docs/l1-dir"
refused q9-rm "rm docs/report.txt" rm -f "$docs/report.txt"
refused q9-append "appending to docs/notes.txt" sh -c 'echo l1 >> "$1"' sh "$docs/notes.txt"
refused q9-mv "mv docs/report.txt docs/l1-moved.txt" mv "$docs/report.txt" "$docs/l1-moved.txt"
sleep "$T_SETTLE"
run_timed "$T_LS" q9-ls-docs ls -1A "$docs"
attach "ls Alpha/docs ${T_SETTLE}s after the writes" "$out/q9-ls-docs.txt"
check "after ${T_SETTLE}s: report.txt still there, no l1-local.txt, l1-dir or l1-moved.txt" \
    "$(grep -qx report.txt "$out/q9-ls-docs.txt" && ! grep -qxE 'l1-local.txt|l1-dir|l1-moved.txt' "$out/q9-ls-docs.txt"; echo $?)"
writes="$(since "$mark8" '^(CREATE|MODIFY|DELETE) ')"
write_calls="$(printf '%s\n' "$writes" | grep -c . | tr -d ' ')"
max_per_item="$(printf '%s\n' "$writes" | sed -En 's/^(CREATE parent=[^ ]* name=[^ ]*|MODIFY id=[^ ]*|DELETE id=[^ ]*).*/\1/p' | sort | uniq -c | sort -rn | head -1 | sed 's/^ *\([0-9]*\).*/\1/')"
note "write calls that reached the backend: $write_calls ($(printf '%s\n' "$writes" | head -5 | tr '\n' ';'))"
check "no retry loop (at most $LOOP_THRESHOLD calls per item)" "$([ "${max_per_item:-0}" -le "$LOOP_THRESHOLD" ]; echo $?)"
server_info alpha docs/report.txt
check "the server is unchanged (docs/report.txt SHA1)" "$([ -n "$report_sha_before" ] && [ "$(field "$LINE" sha1)" = "$report_sha_before" ]; echo $?)"
ask Q9 "In Finder, open \"$docs\": does any item show a pending upload, an error badge or a cloud-with-arrow icon? (no = clean)"
if [ "$step_ok" = 1 ]; then
    answer Q9 "refused: touch, mkdir, rm, append and mv all failed; nothing changed after ${T_SETTLE}s; $write_calls write calls reached the backend"
    result PASS
else
    answer Q9 "NOT clean: see step 8"
    result FAIL
fi

# ---------------------------------------------------------------------------------------------
# step 9: Finder tags and xattrs (Q8)
# ---------------------------------------------------------------------------------------------

begin 9 "(Q8) an xattr and a Finder tag on a downloaded file: kept? a retry loop?"
step_ok=1
target="$docs/report.txt"
server_info alpha docs/report.txt; report_sha="$(field "$LINE" sha1)"; report_id="$(field "$LINE" id)"
cat_check "$target" "$report_sha" q8-cat-report
check "cat docs/report.txt (downloaded first; exit $RC)" $?
mark9="$(lines_of "$probe_out")"
run_timed "$T_WRITE" q8-xattr xattr -w org.owncloud.l1 l1-probe "$target"
xattr_rc="$RC"
note "xattr -w org.owncloud.l1: exit $xattr_rc $(head -1 "$out/q8-xattr.txt")"
cat > "$out/q8-tags.xml" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><array><string>L1
6</string></array></plist>
EOF
tag_rc=1
if plutil -convert binary1 -o "$out/q8-tags.bin" "$out/q8-tags.xml" >/dev/null 2>&1; then
    run_timed "$T_WRITE" q8-tag xattr -wx com.apple.metadata:_kMDItemUserTags "$(xxd -p "$out/q8-tags.bin" | tr -d '\n')" "$target"
    tag_rc="$RC"
fi
note "Finder tag L1 (red): exit $tag_rc $(head -1 "$out/q8-tag.txt" 2>/dev/null)"
sleep "$T_SETTLE"
xattr -l "$target" > "$out/q8-xattr-after.txt" 2>&1
attach "xattr -l docs/report.txt ${T_SETTLE}s later" "$out/q8-xattr-after.txt"
kept_x=no; grep -q 'org.owncloud.l1' "$out/q8-xattr-after.txt" && kept_x=yes
kept_t=no; grep -q '_kMDItemUserTags' "$out/q8-xattr-after.txt" && kept_t=yes
# The extension answers a tag- or xattr-only modifyItem itself (those fields are discarded) and
# reads the item back with item(for:): a retry loop shows as repeated ITEM calls for the file,
# not as MODIFY. Counted in the settle window after the writes and in an idle window after it.
items_settle="$(since "$mark9" '^ITEM ' | grep -cF "ITEM id=$report_id " | tr -d ' ')"
mark9b="$(lines_of "$probe_out")"
sleep "$T_SETTLE"
items_idle="$(since "$mark9b" '^ITEM ' | grep -cF "ITEM id=$report_id " | tr -d ' ')"
modifies="$(count_since "$mark9" '^MODIFY ')"
note "item(for:) of docs/report.txt (id ${report_id:-unknown}): $items_settle in the ${T_SETTLE}s after the writes, $items_idle in the next ${T_SETTLE}s"
note "modifyItem calls that reached the backend (info only): $modifies ($(since "$mark9" '^MODIFY ' | sort | uniq -c | sed 's/^ *//' | head -5 | tr '\n' ';'))"
if [ -z "$report_id" ]; then
    # without the file's id nothing was counted: no claim either way
    check "retry loop: unknown, the probe gave no id for docs/report.txt (${LINE:-no INFO reply})" 1
    answer Q8 "xattr set: exit $xattr_rc, kept: $kept_x; Finder tag set: exit $tag_rc, kept: $kept_t; retry loop: unknown (no id for report.txt); modifyItem calls: $modifies"
else
    loop=0; [ "$items_idle" -le "$LOOP_THRESHOLD" ] || loop=1
    check "no retry loop: at most $LOOP_THRESHOLD item(for:) calls for the file while idle ($items_idle)" "$loop"
    answer Q8 "xattr set: exit $xattr_rc, kept: $kept_x; Finder tag set: exit $tag_rc, kept: $kept_t; item(for:) of the file: $items_settle after the writes, $items_idle while idle ($([ "$loop" = 0 ] && echo 'no retry loop' || echo 'RETRY LOOP')); modifyItem calls: $modifies"
fi
if [ "$step_ok" = 1 ]; then result INFO "xattr kept: $kept_x, tag kept: $kept_t, no retry loop ($items_idle item(for:) calls while idle)"; else result FAIL; fi

# ---------------------------------------------------------------------------------------------
# step 10: eviction and re-fetch (Q7)
# ---------------------------------------------------------------------------------------------

begin 10 "(Q7) evict docs/report.txt, then cat: fetched again"
step_ok=1
dataless() { ls -lO "$target" 2>/dev/null | grep -q dataless; }
note "before: $(ls -lO "$target" 2>&1)"
check "docs/report.txt is downloaded (not dataless) before" "$(dataless; [ $? != 0 ]; echo $?)"
fetches_before="$(grep -cE '^FETCH id=' "$probe_out" | tr -d ' ')"
# the probe's evict (NSFileProviderManager evictItemWithIdentifier), as the app evicts; fileproviderctl
# has no evict command on every macOS (27: exit 64), and an older probe has no evict command
# evict_way: the way that was available (probe: it answered, whatever it answered; fileproviderctl: it
# evicted), none when neither was: only then is an eviction that didn't happen no finding
evicted_by="the probe's evict (NSFileProviderManager)"
evict_rc=127
evict_way=none
if cmd_reply "evict alpha docs/report.txt" '^(EVICT space=alpha |ERROR command evict)' "$T_EVICT" && [ "${LINE#EVICT }" != "$LINE" ]; then
    note "probe: $LINE"
    evict_way=probe
    case "$LINE" in *" error=None "*) evict_rc=0 ;; *) evict_rc=1 ;; esac
else
    note "the probe did not evict: ${LINE:-no reply within ${T_EVICT}s}"
    fpctl="$(command -v fileproviderctl || echo /usr/bin/fileproviderctl)"
    evicted_by="fileproviderctl evict"
    if [ -x "$fpctl" ]; then
        run_timed "$T_EVICT" q7-evict "$fpctl" evict "$target"
        evict_rc="$RC"
        [ "$evict_rc" != 0 ] || evict_way=fileproviderctl
        note "fileproviderctl evict: exit $evict_rc $(head -2 "$out/q7-evict.txt" | tr '\n' ' ')"
    else
        note "no fileproviderctl"
    fi
fi
deadline=$((SECONDS + 10))
while ! dataless && [ "$SECONDS" -lt "$deadline" ]; do sleep 0.5; done
if ! dataless && [ "$interactive" = 1 ]; then
    say ">>> $evicted_by did not evict it. In Finder, right-click \"$target\" > Remove Download, then press Enter."
    evicted_by="Finder (Remove Download)"
    read -r -t "$T_PROMPT" _ < /dev/tty
    deadline=$((SECONDS + 10))
    while ! dataless && [ "$SECONDS" -lt "$deadline" ]; do sleep 0.5; done
fi
note "after: $(ls -lO "$target" 2>&1)"
if ! dataless && [ "$evict_way" = none ] && [ "$interactive" = 0 ]; then
    # no way of evicting was available: not a finding about the backend (a probe that answered with an error is one)
    answer Q7 "OBSERVE: not evicted ($evicted_by: exit $evict_rc, see the notes of step 10); evict by hand in Finder (Remove Download), then cat it"
    result OBSERVE "$evicted_by could not evict and nobody was asked to"
elif ! dataless; then
    check "the file is dataless after eviction" 1
    answer Q7 "NOT evicted ($evicted_by: exit $evict_rc$([ "$interactive" = 1 ] && echo ', and not by Finder Remove Download either'))"
    result FAIL "not evicted"
else
    check "the file is dataless after eviction ($evicted_by)" 0
    cat_check "$target" "$report_sha" q7-cat-again
    check "cat after the eviction: the bytes again (exit $RC)" $?
    fetches_after="$(grep -cE '^FETCH id=' "$probe_out" | tr -d ' ')"
    check "a new FETCH ($fetches_before -> $fetches_after)" "$([ "$fetches_after" -gt "$fetches_before" ]; echo $?)"
    xattr -l "$target" > "$out/q7-xattr-after-refetch.txt" 2>&1
    note "xattrs after the re-fetch: $(cut -d: -f1-2 "$out/q7-xattr-after-refetch.txt" | tr '\n' ';')"
    answer Q8 "after eviction and re-fetch: xattr $(grep -q org.owncloud.l1 "$out/q7-xattr-after-refetch.txt" && echo kept || echo gone), tag $(grep -q _kMDItemUserTags "$out/q7-xattr-after-refetch.txt" && echo kept || echo gone)"
    if [ "$step_ok" = 1 ]; then
        answer Q7 "yes: evicted by $evicted_by, re-fetched on cat with the same bytes"
        result PASS
    else
        answer Q7 "evicted by $evicted_by, but the re-fetch FAILED (see step 10)"
        result FAIL
    fi
fi

# ---------------------------------------------------------------------------------------------
# step 11: offline and online
# ---------------------------------------------------------------------------------------------

begin 11 "offline Alpha: an unlisted folder fails fast; online: it lists"
step_ok=1
cmd_reply "add alpha l1-offline/" '^(CHANGED |ERROR command )' && cmd_reply "add alpha l1-offline/inside.txt" '^(CHANGED |ERROR command )'
if scan_space alpha && wait_ls "$alpha" q11-ls-alpha "$T_VISIBLE" +l1-offline; then
    check "Alpha/l1-offline is listed in Alpha (not enumerated itself)" 0
    cmd_reply "offline alpha" '^HOST_STATE space=alpha state=Offline$'; check "offline alpha" $?
    t0="$(now_ms)"
    run_timed "$T_LS" q11-ls-offline ls -1A "$alpha/l1-offline"
    offline_ms=$(($(now_ms) - t0)); offline_rc="$RC"
    note "ls Alpha/l1-offline while offline: exit $offline_rc in ${offline_ms}ms: $(head -1 "$out/q11-ls-offline.txt")"
    note "the backend: $(grep -E '^ENUMERATED ' "$probe_out" | grep ' error=ServerUnreachable ' | tail -1)"
    check "no hang while offline (${offline_ms}ms < ${T_LS}s)" "$([ "$offline_rc" != 124 ]; echo $?)"
    mark11="$(lines_of "$probe_out")"
    cmd_reply "online alpha" '^HOST_STATE space=alpha state=Online$'; check "online alpha" $?
    wait_line "$probe_out" '^RECONNECT_DOMAIN$' "$T_CMD" "$mark11"; check "the domain was reconnected" $?
    wait_line "$probe_out" '^ERROR_RESOLVED code=ServerUnreachable$' "$T_CMD" "$mark11"; check "ServerUnreachable was resolved" $?
    if wait_ls "$alpha/l1-offline" q11-ls-online "$T_VISIBLE" +inside.txt; then
        check "ls Alpha/l1-offline lists inside.txt ${WAITED_MS}ms after online" 0
    else
        check "ls Alpha/l1-offline lists inside.txt within ${T_VISIBLE}s after online" 1
    fi
else
    check "Alpha/l1-offline is listed after its scan" 1
fi
if [ "$step_ok" = 1 ]; then result PASS; else result FAIL; fi

# ---------------------------------------------------------------------------------------------
# step 12: clean quit and relaunch (Q5)
# ---------------------------------------------------------------------------------------------

begin 12 "(Q5) quit the probe: the disconnect reason, content without the probe, relaunch"
step_ok=1
mark12="$(lines_of "$probe_out")"
out12="$probe_out"
quit_probe; check "the probe exits 0 on quit within ${T_EXIT}s" $?
check "BYE" "$(tail -n +"$((mark12 + 1))" "$out12" | grep -q '^BYE$'; echo $?)"
reason_line="$(tail -n +"$((mark12 + 1))" "$out12" | grep -m1 '^DISCONNECT_DOMAIN ')"
check "the domain was disconnected temporarily: ${reason_line:-no DISCONNECT_DOMAIN}" "$(case "$reason_line" in (*temporary=1*) echo 0 ;; (*) echo 1 ;; esac)"
check "DISCONNECTED" "$(tail -n +"$((mark12 + 1))" "$out12" | grep -q '^DISCONNECTED$'; echo $?)"
reason="${reason_line#*reason=}"
ask Q5 "Finder, the domain \"$(basename "$root")\" (sidebar under Locations, or its folder): does it show \"$reason\"? What exactly does it show?"
run_timed "$T_LS" q5-ls-docs-offline ls -1A "$docs"
check "without the probe: ls Alpha/docs lists report.txt (exit $RC)" "$([ "$RC" = 0 ] && grep -qx report.txt "$out/q5-ls-docs-offline.txt"; echo $?)"
cat_check "$target" "$report_sha" q5-cat-offline; cat_ok=$?
check "without the probe: cat docs/report.txt (downloaded) reads the bytes (exit $RC)" "$cat_ok"
run_timed 30 q5-cat-never-downloaded sh -c 'cat "$1" > /dev/null' sh "$beta/welcome.txt"
note "without the probe: cat Beta/welcome.txt (never downloaded): exit $RC $(head -1 "$out/q5-cat-never-downloaded.txt")"

start_probe
t0=$SECONDS
wait_line "$probe_out" '^CONNECTED$' "$T_CONNECT"; check "relaunch: CONNECTED within ${T_CONNECT}s (about $((SECONDS - t0))s)" $?
wait_line "$probe_out" '^(READY$|ERROR attaching)' "$T_READY"; check "relaunch: READY (${LINE:-none})" "$([ "$LINE" = READY ]; echo $?)"
# every domain setup reconnects: information, not evidence of recovery
note "relaunch: RECONNECT_DOMAIN $(grep -q '^RECONNECT_DOMAIN$' "$probe_out" && echo sent || echo 'not sent')"
note "relaunch: ROOT_PATH $(grep -m1 '^ROOT_PATH=' "$probe_out" | sed 's/^ROOT_PATH=//') (before: $root/)"
run_timed "$T_LS" q5-ls-root-relaunch ls -1A "$root"
check "relaunch: ls root lists Alpha and Beta (exit $RC)" "$([ "$RC" = 0 ] && grep -qx Alpha "$out/q5-ls-root-relaunch.txt" && grep -qx Beta "$out/q5-ls-root-relaunch.txt"; echo $?)"
if server_info beta welcome.txt; then
    cat_check "$beta/welcome.txt" "$(field "$LINE" sha1)" q5-cat-relaunch
    check "relaunch: cat Beta/welcome.txt fetches the bytes (exit $RC)" $?
fi
# the restarted fake server is the seeded one again: what steps 5 and 11 changed must be undone
# in the domain by the scan after the start, without any action
if wait_ls "$alpha" q5-converged "$T_VISIBLE" -l1-offline; then
    check "relaunch: Alpha/l1-offline (added in step 11) is gone, ${WAITED_MS}ms" 0
else
    check "relaunch: Alpha/l1-offline (added in step 11) is gone within ${T_VISIBLE}s" 1
fi
seed_notes_size=300   # FakeServerProbe::seedTree(), alpha/docs/notes.txt
server_info alpha docs/notes.txt
note "the restarted server: docs/notes.txt is $(field "$LINE" size) bytes"
if edited_visible "$seed_notes_size"; then
    check "relaunch: Alpha/docs/notes.txt is back to $seed_notes_size bytes (edited in step 5), ${WAITED_MS}ms" 0
else
    check "relaunch: Alpha/docs/notes.txt is back to $seed_notes_size bytes within ${T_VISIBLE}s (it is $(stat -f %z "$alpha/docs/notes.txt" 2>&1))" 1
fi
if [ "$step_ok" = 1 ]; then
    answer Q5 "clean quit: disconnected temporarily with \"$reason\"; downloaded files readable without the app; relaunch reconnected and converged without action"
    result PASS
else
    answer Q5 "NOT clean: see step 12"
    result FAIL
fi

# ---------------------------------------------------------------------------------------------
# step 13: registration and the Settings entry (Q6)
# ---------------------------------------------------------------------------------------------

begin 13 "(Q6) registration without manual steps; the provider's name in System Settings"
reg="$(grep -hE 'Registering the File Provider extension|pluginkit -a|lsregister -f|registering the app and its extension again|Adding the domain failed' "$out"/probe-*.err 2>/dev/null | sed 's/^[^ ]* //' | head -8)"
note "registration in the probe's log:"; printf '%s\n' "${reg:-     (none logged)}" | sed 's/^/     /' | tee -a "$report"
add_failed="$(grep -hc 'Adding the domain failed' "$out"/probe-*.err 2>/dev/null | awk '{s += $1} END {print s + 0}')"
bundle_name="$("$PB" -c 'Print :CFBundleName' "$app/Contents/Info.plist" 2>/dev/null)"
display_name="$("$PB" -c 'Print :CFBundleDisplayName' "$app/Contents/Info.plist" 2>/dev/null)"
note "CFBundleName '$bundle_name', CFBundleDisplayName '$display_name', app file name '$(basename "$app" .app)'"
answer Q6 "this run: addDomain $([ "$add_failed" = 0 ] && echo 'succeeded at the first try' || echo "failed $add_failed time(s) before the re-registration") with the probe's own registration"
ask Q6 "Was $app installed from a fresh ditto copy (admin/osx/install_dev.sh without --register) right before this run? (yes/no)"
ask Q6 "System Settings > General > Login Items & Extensions > File Providers: what name is listed for this app? (expected '$(basename "$app" .app)'; CFBundleName '$bundle_name')"
result INFO "registration logged above; Settings name: see Q6"

fi # the probe was ready

# ---------------------------------------------------------------------------------------------
# step 14: removal
# ---------------------------------------------------------------------------------------------

begin 14 "stop the probe, remove the domain, the CloudStorage dir is gone"
step_ok=1
if [ -n "$probe_pid" ]; then quit_probe; check "the probe exits 0 on quit" $?; fi
remove_domain remove; check "$PROBE_NAME --fake-server --remove: the domain is confirmed gone (${removal}: DOMAIN_REMOVED, or absent with no addDomain pending)" $?
if [ -n "$root" ]; then
    deadline=$((SECONDS + T_GONE))
    while [ -e "$root" ] && [ "$SECONDS" -lt "$deadline" ]; do sleep 0.5; done
    check "$root is gone within ${T_GONE}s" "$([ ! -e "$root" ]; echo $?)"
else
    note "no root path to check"
fi
note "~/Library/CloudStorage now: $(ls -1 "$HOME/Library/CloudStorage" 2>&1 | tr '\n' ';')"
if [ "$step_ok" = 1 ]; then result PASS; else result FAIL; fi

finish
