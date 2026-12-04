// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

/*
 * Removing Spaces from the File Provider domain, end to end (W5-A): DomainController with the real SpaceBackend (against the account's
 * FakeAM) and a loopback host whose barrier, domain removal and domain setup the test controls, as the system does.
 *
 * testModelBasedSpaceRemoval plays random lifecycles (attach, remove one Space, remove all, quit and relaunch, a host or the server
 * going offline, barriers passing, failing, hanging, a domain removal failing, local edits of every kind) and checks after every
 * step what must hold whatever happened:
 *
 *  - no unsynced local edit is lost: when a Space's rows go, every edit made below it was acknowledged by the barrier (and, since the
 *    host plays the extension, really uploaded) or kept by a removal with PreserveDirtyUserData. The host's barrier does not wait for
 *    what the backend never had (a package, a link, an excluded name): only the whole-domain removal keeps those.
 *  - a Space is drained (a barrier is set) only when none of the reasons for removing the domain holds, and the domain goes only for a
 *    reason, at most once per removal episode (the time from the first removal until none is left).
 *  - every removal ends: its rows are gone, it is not listed, the domain is gone when no Space remains and the controller retired.
 *  - the Spaces that stay keep working, preserved locations are recorded once each.
 *
 * What the extension and the system do is played by ModelHost: pending edits are files in the Space's local folder; a barrier that
 * succeeds uploads them through the controller (createItem), as the extension would, and then completes.
 *
 * FP_REMOVAL_MODEL_SEEDS=200 runs the seeds 1..200 instead of the default ones, FP_REMOVAL_MODEL_STEPS=80 sets the length,
 * FP_REMOVAL_MODEL_TRACE=1 prints what each run did. A seed repeats the choices, not always the interleaving (real timers: the drain
 * timeout, the start retry).
 */

#include "domaincontroller.h"
#include "fileproviderhost_loopback.h"
#include "fptypes.h"
#include "itemconversion.h"
#include "itemstore.h"
#include "spacebackend.h"

#include "common/fileproviderpreserveddata.h"
#include "configfile.h"

#include "testutils/syncenginetestutils.h"
#include "testutils/testutils.h"

#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRandomGenerator>
#include <QTemporaryDir>
#include <QtTest>

#include <fcntl.h>
#include <unistd.h>

#include <chrono>
#include <memory>
#include <optional>

using namespace OCC;
using namespace OCC::FileProvider;
using namespace std::chrono_literals;

namespace {

/// The entries of a Space's local folder the controller looks at before it drains the Space (setLocalCheckLimit()).
constexpr int localLimit = 8;
constexpr int drainTimeoutMs = 60;
const QStringList spaceNames = {QStringLiteral("S0"), QStringLiteral("S1"), QStringLiteral("S2"), QStringLiteral("S3")};

FakeAM *fakeAm(Account *account)
{
    return static_cast<FakeAM *>(account->accessManager());
}

bool isOpen(int fd)
{
    return ::fcntl(fd, F_GETFD) != -1;
}

void processDeferredDeletes()
{
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
}

QString itemsDbPath(Account *account)
{
    return accountDataDir(account->uuid()) + QStringLiteral("items.db");
}

QString removingKey(Account *account)
{
    return QStringLiteral("FileProvider/%1/removingSpaces").arg(account->uuid().toString(QUuid::WithoutBraces));
}

/// An unsynced local change, as the system knows it.
struct Edit
{
    QString space;
    QString name;
    QByteArray content;
    /// something the backend never had (a package, a link, an excluded name): the barrier doesn't wait for it, and can't hand it over
    bool localOnly = false;
    enum State { Pending, Acked, Preserved } state = Pending;
};

/** The File Provider host of one domain, as the system behaves: the barrier, the domain removal and the domain setup complete when the
 * test says so, with the outcome it says. Everything else is the loopback host's.
 */
class ModelHost : public LoopbackFileProviderHost
{
    Q_OBJECT

public:
    struct Op
    {
        enum Kind { Barrier, Remove, Add } kind = Barrier;
        QString rootId;
        QString displayName;
        std::function<void(const QString &)> done;
        std::function<void(const QString &, const QString &)> removed;
        QElapsedTimer age;
    };

    using LoopbackFileProviderHost::LoopbackFileProviderHost;

    void addDomain(const QString &displayName, std::function<void(const QString &error)> completion) override
    {
        if (immediate) {
            LoopbackFileProviderHost::addDomain(displayName, std::move(completion));
            return;
        }
        Op op;
        op.kind = Op::Add;
        op.displayName = displayName;
        op.done = std::move(completion);
        op.age.start();
        ops.append(std::move(op));
        if (onOp) {
            onOp(ops.last());
        }
    }

    void removeDomain(RemovalMode mode, std::function<void(const QString &error, const QString &preservedPath)> completion) override
    {
        if (immediate) {
            removalModes.append(mode);
            LoopbackFileProviderHost::removeDomain(mode, std::move(completion));
            return;
        }
        Op op;
        op.kind = Op::Remove;
        op.removed = std::move(completion);
        op.age.start();
        ops.append(std::move(op));
        if (onOp) {
            onOp(ops.last());
        }
    }

    void waitForChangesBelow(const QString &id, std::function<void(const QString &error)> completion) override
    {
        if (immediate) {
            barriers.append(id);
            completion({});
            return;
        }
        Op op;
        op.kind = Op::Barrier;
        op.rootId = id;
        op.done = std::move(completion);
        op.age.start();
        ops.append(std::move(op));
        if (onOp) {
            onOp(ops.last());
        }
    }

    void signalEnumerator(const QString &containerId) override
    {
        LoopbackFileProviderHost::signalEnumerator(containerId);
        if (onSignal) {
            onSignal();
        }
    }

    void evictItem(const QString &id, std::function<void(const Error &error)> completion) override
    {
        LoopbackFileProviderHost::evictItem(id, [](const Error &) { });
        if (deferEvictions) {
            evictions.append({id, std::move(completion)});
        } else {
            completion(failEvictions.contains(id) ? Error{ErrorCode::CannotSynchronize, QStringLiteral("refused"), {}} : Error{});
        }
    }

    // the system's side of an operation, after the test decided its outcome

    void finishAdd(const Op &op, const QString &error)
    {
        if (error.isEmpty()) {
            LoopbackFileProviderHost::addDomain(op.displayName, op.done);
        } else {
            op.done(error);
        }
    }

    void finishRemoval(const Op &op, const QString &error, const QString &preservedPath)
    {
        if (!error.isEmpty()) {
            op.removed(error, {});
            return;
        }
        LoopbackFileProviderHost::removeDomain(RemovalMode::PreserveDirtyUserData, [op, preservedPath](const QString &e, const QString &) {
            op.removed(e, preservedPath);
        });
    }

    /// the loopback host's own behaviour (everything completes at once), recording the barriers and removals
    bool immediate = false;
    QStringList barriers;
    QList<RemovalMode> removalModes;
    QList<Op> ops;
    std::function<void(const Op &)> onOp;
    std::function<void()> onSignal;
    bool deferEvictions = false;
    QSet<QString> failEvictions;
    QList<std::pair<QString, std::function<void(const Error &)>>> evictions;
};

// ---------------------------------------------------------------------------------------------------------------------------------

/// What the model knows of one Space.
struct SpaceModel
{
    /// attached (or being attached) and not removed
    bool live = false;
    bool attachPending = false;
    /// the folder is there, its attach failed
    bool attachFailed = false;
    /// its removal was asked and its rows are not gone yet
    bool removing = false;
    /// since its last removal was asked: the drain's timeout covers the local check before the barrier
    QElapsedTimer removalAsked;
    std::chrono::steady_clock::time_point removalAskedAt;
    Vfs::HostState hostState = Vfs::HostState::Online;
    /// an ExcludedFromSync reply since the controller started
    bool keptLocal = false;
    /// why the whole domain was required when the removal was asked, and what happened since
    QStringList reasons;
    QString rootId;
    /// the removal's completions (removeSpace) not yet called
    int doneExpected = 0;
    /// the names in the local folder: name -> kind
    QMap<QString, QString> local;
};

class RemovalModel : public QObject
{
    Q_OBJECT

public:
    RemovalModel(quint32 seed, int steps)
        : _seed(seed)
        , _steps(steps)
        , _rng(seed)
    {
    }

    ~RemovalModel() override
    {
        DomainController::setHostFactory({});
        DomainController::setSpaceServiceFactory({});
        DomainController::setLocalCheckDoneHook({});
    }

    QString failure() const { return _failure; }
    int knownLimits() const { return _knownLimits; }

    void run()
    {
        setup();
        // the account starts with two folders
        _step = 0;
        trace(QStringLiteral("bootstrap: S0 and S1 attach"));
        opAttachSpecific(QStringLiteral("S0"));
        opAttachSpecific(QStringLiteral("S1"));
        releaseEverything(10);
        check(QStringLiteral("after the bootstrap"));
        for (_step = 0; _step < _steps && _failure.isEmpty(); ++_step) {
            oneStep();
            settle();
            if (_failure.isEmpty()) {
                check(QStringLiteral("after step %1").arg(_step));
            }
        }
        if (_failure.isEmpty()) {
            finish();
        }
        if (!_failure.isEmpty() && qEnvironmentVariableIsSet("FP_REMOVAL_MODEL_TRACE")) {
            qWarning().noquote() << _failure << "\n" << _trace.join(QLatin1Char('\n'));
        }
    }

private:
    // --- bookkeeping ------------------------------------------------------------------------------------------------------------

    void fail(const QString &message)
    {
        if (_failure.isEmpty()) {
            _failure = QStringLiteral("seed %1, step %2: %3\nsteps so far:\n  %4").arg(_seed).arg(_step).arg(message, _trace.join(QStringLiteral("\n  ")));
        }
    }

    /// A finding that is documented, not fixed: counted, and failing only with FP_REMOVAL_MODEL_STRICT=1.
    void knownLimit(const QString &name, const QString &message)
    {
        ++_knownLimits;
        trace(QStringLiteral("KNOWN LIMIT %1: %2").arg(name, message));
        if (qEnvironmentVariableIsSet("FP_REMOVAL_MODEL_STRICT")) {
            fail(name + QStringLiteral(": ") + message);
        }
    }

    void trace(const QString &line)
    {
        _trace.append(QStringLiteral("%1: %2").arg(_step).arg(line));
        if (qEnvironmentVariableIsSet("FP_REMOVAL_MODEL_TRACE")) {
            qInfo().noquote() << QStringLiteral("seed %1 step %2: %3").arg(_seed).arg(_step).arg(line);
        }
    }

    QString name(int i) const { return spaceNames.at(i); }

    // --- the world ----------------------------------------------------------------------------------------------------------------

