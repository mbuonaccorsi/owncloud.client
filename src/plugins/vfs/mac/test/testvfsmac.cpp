// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "backendservice.h"
#include "domaincontroller.h"
#include "fileproviderhost.h"
#include "fptypes.h"
#include "itemstore.h"
#include "spaceservice.h"
#include "vfs_mac.h"

#include "common/fileproviderpreserveddata.h"
#include "configfile.h"

#include "testutils/syncenginetestutils.h"
#include "testutils/testutils.h"

#include <QtTest>

#include <memory>

using namespace OCC;
using namespace OCC::FileProvider;

namespace {

const char testRootEnv[] = "OWNCLOUD_FILEPROVIDER_TEST_ROOT";

// Implements every pure virtual of the contracts: fails to compile when one can't be implemented.
// hello, currentSyncAnchor, enumerateChanges and materializedItemsChanged are final in SpaceService.
class FakeSpaceService : public SpaceService
{
public:
    using SpaceService::SpaceService;

    void itemForIdentifier(const QString &, ItemCompletion completion) override { completion({ErrorCode::NoSuchItem, {}, {}}, {}); }
    void enumerateItems(const QString &, const QByteArray &, EnumerateItemsCompletion completion) override { completion({}, {}, {}); }
    void fetchContents(const QString &, const QByteArray &, int, const QString &, ItemCompletion completion) override { completion({}, {}); }
    void createItem(const Item &, quint64, int, quint64, const QString &, WriteCompletion completion) override { completion({}, {}, 0, false); }
    void modifyItem(const Item &, const ItemVersion &, quint64, int, quint64, const QString &, WriteCompletion completion) override
    {
        completion({}, {}, 0, false);
    }
    void deleteItem(const QString &, const ItemVersion &, quint64, ErrorCompletion completion) override { completion({}); }
    void cancelTransfer(const QString &) override { }
    void performAction(const QString &, const QStringList &, ErrorCompletion completion) override { completion({}); }

    void start(std::function<void(const Error &, const Item &)> completion) override { completion({}, {}); }
    void stop() override { }
    void requestScan() override { Q_EMIT scanFinished({}); }
    void setHostState(Vfs::HostState) override { }
    QString spaceId() const override { return QStringLiteral("space"); }
};

class FakeHost : public FileProviderHost
{
public:
    using FileProviderHost::FileProviderHost;

    void addDomain(const QString &, std::function<void(const QString &)> completion) override { completion({}); }
    void removeDomain(RemovalMode, std::function<void(const QString &, const QString &)> completion) override { completion({}, {}); }
    void domainRootPath(std::function<void(const QString &error, const QString &path)> completion) override
    {
        completion({}, QStringLiteral("/domain/root"));
    }
    void connectBackend(BackendService *) override { Q_EMIT backendConnected(); }
    void signalEnumerator(const QString &) override { }
    void evictItem(const QString &, std::function<void(const Error &)> completion) override { completion({}); }
    void requestDownload(const QString &) override { }
    void disconnectDomain(const QString &, bool) override { }
    void reconnectDomain() override { }
    void signalErrorResolved(ErrorCode) override { }
    void reportTransferProgress(const QString &, qint64, qint64) override { }
    void requestExtensionTermination(const QString &) override { }
};

VfsSetupParams setupParams(Account *account, const QString &displayName, const QString &spaceId = QStringLiteral("space-id"))
{
    VfsSetupParams params(account, QUrl(QStringLiteral("http://localhost/dav/spaces/space")), nullptr);
    params.filesystemPath = QStringLiteral("/stub/path/");
    params.remotePath = QStringLiteral("/");
    params.folderId = QByteArrayLiteral("folder-id");
    params.spaceId = spaceId;
    params.folderDisplayName = displayName;
    return params;
}

/// A host recording its calls, whose completions run at once or, when deferred, on release().
class RecordingHost : public FileProviderHost
{
public:
    using FileProviderHost::FileProviderHost;

    void addDomain(const QString &, std::function<void(const QString &)> completion) override
    {
        calls.append(QStringLiteral("addDomain"));
        run([this, completion] { completion(addDomainError); });
    }
    void removeDomain(RemovalMode, std::function<void(const QString &, const QString &)> completion) override
    {
        calls.append(QStringLiteral("removeDomain"));
        run([this, completion] { completion({}, preservedPath); });
    }
    void domainRootPath(std::function<void(const QString &error, const QString &path)> completion) override
    {
        calls.append(QStringLiteral("domainRootPath"));
        run([completion] { completion({}, QStringLiteral("/domain/root/")); });
    }
    void domainUserEnabled(std::function<void(const QString &error, bool enabled)> completion) override
    {
        calls.append(QStringLiteral("domainUserEnabled"));
        run([this, completion] { completion({}, userEnabled); });
    }
    void openProviderSettings() override { calls.append(QStringLiteral("openProviderSettings")); }
    void connectBackend(BackendService *backend) override
    {
        calls.append(backend ? QStringLiteral("connectBackend") : QStringLiteral("connectBackend(nullptr)"));
        if (backend) {
            Q_EMIT backendConnected();
        }
    }
    void signalEnumerator(const QString &) override { }
    void evictItem(const QString &, std::function<void(const Error &)> completion) override { completion({}); }
    void requestDownload(const QString &) override { }
    void disconnectDomain(const QString &, bool) override { calls.append(QStringLiteral("disconnectDomain")); }
    void reconnectDomain() override { calls.append(QStringLiteral("reconnectDomain")); }
    void signalErrorResolved(ErrorCode) override { calls.append(QStringLiteral("signalErrorResolved")); }
    void reportTransferProgress(const QString &, qint64, qint64) override { }
    void requestExtensionTermination(const QString &) override { }

