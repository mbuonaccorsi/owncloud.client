// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#import "xpcbackendadapter_mac.h"

#import <FileProvider/FileProvider.h>

#include <QCoreApplication>
#include <QLoggingCategory>

#include <atomic>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

using namespace OCC::FileProvider;

Q_LOGGING_CATEGORY(lcXpcAdapter, "plugins.vfs.mac.xpc", QtInfoMsg)

#pragma mark - Mirrored constants

// fptypes.h and OCFileProviderKeys.h mirror the SDK; both operands are cast to an integer type to avoid -Wenum-compare.
#define OCFP_ASSERT_SAME(a, b) static_assert(static_cast<qint64>(a) == static_cast<qint64>(b), #a " != " #b)

#pragma clang diagnostic push
// AllowsEvicting is deprecated, ModifyItemFailOnConflict and IsImmediateUpload... are newer than the deployment target: only their values are used
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#pragma clang diagnostic ignored "-Wunguarded-availability"
#pragma clang diagnostic ignored "-Wunguarded-availability-new"

OCFP_ASSERT_SAME(Capability::AllowsReading, OCFPCapabilityAllowsReading);
OCFP_ASSERT_SAME(Capability::AllowsWriting, OCFPCapabilityAllowsWriting);
OCFP_ASSERT_SAME(Capability::AllowsReparenting, OCFPCapabilityAllowsReparenting);
OCFP_ASSERT_SAME(Capability::AllowsRenaming, OCFPCapabilityAllowsRenaming);
OCFP_ASSERT_SAME(Capability::AllowsTrashing, OCFPCapabilityAllowsTrashing);
OCFP_ASSERT_SAME(Capability::AllowsDeleting, OCFPCapabilityAllowsDeleting);
OCFP_ASSERT_SAME(Capability::AllowsEvicting, OCFPCapabilityAllowsEvicting);
OCFP_ASSERT_SAME(Capability::AllowsExcludingFromSync, OCFPCapabilityAllowsExcludingFromSync);
OCFP_ASSERT_SAME(Capability::AllowsAddingSubItems, OCFPCapabilityAllowsAddingSubItems);
OCFP_ASSERT_SAME(Capability::AllowsContentEnumerating, OCFPCapabilityAllowsContentEnumerating);

OCFP_ASSERT_SAME(OCFPCapabilityAllowsReading, NSFileProviderItemCapabilitiesAllowsReading);
OCFP_ASSERT_SAME(OCFPCapabilityAllowsWriting, NSFileProviderItemCapabilitiesAllowsWriting);
OCFP_ASSERT_SAME(OCFPCapabilityAllowsReparenting, NSFileProviderItemCapabilitiesAllowsReparenting);
OCFP_ASSERT_SAME(OCFPCapabilityAllowsRenaming, NSFileProviderItemCapabilitiesAllowsRenaming);
OCFP_ASSERT_SAME(OCFPCapabilityAllowsTrashing, NSFileProviderItemCapabilitiesAllowsTrashing);
OCFP_ASSERT_SAME(OCFPCapabilityAllowsDeleting, NSFileProviderItemCapabilitiesAllowsDeleting);
OCFP_ASSERT_SAME(OCFPCapabilityAllowsEvicting, NSFileProviderItemCapabilitiesAllowsEvicting);
OCFP_ASSERT_SAME(OCFPCapabilityAllowsExcludingFromSync, NSFileProviderItemCapabilitiesAllowsExcludingFromSync);
OCFP_ASSERT_SAME(OCFPCapabilityAllowsAddingSubItems, NSFileProviderItemCapabilitiesAllowsAddingSubItems);
OCFP_ASSERT_SAME(OCFPCapabilityAllowsContentEnumerating, NSFileProviderItemCapabilitiesAllowsContentEnumerating);

OCFP_ASSERT_SAME(ContentPolicy::Inherited, OCFPContentPolicyInherited);
OCFP_ASSERT_SAME(ContentPolicy::Lazy, OCFPContentPolicyLazy);
OCFP_ASSERT_SAME(ContentPolicy::LazyEvictOnRemoteUpdate, OCFPContentPolicyLazyEvictOnRemoteUpdate);
OCFP_ASSERT_SAME(ContentPolicy::EagerKeep, OCFPContentPolicyEagerKeep);

