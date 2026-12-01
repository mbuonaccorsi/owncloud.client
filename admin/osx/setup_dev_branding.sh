#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 ownCloud GmbH
#
# Give a local build its own identity, so it doesn't collide with an installed ownCloud
# client: writes the gitignored branding/OEM.cmake ("ownCloud Dev", owncloud-dev, the
# given bundle id, no updater) and branding/theme, the stock theme as a branded theme.
#
# Usage: setup_dev_branding.sh <reverse domain>   e.g. com.example.owncloud-dev
#
# THEME.cmake caches the theme directory: configure a new build directory afterwards.
set -euo pipefail

die() { echo "setup_dev_branding.sh: $*" >&2; exit 1; }

[ $# -eq 1 ] || die "usage: setup_dev_branding.sh <reverse domain>"
rev_domain="$1"
[[ "$rev_domain" =~ ^[A-Za-z0-9-]+(\.[A-Za-z0-9-]+)+$ ]] || die "not a reverse domain: $rev_domain"
[ "$rev_domain" != "com.owncloud.desktopclient" ] || die "$rev_domain is the stock identity"

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd -P)"
stock="$root/src/resources/theme"
branding="$root/branding"
theme="$branding/theme"
marker="# Written by admin/osx/setup_dev_branding.sh"
theme_marker="$theme/.written-by-setup_dev_branding"

# Replace only what this script wrote.
if [ -e "$branding/OEM.cmake" ] && ! grep -qxF "$marker" "$branding/OEM.cmake"; then
    die "$branding/OEM.cmake exists and was not written by this script; not replacing it"
fi
if [ -e "$theme" ] && [ ! -L "$theme" ] && [ ! -f "$theme_marker" ]; then
    die "$theme exists and was not written by this script; not replacing it"
fi

mkdir -p "$branding"
cat > "$branding/OEM.cmake" <<OEM
$marker
# Local development identity. Not committed: /branding/ is in .gitignore.
include("\${CMAKE_SOURCE_DIR}/OWNCLOUD.cmake")   # start from the stock values

set(APPLICATION_NAME       "ownCloud Dev")
set(APPLICATION_SHORTNAME  "ownCloudDev")
set(APPLICATION_EXECUTABLE "owncloud-dev")
set(APPLICATION_REV_DOMAIN "$rev_domain")
# APPLICATION_ICON_NAME stays "owncloud" (inherited), so the stock icons are found.

# No updater: it would offer the stock client from updates.owncloud.com as an update.
set(WITHOUT_AUTO_UPDATER ON)
OEM

# A branded theme must provide files the stock build only has as aliases in
# src/resources/core_theme.qrc (theme/<variant>/state-<state>.svg). So branding/theme
# is a directory of symlinks to the stock files, plus one symlink per alias. The links
# are relative, so they survive moving the checkout.

# link <path in branding/theme> <path in src/resources/theme>
link() {
    local up="../../src/resources/theme/" rest="$1"
    while [ "${rest#*/}" != "$rest" ]; do
        up="../$up"
        rest="${rest#*/}"
    done
    mkdir -p "$theme/$(dirname "$1")"
    ln -sfn "$up$2" "$theme/$1"
}

rm -rf "$theme"
mkdir -p "$theme"
: > "$theme_marker"
(cd "$stock" && find . -type f) | while IFS= read -r file; do
    file="${file#./}"
    link "$file" "$file"
done
aliases=0
while read -r alias file; do
    [ -f "$stock/$file" ] || die "core_theme.qrc names a missing file: $file"
    link "$alias" "$file"
    aliases=$((aliases + 1))
done < <(sed -n 's|.*<file alias="theme/\([^"]*\)">theme/\([^<]*\)</file>.*|\1 \2|p' "$root/src/resources/core_theme.qrc")
[ "$aliases" -gt 0 ] || die "no theme aliases found in src/resources/core_theme.qrc"

echo "Wrote $branding/OEM.cmake ($rev_domain) and $theme ($aliases aliases)."
echo "Configure a new build directory: an existing one keeps its cached OEM_THEME_DIR."
