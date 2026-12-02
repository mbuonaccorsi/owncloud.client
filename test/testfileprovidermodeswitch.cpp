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
#include "folderwatcher.h"
#include "folderwizard/folderwizard.h"
#include "graphapi/spacesmanager.h"
#include "syncengine.h"
#include "theme.h"

#include "testutils/testutils.h"

#include <syncenginetestutils.h>

using namespace OCC;
using namespace std::chrono_literals;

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

// what switchAccountToFileProviderAfterFinalSync() reported
struct SwitchOutcome
{
    int doneCount = 0;
    FolderMan::VirtualFilesSwitchResult result;
};

std::shared_ptr<SwitchOutcome> requestSwitchToFileProvider(AccountState *accountState)
{
    auto outcome = std::make_shared<SwitchOutcome>();
    TestUtils::folderMan()->switchAccountToFileProviderAfterFinalSync(accountState, [outcome](const FolderMan::VirtualFilesSwitchResult &result) {
        ++outcome->doneCount;
        outcome->result = result;
    });
    return outcome;
}

// plays a sync of the folder that reports items and ends with status, as the scheduler would run it (most test accounts are never
// connected)
void playSync(Folder *folder, SyncResult::Status status = SyncResult::Success, const QList<SyncFileItemPtr> &items = {})
{
    Q_EMIT folder->syncStarted();
    for (const auto &item : items) {
        Q_EMIT folder->syncEngine()->itemCompleted(item);
    }
    folder->setSyncState(status);
    Q_EMIT folder->syncFinished(folder->syncResult());
}

SyncFileItemPtr completedItem(const QString &file, SyncFileItem::Status status)
{
    SyncFileItemPtr item(new SyncFileItem);
    item->_file = file;
    item->_status = status;
    return item;
}

// a change the folder's real watcher detected and still batches (FSEvents doesn't report this process's own writes)
bool detectChange(Folder *folder, const QString &path)
{
    auto *watcher = folder->findChild<FolderWatcher *>();
    return watcher && QMetaObject::invokeMethod(watcher, "changeDetected", Q_ARG(QSet<QString>, QSet<QString>{path}));
}

// Credentials that count as fetched, so the account connects for real (FakeCredentials never were). The connection check
// takes a fresh access manager each time and deletes it with its job: those get their own fake, with the same answers.
class FetchedCredentials : public FakeCredentials
{
public:
    FetchedCredentials(Account *account, FakeAM *am, QObject *parent)
        : FakeCredentials(account, am, parent)
        , _am(am)
    {
        _wasEverFetched = true;
    }

    OCC::AccessManager *createAccessManager() const override
    {
        if (!_handedOut) {
            _handedOut = true;
            return FakeCredentials::createAccessManager();
        }
        auto *am = new FakeAM(FileInfo{}, nullptr);
        am->setOverride(_override);
        return am;
    }

    void setOverride(const FakeAM::Override &override)
    {
        _override = override;
        _am->setOverride(override);
    }

private:
    FakeAM *_am;
    FakeAM::Override _override;
    mutable bool _handedOut = false;
};

// An account that really connects: the fake server answers the connection check and the server settings, and serves one
// space whose webDavUrl is the account's dav url, so its classic folder syncs with the fake server's files.
// hang a request of the fake server: returns the reply that never finishes, or null for the normal answer
using HangingRequests = std::function<bool(QNetworkAccessManager::Operation, const QNetworkRequest &)>;

AccountStateRaii connectedAccount(const QString &spaceId, const HangingRequests &hang = {})
{
    std::ignore = TestUtils::folderMan();
    auto *account = new Account(QUuid::createUuid(), QStringLiteral("admin"), QUrl(QStringLiteral("http://localhost/owncloud")));
    auto *am = new FakeAM(FileInfo{}, nullptr);
    auto *credentials = new FetchedCredentials(account, am, account);
    account->setCredentials(credentials);
    account->setDavDisplayName(QStringLiteral("fakename") + account->uuid().toString(QUuid::WithoutBraces));
    account->setCapabilities({account->url(), TestUtils::testCapabilities()});

    const auto ocs = [](const QVariant &data) {
        return QJsonDocument::fromVariant(QVariantMap{{QStringLiteral("ocs"),
                                              QVariantMap{{QStringLiteral("meta"), QVariantMap{{QStringLiteral("status"), QStringLiteral("ok")}, {QStringLiteral("statuscode"), 200}}},
                                                  {QStringLiteral("data"), data}}}})
            .toJson();
    };
    const QByteArray status = QJsonDocument(QJsonObject{{QStringLiteral("installed"), true}, {QStringLiteral("maintenance"), false},
                                                {QStringLiteral("needsDbUpgrade"), false}, {QStringLiteral("version"), QStringLiteral("10.11.0.0")},
                                                {QStringLiteral("versionstring"), QStringLiteral("10.11.0")}, {QStringLiteral("productname"), QStringLiteral("Infinite Scale")},
                                                {QStringLiteral("product"), QStringLiteral("Infinite Scale")}, {QStringLiteral("productversion"), QStringLiteral("4.0.5")}})
                                  .toJson();
    const QByteArray capabilities = ocs(QVariantMap{{QStringLiteral("capabilities"), TestUtils::testCapabilities()}});
    const QByteArray user = ocs(QVariantMap{{QStringLiteral("id"), QStringLiteral("admin")}, {QStringLiteral("display-name"), QStringLiteral("test")}});
    const QJsonArray drives{QJsonObject{{QStringLiteral("id"), spaceId}, {QStringLiteral("name"), spaceId}, {QStringLiteral("driveType"), QStringLiteral("project")},
        {QStringLiteral("root"),
            QJsonObject{{QStringLiteral("id"), spaceId}, {QStringLiteral("eTag"), QStringLiteral("\"%1\"").arg(spaceId)},
                // without the trailing slash, as FolderDefinition stores it
                {QStringLiteral("webDavUrl"), account->davUrl().adjusted(QUrl::StripTrailingSlash).toString()}}}}};
    const QByteArray drivesJson = QJsonDocument(QJsonObject{{QStringLiteral("value"), drives}}).toJson();
    credentials->setOverride([=](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
        if (hang && hang(op, request)) {
            return new FakeHangingReply(op, request, am);
        }
        if (op != QNetworkAccessManager::GetOperation) {
            return nullptr;
        }
        const QString path = request.url().path();
        if (path.endsWith(QLatin1String("status.php"))) {
            return new FakePayloadReply(op, request, status, am);
        } else if (path.endsWith(QLatin1String("cloud/capabilities"))) {
            return new FakePayloadReply(op, request, capabilities, am);
        } else if (path.endsWith(QLatin1String("cloud/user"))) {
            return new FakePayloadReply(op, request, user, am);
        } else if (path.endsWith(QLatin1String("/graph/v1.0/me/drives"))) {
            return new FakePayloadReply(op, request, drivesJson, am);
        }
        return nullptr;
    });
    return {AccountManager::instance()->addAccount(account), &TestUtils::TestUtilsPrivate::accountStateDeleter};
}

}

