// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "domaincontroller.h"
#include "fileproviderhost.h"
#include "fptypes.h"
#include "itemconversion.h"
#include "itemstore.h"
#include "offlinespaceservice.h"
#include "spaceservice.h"

#include "common/version.h"
#include "libsync/graphapi/spacesmanager.h"
#include "theme.h"

#include "testutils/syncenginetestutils.h"
#include "testutils/testutils.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QtTest>

#include <fcntl.h>
#include <unistd.h>

#include <memory>

using namespace OCC;
using namespace OCC::FileProvider;

namespace {

const QString rootPath = QStringLiteral("/fake/domain/root");

bool isOpen(int fd)
{
    return ::fcntl(fd, F_GETFD) != -1;
}

/// The read end of a fresh pipe; the write end is closed.
int makeDescriptor()
{
    int fds[2];
    if (::pipe(fds) != 0) {
        return -1;
    }
    ::close(fds[1]);
    return fds[0];
}

/// A host whose completions run at once, or, when deferred, only on release.
class FakeHost : public FileProviderHost
{
public:
    struct Config
    {
        bool deferred = false;
        QString addDomainError;
        QString rootPathError;
        QString removeError;
        QString preservedPath;
    };

    FakeHost(const QString &domainId, const Config &config, QObject *parent)
        : FileProviderHost(parent)
        , domainId(domainId)
        , config(config)
    {
    }

    void addDomain(const QString &displayName, std::function<void(const QString &error)> completion) override
    {
        calls.append(QStringLiteral("addDomain(%1)").arg(displayName));
        complete([this, completion] { completion(config.addDomainError); });
    }
    void removeDomain(RemovalMode mode, std::function<void(const QString &error, const QString &preservedPath)> completion) override
    {
        calls.append(QStringLiteral("removeDomain(%1)").arg(QString::fromUtf8(QMetaEnum::fromType<RemovalMode>().valueToKey(static_cast<int>(mode)))));
        complete([this, completion] { completion(config.removeError, config.preservedPath); });
    }
    void domainRootPath(std::function<void(const QString &error, const QString &path)> completion) override
    {
        calls.append(QStringLiteral("domainRootPath()"));
        complete([this, completion] {
            if (config.rootPathError.isEmpty()) {
                completion({}, rootPath);
            } else {
                completion(config.rootPathError, {});
            }
        });
    }
    void connectBackend(BackendService *newBackend) override
    {
        calls.append(newBackend ? QStringLiteral("connectBackend()") : QStringLiteral("connectBackend(nullptr)"));
        const bool wasConnected = backend;
        backend = newBackend;
        if (newBackend) {
            Q_EMIT backendConnected();
        } else if (wasConnected) {
            Q_EMIT backendDisconnected();
        }
    }
    void signalEnumerator(const QString &containerId) override { calls.append(QStringLiteral("signalEnumerator(%1)").arg(containerId)); }
    void evictItem(const QString &id, std::function<void(const Error &)> completion) override
    {
        calls.append(QStringLiteral("evictItem(%1)").arg(id));
        completion({});
    }
    void requestDownload(const QString &id) override { calls.append(QStringLiteral("requestDownload(%1)").arg(id)); }
    void disconnectDomain(const QString &reason, bool temporary) override
    {
        calls.append(QStringLiteral("disconnectDomain(%1, %2)").arg(reason, temporary ? QStringLiteral("temporary") : QStringLiteral("permanent")));
    }
    void reconnectDomain() override { calls.append(QStringLiteral("reconnectDomain()")); }
    void signalErrorResolved(ErrorCode code) override { calls.append(QStringLiteral("signalErrorResolved(%1)").arg(static_cast<int>(code))); }
    void reportTransferProgress(const QString &, qint64, qint64) override { }
    void requestExtensionTermination(const QString &reason) override { calls.append(QStringLiteral("requestExtensionTermination(%1)").arg(reason)); }

    /// Runs the oldest deferred completion; false when there is none.
    bool releaseOne()
    {
        if (pending.isEmpty()) {
            return false;
        }
        const auto completion = pending.takeFirst();
        completion();
        return true;
    }
    void releaseAll()
    {
        while (releaseOne()) { }
    }

    int count(const QString &call) const { return calls.count(call); }
    int workingSetSignals() const { return count(QStringLiteral("signalEnumerator(%1)").arg(workingSetId())); }

    QString domainId;
    Config config;
    QStringList calls;
    BackendService *backend = nullptr;
    QList<std::function<void()>> pending;

private:
    void complete(std::function<void()> completion)
    {
        if (config.deferred) {
            pending.append(std::move(completion));
        } else {
            completion();
        }
    }
};

/// A Space that records what reaches it.
class FakeSpaceService : public SpaceService
{
public:
    struct Config
    {
        bool writable = false;
        bool deferStart = false;
        Error startError;
        /// start() writes the root row (as SpaceBackend does); else replies with an unstored root item
        bool storeRoot = true;
        QString rootPerms = QStringLiteral("CK");
        Error actionError;
    };

    FakeSpaceService(const SpaceRow &row, ItemStore *store, const Config &config, QObject *parent)
        : SpaceService(parent)
        , row(row)
        , store(store)
        , config(config)
    {
    }

    static QString rootId(const QString &spaceId) { return QStringLiteral("root-") + spaceId; }
    static QString unstoredRootId(const QString &spaceId) { return QStringLiteral("unstored-") + spaceId; }

    void start(std::function<void(const Error &, const Item &)> completion) override
    {
        calls.append(QStringLiteral("start"));
        Item root;
        if (!config.startError && config.storeRoot) {
            StoredItem stored;
            stored.id = rootId(row.spaceId);
            stored.spaceId = row.spaceId;
            stored.parentId = rootContainerId();
            stored.name = row.folderName;
            stored.isDir = true;
            stored.perms = config.rootPerms;
            store->upsert(stored);
            SpaceRow updated = *store->space(row.spaceId);
            updated.rootItemId = stored.id;
            store->upsertSpace(updated);
            root = toItem(stored, writable());
        } else if (!config.startError) {
            root.id = unstoredRootId(row.spaceId);
            root.parentId = rootContainerId();
            root.name = row.folderName;
            root.isDir = true;
        }
        if (config.deferStart) {
            pendingStart = completion;
            pendingRoot = root;
            return;
        }
        completion(config.startError, config.startError ? Item() : root);
    }
    void finishStart()
    {
        if (auto completion = std::exchange(pendingStart, {})) {
            completion(config.startError, config.startError ? Item() : pendingRoot);
        }
    }
    void stop() override
    {
        calls.append(QStringLiteral("stop"));
        // the contract: a pending start() completes with ServerUnreachable
        if (auto completion = std::exchange(pendingStart, {})) {
            completion({ErrorCode::ServerUnreachable, QStringLiteral("stopped"), {}}, {});
        }
    }
    void requestScan() override { ++scans; }
    void setHostState(Vfs::HostState state) override { hostStates.append(state); }
    QString spaceId() const override { return row.spaceId; }
    bool writable() const override { return config.writable; }

    void itemForIdentifier(const QString &id, ItemCompletion completion) override
    {
        calls.append(QStringLiteral("item(%1)").arg(id));
        Item item;
        item.id = id;
        completion({}, item);
    }
    void enumerateItems(const QString &containerId, const QByteArray &page, EnumerateItemsCompletion completion) override
    {
        calls.append(QStringLiteral("enumerate(%1, %2)").arg(containerId, QString::fromUtf8(page)));
        completion({}, {}, {});
    }
    void fetchContents(const QString &id, const QByteArray &, int fd, const QString &transferId, ItemCompletion completion) override
    {
        calls.append(QStringLiteral("fetch(%1, %2)").arg(id, transferId));
        if (fd >= 0) {
            ::close(fd);
        }
        completion({}, {});
    }
    void createItem(const Item &itemTemplate, quint64, int fd, quint64, const QString &, WriteCompletion completion) override
    {
        calls.append(QStringLiteral("create(%1, %2)").arg(itemTemplate.parentId, itemTemplate.name));
        if (fd >= 0) {
            ::close(fd);
        }
        completion({}, {}, 0, false);
    }
    void modifyItem(const Item &item, const ItemVersion &, quint64, int fd, quint64, const QString &, WriteCompletion completion) override
    {
        calls.append(QStringLiteral("modify(%1, %2)").arg(item.id, item.parentId));
        if (fd >= 0) {
            ::close(fd);
        }
        completion({}, {}, 0, false);
    }
    void deleteItem(const QString &id, const ItemVersion &, quint64, ErrorCompletion completion) override
    {
        calls.append(QStringLiteral("delete(%1)").arg(id));
        completion({});
    }
    void cancelTransfer(const QString &transferId) override { calls.append(QStringLiteral("cancel(%1)").arg(transferId)); }
    void performAction(const QString &actionId, const QStringList &itemIds, ErrorCompletion completion) override
    {
        calls.append(QStringLiteral("action(%1: %2)").arg(actionId, itemIds.join(QLatin1Char(','))));
        completion(config.actionError);
    }

