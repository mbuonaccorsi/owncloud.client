#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 ownCloud GmbH
#
# Live Gate L0 of the macOS File Provider work: a real domain, served by owncloud-fpprobe
# --static (test/fileprovider/probe) from an installed, branded, signed development build.
#
# Usage: live_gate_l0.sh [--dry-run] [--out <dir>] <app bundle>
#   <app bundle>  the installed dev build, e.g. /Applications/owncloud-dev.app: built with
#                 BUILD_FILE_PROVIDER=ON (and BUILD_TESTING, for the probe), signed by the
#                 mac_sign_dev target after the last build, installed by admin/osx/install_dev.sh
#   --dry-run     check the arguments and the guard below, then stop: runs nothing, writes nothing
#   --out <dir>   where the report goes (default: a new live_gate_l0.<time> dir in $TMPDIR)
#
# Guard: refuses the stock bundle id com.owncloud.desktopclient, a bundle not under
# /Applications, a bundle without the probe or the extension, a signature that doesn't verify,
# a probe not signed as the app, and a probe that is already running.
#
# Steps (each PASS/FAIL/SKIP, with a per-step timeout):
#   1  start the probe (--static), wait for ROOT_PATH and DOMAIN_USER_ENABLED; when the probe
#      reports DOMAIN_USER_DISABLED (macOS starts third-party providers switched off, and every
#      access then times out), step 1 fails at once with how to switch the provider on, and
#      steps 2-8 are skipped
#   2  ls the domain root: lists probe
#   3  ls root/probe: lists hello.txt and unlisted
#   4  cat root/probe/hello.txt: the probe's bytes
#   5  the probe saw CONNECTED (ping, app -> extension), HELLO (extension -> app),
#      ENUMERATE of the root and of probe, FETCH of hello.txt
#   6  stop the probe: ls root/probe still lists, cat hello.txt still reads
#   7  restart the probe: CONNECTED within 15 s
#   8  bell: kill this app's extension process, ls root/probe/unlisted (never listed, so the
#      system must ask the extension), CONNECTED again without restarting the probe
#   9  stop the probe, owncloud-fpprobe --remove: the CloudStorage dir is gone
# Whatever fails, the probe is stopped and the domain removed at the end (also on Ctrl-C).
# --remove is tried up to 3 times (10 s, then 20 s apart) while it answers DOMAIN_NOT_FOUND or
# fails: an addDomain whose probe was stopped may still register the domain. The report states
# the outcome: removed, absent (not found, and no add can be pending), or CLEANUP FAILED with
# what to check by hand.
# Then the File Provider log of the run, the TCC log and the dial routes go into the report.
#
# Duration: a passing run takes a few minutes. The worst case, every step running into its
# timeout, three removal tries and a slow log capture, is about 23 minutes.
#
# The script runs only the probe and ls/cat: it never starts the app and never runs pluginkit
# itself. The probe's host registers the extension the way the app does (pluginkit -a before its
# first addDomain; lsregister -f -R and pluginkit -a again when addDomain fails with FP -2001/-2014),
# so a fresh ditto copy needs no manual registration; the report shows those steps.
# Run it from a normal Terminal session (not a sandboxed one): it needs ~/Library/CloudStorage,
# the File Provider daemon and the unified log. A permission dialog may appear on screen (TCC),
# most likely at the first access (step 2, which waits up to 180 s for it): click Allow, and
# write its text down, the log only says that one was shown.
#
# Exit status:
#   0       every step passed and the domain is removed
#   1..99   the number of failures: failed steps, plus 1 for an interrupted run, plus 1 when
#           the cleanup could not confirm the domain is gone
#   100     usage or guard error (nothing was run)
#
# Env: OC_L0_DRY_RUN_APPS_DIR  stands in for /Applications, with --dry-run only (for
#      admin/osx/test_dev_packaging.sh, which has no bundle in /Applications)
set -uo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
PB=/usr/libexec/PlistBuddy

