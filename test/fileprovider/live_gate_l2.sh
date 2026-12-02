#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 ownCloud GmbH
#
# Live Gate L2 of the macOS File Provider work: writes, conflicts, pinning, eviction and the
# lifecycle (sign-out, pause, provider switched off, quit) through the real DomainController and
# SpaceBackend behind a real domain, served by owncloud-fpprobe --fake-server (test/fileprovider/probe,
# fakeserverprobe.h) from an installed, branded, signed development build. Answers the 14 L2 questions
# of plans/macos-file-provider-execution.md ("Live Gate L2"); each step names its question. Run it
# after Wave 4 is merged: the writes need W4-A (SpaceBackend), the lifecycle W4-B (DomainController).
#
# Usage: live_gate_l2.sh [--dry-run] [--no-prompt] [--apps] [--out <dir>] <app bundle>
#   <app bundle>  the installed dev build, e.g. /Applications/owncloud-dev.app: built with
#                 BUILD_FILE_PROVIDER=ON and BUILD_TESTING, signed by the mac_sign_dev target after
#                 the last build, installed by admin/osx/install_dev.sh
#   --dry-run     check the arguments and the guard below, then stop: runs nothing, writes nothing
#   --no-prompt   never ask: the manual observations are recorded as OBSERVE (the default when
#                 stdin or stdout is not a terminal)
#   --apps        step 5 also saves a document with TextEdit (osascript); without it that part is SKIP
#   --out <dir>   where the report goes (default: a new live_gate_l2.<time> dir in $TMPDIR)
#
# Guard: as live_gate_l1.sh (refuses the stock bundle id com.owncloud.desktopclient, a bundle not
# under /Applications, a bundle without the probe or the extension, a signature that doesn't
# verify, a probe not signed as the app, a probe without --fake-server, a probe that is already
# running), plus a probe without the L2 commands (evict, hold) and an extension without the
# "Always Keep Downloaded" action.
#
# The fake server: two Spaces, Alpha and Beta, as in L1, now writable (RDNVCKW). It keeps a file's
# size and first byte, so the gate writes files of one repeated byte, and the probe records the SHA1
# of the bytes every PUT carried (INFO and LIST: uploaded=): an upload is checked byte for byte. The
# gate works in Alpha/l2 (and Alpha/l2-*, Beta/l2-pause), drives the probe through its control
# channel (a FIFO on its stdin: add, edit, delete, scan, info, list, fail, hold, evict, download,
# pin, materialized, offline, online, signout, pause, stall, quit) and reads its events on its stdout.
#
# Steps (each PASS/FAIL/SKIP, INFO for a measured answer, OBSERVE for a manual observation that was
# not asked; every wait has a timeout; "(oCIS)" marks what is repeated by hand against a real server):
#    1  start the probe, wait for ROOT_PATH, DOMAIN_USER_ENABLED and READY, as L1
#    2  ls the domain root (the first access), CONNECTED and HELLO; mkdir Alpha/l2 reaches the server.
#       A domain that refuses the mkdir is read-only (no W4-A): steps 3-8 are skipped
#    3  (Q1) create, edit, rename, move, delete of a file and of a folder from the shell reach the server
#       (byte-exact); no write fails, nothing is retried in a 15 s idle window
#    4  (Q2) conflict: a server edit nobody scanned, then a local edit: the original converges to the
#       server's version, the local bytes survive as a conflict copy (app-made, or the system's after
#       VersionConflict), nothing is lost
#    5  (Q3, oCIS) safe-save: a temp file renamed over the document (as NSDocument does); with --apps
#       TextEdit (osascript); an Office or iWork document by hand when asked: no temp file is left on
#       the server, the document keeps its bytes
#    6  (Q4) a name collision on create (the server got the name first): the server's file keeps its
#       name, id and bytes, no other server item changes name or id, no reply is FilenameCollision
#       (ruling 6a), the local file reaches the server under another name and both show locally;
#       .DS_Store stays local; a 507 (probe fail) is InsufficientQuota and its createItem calls,
#       time-stamped as the gate sees them over a minute, are at most QUOTA_MAX_PER_MIN with intervals
#       that don't shrink (ruling 6b: the system's backoff, not a loop)
#    7  (Q5) a deletion held by the probe while the server changes the file and a scan sees it: the
#       backend rejects it (DeletionRejected), the server keeps the file, the server version reappears
#    8  (Q6) an xattr and a Finder tag on a writable file: kept? how many modifyItem calls, with which
#       fields? a retry loop?
#    9  (Q7) evict a downloaded file with the probe's evict (NSFileProviderManager), then cat: fetched
#       again; the probe's materialized follows both; the probe's download (requestDownload) fetches
#   10  (Q8) the installed extension declares the pin actions and the pinned badge; the probe's pin
#       replies cleanly (Unsupported until Wave 5); the Finder menu by hand when asked
#   11  (Q9) signout: the domain is disconnected, an unlisted folder fails fast; online: reconnected,
#       NotAuthenticated resolved, it lists; Finder's state by hand when asked
#   12  (Q10) pause Alpha: Beta stays usable and the domain stays connected; online: Alpha lists
#   13  (Q11) the provider switched off in System Settings (by hand, when asked): DOMAIN_USER_DISABLED
#       and DisabledByUser; switched on again: it lists
#   14  (Q13) the 5,000-entry folder and 200 small uploads: wall time and the main-thread stall
#   15  (Q14) quit the probe: the "not running" text in Finder and the provider's name in System
#       Settings (by hand when asked)
#   16  (Q12, oCIS) mode switch both ways: by hand with the real app against oCIS (see "By hand")
#   17  remove the domain (owncloud-fpprobe --fake-server --remove): the CloudStorage dir is gone
# Whatever fails, the probe is stopped and the domain removed at the end (also on Ctrl-C), as in L1.
# The report ends with the answers to Q1-Q14, the checklist "By hand against oCIS", then the File
# Provider and TCC logs as in L1.
#
# Duration: a passing run takes about 15 minutes plus the time to answer the prompts.
#
# The script runs only the probe, ls/cat/cp/mv/rm/mkdir/stat/xattr/plutil/xxd/head/tr and, with
# --apps, osascript for TextEdit: it never starts the app and never runs pluginkit or lsregister
# itself. Run it from a normal Terminal session: it needs ~/Library/CloudStorage, the File Provider
# daemon and the unified log. A permission dialog may appear at the first access (step 2 waits up to
# 180 s for it): click Allow.
#
# Exit status:
#   0       every step passed (INFO and OBSERVE count as passed) and the domain is removed
#   1..99   the number of failures: failed steps, plus 1 for an interrupted run, plus 1 when
#           the cleanup could not confirm the domain is gone
#   100     usage or guard error (nothing was run)
#
# Env: OC_L2_DRY_RUN_APPS_DIR  stands in for /Applications, with --dry-run only
set -uo pipefail

PB=/usr/libexec/PlistBuddy
PROBE_NAME=owncloud-fpprobe
STOCK_ID=com.owncloud.desktopclient
DOMAIN_ID=fpprobe-fake
WS=NSFileProviderWorkingSetContainerItemIdentifier
ROOT_CONTAINER=NSFileProviderRootContainerItemIdentifier
BIG_ENTRIES=5000   # FakeServerProbe::bigFolderEntries
PIN_ACTION=com.owncloud.fileprovider.action.pin       # CustomAction.pin (CustomActions.swift), FakeServerProbe::pinActionId()
UNPIN_ACTION=com.owncloud.fileprovider.action.unpin   # CustomAction.unpin
MANY_UPLOADS=200
# temp files of safe-saves that must not stay on the server
TEMP_NAMES='^\.~lock|^~\$|^~.*\.tmp$|\.sb-[0-9a-f]+-|^\.dat\.nosync|\(A Document Being Saved By|^\._|\.l2-save\.tmp$'

# timeouts, seconds
T_ROOT_PATH=60     # step 1: the first addDomain may take a while
T_USER_ENABLED=10  # step 1: DOMAIN_USER_ENABLED/DISABLED, after ROOT_PATH
T_READY=120        # step 1: both Spaces attached and started
T_FIRST_LS=180     # step 2: the first access may wait for a TCC dialog
T_SLOW_FIRST_LS=10
T_LS=60
T_BIG_LS=300       # step 14: 5,000 entries
T_CAT=60
T_CMD=10           # the probe's reply to a command
T_SCAN=60          # a scan pass of the fake server
T_VISIBLE=60       # a server change to show in the domain
T_WRITE=30         # one local write (cp, mv, rm, mkdir)
T_SYNC=60          # a local change to reach the server
T_SETTLE=15        # the idle window after the writes: retries show here
T_HOLD_MS=10000    # step 7: how long the probe holds the deletion
T_EVICT=60
T_MATERIALIZED=60  # step 9: the extension to report the materialised set
T_MANY=300         # step 14: 200 uploads
T_APP=120          # step 5: TextEdit to open, save and close
T_EXIT=10          # the probe to exit after quit / SIGTERM
T_CONNECT=15
T_REMOVE=90        # one --remove (the probe's own watchdog is 60 s)
REMOVE_RETRY_WAITS="10 20"
T_GONE=30
T_LOG=180
T_PROMPT=600       # an answer to a prompt
T_QUOTA_WATCH=60   # step 6: how long the createItem calls of quota.bin are watched (the rate is per minute)