OCFP_ASSERT_SAME(OCFPContentPolicyInherited, NSFileProviderContentPolicyInherited);
OCFP_ASSERT_SAME(OCFPContentPolicyLazy, NSFileProviderContentPolicyDownloadLazily);
OCFP_ASSERT_SAME(OCFPContentPolicyLazyEvictOnRemoteUpdate, NSFileProviderContentPolicyDownloadLazilyAndEvictOnRemoteUpdate);
OCFP_ASSERT_SAME(OCFPContentPolicyEagerKeep, NSFileProviderContentPolicyDownloadEagerlyAndKeepDownloaded);

OCFP_ASSERT_SAME(ErrorCode::NoSuchItem, OCFPErrorCodeNoSuchItem);
OCFP_ASSERT_SAME(ErrorCode::ServerUnreachable, OCFPErrorCodeServerUnreachable);
OCFP_ASSERT_SAME(ErrorCode::NotAuthenticated, OCFPErrorCodeNotAuthenticated);
OCFP_ASSERT_SAME(ErrorCode::SyncAnchorExpired, OCFPErrorCodeSyncAnchorExpired);
OCFP_ASSERT_SAME(ErrorCode::PageExpired, OCFPErrorCodePageExpired);
OCFP_ASSERT_SAME(ErrorCode::FilenameCollision, OCFPErrorCodeFilenameCollision);
OCFP_ASSERT_SAME(ErrorCode::InsufficientQuota, OCFPErrorCodeInsufficientQuota);
OCFP_ASSERT_SAME(ErrorCode::CannotSynchronize, OCFPErrorCodeCannotSynchronize);
OCFP_ASSERT_SAME(ErrorCode::ExcludedFromSync, OCFPErrorCodeExcludedFromSync);
OCFP_ASSERT_SAME(ErrorCode::DeletionRejected, OCFPErrorCodeDeletionRejected);
OCFP_ASSERT_SAME(ErrorCode::VersionConflict, OCFPErrorCodeVersionConflict);
OCFP_ASSERT_SAME(ErrorCode::NotPermitted, OCFPErrorCodeNotPermitted);
OCFP_ASSERT_SAME(ErrorCode::Unsupported, OCFPErrorCodeUnsupported);
OCFP_ASSERT_SAME(ErrorCode::Cancelled, OCFPErrorCodeCancelled);
OCFP_ASSERT_SAME(ErrorCode::DirectoryNotEmpty, OCFPErrorCodeDirectoryNotEmpty);

OCFP_ASSERT_SAME(ItemField::Contents, NSFileProviderItemContents);
OCFP_ASSERT_SAME(ItemField::Filename, NSFileProviderItemFilename);
OCFP_ASSERT_SAME(ItemField::ParentItemIdentifier, NSFileProviderItemParentItemIdentifier);
OCFP_ASSERT_SAME(ItemField::LastUsedDate, NSFileProviderItemLastUsedDate);
OCFP_ASSERT_SAME(ItemField::TagData, NSFileProviderItemTagData);
OCFP_ASSERT_SAME(ItemField::FavoriteRank, NSFileProviderItemFavoriteRank);
OCFP_ASSERT_SAME(ItemField::CreationDate, NSFileProviderItemCreationDate);
OCFP_ASSERT_SAME(ItemField::ContentModificationDate, NSFileProviderItemContentModificationDate);
OCFP_ASSERT_SAME(ItemField::FileSystemFlags, NSFileProviderItemFileSystemFlags);
OCFP_ASSERT_SAME(ItemField::ExtendedAttributes, NSFileProviderItemExtendedAttributes);
OCFP_ASSERT_SAME(ItemField::TypeAndCreator, NSFileProviderItemTypeAndCreator);

OCFP_ASSERT_SAME(CreateOption::MayAlreadyExist, NSFileProviderCreateItemMayAlreadyExist);
OCFP_ASSERT_SAME(CreateOption::DeletionConflicted, NSFileProviderCreateItemDeletionConflicted);
OCFP_ASSERT_SAME(ModifyOption::MayAlreadyExist, NSFileProviderModifyItemMayAlreadyExist);
OCFP_ASSERT_SAME(ModifyOption::FailOnConflict, NSFileProviderModifyItemFailOnConflict);
OCFP_ASSERT_SAME(ModifyOption::IsImmediateUploadRequestByPresentingApplication, NSFileProviderModifyItemIsImmediateUploadRequestByPresentingApplication);
OCFP_ASSERT_SAME(DeleteOption::Recursive, NSFileProviderDeleteItemRecursive);

