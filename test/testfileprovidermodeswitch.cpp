// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QtTest>

#include "accountmanager.h"
#include "accountstate.h"
#include "common/vfs.h"
#include "configfile.h"
#include "folderman.h"
#include "folderwizard/folderwizard.h"
#include "graphapi/spacesmanager.h"
#include "theme.h"

#include "testutils/testutils.h"

#include <syncenginetestutils.h>

using namespace OCC;

namespace {

const char testRootEnv[] = "OWNCLOUD_FILEPROVIDER_TEST_ROOT";

using AccountStateRaii = TestUtils::TestUtilsPrivate::AccountStateRaii;

Vfs::Mode preferredMode()
{
    return VfsPluginManager::instance().preferredVfsModeForNewFolders();
}

QVariant accountFlag(Account *account)
{
    return ConfigFile::makeQSettings().value(QStringLiteral("Accounts/%1/virtualFilesMode").arg(account->groupIndex()));
}

// the account's directory in the stub area, which also holds the plugin's items.db; spelled out like in FolderManFileProviderTest
QString accountDataDir(const QUuid &accountUuid)
{
    return ConfigFile::configPath() + QStringLiteral("fileprovider/") + accountUuid.toString(QUuid::WithoutBraces) + QLatin1Char('/');
}

QString expectedStubPath(const QUuid &accountUuid, const QByteArray &folderId)
{
    return accountDataDir(accountUuid) + QString::fromUtf8(folderId) + QLatin1Char('/');
}

QUrl spaceUrl(Account *account, const QString &spaceId)
{
    return Utility::concatUrlPath(account->url(), QStringLiteral("/dav/spaces/") + spaceId);
}

// Serves GET /graph/v1.0/me/drives with one project drive per (id, webDavUrl), named like its id. An empty url makes every
// folder for the space fail: FolderMan refuses a definition without one. (It changes the drive's etag, too: the spaces manager
// only takes an update with a new etag.)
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
                QJsonObject{{QStringLiteral("id"), id}, {QStringLiteral("eTag"), QStringLiteral("\"%1%2\"").arg(id, webDavUrl.isEmpty() ? QStringLiteral("-nourl") : QString())},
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

bool serveSpaces(Account *account, const QStringList &spaceIds)
{
    QList<std::pair<QString, QUrl>> drives;
    for (const auto &id : spaceIds) {
        drives.append({id, spaceUrl(account, id)});
    }
    return serveDrives(account, drives);
}

bool writeFile(const QString &path, const QByteArray &data)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return false;
    }
    return file.write(data) == data.size();
}

QByteArray readFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    return file.readAll();
}

// every folder definition of the account in the settings
QList<FolderDefinition> savedDefinitions(Account *account)
{
    auto settings = ConfigFile::makeQSettings();
    settings.beginGroup(QStringLiteral("Accounts/%1/Folders").arg(account->groupIndex()));
    QList<FolderDefinition> definitions;
    for (const auto &group : settings.childGroups()) {
        settings.beginGroup(group);
        definitions.append(FolderDefinition::load(settings, group.toUtf8()));
        settings.endGroup();
    }
    return definitions;
}

void saveDefinition(Account *account, const FolderDefinition &definition)
{
    auto settings = ConfigFile::makeQSettings();
    settings.beginGroup(QStringLiteral("Accounts/%1/Folders/%2").arg(account->groupIndex(), QString::fromUtf8(definition.id())));
    FolderDefinition::save(settings, definition);
    settings.endGroup();
    settings.sync();
}

// the directories below the account's stub area: the stubs of its File Provider folders
QStringList stubDirectories(const QUuid &accountUuid)
{
    return QDir(accountDataDir(accountUuid)).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
}

QString canonical(const QString &path)
{
    return QFileInfo(path).canonicalFilePath();
}

const QByteArray fileContents = QByteArrayLiteral("the user's data");

}

class TestFileProviderModeSwitch : public QObject
{
    Q_OBJECT

private:
    // plays the File Provider domain: File Provider folders start on a plain directory below it, never on the real one
    QTemporaryDir _testRoot = TestUtils::createTempDir();

    QString domainRoot(const QUuid &accountUuid) const { return QDir(_testRoot.path()).filePath(accountUuid.toString(QUuid::WithoutBraces)); }

