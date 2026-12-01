// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#import "fileproviderhost_mac.h"

#import "xpcbackendadapter_mac.h"

#import <FileProvider/FileProvider.h>
#import <Foundation/Foundation.h>

#include "theme.h"

#include <QCoreApplication>
#include <QLoggingCategory>
#include <QPointer>
#include <QTimer>

#include <notify.h>

#include <array>
#include <chrono>
#include <utility>

using namespace std::chrono_literals;
using namespace OCC;
using namespace OCC::FileProvider;

Q_LOGGING_CATEGORY(lcFpHost, "plugins.vfs.mac.host", QtInfoMsg)

namespace {

/// Attempts per trigger (connectBackend, bell, reconnectDomain).
constexpr int maxDialAttempts = 3;
/// The wait after failed attempt n (1-based) before attempt n + 1.
constexpr std::array<std::chrono::seconds, maxDialAttempts - 1> retryDelays = {1s, 2s};

/// OC_FP_TEAM_ID is empty for ad hoc builds.
constexpr bool hasTeam = sizeof(OC_FP_TEAM_ID) > 1;

MacFileProviderHostSeam &seam()
{
    static MacFileProviderHostSeam instance;
    return instance;
}

/// Posts call to the Qt main thread; dropped when there is no application any more.
void onMainThread(std::function<void()> call)
{
    if (auto *app = QCoreApplication::instance()) {
        QMetaObject::invokeMethod(app, std::move(call), Qt::QueuedConnection);
    }
}

NSError *hostError(const QString &message)
{
    return [NSError errorWithDomain:@"OCFPHostErrorDomain" code:1 userInfo:@{NSLocalizedDescriptionKey : message.toNSString()}];
}

/// Domain ids are account uuids; the system keeps per-domain data under them, so they must be one path component.
bool isSinglePathComponent(const QString &domainId)
{
    return !domainId.isEmpty() && domainId != QLatin1String(".") && domainId != QLatin1String("..") && !domainId.contains(QLatin1Char('/'))
        && !domainId.contains(QChar::Null);
}

QString invalidDomainIdError(const QString &domainId)
{
    return QStringLiteral("Invalid domain id \"%1\"").arg(domainId);
}

/** A message for the user; empty for no error.
 *
 * Main thread only (Theme). Completion handlers of the system run on other
 * queues: they carry the NSError over and call this there.
 */
QString describe(NSError *error)
{
    if (!error) {
        return {};
    }
    if ([error.domain isEqualToString:NSFileProviderErrorDomain]) {
        switch (error.code) {
        case NSFileProviderErrorProviderTranslocated:
            return MacFileProviderHost::tr("macOS does not allow %1 to provide virtual files while the app runs from a quarantined location. "
                                           "Move %1 to the Applications folder and start it again.")
                .arg(Theme::instance()->appNameGUI());
        case NSFileProviderErrorProviderNotFound:
            return MacFileProviderHost::tr("The File Provider extension of %1 was not found. Reinstall %1.").arg(Theme::instance()->appNameGUI());
        default:
            break;
        }
    }
    return QString::fromNSString(error.localizedDescription);
}

/// Main thread only, see describe().
Error toError(NSError *error)
{
    if (!error) {
        return {};
    }
    const bool noSuchItem = [error.domain isEqualToString:NSFileProviderErrorDomain] && error.code == NSFileProviderErrorNoSuchItem;
    return {noSuchItem ? ErrorCode::NoSuchItem : ErrorCode::CannotSynchronize, describe(error), {}};
}

/// For completion handlers on any queue: logs a failure on the main thread.
void logFailure(const char *what, NSError *error)
{
    if (error) {
        onMainThread([what, error] { qCWarning(lcFpHost) << what << "failed:" << describe(error); });
    }
}

NSString *peerRequirement()
{
    return [NSString stringWithFormat:@"anchor apple generic and identifier \"%@\" and certificate leaf[subject.OU] = \"%@\"",
                     @OC_FP_EXTENSION_BUNDLE_ID, @OC_FP_TEAM_ID];
}

/// The fallback route: the extension's service on the user-visible root URL.
void connectViaUserVisibleUrl(NSFileProviderManager *manager, NSString *serviceName, NSError *primaryError, MacFileProviderHostSeam::ConnectionDone done)
{
    onMainThread([primaryError] {
        qCInfo(lcFpHost) << "No connection from NSFileProviderManager's service:" << describe(primaryError) << "- trying the user-visible URL";
    });
    [manager getUserVisibleURLForItemIdentifier:NSFileProviderRootContainerItemIdentifier completionHandler:^(NSURL *url, NSError *urlError) {
        if (!url) {
            done(nil, urlError ? urlError : primaryError, "user-visible URL");
            return;
        }
        const BOOL scoped = [url startAccessingSecurityScopedResource];
        [[NSFileManager defaultManager]
            getFileProviderServicesForItemAtURL:url
                              completionHandler:^(NSDictionary<NSFileProviderServiceName, NSFileProviderService *> *services, NSError *servicesError) {
                                  NSFileProviderService *service = services[serviceName];
                                  if (!service) {
                                      if (scoped) {
                                          [url stopAccessingSecurityScopedResource];
                                      }
                                      done(nil, servicesError ? servicesError : hostError(QStringLiteral("The extension offers no service %1").arg(QString::fromNSString(serviceName))),
                                          "user-visible URL");
                                      return;
                                  }
                                  [service getFileProviderConnectionWithCompletionHandler:^(NSXPCConnection *connection, NSError *connectionError) {
                                      if (scoped) {
                                          [url stopAccessingSecurityScopedResource];
                                      }
                                      done(connection, connectionError, "user-visible URL");
                                  }];
                              }];
    }];
}

} // namespace

