// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "domaincontroller.h"
#include "fileproviderhost.h"
#include "fileproviderhost_loopback.h"
#include "fptypes.h"
#include "itemconversion.h"
#include "itemstore.h"
#include "spacebackend.h"
#include "spaceservice.h"

#include "common/fileproviderpreserveddata.h"
#include "common/version.h"
#include "configfile.h"
#include "libsync/graphapi/spacesmanager.h"
#include "theme.h"

#include "testutils/syncenginetestutils.h"
#include "testutils/testutils.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QtTest>

#include <QSemaphore>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <memory>
#include <optional>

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

/// What the system knows of the domain, shared by every host a test creates (a retired controller's host and its successor's).
struct DomainModel
{
    bool exists = false;
    int addInFlight = 0;
    int removeInFlight = 0;
    int maxRemoveInFlight = 0;
    /// addDomain() while a removal ran, or removeDomain() while an addDomain() ran
    int overlaps = 0;
};

/// A host whose completions run at once, or, when deferred, only on release.
class FakeHost : public FileProviderHost
{
public:
    struct Config
    {
        bool deferred = false;
        QString addDomainError;
        QString rootPathError;
        /// the domain root domainRootPath() answers; empty: rootPath
        QString root;
        QString removeError;
        QString preservedPath;
        /// when set, the host tracks the domain's existence and the operations in flight
        std::shared_ptr<DomainModel> model;
        /// what domainUserEnabled() reads (the user's switch in System Settings)
        bool userEnabled = true;
        QString userEnabledError;
        /// evictItem() fails for these ids
        QSet<QString> evictFailures;
        /// what waitForChangesBelow() completes with (empty: every change below was handed over)
        QString waitError;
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
        if (const auto &m = config.model) {
            ++m->addInFlight;
            m->overlaps += m->removeInFlight > 0;
        }
        complete([this, completion] {
            if (const auto &m = config.model) {
                --m->addInFlight;
                m->exists = m->exists || config.addDomainError.isEmpty();
            }
            completion(config.addDomainError);
        });
    }
    void removeDomain(RemovalMode mode, std::function<void(const QString &error, const QString &preservedPath)> completion) override
    {
        calls.append(QStringLiteral("removeDomain(%1)").arg(QString::fromUtf8(QMetaEnum::fromType<RemovalMode>().valueToKey(static_cast<int>(mode)))));
        if (const auto &m = config.model) {
            m->maxRemoveInFlight = std::max(m->maxRemoveInFlight, ++m->removeInFlight);
            m->overlaps += m->addInFlight > 0;
        }
        complete([this, completion] {
            if (const auto &m = config.model) {
                --m->removeInFlight;
                m->exists = m->exists && !config.removeError.isEmpty();
            }
            completion(config.removeError, config.preservedPath);
        });
    }
    void domainRootPath(std::function<void(const QString &error, const QString &path)> completion) override
    {
        calls.append(QStringLiteral("domainRootPath()"));
        complete([this, completion] {
            if (config.rootPathError.isEmpty()) {
                completion({}, config.root.isEmpty() ? rootPath : config.root);
            } else {
                completion(config.rootPathError, {});
            }
        });
    }
    // counted, not in calls: the domain setup sequences pinned below stay as they were
    void domainUserEnabled(std::function<void(const QString &error, bool enabled)> completion) override
    {
        ++userEnabledQueries;
        complete([this, completion] { completion(config.userEnabledError, config.userEnabledError.isEmpty() && config.userEnabled); });
    }
    void openProviderSettings() override { calls.append(QStringLiteral("openProviderSettings()")); }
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
        completion(config.evictFailures.contains(id) ? Error{ErrorCode::CannotSynchronize, QStringLiteral("refused"), {}} : Error{});
    }
    void requestDownload(const QString &id) override { calls.append(QStringLiteral("requestDownload(%1)").arg(id)); }
    void waitForChangesBelow(const QString &id, std::function<void(const QString &error)> completion) override
    {
        calls.append(QStringLiteral("waitForChangesBelow(%1)").arg(id));
        complete([this, completion] { completion(config.waitError); }, QStringLiteral("waitForChangesBelow"));
    }
    void disconnectDomain(const QString &reason, bool temporary) override
    {
        calls.append(QStringLiteral("disconnectDomain(%1, %2)").arg(reason, temporary ? QStringLiteral("temporary") : QStringLiteral("permanent")));
        if (onDisconnectDomain) {
            onDisconnectDomain();
        }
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
        pendingKinds.removeFirst();
        completion();
        return true;
    }
    void releaseAll()
    {
        while (releaseOne()) { }
    }

    int count(const QString &call) const { return calls.count(call); }
    int workingSetSignals() const { return count(QStringLiteral("signalEnumerator(%1)").arg(workingSetId())); }

    /// Plays the user switching the domain on or off in System Settings (the next reading, and the change signal).
    void switchByUser(bool enabled)
    {
        config.userEnabled = enabled;
        Q_EMIT domainUserEnabledChanged(enabled);
    }

    QString domainId;
    Config config;
    QStringList calls;
    int userEnabledQueries = 0;
    /// runs inside disconnectDomain()
    std::function<void()> onDisconnectDomain;
    BackendService *backend = nullptr;
    QList<std::function<void()>> pending;
    /// per pending completion, what it answers (only the barrier is named: it can't be called off)
    QStringList pendingKinds;

