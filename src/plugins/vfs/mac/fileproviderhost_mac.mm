// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#import "fileproviderhost_mac.h"

#import "xpcbackendadapter_mac.h"

#import <FileProvider/FileProvider.h>
#import <Foundation/Foundation.h>

#include "theme.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QLoggingCategory>
#include <QPointer>
#include <QTimer>

#include <notify.h>

#include <algorithm>
#include <chrono>
#include <utility>

using namespace std::chrono_literals;
using namespace OCC;
using namespace OCC::FileProvider;

Q_LOGGING_CATEGORY(lcFpHost, "plugins.vfs.mac.host", QtInfoMsg)

namespace {

constexpr auto minRedialDelay = 1s;
constexpr auto maxRedialDelay = 60s;
/// A connection that lived this long was a good one: the next re-dial starts again at minRedialDelay.
constexpr auto stableConnection = 30s;

/// OC_FP_TEAM_ID is empty for ad hoc builds.
constexpr bool hasTeam = sizeof(OC_FP_TEAM_ID) > 1;

/// Posts call to the Qt main thread; dropped when there is no application any more.
void onMainThread(std::function<void()> call)
{
    if (auto *app = QCoreApplication::instance()) {
        QMetaObject::invokeMethod(app, std::move(call), Qt::QueuedConnection);
    }
}

/// A message for the user; empty for no error.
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

Error toError(NSError *error)
{
    if (!error) {
        return {};
    }
    const bool noSuchItem = [error.domain isEqualToString:NSFileProviderErrorDomain] && error.code == NSFileProviderErrorNoSuchItem;
    return {noSuchItem ? ErrorCode::NoSuchItem : ErrorCode::CannotSynchronize, describe(error), {}};
}

void logFailure(const char *what, NSError *error)
{
    if (error) {
        qCWarning(lcFpHost) << what << "failed:" << describe(error);
    }
}

NSString *peerRequirement()
{
    return [NSString stringWithFormat:@"anchor apple generic and identifier \"%@\" and certificate leaf[subject.OU] = \"%@\"",
                     @OC_FP_EXTENSION_BUNDLE_ID, @OC_FP_TEAM_ID];
}

} // namespace

struct MacFileProviderHost::Private
{
    using ManagerCallback = std::function<void(NSFileProviderManager *manager, const QString &error)>;

    QString domainId;
    /// The system's domain, after addDomain or a lookup.
    NSFileProviderDomain *domain = nil;

    BackendService *backend = nullptr;
    OCFPBackendAdapter *adapter = nil;
    NSXPCConnection *connection = nil;
    /// The extension answered the first ping on connection: backendConnected() was emitted.
    bool established = false;
    QElapsedTimer connectedSince;
    bool dialing = false;
    /// After removeDomain: no dialling until the domain is added again.
    bool removed = false;
    /// Bumped by every dial and drop: callbacks of older attempts and connections are ignored.
    quint64 generation = 0;

    QTimer redialTimer;
    std::chrono::seconds redialDelay = minRedialDelay;
    int bellToken = NOTIFY_TOKEN_INVALID;

    /// Calls callback on the main thread with the domain's manager, or nil and an error. Always calls it, also when q is gone.
    static void withManager(MacFileProviderHost *q, ManagerCallback callback)
    {
        if (NSFileProviderDomain *domain = q->d->domain) {
            NSFileProviderManager *manager = [NSFileProviderManager managerForDomain:domain];
            callback(manager, manager ? QString() : QStringLiteral("No File Provider manager for domain %1").arg(q->d->domainId));
            return;
        }
        QPointer<MacFileProviderHost> host(q);
        NSString *identifier = q->d->domainId.toNSString();
        [NSFileProviderManager getDomainsWithCompletionHandler:^(NSArray<NSFileProviderDomain *> *domains, NSError *error) {
            NSFileProviderDomain *found = nil;
            for (NSFileProviderDomain *domain in domains) {
                if ([domain.identifier isEqualToString:identifier]) {
                    found = domain;
                }
            }
            const QString message = found ? QString()
                : error                   ? describe(error)
                                          : QStringLiteral("The File Provider domain %1 is not registered").arg(QString::fromNSString(identifier));
            onMainThread([host, found, message, callback] {
                if (host && found) {
                    host->d->domain = found;
                }
                NSFileProviderManager *manager = found ? [NSFileProviderManager managerForDomain:found] : nil;
                callback(manager, manager ? QString() : message);
            });
        }];
    }

