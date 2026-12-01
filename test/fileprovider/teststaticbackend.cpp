// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

// The backend of `owncloud-fpprobe --static`, driven through BackendService only. No host, no
// NSFileProviderManager, no domain: nothing here touches the system's File Provider.

#include "staticbackend.h"

#include <QtTest>

#include <csignal>
#include <fcntl.h>
#include <unistd.h>

using namespace OCC::FileProvider;

namespace {

constexpr qint64 protocolVersion = 1;
const QString domainId = QStringLiteral("test-domain");

// Spelled out, not taken from helloContents(): live_gate_l0.sh compares the materialized file with this text.
const QByteArray expectedHello = QByteArrayLiteral("ownCloud File Provider probe: hello\n");

/// A pipe: write end for the backend, read end for the test (non-blocking, so "closed" is told from "open and empty").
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
            ::fcntl(readFd, F_SETFL, ::fcntl(readFd, F_GETFL) | O_NONBLOCK);
        }
    }
    ~Pipe()
    {
        if (readFd >= 0) {
            ::close(readFd);
        }
        if (writeFd >= 0) {
            ::close(writeFd);
        }
    }
    /// The backend closed the write end, once the pipe is drained.
    void closeReadEnd()
    {
        ::close(readFd);
        readFd = -1;
    }
    /// Everything the backend wrote, up to the end of the stream; sets \a closed when the end was reached (write end closed).
    QByteArray drain(bool *closed)
    {
        QByteArray data;
        char buffer[256];
        for (;;) {
            const ssize_t n = ::read(readFd, buffer, sizeof(buffer));
            if (n > 0) {
                data.append(buffer, n);
                continue;
            }
            *closed = (n == 0);
            return data;
        }
    }
};

QStringList ids(const QList<Item> &items)
{
    QStringList out;
    for (const auto &item : items) {
        out << item.id;
    }
    out.sort();
    return out;
}

} // namespace

class TestStaticBackend : public QObject
{
    Q_OBJECT

    QStringList _reports;
    std::unique_ptr<StaticBackend> _backend;

    struct Enumeration
    {
        int calls = 0;
        Error error;
        QList<Item> items;
        QByteArray nextPage;
    };

    Enumeration enumerate(const QString &container, const QByteArray &page = {})
    {
        Enumeration result;
        _backend->enumerateItems(container, page, [&](const Error &e, const QList<Item> &items, const QByteArray &next) {
            ++result.calls;
            result.error = e;
            result.items = items;
            result.nextPage = next;
        });
        return result;
    }

private Q_SLOTS:
    void initTestCase()
    {
        // a write to a pipe nobody reads must fail with EPIPE, not kill the test
        ::signal(SIGPIPE, SIG_IGN);
    }

    void init()
    {
        _reports.clear();
        _backend = std::make_unique<StaticBackend>(protocolVersion, domainId, [this](const QString &line) { _reports << line; });
    }

    void testHelloContents_matchTheGateScript()
    {
        QCOMPARE(StaticBackend::helloContents(), expectedHello);
        QFile script(QStringLiteral(SOURCEDIR "/test/fileprovider/live_gate_l0.sh"));
        QVERIFY(script.open(QIODevice::ReadOnly));
        const QByteArray text = script.readAll();
        const QByteArray line = "HELLO_CONTENTS='" + expectedHello.chopped(1) + "'";
        QVERIFY2(text.contains(line), "live_gate_l0.sh's HELLO_CONTENTS differs from the probe's contents");
    }

    void testHello_matchingVersionAndDomain_ok()
    {
        int calls = 0;
        _backend->hello(protocolVersion, domainId, [&](const Error &error, bool ok, const QString &appVersion) {
            ++calls;
            QVERIFY(!error);
            QVERIFY(ok);
            QVERIFY(!appVersion.isEmpty());
        });
        QCOMPARE(calls, 1);
        QCOMPARE(_reports, {QStringLiteral("HELLO version=1")});
    }

    void testHello_versionMismatch_notOkAndStillReported()
    {
        int calls = 0;
        _backend->hello(protocolVersion + 1, domainId, [&](const Error &error, bool ok, const QString &) {
            ++calls;
            QVERIFY(!error);
            QVERIFY(!ok);
        });
        QCOMPARE(calls, 1);
        // live_gate_l0.sh sees which version the extension spoke, also when the probe refuses it
        QCOMPARE(_reports, {QStringLiteral("HELLO version=2")});
    }

    void testHello_foreignDomain_notPermitted()
    {
        int calls = 0;
        _backend->hello(protocolVersion, QStringLiteral("other-domain"), [&](const Error &error, bool ok, const QString &) {
            ++calls;
            QCOMPARE(error.code, ErrorCode::NotPermitted);
            QVERIFY(!ok);
        });
        QCOMPARE(calls, 1);
    }