void OCC::FileProvider::setMacFileProviderHostSeam(MacFileProviderHostSeam newSeam)
{
    seam() = std::move(newSeam);
}

struct MacFileProviderHost::Private
{
    using ManagerCallback = std::function<void(NSFileProviderManager *manager, NSError *error)>;

    QString domainId;
    /// The system's domain, after addDomain or a lookup.
    NSFileProviderDomain *domain = nil;

    BackendService *backend = nullptr;
    OCFPBackendAdapter *adapter = nil;
    /// Pending (ping outstanding) or established.
    NSXPCConnection *connection = nil;
    /// The extension answered the ping on connection: backendConnected() was emitted.
    bool established = false;
    /// An attempt is in flight: obtaining a connection, or waiting for its ping reply; ended by success, failure or the attempt's watchdog.
    bool dialing = false;
    /// Attempts of the current trigger so far; 0: no trigger active.
    int attempt = 0;
    /// After removeDomain: no dialling until the domain is added again.
    bool removed = false;
    /// Bumped by every attempt and drop: callbacks of older attempts and connections are ignored.
    quint64 generation = 0;

    QTimer retryTimer;
    int bellToken = NOTIFY_TOKEN_INVALID;

    void stopBell()
    {
        if (bellToken != NOTIFY_TOKEN_INVALID) {
            notify_cancel(bellToken);
            bellToken = NOTIFY_TOKEN_INVALID;
        }
    }

    /// Calls callback on the main thread with the domain's manager, or nil and an error. Always calls it, also when q is gone.
    static void withManager(MacFileProviderHost *q, ManagerCallback callback)
    {
        if (!isSinglePathComponent(q->d->domainId)) {
            callback(nil, hostError(invalidDomainIdError(q->d->domainId)));
            return;
        }
        if (NSFileProviderDomain *domain = q->d->domain) {
            NSFileProviderManager *manager = [NSFileProviderManager managerForDomain:domain];
            callback(manager, manager ? nil : hostError(QStringLiteral("No File Provider manager for domain %1").arg(q->d->domainId)));
            return;
        }
        QPointer<MacFileProviderHost> host(q);
        const QString domainId = q->d->domainId;
        NSString *identifier = domainId.toNSString();
        [NSFileProviderManager getDomainsWithCompletionHandler:^(NSArray<NSFileProviderDomain *> *domains, NSError *error) {
            NSFileProviderDomain *found = nil;
            for (NSFileProviderDomain *domain in domains) {
                if ([domain.identifier isEqualToString:identifier]) {
                    found = domain;
                }
            }
            onMainThread([host, found, error, domainId, callback] {
                if (host && found) {
                    host->d->domain = found;
                }
                NSFileProviderManager *manager = found ? [NSFileProviderManager managerForDomain:found] : nil;
                callback(manager,
                    manager ? nil
                        : error ? error
                                : hostError(QStringLiteral("The File Provider domain %1 is not registered").arg(domainId)));
            });
        }];
    }