    void setup()
    {
        FileInfo remote;
        for (const auto &space : spaceNames) {
            remote.mkdir(space);
            remote.insert(space + QStringLiteral("/readme.txt"), quint64(10), 'R');
        }
        _accountState = createDummyAccountWithFileSupport(remote);
        _account = _accountState->account();
        _am = fakeAm(_account);
        _am->setOverride([this](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            ++_activity;
            if (_serverDown) {
                return new FakeErrorReply(op, request, _am, 503);
            }
            return nullptr;
        });
        _domainId = _account->uuid().toString(QUuid::WithoutBraces);
        _domainRoot = _testRoot.path() + QLatin1Char('/') + _domainId + QLatin1Char('/');
        DomainController::setSpaceServiceFactory({});
        DomainController::setHostFactory([this](const QString &domainId, QObject *parent) -> FileProviderHost * {
            auto *host = new ModelHost(domainId, _testRoot.path(), parent);
            host->onOp = [this](const ModelHost::Op &op) { onHostOp(op); };
            host->onSignal = [this] { onSignal(); };
            _host = host;
            return host;
        });
        for (const auto &space : spaceNames) {
            _spaces.insert(space, {});
        }
        // when each local check ended (on its worker thread): a removal its check had answered well before the drain's timeout
        // has no timeout to explain it
        DomainController::setLocalCheckDoneHook([checks = _checks](const QString &root, const QString &) {
            QMutexLocker lock(&checks->mutex);
            checks->doneAt.insert(root, std::chrono::steady_clock::now());
        });
    }

    /// The local check of the Space's current removal ended long enough before the drain's timeout for its answer to count.
    bool checkAnsweredInTime(const QString &space) const
    {
        QMutexLocker lock(&_checks->mutex);
        const auto done = _checks->doneAt.constFind(folderOf(space));
        if (done == _checks->doneAt.cend()) {
            return false;
        }
        const auto askedAt = _spaces.value(space).removalAskedAt;
        return *done >= askedAt && *done - askedAt < std::chrono::milliseconds(drainTimeoutMs - 20);
    }

    DomainController *controller()
    {
        auto *c = DomainController::forAccount(_account);
        if (c != _configured) {
            _configured = c;
            c->setDrainTimeout(std::chrono::milliseconds(drainTimeoutMs));
            c->setStartRetryInterval(20ms);
            c->setLocalCheckLimit(localLimit);
            connect(c, &DomainController::userDataPreserved, this, [this](const QString &path) { _signalledPaths.append(path); });
        }
        return c;
    }

    bool controllerOpen() const { return _controllerRunning && _configured; }

    /// Lets the event loop run until nothing happens any more (the fake network answers on its own).
    void settle()
    {
        int quiet = 0;
        for (int round = 0; round < 600 && quiet < 4; ++round) {
            const int before = _activity;
            QTest::qWait(2);
            for (int i = 0; i < 5; ++i) {
                QCoreApplication::processEvents();
            }
            quiet = before == _activity ? quiet + 1 : 0;
        }
    }

    // --- local folders and edits --------------------------------------------------------------------------------------------------

    QString folderOf(const QString &space) const { return _domainRoot + space + QLatin1Char('/'); }

    bool writeLocal(const QString &space, const QString &name, const QByteArray &content)
    {
        QDir().mkpath(folderOf(space));
        QFile file(folderOf(space) + name);
        return file.open(QIODevice::WriteOnly) && file.write(content) == content.size();
    }

    /// Whether the controller must find something in the Space's local folder that only this computer has (its check, from metadata).
    QString localOnlyReason(const QString &space) const
    {
        const auto &local = _spaces.value(space).local;
        int entries = 0;
        for (auto it = local.cbegin(); it != local.cend(); ++it) {
            ++entries;
            if (it.value() == QLatin1String("package") || it.value() == QLatin1String("link") || it.value() == QLatin1String("excluded")) {
                return it.value() + QLatin1Char(' ') + it.key();
            }
        }
        if (entries > localLimit) {
            return QStringLiteral("more than %1 entries").arg(localLimit);
        }
        return {};
    }

    void addEdit(const QString &space, const QString &name, const QByteArray &content, bool localOnly)
    {
        _edits.append({space, name, content, localOnly, Edit::Pending});
    }

    /// Whether a local change can be made in the Space now: it is there, with its folder.
    bool canEdit(const QString &space) const
    {
        const auto &sp = _spaces.value(space);
        return sp.live && !sp.attachPending && !sp.attachFailed && !sp.removing && _sys.domainExists && _sys.domainReady && !hasOp(ModelHost::Op::Remove) && hasStoredRoot(space);
    }

    /// The Space's root row is stored: it is in the domain, so that the user can change something in it.
    bool hasStoredRoot(const QString &space) const
    {
        auto *store = const_cast<RemovalModel *>(this)->storeOrNull();
        const auto row = store ? store->space(space) : std::nullopt;
        return row && !row->rootItemId.isEmpty() && store->item(row->rootItemId);
    }

    bool hasOp(ModelHost::Op::Kind kind) const
    {
        if (!_host) {
            return false;
        }
        return std::any_of(_host->ops.cbegin(), _host->ops.cend(), [kind](const ModelHost::Op &op) { return op.kind == kind; });
    }

    void localEdit(const QString &space)
    {
        auto &sp = _spaces[space];
        sp.rootId = storeOrNull()->space(space)->rootItemId;
        const int n = ++_names;
        const int kind = _rng.bounded(100);
        QString what;
        if (kind < 45) {
            const QString file = QStringLiteral("edit%1.txt").arg(n);
            const QByteArray content(5 + n % 7, static_cast<char>('a' + n % 26));
            if (!writeLocal(space, file, content)) {
                return;
            }
            sp.local.insert(file, QStringLiteral("edit"));
            addEdit(space, file, content, false);
            what = QStringLiteral("edit ") + file;
        } else if (kind < 52) {
            if (!writeLocal(space, QStringLiteral(".DS_Store"), "x")) {
                return;
            }
            sp.local.insert(QStringLiteral(".DS_Store"), QStringLiteral("junk"));
            what = QStringLiteral(".DS_Store");
        } else if (kind < 64) {
            const QString pkg = QStringLiteral("Pkg%1.app").arg(n);
            QDir().mkpath(folderOf(space) + pkg + QStringLiteral("/Contents"));
            sp.local.insert(pkg, QStringLiteral("package"));
            addEdit(space, pkg, "pkg", true);
            what = QStringLiteral("package ") + pkg;
        } else if (kind < 76) {
            const QString link = QStringLiteral("link%1").arg(n);
            QDir().mkpath(folderOf(space));
            if (!QFile::link(folderOf(space) + QStringLiteral("readme.txt"), folderOf(space) + link)) {
                return;
            }
            sp.local.insert(link, QStringLiteral("link"));
            addEdit(space, link, "link", true);
            what = QStringLiteral("link ") + link;
        } else if (kind < 88) {
            // as the system creates a name the backend excludes: it answers ExcludedFromSync, and the item stays on this computer
            const QString file = QStringLiteral("~$tmp%1.docx").arg(n);
            if (!writeLocal(space, file, "excluded")) {
                return;
            }
            sp.local.insert(file, QStringLiteral("excluded"));
            addEdit(space, file, "excluded", true);
            const int fd = ::open(QFile::encodeName(folderOf(space) + file).constData(), O_RDONLY);
            Item item;
            item.id = QStringLiteral("template-") + file;
            item.parentId = sp.rootId;
            item.name = file;
            Error result;
            bool called = false;
            controller()->createItem(item, ItemField::Filename | ItemField::ParentItemIdentifier | ItemField::Contents, fd, 0, QStringLiteral("x%1").arg(n),
                [&](const Error &e, const Item &, quint64, bool) {
                    called = true;
                    result = e;
                });
            QTRY_VERIFY_WITH_TIMEOUT(called, 10000);
            if (result.code == ErrorCode::ExcludedFromSync) {
                sp.keptLocal = true;
            } else if (result.code == ErrorCode::ServerUnreachable || result.code == ErrorCode::NotAuthenticated) {
                // the Space isn't started: the system asks again later, the controller doesn't know yet
            } else {
                fail(QStringLiteral("createItem of the excluded name %1 answered %2, not ExcludedFromSync").arg(file).arg(static_cast<int>(result.code)));
            }
            what = QStringLiteral("excluded ") + file;
        } else {
            // enough plain files to be too many to check
            what = QStringLiteral("bulk");
            for (int i = 0; i < localLimit + 1; ++i) {
                const QString file = QStringLiteral("bulk%1-%2.txt").arg(n).arg(i);
                const QByteArray content(3, static_cast<char>('A' + i));
                if (!writeLocal(space, file, content)) {
                    return;
                }
                sp.local.insert(file, QStringLiteral("edit"));
                addEdit(space, file, content, false);
            }
        }
        trace(QStringLiteral("local change in %1: %2").arg(space, what));
    }

    // --- what the controller asks of the host ----------------------------------------------------------------------------------

    /// The controller counts the Space as one that stays: its attach is in flight or done, or its rows are stored (a failed attach
    /// that stored nothing is no Space to it).
    bool controllerHolds(const QString &space) const
    {
        const auto &sp = _spaces.value(space);
        if (!sp.live) {
            return false;
        }
        if (!sp.attachFailed || sp.attachPending) {
            return true;
        }
        auto *store = const_cast<RemovalModel *>(this)->storeOrNull();
        return store && store->space(space);
    }

    QStringList reasonsFor(const QString &space, bool forDrain) const
    {
        QStringList reasons;
        bool others = false;
        for (auto it = _spaces.cbegin(); it != _spaces.cend(); ++it) {
            if (it.key() != space && it.value().live && controllerHolds(it.key())) {
                others = true;
                if (it.value().hostState == Vfs::HostState::Offline || it.value().hostState == Vfs::HostState::SignedOut) {
                    reasons << QStringLiteral("%1 is not reachable").arg(it.key());
                }
            }
        }
        if (!others) {
            reasons << QStringLiteral("no other Space stays");
        }
        if (!_sys.domainReady) {
            reasons << QStringLiteral("the domain is not set up");
        }
        const QString local = localOnlyReason(space);
        if (!local.isEmpty()) {
            reasons << QStringLiteral("local only: ") + local;
        }
        if (_spaces.value(space).keptLocal) {
            reasons << QStringLiteral("an ExcludedFromSync reply");
        }
        if (!forDrain && _serverDown) {
            // not known to the controller; a drain starting meanwhile fails at its start
            reasons << QStringLiteral("the server is down");
        }
        return reasons;
    }

    void onHostOp(const ModelHost::Op &op)
    {
        ++_activity;
        switch (op.kind) {
        case ModelHost::Op::Add:
            trace(QStringLiteral("host: addDomain asked"));
            break;
        case ModelHost::Op::Remove:
            trace(QStringLiteral("host: removeDomain asked"));
            explainRemoval();
            break;
        case ModelHost::Op::Barrier: {
            const QString space = spaceOfRoot(op.rootId);
            trace(QStringLiteral("host: barrier set on %1 (%2)").arg(op.rootId, space));
            if (space.isEmpty()) {
                fail(QStringLiteral("a barrier was set on %1, which is no Space's root").arg(op.rootId));
                break;
            }
            if (!_spaces.value(space).removing) {
                fail(QStringLiteral("a barrier was set on %1, whose removal was not asked").arg(space));
            }
            const auto reasons = reasonsFor(space, /*forDrain=*/true);
            if (!reasons.isEmpty()) {
                fail(QStringLiteral("%1 was drained although the whole domain was required: %2").arg(space, reasons.join(QStringLiteral("; "))));
            }
            break;
        }
        }
    }

