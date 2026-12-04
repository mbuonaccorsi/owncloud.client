// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "fileproviderhost.h"
#include "fileproviderhost_mac.h"

#ifdef OC_FP_LOOPBACK_HOST
#include "fileproviderhost_loopback.h"
#endif

namespace OCC::FileProvider {

FileProviderHost *createFileProviderHost(const QString &domainId, QObject *parent)
{
#ifdef OC_FP_LOOPBACK_HOST
    // Unit tests run without the File Provider: a plain directory stands in for the domain. Only a build with
    // BUILD_TESTING honours the variable (src/plugins/vfs/mac/CMakeLists.txt); any other always gets the real host.
    const QString testRoot = qEnvironmentVariable("OWNCLOUD_FILEPROVIDER_TEST_ROOT");
    if (!testRoot.isEmpty()) {
        return new LoopbackFileProviderHost(domainId, testRoot, parent);
    }
#endif
    return new MacFileProviderHost(domainId, parent);
}

} // namespace OCC::FileProvider
