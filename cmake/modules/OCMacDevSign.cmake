# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 ownCloud GmbH

# Development signing of the macOS app bundle: the mac_sign_dev target, not part of ALL.
#
# admin/osx/sign_dev.sh signs inside out with OC_CODESIGN_IDENTITY ("-" is ad hoc),
# without --deep and without the hardened runtime: each .appex in Contents/PlugIns
# with its entitlements, then the loose plugins, then the File Provider probe of the
# live gates (test/fileprovider, when built: it adds itself as a dependency) with the
# app's identifier and entitlements, then the app with admin/osx/owncloud.entitlements.in.
# A later build re-copies the ad hoc signed extensions and relinks the app and the
# probe, so sign again after every build.
# Release signing and notarisation are not done here.

include_guard(GLOBAL)

# global, for oc_mac_dev_sign_appex calls from any directory
set(OC_MAC_DEV_SIGN_ENTITLEMENTS_DIR "${CMAKE_BINARY_DIR}/mac_sign_dev" CACHE INTERNAL "")

# written afresh on every configure: an extension no longer configured has no entitlements,
# and sign_dev.sh refuses to sign it
file(REMOVE_RECURSE "${OC_MAC_DEV_SIGN_ENTITLEMENTS_DIR}")
configure_file("${PROJECT_SOURCE_DIR}/admin/osx/owncloud.entitlements.in" "${OC_MAC_DEV_SIGN_ENTITLEMENTS_DIR}/app.entitlements" @ONLY)

add_custom_target(mac_sign_dev
    COMMAND "${PROJECT_SOURCE_DIR}/admin/osx/sign_dev.sh" "$<TARGET_BUNDLE_DIR:owncloud>" "${OC_CODESIGN_IDENTITY}" "${OC_MAC_DEV_SIGN_ENTITLEMENTS_DIR}"
    COMMENT "Signing the app bundle for development with '${OC_CODESIGN_IDENTITY}'"
    VERBATIM)
add_dependencies(mac_sign_dev owncloud)

# oc_mac_dev_sign_appex(<target> <name> <entitlements file>)
#
# <name>.appex, which <target> copies into Contents/PlugIns, is signed with <entitlements file>.
# The Xcode variables $(OC_SOCKETAPI_TEAM_IDENTIFIER_PREFIX) and $(OC_APPLICATION_REV_DOMAIN)
# in it are replaced by their CMake values (codesign doesn't expand them, Xcode does).
function(oc_mac_dev_sign_appex target name entitlements)
    file(READ "${entitlements}" _content)
    string(REPLACE "$(OC_SOCKETAPI_TEAM_IDENTIFIER_PREFIX)" "${SOCKETAPI_TEAM_IDENTIFIER_PREFIX}" _content "${_content}")
    string(REPLACE "$(OC_APPLICATION_REV_DOMAIN)" "${APPLICATION_REV_DOMAIN}" _content "${_content}")
    if(_content MATCHES "\\$\\(")
        message(FATAL_ERROR "${entitlements} uses an Xcode variable oc_mac_dev_sign_appex doesn't know")
    endif()
    file(WRITE "${OC_MAC_DEV_SIGN_ENTITLEMENTS_DIR}/${name}.entitlements" "${_content}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${entitlements}")
    add_dependencies(mac_sign_dev ${target})
endfunction()
