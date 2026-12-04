// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

// `owncloud-fpprobe --fake-server` without the system's File Provider: the loopback host
// (OWNCLOUD_FILEPROVIDER_TEST_ROOT) stands in for it, and the test plays the extension through the
// backend the host serves. Covers the control commands, the seeded fake server, the recording
// backend and the control channel.

#include "controlchannel.h"
#include "fakeserverprobe.h"
#include "probehost.h"

#include "domaincontroller.h"
#include "fileproviderhost_loopback.h"

#include "account.h"
#include "configfile.h"
#include "testutils/syncenginetestutils.h"

#include <QBuffer>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QNetworkReply>
#include <QProcess>
#include <QRandomGenerator>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include <csignal>
#include <fcntl.h>
#include <memory>
#include <numeric>
#include <tuple>
#include <unistd.h>

using namespace OCC;
using namespace OCC::FileProvider;
using namespace std::chrono_literals;

namespace {

struct Page
{
    bool done = false;
    Error error;
    QList<Item> items;
    QByteArray nextPage;
};

struct Changes
{
    bool done = false;
    Error error;
    QList<Item> updated;
    QStringList deletedIds;
    QByteArray newAnchor;
    bool moreComing = false;
};

std::optional<Item> named(const QList<Item> &items, const QString &name)
{
    for (const auto &item : items) {
        if (item.name == name) {
            return item;
        }
    }
    return {};
}

QStringList names(const QList<Item> &items)
{
    QStringList out;
    for (const auto &item : items) {
        out << item.name;
    }
    out.sort();
    return out;
}

/** Every field of the fake server's tree but the children's order, as one digest.
 *
 * FileInfo::operator== ignores etags, ids and checksums, so it can't show that a command changed
 * nothing: this one does.
 */
quint64 serverDigest(const FileInfo &node, const QString &path = {})
{
    quint64 sum = qHashMulti(0, path, node.isDir, node.contentSize, node.contentChar, node.etag, node.fileId, node.checksums, node.lastModifiedInSecondsUTC(),
        node.isShared);
    for (auto it = node.children.cbegin(); it != node.children.cend(); ++it) {
        sum += serverDigest(it.value(), path.isEmpty() ? it.key() : path + QLatin1Char('/') + it.key());
    }
    return sum;
}

/// The same, one entry per path, to see what differs.
void serverEntries(const FileInfo &node, const QString &path, QMap<QString, QString> &out)
{
    out.insert(path,
        QStringLiteral("dir=%1 size=%2 char=%3 etag=%4 id=%5 sum=%6 mtime=%7 shared=%8")
            .arg(node.isDir ? 1 : 0)
            .arg(static_cast<qulonglong>(node.contentSize))
            .arg(static_cast<int>(node.contentChar))
            .arg(QString::fromUtf8(node.etag), QString::fromUtf8(node.fileId), QString::fromUtf8(node.checksums))
            .arg(node.lastModifiedInSecondsUTC())
            .arg(node.isShared ? 1 : 0));
    for (auto it = node.children.cbegin(); it != node.children.cend(); ++it) {
        serverEntries(it.value(), path.isEmpty() ? it.key() : path + QLatin1Char('/') + it.key(), out);
    }
}

/// A pipe for the control channel: the test writes, the channel reads.
struct Pipe
{
    int readFd = -1;
    int writeFd = -1;

    Pipe()
    {
        int fds[2];
        if (::pipe(fds) == 0) {
            readFd = fds[0];
            writeFd = fds[1];
        }
    }
    ~Pipe()
    {
        closeWriteEnd();
        if (readFd >= 0) {
            ::close(readFd);
        }
    }
    bool write(const QByteArray &bytes) const { return ::write(writeFd, bytes.constData(), static_cast<size_t>(bytes.size())) == bytes.size(); }
    void closeWriteEnd()
    {
        if (writeFd >= 0) {
            ::close(writeFd);
            writeFd = -1;
        }
    }
};

} // namespace

class TestFakeServerProbe : public QObject
{
    Q_OBJECT

    QTemporaryDir _root;
    QStringList _events;
    std::unique_ptr<FakeServerProbe> _probe;

    /// The index of the first event at or after from matching pattern, waiting up to 10 s; -1 if none.
    int waitEvent(const QString &pattern, int from = 0)
    {
        const QRegularExpression re(pattern);
        int found = -1;
        std::ignore = QTest::qWaitFor(
            [&] {
                for (int i = from; i < _events.size(); ++i) {
                    if (re.match(_events.at(i)).hasMatch()) {
                        found = i;
                        return true;
                    }
                }
                return false;
            },
            10s);
        return found;
    }

    int count(const QString &pattern) const
    {
        const QRegularExpression re(pattern);
        int n = 0;
        for (const auto &event : _events) {
            n += re.match(event).hasMatch() ? 1 : 0;
        }
        return n;
    }

    /// The reply line of one command (the first event it printed).
    QString command(const QString &line)
    {
        const int before = _events.size();
        _probe->handleCommand(line);
        return _events.size() > before ? _events.at(before) : QString();
    }

    LoopbackFileProviderHost *loopback() const { return qobject_cast<LoopbackFileProviderHost *>(_probe->host()->inner()); }

    /// What the extension talks to.
    BackendService *extensionSide() const { return loopback()->backend(); }

    void startProbe()
    {
        _probe->start();
        QVERIFY(waitEvent(QStringLiteral("^READY$")) >= 0);
        QVERIFY(_probe->host());
        QVERIFY2(loopback(), "the probe must use the loopback host here");
        QCOMPARE(extensionSide(), static_cast<BackendService *>(_probe->host()->recordingBackend()));
    }

    std::shared_ptr<Page> enumerate(const QString &container, const QByteArray &page = {})
    {
        auto result = std::make_shared<Page>();
        extensionSide()->enumerateItems(container, page, [result](const Error &error, const QList<Item> &items, const QByteArray &next) {
            result->done = true;
            result->error = error;
            result->items = items;
            result->nextPage = next;
        });
        // the caller checks done
        std::ignore = QTest::qWaitFor([result] { return result->done; }, 10s);
        return result;
    }

    /// Every page of a container.
    QList<Item> enumerateAll(const QString &container, int *pages)
    {
        QList<Item> items;
        QByteArray token;
        *pages = 0;
        do {
            const auto page = enumerate(container, token);
            if (!page->done || page->error) {
                return {};
            }
            ++*pages;
            items += page->items;
            token = page->nextPage;
        } while (!token.isEmpty());
        return items;
    }

    QByteArray anchor()
    {
        QByteArray result;
        extensionSide()->currentSyncAnchor(workingSetId(), [&result](const Error &, const QByteArray &anchor) { result = anchor; });
        return result;
    }

    std::shared_ptr<Changes> changesSince(const QByteArray &from)
    {
        auto result = std::make_shared<Changes>();
        extensionSide()->enumerateChanges(workingSetId(), from, 1000,
            [result](const Error &error, const QList<Item> &updated, const QStringList &deletedIds, const QByteArray &newAnchor, bool moreComing) {
                result->done = true;
                result->error = error;
                result->updated = updated;
                result->deletedIds = deletedIds;
                result->newAnchor = newAnchor;
                result->moreComing = moreComing;
            });
        // the caller checks done
        std::ignore = QTest::qWaitFor([result] { return result->done; }, 10s);
        return result;
    }

    /// scan <space>, then waits for the pass it announced.
    bool scanAndWait(const QString &space)
    {
        const QString reply = command(QStringLiteral("scan ") + space);
        const auto match = QRegularExpression(QStringLiteral("^SCAN_REQUESTED space=%1 wait_for=(\\d+)$").arg(space)).match(reply);
        if (!match.hasMatch()) {
            qWarning() << "scan replied" << reply;
            return false;
        }
        return waitEvent(QStringLiteral("^SCAN_DONE space=%1 n=%2 error=None$").arg(space, match.captured(1))) >= 0;
    }

    /// The Space roots in the domain root, by folder name.
    Item spaceRoot(const QString &folderName)
    {
        const auto page = enumerate(rootContainerId());
        return named(page->items, folderName).value_or(Item{});
    }

    /// Alpha's docs/report.txt, listed by the system so that the store knows it.
    Item listedReport()
    {
        const Item alpha = spaceRoot(QStringLiteral("Alpha"));
        const Item docs = named(enumerate(alpha.id)->items, QStringLiteral("docs")).value_or(Item{});
        return named(enumerate(docs.id)->items, QStringLiteral("report.txt")).value_or(Item{});
    }

    struct HttpResult
    {
        bool finished = false;
        int status = 0;
        QByteArray body;
    };

    /// One request to the fake server, as the backend's jobs send it (a custom verb with a body device).
    HttpResult http(const QByteArray &verb, const QString &path, const QByteArray &body = {}, const QByteArray &ifMatch = {})
    {
        QNetworkRequest request(QUrl(_probe->account()->davUrl().toString() + path));
        request.setRawHeader("X-OC-Mtime", "1767225600");
        if (!ifMatch.isEmpty()) {
            request.setRawHeader("If-Match", ifMatch);
        }
        auto *device = new QBuffer;
        device->setData(body);
        device->open(QIODevice::ReadOnly);
        QNetworkReply *reply = _probe->fakeAm()->sendCustomRequest(request, verb, device);
        device->setParent(reply);
        HttpResult result;
        result.finished = QTest::qWaitFor([reply] { return reply->isFinished(); }, 10s);
        result.status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        result.body = reply->readAll();
        reply->deleteLater();
        return result;
    }

    static QString sha1Hex(const QByteArray &bytes) { return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha1).toHex()); }

