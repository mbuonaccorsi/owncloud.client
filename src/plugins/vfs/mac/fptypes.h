// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include "configfile.h"

#include <QByteArray>
#include <QFlags>
#include <QMetaType>
#include <QString>
#include <QUuid>

#include <optional>

/*
 * Plain C++/Qt mirrors of the wire types in
 * shell_integration/MacOSX/OwnCloudFileProvider/Shared/OCFileProviderKeys.h.
 * No Objective-C here: everything behind BackendService is testable without Cocoa.
 * xpcbackendadapter_mac.mm converts between the two and static_asserts the
 * mirrored constants against the Objective-C headers and the FileProvider SDK.
 * Items are built from the store in itemconversion.h only.
 */

namespace OCC::FileProvider {

/** Mirrors OCFPCapability, which is identical to the SDK's NSFileProviderItemCapabilities raw values.
 *
 * As in the SDK, AllowsAddingSubItems aliases AllowsWriting and AllowsContentEnumerating
 * aliases AllowsReading. AllowsTrashing and AllowsExcludingFromSync are declared but never set.
 * Spell the flags type FileProvider::Capabilities where OCC is used: OCC::Capabilities is the server's.
 */
enum class Capability : quint32 {
    AllowsReading = 1 << 0,
    AllowsWriting = 1 << 1,
    AllowsReparenting = 1 << 2,
    AllowsRenaming = 1 << 3,
    AllowsTrashing = 1 << 4,
    AllowsDeleting = 1 << 5,
    AllowsEvicting = 1 << 6,
    AllowsExcludingFromSync = 1 << 7,
    AllowsAddingSubItems = AllowsWriting,
    AllowsContentEnumerating = AllowsReading,
};
Q_DECLARE_FLAGS(Capabilities, Capability)
Q_DECLARE_OPERATORS_FOR_FLAGS(Capabilities)

/** Mirrors OCFPContentPolicy, which is identical to the SDK's NSFileProviderContentPolicy raw values
 * (Inherited, DownloadLazily, DownloadLazilyAndEvictOnRemoteUpdate, DownloadEagerlyAndKeepDownloaded).
 */
enum class ContentPolicy {
    Inherited = 0,
    Lazy = 1,
    LazyEvictOnRemoteUpdate = 2,
    EagerKeep = 3,
};

/// An item as the extension sees it. Crosses the wire as a dictionary with the OCFPItem*Key keys.
struct Item
{
    QString id;
    QString parentId;
    /// The file name ("filename" on the wire).
    QString name;
    bool isDir = false;
    qint64 size = 0;
    /// Modification time, seconds since the epoch.
    qint64 mtime = 0;
    QByteArray contentVersion;
    QByteArray metadataVersion;
    Capabilities caps;
    bool shared = false;
    ContentPolicy policy = ContentPolicy::Inherited;
    bool pinned = false;

    friend bool operator==(const Item &a, const Item &b)
    {
        return a.id == b.id && a.parentId == b.parentId && a.name == b.name && a.isDir == b.isDir && a.size == b.size && a.mtime == b.mtime
            && a.contentVersion == b.contentVersion && a.metadataVersion == b.metadataVersion && a.caps == b.caps && a.shared == b.shared
            && a.policy == b.policy && a.pinned == b.pinned;
    }
    friend bool operator!=(const Item &a, const Item &b) { return !(a == b); }
};

/// An item version: the base version of a modify or delete ("baseVersion" dictionary on the wire).
struct ItemVersion
{
    QByteArray contentVersion;
    QByteArray metadataVersion;

    friend bool operator==(const ItemVersion &a, const ItemVersion &b)
    {
        return a.contentVersion == b.contentVersion && a.metadataVersion == b.metadataVersion;
    }
    friend bool operator!=(const ItemVersion &a, const ItemVersion &b) { return !(a == b); }
};

/// Mirrors OCFPErrorCode; None (0) means success.
enum class ErrorCode {
    None = 0,
    NoSuchItem = 1,
    ServerUnreachable = 2,
    NotAuthenticated = 3,
    SyncAnchorExpired = 4,
    PageExpired = 5,
    FilenameCollision = 6,
    InsufficientQuota = 7,
    CannotSynchronize = 8,
    ExcludedFromSync = 9,
    DeletionRejected = 10,
    VersionConflict = 11,
    NotPermitted = 12,
    Unsupported = 13,
    Cancelled = 14,
    DirectoryNotEmpty = 15,
};

/** An error, or success when code is None.
 *
 * item is the current item where the extension needs one to build its error
 * (FilenameCollision: the existing item; DeletionRejected: the current server item).
 * missingId names the item that does not exist, for NoSuchItem: the system deletes the item
 * it names, so it is the unknown or deleted new parent of a create or move, else the item of
 * the request. Empty: the extension picks (OCFileProviderKeys.h).
 * Crosses the wire as NSError(OCFPErrorDomain, code, {NSLocalizedDescriptionKey, OCFPErrorItemKey,
 * OCFPErrorMissingIdentifierKey}).
 */
struct Error
{
    ErrorCode code = ErrorCode::None;
    QString message;
    std::optional<Item> item;
    QString missingId = {};

