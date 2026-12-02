// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#import "fileproviderhost_mac.h"

#import "OCFileProviderInterfaces.h"
#import "xpcbackendadapter_mac.h"

#import <FileProvider/FileProvider.h>
#import <FinderSync/FinderSync.h>
#import <Foundation/Foundation.h>

#include "theme.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QPointer>
#include <QProcess>
#include <QTimer>

#include <notify.h>

#include <array>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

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

/// NSFileProviderErrorApplicationExtensionNotFound, named in the SDK from macOS 15 on.
constexpr NSInteger applicationExtensionNotFound = -2014;

/// A registration command that hasn't finished by then is killed.
constexpr auto commandTimeout = 60s;

const QString pluginkitPath = QStringLiteral("/usr/bin/pluginkit");
/// The official client's bundle id, which worktree builds carry too.
const QString stockBundleId = QStringLiteral("com.owncloud.desktopclient");
const QString lsregisterPath = QStringLiteral("/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister");

MacFileProviderHostSeam &seam()
{
    static MacFileProviderHostSeam instance;
    return instance;
}

/** The application postToMainThread() posts to, guarded against its destruction.
 *
 * System completion handlers run on other queues and may arrive while ~QCoreApplication
 * runs, so checking QCoreApplication::instance() and posting to it can't be done safely
 * there. guardApplication() records the application and registers a post routine, which
 * ~QCoreApplication calls first: from then on nothing is posted. It runs as a startup
 * function of every QCoreApplication (and at once when this code is loaded with a plugin
 * into a running one), and again in every MacFileProviderHost constructor.
 */
struct ApplicationGuard
{
    std::mutex mutex;
    QCoreApplication *app = nullptr;
};

ApplicationGuard &applicationGuard()
{
    // never destroyed: a system queue may still call postToMainThread() during static destruction
    static auto *instance = new ApplicationGuard;
    return *instance;
}

void applicationGoing()
{
    std::lock_guard lock(applicationGuard().mutex);
    applicationGuard().app = nullptr;
}

/// Main thread: postToMainThread() posts to the running application until its destructor starts.
void guardApplication()
{
    QCoreApplication *app = QCoreApplication::instance();
    {
        std::lock_guard lock(applicationGuard().mutex);
        if (!app || applicationGuard().app == app) {
            return;
        }
        applicationGuard().app = app;
    }
    qAddPostRoutine(applicationGoing);
}

Q_COREAPP_STARTUP_FUNCTION(guardApplication)