private Q_SLOTS:
    void initTestCase()
    {
        ::signal(SIGPIPE, SIG_IGN);
        QVERIFY(_root.isValid());
        // never the system's File Provider
        qputenv("OWNCLOUD_FILEPROVIDER_TEST_ROOT", _root.path().toUtf8());
    }

    void init()
    {
        _events.clear();
        _probe = std::make_unique<FakeServerProbe>(QUuid::createUuid(), [this](const QString &line) { _events << line; });
    }

    void cleanup()
    {
        _probe.reset();
        // the retired controller, its host and services
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }

    void testSeedTree_isDeterministicWithBigFolderAndClashes()
    {
        FileInfo first = FakeServerProbe::seedTree();
        FileInfo second = FakeServerProbe::seedTree();

        FileInfo *big = first.find(QStringLiteral("alpha/big"));
        QVERIFY(big);
        QCOMPARE(big->children.size(), FakeServerProbe::bigFolderEntries);
        QVERIFY(first.find(QStringLiteral("alpha/big/file-00000.txt")));
        QVERIFY(first.find(QStringLiteral("alpha/big/file-04999.txt")));

        FileInfo *clash = first.find(QStringLiteral("alpha/clash"));
        QVERIFY(clash);
        QCOMPARE(clash->children.size(), 4);
        const QString nfd = QStringLiteral("Café.txt");
        const QString nfc = QStringLiteral("Café.txt");
        QVERIFY(clash->children.contains(nfd));
        QVERIFY(clash->children.contains(nfc));
        QCOMPARE(nfd.normalized(QString::NormalizationForm_C), nfc);
        QVERIFY(clash->children.contains(QStringLiteral("README.md")));
        QVERIFY(clash->children.contains(QStringLiteral("Readme.md")));

        for (const auto &path : {QStringLiteral("alpha"), QStringLiteral("alpha/readme.txt"), QStringLiteral("beta/deep/a/b/c/leaf.txt")}) {
            QCOMPARE(first.find(path)->fileId, second.find(path)->fileId);
            QCOMPARE(first.find(path)->etag, second.find(path)->etag);
        }
        const FileInfo *readme = first.find(QStringLiteral("alpha/readme.txt"));
        QCOMPARE(readme->checksums, "SHA1:" + FakeServerProbe::contentSha1(1000, 'R'));
        QCOMPARE(FakeServerProbe::contentSha1(1000, 'R'), QCryptographicHash::hash(QByteArray(1000, 'R'), QCryptographicHash::Sha1).toHex());
        // more than one hashing chunk
        QCOMPARE(FakeServerProbe::contentSha1(200000, 'L'), QCryptographicHash::hash(QByteArray(200000, 'L'), QCryptographicHash::Sha1).toHex());
        QVERIFY(first.find(QStringLiteral("beta/shared"))->isShared);

        // live_gate_l1.sh checks convergence after a relaunch against the seed's size of notes.txt
        QCOMPARE(first.find(QStringLiteral("alpha/docs/notes.txt"))->contentSize, 300);
        QFile script(QStringLiteral(SOURCEDIR "/test/fileprovider/live_gate_l1.sh"));
        QVERIFY(script.open(QIODevice::ReadOnly));
        QVERIFY2(script.readAll().contains("seed_notes_size=300 "), "live_gate_l1.sh's seed_notes_size differs from the seed");
    }

    void testStart_attachesBothSpacesInTheProbeDomain()
    {
        startProbe();
        QVERIFY(waitEvent(QStringLiteral("^DOMAIN_ADDED$")) >= 0);
        QVERIFY(waitEvent(QStringLiteral("^ROOT_PATH=.*/fpprobe-fake/?$")) >= 0);
        QVERIFY(waitEvent(QStringLiteral("^CONNECTED$")) >= 0);
        QVERIFY(waitEvent(QStringLiteral("^SPACE_STARTED space=alpha root=fp")) >= 0);
        QVERIFY(waitEvent(QStringLiteral("^SPACE_STARTED space=beta root=fp")) >= 0);
        QVERIFY(waitEvent(QStringLiteral("^ATTACHED space=alpha id=fpprobe-alpha path=.*/fpprobe-fake/Alpha/$")) >= 0);
        QVERIFY(waitEvent(QStringLiteral("^ATTACHED space=beta id=fpprobe-beta path=.*/fpprobe-fake/Beta/$")) >= 0);
        QCOMPARE(count(QStringLiteral("^READY$")), 1);
        QVERIFY(loopback()->rootPath().endsWith(QStringLiteral("/fpprobe-fake/")));
        // DomainController's own scan after each start
        QVERIFY(waitEvent(QStringLiteral("^SCAN_DONE space=alpha n=\\d+ error=None$")) >= 0);
        QVERIFY(waitEvent(QStringLiteral("^SCAN_DONE space=beta n=\\d+ error=None$")) >= 0);
    }

    void testStart_readyOnlyAfterBothSpacesStarted()
    {
        // the server can't list Alpha: its attach completes, its start fails, no READY
        _probe->fakeAm()->errorPaths().insert(QStringLiteral("alpha"), 503);
        _probe->start();
        QVERIFY(waitEvent(QStringLiteral("^SPACE_START_FAILED space=alpha ")) >= 0);
        QVERIFY(waitEvent(QStringLiteral("^SPACE_STARTED space=beta ")) >= 0);
        QCOMPARE(count(QStringLiteral("^READY$")), 0);
        QCOMPARE(count(QStringLiteral("^SPACE_STARTED space=alpha ")), 0);

        // the server is back; going online again restarts the Space
        _probe->fakeAm()->errorPaths().clear();
        command(QStringLiteral("offline alpha"));
        command(QStringLiteral("online alpha"));
        QVERIFY(waitEvent(QStringLiteral("^SPACE_STARTED space=alpha root=fp")) >= 0);
        QVERIFY(waitEvent(QStringLiteral("^READY$")) >= 0);
        QCOMPARE(names(enumerate(rootContainerId())->items), (QStringList{QStringLiteral("Alpha"), QStringLiteral("Beta")}));
    }

    void testHello_theProbeDomainIsAccepted()
    {
        startProbe();
        bool ok = false;
        Error error;
        extensionSide()->hello(DomainController::protocolVersion, FakeServerProbe::domainId(), [&](const Error &e, bool accepted, const QString &) {
            error = e;
            ok = accepted;
        });
        QVERIFY(!error);
        QVERIFY(ok);
        QVERIFY(waitEvent(QStringLiteral("^HELLO version=1 ok=1 error=None$")) >= 0);

        extensionSide()->hello(DomainController::protocolVersion, QStringLiteral("some-other-domain"), [&](const Error &e, bool accepted, const QString &) {
            error = e;
            ok = accepted;
        });
        QVERIFY(error);
        QVERIFY(!ok);
    }

    void testEnumerate_rootSpacesBigFolderAndClashes()
    {
        startProbe();
        const auto root = enumerate(rootContainerId());
        QVERIFY(root->done);
        QVERIFY(!root->error);
        QCOMPARE(names(root->items), (QStringList{QStringLiteral("Alpha"), QStringLiteral("Beta")}));

        const Item alpha = spaceRoot(QStringLiteral("Alpha"));
        const auto alphaPage = enumerate(alpha.id);
        QVERIFY(!alphaPage->error);
        QCOMPARE(names(alphaPage->items),
            (QStringList{QStringLiteral("big"), QStringLiteral("clash"), QStringLiteral("docs"), QStringLiteral("media"), QStringLiteral("readme.txt")}));

        const Item big = *named(alphaPage->items, QStringLiteral("big"));
        const int before = count(QStringLiteral("^ENUMERATED container=%1 ").arg(big.id));
        int pages = 0;
        const QList<Item> entries = enumerateAll(big.id, &pages);
        QCOMPARE(entries.size(), FakeServerProbe::bigFolderEntries);
        QCOMPARE(pages, (FakeServerProbe::bigFolderEntries + 199) / 200);
        QCOMPARE(count(QStringLiteral("^ENUMERATED container=%1 items=\\d+ next=[01] error=None ms=\\d+$").arg(big.id)) - before, pages);
        QCOMPARE(count(QStringLiteral("^ENUMERATE container=%1 page=first$").arg(big.id)), 1);

        const Item clash = *named(alphaPage->items, QStringLiteral("clash"));
        const auto clashPage = enumerate(clash.id);
        QVERIFY(!clashPage->error);
        QCOMPARE(clashPage->items.size(), 2);
        const QString withheld = command(QStringLiteral("withheld alpha"));
        QVERIFY2(withheld.startsWith(QStringLiteral("WITHHELD space=alpha count=2 names=")), qPrintable(withheld));
        QCOMPARE(command(QStringLiteral("withheld beta")), QStringLiteral("WITHHELD space=beta count=0 names="));
    }

    void testFetch_bytesOfTheFakeServerWithItsChecksum()
    {
        startProbe();
        const Item alpha = spaceRoot(QStringLiteral("Alpha"));
        const Item readme = *named(enumerate(alpha.id)->items, QStringLiteral("readme.txt"));

        QTemporaryFile file;
        QVERIFY(file.open());
        auto done = std::make_shared<std::pair<bool, Error>>();
        extensionSide()->fetchContents(readme.id, {}, ::dup(file.handle()), QStringLiteral("t1"), [done](const Error &error, const Item &) {
            done->first = true;
            done->second = error;
        });
        QVERIFY(QTest::qWaitFor([done] { return done->first; }, 10s));
        QVERIFY2(!done->second, qPrintable(done->second.message));
        file.seek(0);
        QCOMPARE(file.readAll(), QByteArray(1000, 'R'));
        QVERIFY(waitEvent(QStringLiteral("^FETCH id=%1$").arg(readme.id)) >= 0);
        QVERIFY(waitEvent(QStringLiteral("^FETCHED id=%1 size=1000 error=None ms=\\d+$").arg(readme.id)) >= 0);

        // the download validates the server's checksum: a wrong one fails it
        _probe->fakeAm()->setOverride([am = _probe->fakeAm()](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (op != QNetworkAccessManager::GetOperation) {
                return nullptr;
            }
            auto *reply = new FakeGetReply(am->currentRemoteState(), op, request, am);
            reply->setRawHeader("OC-Checksum", "SHA1:0000000000000000000000000000000000000000");
            return reply;
        });
        QTemporaryFile second;
        QVERIFY(second.open());
        auto failed = std::make_shared<std::pair<bool, Error>>();
        extensionSide()->fetchContents(readme.id, {}, ::dup(second.handle()), QStringLiteral("t2"), [failed](const Error &error, const Item &) {
            failed->first = true;
            failed->second = error;
        });
        QVERIFY(QTest::qWaitFor([failed] { return failed->first; }, 10s));
        QVERIFY(failed->second);
    }

    void testCommands_remoteChangesReachTheWorkingSetAfterAScan()
    {
        startProbe();
        QVERIFY(waitEvent(QStringLiteral("^SCAN_DONE space=alpha ")) >= 0);
        const Item alpha = spaceRoot(QStringLiteral("Alpha"));
        const Item docs = *named(enumerate(alpha.id)->items, QStringLiteral("docs"));
        const Item readme = *named(enumerate(alpha.id)->items, QStringLiteral("readme.txt"));
        // listed, so the scanner walks it
        QVERIFY(!enumerate(docs.id)->error);

        QByteArray from = anchor();
        QCOMPARE(command(QStringLiteral("add alpha docs/new.txt 10 x")), QStringLiteral("CHANGED add alpha/docs/new.txt"));
        QVERIFY(scanAndWait(QStringLiteral("alpha")));
        auto changes = changesSince(from);
        QVERIFY(!changes->error);
        const auto added = named(changes->updated, QStringLiteral("new.txt"));
        QVERIFY(added);
        QCOMPARE(added->parentId, docs.id);
        QCOMPARE(added->size, 10);
        QVERIFY(waitEvent(QStringLiteral("^SIGNAL container=%1$").arg(workingSetId())) >= 0);

        from = changes->newAnchor;
        QCOMPARE(command(QStringLiteral("edit alpha docs/notes.txt")), QStringLiteral("CHANGED edit alpha/docs/notes.txt"));
        QVERIFY(scanAndWait(QStringLiteral("alpha")));
        changes = changesSince(from);
        const auto edited = named(changes->updated, QStringLiteral("notes.txt"));
        QVERIFY(edited);
        QCOMPARE(edited->size, 301);
        QCOMPARE(command(QStringLiteral("info alpha docs/notes.txt")),
            QStringLiteral("INFO space=alpha path=docs/notes.txt type=file size=301 sha1=%1 id=%2 etag=%3")
                .arg(QString::fromLatin1(FakeServerProbe::contentSha1(301, 'O')), edited->id,
                    QString::fromUtf8(_probe->fakeAm()->currentRemoteState().find(QStringLiteral("alpha/docs/notes.txt"))->etag)));

        from = changes->newAnchor;
        QCOMPARE(command(QStringLiteral("rename alpha docs/new.txt renamed.txt")), QStringLiteral("CHANGED rename alpha/docs/new.txt alpha/docs/renamed.txt"));
        QVERIFY(scanAndWait(QStringLiteral("alpha")));
        changes = changesSince(from);
        const auto renamed = named(changes->updated, QStringLiteral("renamed.txt"));
        QVERIFY(renamed);
        QCOMPARE(renamed->id, added->id);

        from = changes->newAnchor;
        QCOMPARE(command(QStringLiteral("move alpha docs/renamed.txt /")), QStringLiteral("CHANGED move alpha/docs/renamed.txt alpha/renamed.txt"));
        QVERIFY(scanAndWait(QStringLiteral("alpha")));
        changes = changesSince(from);
        const auto moved = named(changes->updated, QStringLiteral("renamed.txt"));
        QVERIFY(moved);
        QCOMPARE(moved->id, added->id);
        QCOMPARE(moved->parentId, alpha.id);

        from = changes->newAnchor;
        QCOMPARE(command(QStringLiteral("delete alpha readme.txt")), QStringLiteral("CHANGED delete alpha/readme.txt"));
        QVERIFY(scanAndWait(QStringLiteral("alpha")));
        changes = changesSince(from);
        QVERIFY(changes->deletedIds.contains(readme.id));

        // a directory, then a move into it
        QCOMPARE(command(QStringLiteral("add beta inbox/")), QStringLiteral("CHANGED add beta/inbox/"));
        QCOMPARE(command(QStringLiteral("move beta welcome.txt inbox")), QStringLiteral("CHANGED move beta/welcome.txt beta/inbox/welcome.txt"));
        QVERIFY(_probe->fakeAm()->currentRemoteState().find(QStringLiteral("beta/inbox/welcome.txt")));
        QVERIFY(_probe->fakeAm()->currentRemoteState().find(QStringLiteral("beta/inbox"))->isDir);
    }

    void testScan_bothSpacesAndThePassToWaitFor()
    {
        startProbe();
        // DomainController's own scans after the starts are over
        QVERIFY(waitEvent(QStringLiteral("^SCAN_DONE space=alpha ")) >= 0);
        QVERIFY(waitEvent(QStringLiteral("^SCAN_DONE space=beta ")) >= 0);
        QTest::qWait(100);

        const QRegularExpression requested(QStringLiteral("^SCAN_REQUESTED space=(alpha|beta) wait_for=(\\d+)$"));
        const int mark = _events.size();
        _probe->handleCommand(QStringLiteral("scan"));
        QCOMPARE(_events.size(), mark + 2);
        const auto alpha = requested.match(_events.at(mark));
        const auto beta = requested.match(_events.at(mark + 1));
        QVERIFY(alpha.hasMatch() && alpha.captured(1) == QLatin1String("alpha"));
        QVERIFY(beta.hasMatch() && beta.captured(1) == QLatin1String("beta"));
        QVERIFY(waitEvent(QStringLiteral("^SCAN_DONE space=alpha n=%1 error=None$").arg(alpha.captured(2)), mark) >= 0);
        QVERIFY(waitEvent(QStringLiteral("^SCAN_DONE space=beta n=%1 error=None$").arg(beta.captured(2)), mark) >= 0);

        // the first request starts a pass; the second, made while it runs, waits for the follow-up
        const int second = _events.size();
        _probe->handleCommand(QStringLiteral("scan alpha"));
        _probe->handleCommand(QStringLiteral("scan alpha"));
        const auto first = requested.match(_events.value(second));
        const auto next = requested.match(_events.value(second + 1));
        QVERIFY(first.hasMatch() && next.hasMatch());
        QCOMPARE(first.captured(2).toInt(), alpha.captured(2).toInt() + 1);
        QCOMPARE(next.captured(2).toInt(), first.captured(2).toInt() + 1);
        QVERIFY(waitEvent(QStringLiteral("^SCAN_DONE space=alpha n=%1 error=None$").arg(next.captured(2)), second) >= 0);
    }

    void testCommands_errorsChangeNothing()
    {
        // before start(): no Space has a backend
        QCOMPARE(command(QStringLiteral("scan alpha")), QStringLiteral("ERROR command scan: Space alpha has no backend"));
        startProbe();
        const FileInfo before = _probe->fakeAm()->currentRemoteState();

        const QStringList bad = {
            QStringLiteral("frobnicate"),
            QStringLiteral("add"),
            QStringLiteral("add gamma x.txt"),
            QStringLiteral("add alpha ../x.txt"),
            QStringLiteral("add alpha a//b.txt"),
            QStringLiteral("add alpha nodir/x.txt"),
            QStringLiteral("add alpha readme.txt"),
            QStringLiteral("add alpha x.txt notasize"),
            QStringLiteral("add alpha dir/ 10"),
            QStringLiteral("edit alpha docs"),
            QStringLiteral("edit alpha missing.txt"),
            QStringLiteral("rename alpha readme.txt"),
            QStringLiteral("rename alpha readme.txt docs/x.txt"),
            QStringLiteral("rename alpha docs/report.txt notes.txt"),
            QStringLiteral("move alpha docs docs"),
            QStringLiteral("move alpha docs docs/sub"),
            QStringLiteral("move alpha readme.txt nowhere"),
            QStringLiteral("move alpha docs/notes.txt docs"),
            QStringLiteral("delete alpha missing.txt"),
            QStringLiteral("delete alpha readme.txt extra"),
            QStringLiteral("scan gamma"),
            QStringLiteral("offline alpha beta"),
            QStringLiteral("info alpha missing.txt"),
            QStringLiteral("withheld gamma"),
        };
        for (const auto &line : bad) {
            const QString reply = command(line);
            QVERIFY2(reply.startsWith(QStringLiteral("ERROR command ")), qPrintable(line + QStringLiteral(" -> ") + reply));
        }
        QVERIFY(_probe->fakeAm()->currentRemoteState() == before);
        // blank lines are no commands
        QCOMPARE(command(QStringLiteral("   ")), QString());
    }

    void testOfflineOnline_hostStateOfTheSpace()
    {
        startProbe();
        const Item alpha = spaceRoot(QStringLiteral("Alpha"));
        const Item docs = *named(enumerate(alpha.id)->items, QStringLiteral("docs"));
        const Item beta = spaceRoot(QStringLiteral("Beta"));

        QCOMPARE(command(QStringLiteral("offline alpha")), QStringLiteral("HOST_STATE space=alpha state=Offline"));
        const auto offline = enumerate(docs.id);
        QVERIFY(offline->done);
        QCOMPARE(offline->error.code, ErrorCode::ServerUnreachable);
        // the other Space is unaffected
        QVERIFY(!enumerate(beta.id)->error);

        loopback()->clearCalls();
        QCOMPARE(command(QStringLiteral("online alpha")), QStringLiteral("HOST_STATE space=alpha state=Online"));
        QVERIFY(loopback()->calls().contains(QStringLiteral("reconnectDomain()")));
        QVERIFY(loopback()->calls().contains(QStringLiteral("signalErrorResolved(ServerUnreachable)")));
        QVERIFY(waitEvent(QStringLiteral("^RECONNECT_DOMAIN$")) >= 0);
        QVERIFY(waitEvent(QStringLiteral("^ERROR_RESOLVED code=ServerUnreachable$")) >= 0);
        QVERIFY(!enumerate(docs.id)->error);

        // no argument: both
        const int mark = _events.size();
        _probe->handleCommand(QStringLiteral("offline"));
        QCOMPARE(_events.mid(mark, 2),
            (QStringList{QStringLiteral("HOST_STATE space=alpha state=Offline"), QStringLiteral("HOST_STATE space=beta state=Offline")}));
    }

    void testInfoStallAndQuit()
    {
        startProbe();
        QCOMPARE(command(QStringLiteral("info beta deep")),
            QStringLiteral("INFO space=beta path=deep type=dir size=0 sha1=- id=%1 etag=%2")
                .arg(QString::fromUtf8(_probe->fakeAm()->currentRemoteState().find(QStringLiteral("beta/deep"))->fileId),
                    QString::fromUtf8(_probe->fakeAm()->currentRemoteState().find(QStringLiteral("beta/deep"))->etag)));
        QCOMPARE(command(QStringLiteral("INFO alpha /media/large.bin/")).section(QLatin1Char(' '), 0, 5),
            QStringLiteral("INFO space=alpha path=media/large.bin type=file size=1048576 sha1=%1")
                .arg(QString::fromLatin1(FakeServerProbe::contentSha1(1024 * 1024, 'L'))));

        command(QStringLiteral("stall"));
        QTest::qWait(200);
        const auto match = QRegularExpression(QStringLiteral("^STALL max_gap_ms=(\\d+) window_ms=(\\d+) ticks=(\\d+)$")).match(command(QStringLiteral("stall")));
        QVERIFY(match.hasMatch());
        QVERIFY(match.captured(1).toInt() >= FakeServerProbe::heartbeatInterval.count() / 2);
        QVERIFY(match.captured(2).toInt() >= 200);
        QVERIFY(match.captured(3).toInt() >= 2);

        QSignalSpy quit(_probe.get(), &FakeServerProbe::quitRequested);
        QCOMPARE(command(QStringLiteral("quit")), QStringLiteral("BYE"));
        QCOMPARE(quit.count(), 1);
    }

    /// exists: QFileInfo::exists() on a Space's folder, on the main thread, timed (F1, F2: whether that stalls on a real domain).
    void testExists_looksAtTheSpacesFolderOnTheMainThreadTimed()
    {
        startProbe();
        const int attachedAt = waitEvent(QStringLiteral("^ATTACHED space=alpha "));
        QVERIFY(attachedAt >= 0);
        const QString path = _events.at(attachedAt).section(QStringLiteral(" path="), 1);
        QVERIFY(path.endsWith(QStringLiteral("/fpprobe-fake/Alpha/")));
        const QString reply = command(QStringLiteral("exists alpha"));
        const auto match = QRegularExpression(QStringLiteral("^EXISTS space=alpha exists=([01]) ms=(\\d+) when=command path=(.*)$")).match(reply);
        QVERIFY2(match.hasMatch(), qPrintable(reply));
        QCOMPARE(match.captured(1), QFileInfo::exists(path) ? QStringLiteral("1") : QStringLiteral("0"));
        // the loopback host answers from a plain directory at once
        QVERIFY(match.captured(2).toInt() < 1000);
        QCOMPARE(match.captured(3), path);
        // the folder's path may hold blanks: it is the last field
        QVERIFY(command(QStringLiteral("EXISTS beta")).startsWith(QStringLiteral("EXISTS space=beta exists=")));
        // no Space, more than one, or one that is not the probe's: an error, nothing looked at
        for (const auto &line : {QStringLiteral("exists"), QStringLiteral("exists gamma"), QStringLiteral("exists alpha beta")}) {
            QVERIFY2(command(line).startsWith(QStringLiteral("ERROR command exists: ")), qPrintable(line));
        }
        QCOMPARE(count(QStringLiteral("^EXISTS ")), 2);
        QCOMPARE(count(QStringLiteral(" when=attach ")), 0);
    }

    /// setExistsOnAttach(): the check of that Space's folder runs once, right after its ATTACHED line, before the event loop runs again.
    void testExists_onAttachRightAfterTheSpaceIsAttached()
    {
        _probe->setExistsOnAttach(QStringLiteral("beta"));
        startProbe();
        const int attachedAt = waitEvent(QStringLiteral("^ATTACHED space=beta "));
        QVERIFY(attachedAt >= 0);
        QVERIFY(attachedAt + 1 < _events.size());
        QVERIFY2(QRegularExpression(QStringLiteral("^EXISTS space=beta exists=[01] ms=\\d+ when=attach path=.*/fpprobe-fake/Beta/$")).match(_events.at(attachedAt + 1)).hasMatch(),
            qPrintable(_events.at(attachedAt + 1)));
        QCOMPARE(count(QStringLiteral("^EXISTS ")), 1);
        QCOMPARE(count(QStringLiteral("^EXISTS space=alpha ")), 0);
    }

    void testItemCommands_evictDownloadPinAndUnpinTheStoredItem()
    {
        startProbe();
        const Item report = listedReport();
        QVERIFY(!report.id.isEmpty());

        loopback()->clearCalls();
        QCOMPARE(command(QStringLiteral("evict alpha docs/report.txt")),
            QStringLiteral("EVICT space=alpha path=docs/report.txt id=%1 error=None message=").arg(report.id));
        QCOMPARE(command(QStringLiteral("download alpha /docs/report.txt/")), QStringLiteral("DOWNLOAD space=alpha path=docs/report.txt id=%1").arg(report.id));
        QCOMPARE(loopback()->calls(), (QStringList{QStringLiteral("evictItem(%1)").arg(report.id), QStringLiteral("requestDownload(%1)").arg(report.id)}));

        // through DomainController's routing, as the extension's action would arrive; the backend decides
        const QRegularExpression pinned(QStringLiteral("^PIN space=alpha path=docs/report.txt id=%1 error=\\w+ message=").arg(QRegularExpression::escape(report.id)));
        const int mark = _events.size();
        _probe->handleCommand(QStringLiteral("pin alpha docs/report.txt"));
        QVERIFY(waitEvent(pinned.pattern(), mark) >= 0);
        const int unpinMark = _events.size();
        _probe->handleCommand(QStringLiteral("unpin alpha docs/report.txt"));
        QVERIFY(waitEvent(QStringLiteral("^UNPIN space=alpha path=docs/report.txt id=%1 error=\\w+ message=").arg(QRegularExpression::escape(report.id)), unpinMark) >= 0);

        // only what the system listed: the store doesn't know the rest
        QCOMPARE(command(QStringLiteral("evict alpha docs/none.txt")),
            QStringLiteral("ERROR command evict: alpha/docs/none.txt is not in the item store (list its directory first)"));
        QCOMPARE(command(QStringLiteral("pin beta deep/a/b/c/leaf.txt")),
            QStringLiteral("ERROR command pin: beta/deep/a/b/c/leaf.txt is not in the item store (list its directory first)"));
        QCOMPARE(command(QStringLiteral("download alpha docs/report.txt extra")), QStringLiteral("ERROR command download: expected <space> <path>"));
        QCOMPARE(command(QStringLiteral("unpin gamma x")).left(27), QStringLiteral("ERROR command unpin: no Spa"));
        // the pin and unpin themselves (W5-A): the new pin state signalled, the pinned item's download asked for
        QCOMPARE(loopback()->calls(),
            (QStringList{QStringLiteral("evictItem(%1)").arg(report.id), QStringLiteral("requestDownload(%1)").arg(report.id),
                QStringLiteral("signalEnumerator(%1)").arg(workingSetId()), QStringLiteral("requestDownload(%1)").arg(report.id),
                QStringLiteral("signalEnumerator(%1)").arg(workingSetId())}));
    }

    void testPinActionIds_areTheExtensionsActions()
    {
        QFile plist(QStringLiteral(SOURCEDIR "/shell_integration/MacOSX/OwnCloudFileProvider/FileProviderExt/Info.plist"));
        QVERIFY(plist.open(QIODevice::ReadOnly));
        const QByteArray text = plist.readAll();
        for (const auto &id : {FakeServerProbe::pinActionId(), FakeServerProbe::unpinActionId()}) {
            QVERIFY2(text.contains(QByteArray("<string>" + id.toUtf8() + "</string>")), qPrintable(id));
        }
    }

    void testMaterialized_theSetTheExtensionReportedLast()
    {
        startProbe();
        const Item alpha = spaceRoot(QStringLiteral("Alpha"));
        const QList<Item> top = enumerate(alpha.id)->items;
        const Item docs = *named(top, QStringLiteral("docs"));
        const Item readme = *named(top, QStringLiteral("readme.txt"));
        const Item report = *named(enumerate(docs.id)->items, QStringLiteral("report.txt"));

        int mark = _events.size();
        _probe->handleCommand(QStringLiteral("materialized"));
        QCOMPARE(_events.mid(mark),
            (QStringList{QStringLiteral("MATERIALIZED_SET space=alpha count=0 paths="), QStringLiteral("MATERIALIZED_SET space=beta count=0 paths=")}));

        int replies = 0;
        extensionSide()->materializedItemsChanged({report.id, readme.id}, false, [&replies] { ++replies; });
        extensionSide()->materializedItemsChanged({docs.id, alpha.id}, true, [&replies] { ++replies; });
        QCOMPARE(replies, 2);
        QVERIFY(waitEvent(QStringLiteral("^MATERIALIZED count=2 last=0$")) >= 0);
        QVERIFY(waitEvent(QStringLiteral("^MATERIALIZED count=2 last=1$")) >= 0);
        QCOMPARE(command(QStringLiteral("materialized ALPHA")), QStringLiteral("MATERIALIZED_SET space=alpha count=4 paths=/|docs|docs/report.txt|readme.txt"));
        QCOMPARE(command(QStringLiteral("materialized beta")), QStringLiteral("MATERIALIZED_SET space=beta count=0 paths="));

        // a later set replaces it; an empty last batch clears it
        extensionSide()->materializedItemsChanged({readme.id}, true, [&replies] { ++replies; });
        QCOMPARE(command(QStringLiteral("materialized alpha")), QStringLiteral("MATERIALIZED_SET space=alpha count=1 paths=readme.txt"));
        extensionSide()->materializedItemsChanged({}, true, [&replies] { ++replies; });
        QCOMPARE(command(QStringLiteral("materialized alpha")), QStringLiteral("MATERIALIZED_SET space=alpha count=0 paths="));
        QCOMPARE(command(QStringLiteral("materialized gamma")), QStringLiteral("ERROR command materialized: expected [alpha|beta]"));
    }

    void testSignoutAndPause_hostStatesOfOneSpace()
    {
        startProbe();
        const Item alpha = spaceRoot(QStringLiteral("Alpha"));
        const Item docs = *named(enumerate(alpha.id)->items, QStringLiteral("docs"));
        const Item beta = spaceRoot(QStringLiteral("Beta"));
        const Item deep = *named(enumerate(beta.id)->items, QStringLiteral("deep"));

        QCOMPARE(command(QStringLiteral("signout alpha")), QStringLiteral("HOST_STATE space=alpha state=SignedOut"));
        QCOMPARE(enumerate(docs.id)->error.code, ErrorCode::NotAuthenticated);
        QVERIFY(!enumerate(deep.id)->error);

        QCOMPARE(command(QStringLiteral("pause beta")), QStringLiteral("HOST_STATE space=beta state=Paused"));
        QVERIFY(enumerate(deep.id)->error);

        const int mark = _events.size();
        _probe->handleCommand(QStringLiteral("online"));
        QCOMPARE(_events.mid(mark, 1), QStringList{QStringLiteral("HOST_STATE space=alpha state=Online")});
        QVERIFY(waitEvent(QStringLiteral("^HOST_STATE space=beta state=Online$"), mark) >= 0);
        QVERIFY(!enumerate(docs.id)->error);
        QVERIFY(!enumerate(deep.id)->error);
    }

    void testUploads_recordTheBytesAndHonourIfMatch()
    {
        startProbe();

        // one repeated byte: served as uploaded
        const QByteArray uniform(5, 'x');
        auto put = http("PUT", QStringLiteral("alpha/up.txt"), uniform);
        QVERIFY(put.finished);
        QCOMPARE(put.status, 200);
        QCOMPARE(command(QStringLiteral("info alpha up.txt")).section(QLatin1Char(' '), 4, 5), QStringLiteral("size=5 sha1=%1").arg(sha1Hex(uniform)));
        QVERIFY(command(QStringLiteral("info alpha up.txt")).endsWith(QStringLiteral(" uploaded=%1").arg(sha1Hex(uniform))));
        QCOMPARE(http("GET", QStringLiteral("alpha/up.txt")).body, uniform);
        const FileInfo *file = _probe->fakeAm()->currentRemoteState().find(QStringLiteral("alpha/up.txt"));
        QCOMPARE(file->checksums, "SHA1:" + sha1Hex(uniform).toLatin1());

        // other bytes: the record tells
        const QByteArray mixed("abc");
        QCOMPARE(http("PUT", QStringLiteral("alpha/up.txt"), mixed, "\"" + file->etag + "\"").status, 200);
        const QString info = command(QStringLiteral("info alpha up.txt"));
        QVERIFY2(info.endsWith(QStringLiteral(" uploaded=%1").arg(sha1Hex(mixed))), qPrintable(info));
        QVERIFY2(!info.contains(QStringLiteral(" sha1=%1 ").arg(sha1Hex(mixed))), qPrintable(info));

        // If-Match: an old etag is refused, nothing changes
        QCOMPARE(http("PUT", QStringLiteral("alpha/up.txt"), uniform, "\"stale\"").status, 412);
        QVERIFY(command(QStringLiteral("info alpha up.txt")).endsWith(QStringLiteral(" uploaded=%1").arg(sha1Hex(mixed))));
        QCOMPARE(http("PUT", QStringLiteral("alpha/never.txt"), uniform, "\"any\"").status, 412);

        // empty, into a missing directory, onto a directory
        QCOMPARE(http("PUT", QStringLiteral("alpha/empty.txt"), {}).status, 200);
        QCOMPARE(command(QStringLiteral("info alpha empty.txt")).section(QLatin1Char(' '), 4, 4), QStringLiteral("size=0"));
        QVERIFY(command(QStringLiteral("info alpha empty.txt")).endsWith(QStringLiteral(" uploaded=%1").arg(sha1Hex({}))));
        QCOMPARE(http("GET", QStringLiteral("alpha/empty.txt")).body, QByteArray());
        QCOMPARE(http("PUT", QStringLiteral("alpha/nodir/x.txt"), uniform).status, 409);
        QCOMPARE(http("PUT", QStringLiteral("alpha/docs"), uniform).status, 409);

        // the list shows both checksums and the ids, names with spaces too
        QCOMPARE(http("PUT", QStringLiteral("alpha/docs/a b (conflicted copy).txt"), QByteArray(3, 'q')).status, 200);
        const auto idOf = [this](const QString &path) { return QString::fromUtf8(_probe->fakeAm()->currentRemoteState().find(path)->fileId); };
        const QString copyId = idOf(QStringLiteral("alpha/docs/a b (conflicted copy).txt"));
        QVERIFY(!copyId.isEmpty());
        // the same id as info, which takes no name with blanks
        QVERIFY(command(QStringLiteral("info alpha docs/notes.txt")).contains(QStringLiteral(" id=%1 ").arg(idOf(QStringLiteral("alpha/docs/notes.txt")))));
        const QString list = command(QStringLiteral("list alpha docs"));
        QCOMPARE(list,
            QStringLiteral("LIST space=alpha path=docs count=3 entries=f/3/%1/%1/%4/a b (conflicted copy).txt|f/300/%2/-/%5/notes.txt|f/4096/%3/-/%6/report.txt")
                .arg(sha1Hex(QByteArray(3, 'q')), QString::fromLatin1(FakeServerProbe::contentSha1(300, 'N')),
                    QString::fromLatin1(FakeServerProbe::contentSha1(4096, 'D')), copyId, idOf(QStringLiteral("alpha/docs/notes.txt")),
                    idOf(QStringLiteral("alpha/docs/report.txt"))));
        QVERIFY(command(QStringLiteral("list beta"))
                    .startsWith(QStringLiteral("LIST space=beta path=/ count=3 entries=d/0/-/-/%1/deep|d/0/-/-/%2/shared|f/500/")
                            .arg(idOf(QStringLiteral("beta/deep")), idOf(QStringLiteral("beta/shared")))));
        QCOMPARE(command(QStringLiteral("list beta /")).section(QLatin1Char(' '), 0, 3), QStringLiteral("LIST space=beta path=/ count=3"));

        // a server-side edit replaces the uploaded bytes
        command(QStringLiteral("edit alpha up.txt 7 e"));
        QVERIFY(!command(QStringLiteral("info alpha up.txt")).contains(QStringLiteral("uploaded=")));

        QCOMPARE(command(QStringLiteral("list alpha docs/report.txt")), QStringLiteral("ERROR command list: no directory alpha/docs/report.txt"));
        QCOMPARE(command(QStringLiteral("list")), QStringLiteral("ERROR command list: expected <space> [<dir>]"));
        QCOMPARE(command(QStringLiteral("list gamma")).left(28), QStringLiteral("ERROR command list: no Space"));
    }

    void testFail_aStatusForOnePathAndOptionallyOneVerb()
    {
        startProbe();
        // every verb
        QCOMPARE(command(QStringLiteral("fail alpha full.bin 507")), QStringLiteral("FAIL space=alpha path=full.bin status=507 verb=*"));
        QCOMPARE(http("PUT", QStringLiteral("alpha/full.bin"), QByteArray(4, 'f')).status, 507);
        QCOMPARE(http("PROPFIND", QStringLiteral("alpha/full.bin")).status, 507);
        QVERIFY(!_probe->fakeAm()->currentRemoteState().find(QStringLiteral("alpha/full.bin")));
        QCOMPARE(http("PUT", QStringLiteral("alpha/other.bin"), QByteArray(4, 'f')).status, 200);

        // only PUT, as a full quota does: the PROPFIND before it is answered as usual
        QCOMPARE(command(QStringLiteral("fail alpha full.bin 507 put")), QStringLiteral("FAIL space=alpha path=full.bin status=507 verb=PUT"));
        QVERIFY(http("PROPFIND", QStringLiteral("alpha/full.bin")).status != 507);
        QCOMPARE(http("PUT", QStringLiteral("alpha/full.bin"), QByteArray(4, 'f')).status, 507);
        QVERIFY(!_probe->fakeAm()->currentRemoteState().find(QStringLiteral("alpha/full.bin")));
        QVERIFY2(_probe->fakeAm()->errorPaths().isEmpty(), "one verb replaces the every-verb failure");
        QCOMPARE(command(QStringLiteral("fail alpha other.bin 403 DELETE")), QStringLiteral("FAIL space=alpha path=other.bin status=403 verb=DELETE"));
        QCOMPARE(http("DELETE", QStringLiteral("alpha/other.bin")).status, 403);
        QVERIFY(_probe->fakeAm()->currentRemoteState().find(QStringLiteral("alpha/other.bin")));
        QCOMPARE(http("GET", QStringLiteral("alpha/other.bin")).status, 200);

        // off ends either kind
        QCOMPARE(command(QStringLiteral("fail alpha full.bin OFF")), QStringLiteral("FAIL space=alpha path=full.bin status=off verb=*"));
        QCOMPARE(command(QStringLiteral("fail alpha other.bin off")), QStringLiteral("FAIL space=alpha path=other.bin status=off verb=*"));
        QCOMPARE(http("PUT", QStringLiteral("alpha/full.bin"), QByteArray(4, 'f')).status, 200);
        QCOMPARE(http("DELETE", QStringLiteral("alpha/other.bin")).status, 204);

        for (const auto &bad : {QStringLiteral("fail alpha x.bin 200"), QStringLiteral("fail alpha x.bin 600"), QStringLiteral("fail alpha x.bin abc"),
                 QStringLiteral("fail alpha x.bin"), QStringLiteral("fail alpha x.bin 507 P-UT"), QStringLiteral("fail alpha x.bin 507 PUT extra")}) {
            QVERIFY2(command(bad).startsWith(QStringLiteral("ERROR command fail: ")), qPrintable(bad));
        }
        QVERIFY(_probe->fakeAm()->errorPaths().isEmpty());
    }

    void testDelete_honoursIfMatch()
    {
        startProbe();
        const FileInfo *notes = _probe->fakeAm()->currentRemoteState().find(QStringLiteral("alpha/docs/notes.txt"));
        const QByteArray etag = "\"" + notes->etag + "\"";
        QCOMPARE(http("DELETE", QStringLiteral("alpha/docs/notes.txt"), {}, "\"stale\"").status, 412);
        QVERIFY(_probe->fakeAm()->currentRemoteState().find(QStringLiteral("alpha/docs/notes.txt")));
        QCOMPARE(http("DELETE", QStringLiteral("alpha/docs/gone.txt"), {}, "*").status, 412);
        QCOMPARE(http("DELETE", QStringLiteral("alpha/docs/notes.txt"), {}, etag).status, 204);
        QVERIFY(!_probe->fakeAm()->currentRemoteState().find(QStringLiteral("alpha/docs/notes.txt")));
        // without If-Match, as before
        QCOMPARE(http("DELETE", QStringLiteral("alpha/docs/report.txt")).status, 204);
    }

    void testHold_delaysOneKindOfWriteCall()
    {
        startProbe();
        const Item report = listedReport();
        QVERIFY(!report.id.isEmpty());

        QCOMPARE(command(QStringLiteral("hold delete 300")), QStringLiteral("HOLD call=delete ms=300"));
        QElapsedTimer timer;
        timer.start();
        auto done = std::make_shared<std::pair<bool, Error>>();
        extensionSide()->deleteItem(report.id, {}, 0, [done](const Error &error) {
            done->first = true;
            done->second = error;
        });
        QVERIFY(waitEvent(QStringLiteral("^HELD call=delete id=%1 ms=300$").arg(QRegularExpression::escape(report.id))) >= 0);
        QVERIFY(!done->first);
        QCOMPARE(count(QStringLiteral("^DELETE ")), 0);
        QVERIFY(QTest::qWaitFor([done] { return done->first; }, 10s));
        QVERIFY2(timer.elapsed() >= 290, qPrintable(QString::number(timer.elapsed())));
        QVERIFY(waitEvent(QStringLiteral("^DELETE id=%1 error=").arg(QRegularExpression::escape(report.id))) >= 0);

        // another kind is not held; 0 ends the hold
        auto modified = std::make_shared<bool>(false);
        Item item = report;
        extensionSide()->modifyItem(item, {}, 0, -1, 0, QStringLiteral("m1"), [modified](const Error &, const Item &, quint64, bool) { *modified = true; });
        QVERIFY(QTest::qWaitFor([modified] { return *modified; }, 10s));
        QCOMPARE(count(QStringLiteral("^HELD call=modify ")), 0);
        QCOMPARE(command(QStringLiteral("hold delete 0")), QStringLiteral("HOLD call=delete ms=0"));
        auto again = std::make_shared<bool>(false);
        extensionSide()->deleteItem(report.id, {}, 0, [again](const Error &) { *again = true; });
        QVERIFY(QTest::qWaitFor([again] { return *again; }, 10s));
        QCOMPARE(count(QStringLiteral("^HELD ")), 1);

        for (const auto &bad : {QStringLiteral("hold"), QStringLiteral("hold delete"), QStringLiteral("hold rename 10"), QStringLiteral("hold delete -1"),
                 QStringLiteral("hold delete 120001"), QStringLiteral("hold delete 1e3")}) {
            QVERIFY2(command(bad).startsWith(QStringLiteral("ERROR command hold: expected <create|modify|delete> <ms>")), qPrintable(bad));
        }
    }

    void testHold_aHeldCallCompletesOnceWhenTheProbeGoes()
    {
        startProbe();
        QCOMPARE(command(QStringLiteral("hold create 100000")), QStringLiteral("HOLD call=create ms=100000"));
        Pipe pipe;
        QVERIFY(pipe.readFd >= 0);
        QVERIFY(::fcntl(pipe.readFd, F_SETFL, O_NONBLOCK) == 0);
        Item itemTemplate;
        itemTemplate.parentId = spaceRoot(QStringLiteral("Alpha")).id;
        itemTemplate.name = QStringLiteral("held.txt");
        auto calls = std::make_shared<QList<Error>>();
        extensionSide()->createItem(itemTemplate, 0, ::dup(pipe.writeFd), 0, QStringLiteral("c1"),
            [calls](const Error &error, const Item &, quint64, bool) { calls->append(error); });
        pipe.closeWriteEnd();
        QVERIFY(waitEvent(QStringLiteral("^HELD call=create id=.*/held.txt ms=100000$")) >= 0);
        QVERIFY(calls->isEmpty());

        _probe.reset();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);

        QCOMPARE(calls->size(), 1);
        QCOMPARE(calls->first().code, ErrorCode::ServerUnreachable);
        char byte;
        QCOMPARE(::read(pipe.readFd, &byte, 1), ssize_t(0)); // every write end closed: the held descriptor too
    }

    void testControlChannel_linesFromAPipe()
    {
        Pipe pipe;
        QVERIFY(pipe.readFd >= 0);
        ControlChannel channel(pipe.readFd);
        QSignalSpy lines(&channel, &ControlChannel::line);
        QSignalSpy closed(&channel, &ControlChannel::closed);

        QVERIFY(pipe.write("scan\r\ninfo alpha Caf\xc3\xa9.txt\n\n"));
        QVERIFY(QTest::qWaitFor([&] { return lines.count() == 2; }, 5s));
        QCOMPARE(lines.at(0).at(0).toString(), QStringLiteral("scan"));
        QCOMPARE(lines.at(1).at(0).toString(), QStringLiteral("info alpha Café.txt"));

        // a line in pieces
        QVERIFY(pipe.write("qu"));
        QTest::qWait(50);
        QCOMPARE(lines.count(), 2);
        QVERIFY(pipe.write("it\n"));
        QVERIFY(QTest::qWaitFor([&] { return lines.count() == 3; }, 5s));
        QCOMPARE(lines.at(2).at(0).toString(), QStringLiteral("quit"));

        // the end of the stream: the unterminated rest, then closed()
        QVERIFY(pipe.write("tail"));
        pipe.closeWriteEnd();
        QVERIFY(QTest::qWaitFor([&] { return closed.count() == 1; }, 5s));
        QCOMPARE(lines.count(), 4);
        QCOMPARE(lines.at(3).at(0).toString(), QStringLiteral("tail"));
        QVERIFY(channel.isClosed());
        QTest::qWait(50);
        QCOMPARE(closed.count(), 1);
    }

    void testControlChannel_drivesTheProbe()
    {
        startProbe();
        Pipe pipe;
        ControlChannel channel(pipe.readFd);
        connect(&channel, &ControlChannel::line, _probe.get(), &FakeServerProbe::handleCommand);
        const int mark = _events.size();
        QVERIFY(pipe.write("add beta from-pipe.txt 3 q\nquit\n"));
        QVERIFY(waitEvent(QStringLiteral("^CHANGED add beta/from-pipe.txt$"), mark) >= 0);
        QVERIFY(waitEvent(QStringLiteral("^BYE$"), mark) >= 0);
    }

    // --- the control commands against the fake server and the item store ---

