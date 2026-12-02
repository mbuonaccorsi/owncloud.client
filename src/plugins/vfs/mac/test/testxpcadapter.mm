// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

/*
 * The XPC adapter over a real, in-process NSXPCConnection: the "extension"
 * holds an anonymous NSXPCListener, the "app" dials its endpoint and exports an
 * OCFPBackendAdapter, as MacFileProviderHost does with the connection from the
 * extension's service. No NSFileProviderManager is involved.
 */

#import "OCFileProviderInterfaces.h"
#import "xpcbackendadapter_mac.h"

#import <FileProvider/FileProvider.h>

#include "backendservice.h"
#include "domaincontroller.h"
#include "fileproviderhost_loopback.h"
#include "fileproviderhost_mac.h"
#include "fptypes.h"

#include "itemstore.h"
#include "spaceservice.h"

#include "common/vfs.h"
#include "libsync/account.h"

#include <QElapsedTimer>
#include <QProcess>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QThread>
#include <QtTest>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <fcntl.h>
#include <memory>
#include <notify.h>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

using namespace OCC::FileProvider;

namespace {

const char testRootEnv[] = "OWNCLOUD_FILEPROVIDER_TEST_ROOT";
/// Set for the child process of testHostTeardownRace(): TestXpcAdapter::initMain() runs the teardown rounds instead of the tests.
const char teardownChildEnv[] = "OCFP_TEST_TEARDOWN_CHILD";
/// Set for the child process of testPostToMainThreadRacesApplicationDestruction().
const char postRaceChildEnv[] = "OCFP_TEST_POST_RACE_CHILD";

/// Records every call and whether it arrived on the main thread; replies with error/item, or holds the replies.
class FakeBackend : public BackendService
{
public:
    QStringList calls;
    bool allOnMainThread = true;
    Error error;
    Item item;
    QByteArray fetchBytes = QByteArrayLiteral("bytes written by the app");
    QByteArray receivedContents;
    bool holdReplies = false;
    QList<std::function<void()>> held;
    /// fetchContents keeps its descriptor and completion instead of writing
    bool keepFetchDescriptor = false;
    int keptDescriptor = -1;
    ItemCompletion keptCompletion;
    /// every completion is invoked twice
    bool completeTwice = false;
    /// enumerateItems answers pageItems and nextPageToken instead of the two default items
    bool customPage = false;
    QList<Item> pageItems;
    QByteArray nextPageToken;
    /// the page token of the last enumerateItems, byte for byte
    QByteArray lastPageToken;

    void hello(qint64 protocolVersion, const QString &domainIdentifier, HelloCompletion completion) override
    {
        record(QStringLiteral("hello(%1, %2)").arg(protocolVersion).arg(domainIdentifier));
        reply([=] { completion(error, true, QStringLiteral("1.2.3")); });
    }

    void itemForIdentifier(const QString &id, ItemCompletion completion) override
    {
        record(QStringLiteral("itemForIdentifier(%1)").arg(id));
        reply([=] { completion(error, item); });
    }

    void enumerateItems(const QString &containerId, const QByteArray &page, EnumerateItemsCompletion completion) override
    {
        record(QStringLiteral("enumerateItems(%1, %2)").arg(containerId, QString::fromUtf8(page)));
        lastPageToken = page;
        if (customPage) {
            reply([=] { completion(error, pageItems, nextPageToken); });
            return;
        }
        reply([=] { completion(error, {item, item}, page.isEmpty() ? QByteArrayLiteral("page2") : QByteArray()); });
    }

    void currentSyncAnchor(const QString &containerId, AnchorCompletion completion) override
    {
        record(QStringLiteral("currentSyncAnchor(%1)").arg(containerId));
        reply([=] { completion(error, QByteArrayLiteral("anchor")); });
    }

    void enumerateChanges(const QString &containerId, const QByteArray &anchor, qint64 limit, EnumerateChangesCompletion completion) override
    {
        record(QStringLiteral("enumerateChanges(%1, %2, %3)").arg(containerId, QString::fromUtf8(anchor)).arg(limit));
        reply([=] { completion(error, {item}, {QStringLiteral("gone")}, QByteArrayLiteral("anchor2"), true); });
    }

    void fetchContents(const QString &id, const QByteArray &requestedVersion, int fd, const QString &transferId, ItemCompletion completion) override
    {
        record(QStringLiteral("fetchContents(%1, %2, %3)").arg(id, QString::fromUtf8(requestedVersion), transferId));
        QVERIFY(fd >= 0);
        if (keepFetchDescriptor) {
            keptDescriptor = fd;
            keptCompletion = completion;
            return;
        }
        QCOMPARE(write(fd, fetchBytes.constData(), static_cast<size_t>(fetchBytes.size())), fetchBytes.size());
        close(fd);
        reply([=] { completion(error, item); });
    }

    void createItem(const Item &itemTemplate, quint64 fields, int fd, quint64 options, const QString &transferId, WriteCompletion completion) override
    {
        record(QStringLiteral("createItem(%1, %2, %3, %4, %5)").arg(itemTemplate.name).arg(fields).arg(fd >= 0).arg(options).arg(transferId));
        readAndClose(fd);
        reply([=] { completion(error, item, 0, true); });
    }

    void modifyItem(const Item &changed,
        const ItemVersion &baseVersion,
        quint64 changedFields,
        int fd,
        quint64 options,
        const QString &transferId,
        WriteCompletion completion) override
    {
        record(QStringLiteral("modifyItem(%1, %2, %3, %4, %5, %6, %7)")
                   .arg(changed.id, QString::fromUtf8(baseVersion.contentVersion), QString::fromUtf8(baseVersion.metadataVersion))
                   .arg(changedFields)
                   .arg(fd >= 0)
                   .arg(options)
                   .arg(transferId));
        readAndClose(fd);
        reply([=] { completion(error, item, 0, false); });
    }

    void deleteItem(const QString &id, const ItemVersion &baseVersion, quint64 options, ErrorCompletion completion) override
    {
        record(QStringLiteral("deleteItem(%1, %2, %3, %4)")
                   .arg(id, QString::fromUtf8(baseVersion.contentVersion), QString::fromUtf8(baseVersion.metadataVersion))
                   .arg(options));
        reply([=] { completion(error); });
    }

    void cancelTransfer(const QString &transferId) override { record(QStringLiteral("cancelTransfer(%1)").arg(transferId)); }

    void materializedItemsChanged(const QStringList &ids, bool isLastBatch, DoneCompletion completion) override
    {
        record(QStringLiteral("materializedItemsChanged(%1, %2)").arg(ids.join(QLatin1Char(','))).arg(isLastBatch));
        reply([=] { completion(); });
    }

    void performAction(const QString &actionId, const QStringList &itemIds, ErrorCompletion completion) override
    {
        record(QStringLiteral("performAction(%1, %2)").arg(actionId, itemIds.join(QLatin1Char(','))));
        reply([=] { completion(error); });
    }

private:
    void record(const QString &call)
    {
        calls.append(call);
        allOnMainThread = allOnMainThread && QThread::currentThread() == QCoreApplication::instance()->thread();
    }

    void reply(std::function<void()> send)
    {
        if (holdReplies) {
            held.append(std::move(send));
        } else {
            send();
            if (completeTwice) {
                send();
            }
        }
    }

    void readAndClose(int fd)
    {
        receivedContents.clear();
        if (fd < 0) {
            return;
        }
        lseek(fd, 0, SEEK_SET);
        char buffer[256];
        ssize_t n;
        while ((n = read(fd, buffer, sizeof(buffer))) > 0) {
            receivedContents.append(buffer, n);
        }
        close(fd);
    }
};

/// A started Space of the DomainController test: it answers everything but the routing questions with NotPermitted.
class StubSpaceService : public SpaceService
{
public:
    using SpaceService::SpaceService;

    void start(std::function<void(const Error &, const Item &)> completion) override { completion({}, {}); }
    void stop() override { }
    void requestScan() override { }
    void setHostState(OCC::Vfs::HostState) override { }
    QString spaceId() const override { return QStringLiteral("space-a"); }
    bool writable() const override { return false; }

    void itemForIdentifier(const QString &, ItemCompletion completion) override { completion(notPermitted(), {}); }
    void enumerateItems(const QString &, const QByteArray &, EnumerateItemsCompletion completion) override { completion(notPermitted(), {}, {}); }
    void fetchContents(const QString &, const QByteArray &, int fd, const QString &, ItemCompletion completion) override
    {
        close(fd);
        completion(notPermitted(), {});
    }
    void createItem(const Item &, quint64, int fd, quint64, const QString &, WriteCompletion completion) override
    {
        close(fd);
        completion(notPermitted(), {}, 0, false);
    }
    void modifyItem(const Item &, const ItemVersion &, quint64, int fd, quint64, const QString &, WriteCompletion completion) override
    {
        close(fd);
        completion(notPermitted(), {}, 0, false);
    }
    void deleteItem(const QString &, const ItemVersion &, quint64, ErrorCompletion completion) override { completion(notPermitted()); }
    void cancelTransfer(const QString &) override { }
    void performAction(const QString &, const QStringList &, ErrorCompletion completion) override { completion(notPermitted()); }

private:
    static Error notPermitted() { return {ErrorCode::NotPermitted, QStringLiteral("stub"), {}}; }
};

Item sampleItem()
{
    Item item;
    item.id = QStringLiteral("item-id");
    item.parentId = QStringLiteral("parent-id");
    item.name = QStringLiteral("Grüße.txt");
    item.isDir = false;
    item.size = 5'000'000'000;
    item.mtime = 1'700'000'000;
    item.contentVersion = QByteArrayLiteral("SHA1:abc");
    item.metadataVersion = QByteArrayLiteral("etag:3");
    item.caps = Capability::AllowsReading | Capability::AllowsWriting | Capability::AllowsDeleting | Capability::AllowsEvicting;
    item.shared = true;
    item.policy = ContentPolicy::EagerKeep;
    item.pinned = true;
    return item;
}

/// The number of open descriptors of this process.
int openDescriptorCount()
{
    int count = 0;
    const int limit = std::min(getdtablesize(), 1 << 16);
    for (int fd = 0; fd < limit; ++fd) {
        if (fcntl(fd, F_GETFD) != -1) {
            ++count;
        }
    }
    return count;
}

/// A flag set on an XPC queue and polled on the main thread.
using Flag = std::shared_ptr<std::atomic<bool>>;

Flag makeFlag()
{
    return std::make_shared<std::atomic<bool>>(false);
}

} // namespace

/// The extension side: accepts the app's connection and plays OCFPExtensionProtocol.
@interface TestExtension : NSObject <NSXPCListenerDelegate, OCFPExtensionProtocol>
@property (atomic, strong) NSXPCConnection *accepted;
@property (atomic) int pings;
@property (atomic) BOOL answerPings;
@property (atomic) int progressReports;
@property (atomic) int terminations;
@property (atomic, copy) NSString *terminationReason;
@end

@implementation TestExtension

- (BOOL)listener:(NSXPCListener *)listener shouldAcceptNewConnection:(NSXPCConnection *)connection
{
    Q_UNUSED(listener);
    connection.remoteObjectInterface = OCFPBackendInterface();
    connection.exportedInterface = OCFPExtensionInterface();
    connection.exportedObject = self;
    [connection resume];
    self.accepted = connection;
    return YES;
}

- (instancetype)init
{
    if ((self = [super init])) {
        _answerPings = YES;
    }
    return self;
}

- (void)transferProgressForTransferId:(NSString *)transferId completed:(int64_t)completed total:(int64_t)total
{
    Q_UNUSED(transferId);
    Q_UNUSED(completed);
    Q_UNUSED(total);
    self.progressReports = self.progressReports + 1;
}

- (void)terminateWithReason:(NSString *)reason
{
    self.terminationReason = reason;
    self.terminations = self.terminations + 1;
}

- (void)pingWithReply:(void (^)(void))reply
{
    self.pings = self.pings + 1;
    if (self.answerPings) {
        reply();
    }
}

@end

/// An "extension" behind an anonymous listener, and a MacFileProviderHost seam that dials it.
struct HostFixture
{
    TestExtension *extension = [[TestExtension alloc] init];
    NSXPCListener *listener = [NSXPCListener anonymousListener];
    std::shared_ptr<std::atomic<int>> obtains = std::make_shared<std::atomic<int>>(0);
    /// obtainConnection fails
    bool fail = false;
    /// obtainConnection waits for release()
    bool hold = false;
    /// obtainConnection never completes (drops its callback)
    bool never = false;
    MacFileProviderHostSeam::ConnectionDone held;
    const QString bellName = QStringLiteral("org.owncloud.test.fileprovider.bell.%1").arg(QCoreApplication::applicationPid());

    HostFixture()
    {
        listener.delegate = extension;
        [listener resume];
    }

    ~HostFixture()
    {
        [extension.accepted invalidate];
        [listener invalidate];
    }

    Q_DISABLE_COPY_MOVE(HostFixture)

    NSXPCConnection *newConnection() { return [[NSXPCConnection alloc] initWithListenerEndpoint:listener.endpoint]; }

    MacFileProviderHostSeam seam()
    {
        MacFileProviderHostSeam seam;
        // the peer is this test binary: a branded build's requirement (OC_FP_TEAM_ID) would refuse it
        seam.skipPeerRequirement = true;
        seam.bellName = bellName;
        seam.obtainConnection = [this](MacFileProviderHostSeam::ConnectionDone done) {
            ++*obtains;
            if (never) {
                return;
            }
            if (hold) {
                held = done;
                return;
            }
            NSXPCConnection *connection = fail ? nil : newConnection();
            NSError *error = fail ? [NSError errorWithDomain:@"test" code:1 userInfo:@{NSLocalizedDescriptionKey : @"no service"}] : nil;
            // like the system: the answer comes on another queue
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
                done(connection, error, "test listener");
            });
        };
        return seam;
    }

    void release()
    {
        NSXPCConnection *connection = newConnection();
        auto done = std::exchange(held, nullptr);
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
            done(connection, nil, "test listener");
        });
    }

    void ringBell() { notify_post(bellName.toUtf8().constData()); }
};

NSError *fileProviderError(NSInteger code, NSError *underlying = nil)
{
    return [NSError errorWithDomain:NSFileProviderErrorDomain code:code userInfo:underlying ? @{NSUnderlyingErrorKey : underlying} : @{}];
}

/** A MacFileProviderHost seam standing in for the system around the domain: the registration
 * commands are recorded (pluginkit and lsregister never run), addDomain and the userEnabled
 * readings answer from here, on another queue like the system.
 */
struct SystemFixture
{
    QTemporaryDir bundleDir;
    /// <bundleDir>/App.app, with Contents/PlugIns/FileProviderExt.appex unless withoutExtension()
    QString bundle = bundleDir.path() + QStringLiteral("/App.app");
    QString appex = bundle + QStringLiteral("/Contents/PlugIns/FileProviderExt.appex");

    /// "<program> <arguments>", in the order they ran
    QStringList commands;
    /// commands wait for finishCommands()
    bool holdCommands = false;
    int commandExitCode = 0;
    std::vector<MacFileProviderHostSeam::CommandDone> heldCommands;

    /// the errors of the next addDomain calls, in order; success when none is left
    NSMutableArray<NSError *> *addErrors = [NSMutableArray array];
    QStringList addedDomains;

    std::shared_ptr<std::atomic<bool>> userEnabled = std::make_shared<std::atomic<bool>>(true);
    std::shared_ptr<std::atomic<bool>> listed = std::make_shared<std::atomic<bool>>(true);
    std::shared_ptr<std::atomic<int>> reads = std::make_shared<std::atomic<int>>(0);
    /// readings wait for releaseReading(); each answers with the values at the time it was asked
    bool holdReads = false;
    std::vector<std::function<void()>> heldReads;
    int settingsShown = 0;

    /// the bundle is installed: bundleDir stands in for /Applications, else elsewhere does
    bool installed = true;
    QTemporaryDir elsewhere;

    SystemFixture()
    {
        QDir().mkpath(appex + QStringLiteral("/Contents"));
        setBundleId(QStringLiteral("com.example.dev"));
    }
    Q_DISABLE_COPY_MOVE(SystemFixture)

    void setBundleId(const QString &id)
    {
        const QString path = bundle + QStringLiteral("/Contents/Info.plist");
        NSURL *plist = [NSURL fileURLWithPath:path.toNSString()];
        [@{@"CFBundleIdentifier" : id.toNSString()} writeToURL:plist error:nil];
    }