QUOTA_MAX_PER_MIN=6  # step 6: at most this many createItem calls of quota.bin in any minute (ruling 6b)
QUOTA_JITTER_MS=1000 # step 6: how much shorter than the one before an interval may be (the gate's polling, not the system)
WATCH_POLL=0.5       # seconds between two looks at the probe's events while calls are watched
LOOP_THRESHOLD=3   # more calls than this for one item in a settle window: a retry loop

die() { echo "live_gate_l2.sh: $*" >&2; exit 100; }

# ---------------------------------------------------------------------------------------------
# arguments and guard
# ---------------------------------------------------------------------------------------------

dry_run=0; no_prompt=0; with_apps=0; out=""; app=""
usage_line="usage: live_gate_l2.sh [--dry-run] [--no-prompt] [--apps] [--out <dir>] <app bundle>"
while [ $# -gt 0 ]; do
    case "$1" in
        --dry-run) dry_run=1 ;;
        --no-prompt) no_prompt=1 ;;
        --apps) with_apps=1 ;;
        --out) [ $# -ge 2 ] || die "--out needs a directory"; out="$2"; shift ;;
        -h|--help) sed -n '2,/^set -uo/p' "$0" | sed 's/^# \{0,1\}//' | sed '$d'; exit 0 ;;
        -*) die "unknown option $1" ;;
        *) [ -z "$app" ] || die "$usage_line"; app="${1%/}" ;;
    esac
    shift
done
[ -n "$app" ] || die "$usage_line"

apps_dir=/Applications
if [ -n "${OC_L2_DRY_RUN_APPS_DIR:-}" ]; then
    [ "$dry_run" = 1 ] || die "OC_L2_DRY_RUN_APPS_DIR is honoured with --dry-run only"
    apps_dir="${OC_L2_DRY_RUN_APPS_DIR%/}"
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
# the L2 commands (fpprobe.mm prints this line with its usage)
grep -aq -- 'fail hold evict download pin unpin materialized' "$probe" || die "the probe at $probe has no L2 commands (evict, hold, pin, ...): build and install a newer one"
[ -d "$appex" ] || die "no File Provider extension at $appex: build with BUILD_FILE_PROVIDER=ON"
"$PB" -c 'Print :NSExtension:NSExtensionFileProviderActions' "$appex/Contents/Info.plist" 2>/dev/null | grep -qF "$PIN_ACTION" \
    || die "the extension at $appex has no \"Always Keep Downloaded\" action ($PIN_ACTION): build and install a newer one"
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
    echo "  would run steps 1-17 with $probe --fake-server (domain $DOMAIN_ID), $([ "$interactive" = 1 ] && echo "asking for the manual observations" || echo "recording the manual observations as OBSERVE")"
    echo "  TextEdit in step 5: $([ "$with_apps" = 1 ] && echo "yes (--apps)" || echo "no (without --apps)")"
    echo "  and write the report to ${out:-a new live_gate_l2.<time> dir in ${TMPDIR:-/tmp}}"
    exit 0
fi


# ---------------------------------------------------------------------------------------------
# report
# ---------------------------------------------------------------------------------------------

if [ -z "$out" ]; then
    out="$(mktemp -d "${TMPDIR:-/tmp}/live_gate_l2.$(date +%Y%m%d-%H%M%S).XXXXXX")" || die "cannot create a report directory"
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
last_step=17
begin() { current_step="$1"; say ""; say "== Step $1: $2"; }
result() { # PASS|FAIL|SKIP|INFO|OBSERVE <detail>
    step_names+=("$current_step"); step_results+=("$1${2:+ - $2}")
    say "-- Step $current_step: $1${2:+ - $2}"
}
note() { say "   $*"; }

# answers to the L2 questions, for the summary: answer <Qn> <text>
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

say "Live Gate L2 - $(date '+%Y-%m-%d %H:%M:%S %Z')"
say "app        $app"
say "bundle id  $bundle_id"
say "team       ${team:-none (ad hoc: informational only)}"
say "app group  $group"
say "probe      $probe --fake-server --state-dir $state_dir"
say "macOS      $(sw_vers -productVersion) ($(sw_vers -buildVersion))"
say "prompts    $([ "$interactive" = 1 ] && echo yes || echo "no (manual observations are OBSERVE)")"
say "apps       $([ "$with_apps" = 1 ] && echo "TextEdit in step 5" || echo "none (no --apps)")"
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
        note "removal already tried in step 17"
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
    say "== L2 answers"
    local q a
    for q in Q1 Q2 Q3 Q4 Q5 Q6 Q7 Q8 Q9 Q10 Q11 Q12 Q13 Q14; do
        local any=0
        for a in "${answers[@]+"${answers[@]}"}"; do
            if [ "${a%%|*}" = "$q" ]; then say "$q: ${a#*|}"; any=1; fi
        done
        [ "$any" = 1 ] || say "$q: (no answer: its step did not run)"
    done

    say ""
    say "== By hand against oCIS (the installed app, an account on the local oCIS with virtual files)"
    say "Q3:  save a document in the account's Finder location with TextEdit, and with Pages, Numbers, Keynote or Word"
    say "     if installed; edit and save it twice. The web UI has the last version and no temp file (~\$*, .~lock*,"
    say "     *.sb-*, \"(A Document Being Saved By ...)\"); the client log has no failed upload."
    say "Q12: classic -> virtual files (\"Use virtual files for this account\", every folder synced): the old sync folders"
    say "     keep their files and the app says they are now unsynced copies; the Spaces appear in Finder. Virtual files"
    say "     -> classic (\"Stop using virtual files\"): the domain leaves Finder and ~/Library/CloudStorage, a preserved-data"
    say "     location is shown or logged, classic folders are created and sync."
    say "Q1, Q2, Q5: once on oCIS too: Finder create/edit/rename/move/delete reach the web UI; an edit in the web UI and"
    say "     one in Finder while the app is offline leave a conflict copy; deleting a file changed in the web UI brings"
    say "     the server version back."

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
    say "Live Gate L2: $([ "$failed" = 0 ] && echo PASS || echo "FAIL ($failed)")"
    say "Exit status: $failed (0 pass; 1..99 failures; 100 is reserved for usage/guard errors)"
    say "Report: $report"
    exit "$failed"
}
trap 'say ""; say "Interrupted"; finish' INT TERM
trap finish EXIT

# skip_rest <from> <reason>: SKIP every step from <from> to 16
skip_rest() { local s; for s in $(seq "$1" 16); do begin "$s" "skipped"; result SKIP "$2"; done; }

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
        # the gate writes and deletes under these: both must be inside the domain root
        if [ -d "$root" ] && [ -n "$alpha" ] && [ -n "$beta" ] && [ "${alpha#"$root"/}" != "$alpha" ] && [ "${beta#"$root"/}" != "$beta" ]; then
            ready=1
            result PASS "both Spaces attached and started after about $((SECONDS - probe_started))s"
        else
            result FAIL "READY, but the root or a Space path is missing or not inside the root (root '$root', Alpha '$alpha', Beta '$beta')"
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
# helpers of the write steps
# ---------------------------------------------------------------------------------------------

# content <label> <size> <char>: CONTENT = a file of size times char in the report dir, SHA = its SHA1
CONTENT=""; SHA=""
content() {
    CONTENT="$out/content-$1"
    head -c "$2" /dev/zero | tr '\0' "$3" > "$CONTENT"
    SHA="$(sha1_of "$CONTENT")"
}

# local_write <label> <description> <command...>: one local change in the domain, timed; check of its exit
local_write() {
    local label="$1" what="$2"
    shift 2
    run_timed "$T_WRITE" "$label" "$@"
    check "$what (exit $RC$([ "$RC" = 0 ] || printf ': %s' "$(head -1 "$out/$label.txt" | tr -d '\n')"))" "$([ "$RC" = 0 ]; echo $?)"
    [ "$RC" = 0 ]
}

# wait_server <seconds> <space> <path> <regex>: polls info until its reply matches regex (e.g. ' uploaded=<sha>$',
# '^ERROR command info: no ' for gone); WAITED_MS; LINE = the last reply
wait_server() {
    local deadline=$((SECONDS + $1)) space="$2" path="$3" regex="$4" t0
    t0="$(now_ms)"
    while :; do
        cmd_reply "info $space $path" "^(INFO space=$space |ERROR command info)" || { WAITED_MS=$(($(now_ms) - t0)); return 1; }
        WAITED_MS=$(($(now_ms) - t0))
        printf '%s\n' "$LINE" | grep -qE -- "$regex" && return 0
        [ "$SECONDS" -lt "$deadline" ] || return 1
        sleep 0.5
    done
}
GONE='^ERROR command info: no '

