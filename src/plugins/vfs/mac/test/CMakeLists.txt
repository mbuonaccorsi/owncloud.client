# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 ownCloud GmbH
if(APPLE)
    # this directory is processed with src/, before test/ defines owncloud_add_test
    include("${CMAKE_SOURCE_DIR}/test/owncloud_add_test.cmake")

    # The planned tests, test<name>.cpp or test<name>.mm, added as they land.
    set(_vfs_mac_planned_tests
        VfsMac
        ItemConversion
        ItemStore
        RemoteListing
        TransferManager
        ConflictPolicy
        RemoteChangeScanner
        SpaceBackend
        DomainController
        XpcAdapter
        FpIntegration
    )
    foreach(_test IN LISTS _vfs_mac_planned_tests)
        string(TOLOWER "${_test}" _test_lower)
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test${_test_lower}.cpp")
            owncloud_add_test(${_test})
        elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test${_test_lower}.mm")
            # owncloud_add_test only knows .cpp: the same, for Objective-C++
            set_source_files_properties(test${_test_lower}.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
            ecm_add_test(test${_test_lower}.mm
                TEST_NAME "${_test}Test"
                LINK_LIBRARIES
                owncloudGui syncenginetestutils testutilsloader Qt::Test
            )
            apply_common_target_settings(${_test}Test)
            target_compile_definitions(${_test}Test PRIVATE SOURCEDIR="${PROJECT_SOURCE_DIR}" QT_FORCE_ASSERTS)
            target_include_directories(${_test}Test PRIVATE "${CMAKE_SOURCE_DIR}/test/")
        else()
            continue()
        endif()
        # ecm_add_test links with the plain signature, and CMake allows no mix on one target
        target_link_libraries(${_test}Test vfs_plugin_mac_static SQLite::SQLite3)
        add_dependencies(${_test}Test vfs_macfileprovider)
    endforeach()
endif()
