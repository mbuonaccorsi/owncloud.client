// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

/*
 * owncloud-fpprobe: drives a real File Provider domain from inside a development
 * build's app bundle (Contents/MacOS, signed by admin/osx/sign_dev.sh with the
 * app's identifier and entitlements), for the scripted live gates. Never part of
 * a release.
 *
 *   owncloud-fpprobe --static   add the domain "fpprobe-static" (display name "Probe"),
 *                               serve StaticBackend to its extension until SIGTERM/SIGINT
 *   owncloud-fpprobe --remove   remove that domain and exit: DOMAIN_REMOVED, or
 *                               DOMAIN_NOT_FOUND when the system doesn't list it (an
 *                               addDomain still in flight may register it later)
 *
 * stdout carries one line per event, flushed at once (live_gate_l0.sh waits for them):
 *   DOMAIN_ADDED, ROOT_PATH=<path>, CONNECTED, DISCONNECTED, HELLO version=<n>,
 *   ENUMERATE container=<id>, FETCH id=<id>, DOMAIN_REMOVED, DOMAIN_NOT_FOUND, ERROR <text>,
 *   DOMAIN_USER_ENABLED, DOMAIN_USER_DISABLED: whether the user switched the provider on in
 *     System Settings, after DOMAIN_ADDED and on every change; while it is off (every access in
 *     the domain times out) the probe reads it again every 2 s
 * stderr carries the log (the host's dial route, bell, every backend call).
 *
 * Exit status: 0 after a clean SIGTERM/SIGINT, a removal or DOMAIN_NOT_FOUND, 1 when the
 * domain could not be added, listed or removed, 2 for a usage error, 3 when a removal
 * timed out.
 */

#import "OCFileProviderKeys.h"

#import <FileProvider/FileProvider.h>

#include "fileproviderhost.h"
#include "staticbackend.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QLoggingCategory>
#include <QTimer>

#include <dispatch/dispatch.h>

#include <chrono>
#include <csignal>
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using namespace OCC::FileProvider;

Q_LOGGING_CATEGORY(lcProbe, "fpprobe", QtInfoMsg)