private:
    void complete(std::function<void()> completion, const QString &kind = {})
    {
        if (config.deferred) {
            pending.append(std::move(completion));
            pendingKinds.append(kind);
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
        /// performAction() completes only on finishActions()
        bool deferAction = false;
        /// stop() leaves a pending start() pending, as a service that ignores the contract would: finishStart() answers it late
        bool keepStartOnStop = false;
        /// setHostState() to a state other than Online ends a pending start() with ServerUnreachable at once, as SpaceBackend does
        bool endStartWhenLeavingOnline = false;
        /// modifyItem() replies with the stored item (as SpaceBackend does); else with an empty one
        bool replyItem = false;
        /// what createItem() replies with
        Error createError;
        /// enumerateItems() serves two pages: the first with a page token of the store's seq then, the next one the last
        bool twoPages = false;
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
        if (config.keepStartOnStop) {
            return;
        }
        if (auto completion = std::exchange(pendingStart, {})) {
            completion({ErrorCode::ServerUnreachable, QStringLiteral("stopped"), {}}, {});
        }
    }
    void requestScan() override { ++scans; }
    void setHostState(Vfs::HostState state) override
    {
        hostStates.append(state);
        if (config.endStartWhenLeavingOnline && state != Vfs::HostState::Online) {
            if (auto completion = std::exchange(pendingStart, {})) {
                completion({ErrorCode::ServerUnreachable, QStringLiteral("the host is not online"), {}}, {});
            }
        }
    }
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
        if (config.twoPages && page.isEmpty()) {
            completion({}, {}, encodePageToken(store->storeUuid().toUtf8(), store->currentSeq(), QStringLiteral("first")));
            return;
        }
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
        completion(config.createError, {}, 0, false);
    }
    void modifyItem(const Item &item, const ItemVersion &, quint64, int fd, quint64, const QString &, WriteCompletion completion) override
    {
        calls.append(QStringLiteral("modify(%1, %2)").arg(item.id, item.parentId));
        if (fd >= 0) {
            ::close(fd);
        }
        if (config.replyItem) {
            if (const auto stored = store->item(item.id)) {
                completion({}, toItem(*stored, writable()), 0, false);
                return;
            }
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
        if (config.deferAction) {
            pendingActions.append(completion);
            return;
        }
        completion(config.actionError);
    }
    void finishActions()
    {
        const auto completions = std::exchange(pendingActions, {});
        for (const auto &completion : completions) {
            completion(config.actionError);
        }
    }

    SpaceRow row;
    ItemStore *store;
    Config config;
    QStringList calls;
    int scans = 0;
    QList<Vfs::HostState> hostStates;
    std::function<void(const Error &, const Item &)> pendingStart;
    Item pendingRoot;
    QList<ErrorCompletion> pendingActions;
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

/// The local check of a removed Space runs on a worker thread (see "Removing a Space" (b)): until it ended; false when it didn't.
bool localCheckEnds(DomainController *controller)
{
    QPointer<DomainController> guard(controller);
    return QTest::qWaitFor([&] { return !guard || !guard->isCheckingLocalContent(); }, 5000);
}

/** A local check hook that records where the checks ran and holds each one until released. Released and reset when it goes, so that
 * no worker thread waits beyond the test.
 */
struct HeldLocalCheck
{
    struct State
    {
        QSemaphore entered;
        QSemaphore release;
        QMutex mutex;
        QStringList roots;
        int onMainThread = 0;
    };

    explicit HeldLocalCheck(bool hold)
        : state(std::make_shared<State>())
    {
        DomainController::setLocalCheckHook([state = state, hold, main = QCoreApplication::instance()->thread()](const QString &root) {
            {
                QMutexLocker lock(&state->mutex);
                state->roots.append(root);
                state->onMainThread += QThread::currentThread() == main;
            }
            state->entered.release();
            if (hold) {
                state->release.acquire();
            }
            return 0;
        });
    }
    ~HeldLocalCheck()
    {
        DomainController::setLocalCheckHook({});
        // more than any test starts
        state->release.release(100);
    }
    /// A check reached the hook (on its worker thread).
    bool waitEntered() { return state->entered.tryAcquire(1, 5000); }
    void releaseOne() { state->release.release(); }
    QStringList roots() const
    {
        QMutexLocker lock(&state->mutex);
        return state->roots;
    }
    int onMainThread() const
    {
        QMutexLocker lock(&state->mutex);
        return state->onMainThread;
    }

    std::shared_ptr<State> state;
};

/// A FakeHost that also writes the barriers and removals it is asked for to a log shared with the test: the host goes with its
/// controller, the log stays.
class LoggingHost : public FakeHost
{
public:
    LoggingHost(const QString &domainId, const Config &config, std::shared_ptr<QStringList> log, QObject *parent)
        : FakeHost(domainId, config, parent)
        , _log(std::move(log))
    {
    }
    void waitForChangesBelow(const QString &id, std::function<void(const QString &error)> completion) override
    {
        _log->append(QStringLiteral("wait:") + id);
        FakeHost::waitForChangesBelow(id, std::move(completion));
    }
    void removeDomain(RemovalMode mode, std::function<void(const QString &error, const QString &preservedPath)> completion) override
    {
        _log->append(QStringLiteral("removeDomain"));
        FakeHost::removeDomain(mode, std::move(completion));
    }

private:
    std::shared_ptr<QStringList> _log;
};

/** Every answer of the local checks of a test (the done hook) and, while installed, a hook that sleeps on the worker thread as the
 * test's seed says and returns the errno the test says for the folder. Reset when it goes.
 */
struct RecordedLocalChecks
{
    struct State
    {
        QMutex mutex;
        QRandomGenerator rng;
        /// folder name ("A") → errno its lstat fails with
        QHash<QString, int> errnos;
        int maxDelayMs = 0;
        int started = 0;
        int ended = 0;
        int onMainThread = 0;
        /// answers by folder name
        QMultiHash<QString, QString> answers;
    };

    explicit RecordedLocalChecks(quint32 seed, int maxDelayMs, const QHash<QString, int> &errnos)
        : state(std::make_shared<State>())
    {
        state->rng.seed(seed);
        state->maxDelayMs = maxDelayMs;
        state->errnos = errnos;
        DomainController::setLocalCheckHook([state = state, main = QCoreApplication::instance()->thread()](const QString &root) {
            int delay = 0;
            int error = 0;
            {
                QMutexLocker lock(&state->mutex);
                ++state->started;
                state->onMainThread += QThread::currentThread() == main;
                delay = state->maxDelayMs > 0 && state->rng.bounded(3) != 0 ? static_cast<int>(state->rng.bounded(state->maxDelayMs + 1)) : 0;
                error = state->errnos.value(root.section(QLatin1Char('/'), -2, -2));
            }
            if (delay) {
                QThread::msleep(delay);
            }
            return error;
        });
        DomainController::setLocalCheckDoneHook([state = state](const QString &root, const QString &localOnly) {
            QMutexLocker lock(&state->mutex);
            ++state->ended;
            state->answers.insert(root.section(QLatin1Char('/'), -2, -2), localOnly);
        });
    }
    ~RecordedLocalChecks()
    {
        DomainController::setLocalCheckHook({});
        DomainController::setLocalCheckDoneHook({});
    }
    /// every check that started has answered (its worker is done with the test's data)
    bool allEnded() const
    {
        return QTest::qWaitFor(
            [&] {
                QMutexLocker lock(&state->mutex);
                return state->started == state->ended;
            },
            5000);
    }
    int started() const
    {
        QMutexLocker lock(&state->mutex);
        return state->started;
    }
    QStringList answers(const QString &folder) const
    {
        QMutexLocker lock(&state->mutex);
        return state->answers.values(folder);
    }

    std::shared_ptr<State> state;
};

/// The line calls name (a call, not the function's definition or a comment).
bool lineCalls(const QString &line, const QString &name)
{
    const QString code = line.section(QStringLiteral("//"), 0, 0);
    return code.contains(name) && !code.trimmed().startsWith(QLatin1Char('*'));
}

/// The lines of a source file of the plugin.
QStringList sourceLines(const QString &relPath)
{
    QFile source(QStringLiteral(SOURCEDIR "/src/plugins/vfs/mac/") + relPath);
    if (!source.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return {};
    }
    return QString::fromUtf8(source.readAll()).split(QLatin1Char('\n'));
}

/// The line range [first, last] of the function whose definition starts with signature, by its braces; {-1, -1} when not found.
std::pair<int, int> functionLines(const QStringList &lines, const QString &signature)
{
    for (int i = 0; i < lines.size(); ++i) {
        if (!lines.at(i).startsWith(signature)) {
            continue;
        }
        int depth = 0;
        bool opened = false;
        for (int j = i; j < lines.size(); ++j) {
            for (const QChar c : lines.at(j)) {
                if (c == QLatin1Char('{')) {
                    ++depth;
                    opened = true;
                } else if (c == QLatin1Char('}')) {
                    --depth;
                }
            }
            if (opened && depth == 0) {
                return {i, j};
            }
        }
    }
    return {-1, -1};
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

    /** Plays the system catching up with the change feed: an enumerateChanges() from the store's current anchor, which tells the
     * controller that the system has everything (deliver before delete). Returns the error.
     */
    static Error deliverAll(DomainController *controller)
    {
        Error result{ErrorCode::Unsupported, QStringLiteral("not called"), {}};
        controller->enumerateChanges(workingSetId(), controller->store()->currentAnchor(), 1000,
            [&](const Error &error, const QList<Item> &, const QStringList &, const QByteArray &, bool) { result = error; });
        return result;
    }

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
        DomainController::setLocalCheckHook({});
        DomainController::setLocalCheckDoneHook({});
        DomainController::setDatalessFlag(0);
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

    void testAttachDoesNotWaitForTheStart()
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
        // both attached, in order, while a's start() still runs
        QCOMPARE(order, QStringList({QStringLiteral("space-a"), QStringLiteral("space-b")}));
        QCOMPARE(_servicesCreated, order);
        QCOMPARE(service(QStringLiteral("space-a"))->calls, QStringList({QStringLiteral("start")}));
        QCOMPARE(service(QStringLiteral("space-a"))->scans, 0);
        QCOMPARE(service(QStringLiteral("space-b"))->scans, 1);

        // nothing is routed to a before its start succeeded
        const QString rootA = FakeSpaceService::rootId(QStringLiteral("space-a"));
        QVERIFY(controller->store()->upsert(storedItem(QStringLiteral("a-file"), QStringLiteral("space-a"), rootA, QStringLiteral("f"))) > 0);
        QCOMPARE(itemError(controller, QStringLiteral("a-file")).code, ErrorCode::ServerUnreachable);
        QCOMPARE(service(QStringLiteral("space-a"))->calls, QStringList({QStringLiteral("start")}));

        service(QStringLiteral("space-a"))->finishStart();
        QCOMPARE(service(QStringLiteral("space-a"))->scans, 1);
        QVERIFY(!itemError(controller, QStringLiteral("a-file")));
        QCOMPARE(service(QStringLiteral("space-a"))->calls, QStringList({QStringLiteral("start"), QStringLiteral("item(a-file)")}));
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

    /// The folder names clash by the same key as the items: names equal after folding and normalising again get a number.
    void testFolderNamesClashAfterFolding()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);

        const QString composed = QStringLiteral("ΐ");
        const QString capital = QStringLiteral("Ϊ́");
        QCOMPARE(attach(controller, account, QStringLiteral("space-a"), composed)->root, rootPath + QStringLiteral("/") + composed + QStringLiteral("/"));
        QCOMPARE(attach(controller, account, QStringLiteral("space-b"), capital)->root, rootPath + QStringLiteral("/") + capital + QStringLiteral(" (2)/"));
        // a name that only looks alike stays as it is
        QCOMPARE(attach(controller, account, QStringLiteral("space-c"), QStringLiteral("ί"))->root,
            rootPath + QStringLiteral("/ί/"));
        QCOMPARE(controller->store()->space(QStringLiteral("space-b"))->folderName, capital + QStringLiteral(" (2)"));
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
        // no deletion is announced (W5-A): the Space goes with the domain
        QCOMPARE(host->calls, QStringList({QStringLiteral("removeDomain(PreserveDirtyUserData)"), QStringLiteral("connectBackend(nullptr)")}));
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

    /** Rule (b): one Space goes, others stay. The domain stays; the Space drains (its service is started again and served) until the
     * host's barrier on its root says every local change below it was handed over; then its rows go as deletions.
     */
    void testRemovingOneSpaceDrainsIt()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        const QString rootA = FakeSpaceService::rootId(QStringLiteral("space-a"));
        ItemStore *store = controller->store();
        QVERIFY(store->upsert(storedItem(QStringLiteral("a-file"), QStringLiteral("space-a"), rootA, QStringLiteral("f"))) > 0);
        QStringList preserved;
        connect(controller, &DomainController::userDataPreserved, this, [&](const QString &path) { preserved.append(path); });
        QPointer<FakeSpaceService> folderService = service(QStringLiteral("space-a"));
        QPointer<FakeSpaceService> b = service(QStringLiteral("space-b"));
        _host->config.deferred = true;
        _host->calls.clear();

        // Folder::wipeForRemoval(): stop(), then unregisterFolder()
        controller->detachSpace(QStringLiteral("space-a"));
        bool removed = false;
        controller->removeSpace(QStringLiteral("space-a"), [&] { removed = true; });
        // its local folder is checked first, on a worker thread: nothing else happens meanwhile
        QVERIFY(controller->isCheckingLocalContent());
        QVERIFY(_host->calls.isEmpty());
        QVERIFY(!service(QStringLiteral("space-a")) || service(QStringLiteral("space-a")) == folderService);
        QVERIFY(localCheckEnds(controller));
        QVERIFY(!removed);
        QCOMPARE(_host->calls, QStringList({QStringLiteral("waitForChangesBelow(%1)").arg(rootA)}));
        // its own service again, started, serving what waits; the rows stay meanwhile
        QPointer<FakeSpaceService> draining = service(QStringLiteral("space-a"));
        QVERIFY(draining && draining != folderService);
        QCOMPARE(draining->calls, QStringList({QStringLiteral("start")}));
        QVERIFY(store->space(QStringLiteral("space-a")));
        QVERIFY(!itemError(controller, QStringLiteral("a-file")));
        QCOMPARE(draining->calls.last(), QStringLiteral("item(a-file)"));
        // a second stop or removal changes nothing
        controller->detachSpace(QStringLiteral("space-a"));
        controller->removeSpace(QStringLiteral("space-a"), {});
        QVERIFY(draining && !draining->calls.contains(QStringLiteral("stop")));

        // everything below the root was handed over: the items go as deletions, the domain stays
        QVERIFY(_host->releaseOne());
        QVERIFY(removed);
        QCOMPARE(_host->calls,
            QStringList({QStringLiteral("waitForChangesBelow(%1)").arg(rootA), QStringLiteral("signalEnumerator(%1)").arg(workingSetId())}));
        QVERIFY(!store->space(QStringLiteral("space-a")));
        QVERIFY(store->item(QStringLiteral("a-file"), true)->deleted);
        QVERIFY(preserved.isEmpty());
        QVERIFY(draining->calls.contains(QStringLiteral("stop")));
        QVERIFY(b && !b->calls.contains(QStringLiteral("stop")));
        Error error;
        QByteArray next;
        const auto roots = listContainer(controller, rootContainerId(), {}, &error, &next);
        QCOMPARE(roots.size(), 1);
        QCOMPARE(roots.first().name, QStringLiteral("B"));
        processDeferredDeletes();
        QVERIFY(controller);
        QVERIFY(!draining);
    }

    void testDrainFallsBackToTheDomainRemoval_data()
    {
        QTest::addColumn<QString>("cause");
        QTest::newRow("the barrier fails") << QStringLiteral("barrier");
        QTest::newRow("the barrier times out") << QStringLiteral("timeout");
        QTest::newRow("the server is not reachable") << QStringLiteral("offline");
        QTest::newRow("the Space can't start") << QStringLiteral("start");
    }

    /// Rule (b) falls back to (a) for the Space: the domain is removed with what waits (preserved), and set up again for the others.
    void testDrainFallsBackToTheDomainRemoval()
    {
        QFETCH(QString, cause);
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        ItemStore *store = controller->store();
        QVERIFY(store->upsert(
                    storedItem(QStringLiteral("a-file"), QStringLiteral("space-a"), FakeSpaceService::rootId(QStringLiteral("space-a")), QStringLiteral("f")))
            > 0);
        QVERIFY(store->setMaterialized({QStringLiteral("a-file")}));
        _host->config.preservedPath = QStringLiteral("/preserved");
        QStringList preserved;
        connect(controller, &DomainController::userDataPreserved, this, [&](const QString &path) { preserved.append(path); });
        QPointer<FakeSpaceService> b = service(QStringLiteral("space-b"));
        if (cause == QLatin1String("barrier")) {
            _host->config.waitError = QStringLiteral("a change could not be applied");
        } else if (cause == QLatin1String("timeout")) {
            controller->setDrainTimeout(std::chrono::milliseconds(20));
            _host->config.deferred = true;
        } else if (cause == QLatin1String("offline")) {
            controller->setHostState(QStringLiteral("space-b"), Vfs::HostState::Offline);
        } else {
            _serviceConfigs[QStringLiteral("space-a")].startError = {ErrorCode::ServerUnreachable, QStringLiteral("down"), {}};
        }
        _host->calls.clear();

        bool removed = false;
        controller->removeSpace(QStringLiteral("space-a"), [&] { removed = true; });
        if (cause == QLatin1String("timeout")) {
            QVERIFY(!removed);
            QTRY_COMPARE(_host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), 1);
            // the late barrier is ignored
            _host->releaseAll();
        }
        QVERIFY(localCheckEnds(controller));
        QVERIFY(removed);
        QCOMPARE(_host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), 1);
        QCOMPARE(_host->count(QStringLiteral("addDomain(%1)").arg(domainDisplayName(account))), 1);
        QCOMPARE(_host->workingSetSignals(), 0);
        QCOMPARE(preserved, QStringList({QStringLiteral("/preserved")}));
        auto settings = ConfigFile::makeQSettings();
        const auto kept = FileProviderPreservedData::list(settings, account->uuid());
        QCOMPARE(kept.size(), 1);
        QCOMPARE(kept.first().path, QStringLiteral("/preserved"));
        QVERIFY(controller->spacesBeingRemoved().isEmpty());
        QVERIFY(!store->space(QStringLiteral("space-a")));
        QVERIFY(store->item(QStringLiteral("a-file"), true)->deleted);
        // the new domain holds nothing yet
        QVERIFY(store->materializedDescendants(FakeSpaceService::rootId(QStringLiteral("space-b"))).isEmpty());
        processDeferredDeletes();
        QVERIFY(controller);
        QVERIFY(b);
        QVERIFY(!b->calls.contains(QStringLiteral("stop")));
        QVERIFY(!itemError(controller, FakeSpaceService::rootId(QStringLiteral("space-b"))));
        FileProviderPreservedData::dismiss(settings, account->uuid(), QStringLiteral("/preserved"));
        QVERIFY(FileProviderPreservedData::list(settings, account->uuid()).isEmpty());
    }

    void testLocalOnlyContentTakesRuleA_data()
    {
        QTest::addColumn<QString>("content");
        QTest::addColumn<bool>("drains");
        QTest::newRow("nothing the backend never had") << QStringLiteral("plain") << true;
        QTest::newRow("a package") << QStringLiteral("package") << false;
        QTest::newRow("a package deeper down") << QStringLiteral("deep package") << false;
        QTest::newRow("a symbolic link") << QStringLiteral("link") << false;
        QTest::newRow("an excluded name") << QStringLiteral("excluded") << false;
        QTest::newRow("too many entries to check") << QStringLiteral("many") << false;
        QTest::newRow("an ExcludedFromSync reply") << QStringLiteral("kept local") << false;
    }

    /** Rule (b) only when the Space's local folder holds nothing the backend never had (the barrier doesn't wait for that): a package, a
     * link, an excluded name (.DS_Store aside), too many entries to check, or an ExcludedFromSync reply since the start → rule (a).
     */
    void testLocalOnlyContentTakesRuleA()
    {
        QFETCH(QString, content);
        QFETCH(bool, drains);
        QTemporaryDir root;
        _hostConfig.root = root.path() + QLatin1Char('/');
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        // the Space's local folder, as the system has it: <domain root>/A/
        QDir local(root.path());
        QVERIFY(local.mkpath(QStringLiteral("A/sub/deeper")));
        const auto write = [&](const QString &relPath) {
            QFile file(root.filePath(QStringLiteral("A/") + relPath));
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("x");
        };
        write(QStringLiteral(".DS_Store"));
        write(QStringLiteral("notes.txt"));
        write(QStringLiteral("sub/deeper/report.txt"));
        if (content == QLatin1String("package")) {
            QVERIFY(local.mkpath(QStringLiteral("A/Notes.rtfd")));
            write(QStringLiteral("Notes.rtfd/TXT.rtf"));
        } else if (content == QLatin1String("deep package")) {
            QVERIFY(local.mkpath(QStringLiteral("A/sub/deeper/Tool.app/Contents")));
        } else if (content == QLatin1String("link")) {
            QVERIFY(QFile::link(root.filePath(QStringLiteral("A/notes.txt")), root.filePath(QStringLiteral("A/sub/alias.txt"))));
        } else if (content == QLatin1String("excluded")) {
            write(QStringLiteral("sub/~$report.docx"));
        } else if (content == QLatin1String("many")) {
            controller->setLocalCheckLimit(4);
        } else if (content == QLatin1String("kept local")) {
            service(QStringLiteral("space-a"))->config.createError = {ErrorCode::ExcludedFromSync, QStringLiteral("kept local"), {}};
            Item item;
            item.parentId = FakeSpaceService::rootId(QStringLiteral("space-a"));
            item.name = QStringLiteral("x.tmp");
            controller->createItem(item, ItemField::Filename, -1, 0, QStringLiteral("t"), [](const Error &, const Item &, quint64, bool) { });
        }
        _host->calls.clear();
        controller->detachSpace(QStringLiteral("space-a"));
        controller->removeSpace(QStringLiteral("space-a"), {});
        QVERIFY(localCheckEnds(controller));
        QCOMPARE(_host->count(QStringLiteral("waitForChangesBelow(%1)").arg(FakeSpaceService::rootId(QStringLiteral("space-a")))), drains ? 1 : 0);
        QCOMPARE(_host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), drains ? 0 : 1);
        QVERIFY(!controller->store()->space(QStringLiteral("space-a")));
        QVERIFY(controller->store()->space(QStringLiteral("space-b")));
        // metadata only: nothing was read or changed
        QVERIFY(QFileInfo::exists(root.filePath(QStringLiteral("A/notes.txt"))));
    }

    /** F2: the local check of a removed Space never runs on the main thread (a name the system hasn't listed makes it ask the extension,
     * which asks this controller on the main thread). While the worker looks, the main thread answers the system, and nothing of the
     * drain happens before the answer.
     */
    void testLocalCheckRunsOffTheMainThread()
    {
        QTemporaryDir root;
        _hostConfig.root = root.path() + QLatin1Char('/');
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        QVERIFY(QDir(root.path()).mkpath(QStringLiteral("A/sub")));
        HeldLocalCheck check(/*hold=*/true);
        _host->calls.clear();
        const int servicesBefore = _servicesCreated.size();

        controller->detachSpace(QStringLiteral("space-a"));
        bool removed = false;
        controller->removeSpace(QStringLiteral("space-a"), [&] { removed = true; });
        QVERIFY(check.waitEntered());
        QCOMPARE(check.roots(), QStringList({root.path() + QStringLiteral("/A/")}));
        QCOMPARE(check.onMainThread(), 0);
        QVERIFY(controller->isCheckingLocalContent());
        // the main thread is free: it answers the system meanwhile, the Space too (it is still in the domain)
        QVERIFY(!itemError(controller, FakeSpaceService::rootId(QStringLiteral("space-b"))));
        Error error;
        QByteArray next;
        QCOMPARE(listContainer(controller, rootContainerId(), {}, &error, &next).size(), 2);
        QVERIFY(!removed);
        QVERIFY(_host->calls.isEmpty());
        QCOMPARE(_servicesCreated.size(), servicesBefore);

        check.releaseOne();
        QVERIFY(localCheckEnds(controller));
        QCOMPARE(_host->count(QStringLiteral("waitForChangesBelow(%1)").arg(FakeSpaceService::rootId(QStringLiteral("space-a")))), 1);
        QCOMPARE(_host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), 0);
        QCOMPARE(check.onMainThread(), 0);
        QVERIFY(removed);
    }

    /// F2, at the source: outside the walk (localOnlyContentAt(), run only on the worker thread) the controller looks at no path on disk
    /// but its own files (items.db, the app bundle).
    void testNoFileSystemWalkOnTheMainThread()
    {
        const QStringList lines = sourceLines(QStringLiteral("domaincontroller.cpp"));
        QVERIFY(!lines.isEmpty());
        const auto walk = functionLines(lines, QStringLiteral("QString localOnlyContentAt("));
        const auto package = functionLines(lines, QStringLiteral("bool isPackage("));
        const auto names = functionLines(lines, QStringLiteral("bool folderNames("));
        QVERIFY(walk.first >= 0 && package.first >= 0 && names.first >= 0);
        static const QRegularExpression fileSystem(
            QStringLiteral(R"(QFileInfo|QDir\b|QFile\b|QDirIterator|::exists\(|\.exists\(|isDir\(|::l?stat\(|entryList|isPackage\(|CFURL|::open\(|opendir|getattrlist)"));
        // the controller's own files: the item store's directory and files, the extension in the app bundle
        static const QStringList ownFiles = {QStringLiteral("#include <"), QStringLiteral("QFileInfo(extension).isDir()"),
            QStringLiteral("QDir::cleanPath(extension)"), QStringLiteral("QFileInfo::exists(accountDataDir(_accountUuid) + QStringLiteral(\"items.db\"))"),
            QStringLiteral("QDir().mkpath(dir)"), QStringLiteral("QFile file(path + suffix)"), QStringLiteral("file.exists() && !file.remove()")};
        int walkCalls = 0;
        for (int i = 0; i < lines.size(); ++i) {
            if ((i >= walk.first && i <= walk.second) || (i >= package.first && i <= package.second) || (i >= names.first && i <= names.second)) {
                continue;
            }
            // the walk's helpers are called only by the walk
            QVERIFY2(!lineCalls(lines.at(i), QStringLiteral("folderNames(")),
                qPrintable(QStringLiteral("line %1 lists a folder outside the walk: %2").arg(i + 1).arg(lines.at(i).trimmed())));
            const QString &line = lines.at(i);
            if (line.contains(QLatin1String("localOnlyContentAt("))) {
                ++walkCalls;
                // only inside the worker's function: QThread::create( a few lines above, its lambda not closed in between
                bool inWorker = false;
                for (int j = i - 1; j >= std::max(0, i - 8); --j) {
                    if (lines.at(j).trimmed() == QLatin1String("});")) {
                        break;
                    }
                    if (lines.at(j).contains(QLatin1String("QThread::create("))) {
                        inWorker = true;
                        break;
                    }
                }
                QVERIFY2(inWorker, qPrintable(QStringLiteral("line %1 walks outside the worker: %2").arg(i + 1).arg(line.trimmed())));
                continue;
            }
            if (!fileSystem.match(line).hasMatch()) {
                continue;
            }
            const bool own = std::any_of(ownFiles.cbegin(), ownFiles.cend(), [&](const QString &allowed) { return line.contains(allowed); });
            QVERIFY2(own, qPrintable(QStringLiteral("line %1 looks at the file system on the main thread: %2").arg(i + 1).arg(line.trimmed())));
        }
        QCOMPARE(walkCalls, 1);
    }

    void testDatalessIsNotEntered_data()
    {
        QTest::addColumn<QString>("dataless");
        QTest::addColumn<bool>("drains");
        QTest::newRow("the Space's folder") << QStringLiteral("A") << true;
        QTest::newRow("the folder holding the package") << QStringLiteral("A/sub") << true;
        QTest::newRow("nothing: the package is found") << QString() << false;
    }

    /** A dataless folder was never downloaded: nothing in it was made here, and it isn't entered (looking would make the system list it).
     * A dataless Space folder (a Space never opened) holds nothing local at all: it drains. A test can't make a folder dataless
     * (SF_DATALESS is the system's), so UF_NODUMP stands in for it (setDatalessFlag()).
     */
    void testDatalessIsNotEntered()
    {
        QFETCH(QString, dataless);
        QFETCH(bool, drains);
        QTemporaryDir root;
        _hostConfig.root = root.path() + QLatin1Char('/');
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        // a package below: rule (a) when it is seen
        QVERIFY(QDir(root.path()).mkpath(QStringLiteral("A/sub/Notes.rtfd")));
        DomainController::setDatalessFlag(UF_NODUMP);
        if (!dataless.isEmpty()) {
            QCOMPARE(::chflags(QFile::encodeName(root.filePath(dataless)).constData(), UF_NODUMP), 0);
        }
        HeldLocalCheck check(/*hold=*/false);
        _host->calls.clear();
        controller->detachSpace(QStringLiteral("space-a"));
        controller->removeSpace(QStringLiteral("space-a"), {});
        QVERIFY(localCheckEnds(controller));
        QCOMPARE(check.roots().size(), 1);
        QCOMPARE(_host->count(QStringLiteral("waitForChangesBelow(%1)").arg(FakeSpaceService::rootId(QStringLiteral("space-a")))), drains ? 1 : 0);
        QCOMPARE(_host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), drains ? 0 : 1);
        QVERIFY(controller->store()->space(QStringLiteral("space-b")));
    }

    void testWhatCantBeCheckedTakesRuleA_data()
    {
        QTest::addColumn<QString>("case_");
        QTest::addColumn<bool>("drains");
        QTest::newRow("the Space folder is absent (ENOENT)") << QStringLiteral("ENOENT") << true;
        QTest::newRow("a path component is no folder (ENOTDIR)") << QStringLiteral("ENOTDIR") << true;
        QTest::newRow("the Space folder's lstat fails (EIO)") << QStringLiteral("EIO") << false;
        QTest::newRow("the Space folder's lstat is refused (EACCES)") << QStringLiteral("EACCES") << false;
        QTest::newRow("the domain root can't be searched (chmod 000)") << QStringLiteral("root-000") << false;
        QTest::newRow("the Space folder is a file") << QStringLiteral("file") << false;
        QTest::newRow("the Space folder can't be read (chmod 000)") << QStringLiteral("space-000") << false;
        QTest::newRow("a subfolder can't be read (chmod 000)") << QStringLiteral("sub-000") << false;
        QTest::newRow("everything readable") << QStringLiteral("readable") << true;
    }

    /** Rule (b) only when the check could look at everything: an absent Space folder holds nothing, but any other error of its lstat,
     * a Space folder that is no folder, or a folder that can't be read may hide what only this computer has → rule (a). The errors
     * of the lstat are stood in for through the hook (setLocalCheckHook()), the unreadable folders are real (chmod 000).
     */
    void testWhatCantBeCheckedTakesRuleA()
    {
        QFETCH(QString, case_);
        QFETCH(bool, drains);
        QTemporaryDir root;
        _hostConfig.root = root.path() + QLatin1Char('/');
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        QDir local(root.path());
        QString locked;
        if (case_ == QLatin1String("file")) {
            QFile file(root.filePath(QStringLiteral("A")));
            QVERIFY(file.open(QIODevice::WriteOnly));
        } else {
            QVERIFY(local.mkpath(QStringLiteral("A/sub/deeper")));
            QFile file(root.filePath(QStringLiteral("A/sub/deeper/report.txt")));
            QVERIFY(file.open(QIODevice::WriteOnly));
        }
        if (case_ == QLatin1String("root-000")) {
            locked = root.path();
        } else if (case_ == QLatin1String("space-000")) {
            locked = root.filePath(QStringLiteral("A"));
        } else if (case_ == QLatin1String("sub-000")) {
            locked = root.filePath(QStringLiteral("A/sub"));
        }
        // the permissions come back whatever happens, so that the directory can go
        const auto restore = qScopeGuard([&] {
            if (!locked.isEmpty()) {
                ::chmod(QFile::encodeName(locked).constData(), 0700);
            }
        });
        if (!locked.isEmpty()) {
            QCOMPARE(::chmod(QFile::encodeName(locked).constData(), 0), 0);
        }
        const int injected = case_ == QLatin1String("ENOENT") ? ENOENT
            : case_ == QLatin1String("ENOTDIR")                ? ENOTDIR
            : case_ == QLatin1String("EIO")                    ? EIO
            : case_ == QLatin1String("EACCES")                 ? EACCES
                                                               : 0;
        auto answers = std::make_shared<QStringList>();
        auto mutex = std::make_shared<QMutex>();
        DomainController::setLocalCheckHook([injected](const QString &) { return injected; });
        DomainController::setLocalCheckDoneHook([answers, mutex](const QString &, const QString &localOnly) {
            QMutexLocker lock(mutex.get());
            answers->append(localOnly);
        });
        _host->calls.clear();
        controller->detachSpace(QStringLiteral("space-a"));
        controller->removeSpace(QStringLiteral("space-a"), {});
        QVERIFY(localCheckEnds(controller));
        {
            QMutexLocker lock(mutex.get());
            QCOMPARE(answers->size(), 1);
            QCOMPARE(answers->first().isEmpty(), drains);
        }
        QCOMPARE(_host->count(QStringLiteral("waitForChangesBelow(%1)").arg(FakeSpaceService::rootId(QStringLiteral("space-a")))), drains ? 1 : 0);
        QCOMPARE(_host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), drains ? 0 : 1);
        QVERIFY(controller->store()->space(QStringLiteral("space-b")));
    }

    /// A local check still running when the drain's timeout runs out counts as "can't be checked": rule (a). Its late answer changes nothing.
    void testLocalCheckTimesOut()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        controller->setDrainTimeout(std::chrono::milliseconds(30));
        HeldLocalCheck check(/*hold=*/true);
        _host->calls.clear();
        const int servicesBefore = _servicesCreated.size();
        controller->detachSpace(QStringLiteral("space-a"));
        int done = 0;
        controller->removeSpace(QStringLiteral("space-a"), [&] { ++done; });
        QVERIFY(check.waitEntered());
        QTRY_COMPARE(_host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), 1);
        QCOMPARE(done, 1);
        QVERIFY(!controller->isCheckingLocalContent());
        QVERIFY(!controller->store()->space(QStringLiteral("space-a")));

        // the walk ends late: nothing more happens for it
        const QStringList callsBefore = _host->calls;
        check.releaseOne();
        QTest::qWait(100);
        QCOMPARE(_host->calls, callsBefore);
        QCOMPARE(_host->count(QStringLiteral("waitForChangesBelow(%1)").arg(FakeSpaceService::rootId(QStringLiteral("space-a")))), 0);
        QVERIFY(!_servicesCreated.mid(servicesBefore).contains(QStringLiteral("space-a")));
        QCOMPARE(done, 1);
        QVERIFY(controller->store()->space(QStringLiteral("space-b")));
    }

    /// Attaching a Space again while its local folder is checked ends the removal: it stays, served by the attach's service; the check's
    /// answer changes nothing.
    void testAttachAgainDuringTheLocalCheck()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        HeldLocalCheck check(/*hold=*/true);
        _host->calls.clear();
        controller->detachSpace(QStringLiteral("space-a"));
        int done = 0;
        controller->removeSpace(QStringLiteral("space-a"), [&] { ++done; });
        QVERIFY(check.waitEntered());
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QCOMPARE(done, 1);
        QVERIFY(!controller->isCheckingLocalContent());
        QVERIFY(controller->spacesBeingRemoved().isEmpty());
        QPointer<FakeSpaceService> served = service(QStringLiteral("space-a"));
        QVERIFY(served);

        check.releaseOne();
        QTest::qWait(100);
        QCOMPARE(_host->calls.filter(QStringLiteral("waitForChangesBelow(")).size(), 0);
        QCOMPARE(_host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), 0);
        QCOMPARE(service(QStringLiteral("space-a")), served.data());
        QVERIFY(!served->calls.contains(QStringLiteral("stop")));
        QVERIFY(controller->store()->space(QStringLiteral("space-a")));
        QVERIFY(!itemError(controller, FakeSpaceService::rootId(QStringLiteral("space-a"))));
        QCOMPARE(done, 1);
    }

    /// The controller goes (a quit) while a local check runs: the removal stays persisted for the next launch, and the worker's late
    /// answer reaches nothing.
    void testQuitDuringTheLocalCheck()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        HeldLocalCheck check(/*hold=*/true);
        controller->detachSpace(QStringLiteral("space-a"));
        int done = 0;
        controller->removeSpace(QStringLiteral("space-a"), [&] { ++done; });
        QVERIFY(check.waitEntered());
        QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit"));
        QCOMPARE(done, 1);
        processDeferredDeletes();
        QVERIFY(!controller);

        check.releaseOne();
        QTest::qWait(100);
        QCOMPARE(done, 1);
        // the next launch finds the removal
        controller = DomainController::forAccount(account);
        QCOMPARE(controller->spacesBeingRemoved(), QSet<QString>({QStringLiteral("space-a")}));
    }

    void testLocalCheckStress_data()
    {
        QTest::addColumn<quint32>("seed");
        for (quint32 seed = 1; seed <= 30; ++seed) {
            QTest::newRow(qPrintable(QStringLiteral("seed %1").arg(seed))) << seed;
        }
    }

    /** W6-A: the worker lifecycle under load. Four Spaces; removals, detaches, attaches and (in some runs) a quit in random order
     * while the local checks run on their worker threads, which sleep for random times (a hook) and fail with errnos for some Spaces
     * (a "can't check"). The drain timeout is short or long, so that some checks outlive it.
     *
     * Whatever happens: no check runs on the main thread; every worker is done (its answer is applied once or dropped, never twice);
     * a Space whose check can't look never reaches the barrier (a drain), as an answer "can't check" is rule (a); a barrier is set
     * only for as many clean answers as there were; every removal's completion runs exactly once; after a quit nothing starts.
     */
    void testLocalCheckStress()
    {
        QFETCH(quint32, seed);
        QRandomGenerator rng(seed);
        const QString context = QStringLiteral("seed %1").arg(seed);
        QTemporaryDir root;
        _hostConfig.root = root.path() + QLatin1Char('/');
        auto log = std::make_shared<QStringList>();
        DomainController::setHostFactory([this, log](const QString &domainId, QObject *parent) -> FileProviderHost * {
            ++_hostsCreated;
            _host = new LoggingHost(domainId, _hostConfig, log, parent);
            return _host;
        });
        static const QStringList spaces = {QStringLiteral("space-a"), QStringLiteral("space-b"), QStringLiteral("space-c"), QStringLiteral("space-d")};
        static const QStringList folders = {QStringLiteral("A"), QStringLiteral("B"), QStringLiteral("C"), QStringLiteral("D")};
        static const int errors[] = {EIO, EACCES, ESTALE, EPERM};
        QHash<QString, int> errnos;
        for (int i = 0; i < spaces.size(); ++i) {
            if (rng.bounded(3) == 0) {
                errnos.insert(folders.at(i), errors[rng.bounded(4)]);
            } else if (rng.bounded(2) == 0) {
                // something to walk: only what the backend has
                QVERIFY(QDir(root.path()).mkpath(folders.at(i) + QStringLiteral("/sub/deeper")));
                QFile file(root.filePath(folders.at(i) + QStringLiteral("/sub/deeper/report.txt")));
                QVERIFY(file.open(QIODevice::WriteOnly));
            }
        }
        const std::chrono::milliseconds timeout(std::array<int, 3>{15, 60, 3000}[rng.bounded(3)]);
        RecordedLocalChecks checks(seed, 40, errnos);

        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        const auto controllerNow = [&] {
            DomainController *controller = DomainController::forAccount(account);
            controller->setDrainTimeout(timeout);
            return controller;
        };
        QList<std::shared_ptr<int>> attaches;
        const auto attachSpace = [&](const QString &spaceId, const QString &name) {
            auto calls = std::make_shared<int>(0);
            attaches.append(calls);
            controllerNow()->attachSpace(setupParams(account, spaceId, name), [calls](const QString &, const QString &) { ++*calls; });
        };
        for (int i = 0; i < spaces.size(); ++i) {
            attachSpace(spaces.at(i), folders.at(i));
        }
        QList<std::shared_ptr<int>> removals;
        const int steps = 40;
        const int quitAt = rng.bounded(2) ? 4 + static_cast<int>(rng.bounded(steps - 4)) : -1;
        bool quit = false;
        qsizetype loggedAtQuit = 0;
        int servicesAtQuit = 0;
        for (int step = 0; step < steps; ++step) {
            if (step == quitAt) {
                QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit"));
                quit = true;
                loggedAtQuit = log->size();
                servicesAtQuit = _servicesCreated.size();
                break;
            }
            const int dice = rng.bounded(100);
            const int which = rng.bounded(spaces.size());
            if (dice < 25) {
                attachSpace(spaces.at(which), folders.at(which));
            } else if (dice < 40) {
                controllerNow()->detachSpace(spaces.at(which));
            } else if (dice < 70) {
                auto calls = std::make_shared<int>(0);
                removals.append(calls);
                DomainController *controller = controllerNow();
                controller->detachSpace(spaces.at(which));
                controller->removeSpace(spaces.at(which), [calls] { ++*calls; });
            } else if (dice < 90) {
                QTest::qWait(rng.bounded(12));
            } else {
                processDeferredDeletes();
            }
            for (const auto &calls : std::as_const(removals)) {
                QVERIFY2(*calls <= 1, qPrintable(context + QStringLiteral(": a removal completed twice")));
            }
        }

        QVERIFY2(checks.allEnded(), qPrintable(context + QStringLiteral(": a worker never ended")));
        if (quit) {
            QTest::qWait(100);
            processDeferredDeletes();
            QCOMPARE(log->size(), loggedAtQuit);
            QCOMPARE(_servicesCreated.size(), servicesAtQuit);
        } else {
            // timeouts and barriers run out
            QTest::qWait(static_cast<int>(std::min<qint64>(timeout.count(), 100)) + 50);
        }
        QVERIFY2(checks.allEnded(), qPrintable(context + QStringLiteral(": a worker never ended")));
        {
            QMutexLocker lock(&checks.state->mutex);
            QCOMPARE(checks.state->onMainThread, 0);
        }
        for (const auto &calls : std::as_const(removals)) {
            QVERIFY2(QTest::qWaitFor([&] { return *calls == 1; }, 3000), qPrintable(context + QStringLiteral(": a removal never completed")));
            QCOMPARE(*calls, 1);
        }
        for (int i = 0; i < spaces.size(); ++i) {
            const int waits = log->count(QStringLiteral("wait:") + FakeSpaceService::rootId(spaces.at(i)));
            const QStringList answers = checks.answers(folders.at(i));
            const int clean = std::count_if(answers.cbegin(), answers.cend(), [](const QString &answer) { return answer.isEmpty(); });
            if (errnos.contains(folders.at(i))) {
                // can't check → rule (a): never a drain
                QCOMPARE(clean, 0);
                QCOMPARE(waits, 0);
            } else {
                QCOMPARE(clean, answers.size());
                QVERIFY2(waits <= clean, qPrintable(context + QStringLiteral(": %1 barriers for %2 clean answers of %3").arg(waits).arg(clean).arg(folders.at(i))));
            }
        }
        QVERIFY2(checks.started() > 0 || removals.isEmpty() || quitAt >= 0, qPrintable(context + QStringLiteral(": no check ran")));
        processDeferredDeletes();
        if (!quit) {
            for (const auto &calls : std::as_const(attaches)) {
                QCOMPARE(*calls <= 1, true);
            }
        }
    }

    void testWalkTerminatesWithTheRightReason_data()
    {
        QTest::addColumn<QString>("shape");
        QTest::addColumn<int>("depth");
        QTest::addColumn<QString>("reason");
        for (const int depth : {0, 1, 3, 9, 25}) {
            QTest::addRow("unreadable folder at depth %d", depth) << QStringLiteral("unreadable") << depth << QStringLiteral("can't be read");
            QTest::addRow("a link to a parent at depth %d", depth) << QStringLiteral("loop") << depth << QStringLiteral("the symbolic link");
            QTest::addRow("a link to a sibling pair at depth %d", depth) << QStringLiteral("loop pair") << depth << QStringLiteral("the symbolic link");
            QTest::addRow("a package at depth %d", depth) << QStringLiteral("package") << depth << QStringLiteral("the package");
            QTest::addRow("a package and an unreadable folder in a dataless folder at depth %d", depth)
                << QStringLiteral("dataless package") << depth << QString();
            QTest::addRow("a deep tree of plain names at depth %d", depth) << QStringLiteral("plain") << depth << QString();
        }
        QTest::newRow("odd names") << QStringLiteral("odd names") << 2 << QString();
        QTest::newRow("an excluded name among odd ones") << QStringLiteral("odd excluded") << 2 << QStringLiteral("the excluded name");
        QTest::newRow("a name of 100 bytes") << QStringLiteral("long name 100") << 2 << QString();
        // as it is: the backend's exclusions take a name this long (a name the server would refuse), so it is a reason
        QTest::newRow("a name of 255 bytes") << QStringLiteral("long name 255") << 2 << QStringLiteral("the excluded name");
    }

    /** The walk of the local check ends on any tree on disk, whatever is in it, and gives the reason that fits: what can't be read or
     * is a link or a package is rule (a) with its reason; a dataless folder isn't entered, so what is below it (a package, a folder
     * that can't be read) doesn't count; plain names, however odd, are nothing local. The answer is the done hook's: the reason
     * itself, not only the drain.
     */
    void testWalkTerminatesWithTheRightReason()
    {
        QFETCH(QString, shape);
        QFETCH(int, depth);
        QFETCH(QString, reason);
        QTemporaryDir root;
        _hostConfig.root = root.path() + QLatin1Char('/');
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());

        QString chain = QStringLiteral("A");
        QStringList locked;
        for (int i = 0; i < depth; ++i) {
            chain += QStringLiteral("/d%1").arg(i);
        }
        QVERIFY(QDir(root.path()).mkpath(chain));
        const auto path = [&](const QString &rel) { return QFile::encodeName(root.filePath(rel)); };
        const auto touch = [&](const QByteArray &fullPath) {
            const int fd = ::open(fullPath.constData(), O_WRONLY | O_CREAT, 0600);
            if (fd >= 0) {
                ::close(fd);
            }
            return fd >= 0;
        };
        const auto restore = qScopeGuard([&] {
            for (const auto &dir : std::as_const(locked)) {
                ::chmod(QFile::encodeName(dir).constData(), 0700);
            }
        });
        // a plain file at every level, and a sibling folder with a file
        QString level = QStringLiteral("A");
        for (int i = 0; i <= depth; ++i) {
            QVERIFY(touch(path(level + QStringLiteral("/file.txt"))));
            QVERIFY(QDir(root.path()).mkpath(level + QStringLiteral("/sibling")));
            QVERIFY(touch(path(level + QStringLiteral("/sibling/other.txt"))));
            level += QStringLiteral("/d%1").arg(i);
        }
        if (shape == QLatin1String("unreadable")) {
            QVERIFY(QDir(root.path()).mkpath(chain + QStringLiteral("/locked")));
            locked.append(root.filePath(chain + QStringLiteral("/locked")));
            QCOMPARE(::chmod(path(chain + QStringLiteral("/locked")).constData(), 0), 0);
        } else if (shape == QLatin1String("loop")) {
            QCOMPARE(::symlink("..", path(chain + QStringLiteral("/up")).constData()), 0);
        } else if (shape == QLatin1String("loop pair")) {
            QVERIFY(QDir(root.path()).mkpath(chain + QStringLiteral("/p")));
            QVERIFY(QDir(root.path()).mkpath(chain + QStringLiteral("/q")));
            QCOMPARE(::symlink("../q", path(chain + QStringLiteral("/p/to-q")).constData()), 0);
            QCOMPARE(::symlink("../p", path(chain + QStringLiteral("/q/to-p")).constData()), 0);
        } else if (shape == QLatin1String("package")) {
            QVERIFY(QDir(root.path()).mkpath(chain + QStringLiteral("/Tool.app/Contents")));
        } else if (shape == QLatin1String("dataless package")) {
            // the folder the system never listed: what is below it counts for nothing, and is not looked at
            const QString dataless = chain + QStringLiteral("/cloud");
            QVERIFY(QDir(root.path()).mkpath(dataless + QStringLiteral("/Tool.app/Contents")));
            QVERIFY(QDir(root.path()).mkpath(dataless + QStringLiteral("/locked")));
            QVERIFY(QDir(root.path()).mkpath(dataless + QStringLiteral("/sub")));
            QVERIFY(touch(path(dataless + QStringLiteral("/sub/~$x.docx"))));
            locked.append(root.filePath(dataless + QStringLiteral("/locked")));
            QCOMPARE(::chmod(path(dataless + QStringLiteral("/locked")).constData(), 0), 0);
            QCOMPARE(::chflags(path(dataless).constData(), UF_NODUMP), 0);
            DomainController::setDatalessFlag(UF_NODUMP);
        } else if (shape == QLatin1String("odd names")) {
            const QStringList names = {QStringLiteral("  leading and trailing  "), QStringLiteral("line\nbreak"), QStringLiteral("tab\there"),
                QStringLiteral("quote\"'`"), QStringLiteral("-dash"), QStringLiteral("emoji \U0001F4C1 é é"), QStringLiteral("‮rtl"),
                QStringLiteral("a\\b"), QStringLiteral("100%"), QStringLiteral("*?[]{}"), QStringLiteral("...")};
            for (const auto &name : names) {
                QVERIFY2(touch(path(chain + QLatin1Char('/') + name)), qPrintable(name));
            }
        } else if (shape == QLatin1String("odd excluded")) {
            QVERIFY(touch(path(chain + QStringLiteral("/line\nbreak"))));
            QVERIFY(touch(path(chain + QStringLiteral("/~$café.docx"))));
        } else if (shape.startsWith(QLatin1String("long name "))) {
            QVERIFY(touch(path(chain + QLatin1Char('/') + QString(shape.mid(10).toInt(), QLatin1Char('x')))));
        }

        RecordedLocalChecks checks(1, 0, {});
        _host->calls.clear();
        controller->detachSpace(QStringLiteral("space-a"));
        controller->removeSpace(QStringLiteral("space-a"), {});
        QVERIFY(localCheckEnds(controller));
        QVERIFY(checks.allEnded());
        const QStringList answers = checks.answers(QStringLiteral("A"));
        QCOMPARE(answers.size(), 1);
        if (reason.isEmpty()) {
            QCOMPARE(answers.first(), QString());
        } else {
            QVERIFY2(answers.first().contains(reason), qPrintable(answers.first()));
        }
        const bool drains = answers.first().isEmpty();
        QCOMPARE(_host->count(QStringLiteral("waitForChangesBelow(%1)").arg(FakeSpaceService::rootId(QStringLiteral("space-a")))), drains ? 1 : 0);
        QCOMPARE(_host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), drains ? 0 : 1);
        QVERIFY(controller->store()->space(QStringLiteral("space-b")));
    }

    /** A quit while a Space drains leaves its rows; the removal is persisted, so the next launch leaves it out of the root listing and of
     * the Spaces that stay, and removes it once the domain is set up.
     */
    void testQuitDuringADrainResumesTheRemoval()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        _host->config.deferred = true;
        controller->detachSpace(QStringLiteral("space-a"));
        int done = 0;
        controller->removeSpace(QStringLiteral("space-a"), [&] { ++done; });
        QCOMPARE(done, 0);
        QCOMPARE(controller->spacesBeingRemoved(), QSet<QString>({QStringLiteral("space-a")}));

        // quit mid-drain
        QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit"));
        QCOMPARE(done, 1);
        processDeferredDeletes();
        QVERIFY(!controller);

        // the next launch: only B's folder attaches
        controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        QVERIFY(controller->store()->space(QStringLiteral("space-a")));
        QCOMPARE(controller->spacesBeingRemoved(), QSet<QString>({QStringLiteral("space-a")}));
        Error error;
        QByteArray next;
        QCOMPARE(listContainer(controller, rootContainerId(), {}, &error, &next).size(), 1);
        // its removal runs again: B stays, so it drains, and goes
        QTRY_VERIFY(!controller->store()->space(QStringLiteral("space-a")));
        QCOMPARE(_host->count(QStringLiteral("waitForChangesBelow(%1)").arg(FakeSpaceService::rootId(QStringLiteral("space-a")))), 1);
        QCOMPARE(_host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), 0);
        QVERIFY(controller->spacesBeingRemoved().isEmpty());
        QVERIFY(controller->store()->space(QStringLiteral("space-b")));
    }

    /// After a relaunch where no folder could attach (the domain setup failed), the setup is tried again for the removals a quit interrupted.
    void testInterruptedRemovalRetriesAFailedSetup()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        _host->config.deferred = true;
        controller->detachSpace(QStringLiteral("space-a"));
        controller->removeSpace(QStringLiteral("space-a"), {});
        QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit"));
        processDeferredDeletes();

        _hostConfig.addDomainError = QStringLiteral("refused");
        controller = DomainController::forAccount(account);
        controller->setStartRetryInterval(std::chrono::milliseconds(10));
        const auto failed = attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"));
        QCOMPARE(failed->calls, 1);
        QVERIFY(!failed->error.isEmpty());
        QVERIFY(controller->store()->space(QStringLiteral("space-a")));
        // the setup is tried again, and once it works the interrupted removal runs
        _host->config.addDomainError.clear();
        QTRY_VERIFY(!controller->store()->space(QStringLiteral("space-a")));
        QVERIFY(controller->spacesBeingRemoved().isEmpty());
        QVERIFY(controller->store()->space(QStringLiteral("space-b")));
    }

    /// A Space whose removal a quit interrupted doesn't keep the domain alive: removing the last folder after the relaunch removes the domain.
    void testInterruptedRemovalDoesNotBlockTheLastRemoval()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        _host->config.deferred = true;
        controller->detachSpace(QStringLiteral("space-a"));
        controller->removeSpace(QStringLiteral("space-a"), {});
        QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit"));
        processDeferredDeletes();

        controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        // B goes before the resumed removal of A ran: the last one, the domain goes with both
        controller->detachSpace(QStringLiteral("space-b"));
        controller->removeSpace(QStringLiteral("space-b"), {});
        QCOMPARE(_host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), 1);
        QVERIFY(!QFileInfo::exists(itemsDbPath(account)));
        processDeferredDeletes();
        QVERIFY(!controller);
        QVERIFY(DomainController::forAccount(account)->spacesBeingRemoved().isEmpty());
    }

    /// A removal that falls back to (a) covers the drains in flight: one domain removal, both Spaces gone, the domain set up again once.
    void testFallbackCoversTheDrainsInFlight()
    {
        _hostConfig.deferred = true;
        _hostConfig.preservedPath = QStringLiteral("/preserved/once");
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        for (const auto &id : {QStringLiteral("space-a"), QStringLiteral("space-b"), QStringLiteral("space-c")}) {
            const auto attached = attach(controller, account, id, id);
            _host->releaseAll();
            QVERIFY(attached->ok());
        }
        QPointer<FakeHost> host = _host;
        host->calls.clear();
        int done = 0;
        controller->detachSpace(QStringLiteral("space-a"));
        controller->removeSpace(QStringLiteral("space-a"), [&] { ++done; });
        QVERIFY(localCheckEnds(controller));
        // the server goes away: B can't drain
        controller->setHostState(QStringLiteral("space-c"), Vfs::HostState::Offline);
        controller->detachSpace(QStringLiteral("space-b"));
        controller->removeSpace(QStringLiteral("space-b"), [&] { ++done; });
        QCOMPARE(host->count(QStringLiteral("waitForChangesBelow(%1)").arg(FakeSpaceService::rootId(QStringLiteral("space-a")))), 1);
        QCOMPARE(host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), 1);
        host->releaseAll();
        QCOMPARE(done, 2);
        QCOMPARE(host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), 1);
        // set up again once, for C
        QCOMPARE(host->count(QStringLiteral("addDomain(%1)").arg(domainDisplayName(account))), 1);
        QVERIFY(!controller->store()->space(QStringLiteral("space-a")));
        QVERIFY(!controller->store()->space(QStringLiteral("space-b")));
        QVERIFY(controller->store()->space(QStringLiteral("space-c")));
        auto settings = ConfigFile::makeQSettings();
        QCOMPARE(FileProviderPreservedData::list(settings, account->uuid()).size(), 1);
        QVERIFY(controller->spacesBeingRemoved().isEmpty());
    }

    void testAttachAgainDuringTheDomainRemoval_data()
    {
        QTest::addColumn<bool>("removalSucceeds");
        QTest::newRow("the removal fails") << false;
        QTest::newRow("the removal succeeds") << true;
    }

    /** A Space attached again while the domain is being removed for it (rule (a)) stays: a failed removal is not retried for it (it would drop
     * the live Space's rows), and after a successful one it is set up in the new domain, rows kept.
     */
    void testAttachAgainDuringTheDomainRemoval()
    {
        QFETCH(bool, removalSucceeds);
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        controller->setStartRetryInterval(std::chrono::milliseconds(10));
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        const QString rootA = FakeSpaceService::rootId(QStringLiteral("space-a"));
        QVERIFY(controller->store()->upsert(storedItem(QStringLiteral("a-file"), QStringLiteral("space-a"), rootA, QStringLiteral("f"))) > 0);
        _host->config.deferred = true;
        // the server can't be reached: rule (a) for A
        controller->setHostState(QStringLiteral("space-b"), Vfs::HostState::Offline);
        controller->detachSpace(QStringLiteral("space-a"));
        controller->removeSpace(QStringLiteral("space-a"), {});
        QCOMPARE(_host->calls.filter(QStringLiteral("removeDomain(")).size(), 1);
        QCOMPARE(controller->spacesBeingRemoved(), QSet<QString>({QStringLiteral("space-a")}));

        // the folder is added again before the system answers
        auto again = attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"));
        QVERIFY(!again->done());
        QVERIFY(controller->spacesBeingRemoved().isEmpty());
        if (!removalSucceeds) {
            _host->config.removeError = QStringLiteral("busy");
        }
        _host->releaseAll();
        QVERIFY(again->ok());
        _host->config.removeError.clear();
        _host->config.deferred = false;
        controller->setHostState(QStringLiteral("space-b"), Vfs::HostState::Online);
        // nothing is retried for it, its rows stay
        QTest::qWait(50);
        QCOMPARE(_host->calls.filter(QStringLiteral("removeDomain(")).size(), 1);
        QVERIFY(controller->store()->space(QStringLiteral("space-a")));
        QVERIFY(controller->store()->item(QStringLiteral("a-file")));
        QVERIFY(controller->spacesBeingRemoved().isEmpty());
        // set up in the domain that is there (a new one after a successful removal) and served
        QCOMPARE(_host->count(QStringLiteral("addDomain(%1)").arg(domainDisplayName(account))), 2);
        Error error;
        QByteArray next;
        QCOMPARE(listContainer(controller, rootContainerId(), {}, &error, &next).size(), 2);
        QVERIFY(!itemError(controller, QStringLiteral("a-file")));
    }

    /// An ExcludedFromSync reply makes a removal take rule (a); once a domain removal preserved that, a later removal of the Space drains.
    void testKeptLocalEndsWithTheDomainRemoval()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        for (const auto &id : {QStringLiteral("space-a"), QStringLiteral("space-b"), QStringLiteral("space-c")}) {
            QVERIFY(attach(controller, account, id, id)->ok());
        }
        service(QStringLiteral("space-a"))->config.createError = {ErrorCode::ExcludedFromSync, QStringLiteral("kept local"), {}};
        Item item;
        item.parentId = FakeSpaceService::rootId(QStringLiteral("space-a"));
        item.name = QStringLiteral("x.tmp");
        controller->createItem(item, ItemField::Filename, -1, 0, QStringLiteral("t"), [](const Error &, const Item &, quint64, bool) { });
        _host->calls.clear();
        controller->detachSpace(QStringLiteral("space-a"));
        controller->removeSpace(QStringLiteral("space-a"), {});
        QCOMPARE(_host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), 1);
        QCOMPARE(_host->calls.filter(QStringLiteral("waitForChangesBelow(")).size(), 0);

        // attached again, then removed again: it drains now
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("space-a"))->ok());
        _host->calls.clear();
        controller->detachSpace(QStringLiteral("space-a"));
        controller->removeSpace(QStringLiteral("space-a"), {});
        QVERIFY(localCheckEnds(controller));
        QCOMPARE(_host->calls.filter(QStringLiteral("waitForChangesBelow(")).size(), 1);
        QCOMPARE(_host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), 0);
        QVERIFY(!controller->store()->space(QStringLiteral("space-a")));
    }

    void testResumeOrphanedRemovals()
    {
        _hostConfig.deferred = true;
        _hostConfig.preservedPath = QStringLiteral("/preserved/orphan");
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        // nothing to finish
        QVERIFY(!DomainController::resumeOrphanedRemovals(account));
        processDeferredDeletes();

        QPointer<DomainController> controller = DomainController::forAccount(account);
        for (const auto &id : {QStringLiteral("space-a"), QStringLiteral("space-b")}) {
            const auto attached = attach(controller, account, id, id);
            _host->releaseAll();
            QVERIFY(attached->ok());
        }
        // the account switches to classic, and the app quits before the system answers: A drains, B removes the domain
        for (const auto &id : {QStringLiteral("space-a"), QStringLiteral("space-b")}) {
            controller->detachSpace(id);
            controller->removeSpace(id, {});
        }
        QCOMPARE(controller->spacesBeingRemoved(), QSet<QString>({QStringLiteral("space-a"), QStringLiteral("space-b")}));
        QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit"));
        processDeferredDeletes();
        QVERIFY(!controller);
        QVERIFY(QFileInfo::exists(itemsDbPath(account)));

        // the next launch has no File Provider folder for the account: FolderMan calls the entry point
        _hostConfig.deferred = false;
        QVERIFY(DomainController::resumeOrphanedRemovals(account));
        QCOMPARE(_host->calls, QStringList({QStringLiteral("removeDomain(PreserveDirtyUserData)"), QStringLiteral("connectBackend(nullptr)")}));
        QVERIFY(!QFileInfo::exists(itemsDbPath(account)));
        auto settings = ConfigFile::makeQSettings();
        QCOMPARE(FileProviderPreservedData::list(settings, account->uuid()).size(), 1);
        processDeferredDeletes();
        // retired, nothing left to finish
        QVERIFY(!DomainController::resumeOrphanedRemovals(account));
        QVERIFY(DomainController::forAccount(account)->spacesBeingRemoved().isEmpty());
    }

    /// While a folder of the account runs the domain, the entry point leaves the interrupted removals to it.
    void testResumeOrphanedRemovalsLeavesThemToAFolder()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        _host->config.deferred = true;
        controller->detachSpace(QStringLiteral("space-a"));
        controller->removeSpace(QStringLiteral("space-a"), {});
        QVERIFY(!DomainController::resumeOrphanedRemovals(account));
        QCOMPARE(_host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), 0);
    }

    /// The setup retry after a failed re-setup ends with any successful setup, also one an attach ran: the Spaces that stayed report Idle.
    void testAnAttachEndsTheSetupRetry()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        controller->setStartRetryInterval(std::chrono::hours(1));
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        QSignalSpy states(controller, &DomainController::spaceStateChanged);
        _host->config.waitError = QStringLiteral("no barrier");
        _host->config.addDomainError = QStringLiteral("refused");
        controller->removeSpace(QStringLiteral("space-a"), {});
        QVERIFY(localCheckEnds(controller));
        QVERIFY(!states.isEmpty());
        QCOMPARE(states.last().at(0).toString(), QStringLiteral("space-b"));
        QCOMPARE(states.last().at(1).value<Vfs::BackendState>(), Vfs::BackendState::Error);
        // another folder attaches before the retry: its setup succeeds
        _host->config.addDomainError.clear();
        QVERIFY(attach(controller, account, QStringLiteral("space-c"), QStringLiteral("C"))->ok());
        bool bIdle = false;
        for (const auto &state : states) {
            bIdle = (state.at(0).toString() == QLatin1String("space-b")) ? state.at(1).value<Vfs::BackendState>() == Vfs::BackendState::Idle : bIdle;
        }
        QVERIFY(bIdle);
    }

    /// Attaching a draining Space again ends the drain: it stays, served by the same service.
    void testAttachingAgainEndsTheDrain()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        _host->config.deferred = true;
        controller->detachSpace(QStringLiteral("space-a"));
        int done = 0;
        controller->removeSpace(QStringLiteral("space-a"), [&] { ++done; });
        QVERIFY(localCheckEnds(controller));
        QPointer<FakeSpaceService> draining = service(QStringLiteral("space-a"));
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QCOMPARE(done, 1);
        _host->releaseAll();
        QCOMPARE(done, 1);
        QVERIFY(controller->store()->space(QStringLiteral("space-a")));
        QVERIFY(controller->store()->item(FakeSpaceService::rootId(QStringLiteral("space-a"))));
        QCOMPARE(_host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), 0);
        QVERIFY(draining && !draining->calls.contains(QStringLiteral("stop")));
        QCOMPARE(service(QStringLiteral("space-a")), draining.data());
    }

    /** Rule (a): every folder goes in a row (leaving File Provider mode, removing the account). The first ones drain while others stay;
     * the last one removes the domain once, which covers the drains in flight; nothing is left.
     */
    void testRemovingEveryFolderRemovesTheDomainOnce()
    {
        _hostConfig.deferred = true;
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        for (const auto &id : {QStringLiteral("space-a"), QStringLiteral("space-b"), QStringLiteral("space-c")}) {
            const auto attached = attach(controller, account, id, id);
            _host->releaseAll();
            QVERIFY(attached->ok());
        }
        QPointer<FakeHost> host = _host;
        host->calls.clear();
        int done = 0;
        for (const auto &id : {QStringLiteral("space-a"), QStringLiteral("space-b"), QStringLiteral("space-c")}) {
            controller->detachSpace(id);
            controller->removeSpace(id, [&] { ++done; });
            QVERIFY(localCheckEnds(controller));
        }
        QCOMPARE(host->calls,
            QStringList({QStringLiteral("waitForChangesBelow(%1)").arg(FakeSpaceService::rootId(QStringLiteral("space-a"))),
                QStringLiteral("waitForChangesBelow(%1)").arg(FakeSpaceService::rootId(QStringLiteral("space-b"))),
                QStringLiteral("removeDomain(PreserveDirtyUserData)")}));
        // the rows stay while the system has the items
        QCOMPARE(controller->store()->spaces().size(), 3);
        host->releaseAll();
        QCOMPARE(done, 3);
        QCOMPARE(host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), 1);
        QCOMPARE(host->count(QStringLiteral("addDomain(%1)").arg(domainDisplayName(account))), 0);
        QCOMPARE(host->workingSetSignals(), 0);
        QVERIFY(!QFileInfo::exists(itemsDbPath(account)));
        processDeferredDeletes();
        QVERIFY(!controller);
    }

    /// A removal that fails keeps the Space's rows (the system keeps showing it) and is tried again.
    void testFailedRemovalKeepsTheRowsAndRetries()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        controller->setStartRetryInterval(std::chrono::milliseconds(10));
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        // no drain: (a)
        _host->config.waitError = QStringLiteral("no barrier");
        _host->config.removeError = QStringLiteral("busy");
        _host->calls.clear();
        controller->removeSpace(QStringLiteral("space-a"), {});
        QVERIFY(localCheckEnds(controller));
        QCOMPARE(_host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), 1);
        QVERIFY(controller->store()->space(QStringLiteral("space-a")));
        QCOMPARE(_host->workingSetSignals(), 0);
        // tried again until it succeeds
        QTRY_VERIFY(_host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")) >= 2);
        QVERIFY(controller->store()->space(QStringLiteral("space-a")));
        _host->config.removeError.clear();
        QTRY_VERIFY(!controller->store()->space(QStringLiteral("space-a")));
        QVERIFY(controller->store()->space(QStringLiteral("space-b")));
        QCOMPARE(_host->workingSetSignals(), 0);
    }

    /// The domain can't be set up again for the Spaces that stay (after (a) for one of them): each reports Error, and the setup is tried
    /// again until it succeeds; then each reports Idle.
    void testFailedSetupAfterARemovalIsRetried()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        controller->setStartRetryInterval(std::chrono::milliseconds(10));
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        QSignalSpy states(controller, &DomainController::spaceStateChanged);
        _host->config.waitError = QStringLiteral("no barrier");
        _host->config.addDomainError = QStringLiteral("refused");
        controller->removeSpace(QStringLiteral("space-a"), {});
        QVERIFY(localCheckEnds(controller));
        QCOMPARE(_host->count(QStringLiteral("removeDomain(PreserveDirtyUserData)")), 1);
        QVERIFY(!states.isEmpty());
        QCOMPARE(states.last().at(0).toString(), QStringLiteral("space-b"));
        QCOMPARE(states.last().at(1).value<Vfs::BackendState>(), Vfs::BackendState::Error);
        // tried again
        const int adds = _host->count(QStringLiteral("addDomain(%1)").arg(domainDisplayName(account)));
        QTRY_VERIFY(_host->count(QStringLiteral("addDomain(%1)").arg(domainDisplayName(account))) > adds);
        _host->config.addDomainError.clear();
        QTRY_VERIFY(states.last().at(1).value<Vfs::BackendState>() == Vfs::BackendState::Idle);
        QCOMPARE(states.last().at(0).toString(), QStringLiteral("space-b"));
        QVERIFY(_host->calls.contains(QStringLiteral("connectBackend()")));
        QVERIFY(!itemError(controller, FakeSpaceService::rootId(QStringLiteral("space-b"))));
        // nothing more to retry
        const int addsAfter = _host->count(QStringLiteral("addDomain(%1)").arg(domainDisplayName(account)));
        QTest::qWait(50);
        QCOMPARE(_host->count(QStringLiteral("addDomain(%1)").arg(domainDisplayName(account))), addsAfter);
    }

    /// NSFileProviderCreateItemDeletionConflicted: the system re-creates an item whose deletion met a local change. Never NoSuchItem.
    void testDeletionConflictedCreate()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        const QString rootA = FakeSpaceService::rootId(QStringLiteral("space-a"));
        FakeSpaceService *a = service(QStringLiteral("space-a"));
        const auto create = [&](const QString &parentId, quint64 options) {
            Error result{ErrorCode::Unsupported, QStringLiteral("not called"), {}};
            Item item;
            item.id = QStringLiteral("deleted-item");
            item.parentId = parentId;
            item.name = QStringLiteral("edited.txt");
            const int fd = makeDescriptor();
            controller->createItem(item, ItemField::Contents | ItemField::Filename, fd, options, QStringLiteral("t"),
                [&](const Error &error, const Item &, quint64, bool) { result = error; });
            [&] { QVERIFY(!isOpen(fd)); }();
            return result;
        };
        a->calls.clear();
        // its Space is gone (the Space folder itself, or a folder nobody knows): it stays local with an error
        QCOMPARE(create(rootContainerId(), CreateOption::DeletionConflicted).code, ErrorCode::CannotSynchronize);
        QCOMPARE(create(QStringLiteral("unknown-folder"), CreateOption::DeletionConflicted).code, ErrorCode::CannotSynchronize);
        // without the flag, as before
        QCOMPARE(create(rootContainerId(), 0).code, ErrorCode::NotPermitted);
        QCOMPARE(create(QStringLiteral("unknown-folder"), 0).code, ErrorCode::NoSuchItem);
        QVERIFY(a->calls.isEmpty());
        // under a live Space: a create like any other
        QVERIFY(!create(rootA, CreateOption::DeletionConflicted));
        QCOMPARE(a->calls, QStringList({QStringLiteral("create(%1, edited.txt)").arg(rootA)}));
        // whose NoSuchItem (its folder gone meanwhile) doesn't make the system delete it
        a->config.createError = {ErrorCode::NoSuchItem, QStringLiteral("gone"), {}, rootA};
        QCOMPARE(create(rootA, CreateOption::DeletionConflicted).code, ErrorCode::CannotSynchronize);
        QCOMPARE(create(rootA, 0).code, ErrorCode::NoSuchItem);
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

        // attached while its service starts: detaching stops it, its start() answering ServerUnreachable is ignored
        _serviceConfigs[QStringLiteral("space-d")].deferStart = true;
        auto starting = attach(controller, account, QStringLiteral("space-d"), QStringLiteral("D"));
        QPointer<FakeSpaceService> space = service(QStringLiteral("space-d"));
        QVERIFY(space);
        QVERIFY(starting->ok());
        QSignalSpy states(controller, &DomainController::spaceStateChanged);
        controller->detachSpace(QStringLiteral("space-d"));
        QCOMPARE(space->calls, QStringList({QStringLiteral("start"), QStringLiteral("stop")}));
        QCOMPARE(states.count(), 0);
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

    void testStartFailureIsRetried()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QCOMPARE(controller->startRetryInterval(), std::chrono::milliseconds(30000));
        _serviceConfigs[QStringLiteral("space-a")].startError = {ErrorCode::ServerUnreachable, QStringLiteral("offline"), {}};
        QSignalSpy states(controller, &DomainController::spaceStateChanged);

        // the server can't be reached: the attach succeeds all the same, the Space is offline
        auto result = attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"));
        QVERIFY(result->ok());
        QCOMPARE(result->root, rootPath + QStringLiteral("/A/"));
        QPointer<FakeSpaceService> space = service(QStringLiteral("space-a"));
        processDeferredDeletes();
        QVERIFY(space);
        QCOMPARE(states.count(), 1);
        QCOMPARE(states.first().at(0).toString(), QStringLiteral("space-a"));
        QCOMPARE(states.first().at(1).value<Vfs::BackendState>(), Vfs::BackendState::Offline);
        QCOMPARE(states.first().at(2).toString(), QStringLiteral("offline"));
        QCOMPARE(space->scans, 0);
        QCOMPARE(controller->store()->space(QStringLiteral("space-a"))->folderName, QStringLiteral("A"));
        // requests into it are unreachable, for the system to retry
        const QString rootA = FakeSpaceService::rootId(QStringLiteral("space-a"));
        QVERIFY(controller->store()->upsert(storedItem(QStringLiteral("a-file"), QStringLiteral("space-a"), rootA, QStringLiteral("f"))) > 0);
        QCOMPARE(itemError(controller, QStringLiteral("a-file")).code, ErrorCode::ServerUnreachable);
        QCOMPARE(space->calls.count(QStringLiteral("start")), 1);

        // the host comes back online: tried again (and failing again, still offline)
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Offline);
        QCOMPARE(space->calls.count(QStringLiteral("start")), 1);
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Online);
        QCOMPARE(space->calls.count(QStringLiteral("start")), 2);
        QCOMPARE(states.count(), 2);
        QCOMPARE(states.last().at(1).value<Vfs::BackendState>(), Vfs::BackendState::Offline);

        // the timer, while it keeps failing: signed out of the server is offline too, any other error is an error
        const auto lastState = [&] { return states.last().at(1).value<Vfs::BackendState>(); };
        const auto lastMessage = [&] { return states.last().at(2).toString(); };
        space->config.startError = {ErrorCode::NotAuthenticated, QStringLiteral("who are you"), {}};
        controller->setStartRetryInterval(std::chrono::milliseconds(10));
        QTRY_COMPARE(lastMessage(), QStringLiteral("who are you"));
        QCOMPARE(lastState(), Vfs::BackendState::Offline);
        space->config.startError = {ErrorCode::CannotSynchronize, QStringLiteral("broken"), {}};
        QTRY_COMPARE(lastState(), Vfs::BackendState::Error);
        QCOMPARE(lastMessage(), QStringLiteral("broken"));
        QCOMPARE(itemError(controller, QStringLiteral("a-file")).code, ErrorCode::ServerUnreachable);
        QCOMPARE(space->scans, 0);

        // it works at last: scanned, routed, and the Space reports idle
        space->config.startError = {};
        QTRY_COMPARE(lastState(), Vfs::BackendState::Idle);
        QCOMPARE(space->scans, 1);
        QVERIFY(!itemError(controller, QStringLiteral("a-file")));
        // and no more attempts
        const auto startsBefore = space->calls.count(QStringLiteral("start"));
        const auto statesBefore = states.count();
        QTest::qWait(100);
        QCOMPARE(space->calls.count(QStringLiteral("start")), startsBefore);
        QCOMPARE(states.count(), statesBefore);
    }

    void testStartWaitsForTheHost()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QSignalSpy states(controller, &DomainController::spaceStateChanged);

        // offline before the attach: no start() that could only fail, and nothing reported
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Offline);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        FakeSpaceService *a = service(QStringLiteral("space-a"));
        QVERIFY(a->calls.isEmpty());
        QCOMPARE(states.count(), 0);
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Paused);
        QVERIFY(a->calls.isEmpty());

        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Online);
        QCOMPARE(a->calls, QStringList({QStringLiteral("start")}));
        QCOMPARE(a->scans, 1);
        QCOMPARE(states.count(), 0);
    }

    /** A start() the service ends because the host state left Online is no failure of the Space: nothing is reported, no timer
     * is armed for it, the start runs again when Online returns. A genuine failure while Online is reported and retried.
     */
    void testStartInterruptedByTheHostStateIsNotAFailure()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        controller->setStartRetryInterval(std::chrono::milliseconds(10));
        const QString id = QStringLiteral("space-a");
        _serviceConfigs[id].deferStart = true;
        _serviceConfigs[id].endStartWhenLeavingOnline = true;
        QSignalSpy states(controller, &DomainController::spaceStateChanged);
        QVERIFY(attach(controller, account, id, QStringLiteral("A"))->ok());
        FakeSpaceService *a = service(id);
        const auto starts = [&] { return a->calls.count(QStringLiteral("start")); };
        QCOMPARE(starts(), 1);

        // every way of leaving Online ends the pending start; none is reported or retried by the timer, each Online starts it again
        int expectedStarts = 1;
        for (const auto state : {Vfs::HostState::Offline, Vfs::HostState::Paused, Vfs::HostState::SignedOut}) {
            controller->setHostState(id, state);
            QVERIFY(!a->pendingStart);
            QTest::qWait(60);
            QCOMPARE(starts(), expectedStarts);
            QCOMPARE(states.count(), 0);
            controller->setHostState(id, Vfs::HostState::Online);
            QCOMPARE(starts(), ++expectedStarts);
            QVERIFY(a->pendingStart);
        }
        // it finishes: started and scanned, and nothing was ever reported
        a->config.startError = {};
        a->finishStart();
        QVERIFY(a->scans >= 1);
        QCOMPARE(states.count(), 0);
        QTest::qWait(60);
        QCOMPARE(starts(), expectedStarts);

        // a genuine failure while Online is reported, and the timer retries it
        a->calls.clear();
        controller->detachSpace(id);
        processDeferredDeletes();
        QVERIFY(attach(controller, account, id, QStringLiteral("A"))->ok());
        a = service(id);
        a->config.startError = {ErrorCode::CannotSynchronize, QStringLiteral("broken"), {}};
        a->finishStart();
        QCOMPARE(states.count(), 1);
        QCOMPARE(states.last().at(1).value<Vfs::BackendState>(), Vfs::BackendState::Error);
        QCOMPARE(states.last().at(2).toString(), QStringLiteral("broken"));
        QTRY_COMPARE(a->calls.count(QStringLiteral("start")), 2);
        // its retry is interrupted: not reported again, and Online brings the next attempt (which, succeeding, reports Idle)
        controller->setHostState(id, Vfs::HostState::Paused);
        QCOMPARE(states.count(), 1);
        QTest::qWait(60);
        QCOMPARE(a->calls.count(QStringLiteral("start")), 2);
        controller->setHostState(id, Vfs::HostState::Online);
        QCOMPARE(a->calls.count(QStringLiteral("start")), 3);
        a->config.startError = {};
        a->finishStart();
        QCOMPARE(states.count(), 2);
        QCOMPARE(states.last().at(1).value<Vfs::BackendState>(), Vfs::BackendState::Idle);
    }

    void testSpaceChangedRetriesTheStart()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        Account *account = accountState->account();
        QVERIFY(serveDrives(account, {{QStringLiteral("space-a"), QStringLiteral("\"1\"")}}));
        Q_EMIT account->credentialsFetched();
        QTRY_VERIFY(account->spacesManager()->space(QStringLiteral("space-a")));

        DomainController *controller = DomainController::forAccount(account);
        _serviceConfigs[QStringLiteral("space-a")].startError = {ErrorCode::ServerUnreachable, QStringLiteral("offline"), {}};
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        FakeSpaceService *a = service(QStringLiteral("space-a"));
        QCOMPARE(a->calls.count(QStringLiteral("start")), 1);
        a->config.startError = {};

        // the server reports the Space again: started, then scanned
        QVERIFY(serveDrives(account, {{QStringLiteral("space-a"), QStringLiteral("\"2\"")}}));
        QSignalSpy changed(account->spacesManager(), &GraphApi::SpacesManager::spaceChanged);
        Q_EMIT account->credentialsFetched();
        QTRY_COMPARE(changed.size(), 1);
        QCOMPARE(a->calls.count(QStringLiteral("start")), 2);
        QCOMPARE(a->scans, 1);
    }

    /// Nothing starts a Space again while its start() runs: the host coming back online, the server announcing the Space, the retry timer.
    void testNoSecondStartWhileStarting()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        Account *account = accountState->account();
        QVERIFY(serveDrives(account, {{QStringLiteral("space-a"), QStringLiteral("\"1\"")}}));
        Q_EMIT account->credentialsFetched();
        QTRY_VERIFY(account->spacesManager()->space(QStringLiteral("space-a")));
        DomainController *controller = DomainController::forAccount(account);
        controller->setStartRetryInterval(std::chrono::milliseconds(10));
        // the first start fails, the timer starts the second, which waits
        _serviceConfigs[QStringLiteral("space-a")].startError = {ErrorCode::ServerUnreachable, QStringLiteral("offline"), {}};
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        FakeSpaceService *a = service(QStringLiteral("space-a"));
        a->config.startError = {};
        a->config.deferStart = true;
        QTRY_COMPARE(a->calls.count(QStringLiteral("start")), 2);

        // while it waits
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Offline);
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Online);
        QVERIFY(serveDrives(account, {{QStringLiteral("space-a"), QStringLiteral("\"2\"")}}));
        QSignalSpy changed(account->spacesManager(), &GraphApi::SpacesManager::spaceChanged);
        Q_EMIT account->credentialsFetched();
        QTRY_COMPARE(changed.size(), 1);
        QTest::qWait(50);
        QCOMPARE(a->calls.count(QStringLiteral("start")), 2);
        QCOMPARE(a->scans, 0);

        // it ends once
        a->finishStart();
        QCOMPARE(a->scans, 1);
        QTest::qWait(50);
        QCOMPARE(a->calls.count(QStringLiteral("start")), 2);
    }

    /** A start() that completes after the Space was detached, removed, shut down with the app, or attached again.
     *
     * A SpaceService answers a pending start() from stop() (ServerUnreachable) and nothing afterwards, but the
     * controller does not rely on it: the late answer, a success or a failure, changes nothing and starts no retry.
     */
    void testLateStartCompletionIsIgnored_data()
    {
        QTest::addColumn<QString>("scenario");
        QTest::addColumn<int>("errorCode");
        for (const QString &scenario : {QStringLiteral("detach"), QStringLiteral("remove"), QStringLiteral("quit"), QStringLiteral("reattach")}) {
            QTest::addRow("%s, succeeds", qPrintable(scenario)) << scenario << static_cast<int>(ErrorCode::None);
            QTest::addRow("%s, offline", qPrintable(scenario)) << scenario << static_cast<int>(ErrorCode::ServerUnreachable);
            QTest::addRow("%s, error", qPrintable(scenario)) << scenario << static_cast<int>(ErrorCode::CannotSynchronize);
        }
    }

    void testLateStartCompletionIsIgnored()
    {
        QFETCH(QString, scenario);
        QFETCH(int, errorCode);
        const QString spaceA = QStringLiteral("space-a");

        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        auto &config = _serviceConfigs[spaceA];
        config.deferStart = true;
        config.keepStartOnStop = true;
        // a stopped service writes nothing
        config.storeRoot = false;
        QSignalSpy states(controller, &DomainController::spaceStateChanged);
        QVERIFY(attach(controller, account, spaceA, QStringLiteral("A"))->ok());
        QPointer<FakeSpaceService> old = service(spaceA);
        QPointer<FakeHost> host = _host;
        QVERIFY(old);
        QCOMPARE(old->calls, QStringList({QStringLiteral("start")}));
        // a retry would show within the wait below
        controller->setStartRetryInterval(std::chrono::milliseconds(10));

        if (scenario == QLatin1String("detach")) {
            controller->detachSpace(spaceA);
        } else if (scenario == QLatin1String("remove")) {
            controller->removeSpace(spaceA, {});
        } else if (scenario == QLatin1String("quit")) {
            QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit"));
        } else {
            controller->detachSpace(spaceA);
            // the second service starts at once
            config.deferStart = false;
            config.keepStartOnStop = false;
            QVERIFY(attach(controller, account, spaceA, QStringLiteral("A"))->ok());
            QVERIFY(service(spaceA) != old.data());
        }
        QCOMPARE(old->calls, QStringList({QStringLiteral("start"), QStringLiteral("stop")}));
        const QStringList hostCalls = host->calls;
        const int created = _servicesCreated.size();

        old->config.startError = errorCode == static_cast<int>(ErrorCode::None) ? Error() : Error{static_cast<ErrorCode>(errorCode), QStringLiteral("late"), {}};
        old->finishStart();
        // nothing scanned, signalled or started again by the answer itself
        QCOMPARE(old->scans, 0);
        QCOMPARE(old->calls.count(QStringLiteral("start")), 1);
        QCOMPARE(host->calls, hostCalls);
        QVERIFY(states.isEmpty());
        // longer than several retry intervals (the deleted services and the host are gone after it)
        QTest::qWait(80);
        QVERIFY(states.isEmpty());
        QCOMPARE(_servicesCreated.size(), created);

        if (scenario == QLatin1String("remove")) {
            QVERIFY(!QFileInfo::exists(itemsDbPath(account)));
        } else {
            QVERIFY(QFileInfo::exists(itemsDbPath(account)));
        }
        if (scenario == QLatin1String("detach")) {
            QVERIFY(controller->store()->space(spaceA));
        }
        if (scenario == QLatin1String("reattach")) {
            // the new service is the Space's: started once, scanned once, routed to, never reported failing
            FakeSpaceService *current = service(spaceA);
            QCOMPARE(current->calls.count(QStringLiteral("start")), 1);
            QCOMPARE(current->scans, 1);
            QVERIFY(controller->store()->upsert(storedItem(QStringLiteral("a-file"), spaceA, QStringLiteral("root-parent"), QStringLiteral("f"))) > 0);
            QVERIFY(!itemError(controller, QStringLiteral("a-file")));
            QCOMPARE(current->calls.last(), QStringLiteral("item(a-file)"));
        }
    }

    /// Every kind of request into a Space whose start() is still running: ServerUnreachable, descriptors closed, nothing reaches the service.
    void testRoutesIntoAStartingSpace()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        _serviceConfigs[QStringLiteral("space-a")].deferStart = true;
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        FakeSpaceService *a = service(QStringLiteral("space-a"));
        FakeSpaceService *b = service(QStringLiteral("space-b"));
        ItemStore *store = controller->store();
        QVERIFY(store->upsert(storedItem(QStringLiteral("a-dir"), QStringLiteral("space-a"), FakeSpaceService::rootId(QStringLiteral("space-a")), QStringLiteral("dir"), true)) > 0);
        QVERIFY(store->upsert(storedItem(QStringLiteral("a-file"), QStringLiteral("space-a"), QStringLiteral("a-dir"), QStringLiteral("file"))) > 0);
        QVERIFY(store->upsert(storedItem(QStringLiteral("b-file"), QStringLiteral("space-b"), FakeSpaceService::rootId(QStringLiteral("space-b")), QStringLiteral("file"))) > 0);
        QCOMPARE(a->calls, QStringList({QStringLiteral("start")}));
        b->calls.clear();

        // each call type; the result is the error, and the descriptor handed in is closed
        const auto list = [&](const QString &container) {
            Error error;
            QByteArray next;
            listContainer(controller, container, {}, &error, &next);
            return error;
        };
        const auto fetch = [&](const QString &id) {
            Error result{ErrorCode::Unsupported, QStringLiteral("not called"), {}};
            const int fd = makeDescriptor();
            controller->fetchContents(id, {}, fd, QStringLiteral("t1"), [&](const Error &error, const Item &) { result = error; });
            [&] { QVERIFY(!isOpen(fd)); }();
            return result;
        };
        const auto create = [&](const QString &parentId) {
            Error result{ErrorCode::Unsupported, QStringLiteral("not called"), {}};
            Item itemTemplate;
            itemTemplate.id = QStringLiteral("new");
            itemTemplate.parentId = parentId;
            itemTemplate.name = QStringLiteral("new.txt");
            const int fd = makeDescriptor();
            controller->createItem(itemTemplate, ItemField::Contents, fd, 0, QStringLiteral("t2"),
                [&](const Error &error, const Item &, quint64, bool) { result = error; });
            [&] { QVERIFY(!isOpen(fd)); }();
            return result;
        };
        const auto modify = [&](const QString &id) {
            Error result{ErrorCode::Unsupported, QStringLiteral("not called"), {}};
            Item item;
            item.id = id;
            item.name = QStringLiteral("renamed");
            const int fd = makeDescriptor();
            controller->modifyItem(item, {}, ItemField::Filename | ItemField::Contents, fd, 0, QStringLiteral("t3"),
                [&](const Error &error, const Item &, quint64, bool) { result = error; });
            [&] { QVERIFY(!isOpen(fd)); }();
            return result;
        };
        const auto remove = [&](const QString &id) {
            Error result{ErrorCode::Unsupported, QStringLiteral("not called"), {}};
            // the system has every item (deliver before delete is tested on its own)
            deliverAll(controller);
            controller->deleteItem(id, {}, 0, [&](const Error &error) { result = error; });
            return result;
        };
        const auto action = [&](const QStringList &ids) {
            Error result{ErrorCode::Unsupported, QStringLiteral("not called"), {}};
            controller->performAction(QStringLiteral("act"), ids, [&](const Error &error) { result = error; });
            return result;
        };

        QCOMPARE(itemError(controller, QStringLiteral("a-file")).code, ErrorCode::ServerUnreachable);
        QCOMPARE(list(QStringLiteral("a-dir")).code, ErrorCode::ServerUnreachable);
        QCOMPARE(fetch(QStringLiteral("a-file")).code, ErrorCode::ServerUnreachable);
        QCOMPARE(create(QStringLiteral("a-dir")).code, ErrorCode::ServerUnreachable);
        QCOMPARE(modify(QStringLiteral("a-file")).code, ErrorCode::ServerUnreachable);
        QCOMPARE(remove(QStringLiteral("a-file")).code, ErrorCode::ServerUnreachable);
        QCOMPARE(action({QStringLiteral("a-file")}).code, ErrorCode::ServerUnreachable);
        // an action over both Spaces fails as a whole before any Space is called
        QCOMPARE(action({QStringLiteral("b-file"), QStringLiteral("a-file")}).code, ErrorCode::ServerUnreachable);
        QVERIFY(b->calls.isEmpty());
        // the Space is known, so it is not a missing item
        QVERIFY(itemError(controller, QStringLiteral("a-file")).missingId.isEmpty());
        // another Space is served meanwhile
        QVERIFY(!itemError(controller, QStringLiteral("b-file")));
        // only the transfer cancellation reaches the service (a transfer may have begun with an earlier start)
        controller->cancelTransfer(QStringLiteral("t9"));
        QCOMPARE(a->calls, QStringList({QStringLiteral("start"), QStringLiteral("cancel(t9)")}));
        a->calls.clear();

        // started: each is answered by the Space
        a->finishStart();
        QVERIFY(!itemError(controller, QStringLiteral("a-file")));
        QVERIFY(!list(QStringLiteral("a-dir")));
        QVERIFY(!fetch(QStringLiteral("a-file")));
        QVERIFY(!create(QStringLiteral("a-dir")));
        QVERIFY(!modify(QStringLiteral("a-file")));
        QVERIFY(!remove(QStringLiteral("a-file")));
        QVERIFY(!action({QStringLiteral("a-file")}));
        QCOMPARE(a->calls,
            QStringList({QStringLiteral("item(a-file)"), QStringLiteral("enumerate(a-dir, )"), QStringLiteral("fetch(a-file, t1)"),
                QStringLiteral("create(a-dir, new.txt)"), QStringLiteral("modify(a-file, )"), QStringLiteral("delete(a-file)"),
                QStringLiteral("action(act: a-file)")}));
    }

    /// NoSuchItem names the item the system should drop: the item of the request, or the new parent of a create or move.
    void testNoSuchItemNamesTheMissingItem()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        ItemStore *store = controller->store();
        const QString rootA = FakeSpaceService::rootId(QStringLiteral("space-a"));
        QVERIFY(store->upsert(storedItem(QStringLiteral("a-dir"), QStringLiteral("space-a"), rootA, QStringLiteral("dir"), true)) > 0);
        QVERIFY(store->upsert(storedItem(QStringLiteral("a-file"), QStringLiteral("space-a"), QStringLiteral("a-dir"), QStringLiteral("file"))) > 0);
        QVERIFY(store->upsert(storedItem(QStringLiteral("a-gone"), QStringLiteral("space-a"), rootA, QStringLiteral("gone"))) > 0);
        QVERIFY(store->tombstone(QStringLiteral("a-gone")) > 0);
        FakeSpaceService *a = service(QStringLiteral("space-a"));
        a->calls.clear();

        // each unknown or deleted id is its own missing item
        for (const QString &missing : {QStringLiteral("unknown"), QStringLiteral("a-gone")}) {
            QCOMPARE(itemError(controller, missing).code, ErrorCode::NoSuchItem);
            QCOMPARE(itemError(controller, missing).missingId, missing);

            Error error;
            QByteArray next;
            listContainer(controller, missing, {}, &error, &next);
            QCOMPARE(error.code, ErrorCode::NoSuchItem);
            QCOMPARE(error.missingId, missing);

            Error result;
            int fd = makeDescriptor();
            controller->fetchContents(missing, {}, fd, QStringLiteral("t"), [&](const Error &e, const Item &) { result = e; });
            QCOMPARE(result.code, ErrorCode::NoSuchItem);
            QCOMPARE(result.missingId, missing);
            QVERIFY(!isOpen(fd));

            result = {};
            controller->deleteItem(missing, {}, 0, [&](const Error &e) { result = e; });
            QCOMPARE(result.code, ErrorCode::NoSuchItem);
            QCOMPARE(result.missingId, missing);

            // an action names the first id that is missing
            result = {};
            controller->performAction(QStringLiteral("act"), {QStringLiteral("a-file"), missing}, [&](const Error &e) { result = e; });
            QCOMPARE(result.code, ErrorCode::NoSuchItem);
            QCOMPARE(result.missingId, missing);

            // a modify names the item, unless the move's new parent is the missing one
            Item item;
            item.id = missing;
            item.parentId = QStringLiteral("a-dir");
            fd = makeDescriptor();
            result = {};
            controller->modifyItem(item, {}, ItemField::Filename, fd, 0, QStringLiteral("t"), [&](const Error &e, const Item &, quint64, bool) { result = e; });
            QCOMPARE(result.code, ErrorCode::NoSuchItem);
            QCOMPARE(result.missingId, missing);
            QVERIFY(!isOpen(fd));

            item.id = QStringLiteral("a-file");
            item.parentId = missing;
            result = {};
            controller->modifyItem(item, {}, ItemField::ParentItemIdentifier, -1, 0, QStringLiteral("t"),
                [&](const Error &e, const Item &, quint64, bool) { result = e; });
            QCOMPARE(result.code, ErrorCode::NoSuchItem);
            QCOMPARE(result.missingId, missing);

            // a create names the parent
            Item itemTemplate;
            itemTemplate.id = QStringLiteral("new");
            itemTemplate.parentId = missing;
            itemTemplate.name = QStringLiteral("new.txt");
            fd = makeDescriptor();
            result = {};
            controller->createItem(itemTemplate, ItemField::Contents, fd, 0, QStringLiteral("t"),
                [&](const Error &e, const Item &, quint64, bool) { result = e; });
            QCOMPARE(result.code, ErrorCode::NoSuchItem);
            QCOMPARE(result.missingId, missing);
            QVERIFY(!isOpen(fd));
        }
        QVERIFY(a->calls.isEmpty());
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

        // a newer extension is refused and left running: asked to exit, the system would only start it again
        controller->hello(DomainController::protocolVersion + 1, domainId, reply);
        QVERIFY(!error);
        QVERIFY(!ok);
        QCOMPARE(version, appVersion);
        QCOMPARE(_host->calls.filter(QStringLiteral("requestExtensionTermination")).size(), 0);

        // an older one is also asked to exit
        controller->hello(DomainController::protocolVersion - 1, domainId, reply);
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

        // b's start() has stored its root row but not completed; the attach did
        auto starting = attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"));
        QVERIFY(starting->ok());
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
        QCOMPARE(_host->workingSetSignals(), signalsBefore);
        service(QStringLiteral("space-b"))->finishStart();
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
        QVERIFY(attach(controller, account, QStringLiteral("space-c"), QStringLiteral("C"))->ok());
        service(QStringLiteral("space-c"))->config.startError = {ErrorCode::ServerUnreachable, QStringLiteral("offline"), {}};
        service(QStringLiteral("space-c"))->finishStart();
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
        QVERIFY(!deliverAll(controller));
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
        // the missing item is the parent
        const Error unknownParent = create(QStringLiteral("unknown"));
        QCOMPARE(unknownParent.code, ErrorCode::NoSuchItem);
        QCOMPARE(unknownParent.missingId, QStringLiteral("unknown"));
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
        // a move to a missing parent names the parent, not the item moved
        const Error unknownNewParent = modify(QStringLiteral("a-file"), QStringLiteral("unknown-parent"), ItemField::ParentItemIdentifier);
        QCOMPARE(unknownNewParent.code, ErrorCode::NoSuchItem);
        QCOMPARE(unknownNewParent.missingId, QStringLiteral("unknown-parent"));
        const Error unknownItem = modify(QStringLiteral("unknown"), QStringLiteral("unknown-parent"), ItemField::ParentItemIdentifier);
        QCOMPARE(unknownItem.code, ErrorCode::NoSuchItem);
        QCOMPARE(unknownItem.missingId, QStringLiteral("unknown"));
        QCOMPARE(modify(rootContainerId(), rootContainerId(), ItemField::Filename).code, ErrorCode::NotPermitted);
        QVERIFY(a->calls.isEmpty());
        QVERIFY(b->calls.isEmpty());

        // unknown ids
        QCOMPARE(itemError(controller, QStringLiteral("unknown")).code, ErrorCode::NoSuchItem);
        QCOMPARE(itemError(controller, QStringLiteral("unknown")).missingId, QStringLiteral("unknown"));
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
        QCOMPARE(itemError(controller, QStringLiteral("b-file")).missingId, QStringLiteral("b-file"));
        // a create or move into a deleted folder names the folder
        QCOMPARE(create(QStringLiteral("b-file")).missingId, QStringLiteral("b-file"));
        QCOMPARE(modify(QStringLiteral("a-file"), QStringLiteral("b-file"), ItemField::ParentItemIdentifier).missingId, QStringLiteral("b-file"));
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

    /** A file the store tombstoned (e.g. moved on the server into a folder nobody listed) with a local edit: the edit goes to
     * its Space when the item's folder is live there (the stored one, else the one the system has it in); everything else
     * about a tombstoned id stays NoSuchItem.
     */
    void testEditOfATombstonedFileIsRouted()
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
        QVERIFY(store->upsert(storedItem(QStringLiteral("a-other"), QStringLiteral("space-a"), rootA, QStringLiteral("other"), true)) > 0);
        QVERIFY(store->upsert(storedItem(QStringLiteral("a-file"), QStringLiteral("space-a"), QStringLiteral("a-dir"), QStringLiteral("file"))) > 0);
        QVERIFY(store->upsert(storedItem(QStringLiteral("a-sub"), QStringLiteral("space-a"), QStringLiteral("a-dir"), QStringLiteral("sub"), true)) > 0);
        QVERIFY(store->upsert(storedItem(QStringLiteral("a-deep"), QStringLiteral("space-a"), QStringLiteral("a-sub"), QStringLiteral("deep"))) > 0);
        QVERIFY(store->tombstone(QStringLiteral("a-file")) > 0);
        QVERIFY(store->tombstoneSubtree(QStringLiteral("a-sub")) > 0);
        FakeSpaceService *a = service(QStringLiteral("space-a"));
        FakeSpaceService *b = service(QStringLiteral("space-b"));
        a->calls.clear();
        b->calls.clear();

        const auto modify = [&](const QString &id, const QString &parentId, quint64 fields, bool withContents) {
            Item item;
            item.id = id;
            item.parentId = parentId;
            item.name = QStringLiteral("name");
            const int fd = withContents ? makeDescriptor() : -1;
            Error result{ErrorCode::Unsupported, QStringLiteral("not called"), {}};
            controller->modifyItem(item, {}, fields, fd, 0, QStringLiteral("t"), [&](const Error &e, const Item &, quint64, bool) { result = e; });
            if (withContents) {
                [&] { QVERIFY(!isOpen(fd)); }();
            }
            return result;
        };

        // the edit, in place, moved within the Space, or renamed: to the Space
        QVERIFY(!modify(QStringLiteral("a-file"), QStringLiteral("a-dir"), ItemField::Contents, true));
        QVERIFY(!modify(QStringLiteral("a-file"), QStringLiteral("a-other"), ItemField::Contents | ItemField::ParentItemIdentifier, true));
        QVERIFY(!modify(QStringLiteral("a-file"), QStringLiteral("a-dir"), ItemField::Contents | ItemField::Filename, true));
        QCOMPARE(a->calls,
            QStringList({QStringLiteral("modify(a-file, a-dir)"), QStringLiteral("modify(a-file, a-other)"), QStringLiteral("modify(a-file, a-dir)")}));
        a->calls.clear();

        // its stored folder is gone too (a scan moved it into a folder deleted since), the system has it in a live one: to the Space
        QVERIFY(!modify(QStringLiteral("a-deep"), QStringLiteral("a-dir"), ItemField::Contents, true));
        QVERIFY(!modify(QStringLiteral("a-deep"), QStringLiteral("a-dir"), ItemField::Contents | ItemField::Filename, true));
        QCOMPARE(a->calls, QStringList({QStringLiteral("modify(a-deep, a-dir)"), QStringLiteral("modify(a-deep, a-dir)")}));
        a->calls.clear();
        // ... but not where the system's folder is gone, unknown or in another Space
        QCOMPARE(modify(QStringLiteral("a-deep"), QStringLiteral("unknown"), ItemField::Contents, true).code, ErrorCode::NoSuchItem);
        QCOMPARE(modify(QStringLiteral("a-deep"), rootB, ItemField::Contents, true).code, ErrorCode::NoSuchItem);

        // nothing to save: NoSuchItem naming the item, as before
        for (const quint64 fields : {quint64(ItemField::Filename), quint64(ItemField::ContentModificationDate), quint64(ItemField::Contents)}) {
            const Error error = modify(QStringLiteral("a-file"), QStringLiteral("a-dir"), fields, false);
            QCOMPARE(error.code, ErrorCode::NoSuchItem);
            QCOMPARE(error.missingId, QStringLiteral("a-file"));
        }
        // no live folder to save it in: its own folder is gone and the system's too, a new one is gone, unknown, the root container
        // or another Space's
        QCOMPARE(modify(QStringLiteral("a-deep"), QStringLiteral("a-sub"), ItemField::Contents, true).code, ErrorCode::NoSuchItem);
        QCOMPARE(modify(QStringLiteral("a-file"), QStringLiteral("a-sub"), ItemField::Contents | ItemField::ParentItemIdentifier, true).code,
            ErrorCode::NoSuchItem);
        QCOMPARE(modify(QStringLiteral("a-file"), QStringLiteral("unknown"), ItemField::Contents | ItemField::ParentItemIdentifier, true).code,
            ErrorCode::NoSuchItem);
        QCOMPARE(modify(QStringLiteral("a-file"), rootContainerId(), ItemField::Contents | ItemField::ParentItemIdentifier, true).code,
            ErrorCode::NoSuchItem);
        QCOMPARE(modify(QStringLiteral("a-file"), rootB, ItemField::Contents | ItemField::ParentItemIdentifier, true).code, ErrorCode::NoSuchItem);
        // a folder has no contents; an unknown id stays unknown
        QCOMPARE(modify(QStringLiteral("a-sub"), QStringLiteral("a-dir"), ItemField::Contents, true).code, ErrorCode::NoSuchItem);
        QCOMPARE(modify(QStringLiteral("unknown"), QStringLiteral("a-dir"), ItemField::Contents, true).code, ErrorCode::NoSuchItem);
        QVERIFY(a->calls.isEmpty());
        QVERIFY(b->calls.isEmpty());

        // the Space not started: as for any routed request
        controller->detachSpace(QStringLiteral("space-a"));
        QCOMPARE(modify(QStringLiteral("a-file"), QStringLiteral("a-dir"), ItemField::Contents, true).code, ErrorCode::ServerUnreachable);
    }

    /** An edit of a tombstoned file, through DomainController, a real SpaceBackend (FakeAM) and the loopback host: where the edit
     * is saved, or that it is not, by where the file is stored (a live folder, a tombstoned one, none) and where the system has
     * it (a live folder, a tombstoned one, a folder of another Space), for a rename and for a move. The stored folder decides
     * a rename when it is live; else the folder of the request does, and when that is not live here either (gone, or another
     * Space's) the answer is NoSuchItem naming the item, with nothing sent to the server. A move goes where it says, or nowhere.
     */
    void testEditOfATombstonedFileRouteMatrix_data()
    {
        QTest::addColumn<QString>("stored");
        QTest::addColumn<QString>("request");
        QTest::addColumn<bool>("move");
        for (const char *stored : {"live", "tombstoned", "unknown"}) {
            for (const char *request : {"live", "tombstoned", "other-space"}) {
                for (const bool move : {false, true}) {
                    QTest::addRow("%s stored folder, %s folder of the request, %s", stored, request, move ? "move" : "rename")
                        << QString::fromLatin1(stored) << QString::fromLatin1(request) << move;
                }
            }
        }
    }

    void testEditOfATombstonedFileRouteMatrix()
    {
        QFETCH(QString, stored);
        QFETCH(QString, request);
        QFETCH(bool, move);
        auto dir = TestUtils::createTempDir();
        QVERIFY(dir.isValid());
        DomainController::setHostFactory([&](const QString &domainId, QObject *parent) -> FileProviderHost * {
            return new LoopbackFileProviderHost(domainId, dir.path(), parent);
        });
        // space-a is the real thing, space-b only has a live folder
        DomainController::setSpaceServiceFactory([](Account *account, const SpaceRow &row, ItemStore *store, FileProviderHost *host, QObject *parent) -> SpaceService * {
            if (row.spaceId == QLatin1String("space-a")) {
                return new SpaceBackend(account, row, store, host, parent);
            }
            return new FakeSpaceService(row, store, {}, parent);
        });
        FileInfo remote;
        remote.mkdir(QStringLiteral("live"));
        remote.mkdir(QStringLiteral("stored"));
        auto accountState = createDummyAccountWithFileSupport(remote);
        Account *account = accountState->account();
        auto *am = dynamic_cast<FakeAM *>(account->accessManager());
        QVERIFY(am);
        QStringList writes;
        am->setOverride([&writes](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            const QByteArray verb = request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray();
            if (verb == "MKCOL" || verb == "MOVE" || verb == "DELETE" || op == QNetworkAccessManager::PutOperation || op == QNetworkAccessManager::DeleteOperation) {
                writes.append(QString::fromUtf8(verb) + QLatin1Char(' ') + getFilePathFromUrl(request.url()));
            }
            return nullptr;
        });
        DomainController *controller = DomainController::forAccount(account);
        VfsSetupParams params(account, account->davUrl(), nullptr);
        params.spaceId = QStringLiteral("space-a");
        params.folderDisplayName = QStringLiteral("Personal");
        bool attached = false;
        controller->attachSpace(params, [&](const QString &error, const QString &) { attached = error.isEmpty(); });
        QVERIFY(attached);
        auto *backend = controller->findChild<SpaceBackend *>();
        QVERIFY(backend);
        QSignalSpy scans(backend, &SpaceService::scanFinished);
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        ItemStore *store = controller->store();

        // the Space's root and its folders, as the system listed them
        QTRY_VERIFY(store->space(QStringLiteral("space-a")) && !store->space(QStringLiteral("space-a"))->rootItemId.isEmpty());
        const QString rootA = store->space(QStringLiteral("space-a"))->rootItemId;
        bool listed = false;
        controller->enumerateItems(rootA, {}, [&](const Error &error, const QList<Item> &, const QByteArray &) { listed = !error; });
        QTRY_VERIFY(listed);
        QTRY_VERIFY(scans.size() >= 1);
        FileInfo &server = am->currentRemoteState();
        const QString liveFolder = QString::fromUtf8(server.find(QStringLiteral("live"))->fileId);
        const QString storedFolder = QString::fromUtf8(server.find(QStringLiteral("stored"))->fileId);
        QVERIFY(store->item(liveFolder));
        QVERIFY(store->item(storedFolder));
        // folders of the store that the server doesn't have, tombstoned; a live one of the other Space
        QVERIFY(store->upsert(storedItem(QStringLiteral("gone-stored"), QStringLiteral("space-a"), rootA, QStringLiteral("gone-stored"), true)) > 0);
        QVERIFY(store->tombstone(QStringLiteral("gone-stored")) > 0);
        QVERIFY(store->upsert(storedItem(QStringLiteral("gone-request"), QStringLiteral("space-a"), rootA, QStringLiteral("gone-request"), true)) > 0);
        QVERIFY(store->tombstone(QStringLiteral("gone-request")) > 0);
        QVERIFY(store->upsert(storedItem(QStringLiteral("b-folder"), QStringLiteral("space-b"), FakeSpaceService::rootId(QStringLiteral("space-b")), QStringLiteral("b-folder"), true)) > 0);

        // the file: a row of the store under its folder, tombstoned (a scan found it nowhere)
        const QString storedParent = stored == QLatin1String("live") ? storedFolder : stored == QLatin1String("tombstoned") ? QStringLiteral("gone-stored") : QStringLiteral("nowhere");
        const QString requestParent = request == QLatin1String("live") ? liveFolder : request == QLatin1String("tombstoned") ? QStringLiteral("gone-request") : QStringLiteral("b-folder");
        const QString storedName = QStringLiteral("edited.txt");
        QVERIFY(store->upsert(storedItem(QStringLiteral("edited-file"), QStringLiteral("space-a"), storedParent, storedName)) > 0);
        QVERIFY(store->tombstone(QStringLiteral("edited-file")) > 0);
        QVERIFY(!store->item(QStringLiteral("edited-file")));

        // the system's request: a rename names the folder it has the file in, a move the new one
        const QString newName = QStringLiteral("renamed.txt");
        Item item;
        item.id = QStringLiteral("edited-file");
        item.parentId = requestParent;
        item.name = move ? storedName : newName;
        const quint64 fields = ItemField::Contents | (move ? ItemField::ParentItemIdentifier : ItemField::Filename);
        const QByteArray bytes(23, 'E');
        QTemporaryFile source;
        QVERIFY(source.open());
        QCOMPARE(source.write(bytes), bytes.size());
        QVERIFY(source.flush());
        const int fd = ::open(QFile::encodeName(source.fileName()).constData(), O_RDONLY);
        QVERIFY(fd >= 0);
        writes.clear();
        int calls = 0;
        Error result;
        Item replied;
        controller->modifyItem(item, {}, fields, fd, 0, QStringLiteral("t-route"), [&](const Error &e, const Item &i, quint64, bool) {
            ++calls;
            result = e;
            replied = i;
        });
        QTRY_COMPARE(calls, 1);
        QVERIFY(!isOpen(fd));

        // by the rules above
        const bool routed = move ? request == QLatin1String("live") : (stored == QLatin1String("live") || request == QLatin1String("live"));
        if (!routed) {
            QCOMPARE(result.code, ErrorCode::NoSuchItem);
            QCOMPARE(result.missingId, QStringLiteral("edited-file"));
            // nothing reached the server, and nothing is on it
            QVERIFY2(writes.isEmpty(), qPrintable(writes.join(QLatin1Char(','))));
            QVERIFY(!server.find(QStringLiteral("live/") + storedName) && !server.find(QStringLiteral("live/") + newName));
            QVERIFY(!server.find(QStringLiteral("stored/") + storedName) && !server.find(QStringLiteral("stored/") + newName));
            return;
        }
        QVERIFY2(!result, qPrintable(result.message));
        // a rename of a file whose stored folder is live saves it there; every other edit in the folder of the request
        const QString folder = !move && stored == QLatin1String("live") ? QStringLiteral("stored") : QStringLiteral("live");
        const QString other = folder == QLatin1String("live") ? QStringLiteral("stored") : QStringLiteral("live");
        const QString name = move ? storedName : newName;
        const FileInfo *saved = server.find(folder + QLatin1Char('/') + name);
        QVERIFY2(saved, qPrintable(QStringLiteral("writes: ") + writes.join(QLatin1Char(','))));
        QCOMPARE(saved->contentSize, quint64(bytes.size()));
        QCOMPARE(saved->contentChar, 'E');
        QVERIFY(!server.find(other + QLatin1Char('/') + name));
        QVERIFY(!server.find(other + QLatin1Char('/') + storedName) && !server.find(folder + QLatin1Char('/') + (move ? newName : storedName)));
        QCOMPARE(replied.name, name);
        QCOMPARE(replied.parentId, folder == QLatin1String("live") ? liveFolder : storedFolder);
        QCOMPARE(replied.id, QString::fromUtf8(saved->fileId));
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

        // pushed before the attach: given to the new service, which starts when the host is back
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Offline);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        FakeSpaceService *a = service(QStringLiteral("space-a"));
        QCOMPARE(a->hostStates, QList<Vfs::HostState>({Vfs::HostState::Offline}));
        QVERIFY(a->calls.isEmpty());
        _host->calls.clear();

        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Online);
        QCOMPARE(a->hostStates.last(), Vfs::HostState::Online);
        QCOMPARE(a->calls, QStringList({QStringLiteral("start")}));
        // (the start announced the Space's new root row)
        _host->calls.removeAll(QStringLiteral("signalEnumerator(%1)").arg(workingSetId()));
        QCOMPARE(_host->calls,
            QStringList({QStringLiteral("reconnectDomain()"), QStringLiteral("signalErrorResolved(%1)").arg(static_cast<int>(ErrorCode::ServerUnreachable))}));

        // no transition: nothing more
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Online);
        QCOMPARE(_host->calls.size(), 2);
        // signed out: the domain is disconnected (testSignOutAndSignIn)
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::SignedOut);
        QCOMPARE(a->hostStates.last(), Vfs::HostState::SignedOut);
        QCOMPARE(_host->calls.size(), 3);
        QCOMPARE(_host->calls.last(), QStringLiteral("disconnectDomain(Signed out of localhost, temporary)"));
        // paused while signed out: no Space is signed out any more, the domain comes back (testSignOutPauseSignIn)
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Paused);
        QCOMPARE(_host->calls.mid(3),
            QStringList({QStringLiteral("reconnectDomain()"), QStringLiteral("signalErrorResolved(%1)").arg(static_cast<int>(ErrorCode::NotAuthenticated))}));
        // resumed: the server is heard from, its refused requests are retried
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Online);
        QCOMPARE(_host->calls.mid(5), QStringList({QStringLiteral("signalErrorResolved(%1)").arg(static_cast<int>(ErrorCode::ServerUnreachable))}));
        QCOMPARE(_host->count(QStringLiteral("reconnectDomain()")), 2);
        QCOMPARE(a->hostStates.size(), 6);
        // started once
        QCOMPARE(a->calls, QStringList({QStringLiteral("start")}));
    }

    /// Plan §4.8, sign-out row: every Space replies NotAuthenticated (its service gets the state first), the domain is
    /// disconnected once. Signing in passes Offline (connecting): the domain comes back when the last Space leaves SignedOut,
    /// ServerUnreachable is resolved and every Space scans when the last one is Online; each once.
    void testSignOutAndSignIn()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        FakeSpaceService *a = service(QStringLiteral("space-a"));
        FakeSpaceService *b = service(QStringLiteral("space-b"));
        QCOMPARE(a->scans, 1);
        QCOMPARE(b->scans, 1);
        _host->calls.clear();
        const QString signedOut = QStringLiteral("disconnectDomain(Signed out of localhost, temporary)");
        const QString resolvedAuth = QStringLiteral("signalErrorResolved(%1)").arg(static_cast<int>(ErrorCode::NotAuthenticated));
        const QString resolvedUnreachable = QStringLiteral("signalErrorResolved(%1)").arg(static_cast<int>(ErrorCode::ServerUnreachable));

        // the Space has the state when the domain goes
        std::optional<Vfs::HostState> stateAtDisconnect;
        _host->onDisconnectDomain = [&] { stateAtDisconnect = a->hostStates.isEmpty() ? std::nullopt : std::optional(a->hostStates.last()); };
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::SignedOut);
        // (the controller outlives the test: it shuts down with a later test's aboutToQuit)
        _host->onDisconnectDomain = {};
        QVERIFY(stateAtDisconnect && *stateAtDisconnect == Vfs::HostState::SignedOut);
        QCOMPARE(_host->calls, QStringList({signedOut}));
        // the account's other folder: its Space gets it, the domain is disconnected already
        controller->setHostState(QStringLiteral("space-b"), Vfs::HostState::SignedOut);
        QCOMPARE(b->hostStates, QList<Vfs::HostState>({Vfs::HostState::SignedOut}));
        QCOMPARE(_host->calls.size(), 1);

        // signing in, connecting: back once the last Space is no longer signed out
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Offline);
        QCOMPARE(_host->calls.size(), 1);
        controller->setHostState(QStringLiteral("space-b"), Vfs::HostState::Offline);
        QCOMPARE(_host->calls, QStringList({signedOut, QStringLiteral("reconnectDomain()"), resolvedAuth}));
        QCOMPARE(a->scans, 1);

        // connected: once the last Space is Online, no second reconnect
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Online);
        QCOMPARE(_host->calls.size(), 3);
        controller->setHostState(QStringLiteral("space-b"), Vfs::HostState::Online);
        QCOMPARE(_host->calls, QStringList({signedOut, QStringLiteral("reconnectDomain()"), resolvedAuth, resolvedUnreachable}));
        // a forced scan of every Space
        QCOMPARE(a->scans, 2);
        QCOMPARE(b->scans, 2);
        QCOMPARE(a->hostStates.last(), Vfs::HostState::Online);
        // started once each
        QCOMPARE(a->calls.count(QStringLiteral("start")), 1);
        QCOMPARE(b->calls.count(QStringLiteral("start")), 1);

        // offline and back, both Spaces: one reconnect, one resolution, no scan
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Offline);
        controller->setHostState(QStringLiteral("space-b"), Vfs::HostState::Offline);
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Online);
        controller->setHostState(QStringLiteral("space-b"), Vfs::HostState::Online);
        QCOMPARE(_host->calls.mid(4), QStringList({QStringLiteral("reconnectDomain()"), resolvedUnreachable}));
        QCOMPARE(a->scans, 2);

        // signed out again: disconnected again
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::SignedOut);
        QCOMPARE(_host->count(signedOut), 2);
    }

    /// Signing in while the server can't be reached: the "Signed out" disconnection ends at once; the server's return resolves
    /// ServerUnreachable without a second reconnect.
    void testSignInWhileTheServerIsUnreachable()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        FakeSpaceService *a = service(QStringLiteral("space-a"));
        const int scans = a->scans;
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::SignedOut);
        _host->calls.clear();

        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Offline);
        QCOMPARE(_host->calls,
            QStringList({QStringLiteral("reconnectDomain()"), QStringLiteral("signalErrorResolved(%1)").arg(static_cast<int>(ErrorCode::NotAuthenticated))}));
        QCOMPARE(a->scans, scans);
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Online);
        QCOMPARE(_host->calls.mid(2), QStringList({QStringLiteral("signalErrorResolved(%1)").arg(static_cast<int>(ErrorCode::ServerUnreachable))}));
        QCOMPARE(a->scans, scans + 1);
    }

    /// Sign-out, then pause, then sign-in: the domain doesn't stay "Signed out" while the folder is paused.
    void testSignOutPauseSignIn()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::SignedOut);
        QCOMPARE(_host->calls.last(), QStringLiteral("disconnectDomain(Signed out of localhost, temporary)"));
        _host->calls.clear();

        FakeSpaceService *a = service(QStringLiteral("space-a"));
        const int scans = a->scans;
        // paused (Folder's precedence): no Space is signed out any more; nothing is known of the server yet
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Paused);
        QCOMPARE(_host->calls,
            QStringList({QStringLiteral("reconnectDomain()"), QStringLiteral("signalErrorResolved(%1)").arg(static_cast<int>(ErrorCode::NotAuthenticated))}));
        QCOMPARE(a->scans, scans);
        // the sign-in happens while paused (nothing reaches this Space), then the folder resumes: resolved and scanned now
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Online);
        QCOMPARE(_host->calls.mid(2), QStringList({QStringLiteral("signalErrorResolved(%1)").arg(static_cast<int>(ErrorCode::ServerUnreachable))}));
        QCOMPARE(a->scans, scans + 1);
        QCOMPARE(_host->count(QStringLiteral("reconnectDomain()")), 1);
        QCOMPARE(_host->count(QStringLiteral("disconnectDomain(Signed out of localhost, temporary)")), 0);
    }

    /// Pausing says nothing about the server: Offline, Paused, Offline, Online resolves once, at Online (FolderMan pauses a
    /// folder before removing it, also while offline).
    void testPausingAnOfflineSpaceResolvesNothing()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        _host->calls.clear();

        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Offline);
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Paused);
        QVERIFY(_host->calls.isEmpty());
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Offline);
        QVERIFY(_host->calls.isEmpty());
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Online);
        QCOMPARE(_host->calls,
            QStringList({QStringLiteral("reconnectDomain()"), QStringLiteral("signalErrorResolved(%1)").arg(static_cast<int>(ErrorCode::ServerUnreachable))}));

        // and Offline, Paused, Online: resolved once, at Online
        _host->calls.clear();
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Offline);
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Paused);
        QVERIFY(_host->calls.isEmpty());
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Online);
        QCOMPARE(_host->calls,
            QStringList({QStringLiteral("reconnectDomain()"), QStringLiteral("signalErrorResolved(%1)").arg(static_cast<int>(ErrorCode::ServerUnreachable))}));
    }

    /// Resolutions held back while switched off are dropped at the switch when their cause came back meanwhile.
    void testHeldResolutionsWhoseCauseReturned()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        const QString reconnect = QStringLiteral("reconnectDomain()");
        const QString resolvedUnreachable = QStringLiteral("signalErrorResolved(%1)").arg(static_cast<int>(ErrorCode::ServerUnreachable));
        const QString workingSet = QStringLiteral("signalEnumerator(%1)").arg(workingSetId());

        // back online while switched off, then offline again: not resolved at the switch, but when the server returns
        _host->switchByUser(false);
        _host->calls.clear();
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Offline);
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Online);
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Offline);
        _host->switchByUser(true);
        QCOMPARE(_host->calls, QStringList({reconnect, workingSet}));
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Online);
        QCOMPARE(_host->calls.mid(2), QStringList({reconnect, resolvedUnreachable}));

        // signed in while switched off, then signed out again: neither resolution, and no reconnect
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::SignedOut);
        _host->switchByUser(false);
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Online);
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::SignedOut);
        _host->calls.clear();
        _host->switchByUser(true);
        QCOMPARE(_host->calls, QStringList({workingSet}));
        // the sign-in afterwards resolves both
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Online);
        QCOMPARE(_host->calls.mid(1),
            QStringList({reconnect, QStringLiteral("signalErrorResolved(%1)").arg(static_cast<int>(ErrorCode::NotAuthenticated)), resolvedUnreachable}));
    }

    /// While switched off in System Settings the host hears no reconnection or resolution; switching on does them, and doesn't
    /// reconnect a domain disconnected for a sign-out.
    void testHostStateWhileSwitchedOff()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        const QString reconnect = QStringLiteral("reconnectDomain()");
        const QString resolvedAuth = QStringLiteral("signalErrorResolved(%1)").arg(static_cast<int>(ErrorCode::NotAuthenticated));
        const QString resolvedUnreachable = QStringLiteral("signalErrorResolved(%1)").arg(static_cast<int>(ErrorCode::ServerUnreachable));
        const QString workingSet = QStringLiteral("signalEnumerator(%1)").arg(workingSetId());

        // offline and back while switched off
        _host->switchByUser(false);
        _host->calls.clear();
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Offline);
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Online);
        QVERIFY(_host->calls.isEmpty());
        _host->switchByUser(true);
        QCOMPARE(_host->calls, QStringList({reconnect, resolvedUnreachable, workingSet}));

        // switched on while signed out: not reconnected
        _host->calls.clear();
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::SignedOut);
        _host->switchByUser(false);
        _host->switchByUser(true);
        QCOMPARE(_host->calls, QStringList({QStringLiteral("disconnectDomain(Signed out of localhost, temporary)"), workingSet}));

        // signed in while switched off: all of it waits for the switch
        _host->calls.clear();
        _host->switchByUser(false);
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Online);
        QVERIFY(_host->calls.isEmpty());
        _host->switchByUser(true);
        QCOMPARE(_host->calls, QStringList({reconnect, resolvedAuth, resolvedUnreachable, workingSet}));
    }

    /// Signed out at launch: the domain is set up, then disconnected; the Space starts after the sign-in.
    void testSignedOutBeforeTheDomainIsSetUp()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::SignedOut);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        FakeSpaceService *a = service(QStringLiteral("space-a"));
        QCOMPARE(a->hostStates, QList<Vfs::HostState>({Vfs::HostState::SignedOut}));
        QVERIFY(a->calls.isEmpty());
        // not reconnected at the setup: it stays disconnected, for the sign-out now
        QCOMPARE(_host->calls,
            QStringList({QStringLiteral("addDomain(%1)").arg(domainDisplayName(account)), QStringLiteral("domainRootPath()"),
                QStringLiteral("connectBackend()"), QStringLiteral("disconnectDomain(Signed out of localhost, temporary)")}));
        // requests into the Space that isn't started: the user must sign in
        const StoredItem file = storedItem(QStringLiteral("a-file"), QStringLiteral("space-a"), QStringLiteral("a-root"), QStringLiteral("f"));
        QVERIFY(controller->store()->upsert(file) > 0);
        QCOMPARE(itemError(controller, QStringLiteral("a-file")).code, ErrorCode::NotAuthenticated);
        _host->calls.clear();

        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Online);
        _host->calls.removeAll(QStringLiteral("signalEnumerator(%1)").arg(workingSetId()));
        QCOMPARE(_host->calls,
            QStringList({QStringLiteral("reconnectDomain()"), QStringLiteral("signalErrorResolved(%1)").arg(static_cast<int>(ErrorCode::NotAuthenticated)),
                QStringLiteral("signalErrorResolved(%1)").arg(static_cast<int>(ErrorCode::ServerUnreachable))}));
        QCOMPARE(a->calls.mid(0, 1), QStringList({QStringLiteral("start")}));
        QVERIFY(a->scans >= 1);
        QVERIFY(!itemError(controller, QStringLiteral("a-file")));
    }

    /// Plan §4.8, pause row: per Space; the domain stays connected and the other Space is untouched.
    void testPausedSpaceKeepsTheDomainConnected()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        FakeSpaceService *a = service(QStringLiteral("space-a"));
        FakeSpaceService *b = service(QStringLiteral("space-b"));
        _host->calls.clear();

        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Paused);
        QCOMPARE(a->hostStates, QList<Vfs::HostState>({Vfs::HostState::Paused}));
        QVERIFY(b->hostStates.isEmpty());
        QVERIFY(_host->calls.isEmpty());
        QCOMPARE(_host->backend, controller);
        // the other Space still serves
        QVERIFY(controller->store()->upsert(storedItem(QStringLiteral("b-file"), QStringLiteral("space-b"), FakeSpaceService::rootId(QStringLiteral("space-b")),
                    QStringLiteral("f")))
            > 0);
        QVERIFY(!itemError(controller, QStringLiteral("b-file")));

        // resumed: the work that failed meanwhile is retried; the domain stayed connected
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Online);
        QCOMPARE(_host->calls, QStringList({QStringLiteral("signalErrorResolved(%1)").arg(static_cast<int>(ErrorCode::ServerUnreachable))}));
        QVERIFY(!_host->calls.join(QLatin1Char(' ')).contains(QStringLiteral("disconnectDomain")));
    }

    /// The domain is switched off in System Settings when it is added: every Space reports DisabledByUser, also one attached later;
    /// what the Spaces report meanwhile is held back. Switched on: reconnect, working set, scans, the held states.
    void testUserDisabledThenEnabled()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        _hostConfig.userEnabled = false;
        QSignalSpy states(controller, &DomainController::spaceStateChanged);
        const auto stateOf = [&](int i) { return states.at(i).at(1).value<Vfs::BackendState>(); };

        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        // asked once, after addDomain
        QCOMPARE(_host->userEnabledQueries, 1);
        QVERIFY(controller->isUserDisabled());
        QCOMPARE(states.size(), 1);
        QCOMPARE(states.first().at(0).toString(), QStringLiteral("space-a"));
        QCOMPARE(stateOf(0), Vfs::BackendState::DisabledByUser);
        QVERIFY(states.first().at(2).toString().contains(QStringLiteral("System Settings")));
        // the attach succeeded all the same and the Space started (nothing syncs, but the store is filled)
        FakeSpaceService *a = service(QStringLiteral("space-a"));
        QCOMPARE(a->calls, QStringList({QStringLiteral("start")}));

        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        FakeSpaceService *b = service(QStringLiteral("space-b"));
        QCOMPARE(_host->userEnabledQueries, 1);
        QCOMPARE(states.size(), 2);
        QCOMPARE(states.last().at(0).toString(), QStringLiteral("space-b"));
        QCOMPARE(stateOf(1), Vfs::BackendState::DisabledByUser);

        // held back while switched off
        Q_EMIT a->stateChanged(Vfs::BackendState::Busy, QStringLiteral("scanning"));
        Q_EMIT a->stateChanged(Vfs::BackendState::Offline, QStringLiteral("no route"));
        QCOMPARE(states.size(), 2);
        const int scansA = a->scans;
        const int scansB = b->scans;
        _host->calls.clear();

        // switched on
        _host->switchByUser(true);
        QVERIFY(!controller->isUserDisabled());
        QCOMPARE(_host->calls, QStringList({QStringLiteral("reconnectDomain()"), QStringLiteral("signalEnumerator(%1)").arg(workingSetId())}));
        QCOMPARE(a->scans, scansA + 1);
        QCOMPARE(b->scans, scansB + 1);
        // each Space's last state: a's held one, b's none (Idle)
        QCOMPARE(states.size(), 4);
        QCOMPARE(states.at(2).at(0).toString(), QStringLiteral("space-a"));
        QCOMPARE(stateOf(2), Vfs::BackendState::Offline);
        QCOMPARE(states.at(2).at(2).toString(), QStringLiteral("no route"));
        QCOMPARE(states.at(3).at(0).toString(), QStringLiteral("space-b"));
        QCOMPARE(stateOf(3), Vfs::BackendState::Idle);
        // the same reading again changes nothing
        _host->switchByUser(true);
        QCOMPARE(states.size(), 4);
        QCOMPARE(_host->count(QStringLiteral("reconnectDomain()")), 1);

        // passed through again
        Q_EMIT a->stateChanged(Vfs::BackendState::Idle, {});
        QCOMPARE(states.size(), 5);
        QCOMPARE(stateOf(4), Vfs::BackendState::Idle);

        // switched off while running: every Space, and no host call
        _host->calls.clear();
        _host->switchByUser(false);
        QCOMPARE(states.size(), 7);
        QCOMPARE(stateOf(5), Vfs::BackendState::DisabledByUser);
        QCOMPARE(stateOf(6), Vfs::BackendState::DisabledByUser);
        QVERIFY(_host->calls.isEmpty());
        // a detached Space is not reported when switched on again
        controller->detachSpace(QStringLiteral("space-b"));
        _host->switchByUser(true);
        QCOMPARE(states.size(), 8);
        QCOMPARE(states.last().at(0).toString(), QStringLiteral("space-a"));
        QCOMPARE(stateOf(7), Vfs::BackendState::Idle);
    }

    /// domainUserEnabled() is asked after every successful addDomain(), never after a failed one; an error leaves the state alone.
    void testUserEnabledIsAskedAfterEveryAddDomain()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        _hostConfig.deferred = true;
        _hostConfig.addDomainError = QStringLiteral("no domains today");
        auto failed = attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"));
        _host->releaseAll();
        QVERIFY(!failed->ok());
        QCOMPARE(_host->userEnabledQueries, 0);

        // added: asked once the domain's root is known, and the Space attaches only after the answer (an error: set up all the same)
        _host->config.addDomainError.clear();
        _host->config.userEnabledError = QStringLiteral("not registered");
        QSignalSpy states(controller, &DomainController::spaceStateChanged);
        auto result = attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"));
        QVERIFY(_host->releaseOne());
        QCOMPARE(_host->userEnabledQueries, 0);
        QVERIFY(_host->releaseOne());
        QCOMPARE(_host->userEnabledQueries, 1);
        QVERIFY(!result->done());
        QVERIFY(!_host->calls.contains(QStringLiteral("connectBackend()")));
        _host->releaseAll();
        QVERIFY(result->ok());
        QVERIFY(!controller->isUserDisabled());
        QVERIFY(states.isEmpty());

        // the domain goes with its last Space and comes back: asked again, and switched off this time
        _host->config.deferred = false;
        controller->removeSpace(QStringLiteral("space-a"), {});
        processDeferredDeletes();
        QVERIFY(!controller);
        controller = DomainController::forAccount(account);
        _hostConfig = {};
        _hostConfig.userEnabled = false;
        QSignalSpy laterStates(controller, &DomainController::spaceStateChanged);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QCOMPARE(_host->userEnabledQueries, 1);
        QVERIFY(controller->isUserDisabled());
        QCOMPARE(laterStates.size(), 1);
        QCOMPARE(laterStates.first().at(1).value<Vfs::BackendState>(), Vfs::BackendState::DisabledByUser);
    }

    /// A Space whose start() failed is started again when SpacesManager is ready and when it announces the Space.
    void testSpacesReadyAndSpaceAddedRetryTheStart()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        const Error offline{ErrorCode::ServerUnreachable, QStringLiteral("offline"), {}};
        _serviceConfigs[QStringLiteral("space-a")].startError = offline;
        _serviceConfigs[QStringLiteral("space-b")].startError = offline;
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        FakeSpaceService *a = service(QStringLiteral("space-a"));
        FakeSpaceService *b = service(QStringLiteral("space-b"));
        QCOMPARE(a->calls.count(QStringLiteral("start")), 1);
        QCOMPARE(b->calls.count(QStringLiteral("start")), 1);
        a->config.startError = {};

        // the first answer of the server, naming neither Space: ready
        QVERIFY(serveDrives(account, {{QStringLiteral("space-x"), QStringLiteral("\"1\"")}}));
        QSignalSpy ready(account->spacesManager(), &GraphApi::SpacesManager::ready);
        Q_EMIT account->credentialsFetched();
        QTRY_COMPARE(ready.size(), 1);
        QCOMPARE(a->calls.count(QStringLiteral("start")), 2);
        QCOMPARE(a->scans, 1);
        QCOMPARE(b->calls.count(QStringLiteral("start")), 2);

        // b appears on the server: only b is tried again
        b->config.startError = {};
        QVERIFY(serveDrives(account, {{QStringLiteral("space-x"), QStringLiteral("\"1\"")}, {QStringLiteral("space-b"), QStringLiteral("\"1\"")}}));
        QSignalSpy added(account->spacesManager(), &GraphApi::SpacesManager::spaceAdded);
        Q_EMIT account->credentialsFetched();
        QTRY_COMPARE(added.size(), 1);
        QCOMPARE(b->calls.count(QStringLiteral("start")), 3);
        QCOMPARE(b->scans, 1);
        QCOMPARE(a->calls.count(QStringLiteral("start")), 2);
        QCOMPARE(ready.size(), 1);
    }

    /// Plan §4.8 rows (sign-out, sign-in, pause, quit, relaunch) and the System Settings switch, on the loopback host's call log.
    void testLifecycleOnTheLoopbackHost()
    {
        auto dir = TestUtils::createTempDir();
        QVERIFY(dir.isValid());
        QPointer<LoopbackFileProviderHost> loopback;
        DomainController::setHostFactory([&](const QString &domainId, QObject *parent) -> FileProviderHost * {
            loopback = new LoopbackFileProviderHost(domainId, dir.path(), parent);
            return loopback.data();
        });
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QSignalSpy states(controller, &DomainController::spaceStateChanged);
        const QString spaceA = QStringLiteral("space-a");
        const QString spaceB = QStringLiteral("space-b");
        QVERIFY(attach(controller, account, spaceA, QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, spaceB, QStringLiteral("B"))->ok());
        const QString signedOut = QStringLiteral("disconnectDomain(Signed out of localhost, temporary)");
        const QString resolvedAuth = QStringLiteral("signalErrorResolved(NotAuthenticated)");
        const QString resolvedUnreachable = QStringLiteral("signalErrorResolved(ServerUnreachable)");
        const QStringList setup = {QStringLiteral("addDomain(%1)").arg(domainDisplayName(account)), QStringLiteral("domainRootPath()"),
            QStringLiteral("domainUserEnabled()"), QStringLiteral("reconnectDomain()"), QStringLiteral("connectBackend()")};
        QCOMPARE(loopback->calls().mid(0, 5), setup);
        loopback->clearCalls();

        // sign-out: both folders push it, the domain is disconnected once
        controller->setHostState(spaceA, Vfs::HostState::SignedOut);
        controller->setHostState(spaceB, Vfs::HostState::SignedOut);
        QCOMPARE(loopback->calls(), QStringList({signedOut}));
        // sign-in, through Offline (connecting): once for the domain
        controller->setHostState(spaceA, Vfs::HostState::Offline);
        controller->setHostState(spaceB, Vfs::HostState::Offline);
        controller->setHostState(spaceA, Vfs::HostState::Online);
        controller->setHostState(spaceB, Vfs::HostState::Online);
        QCOMPARE(loopback->calls(), QStringList({signedOut, QStringLiteral("reconnectDomain()"), resolvedAuth, resolvedUnreachable}));
        loopback->clearCalls();

        // a paused Space: nothing reaches the system until it resumes
        controller->setHostState(spaceA, Vfs::HostState::Paused);
        QVERIFY(loopback->calls().isEmpty());
        controller->setHostState(spaceA, Vfs::HostState::Online);
        QCOMPARE(loopback->calls(), QStringList({resolvedUnreachable}));
        loopback->clearCalls();

        // switched off and on in System Settings
        QVERIFY(states.isEmpty());
        loopback->setUserEnabled(false);
        QVERIFY(loopback->calls().isEmpty());
        QCOMPARE(states.size(), 2);
        QCOMPARE(states.at(0).at(1).value<Vfs::BackendState>(), Vfs::BackendState::DisabledByUser);
        QCOMPARE(states.at(1).at(1).value<Vfs::BackendState>(), Vfs::BackendState::DisabledByUser);
        loopback->setUserEnabled(true);
        QCOMPARE(loopback->calls(), QStringList({QStringLiteral("reconnectDomain()"), QStringLiteral("signalEnumerator(%1)").arg(workingSetId())}));
        QCOMPARE(states.size(), 4);
        QCOMPARE(states.at(3).at(1).value<Vfs::BackendState>(), Vfs::BackendState::Idle);
        loopback->clearCalls();

        // quit: one disconnect, the merged sequence
        QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit"));
        QCOMPARE(loopback->calls(),
            QStringList({QStringLiteral("disconnectDomain(%1 is not running, temporary)").arg(Theme::instance()->appNameGUI()),
                QStringLiteral("connectBackend(nullptr)")}));
        processDeferredDeletes();
        QVERIFY(!controller);

        // relaunch while signed out: set up and served, not reconnected, disconnected for the sign-out
        controller = DomainController::forAccount(account);
        controller->setHostState(spaceA, Vfs::HostState::SignedOut);
        QVERIFY(attach(controller, account, spaceA, QStringLiteral("A"))->ok());
        QStringList signedOutSetup = setup;
        signedOutSetup.removeAll(QStringLiteral("reconnectDomain()"));
        QCOMPARE(loopback->calls(), signedOutSetup << signedOut);
        QVERIFY(service(spaceA)->calls.isEmpty());
        DomainController::setHostFactory({});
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

    void testSpaceBackendByDefault()
    {
        DomainController::setSpaceServiceFactory({});
        FileInfo remote;
        remote.mkdir(QStringLiteral("docs"));
        remote.insert(QStringLiteral("readme.txt"), quint64(12));
        auto accountState = createDummyAccountWithFileSupport(remote);
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);

        VfsSetupParams params(account, account->davUrl(), nullptr);
        params.spaceId = QStringLiteral("space-a");
        params.folderDisplayName = QStringLiteral("Personal");
        auto result = std::make_shared<AttachResult>();
        controller->attachSpace(params, [result](const QString &error, const QString &root) {
            ++result->calls;
            result->error = error;
            result->root = root;
        });
        // attached before the server answered
        QVERIFY(result->ok());
        QCOMPARE(result->root, rootPath + QStringLiteral("/Personal/"));
        QVERIFY(_servicesCreated.isEmpty());
        QVERIFY(controller->findChild<SpaceBackend *>());

        // its start() stores the Space's root, then its listing serves the folder
        Error error;
        QByteArray next;
        QTRY_COMPARE(listContainer(controller, rootContainerId(), {}, &error, &next).size(), 1);
        const Item root = listContainer(controller, rootContainerId(), {}, &error, &next).first();
        QCOMPARE(root.name, QStringLiteral("Personal"));
        QCOMPARE(root.parentId, rootContainerId());
        QCOMPARE(controller->store()->space(QStringLiteral("space-a"))->rootItemId, root.id);
        bool listed = false;
        controller->enumerateItems(root.id, {}, [&](const Error &e, const QList<Item> &items, const QByteArray &) {
            listed = true;
            error = e;
            QStringList names;
            for (const auto &item : items) {
                names.append(item.name);
            }
            names.sort();
            QCOMPARE(names, QStringList({QStringLiteral("docs"), QStringLiteral("readme.txt")}));
        });
        QTRY_VERIFY(listed);
        QVERIFY(!error);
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
        QVERIFY(result->ok());
        QPointer<FakeSpaceService> space = service(QStringLiteral("space-a"));
        controller->removeSpace(QStringLiteral("space-a"), {});
        QCOMPARE(space->calls, QStringList({QStringLiteral("start"), QStringLiteral("stop")}));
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

        // a launch where neither Space attaches: removing them still removes their rows, with the domain (W5-A: the system still
        // has the domain of the last launch, and the Space's items in it); the second removal needs no other
        controller = DomainController::forAccount(account);
        controller->removeSpace(QStringLiteral("space-a"), {});
        QCOMPARE(controller->store()->spaces().size(), 1);
        QCOMPARE(controller->store()->spaces().first().spaceId, QStringLiteral("space-b"));
        QVERIFY(QFileInfo::exists(itemsDbPath(account)));
        QCOMPARE(_hostsCreated, hostsBefore + 1);
        QCOMPARE(_host->calls, QStringList({QStringLiteral("removeDomain(PreserveDirtyUserData)"), QStringLiteral("connectBackend(nullptr)")}));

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

        // and so when a new connection's hello is accepted: the extension sends its set again, from the start
        const QString domainId = account->uuid().toString(QUuid::WithoutBraces);
        controller->materializedItemsChanged({QStringLiteral("f1")}, false, [] { });
        _host->connectBackend(controller);
        bool accepted = false;
        controller->hello(DomainController::protocolVersion, domainId, [&](const Error &, bool ok, const QString &) { accepted = ok; });
        QVERIFY(accepted);
        controller->materializedItemsChanged({}, true, [] { });
        QVERIFY(store->materializedDescendants(rootA).isEmpty());

        // a refused hello starts nothing afresh (the extension sends no set then)
        controller->materializedItemsChanged({QStringLiteral("f1")}, false, [] { });
        controller->hello(DomainController::protocolVersion + 1, domainId, [&](const Error &, bool ok, const QString &) { accepted = ok; });
        QVERIFY(!accepted);
        controller->materializedItemsChanged({QStringLiteral("f2")}, true, [] { });
        auto ids = store->materializedDescendants(rootA);
        ids.sort();
        QCOMPARE(ids, QStringList({QStringLiteral("f1"), QStringLiteral("f2")}));
    }

    /** The host reports the connection (backendConnected(), from the ping's reply posted to the main thread) after the
     * extension's hello and first batch were served: the batch is kept.
     */
    void testMaterializedSetSurvivesALateConnectedSignal()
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
        const QString domainId = account->uuid().toString(QUuid::WithoutBraces);
        const auto materialized = [&] {
            auto ids = store->materializedDescendants(rootA);
            ids.sort();
            return ids;
        };

        // a partial set of an earlier connection is not merged into the new one
        controller->materializedItemsChanged({QStringLiteral("f3")}, false, [] { });
        bool accepted = false;
        controller->hello(DomainController::protocolVersion, domainId, [&](const Error &, bool ok, const QString &) { accepted = ok; });
        QVERIFY(accepted);
        controller->materializedItemsChanged({QStringLiteral("f1")}, false, [] { });
        // the ping's reply arrives now
        Q_EMIT _host->backendConnected();
        controller->materializedItemsChanged({QStringLiteral("f2")}, true, [] { });
        QCOMPARE(materialized(), QStringList({QStringLiteral("f1"), QStringLiteral("f2")}));
    }

    /** The batches of one connection's set are one set, however the host's connected signal falls between them, and a lost
     * connection (not only a new hello) drops what an earlier one left.
     */
    void testMaterializedSetAcrossBatchesWithLateConnectedSignals()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        ItemStore *store = controller->store();
        const QString rootA = FakeSpaceService::rootId(QStringLiteral("space-a"));
        for (const auto &id : {QStringLiteral("f1"), QStringLiteral("f2"), QStringLiteral("f3"), QStringLiteral("f4")}) {
            QVERIFY(store->upsert(storedItem(id, QStringLiteral("space-a"), rootA, id)) > 0);
        }
        const QString domainId = account->uuid().toString(QUuid::WithoutBraces);
        const auto materialized = [&] {
            auto ids = store->materializedDescendants(rootA);
            ids.sort();
            return ids;
        };
        const auto hello = [&] {
            bool accepted = false;
            controller->hello(DomainController::protocolVersion, domainId, [&](const Error &, bool ok, const QString &) { accepted = ok; });
            return accepted;
        };

        QVERIFY(hello());
        controller->materializedItemsChanged({QStringLiteral("f1")}, false, [] { });
        Q_EMIT _host->backendConnected();
        controller->materializedItemsChanged({QStringLiteral("f2")}, false, [] { });
        Q_EMIT _host->backendConnected();
        controller->materializedItemsChanged({QStringLiteral("f3")}, true, [] { });
        QCOMPARE(materialized(), QStringList({QStringLiteral("f1"), QStringLiteral("f2"), QStringLiteral("f3")}));

        // the connection is lost with a set half sent: the next connection's set stands alone, hello or not
        controller->materializedItemsChanged({QStringLiteral("f1")}, false, [] { });
        Q_EMIT _host->backendDisconnected();
        controller->materializedItemsChanged({QStringLiteral("f4")}, true, [] { });
        QCOMPARE(materialized(), QStringList({QStringLiteral("f4")}));
    }

    // Randomised sequences

    void testLifecycleSequences_data()
    {
        QTest::addColumn<quint32>("seed");
        QTest::addColumn<bool>("detaches");
        for (quint32 seed = 1; seed <= 60; ++seed) {
            QTest::newRow(qPrintable(QStringLiteral("seed %1").arg(seed))) << seed << true;
        }
        // without detaches, an attach only fails by a removal: the domain must go with the last Space, exactly
        for (quint32 seed = 101; seed <= 160; ++seed) {
            QTest::newRow(qPrintable(QStringLiteral("seed %1, no detach").arg(seed))) << seed << false;
        }
    }

    /** Attach, detach, removeSpace of three Spaces and the release of the host's deferred completions in random order.
     *
     * Once everything is released: every completion fired exactly once, one removeDomain at a time and never
     * next to an addDomain, a retired controller's host is not called again, and the domain exists with
     * items.db iff a Space row (or attached Space) remains.
     */
    void testLifecycleSequences()
    {
        QFETCH(quint32, seed);
        QFETCH(bool, detaches);
        runSequence(seed, false, detaches);
    }

    /// The same, with the application quitting at a random point.
    void testLifecycleSequencesWithQuit()
    {
        for (quint32 seed = 1000; seed < 1030; ++seed) {
            runSequence(seed, true, true);
            if (QTest::currentTestFailed()) {
                qWarning() << "failed with seed" << seed;
                return;
            }
            cleanup();
            init();
        }
    }

    /// A Space detached while it was the only one signed out, another staying attached: the sign-out disconnection ends with the
    /// detach (reconnect, NotAuthenticated); the next Space going Online resolves ServerUnreachable without a second reconnect.
    void testDetachingTheSignedOutSpace()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        _host->calls.clear();
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::SignedOut);
        controller->setHostState(QStringLiteral("space-b"), Vfs::HostState::Paused);
        QCOMPARE(_host->calls, QStringList({QStringLiteral("disconnectDomain(Signed out of localhost, temporary)")}));

        // the signed-out folder goes (Vfs::stop()); the account signs in; the other folder is resumed
        controller->detachSpace(QStringLiteral("space-a"));
        QCOMPARE(_host->calls.mid(1),
            QStringList({QStringLiteral("reconnectDomain()"), QStringLiteral("signalErrorResolved(%1)").arg(static_cast<int>(ErrorCode::NotAuthenticated))}));
        controller->setHostState(QStringLiteral("space-b"), Vfs::HostState::Online);
        QCOMPARE(_host->calls.mid(3), QStringList({QStringLiteral("signalErrorResolved(%1)").arg(static_cast<int>(ErrorCode::ServerUnreachable))}));
    }

    /** The sign-out disconnection ends however the domain was reconnected (here by detaching the signed-out Space): the next
     * sign-out disconnects the domain again.
     */
    void testSignOutAfterTheDetachedSignedOutSpace()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::SignedOut);
        controller->setHostState(QStringLiteral("space-b"), Vfs::HostState::Paused);
        controller->detachSpace(QStringLiteral("space-a"));
        controller->setHostState(QStringLiteral("space-b"), Vfs::HostState::Online);
        QCOMPARE(_host->calls.last(), QStringLiteral("signalErrorResolved(%1)").arg(static_cast<int>(ErrorCode::ServerUnreachable)));
        QCOMPARE(_host->count(QStringLiteral("reconnectDomain()")), 2); // the setup's and the detach's

        _host->calls.clear();
        controller->setHostState(QStringLiteral("space-b"), Vfs::HostState::SignedOut);
        QCOMPARE(_host->calls, QStringList({QStringLiteral("disconnectDomain(Signed out of localhost, temporary)")}));
    }

    /** The only signed-out Space is detached (no Space left: nothing changes yet) and attached again (a folder's vfs restarting)
     * with the state it had before the sign-out: the sign-out is over and the domain is reconnected.
     */
    void testSignedOutSpaceDetachedAndAttachedAgain()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::SignedOut);
        QCOMPARE(_host->calls.last(), QStringLiteral("disconnectDomain(Signed out of localhost, temporary)"));
        controller->detachSpace(QStringLiteral("space-a"));
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        controller->setHostState(QStringLiteral("space-a"), Vfs::HostState::Online);

        QStringList connection;
        for (const auto &call : std::as_const(_host->calls)) {
            if (call == QStringLiteral("reconnectDomain()") || call.startsWith(QLatin1String("disconnectDomain("))) {
                connection.append(call);
            }
        }
        QCOMPARE(connection.last(), QStringLiteral("reconnectDomain()"));
    }

    /// Random sequences of host states, the user's switch, attaches, detaches, domain removals and a quit over three Spaces, checked
    /// against a model of plan §4.8 after every step. OCFP_MODEL_SEEDS (default 200) seeds from OCFP_MODEL_SEED_BASE (default 1).
    void testHostStateModelSequences()
    {
        bool okSeeds = false;
        bool okBase = false;
        const int seeds = std::max(1, qEnvironmentVariable("OCFP_MODEL_SEEDS", QStringLiteral("200")).toInt(&okSeeds));
        const quint32 base = qEnvironmentVariable("OCFP_MODEL_SEED_BASE", QStringLiteral("1")).toUInt(&okBase);
        QVERIFY(okSeeds && okBase);
        for (quint32 seed = base; seed < base + static_cast<quint32>(seeds); ++seed) {
            runModelSequence(seed);
            if (QTest::currentTestFailed()) {
                qWarning() << "failed with seed" << seed << "(OCFP_MODEL_SEEDS=1 OCFP_MODEL_SEED_BASE=" << seed << ")";
                return;
            }
            cleanup();
            init();
        }
    }

    /** A start() that the service ends because the Space's host state left Online (a pause, a sign-out, the account going
     * offline, the folder's removal) is no failure of the Space: nothing is reported, no retry is armed for it, and the start
     * runs again when the host state is Online again. A genuine failure while Online is reported and retried, as before.
     * Random sequences over two Spaces whose start() waits, against a model of that rule.
     * OCFP_MODEL_SEEDS (default 30) seeds from OCFP_MODEL_SEED_BASE (default 1).
     */
    void testInterruptedStartModelSequences()
    {
        const int seeds = std::max(1, qEnvironmentVariable("OCFP_MODEL_SEEDS", QStringLiteral("30")).toInt());
        const quint32 base = qEnvironmentVariable("OCFP_MODEL_SEED_BASE", QStringLiteral("1")).toUInt();
        for (quint32 seed = base; seed < base + static_cast<quint32>(seeds); ++seed) {
            runInterruptedStartSequence(seed);
            if (QTest::currentTestFailed()) {
                qWarning() << "failed with seed" << seed << "(OCFP_MODEL_SEEDS=1 OCFP_MODEL_SEED_BASE=" << seed << ")";
                return;
            }
            cleanup();
            init();
        }
    }

    void testWorkingSetPageBoundaries()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        ItemStore *store = controller->store();
        const QString rootA = FakeSpaceService::rootId(QStringLiteral("space-a"));
        const auto fill = [&](int from, int to) {
            ItemStore::Transaction transaction(*store);
            for (int i = from; i < to; ++i) {
                const QString id = QStringLiteral("item-%1").arg(i, 4, 10, QLatin1Char('0'));
                QVERIFY(store->upsert(storedItem(id, QStringLiteral("space-a"), rootA, id)) > 0);
            }
            QVERIFY(transaction.commit());
        };
        Error error;
        QByteArray next;

        // exactly one full page (the Space root and the items): no next page
        fill(0, DomainController::pageSize - 1);
        QCOMPARE(store->workingSet({}, -1).size(), DomainController::pageSize);
        auto page = listContainer(controller, workingSetId(), {}, &error, &next);
        QVERIFY(!error);
        QCOMPARE(page.size(), DomainController::pageSize);
        QVERIFY(next.isEmpty());

        // one more: a second page of one
        fill(DomainController::pageSize - 1, DomainController::pageSize);
        page = listContainer(controller, workingSetId(), {}, &error, &next);
        QCOMPARE(page.size(), DomainController::pageSize);
        QVERIFY(!next.isEmpty());
        page = listContainer(controller, workingSetId(), next, &error, &next);
        QVERIFY(!error);
        QCOMPARE(page.size(), 1);
        QVERIFY(next.isEmpty());

        // three pages: a change after the first page keeps the token's startSeq, and only the last page signals
        fill(DomainController::pageSize, 2 * DomainController::pageSize);
        const int signalsBefore = _host->workingSetSignals();
        const qint64 seqAtStart = store->currentSeq();
        auto first = listContainer(controller, workingSetId(), {}, &error, &next);
        QCOMPARE(first.size(), DomainController::pageSize);
        QByteArray storeUuid;
        qint64 startSeq = -1;
        QString lastId;
        QVERIFY(decodePageToken(next, &storeUuid, &startSeq, &lastId));
        QCOMPARE(startSeq, seqAtStart);

        QVERIFY(store->upsert(storedItem(QStringLiteral("zz-late"), QStringLiteral("space-a"), rootA, QStringLiteral("late"))) > 0);
        QVERIFY(store->currentSeq() > seqAtStart);

        auto second = listContainer(controller, workingSetId(), next, &error, &next);
        QVERIFY(!error);
        QCOMPARE(second.size(), DomainController::pageSize);
        QVERIFY(!next.isEmpty());
        QVERIFY(decodePageToken(next, &storeUuid, &startSeq, &lastId));
        // the start of the enumeration, not the current seq
        QCOMPARE(startSeq, seqAtStart);
        QCOMPARE(_host->workingSetSignals(), signalsBefore);

        auto third = listContainer(controller, workingSetId(), next, &error, &next);
        QVERIFY(!error);
        QVERIFY(next.isEmpty());
        QVERIFY(!third.isEmpty());
        QCOMPARE(third.last().id, QStringLiteral("zz-late"));
        QCOMPARE(_host->workingSetSignals(), signalsBefore + 1);

        // a change before the first page is part of it: nothing to signal
        QVERIFY(store->upsert(storedItem(QStringLiteral("zz-later"), QStringLiteral("space-a"), rootA, QStringLiteral("later"))) > 0);
        listContainer(controller, workingSetId(), {}, &error, &next);
        while (!next.isEmpty()) {
            listContainer(controller, workingSetId(), next, &error, &next);
            QVERIFY(!error);
        }
        QCOMPARE(_host->workingSetSignals(), signalsBefore + 1);
    }

    void testWorkingSetOfAnotherStoreIsExpired()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        ItemStore *store = controller->store();
        for (int i = 0; i < DomainController::pageSize + 5; ++i) {
            const QString id = QStringLiteral("item-%1").arg(i, 4, 10, QLatin1Char('0'));
            QVERIFY(store->upsert(storedItem(id, QStringLiteral("space-b"), FakeSpaceService::rootId(QStringLiteral("space-b")), id)) > 0);
        }
        Error error;
        QByteArray next;
        listContainer(controller, workingSetId(), {}, &error, &next);
        QVERIFY(!next.isEmpty());
        const QByteArray token = next;
        const QByteArray oldAnchor = store->currentAnchor();

        // both Spaces go: the store, the controller and the token are gone; the new store is another one
        controller->removeSpace(QStringLiteral("space-a"), {});
        controller->removeSpace(QStringLiteral("space-b"), {});
        processDeferredDeletes();
        controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        QByteArray oldStoreUuid;
        qint64 oldStartSeq = 0;
        QString oldLastId;
        QVERIFY(decodePageToken(token, &oldStoreUuid, &oldStartSeq, &oldLastId));
        QVERIFY(controller->store()->storeUuid().toUtf8() != oldStoreUuid);

        listContainer(controller, workingSetId(), token, &error, &next);
        QCOMPARE(error.code, ErrorCode::PageExpired);
        QVERIFY(next.isEmpty());
        bool called = false;
        controller->enumerateChanges(workingSetId(), oldAnchor, 100, [&](const Error &e, const QList<Item> &, const QStringList &, const QByteArray &, bool) {
            called = true;
            QCOMPARE(e.code, ErrorCode::SyncAnchorExpired);
        });
        QVERIFY(called);
    }

    void testExpiredAnchors()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        ItemStore *store = controller->store();
        const QString rootA = FakeSpaceService::rootId(QStringLiteral("space-a"));
        const auto changes = [&](const QByteArray &from, qint64 limit, QList<Item> *updated = nullptr, bool *more = nullptr) {
            Error result{ErrorCode::Unsupported, QStringLiteral("not called"), {}};
            int calls = 0;
            controller->enumerateChanges(workingSetId(), from, limit,
                [&](const Error &e, const QList<Item> &u, const QStringList &, const QByteArray &, bool m) {
                    ++calls;
                    result = e;
                    if (updated) {
                        *updated = u;
                    }
                    if (more) {
                        *more = m;
                    }
                });
            [&] { QCOMPARE(calls, 1); }();
            return result;
        };

        const QByteArray anchor = store->currentAnchor();
        QVERIFY(!changes(anchor, 10));
        // a tombstone, then the store forgets deletions up to it
        QVERIFY(store->upsert(storedItem(QStringLiteral("old"), QStringLiteral("space-a"), rootA, QStringLiteral("old"))) > 0);
        QVERIFY(store->tombstone(QStringLiteral("old")) > 0);
        QVERIFY(!changes(anchor, 10));
        QVERIFY(store->pruneTombstones(store->currentSeq() + 1) >= 0);
        QCOMPARE(changes(anchor, 10).code, ErrorCode::SyncAnchorExpired);
        // an anchor of now is fine
        QVERIFY(!changes(store->currentAnchor(), 10));

        // malformed, empty, from the future, from another store
        QCOMPARE(changes({}, 10).code, ErrorCode::SyncAnchorExpired);
        QCOMPARE(changes(QByteArrayLiteral("garbage"), 10).code, ErrorCode::SyncAnchorExpired);
        QCOMPARE(changes(store->storeUuid().toUtf8() + "|" + QByteArray::number(store->currentSeq() + 1000), 10).code, ErrorCode::SyncAnchorExpired);
        QCOMPARE(changes(QByteArrayLiteral("another-store|0"), 10).code, ErrorCode::SyncAnchorExpired);

        // no limit: one page worth of changes
        const QByteArray from = store->currentAnchor();
        {
            ItemStore::Transaction transaction(*store);
            for (int i = 0; i < DomainController::pageSize + 3; ++i) {
                const QString id = QStringLiteral("n-%1").arg(i, 4, 10, QLatin1Char('0'));
                QVERIFY(store->upsert(storedItem(id, QStringLiteral("space-a"), rootA, id)) > 0);
            }
            QVERIFY(transaction.commit());
        }
        QList<Item> updated;
        bool more = false;
        QVERIFY(!changes(from, 0, &updated, &more));
        QCOMPARE(updated.size(), DomainController::pageSize);
        QVERIFY(more);
        QVERIFY(!changes(from, -5, &updated, &more));
        QCOMPARE(updated.size(), DomainController::pageSize);
        QVERIFY(!changes(from, 1000, &updated, &more));
        QCOMPARE(updated.size(), DomainController::pageSize + 3);
        QVERIFY(!more);
    }

    void testEnumerationBeforeTheStoreIsOpen()
    {
        auto accountState = createDummyAccount();
        DomainController *controller = DomainController::forAccount(accountState->account());
        QCOMPARE(controller->store()->currentSeq(), qint64(-1));

        int calls = 0;
        const auto unreachable = [&](const Error &e) {
            ++calls;
            QCOMPARE(e.code, ErrorCode::ServerUnreachable);
        };
        controller->enumerateItems(workingSetId(), {}, [&](const Error &e, const QList<Item> &, const QByteArray &) { unreachable(e); });
        controller->enumerateItems(rootContainerId(), {}, [&](const Error &e, const QList<Item> &, const QByteArray &) { unreachable(e); });
        controller->enumerateChanges(workingSetId(), {}, 10, [&](const Error &e, const QList<Item> &, const QStringList &, const QByteArray &, bool) {
            unreachable(e);
        });
        controller->currentSyncAnchor(workingSetId(), [&](const Error &e, const QByteArray &) { unreachable(e); });
        QCOMPARE(calls, 4);
    }

    void testHelloChecksTheDomainFirst()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        const QString domainId = account->uuid().toString(QUuid::WithoutBraces);

        Error error;
        bool ok = true;
        int calls = 0;
        const auto hello = [&](qint64 version, const QString &domain) {
            controller->hello(version, domain, [&](const Error &e, bool o, const QString &) {
                ++calls;
                error = e;
                ok = o;
            });
        };
        // the braced uuid and the other account's id are other domains
        hello(DomainController::protocolVersion, account->uuid().toString());
        QCOMPARE(error.code, ErrorCode::NotPermitted);
        QVERIFY(!ok);
        hello(DomainController::protocolVersion, QString());
        QCOMPARE(error.code, ErrorCode::NotPermitted);
        // a wrong domain and a wrong version: the domain answer, and the extension is left running
        hello(DomainController::protocolVersion + 1, QStringLiteral("another-domain"));
        QCOMPARE(error.code, ErrorCode::NotPermitted);
        QVERIFY(!ok);
        QCOMPARE(_host->calls.filter(QStringLiteral("requestExtensionTermination")).size(), 0);
        QCOMPARE(calls, 3);
        // and the right one still works
        hello(DomainController::protocolVersion, domainId);
        QVERIFY(!error);
        QVERIFY(ok);
    }

    /** Deliver before delete: a delete of an item, or of a folder holding one, whose latest change the system has not been given is
     * rejected (the stored item, the working set signalled); given through the change feed, a write's reply, an enumeration of its folder
     * or of the working set, it goes through.
     */
    void testDeleteWaitsForDelivery()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        _serviceConfigs[QStringLiteral("space-a")].replyItem = true;
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        const QString rootA = FakeSpaceService::rootId(QStringLiteral("space-a"));
        ItemStore *store = controller->store();
        QVERIFY(store->upsert(storedItem(QStringLiteral("d"), QStringLiteral("space-a"), rootA, QStringLiteral("d"), true)) > 0);
        QVERIFY(store->upsert(storedItem(QStringLiteral("f"), QStringLiteral("space-a"), QStringLiteral("d"), QStringLiteral("f"))) > 0);
        FakeSpaceService *a = service(QStringLiteral("space-a"));
        const auto remove = [&](const QString &id) {
            Error result{ErrorCode::Unsupported, QStringLiteral("not called"), {}};
            controller->deleteItem(id, {}, DeleteOption::Recursive, [&](const Error &error) { result = error; });
            return result;
        };
        const auto add = [&](const QString &id, const QString &parentId) {
            QVERIFY(store->upsert(storedItem(id, QStringLiteral("space-a"), parentId, id)) > 0);
        };
        a->calls.clear();
        _host->calls.clear();

        // nothing is known to be given yet (an app start): rejected with the stored item, the working set signalled
        Error rejected = remove(QStringLiteral("d"));
        QCOMPARE(rejected.code, ErrorCode::DeletionRejected);
        QVERIFY(rejected.item);
        QCOMPARE(rejected.item->id, QStringLiteral("d"));
        QCOMPARE(rejected.item->name, QStringLiteral("d"));
        QVERIFY(a->calls.isEmpty());
        QCOMPARE(_host->workingSetSignals(), 1);

        // the system catches up through the feed: accepted
        const QByteArray anchor = store->currentAnchor();
        QVERIFY(!deliverAll(controller));
        QVERIFY(!remove(QStringLiteral("d")));
        QCOMPARE(a->calls, QStringList({QStringLiteral("delete(d)")}));
        a->calls.clear();

        // something new inside: the folder waits, a file beside it doesn't
        add(QStringLiteral("g"), QStringLiteral("d"));
        QCOMPARE(remove(QStringLiteral("d")).code, ErrorCode::DeletionRejected);
        QVERIFY(!remove(QStringLiteral("f")));
        QCOMPARE(a->calls, QStringList({QStringLiteral("delete(f)")}));
        a->calls.clear();
        // an enumerateChanges from an older anchor delivers the batch it answers
        controller->enumerateChanges(workingSetId(), anchor, 1000, [](const Error &, const QList<Item> &, const QStringList &, const QByteArray &, bool) { });
        QVERIFY(!remove(QStringLiteral("d")));

        // a write's reply gives the system its item
        add(QStringLiteral("h"), QStringLiteral("d"));
        QCOMPARE(remove(QStringLiteral("h")).code, ErrorCode::DeletionRejected);
        Item item;
        item.id = QStringLiteral("h");
        item.name = QStringLiteral("h2");
        controller->modifyItem(item, {}, ItemField::Filename, -1, 0, QStringLiteral("t"), [](const Error &, const Item &, quint64, bool) { });
        QVERIFY(!remove(QStringLiteral("h")));

        // an enumeration of the folder, read to the end, gives the children it served
        add(QStringLiteral("x"), QStringLiteral("d"));
        QCOMPARE(remove(QStringLiteral("d")).code, ErrorCode::DeletionRejected);
        Error error;
        QByteArray next;
        listContainer(controller, QStringLiteral("d"), {}, &error, &next);
        QVERIFY(!error);
        QVERIFY(!remove(QStringLiteral("d")));
        // ... but not what changed after it
        add(QStringLiteral("y"), QStringLiteral("d"));
        QCOMPARE(remove(QStringLiteral("d")).code, ErrorCode::DeletionRejected);

        // the working set, read to the end
        listContainer(controller, workingSetId(), {}, &error, &next);
        QVERIFY(!error);
        QVERIFY(next.isEmpty());
        QVERIFY(!remove(QStringLiteral("d")));
    }

    /// Two enumerations of one folder overlapping: each one counts with the seq its own first page was served at.
    void testOverlappingEnumerationsDeliverWhatEachServed()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        _serviceConfigs[QStringLiteral("space-a")].twoPages = true;
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        const QString rootA = FakeSpaceService::rootId(QStringLiteral("space-a"));
        ItemStore *store = controller->store();
        QVERIFY(store->upsert(storedItem(QStringLiteral("d"), QStringLiteral("space-a"), rootA, QStringLiteral("d"), true)) > 0);
        QVERIFY(!deliverAll(controller));
        const auto remove = [&] {
            Error result{ErrorCode::Unsupported, QStringLiteral("not called"), {}};
            controller->deleteItem(QStringLiteral("d"), {}, DeleteOption::Recursive, [&](const Error &error) { result = error; });
            return result;
        };
        Error error;
        QByteArray first;
        QByteArray last;
        // the first enumeration's first page, then something new in the folder, then another enumeration's first page
        listContainer(controller, QStringLiteral("d"), {}, &error, &first);
        QVERIFY(!first.isEmpty());
        QVERIFY(store->upsert(storedItem(QStringLiteral("y"), QStringLiteral("space-a"), QStringLiteral("d"), QStringLiteral("y"))) > 0);
        QByteArray second;
        listContainer(controller, QStringLiteral("d"), {}, &error, &second);
        // the first ends: it never served y
        listContainer(controller, QStringLiteral("d"), first, &error, &last);
        QVERIFY(last.isEmpty());
        QCOMPARE(remove().code, ErrorCode::DeletionRejected);
        // the second ends: it did
        listContainer(controller, QStringLiteral("d"), second, &error, &last);
        QVERIFY(!remove());
    }

    /// After an accepted hello, while nothing is known to be given, the working set is signalled: its enumerateChanges tells the anchor.
    void testHelloAsksForTheAnchor()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        const QString domainId = account->uuid().toString(QUuid::WithoutBraces);
        _host->calls.clear();
        controller->hello(DomainController::protocolVersion, domainId, [](const Error &, bool, const QString &) { });
        QCOMPARE(_host->workingSetSignals(), 1);
        // refused: nothing
        controller->hello(DomainController::protocolVersion + 1, domainId, [](const Error &, bool, const QString &) { });
        QCOMPARE(_host->workingSetSignals(), 1);
        // known: nothing
        QVERIFY(!deliverAll(controller));
        controller->hello(DomainController::protocolVersion, domainId, [](const Error &, bool, const QString &) { });
        QCOMPARE(_host->workingSetSignals(), 1);
    }

    /** Vfs::setPinState() and friends by path: AlwaysLocal pins (descendants inherit, the download asked for), OnlineOnly evicts the item or
     * each materialised file below (false when one eviction fails) and unpins; availability for hydrated, mixed and dehydrated subtrees.
     */
    void testPinStateByPath()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        const QString rootA = FakeSpaceService::rootId(QStringLiteral("space-a"));
        ItemStore *store = controller->store();
        QVERIFY(store->upsert(storedItem(QStringLiteral("docs"), QStringLiteral("space-a"), rootA, QStringLiteral("docs"), true)) > 0);
        QVERIFY(store->upsert(storedItem(QStringLiteral("a"), QStringLiteral("space-a"), QStringLiteral("docs"), QStringLiteral("a.txt"))) > 0);
        QVERIFY(store->upsert(storedItem(QStringLiteral("b"), QStringLiteral("space-a"), QStringLiteral("docs"), QStringLiteral("b.txt"))) > 0);
        QVERIFY(store->upsert(storedItem(QStringLiteral("sub"), QStringLiteral("space-a"), QStringLiteral("docs"), QStringLiteral("sub"), true)) > 0);
        QVERIFY(store->upsert(storedItem(QStringLiteral("c"), QStringLiteral("space-a"), QStringLiteral("sub"), QStringLiteral("c.txt"))) > 0);
        const auto materialize = [&](const QStringList &ids) {
            bool done = false;
            controller->materializedItemsChanged(ids, true, [&] { done = true; });
            QVERIFY(done);
        };
        const QString space = QStringLiteral("space-a");

        QCOMPARE(controller->itemAtPath(space, QStringLiteral("docs/sub/c.txt"))->id, QStringLiteral("c"));
        QCOMPARE(controller->itemAtPath(space, QString())->id, rootA);
        QVERIFY(!controller->itemAtPath(space, QStringLiteral("docs/none")));
        QVERIFY(!controller->itemAtPath(QStringLiteral("space-x"), QString()));
        QVERIFY(!controller->pinState(space, QStringLiteral("none")));

        // availability: hydrated, mixed, dehydrated
        materialize({rootA, QStringLiteral("docs"), QStringLiteral("a"), QStringLiteral("b"), QStringLiteral("sub"), QStringLiteral("c")});
        QCOMPARE(*controller->availability(space, QStringLiteral("docs")), VfsItemAvailability::AllHydrated);
        materialize({rootA, QStringLiteral("docs"), QStringLiteral("a"), QStringLiteral("sub"), QStringLiteral("c")});
        QCOMPARE(*controller->availability(space, QStringLiteral("docs")), VfsItemAvailability::Mixed);
        QCOMPARE(*controller->availability(space, QStringLiteral("docs/sub")), VfsItemAvailability::AllHydrated);
        materialize({});
        QCOMPARE(*controller->availability(space, QStringLiteral("docs")), VfsItemAvailability::AllDehydrated);
        QCOMPARE(controller->availability(space, QStringLiteral("none")).error(), Vfs::AvailabilityError::NoSuchItem);

        // always local: the folder pinned, what is below inherits it (an explicit pin there goes), the download asked for
        QVERIFY(store->setPin(QStringLiteral("c"), PinState::AlwaysLocal) > 0);
        const qint64 metaRev = store->item(QStringLiteral("docs"))->metaRev;
        _host->calls.clear();
        QVERIFY(controller->setPinState(space, QStringLiteral("docs"), PinState::AlwaysLocal));
        QCOMPARE(store->item(QStringLiteral("docs"))->pin, PinState::AlwaysLocal);
        QCOMPARE(store->item(QStringLiteral("docs"))->metaRev, metaRev + 1);
        QCOMPARE(store->item(QStringLiteral("c"))->pin, PinState::Inherited);
        QCOMPARE(_host->calls,
            QStringList({QStringLiteral("signalEnumerator(%1)").arg(workingSetId()), QStringLiteral("requestDownload(docs)")}));
        QCOMPARE(*controller->pinState(space, QStringLiteral("docs/sub/c.txt")), PinState::AlwaysLocal);
        QCOMPARE(*controller->pinState(space, QString()), PinState::Unspecified);
        materialize({rootA, QStringLiteral("docs"), QStringLiteral("a"), QStringLiteral("b"), QStringLiteral("sub"), QStringLiteral("c")});
        QCOMPARE(*controller->availability(space, QStringLiteral("docs")), VfsItemAvailability::AlwaysLocal);

        // free up space below a folder that is kept downloaded: refused, nothing changes
        _host->calls.clear();
        QVERIFY(!controller->setPinState(space, QStringLiteral("docs/a.txt"), PinState::OnlineOnly));
        QVERIFY(!controller->setPinState(space, QStringLiteral("docs/sub"), PinState::OnlineOnly));
        QVERIFY(_host->calls.isEmpty());

        // free up the pinned folder, one eviction failing: unpinned at once, evicted once the system has the new pin state (else it
        // would download them again); the failures are counted when they come
        QSignalSpy evictionsFailed(controller, &DomainController::evictionsFailed);
        _host->config.evictFailures = {QStringLiteral("b")};
        QVERIFY(controller->setPinState(space, QStringLiteral("docs"), PinState::OnlineOnly));
        QCOMPARE(store->item(QStringLiteral("docs"))->pin, PinState::Inherited);
        QCOMPARE(_host->calls, QStringList({QStringLiteral("signalEnumerator(%1)").arg(workingSetId())}));
        QCoreApplication::processEvents();
        QVERIFY(_host->calls.filter(QStringLiteral("evictItem(")).isEmpty());
        QVERIFY(!deliverAll(controller));
        QTRY_COMPARE(_host->calls.filter(QStringLiteral("evictItem(")),
            QStringList({QStringLiteral("evictItem(a)"), QStringLiteral("evictItem(b)"), QStringLiteral("evictItem(c)")}));
        QCOMPARE(evictionsFailed.count(), 1);
        QCOMPARE(evictionsFailed.first().at(1).toString(), QStringLiteral("docs"));
        QCOMPARE(evictionsFailed.first().at(2).toInt(), 1);
        QVERIFY(!_host->calls.contains(QStringLiteral("requestDownload(docs)")));
        // a file alone, no pin to change: at once
        _host->config.evictFailures.clear();
        _host->calls.clear();
        QVERIFY(controller->setPinState(space, QStringLiteral("docs/a.txt"), PinState::OnlineOnly));
        QCOMPARE(_host->calls.filter(QStringLiteral("evictItem(")), QStringList({QStringLiteral("evictItem(a)")}));
        QCOMPARE(evictionsFailed.count(), 1);
        // inherited and unspecified unpin, anything else is refused
        QVERIFY(controller->setPinState(space, QStringLiteral("docs"), PinState::AlwaysLocal));
        QVERIFY(controller->setPinState(space, QStringLiteral("docs"), PinState::Unspecified));
        QCOMPARE(store->item(QStringLiteral("docs"))->pin, PinState::Inherited);
        QVERIFY(!controller->setPinState(space, QStringLiteral("docs"), static_cast<PinState>(42)));
        QVERIFY(!controller->setPinState(space, QStringLiteral("none"), PinState::AlwaysLocal));
    }

    void testPerformActionWithAFailingSpace()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        DomainController *controller = DomainController::forAccount(account);
        _serviceConfigs[QStringLiteral("space-a")].deferAction = true;
        QVERIFY(attach(controller, account, QStringLiteral("space-a"), QStringLiteral("A"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-b"), QStringLiteral("B"))->ok());
        QVERIFY(attach(controller, account, QStringLiteral("space-c"), QStringLiteral("C"))->ok());
        ItemStore *store = controller->store();
        for (const auto &[id, spaceId] : {std::pair{QStringLiteral("a1"), QStringLiteral("space-a")}, std::pair{QStringLiteral("b1"), QStringLiteral("space-b")},
                 std::pair{QStringLiteral("c1"), QStringLiteral("space-c")}}) {
            QVERIFY(store->upsert(storedItem(id, spaceId, FakeSpaceService::rootId(spaceId), id)) > 0);
        }
        FakeSpaceService *a = service(QStringLiteral("space-a"));
        FakeSpaceService *b = service(QStringLiteral("space-b"));
        FakeSpaceService *c = service(QStringLiteral("space-c"));
        a->calls.clear();
        b->calls.clear();
        c->calls.clear();

        // b fails at once, a is still working: nothing is answered before every Space has
        b->config.actionError = {ErrorCode::NotPermitted, QStringLiteral("b"), {}};
        int calls = 0;
        Error result;
        controller->performAction(QStringLiteral("pin"), {QStringLiteral("a1"), QStringLiteral("b1"), QStringLiteral("c1")}, [&](const Error &e) {
            ++calls;
            result = e;
        });
        // the failing Space does not keep the others from being called
        QCOMPARE(a->calls.size(), 1);
        QCOMPARE(b->calls.size(), 1);
        QCOMPARE(c->calls.size(), 1);
        QCOMPARE(calls, 0);

        // a succeeds later: the answer is b's error, once
        a->finishActions();
        QCOMPARE(calls, 1);
        QCOMPARE(result.code, ErrorCode::NotPermitted);
        a->finishActions();
        QCOMPARE(calls, 1);

        // the first Space to fail, in the order they appear, wins whichever answers first
        a->config.actionError = {ErrorCode::DeletionRejected, QStringLiteral("a"), {}};
        calls = 0;
        controller->performAction(QStringLiteral("pin"), {QStringLiteral("a1"), QStringLiteral("b1")}, [&](const Error &e) {
            ++calls;
            result = e;
        });
        a->finishActions();
        QCOMPARE(calls, 1);
        QCOMPARE(result.code, ErrorCode::DeletionRejected);

        // an item of a Space that is stored but not attached: ServerUnreachable, and no Space is called
        controller->detachSpace(QStringLiteral("space-c"));
        a->calls.clear();
        b->calls.clear();
        calls = 0;
        controller->performAction(QStringLiteral("pin"), {QStringLiteral("a1"), QStringLiteral("c1")}, [&](const Error &e) {
            ++calls;
            result = e;
        });
        QCOMPARE(calls, 1);
        QCOMPARE(result.code, ErrorCode::ServerUnreachable);
        QVERIFY(a->calls.isEmpty());
        QVERIFY(b->calls.isEmpty());
    }

private:
    struct AttachOp
    {
        QString spaceId;
        int issued = 0;
        int calls = 0;
        QString error;
        bool successAfterCancel = false;
    };

    void runSequence(quint32 seed, bool quit, bool detaches)
    {
        QRandomGenerator rng(seed);
        const QString context = QStringLiteral("seed %1").arg(seed);
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        const QStringList spaces = {QStringLiteral("space-a"), QStringLiteral("space-b"), QStringLiteral("space-c")};
        for (const auto &spaceId : spaces) {
            _serviceConfigs[spaceId].deferStart = rng.bounded(2) == 1;
        }
        auto model = std::make_shared<DomainModel>();
        QList<QPointer<FakeHost>> hosts;
        DomainController::setHostFactory([&](const QString &domainId, QObject *parent) -> FileProviderHost * {
            FakeHost::Config config;
            config.deferred = true;
            config.model = model;
            auto *host = new FakeHost(domainId, config, parent);
            hosts.append(host);
            return host;
        });

        QList<std::shared_ptr<AttachOp>> attaches;
        QList<std::shared_ptr<int>> removals;
        QHash<QString, int> lastCancel; // detach or removal of the Space
        QHash<QString, int> lastRemoval;
        int step = 0;
        bool orphanAllowed = false;
        QHash<qsizetype, QStringList> callsAtQuit;
        QHash<qsizetype, int> retiredCalls; // by the host's index in hosts: addresses are reused
        QString problem;
        const auto fail = [&](const QString &what) {
            if (problem.isEmpty()) {
                problem = what;
            }
        };

        const auto quitAt = quit ? 3 + static_cast<int>(rng.bounded(25)) : -1;
        const int steps = 30;
        bool quitDone = false;
        // every controller of the run: their local checks of removed Spaces run on worker threads
        QList<QPointer<DomainController>> controllers;
        const auto checksRunning = [&] {
            return std::any_of(controllers.cbegin(), controllers.cend(), [](const QPointer<DomainController> &c) { return c && c->isCheckingLocalContent(); });
        };
        for (; step < steps; ++step) {
            if (step == quitAt) {
                for (qsizetype index = 0; index < hosts.size(); ++index) {
                    if (hosts.at(index)) {
                        callsAtQuit.insert(index, hosts.at(index)->calls);
                    }
                }
                QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit"));
                quitDone = true;
                break;
            }
            const int dice = rng.bounded(100);
            const QString spaceId = spaces.at(rng.bounded(spaces.size()));
            DomainController *controller = DomainController::forAccount(account);
            if (!controllers.contains(controller)) {
                controllers.append(controller);
            }
            if (dice < 30) {
                auto op = std::make_shared<AttachOp>();
                op->spaceId = spaceId;
                op->issued = step;
                attaches.append(op);
                controller->attachSpace(setupParams(account, spaceId, spaceId), [&, op](const QString &error, const QString &) {
                    ++op->calls;
                    op->error = error;
                    if (error.isEmpty() && lastCancel.value(op->spaceId, -1) >= op->issued) {
                        op->successAfterCancel = true;
                    }
                    if (!error.isEmpty() && lastRemoval.value(op->spaceId, -1) < op->issued) {
                        orphanAllowed = true;
                    }
                });
            } else if (dice < 45 && detaches) {
                lastCancel[spaceId] = step;
                controller->detachSpace(spaceId);
            } else if (dice < 58) {
                lastCancel[spaceId] = step;
                lastRemoval[spaceId] = step;
                orphanAllowed = false;
                auto calls = std::make_shared<int>(0);
                removals.append(calls);
                controller->removeSpace(spaceId, [calls] { ++*calls; });
            } else if (dice < 90) {
                releaseRandom(hosts, rng);
            } else if (dice < 97) {
                finishRandomStart(rng);
            } else {
                // the local checks that run end (and their answers arrive)
                QVERIFY2(QTest::qWaitFor([&] { return !checksRunning(); }, 5000), qPrintable(context + QStringLiteral(": a local check never ended")));
                processDeferredDeletes();
            }

            // a retired controller's host is not called again
            for (qsizetype index = 0; index < hosts.size(); ++index) {
                const auto &host = hosts.at(index);
                if (!host) {
                    continue;
                }
                const auto *owner = static_cast<DomainController *>(host->parent());
                if (retiredCalls.contains(index)) {
                    if (host->calls.size() != retiredCalls.value(index)) {
                        fail(QStringLiteral("host called after its controller retired: ") + host->calls.mid(retiredCalls.value(index)).join(QStringLiteral("; ")) + QStringLiteral(" (step %1)").arg(step));
                    }
                } else if (DomainController::forAccount(account) != owner) {
                    retiredCalls.insert(index, host->calls.size());
                    // a barrier can't be called off: its late completion is ignored
                    if (!quit && std::any_of(host->pendingKinds.cbegin(), host->pendingKinds.cend(), [](const QString &kind) {
                            return kind != QLatin1String("waitForChangesBelow");
                        })) {
                        fail(QStringLiteral("completions left behind by a retired controller"));
                    }
                }
            }
        }

        // release everything left, in random order; the local checks still running end too
        for (int guard = 0; guard < 1000; ++guard) {
            const bool checked = checksRunning();
            if (checked) {
                QVERIFY2(QTest::qWaitFor([&] { return !checksRunning(); }, 5000), qPrintable(context + QStringLiteral(": a local check never ended")));
            }
            const bool released = releaseRandom(hosts, rng);
            const bool started = finishRandomStart(rng);
            if (!released && !started && !checked) {
                break;
            }
        }
        QVERIFY2(model->addInFlight == 0 && model->removeInFlight == 0, qPrintable(context));
        QVERIFY2(model->maxRemoveInFlight <= 1, qPrintable(context + QStringLiteral(": two domain removals in flight")));
        QVERIFY2(model->overlaps == 0, qPrintable(context + QStringLiteral(": addDomain next to removeDomain")));
        QVERIFY2(problem.isEmpty(), qPrintable(context + QStringLiteral(": ") + problem));

        // every completion fired exactly once, and no attach outlived a detach or removal
        for (const auto &op : std::as_const(attaches)) {
            QVERIFY2(op->calls == 1, qPrintable(QStringLiteral("%1: attach of %2 at %3 completed %4 times").arg(context, op->spaceId).arg(op->issued).arg(op->calls)));
            QVERIFY2(!op->successAfterCancel, qPrintable(QStringLiteral("%1: attach of %2 at %3 succeeded after a detach").arg(context, op->spaceId).arg(op->issued)));
        }
        for (const auto &calls : std::as_const(removals)) {
            QVERIFY2(*calls == 1, qPrintable(QStringLiteral("%1: removeSpace completed %2 times").arg(context).arg(*calls)));
        }

        const QString db = itemsDbPath(account);
        const auto filesExist = [&] {
            QStringList present;
            for (const auto &suffix : {QString(), QStringLiteral("-wal"), QStringLiteral("-shm")}) {
                if (QFileInfo::exists(db + suffix)) {
                    present.append(QStringLiteral("items.db") + suffix);
                }
            }
            return present;
        };

        if (quitDone) {
            // after the quit, the host is only disconnected: nothing is set up or removed
            for (qsizetype index = 0; index < hosts.size(); ++index) {
                const auto &host = hosts.at(index);
                if (!host) {
                    continue;
                }
                const QStringList added = host->calls.mid(callsAtQuit.value(index).size());
                for (const auto &call : added) {
                    QVERIFY2(call == QStringLiteral("connectBackend(nullptr)") || call.startsWith(QLatin1String("disconnectDomain(")), qPrintable(context + QStringLiteral(": ") + call));
                }
            }
            // the domain survives a quit with its store, unless its removal was already on its way; a removed domain may leave the store
            // of the Spaces that remain (W5-A: removing a Space removes the domain)
            QVERIFY2(!model->exists || QFileInfo::exists(db), qPrintable(context + QStringLiteral(": the domain exists without items.db")));
            return;
        }

        // a Space has a row if an attach of it succeeded, and may have one if one was tried: since its last removal
        QStringList succeeded;
        QStringList tried;
        for (const auto &op : std::as_const(attaches)) {
            if (lastRemoval.value(op->spaceId, -1) >= op->issued) {
                continue;
            }
            tried.append(op->spaceId);
            if (op->error.isEmpty()) {
                succeeded.append(op->spaceId);
            }
        }
        DomainController *controller = DomainController::forAccount(account);
        QStringList stored;
        for (const auto &row : controller->store()->spaces()) {
            stored.append(row.spaceId);
        }
        for (const auto &spaceId : std::as_const(succeeded)) {
            QVERIFY2(stored.contains(spaceId), qPrintable(context + QStringLiteral(": the row of ") + spaceId + QStringLiteral(" is gone")));
        }
        for (const auto &spaceId : std::as_const(stored)) {
            QVERIFY2(tried.contains(spaceId), qPrintable(context + QStringLiteral(": the row of ") + spaceId + QStringLiteral(" was not removed")));
        }
        // W5-A: removing a Space removes the domain, which comes back for the Spaces attached then or since; Spaces only stored wait for
        // their attach
        int lastAnyRemoval = -1;
        for (auto it = lastRemoval.cbegin(); it != lastRemoval.cend(); ++it) {
            lastAnyRemoval = std::max(lastAnyRemoval, it.value());
        }
        bool attachedSinceRemoval = false;
        for (const auto &op : std::as_const(attaches)) {
            attachedSinceRemoval = attachedSinceRemoval || (op->error.isEmpty() && op->issued > lastAnyRemoval);
        }
        if (!stored.isEmpty()) {
            QVERIFY2(model->exists || !attachedSinceRemoval, qPrintable(context + QStringLiteral(": the domain is gone while an attached Space remains")));
            QVERIFY2(QFileInfo::exists(db), qPrintable(context + QStringLiteral(": items.db is gone while Spaces remain")));
        } else if (!orphanAllowed) {
            QVERIFY2(!model->exists, qPrintable(context + QStringLiteral(": the domain remains with no Space")));
            QVERIFY2(filesExist().isEmpty(), qPrintable(context + QStringLiteral(": ") + filesExist().join(QLatin1Char(' '))));
        }
        if (!model->exists) {
            QVERIFY2(!stored.isEmpty() || filesExist().isEmpty(), qPrintable(context + QStringLiteral(": ") + filesExist().join(QLatin1Char(' '))));
        } else {
            QVERIFY2(QFileInfo::exists(db), qPrintable(context + QStringLiteral(": the domain exists without items.db")));
        }
        processDeferredDeletes();
    }

    /// The calls of the host that say something about the domain's connection and its resolved errors.
    static QStringList connectionCalls(const QStringList &calls)
    {
        QStringList result;
        for (const auto &call : calls) {
            if (call == QLatin1String("reconnectDomain()") || call.startsWith(QLatin1String("disconnectDomain(")) || call.startsWith(QLatin1String("signalErrorResolved("))) {
                result.append(call);
            }
        }
        return result;
    }

    void runModelSequence(quint32 seed)
    {
        using HS = Vfs::HostState;
        using BS = Vfs::BackendState;
        QRandomGenerator rng(seed);
        const QString context = QStringLiteral("seed %1").arg(seed);
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        // (the previous seed's host is not this account's: a quit also shuts down the controllers that earlier seeds left)
        _host = nullptr;
        const QStringList spaces = {QStringLiteral("space-a"), QStringLiteral("space-b"), QStringLiteral("space-c")};
        const QString R = QStringLiteral("reconnectDomain()");
        const QString D = QStringLiteral("disconnectDomain(Signed out of localhost, temporary)");
        const QString A = QStringLiteral("signalErrorResolved(%1)").arg(static_cast<int>(ErrorCode::NotAuthenticated));
        const QString U = QStringLiteral("signalErrorResolved(%1)").arg(static_cast<int>(ErrorCode::ServerUnreachable));
        const QString quitCall = QStringLiteral("disconnectDomain(%1 is not running, temporary)").arg(Theme::instance()->appNameGUI());
        const HS hostStates[] = {HS::Online, HS::Offline, HS::SignedOut, HS::Paused};

        // --- the model: plan §4.8 and the header of domaincontroller.h, per Space and per domain
        QHash<QString, HS> hs; // the last state pushed per Space since it was last detached (Online when none)
        QSet<QString> attached;
        QHash<QString, BS> reported; // the last state a service reported
        bool up = false; // the domain is set up
        bool off = false; // switched off in System Settings
        bool cfgEnabled = true; // what the system answers (the host's setting; a new host starts switched on)
        bool signOutOpen = false; // the domain is disconnected for a sign-out
        bool unreach = false; // a Space went Offline or SignedOut and no resolution came due since
        bool reconWhileUnreach = false; // the sign-in reconnected: the server's return only resolves
        bool scanOwed = false; // a sign-in happened: every Space scans once the server is reachable
        bool heldAuth = false; // resolutions that came due while switched off
        bool heldUnreach = false;
        bool connected = true; // what the host's log says of the domain's connection

        const auto anySignedOut = [&] { return std::any_of(hs.cbegin(), hs.cend(), [](HS state) { return state == HS::SignedOut; }); };
        const auto reachable = [&] { return std::none_of(hs.cbegin(), hs.cend(), [](HS state) { return state == HS::Offline || state == HS::SignedOut; }); };
        // the controller is gone or its domain was removed: what the next domain starts with
        const auto domainGone = [&] {
            hs.clear();
            attached.clear();
            reported.clear();
            up = false;
            off = false;
            signOutOpen = false;
            reconWhileUnreach = false;
            scanOwed = false;
            heldAuth = false;
            heldUnreach = false;
            unreach = false;
        };
        // no Space is signed out any more: the sign-out disconnection ends (returns whether the host heard a reconnect)
        const auto endSignOut = [&](QStringList *expected) {
            if (!signOutOpen || anySignedOut()) {
                return false;
            }
            signOutOpen = false;
            scanOwed = true;
            bool reconnected = false;
            if (up && off) {
                heldAuth = true;
            } else if (up) {
                *expected << R << A;
                reconnected = true;
            }
            reconWhileUnreach = reconnected && unreach;
            return reconnected;
        };
        // the host state of a Space: what the host hears (appended to expected), and whether every Space scans
        const auto pushed = [&](const QString &spaceId, HS state, QStringList *expected) {
            const HS previous = hs.value(spaceId, HS::Online);
            hs.insert(spaceId, state);
            if (state == HS::Offline || state == HS::SignedOut) {
                unreach = true;
            }
            if (state == HS::SignedOut) {
                if (state != previous && up && !signOutOpen) {
                    signOutOpen = true;
                    *expected << D;
                }
                return false;
            }
            // on every push, also of an unchanged state
            const bool reconnected = endSignOut(expected);
            if (state == HS::Online && unreach && reachable()) {
                unreach = false;
                const bool reconnect = !std::exchange(reconWhileUnreach, false) && !reconnected;
                if (up && off) {
                    heldUnreach = true;
                } else if (up) {
                    if (reconnect) {
                        *expected << R;
                    }
                    *expected << U;
                }
                return std::exchange(scanOwed, false);
            }
            if (previous == HS::Paused && state == HS::Online) {
                if (up && off) {
                    heldUnreach = true;
                } else if (up) {
                    *expected << U;
                }
            }
            return false;
        };

        QStringList trace;
        QString problem;
        const auto fail = [&](const QString &what) {
            if (problem.isEmpty()) {
                problem = what;
            }
        };

        QPointer<DomainController> watched;
        using Emitted = QList<std::pair<QString, BS>>;
        Emitted emitted;
        const auto controllerNow = [&] {
            DomainController *controller = DomainController::forAccount(account);
            if (controller != watched.data()) {
                watched = controller;
                connect(controller, &DomainController::spaceStateChanged, this,
                    [&emitted](const QString &spaceId, Vfs::BackendState state, const QString &) { emitted.append({spaceId, state}); });
            }
            return controller;
        };
        const auto sorted = [](Emitted list) {
            std::sort(list.begin(), list.end(), [](const auto &l, const auto &r) { return std::pair(l.first, static_cast<int>(l.second)) < std::pair(r.first, static_cast<int>(r.second)); });
            return list;
        };
        const auto describe = [](const Emitted &list) {
            QStringList parts;
            for (const auto &[id, state] : list) {
                parts.append(id + QLatin1Char('=') + QString::number(static_cast<int>(state)));
            }
            return parts.join(QLatin1Char(' '));
        };

        const int steps = qEnvironmentVariableIntValue("OCFP_MODEL_STEPS") > 0 ? qEnvironmentVariableIntValue("OCFP_MODEL_STEPS") : 60;
        // a quarter of the seeds end with the quit, the others when the steps are done
        const bool quitAtEnd = seed % 4 == 0;
        for (int step = 0; step <= steps && problem.isEmpty(); ++step) {
            DomainController *controller = controllerNow();
            QPointer<FakeHost> host = _host;
            const int hostsBefore = _hostsCreated;
            const qsizetype callsBefore = host ? host->calls.size() : 0;
            struct ServiceSnapshot
            {
                FakeSpaceService *service;
                int scans;
                int starts;
            };
            QHash<QString, ServiceSnapshot> snapshot;
            for (const auto &id : std::as_const(attached)) {
                if (auto *s = service(id)) {
                    snapshot.insert(id, {s, s->scans, static_cast<int>(s->calls.count(QStringLiteral("start")))});
                }
            }
            emitted.clear();

            QStringList expected; // the connection calls the host must hear, in order
            Emitted expectedEmitted;
            int expectedScansEach = 0; // of every Space that stayed attached and was not started in this step
            bool checkScans = true;
            bool domainSetupStep = false;
            bool quit = false;
            bool backOnline = false; // a Space went Online and no Space is Offline or signed out
            const bool signOutOpenBefore = signOutOpen;

            // -1: the quit that ends the sequence; -2: the end
            const int dice = step == steps ? (quitAtEnd ? -1 : -2) : static_cast<int>(rng.bounded(100));
            const QString spaceId = spaces.at(rng.bounded(spaces.size()));
            const HS state = hostStates[rng.bounded(4)];
            const BS reportedState = static_cast<BS>(rng.bounded(4)); // Idle, Busy, Offline, Error
            const bool reattach = rng.bounded(2) == 1;
            const bool quitNow = dice == -1 || (dice >= 82 && dice < 86 && up && rng.bounded(4) == 0);
            if (dice == -2) {
                break;
            }

            if (quitNow) {
                trace.append(QStringLiteral("%1: quit").arg(step));
                quit = true;
                checkScans = false;
                if (up) {
                    expected << quitCall;
                }
                QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit"));
            } else if (dice >= 0 && dice < 40) {
                trace.append(QStringLiteral("%1: %2 pushed %3").arg(step).arg(spaceId).arg(static_cast<int>(state)));
                expectedScansEach = pushed(spaceId, state, &expected) ? 1 : 0;
                backOnline = state == HS::Online && reachable();
                controller->setHostState(spaceId, state);
            } else if (dice >= 40 && dice < 54) {
                // the user's switch in System Settings
                const bool enable = dice >= 47;
                trace.append(QStringLiteral("%1: switch %2%3").arg(step).arg(enable ? QStringLiteral("on") : QStringLiteral("off"), up ? QString() : QStringLiteral(" (no domain)")));
                if (up) {
                    cfgEnabled = enable;
                    if (enable == off) {
                        off = !enable;
                        if (off) {
                            for (const auto &id : std::as_const(attached)) {
                                expectedEmitted.append({id, BS::DisabledByUser});
                            }
                        } else {
                            if (!signOutOpen) {
                                expected << R;
                            }
                            if (std::exchange(heldAuth, false) && !anySignedOut()) {
                                expected << A;
                            }
                            if (std::exchange(heldUnreach, false) && !unreach) {
                                expected << U;
                            }
                            expectedScansEach = 1;
                            for (const auto &id : std::as_const(attached)) {
                                expectedEmitted.append({id, reported.value(id, BS::Idle)});
                            }
                        }
                    }
                    host->switchByUser(enable);
                }
            } else if (dice >= 54 && dice < 64) {
                trace.append(QStringLiteral("%1: attach %2").arg(step).arg(spaceId));
                checkScans = false;
                if (!attached.contains(spaceId)) {
                    if (!up) {
                        domainSetupStep = true;
                        up = true;
                        off = !cfgEnabled;
                        if (anySignedOut()) {
                            signOutOpen = true;
                            expected << D;
                        } else {
                            expected << R;
                        }
                    }
                    attached.insert(spaceId);
                    if (off) {
                        expectedEmitted.append({spaceId, BS::DisabledByUser});
                    }
                    endSignOut(&expected);
                }
                const auto result = attach(controller, account, spaceId, spaceId);
                if (!result->ok()) {
                    fail(QStringLiteral("attach of %1 failed: %2").arg(spaceId, result->error));
                }
            } else if (dice >= 64 && dice < 72) {
                trace.append(QStringLiteral("%1: detach %2").arg(step).arg(spaceId));
                hs.remove(spaceId);
                attached.remove(spaceId);
                reported.remove(spaceId);
                if (!attached.isEmpty()) {
                    endSignOut(&expected);
                }
                controller->detachSpace(spaceId);
            } else if (dice >= 72 && dice < 82) {
                // a service reports its state
                if (attached.contains(spaceId) && service(spaceId)) {
                    trace.append(QStringLiteral("%1: %2 reports %3").arg(step).arg(spaceId).arg(static_cast<int>(reportedState)));
                    reported.insert(spaceId, reportedState);
                    if (!off) {
                        expectedEmitted.append({spaceId, reportedState});
                    }
                    Q_EMIT service(spaceId)->stateChanged(reportedState, QStringLiteral("m"));
                } else {
                    trace.append(QStringLiteral("%1: report (not attached)").arg(step));
                }
            } else if (dice >= 82 && dice < 86) {
                // the domain is removed with the last Space; an attach and pushes may arrive while the removal runs
                trace.append(QStringLiteral("%1: removeDomain%2%3").arg(step).arg(reattach ? QStringLiteral(" + attach") : QString(), up ? QString() : QStringLiteral(" (no domain)")));
                if (up) {
                    checkScans = false;
                    host->config.deferred = true;
                    for (const auto &id : spaces) {
                        controller->removeSpace(id, {});
                    }
                    domainGone();
                    for (int i = rng.bounded(3); i > 0; --i) {
                        const QString id = spaces.at(rng.bounded(spaces.size()));
                        const HS during = hostStates[rng.bounded(4)];
                        trace.append(QStringLiteral("  while removing: %1 pushed %2").arg(id).arg(static_cast<int>(during)));
                        QStringList none;
                        pushed(id, during, &none); // no domain: nothing reaches the host
                        controller->setHostState(id, during);
                    }
                    std::shared_ptr<AttachResult> result;
                    const QString again = spaces.at(rng.bounded(spaces.size()));
                    if (reattach) {
                        result = attach(controller, account, again, again);
                    }
                    host->releaseAll();
                    host->config.deferred = false;
                    if (reattach) {
                        if (!result->ok()) {
                            fail(QStringLiteral("attach during the removal failed: %1").arg(result->error));
                        }
                        // the same controller sets the domain up again: the host is asked for the user's switch again
                        domainSetupStep = true;
                        up = true;
                        off = !cfgEnabled;
                        attached.insert(again);
                        if (anySignedOut()) {
                            signOutOpen = true;
                            expected << D;
                        } else {
                            expected << R;
                        }
                        if (off) {
                            expectedEmitted.append({again, BS::DisabledByUser});
                        }
                        endSignOut(&expected);
                    } else {
                        domainGone();
                        cfgEnabled = true;
                    }
                }
            } else {
                trace.append(QStringLiteral("%1: nothing").arg(step));
            }

            // --- what the host heard
            QPointer<FakeHost> hostAfter = quit ? host : _host;
            const bool newHost = !quit && (hostsBefore != _hostsCreated || hostAfter != host);
            if (newHost) {
                connected = true;
            }
            const QStringList delta = hostAfter ? hostAfter->calls.mid(newHost ? 0 : callsBefore) : QStringList();
            const QStringList heard = connectionCalls(delta);
            if (heard != expected) {
                fail(QStringLiteral("step %1: the host heard [%2], expected [%3]").arg(step).arg(heard.join(QStringLiteral(", ")), expected.join(QStringLiteral(", "))));
                break;
            }
            for (const auto &call : {R, D, A, U}) {
                if (heard.count(call) > 1) {
                    fail(QStringLiteral("step %1: %2 more than once").arg(step).arg(call));
                }
            }
            if (heard.contains(D) && signOutOpenBefore && !domainSetupStep) {
                fail(QStringLiteral("step %1: a second sign-out disconnection with no sign-in between").arg(step));
            }
            for (const auto &call : delta) {
                if (call == R) {
                    connected = true;
                } else if (call.startsWith(QLatin1String("disconnectDomain("))) {
                    connected = false;
                }
            }
            if (quit) {
                if (up && !delta.contains(QStringLiteral("connectBackend(nullptr)"))) {
                    fail(QStringLiteral("quit: the backend was not disconnected"));
                }
                break;
            }
            if (up) {
                if (delta.contains(R) && !domainSetupStep && (anySignedOut() || off)) {
                    fail(QStringLiteral("step %1: reconnected while %2").arg(step).arg(anySignedOut() ? QStringLiteral("a Space is signed out") : QStringLiteral("switched off")));
                }
                if (anySignedOut() && connected) {
                    fail(QStringLiteral("step %1: the domain is connected while a Space is signed out").arg(step));
                }
                if (anySignedOut() && !signOutOpen) {
                    fail(QStringLiteral("step %1: a Space is signed out and the domain was not disconnected for it").arg(step));
                }
                if (!off && !connected && !signOutOpen) {
                    fail(QStringLiteral("step %1: the domain is disconnected and no sign-out disconnection is open").arg(step));
                }
                // (testSignOutAfterTheDetachedSignedOutSpace, testSignedOutSpaceDetachedAndAttachedAgain)
                if (signOutOpen && connected) {
                    fail(QStringLiteral("step %1: the sign-out disconnection is open and the domain is connected").arg(step));
                }
                // while a Space is attached the sign-out disconnection ends with the last signed-out Space
                if (signOutOpen && !anySignedOut() && !attached.isEmpty()) {
                    fail(QStringLiteral("step %1: the sign-out disconnection is open and no Space is signed out").arg(step));
                }
                // whatever came before: the account is reachable and nobody is signed out, so the domain is back
                if (backOnline && !off && !connected) {
                    fail(QStringLiteral("step %1: every Space is reachable and the domain is still disconnected").arg(step));
                }
                if (controller->isUserDisabled() != off) {
                    fail(QStringLiteral("step %1: isUserDisabled() is %2").arg(step).arg(controller->isUserDisabled()));
                }
            }

            // --- the Spaces scan once, and only when owed
            if (checkScans) {
                for (auto it = snapshot.cbegin(); it != snapshot.cend(); ++it) {
                    FakeSpaceService *current = attached.contains(it.key()) ? service(it.key()) : nullptr;
                    if (current != it->service || static_cast<int>(current->calls.count(QStringLiteral("start"))) != it->starts) {
                        continue; // detached, replaced, or started in this step (its start scans too)
                    }
                    if (current->scans - it->scans != expectedScansEach) {
                        fail(QStringLiteral("step %1: %2 scanned %3 times, expected %4").arg(step).arg(it.key()).arg(current->scans - it->scans).arg(expectedScansEach));
                    }
                }
            }
            // --- what the Folder is told
            if (sorted(emitted) != sorted(expectedEmitted)) {
                fail(QStringLiteral("step %1: reported [%2], expected [%3]").arg(step).arg(describe(sorted(emitted)), describe(sorted(expectedEmitted))));
            }
        }
        if (!problem.isEmpty()) {
            const QStringList tail = trace.mid(std::max<qsizetype>(0, trace.size() - (qEnvironmentVariableIntValue("OCFP_MODEL_TRACE") > 0 ? qEnvironmentVariableIntValue("OCFP_MODEL_TRACE") : 14)));
            const QStringList heardLast = _host ? connectionCalls(_host->calls).mid(std::max<qsizetype>(0, connectionCalls(_host->calls).size() - 8)) : QStringList();
            QFAIL(qPrintable(context + QStringLiteral(": ") + problem + QStringLiteral("\n  ") + tail.join(QStringLiteral("\n  ")) + QStringLiteral("\n  host: ")
                + heardLast.join(QStringLiteral(" | "))));
        }
        processDeferredDeletes();
    }

    void runInterruptedStartSequence(quint32 seed)
    {
        using HS = Vfs::HostState;
        using BS = Vfs::BackendState;
        QRandomGenerator rng(seed);
        const QString context = QStringLiteral("seed %1").arg(seed);
        const QStringList spaces = {QStringLiteral("space-a"), QStringLiteral("space-b")};
        for (const auto &id : spaces) {
            _serviceConfigs[id].deferStart = true;
            _serviceConfigs[id].endStartWhenLeavingOnline = true;
        }
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        _host = nullptr;
        DomainController *controller = DomainController::forAccount(account);
        const auto retryInterval = std::chrono::milliseconds(3);
        controller->setStartRetryInterval(retryInterval);
        using Report = std::pair<QString, std::pair<BS, QString>>;
        QList<Report> reports;
        connect(controller, &DomainController::spaceStateChanged, this,
            [&reports](const QString &spaceId, Vfs::BackendState state, const QString &message) { reports.append({spaceId, {state, message}}); });

        // --- the model
        struct SpaceModel
        {
            HS host = HS::Online;
            bool starting = false;
            bool started = false;
            bool failed = false;
            int starts = 0;
        };
        QHash<QString, SpaceModel> model;
        bool timerArmed = false;
        QList<Report> expected;
        QStringList trace;
        QString problem;
        const auto fail = [&](const QString &what) {
            if (problem.isEmpty()) {
                problem = what;
            }
        };
        const auto tryStart = [&](const QString &id) {
            SpaceModel &m = model[id];
            if (m.host == HS::Online && !m.started && !m.starting) {
                m.starting = true;
                ++m.starts;
            }
        };
        const auto startsMatch = [&] {
            return std::all_of(spaces.cbegin(), spaces.cend(), [&](const QString &other) { return service(other)->calls.count(QStringLiteral("start")) == model[other].starts; });
        };
        const auto describe = [](const QList<Report> &list) {
            QStringList parts;
            for (const auto &[id, report] : list) {
                parts.append(QStringLiteral("%1=%2(%3)").arg(id).arg(static_cast<int>(report.first)).arg(report.second));
            }
            return parts.join(QLatin1Char(' '));
        };

        for (const auto &id : spaces) {
            model[id] = {};
            QVERIFY(attach(controller, account, id, id)->ok());
            tryStart(id);
        }

        const HS hostStates[] = {HS::Online, HS::Online, HS::Offline, HS::SignedOut, HS::Paused};
        for (int step = 0; step < 60 && problem.isEmpty(); ++step) {
            reports.clear();
            expected.clear();
            const int dice = rng.bounded(100);
            const QString id = spaces.at(rng.bounded(spaces.size()));
            SpaceModel &m = model[id];
            if (dice < 40) {
                const HS state = hostStates[rng.bounded(5)];
                trace.append(QStringLiteral("%1: %2 host state %3").arg(step).arg(id).arg(static_cast<int>(state)));
                const bool changed = state != m.host;
                m.host = state;
                if (state != HS::Online) {
                    // the service ends what is in flight: not a failure, nothing reported
                    m.starting = false;
                } else if (changed) {
                    tryStart(id);
                }
                controller->setHostState(id, state);
            } else if (dice < 62) {
                // a pending start ends well
                if (!m.starting) {
                    trace.append(QStringLiteral("%1: %2 (no start to finish)").arg(step).arg(id));
                    continue;
                }
                trace.append(QStringLiteral("%1: %2 start succeeds").arg(step).arg(id));
                m.starting = false;
                m.started = true;
                if (std::exchange(m.failed, false)) {
                    expected.append({id, {BS::Idle, QString()}});
                }
                service(id)->config.startError = {};
                service(id)->finishStart();
            } else if (dice < 80) {
                // a genuine failure, while Online
                if (!m.starting) {
                    trace.append(QStringLiteral("%1: %2 (no start to fail)").arg(step).arg(id));
                    continue;
                }
                const ErrorCode codes[] = {ErrorCode::ServerUnreachable, ErrorCode::NotAuthenticated, ErrorCode::CannotSynchronize};
                const ErrorCode code = codes[rng.bounded(3)];
                trace.append(QStringLiteral("%1: %2 start fails with %3 while Online").arg(step).arg(id).arg(static_cast<int>(code)));
                m.starting = false;
                m.failed = true;
                timerArmed = true;
                expected.append({id, {code == ErrorCode::CannotSynchronize ? BS::Error : BS::Offline, QStringLiteral("it failed at step %1").arg(step)}});
                service(id)->config.startError = {code, QStringLiteral("it failed at step %1").arg(step), {}};
                service(id)->finishStart();
            } else {
                // the retry timer runs out: every failed Space that is Online starts again
                trace.append(QStringLiteral("%1: wait for the retry timer%2").arg(step).arg(timerArmed ? QString() : QStringLiteral(" (not armed)")));
                if (timerArmed) {
                    timerArmed = false;
                    for (const auto &other : spaces) {
                        if (model[other].failed && !model[other].starting) {
                            tryStart(other);
                        }
                    }
                    QTest::qWaitFor(startsMatch, 2000);
                } else {
                    // nothing is to start: the timer is not running (and a start nobody asked for would show)
                    QTest::qWait(10);
                }
            }

            // a retry that failed again re-arms the timer (within the timer's own run, not in a step of the model): the failed
            // starts the timer runs are finished by later steps of the model like any other start
            for (const auto &other : spaces) {
                const SpaceModel &om = model[other];
                const auto *svc = service(other);
                if (static_cast<int>(svc->calls.count(QStringLiteral("start"))) != om.starts) {
                    fail(QStringLiteral("step %1: %2 was started %3 times, expected %4").arg(step).arg(other).arg(svc->calls.count(QStringLiteral("start"))).arg(om.starts));
                }
                if (svc->pendingStart && !om.starting) {
                    fail(QStringLiteral("step %1: %2 has a start under way, the model has none").arg(step).arg(other));
                }
                if (!svc->pendingStart && om.starting) {
                    fail(QStringLiteral("step %1: %2 has no start under way, the model has one").arg(step).arg(other));
                }
            }
            if (reports != expected) {
                fail(QStringLiteral("step %1: reported [%2], expected [%3]").arg(step).arg(describe(reports), describe(expected)));
            }
        }
        if (!problem.isEmpty()) {
            QFAIL(qPrintable(context + QStringLiteral(": ") + problem + QStringLiteral("\n  ") + trace.mid(std::max<qsizetype>(0, trace.size() - 14)).join(QStringLiteral("\n  "))));
        }
        // every Space that is Online ends up started, by the next Online or by the retry timer
        for (const auto &id : spaces) {
            SpaceModel &m = model[id];
            if (m.host != HS::Online) {
                controller->setHostState(id, HS::Online);
                m.host = HS::Online;
                tryStart(id);
            }
        }
        for (int round = 0; round < 8; ++round) {
            bool any = false;
            for (const auto &id : spaces) {
                if (model[id].starting) {
                    any = true;
                    model[id].starting = false;
                    model[id].started = true;
                    model[id].failed = false;
                    service(id)->config.startError = {};
                    service(id)->finishStart();
                }
            }
            if (timerArmed) {
                // a failed Space is started by the timer
                any = true;
                timerArmed = false;
                for (const auto &id : spaces) {
                    if (model[id].failed && !model[id].starting) {
                        tryStart(id);
                    }
                }
                QTest::qWaitFor(startsMatch, 2000);
            }
            if (!any) {
                break;
            }
        }
        for (const auto &id : spaces) {
            QVERIFY2(model[id].started, qPrintable(context + QStringLiteral(": ") + id + QStringLiteral(" is not started at the end")));
            QVERIFY2(service(id)->calls.count(QStringLiteral("start")) >= 1, qPrintable(context));
        }
        processDeferredDeletes();
    }

    /// Releases a random deferred host completion; false when there is none.
    bool releaseRandom(const QList<QPointer<FakeHost>> &hosts, QRandomGenerator &rng)
    {
        QList<FakeHost *> candidates;
        for (const auto &host : hosts) {
            if (host && !host->pending.isEmpty()) {
                candidates.append(host);
            }
        }
        if (candidates.isEmpty()) {
            return false;
        }
        FakeHost *host = candidates.at(rng.bounded(candidates.size()));
        const int index = rng.bounded(host->pending.size());
        const auto completion = host->pending.takeAt(index);
        host->pendingKinds.removeAt(index);
        completion();
        return true;
    }

    /// Completes a random deferred start(); false when there is none.
    bool finishRandomStart(QRandomGenerator &rng)
    {
        QList<FakeSpaceService *> candidates;
        for (const auto &spaceService : std::as_const(_services)) {
            if (spaceService && spaceService->pendingStart) {
                candidates.append(spaceService);
            }
        }
        if (candidates.isEmpty()) {
            return false;
        }
        candidates.at(rng.bounded(candidates.size()))->finishStart();
        return true;
    }
};

QTEST_GUILESS_MAIN(TestDomainController)
#include "testdomaincontroller.moc"
