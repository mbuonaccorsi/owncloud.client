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

#include "folderwizard.h"
#include "folderwizard_p.h"

#include "folderwizardlocalpath.h"
#include "folderwizardselectivesync.h"

#include "spacespage.h"

#include "account.h"
#include "common/asserts.h"
#include "common/vfs.h"
#include "gui/application.h"
#include "gui/folder.h"
#include "theme.h"

#include "gui/folderman.h"

#include "libsync/graphapi/space.h"

#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QMessageBox>
#include <QUrl>


namespace OCC {

Q_LOGGING_CATEGORY(lcFolderWizard, "gui.folderwizard", QtInfoMsg)

QString FolderWizardPrivate::formatWarnings(const QStringList &warnings, bool isError)
{
    QString ret;
    if (warnings.count() == 1) {
        ret = isError ? QCoreApplication::translate("FolderWizard", "<b>Error:</b> %1").arg(warnings.first()) : QCoreApplication::translate("FolderWizard", "<b>Warning:</b> %1").arg(warnings.first());
    } else if (warnings.count() > 1) {
        QStringList w2;
        for (const auto &warning : warnings) {
            w2.append(QStringLiteral("<li>%1</li>").arg(warning));
        }
        ret = isError ? QCoreApplication::translate("FolderWizard", "<b>Error:</b><ul>%1</ul>").arg(w2.join(QString()))
                      : QCoreApplication::translate("FolderWizard", "<b>Warning:</b><ul>%1</ul>").arg(w2.join(QString()));
    }

    return ret;
}

QString FolderWizardPrivate::defaultSyncRoot() const
{
    // this should never happen when we have set up the account using spaces - there is ALWAYS a default root when spaces are in play
    // and they are always in play so this check is bogus. todo: #43
    if (!_account->hasDefaultSyncRoot()) {
        const auto folderType = FolderMan::NewFolderType::SpacesSyncRoot;
        return FolderMan::suggestSyncFolder(folderType, _account->uuid());
    } else {
        return _account->defaultSyncRoot();
    }
}

QUuid FolderWizardPrivate::uuid() const
{
    if (_account)
        return _account->uuid();
    return {};
}

FolderWizardPrivate::FolderWizardPrivate(FolderWizard *q, Account *account)
    : q_ptr(q)
    , _account(account)
    , _vfsMode(VfsPluginManager::instance().preferredVfsModeForNewFolders())
    , _folderWizardSourcePage(nullptr)
    , _folderWizardSelectiveSyncPage(nullptr)
{
    const bool forceVfs = Theme::instance()->forceVirtualFilesOption();
    if (_account) {
        const auto accountFolders = FolderMan::instance()->foldersForAccount(_account->uuid());
        const bool accountUsesFileProvider = std::any_of(accountFolders.cbegin(), accountFolders.cend(),
            [](Folder *f) { return f->definition().virtualFilesMode() == Vfs::MacFileProvider; });
        _useFileProvider = FolderWizard::usesFileProvider(_vfsMode, forceVfs, accountUsesFileProvider);

        _spacesPage = new SpacesPage(account->spacesManager(), q);
        q->setPage(FolderWizard::Page_Space, _spacesPage);
    }

    // the File Provider presents the Space as a whole in its domain: choosing the Space is all there is to it
    if (_useFileProvider) {
        qCInfo(lcFolderWizard) << "The new folder uses the File Provider: no local path and no selective sync";
        return;
    }

    _folderWizardSourcePage = new FolderWizardLocalPath(this);
    q->setPage(FolderWizard::Page_Source, _folderWizardSourcePage);

    // When VFS is available, and it is forced on, Spaces are meant to be synced as a whole.
    const bool showPage = _vfsMode == Vfs::Off || !forceVfs;
    if (showPage) {
        _folderWizardSelectiveSyncPage = new FolderWizardSelectiveSync(_account, this);
        q->setPage(FolderWizard::Page_SelectiveSync, _folderWizardSelectiveSyncPage);
    }
}

QString FolderWizardPrivate::initialLocalPath() const
{
    return FolderMan::instance()->findGoodPathForNewSyncFolder(
        defaultSyncRoot(), _spacesPage->currentSpace()->displayName(), FolderMan::NewFolderType::SpacesFolder, _account->uuid());
}

uint32_t FolderWizardPrivate::priority() const
{
    return _spacesPage->currentSpace()->sortPriority();
}

QUrl FolderWizardPrivate::davUrl() const
{
    auto url = _spacesPage->currentSpace()->webDavUrl();
    return url;
}

QString FolderWizardPrivate::spaceId() const
{
    return _spacesPage->currentSpace()->id();
}

QString FolderWizardPrivate::displayName() const
{
    return _spacesPage->currentSpace()->displayName();
}

bool FolderWizardPrivate::useVirtualFiles() const
{
    // todo: see other todo's related to DC-219. Basically we should simply not allow user to pick a local path that is not supported
    // for vfs if vfs is generally available. "Use virtual files" should not rely on the folder path check at all, as we should
    // block use of unsupported paths from the start (generally via account wizard and folder wizard gui's)
    // the File Provider has no local path to check
    if (_useFileProvider)
        return true;
    const bool useVirtualFiles = (Theme::instance()->forceVirtualFilesOption() && _vfsMode != Vfs::Off) || (_folderWizardSelectiveSyncPage && _folderWizardSelectiveSyncPage->useVirtualFiles());
    if (useVirtualFiles) {
        QString vfsSupported = Vfs::pathSupportDetail(initialLocalPath(), _vfsMode);
        if (!vfsSupported.isEmpty()) {
            auto msg = new QMessageBox(QMessageBox::Warning, FolderWizard::tr("Virtual files are not available for the selected folder"), vfsSupported,
                QMessageBox::Ok, ocApp()->mainWindow());
            msg->setAttribute(Qt::WA_DeleteOnClose);
            msg->open();
            return false;
        }
    }
    return useVirtualFiles;
}

FolderWizard::FolderWizard(Account *account, QWidget *parent)
    : QWizard(parent)
    , d_ptr(new FolderWizardPrivate(this, account))
{
    setWindowTitle(tr("Add Folder Sync Connection"));
    setObjectName("AddFolderSyncWizard");
    setOptions(QWizard::CancelButtonOnLeft);
    setButtonText(QWizard::FinishButton, tr("Add Sync Connection"));
    setWizardStyle(QWizard::ModernStyle);

    connect(this, &QWizard::accepted, this, &FolderWizard::sendResult);
}

void FolderWizard::sendResult()
{
    emit folderWizardAccepted(result());
}

FolderMan::SyncConnectionDescription FolderWizard::result()
{
    Q_D(FolderWizard);
    // the files live in the File Provider domain: FolderMan gives the folder its (stub) local path, there is no selective sync
    if (d->_useFileProvider) {
        // clang-format off
        return {
            d->davUrl(),
            d->spaceId(),
            QString(),
            d->remotePath(),
            d->displayName(),
            d->useVirtualFiles(),
            d->priority(),
            QSet<QString>{}
        };
        // clang-format on
    }

    // DC-219 todo:
    // check this local path to see if it supports vfs if vfs is in play - this check should happen before the wizard is completed,
    //     eg validate whatever page has the user choice of local path
    const QString localPath = d->_folderWizardSourcePage->localPath();
    // leave this until we fix the weird handling in account wizard that leaves the sync root empty if selective sync is chosen
    if (!d->_account->hasDefaultSyncRoot()) {
        if (FileSystem::isChildPathOf(localPath, d->defaultSyncRoot())) {
            d->_account->setDefaultSyncRoot(d->defaultSyncRoot());
            if (!QFileInfo::exists(d->defaultSyncRoot())) {
                OC_ASSERT(QDir().mkpath(d->defaultSyncRoot()));
            }
        }
    }

    // clang-format off
    return {
        d->davUrl(),
        d->spaceId(),
        localPath,
        d->remotePath(),
        d->displayName(),
        d->useVirtualFiles(),
        d->priority(),
        d->_folderWizardSelectiveSyncPage ? d->_folderWizardSelectiveSyncPage->selectiveSyncBlackList() : QSet<QString>{}
    };
    // clang-format on
}

} // end namespace
