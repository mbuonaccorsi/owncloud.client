// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include <QByteArray>
#include <QFlags>
#include <QString>

#include <optional>

/*
 * Plain C++/Qt mirrors of the wire types in
 * shell_integration/MacOSX/OwnCloudFileProvider/Shared/OCFileProviderKeys.h.
 * No Objective-C here: everything behind BackendService is testable without Cocoa.
 * xpcbackendadapter_mac.mm converts between the two and static_asserts the
 * mirrored constants against the Objective-C headers and the FileProvider SDK.
 */

namespace OCC::FileProvider {

/// Mirrors OCFPCapability.
enum class Capability : quint32 {
    Read = 1 << 0,
    Write = 1 << 1,
    Rename = 1 << 2,
    Reparent = 1 << 3,
    Delete = 1 << 4,
    AddSubItems = 1 << 5,
    Enumerate = 1 << 6,
    Evict = 1 << 7,
};
Q_DECLARE_FLAGS(Capabilities, Capability)
Q_DECLARE_OPERATORS_FOR_FLAGS(Capabilities)

/// Mirrors OCFPContentPolicy.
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

/// The base version of a modify or delete ("baseVersion" dictionary on the wire).
struct ItemVersion
{
    QByteArray contentVersion;
    QByteArray metadataVersion;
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
 * Crosses the wire as NSError(OCFPErrorDomain, code, {OCFPErrorItemKey, NSLocalizedDescriptionKey}).
 */
struct Error
{
    ErrorCode code = ErrorCode::None;
    QString message;
    std::optional<Item> item;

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