    /// The domain is being removed: for a reason?
    void explainRemoval()
    {
        ++_sys.removalAttempts;
        bool explained = _sys.failedRemovals > 0;
        for (auto it = _spaces.cbegin(); it != _spaces.cend() && !explained; ++it) {
            if (!it.value().removing) {
                continue;
            }
            explained = !it.value().reasons.isEmpty() || !reasonsFor(it.key(), false).isEmpty();
            if (!explained && _host) {
                // its barrier failed or timed out
                bool barrier = false;
                for (const auto &op : std::as_const(_host->ops)) {
                    barrier = barrier || (op.kind == ModelHost::Op::Barrier && spaceOfRoot(op.rootId) == it.key());
                    explained = explained || (op.kind == ModelHost::Op::Barrier && spaceOfRoot(op.rootId) == it.key() && op.age.elapsed() >= drainTimeoutMs - 20);
                }
                // its local folder was still being checked (a worker thread) when the drain's timeout ran out
                explained = explained
                    || (!barrier && it.value().removalAsked.isValid() && it.value().removalAsked.elapsed() >= drainTimeoutMs - 20
                        && !checkAnsweredInTime(it.key()));
            }
        }
        if (!explained) {
            QStringList removing;
            for (auto it = _spaces.cbegin(); it != _spaces.cend(); ++it) {
                if (it.value().removing) {
                    removing << it.key();
                }
            }
            fail(QStringLiteral("the domain is removed for no reason (removing: %1)").arg(removing.join(QLatin1Char(','))));
        }
    }

    QString spaceOfRoot(const QString &rootId) const
    {
        for (auto it = _spaces.cbegin(); it != _spaces.cend(); ++it) {
            if (!rootId.isEmpty() && it.value().rootId == rootId) {
                return it.key();
            }
        }
        return {};
    }

    void onSignal()
    {
        ++_activity;
        // rows go with a signal in the drain: nothing unacknowledged may be below them
        checkNoLoss(QStringLiteral("working set signalled"));
    }

    /// An edit of a Space whose rows are gone is acknowledged or preserved, never pending.
    void checkNoLoss(const QString &when)
    {
        auto *store = storeOrNull();
        if (!store) {
            return;
        }
        for (const auto &edit : std::as_const(_edits)) {
            if (edit.state != Edit::Pending) {
                continue;
            }
            const auto &sp = _spaces.value(edit.space);
            if (sp.live || sp.attachPending) {
                continue;
            }
            if (!store->space(edit.space)) {
                fail(QStringLiteral("%1: the unsynced edit %2 of %3 was lost: its Space's rows are gone, the barrier didn't acknowledge it and no preserving "
                                    "removal kept it")
                         .arg(when, edit.name, edit.space));
                return;
            }
        }
    }

    ItemStore *storeOrNull()
    {
        if (!_controllerRunning || !_storeOpened || !_configured || !QFileInfo::exists(itemsDbPath(_account))) {
            return nullptr;
        }
        return _configured->store();
    }

    // --- the steps --------------------------------------------------------------------------------------------------------------

    QStringList namesWhere(const std::function<bool(const QString &, const SpaceModel &)> &predicate) const
    {
        QStringList out;
        for (auto it = _spaces.cbegin(); it != _spaces.cend(); ++it) {
            if (predicate(it.key(), it.value())) {
                out << it.key();
            }
        }
        return out;
    }

    QString pick(const QStringList &names) { return names.isEmpty() ? QString() : names.at(_rng.bounded(names.size())); }

    void oneStep()
    {
        const int dice = _rng.bounded(100);
        if (dice < 11) {
            opAttach();
        } else if (dice < 24) {
            opRemove(1);
        } else if (dice < 27) {
            opRemove(2);
        } else if (dice < 30) {
            opRemoveAll();
        } else if (dice < 34) {
            opQuitAndRelaunch();
        } else if (dice < 40) {
            opHostState();
        } else if (dice < 44) {
            opServer();
        } else if (dice < 58) {
            opBarrier();
        } else if (dice < 66) {
            opRemoval();
        } else if (dice < 72) {
            opAdd();
        } else if (dice < 78) {
            opTime();
        } else if (dice < 94) {
            opLocalEdit();
        } else {
            opLateEdit();
        }
    }

    /// Folder::start(): the Space attaches; when that fails the folder stays (the next launch tries again).
    void attachCall(const QString &space)
    {
        auto &sp = _spaces[space];
        sp.live = true;
        sp.attachPending = true;
        sp.attachFailed = false;
        VfsSetupParams params(_account, Utility::concatUrlPath(_account->davUrl(), space), nullptr);
        params.spaceId = space;
        params.folderDisplayName = space;
        _controllerRunning = true;
        _storeOpened = true;
        controller()->attachSpace(params, [this, space](const QString &error, const QString &) {
            ++_activity;
            auto &sp = _spaces[space];
            sp.attachPending = false;
            if (!error.isEmpty()) {
                sp.attachFailed = true;
                trace(QStringLiteral("attach of %1 failed: %2").arg(space, error));
            }
        });
    }

    void opAttach()
    {
        const auto candidates = namesWhere([this](const QString &, const SpaceModel &sp) {
            // also while a domain removal for it is outstanding (W5-A review 3): whatever that ends with, the Space stays
            return !sp.live || (sp.attachFailed && !sp.attachPending);
        });
        const QString space = pick(candidates);
        if (space.isEmpty()) {
            return;
        }
        checkNoLoss(QStringLiteral("before attaching %1").arg(space));
        auto &sp = _spaces[space];
        trace(QStringLiteral("attach %1 (removing: %2)").arg(space).arg(sp.removing));
        sp.removing = false;
        sp.reasons.clear();
        sp.hostState = Vfs::HostState::Online;
        attachCall(space);
    }

    void opRemove(int count)
    {
        for (int i = 0; i < count; ++i) {
            const auto candidates = namesWhere([](const QString &, const SpaceModel &sp) { return sp.live && !sp.attachPending; });
            const QString space = pick(candidates);
            if (space.isEmpty()) {
                return;
            }
            removeSpace(space);
        }
    }

    void opRemoveAll()
    {
        // the account is removed, or the folders switch to classic: every folder goes, one after the other
        trace(QStringLiteral("remove every Space"));
        auto candidates = namesWhere([](const QString &, const SpaceModel &sp) { return sp.live && !sp.attachPending; });
        while (!candidates.isEmpty()) {
            const QString space = candidates.takeAt(_rng.bounded(candidates.size()));
            removeSpace(space);
        }
    }

    void removeSpace(const QString &space)
    {
        auto &sp = _spaces[space];
        sp.reasons = reasonsFor(space, /*forDrain=*/false);
        trace(QStringLiteral("remove %1 (reasons for the whole domain: %2)").arg(space, sp.reasons.join(QStringLiteral("; "))));
        // Folder::wipeForRemoval(): stop(), then unregisterFolder()
        sp.live = false;
        sp.removing = true;
        sp.removalAsked.start();
        sp.removalAskedAt = std::chrono::steady_clock::now();
        ++sp.doneExpected;
        controller()->detachSpace(space);
        controller()->removeSpace(space, [this, space] {
            ++_activity;
            auto &sp = _spaces[space];
            --sp.doneExpected;
            if (sp.doneExpected < 0) {
                fail(QStringLiteral("the completion of the removal of %1 ran more than once").arg(space));
                sp.doneExpected = 0;
            }
        });
    }

    void opHostState()
    {
        const QString space = pick(namesWhere([](const QString &, const SpaceModel &sp) { return sp.live && !sp.attachPending && !sp.attachFailed; }));
        if (space.isEmpty()) {
            return;
        }
        auto &sp = _spaces[space];
        const int dice = _rng.bounded(3);
        sp.hostState = dice == 0 ? Vfs::HostState::Offline : dice == 1 ? Vfs::HostState::Online : Vfs::HostState::SignedOut;
        trace(QStringLiteral("host state of %1: %2").arg(space).arg(static_cast<int>(sp.hostState)));
        if (sp.hostState != Vfs::HostState::Online) {
            markUnreachable();
        }
        controller()->setHostState(space, sp.hostState);
    }

    void markUnreachable()
    {
        for (auto &sp : _spaces) {
            if (sp.removing) {
                sp.reasons << QStringLiteral("the server could not be reached meanwhile");
            }
        }
    }

    void opServer()
    {
        _serverDown = !_serverDown;
        trace(QStringLiteral("server %1").arg(_serverDown ? QStringLiteral("down") : QStringLiteral("up")));
        if (_serverDown) {
            markUnreachable();
        }
    }

    void opTime()
    {
        trace(QStringLiteral("time passes"));
        QTest::qWait(drainTimeoutMs + 40);
    }

    void opLocalEdit()
    {
        const QString space = pick(namesWhere([this](const QString &name, const SpaceModel &) { return canEdit(name); }));
        if (!space.isEmpty()) {
            localEdit(space);
        }
    }

    void opAdd()
    {
        if (!_host) {
            return;
        }
        for (int i = 0; i < _host->ops.size(); ++i) {
            if (_host->ops.at(i).kind == ModelHost::Op::Add) {
                const bool ok = _rng.bounded(100) < 75;
                const auto op = _host->ops.takeAt(i);
                trace(QStringLiteral("host: addDomain %1").arg(ok ? QStringLiteral("succeeds") : QStringLiteral("fails")));
                if (ok) {
                    _sys.domainExists = true;
                    _sys.domainReady = true;
                }
                _host->finishAdd(op, ok ? QString() : QStringLiteral("refused"));
                return;
            }
        }
    }

    /// The system removes the domain (or fails to): what it keeps goes to a location it reports.
    void opRemoval()
    {
        if (!_host) {
            return;
        }
        for (int i = 0; i < _host->ops.size(); ++i) {
            if (_host->ops.at(i).kind == ModelHost::Op::Remove) {
                const bool ok = _rng.bounded(100) < 70;
                finishRemoval(i, ok);
                return;
            }
        }
    }

