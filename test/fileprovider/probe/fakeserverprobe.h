// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include <QElapsedTimer>
#include <QHash>
#include <QMap>
#include <QNetworkAccessManager>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QStringList>
#include <QTimer>
#include <QUuid>

#include <chrono>
#include <functional>
#include <memory>

class FakeAM;
class FileInfo;
class QIODevice;
class QNetworkReply;
class QNetworkRequest;

namespace OCC {
class Account;
}

namespace OCC::FileProvider {

class DomainController;
class ProbeHost;
class ProbeSpaceBackend;

/** `owncloud-fpprobe --fake-server`: the real DomainController and SpaceBackend, behind the real host
 * of domain "fpprobe-fake", serving a fake server (FakeAM) that the control commands below change.
 *
 * The account is built by hand (no AccountManager, AccountState or FolderMan: those would start the
 * socket API of the app the probe is signed as). Its two Spaces are attached with VfsSetupParams
 * built by hand, each with its own subtree of the fake server as its WebDAV url:
 *
 *   alpha  Space "fpprobe-alpha", folder "Alpha", <dav>/alpha
 *          readme.txt, docs/{report.txt, notes.txt}, media/large.bin (1 MiB),
 *          big/ (5,000 files, file-00000.txt ... file-04999.txt),
 *          clash/ README.md + Readme.md (case), "Café.txt" (NFD) + "Café.txt" (NFC)
 *   beta   Space "fpprobe-beta", folder "Beta", <dav>/beta
 *          welcome.txt, shared/plan.txt (shared), deep/a/b/c/leaf.txt
 *
 * The seeded tree is the same in every run: ids, etags and mtimes are derived from the paths, so a
 * probe restarted on the same state dir finds its items again. Every file carries a SHA1 checksum
 * (oc:checksums, and OC-Checksum on GET, which the download validates); a file's bytes are
 * <size> times one character. Every item has the fake server's default permissions (RDNVCKW): what
 * the system may do with it is SpaceBackend's decision (writable()).
 *
 * Uploads: the fake server keeps a file's size and first byte only, and serves <size> times that byte.
 * The probe records the SHA1 of the bytes each PUT carried (INFO and LIST show it as uploaded=), so a
 * gate can tell whether an upload was byte-exact; write files of one repeated byte, and what is served
 * is what was uploaded too. An empty PUT makes an empty file. The server honours If-Match on PUT
 * (FakeAM::setHonourIfMatch) and on DELETE: a change based on an old etag gets 412.
 *
 * Commands (one per line; <space> is alpha or beta; paths are Space-relative, without spaces;
 * a reply line for every command, ERROR command <verb>: <reason> when it can't be done):
 *   add <space> <path> [<size> [<char>]]   a file (default 16 bytes of 'n'); a path ending in / adds a directory
 *   edit <space> <path> [<size> [<char>]]  new contents (default: one byte more of the next letter), mtime now;
 *                                          sizes up to 64 MiB (the checksum is computed on the main thread)
 *   rename <space> <path> <new name>       in the same directory
 *   move <space> <path> <dir>              same name, into dir ("/" is the Space root)
 *   delete <space> <path>                  a file or a directory
 *     each replies CHANGED <verb> <space>/<path>[ <space>/<new path>]; the system sees it after a scan
 *   scan [<space>]                         SpaceService::requestScan(): SCAN_REQUESTED space=<space> wait_for=<n>,
 *                                          then SCAN_DONE space=<space> n=<n> error=<code> for the pass that saw
 *                                          everything changed before the command (every pass prints SCAN_DONE)
 *   offline [<space>] / online [<space>]   DomainController::setHostState(): HOST_STATE space=<space> state=<state>
 *   signout [<space>] / pause [<space>]    the same with SignedOut / Paused; online ends either
 *   info <space> <path>                    INFO space=<space> path=<path> type=<file|dir> size=<n> sha1=<hex|-> id=<id> etag=<etag>
 *                                          [uploaded=<hex>]: sha1 is what the server serves, uploaded the SHA1 of the
 *                                          bytes of the last PUT (when the last change was a PUT)
 *   list <space> [<dir>]                   the server's directory (default the Space root): LIST space=<space> path=<dir|/>
 *                                          count=<n> entries=<entry>|<entry>|...; entry <d|f>/<size>/<sha1|->/<uploaded|->/<id>/<name>
 *                                          (id as in info), sorted by name (names may contain spaces: entries= is the
 *                                          last field)
 *   withheld [<space>]                     WITHHELD space=<space> count=<n> names=<a|b|...> (SpaceBackend::withheldNames())
 *   stall                                  STALL max_gap_ms=<n> window_ms=<n> ticks=<n>: the longest gap between two
 *                                          main-thread heartbeats (every 20 ms) since the last stall, then resets
 *   fail <space> <path> <status|off> [<verb>]
 *                                          the requests for that path (it need not exist) get that HTTP status: every
 *                                          request, or only those with that verb (e.g. 507 on PUT, as for a full quota);
 *                                          off ends both: FAIL space=<space> path=<path> status=<n|off> verb=<VERB|*>
 *   hold <create|modify|delete> <ms>       RecordingBackend::setHold(): the extension's calls of that kind wait <ms>
 *                                          (0: no more) before they reach DomainController: HOLD call=<call> ms=<n>
 *   exists <space>                         QFileInfo::exists() on the Space's folder in the domain (the ATTACHED path), on
 *                                          the main thread, timed: EXISTS space=<space> exists=<0|1> ms=<n> when=command
 *                                          path=<path> (path is the last field: it may hold blanks). The app's GUI did that
 *                                          (F1, F2): a name the system hasn't listed makes it ask the extension, which asks
 *                                          the app on the thread that waits; the time says whether it stalls on this macOS
 *
 *   The item commands find the item in DomainController's item store by its Space path (the system must have
 *   listed its directory; else ERROR command <verb>: ... is not in the item store):
 *   evict <space> <path>                   FileProviderHost::evictItem() (NSFileProviderManager): EVICT space=<space>
 *                                          path=<path> id=<id> error=<code> message=<text>, when the system answered
 *   download <space> <path>                FileProviderHost::requestDownload(): DOWNLOAD space=<space> path=<path> id=<id>
 *                                          (the system reports nothing back; its FETCH follows)
 *   pin <space> <path> / unpin ...         DomainController::performAction() with the extension's action
 *                                          (pinActionId(), unpinActionId()), as Finder's menu would: PIN (UNPIN) space=<space>
 *                                          path=<path> id=<id> error=<code> message=<text>
 *   materialized [<space>]                 the store's materialised items (what the extension last reported):
 *                                          MATERIALIZED_SET space=<space> count=<n> paths=<path>|<path>|... ("/" is the
 *                                          Space root; paths= is the last field)
 *   quit                                   BYE, then quitRequested()
 *
 * setExistsOnAttach(<space>) (fpprobe --exists-on-attach <space>): the same check, once, inside the completion of that Space's
 * attach, right after ATTACHED and before the main thread returns to its event loop, so before the system could list anything
 * through this probe: EXISTS ... when=attach path=<path>.
 *
 * Other events: ATTACHED space=<space> id=<spaceId> path=<filesystem root>, ERROR attaching space=<space>: <text>,
 * SPACE_STARTED space=<space> root=<id>, SPACE_START_FAILED space=<space> error=<code> message=<text>,
 * SPACE_STATE space=<space> state=<BackendState> message=<text>, READY (both Spaces attached and started),
 * and ProbeHost's and RecordingBackend's (probehost.h). An attach completes before its Space's start()
 * has listed the server; only a started Space is in the root listing, and DomainController retries a
 * failed start (going online again, spaceChanged, a timer): READY waits for both SPACE_STARTED.
 */
class FakeServerProbe : public QObject
{
    Q_OBJECT

public:
    using Report = std::function<void(const QString &line)>;

