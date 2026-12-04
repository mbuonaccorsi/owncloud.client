# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 ownCloud GmbH
if(APPLE)
    # this directory is processed with src/, before test/ defines owncloud_add_test
    include("${CMAKE_SOURCE_DIR}/test/owncloud_add_test.cmake")

    # an explicit list: test<name>.cpp each, and XpcAdapter's Objective-C++ test below
    set(_vfs_mac_tests
        VfsMac
        ItemConversion
        ItemStore
        RemoteListing
        TransferManager
        ConflictPolicy
        RemoteChangeScanner
        SpaceBackend
        DomainController
        DomainControllerRemovalModel
        FpIntegration
    )
    foreach(_test IN LISTS _vfs_mac_tests)
        owncloud_add_test(${_test})
    endforeach()

    # owncloud_add_test only knows .cpp: the same, for Objective-C++
    set_source_files_properties(testxpcadapter.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    ecm_add_test(testxpcadapter.mm
        TEST_NAME XpcAdapterTest
        LINK_LIBRARIES
        owncloudGui syncenginetestutils testutilsloader Qt::Test
    )
    apply_common_target_settings(XpcAdapterTest)
    target_compile_definitions(XpcAdapterTest PRIVATE SOURCEDIR="${PROJECT_SOURCE_DIR}" QT_FORCE_ASSERTS)
    target_include_directories(XpcAdapterTest PRIVATE "${CMAKE_SOURCE_DIR}/test/")

    foreach(_test IN LISTS _vfs_mac_tests ITEMS XpcAdapter)
        # ecm_add_test links with the plain signature, and CMake allows no mix on one target
        target_link_libraries(${_test}Test vfs_plugin_mac_static SQLite::SQLite3)
        add_dependencies(${_test}Test vfs_macfileprovider)
    endforeach()
endif()
