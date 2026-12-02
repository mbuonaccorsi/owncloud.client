// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "remotechangescanner.h"

#include "itemstore.h"

#include "testutils/syncenginetestutils.h"
#include "testutils/testutils.h"

#include <QtTest>

#include <algorithm>
#include <functional>
#include <iterator>
#include <memory>

using namespace OCC;
using namespace OCC::FileProvider;
using namespace std::chrono_literals;

namespace {

const QString spaceId = QStringLiteral("space-1");
const QString folderName = QStringLiteral("Personal");

FakeAM *fakeAm(Account *account)
{
    return static_cast<FakeAM *>(account->accessManager());
}

/// One request the fake server saw.
struct Request
{
    QByteArray verb;
    QString path;
    QByteArray depth;
};

QStringList propfindPaths(const QList<Request> &requests)
{
    QStringList paths;
    for (const auto &request : requests) {
        if (request.verb == "PROPFIND") {
            paths.append(request.path);
        }
    }
    return paths;
}

/// The id of the remote item at path ("" for the root).
QString idOf(FileInfo &remote, const QString &path)
{
    const FileInfo *info = path.isEmpty() ? &remote : remote.find(path);
    return info ? QString::fromUtf8(info->fileId) : QString();
}

QStringList idsOf(const QList<StoredItem> &items)
{
    QStringList ids;
    for (const auto &item : items) {
        ids.append(item.id);
    }
    return ids;
}

RemoteItem remoteItem(const QString &id, const QString &name, bool isDir = false)
{
    RemoteItem item;
    item.id = id;
    item.name = name;
    item.etag = QStringLiteral("etag-") + id;
    item.isDir = isDir;
    item.perms = RemotePermissions::fromServerString(QStringLiteral("RDNVCKW"));
    return item;
}

/// An unguarded listing of the directory dirId with these children.
DirectoryListing listingOf(const QString &dirId, const QList<RemoteItem> &children)
{
    DirectoryListing listing;
    listing.dirId = dirId;
    listing.self = remoteItem(dirId, QString(), true);
    listing.children = children;
    return listing;
}

ApplyOptions withLastRootEtag(const QString &etag)
{
    ApplyOptions options;
    options.lastRootEtag = etag;
    return options;
}

/// A Space backed by a FakeAM account and a real ItemStore, scanned with a RemoteChangeScanner.
class Space
{
public:
    explicit Space(const FileInfo &remote)
        : _accountState(createDummyAccountWithFileSupport(remote))
    {
        _opened = static_cast<bool>(_store.open(_dir.filePath(QStringLiteral("items.db"))));
        fakeAm(account())->setOverride([this](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            QByteArray verb = request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray();
            if (verb.isEmpty() && op == QNetworkAccessManager::GetOperation) {
                verb = "GET";
            }
            requests.append({verb, getFilePathFromUrl(request.url()), request.rawHeader("Depth")});
            if (onRequest) {
                // may replace itself
                const auto hook = onRequest;
                hook(getFilePathFromUrl(request.url()));
            }
            return nullptr;
        });
        _scanner = std::make_unique<RemoteChangeScanner>(account(), spaceId, &_store);
        QObject::connect(_scanner.get(), &RemoteChangeScanner::finished, [this](const Error &error, bool changed) {
            ++finishedCount;
            lastError = error;
            lastChanged = changed;
        });
        QObject::connect(_scanner.get(), &RemoteChangeScanner::walking, [this] { ++walkingCount; });
    }

    bool opened() const { return _opened; }
    Account *account() const { return _accountState->account(); }
    FileInfo &remote() { return fakeAm(account())->currentRemoteState(); }
    ItemStore &store() { return _store; }
    RemoteChangeScanner &scanner() { return *_scanner; }

    /// The Space row and root row as DomainController and SpaceBackend::start() leave them; rootListed: the root was enumerated.
    void seed(bool rootListed = true)
    {
        _store.upsertSpace(SpaceRow{spaceId, idOf(remote(), {}), account()->davUrl(), folderName, {}});
        StoredItem root;
        root.id = idOf(remote(), {});
        root.spaceId = spaceId;
        root.parentId = rootContainerId();
        root.name = folderName;
        root.isDir = true;
        root.etag = QStringLiteral("seed");
        root.perms = QStringLiteral("RDNVCK");
        _store.upsert(root);
        if (rootListed) {
            _store.setChildrenEtag(root.id, QStringLiteral("seed"));
        }
    }

    /// Runs one pass; false when it didn't finish or left two live rows with the same (parent, name).
    bool scan()
    {
        const int before = finishedCount;
        _scanner->start();
        return QTest::qWaitFor([&] { return finishedCount > before; }, 10s) && uniqueNames();
    }

    /// The invariant: never two live rows with the same (parent, name).
    bool uniqueNames()
    {
        QSet<QString> keys;
        for (const auto &row : _store.workingSet({}, -1)) {
            const QString key = row.parentId + QChar::Null + row.name;
            if (keys.contains(key)) {
                qWarning() << "two live rows named" << row.name << "under" << row.parentId;
                return false;
            }
            keys.insert(key);
        }
        return true;
    }

    /// Seeds a listed root, scans, then lists each of dirs (parents first) as if the user had opened them.
    bool prepare(const QStringList &dirs)
    {
        seed();
        if (!scan() || lastError) {
            return false;
        }
        for (const auto &dir : dirs) {
            const QString id = idOf(remote(), dir);
            if (!_store.item(id) || !_store.setChildrenEtag(id, QStringLiteral("seed"))) {
                return false;
            }
            // the walk reaches dir only through ancestors that look changed
            const auto components = dir.split(QLatin1Char('/'));
            for (qsizetype i = 1; i < components.size(); ++i) {
                if (!_store.setChildrenEtag(idOf(remote(), components.mid(0, i).join(QLatin1Char('/'))), QStringLiteral("seed"))) {
                    return false;
                }
            }
            resetLastRootEtag();
            if (!scan() || lastError) {
                return false;
            }
        }
        requests.clear();
        return true;
    }

    void resetLastRootEtag()
    {
        auto row = *_store.space(spaceId);
        row.lastRootEtag.clear();
        _store.upsertSpace(row);
    }

    QString lastRootEtag() { return _store.space(spaceId)->lastRootEtag; }

    std::optional<StoredItem> row(const QString &path) { return _store.item(idOf(remote(), path)); }

    QList<Request> requests;
    /// Called with the path of each request, before it is answered: changes made here happen "while the scan walks".
    std::function<void(const QString &path)> onRequest;
    int finishedCount = 0;
    int walkingCount = 0;
    Error lastError;
    bool lastChanged = false;

private:
    QTemporaryDir _dir = TestUtils::createTempDir();
    TestUtils::TestUtilsPrivate::AccountStateRaii _accountState;
    ItemStore _store;
    bool _opened = false;
    std::unique_ptr<RemoteChangeScanner> _scanner;
};

}

// ---- the model-based tests: a fake server tree mutated at random, and the store that must follow it ----

namespace {

QString joinPath(const QString &dir, const QString &name)
{
    return dir.isEmpty() ? name : dir + QLatin1Char('/') + name;
}

QString parentPathOf(const QString &path)
{
    const auto slash = path.lastIndexOf(QLatin1Char('/'));
    return slash < 0 ? QString() : path.left(slash);
}

QString idOfInfo(const FileInfo &info)
{
    return QString::fromUtf8(info.fileId);
}

QString etagOfInfo(const FileInfo &info)
{
    return QString::fromUtf8(info.etag);
}

FileInfo *findDir(FileInfo &remote, const QString &path)
{
    return path.isEmpty() ? &remote : remote.find(path);
}

/// What a PROPFIND answers for the item.
RemoteItem remoteItemOf(const FileInfo &info)
{
    RemoteItem item;
    item.id = idOfInfo(info);
    item.name = info.name;
    item.etag = etagOfInfo(info);
    item.isDir = info.isDir;
    item.size = static_cast<qint64>(info.contentSize);
    item.mtime = info.lastModifiedInSecondsUTC();
    item.perms = RemotePermissions::fromServerString(QStringLiteral("RDNVCKW"));
    return item;
}

/// What enumerateItems() writes for a directory, from the server as it is now.
DirectoryListing enumerationOf(ItemStore &store, const FileInfo &dir)
{
    const auto stored = store.item(idOfInfo(dir));
    DirectoryListing listing;
    listing.dirId = idOfInfo(dir);
    listing.guarded = true;
    listing.listedLive = stored.has_value();
    listing.listedChildrenEtag = stored ? stored->childrenEtag : QString();
    listing.self = remoteItemOf(dir);
    for (const auto &child : dir.children) {
        listing.children.append(remoteItemOf(child));
    }
    return listing;
}

struct ServerItem
{
    QString path;
    const FileInfo *info;
};

/// Every item below the root, parents before their children. Valid until the tree is modified.
QList<ServerItem> serverItems(const FileInfo &remote)
{
    QList<ServerItem> items;
    std::function<void(const FileInfo &, const QString &)> walk = [&](const FileInfo &dir, const QString &path) {
        for (const auto &child : dir.children) {
            const QString childPath = joinPath(path, child.name);
            items.append({childPath, &child});
            if (child.isDir) {
                walk(child, childPath);
            }
        }
    };
    walk(remote, {});
    return items;
}

/// A name from a small pool (so that names are reused: replacements, moves back and forth) that clashes with nothing in dirPath, or null.
QString freeName(FileInfo &remote, QRandomGenerator &rng, const QString &dirPath)
{
    static const QStringList pool{QStringLiteral("a"), QStringLiteral("b"), QStringLiteral("c"), QStringLiteral("d"), QStringLiteral("e"), QStringLiteral("f"),
        QStringLiteral("g"), QStringLiteral("h"), QStringLiteral("A"), QStringLiteral("B"), QStringLiteral("C"), QStringLiteral("D")};
    const FileInfo *dir = findDir(remote, dirPath);
    if (!dir) {
        return {};
    }
    for (int attempt = 0; attempt < 8; ++attempt) {
        const QString name = pool.at(rng.bounded(pool.size()));
        bool clashes = false;
        for (const auto &sibling : dir->children) {
            clashes = clashes || clashKey(sibling.name) == clashKey(name);
        }
        if (!clashes) {
            return name;
        }
    }
    return {};
}

QString swapCase(const QString &name)
{
    QString out;
    for (const QChar c : name) {
        out.append(c.isLower() ? c.toUpper() : c.toLower());
    }
    return out;
}

/// What the File Provider extension would know of the Space: the working set, kept up to date from changesSince() alone.
class Replica
{
public:
    explicit Replica(ItemStore &store)
        : _store(store)
    {
        reset();
    }

    void reset()
    {
        rows.clear();
        for (const auto &row : _store.workingSet({}, -1)) {
            rows.insert(row.id, row);
        }
        _anchor = _store.currentAnchor();
    }

    /// Takes the changes since the last call; the ids delivered as deleted are appended to deleted. false: the anchor expired.
    bool follow(QStringList *deleted = nullptr)
    {
        for (;;) {
            const auto batch = _store.changesSince(_anchor, 7);
            if (batch.expired) {
                return false;
            }
            for (const auto &row : batch.updated) {
                rows.insert(row.id, row);
            }
            for (const auto &id : batch.deletedIds) {
                rows.remove(id);
                if (deleted) {
                    deleted->append(id);
                }
            }
            _anchor = batch.newAnchor;
            if (!batch.moreComing) {
                return true;
            }
        }
    }

    /// What the wire carries of a row; a directory's etag, size and mtime are not part of it.
    static bool sameOnTheWire(const StoredItem &a, const StoredItem &b)
    {
        if (a.parentId != b.parentId || a.name != b.name || a.isDir != b.isDir || a.perms != b.perms || a.shared != b.shared) {
            return false;
        }
        return a.isDir || (a.size == b.size && a.mtime == b.mtime && a.etag == b.etag && a.checksum == b.checksum);
    }

    /// The number of change events that bring the replica to now: one per row added, removed or changed on the wire.
    int eventsTo(const QList<StoredItem> &now) const
    {
        int events = 0;
        QSet<QString> nowIds;
        for (const auto &row : now) {
            nowIds.insert(row.id);
            const auto known = rows.constFind(row.id);
            events += (known == rows.cend() || !sameOnTheWire(*known, row)) ? 1 : 0;
        }
        for (auto it = rows.cbegin(); it != rows.cend(); ++it) {
            events += nowIds.contains(it.key()) ? 0 : 1;
        }
        return events;
    }

