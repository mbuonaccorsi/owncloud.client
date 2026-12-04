// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "remotelisting.h"

#include "account.h"
#include "common/checksums.h"
#include "common/utility.h"
#include "creds/abstractcredentials.h"
#include "jobqueue.h"

#include <QLoggingCategory>

#include <algorithm>

using namespace OCC;
using namespace OCC::FileProvider;

Q_LOGGING_CATEGORY(lcFpListing, "plugins.vfs.mac.listing", QtInfoMsg)

namespace {

QString trimSlashes(const QString &path)
{
    qsizetype begin = 0;
    qsizetype end = path.size();
    while (begin < end && path.at(begin) == QLatin1Char('/')) {
        ++begin;
    }
    while (end > begin && path.at(end - 1) == QLatin1Char('/')) {
        --end;
    }
    return path.mid(begin, end - begin);
}

// A copy of propertyMapToRemoteInfo() in discoveryphase.cpp (file-static there), into a RemoteItem.
void propertyMapToRemoteItem(const QMap<QString, QString> &map, RemoteItem &result)
{
    if (auto it = Utility::optionalFind(map, QStringLiteral("resourcetype"))) {
        result.isDir = it->value().contains(QStringLiteral("collection"));
    }
    if (auto it = Utility::optionalFind(map, QStringLiteral("getlastmodified"))) {
        const auto date = Utility::parseRFC1123Date(**it);
        if (date.isValid()) {
            result.mtime = date.toSecsSinceEpoch();
        } else {
            qCWarning(lcFpListing) << "Unparsable getlastmodified" << **it;
        }
    }
    if (auto it = Utility::optionalFind(map, QStringLiteral("getcontentlength"))) {
        // See #4573, sometimes negative size values are returned
        result.size = std::max<int64_t>(0, it->value().toLongLong());
    }
    if (auto it = Utility::optionalFind(map, QStringLiteral("getetag"))) {
        result.etag = Utility::normalizeEtag(it->value());
    }
    if (auto it = Utility::optionalFind(map, QStringLiteral("id"))) {
        result.id = it->value();
    }
    if (auto it = Utility::optionalFind(map, QStringLiteral("checksums"))) {
        result.checksums = it->value().toUtf8();
        result.checksumHeader = findBestChecksum(result.checksums);
    }
    if (auto it = Utility::optionalFind(map, QStringLiteral("permissions"))) {
        result.perms = RemotePermissions::fromServerString(it->value());
    }
    if (auto it = Utility::optionalFind(map, QStringLiteral("share-types"))) {
        const QString &value = it->value();
        if (!value.isEmpty()) {
            if (!map.contains(QStringLiteral("permissions"))) {
                qCWarning(lcFpListing) << "Server returned a share type, but no permissions?";
            } else {
                // As in discovery: shared with or by the user, piggy-backed on the permissions
                result.perms.setPermission(RemotePermissions::IsShared);
            }
        }
    }
    if (result.isDir) {
        result.size = 0;
    }
    result.shared = result.perms.hasPermission(RemotePermissions::IsShared);
}

}