# server_entries <space> <dir> <label>: the server's directory, one entry a line (<d|f>/<size>/<sha1>/<uploaded>/<name>)
# in $out/<label>.entries; status 1 when the probe didn't list it
server_entries() {
    : > "$out/$3.entries"
    cmd_reply "list $1 $2" "^(LIST space=$1 |ERROR command list)" || return 1
    [ "${LINE#LIST }" != "$LINE" ] || return 1
    local entries="${LINE#* entries=}"
    [ -z "$entries" ] || printf '%s\n' "$entries" | tr '|' '\n' > "$out/$3.entries"
}
# entry_names <label>: the names of server_entries' entries
entry_names() { cut -d/ -f5- "$out/$1.entries" 2>/dev/null; }
# entry_with_bytes <label> <sha1> [except name]: the first file name whose uploaded or served bytes have that SHA1
entry_with_bytes() {
    awk -F/ -v sha="$2" -v except="${3:-}" '$1 == "f" { name = $0; sub(/^([^\/]*\/){4}/, "", name); if (name != except && ($3 == sha || $4 == sha)) { print name; exit } }' "$out/$1.entries" 2>/dev/null
}

# write_calls <mark> [regex]: the CREATE, MODIFY and DELETE events after mark (matching regex)
write_calls() { since "$1" '^(CREATE|MODIFY|DELETE) ' | grep -E -- "${2:-.}"; }
# failed_writes <mark>: those with an error; ExcludedFromSync is none (a .DS_Store or an Office lock file staying local)
failed_writes() { write_calls "$1" | grep -vE ' error=(None|ExcludedFromSync)$'; }

# settle <mark> <label>: waits T_SETTLE, then counts the write calls of a second, idle T_SETTLE window:
# IDLE_WRITES; checks that nothing failed since mark and nothing was retried while idle
IDLE_WRITES=0
settle() {
    local failed mark_idle
    sleep "$T_SETTLE"
    failed="$(failed_writes "$1" | head -5 | tr '\n' ';')"
    mark_idle="$(lines_of "$probe_out")"
    sleep "$T_SETTLE"
    IDLE_WRITES="$(write_calls "$mark_idle" | grep -c . | tr -d ' ')"
    check "$2: no write call failed${failed:+ (failed: $failed)}" "$([ -z "$failed" ]; echo $?)"
    check "$2: nothing pending, no write call in a ${T_SETTLE}s idle window ($IDLE_WRITES)" "$([ "$IDLE_WRITES" = 0 ]; echo $?)"
}

# watch_calls <mark> <regex> <seconds> <label>: watches the probe's events after mark for that long and time-stamps each
# line matching regex when the gate sees it (the probe prints no times; the gate looks every WATCH_POLL s):
# $out/<label>.times, one line per call, the ms since the watch began
watch_calls() {
    local mark="$1" regex="$2" deadline=$((SECONDS + $3)) times="$out/$4.times" t0 seen=0 n
    t0="$(now_ms)"
    : > "$times"
    while :; do
        n="$(count_since "$mark" "$regex")"
        while [ "$seen" -lt "$n" ]; do echo $(($(now_ms) - t0)) >> "$times"; seen=$((seen + 1)); done
        [ "$SECONDS" -lt "$deadline" ] || return 0
        sleep "$WATCH_POLL"
    done
}

# call_rate <times file>: RATE = what the times of watch_calls say; status 0 when at most QUOTA_MAX_PER_MIN calls fall in
# any minute and no interval is shorter than the one before it by more than QUOTA_JITTER_MS (ruling 6b)
RATE=""
call_rate() {
    RATE="$(awk -v max="$QUOTA_MAX_PER_MIN" -v jitter="$QUOTA_JITTER_MS" '
        { t[NR] = $1 }
        END {
            worst = 0
            for (i = 1; i <= NR; i++) { n = 0; for (j = i; j <= NR && t[j] - t[i] < 60000; j++) n++; if (n > worst) worst = n }
            gaps = ""; shrinking = ""
            for (i = 2; i <= NR; i++) {
                g = t[i] - t[i - 1]
                gaps = gaps (i > 2 ? " " : "") g
                if (i > 2 && g + jitter < prev) shrinking = shrinking " " prev "->" g
                prev = g
            }
            printf "%d call(s), at most %d in a minute (allowed %d), intervals (ms): %s", NR, worst, max, (gaps == "" ? "none" : gaps)
            if (shrinking != "") printf ", shrinking:%s", shrinking
            if (worst > max || shrinking != "") exit 1
            exit 0
        }' "$1")"
}

# server_ids <label>: "<name> <id>" of each entry of server_entries' <label> (in Alpha/l2) whose name has no blank (the
# probe's info takes none), in $out/<label>.ids
server_ids() {
    local name
    : > "$out/$1.ids"
    while IFS= read -r name; do
        case "$name" in ''|*[[:space:]]*) continue ;; esac
        server_info alpha "l2/$name" && printf '%s %s\n' "$name" "$(field "$LINE" id)" >> "$out/$1.ids"
    done < <(entry_names "$1")
}

# changed_entries <before> <after>: the entries of server_entries' <before> that <after> lacks (by type, size, served bytes
# and name), then the "<name> <id>" lines of server_ids' <before> that <after> lacks: items renamed, replaced or changed
changed_entries() {
    local strip='{ name = $0; sub(/^([^\/]*\/){4}/, "", name); print $1 "/" $2 "/" $3 "/" name }'
    awk -F/ "$strip" "$out/$2.entries" 2>/dev/null | sort > "$out/$2.cmp"
    awk -F/ "$strip" "$out/$1.entries" 2>/dev/null | sort | comm -23 - "$out/$2.cmp"
    sort "$out/$2.ids" 2>/dev/null > "$out/$2.ids.cmp"
    sort "$out/$1.ids" 2>/dev/null | comm -23 - "$out/$2.ids.cmp"
}

# materialized_has <path>: status 0 when the probe's materialized alpha lists path
materialized_has() {
    cmd_reply "materialized alpha" '^(MATERIALIZED_SET space=alpha |ERROR command materialized)' || return 2
    printf '%s\n' "${LINE#* paths=}" | tr '|' '\n' | grep -qxF -- "$1"
}
# wait_materialized <path> <yes|no> <seconds>: until materialized_has says so; WAITED_MS
wait_materialized() {
    local deadline=$((SECONDS + $3)) t0 has
    t0="$(now_ms)"
    while :; do
        materialized_has "$1"; has=$?
        WAITED_MS=$(($(now_ms) - t0))
        { [ "$2" = yes ] && [ "$has" = 0 ]; } || { [ "$2" = no ] && [ "$has" = 1 ]; } && return 0
        [ "$SECONDS" -lt "$deadline" ] || return 1
        sleep 1
    done
}

dataless() { ls -lO "$1" 2>/dev/null | grep -q dataless; }

# unlisted_folder <space> <dir>: a folder with inside.txt on the server, listed in the Space root, never enumerated
unlisted_folder() {
    local dir; dir="$alpha"; [ "$1" = beta ] && dir="$beta"
    cmd_reply "add $1 $2/" '^(CHANGED |ERROR command )' && [ "${LINE#CHANGED }" != "$LINE" ] || return 1
    cmd_reply "add $1 $2/inside.txt" '^(CHANGED |ERROR command )' && [ "${LINE#CHANGED }" != "$LINE" ] || return 1
    scan_space "$1" || return 1
    wait_ls "$dir" "$1-$2-listed" "$T_VISIBLE" "+$2"
}

# ---------------------------------------------------------------------------------------------
# step 2: the first access, and a folder of our own
# ---------------------------------------------------------------------------------------------

app_name="$("$PB" -c 'Print :CFBundleName' "$app/Contents/Info.plist" 2>/dev/null || basename "$app" .app)"
say ""
say ">>> If macOS asks whether ${TERM_PROGRAM:-this terminal} may access files in \"$(basename "$root")\" (from \"$app_name\"),"
say ">>> click Allow now. Step 2 waits up to ${T_FIRST_LS}s for it."
begin 2 "ls the domain root, the first access (${T_FIRST_LS}s); CONNECTED, HELLO; mkdir Alpha/l2 reaches the server"
step_ok=1
writable=0
l2="$alpha/l2"
run_timed "$T_FIRST_LS" ls-root ls -1A "$root"
check "ls root lists Alpha and Beta (exit $RC)" "$([ "$RC" = 0 ] && grep -qx 'Alpha' "$out/ls-root.txt" && grep -qx 'Beta' "$out/ls-root.txt"; echo $?)"
wait_line "$probe_out" '^CONNECTED$' "$T_CONNECT"; check "CONNECTED" $?
wait_line "$probe_out" '^HELLO version=' "$T_CONNECT"
check "HELLO ok=1: ${LINE:-none}" "$(case "$LINE" in (*" ok=1 "*) echo 0 ;; (*) echo 1 ;; esac)"
run_timed "$T_LS" ls-alpha ls -1A "$alpha"
mark2="$(lines_of "$probe_out")"
run_timed "$T_WRITE" mkdir-l2 mkdir "$l2"
note "mkdir Alpha/l2: exit $RC $(head -1 "$out/mkdir-l2.txt")"
if [ "$RC" = 0 ] && wait_server "$T_SYNC" alpha l2 ' type=dir '; then
    writable=1
    check "Alpha/l2 is on the server after ${WAITED_MS}ms" 0