    /// Empty when the replica is the store's working set.
    QString differenceTo(const QList<StoredItem> &now) const
    {
        if (eventsTo(now) == 0) {
            return {};
        }
        QSet<QString> nowIds;
        for (const auto &row : now) {
            nowIds.insert(row.id);
            const auto known = rows.constFind(row.id);
            if (known == rows.cend()) {
                return QStringLiteral("the replica lacks %1 %2").arg(row.id, row.name);
            }
            if (!sameOnTheWire(*known, row)) {
                return QStringLiteral("the replica has %1 %2 differently").arg(row.id, row.name);
            }
        }
        for (auto it = rows.cbegin(); it != rows.cend(); ++it) {
            if (!nowIds.contains(it.key())) {
                return QStringLiteral("the replica still has the deleted %1 %2").arg(it.key(), it.value().name);
            }
        }
        return QStringLiteral("?");
    }

    QHash<QString, StoredItem> rows;

private:
    ItemStore &_store;
    QByteArray _anchor;
};

/** One randomised run: a fake server tree that changes between passes, the scanner and the store following it, and the checks.
 *
 * Everything is derived from the seed.
 */
class ModelRun
{
public:
    enum class Mode {
        /// no failures, no other writers: exact expectations (which directories stay listed, the number of change events)
        Clean,
        /// outages of a few directories for several passes (5xx, 401), nothing else that deletes: deletions are held back as documented
        Outages,
        /// other writers (enumerateItems, fetchContents) commit while a pass walks
        Writers,
        /// listings fail at random, and the writers
        Faulty,
    };

    ModelRun(Mode mode, quint32 seed)
        : _mode(mode)
        , _seed(seed)
        , _rng(seed)
        , _space(initialTree())
        , _replica(_space.store())
    {
    }

    Space &space() { return _space; }
    QString context() const { return QStringLiteral("seed %1, round %2, pass %3: ").arg(_seed).arg(_round).arg(_pass); }

    /// Lists the root and a random part of the directories, like a user who opened some folders.
    bool prepare()
    {
        _space.seed();
        if (!_space.scan() || _space.lastError) {
            return false;
        }
        _listed.insert(rootId());
        _everListed.insert(rootId());
        QStringList frontier{QString()};
        while (!frontier.isEmpty()) {
            QStringList next;
            for (const auto &dirPath : std::as_const(frontier)) {
                const FileInfo *dir = findDir(_space.remote(), dirPath);
                for (const auto &child : dir->children) {
                    if (child.isDir && _rng.bounded(100) < 65) {
                        if (!_space.store().setChildrenEtag(idOfInfo(child), QStringLiteral("seed"))) {
                            return false;
                        }
                        _listed.insert(idOfInfo(child));
                        _everListed.insert(idOfInfo(child));
                        next.append(joinPath(dirPath, child.name));
                    }
                }
            }
            if (!next.isEmpty()) {
                // the walk reaches a directory only through ancestors that look changed
                for (const auto &id : std::as_const(_listed)) {
                    if (!_space.store().setChildrenEtag(id, QStringLiteral("seed"))) {
                        return false;
                    }
                }
                _space.resetLastRootEtag();
                if (!_space.scan() || _space.lastError) {
                    return false;
                }
            }
            frontier = next;
        }
        _replica.reset();
        return true;
    }

    /// One round: the server changes, then one or two passes (with failures and other writers, per mode). Empty when all is well.
    QString round(int number)
    {
        _round = number;
        _pass = 0;
        if (_rng.bounded(100) < 85) {
            mutateServer();
        }
        const int passes = 1 + (_rng.bounded(100) < 30 ? 1 : 0);
        for (int i = 0; i < passes; ++i) {
            ++_pass;
            if (_mode == Mode::Faulty) {
                injectFailures();
            } else if (_mode == Mode::Outages) {
                injectOutages();
            }
            if (writersMayRun() && _rng.bounded(100) < 30) {
                if (const auto problem = syncReplica(); !problem.isEmpty()) {
                    return problem;
                }
                writeLikeAnotherWriter();
            }
            if (const auto problem = runPass(/*convergence=*/false); !problem.isEmpty()) {
                return problem;
            }
        }
        return {};
    }

    /// The failures stop and the server stays as it is: the store reaches the server's state, and stays there.
    QString converge()
    {
        _round = 999;
        _pass = 0;
        fakeAm(_space.account())->errorPaths().clear();
        QStringList deleted;
        bool complete = false;
        for (int i = 0; i < 8 && !complete; ++i) {
            ++_pass;
            if (const auto problem = runPass(/*convergence=*/true, &deleted); !problem.isEmpty()) {
                return problem;
            }
            complete = !_space.lastError && !_space.scanner().followUpNeeded();
        }
        if (!complete) {
            return context() + QStringLiteral("no complete pass in 8 passes without failures");
        }
        if (const auto problem = checkTree(&_expectedIds); !problem.isEmpty()) {
            return context() + problem;
        }
        for (const auto &id : std::as_const(deleted)) {
            // a move is an update: a delete delivered for an item that is still where the store follows the server is a lost subtree
            if (_expectedIds.contains(id)) {
                return context() + QStringLiteral("a delete was delivered for %1 (%2), which still exists").arg(id, _space.store().relativePath(id).value_or(QStringLiteral("?")));
            }
        }
        // directories that were listed, never moved, deleted or failed must still be listed
        for (const auto &id : std::as_const(_everListed)) {
            const auto row = _space.store().item(id);
            if (!_atRisk.contains(id) && (!row || row->childrenEtag.isNull())) {
                return context() + QStringLiteral("the untouched listed directory %1 became unlisted").arg(id);
            }
        }

        // converged: another pass is one PROPFIND and no change
        ++_pass;
        _space.requests.clear();
        const qint64 seq = _space.store().currentSeq();
        if (!_space.scan() || _space.lastError) {
            return context() + QStringLiteral("the quiet pass failed: ") + _space.lastError.message;
        }
        if (_space.requests.size() != 1 || _space.lastChanged || _space.store().currentSeq() != seq) {
            return context() + QStringLiteral("the quiet pass was not quiet: %1 requests, seq %2 -> %3").arg(_space.requests.size()).arg(seq).arg(_space.store().currentSeq());
        }
        return {};
    }

    const QSet<QString> &expectedIds() const { return _expectedIds; }
    int completePasses() const { return _completePasses; }
    int failedPasses() const { return _failedPasses; }
    int skippedPasses() const { return _skippedPasses; }
    int writersFired() const { return _writersFired; }
    int unlistedDirs() const { return _unlistedDirs; }

private:
    FileInfo initialTree()
    {
        FileInfo remote;
        std::function<void(const QString &, int)> grow = [&](const QString &dirPath, int depth) {
            const int files = _rng.bounded(4);
            for (int i = 0; i < files; ++i) {
                if (const QString name = freeName(remote, _rng, dirPath); !name.isEmpty()) {
                    remote.insert(joinPath(dirPath, name), static_cast<quint64>(1 + _rng.bounded(40)), char('a' + _rng.bounded(26)));
                }
            }
            if (depth >= 3) {
                return;
            }
            const int dirs = 1 + _rng.bounded(3);
            for (int i = 0; i < dirs; ++i) {
                if (const QString name = freeName(remote, _rng, dirPath); !name.isEmpty()) {
                    remote.mkdir(joinPath(dirPath, name));
                    grow(joinPath(dirPath, name), depth + 1);
                }
            }
        };
        grow({}, 0);
        return remote;
    }

    QString rootId() { return idOfInfo(_space.remote()); }

    bool mayBeReplaced(const QString &path)
    {
        // replacing what something moved out of used to lose that (testReplacedDirectoryKeepsWhatMovedOut)
        return _space.remote().find(path) != nullptr;
    }

    void markAtRisk(const QString &path)
    {
        const FileInfo *info = findDir(_space.remote(), path);
        if (!info) {
            return;
        }
        _atRisk.insert(idOfInfo(*info));
        for (const auto &item : serverItems(*info)) {
            _atRisk.insert(idOfInfo(*item.info));
        }
    }

    /// In Outages mode a name is never reused: a new item taking the name of a gone one replaces it at once, in spite of the held back deletions.
    QString newName(FileInfo &remote, const QString &dirPath)
    {
        if (_mode == Mode::Outages) {
            return QStringLiteral("u%1").arg(++_names);
        }
        return freeName(remote, _rng, dirPath);
    }

    void mutateServer()
    {
        const int operations = 1 + _rng.bounded(4);
        for (int i = 0; i < operations; ++i) {
            mutateOnce();
        }
    }

    void mutateOnce()
    {
        FileInfo &remote = _space.remote();
        const auto items = serverItems(remote);
        QStringList dirs{QString()};
        QStringList files;
        for (const auto &item : items) {
            (item.info->isDir ? dirs : files).append(item.path);
        }
        const auto pickItem = [&]() { return items.isEmpty() ? QString() : items.at(_rng.bounded(items.size())).path; };
        const auto pickDir = [&]() { return dirs.at(_rng.bounded(dirs.size())); };
        const auto contentSize = [&]() { return static_cast<quint64>(1 + _rng.bounded(60)); };
        const auto contentChar = [&]() { return char('a' + _rng.bounded(26)); };

        const int kind = _rng.bounded(100);
        if (kind < 22) {
            const QString dir = pickDir();
            if (const QString name = newName(remote, dir); !name.isEmpty()) {
                remote.insert(joinPath(dir, name), contentSize(), contentChar());
            }
        } else if (kind < 36) {
            const QString dir = pickDir();
            if (const QString name = newName(remote, dir); !name.isEmpty()) {
                remote.mkdir(joinPath(dir, name));
                if (_rng.bounded(2)) {
                    remote.insert(joinPath(joinPath(dir, name), QStringLiteral("x")), contentSize(), contentChar());
                }
            }
        } else if (kind < 52) {
            if (!files.isEmpty()) {
                remote.setContents(files.at(_rng.bounded(files.size())), contentSize(), contentChar());
            }
        } else if (kind < 60) {
            // rename in place
            if (const QString path = pickItem(); !path.isEmpty()) {
                if (const QString name = newName(remote, parentPathOf(path)); !name.isEmpty()) {
                    markAtRisk(path);
                    remote.rename(path, joinPath(parentPathOf(path), name));
                }
            }
        } else if (kind < 65) {
            // a rename that changes the case only
            if (const QString path = pickItem(); !path.isEmpty()) {
                const QString swapped = swapCase(path.mid(path.lastIndexOf(QLatin1Char('/')) + 1));
                markAtRisk(path);
                remote.rename(path, joinPath(parentPathOf(path), swapped));
            }
        } else if (kind < 83) {
            // a move, also of a whole directory, into another directory
            if (const QString path = pickItem(); !path.isEmpty()) {
                const QString target = pickDir();
                const bool intoItself = target == path || target.startsWith(path + QLatin1Char('/'));
                if (!intoItself && target != parentPathOf(path)) {
                    if (const QString name = newName(remote, target); !name.isEmpty()) {
                        markAtRisk(path);
                        remote.rename(path, joinPath(target, name));
                    }
                }
            }
        } else if (kind < 90) {
            if (const QString path = pickItem(); !path.isEmpty()) {
                markAtRisk(path);
                remote.remove(path);
            }
        } else if (kind < 97) {
            // the same name taken by something new: another id, maybe another kind
            if (const QString path = pickItem(); !path.isEmpty() && mayBeReplaced(path) && _mode != Mode::Outages) {
                markAtRisk(path);
                _deletesExcused = true;
                remote.remove(path);
                if (_rng.bounded(2)) {
                    remote.insert(path, contentSize(), contentChar());
                } else {
                    remote.mkdir(path);
                }
            }
        } else {
            // a move over an item of the same name: the old one is gone
            if (const QString path = pickItem(); !path.isEmpty()) {
                const QString target = pickDir();
                const FileInfo *targetDir = findDir(remote, target);
                const QString name = path.mid(path.lastIndexOf(QLatin1Char('/')) + 1);
                const bool intoItself = target == path || target.startsWith(path + QLatin1Char('/'));
                // not onto itself, and not onto an ancestor of the item
                if (!intoItself && target != parentPathOf(path) && targetDir->children.contains(name) && !path.startsWith(joinPath(target, name) + QLatin1Char('/'))
                    && mayBeReplaced(joinPath(target, name)) && _mode != Mode::Outages) {
                    markAtRisk(path);
                    markAtRisk(joinPath(target, name));
                    _deletesExcused = true;
                    remote.rename(path, joinPath(target, name));
                }
            }
        }
    }

