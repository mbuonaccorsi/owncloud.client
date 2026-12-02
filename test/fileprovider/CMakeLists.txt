# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 ownCloud GmbH

# owncloud-fpprobe, the File Provider probe for the scripted live gates (live_gate_l0.sh,
# live_gate_l1.sh, live_gate_l2.sh). It runs from the app bundle's Contents/MacOS: admin/osx/sign_dev.sh
# (mac_sign_dev) signs it with the app's bundle identifier and entitlements, so the system takes
# it for the app. It uses the mac VFS plugin's classes directly and doesn't load the plugin module.
# --fake-server serves the test utilities' fake server (FakeAM), hence syncenginetestutils (which
# brings owncloudGui and QtTest); it builds the account by hand and never creates FolderMan,
# AccountManager or the socket API.
set(_fpprobe_fake_server_sources
    probe/controlchannel.cpp
    probe/controlchannel.h
    probe/fakeserverprobe.cpp
    probe/fakeserverprobe.h
    probe/probehost.cpp
    probe/probehost.h
)
add_executable(owncloud-fpprobe
    probe/fpprobe.mm
    probe/staticbackend.cpp
    probe/staticbackend.h
    ${_fpprobe_fake_server_sources}
)
set_source_files_properties(probe/fpprobe.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
apply_common_target_settings(owncloud-fpprobe)
target_include_directories(owncloud-fpprobe PRIVATE probe "${CMAKE_SOURCE_DIR}/test/")
target_link_libraries(owncloud-fpprobe PRIVATE vfs_plugin_mac_static syncenginetestutils SQLite::SQLite3 Qt::Core)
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

# unit test of --fake-server: the control commands, the fake server and the recording backend,
# with the loopback host (OWNCLOUD_FILEPROVIDER_TEST_ROOT), never the system's File Provider
owncloud_add_test(FakeServerProbe ${_fpprobe_fake_server_sources})
target_include_directories(FakeServerProbeTest PRIVATE probe)
# ecm_add_test links with the plain signature, and CMake allows no mix on one target
target_link_libraries(FakeServerProbeTest vfs_plugin_mac_static SQLite::SQLite3)
# the tests of the quit sequence and the usage run the built probe on the loopback host, never on the system
add_dependencies(FakeServerProbeTest owncloud-fpprobe)
target_compile_definitions(FakeServerProbeTest PRIVATE FPPROBE_BINARY="$<TARGET_FILE:owncloud-fpprobe>")

# The gates' shell logic tests use macOS tools (PlistBuddy, codesign, BSD awk and stat, script(1)) and run
# only there; this directory is added for Apple builds only (test/CMakeLists.txt), the check says so here too.
if(APPLE)
    # the logic of live_gate_l1.sh (its functions and step blocks, cut out of the script and live_gate_lib.sh)
    # against a fake probe, a shell script: no app, no probe, no File Provider
    add_test(NAME LiveGateL1LogicTest COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/test_live_gate_l1_logic.sh")
    set_tests_properties(LiveGateL1LogicTest PROPERTIES TIMEOUT 300)
    # the same for live_gate_l2.sh, which also checks the action ids and the probe's L2 marker against their sources
    add_test(NAME LiveGateL2LogicTest COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/test_live_gate_l2_logic.sh")
    set_tests_properties(LiveGateL2LogicTest PROPERTIES TIMEOUT 300)
    # live_gate_l0.sh's steps over a recorded run of a real Mac (replay/l0-run, replay_gate.sh): the recorded verdicts, and spoilt
    # recordings the gate must fail
    add_test(NAME LiveGateL0ReplayTest COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/test_live_gate_l0_replay.sh")
    set_tests_properties(LiveGateL0ReplayTest PROPERTIES TIMEOUT 120)
    # the explicit lists of the mac plugin, its tests and this directory against the files on disk: a file that is not
    # listed is silently not built (the script needs nothing built; it checks the sources only)
    add_test(NAME FileProviderCMakeListsTest COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/check_cmake_lists.sh" "${PROJECT_SOURCE_DIR}")
    set_tests_properties(FileProviderCMakeListsTest PROPERTIES TIMEOUT 60)
endif()