    // A classic account, created with the given spaces like the new account wizard's "sync all" does: classic folders below
    // the sync root syncRoot, each holding a file, then all of them idle and fully synced.
    void makeClassicAccount(AccountStateRaii &accountState, const QString &syncRoot, const QStringList &spaceIds)
    {
        FolderMan *folderMan = TestUtils::folderMan();
        accountState = createDummyAccountWithFileSupport({});
        Account *account = accountState->account();
        account->setDefaultSyncRoot(syncRoot);
        QVERIFY(serveSpaces(account, spaceIds));

        folderMan->setUpInitialSyncFolders(accountState.get(), false);
        Q_EMIT account->credentialsFetched();
        for (const auto &spaceId : spaceIds) {
            QTRY_VERIFY(folderMan->folder(account->uuid(), spaceId));
            Folder *folder = folderMan->folder(account->uuid(), spaceId);
            QCOMPARE(folder->definition().virtualFilesMode(), Vfs::Off);
            QTRY_VERIFY(folder->isReady());
            QVERIFY(writeFile(folder->path() + QStringLiteral("hello.txt"), fileContents));
            folder->setSyncState(SyncResult::Success);
        }
        QVERIFY(!folderMan->accountUsesFileProvider(account->uuid()));
    }

    // A File Provider account, created with the given spaces like the new account wizard's "virtual files" does
    void makeFileProviderAccount(AccountStateRaii &accountState, const QString &syncRoot, const QStringList &spaceIds)
    {
        FolderMan *folderMan = TestUtils::folderMan();
        accountState = createDummyAccountWithFileSupport({});
        Account *account = accountState->account();
        if (!syncRoot.isEmpty()) {
            account->setDefaultSyncRoot(syncRoot);
        }
        QVERIFY(serveSpaces(account, spaceIds));

        folderMan->setUpInitialSyncFolders(accountState.get(), true);
        Q_EMIT account->credentialsFetched();
        for (const auto &spaceId : spaceIds) {
            QTRY_VERIFY(folderMan->folder(account->uuid(), spaceId));
            Folder *folder = folderMan->folder(account->uuid(), spaceId);
            QCOMPARE(folder->definition().virtualFilesMode(), Vfs::MacFileProvider);
            QTRY_VERIFY(folder->isReady());
        }
        QVERIFY(folderMan->accountUsesFileProvider(account->uuid()));
    }

    // the space now serves no webDavUrl: a new folder for it fails, the one it has is unaffected
    void breakSpace(Account *account, const QStringList &spaceIds, const QString &brokenId)
    {
        QList<std::pair<QString, QUrl>> drives;
        for (const auto &id : spaceIds) {
            drives.append({id, id == brokenId ? QUrl() : spaceUrl(account, id)});
        }
        QVERIFY(serveDrives(account, drives));
        Q_EMIT account->credentialsFetched();
        QTRY_VERIFY(account->spacesManager()->space(brokenId) && account->spacesManager()->space(brokenId)->webDavUrl().isEmpty());
    }

    static void verifyNoMixedAccount(Account *account, Vfs::Mode mode)
    {
        FolderMan *folderMan = TestUtils::folderMan();
        for (Folder *f : folderMan->foldersForAccount(account->uuid())) {
            QCOMPARE(f->definition().virtualFilesMode(), mode);
        }
        for (const auto &definition : savedDefinitions(account)) {
            QCOMPARE(definition.virtualFilesMode(), mode);
        }
        // and the folder wizard keeps it that way
        const auto setup = FolderWizard::setup(preferredMode(), Theme::instance()->forceVirtualFilesOption(), folderMan->accountUsesFileProvider(account->uuid()));
        QCOMPARE(setup.useFileProvider, mode == Vfs::MacFileProvider);
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(_testRoot.isValid());
        qputenv(testRootEnv, _testRoot.path().toUtf8());
#ifdef OC_TEST_EXPECTS_FILE_PROVIDER
        // built with the File Provider: its cases must run, not skip
        QCOMPARE(preferredMode(), Vfs::MacFileProvider);
#endif
        QVERIFY(TestUtils::folderMan());
    }

    void cleanupTestCase() { qunsetenv(testRootEnv); }

