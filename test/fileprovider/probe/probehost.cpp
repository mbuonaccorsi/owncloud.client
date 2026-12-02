// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "probehost.h"

#include "fileproviderhost_loopback.h"

#include <QElapsedTimer>
#include <QLoggingCategory>
#include <QTimer>

#include <unistd.h>

using namespace OCC::FileProvider;

Q_LOGGING_CATEGORY(lcProbeHost, "fpprobe.host", QtInfoMsg)

namespace {

QString anchorText(const QByteArray &anchor)
{
    return anchor.isEmpty() ? QStringLiteral("-") : QString::fromUtf8(anchor);
}

QString flag(bool value)
{
    return value ? QStringLiteral("1") : QStringLiteral("0");
}

Error unreachable()
{
    return {ErrorCode::ServerUnreachable, QStringLiteral("The probe serves no backend"), {}};
}

void closeFd(int fd)
{
    if (fd >= 0) {
        ::close(fd);
    }
}

} // namespace

// RecordingBackend

RecordingBackend::RecordingBackend(const QString &extensionDomainId, const QString &backendDomainId, Report report)
    : _extensionDomainId(extensionDomainId)
    , _backendDomainId(backendDomainId)
    , _report(std::move(report))
{
}

RecordingBackend::~RecordingBackend()
{
    // the timers go first, then every held call completes
    _timers.reset();
    const auto held = std::exchange(_held, {});
    for (const auto &abort : held) {
        abort();
    }
}

void RecordingBackend::setTarget(BackendService *target)
{
    _target = target;
}

void RecordingBackend::setHold(const QString &call, std::chrono::milliseconds delay)
{
    if (delay.count() > 0) {
        _holds.insert(call, delay);
    } else {
        _holds.remove(call);
    }
}

void RecordingBackend::forwardOrHold(const QString &call, const QString &what, std::function<void()> forward, std::function<void()> abort)
{
    const auto delay = _holds.value(call, std::chrono::milliseconds(0));
    if (delay.count() <= 0) {
        forward();
        return;
    }
    _report(QStringLiteral("HELD call=%1 id=%2 ms=%3").arg(call, what).arg(delay.count()));
    const quint64 number = ++_nextHeld;
    _held.insert(number, std::move(abort));
    QTimer::singleShot(delay, _timers.get(), [this, number, forward = std::move(forward)] {
        if (_held.remove(number) > 0) {
            forward();
        }
    });
}

BackendService *RecordingBackend::target() const
{
    return _target;
}

QString RecordingBackend::errorName(const Error &error)
{
    return LoopbackFileProviderHost::errorCodeName(error.code);
}

void RecordingBackend::hello(qint64 protocolVersion, const QString &domainIdentifier, HelloCompletion completion)
{
    const auto done = [report = _report, protocolVersion, completion](const Error &error, bool ok, const QString &appVersion) {
        report(QStringLiteral("HELLO version=%1 ok=%2 error=%3").arg(protocolVersion).arg(flag(ok), errorName(error)));
        completion(error, ok, appVersion);
    };
    if (!_target) {
        done(unreachable(), false, {});
        return;
    }
    _target->hello(protocolVersion, domainIdentifier == _extensionDomainId ? _backendDomainId : domainIdentifier, done);
}

void RecordingBackend::itemForIdentifier(const QString &id, ItemCompletion completion)
{
    QElapsedTimer timer;
    timer.start();
    const auto done = [report = _report, id, timer, completion](const Error &error, const Item &item) {
        report(QStringLiteral("ITEM id=%1 error=%2 ms=%3").arg(id, errorName(error)).arg(timer.elapsed()));
        completion(error, item);
    };
    if (!_target) {
        done(unreachable(), {});
        return;
    }
    _target->itemForIdentifier(id, done);
}

