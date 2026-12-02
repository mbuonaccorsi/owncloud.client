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
 *   owncloud-fpprobe --fake-server [--state-dir <dir>] [--event-times <file>] [--exists-on-attach <space>]
 *                               add the domain "fpprobe-fake" through the real DomainController and
 *                               SpaceBackend, serving a fake server with two Spaces (FakeServerProbe,
 *                               fakeserverprobe.h, also for its commands and events); reads one
 *                               command per line from stdin until quit, the end of stdin (keep it
 *                               open: a FIFO or the terminal) or SIGTERM/SIGINT; the app's quit
 *                               sequence then disconnects the domain temporarily. The item store and
 *                               the account's cache live in the state dir (default
 *                               $TMPDIR/owncloud-fpprobe-fake): a restart on the same dir finds them.
 *                               --event-times appends every event line to <file> too, prefixed with
 *                               the time it was printed (milliseconds since the epoch) and a blank;
 *                               --exists-on-attach looks at that Space's folder (alpha or beta) on the
 *                               main thread as soon as it is attached, timed (EXISTS ... when=attach,
 *                               FakeServerProbe::setExistsOnAttach())
 *   owncloud-fpprobe --fake-server --remove
 *                               as --remove, for the domain "fpprobe-fake"
 *
 * stdout carries one line per event (a line break inside an event's text becomes a blank), flushed at
 * once (the live_gate_l*.sh scripts wait for them):
 *   DOMAIN_ADDED, ROOT_PATH=<path>, CONNECTED, DISCONNECTED, HELLO version=<n>,
 *   ENUMERATE container=<id>, FETCH id=<id>, DOMAIN_REMOVED, DOMAIN_NOT_FOUND, ERROR <text>,
 *   DOMAIN_USER_ENABLED, DOMAIN_USER_DISABLED: whether the user switched the provider on in
 *     System Settings, after DOMAIN_ADDED and on every change; while it is off (every access in
 *     the domain times out) the probe reads it again every 2 s
 * stderr carries the log (the host's dial route, bell, every backend call).
 *
 * --fake-server prints its own events too (fakeserverprobe.h, probehost.h), ends with
 * CONTROL_CLOSED at the end of stdin, and lets the libraries log no debug messages
 * (QT_LOGGING_RULES overrides that).
 *
 * Exit status: 0 after a clean SIGTERM/SIGINT, a removal or DOMAIN_NOT_FOUND, 1 when the
 * domain could not be added, listed or removed (--fake-server: keeps running, see its ERROR
 * lines), 2 for a usage error, 3 when a removal timed out.
 */

#import "OCFileProviderKeys.h"

#import <FileProvider/FileProvider.h>

#include "controlchannel.h"
#include "fakeserverprobe.h"
#include "fileproviderhost.h"
#include "probehost.h"
#include "staticbackend.h"

#include "account.h"
#include "configfile.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QHash>
#include <QLoggingCategory>
#include <QTimer>
#include <QUuid>

#include <dispatch/dispatch.h>

#include <chrono>
#include <csignal>
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include <unistd.h>

using namespace std::chrono_literals;
using namespace OCC::FileProvider;

Q_LOGGING_CATEGORY(lcProbe, "fpprobe", QtInfoMsg)

namespace {

const QString staticDomainId = QStringLiteral("fpprobe-static");
const QString staticDisplayName = QStringLiteral("Probe");
/// The fake server's account: fixed, so that a restart on the same state dir opens the same item store.
const QUuid fakeAccountUuid(QStringLiteral("{6f707072-6f62-4566-a16b-6533e2f9d001}"));
constexpr auto removeTimeout = 60s;
constexpr auto userEnabledPoll = 2s;

/// --event-times: every event line again, with the time it was printed; nullptr without the option.
std::FILE *eventTimes = nullptr;

void printEvent(const QString &line)
{
    // one line per event: the gates count lines, and --event-times' lines are stdout's
    QByteArray utf8 = line.toUtf8();
    utf8.replace("\r\n", " ").replace('\n', ' ').replace('\r', ' ');
    std::fwrite(utf8.constData(), 1, static_cast<size_t>(utf8.size()), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
    if (eventTimes) {
        const QByteArray stamped = QByteArray::number(QDateTime::currentMSecsSinceEpoch()) + ' ' + utf8 + '\n';
        std::fwrite(stamped.constData(), 1, static_cast<size_t>(stamped.size()), eventTimes);
        std::fflush(eventTimes);
    }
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
void removeIfRegistered(FileProviderHost *host, const QString &domainId)
{
    if (qEnvironmentVariableIsSet("OWNCLOUD_FILEPROVIDER_TEST_ROOT")) {
        // the loopback host has no system domains to list
        removeDomain(host);
        return;
    }
    NSString *identifier = domainId.toNSString();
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
    std::fputs("usage: owncloud-fpprobe --static | --remove | --fake-server [--state-dir <dir>] [--event-times <file>] [--exists-on-attach <space>] | "
               "--fake-server --remove\n",
        stderr);
    // live_gate_l2.sh looks for this line in the binary: a probe without it lacks the L2 commands
    std::fputs("--fake-server commands (fakeserverprobe.h): add edit rename move delete scan offline online signout pause info list withheld stall "
               "fail hold evict download pin unpin materialized exists quit\n",
        stderr);
    return 2;
}

/// --remove: removes the domain if the system lists it, then exits.
int runRemove(QCoreApplication &app, const QString &domainId)
{
    std::unique_ptr<FileProviderHost> host(createFileProviderHost(domainId, nullptr));
    QTimer::singleShot(removeTimeout, &app, [] {
        printEvent(QStringLiteral("ERROR removing the domain timed out"));
        QCoreApplication::exit(3);
    });
    // from the event loop: a completion may be synchronous, and exit() before exec() is lost
    QTimer::singleShot(0, &app, [h = host.get(), domainId] { removeIfRegistered(h, domainId); });
    return app.exec();
}

/// --fake-server: see the file comment and fakeserverprobe.h.
int runFakeServer(QCoreApplication &app, const QStringList &options)
{
    QString stateDir = QDir::tempPath() + QStringLiteral("/owncloud-fpprobe-fake");
    if (options == QStringList{QStringLiteral("--remove")}) {
        return runRemove(app, FakeServerProbe::domainId());
    }
    // --state-dir, --event-times and --exists-on-attach, each at most once, in any order
    static const QStringList known = {QStringLiteral("--state-dir"), QStringLiteral("--event-times"), QStringLiteral("--exists-on-attach")};
    QHash<QString, QString> values;
    for (qsizetype i = 0; i < options.size(); i += 2) {
        const QString &option = options.at(i);
        if (!known.contains(option) || values.contains(option) || i + 1 >= options.size() || options.at(i + 1).isEmpty()) {
            return usage();
        }
        values.insert(option, options.at(i + 1));
    }
    const QString existsOnAttach = values.value(QStringLiteral("--exists-on-attach"));
    if (!existsOnAttach.isEmpty() && !FakeServerProbe::spaceKeys().contains(existsOnAttach)) {
        return usage();
    }
    stateDir = QDir(values.value(QStringLiteral("--state-dir"), stateDir)).absolutePath();
    if (!QDir().mkpath(stateDir + QStringLiteral("/config")) || !QDir().mkpath(stateDir + QStringLiteral("/cache"))) {
        printEvent(QStringLiteral("ERROR cannot create the state dir %1").arg(stateDir));
        return 1;
    }
    if (values.contains(QStringLiteral("--event-times"))) {
        const QString timesFile = values.value(QStringLiteral("--event-times"));
        eventTimes = std::fopen(QFile::encodeName(timesFile).constData(), "a");
        if (!eventTimes) {
            printEvent(QStringLiteral("ERROR cannot open the event times file %1").arg(timesFile));
            return 1;
        }
    }
    // the item store goes to <config>/fileprovider/<account uuid>/, never into the app's own settings
    OCC::ConfigFile::setConfDir(stateDir + QStringLiteral("/config"));
    OCC::Account::setCommonCacheDirectory(stateDir + QStringLiteral("/cache"));
    // 5,000 items in debug lines would distort the timings
    QLoggingCategory::setFilterRules(QStringLiteral("*.debug=false"));
    qCInfo(lcProbe) << "Fake server probe, state in" << stateDir;

    FakeServerProbe probe(fakeAccountUuid, printEvent);
    probe.setExistsOnAttach(existsOnAttach);
    ControlChannel control(STDIN_FILENO);
    std::unique_ptr<UserEnabledWatch> userEnabled;

    QObject::connect(&control, &ControlChannel::line, &probe, &FakeServerProbe::handleCommand);
    QObject::connect(&control, &ControlChannel::closed, &app, [] {
        printEvent(QStringLiteral("CONTROL_CLOSED"));
        QCoreApplication::exit(0);
    });
    QObject::connect(&probe, &FakeServerProbe::quitRequested, &app, [] { QCoreApplication::exit(0); });
    QObject::connect(&probe, &FakeServerProbe::domainAdded, &app, [&probe, &userEnabled] {
        if (!userEnabled && probe.host()) {
            userEnabled = std::make_unique<UserEnabledWatch>(probe.host());
            userEnabled->read();
        }
    });
    // aboutToQuit: DomainController stops the Spaces and disconnects the domain, as in the app
    onTerminationSignal([] {
        qCInfo(lcProbe) << "Terminating";
        QCoreApplication::exit(0);
    });

    QTimer::singleShot(0, &probe, &FakeServerProbe::start);
    const int status = app.exec();
    // the watch reads the host, which the controller owns
    userEnabled.reset();
    return status;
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
    const bool fakeServer = !args.isEmpty() && args.first() == QLatin1String("--fake-server");
    if (!fakeServer && (args.size() != 1 || (args.first() != QLatin1String("--static") && args.first() != QLatin1String("--remove")))) {
        return usage();
    }
    if (qEnvironmentVariableIsSet("OWNCLOUD_FILEPROVIDER_TEST_ROOT")) {
        qCWarning(lcProbe) << "OWNCLOUD_FILEPROVIDER_TEST_ROOT is set: the loopback host stands in for the File Provider";
    }
    if (fakeServer) {
        return runFakeServer(app, args.mid(1));
    }
    if (args.first() == QLatin1String("--remove")) {
        return runRemove(app, staticDomainId);
    }

    StaticBackend backend(OCFP_PROTOCOL_VERSION, staticDomainId, printEvent);
    // destroyed before the backend it serves
    std::unique_ptr<FileProviderHost> host(createFileProviderHost(staticDomainId, nullptr));
    backend.setHost(host.get());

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