private:
    quint64 digest() const { return serverDigest(_probe->fakeAm()->currentRemoteState()); }

    QMap<QString, QString> entries() const
    {
        QMap<QString, QString> out;
        serverEntries(_probe->fakeAm()->currentRemoteState(), {}, out);
        return out;
    }

private Q_SLOTS:
    void testCommands_directoriesKeepTheirIdsThroughRenameAndMoveAndLeaveWithTheirChildren()
    {
        startProbe();
        QVERIFY(waitEvent(QStringLiteral("^SCAN_DONE space=alpha ")) >= 0);
        const Item alpha = spaceRoot(QStringLiteral("Alpha"));
        const auto top = enumerate(alpha.id)->items;
        const Item docs = *named(top, QStringLiteral("docs"));
        const Item media = *named(top, QStringLiteral("media"));
        // listed, so the scanner walks them
        QVERIFY(!enumerate(docs.id)->error);
        QVERIFY(!enumerate(media.id)->error);

        QByteArray from = anchor();
        QCOMPARE(command(QStringLiteral("add alpha docs/sub/")), QStringLiteral("CHANGED add alpha/docs/sub/"));
        QCOMPARE(command(QStringLiteral("add alpha docs/sub/inner.txt 5 i")), QStringLiteral("CHANGED add alpha/docs/sub/inner.txt"));
        QVERIFY(_probe->fakeAm()->currentRemoteState().find(QStringLiteral("alpha/docs/sub"))->isDir);
        QVERIFY(scanAndWait(QStringLiteral("alpha")));
        auto changes = changesSince(from);
        QVERIFY(!changes->error);
        const auto sub = named(changes->updated, QStringLiteral("sub"));
        QVERIFY(sub);
        QVERIFY(sub->isDir);
        QCOMPARE(sub->parentId, docs.id);
        auto inside = enumerate(sub->id);
        QVERIFY(!inside->error);
        QCOMPARE(names(inside->items), (QStringList{QStringLiteral("inner.txt")}));
        const Item inner = inside->items.first();
        QCOMPARE(inner.size, 5);

        // a directory renamed: the same id, its child untouched
        from = changesSince(from)->newAnchor;
        QCOMPARE(command(QStringLiteral("rename alpha docs/sub subx")), QStringLiteral("CHANGED rename alpha/docs/sub alpha/docs/subx"));
        QVERIFY(!_probe->fakeAm()->currentRemoteState().find(QStringLiteral("alpha/docs/sub")));
        QVERIFY(_probe->fakeAm()->currentRemoteState().find(QStringLiteral("alpha/docs/subx/inner.txt")));
        QVERIFY(scanAndWait(QStringLiteral("alpha")));
        changes = changesSince(from);
        const auto renamed = named(changes->updated, QStringLiteral("subx"));
        QVERIFY(renamed);
        QCOMPARE(renamed->id, sub->id);
        QCOMPARE(renamed->parentId, docs.id);
        QVERIFY(!changes->deletedIds.contains(sub->id));
        inside = enumerate(sub->id);
        QCOMPARE(names(inside->items), (QStringList{QStringLiteral("inner.txt")}));
        QCOMPARE(inside->items.first().id, inner.id);

        // moved into another directory
        from = changes->newAnchor;
        QCOMPARE(command(QStringLiteral("move alpha docs/subx media")), QStringLiteral("CHANGED move alpha/docs/subx alpha/media/subx"));
        QVERIFY(scanAndWait(QStringLiteral("alpha")));
        changes = changesSince(from);
        const auto moved = named(changes->updated, QStringLiteral("subx"));
        QVERIFY(moved);
        QCOMPARE(moved->id, sub->id);
        QCOMPARE(moved->parentId, media.id);
        QCOMPARE(enumerate(sub->id)->items.first().id, inner.id);

        // deleted with its child
        from = changes->newAnchor;
        QCOMPARE(command(QStringLiteral("delete alpha media/subx")), QStringLiteral("CHANGED delete alpha/media/subx"));
        QVERIFY(!_probe->fakeAm()->currentRemoteState().find(QStringLiteral("alpha/media/subx")));
        QVERIFY(scanAndWait(QStringLiteral("alpha")));
        changes = changesSince(from);
        QVERIFY(changes->deletedIds.contains(sub->id));
        QVERIFY2(changes->deletedIds.contains(inner.id), "the directory's child must be reported deleted too");
        QCOMPARE(names(enumerate(media.id)->items), (QStringList{QStringLiteral("large.bin")}));
    }

    void testCommands_renamingTheBigFolderKeepsItsIdAndItsFiles()
    {
        startProbe();
        QVERIFY(waitEvent(QStringLiteral("^SCAN_DONE space=alpha ")) >= 0);
        const Item alpha = spaceRoot(QStringLiteral("Alpha"));
        const Item big = *named(enumerate(alpha.id)->items, QStringLiteral("big"));
        int pages = 0;
        QCOMPARE(enumerateAll(big.id, &pages).size(), FakeServerProbe::bigFolderEntries);
        const QByteArray from = anchor();

        // 5,000 children move with their parent: one rename on the wire
        QCOMPARE(command(QStringLiteral("rename alpha big bigger")), QStringLiteral("CHANGED rename alpha/big alpha/bigger"));
        QVERIFY(scanAndWait(QStringLiteral("alpha")));
        const auto changes = changesSince(from);
        QVERIFY(!changes->error);
        const auto renamed = named(changes->updated, QStringLiteral("bigger"));
        QVERIFY(renamed);
        QCOMPARE(renamed->id, big.id);
        QVERIFY2(!changes->deletedIds.contains(big.id), "a rename is not a delete");
        QCOMPARE(enumerateAll(big.id, &pages).size(), FakeServerProbe::bigFolderEntries);
        QVERIFY(!named(enumerate(alpha.id)->items, QStringLiteral("big")));
    }

    void testCommands_acrossSpacesAreErrorsAndChangeNothing()
    {
        startProbe();
        QVERIFY(waitEvent(QStringLiteral("^SCAN_DONE space=alpha ")) >= 0);
        QVERIFY(waitEvent(QStringLiteral("^SCAN_DONE space=beta ")) >= 0);
        const Item alpha = spaceRoot(QStringLiteral("Alpha"));
        QVERIFY(!enumerate(alpha.id)->error);
        QTest::qWait(100);
        const auto before = entries();
        const quint64 beforeDigest = digest();
        const QByteArray from = anchor();

        // a path is relative to its Space; a command can't name a path of the other one
        const QStringList across = {
            QStringLiteral("move alpha readme.txt beta"),
            QStringLiteral("move alpha readme.txt /beta"),
            QStringLiteral("move alpha readme.txt ../beta"),
            QStringLiteral("move alpha readme.txt beta/shared"),
            QStringLiteral("move alpha docs beta/deep"),
            QStringLiteral("move beta welcome.txt alpha"),
            QStringLiteral("move beta welcome.txt ../alpha/docs"),
            QStringLiteral("rename alpha readme.txt ../beta/x.txt"),
            QStringLiteral("rename alpha readme.txt beta/x.txt"),
            QStringLiteral("rename alpha readme.txt .."),
            QStringLiteral("add alpha ../beta/new.txt"),
            QStringLiteral("add alpha beta/new.txt"),
            QStringLiteral("add alpha ../beta/newdir/"),
            QStringLiteral("edit alpha ../beta/welcome.txt"),
            QStringLiteral("delete alpha ../beta/welcome.txt"),
            QStringLiteral("delete alpha ../beta"),
            QStringLiteral("delete alpha .."),
            QStringLiteral("delete alpha /"),
            QStringLiteral("delete alpha ."),
            QStringLiteral("info alpha ../beta/welcome.txt"),
            // a Space root itself is no path
            QStringLiteral("delete beta /"),
            QStringLiteral("rename alpha / x"),
        };
        for (const auto &line : across) {
            const QString reply = command(line);
            QVERIFY2(reply.startsWith(QStringLiteral("ERROR command ")), qPrintable(line + QStringLiteral(" -> ") + reply));
            QVERIFY2(entries() == before, qPrintable(line));
        }
        QVERIFY(digest() == beforeDigest);

        // the store learns nothing from them
        QVERIFY(scanAndWait(QStringLiteral("alpha")));
        QVERIFY(scanAndWait(QStringLiteral("beta")));
        const auto changes = changesSince(from);
        QVERIFY(!changes->error);
        QVERIFY2(changes->updated.isEmpty(), qPrintable(names(changes->updated).join(QLatin1Char(','))));
        QVERIFY(changes->deletedIds.isEmpty());
    }

    void testCommands_aRejectedCommandLeavesNoEtagIdChecksumOrMtimeBehind()
    {
        // what testCommands_errorsChangeNothing compares (FileInfo::operator==) ignores etags, ids and checksums
        startProbe();
        FileInfo copy = _probe->fakeAm()->currentRemoteState();
        QVERIFY(copy == _probe->fakeAm()->currentRemoteState());
        const quint64 before = digest();
        _probe->fakeAm()->currentRemoteState().find(QStringLiteral("alpha/readme.txt"))->etag = "changed";
        QVERIFY2(copy == _probe->fakeAm()->currentRemoteState(), "operator== must not see an etag: the digest has to");
        QVERIFY(digest() != before);
        _probe->fakeAm()->currentRemoteState().find(QStringLiteral("alpha/readme.txt"))->etag = copy.find(QStringLiteral("alpha/readme.txt"))->etag;
        QVERIFY(digest() == before);

        for (const auto &line : {QStringLiteral("edit alpha docs"), QStringLiteral("edit alpha docs/notes.txt abc"), QStringLiteral("edit alpha docs/notes.txt 5 x y"),
                 QStringLiteral("add alpha docs/notes.txt"), QStringLiteral("add alpha x.txt 1073741825"), QStringLiteral("add alpha x.txt 99999999999999999999"),
                 QStringLiteral("add alpha x.txt -5"), QStringLiteral("rename alpha docs/notes.txt report.txt"), QStringLiteral("move alpha docs docs/x"),
                 // above 64 MiB: hashing it would stall the main thread the gate measures
                 QStringLiteral("add alpha x.txt 67108865"), QStringLiteral("edit alpha docs/notes.txt 67108865")}) {
            QVERIFY2(command(line).startsWith(QStringLiteral("ERROR command ")), qPrintable(line));
            QVERIFY2(digest() == before, qPrintable(line));
        }
        // 64 MiB itself is accepted
        QCOMPARE(command(QStringLiteral("add alpha x.txt 67108864")), QStringLiteral("CHANGED add alpha/x.txt"));
        QCOMPARE(command(QStringLiteral("edit alpha x.txt 67108864 y")), QStringLiteral("CHANGED edit alpha/x.txt"));
        QCOMPARE(_probe->fakeAm()->currentRemoteState().find(QStringLiteral("alpha/x.txt"))->contentSize, 67108864);
    }

    void testCommands_fuzzedLinesNeverCrashAndAnErrorChangesNothing()
    {
        startProbe();
        QVERIFY(waitEvent(QStringLiteral("^SCAN_DONE space=beta ")) >= 0);
        // a fixed seed: the same lines in every run
        QRandomGenerator rng(20260101);
        const auto pick = [&rng](const QStringList &from) { return from.at(static_cast<int>(rng.bounded(static_cast<quint32>(from.size())))); };
        const QStringList verbs = {QStringLiteral("add"), QStringLiteral("edit"), QStringLiteral("rename"), QStringLiteral("move"), QStringLiteral("delete"),
            QStringLiteral("scan"), QStringLiteral("offline"), QStringLiteral("online"), QStringLiteral("info"), QStringLiteral("withheld"),
            QStringLiteral("stall"), QStringLiteral("ADD"), QStringLiteral("Info"), QStringLiteral("frobnicate"), QStringLiteral("rm"), QStringLiteral("add/"),
            QStringLiteral("é"), QStringLiteral("--help"), QStringLiteral("quit"), QStringLiteral("QUIT"), QStringLiteral("list"), QStringLiteral("evict"),
            QStringLiteral("download"), QStringLiteral("pin"), QStringLiteral("unpin"), QStringLiteral("materialized"), QStringLiteral("fail"),
            QStringLiteral("hold"), QStringLiteral("signout"), QStringLiteral("pause")};
        const QStringList spaces = {QStringLiteral("alpha"), QStringLiteral("beta"), QStringLiteral("ALPHA"), QStringLiteral("Beta"), QStringLiteral("gamma"),
            QStringLiteral("alpha/"), QStringLiteral("/alpha"), QStringLiteral("alpha/docs"), QStringLiteral(".."), QStringLiteral("*"), QStringLiteral("-1")};
        const QStringList paths = {QStringLiteral("readme.txt"), QStringLiteral("docs"), QStringLiteral("docs/"), QStringLiteral("docs/notes.txt"),
            QStringLiteral("/docs/report.txt//"), QStringLiteral("media/large.bin"), QStringLiteral("clash/README.md"), QStringLiteral("../beta/welcome.txt"),
            QStringLiteral("."), QStringLiteral(".."), QStringLiteral("/"), QStringLiteral("//"), QStringLiteral("x/../y"), QStringLiteral("docs/./notes.txt"),
            QStringLiteral("newdir/"), QStringLiteral("new.txt"), QStringLiteral("Café.txt"), QStringLiteral("日本語.txt"), QStringLiteral("%00"),
            QStringLiteral("welcome.txt"), QStringLiteral("deep/a/b/c"), QStringLiteral("shared"), QStringLiteral("shared/plan.txt"), QString(2000, QLatin1Char('a')),
            QStringLiteral("a\x01\x7f.txt")};
        const QStringList numbers = {QStringLiteral("0"), QStringLiteral("1"), QStringLiteral("7"), QStringLiteral("100"), QStringLiteral("65536"),
            QStringLiteral("-1"), QStringLiteral("abc"), QStringLiteral("1e3"), QStringLiteral("0x10"), QStringLiteral("99999999999999999999"),
            QStringLiteral("1073741825"), QStringLiteral("+5"), QStringLiteral("5.5")};
        const QStringList letters = {QStringLiteral("a"), QStringLiteral("Z"), QStringLiteral("é"), QStringLiteral("日"), QStringLiteral("ab"), QStringLiteral("/")};
        const QSet<QString> readOnly = {QStringLiteral("info"), QStringLiteral("withheld"), QStringLiteral("stall"), QStringLiteral("scan"),
            QStringLiteral("offline"), QStringLiteral("online"), QStringLiteral("quit"), QStringLiteral("list"), QStringLiteral("evict"),
            QStringLiteral("download"), QStringLiteral("pin"), QStringLiteral("unpin"), QStringLiteral("materialized"), QStringLiteral("fail"),
            QStringLiteral("hold"), QStringLiteral("signout"), QStringLiteral("pause")};
        const QStringList replyPrefixes = {QStringLiteral("ERROR command "), QStringLiteral("CHANGED "), QStringLiteral("SCAN_REQUESTED "),
            QStringLiteral("HOST_STATE "), QStringLiteral("INFO "), QStringLiteral("WITHHELD "), QStringLiteral("STALL "), QStringLiteral("BYE"),
            QStringLiteral("LIST "), QStringLiteral("EVICT "), QStringLiteral("DOWNLOAD "), QStringLiteral("PIN "), QStringLiteral("UNPIN "),
            QStringLiteral("MATERIALIZED_SET "), QStringLiteral("FAIL "), QStringLiteral("HOLD ")};
        const QRegularExpression whitespace(QStringLiteral("\\s+"));

        int errors = 0;
        int successes = 0;
        for (int i = 0; i < 400; ++i) {
            QString line;
            const quint32 kind = rng.bounded(10u);
            if (kind == 0) {
                // anything: random code points (surrogates and non-characters included) and control characters
                const int length = static_cast<int>(rng.bounded(40u));
                for (int c = 0; c < length; ++c) {
                    line += QChar(static_cast<char16_t>(rng.bounded(0x10000u)));
                }
            } else if (kind == 1) {
                line = pick(verbs) + QLatin1Char(' ') + QString(static_cast<qsizetype>(50000 + rng.bounded(60000u)), QLatin1Char('z'));
            } else {
                line = pick(verbs);
                const quint32 tokens = rng.bounded(6u);
                for (quint32 t = 0; t < tokens; ++t) {
                    const QStringList &pool = t == 0 ? spaces : t == 1 ? paths : t == 2 ? numbers : t == 3 ? letters : paths;
                    line += (rng.bounded(8u) == 0 ? QStringLiteral("\t") : QStringLiteral(" ")) + pick(t == 2 && rng.bounded(3u) == 0 ? paths : pool);
                }
            }
            const bool blank = line.split(whitespace, Qt::SkipEmptyParts).isEmpty();
            const quint64 before = digest();
            const int mark = _events.size();
            _probe->handleCommand(line);
            const QStringList replies = _events.mid(mark);
            const QString what = QStringLiteral("line %1: %2").arg(i).arg(line.left(120));
            if (blank) {
                QVERIFY2(replies.isEmpty(), qPrintable(what));
                continue;
            }
            QVERIFY2(!replies.isEmpty(), qPrintable(what + QStringLiteral(": no reply")));
            const QString &first = replies.first();
            bool known = false;
            for (const auto &prefix : replyPrefixes) {
                known = known || first.startsWith(prefix);
            }
            QVERIFY2(known, qPrintable(what + QStringLiteral(" -> ") + first.left(200)));
            if (first.startsWith(QStringLiteral("ERROR command "))) {
                ++errors;
                QVERIFY2(digest() == before, qPrintable(what + QStringLiteral(" mutated the fake server, replying ") + first.left(200)));
                // one error per command and no other reply
                QVERIFY2(!first.contains(QLatin1Char('\n')), qPrintable(what));
            } else {
                ++successes;
                if (readOnly.contains(line.split(whitespace, Qt::SkipEmptyParts).first().toLower())) {
                    QVERIFY2(digest() == before, qPrintable(what + QStringLiteral(" is read-only for the server")));
                }
            }
            if (i % 50 == 0) {
                QTest::qWait(1);
            }
        }
        // the generator reaches both outcomes
        QVERIFY2(errors > 50, qPrintable(QString::number(errors)));
        QVERIFY2(successes > 20, qPrintable(QString::number(successes)));

        // still answering
        const QString info = command(QStringLiteral("withheld beta"));
        QVERIFY2(info.startsWith(QStringLiteral("WITHHELD space=beta ")), qPrintable(info));
        QTest::qWait(100);
        // the probe's state is intact: both Spaces still serve their roots
        QCOMPARE(names(enumerate(rootContainerId())->items), (QStringList{QStringLiteral("Alpha"), QStringLiteral("Beta")}));
    }

    // --- W4-D test-engineer additions: the L2 commands at their edges ---

    void testIfMatch_everyKindOfHeaderOnPutAndDelete()
    {
        startProbe();
        FileInfo &state = _probe->fakeAm()->currentRemoteState();
        const auto etagOf = [&](const QString &path) { return "\"" + state.find(path)->etag + "\""; };
        const QString notes = QStringLiteral("alpha/docs/notes.txt");
        const QByteArray bytes(5, 'p');

        // no header: an unconditional overwrite, which changes the etag
        const QByteArray original = etagOf(notes);
        QCOMPARE(http("PUT", notes, bytes).status, 200);
        const QByteArray current = etagOf(notes);
        QVERIFY2(current != original, "a PUT changes the etag");

        // an old etag: refused, and the file, its etag and its upload record stay as they were
        const QString before = command(QStringLiteral("info alpha docs/notes.txt"));
        QCOMPARE(http("PUT", notes, QByteArray(9, 'z'), original).status, 412);
        QCOMPARE(etagOf(notes), current);
        QCOMPARE(command(QStringLiteral("info alpha docs/notes.txt")), before);
        QCOMPARE(http("PUT", notes, QByteArray(9, 'z'), "\"\"").status, 412);

        // "*": any existing item, no missing one
        QCOMPARE(http("PUT", notes, QByteArray(6, 'q'), "*").status, 200);
        QCOMPARE(http("PUT", QStringLiteral("alpha/docs/none.txt"), bytes, "*").status, 412);
        QVERIFY(!state.find(QStringLiteral("alpha/docs/none.txt")));

        // the current etag, quoted or not
        QCOMPARE(http("PUT", notes, bytes, etagOf(notes)).status, 200);
        QByteArray bare = etagOf(notes);
        bare.remove(0, 1).chop(1);
        QCOMPARE(http("PUT", notes, bytes, bare).status, 200);

        // DELETE: a directory with an old etag keeps its children; "*" deletes an existing item only
        QCOMPARE(http("DELETE", QStringLiteral("alpha/docs"), {}, "\"stale\"").status, 412);
        QVERIFY(state.find(QStringLiteral("alpha/docs/report.txt")));
        QCOMPARE(http("DELETE", QStringLiteral("alpha/docs/none.txt"), {}, "*").status, 412);
        QCOMPARE(http("DELETE", notes, {}, "*").status, 204);
        QVERIFY(!state.find(notes));
        // gone: any etag is old now
        QCOMPARE(http("DELETE", notes, {}, current).status, 412);
        QCOMPARE(http("DELETE", QStringLiteral("alpha/docs"), {}, "*").status, 204);
        QVERIFY(!state.find(QStringLiteral("alpha/docs/report.txt")));
    }

    void testFail_aLaterFailOfTheSamePathReplacesTheEarlierOne()
    {
        startProbe();
        const QByteArray bytes(4, 'f');
        const QString path = QStringLiteral("alpha/quota.bin");
        const QString plain = QStringLiteral("alpha/free.bin");

        // a verb failure, then one for every verb: the second replaces the first
        command(QStringLiteral("fail alpha quota.bin 507 PUT"));
        command(QStringLiteral("fail alpha quota.bin 403"));
        QCOMPARE(http("PUT", path, bytes).status, 403);
        QCOMPARE(http("PROPFIND", path).status, 403);
        // and back: PUT only again
        command(QStringLiteral("fail alpha quota.bin 507 put"));
        QCOMPARE(http("PUT", path, bytes).status, 507);
        QVERIFY(http("PROPFIND", path).status != 403);
        // another verb of the same path is untouched, another path too, and so is the same path in the other Space
        QVERIFY(http("DELETE", path).status != 507);
        QCOMPARE(http("PUT", plain, bytes).status, 200);
        QCOMPARE(http("PUT", QStringLiteral("beta/quota.bin"), bytes).status, 200);
        // stateless: it fails every time, and a refused PUT creates nothing
        QCOMPARE(http("PUT", path, bytes).status, 507);
        QVERIFY(!_probe->fakeAm()->currentRemoteState().find(path));

        // off ends the verb failure, whichever way it is spelled
        QCOMPARE(command(QStringLiteral("fail alpha quota.bin off put")), QStringLiteral("FAIL space=alpha path=quota.bin status=off verb=*"));
        QCOMPARE(http("PUT", path, bytes).status, 200);
        QCOMPARE(command(QStringLiteral("fail alpha quota.bin off")), QStringLiteral("FAIL space=alpha path=quota.bin status=off verb=*"));
        QCOMPARE(command(QStringLiteral("fail alpha never-failed.bin off")), QStringLiteral("FAIL space=alpha path=never-failed.bin status=off verb=*"));

        // the status range: 400 and 599 are errors, 399 and 600 are not
        QCOMPARE(command(QStringLiteral("fail alpha edge.bin 400")), QStringLiteral("FAIL space=alpha path=edge.bin status=400 verb=*"));
        QCOMPARE(command(QStringLiteral("fail alpha edge.bin 599 PUT")), QStringLiteral("FAIL space=alpha path=edge.bin status=599 verb=PUT"));
        QCOMPARE(http("PUT", QStringLiteral("alpha/edge.bin"), bytes).status, 599);
        for (const auto &bad : {QStringLiteral("fail alpha edge.bin 399"), QStringLiteral("fail alpha edge.bin 600"), QStringLiteral("fail alpha edge.bin 507 PUT2"),
                 QStringLiteral("fail alpha edge.bin 507 4"), QStringLiteral("fail alpha edge.bin 5 0 7"), QStringLiteral("fail alpha"), QStringLiteral("fail"),
                 QStringLiteral("fail gamma x 507"), QStringLiteral("fail alpha edge.bin 5.5")}) {
            QVERIFY2(command(bad).startsWith(QStringLiteral("ERROR command fail: ")), qPrintable(bad));
        }
        // a rejected line changed nothing: the earlier failure still holds
        QCOMPARE(http("PUT", QStringLiteral("alpha/edge.bin"), bytes).status, 599);
    }

    void testMaterialized_evictAndDownloadDoNotChangeWhatTheExtensionReported()
    {
        startProbe();
        const Item alpha = spaceRoot(QStringLiteral("Alpha"));
        const QList<Item> top = enumerate(alpha.id)->items;
        const Item docs = *named(top, QStringLiteral("docs"));
        const Item readme = *named(top, QStringLiteral("readme.txt"));
        const Item report = *named(enumerate(docs.id)->items, QStringLiteral("report.txt"));
        const auto replied = [this] { return command(QStringLiteral("materialized alpha")); };

        // downloading asks the system; the set is what the extension reports, nothing else
        QCOMPARE(replied(), QStringLiteral("MATERIALIZED_SET space=alpha count=0 paths="));
        QVERIFY(command(QStringLiteral("download alpha docs/report.txt")).startsWith(QStringLiteral("DOWNLOAD ")));
        QCOMPARE(replied(), QStringLiteral("MATERIALIZED_SET space=alpha count=0 paths="));

        extensionSide()->materializedItemsChanged({report.id, readme.id}, true, [] {});
        QCOMPARE(replied(), QStringLiteral("MATERIALIZED_SET space=alpha count=2 paths=docs/report.txt|readme.txt"));
        // evicting asks the system too: the set goes on until the extension says the item left it
        QVERIFY(command(QStringLiteral("evict alpha docs/report.txt")).startsWith(QStringLiteral("EVICT ")));
        QCOMPARE(replied(), QStringLiteral("MATERIALIZED_SET space=alpha count=2 paths=docs/report.txt|readme.txt"));
        extensionSide()->materializedItemsChanged({readme.id}, true, [] {});
        QCOMPARE(replied(), QStringLiteral("MATERIALIZED_SET space=alpha count=1 paths=readme.txt"));

        // a set of several batches replaces the old one only at the last
        extensionSide()->materializedItemsChanged({report.id}, false, [] {});
        QCOMPARE(replied(), QStringLiteral("MATERIALIZED_SET space=alpha count=1 paths=readme.txt"));
        extensionSide()->materializedItemsChanged({docs.id}, true, [] {});
        QCOMPARE(replied(), QStringLiteral("MATERIALIZED_SET space=alpha count=2 paths=docs|docs/report.txt"));
        // identifiers of no item and of the other Space are not this Space's
        extensionSide()->materializedItemsChanged({QStringLiteral("nonsense"), QStringLiteral("")}, true, [] {});
        QCOMPARE(replied(), QStringLiteral("MATERIALIZED_SET space=alpha count=0 paths="));
        QCOMPARE(command(QStringLiteral("materialized beta")), QStringLiteral("MATERIALIZED_SET space=beta count=0 paths="));
        QCOMPARE(command(QStringLiteral("materialized")).section(QLatin1Char(' '), 0, 1), QStringLiteral("MATERIALIZED_SET space=alpha"));
    }

    void testHold_timingOfEachKindAndOfACallAlreadyHeld()
    {
        startProbe();
        const Item report = listedReport();
        QVERIFY(!report.id.isEmpty());

        // modify: held for the time, reported at the call and again when it goes through
        QCOMPARE(command(QStringLiteral("HOLD Modify 250")), QStringLiteral("HOLD call=modify ms=250"));
        QElapsedTimer timer;
        timer.start();
        auto modified = std::make_shared<bool>(false);
        Item item = report;
        extensionSide()->modifyItem(item, {}, 0, -1, 0, QStringLiteral("m1"), [modified](const Error &, const Item &, quint64, bool) { *modified = true; });
        QVERIFY(waitEvent(QStringLiteral("^HELD call=modify id=%1 ms=250$").arg(QRegularExpression::escape(report.id))) >= 0);
        QVERIFY(!*modified);
        QCOMPARE(count(QStringLiteral("^MODIFY ")), 0);
        QVERIFY(QTest::qWaitFor([modified] { return *modified; }, 10s));
        QVERIFY2(timer.elapsed() >= 240, qPrintable(QString::number(timer.elapsed())));
        QVERIFY2(timer.elapsed() < 5000, qPrintable(QString::number(timer.elapsed())));
        QCOMPARE(command(QStringLiteral("hold modify 0")), QStringLiteral("HOLD call=modify ms=0"));

        // a call already held keeps its delay when the hold is lifted; later calls go at once; a new hold applies to later calls only
        QCOMPARE(command(QStringLiteral("hold delete 500")), QStringLiteral("HOLD call=delete ms=500"));
        timer.restart();
        auto first = std::make_shared<qint64>(-1);
        auto second = std::make_shared<qint64>(-1);
        extensionSide()->deleteItem(report.id, {}, 0, [first, &timer](const Error &) { *first = timer.elapsed(); });
        QCOMPARE(count(QStringLiteral("^HELD call=delete ")), 1);
        QCOMPARE(command(QStringLiteral("hold delete 0")), QStringLiteral("HOLD call=delete ms=0"));
        extensionSide()->deleteItem(QStringLiteral("no-such-id"), {}, 0, [second, &timer](const Error &) { *second = timer.elapsed(); });
        QVERIFY(QTest::qWaitFor([second] { return *second >= 0; }, 10s));
        QVERIFY2(*second < 250, qPrintable(QString::number(*second)));
        QCOMPARE(*first, qint64(-1));
        QVERIFY(QTest::qWaitFor([first] { return *first >= 0; }, 10s));
        QVERIFY2(*first >= 480, qPrintable(QString::number(*first)));
        QCOMPARE(count(QStringLiteral("^HELD call=delete ")), 1);

        // the longest hold is accepted, a hold of one kind does not hold another
        QCOMPARE(command(QStringLiteral("hold create 120000")), QStringLiteral("HOLD call=create ms=120000"));
        QCOMPARE(command(QStringLiteral("hold create 0")), QStringLiteral("HOLD call=create ms=0"));
        QVERIFY(command(QStringLiteral("hold create 120000 extra")).startsWith(QStringLiteral("ERROR command hold: ")));
    }

    void testCommands_fuzzedFailHoldAndItemCommandsAnswerOnceAndChangeNoServerState()
    {
        startProbe();
        listedReport();
        QRandomGenerator rng(20260202);
        const auto pick = [&rng](const QStringList &from) { return from.at(static_cast<int>(rng.bounded(static_cast<quint32>(from.size())))); };
        const QStringList verbs = {QStringLiteral("fail"), QStringLiteral("FAIL"), QStringLiteral("hold"), QStringLiteral("Hold"), QStringLiteral("evict"),
            QStringLiteral("download"), QStringLiteral("pin"), QStringLiteral("unpin"), QStringLiteral("materialized"), QStringLiteral("signout"),
            QStringLiteral("pause"), QStringLiteral("online")};
        const QStringList spaces = {QStringLiteral("alpha"), QStringLiteral("beta"), QStringLiteral("gamma"), QStringLiteral("create"), QStringLiteral("delete"),
            QStringLiteral("modify"), QStringLiteral("rename"), QStringLiteral("120000"), QStringLiteral("120001"), QStringLiteral("-5"), QStringLiteral(""),
            QStringLiteral("off")};
        const QStringList paths = {QStringLiteral("docs/report.txt"), QStringLiteral("docs"), QStringLiteral("none.txt"), QStringLiteral("/"), QStringLiteral("//"),
            QStringLiteral("../beta/welcome.txt"), QStringLiteral("welcome.txt"), QStringLiteral("docs/report.txt/"), QStringLiteral("日本語")};
        const QStringList third = {QStringLiteral("507"), QStringLiteral("400"), QStringLiteral("599"), QStringLiteral("399"), QStringLiteral("600"), QStringLiteral("off"),
            QStringLiteral("OFF"), QStringLiteral("abc"), QStringLiteral("1e3"), QStringLiteral("0x1ff"), QStringLiteral("-507"), QStringLiteral("99999999999999999999"),
            QStringLiteral("5 07")};
        const QStringList fourth = {QStringLiteral("PUT"), QStringLiteral("put"), QStringLiteral("DELETE"), QStringLiteral("P-UT"), QStringLiteral("PUT PUT"),
            QStringLiteral("*"), QStringLiteral("é"), QStringLiteral("PROPFIND")};
        // the verbs below ask the system or change the host's state: only the shape of their reply is checked
        const QStringList replyPrefixes = {QStringLiteral("ERROR command "), QStringLiteral("FAIL "), QStringLiteral("HOLD "), QStringLiteral("EVICT "),
            QStringLiteral("DOWNLOAD "), QStringLiteral("PIN "), QStringLiteral("UNPIN "), QStringLiteral("MATERIALIZED_SET "), QStringLiteral("HOST_STATE ")};
        int errors = 0;
        int accepted = 0;
        for (int i = 0; i < 300; ++i) {
            const QString verb = pick(verbs);
            const QString lower = verb.toLower();
            // two thirds well-formed in the verb's shape (one token possibly wrong), the rest anything
            const bool wellFormed = rng.bounded(3u) != 0;
            const QStringList goodSpaces = {QStringLiteral("alpha"), QStringLiteral("beta"), QStringLiteral("ALPHA")};
            QString line = verb;
            if (lower == QLatin1String("hold")) {
                line += QLatin1Char(' ') + pick(wellFormed ? QStringList{QStringLiteral("create"), QStringLiteral("Modify"), QStringLiteral("DELETE")} : spaces)
                    + QLatin1Char(' ') + pick(wellFormed ? QStringList{QStringLiteral("0"), QStringLiteral("20"), QStringLiteral("120000")} : third);
            } else if (lower == QLatin1String("fail")) {
                line += QLatin1Char(' ') + pick(wellFormed ? goodSpaces : spaces) + QLatin1Char(' ') + pick(paths) + QLatin1Char(' ')
                    + pick(wellFormed ? QStringList{QStringLiteral("507"), QStringLiteral("403"), QStringLiteral("off")} : third);
                if (rng.bounded(2u) == 0) {
                    line += QLatin1Char(' ') + pick(wellFormed ? QStringList{QStringLiteral("PUT"), QStringLiteral("delete")} : fourth);
                }
            } else {
                line += QLatin1Char(' ') + pick(wellFormed ? goodSpaces : spaces);
                if (lower != QLatin1String("materialized") && lower != QLatin1String("signout") && lower != QLatin1String("pause") && lower != QLatin1String("online")) {
                    line += QLatin1Char(' ') + pick(paths);
                }
                if (!wellFormed && rng.bounded(2u) == 0) {
                    line += QLatin1Char(' ') + pick(third);
                }
            }
            const quint64 before = digest();
            const int mark = _events.size();
            _probe->handleCommand(line);
            // an item command's reply may come later; the first event of the command is the reply of fail, hold and the errors
            const bool pinning = lower == QLatin1String("pin") || lower == QLatin1String("unpin");
            int replyAt = mark;
            // the backend signals a pin's new state (W5-A) before it answers
            while (pinning && replyAt < _events.size() && _events.at(replyAt).startsWith(QStringLiteral("SIGNAL "))) {
                ++replyAt;
            }
            if (_events.size() == replyAt && pinning) {
                // an accepted pin is answered by the backend, later
                ++accepted;
                continue;
            }
            QVERIFY2(_events.size() > replyAt, qPrintable(line));
            const QString first = _events.at(replyAt);
            bool known = false;
            for (const auto &prefix : replyPrefixes) {
                known = known || first.startsWith(prefix);
            }
            QVERIFY2(known, qPrintable(line + QStringLiteral(" -> ") + first.left(200)));
            QVERIFY2(digest() == before, qPrintable(line + QStringLiteral(" changed the fake server")));
            (first.startsWith(QStringLiteral("ERROR command ")) ? errors : accepted) += 1;
        }
        QVERIFY2(errors > 50, qPrintable(QString::number(errors)));
        QVERIFY2(accepted > 10, qPrintable(QString::number(accepted)));

        // back to normal: no failure left on what a gate uses, the host online, the probe answering
        for (const auto &space : {QStringLiteral("alpha"), QStringLiteral("beta")}) {
            for (const auto &path : paths) {
                _probe->handleCommand(QStringLiteral("fail %1 %2 off").arg(space, path));
            }
        }
        _probe->handleCommand(QStringLiteral("online"));
        QVERIFY(_probe->fakeAm()->errorPaths().isEmpty());
        QCOMPARE(http("PUT", QStringLiteral("alpha/after-fuzz.bin"), QByteArray(2, 'a')).status, 200);
        QCOMPARE(command(QStringLiteral("hold delete 0")), QStringLiteral("HOLD call=delete ms=0"));
    }

    void testControlChannel_randomBytesInRandomChunksYieldTheLinesOfTheStream()
    {
        QRandomGenerator rng(7);
        for (int round = 0; round < 25; ++round) {
            QByteArray stream;
            const int length = static_cast<int>(rng.bounded(3000u));
            for (int i = 0; i < length; ++i) {
                const quint32 r = rng.bounded(12u);
                // newlines, carriage returns, spaces and tabs often, the rest anything (invalid UTF-8, NUL)
                stream.append(r == 0 ? '\n' : r == 1 ? '\r' : r == 2 ? ' ' : r == 3 ? '\t' : static_cast<char>(rng.bounded(256u)));
            }
            // what a reader of the whole stream sees
            QStringList expected;
            QByteArrayList parts = stream.split('\n');
            for (auto &part : parts) {
                if (part.endsWith('\r')) {
                    part.chop(1);
                }
                if (!part.trimmed().isEmpty()) {
                    expected << QString::fromUtf8(part);
                }
            }

            Pipe pipe;
            QVERIFY(pipe.readFd >= 0);
            ControlChannel channel(pipe.readFd);
            QSignalSpy lines(&channel, &ControlChannel::line);
            QSignalSpy closed(&channel, &ControlChannel::closed);
            for (qsizetype at = 0; at < stream.size();) {
                const auto chunk = static_cast<qsizetype>(1 + rng.bounded(300u));
                QVERIFY(pipe.write(stream.mid(at, chunk)));
                at += chunk;
                // the pipe holds 16 KiB at least: let the channel drain it
                QTest::qWait(0);
            }
            pipe.closeWriteEnd();
            QVERIFY(QTest::qWaitFor([&] { return closed.count() == 1; }, 5s));
            QStringList got;
            for (const auto &args : lines) {
                got << args.at(0).toString();
            }
            QCOMPARE(got, expected);
            QVERIFY(channel.isClosed());
        }
    }

    void testOffline_aFetchInFlightCompletesOnceAndTheSpaceListsAgainAfterOnline()
    {
        startProbe();
        const Item alpha = spaceRoot(QStringLiteral("Alpha"));
        const Item media = *named(enumerate(alpha.id)->items, QStringLiteral("media"));
        const Item large = *named(enumerate(media.id)->items, QStringLiteral("large.bin"));
        // the download answers 400 ms after the request
        auto *am = _probe->fakeAm();
        am->setOverride([am](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            const auto verb = request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray();
            if (op == QNetworkAccessManager::GetOperation || verb == QByteArrayLiteral("GET")) {
                auto *reply = new DelayedReply<FakeGetReply>(400ms, am->currentRemoteState(), op, request, am);
                reply->setRawHeader("OC-Checksum", "SHA1:" + FakeServerProbe::contentSha1(1024 * 1024, 'L'));
                return reply;
            }
            return nullptr;
        });

        QTemporaryFile file;
        QVERIFY(file.open());
        auto completions = std::make_shared<QList<Error>>();
        extensionSide()->fetchContents(large.id, {}, ::dup(file.handle()), QStringLiteral("inflight"), [completions](const Error &error, const Item &) {
            completions->append(error);
        });
        QVERIFY(waitEvent(QStringLiteral("^FETCH id=%1$").arg(large.id)) >= 0);
        QCOMPARE(command(QStringLiteral("offline alpha")), QStringLiteral("HOST_STATE space=alpha state=Offline"));
        // whatever the backend decides for the transfer, it tells the extension exactly once
        QVERIFY(QTest::qWaitFor([&] { return !completions->isEmpty(); }, 10s));
        QTest::qWait(700);
        QCOMPARE(completions->size(), 1);
        QCOMPARE(count(QStringLiteral("^FETCHED id=%1 ").arg(large.id)), 1);
        // Going offline aborts the transfer with ServerUnreachable (W4-A); before W4-A it finished with all
        // its bytes. Either is accepted until W4-A is merged; then only the abort (tighten here).
        if (completions->first()) {
            QCOMPARE(completions->first().code, ErrorCode::ServerUnreachable);
        } else {
            file.seek(0);
            QCOMPARE(file.readAll().size(), 1024 * 1024);
        }

        // offline: new requests fail fast, with the Space's error
        const auto offline = enumerate(media.id);
        QVERIFY(offline->done);
        QCOMPARE(offline->error.code, ErrorCode::ServerUnreachable);
        QTemporaryFile second;
        QVERIFY(second.open());
        auto refused = std::make_shared<std::pair<bool, Error>>();
        extensionSide()->fetchContents(large.id, {}, ::dup(second.handle()), QStringLiteral("offline"), [refused](const Error &error, const Item &) {
            refused->first = true;
            refused->second = error;
        });
        QVERIFY(QTest::qWaitFor([&] { return refused->first; }, 10s));
        QCOMPARE(refused->second.code, ErrorCode::ServerUnreachable);

        QCOMPARE(command(QStringLiteral("online alpha")), QStringLiteral("HOST_STATE space=alpha state=Online"));
        QVERIFY(!enumerate(media.id)->error);
        // and the same download works
        QTemporaryFile third;
        QVERIFY(third.open());
        auto again = std::make_shared<std::pair<bool, Error>>();
        extensionSide()->fetchContents(large.id, {}, ::dup(third.handle()), QStringLiteral("again"), [again](const Error &error, const Item &) {
            again->first = true;
            again->second = error;
        });
        QVERIFY(QTest::qWaitFor([&] { return again->first; }, 10s));
        QVERIFY2(!again->second, qPrintable(again->second.message));
        third.seek(0);
        QCOMPARE(third.readAll().size(), 1024 * 1024);
    }

    void testOffline_aListingInFlightCompletesOnce()
    {
        startProbe();
        const Item alpha = spaceRoot(QStringLiteral("Alpha"));
        const Item docs = *named(enumerate(alpha.id)->items, QStringLiteral("docs"));
        // docs' first listing never gets an answer from the server
        bool hang = true;
        auto *am = _probe->fakeAm();
        am->setOverride([&hang, am](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (hang && request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == QByteArrayLiteral("PROPFIND")
                && getFilePathFromUrl(request.url()) == QLatin1String("alpha/docs")) {
                return new FakeHangingReply(op, request, am);
            }
            return nullptr;
        });
        auto completions = std::make_shared<QList<Error>>();
        extensionSide()->enumerateItems(docs.id, {}, [completions](const Error &error, const QList<Item> &, const QByteArray &) { completions->append(error); });
        QVERIFY(waitEvent(QStringLiteral("^ENUMERATE container=%1 page=first$").arg(docs.id)) >= 0);
        QTest::qWait(100);
        const bool answeredWhileHung = !completions->isEmpty();
        command(QStringLiteral("offline alpha"));
        QTest::qWait(300);
        // Going offline completes the listing under way once with ServerUnreachable (W4-A); before W4-A it
        // stayed pending until the request's own timeout. Either is accepted until W4-A is merged; then
        // only the completion (tighten here). Going online never runs it twice.
        QVERIFY(!answeredWhileHung);
        QVERIFY(completions->size() <= 1);
        if (!completions->isEmpty()) {
            QCOMPARE(completions->first().code, ErrorCode::ServerUnreachable);
        }
        hang = false;
        command(QStringLiteral("online alpha"));
        QTest::qWait(500);
        QVERIFY2(completions->size() <= 1, "the extension's completion must run at most once");
        // the folder lists once the Space is online
        const auto listed = enumerate(docs.id);
        QVERIFY2(!listed->error, qPrintable(listed->error.message));
        QCOMPARE(names(listed->items), (QStringList{QStringLiteral("notes.txt"), QStringLiteral("report.txt")}));
    }

    void testStall_readsAndResetsTheMainThreadGap()
    {
        startProbe();
        command(QStringLiteral("stall"));
        const QRegularExpression stallLine(QStringLiteral("^STALL max_gap_ms=(\\d+) window_ms=(\\d+) ticks=(\\d+)$"));
        // the event loop is blocked: no heartbeat, and the command itself arrives late
        QTest::qSleep(400);
        const auto first = stallLine.match(command(QStringLiteral("stall")));
        QVERIFY(first.hasMatch());
        QVERIFY2(first.captured(1).toInt() >= 400, "the gap since the last tick counts, before the heartbeat could tick again");
        QVERIFY(first.captured(2).toInt() >= 400);

        // the heartbeat that was due during the block ticks now
        QTest::qWait(60);
        const auto late = stallLine.match(command(QStringLiteral("stall")));
        QVERIFY(late.hasMatch());
        // stall() resets the tick it measures from too: the block it has just reported doesn't count again
        QVERIFY2(late.captured(1).toInt() < 400, qPrintable(late.captured(1)));

        // reset: a window after that knows nothing of it
        QTest::qWait(150);
        const auto last = stallLine.match(command(QStringLiteral("stall")));
        QVERIFY(last.hasMatch());
        QVERIFY2(last.captured(1).toInt() < 400, qPrintable(last.captured(1)));
        QVERIFY2(last.captured(2).toInt() >= 150 && last.captured(2).toInt() < 400, qPrintable(last.captured(2)));
        QVERIFY2(last.captured(3).toInt() >= 2, "the heartbeat ticks every 20 ms");
        QVERIFY2(last.captured(3).toInt() <= last.captured(2).toInt() / 5, "ticks are counted for this window only");
    }

    void testQuit_theAppsQuitSequenceDisconnectsTheDomainTemporarilyAndKeepsIt()
    {
        startProbe();
        QVERIFY(waitEvent(QStringLiteral("^SCAN_DONE space=beta ")) >= 0);
        QSignalSpy quit(_probe.get(), &FakeServerProbe::quitRequested);
        const int mark = _events.size();
        QCOMPARE(command(QStringLiteral("quit")), QStringLiteral("BYE"));
        QCOMPARE(quit.count(), 1);
        // nothing is torn down by the command itself: the app's quit does that
        QCOMPARE(count(QStringLiteral("^DISCONNECT_DOMAIN ")), 0);
        auto *host = loopback();
        QVERIFY(host);
        const QString root = host->rootPath();
        QVERIFY(QDir(root).exists());

        // QCoreApplication::exit() runs this when the loop ends
        QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit", Qt::DirectConnection));
        const int bye = waitEvent(QStringLiteral("^BYE$"), mark);
        const int disconnect = waitEvent(QStringLiteral("^DISCONNECT_DOMAIN temporary=1 reason=.+ is not running$"), mark);
        const int disconnected = waitEvent(QStringLiteral("^DISCONNECTED$"), mark);
        QVERIFY(bye >= 0 && disconnect >= 0 && disconnected >= 0);
        QVERIFY(bye < disconnect);
        QVERIFY2(disconnect < disconnected, "the host is told first, then the backend is disconnected");
        // the domain stays: no removal, no permanent disconnect, and its directory is still there
        QCOMPARE(count(QStringLiteral("^DOMAIN_REMOVED$")), 0);
        QCOMPARE(count(QStringLiteral("^ERROR removing")), 0);
        QCOMPARE(count(QStringLiteral("^DISCONNECT_DOMAIN temporary=0")), 0);
        QCOMPARE(count(QStringLiteral("^DISCONNECT_DOMAIN ")), 1);
        QVERIFY(host->isDomainAdded());
        QVERIFY(!host->calls().filter(QStringLiteral("removeDomain")).size());
        QVERIFY(host->calls().filter(QStringLiteral("connectBackend(nullptr)")).size() == 1);
        QVERIFY(QDir(root).exists());
        QVERIFY(!host->backend());
        // a second quit sequence does nothing more
        QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit", Qt::DirectConnection));
        QCOMPARE(count(QStringLiteral("^DISCONNECT_DOMAIN ")), 1);
    }

    void testWithheld_oneOfEachClashingPairAfterTheListing()
    {
        startProbe();
        QVERIFY(waitEvent(QStringLiteral("^SCAN_DONE space=alpha ")) >= 0);
        const Item alpha = spaceRoot(QStringLiteral("Alpha"));
        const Item clash = *named(enumerate(alpha.id)->items, QStringLiteral("clash"));
        // nothing is withheld before the folder is listed
        QCOMPARE(command(QStringLiteral("withheld alpha")), QStringLiteral("WITHHELD space=alpha count=0 names="));
        const auto listed = enumerate(clash.id);
        QVERIFY(!listed->error);
        QCOMPARE(listed->items.size(), 2);

        const QRegularExpression line(QStringLiteral("^WITHHELD space=alpha count=2 names=(.*)$"));
        const auto match = line.match(command(QStringLiteral("withheld alpha")));
        QVERIFY(match.hasMatch());
        const QStringList withheld = match.captured(1).split(QLatin1Char('|'));
        QCOMPARE(withheld.size(), 2);
        const QStringList shown = names(listed->items);
        // one of each pair is listed, the other withheld, whatever order they came in
        const auto key = [](const QString &path) { return path.mid(path.lastIndexOf(QLatin1Char('/')) + 1).normalized(QString::NormalizationForm_C).toCaseFolded(); };
        QStringList keys;
        for (const auto &name : shown + withheld) {
            keys << key(name);
        }
        keys.sort();
        QStringList want{key(QStringLiteral("readme.md")), key(QStringLiteral("readme.md")), key(QStringLiteral("Café.txt")), key(QStringLiteral("Café.txt"))};
        want.sort();
        QCOMPARE(keys, want);
        for (const auto &path : withheld) {
            // a path in the Space
            QVERIFY2(path.startsWith(QStringLiteral("clash/")), qPrintable(path));
            QVERIFY2(!shown.contains(path.mid(QStringLiteral("clash/").size())), qPrintable(path));
        }
        QCOMPARE(QSet<QString>(shown.begin(), shown.end()).size(), 2);
        QCOMPARE(QSet<QString>(withheld.begin(), withheld.end()).size(), 2);
        // the other Space has none, and the query doesn't change what is listed
        QCOMPARE(command(QStringLiteral("withheld beta")), QStringLiteral("WITHHELD space=beta count=0 names="));
        QCOMPARE(names(enumerate(clash.id)->items), shown);
        // with no argument: both Spaces, in order
        const int mark = _events.size();
        _probe->handleCommand(QStringLiteral("withheld"));
        QCOMPARE(_events.size(), mark + 2);
        QVERIFY(_events.at(mark).startsWith(QStringLiteral("WITHHELD space=alpha count=2 ")));
        QVERIFY(_events.at(mark + 1).startsWith(QStringLiteral("WITHHELD space=beta count=0")));
    }

    void testEnumerate_bigFolderPagesCoverEveryEntryOnce()
    {
        startProbe();
        const Item alpha = spaceRoot(QStringLiteral("Alpha"));
        const Item big = *named(enumerate(alpha.id)->items, QStringLiteral("big"));
        const int mark = _events.size();

        QList<Item> all;
        QList<QByteArray> tokens;
        QByteArray token;
        QList<int> sizes;
        do {
            const auto page = enumerate(big.id, token);
            QVERIFY(page->done);
            QVERIFY2(!page->error, qPrintable(page->error.message));
            sizes << static_cast<int>(page->items.size());
            all += page->items;
            token = page->nextPage;
            tokens << token;
        } while (!token.isEmpty());

        QCOMPARE(all.size(), FakeServerProbe::bigFolderEntries);
        QSet<QString> ids;
        QSet<QString> files;
        for (const auto &item : all) {
            ids.insert(item.id);
            files.insert(item.name);
            QCOMPARE(item.parentId, big.id);
            QVERIFY(!item.isDir);
        }
        QCOMPARE(ids.size(), FakeServerProbe::bigFolderEntries);
        QCOMPARE(files.size(), FakeServerProbe::bigFolderEntries);
        for (const int i : {0, 1, 199, 200, 201, 2499, 4999}) {
            QVERIFY2(files.contains(QStringLiteral("file-%1.txt").arg(i, 5, 10, QLatin1Char('0'))), qPrintable(QString::number(i)));
        }
        // every page but the last has a successor, every token is its own
        for (int i = 0; i + 1 < tokens.size(); ++i) {
            QVERIFY(!tokens.at(i).isEmpty());
            QCOMPARE(sizes.at(i), 200);
        }
        QCOMPARE(QSet<QByteArray>(tokens.begin(), tokens.end()).size(), tokens.size());
        QCOMPARE(std::accumulate(sizes.cbegin(), sizes.cend(), 0), FakeServerProbe::bigFolderEntries);

        // the recording backend saw what the extension saw: one ENUMERATED per page, summing to the folder
        int total = 0;
        int withNext = 0;
        int seen = 0;
        const QRegularExpression enumerated(QStringLiteral("^ENUMERATED container=%1 items=(\\d+) next=([01]) error=None ms=\\d+$").arg(big.id));
        for (const auto &event : _events.mid(mark)) {
            const auto m = enumerated.match(event);
            if (m.hasMatch()) {
                ++seen;
                total += m.captured(1).toInt();
                withNext += m.captured(2).toInt();
            }
        }
        QCOMPARE(seen, sizes.size());
        QCOMPARE(total, FakeServerProbe::bigFolderEntries);
        QCOMPARE(withNext, sizes.size() - 1);
        QCOMPARE(count(QStringLiteral("^ENUMERATE container=%1 page=first$").arg(big.id)), 1);
        QCOMPARE(count(QStringLiteral("^ENUMERATE container=%1 page=next$").arg(big.id)), sizes.size() - 1);

        // a page can be asked for again: a token is a place in the listing, not a cursor
        const auto again = enumerate(big.id, tokens.at(1));
        QVERIFY(!again->error);
        QCOMPARE(again->items.size(), 200);
        QCOMPARE(again->items.first().id, all.at(400).id);
        // and a token the backend never issued is an error, not an empty or a first page
        const auto bogus = enumerate(big.id, QByteArrayLiteral("not-a-page"));
        QVERIFY(bogus->done);
        QVERIFY2(bogus->error, "an unknown page token must fail");
    }

    void testFetch_aChecksumMismatchFailsTheDownloadAndTheNextOneStillWorks()
    {
        startProbe();
        const Item alpha = spaceRoot(QStringLiteral("Alpha"));
        const Item readme = *named(enumerate(alpha.id)->items, QStringLiteral("readme.txt"));
        auto *am = _probe->fakeAm();
        bool corrupt = true;
        am->setOverride([am, &corrupt](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (op != QNetworkAccessManager::GetOperation) {
                return nullptr;
            }
            auto *reply = new FakeGetReply(am->currentRemoteState(), op, request, am);
            reply->setRawHeader("OC-Checksum", corrupt ? QByteArray("SHA1:0000000000000000000000000000000000000000") : "SHA1:" + FakeServerProbe::contentSha1(1000, 'R'));
            return reply;
        });

        QTemporaryFile bad;
        QVERIFY(bad.open());
        auto result = std::make_shared<std::pair<bool, Error>>();
        extensionSide()->fetchContents(readme.id, {}, ::dup(bad.handle()), QStringLiteral("bad"), [result](const Error &error, const Item &) {
            result->first = true;
            result->second = error;
        });
        QVERIFY(QTest::qWaitFor([&] { return result->first; }, 10s));
        QVERIFY(result->second);
        // told to the extension as a failure (not a cancellation, not success) and recorded once
        QVERIFY2(result->second.code != ErrorCode::None && result->second.code != ErrorCode::Cancelled, qPrintable(RecordingBackend::errorName(result->second)));
        QVERIFY(waitEvent(QStringLiteral("^FETCHED id=%1 size=\\d+ error=(?!None)\\w+ ms=\\d+$").arg(readme.id)) >= 0);
        QCOMPARE(count(QStringLiteral("^FETCHED id=%1 ").arg(readme.id)), 1);

        corrupt = false;
        QTemporaryFile good;
        QVERIFY(good.open());
        auto retry = std::make_shared<std::pair<bool, Error>>();
        extensionSide()->fetchContents(readme.id, {}, ::dup(good.handle()), QStringLiteral("good"), [retry](const Error &error, const Item &) {
            retry->first = true;
            retry->second = error;
        });
        QVERIFY(QTest::qWaitFor([&] { return retry->first; }, 10s));
        QVERIFY2(!retry->second, qPrintable(retry->second.message));
        good.seek(0);
        QCOMPARE(good.readAll(), QByteArray(1000, 'R'));
        QVERIFY(waitEvent(QStringLiteral("^FETCHED id=%1 size=1000 error=None ms=\\d+$").arg(readme.id)) >= 0);
    }

    // --- processes: the restart of a state dir, the real binary's quit sequence ---

