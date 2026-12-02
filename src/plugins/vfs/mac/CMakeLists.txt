# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 ownCloud GmbH
if(APPLE)
    # The planned sources, added as they land. Filtered by EXISTS until the
    # feature is complete; a file not listed here is silently not built.
    set(_vfs_mac_planned_sources
        vfs_mac.cpp
        itemconversion.cpp
        itemstore.cpp
        remotelisting.cpp
        transfermanager.cpp
        conflictpolicy.cpp
        spacebackend.cpp
        remotechangescanner.cpp
        domaincontroller.cpp
        offlinespaceservice.cpp
        fileproviderhost_loopback.cpp
        fileproviderhost_factory.cpp
        fileproviderhost_mac.mm
        xpcbackendadapter_mac.mm
    )
    set(vfs_mac_SRCS)
    foreach(_src IN LISTS _vfs_mac_planned_sources)
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${_src}")
            list(APPEND vfs_mac_SRCS ${_src})
            if(_src MATCHES "\\.mm$")
                set_source_files_properties(${_src} PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
            endif()
        endif()
    endforeach()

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

    target_link_libraries(vfs_plugin_mac_static PUBLIC
        libsync
        SQLite::SQLite3
        /System/Library/Frameworks/FileProvider.framework
        /System/Library/Frameworks/UniformTypeIdentifiers.framework
    )
    add_vfs_plugin(NAME macfileprovider SRC vfs_mac_plugin_factory.cpp LIBS vfs_plugin_mac_static)
endif()
