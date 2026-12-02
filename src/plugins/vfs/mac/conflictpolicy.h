// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include "fptypes.h"

#include "common/checksumalgorithms.h"

#include <QByteArray>
#include <QSet>
#include <QString>
#include <QStringList>

#include <memory>

class ExcludedFiles;

/*
 * Conflict file naming, the local ignore list and the decision table of plan §4.7, as pure
 * functions: no I/O and no network. SpaceBackend gathers the facts (a PUT's error, a depth-0
 * listing, the stored row) and acts on the decision.
 *
 * Plan §4.7, row by row:
 * 1. An edit upload gets 412 (VersionConflict): onEditVersionConflict() → UploadConflictCopy:
 *    upload the local content as conflictFileName() next to it, then reply to modifyItem with the
 *    server's current item for the original id (shouldFetchContent = true).
 * 2. The same with ModifyOption::FailOnConflict: onEditVersionConflict() → FailWithVersionConflict,
 *    no copy.
 * 3. createItem whose name the server has: onCreateCollision() → AdoptServerItem (reply with the
 *    server's item; two directories always merge), CreateUnderConflictName (the local item is
 *    created as conflictFileName() next to the server's and the reply is that item; the system
 *    renames the local item to it), or, for a re-import of a file with local contents that may
 *    differ from the server's, UploadConflictCopy (as row 1). Never FilenameCollision (ruling 6a):
 *    the system answers it by renaming the server's item, which may be another user's.
 *    A rename or move onto a name the server has goes to conflictFileName() of that name in the
 *    target directory as well (SpaceBackend::modifyItem()).
 * 4. deleteItem of something changed remotely since its base version: onDelete() → Delete
 *    (directories, unchanged files) or RejectDeletion (DeletionRejected with the current item).
 * 5. An edit upload of something deleted remotely (PUT 404/409, NoSuchItem; or a 412 whose
 *    follow-up lookup finds no item, since If-Match on a missing resource fails as well):
 *    onEditOfRemotelyDeleted() → RecreateUnderParent (upload as a new file, no If-Match) or
 *    FailWithNoSuchItem.
 * 6. Names clashing case-insensitively or under Unicode normalisation in one directory:
 *    withheldNames() picks the ones to withhold (listed in the client's "not synced" list).
 */