void RecordingBackend::enumerateItems(const QString &containerId, const QByteArray &page, EnumerateItemsCompletion completion)
{
    _report(QStringLiteral("ENUMERATE container=%1 page=%2").arg(containerId, page.isEmpty() ? QStringLiteral("first") : QStringLiteral("next")));
    QElapsedTimer timer;
    timer.start();
    const auto done = [report = _report, containerId, timer, completion](const Error &error, const QList<Item> &items, const QByteArray &nextPage) {
        report(QStringLiteral("ENUMERATED container=%1 items=%2 next=%3 error=%4 ms=%5")
                    .arg(containerId)
                    .arg(items.size())
                    .arg(flag(!nextPage.isEmpty()), errorName(error))
                    .arg(timer.elapsed()));
        completion(error, items, nextPage);
    };
    if (!_target) {
        done(unreachable(), {}, {});
        return;
    }
    _target->enumerateItems(containerId, page, done);
}

void RecordingBackend::currentSyncAnchor(const QString &containerId, AnchorCompletion completion)
{
    const auto done = [report = _report, containerId, completion](const Error &error, const QByteArray &anchor) {
        report(QStringLiteral("ANCHOR container=%1 anchor=%2 error=%3").arg(containerId, anchorText(anchor), errorName(error)));
        completion(error, anchor);
    };
    if (!_target) {
        done(unreachable(), {});
        return;
    }
    _target->currentSyncAnchor(containerId, done);
}

void RecordingBackend::enumerateChanges(const QString &containerId, const QByteArray &anchor, qint64 limit, EnumerateChangesCompletion completion)
{
    QElapsedTimer timer;
    timer.start();
    const auto done = [report = _report, containerId, anchor, timer, completion](
                          const Error &error, const QList<Item> &updated, const QStringList &deletedIds, const QByteArray &newAnchor, bool moreComing) {
        report(QStringLiteral("CHANGES container=%1 from=%2 updated=%3 deleted=%4 to=%5 more=%6 error=%7 ms=%8")
                    .arg(containerId, anchorText(anchor))
                    .arg(updated.size())
                    .arg(deletedIds.size())
                    .arg(anchorText(newAnchor), flag(moreComing), errorName(error))
                    .arg(timer.elapsed()));
        completion(error, updated, deletedIds, newAnchor, moreComing);
    };
    if (!_target) {
        done(unreachable(), {}, {}, {}, false);
        return;
    }
    _target->enumerateChanges(containerId, anchor, limit, done);
}

void RecordingBackend::fetchContents(const QString &id, const QByteArray &requestedVersion, int fd, const QString &transferId, ItemCompletion completion)
{
    _report(QStringLiteral("FETCH id=%1").arg(id));
    QElapsedTimer timer;
    timer.start();
    const auto done = [report = _report, id, timer, completion](const Error &error, const Item &item) {
        report(QStringLiteral("FETCHED id=%1 size=%2 error=%3 ms=%4").arg(id).arg(item.size).arg(errorName(error)).arg(timer.elapsed()));
        completion(error, item);
    };
    if (!_target) {
        closeFd(fd);
        done(unreachable(), {});
        return;
    }
    _target->fetchContents(id, requestedVersion, fd, transferId, done);
}

void RecordingBackend::createItem(const Item &itemTemplate, quint64 fields, int fd, quint64 options, const QString &transferId, WriteCompletion completion)
{
    const auto done = [report = _report, itemTemplate, fields, completion](const Error &error, const Item &item, quint64 remainingFields, bool shouldFetchContent) {
        report(QStringLiteral("CREATE parent=%1 name=%2 fields=%3 error=%4")
                    .arg(itemTemplate.parentId, itemTemplate.name, QString::number(fields, 16), errorName(error)));
        completion(error, item, remainingFields, shouldFetchContent);
    };
    forwardOrHold(
        QStringLiteral("create"), itemTemplate.parentId + QLatin1Char('/') + itemTemplate.name,
        [this, itemTemplate, fields, fd, options, transferId, done] {
            if (!_target) {
                closeFd(fd);
                done(unreachable(), {}, 0, false);
                return;
            }
            _target->createItem(itemTemplate, fields, fd, options, transferId, done);
        },
        [fd, done] {
            closeFd(fd);
            done(unreachable(), {}, 0, false);
        });
}

