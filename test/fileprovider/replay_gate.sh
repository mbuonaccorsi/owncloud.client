#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 ownCloud GmbH
#
# replay_gate.sh <l0|l1|l2> <recorded run dir> <work dir>
#
# Runs a live gate's own steps over a RECORDED run (the report directory of a real run on a Mac): the
# gate's text from its first step to finish, with live_gate_lib.sh, and the probe, the system and the local
# commands replaced by stand-ins that read what was recorded:
#   - the probe's events come from the recorded probe-<n>.out through a cursor; a control command is answered
#     with the recorded reply nearest to the cursor (a query about the server's state: the last one seen, or the
#     next); waiting and sleeping move the cursor over the events up to the next reply, in virtual time
#   - run_timed runs nothing: the command's recorded output (<label>.txt, <label>.bytes) stays, its status is
#     taken from it (an error line from ls, cat, ... is 1, "(timed out" is 124)
#   - what is live filesystem state (a file's ls -lO "dataless" flag, a local file's size) can't be replayed
# The replayed report is <work dir>/report.txt (paths mapped back to the recorded ones).
#
# Env: PRESEED     files the recorded run had in the Alpha Space, "l2/.DS_Store l2/quota.bin" (L2's fs checks)
#      PATCH_REC   a script that rewrites a copy of probe-1.out (stdin: none, arg: the file; prints the new one)
#      REPLAY_APPEX_PLIST   the extension's Info.plist for L2 step 10
#      REPLAY_BASH_FLAGS    e.g. -x
# Nothing here starts a probe, an app or the File Provider.
set -uo pipefail
which="$1"; rec="$2"; work="$3"
gdir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
gate="$gdir/live_gate_$which.sh"; lib="$gdir/live_gate_lib.sh"
rm -rf "$work"; mkdir -p "$work"; work="$(cd "$work" && pwd -P)"
cp -R "$rec" "$work/out"
cp "$rec/report.txt" "$work/recorded-report.txt"
mkdir -p "$work/cs" "$work/fakeapp/ext.appex/Contents"
[ -z "${REPLAY_APPEX_PLIST:-}" ] || cp "$REPLAY_APPEX_PLIST" "$work/fakeapp/ext.appex/Contents/Info.plist"
# where the recorded run's domain root was: the directory above it, replaced by a scratch one
orig_cs="$(sed -n 's/^ROOT_PATH=//p' "$work"/out/probe-1.out | head -1 | sed 's#/*$##; s#/[^/]*$##')"
[ -n "$orig_cs" ] || { echo "no ROOT_PATH in $rec/probe-1.out" >&2; exit 100; }
# a scratch CloudStorage: the recorded paths point into it
for f in "$work"/out/probe-*.out; do sed "s#$orig_cs#$work/cs#g" "$f" > "$work/out/rec-$(basename "$f" | sed 's/^probe-//')"; rm -f "$f"; done
[ -z "${PATCH_REC:-}" ] || { bash "$PATCH_REC" "$work/out/rec-1.out" > "$work/out/rec-1.out.new" && mv "$work/out/rec-1.out.new" "$work/out/rec-1.out"; }
grep -h -E '^(ROOT_PATH=|ATTACHED )' "$work"/out/rec-1.out | sed -n 's/^ROOT_PATH=//p;s/.* path=//p' | while IFS= read -r p; do mkdir -p "$p"; done

# files the recorded run had locally (live filesystem state), in the Alpha Space: PRESEED="l2/.DS_Store l2/quota.bin"
for rel in ${PRESEED:-}; do a="$(sed -n 's/.* path=//p' "$work/out/rec-1.out" | grep -m1 'Alpha/$' )"; mkdir -p "$(dirname "$a/$rel")"; : > "$a/$rel"; done