    /// A few listed directories fail for several passes in a row.
    void injectOutages()
    {
        auto &errors = fakeAm(_space.account())->errorPaths();
        if (_outageLeft > 0) {
            --_outageLeft;
            return;
        }
        errors.clear();
        if (_rng.bounded(100) < 45) {
            return;
        }
        _outageLeft = 1 + _rng.bounded(5);
        static const QList<int> codes{500, 500, 503, 504, 401};
        QStringList listedDirs;
        for (const auto &item : serverItems(_space.remote())) {
            const auto row = _space.store().item(idOfInfo(*item.info));
            if (item.info->isDir && row && !row->childrenEtag.isNull()) {
                listedDirs.append(item.path);
            }
        }
        const int failing = listedDirs.isEmpty() ? 0 : 1 + _rng.bounded(2);
        for (int i = 0; i < failing; ++i) {
            errors.insert(listedDirs.at(_rng.bounded(listedDirs.size())), codes.at(_rng.bounded(codes.size())));
        }
        if (_rng.bounded(100) < 5) {
            errors.insert(QString(), 500);
        }
    }

    void injectFailures()
    {
        auto &errors = fakeAm(_space.account())->errorPaths();
        if (_rng.bounded(100) < 55 && !_lastFailures.isEmpty()) {
            // the same outage as in the last pass, so that failed passes come consecutively
            errors = _lastFailures;
            return;
        }
        errors.clear();
        if (_rng.bounded(100) < 40) {
            // a quiet pass
            _lastFailures = errors;
            return;
        }
        static const QList<int> codes{500, 500, 500, 503, 503, 504, 504, 404, 404, 403, 401};
        for (const auto &item : serverItems(_space.remote())) {
            const auto row = _space.store().item(idOfInfo(*item.info));
            const bool listed = row && !row->childrenEtag.isNull();
            if (item.info->isDir && _rng.bounded(100) < (listed ? 35 : 8)) {
                const int code = codes.at(_rng.bounded(codes.size()));
                errors.insert(item.path, code);
                if (code == 403 || code == 404) {
                    markAtRisk(item.path);
                    _deletesExcused = true;
                }
            }
        }
        if (_rng.bounded(100) < 4) {
            errors.insert(QString(), 500);
        }
        _lastFailures = errors;
    }

    /// The stored live directories that have no listed directory below them: enumerating one of them cannot make a stale listed descendant look current.
    QList<StoredItem> leafDirectories()
    {
        auto &store = _space.store();
        QList<StoredItem> leaves;
        for (const auto &row : store.workingSet({}, -1)) {
            if (!row.isDir) {
                continue;
            }
            bool listedBelow = false;
            QStringList pending{row.id};
            while (!pending.isEmpty() && !listedBelow) {
                for (const auto &child : store.children(pending.takeLast(), {}, -1)) {
                    if (child.isDir) {
                        listedBelow = listedBelow || !child.childrenEtag.isNull();
                        pending.append(child.id);
                    }
                }
            }
            Q_UNUSED(listedBelow)
            leaves.append(row);
        }
        // the ids are random: the order must not depend on them, or a seed would not repeat
        std::sort(leaves.begin(), leaves.end(), [&](const StoredItem &a, const StoredItem &b) { return store.relativePath(a.id) < store.relativePath(b.id); });
        return leaves;
    }

    /// What enumerateItems() and fetchContents() write, from the server's state now. Skipped when the store's path no longer names that item.
    void writeLikeAnotherWriter(bool whileWalking = false)
    {
        _deletesExcused = true;
        auto &store = _space.store();
        const auto byPath = [&](const StoredItem &a, const StoredItem &b) { return store.relativePath(a.id) < store.relativePath(b.id); };
        // while a pass walks, the server may change under it: a file is edited, then another writer stores that newer version
        const auto editWhileWalking = [&](const QString &path) {
            if (whileWalking && _rng.bounded(100) < 60) {
                _space.remote().setContents(path, static_cast<quint64>(70 + _rng.bounded(30)), char('a' + _rng.bounded(26)));
                _serverChangedWhileWalking = true;
            }
        };
        if (_rng.bounded(2)) {
            auto leaves = leafDirectories();
            QList<StoredItem> listedLeaves;
            std::copy_if(leaves.cbegin(), leaves.cend(), std::back_inserter(listedLeaves), [](const StoredItem &row) { return !row.childrenEtag.isNull(); });
            if (!listedLeaves.isEmpty() && _rng.bounded(100) < 75) {
                leaves = listedLeaves;
            }
            if (leaves.isEmpty()) {
                return;
            }
            const auto &dir = leaves.at(_rng.bounded(leaves.size()));
            const auto path = store.relativePath(dir.id);
            FileInfo *info = path ? findDir(_space.remote(), *path) : nullptr;
            if (!info || !info->isDir || idOfInfo(*info) != dir.id) {
                return;
            }
            for (const auto &child : info->children) {
                if (!child.isDir) {
                    editWhileWalking(joinPath(*path, child.name));
                    break;
                }
            }
            const auto result = applyListings(&store, *store.space(spaceId), {enumerationOf(store, *info)}, ApplyOptions{});
            if (result.ok && !result.skipped && !result.childrenEtagHeld) {
                _everListed.insert(dir.id);
                for (const auto &child : info->children) {
                    if (!child.isDir) {
                        _written.insert(idOfInfo(child), etagOfInfo(child));
                    }
                }
            }
        } else {
            QList<StoredItem> files;
            QList<StoredItem> outdated;
            for (const auto &row : store.workingSet({}, -1)) {
                if (row.isDir) {
                    continue;
                }
                files.append(row);
                const auto path = store.relativePath(row.id);
                const FileInfo *info = path ? _space.remote().find(*path) : nullptr;
                if (info && !info->isDir && idOfInfo(*info) == row.id && etagOfInfo(*info) != row.etag) {
                    outdated.append(row);
                }
            }
            if (!outdated.isEmpty() && _rng.bounded(100) < 70) {
                files = outdated;
            }
            if (files.isEmpty()) {
                return;
            }
            std::sort(files.begin(), files.end(), byPath);
            auto row = files.at(_rng.bounded(files.size()));
            const auto path = store.relativePath(row.id);
            if (!path || !_space.remote().find(*path)) {
                return;
            }
            editWhileWalking(*path);
            const FileInfo *info = _space.remote().find(*path);
            if (info->isDir || idOfInfo(*info) != row.id) {
                return;
            }
            row.size = static_cast<qint64>(info->contentSize);
            row.etag = etagOfInfo(*info);
            row.mtime = info->lastModifiedInSecondsUTC();
            store.upsert(row);
            _written.insert(row.id, row.etag);
        }
    }

    /** Not while a directory answers 403 or 404 (it may become unlisted): when a writer committed in its subtree meanwhile, the
     * unlisting leaves the children behind and no later pass removes them (see testUnlistedDirectoryLosesItsChildrenDespiteAWriter).
     */
    bool writersMayRun()
    {
        if (_mode == Mode::Clean || _mode == Mode::Outages) {
            return false;
        }
        return true;
    }

    QString syncReplica(QStringList *deleted = nullptr)
    {
        if (!_replica.follow(deleted)) {
            return context() + QStringLiteral("the anchor expired");
        }
        return {};
    }

    /// One pass and what must hold after any pass. Empty when all is well.
    QString runPass(bool convergence, QStringList *deleted = nullptr)
    {
        auto &store = _space.store();
        if (const auto problem = syncReplica(); !problem.isEmpty()) {
            return problem;
        }
        const QString lastRootEtagBefore = _space.lastRootEtag();
        const qint64 seqBefore = store.currentSeq();

        // another writer commits while the walk is under way
        bool writerFired = false;
        _serverChangedWhileWalking = false;
        _space.onRequest = nullptr;
        if (writersMayRun() && !convergence && _rng.bounded(100) < 50) {
            const int fireAt = 2 + _rng.bounded(4);
            // the hook is copied for each request: the count is shared
            const auto requests = std::make_shared<int>(0);
            _space.onRequest = [this, fireAt, requests, &writerFired](const QString &) {
                if (++*requests == fireAt) {
                    writerFired = true;
                    writeLikeAnotherWriter(/*whileWalking=*/true);
                }
            };
        }
        const bool finished = _space.scan();
        _space.onRequest = nullptr;
        if (!finished) {
            return context() + QStringLiteral("the pass did not finish, or two live rows have the same (parent, name)");
        }
        const bool complete = !_space.lastError && !_space.scanner().followUpNeeded() && !_serverChangedWhileWalking;
        if (qEnvironmentVariableIsSet("FP_MODEL_TRACE")) {
            qWarning().noquote() << context() << "error" << int(_space.lastError.code) << "followUp" << _space.scanner().followUpNeeded() << "writer" << writerFired
                                 << "failing" << fakeAm(_space.account())->errorPaths() << "requests" << propfindPaths(_space.requests);
        }
        _writersFired += writerFired ? 1 : 0;
        ++(complete ? _completePasses : _failedPasses);
        _skippedPasses += (!_space.lastError && _space.scanner().followUpNeeded()) ? 1 : 0;

        // the change feed: the replica built from changesSince() alone is the store
        QStringList deliveredDeletes;
        const auto now = store.workingSet({}, -1);
        const int events = _replica.eventsTo(now);
        if (const auto problem = syncReplica(&deliveredDeletes); !problem.isEmpty()) {
            return problem;
        }
        if (const auto difference = _replica.differenceTo(now); !difference.isEmpty()) {
            return context() + QStringLiteral("the change feed lost an update: ") + difference;
        }
        if (deleted) {
            deleted->append(deliveredDeletes);
        }
        // deletions are held back while listings fail, the first passes
        const bool rootFailed = fakeAm(_space.account())->errorPaths().contains(QString()) && _space.lastError;
        if (_space.lastError && !rootFailed) {
            ++_consecutiveFailedPasses;
            if (_mode == Mode::Outages && _consecutiveFailedPasses < RemoteChangeScanner::FailedPassesBeforeTombstones && !_deletesExcused && !deliveredDeletes.isEmpty()) {
                return context() + QStringLiteral("%1 items were deleted in failed pass %2, which holds deletions back").arg(deliveredDeletes.size()).arg(_consecutiveFailedPasses);
            }
        }
        // exactly one change event per row that changed: a move is one update, not a delete and an add
        if (!writerFired && store.currentSeq() - seqBefore != events) {
            return context() + QStringLiteral("%1 change numbers taken for %2 changed rows").arg(store.currentSeq() - seqBefore).arg(events);
        }
        if (!writerFired && _space.lastChanged != (store.currentSeq() != seqBefore)) {
            return context() + QStringLiteral("finished(changed = %1) with seq %2 -> %3").arg(_space.lastChanged).arg(seqBefore).arg(store.currentSeq());
        }
        if (const auto problem = checkStructure(); !problem.isEmpty()) {
            return context() + problem;
        }
        for (auto it = _written.cbegin(); it != _written.cend(); ++it) {
            const auto row = store.item(it.key());
            if (row && row->etag != it.value()) {
                return context() + QStringLiteral("the pass took back what another writer stored: %1 has etag %2, not %3").arg(row->name, row->etag, it.value());
            }
        }
        _written.clear();
        if (!complete && !writerFired) {
            // an incomplete pass is not recorded: the next one starts from the same last_root_etag
            if (_space.lastRootEtag() != lastRootEtagBefore) {
                return context() + QStringLiteral("an incomplete pass wrote last_root_etag");
            }
        }
        if (complete) {
            _consecutiveFailedPasses = 0;
            _deletesExcused = false;
            if (_space.lastRootEtag() != etagOfInfo(_space.remote())) {
                return context() + QStringLiteral("a complete pass left last_root_etag %1, the server has %2").arg(_space.lastRootEtag(), etagOfInfo(_space.remote()));
            }
            if (_mode == Mode::Clean) {
                updateListedModel();
            }
            QSet<QString> ids;
            if (const auto problem = checkTree(&ids); !problem.isEmpty()) {
                return context() + problem;
            }
            if (_mode == Mode::Clean) {
                for (const auto &id : std::as_const(deliveredDeletes)) {
                    if (ids.contains(id)) {
                        return context() + QStringLiteral("a delete was delivered for %1, which still exists").arg(id);
                    }
                }
            }
        }
        return {};
    }