void RecordingBackend::modifyItem(
    const Item &item, const ItemVersion &baseVersion, quint64 changedFields, int fd, quint64 options, const QString &transferId, WriteCompletion completion)
{
    const auto done = [report = _report, id = item.id, changedFields, completion](const Error &error, const Item &result, quint64 remainingFields, bool shouldFetchContent) {
        report(QStringLiteral("MODIFY id=%1 fields=%2 error=%3").arg(id, QString::number(changedFields, 16), errorName(error)));
        completion(error, result, remainingFields, shouldFetchContent);
    };
    forwardOrHold(
        QStringLiteral("modify"), item.id,
        [this, item, baseVersion, changedFields, fd, options, transferId, done] {
            if (!_target) {
                closeFd(fd);
                done(unreachable(), {}, 0, false);
                return;
            }
            _target->modifyItem(item, baseVersion, changedFields, fd, options, transferId, done);
        },
        [fd, done] {
            closeFd(fd);
            done(unreachable(), {}, 0, false);
        });
}

void RecordingBackend::deleteItem(const QString &id, const ItemVersion &baseVersion, quint64 options, ErrorCompletion completion)
{
    const auto done = [report = _report, id, completion](const Error &error) {
        report(QStringLiteral("DELETE id=%1 error=%2").arg(id, errorName(error)));
        completion(error);
    };
    forwardOrHold(
        QStringLiteral("delete"), id,
        [this, id, baseVersion, options, done] {
            if (!_target) {
                done(unreachable());
                return;
            }
            _target->deleteItem(id, baseVersion, options, done);
        },
        [done] { done(unreachable()); });
}

void RecordingBackend::cancelTransfer(const QString &transferId)
{
    _report(QStringLiteral("CANCEL transfer=%1").arg(transferId));
    if (_target) {
        _target->cancelTransfer(transferId);
    }
}

void RecordingBackend::materializedItemsChanged(const QStringList &ids, bool isLastBatch, DoneCompletion completion)
{
    _report(QStringLiteral("MATERIALIZED count=%1 last=%2").arg(ids.size()).arg(flag(isLastBatch)));
    if (!_target) {
        completion();
        return;
    }
    _target->materializedItemsChanged(ids, isLastBatch, std::move(completion));
}

void RecordingBackend::performAction(const QString &actionId, const QStringList &itemIds, ErrorCompletion completion)
{
    const auto done = [report = _report, actionId, count = itemIds.size(), completion](const Error &error) {
        report(QStringLiteral("ACTION action=%1 items=%2 error=%3").arg(actionId).arg(count).arg(errorName(error)));
        completion(error);
    };
    if (!_target) {
        done(unreachable());
        return;
    }
    _target->performAction(actionId, itemIds, done);
}

// ProbeHost

ProbeHost::ProbeHost(FileProviderHost *inner, const QString &domainId, const QString &backendDomainId, RecordingBackend::Report report, QObject *parent)
    : FileProviderHost(parent)
    , _inner(inner)
    , _report(report)
    , _recording(domainId, backendDomainId, report)
{
    _inner->setParent(this);
    connect(_inner, &FileProviderHost::backendConnected, this, [this] {
        _report(QStringLiteral("CONNECTED"));
        Q_EMIT backendConnected();
    });
    connect(_inner, &FileProviderHost::backendDisconnected, this, [this] {
        _report(QStringLiteral("DISCONNECTED"));
        Q_EMIT backendDisconnected();
    });
    connect(_inner, &FileProviderHost::domainUserEnabledChanged, this, &FileProviderHost::domainUserEnabledChanged);
}