    static constexpr int bigFolderEntries = 5000;
    static constexpr std::chrono::milliseconds heartbeatInterval{20};
    /// The longest hold.
    static constexpr std::chrono::milliseconds maxHold{120000};

    /// The Finder action identifiers of the extension (CustomAction in FileProviderExt/CustomActions.swift).
    static QString pinActionId();
    static QString unpinActionId();

    /// The domain of the probe's host.
    static QString domainId();
    /// alpha, beta
    static QStringList spaceKeys();
    static QString spaceIdFor(const QString &spaceKey);
    /// The fake server's tree: one directory per Space key.
    static FileInfo seedTree();
    /// The SHA1 (hex) of a fake file's bytes: size times c.
    static QByteArray contentSha1(quint64 size, char c);

    /** Creates the account and the fake server; nothing runs before start().
     *
     * ConfigFile's directory (the item store) and Account's cache directory must be set before.
     */
    FakeServerProbe(const QUuid &accountUuid, Report report, QObject *parent = nullptr);
    /// Resets DomainController's factories and destroys the account (which shuts its controller down).
    ~FakeServerProbe() override;

    /// Installs DomainController's host and Space service factories and attaches both Spaces.
    void start();
    /// Before start(): the exists check of that Space's folder runs when its attach completes (see above); empty: none.
    void setExistsOnAttach(const QString &spaceKey);