private:
    /// All items the extension can see, one line each, plus the anchors: what a restart must reproduce.
    QStringList dumpWhatTheExtensionSees()
    {
        QStringList lines;
        QList<QString> containers{rootContainerId()};
        QSet<QString> seen;
        while (!containers.isEmpty()) {
            const QString container = containers.takeFirst();
            if (seen.contains(container)) {
                continue;
            }
            seen.insert(container);
            int pages = 0;
            const QList<Item> items = enumerateAll(container, &pages);
            QStringList mine;
            for (const auto &item : items) {
                mine << QStringLiteral("%1|%2|%3|%4|%5|%6|%7|%8")
                            .arg(item.id, item.parentId, item.name)
                            .arg(item.isDir ? 1 : 0)
                            .arg(item.size)
                            .arg(item.mtime)
                            .arg(QString::fromLatin1(item.contentVersion.toHex()), QString::fromLatin1(item.metadataVersion.toHex()));
                if (item.isDir) {
                    containers << item.id;
                }
            }
            mine.sort();
            lines << QStringLiteral("container %1: %2 items, %3 pages").arg(container).arg(items.size()).arg(pages);
            lines += mine;
        }
        return lines;
    }

    /// Runs this test binary on one function, with the loopback host, in its own process.
    static bool runHelper(const QString &function, const QString &stateDir, const QString &outFile, bool mutate = false)
    {
        QTemporaryDir loopbackRoot;
        QProcess process;
        auto environment = QProcessEnvironment::systemEnvironment();
        environment.insert(QStringLiteral("OWNCLOUD_FILEPROVIDER_TEST_ROOT"), loopbackRoot.path());
        environment.insert(QStringLiteral("FPPROBE_TEST_STATE"), stateDir);
        environment.insert(QStringLiteral("FPPROBE_TEST_OUT"), outFile);
        environment.insert(QStringLiteral("FPPROBE_TEST_MUTATE"), mutate ? QStringLiteral("1") : QString());
        process.setProcessEnvironment(environment);
        process.setProcessChannelMode(QProcess::MergedChannels);
        process.start(QCoreApplication::applicationFilePath(), {function, QStringLiteral("-silent")});
        if (!process.waitForFinished(180000)) {
            process.kill();
            process.waitForFinished();
            qWarning() << "helper timed out" << process.readAll().right(2000);
            return false;
        }
        if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
            qWarning() << "helper failed" << process.exitCode() << process.readAll().right(3000);
            return false;
        }
        return true;
    }

    static QUuid probeAccountUuid() { return QUuid(QStringLiteral("{6f707072-6f62-4566-a16b-6533e2f9d001}")); }

