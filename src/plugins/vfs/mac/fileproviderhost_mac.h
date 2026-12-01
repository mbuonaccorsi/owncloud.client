// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include "fileproviderhost.h"

#include <memory>

namespace OCC::FileProvider {

/** The real host: one NSFileProviderDomain, and the XPC connection to its extension.
 *
 * Domains are added, listed and removed with NSFileProviderManager. The
 * connection is dialled through the extension's service on the domain root
 * (getUserVisibleURL → getFileProviderServicesForItemAtURL → service
 * OCFPServiceName(extension bundle id) → getFileProviderConnection), with the
 * peer pinned to OC_FP_TEAM_ID and the extension's bundle id (not pinned, with a
 * warning, when the team is empty: ad hoc builds). It is dialled again, with
 * backoff, when it is invalidated, and at once when an extension rings the bell
 * (the Darwin notification OCFPBellName(OC_FP_APP_GROUP)).
 *
 * Constructing it touches no system API; that starts with addDomain() or connectBackend().
 */
class MacFileProviderHost : public FileProviderHost
{
    Q_OBJECT

public:
    /// domainId: the account uuid without braces.
    MacFileProviderHost(const QString &domainId, QObject *parent);
    ~MacFileProviderHost() override;

    void addDomain(const QString &displayName, std::function<void(const QString &error)> completion) override;
    void removeDomain(RemovalMode mode, std::function<void(const QString &error, const QString &preservedPath)> completion) override;
    void domainRootPath(std::function<void(const QString &error, const QString &path)> completion) override;
    void connectBackend(BackendService *backend) override;
    void signalEnumerator(const QString &containerId) override;
    void evictItem(const QString &id, std::function<void(const Error &error)> completion) override;
    void requestDownload(const QString &id) override;
    void disconnectDomain(const QString &reason, bool temporary) override;
    void reconnectDomain() override;
    void signalErrorResolved(ErrorCode code) override;
    void reportTransferProgress(const QString &transferId, qint64 completed, qint64 total) override;
    void requestExtensionTermination(const QString &reason) override;

private:
    struct Private;

    /// Dials the extension unless connected, dialling, removed or without a backend.
    void dial();
    /// The connection of the given generation was interrupted or invalidated: drop it and dial again.
    void connectionLost(quint64 generation, const char *how);
    void scheduleRedial();
    /// Invalidates the connection (emits backendDisconnected() if there was one) and cancels any dial in flight.
    void dropConnection();

    std::unique_ptr<Private> d;
};

} // namespace OCC::FileProvider