    /// One control line, see above.
    void handleCommand(const QString &line);

    Account *account() const;
    FakeAM *fakeAm() const;
    /// nullptr before the domain setup.
    ProbeHost *host() const;
    DomainController *controller() const;

Q_SIGNALS:
    void quitRequested();
    /// The host added the domain (after DOMAIN_ADDED).
    void domainAdded();

private:
    friend class ProbeSpaceBackend;

    struct Target
    {
        QString key;
        QString path;
        QString fullPath;
    };

    void report(const QString &line) const;
    void commandError(const QString &verb, const QString &reason) const;
    /// Parses "<space> <path>" from args[0..1]; false (after an error reply) when invalid.
    bool target(const QString &verb, const QStringList &args, int index, Target *out) const;
    /// The Space keys of an optional argument; empty (after an error reply) when invalid.
    QStringList spacesArg(const QString &verb, const QStringList &args) const;

    void add(const QStringList &args);
    void edit(const QStringList &args);
    void rename(const QStringList &args);
    void move(const QStringList &args);
    void remove(const QStringList &args);
    void scan(const QStringList &args);
    void setHostState(const QString &verb, const QStringList &args);
    void info(const QStringList &args);
    void list(const QStringList &args);
    void withheld(const QStringList &args);
    void stall();
    void fail(const QStringList &args);
    void hold(const QStringList &args);
    void evict(const QStringList &args);
    void download(const QStringList &args);
    void pinAction(const QString &verb, const QStringList &args);
    void materialized(const QStringList &args);
    void exists(const QStringList &args);
    /// QFileInfo::exists() on the Space's folder, timed, on this (the main) thread: the EXISTS line.
    void reportExists(const QString &spaceKey, const QString &when);

    /// The item store's id of a Space path; empty (after an error reply) when the store has none.
    QString storedId(const QString &verb, const Target &target) const;
    /// The SHA1 (hex) of the bytes of the last PUT of a fake file, by its fileId; empty if none.
    QByteArray uploadedSha1(const FileInfo &file) const;
    /// The fake server's reply to a request, or nullptr for FakeAM's own (see the constructor).
    QNetworkReply *serve(QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *outgoingData);

    void onBackendCreated(const QString &spaceKey, ProbeSpaceBackend *backend);
    void onSpaceStarted(const QString &spaceKey, bool ok);
    void onScanFinished(const QString &spaceKey);
    void checkReady();
    void onHeartbeat();

    Report _report;
    std::unique_ptr<Account> _account;
    FakeAM *_fakeAm = nullptr;
    QPointer<DomainController> _controller;
    QPointer<ProbeHost> _host;
    QMap<QString, QPointer<ProbeSpaceBackend>> _backends;
    QSet<QString> _attached;
    /// key -> the Space's folder (ATTACHED path)
    QHash<QString, QString> _paths;
    QString _existsOnAttach;
    QSet<QString> _started;
    bool _ready = false;

    /// fileId -> SHA1 (hex) of the bytes of its last PUT
    QHash<QByteArray, QByteArray> _uploads;
    /// fail with a verb: path -> (verb, status); fail without one uses FakeAM::errorPaths()
    QHash<QString, std::pair<QByteArray, int>> _verbFailures;

    QTimer _heartbeat;
    QElapsedTimer _sinceTick;
    QElapsedTimer _window;
    qint64 _maxGapMs = 0;
    qint64 _ticks = 0;
};

} // namespace OCC::FileProvider