rng() { S="$1" E="$2" I="${3:-}" awk '!on && $0 ~ ENVIRON["S"] { on = 1; print; next } on { if ($0 ~ ENVIRON["E"]) { if (ENVIRON["I"] != "") print; exit } print }' "$gate"; }
case "$which" in
  l0) consts="$(rng '^GATE=' '^T_LOG=' incl)"; body="$(sed -n '/^expected_version=/,$p' "$gate" | sed -E 's/^(start_probe|stop_probe|quit_probe)\(\)/__gate_\1()/')" ;;
  l1) consts="$(rng '^GATE=' '^LOOP_THRESHOLD=' incl)"; body="$(sed -n '/^finish_extra()/,$p' "$gate")" ;;
  l2) consts="$(rng '^GATE=' '^LOOP_THRESHOLD=' incl)"; body="$(sed -n '/^finish_extra() {/,$p' "$gate")" ;;
esac

cat > "$work/replay.sh" <<EOF
set -uo pipefail
WORK='$work'
here='$gdir'
out='$work/out'; report="\$out/report.txt"; : > "\$report"; state_dir="\$out/state"; start_ts=replay
app='$work/fakeapp'; probe="\$app/Contents/MacOS/owncloud-fpprobe"; appex="\$app/ext.appex"; bundle_id=com.example.replay; team=''; group=g
interactive=0; no_prompt=1; with_apps=0; dry_run=0
. '$lib'
$consts
EOF
cat >> "$work/replay.sh" <<'EOF'
# ---- replay stubs
CUR=0; REC=""; VMS=0
RE_REPLY='^(HOST_STATE|INFO|CHANGED|LIST|SCAN_REQUESTED|HOLD|FAIL|MATERIALIZED_SET|STALL|WITHHELD|EVICT|DOWNLOAD|PIN|UNPIN|ERROR command|BYE)( |$)'
CMDLOG="$out/../commands.log"; : > "$CMDLOG"
eval "orig_$(declare -f wait_line)"
# the gate sees probe_out as a growing file: the first CUR lines of the recorded one (REC)
set_cur() { CUR=$1; head -n "$1" "$REC" > "$probe_out"; }
wait_line() {
    local file="$1" regex="$2" after="${4:-0}" r n
    if [ "$file" != "${probe_out:-}" ]; then orig_wait_line "$@"; return; fi
    r="$(tail -n +"$((after + 1))" "$REC" 2>/dev/null | grep -n -m1 -E "$regex")"
    if [ -z "$r" ]; then LINE=""; return 1; fi
    LINE="${r#*:}"; n=$((after + ${r%%:*})); [ "$n" -le "$CUR" ] || set_cur "$n"
    return 0
}
cmd_reply() {
    CMD_MARK=$CUR; printf '%s\n' "$1" >> "$CMDLOG"
    # a command and its reply take about a quarter of a second (the gate's wait_line looks every 0.2 s)
    VMS=$((VMS + 250)); SECONDS=$((SECONDS + VMS / 1000)); VMS=$((VMS % 1000))
    # the reply nearest to now: the first one after the cursor, or the last one at or before it when that is closer
    # (a query the recorded run didn't make at this point), never the same one twice in a row for one command
    local f b key last pick rx="$2" c s p
    # the probe answers a query about its own item: an INFO or ERROR of another path is not its reply
    set -- "$1" "$2"
    read -r c s p <<EOT
$1
EOT
    case "$c" in
        info) rx="^(INFO space=$s path=$p |ERROR command info: no $s/$p\$)" ;;
        list) rx="^(LIST space=$s path=${p:-/} |ERROR command list)" ;;
    esac
    key="$(printf '%s' "$1" | cksum | cut -d' ' -f1)"; eval "last=\${LAST_$key:-0}"
    f="$(tail -n +"$((CUR + 1))" "$REC" 2>/dev/null | grep -n -m1 -E "$rx" | cut -d: -f1)"; [ -z "$f" ] || f=$((CUR + f))
    b="$(head -n "$CUR" "$REC" 2>/dev/null | grep -n -E "$rx" | tail -1 | cut -d: -f1)"
    pick=""
    # a snapshot already in the past that this command has not seen yet, else the next one
    case "$1" in info*|list*|materialized*) ;; *) b="" ;; esac   # only the queries read a state; a command's reply is the next one
    if [ -n "$b" ] && [ "$b" -gt "$last" ]; then pick=$b
    elif [ -n "$f" ]; then pick=$f
    elif [ -n "$b" ]; then pick=$b; fi   # nothing newer was recorded: the state is as it was
    if [ -z "$pick" ]; then LINE=""; echo "REPLAY: no reply (cursor $CUR) to: $1" >> "$CMDLOG"; return 1; fi
    eval "LAST_$key=$pick"
    LINE="$(sed -n "${pick}p" "$REC")"; [ "$pick" -le "$CUR" ] || set_cur "$pick"
    return 0
}
advance_events() {
    [ -f "${REC:-/nonexistent}" ] || return 0
    local nxt total; total="$(wc -l < "$REC" | tr -d ' ')"
    nxt="$(tail -n +"$((CUR + 1))" "$REC" | grep -n -m1 -E "$RE_REPLY" | cut -d: -f1)"
    if [ -z "$nxt" ]; then set_cur "$total"; else set_cur $((CUR + nxt - 1)); fi
}
sleep() {
    # virtual time: the deadlines of the gate's loops run out without waiting
    VMS=$((VMS + $(awk -v s="${1:-0}" 'BEGIN { printf "%d", s * 1000 }')))
    SECONDS=$((SECONDS + VMS / 1000)); VMS=$((VMS % 1000))
    advance_events
}
run_timed() {
    local label="$2"; shift 2
    [ -f "$out/$label.txt" ] || : > "$out/$label.txt"
    RC=0
    if grep -q '(timed out after' "$out/$label.txt" 2>/dev/null; then RC=124
    elif grep -qE '^(ls|cat|cp|mv|rm|touch|mkdir|rmdir|sh|xattr|tag): ' "$out/$label.txt" 2>/dev/null; then RC=1; fi
    # a command takes time: the events it causes appear
    advance_events
    case "$label" in remove*|cleanup-remove*) case "${root:-}" in "$WORK"/*) rm -rf "$root" ;; esac ;; esac
}
start_probe() {
    probe_run=$((probe_run + 1)); probe_out="$out/probe-$probe_run.out"; probe_err="$out/probe-$probe_run.err"; probe_times=""
    REC="$out/rec-$probe_run.out"; : > "$probe_out"; CUR=0
    probe_pid=$$; probe_started=$SECONDS; control_open=1
    note "started (replayed run $probe_run)"
}
# a stopped probe has printed everything it was going to
stop_probe() { [ -z "$probe_pid" ] || set_cur "$(wc -l < "$REC" | tr -d ' ')"; probe_pid=""; return 0; }
quit_probe() { [ -z "$probe_pid" ] || set_cur "$(wc -l < "$REC" | tr -d ' ')"; probe_pid=""; control_open=0; return 0; }
close_control() { control_open=0; }
running() { return 0; }
pgrep() { echo 99999; }
pkill() { return 0; }
log() { :; }
EOF
# the extended attribute flag of a file (ls -lO) is live filesystem state: assumed true, as recorded
body="$(printf '%s\n' "$body" | sed 's/^dataless() {.*/dataless() { return 0; }  # REPLAY: live fs flag, assumed/')"
printf '%s\n' "$body" >> "$work/replay.sh"
bash -n "$work/replay.sh" || { echo "replay script doesn't parse" >&2; exit 100; }
# T_* to 1 second (the stubs never wait), but only after the gate's constants
( cd "$work" && perl -e 'alarm 600; exec @ARGV' bash ${REPLAY_BASH_FLAGS:-} replay.sh > "$work/console.txt" 2>&1 ); echo "replay exit status: $?"
# the replayed report, its paths back to the recorded ones
sed "s#$work/cs#$orig_cs#g; s#$work/out#$rec#g" "$work/out/report.txt" > "$work/report.txt"
