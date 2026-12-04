// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include "fptypes.h"

#include <QByteArray>
#include <QList>
#include <QString>
#include <QStringList>

#include <functional>

namespace OCC::FileProvider {

/** The seam between the XPC transport and everything behind it.
 *
 * One pure virtual per OCFPBackendProtocol method
 * (shell_integration/MacOSX/OwnCloudFileProvider/Shared/OCFileProviderProtocol.h),
 * in plain C++/Qt types. xpcbackendadapter_mac.mm calls it on behalf of the
 * extension; tests call it directly. DomainController implements it for the
 * domain and routes to one SpaceService per Space (routing: see spaceservice.h).
 *
 * Threading: all methods are called on the main (GUI) thread only; the XPC
 * adapter is the only place that hops threads.
 *
 * Rules for every method with a completion:
 * - The completion is the last argument. The callee invokes it exactly once,
 *   on the main thread, also on error and on cancellation. It may invoke it
 *   synchronously, before the method returns.
 * - On error the other completion arguments are default-constructed.
 *
 * File descriptors (int fd):
 * - The callee owns the descriptor and must close it exactly once, on every
 *   path, success or error, at the latest when it invokes the completion.
 * - The adapter passes a dup() of the descriptor of the extension's
 *   NSFileHandle; the extension keeps and closes its own.
 * - -1 means "no contents" (directories, or when the Contents field is not set).
 *
 * Pages and anchors are opaque QByteArrays produced by the backend:
 * - An empty page asks for the first page; an empty next page means the last page was delivered.
 * - A page token is encodePageToken(storeUuid, startSeq, lastId) (fptypes.h); a token
 *   that decodePageToken() rejects, or with a foreign store uuid, fails with PageExpired.
 *   Pages are keyset pages on id (ItemStore::children() / workingSet() after lastId).
 * - startSeq is ItemStore::currentSeq() when the first page is served. When serving
 *   the last page, if currentSeq() != startSeq, the server of that page calls
 *   host->signalEnumerator(workingSetId()). Rows deleted mid-enumeration are absent
 *   and reported by the change feed.
 * - currentSyncAnchor() returns the store's anchor for every container.
 * - enumerateChanges(workingSetId()) is served from the store; enumerateChanges
 *   for any other container replies SyncAnchorExpired.
 *
 * createItem / modifyItem:
 * - Field and option arguments are the raw NSFileProviderItemFields / *Options
 *   values, see the ItemField / CreateOption / ModifyOption / DeleteOption
 *   constants in fptypes.h.
 * - remainingFields is always 0. The backend accepts and discards lastUsedDate,
 *   tagData, favoriteRank, creationDate, fileSystemFlags, extendedAttributes and
 *   typeAndCreator; contentModificationDate alone is stored in mtime without a
 *   server call.
 * - shouldFetchContent is false except when a 412 conflict reply returns the
 *   server's item (plan §4.7 row 1), or when the post-upload depth-0 PROPFIND
 *   etag differs from the PUT's returned etag (ruling 13); an upload that returned
 *   no etag (TUS on oCIS) compares the checksum it sent instead, and replies
 *   shouldFetchContent when that can't be compared.
 */
class BackendService
{
public:
    using HelloCompletion = std::function<void(const Error &error, bool ok, const QString &appVersion)>;
    using ItemCompletion = std::function<void(const Error &error, const Item &item)>;
    using EnumerateItemsCompletion = std::function<void(const Error &error, const QList<Item> &items, const QByteArray &nextPage)>;
    using AnchorCompletion = std::function<void(const Error &error, const QByteArray &anchor)>;
    using EnumerateChangesCompletion = std::function<void(
        const Error &error, const QList<Item> &updated, const QStringList &deletedIds, const QByteArray &newAnchor, bool moreComing)>;
    /// For createItem and modifyItem: the resulting item, the fields not applied (always 0), and whether the system should re-fetch the contents.
    using WriteCompletion = std::function<void(const Error &error, const Item &item, quint64 remainingFields, bool shouldFetchContent)>;
    using ErrorCompletion = std::function<void(const Error &error)>;
    using DoneCompletion = std::function<void()>;

    virtual ~BackendService() = default;

    /// Handshake. ok is false when protocolVersion doesn't match OCFP_PROTOCOL_VERSION.
    virtual void hello(qint64 protocolVersion, const QString &domainIdentifier, HelloCompletion completion) = 0;

    /// item(for:)
    virtual void itemForIdentifier(const QString &id, ItemCompletion completion) = 0;

    /// One page of a container's children, or of the working set (workingSetId()).
    virtual void enumerateItems(const QString &containerId, const QByteArray &page, EnumerateItemsCompletion completion) = 0;

    /// The store's current anchor, whatever the container.
    virtual void currentSyncAnchor(const QString &containerId, AnchorCompletion completion) = 0;

    /// At most limit changes after anchor; working set only (other containers: SyncAnchorExpired).
    /// An unknown or expired anchor fails with SyncAnchorExpired.
    virtual void enumerateChanges(const QString &containerId, const QByteArray &anchor, qint64 limit, EnumerateChangesCompletion completion) = 0;

    /** Download the contents of id into fd.
     *
     * requestedVersion is a content version, empty for the current one.
     * The completion's item describes the version written. Takes ownership of fd.
     */
    virtual void fetchContents(const QString &id, const QByteArray &requestedVersion, int fd, const QString &transferId, ItemCompletion completion) = 0;

    /// Create an item from itemTemplate (its id is the extension's, to be replaced). Takes ownership of fd (-1: none).
    virtual void createItem(const Item &itemTemplate, quint64 fields, int fd, quint64 options, const QString &transferId, WriteCompletion completion) = 0;

    /// Apply changedFields of item. Takes ownership of fd (-1: none).
    virtual void modifyItem(const Item &item,
        const ItemVersion &baseVersion,
        quint64 changedFields,
        int fd,
        quint64 options,
        const QString &transferId,
        WriteCompletion completion) = 0;

    virtual void deleteItem(const QString &id, const ItemVersion &baseVersion, quint64 options, ErrorCompletion completion) = 0;

    /// Abort a running transfer; its own completion then reports Cancelled. Unknown ids are a silent no-op.
    virtual void cancelTransfer(const QString &transferId) = 0;

    /// One batch of the materialised set; the batch with isLastBatch completes the set (replace-all).
    virtual void materializedItemsChanged(const QStringList &ids, bool isLastBatch, DoneCompletion completion) = 0;

    virtual void performAction(const QString &actionId, const QStringList &itemIds, ErrorCompletion completion) = 0;
};

} // namespace OCC::FileProvider
