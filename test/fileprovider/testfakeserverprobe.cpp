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

#include "testutils/syncenginetestutils.h"

#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include <csignal>
#include <fcntl.h>
#include <memory>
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
};

QTEST_GUILESS_MAIN(TestFakeServerProbe)
#include "testfakeserverprobe.moc"
