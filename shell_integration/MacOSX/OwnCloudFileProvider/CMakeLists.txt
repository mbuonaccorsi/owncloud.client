# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 ownCloud GmbH

# The File Provider extension, built by xcodebuild and copied into the app bundle.
# The bundle id and the App Group must match what the client's mac VFS plugin
# uses (src/plugins/vfs/mac/CMakeLists.txt: OC_FP_EXTENSION_BUNDLE_ID, OC_FP_APP_GROUP).

configure_file(FileProviderExt/FileProviderExt.entitlements.in "${CMAKE_CURRENT_BINARY_DIR}/FileProviderExt.entitlements" @ONLY)

set(_fp_xcode_args)
if(CMAKE_OSX_ARCHITECTURES)
    string(REPLACE ";" " " _fp_archs "${CMAKE_OSX_ARCHITECTURES}")
    list(APPEND _fp_xcode_args "ARCHS=${_fp_archs}" "ONLY_ACTIVE_ARCH=NO")
endif()

# Its own SYMROOT: two xcodebuild runs sharing one race.
add_custom_target(mac_fileprovider ALL
    xcodebuild -project ${CMAKE_CURRENT_SOURCE_DIR}/OwnCloudFileProvider.xcodeproj
        -target FileProviderExt -configuration "${XCODE_CONFIG}" "SYMROOT=${CMAKE_CURRENT_BINARY_DIR}"
        "OC_APPLICATION_NAME=${APPLICATION_NAME}"
        "OC_APPLICATION_REV_DOMAIN=${APPLICATION_REV_DOMAIN}"
        "OC_SOCKETAPI_TEAM_IDENTIFIER_PREFIX=${SOCKETAPI_TEAM_IDENTIFIER_PREFIX}"
        "MACOSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET}"
        ${_fp_xcode_args}
        "MARKETING_VERSION=${MIRALL_VERSION_STRING}"
        "CURRENT_PROJECT_VERSION=${MIRALL_VERSION_FULL}"
        "DEVELOPMENT_TEAM=${OC_EFFECTIVE_DEVELOPMENT_TEAM}"
        "OC_FP_PEER_TEAM_ID=${OC_FP_PEER_TEAM}"
        "CODE_SIGN_IDENTITY=-"
        "CODE_SIGN_ENTITLEMENTS=${CMAKE_CURRENT_BINARY_DIR}/FileProviderExt.entitlements"
    COMMENT "Building the File Provider extension"
    VERBATIM)
add_dependencies(mac_fileprovider owncloud) # the bundle it is copied into
# replace, don't merge: files left over from an earlier build would break the signature
add_custom_command(TARGET mac_fileprovider POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E rm -rf "$<TARGET_FILE_DIR:owncloud>/../PlugIns/FileProviderExt.appex"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_BINARY_DIR}/${XCODE_CONFIG}/FileProviderExt.appex" "$<TARGET_FILE_DIR:owncloud>/../PlugIns/FileProviderExt.appex"
    VERBATIM)

oc_mac_dev_sign_appex(mac_fileprovider FileProviderExt "${CMAKE_CURRENT_BINARY_DIR}/FileProviderExt.entitlements")
