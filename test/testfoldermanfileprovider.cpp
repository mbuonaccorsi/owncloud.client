// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include <QTemporaryDir>
#include <QtTest>

#include "accountstate.h"
#include "common/vfs.h"
#include "configfile.h"
#include "folderman.h"
#include "folderwatcher.h"
#include "socketapi/socketapi.h"
#include "syncengine.h"

#include "testutils/testutils.h"

#include <syncenginetestutils.h>

using namespace OCC;

namespace {

const char testRootEnv[] = "OWNCLOUD_FILEPROVIDER_TEST_ROOT";

// The stub layout, spelled out here on purpose: FolderMan and the mac plugin (FileProvider::accountDataDir) must agree on it.
QString expectedStubPath(const QUuid &accountUuid, const QByteArray &folderId)
{
    return ConfigFile::configPath() + QStringLiteral("fileprovider/") + accountUuid.toString(QUuid::WithoutBraces) + QLatin1Char('/')
        + QString::fromUtf8(folderId) + QLatin1Char('/');
}

FolderMan::SyncConnectionDescription connectionDescription(Account *account, const QString &spaceId, const QString &displayName, bool useVirtualFiles)
{
    FolderMan::SyncConnectionDescription description;
    description.davUrl = account->davUrl();
    description.spaceId = spaceId;
    description.remotePath = QStringLiteral("/");
    description.displayName = displayName;
    description.useVirtualFiles = useVirtualFiles;
    description.sortPriority = 0;
    description.selectiveSyncBlackList = {QStringLiteral("excluded/")};
    return description;
}

// Folder::shortGuiLocalPath() as it has always been for folders that use the sync engine
QString classicShortGuiLocalPath(const FolderDefinition &definition)
{
    QString p = definition.localPath();
    QString home = QDir::homePath();
    if (!home.endsWith(QLatin1Char('/'))) {
        home.append(QLatin1Char('/'));
    }
    if (p.startsWith(home)) {
        p = p.mid(home.length());
    }
    if (p.length() > 1 && p.endsWith(QLatin1Char('/'))) {
        p.chop(1);
    }
    return QDir::toNativeSeparators(p);
}

bool hasFolderWatcher(Folder *folder)
{
    return folder->findChild<FolderWatcher *>() != nullptr;
}

QString folderSettingsKey(Account *account, const QByteArray &folderId, const QString &key)
{
    return QStringLiteral("Accounts/%1/Folders/%2/%3").arg(account->groupIndex(), QString::fromUtf8(folderId), key);
}

void saveDefinition(Account *account, const FolderDefinition &definition)
{
    auto settings = ConfigFile::makeQSettings();
    settings.beginGroup(QStringLiteral("Accounts/%1/Folders/%2").arg(account->groupIndex(), QString::fromUtf8(definition.id())));
    FolderDefinition::save(settings, definition);
    settings.endGroup();
    settings.sync();
}

}

class TestFolderManFileProvider : public QObject
{
    Q_OBJECT

private:
    // plays the File Provider domain: the skeleton VfsMac starts on a plain directory below it
    QTemporaryDir _testRoot = TestUtils::createTempDir();

    Folder *addFileProviderFolder(AccountState *accountState, const QString &spaceId, const QString &displayName)
    {
        FolderMan *folderMan = TestUtils::folderMan();
        folderMan->addFolderFromGui(accountState, connectionDescription(accountState->account(), spaceId, displayName, true));
        return folderMan->folder(accountState->account()->uuid(), spaceId);
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(_testRoot.isValid());
        qputenv(testRootEnv, _testRoot.path().toUtf8());

        QVERIFY(VfsPluginManager::instance().isVfsPluginAvailable(Vfs::MacFileProvider));
        QCOMPARE(VfsPluginManager::instance().preferredVfsModeForNewFolders(), Vfs::MacFileProvider);
        // classic folders can't be switched in place
        QCOMPARE(VfsPluginManager::instance().bestAvailableVfsMode(), Vfs::Off);
    }

    void cleanupTestCase() { qunsetenv(testRootEnv); }