    /// A directory stays listed if its parent does and it is still below it; anything else is unlisted when it comes back.
    void updateListedModel()
    {
        QSet<QString> reachable{rootId()};
        std::function<void(const FileInfo &)> walk = [&](const FileInfo &dir) {
            for (const auto &child : dir.children) {
                if (child.isDir && _listed.contains(idOfInfo(child)) && _listed.contains(idOfInfo(dir))) {
                    reachable.insert(idOfInfo(child));
                    walk(child);
                }
            }
        };
        walk(_space.remote());
        _listed = reachable;
    }

    /// Structure that holds after every pass, whatever failed.
    QString checkStructure()
    {
        auto &store = _space.store();
        const auto root = store.item(rootId());
        if (!root || root->parentId != rootContainerId() || root->name != folderName) {
            return QStringLiteral("the root row is not as SpaceBackend::start() left it");
        }
        QSet<QString> keys;
        for (const auto &row : store.workingSet({}, -1)) {
            if (row.id == rootId()) {
                continue;
            }
            const auto parent = store.item(row.parentId);
            if (!parent || !parent->isDir) {
                return QStringLiteral("%1 %2 lives under %3, which is gone or no directory").arg(row.id, row.name, row.parentId);
            }
            const QString key = row.parentId + QChar::Null + clashKey(row.name);
            if (keys.contains(key)) {
                return QStringLiteral("two live rows named like %1 under %2").arg(row.name, row.parentId);
            }
            keys.insert(key);
        }
        return {};
    }

    /** The live rows are the server's tree, restricted to the listed directories (an unlisted directory is there, but empty).
     *
     * ids receives the ids of that tree.
     */
    QString checkTree(QSet<QString> *ids)
    {
        auto &store = _space.store();
        ids->clear();
        ids->insert(rootId());
        QString problem;
        const auto isListed = [&](const FileInfo &dir) {
            const auto row = store.item(idOfInfo(dir));
            if (_mode == Mode::Clean && row && row->isDir && _listed.contains(idOfInfo(dir)) == row->childrenEtag.isNull()) {
                problem = QStringLiteral("%1 is %2listed in the store").arg(dir.name, row->childrenEtag.isNull() ? QStringLiteral("un") : QString());
            }
            return row && !row->childrenEtag.isNull();
        };
        const auto rootRow = store.item(rootId());
        if (!rootRow || rootRow->etag != etagOfInfo(_space.remote())) {
            return QStringLiteral("the root row has the etag %1").arg(rootRow ? rootRow->etag : QStringLiteral("(none)"));
        }
        _unlistedDirs = 0;
        std::function<void(const FileInfo &, const QString &)> check = [&](const FileInfo &dir, const QString &path) {
            if (!problem.isEmpty()) {
                return;
            }
            const bool listed = isListed(dir);
            _unlistedDirs += listed ? 0 : 1;
            const auto stored = store.children(idOfInfo(dir), {}, -1);
            if (!listed) {
                if (!stored.isEmpty()) {
                    problem = QStringLiteral("the unlisted directory '%1' has %2 live children, first '%3'").arg(path).arg(stored.size()).arg(stored.first().name);
                }
                return;
            }
            if (store.item(idOfInfo(dir))->childrenEtag != etagOfInfo(dir)) {
                problem = QStringLiteral("the listed directory '%1' has children_etag %2, the server's etag is %3")
                              .arg(path, store.item(idOfInfo(dir))->childrenEtag, etagOfInfo(dir));
                return;
            }
            QSet<QString> serverIds;
            for (const auto &child : dir.children) {
                const QString childPath = joinPath(path, child.name);
                serverIds.insert(idOfInfo(child));
                ids->insert(idOfInfo(child));
                const auto row = store.item(idOfInfo(child));
                if (!row) {
                    problem = QStringLiteral("'%1' is missing in the store").arg(childPath);
                    return;
                }
                if (row->parentId != idOfInfo(dir) || row->name != child.name || row->isDir != child.isDir || row->etag != etagOfInfo(child)
                    || (!child.isDir && row->size != static_cast<qint64>(child.contentSize))) {
                    problem = QStringLiteral("'%1' differs: stored %2 under %3, etag %4, size %5").arg(childPath, row->name, row->parentId, row->etag).arg(row->size);
                    return;
                }
                if (child.isDir) {
                    check(child, childPath);
                }
            }
            for (const auto &row : stored) {
                if (!serverIds.contains(row.id)) {
                    problem = QStringLiteral("'%1' is stored but not on the server under '%2'").arg(row.name, path);
                    return;
                }
            }
        };
        check(_space.remote(), QString());
        if (problem.isEmpty() && store.workingSet({}, -1).size() != ids->size()) {
            problem = QStringLiteral("the store has %1 live rows, the tree %2").arg(store.workingSet({}, -1).size()).arg(ids->size());
        }
        return problem;
    }

    Mode _mode;
    quint32 _seed;
    QRandomGenerator _rng;
    Space _space;
    Replica _replica;
    int _round = 0;
    int _pass = 0;
    int _completePasses = 0;
    int _failedPasses = 0;
    int _skippedPasses = 0;
    int _writersFired = 0;
    int _unlistedDirs = 0;
    /// Clean mode: the directories that must be listed
    QSet<QString> _listed;
    /// the directories that were listed at some time
    QSet<QString> _everListed;
    /// items (and what was below them) that moved, were deleted or replaced, or failed with 403 or 404
    QSet<QString> _atRisk;
    /// file id -> the etag another writer stored since the last pass: no pass may take it back
    QHash<QString, QString> _written;
    bool _serverChangedWhileWalking = false;
    QHash<QString, int> _lastFailures;
    int _outageLeft = 0;
    int _names = 0;
    /// consecutive passes with a failed listing, as the scanner counts them
    int _consecutiveFailedPasses = 0;
    /// something that deletes in spite of failed listings happened since the last complete pass: same-name replacement, unlisting, another writer
    bool _deletesExcused = false;
    QSet<QString> _expectedIds;
};

}