void onMainThread(std::function<void()> call)
{
    postToMainThread(std::move(call));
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

/// The app bundle the extension belongs to.
QString appBundlePath()
{
    const QString path = !seam().appBundlePath.isEmpty() ? seam().appBundlePath : QString::fromNSString([NSBundle mainBundle].bundlePath);
    return path.endsWith(QLatin1Char('/')) ? path.chopped(1) : path;
}

QString extensionPath()
{
    return appBundlePath() + QStringLiteral("/Contents/PlugIns/FileProviderExt.appex");
}

/// CFBundleIdentifier of the app bundle; empty when unreadable.
QString appBundleIdentifier()
{
    const QString path = appBundlePath() + QStringLiteral("/Contents/Info.plist");
    NSURL *plist = [NSURL fileURLWithPath:path.toNSString()];
    id identifier = [NSDictionary dictionaryWithContentsOfURL:plist error:nil][@"CFBundleIdentifier"];
    return [identifier isKindOfClass:[NSString class]] ? QString::fromNSString(identifier) : QString();
}

/// The app bundle is installed: it lies in /Applications or ~/Applications (the seam's applicationDirs in tests).
bool isInstalled()
{
    const QStringList dirs = !seam().applicationDirs.isEmpty()
        ? seam().applicationDirs
        : QStringList{QStringLiteral("/Applications"), QDir::homePath() + QStringLiteral("/Applications")};
    const QString bundle = QFileInfo(appBundlePath()).canonicalFilePath();
    if (bundle.isEmpty()) {
        return false;
    }
    for (const QString &dir : dirs) {
        const QString canonicalDir = QFileInfo(dir).canonicalFilePath();
        if (!canonicalDir.isEmpty() && bundle.startsWith(canonicalDir + QLatin1Char('/'))) {
            return true;
        }
    }
    return false;
}

/** Whether a failed addDomain may be repaired with lsregister -f -R on the app bundle.
 *
 * Only for an installed app with the extension: lsregister on a build directory would
 * re-register its extensions (Finder Sync too) under the bundle id of an installed client.
 */
bool mayRepairRegistration()
{
    if (!QFileInfo(extensionPath()).isDir()) {
        return false;
    }
    if (!isInstalled()) {
        qCWarning(lcFpHost) << "Not registering" << appBundlePath() << "with lsregister: it isn't installed in /Applications or ~/Applications";
        return false;
    }
    return true;
}

/// FP -2001 (provider not found) or -2014 (application extension not found), also as the underlying error: fileproviderd doesn't know the extension.
bool isExtensionNotFound(NSError *error)
{
    for (int depth = 0; error && depth < 4; ++depth) {
        if ([error.domain isEqualToString:NSFileProviderErrorDomain]
            && (error.code == NSFileProviderErrorProviderNotFound || error.code == applicationExtensionNotFound)) {
            return true;
        }
        id underlying = error.userInfo[NSUnderlyingErrorKey];
        error = [underlying isKindOfClass:[NSError class]] ? underlying : nil;
    }
    return false;
}

/// Runs program with QProcess, without waiting for it; done is called once, on the main thread.
void runProcess(const QString &program, const QStringList &arguments, MacFileProviderHostSeam::CommandDone done)
{
    auto *process = new QProcess;
    process->setProcessChannelMode(QProcess::MergedChannels);
    auto finished = std::make_shared<bool>(false);
    auto finish = [process, done, finished](int exitCode) {
        if (std::exchange(*finished, true)) {
            return;
        }
        const QString output = QString::fromLocal8Bit(process->readAll()).trimmed();
        process->deleteLater();
        done(exitCode, output);
    };
    QObject::connect(process, &QProcess::finished, process, [finish](int exitCode, QProcess::ExitStatus status) {
        finish(status == QProcess::NormalExit ? exitCode : -1);
    });
    QObject::connect(process, &QProcess::errorOccurred, process, [finish](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) {
            finish(-1);
        }
    });
    QTimer::singleShot(commandTimeout, process, [process] {
        qCWarning(lcFpHost) << process->program() << "did not finish within" << commandTimeout.count() << "s: killing it";
        process->kill();
    });
    process->start(program, arguments);
}

/// Registering the extension with the system: once per process, and repairs. Main thread only.
struct Registration
{
    /// Bumped by setMacFileProviderHostSeam(): commands started before then are not followed up.
    quint64 epoch = 0;
    /// pluginkit -a ran (whatever its result), or there is no extension to register.
    bool registered = false;
    bool registering = false;
    std::vector<std::function<void()>> waitingForRegistration;
    bool repairing = false;
    std::vector<std::function<void()>> waitingForRepair;
};

Registration &registration()
{
    static Registration instance;
    return instance;
}

/// Logs program, runs it, logs the result, then calls next (on the main thread).
void runRegistrationCommand(const QString &program, const QStringList &arguments, std::function<void()> next)
{
    const QString command = QFileInfo(program).fileName() + QLatin1Char(' ') + arguments.join(QLatin1Char(' '));
    qCInfo(lcFpHost).noquote() << "Registering the File Provider extension:" << command;
    const quint64 epoch = registration().epoch;
    MacFileProviderHostSeam::CommandDone done = [command, next, epoch](int exitCode, const QString &output) {
        if (exitCode == 0) {
            qCInfo(lcFpHost).noquote() << command << "succeeded" << output;
        } else {
            qCWarning(lcFpHost).noquote() << command << "failed with exit code" << exitCode << output;
        }
        if (registration().epoch == epoch) {
            next();
        }
    };
    if (seam().runCommand) {
        seam().runCommand(program, arguments, done);
    } else {
        runProcess(program, arguments, done);
    }
}

/** Calls next once the extension is registered: the first call of the process runs pluginkit -a.
 *
 * A copy of the app made with ditto is unknown to pluginkit until LaunchServices launched it,
 * and fileproviderd then fails addDomain with FP -2001 (underlying -2014).
 */
