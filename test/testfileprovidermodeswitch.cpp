// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include <QDirIterator>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRandomGenerator>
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

// ---------------------------------------------------------------------------------------------------------------------------------
// The randomised scenarios of testRandomisedClassicToFileProvider()
// ---------------------------------------------------------------------------------------------------------------------------------

// a request that gets no answer, until the test says that it timed out
class SilentReply : public FakeHangingReply
{
public:
    using FakeHangingReply::FakeHangingReply;
    using QNetworkReply::setError;
};

// The sync result of a folder that downloads, finds a new conflict or fails an item pops up a message of the application, which
// these tests don't have: the folders that are added don't count the items of their syncs (before their first sync). The switch
// doesn't use the folder's result for them, but what the engine reports.
QMetaObject::Connection suppressSyncResultPopups(FolderMan *folderMan)
{
    return QObject::connect(folderMan, &FolderMan::folderListChanged, folderMan, [](const QUuid &, const QList<Folder *> &folders) {
        for (Folder *folder : folders) {
            QObject::disconnect(folder->syncEngine(), QMetaMethod::fromSignal(&SyncEngine::itemCompleted), folder, QMetaMethod());
        }
    });
}

// What the fake server of one account is told to do: its dav requests can hang, fail or all be lost
struct ServerFaults
{
    bool propfindHangs = false;
    bool connectionLost = false;
    // paths (below the dav root) whose upload the server rejects
    QSet<QString> rejectedUploads;
    // 412 and 502 fail the item softly, 423 says the file is locked: all of them end the sync with an item that was not uploaded
    int rejectionCode = 412;
    // the requests that never get an answer, until they time out
    QList<QPointer<SilentReply>> hung;
};