class TestFileProviderModeSwitch : public QObject
{
    Q_OBJECT

private:
    // plays the File Provider domain: File Provider folders start on a plain directory below it, never on the real one
    QTemporaryDir _testRoot = TestUtils::createTempDir();

    QString domainRoot(const QUuid &accountUuid) const { return QDir(_testRoot.path()).filePath(accountUuid.toString(QUuid::WithoutBraces)); }

    // A classic account, created with the given spaces like the new account wizard's "sync all" does: classic folders below
    // the sync root syncRoot, each holding a file, then all of them fully synced.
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

    // the whole classic -> File Provider switch: request, every final sync succeeds, the quiet period passes
    void switchToFileProvider(AccountState *accountState, FolderMan::VirtualFilesSwitchResult &result)
    {
        FolderMan *folderMan = TestUtils::folderMan();
        const auto folders = folderMan->foldersForAccount(accountState->account()->uuid());
        auto outcome = requestSwitchToFileProvider(accountState);
        QCOMPARE(outcome->doneCount, 0);
        QVERIFY(folderMan->isSwitchingToFileProvider(accountState->account()->uuid()));
        for (Folder *f : folders) {
            playSync(f);
        }
        QTRY_COMPARE(outcome->doneCount, 1);
        QVERIFY(!folderMan->isSwitchingToFileProvider(accountState->account()->uuid()));
        result = outcome->result;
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

    // a classic account that didn't switch: the same folders, journals and files, no flag, no stub
    static void verifyUnchangedClassicAccount(Account *account, const QHash<QString, Folder *> &folders, const QStringList &journals)
    {
        FolderMan *folderMan = TestUtils::folderMan();
        QCOMPARE(folderMan->foldersForAccount(account->uuid()).size(), folders.size());
        for (auto it = folders.cbegin(); it != folders.cend(); ++it) {
            QCOMPARE(folderMan->folder(account->uuid(), it.key()), it.value());
            QCOMPARE(readFile(it.value()->path() + QStringLiteral("hello.txt")), fileContents);
        }
        for (const auto &journal : journals) {
            QVERIFY2(QFileInfo::exists(journal), qPrintable(journal));
        }
        QVERIFY(!accountFlag(account).isValid());
        QVERIFY(!folderMan->accountUsesFileProvider(account->uuid()));
        QVERIFY(stubDirectories(account->uuid()).isEmpty());
        QVERIFY(!folderMan->isSwitchingToFileProvider(account->uuid()));
        verifyNoMixedAccount(account, Vfs::Off);
    }

    static void snapshot(Account *account, QHash<QString, Folder *> &folders, QStringList &journals)
    {
        for (Folder *f : TestUtils::folderMan()->foldersForAccount(account->uuid())) {
            folders.insert(f->spaceId(), f);
            journals.append(f->definition().absoluteJournalPath());
        }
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
        // the test accounts are never connected: they count as ready to sync, except where a test says otherwise
        TestUtils::folderMan()->setAccountReadyForSyncCheckForTesting([](AccountState *) { return true; });
        FolderMan::fileProviderSwitchQuietPeriod = 50ms;
    }

    void cleanupTestCase()
    {
        TestUtils::folderMan()->setAccountReadyForSyncCheckForTesting({});
        qunsetenv(testRootEnv);
    }

    void testNothingOfferedWithoutThePlugin()
    {
        if (preferredMode() == Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is available in this build");
        }
        FolderMan *folderMan = TestUtils::folderMan();
        auto accountState = createDummyAccount();
        Account *account = accountState->account();

        QCOMPARE(folderMan->virtualFilesSwitch(account->uuid()), FolderMan::VirtualFilesSwitch::None);
        const auto outcome = requestSwitchToFileProvider(accountState.get());
        QTRY_COMPARE(outcome->doneCount, 1);
        QVERIFY(!outcome->result.error.isEmpty());
        QVERIFY(!folderMan->isSwitchingToFileProvider(account->uuid()));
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

        // a File Provider account always has the way back offered, also when this build can't load the File Provider
        auto fileProvider = createDummyAccount();
        folderMan->setAccountUsesFileProvider(fileProvider.get(), true);
        QCOMPARE(folderMan->virtualFilesSwitch(fileProvider->account()->uuid()), FolderMan::VirtualFilesSwitch::ToClassic);
        // and it can't switch "again"
        const auto outcome = requestSwitchToFileProvider(fileProvider.get());
        QTRY_COMPARE(outcome->doneCount, 1);
        QVERIFY(!outcome->result.error.isEmpty());
        QVERIFY(!folderMan->switchAccountToClassic(classic.get()).error.isEmpty());
        QVERIFY(!accountFlag(classic->account()).isValid());
        QCOMPARE(accountFlag(fileProvider->account()).toString(), QStringLiteral("macfileprovider"));
    }

    void testWayBackRefusedWhileFoldersCantBeRemoved()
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

        // a File Provider definition the launch can't load: without the plugin, or (in both builds) without a journal path
        FolderDefinition kept(spaceUrl(account, QStringLiteral("space-kept")), QStringLiteral("space-kept"), QStringLiteral("Kept"));
        kept.setVirtualFilesMode(Vfs::MacFileProvider);
        kept.setLocalPath(expectedStubPath(account->uuid(), kept.id()));
        saveDefinition(account, kept);
        QVERIFY(folderMan->setupFoldersFromConfig().has_value());
        QVERIFY(!folderMan->folder(account->uuid(), QStringLiteral("space-kept")));
        QVERIFY(folderMan->accountUsesFileProvider(account->uuid()));
        // offered, and says why it can't be done
        QCOMPARE(folderMan->virtualFilesSwitch(account->uuid()), FolderMan::VirtualFilesSwitch::ToClassic);
        const QString blocker = folderMan->switchToClassicBlocker(account->uuid());
        QVERIFY(!blocker.isEmpty());

        QVERIFY(serveSpaces(account, {QStringLiteral("space-kept")}));
        Q_EMIT account->credentialsFetched();
        QTRY_VERIFY(account->spacesManager()->isReady());
        const QString stub = kept.localPath();
        const bool stubExisted = QFileInfo(stub).isDir();

        const auto result = folderMan->switchAccountToClassic(accountState.get());
        QCOMPARE(result.error, blocker);

        // nothing changed: the definition, the flag, the stub; no folder was added
        const auto definitions = savedDefinitions(account);
        QCOMPARE(definitions.size(), 1);
        QCOMPARE(definitions.first().id(), kept.id());
        QCOMPARE(definitions.first().virtualFilesMode(), Vfs::MacFileProvider);
        QCOMPARE(accountFlag(account).toString(), QStringLiteral("macfileprovider"));
        QVERIFY(folderMan->accountUsesFileProvider(account->uuid()));
        QVERIFY(folderMan->foldersForAccount(account->uuid()).isEmpty());
        QCOMPARE(QFileInfo(stub).isDir(), stubExisted);
        QVERIFY(QDir(root.path()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).isEmpty());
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
        auto outcome = requestSwitchToFileProvider(accountState.get());
        Folder *a = folderMan->folder(account->uuid(), QStringLiteral("space-a"));
        // a sync that was running before the request doesn't count as the final one
        Q_EMIT a->syncFinished(SyncResult(SyncResult::Error));
        for (Folder *f : folderMan->foldersForAccount(account->uuid())) {
            playSync(f);
        }
        // nothing happens before the quiet period has passed
        QCOMPARE(outcome->doneCount, 0);
        QCOMPARE(folderMan->folder(account->uuid(), QStringLiteral("space-a")), a);
        QTRY_COMPARE(outcome->doneCount, 1);
        const auto result = outcome->result;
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

    void testRefusedWhenOfflineWithAnEdit()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        FolderMan *folderMan = TestUtils::folderMan();
        auto root = TestUtils::createTempDir();
        QVERIFY(root.isValid());
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeClassicAccount(accountState, root.path(), {QStringLiteral("space-a")});
        if (QTest::currentTestFailed()) {
            return;
        }
        Account *account = accountState->account();
        QHash<QString, Folder *> folders;
        QStringList journals;
        snapshot(account, folders, journals);

        // the last sync succeeded, then the user edited a file while the account is offline (the real readiness check:
        // the test accounts are never connected)
        Folder *a = folders.value(QStringLiteral("space-a"));
        QCOMPARE(a->syncResult().status(), SyncResult::Success);
        QVERIFY(writeFile(a->path() + QStringLiteral("edited.txt"), fileContents));
        folderMan->setAccountReadyForSyncCheckForTesting({});
        auto restore = qScopeGuard([folderMan] { folderMan->setAccountReadyForSyncCheckForTesting([](AccountState *) { return true; }); });
        QVERIFY(!accountState->readyForSync());

        const QString blocker = folderMan->switchToFileProviderBlocker(account->uuid());
        QVERIFY(!blocker.isEmpty());
        const auto outcome = requestSwitchToFileProvider(accountState.get());
        QTRY_COMPARE(outcome->doneCount, 1);
        QCOMPARE(outcome->result.error, blocker);
        verifyUnchangedClassicAccount(account, folders, journals);
        QCOMPARE(readFile(a->path() + QStringLiteral("edited.txt")), fileContents);
    }