void ensureRegistered(std::function<void()> next)
{
    auto &r = registration();
    if (r.registered) {
        next();
        return;
    }
    r.waitingForRegistration.push_back(std::move(next));
    if (r.registering) {
        return;
    }
    r.registering = true;
    auto finish = [] {
        auto &r = registration();
        r.registering = false;
        r.registered = true;
        for (const auto &waiting : std::exchange(r.waitingForRegistration, {})) {
            waiting();
        }
    };
    const QString appex = extensionPath();
    if (!QFileInfo(appex).isDir()) {
        qCWarning(lcFpHost) << "No File Provider extension at" << appex << "- not registering it";
        finish();
        return;
    }
    if (!isInstalled() && appBundleIdentifier() == stockBundleId) {
        // a worktree build run from its build directory: pluginkit would point the official client's id at this copy
        qCWarning(lcFpHost) << "Not registering the File Provider extension of" << appBundlePath() << ": it has the stock bundle id" << stockBundleId
                            << "and isn't installed in /Applications or ~/Applications";
        finish();
        return;
    }
    runRegistrationCommand(pluginkitPath, {QStringLiteral("-a"), appex}, finish);
}

/// After FP -2001/-2014 despite ensureRegistered(), when mayRepairRegistration(): lsregister -f -R on the app,
/// pluginkit -a again, then next. Concurrent repairs share one run.
void repairRegistration(std::function<void()> next)
{
    auto &r = registration();
    r.waitingForRepair.push_back(std::move(next));
    if (r.repairing) {
        return;
    }
    r.repairing = true;
    auto finish = [] {
        auto &r = registration();
        r.repairing = false;
        for (const auto &waiting : std::exchange(r.waitingForRepair, {})) {
            waiting();
        }
    };
    const QString appex = extensionPath();
    runRegistrationCommand(lsregisterPath, {QStringLiteral("-f"), QStringLiteral("-R"), appBundlePath()}, [appex, finish] {
        runRegistrationCommand(pluginkitPath, {QStringLiteral("-a"), appex}, finish);
    });
}

/// FIFinderSyncController, from FinderSync.framework, which the plugin doesn't link: loaded on first use.
Class finderSyncControllerClass()
{
    if (Class controller = NSClassFromString(@"FIFinderSyncController")) {
        return controller;
    }
    NSBundle *framework = [NSBundle bundleWithPath:@"/System/Library/Frameworks/FinderSync.framework"];
    NSError *error = nil;
    if (![framework loadAndReturnError:&error]) {
        qCWarning(lcFpHost) << "Could not load FinderSync.framework:" << describe(error);
        return Nil;
    }
    return NSClassFromString(@"FIFinderSyncController");
}

} // namespace

void OCC::FileProvider::postToMainThread(std::function<void()> call)
{
    std::lock_guard lock(applicationGuard().mutex);
    if (QCoreApplication *app = applicationGuard().app) {
        QMetaObject::invokeMethod(app, std::move(call), Qt::QueuedConnection);
    }
}

