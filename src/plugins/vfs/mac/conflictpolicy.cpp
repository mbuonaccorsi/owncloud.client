// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "conflictpolicy.h"

#include "common/checksums.h"
#include "common/utility.h"
#include "configfile.h"
#include "csync_exclude.h"

#include <QHash>

namespace OCC::FileProvider::ConflictPolicy {

QString conflictFileName(const QString &name, qint64 mtime)
{
    return Utility::makeConflictFileName(name, Utility::qDateTimeFromTime_t(mtime));
}

std::unique_ptr<ExcludedFiles> createDefaultExcludes()
{
    auto excludes = std::make_unique<ExcludedFiles>();
    ConfigFile::setupDefaultExcludeFilePaths(*excludes);
    excludes->reloadExcludeFiles();
    return excludes;
}

bool isExcludedName(const ExcludedFiles &excludes, const QString &relPath, bool isDir)
{
    QStringView path(relPath);
    while (path.startsWith(QLatin1Char('/'))) {
        path = path.mid(1);
    }
    while (path.endsWith(QLatin1Char('/'))) {
        path.chop(1);
    }
    if (path.isEmpty()) {
        return false;
    }
    const QStringView name = path.mid(path.lastIndexOf(QLatin1Char('/')) + 1);

    // also when the ignore lists could not be read
    if (name.compare(QLatin1String(".DS_Store"), Qt::CaseInsensitive) == 0) {
        return true;
    }
    // Microsoft Office (~$name.docx) and LibreOffice (.~lock.name#) lock files
    if (name.startsWith(QLatin1String("~$")) || name.startsWith(QLatin1String(".~lock."))) {
        return true;
    }

    const ItemType type = isDir ? ItemTypeDirectory : ItemTypeFile;
    auto match = excludes.traversalPatternMatch(path, type);
    if (match == CSYNC_FILE_EXCLUDE_CONFLICT) {
        // ExcludedFiles answers CONFLICT before it looks at the patterns: match them against the
        // name with its conflict marker defused, so that "a (conflicted copy …).txt~" or a ".part"
        // of a conflict copy stays local while the conflict copy itself syncs
        QString defused = name.toString();
        defused.replace(QLatin1String("(conflicted copy"), QLatin1String("(conflicted-copy"));
        defused.replace(QLatin1String("_conflict-"), QLatin1String("_conflict_"));
        const QString defusedPath = path.left(path.size() - name.size()).toString() + defused;
        match = excludes.traversalPatternMatch(defusedPath, type);
    }
    return match != CSYNC_NOT_EXCLUDED && match != CSYNC_FILE_EXCLUDE_CONFLICT;
}

EditConflictAction onEditVersionConflict(quint64 modifyOptions)
{
    if (modifyOptions & ModifyOption::FailOnConflict) {
        return EditConflictAction::FailWithVersionConflict;
    }
    return EditConflictAction::UploadConflictCopy;
}

CreateCollisionAction onCreateCollision(quint64 createOptions, const CollisionSide &local, const CollisionSide &server)
{
    if (local.isDir != server.isDir) {
        return CreateCollisionAction::FailWithFilenameCollision;
    }
    // two directories merge, as in the classic client: their children are created one by one
    if (local.isDir || (createOptions & CreateOption::MayAlreadyExist)) {
        return CreateCollisionAction::AdoptServerItem;
    }
    if (!local.isDir && sameContent(local.size, local.checksumHeader, server.size, server.checksumHeader)) {
        return CreateCollisionAction::AdoptServerItem;
    }
    return CreateCollisionAction::FailWithFilenameCollision;
}

CheckSums::Algorithm checksumTypeToCompare(const QByteArray &serverChecksumHeader)
{
    const auto header = ChecksumHeader::parseChecksumHeader(serverChecksumHeader);
    return header.isValid() ? header.type() : CheckSums::Algorithm::NONE;
}

bool sameContent(qint64 localSize, const QByteArray &localChecksumHeader, qint64 serverSize, const QByteArray &serverChecksumHeader)
{
    if (localSize != serverSize) {
        return false;
    }
    const auto local = ChecksumHeader::parseChecksumHeader(localChecksumHeader);
    const auto server = ChecksumHeader::parseChecksumHeader(serverChecksumHeader);
    if (!local.isValid() || !server.isValid() || local.type() != server.type()) {
        return false;
    }
    return local.checksum().compare(server.checksum(), Qt::CaseInsensitive) == 0;
}

DeleteAction onDelete(bool isDir, const QByteArray &baseContentVersion, const QByteArray &currentContentVersion)
{
    if (isDir || baseContentVersion.isEmpty() || baseContentVersion == currentContentVersion) {
        return DeleteAction::Delete;
    }
    return DeleteAction::RejectDeletion;
}

EditOfDeletedAction onEditOfRemotelyDeleted(bool parentExists)
{
    return parentExists ? EditOfDeletedAction::RecreateUnderParent : EditOfDeletedAction::FailWithNoSuchItem;
}

QString clashKey(const QString &name)
{
    // folding can leave a sequence that is no longer NFC: normalise again
    return name.normalized(QString::NormalizationForm_C).toCaseFolded().normalized(QString::NormalizationForm_C);
}

bool namesClash(const QString &a, const QString &b)
{
    return a != b && clashKey(a) == clashKey(b);
}

QStringList withheldNames(const QStringList &names, const QSet<QString> &alreadyShown)
{
    QHash<QString, QString> shown; // clash key → the name shown
    // the first of a group wins: names already shown first, then listing order
    for (const auto &name : names) {
        if (alreadyShown.contains(name)) {
            shown.tryEmplace(clashKey(name), name);
        }
    }
    for (const auto &name : names) {
        shown.tryEmplace(clashKey(name), name);
    }
    QStringList withheld;
    for (const auto &name : names) {
        if (shown.value(clashKey(name)) != name) {
            withheld.append(name);
        }
    }
    return withheld;
}

} // namespace OCC::FileProvider::ConflictPolicy