namespace OCC::FileProvider {

Error errorForFailedRequest(QNetworkReply::NetworkError networkError, int httpStatus, bool timedOut, const QString &message)
{
    if (timedOut) {
        return {ErrorCode::ServerUnreachable, message, {}};
    }
    switch (httpStatus) {
    case 401:
        return {ErrorCode::NotAuthenticated, message, {}};
    case 403:
        return {ErrorCode::NotPermitted, message, {}};
    case 404:
    case 410:
        return {ErrorCode::NoSuchItem, message, {}};
    case 412:
        return {ErrorCode::VersionConflict, message, {}};
    case 502:
    case 503:
    case 504:
        return {ErrorCode::ServerUnreachable, message, {}};
    case 507:
        return {ErrorCode::InsufficientQuota, message, {}};
    default:
        break;
    }
    if (httpStatus >= 300 && httpStatus < 400) {
        // unsupported redirect: captive portal, login page, misconfigured proxy
        return {ErrorCode::ServerUnreachable, message, {}};
    }
    if (networkError == QNetworkReply::AuthenticationRequiredError) {
        return {ErrorCode::NotAuthenticated, message, {}};
    }
    if (httpStatus == 0 && networkError > QNetworkReply::NoError && networkError <= QNetworkReply::UnknownProxyError) {
        // no HTTP reply at all: connection refused, host not found, TLS, proxy...
        return {ErrorCode::ServerUnreachable, message, {}};
    }
    return {ErrorCode::CannotSynchronize, message, {}};
}

bool credentialsPending(Account *account)
{
    if (!account) {
        return false;
    }
    if (account->jobQueue()->isBlocked()) {
        return true;
    }
    const auto credentials = account->credentials();
    return credentials && !credentials->ready();
}

std::chrono::milliseconds watchdogInterval(std::chrono::seconds networkTimeout)
{
    return 2 * networkTimeout;
}

}

namespace {

/// A PropfindJob that knows its current reply, to tell a job parked in the JobQueue (its reply
/// finished, no finishedSignal yet) from one that is running or not sent yet.
class ListingPropfindJob : public PropfindJob
{
public:
    using PropfindJob::PropfindJob;

    bool isParked() const { return _currentReply && _currentReply->isFinished(); }

protected:
    void newReplyHook(QNetworkReply *reply) override
    {
        PropfindJob::newReplyHook(reply);
        _currentReply = reply;
    }

private:
    QPointer<QNetworkReply> _currentReply;
};

// marks code running inside a signal of the network job or the credentials
class JobCallbackScope
{
public:
    JobCallbackScope(QObject *owner, int &depth)
        : _owner(owner)
        , _depth(depth)
    {
        ++_depth;
    }
    ~JobCallbackScope()
    {
        // a finished() slot may have destroyed the owner
        if (_owner) {
            --_depth;
        }
    }

private:
    QPointer<QObject> _owner;
    int &_depth;
};

}

RemoteListingJob::RemoteListingJob(Account *account, const QUrl &davUrl, const QString &relPath, PropfindJob::Depth depth, QObject *parent)
    : QObject(parent)
    , _account(account)
    , _davUrl(davUrl)
    , _relPath(trimSlashes(relPath))
    , _depth(depth)
    , _timeout(AbstractNetworkJob::httpTimeout)
{
}

RemoteListingJob::~RemoteListingJob()
{
    // emits nothing: we disconnect first
    disconnect(_authFailedConnection);
    if (_watchdog) {
        _watchdog->disconnect(this);
        _watchdog->deleteLater();
    }
    if (_job) {
        _job->disconnect(this);
        _job->abort();
        if (_jobCallbackDepth > 0) {
            _job->deleteLater();
        } else {
            delete _job.data();
        }
    }
}

void RemoteListingJob::setTimeout(std::chrono::seconds timeout)
{
    _timeout = timeout;
}

QList<QByteArray> RemoteListingJob::properties()
{
    // discoveryphase.cpp:278-290; data-fingerprint is only used by the sync engine
    return {
        "resourcetype",
        "getlastmodified",
        "getcontentlength",
        "getetag",
        "http://owncloud.org/ns:id",
        "http://owncloud.org/ns:downloadURL",
        "http://owncloud.org/ns:dDC",
        "http://owncloud.org/ns:permissions",
        "http://owncloud.org/ns:checksums",
        "http://owncloud.org/ns:share-types",
    };
}

