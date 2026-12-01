// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include "backendservice.h"
#include "fptypes.h"
#include "itemstore.h"
#include "spaceservice.h"

#include "common/vfs.h"

#include <QHash>
#include <QMap>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QUrl>
#include <QUuid>

#include <functional>
#include <optional>

namespace OCC {
class Account;
namespace GraphApi {
    class Space;
}
}

namespace OCC::FileProvider {

class FileProviderHost;

/** The File Provider domain of one account (plan §2.5): one domain, one ItemStore, one SpaceService per attached Space.
 *
 * Shared by the account's VfsMac instances through a registry keyed by the account uuid (forAccount()).
 * It is the BackendService the host serves to the extension: it answers the synthetic root, the working set,
 * anchors, changes and the materialised set itself, and routes everything else to the owning Space
 * (routing rule: spaceservice.h).
 *
 * Domain setup, on the first attach (and again after a failed one): open the store at
 * accountDataDir(uuid) + "items.db", then strictly addDomain() → domainRootPath() → connectBackend(this).
 * The domain id is the account uuid without braces, the display name "<davDisplayName> – <url host>".
 * Attaches are served one at a time, in the order they arrive; attaches arriving while one is in flight
 * are queued, and a failed domain setup fails every attach queued at that time.
 *
 * Lifetime: survives its last detachSpace(). Destroyed (deleteLater) only after the last removeSpace(),
 * at QCoreApplication::aboutToQuit, or when its account is destroyed.
 *
 * Main-thread only.
 */
class DomainController : public QObject, public BackendService
{
    Q_OBJECT

public:
    using AttachCompletion = std::function<void(const QString &error, const QString &filesystemRoot)>;
    using HostFactory = std::function<FileProviderHost *(const QString &domainId, QObject *parent)>;

    /// OCFP_PROTOCOL_VERSION (OCFileProviderKeys.h), checked by hello().
    static constexpr qint64 protocolVersion = 1;
    /// Items per page of the working set enumeration.
    static constexpr int pageSize = 200;

    /// The account's controller, created on first use.
    static DomainController *forAccount(Account *account);

    /** Serves the Space of params (spaceId, baseUrl() as the Space's WebDAV url, folderDisplayName).
     *
     * Sets up the domain first if needed, chooses the Space's folder name once (kept in its SpaceRow),
     * writes the SpaceRow, creates the SpaceService and start()s it. filesystemRoot is
     * "<domain root>/<folderName>/". Attaching a Space that is already attached succeeds with the same root.
     */
    void attachSpace(const VfsSetupParams &params, AttachCompletion completion);

    /// Vfs::stop(): stops and drops the Space's service; a pending attach of it fails. Idempotent; keeps the store rows.
    void detachSpace(const QString &spaceId);

    /** Vfs::unregisterFolder(): detaches the Space and deletes its rows.
     *
     * When no Space is left, removes the domain (PreserveDirtyUserData), deletes items.db and its -wal and -shm,
     * and retires this controller. completion runs when that is done.
     */
    void removeSpace(const QString &spaceId, std::function<void()> completion);

    /// Forwards the state to the Space's service; back to Online also reconnects the domain and resolves ServerUnreachable.
    void setHostState(const QString &spaceId, Vfs::HostState state);

    /// The factory for new SpaceServices; null (the default) creates an OfflineSpaceService.
    static void setSpaceServiceFactory(SpaceServiceFactory factory);
    /// The factory for the domain's host; null (the default) uses createFileProviderHost().
    static void setHostFactory(HostFactory factory);

    ItemStore *store();
    /// nullptr before the first domain setup, or when no host could be created.
    FileProviderHost *host();

