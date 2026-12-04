# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 ownCloud GmbH
#
# The part the live gates share (live_gate_l0.sh, live_gate_l1.sh, live_gate_l2.sh): the guard of the
# app bundle, the report, running a command with a timeout, waiting for the probe's events, the
# --fake-server probe's control channel, the removal of the domain and the end of a run (cleanup,
# logs, summary, exit status).
#
# Sourced by each gate right after its `set -uo pipefail`, and by the gates' logic tests
# (test_live_gate_l1_logic.sh, test_live_gate_l2_logic.sh). It only defines functions, constants and
# the run's state: nothing runs when it is sourced, and it is not executable on its own.
#
# What a gate sets before it calls these (all of them before finish can run):
#   GATE            its file name, for die
#   GATE_TITLE      "Live Gate L<n>", for the summary
#   DOMAIN_ID       the probe's domain (fpprobe-static, fpprobe-fake)
#   DOMAIN_NAME     its display name in ~/Library/CloudStorage and Finder (Probe, Probe Fake)
#   REMOVE_FLAGS    the probe's arguments that remove the domain (--remove, --fake-server --remove)
#   ABSENT_IS_GONE  1: remove_domain returns 0 for a domain that is absent (never found by --remove, no
#                   addDomain pending), as the cleanup counts it; 0: only DOMAIN_REMOVED returns 0
#   last_step       the number of its last step: fewer results is an interrupted run
#   the T_* timeouts its helpers use, and app, probe, out, report, state_dir (--fake-server) once known
# and it may define finish_extra, which finish calls before the summary (the answers, a checklist).

PB=/usr/libexec/PlistBuddy
PROBE_NAME=owncloud-fpprobe
STOCK_ID=com.owncloud.desktopclient

# the run's state
step_names=(); step_results=()
current_step=0
answers=()
RC=0; LINE=""; CMD_MARK=0
probe_pid=""; probe_out=""; probe_err=""; probe_times=""; probe_run=0; probe_started=0; control_open=0
probe_event_times=0    # the probe can stamp its events (--event-times), see guard_bundle
probe_args=""          # more arguments of start_probe's --fake-server probe (words without blanks), set by a gate
user_disabled=0        # step 1: the probe reported DOMAIN_USER_DISABLED
stuck=""               # pids that survived SIGKILL (blocked in the kernel)
domain_removed=0; root=""; alpha=""; beta=""
removal=""             # removed | absent | uncertain | failed, after remove_domain
removal_attempted=0    # remove_domain ran all its tries
finished=0
WAITED_MS=0
# info's reply for an item the server doesn't have (wait_server)
GONE='^ERROR command info: no '

# 100: never a number of failed steps
die() { echo "$GATE: $*" >&2; exit 100; }

# ---------------------------------------------------------------------------------------------
# the guard
# ---------------------------------------------------------------------------------------------

# guard_bundle <name of the stand-in variable>: the checks of the bundle argument (app) before anything
# runs: a bundle with a bundle id other than the stock one, under /Applications (or, with --dry-run only,
# the directory the named environment variable gives), with the probe and the extension. Sets app (the
# resolved path), bundle_id, probe, appex and probe_event_times.
guard_bundle() {
    local stand_in_var="$1" stand_in apps_dir apps_real
    stand_in="${!stand_in_var:-}"
    apps_dir=/Applications
    if [ -n "$stand_in" ]; then
        [ "$dry_run" = 1 ] || die "$stand_in_var is honoured with --dry-run only"
        apps_dir="${stand_in%/}"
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
    # the probe is not run here: its usage text is in the binary
    probe_event_times=0
    if grep -aq -- '--event-times' "$probe"; then probe_event_times=1; fi
}

# guard_signature: the bundle verifies, the probe is signed as the app with the extension's document
# group. Sets group and team (empty when ad hoc).
guard_signature() {
    local probe_identifier probe_entitlements probe_group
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
}

# ---------------------------------------------------------------------------------------------
# the report
# ---------------------------------------------------------------------------------------------

# open_report <prefix>: out (a new <prefix>.<time> dir in $TMPDIR unless --out gave one), report, start_ts
open_report() {
    if [ -z "$out" ]; then
        out="$(mktemp -d "${TMPDIR:-/tmp}/$1.$(date +%Y%m%d-%H%M%S).XXXXXX")" || die "cannot create a report directory"
    else
        mkdir -p "$out" || die "cannot create $out"
    fi
    out="$(cd "$out" && pwd -P)"
    report="$out/report.txt"
    : > "$report"
    start_ts="$(date '+%Y-%m-%d %H:%M:%S')"
}

