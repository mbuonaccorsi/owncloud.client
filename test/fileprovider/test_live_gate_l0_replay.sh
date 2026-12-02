#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 ownCloud GmbH
#
# live_gate_l0.sh over a RECORDED run: replay/l0-run/ holds what a real L0 run on a Mac wrote (the probe's
# events of both runs, the outputs of the ls and cat commands, the removal's), without the logs. replay_gate.sh
# runs the gate's own steps and its library over them, with no probe, no app and no File Provider, and this
# test compares every step's verdict and every sub-check with what the recorded run's report said (expected-checks.txt,
# taken from that report; the process id and the timings aside). Then each of the recorded files is spoilt in the
# way a regression of the system would spoil it, and the gate must say so: a replay that cannot fail proves nothing.
#
# live_gate_l0.sh has no other logic test: L1 and L2 have theirs (test_live_gate_l1_logic.sh, ...l2_logic.sh).
#
# Usage: test_live_gate_l0_replay.sh      (a few seconds)
# Env:   OC_TEST_KEEP=1  keep the scratch directory
# Exit status: the number of failed checks (at most 100).
set -uo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
fixture="$here/replay/l0-run"
work="$(mktemp -d "${TMPDIR:-/tmp}/oc-l0-replay.XXXXXX")"
work="$(cd "$work" && pwd -P)"
trap 'if [ "${OC_TEST_KEEP:-0}" = 1 ]; then echo "kept $work"; else rm -rf "$work"; fi' EXIT
trap 'exit 130' INT TERM

passed=0; failed=0
pass() { passed=$((passed + 1)); }
fail() { failed=$((failed + 1)); printf 'FAIL: %s\n' "$1" >&2; [ -z "${2:-}" ] || printf '      %s\n' "$(printf '%s' "$2" | head -c 1500)" >&2; }
section() { printf '\n== %s\n' "$1"; }
assert_eq() { if [ "$2" = "$3" ]; then pass; else fail "$1" "expected '$2', got '$3'"; fi; }
assert_contains() { case "$2" in *"$3"*) pass ;; *) fail "$1" "expected to contain '$3', got: $2" ;; esac; }

# norm <report>: the verdict of each step and each of its sub-checks, without timings and process ids
norm() { grep -E '^(-- Step [0-9]+:|   (ok|FAIL) )' "$1" | sed -E 's/[0-9]+(ms|s)([^a-zA-Z]|$)/Nt\2/g; s/pid [0-9]+/pid N/; s/^(-- Step [0-9]+: [A-Z]+).*/\1/'; }

# replay <name> [<file to spoil> <sed script>]: the fixture, optionally with one file rewritten (and AFTER, a command
# run in the copy); REPORT = the replayed report
replay() {
    local d="$work/$1-rec"
    rm -rf "$d"; cp -R "$fixture" "$d"
    if [ -n "${2:-}" ]; then sed -i '' "$3" "$d/$2" || { fail "$1: the spoilt file $2 can be rewritten"; return 1; }; cmp -s "$fixture/$2" "$d/$2" && { fail "$1: the rewrite of $2 changed it (the test would prove nothing)"; return 1; }; fi
    [ -z "${AFTER:-}" ] || (cd "$d" && eval "$AFTER")
    cp "$fixture/expected-checks.txt" "$d/report.txt"   # replay_gate.sh keeps the recorded report next to the replayed one
    OUT="$("$here/replay_gate.sh" l0 "$d" "$work/$1" 2>&1)"; RC=$?
    REPORT="$work/$1/report.txt"
    [ -s "$REPORT" ] || { fail "$1: the replay wrote a report" "$OUT"; return 1; }
}
verdict() { sed -n "s/^-- Step $1: \([A-Z]*\).*/\1/p" "$REPORT"; }

section "the recorded run (L0, 9/9 PASS), replayed through the gate"
if replay recorded; then
    assert_eq "every step's verdict and every sub-check as in the recorded report" "$(cat "$fixture/expected-checks.txt")" "$(norm "$REPORT")"
    assert_contains "the gate says PASS" "$(cat "$REPORT")" "Live Gate L0: PASS"
    assert_contains "the domain is removed" "$(cat "$REPORT")" "Domain fpprobe-static: removed"
    assert_eq "no step but the nine" "1 2 3 4 5 6 7 8 9" "$(sed -n 's/^-- Step \([0-9]*\):.*/\1/p' "$REPORT" | tr '\n' ' ' | sed 's/ $//')"
