// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include "ocsynclib.h"

#include <QDateTime>
#include <QList>
#include <QObject>
#include <QSettings>
#include <QString>
#include <QUuid>

namespace OCC {

/// See FileProviderPreservedData::notifier()
class OCSYNC_EXPORT FileProviderPreservedDataNotifier : public QObject
{
    Q_OBJECT
public:
    using QObject::QObject;

Q_SIGNALS:
    /// add(), dismiss() or dismissAll() changed, or may have changed, the entries of the account
    void changed(const QUuid &accountUuid);
};

/** Where removing an account's File Provider domain kept the user's unsynced files (macOS
 * PreserveDirtyUserData), for the GUI to show until the user dismisses them.
 *
 * The plugin adds an entry each time a removal preserved something; the GUI lists them (also after the
 * account's folders, or the account, are gone, and across restarts) and dismisses what was shown. Stored
 * in the settings given (ConfigFile::makeQSettings()), as the list "FileProvider/<account uuid without
 * braces>/preservedUserData" of {path, time}; the group of the account is left as it is otherwise.
 * Every change through add(), dismiss() or dismissAll() is announced by notifier(), in this process: a removal often ends after
 * the folders that asked for it are gone, so nothing else would tell the GUI.
 * Not thread-safe; main thread.
 */
class OCSYNC_EXPORT FileProviderPreservedData
{
public:
    struct Entry
    {
        QString path;
        /// when the removal kept it (UTC, whole seconds)
        QDateTime time;

        friend bool operator==(const Entry &a, const Entry &b) { return a.path == b.path && a.time == b.time; }
    };

    /// The entries of the account, oldest first.
    static QList<Entry> list(QSettings &settings, const QUuid &accountUuid);
    /// Appends an entry; one with the same path is replaced (moved to the end, with the new time). An empty path is ignored.
    static void add(QSettings &settings, const QUuid &accountUuid, const QString &path, const QDateTime &time = QDateTime::currentDateTimeUtc());
    /// Removes the entry with this path.
    static void dismiss(QSettings &settings, const QUuid &accountUuid, const QString &path);
    /// Removes every entry of the account.
    static void dismissAll(QSettings &settings, const QUuid &accountUuid);

    /// "FileProvider/<account uuid without braces>/preservedUserData"
    static QString key(const QUuid &accountUuid);

    /// Announces the changes of every account's entries; one per process.
    static FileProviderPreservedDataNotifier *notifier();
};

} // namespace OCC