    SpaceRow row;
    ItemStore *store;
    Config config;
    QStringList calls;
    int scans = 0;
    QList<Vfs::HostState> hostStates;
    std::function<void(const Error &, const Item &)> pendingStart;
    Item pendingRoot;
};

struct AttachResult
{
    int calls = 0;
    QString error;
    QString root;
    bool done() const { return calls > 0; }
    bool ok() const { return calls == 1 && error.isEmpty(); }
};

VfsSetupParams setupParams(Account *account, const QString &spaceId, const QString &displayName)
{
    VfsSetupParams params(account, QUrl(QStringLiteral("http://localhost/dav/spaces/") + spaceId), nullptr);
    params.spaceId = spaceId;
    params.folderDisplayName = displayName;
    return params;
}

StoredItem storedItem(const QString &id, const QString &spaceId, const QString &parentId, const QString &name, bool isDir = false)
{
    StoredItem item;
    item.id = id;
    item.spaceId = spaceId;
    item.parentId = parentId;
    item.name = name;
    item.isDir = isDir;
    item.etag = id + QStringLiteral("-etag");
    item.perms = QStringLiteral("WDNVCK");
    return item;
}

QString domainDisplayName(Account *account)
{
    return account->davDisplayName() + QStringLiteral(" ") + QChar(0x2013) + QStringLiteral(" localhost");
}

QString itemsDbPath(Account *account)
{
    return accountDataDir(account->uuid()) + QStringLiteral("items.db");
}

void processDeferredDeletes()
{
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
}

/// Serves GET /graph/v1.0/me/drives with one project drive per (id, etag), so the account's SpacesManager gets real spaces.
bool serveDrives(Account *account, const QList<std::pair<QString, QString>> &drives)
{
    auto *am = dynamic_cast<FakeAM *>(account->accessManager());
    if (!am) {
        return false;
    }
    QJsonArray value;
    for (const auto &[id, etag] : drives) {
        value.append(QJsonObject{{QStringLiteral("id"), id}, {QStringLiteral("name"), id}, {QStringLiteral("driveType"), QStringLiteral("project")},
            {QStringLiteral("root"),
                QJsonObject{{QStringLiteral("id"), id}, {QStringLiteral("eTag"), etag},
                    {QStringLiteral("webDavUrl"), QString(QStringLiteral("http://localhost/owncloud/dav/spaces/") + id)}}}});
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

} // namespace

class TestDomainController : public QObject
{
    Q_OBJECT

private:
    FakeHost::Config _hostConfig;
    QPointer<FakeHost> _host;
    int _hostsCreated = 0;
    QHash<QString, FakeSpaceService::Config> _serviceConfigs;
    QHash<QString, QPointer<FakeSpaceService>> _services;
    QStringList _servicesCreated;

    std::shared_ptr<AttachResult> attach(DomainController *controller, Account *account, const QString &spaceId, const QString &displayName)
    {
        auto result = std::make_shared<AttachResult>();
        controller->attachSpace(setupParams(account, spaceId, displayName), [result](const QString &error, const QString &root) {
            ++result->calls;
            result->error = error;
            result->root = root;
        });
        return result;
    }

    FakeSpaceService *service(const QString &spaceId) const { return _services.value(spaceId).data(); }

    static Error itemError(DomainController *controller, const QString &id)
    {
        Error result{ErrorCode::Unsupported, QStringLiteral("not called"), {}};
        controller->itemForIdentifier(id, [&](const Error &error, const Item &) { result = error; });
        return result;
    }

    static QList<Item> listContainer(DomainController *controller, const QString &containerId, const QByteArray &page, Error *error, QByteArray *nextPage)
    {
        QList<Item> result;
        bool called = false;
        controller->enumerateItems(containerId, page, [&](const Error &e, const QList<Item> &items, const QByteArray &next) {
            called = true;
            *error = e;
            result = items;
            *nextPage = next;
        });
        if (!called) {
            *error = {ErrorCode::Unsupported, QStringLiteral("not called"), {}};
        }
        return result;
    }

private Q_SLOTS:
    void init()
    {
        _hostConfig = {};
        _hostsCreated = 0;
        _serviceConfigs.clear();
        _services.clear();
        _servicesCreated.clear();
        DomainController::setHostFactory([this](const QString &domainId, QObject *parent) -> FileProviderHost * {
            ++_hostsCreated;
            _host = new FakeHost(domainId, _hostConfig, parent);
            return _host;
        });
        DomainController::setSpaceServiceFactory([this](Account *, const SpaceRow &row, ItemStore *store, FileProviderHost *, QObject *parent) {
            auto *created = new FakeSpaceService(row, store, _serviceConfigs.value(row.spaceId), parent);
            _services.insert(row.spaceId, created);
            _servicesCreated.append(row.spaceId);
            return created;
        });
    }

    void cleanup()
    {
        DomainController::setHostFactory({});
        DomainController::setSpaceServiceFactory({});
        processDeferredDeletes();
    }

    void testRegistry()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        auto other = createDummyAccount();

        QVERIFY(!DomainController::forAccount(nullptr));
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(controller);
        QCOMPARE(DomainController::forAccount(account), controller);
        QVERIFY(DomainController::forAccount(other->account()) != controller);
        // nothing is set up before the first attach
        QVERIFY(!controller->host());
        QCOMPARE(_hostsCreated, 0);
        QVERIFY(!QFileInfo::exists(itemsDbPath(account)));
    }

    void testFirstAttachSetsUpTheDomain()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);

        auto personal = attach(controller, account, QStringLiteral("space-a"), QStringLiteral("Personal"));
        QVERIFY(personal->ok());
        // the domain root without a trailing slash is normalised
        QCOMPARE(personal->root, rootPath + QStringLiteral("/Personal/"));

        QVERIFY(_host);
        QCOMPARE(controller->host(), _host.data());
        QCOMPARE(_host->domainId, account->uuid().toString(QUuid::WithoutBraces));
        QCOMPARE(_host->calls.mid(0, 4),
            QStringList({QStringLiteral("addDomain(%1)").arg(domainDisplayName(account)), QStringLiteral("domainRootPath()"),
                QStringLiteral("reconnectDomain()"), QStringLiteral("connectBackend()")}));
        QCOMPARE(_host->backend, controller);

        // the store lives in the account's data directory and holds the Space
        QVERIFY(QFileInfo::exists(itemsDbPath(account)));
        const auto row = controller->store()->space(QStringLiteral("space-a"));
        QVERIFY(row);
        QCOMPARE(row->folderName, QStringLiteral("Personal"));
        QCOMPARE(row->davUrl, QUrl(QStringLiteral("http://localhost/dav/spaces/space-a")));
        QCOMPARE(row->rootItemId, FakeSpaceService::rootId(QStringLiteral("space-a")));

        // started, scanned once, and the new root row announced
        QVERIFY(service(QStringLiteral("space-a")));
        QCOMPARE(service(QStringLiteral("space-a"))->calls, QStringList({QStringLiteral("start")}));
        QCOMPARE(service(QStringLiteral("space-a"))->scans, 1);
        QCOMPARE(_host->workingSetSignals(), 1);

        // a second Space reuses the domain
        auto project = attach(controller, account, QStringLiteral("space-b"), QStringLiteral("Project"));
        QVERIFY(project->ok());
        QCOMPARE(project->root, rootPath + QStringLiteral("/Project/"));
        QCOMPARE(_hostsCreated, 1);
        QCOMPARE(_host->count(QStringLiteral("addDomain(%1)").arg(domainDisplayName(account))), 1);
        QCOMPARE(_host->count(QStringLiteral("reconnectDomain()")), 1);
        QCOMPARE(_host->count(QStringLiteral("connectBackend()")), 1);

