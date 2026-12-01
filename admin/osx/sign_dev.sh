#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 ownCloud GmbH
#
# Development signing of the client's app bundle; the mac_sign_dev CMake target runs it
# (cmake/modules/OCMacDevSign.cmake).
#
# Usage: sign_dev.sh <app bundle> <identity> <entitlements dir>
#   <identity>          a codesign identity, "-" for ad hoc
#   <entitlements dir>  app.entitlements for the app and <Name>.entitlements for every
#                       <Name>.appex in Contents/PlugIns
#
# Inside out, without --deep and without the hardened runtime: the extensions with their
# own entitlements, then the loose code (the VFS plugins), then the app. Release signing
# and notarisation are not done here.
set -euo pipefail

die() { echo "sign_dev.sh: $*" >&2; exit 1; }

[ $# -eq 3 ] || die "usage: sign_dev.sh <app bundle> <identity> <entitlements dir>"
app="${1%/}"
identity="$2"
entitlements_dir="$3"

[ -f "$app/Contents/Info.plist" ] || die "not an app bundle: $app"
[ -f "$entitlements_dir/app.entitlements" ] || die "missing $entitlements_dir/app.entitlements"
main_executable="$app/Contents/MacOS/$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$app/Contents/Info.plist")"

sign() {
    echo "Signing $1"
    codesign --force --sign "$identity" --timestamp=none "${@:2}" "$1"
}

shopt -s nullglob

# 1. App extensions. Re-signing drops their entitlements, so each gets its own back.
for appex in "$app"/Contents/PlugIns/*.appex; do
    name="$(basename "$appex" .appex)"
    [ -f "$entitlements_dir/$name.entitlements" ] || die "no entitlements for $name.appex in $entitlements_dir"
    sign "$appex" --entitlements "$entitlements_dir/$name.entitlements"
done

# 2. Loose code outside the extensions, except the main executable (signed with the app).
while IFS= read -r -d '' file; do
    [ "$file" != "$main_executable" ] || continue
    if file -b "$file" | grep -q '^Mach-O'; then
        sign "$file"
    fi
done < <(find "$app/Contents" -name '*.appex' -prune -o -type f -print0)

# 3. The app.
sign "$app" --entitlements "$entitlements_dir/app.entitlements"

codesign --verify --strict --deep "$app"
echo "Signed $app with '$identity'"