    void finishRemoval(int index, bool ok)
    {
        const auto op = _host->ops.takeAt(index);
        if (!ok) {
            trace(QStringLiteral("host: removeDomain fails"));
            ++_sys.failedRemovals;
            _host->finishRemoval(op, QStringLiteral("busy"), {});
            return;
        }
        QString path;
        for (auto &edit : _edits) {
            if (edit.state == Edit::Pending) {
                edit.state = Edit::Preserved;
                if (path.isEmpty()) {
                    path = QStringLiteral("/preserved/%1").arg(++_sys.paths);
                }
            }
        }
        trace(QStringLiteral("host: removeDomain succeeds (preserved: %1)").arg(path.isEmpty() ? QStringLiteral("nothing") : path));
        if (++_sys.episodeRemovals > 1) {
            fail(QStringLiteral("the domain was removed %1 times in one removal episode").arg(_sys.episodeRemovals));
        }
        ++_sys.removals;
        _sys.domainExists = false;
        _sys.domainReady = false;
        for (auto &sp : _spaces) {
            // keptLocal stays: the controller remembers an ExcludedFromSync reply until the app quits
            sp.local.clear();
        }
        if (!path.isEmpty()) {
            _sys.reportedPaths.append(path);
        }
        _host->finishRemoval(op, {}, path);
    }

    /** The extension hands the changes below a Space root to the backend (createItem), as the barrier waits for. Local-only items it can't
     * hand over, and the barrier doesn't wait for them either. Returns the error the barrier completes with.
     */
    QString handOver(const QString &rootId)
    {
        const QString space = spaceOfRoot(rootId);
        QString barrierError;
        for (auto &edit : _edits) {
            if (edit.space != space || edit.state != Edit::Pending || edit.localOnly) {
                continue;
            }
            const int fd = ::open(QFile::encodeName(folderOf(space) + edit.name).constData(), O_RDONLY);
            if (fd < 0) {
                // the folder is gone (the domain was removed): nothing to hand over
                continue;
            }
            Item item;
            item.id = QStringLiteral("template-") + edit.name;
            item.parentId = rootId;
            item.name = edit.name;
            item.mtime = 1700000000;
            bool called = false;
            Error result;
            controller()->createItem(item, ItemField::Filename | ItemField::ParentItemIdentifier | ItemField::ContentModificationDate | ItemField::Contents, fd, 0,
                QStringLiteral("e-%1").arg(edit.name), [&](const Error &e, const Item &, quint64, bool) {
                    called = true;
                    result = e;
                });
            if (!QTest::qWaitFor([&] { return called; }, 10s)) {
                fail(QStringLiteral("the upload of %1 never completed").arg(edit.name));
                return QStringLiteral("timeout");
            }
            if (result) {
                barrierError = QStringLiteral("%1: %2").arg(edit.name, result.message);
                continue;
            }
            edit.state = Edit::Acked;
        }
        return barrierError;
    }

    void opBarrier()
    {
        if (!_host) {
            return;
        }
        QList<int> barriers;
        for (int i = 0; i < _host->ops.size(); ++i) {
            if (_host->ops.at(i).kind == ModelHost::Op::Barrier) {
                barriers << i;
            }
        }
        if (barriers.isEmpty()) {
            return;
        }
        const int index = barriers.at(_rng.bounded(barriers.size()));
        const int dice = _rng.bounded(100);
        const auto op = _host->ops.at(index);
        if (dice < 20) {
            // not yet: it hangs (until the timeout, or a later step)
            trace(QStringLiteral("host: barrier on %1 hangs").arg(op.rootId));
            return;
        }
        _host->ops.removeAt(index);
        if (dice < 35) {
            trace(QStringLiteral("host: barrier on %1 fails").arg(op.rootId));
            const QString space = spaceOfRoot(op.rootId);
            if (!space.isEmpty()) {
                _spaces[space].reasons << QStringLiteral("its barrier failed");
            }
            op.done(QStringLiteral("a change could not be applied"));
            return;
        }
        // a barrier that is long over (the drain timed out) completing with success late must be ignored
        for (int i = 0; i < 3; ++i) {
            QCoreApplication::processEvents();
        }
        if (dice < 45 && op.age.elapsed() > drainTimeoutMs + 40) {
            trace(QStringLiteral("host: barrier on %1 completes late, its changes were handed over meanwhile").arg(op.rootId));
            handOver(op.rootId);
            op.done({});
            return;
        }
        const QString error = handOver(op.rootId);
        trace(QStringLiteral("host: barrier on %1 %2").arg(op.rootId, error.isEmpty() ? QStringLiteral("passes") : QStringLiteral("fails (") + error + QLatin1Char(')')));
        if (!error.isEmpty()) {
            const QString space = spaceOfRoot(op.rootId);
            if (!space.isEmpty()) {
                _spaces[space].reasons << QStringLiteral("its barrier failed");
            }
        }
        op.done(error);
    }

    void opQuitAndRelaunch()
    {
        if (!controllerOpen()) {
            return;
        }
        trace(QStringLiteral("quit"));
        // what the system was doing when the app quit
        if (_host) {
            for (const auto &op : std::as_const(_host->ops)) {
                if (op.kind == ModelHost::Op::Remove && _rng.bounded(2) == 0) {
                    // it went through, nobody to tell: what it kept is at a location nobody recorded
                    ++_sys.unrecordedRemovals;
                    bool any = false;
                    for (auto &edit : _edits) {
                        if (edit.state == Edit::Pending) {
                            edit.state = Edit::Preserved;
                            any = true;
                        }
                    }
                    Q_UNUSED(any)
                    _sys.domainExists = false;
                    _sys.domainReady = false;
                    QDir(_domainRoot).removeRecursively();
                    for (auto &sp : _spaces) {
                        sp.local.clear();
                    }
                    trace(QStringLiteral("the system removed the domain while the app quit"));
                }
            }
        }
        for (auto &sp : _spaces) {
            sp.keptLocal = false;
            sp.attachPending = false;
        }
        // the folders stay: the attaches the quit ended are made again at the next launch
        const auto foldersBefore = namesWhere([](const QString &, const SpaceModel &sp) { return sp.live; });
        QPointer<DomainController> old = _configured;
        QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit"));
        QTest::qWait(5);
        for (auto &sp : _spaces) {
            // the completions the quit didn't run are lost with the app
            sp.doneExpected = 0;
        }
        processDeferredDeletes();
        if (old) {
            fail(QStringLiteral("the controller is still there after the quit"));
        }
        _configured = nullptr;
        _controllerRunning = false;
        _storeOpened = false;
        _host.clear();
        _sys.domainReady = false;
        // the next launch: the folders that remain attach again
        const auto live = foldersBefore;
        trace(QStringLiteral("relaunch with %1").arg(live.join(QLatin1Char(','))));
        for (const auto &space : live) {
            _spaces[space].hostState = Vfs::HostState::Online;
            attachCall(space);
        }
    }

    /** The system re-creates a file it could not delete, below a Space that is gone (a local change made after the barrier passed):
     * the item stays local with an error, never NoSuchItem (the system would delete it with its change).
     */
    void opLateEdit()
    {
        auto *store = storeOrNull();
        if (!store || !_sys.domainReady) {
            return;
        }
        const QString space = pick(namesWhere([&](const QString &, const SpaceModel &sp) { return !sp.live && !sp.removing && !sp.rootId.isEmpty(); }));
        if (space.isEmpty() || store->space(space)) {
            return;
        }
        const QString parent = _spaces.value(space).rootId;
        trace(QStringLiteral("the system re-creates a file below the removed %1").arg(space));
        QTemporaryFile file;
        if (!file.open()) {
            return;
        }
        file.write("late");
        file.flush();
        const int fd = ::open(QFile::encodeName(file.fileName()).constData(), O_RDONLY);
        Item item;
        item.id = QStringLiteral("late-item");
        item.parentId = parent;
        item.name = QStringLiteral("late.txt");
        bool called = false;
        Error result;
        controller()->createItem(item, ItemField::Filename | ItemField::ParentItemIdentifier | ItemField::Contents, fd, CreateOption::DeletionConflicted,
            QStringLiteral("late"), [&](const Error &e, const Item &, quint64, bool) {
                called = true;
                result = e;
            });
        if (!called) {
            fail(QStringLiteral("the re-created file below the removed %1 was never answered").arg(space));
        } else if (result.code != ErrorCode::CannotSynchronize) {
            fail(QStringLiteral("the re-created file below the removed %1 was answered with code %2, not CannotSynchronize: %3")
                     .arg(space)
                     .arg(static_cast<int>(result.code))
                     .arg(result.message));
        }
        if (isOpen(fd)) {
            fail(QStringLiteral("the descriptor of the re-created file was left open"));
            ::close(fd);
        }
        if (_am->currentRemoteState().find(space + QStringLiteral("/late.txt"))) {
            fail(QStringLiteral("the re-created file below the removed %1 was uploaded").arg(space));
        }
    }

    // --- the checks ----------------------------------------------------------------------------------------------------------------

    void check(const QString &when)
    {
        // learn the roots
        if (auto *store = storeOrNull()) {
            for (auto it = _spaces.begin(); it != _spaces.end(); ++it) {
                if (const auto row = store->space(it.key()); row && !row->rootItemId.isEmpty()) {
                    it->rootId = row->rootItemId;
                }
            }
        }
        checkNoLoss(when);
        auto *store = storeOrNull();
        if (!store) {
            if (_storeOpened && !QFileInfo::exists(itemsDbPath(_account))) {
                // the last Space went: no rows, no store
                for (auto &sp : _spaces) {
                    sp.removing = false;
                    sp.reasons.clear();
                }
                _sys.episodeRemovals = 0;
                _sys.failedRemovals = 0;
                checkPreserved(when);
            }
            return;
        }
        QStringList removingNow;
        for (auto it = _spaces.begin(); it != _spaces.end(); ++it) {
            const auto row = store->space(it.key());
            if (it->removing) {
                if (row) {
                    removingNow << it.key();
                    // a removal in progress survives a quit: it is recorded
                    if (!controller()->spacesBeingRemoved().contains(it.key())) {
                        fail(QStringLiteral("%1: the removal of %2 is not recorded (spacesBeingRemoved)").arg(when, it.key()));
                    }
                } else {
                    // its rows are gone: it is gone from the listing, and stays gone
                    it->removing = false;
                    it->reasons.clear();
                    trace(QStringLiteral("%1 is gone").arg(it.key()));
                }
            }
            if (!row && !it->live && !it->attachPending) {
                const auto root = it->rootId.isEmpty() ? std::optional<StoredItem>() : store->item(it->rootId);
                if (root) {
                    fail(QStringLiteral("%1: the root of the removed %2 is still stored").arg(when, it.key()));
                }
            }
        }
        // the root listing names what is stored and not being removed after a quit: a ghost is never there
        Error error;
        QList<Item> listing;
        controller()->enumerateItems(rootContainerId(), {}, [&](const Error &e, const QList<Item> &items, const QByteArray &) {
            error = e;
            listing = items;
        });
        if (!error) {
            for (const auto &item : std::as_const(listing)) {
                const QString space = item.name;
                const auto &sp = _spaces.value(space);
                if (!sp.live && !sp.attachPending && !sp.removing) {
                    fail(QStringLiteral("%1: the removed Space %2 is still in the root listing").arg(when, space));
                }
            }
        }
        if (removingNow.isEmpty()) {
            _sys.episodeRemovals = 0;
            _sys.failedRemovals = 0;
        }
        checkPreserved(when);
    }

