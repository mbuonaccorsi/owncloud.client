// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include "fptypes.h"
#include "itemstore.h"

#include <QString>

/*
 * The single conversion from store rows to wire items. Nothing else builds
 * an Item's versions, capabilities or policy.
 *
 * Versions:
 * - files: contentVersion = checksum if non-empty, else etag (UTF-8);
 *   metadataVersion = etag + ":" + metaRev.
 * - directories: contentVersion = "d"; metadataVersion = "d:" + metaRev
 *   (a directory's etag is part of no version).
 *
 * Directories: size is always 0 and mtime is the stored one, best-effort.
 * Directory size/mtime never trigger an update: ItemStore takes no change_seq
 * for a directory's etag, size or mtime alone.
 *
 * Capabilities (plan §2.3), from perms (RemotePermissions::fromServerString,
 * so an empty perms string grants nothing):
 * - every item: AllowsReading, plus AllowsContentEnumerating for directories
 *   and AllowsEvicting for files;
 * - writable: W → AllowsWriting (files), D → AllowsDeleting, N → AllowsRenaming,
 *   V → AllowsReparenting, C or K → AllowsAddingSubItems (directories);
 * - a Space root (parentId == rootContainerId()): AllowsReading,
 *   AllowsContentEnumerating and, when writable and perms has C or K,
 *   AllowsAddingSubItems only;
 * - not writable (read-only phase): the "every item" set only.
 *
 * Policy: pin == AlwaysLocal → EagerKeep and pinned; else Inherited, not pinned.
 */

namespace OCC::FileProvider {

/// The item version of a row (see above).
ItemVersion versionOf(const StoredItem &item);

/// The wire item of a row. writable is false while the backend serves reads only.
Item toItem(const StoredItem &item, bool writable);

/// The synthetic domain root: a directory with AllowsReading and AllowsContentEnumerating only.
Item rootContainerItem(const QString &displayName);

} // namespace OCC::FileProvider
