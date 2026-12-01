// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "offlinespaceservice.h"

#include "itemconversion.h"

#include <unistd.h>

using namespace OCC;
using namespace OCC::FileProvider;

namespace {

Error unreachable()
{
    return {ErrorCode::ServerUnreachable, QStringLiteral("The Space is not connected to the server"), {}};
}

void closeDescriptor(int fd)
{
    if (fd >= 0) {
        ::close(fd);
    }
}

} // namespace

OfflineSpaceService::OfflineSpaceService(const SpaceRow &space, QObject *parent)
    : SpaceService(parent)
    , _space(space)
{
}

OfflineSpaceService::~OfflineSpaceService() = default;

QString OfflineSpaceService::rootItemId(const QString &spaceId)
{
    return QStringLiteral("offline:") + spaceId;
}

void OfflineSpaceService::start(std::function<void(const Error &error, const Item &rootItem)> completion)
{
    // not stored: converted with the single conversion all the same
    StoredItem root;
    root.id = rootItemId(_space.spaceId);
    root.spaceId = _space.spaceId;
    root.parentId = rootContainerId();
    root.name = _space.folderName;
    root.isDir = true;
    completion({}, toItem(root, writable()));
}

void OfflineSpaceService::stop() { }

void OfflineSpaceService::requestScan() { }

void OfflineSpaceService::setHostState(Vfs::HostState) { }

QString OfflineSpaceService::spaceId() const
{
    return _space.spaceId;
}

void OfflineSpaceService::itemForIdentifier(const QString &, ItemCompletion completion)
{
    completion(unreachable(), {});
}

void OfflineSpaceService::enumerateItems(const QString &, const QByteArray &, EnumerateItemsCompletion completion)
{
    completion(unreachable(), {}, {});
}

void OfflineSpaceService::fetchContents(const QString &, const QByteArray &, int fd, const QString &, ItemCompletion completion)
{
    closeDescriptor(fd);
    completion(unreachable(), {});
}

void OfflineSpaceService::createItem(const Item &, quint64, int fd, quint64, const QString &, WriteCompletion completion)
{
    closeDescriptor(fd);
    completion(unreachable(), {}, 0, false);
}

void OfflineSpaceService::modifyItem(const Item &, const ItemVersion &, quint64, int fd, quint64, const QString &, WriteCompletion completion)
{
    closeDescriptor(fd);
    completion(unreachable(), {}, 0, false);
}

void OfflineSpaceService::deleteItem(const QString &, const ItemVersion &, quint64, ErrorCompletion completion)
{
    completion(unreachable());
}

void OfflineSpaceService::cancelTransfer(const QString &) { }

void OfflineSpaceService::performAction(const QString &, const QStringList &, ErrorCompletion completion)
{
    completion(unreachable());
}