    /// true when this is an error
    explicit operator bool() const { return code != ErrorCode::None; }
};

/// Raw value of NSFileProviderRootContainerItemIdentifier (OCFPRootContainerId).
inline QString rootContainerId()
{
    return QStringLiteral("NSFileProviderRootContainerItemIdentifier");
}

/// Raw value of NSFileProviderWorkingSetContainerItemIdentifier (OCFPWorkingSetContainerId).
inline QString workingSetId()
{
    return QStringLiteral("NSFileProviderWorkingSetContainerItemIdentifier");
}

/** The directory for an account's File Provider data: <ConfigFile::configPath()>fileprovider/<uuid without braces>/
 *
 * Ends with /. The only place the plugin builds this path. It holds items.db and the
 * folders' stub directories, <accountDataDir>/<folderId>/ (FolderMan repeats that formula; tests pin it).
 */
inline QString accountDataDir(const QUuid &accountUuid)
{
    return ConfigFile::configPath() + QStringLiteral("fileprovider/") + accountUuid.toString(QUuid::WithoutBraces) + QLatin1Char('/');
}

/** The page token of enumerateItems: "<storeUuid>|<startSeq>|<lastId>".
 *
 * startSeq is ItemStore::currentSeq() when the first page was served; lastId is
 * the id of the last item of the previous page (keyset paging, ItemStore::children()
 * and workingSet()). lastId is last, so it may contain any character.
 */
inline QByteArray encodePageToken(const QByteArray &storeUuid, qint64 startSeq, const QString &lastId)
{
    return storeUuid + '|' + QByteArray::number(startSeq) + '|' + lastId.toUtf8();
}

/** Splits a page token from encodePageToken().
 *
 * false when malformed; the caller replies ErrorCode::PageExpired then, and also
 * when storeUuid is not the store's.
 */
inline bool decodePageToken(const QByteArray &token, QByteArray *storeUuid, qint64 *startSeq, QString *lastId)
{
    const auto first = token.indexOf('|');
    if (first <= 0) {
        return false;
    }
    const auto second = token.indexOf('|', first + 1);
    if (second < 0) {
        return false;
    }
    bool ok = false;
    const qint64 seq = token.mid(first + 1, second - first - 1).toLongLong(&ok);
    if (!ok || seq < 0) {
        return false;
    }
    *storeUuid = token.left(first);
    *startSeq = seq;
    *lastId = QString::fromUtf8(token.mid(second + 1));
    return true;
}

/// Mirrors OCFP_ACTION_PIN_IDENTIFIER and OCFP_ACTION_UNPIN_IDENTIFIER, the Finder actions' identifiers.
namespace ActionId {
    constexpr char Pin[] = "com.owncloud.fileprovider.action.pin";
    constexpr char Unpin[] = "com.owncloud.fileprovider.action.unpin";
}

/// Mirrors NSFileProviderItemFields (raw NSUInteger on the wire).
namespace ItemField {
    constexpr quint64 Contents = 1ull << 0;
    constexpr quint64 Filename = 1ull << 1;
    constexpr quint64 ParentItemIdentifier = 1ull << 2;
    constexpr quint64 LastUsedDate = 1ull << 3;
    constexpr quint64 TagData = 1ull << 4;
    constexpr quint64 FavoriteRank = 1ull << 5;
    constexpr quint64 CreationDate = 1ull << 6;
    constexpr quint64 ContentModificationDate = 1ull << 7;
    constexpr quint64 FileSystemFlags = 1ull << 8;
    constexpr quint64 ExtendedAttributes = 1ull << 9;
    constexpr quint64 TypeAndCreator = 1ull << 10;
}

/// Mirrors NSFileProviderCreateItemOptions.
namespace CreateOption {
    constexpr quint64 MayAlreadyExist = 1ull << 0;
    constexpr quint64 DeletionConflicted = 1ull << 1;
}

/// Mirrors NSFileProviderModifyItemOptions.
namespace ModifyOption {
    constexpr quint64 MayAlreadyExist = 1ull << 0;
    constexpr quint64 FailOnConflict = 1ull << 1;
    constexpr quint64 IsImmediateUploadRequestByPresentingApplication = 1ull << 2;
}

/// Mirrors NSFileProviderDeleteItemOptions.
namespace DeleteOption {
    constexpr quint64 Recursive = 1ull << 0;
}

} // namespace OCC::FileProvider

Q_DECLARE_METATYPE(OCC::FileProvider::Item)
Q_DECLARE_METATYPE(OCC::FileProvider::Error)