class TestRemoteChangeScanner : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testUnchangedRootEtagIsOnePropfind()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A")}));
        const QString rootEtag = QString::fromUtf8(space.remote().etag);
        QCOMPARE(space.lastRootEtag(), rootEtag);
        const qint64 seq = space.store().currentSeq();
        const int walks = space.walkingCount;

        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QVERIFY(!space.lastChanged);
        QCOMPARE(space.requests.size(), 1);
        QCOMPARE(space.requests.first().verb, QByteArray("PROPFIND"));
        QCOMPARE(space.requests.first().path, QString());
        QCOMPARE(space.requests.first().depth, QByteArray("1"));
        QCOMPARE(space.store().currentSeq(), seq);
        QCOMPARE(space.walkingCount, walks);
        QCOMPARE(space.lastRootEtag(), rootEtag);
    }

    void testOnlyChangedListedDirectoriesAreWalked()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        // A and C listed, B and S not
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("C")}));
        QVERIFY(!space.row(QStringLiteral("B/b1")));
        const QString oldBEtag = space.row(QStringLiteral("B"))->etag;

        space.remote().setContents(QStringLiteral("A/a1"), 10_B);
        space.remote().setContents(QStringLiteral("B/b1"), 10_B);
        const int walks = space.walkingCount;
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QVERIFY(space.lastChanged);
        QCOMPARE(space.walkingCount, walks + 1);

        // the root and A; not the unlisted B, not the unchanged C
        QCOMPARE(propfindPaths(space.requests), QStringList({QString(), QStringLiteral("A")}));
        QCOMPARE(space.row(QStringLiteral("A/a1"))->size, 10);
        // the unlisted directory just gets its new etag
        QCOMPARE(space.row(QStringLiteral("B"))->etag, QString::fromUtf8(space.remote().find(QStringLiteral("B"))->etag));
        QVERIFY(space.row(QStringLiteral("B"))->etag != oldBEtag);
        QVERIFY(space.row(QStringLiteral("B"))->childrenEtag.isNull());
        QVERIFY(!space.row(QStringLiteral("B/b1")));
        // A's children_etag follows
        QCOMPARE(space.row(QStringLiteral("A"))->childrenEtag, QString::fromUtf8(space.remote().find(QStringLiteral("A"))->etag));
        QCOMPARE(space.lastRootEtag(), QString::fromUtf8(space.remote().etag));
    }

    void testNestedChangeWalksThePath()
    {
        FileInfo remote;
        remote.mkdir(QStringLiteral("A"));
        remote.mkdir(QStringLiteral("A/sub"));
        remote.insert(QStringLiteral("A/sub/f"), 4_B);
        remote.insert(QStringLiteral("A/g"), 4_B);
        Space space(remote);
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("A/sub")}));

        space.remote().setContents(QStringLiteral("A/sub/f"), 9_B);
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QCOMPARE(propfindPaths(space.requests), QStringList({QString(), QStringLiteral("A"), QStringLiteral("A/sub")}));
        QCOMPARE(space.row(QStringLiteral("A/sub/f"))->size, 9);
    }

    void testRemoteAdd()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A")}));
        const QByteArray anchor = space.store().currentAnchor();

        space.remote().insert(QStringLiteral("A/new"), 7_B);
        space.remote().mkdir(QStringLiteral("A/newdir"));
        QVERIFY(space.scan());
        QVERIFY(space.lastChanged);

        const auto added = space.row(QStringLiteral("A/new"));
        QVERIFY(added);
        QCOMPARE(added->parentId, idOf(space.remote(), QStringLiteral("A")));
        QCOMPARE(added->name, QStringLiteral("new"));
        QCOMPARE(added->size, 7);
        QCOMPARE(added->spaceId, spaceId);
        const auto dir = space.row(QStringLiteral("A/newdir"));
        QVERIFY(dir && dir->isDir);
        QVERIFY(dir->childrenEtag.isNull());

        const auto batch = space.store().changesSince(anchor, 100);
        QCOMPARE(batch.updated.size(), 2);
        QVERIFY(batch.deletedIds.isEmpty());
    }

    void testRemoteEdit()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A")}));
        const QByteArray anchor = space.store().currentAnchor();

        space.remote().setContents(QStringLiteral("A/a1"), 33_B);
        space.remote().find(QStringLiteral("A/a1"))->checksums = "SHA1:0123456789abcdef";
        QVERIFY(space.scan());

        const auto edited = space.row(QStringLiteral("A/a1"));
        QCOMPARE(edited->size, 33);
        QCOMPARE(edited->etag, QString::fromUtf8(space.remote().find(QStringLiteral("A/a1"))->etag));
        QCOMPARE(edited->checksum, QByteArray("SHA1:0123456789abcdef"));
        const auto batch = space.store().changesSince(anchor, 100);
        // the file only: a directory's etag is not wire-visible
        QCOMPARE(batch.updated.size(), 1);
        QCOMPARE(batch.updated.first().id, edited->id);
    }

    void testRemoteRename()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A")}));
        const QString id = idOf(space.remote(), QStringLiteral("A/a2"));
        const QByteArray anchor = space.store().currentAnchor();

        space.remote().rename(QStringLiteral("A/a2"), QStringLiteral("A/renamed"));
        QVERIFY(space.scan());

        const auto row = space.store().item(id);
        QVERIFY(row);
        QCOMPARE(row->name, QStringLiteral("renamed"));
        const auto batch = space.store().changesSince(anchor, 100);
        QCOMPARE(batch.updated.size(), 1);
        QCOMPARE(batch.updated.first().id, id);
        QVERIFY(batch.deletedIds.isEmpty());
    }

    void testRemoteMoveIsOneUpdate()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("C")}));
        const QString id = idOf(space.remote(), QStringLiteral("A/a1"));
        const QByteArray anchor = space.store().currentAnchor();

        space.remote().rename(QStringLiteral("A/a1"), QStringLiteral("C/moved"));
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));

        const auto row = space.store().item(id);
        QVERIFY(row);
        QCOMPARE(row->parentId, idOf(space.remote(), QStringLiteral("C")));
        QCOMPARE(row->name, QStringLiteral("moved"));
        const auto batch = space.store().changesSince(anchor, 100);
        QCOMPARE(batch.updated.size(), 1);
        QCOMPARE(batch.updated.first().id, id);
        QVERIFY(batch.deletedIds.isEmpty());
    }

    void testMoveOfAListedDirectoryKeepsItsChildren()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("C")}));
        const QString aId = idOf(space.remote(), QStringLiteral("A"));
        const QString a1Id = idOf(space.remote(), QStringLiteral("A/a1"));

        space.remote().rename(QStringLiteral("A"), QStringLiteral("C/A"));
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QCOMPARE(space.store().item(aId)->parentId, idOf(space.remote(), QStringLiteral("C")));
        // its children are untouched: same parent id
        QVERIFY(space.store().item(a1Id));
        QCOMPARE(space.store().relativePath(a1Id), QStringLiteral("C/A/a1"));
    }

    void testRemoteDeleteTombstonesTheSubtree()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A")}));
        const QString aId = idOf(space.remote(), QStringLiteral("A"));
        const QString a1Id = idOf(space.remote(), QStringLiteral("A/a1"));
        const QString a2Id = idOf(space.remote(), QStringLiteral("A/a2"));
        const QString b1Id = idOf(space.remote(), QStringLiteral("B/b1"));
        const QByteArray anchor = space.store().currentAnchor();

        space.remote().remove(QStringLiteral("A"));
        space.remote().remove(QStringLiteral("B/b1"));
        QVERIFY(space.scan());
        QVERIFY(space.lastChanged);

        QVERIFY(!space.store().item(aId));
        QVERIFY(!space.store().item(a1Id));
        QVERIFY(!space.store().item(a2Id));
        QVERIFY(space.store().item(aId, /*includeDeleted=*/true)->deleted);
        // B is unlisted: its children were never stored
        QVERIFY(!space.store().item(b1Id, true));
        const auto batch = space.store().changesSince(anchor, 100);
        QCOMPARE(QSet<QString>(batch.deletedIds.cbegin(), batch.deletedIds.cend()), QSet<QString>({aId, a1Id, a2Id}));
    }

    void testFailedListingKeepsLastRootEtag()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("C")}));
        const QString lastRootEtag = space.lastRootEtag();
        const QString c1Id = idOf(space.remote(), QStringLiteral("C/c1"));
        const QString c2Id = idOf(space.remote(), QStringLiteral("C/c2"));
        const QString cChildrenEtag = space.row(QStringLiteral("C"))->childrenEtag;
        const QString aChildrenEtag = space.row(QStringLiteral("A"))->childrenEtag;
        const QString a2Before = idOf(space.remote(), QStringLiteral("A/a2"));

        space.remote().insert(QStringLiteral("A/new"), 3_B);
        space.remote().remove(QStringLiteral("A/a2"));
        space.remote().remove(QStringLiteral("C/c1"));
        fakeAm(space.account())->errorPaths().insert(QStringLiteral("C"), 500);
        QVERIFY(space.scan());
        QCOMPARE(space.lastError.code, ErrorCode::CannotSynchronize);
        QCOMPARE(propfindPaths(space.requests), QStringList({QString(), QStringLiteral("A"), QStringLiteral("C")}));

        // last_root_etag untouched: the next poll retries
        QCOMPARE(space.lastRootEtag(), lastRootEtag);
        // the upserts of what was listed are committed and delivered
        QVERIFY(space.lastChanged);
        QVERIFY(space.row(QStringLiteral("A/new")));
        // but nothing is deleted on the strength of a partial view
        QVERIFY(space.store().item(a2Before));
        QVERIFY(space.store().item(c1Id));
        QVERIFY(space.store().item(c2Id));
        QCOMPARE(space.row(QStringLiteral("C"))->childrenEtag, cChildrenEtag);
        // no children_etag was recorded, not even for A, so the next pass lists A again
        QCOMPARE(space.row(QStringLiteral("A"))->childrenEtag, aChildrenEtag);

        fakeAm(space.account())->errorPaths().clear();
        space.requests.clear();
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QCOMPARE(propfindPaths(space.requests), QStringList({QString(), QStringLiteral("A"), QStringLiteral("C")}));
        QVERIFY(!space.store().item(a2Before));
        QVERIFY(!space.store().item(c1Id));
        QCOMPARE(space.lastRootEtag(), QString::fromUtf8(space.remote().etag));
        QCOMPARE(space.row(QStringLiteral("A"))->childrenEtag, QString::fromUtf8(space.remote().find(QStringLiteral("A"))->etag));
    }

    void testMoveIntoAFailedDirectoryLosesNothing()
    {
        // a listed D moves from A to C while C's listing fails: nothing may be tombstoned
        FileInfo remote;
        remote.mkdir(QStringLiteral("A"));
        remote.mkdir(QStringLiteral("A/D"));
        remote.insert(QStringLiteral("A/D/d1"), 4_B);
        remote.insert(QStringLiteral("A/D/d2"), 4_B);
        remote.mkdir(QStringLiteral("C"));
        remote.insert(QStringLiteral("C/c1"), 4_B);
        Space space(remote);
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("A/D"), QStringLiteral("C")}));
        const QString dId = idOf(space.remote(), QStringLiteral("A/D"));
        const QString d1Id = idOf(space.remote(), QStringLiteral("A/D/d1"));
        QVERIFY(space.store().item(d1Id));
        const QByteArray anchor = space.store().currentAnchor();

        space.remote().rename(QStringLiteral("A/D"), QStringLiteral("C/D"));
        fakeAm(space.account())->errorPaths().insert(QStringLiteral("C"), 500);
        QVERIFY(space.scan());
        QCOMPARE(space.lastError.code, ErrorCode::CannotSynchronize);
        QVERIFY(space.store().item(dId));
        QVERIFY(space.store().item(d1Id));
        QVERIFY(space.store().changesSince(anchor, 100).deletedIds.isEmpty());

        fakeAm(space.account())->errorPaths().clear();
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QCOMPARE(space.store().item(dId)->parentId, idOf(space.remote(), QStringLiteral("C")));
        QVERIFY(space.store().item(d1Id));
        QCOMPARE(space.store().relativePath(d1Id), QStringLiteral("C/D/d1"));
        // D stays listed: a later change inside it is still found
        QVERIFY(!space.store().item(dId)->childrenEtag.isNull());
        const auto batch = space.store().changesSince(anchor, 100);
        QVERIFY(batch.deletedIds.isEmpty());
        QCOMPARE(idsOf(batch.updated), QStringList({dId}));

        space.remote().insert(QStringLiteral("C/D/d3"), 1_B);
        QVERIFY(space.scan());
        QVERIFY(space.row(QStringLiteral("C/D/d3")));
    }

    void testPermanentlyFailingDirectory()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("C"), QStringLiteral("S")}));
        const QString lastRootEtag = space.lastRootEtag();
        const QString a2Id = idOf(space.remote(), QStringLiteral("A/a2"));
        const QString cChildrenEtag = space.row(QStringLiteral("C"))->childrenEtag;
        const qint64 c1Size = space.row(QStringLiteral("C/c1"))->size;
        space.remote().remove(QStringLiteral("A/a2"));
        space.remote().setContents(QStringLiteral("S/s1"), 77_B);
        space.remote().setContents(QStringLiteral("C/c1"), 5_B);
        fakeAm(space.account())->errorPaths().insert(QStringLiteral("C"), 500);

        for (int pass = 1; pass <= 2; ++pass) {
            space.requests.clear();
            QVERIFY(space.scan());
            QCOMPARE(space.lastError.code, ErrorCode::CannotSynchronize);
            // the walk goes on past C into its later sibling
            QCOMPARE(propfindPaths(space.requests), QStringList({QString(), QStringLiteral("A"), QStringLiteral("C"), QStringLiteral("S")}));
            QCOMPARE(space.row(QStringLiteral("S/s1"))->size, 77);
            // deletions held back, nothing marked listed
            QVERIFY2(space.store().item(a2Id), qPrintable(QString::number(pass)));
            QCOMPARE(space.lastRootEtag(), lastRootEtag);
            QCOMPARE(space.row(QStringLiteral("C"))->childrenEtag, cChildrenEtag);
        }

        // the third failing pass delivers the deletions elsewhere
        space.requests.clear();
        QVERIFY(space.scan());
        QCOMPARE(space.lastError.code, ErrorCode::CannotSynchronize);
        QVERIFY(!space.store().item(a2Id));
        QCOMPARE(space.row(QStringLiteral("A"))->childrenEtag, QString::fromUtf8(space.remote().find(QStringLiteral("A"))->etag));
        QCOMPARE(space.row(QStringLiteral("S"))->childrenEtag, QString::fromUtf8(space.remote().find(QStringLiteral("S"))->etag));
        // C and the path to it stay unlisted-looking; C's own rows are untouched
        QCOMPARE(space.row(QStringLiteral("C"))->childrenEtag, cChildrenEtag);
        QCOMPARE(space.row(QStringLiteral("C/c1"))->size, c1Size);
        QCOMPARE(space.lastRootEtag(), lastRootEtag);

        // and the scan keeps coming back to C without completing
        space.requests.clear();
        QVERIFY(space.scan());
        QCOMPARE(space.lastError.code, ErrorCode::CannotSynchronize);
        QCOMPARE(propfindPaths(space.requests), QStringList({QString(), QStringLiteral("C")}));
        QCOMPARE(space.lastRootEtag(), lastRootEtag);

        // recovered: complete, and the count starts over
        fakeAm(space.account())->errorPaths().clear();
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QCOMPARE(space.row(QStringLiteral("C/c1"))->size, 5);
        QCOMPARE(space.lastRootEtag(), QString::fromUtf8(space.remote().etag));
        const QString a1Id = idOf(space.remote(), QStringLiteral("A/a1"));
        space.remote().remove(QStringLiteral("A/a1"));
        space.remote().setContents(QStringLiteral("C/c2"), 5_B);
        fakeAm(space.account())->errorPaths().insert(QStringLiteral("C"), 500);
        QVERIFY(space.scan());
        QVERIFY(space.store().item(a1Id));
    }

    void testNotAuthenticatedKeepsQueuedDirectoriesReachable()
    {
        FileInfo remote;
        remote.mkdir(QStringLiteral("A"));
        remote.mkdir(QStringLiteral("A/Q"));
        remote.insert(QStringLiteral("A/Q/q1"), 4_B);
        remote.insert(QStringLiteral("A/a1"), 4_B);
        remote.mkdir(QStringLiteral("C"));
        remote.insert(QStringLiteral("C/c1"), 4_B);
        Space space(remote);
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("A/Q"), QStringLiteral("C")}));
        QVERIFY(space.row(QStringLiteral("A/Q/q1")));
        // three failing passes: deletions and children_etag are applied from now on
        space.remote().setContents(QStringLiteral("C/c1"), 5_B);
        fakeAm(space.account())->errorPaths().insert(QStringLiteral("C"), 500);
        for (int i = 0; i < RemoteChangeScanner::FailedPassesBeforeTombstones; ++i) {
            QVERIFY(space.scan());
        }

        // a change below A/Q; the token expires as the walk reaches C, before A/Q is listed
        space.remote().setContents(QStringLiteral("A/Q/q1"), 99_B);
        fakeAm(space.account())->errorPaths().insert(QStringLiteral("C"), 401);
        space.requests.clear();
        QVERIFY(space.scan());
        QCOMPARE(space.lastError.code, ErrorCode::NotAuthenticated);
        // distinct paths: the network layer re-sends a 401 request while it refreshes credentials
        auto listed = propfindPaths(space.requests);
        listed.removeDuplicates();
        QCOMPARE(listed, QStringList({QString(), QStringLiteral("A"), QStringLiteral("C")}));
        // A/Q was queued, not listed: A keeps its old children_etag, so a later pass gets there
        QVERIFY(space.row(QStringLiteral("A"))->childrenEtag != QString::fromUtf8(space.remote().find(QStringLiteral("A"))->etag));

        fakeAm(space.account())->errorPaths().clear();
        space.requests.clear();
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QVERIFY(propfindPaths(space.requests).contains(QStringLiteral("A/Q")));
        QCOMPARE(space.row(QStringLiteral("A/Q/q1"))->size, 99);
        QCOMPARE(space.lastRootEtag(), QString::fromUtf8(space.remote().etag));
    }

    void testForbiddenDirectoryBecomesUnlisted()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("C")}));
        const QString cId = idOf(space.remote(), QStringLiteral("C"));
        const QString c1Id = idOf(space.remote(), QStringLiteral("C/c1"));
        const QString c2Id = idOf(space.remote(), QStringLiteral("C/c2"));
        const QString a2Id = idOf(space.remote(), QStringLiteral("A/a2"));
        space.remote().remove(QStringLiteral("A/a2"));
        space.remote().setContents(QStringLiteral("C/c1"), 5_B);
        fakeAm(space.account())->errorPaths().insert(QStringLiteral("C"), 403);

        QVERIFY(space.scan());
        // not a failure: the pass completes
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QCOMPARE(space.lastRootEtag(), QString::fromUtf8(space.remote().etag));
        QVERIFY(!space.store().item(a2Id));
        // C stays, unlisted and empty in the store
        QVERIFY(space.store().item(cId));
        QVERIFY(space.store().item(cId)->childrenEtag.isNull());
        QVERIFY(!space.store().item(c1Id));
        QVERIFY(!space.store().item(c2Id));

        // unlisted: later changes inside it are not walked
        fakeAm(space.account())->errorPaths().clear();
        space.remote().setContents(QStringLiteral("C/c2"), 6_B);
        space.requests.clear();
        QVERIFY(space.scan());
        QVERIFY(!space.lastError);
        QCOMPARE(propfindPaths(space.requests), QStringList({QString()}));
    }

    void testPersistent404MakesDirectoryUnlisted()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("C")}));
        const QString cId = idOf(space.remote(), QStringLiteral("C"));
        const QString c1Id = idOf(space.remote(), QStringLiteral("C/c1"));
        const QString a2Id = idOf(space.remote(), QStringLiteral("A/a2"));
        const QString lastRootEtag = space.lastRootEtag();
        space.remote().remove(QStringLiteral("A/a2"));
        space.remote().setContents(QStringLiteral("C/c1"), 5_B);
        // the root lists C, but C's own listing answers 404
        fakeAm(space.account())->errorPaths().insert(QStringLiteral("C"), 404);

        for (int pass = 1; pass <= 2; ++pass) {
            QVERIFY(space.scan());
            QCOMPARE(space.lastError.code, ErrorCode::NoSuchItem);
            // transient: C keeps its rows, deletions are held back
            QVERIFY(!space.store().item(cId)->childrenEtag.isNull());
            QVERIFY(space.store().item(c1Id));
            QVERIFY(space.store().item(a2Id));
            QCOMPARE(space.lastRootEtag(), lastRootEtag);
        }
        // the third pass treats it like a 403, and completes
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QVERIFY(space.store().item(cId));
        QVERIFY(space.store().item(cId)->childrenEtag.isNull());
        QVERIFY(!space.store().item(c1Id));
        QVERIFY(!space.store().item(a2Id));
        QCOMPARE(space.lastRootEtag(), QString::fromUtf8(space.remote().etag));
    }

    void testSameNameReplacementDuringAnIncompletePass()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("C")}));
        const QString aId = idOf(space.remote(), QStringLiteral("A"));
        const QString oldId = idOf(space.remote(), QStringLiteral("A/a1"));
        const QString a2Id = idOf(space.remote(), QStringLiteral("A/a2"));
        space.remote().remove(QStringLiteral("A/a1"));
        space.remote().insert(QStringLiteral("A/a1"), 5_B);
        space.remote().remove(QStringLiteral("A/a2"));
        space.remote().insert(QStringLiteral("A/A2"), 5_B);
        const QString newId = idOf(space.remote(), QStringLiteral("A/a1"));
        QVERIFY(newId != oldId);
        space.remote().setContents(QStringLiteral("C/c1"), 5_B);
        fakeAm(space.account())->errorPaths().insert(QStringLiteral("C"), 500);

        // scan() checks that no two live rows share a name
        QVERIFY(space.scan());
        QCOMPARE(space.lastError.code, ErrorCode::CannotSynchronize);
        QStringList named;
        for (const auto &row : space.store().children(aId, {}, -1)) {
            if (row.name == QStringLiteral("a1")) {
                named.append(row.id);
            }
        }
        QCOMPARE(named, QStringList({newId}));
        QVERIFY(!space.store().item(oldId));
        // a case-only clash is a replacement too
        QVERIFY(!space.store().item(a2Id));
        QVERIFY(space.row(QStringLiteral("A/A2")));
    }

    void testRevivedDirectoryIsUnlisted()
    {
        // D was tombstoned (e.g. after a 404 on its old path) and comes back under its new name
        FileInfo remote;
        remote.mkdir(QStringLiteral("A"));
        remote.mkdir(QStringLiteral("A/D"));
        remote.insert(QStringLiteral("A/D/d1"), 4_B);
        Space space(remote);
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("A/D")}));
        const QString dId = idOf(space.remote(), QStringLiteral("A/D"));
        const QString d1Id = idOf(space.remote(), QStringLiteral("A/D/d1"));
        QVERIFY(!space.store().item(dId)->childrenEtag.isNull());

        space.remote().rename(QStringLiteral("A/D"), QStringLiteral("A/E"));
        QCOMPARE(space.store().tombstoneSubtree(dId), 2);
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));

        // revived under its new name, but unlisted: the system enumerates it again instead of
        // trusting an empty listing, and the scan never treats it as listed
        const auto d = space.store().item(dId);
        QVERIFY(d);
        QCOMPARE(d->name, QStringLiteral("E"));
        QVERIFY(d->childrenEtag.isNull());
        QVERIFY(!space.store().item(d1Id));

        // a change inside it is not walked into (nobody listed it), the scan stays clean
        space.remote().insert(QStringLiteral("A/E/d2"), 1_B);
        space.requests.clear();
        QVERIFY(space.scan());
        QCOMPARE(propfindPaths(space.requests), QStringList({QString(), QStringLiteral("A")}));
    }

    void testDirectoryChangedDuringTheWalkIsNotOverwritten()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("C")}));
        const QString aId = idOf(space.remote(), QStringLiteral("A"));
        const QString lastRootEtag = space.lastRootEtag();
        const QString cChildrenEtag = space.row(QStringLiteral("C"))->childrenEtag;
        space.remote().setContents(QStringLiteral("A/a1"), 10_B);
        space.remote().setContents(QStringLiteral("C/c1"), 10_B);
        // after the scan listed A, a remote add under A is stored by enumerateItems(A)
        space.onRequest = [&](const QString &path) {
            if (path != QStringLiteral("C")) {
                return;
            }
            space.onRequest = nullptr;
            space.remote().insert(QStringLiteral("A/new"), 3_B);
            const FileInfo *a = space.remote().find(QStringLiteral("A"));
            const FileInfo *added = space.remote().find(QStringLiteral("A/new"));
            StoredItem row;
            row.id = QString::fromUtf8(added->fileId);
            row.spaceId = spaceId;
            row.parentId = aId;
            row.name = QStringLiteral("new");
            row.size = 3;
            row.etag = QString::fromUtf8(added->etag);
            QVERIFY(space.store().upsert(row) > 0);
            // the rest of that listing: a1's edit
            auto a1 = *space.store().item(idOf(space.remote(), QStringLiteral("A/a1")));
            a1.size = 10;
            a1.etag = QString::fromUtf8(space.remote().find(QStringLiteral("A/a1"))->etag);
            QVERIFY(space.store().upsert(a1) > 0);
            QVERIFY(space.store().setChildrenEtag(aId, QString::fromUtf8(a->etag)));
        };
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QCOMPARE(propfindPaths(space.requests), QStringList({QString(), QStringLiteral("A"), QStringLiteral("C")}));

        // A's older listing was skipped whole: the newer row survives
        QVERIFY(space.row(QStringLiteral("A/new")));
        QCOMPARE(space.row(QStringLiteral("A"))->childrenEtag, QString::fromUtf8(space.remote().find(QStringLiteral("A"))->etag));
        // C's listing is applied
        QCOMPARE(space.row(QStringLiteral("C/c1"))->size, 10);
        // the pass is incomplete: no children_etag, no last_root_etag, another pass wanted
        QVERIFY(space.scanner().followUpNeeded());
        QCOMPARE(space.lastRootEtag(), lastRootEtag);
        QCOMPARE(space.row(QStringLiteral("C"))->childrenEtag, cChildrenEtag);

        space.requests.clear();
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QVERIFY(!space.scanner().followUpNeeded());
        QVERIFY(space.row(QStringLiteral("A/new")));
        QCOMPARE(space.row(QStringLiteral("A/a1"))->size, 10);
        QCOMPARE(space.lastRootEtag(), QString::fromUtf8(space.remote().etag));
    }

    void testRowChangedDuringTheWalkIsNotOverwritten()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("C")}));
        const QString a1Id = idOf(space.remote(), QStringLiteral("A/a1"));
        space.remote().setContents(QStringLiteral("A/a1"), 10_B);
        space.remote().setContents(QStringLiteral("C/c1"), 10_B);
        // after the scan listed A, a1 changes again and fetchContents stores the newer version
        space.onRequest = [&](const QString &path) {
            if (path != QStringLiteral("C")) {
                return;
            }
            space.onRequest = nullptr;
            space.remote().setContents(QStringLiteral("A/a1"), 20_B);
            space.remote().find(QStringLiteral("A/a1"))->checksums = "SHA1:fetched";
            auto row = *space.store().item(a1Id);
            row.size = 20;
            row.etag = QString::fromUtf8(space.remote().find(QStringLiteral("A/a1"))->etag);
            row.checksum = "SHA1:fetched";
            QVERIFY(space.store().upsert(row) > 0);
        };
        const QByteArray anchor = space.store().currentAnchor();
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));

        const auto a1 = space.store().item(a1Id);
        QCOMPARE(a1->size, 20);
        QCOMPARE(a1->checksum, QByteArray("SHA1:fetched"));
        QVERIFY(space.scanner().followUpNeeded());
        // the other rows of A's listing were applied; a1 reported once, with its newer version
        const auto batch = space.store().changesSince(anchor, 100);
        QCOMPARE(idsOf(batch.updated).count(a1Id), 1);
        QCOMPARE(space.row(QStringLiteral("C/c1"))->size, 10);
    }

    void testRowChangedDuringTheWalkIsNotTombstoned()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("C")}));
        const QString a2Id = idOf(space.remote(), QStringLiteral("A/a2"));
        space.remote().remove(QStringLiteral("A/a2"));
        space.remote().setContents(QStringLiteral("C/c1"), 10_B);
        // after the scan listed A (without a2), a2's row is written again (here: pinned)
        space.onRequest = [&](const QString &path) {
            if (path != QStringLiteral("C")) {
                return;
            }
            space.onRequest = nullptr;
            QVERIFY(space.store().setPin(a2Id, PinState::AlwaysLocal) > 0);
        };
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QVERIFY(space.store().item(a2Id));
        QVERIFY(space.scanner().followUpNeeded());

        // the follow-up pass, with nothing changing meanwhile, deletes it
        QVERIFY(space.scan());
        QVERIFY(!space.scanner().followUpNeeded());
        QVERIFY(!space.store().item(a2Id));
    }

    void testDirectoryTombstonedDuringTheWalkGetsNoChildren()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("C")}));
        const QString aId = idOf(space.remote(), QStringLiteral("A"));
        space.remote().insert(QStringLiteral("A/new"), 1_B);
        space.remote().setContents(QStringLiteral("C/c1"), 10_B);
        space.onRequest = [&](const QString &path) {
            if (path != QStringLiteral("C")) {
                return;
            }
            space.onRequest = nullptr;
            QVERIFY(space.store().tombstoneSubtree(aId) > 0);
        };
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QVERIFY(space.scanner().followUpNeeded());
        // no rows under a tombstone, and A isn't revived by the stale root listing either
        QVERIFY(!space.store().item(idOf(space.remote(), QStringLiteral("A/new")), true));
        QVERIFY(!space.store().item(aId));

        // the follow-up revives A, unlisted
        QVERIFY(space.scan());
        QVERIFY(space.store().item(aId));
        QVERIFY(space.store().item(aId)->childrenEtag.isNull());
    }

    void testFailedRootListingWritesNothing()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({}));
        const QString lastRootEtag = space.lastRootEtag();
        const qint64 seq = space.store().currentSeq();
        space.remote().insert(QStringLiteral("x"), 1_B);
        fakeAm(space.account())->errorPaths().insert(QString(), 503);

        QVERIFY(space.scan());
        QCOMPARE(space.lastError.code, ErrorCode::ServerUnreachable);
        QVERIFY(!space.lastChanged);
        QCOMPARE(space.lastRootEtag(), lastRootEtag);
        QCOMPARE(space.store().currentSeq(), seq);
    }

    void testUnauthorizedScan()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({}));
        space.remote().insert(QStringLiteral("x"), 1_B);
        fakeAm(space.account())->errorPaths().insert(QString(), 401);
        QVERIFY(space.scan());
        QCOMPARE(space.lastError.code, ErrorCode::NotAuthenticated);
    }

    void testRootNameAndParentSurviveAScan()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({}));
        const QString rootId = idOf(space.remote(), {});
        const qint64 metaRev = space.store().item(rootId)->metaRev;

        space.remote().insert(QStringLiteral("x"), 1_B);
        space.remote().permissions = RemotePermissions::fromServerString(QStringLiteral("RDNVCK"));
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));

        const auto root = space.store().item(rootId);
        QCOMPARE(root->name, folderName);
        QCOMPARE(root->parentId, rootContainerId());
        QCOMPARE(root->etag, QString::fromUtf8(space.remote().etag));
        QCOMPARE(root->perms, RemotePermissions::fromServerString(QStringLiteral("RDNVCK")).toString());
        QCOMPARE(root->childrenEtag, QString::fromUtf8(space.remote().etag));
        QCOMPARE(root->metaRev, metaRev);
        QCOMPARE(space.store().space(spaceId)->folderName, folderName);
    }

    void testUnlistedRootOnlyGetsItsEtag()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        space.seed(/*rootListed=*/false);
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QCOMPARE(propfindPaths(space.requests), QStringList({QString()}));
        // nobody asked for the root's children: none stored
        QVERIFY(space.store().children(idOf(space.remote(), {}), {}, -1).isEmpty());
        QCOMPARE(space.store().item(idOf(space.remote(), {}))->etag, QString::fromUtf8(space.remote().etag));
        QVERIFY(space.store().item(idOf(space.remote(), {}))->childrenEtag.isNull());
        QCOMPARE(space.lastRootEtag(), QString::fromUtf8(space.remote().etag));
    }

    void testSelfIdMismatchFails()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A")}));
        const QString oldA = idOf(space.remote(), QStringLiteral("A"));
        // A is replaced by another directory of the same name between two listings
        fakeAm(space.account())->setOverride([&](QNetworkAccessManager::Operation, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            const QString path = getFilePathFromUrl(request.url());
            space.requests.append({"PROPFIND", path, request.rawHeader("Depth")});
            if (path == QStringLiteral("A")) {
                space.remote().find(QStringLiteral("A"))->fileId = "replacement";
            }
            return nullptr;
        });
        space.remote().insert(QStringLiteral("A/new"), 1_B);
        QVERIFY(space.scan());
        QCOMPARE(space.lastError.code, ErrorCode::CannotSynchronize);
        QVERIFY(space.store().item(oldA));
        QVERIFY(!space.store().item(QStringLiteral("replacement")));
    }

    void testAbortWritesAndEmitsNothing()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A")}));
        const qint64 seq = space.store().currentSeq();
        const int finished = space.finishedCount;
        space.remote().insert(QStringLiteral("A/new"), 1_B);
        fakeAm(space.account())->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            space.requests.append({"PROPFIND", getFilePathFromUrl(request.url()), request.rawHeader("Depth")});
            if (getFilePathFromUrl(request.url()) == QStringLiteral("A")) {
                return new FakeHangingReply(op, request, fakeAm(space.account()));
            }
            return nullptr;
        });

        space.scanner().start();
        QTRY_COMPARE(propfindPaths(space.requests).size(), 2);
        QVERIFY(space.scanner().isRunning());
        space.scanner().abort();
        QVERIFY(!space.scanner().isRunning());
        QTest::qWait(50);
        QCOMPARE(space.finishedCount, finished);
        QCOMPARE(space.store().currentSeq(), seq);
        QVERIFY(!space.row(QStringLiteral("A/new")));

        // a new pass can start
        fakeAm(space.account())->setOverride({});
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QVERIFY(space.row(QStringLiteral("A/new")));
    }

    void testMissingSpaceFailsAsynchronously()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        space.scanner().start();
        QCOMPARE(space.finishedCount, 0);
        QTRY_COMPARE(space.finishedCount, 1);
        QCOMPARE(space.lastError.code, ErrorCode::CannotSynchronize);
        QVERIFY(space.requests.isEmpty());
    }

    void testClashKey()
    {
        QCOMPARE(clashKey(QStringLiteral("Readme.TXT")), clashKey(QStringLiteral("readme.txt")));
        // NFD and NFC of "\u00e9"
        QCOMPARE(clashKey(QStringLiteral("caf") + QStringLiteral("e\u0301")), clashKey(QStringLiteral("caf\u00e9")));
        QVERIFY(clashKey(QStringLiteral("a")) != clashKey(QStringLiteral("b")));
    }

    /** A listing has the stored "f" (id 1) renamed to "a" and a new "f" (id 2); id 1 was written by someone else after the
     * pass started (a write's fallback row), so its upsert is skipped and it keeps the name "f". The new "f" waits for the next
     * pass instead of joining it: never two live rows of one name. (Found by testModelBasedWrites, seed 187.)
     */
    void testApplyListingsDoesNotGiveANameKeptByANewerRow()
    {
        QTemporaryDir dir = TestUtils::createTempDir();
        ItemStore store;
        QVERIFY(store.open(dir.filePath(QStringLiteral("items.db"))));
        const SpaceRow space{spaceId, QStringLiteral("root"), QUrl(QStringLiteral("http://localhost/dav")), folderName, {}};
        QVERIFY(store.upsertSpace(space));
        StoredItem root;
        root.id = QStringLiteral("root");
        root.spaceId = spaceId;
        root.parentId = rootContainerId();
        root.name = folderName;
        root.isDir = true;
        QVERIFY(store.upsert(root) > 0);
        const qint64 guard = store.currentSeq();
        // written after the pass started (the write's own row, named as the write made it)
        StoredItem written;
        written.id = QStringLiteral("1");
        written.spaceId = spaceId;
        written.parentId = QStringLiteral("root");
        written.name = QStringLiteral("f");
        QVERIFY(store.upsert(written) > guard);

        const DirectoryListing listing =
            listingOf(QStringLiteral("root"), {remoteItem(QStringLiteral("1"), QStringLiteral("a")), remoteItem(QStringLiteral("2"), QStringLiteral("f"))});
        ApplyOptions options;
        options.guardSeq = guard;
        const auto result = applyListings(&store, space, {listing}, options);
        QVERIFY(result.ok);
        QVERIFY(result.skipped);
        QCOMPARE(store.item(QStringLiteral("1"))->name, QStringLiteral("f"));
        QVERIFY(!store.item(QStringLiteral("2")));
        QCOMPARE(store.children(QStringLiteral("root"), {}, -1).size(), 1);

        // the next pass, nothing written meanwhile: both as the server has them
        options.guardSeq = store.currentSeq();
        QVERIFY(applyListings(&store, space, {listing}, options).ok);
        QCOMPARE(store.item(QStringLiteral("1"))->name, QStringLiteral("a"));
        QCOMPARE(store.item(QStringLiteral("2"))->name, QStringLiteral("f"));
    }

    void testApplyListingsWithholdsClashes()
    {
        QTemporaryDir dir = TestUtils::createTempDir();
        ItemStore store;
        QVERIFY(store.open(dir.filePath(QStringLiteral("items.db"))));
        const SpaceRow space{spaceId, QStringLiteral("root"), QUrl(QStringLiteral("http://localhost/dav")), folderName, {}};
        QVERIFY(store.upsertSpace(space));
        StoredItem root;
        root.id = QStringLiteral("root");
        root.spaceId = spaceId;
        root.parentId = rootContainerId();
        root.name = folderName;
        root.isDir = true;
        QVERIFY(store.upsert(root) > 0);

        DirectoryListing listing = listingOf(QStringLiteral("root"),
            {remoteItem(QStringLiteral("1"), QStringLiteral("Report.txt")), remoteItem(QStringLiteral("2"), QStringLiteral("report.txt")),
                remoteItem(QStringLiteral("3"), QStringLiteral("caf\u00e9")), remoteItem(QStringLiteral("4"), QStringLiteral("cafe\u0301")),
                remoteItem(QStringLiteral("5"), QStringLiteral("other"))});
        auto result = applyListings(&store, space, {listing}, ApplyOptions{});
        QVERIFY(result.ok);
        QVERIFY(result.changed);
        // the first of each clash in the server's order is kept
        QCOMPARE(result.withheld.value(QStringLiteral("root")), QStringList({QStringLiteral("report.txt"), QStringLiteral("cafe\u0301")}));
        QVERIFY(store.item(QStringLiteral("1")));
        QVERIFY(!store.item(QStringLiteral("2"), true));
        QVERIFY(store.item(QStringLiteral("3")));
        QVERIFY(!store.item(QStringLiteral("4"), true));
        // the root row keeps its name and parent
        QCOMPARE(store.item(QStringLiteral("root"))->name, folderName);
        QCOMPARE(store.item(QStringLiteral("root"))->parentId, rootContainerId());
        QCOMPARE(store.item(QStringLiteral("root"))->childrenEtag, QStringLiteral("etag-root"));

        // the stored one keeps its place even when the server now lists the other first
        listing.children = {remoteItem(QStringLiteral("2"), QStringLiteral("report.txt")), remoteItem(QStringLiteral("1"), QStringLiteral("Report.txt")),
            remoteItem(QStringLiteral("5"), QStringLiteral("other"))};
        result = applyListings(&store, space, {listing}, ApplyOptions{});
        QVERIFY(result.ok);
        QCOMPARE(result.withheld.value(QStringLiteral("root")), QStringList({QStringLiteral("report.txt")}));
        QVERIFY(store.item(QStringLiteral("1")));
        QVERIFY(!store.item(QStringLiteral("2"), true));
        // 3 is gone from the listing: tombstoned
        QVERIFY(!store.item(QStringLiteral("3")));

        // without a clash, nothing is withheld
        listing.children = {remoteItem(QStringLiteral("1"), QStringLiteral("Report.txt")), remoteItem(QStringLiteral("5"), QStringLiteral("other"))};
        result = applyListings(&store, space, {listing}, withLastRootEtag(QStringLiteral("root-etag")));
        QVERIFY(result.ok);
        QVERIFY(result.withheld.contains(QStringLiteral("root")));
        QVERIFY(result.withheld.value(QStringLiteral("root")).isEmpty());
        QCOMPARE(store.space(spaceId)->lastRootEtag, QStringLiteral("root-etag"));
    }

    /// Names that clash only once the folded form is normalised again (clashKey()): withheld like any other clash, and never two live rows.
    void testApplyListingsWithholdsNamesClashingAfterFolding()
    {
        QTemporaryDir dir = TestUtils::createTempDir();
        ItemStore store;
        QVERIFY(store.open(dir.filePath(QStringLiteral("items.db"))));
        const SpaceRow space{spaceId, QStringLiteral("root"), QUrl(QStringLiteral("http://localhost/dav")), folderName, {}};
        QVERIFY(store.upsertSpace(space));
        StoredItem root;
        root.id = QStringLiteral("root");
        root.spaceId = spaceId;
        root.parentId = rootContainerId();
        root.name = folderName;
        root.isDir = true;
        QVERIFY(store.upsert(root) > 0);

        // Greek small iota with dialytika and tonos, composed, and the capital iota with dialytika then tonos
        const QString composed = QStringLiteral("ΐ.txt");
        const QString capital = QStringLiteral("Ϊ́.txt");
        QCOMPARE(clashKey(composed), clashKey(capital));
        // distinct under the NFC-then-fold key of earlier versions
        QVERIFY(composed.normalized(QString::NormalizationForm_C).toCaseFolded() != capital.normalized(QString::NormalizationForm_C).toCaseFolded());

        const auto liveNames = [&] {
            QStringList liveNames;
            for (const auto &row : store.children(QStringLiteral("root"), {}, -1)) {
                liveNames.append(row.name);
            }
            liveNames.sort();
            return liveNames;
        };
        const auto liveKeysAreUnique = [&] {
            QSet<QString> keys;
            for (const auto &row : store.children(QStringLiteral("root"), {}, -1)) {
                if (keys.contains(clashKey(row.name))) {
                    return false;
                }
                keys.insert(clashKey(row.name));
            }
            return true;
        };

        // both in one listing: the first is kept, the other withheld
        DirectoryListing listing = listingOf(QStringLiteral("root"),
            {remoteItem(QStringLiteral("1"), composed), remoteItem(QStringLiteral("2"), capital), remoteItem(QStringLiteral("3"), QStringLiteral("other"))});
        auto result = applyListings(&store, space, {listing}, ApplyOptions{});
        QVERIFY(result.ok);
        QCOMPARE(result.withheld.value(QStringLiteral("root")), QStringList({capital}));
        QCOMPARE(liveNames(), QStringList({QStringLiteral("other"), composed}));
        QVERIFY(liveKeysAreUnique());

        // the stored one keeps its place when the server lists the other first
        listing.children = {remoteItem(QStringLiteral("2"), capital), remoteItem(QStringLiteral("1"), composed), remoteItem(QStringLiteral("3"), QStringLiteral("other"))};
        result = applyListings(&store, space, {listing}, ApplyOptions{});
        QVERIFY(result.ok);
        QCOMPARE(result.withheld.value(QStringLiteral("root")), QStringList({capital}));
        QVERIFY(store.item(QStringLiteral("1")));
        QVERIFY(!store.item(QStringLiteral("2"), true));
        QVERIFY(liveKeysAreUnique());

        // the stored one is replaced on the server by the other name: the old row goes, one live row is left
        listing.children = {remoteItem(QStringLiteral("2"), capital), remoteItem(QStringLiteral("3"), QStringLiteral("other"))};
        result = applyListings(&store, space, {listing}, ApplyOptions{});
        QVERIFY(result.ok);
        QVERIFY(result.withheld.value(QStringLiteral("root")).isEmpty());
        QVERIFY(!store.item(QStringLiteral("1")));
        QVERIFY(store.item(QStringLiteral("2")));
        QCOMPARE(liveNames(), QStringList({QStringLiteral("other"), capital}));
        QVERIFY(liveKeysAreUnique());
    }

    void testApplyListingsIsOneTransaction()
    {
        QTemporaryDir dir = TestUtils::createTempDir();
        ItemStore store;
        QVERIFY(store.open(dir.filePath(QStringLiteral("items.db"))));
        const SpaceRow space{spaceId, QStringLiteral("root"), QUrl(QStringLiteral("http://localhost/dav")), folderName, {}};
        QVERIFY(store.upsertSpace(space));
        StoredItem root;
        root.id = QStringLiteral("root");
        root.spaceId = spaceId;
        root.parentId = rootContainerId();
        root.name = folderName;
        root.isDir = true;
        QVERIFY(store.upsert(root) > 0);
        const qint64 seq = store.currentSeq();

        // an item without id fails its upsert: nothing of the listing persists
        auto broken = remoteItem(QString(), QStringLiteral("broken"));
        const DirectoryListing listing = listingOf(QStringLiteral("root"), {remoteItem(QStringLiteral("1"), QStringLiteral("ok")), broken});
        const auto result = applyListings(&store, space, {listing}, withLastRootEtag(QStringLiteral("root-etag")));
        QVERIFY(!result.ok);
        QVERIFY(!store.item(QStringLiteral("1"), true));
        QCOMPARE(store.currentSeq(), seq);
        QVERIFY(store.space(spaceId)->lastRootEtag.isEmpty());
    }

    void testModelBasedConvergence_data()
    {
        using Mode = ModelRun::Mode;
        QTest::addColumn<int>("mode");
        QTest::addColumn<quint32>("seed");
        // The seeds that run by default were picked because each one fails when a different part of the scanner is broken
        // (held back deletions, children_etag of failed directories, last_root_etag, the staleness guards, ...).
        // FP_MODEL_SEEDS=200 runs the seeds 1..200 of every mode instead, to look for new failures.
        const QList<std::pair<const char *, std::pair<Mode, QList<quint32>>>> modes{
            {"clean", {Mode::Clean, {1, 2, 3}}},
            {"outages", {Mode::Outages, {1, 5, 9, 11, 18}}},
            {"writers", {Mode::Writers, {3, 13, 15}}},
            {"faulty", {Mode::Faulty, {1, 5, 7, 14}}},
        };
        const int wide = qEnvironmentVariableIntValue("FP_MODEL_SEEDS");
        for (const auto &[name, entry] : modes) {
            QList<quint32> seeds = entry.second;
            if (wide > 0) {
                seeds.clear();
                for (int seed = 1; seed <= wide; ++seed) {
                    seeds.append(static_cast<quint32>(seed));
                }
            }
            for (const quint32 seed : std::as_const(seeds)) {
                QTest::addRow("%s-%u", name, seed) << static_cast<int>(entry.first) << seed;
            }
        }
    }

    /** A fake server tree changes at random between passes (add, edit, rename, case-only rename, move of files and
     * directories across directories, delete, same-name replacement, move over another item), listings fail at random
     * (500, 503, 504, 404, 403, 401), and enumerateItems or fetchContents write while a pass walks. Whatever
     * happened, after every pass: no two live rows share a (parent, name), every live row hangs below a live
     * directory, and the extension's replica built from changesSince() alone equals the store; after every
     * complete pass: the store is the server tree restricted to the listed directories. Once the failures stop
     * the store converges, and another pass is one request.
     */
    void testModelBasedConvergence()
    {
        QFETCH(int, mode);
        QFETCH(quint32, seed);
        ModelRun run(static_cast<ModelRun::Mode>(mode), seed);
        QVERIFY(run.space().opened());
        QVERIFY2(run.prepare(), "preparing the Space failed");
        for (int round = 1; round <= 20; ++round) {
            const QString problem = run.round(round);
            QVERIFY2(problem.isEmpty(), qPrintable(problem));
        }
        const QString problem = run.converge();
        QVERIFY2(problem.isEmpty(), qPrintable(problem));
        // the run did what it is meant for
        QVERIFY(run.completePasses() > 0);
    }

    /** A directory replaced by a new one of the same name (another id) is tombstoned with its subtree at once, while the pass
     * applies the listings, before the listing of the directory that something moved into is applied. What moved out of the old
     * directory (it is in another listing of the pass) is left out of that tombstone: it keeps its listed state and its children.
     */
    void testReplacedDirectoryKeepsWhatMovedOut()
    {
        FileInfo remote;
        remote.mkdir(QStringLiteral("A"));
        remote.mkdir(QStringLiteral("A/b"));
        remote.mkdir(QStringLiteral("A/b/D"));
        remote.insert(QStringLiteral("A/b/D/d1"), 4_B);
        remote.mkdir(QStringLiteral("C"));
        remote.insert(QStringLiteral("C/c1"), 4_B);
        Space space(remote);
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("A/b"), QStringLiteral("A/b/D"), QStringLiteral("C")}));
        const QString dId = idOf(space.remote(), QStringLiteral("A/b/D"));
        const QString d1Id = idOf(space.remote(), QStringLiteral("A/b/D/d1"));
        const QString oldBId = idOf(space.remote(), QStringLiteral("A/b"));
        const QByteArray anchor = space.store().currentAnchor();

        space.remote().rename(QStringLiteral("A/b/D"), QStringLiteral("C/D"));
        space.remote().remove(QStringLiteral("A/b"));
        space.remote().mkdir(QStringLiteral("A/b"));
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QVERIFY(!space.store().item(oldBId));
        QCOMPARE(space.store().item(dId)->parentId, idOf(space.remote(), QStringLiteral("C")));
        const auto batch = space.store().changesSince(anchor, 100);
        QVERIFY(!batch.deletedIds.contains(d1Id));
        QVERIFY(!space.store().item(dId)->childrenEtag.isNull());
    }

    /** A listing skipped because its directory changed meanwhile holds back the deletions of the pass, as a failed listing does:
     * what moved into the skipped directory is missing from every applied listing, and must not be tombstoned.
     */
    void testSkippedListingDoesNotDeleteWhatMovedIntoIt()
    {
        FileInfo remote;
        remote.mkdir(QStringLiteral("A"));
        remote.mkdir(QStringLiteral("A/D"));
        remote.insert(QStringLiteral("A/D/d1"), 4_B);
        remote.mkdir(QStringLiteral("C"));
        remote.insert(QStringLiteral("C/c1"), 4_B);
        Space space(remote);
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("A/D"), QStringLiteral("C")}));
        const QString dId = idOf(space.remote(), QStringLiteral("A/D"));
        const QString d1Id = idOf(space.remote(), QStringLiteral("A/D/d1"));
        // the listing of C that enumerateItems(C) requested before D moved, and after c2 was added
        space.remote().insert(QStringLiteral("C/c2"), 4_B);
        const auto enumeratedBeforeTheMove = enumerationOf(space.store(), *space.remote().find(QStringLiteral("C")));
        space.remote().rename(QStringLiteral("A/D"), QStringLiteral("C/D"));
        // ... and commits while the scan walks, so the scan's listing of C is skipped
        space.onRequest = [&](const QString &path) {
            if (path != QStringLiteral("C")) {
                return;
            }
            space.onRequest = nullptr;
            const auto result = applyListings(&space.store(), *space.store().space(spaceId), {enumeratedBeforeTheMove}, ApplyOptions{});
            QVERIFY(result.ok && !result.skipped);
        };
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QVERIFY(space.scanner().followUpNeeded());
        QVERIFY(space.store().item(d1Id));

        QVERIFY(space.scan());
        QVERIFY(!space.scanner().followUpNeeded());
        QCOMPARE(space.store().item(dId)->parentId, idOf(space.remote(), QStringLiteral("C")));
    }

    /** enumerateItems() of a directory would record its current etag as children_etag. When a listed directory below it changed
     * before, the scan would find nothing different at the directory and never walk to the changed one: the directory keeps its old
     * children_etag instead (ApplyResult::childrenEtagHeld), so the scan walks through it.
     */
    void testEnumeratingAnAncestorHidesAChangedListedDescendant()
    {
        FileInfo remote;
        remote.mkdir(QStringLiteral("A"));
        remote.mkdir(QStringLiteral("A/S"));
        remote.insert(QStringLiteral("A/S/s1"), 4_B);
        Space space(remote);
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("A/S")}));

        space.remote().setContents(QStringLiteral("A/S/s1"), 9_B);
        // the user opens A before the scan runs
        const auto result = applyListings(&space.store(), *space.store().space(spaceId), {enumerationOf(space.store(), *space.remote().find(QStringLiteral("A")))}, ApplyOptions{});
        QVERIFY(result.ok && !result.skipped);
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QCOMPARE(space.row(QStringLiteral("A/S/s1"))->size, 9);
    }

    /** A directory that answers 403 while a row below it was written meanwhile is not made unlisted in that pass: unlisted with a
     * live child, no later pass would visit it. It stays listed with its children, and the follow-up pass unlists it.
     */
    void testUnlistedDirectoryLosesItsChildrenDespiteAWriter()
    {
        FileInfo remote;
        remote.mkdir(QStringLiteral("A"));
        remote.insert(QStringLiteral("A/a1"), 4_B);
        remote.mkdir(QStringLiteral("A/U"));
        remote.insert(QStringLiteral("A/U/u1"), 4_B);
        Space space(remote);
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("A/U")}));
        const QString u1Id = idOf(space.remote(), QStringLiteral("A/U/u1"));

        space.remote().setContents(QStringLiteral("A/U/u1"), 9_B);
        fakeAm(space.account())->errorPaths().insert(QStringLiteral("A/U"), 403);
        space.onRequest = [&](const QString &path) {
            if (path == QStringLiteral("A/U")) {
                space.onRequest = nullptr;
                QVERIFY(space.store().setPin(u1Id, PinState::AlwaysLocal) > 0);
            }
        };
        QVERIFY(space.scan());
        QVERIFY(space.scanner().followUpNeeded());
        // not unlisted in this pass: it stays listed, with its children
        QVERIFY(!space.row(QStringLiteral("A/U"))->childrenEtag.isNull());
        QVERIFY(space.store().item(u1Id));

        // the follow-up pass (still 403) unlists it
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QVERIFY(!space.scanner().followUpNeeded());
        QVERIFY(space.row(QStringLiteral("A/U"))->childrenEtag.isNull());
        QVERIFY(!space.store().item(u1Id));

        // unlisted: later passes don't walk it
        fakeAm(space.account())->errorPaths().clear();
        space.requests.clear();
        QVERIFY(space.scan());
        QVERIFY(space.row(QStringLiteral("A/U"))->childrenEtag.isNull());
        QVERIFY(!propfindPaths(space.requests).contains(QStringLiteral("A/U")));
    }
};

QTEST_GUILESS_MAIN(TestRemoteChangeScanner)
#include "testremotechangescanner.moc"