        // attaching an attached Space again (Vfs::start() may run twice) answers the same root, no new service
        auto again = attach(controller, account, QStringLiteral("space-a"), QStringLiteral("Something else"));
        QVERIFY(again->ok());
        QCOMPARE(again->root, personal->root);
        QCOMPARE(_servicesCreated, QStringList({QStringLiteral("space-a"), QStringLiteral("space-b")}));
    }

    void testDisplayNameIsSanitised()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        account->setDavDisplayName(QStringLiteral("Jane/Doe: Work"));
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("Personal"))->ok());
        QCOMPARE(_host->calls.first(), QStringLiteral("addDomain(Jane-Doe- Work %1 localhost)").arg(QChar(0x2013)));

        // the synthetic root carries it
        Item root;
        controller->itemForIdentifier(rootContainerId(), [&](const Error &error, const Item &item) {
            QVERIFY(!error);
            root = item;
        });
        QCOMPARE(root, rootContainerItem(QStringLiteral("Jane-Doe- Work %1 localhost").arg(QChar(0x2013))));
    }

    void testAttachesDuringAddDomainAreQueued()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        _hostConfig.deferred = true;

        QStringList order;
        for (const auto &spaceId : {QStringLiteral("space-a"), QStringLiteral("space-b"), QStringLiteral("space-c")}) {
            controller->attachSpace(setupParams(account, spaceId, spaceId), [&order, spaceId](const QString &error, const QString &) {
                QVERIFY(error.isEmpty());
                order.append(spaceId);
            });
        }
        // one addDomain in flight, nothing else
        QCOMPARE(_host->calls, QStringList({QStringLiteral("addDomain(%1)").arg(domainDisplayName(account))}));
        QVERIFY(order.isEmpty());

        QVERIFY(_host->releaseOne());
        QCOMPARE(_host->calls.last(), QStringLiteral("domainRootPath()"));
        QVERIFY(order.isEmpty());
        QVERIFY(_services.isEmpty());

        _host->releaseAll();
        QCOMPARE(order, QStringList({QStringLiteral("space-a"), QStringLiteral("space-b"), QStringLiteral("space-c")}));
        QCOMPARE(_servicesCreated, order);
        QCOMPARE(_host->count(QStringLiteral("domainRootPath()")), 1);
        QCOMPARE(_host->count(QStringLiteral("connectBackend()")), 1);
    }

    void testAttachesAreServedOneAtATime()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        _serviceConfigs[QStringLiteral("space-a")].deferStart = true;

        QStringList order;
        for (const auto &spaceId : {QStringLiteral("space-a"), QStringLiteral("space-b")}) {
            controller->attachSpace(setupParams(account, spaceId, spaceId), [&order, spaceId](const QString &error, const QString &) {
                QVERIFY(error.isEmpty());
                order.append(spaceId);
            });
        }
        // b waits for a's start
        QCOMPARE(_servicesCreated, QStringList({QStringLiteral("space-a")}));
        QVERIFY(order.isEmpty());

        service(QStringLiteral("space-a"))->finishStart();
        QCOMPARE(order, QStringList({QStringLiteral("space-a"), QStringLiteral("space-b")}));
        QCOMPARE(_servicesCreated, order);
    }

    void testAddDomainFailureFailsQueuedAttaches()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        _hostConfig.deferred = true;
        _hostConfig.addDomainError = QStringLiteral("no domains today");

        auto first = attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"));
        auto second = attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"));
        _host->releaseAll();
        QCOMPARE(first->calls, 1);
        QCOMPARE(second->calls, 1);
        QVERIFY(first->error.contains(QStringLiteral("no domains today")));
        QVERIFY(second->error.contains(QStringLiteral("no domains today")));
        QVERIFY(first->root.isEmpty());
        QVERIFY(_services.isEmpty());
        QCOMPARE(_host->count(QStringLiteral("domainRootPath()")), 0);
        QCOMPARE(_host->count(QStringLiteral("connectBackend()")), 0);

        // the next attach tries again
        _host->config = {};
        auto third = attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"));
        QVERIFY(third->ok());
        QCOMPARE(_host->count(QStringLiteral("addDomain(%1)").arg(domainDisplayName(account))), 2);
        QCOMPARE(_hostsCreated, 1);
    }

    void testDomainRootPathFailure()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        _hostConfig.rootPathError = QStringLiteral("no root");

        auto result = attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"));
        QCOMPARE(result->calls, 1);
        QVERIFY(result->error.contains(QStringLiteral("no root")));
        QCOMPARE(_host->count(QStringLiteral("connectBackend()")), 0);
        QVERIFY(_services.isEmpty());
    }

    void testNoHost()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController::setHostFactory([](const QString &, QObject *) { return nullptr; });
        QPointer<DomainController> controller = DomainController::forAccount(account);

        auto result = attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"));
        QCOMPARE(result->calls, 1);
        QCOMPARE(result->error, QStringLiteral("File Provider backend not available in this build"));
        // nothing touched on disk
        QVERIFY(!QFileInfo::exists(itemsDbPath(account)));

        // removing the folder retires the useless controller
        bool removed = false;
        controller->removeSpace(QStringLiteral("space-a"), [&] { removed = true; });
        QVERIFY(removed);
        processDeferredDeletes();
        QVERIFY(!controller);
    }

    void testStoreOpenFailureKeepsTheFile()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QVERIFY(QDir().mkpath(accountDataDir(account->uuid())));
        {
            QFile file(itemsDbPath(account));
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("not a database");
        }
        DomainController *controller = DomainController::forAccount(account);
        auto result = attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"));
        QCOMPARE(result->calls, 1);
        QVERIFY(!result->error.isEmpty());
        QCOMPARE(_host->count(QStringLiteral("addDomain(%1)").arg(domainDisplayName(account))), 0);

        QFile file(itemsDbPath(account));
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), QByteArrayLiteral("not a database"));
    }

    void testFolderNamesAreUnique()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);

        QCOMPARE(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("Personal"))->root, rootPath + QStringLiteral("/Personal/"));
        QCOMPARE(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("Personal"))->root, rootPath + QStringLiteral("/Personal (2)/"));
        // Finder's volumes ignore case and normalisation
        QCOMPARE(attach(controller, account, QStringLiteral("space-c"), QStringLiteral("personal"))->root, rootPath + QStringLiteral("/personal (3)/"));
        const QString composed = QStringLiteral("Caf") + QChar(0xE9);
        const QString decomposed = QStringLiteral("Cafe") + QChar(0x0301);
        QCOMPARE(attach(controller, account, QStringLiteral("space-d"), composed)->root, rootPath + QStringLiteral("/") + composed + QStringLiteral("/"));
        QCOMPARE(
            attach(controller, account, QStringLiteral("space-e"), decomposed)->root, rootPath + QStringLiteral("/") + decomposed + QStringLiteral(" (2)/"));
        // sanitised
        QCOMPARE(attach(controller, account, QStringLiteral("space-f"), QStringLiteral(" a/b:c "))->root, rootPath + QStringLiteral("/a-b-c/"));
        QCOMPARE(attach(controller, account, QStringLiteral("space-g"), QStringLiteral("  "))->root, rootPath + QStringLiteral("/Space/"));
        QCOMPARE(attach(controller, account, QStringLiteral("space-h"), QString())->root, rootPath + QStringLiteral("/Space (2)/"));

        // written before the service was created
        QCOMPARE(controller->store()->space(QStringLiteral("space-b"))->folderName, QStringLiteral("Personal (2)"));
        QCOMPARE(service(QStringLiteral("space-b"))->row.folderName, QStringLiteral("Personal (2)"));
    }

    void testFolderNameIsStable()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);

        QCOMPARE(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("Personal"))->root, rootPath + QStringLiteral("/Personal/"));
        controller->detachSpace(QStringLiteral("space-a"));
        // the display name changed: the Finder path doesn't
        QCOMPARE(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("Renamed"))->root, rootPath + QStringLiteral("/Personal/"));
        controller->detachSpace(QStringLiteral("space-a"));
        // the detached Space keeps its name: another Space can't take it
        QCOMPARE(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("Personal"))->root, rootPath + QStringLiteral("/Personal (2)/"));

        // and across launches
        QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit"));
        processDeferredDeletes();
        QVERIFY(!controller);
        controller = DomainController::forAccount(account);
        QCOMPARE(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("Again"))->root, rootPath + QStringLiteral("/Personal/"));
    }

    void testFreshStoreRecovery()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        _serviceConfigs[QStringLiteral("space-a")].storeRoot = false;
        _serviceConfigs[QStringLiteral("space-b")].storeRoot = false;
        QPointer<DomainController> controller = DomainController::forAccount(account);

        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("Personal"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("Project"))->ok());
        const QString oldUuid = controller->store()->storeUuid();

        // quit; the store is lost while the domain stays
        QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit"));
        processDeferredDeletes();
        QVERIFY(!controller);
        for (const auto &suffix : {QString(), QStringLiteral("-wal"), QStringLiteral("-shm")}) {
            QFile::remove(itemsDbPath(account) + suffix);
        }

        controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("Personal"))->ok());
        QVERIFY(controller->store()->isFresh());
        QVERIFY(controller->store()->storeUuid() != oldUuid);
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("Project"))->ok());
        const auto rows = controller->store()->spaces();
        QCOMPARE(rows.size(), 2);
        QCOMPARE(controller->store()->space(QStringLiteral("space-a"))->folderName, QStringLiteral("Personal"));
        QCOMPARE(controller->store()->space(QStringLiteral("space-b"))->folderName, QStringLiteral("Project"));
        // once, so the system asks for changes and learns its anchors expired
        QCOMPARE(_host->workingSetSignals(), 1);

        // a restart with the store intact signals nothing
        QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit"));
        processDeferredDeletes();
        controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("Personal"))->ok());
        QVERIFY(!controller->store()->isFresh());
        QCOMPARE(_host->workingSetSignals(), 0);
    }

    void testStopThenUnregisterRemovesTheDomain()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("Personal"))->ok());
        QPointer<FakeSpaceService> space = service(QStringLiteral("space-a"));
        QPointer<FakeHost> host = _host;

        // Vfs::stop()
        controller->detachSpace(QStringLiteral("space-a"));
        QCOMPARE(space->calls, QStringList({QStringLiteral("start"), QStringLiteral("stop")}));
        QCOMPARE(host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), 0);
        processDeferredDeletes();
        QVERIFY(!space);
        QVERIFY(controller);
        QVERIFY(controller->store()->space(QStringLiteral("space-a")));
        // detaching twice is harmless
        controller->detachSpace(QStringLiteral("space-a"));

        // Vfs::unregisterFolder()
        host->calls.clear();
        bool removed = false;
        controller->removeSpace(QStringLiteral("space-a"), [&] { removed = true; });
        QVERIFY(removed);
        QCOMPARE(host->calls,
            QStringList({QStringLiteral("signalEnumerator(%1)").arg(workingSetId()), QStringLiteral("removeDomain(PreserveDirtyUserData)"),
                QStringLiteral("connectBackend(nullptr)")}));
        for (const auto &suffix : {QString(), QStringLiteral("-wal"), QStringLiteral("-shm")}) {
            QVERIFY2(!QFileInfo::exists(itemsDbPath(account) + suffix), qPrintable(suffix));
        }
        // gone from the registry at once, deleted later
        QVERIFY(controller);
        QVERIFY(DomainController::forAccount(account) != controller);
        processDeferredDeletes();
        QVERIFY(!controller);
        QVERIFY(!host);
    }

    void testRemoveSpaceKeepsTheDomainForOthers()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        ItemStore *store = controller->store();
        QVERIFY(store->upsert(
                    storedItem(QStringLiteral("a-file"), QStringLiteral("space-a"), FakeSpaceService::rootId(QStringLiteral("space-a")), QStringLiteral("f")))
            > 0);
        const int signalsBefore = _host->workingSetSignals();

        bool removed = false;
        controller->removeSpace(QStringLiteral("space-a"), [&] { removed = true; });
        QVERIFY(removed);
        QCOMPARE(_host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), 0);
        QCOMPARE(_host->workingSetSignals(), signalsBefore + 1);
        QVERIFY(!store->space(QStringLiteral("space-a")));
        QVERIFY(!store->item(QStringLiteral("a-file")));
        QVERIFY(store->item(QStringLiteral("a-file"), true)->deleted);
        QVERIFY(QFileInfo::exists(itemsDbPath(account)));
        processDeferredDeletes();
        QVERIFY(controller);
        QCOMPARE(DomainController::forAccount(account), controller.data());

        // the other Space is still served
        QCOMPARE(itemError(controller, QStringLiteral("a-file")).code, ErrorCode::NoSuchItem);
        QVERIFY(!itemError(controller, FakeSpaceService::rootId(QStringLiteral("space-b"))));
    }

    void testAttachDuringDomainRemoval()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        _host->config.deferred = true;

        bool removed = false;
        controller->removeSpace(QStringLiteral("space-a"), [&] { removed = true; });
        QVERIFY(!removed);
        auto result = attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"));
        QVERIFY(!result->done());

        // the removal finishes, then the domain is set up anew for the waiting attach
        QVERIFY(_host->releaseOne());
        QVERIFY(removed);
        QVERIFY(!result->done());
        _host->releaseAll();
        QVERIFY(result->ok());
        QCOMPARE(_host->count(QStringLiteral("addDomain(%1)").arg(domainDisplayName(account))), 2);
        QVERIFY(controller->store()->space(QStringLiteral("space-b")));
        QVERIFY(!controller->store()->space(QStringLiteral("space-a")));
        processDeferredDeletes();
        QVERIFY(controller);
        QCOMPARE(DomainController::forAccount(account), controller.data());
    }

    void testDetachCancelsPendingAttaches()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        _hostConfig.deferred = true;

        // in the domain setup, and queued behind it
        auto first = attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"));
        auto queued = attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"));
        auto kept = attach(controller, account, QStringLiteral("space-c"), QStringLiteral("C"));
        controller->detachSpace(QStringLiteral("space-b"));
        QCOMPARE(queued->calls, 1);
        QVERIFY(!queued->error.isEmpty());
        controller->detachSpace(QStringLiteral("space-a"));
        QVERIFY(!first->done());
        _host->releaseAll();
        QCOMPARE(first->calls, 1);
        QVERIFY(!first->error.isEmpty());
        QVERIFY(kept->ok());
        QCOMPARE(_servicesCreated, QStringList({QStringLiteral("space-c")}));

        // while its service starts: the service is stopped and the attach fails
        _serviceConfigs[QStringLiteral("space-d")].deferStart = true;
        auto starting = attach(controller, account, QStringLiteral("space-d"), QStringLiteral("D"));
        QPointer<FakeSpaceService> space = service(QStringLiteral("space-d"));
        QVERIFY(space);
        QVERIFY(!starting->done());
        controller->detachSpace(QStringLiteral("space-d"));
        QCOMPARE(space->calls, QStringList({QStringLiteral("start"), QStringLiteral("stop")}));
        QCOMPARE(starting->calls, 1);
        QVERIFY(!starting->error.isEmpty());
        processDeferredDeletes();
        QVERIFY(!space);
        // the stored root rows are listed, attached or not; a and b never stored theirs
        Error error;
        QByteArray next;
        const auto roots = listContainer(controller, rootContainerId(), {}, &error, &next);
        QCOMPARE(roots.size(), 2);
        QCOMPARE(roots.at(0).id, FakeSpaceService::rootId(QStringLiteral("space-c")));
        QCOMPARE(roots.at(1).id, FakeSpaceService::rootId(QStringLiteral("space-d")));
    }

    void testStartFailure()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        _serviceConfigs[QStringLiteral("space-a")].startError = {ErrorCode::ServerUnreachable, QStringLiteral("offline"), {}};

        auto result = attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"));
        QCOMPARE(result->calls, 1);
        QCOMPARE(result->error, QStringLiteral("offline"));
        QPointer<FakeSpaceService> space = service(QStringLiteral("space-a"));
        processDeferredDeletes();
        QVERIFY(!space);
        // the folder name stays reserved
        QCOMPARE(controller->store()->space(QStringLiteral("space-a"))->folderName, QStringLiteral("A"));

        _serviceConfigs[QStringLiteral("space-a")] = {};
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
    }

    void testHello()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        const QString domainId = account->uuid().toString(QUuid::WithoutBraces);
        const QString appVersion = Version::versionWithBuildNumber().toString();

        Error error{ErrorCode::Unsupported, {}, {}};
        bool ok = false;
        QString version;
        const auto reply = [&](const Error &e, bool o, const QString &v) {
            error = e;
            ok = o;
            version = v;
        };

        controller->hello(DomainController::protocolVersion, domainId, reply);
        QVERIFY(!error);
        QVERIFY(ok);
        QCOMPARE(version, appVersion);
        QCOMPARE(_host->calls.filter(QStringLiteral("requestExtensionTermination")).size(), 0);

        controller->hello(DomainController::protocolVersion + 1, domainId, reply);
        QVERIFY(!error);
        QVERIFY(!ok);
        QCOMPARE(version, appVersion);
        QCOMPARE(_host->calls.filter(QStringLiteral("requestExtensionTermination")).size(), 1);

        controller->hello(DomainController::protocolVersion, QStringLiteral("another-domain"), reply);
        QCOMPARE(error.code, ErrorCode::NotPermitted);
        QVERIFY(!ok);
        QVERIFY(version.isEmpty());
        QCOMPARE(_host->calls.filter(QStringLiteral("requestExtensionTermination")).size(), 1);
    }

    void testRootContainer()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        _serviceConfigs[QStringLiteral("space-a")].writable = true;
        _serviceConfigs[QStringLiteral("space-c")].storeRoot = false;
        _serviceConfigs[QStringLiteral("space-d")].writable = true;
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("Writable"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("Read only"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-c"), QStringLiteral("Unstored"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-d"), QStringLiteral("Detached"))->ok());
        controller->detachSpace(QStringLiteral("space-d"));
        const QString rootA = FakeSpaceService::rootId(QStringLiteral("space-a"));
        const QString rootD = FakeSpaceService::rootId(QStringLiteral("space-d"));

        Item root;
        controller->itemForIdentifier(rootContainerId(), [&](const Error &error, const Item &item) {
            QVERIFY(!error);
            root = item;
        });
        QCOMPARE(root, rootContainerItem(domainDisplayName(account)));

        Error error;
        QByteArray next;
        const auto items = listContainer(controller, rootContainerId(), {}, &error, &next);
        QVERIFY(!error);
        QVERIFY(next.isEmpty());
        // every stored root row, attached or not; a Space without one (c) is left out
        QCOMPARE(items.size(), 3);
        ItemStore *store = controller->store();
        QCOMPARE(items.at(0), toItem(*store->item(rootA), true));
        QCOMPARE(items.at(1), toItem(*store->item(FakeSpaceService::rootId(QStringLiteral("space-b"))), false));
        // detached: still listed, not writable
        QCOMPARE(items.at(2), toItem(*store->item(rootD), false));
        QVERIFY(items.at(0).caps.testFlag(Capability::AllowsAddingSubItems));
        QVERIFY(!items.at(1).caps.testFlag(Capability::AllowsAddingSubItems));
        QVERIFY(!items.at(2).caps.testFlag(Capability::AllowsAddingSubItems));
        QCOMPARE(items.at(0).name, QStringLiteral("Writable"));

        // a Space root's item comes from the store, attached or not, without reaching the Space
        service(QStringLiteral("space-a"))->calls.clear();
        Item item;
        controller->itemForIdentifier(rootA, [&](const Error &e, const Item &i) {
            error = e;
            item = i;
        });
        QVERIFY(!error);
        QCOMPARE(item, items.at(0));
        QVERIFY(service(QStringLiteral("space-a"))->calls.isEmpty());
        controller->itemForIdentifier(rootD, [&](const Error &e, const Item &i) {
            error = e;
            item = i;
        });
        QVERIFY(!error);
        QCOMPARE(item, items.at(2));
        // ... while anything routed into the detached Space is unreachable, for the system to retry
        listContainer(controller, rootD, {}, &error, &next);
        QCOMPARE(error.code, ErrorCode::ServerUnreachable);
        // an unstored root id is unknown
        QCOMPARE(itemError(controller, FakeSpaceService::unstoredRootId(QStringLiteral("space-c"))).code, ErrorCode::NoSuchItem);

        // one page only
        listContainer(controller, rootContainerId(), QByteArrayLiteral("page"), &error, &next);
        QCOMPARE(error.code, ErrorCode::PageExpired);
    }

    void testRootListedWhileStarting()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        _serviceConfigs[QStringLiteral("space-b")].deferStart = true;
        const int signalsBefore = _host->workingSetSignals();

        // b's start() has stored its root row but not completed
        auto starting = attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"));
        QVERIFY(!starting->done());
        const QString rootB = FakeSpaceService::rootId(QStringLiteral("space-b"));
        Error error;
        QByteArray next;
        const auto roots = listContainer(controller, rootContainerId(), {}, &error, &next);
        QVERIFY(!error);
        QCOMPARE(roots.size(), 2);
        QCOMPARE(roots.at(1), toItem(*controller->store()->item(rootB), false));
        // a call into b: unreachable until it is attached
        listContainer(controller, rootB, {}, &error, &next);
        QCOMPARE(error.code, ErrorCode::ServerUnreachable);
        QCOMPARE(service(QStringLiteral("space-b"))->calls, QStringList({QStringLiteral("start")}));

        // the new root row is announced once, when the start completes
        service(QStringLiteral("space-b"))->finishStart();
        QVERIFY(starting->ok());
        QCOMPARE(_host->workingSetSignals(), signalsBefore + 1);
        listContainer(controller, rootB, {}, &error, &next);
        QVERIFY(!error);

        // attaching again stores nothing new: no signal
        controller->detachSpace(QStringLiteral("space-b"));
        _serviceConfigs[QStringLiteral("space-b")].deferStart = false;
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        QCOMPARE(_host->workingSetSignals(), signalsBefore + 1);

        // a start that stored its root row and then failed still announces it
        _serviceConfigs[QStringLiteral("space-c")].deferStart = true;
        auto failing = attach(controller, account, QStringLiteral("space-c"), QStringLiteral("C"));
        service(QStringLiteral("space-c"))->config.startError = {ErrorCode::ServerUnreachable, QStringLiteral("offline"), {}};
        service(QStringLiteral("space-c"))->finishStart();
        QCOMPARE(failing->error, QStringLiteral("offline"));
        QCOMPARE(_host->workingSetSignals(), signalsBefore + 2);
    }

    void testRouting()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        const QString rootA = FakeSpaceService::rootId(QStringLiteral("space-a"));
        const QString rootB = FakeSpaceService::rootId(QStringLiteral("space-b"));
        ItemStore *store = controller->store();
        QVERIFY(store->upsert(storedItem(QStringLiteral("a-dir"), QStringLiteral("space-a"), rootA, QStringLiteral("dir"), true)) > 0);
        QVERIFY(store->upsert(storedItem(QStringLiteral("a-file"), QStringLiteral("space-a"), QStringLiteral("a-dir"), QStringLiteral("file"))) > 0);
        QVERIFY(store->upsert(storedItem(QStringLiteral("b-file"), QStringLiteral("space-b"), rootB, QStringLiteral("file"))) > 0);
        FakeSpaceService *a = service(QStringLiteral("space-a"));
        FakeSpaceService *b = service(QStringLiteral("space-b"));
        a->calls.clear();
        b->calls.clear();

        // by item id
        QVERIFY(!itemError(controller, QStringLiteral("a-file")));
        Error error;
        QByteArray next;
        listContainer(controller, QStringLiteral("a-dir"), QByteArrayLiteral("p"), &error, &next);
        QVERIFY(!error);
        int fd = makeDescriptor();
        controller->fetchContents(QStringLiteral("b-file"), {}, fd, QStringLiteral("t1"), [&](const Error &e, const Item &) { error = e; });
        QVERIFY(!error);
        QVERIFY(!isOpen(fd));
        controller->deleteItem(QStringLiteral("b-file"), {}, 0, [&](const Error &e) { error = e; });
        QVERIFY(!error);
        QCOMPARE(a->calls, QStringList({QStringLiteral("item(a-file)"), QStringLiteral("enumerate(a-dir, p)")}));
        QCOMPARE(b->calls, QStringList({QStringLiteral("fetch(b-file, t1)"), QStringLiteral("delete(b-file)")}));
        a->calls.clear();
        b->calls.clear();

        const auto write = [&](auto call) {
            Error result{ErrorCode::Unsupported, QStringLiteral("not called"), {}};
            fd = makeDescriptor();
            call(fd, [&](const Error &e, const Item &, quint64 remaining, bool fetch) {
                QCOMPARE(remaining, quint64(0));
                QVERIFY(!fetch);
                result = e;
            });
            // the descriptor is closed on every path
            [&] { QVERIFY(!isOpen(fd)); }();
            return result;
        };
        const auto create = [&](const QString &parentId) {
            Item itemTemplate;
            itemTemplate.id = QStringLiteral("new");
            itemTemplate.parentId = parentId;
            itemTemplate.name = QStringLiteral("new.txt");
            return write([&](int descriptor, auto completion) {
                controller->createItem(itemTemplate, ItemField::Contents, descriptor, 0, QStringLiteral("t"), completion);
            });
        };
        const auto modify = [&](const QString &id, const QString &parentId, quint64 fields) {
            Item item;
            item.id = id;
            item.parentId = parentId;
            item.name = QStringLiteral("name");
            return write([&](int descriptor, auto completion) { controller->modifyItem(item, {}, fields, descriptor, 0, QStringLiteral("t"), completion); });
        };

        // createItem by the template's parent
        QVERIFY(!create(QStringLiteral("a-dir")));
        QCOMPARE(a->calls, QStringList({QStringLiteral("create(a-dir, new.txt)")}));
        QCOMPARE(create(rootContainerId()).code, ErrorCode::NotPermitted);
        QCOMPARE(create(QStringLiteral("unknown")).code, ErrorCode::NoSuchItem);
        QCOMPARE(a->calls.size(), 1);
        QVERIFY(b->calls.isEmpty());
        a->calls.clear();

        // modifyItem by the item, within its Space
        QVERIFY(!modify(QStringLiteral("a-file"), rootA, ItemField::ParentItemIdentifier | ItemField::Filename));
        // the parent is only checked when it changes
        QVERIFY(!modify(QStringLiteral("a-file"), rootB, ItemField::Filename));
        // a Space root keeps the root container as its parent
        QVERIFY(!modify(rootA, rootContainerId(), ItemField::ParentItemIdentifier | ItemField::ContentModificationDate));
        QCOMPARE(a->calls,
            QStringList({QStringLiteral("modify(a-file, %1)").arg(rootA), QStringLiteral("modify(a-file, %1)").arg(rootB),
                QStringLiteral("modify(%1, %2)").arg(rootA, rootContainerId())}));
        a->calls.clear();
        QCOMPARE(modify(QStringLiteral("a-file"), rootB, ItemField::ParentItemIdentifier).code, ErrorCode::CannotSynchronize);
        QCOMPARE(modify(QStringLiteral("a-file"), QStringLiteral("b-file"), ItemField::ParentItemIdentifier).code, ErrorCode::CannotSynchronize);
        QCOMPARE(modify(QStringLiteral("a-file"), rootContainerId(), ItemField::ParentItemIdentifier).code, ErrorCode::NotPermitted);
        QCOMPARE(modify(QStringLiteral("a-file"), QStringLiteral("unknown"), ItemField::ParentItemIdentifier).code, ErrorCode::NoSuchItem);
        QCOMPARE(modify(QStringLiteral("unknown"), rootA, ItemField::Filename).code, ErrorCode::NoSuchItem);
        QCOMPARE(modify(rootContainerId(), rootContainerId(), ItemField::Filename).code, ErrorCode::NotPermitted);
        QVERIFY(a->calls.isEmpty());
        QVERIFY(b->calls.isEmpty());

        // unknown ids
        QCOMPARE(itemError(controller, QStringLiteral("unknown")).code, ErrorCode::NoSuchItem);
        QCOMPARE(itemError(controller, workingSetId()).code, ErrorCode::NoSuchItem);
        listContainer(controller, QStringLiteral("unknown"), {}, &error, &next);
        QCOMPARE(error.code, ErrorCode::NoSuchItem);
        fd = makeDescriptor();
        controller->fetchContents(QStringLiteral("unknown"), {}, fd, QStringLiteral("t2"), [&](const Error &e, const Item &) { error = e; });
        QCOMPARE(error.code, ErrorCode::NoSuchItem);
        QVERIFY(!isOpen(fd));
        fd = makeDescriptor();
        controller->fetchContents(rootContainerId(), {}, fd, QStringLiteral("t3"), [&](const Error &e, const Item &) { error = e; });
        QCOMPARE(error.code, ErrorCode::NoSuchItem);
        QVERIFY(!isOpen(fd));
        controller->deleteItem(QStringLiteral("unknown"), {}, 0, [&](const Error &e) { error = e; });
        QCOMPARE(error.code, ErrorCode::NoSuchItem);
        controller->deleteItem(rootContainerId(), {}, 0, [&](const Error &e) { error = e; });
        QCOMPARE(error.code, ErrorCode::NotPermitted);
        // tombstoned rows are unknown
        QVERIFY(store->tombstone(QStringLiteral("b-file")) > 0);
        QCOMPARE(itemError(controller, QStringLiteral("b-file")).code, ErrorCode::NoSuchItem);
        QVERIFY(a->calls.isEmpty());
        QVERIFY(b->calls.isEmpty());

        // cancelTransfer reaches every Space
        controller->cancelTransfer(QStringLiteral("t9"));
        QCOMPARE(a->calls, QStringList({QStringLiteral("cancel(t9)")}));
        QCOMPARE(b->calls, QStringList({QStringLiteral("cancel(t9)")}));

        // a Space whose service is detached: its root still answers from the store, calls into it are unreachable
        QVERIFY(store->upsert(storedItem(QStringLiteral("b-other"), QStringLiteral("space-b"), rootB, QStringLiteral("other"))) > 0);
        controller->detachSpace(QStringLiteral("space-b"));
        QVERIFY(!itemError(controller, rootB));
        QCOMPARE(itemError(controller, QStringLiteral("b-other")).code, ErrorCode::ServerUnreachable);
        listContainer(controller, rootB, {}, &error, &next);
        QCOMPARE(error.code, ErrorCode::ServerUnreachable);
    }

    void testPerformActionGroupsBySpace()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        ItemStore *store = controller->store();
        for (const auto &[id, spaceId] : {std::pair{QStringLiteral("a1"), QStringLiteral("space-a")},
                 std::pair{QStringLiteral("a2"), QStringLiteral("space-a")}, std::pair{QStringLiteral("b1"), QStringLiteral("space-b")}}) {
            QVERIFY(store->upsert(storedItem(id, spaceId, FakeSpaceService::rootId(spaceId), id)) > 0);
        }
        FakeSpaceService *a = service(QStringLiteral("space-a"));
        FakeSpaceService *b = service(QStringLiteral("space-b"));
        a->calls.clear();
        b->calls.clear();

        const auto perform = [&](const QStringList &ids) {
            Error result{ErrorCode::Unsupported, QStringLiteral("not called"), {}};
            int calls = 0;
            controller->performAction(QStringLiteral("pin"), ids, [&](const Error &e) {
                ++calls;
                result = e;
            });
            [&] { QCOMPARE(calls, 1); }();
            return result;
        };

        QVERIFY(!perform({QStringLiteral("b1"), QStringLiteral("a1"), QStringLiteral("a2")}));
        QCOMPARE(a->calls, QStringList({QStringLiteral("action(pin: a1,a2)")}));
        QCOMPARE(b->calls, QStringList({QStringLiteral("action(pin: b1)")}));

        // the first error, in the order the Spaces first appear, wins
        a->config.actionError = {ErrorCode::NotPermitted, QStringLiteral("a"), {}};
        b->config.actionError = {ErrorCode::DeletionRejected, QStringLiteral("b"), {}};
        QCOMPARE(perform({QStringLiteral("b1"), QStringLiteral("a1")}).code, ErrorCode::DeletionRejected);
        QCOMPARE(perform({QStringLiteral("a1"), QStringLiteral("b1")}).code, ErrorCode::NotPermitted);
        b->config.actionError = {};
        QCOMPARE(perform({QStringLiteral("b1"), QStringLiteral("a1")}).code, ErrorCode::NotPermitted);

        // an unknown id fails the whole action before any Space is called
        a->calls.clear();
        b->calls.clear();
        QCOMPARE(perform({QStringLiteral("a1"), QStringLiteral("unknown")}).code, ErrorCode::NoSuchItem);
        QVERIFY(a->calls.isEmpty());
        QVERIFY(b->calls.isEmpty());
        QVERIFY(!perform({}));
    }

    void testWorkingSetPaging()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        _serviceConfigs[QStringLiteral("space-a")].writable = true;
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        ItemStore *store = controller->store();

        const int extra = 10;
        {
            ItemStore::Transaction transaction(*store);
            for (int i = 0; i < DomainController::pageSize + extra; ++i) {
                const QString spaceId = i % 2 ? QStringLiteral("space-b") : QStringLiteral("space-a");
                const QString id = QStringLiteral("item-%1").arg(i, 4, 10, QLatin1Char('0'));
                QVERIFY(store->upsert(storedItem(id, spaceId, FakeSpaceService::rootId(spaceId), id)) > 0);
            }
            QVERIFY(transaction.commit());
        }
        const int total = DomainController::pageSize + extra + 2; // and the two Space roots
        const int signalsBefore = _host->workingSetSignals();

        Error error;
        QByteArray next;
        const auto first = listContainer(controller, workingSetId(), {}, &error, &next);
        QVERIFY(!error);
        QCOMPARE(first.size(), DomainController::pageSize);
        QVERIFY(!next.isEmpty());
        QByteArray storeUuid;
        qint64 startSeq = -1;
        QString lastId;
        QVERIFY(decodePageToken(next, &storeUuid, &startSeq, &lastId));
        QCOMPARE(storeUuid, store->storeUuid().toUtf8());
        QCOMPARE(startSeq, store->currentSeq());
        QCOMPARE(lastId, first.last().id);

        // the writability of each item's own Space
        for (const auto &item : first) {
            if (item.parentId == rootContainerId()) {
                continue;
            }
            const bool inA = store->spaceIdFor(item.id) == QStringLiteral("space-a");
            QCOMPARE(item.caps.testFlag(Capability::AllowsWriting), inA);
        }

        // a row of the next page goes in between
        const auto remaining = store->workingSet(lastId, -1);
        QCOMPARE(remaining.size(), total - DomainController::pageSize);
        const QString removedId = remaining.at(1).id;
        QVERIFY(store->tombstone(removedId) > 0);

        const auto second = listContainer(controller, workingSetId(), next, &error, &next);
        QVERIFY(!error);
        QVERIFY(next.isEmpty());
        QCOMPARE(second.size(), remaining.size() - 1);
        for (const auto &item : second) {
            QVERIFY(item.id != removedId);
        }
        // it changed while enumerated: the change feed has the rest
        QCOMPARE(_host->workingSetSignals(), signalsBefore + 1);

        // an unchanged enumeration signals nothing
        listContainer(controller, workingSetId(), {}, &error, &next);
        while (!next.isEmpty()) {
            listContainer(controller, workingSetId(), next, &error, &next);
            QVERIFY(!error);
        }
        QCOMPARE(_host->workingSetSignals(), signalsBefore + 1);

        // foreign or malformed tokens
        listContainer(controller, workingSetId(), encodePageToken("other-store", 0, QString()), &error, &next);
        QCOMPARE(error.code, ErrorCode::PageExpired);
        listContainer(controller, workingSetId(), QByteArrayLiteral("garbage"), &error, &next);
        QCOMPARE(error.code, ErrorCode::PageExpired);
    }

    void testAnchorsAndChanges()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        _serviceConfigs[QStringLiteral("space-a")].writable = true;
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        ItemStore *store = controller->store();
        const QString rootA = FakeSpaceService::rootId(QStringLiteral("space-a"));
        const QString rootB = FakeSpaceService::rootId(QStringLiteral("space-b"));
        QVERIFY(store->upsert(storedItem(QStringLiteral("gone"), QStringLiteral("space-b"), rootB, QStringLiteral("gone"))) > 0);

        // the store's anchor for every container
        for (const auto &container : {rootContainerId(), workingSetId(), rootA, QStringLiteral("unknown")}) {
            QByteArray anchor;
            controller->currentSyncAnchor(container, [&](const Error &error, const QByteArray &a) {
                QVERIFY(!error);
                anchor = a;
            });
            QCOMPARE(anchor, store->currentAnchor());
        }
        const QByteArray anchor = store->currentAnchor();

        QVERIFY(store->upsert(storedItem(QStringLiteral("a-new"), QStringLiteral("space-a"), rootA, QStringLiteral("new"))) > 0);
        QVERIFY(store->upsert(storedItem(QStringLiteral("b-new"), QStringLiteral("space-b"), rootB, QStringLiteral("new"))) > 0);
        QVERIFY(store->tombstone(QStringLiteral("gone")) > 0);

        struct Changes
        {
            Error error;
            QList<Item> updated;
            QStringList deleted;
            QByteArray newAnchor;
            bool moreComing = false;
        };
        const auto changes = [&](const QString &container, const QByteArray &from, qint64 limit) {
            Changes result;
            result.error = {ErrorCode::Unsupported, QStringLiteral("not called"), {}};
            controller->enumerateChanges(container, from, limit,
                [&](const Error &e, const QList<Item> &u, const QStringList &d, const QByteArray &n, bool m) { result = {e, u, d, n, m}; });
            return result;
        };

        auto all = changes(workingSetId(), anchor, 100);
        QVERIFY(!all.error);
        QCOMPARE(all.updated.size(), 2);
        QCOMPARE(all.updated.at(0), toItem(*store->item(QStringLiteral("a-new")), true));
        QCOMPARE(all.updated.at(1), toItem(*store->item(QStringLiteral("b-new")), false));
        QCOMPARE(all.deleted, QStringList({QStringLiteral("gone")}));
        QCOMPARE(all.newAnchor, store->currentAnchor());
        QVERIFY(!all.moreComing);

        auto partial = changes(workingSetId(), anchor, 1);
        QVERIFY(!partial.error);
        QCOMPARE(partial.updated.size() + partial.deleted.size(), 1);
        QVERIFY(partial.moreComing);

        // other containers have no change feed
        QCOMPARE(changes(rootContainerId(), anchor, 100).error.code, ErrorCode::SyncAnchorExpired);
        QCOMPARE(changes(rootA, anchor, 100).error.code, ErrorCode::SyncAnchorExpired);
        // foreign anchors are expired
        QCOMPARE(changes(workingSetId(), QByteArrayLiteral("other-store|1"), 100).error.code, ErrorCode::SyncAnchorExpired);
    }

    void testMaterializedItemsBatches()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        ItemStore *store = controller->store();
        const QString rootA = FakeSpaceService::rootId(QStringLiteral("space-a"));
        for (const auto &id : {QStringLiteral("f1"), QStringLiteral("f2"), QStringLiteral("f3")}) {
            QVERIFY(store->upsert(storedItem(id, QStringLiteral("space-a"), rootA, id)) > 0);
        }
        const auto materialized = [&] {
            auto ids = store->materializedDescendants(rootA);
            ids.sort();
            return ids;
        };

        int done = 0;
        controller->materializedItemsChanged({QStringLiteral("f1")}, false, [&] { ++done; });
        QCOMPARE(done, 1);
        // nothing applied before the last batch
        QVERIFY(materialized().isEmpty());
        controller->materializedItemsChanged({QStringLiteral("f2")}, true, [&] { ++done; });
        QCOMPARE(done, 2);
        QCOMPARE(materialized(), QStringList({QStringLiteral("f1"), QStringLiteral("f2")}));
        // the next set replaces it
        controller->materializedItemsChanged({QStringLiteral("f3")}, true, [&] { ++done; });
        QCOMPARE(materialized(), QStringList({QStringLiteral("f3")}));
        controller->materializedItemsChanged({}, true, [&] { ++done; });
        QVERIFY(materialized().isEmpty());
        QCOMPARE(done, 4);
    }

    void testAboutToQuit()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        QPointer<FakeSpaceService> a = service(QStringLiteral("space-a"));
        QPointer<FakeSpaceService> b = service(QStringLiteral("space-b"));
        QPointer<FakeHost> host = _host;
        host->calls.clear();

        QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit"));
        QCOMPARE(a->calls.last(), QStringLiteral("stop"));
        QCOMPARE(b->calls.last(), QStringLiteral("stop"));
        QCOMPARE(host->calls,
            QStringList({QStringLiteral("disconnectDomain(%1 is not running, temporary)").arg(Theme::instance()->appNameGUI()),
                QStringLiteral("connectBackend(nullptr)")}));
        // the store is closed, requests are refused, nothing is removed
        QCOMPARE(controller->store()->currentSeq(), qint64(-1));
        QVERIFY(QFileInfo::exists(itemsDbPath(account)));
        controller->currentSyncAnchor(workingSetId(), [](const Error &error, const QByteArray &) { QCOMPARE(error.code, ErrorCode::ServerUnreachable); });
        auto late = attach(controller, account, QStringLiteral("space-c"), QStringLiteral("C"));
        QCOMPARE(late->calls, 1);
        QVERIFY(!late->error.isEmpty());
        // Vfs::stop() after the quit is harmless
        controller->detachSpace(QStringLiteral("space-a"));

        processDeferredDeletes();
        QVERIFY(!controller);
        QVERIFY(!a);
        QVERIFY(!b);
        QVERIFY(!host);
    }

    void testAccountDestroyed()
    {
        // (the test helpers' accounts are never deleted)
        auto *account = new Account(QUuid::createUuid(), QStringLiteral("admin"), QUrl(QStringLiteral("http://localhost/owncloud")));
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QPointer<FakeSpaceService> a = service(QStringLiteral("space-a"));
        QPointer<FakeHost> host = _host;
        host->calls.clear();

        delete account;
        // shut down like at quit, but the domain is not disconnected
        QCOMPARE(a->calls.last(), QStringLiteral("stop"));
        QCOMPARE(host->calls, QStringList({QStringLiteral("connectBackend(nullptr)")}));
        processDeferredDeletes();
        QVERIFY(!controller);
        QVERIFY(!a);
        QVERIFY(!host);
    }

    void testNoDeletionInsideHostSignals()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QPointer<FakeHost> host = _host;

        // connectBackend(nullptr) in the removal emits backendDisconnected synchronously
        int disconnected = 0;
        connect(host, &FileProviderHost::backendDisconnected, this, [&] {
            ++disconnected;
            QVERIFY(controller);
            QVERIFY(host);
            QCOMPARE(controller->host(), host.data());
        });
        controller->removeSpace(QStringLiteral("space-a"), {});
        QCOMPARE(disconnected, 1);
        QVERIFY(controller);
        QVERIFY(host);
        processDeferredDeletes();
        QVERIFY(!controller);
        QVERIFY(!host);

        // a removal from inside a host signal
        controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        host = _host;
        connect(host, &FileProviderHost::backendConnected, this, [&] { controller->removeSpace(QStringLiteral("space-b"), {}); });
        host->connectBackend(controller);
        QVERIFY(controller);
        QVERIFY(host);
        processDeferredDeletes();
        QVERIFY(!controller);
        QVERIFY(!host);
    }

    void testHostState()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);

        // pushed before the attach: given to the new service
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Offline);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        FakeSpaceService *a = service(QStringLiteral("space-a"));
        QCOMPARE(a->hostStates, QList<Vfs::HostState>({Vfs::HostState::Offline}));
        _host->calls.clear();

        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Online);
        QCOMPARE(a->hostStates.last(), Vfs::HostState::Online);
        QCOMPARE(_host->calls,
            QStringList({QStringLiteral("reconnectDomain()"), QStringLiteral("signalErrorResolved(%1)").arg(static_cast<int>(ErrorCode::ServerUnreachable))}));

        // no transition: nothing more
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Online);
        QCOMPARE(_host->calls.size(), 2);
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::SignedOut);
        QCOMPARE(a->hostStates.last(), Vfs::HostState::SignedOut);
        QCOMPARE(_host->calls.size(), 2);
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Paused);
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Online);
        QCOMPARE(_host->count(QStringLiteral("reconnectDomain()")), 2);
        QCOMPARE(a->hostStates.size(), 6);
    }

    void testSpaceStateAndScanTriggers()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        Account *account = accountState->account();
        QVERIFY(serveDrives(account, {{QStringLiteral("space-a"), QStringLiteral("\"1\"")}, {QStringLiteral("space-b"), QStringLiteral("\"1\"")}}));
        Q_EMIT account->credentialsFetched();
        QTRY_VERIFY(account->spacesManager()->space(QStringLiteral("space-b")));

        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        FakeSpaceService *a = service(QStringLiteral("space-a"));
        FakeSpaceService *b = service(QStringLiteral("space-b"));
        // once after start()
        QCOMPARE(a->scans, 1);
        QCOMPARE(b->scans, 1);

        // the backend state, by Space
        QSignalSpy states(controller, &DomainController::spaceStateChanged);
        Q_EMIT b->stateChanged(Vfs::BackendState::Busy, QStringLiteral("scanning"));
        QCOMPARE(states.size(), 1);
        QCOMPARE(states.first().at(0).toString(), QStringLiteral("space-b"));
        QCOMPARE(states.first().at(1).value<Vfs::BackendState>(), Vfs::BackendState::Busy);
        QCOMPARE(states.first().at(2).toString(), QStringLiteral("scanning"));

        // the extension (re)connects: every Space scans
        _host->connectBackend(controller);
        QCOMPARE(a->scans, 2);
        QCOMPARE(b->scans, 2);

        // SpacesManager::spaceChanged: only that Space
        QVERIFY(serveDrives(account, {{QStringLiteral("space-a"), QStringLiteral("\"1\"")}, {QStringLiteral("space-b"), QStringLiteral("\"2\"")}}));
        QSignalSpy changed(account->spacesManager(), &GraphApi::SpacesManager::spaceChanged);
        Q_EMIT account->credentialsFetched();
        QTRY_COMPARE(changed.size(), 1);
        QCOMPARE(a->scans, 2);
        QCOMPARE(b->scans, 3);

        // a detached Space is heard no more
        controller->detachSpace(QStringLiteral("space-b"));
        Q_EMIT b->stateChanged(Vfs::BackendState::Idle, {});
        QCOMPARE(states.size(), 1);
    }

    void testOfflineSpaceServiceByDefault()
    {
        DomainController::setSpaceServiceFactory({});
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);

        auto result = attach(controller, account, QStringLiteral("space-a"), QStringLiteral("Personal"));
        QVERIFY(result->ok());
        QCOMPARE(result->root, rootPath + QStringLiteral("/Personal/"));
        QVERIFY(_servicesCreated.isEmpty());

        // its root isn't stored: not listed, and its id is unknown
        Error error;
        QByteArray next;
        QVERIFY(listContainer(controller, rootContainerId(), {}, &error, &next).isEmpty());
        QVERIFY(!error);
        QCOMPARE(itemError(controller, OfflineSpaceService::rootItemId(QStringLiteral("space-a"))).code, ErrorCode::NoSuchItem);
        // it writes nothing
        QVERIFY(controller->store()->workingSet({}, -1).isEmpty());
        QCOMPARE(controller->store()->space(QStringLiteral("space-a"))->folderName, QStringLiteral("Personal"));
        QVERIFY(controller->store()->space(QStringLiteral("space-a"))->rootItemId.isEmpty());

        // the service itself
        SpaceRow row;
        row.spaceId = QStringLiteral("space-x");
        row.folderName = QStringLiteral("Offline");
        OfflineSpaceService offline(row, nullptr);
        Item root;
        offline.start([&](const Error &e, const Item &item) {
            error = e;
            root = item;
        });
        QVERIFY(!error);
        QCOMPARE(root.id, QStringLiteral("offline:space-x"));
        QCOMPARE(root.parentId, rootContainerId());
        QCOMPARE(root.name, QStringLiteral("Offline"));
        QVERIFY(root.isDir);
        QCOMPARE(root.caps, FileProvider::Capabilities(Capability::AllowsReading | Capability::AllowsContentEnumerating));
        offline.itemForIdentifier(root.id, [&](const Error &e, const Item &) { error = e; });
        QCOMPARE(error.code, ErrorCode::ServerUnreachable);
        offline.enumerateItems(root.id, {}, [&](const Error &e, const QList<Item> &, const QByteArray &) { error = e; });
        QCOMPARE(error.code, ErrorCode::ServerUnreachable);
        const int fd = makeDescriptor();
        offline.fetchContents(root.id, {}, fd, QStringLiteral("t"), [&](const Error &e, const Item &) { error = e; });
        QCOMPARE(error.code, ErrorCode::ServerUnreachable);
        QVERIFY(!isOpen(fd));
    }

    void testStartReconnectsTheDomain()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit"));
        processDeferredDeletes();
        QVERIFY(!controller);

        // the relaunch undoes the quit's temporary disconnection before serving the extension
        controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        const auto reconnect = _host->calls.indexOf(QStringLiteral("reconnectDomain()"));
        QVERIFY(reconnect > _host->calls.indexOf(QStringLiteral("domainRootPath()")));
        QVERIFY(reconnect < _host->calls.indexOf(QStringLiteral("connectBackend()")));
        QCOMPARE(_host->count(QStringLiteral("reconnectDomain()")), 1);
    }

    void testRemoveWhileAttachWaitsOnAddDomain()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        _hostConfig.deferred = true;

        auto result = attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"));
        QPointer<FakeHost> host = _host;
        bool removed = false;
        controller->removeSpace(QStringLiteral("space-a"), [&] { removed = true; });
        QVERIFY(removed);
        QCOMPARE(host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), 0);

        // the attach finishes (detached), then the unused domain goes
        host->releaseAll();
        QCOMPARE(result->calls, 1);
        QVERIFY(!result->error.isEmpty());
        QCOMPARE(host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), 1);
        QCOMPARE(host->calls.last(), QStringLiteral("connectBackend(nullptr)"));
        QVERIFY(!QFileInfo::exists(itemsDbPath(account)));
        QVERIFY(_services.isEmpty());
        processDeferredDeletes();
        QVERIFY(!controller);
        QVERIFY(!host);
    }

    void testRemoveWhileStarting()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        _serviceConfigs[QStringLiteral("space-a")].deferStart = true;

        auto result = attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"));
        QVERIFY(!result->done());
        controller->removeSpace(QStringLiteral("space-a"), {});
        QCOMPARE(result->calls, 1);
        QVERIFY(!result->error.isEmpty());
        QCOMPARE(_host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), 1);
        QVERIFY(!QFileInfo::exists(itemsDbPath(account)));
        processDeferredDeletes();
        QVERIFY(!controller);
    }

    void testOneDomainRemovalAtATime()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QPointer<FakeHost> host = _host;
        host->config.deferred = true;

        // the last Space goes: removal in flight; b arrives and goes again meanwhile
        bool removedA = false;
        controller->removeSpace(QStringLiteral("space-a"), [&] { removedA = true; });
        auto attachB = attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"));
        bool removedB = false;
        controller->removeSpace(QStringLiteral("space-b"), [&] { removedB = true; });
        QVERIFY(removedB);
        QCOMPARE(attachB->calls, 1);
        QVERIFY(!attachB->error.isEmpty());
        QCOMPARE(host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), 1);

        host->releaseAll();
        QVERIFY(removedA);
        QCOMPARE(host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), 1);
        QCOMPARE(host->count(QStringLiteral("addDomain(%1)").arg(domainDisplayName(account))), 1);
        QVERIFY(!QFileInfo::exists(itemsDbPath(account)));
        processDeferredDeletes();
        QVERIFY(!controller);
    }

    void testRemoveSpaceOpensTheStore()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit"));
        processDeferredDeletes();
        QVERIFY(!controller);
        const int hostsBefore = _hostsCreated;

        // a launch where neither Space attaches: removing them still removes their rows, and the last one the domain
        controller = DomainController::forAccount(account);
        controller->removeSpace(QStringLiteral("space-a"), {});
        QCOMPARE(controller->store()->spaces().size(), 1);
        QCOMPARE(controller->store()->spaces().first().spaceId, QStringLiteral("space-b"));
        QVERIFY(QFileInfo::exists(itemsDbPath(account)));
        QCOMPARE(_hostsCreated, hostsBefore);

        controller->removeSpace(QStringLiteral("space-b"), {});
        QCOMPARE(_hostsCreated, hostsBefore + 1);
        QCOMPARE(_host->calls, QStringList({QStringLiteral("removeDomain(PreserveDirtyUserData)"), QStringLiteral("connectBackend(nullptr)")}));
        QVERIFY(!QFileInfo::exists(itemsDbPath(account)));
        processDeferredDeletes();
        QVERIFY(!controller);
    }

    void testRemoveSpaceKeepsAnUnreadableStore()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit"));
        processDeferredDeletes();
        for (const auto &suffix : {QString(), QStringLiteral("-wal"), QStringLiteral("-shm")}) {
            QFile::remove(itemsDbPath(account) + suffix);
        }
        {
            QFile file(itemsDbPath(account));
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("not a database");
        }
        const int hostsBefore = _hostsCreated;

        controller = DomainController::forAccount(account);
        bool removed = false;
        controller->removeSpace(QStringLiteral("space-a"), [&] { removed = true; });
        QVERIFY(removed);
        // its rows can't be read: the file and the domain stay
        QCOMPARE(_hostsCreated, hostsBefore);
        QFile file(itemsDbPath(account));
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), QByteArrayLiteral("not a database"));
    }

    void testMaterializedSetIsPerConnection()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        ItemStore *store = controller->store();
        const QString rootA = FakeSpaceService::rootId(QStringLiteral("space-a"));
        for (const auto &id : {QStringLiteral("f1"), QStringLiteral("f2")}) {
            QVERIFY(store->upsert(storedItem(id, QStringLiteral("space-a"), rootA, id)) > 0);
        }

        // the connection drops mid-set: the next set starts afresh
        controller->materializedItemsChanged({QStringLiteral("f1")}, false, [] { });
        _host->connectBackend(nullptr);
        controller->materializedItemsChanged({QStringLiteral("f2")}, true, [] { });
        QCOMPARE(store->materializedDescendants(rootA), QStringList({QStringLiteral("f2")}));

        // and so when a new connection arrives
        controller->materializedItemsChanged({QStringLiteral("f1")}, false, [] { });
        _host->connectBackend(controller);
        controller->materializedItemsChanged({}, true, [] { });
        QVERIFY(store->materializedDescendants(rootA).isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestDomainController)
#include "testdomaincontroller.moc"
