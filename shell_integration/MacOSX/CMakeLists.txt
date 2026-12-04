if(APPLE)
set(OC_OEM_SHARE_ICNS "${CMAKE_BINARY_DIR}/src/gui/${APPLICATION_ICON_NAME}.icns")

if (CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(XCODE_CONFIG "Debug")
else()
    set(XCODE_CONFIG "Release")
endif()

# The project hard-codes a team; override it only when one is configured.
set(_findersync_team_arg)
if(OC_EFFECTIVE_DEVELOPMENT_TEAM)
    set(_findersync_team_arg "DEVELOPMENT_TEAM=${OC_EFFECTIVE_DEVELOPMENT_TEAM}")
endif()

# The bundle identifier and application group need to have compatible values with the client
# to be able to open a Mach port across the extension's sandbox boundary.
# Pass the info through the xcodebuild command line and make sure that the project uses
# those user-defined settings to build the plist.
# The extension has the client's minimum macOS (also set in the Xcode project).
add_custom_target( mac_overlayplugin ALL
    xcodebuild -project ${CMAKE_SOURCE_DIR}/shell_integration/MacOSX/OwnCloudFinderSync/OwnCloudFinderSync.xcodeproj
        -target FinderSyncExt -configuration "${XCODE_CONFIG}" "SYMROOT=${CMAKE_CURRENT_BINARY_DIR}"
        "OC_OEM_SHARE_ICNS=${OC_OEM_SHARE_ICNS}"
        "OC_APPLICATION_NAME=${APPLICATION_NAME}"
        "OC_APPLICATION_REV_DOMAIN=${APPLICATION_REV_DOMAIN}"
        "OC_SOCKETAPI_TEAM_IDENTIFIER_PREFIX=${SOCKETAPI_TEAM_IDENTIFIER_PREFIX}"
        "MACOSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET}"
        ${_findersync_team_arg}
    COMMENT building Mac Overlay icons
    VERBATIM)
add_dependencies(mac_overlayplugin owncloud) # for the ownCloud.icns to be generated
add_custom_command(TARGET mac_overlayplugin POST_BUILD COMMAND ${CMAKE_COMMAND}
    ARGS -E copy_directory "${CMAKE_CURRENT_BINARY_DIR}/${XCODE_CONFIG}/FinderSyncExt.appex" "$<TARGET_FILE_DIR:owncloud>/../PlugIns/FinderSyncExt.appex" MAIN_DEPENDENCY "${mac_overlayplugin}")

include(OCMacDevSign)
oc_mac_dev_sign_appex(mac_overlayplugin FinderSyncExt "${CMAKE_SOURCE_DIR}/shell_integration/MacOSX/OwnCloudFinderSync/FinderSyncExt/FinderSyncExt.entitlements")

# The live gates' probe (test/fileprovider) is built only with both options. Switched off in an
# existing build dir (test/ isn't even processed without BUILD_TESTING), an earlier probe would
# stay in Contents/MacOS, outdated, and mac_sign_dev would sign it as the app: remove it.
if(NOT (BUILD_TESTING AND BUILD_FILE_PROVIDER))
    add_custom_target(fpprobe_remove ALL
        COMMAND ${CMAKE_COMMAND} -E rm -f "$<TARGET_FILE_DIR:owncloud>/owncloud-fpprobe"
        VERBATIM)
    add_dependencies(fpprobe_remove owncloud)
    add_dependencies(mac_sign_dev fpprobe_remove)
endif()

if(BUILD_FILE_PROVIDER)
    add_subdirectory(OwnCloudFileProvider)
else()
    # BUILD_FILE_PROVIDER switched off in an existing build dir: remove what earlier builds
    # put into the bundle, so the app neither offers the mode nor gets the extension signed
    set(_fp_leftovers "$<TARGET_BUNDLE_CONTENT_DIR:owncloud>/PlugIns/FileProviderExt.appex")
    # the plugin stays when the mac plugin was requested explicitly
    if(NOT "mac" IN_LIST VIRTUAL_FILE_SYSTEM_PLUGINS)
        set(_fp_plugin "${CMAKE_SHARED_MODULE_PREFIX}ownCloud_vfs_macfileprovider${CMAKE_SHARED_MODULE_SUFFIX}")
        list(APPEND _fp_leftovers
            "$<TARGET_BUNDLE_CONTENT_DIR:owncloud>/PlugIns/${_fp_plugin}"
            "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/${_fp_plugin}")
    endif()
    add_custom_target(mac_fileprovider_remove ALL
        COMMAND ${CMAKE_COMMAND} -E rm -rf ${_fp_leftovers}
        VERBATIM)
    add_dependencies(mac_fileprovider_remove owncloud)
    add_dependencies(mac_sign_dev mac_fileprovider_remove)
endif()

endif()