    void testNothingOfferedWithoutThePlugin()
    {
        if (preferredMode() == Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is available in this build");
        }
        FolderMan *folderMan = TestUtils::folderMan();
        auto accountState = createDummyAccount();
        Account *account = accountState->account();

        QCOMPARE(folderMan->virtualFilesSwitch(account->uuid()), FolderMan::VirtualFilesSwitch::None);
        const auto result = folderMan->switchAccountToFileProvider(accountState.get());
        QVERIFY(!result.error.isEmpty());
        QVERIFY(!accountFlag(account).isValid());
        QVERIFY(!folderMan->accountUsesFileProvider(account->uuid()));
    }

    void testOffers()
    {
        FolderMan *folderMan = TestUtils::folderMan();

        // a classic account: only when the File Provider is available
        auto classic = createDummyAccount();
        QCOMPARE(folderMan->virtualFilesSwitch(classic->account()->uuid()),
            preferredMode() == Vfs::MacFileProvider ? FolderMan::VirtualFilesSwitch::ToFileProvider : FolderMan::VirtualFilesSwitch::None);

        // a File Provider account always has the way back, also when this build can't load the File Provider
        auto fileProvider = createDummyAccount();
        folderMan->setAccountUsesFileProvider(fileProvider.get(), true);
        QCOMPARE(folderMan->virtualFilesSwitch(fileProvider->account()->uuid()), FolderMan::VirtualFilesSwitch::ToClassic);
        // and it can't switch "again"
        QVERIFY(!folderMan->switchAccountToFileProvider(fileProvider.get()).error.isEmpty());
        QVERIFY(!folderMan->switchAccountToClassic(classic.get()).error.isEmpty());
        QVERIFY(!accountFlag(classic->account()).isValid());
    }

    void testKeptDefinitionsAreDroppedOnTheWayBack()
    {
        FolderMan *folderMan = TestUtils::folderMan();
        // a launch, with no folders around
        folderMan->shutdown();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);

        auto root = TestUtils::createTempDir();
        QVERIFY(root.isValid());
        auto accountState = createDummyAccountWithFileSupport({});
        Account *account = accountState->account();
        account->setDefaultSyncRoot(root.path());

        // a File Provider definition the launch can't load (no journal path, as if the plugin was missing): kept in the settings
        FolderDefinition kept(spaceUrl(account, QStringLiteral("space-kept")), QStringLiteral("space-kept"), QStringLiteral("Kept"));
        kept.setVirtualFilesMode(Vfs::MacFileProvider);
        kept.setLocalPath(expectedStubPath(account->uuid(), kept.id()));
        saveDefinition(account, kept);
        QVERIFY(folderMan->setupFoldersFromConfig().has_value());
        QVERIFY(!folderMan->folder(account->uuid(), QStringLiteral("space-kept")));
        QVERIFY(folderMan->accountUsesFileProvider(account->uuid()));
        QCOMPARE(folderMan->virtualFilesSwitch(account->uuid()), FolderMan::VirtualFilesSwitch::ToClassic);

        QVERIFY(serveSpaces(account, {QStringLiteral("space-kept")}));
        Q_EMIT account->credentialsFetched();
        QTRY_VERIFY(account->spacesManager()->isReady());

        const auto result = folderMan->switchAccountToClassic(accountState.get());
        QVERIFY2(result.error.isEmpty(), qPrintable(result.error));
        QVERIFY(result.failedSpaces.isEmpty());

