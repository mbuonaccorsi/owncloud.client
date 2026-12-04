// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "itemconversion.h"

#include "common/remotepermissions.h"

namespace OCC::FileProvider {

ItemVersion versionOf(const StoredItem &item)
{
    const QByteArray metaRev = QByteArray::number(item.metaRev);
    if (item.isDir) {
        return {QByteArrayLiteral("d"), QByteArrayLiteral("d:") + metaRev};
    }
    const QByteArray etag = item.etag.toUtf8();
    return {item.checksum.isEmpty() ? etag : item.checksum, etag + ':' + metaRev};
}

Item toItem(const StoredItem &item, bool writable)
{
    Item out;
    out.id = item.id;
    out.parentId = item.parentId;
    out.name = item.name;
    out.isDir = item.isDir;
    // a directory's size and mtime never trigger an update (ItemStore), so the size is not sent
    out.size = item.isDir ? 0 : item.size;
    out.mtime = item.mtime;
    const auto version = versionOf(item);
    out.contentVersion = version.contentVersion;
    out.metadataVersion = version.metadataVersion;
    out.shared = item.shared;
    out.pinned = item.pin == PinState::AlwaysLocal;
    out.policy = out.pinned ? ContentPolicy::EagerKeep : ContentPolicy::Inherited;

    out.caps = Capability::AllowsReading;
    out.caps |= item.isDir ? Capability::AllowsContentEnumerating : Capability::AllowsEvicting;

    const auto perms = RemotePermissions::fromServerString(item.perms);
    const bool canAddSubItems = perms.hasPermission(RemotePermissions::CanAddFile) || perms.hasPermission(RemotePermissions::CanAddSubDirectories);

    if (item.parentId == rootContainerId()) {
        // a Space root: no rename, move or delete
        if (writable && canAddSubItems) {
            out.caps |= Capability::AllowsAddingSubItems;
        }
        return out;
    }
    if (!writable) {
        return out;
    }

    if (item.isDir) {
        if (canAddSubItems) {
            out.caps |= Capability::AllowsAddingSubItems;
        }
    } else if (perms.hasPermission(RemotePermissions::CanWrite)) {
        out.caps |= Capability::AllowsWriting;
    }
    if (perms.hasPermission(RemotePermissions::CanDelete)) {
        out.caps |= Capability::AllowsDeleting;
    }
    if (perms.hasPermission(RemotePermissions::CanRename)) {
        out.caps |= Capability::AllowsRenaming;
    }
    if (perms.hasPermission(RemotePermissions::CanMove)) {
        out.caps |= Capability::AllowsReparenting;
    }
    return out;
}

Item rootContainerItem(const QString &displayName)
{
    Item out;
    out.id = rootContainerId();
    out.parentId = rootContainerId();
    out.name = displayName;
    out.isDir = true;
    out.contentVersion = QByteArrayLiteral("d");
    out.metadataVersion = QByteArrayLiteral("d:0");
    out.caps = Capability::AllowsReading | Capability::AllowsContentEnumerating;
    return out;
}

} // namespace OCC::FileProvider
