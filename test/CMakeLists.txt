include(owncloud_add_test.cmake)

add_subdirectory(testutils)

owncloud_add_test(JHash)

owncloud_add_test(OwncloudPropagator)
owncloud_add_test(OwnSql)
owncloud_add_test(SyncJournalDB)
# Both include sqlite3.h themselves, and csync links SQLite privately. The plain
# signature: ecm_add_test links with it, and CMake allows no mix on one target.
target_link_libraries(OwnSqlTest SQLite::SQLite3)
target_link_libraries(SyncJournalDBTest SQLite::SQLite3)
owncloud_add_test(SyncFileItem)
owncloud_add_test(ConcatUrl)
owncloud_add_test(XmlParse)
owncloud_add_test(OAuthHtmlPage ../src/gui/creds/oauthhtmlpage.cpp)
owncloud_add_test(ChecksumValidator)
owncloud_add_test(ConnectionValidator)

# TODO: we need keychain access for this test
if (NOT APPLE OR NOT DEFINED ENV{GITHUB_ACTION})
    owncloud_add_test(CredentialManager)
endif()

owncloud_add_test(ExcludedFiles)

owncloud_add_test(Utility)
owncloud_add_test(AppConfig ../src/libsync/owncloudtheme.cpp)
owncloud_add_test(Theme)

owncloud_add_test(SyncEngine)
owncloud_add_test(SyncMove)
add_dependencies(SyncMoveTest test_helper)
owncloud_add_test(SyncDelete)
owncloud_add_test(SyncConflict)
owncloud_add_test(SyncFileStatusTracker)
owncloud_add_test(Download)
owncloud_add_test(UploadReset)
owncloud_add_test(TusUploadJob)
owncloud_add_test(Blacklist)
owncloud_add_test(LocalDiscovery)
owncloud_add_test(RemoteDiscovery)
owncloud_add_test(Permissions)
owncloud_add_test(DatabaseError)
owncloud_add_test(LockedFiles)
owncloud_add_test(Adapters
    ../src/gui/networkadapters/determineauthtypeadapter.cpp
    ../src/gui/networkadapters/discoverwebfingerserviceadapter.cpp
    ../src/gui/networkadapters/fetchcapabilitiesadapter.cpp
#    ../src/gui/networkadapters/resolveurladapter.cpp
#    ../src/gui/tlserrordialog.cpp
    ../src/gui/networkadapters/webfingerlookupadapter.cpp
)

if (WITH_AUTO_UPDATER)
    owncloud_add_test(Updater)
endif()

owncloud_add_test(FolderWatcher)

if( UNIX AND NOT APPLE )
    owncloud_add_test(InotifyWatcher)
endif(UNIX AND NOT APPLE)

owncloud_add_test(FileSystem)

owncloud_add_test(FolderMan)

# the option exists on Apple only, but a -DBUILD_FILE_PROVIDER=ON elsewhere still sets the variable
if(APPLE AND BUILD_FILE_PROVIDER)
    # loads the mac vfs plugin; the test points OWNCLOUD_FILEPROVIDER_TEST_ROOT at a temp dir so the skeleton starts
    owncloud_add_test(FolderManFileProvider)
    add_dependencies(FolderManFileProviderTest vfs_macfileprovider)
    # the live gates' probe, in the app bundle (shell_integration/MacOSX removes a stale one)
    add_subdirectory(fileprovider)
endif()

owncloud_add_test(OAuth ../src/gui/creds/oauth.cpp ../src/gui/networkadapters/userinfoadapter.cpp ../src/gui/creds/oauthhtmlpage.cpp)

configure_file(test_journal.db "${PROJECT_BINARY_DIR}/bin/test_journal.db" COPYONLY)

owncloud_add_test(JobQueue)

# the wizard sources aren't exported from owncloudGui, so the test builds them itself
owncloud_add_test(FileProviderOptIn ../src/gui/newaccountwizard/advancedsettingspagecontroller.cpp ../src/gui/newaccountwizard/newaccountmodel.cpp ../src/gui/newaccountwizard/newaccountenums.h)
if(APPLE AND BUILD_FILE_PROVIDER)
    # with the option the File Provider cases must run, not skip
    add_dependencies(FileProviderOptInTest vfs_macfileprovider)
    target_compile_definitions(FileProviderOptInTest PRIVATE OC_TEST_EXPECTS_FILE_PROVIDER)
endif()
# the account's virtual files switch: classic <-> File Provider folders; skips its File Provider cases without the plugin
owncloud_add_test(FileProviderModeSwitch)
if(APPLE AND BUILD_FILE_PROVIDER)
    # with the option the File Provider cases must run, not skip
    add_dependencies(FileProviderModeSwitchTest vfs_macfileprovider)
    target_compile_definitions(FileProviderModeSwitchTest PRIVATE OC_TEST_EXPECTS_FILE_PROVIDER)
endif()

# the account's folder list (AccountFoldersController and its view); skips its File Provider cases without the plugin
owncloud_add_test(AccountFoldersController)
# it shows widgets and message boxes: never on the screen
set_property(TEST AccountFoldersControllerTest APPEND PROPERTY ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
if(APPLE AND BUILD_FILE_PROVIDER)
    # with the option the File Provider cases must run, not skip
    add_dependencies(AccountFoldersControllerTest vfs_macfileprovider)
    target_compile_definitions(AccountFoldersControllerTest PRIVATE OC_TEST_EXPECTS_FILE_PROVIDER)
    # plays the extension and the loopback host's evictions through the plugin's classes (see the test); plain signature
    # as ecm_add_test's
    target_link_libraries(AccountFoldersControllerTest vfs_plugin_mac_static SQLite::SQLite3)
endif()

add_subdirectory(modeltests)

if(WIN32)
    find_file(cldapi_FOUND CldApi.dll)
    if (cldapi_FOUND)
        include("${CMAKE_SOURCE_DIR}/test/owncloud_add_test.cmake")
        owncloud_add_test(WinVfs)
        target_link_libraries(WinVfsTest vfs_plugin_win_static)
        add_dependencies(WinVfsTest vfs_wincfapi)
    else()
        message(WARNING "Failed to detect CldApi.dll: Skipping WinVfsTest")
    endif()
endif()
