#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 ownCloud GmbH
#
# Install a development build signed by the mac_sign_dev target.
#
# Usage: install_dev.sh [--register] <app bundle> [destination dir]   (default: /Applications)
#
# File Provider refuses an app run from a translocated location, and autostart is only
# set up for apps in /Applications. The app is copied with ditto, which keeps the
# signature, and is not started.
#
# --register  also register the installed copy: lsregister -f -R <copy>, then
#             pluginkit -a <copy>/Contents/PlugIns/FileProviderExt.appex. A copy is otherwise
#             unknown to fileproviderd until something registers it, and addDomain fails with
#             FP -2001 (underlying -2014). The app and the live gates' probe register it
#             themselves before their first addDomain; this is for doing it by hand.
#             lsregister and pluginkit are taken from PATH first (test_dev_packaging.sh stubs them).
set -euo pipefail

die() { echo "install_dev.sh: $*" >&2; exit 1; }

register=0
if [ "${1:-}" = "--register" ]; then register=1; shift; fi
[ $# -ge 1 ] && [ $# -le 2 ] || die "usage: install_dev.sh [--register] <app bundle> [destination dir]"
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

if [ "$register" = 1 ]; then
    lsregister="$(command -v lsregister || echo /System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister)"
    pluginkit="$(command -v pluginkit || echo /usr/bin/pluginkit)"
    appex="$dest/Contents/PlugIns/FileProviderExt.appex"
    "$lsregister" -f -R "$dest" || die "lsregister -f -R $dest failed"
    if [ -d "$appex" ]; then
        "$pluginkit" -a "$appex" || die "pluginkit -a $appex failed"
        echo "Registered $dest and its File Provider extension"
    else
        echo "Registered $dest (it has no File Provider extension)"
    fi
fi