    /// Ruling 1: NSFileProviderManager's service on the root container first, the user-visible URL as fallback.
    static void obtainSystemConnection(MacFileProviderHost *q, MacFileProviderHostSeam::ConnectionDone done)
    {
        withManager(q, [done](NSFileProviderManager *manager, NSError *error) {
            if (!manager) {
                done(nil, error, "NSFileProviderManager service");
                return;
            }
            NSString *serviceName = OCFPServiceName(@OC_FP_EXTENSION_BUNDLE_ID);
            [manager getServiceWithName:serviceName
                         itemIdentifier:NSFileProviderRootContainerItemIdentifier
                      completionHandler:^(NSFileProviderService *service, NSError *serviceError) {
                          if (!service) {
                              connectViaUserVisibleUrl(manager, serviceName,
                                  serviceError ? serviceError : hostError(QStringLiteral("No service %1").arg(QString::fromNSString(serviceName))), done);
                              return;
                          }
                          [service getFileProviderConnectionWithCompletionHandler:^(NSXPCConnection *connection, NSError *connectionError) {
                              if (connection) {
                                  done(connection, nil, "NSFileProviderManager service");
                              } else {
                                  connectViaUserVisibleUrl(manager, serviceName, connectionError, done);
                              }
                          }];
                      }];
        });
    }

    /// Serves the adapter on a connection from the extension's service and pings it.
    static void attach(MacFileProviderHost *q, NSXPCConnection *connection)
    {
        auto *d = q->d.get();
        if (hasTeam) {
            [connection setCodeSigningRequirement:peerRequirement()];
        } else {
            qCWarning(lcFpHost) << "The extension's code signature is not checked: no development team (ad hoc build)";
        }
        connection.exportedInterface = Xpc::backendInterface();
        connection.exportedObject = d->adapter;
        connection.remoteObjectInterface = Xpc::extensionInterface();

        QPointer<MacFileProviderHost> host(q);
        const quint64 generation = d->generation;
        auto lost = ^(const char *how) {
            onMainThread([host, generation, how] {
                if (host) {
                    host->connectionLost(generation, how);
                }
            });
        };
        connection.interruptionHandler = ^{
            lost("interrupted");
        };
        connection.invalidationHandler = ^{
            lost("invalidated");
        };
        [connection resume];
        d->connection = connection;

        // A connection to an anonymous listener is established by the first message from the dialling side;
        // until then the extension can't call the backend. The reply also proves that the peer accepted us.
        id<OCFPExtensionProtocol> extension = [connection remoteObjectProxyWithErrorHandler:^(NSError *) {
            lost("refused");
        }];
        [extension pingWithReply:^{
            onMainThread([host, generation] {
                if (!host || host->d->generation != generation || !host->d->connection) {
                    return;
                }
                auto *hd = host->d.get();
                hd->established = true;
                hd->dialing = false;
                hd->attempt = 0;
                qCInfo(lcFpHost) << "Connected to the extension of domain" << hd->domainId;
                Q_EMIT host->backendConnected();
            });
        }];
    }
};

MacFileProviderHost::MacFileProviderHost(const QString &domainId, QObject *parent)
    : FileProviderHost(parent)
    , d(std::make_unique<Private>())
{
    d->domainId = domainId;
    d->retryTimer.setSingleShot(true);
    // a coarse timer may fire up to 5 % early
    d->retryTimer.setTimerType(Qt::PreciseTimer);
    connect(&d->retryTimer, &QTimer::timeout, this, &MacFileProviderHost::attemptDial);
}

MacFileProviderHost::~MacFileProviderHost()
{
    d->stopBell();
    // calls already posted by the adapter answer ServerUnreachable from now on
    [d->adapter setBackend:nullptr];
    ++d->generation;
    [d->connection invalidate];
}

void MacFileProviderHost::addDomain(const QString &displayName, std::function<void(const QString &error)> completion)
{
    if (!isSinglePathComponent(d->domainId)) {
        qCWarning(lcFpHost) << "Refusing to add domain" << d->domainId << ": not a single path component";
        completion(invalidDomainIdError(d->domainId));
        return;
    }
    NSFileProviderDomain *domain = [[NSFileProviderDomain alloc] initWithIdentifier:d->domainId.toNSString() displayName:displayName.toNSString()];
    QPointer<MacFileProviderHost> host(this);
    [NSFileProviderManager addDomain:domain completionHandler:^(NSError *error) {
        onMainThread([host, domain, error, completion] {
            const QString message = describe(error);
            if (!message.isEmpty()) {
                qCWarning(lcFpHost) << "Adding the domain failed:" << message;
            } else if (host) {
                host->d->domain = domain;
                host->d->removed = false;
            }
            completion(message);
        });
    }];
}

