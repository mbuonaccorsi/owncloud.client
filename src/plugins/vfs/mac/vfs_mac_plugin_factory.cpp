// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "vfs_mac.h"
#include "common/vfs.h"

#include <QtPlugin>


namespace OCC {

class MacVfsPluginFactory : public QObject, public DefaultPluginFactory<VfsMac>
{
    Q_OBJECT
    Q_PLUGIN_METADATA(IID "org.owncloud.PluginFactory" FILE "vfspluginmetadata.json")
    Q_INTERFACES(OCC::PluginFactory)
};

}

#include "vfs_mac_plugin_factory.moc"