    void testEnumerate_root_listsProbeFolderOnly()
    {
        const auto result = enumerate(rootContainerId());
        QCOMPARE(result.calls, 1);
        QVERIFY(!result.error);
        QCOMPARE(ids(result.items), {QStringLiteral("probe")});
        QVERIFY(result.nextPage.isEmpty());
        QVERIFY(result.items.first().isDir);
        QCOMPARE(result.items.first().parentId, rootContainerId());
        QCOMPARE(_reports, {QStringLiteral("ENUMERATE container=%1").arg(rootContainerId())});
    }

    void testEnumerate_probeFolder_listsHelloAndUnlisted()
    {
        const auto result = enumerate(QStringLiteral("probe"));
        QCOMPARE(result.calls, 1);
        QVERIFY(!result.error);
        QCOMPARE(ids(result.items), (QStringList{QStringLiteral("probe-hello"), QStringLiteral("probe-unlisted")}));
        QVERIFY(result.nextPage.isEmpty());
        for (const auto &item : result.items) {
            if (item.id == QLatin1String("probe-hello")) {
                QVERIFY(!item.isDir);
                QCOMPARE(item.name, QStringLiteral("hello.txt"));
                QCOMPARE(item.size, expectedHello.size());
            }
        }
        QCOMPARE(_reports, {QStringLiteral("ENUMERATE container=probe")});
    }

    void testEnumerate_unlisted_empty()
    {
        const auto result = enumerate(QStringLiteral("probe-unlisted"));
        QCOMPARE(result.calls, 1);
        QVERIFY(!result.error);
        QVERIFY(result.items.isEmpty());
        QVERIFY(result.nextPage.isEmpty());
    }

    void testEnumerate_workingSet_everyItem()
    {
        const auto result = enumerate(workingSetId());
        QCOMPARE(result.calls, 1);
        QVERIFY(!result.error);
        QCOMPARE(ids(result.items), (QStringList{QStringLiteral("probe"), QStringLiteral("probe-hello"), QStringLiteral("probe-unlisted")}));
        QVERIFY(result.nextPage.isEmpty());
    }

    void testEnumerate_unknownContainer_noSuchItem()
    {
        const auto result = enumerate(QStringLiteral("nope"));
        QCOMPARE(result.calls, 1);
        QCOMPARE(result.error.code, ErrorCode::NoSuchItem);
        QVERIFY(result.items.isEmpty());
    }

    void testEnumerate_nonEmptyPage_pageExpired_forEveryContainer()
    {
        for (const QString &container : {rootContainerId(), QStringLiteral("probe"), QStringLiteral("probe-unlisted"), workingSetId()}) {
            const auto result = enumerate(container, "stale-token");
            QCOMPARE(result.calls, 1);
            QCOMPARE(result.error.code, ErrorCode::PageExpired);
            QVERIFY2(result.items.isEmpty(), qPrintable(container));
            QVERIFY(result.nextPage.isEmpty());
        }
    }

    void testItemForIdentifier()
    {
        const QStringList known{rootContainerId(), QStringLiteral("probe"), QStringLiteral("probe-hello"), QStringLiteral("probe-unlisted")};
        for (const QString &id : known) {
            int calls = 0;
            _backend->itemForIdentifier(id, [&](const Error &error, const Item &item) {
                ++calls;
                QVERIFY(!error);
                QCOMPARE(item.id, id);
            });
            QCOMPARE(calls, 1);
        }
        int calls = 0;
        _backend->itemForIdentifier(QStringLiteral("nope"), [&](const Error &error, const Item &) {
            ++calls;
            QCOMPARE(error.code, ErrorCode::NoSuchItem);
        });
        QCOMPARE(calls, 1);
    }

    void testAnchorAndChanges_constantForEveryContainer()
    {
        QByteArray first;
        for (const QString &container : {rootContainerId(), QStringLiteral("probe"), workingSetId(), QStringLiteral("nope")}) {
            int calls = 0;
            QByteArray anchor;
            _backend->currentSyncAnchor(container, [&](const Error &error, const QByteArray &a) {
                ++calls;
                QVERIFY(!error);
                anchor = a;
            });
            QCOMPARE(calls, 1);
            QVERIFY(!anchor.isEmpty());
            if (first.isEmpty()) {
                first = anchor;
            }
            QCOMPARE(anchor, first);

            // from any anchor, also an old one: nothing changed, the same anchor back, nothing more coming
            for (const QByteArray &from : {QByteArray(), anchor, QByteArray("some-older-anchor")}) {
                int changeCalls = 0;
                _backend->enumerateChanges(container, from, 100, [&](const Error &error, const QList<Item> &updated, const QStringList &deleted,
                                                                      const QByteArray &newAnchor, bool moreComing) {
                    ++changeCalls;
                    QVERIFY(!error);
                    QVERIFY(updated.isEmpty());
                    QVERIFY(deleted.isEmpty());
                    QCOMPARE(newAnchor, first);
                    QVERIFY(!moreComing);
                });
                QCOMPARE(changeCalls, 1);
            }
        }
    }