private Q_SLOTS:
    /// Only the test below runs it, in another process: dumps what the extension sees on its state dir.
    void helper_dumpWhatTheExtensionSees()
    {
        const QString state = qEnvironmentVariable("FPPROBE_TEST_STATE");
        const QString outFile = qEnvironmentVariable("FPPROBE_TEST_OUT");
        if (state.isEmpty() || outFile.isEmpty()) {
            QSKIP("a helper of testRestart_*: runs in its own process");
        }
        QVERIFY(QDir().mkpath(state + QStringLiteral("/config")));
        QVERIFY(QDir().mkpath(state + QStringLiteral("/cache")));
        ConfigFile::setConfDir(state + QStringLiteral("/config"));
        Account::setCommonCacheDirectory(state + QStringLiteral("/cache"));
        _probe = std::make_unique<FakeServerProbe>(probeAccountUuid(), [this](const QString &line) { _events << line; });
        startProbe();
        QVERIFY(waitEvent(QStringLiteral("^SCAN_DONE space=alpha ")) >= 0);
        QVERIFY(waitEvent(QStringLiteral("^SCAN_DONE space=beta ")) >= 0);

        if (qEnvironmentVariable("FPPROBE_TEST_MUTATE") == QLatin1String("1")) {
            // what the gate's steps 5 and 11 leave behind in the store, then the process ends
            const Item alpha = spaceRoot(QStringLiteral("Alpha"));
            const Item docs = *named(enumerate(alpha.id)->items, QStringLiteral("docs"));
            QVERIFY(!enumerate(docs.id)->error);
            QVERIFY(command(QStringLiteral("edit alpha docs/notes.txt")).startsWith(QStringLiteral("CHANGED ")));
            QVERIFY(command(QStringLiteral("add alpha l1-offline/")).startsWith(QStringLiteral("CHANGED ")));
            QVERIFY(command(QStringLiteral("add alpha l1-offline/inside.txt")).startsWith(QStringLiteral("CHANGED ")));
            QVERIFY(command(QStringLiteral("delete alpha readme.txt")).startsWith(QStringLiteral("CHANGED ")));
            QVERIFY(scanAndWait(QStringLiteral("alpha")));
            QVERIFY(!named(enumerate(alpha.id)->items, QStringLiteral("readme.txt")));
            QVERIFY(named(enumerate(alpha.id)->items, QStringLiteral("l1-offline")));
            QStringList lines = dumpWhatTheExtensionSees();
            QFile out(outFile);
            QVERIFY(out.open(QIODevice::WriteOnly | QIODevice::Truncate));
            out.write(lines.join(QLatin1Char('\n')).toUtf8());
            return;
        }

        QStringList lines = dumpWhatTheExtensionSees();
        lines << QStringLiteral("anchor: %1").arg(QString::fromUtf8(anchor()));
        // the same after a pass over the unchanged server
        QVERIFY(scanAndWait(QStringLiteral("alpha")));
        QVERIFY(scanAndWait(QStringLiteral("beta")));
        QStringList again = dumpWhatTheExtensionSees();
        QVERIFY2(again == lines.mid(0, again.size()), "a pass over an unchanged server changed what the extension sees");
        lines << QStringLiteral("anchor after a scan: %1").arg(QString::fromUtf8(anchor()));
        // restart-visible state of the server, in case a command ran before
        lines << QStringLiteral("info: %1").arg(command(QStringLiteral("info alpha docs/notes.txt")));
        QFile out(outFile);
        QVERIFY(out.open(QIODevice::WriteOnly | QIODevice::Truncate));
        out.write(lines.join(QLatin1Char('\n')).toUtf8());
    }

    void testRestart_theSameStateDirReproducesTheSameIdsAndVersionsInAnotherProcess()
    {
        QTemporaryDir work;
        QVERIFY(work.isValid());
        const QString state = work.filePath(QStringLiteral("state"));
        const QString first = work.filePath(QStringLiteral("first.txt"));
        const QString second = work.filePath(QStringLiteral("second.txt"));
        const QString fresh = work.filePath(QStringLiteral("fresh.txt"));
        QVERIFY(runHelper(QStringLiteral("helper_dumpWhatTheExtensionSees"), state, first));
        QVERIFY(runHelper(QStringLiteral("helper_dumpWhatTheExtensionSees"), state, second));
        QVERIFY(runHelper(QStringLiteral("helper_dumpWhatTheExtensionSees"), work.filePath(QStringLiteral("other-state")), fresh));

        // the process before the restart had changed the server and left the store with the changes
        const QString mutated = work.filePath(QStringLiteral("mutated.txt"));
        const QString converged = work.filePath(QStringLiteral("converged.txt"));
        const QString mutatedState = work.filePath(QStringLiteral("mutated-state"));
        QVERIFY(runHelper(QStringLiteral("helper_dumpWhatTheExtensionSees"), mutatedState, mutated, true));
        QVERIFY(runHelper(QStringLiteral("helper_dumpWhatTheExtensionSees"), mutatedState, converged));

        const auto read = [](const QString &path) {
            QFile file(path);
            return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()).split(QLatin1Char('\n')) : QStringList();
        };
        const QStringList a = read(first);
        const QStringList b = read(second);
        const QStringList c = read(fresh);
        // 2 Spaces' trees: the 5,000 entries of big and the rest
        QVERIFY2(a.size() > FakeServerProbe::bigFolderEntries, qPrintable(QString::number(a.size())));
        QVERIFY(std::any_of(a.cbegin(), a.cend(), [](const QString &l) { return l.endsWith(QStringLiteral(": 5000 items, 25 pages")); }));

        // item lines: identical across processes, restarted or fresh
        const auto items = [](const QStringList &lines) { return lines.filter(QRegularExpression(QStringLiteral("^(container |[^:]*\\|)"))); };
        QCOMPARE(items(b).size(), items(a).size());
        QCOMPARE(items(b), items(a));
        QCOMPARE(items(c), items(a));
        // the changes were in the store, then the seeded server came back: the start's scan undoes them
        const QStringList m = read(mutated);
        const QStringList converge = read(converged);
        QVERIFY2(m.filter(QStringLiteral("|l1-offline|")).size() == 1, "the helper's changes reached the store");
        QVERIFY(m != a);
        QVERIFY2(converge.filter(QStringLiteral("|l1-offline|")).isEmpty(), "Alpha/l1-offline is back in the store after a restart on the seeded server");
        QVERIFY2(!converge.filter(QStringLiteral("|readme.txt|")).isEmpty(), "readme.txt is back");
        QCOMPARE(items(converge), items(a));
        // the server's own ids and etags too
        QCOMPARE(b.filter(QStringLiteral("info: ")), a.filter(QStringLiteral("info: ")));
        QCOMPARE(c.filter(QStringLiteral("info: ")), a.filter(QStringLiteral("info: ")));
        QCOMPARE(a.filter(QStringLiteral("info: ")).size(), 1);
        FileInfo seed = FakeServerProbe::seedTree();
        const FileInfo *notes = seed.find(QStringLiteral("alpha/docs/notes.txt"));
        QVERIFY(a.filter(QStringLiteral("info: ")).first().contains(QStringLiteral("id=%1 etag=%2").arg(QString::fromUtf8(notes->fileId), QString::fromUtf8(notes->etag))));
        // the anchor (store uuid | sequence): a pass over an unchanged server doesn't move it, and a restart
        // finds the same store at the same place, so the anchors the system saved stay valid
        const QStringList anchorA = a.filter(QRegularExpression(QStringLiteral("^anchor: .+\\|\\d+$")));
        QCOMPARE(anchorA.size(), 1);
        QCOMPARE(a.filter(QStringLiteral("anchor after a scan: ")).first().section(QStringLiteral(": "), 1), anchorA.first().section(QStringLiteral(": "), 1));
        QCOMPARE(b.filter(QRegularExpression(QStringLiteral("^anchor"))), a.filter(QRegularExpression(QStringLiteral("^anchor"))));
    }