    void testRefusedForAFolderThatCantSync_data()
    {
        QTest::addColumn<bool>("paused");

        QTest::newRow("paused") << true;
        QTest::newRow("unavailable") << false;
    }

    void testRefusedForAFolderThatCantSync()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        QFETCH(bool, paused);
        FolderMan *folderMan = TestUtils::folderMan();
        auto root = TestUtils::createTempDir();
        QVERIFY(root.isValid());
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeClassicAccount(accountState, root.path(), {QStringLiteral("space-a"), QStringLiteral("space-b")});
        if (QTest::currentTestFailed()) {
            return;
        }
        Account *account = accountState->account();
        QHash<QString, Folder *> folders;
        QStringList journals;
        snapshot(account, folders, journals);
        Folder *b = folders.value(QStringLiteral("space-b"));
        if (paused) {
            b->setSyncPaused(true);
        } else {
            // its space went away
            QVERIFY(serveSpaces(account, {QStringLiteral("space-a")}));
            Q_EMIT account->credentialsFetched();
            QTRY_VERIFY(!b->isAvailable());
        }

        // still offered, but refused, naming the folder
        QCOMPARE(folderMan->virtualFilesSwitch(account->uuid()), FolderMan::VirtualFilesSwitch::ToFileProvider);
        const QString blocker = folderMan->switchToFileProviderBlocker(account->uuid());
        QVERIFY2(blocker.contains(b->displayName()), qPrintable(blocker));
        const auto outcome = requestSwitchToFileProvider(accountState.get());
        QTRY_COMPARE(outcome->doneCount, 1);
        QCOMPARE(outcome->result.error, blocker);
        verifyUnchangedClassicAccount(account, folders, journals);
    }

    void testStoppedUnlessTheFinalSyncSucceeds_data()
    {
        QTest::addColumn<SyncResult::Status>("status");

        QTest::newRow("error") << SyncResult::Error;
        // Problem: see testLocalOnlyFilesAreReported, it depends on the items
        QTest::newRow("paused") << SyncResult::Paused;
        QTest::newRow("offline") << SyncResult::Offline;
        QTest::newRow("setup error") << SyncResult::SetupError;
    }

    void testStoppedUnlessTheFinalSyncSucceeds()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        QFETCH(SyncResult::Status, status);
        auto root = TestUtils::createTempDir();
        QVERIFY(root.isValid());
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeClassicAccount(accountState, root.path(), {QStringLiteral("space-a"), QStringLiteral("space-b")});
        if (QTest::currentTestFailed()) {
            return;
        }
        Account *account = accountState->account();
        QHash<QString, Folder *> folders;
        QStringList journals;
        snapshot(account, folders, journals);

        auto outcome = requestSwitchToFileProvider(accountState.get());
        playSync(folders.value(QStringLiteral("space-a")));
        playSync(folders.value(QStringLiteral("space-b")), status);
        // not from within the sync signal (the GUI opens a modal dialog there, which would stall the scheduler): from the event loop
        QCOMPARE(outcome->doneCount, 0);
        QVERIFY(!TestUtils::folderMan()->isSwitchingToFileProvider(account->uuid()));
        QTRY_COMPARE(outcome->doneCount, 1);
        QVERIFY(!outcome->result.error.isEmpty());
        QVERIFY2(outcome->result.error.contains(folders.value(QStringLiteral("space-b"))->displayName()), qPrintable(outcome->result.error));
        verifyUnchangedClassicAccount(account, folders, journals);
        // and nothing happens later either
        QTest::qWait(4 * FolderMan::fileProviderSwitchQuietPeriod.count());
        QTRY_COMPARE(outcome->doneCount, 1);
        verifyUnchangedClassicAccount(account, folders, journals);
    }

    void testStoppedWhenAFileChangesAfterTheFinalSync()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        auto root = TestUtils::createTempDir();
        QVERIFY(root.isValid());
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeClassicAccount(accountState, root.path(), {QStringLiteral("space-a"), QStringLiteral("space-b")});
        if (QTest::currentTestFailed()) {
            return;
        }
        Account *account = accountState->account();
        QHash<QString, Folder *> folders;
        QStringList journals;
        snapshot(account, folders, journals);
        Folder *a = folders.value(QStringLiteral("space-a"));

        auto outcome = requestSwitchToFileProvider(accountState.get());
        for (Folder *f : std::as_const(folders)) {
            playSync(f);
        }
        // within the quiet period the user saves a new file, which the folder watcher reports (it ignores this process's own
        // writes, so the test plays its report)
        const QString edited = a->path() + QStringLiteral("edited.txt");
        QVERIFY(writeFile(edited, fileContents));
        a->slotWatchedPathsChanged({edited}, Folder::ChangeReason::Other);
        QTRY_COMPARE(outcome->doneCount, 1);
        QVERIFY2(outcome->result.error.contains(a->displayName()), qPrintable(outcome->result.error));
        verifyUnchangedClassicAccount(account, folders, journals);
        QCOMPARE(readFile(edited), fileContents);
    }

    void testStoppedForAChangeTheWatcherStillBatches()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        auto root = TestUtils::createTempDir();
        QVERIFY(root.isValid());
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeClassicAccount(accountState, root.path(), {QStringLiteral("space-a"), QStringLiteral("space-b")});
        if (QTest::currentTestFailed()) {
            return;
        }
        Account *account = accountState->account();
        QHash<QString, Folder *> folders;
        QStringList journals;
        snapshot(account, folders, journals);
        Folder *a = folders.value(QStringLiteral("space-a"));

        auto outcome = requestSwitchToFileProvider(accountState.get());
        for (Folder *f : std::as_const(folders)) {
            playSync(f);
        }
        // a file saved after the final sync: the real watcher batches its change for 10 s, longer than the quiet period
        const QString name = a->displayName();
        const QString edited = a->path() + QStringLiteral("edited.txt");
        QVERIFY(writeFile(edited, fileContents));
        QVERIFY(detectChange(a, edited));
        QTRY_COMPARE(outcome->doneCount, 1);
        QVERIFY2(outcome->result.error.contains(name), qPrintable(outcome->result.error));
        verifyUnchangedClassicAccount(account, folders, journals);
        QCOMPARE(readFile(edited), fileContents);
    }

    void testRerunsArePartOfTheFinalSync()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        auto root = TestUtils::createTempDir();
        QVERIFY(root.isValid());
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeClassicAccount(accountState, root.path(), {QStringLiteral("space-a"), QStringLiteral("space-b")});
        if (QTest::currentTestFailed()) {
            return;
        }
        Account *account = accountState->account();
        QHash<QString, Folder *> folders;
        QStringList journals;
        snapshot(account, folders, journals);
        Folder *a = folders.value(QStringLiteral("space-a"));
        Folder *b = folders.value(QStringLiteral("space-b"));

        // a's sync runs again right after its final one (it was queued again when the final one started): waited for, and its
        // failure stops the switch
        auto outcome = requestSwitchToFileProvider(accountState.get());
        playSync(a);
        playSync(b);
        playSync(a, SyncResult::Error);
        QTRY_COMPARE(outcome->doneCount, 1);
        QVERIFY2(outcome->result.error.contains(a->displayName()), qPrintable(outcome->result.error));
        verifyUnchangedClassicAccount(account, folders, journals);

        // more than maxFinalSyncRuns syncs: it keeps changing
        outcome = requestSwitchToFileProvider(accountState.get());
        for (int i = 0; i < FolderMan::maxFinalSyncRuns; ++i) {
            playSync(a);
        }
        Q_EMIT a->syncStarted();
        QTRY_COMPARE(outcome->doneCount, 1);
        QVERIFY2(outcome->result.error.contains(a->displayName()), qPrintable(outcome->result.error));
        verifyUnchangedClassicAccount(account, folders, journals);

        // a re-run that succeeds: the switch is done
        outcome = requestSwitchToFileProvider(accountState.get());
        playSync(a);
        playSync(b);
        Q_EMIT a->syncStarted();
        QTest::qWait(4 * FolderMan::fileProviderSwitchQuietPeriod.count());
        QCOMPARE(outcome->doneCount, 0);
        a->setSyncState(SyncResult::Success);
        Q_EMIT a->syncFinished(a->syncResult());
        QTRY_COMPARE(outcome->doneCount, 1);
        QVERIFY2(outcome->result.error.isEmpty(), qPrintable(outcome->result.error));
        verifyNoMixedAccount(account, Vfs::MacFileProvider);
    }

    void testLocalOnlyFilesAreReported()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        auto root = TestUtils::createTempDir();
        QVERIFY(root.isValid());
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeClassicAccount(accountState, root.path(), {QStringLiteral("space-a")});
        if (QTest::currentTestFailed()) {
            return;
        }
        Account *account = accountState->account();
        QHash<QString, Folder *> folders;
        QStringList journals;
        snapshot(account, folders, journals);
        Folder *a = folders.value(QStringLiteral("space-a"));
        const QString folderPath = a->path();

        // an item error stops the switch
        auto outcome = requestSwitchToFileProvider(accountState.get());
        playSync(a, SyncResult::Problem, {completedItem(QStringLiteral("blocked.txt"), SyncFileItem::BlacklistedError)});
        QTRY_COMPARE(outcome->doneCount, 1);
        QVERIFY(!outcome->result.error.isEmpty());
        verifyUnchangedClassicAccount(account, folders, journals);

        // ignored files and conflict copies don't, and are reported: the first maxListedLocalOnlyFiles of them, and their number
        QList<SyncFileItemPtr> items{completedItem(QStringLiteral("a (conflicted copy 2026-01-01 000000).txt"), SyncFileItem::Conflict)};
        for (int i = 0; i < FolderMan::maxListedLocalOnlyFiles + 5; ++i) {
            items.append(completedItem(QStringLiteral("ignored-%1.tmp").arg(i, 2, 10, QLatin1Char('0')), SyncFileItem::FileIgnored));
        }
        outcome = requestSwitchToFileProvider(accountState.get());
        playSync(a, SyncResult::Problem, items);
        QTRY_COMPARE(outcome->doneCount, 1);
        QVERIFY2(outcome->result.error.isEmpty(), qPrintable(outcome->result.error));
        QCOMPARE(outcome->result.localOnlyFileCount, items.size());
        QCOMPARE(outcome->result.localOnlyFiles.size(), FolderMan::maxListedLocalOnlyFiles);
        QCOMPARE(outcome->result.localOnlyFiles.first(), QDir::toNativeSeparators(folderPath + items.first()->destination()));
        verifyNoMixedAccount(account, Vfs::MacFileProvider);
    }

    void testStalledFinalSyncStops()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        auto root = TestUtils::createTempDir();
        QVERIFY(root.isValid());
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeClassicAccount(accountState, root.path(), {QStringLiteral("space-a"), QStringLiteral("space-b")});
        if (QTest::currentTestFailed()) {
            return;
        }
        Account *account = accountState->account();
        QHash<QString, Folder *> folders;
        QStringList journals;
        snapshot(account, folders, journals);

        // the scheduler dropped b (these accounts can't sync for real): no final sync of it ever starts
        FolderMan::fileProviderSwitchStallTimeout = 300ms;
        auto restore = qScopeGuard([] { FolderMan::fileProviderSwitchStallTimeout = 10min; });
        auto outcome = requestSwitchToFileProvider(accountState.get());
        playSync(folders.value(QStringLiteral("space-a")));
        QTRY_COMPARE(outcome->doneCount, 1);
        QVERIFY(!outcome->result.error.isEmpty());
        verifyUnchangedClassicAccount(account, folders, journals);
    }

    void testRealFinalSyncIncludesItsRerun()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        FolderMan *folderMan = TestUtils::folderMan();
        // the real readiness check: this account connects for real, and the scheduler runs Folder::startSync
        folderMan->setAccountReadyForSyncCheckForTesting({});
        auto restoreCheck = qScopeGuard([folderMan] { folderMan->setAccountReadyForSyncCheckForTesting([](AccountState *) { return true; }); });
        auto root = TestUtils::createTempDir();
        QVERIFY(root.isValid());
        const QString spaceId = QStringLiteral("space-real");
        auto accountState = connectedAccount(spaceId);
        Account *account = accountState->account();
        account->setDefaultSyncRoot(root.path());
        Q_EMIT account->credentialsFetched();
        QTRY_VERIFY_WITH_TIMEOUT(accountState->readyForSync(), 10s);
        QTRY_VERIFY(account->spacesManager()->isReady());

        folderMan->setUpInitialSyncFolders(accountState.get(), false);
        QTRY_VERIFY(folderMan->folder(account->uuid(), spaceId));
        Folder *folder = folderMan->folder(account->uuid(), spaceId);
        QTRY_VERIFY(folder->isReady());
        QVERIFY(folder->canSync());
        const QString classicPath = folder->cleanPath();
        auto *am = dynamic_cast<FakeAM *>(account->accessManager());
        QVERIFY(am);

        // a file whose change the watcher still batches when the final sync starts: Folder::startSync takes it and queues the
        // folder again, so a second sync follows right after the first
        QVERIFY(writeFile(folder->path() + QStringLiteral("pending.txt"), fileContents));
        QVERIFY(detectChange(folder, folder->path() + QStringLiteral("pending.txt")));
        // a conflict copy, which is never uploaded
        const QString conflictCopy = QStringLiteral("notes (conflicted copy 2026-01-01 000000).txt");
        QVERIFY(writeFile(folder->path() + conflictCopy, fileContents));
        QSignalSpy started(folder, &Folder::syncStarted);

        auto outcome = requestSwitchToFileProvider(accountState.get());
        QTRY_COMPARE_WITH_TIMEOUT(outcome->doneCount, 1, 20s);
        QVERIFY2(outcome->result.error.isEmpty(), qPrintable(outcome->result.error));
        // at least the final sync and the one right after it
        QVERIFY2(started.count() >= 2, qPrintable(QString::number(started.count())));
        // the final sync uploaded the file, not the conflict copy, which is reported
        QVERIFY(am->currentRemoteState().find(QStringLiteral("pending.txt")));
        QVERIFY(!am->currentRemoteState().find(conflictCopy));
        QCOMPARE(outcome->result.localOnlyFileCount, 1);
        QCOMPARE(outcome->result.localOnlyFiles, QStringList{QDir::toNativeSeparators(classicPath + QLatin1Char('/') + conflictCopy)});
        Folder *fileProviderFolder = folderMan->folder(account->uuid(), spaceId);
        QVERIFY(fileProviderFolder);
        QCOMPARE(fileProviderFolder->definition().virtualFilesMode(), Vfs::MacFileProvider);
        QTRY_VERIFY(fileProviderFolder->isReady());
        QCOMPARE(readFile(classicPath + QStringLiteral("/pending.txt")), fileContents);
    }

    void testRealSwitchWaitsForASyncQueuedBehindOthers()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        FolderMan *folderMan = TestUtils::folderMan();
        folderMan->setAccountReadyForSyncCheckForTesting({});
        auto restoreCheck = qScopeGuard([folderMan] { folderMan->setAccountReadyForSyncCheckForTesting([](AccountState *) { return true; }); });

        // the account that switches, and another one whose syncs can be made to hang
        auto hangOther = std::make_shared<bool>(false);
        auto accountState = connectedAccount(QStringLiteral("space-a"));
        auto otherState = connectedAccount(QStringLiteral("space-b"), [hangOther](QNetworkAccessManager::Operation op, const QNetworkRequest &request) {
            return *hangOther && op == QNetworkAccessManager::CustomOperation
                && request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == QByteArrayLiteral("PROPFIND");
        });
        auto root = TestUtils::createTempDir();
        auto otherRoot = TestUtils::createTempDir();
        QVERIFY(root.isValid() && otherRoot.isValid());
        Folder *folder = nullptr;
        Folder *other = nullptr;
        for (auto [state, syncRoot, spaceId, out] : {std::tuple{accountState.get(), root.path(), QStringLiteral("space-a"), &folder},
                 std::tuple{otherState.get(), otherRoot.path(), QStringLiteral("space-b"), &other}}) {
            Account *account = state->account();
            account->setDefaultSyncRoot(syncRoot);
            Q_EMIT account->credentialsFetched();
            QTRY_VERIFY_WITH_TIMEOUT(state->readyForSync(), 10s);
            QTRY_VERIFY(account->spacesManager()->isReady());
            folderMan->setUpInitialSyncFolders(state, false);
            QTRY_VERIFY(folderMan->folder(account->uuid(), spaceId));
            *out = folderMan->folder(account->uuid(), spaceId);
            QTRY_VERIFY((*out)->isReady());
        }
        // their first syncs (a ready folder of a connected account queues itself) are over
        for (Folder *f : {folder, other}) {
            QTRY_VERIFY_WITH_TIMEOUT(!f->isSyncRunning() && f->syncResult().status() == SyncResult::Success, 20s);
        }
        Account *account = accountState->account();
        auto *am = dynamic_cast<FakeAM *>(account->accessManager());
        QVERIFY(am);

        // Once the folder's final sync has looked at its files: the other account's long sync is queued ahead of everything,
        // and the user saves a file, which the watcher reports while the final sync is still running (the folder is queued
        // again, behind the other sync).
        *hangOther = true;
        const QString edit = folder->path() + QStringLiteral("edit.txt");
        bool injected = false;
        QObject::connect(folder->syncEngine(), &SyncEngine::finished, folder, [&] {
            if (injected) {
                return;
            }
            injected = true;
            // ("sync now": high priority)
            folderMan->forceFolderSync(other);
            QVERIFY(writeFile(edit, fileContents));
            folder->slotWatchedPathsChanged({edit}, Folder::ChangeReason::Other);
        });
        QSignalSpy otherStarted(other, &Folder::syncStarted);

        auto outcome = requestSwitchToFileProvider(accountState.get());
        QTRY_VERIFY_WITH_TIMEOUT(injected && !otherStarted.isEmpty(), 20s);
        // the other sync hangs, the folder's sync for the edit waits behind it: no switch, whatever the quiet period
        QTest::qWait(1000 + 4 * FolderMan::fileProviderSwitchQuietPeriod.count());
        QCOMPARE(outcome->doneCount, 0);
        QVERIFY(folderMan->isSwitchingToFileProvider(account->uuid()));
        QCOMPARE(folderMan->folder(account->uuid(), QStringLiteral("space-a")), folder);
        QVERIFY(!am->currentRemoteState().find(QStringLiteral("edit.txt")));

        // the other sync ends: the folder's runs, uploads the edit, and only then is the account switched
        *hangOther = false;
        other->slotTerminateSync(QStringLiteral("test"));
        QTRY_COMPARE_WITH_TIMEOUT(outcome->doneCount, 1, 30s);
        QVERIFY2(outcome->result.error.isEmpty(), qPrintable(outcome->result.error));
        QVERIFY(am->currentRemoteState().find(QStringLiteral("edit.txt")));
        Folder *fileProviderFolder = folderMan->folder(account->uuid(), QStringLiteral("space-a"));
        QVERIFY(fileProviderFolder);
        QCOMPARE(fileProviderFolder->definition().virtualFilesMode(), Vfs::MacFileProvider);
        QTRY_VERIFY(fileProviderFolder->isReady());
        // the other account is untouched
        QCOMPARE(folderMan->folder(otherState->account()->uuid(), QStringLiteral("space-b")), other);
        QCOMPARE(other->definition().virtualFilesMode(), Vfs::Off);
    }

    void testRealFinalSyncStopsForAChangeTheWatcherStillBatches()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        FolderMan *folderMan = TestUtils::folderMan();
        folderMan->setAccountReadyForSyncCheckForTesting({});
        auto restoreCheck = qScopeGuard([folderMan] { folderMan->setAccountReadyForSyncCheckForTesting([](AccountState *) { return true; }); });
        FolderMan::fileProviderSwitchQuietPeriod = 3s;
        auto restoreQuiet = qScopeGuard([] { FolderMan::fileProviderSwitchQuietPeriod = 50ms; });
        auto root = TestUtils::createTempDir();
        QVERIFY(root.isValid());
        const QString spaceId = QStringLiteral("space-real");
        auto accountState = connectedAccount(spaceId);
        Account *account = accountState->account();
        account->setDefaultSyncRoot(root.path());
        Q_EMIT account->credentialsFetched();
        QTRY_VERIFY_WITH_TIMEOUT(accountState->readyForSync(), 10s);
        QTRY_VERIFY(account->spacesManager()->isReady());

        folderMan->setUpInitialSyncFolders(accountState.get(), false);
        QTRY_VERIFY(folderMan->folder(account->uuid(), spaceId));
        Folder *folder = folderMan->folder(account->uuid(), spaceId);
        QTRY_VERIFY(folder->isReady());
        QVERIFY(QFileInfo::exists(folder->definition().absoluteJournalPath()));

        QSignalSpy finished(folder, &Folder::syncFinished);
        auto outcome = requestSwitchToFileProvider(accountState.get());
        // the final sync (and whatever follows right after it) is done: the switch waits in its quiet period
        QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty() && !folder->isSyncRunning() && folder->syncResult().status() == SyncResult::Success, 20s);
        const auto finishedSyncs = finished.count();
        QTest::qWait(500);
        QCOMPARE(finished.count(), finishedSyncs);
        QCOMPARE(outcome->doneCount, 0);
        // saved right after the final sync: the real watcher holds the change for 10 s, well past the quiet period
        const QString name = folder->displayName();
        const QString late = folder->path() + QStringLiteral("late.txt");
        QVERIFY(writeFile(late, fileContents));
        QVERIFY(detectChange(folder, late));
        QTRY_COMPARE_WITH_TIMEOUT(outcome->doneCount, 1, 8s);
        QVERIFY2(outcome->result.error.contains(name), qPrintable(outcome->result.error));
        // still the classic folder, its journal and the file
        QCOMPARE(folderMan->folder(account->uuid(), spaceId), folder);
        QCOMPARE(folder->definition().virtualFilesMode(), Vfs::Off);
        QVERIFY(QFileInfo::exists(folder->definition().absoluteJournalPath()));
        QVERIFY(!folderMan->accountUsesFileProvider(account->uuid()));
        QCOMPARE(readFile(late), fileContents);
    }

    void testCancelledAndFoldersChangingStopTheSwitch()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        FolderMan *folderMan = TestUtils::folderMan();
        auto root = TestUtils::createTempDir();
        QVERIFY(root.isValid());
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeClassicAccount(accountState, root.path(), {QStringLiteral("space-a"), QStringLiteral("space-b")});
        if (QTest::currentTestFailed()) {
            return;
        }
        Account *account = accountState->account();
        QHash<QString, Folder *> folders;
        QStringList journals;
        snapshot(account, folders, journals);

        // cancelled by the user
        auto outcome = requestSwitchToFileProvider(accountState.get());
        playSync(folders.value(QStringLiteral("space-a")));
        folderMan->cancelSwitchToFileProvider(account->uuid());
        QTRY_COMPARE(outcome->doneCount, 1);
        QVERIFY(!outcome->result.error.isEmpty());
        verifyUnchangedClassicAccount(account, folders, journals);
        // a second request while one is pending is refused
        outcome = requestSwitchToFileProvider(accountState.get());
        const auto second = requestSwitchToFileProvider(accountState.get());
        QTRY_COMPARE(second->doneCount, 1);
        QVERIFY(!second->result.error.isEmpty());
        QCOMPARE(outcome->doneCount, 0);

        // a folder paused during the final syncs
        folders.value(QStringLiteral("space-b"))->setSyncPaused(true);
        QTRY_COMPARE(outcome->doneCount, 1);
        QVERIFY(!outcome->result.error.isEmpty());
        folders.value(QStringLiteral("space-b"))->setSyncPaused(false);
        folders.value(QStringLiteral("space-b"))->setSyncState(SyncResult::Success);

        // a folder removed during the final syncs
        outcome = requestSwitchToFileProvider(accountState.get());
        for (Folder *f : std::as_const(folders)) {
            playSync(f);
        }
        Folder *b = folders.take(QStringLiteral("space-b"));
        journals.removeOne(b->definition().absoluteJournalPath());
        folderMan->removeFolderFromGui(b);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QTRY_COMPARE(outcome->doneCount, 1);
        QVERIFY(!outcome->result.error.isEmpty());
        QTest::qWait(4 * FolderMan::fileProviderSwitchQuietPeriod.count());
        QTRY_COMPARE(outcome->doneCount, 1);
        verifyUnchangedClassicAccount(account, folders, journals);
    }

    void testFileProviderToClassic()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        FolderMan *folderMan = TestUtils::folderMan();
        auto root = TestUtils::createTempDir();
        QVERIFY(root.isValid());
        const QStringList spaceIds{QStringLiteral("space-a"), QStringLiteral("space-b"), QStringLiteral("space-c")};
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeFileProviderAccount(accountState, root.path(), spaceIds);
        if (QTest::currentTestFailed()) {
            return;
        }
        Account *account = accountState->account();
        QCOMPARE(folderMan->virtualFilesSwitch(account->uuid()), FolderMan::VirtualFilesSwitch::ToClassic);
        QVERIFY(folderMan->switchToClassicBlocker(account->uuid()).isEmpty());

        // the user doesn't sync space-c
        folderMan->removeFolderFromGui(folderMan->folder(account->uuid(), QStringLiteral("space-c")));
        const QStringList syncedIds{QStringLiteral("space-a"), QStringLiteral("space-b")};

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

        // every space that had a File Provider folder has a classic folder below the sync root, the other stays unsynced
        for (const auto &spaceId : syncedIds) {
            Folder *folder = folderMan->folder(account->uuid(), spaceId);
            QVERIFY(folder);
            QCOMPARE(folder->definition().virtualFilesMode(), Vfs::Off);
            QVERIFY(folder->vfs().usesSyncEngine());
            QVERIFY2(folder->path().startsWith(canonical(root.path()) + QLatin1Char('/')), qPrintable(folder->path()));
            QVERIFY(QFileInfo(folder->path()).isDir());
        }
        QVERIFY(!folderMan->folder(account->uuid(), QStringLiteral("space-c")));
        QVERIFY(!QFileInfo::exists(root.path() + QStringLiteral("/space-c")));
        QCOMPARE(folderMan->foldersForAccount(account->uuid()).size(), syncedIds.size());
        QVERIFY(!accountFlag(account).isValid());
        QVERIFY(!folderMan->accountUsesFileProvider(account->uuid()));
        QCOMPARE(folderMan->virtualFilesSwitch(account->uuid()), FolderMan::VirtualFilesSwitch::ToFileProvider);
        verifyNoMixedAccount(account, Vfs::Off);
        QCOMPARE(savedDefinitions(account).size(), syncedIds.size());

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
        QCOMPARE(unsynced.last().at(1).toInt(), 1);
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

        FolderMan::VirtualFilesSwitchResult result;
        switchToFileProvider(accountState.get(), result);
        if (QTest::currentTestFailed()) {
            return;
        }
        QVERIFY2(result.error.isEmpty(), qPrintable(result.error));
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

        // the space breaks after the final syncs, while the switch waits (a folder whose space has another url than its own
        // must not sync: Folder asserts that)
        FolderMan::fileProviderSwitchQuietPeriod = 2s;
        auto restore = qScopeGuard([] { FolderMan::fileProviderSwitchQuietPeriod = 50ms; });
        QSignalSpy unsynced(folderMan, &FolderMan::unsyncedSpaceCountChanged);
        auto outcome = requestSwitchToFileProvider(accountState.get());
        for (Folder *f : folderMan->foldersForAccount(account->uuid())) {
            playSync(f);
        }
        breakSpace(account, spaceIds, QStringLiteral("space-broken"));
        if (QTest::currentTestFailed()) {
            return;
        }
        QCOMPARE(outcome->doneCount, 0);
        QTRY_COMPARE_WITH_TIMEOUT(outcome->doneCount, 1, 10s);
        const auto result = outcome->result;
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
        QSignalSpy changed(folderMan, &FolderMan::backendDisabledByUserChanged);

        // checked right after each emission: the backend may report its own state once events are processed
        Q_EMIT folder->vfs().backendStateChanged(Vfs::BackendState::DisabledByUser);
        QVERIFY(folderMan->isBackendDisabledByUser(folder));
        QCOMPARE(changed.count(), 1);
        QCOMPARE(changed.last().at(0).value<Folder *>(), folder);
        // the same state again is no change
        Q_EMIT folder->vfs().backendStateChanged(Vfs::BackendState::DisabledByUser);
        QCOMPARE(changed.count(), 1);
        Q_EMIT folder->vfs().backendStateChanged(Vfs::BackendState::Idle);
        QVERIFY(!folderMan->isBackendDisabledByUser(folder));
        QCOMPARE(changed.count(), 2);
        Q_EMIT folder->vfs().backendStateChanged(Vfs::BackendState::Busy);
        QCOMPARE(changed.count(), 2);
        Q_EMIT folder->vfs().backendStateChanged(Vfs::BackendState::DisabledByUser);
        QVERIFY(folderMan->isBackendDisabledByUser(folder));
        QCOMPARE(changed.count(), 3);

        // a removed folder isn't tracked any more, which is a change, too
        folderMan->removeFolderFromGui(folder);
        QVERIFY(!folderMan->isBackendDisabledByUser(folder));
        QCOMPARE(changed.count(), 4);

        // a classic folder never is
        auto classicAccount = createDummyAccount();
        auto dir = TestUtils::createTempDir();
        QVERIFY(dir.isValid());
        Folder *classic = folderMan->addFolder(classicAccount.get(), TestUtils::createDummyFolderDefinition(classicAccount->account(), dir.path()));
        QVERIFY(classic);
        QTRY_VERIFY(classic->isReady());
        Q_EMIT classic->vfs().backendStateChanged(Vfs::BackendState::DisabledByUser);
        QVERIFY(!folderMan->isBackendDisabledByUser(classic));
        QCOMPARE(changed.count(), 4);
        folderMan->removeFolderFromGui(classic);
    }
};

QTEST_GUILESS_MAIN(TestFileProviderModeSwitch)
#include "testfileprovidermodeswitch.moc"