    /// Answers the held reading number index (in the order they were asked).
    void releaseReading(size_t index)
    {
        auto reading = std::exchange(heldReads.at(index), nullptr);
        reading();
    }

    void withoutExtension() { QDir(bundle + QStringLiteral("/Contents/PlugIns")).removeRecursively(); }

    QString pluginkit() const { return QStringLiteral("/usr/bin/pluginkit -a ") + appex; }
    QString lsregister() const
    {
        return QStringLiteral("/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister -f -R ") + bundle;
    }

    void finishCommands()
    {
        // a finished command may start the next one
        while (!heldCommands.empty()) {
            auto done = heldCommands.front();
            heldCommands.erase(heldCommands.begin());
            done(commandExitCode, {});
        }
    }

    MacFileProviderHostSeam seam()
    {
        MacFileProviderHostSeam seam;
        seam.appBundlePath = bundle;
        seam.applicationDirs = {installed ? bundleDir.path() : elsewhere.path()};
        seam.runCommand = [this](const QString &program, const QStringList &arguments, MacFileProviderHostSeam::CommandDone done) {
            commands.append(program + QLatin1Char(' ') + arguments.join(QLatin1Char(' ')));
            if (holdCommands) {
                heldCommands.push_back(done);
            } else {
                done(commandExitCode, {});
            }
        };
        seam.addDomain = [this](NSFileProviderDomain *domain, std::function<void(NSError *)> done) {
            addedDomains.append(QString::fromNSString(domain.identifier));
            NSError *error = addErrors.firstObject;
            if (error) {
                [addErrors removeObjectAtIndex:0];
            }
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
                done(error);
            });
        };
        auto enabled = userEnabled;
        auto isListed = listed;
        auto readCount = reads;
        seam.readUserEnabled = [this, enabled, isListed, readCount](const QString &, std::function<void(NSError *, bool, bool)> done) {
            if (holdReads) {
                ++*readCount;
                const bool wasListed = isListed->load();
                const bool wasEnabled = enabled->load();
                heldReads.push_back([done, wasListed, wasEnabled] { done(nil, wasListed, wasEnabled); });
                return;
            }
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
                ++*readCount;
                done(nil, isListed->load(), enabled->load());
            });
        };
        seam.openProviderSettings = [this] { ++settingsShown; };
        return seam;
    }
};

/// Adds the domain and waits for the completion; returns its error.
QString addDomainAndWait(FileProviderHost &host, const QString &displayName)
{
    auto result = std::make_shared<std::optional<QString>>();
    host.addDomain(displayName, [result](const QString &error) {
        QVERIFY(!result->has_value());
        *result = error;
    });
    if (!QTest::qWaitFor([result] { return result->has_value(); }, 5000)) {
        return QStringLiteral("no completion");
    }
    return **result;
}

void postDomainDidChange()
{
    [[NSNotificationCenter defaultCenter] postNotificationName:NSFileProviderDomainDidChange object:nil];
}

/// A bundle with Info.plist (CFBundleIdentifier id) and, with extension, Contents/PlugIns/FileProviderExt.appex.
void makeBundle(const QString &path, const QString &id, bool extension)
{
    QDir().mkpath(path + QStringLiteral("/Contents"));
    const QString plistPath = path + QStringLiteral("/Contents/Info.plist");
    NSURL *plist = [NSURL fileURLWithPath:plistPath.toNSString()];
    [@{@"CFBundleIdentifier" : id.toNSString()} writeToURL:plist error:nil];
    if (extension) {
        QDir().mkpath(path + QStringLiteral("/Contents/PlugIns/FileProviderExt.appex/Contents"));
    }
}

/// What the child of testPostToMainThreadRacesApplicationDestruction() counts.
struct PostRaceCounts
{
    std::atomic<long> posted{0};
    std::atomic<long> delivered{0};
    std::atomic<long> dropped{0};
    /// posts made after the application's destructor returned
    std::atomic<long> late{0};
    /// late posts whose call was still alive when postToMainThread() returned
    std::atomic<long> lateKept{0};
    /// late posts that ran anyway
    std::atomic<long> lateDelivered{0};
};

PostRaceCounts &postRaceCounts()
{
    static PostRaceCounts counts;
    return counts;
}

/// A posted call's token: counts as dropped when destroyed without having run.
struct PostProbe
{
    bool ran = false;
    bool late = false;
    ~PostProbe()
    {
        if (!ran) {
            ++postRaceCounts().dropped;
        }
    }
};

class TestXpcAdapter : public QObject
{
    Q_OBJECT

    FakeBackend *_backend = nullptr;
    OCFPBackendAdapter *_adapter = nil;
    NSXPCListener *_listener = nil;
    TestExtension *_extension = nil;
    NSXPCConnection *_appConnection = nil;
    /// errors delivered to the extension's proxy error handler
    std::shared_ptr<std::atomic<int>> _proxyErrors;

    /// The extension's view of the backend.
    id<OCFPBackendProtocol> proxy()
    {
        auto errors = _proxyErrors;
        return [_extension.accepted remoteObjectProxyWithErrorHandler:^(NSError *) {
            ++*errors;
        }];
    }

public:
    /// Called by QTest's main before anything else; the child of testHostTeardownRace() runs only teardownChild().
    static void initMain()
    {
        if (qEnvironmentVariableIsSet(teardownChildEnv)) {
            std::exit(teardownChild());
        }
        if (qEnvironmentVariableIsSet(postRaceChildEnv)) {
            std::exit(postRaceChild());
        }
    }

    /// What teardownChild() holds for its post routine.
    struct TeardownState
    {
        std::function<void(NSError *, bool, bool)> heldReading;
        std::shared_ptr<int> token;
        long useCountAfterReply = -1;
    };

    static TeardownState &teardownState()
    {
        static TeardownState state;
        return state;
    }

    /// A post routine of the child: runs inside ~QCoreApplication, after the guard's.
    static void replyDuringTeardown()
    {
        auto &state = teardownState();
        auto reply = std::exchange(state.heldReading, nullptr);
        // what a system queue does when its answer arrives while the application goes
        reply(nil, true, true);
        reply = nullptr;
        // dropped: nothing but the child's own reference keeps the completion's token
        state.useCountAfterReply = state.token.use_count();
    }

    /** A system completion arriving while ~QCoreApplication runs is dropped, not posted.
     *
     * The host's reading is held and answered from a post routine registered before the
     * application exists. Post routines run last-registered first, and the guard registers
     * its own when the application is constructed, so this one runs after it, inside
     * ~QCoreApplication: the completion must then be dropped at once, leaving its captured
     * token with no other reference. Posting it (the unguarded hop) would keep a reference in
     * the posted event. One application per process: the test utilities' startup function
     * doesn't survive a second one. Prints the token's use counts.
     */
    static int teardownChild()
    {
        qAddPostRoutine(replyDuringTeardown);
        int argc = 1;
        char name[] = "teardown";
        char *argv[] = {name, nullptr};
        auto app = std::make_unique<QCoreApplication>(argc, argv);

        MacFileProviderHostSeam seam;
        seam.readUserEnabled = [](const QString &, std::function<void(NSError *, bool, bool)> done) { teardownState().heldReading = std::move(done); };
        setMacFileProviderHostSeam(seam);
        auto &state = teardownState();
        state.token = std::make_shared<int>(0);
        {
            MacFileProviderHost host(QStringLiteral("teardown-domain"), nullptr);
            host.domainUserEnabled([token = state.token](const QString &, bool) { Q_UNUSED(token); });
        }
        const long whileHeld = state.token.use_count();
        app.reset();
        std::printf("TEARDOWN held=%ld after=%ld\n", whileHeld, state.useCountAfterReply);
        std::fflush(stdout);
        return 0;
    }


    /** GCD threads post to the main thread without pause while the application is destroyed under
     * them, after the number of milliseconds in the environment variable. Nothing may crash; what is
     * posted after the destructor returned must be dropped at once (the call destroyed before
     * postToMainThread() returns, never run). Prints the counts. One application per process: the test
     * utilities' startup function doesn't survive a second one.
     */
    static int postRaceChild()
    {
        constexpr int threads = 4;
        auto &counts = postRaceCounts();
        {
            int argc = 1;
            char name[] = "postrace";
            char *argv[] = {name, nullptr};
            auto app = std::make_unique<QCoreApplication>(argc, argv);

            auto gone = std::make_shared<std::atomic<bool>>(false);
            auto stop = std::make_shared<std::atomic<bool>>(false);
            dispatch_group_t group = dispatch_group_create();
            for (int i = 0; i < threads; ++i) {
                dispatch_group_async(group, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
                    while (!stop->load()) {
                        const bool wasGone = gone->load();
                        auto probe = std::make_shared<PostProbe>();
                        probe->late = wasGone;
                        std::weak_ptr<PostProbe> watch = probe;
                        ++counts.posted;
                        postToMainThread([probe = std::move(probe)] {
                            probe->ran = true;
                            ++postRaceCounts().delivered;
                            if (probe->late) {
                                ++postRaceCounts().lateDelivered;
                            }
                        });
                        if (wasGone) {
                            ++counts.late;
                            if (!watch.expired()) {
                                ++counts.lateKept;
                            }
                        }
                    }
                });
            }
            // deliver for a while, then pull the application away
            QElapsedTimer timer;
            timer.start();
            const int busyMs = qEnvironmentVariableIntValue(postRaceChildEnv) - 1;
            while (timer.elapsed() < busyMs) {
                app->processEvents();
            }
            app.reset();
            *gone = true;
            usleep(1000);
            *stop = true;
            dispatch_group_wait(group, DISPATCH_TIME_FOREVER);
        }
        std::printf("POSTRACE posted=%ld delivered=%ld dropped=%ld late=%ld lateKept=%ld lateDelivered=%ld\n", counts.posted.load(), counts.delivered.load(),
            counts.dropped.load(), counts.late.load(), counts.lateKept.load(), counts.lateDelivered.load());
        std::fflush(stdout);
        return 0;
    }