    void release()
    {
        while (!pending.isEmpty()) {
            pending.takeFirst()();
        }
    }

    bool deferred = false;
    QString addDomainError;
    /// where removeDomain() says the unsynced data went
    QString preservedPath;
    bool userEnabled = true;
    QStringList calls;
    QList<std::function<void()>> pending;

private:
    void run(std::function<void()> completion)
    {
        if (deferred) {
            pending.append(std::move(completion));
        } else {
            completion();
        }
    }
};

/// The Space of a SpaceRow, recording what reaches it.
class RecordingSpaceService : public FakeSpaceService
{
public:
    RecordingSpaceService(const SpaceRow &row, QObject *parent)
        : FakeSpaceService(parent)
        , row(row)
    {
    }

    void start(std::function<void(const Error &, const Item &)> completion) override
    {
        calls.append(QStringLiteral("start"));
        Item root;
        root.id = QStringLiteral("root-") + row.spaceId;
        root.parentId = rootContainerId();
        root.name = row.folderName;
        root.isDir = true;
        completion({}, root);
    }
    void stop() override { calls.append(QStringLiteral("stop")); }
    void requestScan() override { calls.append(QStringLiteral("requestScan")); }
    void setHostState(Vfs::HostState state) override { hostStates.append(state); }
    QString spaceId() const override { return row.spaceId; }

    SpaceRow row;
    QStringList calls;
    QList<Vfs::HostState> hostStates;
};

}

