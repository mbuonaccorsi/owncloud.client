// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include "backendservice.h"
#include "fptypes.h"
#include "itemstore.h"

#include "common/vfs.h"

#include <QObject>
#include <QString>

#include <functional>

namespace OCC {
class Account;
}

namespace OCC::FileProvider {

class FileProviderHost;

/** The backend of one Space, plus its control.
 *
 * DomainController routes each BackendService call to the SpaceService owning
 * the item (ItemStore::spaceIdFor) and answers the synthetic root itself, so
 * hello() of a SpaceService is never called. The BackendService rules
 * (completions, descriptors, pages) apply unchanged.
 */
class SpaceService : public QObject, public BackendService
{
    Q_OBJECT

public:
    using QObject::QObject;
    ~SpaceService() override = default;

    /** Makes the Space usable: learns the Space root's id and etag (depth-0 PROPFIND)
     * and records it in the store. Completion: rules as for BackendService.
     */
    virtual void start(std::function<void(const Error &error, const Item &rootItem)> completion) = 0;

    /// Scan for remote changes now (the "scan now" trigger, e.g. SpacesManager::spaceChanged).
    virtual void requestScan() = 0;

    /// The account / folder state, pushed by the folder through VfsMac.
    virtual void setHostState(Vfs::HostState state) = 0;

    virtual QString spaceId() const = 0;
};

/// Creates the SpaceService for a Space. DomainController uses SpaceBackend by default; tests inject fakes.
using SpaceServiceFactory = std::function<SpaceService *(Account *account, const SpaceRow &space, ItemStore *store, FileProviderHost *host, QObject *parent)>;

} // namespace OCC::FileProvider
