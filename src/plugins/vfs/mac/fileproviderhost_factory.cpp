// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "fileproviderhost.h"
#include "fileproviderhost_loopback.h"
#include "fileproviderhost_mac.h"

namespace OCC::FileProvider {

FileProviderHost *createFileProviderHost(const QString &domainId, QObject *parent)
{
    // Unit tests run without the File Provider: a plain directory stands in for the domain.
    const QString testRoot = qEnvironmentVariable("OWNCLOUD_FILEPROVIDER_TEST_ROOT");
    if (!testRoot.isEmpty()) {
        return new LoopbackFileProviderHost(domainId, testRoot, parent);
    }
    return new MacFileProviderHost(domainId, parent);
}

} // namespace OCC::FileProvider