void MacFileProviderHost::removeDomain(RemovalMode mode, std::function<void(const QString &error, const QString &preservedPath)> completion)
{
    if (!isSinglePathComponent(d->domainId)) {
        completion(invalidDomainIdError(d->domainId), {});
        return;
    }
    NSFileProviderDomainRemovalMode sdkMode = NSFileProviderDomainRemovalModeRemoveAll;
    switch (mode) {
    case RemovalMode::RemoveAll:
        sdkMode = NSFileProviderDomainRemovalModeRemoveAll;
        break;
    case RemovalMode::PreserveDirtyUserData:
        sdkMode = NSFileProviderDomainRemovalModePreserveDirtyUserData;
        break;
    }

    // no dialling while the domain goes away
    d->removed = true;
    d->retryTimer.stop();
    d->attempt = 0;

    QPointer<MacFileProviderHost> host(this);
    NSString *identifier = d->domainId.toNSString();
    auto finish = [host, completion](NSError *error, const QString &preservedPath) {
        const QString message = describe(error);
        if (host) {
            if (message.isEmpty()) {
                host->d->domain = nil;
            } else {
                qCWarning(lcFpHost) << "Removing the domain failed:" << message;
                host->d->removed = false;
            }
        }
        completion(message, preservedPath);
    };
    [NSFileProviderManager getDomainsWithCompletionHandler:^(NSArray<NSFileProviderDomain *> *domains, NSError *listError) {
        if (listError) {
            onMainThread([finish, listError] { finish(listError, {}); });
            return;
        }
        NSFileProviderDomain *found = nil;
        for (NSFileProviderDomain *domain in domains) {
            if ([domain.identifier isEqualToString:identifier]) {
                found = domain;
            }
        }
        if (!found) {
            onMainThread([finish, identifier] {
                qCInfo(lcFpHost) << "Domain" << QString::fromNSString(identifier) << "was not registered";
                finish(nil, {});
            });
            return;
        }
        [NSFileProviderManager removeDomain:found mode:sdkMode completionHandler:^(NSURL *preservedLocation, NSError *error) {
            const QString preserved = preservedLocation ? QString::fromNSString(preservedLocation.path) : QString();
            onMainThread([finish, error, preserved] { finish(error, preserved); });
        }];
    }];

    // last: emits backendDisconnected()
    dropConnection();
}

void MacFileProviderHost::domainRootPath(std::function<void(const QString &error, const QString &path)> completion)
{
    Private::withManager(this, [completion](NSFileProviderManager *manager, NSError *error) {
        if (!manager) {
            completion(describe(error), {});
            return;
        }
        [manager getUserVisibleURLForItemIdentifier:NSFileProviderRootContainerItemIdentifier completionHandler:^(NSURL *url, NSError *urlError) {
            QString path = url.isFileURL ? QString::fromNSString(url.path) : QString();
            if (!path.isEmpty() && !path.endsWith(QLatin1Char('/'))) {
                path += QLatin1Char('/');
            }
            onMainThread([completion, urlError, path] {
                const QString message = !path.isEmpty() ? QString() : urlError ? describe(urlError) : QStringLiteral("The domain has no user-visible root");
                completion(message, path);
            });
        }];
    });
}

void MacFileProviderHost::connectBackend(BackendService *backend)
{
    d->backend = backend;
    [d->adapter setBackend:backend];

    if (!backend) {
        d->stopBell();
        d->retryTimer.stop();
        d->attempt = 0;
        // last: emits backendDisconnected()
        dropConnection();
        return;
    }

    if (!d->adapter) {
        d->adapter = [[OCFPBackendAdapter alloc] initWithBackend:backend];
    }

    if (d->bellToken == NOTIFY_TOKEN_INVALID) {
        const QString bellName = seam().bellName.isEmpty() ? QString::fromNSString(OCFPBellName(@OC_FP_APP_GROUP)) : seam().bellName;
        const QByteArray bell = bellName.toUtf8();
        QPointer<MacFileProviderHost> host(this);
        const uint32_t status = notify_register_dispatch(bell.constData(), &d->bellToken, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^(int) {
            onMainThread([host] {
                if (host) {
                    host->trigger("the extension rang the bell");
                }
            });
        });
        if (status != NOTIFY_STATUS_OK) {
            qCWarning(lcFpHost) << "Could not observe" << bell << "status" << status;
            d->bellToken = NOTIFY_TOKEN_INVALID;
        }
    }

    trigger("connectBackend");
}