say() { printf '%s\n' "$*" | tee -a "$report"; }
# attach <title> <file>: a file's content into the report (not to the terminal)
attach() { { printf '\n---- %s (%s)\n' "$1" "$(basename "$2")"; if [ -s "$2" ]; then cat "$2"; else echo "(empty)"; fi; } >> "$report"; }

begin() { current_step="$1"; say ""; say "== Step $1: $2"; }
result() { # PASS|FAIL|SKIP|INFO|OBSERVE <detail>
    step_names+=("$current_step"); step_results+=("$1${2:+ - $2}")
    say "-- Step $current_step: $1${2:+ - $2}"
}
note() { say "   $*"; }

# say_bundle: the header lines about the bundle under test
say_bundle() {
    say "app        $app"
    say "bundle id  $bundle_id"
    say "team       ${team:-none (ad hoc: informational only)}"
    say "app group  $group"
}

# note_app_running: a NOTE when a process of the app runs
note_app_running() {
    if pgrep -f "$app/Contents/MacOS/" >/dev/null 2>&1; then
        note "NOTE: a process of $app is running: $(pgrep -fl "$app/Contents/MacOS/" | tr '\n' ';')"
    fi
}

# answers to the gate's questions, for the summary: answer <Qn> <text>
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

check() { # <description> <0|1>: one sub-check of a step; sets step_ok=0 on failure
    if [ "$2" = 0 ]; then note "ok   $1"; else note "FAIL $1"; step_ok=0; fi
}

# skip_rest <from> <reason>: SKIP every step from <from> to the one before the last (the removal)
skip_rest() { local s; for s in $(seq "$1" $((last_step - 1))); do begin "$s" "skipped"; result SKIP "$2"; done; }

# ---------------------------------------------------------------------------------------------
# helpers
# ---------------------------------------------------------------------------------------------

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
# since <mark> <regex>: the probe's event lines after line mark matching regex
since() { tail -n +"$(($1 + 1))" "$probe_out" 2>/dev/null | grep -E "$2"; }
count_since() { since "$1" "$2" | grep -c . | tr -d ' '; }

running() { [ -n "$probe_pid" ] && kill -0 "$probe_pid" 2>/dev/null; }