    void checkPreserved(const QString &when)
    {
        auto settings = ConfigFile::makeQSettings();
        const auto kept = FileProviderPreservedData::list(settings, _account->uuid());
        QStringList paths;
        for (const auto &entry : kept) {
            paths << entry.path;
        }
        QStringList expected = _sys.reportedPaths;
        paths.sort();
        expected.sort();
        if (paths != expected) {
            fail(QStringLiteral("%1: the preserved locations recorded are %2, the system reported %3").arg(when, paths.join(QLatin1Char(',')), expected.join(QLatin1Char(','))));
        }
        QStringList signalled = _signalledPaths;
        signalled.sort();
        if (signalled != expected) {
            fail(QStringLiteral("%1: userDataPreserved was emitted for %2, the system reported %3").arg(when, signalled.join(QLatin1Char(',')), expected.join(QLatin1Char(','))));
        }
    }

    /// The stuck state, for a failure message.
    QString state()
    {
        QStringList parts;
        for (auto it = _spaces.cbegin(); it != _spaces.cend(); ++it) {
            parts << QStringLiteral("%1{live=%2 removing=%3 attachPending=%4 done=%5}").arg(it.key()).arg(it->live).arg(it->removing).arg(it->attachPending).arg(it->doneExpected);
        }
        QStringList ops;
        if (_host) {
            for (const auto &op : std::as_const(_host->ops)) {
                ops << (op.kind == ModelHost::Op::Barrier ? QStringLiteral("barrier") : op.kind == ModelHost::Op::Remove ? QStringLiteral("remove") : QStringLiteral("add"));
            }
        }
        return parts.join(QLatin1Char(' ')) + QStringLiteral(" host ops: [") + ops.join(QLatin1Char(',')) + QStringLiteral("] domainExists=%1 domainReady=%2").arg(_sys.domainExists).arg(_sys.domainReady);
    }

    // --- the end ---------------------------------------------------------------------------------------------------------------------

    /// Everything the system could still do, it does, successfully; until nothing is left.
    bool releaseEverything(int rounds)
    {
        for (int round = 0; round < rounds; ++round) {
            settle();
            if (!_failure.isEmpty()) {
                return false;
            }
            if (!_host || _host->ops.isEmpty()) {
                // timers (the retry of a failed start or removal) may still have something to do
                QTest::qWait(drainTimeoutMs / 2);
                settle();
                if (!_host || _host->ops.isEmpty()) {
                    return true;
                }
            }
            // the oldest first, its barrier passing, its removal succeeding
            const auto op = _host->ops.constFirst();
            _host->ops.removeFirst();
            switch (op.kind) {
            case ModelHost::Op::Add:
                trace(QStringLiteral("final: addDomain succeeds"));
                _sys.domainExists = true;
                _sys.domainReady = true;
                _host->finishAdd(op, {});
                break;
            case ModelHost::Op::Remove: {
                _host->ops.prepend(op);
                finishRemoval(0, true);
                break;
            }
            case ModelHost::Op::Barrier: {
                trace(QStringLiteral("final: barrier on %1 passes").arg(op.rootId));
                const QString error = handOver(op.rootId);
                op.done(error);
                break;
            }
            }
            check(QStringLiteral("while finishing"));
        }
        return !_host || _host->ops.isEmpty();
    }

    void heal()
    {
        _serverDown = false;
        for (const auto &space : spaceNames) {
            auto &sp = _spaces[space];
            if (sp.live && sp.hostState != Vfs::HostState::Online && _controllerRunning) {
                sp.hostState = Vfs::HostState::Online;
                controller()->setHostState(space, Vfs::HostState::Online);
            }
        }
    }

    void finish()
    {
        trace(QStringLiteral("finish: the server and the hosts are back, the system completes what it was doing"));
        heal();
        if (!releaseEverything(80)) {
            fail(QStringLiteral("the host's operations never ended: ") + state());
            return;
        }
        QTest::qWaitFor([&] {
            settle();
            return namesWhere([](const QString &, const SpaceModel &sp) { return sp.attachPending; }).isEmpty();
        }, 10s);
        check(QStringLiteral("at the end"));
        if (!_failure.isEmpty()) {
            return;
        }

        const bool anyLive = !namesWhere([](const QString &, const SpaceModel &sp) { return sp.live; }).isEmpty();
        const auto stuck = namesWhere([](const QString &, const SpaceModel &sp) { return sp.removing; });
        if (!stuck.isEmpty() && !anyLive) {
            // no folder is left to attach after the relaunch: the startup entry point finishes the removals (FolderMan calls it)
            trace(QStringLiteral("no folder left for %1: resumeOrphanedRemovals").arg(stuck.join(QLatin1Char(','))));
            _controllerRunning = true;
            _storeOpened = true;
            controller();
            if (!DomainController::resumeOrphanedRemovals(_account)) {
                fail(QStringLiteral("resumeOrphanedRemovals did nothing for %1: ").arg(stuck.join(QLatin1Char(','))) + state());
                return;
            }
            if (!QTest::qWaitFor([&] {
                    settle();
                    releaseEverything(10);
                    check(QStringLiteral("finishing the orphaned removals"));
                    return !_failure.isEmpty() || namesWhere([](const QString &, const SpaceModel &sp) { return sp.removing; }).isEmpty();
                }, 20s)) {
                fail(QStringLiteral("the orphaned removals never ended: ") + state());
            }
            if (!_failure.isEmpty()) {
                return;
            }
            processDeferredDeletes();
            if (_configured) {
                fail(QStringLiteral("the controller of the orphaned removals did not retire: ") + state());
                return;
            }
            _controllerRunning = false;
            _storeOpened = false;
            _host.clear();
            endOfLife({});
            return;
        } else if (!stuck.isEmpty()) {
            // the Spaces that stay run the resumed removals; give them time
            if (!QTest::qWaitFor([&] {
                    settle();
                    releaseEverything(10);
                    check(QStringLiteral("waiting for the removals"));
                    return !_failure.isEmpty() || namesWhere([](const QString &, const SpaceModel &sp) { return sp.removing; }).isEmpty();
                }, 20s)) {
                fail(QStringLiteral("removals never ended: ") + state());
            }
        }
        if (!_failure.isEmpty()) {
            return;
        }
        // an unreachable Space or a failed one can't be kept: the Spaces that stay work
        checkSpacesWork();
        if (!_failure.isEmpty()) {
            return;
        }
        endOfLife(stuck);
    }

    void checkSpacesWork()
    {
        for (const auto &space : spaceNames) {
            const auto &sp = _spaces.value(space);
            if (!sp.live || sp.attachPending || sp.attachFailed || !_controllerRunning) {
                continue;
            }
            const QString root = sp.rootId;
            if (root.isEmpty()) {
                fail(QStringLiteral("the live Space %1 has no root row").arg(space));
                continue;
            }
            struct Listing
            {
                bool called = false;
                Error error{ErrorCode::Unsupported, QStringLiteral("not answered"), {}};
                QList<Item> items;
            };
            std::shared_ptr<Listing> listing;
            Error error;
            const bool worked = QTest::qWaitFor([&] {
                if (!listing) {
                    listing = std::make_shared<Listing>();
                    controller()->enumerateItems(root, {}, [listing](const Error &e, const QList<Item> &items, const QByteArray &) {
                        listing->called = true;
                        listing->error = e;
                        listing->items = items;
                    });
                }
                if (!listing->called) {
                    return false;
                }
                if (listing->error) {
                    // the Space may still be starting: ask again
                    error = listing->error;
                    listing.reset();
                    return false;
                }
                return true;
            }, 10s);
            if (!worked) {
                fail(QStringLiteral("the live Space %1 does not serve its folder: code %2, \"%3\", root %4; %5").arg(space).arg(static_cast<int>(error.code)).arg(error.message, root, state()));
                continue;
            }
            const QList<Item> children = listing->items;
            bool hasReadme = false;
            for (const auto &item : std::as_const(children)) {
                hasReadme = hasReadme || item.name == QLatin1String("readme.txt");
            }
            if (!hasReadme) {
                fail(QStringLiteral("the live Space %1 lists %2 items, not its readme.txt").arg(space).arg(children.size()));
            }
        }
    }

    /// The last Spaces go: the domain goes with them, the controller retires, nothing is left behind.
    void endOfLife(const QStringList &orphaned)
    {
        QPointer<DomainController> last = _configured;
        QPointer<ModelHost> host = _host;
        if (!_controllerRunning) {
            // relaunched with no folder left: the user adds one again, which runs what was left over
            if (orphaned.isEmpty() && !_sys.domainExists && !QFileInfo::exists(itemsDbPath(_account))) {
                checkFinalData();
                return;
            }
            trace(QStringLiteral("a folder is added again and removed"));
            _spaces[QStringLiteral("S0")].live = false;
            opAttachSpecific(QStringLiteral("S0"));
            settle();
            if (!releaseEverything(40)) {
                fail(QStringLiteral("the host's operations never ended: ") + state());
                return;
            }
            last = _configured;
            host = _host;
        }
        trace(QStringLiteral("end of life: every Space goes"));
        auto live = namesWhere([](const QString &, const SpaceModel &sp) { return sp.live && !sp.attachPending; });
        if (!QTest::qWaitFor([&] { return namesWhere([](const QString &, const SpaceModel &sp) { return sp.attachPending; }).isEmpty(); }, 10s)) {
            fail(QStringLiteral("an attach never completed: ") + state());
            return;
        }
        live = namesWhere([](const QString &, const SpaceModel &sp) { return sp.live; });
        for (const auto &space : live) {
            removeSpace(space);
        }
        if (!releaseEverything(80)) {
            fail(QStringLiteral("the host's operations never ended: ") + state());
            return;
        }
        if (!QTest::qWaitFor([&] {
                settle();
                releaseEverything(10);
                check(QStringLiteral("at the end of life"));
                return !_failure.isEmpty() || namesWhere([](const QString &, const SpaceModel &sp) { return sp.removing; }).isEmpty();
            }, 20s)) {
            fail(QStringLiteral("the last removals never ended: ") + state());
            return;
        }
        if (!_failure.isEmpty()) {
            return;
        }
        QTest::qWait(10);
        processDeferredDeletes();
        for (const auto &space : spaceNames) {
            if (_spaces.value(space).doneExpected != 0) {
                fail(QStringLiteral("the completion of the removal of %1 never ran").arg(space));
            }
        }
        if (_sys.domainExists) {
            fail(QStringLiteral("the domain still exists with no Space left: ") + state());
        }
        if (last) {
            fail(QStringLiteral("the controller did not retire with the last Space: ") + state());
        }
        if (host) {
            fail(QStringLiteral("the host of the retired controller is still there"));
        }
        for (const auto &suffix : {QString(), QStringLiteral("-wal"), QStringLiteral("-shm")}) {
            if (QFileInfo::exists(itemsDbPath(_account) + suffix)) {
                fail(QStringLiteral("items.db%1 is left with no Space").arg(suffix));
            }
        }
        if (ConfigFile::makeQSettings().contains(removingKey(_account))) {
            fail(QStringLiteral("a removal intent is left with no Space"));
        }
        checkPreserved(QStringLiteral("at the end of life"));
        checkFinalData();
    }