private:
    /** The built owncloud-fpprobe, started only with the loopback host (OWNCLOUD_FILEPROVIDER_TEST_ROOT in
     * its environment): it must never reach the system's File Provider, so every run checks that the
     * domain root it reports is below this test's own root, and kills the process if not.
     */
    struct ProbeProcess
    {
        QTemporaryDir ownRoot;
        QTemporaryDir ownState;
        QString rootDir;
        QString stateDir;
        QProcess process;
        QStringList lines;
        QString buffer;
        bool wrongHost = false;

        /// rootDir / stateDir: those of an earlier process, to run on the same loopback root or state dir.
        explicit ProbeProcess(const QString &sharedRoot = {}, const QString &sharedState = {})
            : rootDir(sharedRoot.isEmpty() ? ownRoot.path() : sharedRoot)
            , stateDir(sharedState.isEmpty() ? ownState.path() : sharedState)
        {
        }

        bool start(const QStringList &arguments)
        {
            auto environment = QProcessEnvironment::systemEnvironment();
            environment.insert(QStringLiteral("OWNCLOUD_FILEPROVIDER_TEST_ROOT"), rootDir);
            process.setProcessEnvironment(environment);
            QObject::connect(&process, &QProcess::readyReadStandardOutput, &process, [this] {
                buffer += QString::fromUtf8(process.readAllStandardOutput());
                while (buffer.contains(QLatin1Char('\n'))) {
                    const auto end = buffer.indexOf(QLatin1Char('\n'));
                    const QString line = buffer.left(end);
                    buffer.remove(0, end + 1);
                    lines << line;
                    const QString reported = line.mid(QStringLiteral("ROOT_PATH=").size());
                    if (line.startsWith(QStringLiteral("ROOT_PATH=")) && !reported.startsWith(rootDir) && !reported.startsWith(QDir(rootDir).canonicalPath())) {
                        wrongHost = true;
                        process.kill();
                    }
                }
            });
            process.start(QStringLiteral(FPPROBE_BINARY), arguments);
            return process.waitForStarted(10000);
        }

        int indexOf(const QString &pattern, int from = 0) const
        {
            const QRegularExpression re(pattern);
            for (int i = from; i < lines.size(); ++i) {
                if (re.match(lines.at(i)).hasMatch()) {
                    return i;
                }
            }
            return -1;
        }
        bool waitLine(const QString &pattern, int from = 0)
        {
            // also ends when the process does
            const bool found = QTest::qWaitFor([&] { return indexOf(pattern, from) >= 0 || wrongHost || process.state() == QProcess::NotRunning; }, 60s) && !wrongHost
                && indexOf(pattern, from) >= 0;
            if (!found) {
                qWarning() << "no line" << pattern << "state" << process.state() << "exit" << process.exitStatus() << process.exitCode() << "stderr tail"
                           << process.readAllStandardError().right(1500);
            }
            return found;
        }
        bool waitFinished(int ms = 20000)
        {
            return QTest::qWaitFor([&] { return process.state() == QProcess::NotRunning; }, std::chrono::milliseconds(ms));
        }
        QString domainDir() const { return QDir(rootDir).filePath(FakeServerProbe::domainId()); }
        ~ProbeProcess()
        {
            if (process.state() != QProcess::NotRunning) {
                process.kill();
                process.waitForFinished(5000);
            }
        }
    };

    static QStringList fakeServerArgs(const ProbeProcess &p) { return {QStringLiteral("--fake-server"), QStringLiteral("--state-dir"), p.stateDir}; }