# spaces_inside_root: status 0 when the domain root (root) is a directory and both Space paths the probe
# reported (alpha, beta) lie inside it, without a ".." component. The gates write and delete under the
# Space paths: a probe that misreports them must not make a gate touch anything outside the domain.
spaces_inside_root() {
    local p
    [ -n "$root" ] && [ -d "$root" ] || return 1
    for p in "$alpha" "$beta"; do
        [ -n "$p" ] && [ "${p#"$root"/}" != "$p" ] || return 1
        case "/$p/" in */../*) return 1 ;; esac
    done
}

# ---------------------------------------------------------------------------------------------
# the --fake-server probe
# ---------------------------------------------------------------------------------------------

# start_probe: owncloud-fpprobe --fake-server on state_dir, its stdin the control FIFO (fd 3); its events in
# probe-<run>.out, and with their times in probe-<run>.times when the probe can stamp them (probe_times)
start_probe() {
    probe_run=$((probe_run + 1))
    probe_out="$out/probe-$probe_run.out"; probe_err="$out/probe-$probe_run.err"; probe_times=""
    local fifo="$out/control-$probe_run"
    rm -f "$fifo"
    mkfifo "$fifo" || { note "cannot create the control FIFO $fifo"; return 1; }
    : > "$probe_out"
    if [ "$probe_event_times" = 1 ]; then probe_times="$out/probe-$probe_run.times"; : > "$probe_times"; fi
    # the real File Provider, never the unit tests' loopback host; stdin is the control FIFO
    # shellcheck disable=SC2086 # probe_args: words without blanks
    env -u OWNCLOUD_FILEPROVIDER_TEST_ROOT "$probe" --fake-server --state-dir "$state_dir" ${probe_times:+--event-times "$probe_times"} $probe_args \
        < "$fifo" > "$probe_out" 2> "$probe_err" &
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

# wait_server <seconds> <space> <path> <regex>: polls info until its reply matches regex (e.g. ' uploaded=<sha>$',
# "$GONE" for gone); WAITED_MS; LINE = the last reply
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

# wait_ls <dir> <label> <seconds> {+name|-name}...: polls ls until every +name is listed and no
# -name is; WAITED_MS = how long it took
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

# ---------------------------------------------------------------------------------------------
# the domain's removal
# ---------------------------------------------------------------------------------------------

# pending_adds: the probe runs whose addDomain never reported (neither DOMAIN_ADDED nor an
# error): their add may still register the domain
pending_adds() {
    local f
    for f in "$out"/probe-*.out; do
        [ -f "$f" ] || continue
        grep -qE '^(DOMAIN_ADDED$|ERROR adding the domain)' "$f" || printf '%s ' "$(basename "$f" .out)"
    done
}

# remove_domain <label>: owncloud-fpprobe $REMOVE_FLAGS, until DOMAIN_REMOVED, at most 3 tries.
# Sets removal and domain_removed (1 for removed or absent); status 0 for DOMAIN_REMOVED, and with
# ABSENT_IS_GONE=1 also for an absent domain (never found, and no addDomain can still be pending)
remove_domain() {
    local label="$1" try=0 last="" pause pending
    for pause in 0 $REMOVE_RETRY_WAITS; do
        if [ "$pause" -gt 0 ]; then
            note "waiting ${pause}s before trying --remove again (an addDomain may still be in flight)"
            sleep "$pause"
        fi
        try=$((try + 1))
        # shellcheck disable=SC2086 # REMOVE_FLAGS is a list of flags
        run_timed "$T_REMOVE" "$label-$try" env -u OWNCLOUD_FILEPROVIDER_TEST_ROOT "$probe" $REMOVE_FLAGS
        attach "$PROBE_NAME $REMOVE_FLAGS, try $try (exit $RC)" "$out/$label-$try.txt"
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
                [ "$ABSENT_IS_GONE" = 1 ] && return 0
            else
                removal=uncertain
                note "not found in $try tries, but the addDomain of $pending never reported: it may still register the domain"
            fi
            ;;
        *) removal=failed ;;
    esac
    return 1
}

# removal_report: the domain's state for the report, and what to do when it isn't certainly gone
removal_report() {
    case "$removal" in
        removed) note "domain $DOMAIN_ID: removed" ;;
        absent) note "domain $DOMAIN_ID: absent (never found by --remove, no add pending)" ;;
        *)
            note "CLEANUP FAILED: domain $DOMAIN_ID is not confirmed gone (${removal:-no --remove ran})"
            note "  check: ls ~/Library/CloudStorage (an entry for \"$DOMAIN_NAME\"), or fileproviderctl dump"
            note "  then:  '$probe' $REMOVE_FLAGS   (until it prints DOMAIN_REMOVED or DOMAIN_NOT_FOUND)"
            ;;
    esac
}

# ---------------------------------------------------------------------------------------------
# finish: always runs, also on failure and Ctrl-C (the gates trap INT, TERM and EXIT)
# ---------------------------------------------------------------------------------------------

# answers_report <title> <Q...>: the answers to the questions, in order; "no answer" for those whose step did not run
answers_report() {
    local title="$1" q a any
    shift
    say ""
    say "== $title"
    for q in "$@"; do
        any=0
        for a in "${answers[@]+"${answers[@]}"}"; do
            if [ "${a%%|*}" = "$q" ]; then say "$q: ${a#*|}"; any=1; fi
        done
        [ "$any" = 1 ] || say "$q: (no answer: its step did not run)"
    done
}

finish() {
    [ "$finished" = 0 ] || return
    finished=1
    trap - INT TERM EXIT
    say ""
    say "== Cleanup"
    if [ -n "$probe_pid" ]; then quit_probe; fi
    close_control
    if [ "$removal_attempted" = 0 ]; then
        # interrupted before the last step finished its removal
        remove_domain cleanup-remove
    else
        note "removal already tried in step $last_step"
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

    if declare -F finish_extra >/dev/null; then finish_extra; fi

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
    say "$GATE_TITLE: $([ "$failed" = 0 ] && echo PASS || echo "FAIL ($failed)")"
    say "Exit status: $failed (0 pass; 1..99 failures; 100 is reserved for usage/guard errors)"
    say "Report: $report"
    exit "$failed"
}