void OCC::FileProvider::setMacFileProviderHostSeam(MacFileProviderHostSeam newSeam)
{
    seam() = std::move(newSeam);
    const quint64 epoch = registration().epoch;
    registration() = {};
    registration().epoch = epoch + 1;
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

    /// The NSFileProviderDomainDidChange observer, after the first successful addDomain.
    id domainObserver = nil;
    /// The last reading of userEnabled while the domain was added; none before the first.
    std::optional<bool> userEnabled;
    /// A reading after NSFileProviderDomainDidChange is in flight; another change came in meanwhile.
    bool readingUserEnabled = false;
    bool readUserEnabledAgain = false;
    /// Readings are numbered when they start; one older than the last applied is dropped (replies may arrive out of order).
    quint64 userEnabledReadings = 0;
    quint64 userEnabledApplied = 0;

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

    /// Ruling 1, confirmed by Live Gate L0: NSFileProviderManager's service on the root container (no other route).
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
                              done(nil, serviceError ? serviceError : hostError(QStringLiteral("No service %1").arg(QString::fromNSString(serviceName))),
                                  "NSFileProviderManager service");
                              return;
                          }
                          [service getFileProviderConnectionWithCompletionHandler:^(NSXPCConnection *connection, NSError *connectionError) {
                              done(connection, connection ? nil : connectionError, "NSFileProviderManager service");
                          }];
                      }];
        });
    }

    /// Adds domain, through the seam or the system; on FP -2001/-2014 and mayRepair, repairs the registration and tries once more.
    static void addSystemDomain(QPointer<MacFileProviderHost> host, NSFileProviderDomain *domain, bool mayRepair, std::function<void(const QString &error)> completion)
    {
        if (!host) {
            // gone while the registration ran: a domain added now would outlive its account
            qCInfo(lcFpHost) << "Not adding domain" << QString::fromNSString(domain.identifier) << ": its host was destroyed";
            completion(QStringLiteral("The File Provider host was destroyed before the domain was added"));
            return;
        }
        auto done = [host, domain, mayRepair, completion](NSError *error) {
            onMainThread([host, domain, mayRepair, completion, error] {
                if (error && mayRepair && isExtensionNotFound(error) && mayRepairRegistration()) {
                    qCWarning(lcFpHost) << "Adding the domain failed:" << describe(error) << "- registering the app and its extension again, then retrying once";
                    repairRegistration([host, domain, completion] { addSystemDomain(host, domain, false, completion); });
                    return;
                }
                const QString message = describe(error);
                if (!message.isEmpty()) {
                    qCWarning(lcFpHost) << "Adding the domain failed:" << message;
                } else if (host) {
                    host->d->domain = domain;
                    host->d->removed = false;
                    observeDomainChanges(host);
                }
                completion(message);
            });
        };
        if (seam().addDomain) {
            seam().addDomain(domain, done);
        } else {
            [NSFileProviderManager addDomain:domain completionHandler:^(NSError *error) {
                done(error);
            }];
        }
    }

    /// Reads userEnabled of domainId through the seam or the system's domain list; callback on the main thread.
    static void readUserEnabled(const QString &domainId, std::function<void(const QString &error, bool enabled)> callback)
    {
        auto done = [domainId, callback](NSError *error, bool found, bool enabled) {
            onMainThread([domainId, callback, error, found, enabled] {
                if (!found) {
                    callback(error ? describe(error) : QStringLiteral("The File Provider domain %1 is not registered").arg(domainId), false);
                    return;
                }
                callback({}, enabled);
            });
        };
        if (seam().readUserEnabled) {
            seam().readUserEnabled(domainId, done);
            return;
        }
        NSString *identifier = domainId.toNSString();
        // fresh from the daemon: the NSFileProviderDomain kept since addDomain is a snapshot
        [NSFileProviderManager getDomainsWithCompletionHandler:^(NSArray<NSFileProviderDomain *> *domains, NSError *error) {
            for (NSFileProviderDomain *domain in domains) {
                if ([domain.identifier isEqualToString:identifier]) {
                    done(nil, true, domain.userEnabled);
                    return;
                }
            }
            done(error, false, false);
        }];
    }

    /// Follows NSFileProviderDomainDidChange from now on, and takes the first reading of userEnabled.
    static void observeDomainChanges(MacFileProviderHost *q)
    {
        auto *d = q->d.get();
        if (!d->domainObserver) {
            QPointer<MacFileProviderHost> host(q);
            d->domainObserver = [[NSNotificationCenter defaultCenter] addObserverForName:NSFileProviderDomainDidChange
                                                                                  object:nil
                                                                                   queue:nil
                                                                              usingBlock:^(NSNotification *) {
                                                                                  onMainThread([host] {
                                                                                      if (host) {
                                                                                          host->refreshUserEnabled();
                                                                                      }
                                                                                  });
                                                                              }];
        }
        // also makes the system post the notification at all: it does so only after a domain listing
        q->refreshUserEnabled();
    }

    /// Serves the adapter on a connection from the extension's service and pings it.
    static void attach(MacFileProviderHost *q, NSXPCConnection *connection)
    {
        auto *d = q->d.get();
        if (seam().skipPeerRequirement) {
            qCWarning(lcFpHost) << "The extension's code signature is not checked: test seam";
        } else if (hasTeam) {
            [connection setCodeSigningRequirement:peerRequirement()];
        } else {
            qCWarning(lcFpHost) << "The extension's code signature is not checked: no development team (ad hoc build)";
        }
        connection.exportedInterface = OCFPBackendInterface();
        connection.exportedObject = d->adapter;
        connection.remoteObjectInterface = OCFPExtensionInterface();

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
    guardApplication();
    d->retryTimer.setSingleShot(true);
    // a coarse timer may fire up to 5 % early
    d->retryTimer.setTimerType(Qt::PreciseTimer);
    connect(&d->retryTimer, &QTimer::timeout, this, &MacFileProviderHost::attemptDial);
}