void MacFileProviderHost::signalEnumerator(const QString &containerId)
{
    Private::withManager(this, [containerId](NSFileProviderManager *manager, NSError *error) {
        if (!manager) {
            qCWarning(lcFpHost) << "Cannot signal" << containerId << describe(error);
            return;
        }
        [manager signalEnumeratorForContainerItemIdentifier:containerId.toNSString() completionHandler:^(NSError *signalError) {
            logFailure("signalEnumerator", signalError);
        }];
    });
}

void MacFileProviderHost::evictItem(const QString &id, std::function<void(const Error &error)> completion)
{
    Private::withManager(this, [id, completion](NSFileProviderManager *manager, NSError *error) {
        if (!manager) {
            completion({ErrorCode::CannotSynchronize, describe(error), {}});
            return;
        }
        [manager evictItemWithIdentifier:id.toNSString() completionHandler:^(NSError *evictError) {
            onMainThread([completion, evictError] { completion(toError(evictError)); });
        }];
    });
}

void MacFileProviderHost::requestDownload(const QString &id)
{
    Private::withManager(this, [id](NSFileProviderManager *manager, NSError *error) {
        if (!manager) {
            qCWarning(lcFpHost) << "Cannot request a download of" << id << describe(error);
            return;
        }
        [manager requestDownloadForItemWithIdentifier:id.toNSString()
                                       requestedRange:NSMakeRange(NSNotFound, 0)
                                    completionHandler:^(NSError *downloadError) {
                                        logFailure("requestDownload", downloadError);
                                    }];
    });
}

void MacFileProviderHost::disconnectDomain(const QString &reason, bool temporary)
{
    Private::withManager(this, [reason, temporary](NSFileProviderManager *manager, NSError *error) {
        if (!manager) {
            qCWarning(lcFpHost) << "Cannot disconnect the domain" << describe(error);
            return;
        }
        const NSFileProviderManagerDisconnectionOptions options = temporary ? NSFileProviderManagerDisconnectionOptionsTemporary : 0;
        [manager disconnectWithReason:reason.toNSString()
                              options:options
                    completionHandler:^(NSError *disconnectError) {
                        logFailure("disconnect", disconnectError);
                    }];
    });
}

void MacFileProviderHost::reconnectDomain()
{
    QPointer<MacFileProviderHost> host(this);
    Private::withManager(this, [host](NSFileProviderManager *manager, NSError *error) {
        if (!manager) {
            qCWarning(lcFpHost) << "Cannot reconnect the domain" << describe(error);
            return;
        }
        [manager reconnectWithCompletionHandler:^(NSError *reconnectError) {
            onMainThread([host, reconnectError] {
                if (reconnectError) {
                    qCWarning(lcFpHost) << "reconnect failed:" << describe(reconnectError);
                }
                if (host) {
                    host->trigger("reconnectDomain");
                }
            });
        }];
    });
}

void MacFileProviderHost::signalErrorResolved(ErrorCode code)
{
    // the errors signalErrorResolved: supports
    NSInteger sdkCode = 0;
    switch (code) {
    case ErrorCode::NotAuthenticated:
        sdkCode = NSFileProviderErrorNotAuthenticated;
        break;
    case ErrorCode::InsufficientQuota:
        sdkCode = NSFileProviderErrorInsufficientQuota;
        break;
    case ErrorCode::ServerUnreachable:
        sdkCode = NSFileProviderErrorServerUnreachable;
        break;
    case ErrorCode::CannotSynchronize:
        sdkCode = NSFileProviderErrorCannotSynchronize;
        break;
    case ErrorCode::ExcludedFromSync:
        sdkCode = NSFileProviderErrorExcludedFromSync;
        break;
    default:
        qCWarning(lcFpHost) << "signalErrorResolved is not supported for error code" << static_cast<int>(code);
        return;
    }
    Private::withManager(this, [sdkCode](NSFileProviderManager *manager, NSError *error) {
        if (!manager) {
            qCWarning(lcFpHost) << "Cannot signal a resolved error" << describe(error);
            return;
        }
        [manager signalErrorResolved:[NSError errorWithDomain:NSFileProviderErrorDomain code:sdkCode userInfo:nil]
                   completionHandler:^(NSError *signalError) {
                       logFailure("signalErrorResolved", signalError);
                   }];
    });
}