void RemoteListingJob::start()
{
    Q_ASSERT(!_job && !_done);
    if (!_account) {
        // keep finished() out of start()
        QMetaObject::invokeMethod(
            this, [this] { finish({ErrorCode::ServerUnreachable, tr("The account was deleted before the listing could start"), {}}); },
            Qt::QueuedConnection);
        return;
    }

    _job = new ListingPropfindJob(_account, _davUrl, _relPath, _depth);
    _job->setTimeout(_timeout);
    _job->setProperties(properties());
    connect(_job, &PropfindJob::directoryListingIterated, this, [this](const QString &href, const QMap<QString, QString> &properties) {
        const JobCallbackScope scope(this, _jobCallbackDepth);
        onEntry(href, properties);
    });
    connect(_job, &PropfindJob::finishedWithoutError, this, [this] {
        const JobCallbackScope scope(this, _jobCallbackDepth);
        onFinishedWithoutError();
    });
    connect(_job, &PropfindJob::finishedWithError, this, [this] {
        const JobCallbackScope scope(this, _jobCallbackDepth);
        onFinishedWithError();
    });
    // AbstractNetworkJob deletes itself without finishedSignal when the account is gone mid-way
    // or when aborted before it was ever sent (queued for credentials, then JobQueue::clear())
    connect(_job, &QObject::destroyed, this, [this] {
        const JobCallbackScope scope(this, _jobCallbackDepth);
        if (credentialsPending(_account)) {
            finish({ErrorCode::NotAuthenticated, tr("The listing is waiting for credentials"), {}});
        } else {
            finish({ErrorCode::ServerUnreachable, tr("The listing was interrupted"), {}});
        }
    });

    // A job parked in the JobQueue for a credential refresh emits nothing until the refresh ends,
    // and nothing at all when JobQueue::clear() drops it: never rely on the job finishing.
    if (auto credentials = _account->credentials()) {
        // Emitted for every failed refresh attempt, also a transient one that schedules another
        // (Credentials::handleRefreshError), after Account has run JobQueue::clear(): only a job
        // parked for the refresh is dead now. A running one carries on; one queued before it was
        // sent is deleted by JobQueue::clear() and ends in the destroyed() handler.
        _authFailedConnection = connect(credentials, &AbstractCredentials::authenticationFailed, this, [this] {
            // may be emitted from inside a network job's slotFinished: the job is deleted later
            const JobCallbackScope scope(this, _jobCallbackDepth);
            if (!_job || !static_cast<ListingPropfindJob *>(_job.data())->isParked()) {
                return;
            }
            const auto credentials = _account ? _account->credentials() : nullptr;
            if (credentials && credentials->ready()) {
                // a transient refresh failure, another refresh is scheduled
                finish({ErrorCode::ServerUnreachable, tr("The credentials could not be refreshed"), {}});
            } else {
                // signed out (Credentials::finishFailedRefresh forgets the credentials first)
                finish({ErrorCode::NotAuthenticated, tr("The credentials were rejected"), {}});
            }
        });
    }
    _watchdog = new QTimer;
    _watchdog->setSingleShot(true);
    _watchdog->setInterval(watchdogInterval(_timeout));
    connect(_watchdog, &QTimer::timeout, this, [this] {
        qCWarning(lcFpListing) << "Listing" << _relPath << "didn't finish within" << _watchdog->interval() << "ms";
        if (credentialsPending(_account)) {
            finish({ErrorCode::NotAuthenticated, tr("The listing is waiting for credentials"), {}});
        } else {
            finish({ErrorCode::ServerUnreachable, tr("Connection timed out"), {}});
        }
    });
    _watchdog->start();

    _job->start();
}

void RemoteListingJob::abort()
{
    finish({ErrorCode::Cancelled, tr("The listing was cancelled"), {}});
}