MacFileProviderHost::~MacFileProviderHost()
{
    if (d->domainObserver) {
        [[NSNotificationCenter defaultCenter] removeObserver:d->domainObserver];
    }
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
    ensureRegistered([host, domain, completion] { Private::addSystemDomain(host, domain, true, completion); });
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
                host->d->userEnabled.reset();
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

void MacFileProviderHost::domainUserEnabled(std::function<void(const QString &error, bool enabled)> completion)
{
    if (!isSinglePathComponent(d->domainId)) {
        completion(invalidDomainIdError(d->domainId), false);
        return;
    }
    QPointer<MacFileProviderHost> host(this);
    const quint64 reading = ++d->userEnabledReadings;
    Private::readUserEnabled(d->domainId, [host, completion, reading](const QString &error, bool enabled) {
        completion(error, enabled);
        if (host && error.isEmpty()) {
            // last: may emit domainUserEnabledChanged()
            host->userEnabledRead(reading, enabled);
        }
    });
}

void MacFileProviderHost::openProviderSettings()
{
    if (seam().openProviderSettings) {
        seam().openProviderSettings();
        return;
    }
    Class controller = finderSyncControllerClass();
    if (!controller) {
        qCWarning(lcFpHost) << "Cannot show the extension settings";
        return;
    }
    qCInfo(lcFpHost) << "Showing the extension settings";
    [controller showExtensionManagementInterface];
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

void MacFileProviderHost::waitForChangesBelow(const QString &id, std::function<void(const QString &error)> completion)
{
    Private::withManager(this, [id, completion](NSFileProviderManager *manager, NSError *error) {
        if (!manager) {
            completion(describe(error));
            return;
        }
        [manager waitForChangesOnItemsBelowItemWithIdentifier:id.toNSString()
                                            completionHandler:^(NSError *waitError) {
                                                const QString message = describe(waitError);
                                                onMainThread([completion, message] { completion(message); });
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

void MacFileProviderHost::userEnabledRead(quint64 reading, bool enabled)
{
    if (!d->domain) {
        // not added (or removed meanwhile): no baseline to compare with
        return;
    }
    if (reading <= d->userEnabledApplied) {
        // a later reading already arrived: this one is older news
        return;
    }
    d->userEnabledApplied = reading;
    const std::optional<bool> previous = std::exchange(d->userEnabled, enabled);
    if (previous == enabled) {
        return;
    }
    if (enabled) {
        qCInfo(lcFpHost) << "Domain" << d->domainId << "is switched on";
    } else {
        qCWarning(lcFpHost) << "Domain" << d->domainId
                            << "is switched off by the user: nothing syncs until it is switched on in "
                               "System Settings > General > Login Items & Extensions > File Providers";
    }
    if (previous) {
        Q_EMIT domainUserEnabledChanged(enabled);
    }
}

void MacFileProviderHost::refreshUserEnabled()
{
    if (d->readingUserEnabled) {
        d->readUserEnabledAgain = true;
        return;
    }
    d->readingUserEnabled = true;
    QPointer<MacFileProviderHost> host(this);
    const quint64 reading = ++d->userEnabledReadings;
    Private::readUserEnabled(d->domainId, [host, reading](const QString &error, bool enabled) {
        if (!host) {
            return;
        }
        host->d->readingUserEnabled = false;
        if (std::exchange(host->d->readUserEnabledAgain, false)) {
            host->refreshUserEnabled();
        }
        if (!error.isEmpty()) {
            qCInfo(lcFpHost) << "Could not read whether the user switched the domain on:" << error;
            return;
        }
        // last: may emit domainUserEnabledChanged()
        host->userEnabledRead(reading, enabled);
    });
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
