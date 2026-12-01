// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include "backendservice.h"

#include <functional>

namespace OCC::FileProvider {

class FileProviderHost;

/** The backend of `owncloud-fpprobe --static`: a fixed, read-only tree, no network, no store.
 *
 *   <domain root>/probe/            id "probe"
 *   <domain root>/probe/hello.txt   id "probe-hello", contents helloContents()
 *   <domain root>/probe/unlisted/   id "probe-unlisted", empty; Live Gate L0 lists it
 *                                   only in its bell test, so the system has to ask
 *                                   the extension for it then
 *
 * Every version and the anchor are constants: the tree never changes, so
 * enumerateChanges() always replies "no changes" with the same anchor, for any
 * container. The working set is every item (as DomainController serves it: every
 * row it knows). Writes reply NotPermitted.
 *
 * The events Live Gate L0 waits for go to report() as one line each
 * (HELLO version=<n>, ENUMERATE container=<id>, FETCH id=<id>); every call is
 * also logged (category "fpprobe.backend").
 */
class StaticBackend : public BackendService
{
public:
    using Report = std::function<void(const QString &line)>;

    /// protocolVersion: OCFP_PROTOCOL_VERSION; domainId: the domain the extension must name in hello.
    StaticBackend(qint64 protocolVersion, const QString &domainId, Report report);

    /// For reportTransferProgress(); nullptr: progress is not reported.
    void setHost(FileProviderHost *host);

    /// The bytes of probe/hello.txt. live_gate_l0.sh compares the file with the same literal.
    static QByteArray helloContents();

    void hello(qint64 protocolVersion, const QString &domainIdentifier, HelloCompletion completion) override;
    void itemForIdentifier(const QString &id, ItemCompletion completion) override;
    void enumerateItems(const QString &containerId, const QByteArray &page, EnumerateItemsCompletion completion) override;
    void currentSyncAnchor(const QString &containerId, AnchorCompletion completion) override;
    void enumerateChanges(const QString &containerId, const QByteArray &anchor, qint64 limit, EnumerateChangesCompletion completion) override;
    void fetchContents(const QString &id, const QByteArray &requestedVersion, int fd, const QString &transferId, ItemCompletion completion) override;
    void createItem(const Item &itemTemplate, quint64 fields, int fd, quint64 options, const QString &transferId, WriteCompletion completion) override;
    void modifyItem(const Item &item, const ItemVersion &baseVersion, quint64 changedFields, int fd, quint64 options, const QString &transferId,
        WriteCompletion completion) override;
    void deleteItem(const QString &id, const ItemVersion &baseVersion, quint64 options, ErrorCompletion completion) override;
    void cancelTransfer(const QString &transferId) override;
    void materializedItemsChanged(const QStringList &ids, bool isLastBatch, DoneCompletion completion) override;
    void performAction(const QString &actionId, const QStringList &itemIds, ErrorCompletion completion) override;

private:
    qint64 _protocolVersion;
    QString _domainId;
    Report _report;
    FileProviderHost *_host = nullptr;
};

} // namespace OCC::FileProvider
