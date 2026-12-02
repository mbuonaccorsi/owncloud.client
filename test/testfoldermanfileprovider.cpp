// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QtTest>

#include <optional>

#include "accountmanager.h"
#include "accountstate.h"
#include "common/vfs.h"
#include "configfile.h"
#include "connectionvalidator.h"
#include "folderman.h"
#include "folderwatcher.h"
#include "networkinformation.h"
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

// the account's directory in the stub area, which also holds the plugin's items.db
QString accountDataDir(const QUuid &accountUuid)
{
    return ConfigFile::configPath() + QStringLiteral("fileprovider/") + accountUuid.toString(QUuid::WithoutBraces) + QLatin1Char('/');
}

bool writeFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return false;
    }
    return file.write("data") == 4;
}

// Serves GET /graph/v1.0/me/drives with one project drive per (id, webDavUrl), so the account's SpacesManager gets real spaces
bool serveDrives(Account *account, const QList<std::pair<QString, QUrl>> &drives)
{
    auto *am = dynamic_cast<FakeAM *>(account->accessManager());
    if (!am) {
        return false;
    }
    QJsonArray value;
    for (const auto &[id, webDavUrl] : drives) {
        value.append(QJsonObject{{QStringLiteral("id"), id}, {QStringLiteral("name"), id}, {QStringLiteral("driveType"), QStringLiteral("project")},
            {QStringLiteral("root"),
                // Space::id() is the root's id
                QJsonObject{{QStringLiteral("id"), id}, {QStringLiteral("eTag"), QStringLiteral("\"%1\"").arg(id)},
                    {QStringLiteral("webDavUrl"), webDavUrl.toString()}}}});
    }
    const QByteArray json = QJsonDocument(QJsonObject{{QStringLiteral("value"), value}}).toJson();
    am->setOverride([am, json](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
        if (op == QNetworkAccessManager::GetOperation && request.url().path().endsWith(QLatin1String("/graph/v1.0/me/drives"))) {
            return new FakePayloadReply(op, request, json, am);
        }
        return nullptr;
    });
    return true;
}

// the number of folder definitions in the settings for the space
int definitionsForSpace(Account *account, const QString &spaceId)
{
    auto settings = ConfigFile::makeQSettings();
    settings.beginGroup(QStringLiteral("Accounts/%1/Folders").arg(account->groupIndex()));
    int count = 0;
    for (const auto &group : settings.childGroups()) {
        if (settings.value(group + QStringLiteral("/spaceId")).toString() == spaceId) {
            ++count;
        }
    }
    return count;
}

// Plays a connection check ending with status (AccountState's own slot): Connected, NetworkError, Connecting, ...
void validated(AccountState *accountState, ConnectionValidator::Status status)
{
    // no server settings fetch on Connected: a second Connected would find the first one's still running
    accountState->setSettingUp(true);
    QVERIFY(QMetaObject::invokeMethod(accountState, "slotConnectionValidatorResult", Qt::DirectConnection, Q_ARG(OCC::ConnectionValidator::Status, status),
        Q_ARG(QStringList, QStringList())));
}

/** Connects a test account, which otherwise stays Connecting (its connection check never ends).
 *
 * A File Provider folder's Space only starts while the account is Connected (Folder pushes Offline before). Tests that
 * need a started Space call this before adding the folder. Needs "connectionvalidator.h".
 */
void connectAccount(AccountState *accountState)
{
    validated(accountState, ConnectionValidator::Connected);
    QCOMPARE(accountState->state(), AccountState::Connected);
}

/** The fake server's answer to a PROPFIND of the Space's root (the folder's Space is the account's dav root, which FakeAM only
 * knows spelled with a trailing slash; without one its request would hang): the Space starts.
 */
QNetworkReply *answeredRootPropfind(FakeAM *am, QNetworkAccessManager::Operation op, const QNetworkRequest &request)
{
    QNetworkRequest rooted = request;
    QUrl url = rooted.url();
    if (!url.path().endsWith(QLatin1Char('/'))) {
        url.setPath(url.path() + QLatin1Char('/'));
    }
    rooted.setUrl(url);
    return new FakePropfindReply(am->currentRemoteState(), op, rooted, am);
}

// The host state the folder pushed last, read from the plugin (VfsMac's hostState property)
Vfs::HostState pushedHostState(Folder *folder)
{
    return folder->vfs().property("hostState").value<Vfs::HostState>();
}

