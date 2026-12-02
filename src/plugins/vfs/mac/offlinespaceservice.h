// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include "itemstore.h"
#include "spaceservice.h"

namespace OCC::FileProvider {

/** The SpaceService DomainController uses while no factory is set (until the real SpaceBackend is wired).
 *
 * start() succeeds with a root item that is not stored: id "offline:<spaceId>", named
 * after SpaceRow::folderName (so the Space is not in the root listing, which comes from
 * stored root rows). Every other request replies ServerUnreachable (descriptors are
 * closed). It writes nothing, scans nothing and emits nothing.
 */
class OfflineSpaceService : public SpaceService
{
    Q_OBJECT

public:
    OfflineSpaceService(const SpaceRow &space, QObject *parent);
    ~OfflineSpaceService() override;

    /// The id of the root item start() replies with.
    static QString rootItemId(const QString &spaceId);

    void start(std::function<void(const Error &error, const Item &rootItem)> completion) override;
    void stop() override;
    void requestScan() override;
    void setHostState(Vfs::HostState state) override;
    QString spaceId() const override;

    void itemForIdentifier(const QString &id, ItemCompletion completion) override;
    void enumerateItems(const QString &containerId, const QByteArray &page, EnumerateItemsCompletion completion) override;
    void fetchContents(const QString &id, const QByteArray &requestedVersion, int fd, const QString &transferId, ItemCompletion completion) override;
    void createItem(const Item &itemTemplate, quint64 fields, int fd, quint64 options, const QString &transferId, WriteCompletion completion) override;
    void modifyItem(const Item &item, const ItemVersion &baseVersion, quint64 changedFields, int fd, quint64 options, const QString &transferId,
        WriteCompletion completion) override;
    void deleteItem(const QString &id, const ItemVersion &baseVersion, quint64 options, ErrorCompletion completion) override;
    void cancelTransfer(const QString &transferId) override;
    void performAction(const QString &actionId, const QStringList &itemIds, ErrorCompletion completion) override;

private:
    SpaceRow _space;
};

} // namespace OCC::FileProvider