void MacFileProviderHost::reportTransferProgress(const QString &transferId, qint64 completed, qint64 total)
{
    if (!d->established) {
        return;
    }
    id<OCFPExtensionProtocol> extension = [d->connection remoteObjectProxyWithErrorHandler:^(NSError *error) {
        logFailure("transferProgress", error);
    }];
    [extension transferProgressForTransferId:transferId.toNSString() completed:completed total:total];
}

void MacFileProviderHost::requestExtensionTermination(const QString &reason)
{
    if (!d->established) {
        return;
    }
    qCInfo(lcFpHost) << "Asking the extension to exit:" << reason;
    id<OCFPExtensionProtocol> extension = [d->connection remoteObjectProxyWithErrorHandler:^(NSError *error) {
        logFailure("terminate", error);
    }];
    [extension terminateWithReason:reason.toNSString()];
}

void MacFileProviderHost::trigger(const char *why)
{
    if (!d->backend || d->removed || d->established) {
        return;
    }
    if (d->dialing || d->retryTimer.isActive()) {
        qCInfo(lcFpHost) << "Dial request (" << why << ") coalesced into the dial in flight";
        return;
    }
    qCInfo(lcFpHost) << "Dialling the extension:" << why;
    d->attempt = 0;
    attemptDial();
}

void MacFileProviderHost::attemptDial()
{
    if (!d->backend || d->removed || d->connection) {
        d->attempt = 0;
        return;
    }
    ++d->attempt;
    d->dialing = true;
    const quint64 generation = ++d->generation;
    QPointer<MacFileProviderHost> host(this);

    // One watchdog per attempt, covering obtaining the connection and its ping reply: a system
    // completion that never fires must not keep the attempt in flight (and coalesce every later trigger).
    // A late completion of this attempt is then ignored by the generation check, and its connection invalidated.
    QTimer::singleShot(seam().attemptTimeout, Qt::PreciseTimer, this, [this, generation] {
        if (d->generation == generation && !d->established) {
            attemptFailed(generation, QStringLiteral("timed out"));
        }
    });

    MacFileProviderHostSeam::ConnectionDone done = [host, generation](NSXPCConnection *connection, NSError *error, const char *route) {
        onMainThread([host, generation, connection, error, route] {
            if (!host || host->d->generation != generation) {
                [connection invalidate];
                return;
            }
            if (!connection) {
                host->attemptFailed(generation, describe(error));
                return;
            }
            qCInfo(lcFpHost) << "Got a connection to the extension through the" << route;
            Private::attach(host, connection);
        });
    };
    if (seam().obtainConnection) {
        seam().obtainConnection(done);
    } else {
        Private::obtainSystemConnection(this, done);
    }
}

void MacFileProviderHost::attemptFailed(quint64 generation, const QString &why)
{
    if (generation != d->generation) {
        return;
    }
    qCWarning(lcFpHost) << "Connecting to the extension failed, attempt" << d->attempt << "of" << maxDialAttempts << ":" << why;
    // not established: emits nothing
    dropConnection();
    if (d->attempt < maxDialAttempts && d->backend && !d->removed) {
        d->retryTimer.start(retryDelays[static_cast<size_t>(d->attempt - 1)]);
    } else {
        qCWarning(lcFpHost) << "Not dialling again until the extension rings the bell or the domain is reconnected";
        d->attempt = 0;
    }
}

void MacFileProviderHost::connectionLost(quint64 generation, const char *how)
{
    if (generation != d->generation) {
        return;
    }
    if (!d->established) {
        // still part of the attempt
        attemptFailed(generation, QStringLiteral("the connection was %1").arg(QLatin1String(how)));
        return;
    }
    qCInfo(lcFpHost) << "The connection to the extension was" << how << "- waiting for the next bell";
    // last: emits backendDisconnected()
    dropConnection();
}

void MacFileProviderHost::dropConnection()
{
    ++d->generation;
    d->dialing = false;
    if (!d->connection) {
        return;
    }
    NSXPCConnection *connection = d->connection;
    const bool wasEstablished = std::exchange(d->established, false);
    d->connection = nil;
    [connection invalidate];
    if (wasEstablished) {
        Q_EMIT backendDisconnected();
    }
}