    /// Serves the adapter on a connection from the extension's service.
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
        // An interrupted connection to an anonymous listener can't come back: both mean dial again.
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
        id<OCFPExtensionProtocol> extension = [connection remoteObjectProxyWithErrorHandler:^(NSError *error) {
            qCWarning(lcFpHost) << "The extension did not answer the first ping:" << describe(error);
            lost("refused");
        }];
        [extension pingWithReply:^{
            onMainThread([host, generation] {
                if (!host || host->d->generation != generation || !host->d->connection) {
                    return;
                }
                host->d->established = true;
                host->d->connectedSince.start();
                qCInfo(lcFpHost) << "Connected to the extension of domain" << host->d->domainId;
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
    d->redialTimer.setSingleShot(true);
    connect(&d->redialTimer, &QTimer::timeout, this, &MacFileProviderHost::dial);
}

MacFileProviderHost::~MacFileProviderHost()
{
    if (d->bellToken != NOTIFY_TOKEN_INVALID) {
        notify_cancel(d->bellToken);
    }
    // calls already posted by the adapter answer ServerUnreachable from now on
    [d->adapter setBackend:nullptr];
    ++d->generation;
    [d->connection invalidate];
}

void MacFileProviderHost::addDomain(const QString &displayName, std::function<void(const QString &error)> completion)
{
    NSFileProviderDomain *domain = [[NSFileProviderDomain alloc] initWithIdentifier:d->domainId.toNSString() displayName:displayName.toNSString()];
    QPointer<MacFileProviderHost> host(this);
    [NSFileProviderManager addDomain:domain completionHandler:^(NSError *error) {
        const QString message = describe(error);
        onMainThread([host, domain, message, completion] {
            if (host && message.isEmpty()) {
                host->d->domain = domain;
                host->d->removed = false;
                host->dial();
            } else if (!message.isEmpty()) {
                qCWarning(lcFpHost) << "Adding the domain failed:" << message;
            }
            completion(message);
        });
    }];
}

void MacFileProviderHost::removeDomain(RemovalMode mode, std::function<void(const QString &error, const QString &preservedPath)> completion)
{
    NSFileProviderDomainRemovalMode sdkMode = NSFileProviderDomainRemovalModeRemoveAll;
    switch (mode) {
    case RemovalMode::RemoveAll:
        sdkMode = NSFileProviderDomainRemovalModeRemoveAll;
        break;
    case RemovalMode::PreserveDirtyUserData:
        sdkMode = NSFileProviderDomainRemovalModePreserveDirtyUserData;
        break;
    }

    // no re-dialling while the domain goes away
    d->removed = true;
    d->redialTimer.stop();
    dropConnection();

    QPointer<MacFileProviderHost> host(this);
    NSString *identifier = d->domainId.toNSString();
    auto finish = [host, completion](const QString &error, const QString &preservedPath) {
        if (host) {
            if (error.isEmpty()) {
                host->d->domain = nil;
            } else {
                qCWarning(lcFpHost) << "Removing the domain failed:" << error;
                host->d->removed = false;
                host->dial();
            }
        }
        completion(error, preservedPath);
    };
    [NSFileProviderManager getDomainsWithCompletionHandler:^(NSArray<NSFileProviderDomain *> *domains, NSError *listError) {
        if (listError) {
            onMainThread([finish, message = describe(listError)] { finish(message, {}); });
            return;
        }
        NSFileProviderDomain *found = nil;
        for (NSFileProviderDomain *domain in domains) {
            if ([domain.identifier isEqualToString:identifier]) {
                found = domain;
            }
        }
        if (!found) {
            qCInfo(lcFpHost) << "Domain" << QString::fromNSString(identifier) << "was not registered";
            onMainThread([finish] { finish({}, {}); });
            return;
        }
        [NSFileProviderManager removeDomain:found mode:sdkMode completionHandler:^(NSURL *preservedLocation, NSError *error) {
            const QString preserved = preservedLocation ? QString::fromNSString(preservedLocation.path) : QString();
            onMainThread([finish, message = describe(error), preserved] { finish(message, preserved); });
        }];
    }];
}

void MacFileProviderHost::domainRootPath(std::function<void(const QString &error, const QString &path)> completion)
{
    Private::withManager(this, [completion](NSFileProviderManager *manager, const QString &error) {
        if (!manager) {
            completion(error, {});
            return;
        }
        [manager getUserVisibleURLForItemIdentifier:NSFileProviderRootContainerItemIdentifier completionHandler:^(NSURL *url, NSError *urlError) {
            QString path = url.isFileURL ? QString::fromNSString(url.path) : QString();
            if (!path.isEmpty() && !path.endsWith(QLatin1Char('/'))) {
                path += QLatin1Char('/');
            }
            const QString message = !path.isEmpty() ? QString() : urlError ? describe(urlError) : QStringLiteral("The domain has no user-visible root");
            onMainThread([completion, message, path] { completion(message, path); });
        }];
    });
}

void MacFileProviderHost::connectBackend(BackendService *backend)
{
    d->backend = backend;
    [d->adapter setBackend:backend];

    if (!backend) {
        if (d->bellToken != NOTIFY_TOKEN_INVALID) {
            notify_cancel(d->bellToken);
            d->bellToken = NOTIFY_TOKEN_INVALID;
        }
        d->redialTimer.stop();
        dropConnection();
        return;
    }

    if (!d->adapter) {
        d->adapter = [[OCFPBackendAdapter alloc] initWithBackend:backend];
    }

    if (d->bellToken == NOTIFY_TOKEN_INVALID) {
        const QByteArray bell = QString::fromNSString(OCFPBellName(@OC_FP_APP_GROUP)).toUtf8();
        QPointer<MacFileProviderHost> host(this);
        const uint32_t status = notify_register_dispatch(bell.constData(), &d->bellToken, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^(int) {
            onMainThread([host] {
                if (!host || host->d->connection) {
                    return;
                }
                qCInfo(lcFpHost) << "The extension rang the bell";
                host->d->redialDelay = minRedialDelay;
                host->dial();
            });
        });
        if (status != NOTIFY_STATUS_OK) {
            qCWarning(lcFpHost) << "Could not observe" << bell << "status" << status;
            d->bellToken = NOTIFY_TOKEN_INVALID;
        }
    }

    d->redialDelay = minRedialDelay;
    dial();
}

void MacFileProviderHost::signalEnumerator(const QString &containerId)
{
    Private::withManager(this, [containerId](NSFileProviderManager *manager, const QString &error) {
        if (!manager) {
            qCWarning(lcFpHost) << "Cannot signal" << containerId << error;
            return;
        }
        [manager signalEnumeratorForContainerItemIdentifier:containerId.toNSString() completionHandler:^(NSError *signalError) {
            logFailure("signalEnumerator", signalError);
        }];
    });
}

void MacFileProviderHost::evictItem(const QString &id, std::function<void(const Error &error)> completion)
{
    Private::withManager(this, [id, completion](NSFileProviderManager *manager, const QString &error) {
        if (!manager) {
            completion({ErrorCode::CannotSynchronize, error, {}});
            return;
        }
        [manager evictItemWithIdentifier:id.toNSString() completionHandler:^(NSError *evictError) {
            onMainThread([completion, result = toError(evictError)] { completion(result); });
        }];
    });
}

void MacFileProviderHost::requestDownload(const QString &id)
{
    Private::withManager(this, [id](NSFileProviderManager *manager, const QString &error) {
        if (!manager) {
            qCWarning(lcFpHost) << "Cannot request a download of" << id << error;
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
    Private::withManager(this, [reason, temporary](NSFileProviderManager *manager, const QString &error) {
        if (!manager) {
            qCWarning(lcFpHost) << "Cannot disconnect the domain" << error;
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
    Private::withManager(this, [](NSFileProviderManager *manager, const QString &error) {
        if (!manager) {
            qCWarning(lcFpHost) << "Cannot reconnect the domain" << error;
            return;
        }
        [manager reconnectWithCompletionHandler:^(NSError *reconnectError) {
            logFailure("reconnect", reconnectError);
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
    Private::withManager(this, [sdkCode](NSFileProviderManager *manager, const QString &error) {
        if (!manager) {
            qCWarning(lcFpHost) << "Cannot signal a resolved error" << error;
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
    if (!d->connection) {
        return;
    }
    id<OCFPExtensionProtocol> extension = [d->connection remoteObjectProxyWithErrorHandler:^(NSError *error) {
        qCDebug(lcFpHost) << "Progress not delivered:" << describe(error);
    }];
    [extension transferProgressForTransferId:transferId.toNSString() completed:completed total:total];
}

void MacFileProviderHost::requestExtensionTermination(const QString &reason)
{
    if (!d->connection) {
        return;
    }
    qCInfo(lcFpHost) << "Asking the extension to exit:" << reason;
    id<OCFPExtensionProtocol> extension = [d->connection remoteObjectProxyWithErrorHandler:^(NSError *error) {
        qCDebug(lcFpHost) << "Termination request not delivered:" << describe(error);
    }];
    [extension terminateWithReason:reason.toNSString()];
}

void MacFileProviderHost::dial()
{
    if (!d->backend || d->removed || d->connection || d->dialing) {
        return;
    }
    d->dialing = true;
    d->redialTimer.stop();
    const quint64 generation = ++d->generation;
    QPointer<MacFileProviderHost> host(this);

    auto failed = [host, generation](const QString &why) {
        if (host && host->d->generation == generation) {
            qCWarning(lcFpHost) << "Could not connect to the extension:" << why;
            host->d->dialing = false;
            host->scheduleRedial();
        }
    };

    Private::withManager(this, [host, generation, failed](NSFileProviderManager *manager, const QString &error) {
        if (!host || host->d->generation != generation) {
            return;
        }
        if (!manager) {
            failed(error);
            return;
        }
        [manager getUserVisibleURLForItemIdentifier:NSFileProviderRootContainerItemIdentifier completionHandler:^(NSURL *url, NSError *urlError) {
            if (!url) {
                onMainThread([failed, why = describe(urlError)] { failed(why); });
                return;
            }
            [[NSFileManager defaultManager] getFileProviderServicesForItemAtURL:url
                                                              completionHandler:^(NSDictionary<NSFileProviderServiceName, NSFileProviderService *> *services, NSError *servicesError) {
                NSFileProviderService *service = services[OCFPServiceName(@OC_FP_EXTENSION_BUNDLE_ID)];
                if (!service) {
                    const QString why = servicesError ? describe(servicesError)
                                                      : QStringLiteral("The extension offers no service %1").arg(QString::fromNSString(OCFPServiceName(@OC_FP_EXTENSION_BUNDLE_ID)));
                    onMainThread([failed, why] { failed(why); });
                    return;
                }
                [service getFileProviderConnectionWithCompletionHandler:^(NSXPCConnection *connection, NSError *connectionError) {
                    onMainThread([host, generation, failed, connection, why = describe(connectionError)] {
                        if (!host || host->d->generation != generation) {
                            [connection invalidate];
                            return;
                        }
                        if (!connection) {
                            failed(why);
                            return;
                        }
                        host->d->dialing = false;
                        Private::attach(host, connection);
                    });
                }];
            }];
        }];
    });
}

void MacFileProviderHost::connectionLost(quint64 generation, const char *how)
{
    if (generation != d->generation || !d->connection) {
        return;
    }
    qCInfo(lcFpHost) << "The connection to the extension was" << how;
    if (d->established && std::chrono::milliseconds(d->connectedSince.elapsed()) >= stableConnection) {
        d->redialDelay = minRedialDelay;
    }
    dropConnection();
    scheduleRedial();
}

void MacFileProviderHost::scheduleRedial()
{
    if (!d->backend || d->removed || d->connection) {
        return;
    }
    qCInfo(lcFpHost) << "Dialling the extension again in" << d->redialDelay.count() << "s";
    d->redialTimer.start(d->redialDelay);
    d->redialDelay = std::min<std::chrono::seconds>(d->redialDelay * 2, maxRedialDelay);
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