namespace OCC::FileProvider::ConflictPolicy {

/// The longest conflict copy name, in UTF-8 bytes: APFS takes 255, the classic client excludes
/// names longer than 254 (csync_exclude.cpp), so a copy stays syncable everywhere.
constexpr qsizetype MaxNameBytes = 254;

/** The name of a conflict copy of name, in the classic client's pattern (Utility::makeConflictFileName):
 * "a (conflicted copy 2026-12-01 101500).txt", from the local content's mtime (seconds since the epoch)
 * as the classic client does (OwncloudPropagator::createConflict). name may be a relative path.
 *
 * The file name never exceeds MaxNameBytes: when the marker (36 bytes) makes it longer, the part
 * before the extension is shortened at a grapheme boundary (never inside a code point); the marker
 * and the extension stay whole. An extension too long to keep is shortened with the rest, and the
 * marker goes last.
 */
QString conflictFileName(const QString &name, qint64 mtime);

/** An ExcludedFiles with the client's ignore lists: the system list (sync-exclude.lst) and the
 * user's list when it exists (ConfigFile::setupDefaultExcludeFilePaths), loaded.
 */
std::unique_ptr<ExcludedFiles> createDefaultExcludes();

/** Whether createItem must keep this item local (ExcludedFromSync, no server call; plan §4.5).
 *
 * relPath is relative to the Space root, without a leading slash. Excluded are: .DS_Store, Office
 * lock files (~$*, .~lock.*), and whatever excludes matches (patterns, over-long names, the
 * journal and log names). Not excluded: hidden files in general (.gitignore syncs), and conflict
 * copies — in a File Provider domain every conflict copy is created on the server (row 1), so a
 * local file with such a name is the user's own; the classic client's conflict exclusion
 * (CSYNC_FILE_EXCLUDE_CONFLICT) is skipped. The patterns still apply to such a name: an editor's
 * backup, swap or partial file of a conflict copy stays local.
 * The parents of relPath are not checked (they exist on the server).
 */
bool isExcludedName(const ExcludedFiles &excludes, const QString &relPath, bool isDir);

/// Rows 1 and 2.
enum class EditConflictAction {
    /// upload the local content as conflictFileName(), reply with the server's current item
    UploadConflictCopy,
    /// reply VersionConflict (localVersionConflictingWithServer), make no copy
    FailWithVersionConflict,
};

/// Rows 1 and 2: an edit upload got 412 and the server's item exists. modifyOptions: ModifyOption bits.
EditConflictAction onEditVersionConflict(quint64 modifyOptions);

/// What createItem knows of one side of a name collision.
struct CollisionSide
{
    bool isDir = false;
    qint64 size = 0;
    /// "TYPE:hex"; for the server the stored/listed best checksum, for the local content one of the
    /// type checksumTypeToCompare() names. Empty when unknown.
    QByteArray checksumHeader;
    /// Whether the side has contents at all: false for a file the system found dataless (createItem
    /// without contents). Directories and the server side always have.
    bool hasContents = true;
    /// Modification time, seconds since the epoch; 0 when unknown.
    qint64 mtime = 0;
};

/// Row 3.
enum class CreateCollisionAction {
    /// reply with the server's item, upload nothing
    AdoptServerItem,
    /** create the local item as conflictFileName() next to the server's (PUT with If-None-Match: *, or MKCOL; the next name
     * when that one is taken too) and reply with it; the server's item stays as it is (ruling 6a)
     */
    CreateUnderConflictName,
    /** keep the server's file: upload the local content as conflictFileName() next to it, reply with
     * the server's item and shouldFetchContent = true (row 1, for a re-import)
     */
    UploadConflictCopy,
};

/** Row 3: createItem of a name the server already has.
 *
 * Any type mismatch (a file on a folder, a folder on a file): CreateUnderConflictName. Two
 * directories: adopt (they merge, as in the classic client: the user creates "Photos" while another
 * device has just created it on the server). Two files:
 * - with the same content (sameContent()), or, when the server has no usable checksum, the local
 *   file's size and mtime (both known) equal to the server's (classic discovery's rule; a retried
 *   create whose PUT was applied finds its own upload): adopt;
 * - CreateOption::MayAlreadyExist (a re-import): adopt when the local file has no contents (found
 *   dataless: nothing local to lose); else, content different or unknown, UploadConflictCopy, so
 *   that local bytes never uploaded are neither taken for the server's nor lost;
 * - otherwise (different or unknown content): CreateUnderConflictName.
 * A file without contents has nothing to create under another name: SpaceBackend answers it as when
 * the server has nothing of that name.
 */
CreateCollisionAction onCreateCollision(quint64 createOptions, const CollisionSide &local, const CollisionSide &server);

/// The algorithm the local content must be hashed with to compare it to the server's checksum; NONE when it has none usable.
CheckSums::Algorithm checksumTypeToCompare(const QByteArray &serverChecksumHeader);

/** Whether two files have the same content: equal sizes and two valid checksum headers of the same
 * algorithm with equal values (hex compared case-insensitively). An empty or unparsable header is
 * never the same content.
 */
bool sameContent(qint64 localSize, const QByteArray &localChecksumHeader, qint64 serverSize, const QByteArray &serverChecksumHeader);

/// Row 4.
enum class DeleteAction {
    /// delete on the server (404 counts as success)
    Delete,
    /// reply DeletionRejected with the current item, so that the newer server version reappears
    RejectDeletion,
};

/** Row 4: deleteItem with its base version.
 *
 * Directories are deleted, as the classic client does. A file is deleted unless its current
 * contentVersion (itemconversion.h: checksum, else etag) differs from the base version's; an
 * empty base contentVersion (unknown) deletes. Metadata changes (a remote rename) don't reject.
 */
DeleteAction onDelete(bool isDir, const QByteArray &baseContentVersion, const QByteArray &currentContentVersion);

/// Row 5.
enum class EditOfDeletedAction {
    /// upload the local content as a new file at the item's path (no If-Match)
    RecreateUnderParent,
    /// reply NoSuchItem
    FailWithNoSuchItem,
};

/// Row 5: an edit upload of an item that is gone on the server.
EditOfDeletedAction onEditOfRemotelyDeleted(bool parentExists);

/** Row 6: the key two names clash on: NFC-normalised and case-folded.
 *
 * The server is case- and normalisation-sensitive, APFS usually neither.
 */
QString clashKey(const QString &name);

/// Whether a and b are different names with the same clashKey().
bool namesClash(const QString &a, const QString &b);

/** Row 6: the names of one directory listing to withhold.
 *
 * Of each group of clashing names one is shown: a name in alreadyShown (the stored, visible one)
 * when there is one, else the first in listing order; the others are returned, in listing order.
 * A stable choice keeps a later listing from swapping which one is visible.
 */
QStringList withheldNames(const QStringList &names, const QSet<QString> &alreadyShown = {});

} // namespace OCC::FileProvider::ConflictPolicy