private Q_SLOTS:
    void init()
    {
        _backend = new FakeBackend;
        _proxyErrors = std::make_shared<std::atomic<int>>(0);
        _adapter = [[OCFPBackendAdapter alloc] initWithBackend:_backend];

        _extension = [[TestExtension alloc] init];
        _listener = [NSXPCListener anonymousListener];
        _listener.delegate = _extension;
        [_listener resume];

        // the app's side, set up like MacFileProviderHost does
        _appConnection = [[NSXPCConnection alloc] initWithListenerEndpoint:_listener.endpoint];
        _appConnection.exportedInterface = OCFPBackendInterface();
        _appConnection.exportedObject = _adapter;
        _appConnection.remoteObjectInterface = OCFPExtensionInterface();
        [_appConnection resume];

        // the first message from the dialling side establishes the connection
        auto pinged = makeFlag();
        [[_appConnection remoteObjectProxy] pingWithReply:^{
            *pinged = true;
        }];
        QTRY_VERIFY(pinged->load());
        QVERIFY(_extension.accepted);
    }

    void cleanup()
    {
        [_appConnection invalidate];
        [_extension.accepted invalidate];
        [_listener invalidate];
        _appConnection = nil;
        _listener = nil;
        _extension = nil;
        [_adapter setBackend:nullptr];
        _adapter = nil;
        setMacFileProviderHostSeam({});
        // replies held by a test may still reference the backend: drop them first
        _backend->held.clear();
        _backend->keptCompletion = nullptr;
        if (_backend->keptDescriptor >= 0) {
            close(_backend->keptDescriptor);
        }
        delete _backend;
        _backend = nullptr;
    }

    void testContainerIdsMatchSdk()
    {
        QCOMPARE(rootContainerId(), QString::fromNSString(NSFileProviderRootContainerItemIdentifier));
        QCOMPARE(workingSetId(), QString::fromNSString(NSFileProviderWorkingSetContainerItemIdentifier));
        QCOMPARE(rootContainerId(), QString::fromNSString(OCFPRootContainerId));
        QCOMPARE(workingSetId(), QString::fromNSString(OCFPWorkingSetContainerId));
    }

    void testItemDictionaryRoundTrip()
    {
        const Item item = sampleItem();
        NSDictionary *dict = Xpc::toDictionary(item);
        QCOMPARE(QString::fromNSString(dict[OCFPItemFilenameKey]), item.name);
        QCOMPARE([dict[OCFPItemSizeKey] longLongValue], item.size);
        QCOMPARE([dict[OCFPItemCapabilitiesKey] unsignedIntegerValue],
            static_cast<NSUInteger>(OCFPCapabilityAllowsReading | OCFPCapabilityAllowsWriting | OCFPCapabilityAllowsDeleting | OCFPCapabilityAllowsEvicting));
        QCOMPARE([dict[OCFPItemContentPolicyKey] integerValue], static_cast<NSInteger>(OCFPContentPolicyEagerKeep));
        QVERIFY([NSPropertyListSerialization propertyList:dict isValidForFormat:NSPropertyListBinaryFormat_v1_0]);

        const auto back = Xpc::itemFromDictionary(dict);
        QVERIFY(back);
        QCOMPARE(*back, item);

        // across the connection
        _backend->item = item;
        auto done = makeFlag();
        __block NSDictionary *received = nil;
        [proxy() itemForIdentifier:@"item-id"
                             reply:^(NSDictionary *reply, NSError *) {
                                 received = reply;
                                 *done = true;
                             }];
        QTRY_VERIFY(done->load());
        QCOMPARE(*Xpc::itemFromDictionary(received), item);
    }

    void testUntrustedDictionaries()
    {
        QVERIFY(!Xpc::itemFromDictionary(@"not a dictionary"));
        QVERIFY(!Xpc::itemFromDictionary(nil));

        const auto item = Xpc::itemFromDictionary(@{
            OCFPItemIdKey : @42,
            OCFPItemFilenameKey : @"name",
            OCFPItemSizeKey : @"big",
            OCFPItemCapabilitiesKey : @0xFFFF,
            OCFPItemContentPolicyKey : @7,
            OCFPItemContentVersionKey : @"not data",
        });
        QVERIFY(item);
        QCOMPARE(item->id, QString());
        QCOMPARE(item->name, QStringLiteral("name"));
        QCOMPARE(item->size, qint64(0));
        QCOMPARE(item->caps.toInt(), 0xFFu);
        QCOMPARE(item->policy, ContentPolicy::Inherited);
        QVERIFY(item->contentVersion.isEmpty());

        QCOMPARE(Xpc::versionFromDictionary(@[]), ItemVersion{});
        QCOMPARE(Xpc::versionFromDictionary(@{OCFPBaseVersionContentVersionKey : [@"c" dataUsingEncoding:NSUTF8StringEncoding]}),
            (ItemVersion{QByteArrayLiteral("c"), {}}));
    }

    void testEveryMethodReachesBackend()
    {
        const Item item = sampleItem();
        _backend->item = item;
        id<OCFPBackendProtocol> backend = proxy();
        NSData * (^data)(const char *) = ^(const char *s) {
            return [NSData dataWithBytes:s length:strlen(s)];
        };

        {
            auto done = makeFlag();
            __block BOOL ok = NO;
            __block NSInteger protocolVersion = -1;
            __block NSString *version = nil;
            [backend helloWithProtocolVersion:OCFP_PROTOCOL_VERSION
                             domainIdentifier:@"domain"
                                        reply:^(BOOL replyOk, NSInteger appProtocolVersion, NSString *appVersion, NSError *error) {
                                            ok = replyOk && !error;
                                            protocolVersion = appProtocolVersion;
                                            version = appVersion;
                                            *done = true;
                                        }];
            QTRY_VERIFY(done->load());
            QVERIFY(ok);
            QCOMPARE(protocolVersion, static_cast<NSInteger>(OCFP_PROTOCOL_VERSION));
            QCOMPARE(QString::fromNSString(version), QStringLiteral("1.2.3"));
            QCOMPARE(_backend->calls.last(), QStringLiteral("hello(%1, domain)").arg(OCFP_PROTOCOL_VERSION));
        }
        {
            auto done = makeFlag();
            __block NSArray *items = nil;
            __block NSData *next = nil;
            [backend enumerateItemsInContainer:OCFPRootContainerId
                                          page:nil
                                         reply:^(NSArray<NSDictionary *> *replyItems, NSData *nextPage, NSError *) {
                                             items = replyItems;
                                             next = nextPage;
                                             *done = true;
                                         }];
            QTRY_VERIFY(done->load());
            QCOMPARE(_backend->calls.last(), QStringLiteral("enumerateItems(%1, )").arg(rootContainerId()));
            QCOMPARE(static_cast<int>(items.count), 2);
            QCOMPARE(*Xpc::itemFromDictionary(items[1]), item);
            QCOMPARE(QByteArray::fromNSData(next), QByteArrayLiteral("page2"));
        }
        {
            auto done = makeFlag();
            __block NSData *next = data("x");
            [backend enumerateItemsInContainer:@"dir"
                                          page:data("page2")
                                         reply:^(NSArray<NSDictionary *> *, NSData *nextPage, NSError *) {
                                             next = nextPage;
                                             *done = true;
                                         }];
            QTRY_VERIFY(done->load());
            QCOMPARE(_backend->calls.last(), QStringLiteral("enumerateItems(dir, page2)"));
            // the last page: no next page
            QVERIFY(!next);
        }
        {
            auto done = makeFlag();
            __block NSData *anchor = nil;
            [backend currentSyncAnchorForContainer:OCFPWorkingSetContainerId
                                             reply:^(NSData *replyAnchor, NSError *) {
                                                 anchor = replyAnchor;
                                                 *done = true;
                                             }];
            QTRY_VERIFY(done->load());
            QCOMPARE(_backend->calls.last(), QStringLiteral("currentSyncAnchor(%1)").arg(workingSetId()));
            QCOMPARE(QByteArray::fromNSData(anchor), QByteArrayLiteral("anchor"));
        }
        {
            auto done = makeFlag();
            __block NSArray *updated = nil;
            __block NSArray *deleted = nil;
            __block NSData *anchor = nil;
            __block BOOL more = NO;
            [backend enumerateChangesInContainer:OCFPWorkingSetContainerId
                                      fromAnchor:data("anchor")
                                           limit:50
                                           reply:^(NSArray<NSDictionary *> *replyUpdated, NSArray<NSString *> *replyDeleted, NSData *newAnchor, BOOL moreComing,
                                               NSError *) {
                                               updated = replyUpdated;
                                               deleted = replyDeleted;
                                               anchor = newAnchor;
                                               more = moreComing;
                                               *done = true;
                                           }];
            QTRY_VERIFY(done->load());
            QCOMPARE(_backend->calls.last(), QStringLiteral("enumerateChanges(%1, anchor, 50)").arg(workingSetId()));
            QCOMPARE(static_cast<int>(updated.count), 1);
            QCOMPARE(*Xpc::itemFromDictionary(updated[0]), item);
            QVERIFY([deleted isEqualToArray:@[ @"gone" ]]);
            QCOMPARE(QByteArray::fromNSData(anchor), QByteArrayLiteral("anchor2"));
            QVERIFY(more);
        }
        {
            QTemporaryDir dir;
            const QString path = dir.filePath(QStringLiteral("download"));
            QVERIFY(QFile(path).open(QIODevice::WriteOnly));
            auto done = makeFlag();
            __block NSDictionary *received = nil;
            [backend fetchContentsForIdentifier:@"item-id"
                               requestedVersion:data("v1")
                                    destination:[NSFileHandle fileHandleForWritingAtPath:path.toNSString()]
                                     transferId:@"t1"
                                          reply:^(NSDictionary *replyItem, NSError *) {
                                              received = replyItem;
                                              *done = true;
                                          }];
            QTRY_VERIFY(done->load());
            QCOMPARE(_backend->calls.last(), QStringLiteral("fetchContents(item-id, v1, t1)"));
            QCOMPARE(*Xpc::itemFromDictionary(received), item);
        }
        {
            auto done = makeFlag();
            __block NSUInteger remaining = 99;
            __block BOOL fetch = NO;
            __block NSDictionary *received = nil;
            [backend createItemFromTemplate:Xpc::toDictionary(item)
                                     fields:ItemField::Filename | ItemField::ParentItemIdentifier
                                   contents:nil
                                    options:CreateOption::MayAlreadyExist
                                 transferId:@"t2"
                                      reply:^(NSDictionary *replyItem, NSUInteger remainingFields, BOOL shouldFetchContent, NSError *) {
                                          received = replyItem;
                                          remaining = remainingFields;
                                          fetch = shouldFetchContent;
                                          *done = true;
                                      }];
            QTRY_VERIFY(done->load());
            QCOMPARE(_backend->calls.last(),
                QStringLiteral("createItem(%1, %2, 0, %3, t2)").arg(item.name).arg(ItemField::Filename | ItemField::ParentItemIdentifier).arg(CreateOption::MayAlreadyExist));
            QCOMPARE(*Xpc::itemFromDictionary(received), item);
            QCOMPARE(static_cast<int>(remaining), 0);
            QVERIFY(fetch);
        }
        {
            auto done = makeFlag();
            __block NSDictionary *received = nil;
            [backend modifyItem:Xpc::toDictionary(item)
                    baseVersion:@{OCFPBaseVersionContentVersionKey : data("c1"), OCFPBaseVersionMetadataVersionKey : data("m1")}
                  changedFields:ItemField::Filename
                       contents:nil
                        options:ModifyOption::MayAlreadyExist
                     transferId:@"t3"
                          reply:^(NSDictionary *replyItem, NSUInteger, BOOL, NSError *) {
                              received = replyItem;
                              *done = true;
                          }];
            QTRY_VERIFY(done->load());
            QCOMPARE(_backend->calls.last(),
                QStringLiteral("modifyItem(item-id, c1, m1, %1, 0, %2, t3)").arg(ItemField::Filename).arg(ModifyOption::MayAlreadyExist));
            QCOMPARE(*Xpc::itemFromDictionary(received), item);
        }
        {
            auto done = makeFlag();
            __block NSError *received = [NSError errorWithDomain:@"unset" code:0 userInfo:nil];
            [backend deleteItemWithIdentifier:@"item-id"
                                  baseVersion:@{OCFPBaseVersionContentVersionKey : data("c1"), OCFPBaseVersionMetadataVersionKey : data("m1")}
                                      options:DeleteOption::Recursive
                                        reply:^(NSError *error) {
                                            received = error;
                                            *done = true;
                                        }];
            QTRY_VERIFY(done->load());
            QCOMPARE(_backend->calls.last(), QStringLiteral("deleteItem(item-id, c1, m1, %1)").arg(DeleteOption::Recursive));
            QVERIFY(!received);
        }
        {
            [backend cancelTransfer:@"t1"];
            QTRY_COMPARE(_backend->calls.last(), QStringLiteral("cancelTransfer(t1)"));
        }
        {
            auto done = makeFlag();
            [backend materializedItemsChanged:@[ @"a", @"b" ]
                                  isLastBatch:YES
                                        reply:^{
                                            *done = true;
                                        }];
            QTRY_VERIFY(done->load());
            QCOMPARE(_backend->calls.last(), QStringLiteral("materializedItemsChanged(a,b, 1)"));
        }
        {
            auto done = makeFlag();
            __block NSError *received = [NSError errorWithDomain:@"unset" code:0 userInfo:nil];
            [backend performActionWithIdentifier:@"pin"
                          onItemsWithIdentifiers:@[ @"a" ]
                                           reply:^(NSError *error) {
                                               received = error;
                                               *done = true;
                                           }];
            QTRY_VERIFY(done->load());
            QCOMPARE(_backend->calls.last(), QStringLiteral("performAction(pin, a)"));
            QVERIFY(!received);
        }

        QCOMPARE(_backend->calls.size(), 12);
        QVERIFY(_backend->allOnMainThread);
        QCOMPARE(_proxyErrors->load(), 0);
    }

    void testErrorCodes_data()
    {
        QTest::addColumn<ErrorCode>("code");
        for (int code = static_cast<int>(ErrorCode::NoSuchItem); code <= static_cast<int>(ErrorCode::DirectoryNotEmpty); ++code) {
            QTest::addRow("%d", code) << static_cast<ErrorCode>(code);
        }
    }

    void testErrorCodes()
    {
        QFETCH(ErrorCode, code);
        const Item item = sampleItem();
        _backend->error = {code, QStringLiteral("Something failed"), item};

        NSError *direct = Xpc::toNSError(_backend->error);
        QCOMPARE(QString::fromNSString(direct.domain), QString::fromNSString(OCFPErrorDomain));
        QCOMPARE(direct.code, static_cast<NSInteger>(code));

        // across the connection, in two different reply shapes
        auto done = makeFlag();
        __block NSError *itemError = nil;
        __block NSDictionary *itemReply = @{};
        [proxy() itemForIdentifier:@"item-id"
                             reply:^(NSDictionary *replyItem, NSError *error) {
                                 itemReply = replyItem;
                                 itemError = error;
                                 *done = true;
                             }];
        QTRY_VERIFY(done->load());
        QVERIFY(!itemReply);

        auto deleted = makeFlag();
        __block NSError *deleteError = nil;
        [proxy() deleteItemWithIdentifier:@"item-id"
                              baseVersion:@{}
                                  options:0
                                    reply:^(NSError *error) {
                                        deleteError = error;
                                        *deleted = true;
                                    }];
        QTRY_VERIFY(deleted->load());

        QVERIFY(itemError);
        QVERIFY(deleteError);
        for (NSError *error in @[ itemError, deleteError ]) {
            QCOMPARE(QString::fromNSString(error.domain), QString::fromNSString(OCFPErrorDomain));
            QCOMPARE(error.code, static_cast<NSInteger>(code));
            QCOMPARE(QString::fromNSString(error.localizedDescription), QStringLiteral("Something failed"));
            const auto errorItem = Xpc::itemFromDictionary(error.userInfo[OCFPErrorItemKey]);
            QVERIFY(errorItem);
            QCOMPARE(*errorItem, item);
        }
    }

    void testErrorWithoutItem()
    {
        QVERIFY(!Xpc::toNSError({}));
        NSError *error = Xpc::toNSError({ErrorCode::NoSuchItem, {}, {}});
        QVERIFY(!error.userInfo[OCFPErrorItemKey]);
        QVERIFY(!error.userInfo[OCFPErrorMissingIdentifierKey]);
        // never an empty description
        QVERIFY(error.localizedDescription.length > 0);
    }

    void testMissingIdentifierCrossesTheWire()
    {
        _backend->error = {ErrorCode::NoSuchItem, QStringLiteral("No such item"), {}, QStringLiteral("the-new-parent")};

        auto created = makeFlag();
        __block NSError *createError = nil;
        [proxy() createItemFromTemplate:Xpc::toDictionary(sampleItem())
                                 fields:ItemField::Filename
                               contents:nil
                                options:0
                             transferId:@"t1"
                                  reply:^(NSDictionary *, NSUInteger, BOOL, NSError *error) {
                                      createError = error;
                                      *created = true;
                                  }];
        QTRY_VERIFY(created->load());
        auto modified = makeFlag();
        __block NSError *modifyError = nil;
        [proxy() modifyItem:Xpc::toDictionary(sampleItem())
                baseVersion:@{}
              changedFields:ItemField::ParentItemIdentifier
                   contents:nil
                    options:0
                 transferId:@"t2"
                      reply:^(NSDictionary *, NSUInteger, BOOL, NSError *error) {
                          modifyError = error;
                          *modified = true;
                      }];
        QTRY_VERIFY(modified->load());
        QVERIFY(createError);
        QVERIFY(modifyError);

        for (NSError *error in @[ createError, modifyError ]) {
            QCOMPARE(QString::fromNSString(error.domain), QString::fromNSString(OCFPErrorDomain));
            QCOMPARE(error.code, static_cast<NSInteger>(ErrorCode::NoSuchItem));
            NSString *missing = error.userInfo[OCFPErrorMissingIdentifierKey];
            QVERIFY([missing isKindOfClass:[NSString class]]);
            QCOMPARE(QString::fromNSString(missing), QStringLiteral("the-new-parent"));
        }

        // without a missing id the key is absent: the extension picks the item
        _backend->error = {ErrorCode::NoSuchItem, QStringLiteral("No such item"), {}};
        auto fetched = makeFlag();
        __block NSError *itemError = nil;
        [proxy() itemForIdentifier:@"item-id"
                             reply:^(NSDictionary *, NSError *error) {
                                 itemError = error;
                                 *fetched = true;
                             }];
        QTRY_VERIFY(fetched->load());
        QCOMPARE(itemError.code, static_cast<NSInteger>(ErrorCode::NoSuchItem));
        QVERIFY(!itemError.userInfo[OCFPErrorMissingIdentifierKey]);
    }

    /** A real DomainController behind the adapter: every request that fails with NoSuchItem names the item
     * the system should drop, as OCFPErrorMissingIdentifierKey. The id of the request, but the new parent of a create or a move.
     */
    void testMissingIdentifierOfEveryNoSuchItemPath()
    {
        QTemporaryDir domainRoot;
        QVERIFY(domainRoot.isValid());
        const QString rootDir = domainRoot.path();
        DomainController::setHostFactory([rootDir](const QString &domainId, QObject *parent) -> FileProviderHost * {
            return new LoopbackFileProviderHost(domainId, rootDir, parent);
        });
        DomainController::setSpaceServiceFactory([](OCC::Account *, const SpaceRow &, ItemStore *, FileProviderHost *, QObject *parent) -> SpaceService * {
            return new StubSpaceService(parent);
        });
        auto resetFactories = qScopeGuard([] {
            DomainController::setHostFactory({});
            DomainController::setSpaceServiceFactory({});
        });

        // (the account is leaked, like the test helpers' accounts: the controller outlives the test body)
        auto *account = new OCC::Account(QUuid::createUuid(), QStringLiteral("admin"), QUrl(QStringLiteral("http://localhost/owncloud")));
        QPointer<DomainController> controller = DomainController::forAccount(account);
        OCC::VfsSetupParams params(account, QUrl(QStringLiteral("http://localhost/dav/spaces/space-a")), nullptr);
        params.spaceId = QStringLiteral("space-a");
        params.folderDisplayName = QStringLiteral("Personal");
        QString attachError = QStringLiteral("not attached");
        controller->attachSpace(params, [&](const QString &error, const QString &) { attachError = error; });
        QVERIFY2(attachError.isEmpty(), qPrintable(attachError));
        auto removeAtEnd = qScopeGuard([&] {
            [_adapter setBackend:nullptr];
            if (controller) {
                controller->removeSpace(QStringLiteral("space-a"), {});
            }
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        });
        // the Space's items, as the extension knows them
        StoredItem dir;
        dir.id = QStringLiteral("a-dir");
        dir.spaceId = QStringLiteral("space-a");
        dir.parentId = rootContainerId();
        dir.name = QStringLiteral("dir");
        dir.isDir = true;
        QVERIFY(controller->store()->upsert(dir) > 0);
        StoredItem file = dir;
        file.id = QStringLiteral("a-file");
        file.parentId = QStringLiteral("a-dir");
        file.name = QStringLiteral("file");
        file.isDir = false;
        QVERIFY(controller->store()->upsert(file) > 0);

        [_adapter setBackend:controller.data()];
        id<OCFPBackendProtocol> backend = proxy();

        // the error of each kind of call
        const auto expectMissing = [&](const char *what, NSError *failure, const QString &expected) {
            QVERIFY2(failure, what);
            QVERIFY2(QString::fromNSString(failure.domain) == QString::fromNSString(OCFPErrorDomain), what);
            QVERIFY2(failure.code == static_cast<NSInteger>(OCFPErrorCodeNoSuchItem), what);
            NSString *missing = failure.userInfo[OCFPErrorMissingIdentifierKey];
            QVERIFY2([missing isKindOfClass:[NSString class]], what);
            QVERIFY2(QString::fromNSString(missing) == expected, what);
        };
        const auto item = [&](const QString &id) {
            auto done = makeFlag();
            __block NSError *failure = nil;
            [backend itemForIdentifier:id.toNSString()
                                 reply:^(NSDictionary *, NSError *replyError) {
                                     failure = replyError;
                                     *done = true;
                                 }];
            static_cast<void>(QTest::qWaitFor([&] { return done->load(); }, 5000));
            return failure;
        };
        const auto list = [&](const QString &container) {
            auto done = makeFlag();
            __block NSError *failure = nil;
            [backend enumerateItemsInContainer:container.toNSString()
                                          page:nil
                                         reply:^(NSArray<NSDictionary *> *, NSData *, NSError *replyError) {
                                             failure = replyError;
                                             *done = true;
                                         }];
            static_cast<void>(QTest::qWaitFor([&] { return done->load(); }, 5000));
            return failure;
        };
        const auto fetch = [&](const QString &id) {
            QTemporaryDir dir;
            const QString path = dir.filePath(QStringLiteral("download"));
            static_cast<void>(QFile(path).open(QIODevice::WriteOnly));
            auto done = makeFlag();
            __block NSError *failure = nil;
            [backend fetchContentsForIdentifier:id.toNSString()
                               requestedVersion:nil
                                    destination:[NSFileHandle fileHandleForWritingAtPath:path.toNSString()]
                                     transferId:@"t"
                                          reply:^(NSDictionary *, NSError *replyError) {
                                              failure = replyError;
                                              *done = true;
                                          }];
            static_cast<void>(QTest::qWaitFor([&] { return done->load(); }, 5000));
            return failure;
        };
        const auto create = [&](const QString &parentId) {
            Item itemTemplate;
            itemTemplate.id = QStringLiteral("new-id");
            itemTemplate.parentId = parentId;
            itemTemplate.name = QStringLiteral("new.txt");
            auto done = makeFlag();
            __block NSError *failure = nil;
            [backend createItemFromTemplate:Xpc::toDictionary(itemTemplate)
                                     fields:ItemField::Filename | ItemField::ParentItemIdentifier
                                   contents:nil
                                    options:0
                                 transferId:@"t"
                                      reply:^(NSDictionary *, NSUInteger, BOOL, NSError *replyError) {
                                          failure = replyError;
                                          *done = true;
                                      }];
            static_cast<void>(QTest::qWaitFor([&] { return done->load(); }, 5000));
            return failure;
        };
        const auto modify = [&](const QString &id, const QString &parentId, quint64 fields) {
            Item changed;
            changed.id = id;
            changed.parentId = parentId;
            changed.name = QStringLiteral("renamed.txt");
            auto done = makeFlag();
            __block NSError *failure = nil;
            [backend modifyItem:Xpc::toDictionary(changed)
                    baseVersion:@{}
                  changedFields:fields
                       contents:nil
                        options:0
                     transferId:@"t"
                          reply:^(NSDictionary *, NSUInteger, BOOL, NSError *replyError) {
                              failure = replyError;
                              *done = true;
                          }];
            static_cast<void>(QTest::qWaitFor([&] { return done->load(); }, 5000));
            return failure;
        };
        const auto remove = [&](const QString &id) {
            auto done = makeFlag();
            __block NSError *failure = nil;
            [backend deleteItemWithIdentifier:id.toNSString()
                                  baseVersion:@{}
                                      options:0
                                        reply:^(NSError *replyError) {
                                            failure = replyError;
                                            *done = true;
                                        }];
            static_cast<void>(QTest::qWaitFor([&] { return done->load(); }, 5000));
            return failure;
        };
        const auto action = [&](const QStringList &ids) {
            NSMutableArray *identifiers = [NSMutableArray array];
            for (const auto &id : ids) {
                [identifiers addObject:id.toNSString()];
            }
            auto done = makeFlag();
            __block NSError *failure = nil;
            [backend performActionWithIdentifier:@"action"
                          onItemsWithIdentifiers:identifiers
                                           reply:^(NSError *replyError) {
                                               failure = replyError;
                                               *done = true;
                                           }];
            static_cast<void>(QTest::qWaitFor([&] { return done->load(); }, 5000));
            return failure;
        };

        // unknown to the store
        const QString unknown = QStringLiteral("no-such-id");
        expectMissing("item", item(unknown), unknown);
        expectMissing("enumerate", list(unknown), unknown);
        expectMissing("fetch", fetch(unknown), unknown);
        expectMissing("create", create(unknown), unknown);
        expectMissing("modify", modify(unknown, QStringLiteral("a-dir"), ItemField::Filename), unknown);
        // a move to an unknown parent names the parent: the item is there
        expectMissing("modify, new parent", modify(QStringLiteral("a-file"), unknown, ItemField::ParentItemIdentifier), unknown);
        expectMissing("delete", remove(unknown), unknown);
        expectMissing("action", action({QStringLiteral("a-file"), unknown}), unknown);

        // a known item of the Space is the Space's to answer (the stub's)
        QCOMPARE(item(QStringLiteral("a-file")).code, static_cast<NSInteger>(OCFPErrorCodeNotPermitted));
        // a deleted item is as unknown
        QVERIFY(controller->store()->tombstone(QStringLiteral("a-file")) > 0);
        expectMissing("item, deleted", item(QStringLiteral("a-file")), QStringLiteral("a-file"));
        expectMissing("create, deleted parent", create(QStringLiteral("a-file")), QStringLiteral("a-file"));

        // an error that is not NoSuchItem carries no missing item
        NSError *notPermitted = create(QString::fromNSString(OCFPRootContainerId));
        QVERIFY(notPermitted);
        QCOMPARE(notPermitted.code, static_cast<NSInteger>(OCFPErrorCodeNotPermitted));
        QVERIFY(!notPermitted.userInfo[OCFPErrorMissingIdentifierKey]);
    }

    void testCreateItemNotMatched()
    {
        // the backend's "not matched": an item without an id, no error
        _backend->item = Item();
        auto done = makeFlag();
        __block NSDictionary *received = @{};
        __block NSError *receivedError = [NSError errorWithDomain:@"unset" code:1 userInfo:nil];
        __block NSUInteger remaining = 99;
        __block BOOL fetch = YES;
        [proxy() createItemFromTemplate:Xpc::toDictionary(sampleItem())
                                 fields:ItemField::Filename | ItemField::ParentItemIdentifier
                               contents:nil
                                options:CreateOption::MayAlreadyExist
                             transferId:@"t1"
                                  reply:^(NSDictionary *replyItem, NSUInteger remainingFields, BOOL shouldFetchContent, NSError *error) {
                                      received = replyItem;
                                      receivedError = error;
                                      remaining = remainingFields;
                                      fetch = shouldFetchContent;
                                      *done = true;
                                  }];
        QTRY_VERIFY(done->load());
        QVERIFY(!received);
        QVERIFY(!receivedError);
        QCOMPARE(static_cast<int>(remaining), 0);
        QVERIFY(!fetch);

        // a modify always answers its item
        auto modified = makeFlag();
        __block NSDictionary *modifiedItem = nil;
        [proxy() modifyItem:Xpc::toDictionary(sampleItem())
                baseVersion:@{}
              changedFields:ItemField::Filename
                   contents:nil
                    options:0
                 transferId:@"t2"
                      reply:^(NSDictionary *replyItem, NSUInteger, BOOL, NSError *) {
                          modifiedItem = replyItem;
                          *modified = true;
                      }];
        QTRY_VERIFY(modified->load());
        QVERIFY(modifiedItem);
    }

    void testFileDescriptors()
    {
        QTemporaryDir dir;
        id<OCFPBackendProtocol> backend = proxy();

        // fetchContents: the app writes, the extension reads
        const QString downloadPath = dir.filePath(QStringLiteral("download"));
        QVERIFY(QFile(downloadPath).open(QIODevice::WriteOnly));
        NSFileHandle *destination = [NSFileHandle fileHandleForWritingAtPath:downloadPath.toNSString()];
        QVERIFY(destination);
        auto fetched = makeFlag();
        __block NSError *fetchError = nil;
        [backend fetchContentsForIdentifier:@"item-id"
                           requestedVersion:nil
                                destination:destination
                                 transferId:@"t"
                                      reply:^(NSDictionary *, NSError *error) {
                                          fetchError = error;
                                          *fetched = true;
                                      }];
        QTRY_VERIFY(fetched->load());
        QVERIFY(!fetchError);
        [destination closeFile];
        QFile download(downloadPath);
        QVERIFY(download.open(QIODevice::ReadOnly));
        QCOMPARE(download.readAll(), _backend->fetchBytes);

        // createItem: the extension writes, the app reads
        const QString uploadPath = dir.filePath(QStringLiteral("upload"));
        {
            QFile upload(uploadPath);
            QVERIFY(upload.open(QIODevice::WriteOnly));
            upload.write("bytes written by the extension");
        }
        auto created = makeFlag();
        [backend createItemFromTemplate:Xpc::toDictionary(sampleItem())
                                 fields:ItemField::Contents
                               contents:[NSFileHandle fileHandleForReadingAtPath:uploadPath.toNSString()]
                                options:0
                             transferId:@"t"
                                  reply:^(NSDictionary *, NSUInteger, BOOL, NSError *) {
                                      *created = true;
                                  }];
        QTRY_VERIFY(created->load());
        QVERIFY(_backend->calls.last().startsWith(QStringLiteral("createItem(")));
        QCOMPARE(_backend->receivedContents, QByteArrayLiteral("bytes written by the extension"));

        // a destination the app can't write to is refused before it reaches the backend
        const int callsBefore = _backend->calls.size();
        auto refused = makeFlag();
        __block NSError *refusedError = nil;
        [backend fetchContentsForIdentifier:@"item-id"
                           requestedVersion:nil
                                destination:[NSFileHandle fileHandleForReadingAtPath:uploadPath.toNSString()]
                                 transferId:@"t"
                                      reply:^(NSDictionary *, NSError *error) {
                                          refusedError = error;
                                          *refused = true;
                                      }];
        QTRY_VERIFY(refused->load());
        QCOMPARE(refusedError.code, static_cast<NSInteger>(OCFPErrorCodeNotPermitted));
        QCOMPARE(_backend->calls.size(), callsBefore);
    }

    void testDescriptorIsDuplicated()
    {
        // The backend uses its descriptor long after the XPC call returned and the
        // received NSFileHandle (and its descriptor) went away: it must be a dup().
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("download"));
        QVERIFY(QFile(path).open(QIODevice::WriteOnly));
        _backend->keepFetchDescriptor = true;

        auto done = makeFlag();
        __block NSError *received = [NSError errorWithDomain:@"unset" code:0 userInfo:nil];
        @autoreleasepool {
            NSFileHandle *destination = [NSFileHandle fileHandleForWritingAtPath:path.toNSString()];
            [proxy() fetchContentsForIdentifier:@"item-id"
                               requestedVersion:nil
                                    destination:destination
                                     transferId:@"t"
                                          reply:^(NSDictionary *, NSError *error) {
                                              received = error;
                                              *done = true;
                                          }];
            QTRY_VERIFY(_backend->keptDescriptor >= 0);
            [destination closeFile];
        }
        QTest::qWait(300);

        struct stat kept;
        struct stat file;
        QCOMPARE(fstat(_backend->keptDescriptor, &kept), 0);
        QCOMPARE(stat(QFile::encodeName(path).constData(), &file), 0);
        QCOMPARE(kept.st_dev, file.st_dev);
        QCOMPARE(kept.st_ino, file.st_ino);

        const QByteArray bytes = QByteArrayLiteral("written late");
        QCOMPARE(write(_backend->keptDescriptor, bytes.constData(), static_cast<size_t>(bytes.size())), bytes.size());
        QCOMPARE(close(std::exchange(_backend->keptDescriptor, -1)), 0);
        std::exchange(_backend->keptCompletion, nullptr)({}, sampleItem());
        QTRY_VERIFY(done->load());
        QVERIFY(!received);

        QFile download(path);
        QVERIFY(download.open(QIODevice::ReadOnly));
        QCOMPARE(download.readAll(), bytes);
    }

    void testNoDescriptorLeaks()
    {
        QTemporaryDir dir;
        const QString downloadPath = dir.filePath(QStringLiteral("download"));
        const QString uploadPath = dir.filePath(QStringLiteral("upload"));
        {
            QFile upload(uploadPath);
            QVERIFY(upload.open(QIODevice::WriteOnly));
            upload.write("contents");
        }
        QVERIFY(QFile(downloadPath).open(QIODevice::WriteOnly));

        // one round of every path that receives a descriptor; true when all replies arrived
        auto round = [&]() -> bool {
            auto replies = std::make_shared<std::atomic<int>>(0);
            @autoreleasepool {
                id<OCFPBackendProtocol> backend = proxy();
                NSFileHandle *destination = [NSFileHandle fileHandleForWritingAtPath:downloadPath.toNSString()];
                NSFileHandle *readOnly = [NSFileHandle fileHandleForReadingAtPath:uploadPath.toNSString()];
                NSFileHandle *contents = [NSFileHandle fileHandleForReadingAtPath:uploadPath.toNSString()];

                // backend writes and closes
                [backend fetchContentsForIdentifier:@"item-id"
                                   requestedVersion:nil
                                        destination:destination
                                         transferId:@"t"
                                              reply:^(NSDictionary *, NSError *) {
                                                  ++*replies;
                                              }];
                // backend reads and closes
                [backend createItemFromTemplate:Xpc::toDictionary(sampleItem())
                                         fields:ItemField::Contents
                                       contents:contents
                                        options:0
                                     transferId:@"t"
                                          reply:^(NSDictionary *, NSUInteger, BOOL, NSError *) {
                                              ++*replies;
                                          }];
                // rejected before the backend: a destination not open for writing
                [backend fetchContentsForIdentifier:@"item-id"
                                   requestedVersion:nil
                                        destination:readOnly
                                         transferId:@"t"
                                              reply:^(NSDictionary *, NSError *) {
                                                  ++*replies;
                                              }];
                if (!QTest::qWaitFor([&] { return replies->load() == 3; }, 5000)) {
                    return false;
                }

                // dropped: no backend
                [_adapter setBackend:nullptr];
                [backend fetchContentsForIdentifier:@"item-id"
                                   requestedVersion:nil
                                        destination:destination
                                         transferId:@"t"
                                              reply:^(NSDictionary *, NSError *) {
                                                  ++*replies;
                                              }];
                [backend modifyItem:Xpc::toDictionary(sampleItem())
                        baseVersion:@{}
                      changedFields:ItemField::Contents
                           contents:contents
                            options:0
                         transferId:@"t"
                              reply:^(NSDictionary *, NSUInteger, BOOL, NSError *) {
                                  ++*replies;
                              }];
                const bool answered = QTest::qWaitFor([&] { return replies->load() == 5; }, 5000);
                [_adapter setBackend:_backend];

                [destination closeFile];
                [readOnly closeFile];
                [contents closeFile];
                return answered;
            }
        };

        QVERIFY(round()); // warm up the connection
        const int before = openDescriptorCount();
        for (int i = 0; i < 20; ++i) {
            QVERIFY(round());
        }
        QTRY_COMPARE(openDescriptorCount(), before);
    }

    void testCompletingTwiceRepliesOnce()
    {
        _backend->completeTwice = true;
        auto replies = std::make_shared<std::atomic<int>>(0);
        [proxy() itemForIdentifier:@"item-id"
                             reply:^(NSDictionary *, NSError *) {
                                 ++*replies;
                             }];
        QTRY_COMPARE(replies->load(), 1);
        QTest::qWait(200);
        QCOMPARE(replies->load(), 1);
        QCOMPARE(_proxyErrors->load(), 0);
    }

    void testNoBackendRepliesServerUnreachable()
    {
        [_adapter setBackend:nullptr];
        auto done = makeFlag();
        __block NSError *received = nil;
        [proxy() itemForIdentifier:@"item-id"
                             reply:^(NSDictionary *, NSError *error) {
                                 received = error;
                                 *done = true;
                             }];
        QTRY_VERIFY(done->load());
        QCOMPARE(received.code, static_cast<NSInteger>(OCFPErrorCodeServerUnreachable));
        QVERIFY(_backend->calls.isEmpty());

        // void replies are answered too
        auto materialized = makeFlag();
        [proxy() materializedItemsChanged:@[]
                              isLastBatch:YES
                                    reply:^{
                                        *materialized = true;
                                    }];
        QTRY_VERIFY(materialized->load());
    }

    void testHelloWithoutBackendStillNamesTheAppProtocolVersion()
    {
        [_adapter setBackend:nullptr];
        auto done = makeFlag();
        __block BOOL ok = YES;
        __block NSInteger protocolVersion = -1;
        __block NSError *received = nil;
        [proxy() helloWithProtocolVersion:OCFP_PROTOCOL_VERSION + 1
                         domainIdentifier:@"domain"
                                    reply:^(BOOL replyOk, NSInteger appProtocolVersion, NSString *, NSError *error) {
                                        ok = replyOk;
                                        protocolVersion = appProtocolVersion;
                                        received = error;
                                        *done = true;
                                    }];
        QTRY_VERIFY(done->load());
        QVERIFY(!ok);
        QCOMPARE(protocolVersion, static_cast<NSInteger>(OCFP_PROTOCOL_VERSION));
        QCOMPARE(received.code, static_cast<NSInteger>(OCFPErrorCodeServerUnreachable));
    }

    void testDroppedCompletionRepliesServerUnreachable()
    {
        _backend->holdReplies = true;
        auto done = makeFlag();
        __block NSError *received = nil;
        [proxy() currentSyncAnchorForContainer:OCFPWorkingSetContainerId
                                         reply:^(NSData *, NSError *error) {
                                             received = error;
                                             *done = true;
                                         }];
        QTRY_COMPARE(_backend->held.size(), 1);
        QVERIFY(!done->load());
        // the backend loses its completion without calling it
        _backend->held.clear();
        QTRY_VERIFY(done->load());
        QCOMPARE(received.code, static_cast<NSInteger>(OCFPErrorCodeServerUnreachable));
    }

    void testReplyAfterInvalidation()
    {
        _backend->holdReplies = true;
        _backend->item = sampleItem();
        auto replied = makeFlag();
        [proxy() itemForIdentifier:@"item-id"
                             reply:^(NSDictionary *, NSError *) {
                                 *replied = true;
                             }];
        QTRY_COMPARE(_backend->held.size(), 1);

        [_extension.accepted invalidate];
        [_appConnection invalidate];
        // the extension's pending call fails through its proxy's error handler
        QTRY_COMPARE(_proxyErrors->load(), 1);

        // the backend answers late: must not crash, and the reply goes nowhere
        _backend->held.takeFirst()();
        QTest::qWait(100);
        QVERIFY(!replied->load());
    }

    void testLoopbackHost()
    {
        QTemporaryDir root;
        qputenv(testRootEnv, root.path().toUtf8());
        auto cleanupEnv = qScopeGuard([] { qunsetenv(testRootEnv); });

        std::unique_ptr<FileProviderHost> created(createFileProviderHost(QStringLiteral("domain-uuid"), nullptr));
        auto *host = qobject_cast<LoopbackFileProviderHost *>(created.get());
        QVERIFY(host);
        QCOMPARE(host->rootPath(), root.path() + QStringLiteral("/domain-uuid/"));

        QString rootError;
        host->domainRootPath([&](const QString &error, const QString &) { rootError = error; });
        QVERIFY(!rootError.isEmpty());

        QString addError = QStringLiteral("unset");
        host->addDomain(QStringLiteral("Alice – cloud.example.com"), [&](const QString &error) { addError = error; });
        QVERIFY(addError.isEmpty());
        QVERIFY(QFileInfo(host->rootPath()).isDir());
        QVERIFY(host->isDomainAdded());

        QString path;
        host->domainRootPath([&](const QString &error, const QString &rootPath) {
            QVERIFY(error.isEmpty());
            path = rootPath;
        });
        QCOMPARE(path, host->rootPath());

        QSignalSpy connected(host, &FileProviderHost::backendConnected);
        QSignalSpy disconnected(host, &FileProviderHost::backendDisconnected);
        FakeBackend backend;
        host->connectBackend(&backend);
        QCOMPARE(host->backend(), &backend);
        QCOMPARE(connected.count(), 1);

        host->signalEnumerator(workingSetId());
        bool evicted = false;
        host->evictItem(QStringLiteral("item-id"), [&](const Error &error) { evicted = !error; });
        QVERIFY(evicted);
        host->requestDownload(QStringLiteral("item-id"));
        host->disconnectDomain(QStringLiteral("ownCloud is not running"), true);
        host->reconnectDomain();
        host->signalErrorResolved(ErrorCode::NotAuthenticated);
        host->reportTransferProgress(QStringLiteral("t1"), 5, 10);
        host->requestExtensionTermination(QStringLiteral("version mismatch"));
        host->connectBackend(nullptr);
        QCOMPARE(disconnected.count(), 1);

        bool removed = false;
        host->removeDomain(FileProviderHost::RemovalMode::PreserveDirtyUserData, [&](const QString &error, const QString &preserved) {
            removed = error.isEmpty() && preserved.isEmpty();
        });
        QVERIFY(removed);
        QVERIFY(!QFileInfo::exists(host->rootPath()));

        const QStringList expected = {
            QStringLiteral("domainRootPath()"),
            QStringLiteral("addDomain(Alice – cloud.example.com)"),
            QStringLiteral("domainRootPath()"),
            QStringLiteral("connectBackend()"),
            QStringLiteral("signalEnumerator(NSFileProviderWorkingSetContainerItemIdentifier)"),
            QStringLiteral("evictItem(item-id)"),
            QStringLiteral("requestDownload(item-id)"),
            QStringLiteral("disconnectDomain(ownCloud is not running, temporary)"),
            QStringLiteral("reconnectDomain()"),
            QStringLiteral("signalErrorResolved(NotAuthenticated)"),
            QStringLiteral("reportTransferProgress(t1, 5, 10)"),
            QStringLiteral("requestExtensionTermination(version mismatch)"),
            QStringLiteral("connectBackend(nullptr)"),
            QStringLiteral("removeDomain(PreserveDirtyUserData)"),
        };
        QCOMPARE(host->calls(), expected);
        host->clearCalls();
        QVERIFY(host->calls().isEmpty());
    }

    void testLoopbackDomainRoot()
    {
        QTemporaryDir root;
        // a trailing slash on the test root must not double up
        LoopbackFileProviderHost host(QStringLiteral("dom-1"), root.path() + QLatin1Char('/'), nullptr);
        QCOMPARE(host.rootPath(), root.path() + QStringLiteral("/dom-1/"));
        QVERIFY(!host.isDomainAdded());
        QVERIFY(!QFileInfo::exists(host.rootPath()));

        // before addDomain: an error, no path, and nothing is created
        int calls = 0;
        QString error;
        QString path = QStringLiteral("unset");
        host.domainRootPath([&](const QString &e, const QString &p) {
            ++calls;
            error = e;
            path = p;
        });
        QCOMPARE(calls, 1);
        QVERIFY(!error.isEmpty());
        QVERIFY(path.isEmpty());
        QVERIFY(!QFileInfo::exists(host.rootPath()));

        // addDomain is idempotent and keeps what is in the directory
        int added = 0;
        QString addError;
        host.addDomain(QStringLiteral("first"), [&](const QString &e) {
            ++added;
            addError = e;
        });
        QCOMPARE(added, 1);
        QVERIFY(addError.isEmpty());
        QVERIFY(QFile(host.rootPath() + QStringLiteral("file.txt")).open(QIODevice::WriteOnly));
        host.addDomain(QStringLiteral("second"), [&](const QString &e) {
            ++added;
            addError = e;
        });
        QCOMPARE(added, 2);
        QVERIFY(addError.isEmpty());
        QCOMPARE(host.displayName(), QStringLiteral("second"));
        QVERIFY(QFileInfo::exists(host.rootPath() + QStringLiteral("file.txt")));

        // a failing addDomain reports it through the completion, once, and leaves the domain not added
        QTemporaryDir blocker;
        QFile blockingFile(blocker.path() + QStringLiteral("/plain-file"));
        QVERIFY(blockingFile.open(QIODevice::WriteOnly));
        blockingFile.close();
        LoopbackFileProviderHost broken(QStringLiteral("dom"), blockingFile.fileName(), nullptr);
        int brokenCalls = 0;
        QString brokenError;
        broken.addDomain(QStringLiteral("x"), [&](const QString &e) {
            ++brokenCalls;
            brokenError = e;
        });
        QCOMPARE(brokenCalls, 1);
        QVERIFY(!brokenError.isEmpty());
        QVERIFY(!broken.isDomainAdded());
    }

    void testLoopbackRemoveDomain()
    {
        QTemporaryDir root;
        LoopbackFileProviderHost host(QStringLiteral("dom-1"), root.path(), nullptr);
        // a neighbour in the same test root
        LoopbackFileProviderHost other(QStringLiteral("dom-2"), root.path(), nullptr);
        other.addDomain(QStringLiteral("other"), [](const QString &) {});
        QVERIFY(QFile(other.rootPath() + QStringLiteral("keep.txt")).open(QIODevice::WriteOnly));

        const auto removeWith = [&](FileProviderHost::RemovalMode mode, int &calls, QString &error, QString &preserved) {
            host.removeDomain(mode, [&](const QString &e, const QString &p) {
                ++calls;
                error = e;
                preserved = p;
            });
        };

        for (const auto mode : {FileProviderHost::RemovalMode::RemoveAll, FileProviderHost::RemovalMode::PreserveDirtyUserData}) {
            host.addDomain(QStringLiteral("d"), [](const QString &) {});
            QVERIFY(QDir().mkpath(host.rootPath() + QStringLiteral("sub/dir")));
            QVERIFY(QFile(host.rootPath() + QStringLiteral("sub/dir/f.txt")).open(QIODevice::WriteOnly));

            int calls = 0;
            QString error = QStringLiteral("unset");
            QString preserved = QStringLiteral("unset");
            removeWith(mode, calls, error, preserved);
            // synchronous, once; a plain directory has nothing to preserve, in either mode
            QCOMPARE(calls, 1);
            QVERIFY(error.isEmpty());
            QVERIFY(preserved.isEmpty());
            QVERIFY(!QFileInfo::exists(host.rootPath()));
            QVERIFY(!host.isDomainAdded());

            // gone: the root path is an error again
            QString rootError;
            host.domainRootPath([&](const QString &e, const QString &) { rootError = e; });
            QVERIFY(!rootError.isEmpty());
        }

        // the test root and the neighbour survive
        QVERIFY(QFileInfo(root.path()).isDir());
        QVERIFY(QFileInfo::exists(other.rootPath() + QStringLiteral("keep.txt")));

        // removing again, with nothing there, still completes exactly once
        int calls = 0;
        QString error;
        QString preserved;
        removeWith(FileProviderHost::RemovalMode::RemoveAll, calls, error, preserved);
        QCOMPARE(calls, 1);
        QCOMPARE(host.calls().last(), QStringLiteral("removeDomain(RemoveAll)"));
        QVERIFY(QFileInfo::exists(other.rootPath() + QStringLiteral("keep.txt")));
    }

    void testLoopbackRefusesPathLikeDomainId_data()
    {
        QTest::addColumn<QString>("domainId");
        QTest::newRow("empty") << QString();
        QTest::newRow("dot") << QStringLiteral(".");
        QTest::newRow("dot-dot") << QStringLiteral("..");
        QTest::newRow("nested") << QStringLiteral("a/b");
        QTest::newRow("escaping") << QStringLiteral("../dom-2");
        QTest::newRow("absolute") << QStringLiteral("/tmp");
    }

    void testLoopbackRefusesPathLikeDomainId()
    {
        // An id that is not one path component would make rootPath() the test root itself, a parent,
        // a neighbour or a nested directory; removeDomain() would then delete what isn't the domain's.
        QFETCH(QString, domainId);
        QTemporaryDir root;
        LoopbackFileProviderHost neighbour(QStringLiteral("dom-2"), root.path(), nullptr);
        neighbour.addDomain(QStringLiteral("other"), [](const QString &) {});
        QVERIFY(QFile(neighbour.rootPath() + QStringLiteral("keep.txt")).open(QIODevice::WriteOnly));
        const QStringList before = QDir(root.path()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot);

        LoopbackFileProviderHost host(domainId, root.path(), nullptr);
        QVERIFY(host.rootPath().isEmpty());

        QString addError;
        host.addDomain(QStringLiteral("bad id"), [&](const QString &error) { addError = error; });
        QVERIFY(!addError.isEmpty());
        QVERIFY(!host.isDomainAdded());

        QString rootError;
        QString rootPath = QStringLiteral("unset");
        host.domainRootPath([&](const QString &error, const QString &path) {
            rootError = error;
            rootPath = path;
        });
        QVERIFY(!rootError.isEmpty());
        QVERIFY(rootPath.isEmpty());

        QString removeError;
        host.removeDomain(FileProviderHost::RemovalMode::RemoveAll, [&](const QString &error, const QString &) { removeError = error; });
        QVERIFY(!removeError.isEmpty());

        // nothing on disk changed, the neighbour survives
        QVERIFY(QFileInfo::exists(neighbour.rootPath() + QStringLiteral("keep.txt")));
        QCOMPARE(QDir(root.path()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot), before);
        // the calls are still recorded
        QCOMPARE(host.calls(),
            (QStringList{QStringLiteral("addDomain(bad id)"), QStringLiteral("domainRootPath()"), QStringLiteral("removeDomain(RemoveAll)")}));
    }

    void testLoopbackCallLog()
    {
        QTemporaryDir root;
        LoopbackFileProviderHost host(QStringLiteral("dom"), root.path(), nullptr);
        QVERIFY(host.calls().isEmpty());

        host.signalEnumerator(workingSetId());
        host.signalEnumerator(rootContainerId());
        host.signalEnumerator(QStringLiteral("folder id/with spaces"));
        host.signalErrorResolved(ErrorCode::InsufficientQuota);
        host.disconnectDomain(QStringLiteral("gone"), false);
        host.reportTransferProgress(QStringLiteral("t"), -1, 0);
        QCOMPARE(host.calls(),
            (QStringList{
                QStringLiteral("signalEnumerator(NSFileProviderWorkingSetContainerItemIdentifier)"),
                QStringLiteral("signalEnumerator(NSFileProviderRootContainerItemIdentifier)"),
                QStringLiteral("signalEnumerator(folder id/with spaces)"),
                QStringLiteral("signalErrorResolved(InsufficientQuota)"),
                QStringLiteral("disconnectDomain(gone, permanent)"),
                QStringLiteral("reportTransferProgress(t, -1, 0)"),
            }));

        // clearCalls drops the log and logging continues
        host.clearCalls();
        host.requestDownload(QStringLiteral("a"));
        QCOMPARE(host.calls(), QStringList{QStringLiteral("requestDownload(a)")});

        // every error code has a distinct, non-empty name
        QSet<QString> names;
        for (int code = 0; code <= static_cast<int>(ErrorCode::DirectoryNotEmpty); ++code) {
            const QString name = LoopbackFileProviderHost::errorCodeName(static_cast<ErrorCode>(code));
            QVERIFY2(!name.isEmpty(), qPrintable(QString::number(code)));
            names.insert(name);
        }
        QCOMPARE(names.size(), static_cast<int>(ErrorCode::DirectoryNotEmpty) + 1);
    }

    void testLoopbackCompletionsAreSynchronousAndOnce()
    {
        QTemporaryDir root;
        LoopbackFileProviderHost host(QStringLiteral("dom"), root.path(), nullptr);
        int count = 0;
        // each completion has run when the call returns, and never runs again later
        host.addDomain(QStringLiteral("d"), [&](const QString &) { ++count; });
        QCOMPARE(count, 1);
        host.domainRootPath([&](const QString &, const QString &) { ++count; });
        QCOMPARE(count, 2);
        host.evictItem(QStringLiteral("x"), [&](const Error &e) {
            QVERIFY(!e);
            ++count;
        });
        QCOMPARE(count, 3);
        host.removeDomain(FileProviderHost::RemovalMode::RemoveAll, [&](const QString &, const QString &) { ++count; });
        QCOMPARE(count, 4);
        QTest::qWait(50);
        QCOMPARE(count, 4);
    }

    void testLoopbackConnectBackendSignals()
    {
        QTemporaryDir root;
        LoopbackFileProviderHost host(QStringLiteral("dom"), root.path(), nullptr);
        QSignalSpy connected(&host, &FileProviderHost::backendConnected);
        QSignalSpy disconnected(&host, &FileProviderHost::backendDisconnected);

        // nothing connected: nullptr is recorded but is not a disconnect
        host.connectBackend(nullptr);
        QCOMPARE(disconnected.count(), 0);
        QCOMPARE(host.backend(), static_cast<BackendService *>(nullptr));

        FakeBackend first;
        FakeBackend second;
        host.connectBackend(&first);
        host.connectBackend(&second);
        QCOMPARE(host.backend(), &second);
        QCOMPARE(connected.count(), 2);
        QCOMPARE(disconnected.count(), 0);

        host.connectBackend(nullptr);
        host.connectBackend(nullptr);
        QCOMPARE(disconnected.count(), 1);
        QCOMPARE(host.backend(), static_cast<BackendService *>(nullptr));
        QCOMPARE(host.calls(),
            (QStringList{
                QStringLiteral("connectBackend(nullptr)"),
                QStringLiteral("connectBackend()"),
                QStringLiteral("connectBackend()"),
                QStringLiteral("connectBackend(nullptr)"),
                QStringLiteral("connectBackend(nullptr)"),
            }));
    }

    void testLoopbackUserEnabled()
    {
        QTemporaryDir root;
        LoopbackFileProviderHost host(QStringLiteral("dom"), root.path(), nullptr);
        QSignalSpy changed(&host, &FileProviderHost::domainUserEnabledChanged);

        // not added: an error, and flipping changes nothing visible yet
        QString error;
        bool enabled = true;
        int completions = 0;
        const auto read = [&] {
            host.domainUserEnabled([&](const QString &e, bool on) {
                ++completions;
                error = e;
                enabled = on;
            });
        };
        read();
        QCOMPARE(completions, 1);
        QVERIFY(!error.isEmpty());
        QVERIFY(!enabled);
        host.setUserEnabled(false);
        host.setUserEnabled(true);
        QCOMPARE(changed.count(), 0);

        // added: enabled by default, synchronously
        host.addDomain(QStringLiteral("d"), [](const QString &) {});
        read();
        QCOMPARE(completions, 2);
        QVERIFY(error.isEmpty());
        QVERIFY(enabled);

        // the user switches it off: one signal, and readings follow
        host.setUserEnabled(false);
        QCOMPARE(changed.count(), 1);
        QCOMPARE(changed.last().first().toBool(), false);
        host.setUserEnabled(false);
        QCOMPARE(changed.count(), 1);
        read();
        QVERIFY(error.isEmpty());
        QVERIFY(!enabled);

        host.setUserEnabled(true);
        QCOMPARE(changed.count(), 2);
        QCOMPARE(changed.last().first().toBool(), true);

        host.openProviderSettings();
        QCOMPARE(host.calls(),
            (QStringList{
                QStringLiteral("domainUserEnabled()"),
                QStringLiteral("addDomain(d)"),
                QStringLiteral("domainUserEnabled()"),
                QStringLiteral("domainUserEnabled()"),
                QStringLiteral("openProviderSettings()"),
            }));

        // a refused domain id is an error, like the other calls
        LoopbackFileProviderHost refused(QStringLiteral("a/b"), root.path(), nullptr);
        QString refusedError;
        refused.domainUserEnabled([&](const QString &e, bool) { refusedError = e; });
        QVERIFY(refusedError.contains(QStringLiteral("Invalid domain id")));
    }

    void testLargePageRoundTrips()
    {
        constexpr int count = 5000;
        Item item = sampleItem();
        for (int i = 0; i < count; ++i) {
            item.id = QStringLiteral("id-%1").arg(i);
            item.name = QStringLiteral("file-%1.txt").arg(i);
            item.size = i;
            _backend->pageItems.append(item);
        }
        _backend->customPage = true;
        _backend->nextPageToken = QByteArrayLiteral("more");

        auto done = makeFlag();
        __block NSArray *items = nil;
        __block NSData *next = nil;
        __block NSError *err = nil;
        [proxy() enumerateItemsInContainer:OCFPRootContainerId
                                      page:nil
                                     reply:^(NSArray<NSDictionary *> *replyItems, NSData *nextPage, NSError *error) {
                                         items = replyItems;
                                         next = nextPage;
                                         err = error;
                                         *done = true;
                                     }];
        QTRY_VERIFY_WITH_TIMEOUT(done->load(), 10000);
        // a page this size must arrive whole, or fail cleanly; it must not arrive truncated
        if (err) {
            QVERIFY(!items);
            QVERIFY(!next);
            QCOMPARE(*_proxyErrors, 0);
            QSKIP("the transport refused a page of 5000 items, with an error");
        }
        QCOMPARE(static_cast<int>(items.count), count);
        QCOMPARE(*Xpc::itemFromDictionary(items[0]), _backend->pageItems.first());
        QCOMPARE(*Xpc::itemFromDictionary(items[count - 1]), _backend->pageItems.last());
        QCOMPARE(QByteArray::fromNSData(next), QByteArrayLiteral("more"));
    }

    void testUnicodeNamesSurviveByteExact()
    {
        // NFD, NFC, combining marks, emoji, a lone-surrogate-free astral char, an embedded space
        const QStringList names = {
            QString::fromUtf8("Ame\xCC\x81lie.txt"), // NFD: e + U+0301
            QString::fromUtf8("Am\xC3\xA9lie.txt"), // NFC
            QString::fromUtf8("\xE3\x81\x8B\xE3\x82\x99.txt"), // ka + combining dakuten, NFD
            QString::fromUtf8("\xF0\x9F\x93\x81 folder \xF0\x9D\x95\x8F"),
            QString::fromUtf8("tab\tname and trailing space "),
        };
        QList<Item> sent;
        for (const QString &name : names) {
            Item item = sampleItem();
            item.name = name;
            item.id = name;
            sent.append(item);
        }
        _backend->customPage = true;
        _backend->pageItems = sent;

        auto done = makeFlag();
        __block NSArray *items = nil;
        [proxy() enumerateItemsInContainer:OCFPRootContainerId
                                      page:nil
                                     reply:^(NSArray<NSDictionary *> *replyItems, NSData *, NSError *) {
                                         items = replyItems;
                                         *done = true;
                                     }];
        QTRY_VERIFY(done->load());
        QCOMPARE(static_cast<int>(items.count), names.size());
        for (int i = 0; i < names.size(); ++i) {
            const auto back = Xpc::itemFromDictionary(items[i]);
            QVERIFY(back);
            // byte-exact: no normalisation on the way
            QCOMPARE(back->name.toUtf8(), names[i].toUtf8());
            QCOMPARE(back->id.toUtf8(), names[i].toUtf8());
        }
        // NFD and NFC stay distinct
        QVERIFY(Xpc::itemFromDictionary(items[0])->name != Xpc::itemFromDictionary(items[1])->name);
        QCOMPARE(QString::fromNSString(Xpc::toDictionary(sent[0])[OCFPItemFilenameKey]).toUtf8(), names[0].toUtf8());
    }

    void testPageTokenSemantics()
    {
        _backend->customPage = true;
        id<OCFPBackendProtocol> backend = proxy();

        const auto enumerate = [&](NSData *page, NSData *__strong *next) {
            auto done = makeFlag();
            __block NSData *received = nil;
            [backend enumerateItemsInContainer:OCFPRootContainerId
                                          page:page
                                         reply:^(NSArray<NSDictionary *> *, NSData *nextPage, NSError *) {
                                             received = nextPage;
                                             *done = true;
                                         }];
            QTRY_VERIFY(done->load());
            *next = received;
        };

        // an empty nextPage means "no more": nil on the wire, not empty data
        NSData *next = [NSData dataWithBytes:"x" length:1];
        _backend->nextPageToken = QByteArray();
        enumerate(nil, &next);
        QVERIFY(next == nil);

        // a non-empty token arrives byte-exact, also with NULs and non-UTF-8 bytes
        const QByteArray binary("\x00\xFF\x80tok\x00", 7);
        _backend->nextPageToken = binary;
        enumerate(nil, &next);
        QVERIFY(next != nil);
        QCOMPARE(QByteArray::fromNSData(next), binary);

        // the incoming token reaches the backend byte-exact; nil and empty data both mean "first page"
        enumerate(binary.toNSData(), &next);
        QCOMPARE(_backend->lastPageToken, binary);
        enumerate(nil, &next);
        QVERIFY(_backend->lastPageToken.isNull() || _backend->lastPageToken.isEmpty());
        enumerate([NSData data], &next);
        QVERIFY(_backend->lastPageToken.isEmpty());
    }

    void testHostIgnoresProgressAndTerminationWhileDisconnected()
    {
        HostFixture fixture;
        setMacFileProviderHostSeam(fixture.seam());
        FakeBackend backend;
        MacFileProviderHost host(QStringLiteral("domain-uuid"), nullptr);
        QSignalSpy connected(&host, &FileProviderHost::backendConnected);
        QSignalSpy disconnected(&host, &FileProviderHost::backendDisconnected);

        // never dialled
        host.reportTransferProgress(QStringLiteral("t"), 1, 2);
        host.requestExtensionTermination(QStringLiteral("before"));
        QCOMPARE(fixture.obtains->load(), 0);

        host.connectBackend(&backend);
        QTRY_COMPARE(connected.count(), 1);

        // positive control: connected, both reach the extension
        host.reportTransferProgress(QStringLiteral("t"), 1, 2);
        host.requestExtensionTermination(QStringLiteral("while connected"));
        QTRY_COMPARE(fixture.extension.progressReports, 1);
        QTRY_COMPARE(fixture.extension.terminations, 1);
        QCOMPARE(QString::fromNSString(fixture.extension.terminationReason), QStringLiteral("while connected"));

        // lost connection: nothing is sent, and nothing re-dials
        [fixture.extension.accepted invalidate];
        QTRY_COMPARE(disconnected.count(), 1);
        for (int i = 0; i < 5; ++i) {
            host.reportTransferProgress(QStringLiteral("t"), i, 5);
            host.requestExtensionTermination(QStringLiteral("while disconnected"));
        }
        QTest::qWait(300);
        QCOMPARE(fixture.extension.progressReports, 1);
        QCOMPARE(fixture.extension.terminations, 1);
        QCOMPARE(fixture.obtains->load(), 1);

        // after connectBackend(nullptr) as well
        host.connectBackend(nullptr);
        host.reportTransferProgress(QStringLiteral("t"), 9, 9);
        host.requestExtensionTermination(QStringLiteral("no backend"));
        QTest::qWait(100);
        QCOMPARE(fixture.extension.progressReports, 1);
        QCOMPARE(fixture.extension.terminations, 1);
    }

    void testHostConnectBackendNullptrMidDial()
    {
        HostFixture fixture;
        fixture.hold = true;
        setMacFileProviderHostSeam(fixture.seam());
        FakeBackend first;
        FakeBackend second;
        MacFileProviderHost host(QStringLiteral("domain-uuid"), nullptr);
        QSignalSpy connected(&host, &FileProviderHost::backendConnected);
        QSignalSpy disconnected(&host, &FileProviderHost::backendDisconnected);

        host.connectBackend(&first);
        QCOMPARE(fixture.obtains->load(), 1);
        host.connectBackend(nullptr);
        // never established: nothing to disconnect
        QCOMPARE(disconnected.count(), 0);

        // no backend: the bell dials nothing, and the late connection is dropped unused
        fixture.ringBell();
        QTest::qWait(300);
        QCOMPARE(fixture.obtains->load(), 1);
        fixture.release();
        QTest::qWait(300);
        QCOMPARE(connected.count(), 0);
        QCOMPARE(fixture.extension.pings, 0);
        host.reportTransferProgress(QStringLiteral("t"), 1, 2);
        QCOMPARE(fixture.extension.progressReports, 0);

        // the next connectBackend() starts a fresh dial with the new backend
        fixture.hold = false;
        host.connectBackend(&second);
        QTRY_COMPARE(connected.count(), 1);
        QCOMPARE(fixture.obtains->load(), 2);
        QCOMPARE(disconnected.count(), 0);
    }

    void testHostConnectBackendNullptrWhenConnectedDisconnectsOnce()
    {
        HostFixture fixture;
        setMacFileProviderHostSeam(fixture.seam());
        FakeBackend backend;
        MacFileProviderHost host(QStringLiteral("domain-uuid"), nullptr);
        QSignalSpy connected(&host, &FileProviderHost::backendConnected);
        QSignalSpy disconnected(&host, &FileProviderHost::backendDisconnected);

        host.connectBackend(&backend);
        QTRY_COMPARE(connected.count(), 1);
        host.connectBackend(nullptr);
        QCOMPARE(disconnected.count(), 1);
        host.connectBackend(nullptr);
        QCOMPARE(disconnected.count(), 1);

        // the bell no longer dials
        fixture.ringBell();
        QTest::qWait(300);
        QCOMPARE(fixture.obtains->load(), 1);
        QCOMPARE(connected.count(), 1);
    }

    void testHostConnectsAndServesBackend()
    {
        HostFixture fixture;
        setMacFileProviderHostSeam(fixture.seam());
        FakeBackend backend;
        backend.item = sampleItem();
        MacFileProviderHost host(QStringLiteral("domain-uuid"), nullptr);
        QSignalSpy connected(&host, &FileProviderHost::backendConnected);

        // no connection, no progress: a silent no-op
        host.reportTransferProgress(QStringLiteral("t"), 1, 2);

        host.connectBackend(&backend);
        QTRY_COMPARE(connected.count(), 1);
        QCOMPARE(fixture.obtains->load(), 1);
        QCOMPARE(fixture.extension.pings, 1);

        // the extension reaches the backend through the host's connection
        auto done = makeFlag();
        __block NSDictionary *received = nil;
        [[fixture.extension.accepted remoteObjectProxy] itemForIdentifier:@"item-id"
                                                                    reply:^(NSDictionary *item, NSError *) {
                                                                        received = item;
                                                                        *done = true;
                                                                    }];
        QTRY_VERIFY(done->load());
        QCOMPARE(*Xpc::itemFromDictionary(received), sampleItem());

        host.reportTransferProgress(QStringLiteral("t"), 1, 2);
        QTRY_COMPARE(fixture.extension.progressReports, 1);
    }

    void testHostWaitsForBellAfterInvalidation()
    {
        HostFixture fixture;
        setMacFileProviderHostSeam(fixture.seam());
        FakeBackend backend;
        MacFileProviderHost host(QStringLiteral("domain-uuid"), nullptr);
        QSignalSpy connected(&host, &FileProviderHost::backendConnected);
        QSignalSpy disconnected(&host, &FileProviderHost::backendDisconnected);

        host.connectBackend(&backend);
        QTRY_COMPARE(connected.count(), 1);

        [fixture.extension.accepted invalidate];
        QTRY_COMPARE(disconnected.count(), 1);
        // no automatic re-dial
        QTest::qWait(1500);
        QCOMPARE(fixture.obtains->load(), 1);
        QCOMPARE(connected.count(), 1);
        host.reportTransferProgress(QStringLiteral("t"), 1, 2);
        host.requestExtensionTermination(QStringLiteral("reason"));

        fixture.ringBell();
        QTRY_COMPARE(connected.count(), 2);
        QCOMPARE(fixture.obtains->load(), 2);

        // connected: further bells change nothing
        fixture.ringBell();
        QTest::qWait(300);
        QCOMPARE(fixture.obtains->load(), 2);
    }

    void testHostStopsAfterThreeAttempts()
    {
        HostFixture fixture;
        fixture.fail = true;
        setMacFileProviderHostSeam(fixture.seam());
        FakeBackend backend;
        MacFileProviderHost host(QStringLiteral("domain-uuid"), nullptr);
        QSignalSpy connected(&host, &FileProviderHost::backendConnected);

        QElapsedTimer timer;
        timer.start();
        host.connectBackend(&backend);
        QCOMPARE(fixture.obtains->load(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(fixture.obtains->load(), 3, 6000);
        // 1 s, then 2 s apart
        // precise timers; the margin is for scheduling only
        QVERIFY2(timer.elapsed() >= 2800, QByteArray::number(timer.elapsed()).constData());
        QTest::qWait(4500);
        QCOMPARE(fixture.obtains->load(), 3);

        // a new trigger starts a new series
        fixture.fail = false;
        fixture.ringBell();
        QTRY_COMPARE(connected.count(), 1);
        QCOMPARE(fixture.obtains->load(), 4);
    }

    void testHostPingTimeoutFailsTheAttempt()
    {
        HostFixture fixture;
        fixture.extension.answerPings = NO;
        auto seam = fixture.seam();
        seam.attemptTimeout = std::chrono::milliseconds(200);
        setMacFileProviderHostSeam(seam);
        FakeBackend backend;
        MacFileProviderHost host(QStringLiteral("domain-uuid"), nullptr);
        QSignalSpy connected(&host, &FileProviderHost::backendConnected);
        QSignalSpy disconnected(&host, &FileProviderHost::backendDisconnected);

        host.connectBackend(&backend);
        QTRY_COMPARE_WITH_TIMEOUT(fixture.obtains->load(), 3, 6000);
        QTest::qWait(2500);
        QCOMPARE(fixture.obtains->load(), 3);
        QCOMPARE(connected.count(), 0);
        QCOMPARE(disconnected.count(), 0);
    }

    void testHostAttemptWatchdog()
    {
        HostFixture fixture;
        fixture.never = true;
        auto seam = fixture.seam();
        seam.attemptTimeout = std::chrono::milliseconds(200);
        setMacFileProviderHostSeam(seam);
        FakeBackend backend;
        MacFileProviderHost host(QStringLiteral("domain-uuid"), nullptr);
        QSignalSpy connected(&host, &FileProviderHost::backendConnected);

        // the system never answers: each attempt times out, the series runs its 3 attempts and stops
        host.connectBackend(&backend);
        QTRY_COMPARE_WITH_TIMEOUT(fixture.obtains->load(), 3, 6000);
        QTest::qWait(1500);
        QCOMPARE(fixture.obtains->load(), 3);

        // the series ended: a bell starts a new one instead of being coalesced into a hung dial
        fixture.never = false;
        fixture.ringBell();
        QTRY_COMPARE(connected.count(), 1);
        QCOMPARE(fixture.obtains->load(), 4);
    }

    void testHostCoalescesBellIntoDialInFlight()
    {
        HostFixture fixture;
        fixture.hold = true;
        setMacFileProviderHostSeam(fixture.seam());
        FakeBackend backend;
        MacFileProviderHost host(QStringLiteral("domain-uuid"), nullptr);
        QSignalSpy connected(&host, &FileProviderHost::backendConnected);

        host.connectBackend(&backend);
        QCOMPARE(fixture.obtains->load(), 1);
        fixture.ringBell();
        fixture.ringBell();
        QTest::qWait(300);
        QCOMPARE(fixture.obtains->load(), 1);

        fixture.release();
        QTRY_COMPARE(connected.count(), 1);
        QCOMPARE(fixture.obtains->load(), 1);
    }

    void testHostIgnoresStaleConnection()
    {
        HostFixture fixture;
        fixture.hold = true;
        setMacFileProviderHostSeam(fixture.seam());
        FakeBackend backend;
        MacFileProviderHost host(QStringLiteral("domain-uuid"), nullptr);
        QSignalSpy connected(&host, &FileProviderHost::backendConnected);

        host.connectBackend(&backend);
        host.connectBackend(nullptr);
        // the dial of the first trigger completes after the backend went away
        fixture.release();
        QTest::qWait(500);
        QCOMPARE(connected.count(), 0);
        QCOMPARE(fixture.extension.pings, 0);
    }

    void testHostRegistersExtensionBeforeFirstAddDomain()
    {
        SystemFixture system;
        system.holdCommands = true;
        setMacFileProviderHostSeam(system.seam());
        MacFileProviderHost first(QStringLiteral("domain-one"), nullptr);
        MacFileProviderHost second(QStringLiteral("domain-two"), nullptr);
        QStringList errors;
        first.addDomain(QStringLiteral("One"), [&](const QString &error) { errors.append(error); });
        second.addDomain(QStringLiteral("Two"), [&](const QString &error) { errors.append(error); });

        // one registration for both, before any addDomain; it runs asynchronously
        QCOMPARE(system.commands, QStringList{system.pluginkit()});
        QTest::qWait(100);
        QVERIFY(system.addedDomains.isEmpty());
        QVERIFY(errors.isEmpty());

        // a failed pluginkit is logged, and the domains are added anyway
        system.commandExitCode = 1;
        system.finishCommands();
        QTRY_COMPARE(errors.size(), 2);
        QCOMPARE(errors, (QStringList{QString(), QString()}));
        QCOMPARE(system.addedDomains, (QStringList{QStringLiteral("domain-one"), QStringLiteral("domain-two")}));

        // once per process
        QCOMPARE(addDomainAndWait(first, QStringLiteral("One")), QString());
        QCOMPARE(system.commands, QStringList{system.pluginkit()});
        QCOMPARE(system.addedDomains.size(), 3);
    }

    void testHostRegistrationWithoutExtension()
    {
        SystemFixture system;
        system.withoutExtension();
        setMacFileProviderHostSeam(system.seam());
        MacFileProviderHost host(QStringLiteral("domain-uuid"), nullptr);

        // nothing to register: no command, the domain is added
        QCOMPARE(addDomainAndWait(host, QStringLiteral("Name")), QString());
        QVERIFY(system.commands.isEmpty());
        QCOMPARE(system.addedDomains, QStringList{QStringLiteral("domain-uuid")});

        // a provider-not-found failure has nothing to repair either: no retry
        [system.addErrors addObject:fileProviderError(NSFileProviderErrorProviderNotFound)];
        QVERIFY(!addDomainAndWait(host, QStringLiteral("Name")).isEmpty());
        QVERIFY(system.commands.isEmpty());
        QCOMPARE(system.addedDomains.size(), 2);
    }

    void testHostRepairsRegistrationOnce_data()
    {
        QTest::addColumn<int>("firstCode");
        QTest::addColumn<bool>("underlyingOnly");
        QTest::addColumn<int>("secondCode");
        QTest::addColumn<bool>("repairs");
        QTest::addColumn<bool>("succeeds");
        // 0: success
        QTest::newRow("provider not found, then added") << -2001 << false << 0 << true << true;
        QTest::newRow("application extension not found, then added") << -2014 << false << 0 << true << true;
        QTest::newRow("-2014 as the underlying error") << -2014 << true << 0 << true << true;
        QTest::newRow("still not found: retried once only") << -2001 << false << -2001 << true << false;
        QTest::newRow("another error: no repair") << -2002 << false << 0 << false << false;
    }

    void testHostRepairsRegistrationOnce()
    {
        QFETCH(int, firstCode);
        QFETCH(bool, underlyingOnly);
        QFETCH(int, secondCode);
        QFETCH(bool, repairs);
        QFETCH(bool, succeeds);

        SystemFixture system;
        NSError *first = fileProviderError(firstCode);
        if (underlyingOnly) {
            first = [NSError errorWithDomain:@"SomeOtherDomain" code:1 userInfo:@{NSUnderlyingErrorKey : first}];
        }
        [system.addErrors addObject:first];
        if (secondCode != 0) {
            [system.addErrors addObject:fileProviderError(secondCode)];
        }
        setMacFileProviderHostSeam(system.seam());
        MacFileProviderHost host(QStringLiteral("domain-uuid"), nullptr);

        const QString error = addDomainAndWait(host, QStringLiteral("Name"));
        QCOMPARE(error.isEmpty(), succeeds);
        if (repairs) {
            QCOMPARE(system.commands, (QStringList{system.pluginkit(), system.lsregister(), system.pluginkit()}));
            QCOMPARE(system.addedDomains.size(), 2);
        } else {
            QCOMPARE(system.commands, QStringList{system.pluginkit()});
            QCOMPARE(system.addedDomains.size(), 1);
        }
        QTest::qWait(100);
        QCOMPARE(system.addedDomains.size(), repairs ? 2 : 1);
    }

    void testHostRepairIsSharedAndAsynchronous()
    {
        SystemFixture system;
        [system.addErrors addObject:fileProviderError(NSFileProviderErrorProviderNotFound)];
        [system.addErrors addObject:fileProviderError(NSFileProviderErrorProviderNotFound)];
        system.holdCommands = true;
        setMacFileProviderHostSeam(system.seam());
        MacFileProviderHost first(QStringLiteral("domain-one"), nullptr);
        MacFileProviderHost second(QStringLiteral("domain-two"), nullptr);
        QStringList errors;
        first.addDomain(QStringLiteral("One"), [&](const QString &error) { errors.append(error); });
        second.addDomain(QStringLiteral("Two"), [&](const QString &error) { errors.append(error); });
        QCOMPARE(system.commands, QStringList{system.pluginkit()});
        system.finishCommands();
        QCOMPARE(system.addedDomains.size(), 2);
        // both adds fail and ask for a repair: one lsregister, held
        QTRY_COMPARE(system.heldCommands.size(), size_t(1));
        QCOMPARE(system.commands, (QStringList{system.pluginkit(), system.lsregister()}));

        // the main thread isn't blocked meanwhile, and nothing is retried before the repair ends
        QTest::qWait(100);
        QCOMPARE(system.addedDomains.size(), 2);
        QVERIFY(errors.isEmpty());

        system.finishCommands();
        QTRY_COMPARE(errors.size(), 2);
        QCOMPARE(errors, (QStringList{QString(), QString()}));
        // one repair for both
        QCOMPARE(system.commands, (QStringList{system.pluginkit(), system.lsregister(), system.pluginkit()}));
        QCOMPARE(system.addedDomains.size(), 4);
    }

    void testHostDomainUserEnabled()
    {
        SystemFixture system;
        setMacFileProviderHostSeam(system.seam());
        MacFileProviderHost host(QStringLiteral("domain-uuid"), nullptr);
        QSignalSpy changed(&host, &FileProviderHost::domainUserEnabledChanged);
        bool onMainThread = true;
        connect(&host, &FileProviderHost::domainUserEnabledChanged, this, [&] {
            onMainThread = onMainThread && QThread::currentThread() == QCoreApplication::instance()->thread();
        });

        struct Reading
        {
            int completions = 0;
            QString error;
            bool enabled = false;
        };
        const auto read = [&host] {
            auto reading = std::make_shared<Reading>();
            host.domainUserEnabled([reading](const QString &error, bool enabled) {
                ++reading->completions;
                reading->error = error;
                reading->enabled = enabled;
            });
            return reading;
        };

        // before addDomain: readings work, but nothing is followed
        auto before = read();
        QTRY_COMPARE(before->completions, 1);
        QVERIFY(before->error.isEmpty());
        QVERIFY(before->enabled);
        system.userEnabled->store(false);
        postDomainDidChange();
        QTest::qWait(200);
        QCOMPARE(changed.count(), 0);
        system.userEnabled->store(true);

        // addDomain takes the first reading: no change yet
        const int readsBefore = system.reads->load();
        QCOMPARE(addDomainAndWait(host, QStringLiteral("Name")), QString());
        QTRY_COMPARE(system.reads->load(), readsBefore + 1);
        QTest::qWait(100);
        QCOMPARE(changed.count(), 0);

        // the user switches it off: one signal, on the main thread
        system.userEnabled->store(false);
        postDomainDidChange();
        QTRY_COMPARE(changed.count(), 1);
        QCOMPARE(changed.last().first().toBool(), false);
        // notifications without a change emit nothing
        postDomainDidChange();
        postDomainDidChange();
        QTest::qWait(300);
        QCOMPARE(changed.count(), 1);
        auto off = read();
        QTRY_COMPARE(off->completions, 1);
        QVERIFY(!off->enabled);
        QTest::qWait(100);
        QCOMPARE(changed.count(), 1);

        // a reading through domainUserEnabled() that sees the change emits too, after its completion
        system.userEnabled->store(true);
        auto on = read();
        QTRY_COMPARE(on->completions, 1);
        QVERIFY(on->enabled);
        QTRY_COMPARE(changed.count(), 2);
        QCOMPARE(changed.last().first().toBool(), true);
        QVERIFY(onMainThread);

        // not listed by the system: an error, and no signal
        system.listed->store(false);
        auto missing = read();
        QTRY_COMPARE(missing->completions, 1);
        QVERIFY(!missing->error.isEmpty());
        QVERIFY(!missing->enabled);
        postDomainDidChange();
        QTest::qWait(200);
        QCOMPARE(changed.count(), 2);

        // an invalid domain id never reaches the system
        const int reads = system.reads->load();
        MacFileProviderHost refused(QStringLiteral("a/b"), nullptr);
        QString refusedError;
        refused.domainUserEnabled([&](const QString &error, bool) { refusedError = error; });
        QVERIFY(refusedError.contains(QStringLiteral("Invalid domain id")));
        QTest::qWait(100);
        QCOMPARE(system.reads->load(), reads);
    }

    void testHostStopsFollowingDomainChangesWhenGone()
    {
        SystemFixture system;
        setMacFileProviderHostSeam(system.seam());
        auto host = std::make_unique<MacFileProviderHost>(QStringLiteral("domain-uuid"), nullptr);
        QCOMPARE(addDomainAndWait(*host, QStringLiteral("Name")), QString());
        QTRY_COMPARE(system.reads->load(), 1);

        // a notification already on its way when the host goes, and one after
        system.userEnabled->store(false);
        postDomainDidChange();
        host.reset();
        postDomainDidChange();
        QTest::qWait(300);
        QCOMPARE(system.reads->load(), 1);
    }

    void testHostOpenProviderSettings()
    {
        SystemFixture system;
        setMacFileProviderHostSeam(system.seam());
        MacFileProviderHost host(QStringLiteral("domain-uuid"), nullptr);
        host.openProviderSettings();
        QCOMPARE(system.settingsShown, 1);
    }

    void testHostTeardownRace()
    {
        // in a child process: it destroys its application
        QProcess child;
        QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
        environment.insert(QString::fromLatin1(teardownChildEnv), QStringLiteral("1"));
        child.setProcessEnvironment(environment);
        child.start(QCoreApplication::applicationFilePath(), {});
        QVERIFY(child.waitForFinished(60000));
        const QByteArray output = child.readAllStandardOutput();
        QVERIFY2(child.exitStatus() == QProcess::NormalExit, child.readAllStandardError().right(2000).constData());
        QCOMPARE(child.exitCode(), 0);
        // held: the child's token plus the held reading's completion; after: only the child's
        QVERIFY2(output.contains("TEARDOWN held=2 after=1"), output.right(2000).constData());
    }

    void testHostRegistrationOutsideApplications_data()
    {
        QTest::addColumn<QString>("bundleId");
        QTest::addColumn<bool>("installed");
        QTest::addColumn<bool>("registers");
        QTest::addColumn<bool>("repairs");
        QTest::newRow("stock id, build directory: nothing") << QStringLiteral("com.owncloud.desktopclient") << false << false << false;
        QTest::newRow("stock id, installed") << QStringLiteral("com.owncloud.desktopclient") << true << true << true;
        QTest::newRow("dev id, build directory: no lsregister") << QStringLiteral("com.example.dev") << false << true << false;
        QTest::newRow("dev id, installed") << QStringLiteral("com.example.dev") << true << true << true;
    }

    void testHostRegistrationOutsideApplications()
    {
        QFETCH(QString, bundleId);
        QFETCH(bool, installed);
        QFETCH(bool, registers);
        QFETCH(bool, repairs);

        SystemFixture system;
        system.setBundleId(bundleId);
        system.installed = installed;
        [system.addErrors addObject:fileProviderError(NSFileProviderErrorProviderNotFound)];
        setMacFileProviderHostSeam(system.seam());
        MacFileProviderHost host(QStringLiteral("domain-uuid"), nullptr);

        const QString error = addDomainAndWait(host, QStringLiteral("Name"));
        QStringList expected;
        if (registers) {
            expected.append(system.pluginkit());
        }
        if (repairs) {
            expected.append({system.lsregister(), system.pluginkit()});
        }
        QCOMPARE(system.commands, expected);
        // without a repair the failure stands, and addDomain isn't retried
        QCOMPARE(error.isEmpty(), repairs);
        QCOMPARE(system.addedDomains.size(), repairs ? 2 : 1);
    }

    void testHostDestroyedBeforeAddDomainAddsNothing()
    {
        // during the first registration
        {
            SystemFixture system;
            system.holdCommands = true;
            setMacFileProviderHostSeam(system.seam());
            auto host = std::make_unique<MacFileProviderHost>(QStringLiteral("domain-uuid"), nullptr);
            QStringList errors;
            host->addDomain(QStringLiteral("Name"), [&](const QString &error) { errors.append(error); });
            host.reset();
            system.finishCommands();
            QCOMPARE(errors.size(), 1);
            QVERIFY(!errors.first().isEmpty());
            QTest::qWait(100);
            QVERIFY(system.addedDomains.isEmpty());
            QCOMPARE(errors.size(), 1);
        }
        // during a repair
        {
            SystemFixture system;
            [system.addErrors addObject:fileProviderError(NSFileProviderErrorProviderNotFound)];
            system.holdCommands = true;
            setMacFileProviderHostSeam(system.seam());
            auto host = std::make_unique<MacFileProviderHost>(QStringLiteral("domain-uuid"), nullptr);
            QStringList errors;
            host->addDomain(QStringLiteral("Name"), [&](const QString &error) { errors.append(error); });
            system.finishCommands();
            QCOMPARE(system.addedDomains.size(), 1);
            QTRY_COMPARE(system.heldCommands.size(), size_t(1));
            QCOMPARE(system.commands.last(), system.lsregister());
            host.reset();
            system.finishCommands();
            QCOMPARE(errors.size(), 1);
            QVERIFY(!errors.first().isEmpty());
            QTest::qWait(100);
            QCOMPARE(system.addedDomains.size(), 1);
            QCOMPARE(errors.size(), 1);
        }
    }

    void testHostUserEnabledRepliesOutOfOrder()
    {
        SystemFixture system;
        setMacFileProviderHostSeam(system.seam());
        MacFileProviderHost host(QStringLiteral("domain-uuid"), nullptr);
        QCOMPARE(addDomainAndWait(host, QStringLiteral("Name")), QString());
        // the baseline: on
        QTRY_COMPARE(system.reads->load(), 1);
        QTest::qWait(100);
        QSignalSpy changed(&host, &FileProviderHost::domainUserEnabledChanged);

        struct Reading
        {
            int completions = 0;
            bool enabled = false;
        };
        const auto read = [&host] {
            auto reading = std::make_shared<Reading>();
            host.domainUserEnabled([reading](const QString &, bool enabled) {
                ++reading->completions;
                reading->enabled = enabled;
            });
            return reading;
        };

        // off, then on again: the older "off" answers last and must not win
        system.holdReads = true;
        system.userEnabled->store(false);
        auto older = read();
        system.userEnabled->store(true);
        auto newer = read();
        QCOMPARE(system.heldReads.size(), size_t(2));
        system.releaseReading(1);
        system.releaseReading(0);
        QTRY_COMPARE(older->completions, 1);
        QTRY_COMPARE(newer->completions, 1);
        // each caller gets its own answer, but the state is the newer one
        QVERIFY(!older->enabled);
        QVERIFY(newer->enabled);
        QTest::qWait(100);
        QCOMPARE(changed.count(), 0);

        // a newer "off" from a notification-driven reading, an older "on" from a call answering after it
        system.heldReads.clear();
        auto olderOn = read();
        system.userEnabled->store(false);
        postDomainDidChange();
        QTRY_COMPARE(system.heldReads.size(), size_t(2));
        system.releaseReading(1);
        QTRY_COMPARE(changed.count(), 1);
        QCOMPARE(changed.last().first().toBool(), false);
        system.releaseReading(0);
        QTRY_COMPARE(olderOn->completions, 1);
        QVERIFY(olderOn->enabled);
        QTest::qWait(100);
        QCOMPARE(changed.count(), 1);
    }

    void testHostRegistrationMatrix_data()
    {
        QTest::addColumn<QString>("bundleId");
        QTest::addColumn<QString>("location");
        QTest::addColumn<bool>("appex");
        QTest::addColumn<QString>("error");
        const QStringList ids = {QStringLiteral("com.owncloud.desktopclient"), QStringLiteral("com.example.dev")};
        const QStringList locations = {QStringLiteral("Applications"), QStringLiteral("home Applications"), QStringLiteral("build dir"),
            QStringLiteral("translocated"), QStringLiteral("symlink in Applications to build dir"), QStringLiteral("sibling with the name prefix")};
        const QStringList errors = {QStringLiteral("none"), QStringLiteral("-2001"), QStringLiteral("-2014"), QStringLiteral("-2014 underlying"),
            QStringLiteral("-2002"), QStringLiteral("-2014 in another domain"), QStringLiteral("other")};
        for (const QString &id : ids) {
            for (const QString &location : locations) {
                for (const bool appex : {true, false}) {
                    for (const QString &error : errors) {
                        QTest::newRow(qPrintable(QStringLiteral("%1 | %2 | %3 | %4").arg(id.endsWith(QLatin1String("desktopclient")) ? QStringLiteral("stock") : QStringLiteral("dev"),
                                                  location, appex ? QStringLiteral("appex") : QStringLiteral("no appex"), error)))
                            << id << location << appex << error;
                    }
                }
            }
        }
    }

    /** Which commands run and how often addDomain is called, from the bundle id, where the app lies,
     * whether it has the extension, and how addDomain fails. The oracle is the host's documentation:
     * pluginkit -a once before the first addDomain, unless there is no extension or it is a stock-id
     * app that isn't installed; lsregister -f -R, pluginkit -a and one retry only for -2001/-2014
     * (also underlying) of the File Provider error domain, for an installed app with the extension.
     */
    void testHostRegistrationMatrix()
    {
        QFETCH(QString, bundleId);
        QFETCH(QString, location);
        QFETCH(bool, appex);
        QFETCH(QString, error);

        SystemFixture system;
        const QString root = system.bundleDir.path();
        const QString applications = root + QStringLiteral("/Applications");
        const QString home = root + QStringLiteral("/home/Applications");
        QDir().mkpath(applications);
        QDir().mkpath(home);
        const QString build = root + QStringLiteral("/build/App.app");

        QString bundle;
        bool installed = false;
        if (location == QLatin1String("Applications")) {
            bundle = applications + QStringLiteral("/App.app");
            installed = true;
        } else if (location == QLatin1String("home Applications")) {
            bundle = home + QStringLiteral("/App.app");
            installed = true;
        } else if (location == QLatin1String("build dir")) {
            bundle = build;
        } else if (location == QLatin1String("translocated")) {
            bundle = root + QStringLiteral("/AppTranslocation/0A1B2C3D/d/App.app");
        } else if (location == QLatin1String("symlink in Applications to build dir")) {
            makeBundle(build, bundleId, appex);
            bundle = applications + QStringLiteral("/App.app");
            QVERIFY(QFile::link(build, bundle));
        } else {
            QCOMPARE(location, QStringLiteral("sibling with the name prefix"));
            bundle = root + QStringLiteral("/Applications-extra/App.app");
        }
        if (!QFileInfo(bundle).exists()) {
            makeBundle(bundle, bundleId, appex);
        }

        const QString extension = bundle + QStringLiteral("/Contents/PlugIns/FileProviderExt.appex");
        QCOMPARE(QFileInfo(extension).isDir(), appex);
        NSError *failure = nil;
        bool notFound = false;
        if (error == QLatin1String("-2001")) {
            failure = fileProviderError(-2001);
            notFound = true;
        } else if (error == QLatin1String("-2014")) {
            failure = fileProviderError(-2014);
            notFound = true;
        } else if (error == QLatin1String("-2014 underlying")) {
            failure = [NSError errorWithDomain:@"SomeOtherDomain" code:1 userInfo:@{NSUnderlyingErrorKey : fileProviderError(-2014)}];
            notFound = true;
        } else if (error == QLatin1String("-2002")) {
            failure = fileProviderError(-2002);
        } else if (error == QLatin1String("-2014 in another domain")) {
            failure = [NSError errorWithDomain:NSCocoaErrorDomain code:-2014 userInfo:nil];
        } else if (error == QLatin1String("other")) {
            failure = [NSError errorWithDomain:@"SomeOtherDomain" code:42 userInfo:nil];
        }
        if (failure) {
            // only the first add fails: a retry succeeds
            [system.addErrors addObject:failure];
        }

        MacFileProviderHostSeam seam = system.seam();
        seam.appBundlePath = bundle;
        seam.applicationDirs = {applications, home};
        setMacFileProviderHostSeam(seam);
        MacFileProviderHost host(QStringLiteral("domain-uuid"), nullptr);

        const bool stock = bundleId == QLatin1String("com.owncloud.desktopclient");
        const bool registers = appex && !(stock && !installed);
        const bool repairs = appex && installed && notFound;
        QStringList expected;
        if (registers) {
            expected.append(QStringLiteral("/usr/bin/pluginkit -a ") + extension);
        }
        if (repairs) {
            expected.append(QStringLiteral("/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister -f -R ") + bundle);
            expected.append(QStringLiteral("/usr/bin/pluginkit -a ") + extension);
        }

        const QString result = addDomainAndWait(host, QStringLiteral("Name"));
        QCOMPARE(system.commands, expected);
        QCOMPARE(system.addedDomains.size(), repairs ? 2 : 1);
        // a failure stands unless the repair retried successfully
        QCOMPARE(result.isEmpty(), !failure || repairs);
        QTest::qWait(30);
        QCOMPARE(system.commands, expected);
        QCOMPARE(system.addedDomains.size(), repairs ? 2 : 1);
    }

    void testHostDestroyedDuringSharedRegistrationLeavesTheOtherAnswered_data()
    {
        QTest::addColumn<bool>("destroyFirst");
        QTest::addColumn<bool>("duringRepair");
        QTest::newRow("registration, the starter goes") << true << false;
        QTest::newRow("registration, the waiter goes") << false << false;
        QTest::newRow("repair, the starter goes") << true << true;
        QTest::newRow("repair, the waiter goes") << false << true;
    }

    /// Two accounts add at once and share one run of the commands; one is destroyed meanwhile: it adds nothing and
    /// is answered once with an error, the other still gets its own answer and its domain.
    void testHostDestroyedDuringSharedRegistrationLeavesTheOtherAnswered()
    {
        QFETCH(bool, destroyFirst);
        QFETCH(bool, duringRepair);

        SystemFixture system;
        if (duringRepair) {
            [system.addErrors addObject:fileProviderError(NSFileProviderErrorProviderNotFound)];
            [system.addErrors addObject:fileProviderError(NSFileProviderErrorProviderNotFound)];
        }
        system.holdCommands = true;
        setMacFileProviderHostSeam(system.seam());
        auto first = std::make_unique<MacFileProviderHost>(QStringLiteral("domain-one"), nullptr);
        auto second = std::make_unique<MacFileProviderHost>(QStringLiteral("domain-two"), nullptr);
        QStringList firstErrors;
        QStringList secondErrors;
        first->addDomain(QStringLiteral("One"), [&](const QString &error) { firstErrors.append(error); });
        second->addDomain(QStringLiteral("Two"), [&](const QString &error) { secondErrors.append(error); });
        // one registration for both
        QCOMPARE(system.commands, QStringList{system.pluginkit()});

        if (duringRepair) {
            system.finishCommands();
            QTRY_COMPARE(system.heldCommands.size(), size_t(1));
            QCOMPARE(system.commands, (QStringList{system.pluginkit(), system.lsregister()}));
            QCOMPARE(system.addedDomains.size(), 2);
            // both failures have arrived (the second one's repair joins the held one)
            QTest::qWait(100);
            QCOMPARE(system.heldCommands.size(), size_t(1));
        }
        auto &gone = destroyFirst ? first : second;
        auto &stays = destroyFirst ? second : first;
        const QString goneId = destroyFirst ? QStringLiteral("domain-one") : QStringLiteral("domain-two");
        const QString staysId = destroyFirst ? QStringLiteral("domain-two") : QStringLiteral("domain-one");
        auto &goneErrors = destroyFirst ? firstErrors : secondErrors;
        auto &staysErrors = destroyFirst ? secondErrors : firstErrors;
        gone.reset();
        QVERIFY(stays);
        system.finishCommands();

        QTRY_COMPARE(staysErrors.size(), 1);
        QCOMPARE(staysErrors, QStringList{QString()});
        QCOMPARE(goneErrors.size(), 1);
        QVERIFY(!goneErrors.first().isEmpty());
        QTest::qWait(100);
        QCOMPARE(staysErrors.size(), 1);
        QCOMPARE(goneErrors.size(), 1);
        if (duringRepair) {
            // the two adds, then the retry of the one that is still there
            QCOMPARE(system.addedDomains.size(), 3);
            QCOMPARE(system.addedDomains.last(), staysId);
            QCOMPARE(system.commands, (QStringList{system.pluginkit(), system.lsregister(), system.pluginkit()}));
        } else {
            QCOMPARE(system.addedDomains, QStringList{staysId});
            QCOMPARE(system.commands, QStringList{system.pluginkit()});
        }
        QVERIFY(!system.addedDomains.mid(duringRepair ? 2 : 0).contains(goneId));
    }

    /** A reading in flight when the host is destroyed neither crashes nor reaches a later host as a change:
     * the caller's completion is still answered, the destroyed host emits nothing more, and a newcomer starts
     * from its own silent baseline.
     */
    void testHostDestroyedWithReadingInFlightEmitsNothing()
    {
        SystemFixture system;
        setMacFileProviderHostSeam(system.seam());
        auto host = std::make_unique<MacFileProviderHost>(QStringLiteral("domain-uuid"), nullptr);
        QCOMPARE(addDomainAndWait(*host, QStringLiteral("Name")), QString());
        QTRY_COMPARE(system.reads->load(), 1);
        QTest::qWait(100);
        auto emitted = std::make_shared<int>(0);
        connect(host.get(), &FileProviderHost::domainUserEnabledChanged, this, [emitted] { ++*emitted; });

        // a notification-driven reading and a caller's, both seeing "off" and both held
        system.holdReads = true;
        system.userEnabled->store(false);
        postDomainDidChange();
        QTRY_COMPARE(system.heldReads.size(), size_t(1));
        int completions = 0;
        bool enabled = true;
        host->domainUserEnabled([&](const QString &, bool value) {
            ++completions;
            enabled = value;
        });
        QCOMPARE(system.heldReads.size(), size_t(2));

        host.reset();
        system.releaseReading(0);
        system.releaseReading(1);
        QTRY_COMPARE(completions, 1);
        QVERIFY(!enabled);
        QTest::qWait(100);
        QCOMPARE(*emitted, 0);
        QCOMPARE(completions, 1);

        // the next host's first reading is a baseline, not a change
        system.holdReads = false;
        MacFileProviderHost next(QStringLiteral("domain-uuid"), nullptr);
        QSignalSpy changed(&next, &FileProviderHost::domainUserEnabledChanged);
        QCOMPARE(addDomainAndWait(next, QStringLiteral("Name")), QString());
        QTest::qWait(100);
        QCOMPARE(changed.count(), 0);
    }

    /** postToMainThread() from GCD threads while the application is destroyed, in a child process (it
     * destroys its application many times): no crash, and a post after the destructor is dropped on the spot.
     */
    void testPostToMainThreadRacesApplicationDestruction()
    {
        long posted = 0;
        long delivered = 0;
        long dropped = 0;
        long late = 0;
        constexpr int runs = 24;
        for (int run = 0; run < runs; ++run) {
            QProcess child;
            QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
            // the child lets the posts through for 0 to 3 ms before it destroys its application
            environment.insert(QString::fromLatin1(postRaceChildEnv), QString::number(1 + run % 4));
            child.setProcessEnvironment(environment);
            child.start(QCoreApplication::applicationFilePath(), {});
            QVERIFY(child.waitForFinished(60000));
            const QByteArray output = child.readAllStandardOutput();
            QVERIFY2(child.exitStatus() == QProcess::NormalExit, child.readAllStandardError().right(2000).constData());
            QCOMPARE(child.exitCode(), 0);
            const QRegularExpression counts(QStringLiteral(
                "POSTRACE posted=(\\d+) delivered=(\\d+) dropped=(\\d+) late=(\\d+) lateKept=(\\d+) lateDelivered=(\\d+)"));
            const auto match = counts.match(QString::fromUtf8(output));
            QVERIFY2(match.hasMatch(), output.right(2000).constData());
            posted += match.captured(1).toLong();
            delivered += match.captured(2).toLong();
            dropped += match.captured(3).toLong();
            late += match.captured(4).toLong();
            // a post after the destructor returned is gone before postToMainThread() returns, and never runs
            QCOMPARE(match.captured(5).toLong(), 0L);
            QCOMPARE(match.captured(6).toLong(), 0L);
        }
        qInfo() << "posted" << posted << "delivered" << delivered << "dropped" << dropped << "late" << late;
        // both outcomes happen: posts before the destruction are delivered, posts after are dropped
        QVERIFY(delivered > 0);
        QVERIFY(late > 0);
        QVERIFY(dropped >= late);
        // nothing is invented
        QVERIFY(delivered + dropped <= posted);
    }

    void testFactoryWithoutTestRoot()
    {
        qunsetenv(testRootEnv);
        // constructing the real host touches no system API
        std::unique_ptr<FileProviderHost> host(createFileProviderHost(QStringLiteral("domain-uuid"), nullptr));
        QVERIFY(qobject_cast<MacFileProviderHost *>(host.get()));
    }
};

QTEST_GUILESS_MAIN(TestXpcAdapter)
#include "testxpcadapter.moc"
