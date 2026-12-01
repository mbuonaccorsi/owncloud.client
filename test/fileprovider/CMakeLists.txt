# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 ownCloud GmbH

# owncloud-fpprobe, the File Provider probe for the scripted live gates (live_gate_l0.sh).
# It runs from the app bundle's Contents/MacOS: admin/osx/sign_dev.sh (mac_sign_dev) signs it
# with the app's bundle identifier and entitlements, so the system takes it for the app.
# It uses the mac VFS plugin's host directly and doesn't load the plugin module.
add_executable(owncloud-fpprobe
    probe/fpprobe.mm
    probe/staticbackend.cpp
    probe/staticbackend.h
)
set_source_files_properties(probe/fpprobe.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
apply_common_target_settings(owncloud-fpprobe)
target_include_directories(owncloud-fpprobe PRIVATE probe)
target_link_libraries(owncloud-fpprobe PRIVATE vfs_plugin_mac_static SQLite::SQLite3 Qt::Core)
# a plain executable next to the app's, not a bundle of its own
set_target_properties(owncloud-fpprobe PROPERTIES
    MACOSX_BUNDLE OFF
    RUNTIME_OUTPUT_DIRECTORY "$<TARGET_FILE_DIR:owncloud>"
)

# signed with the app, so built before it is signed
if(TARGET mac_sign_dev)
    add_dependencies(mac_sign_dev owncloud-fpprobe)
endif()

# unit test of the probe's backend: BackendService methods only, no host, no domain
ecm_add_test(teststaticbackend.cpp probe/staticbackend.cpp probe/staticbackend.h
    TEST_NAME "StaticBackendTest"
    LINK_LIBRARIES Qt::Test
)
apply_common_target_settings(StaticBackendTest)
target_include_directories(StaticBackendTest PRIVATE probe)
target_compile_definitions(StaticBackendTest PRIVATE SOURCEDIR="${PROJECT_SOURCE_DIR}" QT_FORCE_ASSERTS)
target_link_libraries(StaticBackendTest vfs_plugin_mac_static SQLite::SQLite3 Qt::Core)