#pragma clang diagnostic pop

#undef OCFP_ASSERT_SAME

#pragma mark - Conversion

namespace {

constexpr quint32 allCapabilities = 0xFF;

id typedValue(NSDictionary *dict, NSString *key, Class cls)
{
    id value = dict[key];
    return [value isKindOfClass:cls] ? value : nil;
}

QString stringValue(NSDictionary *dict, NSString *key)
{
    NSString *value = typedValue(dict, key, [NSString class]);
    return value ? QString::fromNSString(value) : QString();
}

QByteArray dataValue(NSDictionary *dict, NSString *key)
{
    NSData *value = typedValue(dict, key, [NSData class]);
    return value ? QByteArray::fromNSData(value) : QByteArray();
}

NSNumber *numberValue(NSDictionary *dict, NSString *key)
{
    return typedValue(dict, key, [NSNumber class]);
}

} // namespace

namespace OCC::FileProvider::Xpc {

NSDictionary *toDictionary(const Item &item)
{
    return @{
        OCFPItemIdKey : item.id.toNSString(),
        OCFPItemParentIdKey : item.parentId.toNSString(),
        OCFPItemFilenameKey : item.name.toNSString(),
        OCFPItemIsDirKey : @(item.isDir),
        OCFPItemSizeKey : @(static_cast<long long>(item.size)),
        OCFPItemMtimeKey : @(static_cast<long long>(item.mtime)),
        OCFPItemContentVersionKey : item.contentVersion.toNSData(),
        OCFPItemMetadataVersionKey : item.metadataVersion.toNSData(),
        OCFPItemCapabilitiesKey : @(static_cast<NSUInteger>(item.caps.toInt())),
        OCFPItemSharedKey : @(item.shared),
        OCFPItemContentPolicyKey : @(static_cast<NSInteger>(item.policy)),
        OCFPItemPinnedKey : @(item.pinned),
    };
}

std::optional<Item> itemFromDictionary(id object)
{
    if (![object isKindOfClass:[NSDictionary class]]) {
        return {};
    }
    NSDictionary *dict = object;

    Item item;
    item.id = stringValue(dict, OCFPItemIdKey);
    item.parentId = stringValue(dict, OCFPItemParentIdKey);
    item.name = stringValue(dict, OCFPItemFilenameKey);
    item.isDir = numberValue(dict, OCFPItemIsDirKey).boolValue;
    item.size = numberValue(dict, OCFPItemSizeKey).longLongValue;
    item.mtime = numberValue(dict, OCFPItemMtimeKey).longLongValue;
    item.contentVersion = dataValue(dict, OCFPItemContentVersionKey);
    item.metadataVersion = dataValue(dict, OCFPItemMetadataVersionKey);
    item.caps = FileProvider::Capabilities::fromInt(static_cast<quint32>(numberValue(dict, OCFPItemCapabilitiesKey).unsignedLongLongValue) & allCapabilities);
    item.shared = numberValue(dict, OCFPItemSharedKey).boolValue;
    const NSInteger policy = numberValue(dict, OCFPItemContentPolicyKey).integerValue;
    if (policy >= static_cast<NSInteger>(ContentPolicy::Inherited) && policy <= static_cast<NSInteger>(ContentPolicy::EagerKeep)) {
        item.policy = static_cast<ContentPolicy>(policy);
    }
    item.pinned = numberValue(dict, OCFPItemPinnedKey).boolValue;
    return item;
}

ItemVersion versionFromDictionary(id object)
{
    if (![object isKindOfClass:[NSDictionary class]]) {
        return {};
    }
    NSDictionary *dict = object;
    return {dataValue(dict, OCFPBaseVersionContentVersionKey), dataValue(dict, OCFPBaseVersionMetadataVersionKey)};
}

NSError *toNSError(const Error &error)
{
    if (!error) {
        return nil;
    }
    const QString message = error.message.isEmpty() ? QStringLiteral("File Provider error %1").arg(static_cast<int>(error.code)) : error.message;
    NSMutableDictionary *userInfo = [NSMutableDictionary dictionaryWithObject:message.toNSString() forKey:NSLocalizedDescriptionKey];
    if (error.item) {
        userInfo[OCFPErrorItemKey] = toDictionary(*error.item);
    }
    return [NSError errorWithDomain:OCFPErrorDomain code:static_cast<NSInteger>(error.code) userInfo:userInfo];
}

NSXPCInterface *backendInterface()
{
    NSXPCInterface *interface = [NSXPCInterface interfaceWithProtocol:@protocol(OCFPBackendProtocol)];

    NSSet *items = [NSSet setWithObjects:[NSArray class], [NSDictionary class], [NSString class], [NSNumber class], [NSData class], nil];
    NSSet *identifiers = [NSSet setWithObjects:[NSArray class], [NSString class], nil];

    [interface setClasses:items forSelector:@selector(enumerateItemsInContainer:page:reply:) argumentIndex:0 ofReply:YES];
    [interface setClasses:items forSelector:@selector(enumerateChangesInContainer:fromAnchor:limit:reply:) argumentIndex:0 ofReply:YES];
    [interface setClasses:identifiers forSelector:@selector(enumerateChangesInContainer:fromAnchor:limit:reply:) argumentIndex:1 ofReply:YES];
    [interface setClasses:identifiers forSelector:@selector(materializedItemsChanged:isLastBatch:reply:) argumentIndex:0 ofReply:NO];
    [interface setClasses:identifiers forSelector:@selector(performActionWithIdentifier:onItemsWithIdentifiers:reply:) argumentIndex:1 ofReply:NO];
    return interface;
}

NSXPCInterface *extensionInterface()
{
    return [NSXPCInterface interfaceWithProtocol:@protocol(OCFPExtensionProtocol)];
}

} // namespace OCC::FileProvider::Xpc

