# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 ownCloud GmbH
if(APPLE)
    # an explicit list (src/plugins/vfs/CMakeLists.txt: no globbing): a new file must be added here
    set(vfs_mac_SRCS
        vfs_mac.cpp
        itemconversion.cpp
        itemstore.cpp
        remotelisting.cpp
        transfermanager.cpp
        conflictpolicy.cpp
        spacebackend.cpp
        remotechangescanner.cpp
        domaincontroller.cpp
        fileproviderhost_loopback.cpp
        fileproviderhost_factory.cpp
        fileproviderhost_mac.mm
        xpcbackendadapter_mac.mm
    )
    set_source_files_properties(fileproviderhost_mac.mm xpcbackendadapter_mac.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")

    add_library(vfs_plugin_mac_static OBJECT
        ${vfs_mac_SRCS}
        # the contracts: listed so that automoc handles the QObjects declared in headers only
        fptypes.h
        backendservice.h
        spaceservice.h
        fileproviderhost.h
        itemstore.h
    )

    apply_common_target_settings(vfs_plugin_mac_static)

    target_include_directories(vfs_plugin_mac_static PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${PROJECT_SOURCE_DIR}/shell_integration/MacOSX/OwnCloudFileProvider/Shared
    )

    target_compile_definitions(vfs_plugin_mac_static PUBLIC
        OC_FP_APP_GROUP="${SOCKETAPI_TEAM_IDENTIFIER_PREFIX}${APPLICATION_REV_DOMAIN}"
        OC_FP_EXTENSION_BUNDLE_ID="${APPLICATION_REV_DOMAIN}.FileProviderExt"
        OC_FP_TEAM_ID="${OC_FP_PEER_TEAM}"
    )
    if(BUILD_TESTING)
        # createFileProviderHost() honours OWNCLOUD_FILEPROVIDER_TEST_ROOT (the loopback host) only in builds with the
        # tests: they load this plugin and use the library. A build without them never leaves the real File Provider.
        target_compile_definitions(vfs_plugin_mac_static PUBLIC OC_FP_LOOPBACK_HOST)
    endif()

    target_link_libraries(vfs_plugin_mac_static PUBLIC
        libsync
        SQLite::SQLite3
        /System/Library/Frameworks/FileProvider.framework
        /System/Library/Frameworks/UniformTypeIdentifiers.framework
    )
    add_vfs_plugin(NAME macfileprovider SRC vfs_mac_plugin_factory.cpp LIBS vfs_plugin_mac_static)
endif()