# probe/staticbackend.cpp, StaticBackend::helloContents()
HELLO_CONTENTS='ownCloud File Provider probe: hello'   # plus a trailing newline
PROBE_NAME=owncloud-fpprobe
STOCK_ID=com.owncloud.desktopclient

# timeouts, seconds
T_ROOT_PATH=60     # step 1: the first addDomain may take a while
T_USER_ENABLED=10  # step 1: DOMAIN_USER_ENABLED/DISABLED, after ROOT_PATH
T_FIRST_LS=180     # step 2: the first access may wait for a TCC dialog
T_SLOW_FIRST_LS=10 # step 2 taking longer is reported (a dialog, or a slow first enumeration)
T_LS=60
T_CAT=60
T_EXIT=10          # the probe to exit after SIGTERM
T_CONNECT=15       # steps 7 and 8
T_EVENTS=10        # step 5: events still on their way after the ls/cat that caused them
T_DISCONNECT=10    # step 8: the probe to notice the killed extension
T_REMOVE=90        # one --remove (the probe's own watchdog is 60 s)
REMOVE_RETRY_WAITS="10 20"   # pauses before the 2nd and 3rd --remove
T_GONE=30          # step 9: the CloudStorage dir to disappear
T_LOG=180          # each log show

# 100: never a number of failed steps
die() { echo "live_gate_l0.sh: $*" >&2; exit 100; }

# ---------------------------------------------------------------------------------------------
# arguments and guard
# ---------------------------------------------------------------------------------------------

dry_run=0; out=""; app=""
while [ $# -gt 0 ]; do
    case "$1" in
        --dry-run) dry_run=1 ;;
        --out) [ $# -ge 2 ] || die "--out needs a directory"; out="$2"; shift ;;
        -h|--help) sed -n '2,/^set -uo/p' "$0" | sed 's/^# \{0,1\}//' | sed '$d'; exit 0 ;;
        -*) die "unknown option $1" ;;
        *) [ -z "$app" ] || die "usage: live_gate_l0.sh [--dry-run] [--out <dir>] <app bundle>"; app="${1%/}" ;;
    esac
    shift
done
[ -n "$app" ] || die "usage: live_gate_l0.sh [--dry-run] [--out <dir>] <app bundle>"

apps_dir=/Applications
if [ -n "${OC_L0_DRY_RUN_APPS_DIR:-}" ]; then
    [ "$dry_run" = 1 ] || die "OC_L0_DRY_RUN_APPS_DIR is honoured with --dry-run only"
    apps_dir="${OC_L0_DRY_RUN_APPS_DIR%/}"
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

if [ "$dry_run" = 1 ]; then
    echo "DRY RUN: guard passed for $app"
    echo "  bundle id $bundle_id, team '${team:-none: ad hoc, informational only}', app group $group"
    echo "  would run steps 1-9 with $probe and write the report to ${out:-a new live_gate_l0.<time> dir in ${TMPDIR:-/tmp}}"
    exit 0
fi

pgrep -f "/Contents/MacOS/$PROBE_NAME" >/dev/null 2>&1 && die "an $PROBE_NAME is already running (pgrep -fl $PROBE_NAME); stop it first"

# ---------------------------------------------------------------------------------------------
# report
# ---------------------------------------------------------------------------------------------

if [ -z "$out" ]; then
    out="$(mktemp -d "${TMPDIR:-/tmp}/live_gate_l0.$(date +%Y%m%d-%H%M%S).XXXXXX")" || die "cannot create a report directory"
else
    mkdir -p "$out" || die "cannot create $out"
fi
out="$(cd "$out" && pwd -P)"
report="$out/report.txt"
: > "$report"
start_ts="$(date '+%Y-%m-%d %H:%M:%S')"

say() { printf '%s\n' "$*" | tee -a "$report"; }
# attach <title> <file>: a file's content into the report (not to the terminal)
attach() { { printf '\n---- %s (%s)\n' "$1" "$(basename "$2")"; if [ -s "$2" ]; then cat "$2"; else echo "(empty)"; fi; } >> "$report"; }

