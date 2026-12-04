/*
 * Copyright (C) Lisa Reese <lisa.reese@kiteworks.com>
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

#include "gui/owncloudguilib.h"

#include <QUuid>
#include <QWidget>

class QStandardItemModel;
class QItemSelectionModel;
class QTreeView;
class QLabel;
class QPushButton;
class QMenu;

namespace OCC {

class ButtonDelegate;

class OWNCLOUDGUI_EXPORT AccountFoldersView : public QWidget
{
    Q_OBJECT
public:
    /// Where the system kept unsynced files when File Provider data was removed, see setPreservedDataNotices()
    struct PreservedDataNotice
    {
        QUuid accountId;
        QString path;
        /// plain text
        QString text;
        /// "Show in Finder" is offered only for a path that exists
        bool pathExists = false;
    };

    explicit AccountFoldersView(QWidget *parent = nullptr);

    void setItemModels(QStandardItemModel *model, QItemSelectionModel *selectionModel);
    void setFolderActions(QList<QAction *> actions);
    void setSyncedFolderCount(int synced, int total);
    void enableAddFolder(bool enableAdd);
    /// The account's virtual files switch: hidden for an empty text
    void setVirtualFilesSwitch(const QString &text);
    /// The notice that the account's File Provider is switched off in the system settings, with a button to open them
    void setProviderSettingsNotice(bool visible);
    /// One notice per entry, each with "Show in Finder" and "Dismiss"; none hides the area
    void setPreservedDataNotices(const QList<PreservedDataNotice> &notices);
    void setMenuActions(QList<QAction *> actions);
    void updatePaletteAndIcons();

signals:
    void addFolderTriggered();
    void virtualFilesSwitchTriggered();
    void openProviderSettingsTriggered();
    void showPreservedDataTriggered(const QString &path);
    void dismissPreservedDataTriggered(const QUuid &accountId, const QString &path);
    void requestActionsUpdate();

protected:
    bool eventFilter(QObject *obj, QEvent *ev) override;

    void updatePalette();

private:
    void buildView();
    void popItemMenu(const QPoint &pos);
    void refreshMenu();
    bool performBizarreSetupOnTreeView();

    QTreeView *_treeView = nullptr;
    ButtonDelegate *_buttonDel = nullptr;
    QLabel *_syncedFolderCountLabel = nullptr;
    QPushButton *_addFolderButton = nullptr;
    QPushButton *_virtualFilesSwitchButton = nullptr;
    QWidget *_providerSettingsNotice = nullptr;
    QWidget *_preservedDataNotices = nullptr;
    QMenu *_itemMenu = nullptr;
    bool _firstShowAfterCreation = true;
};
}
