// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "backendservice.h"
#include "fileproviderhost.h"
#include "fptypes.h"
#include "itemstore.h"
#include "spaceservice.h"
#include "vfs_mac.h"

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

VfsSetupParams setupParams(Account *account, const QString &displayName)
{
    VfsSetupParams params(account, QUrl(QStringLiteral("http://localhost/dav/spaces/space")), nullptr);
    params.filesystemPath = QStringLiteral("/stub/path/");
    params.remotePath = QStringLiteral("/");
    params.folderId = QByteArrayLiteral("folder-id");
    params.spaceId = QStringLiteral("space-id");
    params.folderDisplayName = displayName;
    return params;
}

}

class TestVfsMac : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void cleanup() { qunsetenv(testRootEnv); }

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
        const QString expected = QDir(dir.path()).filePath(account->uuid().toString(QUuid::WithoutBraces) + QStringLiteral("/Personal/"));
        QCOMPARE(vfs.filesystemRoot(), expected);
        QVERIFY(QFileInfo(expected).isDir());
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
        personal.start(setupParams(account, QStringLiteral("Personal")));
        project.start(setupParams(account, QStringLiteral("Project X")));
        QCOMPARE(personal.filesystemRoot(), QDir(dir.path()).filePath(uuid + QStringLiteral("/Personal/")));
        QCOMPARE(project.filesystemRoot(), QDir(dir.path()).filePath(uuid + QStringLiteral("/Project X/")));
        QVERIFY(personal.filesystemRoot().endsWith(QLatin1Char('/')));
        QVERIFY(!personal.filesystemRoot().endsWith(QStringLiteral("//")));
        QVERIFY(QFileInfo(project.filesystemRoot()).isDir());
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