step_names=(); step_results=()
current_step=0
begin() { current_step="$1"; say ""; say "== Step $1: $2"; }
result() { # PASS|FAIL|SKIP <detail>
    step_names+=("$current_step"); step_results+=("$1${2:+ - $2}")
    say "-- Step $current_step: $1${2:+ - $2}"
}
note() { say "   $*"; }

say "Live Gate L0 - $(date '+%Y-%m-%d %H:%M:%S %Z')"
say "app        $app"
say "bundle id  $bundle_id"
say "team       ${team:-none (ad hoc: informational only)}"
say "app group  $group"
say "probe      $probe"
say "macOS      $(sw_vers -productVersion) ($(sw_vers -buildVersion))"
say "report     $report"
if pgrep -f "$app/Contents/MacOS/" >/dev/null 2>&1; then
    note "NOTE: a process of $app is running: $(pgrep -fl "$app/Contents/MacOS/" | tr '\n' ';')"
fi
expected_version="$(sed -n 's/^#define OCFP_PROTOCOL_VERSION \([0-9][0-9]*\).*/\1/p' "$here/../../shell_integration/MacOSX/OwnCloudFileProvider/Shared/OCFileProviderKeys.h" 2>/dev/null)"
printf '%s\n' "$HELLO_CONTENTS" > "$out/hello.expected"

# ---------------------------------------------------------------------------------------------
# helpers
# ---------------------------------------------------------------------------------------------

RC=0; LINE=""
probe_pid=""; probe_out=""; probe_err=""; probe_run=0; probe_started=0
user_disabled=0        # step 1: the probe reported DOMAIN_USER_DISABLED
stuck=""               # pids that survived SIGKILL (blocked in the kernel)
domain_removed=0; root=""
removal=""             # removed | absent | uncertain | failed, after remove_domain
removal_attempted=0    # remove_domain ran all its tries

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
            # a process waiting for the File Provider in the kernel may not die at once: never wait on it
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
# line n; status 1 on timeout or when the probe exits (a probe that died prints nothing more)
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

start_probe() {
    probe_run=$((probe_run + 1))
    probe_out="$out/probe-$probe_run.out"; probe_err="$out/probe-$probe_run.err"
    # the real File Provider, never the unit tests' loopback host
    env -u OWNCLOUD_FILEPROVIDER_TEST_ROOT "$probe" --static > "$probe_out" 2> "$probe_err" &
    probe_pid=$!
    probe_started=$SECONDS
    note "started $PROBE_NAME --static (run $probe_run, pid $probe_pid)"
}

# stop_probe: SIGTERM, wait up to T_EXIT, then SIGKILL; status 0 when it exited on SIGTERM with 0
stop_probe() {
    [ -n "$probe_pid" ] || return 0
    local pid="$probe_pid" deadline=$((SECONDS + T_EXIT)) status
    probe_pid=""
    if ! kill -0 "$pid" 2>/dev/null; then
        wait "$pid" 2>/dev/null; status=$?
        note "the probe (pid $pid) had already exited with status $status"
        return 1
    fi
    kill -TERM "$pid" 2>/dev/null
    while kill -0 "$pid" 2>/dev/null && [ "$SECONDS" -lt "$deadline" ]; do sleep 0.2; done
    if kill -0 "$pid" 2>/dev/null; then
        kill -KILL "$pid" 2>/dev/null
        note "the probe (pid $pid) ignored SIGTERM for ${T_EXIT}s: killed"
        sleep 0.5; kill -0 "$pid" 2>/dev/null && stuck="$stuck $pid" || wait "$pid" 2>/dev/null
        return 1
    fi
    wait "$pid" 2>/dev/null; status=$?
    note "the probe (pid $pid) exited with status $status after SIGTERM"
    [ "$status" = 0 ]
}

