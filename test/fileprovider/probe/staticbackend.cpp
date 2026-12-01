// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "staticbackend.h"

#include "fileproviderhost.h"
#include "itemconversion.h"

#include <QLoggingCategory>

#include <cerrno>
#include <cstring>
#include <unistd.h>

using namespace OCC::FileProvider;

Q_LOGGING_CATEGORY(lcProbeBackend, "fpprobe.backend", QtInfoMsg)

namespace {

const QString folderId = QStringLiteral("probe");
const QString helloId = QStringLiteral("probe-hello");
const QString unlistedId = QStringLiteral("probe-unlisted");

/// 2026-01-01T00:00:00Z
constexpr qint64 fixedMtime = 1767225600;

const QByteArray anchor = QByteArrayLiteral("fpprobe-static-anchor-1");

Item folderItem(const QString &id, const QString &parentId, const QString &name)
{
    Item item;
    item.id = id;
    item.parentId = parentId;
    item.name = name;
    item.isDir = true;
    item.mtime = fixedMtime;
    item.contentVersion = QByteArrayLiteral("d");
    item.metadataVersion = QByteArrayLiteral("d:0");
    item.caps = Capability::AllowsReading | Capability::AllowsContentEnumerating;
    return item;
}

Item helloItem()
{
    Item item;
    item.id = helloId;
    item.parentId = folderId;
    item.name = QStringLiteral("hello.txt");
    item.size = StaticBackend::helloContents().size();
    item.mtime = fixedMtime;
    item.contentVersion = QByteArrayLiteral("fpprobe-content-1");
    item.metadataVersion = QByteArrayLiteral("fpprobe-content-1:0");
    item.caps = Capability::AllowsReading | Capability::AllowsEvicting;
    return item;
}

std::optional<Item> itemFor(const QString &id)
{
    if (id == folderId) {
        return folderItem(folderId, rootContainerId(), QStringLiteral("probe"));
    }
    if (id == helloId) {
        return helloItem();
    }
    if (id == unlistedId) {
        return folderItem(unlistedId, folderId, QStringLiteral("unlisted"));
    }
    return {};
}

Error error(ErrorCode code, const QString &message)
{
    return {code, message, {}};
}

void closeFd(int fd)
{
    if (fd >= 0) {
        ::close(fd);
    }
}

/// Writes all of data to fd; false with errno set on failure.
bool writeAll(int fd, const QByteArray &data)
{
    qsizetype done = 0;
    while (done < data.size()) {
        const ssize_t n = ::write(fd, data.constData() + done, static_cast<size_t>(data.size() - done));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        done += n;
    }
    return true;
}

} // namespace

StaticBackend::StaticBackend(qint64 protocolVersion, const QString &domainId, Report report)
    : _protocolVersion(protocolVersion)
    , _domainId(domainId)
    , _report(std::move(report))
{
}

void StaticBackend::setHost(FileProviderHost *host)
{
    _host = host;
}

QByteArray StaticBackend::helloContents()
{
    // keep in sync with HELLO_CONTENTS in test/fileprovider/live_gate_l0.sh
    return QByteArrayLiteral("ownCloud File Provider probe: hello\n");
}

void StaticBackend::hello(qint64 protocolVersion, const QString &domainIdentifier, HelloCompletion completion)
{
    _report(QStringLiteral("HELLO version=%1").arg(protocolVersion));
    if (protocolVersion != _protocolVersion) {
        qCWarning(lcProbeBackend) << "hello: the extension speaks protocol" << protocolVersion << ", the probe" << _protocolVersion;
        completion({}, false, QStringLiteral("owncloud-fpprobe"));
        return;
    }
    if (domainIdentifier != _domainId) {
        qCWarning(lcProbeBackend) << "hello: the extension serves domain" << domainIdentifier << ", not" << _domainId;
        completion(error(ErrorCode::NotPermitted, QStringLiteral("This backend serves domain %1, not %2").arg(_domainId, domainIdentifier)), false, {});
        return;
    }
    qCInfo(lcProbeBackend) << "hello: protocol" << protocolVersion << "domain" << domainIdentifier;
    completion({}, true, QStringLiteral("owncloud-fpprobe"));
}

void StaticBackend::itemForIdentifier(const QString &id, ItemCompletion completion)
{
    qCInfo(lcProbeBackend) << "itemForIdentifier" << id;
    if (id == rootContainerId()) {
        completion({}, rootContainerItem(QStringLiteral("Probe")));
        return;
    }
    if (const auto item = itemFor(id)) {
        completion({}, *item);
        return;
    }
    completion(error(ErrorCode::NoSuchItem, QStringLiteral("No item %1").arg(id)), {});
}

