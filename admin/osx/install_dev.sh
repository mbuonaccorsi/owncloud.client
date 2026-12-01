#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 ownCloud GmbH
#
# Install a development build signed by the mac_sign_dev target.
#
# Usage: install_dev.sh <app bundle> [destination dir]   (default: /Applications)
#
# File Provider refuses an app run from a translocated location, and autostart is only
# set up for apps in /Applications. The app is copied with ditto, which keeps the
# signature, and is not started.
set -euo pipefail

die() { echo "install_dev.sh: $*" >&2; exit 1; }

[ $# -ge 1 ] && [ $# -le 2 ] || die "usage: install_dev.sh <app bundle> [destination dir]"
app="${1%/}"
dest_dir="${2:-/Applications}"

[ -f "$app/Contents/Info.plist" ] || die "not an app bundle: $app"
bundle_id="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$app/Contents/Info.plist")"

# The stock identity would share File Provider domains, settings and keychain entries
# with an installed ownCloud client.
[ "$bundle_id" != "com.owncloud.desktopclient" ] || die "$app has the stock bundle id $bundle_id; build with admin/osx/setup_dev_branding.sh first"

codesign --verify --strict --deep "$app" || die "$app is not validly signed; build the mac_sign_dev target after the last build"

[ -d "$dest_dir" ] || die "no such directory: $dest_dir"
dest="$dest_dir/$(basename "$app")"
if [ -e "$dest" ]; then
    [ "$(/bin/realpath "$dest")" != "$(/bin/realpath "$app")" ] || die "$app is already at $dest; install from the build directory"
    installed_id="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$dest/Contents/Info.plist" 2>/dev/null || true)"
    [ "$installed_id" = "$bundle_id" ] || die "$dest exists and is not $bundle_id (it is '${installed_id}'); not replacing it"
    rm -rf "$dest"
fi
ditto "$app" "$dest"
codesign --verify --strict --deep "$dest"
echo "Installed $bundle_id to $dest (not started)"
