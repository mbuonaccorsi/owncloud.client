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
# own entitlements, then the loose code (the VFS plugins), then the File Provider probe
# (Contents/MacOS/owncloud-fpprobe, when built) with the app's identifier and entitlements,
# so the system takes it for the app, then the app. Release signing and notarisation are
# not done here.
#
# Every build relinks the app and the probe and re-copies the extensions, which drops these
# signatures: build the mac_sign_dev target again after every build.
set -euo pipefail

die() { echo "sign_dev.sh: $*" >&2; exit 1; }

[ $# -eq 3 ] || die "usage: sign_dev.sh <app bundle> <identity> <entitlements dir>"
app="${1%/}"
identity="$2"
entitlements_dir="$3"

[ -f "$app/Contents/Info.plist" ] || die "not an app bundle: $app"
[ -f "$entitlements_dir/app.entitlements" ] || die "missing $entitlements_dir/app.entitlements"
main_executable="$app/Contents/MacOS/$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$app/Contents/Info.plist")"
bundle_id="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$app/Contents/Info.plist")"
# test/fileprovider: the live gates' probe
probe="$app/Contents/MacOS/owncloud-fpprobe"

shopt -s nullglob

# Checked before anything is signed:
# - every extension has configured entitlements (one without is left over from an earlier
#   configuration, e.g. BUILD_FILE_PROVIDER switched off);
# - an extension built with a peer team (OCFPTeamIdentifier, empty when built for ad hoc
#   signing) requires the app's signature to carry that team, and the app requires the
#   extension's: the signing identity has to be the one the build was configured with.
required_team=""; checked_team=0
for appex in "$app"/Contents/PlugIns/*.appex; do
    name="$(basename "$appex" .appex)"
    [ -f "$entitlements_dir/$name.entitlements" ] || die "no entitlements for $name.appex in $entitlements_dir: it isn't part of this configuration"
    peer_team="$(/usr/libexec/PlistBuddy -c 'Print :OCFPTeamIdentifier' "$appex/Contents/Info.plist" 2>/dev/null)" || continue
    checked_team=1; required_team="$peer_team"
    if [ "$identity" = "-" ] && [ -n "$peer_team" ]; then
        die "$(basename "$appex") was built to require team $peer_team, but the identity is ad hoc; reconfigure with the same OC_CODESIGN_IDENTITY you sign with, then build again"
    fi
    if [ "$identity" != "-" ] && [ -z "$peer_team" ]; then
        die "$(basename "$appex") was built for ad hoc signing (no peer team), but the identity is '$identity'; reconfigure with the same OC_CODESIGN_IDENTITY you sign with, then build again"
    fi
done

sign() {
    echo "Signing $1"
    codesign --force --sign "$identity" --timestamp=none "${@:2}" "$1"
}

# 1. App extensions. Re-signing drops their entitlements, so each gets its own back.
for appex in "$app"/Contents/PlugIns/*.appex; do
    name="$(basename "$appex" .appex)"
    sign "$appex" --entitlements "$entitlements_dir/$name.entitlements"
done

# 2. Loose code outside the extensions, except the main executable (signed with the app) and
#    the probe (step 3).
while IFS= read -r -d '' file; do
    [ "$file" != "$main_executable" ] || continue
    [ "$file" != "$probe" ] || continue
    if file -b "$file" | grep -q '^Mach-O'; then
        sign "$file"
    fi
done < <(find "$app/Contents" -name '*.appex' -prune -o -type f -print0)

# 3. The probe, as the app: the extension's peer check requires the app's identifier, and the
#    domain it adds should belong to the app (whether fileproviderd agrees is a live gate question).
if [ -f "$probe" ]; then
    sign "$probe" --identifier "$bundle_id" --entitlements "$entitlements_dir/app.entitlements"
fi

# 4. The app.
sign "$app" --entitlements "$entitlements_dir/app.entitlements"

# The peer team must be the team the identity actually signs with: the certificate's
# organisational unit, not the ID in parentheses in its name. Ad hoc: both empty.
if [ "$checked_team" = 1 ]; then
    signed_team="$(codesign -dv "$app" 2>&1 | sed -n 's/^TeamIdentifier=//p')"
    [ "$signed_team" != "not set" ] || signed_team=""
    if [ "$signed_team" != "$required_team" ]; then
        die "'$identity' signs with team '${signed_team}', but the build requires team '${required_team}' (OC_DEVELOPMENT_TEAM, or SOCKETAPI_TEAM_IDENTIFIER_PREFIX without its dot): set it to the certificate's team (its OU, not the ID in its name), reconfigure and build again"
    fi
fi

codesign --verify --strict --deep "$app"
echo "Signed $app with '$identity'"