    void testNewFolderUsesStub()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        const QString spaceId = QUuid::createUuid().toString(QUuid::WithoutBraces);

        Folder *folder = addFileProviderFolder(accountState.get(), spaceId, QStringLiteral("Personal"));
        QVERIFY(folder);
        QCOMPARE(folder->definition().virtualFilesMode(), Vfs::MacFileProvider);
        QCOMPARE(folder->vfs().mode(), Vfs::MacFileProvider);

        const QString stub = expectedStubPath(account->uuid(), folder->id());
        QVERIFY(!stub.contains(QLatin1Char('{')));
        QCOMPARE(folder->definition().localPath(), stub);
        QVERIFY(QFileInfo(stub).isDir());
        QCOMPARE(folder->path(), QFileInfo(stub).canonicalFilePath() + QLatin1Char('/'));

        // the journal lives inside the stub, with the usual relative name
        QCOMPARE(folder->definition().journalPath(), SyncJournalDb::makeDbName(stub));
        QVERIFY(folder->definition().absoluteJournalPath().startsWith(stub));
        QVERIFY(QFileInfo::exists(folder->definition().absoluteJournalPath()));

        // the selective sync list of the request is not written into the idle journal
        QVERIFY(folder->selectiveSyncExclusions().isEmpty());

        // saved with mode and stub path
        auto settings = ConfigFile::makeQSettings();
        QCOMPARE(settings.value(folderSettingsKey(account, folder->id(), QStringLiteral("virtualFilesMode"))).toString(), QStringLiteral("macfileprovider"));
        QCOMPARE(settings.value(folderSettingsKey(account, folder->id(), QStringLiteral("localPath"))).toString(), stub);
    }

    void testNeverSyncs()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        FolderMan *folderMan = TestUtils::folderMan();
        const QString spaceId = QUuid::createUuid().toString(QUuid::WithoutBraces);

        Folder *folder = addFileProviderFolder(accountState.get(), spaceId, QStringLiteral("Personal"));
        QVERIFY(folder);

        // the user visible path is only known once the vfs has started, the stub is never shown
        QVERIFY(!folder->isReady());
        QVERIFY(folder->userVisiblePath().isEmpty());
        QVERIFY(folder->shortGuiLocalPath().isEmpty());

        QTRY_VERIFY(folder->isReady());
        QVERIFY(!folder->hasSetupError());
        QCOMPARE(folder->syncResult().status(), SyncResult::Success);

        const QString expectedRoot = QDir(_testRoot.path()).filePath(account->uuid().toString(QUuid::WithoutBraces) + QStringLiteral("/Personal/"));
        QCOMPARE(folder->userVisiblePath(), expectedRoot);
        QVERIFY(folder->shortGuiLocalPath().endsWith(QStringLiteral("Personal")));
        QVERIFY(!folder->shortGuiLocalPath().contains(QStringLiteral("fileprovider")));
        QVERIFY(folder->userVisiblePath() != folder->path());

        // the new setup params reach the plugin
        QCOMPARE(folder->vfs().params().folderId, folder->id());
        QCOMPARE(folder->vfs().params().spaceId, spaceId);
        QCOMPARE(folder->vfs().params().folderDisplayName, QStringLiteral("Personal"));

        // no watcher, never scheduled
        QVERIFY(!hasFolderWatcher(folder));
        QVERIFY(!folder->canSync());
        QSignalSpy engineStarted(folder->syncEngine(), &SyncEngine::started);
        // "sync now" enqueues with high priority and starts the scheduler
        folderMan->forceFolderSync(folder);
        QCoreApplication::processEvents();
        QCOMPARE(engineStarted.count(), 0);
        QVERIFY(!folder->isSyncRunning());

        // no socket api hook-ups: disconnect() is false when there is nothing to disconnect
        SocketApi *socketApi = folderMan->socketApi();
        QVERIFY(!QObject::disconnect(folder->syncEngine(), &SyncEngine::fileStatusChanged, socketApi, &SocketApi::broadcastStatusPushMessage));
        QVERIFY(!QObject::disconnect(folder, SIGNAL(syncStateChange()), socketApi, nullptr));
        // (the only connection from canSyncChanged to FolderMan is the socket api registration)
        QVERIFY(!QObject::disconnect(folder, SIGNAL(canSyncChanged()), folderMan, nullptr));
        // still connected to FolderMan for the gui
        // clang-format off
        QVERIFY(QObject::disconnect(folder, SIGNAL(syncPausedChanged(Folder*,bool)), folderMan, SLOT(saveFolder(Folder*))));
        // clang-format on
    }

    void testRemovalDeletesStubAndJournal()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        FolderMan *folderMan = TestUtils::folderMan();
        const QString spaceId = QUuid::createUuid().toString(QUuid::WithoutBraces);

        Folder *folder = addFileProviderFolder(accountState.get(), spaceId, QStringLiteral("Personal"));
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());

        const QByteArray folderId = folder->id();
        const QString stub = folder->definition().localPath();
        const QString journal = folder->definition().absoluteJournalPath();
        const QString userVisiblePath = folder->userVisiblePath();
        QVERIFY(QFileInfo::exists(journal));

        folderMan->removeFolderFromGui(folder);

        QVERIFY(!folderMan->folder(account->uuid(), spaceId));
        QVERIFY(!QFileInfo::exists(journal));
        QVERIFY(!QFileInfo::exists(stub));
        // the files the user sees are the plugin's business
        QVERIFY(QFileInfo(userVisiblePath).isDir());
        auto settings = ConfigFile::makeQSettings();
        QVERIFY(!settings.contains(folderSettingsKey(account, folderId, QStringLiteral("localPath"))));
    }

    void testRemovalKeepsPathsOutsideTheStubArea()
    {
        auto accountState = createDummyAccount();
        FolderMan *folderMan = TestUtils::folderMan();
        auto dir = TestUtils::createTempDir();
        QVERIFY(dir.isValid());

        // a File Provider definition whose local path isn't a stub (eg a hand-edited config)
        FolderDefinition definition = TestUtils::createDummyFolderDefinition(accountState->account(), dir.path());
        definition.setVirtualFilesMode(Vfs::MacFileProvider);
        Folder *folder = folderMan->addFolder(accountState.get(), definition);
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());

        folderMan->removeFolderFromGui(folder);
        QVERIFY(QFileInfo(dir.path()).isDir());
    }

    void testReloadKeepsFileProviderFolders()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        FolderMan *folderMan = TestUtils::folderMan();
        const QString spaceId = QUuid::createUuid().toString(QUuid::WithoutBraces);

        Folder *folder = addFileProviderFolder(accountState.get(), spaceId, QStringLiteral("Personal"));
        QVERIFY(folder);
        const QByteArray folderId = folder->id();
        const QString stub = folder->definition().localPath();

        // a File Provider folder that can't be built (no journal path): addFolder fails, as it does when the plugin is missing
        FolderDefinition broken(account->davUrl(), QStringLiteral("space-broken"), QStringLiteral("Broken"));
        broken.setVirtualFilesMode(Vfs::MacFileProvider);
        broken.setLocalPath(expectedStubPath(account->uuid(), broken.id()));
        saveDefinition(account, broken);

        // a classic folder whose local folder is gone: dropped from the settings, as before
        auto dir = TestUtils::createTempDir();
        QVERIFY(dir.isValid());
        FolderDefinition dead(account->davUrl(), QStringLiteral("space-dead"), QStringLiteral("Dead"));
        dead.setLocalPath(dir.path() + QStringLiteral("/gone"));
        dead.setJournalPath(SyncJournalDb::makeDbName(dead.localPath()));
        saveDefinition(account, dead);

        // quit: folders saved and deleted
        folderMan->shutdown();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(!folderMan->folder(account->uuid(), spaceId));

        // the stub was cleaned away in the meantime
        QVERIFY(QDir(stub).removeRecursively());
        QVERIFY(!QFileInfo::exists(stub));

        // launch
        QVERIFY(folderMan->setupFoldersFromConfig().has_value());

        Folder *reloaded = folderMan->folder(account->uuid(), spaceId);
        QVERIFY(reloaded);
        QCOMPARE(reloaded->id(), folderId);
        QCOMPARE(reloaded->definition().virtualFilesMode(), Vfs::MacFileProvider);
        QCOMPARE(reloaded->definition().localPath(), stub);
        QCOMPARE(reloaded->path(), QFileInfo(stub).canonicalFilePath() + QLatin1Char('/'));
        QVERIFY(QFileInfo(stub).isDir());
        QTRY_VERIFY(reloaded->isReady());
        QVERIFY(!reloaded->canSync());
        QVERIFY(!hasFolderWatcher(reloaded));

        QVERIFY(!folderMan->folder(account->uuid(), QStringLiteral("space-broken")));
        QVERIFY(!folderMan->folder(account->uuid(), QStringLiteral("space-dead")));

        auto settings = ConfigFile::makeQSettings();
        QVERIFY(settings.contains(folderSettingsKey(account, folderId, QStringLiteral("localPath"))));
        QCOMPARE(settings.value(folderSettingsKey(account, broken.id(), QStringLiteral("virtualFilesMode"))).toString(), QStringLiteral("macfileprovider"));
        QVERIFY(!settings.contains(folderSettingsKey(account, dead.id(), QStringLiteral("localPath"))));
    }

    void testVirtualFilesSwitchRefused()
    {
        auto accountState = createDummyAccount();
        FolderMan *folderMan = TestUtils::folderMan();
        auto dir = TestUtils::createTempDir();
        QVERIFY(dir.isValid());

        Folder *classic = folderMan->addFolder(accountState.get(), TestUtils::createDummyFolderDefinition(accountState->account(), dir.path()));
        QVERIFY(classic);
        QTRY_VERIFY(classic->isReady());
        classic->setVirtualFilesEnabled(true);
        QCOMPARE(classic->definition().virtualFilesMode(), Vfs::Off);
        QCOMPARE(classic->vfs().mode(), Vfs::Off);

        Folder *folder = addFileProviderFolder(accountState.get(), QUuid::createUuid().toString(QUuid::WithoutBraces), QStringLiteral("Personal"));
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        folder->setVirtualFilesEnabled(false);
        QCOMPARE(folder->definition().virtualFilesMode(), Vfs::MacFileProvider);
        QCOMPARE(folder->vfs().mode(), Vfs::MacFileProvider);
        QVERIFY(folder->isReady());
    }

    void testClassicFolderUnchanged()
    {
        auto accountState = createDummyAccount();
        FolderMan *folderMan = TestUtils::folderMan();
        auto dir = TestUtils::createTempDir();
        QVERIFY(dir.isValid());

        Folder *folder = folderMan->addFolder(accountState.get(), TestUtils::createDummyFolderDefinition(accountState->account(), dir.path()));
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());

        QVERIFY(folder->vfs().usesSyncEngine());
        QVERIFY(hasFolderWatcher(folder));
        QCOMPARE(folder->userVisiblePath(), folder->path());
        QCOMPARE(folder->shortGuiLocalPath(), classicShortGuiLocalPath(folder->definition()));
        QCOMPARE(folder->vfs().params().filesystemPath, folder->path());
        QCOMPARE(folder->vfs().params().folderId, folder->id());
        QCOMPARE(folder->vfs().params().spaceId, folder->spaceId());

        // socket api hook-ups as before
        SocketApi *socketApi = folderMan->socketApi();
        QVERIFY(QObject::disconnect(folder->syncEngine(), &SyncEngine::fileStatusChanged, socketApi, &SocketApi::broadcastStatusPushMessage));
        QVERIFY(QObject::disconnect(folder, SIGNAL(syncStateChange()), socketApi, nullptr));
        QVERIFY(QObject::disconnect(folder, SIGNAL(canSyncChanged()), folderMan, nullptr));

        // removing a classic folder leaves its local folder alone
        folderMan->removeFolderFromGui(folder);
        QVERIFY(QFileInfo(dir.path()).isDir());
    }
};

QTEST_GUILESS_MAIN(TestFolderManFileProvider)
#include "testfoldermanfileprovider.moc"
