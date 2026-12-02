#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 ownCloud GmbH
#
# The macOS File Provider's CMake lists are explicit (no globbing, no EXISTS filters): a file that is not
# listed is silently not built, and a listed file that is gone breaks the configure only on a Mac. This checks
# the lists against the files on disk, so that a new file that is not listed (or a deleted one that still is)
# fails a test and not only a build on the other platform:
#   - src/plugins/vfs/mac: every .cpp/.mm is in vfs_mac_SRCS (or is the plugin factory), every entry exists,
#     and every header with a QObject (Q_OBJECT/Q_GADGET) is moc'ed: it is listed in the library, or its
#     .cpp/.mm of the same name is
#   - src/plugins/vfs/mac/test: every test*.cpp/.mm is registered, every registered test has its file
#   - test/fileprovider: the probe's files (probe/*.cpp, .mm, .h) are in CMakeLists.txt and every mentioned
#     file exists; the unit tests and the shell logic tests next to it are registered
#
# Usage: check_cmake_lists.sh [source root]       (default: the checkout this script is in)
# Exit status: the number of failed checks (at most 100). Runs on bash 3.2 and with BSD tools.
set -uo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
root="$(cd "${1:-$here/../..}" && pwd -P)"
mac="$root/src/plugins/vfs/mac"
fp="$root/test/fileprovider"
for f in "$mac/CMakeLists.txt" "$mac/test/CMakeLists.txt" "$fp/CMakeLists.txt"; do
    [ -f "$f" ] || { echo "no $f" >&2; exit 100; }
done

passed=0; failed=0
ok() { passed=$((passed + 1)); }
bad() { failed=$((failed + 1)); printf 'FAIL: %s\n' "$1" >&2; [ -z "${2:-}" ] || printf '%s\n' "$2" | sed 's/^/      /' >&2; }

# same_set <description> <what is on disk> <what is listed> <name of the first> <name of the second>
same_set() {
    local only_a only_b
    only_a="$(comm -23 <(printf '%s\n' "$2") <(printf '%s\n' "$3") | grep .)"
    only_b="$(comm -13 <(printf '%s\n' "$2") <(printf '%s\n' "$3") | grep .)"
    if [ -z "$only_a" ] && [ -z "$only_b" ]; then ok; else
        bad "$1" "$([ -z "$only_a" ] || printf 'only %s: %s\n' "$4" "$(printf '%s' "$only_a" | tr '\n' ' ')")$([ -z "$only_b" ] || printf 'only %s: %s' "$5" "$(printf '%s' "$only_b" | tr '\n' ' ')")"
    fi
}

# ---------------------------------------------------------------------------------------------
# the plugin
# ---------------------------------------------------------------------------------------------

listed="$(awk '{ sub(/#.*/, "") } /set\(vfs_mac_SRCS/ { on = 1; next } on && /\)/ { exit } on { for (i = 1; i <= NF; i++) print $i }' "$mac/CMakeLists.txt" | sort -u)"
[ -n "$listed" ] && ok || bad "vfs_mac_SRCS is empty or not found in $mac/CMakeLists.txt"
disk="$(cd "$mac" && ls -1 *.cpp *.mm 2>/dev/null | grep -vx 'vfs_mac_plugin_factory.cpp' | sort -u)"
same_set "src/plugins/vfs/mac: the sources on disk are the vfs_mac_SRCS (the plugin factory aside)" "$disk" "$listed" "on disk" "in vfs_mac_SRCS"
grep -qE 'add_vfs_plugin\(NAME macfileprovider SRC vfs_mac_plugin_factory\.cpp' "$mac/CMakeLists.txt" && [ -f "$mac/vfs_mac_plugin_factory.cpp" ] && ok \
    || bad "the plugin factory is vfs_mac_plugin_factory.cpp in add_vfs_plugin, and it exists"

# headers with a QObject: moc'ed when listed in the library, or when the source of the same name is built
library_headers="$(awk '{ sub(/#.*/, "") } /add_library\(vfs_plugin_mac_static/ { on = 1; next } on && /\)/ { exit } on { for (i = 1; i <= NF; i++) if ($i ~ /\.h$/) print $i }' "$mac/CMakeLists.txt")"
for h in $(cd "$mac" && grep -lE 'Q_OBJECT|Q_GADGET' *.h 2>/dev/null); do
    base="${h%.h}"
    if printf '%s\n' "$library_headers" | grep -qx "$h" || printf '%s\n' "$listed" | grep -qxE "$base\.(cpp|mm)"; then ok; else
        bad "$h has a QObject, but neither is it listed in the library nor is $base.cpp/.mm in vfs_mac_SRCS: automoc would not run on it"
    fi
