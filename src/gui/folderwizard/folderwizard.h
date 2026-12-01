/*
 * Copyright (C) by Duncan Mac-Vicar P. <duncan@kde.org>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY
 * or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License
 * for more details.
 */

#pragma once

#include <QUrl>
#include <QWizard>

#include "common/vfs.h"
#include "gui/folderman.h"

class QCheckBox;
class QTreeWidgetItem;

class Ui_FolderWizardTargetPage;

namespace OCC {

class FolderWizardPrivate;

/**
 * @brief The FolderWizard class
 * @ingroup gui
 */
class FolderWizard : public QWizard
{
    Q_OBJECT
public:
    enum PageType {
        Page_Space,
        Page_Source,
        Page_Target,
        Page_SelectiveSync
    };
    Q_ENUM(PageType)

    explicit FolderWizard(Account *account, QWidget *parent);

    /// What the wizard asks for, decided when it is created
    struct Setup
    {
        /// the new folder uses the macOS File Provider: its files live in the File Provider domain
        bool useFileProvider = false;
        bool showLocalPathPage = true;
        bool showSelectiveSyncPage = true;
        /// the vfs mode a folder with a local path can use
        Vfs::Mode localVfsMode = Vfs::Off;
        /// the account's folders use the File Provider, which this build can't load: the wizard adds no folder at all
        bool fileProviderUnavailable = false;
    };

    /**
     * mode is VfsPluginManager::preferredVfsModeForNewFolders(), accountUsesFileProvider FolderMan::accountUsesFileProvider().
     *
     * An account's folders all use the File Provider or none does: the account decides, the theme only when the account
     * is created. A File Provider folder has neither a local path nor selective sync.
     */
    static Setup setup(Vfs::Mode mode, bool themeForcesVfs, bool accountUsesFileProvider)
    {
        Setup setup;
        if (accountUsesFileProvider && mode != Vfs::MacFileProvider) {
            setup.fileProviderUnavailable = true;
            setup.showLocalPathPage = false;
            setup.showSelectiveSyncPage = false;
            return setup;
        }
        setup.useFileProvider = mode == Vfs::MacFileProvider && accountUsesFileProvider;
        setup.localVfsMode = mode == Vfs::MacFileProvider ? Vfs::Off : mode;
        setup.showLocalPathPage = !setup.useFileProvider;
        // When VFS is available, and it is forced on, Spaces are meant to be synced as a whole.
        setup.showSelectiveSyncPage = !setup.useFileProvider && (setup.localVfsMode == Vfs::Off || !themeForcesVfs);
        return setup;
    }

    /// The result for a File Provider folder: FolderMan gives it its (stub) local path, it has no selective sync
    static FolderMan::SyncConnectionDescription fileProviderResult(FolderMan::SyncConnectionDescription description)
    {
        description.localPath.clear();
        description.useVirtualFiles = true;
        description.selectiveSyncBlackList.clear();
        return description;
    }

    FolderMan::SyncConnectionDescription result();
    Q_DECLARE_PRIVATE(FolderWizard)

signals:
    void folderWizardAccepted(OCC::FolderMan::SyncConnectionDescription result);

private:
    void sendResult();


private:
    QScopedPointer<FolderWizardPrivate> d_ptr;
};

} // namespace OCC
