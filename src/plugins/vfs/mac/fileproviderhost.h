// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include "fptypes.h"

#include <QObject>
#include <QString>

#include <functional>

namespace OCC::FileProvider {

class BackendService;

/** The platform side of one File Provider domain.
 *
 * MacFileProviderHost (fileproviderhost_mac.mm) talks to NSFileProviderManager
 * and dials the extension; LoopbackFileProviderHost (fileproviderhost_loopback.cpp)
 * uses a plain directory and records the calls, for tests.
 *
 * Main-thread only. Every completion is invoked exactly once, on the main
 * thread, possibly synchronously. An empty error string means success.
 */
class FileProviderHost : public QObject
{
    Q_OBJECT

public:
    enum class RemovalMode {
        RemoveAll,
        /// Keep items with unsynced local changes; their location is reported
        PreserveDirtyUserData
    };
    Q_ENUM(RemovalMode)

    using QObject::QObject;
    ~FileProviderHost() override = default;

    /** Adds the domain, or finds it already present.
     *
     * Does not dial the extension: after a successful addDomain() the caller
     * must call connectBackend(), also when re-adding a removed domain and to
     * recover from a failed removeDomain().
     */
    virtual void addDomain(const QString &displayName, std::function<void(const QString &error)> completion) = 0;

    /// Removes the domain. preservedPath is where kept data went, empty if none.
    virtual void removeDomain(RemovalMode mode, std::function<void(const QString &error, const QString &preservedPath)> completion) = 0;

    /// The user-visible root directory of the domain (under ~/Library/CloudStorage).
    virtual void domainRootPath(std::function<void(const QString &error, const QString &path)> completion) = 0;

    /** Serves backend to the extension.
     *
     * Call it after a successful addDomain(): at first setup, after re-adding a
     * removed domain, and after a failed removeDomain() (neither addDomain() nor
     * removeDomain() dials). The host dials the extension only on three
     * triggers: this call, the extension's bell, and reconnectDomain(). Each trigger makes at
     * most 3 attempts, with backoff, then stops until the next trigger; a bell
     * while a dial is in flight is coalesced into it. A connection that is
     * interrupted or invalidated emits backendDisconnected() and is not dialled
     * again until the next trigger. While disconnected, reportTransferProgress()
     * and requestExtensionTermination() do nothing.
     *
     * The backend is not owned and must stay valid until it is replaced or
     * connectBackend(nullptr) is called.
     */
    virtual void connectBackend(BackendService *backend) = 0;

    /// Tells the system that the contents of a container changed. The backend signals workingSetId() only.
    virtual void signalEnumerator(const QString &containerId) = 0;

    virtual void evictItem(const QString &id, std::function<void(const Error &error)> completion) = 0;
    virtual void requestDownload(const QString &id) = 0;

    /// Finder shows reason instead of errors; temporary: the domain comes back with reconnectDomain().
    virtual void disconnectDomain(const QString &reason, bool temporary) = 0;
    virtual void reconnectDomain() = 0;

    /// Makes the system retry the work that failed with code.
    virtual void signalErrorResolved(ErrorCode code) = 0;

    /// Forwards progress of a transfer to the extension.
    virtual void reportTransferProgress(const QString &transferId, qint64 completed, qint64 total) = 0;

    /// Asks the extension process to exit, e.g. after a protocol version mismatch.
    virtual void requestExtensionTermination(const QString &reason) = 0;

Q_SIGNALS:
    void backendConnected();
    void backendDisconnected();
};

/** Creates the host for a domain.
 *
 * Returns a LoopbackFileProviderHost when OWNCLOUD_FILEPROVIDER_TEST_ROOT is
 * set, else a MacFileProviderHost. domainId is the account uuid without braces.
 */
FileProviderHost *createFileProviderHost(const QString &domainId, QObject *parent);

} // namespace OCC::FileProvider
