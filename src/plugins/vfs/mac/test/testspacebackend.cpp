// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "spacebackend.h"

#include "conflictpolicy.h"
#include "fileproviderhost_loopback.h"
#include "itemconversion.h"
#include "itemstore.h"
#include "transfermanager.h"

#include "common/checksums.h"

#include "testutils/syncenginetestutils.h"
#include "testutils/testutils.h"

#include <QBuffer>
#include <QFileInfo>
#include <QRandomGenerator>
#include <QXmlStreamReader>
#include <QtTest>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <tuple>
#include <unistd.h>
#include <vector>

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

bool isClosed(int fd)
{
    return fcntl(fd, F_GETFD) == -1 && errno == EBADF;
}

/// One request the fake server saw.
struct Request
{
    QByteArray verb;
    QString path;
    QByteArray depth;
    // the headers of writes
    QByteArray ifMatch = {};
    QByteArray mtime = {};
    QByteArray checksum = {};
    /// MOVE: the destination, Space-relative
    QString destination = {};
    QByteArray overwrite = {};
    QByteArray ifNoneMatch = {};
};

struct WriteOutcome
{
    int calls = 0;
    Error error;
    Item item;
    quint64 remainingFields = 0;
    bool shouldFetchContent = false;
    bool fdClosedAtCompletion = false;
};

struct ErrorOutcome
{
    int calls = 0;
    Error error;
};

struct ItemOutcome
{
    int calls = 0;
    Error error;
    Item item;
    bool fdClosedAtCompletion = false;
};

struct PageOutcome
{
    int calls = 0;
    Error error;
    QList<Item> items;
    QByteArray nextPage;
};

/// A reply with a fixed status, headers and body.
class ScriptedReply : public FakeReply
{
public:
    ScriptedReply(QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent, int status, const QByteArray &body,
        const QList<std::pair<QByteArray, QByteArray>> &headers, std::chrono::milliseconds delay = 0ms)
        : FakeReply(parent)
        , _body(body)
    {
        setRequest(request);
        setUrl(request.url());
        setOperation(op);
        open(QIODevice::ReadOnly);
        setAttribute(QNetworkRequest::HttpStatusCodeAttribute, status);
        for (const auto &[name, value] : headers) {
            setRawHeader(name, value);
        }
        QTimer::singleShot(delay, this, [this] {
            Q_EMIT metaDataChanged();
            Q_EMIT downloadProgress(_body.size(), _body.size());
            if (bytesAvailable()) {
                Q_EMIT readyRead();
            }
            checkedFinished();
        });
    }

    qint64 readData(char *buf, qint64 max) override
    {
        max = std::min<qint64>(max, _body.size());
        memcpy(buf, _body.constData(), max);
        _body.remove(0, max);
        return max;
    }
    qint64 bytesAvailable() const override { return _body.size() + QIODevice::bytesAvailable(); }

private:
    QByteArray _body;
};

/// A PROPFIND answered after delay, with the remote state as it was when the request was made.
QNetworkReply *delayedPropfind(FakeAM *am, QNetworkAccessManager::Operation op, const QNetworkRequest &request, std::chrono::milliseconds delay)
{
    // builds the multistatus body now; destroyed before its own (queued) reply would run
    const FakePropfindReply snapshot(am->currentRemoteState(), op, request, nullptr);
    return new ScriptedReply(op, request, am, 207, snapshot.payload, {{"Content-Type", "application/xml; charset=utf-8"}}, delay);
}

QByteArray checksumOf(const QByteArray &data, CheckSums::Algorithm algorithm)
{
    QBuffer buffer;
    buffer.setData(data);
    buffer.open(QIODevice::ReadOnly);
    return ComputeChecksum::computeNow(&buffer, algorithm);
}

/// A Space: a FakeAM account, a real ItemStore in a temp dir, a loopback host and the SpaceBackend under test.
class Space
{
public:
    explicit Space(const FileInfo &remote)
        : _accountState(createDummyAccountWithFileSupport(remote))
        , host(QStringLiteral("domain"), _dir.path(), nullptr)
    {
        _opened = static_cast<bool>(store.open(_dir.filePath(QStringLiteral("items.db"))));
        store.upsertSpace(SpaceRow{spaceId, {}, account()->davUrl(), folderName, {}});
        recordRequests();
        // as a real server: a PUT with a stale If-Match gets 412
        fakeAm(account())->setHonourIfMatch(true);
        backend = std::make_unique<SpaceBackend>(account(), *store.space(spaceId), &store, &host, nullptr);
        QObject::connect(backend.get(), &SpaceService::scanFinished, [this](const Error &error) { scans.append(error); });
        QObject::connect(
            backend.get(), &SpaceService::stateChanged, [this](Vfs::BackendState state, const QString &message) { states.append({state, message}); });
    }

    bool opened() const { return _opened; }
    Account *account() const { return _accountState->account(); }
    FileInfo &remote() { return fakeAm(account())->currentRemoteState(); }
    QString path() const { return _dir.path(); }

    /// Clears and records every request; extra (may be empty) can answer it.
    void recordRequests(const FakeAM::Override &extra = {})
    {
        requests.clear();
        fakeAm(account())->setOverride(
            [this, extra](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *device) -> QNetworkReply * {
                QByteArray verb = request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray();
                if (verb.isEmpty() && op == QNetworkAccessManager::GetOperation) {
                    verb = "GET";
                } else if (verb.isEmpty() && op == QNetworkAccessManager::PutOperation) {
                    verb = "PUT";
                } else if (verb.isEmpty() && op == QNetworkAccessManager::DeleteOperation) {
                    verb = "DELETE";
                }
                requests.append({verb, getFilePathFromUrl(request.url()), request.rawHeader("Depth"), request.rawHeader("If-Match"),
                    request.rawHeader("X-OC-Mtime"), request.rawHeader("OC-Checksum"),
                    request.hasRawHeader("Destination") ? getFilePathFromUrl(QUrl::fromEncoded(request.rawHeader("Destination"))) : QString(),
                    request.rawHeader("Overwrite"), request.rawHeader("If-None-Match")});
                if (auto *reply = extra ? extra(op, request, device) : nullptr) {
                    return reply;
                }
                // as a real server, a PUT with If-None-Match: * onto a taken name gets 412 (FakeAM doesn't know the header)
                if (verb == "PUT" && request.rawHeader("If-None-Match") == "*" && remote().find(getFilePathFromUrl(request.url()))) {
                    return new FakeErrorReply(op, request, fakeAm(account()), 412);
                }
                // as a real server, a DELETE (also of a folder) with a stale If-Match gets 412 (FakeAM checks PUTs only)
                if (verb == "DELETE" && request.hasRawHeader("If-Match")) {
                    const FileInfo *target = remote().find(getFilePathFromUrl(request.url()));
                    if (target && Utility::normalizeEtag(QString::fromUtf8(request.rawHeader("If-Match"))) != QString::fromUtf8(target->etag)) {
                        return new FakeErrorReply(op, request, fakeAm(account()), 412);
                    }
                }
                return nullptr;
            });
    }

    QString idOf(const QString &path)
    {
        const FileInfo *info = path.isEmpty() ? &remote() : remote().find(path);
        return info ? QString::fromUtf8(info->fileId) : QString();
    }

    std::shared_ptr<ItemOutcome> start()
    {
        auto outcome = std::make_shared<ItemOutcome>();
        backend->start([outcome](const Error &error, const Item &item) {
            ++outcome->calls;
            outcome->error = error;
            outcome->item = item;
        });
        if (!QTest::qWaitFor([&] { return outcome->calls > 0; }, 10s)) {
            qWarning() << "request never completed";
        }
        return outcome;
    }

    std::shared_ptr<ItemOutcome> item(const QString &id)
    {
        auto outcome = std::make_shared<ItemOutcome>();
        backend->itemForIdentifier(id, [outcome](const Error &error, const Item &item) {
            ++outcome->calls;
            outcome->error = error;
            outcome->item = item;
        });
        return outcome;
    }

    /// Starts an enumeration without waiting.
    std::shared_ptr<PageOutcome> requestPage(const QString &containerId, const QByteArray &page = {})
    {
        auto outcome = std::make_shared<PageOutcome>();
        backend->enumerateItems(containerId, page, [outcome](const Error &error, const QList<Item> &items, const QByteArray &nextPage) {
            ++outcome->calls;
            outcome->error = error;
            outcome->items = items;
            outcome->nextPage = nextPage;
        });
        return outcome;
    }

    std::shared_ptr<PageOutcome> enumerate(const QString &containerId, const QByteArray &page = {})
    {
        auto outcome = requestPage(containerId, page);
        if (!QTest::qWaitFor([&] { return outcome->calls > 0; }, 10s)) {
            qWarning() << "request never completed";
        }
        return outcome;
    }

    /// Every page of a container; empty on an error.
    QList<Item> enumerateAll(const QString &containerId)
    {
        QList<Item> items;
        QByteArray page;
        do {
            const auto outcome = enumerate(containerId, page);
            if (outcome->calls != 1 || outcome->error) {
                return {};
            }
            items.append(outcome->items);
            page = outcome->nextPage;
        } while (!page.isEmpty());
        return items;
    }

    /// A fresh write-only file, like the extension's handle. Returns (fd, path).
    std::pair<int, QString> newDestination()
    {
        const QString path = _dir.filePath(QStringLiteral("dest%1").arg(++_fileCounter));
        const int fd = ::open(QFile::encodeName(path).constData(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        return {fd, path};
    }

    /// Starts a fetch without waiting.
    std::shared_ptr<ItemOutcome> requestFetch(const QString &id, int fd, const QString &transferId = QStringLiteral("t1"))
    {
        auto outcome = std::make_shared<ItemOutcome>();
        backend->fetchContents(id, {}, fd, transferId, [outcome, fd](const Error &error, const Item &item) {
            ++outcome->calls;
            outcome->error = error;
            outcome->item = item;
            outcome->fdClosedAtCompletion = isClosed(fd);
        });
        return outcome;
    }

    std::shared_ptr<ItemOutcome> fetch(const QString &id, int fd, const QString &transferId = QStringLiteral("t1"))
    {
        auto outcome = requestFetch(id, fd, transferId);
        if (!QTest::qWaitFor([&] { return outcome->calls > 0; }, 10s)) {
            qWarning() << "request never completed";
        }
        return outcome;
    }

    /// Requests a scan and waits for its scanFinished(); false when none came.
    bool scan()
    {
        const auto before = scans.size();
        backend->requestScan();
        return QTest::qWaitFor([&] { return scans.size() > before; }, 10s);
    }

    int workingSetSignals() const { return host.calls().count(QStringLiteral("signalEnumerator(%1)").arg(workingSetId())); }

    QStringList propfinds() const
    {
        QStringList out;
        for (const auto &request : requests) {
            if (request.verb == "PROPFIND") {
                out.append(request.path + QLatin1Char('@') + QString::fromUtf8(request.depth));
            }
        }
        return out;
    }

    /// A file with these bytes, opened for reading as the extension hands contents over. -1 on failure.
    int newSource(const QByteArray &content)
    {
        const QString path = _dir.filePath(QStringLiteral("source%1").arg(++_fileCounter));
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write(content) != content.size()) {
            return -1;
        }
        file.close();
        return ::open(QFile::encodeName(path).constData(), O_RDONLY);
    }

    /// A template as the extension sends it for a new item.
    static Item newItem(const QString &parentId, const QString &name, bool isDir = false, qint64 mtime = 0)
    {
        Item item;
        item.id = QStringLiteral("template-") + name;
        item.parentId = parentId;
        item.name = name;
        item.isDir = isDir;
        item.mtime = mtime;
        return item;
    }

    /// The stored item of id as the system has it, and its version.
    Item stored(const QString &id) { return toItem(*store.item(id), true); }
    ItemVersion versionOfStored(const QString &id) { return versionOf(*store.item(id)); }

    std::shared_ptr<WriteOutcome> requestCreate(const Item &itemTemplate, int fd, quint64 options = 0, const QString &transferId = QStringLiteral("w1"))
    {
        auto outcome = std::make_shared<WriteOutcome>();
        const quint64 fields = ItemField::Filename | ItemField::ParentItemIdentifier | ItemField::ContentModificationDate | (fd >= 0 ? ItemField::Contents : 0);
        backend->createItem(itemTemplate, fields, fd, options, transferId, writeCompletion(outcome, fd));
        return outcome;
    }

    std::shared_ptr<WriteOutcome> create(const Item &itemTemplate, int fd, quint64 options = 0, const QString &transferId = QStringLiteral("w1"))
    {
        return waited(requestCreate(itemTemplate, fd, options, transferId));
    }

    std::shared_ptr<WriteOutcome> requestModify(
        const Item &item, const ItemVersion &baseVersion, quint64 changedFields, int fd, quint64 options = 0, const QString &transferId = QStringLiteral("w2"))
    {
        auto outcome = std::make_shared<WriteOutcome>();
        backend->modifyItem(item, baseVersion, changedFields, fd, options, transferId, writeCompletion(outcome, fd));
        return outcome;
    }

    std::shared_ptr<WriteOutcome> modify(
        const Item &item, const ItemVersion &baseVersion, quint64 changedFields, int fd, quint64 options = 0, const QString &transferId = QStringLiteral("w2"))
    {
        return waited(requestModify(item, baseVersion, changedFields, fd, options, transferId));
    }

    std::shared_ptr<ErrorOutcome> requestRemove(const QString &id, const ItemVersion &baseVersion, quint64 options = 0)
    {
        auto outcome = std::make_shared<ErrorOutcome>();
        backend->deleteItem(id, baseVersion, options, [outcome](const Error &error) {
            ++outcome->calls;
            outcome->error = error;
        });
        return outcome;
    }

    std::shared_ptr<ErrorOutcome> remove(const QString &id, const ItemVersion &baseVersion, quint64 options = 0)
    {
        auto outcome = requestRemove(id, baseVersion, options);
        if (!QTest::qWaitFor([&] { return outcome->calls > 0; }, 10s)) {
            qWarning() << "request never completed";
        }
        return outcome;
    }

    /// "verb path" of every request but PROPFINDs.
    QStringList writes() const
    {
        QStringList out;
        for (const auto &request : requests) {
            if (request.verb != "PROPFIND") {
                out.append(QString::fromUtf8(request.verb) + QLatin1Char(' ') + request.path);
            }
        }
        return out;
    }

    const Request *lastRequest(const QByteArray &verb) const
    {
        for (auto it = requests.crbegin(); it != requests.crend(); ++it) {
            if (it->verb == verb) {
                return &*it;
            }
        }
        return nullptr;
    }

    /// The invariant: never two live rows with the same (parent, name). Lists the offending "parent/name"s.
    QStringList duplicateNames()
    {
        QHash<QString, QStringList> byName;
        for (const auto &row : store.workingSet({}, -1)) {
            byName[row.parentId + QLatin1Char('/') + row.name].append(row.id);
        }
        QStringList duplicates;
        for (auto it = byName.cbegin(); it != byName.cend(); ++it) {
            if (it.value().size() > 1) {
                // the ids of the rows too: which two share the name is what a trace is read for
                duplicates.append(it.key() + QStringLiteral(" (") + it.value().join(QLatin1Char(' ')) + QLatin1Char(')'));
            }
        }
        duplicates.sort();
        return duplicates;
    }

    /// The live child of parentId named name, if any.
    std::optional<StoredItem> child(const QString &parentId, const QString &name) { return store.childByName(parentId, name); }

    /// Starts the Space and lists the root and A (as Finder would).
    bool startAndListA() { return !start()->error && !enumerateAll(idOf({})).isEmpty() && enumerateAll(idOf(QStringLiteral("A"))).size() == 2; }

    static QByteArray contents(const QString &path)
    {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            return QByteArrayLiteral("<unreadable>");
        }
        return file.readAll();
    }

private:
    static BackendService::WriteCompletion writeCompletion(const std::shared_ptr<WriteOutcome> &outcome, int fd)
    {
        return [outcome, fd](const Error &error, const Item &item, quint64 remainingFields, bool shouldFetchContent) {
            ++outcome->calls;
            outcome->error = error;
            outcome->item = item;
            outcome->remainingFields = remainingFields;
            outcome->shouldFetchContent = shouldFetchContent;
            outcome->fdClosedAtCompletion = fd < 0 || isClosed(fd);
        };
    }

    static std::shared_ptr<WriteOutcome> waited(const std::shared_ptr<WriteOutcome> &outcome)
    {
        if (!QTest::qWaitFor([&] { return outcome->calls > 0; }, 10s)) {
            qWarning() << "request never completed";
        }
        return outcome;
    }

    QTemporaryDir _dir = TestUtils::createTempDir();
    TestUtils::TestUtilsPrivate::AccountStateRaii _accountState;
    bool _opened = false;
    int _fileCounter = 0;

public:
    QList<Request> requests;
    QList<Error> scans;
    QList<std::pair<Vfs::BackendState, QString>> states;
    ItemStore store;
    LoopbackFileProviderHost host;
    std::unique_ptr<SpaceBackend> backend;
};

QStringList namesOf(const QList<Item> &items)
{
    QStringList names;
    for (const auto &item : items) {
        names.append(item.name);
    }
    names.sort();
    return names;
}

/** Answers as a real server where FakeAM would create or overwrite: a MKCOL of a taken name gets 405, a MOVE with
 * Overwrite: F onto a taken name 412. extra (may be empty) is asked first.
 */
void refuseTakenNames(Space &space, const FakeAM::Override &extra = {})
{
    space.recordRequests([&space, extra](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *device) -> QNetworkReply * {
        if (auto *reply = extra ? extra(op, request, device) : nullptr) {
            return reply;
        }
        const QByteArray verb = request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray();
        if (verb == "MKCOL" && space.remote().find(getFilePathFromUrl(request.url()))) {
            return new FakeErrorReply(op, request, fakeAm(space.account()), 405);
        }
        if (verb == "MOVE" && request.rawHeader("Overwrite") == "F"
            && space.remote().find(getFilePathFromUrl(QUrl::fromEncoded(request.rawHeader("Destination"))))) {
            return new FakeErrorReply(op, request, fakeAm(space.account()), 412);
        }
        return nullptr;
    });
}

/** A TUS server on the Space's FakeAM, as oCIS answers (a compact FakeTus of testtransfermanager.cpp): creation-with-upload POST,
 * then HEAD and PATCH to <account>/tus/<n>. A finished upload becomes a file in the remote tree with oc:checksums of
 * checksumType ("SHA1"), and its reply has an OC-FileID but no etag. W5-A: SpaceBackend's uploads are resumable.
 */
class TusServer
{
public:
    struct Upload
    {
        QString path;
        qint64 length = 0;
        qint64 mtime = 0;
        QByteArray data;
        bool done = false;
    };

    explicit TusServer(Space &space, qint64 maxChunkSize)
        : _space(space)
    {
        auto capabilities = TestUtils::testCapabilities(CheckSums::Algorithm::SHA1);
        capabilities[QStringLiteral("files")] = QVariantMap{{QStringLiteral("tus_support"),
            QVariantMap{{QStringLiteral("version"), QStringLiteral("1.0.0")}, {QStringLiteral("resumable"), QStringLiteral("1.0.0")},
                {QStringLiteral("extension"), QStringLiteral("creation,creation-with-upload")}, {QStringLiteral("max_chunk_size"), maxChunkSize}}}};
        space.account()->setCapabilities({space.account()->url(), capabilities});
        space.recordRequests([this](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *body) { return serve(op, request, body); });
    }

    QStringList verbs;
    QMap<QString, Upload> uploads;
    /// the type of the oc:checksums a finished upload gets: "SHA1", or "SHA256" for a server without the type sent
    QByteArray checksumType = "SHA1";
    /// a finished upload's reply names the file (OC-FileID)
    bool sendFileId = true;
    /// the answer to this request (verb, its number among those of the verb) is lost after it took effect
    std::function<bool(const QByteArray &verb, int count)> loseReply;
    /// runs before a HEAD is answered
    std::function<void()> beforeHead;

private:
    QNetworkReply *serve(QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *body)
    {
        auto *am = fakeAm(_space.account());
        QByteArray verb = request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray();
        if (verb.isEmpty()) {
            verb = op == QNetworkAccessManager::PostOperation ? "POST" : op == QNetworkAccessManager::HeadOperation ? "HEAD" : "";
        }
        if (verb != "POST" && verb != "HEAD" && verb != "PATCH") {
            return nullptr;
        }
        verbs.append(QString::fromUtf8(verb));
        const int count = static_cast<int>(verbs.count(QString::fromUtf8(verb)));
        QNetworkReply *reply = nullptr;
        if (verb == "POST") {
            QMap<QByteArray, QByteArray> metadata;
            for (const auto &pair : request.rawHeader("Upload-Metadata").split(',')) {
                const auto parts = pair.split(' ');
                metadata[parts.value(0)] = QByteArray::fromBase64(parts.value(1));
            }
            const QString path = QString::fromUtf8(metadata.value("filename"));
            if (request.rawHeader("If-None-Match") == "*" && _space.remote().find(path)) {
                return new FakeErrorReply(op, request, am, 412);
            }
            const QString location = _space.account()->url().toString() + QStringLiteral("/tus/") + QString::number(uploads.size() + 1);
            Upload &upload = uploads[location];
            upload.path = path;
            upload.length = request.rawHeader("Upload-Length").toLongLong();
            upload.mtime = metadata.value("mtime").toLongLong();
            reply = accept(op, request, location, body ? body->readAll() : QByteArray(), 201);
        } else {
            const QString location = request.url().toString();
            if (!uploads.contains(location)) {
                return new FakeErrorReply(op, request, am, 404);
            }
            const Upload &upload = uploads[location];
            if (verb == "HEAD") {
                if (beforeHead) {
                    beforeHead();
                }
                reply = new ScriptedReply(op, request, am, 200, {},
                    {{"Upload-Offset", QByteArray::number(upload.data.size())}, {"Upload-Length", QByteArray::number(upload.length)},
                        {"Tus-Resumable", "1.0.0"}});
            } else if (request.rawHeader("Upload-Offset").toLongLong() != upload.data.size()) {
                return new FakeErrorReply(op, request, am, 409);
            } else {
                reply = accept(op, request, location, body ? body->readAll() : QByteArray(), 204);
            }
        }
        if (loseReply && loseReply(verb, count)) {
            delete reply;
            auto *lost = new FakeErrorReply(op, request, am, 0);
            lost->setError(QNetworkReply::RemoteHostClosedError, QStringLiteral("lost"));
            return lost;
        }
        return reply;
    }

    QNetworkReply *accept(QNetworkAccessManager::Operation op, const QNetworkRequest &request, const QString &location, const QByteArray &payload, int status)
    {
        auto *am = fakeAm(_space.account());
        Upload &upload = uploads[location];
        upload.data.append(payload);
        QList<std::pair<QByteArray, QByteArray>> headers{{"Upload-Offset", QByteArray::number(upload.data.size())}, {"Tus-Resumable", "1.0.0"}};
        if (status == 201) {
            headers.append({"Location", location.toUtf8()});
        }
        if (upload.data.size() == upload.length && !upload.done) {
            upload.done = true;
            FileInfo &root = _space.remote();
            FileInfo *info = root.find(upload.path);
            if (info) {
                info->contentSize = upload.length;
                info->contentChar = upload.data.at(0);
            } else {
                info = root.create(upload.path, upload.length, upload.data.at(0));
            }
            info->fileSize = info->contentSize;
            info->setLastModifiedFromSecondsUTC(upload.mtime);
            const auto algorithm = checksumType == "SHA1" ? CheckSums::Algorithm::SHA1 : CheckSums::Algorithm::SHA256;
            info->checksums = checksumType + ':' + checksumOf(QByteArray(upload.length, upload.data.at(0)), algorithm);
            root.find(upload.path, /*invalidate_etags=*/true);
            // as oCIS: an OC-FileID (when it sends one), no etag
            if (sendFileId) {
                headers.append({"OC-FileID", info->fileId});
            }
        }
        return new ScriptedReply(op, request, am, status, {}, headers);
    }

    Space &_space;
};

/// A server item as it was: what ruling 6a protects (its id, name, type and bytes).
struct ServerItemState
{
    QString id;
    bool isDir = false;
    quint64 size = 0;
    char contentChar = 0;

    static std::optional<ServerItemState> at(Space &space, const QString &path)
    {
        const FileInfo *info = space.remote().find(path);
        if (!info) {
            return std::nullopt;
        }
        return ServerItemState{QString::fromUtf8(info->fileId), info->isDir, info->isDir ? 0 : info->contentSize, info->isDir ? char(0) : info->contentChar};
    }
    friend bool operator==(const ServerItemState &a, const ServerItemState &b)
    {
        return std::tie(a.id, a.isDir, a.size, a.contentChar) == std::tie(b.id, b.isDir, b.size, b.contentChar);
    }
};

// ---- the write model (testModelBasedWrites) ----

/// A content in the write model is identified by a token: its size is tokenSize + token and its bytes are one
/// letter, so that a lost or overwritten edit is found by its token alone (a size says which token a file has).
constexpr int tokenSize = 20;
QByteArray tokenContent(int token)
{
    return QByteArray(tokenSize + token, char('a' + token % 26));
}
qint64 tokenMtime(int token)
{
    return 1'700'000'000 + token;
}
int tokenOfSize(qint64 size)
{
    return static_cast<int>(size) - tokenSize;
}

/** One randomised run of the write path against a server that other people change.
 *
 * The server is a FileInfo tree behind the fixture's request hook, which answers as a real server does
 * (409 for a missing parent, 405 for an existing name, 412 for a failed If-Match or Overwrite: F, 404),
 * injects the changes of "another user" between and around requests, and fails, loses or delays replies
 * (a listing answered with the server as it was). Replies are snapshots: the fake's own replies read the
 * tree when they are delivered, which another user may have changed. A simulated fileproviderd issues
 * createItem, modifyItem and deleteItem with base versions from what it last received (replies and the
 * change feed), retries what failed, and drops an item when told NoSuchItem.
 *
 * Content lineage: every content has a token, its size is tokenSize + token; the server records which
 * file ever had which token (_history). The checks:
 * - on the server side, for every request that arrives (onServerPut(), onServerDelete(), serve()): a PUT that
 *   overwrites content has If-Match and overwrites exactly the content the edit started from; a DELETE removes
 *   what the system asked to delete (id), with If-Match, the content it had as base (a file) or only what the
 *   store knew (a folder: the walk); a MOVE never overwrites and moves the item asked for;
 * - on the reply side (checkReply()): completed once, the descriptor closed, the reply is the stored row with a
 *   place in the store, at the place asked for or at a conflict name of it (ruling 6a: a name the server has),
 *   an edit believed uploaded is in the history of the file replied (or, with shouldFetchContent, was written
 *   somewhere), no two live rows share a name, and no reply is FilenameCollision (ruling 6a);
 * - after everything settled (finish()): the store and the system's items equal the server's tree, and every
 *   edit believed uploaded was on the server.
 * What the model found and the tests pin is counted by knownLimit(), not failed.
 */
class WriteModel : public QObject
{
public:
    struct Entry
    {
        QString path;
        QString id;
        QString parentId;
        bool isDir = false;
        qint64 size = 0;
        QByteArray etag;
    };

    /// One request of the simulated fileproviderd, and what became of it.
    struct Op
    {
        int number = 0;
        QString transferId;
        bool create = false;
        bool isDir = false;
        bool deletes = false;
        bool recursive = false;
        bool moves = false;
        bool hasContents = false;
        /// the id of the item modified or deleted
        QString itemId;
        /// createItem: parent and name; modifyItem: the new ones
        QString parentId;
        QString name;
        /// the content the local file has, and the content the local edit started from
        int token = -1;
        int baseToken = -1;
        ItemVersion base;
        Item item;
        quint64 fields = 0;
        quint64 options = 0;
        int attempts = 0;
        bool inFlight = false;
        bool retry = false;
        bool finished = false;
        int completions = 0;
        /// the system believes the local content is on the server
        bool believedUploaded = false;
        /// a modifyItem with contents, as the last launch found the store: the item tombstoned, and the request
        /// routed to its Space by DomainController::modifyItem() (see routeModify())
        bool editOfTombstoned = false;
        QString lastError;
        /// _otherMoves when this attempt was launched
        int otherMovesAtLaunch = 0;
    };

    WriteModel(quint32 seed, bool checksums)
        : _seed(seed)
        , _rng(seed)
        , _checksums(checksums)
        , _space(FileInfo())
    {
    }

    ~WriteModel() override
    {
        // the backend answers what is pending when it goes away, after the members below are gone
        _alive = false;
        _space.recordRequests();
    }

    QString failure() const { return _failure; }
    QString summary() const
    {
        QStringList parts;
        for (const auto &[name, count] : _stats) {
            parts.append(QStringLiteral("%1=%2").arg(name).arg(count));
        }
        return QStringLiteral("seed %1: ").arg(_seed) + parts.join(QLatin1Char(' '));
    }
    int stat(const QString &name) const
    {
        const auto it = _stats.find(name);
        return it == _stats.end() ? 0 : it->second;
    }

    void run(int iterations)
    {
        if (!_space.opened()) {
            fail(QStringLiteral("the store did not open"));
            return;
        }
        remote().fileId = "idroot";
        setup();
        for (_iteration = 0; _iteration < iterations && _failure.isEmpty(); ++_iteration) {
            step();
        }
        if (_failure.isEmpty()) {
            finish();
        }
    }

private:
    // ---- the random world ----

    bool chance(int percent) { return _rng.bounded(100) < percent; }

    void fail(const QString &message)
    {
        if (_failure.isEmpty()) {
            _failure = QStringLiteral("seed %1, iteration %2: ").arg(_seed).arg(_iteration) + message;
            if (qEnvironmentVariableIsSet("FP_MODEL_TRACE_DIR")) {
                QFile file(qEnvironmentVariable("FP_MODEL_TRACE_DIR") + QStringLiteral("/seed-%1-%2.log").arg(_seed).arg(_checksums ? "checksum" : "etag"));
                if (file.open(QIODevice::WriteOnly)) {
                    file.write((_log.join(QLatin1Char('\n')) + QStringLiteral("\nFAILED: ") + _failure).toUtf8());
                }
            }
        }
    }

    /** A finding that is documented as it is (see the tests named testKnown...): counted, not failed, unless FP_WRITE_MODEL_STRICT is set. */
    void knownLimit(const QString &name, const QString &message)
    {
        ++_stats[name];
        trace(QStringLiteral("  KNOWN LIMIT %1: %2").arg(name, message));
        if (qEnvironmentVariableIsSet("FP_WRITE_MODEL_STRICT")) {
            _violations.append(name + QStringLiteral(": ") + message);
        }
    }

    void trace(const QString &line)
    {
        if (qEnvironmentVariableIsSet("FP_MODEL_TRACE_DIR")) {
            _log.append(QStringLiteral("[%1] ").arg(_iteration) + line);
        }
    }

    int newToken() { return ++_lastToken; }

    static QString parentPathOf(const QString &path)
    {
        const auto slash = path.lastIndexOf(QLatin1Char('/'));
        return slash < 0 ? QString() : path.left(slash);
    }
    static QString nameOf(const QString &path) { return path.mid(path.lastIndexOf(QLatin1Char('/')) + 1); }
    /// conflictFileName() of name, numbered or not (the names of the model have no extension)
    static bool isConflictNameOf(const QString &candidate, const QString &name) { return candidate.startsWith(name + QStringLiteral(" (conflicted copy ")); }
    static QString join(const QString &dir, const QString &name) { return dir.isEmpty() ? name : dir + QLatin1Char('/') + name; }

    FileInfo &remote() { return _space.remote(); }
    FileInfo *serverAt(const QString &path) { return path.isEmpty() ? &remote() : remote().find(path); }
    QString rootId() { return QString::fromUtf8(remote().fileId); }

    /// A fresh name from a small pool, so that the fileproviderd and the other user collide on names.
    QString poolName()
    {
        static const QStringList pool{QStringLiteral("a"), QStringLiteral("b"), QStringLiteral("c"), QStringLiteral("d"), QStringLiteral("e"),
            QStringLiteral("f"), QStringLiteral("g"), QStringLiteral("h")};
        return pool.at(_rng.bounded(pool.size()));
    }

    // ---- the server ----

    void walkInto(const FileInfo &dir, const QString &path, std::vector<Entry> *out)
    {
        for (const auto &child : dir.children) {
            Entry entry;
            entry.path = join(path, child.name);
            entry.id = QString::fromUtf8(child.fileId);
            entry.parentId = QString::fromUtf8(dir.fileId);
            entry.isDir = child.isDir;
            entry.size = static_cast<qint64>(child.contentSize);
            entry.etag = child.etag;
            out->push_back(entry);
            if (child.isDir) {
                walkInto(child, entry.path, out);
            }
        }
    }

    /// Every entry below the root (not the root), in path order.
    std::vector<Entry> walk()
    {
        std::vector<Entry> out;
        walkInto(remote(), QString(), &out);
        std::sort(out.begin(), out.end(), [](const Entry &a, const Entry &b) { return a.path < b.path; });
        return out;
    }

    std::vector<Entry> subtreeOf(const QString &path)
    {
        std::vector<Entry> out;
        if (const FileInfo *info = serverAt(path)) {
            walkInto(*info, path, &out);
        }
        return out;
    }

    /// The path of the item with this id on the server now.
    std::optional<QString> serverPathOf(const QString &id)
    {
        if (id == rootId()) {
            return QString();
        }
        for (const auto &entry : walk()) {
            if (entry.id == id) {
                return entry.path;
            }
        }
        return std::nullopt;
    }

    /// Whether every folder on the way to path (the Space root too) is listed in the store.
    bool inListedFolders(const QString &path)
    {
        QString dir = parentPathOf(path);
        for (;;) {
            const FileInfo *info = serverAt(dir);
            const auto row = info ? _space.store.item(QString::fromUtf8(info->fileId)) : std::nullopt;
            if (!row || row->childrenEtag.isNull()) {
                return false;
            }
            if (dir.isEmpty()) {
                return true;
            }
            dir = parentPathOf(dir);
        }
    }

    QByteArray checksumHeaderOf(int token)
    {
        return QByteArrayLiteral("SHA1:") + checksumOf(tokenContent(token), CheckSums::Algorithm::SHA1);
    }

    /// The server's bookkeeping of a file that has token's content now.
    void recordContent(FileInfo *info, int token)
    {
        info->setLastModifiedFromSecondsUTC(tokenMtime(token));
        info->checksums = _checksums ? checksumHeaderOf(token) : QByteArray();
        const QString id = QString::fromUtf8(info->fileId);
        trace(QStringLiteral("  server: content %1 is in %2 (%3)").arg(token).arg(id, info->path()));
        _history[id].append(token);
        _everWritten.insert(token);
        _everIds.insert(id);
    }

    /// Ids that do not depend on the run (the fake server's are random): a seed repeats.
    QByteArray freshId() { return QByteArrayLiteral("id") + QByteArray::number(++_lastId).rightJustified(5, '0'); }

    void addFile(const QString &path, int token)
    {
        remote().insert(path, static_cast<quint64>(tokenSize + token), char('a' + token % 26));
        remote().find(path)->fileId = freshId();
        recordContent(remote().find(path), token);
    }

    void editFile(const QString &path, int token)
    {
        remote().setContents(path, static_cast<quint64>(tokenSize + token), char('a' + token % 26));
        recordContent(remote().find(path), token);
    }

    void addDir(const QString &path)
    {
        remote().mkdir(path);
        remote().find(path)->fileId = freshId();
        _everIds.insert(QString::fromUtf8(remote().find(path)->fileId));
    }

    static bool isWithin(const QString &path, const QString &dir) { return path == dir || path.startsWith(dir + QLatin1Char('/')); }

    /// Another user changes the tree: add, edit, rename, move, delete, or replace a name.
    void injectMutation()
    {
        const auto entries = walk();
        std::vector<const Entry *> files;
        std::vector<const Entry *> dirs;
        for (const auto &entry : entries) {
            (entry.isDir ? dirs : files).push_back(&entry);
        }
        // the places things can go: the root and every folder
        QStringList places{QString()};
        for (const auto *dir : dirs) {
            places.append(dir->path);
        }
        const auto freeIn = [&](const QString &dir) {
            for (int attempt = 0; attempt < 6; ++attempt) {
                const QString name = poolName();
                if (!serverAt(join(dir, name))) {
                    return name;
                }
            }
            return QString();
        };
        const int roll = _rng.bounded(100);
        const auto any = [&]() -> const Entry * { return entries.empty() ? nullptr : &entries[_rng.bounded(static_cast<int>(entries.size()))]; };
        if (roll < 22) {
            const QString dir = places.at(_rng.bounded(places.size()));
            if (const QString name = freeIn(dir); !name.isEmpty()) {
                addFile(join(dir, name), newToken());
                trace(QStringLiteral("  other adds %1 content %2").arg(join(dir, name)).arg(_lastToken));
                ++_stats["other-add"];
            }
        } else if (roll < 30) {
            const QString dir = places.at(_rng.bounded(places.size()));
            if (const QString name = freeIn(dir); !name.isEmpty() && dir.count(QLatin1Char('/')) < 3) {
                addDir(join(dir, name));
                trace(QStringLiteral("  other mkdir %1").arg(join(dir, name)));
                ++_stats["other-mkdir"];
            }
        } else if (roll < 52) {
            if (!files.empty()) {
                const QString path = files.at(_rng.bounded(static_cast<int>(files.size())))->path;
                editFile(path, newToken());
                trace(QStringLiteral("  other edits %1 content %2").arg(path).arg(_lastToken));
                ++_stats["other-edit"];
            }
        } else if (roll < 66) {
            if (const Entry *entry = any()) {
                if (const QString name = freeIn(parentPathOf(entry->path)); !name.isEmpty()) {
                    remote().rename(entry->path, join(parentPathOf(entry->path), name));
                    _movedByOther[entry->id] = ++_otherMoves;
                    trace(QStringLiteral("  other renames %1 to %2").arg(entry->path, name));
                    ++_stats["other-rename"];
                }
            }
        } else if (roll < 78) {
            if (const Entry *entry = any()) {
                const QString dir = places.at(_rng.bounded(places.size()));
                if (dir != parentPathOf(entry->path) && !isWithin(dir, entry->path)) {
                    if (const QString name = freeIn(dir); !name.isEmpty()) {
                        remote().rename(entry->path, join(dir, name));
                        _movedByOther[entry->id] = ++_otherMoves;
                        trace(QStringLiteral("  other moves %1 to %2").arg(entry->path, join(dir, name)));
                        ++_stats["other-move"];
                    }
                }
            }
        } else if (roll < 90) {
            if (const Entry *entry = any()) {
                remote().remove(entry->path);
                trace(QStringLiteral("  other deletes %1").arg(entry->path));
                ++_stats["other-delete"];
            }
        } else if (!files.empty()) {
            // the same name, another item
            const QString path = files.at(_rng.bounded(static_cast<int>(files.size())))->path;
            remote().remove(path);
            if (chance(75)) {
                addFile(path, newToken());
            } else {
                addDir(path);
            }
            trace(QStringLiteral("  other replaces %1").arg(path));
            ++_stats["other-replace"];
        }
    }

    QNetworkReply *errorReply(QNetworkAccessManager::Operation op, const QNetworkRequest &request, int status)
    {
        return new FakeErrorReply(op, request, fakeAm(_space.account()), status);
    }

    static QByteArray verbOf(QNetworkAccessManager::Operation op, const QNetworkRequest &request)
    {
        QByteArray verb = request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray();
        if (verb.isEmpty() && op == QNetworkAccessManager::GetOperation) {
            verb = "GET";
        } else if (verb.isEmpty() && op == QNetworkAccessManager::PutOperation) {
            verb = "PUT";
        } else if (verb.isEmpty() && op == QNetworkAccessManager::DeleteOperation) {
            verb = "DELETE";
        }
        return verb;
    }

    static bool etagMatches(const QByteArray &ifMatch, const FileInfo &info)
    {
        const QString header = QString::fromUtf8(ifMatch).trimmed();
        return header == QLatin1String("*") || Utility::normalizeEtag(header) == Utility::normalizeEtag(QString::fromUtf8(info.etag));
    }

    /// The request hook: the server, its faults and the other user.
    QNetworkReply *handle(QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *device)
    {
        const QByteArray verb = verbOf(op, request);
        const QString path = getFilePathFromUrl(request.url());
        if (path.isNull() || (verb != "PROPFIND" && verb != "GET" && verb != "PUT" && verb != "MKCOL" && verb != "MOVE" && verb != "DELETE")) {
            return nullptr;
        }
        const bool isWrite = verb != "PROPFIND" && verb != "GET";
        if (isWrite) {
            trace(QStringLiteral("  server: %1 %2 If-Match %3 Overwrite %4")
                      .arg(QString::fromUtf8(verb), path, QString::fromUtf8(request.rawHeader("If-Match")), QString::fromUtf8(request.rawHeader("Overwrite"))));
        }
        if (_chaos && chance(_mutationRate)) {
            // between the client's last request and this one
            injectMutation();
        }
        int fault = 0; // 1 fails before the server acts, 2 loses the reply, 3 is a stale listing
        if (_chaos && chance(_faultRate)) {
            fault = isWrite ? 1 + _rng.bounded(2) : (verb == "PROPFIND" && chance(50) ? 3 : 1);
        }
        if (fault != 0) {
            trace(QStringLiteral("  fault %1 on %2 %3").arg(fault).arg(QString::fromUtf8(verb), path));
        }
        if (fault == 1) {
            ++_stats["fault-before"];
            QNetworkReply *reply = errorReply(op, request, chance(50) ? 500 : 503);
            if (chance(25)) {
                static_cast<FakeErrorReply *>(reply)->setError(QNetworkReply::TimeoutError, QStringLiteral("timeout"));
            }
            return reply;
        }
        QNetworkReply *reply = serve(verb, op, request, device, path);
        if (reply && fault == 2) {
            // applied, and the client never hears of it
            ++_stats["fault-reply-lost"];
            if (qobject_cast<FakeErrorReply *>(reply)) {
                return reply;
            }
            delete reply;
            return errorReply(op, request, 500);
        }
        if (_chaos && reply && fault != 3 && chance(_mutationRate / 2)) {
            // while the reply is on its way
            QTimer::singleShot(0, this, [this] {
                if (_alive) {
                    injectMutation();
                }
            });
        }
        if (reply && fault == 3) {
            ++_stats["stale-listing"];
            delete reply;
            auto *stale = delayedPropfind(fakeAm(_space.account()), op, request, 0ms);
            injectMutation();
            return stale;
        }
        return reply;
    }

    QNetworkReply *serve(
        const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *device, const QString &path)
    {
        auto *am = fakeAm(_space.account());
        if (verb == "PROPFIND") {
            return new FakePropfindReply(remote(), op, request, am);
        }
        if (verb == "GET") {
            // a snapshot: the item may be gone or changed when the reply is delivered
            const FileInfo *info = serverAt(path);
            if (!info || info->isDir) {
                return errorReply(op, request, 404);
            }
            const QByteArray body(static_cast<qsizetype>(info->contentSize), info->contentChar);
            return new ScriptedReply(op, request, am, 200, body,
                {{"OC-ETag", info->etag}, {"ETag", info->etag}, {"OC-FileId", info->fileId},
                    {"X-OC-Mtime", QByteArray::number(info->lastModifiedInSecondsUTC())},
                    {"Content-Length", QByteArray::number(body.size())}});
        }
        FileInfo *target = serverAt(path);
        const QString parentPath = parentPathOf(path);
        FileInfo *parent = serverAt(parentPath);
        if (verb == "PUT") {
            const QByteArray payload = device ? device->readAll() : QByteArray();
            if (!parent || !parent->isDir) {
                return errorReply(op, request, chance(50) ? 409 : 404);
            }
            if (target && target->isDir) {
                return errorReply(op, request, 405);
            }
            const bool hasIfMatch = request.hasRawHeader("If-Match");
            if (hasIfMatch && (!target || !etagMatches(request.rawHeader("If-Match"), *target))) {
                return errorReply(op, request, 412);
            }
            // If-None-Match: * creates only: the name taken → 412, as a WebDAV server does
            if (request.rawHeader("If-None-Match") == "*" && target) {
                return errorReply(op, request, 412);
            }
            const int token = tokenOfSize(payload.size());
            Op *owner = _opsByToken.value(token, nullptr);
            if (!owner || payload != tokenContent(token)) {
                _violations.append(QStringLiteral("PUT %1 sent content that is no local edit's (%2 bytes)").arg(path).arg(payload.size()));
                return errorReply(op, request, 500);
            }
            onServerPut(*owner, path, target, hasIfMatch, token);
            // as FakePutReply, but the reply is a snapshot: another user may replace the file before it is delivered
            FileInfo *info = target;
            if (info) {
                info->contentSize = static_cast<quint64>(payload.size());
                info->contentChar = payload.at(0);
            } else {
                info = remote().create(path, static_cast<quint64>(payload.size()), payload.at(0));
                info->fileId = freshId();
            }
            info->fileSize = info->contentSize;
            info->setLastModifiedFromSecondsUTC(request.rawHeader("X-OC-Mtime").toLongLong());
            remote().find(path, /*invalidateEtags=*/true);
            recordContent(info, token);
            return new ScriptedReply(op, request, am, 200, {},
                {{"OC-ETag", info->etag}, {"ETag", info->etag}, {"OC-FileId", info->fileId}, {"X-OC-MTime", "accepted"}});
        }
        if (verb == "MKCOL") {
            if (!parent || !parent->isDir) {
                return errorReply(op, request, 409);
            }
            if (target) {
                return errorReply(op, request, 405);
            }
            FileInfo *created = remote().createDir(path);
            created->fileId = freshId();
            _everIds.insert(QString::fromUtf8(created->fileId));
            return new ScriptedReply(op, request, am, 201, {}, {{"OC-FileId", created->fileId}});
        }
        if (verb == "MOVE") {
            const QString destination = getFilePathFromUrl(QUrl::fromEncoded(request.rawHeader("Destination")));
            if (!target) {
                return errorReply(op, request, 404);
            }
            FileInfo *destParent = serverAt(parentPathOf(destination));
            if (destination.isEmpty() || !destParent || !destParent->isDir) {
                return errorReply(op, request, 409);
            }
            if (isWithin(destination, path)) {
                return errorReply(op, request, 403);
            }
            if (serverAt(destination)) {
                if (request.rawHeader("Overwrite") == "F") {
                    return errorReply(op, request, 412);
                }
                _violations.append(QStringLiteral("MOVE %1 -> %2 would overwrite an existing item (Overwrite: %3)")
                                       .arg(path, destination, QString::fromUtf8(request.rawHeader("Overwrite"))));
                return errorReply(op, request, 500);
            }
            const QString id = QString::fromUtf8(target->fileId);
            const auto moving = _moving.value(id, nullptr);
            if (!moving) {
                // the item at the path was replaced after the backend checked its id (a MOVE cannot be made conditional on it)
                knownLimit(QStringLiteral("known-move-of-a-replaced-item"), QStringLiteral("MOVE of %1 (%2) that no request of the system asked to move").arg(path, id));
            }
            remote().rename(path, destination);
            return new ScriptedReply(op, request, am, 201, {}, {});
        }
        // DELETE
        if (!target) {
            return errorReply(op, request, 404);
        }
        if (request.hasRawHeader("If-Match") && !etagMatches(request.rawHeader("If-Match"), *target)) {
            return errorReply(op, request, 412);
        }
        onServerDelete(path, *target, request.hasRawHeader("If-Match"));
        remote().remove(path);
        return new ScriptedReply(op, request, am, 204, {}, {});
    }

    // ---- the checks on what the server is asked to do ----

    /// A PUT that the server accepts: what it overwrites must be what the user had.
    void onServerPut(const Op &owner, const QString &path, const FileInfo *target, bool hasIfMatch, int token)
    {
        if (!target) {
            return;
        }
        const int priorToken = tokenOfSize(static_cast<qint64>(target->contentSize));
        const QString priorId = QString::fromUtf8(target->fileId);
        if (priorToken == token) {
            // the same content again (a retried upload)
            return;
        }
        ++_stats["put-overwrite"];
        if (!hasIfMatch) {
            const QString message = QStringLiteral("PUT %1 without If-Match overwrote content %2 of %3").arg(path).arg(priorToken).arg(priorId);
            if (!owner.create && owner.itemId == priorId) {
                // an edit of the item itself must be conditional
                _violations.append(message);
            } else {
                // a new file, a conflict copy or a re-creation: the name was free when looked at, nothing makes the PUT conditional on that
                knownLimit(QStringLiteral("known-unconditional-put-overwrote"), message);
            }
            return;
        }
        if (owner.create || owner.itemId != priorId || owner.baseToken != priorToken) {
            _violations.append(QStringLiteral("PUT %1 of content %2 overwrote content %3 of %4, but the edit started from content %5 of %6")
                                   .arg(path)
                                   .arg(token)
                                   .arg(priorToken)
                                   .arg(priorId)
                                   .arg(owner.baseToken)
                                   .arg(owner.itemId));
        }
    }

    /** Whether the server folder dirId, or a folder above it up to topId, is one the system never opened (SpaceBackend::neverOpened():
     * not stored, or stored unlisted and not materialised), as the store has it now.
     */
    bool belowNeverOpened(const QString &dirId, const QString &topId)
    {
        QString current = dirId;
        for (int depth = 0; depth < 64; ++depth) {
            const auto row = _space.store.item(current);
            if (!row || (row->isDir && row->childrenEtag.isNull() && !row->materialized)) {
                return true;
            }
            if (current == topId) {
                return false;
            }
            current = row->parentId;
        }
        return false;
    }

    /// A DELETE that the server accepts: it must delete what the system asked to delete, as the system knew it.
    void onServerDelete(const QString &path, const FileInfo &target, bool hasIfMatch)
    {
        const QString id = QString::fromUtf8(target.fileId);
        const Op *op = _deleting.value(id, nullptr);
        if (!op) {
            _violations.append(QStringLiteral("DELETE of %1 (%2) that no request of the system asked to delete").arg(path, id));
            return;
        }
        if (!hasIfMatch) {
            _violations.append(QStringLiteral("DELETE of %1 without If-Match").arg(path));
        }
        if (!target.isDir) {
            const int token = tokenOfSize(static_cast<qint64>(target.contentSize));
            if (token != op->baseToken) {
                _violations.append(QStringLiteral("DELETE of %1 removed content %2, but the user deleted content %3").arg(path).arg(token).arg(op->baseToken));
            }
            return;
        }
        const auto inside = subtreeOf(path);
        const auto folderRow = _space.store.item(id);
        const QString folderState = QStringLiteral("(server etag %1, stored etag %2, stored children_etag %3)")
                                        .arg(QString::fromUtf8(target.etag.left(6)), folderRow ? folderRow->etag.left(6) : QStringLiteral("-"),
                                            folderRow ? (folderRow->childrenEtag.isNull() ? QStringLiteral("unlisted") : folderRow->childrenEtag.left(6)) : QStringLiteral("-"));
        if (!op->recursive && !inside.empty()) {
            _violations.append(QStringLiteral("DELETE of the folder %1 that the user deleted as empty has %2 entries").arg(path).arg(inside.size()));
            return;
        }
        // the folder's own etag was what the store had: "unchanged", no walk (deleteItem); else the walk has vetted every entry
        const bool sameEtag = folderRow && folderRow->etag == QString::fromUtf8(target.etag);
        QHash<QString, QByteArray> etagOf{{id, target.etag}};
        for (const auto &entry : inside) {
            if (entry.isDir) {
                etagOf.insert(entry.id, entry.etag);
            }
        }
        for (const auto &entry : inside) {
            // the contract of the walk: everything in it is known as the server has it
            const auto row = _space.store.item(entry.id);
            const bool stored = row && row->parentId == entry.parentId && row->name == nameOf(entry.path) && row->isDir == entry.isDir
                && (entry.isDir || row->size == entry.size);
            if (!stored) {
                if (!row && belowNeverOpened(entry.parentId, id)) {
                    // W5-A: a folder the system never opened goes with whatever the server has in it, none of which the system was given
                    ++_stats["delete-took-never-opened-content"];
                    continue;
                }
                const QString message = QStringLiteral("DELETE of the folder %1 %2 took %3 (%4) with it, which the system did not know").arg(path, folderState, entry.path, entry.id);
                const auto parentRow = _space.store.item(entry.parentId);
                // the store claims to have listed the entry's folder as the server has it now
                const bool listedCurrent = parentRow && !parentRow->childrenEtag.isNull() && parentRow->childrenEtag == QString::fromUtf8(etagOf.value(entry.parentId));
                if (sameEtag && !listedCurrent) {
                    // the folder's etag, which a scan refreshes from the parent's listing, said "unchanged", but nobody listed what is in it
                    knownLimit(QStringLiteral("known-delete-with-an-unchanged-etag-took-unseen-content"), message);
                } else {
                    _violations.append(message);
                }
                continue;
            }
            const auto known = _replica.find(entry.id);
            if (known == _replica.end() || known->second.parentId != entry.parentId || (!entry.isDir && known->second.size != entry.size)) {
                // known to the store, not yet to the system (the documented W5-A limit)
                ++_stats["delete-took-undelivered"];
            }
        }
        ++_stats["folder-deleted"];
    }

    // ---- the simulated fileproviderd ----

    /// The path of an item the system has ("" for the Space root); nullopt when a parent is unknown.
    std::optional<QString> replicaPath(const QString &id)
    {
        QStringList names;
        QString current = id;
        for (int depth = 0; depth < 64; ++depth) {
            const auto it = _replica.find(current);
            if (it == _replica.end()) {
                return std::nullopt;
            }
            if (it->second.parentId == rootContainerId()) {
                std::reverse(names.begin(), names.end());
                return names.join(QLatin1Char('/'));
            }
            names.append(it->second.name);
            current = it->second.parentId;
        }
        return std::nullopt;
    }

    /// The items the system has, by path (a stable order: ids are random).
    std::vector<Item> replicaItems()
    {
        std::vector<std::pair<QString, Item>> sorted;
        for (const auto &[id, item] : _replica) {
            const auto path = replicaPath(id);
            if (path && item.parentId != rootContainerId()) {
                sorted.emplace_back(*path, item);
            }
        }
        std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) {
            return std::tie(a.first, a.second.isDir, a.second.size) < std::tie(b.first, b.second.isDir, b.second.size);
        });
        std::vector<Item> items;
        for (const auto &entry : sorted) {
            items.push_back(entry.second);
        }
        return items;
    }

    bool replicaNameTaken(const QString &parentId, const QString &name)
    {
        for (const auto &[id, item] : _replica) {
            if (item.parentId == parentId && item.name == name) {
                return true;
            }
        }
        return false;
    }

    QString replicaFreeName(const QString &parentId)
    {
        for (int attempt = 0; attempt < 8; ++attempt) {
            const QString name = poolName();
            if (!replicaNameTaken(parentId, name)) {
                return name;
            }
        }
        return {};
    }

    bool replicaHasChildren(const QString &id)
    {
        for (const auto &[otherId, item] : _replica) {
            if (item.parentId == id) {
                return true;
            }
        }
        return false;
    }

    bool isUnder(const QString &id, const QString &ancestorId)
    {
        QString current = id;
        for (int depth = 0; depth < 64; ++depth) {
            if (current == ancestorId) {
                return true;
            }
            const auto it = _replica.find(current);
            if (it == _replica.end() || it->second.parentId == rootContainerId()) {
                return false;
            }
            current = it->second.parentId;
        }
        return true;
    }

    void forgetSubtree(const QString &id)
    {
        std::vector<QString> doomed;
        for (const auto &[otherId, item] : _replica) {
            if (isUnder(otherId, id)) {
                doomed.push_back(otherId);
            }
        }
        for (const auto &doomedId : doomed) {
            trace(QStringLiteral("  the system drops %1").arg(doomedId));
            _replica.erase(doomedId);
        }
    }

    void drainFeed()
    {
        for (;;) {
            const auto batch = _space.store.changesSince(_anchor, 40);
            if (batch.expired) {
                fail(QStringLiteral("the change feed expired"));
                return;
            }
            for (const auto &row : batch.updated) {
                trace(QStringLiteral("  feed: %1 %2/%3 size %4 etag %5").arg(row.id, row.parentId, row.name).arg(row.size).arg(row.etag));
                _replica[row.id] = toItem(row, true);
            }
            for (const auto &id : batch.deletedIds) {
                trace(QStringLiteral("  feed: %1 deleted").arg(id));
                _replica.erase(id);
            }
            _anchor = batch.newAnchor;
            if (!batch.moreComing) {
                return;
            }
        }
    }

    /// Lists every folder the store has, as Finder would when the user opens them.
    void exploreAll()
    {
        QSet<QString> seen;
        for (bool more = true; more && _failure.isEmpty();) {
            more = false;
            for (const auto &row : _space.store.workingSet({}, -1)) {
                if (row.isDir && !seen.contains(row.id)) {
                    seen.insert(row.id);
                    more = true;
                    _space.enumerateAll(row.id);
                    break;
                }
            }
        }
    }

    bool busy(const QString &id)
    {
        if (id.isEmpty()) {
            return false;
        }
        for (const auto &op : _ops) {
            if (op->inFlight && (op->itemId == id || op->parentId == id)) {
                return true;
            }
        }
        return false;
    }

    int inFlight() const
    {
        int count = 0;
        for (const auto &op : _ops) {
            count += op->inFlight ? 1 : 0;
        }
        return count;
    }

    Op &newOp()
    {
        _ops.push_back(std::make_unique<Op>());
        _ops.back()->number = static_cast<int>(_ops.size());
        return *_ops.back();
    }

    void setup()
    {
        // the server before the client has seen it
        // names outside the pool of poolName(), and not clashing with it (a name clash is withheld from the listings)
        addDir(QStringLiteral("p"));
        addDir(QStringLiteral("q"));
        addDir(QStringLiteral("p/s"));
        for (const char *file : {"r1", "p/a1", "p/a2", "q/b1", "p/s/s1"}) {
            addFile(QString::fromLatin1(file), newToken());
        }
        _space.recordRequests([this](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *device) {
            return handle(op, request, device);
        });
        if (const auto started = _space.start(); started->error) {
            fail(QStringLiteral("start: ") + started->error.message);
            return;
        }
        exploreAll();
        for (const auto &row : _space.store.workingSet({}, -1)) {
            _replica[row.id] = toItem(row, true);
        }
        _anchor = _space.store.currentAnchor();
        _chaos = true;
    }

    /// A new request of the system, from what it has; nullptr when there is none to make now.
    Op *makeOp()
    {
        const auto items = replicaItems();
        std::vector<const Item *> files;
        std::vector<const Item *> dirs;
        for (const auto &item : items) {
            if (!busy(item.id)) {
                (item.isDir ? dirs : files).push_back(&item);
            }
        }
        const auto pickItem = [&]() -> const Item * {
            const auto total = files.size() + dirs.size();
            if (total == 0) {
                return nullptr;
            }
            const auto index = static_cast<size_t>(_rng.bounded(static_cast<int>(total)));
            return index < files.size() ? files[index] : dirs[index - files.size()];
        };
        const auto pickPlace = [&]() -> QString {
            // the root or a folder that is not being changed
            const int count = static_cast<int>(dirs.size()) + 1;
            const int index = _rng.bounded(count);
            return index == 0 ? _space.idOf({}) : dirs[static_cast<size_t>(index - 1)]->id;
        };
        const int roll = _rng.bounded(100);
        Op &op = newOp();
        const auto discard = [&]() -> Op * {
            _ops.pop_back();
            return nullptr;
        };
        const auto versionOfItem = [](const Item &item) { return ItemVersion{item.contentVersion, item.metadataVersion}; };
        if (roll < 22) {
            // a new file; or one found by the system again (MayAlreadyExist)
            op.create = true;
            op.parentId = pickPlace();
            op.name = replicaFreeName(op.parentId);
            if (op.name.isEmpty()) {
                return discard();
            }
            op.token = newToken();
            op.hasContents = !chance(12);
            if (!op.hasContents) {
                op.options = CreateOption::MayAlreadyExist;
                op.token = -1;
            } else if (chance(20)) {
                op.options = CreateOption::MayAlreadyExist;
            }
            // a re-import of what the server has under that name, as it is
            if (op.hasContents && chance(25)) {
                if (const FileInfo *there = serverAt(join(replicaPath(op.parentId).value_or(QString()), op.name)); there && !there->isDir) {
                    op.options = CreateOption::MayAlreadyExist;
                    if (chance(50)) {
                        op.token = tokenOfSize(static_cast<qint64>(there->contentSize));
                        ++_stats["reimport-same-content"];
                    }
                }
            }
            op.fields = ItemField::Filename | ItemField::ParentItemIdentifier | ItemField::ContentModificationDate | (op.hasContents ? ItemField::Contents : 0);
            op.item = Space::newItem(op.parentId, op.name, false, op.hasContents ? tokenMtime(op.token) : 0);
            op.item.size = op.hasContents ? tokenSize + op.token : 0;
        } else if (roll < 30) {
            op.create = true;
            op.isDir = true;
            op.parentId = pickPlace();
            op.name = replicaFreeName(op.parentId);
            if (op.name.isEmpty()) {
                return discard();
            }
            op.fields = ItemField::Filename | ItemField::ParentItemIdentifier;
            op.item = Space::newItem(op.parentId, op.name, true);
        } else if (roll < 56) {
            // an edit, alone or with a rename
            if (files.empty()) {
                return discard();
            }
            const Item &file = *files[static_cast<size_t>(_rng.bounded(static_cast<int>(files.size())))];
            op.itemId = file.id;
            op.parentId = file.parentId;
            op.name = file.name;
            op.hasContents = true;
            op.token = newToken();
            op.baseToken = tokenOfSize(file.size);
            op.base = versionOfItem(file);
            op.fields = ItemField::Contents | ItemField::ContentModificationDate;
            if (chance(20)) {
                op.name = replicaFreeName(file.parentId);
                if (op.name.isEmpty()) {
                    return discard();
                }
                op.fields |= ItemField::Filename;
            }
            op.options = chance(12) ? ModifyOption::FailOnConflict : 0;
            op.item = file;
            op.item.name = op.name;
            op.item.mtime = tokenMtime(op.token);
            op.item.size = tokenSize + op.token;
        } else if (roll < 74) {
            // a rename or a move, of a file or a folder
            const Item *picked = pickItem();
            if (!picked) {
                return discard();
            }
            const Item &item = *picked;
            op.itemId = item.id;
            op.base = versionOfItem(item);
            op.baseToken = item.isDir ? -1 : tokenOfSize(item.size);
            op.isDir = item.isDir;
            op.parentId = item.parentId;
            op.name = item.name;
            const bool wantMove = chance(55);
            if (wantMove) {
                const QString place = pickPlace();
                if (place == item.parentId || isUnder(place, item.id)) {
                    return discard();
                }
                op.parentId = place;
                op.fields |= ItemField::ParentItemIdentifier;
                if (replicaNameTaken(place, item.name) || chance(40)) {
                    op.name = replicaFreeName(place);
                    if (op.name.isEmpty()) {
                        return discard();
                    }
                    op.fields |= ItemField::Filename;
                }
            } else {
                op.name = replicaFreeName(item.parentId);
                if (op.name.isEmpty()) {
                    return discard();
                }
                op.fields |= ItemField::Filename;
            }
            if (!op.fields) {
                return discard();
            }
            op.item = item;
            op.item.name = op.name;
            op.item.parentId = op.parentId;
        } else {
            // a delete
            const Item *picked = pickItem();
            if (!picked) {
                return discard();
            }
            const Item &item = *picked;
            op.deletes = true;
            op.itemId = item.id;
            op.base = versionOfItem(item);
            op.baseToken = item.isDir ? -1 : tokenOfSize(item.size);
            op.recursive = item.isDir && (replicaHasChildren(item.id) || chance(50));
            op.options = op.recursive ? DeleteOption::Recursive : 0;
            op.isDir = item.isDir;
            if (op.isDir) {
                // what the system tells the server it deleted is what it has: bring it up to date first
                drainFeed();
            }
        }
        op.moves = !op.create && !op.deletes && (op.fields & (ItemField::Filename | ItemField::ParentItemIdentifier)) != 0;
        // a folder that is deleted or moved is the only request in flight, and nothing starts while it runs
        if ((isExclusive(op) && inFlight() > 0) || _exclusiveInFlight) {
            return discard();
        }
        if (op.token >= 0) {
            _opsByToken.insert(op.token, &op);
        }
        return &op;
    }

    static bool isExclusive(const Op &op) { return op.isDir && !op.create && (op.deletes || op.moves); }

    void launch(Op &op)
    {
        op.inFlight = true;
        _exclusiveInFlight = _exclusiveInFlight || isExclusive(op);
        op.retry = false;
        op.completions = 0;
        ++op.attempts;
        op.otherMovesAtLaunch = _otherMoves;
        op.transferId = QStringLiteral("t%1.%2").arg(op.number).arg(op.attempts);
        trace(QStringLiteral("launch op %1 (%2) attempt %3 options %4 name %5").arg(op.number).arg(describe(op)).arg(op.attempts).arg(op.options).arg(op.name));
        const int fd = op.hasContents ? _space.newSource(tokenContent(op.token)) : -1;
        if (op.hasContents && fd < 0) {
            fail(QStringLiteral("no source file"));
            return;
        }
        if (op.deletes) {
            _deleting.insert(op.itemId, &op);
        }
        if (op.moves) {
            _moving.insert(op.itemId, &op);
        }
        if (op.create) {
            _space.backend->createItem(op.item, op.fields, fd, op.options, op.transferId,
                [this, &op, fd](const Error &error, const Item &item, quint64 remaining, bool fetch) { onWriteDone(op, fd, error, item, remaining, fetch); });
        } else if (op.deletes) {
            _space.backend->deleteItem(op.itemId, op.base, op.options, [this, &op](const Error &error) { onDeleteDone(op, error); });
        } else {
            if (op.hasContents && !routeModify(op, fd)) {
                return;
            }
            _space.backend->modifyItem(op.item, op.base, op.fields, fd, op.options, op.transferId,
                [this, &op, fd](const Error &error, const Item &item, quint64 remaining, bool fetch) { onWriteDone(op, fd, error, item, remaining, fetch); });
        }
    }

    /** What DomainController::modifyItem() does with an edit before its Space sees it, with the same store: an item the
     * store has live goes to its Space as it is; a tombstoned file (not a folder, not a Space root) with contents and a
     * descriptor goes to its Space when the folder it is in (the new one if the request moves it; the system's when the
     * stored one is gone) is live in that Space; everything else is answered NoSuchItem naming the item, without the Space.
     * Returns false when it answered.
     */
    bool routeModify(Op &op, int fd)
    {
        op.editOfTombstoned = false;
        if (_space.store.item(op.itemId)) {
            return true;
        }
        const auto deleted = _space.store.item(op.itemId, /*includeDeleted=*/true);
        if (deleted && !deleted->isDir && deleted->parentId != rootContainerId()) {
            QString parentId = (op.fields & ItemField::ParentItemIdentifier) ? op.parentId : deleted->parentId;
            if (_space.store.spaceIdFor(parentId) != deleted->spaceId && !(op.fields & ItemField::ParentItemIdentifier)) {
                // the stored folder is gone: the folder the system has the item in
                parentId = op.item.parentId;
            }
            if (_space.store.spaceIdFor(parentId) == deleted->spaceId) {
                op.editOfTombstoned = true;
                ++_stats["edit-of-tombstoned-routed"];
                trace(QStringLiteral("  routed to the Space: %1 is tombstoned, its folder %2 is live").arg(op.itemId, parentId));
                return true;
            }
        }
        ++_stats["edit-of-tombstoned-not-routed"];
        trace(QStringLiteral("  DomainController: NoSuchItem %1 (tombstoned or unknown, no live folder for it)").arg(op.itemId));
        // the controller closes the descriptor with its answer, and the Space is not asked
        if (fd >= 0) {
            ::close(fd);
        }
        Error error{ErrorCode::NoSuchItem, QStringLiteral("No such item"), {}};
        error.missingId = op.itemId;
        // answered at once, as DomainController::fail() does
        onWriteDone(op, fd, error, {}, 0, false);
        return false;
    }

    void release(Op &op)
    {
        if (_deleting.value(op.itemId) == &op) {
            _deleting.remove(op.itemId);
        }
        if (_moving.value(op.itemId) == &op) {
            _moving.remove(op.itemId);
        }
        if (isExclusive(op)) {
            _exclusiveInFlight = false;
        }
    }

    /// The system's handling of an error: retry later, or give the request up.
    void onError(Op &op, const Error &error)
    {
        op.lastError = QStringLiteral("%1 %2").arg(static_cast<int>(error.code)).arg(error.message);
        ++_stats[QStringLiteral("error-%1-%2").arg(op.create ? "create" : op.deletes ? "delete" : "modify").arg(static_cast<int>(error.code))];
        switch (error.code) {
        case ErrorCode::NoSuchItem: {
            const QString missing = error.missingId.isEmpty() ? (op.create ? op.parentId : op.itemId) : error.missingId;
            const bool editOfItem = !op.create && !op.deletes && op.hasContents && missing == op.itemId;
            if (editOfItem && op.editOfTombstoned) {
                // the invariant of W4-I: an edit with contents to a tombstoned file whose folder is live is saved (as a new file,
                // adopted, or as a conflict copy), never dropped with NoSuchItem. The one NoSuchItem naming the file that
                // is right: a folder took its name on the server, and the content is in the copy next to it.
                if (!_everWritten.contains(op.token)) {
                    _violations.append(QStringLiteral("op %1 (%2): an edit of the tombstoned %3, whose folder is live, was answered NoSuchItem, and its content is on no server file")
                                           .arg(op.number)
                                           .arg(describe(op), missing));
                } else {
                    ++_stats["edit-of-tombstoned-saved-then-no-such-item"];
                }
            } else if (editOfItem && !_everWritten.contains(op.token) && _space.store.item(op.parentId) && _space.store.relativePath(op.parentId)) {
                // the item was live when the edit started and a scan tombstoned it while the edit was on its way: its folder is
                // live, so the edit is saved as one of a deleted file (SpaceBackend::pathOfEdited()), never dropped
                _violations.append(QStringLiteral("op %1 (%2): an edit whose item %3 was tombstoned in flight was answered NoSuchItem, its folder %4 is live")
                                       .arg(op.number)
                                       .arg(describe(op), missing, op.parentId));
            } else if (const auto path = serverPathOf(missing)) {
                // moved on the server, to a folder nobody listed (the scanner can only see that it left) or since the last scan
                knownLimit(inListedFolders(*path) ? QStringLiteral("known-no-such-item-for-an-item-moved-since-the-scan")
                                                  : QStringLiteral("known-no-such-item-for-an-item-moved-into-an-unlisted-folder"),
                    QStringLiteral("op %1 (%2): NoSuchItem names %3, which is on the server at %4").arg(op.number).arg(describe(op), missing, *path));
            }
            if (op.token >= 0 && op.attempts > 0) {
                ++_stats["edit-dropped-no-such-item"];
            }
            forgetSubtree(missing);
            op.finished = true;
            break;
        }
        case ErrorCode::FilenameCollision:
            // the system would rename the item the error names, the server's (L2 step 6)
            _violations.append(QStringLiteral("op %1 (%2) was answered FilenameCollision (ruling 6a: no write does)").arg(op.number).arg(describe(op)));
            op.finished = true;
            break;
        case ErrorCode::DeletionRejected:
            if (error.item) {
                _replica[error.item->id] = *error.item;
            }
            op.finished = true;
            break;
        case ErrorCode::DirectoryNotEmpty:
        case ErrorCode::VersionConflict:
        case ErrorCode::ExcludedFromSync:
        case ErrorCode::NotPermitted:
            op.finished = true;
            break;
        default:
            // unreachable, cannot synchronize, cancelled: tried again
            op.retry = op.attempts < 8;
            op.finished = !op.retry;
            break;
        }
    }

    QString describe(const Op &op)
    {
        return QStringLiteral("%1 %2 %3 fields %4 token %5 base %6")
            .arg(op.create ? (op.isDir ? "mkdir" : "create") : op.deletes ? (op.recursive ? "rmdir -r" : "delete") : "modify")
            .arg(op.itemId, op.name)
            .arg(op.fields)
            .arg(op.token)
            .arg(op.baseToken);
    }

    void onDeleteDone(Op &op, const Error &error)
    {
        if (!_alive) {
            return;
        }
        trace(QStringLiteral("done op %1 (%2): %3 %4").arg(op.number).arg(describe(op)).arg(static_cast<int>(error.code)).arg(error.message));
        release(op);
        op.inFlight = false;
        if (++op.completions > 1) {
            fail(QStringLiteral("op %1 (%2) completed twice").arg(op.number).arg(describe(op)));
            return;
        }
        if (error) {
            if (error.code == ErrorCode::DeletionRejected) {
                if (!error.item || error.item->id != op.itemId) {
                    fail(QStringLiteral("op %1 (%2): DeletionRejected without the item").arg(op.number).arg(describe(op)));
                    return;
                }
                if (const auto current = _space.store.item(op.itemId); current && toItem(*current, true) != *error.item) {
                    // a scan changed the row while the delete was checking: the system is told the old one and gets no event for the new
                    knownLimit(QStringLiteral("known-deletion-rejected-with-a-stale-item"), QStringLiteral("op %1 (%2)").arg(op.number).arg(describe(op)));
                    _stale.insert(op.itemId);
                }
            }
            onError(op, error);
            return;
        }
        ++_stats["delete-ok"];
        // the deleted item must be gone from the store, with everything in it
        if (const auto row = _space.store.item(op.itemId)) {
            fail(QStringLiteral("op %1 (%2): deleted, but the store still has the item").arg(op.number).arg(describe(op)));
            return;
        }
        forgetSubtree(op.itemId);
        op.finished = true;
    }

    void onWriteDone(Op &op, int fd, const Error &error, const Item &item, quint64 remaining, bool shouldFetch)
    {
        if (!_alive) {
            return;
        }
        trace(QStringLiteral("done op %1 (%2): %3 %4 -> id %5 %6 fetch %7")
                  .arg(op.number)
                  .arg(describe(op))
                  .arg(static_cast<int>(error.code))
                  .arg(error.message, item.id, item.name)
                  .arg(shouldFetch));
        release(op);
        if (++op.completions > 1) {
            fail(QStringLiteral("op %1 (%2) completed twice").arg(op.number).arg(describe(op)));
            return;
        }
        if (op.hasContents && fd >= 0 && !isClosed(fd)) {
            fail(QStringLiteral("op %1 (%2): the descriptor was open when the write completed").arg(op.number).arg(describe(op)));
        }
        if (remaining != 0) {
            fail(QStringLiteral("op %1 (%2): remainingFields %3").arg(op.number).arg(describe(op)).arg(remaining));
        }
        if (error) {
            op.inFlight = false;
            onError(op, error);
            return;
        }
        ++_stats[QStringLiteral("ok-%1%2").arg(op.create ? "create" : "modify").arg(shouldFetch ? "-fetch" : "")];
        if (!item.id.isEmpty() && isConflictNameOf(item.name, op.name)) {
            ++_stats[op.create ? "create-under-a-conflict-name" : "move-to-a-conflict-name"];
        }
        if (op.editOfTombstoned) {
            ++_stats[item.id == op.itemId ? "edit-of-tombstoned-saved-in-place" : shouldFetch ? "edit-of-tombstoned-saved-as-copy" : "edit-of-tombstoned-saved-as-new-file"];
        }
        checkReply(op, item, shouldFetch);
        if (!_failure.isEmpty()) {
            op.inFlight = false;
            return;
        }
        if (op.create && item.id.isEmpty()) {
            // not matched: nothing on the server
            op.inFlight = false;
            op.finished = true;
            return;
        }
        if (!op.itemId.isEmpty() && item.id != op.itemId) {
            // the system merges the item into the one of the reply
            _replica.erase(op.itemId);
        }
        _replica[item.id] = item;
        if (op.hasContents) {
            op.believedUploaded = true;
        }
        if (shouldFetch) {
            fetch(op, item.id);
            return;
        }
        op.inFlight = false;
        op.finished = true;
    }

    /// The system fetches the server's content after a reply with shouldFetchContent.
    void fetch(Op &op, const QString &id)
    {
        const auto destination = _space.newDestination();
        const QString path = destination.second;
        _space.backend->fetchContents(id, {}, destination.first, op.transferId + QStringLiteral("f"), [this, &op, path](const Error &error, const Item &item) {
            if (!_alive) {
                return;
            }
            op.inFlight = false;
            op.finished = true;
            trace(QStringLiteral("  fetch of op %1 done: %2 %3 size %4 etag %5").arg(op.number).arg(static_cast<int>(error.code)).arg(item.id).arg(item.size).arg(QString::fromUtf8(item.contentVersion)));
            if (error) {
                // the feed brings the row, a later download the content
                ++_stats["fetch-failed"];
                return;
            }
            if (QFileInfo(path).size() != item.size) {
                fail(QStringLiteral("op %1: the fetched file has %2 bytes, the item %3").arg(op.number).arg(QFileInfo(path).size()).arg(item.size));
            }
            _replica[item.id] = item;
        });
    }

    /// The reply of a successful create or modify: well formed, and the local content is on the server.
    void checkReply(const Op &op, const Item &item, bool shouldFetch)
    {
        const QString what = QStringLiteral("op %1 (%2) replied %3 %4").arg(op.number).arg(describe(op), item.id, item.name);
        if (item.id.isEmpty()) {
            if (!(op.create && !op.hasContents && (op.options & CreateOption::MayAlreadyExist))) {
                fail(what + QStringLiteral(": an item without id"));
            }
            return;
        }
        const auto row = _space.store.item(item.id);
        if (!row || toItem(*row, true) != item) {
            fail(what + QStringLiteral(": the reply is not the stored row"));
            return;
        }
        if (!_space.store.relativePath(item.id)) {
            // the parent was deleted on the server and tombstoned by a scan while the write was under way
            knownLimit(QStringLiteral("known-reply-under-a-tombstoned-parent"), what);
            return;
        }
        if (!_everIds.contains(item.id)) {
            fail(what + QStringLiteral(": an id the server never had"));
        }
        // the name asked for, or (the server has that name) a conflict name of it in the same folder
        const bool nameAsAsked = item.name == op.name || isConflictNameOf(item.name, op.name);
        if (op.create && !shouldFetch && (item.parentId != op.parentId || !nameAsAsked)) {
            fail(what + QStringLiteral(": not at the requested place"));
        }
        if (!op.create && !shouldFetch && item.id == op.itemId
            && (((op.fields & ItemField::ParentItemIdentifier) && item.parentId != op.parentId) || ((op.fields & ItemField::Filename) && !nameAsAsked))) {
            if (_movedByOther.value(op.itemId, 0) > op.otherMovesAtLaunch) {
                // another user moved it after this attempt began (after an earlier attempt's move): the reply has it where the server has it
                ++_stats["reply-at-a-place-another-user-moved-it-to"];
            } else {
                fail(what + QStringLiteral(": not moved as asked"));
            }
        }
        if (isConflictNameOf(item.name, op.name) && (op.isDir != item.isDir)) {
            fail(what + QStringLiteral(": a conflict name of another type"));
        }
        if (op.hasContents) {
            // the local edit must be on the server: as the file of the reply, or (with shouldFetchContent) as another file
            if (!_everWritten.contains(op.token)) {
                fail(what + QStringLiteral(": the edit (content %1) never reached the server").arg(op.token));
            } else if (!shouldFetch && !_history.value(item.id).contains(op.token)) {
                fail(what + QStringLiteral(": the edit (content %1) is not in the history of the item replied").arg(op.token));
            }
        }
        if (!item.isDir && op.create && op.isDir) {
            fail(what + QStringLiteral(": a file for a folder"));
        }
    }

    void checkStore()
    {
        const auto rows = _space.store.workingSet({}, -1);
        if (const auto duplicates = _space.duplicateNames(); !duplicates.isEmpty()) {
            for (const auto &row : rows) {
                trace(QStringLiteral("  store: %1 %2/%3 etag %4 size %5").arg(row.id, row.parentId, row.name, row.etag).arg(row.size));
            }
            fail(QStringLiteral("two live rows share a name: ") + duplicates.join(QLatin1Char(',')));
        }
        QSet<QString> ids;
        for (const auto &row : rows) {
            ids.insert(row.id);
        }
        for (const auto &row : rows) {
            if (row.parentId != rootContainerId() && !ids.contains(row.parentId)) {
                _orphans.insert(row.id);
                if (!_reportedOrphans.contains(row.id)) {
                    _reportedOrphans.insert(row.id);
                    knownLimit(QStringLiteral("known-live-row-under-a-tombstoned-parent"), QStringLiteral("%1 %2").arg(row.id, row.name));
                }
            }
        }
    }

    void step()
    {
        if (chance(35)) {
            injectMutation();
        }
        if (chance(20)) {
            _space.backend->requestScan();
        }
        if (chance(40)) {
            drainFeed();
        }
        if (_offlineUntil == _iteration) {
            _space.backend->setHostState(Vfs::HostState::Online);
        } else if (_offlineUntil < _iteration && chance(4)) {
            _space.backend->setHostState(Vfs::HostState::Offline);
            _offlineUntil = _iteration + 1 + _rng.bounded(3);
            ++_stats["offline"];
        }
        for (const auto &op : _ops) {
            if (!op->inFlight && op->retry && !op->finished && !_exclusiveInFlight && !(isExclusive(*op) && inFlight() > 0) && chance(35)
                && !busy(op->itemId)
                && (op->create || _replica.count(op->itemId))) {
                launch(*op);
            }
        }
        for (int starts = _rng.bounded(3); starts > 0 && inFlight() < 3 && _failure.isEmpty(); --starts) {
            if (Op *op = makeOp()) {
                launch(*op);
            }
        }
        // a few turns of the event loop, not a time: a seed repeats
        for (int turns = _rng.bounded(1, 8); turns > 0; --turns) {
            QCoreApplication::processEvents();
        }
        if (inFlight() >= 3) {
            waitFor([&] { return inFlight() < 3; });
        }
        checkStore();
        if (!_violations.isEmpty()) {
            fail(_violations.join(QStringLiteral("; ")));
        }
    }

    bool waitFor(const std::function<bool()> &condition)
    {
        const bool ok = QTest::qWaitFor([&] { return condition() || !_failure.isEmpty(); }, 15s);
        if (!ok) {
            fail(QStringLiteral("a request never completed: ") + stuck());
        }
        return ok;
    }

    QString stuck()
    {
        QStringList ops;
        for (const auto &op : _ops) {
            if (op->inFlight) {
                ops.append(describe(*op));
            }
        }
        return ops.join(QStringLiteral(" | "));
    }

    // ---- the end: everything settled, the store and the system equal the server ----

    /// path -> (id, isDir, size) of the server
    std::map<QString, std::tuple<QString, bool, qint64>> serverTree()
    {
        std::map<QString, std::tuple<QString, bool, qint64>> tree;
        tree[QString()] = {rootId(), true, 0};
        for (const auto &entry : walk()) {
            tree[entry.path] = {entry.id, entry.isDir, entry.isDir ? 0 : entry.size};
        }
        return tree;
    }

    /// A scan over the quiet network: one that started earlier, in the noise, may end with an error first.
    bool quietScan()
    {
        for (int attempt = 0; attempt < 4; ++attempt) {
            if (!_space.scan()) {
                fail(QStringLiteral("a scan never finished"));
                return false;
            }
            if (!_space.scans.last()) {
                return true;
            }
        }
        fail(QStringLiteral("the quiet scan failed: ") + _space.scans.last().message);
        return false;
    }

    void finish()
    {
        _chaos = false;
        _space.backend->setHostState(Vfs::HostState::Online);
        if (!waitFor([&] { return inFlight() == 0; })) {
            return;
        }
        // the system retries what failed, one request at a time, over a quiet network
        for (int round = 0; round < 6 && _failure.isEmpty(); ++round) {
            bool any = false;
            exploreAll();
            if (!quietScan()) {
                return;
            }
            drainFeed();
            for (const auto &op : _ops) {
                if (op->retry && !op->finished && (op->create || _replica.count(op->itemId)) && _failure.isEmpty()) {
                    any = true;
                    launch(*op);
                    if (!waitFor([&] { return !op->inFlight; })) {
                        return;
                    }
                }
            }
            if (!any) {
                break;
            }
        }
        for (const auto &op : _ops) {
            if (op->retry && !op->finished && op->token >= 0 && _replica.count(op->itemId.isEmpty() ? op->parentId : op->itemId)) {
                fail(QStringLiteral("op %1 (%2) never succeeded: %3").arg(op->number).arg(describe(*op), op->lastError));
            }
        }
        exploreAll();
        if (!quietScan() || !quietScan()) {
            return;
        }
        drainFeed();
        if (!_violations.isEmpty()) {
            fail(_violations.join(QStringLiteral("; ")));
            return;
        }
        checkStore();
        // every edit the system believes uploaded: its content was on the server (checkReply) - and is not lost since
        for (const auto &op : _ops) {
            if (op->believedUploaded && !_everWritten.contains(op->token)) {
                fail(QStringLiteral("op %1 (%2): a local edit believed uploaded, never on the server").arg(op->number).arg(describe(*op)));
            }
        }
        // the store, and the system's items, equal the server's tree
        const auto tree = serverTree();
        std::map<QString, std::tuple<QString, bool, qint64>> stored;
        for (const auto &row : _space.store.workingSet({}, -1)) {
            const auto path = _space.store.relativePath(row.id);
            if (!path) {
                fail(QStringLiteral("the stored %1 has no path%2").arg(row.name, _orphans.contains(row.id) ? QStringLiteral(" (an orphan)") : QString()));
                return;
            }
            stored[*path] = {row.id, row.isDir, row.isDir ? 0 : row.size};
            const FileInfo *info = serverAt(*path);
            if (info && !row.isDir && row.etag != QString::fromUtf8(info->etag)) {
                fail(QStringLiteral("the stored %1 has another etag than the server").arg(*path));
            }
        }
        if (stored != tree) {
            for (const auto &row : _space.store.workingSet({}, -1)) {
                trace(QStringLiteral("  store: %1 %2/%3 dir %4 etag %5 children_etag %6 seq %7")
                          .arg(row.id, row.parentId, row.name)
                          .arg(row.isDir)
                          .arg(row.etag, row.childrenEtag.isNull() ? QStringLiteral("NULL") : row.childrenEtag)
                          .arg(row.changeSeq));
            }
            trace(QStringLiteral("  server: root etag %1, last_root_etag %2").arg(QString::fromUtf8(remote().etag), _space.store.space(spaceId)->lastRootEtag));
            for (const auto &entry : walk()) {
                trace(QStringLiteral("  server: %1 %2 dir %3 etag %4").arg(entry.path, entry.id).arg(entry.isDir).arg(QString::fromUtf8(entry.etag)));
            }
            fail(QStringLiteral("the store is not the server's tree: ") + diff(stored, tree));
            return;
        }
        // strict (W5-A): a DeletionRejected's item and what a NoSuchItem dropped are announced again, so the system ends where the server is
        std::map<QString, std::tuple<QString, bool, qint64>> known;
        for (const auto &[id, item] : _replica) {
            const auto path = replicaPath(id);
            if (!path) {
                fail(QStringLiteral("the system has %1 %2 without a place").arg(id, item.name));
                return;
            }
            known[*path] = {id, item.isDir, item.isDir ? 0 : item.size};
        }
        if (known != tree) {
            for (const auto &[id, item] : _replica) {
                trace(QStringLiteral("  system: %1 %2/%3 size %4").arg(id, item.parentId, item.name).arg(item.size));
            }
            for (const auto &row : _space.store.workingSet({}, -1)) {
                trace(QStringLiteral("  store: %1 %2/%3 size %4 etag %5").arg(row.id, row.parentId, row.name).arg(row.size).arg(row.etag));
            }
            fail(QStringLiteral("what the system has is not the server's tree: ") + diff(known, tree));
        }
    }

    static QString diff(const std::map<QString, std::tuple<QString, bool, qint64>> &have, const std::map<QString, std::tuple<QString, bool, qint64>> &want)
    {
        QStringList out;
        for (const auto &[path, entry] : have) {
            const auto it = want.find(path);
            if (it == want.end()) {
                out.append(QStringLiteral("extra %1").arg(path));
            } else if (it->second != entry) {
                out.append(QStringLiteral("different %1 (id %2 vs %3, size %4 vs %5)")
                               .arg(path, std::get<0>(entry), std::get<0>(it->second))
                               .arg(std::get<2>(entry))
                               .arg(std::get<2>(it->second)));
            }
        }
        for (const auto &[path, entry] : want) {
            if (!have.count(path)) {
                out.append(QStringLiteral("missing %1").arg(path));
            }
        }
        return out.join(QStringLiteral(", "));
    }

    quint32 _seed;
    QRandomGenerator _rng;
    bool _checksums;
    Space _space;
    bool _alive = true;
    bool _chaos = false;
    int _faultRate = 7;
    int _mutationRate = 20;
    int _iteration = 0;
    int _offlineUntil = -1;
    int _lastToken = 0;
    int _lastId = 0;
    bool _exclusiveInFlight = false;
    QString _failure;
    QStringList _violations;
    QStringList _log;
    std::map<QString, int> _stats;
    // the server's lineage: the contents every file ever had, by id
    QHash<QString, QList<int>> _history;
    QSet<int> _everWritten;
    QSet<QString> _everIds;
    QSet<QString> _orphans;
    QSet<QString> _stale;
    /// moves and renames by the other user: per item, the count when it was last moved
    int _otherMoves = 0;
    QHash<QString, int> _movedByOther;
    QSet<QString> _reportedOrphans;
    // the system
    std::map<QString, Item> _replica;
    QByteArray _anchor;
    std::vector<std::unique_ptr<Op>> _ops;
    QHash<int, Op *> _opsByToken;
    QHash<QString, Op *> _deleting;
    QHash<QString, Op *> _moving;
};


// ---- the collision model (testModelBasedCollisions) ----

/// The mtime of a content in the collision model: three values only, so that the conflict names of different writes coincide.
qint64 collisionMtime(int token)
{
    return 1'700'300'000 + token % 3;
}

/** name, then the names a write of it may take (ruling 6a): conflictFileName() and its numbered successors, as the backend
 * numbers them (" (2)" before the extension). Five of them are tried; the sixth is one too many.
 */
QStringList collisionFamily(const QString &name, qint64 mtime)
{
    QStringList names{name};
    const QString copy = ConflictPolicy::conflictFileName(name, mtime);
    const qsizetype dot = name.lastIndexOf(QLatin1Char('.'));
    const QString extension = dot > 0 ? name.mid(dot) : QString();
    names.append(copy);
    for (int number = 2; number <= 6; ++number) {
        const QString suffix = QStringLiteral(" (%1)").arg(number);
        if (!extension.isEmpty() && copy.endsWith(extension)) {
            names.append(QString(copy.chopped(extension.size()) + suffix + extension));
        } else {
            names.append(QString(copy + suffix));
        }
    }
    return names;
}

/** One randomised run of name collisions (ruling 6a) against a server that other people change.
 *
 * The server is a FileInfo tree behind the fixture's request hook, which answers as WebDAV does (409 for a missing parent, 405
 * for an existing name on MKCOL, 412 for a MOVE with Overwrite: F onto a taken name) and either honours If-None-Match: * on a
 * PUT (412) or ignores it as oCIS does (the PUT overwrites). "Another user" creates files and folders, and renames and moves
 * files, at the name asked for and at its conflict names (same content as the local item or other, files and folders), before
 * the request and at the arrival of its requests. Requests fail before the server acts, or are applied and their replies lost;
 * the host state goes Offline and back while a write is in flight. The simulated fileproviderd issues one request at a time
 * (createItem, or modifyItem for a rename or move), sends it again when it fails, and scans now and then.
 *
 * On a server that ignores If-None-Match a PUT cannot be made safe against a file that appears between the look and the PUT,
 * so there the other user never takes a name the backend has just looked at and found free (nor the name of a PUT as it
 * arrives). Everything else is open to it, on both servers.
 *
 * The checks:
 * - at every request: nothing the backend sends overwrites (a PUT onto a name that exists, a MOVE onto one), the backend
 *   deletes nothing, moves only the item of its request, and never moves an item that already is at a conflict name of the
 *   request on to another one; a request makes no second copy of the same file (a retry adopts the copy of the first
 *   attempt; a folder is the documented exception, a folder at a conflict name is no match: the next name);
 * - at every request and every reply: no item of the server changes name, parent, type or bytes unless the other user moved
 *   it or the request is its move (nothing is deleted, nothing replaced);
 * - every reply: completed once, the descriptor closed, never FilenameCollision, an item with its place in the store, at the
 *   name asked for or at one of the first five conflict names, which is on the server as the reply says (the new content,
 *   or the item moved, or the folder); a conflict name only for an item the request made or moved (a file with the content
 *   of the local one is adopted, and so is a folder at the name asked for);
 * - a reply under another name: the server's item at the name asked for is known to the store (and signalled) soon after;
 * - the store never has two live rows with one name;
 * - at the end, on a quiet network and after a scan: the store is the server's tree, every request that did not succeed was
 *   refused for lack of a free name among the five, every attempt completed exactly once.
 */
class CollisionModel
{
public:
    enum class Kind { CreateFile, Reimport, CreateFolder, Rename, Move };

    struct Op
    {
        int number = 0;
        Kind kind = Kind::CreateFile;
        QString parentId;
        QString parentPath;
        /// the name asked for, and its family
        QString name;
        QStringList family;
        /// rename or move: the item
        QString itemId;
        int token = -1;
        qint64 mtime = 0;
        Item item;
        ItemVersion base;
        quint64 fields = 0;
        quint64 options = 0;
        int attempts = 0;
        bool finished = false;
        /// the ids the backend created for it (a PUT of a new file, a MKCOL)
        QSet<QString> createdIds;
        QString lastError;
        ErrorCode lastCode = ErrorCode::Unsupported;
        /// the item at the name asked for when a reply came under another name: the store must learn it
        QString revealId;
        bool isDir() const { return kind == Kind::CreateFolder; }
        bool creates() const { return kind == Kind::CreateFile || kind == Kind::Reimport || kind == Kind::CreateFolder; }
        bool hasContents() const { return kind == Kind::CreateFile || kind == Kind::Reimport; }
    };

    struct Attempt
    {
        int completions = 0;
        bool fdClosed = false;
    };

    CollisionModel(quint32 seed, bool honoursIfNoneMatch, bool checksums)
        : _seed(seed)
        , _rng(seed)
        , _honours(honoursIfNoneMatch)
        , _checksums(checksums)
        , _space(FileInfo())
    {
    }

    ~CollisionModel()
    {
        // the backend answers what is pending when it goes away, after the members below are gone
        _alive = false;
        _space.recordRequests();
    }

    QString failure() const { return _failure; }
    int stat(const QString &name) const
    {
        const auto it = _stats.find(name);
        return it == _stats.end() ? 0 : it->second;
    }
    QString summary() const
    {
        QStringList parts;
        for (const auto &[name, count] : _stats) {
            parts.append(QStringLiteral("%1=%2").arg(name).arg(count));
        }
        return QStringLiteral("seed %1: ").arg(_seed) + parts.join(QLatin1Char(' '));
    }

    void run(int ops)
    {
        if (!_space.opened()) {
            fail(QStringLiteral("the store did not open"));
            return;
        }
        remote().fileId = "idroot";
        setup();
        for (int i = 0; i < ops && _failure.isEmpty(); ++i) {
            if (Op *op = makeOp()) {
                stage(*op);
                runOp(*op);
            }
            if (_failure.isEmpty() && chance(25)) {
                _space.backend->requestScan();
            }
        }
        if (_failure.isEmpty()) {
            finish();
        }
    }

private:
    // ---- helpers ----

    bool chance(int percent) { return _rng.bounded(100) < percent; }

    void fail(const QString &message)
    {
        if (_failure.isEmpty()) {
            _failure = QStringLiteral("seed %1 (%2, %3), op %4: ")
                           .arg(_seed)
                           .arg(_honours ? "honours If-None-Match" : "ignores If-None-Match", _checksums ? "checksums" : "size and mtime")
                           .arg(_current ? _current->number : 0)
                + message;
            if (qEnvironmentVariableIsSet("FP_MODEL_TRACE_DIR")) {
                QFile file(qEnvironmentVariable("FP_MODEL_TRACE_DIR")
                    + QStringLiteral("/collision-seed-%1-%2-%3.log").arg(_seed).arg(_honours ? "honours" : "ignores", _checksums ? "checksum" : "etag"));
                if (file.open(QIODevice::WriteOnly)) {
                    file.write((_log.join(QLatin1Char('\n')) + QStringLiteral("\nFAILED: ") + _failure).toUtf8());
                }
            }
        }
    }

    void trace(const QString &line)
    {
        if (qEnvironmentVariableIsSet("FP_MODEL_TRACE_DIR")) {
            _log.append(line);
        }
    }

    static QString parentPathOf(const QString &path)
    {
        const auto slash = path.lastIndexOf(QLatin1Char('/'));
        return slash < 0 ? QString() : path.left(slash);
    }
    static QString join(const QString &dir, const QString &name) { return dir.isEmpty() ? name : dir + QLatin1Char('/') + name; }
    static bool isWithin(const QString &path, const QString &dir) { return path == dir || path.startsWith(dir + QLatin1Char('/')); }

    FileInfo &remote() { return _space.remote(); }
    FileInfo *serverAt(const QString &path) { return path.isEmpty() ? &remote() : remote().find(path); }
    QByteArray freshId() { return QByteArrayLiteral("id") + QByteArray::number(++_lastId).rightJustified(5, '0'); }

    QByteArray checksumHeaderOf(int token)
    {
        return QByteArrayLiteral("SHA1:") + checksumOf(tokenContent(token), CheckSums::Algorithm::SHA1);
    }

    /// A file of the server with token's content (the other user's, or the backend's PUT).
    FileInfo *putFile(const QString &path, int token)
    {
        FileInfo *info = remote().create(path, static_cast<quint64>(tokenSize + token), char('a' + token % 26));
        info->fileId = freshId();
        info->fileSize = info->contentSize;
        info->setLastModifiedFromSecondsUTC(collisionMtime(token));
        info->checksums = _checksums ? checksumHeaderOf(token) : QByteArray();
        remote().find(path, /*invalidateEtags=*/true);
        return info;
    }

    FileInfo *putFolder(const QString &path)
    {
        FileInfo *info = remote().createDir(path);
        info->fileId = freshId();
        return info;
    }

    // ---- what the server has, as the model expects it ----

    struct State
    {
        QString parentId;
        QString name;
        bool isDir = false;
        qint64 size = 0;
        char contentChar = 0;
        bool operator==(const State &other) const
        {
            return std::tie(parentId, name, isDir, size, contentChar) == std::tie(other.parentId, other.name, other.isDir, other.size, other.contentChar);
        }
    };

    void snapshotInto(const FileInfo &dir, const QString &path, std::map<QString, State> *out, std::map<QString, QString> *paths)
    {
        for (const auto &child : dir.children) {
            const QString id = QString::fromUtf8(child.fileId);
            (*out)[id] = State{QString::fromUtf8(dir.fileId), child.name, child.isDir, child.isDir ? 0 : static_cast<qint64>(child.contentSize),
                child.isDir ? char(0) : child.contentChar};
            const QString childPath = join(path, child.name);
            if (paths) {
                (*paths)[id] = childPath;
            }
            if (child.isDir) {
                snapshotInto(child, childPath, out, paths);
            }
        }
    }

    /// No item changed but by the other user's own moves and the move of the request: nothing is renamed, replaced or overwritten.
    void checkState(const QString &when)
    {
        std::map<QString, State> now;
        snapshotInto(remote(), QString(), &now, nullptr);
        for (const auto &[id, state] : _expected) {
            const auto it = now.find(id);
            if (it == now.end()) {
                fail(QStringLiteral("%1: the server's %2 (%3) is gone").arg(when, id, state.name));
                return;
            }
            if (!(it->second == state)) {
                fail(QStringLiteral("%1: the server's %2 changed: %3 in %4 (%5 bytes of '%6') became %7 in %8 (%9 bytes of '%10')")
                         .arg(when, id, state.name, state.parentId)
                         .arg(state.size)
                         .arg(QChar::fromLatin1(state.contentChar), it->second.name, it->second.parentId)
                         .arg(it->second.size)
                         .arg(QChar::fromLatin1(it->second.contentChar)));
                return;
            }
        }
        // what is new is expected from now on
        for (const auto &[id, state] : now) {
            _expected.emplace(id, state);
        }
    }

    /// An item moved by someone entitled to: the other user, or the backend moving the item of its request.
    void expectMoved(const QString &id, const QString &newParentId, const QString &newName)
    {
        const auto it = _expected.find(id);
        if (it != _expected.end()) {
            it->second.parentId = newParentId;
            it->second.name = newName;
        }
    }

    // ---- the other user ----

    enum class Other { FileOther, FileSame, Folder, Noise };

    bool isFreeFor(const QString &path, const QSet<QString> &prot)
    {
        return !prot.contains(path) && !serverAt(path) && serverAt(parentPathOf(path)) && serverAt(parentPathOf(path))->isDir;
    }

    /// A file or folder of the other user at path, or one of its noise files moved there.
    bool otherTakes(const QString &path, Other what, const QSet<QString> &prot)
    {
        if (!isFreeFor(path, prot)) {
            return false;
        }
        switch (what) {
        case Other::FileOther:
            putFile(path, _otherToken++);
            ++_stats["other-file"];
            break;
        case Other::FileSame:
            if (!_current || _current->token < 0) {
                putFile(path, _otherToken++);
            } else {
                putFile(path, _current->token);
                ++_stats["other-same-content"];
            }
            break;
        case Other::Folder:
            putFolder(path);
            putFile(path + QStringLiteral("/inside"), _otherToken++);
            ++_stats["other-folder"];
            break;
        case Other::Noise: {
            // one of its own files, moved or renamed to the name
            QStringList candidates;
            for (const auto &id : std::as_const(_noise)) {
                candidates.append(id);
            }
            if (candidates.isEmpty()) {
                return false;
            }
            const QString id = candidates.at(_rng.bounded(candidates.size()));
            std::map<QString, State> now;
            std::map<QString, QString> paths;
            snapshotInto(remote(), QString(), &now, &paths);
            if (!paths.count(id)) {
                _noise.remove(id);
                return false;
            }
            const FileInfo *dest = serverAt(parentPathOf(path));
            remote().rename(paths[id], path);
            expectMoved(id, QString::fromUtf8(dest->fileId), path.mid(path.lastIndexOf(QLatin1Char('/')) + 1));
            // at a name a request may take: it stays there
            _noise.remove(id);
            ++_stats["other-moved-in"];
            break;
        }
        }
        trace(QStringLiteral("  other takes %1").arg(path));
        return true;
    }

    void otherNoise(const QSet<QString> &prot)
    {
        static const QStringList dirs{QString(), QStringLiteral("A"), QStringLiteral("B"), QStringLiteral("A/sub"), QStringLiteral("B/bsub")};
        const QString path = join(dirs.at(_rng.bounded(dirs.size())), QStringLiteral("n%1").arg(_rng.bounded(8)));
        if (isFreeFor(path, prot)) {
            const FileInfo *info = putFile(path, _otherToken++);
            _noise.insert(QString::fromUtf8(info->fileId));
        }
    }

    /// A name of the family of the request being served, the first more likely than the later.
    QString someFamilyPath(const Op &op)
    {
        static const int weights[] = {35, 25, 15, 10, 7, 5, 3};
        int roll = _rng.bounded(100);
        int index = 0;
        for (; index < 6 && roll >= weights[index]; ++index) {
            roll -= weights[index];
        }
        return join(op.parentPath, op.family.at(index));
    }

    Other someOther(const Op &op)
    {
        const int roll = _rng.bounded(100);
        if (op.kind == Kind::CreateFolder) {
            return roll < 40 ? Other::Folder : roll < 80 ? Other::FileOther : Other::Noise;
        }
        if (op.hasContents()) {
            return roll < 25 ? Other::FileSame : roll < 70 ? Other::FileOther : roll < 85 ? Other::Folder : Other::Noise;
        }
        return roll < 45 ? Other::FileOther : roll < 70 ? Other::Folder : Other::Noise;
    }

    /// The other user's work while the backend is at it.
    void inject(const QSet<QString> &prot)
    {
        const int roll = _rng.bounded(100);
        if (roll < 55 && _current) {
            otherTakes(someFamilyPath(*_current), someOther(*_current), prot);
        } else if (roll < 65 && _current) {
            // everything the request may take, but one
            const int spare = 1 + _rng.bounded(6);
            for (int index = 0; index < 7; ++index) {
                if (index != spare) {
                    otherTakes(join(_current->parentPath, _current->family.at(index)), chance(30) ? Other::Folder : Other::FileOther, prot);
                }
            }
            ++_stats["other-blockade"];
        } else {
            otherNoise(prot);
        }
    }

    /// Before the request: the other user has been at the names already.
    void stage(Op &op)
    {
        // _current is set for the sake of someOther() and otherTakes()
        _current = &op;
        const QSet<QString> none;
        if (chance(60)) {
            otherTakes(join(op.parentPath, op.family.at(0)), someOther(op), none);
        }
        if (chance(30)) {
            otherTakes(join(op.parentPath, op.family.at(1)), someOther(op), none);
        }
        if (chance(15)) {
            otherTakes(join(op.parentPath, op.family.at(2)), someOther(op), none);
        }
        if (chance(3)) {
            // all of them, but a name (so, now and then, none is left)
            const int spare = chance(50) ? 6 : _rng.bounded(7);
            for (int index = 0; index < 7; ++index) {
                if (index != spare) {
                    otherTakes(join(op.parentPath, op.family.at(index)), chance(30) ? Other::Folder : Other::FileOther, none);
                }
            }
            ++_stats["other-blockade"];
        }
        checkState(QStringLiteral("before the request"));
    }

    // ---- the server ----

    QNetworkReply *errorReply(QNetworkAccessManager::Operation op, const QNetworkRequest &request, int status)
    {
        return new FakeErrorReply(op, request, fakeAm(_space.account()), status);
    }

    static QByteArray verbOf(QNetworkAccessManager::Operation op, const QNetworkRequest &request)
    {
        QByteArray verb = request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray();
        if (verb.isEmpty() && op == QNetworkAccessManager::GetOperation) {
            verb = "GET";
        } else if (verb.isEmpty() && op == QNetworkAccessManager::PutOperation) {
            verb = "PUT";
        } else if (verb.isEmpty() && op == QNetworkAccessManager::DeleteOperation) {
            verb = "DELETE";
        }
        return verb;
    }

    /// The request hook: the server, its faults and the other user.
    QNetworkReply *handle(QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *device)
    {
        const QByteArray verb = verbOf(op, request);
        const QString path = getFilePathFromUrl(request.url());
        if (!_alive || path.isNull() || (verb != "PROPFIND" && verb != "PUT" && verb != "MKCOL" && verb != "MOVE" && verb != "DELETE")) {
            return nullptr;
        }
        const bool isWrite = verb != "PROPFIND";
        const QString destination = verb == "MOVE" ? getFilePathFromUrl(QUrl::fromEncoded(request.rawHeader("Destination"))) : QString();
        trace(QStringLiteral("server: %1 %2 %3 %4").arg(QString::fromUtf8(verb), path, destination, QString::fromUtf8(request.rawHeader("If-None-Match"))));
        checkState(QStringLiteral("at %1 %2").arg(QString::fromUtf8(verb), path));
        if (verb == "DELETE") {
            _violations.append(QStringLiteral("the backend sent DELETE %1").arg(path));
            return errorReply(op, request, 500);
        }
        if (_chaos && chance(_mutationRate)) {
            QSet<QString> prot;
            if (!_honours) {
                // a PUT that ignores If-None-Match overwrites what appeared since the look: not to be made safe
                prot = _lookedFree;
                if (verb == "PUT") {
                    prot.insert(path);
                }
            }
            inject(prot);
        }
        int fault = 0; // 1 fails before the server acts, 2 loses the reply
        if (_chaos && chance(_faultRate)) {
            fault = isWrite ? 1 + _rng.bounded(2) : 1;
        }
        if (fault == 1) {
            ++_stats["fault-before"];
            QNetworkReply *reply = errorReply(op, request, chance(50) ? 500 : 503);
            if (chance(25)) {
                static_cast<FakeErrorReply *>(reply)->setError(QNetworkReply::TimeoutError, QStringLiteral("timeout"));
            }
            return reply;
        }
        QNetworkReply *reply = serve(verb, op, request, device, path, destination);
        if (reply && fault == 2) {
            // applied, and the client never hears of it
            ++_stats["fault-reply-lost"];
            if (qobject_cast<FakeErrorReply *>(reply)) {
                return reply;
            }
            delete reply;
            return errorReply(op, request, 500);
        }
        return reply;
    }

    QNetworkReply *serve(const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *device, const QString &path,
        const QString &destination)
    {
        auto *am = fakeAm(_space.account());
        if (verb == "PROPFIND") {
            if (request.rawHeader("Depth") == "0") {
                if (serverAt(path)) {
                    _lookedFree.remove(path);
                } else if (_current) {
                    _lookedFree.insert(path);
                }
            }
            return new FakePropfindReply(remote(), op, request, am);
        }
        if (!_current) {
            _violations.append(QStringLiteral("%1 %2 outside of a request").arg(QString::fromUtf8(verb), path));
            return errorReply(op, request, 500);
        }
        Op &owner = *_current;
        _lookedFree.remove(path);
        FileInfo *target = serverAt(path);
        FileInfo *parent = serverAt(parentPathOf(path));
        if (verb == "PUT") {
            const QByteArray payload = device ? device->readAll() : QByteArray();
            if (!parent || !parent->isDir) {
                return errorReply(op, request, chance(50) ? 409 : 404);
            }
            if (target && target->isDir) {
                return errorReply(op, request, 405);
            }
            if (target && request.rawHeader("If-None-Match") == "*" && _honours) {
                ++_stats["put-412"];
                return errorReply(op, request, 412);
            }
            const int token = static_cast<int>(payload.size()) - tokenSize;
            if (payload != tokenContent(token) || token != owner.token) {
                _violations.append(QStringLiteral("PUT %1 sent content that is not the request's (%2 bytes)").arg(path).arg(payload.size()));
                return errorReply(op, request, 500);
            }
            if (target) {
                // only a server that ignores If-None-Match gets here, and the backend has looked: it must not have sent this
                _violations.append(QStringLiteral("PUT %1 overwrote %2 (a file of %3 bytes) with the content of op %4")
                                       .arg(path, QString::fromUtf8(target->fileId))
                                       .arg(target->contentSize)
                                       .arg(owner.number));
                target->contentSize = static_cast<quint64>(payload.size());
                target->fileSize = target->contentSize;
                target->contentChar = payload.at(0);
                remote().find(path, /*invalidateEtags=*/true);
                return errorReply(op, request, 500);
            }
            if (owner.hasContents() && !owner.createdIds.isEmpty()) {
                // the retry finds its earlier upload (checksum, else size and mtime) and adopts it: never a second copy
                _violations.append(QStringLiteral("PUT %1 made another copy of the content of op %2 (an earlier one is %3)")
                                       .arg(path)
                                       .arg(owner.number)
                                       .arg(owner.createdIds.values().first()));
            }
            FileInfo *info = putFile(path, token);
            info->setLastModifiedFromSecondsUTC(request.rawHeader("X-OC-Mtime").toLongLong());
            const QString id = QString::fromUtf8(info->fileId);
            owner.createdIds.insert(id);
            _claimed.insert(id);
            ++_stats["backend-put"];
            return new ScriptedReply(op, request, am, 200, {}, {{"OC-ETag", info->etag}, {"ETag", info->etag}, {"OC-FileId", info->fileId}, {"X-OC-MTime", "accepted"}});
        }
        if (verb == "MKCOL") {
            if (!parent || !parent->isDir) {
                return errorReply(op, request, 409);
            }
            if (target) {
                ++_stats["mkcol-405"];
                return errorReply(op, request, 405);
            }
            FileInfo *created = putFolder(path);
            owner.createdIds.insert(QString::fromUtf8(created->fileId));
            _claimed.insert(QString::fromUtf8(created->fileId));
            ++_stats["backend-mkcol"];
            return new ScriptedReply(op, request, am, 201, {}, {{"OC-FileId", created->fileId}});
        }
        // MOVE
        if (!target) {
            return errorReply(op, request, 404);
        }
        FileInfo *destParent = serverAt(parentPathOf(destination));
        if (destination.isEmpty() || !destParent || !destParent->isDir) {
            return errorReply(op, request, 409);
        }
        if (isWithin(destination, path)) {
            return errorReply(op, request, 403);
        }
        if (request.rawHeader("Overwrite") != "F") {
            _violations.append(QStringLiteral("MOVE %1 -> %2 without Overwrite: F").arg(path, destination));
            return errorReply(op, request, 500);
        }
        if (serverAt(destination)) {
            ++_stats["move-412"];
            return errorReply(op, request, 412);
        }
        const QString id = QString::fromUtf8(target->fileId);
        if (owner.creates() || id != owner.itemId) {
            // the item at the path was replaced after the backend checked its id (a MOVE cannot be made conditional on it): not
            // possible here, the other user never moves what the system has
            _violations.append(QStringLiteral("MOVE %1 -> %2 moves %3, the request is for %4").arg(path, destination, id, owner.itemId));
            return errorReply(op, request, 500);
        }
        const QString destName = destination.mid(destination.lastIndexOf(QLatin1Char('/')) + 1);
        const QString sourceName = path.mid(path.lastIndexOf(QLatin1Char('/')) + 1);
        if (destName != owner.name && owner.family.contains(destName) && owner.family.contains(sourceName) && parentPathOf(path) == parentPathOf(destination)) {
            _violations.append(QStringLiteral("MOVE %1 -> %2 moves an item that is at a conflict name already to another one").arg(path, destination));
        }
        remote().rename(path, destination);
        expectMoved(id, QString::fromUtf8(destParent->fileId), destName);
        ++_stats["backend-move"];
        return new ScriptedReply(op, request, am, 201, {}, {});
    }

    // ---- the system ----

    void setup()
    {
        // the server before the client has seen it
        for (const char *dir : {"A", "B", "A/sub", "B/bsub"}) {
            putFolder(QString::fromLatin1(dir));
        }
        for (const char *file : {"r1", "A/a1", "A/a2", "B/b1", "B/b2", "A/sub/s1"}) {
            putFile(QString::fromLatin1(file), _otherToken++);
        }
        // known to the system: the initial items
        _space.recordRequests([this](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *device) {
            return handle(op, request, device);
        });
        if (const auto started = _space.start(); started->error) {
            fail(QStringLiteral("start: ") + started->error.message);
            return;
        }
        exploreAll();
        std::map<QString, State> now;
        snapshotInto(remote(), QString(), &now, nullptr);
        for (const auto &[id, state] : now) {
            _claimed.insert(id);
        }
        // the folders the requests are made in stay where they are
        for (const auto &dir : dirPaths()) {
            _fixedDirs.insert(QString::fromUtf8(serverAt(dir)->fileId));
        }
        checkState(QStringLiteral("setup"));
        _chaos = true;
    }

    /// Lists every folder the store has, as Finder would when the user opens them.
    void exploreAll()
    {
        QSet<QString> seen;
        for (bool more = true; more && _failure.isEmpty();) {
            more = false;
            for (const auto &row : _space.store.workingSet({}, -1)) {
                if (row.isDir && !seen.contains(row.id)) {
                    seen.insert(row.id);
                    more = true;
                    _space.enumerateAll(row.id);
                    break;
                }
            }
        }
    }

    static const QStringList &dirPaths()
    {
        static const QStringList dirs{QString(), QStringLiteral("A"), QStringLiteral("B"), QStringLiteral("A/sub"), QStringLiteral("B/bsub")};
        return dirs;
    }

    QString pickName()
    {
        static const QStringList pool{QStringLiteral("x"), QStringLiteral("y.txt"), QStringLiteral("z"), QStringLiteral("w.md"), QStringLiteral("v"),
            QStringLiteral("u.txt")};
        return pool.at(_rng.bounded(pool.size()));
    }

    /// A new request of the system, from what it has; nullptr when there is none to make now.
    Op *makeOp()
    {
        auto op = std::make_unique<Op>();
        op->number = static_cast<int>(_ops.size()) + 1;
        const int roll = _rng.bounded(100);
        op->kind = roll < 28 ? Kind::CreateFile : roll < 40 ? Kind::Reimport : roll < 54 ? Kind::CreateFolder : roll < 77 ? Kind::Rename : Kind::Move;
        const QString parentPath = dirPaths().at(_rng.bounded(dirPaths().size()));
        op->name = pickName();
        if (op->creates()) {
            op->parentPath = parentPath;
            op->parentId = QString::fromUtf8(serverAt(parentPath)->fileId);
            op->token = op->hasContents() ? ++_lastToken : -1;
            op->mtime = collisionMtime(op->hasContents() ? op->token : op->number);
            op->options = op->kind == Kind::Reimport ? CreateOption::MayAlreadyExist : 0;
            op->item = Space::newItem(op->parentId, op->name, op->isDir(), op->mtime);
            op->fields = ItemField::Filename | ItemField::ParentItemIdentifier | ItemField::ContentModificationDate | (op->hasContents() ? ItemField::Contents : 0);
        } else {
            // an item the system has and the other user doesn't touch
            std::map<QString, State> now;
            std::map<QString, QString> paths;
            snapshotInto(remote(), QString(), &now, &paths);
            QStringList items;
            for (const auto &id : std::as_const(_claimed)) {
                const auto row = _space.store.item(id);
                if (row && row->parentId != rootContainerId() && !_fixedDirs.contains(id) && paths.count(id) && _space.store.relativePath(id)) {
                    items.append(id);
                }
            }
            std::sort(items.begin(), items.end());
            if (items.isEmpty()) {
                return nullptr;
            }
            op->itemId = items.at(_rng.bounded(items.size()));
            const StoredItem row = *_space.store.item(op->itemId);
            const QString itemPath = paths[op->itemId];
            // a rename stays in the folder the system has the item in (the store's, which an unanswered request of an earlier
            // reply may have left behind the server's)
            QString targetPath = _space.store.relativePath(row.parentId).value_or(QString());
            if (op->kind == Kind::Move) {
                targetPath = dirPaths().at(_rng.bounded(dirPaths().size()));
                if (row.isDir && isWithin(targetPath, itemPath)) {
                    return nullptr;
                }
            }
            if (targetPath == _space.store.relativePath(row.parentId).value_or(QString()) && op->name == row.name) {
                return nullptr;
            }
            op->parentPath = targetPath;
            op->parentId = QString::fromUtf8(serverAt(targetPath)->fileId);
            op->mtime = collisionMtime(op->number);
            op->item = _space.stored(op->itemId);
            op->base = _space.versionOfStored(op->itemId);
            op->item.name = op->name;
            op->item.mtime = op->mtime;
            op->fields = ItemField::Filename;
            if (op->kind == Kind::Move) {
                op->item.parentId = op->parentId;
                op->fields |= ItemField::ParentItemIdentifier;
            }
        }
        // names the system knows are not asked for: it would have no reason to
        if (_space.store.childByName(op->parentId, op->name)) {
            return nullptr;
        }
        op->family = collisionFamily(op->name, op->mtime);
        _ops.push_back(std::move(op));
        return _ops.back().get();
    }

    void launch(Op &op, std::shared_ptr<Attempt> attempt)
    {
        ++op.attempts;
        _current = &op;
        _lookedFree.clear();
        const QString transferId = QStringLiteral("t%1.%2").arg(op.number).arg(op.attempts);
        const int fd = op.hasContents() ? _space.newSource(tokenContent(op.token)) : -1;
        if (op.hasContents() && fd < 0) {
            fail(QStringLiteral("no source file"));
            return;
        }
        trace(QStringLiteral("launch op %1 kind %2 attempt %3 name %4 in %5").arg(op.number).arg(static_cast<int>(op.kind)).arg(op.attempts).arg(op.name, op.parentPath));
        const auto completion = [this, &op, fd, attempt](const Error &error, const Item &item, quint64 remaining, bool fetch) {
            onDone(op, *attempt, fd, error, item, remaining, fetch);
        };
        if (op.creates()) {
            _space.backend->createItem(op.item, op.fields, fd, op.options, transferId, completion);
        } else {
            _space.backend->modifyItem(op.item, op.base, op.fields, -1, 0, transferId, completion);
        }
    }

    bool waitFor(const std::function<bool()> &condition)
    {
        const bool ok = QTest::qWaitFor([&] { return condition() || !_failure.isEmpty(); }, 15s);
        if (!ok) {
            fail(QStringLiteral("a request never completed"));
        }
        return ok;
    }

    /// One attempt: sent, maybe interrupted by the host state, completed.
    void attempt(Op &op)
    {
        auto attempt = std::make_shared<Attempt>();
        _attempts.push_back(attempt);
        launch(op, attempt);
        if (!_failure.isEmpty()) {
            return;
        }
        if (_chaos && chance(7)) {
            for (int turns = _rng.bounded(1, 7); turns > 0 && attempt->completions == 0; --turns) {
                QCoreApplication::processEvents();
            }
            if (attempt->completions == 0) {
                ++_stats["abort"];
                _space.backend->setHostState(Vfs::HostState::Offline);
                QCoreApplication::processEvents();
                _space.backend->setHostState(Vfs::HostState::Online);
            }
        }
        if (!waitFor([&] { return attempt->completions > 0; })) {
            return;
        }
        // the store learns the server's item that has the name: soon after the reply
        if (!op.revealId.isEmpty()) {
            const QString id = op.revealId;
            op.revealId.clear();
            if (!QTest::qWaitFor([&] { return _space.store.item(id).has_value() || !_failure.isEmpty(); }, 15s)) {
                fail(QStringLiteral("the server's item %1 that had the name is not known to the store after the reply").arg(id));
                return;
            }
            ++_stats["taken-original-known"];
        }
        _chaos = _chaosWanted;
    }

    void runOp(Op &op)
    {
        // the system tries again a few times, with the other user's work going on
        for (int tries = 0; tries < 4 && !op.finished && _failure.isEmpty(); ++tries) {
            attempt(op);
            if (!op.finished && _failure.isEmpty() && chance(40)) {
                _space.backend->requestScan();
                for (int turns = _rng.bounded(1, 6); turns > 0; --turns) {
                    QCoreApplication::processEvents();
                }
            }
        }
        if (_failure.isEmpty()) {
            checkState(QStringLiteral("after op %1").arg(op.number));
            checkStore();
        }
    }

    void checkStore()
    {
        if (const auto duplicates = _space.duplicateNames(); !duplicates.isEmpty()) {
            fail(QStringLiteral("two live rows share a name: ") + duplicates.join(QLatin1Char(',')));
        }
    }

    void onDone(Op &op, Attempt &attempt, int fd, const Error &error, const Item &item, quint64 remaining, bool fetch)
    {
        if (!_alive) {
            return;
        }
        trace(QStringLiteral("done op %1: %2 %3 -> %4 %5 fetch %6").arg(op.number).arg(static_cast<int>(error.code)).arg(error.message, item.id, item.name).arg(fetch));
        if (++attempt.completions > 1) {
            fail(QStringLiteral("completed twice"));
            return;
        }
        if (fd >= 0 && !isClosed(fd)) {
            fail(QStringLiteral("the descriptor was open when the write completed"));
        }
        if (remaining != 0) {
            fail(QStringLiteral("remainingFields %1").arg(remaining));
        }
        if (error.code == ErrorCode::FilenameCollision) {
            fail(QStringLiteral("a write replied FilenameCollision (ruling 6a)"));
            return;
        }
        if (!_violations.isEmpty()) {
            fail(_violations.join(QStringLiteral("; ")));
            return;
        }
        if (error) {
            op.lastError = error.message;
            op.lastCode = error.code;
            ++_stats[QStringLiteral("error-%1").arg(static_cast<int>(error.code))];
            if (error.code == ErrorCode::CannotSynchronize && fiveTaken(op)) {
                ++_stats["five-names-taken"];
            }
            return;
        }
        checkReply(op, item, fetch);
        checkState(QStringLiteral("at the reply to op %1").arg(op.number));
        checkStore();
        if (_failure.isEmpty()) {
            op.finished = true;
        }
    }

    /// Whether the first five conflict names of the request are all taken on the server: a refusal for lack of a name.
    bool fiveTaken(const Op &op)
    {
        // a rename goes to the folder the store has the item in
        QString dir = op.parentPath;
        if (op.kind == Kind::Rename) {
            if (const auto row = _space.store.item(op.itemId)) {
                dir = _space.store.relativePath(row->parentId).value_or(dir);
            }
        }
        for (int index = 1; index <= 5; ++index) {
            if (!serverAt(join(dir, op.family.at(index)))) {
                return false;
            }
        }
        return true;
    }

    void checkReply(Op &op, const Item &item, bool fetch)
    {
        if (item.id.isEmpty()) {
            fail(QStringLiteral("a reply without an item"));
            return;
        }
        const int index = static_cast<int>(op.family.indexOf(item.name));
        if (index < 0 || index > 5) {
            fail(QStringLiteral("the reply's name %1 is neither the name asked for nor one of its first five conflict names").arg(item.name));
            return;
        }
        // a rename keeps the item in the folder the store has it in, which an earlier unanswered request may have left behind the
        // system's: the reply says where it is
        std::map<QString, State> now;
        std::map<QString, QString> paths;
        snapshotInto(remote(), QString(), &now, &paths);
        const QString dir = item.parentId == QString::fromUtf8(remote().fileId) ? QString() : paths[item.parentId];
        if (item.parentId != op.parentId && op.kind != Kind::Rename) {
            fail(QStringLiteral("the reply's parent is %1, the request's is %2").arg(item.parentId, op.parentId));
            return;
        }
        if (item.parentId != QString::fromUtf8(remote().fileId) && !paths.count(item.parentId)) {
            fail(QStringLiteral("the reply's parent %1 is not on the server").arg(item.parentId));
            return;
        }
        const FileInfo *info = serverAt(join(dir, item.name));
        if (!info || QString::fromUtf8(info->fileId) != item.id) {
            fail(QStringLiteral("the reply's item %1 %2 is not on the server where the reply puts it").arg(item.id, item.name));
            return;
        }
        if (info->isDir != item.isDir) {
            fail(QStringLiteral("the reply's item is a %1, the server's a %2").arg(item.isDir ? "folder" : "file", info->isDir ? "folder" : "file"));
            return;
        }
        const bool madeHere = op.createdIds.contains(item.id);
        const auto hasContentOf = [&](const FileInfo *file) {
            return !file->isDir && file->contentSize == static_cast<quint64>(tokenSize + op.token) && file->contentChar == char('a' + op.token % 26);
        };
        if (!op.creates()) {
            if (item.id != op.itemId || fetch) {
                fail(QStringLiteral("a rename or move replied %1 (fetch %2), not the item %3").arg(item.id).arg(fetch).arg(op.itemId));
                return;
            }
            ++_stats[index == 0 ? "move-to-requested-name" : "move-to-conflict-name"];
        } else if (op.kind == Kind::CreateFolder) {
            if (!info->isDir || fetch || (index > 0 && !madeHere)) {
                fail(QStringLiteral("a folder create replied %1 %2 (made here %3, fetch %4)").arg(item.id, item.name).arg(madeHere).arg(fetch));
                return;
            }
            ++_stats[index == 0 ? (madeHere ? "folder-at-requested-name" : "folder-merged") : "folder-at-conflict-name"];
        } else if (fetch) {
            // a re-import of a file that differs from the server's: the server's file is the reply, the local content is a copy
            if (op.kind != Kind::Reimport || index != 0 || info->isDir || hasContentOf(info)) {
                fail(QStringLiteral("a reply asking to fetch: %1 %2 for op kind %3").arg(item.id, item.name).arg(static_cast<int>(op.kind)));
                return;
            }
            bool copy = false;
            for (int i = 1; i <= 5 && !copy; ++i) {
                const FileInfo *candidate = serverAt(join(dir, op.family.at(i)));
                copy = candidate && hasContentOf(candidate);
            }
            if (!copy) {
                fail(QStringLiteral("a conflict copy was announced, none has the local content"));
                return;
            }
            ++_stats["reimport-conflict-copy"];
        } else {
            if (!hasContentOf(info)) {
                fail(QStringLiteral("a file create replied %1 %2, which has other content than the local file (%3 bytes)").arg(item.id, item.name).arg(info->contentSize));
                return;
            }
            if (index > 0 && !madeHere) {
                // an earlier attempt's copy, or the other user's file of the same content
                ++_stats["adopted-at-conflict-name"];
            } else if (!madeHere) {
                ++_stats["adopted-at-requested-name"];
            } else {
                ++_stats[index == 0 ? "created-at-requested-name" : "created-at-conflict-name"];
            }
        }
        if (index > 0 && !fetch) {
            // the server's item with the name: the store learns it after the reply
            const FileInfo *original = serverAt(join(dir, op.name));
            if (original && QString::fromUtf8(original->fileId) != item.id && chance(60)) {
                op.revealId = QString::fromUtf8(original->fileId);
                // quiet while it is awaited: a refused listing means a scan, which is not what is checked here
                _chaos = false;
            }
        }
    }

    // ---- the end: everything settled, the store is the server's tree ----

    bool quietScan()
    {
        for (int attempt = 0; attempt < 4; ++attempt) {
            if (!_space.scan()) {
                fail(QStringLiteral("a scan never finished"));
                return false;
            }
            if (!_space.scans.last()) {
                return true;
            }
        }
        fail(QStringLiteral("the quiet scan failed: ") + _space.scans.last().message);
        return false;
    }

    std::map<QString, std::tuple<QString, bool, qint64>> serverTree()
    {
        std::map<QString, std::tuple<QString, bool, qint64>> tree;
        std::map<QString, State> now;
        std::map<QString, QString> paths;
        snapshotInto(remote(), QString(), &now, &paths);
        for (const auto &[id, path] : paths) {
            tree[path] = {id, now[id].isDir, now[id].size};
        }
        return tree;
    }

    void finish()
    {
        _chaos = false;
        _chaosWanted = false;
        _space.backend->setHostState(Vfs::HostState::Online);
        // the system retries what failed, over a quiet network
        for (int round = 0; round < 6 && _failure.isEmpty(); ++round) {
            bool any = false;
            exploreAll();
            if (!quietScan()) {
                return;
            }
            for (const auto &op : _ops) {
                if (!op->finished && _failure.isEmpty()) {
                    any = true;
                    attempt(*op);
                }
            }
            if (!any) {
                break;
            }
        }
        for (const auto &op : _ops) {
            if (!op->finished && _failure.isEmpty() && !(op->lastCode == ErrorCode::CannotSynchronize && fiveTaken(*op))) {
                fail(QStringLiteral("op %1 (kind %2 %3 in %4) never succeeded and was not refused for lack of a name: %5 (%6)")
                         .arg(op->number)
                         .arg(static_cast<int>(op->kind))
                         .arg(op->name, op->parentPath, op->lastError)
                         .arg(static_cast<int>(op->lastCode)));
            }
        }
        exploreAll();
        if (!quietScan() || !quietScan()) {
            return;
        }
        // late completions: none
        QTest::qWait(100);
        for (const auto &attempt : _attempts) {
            if (attempt->completions != 1) {
                fail(QStringLiteral("an attempt completed %1 times").arg(attempt->completions));
                return;
            }
        }
        if (!_violations.isEmpty()) {
            fail(_violations.join(QStringLiteral("; ")));
            return;
        }
        checkState(QStringLiteral("at the end"));
        checkStore();
        // the store is the server's tree
        const auto tree = serverTree();
        std::map<QString, std::tuple<QString, bool, qint64>> stored;
        for (const auto &row : _space.store.workingSet({}, -1)) {
            const auto path = _space.store.relativePath(row.id);
            if (!path) {
                fail(QStringLiteral("the stored %1 has no path").arg(row.name));
                return;
            }
            if (path->isEmpty()) {
                continue;
            }
            stored[*path] = {row.id, row.isDir, row.isDir ? 0 : row.size};
            const FileInfo *info = serverAt(*path);
            if (info && !row.isDir && row.etag != QString::fromUtf8(info->etag)) {
                fail(QStringLiteral("the stored %1 has another etag than the server").arg(*path));
            }
        }
        if (stored != tree) {
            QStringList out;
            for (const auto &[path, entry] : stored) {
                const auto it = tree.find(path);
                if (it == tree.end()) {
                    out.append(QStringLiteral("extra %1").arg(path));
                } else if (it->second != entry) {
                    out.append(QStringLiteral("different %1").arg(path));
                }
            }
            for (const auto &[path, entry] : tree) {
                if (!stored.count(path)) {
                    out.append(QStringLiteral("missing %1").arg(path));
                }
            }
            fail(QStringLiteral("the store is not the server's tree: ") + out.join(QStringLiteral(", ")));
        }
    }

    quint32 _seed;
    QRandomGenerator _rng;
    bool _honours;
    bool _checksums;
    Space _space;
    bool _alive = true;
    bool _chaos = false;
    bool _chaosWanted = true;
    int _faultRate = 6;
    int _mutationRate = 22;
    int _lastToken = 0;
    int _otherToken = 1000;
    int _lastId = 0;
    QString _failure;
    QStringList _violations;
    QStringList _log;
    std::map<QString, int> _stats;
    std::map<QString, State> _expected;
    /// ids the system has (the initial items, and what the backend created)
    QSet<QString> _claimed;
    QSet<QString> _fixedDirs;
    /// the other user's files it may move
    QSet<QString> _noise;
    /// the names the current request has looked at and found free
    QSet<QString> _lookedFree;
    std::vector<std::unique_ptr<Op>> _ops;
    std::vector<std::shared_ptr<Attempt>> _attempts;
    Op *_current = nullptr;
};

}

class TestSpaceBackend : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testStartWritesTheRootRow()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QCOMPARE(space.backend->spaceId(), spaceId);
        QVERIFY(space.backend->writable());

        const auto outcome = space.start();
        QCOMPARE(outcome->calls, 1);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QCOMPARE(space.propfinds(), QStringList({QStringLiteral("@0")}));

        const QString rootId = space.idOf({});
        QCOMPARE(outcome->item.id, rootId);
        QCOMPARE(outcome->item.parentId, rootContainerId());
        QCOMPARE(outcome->item.name, folderName);
        QVERIFY(outcome->item.isDir);
        // a Space root: no rename, move or delete; adding inside as its perms allow
        QCOMPARE(outcome->item.caps,
            FileProvider::Capabilities(Capability::AllowsReading | Capability::AllowsContentEnumerating | Capability::AllowsAddingSubItems));

        const auto root = space.store.item(rootId);
        QVERIFY(root);
        QCOMPARE(root->parentId, rootContainerId());
        QCOMPARE(root->name, folderName);
        QCOMPARE(root->spaceId, spaceId);
        QCOMPARE(root->etag, QString::fromUtf8(space.remote().etag));
        QVERIFY(root->childrenEtag.isNull());
        QCOMPARE(outcome->item, toItem(*root, true));
        QCOMPARE(space.store.space(spaceId)->rootItemId, rootId);
        QCOMPARE(space.store.space(spaceId)->folderName, folderName);
        // DomainController signalled around the attach, not the Space
        QCOMPARE(space.workingSetSignals(), 0);
    }

    void testStartKeepsTheSpaceRowAndReplacesAnOldRoot()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        auto row = *space.store.space(spaceId);
        row.rootItemId = QStringLiteral("old-root");
        row.lastRootEtag = QStringLiteral("scanned");
        QVERIFY(space.store.upsertSpace(row));
        StoredItem oldRoot;
        oldRoot.id = QStringLiteral("old-root");
        oldRoot.spaceId = spaceId;
        oldRoot.parentId = rootContainerId();
        oldRoot.name = folderName;
        oldRoot.isDir = true;
        QVERIFY(space.store.upsert(oldRoot) > 0);
        StoredItem child;
        child.id = QStringLiteral("old-child");
        child.spaceId = spaceId;
        child.parentId = QStringLiteral("old-root");
        child.name = QStringLiteral("x");
        QVERIFY(space.store.upsert(child) > 0);

        const auto outcome = space.start();
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QCOMPARE(space.store.space(spaceId)->rootItemId, space.idOf({}));
        QCOMPARE(space.store.space(spaceId)->lastRootEtag, QStringLiteral("scanned"));
        QVERIFY(!space.store.item(QStringLiteral("old-root")));
        QVERIFY(!space.store.item(QStringLiteral("old-child")));
    }

    void testStartFailure()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        fakeAm(space.account())->errorPaths().insert(QString(), 404);
        const auto outcome = space.start();
        QCOMPARE(outcome->calls, 1);
        QCOMPARE(outcome->error.code, ErrorCode::NoSuchItem);
        QVERIFY(!space.store.item(space.idOf({})));
        QVERIFY(space.store.space(spaceId)->rootItemId.isEmpty());
        QTest::qWait(20);
        QCOMPARE(outcome->calls, 1);
    }

    void testItemForIdentifierUsesNoNetwork()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        space.requests.clear();

        const auto outcome = space.item(space.idOf(QStringLiteral("A")));
        QCOMPARE(outcome->calls, 1);
        QVERIFY(!outcome->error);
        QCOMPARE(outcome->item.name, QStringLiteral("A"));
        QCOMPARE(outcome->item.parentId, space.idOf({}));
        QCOMPARE(outcome->item, toItem(*space.store.item(space.idOf(QStringLiteral("A"))), true));

        const auto unknown = space.item(QStringLiteral("unknown"));
        QCOMPARE(unknown->calls, 1);
        QCOMPARE(unknown->error.code, ErrorCode::NoSuchItem);
        QCOMPARE(unknown->error.missingId, QStringLiteral("unknown"));
        QVERIFY(space.requests.isEmpty());
    }

    void testEnumeratePagesFromTheStore()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        space.backend->setPageSize(3);
        space.requests.clear();
        const QString rootId = space.idOf({});

        const auto first = space.enumerate(rootId);
        QCOMPARE(first->calls, 1);
        QVERIFY2(!first->error, qPrintable(first->error.message));
        QCOMPARE(first->items.size(), 3);
        QVERIFY(!first->nextPage.isEmpty());
        QCOMPARE(space.propfinds(), QStringList({QStringLiteral("@1")}));
        // the listing stored the children: the working set is told once
        QCOMPARE(space.workingSetSignals(), 1);

        QByteArray uuid;
        qint64 startSeq = -1;
        QString lastId;
        QVERIFY(decodePageToken(first->nextPage, &uuid, &startSeq, &lastId));
        QCOMPARE(uuid, space.store.storeUuid().toUtf8());
        QCOMPARE(startSeq, space.store.currentSeq());
        QCOMPARE(lastId, first->items.last().id);

        const auto second = space.enumerate(rootId, first->nextPage);
        QCOMPARE(second->calls, 1);
        QVERIFY(!second->error);
        QCOMPARE(second->items.size(), 1);
        QVERIFY(second->nextPage.isEmpty());
        // later pages: no network
        QCOMPARE(space.requests.size(), 1);
        // nothing changed between the pages: no signal from the last one
        QCOMPARE(space.workingSetSignals(), 1);

        // in id order
        const auto all = first->items + second->items;
        for (qsizetype i = 1; i < all.size(); ++i) {
            QVERIFY(all[i - 1].id < all[i].id);
        }
        QCOMPARE(namesOf(all), QStringList({QStringLiteral("A"), QStringLiteral("B"), QStringLiteral("C"), QStringLiteral("S")}));
        for (const auto &item : all) {
            QCOMPARE(item.parentId, rootId);
            // writable, from the perms RDNVCKW
            QCOMPARE(item.caps,
                FileProvider::Capabilities(Capability::AllowsReading | Capability::AllowsContentEnumerating | Capability::AllowsAddingSubItems
                    | Capability::AllowsDeleting | Capability::AllowsRenaming | Capability::AllowsReparenting));
            QCOMPARE(item.size, 0);
        }
        QCOMPARE(space.store.item(rootId)->childrenEtag, QString::fromUtf8(space.remote().etag));
        // the root keeps its name and parent
        QCOMPARE(space.store.item(rootId)->name, folderName);
        QCOMPARE(space.store.item(rootId)->parentId, rootContainerId());
    }

    void testEnumerateASubdirectory()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);

        const auto items = space.enumerateAll(space.idOf(QStringLiteral("A")));
        QCOMPARE(namesOf(items), QStringList({QStringLiteral("a1"), QStringLiteral("a2")}));
        for (const auto &item : items) {
            QCOMPARE(item.parentId, space.idOf(QStringLiteral("A")));
            QVERIFY(!item.isDir);
            QCOMPARE(item.size, 4);
            QCOMPARE(item.caps,
                FileProvider::Capabilities(Capability::AllowsReading | Capability::AllowsEvicting | Capability::AllowsWriting | Capability::AllowsDeleting
                    | Capability::AllowsRenaming | Capability::AllowsReparenting));
            QCOMPARE(item.contentVersion, space.remote().find(QStringLiteral("A/") + item.name)->etag);
        }
        QCOMPARE(space.propfinds(), QStringList({QStringLiteral("@0"), QStringLiteral("@1"), QStringLiteral("A@1")}));
    }

    void testEnumerateTombstonesChildrenNoLongerListed()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        const QString a1 = space.idOf(QStringLiteral("A/a1"));

        space.remote().remove(QStringLiteral("A/a1"));
        space.remote().insert(QStringLiteral("A/a3"), 2_B);
        const auto items = space.enumerateAll(space.idOf(QStringLiteral("A")));
        QCOMPARE(namesOf(items), QStringList({QStringLiteral("a2"), QStringLiteral("a3")}));
        QVERIFY(!space.store.item(a1));
        QVERIFY(space.store.item(a1, true)->deleted);
        // the change feed has it: the working set is told
        QVERIFY(space.workingSetSignals() > 0);
    }

    void testEnumerateAFileAnswersTheFile()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        space.requests.clear();

        const auto outcome = space.enumerate(space.idOf(QStringLiteral("A/a1")));
        QVERIFY(!outcome->error);
        QCOMPARE(outcome->items.size(), 1);
        QCOMPARE(outcome->items.first().id, space.idOf(QStringLiteral("A/a1")));
        QVERIFY(outcome->nextPage.isEmpty());
        QVERIFY(space.requests.isEmpty());
    }

    void testEnumerate404RequestsAScan()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        const QString a = space.idOf(QStringLiteral("A"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const auto scans = space.scans.size();

        space.remote().remove(QStringLiteral("A"));
        const auto outcome = space.enumerate(a);
        QCOMPARE(outcome->error.code, ErrorCode::NoSuchItem);
        QCOMPARE(outcome->error.missingId, a);
        // nothing tombstoned by the listing itself: it may have been a rename
        QVERIFY(space.store.item(a));
        QVERIFY(space.store.item(a1));
        // the scan it requested finds A gone
        QTRY_COMPARE(space.scans.size(), scans + 1);
        QVERIFY(!space.scans.last());
        QVERIFY(!space.store.item(a));
        QVERIFY(!space.store.item(a1));

        // unknown containers
        QCOMPARE(space.enumerate(QStringLiteral("unknown"))->error.code, ErrorCode::NoSuchItem);
        QCOMPARE(space.enumerate(QStringLiteral("unknown"))->error.missingId, QStringLiteral("unknown"));
    }

    void testRenamedDirectoryHitByAnEnumerate404()
    {
        FileInfo remote;
        remote.mkdir(QStringLiteral("A"));
        remote.mkdir(QStringLiteral("A/D"));
        remote.insert(QStringLiteral("A/D/d1"), 4_B);
        Space space(remote);
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 1);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 1);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A/D"))).size(), 1);
        QVERIFY(space.scan());
        const QString d = space.idOf(QStringLiteral("A/D"));
        const QString d1 = space.idOf(QStringLiteral("A/D/d1"));
        const QByteArray anchor = space.store.currentAnchor();
        const auto scans = space.scans.size();

        // renamed on the server; the extension still enumerates it by its old path
        space.remote().rename(QStringLiteral("A/D"), QStringLiteral("A/E"));
        QCOMPARE(space.enumerate(d)->error.code, ErrorCode::NoSuchItem);
        QTRY_COMPARE(space.scans.size(), scans + 1);
        QVERIFY2(!space.scans.last(), qPrintable(space.scans.last().message));

        // one rename, nothing deleted, and the directory keeps its contents and stays listed
        QCOMPARE(space.store.item(d)->name, QStringLiteral("E"));
        QVERIFY(space.store.item(d1));
        QCOMPARE(space.store.relativePath(d1), QStringLiteral("A/E/d1"));
        QVERIFY(!space.store.item(d)->childrenEtag.isNull());
        // the NoSuchItem made the system drop D with d1: both come back through the feed (W5-A), D under its new name, once D was
        // found at its place
        QStringList expected{d, d1};
        expected.sort();
        const auto updatedIds = [&] {
            QStringList updated;
            for (const auto &row : space.store.changesSince(anchor, 100).updated) {
                updated.append(row.id);
            }
            updated.sort();
            return updated;
        };
        QTRY_COMPARE(updatedIds(), expected);
        QVERIFY(space.store.changesSince(anchor, 100).deletedIds.isEmpty());
        QVERIFY(space.propfinds().contains(QStringLiteral("A/E@0")));
        QCOMPARE(space.store.item(d)->name, QStringLiteral("E"));
        QCOMPARE(namesOf(space.enumerateAll(d)), QStringList({QStringLiteral("d1")}));
    }

    void testDeleteThenReviveRelists()
    {
        FileInfo remote;
        remote.mkdir(QStringLiteral("A"));
        remote.mkdir(QStringLiteral("A/D"));
        remote.insert(QStringLiteral("A/D/d1"), 4_B);
        Space space(remote);
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 1);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 1);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A/D"))).size(), 1);
        QVERIFY(space.scan());
        const QString d = space.idOf(QStringLiteral("A/D"));
        const QString d1 = space.idOf(QStringLiteral("A/D/d1"));

        // deleted on the server: the scan tombstones D and d1
        const FileInfo saved = *space.remote().find(QStringLiteral("A/D"));
        space.remote().remove(QStringLiteral("A/D"));
        QVERIFY(space.scan());
        QVERIFY(!space.store.item(d));
        QVERIFY(!space.store.item(d1));

        // restored with the same id: revived, unlisted
        space.remote().find(QStringLiteral("A"))->children.insert(QStringLiteral("D"), saved);
        space.remote().findInvalidatingEtags(PathComponents(QStringLiteral("A")));
        QVERIFY(space.scan());
        QVERIFY2(!space.scans.last(), qPrintable(space.scans.last().message));
        QVERIFY(space.store.item(d));
        QVERIFY(space.store.item(d)->childrenEtag.isNull());
        QVERIFY(!space.store.item(d1));

        // so the system enumerates it again, which lists it and brings d1 back
        QCOMPARE(namesOf(space.enumerateAll(d)), QStringList({QStringLiteral("d1")}));
        QVERIFY(space.store.item(d1));
        QVERIFY(!space.store.item(d)->childrenEtag.isNull());

        // and later changes inside it are found by scans again
        space.remote().insert(QStringLiteral("A/D/d2"), 1_B);
        QVERIFY(space.scan());
        QVERIFY(space.store.childByName(d, QStringLiteral("d2")));
    }

    void testEnumerateDuringAScanSurvivesAndQueuesAFollowUp()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("C"))).size(), 2);
        QVERIFY(space.scan());
        const auto scans = space.scans.size();

        space.remote().setContents(QStringLiteral("A/a1"), 10_B);
        space.remote().setContents(QStringLiteral("C/c1"), 10_B);
        // the scan's listing of C is slow
        bool delayed = false;
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (!delayed && getFilePathFromUrl(request.url()) == QStringLiteral("C")) {
                delayed = true;
                return delayedPropfind(fakeAm(space.account()), op, request, 300ms);
            }
            return nullptr;
        });
        space.backend->requestScan();
        QTRY_VERIFY(delayed);

        // meanwhile a remote add under A, and the user opens A
        space.remote().insert(QStringLiteral("A/new"), 3_B);
        QCOMPARE(
            namesOf(space.enumerateAll(space.idOf(QStringLiteral("A")))), QStringList({QStringLiteral("a1"), QStringLiteral("a2"), QStringLiteral("new")}));
        QCOMPARE(space.scans.size(), scans);
        const QString added = space.idOf(QStringLiteral("A/new"));
        QVERIFY(space.store.item(added));

        // the scan commits its older listing of A without deleting the new item, and runs once more
        QTRY_COMPARE(space.scans.size(), scans + 2);
        QVERIFY(!space.scans.at(scans));
        QVERIFY(!space.scans.last());
        QVERIFY(space.store.item(added));
        QCOMPARE(space.store.item(space.idOf(QStringLiteral("C/c1")))->size, 10);
        QCOMPARE(space.store.space(spaceId)->lastRootEtag, QString::fromUtf8(space.remote().etag));
        QTest::qWait(50);
        QCOMPARE(space.scans.size(), scans + 2);
    }

    void testEnumerateListingOlderThanTheStoreIsSkipped()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        const QString aId = space.idOf(QStringLiteral("A"));

        // the user's enumeration of A is slow
        bool delayed = false;
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (!delayed && getFilePathFromUrl(request.url()) == QStringLiteral("A")) {
                delayed = true;
                return delayedPropfind(fakeAm(space.account()), op, request, 300ms);
            }
            return nullptr;
        });
        const auto page = space.requestPage(aId);
        QTRY_VERIFY(delayed);

        // meanwhile something (a scan's commit) stores a newer view of A
        space.remote().insert(QStringLiteral("A/new"), 3_B);
        StoredItem added;
        added.id = space.idOf(QStringLiteral("A/new"));
        added.spaceId = spaceId;
        added.parentId = aId;
        added.name = QStringLiteral("new");
        added.size = 3;
        added.etag = QString::fromUtf8(space.remote().find(QStringLiteral("A/new"))->etag);
        QVERIFY(space.store.upsert(added) > 0);
        QVERIFY(space.store.setChildrenEtag(aId, QString::fromUtf8(space.remote().find(QStringLiteral("A"))->etag)));

        // the older listing is not applied (it would delete "new"); the page comes from the store
        QTRY_COMPARE(page->calls, 1);
        QVERIFY2(!page->error, qPrintable(page->error.message));
        QCOMPARE(namesOf(page->items), QStringList({QStringLiteral("a1"), QStringLiteral("a2"), QStringLiteral("new")}));
        QVERIFY(space.store.item(added.id));
        QCOMPARE(space.store.item(aId)->childrenEtag, QString::fromUtf8(space.remote().find(QStringLiteral("A"))->etag));
    }

    void testEnumeratingAnAncestorOfAChangedDirectoryRequestsAScan()
    {
        FileInfo remote;
        remote.mkdir(QStringLiteral("A"));
        remote.mkdir(QStringLiteral("A/S"));
        remote.insert(QStringLiteral("A/S/s1"), 4_B);
        Space space(remote);
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 1);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 1);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A/S"))).size(), 1);
        QVERIFY(space.scan());
        const QString aId = space.idOf(QStringLiteral("A"));
        const QString aChildrenEtag = space.store.item(aId)->childrenEtag;
        const auto scans = space.scans.size();

        // S changes; the user opens A before any scan
        space.remote().setContents(QStringLiteral("A/S/s1"), 9_B);
        QCOMPARE(space.enumerateAll(aId).size(), 1);
        // A still looks changed, and a scan is on its way: it walks A, then S
        QCOMPARE(space.store.item(aId)->childrenEtag, aChildrenEtag);
        QTRY_COMPARE(space.scans.size(), scans + 1);
        QVERIFY2(!space.scans.last(), qPrintable(space.scans.last().message));
        QCOMPARE(space.store.item(space.idOf(QStringLiteral("A/S/s1")))->size, 9);
        QCOMPARE(space.store.item(aId)->childrenEtag, QString::fromUtf8(space.remote().find(QStringLiteral("A"))->etag));
    }

    void testFetchDuringAScanIsNotOverwritten()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("C"))).size(), 2);
        QVERIFY(space.scan());
        const auto scans = space.scans.size();
        const QString a1 = space.idOf(QStringLiteral("A/a1"));

        space.remote().setContents(QStringLiteral("A/a1"), 10_B);
        space.remote().setContents(QStringLiteral("C/c1"), 10_B);
        bool delayed = false;
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (!delayed && getFilePathFromUrl(request.url()) == QStringLiteral("C")) {
                delayed = true;
                return delayedPropfind(fakeAm(space.account()), op, request, 300ms);
            }
            return nullptr;
        });
        space.backend->requestScan();
        QTRY_VERIFY(delayed);

        // after the scan listed A, a1 changes again and the user opens it
        space.remote().setContents(QStringLiteral("A/a1"), 20_B, 'f');
        space.remote().find(QStringLiteral("A/a1"))->checksums = "SHA1:fetched";
        const auto [fd, path] = space.newDestination();
        const auto fetched = space.fetch(a1, fd);
        QVERIFY2(!fetched->error, qPrintable(fetched->error.message));
        QCOMPARE(fetched->item.contentVersion, QByteArray("SHA1:fetched"));
        QCOMPARE(space.scans.size(), scans);

        // the scan's older view of a1 doesn't replace it: no contentVersion flip
        QTRY_COMPARE(space.scans.size(), scans + 2);
        const auto row = space.store.item(a1);
        QCOMPARE(row->size, 20);
        QCOMPARE(row->checksum, QByteArray("SHA1:fetched"));
        QCOMPARE(toItem(*row, true).contentVersion, fetched->item.contentVersion);
        QCOMPARE(space.store.space(spaceId)->lastRootEtag, QString::fromUtf8(space.remote().etag));
    }

    void testEnumerateFindsAnotherItemAtThePath()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        const QString a = space.idOf(QStringLiteral("A"));
        space.remote().find(QStringLiteral("A"))->fileId = "replacement";
        const auto scansBefore = space.scans.size();

        const auto outcome = space.enumerate(a);
        QCOMPARE(outcome->error.code, ErrorCode::CannotSynchronize);
        QVERIFY(space.store.item(a));
        QVERIFY(!space.store.item(QStringLiteral("replacement")));
        // a scan catches up: A moves out of the store, the replacement comes in
        QTRY_COMPARE(space.scans.size(), scansBefore + 1);
        QVERIFY(!space.store.item(a));
        QVERIFY(space.store.item(QStringLiteral("replacement")));
    }

    void testPageTokenErrors()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        const QString rootId = space.idOf({});
        space.requests.clear();

        for (const QByteArray &token : {QByteArray("garbage"), QByteArray("uuid|x|id"), encodePageToken("foreign-uuid", 0, QStringLiteral("a")),
                 encodePageToken(space.store.storeUuid().toUtf8(), 0, QString())}) {
            const auto outcome = space.enumerate(rootId, token);
            QCOMPARE(outcome->calls, 1);
            QCOMPARE(outcome->error.code, ErrorCode::PageExpired);
            QVERIFY(outcome->items.isEmpty());
        }
        QVERIFY(space.requests.isEmpty());
    }

    void testTombstoneBetweenPages()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        space.backend->setPageSize(2);
        const QString rootId = space.idOf({});

        const auto first = space.enumerate(rootId);
        QCOMPARE(first->items.size(), 2);
        QVERIFY(!first->nextPage.isEmpty());
        const int signalled = space.workingSetSignals();

        // one of the next page's rows goes away between the pages
        QStringList rest;
        for (const auto &row : space.store.children(rootId, first->items.last().id, -1)) {
            rest.append(row.id);
        }
        QCOMPARE(rest.size(), 2);
        QVERIFY(space.store.tombstone(rest.first()) > 0);

        const auto second = space.enumerate(rootId, first->nextPage);
        QVERIFY(!second->error);
        QCOMPARE(second->items.size(), 1);
        QCOMPARE(second->items.first().id, rest.last());
        QVERIFY(second->nextPage.isEmpty());
        // the last page tells the working set: the change feed reports the deletion
        QCOMPARE(space.workingSetSignals(), signalled + 1);
    }

    void testClashingNamesAreWithheld()
    {
        FileInfo remote;
        remote.mkdir(QStringLiteral("A"));
        remote.insert(QStringLiteral("A/X.txt"), 1_B);
        remote.insert(QStringLiteral("A/x.txt"), 2_B);
        remote.insert(QStringLiteral("A/caf\u00e9"), 3_B);
        remote.insert(QStringLiteral("A/cafe\u0301"), 4_B);
        remote.insert(QStringLiteral("A/other"), 5_B);
        Space space(remote);
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 1);

        // the server lists by name: "X.txt" before "x.txt", "cafe\u0301" before "caf\u00e9"
        const auto items = space.enumerateAll(space.idOf(QStringLiteral("A")));
        QCOMPARE(namesOf(items), QStringList({QStringLiteral("X.txt"), QStringLiteral("cafe\u0301"), QStringLiteral("other")}));
        QCOMPARE(space.backend->withheldNames(), QStringList({QStringLiteral("A/caf\u00e9"), QStringLiteral("A/x.txt")}));
        QVERIFY(!space.store.item(space.idOf(QStringLiteral("A/x.txt")), true));

        // the clash resolved on the server: the other one appears, nothing is withheld for it
        space.remote().remove(QStringLiteral("A/X.txt"));
        const auto after = space.enumerateAll(space.idOf(QStringLiteral("A")));
        QCOMPARE(namesOf(after), QStringList({QStringLiteral("cafe\u0301"), QStringLiteral("other"), QStringLiteral("x.txt")}));
        QCOMPARE(space.backend->withheldNames(), QStringList({QStringLiteral("A/caf\u00e9")}));

        space.remote().remove(QStringLiteral("A/caf\u00e9"));
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 3);
        QVERIFY(space.backend->withheldNames().isEmpty());
    }

    void testFetchWritesTheBytesAndKeepsTheRow()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const auto before = *space.store.item(a1);
        const qint64 seq = space.store.currentSeq();
        space.requests.clear();

        const auto [fd, path] = space.newDestination();
        QVERIFY(fd >= 0);
        const auto outcome = space.fetch(a1, fd);
        QCOMPARE(outcome->calls, 1);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(outcome->fdClosedAtCompletion);
        const FileInfo *remoteA1 = space.remote().find(QStringLiteral("A/a1"));
        QCOMPARE(Space::contents(path), QByteArray(static_cast<int>(remoteA1->contentSize), remoteA1->contentChar));
        QCOMPARE(outcome->item, toItem(before, true));
        // the etag matched the store's: one GET, no listing, no write
        QCOMPARE(space.requests.size(), 1);
        QCOMPARE(space.requests.first().verb, QByteArray("GET"));
        QCOMPARE(space.store.currentSeq(), seq);
        QTest::qWait(20);
        QCOMPARE(outcome->calls, 1);
    }

    void testFetchOfANewerVersionRefreshesTheRow()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        const QString a1 = space.idOf(QStringLiteral("A/a1"));

        // the server has a newer version, with an oc:checksum; the GET carries a different (transmission) checksum
        space.remote().setContents(QStringLiteral("A/a1"), 6_B, 'n');
        space.remote().find(QStringLiteral("A/a1"))->checksums = "SHA1:listed";
        const QByteArray newEtag = space.remote().find(QStringLiteral("A/a1"))->etag;
        const QByteArray body(6, 'n');
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (op == QNetworkAccessManager::GetOperation) {
                return new ScriptedReply(op, request, fakeAm(space.account()), 200, body,
                    {{"ETag", '"' + newEtag + '"'}, {"Content-Length", QByteArray::number(body.size())},
                        {"OC-Checksum", "SHA256:" + checksumOf(body, CheckSums::Algorithm::SHA256)}});
            }
            return nullptr;
        });
        space.requests.clear();
        const int signalled = space.workingSetSignals();

        const auto [fd, path] = space.newDestination();
        const auto outcome = space.fetch(a1, fd, QStringLiteral("t7"));
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(outcome->fdClosedAtCompletion);
        QCOMPARE(Space::contents(path), body);
        QCOMPARE(outcome->item.contentVersion, QByteArray("SHA1:listed"));
        QCOMPARE(outcome->item.size, 6);
        QCOMPARE(outcome->item, toItem(*space.store.item(a1), true));
        // the listing's checksum is stored, never the transmission checksum
        QCOMPARE(space.store.item(a1)->checksum, QByteArray("SHA1:listed"));
        QCOMPARE(space.store.item(a1)->etag, QString::fromUtf8(newEtag));
        QCOMPARE(space.propfinds(), QStringList({QStringLiteral("A/a1@0")}));
        QCOMPARE(space.workingSetSignals(), signalled + 1);
        // progress reached the host
        QVERIFY(space.host.calls().contains(QStringLiteral("reportTransferProgress(t7, 6, 6)")));
    }

    void testDownloadThenScanHasNoChangeEvents()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));

        space.remote().setContents(QStringLiteral("A/a1"), 9_B);
        const auto [fd, path] = space.newDestination();
        const auto outcome = space.fetch(a1, fd);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QCOMPARE(outcome->item.size, 9);

        const QByteArray anchor = space.store.currentAnchor();
        const int signalled = space.workingSetSignals();
        QVERIFY(space.scan());
        QVERIFY2(!space.scans.last(), qPrintable(space.scans.last().message));
        const auto batch = space.store.changesSince(anchor, 100);
        QVERIFY(!batch.expired);
        QVERIFY(batch.updated.isEmpty());
        QVERIFY(batch.deletedIds.isEmpty());
        QCOMPARE(space.workingSetSignals(), signalled);
    }

    void testFetch404()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const int signalled = space.workingSetSignals();

        space.remote().remove(QStringLiteral("A/a1"));
        const auto [fd, path] = space.newDestination();
        const auto outcome = space.fetch(a1, fd);
        QCOMPARE(outcome->calls, 1);
        QCOMPARE(outcome->error.code, ErrorCode::NoSuchItem);
        // the server's 404 names the item fetched
        QCOMPARE(outcome->error.missingId, a1);
        QVERIFY(outcome->fdClosedAtCompletion);
        QVERIFY(!space.store.item(a1));
        QVERIFY(space.store.item(a1, true)->deleted);
        QCOMPARE(space.workingSetSignals(), signalled + 1);

        // unknown ids and directories: the descriptor is closed too
        const auto [fd2, path2] = space.newDestination();
        const auto unknown = space.fetch(QStringLiteral("unknown"), fd2);
        QCOMPARE(unknown->error.code, ErrorCode::NoSuchItem);
        QCOMPARE(unknown->error.missingId, QStringLiteral("unknown"));
        QVERIFY(isClosed(fd2));
        const auto [fd3, path3] = space.newDestination();
        const auto dir = space.fetch(space.idOf(QStringLiteral("A")), fd3);
        QVERIFY(dir->error);
        QVERIFY(dir->fdClosedAtCompletion);
    }

    void testCancelTransfer()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (op == QNetworkAccessManager::GetOperation) {
                return new FakeHangingReply(op, request, fakeAm(space.account()));
            }
            return nullptr;
        });

        const auto [fd, path] = space.newDestination();
        const auto outcome = space.requestFetch(space.idOf(QStringLiteral("A/a1")), fd, QStringLiteral("t1"));
        QTRY_COMPARE(space.requests.size(), 1);
        space.backend->cancelTransfer(QStringLiteral("other"));
        QCOMPARE(outcome->calls, 0);
        space.backend->cancelTransfer(QStringLiteral("t1"));
        QCOMPARE(outcome->calls, 1);
        QCOMPARE(outcome->error.code, ErrorCode::Cancelled);
        QVERIFY(outcome->fdClosedAtCompletion);
        QTest::qWait(20);
        QCOMPARE(outcome->calls, 1);
    }

    void testCancelTransferDuringTheFollowUpListing()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        space.remote().setContents(QStringLiteral("A/a1"), 9_B);
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "PROPFIND") {
                return new FakeHangingReply(op, request, fakeAm(space.account()));
            }
            return nullptr;
        });

        const auto [fd, path] = space.newDestination();
        const auto outcome = space.requestFetch(space.idOf(QStringLiteral("A/a1")), fd, QStringLiteral("t1"));
        QTRY_COMPARE(space.propfinds().size(), 1);
        QCOMPARE(outcome->calls, 0);
        space.backend->cancelTransfer(QStringLiteral("t1"));
        QCOMPARE(outcome->calls, 1);
        QCOMPARE(outcome->error.code, ErrorCode::Cancelled);
        QVERIFY(outcome->fdClosedAtCompletion);
    }

    // Writes (plan §4.5, §4.7). The fake server honours If-Match (Space's constructor).

    void testWritesWaitForTheStartAndPerformActionIsUnsupported()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.backend->writable());

        // not started: the system retries later
        const int fd = space.newSource("hello");
        const auto create = space.requestCreate(Space::newItem(QStringLiteral("unknown"), QStringLiteral("x")), fd);
        QCOMPARE(create->calls, 1);
        QCOMPARE(create->error.code, ErrorCode::ServerUnreachable);
        QVERIFY(create->fdClosedAtCompletion);
        const int fd2 = space.newSource("hello");
        const auto modify = space.requestModify(Space::newItem(QStringLiteral("unknown"), QStringLiteral("x")), {}, ItemField::Contents, fd2);
        QCOMPARE(modify->calls, 1);
        QCOMPARE(modify->error.code, ErrorCode::ServerUnreachable);
        QVERIFY(modify->fdClosedAtCompletion);
        const auto remove = space.requestRemove(QStringLiteral("unknown"), {});
        QCOMPARE(remove->calls, 1);
        QCOMPARE(remove->error.code, ErrorCode::ServerUnreachable);
        QVERIFY(space.requests.isEmpty());

        QVERIFY(!space.start()->error);
        int calls = 0;
        space.backend->performAction(QStringLiteral("pin"), {space.idOf({})}, [&](const Error &error) {
            ++calls;
            QCOMPARE(error.code, ErrorCode::Unsupported);
        });
        QCOMPARE(calls, 1);
    }

    void testCreateFolder()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        space.requests.clear();
        const int signalled = space.workingSetSignals();

        const auto outcome = space.create(Space::newItem(a, QStringLiteral("new"), /*isDir=*/true), -1);
        QCOMPARE(outcome->calls, 1);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QCOMPARE(space.writes(), QStringList({QStringLiteral("MKCOL A/new")}));
        // the server's row: a depth-0 listing after the MKCOL (ruling 13)
        QCOMPARE(space.propfinds(), QStringList({QStringLiteral("A/new@0")}));
        QVERIFY(space.remote().find(QStringLiteral("A/new")));
        QCOMPARE(outcome->item.id, space.idOf(QStringLiteral("A/new")));
        QCOMPARE(outcome->item.parentId, a);
        QCOMPARE(outcome->item.name, QStringLiteral("new"));
        QVERIFY(outcome->item.isDir);
        QVERIFY(outcome->item.caps.testFlag(Capability::AllowsAddingSubItems));
        QCOMPARE(outcome->remainingFields, quint64(0));
        QVERIFY(!outcome->shouldFetchContent);
        QCOMPARE(outcome->item, space.stored(outcome->item.id));
        // the system knows from the reply
        QCOMPARE(space.workingSetSignals(), signalled);
        QVERIFY(space.duplicateNames().isEmpty());

        // our own write: the next scan finds nothing to tell
        const QByteArray anchor = space.store.currentAnchor();
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        const auto batch = space.store.changesSince(anchor, 100);
        QVERIFY(batch.updated.isEmpty());
        QVERIFY(batch.deletedIds.isEmpty());
    }

    void testCreateFolderThatExists_data()
    {
        QTest::addColumn<bool>("serverHasFolder");
        QTest::addRow("folder: adopted") << true;
        QTest::addRow("file: a folder under a conflict name") << false;
    }

    void testCreateFolderThatExists()
    {
        QFETCH(bool, serverHasFolder);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        // created on the server since A was listed
        if (serverHasFolder) {
            space.remote().mkdir(QStringLiteral("A/dup"));
        } else {
            space.remote().insert(QStringLiteral("A/dup"), 3_B);
        }
        // a MKCOL of a taken name gets 405
        refuseTakenNames(space);

        const int signalled = space.workingSetSignals();
        const auto outcome = space.create(Space::newItem(a, QStringLiteral("dup"), /*isDir=*/true, 1700000004), -1);
        QCOMPARE(outcome->calls, 1);
        const QString serverId = space.idOf(QStringLiteral("A/dup"));
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        if (serverHasFolder) {
            // two folders merge
            QCOMPARE(outcome->item.id, serverId);
            QVERIFY(outcome->item.isDir);
            QCOMPARE(space.writes(), QStringList({QStringLiteral("MKCOL A/dup")}));
        } else {
            // never FilenameCollision (ruling 6a): the local folder is created under a conflict name and replied
            const QString copyName = ConflictPolicy::conflictFileName(QStringLiteral("dup"), 1700000004);
            QCOMPARE(space.writes(), QStringList({QStringLiteral("MKCOL A/dup"), QStringLiteral("MKCOL A/") + copyName}));
            QCOMPARE(outcome->item.name, copyName);
            QCOMPARE(outcome->item.parentId, a);
            QVERIFY(outcome->item.isDir);
            QCOMPARE(outcome->item.id, space.idOf(QStringLiteral("A/") + copyName));
            QCOMPARE(outcome->item, space.stored(outcome->item.id));
            // the server's file stays as it was, and the system learns it after the reply
            const FileInfo *file = space.remote().find(QStringLiteral("A/dup"));
            QVERIFY(file && !file->isDir);
            QCOMPARE(file->contentSize, quint64(3));
            QTRY_COMPARE(space.workingSetSignals(), signalled + 1);
        }
        // known from now on
        QTRY_VERIFY(space.store.item(serverId));
        QCOMPARE(space.store.item(serverId)->name, QStringLiteral("dup"));
        QVERIFY(space.duplicateNames().isEmpty());
    }

    void testCreateFile()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        space.requests.clear();
        const int signalled = space.workingSetSignals();

        const QByteArray content(10, 'N');
        const int fd = space.newSource(content);
        const auto outcome = space.create(Space::newItem(a, QStringLiteral("new.txt"), false, 1700000000), fd);
        QCOMPARE(outcome->calls, 1);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(outcome->fdClosedAtCompletion);
        // a look first (a PUT would overwrite), the upload, the server's row
        QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/new.txt")}));
        QCOMPARE(space.propfinds(), QStringList({QStringLiteral("A/new.txt@0"), QStringLiteral("A/new.txt@0")}));
        const Request *put = space.lastRequest("PUT");
        QVERIFY(put);
        // no If-Match on a new file; X-OC-Mtime from the template; OC-Checksum in the account's type
        QVERIFY(put->ifMatch.isEmpty());
        QCOMPARE(put->mtime, QByteArrayLiteral("1700000000"));
        const auto checksum = ChecksumHeader::parseChecksumHeader(put->checksum);
        QVERIFY(checksum.isValid());
        QVERIFY(checksum.type() == space.account()->capabilities().uploadChecksumType());

        const FileInfo *onServer = space.remote().find(QStringLiteral("A/new.txt"));
        QVERIFY(onServer);
        QCOMPARE(onServer->contentSize, quint64(10));
        QCOMPARE(onServer->contentChar, 'N');
        QCOMPARE(outcome->item.id, QString::fromUtf8(onServer->fileId));
        QCOMPARE(outcome->item.parentId, a);
        QCOMPARE(outcome->item.name, QStringLiteral("new.txt"));
        QCOMPARE(outcome->item.size, 10);
        QCOMPARE(outcome->item.mtime, 1700000000);
        QCOMPARE(outcome->item.contentVersion, onServer->etag);
        QVERIFY(outcome->item.caps.testFlag(Capability::AllowsWriting));
        QVERIFY(!outcome->shouldFetchContent);
        QCOMPARE(outcome->remainingFields, quint64(0));
        QCOMPARE(outcome->item, space.stored(outcome->item.id));
        QCOMPARE(space.workingSetSignals(), signalled);
        QVERIFY(space.duplicateNames().isEmpty());
    }

    void testCreateFileCollision_data()
    {
        QTest::addColumn<QByteArray>("local");
        QTest::addColumn<quint64>("options");
        QTest::addColumn<bool>("serverChecksum");
        // 0: adopted, 1: created under a conflict name (ruling 6a), 2: conflict copy
        QTest::addColumn<int>("outcome");
        const quint64 mayExist = CreateOption::MayAlreadyExist;
        QTest::addRow("other content") << QByteArray(4, 'X') << quint64(0) << true << 1;
        QTest::addRow("same content") << QByteArray(4, 'W') << quint64(0) << true << 0;
        QTest::addRow("same size, server without checksum") << QByteArray(4, 'W') << quint64(0) << false << 1;
        QTest::addRow("other size") << QByteArray(5, 'W') << quint64(0) << true << 1;
        // a re-import with contents: local bytes are never taken for the server's unless they are the same
        QTest::addRow("may already exist, other content") << QByteArray(4, 'X') << mayExist << true << 2;
        QTest::addRow("may already exist, other size") << QByteArray(6, 'X') << mayExist << true << 2;
        QTest::addRow("may already exist, server without checksum") << QByteArray(4, 'W') << mayExist << false << 2;
        QTest::addRow("may already exist, same content") << QByteArray(4, 'W') << mayExist << true << 0;
    }

    void testCreateFileCollision()
    {
        QFETCH(QByteArray, local);
        QFETCH(quint64, options);
        QFETCH(bool, serverChecksum);
        QFETCH(int, outcome);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        // A is not listed: its a1 is unknown to the store
        const QString a = space.idOf(QStringLiteral("A"));
        if (serverChecksum) {
            space.remote().find(QStringLiteral("A/a1"))->checksums = QByteArrayLiteral("SHA1:") + checksumOf(QByteArray(4, 'W'), CheckSums::Algorithm::SHA1);
        }
        space.requests.clear();

        const int signalled = space.workingSetSignals();
        const int fd = space.newSource(local);
        const auto result = space.create(Space::newItem(a, QStringLiteral("a1"), false, 1700000003), fd, options);
        QCOMPARE(result->calls, 1);
        QVERIFY(result->fdClosedAtCompletion);
        const QString serverId = space.idOf(QStringLiteral("A/a1"));
        const QString copyName = ConflictPolicy::conflictFileName(QStringLiteral("a1"), 1700000003);
        if (outcome == 0) {
            QVERIFY2(!result->error, qPrintable(result->error.message));
            QCOMPARE(result->item.id, serverId);
            QVERIFY(!result->shouldFetchContent);
            QVERIFY(space.writes().isEmpty());
        } else if (outcome == 1) {
            // never FilenameCollision: the local bytes are created under a conflict name, which the reply carries (the system
            // renames the local file); the server's file is announced after the reply
            QVERIFY2(!result->error, qPrintable(result->error.message));
            QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/") + copyName}));
            QCOMPARE(space.lastRequest("PUT")->ifNoneMatch, QByteArrayLiteral("*"));
            QVERIFY(space.lastRequest("PUT")->ifMatch.isEmpty());
            const FileInfo *copy = space.remote().find(QStringLiteral("A/") + copyName);
            QVERIFY(copy);
            QCOMPARE(copy->contentSize, quint64(local.size()));
            QCOMPARE(copy->contentChar, local.at(0));
            QCOMPARE(result->item.id, QString::fromUtf8(copy->fileId));
            QCOMPARE(result->item.name, copyName);
            QCOMPARE(result->item.parentId, a);
            QVERIFY(!result->shouldFetchContent);
            QCOMPARE(result->item, space.stored(result->item.id));
            QTRY_VERIFY(space.store.item(serverId));
            QCOMPARE(space.store.item(serverId)->name, QStringLiteral("a1"));
            QTRY_COMPARE(space.workingSetSignals(), signalled + 1);
        } else {
            // the local bytes went up as a copy; the server's file is the reply, and the system fetches it
            QVERIFY2(!result->error, qPrintable(result->error.message));
            QCOMPARE(result->item.id, serverId);
            QVERIFY(result->shouldFetchContent);
            QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/") + copyName}));
            QVERIFY(space.lastRequest("PUT")->ifMatch.isEmpty());
            const FileInfo *copy = space.remote().find(QStringLiteral("A/") + copyName);
            QVERIFY(copy);
            QCOMPARE(copy->contentSize, quint64(local.size()));
            QCOMPARE(copy->contentChar, local.at(0));
            QVERIFY(space.child(a, copyName));
            QCOMPARE(space.workingSetSignals(), signalled + 1);
        }
        // the server's file was not overwritten, nor renamed
        QCOMPARE(space.remote().find(QStringLiteral("A/a1"))->contentChar, 'W');
        QCOMPARE(space.idOf(QStringLiteral("A/a1")), serverId);
        QVERIFY(space.store.item(serverId));
        QVERIFY(space.duplicateNames().isEmpty());
    }

    void testCreateWithoutContents()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        space.requests.clear();

        // re-imported without contents, unknown to the server: not matched (no error, no item)
        const auto unmatched = space.create(Space::newItem(a, QStringLiteral("gone.txt")), -1, CreateOption::MayAlreadyExist);
        QCOMPARE(unmatched->calls, 1);
        QVERIFY2(!unmatched->error, qPrintable(unmatched->error.message));
        QVERIFY(unmatched->item.id.isEmpty());
        QCOMPARE(space.propfinds(), QStringList({QStringLiteral("A/gone.txt@0")}));
        QVERIFY(space.writes().isEmpty());
        QVERIFY(!space.child(a, QStringLiteral("gone.txt")));

        // re-imported, and the server has it: adopted
        const auto matched = space.create(Space::newItem(a, QStringLiteral("a2")), -1, CreateOption::MayAlreadyExist);
        QVERIFY2(!matched->error, qPrintable(matched->error.message));
        QCOMPARE(matched->item.id, space.idOf(QStringLiteral("A/a2")));

        // a new file without contents is not something the system sends
        const auto empty = space.create(Space::newItem(a, QStringLiteral("empty.txt")), -1);
        QCOMPARE(empty->error.code, ErrorCode::CannotSynchronize);
        QVERIFY(space.writes().isEmpty());
        QVERIFY(space.duplicateNames().isEmpty());
    }

    void testCreateExcludedNames_data()
    {
        QTest::addColumn<QString>("name");
        QTest::addColumn<bool>("isDir");
        QTest::addRow("DS_Store") << QStringLiteral(".DS_Store") << false;
        QTest::addRow("Office lock") << QStringLiteral("~$report.docx") << false;
        QTest::addRow("LibreOffice lock") << QStringLiteral(".~lock.report.odt#") << false;
        QTest::addRow("exclude list") << QStringLiteral("file.part") << false;
        QTest::addRow("slash") << QStringLiteral("a/b") << false;
        QTest::addRow("dot dot") << QStringLiteral("..") << true;
        QTest::addRow("empty") << QString() << true;
    }

    void testCreateExcludedNames()
    {
        QFETCH(QString, name);
        QFETCH(bool, isDir);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        space.requests.clear();

        const int fd = isDir ? -1 : space.newSource("data");
        const auto outcome = space.create(Space::newItem(space.idOf(QStringLiteral("A")), name, isDir), fd);
        QCOMPARE(outcome->calls, 1);
        QCOMPARE(outcome->error.code, ErrorCode::ExcludedFromSync);
        QVERIFY(outcome->fdClosedAtCompletion);
        // stays local: no server call
        QVERIFY(space.requests.isEmpty());

        // a hidden file in general syncs
        const auto hidden = space.create(Space::newItem(space.idOf(QStringLiteral("A")), QStringLiteral(".gitignore")), space.newSource("x"));
        QVERIFY2(!hidden->error, qPrintable(hidden->error.message));
    }

    void testCreateErrors_data()
    {
        QTest::addColumn<int>("status");
        QTest::addColumn<ErrorCode>("code");
        QTest::addRow("quota") << 507 << ErrorCode::InsufficientQuota;
        QTest::addRow("forbidden") << 403 << ErrorCode::NotPermitted;
        QTest::addRow("unavailable") << 503 << ErrorCode::ServerUnreachable;
        // the parent is still live here: retried after the scan, never deleted by the system
        QTest::addRow("parent gone") << 409 << ErrorCode::CannotSynchronize;
    }

    void testCreateErrors()
    {
        QFETCH(int, status);
        QFETCH(ErrorCode, code);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            const auto verb = request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray();
            if (op == QNetworkAccessManager::PutOperation || verb == "PUT" || verb == "MKCOL") {
                return new FakeErrorReply(op, request, fakeAm(space.account()), status);
            }
            return nullptr;
        });
        const int scansBefore = space.scans.size();

        const int fd = space.newSource("data");
        const auto file = space.create(Space::newItem(a, QStringLiteral("new.txt")), fd);
        QCOMPARE(file->calls, 1);
        QCOMPARE(file->error.code, code);
        QVERIFY(file->fdClosedAtCompletion);
        const auto folder = space.create(Space::newItem(a, QStringLiteral("dir"), true), -1);
        QCOMPARE(folder->error.code, code);
        if (status == 409) {
            // where the parent went, a scan finds out
            QTRY_VERIFY(space.scans.size() > scansBefore);
        }
        QVERIFY(!space.child(a, QStringLiteral("new.txt")));
        QVERIFY(!space.child(a, QStringLiteral("dir")));

        // an unknown parent: the parent is missing
        const auto orphan = space.create(Space::newItem(QStringLiteral("unknown"), QStringLiteral("x")), space.newSource("x"));
        QCOMPARE(orphan->error.code, ErrorCode::NoSuchItem);
        QCOMPARE(orphan->error.missingId, QStringLiteral("unknown"));
        QVERIFY(orphan->fdClosedAtCompletion);
    }

    void testEdit()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const QString oldEtag = space.store.item(a1)->etag;
        space.requests.clear();
        const int signalled = space.workingSetSignals();

        Item item = space.stored(a1);
        item.mtime = 1700000001;
        const int fd = space.newSource(QByteArray(6, 'E'));
        const auto outcome = space.modify(item, space.versionOfStored(a1), ItemField::Contents | ItemField::ContentModificationDate, fd);
        QCOMPARE(outcome->calls, 1);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(outcome->fdClosedAtCompletion);
        QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/a1")}));
        const Request *put = space.lastRequest("PUT");
        // an edit: If-Match with the stored etag, quoted
        QCOMPARE(put->ifMatch, QByteArray('"' + oldEtag.toUtf8() + '"'));
        QCOMPARE(put->mtime, QByteArrayLiteral("1700000001"));
        QVERIFY(ChecksumHeader::parseChecksumHeader(put->checksum).isValid());

        const FileInfo *onServer = space.remote().find(QStringLiteral("A/a1"));
        QCOMPARE(onServer->contentSize, quint64(6));
        QCOMPARE(onServer->contentChar, 'E');
        QCOMPARE(outcome->item.id, a1);
        QCOMPARE(outcome->item.size, 6);
        QCOMPARE(outcome->item.contentVersion, onServer->etag);
        QVERIFY(!outcome->shouldFetchContent);
        QCOMPARE(outcome->item, space.stored(a1));
        QCOMPARE(space.workingSetSignals(), signalled);

        // the edit is ours: a scan finds nothing to tell
        const QByteArray anchor = space.store.currentAnchor();
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        const auto batch = space.store.changesSince(anchor, 100);
        QVERIFY(batch.updated.isEmpty());
        QVERIFY(batch.deletedIds.isEmpty());
        QCOMPARE(space.workingSetSignals(), signalled);
    }

    void testEditOfARemotelyChangedFileMakesAConflictCopy_data()
    {
        QTest::addColumn<bool>("scannedFirst");
        // the store doesn't know the remote edit: the PUT's If-Match fails (412)
        QTest::addRow("412") << false;
        // the store knows it: the base version tells, without a PUT of the original
        QTest::addRow("base version") << true;
    }

    void testEditOfARemotelyChangedFileMakesAConflictCopy()
    {
        QFETCH(bool, scannedFirst);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const Item base = space.stored(a1);
        const ItemVersion baseVersion = space.versionOfStored(a1);
        space.remote().setContents(QStringLiteral("A/a1"), 7_B, 'R');
        if (scannedFirst) {
            QVERIFY(space.scan());
            QCOMPARE(space.store.item(a1)->size, 7);
        }
        space.requests.clear();
        const int signalled = space.workingSetSignals();

        Item item = base;
        item.mtime = 1700000002;
        const int fd = space.newSource(QByteArray(6, 'E'));
        const auto outcome = space.modify(item, baseVersion, ItemField::Contents, fd);
        QCOMPARE(outcome->calls, 1);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(outcome->fdClosedAtCompletion);

        // the local content went up as a conflict copy, next to it
        const QString copyName = ConflictPolicy::conflictFileName(QStringLiteral("a1"), 1700000002);
        const QStringList expectedWrites =
            scannedFirst ? QStringList({QStringLiteral("PUT A/") + copyName}) : QStringList({QStringLiteral("PUT A/a1"), QStringLiteral("PUT A/") + copyName});
        QCOMPARE(space.writes(), expectedWrites);
        QVERIFY(space.lastRequest("PUT")->ifMatch.isEmpty());
        const FileInfo *copy = space.remote().find(QStringLiteral("A/") + copyName);
        QVERIFY(copy);
        QCOMPARE(copy->contentSize, quint64(6));
        QCOMPARE(copy->contentChar, 'E');
        // the server's version stays and is the reply: the system fetches it
        const FileInfo *original = space.remote().find(QStringLiteral("A/a1"));
        QCOMPARE(original->contentSize, quint64(7));
        QCOMPARE(original->contentChar, 'R');
        QCOMPARE(outcome->item.id, a1);
        QCOMPARE(outcome->item.size, 7);
        QCOMPARE(outcome->item.contentVersion, original->etag);
        QVERIFY(outcome->shouldFetchContent);
        // the copy reaches the system through the working set
        const auto copyRow = space.child(a, copyName);
        QVERIFY(copyRow);
        QCOMPARE(copyRow->id, QString::fromUtf8(copy->fileId));
        QCOMPARE(space.workingSetSignals(), signalled + 1);
        QVERIFY(space.duplicateNames().isEmpty());
    }

    void testEditConflictWithFailOnConflict()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const ItemVersion baseVersion = space.versionOfStored(a1);
        space.remote().setContents(QStringLiteral("A/a1"), 7_B, 'R');
        space.requests.clear();

        const int fd = space.newSource(QByteArray(6, 'E'));
        const auto outcome = space.modify(space.stored(a1), baseVersion, ItemField::Contents, fd, ModifyOption::FailOnConflict);
        QCOMPARE(outcome->calls, 1);
        QCOMPARE(outcome->error.code, ErrorCode::VersionConflict);
        QVERIFY(outcome->fdClosedAtCompletion);
        // no copy: the system resolves it
        QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/a1")}));
        QCOMPARE(space.remote().find(QStringLiteral("A"))->children.size(), 2);
        QCOMPARE(space.remote().find(QStringLiteral("A/a1"))->contentChar, 'R');
    }

    void testEditConflictWithTheSameContentIsNoConflict()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const ItemVersion baseVersion = space.versionOfStored(a1);
        // the server got this very content meanwhile (e.g. the reply of an earlier attempt was lost)
        space.remote().setContents(QStringLiteral("A/a1"), 6_B, 'E');
        space.remote().find(QStringLiteral("A/a1"))->checksums = QByteArrayLiteral("SHA1:") + checksumOf(QByteArray(6, 'E'), CheckSums::Algorithm::SHA1);
        space.requests.clear();

        const int fd = space.newSource(QByteArray(6, 'E'));
        const auto outcome = space.modify(space.stored(a1), baseVersion, ItemField::Contents, fd, ModifyOption::FailOnConflict);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(!outcome->shouldFetchContent);
        QCOMPARE(outcome->item.id, a1);
        QCOMPARE(outcome->item.size, 6);
        QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/a1")}));
        QCOMPARE(space.remote().find(QStringLiteral("A"))->children.size(), 2);
    }

    void testEditOfARemotelyDeletedFile()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        space.remote().remove(QStringLiteral("A/a1"));
        space.requests.clear();
        const int signalled = space.workingSetSignals();

        const int fd = space.newSource(QByteArray(6, 'E'));
        const auto outcome = space.modify(space.stored(a1), space.versionOfStored(a1), ItemField::Contents, fd);
        QCOMPARE(outcome->calls, 1);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(outcome->fdClosedAtCompletion);
        // If-Match fails on a missing file; the parent is there: the edit comes back as a new file
        QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/a1"), QStringLiteral("PUT A/a1")}));
        QVERIFY(space.lastRequest("PUT")->ifMatch.isEmpty());
        const FileInfo *recreated = space.remote().find(QStringLiteral("A/a1"));
        QVERIFY(recreated);
        QCOMPARE(recreated->contentChar, 'E');
        // with its new id, into which the system merges the item
        QCOMPARE(outcome->item.id, QString::fromUtf8(recreated->fileId));
        QVERIFY(outcome->item.id != a1);
        QCOMPARE(outcome->item.parentId, a);
        QCOMPARE(outcome->item.name, QStringLiteral("a1"));
        QVERIFY(!space.store.item(a1));
        QCOMPARE(space.workingSetSignals(), signalled + 1);
        QVERIFY(space.duplicateNames().isEmpty());
    }

    void testEditInARemotelyDeletedFolder()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        space.remote().remove(QStringLiteral("A"));
        space.requests.clear();
        const int scansBefore = space.scans.size();

        const int fd = space.newSource(QByteArray(6, 'E'));
        const auto outcome = space.modify(space.stored(a1), space.versionOfStored(a1), ItemField::Contents, fd);
        QCOMPARE(outcome->calls, 1);
        // the parent is live in the store: not NoSuchItem (the system would delete it) but a retry after the scan
        QCOMPARE(outcome->error.code, ErrorCode::CannotSynchronize);
        QVERIFY(outcome->fdClosedAtCompletion);
        QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/a1")}));
        QVERIFY(!space.remote().find(QStringLiteral("A")));
        QTRY_VERIFY(space.scans.size() > scansBefore);
        QTRY_VERIFY(!space.store.item(a));
        QVERIFY(!space.store.item(a1));
    }

    /** A file moved on the server into a folder nobody listed looks deleted to the scan (tombstoned); its local edit is saved all
     * the same: as a new file at its old place, never over anything, and the moved original is left as it is.
     */
    void testEditOfAFileMovedIntoAnUnlistedFolder_data()
    {
        QTest::addColumn<bool>("renamedLocally");
        QTest::addRow("in place") << false;
        QTest::addRow("renamed locally as well") << true;
    }

    void testEditOfAFileMovedIntoAnUnlistedFolder()
    {
        QFETCH(bool, renamedLocally);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        Item edited = space.stored(a1);
        const ItemVersion base = space.versionOfStored(a1);
        const char original = space.remote().find(QStringLiteral("A/a1"))->contentChar;
        space.remote().rename(QStringLiteral("A/a1"), QStringLiteral("B/a1"));
        QVERIFY(space.scan());
        QVERIFY(!space.store.item(a1));
        QVERIFY(space.store.item(a1, /*includeDeleted=*/true));
        space.requests.clear();

        quint64 fields = ItemField::Contents | ItemField::ContentModificationDate;
        const QString name = renamedLocally ? QStringLiteral("a1 edited") : QStringLiteral("a1");
        if (renamedLocally) {
            edited.name = name;
            fields |= ItemField::Filename;
        }
        const int fd = space.newSource(QByteArray(6, 'E'));
        const auto outcome = space.modify(edited, base, fields, fd);
        QCOMPARE(outcome->calls, 1);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(outcome->fdClosedAtCompletion);
        QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/") + name}));
        QVERIFY(space.lastRequest("PUT")->ifMatch.isEmpty());
        QCOMPARE(space.lastRequest("PUT")->ifNoneMatch, QByteArrayLiteral("*"));
        const FileInfo *saved = space.remote().find(QStringLiteral("A/") + name);
        QVERIFY(saved);
        QCOMPARE(saved->contentChar, 'E');
        QCOMPARE(saved->contentSize, quint64(6));
        // the moved original is untouched
        const FileInfo *moved = space.remote().find(QStringLiteral("B/a1"));
        QVERIFY(moved);
        QCOMPARE(QString::fromUtf8(moved->fileId), a1);
        QCOMPARE(moved->contentChar, original);
        // the reply: the new file, into which the system merges the item
        QCOMPARE(outcome->item.id, QString::fromUtf8(saved->fileId));
        QVERIFY(outcome->item.id != a1);
        QCOMPARE(outcome->item.parentId, a);
        QCOMPARE(outcome->item.name, name);
        QVERIFY(space.store.item(outcome->item.id));
        QVERIFY(!space.store.item(a1));
        QVERIFY(space.duplicateNames().isEmpty());
    }

    /** The edit of a tombstoned file is sent again after its first attempt uploaded it and then lost its reply (cancelled during
     * the listing after the PUT). The retry finds that upload at the name: the same content is adopted (by checksum, or without a
     * server checksum by size and mtime), no conflict copy; other content still gets a copy.
     */
    void testRetriedEditOfATombstonedFileAdoptsItsUpload_data()
    {
        QTest::addColumn<QString>("server");
        QTest::addRow("server checksum") << QStringLiteral("checksum");
        QTest::addRow("no server checksum") << QStringLiteral("none");
        QTest::addRow("other content") << QStringLiteral("other");
    }

    void testRetriedEditOfATombstonedFileAdoptsItsUpload()
    {
        QFETCH(QString, server);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const Item edited = space.stored(a1);
        const ItemVersion base = space.versionOfStored(a1);
        space.remote().rename(QStringLiteral("A/a1"), QStringLiteral("B/a1"));
        QVERIFY(space.scan());
        QVERIFY(!space.store.item(a1));
        const quint64 fields = ItemField::Contents | ItemField::ContentModificationDate;
        const QByteArray content(6, 'E');

        // the first attempt: the PUT goes through, the listing after it is slow and the transfer is cancelled meanwhile
        bool putSeen = false;
        bool held = false;
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            const QString path = getFilePathFromUrl(request.url());
            if (op == QNetworkAccessManager::PutOperation || request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "PUT") {
                putSeen = true;
            } else if (putSeen && !held && path == QStringLiteral("A/a1")) {
                held = true;
                return delayedPropfind(fakeAm(space.account()), op, request, 500ms);
            }
            return nullptr;
        });
        const auto first = space.requestModify(edited, base, fields, space.newSource(content), 0, QStringLiteral("w1"));
        QTRY_VERIFY(held);
        space.backend->cancelTransfer(QStringLiteral("w1"));
        QTRY_COMPARE(first->calls, 1);
        QCOMPARE(first->error.code, ErrorCode::Cancelled);
        QVERIFY(first->fdClosedAtCompletion);
        FileInfo *uploaded = space.remote().find(QStringLiteral("A/a1"));
        QVERIFY(uploaded);
        QCOMPARE(uploaded->contentChar, 'E');
        const QString uploadedId = QString::fromUtf8(uploaded->fileId);
        const QByteArray putChecksum = space.lastRequest("PUT")->checksum;
        QVERIFY(!putChecksum.isEmpty());
        if (server == QLatin1String("checksum")) {
            // as a real server keeps it
            uploaded->checksums = putChecksum;
        } else if (server == QLatin1String("other")) {
            // the same size, other bytes
            uploaded->contentChar = 'Z';
            uploaded->checksums = QByteArrayLiteral("SHA1:") + checksumOf(QByteArray(6, 'Z'), CheckSums::Algorithm::SHA1);
        }

        // the retry
        space.recordRequests();
        const auto retried = space.modify(edited, base, fields, space.newSource(content), 0, QStringLiteral("w2"));
        QCOMPARE(retried->calls, 1);
        QVERIFY2(!retried->error, qPrintable(retried->error.message));
        QVERIFY(retried->fdClosedAtCompletion);
        QCOMPARE(retried->item.id, uploadedId);
        QCOMPARE(retried->item.parentId, a);
        QCOMPARE(retried->item.name, QStringLiteral("a1"));
        QStringList copies;
        for (const auto &child : std::as_const(space.remote().find(QStringLiteral("A"))->children)) {
            if (child.name.contains(QStringLiteral("conflicted copy"))) {
                copies.append(child.name);
                QCOMPARE(child.contentChar, 'E');
            }
        }
        if (server == QLatin1String("other")) {
            QCOMPARE(copies.size(), 1);
            QCOMPARE(space.writes().size(), 1);
            QVERIFY(retried->shouldFetchContent);
        } else {
            QVERIFY2(copies.isEmpty(), qPrintable(copies.join(QLatin1Char(','))));
            QVERIFY(space.writes().isEmpty());
            QVERIFY(!retried->shouldFetchContent);
        }
        QVERIFY(space.store.item(uploadedId));
        QVERIFY(space.duplicateNames().isEmpty());
    }

    /** While the edit of a tombstoned file is on its way, the user opens the folder it was moved to on the server: that listing
     * finds the old id there and revives its row. The edit's new file doesn't tombstone that row.
     */
    void testEditOfDeletedKeepsARowRevivedMeanwhile()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString b = space.idOf(QStringLiteral("B"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const Item edited = space.stored(a1);
        const ItemVersion base = space.versionOfStored(a1);
        space.remote().rename(QStringLiteral("A/a1"), QStringLiteral("B/a1"));
        QVERIFY(space.scan());
        QVERIFY(!space.store.item(a1));

        // the edit's first look at the server (its folder) is slow
        bool held = false;
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (!held && getFilePathFromUrl(request.url()) == QStringLiteral("A") && request.rawHeader("Depth") == "0") {
                held = true;
                return delayedPropfind(fakeAm(space.account()), op, request, 500ms);
            }
            return nullptr;
        });
        const auto outcome = space.requestModify(edited, base, ItemField::Contents, space.newSource(QByteArray(6, 'E')));
        QTRY_VERIFY(held);
        // meanwhile B is listed: a1 lives on there
        const auto listedB = space.enumerateAll(b);
        QVERIFY(std::any_of(listedB.cbegin(), listedB.cend(), [&](const Item &item) { return item.id == a1; }));
        QCOMPARE(outcome->calls, 0);
        const auto revived = space.store.item(a1);
        QVERIFY(revived);
        QCOMPARE(revived->parentId, b);

        QTRY_COMPARE(outcome->calls, 1);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(outcome->item.id != a1);
        QCOMPARE(outcome->item.parentId, a);
        QCOMPARE(space.remote().find(QStringLiteral("A/a1"))->contentChar, 'E');
        // the old id stays where the server has it
        const auto kept = space.store.item(a1);
        QVERIFY(kept);
        QCOMPARE(kept->parentId, b);
        QCOMPARE(kept->name, QStringLiteral("a1"));
        QVERIFY(space.store.item(outcome->item.id));
        QVERIFY(space.duplicateNames().isEmpty());
    }

    /** The row kept alive by testEditOfDeletedKeepsARowRevivedMeanwhile() is announced again after the reply.
     *
     * The reply names the edit's new file; the system merges the item it had (the old id, which it learned at its new place
     * from the listing of B, before the reply) into the new one, so the old id is gone from the system. The store keeps the old
     * id live, as the server has it: its row takes a new change_seq after the reply, so the change feed brings it back.
     * (Found by testModelBasedWrites as "what the system has is not the server's tree: missing <path>"; fixed.)
     */
    void testKeptRowIsAnnouncedAgainAfterTheEditMergedItAway()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString b = space.idOf(QStringLiteral("B"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const Item edited = space.stored(a1);
        const ItemVersion base = space.versionOfStored(a1);
        space.remote().rename(QStringLiteral("A/a1"), QStringLiteral("B/a1"));
        QVERIFY(space.scan());
        QVERIFY(!space.store.item(a1));

        bool held = false;
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (!held && getFilePathFromUrl(request.url()) == QStringLiteral("A") && request.rawHeader("Depth") == "0") {
                held = true;
                return delayedPropfind(fakeAm(space.account()), op, request, 500ms);
            }
            return nullptr;
        });
        const auto outcome = space.requestModify(edited, base, ItemField::Contents, space.newSource(QByteArray(6, 'E')));
        QTRY_VERIFY(held);
        const auto listedB = space.enumerateAll(b);
        QVERIFY(std::any_of(listedB.cbegin(), listedB.cend(), [&](const Item &item) { return item.id == a1; }));
        // the system has heard of the old id at B/a1 by now
        const QByteArray anchor = space.store.currentAnchor();
        QTRY_COMPARE(outcome->calls, 1);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        const QString newId = outcome->item.id;
        QVERIFY(newId != a1);
        QVERIFY(space.store.item(a1));

        QStringList announced;
        QStringList removed;
        for (auto batch = space.store.changesSince(anchor, 100);; batch = space.store.changesSince(batch.newAnchor, 100)) {
            QVERIFY(!batch.expired);
            for (const auto &row : batch.updated) {
                announced.append(row.id);
            }
            removed += batch.deletedIds;
            if (!batch.moreComing) {
                break;
            }
        }
        // the new file is there for the system to merge into ...
        QVERIFY(space.store.item(newId));
        // ... and the old id, which it merged away and which the server still has at B/a1, is announced again, not deleted
        QVERIFY(announced.contains(a1));
        QVERIFY(!removed.contains(a1));
        const auto kept = space.store.item(a1);
        QVERIFY(kept);
        QCOMPARE(kept->parentId, b);
        QVERIFY(kept->changeSeq > space.store.item(newId)->changeSeq);
    }

    /** An edit starts on a live file; while its PUT is on its way the file is moved on the server into a folder nobody listed and
     * a scan tombstones it. The PUT's 412 finds the item tombstoned and its folder live: the edit is saved as one of a deleted file
     * (as DomainController routes it at the start), not answered NoSuchItem.
     */
    void testEditOfAnItemTombstonedInFlightIsSaved()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const Item edited = space.stored(a1);
        const ItemVersion base = space.versionOfStored(a1);
        const char original = space.remote().find(QStringLiteral("A/a1"))->contentChar;

        bool moved = false;
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (!moved && op == QNetworkAccessManager::PutOperation && getFilePathFromUrl(request.url()) == QStringLiteral("A/a1")) {
                moved = true;
                // just before the PUT reaches the server: moved away, and (as a scan would) tombstoned
                space.remote().rename(QStringLiteral("A/a1"), QStringLiteral("B/a1"));
                [&] { QVERIFY(space.store.tombstone(a1) > 0); }();
            }
            return nullptr;
        });
        const auto outcome = space.modify(edited, base, ItemField::Contents, space.newSource(QByteArray(6, 'E')));
        QVERIFY(moved);
        QCOMPARE(outcome->calls, 1);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(outcome->fdClosedAtCompletion);
        const FileInfo *saved = space.remote().find(QStringLiteral("A/a1"));
        QVERIFY(saved);
        QCOMPARE(saved->contentChar, 'E');
        QCOMPARE(outcome->item.id, QString::fromUtf8(saved->fileId));
        QVERIFY(outcome->item.id != a1);
        QCOMPARE(outcome->item.parentId, a);
        // the moved original as it was
        QCOMPARE(QString::fromUtf8(space.remote().find(QStringLiteral("B/a1"))->fileId), a1);
        QCOMPARE(space.remote().find(QStringLiteral("B/a1"))->contentChar, original);
        QVERIFY(space.duplicateNames().isEmpty());
    }

    /** A scan moved the item into another folder before its edit (the system still has it in the first), and while the edit's
     * PUT is out that folder is deleted and the scan tombstones it with the item: the edit is saved at the place the system has
     * the item at, never dropped with NoSuchItem. (Found by testModelBasedWrites, seed 87.)
     */
    void testEditOfAnItemWhoseStoredFolderIsTombstonedInFlightIsSaved()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString b = space.idOf(QStringLiteral("B"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        QCOMPARE(space.enumerateAll(b).size(), 2);
        const Item edited = space.stored(a1);
        const ItemVersion base = space.versionOfStored(a1);
        // moved on the server into B, and stored there by a scan; the system has not heard of it
        space.remote().rename(QStringLiteral("A/a1"), QStringLiteral("B/a1"));
        StoredItem movedRow = *space.store.item(a1);
        movedRow.parentId = b;
        QVERIFY(space.store.upsert(movedRow) > 0);

        bool deleted = false;
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (!deleted && op == QNetworkAccessManager::PutOperation && getFilePathFromUrl(request.url()) == QStringLiteral("B/a1")) {
                deleted = true;
                // the PUT meets a changed file (412); meanwhile B goes, and a scan tombstones it with a1
                space.remote().remove(QStringLiteral("B"));
                [&] { QVERIFY(space.store.tombstoneSubtree(b) > 0); }();
                return new FakeErrorReply(op, request, fakeAm(space.account()), 412);
            }
            return nullptr;
        });
        const auto outcome = space.modify(edited, base, ItemField::Contents, space.newSource(QByteArray(6, 'E')));
        QVERIFY(deleted);
        QCOMPARE(outcome->calls, 1);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        // saved where the system has it: A/a1, a new file
        const FileInfo *saved = space.remote().find(QStringLiteral("A/a1"));
        QVERIFY(saved);
        QCOMPARE(saved->contentChar, 'E');
        QCOMPARE(outcome->item.id, QString::fromUtf8(saved->fileId));
        QCOMPARE(outcome->item.parentId, a);
        QCOMPARE(outcome->item.name, QStringLiteral("a1"));
        QVERIFY(space.duplicateNames().isEmpty());
    }

    /** A delete whose item's folder was renamed on the server: the stored path answers 404, yet the item is there, at the new
     * path. That is not taken for "deleted already": nothing is tombstoned, CannotSynchronize and a scan; the retry deletes it at
     * its new path. (Found by testModelBasedWrites: a later DELETE of the folder took the item the store had tombstoned.)
     */
    void testDeleteAtAStalePathIsNotTakenForDone_data()
    {
        QTest::addColumn<bool>("folder");
        QTest::addRow("file") << false;
        QTest::addRow("folder, recursive") << true;
    }

    void testDeleteAtAStalePathIsNotTakenForDone()
    {
        QFETCH(bool, folder);
        FileInfo tree = FileInfo::A12_B12_C12_S12();
        tree.mkdir(QStringLiteral("A/sub"));
        tree.insert(QStringLiteral("A/sub/x"), quint64(5), 'X');
        Space space(tree);
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QVERIFY(!space.enumerateAll(space.idOf({})).isEmpty());
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 3);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A/sub"))).size(), 1);
        const QString name = folder ? QStringLiteral("sub") : QStringLiteral("a1");
        const QString id = space.idOf(QStringLiteral("A/") + name);
        const ItemVersion base = space.versionOfStored(id);
        const quint64 options = folder ? quint64(DeleteOption::Recursive) : 0;

        // another user renames the folder: its own etag stays, the store doesn't know yet
        space.remote().rename(QStringLiteral("A"), QStringLiteral("A2"));
        // a DELETE of a path the server doesn't have answers 404 (FakeAM can't)
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            const bool isDelete = op == QNetworkAccessManager::DeleteOperation || request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "DELETE";
            if (isDelete && !space.remote().find(getFilePathFromUrl(request.url()))) {
                return new FakeErrorReply(op, request, fakeAm(space.account()), 404);
            }
            return nullptr;
        });
        const int scansBefore = space.scans.size();
        auto outcome = space.remove(id, base, options);
        QCOMPARE(outcome->calls, 1);
        QCOMPARE(outcome->error.code, ErrorCode::CannotSynchronize);
        QVERIFY(space.store.item(id));
        QVERIFY(space.remote().find(QStringLiteral("A2/") + name));
        QVERIFY(!space.writes().contains(QStringLiteral("DELETE A2/") + name));
        QTRY_VERIFY(space.scans.size() > scansBefore);
        QTRY_COMPARE(space.store.relativePath(id).value_or(QString()), QStringLiteral("A2/") + name);

        // the system's retry: at the item's place now
        outcome = space.remove(id, base, options);
        QCOMPARE(outcome->calls, 1);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(!space.remote().find(QStringLiteral("A2/") + name));
        QVERIFY(!space.store.item(id));
    }

    /// The other side of the rule: the item's folder is where the store has it, the item isn't: gone already, which is what was asked.
    void testDeleteOfAnItemGoneFromItsFolderIsDone()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const ItemVersion base = space.versionOfStored(a1);
        space.remote().remove(QStringLiteral("A/a1"));
        // a DELETE of a path the server doesn't have answers 404 (FakeAM can't)
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            const bool isDelete = op == QNetworkAccessManager::DeleteOperation || request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "DELETE";
            if (isDelete && !space.remote().find(getFilePathFromUrl(request.url()))) {
                return new FakeErrorReply(op, request, fakeAm(space.account()), 404);
            }
            return nullptr;
        });
        const auto outcome = space.remove(a1, base);
        QCOMPARE(outcome->calls, 1);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(!space.store.item(a1));
    }

    /// A tombstoned file without contents to save, or whose folder is gone too: NoSuchItem, and nothing reaches the server.
    void testChangeOfATombstonedFileWithoutContents()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const QString a2 = space.idOf(QStringLiteral("A/a2"));
        const Item item1 = space.stored(a1);
        const Item item2 = space.stored(a2);
        QVERIFY(space.store.tombstone(a1) > 0);
        space.requests.clear();

        Item renamed = item1;
        renamed.name = QStringLiteral("other");
        auto outcome = space.modify(renamed, ItemVersion{item1.contentVersion, item1.metadataVersion}, ItemField::Filename, -1);
        QCOMPARE(outcome->error.code, ErrorCode::NoSuchItem);
        QCOMPARE(outcome->error.missingId, a1);
        // its folder gone as well: nowhere to save it
        QVERIFY(space.store.tombstoneSubtree(a) > 0);
        const int fd = space.newSource(QByteArray(6, 'E'));
        outcome = space.modify(item2, ItemVersion{item2.contentVersion, item2.metadataVersion}, ItemField::Contents, fd);
        QCOMPARE(outcome->error.code, ErrorCode::NoSuchItem);
        QCOMPARE(outcome->error.missingId, a2);
        QVERIFY(outcome->fdClosedAtCompletion);
        QVERIFY(space.requests.isEmpty());
    }

    void testRenameAndMove()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString b = space.idOf(QStringLiteral("B"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        space.requests.clear();
        const int signalled = space.workingSetSignals();

        // a rename: MOVE that never overwrites, then the server's row
        Item renamed = space.stored(a1);
        renamed.name = QStringLiteral("renamed");
        const auto rename = space.modify(renamed, space.versionOfStored(a1), ItemField::Filename, -1);
        QVERIFY2(!rename->error, qPrintable(rename->error.message));
        QCOMPARE(space.writes(), QStringList({QStringLiteral("MOVE A/a1")}));
        const Request *move = space.lastRequest("MOVE");
        QCOMPARE(move->destination, QStringLiteral("A/renamed"));
        QCOMPARE(move->overwrite, QByteArrayLiteral("F"));
        QVERIFY(move->ifMatch.isEmpty());
        QVERIFY(space.remote().find(QStringLiteral("A/renamed")));
        QCOMPARE(rename->item.id, a1);
        QCOMPARE(rename->item.name, QStringLiteral("renamed"));
        QCOMPARE(rename->item.parentId, a);
        QCOMPARE(rename->item, space.stored(a1));

        // a move into another folder
        Item moved = space.stored(a1);
        moved.parentId = b;
        const auto reparent = space.modify(moved, space.versionOfStored(a1), ItemField::ParentItemIdentifier, -1);
        QVERIFY2(!reparent->error, qPrintable(reparent->error.message));
        QCOMPARE(space.lastRequest("MOVE")->destination, QStringLiteral("B/renamed"));
        QVERIFY(space.remote().find(QStringLiteral("B/renamed")));
        QCOMPARE(reparent->item.parentId, b);
        QCOMPARE(*space.store.relativePath(a1), QStringLiteral("B/renamed"));
        QCOMPARE(space.workingSetSignals(), signalled);
        QVERIFY(space.duplicateNames().isEmpty());

        // a folder: its children follow
        Item folder = space.stored(a);
        folder.name = QStringLiteral("A2");
        const auto renameFolder = space.modify(folder, space.versionOfStored(a), ItemField::Filename, -1);
        QVERIFY2(!renameFolder->error, qPrintable(renameFolder->error.message));
        QCOMPARE(*space.store.relativePath(space.idOf(QStringLiteral("A2/a2"))), QStringLiteral("A2/a2"));

        // our own moves: a scan finds nothing to tell
        const QByteArray anchor = space.store.currentAnchor();
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        const auto batch = space.store.changesSince(anchor, 100);
        QVERIFY(batch.updated.isEmpty());
        QVERIFY(batch.deletedIds.isEmpty());
    }

    void testRenameAndEditInOneCall()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        space.requests.clear();

        Item item = space.stored(a1);
        item.name = QStringLiteral("a1.txt");
        const int fd = space.newSource(QByteArray(9, 'E'));
        const auto outcome = space.modify(item, space.versionOfStored(a1), ItemField::Filename | ItemField::Contents, fd);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(outcome->fdClosedAtCompletion);
        // the move first, then the content to the new place
        QCOMPARE(space.writes(), QStringList({QStringLiteral("MOVE A/a1"), QStringLiteral("PUT A/a1.txt")}));
        QVERIFY(!space.lastRequest("PUT")->ifMatch.isEmpty());
        QVERIFY(!space.remote().find(QStringLiteral("A/a1")));
        QCOMPARE(space.remote().find(QStringLiteral("A/a1.txt"))->contentChar, 'E');
        QCOMPARE(outcome->item.id, a1);
        QCOMPARE(outcome->item.name, QStringLiteral("a1.txt"));
        QCOMPARE(outcome->item.size, 9);
        QVERIFY(!outcome->shouldFetchContent);
        QVERIFY(space.duplicateNames().isEmpty());
    }

    void testMoveErrors()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString root = space.idOf({});
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const QString a2 = space.idOf(QStringLiteral("A/a2"));
        // Overwrite: F as a server does it
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "MOVE" && request.rawHeader("Overwrite") == "F"
                && space.remote().find(getFilePathFromUrl(QUrl::fromEncoded(request.rawHeader("Destination"))))) {
                return new FakeErrorReply(op, request, fakeAm(space.account()), 412);
            }
            return nullptr;
        });

        // onto an existing name: a2 stays, a1 takes a conflict name of it (ruling 6a; testRenameOntoATakenName)
        Item item = space.stored(a1);
        item.name = QStringLiteral("a2");
        item.mtime = 1700000001;
        const auto collision = space.modify(item, space.versionOfStored(a1), ItemField::Filename, -1);
        QVERIFY2(!collision->error, qPrintable(collision->error.message));
        const QString copyName = ConflictPolicy::conflictFileName(QStringLiteral("a2"), 1700000001);
        QCOMPARE(collision->item.id, a1);
        QCOMPARE(collision->item.name, copyName);
        QCOMPARE(space.idOf(QStringLiteral("A/a2")), a2);
        QCOMPARE(space.idOf(QStringLiteral("A/") + copyName), a1);

        // a Space's folder stays where it is
        Item rootItem = space.stored(root);
        rootItem.name = QStringLiteral("Other");
        const auto rootRename = space.modify(rootItem, space.versionOfStored(root), ItemField::Filename, -1);
        QCOMPARE(rootRename->error.code, ErrorCode::NotPermitted);

        // into a parent the store doesn't know
        item = space.stored(a1);
        item.parentId = QStringLiteral("unknown");
        const auto unknownParent = space.modify(item, space.versionOfStored(a1), ItemField::ParentItemIdentifier, -1);
        QCOMPARE(unknownParent->error.code, ErrorCode::NoSuchItem);
        QCOMPARE(unknownParent->error.missingId, QStringLiteral("unknown"));

        // the item is neither at its place nor where it was to go: a scan tells deleted from moved; a
        // retry, not NoSuchItem (that only once the store has tombstoned it)
        space.remote().remove(QStringLiteral("A/") + copyName);
        const int scansBefore = space.scans.size();
        space.requests.clear();
        item = space.stored(a1);
        item.name = QStringLiteral("x");
        const auto gone = space.modify(item, space.versionOfStored(a1), ItemField::Filename, -1);
        QCOMPARE(gone->error.code, ErrorCode::CannotSynchronize);
        QVERIFY(space.writes().isEmpty());
        QTRY_VERIFY(space.scans.size() > scansBefore);
        QTRY_VERIFY(!space.store.item(a1));
        QVERIFY(space.duplicateNames().isEmpty());
    }

    /** Ruling 6a, every way a write meets a name the server has: no reply is FilenameCollision (the system would rename the
     * server's item, maybe another user's). The server's item keeps its id, name and bytes; the new item takes a conflict
     * name, or the server's is adopted or (a re-import) gets a copy next to it.
     */
    void testNoWriteRepliesFilenameCollision_data()
    {
        QTest::addColumn<QString>("request");
        QTest::addColumn<bool>("localIsDir");
        QTest::addColumn<bool>("serverIsDir");
        // the local file's bytes: 'W' x4 is the server file's content; empty: found dataless (no contents)
        QTest::addColumn<QByteArray>("local");
        QTest::addColumn<quint64>("options");
        // adopt, conflict-name, conflict-copy, not-matched, cannot-sync
        QTest::addColumn<QString>("expected");
        const quint64 mayExist = CreateOption::MayAlreadyExist;
        const QByteArray other(6, 'L');
        const QByteArray same(4, 'W');
        QTest::addRow("create file on file, other content") << "create" << false << false << other << quint64(0) << "conflict-name";
        QTest::addRow("create file on file, same content") << "create" << false << false << same << quint64(0) << "adopt";
        QTest::addRow("create file on file, re-import, other content") << "create" << false << false << other << mayExist << "conflict-copy";
        QTest::addRow("create file on folder") << "create" << false << true << other << quint64(0) << "conflict-name";
        QTest::addRow("create file on folder, re-import") << "create" << false << true << other << mayExist << "conflict-name";
        QTest::addRow("create folder on file") << "create" << true << false << QByteArray() << quint64(0) << "conflict-name";
        QTest::addRow("create folder on folder") << "create" << true << true << QByteArray() << quint64(0) << "adopt";
        QTest::addRow("create dataless file on file") << "create" << false << false << QByteArray() << quint64(0) << "cannot-sync";
        QTest::addRow("create dataless file on file, re-import") << "create" << false << false << QByteArray() << mayExist << "adopt";
        QTest::addRow("create dataless file on folder, re-import") << "create" << false << true << QByteArray() << mayExist << "not-matched";
        QTest::addRow("rename file onto file") << "rename" << false << false << QByteArray() << quint64(0) << "conflict-name";
        QTest::addRow("rename file onto folder") << "rename" << false << true << QByteArray() << quint64(0) << "conflict-name";
        QTest::addRow("rename folder onto file") << "rename" << true << false << QByteArray() << quint64(0) << "conflict-name";
        QTest::addRow("rename folder onto folder") << "rename" << true << true << QByteArray() << quint64(0) << "conflict-name";
        QTest::addRow("rename and edit file onto file") << "rename" << false << false << other << quint64(0) << "conflict-name";
        QTest::addRow("move file into another folder onto file") << "move" << false << false << QByteArray() << quint64(0) << "conflict-name";
        QTest::addRow("move folder into another folder onto folder") << "move" << true << true << QByteArray() << quint64(0) << "conflict-name";
    }

    void testNoWriteRepliesFilenameCollision()
    {
        QFETCH(QString, request);
        QFETCH(bool, localIsDir);
        QFETCH(bool, serverIsDir);
        QFETCH(QByteArray, local);
        QFETCH(quint64, options);
        QFETCH(QString, expected);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString b = space.idOf(QStringLiteral("B"));
        // the items to rename or move, known to the store
        space.remote().mkdir(QStringLiteral("A/sub"));
        space.remote().mkdir(QStringLiteral("B/bsub"));
        QCOMPARE(space.enumerateAll(a).size(), 3);
        QCOMPARE(space.enumerateAll(b).size(), 3);
        // the server gets A/x after A was listed: nobody has told the system (L2 step 6)
        if (serverIsDir) {
            space.remote().mkdir(QStringLiteral("A/x"));
            space.remote().insert(QStringLiteral("A/x/inside"), 2_B, 'I');
        } else {
            space.remote().insert(QStringLiteral("A/x"), 4_B, 'W');
            space.remote().find(QStringLiteral("A/x"))->checksums = QByteArrayLiteral("SHA1:") + checksumOf(QByteArray(4, 'W'), CheckSums::Algorithm::SHA1);
        }
        const auto original = ServerItemState::at(space, QStringLiteral("A/x"));
        QVERIFY(original);
        refuseTakenNames(space);
        const int signalled = space.workingSetSignals();

        constexpr qint64 mtime = 1700000002;
        const int fd = local.isEmpty() ? -1 : space.newSource(local);
        std::shared_ptr<WriteOutcome> outcome;
        QString movedId;
        if (request == QLatin1String("create")) {
            outcome = space.create(Space::newItem(a, QStringLiteral("x"), localIsDir, mtime), fd, options);
        } else {
            movedId = space.idOf(request == QLatin1String("move") ? (localIsDir ? QStringLiteral("B/bsub") : QStringLiteral("B/b1"))
                                                                  : (localIsDir ? QStringLiteral("A/sub") : QStringLiteral("A/a1")));
            Item item = space.stored(movedId);
            item.parentId = a;
            item.name = QStringLiteral("x");
            item.mtime = mtime;
            const quint64 fields = ItemField::Filename | (request == QLatin1String("move") ? ItemField::ParentItemIdentifier : 0)
                | (fd >= 0 ? ItemField::Contents | ItemField::ContentModificationDate : 0);
            outcome = space.modify(item, space.versionOfStored(movedId), fields, fd);
        }
        QCOMPARE(outcome->calls, 1);
        QVERIFY(outcome->fdClosedAtCompletion);
        QVERIFY2(outcome->error.code != ErrorCode::FilenameCollision, "ruling 6a: no write replies FilenameCollision");

        // the server's item: same id, name, type and bytes
        QVERIFY2(ServerItemState::at(space, QStringLiteral("A/x")) == original, "the server's item changed");
        QVERIFY(space.duplicateNames().isEmpty());

        if (expected == QLatin1String("adopt")) {
            QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
            QCOMPARE(outcome->item.id, original->id);
            QVERIFY(!outcome->shouldFetchContent);
        } else if (expected == QLatin1String("conflict-copy")) {
            QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
            QCOMPARE(outcome->item.id, original->id);
            QVERIFY(outcome->shouldFetchContent);
            QCOMPARE(space.remote().find(QStringLiteral("A/") + ConflictPolicy::conflictFileName(QStringLiteral("x"), mtime))->contentChar, 'L');
        } else if (expected == QLatin1String("not-matched")) {
            QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
            QVERIFY(outcome->item.id.isEmpty());
            QVERIFY(space.writes().isEmpty());
        } else if (expected == QLatin1String("cannot-sync")) {
            QCOMPARE(outcome->error.code, ErrorCode::CannotSynchronize);
            QVERIFY(space.writes().isEmpty());
        } else {
            QCOMPARE(expected, QStringLiteral("conflict-name"));
            QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
            // the new item under the conflict name, which the reply carries: the system renames the local item to it
            const QString copyName = ConflictPolicy::conflictFileName(QStringLiteral("x"), mtime);
            QCOMPARE(outcome->item.name, copyName);
            QCOMPARE(outcome->item.parentId, a);
            QCOMPARE(outcome->item.isDir, localIsDir);
            QCOMPARE(outcome->item.id, space.idOf(QStringLiteral("A/") + copyName));
            QVERIFY(outcome->item.id != original->id);
            if (!movedId.isEmpty()) {
                QCOMPARE(outcome->item.id, movedId);
            }
            if (!local.isEmpty()) {
                QCOMPARE(space.remote().find(QStringLiteral("A/") + copyName)->contentChar, 'L');
                QCOMPARE(space.remote().find(QStringLiteral("A/") + copyName)->contentSize, quint64(local.size()));
            }
            QVERIFY(!outcome->shouldFetchContent);
            QCOMPARE(outcome->item, space.stored(outcome->item.id));
            // the server's item, listed again and announced after the reply
            QTRY_VERIFY(space.store.item(original->id));
            QCOMPARE(space.store.item(original->id)->name, QStringLiteral("x"));
            QCOMPARE(space.store.item(original->id)->parentId, a);
            QTRY_VERIFY(space.workingSetSignals() > signalled);
            // a write that never overwrites: the new file's PUT carried If-None-Match, the MOVEs Overwrite: F
            for (const auto &sent : std::as_const(space.requests)) {
                if (request == QLatin1String("create") && sent.verb == "PUT") {
                    QCOMPARE(sent.ifNoneMatch, QByteArrayLiteral("*"));
                }
                if (sent.verb == "MOVE") {
                    QCOMPARE(sent.overwrite, QByteArrayLiteral("F"));
                }
            }
        }
    }

    /** The server's item that has the name is listed again and announced after the reply (the system has the local item under
     * its new name by then), and not at all when the write fails.
     */
    void testTakenNameIsAnnouncedAfterTheReply_data()
    {
        QTest::addColumn<bool>("rename");
        QTest::addColumn<bool>("fails");
        QTest::addRow("create") << false << false;
        QTest::addRow("rename") << true << false;
        QTest::addRow("create, the upload fails") << false << true;
        QTest::addRow("rename, the move fails") << true << true;
    }

    void testTakenNameIsAnnouncedAfterTheReply()
    {
        QFETCH(bool, rename);
        QFETCH(bool, fails);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        space.remote().insert(QStringLiteral("A/x"), 3_B, 'T');
        const QString serverId = space.idOf(QStringLiteral("A/x"));
        const QString copyName = ConflictPolicy::conflictFileName(QStringLiteral("x"), 1700000003);
        refuseTakenNames(space, [&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            const QByteArray verb = request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray();
            const bool toCopy = (op == QNetworkAccessManager::PutOperation && getFilePathFromUrl(request.url()).endsWith(copyName))
                || (verb == "MOVE" && getFilePathFromUrl(QUrl::fromEncoded(request.rawHeader("Destination"))).endsWith(copyName));
            return fails && toCopy ? new FakeErrorReply(op, request, fakeAm(space.account()), 500) : nullptr;
        });
        const int signalled = space.workingSetSignals();

        int calls = 0;
        bool knownAtReply = true;
        int signalsAtReply = -1;
        Error error;
        Item replied;
        const auto completion = [&](const Error &e, const Item &item, quint64, bool) {
            ++calls;
            error = e;
            replied = item;
            knownAtReply = space.store.item(serverId).has_value();
            signalsAtReply = space.workingSetSignals();
        };
        if (rename) {
            Item item = space.stored(a1);
            item.name = QStringLiteral("x");
            item.mtime = 1700000003;
            space.backend->modifyItem(item, space.versionOfStored(a1), ItemField::Filename, -1, 0, QStringLiteral("w1"), completion);
        } else {
            const int fd = space.newSource("LOCAL");
            space.backend->createItem(Space::newItem(a, QStringLiteral("x"), false, 1700000003),
                ItemField::Filename | ItemField::ParentItemIdentifier | ItemField::Contents, fd, 0, QStringLiteral("w1"), completion);
        }
        QTRY_COMPARE(calls, 1);
        QVERIFY(!knownAtReply);
        QCOMPARE(signalsAtReply, signalled);
        if (fails) {
            QVERIFY(error);
            QVERIFY(error.code != ErrorCode::FilenameCollision);
            // the system still has the local item at the name: telling it of the server's would be a collision of its own
            space.requests.clear();
            QTest::qWait(100);
            QVERIFY(space.propfinds().isEmpty());
            QVERIFY(!space.store.item(serverId));
            QCOMPARE(space.workingSetSignals(), signalled);
        } else {
            QVERIFY2(!error, qPrintable(error.message));
            QCOMPARE(replied.name, copyName);
            // listed again after the reply
            QTRY_VERIFY(space.store.item(serverId));
            QCOMPARE(space.store.item(serverId)->name, QStringLiteral("x"));
            QCOMPARE(space.workingSetSignals(), signalled + 1);
            QCOMPARE(space.propfinds().last(), QStringLiteral("A/x@0"));
        }
        QCOMPARE(space.remote().find(QStringLiteral("A/x"))->contentChar, 'T');
        QCOMPARE(space.idOf(QStringLiteral("A/x")), serverId);
    }

    /** The server's item that had the name is gone or replaced by the time of the reply: nothing stale is stored (storing a row
     * replaces whatever the store has at its name); a scan finds what is there.
     */
    void testTakenNameChangedBeforeTheReveal_data()
    {
        QTest::addColumn<bool>("replaced");
        QTest::addRow("gone") << false;
        QTest::addRow("replaced") << true;
    }

    void testTakenNameChangedBeforeTheReveal()
    {
        QFETCH(bool, replaced);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        space.remote().insert(QStringLiteral("A/x"), 3_B, 'T');
        const QString serverId = space.idOf(QStringLiteral("A/x"));
        bool changed = false;
        refuseTakenNames(space, [&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (!changed && op == QNetworkAccessManager::PutOperation) {
                // while the local file goes up under its conflict name
                changed = true;
                space.remote().remove(QStringLiteral("A/x"));
                if (replaced) {
                    space.remote().insert(QStringLiteral("A/x"), 4_B, 'R');
                }
            }
            return nullptr;
        });
        const int scansBefore = space.scans.size();
        const auto outcome = space.create(Space::newItem(a, QStringLiteral("x"), false, 1700000006), space.newSource("LOCAL"));
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(changed);
        QCOMPARE(outcome->item.name, ConflictPolicy::conflictFileName(QStringLiteral("x"), 1700000006));
        // the scan the reveal asked for
        QTRY_VERIFY(space.scans.size() > scansBefore);
        QVERIFY(!space.store.item(serverId));
        if (replaced) {
            QTRY_VERIFY(space.child(a, QStringLiteral("x")));
            QCOMPARE(space.child(a, QStringLiteral("x"))->id, space.idOf(QStringLiteral("A/x")));
        } else {
            QVERIFY(!space.child(a, QStringLiteral("x")));
        }
        QVERIFY(space.duplicateNames().isEmpty());
    }

    /// Conflict names taken by other items: the next numbered one, five names in all, then CannotSynchronize, not a loop.
    void testConflictNamesTakenFiveTimes_data()
    {
        QTest::addColumn<QString>("request");
        QTest::addColumn<int>("taken");
        for (const char *request : {"file", "folder", "rename"}) {
            QTest::addRow("%s, four names taken", request) << QString::fromLatin1(request) << 4;
            QTest::addRow("%s, five names taken", request) << QString::fromLatin1(request) << 5;
        }
    }

    void testConflictNamesTakenFiveTimes()
    {
        QFETCH(QString, request);
        QFETCH(int, taken);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        space.remote().insert(QStringLiteral("A/x"), 3_B, 'T');
        const auto original = ServerItemState::at(space, QStringLiteral("A/x"));
        constexpr qint64 mtime = 1700000005;
        const QString copyName = ConflictPolicy::conflictFileName(QStringLiteral("x"), mtime);
        QStringList names{copyName};
        for (int n = 2; n <= 6; ++n) {
            names.append(copyName + QStringLiteral(" (%1)").arg(n));
        }
        for (int i = 0; i < taken; ++i) {
            space.remote().insert(QStringLiteral("A/") + names.at(i), 1_B, 'C');
        }
        refuseTakenNames(space);

        std::shared_ptr<WriteOutcome> outcome;
        if (request == QLatin1String("rename")) {
            Item item = space.stored(a1);
            item.name = QStringLiteral("x");
            item.mtime = mtime;
            outcome = space.modify(item, space.versionOfStored(a1), ItemField::Filename, -1);
        } else {
            const bool isDir = request == QLatin1String("folder");
            outcome = space.create(Space::newItem(a, QStringLiteral("x"), isDir, mtime), isDir ? -1 : space.newSource("LOCAL"));
        }
        QCOMPARE(outcome->calls, 1);
        QVERIFY(outcome->error.code != ErrorCode::FilenameCollision);
        // every conflict name is looked at before it is written to; a taken one is never written to
        QStringList looked;
        QStringList written;
        for (const auto &sent : std::as_const(space.requests)) {
            const QString target = sent.verb == "MOVE" ? sent.destination : sent.path;
            if (!target.startsWith(QStringLiteral("A/") + copyName)) {
                continue;
            }
            if (sent.verb == "PROPFIND") {
                if (written.isEmpty()) {
                    looked.append(target);
                }
            } else {
                written.append(target);
            }
        }
        QStringList fiveNames;
        for (int i = 0; i < 5; ++i) {
            fiveNames.append(QStringLiteral("A/") + names.at(i));
        }
        QCOMPARE(looked, fiveNames);
        if (taken == 5) {
            QCOMPARE(outcome->error.code, ErrorCode::CannotSynchronize);
            QVERIFY(written.isEmpty());
            QVERIFY(!space.remote().find(QStringLiteral("A/") + names.at(5)));
        } else {
            QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
            QCOMPARE(written, QStringList({QStringLiteral("A/") + names.at(4)}));
            QCOMPARE(outcome->item.name, names.at(4));
            QVERIFY(space.remote().find(QStringLiteral("A/") + names.at(4)));
        }
        // nothing taken was overwritten
        QVERIFY(ServerItemState::at(space, QStringLiteral("A/x")) == original);
        for (int i = 0; i < taken; ++i) {
            QCOMPARE(space.remote().find(QStringLiteral("A/") + names.at(i))->contentChar, 'C');
        }
        QVERIFY(space.duplicateNames().isEmpty());
    }

    /** A conflict name held by something else is looked at first and passed over, whatever the request: a folder there (a PUT
     * onto it would fail every time) and, on a server that ignores If-None-Match as oCIS does, another file (a PUT would
     * overwrite it). Both stay as they are; the new item takes the next name.
     */
    void testConflictNameHeldByAnotherItem_data()
    {
        QTest::addColumn<QString>("request");
        QTest::addColumn<bool>("folderThere");
        for (const char *request : {"create file", "create folder", "rename", "edit"}) {
            QTest::addRow("%s, a folder at the conflict name", request) << QString::fromLatin1(request) << true;
            QTest::addRow("%s, another file at the conflict name", request) << QString::fromLatin1(request) << false;
        }
    }

    void testConflictNameHeldByAnotherItem()
    {
        QFETCH(QString, request);
        QFETCH(bool, folderThere);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const ItemVersion base = space.versionOfStored(a1);
        constexpr qint64 mtime = 1700000012;
        // what the request meets: a1 edited on the server (an edit conflict), or x taken (a create or rename collision)
        const QString name = request == QLatin1String("edit") ? QStringLiteral("a1") : QStringLiteral("x");
        if (request == QLatin1String("edit")) {
            space.remote().setContents(QStringLiteral("A/a1"), 7_B, 'R');
        } else {
            space.remote().insert(QStringLiteral("A/x"), 3_B, 'T');
        }
        const QString copyName = ConflictPolicy::conflictFileName(name, mtime);
        const QString copyPath = QStringLiteral("A/") + copyName;
        if (folderThere) {
            space.remote().mkdir(copyPath);
            space.remote().insert(copyPath + QStringLiteral("/inside"), 2_B, 'I');
        } else {
            space.remote().insert(copyPath, 2_B, 'C');
        }
        const auto before = ServerItemState::at(space, copyPath);
        // as oCIS: a PUT of a conflict name ignores If-None-Match and overwrites
        refuseTakenNames(space, [&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *device) -> QNetworkReply * {
            if (op == QNetworkAccessManager::PutOperation && getFilePathFromUrl(request.url()).contains(QStringLiteral("(conflicted copy"))) {
                return new FakePutReply(space.remote(), op, request, device->readAll(), fakeAm(space.account()));
            }
            return nullptr;
        });

        std::shared_ptr<WriteOutcome> outcome;
        if (request == QLatin1String("rename")) {
            Item item = space.stored(a1);
            item.name = QStringLiteral("x");
            item.mtime = mtime;
            outcome = space.modify(item, base, ItemField::Filename, -1);
        } else if (request == QLatin1String("edit")) {
            Item item = space.stored(a1);
            item.mtime = mtime;
            outcome = space.modify(item, base, ItemField::Contents, space.newSource(QByteArray(6, 'E')));
        } else {
            const bool isDir = request == QLatin1String("create folder");
            outcome = space.create(Space::newItem(a, QStringLiteral("x"), isDir, mtime), isDir ? -1 : space.newSource(QByteArray(6, 'L')));
        }
        QCOMPARE(outcome->calls, 1);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        // untouched, and never written to
        QVERIFY2(ServerItemState::at(space, copyPath) == before, "the item at the conflict name changed");
        if (folderThere) {
            QCOMPARE(space.remote().find(copyPath + QStringLiteral("/inside"))->contentChar, 'I');
        }
        for (const auto &sent : std::as_const(space.requests)) {
            const QString target = sent.verb == "MOVE" ? sent.destination : sent.path;
            QVERIFY2(sent.verb == "PROPFIND" || target != copyPath, qPrintable(QString::fromUtf8(sent.verb) + QLatin1Char(' ') + target));
        }
        // the next name has the new item (the edit: its content, next to the server's a1, which is the reply)
        const QString next = copyPath + QStringLiteral(" (2)");
        QVERIFY(space.remote().find(next));
        if (request == QLatin1String("edit")) {
            QCOMPARE(space.remote().find(next)->contentChar, 'E');
            QCOMPARE(outcome->item.id, a1);
            QVERIFY(outcome->shouldFetchContent);
        } else {
            QCOMPARE(outcome->item.name, copyName + QStringLiteral(" (2)"));
            QCOMPARE(outcome->item.id, space.idOf(next));
        }
        QVERIFY(space.duplicateNames().isEmpty());
    }

    /** The system sends a create or an edit again after its reply was lost, the copy on the server already: the copy with the
     * local content is adopted, no second one is made (size and mtime decide, the fake server keeps no checksums).
     */
    void testRetryAfterALostReplyAdoptsTheCopy_data()
    {
        QTest::addColumn<bool>("edit");
        QTest::addRow("create") << false;
        QTest::addRow("edit conflict") << true;
    }

    void testRetryAfterALostReplyAdoptsTheCopy()
    {
        QFETCH(bool, edit);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const ItemVersion base = space.versionOfStored(a1);
        constexpr qint64 mtime = 1700000013;
        const QString name = edit ? QStringLiteral("a1") : QStringLiteral("x");
        if (edit) {
            space.remote().setContents(QStringLiteral("A/a1"), 7_B, 'R');
        } else {
            space.remote().insert(QStringLiteral("A/x"), 3_B, 'T');
        }
        const QString copyPath = QStringLiteral("A/") + ConflictPolicy::conflictFileName(name, mtime);
        bool lost = false;
        refuseTakenNames(space, [&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *device) -> QNetworkReply * {
            if (!lost && op == QNetworkAccessManager::PutOperation && getFilePathFromUrl(request.url()) == copyPath) {
                // applied, and the reply never arrives
                lost = true;
                FakePutReply::perform(space.remote(), request, device->readAll());
                return new FakeErrorReply(op, request, fakeAm(space.account()), 500);
            }
            return nullptr;
        });
        const auto send = [&] {
            if (edit) {
                Item item = space.stored(a1);
                item.mtime = mtime;
                return space.modify(item, base, ItemField::Contents, space.newSource(QByteArray(6, 'L')));
            }
            return space.create(Space::newItem(a, QStringLiteral("x"), false, mtime), space.newSource(QByteArray(6, 'L')));
        };

        const auto first = send();
        QVERIFY(lost);
        QVERIFY(first->error);
        QVERIFY(space.remote().find(copyPath));
        const QString copyId = space.idOf(copyPath);
        space.requests.clear();
        const auto again = send();
        QVERIFY2(!again->error, qPrintable(again->error.message));
        // no second copy, nothing uploaded again under a conflict name
        for (const auto &sent : std::as_const(space.requests)) {
            QVERIFY2(sent.verb != "PUT" || !sent.path.contains(QStringLiteral("(conflicted copy")), qPrintable(sent.path));
        }
        QVERIFY(!space.remote().find(copyPath + QStringLiteral(" (2)")));
        QCOMPARE(space.idOf(copyPath), copyId);
        if (edit) {
            // the reply is the server's a1, the copy is known
            QCOMPARE(again->item.id, a1);
            QVERIFY(again->shouldFetchContent);
            QVERIFY(space.store.item(copyId));
        } else {
            QCOMPARE(again->item.id, copyId);
            QVERIFY(!again->shouldFetchContent);
            QCOMPARE(again->item, space.stored(copyId));
        }
        QVERIFY(space.duplicateNames().isEmpty());
    }

    /** A create whose reply was lost, the PUT applied at the name asked for, and sent again: the file there is the local one
     * and is adopted, with a server checksum (sameContent()) and without one (equal size and mtime, onCreateCollision() for
     * every create). No second upload, no conflict copy. (A finding of the test engineer: without a checksum the content went up
     * again as a conflict copy.)
     */
    void testRetriedCreateWithoutAServerChecksumMakesACopy_data()
    {
        QTest::addColumn<bool>("checksum");
        QTest::addRow("server checksum") << true;
        QTest::addRow("no server checksum") << false;
    }

    void testRetriedCreateWithoutAServerChecksumMakesACopy()
    {
        QFETCH(bool, checksum);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        constexpr qint64 mtime = 1700000014;
        const QByteArray content(6, 'L');
        const QString copyName = ConflictPolicy::conflictFileName(QStringLiteral("x"), mtime);
        bool lost = false;
        refuseTakenNames(space, [&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *device) -> QNetworkReply * {
            if (!lost && op == QNetworkAccessManager::PutOperation && getFilePathFromUrl(request.url()) == QLatin1String("A/x")) {
                // applied, and the reply never arrives
                lost = true;
                FileInfo *info = FakePutReply::perform(space.remote(), request, device->readAll());
                if (checksum) {
                    info->checksums = QByteArrayLiteral("SHA1:") + checksumOf(content, CheckSums::Algorithm::SHA1);
                }
                return new FakeErrorReply(op, request, fakeAm(space.account()), 500);
            }
            return nullptr;
        });
        const auto send = [&] { return space.create(Space::newItem(a, QStringLiteral("x"), false, mtime), space.newSource(content)); };

        QVERIFY(send()->error);
        QVERIFY(lost);
        const QString firstId = space.idOf(QStringLiteral("A/x"));
        QVERIFY(!firstId.isEmpty());
        const auto again = send();
        QVERIFY2(!again->error, qPrintable(again->error.message));
        QCOMPARE(space.idOf(QStringLiteral("A/x")), firstId);
        // adopted, with or without a server checksum
        QCOMPARE(again->item.id, firstId);
        QCOMPARE(again->item.name, QStringLiteral("x"));
        QVERIFY(!again->shouldFetchContent);
        QCOMPARE(again->item, space.stored(firstId));
        QVERIFY(!space.remote().find(QStringLiteral("A/") + copyName));
        QCOMPARE(space.remote().find(QStringLiteral("A/x"))->contentChar, 'L');
        QVERIFY(space.duplicateNames().isEmpty());
    }

    /** A rename onto a taken name sent again (its reply was lost): the item is at the conflict name already, so it stays
     * there, with no further MOVE to another conflict name.
     */
    void testRenameOntoATakenNameSentAgain()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        space.remote().insert(QStringLiteral("A/x"), 3_B, 'T');
        const QString serverId = space.idOf(QStringLiteral("A/x"));
        refuseTakenNames(space);
        Item item = space.stored(a1);
        const ItemVersion base = space.versionOfStored(a1);
        item.name = QStringLiteral("x");
        item.mtime = 1700000008;
        const QString copyName = ConflictPolicy::conflictFileName(QStringLiteral("x"), 1700000008);

        const auto first = space.modify(item, base, ItemField::Filename, -1);
        QVERIFY2(!first->error, qPrintable(first->error.message));
        QCOMPARE(first->item.name, copyName);
        space.requests.clear();
        const auto again = space.modify(item, base, ItemField::Filename, -1);
        QVERIFY2(!again->error, qPrintable(again->error.message));
        QCOMPARE(again->item.id, a1);
        QCOMPARE(again->item.name, copyName);
        // one MOVE to the name asked for (refused), none to a second conflict name
        QStringList moves;
        for (const auto &sent : std::as_const(space.requests)) {
            if (sent.verb == "MOVE") {
                moves.append(sent.destination);
            }
        }
        QCOMPARE(moves, QStringList({QStringLiteral("A/x")}));
        QCOMPARE(space.idOf(QStringLiteral("A/") + copyName), a1);
        QCOMPARE(space.idOf(QStringLiteral("A/x")), serverId);
        QVERIFY(space.duplicateNames().isEmpty());
    }

    void testMetadataOnlyChanges()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        space.requests.clear();

        // the modification date alone: stored, no server call (no PROPPATCH; it goes with the next upload)
        Item item = space.stored(a1);
        item.mtime = 1600000000;
        const auto mtime = space.modify(item, space.versionOfStored(a1), ItemField::ContentModificationDate, -1);
        QVERIFY2(!mtime->error, qPrintable(mtime->error.message));
        QCOMPARE(mtime->item.mtime, 1600000000);
        QCOMPARE(mtime->remainingFields, quint64(0));
        QCOMPARE(space.store.item(a1)->mtime, 1600000000);

        // the unstored fields: accepted and discarded
        const Item before = space.stored(a1);
        const auto tags = space.modify(before, space.versionOfStored(a1),
            ItemField::TagData | ItemField::ExtendedAttributes | ItemField::LastUsedDate | ItemField::FavoriteRank | ItemField::CreationDate
                | ItemField::FileSystemFlags | ItemField::TypeAndCreator,
            -1);
        QVERIFY2(!tags->error, qPrintable(tags->error.message));
        QCOMPARE(tags->item, before);
        QCOMPARE(tags->remainingFields, quint64(0));
        QVERIFY(space.requests.isEmpty());
    }

    void testDelete()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const QString etag = space.store.item(a1)->etag;
        space.requests.clear();
        const int signalled = space.workingSetSignals();

        const auto outcome = space.remove(a1, space.versionOfStored(a1));
        QCOMPARE(outcome->calls, 1);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QCOMPARE(space.writes(), QStringList({QStringLiteral("DELETE A/a1")}));
        // only what the system had is deleted
        QCOMPARE(space.lastRequest("DELETE")->ifMatch, QByteArray('"' + etag.toUtf8() + '"'));
        QVERIFY(!space.remote().find(QStringLiteral("A/a1")));
        QVERIFY(!space.store.item(a1));
        QVERIFY(space.store.item(a1, true)->deleted);
        QCOMPARE(space.workingSetSignals(), signalled);

        // 404: gone already, which is what was asked
        const QString a2 = space.idOf(QStringLiteral("A/a2"));
        fakeAm(space.account())->errorPaths().insert(QStringLiteral("A/a2"), 404);
        const auto gone = space.remove(a2, space.versionOfStored(a2));
        QVERIFY2(!gone->error, qPrintable(gone->error.message));
        QVERIFY(!space.store.item(a2));

        // our own deletes: a scan finds nothing to tell
        fakeAm(space.account())->errorPaths().clear();
        space.remote().remove(QStringLiteral("A/a2"));
        const QByteArray anchor = space.store.currentAnchor();
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        const auto batch = space.store.changesSince(anchor, 100);
        QVERIFY(batch.updated.isEmpty());
        QVERIFY(batch.deletedIds.isEmpty());

        // unknown items and a Space's folder
        QCOMPARE(space.remove(QStringLiteral("unknown"), {})->error.code, ErrorCode::NoSuchItem);
        QCOMPARE(space.remove(space.idOf({}), {})->error.code, ErrorCode::NotPermitted);
    }

    void testDeleteOfARemotelyChangedFileIsRejected_data()
    {
        QTest::addColumn<bool>("scannedFirst");
        // the store has the newer version: no DELETE at all
        QTest::addRow("known") << true;
        // only the server has it: the DELETE's If-Match fails
        QTest::addRow("412") << false;
    }

    void testDeleteOfARemotelyChangedFileIsRejected()
    {
        QFETCH(bool, scannedFirst);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const ItemVersion baseVersion = space.versionOfStored(a1);
        space.remote().setContents(QStringLiteral("A/a1"), 9_B, 'R');
        if (scannedFirst) {
            QVERIFY(space.scan());
        }
        // a server that honours If-Match on DELETE
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (op == QNetworkAccessManager::DeleteOperation || request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "DELETE") {
                const FileInfo *target = space.remote().find(getFilePathFromUrl(request.url()));
                if (target && request.hasRawHeader("If-Match")
                    && Utility::normalizeEtag(QString::fromUtf8(request.rawHeader("If-Match"))) != QString::fromUtf8(target->etag)) {
                    return new FakeErrorReply(op, request, fakeAm(space.account()), 412);
                }
            }
            return nullptr;
        });

        const auto outcome = space.remove(a1, baseVersion);
        QCOMPARE(outcome->calls, 1);
        QCOMPARE(outcome->error.code, ErrorCode::DeletionRejected);
        // with the server's version, which reappears
        QVERIFY(outcome->error.item);
        QCOMPARE(outcome->error.item->id, a1);
        QCOMPARE(outcome->error.item->size, 9);
        QVERIFY(space.remote().find(QStringLiteral("A/a1")));
        QVERIFY(space.store.item(a1));
        QCOMPARE(space.writes(), scannedFirst ? QStringList() : QStringList({QStringLiteral("DELETE A/a1")}));
    }

    void testDeleteRetriesWhenOnlyMetadataChanged()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        // the etag moved, the content (checksum) didn't
        const QByteArray checksum = QByteArrayLiteral("SHA1:") + checksumOf(QByteArray(4, 'W'), CheckSums::Algorithm::SHA1);
        space.remote().find(QStringLiteral("A/a1"))->checksums = checksum;
        space.remote().find(QStringLiteral("A/a1"), /*invalidateEtags=*/true);
        QVERIFY(space.scan());
        const ItemVersion baseVersion = space.versionOfStored(a1);
        QCOMPARE(baseVersion.contentVersion, checksum);
        int deletes = 0;
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (op == QNetworkAccessManager::DeleteOperation || request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "DELETE") {
                if (++deletes == 1) {
                    space.remote().find(QStringLiteral("A/a1"))->etag = "metadata-changed";
                    return new FakeErrorReply(op, request, fakeAm(space.account()), 412);
                }
            }
            return nullptr;
        });

        const auto outcome = space.remove(a1, baseVersion);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QCOMPARE(space.writes(), QStringList({QStringLiteral("DELETE A/a1"), QStringLiteral("DELETE A/a1")}));
        QCOMPARE(space.lastRequest("DELETE")->ifMatch, QByteArrayLiteral("\"metadata-changed\""));
        QVERIFY(!space.remote().find(QStringLiteral("A/a1")));
        QVERIFY(!space.store.item(a1));
    }

    void testDeleteFolders()
    {
        FileInfo remote = FileInfo::A12_B12_C12_S12();
        remote.mkdir(QStringLiteral("E"));
        Space space(remote);
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString b = space.idOf(QStringLiteral("B"));
        space.requests.clear();

        // stored children, not recursive: refused at once
        const auto listed = space.remove(a, space.versionOfStored(a));
        QCOMPARE(listed->error.code, ErrorCode::DirectoryNotEmpty);
        QVERIFY(space.requests.isEmpty());

        // never listed: the server tells whether it has children
        const auto unlisted = space.remove(b, space.versionOfStored(b));
        QCOMPARE(unlisted->error.code, ErrorCode::DirectoryNotEmpty);
        QCOMPARE(space.propfinds(), QStringList({QStringLiteral("B@1")}));
        QVERIFY(space.writes().isEmpty());
        QVERIFY(space.remote().find(QStringLiteral("B/b1")));

        // empty on the server: deleted, as long as nothing arrives in it meanwhile (If-Match)
        const QString e = space.idOf(QStringLiteral("E"));
        const auto empty = space.remove(e, space.versionOfStored(e));
        QVERIFY2(!empty->error, qPrintable(empty->error.message));
        QCOMPARE(space.writes(), QStringList({QStringLiteral("DELETE E")}));
        QVERIFY(!space.lastRequest("DELETE")->ifMatch.isEmpty());
        QVERIFY(!space.store.item(e));

        // recursive: deleted with what is in it
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const auto recursive = space.remove(a, space.versionOfStored(a), DeleteOption::Recursive);
        QVERIFY2(!recursive->error, qPrintable(recursive->error.message));
        QVERIFY(!space.remote().find(QStringLiteral("A")));
        QVERIFY(!space.store.item(a));
        QVERIFY(!space.store.item(a1));
        QVERIFY(space.store.item(a1, true)->deleted);
    }

    // Review round 1

    /// A recursive folder delete checks the folder first: a stale store must not delete someone else's.
    void testRecursiveDeleteChecksTheFolder_data()
    {
        QTest::addColumn<int>("change");
        QTest::addRow("another folder at its path") << 0;
        QTest::addRow("changed inside") << 1;
        QTest::addRow("unchanged") << 2;
    }

    void testRecursiveDeleteChecksTheFolder()
    {
        QFETCH(int, change);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const ItemVersion base = space.versionOfStored(a);
        if (change == 0) {
            space.remote().rename(QStringLiteral("A"), QStringLiteral("A-old"));
            space.remote().mkdir(QStringLiteral("A"));
            space.remote().insert(QStringLiteral("A/theirs"), 3_B);
        } else if (change == 1) {
            space.remote().insert(QStringLiteral("A/new"), 3_B);
        }
        space.requests.clear();
        const int scansBefore = space.scans.size();

        const auto outcome = space.remove(a, base, DeleteOption::Recursive);
        QCOMPARE(outcome->calls, 1);
        // the folder is looked at first (a requested scan may follow)
        QCOMPARE(space.propfinds().value(0), QStringLiteral("A@0"));
        if (change == 2) {
            QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
            QCOMPARE(space.writes(), QStringList({QStringLiteral("DELETE A")}));
            QVERIFY(!space.remote().find(QStringLiteral("A")));
            QVERIFY(!space.store.item(a));
            return;
        }
        // nothing deleted; a scan shows what is there now
        QVERIFY(space.writes().isEmpty());
        QVERIFY(space.remote().find(QStringLiteral("A")));
        QVERIFY(space.store.item(a));
        QTRY_VERIFY(space.scans.size() > scansBefore);
        if (change == 0) {
            QCOMPARE(outcome->error.code, ErrorCode::CannotSynchronize);
            QVERIFY(space.remote().find(QStringLiteral("A/theirs")));
        } else {
            QCOMPARE(outcome->error.code, ErrorCode::DeletionRejected);
            QVERIFY(outcome->error.item);
            QCOMPARE(outcome->error.item->id, a);
            QVERIFY(space.remote().find(QStringLiteral("A/new")));
        }
    }

    /// A move checks the item at its place first, and the item at its new place after.
    void testMoveChecksTheItemsIds()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const QString a2 = space.idOf(QStringLiteral("A/a2"));

        // another file took a1's place (unseen): it is not moved
        space.remote().remove(QStringLiteral("A/a1"));
        space.remote().insert(QStringLiteral("A/a1"), 5_B, 'T');
        const QString theirs = space.idOf(QStringLiteral("A/a1"));
        space.requests.clear();
        int scansBefore = space.scans.size();
        Item item = space.stored(a1);
        item.name = QStringLiteral("renamed");
        const auto stale = space.modify(item, space.versionOfStored(a1), ItemField::Filename, -1);
        QCOMPARE(stale->error.code, ErrorCode::CannotSynchronize);
        QVERIFY(space.writes().isEmpty());
        QCOMPARE(space.idOf(QStringLiteral("A/a1")), theirs);
        QVERIFY(!space.remote().find(QStringLiteral("A/renamed")));
        QTRY_VERIFY(space.scans.size() > scansBefore);
        QTRY_COMPARE(space.scans.size(), scansBefore + 1);

        // moved, but another item is at the new place afterwards: an error, not success
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "MOVE") {
                auto *reply = new FakeMoveReply(space.remote(), op, request, fakeAm(space.account()));
                space.remote().find(QStringLiteral("A/renamed"))->fileId = "intruder";
                return reply;
            }
            return nullptr;
        });
        scansBefore = space.scans.size();
        item = space.stored(a2);
        item.name = QStringLiteral("renamed");
        const auto replaced = space.modify(item, space.versionOfStored(a2), ItemField::Filename, -1);
        QCOMPARE(replaced->error.code, ErrorCode::CannotSynchronize);
        QCOMPARE(space.writes(), QStringList({QStringLiteral("MOVE A/a2")}));
        // the store doesn't claim the move
        QCOMPARE(space.store.item(a2)->name, QStringLiteral("a2"));
        QTRY_VERIFY(space.scans.size() > scansBefore);
        QVERIFY(space.duplicateNames().isEmpty());
    }

    /// A move that already happened (its reply was lost): done, and the content upload follows.
    void testMoveThatAlreadyHappened_data()
    {
        QTest::addColumn<bool>("moveAnswers404");
        // the server has it at the new place before the retry: the check of the source finds nothing
        QTest::addRow("found moved") << false;
        // the MOVE lands but answers 404
        QTest::addRow("MOVE 404") << true;
    }

    void testMoveThatAlreadyHappened()
    {
        QFETCH(bool, moveAnswers404);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        if (moveAnswers404) {
            space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
                if (request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "MOVE") {
                    delete new FakeMoveReply(space.remote(), op, request, nullptr);
                    return new FakeErrorReply(op, request, fakeAm(space.account()), 404);
                }
                return nullptr;
            });
        } else {
            space.remote().rename(QStringLiteral("A/a1"), QStringLiteral("A/a1.txt"));
            space.requests.clear();
        }

        Item item = space.stored(a1);
        item.name = QStringLiteral("a1.txt");
        const int fd = space.newSource(QByteArray(9, 'E'));
        const auto outcome = space.modify(item, space.versionOfStored(a1), ItemField::Filename | ItemField::Contents, fd);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(outcome->fdClosedAtCompletion);
        QCOMPARE(outcome->item.id, a1);
        QCOMPARE(outcome->item.name, QStringLiteral("a1.txt"));
        QCOMPARE(outcome->item.size, 9);
        // the content went to the new place
        QCOMPARE(space.writes(),
            moveAnswers404 ? QStringList({QStringLiteral("MOVE A/a1"), QStringLiteral("PUT A/a1.txt")}) : QStringList({QStringLiteral("PUT A/a1.txt")}));
        QCOMPARE(space.remote().find(QStringLiteral("A/a1.txt"))->contentChar, 'E');
        QCOMPARE(space.store.item(a1)->name, QStringLiteral("a1.txt"));
        QVERIFY(space.duplicateNames().isEmpty());
    }

    /// An edit whose PUT got 404 or 409 looks at the item's path before uploading again: it overwrites nothing.
    void testEditAfterAPut404LooksBeforeUploading_data()
    {
        QTest::addColumn<int>("server");
        // the file is there, unchanged: the edit, conditional on the listed etag
        QTest::addRow("same file, unchanged") << 0;
        // the file is there, edited on the server: a conflict copy
        QTest::addRow("same file, changed") << 1;
        // another file has the name: a conflict copy next to it
        QTest::addRow("another file") << 2;
    }

    void testEditAfterAPut404LooksBeforeUploading()
    {
        QFETCH(int, server);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const ItemVersion base = space.versionOfStored(a1);
        if (server == 1) {
            space.remote().setContents(QStringLiteral("A/a1"), 7_B, 'R');
        } else if (server == 2) {
            space.remote().remove(QStringLiteral("A/a1"));
            space.remote().insert(QStringLiteral("A/a1"), 7_B, 'R');
        }
        const QString atPath = space.idOf(QStringLiteral("A/a1"));
        // the first PUT answers 404 (e.g. a parent renamed and back while it ran)
        int puts = 0;
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (op == QNetworkAccessManager::PutOperation && ++puts == 1) {
                return new FakeErrorReply(op, request, fakeAm(space.account()), 404);
            }
            return nullptr;
        });

        Item item = space.stored(a1);
        item.mtime = 1700000004;
        const int fd = space.newSource(QByteArray(6, 'E'));
        const auto outcome = space.modify(item, base, ItemField::Contents, fd);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(outcome->fdClosedAtCompletion);
        const QString copyName = ConflictPolicy::conflictFileName(QStringLiteral("a1"), 1700000004);
        if (server == 0) {
            QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/a1"), QStringLiteral("PUT A/a1")}));
            QVERIFY(!space.lastRequest("PUT")->ifMatch.isEmpty());
            QCOMPARE(space.remote().find(QStringLiteral("A/a1"))->contentChar, 'E');
            QCOMPARE(outcome->item.id, a1);
            QVERIFY(!outcome->shouldFetchContent);
        } else {
            // the server's file stays
            QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/a1"), QStringLiteral("PUT A/") + copyName}));
            QCOMPARE(space.remote().find(QStringLiteral("A/a1"))->contentChar, 'R');
            QCOMPARE(space.remote().find(QStringLiteral("A/") + copyName)->contentChar, 'E');
            QCOMPARE(outcome->item.id, atPath);
            QVERIFY(outcome->shouldFetchContent);
        }
        QVERIFY(space.duplicateNames().isEmpty());
    }

    /// A 409 (or a parent not found where the store has it) names the parent missing only when the store has no live parent.
    void testParentGoneOnlyWhenTheStoreLostIt()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const QString b = space.idOf(QStringLiteral("B"));
        // the 409 arrives after the store learned the parent is gone (a scan committed meanwhile)
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (op == QNetworkAccessManager::PutOperation) {
                space.store.tombstoneSubtree(a);
                return new FakeErrorReply(op, request, fakeAm(space.account()), 409);
            }
            return nullptr;
        });
        const auto file = space.create(Space::newItem(a, QStringLiteral("new.txt")), space.newSource("data"));
        QCOMPARE(file->error.code, ErrorCode::NoSuchItem);
        QCOMPARE(file->error.missingId, a);

        // a MOVE into a parent the server doesn't have (409), still live here: a retry
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "MOVE") {
                return new FakeErrorReply(op, request, fakeAm(space.account()), 409);
            }
            return nullptr;
        });
        const QString b1 = space.idOf(QStringLiteral("B/b1"));
        StoredItem storedB1;
        storedB1.id = b1;
        storedB1.parentId = b;
        storedB1.spaceId = spaceId;
        storedB1.name = QStringLiteral("b1");
        storedB1.etag = QString::fromUtf8(space.remote().find(QStringLiteral("B/b1"))->etag);
        storedB1.perms = QStringLiteral("RDNVW");
        QVERIFY(space.store.upsert(storedB1) > 0);
        QVERIFY(space.store.item(a1, true)->deleted);
        Item moved = space.stored(b1);
        moved.parentId = space.idOf({});
        const auto move = space.modify(moved, space.versionOfStored(b1), ItemField::ParentItemIdentifier, -1);
        QCOMPARE(move->error.code, ErrorCode::CannotSynchronize);
        QVERIFY(move->error.missingId.isEmpty());
    }

    void testContentsWithoutADescriptor()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        space.requests.clear();
        // a content change without the content: not a success with the old item
        const auto outcome = space.modify(space.stored(a1), space.versionOfStored(a1), ItemField::Contents, -1);
        QCOMPARE(outcome->calls, 1);
        QCOMPARE(outcome->error.code, ErrorCode::CannotSynchronize);
        QVERIFY(space.requests.isEmpty());
    }

    /// A row without etag (e.g. stored from reply headers) makes no edit or delete unconditional: the server is asked first.
    void testEmptyStoredEtag_data()
    {
        QTest::addColumn<bool>("serverChanged");
        QTest::addRow("server unchanged") << false;
        QTest::addRow("server changed") << true;
    }

    void testEmptyStoredEtag()
    {
        QFETCH(bool, serverChanged);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const QString a2 = space.idOf(QStringLiteral("A/a2"));
        const ItemVersion base1 = space.versionOfStored(a1);
        const ItemVersion base2 = space.versionOfStored(a2);
        for (const auto &id : {a1, a2}) {
            StoredItem row = *space.store.item(id);
            row.etag.clear();
            QVERIFY(space.store.upsert(row) > 0);
        }
        if (serverChanged) {
            space.remote().setContents(QStringLiteral("A/a1"), 7_B, 'R');
            space.remote().setContents(QStringLiteral("A/a2"), 7_B, 'R');
        }
        space.requests.clear();

        Item item = space.stored(a1);
        item.mtime = 1700000005;
        const int fd = space.newSource(QByteArray(6, 'E'));
        const auto edit = space.modify(item, base1, ItemField::Contents, fd);
        QVERIFY2(!edit->error, qPrintable(edit->error.message));
        QVERIFY(edit->fdClosedAtCompletion);
        const auto remove = space.remove(a2, base2);
        if (!serverChanged) {
            // conditional on the listed etags
            QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/a1"), QStringLiteral("DELETE A/a2")}));
            QVERIFY(!space.lastRequest("PUT")->ifMatch.isEmpty());
            QVERIFY(!space.lastRequest("DELETE")->ifMatch.isEmpty());
            QCOMPARE(space.remote().find(QStringLiteral("A/a1"))->contentChar, 'E');
            QVERIFY2(!remove->error, qPrintable(remove->error.message));
            QVERIFY(!space.remote().find(QStringLiteral("A/a2")));
        } else {
            // a stale base: a conflict copy and a rejected deletion, the server's files stay
            const QString copyName = ConflictPolicy::conflictFileName(QStringLiteral("a1"), 1700000005);
            QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/") + copyName}));
            QCOMPARE(space.remote().find(QStringLiteral("A/a1"))->contentChar, 'R');
            QVERIFY(edit->shouldFetchContent);
            QCOMPARE(remove->error.code, ErrorCode::DeletionRejected);
            QVERIFY(space.remote().find(QStringLiteral("A/a2")));
        }
        QVERIFY(space.duplicateNames().isEmpty());
    }

    // Review round 2

    /// A recursive delete of a folder whose etag moved: our own writes inside don't block it, anything else does.
    void testRecursiveDeleteAfterWritesInside_data()
    {
        QTest::addColumn<QString>("change");
        QTest::addColumn<bool>("deleted");
        QTest::addRow("own writes only") << QStringLiteral("none") << true;
        QTest::addRow("remote new file") << QStringLiteral("new") << false;
        QTest::addRow("remote edit, one level down") << QStringLiteral("edit") << false;
        QTest::addRow("remote rename") << QStringLiteral("rename") << false;
        QTest::addRow("too many folders") << QStringLiteral("folders") << false;
        QTest::addRow("too many entries") << QStringLiteral("entries") << false;
        QTest::addRow("412 on the DELETE") << QStringLiteral("412") << false;
    }

    void testRecursiveDeleteAfterWritesInside()
    {
        QFETCH(QString, change);
        QFETCH(bool, deleted);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        // a folder made here, and filled here (as a build or a git checkout would)
        const auto folder = space.create(Space::newItem(a, QStringLiteral("D"), true), -1);
        QVERIFY2(!folder->error, qPrintable(folder->error.message));
        const QString d = folder->item.id;
        QVERIFY(!space.create(Space::newItem(d, QStringLiteral("f.txt")), space.newSource("fffff"))->error);
        const auto sub = space.create(Space::newItem(d, QStringLiteral("sub"), true), -1);
        QVERIFY(!sub->error);
        QVERIFY(!space.create(Space::newItem(sub->item.id, QStringLiteral("g.txt")), space.newSource("ggg"))->error);
        // our writes moved the folder's etag on the server, not in the store
        QVERIFY(space.store.item(d)->etag != QString::fromUtf8(space.remote().find(QStringLiteral("A/D"))->etag));

        if (change == QLatin1String("new")) {
            space.remote().insert(QStringLiteral("A/D/theirs"), 3_B);
        } else if (change == QLatin1String("edit")) {
            space.remote().setContents(QStringLiteral("A/D/sub/g.txt"), 9_B, 'R');
        } else if (change == QLatin1String("rename")) {
            space.remote().rename(QStringLiteral("A/D/f.txt"), QStringLiteral("A/D/f2.txt"));
        } else if (change == QLatin1String("folders")) {
            space.backend->setDeleteWalkLimits(1, SpaceBackend::DefaultMaxDeleteWalkEntries);
        } else if (change == QLatin1String("entries")) {
            space.backend->setDeleteWalkLimits(SpaceBackend::DefaultMaxDeleteWalkFolders, 1);
        }
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (change == QLatin1String("412") && op == QNetworkAccessManager::DeleteOperation) {
                return new FakeErrorReply(op, request, fakeAm(space.account()), 412);
            }
            return nullptr;
        });
        const QString folderEtag = QString::fromUtf8(space.remote().find(QStringLiteral("A/D"))->etag);
        const int scansBefore = space.scans.size();

        const auto outcome = space.remove(d, space.versionOfStored(d), DeleteOption::Recursive);
        QCOMPARE(outcome->calls, 1);
        // read only: walked with depth-1 listings
        QVERIFY(space.propfinds().contains(QStringLiteral("A/D@1")));
        if (deleted) {
            QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
            QCOMPARE(space.propfinds().mid(0, 3), QStringList({QStringLiteral("A/D@0"), QStringLiteral("A/D@1"), QStringLiteral("A/D/sub@1")}));
            QCOMPARE(space.writes(), QStringList({QStringLiteral("DELETE A/D")}));
            // conditional on the folder as walked
            QCOMPARE(space.lastRequest("DELETE")->ifMatch, QByteArray('"' + folderEtag.toUtf8() + '"'));
            QVERIFY(!space.remote().find(QStringLiteral("A/D")));
            QVERIFY(!space.store.item(d));
            QVERIFY(!space.store.item(sub->item.id));
            return;
        }
        QCOMPARE(outcome->error.code, ErrorCode::DeletionRejected);
        QVERIFY(outcome->error.item);
        QCOMPARE(outcome->error.item->id, d);
        QCOMPARE(space.writes(), change == QLatin1String("412") ? QStringList({QStringLiteral("DELETE A/D")}) : QStringList());
        QVERIFY(space.remote().find(QStringLiteral("A/D")));
        QVERIFY(space.store.item(d));
        // the user sees what is there now
        QTRY_VERIFY(space.scans.size() > scansBefore);
    }

    /// Leaving Online during the walk ends the delete once; nothing is deleted.
    void testAbortDuringTheDeleteWalk()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const auto folder = space.create(Space::newItem(a, QStringLiteral("D"), true), -1);
        QVERIFY(!folder->error);
        const QString d = folder->item.id;
        const auto sub = space.create(Space::newItem(d, QStringLiteral("sub"), true), -1);
        QVERIFY(!sub->error);
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (getFilePathFromUrl(request.url()) == QStringLiteral("A/D/sub") && request.rawHeader("Depth") == "1") {
                return new FakeHangingReply(op, request, fakeAm(space.account()));
            }
            return nullptr;
        });

        const auto outcome = space.requestRemove(d, space.versionOfStored(d), DeleteOption::Recursive);
        QTRY_VERIFY(space.propfinds().contains(QStringLiteral("A/D/sub@1")));
        QCOMPARE(outcome->calls, 0);
        space.backend->setHostState(Vfs::HostState::Offline);
        QCOMPARE(outcome->calls, 1);
        QCOMPARE(outcome->error.code, ErrorCode::ServerUnreachable);
        QTest::qWait(100);
        QCOMPARE(outcome->calls, 1);
        QVERIFY(space.writes().isEmpty());
        QVERIFY(space.remote().find(QStringLiteral("A/D")));
        QVERIFY(space.store.item(d));
    }

    /// A re-import on a server without checksums: equal size and mtime are the same file (classic discovery's rule).
    void testReimportWithoutServerChecksum_data()
    {
        QTest::addColumn<bool>("sameMtime");
        QTest::addRow("same size and mtime: adopted") << true;
        QTest::addRow("other mtime: conflict copy") << false;
    }

    void testReimportWithoutServerChecksum()
    {
        QFETCH(bool, sameMtime);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        const QString a = space.idOf(QStringLiteral("A"));
        const FileInfo *a1 = space.remote().find(QStringLiteral("A/a1"));
        QVERIFY(a1->checksums.isEmpty());
        const qint64 mtime = sameMtime ? a1->lastModifiedInSecondsUTC() : a1->lastModifiedInSecondsUTC() + 60;
        space.requests.clear();

        const int fd = space.newSource(QByteArray(4, 'W'));
        const auto outcome = space.create(Space::newItem(a, QStringLiteral("a1"), false, mtime), fd, CreateOption::MayAlreadyExist);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(outcome->fdClosedAtCompletion);
        QCOMPARE(outcome->item.id, space.idOf(QStringLiteral("A/a1")));
        if (sameMtime) {
            QVERIFY(!outcome->shouldFetchContent);
            QVERIFY(space.writes().isEmpty());
        } else {
            QVERIFY(outcome->shouldFetchContent);
            QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/") + ConflictPolicy::conflictFileName(QStringLiteral("a1"), mtime)}));
        }
        QVERIFY(space.duplicateNames().isEmpty());
    }

    void testLeavingOnlineEndsWritesInFlight_data()
    {
        QTest::addColumn<Vfs::HostState>("state");
        QTest::addColumn<ErrorCode>("code");
        QTest::addRow("offline") << Vfs::HostState::Offline << ErrorCode::ServerUnreachable;
        QTest::addRow("paused") << Vfs::HostState::Paused << ErrorCode::ServerUnreachable;
        QTest::addRow("signed out") << Vfs::HostState::SignedOut << ErrorCode::NotAuthenticated;
    }

    void testLeavingOnlineEndsWritesInFlight()
    {
        QFETCH(Vfs::HostState, state);
        QFETCH(ErrorCode, code);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const QString a2 = space.idOf(QStringLiteral("A/a2"));
        // every write hangs, and a listing
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            const auto verb = request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray();
            if (verb != "PROPFIND" || getFilePathFromUrl(request.url()) == QStringLiteral("B")) {
                return new FakeHangingReply(op, request, fakeAm(space.account()));
            }
            return nullptr;
        });

        const int fd1 = space.newSource("upload");
        const auto upload = space.requestCreate(Space::newItem(a, QStringLiteral("new.txt")), fd1);
        const auto mkcol = space.requestCreate(Space::newItem(a, QStringLiteral("dir"), true), -1);
        Item renamed = space.stored(a1);
        renamed.name = QStringLiteral("renamed");
        const auto move = space.requestModify(renamed, space.versionOfStored(a1), ItemField::Filename, -1);
        const auto remove = space.requestRemove(a2, space.versionOfStored(a2));
        const auto listing = space.requestPage(space.idOf(QStringLiteral("B")));
        QTRY_COMPARE(space.writes().size(), 4);
        QCOMPARE(space.propfinds().filter(QStringLiteral("B@1")).size(), 1);
        for (const auto &outcome : {upload, mkcol, move}) {
            QCOMPARE(outcome->calls, 0);
        }

        space.backend->setHostState(state);
        for (const auto &outcome : {upload, mkcol, move}) {
            QCOMPARE(outcome->calls, 1);
            QCOMPARE(outcome->error.code, code);
            QVERIFY(outcome->fdClosedAtCompletion);
        }
        QCOMPARE(remove->calls, 1);
        QCOMPARE(remove->error.code, code);
        QCOMPARE(listing->calls, 1);
        QCOMPARE(listing->error.code, code);
        // and nothing more afterwards
        QTest::qWait(50);
        for (const auto &outcome : {upload, mkcol, move}) {
            QCOMPARE(outcome->calls, 1);
        }
        QCOMPARE(remove->calls, 1);
        QCOMPARE(space.store.item(a1)->name, QStringLiteral("a1"));
        QVERIFY(space.store.item(a2));
    }

    void testStopAndCancelEndWritesInFlight()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() != "PROPFIND") {
                return new FakeHangingReply(op, request, fakeAm(space.account()));
            }
            return nullptr;
        });

        // cancelling the transfer of a create (its PUT) and of a modify (its MOVE)
        const int fd1 = space.newSource("upload");
        const auto upload = space.requestCreate(Space::newItem(a, QStringLiteral("new.txt")), fd1, 0, QStringLiteral("t-upload"));
        Item renamed = space.stored(a1);
        renamed.name = QStringLiteral("renamed");
        const auto move = space.requestModify(renamed, space.versionOfStored(a1), ItemField::Filename, -1, 0, QStringLiteral("t-move"));
        QTRY_COMPARE(space.writes().size(), 2);
        space.backend->cancelTransfer(QStringLiteral("other"));
        QCOMPARE(upload->calls, 0);
        space.backend->cancelTransfer(QStringLiteral("t-upload"));
        QCOMPARE(upload->calls, 1);
        QCOMPARE(upload->error.code, ErrorCode::Cancelled);
        QVERIFY(upload->fdClosedAtCompletion);
        QCOMPARE(move->calls, 0);
        space.backend->cancelTransfer(QStringLiteral("t-move"));
        QCOMPARE(move->calls, 1);
        QCOMPARE(move->error.code, ErrorCode::Cancelled);

        // stop() answers the rest once
        const int fd2 = space.newSource("upload");
        const auto pendingUpload = space.requestCreate(Space::newItem(a, QStringLiteral("other.txt")), fd2);
        const auto pendingMkcol = space.requestCreate(Space::newItem(a, QStringLiteral("dir"), true), -1);
        const auto pendingDelete = space.requestRemove(a1, space.versionOfStored(a1));
        QTRY_COMPARE(space.writes().size(), 5);
        space.backend->stop();
        for (const auto &outcome : {pendingUpload, pendingMkcol}) {
            QCOMPARE(outcome->calls, 1);
            QCOMPARE(outcome->error.code, ErrorCode::ServerUnreachable);
            QVERIFY(outcome->fdClosedAtCompletion);
        }
        QCOMPARE(pendingDelete->calls, 1);
        QCOMPARE(pendingDelete->error.code, ErrorCode::ServerUnreachable);
        space.backend.reset();
        QCOMPARE(pendingUpload->calls, 1);
        QCOMPARE(pendingDelete->calls, 1);
    }

    /// Writes followed by a scan: our own changes come back as nothing (plan §4.5, last paragraph).
    void testWritesThenScanHaveNoChangeEvents()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("B"))).size(), 2);
        QVERIFY(space.scan());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString b = space.idOf(QStringLiteral("B"));

        QVERIFY(!space.create(Space::newItem(a, QStringLiteral("dir"), true), -1)->error);
        QVERIFY(!space.create(Space::newItem(a, QStringLiteral("f.txt")), space.newSource("ffff"))->error);
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        QVERIFY(!space.modify(space.stored(a1), space.versionOfStored(a1), ItemField::Contents, space.newSource("edited"))->error);
        Item moved = space.stored(a1);
        moved.parentId = b;
        QVERIFY(!space.modify(moved, space.versionOfStored(a1), ItemField::ParentItemIdentifier, -1)->error);
        const QString b1 = space.idOf(QStringLiteral("B/b1"));
        QVERIFY(!space.remove(b1, space.versionOfStored(b1))->error);
        QVERIFY(space.duplicateNames().isEmpty());

        const QByteArray anchor = space.store.currentAnchor();
        const int signalled = space.workingSetSignals();
        QVERIFY(space.scan());
        QVERIFY2(!space.scans.last(), qPrintable(space.scans.last().message));
        const auto batch = space.store.changesSince(anchor, 100);
        QVERIFY(!batch.expired);
        QVERIFY(batch.updated.isEmpty());
        QVERIFY(batch.deletedIds.isEmpty());
        QCOMPARE(space.workingSetSignals(), signalled);
        // and the store is the server's
        QCOMPARE(*space.store.relativePath(a1), QStringLiteral("B/a1"));
        QVERIFY(!space.store.item(b1));
        QVERIFY(space.child(a, QStringLiteral("f.txt")));
        QVERIFY(space.duplicateNames().isEmpty());
    }

    /// An enumeration of a folder in flight while a write lands in it: the listing doesn't undo the write.
    void testListingInFlightKeepsAWrite()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        // the listing of A answers late, with the server as it was before the create
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "PROPFIND" && request.rawHeader("Depth") == "1"
                && getFilePathFromUrl(request.url()) == QStringLiteral("A")) {
                return delayedPropfind(fakeAm(space.account()), op, request, 300ms);
            }
            return nullptr;
        });
        const auto listing = space.requestPage(a);
        QTRY_COMPARE(space.propfinds().size(), 1);
        const auto created = space.create(Space::newItem(a, QStringLiteral("new.txt")), space.newSource("new"));
        QVERIFY2(!created->error, qPrintable(created->error.message));
        QTRY_COMPARE(listing->calls, 1);
        QVERIFY(!listing->error);
        // still there, and listed
        QVERIFY(space.store.item(created->item.id));
        QVERIFY(namesOf(listing->items).contains(QStringLiteral("new.txt")));
    }

    void testStopAnswersEveryPendingRequestOnce()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        space.remote().setContents(QStringLiteral("A/a2"), 9_B);
        // the listing of A, the GET of a1 and the follow-up listing of a2 hang
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            const QString path = getFilePathFromUrl(request.url());
            if (path == QStringLiteral("A") || path == QStringLiteral("A/a1")
                || (path == QStringLiteral("A/a2") && op != QNetworkAccessManager::GetOperation)) {
                return new FakeHangingReply(op, request, fakeAm(space.account()));
            }
            return nullptr;
        });
        // a scan in flight too: the root listing hangs as well
        space.remote().insert(QStringLiteral("new"), 1_B);

        const auto listing = space.requestPage(space.idOf(QStringLiteral("A")));
        const auto [fd1, path1] = space.newDestination();
        const auto download = space.requestFetch(space.idOf(QStringLiteral("A/a1")), fd1, QStringLiteral("t1"));
        const auto [fd2, path2] = space.newDestination();
        const auto followUp = space.requestFetch(space.idOf(QStringLiteral("A/a2")), fd2, QStringLiteral("t2"));
        QTRY_COMPARE(space.requests.size(), 4);
        QCOMPARE(listing->calls, 0);
        QCOMPARE(download->calls, 0);
        QCOMPARE(followUp->calls, 0);
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return new FakeHangingReply(op, request, fakeAm(space.account()));
        });
        space.backend->requestScan();
        QTRY_COMPARE(space.requests.size(), 1);
        const auto scans = space.scans.size();
        const auto states = space.states.size();
        const auto calls = space.host.calls().size();

        space.backend->stop();
        for (const auto &outcome : {listing}) {
            QCOMPARE(outcome->calls, 1);
            QCOMPARE(outcome->error.code, ErrorCode::ServerUnreachable);
        }
        for (const auto &outcome : {download, followUp}) {
            QCOMPARE(outcome->calls, 1);
            QCOMPARE(outcome->error.code, ErrorCode::ServerUnreachable);
            QVERIFY(outcome->fdClosedAtCompletion);
        }

        // idempotent; nothing more afterwards
        space.backend->stop();
        space.backend->requestScan();
        QTest::qWait(100);
        QCOMPARE(listing->calls, 1);
        QCOMPARE(download->calls, 1);
        QCOMPARE(followUp->calls, 1);
        QCOMPARE(space.scans.size(), scans);
        QCOMPARE(space.states.size(), states);
        QCOMPARE(space.host.calls().size(), calls);
        QCOMPARE(space.requests.size(), 1);

        // new requests after stop fail at once
        const auto late = space.item(space.idOf({}));
        QCOMPARE(late->calls, 1);
        QCOMPARE(late->error.code, ErrorCode::ServerUnreachable);
        const auto [fd3, path3] = space.newDestination();
        const auto lateFetch = space.requestFetch(space.idOf(QStringLiteral("A/a1")), fd3);
        QCOMPARE(lateFetch->calls, 1);
        QCOMPARE(lateFetch->error.code, ErrorCode::ServerUnreachable);
        QVERIFY(lateFetch->fdClosedAtCompletion);

        space.backend.reset();
        QCOMPARE(listing->calls, 1);
    }

    void testDestructionAnswersPendingRequests()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return new FakeHangingReply(op, request, fakeAm(space.account()));
        });
        auto outcome = std::make_shared<ItemOutcome>();
        space.backend->start([outcome](const Error &error, const Item &) {
            ++outcome->calls;
            outcome->error = error;
        });
        QTRY_COMPARE(space.requests.size(), 1);
        space.backend.reset();
        QCOMPARE(outcome->calls, 1);
        QCOMPARE(outcome->error.code, ErrorCode::ServerUnreachable);
    }

    void testScanSignalsAndStates()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        // the first scan records last_root_etag
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        QCOMPARE(space.store.space(spaceId)->lastRootEtag, QString::fromUtf8(space.remote().etag));
        space.states.clear();
        int signalled = space.workingSetSignals();

        // a remote change: Busy, then Idle; the working set is told
        space.remote().insert(QStringLiteral("new"), 1_B);
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        QCOMPARE(space.states.size(), 2);
        QCOMPARE(space.states.at(0).first, Vfs::BackendState::Busy);
        QCOMPARE(space.states.at(1).first, Vfs::BackendState::Idle);
        QCOMPARE(space.workingSetSignals(), signalled + 1);
        QVERIFY(space.store.childByName(space.idOf({}), QStringLiteral("new")));

        // unchanged: one PROPFIND, no state change, no signal
        space.requests.clear();
        signalled = space.workingSetSignals();
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        QCOMPARE(space.propfinds(), QStringList({QStringLiteral("@1")}));
        QCOMPARE(space.states.size(), 2);
        QCOMPARE(space.workingSetSignals(), signalled);

        // unreachable: Offline with a message; last_root_etag kept
        const QString lastRootEtag = space.store.space(spaceId)->lastRootEtag;
        space.remote().insert(QStringLiteral("newer"), 1_B);
        fakeAm(space.account())->errorPaths().insert(QString(), 503);
        QVERIFY(space.scan());
        QCOMPARE(space.scans.last().code, ErrorCode::ServerUnreachable);
        QCOMPARE(space.states.last().first, Vfs::BackendState::Offline);
        QVERIFY(!space.states.last().second.isEmpty());
        QCOMPARE(space.store.space(spaceId)->lastRootEtag, lastRootEtag);

        // 401: scanFinished(NotAuthenticated), Offline as for a failed start (DomainController), not Error
        fakeAm(space.account())->errorPaths().insert(QString(), 401);
        QVERIFY(space.scan());
        QCOMPARE(space.scans.last().code, ErrorCode::NotAuthenticated);
        QCOMPARE(space.states.last().first, Vfs::BackendState::Offline);

        // recovered
        fakeAm(space.account())->errorPaths().clear();
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        QCOMPARE(space.states.last().first, Vfs::BackendState::Idle);
        QCOMPARE(space.store.space(spaceId)->lastRootEtag, QString::fromUtf8(space.remote().etag));
    }

    void testFailedPassIsRetriedWithBackoff()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("C"))).size(), 2);
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        QVERIFY(!space.backend->isRetryScheduled());
        space.backend->setRetryBackoff(50ms, 200ms);

        QElapsedTimer clock;
        clock.start();
        QList<qint64> finishedAt;
        QObject::connect(space.backend.get(), &SpaceService::scanFinished, [&] { finishedAt.append(clock.elapsed()); });

        // a quiet Space: one change trigger, and the changed folder answers 503 for a while
        const QString a2 = space.idOf(QStringLiteral("A/a2"));
        space.remote().remove(QStringLiteral("A/a2"));
        space.remote().setContents(QStringLiteral("C/c1"), 7_B);
        fakeAm(space.account())->errorPaths().insert(QStringLiteral("C"), 503);
        space.backend->requestScan();

        // retried without any further trigger, with growing delays: 50, 100, 200, 200 ms
        QTRY_VERIFY_WITH_TIMEOUT(finishedAt.size() >= 5, 10000);
        for (qsizetype i = 0; i < finishedAt.size(); ++i) {
            QCOMPARE(space.scans.at(space.scans.size() - finishedAt.size() + i).code, ErrorCode::ServerUnreachable);
        }
        const QList<qint64> minimumGaps{45, 90, 180, 180};
        for (qsizetype i = 0; i < minimumGaps.size(); ++i) {
            QVERIFY2(finishedAt.at(i + 1) - finishedAt.at(i) >= minimumGaps.at(i), qPrintable(QString::number(finishedAt.at(i + 1) - finishedAt.at(i))));
        }
        // the retries reach the escalation: the deletion elsewhere is delivered
        QVERIFY(!space.store.item(a2));
        QVERIFY(space.backend->isRetryScheduled());

        // recovered: the next retry completes, and nothing more is scheduled
        fakeAm(space.account())->errorPaths().clear();
        QTRY_VERIFY_WITH_TIMEOUT(!space.scans.last(), 5000);
        QCOMPARE(space.store.item(space.idOf(QStringLiteral("C/c1")))->size, 7);
        QCOMPARE(space.store.space(spaceId)->lastRootEtag, QString::fromUtf8(space.remote().etag));
        QVERIFY(!space.backend->isRetryScheduled());
        const auto scans = space.scans.size();
        QTest::qWait(400);
        QCOMPARE(space.scans.size(), scans);
    }

    void testRetryCoalescesAndStopCancelsIt()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        space.backend->setRetryBackoff(10s, 10s);

        space.remote().insert(QStringLiteral("new"), 1_B);
        fakeAm(space.account())->errorPaths().insert(QString(), 503);
        QVERIFY(space.scan());
        QCOMPARE(space.scans.last().code, ErrorCode::ServerUnreachable);
        QVERIFY(space.backend->isRetryScheduled());

        // a real trigger runs at once, not after the backoff; its failure schedules the next retry
        QElapsedTimer clock;
        clock.start();
        QVERIFY(space.scan());
        QVERIFY(clock.elapsed() < 5000);
        QVERIFY(space.backend->isRetryScheduled());

        // ... and its success cancels it
        fakeAm(space.account())->errorPaths().clear();
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        QVERIFY(!space.backend->isRetryScheduled());

        // stop() cancels a scheduled retry
        space.remote().insert(QStringLiteral("newer"), 1_B);
        fakeAm(space.account())->errorPaths().insert(QString(), 503);
        QVERIFY(space.scan());
        QVERIFY(space.backend->isRetryScheduled());
        space.backend->stop();
        QVERIFY(!space.backend->isRetryScheduled());
    }

    void testNotAuthenticatedIsNotRetried()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        space.backend->setRetryBackoff(20ms, 20ms);
        fakeAm(space.account())->errorPaths().insert(QString(), 401);
        QVERIFY(space.scan());
        QCOMPARE(space.scans.last().code, ErrorCode::NotAuthenticated);
        QVERIFY(!space.backend->isRetryScheduled());
        const auto scans = space.scans.size();
        QTest::qWait(100);
        QCOMPARE(space.scans.size(), scans);
    }

    void testQueuedFollowUpScanRunsOnce()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        space.requests.clear();

        space.backend->requestScan();
        space.backend->requestScan();
        space.backend->requestScan();
        space.backend->requestScan();
        QTRY_COMPARE(space.scans.size(), 2);
        QTest::qWait(100);
        QCOMPARE(space.scans.size(), 2);
        QCOMPARE(space.propfinds(), QStringList({QStringLiteral("@1"), QStringLiteral("@1")}));
    }

    void testScanWaitsForStart()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        space.backend->requestScan();
        QTest::qWait(50);
        QVERIFY(space.requests.isEmpty());
        QVERIFY(!space.start()->error);
        QTRY_COMPARE(space.scans.size(), 1);
        QVERIFY(!space.scans.last());
        QCOMPARE(space.propfinds(), QStringList({QStringLiteral("@0"), QStringLiteral("@1")}));
    }

    void testHostState()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        space.requests.clear();

        for (const auto [state, code] : {std::pair{Vfs::HostState::Offline, ErrorCode::ServerUnreachable},
                 std::pair{Vfs::HostState::Paused, ErrorCode::ServerUnreachable}, std::pair{Vfs::HostState::SignedOut, ErrorCode::NotAuthenticated}}) {
            space.backend->setHostState(state);
            QCOMPARE(space.item(space.idOf(QStringLiteral("A")))->error.code, code);
            const auto page = space.requestPage(space.idOf(QStringLiteral("A")));
            QCOMPARE(page->calls, 1);
            QCOMPARE(page->error.code, code);
            const auto [fd, path] = space.newDestination();
            const auto fetch = space.requestFetch(space.idOf(QStringLiteral("A/a1")), fd);
            QCOMPARE(fetch->calls, 1);
            QCOMPARE(fetch->error.code, code);
            QVERIFY(fetch->fdClosedAtCompletion);
            // scans wait
            space.backend->requestScan();
        }
        QTest::qWait(50);
        QVERIFY(space.requests.isEmpty());
        QVERIFY(space.scans.isEmpty());

        // back online: the queued scan runs, once
        space.backend->setHostState(Vfs::HostState::Online);
        QTRY_COMPARE(space.scans.size(), 1);
        QTest::qWait(50);
        QCOMPARE(space.scans.size(), 1);
        QVERIFY(!space.item(space.idOf(QStringLiteral("A")))->error);
    }

    void testSignOutEndsRunningTransfers()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return new FakeHangingReply(op, request, fakeAm(space.account()));
        });
        const auto [fd, path] = space.newDestination();
        const auto outcome = space.requestFetch(space.idOf(QStringLiteral("A/a1")), fd);
        QTRY_COMPARE(space.requests.size(), 1);
        space.backend->setHostState(Vfs::HostState::SignedOut);
        QCOMPARE(outcome->calls, 1);
        QCOMPARE(outcome->error.code, ErrorCode::NotAuthenticated);
        QVERIFY(outcome->fdClosedAtCompletion);
    }

    void testStopWithARetryPendingAnswersEveryRequestOnce()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        space.backend->setRetryBackoff(10s, 10s);

        // a failed pass: the retry is scheduled
        space.remote().insert(QStringLiteral("new"), 1_B);
        fakeAm(space.account())->errorPaths().insert(QString(), 503);
        QVERIFY(space.scan());
        QCOMPARE(space.scans.last().code, ErrorCode::ServerUnreachable);
        QVERIFY(space.backend->isRetryScheduled());

        // requests waiting for the network meanwhile
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            const QString path = getFilePathFromUrl(request.url());
            if (path == QStringLiteral("A") || path == QStringLiteral("A/a1")) {
                return new FakeHangingReply(op, request, fakeAm(space.account()));
            }
            return nullptr;
        });
        const auto listing = space.requestPage(space.idOf(QStringLiteral("A")));
        const auto [fd, path] = space.newDestination();
        const auto download = space.requestFetch(space.idOf(QStringLiteral("A/a1")), fd);
        QTRY_COMPARE(space.requests.size(), 2);
        const auto scans = space.scans.size();
        const auto states = space.states.size();
        const auto calls = space.host.calls().size();

        space.backend->stop();
        QCOMPARE(listing->calls, 1);
        QCOMPARE(listing->error.code, ErrorCode::ServerUnreachable);
        QCOMPARE(download->calls, 1);
        QCOMPARE(download->error.code, ErrorCode::ServerUnreachable);
        QVERIFY(download->fdClosedAtCompletion);
        QVERIFY(!space.backend->isRetryScheduled());

        // idempotent, and the destructor adds nothing
        space.backend->stop();
        space.backend.reset();
        QTest::qWait(50);
        QCOMPARE(listing->calls, 1);
        QCOMPARE(download->calls, 1);
        QCOMPARE(space.scans.size(), scans);
        QCOMPARE(space.states.size(), states);
        QCOMPARE(space.host.calls().size(), calls);
        QCOMPARE(space.requests.size(), 2);
    }

    void testStopDuringARetryPassSchedulesNoRetry()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        space.backend->setRetryBackoff(30ms, 30ms);

        space.remote().insert(QStringLiteral("new"), 1_B);
        fakeAm(space.account())->errorPaths().insert(QString(), 503);
        QVERIFY(space.scan());
        QVERIFY(space.backend->isRetryScheduled());
        // the retry pass is answered only after stop(); a listing hangs
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (getFilePathFromUrl(request.url()).isEmpty()) {
                return delayedPropfind(fakeAm(space.account()), op, request, 150ms);
            }
            return new FakeHangingReply(op, request, fakeAm(space.account()));
        });
        const auto listing = space.requestPage(space.idOf(QStringLiteral("A")));
        QTRY_COMPARE(space.requests.size(), 2);
        QVERIFY(!space.backend->isRetryScheduled());
        const auto scans = space.scans.size();
        const auto states = space.states.size();
        const auto calls = space.host.calls().size();

        space.backend->stop();
        QCOMPARE(listing->calls, 1);
        QCOMPARE(listing->error.code, ErrorCode::ServerUnreachable);
        // the aborted pass neither finishes nor fails into another retry, and writes nothing
        QVERIFY(!space.backend->isRetryScheduled());
        QVERIFY(!space.store.childByName(space.idOf({}), QStringLiteral("new")));
        QTest::qWait(300);
        QVERIFY(!space.store.childByName(space.idOf({}), QStringLiteral("new")));
        QCOMPARE(listing->calls, 1);
        QVERIFY(!space.backend->isRetryScheduled());
        QCOMPARE(space.scans.size(), scans);
        QCOMPARE(space.states.size(), states);
        QCOMPARE(space.host.calls().size(), calls);
        QCOMPARE(space.requests.size(), 2);
    }

    void testBackoffStartsOverAfterACompletePass()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        space.backend->setRetryBackoff(20ms, 5s);

        QElapsedTimer clock;
        clock.start();
        QList<qint64> finishedAt;
        QObject::connect(space.backend.get(), &SpaceService::scanFinished, [&] { finishedAt.append(clock.elapsed()); });
        space.remote().insert(QStringLiteral("new"), 1_B);
        fakeAm(space.account())->errorPaths().insert(QString(), 503);
        space.backend->requestScan();
        // 20, 40, 80, 160 ms: the next retry would be 320 ms away
        QTRY_VERIFY_WITH_TIMEOUT(finishedAt.size() >= 6, 10000);
        QVERIFY(space.backend->isRetryScheduled());

        // a complete pass: the delays start over
        fakeAm(space.account())->errorPaths().clear();
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        QVERIFY(!space.backend->isRetryScheduled());
        space.remote().insert(QStringLiteral("newer"), 1_B);
        fakeAm(space.account())->errorPaths().insert(QString(), 503);
        QVERIFY(space.scan());
        QVERIFY(space.backend->isRetryScheduled());
        const qint64 failedAt = clock.elapsed();
        const auto scans = space.scans.size();
        QTRY_VERIFY_WITH_TIMEOUT(space.scans.size() > scans, 5000);
        // the first delay (20 ms), not the doubled one after six failures (640 ms)
        QVERIFY2(clock.elapsed() - failedAt < 300, qPrintable(QString::number(clock.elapsed() - failedAt)));
        space.backend->stop();
    }

    /** Edits on the server, each downloaded at once: the scan that follows finds the store current and delivers nothing for them.
     * Other edits that nobody downloaded are delivered, each once, and after structural changes the store follows the server.
     */
    void testModelBasedDownloadThenScan_data()
    {
        QTest::addColumn<quint32>("seed");
        for (quint32 seed = 1; seed <= 4; ++seed) {
            QTest::addRow("seed-%u", seed) << seed;
        }
    }

    void testModelBasedDownloadThenScan()
    {
        QFETCH(quint32, seed);
        QRandomGenerator rng(seed);
        const auto context = [&](int round) { return QStringLiteral("seed %1, round %2: ").arg(seed).arg(round); };

        FileInfo remote;
        for (const char *dir : {"A", "B", "C", "A/x", "A/y"}) {
            remote.mkdir(QString::fromLatin1(dir));
        }
        for (const char *file : {"r1", "A/a1", "A/a2", "A/x/x1", "A/y/y1", "B/b1", "B/b2", "C/c1"}) {
            remote.insert(QString::fromLatin1(file), static_cast<quint64>(1 + rng.bounded(30)));
        }
        Space space(remote);
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        // like Finder, open the root and most folders
        QVERIFY(!space.enumerateAll(space.idOf({})).isEmpty());
        for (const char *dir : {"A", "B", "C", "A/x", "A/y"}) {
            if (rng.bounded(100) < 80) {
                space.enumerateAll(space.idOf(QString::fromLatin1(dir)));
            }
        }
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());

        // the live files of the store, by path
        const auto storedFiles = [&]() {
            QMap<QString, QString> files;
            for (const auto &row : space.store.workingSet({}, -1)) {
                const auto path = space.store.relativePath(row.id);
                if (!row.isDir && path) {
                    files.insert(*path, row.id);
                }
            }
            return files;
        };
        // a file with the id the store has at its path on the server
        const auto onServer = [&](const QString &path, const QString &id) {
            const FileInfo *info = space.remote().find(path);
            return info && !info->isDir && QString::fromUtf8(info->fileId) == id;
        };

        for (int round = 1; round <= 6; ++round) {
            // structural changes first, followed by a scan: the store follows
            const auto names = QStringList{QStringLiteral("n1"), QStringLiteral("n2"), QStringLiteral("n3")};
            const auto dirs = QStringList{QString(), QStringLiteral("A"), QStringLiteral("B"), QStringLiteral("C"), QStringLiteral("A/x")};
            for (int i = rng.bounded(3); i > 0; --i) {
                const auto files = storedFiles();
                const auto paths = files.keys();
                switch (rng.bounded(4)) {
                case 0: {
                    const QString dir = dirs.at(rng.bounded(dirs.size()));
                    const QString path = dir.isEmpty() ? names.at(rng.bounded(names.size())) : dir + QLatin1Char('/') + names.at(rng.bounded(names.size()));
                    if (!space.remote().find(path)) {
                        space.remote().insert(path, static_cast<quint64>(1 + rng.bounded(30)));
                    }
                    break;
                }
                case 1: {
                    const QString path = paths.isEmpty() ? QString() : paths.at(rng.bounded(paths.size()));
                    if (!path.isEmpty() && onServer(path, files.value(path))) {
                        space.remote().remove(path);
                    }
                    break;
                }
                case 2: {
                    const QString path = paths.isEmpty() ? QString() : paths.at(rng.bounded(paths.size()));
                    const QString target = QStringLiteral("B/m%1").arg(rng.bounded(1000));
                    if (!path.isEmpty() && onServer(path, files.value(path)) && !space.remote().find(target)) {
                        space.remote().rename(path, target);
                    }
                    break;
                }
                default:
                    break;
                }
            }
            QVERIFY(space.scan());
            QVERIFY2(!space.scans.last(), qPrintable(context(round) + space.scans.last().message));

            // edits that are downloaded at once, and edits that are not
            const auto files = storedFiles();
            QStringList downloaded;
            QStringList edited;
            for (auto it = files.cbegin(); it != files.cend(); ++it) {
                if (!onServer(it.key(), it.value())) {
                    continue;
                }
                const int roll = rng.bounded(100);
                if (roll < 30) {
                    space.remote().setContents(it.key(), static_cast<quint64>(31 + rng.bounded(30)), char('a' + rng.bounded(26)));
                    const auto [fd, path] = space.newDestination();
                    const auto outcome = space.fetch(it.value(), fd);
                    QVERIFY2(!outcome->error, qPrintable(context(round) + outcome->error.message));
                    QCOMPARE(outcome->item.size, static_cast<qint64>(space.remote().find(it.key())->contentSize));
                    downloaded.append(it.value());
                } else if (roll < 45) {
                    space.remote().setContents(it.key(), static_cast<quint64>(61 + rng.bounded(30)), char('a' + rng.bounded(26)));
                    edited.append(it.value());
                }
            }
            const QByteArray anchor = space.store.currentAnchor();
            const int signalled = space.workingSetSignals();
            QVERIFY(space.scan());
            QVERIFY2(!space.scans.last(), qPrintable(context(round) + space.scans.last().message));
            const auto batch = space.store.changesSince(anchor, 1000);
            QVERIFY(!batch.expired);
            QVERIFY2(batch.deletedIds.isEmpty(), qPrintable(context(round) + QStringLiteral("deletes after downloads")));
            QStringList updated;
            for (const auto &row : batch.updated) {
                updated.append(row.id);
            }
            updated.sort();
            edited.sort();
            // exactly the edits nobody downloaded, none of the downloaded files
            QCOMPARE(updated, edited);
            for (const auto &id : std::as_const(downloaded)) {
                QVERIFY2(!updated.contains(id), qPrintable(context(round) + QStringLiteral("downloaded file reported again")));
            }
            if (edited.isEmpty()) {
                QCOMPARE(space.workingSetSignals(), signalled);
            }
            // every stored file is the server's
            for (const auto &row : space.store.workingSet({}, -1)) {
                const auto path = space.store.relativePath(row.id);
                const FileInfo *info = (path && !row.isDir) ? space.remote().find(*path) : nullptr;
                if (!row.isDir) {
                    QVERIFY2(info, qPrintable(context(round) + QStringLiteral("stored file %1 is not on the server").arg(row.name)));
                    QCOMPARE(row.etag, QString::fromUtf8(info->etag));
                    QCOMPARE(row.size, static_cast<qint64>(info->contentSize));
                }
            }
        }
    }

    // ---- what the write model found, and the servers whose answers the backend relies on (W4-A test review) ----

    /** The recursive delete of a folder the system never opened (W5-A, lifting the Wave 4 rule that rejected it): the system was
     * given nothing of what is in it, so what the server has there goes with it, as in the classic client. The backend walks it
     * (the etag a scan stores for it says nothing of what is in it) within the same limits; a folder that is listed, or that the
     * system holds (materialised), still keeps alive what nobody delivered. (The Wave 4 version of this test was
     * testRecursiveDeleteOfAnUnlistedFolderKeepsWhatNobodyDelivered.)
     */
    void testRecursiveDeleteOfANeverOpenedFolder()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        const QString a = space.idOf(QStringLiteral("A"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        // A is stored and was never listed
        QVERIFY(space.store.item(a)->childrenEtag.isNull());
        const ItemVersion base = space.versionOfStored(a);

        space.remote().insert(QStringLiteral("A/theirs"), 3_B);
        space.remote().mkdir(QStringLiteral("A/sub"));
        space.remote().insert(QStringLiteral("A/sub/deep"), 3_B);
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        QVERIFY(!space.store.childByName(a, QStringLiteral("theirs")));

        // listed inside the delete, every folder of it, and deleted with what is in it
        space.requests.clear();
        const auto outcome = space.remove(a, base, DeleteOption::Recursive);
        QCOMPARE(outcome->calls, 1);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QCOMPARE(space.propfinds(), QStringList({QStringLiteral("A@0"), QStringLiteral("A@1"), QStringLiteral("A/sub@1")}));
        QCOMPARE(space.writes(), QStringList({QStringLiteral("DELETE A")}));
        // conditional on the folder as walked
        QVERIFY(!space.lastRequest("DELETE")->ifMatch.isEmpty());
        QVERIFY(!space.remote().find(QStringLiteral("A")));
        QVERIFY(!space.store.item(a));
        QVERIFY(!space.store.item(a1));

        // beyond the limits: rejected, nothing deleted
        const QString b = space.idOf(QStringLiteral("B"));
        QVERIFY(space.store.item(b)->childrenEtag.isNull());
        space.backend->setDeleteWalkLimits(SpaceBackend::DefaultMaxDeleteWalkFolders, 1);
        space.requests.clear();
        const auto tooMany = space.remove(b, space.versionOfStored(b), DeleteOption::Recursive);
        QCOMPARE(tooMany->error.code, ErrorCode::DeletionRejected);
        QVERIFY(space.writes().isEmpty());
        QVERIFY(space.remote().find(QStringLiteral("B/b1")));
        space.backend->setDeleteWalkLimits(1, SpaceBackend::DefaultMaxDeleteWalkEntries);
        space.remote().mkdir(QStringLiteral("B/sub"));
        const auto tooDeep = space.remove(b, space.versionOfStored(b), DeleteOption::Recursive);
        QCOMPARE(tooDeep->error.code, ErrorCode::DeletionRejected);
        QVERIFY(space.writes().isEmpty());
        space.backend->setDeleteWalkLimits(SpaceBackend::DefaultMaxDeleteWalkFolders, SpaceBackend::DefaultMaxDeleteWalkEntries);

        // a folder the system holds (materialised) was opened: what nobody delivered keeps it alive
        const QString c = space.idOf(QStringLiteral("C"));
        QVERIFY(space.store.setMaterialized({c}));
        space.remote().insert(QStringLiteral("C/theirs"), 3_B);
        space.requests.clear();
        const auto held = space.remove(c, space.versionOfStored(c), DeleteOption::Recursive);
        QCOMPARE(held->error.code, ErrorCode::DeletionRejected);
        QVERIFY(space.writes().isEmpty());
        QVERIFY(space.remote().find(QStringLiteral("C/theirs")));

        // a listed folder whose subfolder nobody listed: what is in that subfolder goes, what is new in the listed one doesn't
        const QString s = space.idOf(QStringLiteral("S"));
        QVERIFY(!space.enumerateAll(s).isEmpty());
        space.remote().mkdir(QStringLiteral("S/sub"));
        space.remote().insert(QStringLiteral("S/sub/deep"), 3_B);
        QVERIFY(!space.enumerateAll(s).isEmpty());
        QVERIFY(space.store.item(space.idOf(QStringLiteral("S/sub")))->childrenEtag.isNull());
        space.remote().insert(QStringLiteral("S/sub/deeper"), 3_B);
        space.requests.clear();
        const auto nested = space.remove(s, space.versionOfStored(s), DeleteOption::Recursive);
        QVERIFY2(!nested->error, qPrintable(nested->error.message));
        QVERIFY(!space.remote().find(QStringLiteral("S")));

        space.remote().mkdir(QStringLiteral("C2"));
        QVERIFY(space.scan());
        const QString c2 = space.idOf(QStringLiteral("C2"));
        QVERIFY(!space.enumerateAll(space.idOf({})).isEmpty());
        QVERIFY(space.enumerateAll(c2).isEmpty());
        // listed (empty), then something new in it: the folder was opened, so it keeps that alive
        space.remote().insert(QStringLiteral("C2/theirs"), 3_B);
        const auto listed = space.remove(c2, space.versionOfStored(c2), DeleteOption::Recursive);
        QCOMPARE(listed->error.code, ErrorCode::DeletionRejected);
        QVERIFY(space.remote().find(QStringLiteral("C2/theirs")));
    }

    /** A file another user creates between createItem's look and its PUT is not overwritten: the PUT carries If-None-Match: *,
     * and the 412 makes it a name collision, resolved by a conflict name. (Found by testModelBasedWrites as
     * known-unconditional-put-overwrote; fixed.)
     */
    void testCreateNeverOverwritesAFileCreatedBetweenTheLookAndThePut()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        bool injected = false;
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (!injected && op == QNetworkAccessManager::PutOperation && getFilePathFromUrl(request.url()) == QStringLiteral("A/new")) {
                injected = true;
                space.remote().insert(QStringLiteral("A/new"), 5_B, 'T');
            }
            return nullptr;
        });
        const int fd = space.newSource("OURS!");
        const auto outcome = space.create(Space::newItem(a, QStringLiteral("new")), fd);
        QVERIFY(injected);
        QVERIFY(outcome->fdClosedAtCompletion);
        const Request *put = space.lastRequest("PUT");
        QVERIFY(put);
        QVERIFY(put->ifMatch.isEmpty());
        QCOMPARE(put->ifNoneMatch, QByteArrayLiteral("*"));
        // the other user's file stays; ours takes a conflict name (ruling 6a)
        QCOMPARE(space.remote().find(QStringLiteral("A/new"))->contentChar, 'T');
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(outcome->item.name.startsWith(QStringLiteral("new (conflicted copy ")));
        QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/new"), QStringLiteral("PUT A/") + outcome->item.name}));
        QCOMPARE(space.remote().find(QStringLiteral("A/") + outcome->item.name)->contentChar, 'O');
        QCOMPARE(outcome->item.id, space.idOf(QStringLiteral("A/") + outcome->item.name));
        QTRY_VERIFY(space.store.item(space.idOf(QStringLiteral("A/new"))));
    }

    /// The re-creation of a file deleted remotely while edited never overwrites a file that took its name meanwhile: it becomes a conflict copy.
    void testRecreationNeverOverwritesAFileCreatedMeanwhile()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const ItemVersion base = space.versionOfStored(a1);
        space.remote().remove(QStringLiteral("A/a1"));
        int puts = 0;
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (op == QNetworkAccessManager::PutOperation && getFilePathFromUrl(request.url()) == QStringLiteral("A/a1") && ++puts == 2) {
                // between the backend's look at the path and its re-creation
                space.remote().insert(QStringLiteral("A/a1"), 5_B, 'T');
            }
            return nullptr;
        });

        Item item = space.stored(a1);
        item.mtime = 1700000007;
        const int fd = space.newSource(QByteArray(6, 'E'));
        const auto outcome = space.modify(item, base, ItemField::Contents, fd);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(outcome->fdClosedAtCompletion);
        const QString copyName = ConflictPolicy::conflictFileName(QStringLiteral("a1"), 1700000007);
        QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/a1"), QStringLiteral("PUT A/a1"), QStringLiteral("PUT A/") + copyName}));
        // the re-creation was conditional, and refused
        QCOMPARE(space.remote().find(QStringLiteral("A/a1"))->contentChar, 'T');
        QCOMPARE(space.remote().find(QStringLiteral("A/") + copyName)->contentChar, 'E');
        // the other user's file is the reply, merged into by the system
        QCOMPARE(outcome->item.id, space.idOf(QStringLiteral("A/a1")));
        QVERIFY(outcome->item.id != a1);
        QVERIFY(outcome->shouldFetchContent);
        QVERIFY(space.duplicateNames().isEmpty());
    }

    /// A conflict copy whose name is taken (another copy of the same second) goes to the next name, never over it.
    void testConflictCopyNeverOverwritesAnotherCopy()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const ItemVersion base = space.versionOfStored(a1);
        space.remote().setContents(QStringLiteral("A/a1"), 7_B, 'R');
        const QString copyName = ConflictPolicy::conflictFileName(QStringLiteral("a1"), 1700000006);
        space.remote().insert(QStringLiteral("A/") + copyName, 2_B, 'C');
        space.requests.clear();

        Item item = space.stored(a1);
        item.mtime = 1700000006;
        const int fd = space.newSource(QByteArray(6, 'E'));
        const auto outcome = space.modify(item, base, ItemField::Contents, fd);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(outcome->shouldFetchContent);
        // the taken name is looked at, not written to
        QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/a1"), QStringLiteral("PUT A/") + copyName + QStringLiteral(" (2)")}));
        QVERIFY(space.propfinds().contains(QStringLiteral("A/") + copyName + QStringLiteral("@0")));
        // the earlier copy is untouched, ours is next to it
        QCOMPARE(space.remote().find(QStringLiteral("A/") + copyName)->contentChar, 'C');
        QCOMPARE(space.remote().find(QStringLiteral("A/") + copyName + QStringLiteral(" (2)"))->contentChar, 'E');
        QCOMPARE(space.remote().find(QStringLiteral("A/a1"))->contentChar, 'R');
        QVERIFY(space.duplicateNames().isEmpty());
    }

    /// The error of a rejected deletion is the folder as the store has it now, not as it was when the delete started.
    void testDeletionRejectedCarriesTheCurrentFolder()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const ItemVersion base = space.versionOfStored(a);
        space.remote().insert(QStringLiteral("A/new"), 3_B);
        // the walk's listing of A fails, late
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "PROPFIND" && request.rawHeader("Depth") == "1"
                && getFilePathFromUrl(request.url()) == QStringLiteral("A")) {
                return new DelayedReply<FakeErrorReply>(400ms, op, request, fakeAm(space.account()), 500);
            }
            return nullptr;
        });
        const auto outcome = space.requestRemove(a, base, DeleteOption::Recursive);
        QTRY_VERIFY(space.propfinds().contains(QStringLiteral("A@1")));
        // meanwhile another user renames the folder and a scan stores that
        space.remote().rename(QStringLiteral("A"), QStringLiteral("A2"));
        QVERIFY(space.scan());
        QCOMPARE(space.store.item(a)->name, QStringLiteral("A2"));
        QCOMPARE(outcome->calls, 0);

        QTRY_COMPARE(outcome->calls, 1);
        QCOMPARE(outcome->error.code, ErrorCode::DeletionRejected);
        QVERIFY(outcome->error.item);
        QCOMPARE(outcome->error.item->id, a);
        QVERIFY(space.remote().find(QStringLiteral("A2/new")));
        // the system is not told the name again: a change event for it came with the scan
        QCOMPARE(outcome->error.item->name, QStringLiteral("A2"));
    }

    /// A folder created while its parent is deleted on the server and the deletion stored: the write must not leave a live row below a deleted folder.
    void testCreateFolderWhileTheParentIsDeleted()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        // the listing after the MKCOL answers late
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "PROPFIND" && getFilePathFromUrl(request.url()) == QStringLiteral("A/c")) {
                return delayedPropfind(fakeAm(space.account()), op, request, 400ms);
            }
            return nullptr;
        });
        const auto outcome = space.requestCreate(Space::newItem(a, QStringLiteral("c"), true), -1);
        // the MKCOL is answered, the listing of the new folder is on its way
        QTRY_VERIFY(space.propfinds().contains(QStringLiteral("A/c@0")));
        // meanwhile the parent is deleted by another user, and a scan stores that
        space.remote().remove(QStringLiteral("A"));
        QVERIFY(space.scan());
        QVERIFY(!space.store.item(a));
        QCOMPARE(outcome->calls, 0);

        QTRY_COMPARE(outcome->calls, 1);
        // refused, retried by the system once the scan has caught up; nothing is stored below the deleted parent
        QCOMPARE(outcome->error.code, ErrorCode::CannotSynchronize);
        QVERIFY(!space.store.childByName(a, QStringLiteral("c")));
        for (const auto &row : space.store.workingSet({}, -1)) {
            QVERIFY2(row.parentId == rootContainerId() || space.store.item(row.parentId), qPrintable(row.name));
        }
    }

    /** A server that ignores If-Match on a collection DELETE deletes what was added between the backend's check and its DELETE; one that
     * honours it refuses (412) and the folder is kept. The backend relies on the server for that window: nothing else guards it.
     */
    void testServerThatIgnoresIfMatchOnACollectionDelete_data()
    {
        QTest::addColumn<bool>("honours");
        QTest::addRow("honours If-Match") << true;
        QTest::addRow("ignores If-Match") << false;
    }

    void testServerThatIgnoresIfMatchOnACollectionDelete()
    {
        QFETCH(bool, honours);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const ItemVersion base = space.versionOfStored(a);
        const int scansBefore = space.scans.size();
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (op == QNetworkAccessManager::DeleteOperation && getFilePathFromUrl(request.url()) == QStringLiteral("A")) {
                // after the backend's check, before the server acts
                space.remote().insert(QStringLiteral("A/late"), 3_B);
                if (!honours) {
                    return new FakeDeleteReply(space.remote(), op, request, fakeAm(space.account()));
                }
            }
            return nullptr;
        });
        const auto outcome = space.remove(a, base, DeleteOption::Recursive);
        QCOMPARE(outcome->calls, 1);
        // one DELETE, conditional on the etag the backend checked
        QCOMPARE(space.writes(), QStringList({QStringLiteral("DELETE A")}));
        QVERIFY(!space.lastRequest("DELETE")->ifMatch.isEmpty());
        if (honours) {
            QCOMPARE(outcome->error.code, ErrorCode::DeletionRejected);
            QVERIFY(space.remote().find(QStringLiteral("A/late")));
            QVERIFY(space.store.item(a));
            QTRY_VERIFY(space.scans.size() > scansBefore);
        } else {
            // PINNED AS IT IS: the folder and the file that came meanwhile are gone, and the backend cannot tell
            QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
            QVERIFY(!space.remote().find(QStringLiteral("A")));
            QVERIFY(!space.store.item(a));
        }
    }

    /** A server that answers every conditional DELETE with 412: the backend neither retries a folder nor deletes without the condition. Each
     * attempt of the system is rejected with the item, once, and asks for a scan. A file is looked at again after the first 412 and
     * deleted with the listed etag once: two DELETEs, not a loop.
     */
    void testServerThatAlwaysAnswers412ToADelete_data()
    {
        QTest::addColumn<QString>("what");
        QTest::addColumn<int>("deletesPerAttempt");
        QTest::addRow("folder, recursive") << QStringLiteral("recursive") << 1;
        QTest::addRow("folder, empty") << QStringLiteral("empty") << 1;
        QTest::addRow("file") << QStringLiteral("file") << 2;
    }

    void testServerThatAlwaysAnswers412ToADelete()
    {
        QFETCH(QString, what);
        QFETCH(int, deletesPerAttempt);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        QString id;
        quint64 options = 0;
        QString path;
        if (what == QLatin1String("recursive")) {
            id = space.idOf(QStringLiteral("A"));
            path = QStringLiteral("A");
            options = DeleteOption::Recursive;
        } else if (what == QLatin1String("empty")) {
            const auto created = space.create(Space::newItem(space.idOf(QStringLiteral("A")), QStringLiteral("empty"), true), -1);
            QVERIFY2(!created->error, qPrintable(created->error.message));
            id = created->item.id;
            path = QStringLiteral("A/empty");
        } else {
            id = space.idOf(QStringLiteral("A/a1"));
            path = QStringLiteral("A/a1");
        }
        int deletes = 0;
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (op == QNetworkAccessManager::DeleteOperation) {
                ++deletes;
                return new FakeErrorReply(op, request, fakeAm(space.account()), 412);
            }
            return nullptr;
        });
        for (int attempt = 1; attempt <= 3; ++attempt) {
            const int scansBefore = space.scans.size();
            const auto outcome = space.remove(id, space.versionOfStored(id), options);
            QCOMPARE(outcome->calls, 1);
            QCOMPARE(outcome->error.code, ErrorCode::DeletionRejected);
            QVERIFY(outcome->error.item);
            QCOMPARE(outcome->error.item->id, id);
            QCOMPARE(deletes, attempt * deletesPerAttempt);
            // nothing is deleted, here or there
            QVERIFY(space.remote().find(path));
            QVERIFY(space.store.item(id));
            if (what != QLatin1String("file")) {
                // a folder asks for a scan, to show what is there now
                QTRY_VERIFY(space.scans.size() > scansBefore);
            }
        }
        // no retry of its own
        QTest::qWait(100);
        QCOMPARE(deletes, 3 * deletesPerAttempt);
    }

    // ---- W5-A ----

    Error action(Space &space, const QString &actionId, const QStringList &ids)
    {
        Error result{ErrorCode::Unsupported, QStringLiteral("not called"), {}};
        int calls = 0;
        space.backend->performAction(actionId, ids, [&](const Error &error) {
            ++calls;
            result = error;
        });
        [&] { QCOMPARE(calls, 1); }();
        return result;
    }

    /// "Always Keep Downloaded" and its inverse: the pin, meta_rev and change_seq, the working set, the download; the pin is ours.
    void testPinAndUnpin()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const StoredItem before = *space.store.item(a1);
        const QByteArray anchor = space.store.currentAnchor();
        space.host.clearCalls();
        space.requests.clear();

        QVERIFY(!action(space, SpaceBackend::actionPinId(), {a1, a}));
        const StoredItem pinned = *space.store.item(a1);
        QCOMPARE(pinned.pin, PinState::AlwaysLocal);
        QCOMPARE(pinned.metaRev, before.metaRev + 1);
        QVERIFY(pinned.changeSeq > before.changeSeq);
        QCOMPARE(space.store.item(a)->pin, PinState::AlwaysLocal);
        const Item item = toItem(pinned, true);
        QVERIFY(item.pinned);
        QCOMPARE(item.policy, ContentPolicy::EagerKeep);
        QVERIFY(item.metadataVersion != toItem(before, true).metadataVersion);
        QCOMPARE(space.host.calls(),
            QStringList({QStringLiteral("signalEnumerator(%1)").arg(workingSetId()), QStringLiteral("requestDownload(%1)").arg(a1),
                QStringLiteral("requestDownload(%1)").arg(a)}));
        // no server: the pin is ours
        QVERIFY(space.requests.isEmpty());
        QStringList fed;
        for (const auto &row : space.store.changesSince(anchor, 100).updated) {
            fed.append(row.id);
        }
        QCOMPARE(fed, QStringList({a1, a}));

        // the pin survives a remote change of the file
        space.remote().setContents(QStringLiteral("A/a1"), 9_B, 'X');
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        QCOMPARE(space.store.item(a1)->size, 9);
        QCOMPARE(space.store.item(a1)->pin, PinState::AlwaysLocal);
        QVERIFY(toItem(*space.store.item(a1), true).pinned);

        // the inverse: downloaded on demand again, nothing to download
        space.host.clearCalls();
        QVERIFY(!action(space, SpaceBackend::actionUnpinId(), {a1}));
        QCOMPARE(space.store.item(a1)->pin, PinState::Inherited);
        QCOMPARE(toItem(*space.store.item(a1), true).policy, ContentPolicy::Inherited);
        QCOMPARE(space.host.calls(), QStringList({QStringLiteral("signalEnumerator(%1)").arg(workingSetId())}));
        // unpinning what isn't pinned changes nothing, signals nothing
        space.host.clearCalls();
        const qint64 seq = space.store.currentSeq();
        QVERIFY(!action(space, SpaceBackend::actionUnpinId(), {a1}));
        QCOMPARE(space.store.currentSeq(), seq);
        QVERIFY(space.host.calls().isEmpty());

        // an unknown item: NoSuchItem naming it, and nothing changes
        const auto missing = action(space, SpaceBackend::actionPinId(), {a1, QStringLiteral("unknown")});
        QCOMPARE(missing.code, ErrorCode::NoSuchItem);
        QCOMPARE(missing.missingId, QStringLiteral("unknown"));
        QCOMPARE(space.store.item(a1)->pin, PinState::Inherited);
        // another action
        QCOMPARE(action(space, QStringLiteral("com.example.other"), {a1}).code, ErrorCode::Unsupported);
        // offline: still ours to keep
        space.backend->setHostState(Vfs::HostState::Offline);
        QVERIFY(!action(space, SpaceBackend::actionPinId(), {a1}));
        QCOMPARE(space.store.item(a1)->pin, PinState::AlwaysLocal);
    }

    /// The action identifiers of the backend are those of the extension's Info.plist (Swift's come from OCFileProviderKeys.h, as the backend's
    /// mirror does: xpcbackendadapter_mac.mm static_asserts them, PinningTests checks the plist against Swift's).
    void testActionIdsMatchTheInfoPlist()
    {
        QFile plist(QStringLiteral(SOURCEDIR "/shell_integration/MacOSX/OwnCloudFileProvider/FileProviderExt/Info.plist"));
        QVERIFY(plist.open(QIODevice::ReadOnly));
        QXmlStreamReader xml(&plist);
        QStringList identifiers;
        bool next = false;
        while (!xml.atEnd()) {
            xml.readNext();
            if (!xml.isStartElement()) {
                continue;
            }
            if (xml.name() == QLatin1String("key")) {
                next = xml.readElementText() == QLatin1String("NSExtensionFileProviderActionIdentifier");
            } else if (xml.name() == QLatin1String("string") && next) {
                identifiers.append(xml.readElementText());
                next = false;
            }
        }
        QVERIFY(!xml.hasError());
        QCOMPARE(identifiers, QStringList({SpaceBackend::actionPinId(), SpaceBackend::actionUnpinId()}));
        QCOMPARE(SpaceBackend::actionPinId(), QStringLiteral("com.owncloud.fileprovider.action.pin"));
        QCOMPARE(SpaceBackend::actionUnpinId(), QStringLiteral("com.owncloud.fileprovider.action.unpin"));
    }

    /// Plan risk 6: a change whose etag didn't propagate to the folders above is found by the forced full pass, not by an ordinary one.
    void testFullPassFindsAChangeWhoseEtagDidNotPropagate()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        QVERIFY(space.scan());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const qint64 size = space.store.item(a1)->size;
        QVERIFY(!space.backend->isFullPassDue());

        // another client's change: the file's etag moved, A's and the root's didn't
        FileInfo *info = space.remote().find(QStringLiteral("A/a1"));
        info->contentSize = info->fileSize = 77;
        info->etag = "etag-that-did-not-propagate";
        space.requests.clear();
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        QCOMPARE(space.store.item(a1)->size, size);
        QCOMPARE(space.propfinds(), QStringList({QStringLiteral("@1")}));

        // due: the next pass lists every listed folder, whatever its etag says
        space.requests.clear();
        space.backend->setFullPassInterval(5ms);
        QTRY_COMPARE(space.store.item(a1)->size, 77);
        space.backend->setFullPassInterval(std::chrono::hours(1));
        QVERIFY(space.propfinds().contains(QStringLiteral("A@1")));
        QCOMPARE(space.store.item(a1)->etag, QStringLiteral("etag-that-did-not-propagate"));
        QVERIFY(space.workingSetSignals() > 0);
        // a complete full pass: not due until the interval is over again
        QVERIFY(space.scan());
        QVERIFY(!space.backend->isFullPassDue());
        space.requests.clear();
        QVERIFY(space.scan());
        QCOMPARE(space.propfinds(), QStringList({QStringLiteral("@1")}));
    }

    /// A full pass whose commit skipped a row written while it walked is done all the same: the follow-up is an ordinary pass.
    void testFullPassWithAFollowUpIsDone()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        QVERIFY(space.scan());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        bool touched = false;
        space.recordRequests([&](QNetworkAccessManager::Operation, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (!touched && request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "PROPFIND"
                && getFilePathFromUrl(request.url()) == QLatin1String("A") && request.rawHeader("Depth") == "1") {
                // a write while the full pass walks A: its commit skips the row
                touched = true;
                space.backend->setFullPassInterval(std::chrono::hours(1));
                [&] { QCOMPARE(space.store.touch({a1}), 1); }();
            }
            return nullptr;
        });
        const auto scans = space.scans.size();
        space.backend->setFullPassInterval(5ms);
        QTRY_VERIFY(touched);
        // the full pass, then its follow-up
        QTRY_VERIFY(space.scans.size() >= scans + 2);
        QVERIFY(!space.scans.last());
        QVERIFY(!space.backend->isFullPassDue());
        QCOMPARE(space.propfinds().count(QStringLiteral("A@1")), 1);
    }

    /** A DeletionRejected reply: the system takes the reply's item, which a change it was given before may have overtaken: the item
     * is announced again (a new change_seq, the working set signalled).
     */
    void testDeletionRejectedAnnouncesTheItemAgain()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const ItemVersion base = space.versionOfStored(a1);
        space.remote().setContents(QStringLiteral("A/a1"), 9_B, 'X');
        QVERIFY(space.scan());
        const qint64 seq = space.store.item(a1)->changeSeq;
        const int signalsBefore = space.workingSetSignals();

        const auto outcome = space.remove(a1, base);
        QCOMPARE(outcome->error.code, ErrorCode::DeletionRejected);
        QVERIFY(space.store.item(a1)->changeSeq > seq);
        QCOMPARE(space.workingSetSignals(), signalsBefore + 1);
        QVERIFY(space.remote().find(QStringLiteral("A/a1")));
    }

    /** Resumable uploads (W5-B's TUS through SpaceBackend): a TUS upload that ends without an etag (oCIS) is compared with the listing by
     * the checksum it sent. Equal: the server has the local bytes. Another value of that type: changed since, the system fetches. No value
     * of that type: unknown, the system fetches. And the case W5-B pinned (testTusResumedUploadAlreadyCompleteIsNotVerified): a resumed
     * upload that the server had whole completes on the HEAD alone, whatever has the name since; the listing tells.
     */
    void testTusUploadWithoutEtagIsComparedByChecksum()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        TusServer tus(space, 10);
        const QByteArray content(25, 'T');
        constexpr qint64 mtime = 1700000000;

        // the checksum sent is the server's: the local bytes are there
        auto created = space.create(Space::newItem(a, QStringLiteral("big.bin"), false, mtime), space.newSource(content));
        QVERIFY2(!created->error, qPrintable(created->error.message));
        QCOMPARE(tus.verbs, QStringList({QStringLiteral("POST"), QStringLiteral("PATCH"), QStringLiteral("PATCH")}));
        QVERIFY(space.writes().filter(QStringLiteral("PUT")).isEmpty());
        QVERIFY(!created->shouldFetchContent);
        QCOMPARE(created->item.size, 25);
        QCOMPARE(created->item.id, space.idOf(QStringLiteral("A/big.bin")));

        // the server has no checksum of the type sent: unknown, the system fetches
        tus.checksumType = "SHA256";
        tus.verbs.clear();
        created = space.create(Space::newItem(a, QStringLiteral("other.bin"), false, mtime), space.newSource(content), 0, QStringLiteral("w2"));
        QVERIFY2(!created->error, qPrintable(created->error.message));
        QCOMPARE(tus.verbs.first(), QStringLiteral("POST"));
        QVERIFY(created->shouldFetchContent);
        tus.checksumType = "SHA1";

        // the reply to the last chunk is lost: the server has the file whole, the upload's row stays
        tus.verbs.clear();
        const QByteArray mine(25, 'M');
        tus.loseReply = [](const QByteArray &verb, int count) { return verb == "PATCH" && count == 2; };
        auto lost = space.create(Space::newItem(a, QStringLiteral("mine.bin"), false, mtime), space.newSource(mine), 0, QStringLiteral("w3"));
        QCOMPARE(lost->error.code, ErrorCode::ServerUnreachable);
        QCOMPARE(space.remote().find(QStringLiteral("A/mine.bin"))->contentChar, 'M');
        QVERIFY(space.store.upload(spaceId, a, QStringLiteral("mine.bin")));
        tus.loseReply = {};

        // another user deletes it, and creates their own at the name right after the retried create looked: the resumed upload completes
        // on the HEAD alone, without an etag, with the checksum of what was sent then
        space.remote().remove(QStringLiteral("A/mine.bin"));
        tus.beforeHead = [&space] {
            space.remote().insert(QStringLiteral("A/mine.bin"), 25_B, 'Z');
            space.remote().find(QStringLiteral("A/mine.bin"))->checksums = "SHA1:" + checksumOf(QByteArray(25, 'Z'), CheckSums::Algorithm::SHA1);
        };
        tus.verbs.clear();
        // the resumed upload is found complete on the HEAD alone: no success (TransferManager, W5-A review 2), the system tries again
        const auto found = space.create(Space::newItem(a, QStringLiteral("mine.bin"), false, mtime), space.newSource(mine), 0, QStringLiteral("w4"));
        QCOMPARE(found->error.code, ErrorCode::CannotSynchronize);
        QCOMPARE(tus.verbs, QStringList({QStringLiteral("HEAD")}));
        QVERIFY(!space.store.upload(spaceId, a, QStringLiteral("mine.bin")));
        QCOMPARE(space.remote().find(QStringLiteral("A/mine.bin"))->contentChar, 'Z');
        tus.verbs.clear();
        const auto retried = space.create(Space::newItem(a, QStringLiteral("mine.bin"), false, mtime), space.newSource(mine), 0, QStringLiteral("w6"));
        QVERIFY2(!retried->error, qPrintable(retried->error.message));
        // the other user's file has the name: ruling 6a, the local bytes go up under a conflict name, that is the reply, and the other
        // user's file keeps its name and bytes (a create never fetches over local bytes)
        QCOMPARE(tus.verbs, QStringList({QStringLiteral("POST"), QStringLiteral("PATCH"), QStringLiteral("PATCH")}));
        QVERIFY(!retried->shouldFetchContent);
        QVERIFY2(retried->item.name.startsWith(QStringLiteral("mine (conflicted copy ")), qPrintable(retried->item.name));
        QCOMPARE(retried->item.size, 25);
        const FileInfo *copy = space.remote().find(QStringLiteral("A/") + retried->item.name);
        QVERIFY(copy);
        QCOMPARE(copy->contentChar, 'M');
        QCOMPARE(space.remote().find(QStringLiteral("A/mine.bin"))->contentChar, 'Z');
        QVERIFY(!space.store.upload(spaceId, a, QStringLiteral("mine.bin")));
        // the other user's file is revealed once the system has the local one under its new name
        QTRY_VERIFY(space.child(a, QStringLiteral("mine.bin")) && space.child(a, QStringLiteral("mine.bin"))->id == space.idOf(QStringLiteral("A/mine.bin")));

        // a create the server names no item for, with no checksum of the type sent: equal size and mtime are what was uploaded
        tus.beforeHead = {};
        tus.sendFileId = false;
        tus.checksumType = "SHA256";
        tus.verbs.clear();
        created = space.create(Space::newItem(a, QStringLiteral("unnamed.bin"), false, mtime), space.newSource(content), 0, QStringLiteral("w5"));
        QVERIFY2(!created->error, qPrintable(created->error.message));
        QCOMPARE(tus.verbs, QStringList({QStringLiteral("POST"), QStringLiteral("PATCH"), QStringLiteral("PATCH")}));
        QVERIFY(!created->shouldFetchContent);
        QCOMPARE(created->item.name, QStringLiteral("unnamed.bin"));
        QCOMPARE(created->item.id, space.idOf(QStringLiteral("A/unnamed.bin")));

        // ... and another user's file put at the name between the upload's end and the listing, which no etag or id tells apart:
        // the collision path (ruling 6a), not a fetch over the local bytes
        tus.checksumType = "SHA1";
        tus.verbs.clear();
        tus.loseReply = [&space](const QByteArray &verb, int count) {
            if (verb == "PATCH" && count == 2) {
                FileInfo *info = space.remote().find(QStringLiteral("A/raced.bin"));
                info->contentChar = 'Q';
                info->checksums = "SHA1:" + checksumOf(QByteArray(25, 'Q'), CheckSums::Algorithm::SHA1);
                space.remote().find(QStringLiteral("A/raced.bin"), /*invalidateEtags=*/true);
            }
            return false;
        };
        const auto raced = space.create(Space::newItem(a, QStringLiteral("raced.bin"), false, mtime), space.newSource(content), 0, QStringLiteral("w7"));
        tus.loseReply = {};
        QVERIFY2(!raced->error, qPrintable(raced->error.message));
        QVERIFY(!raced->shouldFetchContent);
        QVERIFY2(raced->item.name.startsWith(QStringLiteral("raced (conflicted copy ")), qPrintable(raced->item.name));
        QCOMPARE(space.remote().find(QStringLiteral("A/") + raced->item.name)->contentChar, 'T');
        QCOMPARE(space.remote().find(QStringLiteral("A/raced.bin"))->contentChar, 'Q');
    }

    /** Through SpaceBackend, a TUS upload whose last reply was lost (the server has the file whole, the upload's row stays): the system's retry
     * finds the file under the name before it uploads anything and adopts it (no HEAD, no second copy, no conflict copy of the user's own
     * file) when nobody changed it, and when another user's file took the name between that look and the HEAD, the resumed upload that the
     * HEAD calls complete is not a success (testTusUploadWithoutEtagIsComparedByChecksum pins that case, W5-A review 2).
     */
    void testTusRetryAfterALostLastReplyAdoptsTheCompleteFile()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        TusServer tus(space, 10);
        const QByteArray mine(25, 'M');
        constexpr qint64 mtime = 1700000000;
        tus.loseReply = [](const QByteArray &verb, int count) { return verb == "PATCH" && count == 2; };
        const auto lost = space.create(Space::newItem(a, QStringLiteral("mine.bin"), false, mtime), space.newSource(mine), 0, QStringLiteral("w1"));
        tus.loseReply = {};
        QCOMPARE(lost->error.code, ErrorCode::ServerUnreachable);
        QVERIFY(space.store.upload(spaceId, a, QStringLiteral("mine.bin")));

        tus.verbs.clear();
        const auto retried = space.create(Space::newItem(a, QStringLiteral("mine.bin"), false, mtime), space.newSource(mine), 0, QStringLiteral("w2"));
        QVERIFY2(!retried->error, qPrintable(retried->error.message));
        QVERIFY(!retried->shouldFetchContent);
        QCOMPARE(retried->item.name, QStringLiteral("mine.bin"));
        QCOMPARE(retried->item.id, space.idOf(QStringLiteral("A/mine.bin")));
        // nothing was uploaded again, and the user's own file was not renamed into a copy
        QVERIFY(!tus.verbs.contains(QStringLiteral("POST")));
        QVERIFY(!tus.verbs.contains(QStringLiteral("PATCH")));
        QCOMPARE(space.remote().find(QStringLiteral("A/mine.bin"))->contentChar, 'M');
        QVERIFY(space.duplicateNames().isEmpty());
        QCOMPARE(space.remote().find(QStringLiteral("A"))->children.size(), 3);
    }

    /** Writes against a server that other people change, with failures: a simulated fileproviderd, and the checks of WriteModel.
     *
     * No local edit believed uploaded is lost, no server content is overwritten or deleted that the user did not have, the
     * replies are well formed, and once everything settles the store and the system equal the server's tree.
     * Findings that are documented as they are (testKnown... tests) are counted, not failed: FP_WRITE_MODEL_STRICT=1 fails them.
     * The timing of the fake network is not seeded: a seed repeats the choices, not always the interleaving.
     * FP_WRITE_MODEL_SEEDS=100 runs the seeds 1..100 instead of the default ones, FP_WRITE_MODEL_ITERATIONS sets the length,
     * FP_MODEL_TRACE=1 prints what each run did, FP_MODEL_TRACE_DIR=<dir> writes the log of a failing run to <dir>/seed-N-<mode>.log.
     */
    void testModelBasedWrites_data()
    {
        QTest::addColumn<quint32>("seed");
        QTest::addColumn<bool>("checksums");
        const int wide = qEnvironmentVariableIntValue("FP_WRITE_MODEL_SEEDS");
        const quint32 seeds = wide > 0 ? static_cast<quint32>(wide) : 16;
        for (quint32 seed = 1; seed <= seeds; ++seed) {
            QTest::addRow("seed-%u-etag", seed) << seed << false;
            QTest::addRow("seed-%u-checksum", seed) << seed << true;
        }
    }

    void testModelBasedWrites()
    {
        QFETCH(quint32, seed);
        QFETCH(bool, checksums);
        const int iterations = qEnvironmentVariableIsSet("FP_WRITE_MODEL_ITERATIONS") ? qEnvironmentVariableIntValue("FP_WRITE_MODEL_ITERATIONS") : 60;
        WriteModel model(seed, checksums);
        model.run(iterations);
        if (qEnvironmentVariableIsSet("FP_MODEL_TRACE")) {
            QTextStream(stderr) << "MODEL " << model.summary() << Qt::endl;
        }
        QVERIFY2(model.failure().isEmpty(), qPrintable(model.failure()));

        // the runs together must have exercised the routing of edits of tombstoned files, or the invariant checked nothing
        static int runs = 0;
        static int routed = 0;
        static int saved = 0;
        static int createdUnderConflictName = 0;
        static int movedToConflictName = 0;
        ++runs;
        routed += model.stat("edit-of-tombstoned-routed");
        saved += model.stat("edit-of-tombstoned-saved-in-place") + model.stat("edit-of-tombstoned-saved-as-copy") + model.stat("edit-of-tombstoned-saved-as-new-file");
        createdUnderConflictName += model.stat("create-under-a-conflict-name");
        movedToConflictName += model.stat("move-to-a-conflict-name");
        const int wide = qEnvironmentVariableIntValue("FP_WRITE_MODEL_SEEDS");
        if (runs == 2 * (wide > 0 ? wide : 16) && !qEnvironmentVariableIsSet("FP_WRITE_MODEL_ITERATIONS")) {
            QVERIFY2(routed > 0, "no run issued an edit of a tombstoned file that was routed to its Space");
            QVERIFY2(saved > 0, "no edit of a tombstoned file was saved");
            // ruling 6a: the runs met names the server had, on create and on move
            QVERIFY2(createdUnderConflictName > 0, "no create took a conflict name");
            QVERIFY2(movedToConflictName > 0, "no rename or move took a conflict name");
        }
    }

    /** Name collisions (ruling 6a) against a server that other people change, on a server that honours If-None-Match and one that
     * ignores it, with the server's checksums and without: see CollisionModel for what is simulated and checked.
     * The timing of the fake network is not seeded: a seed repeats the choices, not always the interleaving.
     * FP_COLLISION_MODEL_SEEDS=100 runs the seeds 1..100 instead of the default ones, FP_COLLISION_MODEL_OPS sets the length,
     * FP_MODEL_TRACE_DIR=<dir> writes the log of a failing run to <dir>/collision-seed-N-<server>-<mode>.log.
     */
    void testModelBasedCollisions_data()
    {
        QTest::addColumn<quint32>("seed");
        QTest::addColumn<bool>("honours");
        QTest::addColumn<bool>("checksums");
        const int wide = qEnvironmentVariableIntValue("FP_COLLISION_MODEL_SEEDS");
        const quint32 seeds = wide > 0 ? static_cast<quint32>(wide) : 4;
        for (quint32 seed = 1; seed <= seeds; ++seed) {
            QTest::addRow("seed-%u-ignores-size-and-mtime", seed) << seed << false << false;
            QTest::addRow("seed-%u-ignores-checksum", seed) << seed << false << true;
            QTest::addRow("seed-%u-honours-size-and-mtime", seed) << seed << true << false;
            QTest::addRow("seed-%u-honours-checksum", seed) << seed << true << true;
        }
    }

    void testModelBasedCollisions()
    {
        QFETCH(quint32, seed);
        QFETCH(bool, honours);
        QFETCH(bool, checksums);
        const int ops = qEnvironmentVariableIsSet("FP_COLLISION_MODEL_OPS") ? qEnvironmentVariableIntValue("FP_COLLISION_MODEL_OPS") : 30;
        CollisionModel model(seed, honours, checksums);
        model.run(ops);
        if (qEnvironmentVariableIsSet("FP_MODEL_TRACE")) {
            QTextStream(stderr) << "COLLISION MODEL " << model.summary() << Qt::endl;
        }
        QVERIFY2(model.failure().isEmpty(), qPrintable(model.failure()));

        // the runs together must have met every kind of collision, or the invariants checked nothing
        static int runs = 0;
        static std::map<QString, int> seen;
        ++runs;
        const QStringList counted{QStringLiteral("created-at-requested-name"), QStringLiteral("created-at-conflict-name"),
            QStringLiteral("adopted-at-requested-name"), QStringLiteral("adopted-at-conflict-name"), QStringLiteral("folder-at-conflict-name"),
            QStringLiteral("folder-merged"), QStringLiteral("move-to-conflict-name"), QStringLiteral("reimport-conflict-copy"),
            QStringLiteral("five-names-taken"), QStringLiteral("taken-original-known"), QStringLiteral("abort"), QStringLiteral("fault-reply-lost"),
            QStringLiteral("fault-before"), QStringLiteral("put-412"), QStringLiteral("mkcol-405"), QStringLiteral("move-412"),
            QStringLiteral("other-same-content"), QStringLiteral("other-blockade"), QStringLiteral("other-moved-in")};
        for (const auto &name : counted) {
            seen[name] += model.stat(name);
        }
        const int wide = qEnvironmentVariableIntValue("FP_COLLISION_MODEL_SEEDS");
        if (runs == 4 * (wide > 0 ? wide : 4) && !qEnvironmentVariableIsSet("FP_COLLISION_MODEL_OPS")) {
            for (const auto &name : counted) {
                QVERIFY2(seen[name] > 0, qPrintable(QStringLiteral("no run met %1").arg(name)));
            }
        }
    }

};

QTEST_GUILESS_MAIN(TestSpaceBackend)
#include "testspacebackend.moc"