void StaticBackend::enumerateItems(const QString &containerId, const QByteArray &page, EnumerateItemsCompletion completion)
{
    _report(QStringLiteral("ENUMERATE container=%1").arg(containerId));
    qCInfo(lcProbeBackend) << "enumerateItems" << containerId << "page" << page;
    // every listing is a single page: a page token can only be a stale one
    if (!page.isEmpty()) {
        completion(error(ErrorCode::PageExpired, QStringLiteral("The probe serves single pages")), {}, {});
        return;
    }
    if (containerId == rootContainerId()) {
        completion({}, {*itemFor(folderId)}, {});
    } else if (containerId == folderId) {
        completion({}, {*itemFor(helloId), *itemFor(unlistedId)}, {});
    } else if (containerId == unlistedId) {
        completion({}, {}, {});
    } else if (containerId == workingSetId()) {
        completion({}, {*itemFor(folderId), *itemFor(helloId), *itemFor(unlistedId)}, {});
    } else {
        completion(error(ErrorCode::NoSuchItem, QStringLiteral("No container %1").arg(containerId)), {}, {});
    }
}

void StaticBackend::currentSyncAnchor(const QString &containerId, AnchorCompletion completion)
{
    qCInfo(lcProbeBackend) << "currentSyncAnchor" << containerId;
    completion({}, anchor);
}

void StaticBackend::enumerateChanges(const QString &containerId, const QByteArray &fromAnchor, qint64 limit, EnumerateChangesCompletion completion)
{
    qCInfo(lcProbeBackend) << "enumerateChanges" << containerId << "from" << fromAnchor << "limit" << limit;
    completion({}, {}, {}, anchor, false);
}

void StaticBackend::fetchContents(const QString &id, const QByteArray &requestedVersion, int fd, const QString &transferId, ItemCompletion completion)
{
    _report(QStringLiteral("FETCH id=%1").arg(id));
    qCInfo(lcProbeBackend) << "fetchContents" << id << "version" << requestedVersion << "transfer" << transferId;
    if (id != helloId) {
        closeFd(fd);
        completion(error(ErrorCode::NoSuchItem, QStringLiteral("No file %1").arg(id)), {});
        return;
    }
    const QByteArray contents = helloContents();
    if (_host) {
        _host->reportTransferProgress(transferId, 0, contents.size());
    }
    if (fd < 0 || !writeAll(fd, contents)) {
        const QString message = fd < 0 ? QStringLiteral("No descriptor") : QString::fromLocal8Bit(strerror(errno));
        closeFd(fd);
        qCWarning(lcProbeBackend) << "fetchContents: writing failed:" << message;
        completion(error(ErrorCode::CannotSynchronize, QStringLiteral("Writing %1 failed: %2").arg(id, message)), {});
        return;
    }
    closeFd(fd);
    if (_host) {
        _host->reportTransferProgress(transferId, contents.size(), contents.size());
    }
    completion({}, helloItem());
}

void StaticBackend::createItem(const Item &itemTemplate, quint64, int fd, quint64, const QString &, WriteCompletion completion)
{
    qCInfo(lcProbeBackend) << "createItem" << itemTemplate.name << "in" << itemTemplate.parentId << ": refused";
    closeFd(fd);
    completion(error(ErrorCode::NotPermitted, QStringLiteral("The probe is read-only")), {}, 0, false);
}

void StaticBackend::modifyItem(const Item &item, const ItemVersion &, quint64, int fd, quint64, const QString &, WriteCompletion completion)
{
    qCInfo(lcProbeBackend) << "modifyItem" << item.id << ": refused";
    closeFd(fd);
    completion(error(ErrorCode::NotPermitted, QStringLiteral("The probe is read-only")), {}, 0, false);
}

void StaticBackend::deleteItem(const QString &id, const ItemVersion &, quint64, ErrorCompletion completion)
{
    qCInfo(lcProbeBackend) << "deleteItem" << id << ": refused";
    completion(error(ErrorCode::NotPermitted, QStringLiteral("The probe is read-only")));
}

void StaticBackend::cancelTransfer(const QString &transferId)
{
    // fetchContents completes synchronously: nothing is ever running
    qCInfo(lcProbeBackend) << "cancelTransfer" << transferId;
}

void StaticBackend::materializedItemsChanged(const QStringList &ids, bool isLastBatch, DoneCompletion completion)
{
    qCInfo(lcProbeBackend) << "materializedItemsChanged" << ids << "last batch" << isLastBatch;
    completion();
}

void StaticBackend::performAction(const QString &actionId, const QStringList &itemIds, ErrorCompletion completion)
{
    qCInfo(lcProbeBackend) << "performAction" << actionId << itemIds << ": refused";
    completion(error(ErrorCode::NotPermitted, QStringLiteral("The probe has no actions")));
}