#pragma mark - Reply and descriptor ownership

namespace {

using namespace OCC::FileProvider::Xpc;

NSError *unreachableError(const QString &message)
{
    return toNSError({ErrorCode::ServerUnreachable, message, {}});
}

/** Owns an XPC reply until it is sent.
 *
 * Shared by the posted call and the backend's completion. claim() lets exactly
 * one caller send the reply; if nobody did when the last reference goes away
 * (a dropped call or completion), the reply is sent with ServerUnreachable.
 */
class PendingReply
{
public:
    PendingReply(const char *method, std::function<void(NSError *error)> fail)
        : _method(method)
        , _fail(std::move(fail))
    {
    }

    ~PendingReply()
    {
        if (!_answered.exchange(true)) {
            qCWarning(lcXpcAdapter) << _method << "was dropped unanswered";
            _fail(unreachableError(QStringLiteral("The request was dropped")));
        }
    }

    /// true for the first caller only: it must send the reply
    bool claim()
    {
        if (_answered.exchange(true)) {
            qCWarning(lcXpcAdapter) << _method << "was answered more than once";
            return false;
        }
        return true;
    }

    void fail(NSError *error)
    {
        if (claim()) {
            _fail(error);
        }
    }

private:
    const char *_method;
    std::function<void(NSError *error)> _fail;
    std::atomic<bool> _answered{false};
};

using Pending = std::shared_ptr<PendingReply>;

Pending pendingReply(const char *method, std::function<void(NSError *error)> fail)
{
    return std::make_shared<PendingReply>(method, std::move(fail));
}

/// A dup() of a file handle's descriptor, closed unless the backend takes it.
class Descriptor
{
public:
    explicit Descriptor(NSFileHandle *handle)
        : _fd(handle ? dup(handle.fileDescriptor) : -1)
        , _errno(handle && _fd < 0 ? errno : 0)
    {
    }

    ~Descriptor()
    {
        if (_fd >= 0) {
            close(_fd);
        }
    }

    Q_DISABLE_COPY_MOVE(Descriptor)

    /// The error when the handle could not be duplicated or is not a regular file with the wanted access; empty if fine or no handle.
    QString check(bool forWriting) const
    {
        if (_errno != 0) {
            return QStringLiteral("Could not duplicate the file handle: %1").arg(QString::fromLocal8Bit(strerror(_errno)));
        }
        if (_fd < 0) {
            return {};
        }
        struct stat info;
        if (fstat(_fd, &info) != 0 || !S_ISREG(info.st_mode)) {
            return QStringLiteral("The file handle is not a regular file");
        }
        const int access = fcntl(_fd, F_GETFL) & O_ACCMODE;
        const bool ok = forWriting ? (access == O_WRONLY || access == O_RDWR) : (access == O_RDONLY || access == O_RDWR);
        if (!ok) {
            return forWriting ? QStringLiteral("The file handle is not open for writing") : QStringLiteral("The file handle is not open for reading");
        }
        return {};
    }