ProbeHost::~ProbeHost()
{
    // before the recording backend it may still serve; destroying a host emits nothing
    delete _inner;
}

FileProviderHost *ProbeHost::inner() const
{
    return _inner;
}

RecordingBackend *ProbeHost::recordingBackend()
{
    return &_recording;
}

void ProbeHost::addDomain(const QString &displayName, std::function<void(const QString &error)> completion)
{
    _inner->addDomain(displayName, [this, completion](const QString &error) {
        if (error.isEmpty()) {
            _report(QStringLiteral("DOMAIN_ADDED"));
        } else {
            _report(QStringLiteral("ERROR adding the domain: %1").arg(error));
        }
        completion(error);
        if (error.isEmpty()) {
            Q_EMIT domainAdded();
        }
    });
}

void ProbeHost::removeDomain(RemovalMode mode, std::function<void(const QString &error, const QString &preservedPath)> completion)
{
    _inner->removeDomain(mode, [this, completion](const QString &error, const QString &preservedPath) {
        _report(error.isEmpty() ? QStringLiteral("DOMAIN_REMOVED") : QStringLiteral("ERROR removing the domain: %1").arg(error));
        completion(error, preservedPath);
    });
}

void ProbeHost::domainRootPath(std::function<void(const QString &error, const QString &path)> completion)
{
    _inner->domainRootPath([this, completion](const QString &error, const QString &path) {
        _report(error.isEmpty() ? QStringLiteral("ROOT_PATH=%1").arg(path) : QStringLiteral("ERROR no root path: %1").arg(error));
        completion(error, path);
    });
}

void ProbeHost::domainUserEnabled(std::function<void(const QString &error, bool enabled)> completion)
{
    _inner->domainUserEnabled(std::move(completion));
}

void ProbeHost::openProviderSettings()
{
    _inner->openProviderSettings();
}

void ProbeHost::connectBackend(BackendService *backend)
{
    _recording.setTarget(backend);
    _inner->connectBackend(backend ? &_recording : nullptr);
}

void ProbeHost::signalEnumerator(const QString &containerId)
{
    _report(QStringLiteral("SIGNAL container=%1").arg(containerId));
    _inner->signalEnumerator(containerId);
}

void ProbeHost::evictItem(const QString &id, std::function<void(const Error &error)> completion)
{
    _inner->evictItem(id, std::move(completion));
}

void ProbeHost::waitForChangesBelow(const QString &id, std::function<void(const QString &error)> completion)
{
    _inner->waitForChangesBelow(id, std::move(completion));
}

void ProbeHost::requestDownload(const QString &id)
{
    _inner->requestDownload(id);
}

void ProbeHost::disconnectDomain(const QString &reason, bool temporary)
{
    _report(QStringLiteral("DISCONNECT_DOMAIN temporary=%1 reason=%2").arg(temporary ? QStringLiteral("1") : QStringLiteral("0"), reason));
    _inner->disconnectDomain(reason, temporary);
}

void ProbeHost::reconnectDomain()
{
    _report(QStringLiteral("RECONNECT_DOMAIN"));
    _inner->reconnectDomain();
}

void ProbeHost::signalErrorResolved(ErrorCode code)
{
    _report(QStringLiteral("ERROR_RESOLVED code=%1").arg(LoopbackFileProviderHost::errorCodeName(code)));
    _inner->signalErrorResolved(code);
}

void ProbeHost::reportTransferProgress(const QString &transferId, qint64 completed, qint64 total)
{
    qCDebug(lcProbeHost) << "Progress of" << transferId << completed << "/" << total;
    _inner->reportTransferProgress(transferId, completed, total);
}

void ProbeHost::requestExtensionTermination(const QString &reason)
{
    _report(QStringLiteral("TERMINATE_EXTENSION reason=%1").arg(reason));
    _inner->requestExtensionTermination(reason);
}