// Plays the plugin's DomainController reporting a backend state for the folder's Space; it reaches the folder through VfsMac
bool reportBackendState(Folder *folder, Vfs::BackendState state, const QString &message)
{
    QObject *controller = nullptr;
    if (!QMetaObject::invokeMethod(&folder->vfs(), "domainController", Qt::DirectConnection, qReturnArg(controller)) || !controller) {
        return false;
    }
    return QMetaObject::invokeMethod(controller, "spaceStateChanged", Qt::DirectConnection, Q_ARG(QString, folder->spaceId()),
        Q_ARG(OCC::Vfs::BackendState, state), Q_ARG(QString, message));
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
        // another Space of the account: its data must survive the first removal
        const QString otherSpaceId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        Folder *other = addFileProviderFolder(accountState.get(), otherSpaceId, QStringLiteral("Project"));
        QVERIFY(other);
        QTRY_VERIFY(other->isReady());

        const QByteArray folderId = folder->id();
        const QString stub = folder->definition().localPath();
        const QString journal = folder->definition().absoluteJournalPath();
        const QString otherStub = other->definition().localPath();
        const QString otherJournal = other->definition().absoluteJournalPath();
        // the loopback host's domain directory (the plugin's business, like the files the user sees)
        const QString domainRoot = QDir(_testRoot.path()).filePath(account->uuid().toString(QUuid::WithoutBraces));
        QVERIFY(QFileInfo::exists(journal));
        QVERIFY(QFileInfo(domainRoot).isDir());
        // the plugin's store next to the stubs
        const QString itemsDb = accountDataDir(account->uuid()) + QStringLiteral("items.db");
        QVERIFY(QFileInfo::exists(itemsDb));

        folderMan->removeFolderFromGui(folder);

        QVERIFY(!folderMan->folder(account->uuid(), spaceId));
        QVERIFY(!QFileInfo::exists(journal));
        QVERIFY(!QFileInfo::exists(stub));
        QVERIFY(QFileInfo(accountDataDir(account->uuid())).isDir());
        // the other folder's data, the store and the domain stay
        QVERIFY(QFileInfo(otherStub).isDir());
        QVERIFY(QFileInfo::exists(otherJournal));
        QVERIFY(QFileInfo::exists(itemsDb));
        QVERIFY(QFileInfo(domainRoot).isDir());
        auto settings = ConfigFile::makeQSettings();
        QVERIFY(!settings.contains(folderSettingsKey(account, folderId, QStringLiteral("localPath"))));

        // the account's last File Provider folder: the plugin removes its store and the domain
        folderMan->removeFolderFromGui(other);
        QVERIFY(!folderMan->folder(account->uuid(), otherSpaceId));
        QVERIFY(!QFileInfo::exists(otherJournal));
        QVERIFY(!QFileInfo::exists(otherStub));
        for (const auto &suffix : {QString(), QStringLiteral("-wal"), QStringLiteral("-shm")}) {
            QVERIFY2(!QFileInfo::exists(itemsDb + suffix), qPrintable(itemsDb + suffix));
        }
        QVERIFY(!QFileInfo::exists(domainRoot));
        QVERIFY(QFileInfo(accountDataDir(account->uuid())).isDir());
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

    void testRemovalKeepsTheAccountDirectory()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        FolderMan *folderMan = TestUtils::folderMan();
        const QString accountDir = accountDataDir(account->uuid());
        QVERIFY(QDir().mkpath(accountDir));
        // a file next to the stubs that no folder removal may touch (not items.db: the plugin opens that, and deletes it
        // with the account's last File Provider folder)
        const QString sentinel = accountDir + QStringLiteral("sentinel");
        QVERIFY(writeFile(sentinel));

        // inside the stub area, but the account's directory rather than a stub
        FolderDefinition definition = TestUtils::createDummyFolderDefinition(account, accountDir);
        definition.setVirtualFilesMode(Vfs::MacFileProvider);
        Folder *folder = folderMan->addFolder(accountState.get(), definition);
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        folderMan->removeFolderFromGui(folder);
        QVERIFY(QFileInfo(accountDir).isDir());
        QVERIFY(QFileInfo::exists(sentinel));

        // a folder id that climbs out of the account's directory names no stub
        FolderDefinition climbing(QByteArrayLiteral(".."), account->davUrl(), QUuid::createUuid().toString(QUuid::WithoutBraces), QStringLiteral("Up"));
        climbing.setLocalPath(accountDir + QStringLiteral(".."));
        climbing.setJournalPath(SyncJournalDb::makeDbName(climbing.localPath()));
        climbing.setVirtualFilesMode(Vfs::MacFileProvider);
        folder = folderMan->addFolder(accountState.get(), climbing);
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        folderMan->removeFolderFromGui(folder);
        QVERIFY(QFileInfo(accountDir).isDir());
        QVERIFY(QFileInfo::exists(sentinel));
    }

    void testSymlinkedStubIsNotFollowed()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        FolderMan *folderMan = TestUtils::folderMan();
        auto target = TestUtils::createTempDir();
        QVERIFY(target.isValid());
        const QString keep = target.path() + QStringLiteral("/keep.txt");
        QVERIFY(writeFile(keep));

        // the stub itself is a symlink to a directory elsewhere
        FolderDefinition definition(account->davUrl(), QUuid::createUuid().toString(QUuid::WithoutBraces), QStringLiteral("Linked"));
        const QString stub = expectedStubPath(account->uuid(), definition.id());
        QVERIFY(QDir().mkpath(accountDataDir(account->uuid())));
        QVERIFY(QFile::link(target.path(), QDir::cleanPath(stub)));
        definition.setLocalPath(stub);
        definition.setJournalPath(SyncJournalDb::makeDbName(stub));
        definition.setVirtualFilesMode(Vfs::MacFileProvider);

        Folder *folder = folderMan->addFolder(accountState.get(), definition);
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        folderMan->removeFolderFromGui(folder);

        QVERIFY(QFileInfo(target.path()).isDir());
        QVERIFY(QFileInfo::exists(keep));
    }

    void testPauseAndResumeReturnToSuccess()
    {
        auto accountState = createDummyAccount();
        Folder *folder = addFileProviderFolder(accountState.get(), QUuid::createUuid().toString(QUuid::WithoutBraces), QStringLiteral("Personal"));
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        QCOMPARE(folder->syncResult().status(), SyncResult::Success);

        folder->setSyncPaused(true);
        QCOMPARE(folder->syncResult().status(), SyncResult::Paused);
        folder->setSyncPaused(false);
        QCOMPARE(folder->syncResult().status(), SyncResult::Success);
        QVERIFY(!folder->canSync());
    }

    void testInitialFoldersSkipSpacesWithKeptDefinitions()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        Account *account = accountState->account();
        FolderMan *folderMan = TestUtils::folderMan();

        // a File Provider definition the last launch couldn't load (no journal path, as if the plugin had been missing)
        FolderDefinition kept(account->davUrl(), QStringLiteral("space-kept"), QStringLiteral("Kept"));
        kept.setVirtualFilesMode(Vfs::MacFileProvider);
        kept.setLocalPath(expectedStubPath(account->uuid(), kept.id()));
        saveDefinition(account, kept);
        QVERIFY(folderMan->setupFoldersFromConfig().has_value());
        QVERIFY(!folderMan->folder(account->uuid(), QStringLiteral("space-kept")));

        const QUrl newDavUrl = Utility::concatUrlPath(account->url(), QStringLiteral("/dav/spaces/space-new"));
        QVERIFY(serveDrives(account, {{QStringLiteral("space-kept"), kept.webDavUrl()}, {QStringLiteral("space-new"), newDavUrl}}));
        QSignalSpy unsynced(folderMan, &FolderMan::unsyncedSpaceCountChanged);

        // initial folders without "use vfs": the kept definition makes the account a File Provider account
        folderMan->setUpInitialSyncFolders(accountState.get(), false);
        Q_EMIT account->credentialsFetched();

        QTRY_VERIFY(folderMan->folder(account->uuid(), QStringLiteral("space-new")));
        Folder *added = folderMan->folder(account->uuid(), QStringLiteral("space-new"));
        QCOMPARE(added->definition().virtualFilesMode(), Vfs::MacFileProvider);
        QCOMPARE(added->definition().localPath(), expectedStubPath(account->uuid(), added->id()));
        QTRY_COMPARE(added->syncResult().status(), SyncResult::Success);

        // the kept space gets no second folder and isn't offered
        QVERIFY(!folderMan->folder(account->uuid(), QStringLiteral("space-kept")));
        QCOMPARE(definitionsForSpace(account, QStringLiteral("space-kept")), 1);
        QTRY_VERIFY(!unsynced.isEmpty());
        QCOMPARE(unsynced.last().at(1).toInt(), 0);
        QCOMPARE(unsynced.last().at(2).toInt(), 2);
    }

    void testReloadKeepsFileProviderFolders()
    {
        auto accountState = createDummyAccountWithFileSupport({});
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
        // its space isn't known yet
        QCOMPARE(reloaded->syncResult().status(), SyncResult::Unavailable);

        QVERIFY(!folderMan->folder(account->uuid(), QStringLiteral("space-broken")));
        QVERIFY(!folderMan->folder(account->uuid(), QStringLiteral("space-dead")));

        auto settings = ConfigFile::makeQSettings();
        QVERIFY(settings.contains(folderSettingsKey(account, folderId, QStringLiteral("localPath"))));
        QCOMPARE(settings.value(folderSettingsKey(account, broken.id(), QStringLiteral("virtualFilesMode"))).toString(), QStringLiteral("macfileprovider"));
        QVERIFY(!settings.contains(folderSettingsKey(account, dead.id(), QStringLiteral("localPath"))));

        // the spaces arrive: the loaded folder becomes available, the kept one is neither added nor offered, a new one is offered
        const QUrl newDavUrl = Utility::concatUrlPath(account->url(), QStringLiteral("/dav/spaces/space-new"));
        QVERIFY(serveDrives(account,
            {{spaceId, reloaded->definition().webDavUrl()}, {QStringLiteral("space-broken"), broken.webDavUrl()}, {QStringLiteral("space-new"), newDavUrl}}));
        QSignalSpy unsynced(folderMan, &FolderMan::unsyncedSpaceCountChanged);
        Q_EMIT account->credentialsFetched();
        QTRY_VERIFY(!unsynced.isEmpty());
        QCOMPARE(unsynced.last().at(1).toInt(), 1);
        QCOMPARE(unsynced.last().at(2).toInt(), 3);
        QVERIFY(reloaded->isAvailable());
        QCOMPARE(reloaded->syncResult().status(), SyncResult::Success);
        QVERIFY(!folderMan->folder(account->uuid(), QStringLiteral("space-broken")));
        QCOMPARE(definitionsForSpace(account, QStringLiteral("space-broken")), 1);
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

    void testSettingsRoundTripAcrossRestart()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        Account *account = accountState->account();
        FolderMan *folderMan = TestUtils::folderMan();
        const QString spaceId = QUuid::createUuid().toString(QUuid::WithoutBraces);

        Folder *folder = addFileProviderFolder(accountState.get(), spaceId, QStringLiteral("Roundtrip"));
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        const QByteArray folderId = folder->id();
        const QString stub = expectedStubPath(account->uuid(), folderId);
        const QString visible = folder->userVisiblePath();
        QVERIFY(!visible.isEmpty());

        // what the settings hold, before and after a restart: the mode, the stub and a relative journal name, and
        // never the directory the plugin presents (in production ~/Library/CloudStorage/...)
        const auto verifySettings = [&] {
            auto settings = ConfigFile::makeQSettings();
            QCOMPARE(settings.value(folderSettingsKey(account, folderId, QStringLiteral("virtualFilesMode"))).toString(), QStringLiteral("macfileprovider"));
            QCOMPARE(settings.value(folderSettingsKey(account, folderId, QStringLiteral("localPath"))).toString(), stub);
            const QString journalPath = settings.value(folderSettingsKey(account, folderId, QStringLiteral("journalPath"))).toString();
            QVERIFY(!journalPath.isEmpty());
            QVERIFY(!QFileInfo(journalPath).isAbsolute());
            QCOMPARE(journalPath, SyncJournalDb::makeDbName(stub));

            settings.beginGroup(QStringLiteral("Accounts/%1/Folders/%2").arg(account->groupIndex(), QString::fromUtf8(folderId)));
            const QStringList keys = settings.allKeys();
            QVERIFY(keys.contains(QStringLiteral("localPath")));
            for (const QString &key : keys) {
                const QString value = settings.value(key).toString();
                QVERIFY2(!value.contains(_testRoot.path()), qPrintable(key + QStringLiteral(" = ") + value));
                QVERIFY2(!value.contains(QStringLiteral("CloudStorage")), qPrintable(key + QStringLiteral(" = ") + value));
            }
        };
        verifySettings();

        // quit and launch
        folderMan->shutdown();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        verifySettings();
        QVERIFY(folderMan->setupFoldersFromConfig().has_value());

        Folder *reloaded = folderMan->folder(account->uuid(), spaceId);
        QVERIFY(reloaded);
        QCOMPARE(reloaded->definition().virtualFilesMode(), Vfs::MacFileProvider);
        QCOMPARE(reloaded->definition().localPath(), stub);
        QVERIFY(reloaded->userVisiblePath().isEmpty());
        QTRY_VERIFY(reloaded->isReady());
        QCOMPARE(reloaded->userVisiblePath(), visible);

        // and another restart
        folderMan->shutdown();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        verifySettings();
    }

    void testSyncStateFollowsConditionsWithPrecedence()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        Account *account = accountState->account();
        const QString spaceId = QStringLiteral("space-state");

        FolderMan *folderMan = TestUtils::folderMan();
        // the server doesn't serve any space yet
        Folder *folder = addFileProviderFolder(accountState.get(), spaceId, QStringLiteral("State"));
        QVERIFY(folder);

        // not started yet: only the pause shows
        QVERIFY(!folder->isReady());
        folder->setSyncPaused(true);
        QCOMPARE(folder->syncResult().status(), SyncResult::Paused);
        folder->setSyncPaused(false);
        QCOMPARE(folder->syncResult().status(), SyncResult::NotYetStarted);
        QTRY_COMPARE(folder->syncResult().status(), SyncResult::Success);

        // its space is gone (the spaces aren't loaded yet): Unavailable, announced like before
        QSignalSpy stateChanged(folder, &Folder::syncStateChange);
        QSignalSpy canSyncChanged(folder, &Folder::canSyncChanged);
        folder->setAvailable(false);
        QVERIFY(!folder->isAvailable());
        QCOMPARE(folder->syncResult().status(), SyncResult::Unavailable);
        QVERIFY(!folder->syncResult().errorStrings().isEmpty());
        QCOMPARE(stateChanged.count(), 1);
        QVERIFY(canSyncChanged.count() >= 1);

        // launch again: FolderMan listens to the account's spaces now, and the folder's space is unknown
        folderMan->shutdown();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(folderMan->setupFoldersFromConfig().has_value());
        folder = folderMan->folder(account->uuid(), spaceId);
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        QVERIFY(!folder->isAvailable());
        QCOMPARE(folder->syncResult().status(), SyncResult::Unavailable);

        // Paused wins over Unavailable, and the pause ending reveals it again
        folder->setSyncPaused(true);
        QCOMPARE(folder->syncResult().status(), SyncResult::Paused);
        folder->setSyncPaused(false);
        QCOMPARE(folder->syncResult().status(), SyncResult::Unavailable);

        // the space arrives while paused: still Paused, then Success
        folder->setSyncPaused(true);
        QVERIFY(serveDrives(account, {{spaceId, Utility::concatUrlPath(account->url(), QStringLiteral("/dav/spaces/") + spaceId)}}));
        Q_EMIT account->credentialsFetched();
        QTRY_VERIFY(folder->isAvailable());
        QCOMPARE(folder->syncResult().status(), SyncResult::Paused);
        folder->setSyncPaused(false);
        QCOMPARE(folder->syncResult().status(), SyncResult::Success);
        QVERIFY(!folder->canSync());
    }

    /// The host state follows the account and the pause: Online only while the account is connected.
    void testHostStateFollowsAccountAndPause()
    {
        auto accountState = createDummyAccount();
        // the test accounts stay Connecting: offline, as at a launch before the connection is validated
        QCOMPARE(accountState->state(), AccountState::Connecting);
        Folder *folder = addFileProviderFolder(accountState.get(), QUuid::createUuid().toString(QUuid::WithoutBraces), QStringLiteral("Personal"));
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        QCOMPARE(pushedHostState(folder), Vfs::HostState::Offline);

        const auto expect = [&](ConnectionValidator::Status status, AccountState::State accountStateValue, Vfs::HostState hostState) {
            validated(accountState.get(), status);
            QCOMPARE(accountState->state(), accountStateValue);
            QCOMPARE(pushedHostState(folder), hostState);
        };
        expect(ConnectionValidator::Connected, AccountState::Connected, Vfs::HostState::Online);
        expect(ConnectionValidator::StatusNotFound, AccountState::NetworkError, Vfs::HostState::Offline);
        expect(ConnectionValidator::CaptivePortal, AccountState::Connecting, Vfs::HostState::Offline);
        expect(ConnectionValidator::Connected, AccountState::Connected, Vfs::HostState::Online);
        expect(ConnectionValidator::CaptivePortal, AccountState::Connecting, Vfs::HostState::Offline);
        expect(ConnectionValidator::Connected, AccountState::Connected, Vfs::HostState::Online);
        expect(ConnectionValidator::Timeout, AccountState::NetworkError, Vfs::HostState::Offline);
        expect(ConnectionValidator::Connected, AccountState::Connected, Vfs::HostState::Online);
        expect(ConnectionValidator::Undefined, AccountState::Disconnected, Vfs::HostState::Offline);
        expect(ConnectionValidator::MaintenanceMode, AccountState::MaintenanceMode, Vfs::HostState::Offline);
        expect(ConnectionValidator::ClientUnsupported, AccountState::ConfigurationError, Vfs::HostState::Offline);

        // paused wins over every account state
        expect(ConnectionValidator::Connected, AccountState::Connected, Vfs::HostState::Online);
        folder->setSyncPaused(true);
        QCOMPARE(pushedHostState(folder), Vfs::HostState::Paused);
        expect(ConnectionValidator::StatusNotFound, AccountState::NetworkError, Vfs::HostState::Paused);
        folder->setSyncPaused(false);
        QCOMPARE(pushedHostState(folder), Vfs::HostState::Offline);

        // signed out, also while paused; signing in stays SignedOut until connected
        accountState->signOutByUi();
        QCOMPARE(pushedHostState(folder), Vfs::HostState::SignedOut);
        folder->setSyncPaused(true);
        QCOMPARE(pushedHostState(folder), Vfs::HostState::Paused);
        folder->setSyncPaused(false);
        QCOMPARE(pushedHostState(folder), Vfs::HostState::SignedOut);
        // signing in: connecting, so offline until connected
        accountState->signIn();
        QVERIFY(!accountState->isSignedOut());
        QVERIFY(!accountState->isConnected());
        QCOMPARE(pushedHostState(folder), Vfs::HostState::Offline);
        expect(ConnectionValidator::Connected, AccountState::Connected, Vfs::HostState::Online);
    }

    /// Behind a captive portal the account is Connecting (AccountState::setState; pause-when-metered takes the same path): Offline, so
    /// requests fail fast instead of waiting in the blocked job queue.
    void testHostStateBehindACaptivePortal()
    {
        auto accountState = createDummyAccount();
        connectAccount(accountState.get());
        Folder *folder = addFileProviderFolder(accountState.get(), QUuid::createUuid().toString(QUuid::WithoutBraces), QStringLiteral("Personal"));
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        QCOMPARE(pushedHostState(folder), Vfs::HostState::Online);

        // the check the portal triggers ends with CaptivePortal; a later successful check stays Connecting while behind it
        NetworkInformation::instance()->setForcedCaptivePortal(true);
        auto restore = qScopeGuard([] { NetworkInformation::instance()->setForcedCaptivePortal(false); });
        validated(accountState.get(), ConnectionValidator::CaptivePortal);
        QCOMPARE(accountState->state(), AccountState::Connecting);
        QCOMPARE(pushedHostState(folder), Vfs::HostState::Offline);
        validated(accountState.get(), ConnectionValidator::Connected);
        QCOMPARE(accountState->state(), AccountState::Connecting);
        QCOMPARE(pushedHostState(folder), Vfs::HostState::Offline);

        NetworkInformation::instance()->setForcedCaptivePortal(false);
        validated(accountState.get(), ConnectionValidator::Connected);
        QCOMPARE(accountState->state(), AccountState::Connected);
        QCOMPARE(pushedHostState(folder), Vfs::HostState::Online);
    }

    /// The host state is pushed before the vfs starts: a folder of an offline account doesn't start its Space for nothing.
    void testHostStatePushedBeforeTheStart()
    {
        auto accountState = createDummyAccount();
        validated(accountState.get(), ConnectionValidator::StatusNotFound);
        Folder *folder = addFileProviderFolder(accountState.get(), QUuid::createUuid().toString(QUuid::WithoutBraces), QStringLiteral("Personal"));
        QVERIFY(folder);
        QVERIFY(!folder->isReady());
        // what the plugin had when it attached the Space: this runs before the folder's own started() handler
        std::optional<Vfs::HostState> atStart;
        const auto connection = connect(&folder->vfs(), &Vfs::started, this, [&] { atStart = pushedHostState(folder); });
        QTRY_VERIFY(folder->isReady());
        disconnect(connection);
        QVERIFY(atStart && *atStart == Vfs::HostState::Offline);
        QCOMPARE(pushedHostState(folder), Vfs::HostState::Offline);
        QCOMPARE(folder->syncResult().status(), SyncResult::Success);
        QCOMPARE(folder->backendState(), Vfs::BackendState::Idle);
    }

    /// The backend's state, mapped into the folder's sync state, under pause and unavailability.
    void testBackendStateMapping()
    {
        auto accountState = createDummyAccount();
        // offline: the real backend doesn't start, so it reports nothing on its own
        validated(accountState.get(), ConnectionValidator::StatusNotFound);
        Folder *folder = addFileProviderFolder(accountState.get(), QUuid::createUuid().toString(QUuid::WithoutBraces), QStringLiteral("Personal"));
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        QCOMPARE(folder->syncResult().status(), SyncResult::Success);
        QSignalSpy stateChanged(folder, &Folder::syncStateChange);

        const auto report = [&](Vfs::BackendState state, const QString &message) { QVERIFY(reportBackendState(folder, state, message)); };
        const auto errors = [&] { return folder->syncResult().errorStrings(); };

        report(Vfs::BackendState::Busy, {});
        QCOMPARE(folder->backendState(), Vfs::BackendState::Busy);
        QCOMPARE(folder->syncResult().status(), SyncResult::Success);
        // announced although the sync result is the same
        QCOMPARE(stateChanged.count(), 1);
        report(Vfs::BackendState::Idle, {});
        QCOMPARE(folder->syncResult().status(), SyncResult::Success);
        QCOMPARE(stateChanged.count(), 2);
        // the same again: nothing
        report(Vfs::BackendState::Idle, {});
        QCOMPARE(stateChanged.count(), 2);

        report(Vfs::BackendState::Offline, QStringLiteral("no route to host"));
        QCOMPARE(folder->syncResult().status(), SyncResult::Offline);
        QCOMPARE(errors(), QStringList({QStringLiteral("no route to host")}));
        report(Vfs::BackendState::Offline, {});
        QCOMPARE(folder->syncResult().status(), SyncResult::Offline);
        QCOMPARE(errors(), QStringList({QStringLiteral("The server is not reachable")}));

        report(Vfs::BackendState::Error, QStringLiteral("broken"));
        QCOMPARE(folder->syncResult().status(), SyncResult::Error);
        QCOMPARE(errors(), QStringList({QStringLiteral("broken")}));
        // a new message alone is announced
        const int before = stateChanged.count();
        report(Vfs::BackendState::Error, QStringLiteral("worse"));
        QCOMPARE(errors(), QStringList({QStringLiteral("worse")}));
        QCOMPARE(stateChanged.count(), before + 1);

        report(Vfs::BackendState::DisabledByUser, QStringLiteral("switched off, says the plugin"));
        QCOMPARE(folder->backendState(), Vfs::BackendState::DisabledByUser);
        QCOMPARE(folder->syncResult().status(), SyncResult::Error);
        QCOMPARE(errors(), QStringList({QStringLiteral("Switched off in System Settings")}));

        // pause wins, and the backend state still changes underneath (announced)
        folder->setSyncPaused(true);
        QCOMPARE(folder->syncResult().status(), SyncResult::Paused);
        QVERIFY(errors().isEmpty());
        const int paused = stateChanged.count();
        report(Vfs::BackendState::Idle, {});
        QCOMPARE(folder->syncResult().status(), SyncResult::Paused);
        QCOMPARE(folder->backendState(), Vfs::BackendState::Idle);
        QCOMPARE(stateChanged.count(), paused + 1);
        report(Vfs::BackendState::DisabledByUser, {});
        QCOMPARE(folder->syncResult().status(), SyncResult::Paused);
        folder->setSyncPaused(false);
        QCOMPARE(folder->syncResult().status(), SyncResult::Error);
        QCOMPARE(errors(), QStringList({QStringLiteral("Switched off in System Settings")}));

        // unavailability wins too
        folder->setAvailable(false);
        QCOMPARE(folder->syncResult().status(), SyncResult::Unavailable);
        report(Vfs::BackendState::Idle, {});
        QCOMPARE(folder->syncResult().status(), SyncResult::Unavailable);
        report(Vfs::BackendState::Offline, QStringLiteral("gone"));
        QCOMPARE(folder->syncResult().status(), SyncResult::Unavailable);
        // (setAvailable(true) only applies while the space is known)
    }

    /// A vfs that failed to start keeps its setup error whatever the backend reports.
    void testBackendStateKeepsTheSetupError()
    {
        auto accountState = createDummyAccount();
        const QByteArray root = qgetenv(testRootEnv);
        qunsetenv(testRootEnv);
        auto restoreRoot = qScopeGuard([root] { qputenv(testRootEnv, root); });

        Folder *folder = addFileProviderFolder(accountState.get(), QUuid::createUuid().toString(QUuid::WithoutBraces), QStringLiteral("Broken"));
        QVERIFY(folder);
        QTRY_VERIFY(folder->hasSetupError());
        Q_EMIT folder->vfs().backendStateChanged(Vfs::BackendState::Idle);
        QCOMPARE(folder->syncResult().status(), SyncResult::SetupError);
        Q_EMIT folder->vfs().backendStateChanged(Vfs::BackendState::DisabledByUser);
        QCOMPARE(folder->syncResult().status(), SyncResult::SetupError);
        QCOMPARE(folder->backendState(), Vfs::BackendState::DisabledByUser);
    }

    /// Classic folders: no host state is pushed and the backend signal changes nothing.
    void testClassicFolderIgnoresHostAndBackendState()
    {
        auto accountState = createDummyAccount();
        FolderMan *folderMan = TestUtils::folderMan();
        auto dir = TestUtils::createTempDir();
        QVERIFY(dir.isValid());
        Folder *folder = folderMan->addFolder(accountState.get(), TestUtils::createDummyFolderDefinition(accountState->account(), dir.path()));
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());

        // no connection from the account's state to the folder (a FP folder has one)
        QVERIFY(!QObject::disconnect(accountState.get(), &AccountState::stateChanged, folder, nullptr));
        QVERIFY(!QObject::disconnect(&folder->vfs(), &Vfs::backendStateChanged, folder, nullptr));
        Folder *fileProvider = addFileProviderFolder(accountState.get(), QUuid::createUuid().toString(QUuid::WithoutBraces), QStringLiteral("Personal"));
        QVERIFY(fileProvider);
        QVERIFY(QObject::disconnect(accountState.get(), &AccountState::stateChanged, fileProvider, nullptr));

        const auto status = folder->syncResult().status();
        Q_EMIT folder->vfs().backendStateChanged(Vfs::BackendState::DisabledByUser);
        QCOMPARE(folder->syncResult().status(), status);
        QCOMPARE(folder->backendState(), Vfs::BackendState::Idle);
        folder->setSyncPaused(true);
        validated(accountState.get(), ConnectionValidator::StatusNotFound);
        QCOMPARE(folder->syncResult().status(), SyncResult::Paused);
    }

    /// A classic folder next to a File Provider one: the account's states, a pause and the other folder's backend states leave its
    /// sync result and signals alone, and it has no backend state of its own.
    void testClassicFolderIsNotDrivenByTheAccount()
    {
        auto accountState = createDummyAccount();
        FolderMan *folderMan = TestUtils::folderMan();
        auto dir = TestUtils::createTempDir();
        QVERIFY(dir.isValid());
        Folder *classic = folderMan->addFolder(accountState.get(), TestUtils::createDummyFolderDefinition(accountState->account(), dir.path()));
        QVERIFY(classic);
        QTRY_VERIFY(classic->isReady());
        Folder *fileProvider = addFileProviderFolder(accountState.get(), QUuid::createUuid().toString(QUuid::WithoutBraces), QStringLiteral("Personal"));
        QVERIFY(fileProvider);
        QTRY_VERIFY(fileProvider->isReady());

        const auto status = classic->syncResult().status();
        const auto errors = classic->syncResult().errorStrings();
        QSignalSpy classicChanged(classic, &Folder::syncStateChange);
        QSignalSpy fileProviderChanged(fileProvider, &Folder::syncStateChange);
        for (const auto result : {ConnectionValidator::Connected, ConnectionValidator::StatusNotFound, ConnectionValidator::CaptivePortal, ConnectionValidator::Connected}) {
            validated(accountState.get(), result);
        }
        QVERIFY(reportBackendState(fileProvider, Vfs::BackendState::DisabledByUser, {}));
        QCOMPARE(fileProvider->syncResult().status(), SyncResult::Error);
        QCOMPARE(fileProviderChanged.count(), 1);

        QCOMPARE(classic->syncResult().status(), status);
        QCOMPARE(classic->syncResult().errorStrings(), errors);
        QCOMPARE(classic->backendState(), Vfs::BackendState::Idle);
        QCOMPARE(classicChanged.count(), 0);
        // the other folder's pause is its own
        fileProvider->setSyncPaused(true);
        QCOMPARE(classic->syncResult().status(), status);
        QVERIFY(!classic->syncPaused());
    }

    /// Every row of the folder's state: a setup error, pause, unavailability, the vfs not started, then the backend's state, in this order of precedence.
    void testSyncResultMapping_data()
    {
        QTest::addColumn<bool>("paused");
        QTest::addColumn<bool>("available");
        QTest::addColumn<int>("backend");
        QTest::addColumn<QString>("message");
        QTest::addColumn<int>("status");
        QTest::addColumn<QStringList>("errors");

        using BS = Vfs::BackendState;
        const QString unavailable = QStringLiteral("The folder has been disabled or removed from the server");
        const auto row = [](const char *name, bool paused, bool available, BS backend, const QString &message, SyncResult::Status status, const QStringList &errors) {
            QTest::newRow(name) << paused << available << static_cast<int>(backend) << message << static_cast<int>(status) << errors;
        };
        row("idle", false, true, BS::Idle, {}, SyncResult::Success, {});
        row("busy", false, true, BS::Busy, {}, SyncResult::Success, {});
        row("offline with message", false, true, BS::Offline, QStringLiteral("no route"), SyncResult::Offline, {QStringLiteral("no route")});
        row("offline without message", false, true, BS::Offline, {}, SyncResult::Offline, {QStringLiteral("The server is not reachable")});
        row("error with message", false, true, BS::Error, QStringLiteral("broken"), SyncResult::Error, {QStringLiteral("broken")});
        row("error without message", false, true, BS::Error, {}, SyncResult::Error, {QStringLiteral("The folder's files can't be served")});
        // the plugin's own text is not shown: the folder says where it was switched off
        row("disabled by user", false, true, BS::DisabledByUser, QStringLiteral("plugin text"), SyncResult::Error, {QStringLiteral("Switched off in System Settings")});
        for (const auto &[name, backend] : {std::pair{"idle", BS::Idle}, std::pair{"busy", BS::Busy}, std::pair{"offline", BS::Offline}, std::pair{"error", BS::Error},
                 std::pair{"disabled", BS::DisabledByUser}}) {
            // (the name is kept alive by the static strings of this table)
            static QList<QByteArray> names;
            names.append(QByteArray("paused, ") + name);
            row(names.last().constData(), true, true, backend, QStringLiteral("x"), SyncResult::Paused, {});
            names.append(QByteArray("unavailable, ") + name);
            row(names.last().constData(), false, false, backend, QStringLiteral("x"), SyncResult::Unavailable, {unavailable});
            names.append(QByteArray("paused and unavailable, ") + name);
            row(names.last().constData(), true, false, backend, QStringLiteral("x"), SyncResult::Paused, {});
        }
    }

    void testSyncResultMapping()
    {
        QFETCH(bool, paused);
        QFETCH(bool, available);
        QFETCH(int, backend);
        QFETCH(QString, message);
        QFETCH(int, status);
        QFETCH(QStringList, errors);

        auto accountState = createDummyAccount();
        validated(accountState.get(), ConnectionValidator::StatusNotFound);
        Folder *folder = addFileProviderFolder(accountState.get(), QUuid::createUuid().toString(QUuid::WithoutBraces), QStringLiteral("Personal"));
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        // in either order, the same: the backend's state comes first or last
        if (paused) {
            folder->setSyncPaused(true);
        }
        QVERIFY(reportBackendState(folder, static_cast<Vfs::BackendState>(backend), message));
        if (!available) {
            folder->setAvailable(false);
        }
        QCOMPARE(folder->backendState(), static_cast<Vfs::BackendState>(backend));
        QCOMPARE(static_cast<int>(folder->syncResult().status()), status);
        QCOMPARE(folder->syncResult().errorStrings(), errors);
    }

    /// The vfs not having started outranks what its backend reports; the report is not lost.
    void testBackendStateBeforeTheVfsStarted()
    {
        auto accountState = createDummyAccount();
        validated(accountState.get(), ConnectionValidator::StatusNotFound);
        Folder *folder = addFileProviderFolder(accountState.get(), QUuid::createUuid().toString(QUuid::WithoutBraces), QStringLiteral("Personal"));
        QVERIFY(folder);
        QVERIFY(!folder->isReady());
        QCOMPARE(folder->syncResult().status(), SyncResult::NotYetStarted);
        Q_EMIT folder->vfs().backendStateChanged(Vfs::BackendState::Error);
        QCOMPARE(folder->backendState(), Vfs::BackendState::Error);
        QCOMPARE(folder->syncResult().status(), SyncResult::NotYetStarted);
        QTRY_VERIFY(folder->isReady());
        QCOMPARE(folder->syncResult().status(), SyncResult::Error);
    }

    /// syncStateChange() is emitted once per change of what the folder shows (or of backendState()), never for the same state again,
    /// and not for the host state it pushes.
    void testSyncStateChangeOnlyOnRealChange()
    {
        auto accountState = createDummyAccount();
        validated(accountState.get(), ConnectionValidator::StatusNotFound);
        Folder *folder = addFileProviderFolder(accountState.get(), QUuid::createUuid().toString(QUuid::WithoutBraces), QStringLiteral("Personal"));
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        QSignalSpy stateChanged(folder, &Folder::syncStateChange);
        int expected = 0;
        const auto step = [&](const char *what, int emitted) {
            expected += emitted;
            if (stateChanged.count() != expected) {
                qWarning() << what << ": syncStateChange emitted" << stateChanged.count() << "times in all, expected" << expected;
            }
            QCOMPARE(stateChanged.count(), expected);
        };
        const auto report = [&](Vfs::BackendState state, const QString &message) { QVERIFY(reportBackendState(folder, state, message)); };

        // the host state follows the account; the folder's state doesn't
        for (const auto status : {ConnectionValidator::Connected, ConnectionValidator::StatusNotFound, ConnectionValidator::CaptivePortal, ConnectionValidator::Connected}) {
            validated(accountState.get(), status);
        }
        step("account states", 0);
        report(Vfs::BackendState::Idle, {});
        step("Idle again", 0);
        report(Vfs::BackendState::Offline, QStringLiteral("a"));
        step("Offline", 1);
        report(Vfs::BackendState::Offline, QStringLiteral("a"));
        step("Offline, same message", 0);
        report(Vfs::BackendState::Offline, QStringLiteral("b"));
        step("Offline, other message", 1);
        report(Vfs::BackendState::Error, QStringLiteral("b"));
        step("Error", 1);
        report(Vfs::BackendState::DisabledByUser, QStringLiteral("b"));
        step("DisabledByUser", 1);
        // the message of DisabledByUser is not shown: a new one changes nothing
        report(Vfs::BackendState::DisabledByUser, QStringLiteral("c"));
        step("DisabledByUser, other message", 0);

        // pause: one change each way, none for pausing a paused folder
        folder->setSyncPaused(true);
        step("paused", 1);
        folder->setSyncPaused(true);
        step("paused again", 0);
        // underneath: the backend state changes without the shown state changing, announced once; the same again is not
        report(Vfs::BackendState::Busy, {});
        step("Busy while paused", 1);
        report(Vfs::BackendState::Busy, {});
        step("Busy again while paused", 0);
        // (a message alone, while paused, changes nothing shown)
        report(Vfs::BackendState::Error, QStringLiteral("x"));
        step("Error while paused", 1);
        report(Vfs::BackendState::Error, QStringLiteral("y"));
        step("Error, other message, while paused", 0);
        validated(accountState.get(), ConnectionValidator::StatusNotFound);
        step("account state while paused", 0);
        folder->setSyncPaused(false);
        step("resumed", 1);
        QCOMPARE(folder->syncResult().status(), SyncResult::Error);
    }

    /// Pause-when-metered takes the account to Connecting like a captive portal does: Offline for the host, and Online again when the
    /// metered connection ends.
    void testHostStateOnAMeteredConnection()
    {
        ConfigFile().setPauseSyncWhenMetered(true);
        auto restore = qScopeGuard([] { ConfigFile().setPauseSyncWhenMetered(false); });
        auto accountState = createDummyAccount();
        connectAccount(accountState.get());
        Folder *folder = addFileProviderFolder(accountState.get(), QUuid::createUuid().toString(QUuid::WithoutBraces), QStringLiteral("Personal"));
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        QCOMPARE(pushedHostState(folder), Vfs::HostState::Online);

        Q_EMIT NetworkInformation::instance()->isMeteredChanged(true);
        QCOMPARE(accountState->state(), AccountState::Connecting);
        QCOMPARE(pushedHostState(folder), Vfs::HostState::Offline);
        Q_EMIT NetworkInformation::instance()->isMeteredChanged(false);
        QCOMPARE(accountState->state(), AccountState::Connected);
        QCOMPARE(pushedHostState(folder), Vfs::HostState::Online);
    }

    /// A launch: the account is Connecting while the folder starts, then Connected. The Space is started once, when the account is
    /// connected, and not again when the account comes and goes afterwards. Seen from the server: one PROPFIND of the Space's root.
    void testLaunchStartsTheSpaceOnce()
    {
        auto accountState = createDummyAccount();
        auto *am = dynamic_cast<FakeAM *>(accountState->account()->accessManager());
        QVERIFY(am);
        int rootRequests = 0;
        am->setOverride([&rootRequests, am](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == QByteArrayLiteral("PROPFIND") && request.rawHeader("Depth") == QByteArrayLiteral("0")) {
                ++rootRequests;
                return answeredRootPropfind(am, op, request);
            }
            return nullptr;
        });

        QCOMPARE(accountState->state(), AccountState::Connecting);
        Folder *folder = addFileProviderFolder(accountState.get(), QUuid::createUuid().toString(QUuid::WithoutBraces), QStringLiteral("Personal"));
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        // not for an account that can't be reached
        QTest::qWait(100);
        QCOMPARE(rootRequests, 0);
        QCOMPARE(pushedHostState(folder), Vfs::HostState::Offline);

        connectAccount(accountState.get());
        QCOMPARE(pushedHostState(folder), Vfs::HostState::Online);
        QTRY_COMPARE(rootRequests, 1);
        QTest::qWait(100);
        QCOMPARE(rootRequests, 1);

        // the connection comes and goes: the Space is started
        validated(accountState.get(), ConnectionValidator::StatusNotFound);
        connectAccount(accountState.get());
        validated(accountState.get(), ConnectionValidator::CaptivePortal);
        connectAccount(accountState.get());
        QTest::qWait(100);
        QCOMPARE(rootRequests, 1);
    }

    /** A start still waiting for the server when the account goes offline, or the folder is paused, is ended (the backend ends what
     * is in flight when it leaves Online) and runs again once Online: not a failure of the Space, so the folder's state and
     * backendState() don't change.
     */
    void testInterruptedStartRunsAgainUnreported()
    {
        auto accountState = createDummyAccount();
        auto *am = dynamic_cast<FakeAM *>(accountState->account()->accessManager());
        QVERIFY(am);
        int rootRequests = 0;
        // the server never answers the start (FakeAM hangs on the dav root without a trailing slash)
        am->setOverride([&rootRequests](QNetworkAccessManager::Operation, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == QByteArrayLiteral("PROPFIND") && request.rawHeader("Depth") == QByteArrayLiteral("0")) {
                ++rootRequests;
            }
            return nullptr;
        });
        Folder *folder = addFileProviderFolder(accountState.get(), QUuid::createUuid().toString(QUuid::WithoutBraces), QStringLiteral("Personal"));
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        connectAccount(accountState.get());
        QTRY_COMPARE(rootRequests, 1);
        const auto status = folder->syncResult().status();
        QSignalSpy stateChanged(folder, &Folder::syncStateChange);

        validated(accountState.get(), ConnectionValidator::StatusNotFound);
        QTest::qWait(50);
        QCOMPARE(rootRequests, 1);
        connectAccount(accountState.get());
        QTRY_COMPARE(rootRequests, 2);
        QCOMPARE(stateChanged.count(), 0);
        folder->setSyncPaused(true);
        stateChanged.clear();
        folder->setSyncPaused(false);
        QTRY_COMPARE(rootRequests, 3);
        QTest::qWait(50);
        QCOMPARE(rootRequests, 3);
        QCOMPARE(folder->backendState(), Vfs::BackendState::Idle);
        QCOMPARE(folder->syncResult().status(), status);
        // only the pause's own end was shown
        QCOMPARE(stateChanged.count(), 1);
    }

    void testSetupErrorIsKept()
    {
        auto accountState = createDummyAccount();
        // the plugin can't start: no File Provider backend
        const QByteArray root = qgetenv(testRootEnv);
        qunsetenv(testRootEnv);
        auto restoreRoot = qScopeGuard([root] { qputenv(testRootEnv, root); });

        Folder *folder = addFileProviderFolder(accountState.get(), QUuid::createUuid().toString(QUuid::WithoutBraces), QStringLiteral("Broken"));
        QVERIFY(folder);
        QTRY_VERIFY(folder->hasSetupError());
        QVERIFY(!folder->isReady());

        // no condition replaces it
        folder->setAvailable(false);
        QCOMPARE(folder->syncResult().status(), SyncResult::SetupError);
        folder->setSyncPaused(true);
        QCOMPARE(folder->syncResult().status(), SyncResult::SetupError);
        QVERIFY(!folder->definition().paused());
    }

    void testClassicSyncStateUnchanged()
    {
        auto accountState = createDummyAccount();
        FolderMan *folderMan = TestUtils::folderMan();
        auto dir = TestUtils::createTempDir();
        QVERIFY(dir.isValid());

        Folder *folder = folderMan->addFolder(accountState.get(), TestUtils::createDummyFolderDefinition(accountState->account(), dir.path()));
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());

        folder->setSyncPaused(true);
        QCOMPARE(folder->syncResult().status(), SyncResult::Paused);
        folder->setSyncPaused(false);
        QCOMPARE(folder->syncResult().status(), SyncResult::NotYetStarted);

        QSignalSpy stateChanged(folder, &Folder::syncStateChange);
        QSignalSpy canSyncChanged(folder, &Folder::canSyncChanged);
        folder->setAvailable(false);
        QCOMPARE(folder->syncResult().status(), SyncResult::Unavailable);
        QVERIFY(!folder->syncResult().errorStrings().isEmpty());
        QCOMPARE(stateChanged.count(), 1);
        QCOMPARE(canSyncChanged.count(), 1);

        // a classic folder has no precedence: resuming goes to NotYetStarted whatever the space is doing
        folder->setSyncPaused(true);
        QCOMPARE(folder->syncResult().status(), SyncResult::Paused);
        folder->setSyncPaused(false);
        QCOMPARE(folder->syncResult().status(), SyncResult::NotYetStarted);
    }

    void testClassicFolderFromGuiUnchanged()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        FolderMan *folderMan = TestUtils::folderMan();
        auto dir = TestUtils::createTempDir();
        QVERIFY(dir.isValid());
        const QString spaceId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        const QString localPath = dir.path() + QStringLiteral("/classic");

        auto description = connectionDescription(account, spaceId, QStringLiteral("Classic"), false);
        description.localPath = localPath;
        folderMan->addFolderFromGui(accountState.get(), description);

        Folder *folder = folderMan->folder(account->uuid(), spaceId);
        QVERIFY(folder);
        QCOMPARE(folder->definition().virtualFilesMode(), Vfs::Off);
        QVERIFY(folder->vfs().usesSyncEngine());
        // the local path is the requested one, the journal sits in it under the usual name
        QCOMPARE(folder->definition().localPath(), localPath + QLatin1Char('/'));
        QVERIFY(QFileInfo(localPath).isDir());
        QCOMPARE(folder->definition().journalPath(), SyncJournalDb::makeDbName(folder->definition().localPath()));
        QVERIFY(QFileInfo::exists(folder->definition().absoluteJournalPath()));
        QVERIFY(!folder->definition().localPath().contains(QStringLiteral("fileprovider")));
        // the selective sync list of the request is applied
        QCOMPARE(folder->selectiveSyncExclusions(), QSet<QString>{QStringLiteral("excluded/")});

        // removing it removes neither the local folder nor anything in the stub area
        folderMan->removeFolderFromGui(folder);
        QVERIFY(QFileInfo(localPath).isDir());
    }

    void testAccountRemovalForgetsKeptDefinitions()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        Account *account = accountState->account();
        FolderMan *folderMan = TestUtils::folderMan();

        // the account has nothing but a File Provider definition the last launch couldn't load
        FolderDefinition kept(account->davUrl(), QStringLiteral("space-kept"), QStringLiteral("Kept"));
        kept.setVirtualFilesMode(Vfs::MacFileProvider);
        kept.setLocalPath(expectedStubPath(account->uuid(), kept.id()));
        saveDefinition(account, kept);
        QVERIFY(folderMan->setupFoldersFromConfig().has_value());
        QVERIFY(!folderMan->folder(account->uuid(), QStringLiteral("space-kept")));

        Q_EMIT AccountManager::instance()->accountRemoved(accountState.get());

        // the account is gone for the tracking: its space is an ordinary one now, offered like any other
        QVERIFY(serveDrives(account, {{QStringLiteral("space-kept"), kept.webDavUrl()}}));
        QSignalSpy unsynced(folderMan, &FolderMan::unsyncedSpaceCountChanged);
        Q_EMIT account->credentialsFetched();
        QTRY_VERIFY(!unsynced.isEmpty());
        QCOMPARE(unsynced.last().at(1).toInt(), 1);
        QCOMPARE(unsynced.last().at(2).toInt(), 1);
    }

    void testAccountRemovalDeletesStubsOfLoadedFolders()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        Account *account = accountState->account();
        FolderMan *folderMan = TestUtils::folderMan();
        const QString spaceId = QUuid::createUuid().toString(QUuid::WithoutBraces);

        Folder *folder = addFileProviderFolder(accountState.get(), spaceId, QStringLiteral("Loaded"));
        QVERIFY(folder);
        const QString stub = folder->definition().localPath();
        const QString journal = folder->definition().absoluteJournalPath();
        const QString itemsDb = accountDataDir(account->uuid()) + QStringLiteral("items.db");
        QVERIFY(writeFile(itemsDb));

        FolderDefinition kept(account->davUrl(), QStringLiteral("space-kept"), QStringLiteral("Kept"));
        kept.setVirtualFilesMode(Vfs::MacFileProvider);
        kept.setLocalPath(expectedStubPath(account->uuid(), kept.id()));
        saveDefinition(account, kept);

        // launch: the loaded folder comes back, the kept definition doesn't
        folderMan->shutdown();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(folderMan->setupFoldersFromConfig().has_value());
        QVERIFY(folderMan->folder(account->uuid(), spaceId));
        QVERIFY(!folderMan->folder(account->uuid(), QStringLiteral("space-kept")));
        QVERIFY(QFileInfo(stub).isDir());
        QVERIFY(QFileInfo::exists(journal));
        const QString keptStub = kept.localPath();

        Q_EMIT AccountManager::instance()->accountRemoved(accountState.get());

        QVERIFY(!folderMan->folder(account->uuid(), spaceId));
        QVERIFY(!QFileInfo::exists(stub));
        QVERIFY(!QFileInfo::exists(journal));
        // only loaded folders are cleaned up, the account's directory and the kept definition's stub stay
        QVERIFY(QFileInfo(accountDataDir(account->uuid())).isDir());
        QVERIFY(QFileInfo::exists(itemsDb));
        QVERIFY(QFileInfo(keptStub).isDir());

        // the kept space is forgotten, too
        QVERIFY(serveDrives(account, {{QStringLiteral("space-kept"), kept.webDavUrl()}}));
        QSignalSpy unsynced(folderMan, &FolderMan::unsyncedSpaceCountChanged);
        Q_EMIT account->credentialsFetched();
        QTRY_VERIFY(!unsynced.isEmpty());
        QCOMPARE(unsynced.last().at(1).toInt(), 1);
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