# pending_adds: the probe runs whose addDomain never reported (neither DOMAIN_ADDED nor an
# error): their add may still register the domain
pending_adds() {
    local f
    for f in "$out"/probe-*.out; do
        [ -f "$f" ] || continue
        grep -qE '^(DOMAIN_ADDED$|ERROR adding the domain)' "$f" || printf '%s ' "$(basename "$f" .out)"
    done
}

# remove_domain <label>: owncloud-fpprobe --remove, until DOMAIN_REMOVED, at most 3 tries.
# Sets removal and domain_removed (1 for removed or absent); status 0 only for DOMAIN_REMOVED.
remove_domain() {
    local label="$1" try=0 last="" pause pending
    for pause in 0 $REMOVE_RETRY_WAITS; do
        if [ "$pause" -gt 0 ]; then
            note "waiting ${pause}s before trying --remove again (an addDomain may still be in flight)"
            sleep "$pause"
        fi
        try=$((try + 1))
        run_timed "$T_REMOVE" "$label-$try" env -u OWNCLOUD_FILEPROVIDER_TEST_ROOT "$probe" --remove
        attach "$PROBE_NAME --remove, try $try (exit $RC)" "$out/$label-$try.txt"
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
            else
                removal=uncertain
                note "not found in $try tries, but the addDomain of $pending never reported: it may still register the domain"
            fi
            ;;
        *) removal=failed ;;
    esac
    return 1
}

# the domain's state for the report, and what to do when it isn't certainly gone
removal_report() {
    case "$removal" in
        removed) note "domain fpprobe-static: removed" ;;
        absent) note "domain fpprobe-static: absent (never found by --remove, no add pending)" ;;
        *)
            note "CLEANUP FAILED: domain fpprobe-static is not confirmed gone (${removal:-no --remove ran})"
            note "  check: ls ~/Library/CloudStorage (an entry for \"Probe\"), or fileproviderctl dump"
            note "  then:  '$probe' --remove   (until it prints DOMAIN_REMOVED or DOMAIN_NOT_FOUND)"
            ;;
    esac
}

check() { # <description> <0|1>: one sub-check of a step; sets step_ok=0 on failure
    if [ "$2" = 0 ]; then note "ok   $1"; else note "FAIL $1"; step_ok=0; fi
}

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
    if [ -n "$probe_pid" ]; then stop_probe; fi
    if [ "$removal_attempted" = 0 ]; then
        # interrupted before step 9 finished its removal
        remove_domain cleanup-remove
    else
        note "removal already tried in step 9"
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

    say ""
    say "== Registration, user switch, dial routes and bell (probe stderr)"
    local f
    for f in "$out"/probe-*.err; do
        [ -f "$f" ] || continue
        note "$(basename "$f"):"
        grep -E 'Registering the File Provider extension|pluginkit -a|lsregister -f|No File Provider extension at|registering the app and its extension again|Adding the domain failed|is switched (on|off)|Got a connection to the extension through|Dialling the extension|rang the bell|Connecting to the extension failed|code signature is not checked|Connected to the extension' "$f" \
            | sed 's/^/     /' | tee -a "$report"
    done

    for f in "$out"/probe-*.out "$out"/probe-*.err; do [ -f "$f" ] && attach "probe output" "$f"; done

    say ""
    say "== Summary"
    local i failed=0
    for i in "${!step_names[@]}"; do
        say "Step ${step_names[$i]}: ${step_results[$i]}"
        case "${step_results[$i]}" in FAIL*) failed=$((failed + 1)) ;; esac
    done
    if [ "${#step_names[@]}" -lt 9 ]; then
        say "(interrupted after step $current_step)"; failed=$((failed + 1))
    fi
    if [ "$domain_removed" = 0 ]; then say "CLEANUP FAILED: domain fpprobe-static is not confirmed gone (${removal:-no --remove ran}; see Cleanup)"; failed=$((failed + 1)); fi
    say "Domain fpprobe-static: ${removal:-not removed (no --remove ran)}"
    say "Live Gate L0: $([ "$failed" = 0 ] && echo PASS || echo "FAIL ($failed)")"
    say "Exit status: $failed (0 pass; 1..99 failures; 100 is reserved for usage/guard errors)"
    say "Report: $report"
    exit "$failed"
}
trap 'say ""; say "Interrupted"; finish' INT TERM
# an unexpected end (set -u) still cleans up
trap finish EXIT