    void testFetchContents_writesExactBytesAndClosesFd()
    {
        Pipe pipe;
        QVERIFY(pipe.writeFd >= 0);
        int calls = 0;
        _backend->fetchContents(QStringLiteral("probe-hello"), "fpprobe-content-1", pipe.writeFd, QStringLiteral("t1"), [&](const Error &error, const Item &item) {
            ++calls;
            QVERIFY(!error);
            QCOMPARE(item.id, QStringLiteral("probe-hello"));
            QCOMPARE(item.size, expectedHello.size());
        });
        // the backend owns the descriptor now
        const int writeFd = std::exchange(pipe.writeFd, -1);
        QCOMPARE(calls, 1);
        bool closed = false;
        QCOMPARE(pipe.drain(&closed), expectedHello);
        QVERIFY2(closed, "the backend left the write end open");
        QVERIFY2(::fcntl(writeFd, F_GETFD) == -1, "the descriptor is still open");
        QCOMPARE(_reports, {QStringLiteral("FETCH id=probe-hello")});
    }

    void testFetchContents_unknownId_noSuchItemAndClosesFd()
    {
        Pipe pipe;
        int calls = 0;
        _backend->fetchContents(QStringLiteral("probe"), {}, pipe.writeFd, QStringLiteral("t"), [&](const Error &error, const Item &) {
            ++calls;
            QCOMPARE(error.code, ErrorCode::NoSuchItem);
        });
        pipe.writeFd = -1;
        QCOMPARE(calls, 1);
        bool closed = false;
        QVERIFY(pipe.drain(&closed).isEmpty());
        QVERIFY(closed);
        // reported even though it fails: the gate waits for the request
        QCOMPARE(_reports, {QStringLiteral("FETCH id=probe")});
    }

    void testFetchContents_noDescriptor_cannotSynchronize()
    {
        int calls = 0;
        _backend->fetchContents(QStringLiteral("probe-hello"), {}, -1, QStringLiteral("t"), [&](const Error &error, const Item &) {
            ++calls;
            QCOMPARE(error.code, ErrorCode::CannotSynchronize);
        });
        QCOMPARE(calls, 1);
    }

    void testFetchContents_readerGone_cannotSynchronizeAndClosesFd()
    {
        Pipe pipe;
        pipe.closeReadEnd();
        const int writeFd = std::exchange(pipe.writeFd, -1);
        int calls = 0;
        _backend->fetchContents(QStringLiteral("probe-hello"), {}, writeFd, QStringLiteral("t"), [&](const Error &error, const Item &) {
            ++calls;
            QCOMPARE(error.code, ErrorCode::CannotSynchronize);
        });
        QCOMPARE(calls, 1);
        QVERIFY2(::fcntl(writeFd, F_GETFD) == -1, "the descriptor is still open");
    }

    void testWrites_notPermittedAndCloseFd()
    {
        const auto isClosed = [](int fd) { return ::fcntl(fd, F_GETFD) == -1; };

        {
            Pipe pipe;
            const int fd = std::exchange(pipe.writeFd, -1);
            int calls = 0;
            Item item;
            item.name = QStringLiteral("new.txt");
            item.parentId = QStringLiteral("probe");
            _backend->createItem(item, 0, fd, 0, QStringLiteral("t"), [&](const Error &error, const Item &, quint64, bool) {
                ++calls;
                QCOMPARE(error.code, ErrorCode::NotPermitted);
            });
            QCOMPARE(calls, 1);
            QVERIFY2(isClosed(fd), "createItem left the descriptor open");
        }
        {
            Pipe pipe;
            const int fd = std::exchange(pipe.writeFd, -1);
            int calls = 0;
            Item item;
            item.id = QStringLiteral("probe-hello");
            _backend->modifyItem(item, ItemVersion{}, 0, fd, 0, QStringLiteral("t"), [&](const Error &error, const Item &, quint64, bool) {
                ++calls;
                QCOMPARE(error.code, ErrorCode::NotPermitted);
            });
            QCOMPARE(calls, 1);
            QVERIFY2(isClosed(fd), "modifyItem left the descriptor open");
        }
        {
            int calls = 0;
            _backend->deleteItem(QStringLiteral("probe-hello"), ItemVersion{}, 0, [&](const Error &error) {
                ++calls;
                QCOMPARE(error.code, ErrorCode::NotPermitted);
            });
            QCOMPARE(calls, 1);
        }
        {
            int calls = 0;
            _backend->performAction(QStringLiteral("any"), {QStringLiteral("probe-hello")}, [&](const Error &error) {
                ++calls;
                QCOMPARE(error.code, ErrorCode::NotPermitted);
            });
            QCOMPARE(calls, 1);
        }
        QVERIFY(_reports.isEmpty());
    }

    void testMaterializedItemsChanged_completesOnce()
    {
        int calls = 0;
        _backend->materializedItemsChanged({QStringLiteral("probe-hello")}, true, [&] { ++calls; });
        QCOMPARE(calls, 1);
    }

    void testCancelTransfer_isHarmless()
    {
        _backend->cancelTransfer(QStringLiteral("nothing-running"));
    }
};

QTEST_GUILESS_MAIN(TestStaticBackend)
#include "teststaticbackend.moc"
