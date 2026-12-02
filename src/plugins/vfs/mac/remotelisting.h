// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include "fptypes.h"

#include "common/remotepermissions.h"
#include "networkjobs.h"

#include <QList>
#include <QMap>
#include <QNetworkReply>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimer>
#include <QUrl>

#include <chrono>

namespace OCC {
class Account;
}

namespace OCC::FileProvider {

/** One entry of a PROPFIND reply.
 *
 * Mapped like propertyMapToRemoteInfo() in discoveryphase.cpp (a copy, that one is file-static).
 */
struct RemoteItem
{
    /// oc:id
    QString id;
    /// The last path segment; empty for the self entry of the base URL itself (a Space root).
    QString name;
    /// getetag, normalised (no quotes, no -gzip suffix)
    QString etag;
    /// The best of oc:checksums ("SHA1:abc..."), empty when the server has none. This is the checksum
    /// to store (contentVersion); a download's transmission checksum must not be written into the
    /// store's checksum column.
    QByteArray checksumHeader;
    /// oc:checksums as the server sent it (every type it has, e.g. "SHA1:... MD5:..."), empty when none.
    QByteArray checksums;
    /// oc:permissions; IsShared is added when oc:share-types is non-empty, as in discovery.
    RemotePermissions perms;
    /// getcontentlength, never negative; 0 for directories.
    qint64 size = 0;
    /// getlastmodified, seconds since the epoch; 0 when missing or unparsable.
    qint64 mtime = 0;
    bool isDir = false;
    /// perms has IsShared: shared with or by the user.
    bool shared = false;
};

/** The Error for a failed request (shared by the listing and the transfers).
 *
 * timedOut → ServerUnreachable; 401 → NotAuthenticated; 404, 410 → NoSuchItem; 403 → NotPermitted;
 * 412 → VersionConflict; 507 → InsufficientQuota; 502, 503, 504 → ServerUnreachable;
 * 3xx (the AccessManager doesn't follow redirects: a captive portal or login page) → ServerUnreachable;
 * a connection-level failure without an HTTP status (refused, host not found, TLS, proxy...) →
 * ServerUnreachable; anything else → CannotSynchronize. Our own cancellation is the caller's to map.
 */
Error errorForFailedRequest(QNetworkReply::NetworkError networkError, int httpStatus, bool timedOut, const QString &message);

/// Whether the account waits for credentials: its JobQueue is blocked for a refresh, or its credentials aren't ready.
bool credentialsPending(Account *account);

/** How long a listing or transfer may go without finishing (listing) or progressing (transfer)
 * before its own watchdog ends it, whatever its network job does: twice the network timeout.
 *
 * A job parked in the JobQueue for a credential refresh emits nothing until the refresh ends, and
 * nothing at all when JobQueue::clear() drops it; the watchdog covers that time too.
 */
std::chrono::milliseconds watchdogInterval(std::chrono::seconds networkTimeout);

/** Lists one remote directory (or stats one item) with a PROPFIND.
 *
 * Requests the property set of discoveryphase.cpp, and unlike DiscoverySingleDirectoryJob keeps
 * the first entry: the requested item itself ("self"), which carries its oc:id and etag.
 *
 * Hrefs in the reply are full server paths including the DAV prefix of davUrl (for a Space,
 * /dav/spaces/<id>); they are made relative to davUrl's path.
 *
 * finished() is emitted exactly once, on the main thread, never synchronously from start(); the job
 * then deletes itself. A slot connected to finished() may delete the job or its parent.
 * A child entry without an oc:id is skipped with a warning; a self entry without one fails the
 * listing. A reply other than a parsable 207 fails: 3xx → ServerUnreachable (see
 * errorForFailedRequest()), other 2xx → CannotSynchronize. abort() emits finished() with Cancelled
 * right away. Destroying a running job emits nothing.
 *
 * Credentials: AbstractCredentials::authenticationFailed (every failed refresh attempt) ends a
 * listing parked in the JobQueue for that refresh: NotAuthenticated when the credentials are gone
 * (signed out), else ServerUnreachable; a running listing carries on.
 * A listing that hasn't finished after watchdogInterval(timeout()) ends with NotAuthenticated while
 * the account waits for credentials, else ServerUnreachable.
 */
class RemoteListingJob : public QObject
{
    Q_OBJECT
public:
    /// relPath is relative to davUrl, with or without leading and trailing slashes; "" is davUrl itself.
    RemoteListingJob(Account *account, const QUrl &davUrl, const QString &relPath, PropfindJob::Depth depth, QObject *parent = nullptr);
    ~RemoteListingJob() override;

    void start();
    void abort();

    /// The network timeout of the PROPFIND (and the base of the watchdog); before start(). Defaults to AbstractNetworkJob::httpTimeout.
    void setTimeout(std::chrono::seconds timeout);
    std::chrono::seconds timeout() const { return _timeout; }

    /// relPath as passed in, without leading and trailing slashes.
    QString relPath() const { return _relPath; }

    /// The properties requested (discoveryphase.cpp:278-290, without data-fingerprint).
    static QList<QByteArray> properties();

Q_SIGNALS:
    /// On error, self and children are empty. children is empty for PropfindJob::Depth::Zero.
    void finished(const FileProvider::Error &error, const FileProvider::RemoteItem &self, const QList<FileProvider::RemoteItem> &children);

private:
    void onEntry(const QString &href, const QMap<QString, QString> &properties);
    void onFinishedWithoutError();
    void onFinishedWithError();
    void finish(const Error &error);

    QPointer<Account> _account;
    const QUrl _davUrl;
    const QString _relPath;
    const PropfindJob::Depth _depth;
    /// not a child: a finished() slot may destroy us while the job is inside its own signal
    QPointer<PropfindJob> _job;
    QPointer<QTimer> _watchdog;
    QMetaObject::Connection _authFailedConnection;
    std::chrono::seconds _timeout;
    /// > 0 inside a signal of the network job or of the credentials: jobs are then deleted later
    int _jobCallbackDepth = 0;

    bool _haveSelf = false;
    RemoteItem _self;
    QList<RemoteItem> _children;
    QString _parseError;
    bool _done = false;
};

}

Q_DECLARE_METATYPE(OCC::FileProvider::RemoteItem)