else
    note "the domain refused or never uploaded the folder: $(write_calls "$mark2" | head -3 | tr '\n' ';')"
    check "Alpha/l2 reaches the server within ${T_SYNC}s (a read-only domain: this build lacks W4-A's writes)" 1
fi
if [ "$step_ok" = 1 ]; then result PASS "connected; Alpha/l2 on the server"; else result FAIL; fi

if [ "$writable" = 0 ]; then
    for s in 3 4 5 6 7 8; do begin "$s" "skipped"; result SKIP "the domain is not writable (step 2)"; done
else

# ---------------------------------------------------------------------------------------------
# step 3: create, edit, rename, move, delete (Q1)
# ---------------------------------------------------------------------------------------------

begin 3 "(Q1) create, edit, rename, move and delete from the shell reach the server; nothing pending after ${T_SETTLE}s"
step_ok=1
mark3="$(lines_of "$probe_out")"
t3="$(now_ms)"
content q1-create 1000 c
if local_write q1-create "create l2/new.txt (cp)" cp "$CONTENT" "$l2/new.txt"; then
    wait_server "$T_SYNC" alpha l2/new.txt " uploaded=$SHA\$"; check "create: on the server byte for byte after ${WAITED_MS}ms" $?
fi
content q1-edit 1500 e
if local_write q1-edit "edit l2/new.txt (cp over it)" cp "$CONTENT" "$l2/new.txt"; then
    wait_server "$T_SYNC" alpha l2/new.txt " uploaded=$SHA\$"; check "edit: the new bytes on the server after ${WAITED_MS}ms" $?
fi
edited_sha="$SHA"
if local_write q1-rename "rename to l2/renamed.txt" mv "$l2/new.txt" "$l2/renamed.txt"; then
    wait_server "$T_SYNC" alpha l2/renamed.txt " sha1=$edited_sha "; check "rename: l2/renamed.txt with the bytes after ${WAITED_MS}ms" $?
    wait_server "$T_SYNC" alpha l2/new.txt "$GONE"; check "rename: l2/new.txt is gone" $?
fi
if local_write q1-mkdir-sub "mkdir l2/sub" mkdir "$l2/sub" && local_write q1-move "move into l2/sub" mv "$l2/renamed.txt" "$l2/sub/"; then
    wait_server "$T_SYNC" alpha l2/sub/renamed.txt " sha1=$edited_sha "; check "move: l2/sub/renamed.txt after ${WAITED_MS}ms" $?
    wait_server "$T_SYNC" alpha l2/renamed.txt "$GONE"; check "move: l2/renamed.txt is gone" $?
fi
if local_write q1-rm "delete l2/sub/renamed.txt" rm "$l2/sub/renamed.txt"; then
    wait_server "$T_SYNC" alpha l2/sub/renamed.txt "$GONE"; check "delete: gone from the server after ${WAITED_MS}ms" $?
fi
content q1-inner 10 i
if local_write q1-inner "create l2/sub/inner.txt" cp "$CONTENT" "$l2/sub/inner.txt" \
    && wait_server "$T_SYNC" alpha l2/sub/inner.txt " uploaded=$SHA\$" \
    && local_write q1-rmdir "delete the folder l2/sub with its file (rm -r)" rm -r "$l2/sub"; then
    wait_server "$T_SYNC" alpha l2/sub "$GONE"; check "delete of a folder: l2/sub is gone from the server after ${WAITED_MS}ms" $?
fi
q1_ms=$(($(now_ms) - t3))
settle "$mark3" "create/edit/rename/move/delete"
note "write calls by reply: $(write_calls "$mark3" | awk '{print $1, $NF}' | sort | uniq -c | sed 's/^ *//' | tr '\n' ';')"
run_timed "$T_LS" q1-ls-l2 ls -1A "$l2"
check "Alpha/l2 is empty again locally (exit $RC: $(tr '\n' ' ' < "$out/q1-ls-l2.txt"))" "$([ "$RC" = 0 ] && [ ! -s "$out/q1-ls-l2.txt" ]; echo $?)"
ask Q1 "In Finder, Alpha/l2 and the domain root: does any item show a pending upload, an error badge or a cloud-with-arrow icon? (no = clean)"
if [ "$step_ok" = 1 ]; then
    answer Q1 "yes: create, edit, rename, move, delete of a file and a folder reached the server byte for byte in ${q1_ms}ms; no failed write, nothing pending after ${T_SETTLE}s"
    result PASS
else
    answer Q1 "NO: see step 3"
    result FAIL
fi

# ---------------------------------------------------------------------------------------------
# step 4: conflict (Q2)
# ---------------------------------------------------------------------------------------------

begin 4 "(Q2) a server edit nobody scanned, then a local edit: a conflict copy, the original converges, nothing is lost"
step_ok=1
content q2-base 200 a
local_write q2-create "create l2/conflict.txt" cp "$CONTENT" "$l2/conflict.txt" \
    && wait_server "$T_SYNC" alpha l2/conflict.txt " uploaded=$SHA\$"; check "l2/conflict.txt is on the server" $?
conflict_id="$(field "$LINE" id)"
mark4="$(lines_of "$probe_out")"
cmd_reply "edit alpha l2/conflict.txt 300 S" '^(CHANGED |ERROR command )'; check "the server's edit (no scan): $LINE" "$([ "${LINE#CHANGED }" != "$LINE" ]; echo $?)"
wait_server "$T_CMD" alpha l2/conflict.txt ' size=300 '
server_sha="$(field "$LINE" sha1)"
content q2-local 250 L
local_sha="$SHA"
local_write q2-edit "the local edit (cp over l2/conflict.txt)" cp "$CONTENT" "$l2/conflict.txt"
# the local bytes must end on the server under another name: the app's conflict copy, or the system's
deadline=$((SECONDS + T_SYNC)); copy=""
while [ -z "$copy" ] && [ "$SECONDS" -lt "$deadline" ]; do
    server_entries alpha l2 q2-l2 && copy="$(entry_with_bytes q2-l2 "$local_sha" conflict.txt)"
    [ -n "$copy" ] || sleep 1
done
attach "the server's Alpha/l2 after the conflict" "$out/q2-l2.entries"
check "the local bytes are on the server as \"${copy:-nothing}\"" "$([ -n "$copy" ]; echo $?)"
wait_server "$T_CMD" alpha l2/conflict.txt " sha1=$server_sha "; check "the server's conflict.txt is still the server's version" $?
modify_errors="$(write_calls "$mark4" "^MODIFY id=$conflict_id " | sed 's/.* error=//' | sort | uniq -c | sed 's/^ *//' | tr '\n' ' ')"
case "$modify_errors" in
    *VersionConflict*) conflict_mode="the system resolved it (VersionConflict on a failOnConflict modify)" ;;
    *None*) conflict_mode="the app uploaded the conflict copy (412, then the server's version with shouldFetchContent)" ;;
    *) conflict_mode="unknown (modifyItem replies: ${modify_errors:-none})" ;;
esac
note "modifyItem of conflict.txt: ${modify_errors:-none}: $conflict_mode"
deadline=$((SECONDS + T_VISIBLE)); converged=1
while [ "$SECONDS" -lt "$deadline" ]; do
    if cat_check "$l2/conflict.txt" "$server_sha" q2-cat-original; then converged=0; break; fi
    sleep 1
done
check "locally, conflict.txt converges to the server's version within ${T_VISIBLE}s" "$converged"
if [ -n "$copy" ]; then
    scan_space alpha >/dev/null
    if wait_ls "$l2" q2-ls-copy "$T_VISIBLE" "+$copy"; then
        cat_check "$l2/$copy" "$local_sha" q2-cat-copy
        check "locally, \"$copy\" has the local bytes (exit $RC)" $?
    else
        check "locally, \"$copy\" is listed within ${T_VISIBLE}s" 1
    fi
fi
if [ "$step_ok" = 1 ]; then
    answer Q2 "conflict copy \"$copy\" on the server with the local bytes, the original converged to the server's version, nothing lost; $conflict_mode"
    result PASS "$conflict_mode"
else
    answer Q2 "NOT clean: see step 4 ($conflict_mode)"
    result FAIL
fi

# ---------------------------------------------------------------------------------------------
# step 5: safe-save (Q3)
# ---------------------------------------------------------------------------------------------