# ---------------------------------------------------------------------------------------------
# the steps
# ---------------------------------------------------------------------------------------------

begin 1 "start $PROBE_NAME --static, wait for ROOT_PATH (${T_ROOT_PATH}s) and DOMAIN_USER_ENABLED (${T_USER_ENABLED}s)"
start_probe
if wait_line "$probe_out" '^(ROOT_PATH=|ERROR )' "$T_ROOT_PATH" && [ "${LINE#ROOT_PATH=}" != "$LINE" ]; then
    root="${LINE#ROOT_PATH=}"; root="${root%/}"
    note "root: $root"
    case "$root" in "$HOME/Library/CloudStorage/"*) ;; *) note "NOTE: the root is not under ~/Library/CloudStorage" ;; esac
    if [ ! -d "$root" ]; then
        result FAIL "ROOT_PATH $root is not a directory"
    elif ! wait_line "$probe_out" '^DOMAIN_USER_(EN|DIS)ABLED$' "$T_USER_ENABLED"; then
        note "NOTE: the probe reported neither DOMAIN_USER_ENABLED nor DOMAIN_USER_DISABLED within ${T_USER_ENABLED}s (see its stderr)"
        result PASS "ROOT_PATH=$root"
    elif [ "$LINE" = DOMAIN_USER_DISABLED ]; then
        user_disabled=1
        result FAIL "the provider is switched off in System Settings (DOMAIN_USER_DISABLED): every access would time out"
    else
        result PASS "ROOT_PATH=$root, switched on (DOMAIN_USER_ENABLED)"
    fi
else
    result FAIL "no ROOT_PATH within ${T_ROOT_PATH}s: ${LINE:-$(tail -1 "$probe_out" 2>/dev/null)}$(kill -0 "${probe_pid:-0}" 2>/dev/null || echo ' (the probe exited)')"
    root=""
fi

if [ "$user_disabled" = 1 ]; then
    # System Settings lists the provider under the app's file name, and only while a domain exists
    provider_name="$(basename "$app" .app)"
    say ""
    say ">>> The File Provider of \"$provider_name\" is switched off. macOS starts third-party providers"
    say ">>> switched off; it stays on once the user switches it on. To switch it on:"
    say ">>>   1. start the probe, so that System Settings lists the provider:  '$probe' --static"
    say ">>>   2. System Settings > General > Login Items & Extensions > File Providers: switch on"
    say ">>>      \"$provider_name\" (the probe prints DOMAIN_USER_ENABLED), then stop the probe with Ctrl-C"
    say ">>>   3. run this gate again (it removes the domain at the end)"
    for s in 2 3 4 5 6 7 8; do begin "$s" "skipped"; result SKIP "the provider is switched off"; done
elif [ -z "$root" ] || [ ! -d "$root" ]; then
    for s in 2 3 4 5 6 7 8; do begin "$s" "skipped"; result SKIP "no domain root"; done