    /// Hands the descriptor over (-1: none); the caller closes it.
    int take() { return std::exchange(_fd, -1); }

private:
    int _fd;
    int _errno;
};

using SharedDescriptor = std::shared_ptr<Descriptor>;

NSArray<NSDictionary *> *toArray(const QList<Item> &items)
{
    NSMutableArray<NSDictionary *> *array = [NSMutableArray arrayWithCapacity:static_cast<NSUInteger>(items.size())];
    for (const auto &item : items) {
        [array addObject:toDictionary(item)];
    }
    return array;
}

NSArray<NSString *> *toArray(const QStringList &strings)
{
    NSMutableArray<NSString *> *array = [NSMutableArray arrayWithCapacity:static_cast<NSUInteger>(strings.size())];
    for (const auto &string : strings) {
        [array addObject:string.toNSString()];
    }
    return array;
}

QStringList stringsFromArray(NSArray *array)
{
    QStringList strings;
    if ([array isKindOfClass:[NSArray class]]) {
        for (id object in array) {
            if ([object isKindOfClass:[NSString class]]) {
                strings.append(QString::fromNSString(object));
            }
        }
    }
    return strings;
}

/// Posts call to the Qt main thread. Without an application the call is dropped, and its pending reply answers ServerUnreachable.
void onMainThread(std::function<void()> call)
{
    if (auto *app = QCoreApplication::instance()) {
        QMetaObject::invokeMethod(app, std::move(call), Qt::QueuedConnection);
    }
}

} // namespace

#pragma mark - Adapter

@implementation OCFPBackendAdapter {
    // main thread only
    BackendService *_backend;
}

- (instancetype)initWithBackend:(BackendService *)backend
{
    if ((self = [super init])) {
        _backend = backend;
    }
    return self;
}

- (void)setBackend:(BackendService *)backend
{
    _backend = backend;
}

- (BackendService *)currentBackend
{
    return _backend;
}

/// Runs call with the backend on the main thread; without a backend, pending (if any) replies ServerUnreachable.
- (void)post:(std::function<void(BackendService *backend)>)call pending:(Pending)pending
{
    OCFPBackendAdapter *adapter = self;
    onMainThread([adapter, call = std::move(call), pending = std::move(pending)] {
        if (BackendService *backend = [adapter currentBackend]) {
            call(backend);
        } else if (pending) {
            pending->fail(unreachableError(QStringLiteral("The ownCloud client is not serving this domain")));
        }
    });
}

- (void)helloWithProtocolVersion:(NSInteger)protocolVersion
                domainIdentifier:(NSString *)domainIdentifier
                           reply:(void (^)(BOOL, NSInteger, NSString *, NSError *))reply
{
    // every reply names this build's protocol version: the extension decides which side is out of date
    auto pending = pendingReply("hello", [reply](NSError *error) { reply(NO, OCFP_PROTOCOL_VERSION, nil, error); });
    const QString domain = QString::fromNSString(domainIdentifier);
    [self post:[=](BackendService *backend) {
        backend->hello(protocolVersion, domain, [pending, reply](const Error &error, bool ok, const QString &appVersion) {
            if (pending->claim()) {
                reply(error ? NO : ok, OCFP_PROTOCOL_VERSION, error ? nil : appVersion.toNSString(), toNSError(error));
            }
        });
    } pending:pending];
}

- (void)itemForIdentifier:(NSString *)identifier reply:(void (^)(NSDictionary *, NSError *))reply
{
    auto pending = pendingReply("itemForIdentifier", [reply](NSError *error) { reply(nil, error); });
    const QString id = QString::fromNSString(identifier);
    [self post:[=](BackendService *backend) {
        backend->itemForIdentifier(id, [pending, reply](const Error &error, const Item &item) {
            if (pending->claim()) {
                reply(error ? nil : toDictionary(item), toNSError(error));
            }
        });
    } pending:pending];
}