        // the space is a classic one now, its kept definition is gone
        Folder *folder = folderMan->folder(account->uuid(), QStringLiteral("space-kept"));
        QVERIFY(folder);
        QCOMPARE(folder->definition().virtualFilesMode(), Vfs::Off);
        QVERIFY(folder->path().startsWith(canonical(root.path()) + QLatin1Char('/')));
        const auto definitions = savedDefinitions(account);
        QCOMPARE(definitions.size(), 1);
        QCOMPARE(definitions.first().id(), folder->id());
        QVERIFY(!accountFlag(account).isValid());
        QVERIFY(!folderMan->accountUsesFileProvider(account->uuid()));
        verifyNoMixedAccount(account, Vfs::Off);
    }

    void testClassicToFileProvider()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        FolderMan *folderMan = TestUtils::folderMan();
        auto root = TestUtils::createTempDir();
        QVERIFY(root.isValid());
        const QStringList spaceIds{QStringLiteral("space-a"), QStringLiteral("space-b")};
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeClassicAccount(accountState, root.path(), spaceIds);
        if (QTest::currentTestFailed()) {
            return;
        }
        Account *account = accountState->account();
        QCOMPARE(folderMan->virtualFilesSwitch(account->uuid()), FolderMan::VirtualFilesSwitch::ToFileProvider);
        QVERIFY(folderMan->switchToFileProviderBlocker(account->uuid()).isEmpty());

        QStringList classicPaths;
        QStringList journals;
        for (Folder *f : folderMan->foldersForAccount(account->uuid())) {
            classicPaths.append(f->cleanPath());
            journals.append(f->definition().absoluteJournalPath());
            QVERIFY(QFileInfo::exists(journals.last()));
        }

        QSignalSpy unsynced(folderMan, &FolderMan::unsyncedSpaceCountChanged);
        const auto result = folderMan->switchAccountToFileProvider(accountState.get());
        QVERIFY2(result.error.isEmpty(), qPrintable(result.error));
        QVERIFY(result.failedSpaces.isEmpty());
        QStringList reported = result.unsyncedLocalPaths;
        QStringList expected;
        for (const auto &path : std::as_const(classicPaths)) {
            expected.append(QDir::toNativeSeparators(path));
        }
        reported.sort();
        expected.sort();
        QCOMPARE(reported, expected);

        // every space has a File Provider folder on its stub
        for (const auto &spaceId : spaceIds) {
            Folder *folder = folderMan->folder(account->uuid(), spaceId);
            QVERIFY(folder);
            QCOMPARE(folder->definition().virtualFilesMode(), Vfs::MacFileProvider);
            QCOMPARE(folder->definition().localPath(), expectedStubPath(account->uuid(), folder->id()));
            QTRY_VERIFY(folder->isReady());
        }
        QCOMPARE(folderMan->foldersForAccount(account->uuid()).size(), spaceIds.size());
        QCOMPARE(accountFlag(account).toString(), QStringLiteral("macfileprovider"));
        QCOMPARE(folderMan->virtualFilesSwitch(account->uuid()), FolderMan::VirtualFilesSwitch::ToClassic);
        verifyNoMixedAccount(account, Vfs::MacFileProvider);
        QCOMPARE(savedDefinitions(account).size(), spaceIds.size());

        // the classic files are untouched, only the journals are gone
        for (const auto &path : std::as_const(classicPaths)) {
            QCOMPARE(readFile(path + QStringLiteral("/hello.txt")), fileContents);
        }
        for (const auto &journal : std::as_const(journals)) {
            QVERIFY(!QFileInfo::exists(journal));
        }

        // nothing is left unsynced
        QVERIFY(!unsynced.isEmpty());
        QCOMPARE(unsynced.last().at(0).toUuid(), account->uuid());
        QCOMPARE(unsynced.last().at(1).toInt(), 0);
        QCOMPARE(unsynced.last().at(2).toInt(), spaceIds.size());
    }

    void testRefusedUnlessIdleAndSynced_data()
    {
        QTest::addColumn<SyncResult::Status>("status");

        QTest::newRow("running") << SyncResult::SyncRunning;
        QTest::newRow("preparing") << SyncResult::SyncPrepare;
        QTest::newRow("aborting") << SyncResult::SyncAbortRequested;
        QTest::newRow("error") << SyncResult::Error;
        QTest::newRow("problem") << SyncResult::Problem;
        QTest::newRow("not yet started") << SyncResult::NotYetStarted;
        QTest::newRow("paused") << SyncResult::Paused;
        QTest::newRow("unavailable") << SyncResult::Unavailable;
    }

    void testRefusedUnlessIdleAndSynced()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        QFETCH(SyncResult::Status, status);
        FolderMan *folderMan = TestUtils::folderMan();
        auto root = TestUtils::createTempDir();
        QVERIFY(root.isValid());
        const QStringList spaceIds{QStringLiteral("space-a"), QStringLiteral("space-b")};
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeClassicAccount(accountState, root.path(), spaceIds);
        if (QTest::currentTestFailed()) {
            return;
        }
        Account *account = accountState->account();
        Folder *a = folderMan->folder(account->uuid(), QStringLiteral("space-a"));
        Folder *b = folderMan->folder(account->uuid(), QStringLiteral("space-b"));
        const QString journal = b->definition().absoluteJournalPath();
        b->setSyncState(status);

        // still offered, but refused, naming the folder
        QCOMPARE(folderMan->virtualFilesSwitch(account->uuid()), FolderMan::VirtualFilesSwitch::ToFileProvider);
        const QString blocker = folderMan->switchToFileProviderBlocker(account->uuid());
        QVERIFY(!blocker.isEmpty());
        QVERIFY2(blocker.contains(b->displayName()), qPrintable(blocker));
        const auto result = folderMan->switchAccountToFileProvider(accountState.get());
        QCOMPARE(result.error, blocker);
        QVERIFY(result.unsyncedLocalPaths.isEmpty());

        // nothing changed
        QCOMPARE(folderMan->folder(account->uuid(), QStringLiteral("space-a")), a);
        QCOMPARE(folderMan->folder(account->uuid(), QStringLiteral("space-b")), b);
        QCOMPARE(folderMan->foldersForAccount(account->uuid()).size(), 2);
        QVERIFY(QFileInfo::exists(journal));
        QVERIFY(!accountFlag(account).isValid());
        QVERIFY(stubDirectories(account->uuid()).isEmpty());
        verifyNoMixedAccount(account, Vfs::Off);
    }

    void testFileProviderToClassic()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        FolderMan *folderMan = TestUtils::folderMan();
        auto root = TestUtils::createTempDir();
        QVERIFY(root.isValid());
        const QStringList spaceIds{QStringLiteral("space-a"), QStringLiteral("space-b")};
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeFileProviderAccount(accountState, root.path(), spaceIds);
        if (QTest::currentTestFailed()) {
            return;
        }
        Account *account = accountState->account();
        QCOMPARE(folderMan->virtualFilesSwitch(account->uuid()), FolderMan::VirtualFilesSwitch::ToClassic);

        QStringList stubs;
        for (Folder *f : folderMan->foldersForAccount(account->uuid())) {
            stubs.append(f->definition().localPath());
            QVERIFY(QFileInfo::exists(f->definition().absoluteJournalPath()));
        }
        const QString itemsDb = accountDataDir(account->uuid()) + QStringLiteral("items.db");
        QVERIFY(QFileInfo::exists(itemsDb));
        QVERIFY(QFileInfo(domainRoot(account->uuid())).isDir());

        QSignalSpy unsynced(folderMan, &FolderMan::unsyncedSpaceCountChanged);
        const auto result = folderMan->switchAccountToClassic(accountState.get());
        QVERIFY2(result.error.isEmpty(), qPrintable(result.error));
        QVERIFY(result.failedSpaces.isEmpty());
        QVERIFY(result.unsyncedLocalPaths.isEmpty());

        // every space has a classic folder below the sync root
        for (const auto &spaceId : spaceIds) {
            Folder *folder = folderMan->folder(account->uuid(), spaceId);
            QVERIFY(folder);
            QCOMPARE(folder->definition().virtualFilesMode(), Vfs::Off);
            QVERIFY(folder->vfs().usesSyncEngine());
            QVERIFY2(folder->path().startsWith(canonical(root.path()) + QLatin1Char('/')), qPrintable(folder->path()));
            QVERIFY(QFileInfo(folder->path()).isDir());
        }
        QCOMPARE(folderMan->foldersForAccount(account->uuid()).size(), spaceIds.size());
        QVERIFY(!accountFlag(account).isValid());
        QVERIFY(!folderMan->accountUsesFileProvider(account->uuid()));
        QCOMPARE(folderMan->virtualFilesSwitch(account->uuid()), FolderMan::VirtualFilesSwitch::ToFileProvider);
        verifyNoMixedAccount(account, Vfs::Off);
        QCOMPARE(savedDefinitions(account).size(), spaceIds.size());

        // no stub, store or domain is left
        for (const auto &stub : std::as_const(stubs)) {
            QVERIFY2(!QFileInfo::exists(stub), qPrintable(stub));
        }
        QVERIFY(stubDirectories(account->uuid()).isEmpty());
        for (const auto &suffix : {QString(), QStringLiteral("-wal"), QStringLiteral("-shm")}) {
            QVERIFY2(!QFileInfo::exists(itemsDb + suffix), qPrintable(itemsDb + suffix));
        }
        QVERIFY(!QFileInfo::exists(domainRoot(account->uuid())));

        QVERIFY(!unsynced.isEmpty());
        QCOMPARE(unsynced.last().at(1).toInt(), 0);
        QCOMPARE(unsynced.last().at(2).toInt(), spaceIds.size());
    }

    void testRoundTripKeepsTheUnsyncedCopy()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        FolderMan *folderMan = TestUtils::folderMan();
        auto root = TestUtils::createTempDir();
        QVERIFY(root.isValid());
        const QString spaceId = QStringLiteral("space-a");
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeClassicAccount(accountState, root.path(), {spaceId});
        if (QTest::currentTestFailed()) {
            return;
        }
        Account *account = accountState->account();
        const QString oldPath = folderMan->folder(account->uuid(), spaceId)->cleanPath();

        QVERIFY(folderMan->switchAccountToFileProvider(accountState.get()).error.isEmpty());
        Folder *fileProviderFolder = folderMan->folder(account->uuid(), spaceId);
        QVERIFY(fileProviderFolder);
        QTRY_VERIFY(fileProviderFolder->isReady());

        QVERIFY(folderMan->switchAccountToClassic(accountState.get()).error.isEmpty());
        Folder *classic = folderMan->folder(account->uuid(), spaceId);
        QVERIFY(classic);
        QCOMPARE(classic->definition().virtualFilesMode(), Vfs::Off);
        // the new folder doesn't take over the unsynced copy, which stays as it was
        QVERIFY(classic->cleanPath() != oldPath);
        QCOMPARE(readFile(oldPath + QStringLiteral("/hello.txt")), fileContents);
        QVERIFY(!QFileInfo::exists(classic->path() + QStringLiteral("hello.txt")));
        QVERIFY(stubDirectories(account->uuid()).isEmpty());
        QVERIFY(!QFileInfo::exists(domainRoot(account->uuid())));
        verifyNoMixedAccount(account, Vfs::Off);
    }

    void testFailedSpaceToFileProvider()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        FolderMan *folderMan = TestUtils::folderMan();
        auto root = TestUtils::createTempDir();
        QVERIFY(root.isValid());
        const QStringList spaceIds{QStringLiteral("space-a"), QStringLiteral("space-broken")};
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeClassicAccount(accountState, root.path(), spaceIds);
        if (QTest::currentTestFailed()) {
            return;
        }
        Account *account = accountState->account();
        const QString brokenPath = folderMan->folder(account->uuid(), QStringLiteral("space-broken"))->cleanPath();
        breakSpace(account, spaceIds, QStringLiteral("space-broken"));
        if (QTest::currentTestFailed()) {
            return;
        }

        QSignalSpy unsynced(folderMan, &FolderMan::unsyncedSpaceCountChanged);
        const auto result = folderMan->switchAccountToFileProvider(accountState.get());
        QVERIFY2(result.error.isEmpty(), qPrintable(result.error));
        // reported
        QCOMPARE(result.failedSpaces, QStringList{QStringLiteral("space-broken")});
        QCOMPARE(result.unsyncedLocalPaths.size(), 2);

        // a File Provider account with the one folder that could be added, and the other space offered as unsynced
        QCOMPARE(accountFlag(account).toString(), QStringLiteral("macfileprovider"));
        Folder *a = folderMan->folder(account->uuid(), QStringLiteral("space-a"));
        QVERIFY(a);
        QCOMPARE(a->definition().virtualFilesMode(), Vfs::MacFileProvider);
        QVERIFY(!folderMan->folder(account->uuid(), QStringLiteral("space-broken")));
        QCOMPARE(folderMan->foldersForAccount(account->uuid()).size(), 1);
        verifyNoMixedAccount(account, Vfs::MacFileProvider);
        QCOMPARE(savedDefinitions(account).size(), 1);
        QVERIFY(!unsynced.isEmpty());
        QCOMPARE(unsynced.last().at(1).toInt(), 1);
        QCOMPARE(unsynced.last().at(2).toInt(), 2);

        // the failed folder left no stub behind, and its classic files are untouched
        QCOMPARE(stubDirectories(account->uuid()), QStringList{QString::fromUtf8(a->id())});
        QCOMPARE(readFile(brokenPath + QStringLiteral("/hello.txt")), fileContents);
        QTRY_VERIFY(a->isReady());
    }

    void testFailedSpaceToClassic()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        FolderMan *folderMan = TestUtils::folderMan();
        auto root = TestUtils::createTempDir();
        QVERIFY(root.isValid());
        const QStringList spaceIds{QStringLiteral("space-a"), QStringLiteral("space-broken")};
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeFileProviderAccount(accountState, root.path(), spaceIds);
        if (QTest::currentTestFailed()) {
            return;
        }
        Account *account = accountState->account();
        breakSpace(account, spaceIds, QStringLiteral("space-broken"));
        if (QTest::currentTestFailed()) {
            return;
        }

        QSignalSpy unsynced(folderMan, &FolderMan::unsyncedSpaceCountChanged);
        const auto result = folderMan->switchAccountToClassic(accountState.get());
        QVERIFY2(result.error.isEmpty(), qPrintable(result.error));
        QCOMPARE(result.failedSpaces, QStringList{QStringLiteral("space-broken")});

        // a classic account with the one folder that could be added
        QVERIFY(!accountFlag(account).isValid());
        QVERIFY(!folderMan->accountUsesFileProvider(account->uuid()));
        Folder *a = folderMan->folder(account->uuid(), QStringLiteral("space-a"));
        QVERIFY(a);
        QCOMPARE(a->definition().virtualFilesMode(), Vfs::Off);
        QVERIFY(!folderMan->folder(account->uuid(), QStringLiteral("space-broken")));
        QCOMPARE(folderMan->foldersForAccount(account->uuid()).size(), 1);
        verifyNoMixedAccount(account, Vfs::Off);
        QCOMPARE(savedDefinitions(account).size(), 1);
        QVERIFY(!unsynced.isEmpty());
        QCOMPARE(unsynced.last().at(1).toInt(), 1);
        QCOMPARE(unsynced.last().at(2).toInt(), 2);

        // every File Provider folder is gone, with the domain
        QVERIFY(stubDirectories(account->uuid()).isEmpty());
        QVERIFY(!QFileInfo::exists(domainRoot(account->uuid())));
    }

    void testDisabledByUserIsTracked()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        FolderMan *folderMan = TestUtils::folderMan();
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeFileProviderAccount(accountState, {}, {QStringLiteral("space-a")});
        if (QTest::currentTestFailed()) {
            return;
        }
        Folder *folder = folderMan->folder(accountState->account()->uuid(), QStringLiteral("space-a"));
        QVERIFY(!folderMan->isBackendDisabledByUser(folder));

        // checked right after each emission: the backend may report its own state once events are processed
        Q_EMIT folder->vfs().backendStateChanged(Vfs::BackendState::DisabledByUser);
        QVERIFY(folderMan->isBackendDisabledByUser(folder));
        Q_EMIT folder->vfs().backendStateChanged(Vfs::BackendState::Idle);
        QVERIFY(!folderMan->isBackendDisabledByUser(folder));
        Q_EMIT folder->vfs().backendStateChanged(Vfs::BackendState::DisabledByUser);
        QVERIFY(folderMan->isBackendDisabledByUser(folder));

        // a removed folder isn't tracked any more
        folderMan->removeFolderFromGui(folder);
        QVERIFY(!folderMan->isBackendDisabledByUser(folder));

        // a classic folder never is
        auto classicAccount = createDummyAccount();
        auto dir = TestUtils::createTempDir();
        QVERIFY(dir.isValid());
        Folder *classic = folderMan->addFolder(classicAccount.get(), TestUtils::createDummyFolderDefinition(classicAccount->account(), dir.path()));
        QVERIFY(classic);
        QTRY_VERIFY(classic->isReady());
        Q_EMIT classic->vfs().backendStateChanged(Vfs::BackendState::DisabledByUser);
        QVERIFY(!folderMan->isBackendDisabledByUser(classic));
        folderMan->removeFolderFromGui(classic);
    }
};

QTEST_GUILESS_MAIN(TestFileProviderModeSwitch)
#include "testfileprovidermodeswitch.moc"