begin 5 "(Q3, oCIS) safe-save: a temp file renamed over the document; TextEdit with --apps; no temp file left on the server"
step_ok=1
mark5="$(lines_of "$probe_out")"
content q3-doc 300 d
local_write q3-create "create l2/doc.txt" cp "$CONTENT" "$l2/doc.txt" && wait_server "$T_SYNC" alpha l2/doc.txt " uploaded=$SHA\$"
doc_id_before="$(field "$LINE" id)"
content q3-saved 400 s
saved_sha="$SHA"
# as NSDocument saves: the new version written next to it, then renamed over it
local_write q3-temp "write the new version to l2/.doc.txt.l2-save.tmp" cp "$CONTENT" "$l2/.doc.txt.l2-save.tmp" \
    && local_write q3-rename "rename it over l2/doc.txt (mv -f)" mv -f "$l2/.doc.txt.l2-save.tmp" "$l2/doc.txt"
wait_server "$T_SYNC" alpha l2/doc.txt " sha1=$saved_sha "; check "the saved version is on the server after ${WAITED_MS}ms" $?
note "doc.txt's server id: before $doc_id_before, after $(field "$LINE" id) ($([ "$(field "$LINE" id)" = "$doc_id_before" ] && echo kept || echo 'a new item'))"
textedit=""
if [ "$with_apps" = 1 ]; then
    content q3-textedit 64 t
    local_write q3-te-create "create l2/textedit.txt" cp "$CONTENT" "$l2/textedit.txt" && wait_server "$T_SYNC" alpha l2/textedit.txt " uploaded=$SHA\$"
    run_timed "$T_APP" q3-textedit osascript -e 'on run argv' -e 'tell application "TextEdit"' -e 'set d to open POSIX file (item 1 of argv)' \
        -e 'set text of d to (item 2 of argv)' -e 'save d' -e 'close d saving no' -e 'end tell' -e 'end run' "$l2/textedit.txt" "$(printf 'T%.0s' $(seq 1 80))"
    check "TextEdit opened, saved and closed l2/textedit.txt (exit $RC: $(head -1 "$out/q3-textedit.txt"))" "$([ "$RC" = 0 ]; echo $?)"
    te_sha="$(sha1_of "$l2/textedit.txt")"
    wait_server "$T_SYNC" alpha l2/textedit.txt " uploaded=$te_sha\$"; check "TextEdit's bytes are on the server after ${WAITED_MS}ms" $?
    textedit="; TextEdit: $([ "$RC" = 0 ] && echo saved || echo FAILED)"
else
    note "TextEdit: SKIP (run with --apps to save a document with TextEdit)"
fi
# the gate's own saves settle first: what a user does while asked is not counted
settle "$mark5" "safe-save"
mark5b="$(lines_of "$probe_out")"
ask Q3 "If Pages, Numbers, Keynote or Word is installed: save a new document into \"$l2\" with it, edit and save it once more, close it, then answer (which app? any error?)"
if [ "$interactive" = 1 ]; then
    sleep "$T_SETTLE"
    note "write calls while asked: $(write_calls "$mark5b" | awk '{print $1, $NF}' | sort | uniq -c | sed 's/^ *//' | tr '\n' ';')"
fi
server_entries alpha l2 q3-l2
attach "the server's Alpha/l2 after the safe-saves" "$out/q3-l2.entries"
temps="$(entry_names q3-l2 | grep -E -- "$TEMP_NAMES" | tr '\n' ';')"
check "no temp file on the server${temps:+: $temps}" "$([ -z "$temps" ]; echo $?)"
if [ "$step_ok" = 1 ]; then
    answer Q3 "fake server: the temp-file save round-tripped, no temp file left on the server$textedit; repeat by hand against oCIS (see By hand)"
    result PASS
else
    answer Q3 "NOT clean on the fake server: see step 5"
    result FAIL
fi

# ---------------------------------------------------------------------------------------------
# step 6: collision, excluded names, quota (Q4)
# ---------------------------------------------------------------------------------------------