// An account that really connects, with the given spaces. The space with the id X is the folder X below the account's dav url, so
// every space of the account has its own part of the one fake server, which the faults apply to.
AccountStateRaii connectedAccountWithSpaces(const QStringList &spaceIds, const std::shared_ptr<ServerFaults> &faults)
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
    QJsonArray drives;
    for (const auto &spaceId : spaceIds) {
        drives.append(QJsonObject{{QStringLiteral("id"), spaceId}, {QStringLiteral("name"), spaceId}, {QStringLiteral("driveType"), QStringLiteral("project")},
            {QStringLiteral("root"),
                QJsonObject{{QStringLiteral("id"), spaceId}, {QStringLiteral("eTag"), QStringLiteral("\"%1\"").arg(spaceId)},
                    {QStringLiteral("webDavUrl"), QString(account->davUrl().adjusted(QUrl::StripTrailingSlash).toString() + QLatin1Char('/') + spaceId)}}}});
    }
    const QByteArray drivesJson = QJsonDocument(QJsonObject{{QStringLiteral("value"), drives}}).toJson();
    credentials->setOverride([=](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
        const QString path = request.url().path();
        const QByteArray verb = request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray();
        if (path.contains(QLatin1String("/remote.php/"))) {
            if (!faults->connectionLost && !faults->propfindHangs && verb == QByteArrayLiteral("PROPFIND") && path.endsWith(QLatin1Char('/')) && !getFilePathFromUrl(request.url()).isEmpty()) {
                // the root of a space: the fake server answers for the root of its tree only, with the href the client doesn't expect
                // here (without the trailing slash)
                auto *reply = new FakePropfindReply(am->currentRemoteState(), op, request, am);
                const QByteArray href = path.chopped(1).toUtf8();
                reply->payload.replace(QByteArray(QByteArrayLiteral("href>") + href + QByteArrayLiteral("</")), QByteArray(QByteArrayLiteral("href>") + href + QByteArrayLiteral("/</")));
                return reply;
            }
            if (faults->connectionLost) {
                auto *reply = new FakeErrorReply(op, request, am, 503);
                reply->setAttribute(QNetworkRequest::HttpStatusCodeAttribute, QVariant());
                reply->setError(QNetworkReply::HostNotFoundError, QStringLiteral("the connection was lost"));
                return reply;
            }
            if (faults->propfindHangs && verb == QByteArrayLiteral("PROPFIND")) {
                auto *reply = new SilentReply(op, request, am);
                faults->hung.append(reply);
                return reply;
            }
            if ((op == QNetworkAccessManager::PutOperation || verb == QByteArrayLiteral("PUT")) && faults->rejectedUploads.contains(getFilePathFromUrl(request.url()))) {
                return new FakeErrorReply(op, request, am, faults->rejectionCode);
            }
        }
        if (op != QNetworkAccessManager::GetOperation) {
            return nullptr;
        }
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

// a file's content as the fake server can hold it: one character repeated. The scenarios only write such files, each content
// with a signature of its own (the size is never used twice), so it can be followed from the user's edit to the server.
using Signature = quint64;

Signature signatureOf(quint64 size, char content)
{
    return (size << 8) | quint8(content);
}

Signature signatureOf(const QByteArray &data)
{
    if (data.isEmpty() || data.count(data.at(0)) != data.size()) {
        return 0;
    }
    return signatureOf(quint64(data.size()), data.at(0));
}

struct LocalEntry
{
    bool symlink = false;
    // the content of a file nobody can read is known from what the scenario wrote
    bool unreadable = false;
    Signature signature = 0;
};
using LocalTree = QMap<QString, LocalEntry>; // by the path below the folder

// the journal and its temporary files live in the folder
bool isJournalFile(const QString &name)
{
    return name.startsWith(QLatin1String("._sync_")) || name.startsWith(QLatin1String(".sync_")) || name == QLatin1String(".owncloudsync.log");
}

LocalTree readLocalTree(const QString &folderPath, const QHash<QString, Signature> &unreadableFiles)
{
    LocalTree tree;
    QDirIterator it(folderPath, QDir::Files | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString path = it.next();
        const QString relative = path.mid(folderPath.size());
        if (isJournalFile(it.fileName())) {
            continue;
        }
        LocalEntry entry;
        if (it.fileInfo().isSymLink()) {
            entry.symlink = true;
        } else if (unreadableFiles.contains(path)) {
            entry.unreadable = true;
            entry.signature = unreadableFiles.value(path);
        } else {
            entry.signature = signatureOf(readFile(path));
        }
        tree.insert(relative, entry);
    }
    return tree;
}

using ServerTree = QMap<QString, Signature>; // by the path below the space

void collectServerFiles(const FileInfo &dir, const QString &prefix, ServerTree &out)
{
    for (const auto &child : dir.children) {
        if (child.isDir) {
            collectServerFiles(child, prefix + child.name + QLatin1Char('/'), out);
        } else {
            out.insert(prefix + child.name, signatureOf(child.contentSize, child.contentChar));
        }
    }
}

ServerTree serverTreeOf(FakeAM *am, const QString &spaceId)
{
    ServerTree tree;
    if (const FileInfo *space = am->currentRemoteState().find(spaceId)) {
        collectServerFiles(*space, {}, tree);
    }
    return tree;
}

// what the engine never uploads and reports as ignored: a conflict copy or a symbolic link (hidden files are silently excluded)
enum class Ignored { No, Conflict, Symlink };

Ignored ignoredKind(const QString &relative, const LocalEntry &entry)
{
    if (entry.symlink) {
        return Ignored::Symlink;
    }
    if (Utility::isConflictFile(relative)) {
        return Ignored::Conflict;
    }
    return Ignored::No;
}

// a generator that gives the same numbers for the same seed
class Rng
{
public:
    explicit Rng(quint32 seed)
        : _generator(seed)
    {
    }
    int in(int low, int high) { return int(_generator.bounded(low, high + 1)); }
    bool chance(int percent) { return _generator.bounded(100) < percent; }
    quint32 generate() { return _generator.generate(); }

private:
    QRandomGenerator _generator;
};

// Plays a user and the world around a classic account that is switched to the File Provider, at random but from a seed, with the
// real scheduler, the real folder watchers and the real sync engine. The server is the fake one. What it checks is the contract of
// the switch: when it completes, nothing the user wrote is left behind (it is on the server, or reported, or was never meant to
// be uploaded), and when it doesn't, the account is as it was and syncs on.
class RandomisedSwitchScenario : public QObject
{
public:
    explicit RandomisedSwitchScenario(quint32 seed)
        : _seed(seed)
        , _rng(seed)
    {
    }

    ~RandomisedSwitchScenario() override
    {
        tearDown();
    }

    // the broken contracts; empty when it held. The journal of what the scenario did explains them.
    QStringList run()
    {
        _journal.append(QStringLiteral("seed %1").arg(_seed));
        if (!setUp()) {
            return _failures;
        }
        plan();
        execute();
        evaluate();
        retryAbortedSwitches();
        checkUntouchedAccounts();
        if (!_failures.isEmpty()) {
            _failures.append(QStringLiteral("what happened:"));
            _failures.append(_journal);
        }
        return _failures;
    }

    QStringList journal() const { return _journal; }

    static int completedSwitches;
    static int abortedSwitches;
    static int reportedLocalOnlyFiles;
    static int toleratedLateEdits;
    static int toleratedConflictReports;

private:
    struct Space
    {
        QString id;
        Folder *folder = nullptr;
        // the classic folder's path, with the trailing slash
        QString path;
        QString journalPath;
    };

    // what the folders of an account looked like when the switch removed them
    struct Snapshot
    {
        QHash<QString, LocalTree> local; // by space
        QHash<QString, ServerTree> server;
        QHash<QString, QSet<QString>> excluded;
        // when the last sync of the folder started
        QHash<QString, qint64> lastSyncStart;
    };

    struct Acct
    {
        // (the folders go before their directory does)
        QTemporaryDir syncRoot = TestUtils::createTempDir();
        AccountStateRaii state{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        int index = 0;
        FakeAM *am = nullptr;
        std::shared_ptr<ServerFaults> faults = std::make_shared<ServerFaults>();
        // the contents the user wrote in this account's folders and wants to keep: nobody deleted or replaced them
        QSet<Signature> wanted;
        QList<Space> spaces;
        // the switch is requested at this time
        bool switching = false;
        int requestAt = 0;
        std::shared_ptr<SwitchOutcome> outcome;
        bool snapshotTaken = false;
        Snapshot snapshot;
        // the switch is done: the user works elsewhere now
        bool completed = false;
        bool aborted = false;

        Acct() = default;
        Acct(const Acct &) = delete;
        QUuid id() const { return state->account()->uuid(); }
    };

    struct Step
    {
        int at;
        QString what;
        std::function<void()> run;
    };

    quint32 _seed;
    Rng _rng;
    QStringList _failures;
    QStringList _journal;
    QElapsedTimer _clock;
    QElapsedTimer _lastSyncActivity;
    std::vector<std::unique_ptr<Acct>> _accounts;
    QList<Step> _timeline;
    int _unique = 0;
    // the signatures of everything the user wrote, ever, and when: only what the folder was told of, or what existed when its last
    // sync started, can be found by the switch
    struct EditInfo
    {
        qint64 at = 0;
        bool reported = false;
    };
    QHash<Signature, EditInfo> _edits;
    // when the user created an ignored file (conflict copies the engine makes aren't here)
    QHash<QString, qint64> _createdAt;
    // when the latest sync of a folder started, by the folder's path
    QHash<QString, qint64> _lastSyncStart;
    // what has ever been on the server
    QSet<Signature> _everOnServer;
    QHash<QString, Signature> _unreadableFiles;
    QSet<AccountState *> _offline;
    int _pendingRemoteSteps = 0;
    bool _tornDown = false;
    std::chrono::seconds _previousMinimumFileAge{};
    std::chrono::milliseconds _previousQuietPeriod{};
    std::chrono::milliseconds _previousStallTimeout{};
    QMetaObject::Connection _removedConnection;
    QMetaObject::Connection _listConnection;

    FolderMan *folderMan() const { return TestUtils::folderMan(); }

    void log(const QString &message)
    {
        _journal.append(QStringLiteral("%1 ms: %2").arg(_clock.isValid() ? _clock.elapsed() : 0, 5).arg(message));
        if (qEnvironmentVariableIsSet("OWNCLOUD_FPSWITCH_LIVE")) {
            qInfo().noquote() << "SCENARIO" << _journal.last();
        }
    }

    void fail(const Acct &a, const QString &message)
    {
        _failures.append(QStringLiteral("account %1: %2").arg(a.index).arg(message));
    }

    // Runs the event loop like the application does (QTest::qWait doesn't: it deletes objects later than their sync's follow-ups
    // start, the engine of a failed sync that was queued again then still holds its discovery)
    static void spin(int ms)
    {
        QEventLoop loop;
        QTimer::singleShot(ms, &loop, &QEventLoop::quit);
        loop.exec();
    }

    bool waitFor(const std::function<bool()> &condition, int timeoutMs)
    {
        QElapsedTimer timer;
        timer.start();
        while (!condition()) {
            if (timer.elapsed() > timeoutMs) {
                return false;
            }
            spin(10);
        }
        return true;
    }

    // ---------------------------------------------------------------------------------------------------------------------
    // the world

    bool setUp()
    {
        // a fast world: files age quickly, the quiet period is short and a switch that stalls says so
        _previousMinimumFileAge = SyncEngine::minimumFileAgeForUpload;
        _previousQuietPeriod = FolderMan::fileProviderSwitchQuietPeriod;
        _previousStallTimeout = FolderMan::fileProviderSwitchStallTimeout;
        SyncEngine::minimumFileAgeForUpload = 1s;
        static const int quietPeriods[] = {150, 400, 1200};
        FolderMan::fileProviderSwitchQuietPeriod = std::chrono::milliseconds(quietPeriods[_rng.in(0, 2)]);
        FolderMan::fileProviderSwitchStallTimeout = 8s;
        // the real readiness, unless the scenario takes an account offline
        folderMan()->setAccountReadyForSyncCheckForTesting([this](AccountState *state) { return !_offline.contains(state) && state->readyForSync(); });
        _removedConnection = connect(folderMan(), &FolderMan::folderRemoved, this, &RandomisedSwitchScenario::takeSnapshot);
        _listConnection = suppressSyncResultPopups(folderMan());
        _lastSyncActivity.start();

        const int accountCount = _rng.in(1, 3);
        for (int i = 0; i < accountCount; ++i) {
            auto a = std::make_unique<Acct>();
            a->index = i;
            QStringList ids;
            const int spaceCount = _rng.in(1, 3);
            for (int j = 0; j < spaceCount; ++j) {
                ids.append(QStringLiteral("a%1s%2").arg(i).arg(j));
            }
            a->state = connectedAccountWithSpaces(ids, a->faults);
            Account *account = a->state->account();
            a->am = dynamic_cast<FakeAM *>(account->accessManager());
            if (!a->am || !a->syncRoot.isValid()) {
                _failures.append(QStringLiteral("the fake server could not be set up"));
                return false;
            }
            account->setDefaultSyncRoot(a->syncRoot.path());
            // what the user has on the server
            for (const auto &id : ids) {
                a->am->currentRemoteState().mkdir(id);
                const int fileCount = _rng.in(1, 5);
                for (int f = 0; f < fileCount; ++f) {
                    QString path = id + QLatin1Char('/');
                    if (_rng.chance(35)) {
                        const QString dir = QStringLiteral("d%1").arg(_rng.in(0, 1));
                        if (!a->am->currentRemoteState().find(path + dir)) {
                            a->am->currentRemoteState().mkdir(path + dir);
                        }
                        path += dir + QLatin1Char('/');
                    }
                    path += QStringLiteral("s%1.txt").arg(f);
                    a->am->currentRemoteState().insert(path, remoteSize(), remoteChar());
                    a->am->currentRemoteState().setModTime(path, QDateTime::currentDateTimeUtc().addDays(-1));
                }
                a->spaces.append({id, nullptr, {}, {}});
            }
            Q_EMIT account->credentialsFetched();
            _accounts.push_back(std::move(a));
        }
        for (auto &a : _accounts) {
            Account *account = a->state->account();
            if (!waitFor([&] { return a->state->readyForSync() && account->spacesManager() && account->spacesManager()->isReady(); }, 15000)) {
                _failures.append(QStringLiteral("account %1 did not connect").arg(a->index));
                return false;
            }
            folderMan()->setUpInitialSyncFolders(a->state.get(), false);
            for (auto &space : a->spaces) {
                if (!waitFor([&] { return folderMan()->folder(account->uuid(), space.id) && folderMan()->folder(account->uuid(), space.id)->isReady(); }, 15000)) {
                    _failures.append(QStringLiteral("the folder of %1 was not created").arg(space.id));
                    return false;
                }
                space.folder = folderMan()->folder(account->uuid(), space.id);
                space.path = space.folder->path();
                space.journalPath = space.folder->definition().absoluteJournalPath();
                // what the folder's syncs make known
                connect(space.folder->syncEngine(), &SyncEngine::itemCompleted, this, [this, am = a->am] { harvest(am); });
                connect(space.folder, &Folder::syncFinished, this, [this, am = a->am] {
                    harvest(am);
                    _lastSyncActivity.restart();
                });
                connect(space.folder, &Folder::syncStarted, this, [this, path = space.path] {
                    _lastSyncActivity.restart();
                    _lastSyncStart.insert(path, _clock.isValid() ? _clock.elapsed() : 0);
                });
            }
        }
        // the first syncs of all folders are over, and they hold what the server holds
        const bool settled = waitFor(
            [&] {
                for (auto &a : _accounts) {
                    for (auto &space : a->spaces) {
                        if (space.folder->isSyncRunning() || space.folder->syncResult().status() != SyncResult::Success) {
                            return false;
                        }
                        if (readLocalTree(space.path, {}).keys() != serverTreeOf(a->am, space.id).keys()) {
                            return false;
                        }
                    }
                }
                // nothing starts any more
                return _lastSyncActivity.elapsed() > 1500;
            },
            30000);
        if (!settled) {
            _failures.append(QStringLiteral("the folders did not synchronize their first files"));
            for (auto &a : _accounts) {
                for (auto &space : a->spaces) {
                    _failures.append(QStringLiteral("  %1: running %2, status %3, local %4, server %5")
                                         .arg(space.id)
                                         .arg(space.folder->isSyncRunning())
                                         .arg(int(space.folder->syncResult().status()))
                                         .arg(readLocalTree(space.path, {}).keys().join(QLatin1Char(',')), serverTreeOf(a->am, space.id).keys().join(QLatin1Char(','))));
                }
            }
            _failures.append(QStringLiteral("  last sync activity %1 ms ago").arg(_lastSyncActivity.elapsed()));
            return false;
        }
        // quiet for a moment, so nothing is queued
        spin(300);
        for (auto &a : _accounts) {
            harvest(a->am);
        }
        _clock.start();
        return true;
    }

    void tearDown()
    {
        if (_tornDown) {
            return;
        }
        _tornDown = true;
        disconnect(_removedConnection);
        disconnect(_listConnection);
        for (auto it = _unreadableFiles.cbegin(); it != _unreadableFiles.cend(); ++it) {
            QFile::setPermissions(it.key(), QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        }
        _accounts.clear();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        folderMan()->setAccountReadyForSyncCheckForTesting([](AccountState *) { return true; });
        SyncEngine::minimumFileAgeForUpload = _previousMinimumFileAge;
        FolderMan::fileProviderSwitchQuietPeriod = _previousQuietPeriod;
        FolderMan::fileProviderSwitchStallTimeout = _previousStallTimeout;
    }

    // remote contents never share a signature with a local edit
    quint64 remoteSize() { return 100000 + quint64(_unique++); }
    char remoteChar() { return char('A' + _rng.in(0, 25)); }
    quint64 editSize() { return 100 + quint64(_unique++); }
    char editChar() { return char('a' + _rng.in(0, 25)); }

    void harvest(FakeAM *am)
    {
        ServerTree tree;
        collectServerFiles(am->currentRemoteState(), {}, tree);
        for (auto it = tree.cbegin(); it != tree.cend(); ++it) {
            _everOnServer.insert(it.value());
        }
    }

    Acct *accountOf(const QUuid &id)
    {
        for (auto &a : _accounts) {
            if (a->id() == id) {
                return a.get();
            }
        }
        return nullptr;
    }

    // ---------------------------------------------------------------------------------------------------------------------
    // the plan: what happens when, decided from the seed

    void add(int at, const QString &what, std::function<void()> run)
    {
        _timeline.append({at, what, std::move(run)});
    }

    void plan()
    {
        for (auto &a : _accounts) {
            a->switching = a->index == 0 || _rng.chance(35);
            a->requestAt = _rng.in(0, 1500);
            if (!a->switching) {
                continue;
            }
            Acct *account = a.get();
            add(a->requestAt, QStringLiteral("request the switch of account %1").arg(a->index), [this, account] { requestSwitch(*account); });
            if (_rng.chance(12)) {
                add(a->requestAt + _rng.in(100, 2500), QStringLiteral("cancel the switch of account %1").arg(a->index), [this, account] {
                    if (!account->completed) {
                        folderMan()->cancelSwitchToFileProvider(account->id());
                    }
                });
            }
        }
        const int steps = _rng.in(5, 16);
        for (int k = 0; k < steps; ++k) {
            Acct *account = _accounts[size_t(_rng.in(0, int(_accounts.size()) - 1))].get();
            const int spaceIndex = _rng.in(0, int(account->spaces.size()) - 1);
            // around the request of the account, or anywhere
            const int at = _rng.chance(55) ? qBound(0, account->requestAt + _rng.in(-300, 1500), 5000) : _rng.in(0, 4500);
            const quint32 seed = _rng.generate();
            const int pick = _rng.in(0, 99);
            if (pick < 40) {
                add(at, QStringLiteral("the user edits in %1").arg(account->spaces.at(spaceIndex).id), [=] { userEdit(*account, spaceIndex, seed); });
            } else if (pick < 50) {
                add(at, QStringLiteral("the server changes in %1").arg(account->spaces.at(spaceIndex).id), [=] { serverEdit(*account, spaceIndex, seed, false); });
            } else if (pick < 58) {
                add(at, QStringLiteral("a conflict in %1").arg(account->spaces.at(spaceIndex).id), [=] { serverEdit(*account, spaceIndex, seed, true); });
            } else if (pick < 68) {
                add(at, QStringLiteral("a sync of %1 is requested").arg(account->spaces.at(spaceIndex).id), [=] { requestSync(*account, spaceIndex, seed); });
            } else if (pick < 75) {
                const int length = _rng.in(300, 2500);
                add(at, QStringLiteral("the server of account %1 stops answering").arg(account->index), [=] { account->faults->propfindHangs = true; });
                add(at + length, QStringLiteral("the server of account %1 answers again").arg(account->index), [=] { endHang(*account); });
            } else if (pick < 80) {
                const int length = _rng.in(200, 2000);
                add(at, QStringLiteral("the connection of account %1 is lost").arg(account->index), [=] { account->faults->connectionLost = true; });
                add(at + length, QStringLiteral("the connection of account %1 is back").arg(account->index), [=] { account->faults->connectionLost = false; });
            } else if (pick < 85) {
                const int length = _rng.in(200, 1500);
                add(at, QStringLiteral("%1 is paused").arg(account->spaces.at(spaceIndex).id), [=] {
                    if (!account->completed) {
                        account->spaces.at(spaceIndex).folder->setSyncPaused(true);
                    }
                });
                add(at + length, QStringLiteral("%1 is resumed").arg(account->spaces.at(spaceIndex).id), [=] {
                    if (!account->completed) {
                        account->spaces.at(spaceIndex).folder->setSyncPaused(false);
                    }
                });
            } else if (pick < 89) {
                const int length = _rng.in(200, 1500);
                add(at, QStringLiteral("account %1 goes offline").arg(account->index), [=] { setOffline(*account, true); });
                add(at + length, QStringLiteral("account %1 is online again").arg(account->index), [=] { setOffline(*account, false); });
            } else {
                const int length = _rng.in(300, 3000);
                add(at, QStringLiteral("the server of account %1 rejects an upload in %2").arg(account->index).arg(account->spaces.at(spaceIndex).id), [=] { rejectAnUpload(*account, spaceIndex, seed); });
                add(at + length, QStringLiteral("the server of account %1 accepts uploads again").arg(account->index), [=] { account->faults->rejectedUploads.clear(); });
            }
        }
        std::stable_sort(_timeline.begin(), _timeline.end(), [](const Step &l, const Step &r) { return l.at < r.at; });
    }

    void execute()
    {
        int next = 0;
        const int lastStep = _timeline.isEmpty() ? 0 : _timeline.last().at;
        const auto allDone = [&] {
            if (next < _timeline.size() || _pendingRemoteSteps > 0) {
                return false;
            }
            return std::all_of(_accounts.begin(), _accounts.end(), [](const auto &a) { return !a->outcome || a->outcome->doneCount > 0; });
        };
        while (!allDone()) {
            if (_clock.elapsed() > lastStep + 60000) {
                for (auto &a : _accounts) {
                    if (a->outcome && a->outcome->doneCount == 0) {
                        fail(*a, QStringLiteral("the switch neither completed nor stopped within a minute of the last user action (it stalls)"));
                    }
                }
                break;
            }
            while (next < _timeline.size() && _timeline.at(next).at <= _clock.elapsed()) {
                const Step &step = _timeline.at(next++);
                log(step.what);
                step.run();
            }
            spin(5);
        }
    }

    // ---------------------------------------------------------------------------------------------------------------------
    // what the user and the world do

    void requestSwitch(Acct &a)
    {
        if (a.completed) {
            return;
        }
        a.snapshotTaken = false;
        a.snapshot = {};
        a.outcome = std::make_shared<SwitchOutcome>();
        auto outcome = a.outcome;
        Acct *account = &a;
        folderMan()->switchAccountToFileProviderAfterFinalSync(a.state.get(), [this, outcome, account](const FolderMan::VirtualFilesSwitchResult &result) {
            ++outcome->doneCount;
            outcome->result = result;
            log(QStringLiteral("account %1: the switch reported %2").arg(account->index).arg(result.error.isEmpty() ? QStringLiteral("done") : result.error));
        });
    }

    void setOffline(Acct &a, bool offline)
    {
        if (offline) {
            _offline.insert(a.state.get());
        } else {
            _offline.remove(a.state.get());
        }
        Q_EMIT a.state->isConnectedChanged();
    }

    // the requests that got no answer time out
    void endHang(Acct &a)
    {
        a.faults->propfindHangs = false;
        const auto hung = std::exchange(a.faults->hung, {});
        for (const auto &reply : hung) {
            if (reply && !reply->isFinished()) {
                reply->setAttribute(QNetworkRequest::HttpStatusCodeAttribute, 504);
                reply->setError(QNetworkReply::TimeoutError, QStringLiteral("the request timed out"));
                reply->checkedFinished();
            }
        }
    }

    bool anySyncRunning() const
    {
        return std::any_of(_accounts.cbegin(), _accounts.cend(), [](const auto &a) {
            return !a->completed && std::any_of(a->spaces.cbegin(), a->spaces.cend(), [](const Space &s) { return s.folder->isSyncRunning(); });
        });
    }

    // "Sync now" (which also ends a running sync: the test's event loop would start the next one of the folder before the
    // engine has released its discovery, which the application's event loop doesn't), or what the server's etag or a timer queues
    void requestSync(Acct &a, int spaceIndex, quint32 seed)
    {
        if (a.completed) {
            return;
        }
        Folder *folder = a.spaces.at(spaceIndex).folder;
        if (seed % 2 && !anySyncRunning()) {
            folderMan()->forceFolderSync(folder);
        } else {
            QMetaObject::invokeMethod(folderMan()->scheduler(), "handleEnqueueFolder", Q_ARG(OCC::Folder *, folder));
        }
    }

    void rejectAnUpload(Acct &a, int spaceIndex, quint32 seed)
    {
        if (a.completed) {
            return;
        }
        Rng rng(seed);
        const auto &space = a.spaces.at(spaceIndex);
        const LocalTree tree = readLocalTree(space.path, _unreadableFiles);
        QStringList candidates;
        for (auto it = tree.cbegin(); it != tree.cend(); ++it) {
            if (ignoredKind(it.key(), it.value()) == Ignored::No && !isHidden(it.key())) {
                candidates.append(it.key());
            }
        }
        if (!candidates.isEmpty()) {
            static const int codes[] = {412, 412, 502, 423};
            a.faults->rejectionCode = codes[rng.in(0, 3)];
            a.faults->rejectedUploads.insert(space.id + QLatin1Char('/') + candidates.at(rng.in(0, int(candidates.size()) - 1)));
        }
    }

    static bool isHidden(const QString &relative)
    {
        const auto parts = relative.split(QLatin1Char('/'));
        return std::any_of(parts.cbegin(), parts.cend(), [](const QString &part) { return part.startsWith(QLatin1Char('.')); });
    }

    // how the folder watcher learns of a change: late (it batches for 10 s), at once, or never (the event was lost)
    void notify(const Space &space, const QString &absolutePath, Rng &rng, Signature signature = 0)
    {
        const int how = rng.in(0, 99);
        if (how < 50) {
            detectChange(space.folder, absolutePath);
        } else if (how < 75) {
            space.folder->slotWatchedPathsChanged({absolutePath}, Folder::ChangeReason::Other);
        }
        if (signature && how < 75 && _edits.contains(signature)) {
            _edits[signature].reported = true;
        }
    }

    Signature writeContent(Acct &a, const QString &absolutePath, bool young)
    {
        const quint64 size = editSize();
        const char content = editChar();
        QDir().mkpath(QFileInfo(absolutePath).absolutePath());
        // the content it had is gone
        forget(a, absolutePath);
        QFile file(absolutePath);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            return 0;
        }
        file.write(QByteArray(int(size), content));
        // (the modification time is the one of the last write, which closing the file would make now)
        file.flush();
        if (!young) {
            file.setFileTime(QDateTime::currentDateTimeUtc().addSecs(-3600 - _unique), QFileDevice::FileModificationTime);
        }
        file.close();
        const Signature signature = signatureOf(size, content);
        a.wanted.insert(signature);
        _edits.insert(signature, {_clock.elapsed(), false});
        return signature;
    }

    // the content of the file is no longer wanted: the user replaced or deleted it
    void forget(Acct &a, const QString &absolutePath)
    {
        if (const Signature signature = _unreadableFiles.take(absolutePath)) {
            a.wanted.remove(signature);
        } else if (QFileInfo::exists(absolutePath) && !QFileInfo(absolutePath).isSymLink()) {
            a.wanted.remove(signatureOf(readFile(absolutePath)));
        }
    }

    void userEdit(Acct &a, int spaceIndex, quint32 seed)
    {
        if (a.completed) {
            return;
        }
        Rng rng(seed);
        const Space &space = a.spaces.at(spaceIndex);
        const LocalTree tree = readLocalTree(space.path, _unreadableFiles);
        QStringList normal;
        QStringList dirs{QString()};
        for (auto it = tree.cbegin(); it != tree.cend(); ++it) {
            if (!it.value().symlink && !it.value().unreadable && ignoredKind(it.key(), it.value()) == Ignored::No && !isHidden(it.key())) {
                normal.append(it.key());
            }
            if (it.key().contains(QLatin1Char('/'))) {
                dirs.append(it.key().left(it.key().lastIndexOf(QLatin1Char('/')) + 1));
            }
        }
        const bool young = rng.chance(40);
        const QString dir = dirs.at(rng.in(0, int(dirs.size()) - 1));
        const int pick = rng.in(0, 99);
        const auto create = [&](const QString &relative) {
            const Signature signature = writeContent(a, space.path + relative, young);
            _createdAt.insert(space.path + relative, _clock.elapsed());
            notify(space, space.path + relative, rng, signature);
            log(QStringLiteral("  wrote %1%2").arg(relative, young ? QStringLiteral(" (just now)") : QString()));
        };
        if (pick < 28 && !normal.isEmpty()) {
            create(normal.at(rng.in(0, int(normal.size()) - 1)));
        } else if (pick < 50) {
            create(dir + QStringLiteral("n%1.txt").arg(_unique));
        } else if (pick < 58 && !normal.isEmpty()) {
            const QString relative = normal.at(rng.in(0, int(normal.size()) - 1));
            forget(a, space.path + relative);
            QFile::remove(space.path + relative);
            notify(space, space.path + relative, rng);
            log(QStringLiteral("  deleted %1").arg(relative));
        } else if (pick < 64 && !normal.isEmpty()) {
            const QString relative = normal.at(rng.in(0, int(normal.size()) - 1));
            const QString renamed = relative.left(relative.lastIndexOf(QLatin1Char('/')) + 1) + QStringLiteral("r%1.txt").arg(_unique++);
            const Signature signature = signatureOf(readFile(space.path + relative));
            QFile::rename(space.path + relative, space.path + renamed);
            notify(space, space.path + relative, rng, signature);
            notify(space, space.path + renamed, rng, signature);
            log(QStringLiteral("  renamed %1 to %2").arg(relative, renamed));
        } else if (pick < 70) {
            create(QStringLiteral("new%1/f.txt").arg(_unique));
        } else if (pick < 78) {
            create(dir + QStringLiteral(".hidden%1").arg(_unique));
        } else if (pick < 84) {
            create(dir + QStringLiteral("c%1 (conflicted copy 2026-01-01 000000).txt").arg(_unique));
        } else if (pick < 90 && !normal.isEmpty()) {
            const QString link = dir + QStringLiteral("l%1.lnk").arg(_unique++);
            QFile::link(space.path + normal.first(), space.path + link);
            _createdAt.insert(space.path + link, _clock.elapsed());
            notify(space, space.path + link, rng);
            log(QStringLiteral("  linked %1").arg(link));
        } else if (pick < 95) {
            create(dir + QStringLiteral("t%1 ").arg(_unique));
        } else {
            // a file the user can't read: it can't be uploaded
            const QString relative = dir + QStringLiteral("u%1.txt").arg(_unique);
            const Signature signature = writeContent(a, space.path + relative, young);
            _unreadableFiles.insert(space.path + relative, signatureOf(readFile(space.path + relative)));
            QFile::setPermissions(space.path + relative, {});
            notify(space, space.path + relative, rng, signature);
            log(QStringLiteral("  wrote %1, unreadable").arg(relative));
        }
    }

    // The server's files change, once none of the account's syncs is under way: the fake server's answers point into its
    // tree. With conflict, the user changes the same file.
    void serverEdit(Acct &a, int spaceIndex, quint32 seed, bool conflict)
    {
        ++_pendingRemoteSteps;
        serverEditWhenIdle(&a, spaceIndex, seed, conflict);
    }

    void serverEditWhenIdle(Acct *a, int spaceIndex, quint32 seed, bool conflict)
    {
        const bool busy = std::any_of(a->spaces.cbegin(), a->spaces.cend(), [a](const Space &s) { return !a->completed && s.folder->isSyncRunning(); });
        if (busy) {
            QTimer::singleShot(25ms, this, [=] { serverEditWhenIdle(a, spaceIndex, seed, conflict); });
            return;
        }
        --_pendingRemoteSteps;
        Rng rng(seed);
        const Space &space = a->spaces.at(spaceIndex);
        harvest(a->am);
        FileInfo &root = a->am->currentRemoteState();
        const ServerTree tree = serverTreeOf(a->am, space.id);
        const QStringList files = tree.keys();
        const int pick = rng.in(0, 99);
        if (conflict && !files.isEmpty() && !a->completed) {
            const QString relative = files.at(rng.in(0, int(files.size()) - 1));
            // the user edits the file, and so does somebody else
            if (QFileInfo::exists(space.path + relative)) {
                const Signature signature = writeContent(*a, space.path + relative, rng.chance(30));
                notify(space, space.path + relative, rng, signature);
            }
            root.setContents(space.id + QLatin1Char('/') + relative, remoteSize(), remoteChar());
            log(QStringLiteral("  %1 changed on both sides").arg(relative));
        } else if (pick < 50 && !files.isEmpty()) {
            const QString relative = files.at(rng.in(0, int(files.size()) - 1));
            root.setContents(space.id + QLatin1Char('/') + relative, remoteSize(), remoteChar());
            log(QStringLiteral("  server changed %1").arg(relative));
        } else if (pick < 85) {
            const QString relative = QStringLiteral("srv%1.txt").arg(_unique);
            root.insert(space.id + QLatin1Char('/') + relative, remoteSize(), remoteChar());
            root.setModTime(space.id + QLatin1Char('/') + relative, QDateTime::currentDateTimeUtc().addDays(-1));
            log(QStringLiteral("  server added %1").arg(relative));
        } else if (!files.isEmpty()) {
            const QString relative = files.at(rng.in(0, int(files.size()) - 1));
            root.remove(space.id + QLatin1Char('/') + relative);
            log(QStringLiteral("  server deleted %1").arg(relative));
        }
        harvest(a->am);
    }

    // everything that kept the world from working is over
    void heal()
    {
        for (auto &a : _accounts) {
            a->faults->connectionLost = false;
            a->faults->rejectedUploads.clear();
            endHang(*a);
            _offline.remove(a->state.get());
            for (auto &space : a->spaces) {
                if (!a->completed) {
                    space.folder->setSyncPaused(false);
                    space.folder->wipeErrorBlacklist();
                }
            }
        }
        for (auto it = _unreadableFiles.cbegin(); it != _unreadableFiles.cend(); ++it) {
            QFile::setPermissions(it.key(), QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        }
        // the files can be read: their contents were not lost
        _unreadableFiles.clear();
        // a pending change of the server's files finishes
        waitFor([this] { return _pendingRemoteSteps == 0; }, 30000);
    }

    // ---------------------------------------------------------------------------------------------------------------------
    // the checks

    void takeSnapshot(const QUuid &accountId, Folder *)
    {
        Acct *a = accountOf(accountId);
        if (!a || a->snapshotTaken || !a->outcome || a->outcome->doneCount > 0) {
            return;
        }
        a->snapshotTaken = true;
        // the user's work from here on is elsewhere
        a->completed = true;
        harvest(a->am);
        for (const auto &space : a->spaces) {
            a->snapshot.local.insert(space.id, readLocalTree(space.path, _unreadableFiles));
            a->snapshot.server.insert(space.id, serverTreeOf(a->am, space.id));
            QSet<QString> excluded;
            const auto &tree = a->snapshot.local[space.id];
            for (auto it = tree.cbegin(); it != tree.cend(); ++it) {
                if (ignoredKind(it.key(), it.value()) == Ignored::No && space.folder->isFileExcludedRelative(it.key())) {
                    excluded.insert(it.key());
                }
            }
            a->snapshot.excluded.insert(space.id, excluded);
            a->snapshot.lastSyncStart.insert(space.id, _lastSyncStart.value(space.path));
        }
        log(QStringLiteral("account %1: its folders are removed, the account switches").arg(a->index));
    }

    void evaluate()
    {
        for (auto &a : _accounts) {
            if (!a->outcome || a->outcome->doneCount == 0) {
                continue;
            }
            if (a->outcome->doneCount != 1) {
                fail(*a, QStringLiteral("the switch reported %1 times").arg(a->outcome->doneCount));
            }
            if (a->outcome->result.error.isEmpty()) {
                verifyCompleted(*a);
            } else {
                a->aborted = true;
                verifyAborted(*a);
            }
        }
    }

    // the switch is done: what was written is safe, and the report says what is not
    void verifyCompleted(Acct &a)
    {
        ++completedSwitches;
        const auto &result = a.outcome->result;
        if (!a.snapshotTaken) {
            fail(a, QStringLiteral("the switch completed without removing a classic folder"));
            return;
        }
        // strict unless OWNCLOUD_FPSWITCH_LENIENT_REPORT is set: that tolerates the conflict of the final sync being reported as
        // its original (fixed, see testConflictOfTheFinalSyncIsReported()), to compare with the old behaviour
        const bool strictReport = !qEnvironmentVariableIsSet("OWNCLOUD_FPSWITCH_LENIENT_REPORT");
        // what the report has to name, and what has to be named in it only because the engine's own conflict copies are not
        QSet<QString> required;
        QSet<QString> engineConflictCopies;
        QSet<QString> truthfullyLocalOnly;
        QSet<QString> originalsOfConflictCopies;
        for (const auto &space : a.spaces) {
            const auto &local = a.snapshot.local.value(space.id);
            const auto &server = a.snapshot.server.value(space.id);
            const auto &excluded = a.snapshot.excluded.value(space.id);
            const qint64 lastSyncStart = a.snapshot.lastSyncStart.value(space.id);
            for (auto it = local.cbegin(); it != local.cend(); ++it) {
                const QString native = QDir::toNativeSeparators(space.path + it.key());
                const bool onServer = server.contains(it.key()) && server.value(it.key()) == it.value().signature;
                if (!onServer) {
                    truthfullyLocalOnly.insert(native);
                }
                const Ignored kind = ignoredKind(it.key(), it.value());
                if (kind == Ignored::Conflict) {
                    const QString original = QDir::toNativeSeparators(space.path + it.key().left(it.key().indexOf(QLatin1String(" (conflicted copy"))) + QLatin1String(".txt"));
                    originalsOfConflictCopies.insert(original);
                }
                if (kind != Ignored::No) {
                    // never uploaded, so it has to be reported if a sync could have seen it
                    const auto created = _createdAt.constFind(space.path + it.key());
                    if (created == _createdAt.constEnd()) {
                        // the conflict copy of the engine
                        engineConflictCopies.insert(native);
                        required.insert(native);
                    } else if (created.value() < lastSyncStart) {
                        required.insert(native);
                    }
                    continue;
                }
                if (excluded.contains(it.key()) || onServer) {
                    continue;
                }
                const Signature signature = it.value().signature;
                if (signature == 0) {
                    fail(a, QStringLiteral("%1 has a content the scenario never wrote").arg(native));
                    continue;
                }
                const auto edit = _edits.constFind(signature);
                if (edit == _edits.constEnd() || _everOnServer.contains(signature)) {
                    // a copy of what the server had, which has changed since, or an edit that was uploaded and then replaced there
                    continue;
                }
                if (!edit->reported && edit->at > lastSyncStart) {
                    // written after the last sync started, and nobody told the folder: nothing could know
                    ++toleratedLateEdits;
                    continue;
                }
                fail(a, QStringLiteral("LOST EDIT: %1 (%2) is neither on the server nor reported, and its folder is no longer synchronized; written at %3 ms, %4, "
                                       "its folder's last sync started at %5 ms, the switch reported at %6 ms")
                           .arg(native, it.value().unreadable ? QStringLiteral("unreadable") : QStringLiteral("content signature %1").arg(signature))
                           .arg(edit->at)
                           .arg(edit->reported ? QStringLiteral("and the folder was told") : QStringLiteral("without telling the folder"))
                           .arg(lastSyncStart)
                           .arg(_clock.elapsed()));
            }
        }
        QSet<QString> listed;
        for (const auto &path : result.localOnlyFiles) {
            listed.insert(path);
        }
        // The conflict of the final sync itself is reported by its copy, not its original (which has the server's content now):
        // see testConflictOfTheFinalSyncIsReported(). Only a lenient run tolerates the old report.
        qsizetype requiredCount = 0;
        for (const auto &path : std::as_const(required)) {
            if (engineConflictCopies.contains(path) && !strictReport) {
                ++toleratedConflictReports;
                continue;
            }
            ++requiredCount;
            if (result.localOnlyFileCount <= FolderMan::maxListedLocalOnlyFiles && !listed.contains(path)) {
                fail(a, QStringLiteral("MISSING FROM THE REPORT: %1 was never uploaded and is not in the list of files that exist only locally").arg(path));
            }
        }
        if (result.localOnlyFileCount < requiredCount) {
            fail(a, QStringLiteral("REPORT TOO SHORT: it counts %1 local-only files, %2 ignored files and conflict copies exist").arg(result.localOnlyFileCount).arg(requiredCount));
        }
        for (const auto &path : result.localOnlyFiles) {
            if (!truthfullyLocalOnly.contains(path)) {
                if (originalsOfConflictCopies.contains(path) && !strictReport) {
                    ++toleratedConflictReports;
                    continue;
                }
                fail(a, QStringLiteral("FALSE REPORT: %1 is listed as existing only locally, but %2")
                           .arg(path, QFileInfo::exists(path) || QFileInfo(path).isSymLink() ? QStringLiteral("the server has the same content") : QStringLiteral("it does not exist")));
            }
        }
        if (result.localOnlyFiles.size() != qMin(result.localOnlyFileCount, FolderMan::maxListedLocalOnlyFiles)) {
            fail(a, QStringLiteral("the report lists %1 of %2 files").arg(result.localOnlyFiles.size()).arg(result.localOnlyFileCount));
        }
        reportedLocalOnlyFiles += int(result.localOnlyFileCount);

        // the account is a File Provider account now, with a folder for every space
        const QUuid id = a.id();
        if (!folderMan()->accountUsesFileProvider(id) || accountFlag(a.state->account()).toString() != QStringLiteral("macfileprovider")) {
            fail(a, QStringLiteral("the account is not a File Provider account after the switch"));
        }
        for (const auto &space : a.spaces) {
            Folder *folder = folderMan()->folder(id, space.id);
            if (!folder || folder->definition().virtualFilesMode() != Vfs::MacFileProvider) {
                fail(a, QStringLiteral("space %1 has no File Provider folder after the switch").arg(space.id));
            }
            if (QFileInfo::exists(space.journalPath)) {
                fail(a, QStringLiteral("the journal of %1 is still there").arg(space.id));
            }
        }
        for (Folder *f : folderMan()->foldersForAccount(id)) {
            if (f->definition().virtualFilesMode() != Vfs::MacFileProvider) {
                fail(a, QStringLiteral("a classic folder is left in the File Provider account: %1").arg(f->path()));
            }
        }
        if (!result.failedSpaces.isEmpty()) {
            fail(a, QStringLiteral("spaces without a folder: %1").arg(result.failedSpaces.join(QLatin1Char(','))));
        }
        QStringList reportedPaths = result.unsyncedLocalPaths;
        QStringList expectedPaths;
        for (const auto &space : a.spaces) {
            expectedPaths.append(QDir::toNativeSeparators(QDir::cleanPath(space.path)));
        }
        reportedPaths.sort();
        expectedPaths.sort();
        if (reportedPaths != expectedPaths) {
            fail(a, QStringLiteral("the unsynced folders reported are %1, not %2").arg(reportedPaths.join(QLatin1Char(',')), expectedPaths.join(QLatin1Char(','))));
        }
        // every file the user wrote is still where it was (the switch keeps the files)
        for (const auto &space : a.spaces) {
            const auto &before = a.snapshot.local.value(space.id);
            const LocalTree after = readLocalTree(space.path, _unreadableFiles);
            for (auto it = before.cbegin(); it != before.cend(); ++it) {
                if (!after.contains(it.key()) || after.value(it.key()).signature != it.value().signature) {
                    fail(a, QStringLiteral("the switch changed or removed the local file %1").arg(space.path + it.key()));
                }
            }
        }
    }

    // the switch was refused or stopped: nothing changed
    void verifyAborted(Acct &a)
    {
        ++abortedSwitches;
        const QUuid id = a.id();
        if (a.snapshotTaken) {
            fail(a, QStringLiteral("the switch reported an error (%1) but had removed the classic folders").arg(a.outcome->result.error));
        }
        if (!a.outcome->result.unsyncedLocalPaths.isEmpty() || a.outcome->result.localOnlyFileCount != 0) {
            fail(a, QStringLiteral("a stopped switch reports unsynced folders"));
        }
        if (folderMan()->isSwitchingToFileProvider(id)) {
            fail(a, QStringLiteral("the switch reported an error, but is still waiting"));
        }
        if (folderMan()->accountUsesFileProvider(id) || accountFlag(a.state->account()).isValid()) {
            fail(a, QStringLiteral("the stopped switch made the account a File Provider account"));
        }
        if (!stubDirectories(id).isEmpty()) {
            fail(a, QStringLiteral("the stopped switch left a stub: %1").arg(stubDirectories(id).join(QLatin1Char(','))));
        }
        const auto folders = folderMan()->foldersForAccount(id);
        if (folders.size() != a.spaces.size()) {
            fail(a, QStringLiteral("the stopped switch changed the folders of the account: %1 of %2").arg(folders.size()).arg(a.spaces.size()));
        }
        for (const auto &space : a.spaces) {
            if (folderMan()->folder(id, space.id) != space.folder) {
                fail(a, QStringLiteral("the stopped switch replaced the folder of %1").arg(space.id));
                continue;
            }
            if (space.folder->definition().virtualFilesMode() != Vfs::Off || !QFileInfo::exists(space.journalPath)) {
                fail(a, QStringLiteral("the folder of %1 lost its journal or its mode").arg(space.id));
            }
        }
        for (const auto &definition : savedDefinitions(a.state->account())) {
            if (definition.virtualFilesMode() != Vfs::Off) {
                fail(a, QStringLiteral("the stopped switch saved a File Provider folder"));
            }
        }
        verifyWantedFilesExist(a);
    }

    // every content the user wants still exists in a folder of the account, or has been on the server
    void verifyWantedFilesExist(Acct &a)
    {
        QSet<Signature> present;
        for (const auto &space : a.spaces) {
            const LocalTree tree = readLocalTree(space.path, _unreadableFiles);
            for (auto it = tree.cbegin(); it != tree.cend(); ++it) {
                present.insert(it.value().signature);
            }
        }
        harvest(a.am);
        for (const auto signature : std::as_const(a.wanted)) {
            if (!present.contains(signature) && !_everOnServer.contains(signature)) {
                fail(a, QStringLiteral("LOST CONTENT: what the user wrote (signature %1) is neither in the folders nor on the server any more").arg(signature));
            }
        }
    }

    // the edits of the user in folders that are still synchronized that no sync has uploaded: none is left once the account has
    // been synchronizing without trouble for a while
    QStringList editsNotUploaded(Acct &a)
    {
        QStringList notUploaded;
        harvest(a.am);
        for (const auto &space : a.spaces) {
            const LocalTree tree = readLocalTree(space.path, _unreadableFiles);
            for (auto it = tree.cbegin(); it != tree.cend(); ++it) {
                if (ignoredKind(it.key(), it.value()) != Ignored::No || space.folder->isFileExcludedRelative(it.key())) {
                    continue;
                }
                if (_edits.contains(it.value().signature) && !_everOnServer.contains(it.value().signature)) {
                    notUploaded.append(space.path + it.key());
                }
            }
        }
        return notUploaded;
    }

    // After a stop the user fixes what was wrong and tries again. The account still synchronizes, and the second try completes.
    void retryAbortedSwitches()
    {
        std::vector<Acct *> aborted;
        for (auto &a : _accounts) {
            if (a->aborted && !a->completed) {
                aborted.push_back(a.get());
            }
        }
        if (aborted.empty()) {
            return;
        }
        log(QStringLiteral("everything is fixed, the user tries again"));
        heal();
        // the classic accounts synchronize: every edit gets uploaded (with a "sync now" now and then, as a user would)
        for (Acct *a : aborted) {
            QElapsedTimer timer;
            timer.start();
            QStringList notUploaded = editsNotUploaded(*a);
            // (the folders sync on their own for a while: it is enough if nothing was left over)
            while (!notUploaded.isEmpty() && timer.elapsed() < 40000) {
                waitFor([&] { return !anySyncRunning(); }, 20000);
                for (auto &space : a->spaces) {
                    if (!anySyncRunning()) {
                        folderMan()->forceFolderSync(space.folder);
                    }
                }
                waitFor([&] { return editsNotUploaded(*a).isEmpty(); }, 6000);
                notUploaded = editsNotUploaded(*a);
            }
            if (!notUploaded.isEmpty()) {
                fail(*a, QStringLiteral("THE STOPPED ACCOUNT DOES NOT SYNC: after a stop, \"sync now\" did not upload %1").arg(notUploaded.join(QLatin1Char(','))));
            }
        }
        for (Acct *a : aborted) {
            a->aborted = false;
            a->snapshotTaken = false;
            a->snapshot = {};
            a->outcome = std::make_shared<SwitchOutcome>();
            auto outcome = a->outcome;
            folderMan()->switchAccountToFileProviderAfterFinalSync(a->state.get(), [outcome](const FolderMan::VirtualFilesSwitchResult &result) {
                ++outcome->doneCount;
                outcome->result = result;
            });
            if (!waitFor([&] { return outcome->doneCount > 0; }, 90000)) {
                fail(*a, QStringLiteral("the second try never reported"));
                folderMan()->cancelSwitchToFileProvider(a->id());
                continue;
            }
            if (!outcome->result.error.isEmpty()) {
                fail(*a, QStringLiteral("THE SECOND TRY FAILED although nothing happens any more: %1").arg(outcome->result.error));
                verifyAborted(*a);
                continue;
            }
            verifyCompleted(*a);
        }
    }

    // the accounts nobody switched are as they were
    void checkUntouchedAccounts()
    {
        for (auto &a : _accounts) {
            if (a->completed || a->outcome) {
                continue;
            }
            const QUuid id = a->id();
            if (folderMan()->accountUsesFileProvider(id) || folderMan()->foldersForAccount(id).size() != a->spaces.size()) {
                fail(*a, QStringLiteral("an account that was not switched changed"));
            }
            for (const auto &space : a->spaces) {
                if (folderMan()->folder(id, space.id) != space.folder || !QFileInfo::exists(space.journalPath)) {
                    fail(*a, QStringLiteral("an account that was not switched lost a folder or a journal"));
                }
            }
        }
    }
};

int RandomisedSwitchScenario::completedSwitches = 0;
int RandomisedSwitchScenario::abortedSwitches = 0;
int RandomisedSwitchScenario::reportedLocalOnlyFiles = 0;
int RandomisedSwitchScenario::toleratedLateEdits = 0;
int RandomisedSwitchScenario::toleratedConflictReports = 0;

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

    // Folder::backendState() keeps it (FolderMan keeps no copy), and each change reaches FolderMan's listeners as the folder's
    // sync state change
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
        QVERIFY(folder->backendState() != Vfs::BackendState::DisabledByUser);
        QSignalSpy changed(folderMan, &FolderMan::folderSyncStateChange);
        const auto changesOf = [&changed](Folder *f) {
            return std::count_if(changed.cbegin(), changed.cend(), [f](const QList<QVariant> &args) { return args.at(0).value<Folder *>() == f; });
        };

        // checked right after each emission: the backend may report its own state once events are processed
        Q_EMIT folder->vfs().backendStateChanged(Vfs::BackendState::DisabledByUser);
        QCOMPARE(folder->backendState(), Vfs::BackendState::DisabledByUser);
        QCOMPARE(changesOf(folder), 1);
        // the same state again is no change
        Q_EMIT folder->vfs().backendStateChanged(Vfs::BackendState::DisabledByUser);
        QCOMPARE(changesOf(folder), 1);
        Q_EMIT folder->vfs().backendStateChanged(Vfs::BackendState::Idle);
        QCOMPARE(folder->backendState(), Vfs::BackendState::Idle);
        QCOMPARE(changesOf(folder), 2);
        // a change of the backend state alone, the sync state stays Success
        Q_EMIT folder->vfs().backendStateChanged(Vfs::BackendState::Busy);
        QCOMPARE(folder->backendState(), Vfs::BackendState::Busy);
        QCOMPARE(changesOf(folder), 3);
        Q_EMIT folder->vfs().backendStateChanged(Vfs::BackendState::DisabledByUser);
        QCOMPARE(folder->backendState(), Vfs::BackendState::DisabledByUser);
        QCOMPARE(changesOf(folder), 4);
        folderMan->removeFolderFromGui(folder);

        // a classic folder never is
        auto classicAccount = createDummyAccount();
        auto dir = TestUtils::createTempDir();
        QVERIFY(dir.isValid());
        Folder *classic = folderMan->addFolder(classicAccount.get(), TestUtils::createDummyFolderDefinition(classicAccount->account(), dir.path()));
        QVERIFY(classic);
        QTRY_VERIFY(classic->isReady());
        Q_EMIT classic->vfs().backendStateChanged(Vfs::BackendState::DisabledByUser);
        QCOMPARE(classic->backendState(), Vfs::BackendState::Idle);
        folderMan->removeFolderFromGui(classic);
    }
    void testRandomisedClassicToFileProvider_data()
    {
        QTest::addColumn<quint32>("seed");

        // OWNCLOUD_FPSWITCH_SEED=n runs that seed alone (to reproduce a failure), OWNCLOUD_FPSWITCH_SEEDS=n runs n more seeds
        // than the fixed ones
        bool ok = false;
        const quint32 single = qEnvironmentVariable("OWNCLOUD_FPSWITCH_SEED").toUInt(&ok);
        if (ok) {
            QTest::newRow("seed from the environment") << single;
            return;
        }
        const quint32 fixedSeeds[] = {1, 2, 3, 4, 5, 6, 7, 8};
        for (const quint32 seed : fixedSeeds) {
            QTest::addRow("seed %u", seed) << seed;
        }
        const int more = qEnvironmentVariable("OWNCLOUD_FPSWITCH_SEEDS").toInt();
        for (int i = 0; i < more; ++i) {
            QTest::addRow("seed %d", 1000 + i) << quint32(1000 + i);
        }
    }

    void testRandomisedClassicToFileProvider()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        QFETCH(quint32, seed);
        QStringList failures;
        {
            RandomisedSwitchScenario scenario(seed);
            failures = scenario.run();
            if (qEnvironmentVariableIsSet("OWNCLOUD_FPSWITCH_VERBOSE")) {
                fprintf(stderr, "SCENARIO seed %u:\n%s\n", seed, qPrintable(scenario.journal().join(QLatin1Char('\n'))));
            }
        }
        QVERIFY2(failures.isEmpty(), qPrintable(QStringLiteral("seed %1 (OWNCLOUD_FPSWITCH_SEED=%1 reproduces the plan):\n%2").arg(seed).arg(failures.join(QLatin1Char('\n')))));
    }

    // the fixed seeds are no use unless some switches complete and some stop
    void testRandomisedScenariosCoverBothOutcomes()
    {
        if (preferredMode() != Vfs::MacFileProvider || qEnvironmentVariableIsSet("OWNCLOUD_FPSWITCH_SEED")) {
            QSKIP("the randomised scenarios did not all run");
        }
        qInfo() << "randomised switches: completed" << RandomisedSwitchScenario::completedSwitches << "stopped" << RandomisedSwitchScenario::abortedSwitches
                << "files reported as local-only" << RandomisedSwitchScenario::reportedLocalOnlyFiles << "edits nobody could know of"
                << RandomisedSwitchScenario::toleratedLateEdits << "conflict reports tolerated (lenient run)" << RandomisedSwitchScenario::toleratedConflictReports;
        QVERIFY(RandomisedSwitchScenario::completedSwitches > 0);
        QVERIFY(RandomisedSwitchScenario::abortedSwitches > 0);
    }

    // ------------------------------------------------------------------------------------------------------------------------
    // the safeguards of the final syncs, one by one, with the real scheduler

private:
    // A connected account with one space and its classic folder, whose first sync is over
    struct RealAccount
    {
        AccountStateRaii state{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        QTemporaryDir root = TestUtils::createTempDir();
        Folder *folder = nullptr;
        FakeAM *am = nullptr;
        std::shared_ptr<ServerFaults> faults = std::make_shared<ServerFaults>();
        QString spaceId;
        QMetaObject::Connection popups;
        ~RealAccount() { QObject::disconnect(popups); }
    };

    void makeRealAccount(RealAccount &real, const QString &spaceId)
    {
        FolderMan *folderMan = TestUtils::folderMan();
        QVERIFY(real.root.isValid());
        real.spaceId = spaceId;
        real.popups = suppressSyncResultPopups(folderMan);
        real.state = connectedAccountWithSpaces({spaceId}, real.faults);
        Account *account = real.state->account();
        real.am = dynamic_cast<FakeAM *>(account->accessManager());
        QVERIFY(real.am);
        real.am->currentRemoteState().mkdir(spaceId);
        account->setDefaultSyncRoot(real.root.path());
        Q_EMIT account->credentialsFetched();
        QTRY_VERIFY_WITH_TIMEOUT(real.state->readyForSync(), 10s);
        QTRY_VERIFY(account->spacesManager()->isReady());
        folderMan->setUpInitialSyncFolders(real.state.get(), false);
        QTRY_VERIFY(folderMan->folder(account->uuid(), spaceId));
        real.folder = folderMan->folder(account->uuid(), spaceId);
        QTRY_VERIFY(real.folder->isReady());
        QTRY_VERIFY_WITH_TIMEOUT(!real.folder->isSyncRunning() && real.folder->syncResult().status() == SyncResult::Success, 20s);
        // no follow-up is on its way
        QTest::qWait(300);
        QVERIFY(!real.folder->isSyncRunning());
    }

    // a file as the user saved it some time ago: the content is one character repeated, which the fake server can store
    static void saveAnOldFile(const QString &path, int size, char content)
    {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(QByteArray(size, content)), qint64(size));
        QVERIFY(file.flush());
        QVERIFY(file.setFileTime(QDateTime::currentDateTimeUtc().addSecs(-3600), QFileDevice::FileModificationTime));
    }

    static bool isOnServer(const RealAccount &real, const QString &path, int size, char content)
    {
        const FileInfo *file = real.am->currentRemoteState().find(real.spaceId + QLatin1Char('/') + path);
        return file && !file->isDir && file->contentSize == quint64(size) && file->contentChar == content;
    }

private Q_SLOTS:
    void testRealFinalSyncFindsAnEditNobodyReported()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        FolderMan *folderMan = TestUtils::folderMan();
        folderMan->setAccountReadyForSyncCheckForTesting({});
        auto restoreCheck = qScopeGuard([folderMan] { folderMan->setAccountReadyForSyncCheckForTesting([](AccountState *) { return true; }); });
        RealAccount real;
        makeRealAccount(real, QStringLiteral("space-real"));
        if (QTest::currentTestFailed()) {
            return;
        }
        // The user saved a file, and nothing told the client: the event got lost, or the folder watcher batches it still. The
        // folder knows nothing of it, only a sync that looks at every local file finds it.
        saveAnOldFile(real.folder->path() + QStringLiteral("unreported.txt"), 37, 'q');
        auto outcome = requestSwitchToFileProvider(real.state.get());
        QTRY_COMPARE_WITH_TIMEOUT(outcome->doneCount, 1, 20s);
        QVERIFY2(outcome->result.error.isEmpty(), qPrintable(outcome->result.error));
        QVERIFY(isOnServer(real, QStringLiteral("unreported.txt"), 37, 'q'));
        QCOMPARE(TestUtils::folderMan()->folder(real.state->account()->uuid(), QStringLiteral("space-real"))->definition().virtualFilesMode(), Vfs::MacFileProvider);
    }

    // A re-run that reads the database for the folder (nothing forces full local discovery for it), and so can't see every local
    // file, doesn't end the final sync.
    void testRealDecidingSyncLooksAtEveryLocalFile()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        FolderMan *folderMan = TestUtils::folderMan();
        folderMan->setAccountReadyForSyncCheckForTesting({});
        auto restoreCheck = qScopeGuard([folderMan] { folderMan->setAccountReadyForSyncCheckForTesting([](AccountState *) { return true; }); });
        RealAccount real;
        makeRealAccount(real, QStringLiteral("space-real"));
        if (QTest::currentTestFailed()) {
            return;
        }
        Folder *folder = real.folder;
        // a directory the folder has synchronized: a run that reads the database doesn't look into it, unless it is told of a change there
        QVERIFY(QDir().mkpath(folder->path() + QStringLiteral("sub")));
        saveAnOldFile(folder->path() + QStringLiteral("sub/known.txt"), 29, 'k');
        TestUtils::folderMan()->forceFolderSync(folder);
        QTRY_VERIFY_WITH_TIMEOUT(isOnServer(real, QStringLiteral("sub/known.txt"), 29, 'k') && !folder->isSyncRunning(), 20s);
        QTest::qWait(300);
        QVERIFY(!folder->isSyncRunning());

        QList<LocalDiscoveryStyle> styles;
        // When the final sync has looked at the files: the watcher reports one file the user saved (the folder is queued again,
        // and its next sync takes only what was reported from the database's point of view), and another one that nobody
        // reports (as FSEvents sometimes fails to) appears in the directory.
        bool injected = false;
        QObject::connect(folder->syncEngine(), &SyncEngine::finished, folder, [&] {
            styles.append(folder->syncEngine()->lastLocalDiscoveryStyle());
            if (injected) {
                return;
            }
            injected = true;
            saveAnOldFile(folder->path() + QStringLiteral("reported.txt"), 31, 'r');
            folder->slotWatchedPathsChanged({folder->path() + QStringLiteral("reported.txt")}, Folder::ChangeReason::Other);
            saveAnOldFile(folder->path() + QStringLiteral("sub/unreported.txt"), 33, 'u');
        });

        auto outcome = requestSwitchToFileProvider(real.state.get());
        QTRY_COMPARE_WITH_TIMEOUT(outcome->doneCount, 1, 30s);
        QVERIFY2(outcome->result.error.isEmpty(), qPrintable(outcome->result.error));
        // the run after the first one read the database, which is the case this is about
        QVERIFY(styles.contains(LocalDiscoveryStyle::DatabaseAndFilesystem));
        QVERIFY(isOnServer(real, QStringLiteral("reported.txt"), 31, 'r'));
        QVERIFY(isOnServer(real, QStringLiteral("sub/unreported.txt"), 33, 'u'));
    }

    // a Problem made of an item that failed is not one the switch accepts
    void testRealUploadThatFailsStopsTheSwitch()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        FolderMan *folderMan = TestUtils::folderMan();
        folderMan->setAccountReadyForSyncCheckForTesting({});
        auto restoreCheck = qScopeGuard([folderMan] { folderMan->setAccountReadyForSyncCheckForTesting([](AccountState *) { return true; }); });
        RealAccount real;
        makeRealAccount(real, QStringLiteral("space-real"));
        if (QTest::currentTestFailed()) {
            return;
        }
        // The server refuses the file (precondition failed): the folder's sync ends with a Problem, as it does for a conflict copy
        // or an ignored file, which the switch accepts. This one is a file that was not uploaded, though.
        real.faults->rejectionCode = 412;
        real.faults->rejectedUploads.insert(QStringLiteral("space-real/refused.txt"));
        saveAnOldFile(real.folder->path() + QStringLiteral("refused.txt"), 21, 'z');
        const QString journal = real.folder->definition().absoluteJournalPath();
        auto outcome = requestSwitchToFileProvider(real.state.get());
        QTRY_COMPARE_WITH_TIMEOUT(outcome->doneCount, 1, 30s);
        QVERIFY(!outcome->result.error.isEmpty());
        QVERIFY(!isOnServer(real, QStringLiteral("refused.txt"), 21, 'z'));
        QCOMPARE(folderMan->folder(real.state->account()->uuid(), QStringLiteral("space-real")), real.folder);
        QVERIFY(QFileInfo::exists(journal));
        QVERIFY(!folderMan->accountUsesFileProvider(real.state->account()->uuid()));
        QCOMPARE(readFile(real.folder->path() + QStringLiteral("refused.txt")), QByteArray(21, 'z'));
    }

    // The final sync finds a conflict: the server's version replaces the file, and what the user saved is kept in a conflict copy
    // next to it, which exists only in the folder that is no longer synchronized. That copy is what the user has to be told of
    // (the list of the files that exist only there), not the file that now has the server's content.
    void testConflictOfTheFinalSyncIsReported()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        FolderMan *folderMan = TestUtils::folderMan();
        folderMan->setAccountReadyForSyncCheckForTesting({});
        auto restoreCheck = qScopeGuard([folderMan] { folderMan->setAccountReadyForSyncCheckForTesting([](AccountState *) { return true; }); });
        RealAccount real;
        makeRealAccount(real, QStringLiteral("space-real"));
        if (QTest::currentTestFailed()) {
            return;
        }
        const QString classicPath = real.folder->cleanPath();
        // a file both sides have
        saveAnOldFile(real.folder->path() + QStringLiteral("doc.txt"), 40, 'a');
        folderMan->forceFolderSync(real.folder);
        QTRY_VERIFY_WITH_TIMEOUT(isOnServer(real, QStringLiteral("doc.txt"), 40, 'a') && !real.folder->isSyncRunning(), 20s);
        QTest::qWait(300);
        // and both change it
        saveAnOldFile(real.folder->path() + QStringLiteral("doc.txt"), 41, 'b');
        real.am->currentRemoteState().setContents(real.spaceId + QStringLiteral("/doc.txt"), quint64(42), 'c');

        auto outcome = requestSwitchToFileProvider(real.state.get());
        QTRY_COMPARE_WITH_TIMEOUT(outcome->doneCount, 1, 30s);
        QVERIFY2(outcome->result.error.isEmpty(), qPrintable(outcome->result.error));
        // nothing is lost: the server's version, and the user's in a copy
        QCOMPARE(readFile(classicPath + QStringLiteral("/doc.txt")), QByteArray(42, 'c'));
        const QStringList copies = QDir(classicPath).entryList({QStringLiteral("doc (conflicted copy*).txt")});
        QCOMPARE(copies.size(), 1);
        QCOMPARE(readFile(classicPath + QLatin1Char('/') + copies.first()), QByteArray(41, 'b'));

        const QString copy = QDir::toNativeSeparators(classicPath + QLatin1Char('/') + copies.first());
        const QString original = QDir::toNativeSeparators(classicPath + QStringLiteral("/doc.txt"));
        const auto &reported = outcome->result.localOnlyFiles;
        QVERIFY2(reported.contains(copy) && !reported.contains(original), qPrintable(reported.join(QLatin1Char(','))));
    }

    // ------------------------------------------------------------------------------------------------------------------------
    // the way back, at random

    void testFileProviderToClassicRandomised_data()
    {
        QTest::addColumn<quint32>("seed");
        for (quint32 seed = 1; seed <= 12; ++seed) {
            QTest::addRow("seed %u", seed) << seed;
        }
    }

    // Spaces that had a File Provider folder get a classic one, the others stay unsynced; nothing of the File Provider is left, and
    // another account's folders are not touched.
    void testFileProviderToClassicRandomised()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        QFETCH(quint32, seed);
        QRandomGenerator rng(seed);
        FolderMan *folderMan = TestUtils::folderMan();
        auto root = TestUtils::createTempDir();
        auto otherRoot = TestUtils::createTempDir();
        QVERIFY(root.isValid() && otherRoot.isValid());

        QStringList spaceIds;
        const int spaceCount = 1 + int(rng.bounded(4));
        for (int i = 0; i < spaceCount; ++i) {
            spaceIds.append(QStringLiteral("space-%1").arg(i));
        }
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeFileProviderAccount(accountState, root.path(), spaceIds);
        AccountStateRaii otherState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeFileProviderAccount(otherState, otherRoot.path(), {QStringLiteral("other-space")});
        if (QTest::currentTestFailed()) {
            return;
        }
        Account *account = accountState->account();
        Account *otherAccount = otherState->account();

        // the user syncs some of the spaces only
        QStringList kept;
        for (const auto &spaceId : std::as_const(spaceIds)) {
            if (rng.bounded(100) < 60) {
                kept.append(spaceId);
            } else {
                folderMan->removeFolderFromGui(folderMan->folder(account->uuid(), spaceId));
            }
        }
        const QString itemsDb = accountDataDir(account->uuid()) + QStringLiteral("items.db");
        QStringList stubs;
        for (Folder *f : folderMan->foldersForAccount(account->uuid())) {
            stubs.append(f->definition().localPath());
        }
        QCOMPARE(stubs.size(), kept.size());
        Folder *otherFolder = folderMan->folder(otherAccount->uuid(), QStringLiteral("other-space"));
        QVERIFY(otherFolder);
        const QString otherStub = otherFolder->definition().localPath();
        const QString otherItemsDb = accountDataDir(otherAccount->uuid()) + QStringLiteral("items.db");
        QVERIFY(QFileInfo::exists(otherItemsDb));

        QSignalSpy unsynced(folderMan, &FolderMan::unsyncedSpaceCountChanged);
        const auto result = folderMan->switchAccountToClassic(accountState.get());
        QVERIFY2(result.error.isEmpty(), qPrintable(result.error));
        QVERIFY(result.failedSpaces.isEmpty());

        // exactly the spaces that were synced have a classic folder
        QCOMPARE(folderMan->foldersForAccount(account->uuid()).size(), kept.size());
        for (const auto &spaceId : std::as_const(spaceIds)) {
            Folder *folder = folderMan->folder(account->uuid(), spaceId);
            if (kept.contains(spaceId)) {
                QVERIFY2(folder, qPrintable(spaceId));
                QCOMPARE(folder->definition().virtualFilesMode(), Vfs::Off);
                QVERIFY2(folder->path().startsWith(canonical(root.path()) + QLatin1Char('/')), qPrintable(folder->path()));
            } else {
                QVERIFY2(!folder, qPrintable(spaceId));
                QVERIFY(!QFileInfo::exists(root.path() + QLatin1Char('/') + spaceId));
            }
        }
        QVERIFY(!unsynced.isEmpty());
        QCOMPARE(unsynced.last().at(0).toUuid(), account->uuid());
        QCOMPARE(unsynced.last().at(1).toInt(), spaceCount - int(kept.size()));
        QCOMPARE(unsynced.last().at(2).toInt(), spaceCount);
        QVERIFY(!accountFlag(account).isValid());
        QVERIFY(!folderMan->accountUsesFileProvider(account->uuid()));
        verifyNoMixedAccount(account, Vfs::Off);
        QCOMPARE(savedDefinitions(account).size(), kept.size());

        // nothing of the File Provider is left
        for (const auto &stub : std::as_const(stubs)) {
            QVERIFY2(!QFileInfo::exists(stub), qPrintable(stub));
        }
        QVERIFY(stubDirectories(account->uuid()).isEmpty());
        for (const auto &suffix : {QString(), QStringLiteral("-wal"), QStringLiteral("-shm")}) {
            QVERIFY2(!QFileInfo::exists(itemsDb + suffix), qPrintable(itemsDb + suffix));
        }
        QVERIFY(!QFileInfo::exists(domainRoot(account->uuid())));

        // the other account is a File Provider account still, with everything it had
        QCOMPARE(folderMan->folder(otherAccount->uuid(), QStringLiteral("other-space")), otherFolder);
        QVERIFY(QFileInfo::exists(otherStub));
        QVERIFY(QFileInfo::exists(otherItemsDb));
        QVERIFY(QFileInfo(domainRoot(otherAccount->uuid())).isDir());
        QVERIFY(folderMan->accountUsesFileProvider(otherAccount->uuid()));
        verifyNoMixedAccount(otherAccount, Vfs::MacFileProvider);
    }

    // ------------------------------------------------------------------------------------------------------------------------
    // a build without the File Provider

    void testBuildWithoutTheFileProviderLeavesClassicAccountsAlone()
    {
        if (preferredMode() == Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is available in this build");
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
        QSignalSpy started(folders.value(QStringLiteral("space-a")), &Folder::syncStarted);

        // nothing is offered, and a request is refused before anything is done
        QCOMPARE(folderMan->virtualFilesSwitch(account->uuid()), FolderMan::VirtualFilesSwitch::None);
        QVERIFY(!folderMan->switchAccountToClassic(accountState.get()).error.isEmpty());
        const auto outcome = requestSwitchToFileProvider(accountState.get());
        QCOMPARE(outcome->doneCount, 0);
        QTRY_COMPARE(outcome->doneCount, 1);
        QVERIFY(!outcome->result.error.isEmpty());
        QVERIFY(!folderMan->isSwitchingToFileProvider(account->uuid()));
        // no final sync was queued
        QTest::qWait(3 * FolderMan::fileProviderSwitchQuietPeriod.count());
        QVERIFY(started.isEmpty());
        verifyUnchangedClassicAccount(account, folders, journals);
    }

    // what the account's "virtual files" button shows follows the switch: offered, waiting for the final syncs (cancel), done
    void testSwitchOfferFollowsThePendingSwitch()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        FolderMan *folderMan = TestUtils::folderMan();
        auto root = TestUtils::createTempDir();
        QVERIFY(root.isValid());
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeClassicAccount(accountState, root.path(), {QStringLiteral("space-a")});
        auto otherState = createDummyAccount();
        if (QTest::currentTestFailed()) {
            return;
        }
        const QUuid id = accountState->account()->uuid();
        const QUuid otherId = otherState->account()->uuid();
        QCOMPARE(folderMan->virtualFilesSwitch(id), FolderMan::VirtualFilesSwitch::ToFileProvider);
        QVERIFY(!folderMan->isSwitchingToFileProvider(id));

        // waiting: the offer is the same, and the button cancels
        auto outcome = requestSwitchToFileProvider(accountState.get());
        QVERIFY(folderMan->isSwitchingToFileProvider(id));
        QCOMPARE(folderMan->virtualFilesSwitch(id), FolderMan::VirtualFilesSwitch::ToFileProvider);
        // only this account
        QVERIFY(!folderMan->isSwitchingToFileProvider(otherId));
        folderMan->cancelSwitchToFileProvider(id);
        QVERIFY(!folderMan->isSwitchingToFileProvider(id));
        QTRY_COMPARE(outcome->doneCount, 1);
        QVERIFY(!outcome->result.error.isEmpty());
        QCOMPARE(folderMan->virtualFilesSwitch(id), FolderMan::VirtualFilesSwitch::ToFileProvider);
        // cancelling what isn't pending is nothing
        folderMan->cancelSwitchToFileProvider(id);
        QCOMPARE(outcome->doneCount, 1);

        // done: the way back is offered
        FolderMan::VirtualFilesSwitchResult result;
        switchToFileProvider(accountState.get(), result);
        if (QTest::currentTestFailed()) {
            return;
        }
        QVERIFY2(result.error.isEmpty(), qPrintable(result.error));
        QVERIFY(!folderMan->isSwitchingToFileProvider(id));
        QCOMPARE(folderMan->virtualFilesSwitch(id), FolderMan::VirtualFilesSwitch::ToClassic);
        QCOMPARE(folderMan->virtualFilesSwitch(otherId), FolderMan::VirtualFilesSwitch::ToFileProvider);
    }

    // a folder that is added while the final syncs run has had none: nothing is switched
    void testStoppedWhenAFolderIsAddedDuringTheFinalSyncs()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        FolderMan *folderMan = TestUtils::folderMan();
        auto root = TestUtils::createTempDir();
        auto extraDir = TestUtils::createTempDir();
        QVERIFY(root.isValid() && extraDir.isValid());
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeClassicAccount(accountState, root.path(), {QStringLiteral("space-a")});
        if (QTest::currentTestFailed()) {
            return;
        }
        Account *account = accountState->account();
        QHash<QString, Folder *> folders;
        QStringList journals;
        snapshot(account, folders, journals);

        auto outcome = requestSwitchToFileProvider(accountState.get());
        Folder *added = folderMan->addFolder(accountState.get(), TestUtils::createDummyFolderDefinition(account, extraDir.path()));
        QVERIFY(added);
        QTRY_VERIFY(added->isReady());
        playSync(folders.value(QStringLiteral("space-a")));
        QTRY_COMPARE(outcome->doneCount, 1);
        QVERIFY(!outcome->result.error.isEmpty());
        QVERIFY(!folderMan->accountUsesFileProvider(account->uuid()));
        QVERIFY(!accountFlag(account).isValid());
        QCOMPARE(folderMan->folder(account->uuid(), QStringLiteral("space-a")), folders.value(QStringLiteral("space-a")));
        QVERIFY(QFileInfo::exists(journals.first()));
        QVERIFY(stubDirectories(account->uuid()).isEmpty());
        folderMan->removeFolderFromGui(added);
    }
};

QTEST_GUILESS_MAIN(TestFileProviderModeSwitch)
#include "testfileprovidermodeswitch.moc"