namespace {

const QString staticDomainId = QStringLiteral("fpprobe-static");
const QString staticDisplayName = QStringLiteral("Probe");
constexpr auto removeTimeout = 60s;
constexpr auto userEnabledPoll = 2s;

void printEvent(const QString &line)
{
    const QByteArray utf8 = line.toUtf8();
    std::fwrite(utf8.constData(), 1, static_cast<size_t>(utf8.size()), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

/// Everything to stderr, whether or not it is a terminal (Qt would use the unified log otherwise).
void logToStderr(QtMsgType type, const QMessageLogContext &context, const QString &message)
{
    const QByteArray line = QDateTime::currentDateTime().toString(Qt::ISODateWithMs).toUtf8() + ' ' + qFormatLogMessage(type, context, message).toUtf8();
    std::fwrite(line.constData(), 1, static_cast<size_t>(line.size()), stderr);
    std::fputc('\n', stderr);
    std::fflush(stderr);
}

/// Calls handler on the Qt main thread for SIGTERM and SIGINT, instead of terminating.
void onTerminationSignal(std::function<void()> handler)
{
    static std::vector<dispatch_source_t> sources;
    for (const int signo : {SIGTERM, SIGINT}) {
        std::signal(signo, SIG_IGN);
        dispatch_source_t source =
            dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, static_cast<uintptr_t>(signo), 0, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
        dispatch_source_set_event_handler(source, ^{
            if (auto *app = QCoreApplication::instance()) {
                QMetaObject::invokeMethod(app, handler, Qt::QueuedConnection);
            }
        });
        dispatch_resume(source);
        sources.push_back(source);
    }
}

void removeDomain(FileProviderHost *host)
{
    host->removeDomain(FileProviderHost::RemovalMode::RemoveAll, [](const QString &error, const QString &preservedPath) {
        if (!error.isEmpty()) {
            printEvent(QStringLiteral("ERROR removing the domain: %1").arg(error));
            QCoreApplication::exit(1);
            return;
        }
        if (!preservedPath.isEmpty()) {
            qCInfo(lcProbe) << "Preserved data at" << preservedPath;
        }
        printEvent(QStringLiteral("DOMAIN_REMOVED"));
        QCoreApplication::exit(0);
    });
}

/** Removes the domain if the system lists it, else reports DOMAIN_NOT_FOUND.
 *
 * FileProviderHost::removeDomain() also succeeds for a domain that isn't registered; the gate
 * has to tell "removed" from "not there (yet)", because an addDomain() whose probe was stopped
 * may still register the domain afterwards.
 */
void removeIfRegistered(FileProviderHost *host)
{
    if (qEnvironmentVariableIsSet("OWNCLOUD_FILEPROVIDER_TEST_ROOT")) {
        // the loopback host has no system domains to list
        removeDomain(host);
        return;
    }
    NSString *identifier = staticDomainId.toNSString();
    [NSFileProviderManager getDomainsWithCompletionHandler:^(NSArray<NSFileProviderDomain *> *domains, NSError *error) {
        bool found = false;
        for (NSFileProviderDomain *domain in domains) {
            found = found || [domain.identifier isEqualToString:identifier];
        }
        const QString listError = error ? QString::fromNSString(error.localizedDescription) : QString();
        if (auto *app = QCoreApplication::instance()) {
            QMetaObject::invokeMethod(
                app,
                [host, found, listError] {
                    if (!listError.isEmpty()) {
                        printEvent(QStringLiteral("ERROR listing the domains: %1").arg(listError));
                        QCoreApplication::exit(1);
                    } else if (!found) {
                        printEvent(QStringLiteral("DOMAIN_NOT_FOUND"));
                        QCoreApplication::exit(0);
                    } else {
                        removeDomain(host);
                    }
                },
                Qt::QueuedConnection);
        }
    }];
}

/// Prints DOMAIN_USER_ENABLED / DOMAIN_USER_DISABLED on the first reading and on every change.
class UserEnabledWatch
{
public:
    explicit UserEnabledWatch(FileProviderHost *host)
        : _host(host)
    {
        QObject::connect(host, &FileProviderHost::domainUserEnabledChanged, host, [this](bool enabled) { print(enabled); });
    }

    /// Reads userEnabled, and again every 2 s until it is on.
    void read()
    {
        _host->domainUserEnabled([this](const QString &error, bool enabled) {
            if (!error.isEmpty()) {
                // not an ERROR event: the gate takes that for a failed addDomain
                qCWarning(lcProbe) << "Could not read whether the user switched the domain on:" << error;
            } else {
                print(enabled);
            }
            if (!error.isEmpty() || !enabled) {
                QTimer::singleShot(userEnabledPoll, _host, [this] { read(); });
            }
        });
    }

private:
    void print(bool enabled)
    {
        if (std::exchange(_printed, enabled) != enabled) {
            printEvent(enabled ? QStringLiteral("DOMAIN_USER_ENABLED") : QStringLiteral("DOMAIN_USER_DISABLED"));
        }
    }

    FileProviderHost *_host;
    std::optional<bool> _printed;
};

int usage()
{
    std::fputs("usage: owncloud-fpprobe --static | --remove\n", stderr);
    return 2;
}

} // namespace

int main(int argc, char *argv[])
{
    // a write to a descriptor whose reader went away must fail with EPIPE (StaticBackend reports it), not kill the probe
    std::signal(SIGPIPE, SIG_IGN);
    qInstallMessageHandler(logToStderr);
    QCoreApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("owncloud-fpprobe"));

    const QStringList args = app.arguments().mid(1);
    if (args.size() != 1 || (args.first() != QLatin1String("--static") && args.first() != QLatin1String("--remove"))) {
        return usage();
    }
    if (qEnvironmentVariableIsSet("OWNCLOUD_FILEPROVIDER_TEST_ROOT")) {
        qCWarning(lcProbe) << "OWNCLOUD_FILEPROVIDER_TEST_ROOT is set: the loopback host stands in for the File Provider";
    }

    StaticBackend backend(OCFP_PROTOCOL_VERSION, staticDomainId, printEvent);
    // destroyed before the backend it serves
    std::unique_ptr<FileProviderHost> host(createFileProviderHost(staticDomainId, nullptr));
    backend.setHost(host.get());

    if (args.first() == QLatin1String("--remove")) {
        QTimer::singleShot(removeTimeout, &app, [] {
            printEvent(QStringLiteral("ERROR removing the domain timed out"));
            QCoreApplication::exit(3);
        });
        // from the event loop: a completion may be synchronous, and exit() before exec() is lost
        QTimer::singleShot(0, &app, [h = host.get()] { removeIfRegistered(h); });
        return app.exec();
    }

    QObject::connect(host.get(), &FileProviderHost::backendConnected, &app, [] { printEvent(QStringLiteral("CONNECTED")); });
    QObject::connect(host.get(), &FileProviderHost::backendDisconnected, &app, [] { printEvent(QStringLiteral("DISCONNECTED")); });

    FileProviderHost *h = host.get();
    UserEnabledWatch userEnabled(h);
    onTerminationSignal([h] {
        qCInfo(lcProbe) << "Terminating: detaching the backend";
        // emits backendDisconnected() when connected
        h->connectBackend(nullptr);
        QCoreApplication::exit(0);
    });

    // from the event loop, as for --remove
    QTimer::singleShot(0, &app, [h, &backend, &userEnabled] {
        h->addDomain(staticDisplayName, [h, &backend, &userEnabled](const QString &error) {
            if (!error.isEmpty()) {
                printEvent(QStringLiteral("ERROR adding the domain: %1").arg(error));
                QCoreApplication::exit(1);
                return;
            }
            printEvent(QStringLiteral("DOMAIN_ADDED"));
            userEnabled.read();
            h->domainRootPath([h, &backend](const QString &error, const QString &path) {
                if (error.isEmpty()) {
                    printEvent(QStringLiteral("ROOT_PATH=%1").arg(path));
                } else {
                    // the extension may still be reachable: dial anyway, the gate fails on the missing path
                    printEvent(QStringLiteral("ERROR no root path: %1").arg(error));
                }
                h->connectBackend(&backend);
            });
        });
    });

    const int status = app.exec();
    h->connectBackend(nullptr);
    return status;
}