begin 6 "(Q4) a name collision on create: the server's file stays as it is, the local one takes another name; .DS_Store stays local; a full quota (507) surfaces and doesn't loop"
step_ok=1
mark6="$(lines_of "$probe_out")"
cmd_reply "add alpha l2/clash.txt 100 s" '^(CHANGED |ERROR command )'; check "the server gets l2/clash.txt first (no scan): $LINE" "$([ "${LINE#CHANGED }" != "$LINE" ]; echo $?)"
server_clash_sha="$(content q4-server 100 s; echo "$SHA")"
# what the server has before the local create: none of it may change name, id or bytes (ruling 6a)
server_entries alpha l2 q4-before; server_ids q4-before
content q4-local 120 k
local_clash_sha="$SHA"
local_write q4-create "create l2/clash.txt locally (other bytes)" cp "$CONTENT" "$l2/clash.txt"
deadline=$((SECONDS + T_SYNC)); renamed=""
while [ -z "$renamed" ] && [ "$SECONDS" -lt "$deadline" ]; do
    server_entries alpha l2 q4-l2 && renamed="$(entry_with_bytes q4-l2 "$local_clash_sha" clash.txt)"
    [ -n "$renamed" ] || sleep 1
done
wait_server "$T_CMD" alpha l2/clash.txt " sha1=$server_clash_sha "; check "the server's clash.txt keeps its bytes" $?
check "the local clash.txt reached the server under another name: \"${renamed:-nothing}\"" "$([ -n "$renamed" ]; echo $?)"
server_entries alpha l2 q4-after; server_ids q4-after
changed="$(changed_entries q4-before q4-after | tr '\n' ';')"
check "no server item other than the new one changed name, id or bytes${changed:+ (changed: $changed)}" "$([ -z "$changed" ]; echo $?)"
added=$(($(lines_of "$out/q4-after.entries") - $(lines_of "$out/q4-before.entries")))
check "one new item on the server ($added)" "$([ "$added" = 1 ]; echo $?)"
collisions="$(write_calls "$mark6" ' error=FilenameCollision$' | grep -c . | tr -d ' ')"
check "no write call answered FilenameCollision ($collisions)" "$([ "$collisions" = 0 ]; echo $?)"
note "createItem replies for clash.txt: $(write_calls "$mark6" '^CREATE .* name=clash\.txt ' | sed 's/.* error=//' | sort | uniq -c | sed 's/^ *//' | tr '\n' ' ')"
if [ -n "$renamed" ]; then
    # the system renamed the local file to the name of the reply, and learnt the server's file after it
    wait_ls "$l2" q4-ls "$T_VISIBLE" +clash.txt "+$renamed"; check "locally: clash.txt and \"$renamed\" are listed (${WAITED_MS}ms)" $?
    cat_check "$l2/clash.txt" "$server_clash_sha" q4-cat-server; check "locally: clash.txt has the server's bytes (exit $RC)" $?
    cat_check "$l2/$renamed" "$local_clash_sha" q4-cat-local; check "locally: \"$renamed\" has the local bytes (exit $RC)" $?
fi

mark6b="$(lines_of "$probe_out")"
content q4-dsstore 64 x
local_write q4-dsstore "create l2/.DS_Store" cp "$CONTENT" "$l2/.DS_Store"
content q4-quota 100 q
# only the PUT, as a full quota does: the listing before it is answered as usual
cmd_reply "fail alpha l2/quota.bin 507 PUT" '^(FAIL |ERROR command )'; check "the server answers 507 to a PUT of l2/quota.bin: $LINE" "$([ "${LINE#FAIL }" != "$LINE" ]; echo $?)"
local_write q4-quota "create l2/quota.bin" cp "$CONTENT" "$l2/quota.bin"
# ruling 6b: the system retries a refused upload by itself; its calls, time-stamped as they arrive, for a minute
watch_calls "$mark6b" '^CREATE .* name=quota\.bin ' "$T_QUOTA_WATCH" q4-quota
ds_calls="$(write_calls "$mark6b" '^CREATE .* name=\.DS_Store ')"
note ".DS_Store: $(printf '%s\n' "$ds_calls" | grep -c . | tr -d ' ') createItem call(s): $(printf '%s\n' "$ds_calls" | sed 's/.* error=//' | tr '\n' ' ') (none: the system kept it local by itself)"
wait_server "$T_CMD" alpha l2/.DS_Store "$GONE"; check ".DS_Store is not on the server" $?
check ".DS_Store is still there locally" "$([ -f "$l2/.DS_Store" ]; echo $?)"
check ".DS_Store: no retry loop (at most $LOOP_THRESHOLD createItem calls)" "$([ "$(printf '%s\n' "$ds_calls" | grep -c .)" -le "$LOOP_THRESHOLD" ]; echo $?)"
quota_calls="$(write_calls "$mark6b" '^CREATE .* name=quota\.bin ')"
check "quota.bin: createItem answered InsufficientQuota ($(printf '%s\n' "$quota_calls" | sed 's/.* error=//' | tr '\n' ' '))" \
    "$(printf '%s\n' "$quota_calls" | grep -q ' error=InsufficientQuota$'; echo $?)"
call_rate "$out/q4-quota.times"; check "quota.bin: no retry loop: $RATE" $?
wait_server "$T_CMD" alpha l2/quota.bin "$GONE"; check "quota.bin is not on the server" $?
check "quota.bin is still there locally" "$([ -f "$l2/quota.bin" ]; echo $?)"
ask Q4 "In Finder, \"$l2/quota.bin\": what does it show (an error badge, a message about the quota)?"
cmd_reply "fail alpha l2/quota.bin off" '^(FAIL |ERROR command )'
quota_sha="$(sha1_of "$out/content-q4-quota")"
if wait_server "$T_SYNC" alpha l2/quota.bin " uploaded=$quota_sha\$"; then quota_retry="uploaded ${WAITED_MS}ms after the quota was lifted"
else quota_retry="not uploaded within ${T_SYNC}s after the quota was lifted (the system waits for a signal or a change)"; fi
note "quota.bin: $quota_retry"
if [ "$step_ok" = 1 ]; then
    answer Q4 "collision: the server's file kept as it was, the local file as \"$renamed\", no FilenameCollision; .DS_Store stays local ($(printf '%s\n' "$ds_calls" | grep -c . | tr -d ' ') calls); quota: InsufficientQuota, no loop ($RATE), $quota_retry"
    result PASS
else
    answer Q4 "NOT clean: see step 6"
    result FAIL
fi

# ---------------------------------------------------------------------------------------------
# step 7: deletion of a remotely changed file (Q5)
# ---------------------------------------------------------------------------------------------

begin 7 "(Q5) a deletion that reaches the backend after a scan saw a newer server version: rejected, the server version reappears"
step_ok=1
content q5-keep 100 k
local_write q5-create "create l2/keep.txt" cp "$CONTENT" "$l2/keep.txt" && wait_server "$T_SYNC" alpha l2/keep.txt " uploaded=$SHA\$"
keep_id="$(field "$LINE" id)"
mark7="$(lines_of "$probe_out")"
cmd_reply "hold delete $T_HOLD_MS" '^(HOLD |ERROR command )'; check "the probe holds deletions for ${T_HOLD_MS}ms: $LINE" "$([ "${LINE#HOLD }" != "$LINE" ]; echo $?)"
local_write q5-rm "rm l2/keep.txt" rm "$l2/keep.txt"
if wait_line "$probe_out" "^HELD call=delete id=$keep_id " "$T_SYNC" "$mark7"; then
    check "the deletion is held: $LINE" 0
    cmd_reply "edit alpha l2/keep.txt 200 R" '^(CHANGED |ERROR command )'; check "meanwhile the server changes keep.txt: $LINE" "$([ "${LINE#CHANGED }" != "$LINE" ]; echo $?)"
    scan_space alpha; check "and a scan sees it" $?
    wait_line "$probe_out" "^DELETE id=$keep_id " $((T_HOLD_MS / 1000 + T_CMD)) "$mark7"
    delete_line="$LINE"
    check "the deletion is rejected: ${delete_line:-no DELETE}" "$(case "$delete_line" in (*" error=DeletionRejected") echo 0 ;; (*) echo 1 ;; esac)"
else
    delete_line=""
    check "the deletion reaches the probe within ${T_SYNC}s" 1
fi
cmd_reply "hold delete 0" '^(HOLD |ERROR command )'
server_keep_sha="$(content q5-server 200 R; echo "$SHA")"
wait_server "$T_CMD" alpha l2/keep.txt " sha1=$server_keep_sha "; check "the server still has keep.txt, its version" $?
if wait_ls "$l2" q5-ls "$T_VISIBLE" +keep.txt; then
    cat_check "$l2/keep.txt" "$server_keep_sha" q5-cat
    check "keep.txt reappeared locally with the server's version (exit $RC, ${WAITED_MS}ms)" $?
else
    check "keep.txt reappears locally within ${T_VISIBLE}s" 1
fi
if [ "$step_ok" = 1 ]; then
    answer Q5 "yes: DeletionRejected, the server kept its version and it reappeared locally"
    result PASS
else
    answer Q5 "NO: ${delete_line:-no DELETE}; see step 7"
    result FAIL
fi

# ---------------------------------------------------------------------------------------------
# step 8: xattrs and Finder tags on a writable file (Q6)
# ---------------------------------------------------------------------------------------------

begin 8 "(Q6) an xattr and a Finder tag on a writable file: kept? modifyItem calls and fields? a retry loop?"
step_ok=1
content q6-tags 50 g
local_write q6-create "create l2/tags.txt" cp "$CONTENT" "$l2/tags.txt" && wait_server "$T_SYNC" alpha l2/tags.txt " uploaded=$SHA\$"
tags_id="$(field "$LINE" id)"
mark8="$(lines_of "$probe_out")"
run_timed "$T_WRITE" q6-xattr xattr -w org.owncloud.l2 l2-probe "$l2/tags.txt"; xattr_rc="$RC"
cat > "$out/q6-tags.xml" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><array><string>L2
6</string></array></plist>
EOF
tag_rc=1
if plutil -convert binary1 -o "$out/q6-tags.bin" "$out/q6-tags.xml" >/dev/null 2>&1; then
    run_timed "$T_WRITE" q6-tag xattr -wx com.apple.metadata:_kMDItemUserTags "$(xxd -p "$out/q6-tags.bin" | tr -d '\n')" "$l2/tags.txt"
    tag_rc="$RC"
fi
note "xattr: exit $xattr_rc; Finder tag: exit $tag_rc"
sleep "$T_SETTLE"
xattr -l "$l2/tags.txt" > "$out/q6-xattr-after.txt" 2>&1
kept_x=no; grep -q 'org.owncloud.l2' "$out/q6-xattr-after.txt" && kept_x=yes
kept_t=no; grep -q '_kMDItemUserTags' "$out/q6-xattr-after.txt" && kept_t=yes
modifies="$(since "$mark8" "^MODIFY id=$tags_id ")"
modify_count="$(printf '%s\n' "$modifies" | grep -c . | tr -d ' ')"
fields="$(printf '%s\n' "$modifies" | sed -n 's/.* fields=\([0-9a-f]*\) .*/\1/p' | sort | uniq -c | sed 's/^ *//' | tr '\n' ' ')"
mark8b="$(lines_of "$probe_out")"
sleep "$T_SETTLE"
idle="$(since "$mark8b" "^(MODIFY id=$tags_id |ITEM id=$tags_id )" | grep -c . | tr -d ' ')"
check "no retry loop: at most $LOOP_THRESHOLD modifyItem/item(for:) calls for the file while idle ($idle)" "$([ "$idle" -le "$LOOP_THRESHOLD" ]; echo $?)"
note "modifyItem calls that reached the backend: $modify_count, fields (hex, NSFileProviderItemFields): ${fields:-none}"
server_info alpha l2/tags.txt; note "the server after the writes: $LINE"
answer Q6 "xattr set: exit $xattr_rc, kept: $kept_x; tag set: exit $tag_rc, kept: $kept_t; modifyItem calls: $modify_count (fields ${fields:-none}); $idle calls while idle ($([ "$idle" -le "$LOOP_THRESHOLD" ] && echo 'no loop' || echo 'RETRY LOOP')): an unstored field must be persisted only if it was lost or looped"
if [ "$step_ok" = 1 ]; then result INFO "xattr kept: $kept_x, tag kept: $kept_t, $modify_count modifyItem calls"; else result FAIL; fi

fi # writable

# ---------------------------------------------------------------------------------------------
# step 9: eviction, download, the materialised set (Q7)
# ---------------------------------------------------------------------------------------------

begin 9 "(Q7) evict a downloaded file with the probe (NSFileProviderManager), then cat: fetched again; materialized follows"
step_ok=1
target="$alpha/docs/report.txt"
run_timed "$T_LS" q7-ls-docs ls -1A "$alpha/docs"
server_info alpha docs/report.txt; report_sha="$(field "$LINE" sha1)"
cat_check "$target" "$report_sha" q7-cat-first; check "cat docs/report.txt: downloaded (exit $RC)" $?
wait_materialized docs/report.txt yes "$T_MATERIALIZED"; check "materialized lists docs/report.txt after ${WAITED_MS}ms" $?
fetches_before="$(grep -cE '^FETCH id=' "$probe_out" | tr -d ' ')"
cmd_reply "evict alpha docs/report.txt" '^(EVICT space=alpha |ERROR command evict)' "$T_EVICT"
check "the probe's evict: ${LINE:-no reply}" "$(case "$LINE" in (*" error=None "*) echo 0 ;; (*) echo 1 ;; esac)"
deadline=$((SECONDS + 10))
while ! dataless "$target" && [ "$SECONDS" -lt "$deadline" ]; do sleep 0.5; done
note "after: $(ls -lO "$target" 2>&1)"
dataless "$target"; check "docs/report.txt is dataless" $?
wait_materialized docs/report.txt no "$T_MATERIALIZED"; check "materialized no longer lists it, after ${WAITED_MS}ms" $?
cat_check "$target" "$report_sha" q7-cat-again; check "cat after the eviction: the bytes again (exit $RC)" $?
check "a new FETCH ($fetches_before -> $(grep -cE '^FETCH id=' "$probe_out" | tr -d ' '))" "$([ "$(grep -cE '^FETCH id=' "$probe_out")" -gt "$fetches_before" ]; echo $?)"
wait_materialized docs/report.txt yes "$T_MATERIALIZED"; check "materialized lists it again after ${WAITED_MS}ms" $?
# the client's own download request (Vfs pinning in Wave 5 uses it)
notes="$alpha/docs/notes.txt"
mark9="$(lines_of "$probe_out")"
cmd_reply "download alpha docs/notes.txt" '^(DOWNLOAD space=alpha |ERROR command download)'
notes_id="$(field "$LINE" id)"
if [ -n "$notes_id" ] && wait_line "$probe_out" "^FETCHED id=$notes_id " "$T_CAT" "$mark9"; then
    download_note="requestDownload fetched it ($LINE)"
else
    download_note="requestDownload: no fetch within ${T_CAT}s (${LINE:-no reply})"
fi
note "docs/notes.txt: $download_note; now $(dataless "$notes" && echo dataless || echo downloaded)"
if [ "$step_ok" = 1 ]; then
    answer Q7 "yes: evicted through NSFileProviderManager (probe evict), re-fetched on cat with the same bytes; materialized followed both; $download_note"
    result PASS
else
    answer Q7 "NOT clean: see step 9"
    result FAIL
fi

# ---------------------------------------------------------------------------------------------
# step 10: the pin action (Q8)
# ---------------------------------------------------------------------------------------------

begin 10 "(Q8) the pin actions and the pinned badge in the installed extension; the probe's pin replies cleanly"
step_ok=1
target="$alpha/docs/report.txt"
ext_plist="$appex/Contents/Info.plist"
ext_id="$("$PB" -c 'Print :CFBundleIdentifier' "$ext_plist" 2>/dev/null)"
for i in 0 1; do
    action_id="$("$PB" -c "Print :NSExtension:NSExtensionFileProviderActions:$i:NSExtensionFileProviderActionIdentifier" "$ext_plist" 2>/dev/null)"
    action_name="$("$PB" -c "Print :NSExtension:NSExtensionFileProviderActions:$i:NSExtensionFileProviderActionName" "$ext_plist" 2>/dev/null)"
    action_rule="$("$PB" -c "Print :NSExtension:NSExtensionFileProviderActions:$i:NSExtensionFileProviderActionActivationRule" "$ext_plist" 2>/dev/null)"
    note "action $i: $action_id \"$action_name\" when $action_rule"
done
actions="$("$PB" -c 'Print :NSExtension:NSExtensionFileProviderActions' "$ext_plist" 2>/dev/null)"
check "the extension declares $PIN_ACTION" "$(printf '%s\n' "$actions" | grep -qF "= $PIN_ACTION"; echo $?)"
check "the extension declares $UNPIN_ACTION" "$(printf '%s\n' "$actions" | grep -qF "= $UNPIN_ACTION"; echo $?)"
check "the activation rules read userInfo.pinned" "$(printf '%s\n' "$actions" | grep -c 'userInfo.pinned' | grep -qx 2; echo $?)"
badge="$("$PB" -c 'Print :NSExtension:NSFileProviderDecorations:0:Identifier' "$ext_plist" 2>/dev/null)"
check "the pinned badge is $ext_id.pinned ($badge)" "$([ -n "$ext_id" ] && [ "$badge" = "$ext_id.pinned" ]; echo $?)"
mark10="$(lines_of "$probe_out")"
cmd_reply "pin alpha docs/report.txt" '^(PIN space=alpha |ERROR command pin)'
pin_line="$LINE"
pin_error="$(field "$pin_line" error)"
case "$pin_error" in
    Unsupported|NotPermitted) check "pin replies cleanly while unsupported: $pin_error" 0; pin_state="not supported yet ($pin_error)" ;;
    None) check "pin succeeded" 0; pin_state="pinned" ;;
    *) check "pin replies: ${pin_line:-nothing}" 1; pin_state="${pin_line:-no reply}" ;;
esac
cmd_reply "unpin alpha docs/report.txt" '^(UNPIN space=alpha |ERROR command unpin)'
note "unpin: $LINE"
ask Q8 "In Finder, right-click \"$target\": is \"Always Keep Downloaded\" in the menu? Choose it: what does Finder show? (the probe logs the extension's ACTION)"
note "the extension's actions: $(since "$mark10" '^ACTION ' | tr '\n' ';')"
if [ "$step_ok" = 1 ]; then
    answer Q8 "declared ($PIN_ACTION, $UNPIN_ACTION, badge $badge); the backend: $pin_state; actions from Finder: $(since "$mark10" '^ACTION ' | sed 's/.* error=/error=/' | tr '\n' ' ')"
    result PASS "$pin_state"
else
    answer Q8 "NOT clean: see step 10"
    result FAIL
fi

# ---------------------------------------------------------------------------------------------
# step 11: sign-out and sign-in (Q9)
# ---------------------------------------------------------------------------------------------

begin 11 "(Q9) signout: disconnected, requests fail fast; online: reconnected and recovered without action"
step_ok=1
if unlisted_folder alpha l2-out; then
    check "Alpha/l2-out is listed in Alpha (not enumerated itself)" 0
    mark11="$(lines_of "$probe_out")"
    cmd_reply signout '^HOST_STATE space=alpha state=SignedOut$'; check "signout" $?
    wait_line "$probe_out" '^DISCONNECT_DOMAIN ' "$T_CMD" "$mark11"
    signout_line="$LINE"
    check "the domain is disconnected: ${signout_line:-no DISCONNECT_DOMAIN}" "$([ -n "$signout_line" ]; echo $?)"
    t0="$(now_ms)"
    run_timed "$T_LS" q9-ls-out ls -1A "$alpha/l2-out"
    out_ms=$(($(now_ms) - t0)); out_rc="$RC"
    note "ls Alpha/l2-out while signed out: exit $out_rc in ${out_ms}ms: $(head -1 "$out/q9-ls-out.txt")"
    check "no hang while signed out (${out_ms}ms < ${T_LS}s)" "$([ "$out_rc" != 124 ]; echo $?)"
    note "the backend: $(since "$mark11" '^(ENUMERATED|ITEM) ' | grep -v ' error=None ' | tail -2 | tr '\n' ';')"
    ask Q9 "Finder, the domain \"$(basename "$root")\": what does it show while signed out (\"${signout_line#*reason=}\"?)"
    mark11b="$(lines_of "$probe_out")"
    cmd_reply online '^HOST_STATE space=alpha state=Online$'; check "online" $?
    wait_line "$probe_out" '^RECONNECT_DOMAIN$' "$T_CMD" "$mark11b"; check "the domain was reconnected" $?
    wait_line "$probe_out" '^ERROR_RESOLVED code=NotAuthenticated$' "$T_CMD" "$mark11b"; check "NotAuthenticated was resolved" $?
    if wait_ls "$alpha/l2-out" q9-ls-online "$T_VISIBLE" +inside.txt; then
        check "ls Alpha/l2-out lists inside.txt ${WAITED_MS}ms after online, without action" 0
    else
        check "ls Alpha/l2-out lists inside.txt within ${T_VISIBLE}s after online" 1
    fi
else
    check "Alpha/l2-out is listed after its scan" 1
fi
if [ "$step_ok" = 1 ]; then
    answer Q9 "signed out: ${signout_line:-?}; an unlisted folder failed in ${out_ms}ms (exit $out_rc); online: reconnected, NotAuthenticated resolved, recovered without action"
    result PASS
else
    answer Q9 "NOT clean: see step 11"
    result FAIL
fi

# ---------------------------------------------------------------------------------------------
# step 12: pause one Space (Q10)
# ---------------------------------------------------------------------------------------------

begin 12 "(Q10) pause Alpha: Beta stays usable, the domain stays connected; online: Alpha lists"
step_ok=1
if unlisted_folder alpha l2-pause && unlisted_folder beta l2-pause; then
    mark12="$(lines_of "$probe_out")"
    cmd_reply "pause alpha" '^HOST_STATE space=alpha state=Paused$'; check "pause alpha" $?
    if wait_ls "$beta/l2-pause" q10-ls-beta "$T_VISIBLE" +inside.txt; then check "Beta/l2-pause lists inside.txt while Alpha is paused (${WAITED_MS}ms)" 0
    else check "Beta/l2-pause lists inside.txt while Alpha is paused" 1; fi
    t0="$(now_ms)"
    run_timed "$T_LS" q10-ls-alpha ls -1A "$alpha/l2-pause"
    note "ls Alpha/l2-pause while paused: exit $RC in $(($(now_ms) - t0))ms: $(head -1 "$out/q10-ls-alpha.txt")"
    check "no hang in the paused Space" "$([ "$RC" != 124 ]; echo $?)"
    check "the domain stayed connected (no DISCONNECT_DOMAIN)" "$(since "$mark12" '^DISCONNECT_DOMAIN ' | grep -q .; [ $? = 1 ]; echo $?)"
    cmd_reply "online alpha" '^HOST_STATE space=alpha state=Online$'; check "online alpha" $?
    if wait_ls "$alpha/l2-pause" q10-ls-alpha-online "$T_VISIBLE" +inside.txt; then check "Alpha/l2-pause lists inside.txt ${WAITED_MS}ms after online" 0
    else check "Alpha/l2-pause lists inside.txt within ${T_VISIBLE}s after online" 1; fi
else
    check "Alpha/l2-pause and Beta/l2-pause are listed after their scans" 1
fi
if [ "$step_ok" = 1 ]; then
    answer Q10 "yes: Beta usable while Alpha paused, the domain stayed connected, Alpha recovered after online"
    result PASS
else
    answer Q10 "NO: see step 12"
    result FAIL
fi

# ---------------------------------------------------------------------------------------------
# step 13: the provider switched off in System Settings (Q11)
# ---------------------------------------------------------------------------------------------

begin 13 "(Q11) the provider switched off in System Settings (by hand): DisabledByUser; switched on: it recovers"
if [ "$interactive" = 0 ]; then
    answer Q11 "OBSERVE (not asked, not interactive): switch the provider off and on in System Settings while the probe runs; the probe prints DOMAIN_USER_DISABLED, SPACE_STATE ... state=DisabledByUser, then DOMAIN_USER_ENABLED"
    result OBSERVE "needs the user to switch the provider off and on"
else
    step_ok=1
    provider_name="$(basename "$app" .app)"
    mark13="$(lines_of "$probe_out")"
    say ">>> System Settings > General > Login Items & Extensions > File Providers: switch \"$provider_name\" OFF now."
    if wait_line "$probe_out" '^DOMAIN_USER_DISABLED$' "$T_PROMPT" "$mark13"; then
        check "DOMAIN_USER_DISABLED" 0
        wait_line "$probe_out" '^SPACE_STATE space=.* state=DisabledByUser ' "$T_CMD" "$mark13"; check "the Spaces report DisabledByUser: ${LINE:-none}" $?
        ask Q11 "What does Finder show for \"$(basename "$root")\" now?"
        mark13b="$(lines_of "$probe_out")"
        say ">>> Switch \"$provider_name\" ON again now."
        wait_line "$probe_out" '^DOMAIN_USER_ENABLED$' "$T_PROMPT" "$mark13b"; check "DOMAIN_USER_ENABLED" $?
        wait_line "$probe_out" '^RECONNECT_DOMAIN$' "$T_CMD" "$mark13b"; check "the domain was reconnected" $?
        run_timed "$T_LS" q11-ls-docs ls -1A "$alpha/docs"
        check "ls Alpha/docs works again (exit $RC)" "$([ "$RC" = 0 ] && grep -qx report.txt "$out/q11-ls-docs.txt"; echo $?)"
    else
        check "DOMAIN_USER_DISABLED within ${T_PROMPT}s" 1
    fi
    if [ "$step_ok" = 1 ]; then answer Q11 "DisabledByUser reported; switched on: reconnected and listing again"; result PASS
    else answer Q11 "NOT clean: see step 13"; result FAIL; fi
fi

# ---------------------------------------------------------------------------------------------
# step 14: performance (Q13)
# ---------------------------------------------------------------------------------------------

begin 14 "(Q13) the 5,000-entry folder and $MANY_UPLOADS small uploads: wall time and the probe's main-thread stall"
step_ok=1
cmd_reply stall '^STALL ' >/dev/null
t0="$(now_ms)"
run_timed "$T_BIG_LS" q13-ls-big ls -1A "$alpha/big"
big_ms=$(($(now_ms) - t0)); big_rc="$RC"
big_count="$(grep -c . "$out/q13-ls-big.txt" | tr -d ' ')"
cmd_reply stall '^STALL '; big_stall="$(field "$LINE" max_gap_ms)"
check "ls Alpha/big lists $BIG_ENTRIES entries (exit $big_rc, $big_count, ${big_ms}ms, stall ${big_stall:-?}ms)" "$([ "$big_rc" = 0 ] && [ "$big_count" = "$BIG_ENTRIES" ]; echo $?)"
many_note="not run (the domain is not writable)"
if [ "$writable" = 1 ]; then
    many="$l2/many"
    content q13-small 64 m
    if local_write q13-mkdir "mkdir l2/many" mkdir "$many" && wait_server "$T_SYNC" alpha l2/many ' type=dir '; then
        cmd_reply stall '^STALL ' >/dev/null
        mark14="$(lines_of "$probe_out")"
        t0="$(now_ms)"
        run_timed "$T_MANY" q13-cp sh -c 'i=0; while [ $i -lt "$3" ]; do cp "$1" "$2/f$i.txt" || exit 1; i=$((i + 1)); done' sh "$CONTENT" "$many" "$MANY_UPLOADS"
        cp_ms=$(($(now_ms) - t0))
        check "$MANY_UPLOADS files written locally in ${cp_ms}ms (exit $RC)" "$([ "$RC" = 0 ]; echo $?)"
        deadline=$((SECONDS + T_MANY)); uploaded=0
        while [ "$SECONDS" -lt "$deadline" ]; do
            uploaded="$(since "$mark14" '^CREATE .* error=None$' | grep -c . | tr -d ' ')"
            [ "$uploaded" -ge "$MANY_UPLOADS" ] && break
            sleep 1
        done
        many_ms=$(($(now_ms) - t0))
        cmd_reply stall '^STALL '; many_stall="$(field "$LINE" max_gap_ms)"
        server_entries alpha l2/many q13-many
        on_server="$(grep -c "/$SHA/" "$out/q13-many.entries" | tr -d ' ')"
        check "$MANY_UPLOADS uploads reached the server ($on_server with the bytes, $uploaded createItem replies) in ${many_ms}ms" "$([ "$on_server" = "$MANY_UPLOADS" ]; echo $?)"
        many_note="$MANY_UPLOADS uploads in ${many_ms}ms wall, main-thread stall max ${many_stall:-?}ms"
    fi
fi
answer Q13 "5,000-entry folder: ls ${big_ms}ms, stall ${big_stall:-?}ms; $many_note"
if [ "$step_ok" = 1 ]; then result INFO "5,000 entries ${big_ms}ms (stall ${big_stall:-?}ms); $many_note"; else result FAIL; fi

# ---------------------------------------------------------------------------------------------
# step 15: quit; the Settings name (Q14)
# ---------------------------------------------------------------------------------------------

begin 15 "(Q14) quit the probe: the \"not running\" text in Finder; the provider's name in System Settings"
step_ok=1
mark15="$(lines_of "$probe_out")"
out15="$probe_out"
quit_probe; check "the probe exits 0 on quit within ${T_EXIT}s" $?
reason_line="$(tail -n +"$((mark15 + 1))" "$out15" | grep -m1 '^DISCONNECT_DOMAIN ')"
check "the domain was disconnected temporarily: ${reason_line:-no DISCONNECT_DOMAIN}" "$(case "$reason_line" in (*temporary=1*) echo 0 ;; (*) echo 1 ;; esac)"
bundle_name="$("$PB" -c 'Print :CFBundleName' "$app/Contents/Info.plist" 2>/dev/null)"
note "CFBundleName '$bundle_name', CFBundleDisplayName '$("$PB" -c 'Print :CFBundleDisplayName' "$app/Contents/Info.plist" 2>/dev/null)', app file name '$(basename "$app" .app)'"
ask Q14 "Finder, the domain \"$(basename "$root")\": does it show \"${reason_line#*reason=}\"? What exactly?"
ask Q14 "System Settings > General > Login Items & Extensions > File Providers: what name is listed for this app? (CFBundleName '$bundle_name')"
if [ "$step_ok" = 1 ]; then result INFO "disconnected with \"${reason_line#*reason=}\"; see Q14"; else result FAIL; fi

# ---------------------------------------------------------------------------------------------
# step 16: mode switch (Q12, oCIS)
# ---------------------------------------------------------------------------------------------

begin 16 "(Q12, oCIS) mode switch both ways on a real account: by hand with the app (see By hand)"
answer Q12 "OBSERVE: not drivable through the probe (it needs the app's folders, W4-E); by hand against oCIS, see \"By hand against oCIS\""
result OBSERVE "by hand against oCIS"

fi # the probe was ready

# ---------------------------------------------------------------------------------------------
# step 17: removal
# ---------------------------------------------------------------------------------------------

begin 17 "stop the probe, remove the domain, the CloudStorage dir is gone"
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
