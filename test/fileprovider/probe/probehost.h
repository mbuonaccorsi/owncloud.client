// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include "backendservice.h"
#include "fileproviderhost.h"

#include <QHash>
#include <QMap>

#include <chrono>
#include <functional>
#include <memory>

namespace OCC::FileProvider {

/** The BackendService the extension of `owncloud-fpprobe --fake-server` talks to: forwards every call
 * to the real backend (DomainController) and reports each one as an event line.
 *
 * hello(): the extension names its domain ("fpprobe-fake"); DomainController expects its account's
 * uuid, so that one name is translated. Everything else passes unchanged.
 *
 * Events (one line each, at the completion unless said otherwise; ms = wall time of the call):
 *   HELLO version=<n> ok=<0|1> error=<code>
 *   ITEM id=<id> error=<code> ms=<n>
 *   ENUMERATE container=<id> page=<first|next>             (at the call)
 *   ENUMERATED container=<id> items=<n> next=<0|1> error=<code> ms=<n>
 *   ANCHOR container=<id> anchor=<anchor> error=<code>
 *   CHANGES container=<id> from=<anchor> updated=<n> deleted=<n> to=<anchor> more=<0|1> error=<code> ms=<n>
 *   FETCH id=<id>                                          (at the call)
 *   FETCHED id=<id> size=<n> error=<code> ms=<n>
 *   CREATE parent=<id> name=<name> fields=<hex> error=<code>
 *   MODIFY id=<id> fields=<hex> error=<code>
 *   DELETE id=<id> error=<code>
 *   CANCEL transfer=<id>
 *   MATERIALIZED count=<n> last=<0|1>
 *   ACTION action=<id> items=<n> error=<code>
 *   HELD call=<create|modify|delete> id=<id or parent/name> ms=<n>   (at the call, when setHold() delays it)
 * <code> is an ErrorCode name (None on success); an empty anchor is "-".
 */
class RecordingBackend : public BackendService
{
public:
    using Report = std::function<void(const QString &line)>;

    /// extensionDomainId: the domain the extension names in hello(); backendDomainId: the one target expects.
    RecordingBackend(const QString &extensionDomainId, const QString &backendDomainId, Report report);
    /// Completes every held call with ServerUnreachable (closing its descriptor).
    ~RecordingBackend() override;

    /// The backend calls go to; nullptr: every call fails with ServerUnreachable.
    void setTarget(BackendService *target);
    BackendService *target() const;

    /** Delays every later call of one kind ("create", "modify" or "delete") by delay before it is forwarded
     * (and reported); zero: no delay. A gate makes a call wait while it changes the server, e.g. to have a
     * deletion reach the backend after a scan saw a newer version. Calls already held keep their delay.
     */
    void setHold(const QString &call, std::chrono::milliseconds delay);

    static QString errorName(const Error &error);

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

private:
    /// Runs forward now, or after the hold of call (reporting HELD); abort completes it if the backend goes first.
    void forwardOrHold(const QString &call, const QString &what, std::function<void()> forward, std::function<void()> abort);

    QString _extensionDomainId;
    QString _backendDomainId;
    Report _report;
    BackendService *_target = nullptr;
    QHash<QString, std::chrono::milliseconds> _holds;
    /// the held calls' aborts, by a running number
    QMap<quint64, std::function<void()>> _held;
    quint64 _nextHeld = 0;
    /// the context of the hold timers: they die with it
    std::unique_ptr<QObject> _timers = std::make_unique<QObject>();
};

/** The host of `owncloud-fpprobe --fake-server`: the real host of domain "fpprobe-fake" (or the loopback
 * host under OWNCLOUD_FILEPROVIDER_TEST_ROOT), with every call reported and the backend wrapped in a
 * RecordingBackend.
 *
 * DomainController creates it through its host factory, so the domain id is the probe's, not the
 * account uuid DomainController would use.
 *
 * Events: DOMAIN_ADDED, ROOT_PATH=<path>, ERROR adding the domain: <text>, ERROR no root path: <text>,
 * CONNECTED, DISCONNECTED, SIGNAL container=<id>, DISCONNECT_DOMAIN temporary=<0|1> reason=<text>,
 * RECONNECT_DOMAIN, ERROR_RESOLVED code=<code>, TERMINATE_EXTENSION reason=<text>, DOMAIN_REMOVED,
 * ERROR removing the domain: <text>. Transfer progress is only logged.
 */
class ProbeHost : public FileProviderHost
{
    Q_OBJECT

public:
    /// Takes ownership of inner. backendDomainId: what the served backend expects in hello().
    ProbeHost(FileProviderHost *inner, const QString &domainId, const QString &backendDomainId, RecordingBackend::Report report, QObject *parent);
    ~ProbeHost() override;

    /// The wrapped host.
    FileProviderHost *inner() const;
    /// What the wrapped host serves while a backend is connected.
    RecordingBackend *recordingBackend();

    void addDomain(const QString &displayName, std::function<void(const QString &error)> completion) override;
    void removeDomain(RemovalMode mode, std::function<void(const QString &error, const QString &preservedPath)> completion) override;
    void domainRootPath(std::function<void(const QString &error, const QString &path)> completion) override;
    void domainUserEnabled(std::function<void(const QString &error, bool enabled)> completion) override;
    void openProviderSettings() override;
    void connectBackend(BackendService *backend) override;
    void signalEnumerator(const QString &containerId) override;
    void evictItem(const QString &id, std::function<void(const Error &error)> completion) override;
    void requestDownload(const QString &id) override;
    void waitForChangesBelow(const QString &id, std::function<void(const QString &error)> completion) override;
    void disconnectDomain(const QString &reason, bool temporary) override;
    void reconnectDomain() override;
    void signalErrorResolved(ErrorCode code) override;
    void reportTransferProgress(const QString &transferId, qint64 completed, qint64 total) override;
    void requestExtensionTermination(const QString &reason) override;

Q_SIGNALS:
    /// addDomain() succeeded (after DOMAIN_ADDED).
    void domainAdded();

private:
    FileProviderHost *_inner;
    RecordingBackend::Report _report;
    RecordingBackend _recording;
};

} // namespace OCC::FileProvider