fi

section "spoilt recordings: the gate must notice"
if replay no-fetch probe-1.out '/^FETCH id=probe-hello$/d'; then
    assert_eq "no FETCH of hello.txt: step 5 FAIL" "FAIL" "$(verdict 5)"
    assert_contains "... naming the event" "$(cat "$REPORT")" "FAIL FETCH id=probe-hello"
    assert_contains "... and the run FAIL" "$(cat "$REPORT")" "Live Gate L0: FAIL (1)"
fi
if replay no-hello-listed ls-probe.txt '/^hello.txt$/d'; then
    assert_eq "hello.txt missing in the listing: step 3 FAIL" "FAIL" "$(verdict 3)"
fi
if replay wrong-bytes hello.read 's/hello/HELLO/'; then
    assert_eq "other bytes for hello.txt: step 4 FAIL" "FAIL" "$(verdict 4)"
fi
if replay no-root-entry ls-root.txt '/^probe$/d'; then
    assert_eq "the domain root without probe: step 2 FAIL" "FAIL" "$(verdict 2)"
fi
if replay offline-ls-lost ls-probe-offline.txt '/^hello.txt$/d'; then
    assert_eq "ls without the probe loses hello.txt: step 6 FAIL" "FAIL" "$(verdict 6)"
fi
if replay no-reconnect probe-2.out '/^CONNECTED$/d'; then
    assert_eq "the restarted probe never connects: step 7 FAIL" "FAIL" "$(verdict 7)"
fi
if replay no-bell probe-2.out '/^ENUMERATE container=probe-unlisted$/d'; then
    assert_eq "the unlisted folder is never enumerated: step 8 FAIL" "FAIL" "$(verdict 8)"
fi
if replay switched-off probe-1.out 's/^DOMAIN_USER_ENABLED$/DOMAIN_USER_DISABLED/'; then
    assert_eq "the provider switched off: step 1 FAIL" "FAIL" "$(verdict 1)"
    assert_eq "... steps 2-8 are skipped" "SKIP SKIP SKIP SKIP SKIP SKIP SKIP" "$(for s in 2 3 4 5 6 7 8; do verdict $s; done | tr '\n' ' ' | sed 's/ $//')"
fi
if replay not-removed remove-1.txt 's/^DOMAIN_REMOVED$/DOMAIN_NOT_FOUND/'; then
    # one answer, then the retries find no file: --remove failed, and nothing confirms the domain is gone
    assert_eq "--remove answers once, then fails: step 9 FAIL" "FAIL" "$(verdict 9)"
    assert_contains "... the cleanup is not confirmed" "$(cat "$REPORT")" "CLEANUP FAILED: domain fpprobe-static is not confirmed gone"
fi
# L0's step 9 wants DOMAIN_REMOVED itself: a domain that --remove never finds (and no addDomain is pending) is gone for the
# cleanup, which does not count it as a failure, and still no pass for the step (unlike L1 and L2, ABSENT_IS_GONE=0)
if AFTER='cp remove-1.txt remove-2.txt; cp remove-1.txt remove-3.txt' replay absent remove-1.txt 's/^DOMAIN_REMOVED$/DOMAIN_NOT_FOUND/'; then
    assert_eq "--remove never finds the domain: step 9 FAIL" "FAIL" "$(verdict 9)"
    assert_contains "... the domain is absent" "$(cat "$REPORT")" "Domain fpprobe-static: absent"
    assert_contains "... one failure, and not a failed cleanup" "$(cat "$REPORT")" "Live Gate L0: FAIL (1)"
    case "$(cat "$REPORT")" in *"CLEANUP FAILED"*) fail "an absent domain is no failed cleanup" ;; *) pass ;; esac
fi

echo
echo "$passed passed, $failed failed"
[ "$failed" -le 100 ] && exit "$failed" || exit 100
