// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "fileproviderpreserveddata.h"

#include <QTimeZone>
#include <QVariantMap>

using namespace OCC;

namespace {

void store(QSettings &settings, const QUuid &accountUuid, const QList<FileProviderPreservedData::Entry> &entries)
{
    if (entries.isEmpty()) {
        settings.remove(FileProviderPreservedData::key(accountUuid));
        return;
    }
    QVariantList values;
    for (const auto &entry : entries) {
        values.append(QVariantMap{{QStringLiteral("path"), entry.path}, {QStringLiteral("time"), entry.time.toSecsSinceEpoch()}});
    }
    settings.setValue(FileProviderPreservedData::key(accountUuid), values);
}

}

FileProviderPreservedDataNotifier *FileProviderPreservedData::notifier()
{
    static FileProviderPreservedDataNotifier instance;
    return &instance;
}

QString FileProviderPreservedData::key(const QUuid &accountUuid)
{
    return QStringLiteral("FileProvider/%1/preservedUserData").arg(accountUuid.toString(QUuid::WithoutBraces));
}

QList<FileProviderPreservedData::Entry> FileProviderPreservedData::list(QSettings &settings, const QUuid &accountUuid)
{
    QList<Entry> entries;
    const auto values = settings.value(key(accountUuid)).toList();
    for (const auto &value : values) {
        const auto map = value.toMap();
        const QString path = map.value(QStringLiteral("path")).toString();
        if (!path.isEmpty()) {
            entries.append({path, QDateTime::fromSecsSinceEpoch(map.value(QStringLiteral("time")).toLongLong(), QTimeZone::UTC)});
        }
    }
    return entries;
}

void FileProviderPreservedData::add(QSettings &settings, const QUuid &accountUuid, const QString &path, const QDateTime &time)
{
    if (path.isEmpty()) {
        return;
    }
    auto entries = list(settings, accountUuid);
    entries.removeIf([&](const Entry &entry) { return entry.path == path; });
    entries.append({path, time.toUTC()});
    store(settings, accountUuid, entries);
    Q_EMIT notifier()->changed(accountUuid);
}

void FileProviderPreservedData::dismiss(QSettings &settings, const QUuid &accountUuid, const QString &path)
{
    auto entries = list(settings, accountUuid);
    entries.removeIf([&](const Entry &entry) { return entry.path == path; });
    store(settings, accountUuid, entries);
    Q_EMIT notifier()->changed(accountUuid);
}

void FileProviderPreservedData::dismissAll(QSettings &settings, const QUuid &accountUuid)
{
    settings.remove(key(accountUuid));
    Q_EMIT notifier()->changed(accountUuid);
}
