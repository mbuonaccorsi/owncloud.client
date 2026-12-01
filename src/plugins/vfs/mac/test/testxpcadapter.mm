// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

/*
 * The XPC adapter over a real, in-process NSXPCConnection: the "extension"
 * holds an anonymous NSXPCListener, the "app" dials its endpoint and exports an
 * OCFPBackendAdapter, as MacFileProviderHost does with the connection from the
 * extension's service. No NSFileProviderManager is involved.
 */

#import "xpcbackendadapter_mac.h"

#import <FileProvider/FileProvider.h>

#include "backendservice.h"
#include "fileproviderhost_loopback.h"
#include "fileproviderhost_mac.h"
#include "fptypes.h"

#include <QScopeGuard>
#include <QTemporaryDir>
#include <QThread>
#include <QtTest>

#include <atomic>
#include <fcntl.h>
#include <memory>
#include <unistd.h>

using namespace OCC::FileProvider;

namespace {

const char testRootEnv[] = "OWNCLOUD_FILEPROVIDER_TEST_ROOT";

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
@end

@implementation TestExtension

- (BOOL)listener:(NSXPCListener *)listener shouldAcceptNewConnection:(NSXPCConnection *)connection
{
    Q_UNUSED(listener);
    connection.remoteObjectInterface = OCC::FileProvider::Xpc::backendInterface();
    connection.exportedInterface = OCC::FileProvider::Xpc::extensionInterface();
    connection.exportedObject = self;
    [connection resume];
    self.accepted = connection;
    return YES;
}

- (void)transferProgressForTransferId:(NSString *)transferId completed:(int64_t)completed total:(int64_t)total
{
    Q_UNUSED(transferId);
    Q_UNUSED(completed);
    Q_UNUSED(total);
}

- (void)terminateWithReason:(NSString *)reason
{
    Q_UNUSED(reason);
}

- (void)pingWithReply:(void (^)(void))reply
{
    self.pings = self.pings + 1;
    reply();
}

@end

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
        _appConnection.exportedInterface = Xpc::backendInterface();
        _appConnection.exportedObject = _adapter;
        _appConnection.remoteObjectInterface = Xpc::extensionInterface();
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
        // replies held by a test may still reference the backend: drop them first
        _backend->held.clear();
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
            __block NSString *version = nil;
            [backend helloWithProtocolVersion:OCFP_PROTOCOL_VERSION
                             domainIdentifier:@"domain"
                                        reply:^(BOOL replyOk, NSString *appVersion, NSError *error) {
                                            ok = replyOk && !error;
                                            version = appVersion;
                                            *done = true;
                                        }];
            QTRY_VERIFY(done->load());
            QVERIFY(ok);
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
        // never an empty description
        QVERIFY(error.localizedDescription.length > 0);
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
        // the extension's own descriptor stays open
        QVERIFY(fcntl(destination.fileDescriptor, F_GETFD) != -1);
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