    // BackendService
    void hello(qint64 protocolVersion, const QString &domainIdentifier, HelloCompletion completion) override;
    void itemForIdentifier(const QString &id, ItemCompletion completion) override;
    void enumerateItems(const QString &containerId, const QByteArray &page, EnumerateItemsCompletion completion) override;
    void currentSyncAnchor(const QString &containerId, AnchorCompletion completion) override;
    void enumerateChanges(const QString &containerId, const QByteArray &anchor, qint64 limit, EnumerateChangesCompletion completion) override;
    void fetchContents(const QString &id, const QByteArray &requestedVersion, int fd, const QString &transferId, ItemCompletion completion) override;
    void createItem(const Item &itemTemplate, quint64 fields, int fd, quint64 options, const QString &transferId, WriteCompletion completion) override;
    void modifyItem(const Item &item, const ItemVersion &baseVersion, quint64 changedFields, int fd, quint64 options, const QString &transferId,
        WriteCompletion completion) override;
    void deleteItem(const QString &id, const ItemVersion &baseVersion, quint64 options, ErrorCompletion completion) override;
    void cancelTransfer(const QString &transferId) override;
    void materializedItemsChanged(const QStringList &ids, bool isLastBatch, DoneCompletion completion) override;
    void performAction(const QString &actionId, const QStringList &itemIds, ErrorCompletion completion) override;

Q_SIGNALS:
    /// A Space's backend state changed (SpaceService::stateChanged).
    void spaceStateChanged(const QString &spaceId, OCC::Vfs::BackendState state, const QString &message);

private:
    struct PendingAttach
    {
        quint64 ticket = 0;
        QString spaceId;
        QUrl davUrl;
        QString folderDisplayName;
        AttachCompletion completion;
        /// detached or removed while in flight
        bool cancelled = false;
    };

    struct AttachedSpace
    {
        SpaceService *service = nullptr;
        QString folderName;
        /// The root item start() replied with (not stored by an OfflineSpaceService).
        Item rootItem;
    };

    /// The owning Space of an id, or the error to reply with.
    struct Route
    {
        SpaceService *service = nullptr;
        QString spaceId;
        Error error;
    };

    explicit DomainController(Account *account);
    ~DomainController() override;

    void processQueue();
    void runCurrent();
    void finishCurrent(const QString &error, const QString &filesystemRoot);
    /// Completes the current attach and every queued one with error.
    void failAll(const QString &error);
    void setupDomain();
    void attachCurrent();
    /// The SpaceRow for the current attach: the existing one, or a new one with a unique folder name.
    SpaceRow spaceRowFor(const PendingAttach &attach);
    QString uniqueFolderName(const QString &displayName, const QString &spaceId);
    QString filesystemRootFor(const QString &folderName) const;

    void onBackendConnected();
    void onSpaceChanged(GraphApi::Space *space);
    /// Stops everything; disconnects the domain (temporary) when disconnectDomain is set; retires.
    void shutdown(bool disconnectDomain);
    /// Drops this controller from the registry and deletes it later.
    void retire();
    void closeStoreAndDeleteFiles();

    /// The Space an id belongs to: the store, else the root item of an attached Space. Empty when unknown.
    QString spaceOf(const QString &id);
    Route route(const QString &id);
    /// SpaceService::writable() of the attached Space, false when not attached.
    bool writableFor(const QString &spaceId) const;
    QList<Item> toItems(const QList<StoredItem> &rows) const;
    Item rootListingItem(const QString &spaceId, const AttachedSpace &attached);

    QPointer<Account> _account;
    QUuid _accountUuid;
    QString _domainId;
    QString _displayName;

    ItemStore _store;
    bool _storeOpen = false;
    /// The store was created fresh: signal the working set once after the next successful attach.
    bool _freshStorePendingSignal = false;

    FileProviderHost *_host = nullptr;
    bool _domainReady = false;
    /// The domain root, ending with '/'.
    QString _domainRoot;

    QList<PendingAttach> _queue;
    quint64 _nextTicket = 0;
    std::optional<PendingAttach> _current;
    /// The service of the current attach while its start() runs.
    QPointer<SpaceService> _starting;
    /// An attach or the domain removal is in flight.
    bool _busy = false;
    /// processQueue() is running (re-entrancy guard).
    bool _processing = false;
    bool _shutDown = false;

    QMap<QString, AttachedSpace> _attached;
    QHash<QString, Vfs::HostState> _hostStates;
    QSet<QString> _materialized;
};

} // namespace OCC::FileProvider