class TestVfsMac : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void cleanup()
    {
        qunsetenv(testRootEnv);
        DomainController::setHostFactory({});
        DomainController::setSpaceServiceFactory({});
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }

    void testModeString()
    {
        QCOMPARE(Utility::enumToString(Vfs::MacFileProvider), QStringLiteral("macfileprovider"));
        QCOMPARE(Vfs::modeFromString(QStringLiteral("macfileprovider")), Vfs::MacFileProvider);
        QCOMPARE(Vfs::modeFromString(Utility::enumToString(Vfs::MacFileProvider)), Vfs::MacFileProvider);
        // the existing strings are unchanged
        QCOMPARE(Vfs::modeFromString(QStringLiteral("off")), Vfs::Off);
        QCOMPARE(Vfs::modeFromString(QStringLiteral("wincfapi")), Vfs::WindowsCfApi);
    }

    void testPluginLoads()
    {
        const auto &manager = VfsPluginManager::instance();
        QVERIFY(manager.isVfsPluginAvailable(Vfs::MacFileProvider));

        std::unique_ptr<Vfs> vfs(manager.createVfsFromPlugin(Vfs::MacFileProvider, nullptr));
        QVERIFY(vfs);
        QCOMPARE(vfs->mode(), Vfs::MacFileProvider);
        QVERIFY(!vfs->usesSyncEngine());
        QVERIFY(!vfs->socketApiPinStateActionsShown());
        QVERIFY(vfs->filesystemRoot().isEmpty());
    }

    void testModeSelection()
    {
        const auto &manager = VfsPluginManager::instance();
        // the existing default is unchanged on macOS; only new folders may get the File Provider
        QCOMPARE(manager.bestAvailableVfsMode(), Vfs::Off);
        QCOMPARE(manager.preferredVfsModeForNewFolders(), Vfs::MacFileProvider);
    }

    void testDefaultsOfOtherPlugins()
    {
        std::unique_ptr<Vfs> vfs(VfsPluginManager::instance().createVfsFromPlugin(Vfs::Off, nullptr));
        QVERIFY(vfs);
        QVERIFY(vfs->usesSyncEngine());
        QVERIFY(vfs->filesystemRoot().isEmpty());

        auto accountState = createDummyAccount();
        vfs->start(setupParams(accountState->account(), QStringLiteral("Personal")));
        QCOMPARE(vfs->filesystemRoot(), QStringLiteral("/stub/path/"));
        vfs->setHostState(Vfs::HostState::Paused);
    }

    void testStartWithTestRoot()
    {
        auto dir = TestUtils::createTempDir();
        qputenv(testRootEnv, dir.path().toUtf8());
        auto accountState = createDummyAccount();
        Account *account = accountState->account();

        VfsMac vfs;
        QSignalSpy started(&vfs, &Vfs::started);
        QSignalSpy error(&vfs, &Vfs::error);
        vfs.start(setupParams(account, QStringLiteral("Personal")));

        QCOMPARE(started.count(), 1);
        QCOMPARE(error.count(), 0);
        const QString domainRoot = QDir(dir.path()).filePath(account->uuid().toString(QUuid::WithoutBraces));
        const QString expected = domainRoot + QStringLiteral("/Personal/");
        QCOMPARE(vfs.filesystemRoot(), expected);
        // the loopback host plays the domain; the Space's folder in it is the system's to create, from the root listing
        QVERIFY(QFileInfo(domainRoot).isDir());
        QVERIFY(!QFileInfo::exists(expected));
        // not the folder's local (stub) path
        QVERIFY(vfs.filesystemRoot() != vfs.params().filesystemPath);
    }

    void testTestRootLayoutPerSpace()
    {
        auto dir = TestUtils::createTempDir();
        // a trailing slash in the env var must not double up
        qputenv(testRootEnv, (dir.path() + QLatin1Char('/')).toUtf8());
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        const QString uuid = account->uuid().toString(QUuid::WithoutBraces);
        QVERIFY(!uuid.contains(QLatin1Char('{')));

        VfsMac personal;
        VfsMac project;
        personal.start(setupParams(account, QStringLiteral("Personal"), QStringLiteral("space-personal")));
        project.start(setupParams(account, QStringLiteral("Project X"), QStringLiteral("space-project")));
        QCOMPARE(personal.filesystemRoot(), QDir(dir.path()).filePath(uuid + QStringLiteral("/Personal/")));
        QCOMPARE(project.filesystemRoot(), QDir(dir.path()).filePath(uuid + QStringLiteral("/Project X/")));
        QVERIFY(personal.filesystemRoot().endsWith(QLatin1Char('/')));
        QVERIFY(!personal.filesystemRoot().endsWith(QStringLiteral("//")));
        QVERIFY(QFileInfo(QDir(dir.path()).filePath(uuid)).isDir());
        QVERIFY(!personal.usesSyncEngine());
        QVERIFY(!personal.socketApiPinStateActionsShown());
    }

    void testFilesystemRootEmptyAfterFailedStart()
    {
        // an unusable test root (a file in the way) reports an error and leaves the root empty
        auto dir = TestUtils::createTempDir();
        QFile blocker(dir.path() + QStringLiteral("/blocker"));
        QVERIFY(blocker.open(QIODevice::WriteOnly));
        blocker.close();
        qputenv(testRootEnv, blocker.fileName().toUtf8());
        auto accountState = createDummyAccount();

        VfsMac vfs;
        QSignalSpy started(&vfs, &Vfs::started);
        QSignalSpy error(&vfs, &Vfs::error);
        vfs.start(setupParams(accountState->account(), QStringLiteral("Personal")));
        QCOMPARE(started.count(), 0);
        QCOMPARE(error.count(), 1);
        QVERIFY(vfs.filesystemRoot().isEmpty());
    }

    void testStartWithoutBackend()
    {
        auto accountState = createDummyAccount();

        VfsMac vfs;
        QSignalSpy started(&vfs, &Vfs::started);
        QSignalSpy error(&vfs, &Vfs::error);
        vfs.start(setupParams(accountState->account(), QStringLiteral("Personal")));

        QCOMPARE(started.count(), 0);
        QCOMPARE(error.count(), 1);
        QCOMPARE(error.first().first().toString(), QStringLiteral("File Provider backend not available in this build"));
        QVERIFY(vfs.filesystemRoot().isEmpty());
    }

    void testStartAttachesToTheAccountsDomain()
    {
        QPointer<RecordingHost> host;
        QHash<QString, QPointer<RecordingSpaceService>> services;
        DomainController::setHostFactory([&host](const QString &, QObject *parent) {
            host = new RecordingHost(parent);
            return host.data();
        });
        DomainController::setSpaceServiceFactory([&services](Account *, const SpaceRow &row, ItemStore *, FileProviderHost *, QObject *parent) {
            auto *service = new RecordingSpaceService(row, parent);
            services.insert(row.spaceId, service);
            return service;
        });
        auto accountState = createDummyAccount();
        Account *account = accountState->account();

        VfsMac personal;
        VfsMac project;
        QSignalSpy personalStarted(&personal, &Vfs::started);
        QSignalSpy projectStarted(&project, &Vfs::started);
        QVERIFY(personal.filesystemRoot().isEmpty());
        personal.start(setupParams(account, QStringLiteral("Personal"), QStringLiteral("space-a")));
        project.start(setupParams(account, QStringLiteral("Personal"), QStringLiteral("space-b")));
        QCOMPARE(personalStarted.count(), 1);
        QCOMPARE(projectStarted.count(), 1);
        // one domain for both, a folder each
        QCOMPARE(host->calls.count(QStringLiteral("addDomain")), 1);
        QCOMPARE(personal.filesystemRoot(), QStringLiteral("/domain/root/Personal/"));
        QCOMPARE(project.filesystemRoot(), QStringLiteral("/domain/root/Personal (2)/"));
        QCOMPARE(DomainController::forAccount(account)->host(), host.data());
        QCOMPARE(services.value(QStringLiteral("space-a"))->calls, QStringList({QStringLiteral("start"), QStringLiteral("requestScan")}));

        // each folder hears its own Space's backend state
        QSignalSpy personalState(&personal, &Vfs::backendStateChanged);
        QSignalSpy projectState(&project, &Vfs::backendStateChanged);
        Q_EMIT services.value(QStringLiteral("space-b"))->stateChanged(Vfs::BackendState::Busy, QStringLiteral("scanning"));
        QCOMPARE(personalState.count(), 0);
        QCOMPARE(projectState.count(), 1);
        QCOMPARE(projectState.first().first().value<Vfs::BackendState>(), Vfs::BackendState::Busy);
    }

    void testStopThenUnregister()
    {
        QPointer<RecordingHost> host;
        QPointer<RecordingSpaceService> service;
        DomainController::setHostFactory([&host](const QString &, QObject *parent) {
            host = new RecordingHost(parent);
            return host.data();
        });
        DomainController::setSpaceServiceFactory([&service](Account *, const SpaceRow &row, ItemStore *, FileProviderHost *, QObject *parent) {
            service = new RecordingSpaceService(row, parent);
            return service.data();
        });
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);

        VfsMac vfs;
        QSignalSpy started(&vfs, &Vfs::started);
        vfs.start(setupParams(account, QStringLiteral("Personal")));
        QCOMPARE(started.count(), 1);

        // Folder::wipeForRemoval(): stop() then unregisterFolder()
        vfs.stop();
        QCOMPARE(service->calls.last(), QStringLiteral("stop"));
        QCOMPARE(host->calls.count(QStringLiteral("removeDomain")), 0);
        vfs.unregisterFolder();
        QCOMPARE(host->calls.count(QStringLiteral("removeDomain")), 1);
        QVERIFY(!QFileInfo::exists(accountDataDir(account->uuid()) + QStringLiteral("items.db")));
        // and ~Folder() stops it again
        vfs.stop();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(!controller);
        QVERIFY(!service);
        QVERIFY(!host);
        // the user still sees where it was
        QCOMPARE(vfs.filesystemRoot(), QStringLiteral("/domain/root/Personal/"));
    }

    void testUnregisterAfterTheControllerShutDown()
    {
        QPointer<RecordingHost> host;
        DomainController::setHostFactory([&host](const QString &, QObject *parent) {
            host = new RecordingHost(parent);
            return host.data();
        });
        DomainController::setSpaceServiceFactory(
            [](Account *, const SpaceRow &row, ItemStore *, FileProviderHost *, QObject *parent) { return new RecordingSpaceService(row, parent); });
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        const QString itemsDb = accountDataDir(account->uuid()) + QStringLiteral("items.db");

        VfsMac personal;
        VfsMac project;
        personal.start(setupParams(account, QStringLiteral("Personal"), QStringLiteral("space-a")));
        project.start(setupParams(account, QStringLiteral("Project"), QStringLiteral("space-b")));
        QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit"));
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(!host);

        // the folders are removed after their controller shut down: the rows go all the same, and with the last one the domain
        personal.stop();
        personal.unregisterFolder();
        QVERIFY(QFileInfo::exists(itemsDb));
        project.stop();
        project.unregisterFolder();
        QVERIFY(host);
        QCOMPARE(host->calls.count(QStringLiteral("removeDomain")), 1);
        QVERIFY(!QFileInfo::exists(itemsDb));
        // a second unregister does nothing
        project.unregisterFolder();
        QCOMPARE(host->calls.count(QStringLiteral("removeDomain")), 1);
    }

    /// Pins need the Space: before start() nothing is known.
    void testPinStateBeforeStart()
    {
        VfsMac vfs;
        QVERIFY(!vfs.setPinState(QStringLiteral("docs"), PinState::AlwaysLocal));
        QVERIFY(!vfs.pinState(QStringLiteral("docs")));
        QCOMPARE(vfs.availability(QStringLiteral("docs")).error(), Vfs::AvailabilityError::NoSuchItem);
    }

    /// setPinState(), pinState() and availability() resolve the Space-relative path through the account's store (DomainController).
    void testPinStateByPath()
    {
        QPointer<RecordingHost> host;
        DomainController::setHostFactory([&host](const QString &, QObject *parent) {
            host = new RecordingHost(parent);
            return host.data();
        });
        DomainController::setSpaceServiceFactory([](Account *, const SpaceRow &row, ItemStore *, FileProviderHost *, QObject *parent) {
            return new RecordingSpaceService(row, parent);
        });
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        VfsMac vfs;
        QSignalSpy started(&vfs, &Vfs::started);
        vfs.start(setupParams(account, QStringLiteral("Personal")));
        QCOMPARE(started.count(), 1);

        auto *controller = qobject_cast<DomainController *>(vfs.domainController());
        QVERIFY(controller);
        ItemStore *store = controller->store();
        SpaceRow space = *store->space(QStringLiteral("space-id"));
        space.rootItemId = QStringLiteral("root");
        QVERIFY(store->upsertSpace(space));
        const auto row = [](const QString &id, const QString &parentId, const QString &name, bool isDir) {
            StoredItem item;
            item.id = id;
            item.spaceId = QStringLiteral("space-id");
            item.parentId = parentId;
            item.name = name;
            item.isDir = isDir;
            item.etag = id + QStringLiteral("-etag");
            return item;
        };
        QVERIFY(store->upsert(row(QStringLiteral("root"), rootContainerId(), QStringLiteral("Personal"), true)) > 0);
        QVERIFY(store->upsert(row(QStringLiteral("docs"), QStringLiteral("root"), QStringLiteral("docs"), true)) > 0);
        QVERIFY(store->upsert(row(QStringLiteral("a"), QStringLiteral("docs"), QStringLiteral("a.txt"), false)) > 0);
        QVERIFY(store->setMaterialized({QStringLiteral("root"), QStringLiteral("docs"), QStringLiteral("a")}));

        QVERIFY(vfs.setPinState(QStringLiteral("docs"), PinState::AlwaysLocal));
        QCOMPARE(store->item(QStringLiteral("docs"))->pin, PinState::AlwaysLocal);
        QCOMPARE(*vfs.pinState(QStringLiteral("docs/a.txt")), PinState::AlwaysLocal);
        QCOMPARE(*vfs.pinState(QString()), PinState::Unspecified);
        QCOMPARE(*vfs.availability(QStringLiteral("docs")), VfsItemAvailability::AlwaysLocal);
        QCOMPARE(*vfs.availability(QString()), VfsItemAvailability::AllHydrated);
        // unknown paths
        QVERIFY(!vfs.setPinState(QStringLiteral("docs/nothing"), PinState::AlwaysLocal));
        QVERIFY(!vfs.pinState(QStringLiteral("nothing")));
        QCOMPARE(vfs.availability(QStringLiteral("nothing")).error(), Vfs::AvailabilityError::NoSuchItem);
        // free up space: unpinned
        QVERIFY(vfs.setPinState(QStringLiteral("docs"), PinState::OnlineOnly));
        QCOMPARE(store->item(QStringLiteral("docs"))->pin, PinState::Inherited);
    }

    /// Removing the domain kept unsynced files: every VfsMac of the account still there says where, also the one whose removal it was,
    /// and the location is kept for the account (Vfs::lastPreservedUserDataLocation()).
    void testPreservedDataLocationIsForwarded()
    {
        QPointer<RecordingHost> host;
        DomainController::setHostFactory([&host](const QString &, QObject *parent) {
            host = new RecordingHost(parent);
            host->preservedPath = QStringLiteral("/preserved/here");
            return host.data();
        });
        DomainController::setSpaceServiceFactory([](Account *, const SpaceRow &row, ItemStore *, FileProviderHost *, QObject *parent) {
            return new RecordingSpaceService(row, parent);
        });
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        VfsMac personal;
        VfsMac project;
        QSignalSpy personalPreserved(&personal, &Vfs::preservedUserDataLocation);
        QSignalSpy projectPreserved(&project, &Vfs::preservedUserDataLocation);
        personal.start(setupParams(account, QStringLiteral("Personal"), QStringLiteral("space-a")));
        project.start(setupParams(account, QStringLiteral("Project"), QStringLiteral("space-b")));

        // the first folder goes while the other stays: the domain stays (its Space never had a root row here: nothing to drain)
        personal.stop();
        personal.unregisterFolder();
        QCOMPARE(host->calls.count(QStringLiteral("removeDomain")), 0);
        QCOMPARE(personalPreserved.count(), 0);

        // the last one: the domain goes, keeping unsynced files; both still here hear where, and it is kept after they are gone
        project.stop();
        project.unregisterFolder();
        QCOMPARE(host->calls.count(QStringLiteral("removeDomain")), 1);
        QCOMPARE(projectPreserved.count(), 1);
        QCOMPARE(projectPreserved.first().first().toString(), QStringLiteral("/preserved/here"));
        QCOMPARE(personalPreserved.count(), 1);
        QCOMPARE(project.lastPreservedUserDataLocation(), QStringLiteral("/preserved/here"));
        auto settings = ConfigFile::makeQSettings();
        QCOMPARE(FileProviderPreservedData::list(settings, account->uuid()).size(), 1);
        VfsMac other;
        QVERIFY(other.lastPreservedUserDataLocation().isEmpty());
        FileProviderPreservedData::dismissAll(settings, account->uuid());
        QVERIFY(project.lastPreservedUserDataLocation().isEmpty());
    }

    /// OCC::FileProviderPreservedData (src/common): a list per account of where removals kept unsynced files, for the GUI.
    void testPreservedDataList()
    {
        QTemporaryDir dir;
        QSettings settings(dir.filePath(QStringLiteral("settings.ini")), QSettings::IniFormat);
        const QUuid account = QUuid::createUuid();
        const QUuid other = QUuid::createUuid();
        QVERIFY(FileProviderPreservedData::list(settings, account).isEmpty());
        const QDateTime first = QDateTime::fromSecsSinceEpoch(1700000000, QTimeZone::UTC);
        const QDateTime second = QDateTime::fromSecsSinceEpoch(1700000100, QTimeZone::UTC);
        FileProviderPreservedData::add(settings, account, QStringLiteral("/a"), first);
        FileProviderPreservedData::add(settings, account, QStringLiteral("/b"), second);
        FileProviderPreservedData::add(settings, account, QString(), second);
        FileProviderPreservedData::add(settings, other, QStringLiteral("/other"), first);
        QCOMPARE(FileProviderPreservedData::list(settings, account),
            (QList<FileProviderPreservedData::Entry>{{QStringLiteral("/a"), first}, {QStringLiteral("/b"), second}}));
        // the same path again: moved to the end, with the new time
        const QDateTime third = QDateTime::fromSecsSinceEpoch(1700000200, QTimeZone::UTC);
        FileProviderPreservedData::add(settings, account, QStringLiteral("/a"), third);
        QCOMPARE(FileProviderPreservedData::list(settings, account),
            (QList<FileProviderPreservedData::Entry>{{QStringLiteral("/b"), second}, {QStringLiteral("/a"), third}}));
        // kept across a new settings object (a restart)
        settings.sync();
        QSettings reread(dir.filePath(QStringLiteral("settings.ini")), QSettings::IniFormat);
        QCOMPARE(FileProviderPreservedData::list(reread, account).size(), 2);
        FileProviderPreservedData::dismiss(reread, account, QStringLiteral("/b"));
        QCOMPARE(FileProviderPreservedData::list(reread, account), (QList<FileProviderPreservedData::Entry>{{QStringLiteral("/a"), third}}));
        FileProviderPreservedData::dismissAll(reread, account);
        QVERIFY(FileProviderPreservedData::list(reread, account).isEmpty());
        QVERIFY(!reread.contains(FileProviderPreservedData::key(account)));
        QCOMPARE(FileProviderPreservedData::list(reread, other).size(), 1);
        QCOMPARE(FileProviderPreservedData::key(account), QStringLiteral("FileProvider/%1/preservedUserData").arg(account.toString(QUuid::WithoutBraces)));
    }

    /// Every change of the list is announced (FileProviderPreservedData::notifier()): a removal often ends after the folders that
    /// asked for it are gone, and the GUI learns of it only so.
    void testPreservedDataChangesAreAnnounced()
    {
        QTemporaryDir dir;
        QSettings settings(dir.filePath(QStringLiteral("settings.ini")), QSettings::IniFormat);
        const QUuid account = QUuid::createUuid();
        QSignalSpy changed(FileProviderPreservedData::notifier(), &FileProviderPreservedDataNotifier::changed);
        FileProviderPreservedData::add(settings, account, QStringLiteral("/a"));
        FileProviderPreservedData::add(settings, account, QStringLiteral("/b"));
        FileProviderPreservedData::dismiss(settings, account, QStringLiteral("/a"));
        FileProviderPreservedData::dismissAll(settings, account);
        QCOMPARE(changed.count(), 4);
        for (const auto &args : std::as_const(changed)) {
            QCOMPARE(args.first().toUuid(), account);
        }
        // an empty path adds nothing
        FileProviderPreservedData::add(settings, account, QString());
        QCOMPARE(changed.count(), 4);
    }

    /// Evictions of "free up space" that fail reach the folder of their Space (Vfs::evictionsFailed()), until stop()
    void testEvictionsFailedAreForwarded()
    {
        DomainController::setHostFactory([](const QString &, QObject *parent) { return new RecordingHost(parent); });
        DomainController::setSpaceServiceFactory([](Account *, const SpaceRow &row, ItemStore *, FileProviderHost *, QObject *parent) {
            return new RecordingSpaceService(row, parent);
        });
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        VfsMac personal;
        VfsMac project;
        QSignalSpy personalFailed(&personal, &Vfs::evictionsFailed);
        QSignalSpy projectFailed(&project, &Vfs::evictionsFailed);
        personal.start(setupParams(account, QStringLiteral("Personal"), QStringLiteral("space-a")));
        project.start(setupParams(account, QStringLiteral("Project"), QStringLiteral("space-b")));
        auto *controller = DomainController::forAccount(account);

        Q_EMIT controller->evictionsFailed(QStringLiteral("space-b"), QStringLiteral("docs"), 2);
        QCOMPARE(personalFailed.count(), 0);
        QCOMPARE(projectFailed.count(), 1);
        QCOMPARE(projectFailed.first().at(0).toString(), QStringLiteral("docs"));
        QCOMPARE(projectFailed.first().at(1).toInt(), 2);

        project.stop();
        Q_EMIT controller->evictionsFailed(QStringLiteral("space-b"), QString(), 1);
        QCOMPARE(projectFailed.count(), 1);
        personal.stop();
        personal.unregisterFolder();
        project.unregisterFolder();
    }

    void testStopOvertakesStart()
    {
        QPointer<RecordingHost> host;
        DomainController::setHostFactory([&host](const QString &, QObject *parent) {
            host = new RecordingHost(parent);
            host->deferred = true;
            return host.data();
        });
        DomainController::setSpaceServiceFactory(
            [](Account *, const SpaceRow &row, ItemStore *, FileProviderHost *, QObject *parent) { return new RecordingSpaceService(row, parent); });
        auto accountState = createDummyAccount();

        VfsMac vfs;
        QSignalSpy started(&vfs, &Vfs::started);
        QSignalSpy error(&vfs, &Vfs::error);
        vfs.start(setupParams(accountState->account(), QStringLiteral("Personal")));
        QVERIFY(host);
        vfs.stop();
        host->release();
        // nothing is emitted for an overtaken start
        QCOMPARE(started.count(), 0);
        QCOMPARE(error.count(), 0);
        QVERIFY(vfs.filesystemRoot().isEmpty());

        // a new start works
        host->deferred = false;
        vfs.start(setupParams(accountState->account(), QStringLiteral("Personal")));
        QCOMPARE(started.count(), 1);
        QCOMPARE(vfs.filesystemRoot(), QStringLiteral("/domain/root/Personal/"));
    }

    void testStartError()
    {
        DomainController::setHostFactory([](const QString &, QObject *parent) {
            auto *host = new RecordingHost(parent);
            host->addDomainError = QStringLiteral("refused");
            return host;
        });
        auto accountState = createDummyAccount();

        VfsMac vfs;
        QSignalSpy started(&vfs, &Vfs::started);
        QSignalSpy error(&vfs, &Vfs::error);
        vfs.start(setupParams(accountState->account(), QStringLiteral("Personal")));
        QCOMPARE(started.count(), 0);
        QCOMPARE(error.count(), 1);
        QVERIFY(error.first().first().toString().contains(QStringLiteral("refused")));
        QVERIFY(vfs.filesystemRoot().isEmpty());
    }

    void testHostStateIsForwarded()
    {
        QPointer<RecordingHost> host;
        QPointer<RecordingSpaceService> service;
        DomainController::setHostFactory([&host](const QString &, QObject *parent) {
            host = new RecordingHost(parent);
            return host.data();
        });
        DomainController::setSpaceServiceFactory([&service](Account *, const SpaceRow &row, ItemStore *, FileProviderHost *, QObject *parent) {
            service = new RecordingSpaceService(row, parent);
            return service.data();
        });
        auto accountState = createDummyAccount();

        VfsMac vfs;
        // before start(): reaches the Space's backend when it is created
        vfs.setHostState(Vfs::HostState::Offline);
        vfs.start(setupParams(accountState->account(), QStringLiteral("Personal")));
        QCOMPARE(service->hostStates, QList<Vfs::HostState>({Vfs::HostState::Offline}));

        // (the domain setup reconnects once)
        QCOMPARE(host->calls.count(QStringLiteral("reconnectDomain")), 1);
        vfs.setHostState(Vfs::HostState::Online);
        QCOMPARE(service->hostStates.last(), Vfs::HostState::Online);
        QCOMPARE(host->calls.count(QStringLiteral("reconnectDomain")), 2);
        QCOMPARE(host->calls.count(QStringLiteral("signalErrorResolved")), 1);
    }

    void testOpenProviderSettings()
    {
        QPointer<RecordingHost> host;
        DomainController::setHostFactory([&host](const QString &, QObject *parent) {
            host = new RecordingHost(parent);
            return host.data();
        });
        DomainController::setSpaceServiceFactory(
            [](Account *, const SpaceRow &row, ItemStore *, FileProviderHost *, QObject *parent) { return new RecordingSpaceService(row, parent); });
        auto accountState = createDummyAccount();

        VfsMac vfs;
        // before start(): no domain to show, and none is created for it
        vfs.openProviderSettings();
        QVERIFY(!host);

        vfs.start(setupParams(accountState->account(), QStringLiteral("Personal")));
        QVERIFY(host);
        QVERIFY(!host->calls.contains(QStringLiteral("openProviderSettings")));
        vfs.openProviderSettings();
        QCOMPARE(host->calls.count(QStringLiteral("openProviderSettings")), 1);
        // through the Vfs interface, as the folder row calls it
        static_cast<Vfs &>(vfs).openProviderSettings();
        QCOMPARE(host->calls.count(QStringLiteral("openProviderSettings")), 2);
    }

    /// The user switched the domain off: the folder hears DisabledByUser with a message, then the remembered state once it is on again.
    void testDisabledByUserReachesTheFolder()
    {
        QPointer<RecordingHost> host;
        QPointer<RecordingSpaceService> service;
        DomainController::setHostFactory([&host](const QString &, QObject *parent) {
            host = new RecordingHost(parent);
            host->userEnabled = false;
            return host.data();
        });
        DomainController::setSpaceServiceFactory([&service](Account *, const SpaceRow &row, ItemStore *, FileProviderHost *, QObject *parent) {
            service = new RecordingSpaceService(row, parent);
            return service.data();
        });
        auto accountState = createDummyAccount();

        VfsMac vfs;
        QSignalSpy started(&vfs, &Vfs::started);
        QSignalSpy states(&vfs, &Vfs::backendStateChanged);
        QVERIFY(vfs.backendStateMessage().isEmpty());
        vfs.start(setupParams(accountState->account(), QStringLiteral("Personal")));
        // asked after addDomain, the folder starts all the same
        QCOMPARE(host->calls.mid(0, 3), QStringList({QStringLiteral("addDomain"), QStringLiteral("domainRootPath"), QStringLiteral("domainUserEnabled")}));
        QCOMPARE(started.count(), 1);
        QCOMPARE(states.count(), 1);
        QCOMPARE(states.first().first().value<Vfs::BackendState>(), Vfs::BackendState::DisabledByUser);
        QVERIFY(vfs.backendStateMessage().contains(QStringLiteral("System Settings")));
        // what Folder reads, without seeing this class
        QCOMPARE(vfs.property("backendStateMessage").toString(), vfs.backendStateMessage());

        // the Space's own reports wait
        Q_EMIT service->stateChanged(Vfs::BackendState::Error, QStringLiteral("broken"));
        QCOMPARE(states.count(), 1);
        // switched on
        host->userEnabled = true;
        Q_EMIT host->domainUserEnabledChanged(true);
        QCOMPARE(states.count(), 2);
        QCOMPARE(states.last().first().value<Vfs::BackendState>(), Vfs::BackendState::Error);
        QCOMPARE(vfs.backendStateMessage(), QStringLiteral("broken"));
        Q_EMIT service->stateChanged(Vfs::BackendState::Idle, {});
        QCOMPARE(states.last().first().value<Vfs::BackendState>(), Vfs::BackendState::Idle);
        QVERIFY(vfs.backendStateMessage().isEmpty());
    }

    /// After stop() the Space is detached: a host state pushed then doesn't reach the domain; the next start() passes it on.
    void testHostStateAfterStop()
    {
        QPointer<RecordingHost> host;
        QPointer<RecordingSpaceService> service;
        DomainController::setHostFactory([&host](const QString &, QObject *parent) {
            host = new RecordingHost(parent);
            return host.data();
        });
        DomainController::setSpaceServiceFactory([&service](Account *, const SpaceRow &row, ItemStore *, FileProviderHost *, QObject *parent) {
            service = new RecordingSpaceService(row, parent);
            return service.data();
        });
        auto accountState = createDummyAccount();

        VfsMac vfs;
        vfs.start(setupParams(accountState->account(), QStringLiteral("Personal")));
        vfs.stop();
        host->calls.clear();
        vfs.setHostState(Vfs::HostState::SignedOut);
        QCOMPARE(vfs.hostState(), Vfs::HostState::SignedOut);
        QVERIFY(!host->calls.contains(QStringLiteral("disconnectDomain")));

        vfs.start(setupParams(accountState->account(), QStringLiteral("Personal")));
        QCOMPARE(service->hostStates, QList<Vfs::HostState>({Vfs::HostState::SignedOut}));
        QCOMPARE(host->calls.count(QStringLiteral("disconnectDomain")), 1);
    }

    void testHostStateProperty()
    {
        VfsMac vfs;
        QCOMPARE(vfs.hostState(), Vfs::HostState::Online);
        vfs.setHostState(Vfs::HostState::SignedOut);
        QCOMPARE(vfs.hostState(), Vfs::HostState::SignedOut);
        QCOMPARE(vfs.property("hostState").value<Vfs::HostState>(), Vfs::HostState::SignedOut);
    }

    void testWipeDehydratedVirtualFilesIsNoop()
    {
        auto dir = TestUtils::createTempDir();
        qputenv(testRootEnv, dir.path().toUtf8());
        auto accountState = createDummyAccount();

        VfsMac vfs;
        QSignalSpy started(&vfs, &Vfs::started);
        // no journal: any journal access would crash
        vfs.start(setupParams(accountState->account(), QStringLiteral("Personal")));
        QCOMPARE(started.count(), 1);
        // the system would have created the Space's folder
        QVERIFY(QDir().mkpath(vfs.filesystemRoot()));
        QFile file(vfs.filesystemRoot() + QStringLiteral("file.txt"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.close();

        vfs.wipeDehydratedVirtualFiles();
        QVERIFY(file.exists());
    }

    void testContracts()
    {
        Error ok;
        QVERIFY(!ok);
        const Error failed{ErrorCode::NoSuchItem, QStringLiteral("gone"), {}};
        QVERIFY(failed);
        QVERIFY(!failed.item);

        Item item;
        item.id = QStringLiteral("id");
        item.caps = Capability::AllowsReading | Capability::AllowsContentEnumerating;
        QCOMPARE(item.caps, FileProvider::Capabilities(Capability::AllowsReading));
        Item other = item;
        QCOMPARE(other, item);
        other.pinned = true;
        QVERIFY(other != item);

        QCOMPARE(rootContainerId(), QStringLiteral("NSFileProviderRootContainerItemIdentifier"));
        QCOMPARE(workingSetId(), QStringLiteral("NSFileProviderWorkingSetContainerItemIdentifier"));

        const QUuid uuid = QUuid::createUuid();
        QCOMPARE(accountDataDir(uuid), ConfigFile::configPath() + QStringLiteral("fileprovider/") + uuid.toString(QUuid::WithoutBraces) + QStringLiteral("/"));

        FakeHost host;
        QSignalSpy connected(&host, &FileProviderHost::backendConnected);
        FakeSpaceService service(&host);
        host.connectBackend(&service);
        QCOMPARE(connected.count(), 1);

        QString rootPath;
        host.domainRootPath([&](const QString &error, const QString &path) {
            QVERIFY(error.isEmpty());
            rootPath = path;
        });
        QCOMPARE(rootPath, QStringLiteral("/domain/root"));

        bool called = false;
        static_cast<BackendService &>(service).itemForIdentifier(QStringLiteral("x"), [&](const Error &error, const Item &) {
            called = true;
            QCOMPARE(error.code, ErrorCode::NoSuchItem);
        });
        QVERIFY(called);

        // the never-routed methods answer Unsupported
        ErrorCode helloCode = ErrorCode::None;
        static_cast<BackendService &>(service).hello(1, QStringLiteral("domain"), [&](const Error &error, bool, const QString &) {
            helloCode = error.code;
        });
        QCOMPARE(helloCode, ErrorCode::Unsupported);
        ErrorCode changesCode = ErrorCode::None;
        static_cast<BackendService &>(service).enumerateChanges(workingSetId(), {}, 10, [&](const Error &error, auto &&...) {
            changesCode = error.code;
        });
        QCOMPARE(changesCode, ErrorCode::Unsupported);

        // the signal arguments are registered metatypes (QSignalSpy stores them as QVariant)
        QSignalSpy scanned(&service, &SpaceService::scanFinished);
        QSignalSpy state(&service, &SpaceService::stateChanged);
        service.requestScan();
        QCOMPARE(scanned.count(), 1);
        QVERIFY(!scanned.first().first().value<Error>());
        Q_EMIT service.stateChanged(Vfs::BackendState::Offline, QStringLiteral("offline"));
        QCOMPARE(state.first().first().value<Vfs::BackendState>(), Vfs::BackendState::Offline);

        SpaceServiceFactory factory = [](Account *, const SpaceRow &, ItemStore *, FileProviderHost *, QObject *parent) {
            return new FakeSpaceService(parent);
        };
        QScopedPointer<SpaceService> created(factory(nullptr, SpaceRow{}, nullptr, &host, nullptr));
        QCOMPARE(created->spaceId(), QStringLiteral("space"));
        // read-only until W4-A
        QVERIFY(!created->writable());
    }
};

QTEST_GUILESS_MAIN(TestVfsMac)
#include "testvfsmac.moc"