else
    app_name="$("$PB" -c 'Print :CFBundleName' "$app/Contents/Info.plist" 2>/dev/null || basename "$app" .app)"
    say ""
    say ">>> If macOS asks whether ${TERM_PROGRAM:-this terminal} may access files in \"Probe\" (from \"$app_name\"),"
    say ">>> click Allow now. Step 2 waits up to ${T_FIRST_LS}s for it."
    begin 2 "ls the domain root, the first access (${T_FIRST_LS}s)"
    first_ls_start=$SECONDS
    run_timed "$T_FIRST_LS" ls-root ls -1A "$root"
    first_ls_took=$((SECONDS - first_ls_start))
    attach "ls root" "$out/ls-root.txt"
    if [ "$first_ls_took" -gt "$T_SLOW_FIRST_LS" ]; then
        note "NOTE: the first access took ${first_ls_took}s (over ${T_SLOW_FIRST_LS}s): a permission dialog, or a slow first enumeration"
    else
        note "the first access took ${first_ls_took}s"
    fi
    if [ "$RC" = 0 ] && grep -qx 'probe' "$out/ls-root.txt"; then result PASS "lists probe (${first_ls_took}s)"; else result FAIL "exit $RC after ${first_ls_took}s: $(head -3 "$out/ls-root.txt" | tr '\n' ' ')"; fi

    begin 3 "ls root/probe (${T_LS}s)"
    run_timed "$T_LS" ls-probe ls -1A "$root/probe"
    attach "ls root/probe" "$out/ls-probe.txt"
    if [ "$RC" = 0 ] && grep -qx 'hello.txt' "$out/ls-probe.txt" && grep -qx 'unlisted' "$out/ls-probe.txt"; then
        result PASS "lists hello.txt and unlisted"
    else
        result FAIL "exit $RC: $(head -3 "$out/ls-probe.txt" | tr '\n' ' ')"
    fi

    begin 4 "cat root/probe/hello.txt (${T_CAT}s)"
    run_timed "$T_CAT" cat-hello sh -c 'cat "$1" > "$2"' sh "$root/probe/hello.txt" "$out/hello.read"
    attach "cat errors" "$out/cat-hello.txt"
    if [ "$RC" = 0 ] && cmp -s "$out/hello.expected" "$out/hello.read"; then
        result PASS "the probe's bytes"
    else
        result FAIL "exit $RC; read $(wc -c < "$out/hello.read" 2>/dev/null | tr -d ' ') bytes: $(head -c 80 "$out/hello.read" 2>/dev/null)"
    fi

    begin 5 "the probe's events (${T_EVENTS}s)"
    step_ok=1
    events_deadline=$((SECONDS + T_EVENTS))
    # event <description> <regex>: the probe printed a matching line, waiting until the step's deadline
    event() {
        local left=$((events_deadline - SECONDS))
        [ "$left" -gt 0 ] || left=0
        wait_line "$probe_out" "$2" "$left"; check "$1" $?
    }
    event "CONNECTED (ping: app -> extension)" '^CONNECTED$'
    if [ -n "$expected_version" ]; then
        event "HELLO version=$expected_version (extension -> app)" "^HELLO version=$expected_version\$"
    else
        event "HELLO (extension -> app; protocol version unknown here)" '^HELLO version='
    fi
    event "ENUMERATE container=NSFileProviderRootContainerItemIdentifier" '^ENUMERATE container=NSFileProviderRootContainerItemIdentifier$'
    event "ENUMERATE container=probe" '^ENUMERATE container=probe$'
    event "FETCH id=probe-hello" '^FETCH id=probe-hello$'
    note "all events so far: $(sort "$probe_out" | uniq -c | sed 's/^ *//' | tr '\n' ';')"
    if [ "$step_ok" = 1 ]; then result PASS "hello both ways, enumerate, fetch"; else result FAIL "missing events"; fi

    begin 6 "stop the probe; listed and downloaded content stays available"
    step_ok=1
    stop_probe; check "the probe exits 0 on SIGTERM within ${T_EXIT}s" $?
    check "the probe reported DISCONNECTED" "$(grep -q '^DISCONNECTED$' "$probe_out"; echo $?)"
    run_timed "$T_LS" ls-probe-offline ls -1A "$root/probe"
    attach "ls root/probe without the probe" "$out/ls-probe-offline.txt"
    check "ls root/probe still lists hello.txt (exit $RC)" "$([ "$RC" = 0 ] && grep -qx 'hello.txt' "$out/ls-probe-offline.txt"; echo $?)"
    run_timed "$T_CAT" cat-hello-offline sh -c 'cat "$1" > "$2"' sh "$root/probe/hello.txt" "$out/hello.offline"
    attach "cat without the probe, errors" "$out/cat-hello-offline.txt"
    check "cat hello.txt still reads the bytes (exit $RC)" "$([ "$RC" = 0 ] && cmp -s "$out/hello.expected" "$out/hello.offline"; echo $?)"
    if [ "$step_ok" = 1 ]; then result PASS; else result FAIL; fi

    begin 7 "restart the probe: CONNECTED within ${T_CONNECT}s"
    start_probe
    if wait_line "$probe_out" '^CONNECTED$' "$T_CONNECT"; then
        result PASS "connected after about $((SECONDS - probe_started))s"
    else
        result FAIL "no CONNECTED: $(tr '\n' ';' < "$probe_out")"
    fi

    begin 8 "bell: kill the extension, ls an unlisted directory, CONNECTED again without a restart"
    step_ok=1
    if [ -z "$probe_pid" ] || ! kill -0 "$probe_pid" 2>/dev/null; then
        result SKIP "the probe is not running"
    else
        pid_before="$probe_pid"
        connected_before="$(grep -c '^CONNECTED$' "$probe_out")"
        mark="$(lines_of "$probe_out")"
        err_mark="$(lines_of "$probe_err")"
        ext_pattern="$app/Contents/PlugIns/FileProviderExt.appex/"
        ext_pids="$(pgrep -f "$ext_pattern" | tr '\n' ' ')"
        note "extension processes of this app: ${ext_pids:-none}"
        all_ext="$(pgrep -x FileProviderExt | tr '\n' ',')"
        note "every process named FileProviderExt: $([ -z "$all_ext" ] || ps -o pid=,command= -p "${all_ext%,}" | tr '\n' ';')"
        check "an extension process of this app is running" "$([ -n "$ext_pids" ]; echo $?)"
        # only this app's extension: other apps' extensions may be called FileProviderExt too
        pkill -KILL -f "$ext_pattern"
        # CONNECTED counts only after the DISCONNECTED the kill caused (the system may relaunch
        # the extension, which rings the bell, before the ls below)
        after="$mark"
        if wait_line "$probe_out" '^DISCONNECTED$' "$T_DISCONNECT" "$mark"; then
            check "the probe reported DISCONNECTED" 0
            after=$((mark + $(tail -n +"$((mark + 1))" "$probe_out" | grep -n -m1 '^DISCONNECTED$' | cut -d: -f1)))
        else
            check "the probe reported DISCONNECTED within ${T_DISCONNECT}s" 1
        fi
        run_timed "$T_LS" ls-unlisted ls -1A "$root/probe/unlisted"
        attach "ls root/probe/unlisted" "$out/ls-unlisted.txt"
        check "ls root/probe/unlisted succeeds (exit $RC)" "$RC"
        wait_line "$probe_out" '^ENUMERATE container=probe-unlisted$' "$T_EVENTS" "$mark"
        check "the probe saw ENUMERATE container=probe-unlisted" $?
        if wait_line "$probe_out" '^CONNECTED$' "$T_CONNECT" "$after"; then
            check "CONNECTED again ($((connected_before + 1)) in this run)" 0
        else
            check "CONNECTED again within ${T_CONNECT}s" 1
        fi
        check "the same probe process (pid $pid_before)" "$([ "$probe_pid" = "$pid_before" ] && kill -0 "$pid_before" 2>/dev/null; echo $?)"
        bell="$(tail -n +"$((err_mark + 1))" "$probe_err" | grep -m1 'rang the bell')"
        note "bell in the probe's log: ${bell:-none}"
        if [ "$step_ok" = 1 ]; then result PASS; else result FAIL; fi
    fi
fi

begin 9 "stop the probe, remove the domain, the CloudStorage dir is gone"
step_ok=1
if [ -n "$probe_pid" ]; then stop_probe; check "the probe exits 0 on SIGTERM" $?; fi
remove_domain remove; check "$PROBE_NAME --remove reports DOMAIN_REMOVED (${removal})" $?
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