- (void)enumerateItemsInContainer:(NSString *)containerIdentifier
                             page:(NSData *)page
                            reply:(void (^)(NSArray<NSDictionary *> *, NSData *, NSError *))reply
{
    auto pending = pendingReply("enumerateItems", [reply](NSError *error) { reply(nil, nil, error); });
    const QString container = QString::fromNSString(containerIdentifier);
    const QByteArray pageToken = page ? QByteArray::fromNSData(page) : QByteArray();
    [self post:[=](BackendService *backend) {
        backend->enumerateItems(container, pageToken, [pending, reply](const Error &error, const QList<Item> &items, const QByteArray &nextPage) {
            if (!pending->claim()) {
                return;
            }
            if (error) {
                reply(nil, nil, toNSError(error));
            } else {
                reply(toArray(items), nextPage.isEmpty() ? nil : nextPage.toNSData(), nil);
            }
        });
    } pending:pending];
}

- (void)currentSyncAnchorForContainer:(NSString *)containerIdentifier reply:(void (^)(NSData *, NSError *))reply
{
    auto pending = pendingReply("currentSyncAnchor", [reply](NSError *error) { reply(nil, error); });
    const QString container = QString::fromNSString(containerIdentifier);
    [self post:[=](BackendService *backend) {
        backend->currentSyncAnchor(container, [pending, reply](const Error &error, const QByteArray &anchor) {
            if (pending->claim()) {
                reply(error ? nil : anchor.toNSData(), toNSError(error));
            }
        });
    } pending:pending];
}

- (void)enumerateChangesInContainer:(NSString *)containerIdentifier
                         fromAnchor:(NSData *)anchor
                              limit:(NSInteger)limit
                              reply:(void (^)(NSArray<NSDictionary *> *, NSArray<NSString *> *, NSData *, BOOL, NSError *))reply
{
    auto pending = pendingReply("enumerateChanges", [reply](NSError *error) { reply(nil, nil, nil, NO, error); });
    const QString container = QString::fromNSString(containerIdentifier);
    const QByteArray fromAnchor = anchor ? QByteArray::fromNSData(anchor) : QByteArray();
    [self post:[=](BackendService *backend) {
        backend->enumerateChanges(container, fromAnchor, limit,
            [pending, reply](const Error &error, const QList<Item> &updated, const QStringList &deletedIds, const QByteArray &newAnchor, bool moreComing) {
                if (!pending->claim()) {
                    return;
                }
                if (error) {
                    reply(nil, nil, nil, NO, toNSError(error));
                } else {
                    reply(toArray(updated), toArray(deletedIds), newAnchor.toNSData(), moreComing, nil);
                }
            });
    } pending:pending];
}

- (void)fetchContentsForIdentifier:(NSString *)identifier
                  requestedVersion:(NSData *)requestedVersion
                       destination:(NSFileHandle *)destination
                        transferId:(NSString *)transferId
                             reply:(void (^)(NSDictionary *, NSError *))reply
{
    auto pending = pendingReply("fetchContents", [reply](NSError *error) { reply(nil, error); });
    // dup() now: the extension's handle may be closed as soon as this method returns
    auto fd = std::make_shared<Descriptor>(destination);
    const QString invalid = destination ? fd->check(true) : QStringLiteral("No destination file handle");
    if (!invalid.isEmpty()) {
        qCWarning(lcXpcAdapter) << "fetchContents rejected:" << invalid;
        pending->fail(toNSError({ErrorCode::NotPermitted, invalid, {}}));
        return;
    }
    const QString id = QString::fromNSString(identifier);
    const QByteArray version = requestedVersion ? QByteArray::fromNSData(requestedVersion) : QByteArray();
    const QString transfer = QString::fromNSString(transferId);
    [self post:[=](BackendService *backend) {
        backend->fetchContents(id, version, fd->take(), transfer, [pending, reply](const Error &error, const Item &item) {
            if (pending->claim()) {
                reply(error ? nil : toDictionary(item), toNSError(error));
            }
        });
    } pending:pending];
}

- (void)createItemFromTemplate:(NSDictionary *)itemTemplate
                        fields:(NSUInteger)fields
                      contents:(NSFileHandle *)contents
                       options:(NSUInteger)options
                    transferId:(NSString *)transferId
                         reply:(void (^)(NSDictionary *, NSUInteger, BOOL, NSError *))reply
{
    auto pending = pendingReply("createItem", [reply](NSError *error) { reply(nil, 0, NO, error); });
    auto fd = std::make_shared<Descriptor>(contents);
    const auto item = itemFromDictionary(itemTemplate);
    const QString invalid = !item ? QStringLiteral("The item template is not a dictionary") : fd->check(false);
    if (!invalid.isEmpty()) {
        qCWarning(lcXpcAdapter) << "createItem rejected:" << invalid;
        pending->fail(toNSError({ErrorCode::NotPermitted, invalid, {}}));
        return;
    }
    const QString transfer = QString::fromNSString(transferId);
    [self post:[=](BackendService *backend) {
        backend->createItem(*item, fields, fd->take(), options, transfer,
            [pending, reply](const Error &error, const Item &result, quint64 remainingFields, bool shouldFetchContent) {
                if (!pending->claim()) {
                    return;
                }
                if (error) {
                    reply(nil, 0, NO, toNSError(error));
                } else {
                    reply(toDictionary(result), static_cast<NSUInteger>(remainingFields), shouldFetchContent, nil);
                }
            });
    } pending:pending];
}