private Q_SLOTS:
    void testProcess_theEndOfTheControlChannelQuitsThroughTheAppsQuitSequence()
    {
        ProbeProcess p;
        QVERIFY(p.start(fakeServerArgs(p)));
        QVERIFY2(p.waitLine(QStringLiteral("^READY$")), qPrintable(p.lines.join(QLatin1Char('|'))));
        p.process.closeWriteChannel();
        QVERIFY(p.waitFinished());
        QCOMPARE(p.process.exitStatus(), QProcess::NormalExit);
        QCOMPARE(p.process.exitCode(), 0);
        const int closed = p.indexOf(QStringLiteral("^CONTROL_CLOSED$"));
        const int disconnect = p.indexOf(QStringLiteral("^DISCONNECT_DOMAIN temporary=1 reason=.* is not running$"));
        QVERIFY2(closed >= 0, qPrintable(p.lines.join(QLatin1Char('|'))));
        QVERIFY2(disconnect > closed, qPrintable(p.lines.join(QLatin1Char('|'))));
        QVERIFY(p.indexOf(QStringLiteral("^DISCONNECTED$"), disconnect) > disconnect);
        // no BYE (nobody typed quit), and the domain is kept
        QCOMPARE(p.indexOf(QStringLiteral("^BYE$")), -1);
        QCOMPARE(p.indexOf(QStringLiteral("DOMAIN_REMOVED")), -1);
        QCOMPARE(p.indexOf(QStringLiteral("^ERROR")), -1);
        QVERIFY(QDir(p.domainDir()).exists());
    }

    void testProcess_quitSaysByeThenDisconnectsTemporarilyAndKeepsTheDomain()
    {
        ProbeProcess p;
        QVERIFY(p.start(fakeServerArgs(p)));
        QVERIFY(p.waitLine(QStringLiteral("^READY$")));
        // the domain is added only once
        QCOMPARE(p.lines.filter(QRegularExpression(QStringLiteral("^DOMAIN_ADDED$"))).size(), 1);
        p.process.write("quit\n");
        QVERIFY(p.waitFinished());
        QCOMPARE(p.process.exitStatus(), QProcess::NormalExit);
        QCOMPARE(p.process.exitCode(), 0);
        const int bye = p.indexOf(QStringLiteral("^BYE$"));
        const int disconnect = p.indexOf(QStringLiteral("^DISCONNECT_DOMAIN temporary=1 "));
        QVERIFY(bye >= 0);
        QVERIFY2(disconnect > bye, qPrintable(p.lines.join(QLatin1Char('|'))));
        QCOMPARE(p.indexOf(QStringLiteral("^CONTROL_CLOSED$")), -1);
        QCOMPARE(p.indexOf(QStringLiteral("DOMAIN_REMOVED")), -1);
        QVERIFY(QDir(p.domainDir()).exists());
    }

    void testProcess_sigtermAndSigintQuitCleanlyAlsoBeforeReady()
    {
        for (const int signo : {SIGTERM, SIGINT}) {
            ProbeProcess p;
            QVERIFY(p.start(fakeServerArgs(p)));
            QVERIFY(p.waitLine(QStringLiteral("^READY$")));
            QCOMPARE(::kill(static_cast<pid_t>(p.process.processId()), signo), 0);
            QVERIFY2(p.waitFinished(), qPrintable(QString::number(signo)));
            QCOMPARE(p.process.exitStatus(), QProcess::NormalExit);
            QCOMPARE(p.process.exitCode(), 0);
            const int disconnect = p.indexOf(QStringLiteral("^DISCONNECT_DOMAIN temporary=1 "));
            QVERIFY2(disconnect >= 0, qPrintable(p.lines.join(QLatin1Char('|'))));
            QVERIFY(p.indexOf(QStringLiteral("^DISCONNECTED$"), disconnect) > disconnect);
            QCOMPARE(p.indexOf(QStringLiteral("^BYE$")), -1);
            QCOMPARE(p.indexOf(QStringLiteral("^CONTROL_CLOSED$")), -1);
            QCOMPARE(p.indexOf(QStringLiteral("DOMAIN_REMOVED")), -1);
            QVERIFY(QDir(p.domainDir()).exists());
        }
        // as soon as the domain exists, before the Spaces are started
        ProbeProcess early;
        QVERIFY(early.start(fakeServerArgs(early)));
        QVERIFY(early.waitLine(QStringLiteral("^ROOT_PATH=")));
        QCOMPARE(::kill(static_cast<pid_t>(early.process.processId()), SIGTERM), 0);
        QVERIFY(early.waitFinished());
        QCOMPARE(early.process.exitStatus(), QProcess::NormalExit);
        QCOMPARE(early.process.exitCode(), 0);
        QCOMPARE(early.indexOf(QStringLiteral("DOMAIN_REMOVED")), -1);
    }

    void testProcess_aRestartOnTheSameStateDirServesTheSeededServerAgain()
    {
        const QStringList paths = {QStringLiteral("readme.txt"), QStringLiteral("docs"), QStringLiteral("docs/notes.txt"), QStringLiteral("media/large.bin"),
            QStringLiteral("big"), QStringLiteral("big/file-04999.txt")};
        const auto infos = [&paths](ProbeProcess &p) {
            QStringList out;
            for (const auto &path : paths) {
                const QString pattern = QStringLiteral("^INFO space=alpha path=%1 ").arg(QRegularExpression::escape(path));
                const int mark = static_cast<int>(p.lines.size());
                p.process.write(("info alpha " + path + "\n").toUtf8());
                if (!p.waitLine(pattern, mark)) {
                    return QStringList{QStringLiteral("no reply for ") + path};
                }
                out << p.lines.at(p.indexOf(pattern, mark));
            }
            return out;
        };

        ProbeProcess p;
        QVERIFY(p.start(fakeServerArgs(p)));
        QVERIFY(p.waitLine(QStringLiteral("^READY$")));
        const QStringList seeded = infos(p);
        QCOMPARE(seeded.size(), paths.size());
        // the seed's ids and etags, derived from the paths
        FileInfo seed = FakeServerProbe::seedTree();
        const FileInfo *notes = seed.find(QStringLiteral("alpha/docs/notes.txt"));
        QVERIFY2(seeded.at(2).endsWith(QStringLiteral("id=%1 etag=%2").arg(QString::fromUtf8(notes->fileId), QString::fromUtf8(notes->etag))), qPrintable(seeded.at(2)));

        // the changes of the gate's steps 5 and 11
        const int mark = static_cast<int>(p.lines.size());
        p.process.write("edit alpha docs/notes.txt\nadd alpha l1-offline/\ndelete alpha readme.txt\n");
        QVERIFY(p.waitLine(QStringLiteral("^CHANGED delete alpha/readme.txt$"), mark));
        // the edit shows (readme.txt is gone: its reply is an error, so only notes.txt is compared)
        const int infoMark = static_cast<int>(p.lines.size());
        p.process.write("info alpha docs/notes.txt\n");
        QVERIFY(p.waitLine(QStringLiteral("^INFO space=alpha path=docs/notes.txt "), infoMark));
        QVERIFY(p.lines.at(p.indexOf(QStringLiteral("^INFO space=alpha path=docs/notes.txt "), infoMark)) != seeded.at(2));
        p.process.write("info alpha readme.txt\n");
        QVERIFY(p.waitLine(QStringLiteral("^ERROR command info: "), infoMark));
        p.process.write("quit\n");
        QVERIFY(p.waitFinished());
        QCOMPARE(p.process.exitCode(), 0);

        // the same state dir and loopback root, a new process: the seeded server again, with the same ids and etags
        ProbeProcess second(p.rootDir, p.stateDir);
        QVERIFY(second.start(fakeServerArgs(second)));
        QVERIFY(second.waitLine(QStringLiteral("^READY$")));
        QCOMPARE(infos(second), seeded);
        QCOMPARE(second.indexOf(QStringLiteral("l1-offline")), -1);
        second.process.write("quit\n");
        QVERIFY(second.waitFinished());
        QCOMPARE(second.process.exitCode(), 0);
        // both processes used the one item store of the fixed account, in the state dir (not a new one per run)
        QCOMPARE(QDir(p.stateDir + QStringLiteral("/config/fileprovider")).entryList(QDir::Dirs | QDir::NoDotAndDotDot),
            (QStringList{probeAccountUuid().toString(QUuid::WithoutBraces)}));
        QVERIFY(QFile::exists(p.stateDir + QStringLiteral("/config/fileprovider/") + probeAccountUuid().toString(QUuid::WithoutBraces) + QStringLiteral("/items.db")));
    }

    void testProcess_usageErrorsExitWith2AndAStateDirThatCantBeMadeWith1()
    {
        const auto run = [](const QStringList &arguments, QString *out = nullptr) {
            ProbeProcess p;
            if (!p.start(arguments)) {
                return -100;
            }
            p.process.closeWriteChannel();
            if (!p.waitFinished(30000)) {
                return -101;
            }
            if (out) {
                *out = p.lines.join(QLatin1Char('\n'));
            }
            return p.process.exitStatus() == QProcess::NormalExit ? p.process.exitCode() : -102;
        };
        QCOMPARE(run({}), 2);
        QCOMPARE(run({QStringLiteral("--bogus")}), 2);
        QCOMPARE(run({QStringLiteral("--fake-server"), QStringLiteral("--bogus")}), 2);
        QCOMPARE(run({QStringLiteral("--fake-server"), QStringLiteral("--state-dir")}), 2);
        QCOMPARE(run({QStringLiteral("--fake-server"), QStringLiteral("--state-dir"), QString()}), 2);
        QCOMPARE(run({QStringLiteral("--fake-server"), QStringLiteral("--remove"), QStringLiteral("--state-dir"), QStringLiteral("x")}), 2);
        QCOMPARE(run({QStringLiteral("--fake-server"), QStringLiteral("--static")}), 2);
        QCOMPARE(run({QStringLiteral("--static"), QStringLiteral("--fake-server")}), 2);
        QCOMPARE(run({QStringLiteral("--fake-server"), QStringLiteral("--event-times")}), 2);
        QCOMPARE(run({QStringLiteral("--fake-server"), QStringLiteral("--event-times"), QString()}), 2);
        QCOMPARE(run({QStringLiteral("--fake-server"), QStringLiteral("--state-dir"), QStringLiteral("x"), QStringLiteral("--state-dir"), QStringLiteral("y")}), 2);
        QCOMPARE(run({QStringLiteral("--fake-server"), QStringLiteral("--event-times"), QStringLiteral("x"), QStringLiteral("--event-times"), QStringLiteral("y")}), 2);
        QCOMPARE(run({QStringLiteral("--fake-server"), QStringLiteral("--remove"), QStringLiteral("--event-times"), QStringLiteral("x")}), 2);
        QCOMPARE(run({QStringLiteral("--fake-server"), QStringLiteral("--exists-on-attach")}), 2);
        QCOMPARE(run({QStringLiteral("--fake-server"), QStringLiteral("--exists-on-attach"), QStringLiteral("gamma")}), 2);
        QCOMPARE(run({QStringLiteral("--fake-server"), QStringLiteral("--exists-on-attach"), QStringLiteral("alpha"), QStringLiteral("--exists-on-attach"), QStringLiteral("beta")}), 2);
        QCOMPARE(run({QStringLiteral("--fake-server"), QStringLiteral("--remove"), QStringLiteral("--exists-on-attach"), QStringLiteral("alpha")}), 2);
        QString out;
        QCOMPARE(run({QStringLiteral("--fake-server"), QStringLiteral("--state-dir"), QStringLiteral("/dev/null/state")}, &out), 1);
        QVERIFY2(out.contains(QStringLiteral("ERROR cannot create the state dir")), qPrintable(out));
        QTemporaryDir state;
        QCOMPARE(run({QStringLiteral("--fake-server"), QStringLiteral("--state-dir"), state.path(), QStringLiteral("--event-times"), QStringLiteral("/dev/null/times")}, &out), 1);
        QVERIFY2(out.contains(QStringLiteral("ERROR cannot open the event times file /dev/null/times")), qPrintable(out));
    }

    void testProcess_eventTimesRepeatEveryLineWithTheTimeItWasPrinted()
    {
        ProbeProcess p;
        const QString timesFile = p.stateDir + QStringLiteral("/events.times");
        const qint64 before = QDateTime::currentMSecsSinceEpoch();
        // the options in either order
        QVERIFY(p.start({QStringLiteral("--fake-server"), QStringLiteral("--event-times"), timesFile, QStringLiteral("--state-dir"), p.stateDir}));
        QVERIFY(p.waitLine(QStringLiteral("^READY$")));
        p.process.write("info alpha docs/notes.txt\nlist alpha docs\nquit\n");
        QVERIFY(p.waitFinished());
        QCOMPARE(p.process.exitCode(), 0);
        const qint64 after = QDateTime::currentMSecsSinceEpoch();

        QFile file(timesFile);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QStringList timed = QString::fromUtf8(file.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        // line n of the file is line n of stdout: a gate's marks count in both
        QCOMPARE(timed.size(), p.lines.size());
        qint64 last = before;
        for (qsizetype i = 0; i < timed.size(); ++i) {
            const QString &line = timed.at(i);
            const qsizetype blank = line.indexOf(QLatin1Char(' '));
            QVERIFY2(blank > 0, qPrintable(line));
            bool ok = false;
            const qint64 ms = line.left(blank).toLongLong(&ok);
            QVERIFY2(ok, qPrintable(line));
            QCOMPARE(line.mid(blank + 1), p.lines.at(i));
            // in the order printed, within the run
            QVERIFY2(ms >= last && ms <= after, qPrintable(line));
            last = ms;
        }
        QVERIFY(p.indexOf(QStringLiteral("^LIST space=alpha path=docs ")) >= 0);
    }

    /// --exists-on-attach: the probe looks at the Space's folder as soon as it is attached (live_gate_l2.sh --exists-check)
    void testProcess_existsOnAttach()
    {
        ProbeProcess p;
        QVERIFY(p.start({QStringLiteral("--fake-server"), QStringLiteral("--state-dir"), p.stateDir, QStringLiteral("--exists-on-attach"), QStringLiteral("alpha")}));
        QVERIFY(p.waitLine(QStringLiteral("^READY$")));
        const int attachedAt = p.indexOf(QStringLiteral("^ATTACHED space=alpha "));
        QVERIFY(attachedAt >= 0);
        QCOMPARE(p.indexOf(QStringLiteral("^EXISTS space=alpha exists=[01] ms=\\d+ when=attach path=.*/Alpha/$")), attachedAt + 1);
        p.process.write("exists beta\nquit\n");
        QVERIFY(p.waitFinished());
        QCOMPARE(p.process.exitCode(), 0);
        QVERIFY(p.indexOf(QStringLiteral("^EXISTS space=beta exists=[01] ms=\\d+ when=command path=.*/Beta/$")) > attachedAt);
    }

    void testProcess_removeTakesTheDomainOutAndIsRepeatable()
    {
        // a quit probe leaves the domain: --remove (the gate's step 14 and its cleanup) takes it out
        ProbeProcess p;
        QVERIFY(p.start(fakeServerArgs(p)));
        QVERIFY(p.waitLine(QStringLiteral("^READY$")));
        p.process.write("quit\n");
        QVERIFY(p.waitFinished());
        QVERIFY(QDir(p.domainDir()).exists());

        ProbeProcess first(p.rootDir);
        QVERIFY(first.start({QStringLiteral("--fake-server"), QStringLiteral("--remove")}));
        QVERIFY(first.waitFinished(30000));
        QCOMPARE(first.process.exitStatus(), QProcess::NormalExit);
        QCOMPARE(first.process.exitCode(), 0);
        QVERIFY2(first.indexOf(QStringLiteral("^DOMAIN_REMOVED$")) >= 0, qPrintable(first.lines.join(QLatin1Char('|'))));
        QVERIFY(!QDir(p.domainDir()).exists());

        // the gate retries it: with nothing left it still exits 0 and says which of the two it is
        ProbeProcess again(p.rootDir);
        QVERIFY(again.start({QStringLiteral("--fake-server"), QStringLiteral("--remove")}));
        QVERIFY(again.waitFinished(30000));
        QCOMPARE(again.process.exitStatus(), QProcess::NormalExit);
        QCOMPARE(again.process.exitCode(), 0);
        QVERIFY2(again.indexOf(QStringLiteral("^(DOMAIN_REMOVED|DOMAIN_NOT_FOUND)$")) >= 0, qPrintable(again.lines.join(QLatin1Char('|'))));
    }
};

QTEST_GUILESS_MAIN(TestFakeServerProbe)
#include "testfakeserverprobe.moc"
