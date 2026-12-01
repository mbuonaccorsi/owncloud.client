// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

// Objective-C declarations visible to the extension's Swift code (and to
// FileProviderExtTests, which compiles the same sources): the wire contract
// shared with the client's mac VFS plugin, and the Darwin notification API
// that rings the bell.

#import "../Shared/OCFileProviderKeys.h"
#import "../Shared/OCFileProviderProtocol.h"
#import "../Shared/OCFileProviderInterfaces.h"

#import <notify.h>
