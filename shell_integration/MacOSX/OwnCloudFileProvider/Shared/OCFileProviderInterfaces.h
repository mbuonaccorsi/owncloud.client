// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

/*
 * The NSXPCInterface of each side of the wire contract, with the classes allowed
 * inside the collections it carries. Both ends must build their interfaces here,
 * so that what one side sends the other side decodes.
 *
 * Plain Objective-C on Foundation only: no Qt, no FileProvider import.
 */

#pragma once

#import <Foundation/Foundation.h>

#import "OCFileProviderProtocol.h"

NS_ASSUME_NONNULL_BEGIN

/// The interface of OCFPBackendProtocol (exported by the app, called by the extension).
NS_INLINE NSXPCInterface *OCFPBackendInterface(void)
{
    NSXPCInterface *interface = [NSXPCInterface interfaceWithProtocol:@protocol(OCFPBackendProtocol)];

    NSSet *items = [NSSet setWithObjects:[NSArray class], [NSDictionary class], [NSString class], [NSNumber class], [NSData class], nil];
    NSSet *identifiers = [NSSet setWithObjects:[NSArray class], [NSString class], nil];

    [interface setClasses:items forSelector:@selector(enumerateItemsInContainer:page:reply:) argumentIndex:0 ofReply:YES];
    [interface setClasses:items forSelector:@selector(enumerateChangesInContainer:fromAnchor:limit:reply:) argumentIndex:0 ofReply:YES];
    [interface setClasses:identifiers forSelector:@selector(enumerateChangesInContainer:fromAnchor:limit:reply:) argumentIndex:1 ofReply:YES];
    [interface setClasses:identifiers forSelector:@selector(materializedItemsChanged:isLastBatch:reply:) argumentIndex:0 ofReply:NO];
    [interface setClasses:identifiers forSelector:@selector(performActionWithIdentifier:onItemsWithIdentifiers:reply:) argumentIndex:1 ofReply:NO];
    return interface;
}

/// The interface of OCFPExtensionProtocol (exported by the extension, called by the app).
NS_INLINE NSXPCInterface *OCFPExtensionInterface(void)
{
    return [NSXPCInterface interfaceWithProtocol:@protocol(OCFPExtensionProtocol)];
}

NS_ASSUME_NONNULL_END