void RemoteListingJob::onEntry(const QString &href, const QMap<QString, QString> &properties)
{
    if (!_parseError.isEmpty()) {
        return;
    }

    // the href is the full, percent-decoded server path without a trailing slash
    QString basePath = _davUrl.path();
    while (basePath.endsWith(QLatin1Char('/'))) {
        basePath.chop(1);
    }
    QString relative;
    if (href == basePath) {
        // relative stays empty: the base URL itself
    } else if (href.startsWith(basePath + QLatin1Char('/'))) {
        relative = trimSlashes(href.mid(basePath.size()));
    } else {
        _parseError = tr("Server error: unexpected path %1 in the listing of %2").arg(href, _davUrl.path());
        qCWarning(lcFpListing) << _parseError;
        return;
    }

    RemoteItem item;
    item.name = relative.mid(relative.lastIndexOf(QLatin1Char('/')) + 1);
    propertyMapToRemoteItem(properties, item);

    if (!_haveSelf) {
        // the first entry is the requested item itself
        _haveSelf = true;
        if (relative != _relPath) {
            qCWarning(lcFpListing) << "First entry" << relative << "isn't the requested" << _relPath;
        }
        if (item.id.isEmpty()) {
            _parseError = tr("Server error: no file id for %1").arg(href);
            qCWarning(lcFpListing) << _parseError;
            return;
        }
        _self = std::move(item);
        return;
    }

    if (item.id.isEmpty()) {
        qCWarning(lcFpListing) << "Skipping" << href << "without a file id";
        return;
    }
    _children.append(std::move(item));
}

void RemoteListingJob::onFinishedWithoutError()
{
    if (!_parseError.isEmpty()) {
        finish({ErrorCode::CannotSynchronize, _parseError, {}});
    } else if (!_haveSelf) {
        // as in DiscoverySingleDirectoryJob: a 207 without a single response
        finish({ErrorCode::CannotSynchronize, tr("Server error: PROPFIND reply is not XML formatted!"), {}});
    } else {
        finish({});
    }
}

void RemoteListingJob::onFinishedWithError()
{
    auto reply = _job->reply();
    const int httpStatus = _job->httpStatusCode();
    if (reply->error() == QNetworkReply::NoError && httpStatus >= 300 && httpStatus < 400) {
        // the AccessManager doesn't follow redirects
        finish(errorForFailedRequest(QNetworkReply::NoError, httpStatus, false,
            tr("Unexpected reply %1 from the server (Location: %2)").arg(QString::number(httpStatus), QString::fromUtf8(reply->rawHeader("Location")))));
        return;
    }
    if (reply->error() == QNetworkReply::NoError) {
        // a 2xx that isn't a parsable 207 multistatus, as in DiscoverySingleDirectoryJob
        QString msg;
        if (httpStatus != 207 || !reply->header(QNetworkRequest::ContentTypeHeader).toString().contains(QLatin1String("application/xml; charset=utf-8"))) {
            msg = tr("Server error: PROPFIND reply is not XML formatted!");
        } else {
            msg = tr("Server error: the PROPFIND reply could not be parsed");
        }
        finish({ErrorCode::CannotSynchronize, msg, {}});
        return;
    }
    finish(errorForFailedRequest(reply->error(), _job->httpStatusCode(), _job->timedOut(), _job->errorString()));
}

void RemoteListingJob::finish(const Error &error)
{
    if (_done) {
        return;
    }
    _done = true;

    disconnect(_authFailedConnection);
    if (_watchdog) {
        // we may be inside its timeout()
        _watchdog->disconnect(this);
        _watchdog->stop();
        _watchdog->deleteLater();
        _watchdog.clear();
    }
    if (_job) {
        QPointer<PropfindJob> job = _job;
        _job.clear();
        job->disconnect(this);
        // a running request ends now; a finished reply (e.g. a 401 parked in the JobQueue) ignores this
        job->abort();
        if (job) {
            if (_jobCallbackDepth > 0) {
                // inside the job's signal: deleting it there is a use after free
                job->deleteLater();
            } else {
                // at once, so that a parked job is gone from the JobQueue before it can be retried
                delete job.data();
            }
        }
    }

    // a finished() slot may delete us or our parent
    QPointer<RemoteListingJob> self(this);
    if (error) {
        qCInfo(lcFpListing) << "Listing" << _relPath << "failed:" << static_cast<int>(error.code) << error.message;
        Q_EMIT finished(error, {}, {});
    } else {
        Q_EMIT finished(error, _self, _children);
    }
    if (self) {
        deleteLater();
    }
}
