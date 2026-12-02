// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include "backendservice.h"
#include "fptypes.h"
#include "itemstore.h"

#include "common/vfs.h"

#include <QObject>
#include <QString>

#include <functional>

namespace OCC {
class Account;
}

namespace OCC::FileProvider {

class FileProviderHost;

/** The backend of one Space, plus its control.
 *
 * Threading: all methods are called on the main (GUI) thread only; the XPC
 * adapter is the only place that hops threads. The BackendService rules
 * (completions, descriptors, pages, fields) apply unchanged.
 *
 * Routing. DomainController answers these itself and never forwards them:
 * - hello;
 * - itemForIdentifier(rootContainerId()) and enumerateItems(rootContainerId()): the synthetic root;
 * - enumerateItems(workingSetId());
 * - currentSyncAnchor and enumerateChanges, for any container;
 * - materializedItemsChanged;
 * - any id unknown to the store: NoSuchItem (a tombstoned id too, except for the modifyItem below);
 * - createItem whose parent is the root container: NotPermitted;
 * - modifyItem whose new parent is in a different Space than the item: CannotSynchronize.
 *
 * DomainController routes these to the SpaceService found with ItemStore::spaceIdFor():
 * - itemForIdentifier, enumerateItems (container = an item id), fetchContents,
 *   modifyItem and deleteItem: by the item id;
 * - modifyItem of a file the store has tombstoned, with Contents and a descriptor, whose parent (the new
 *   one when ParentItemIdentifier changed) is live in the file's Space: to that Space, which saves the
 *   edit as one of a deleted file (no unsynced edit is dropped for a server move nobody saw);
 * - createItem: by the template's parentId;
 * - performAction: ids grouped by Space, one call per Space, the first error wins;
 * - cancelTransfer: to every SpaceService (unknown ids are a silent no-op).
 *
 * Writability. Every toItem() call (itemconversion.h) for an item of Space S
 * passes S->writable(). DomainController looks up the owning Space per item for
 * working-set and change replies. Nobody passes a literal. A Space with no
 * attached service (rows not yet tombstoned): pass false. W4-A overrides
 * writable() to return true.
 *
 * The Space root row. It has name == SpaceRow::folderName and parentId ==
 * rootContainerId(); both are set by start() from the SpaceRow the service was
 * constructed with. The server's name for the root is never stored. The scanner
 * and listing code treat the root's self entry as "update etag, perms and
 * children_etag only": they build the upsert from the existing row, not from the
 * RemoteItem. DomainController owns folderName uniqueness and writes the SpaceRow
 * before constructing the service.
 *
 * After writes (W4-A). After every successful content upload or MKCOL, the
 * SpaceBackend runs a depth-0 RemoteListingJob on the item and upserts the
 * server's row; the reply item is toItem() of that row (the same contentVersion
 * a later scan computes). If the PROPFIND etag differs from the etag the PUT
 * returned (a concurrent remote change), it replies with the server's row and
 * shouldFetchContent = true; an upload without an etag (TUS on oCIS) compares the
 * checksum it sent with oc:checksums of that type instead (W5-A). If the PROPFIND fails, it replies with an item built
 * from the PUT headers, with an empty checksum. The upload primitive
 * (TransferManager::upload, W3-E) sends OC-Checksum with the account's preferred
 * upload checksum type, for integrity only; its completion stays
 * (Error, etag, fileId, httpStatus).
 */
class SpaceService : public QObject, public BackendService
{
    Q_OBJECT

public:
    using QObject::QObject;
    ~SpaceService() override = default;

    /** Makes the Space usable: learns the Space root's id and etag (depth-0 PROPFIND)
     * and records it in the store. Completion: rules as for BackendService.
     */
    virtual void start(std::function<void(const Error &error, const Item &rootItem)> completion) = 0;

    /** Shuts the Space down.
     *
     * Aborts all jobs and transfers and completes every pending completion
     * exactly once with ServerUnreachable. Emits nothing afterwards. Idempotent;
     * the object stays destructible.
     */
    virtual void stop() = 0;

    /// Scan for remote changes now (the "scan now" trigger, e.g. SpacesManager::spaceChanged).
    virtual void requestScan() = 0;

    /// The account / folder state, pushed by the folder through VfsMac.
    virtual void setHostState(Vfs::HostState state) = 0;

    virtual QString spaceId() const = 0;

    /// Whether this Space serves writes; passed to every toItem() for its items (see above).
    virtual bool writable() const { return false; }

    // Never routed (DomainController answers them, see above); final: SpaceBackend must not override these.

    /// never routed
    void hello(qint64, const QString &, HelloCompletion completion) final { completion(unsupported(), false, {}); }
    /// never routed
    void currentSyncAnchor(const QString &, AnchorCompletion completion) final { completion(unsupported(), {}); }
    /// never routed
    void enumerateChanges(const QString &, const QByteArray &, qint64, EnumerateChangesCompletion completion) final
    {
        completion(unsupported(), {}, {}, {}, false);
    }
    /// never routed
    void materializedItemsChanged(const QStringList &, bool, DoneCompletion completion) final { completion(); }

Q_SIGNALS:
    /// The Space's backend state changed; message explains Error and Offline.
    void stateChanged(OCC::Vfs::BackendState state, const QString &message);

    /// A scan ended: None on success, NotAuthenticated on 401.
    void scanFinished(const OCC::FileProvider::Error &error);

private:
    static Error unsupported() { return {ErrorCode::Unsupported, QStringLiteral("not routed to a Space"), {}}; }
};

/// Creates the SpaceService for a Space. DomainController uses SpaceBackend by default; tests inject fakes.
using SpaceServiceFactory = std::function<SpaceService *(Account *account, const SpaceRow &space, ItemStore *store, FileProviderHost *host, QObject *parent)>;

} // namespace OCC::FileProvider