- (void)modifyItem:(NSDictionary *)itemDictionary
       baseVersion:(NSDictionary *)baseVersion
     changedFields:(NSUInteger)changedFields
          contents:(NSFileHandle *)contents
           options:(NSUInteger)options
        transferId:(NSString *)transferId
             reply:(void (^)(NSDictionary *, NSUInteger, BOOL, NSError *))reply
{
    auto pending = pendingReply("modifyItem", [reply](NSError *error) { reply(nil, 0, NO, error); });
    auto fd = std::make_shared<Descriptor>(contents);
    const auto item = itemFromDictionary(itemDictionary);
    const QString invalid = !item ? QStringLiteral("The item is not a dictionary") : fd->check(false);
    if (!invalid.isEmpty()) {
        qCWarning(lcXpcAdapter) << "modifyItem rejected:" << invalid;
        pending->fail(toNSError({ErrorCode::NotPermitted, invalid, {}}));
        return;
    }
    const ItemVersion version = versionFromDictionary(baseVersion);
    const QString transfer = QString::fromNSString(transferId);
    [self post:[=](BackendService *backend) {
        backend->modifyItem(*item, version, changedFields, fd->take(), options, transfer,
            [pending, reply](const Error &error, const Item &result, quint64 remainingFields, bool shouldFetchContent) {
                if (!pending->claim()) {
                    return;
                }
                if (error) {
                    reply(nil, 0, NO, toNSError(error));
                } else {
                    reply(toDictionary(result), static_cast<NSUInteger>(remainingFields), shouldFetchContent, nil);
                }
            });
    } pending:pending];
}

- (void)deleteItemWithIdentifier:(NSString *)identifier
                     baseVersion:(NSDictionary *)baseVersion
                         options:(NSUInteger)options
                           reply:(void (^)(NSError *))reply
{
    auto pending = pendingReply("deleteItem", [reply](NSError *error) { reply(error); });
    const QString id = QString::fromNSString(identifier);
    const ItemVersion version = versionFromDictionary(baseVersion);
    [self post:[=](BackendService *backend) {
        backend->deleteItem(id, version, options, [pending, reply](const Error &error) {
            if (pending->claim()) {
                reply(toNSError(error));
            }
        });
    } pending:pending];
}

- (void)cancelTransfer:(NSString *)transferId
{
    const QString transfer = QString::fromNSString(transferId);
    [self post:[transfer](BackendService *backend) { backend->cancelTransfer(transfer); } pending:nullptr];
}

- (void)materializedItemsChanged:(NSArray<NSString *> *)identifiers isLastBatch:(BOOL)isLastBatch reply:(void (^)(void))reply
{
    auto pending = pendingReply("materializedItemsChanged", [reply](NSError *) { reply(); });
    const QStringList ids = stringsFromArray(identifiers);
    const bool last = isLastBatch;
    [self post:[=](BackendService *backend) {
        backend->materializedItemsChanged(ids, last, [pending, reply] {
            if (pending->claim()) {
                reply();
            }
        });
    } pending:pending];
}

- (void)performActionWithIdentifier:(NSString *)actionIdentifier
             onItemsWithIdentifiers:(NSArray<NSString *> *)itemIdentifiers
                              reply:(void (^)(NSError *))reply
{
    auto pending = pendingReply("performAction", [reply](NSError *error) { reply(error); });
    const QString action = QString::fromNSString(actionIdentifier);
    const QStringList ids = stringsFromArray(itemIdentifiers);
    [self post:[=](BackendService *backend) {
        backend->performAction(action, ids, [pending, reply](const Error &error) {
            if (pending->claim()) {
                reply(toNSError(error));
            }
        });
    } pending:pending];
}

@end
