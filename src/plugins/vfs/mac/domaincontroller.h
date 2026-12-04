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

#include <chrono>
#include <functional>
#include <memory>
#include <optional>

class QTimer;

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
 * accountDataDir(uuid) + "items.db", then strictly addDomain() → domainRootPath() → domainUserEnabled()
 * (its error only logged) → reconnectDomain() (undoes the temporary disconnection of the last quit)
 * → connectBackend(this).
 * The domain id is the account uuid without braces, the display name "<davDisplayName> – <url host>".
 * Attaches are served one at a time, in the order they arrive; attaches arriving while one is in flight
 * are queued, and a failed domain setup fails every attach queued at that time.
 *
 * Attaching needs no network: an attach completes once the domain is set up, the SpaceRow written and
 * the SpaceService created. The service's start() runs in the background (not while the Space's host
 * state is other than Online); until it succeeded, requests routed to the Space reply ServerUnreachable.
 * A failed start() reports the Space Offline (ServerUnreachable, NotAuthenticated) or Error
 * (spaceStateChanged()) and is tried again when the Space's host state returns to Online, on
 * SpacesManager::spaceChanged and spaceAdded for the Space, on SpacesManager::ready, and every
 * startRetryInterval() while it keeps failing; a start() succeeding after a failure reports Idle.
 * A start() ending with an error while the Space's host state is no longer Online (the service ends what is in
 * flight when it leaves Online: a pause, a sign-out, the folder's removal) is not a failure: nothing is reported,
 * and it runs again when the host state returns to Online.
 *
 * The root listing, and itemForIdentifier() of a Space root, come from the stored root row of every
 * SpaceRow, attached or not (a SpaceRow whose root row isn't stored yet is left out); detaching changes
 * nothing there, removeSpace() does. A routed request for a Space that is stored but not attached, or
 * not started, replies ServerUnreachable.
 *
 * Switched off by the user. Third-party domains start switched off (fileproviderhost.h, domainUserEnabled()).
 * After every successful addDomain() the controller asks whether the user switched the domain on, and follows
 * FileProviderHost::domainUserEnabledChanged(). While it is off, every attached Space reports DisabledByUser
 * (spaceStateChanged()) and the states its service reports are only remembered; switching it on reconnects the
 * domain, signals the working set, asks every Space to scan and reports each Space's remembered state again
 * (Idle when it reported none).
 *
 * Host states (setHostState(), pushed per Space by Folder through VfsMac). A Space that is not Online replies to
 * requests as its service does (ServerUnreachable; NotAuthenticated when SignedOut, also while it isn't started).
 * The host hears of a change of the domain's condition once, not once per Space:
 * - the first Space going SignedOut disconnects the domain temporarily, with "Signed out of <host>" as the reason (a
 *   domain set up while a Space is signed out is not reconnected at the setup, and disconnected right after it);
 * - when no Space is SignedOut any more, whatever their state now (paused, offline), or the last signed-out one was
 *   detached while others stay attached, the domain is reconnected and NotAuthenticated resolved (checked on every
 *   push and every new attach as well, so a Space attached again ends a sign-out that is over); any reconnection ends
 *   the sign-out disconnection;
 * - when, after a Space went Offline or SignedOut, a Space pushes Online and none is Offline or SignedOut any more (the
 *   server is reachable again; pausing a Space says nothing about the server), the domain is reconnected (unless the
 *   sign-in did since) and ServerUnreachable resolved; after a sign-in every Space is also asked to scan;
 * - a single Space going from Paused to Online resolves ServerUnreachable (the domain stayed connected).
 * Paused and Offline themselves only reach the Space's service. While the user has switched the domain off, the
 * reconnections and resolutions wait for setUserEnabled(true), which reconnects (unless signed out) and resolves
 * what waited, unless its cause came back meanwhile.
 *
 * hello() refuses an extension speaking another protocol version; only an extension older than the app
 * is also asked to exit (best effort: it exits by itself when it learns the app is newer), never a newer
 * one, which waits for the app to be updated.
 *
 * The materialised set (materializedItemsChanged()) is accumulated over batches and stored on the last one. The
 * extension sends it in full after every accepted hello, so an accepted hello starts the accumulation afresh, and so
 * does a lost connection; backendConnected() doesn't (it follows the ping's reply, maybe after the first batches).
 *
 * Removing a Space (removeSpace()). A Space's items are never announced deleted while the system may hold a local change
 * below them that it has not handed over: it could drop the change with them.
 * (a) When every Space of the domain goes (the last one; removing the account or leaving File Provider mode remove every
 *     folder in a row): the domain is removed with PreserveDirtyUserData (the system keeps every unsynced item at a
 *     location it reports: userDataPreserved(), and added to OCC::FileProviderPreservedData); the rows go meanwhile, and
 *     drains in flight are covered.
 * (b) When one Space goes and others stay, and its local folder holds nothing the backend never had: the domain stays. The
 *     local folder (under the domain root) is checked first, from metadata only (lstat, the package flag; no file is read or
 *     downloaded, a dataless folder isn't entered, a dataless or absent Space folder holds nothing local): a package, a symbolic
 *     link, a name the backend excludes (.DS_Store aside, which is Finder's own and of no worth), more than setLocalCheckLimit()
 *     entries, anything that can't be looked at (a folder that can't be read, an lstat failing other than for an absent item), or
 *     an ExcludedFromSync the Space replied since the app started → (a) for it, as such items exist only on this computer. The check runs on a worker thread of its own and never on the main thread: a name looked up in a folder the
 *     system hasn't listed makes it ask the extension, which asks this controller, on the main thread. One drainTimeout() covers
 *     the check and the barrier together: it runs from the start of the check, and a check still running then counts as "can't
 *     be checked" → (a). Meanwhile the Space
 *     counts as draining (removeSpace(), detachSpace() and attachSpace() treat it so). Then the Space drains: its service is
 *     started again from its
 *     SpaceRow (the folder's was stopped), so that what waits for it is uploaded, and the host's barrier
 *     (FileProviderHost::waitForChangesBelow()) is set on its root. When every local change below the root has been
 *     acknowledged, its rows are tombstoned and the working set signalled. When the barrier fails, takes longer than
 *     drainTimeout(), the service can't start, or the server isn't reachable (a Space is Offline or SignedOut), it falls
 *     back to (a) for that Space: the domain is removed and set up again for the Spaces that stay (their items are
 *     enumerated afresh, their unsynced changes are preserved). A local change made after the barrier passed is offered
 *     again by the system as a create with DeletionConflicted (see createItem()).
 * A Space without a root row has nothing in the domain: its rows simply go. A draining Space is still served, attaching it
 * again ends the drain, and when the last staying Space goes the drains in flight are covered by (a). Removals arriving
 * while the domain goes are covered by that removal; a removal waits for an attach in flight, and a failed one keeps the
 * rows (the system keeps showing the Space) and is tried again every startRetryInterval(). A Space attached again while the
 * domain is removed for it stays: a failed removal is not retried for it, and after a successful one it is set up in the new
 * domain. A drain whose barrier passes when no other Space stays any more goes on as (a). Every removal is persisted until
 * it is done (spacesBeingRemoved()); a quit interrupting it leaves it to the next domain setup, or, when no folder of the
 * account uses the domain any more, to resumeOrphanedRemovals(). An ExcludedFromSync reply counts until a domain removal
 * preserved what was kept local. If the domain can't be set up again for the Spaces that stay, or for removals a quit
 * interrupted, each attached Space reports Error and the setup is tried again every startRetryInterval().
 *
 * createItem() with DeletionConflicted (the system re-creates an item it could not delete because of a local change):
 * under a Space that is gone (the parent unknown or tombstoned, or the domain root) → CannotSynchronize, so the item
 * stays local with an error badge; under a live Space a normal create (collision rules apply), except that a NoSuchItem
 * reply becomes CannotSynchronize too: such an item is never deleted.
 *
 * Deletes and the anchor (deliver before delete). The controller tracks what the system has been given: the highest
 * change_seq it acknowledged (the anchor of each enumerateChanges(), and the newAnchor delivered), the first page's seq
 * of a working-set enumeration it read to the end, per folder the store's seq when the first page of an enumeration of it
 * that was read to the end was served (its children up to that seq were given), and the rows of the write replies
 * (createItem, modifyItem) at the seq they were replied with. A deleteItem whose item, or a live item below it, has a
 * later change_seq that none of these delivered is answered DeletionRejected with the stored item and the working set is
 * signalled: the system learns what it would have deleted unseen, and the user deletes again. After an accepted hello the working set is signalled, so
 * that the system's first enumerateChanges tells its anchor. A new store, or the domain removed, starts afresh.
 *
 * Pins (Vfs::setPinState() through VfsMac): see setPinState().
 *
 * Lifetime: survives its last detachSpace(). Destroyed (deleteLater) only after the domain was removed
 * with the last Space, at QCoreApplication::aboutToQuit, or when its account is destroyed.
 *
 * Main-thread only (the local check of a removed Space runs on a worker thread, see "Removing a Space" (b): it touches nothing of
 * the controller and reports back to the main thread).
 */
class DomainController : public QObject, public BackendService
{
    Q_OBJECT

public:
    using AttachCompletion = std::function<void(const QString &error, const QString &filesystemRoot)>;
    using HostFactory = std::function<FileProviderHost *(const QString &domainId, QObject *parent)>;
    /// See setLocalCheckHook(): returns an errno the lstat of root then fails with, 0 for none.
    using LocalCheckHook = std::function<int(const QString &root)>;
    /// See setLocalCheckDoneHook().
    using LocalCheckDoneHook = std::function<void(const QString &root, const QString &localOnly)>;

    /// OCFP_PROTOCOL_VERSION (OCFileProviderKeys.h), checked by hello().
    static constexpr qint64 protocolVersion = 1;
    /// Items per page of the working set enumeration.
    static constexpr int pageSize = 200;
    /// The default of startRetryInterval().
    static constexpr std::chrono::milliseconds defaultStartRetryInterval = std::chrono::seconds(30);

    /// The account's controller, created on first use.
    static DomainController *forAccount(Account *account);

    /** Serves the Space of params (spaceId, baseUrl() as the Space's WebDAV url, folderDisplayName).
     *
     * Sets up the domain first if needed, chooses the Space's folder name once (kept in its SpaceRow),
     * writes the SpaceRow, creates the SpaceService and start()s it; completes without waiting for the
     * start (see above). filesystemRoot is "<domain root>/<folderName>/". Attaching a Space that is
     * already attached succeeds with the same root.
     */
    void attachSpace(const VfsSetupParams &params, AttachCompletion completion);

    /** Vfs::stop(): stops and drops the Space's service; a pending attach of it fails. Idempotent; keeps the store rows.
     *
     * Forgets the Space's host state: when it was the last signed-out one and other Spaces stay attached, the sign-out
     * disconnection ends (see above).
     */
    void detachSpace(const QString &spaceId);

    /** Vfs::unregisterFolder(): detaches the Space and removes it from the domain (see "Removing a Space" above).
     *
     * Opens the store first if needed (an open error deletes nothing and keeps the domain). A Space with stored rows: drained
     * while other Spaces stay (b), else the domain is removed (PreserveDirtyUserData) and the rows dropped meanwhile (a). When
     * no Space is left stored, attached or waiting to attach, items.db and its -wal and -shm are deleted and this controller
     * retires; else the domain is set up again for the attached and waiting Spaces. A Space without rows: the domain is only
     * removed when no other Space is stored, attached or waiting to attach (as above). completion runs when the removal this
     * call started is done (the drain ended, or the domain removal it handed over to), at once when a removal in flight covers
     * it or it waits for an attach.
     */
    void removeSpace(const QString &spaceId, std::function<void()> completion);

    /** The stored item at relPath ('/'-separated, relative to the Space's root; "" is the root), matched by name; nullopt
     * when the Space or a segment is unknown.
     */
    std::optional<StoredItem> itemAtPath(const QString &spaceId, const QString &relPath);

    /** Vfs::setPinState() for the item at relPath of the Space; false when it is unknown or the store fails.
     *
     * The item takes the state and every item below it inherits it (their own pins become Inherited); every pin that
     * changed takes a change_seq (the working set is signalled):
     * - AlwaysLocal: the item is pinned (as the "Always Keep Downloaded" action) and the host asked to download it;
     * - OnlineOnly ("Free up space"): refused (false) when a folder above is AlwaysLocal. Else the pins become Inherited and
     *   the item is evicted, a folder each materialised file below it; when a pin changed, the evictions wait until the system
     *   has been given that change (the change feed, or the working set, past its change_seq), so that it doesn't download the
     *   item again. The return value reports only what is known when it returns (a refusal, an eviction failing at once);
     *   every failed eviction, also later, is counted in evictionsFailed();
     * - Inherited, Unspecified: the pin becomes Inherited;
     * - anything else: false, nothing changes.
     */
    bool setPinState(const QString &spaceId, const QString &relPath, PinState state);
    /// Vfs::pinState(): the nearest explicit pin of the item at relPath or a folder above it, Unspecified when none; nullopt when unknown.
    std::optional<PinState> pinState(const QString &spaceId, const QString &relPath);
    /// Vfs::availability() of the item at relPath (ItemStore::subtreeAvailability()); NoSuchItem when unknown.
    Vfs::AvailabilityResult availability(const QString &spaceId, const QString &relPath);

    /** Forwards the state to the Space's service.
     *
     * Tells the host what changed for the domain (see above). Back to Online also starts the Space if it isn't started.
     */
    void setHostState(const QString &spaceId, Vfs::HostState state);

    /// How long a removed Space may drain, its local check included, before the domain is removed for it (see "Removing a Space" (b)); at least 1 ms.
    std::chrono::milliseconds drainTimeout() const;
    void setDrainTimeout(std::chrono::milliseconds timeout);
    static constexpr std::chrono::milliseconds defaultDrainTimeout = std::chrono::minutes(2);

    /** The Spaces whose removal was asked and isn't done: persisted ("FileProvider/<account uuid>/removingSpaces" in
     * ConfigFile::makeQSettings()), so that a quit while a Space drains, or while the domain goes for it, doesn't leave it in
     * the domain: such a Space is left out of the root listing and of the Spaces that stay, and once the domain is set up
     * again its removal runs again (removeSpace()). Cleared for a Space when its rows go or it is attached again.
     */
    QSet<QString> spacesBeingRemoved() const;

    /** For an account whose removals a quit interrupted (spacesBeingRemoved() not empty) and none of whose folders is a File
     * Provider folder any more, so that nothing would set the domain up again: removes the domain (PreserveDirtyUserData) with
     * those Spaces, as when every Space goes, and retires the controller when no Space is left. Call it once at startup for each
     * such account (VfsMac::resumeInterruptedRemovals()). Does nothing (false) when there is nothing to finish or a folder of
     * the account runs the domain (it finishes them itself); true when a removal started.
     */
    static bool resumeOrphanedRemovals(Account *account);

    /// Entries a removal of a Space's local folder may hold before it counts as too big to check (see "Removing a Space").
    void setLocalCheckLimit(int entries);
    static constexpr int defaultLocalCheckLimit = 20000;

    /** For tests: called on the worker thread of each local check of a removed Space (see "Removing a Space" (b)) with the Space's
     * folder, before the folder is looked at. It may block: the drain's timeout runs meanwhile. An errno it returns stands in for
     * the error of the folder's lstat (0: the folder is looked at). Null (the default): nothing.
     */
    static void setLocalCheckHook(LocalCheckHook hook);
    /// For tests: called on the worker thread when a local check is done, with its answer (empty: nothing local). Null: nothing.
    static void setLocalCheckDoneHook(LocalCheckDoneHook hook);
    /** For tests: the st_flags bit the local check takes for "dataless" (SF_DATALESS by default), so that a test can mark a folder
     * with a flag it may set itself (UF_NODUMP); 0 restores the default.
     */
    static void setDatalessFlag(quint32 flag);
    /// The local folder of a removed Space is being checked (see "Removing a Space" (b)).
    bool isCheckingLocalContent() const;

    /// How long after a failed start() the Spaces that are not started try again; at least 1 ms.
    std::chrono::milliseconds startRetryInterval() const;
    void setStartRetryInterval(std::chrono::milliseconds interval);

    /// The user switched the domain off in System Settings (the last reading, false before the first).
    bool isUserDisabled() const;

    /// The factory for new SpaceServices; null (the default) creates a SpaceBackend.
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

    /// Removing the domain kept unsynced items at path (FileProviderHost::removeDomain()); VfsMac forwards it. Also kept in OCC::FileProviderPreservedData.
    void userDataPreserved(const QString &path);

    /// count evictions of setPinState(OnlineOnly) of relPath failed (once all of that call ended).
    void evictionsFailed(const QString &spaceId, const QString &relPath, int count);

private:
    struct PendingAttach
    {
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
        /// its start() succeeded: requests are routed to it
        bool started = false;
        /// its start() runs
        bool starting = false;
        /// its last start() failed (spaceStateChanged() reported it)
        bool startFailed = false;
        /// removed, served until the barrier on its root passes (see "Removing a Space"); no folder hears of it
        bool draining = false;
    };

    /// A Space being removed while others stay (see "Removing a Space" (b)).
    struct Drain
    {
        /// identifies this drain: completions of an earlier one are dropped
        quint64 serial = 0;
        std::function<void()> done;
        /// its local folder is being checked on a worker thread: no service, no barrier yet
        bool checking = false;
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
    /// Creates the host if there is none; false when no host can be had.
    bool ensureHost();
    /// Opens the store if it isn't; the error, empty on success. Never deletes the file on an error.
    QString openStore();
    void attachCurrent();
    /// Starts the attached Space unless it is started or starting, or its host state isn't Online.
    void startSpace(const QString &spaceId);
    /// Starts every attached Space whose start() failed (startRetryInterval()).
    void retryStarts();
    /// The SpaceRow for the current attach: the existing one, or a new one with a unique folder name.
    SpaceRow spaceRowFor(const PendingAttach &attach);
    QString uniqueFolderName(const QString &displayName, const QString &spaceId);
    QString filesystemRootFor(const QString &folderName) const;

    void onBackendConnected();
    void onBackendDisconnected();
    void onSpaceChanged(GraphApi::Space *space);
    /// SpacesManager::ready: starts every attached Space that isn't started or starting.
    void onSpacesReady();

    /// The domain setup after domainUserEnabled(): ready, reconnected and served; then the current attach.
    void finishDomainSetup();
    /// Asks the host whether the user switched the domain on (after a successful addDomain()), then runs done (unless shut down).
    void queryUserEnabled(std::function<void()> done);
    /// A reading of the domain's user-enabled state, from the query or the host's change signal.
    void setUserEnabled(bool enabled);
    /** A Space's backend state: remembered, and reported (spaceStateChanged()) unless the user switched the domain off.
     *
     * Every state reaching the Folder goes through here, except DisabledByUser itself.
     */
    void reportSpaceState(const QString &spaceId, Vfs::BackendState state, const QString &message);
    /// Reports DisabledByUser for the Space.
    void reportUserDisabled(const QString &spaceId);
    /// detachSpace() without looking at the domain's condition (removeSpace() may remove the domain).
    void dropSpace(const QString &spaceId);
    /** Ends the sign-out disconnection when no Space is SignedOut any more: reconnects, resolves NotAuthenticated and owes
     * every Space a scan once the server is reachable. Returns whether it reconnected.
     */
    bool endSignOutIfOver();
    /// Disconnects the domain for a sign-out, unless it is already, or not set up.
    void disconnectForSignOut();
    /// The host state of an attached or pending Space is SignedOut.
    bool anySpaceSignedOut() const;
    /// No attached or pending Space is Offline or SignedOut (a paused one counts as reachable).
    bool isServerReachable() const;
    /** Resolves code with the host, reconnecting the domain first if reconnect is set; returns whether it reconnected.
     *
     * Nothing before the domain is set up; while the user switched it off, only noted for setUserEnabled(true).
     */
    bool resolveError(ErrorCode code, bool reconnect);
    /// Asks every attached Space to scan (they run when started and Online).
    void scanAllSpaces();
    /// Stops everything; disconnects the domain (temporary) when disconnectDomain is set; retires.
    void shutdown(bool disconnectDomain);
    /// Drops this controller from the registry and deletes it later.
    void retire();
    void closeStoreAndDeleteFiles();
    /** Removes the domain when no Space other than removedSpaceId is stored, attached or waiting to attach.
     *
     * While an attach is in flight it only notes the request (_removalPending); finishing the queue checks again.
     */
    void removeDomainIfUnused(const QString &removedSpaceId, std::function<void()> done);
    /// Removes the domain for the Spaces in _spacesToRemove, unless a removal is in flight (it covers them) or an attach is (then later).
    void removeDomainForSpaces(std::function<void()> done);
    /// Another Space stays: attached and not draining, waiting to attach, or stored and not being removed.
    bool othersStay(const QString &spaceId);
    /// Persists (or forgets) that spaceId is being removed (spacesBeingRemoved()).
    void markBeingRemoved(const QString &spaceId, bool removing);
    /// After the domain was set up: the removals a quit interrupted run again.
    void resumeRemovals();
    /// resumeOrphanedRemovals() for this controller's account.
    bool finishOrphanedRemovals();
    /** Checks the Space's local folder on a worker thread for what the backend never had (see "Removing a Space" (b)); the
     * answer reaches onLocalContentChecked() on the main thread, unless this controller is gone by then.
     */
    void checkLocalContent(const QString &spaceId, quint64 serial, const QString &root);
    /// The local check of the drain of spaceId with this serial ended: localOnly empty → the drain goes on; else (a).
    void onLocalContentChecked(const QString &spaceId, quint64 serial, const QString &localOnly);
    /// Starts draining the stored Space (see "Removing a Space" (b)); done runs when it is removed, or handed to (a).
    void drainSpace(const QString &spaceId, std::function<void()> done);
    /// After the local check: the Space's own service again, and the barrier on its root.
    void startDrainService(const QString &spaceId, quint64 serial);
    /// The drain of spaceId with this serial ended: error empty → its rows go; else (a).
    void finishDrain(const QString &spaceId, quint64 serial, const QString &error);
    /// Ends the drain of spaceId without a word: its service is stopped unless keepService (attached again); returns its done.
    std::function<void()> endDrain(const QString &spaceId, bool keepService);
    /// Every attached Space reports Error: the domain could not be set up again for them; the setup is tried again later.
    void setupFailedForAttached(const QString &error);
    /// Runs the evictions of setPinState(OnlineOnly) (see there); returns the failures known when it returns.
    int evict(const QString &spaceId, const QString &relPath, const QStringList &ids);
    /// Runs the evictions that waited for the system to have their pin changes.
    void runDeliveredEvictions();
    void removeDomain(std::function<void()> done);
    /** After the domain was removed (error empty) or its removal failed: drops the rows of _spacesToRemove, then retires,
     * sets the domain up again for the attached and waiting Spaces, or leaves it removed for the stored ones; a failure
     * keeps everything and tries again later.
     */
    void onDomainRemoved(const QString &error);
    /// No Space is left: stored, attached or waiting to attach.
    bool noSpaceLeft();
    /// After the attach queue ran dry: a pending removal check.
    void checkPendingRemoval();
    /// The Space's root row is stored.
    bool hasStoredRoot(const QString &spaceId);

    /// The system has been given everything up to seq (deliver before delete).
    void noteDelivered(qint64 seq);
    /// The change_seq of an anchor of this store; -1 when it is malformed or foreign.
    qint64 seqOfAnchor(const QByteArray &anchor) const;
    /// What the system has been given is unknown again (a new store, the domain removed).
    void forgetDelivered();
    /** The deliver-before-delete check: the live items of id's subtree (id included) whose change_seq is above what the
     * system acknowledged and that neither a write reply nor an enumeration of their folder delivered; empty when the delete
     * may go on.
     */
    QStringList undelivered(const QString &id);
    /// completion, after noting the replied item's change_seq as delivered (a write reply gives the system the item).
    WriteCompletion delivering(WriteCompletion completion);

    /// The Space a stored item belongs to; empty when unknown.
    QString spaceOf(const QString &id);
    Route route(const QString &id);
    /// The attached and started service of a Space, or the error to reply with.
    Route routeToSpace(const QString &spaceId);
    /// SpaceService::writable() of the attached Space, false when not attached.
    bool writableFor(const QString &spaceId) const;
    QList<Item> toItems(const QList<StoredItem> &rows) const;
    /// The stored root rows of all SpaceRows.
    QList<Item> rootListing();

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
    std::optional<PendingAttach> _current;
    /// An attach's domain setup or the domain removal is in flight.
    bool _busy = false;
    bool _removingDomain = false;
    /// removeSpace() found no Space left but an attach in flight.
    bool _removalPending = false;
    /// processQueue() is running (re-entrancy guard).
    bool _processing = false;
    bool _shutDown = false;

    QMap<QString, AttachedSpace> _attached;
    QHash<QString, Vfs::HostState> _hostStates;
    /// The last state each attached Space reported (reportSpaceState()), reported again when the user switches the domain on.
    QHash<QString, std::pair<Vfs::BackendState, QString>> _spaceStates;
    /// The user switched the domain off: every Space reports DisabledByUser.
    bool _userDisabled = false;
    /// The domain is disconnected because a Space was signed out.
    bool _signedOutDisconnected = false;
    /// Resolutions that came due while the user had switched the domain off (resolveError())
    bool _authResolvePending = false;
    bool _unreachableResolvePending = false;
    /// The sign-in reconnected the domain while the server couldn't be reached: its return only resolves
    bool _reconnectedWhileUnreachable = false;
    /// A Space went Offline or SignedOut, and no Space has gone Online since with none of them Offline or SignedOut
    bool _serverUnreachable = false;
    /// After a sign-in, every Space scans once the server is reachable
    bool _scanWhenReachable = false;
    /// runs retryStarts() while a start() failed
    QTimer *_startRetryTimer;
    /// The batches of the materialised set since the last accepted hello, lost connection or last batch
    QSet<QString> _materialized;
    /// The Spaces removed whose rows stay until the domain is removed (removeDomainForSpaces())
    QSet<QString> _spacesToRemove;
    /// The domain was removed in this session and not set up since: a Space's rows can go without another removal
    bool _domainRemoved = false;
    /// The highest change_seq the system has been given (noteDelivered()); 0 when nothing is known
    qint64 _deliveredSeq = 0;
    /// Rows the write replies delivered: id -> the change_seq it had then (above _deliveredSeq)
    QHash<QString, qint64> _repliedSeqs;
    /// Folders enumerated to the end: id -> the store's seq when the first page was served (above _deliveredSeq)
    QHash<QString, qint64> _enumeratedSeqs;
    /// The removed Spaces draining (see "Removing a Space" (b))
    QHash<QString, Drain> _drains;
    quint64 _nextDrainSerial = 0;
    std::chrono::milliseconds _drainTimeout = defaultDrainTimeout;
    /// The domain could not be set up again for the attached Spaces: retryStarts() tries again
    bool _setupRetryPending = false;
    /// Spaces that replied ExcludedFromSync to a create since the app started: they have items only this computer has
    QSet<QString> _keptLocal;
    int _localCheckLimit = defaultLocalCheckLimit;
    /// Evictions of setPinState(OnlineOnly) waiting until the system has their pin changes
    struct PendingEviction
    {
        qint64 seq = 0;
        QString spaceId;
        QString relPath;
        QStringList ids;
    };
    QList<PendingEviction> _pendingEvictions;
};

} // namespace OCC::FileProvider