    void opAttachSpecific(const QString &space)
    {
        _spaces[space].removing = false;
        attachCall(space);
    }

    /// Every edit is acknowledged (and the server has it) or preserved.
    void checkFinalData()
    {
        int acked = 0;
        int preserved = 0;
        for (const auto &edit : std::as_const(_edits)) {
            if (edit.state == Edit::Pending) {
                fail(QStringLiteral("the edit %1 of %2 is neither acknowledged nor preserved").arg(edit.name, edit.space));
            } else if (edit.state == Edit::Acked) {
                ++acked;
                const FileInfo *info = _am->currentRemoteState().find(edit.space + QLatin1Char('/') + edit.name);
                if (!info || info->contentSize != edit.content.size() || info->contentChar != edit.content.at(0)) {
                    fail(QStringLiteral("the edit %1 of %2 was acknowledged, but the server doesn't have it").arg(edit.name, edit.space));
                }
            } else {
                ++preserved;
            }
        }
        trace(QStringLiteral("edits: %1 handed over, %2 preserved; the domain was removed %3 times").arg(acked).arg(preserved).arg(_sys.removals));
    }

    // --- state -------------------------------------------------------------------------------------------------------------------------

    struct System
    {
        bool domainExists = false;
        bool domainReady = false;
        int removalAttempts = 0;
        int failedRemovals = 0;
        int removals = 0;
        int unrecordedRemovals = 0;
        int episodeRemovals = 0;
        int paths = 0;
        QStringList reportedPaths;
    };

    quint32 _seed;
    int _steps;
    int _step = 0;
    QRandomGenerator _rng;
    QString _failure;
    QStringList _trace;
    int _knownLimits = 0;
    int _activity = 0;
    int _names = 0;

    QTemporaryDir _testRoot;
    TestUtils::TestUtilsPrivate::AccountStateRaii _accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
    Account *_account = nullptr;
    FakeAM *_am = nullptr;
    QString _domainId;
    QString _domainRoot;
    /// When the local check of each folder last ended (written on the checks' worker threads)
    struct CheckLog
    {
        mutable QMutex mutex;
        QHash<QString, std::chrono::steady_clock::time_point> doneAt;
    };
    std::shared_ptr<CheckLog> _checks = std::make_shared<CheckLog>();
    bool _serverDown = false;
    bool _controllerRunning = false;
    /// an attach since the launch opened the controller's store
    bool _storeOpened = false;
    QPointer<DomainController> _configured;
    QPointer<ModelHost> _host;
    QMap<QString, SpaceModel> _spaces;
    QList<Edit> _edits;
    System _sys;
    QStringList _signalledPaths;
};

} // namespace

class TestDomainControllerRemovalModel : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void cleanup()
    {
        DomainController::setHostFactory({});
        DomainController::setSpaceServiceFactory({});
        processDeferredDeletes();
    }

    void testModelBasedSpaceRemoval_data()
    {
        QTest::addColumn<quint32>("seed");
        const int wide = qEnvironmentVariableIntValue("FP_REMOVAL_MODEL_SEEDS");
        const quint32 seeds = wide > 0 ? static_cast<quint32>(wide) : 12;
        for (quint32 seed = 1; seed <= seeds; ++seed) {
            QTest::addRow("seed-%u", seed) << seed;
        }
    }

    void testModelBasedSpaceRemoval()
    {
        QFETCH(quint32, seed);
        const int steps = qEnvironmentVariableIntValue("FP_REMOVAL_MODEL_STEPS") > 0 ? qEnvironmentVariableIntValue("FP_REMOVAL_MODEL_STEPS") : 40;
        RemovalModel model(seed, steps);
        model.run();
        QVERIFY2(model.failure().isEmpty(), qPrintable(model.failure()));
    }

private:
    /// A domain with one account, a FakeAM server and the loopback-like host completing at once; Spaces are folders of the server.
    struct Fixture
    {
        explicit Fixture(const FileInfo &remote)
            : accountState(createDummyAccountWithFileSupport(remote))
            , account(accountState->account())
            , am(fakeAm(account))
        {
            DomainController::setSpaceServiceFactory({});
            DomainController::setHostFactory([this](const QString &domainId, QObject *parent) -> FileProviderHost * {
                host = new ModelHost(domainId, root.path(), parent);
                host->immediate = true;
                return host;
            });
            controller = DomainController::forAccount(account);
        }

        ~Fixture()
        {
            DomainController::setHostFactory({});
        }

        bool attach(const QString &space)
        {
            VfsSetupParams params(account, Utility::concatUrlPath(account->davUrl(), space), nullptr);
            params.spaceId = space;
            params.folderDisplayName = space;
            bool ok = false;
            controller->attachSpace(params, [&](const QString &error, const QString &) { ok = error.isEmpty(); });
            return ok && QTest::qWaitFor([&] {
                const auto row = controller->store()->space(space);
                return row && !row->rootItemId.isEmpty() && controller->store()->item(row->rootItemId);
            }, 10s);
        }

        QString rootOf(const QString &space) { return controller->store()->space(space)->rootItemId; }

        /// Every page of a container, as the system lists it.
        QList<Item> list(const QString &container, const QByteArray &page = {}, QByteArray *next = nullptr)
        {
            struct R
            {
                bool called = false;
                Error error;
                QList<Item> items;
                QByteArray next;
            };
            auto r = std::make_shared<R>();
            controller->enumerateItems(container, page, [r](const Error &e, const QList<Item> &items, const QByteArray &n) {
                r->called = true;
                r->error = e;
                r->items = items;
                r->next = n;
            });
            if (!QTest::qWaitFor([&] { return r->called; }, 10s) || r->error) {
                return {};
            }
            if (next) {
                *next = r->next;
            }
            return r->items;
        }

        QList<Item> listAll(const QString &container)
        {
            QList<Item> all;
            QByteArray page;
            do {
                QByteArray next;
                all += list(container, page, &next);
                page = next;
            } while (!page.isEmpty());
            return all;
        }

        QString idOf(const QString &path) { return QString::fromUtf8(am->currentRemoteState().find(path)->fileId); }

        Error deleteItem(const QString &id, quint64 options)
        {
            struct R
            {
                bool called = false;
                Error error;
            };
            auto r = std::make_shared<R>();
            const auto row = controller->store()->item(id);
            controller->deleteItem(id, row ? versionOf(*row) : ItemVersion{}, options, [r](const Error &e) {
                r->called = true;
                r->error = e;
            });
            QTest::qWaitFor([&] { return r->called; }, 10s);
            return r->called ? r->error : Error{ErrorCode::Unsupported, QStringLiteral("not answered"), {}};
        }

        /// The system has the change feed up to now (what its enumerateChanges() does).
        void deliverAll()
        {
            controller->enumerateChanges(workingSetId(), controller->store()->currentAnchor(), 1000,
                [](const Error &, const QList<Item> &, const QStringList &, const QByteArray &, bool) { });
        }

        QTemporaryDir root;
        TestUtils::TestUtilsPrivate::AccountStateRaii accountState;
        Account *account;
        FakeAM *am;
        QPointer<ModelHost> host;
        DomainController *controller = nullptr;
    };

