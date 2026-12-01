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
#include <QUrl>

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
    /// The best of oc:checksums ("SHA1:abc..."), empty when the server has none.
    QByteArray checksumHeader;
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
 * a connection-level failure without an HTTP status (refused, host not found, TLS, proxy...) →
 * ServerUnreachable; anything else → CannotSynchronize. Our own cancellation is the caller's to map.
 */
Error errorForFailedRequest(QNetworkReply::NetworkError networkError, int httpStatus, bool timedOut, const QString &message);

/** Lists one remote directory (or stats one item) with a PROPFIND.
 *
 * Requests the property set of discoveryphase.cpp, and unlike DiscoverySingleDirectoryJob keeps
 * the first entry: the requested item itself ("self"), which carries its oc:id and etag.
 *
 * Hrefs in the reply are full server paths including the DAV prefix of davUrl (for a Space,
 * /dav/spaces/<id>); they are made relative to davUrl's path.
 *
 * finished() is emitted exactly once, on the main thread, never synchronously from start(); the job
 * then deletes itself. A child entry without an oc:id is skipped with a warning; a self entry
 * without one fails the listing. abort() emits finished() with Cancelled right away. Destroying a
 * running job emits nothing.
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
    QPointer<PropfindJob> _job;

    bool _haveSelf = false;
    RemoteItem _self;
    QList<RemoteItem> _children;
    QString _parseError;
    bool _done = false;
};

}

Q_DECLARE_METATYPE(OCC::FileProvider::RemoteItem)