done
for h in $library_headers; do [ -f "$mac/$h" ] && ok || bad "the library lists $h, which does not exist"; done

# ---------------------------------------------------------------------------------------------
# its tests
# ---------------------------------------------------------------------------------------------

t="$mac/test"
registered="$(awk '{ sub(/#.*/, "") } /set\(_vfs_mac_tests/ { on = 1; next } on && /\)/ { exit } on { for (i = 1; i <= NF; i++) print tolower($i) }' "$t/CMakeLists.txt" | sort -u)"
[ -n "$registered" ] && ok || bad "_vfs_mac_tests is empty or not found in $t/CMakeLists.txt"
# the Objective-C++ tests are registered by hand: ecm_add_test(test<name>.mm
mm_registered="$(sed -n 's/^[[:space:]]*ecm_add_test(test\([a-z0-9_]*\)\.mm.*/\1/p' "$t/CMakeLists.txt" | sort -u)"
cpp_on_disk="$(cd "$t" && ls -1 test*.cpp 2>/dev/null | sed 's/^test//; s/\.cpp$//' | sort -u)"
mm_on_disk="$(cd "$t" && ls -1 test*.mm 2>/dev/null | sed 's/^test//; s/\.mm$//' | sort -u)"
same_set "src/plugins/vfs/mac/test: the test*.cpp on disk are the _vfs_mac_tests" "$cpp_on_disk" "$registered" "on disk" "registered"
same_set "src/plugins/vfs/mac/test: the test*.mm on disk are the ecm_add_test(...mm) ones" "$mm_on_disk" "$mm_registered" "on disk" "registered"
# the name of an Objective-C++ test must also be in the loop that links it to the plugin
for n in $mm_registered; do
    grep -qiE "LISTS _vfs_mac_tests ITEMS .*$n" "$t/CMakeLists.txt" && ok || bad "test$n.mm is registered, but not in the foreach that links it with vfs_plugin_mac_static"
done

# ---------------------------------------------------------------------------------------------
# the probe and the gates' tests
# ---------------------------------------------------------------------------------------------

mentioned="$(grep -o 'probe/[A-Za-z0-9_]*\.\(cpp\|mm\|h\)' "$fp/CMakeLists.txt" | sort -u)"
probe_disk="$(cd "$fp" && ls -1 probe/*.cpp probe/*.mm probe/*.h 2>/dev/null | sort -u)"
same_set "test/fileprovider: the probe's files on disk are the ones CMakeLists.txt names" "$probe_disk" "$mentioned" "on disk" "in CMakeLists.txt"
for n in $(sed -n 's/^owncloud_add_test(\([A-Za-z0-9_]*\).*/\1/p' "$fp/CMakeLists.txt"); do
    lower="$(printf '%s' "$n" | tr 'A-Z' 'a-z')"
    [ -f "$fp/test$lower.cpp" ] && ok || bad "owncloud_add_test($n) but there is no test/fileprovider/test$lower.cpp"
done
for f in $(cd "$fp" && ls -1 test*.cpp 2>/dev/null); do
    n="${f#test}"; n="${n%.cpp}"
    if grep -qiE "(owncloud_add_test\($n[ )]|ecm_add_test\($f)" "$fp/CMakeLists.txt"; then ok; else bad "test/fileprovider/$f is not registered in CMakeLists.txt"; fi
done
for f in $(cd "$fp" && ls -1 test_*.sh 2>/dev/null); do
    grep -qF "$f" "$fp/CMakeLists.txt" && ok || bad "test/fileprovider/$f is not registered with add_test in CMakeLists.txt"
done
for f in $(sed -n 's/.*CMAKE_CURRENT_SOURCE_DIR}\/\(test_[A-Za-z0-9_]*\.sh\).*/\1/p' "$fp/CMakeLists.txt"); do
    [ -f "$fp/$f" ] && ok || bad "CMakeLists.txt registers $f, which does not exist"
done

echo "$passed checks passed, $failed failed"
[ "$failed" -le 100 ] && exit "$failed" || exit 100