private Q_SLOTS:
    /** Pin, unpin and "free up space" through DomainController, the real SpaceBackend and the host: the policy and the signals reach the host,
     * a folder above kept downloaded refuses the eviction, the evictions wait until the system has the new pin, and every eviction that fails,
     * also later, is counted once in evictionsFailed.
     */
    void testPinningEndToEnd()
    {
        FileInfo remote;
        remote.mkdir(QStringLiteral("S0"));
        remote.mkdir(QStringLiteral("S0/docs"));
        remote.mkdir(QStringLiteral("S0/docs/sub"));
        remote.insert(QStringLiteral("S0/docs/a.txt"), quint64(5), 'a');
        remote.insert(QStringLiteral("S0/docs/b.txt"), quint64(5), 'b');
        remote.insert(QStringLiteral("S0/docs/sub/c.txt"), quint64(5), 'c');
        remote.insert(QStringLiteral("S0/top.txt"), quint64(5), 't');
        Fixture f(remote);
        QVERIFY(f.attach(QStringLiteral("S0")));
        const QString space = QStringLiteral("S0");
        QVERIFY(!f.listAll(f.rootOf(space)).isEmpty());
        const QString docs = f.idOf(QStringLiteral("S0/docs"));
        const QString sub = f.idOf(QStringLiteral("S0/docs/sub"));
        QCOMPARE(f.listAll(docs).size(), 3);
        QCOMPARE(f.listAll(sub).size(), 1);
        const QString a = f.idOf(QStringLiteral("S0/docs/a.txt"));
        const QString b = f.idOf(QStringLiteral("S0/docs/b.txt"));
        const QString c = f.idOf(QStringLiteral("S0/docs/sub/c.txt"));
        const QString top = f.idOf(QStringLiteral("S0/top.txt"));
        bool done = false;
        f.controller->materializedItemsChanged({docs, sub, a, b, c, top}, true, [&] { done = true; });
        QVERIFY(done);
        QSignalSpy failed(f.controller, &DomainController::evictionsFailed);
        auto *host = f.host.data();

        // pin a folder: it and everything below it are AlwaysLocal, the host is asked to download and the working set is signalled
        host->clearCalls();
        QVERIFY(f.controller->setPinState(space, QStringLiteral("docs"), PinState::AlwaysLocal));
        QCOMPARE(f.controller->pinState(space, QStringLiteral("docs/a.txt")), std::optional<PinState>(PinState::AlwaysLocal));
        QCOMPARE(f.controller->pinState(space, QStringLiteral("docs/sub/c.txt")), std::optional<PinState>(PinState::AlwaysLocal));
        QCOMPARE(f.controller->pinState(space, QStringLiteral("top.txt")), std::optional<PinState>(PinState::Unspecified));
        QVERIFY(host->calls().contains(QStringLiteral("requestDownload(%1)").arg(docs)));
        QVERIFY(host->calls().contains(QStringLiteral("signalEnumerator(%1)").arg(workingSetId())));
        QCOMPARE(f.controller->store()->item(docs)->pin, PinState::AlwaysLocal);
        QCOMPARE(f.controller->store()->item(a)->pin, PinState::Inherited);
        const auto availability = f.controller->availability(space, QStringLiteral("docs"));
        QVERIFY(availability);
        QCOMPARE(*availability, VfsItemAvailability::AlwaysLocal);

        // free up a file below the pinned folder: refused, nothing evicted, nothing changed
        host->clearCalls();
        QVERIFY(!f.controller->setPinState(space, QStringLiteral("docs/a.txt"), PinState::OnlineOnly));
        QVERIFY(!f.controller->setPinState(space, QStringLiteral("docs/sub/c.txt"), PinState::OnlineOnly));
        QVERIFY(!host->calls().filter(QStringLiteral("evictItem")).size());
        QCOMPARE(f.controller->pinState(space, QStringLiteral("docs/a.txt")), std::optional<PinState>(PinState::AlwaysLocal));

        // unknown paths and states that are no pin
        QVERIFY(!f.controller->setPinState(space, QStringLiteral("docs/nothing"), PinState::AlwaysLocal));
        QVERIFY(!f.controller->setPinState(space, QStringLiteral("docs"), static_cast<PinState>(99)));
        QVERIFY(!f.controller->setPinState(QStringLiteral("nobody"), QStringLiteral("docs"), PinState::AlwaysLocal));
        QVERIFY(!f.controller->pinState(space, QStringLiteral("docs/nothing")));

        // free up the folder: the pin changes, so the evictions wait until the system has that change; one of them then fails later
        host->deferEvictions = true;
        host->failEvictions = {b};
        host->clearCalls();
        QVERIFY(f.controller->setPinState(space, QStringLiteral("docs"), PinState::OnlineOnly));
        QCOMPARE(f.controller->pinState(space, QStringLiteral("docs/a.txt")), std::optional<PinState>(PinState::Unspecified));
        QCOMPARE(f.controller->store()->item(a)->pin, PinState::Inherited);
        QTest::qWait(20);
        QVERIFY(host->evictions.isEmpty());
        f.deliverAll();
        QTRY_COMPARE(host->evictions.size(), 3);
        QStringList evicted;
        for (const auto &[id, completion] : std::as_const(host->evictions)) {
            evicted << id;
        }
        evicted.sort();
        QStringList expectedIds{a, b, c};
        expectedIds.sort();
        QCOMPARE(evicted, expectedIds);
        // the failure is counted once all of them ended
        auto pending = host->evictions;
        host->evictions.clear();
        for (const auto &[id, completion] : pending) {
            if (id != b) {
                completion({});
            }
        }
        QCOMPARE(failed.size(), 0);
        for (const auto &[id, completion] : pending) {
            if (id == b) {
                completion(Error{ErrorCode::CannotSynchronize, QStringLiteral("refused"), {}});
            }
        }
        QCOMPARE(failed.size(), 1);
        QCOMPARE(failed.first().at(0).toString(), space);
        QCOMPARE(failed.first().at(1).toString(), QStringLiteral("docs"));
        QCOMPARE(failed.first().at(2).toInt(), 1);

        // a file whose pin doesn't change is evicted at once: its failure is the return value
        host->deferEvictions = false;
        host->failEvictions = {top};
        failed.clear();
        QVERIFY(!f.controller->setPinState(space, QStringLiteral("top.txt"), PinState::OnlineOnly));
        QCOMPARE(failed.size(), 1);
        QCOMPARE(failed.first().at(2).toInt(), 1);
        host->failEvictions.clear();
        QVERIFY(f.controller->setPinState(space, QStringLiteral("top.txt"), PinState::OnlineOnly));
        QCOMPARE(failed.size(), 1);

        // the pin survives a remote change of the file
        QVERIFY(f.controller->setPinState(space, QStringLiteral("docs/a.txt"), PinState::AlwaysLocal));
        f.am->currentRemoteState().setContents(QStringLiteral("S0/docs/a.txt"), quint64(9), 'X');
        auto *backend = f.controller->findChild<SpaceBackend *>();
        QVERIFY(backend);
        QSignalSpy scans(backend, &SpaceService::scanFinished);
        backend->requestScan();
        QTRY_VERIFY(scans.size() >= 1);
        QCOMPARE(f.controller->pinState(space, QStringLiteral("docs/a.txt")), std::optional<PinState>(PinState::AlwaysLocal));
        QCOMPARE(f.controller->store()->item(a)->size, 9);

        // back to inherited
        QVERIFY(f.controller->setPinState(space, QStringLiteral("docs/a.txt"), PinState::Inherited));
        QCOMPARE(f.controller->pinState(space, QStringLiteral("docs/a.txt")), std::optional<PinState>(PinState::Unspecified));
    }

    /** Deliver before delete with overlapping enumerations: what the system was given of a folder is what its enumeration that was read
     * to the end had when its first page was served, each enumeration its own. A delete of the folder is rejected while a child the system
     * hasn't been given is there, and accepted once an enumeration that started after the child came has been read to the end, also when an
     * older one finishes later (it must not take the newer one's seq back).
     */
    void testDeliverBeforeDeleteWithOverlappingEnumerations()
    {
        for (const bool newerEnumeration : {false, true}) {
            FileInfo remote;
            remote.mkdir(QStringLiteral("S0"));
            remote.mkdir(QStringLiteral("S0/D"));
            for (int i = 0; i < SpaceBackend::DefaultPageSize + 5; ++i) {
                remote.insert(QStringLiteral("S0/D/f%1.txt").arg(i, 3, 10, QLatin1Char('0')), quint64(3), 'f');
            }
            Fixture f(remote);
            QVERIFY(f.attach(QStringLiteral("S0")));
            QVERIFY(!f.listAll(f.rootOf(QStringLiteral("S0"))).isEmpty());
            const QString d = f.idOf(QStringLiteral("S0/D"));
            f.deliverAll();

            // the first enumeration: its first page is served now
            QByteArray older;
            QCOMPARE(f.list(d, {}, &older).size(), SpaceBackend::DefaultPageSize);
            QVERIFY(!older.isEmpty());
            // a child appears on the server, the Space scans
            f.am->currentRemoteState().insert(QStringLiteral("S0/D/new.txt"), quint64(4), 'n');
            auto *backend = f.controller->findChild<SpaceBackend *>();
            QSignalSpy scans(backend, &SpaceService::scanFinished);
            backend->requestScan();
            QTRY_VERIFY(scans.size() >= 1);
            QVERIFY(f.controller->store()->childByName(d, QStringLiteral("new.txt")));
            const qint64 newSeq = f.controller->store()->childByName(d, QStringLiteral("new.txt"))->changeSeq;
            QVERIFY(newSeq > 0);

            if (newerEnumeration) {
                // a second enumeration, started after the child came, read to the end
                QCOMPARE(f.listAll(d).size(), SpaceBackend::DefaultPageSize + 6);
            }
            // the older one is read to the end last: its listing lacks the new child
            QByteArray next;
            f.list(d, older, &next);
            QVERIFY(next.isEmpty());

            const auto error = f.deleteItem(d, DeleteOption::Recursive);
            if (newerEnumeration) {
                QVERIFY2(!error, qPrintable(error.message));
                QVERIFY(!f.am->currentRemoteState().find(QStringLiteral("S0/D")));
            } else {
                QCOMPARE(error.code, ErrorCode::DeletionRejected);
                QVERIFY(f.am->currentRemoteState().find(QStringLiteral("S0/D/new.txt")));
                // the system is told, and lists the folder afresh: then the delete goes through
                QVERIFY(f.host->calls().contains(QStringLiteral("signalEnumerator(%1)").arg(workingSetId())));
                QCOMPARE(f.listAll(d).size(), SpaceBackend::DefaultPageSize + 6);
                const auto again = f.deleteItem(d, DeleteOption::Recursive);
                QVERIFY2(!again, qPrintable(again.message));
            }
        }
    }

    /** What the system re-creates because a deletion met a local change, below a removed Space (parent tombstoned or unknown) or the domain
     * root, is never uploaded and never answered NoSuchItem: it stays on this computer with an error.
     */
    void testDeletionConflictedCreateBelowARemovedSpaceIsKeptLocal()
    {
        FileInfo remote;
        for (const auto &space : {QStringLiteral("S0"), QStringLiteral("S1")}) {
            remote.mkdir(space);
            remote.insert(space + QStringLiteral("/readme.txt"), quint64(10), 'R');
        }
        Fixture f(remote);
        QVERIFY(f.attach(QStringLiteral("S0")));
        QVERIFY(f.attach(QStringLiteral("S1")));
        const QString rootS0 = f.rootOf(QStringLiteral("S0"));
        QVERIFY(!f.listAll(rootS0).isEmpty());
        // S0 goes (nothing waits below it, the barrier passes at once)
        bool removed = false;
        f.controller->detachSpace(QStringLiteral("S0"));
        f.controller->removeSpace(QStringLiteral("S0"), [&] { removed = true; });
        QTRY_VERIFY(removed);
        QVERIFY(!f.controller->store()->space(QStringLiteral("S0")));
        QCOMPARE(f.host->barriers, QStringList({rootS0}));

        const auto create = [&](const QString &parent, quint64 options, const QString &name) {
            QTemporaryFile file;
            Q_ASSERT(file.open());
            file.write("edited");
            file.flush();
            const int fd = ::open(QFile::encodeName(file.fileName()).constData(), O_RDONLY);
            Item item;
            item.id = QStringLiteral("t-") + name;
            item.parentId = parent;
            item.name = name;
            struct R
            {
                bool called = false;
                Error error{ErrorCode::Unsupported, QStringLiteral("not answered"), {}};
            };
            auto r = std::make_shared<R>();
            f.controller->createItem(item, ItemField::Filename | ItemField::ParentItemIdentifier | ItemField::Contents, fd, options, QStringLiteral("t"),
                [r](const Error &e, const Item &, quint64, bool) {
                    r->called = true;
                    r->error = e;
                });
            // the descriptor may be closed only after the answer
            QTest::qWaitFor([&] { return r->called && !isOpen(fd); }, 10s);
            return std::make_pair(r->error, isOpen(fd));
        };
        for (const QString &parent : {rootS0, QStringLiteral("unknown-folder"), rootContainerId()}) {
            const auto [result, open] = create(parent, CreateOption::DeletionConflicted, QStringLiteral("late.txt"));
            QCOMPARE(result.code, ErrorCode::CannotSynchronize);
            QVERIFY(!open);
        }
        QVERIFY(!f.am->currentRemoteState().find(QStringLiteral("S0/late.txt")));
        // without the flag the system is told as before
        QCOMPARE(create(QStringLiteral("unknown-folder"), 0, QStringLiteral("x.txt")).first.code, ErrorCode::NoSuchItem);
        // below a live Space it is a create like any other
        const auto live = create(f.rootOf(QStringLiteral("S1")), CreateOption::DeletionConflicted, QStringLiteral("again.txt"));
        QVERIFY2(!live.first, qPrintable(live.first.message));
        QVERIFY(f.am->currentRemoteState().find(QStringLiteral("S1/again.txt")));
    }

    void testLocalOnlyContentIsNeverDrained_data()
    {
        QTest::addColumn<QString>("kind");
        for (const char *kind : {"package", "link", "excluded", "many"}) {
            QTest::addRow("%s", kind) << QString::fromLatin1(kind);
        }
    }

    /** Whatever only this computer has (the barrier doesn't wait for it, the backend can't take it) is kept by the whole-domain removal,
     * never by a drain: the Space is not drained, the domain goes with PreserveDirtyUserData, and the other Space is set up again.
     */
    void testLocalOnlyContentIsNeverDrained()
    {
        QFETCH(QString, kind);
        FileInfo remote;
        for (const auto &space : {QStringLiteral("S0"), QStringLiteral("S1")}) {
            remote.mkdir(space);
            remote.insert(space + QStringLiteral("/readme.txt"), quint64(10), 'R');
        }
        Fixture f(remote);
        f.controller->setLocalCheckLimit(6);
        QVERIFY(f.attach(QStringLiteral("S0")));
        QVERIFY(f.attach(QStringLiteral("S1")));
        QVERIFY(!f.listAll(f.rootOf(QStringLiteral("S0"))).isEmpty());
        const QString local = f.host->rootPath() + QStringLiteral("S0/");
        QVERIFY(QDir().mkpath(local));
        const auto write = [&](const QString &name) {
            QFile file(local + name);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("x");
        };
        write(QStringLiteral("notes.txt"));
        write(QStringLiteral(".DS_Store"));
        if (kind == QLatin1String("package")) {
            QVERIFY(QDir().mkpath(local + QStringLiteral("Tool.app/Contents")));
        } else if (kind == QLatin1String("link")) {
            QVERIFY(QFile::link(local + QStringLiteral("notes.txt"), local + QStringLiteral("alias")));
        } else if (kind == QLatin1String("excluded")) {
            write(QStringLiteral("~$notes.docx"));
        } else {
            for (int i = 0; i < 8; ++i) {
                write(QStringLiteral("more%1.txt").arg(i));
            }
        }
        bool removed = false;
        f.controller->detachSpace(QStringLiteral("S0"));
        f.controller->removeSpace(QStringLiteral("S0"), [&] { removed = true; });
        QTRY_VERIFY(removed);
        QVERIFY(f.host->barriers.isEmpty());
        QCOMPARE(f.host->removalModes, QList<FileProviderHost::RemovalMode>({FileProviderHost::RemovalMode::PreserveDirtyUserData}));
        QVERIFY(!f.controller->store()->space(QStringLiteral("S0")));
        QVERIFY(f.controller->store()->space(QStringLiteral("S1")));
        QVERIFY(f.controller->spacesBeingRemoved().isEmpty());
    }

    /** The removal of a Space that drains survives a quit: the intent is persisted, the next launch leaves the Space out of the listing and
     * runs the removal once the domain is set up. Without a persisted intent the Space would stay in the domain for good.
     */
    void testQuitDuringADrainIsResumedAfterTheRelaunch()
    {
        FileInfo remote;
        for (const auto &space : {QStringLiteral("S0"), QStringLiteral("S1")}) {
            remote.mkdir(space);
            remote.insert(space + QStringLiteral("/readme.txt"), quint64(10), 'R');
        }
        auto accountState = createDummyAccountWithFileSupport(remote);
        Account *account = accountState->account();
        QTemporaryDir root;
        QPointer<ModelHost> host;
        bool hold = true;
        DomainController::setSpaceServiceFactory({});
        DomainController::setHostFactory([&](const QString &domainId, QObject *parent) -> FileProviderHost * {
            host = new ModelHost(domainId, root.path(), parent);
            host->immediate = !hold;
            if (hold) {
                // only the barrier waits
                host->immediate = false;
            }
            return host;
        });
        const auto attach = [&](DomainController *c, const QString &space) {
            VfsSetupParams params(account, Utility::concatUrlPath(account->davUrl(), space), nullptr);
            params.spaceId = space;
            params.folderDisplayName = space;
            bool ok = false;
            c->attachSpace(params, [&](const QString &error, const QString &) { ok = error.isEmpty(); });
            // the host's setup operations complete at once
            while (host && !host->ops.isEmpty() && host->ops.first().kind == ModelHost::Op::Add) {
                const auto op = host->ops.takeFirst();
                host->finishAdd(op, {});
            }
            return ok;
        };
        QPointer<DomainController> controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, QStringLiteral("S0")));
        QVERIFY(attach(controller, QStringLiteral("S1")));
        QTRY_VERIFY(controller->store()->space(QStringLiteral("S0")) && !controller->store()->space(QStringLiteral("S0"))->rootItemId.isEmpty());
        const QString rootS0 = controller->store()->space(QStringLiteral("S0"))->rootItemId;
        controller->detachSpace(QStringLiteral("S0"));
        controller->removeSpace(QStringLiteral("S0"), {});
        QTRY_VERIFY(host && host->ops.size() == 1 && host->ops.first().kind == ModelHost::Op::Barrier);
        QCOMPARE(host->ops.first().rootId, rootS0);
        QCOMPARE(controller->spacesBeingRemoved(), QSet<QString>({QStringLiteral("S0")}));

        QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit"));
        QTest::qWait(5);
        processDeferredDeletes();
        QVERIFY(!controller);

        // the next launch: only S1's folder is left
        controller = DomainController::forAccount(account);
        QVERIFY(attach(controller, QStringLiteral("S1")));
        QVERIFY(controller->store()->space(QStringLiteral("S0")));
        QCOMPARE(controller->spacesBeingRemoved(), QSet<QString>({QStringLiteral("S0")}));
        // not in the listing, though its rows are stored
        Error error;
        QList<Item> listing;
        controller->enumerateItems(rootContainerId(), {}, [&](const Error &e, const QList<Item> &items, const QByteArray &) {
            error = e;
            listing = items;
        });
        QVERIFY(!error);
        QCOMPARE(listing.size(), 1);
        QCOMPARE(listing.first().name, QStringLiteral("S1"));
        // the removal runs again: the barrier is set, passes, and the Space is gone
        QTRY_VERIFY(host && !host->ops.isEmpty() && host->ops.last().kind == ModelHost::Op::Barrier);
        const auto op = host->ops.takeLast();
        op.done({});
        QTRY_VERIFY(!controller->store()->space(QStringLiteral("S0")));
        QVERIFY(controller->spacesBeingRemoved().isEmpty());
        QVERIFY(controller->store()->space(QStringLiteral("S1")));
    }

    /** The domain removal that one Space needs covers the drains in flight: A drains (its barrier hangs), the server of another Space goes
     * away, B can't drain and the domain goes. When the system has removed it, A is gone as well, without its barrier (which is then
     * ignored when it passes late), and the domain was removed once.
     */
    void testDomainRemovalCoversTheDrainsInFlight()
    {
        FileInfo remote;
        for (const auto &space : {QStringLiteral("S0"), QStringLiteral("S1"), QStringLiteral("S2")}) {
            remote.mkdir(space);
            remote.insert(space + QStringLiteral("/readme.txt"), quint64(10), 'R');
        }
        Fixture f(remote);
        for (const auto &space : {QStringLiteral("S0"), QStringLiteral("S1"), QStringLiteral("S2")}) {
            QVERIFY(f.attach(space));
        }
        QPointer<ModelHost> host = f.host;
        host->immediate = false;
        int done = 0;
        f.controller->detachSpace(QStringLiteral("S0"));
        f.controller->removeSpace(QStringLiteral("S0"), [&] { ++done; });
        QTRY_VERIFY(!host->ops.isEmpty() && host->ops.first().kind == ModelHost::Op::Barrier);
        const auto barrier = host->ops.takeFirst();
        QCOMPARE(done, 0);
        // the server of S2 goes away: S1 can't be drained
        f.controller->setHostState(QStringLiteral("S2"), Vfs::HostState::Offline);
        f.controller->detachSpace(QStringLiteral("S1"));
        f.controller->removeSpace(QStringLiteral("S1"), [&] { ++done; });
        QTRY_VERIFY(!host->ops.isEmpty() && host->ops.last().kind == ModelHost::Op::Remove);
        QCOMPARE(host->ops.size(), 1);
        const auto removal = host->ops.takeFirst();
        host->finishRemoval(removal, {}, {});
        // both are gone, the domain is set up again for S2 (its setup waits for us)
        QVERIFY(!f.controller->store()->space(QStringLiteral("S0")));
        QVERIFY(!f.controller->store()->space(QStringLiteral("S1")));
        QVERIFY(f.controller->store()->space(QStringLiteral("S2")));
        QCOMPARE(done, 2);
        QVERIFY(f.controller->spacesBeingRemoved().isEmpty());
        // S0's barrier passes late: nothing happens (no second removal, no deletion announced for rows that are gone)
        host->clearCalls();
        barrier.done({});
        QTest::qWait(20);
        QVERIFY(!host->calls().contains(QStringLiteral("signalEnumerator(%1)").arg(workingSetId())));
        for (const auto &op : std::as_const(host->ops)) {
            QVERIFY(op.kind == ModelHost::Op::Add);
        }
    }

    /** The barrier of a drain passes when no other Space stays any more (the others went meanwhile, here: their rows are gone and none is
     * attached): the Space can't just be dropped from a domain that then has no Space; the domain goes with it, and nothing is left.
     */
    void testDrainEndingWithNoSpaceLeftRemovesTheDomain()
    {
        FileInfo remote;
        for (const auto &space : {QStringLiteral("S0"), QStringLiteral("S1")}) {
            remote.mkdir(space);
            remote.insert(space + QStringLiteral("/readme.txt"), quint64(10), 'R');
        }
        Fixture f(remote);
        QVERIFY(f.attach(QStringLiteral("S0")));
        QVERIFY(f.attach(QStringLiteral("S1")));
        QPointer<DomainController> controller = f.controller;
        QPointer<ModelHost> host = f.host;
        host->immediate = false;
        bool removed = false;
        controller->detachSpace(QStringLiteral("S0"));
        controller->removeSpace(QStringLiteral("S0"), [&] { removed = true; });
        QTRY_VERIFY(!host->ops.isEmpty() && host->ops.first().kind == ModelHost::Op::Barrier);
        // S1 goes meanwhile, without the controller's help (a store the system emptied): no Space stays
        controller->detachSpace(QStringLiteral("S1"));
        QVERIFY(controller->store()->removeSpace(QStringLiteral("S1")));
        const auto barrier = host->ops.takeFirst();
        barrier.done({});
        // the domain is removed with what waits kept, the controller retires
        QTRY_VERIFY(!host->ops.isEmpty() && host->ops.last().kind == ModelHost::Op::Remove);
        const auto removal = host->ops.takeLast();
        host->finishRemoval(removal, {}, {});
        QTRY_VERIFY(removed || !controller);
        QTest::qWait(10);
        processDeferredDeletes();
        QVERIFY(!controller);
        QVERIFY(!QFileInfo::exists(itemsDbPath(f.account)));
        QVERIFY(!ConfigFile::makeQSettings().contains(removingKey(f.account)));
    }
};

QTEST_MAIN(TestDomainControllerRemovalModel)
#include "testdomaincontrollerremovalmodel.moc"
