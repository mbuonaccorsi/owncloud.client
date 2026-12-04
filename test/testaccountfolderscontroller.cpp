// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

// AccountFoldersController with its AccountFoldersView: what the account's folder list offers and shows. The File Provider cases
// use the plugin with the loopback host (OWNCLOUD_FILEPROVIDER_TEST_ROOT), never the system's File Provider; they skip without
// the plugin.

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QTreeView>
#include <QtTest>

#include "accountmanager.h"
#include "accountstate.h"
#include "common/fileproviderpreserveddata.h"
#include "common/vfs.h"
#include "configfile.h"
#include "connectionvalidator.h"
#include "folderman.h"
#include "FoldersGui/accountfolderscontroller.h"
#include "FoldersGui/accountfoldersview.h"
#include "graphapi/spacesmanager.h"

#include "testutils/testutils.h"

#include <syncenginetestutils.h>

#ifdef OC_TEST_EXPECTS_FILE_PROVIDER
// The plugin module has its own copies of these classes: the test reaches the folders' controller through
// VfsMac::domainController() and uses it only through BackendService's virtual functions, DomainController::host() and the
// loopback host (as FpIntegrationTest does).
#include "backendservice.h"
#include "domaincontroller.h"
#include "fileproviderhost_loopback.h"
#include "fptypes.h"
#endif

using namespace OCC;

namespace {

const char testRootEnv[] = "OWNCLOUD_FILEPROVIDER_TEST_ROOT";

using AccountStateRaii = TestUtils::TestUtilsPrivate::AccountStateRaii;

Vfs::Mode preferredMode()
{
    return VfsPluginManager::instance().preferredVfsModeForNewFolders();
}

// each Space is a directory of the fake server, named like its id
QUrl spaceUrl(Account *account, const QString &spaceId)
{
    return Utility::concatUrlPath(account->davUrl(), spaceId);
}

// Serves GET /graph/v1.0/me/drives with one project drive per id, named like it. With refuseSpaces every WebDAV request fails
// (503): the Spaces' folders start, but their backends never learn their roots.
bool serveSpaces(Account *account, const QStringList &spaceIds, bool refuseSpaces = false)
{
    auto *am = dynamic_cast<FakeAM *>(account->accessManager());
    if (!am) {
        return false;
    }
    QJsonArray value;
    for (const auto &id : spaceIds) {
        value.append(QJsonObject{{QStringLiteral("id"), id}, {QStringLiteral("name"), id}, {QStringLiteral("driveType"), QStringLiteral("project")},
            {QStringLiteral("root"),
                QJsonObject{{QStringLiteral("id"), id}, {QStringLiteral("eTag"), QStringLiteral("\"%1\"").arg(id)},
                    {QStringLiteral("webDavUrl"), spaceUrl(account, id).toString()}}}});
    }
    const QByteArray json = QJsonDocument(QJsonObject{{QStringLiteral("value"), value}}).toJson();
    am->setOverride([am, json, refuseSpaces](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
        if (op == QNetworkAccessManager::GetOperation && request.url().path().endsWith(QLatin1String("/graph/v1.0/me/drives"))) {
            return new FakePayloadReply(op, request, json, am);
        }
        if (refuseSpaces && !getFilePathFromUrl(request.url()).isEmpty()) {
            return new FakeErrorReply(op, request, am, 503);
        }
        return nullptr;
    });
    return true;
}

/** Connects a test account, which otherwise stays Connecting (its connection check never ends): a File Provider folder's Space
 * starts only while its account is Connected (as in FolderManFileProviderTest)
 */
void connectAccount(AccountState *accountState)
{
    // no server settings fetch on Connected
    accountState->setSettingUp(true);
    QVERIFY(QMetaObject::invokeMethod(accountState, "slotConnectionValidatorResult", Qt::DirectConnection,
        Q_ARG(OCC::ConnectionValidator::Status, ConnectionValidator::Connected), Q_ARG(QStringList, QStringList())));
    QCOMPARE(accountState->state(), AccountState::Connected);
}

// a File Provider account whose Spaces each got a started folder; connected, their backends start, too
// remoteFiles: paths of files of 10 bytes on the server, below the Spaces' directories ("space-a/a.txt")
void makeFileProviderAccount(
    AccountStateRaii &accountState, const QStringList &spaceIds, bool refuseSpaces = false, bool connect = false, const QStringList &remoteFiles = {})
{
    FolderMan *folderMan = TestUtils::folderMan();
    FileInfo remote;
    for (const auto &spaceId : spaceIds) {
        remote.mkdir(spaceId);
    }
    for (const auto &path : remoteFiles) {
        remote.insert(path, quint64(10));
    }
    accountState = createDummyAccountWithFileSupport(remote);
    Account *account = accountState->account();
    QVERIFY(serveSpaces(account, spaceIds, refuseSpaces));
    if (connect) {
        connectAccount(accountState.get());
    }

    folderMan->setUpInitialSyncFolders(accountState.get(), true);
    Q_EMIT account->credentialsFetched();
    for (const auto &spaceId : spaceIds) {
        QTRY_VERIFY(folderMan->folder(account->uuid(), spaceId));
        Folder *folder = folderMan->folder(account->uuid(), spaceId);
        QCOMPARE(folder->definition().virtualFilesMode(), Vfs::MacFileProvider);
        QTRY_VERIFY(folder->isReady());
    }
    QVERIFY(folderMan->accountUsesFileProvider(account->uuid()));
}

// The account's page: its view with its controller
struct Page
{
    explicit Page(AccountState *accountState)
        : controller(accountState, &view, nullptr)
    {
    }

    QMenu *menu() { return view.findChild<QMenu *>(QStringLiteral("folderOptionsMenu")); }

    QAction *action(const QString &objectName)
    {
        const auto actions = menu()->actions();
        const auto it = std::find_if(actions.cbegin(), actions.cend(), [&](QAction *a) { return a->objectName() == objectName; });
        return it == actions.cend() ? nullptr : *it;
    }

    /// Makes the folder the current one, then lets the menu update its actions as when it is about to show
    bool select(Folder *folder)
    {
        // the controller's model is filled when FolderMan announces the account's folders
        const QUuid accountId = folder->accountState()->account()->uuid();
        Q_EMIT TestUtils::folderMan()->folderListChanged(accountId, TestUtils::folderMan()->foldersForAccount(accountId));
        auto *tree = view.findChild<QTreeView *>(QStringLiteral("accountFoldersTreeView"));
        auto *model = tree->model();
        for (int row = 0; row < model->rowCount(); ++row) {
            if (model->index(row, 0).data(Qt::DisplayRole).toString() == folder->displayName()) {
                tree->selectionModel()->setCurrentIndex(model->index(row, 1), QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
                Q_EMIT menu()->aboutToShow();
                return true;
            }
        }
        return false;
    }

    QWidget *widget(const QString &objectName) { return view.findChild<QWidget *>(objectName); }

    /// The preserved-data notices shown (those replaced are hidden until they are deleted)
    QList<QWidget *> preservedNotices()
    {
        QList<QWidget *> shown;
        for (auto *w : view.findChildren<QWidget *>(QStringLiteral("preservedDataNotice"))) {
            if (!w->isHidden()) {
                shown.append(w);
            }
        }
        return shown;
    }

    QMessageBox *messageBox(const QString &objectName) { return view.findChild<QMessageBox *>(objectName); }

    AccountFoldersView view;
    AccountFoldersController controller;
};

QString noticeText(QWidget *notice)
{
    return notice->findChild<QLabel *>(QStringLiteral("preservedDataNoticeLabel"))->text();
}

QPushButton *noticeButton(QWidget *notice, const QString &objectName)
{
    return notice->findChild<QPushButton *>(objectName);
}

void addPreserved(const QUuid &accountId, const QString &path)
{
    auto settings = ConfigFile::makeQSettings();
    FileProviderPreservedData::add(settings, accountId, path);
}

QString expectedStubPath(const QUuid &accountUuid, const QByteArray &folderId)
{
    return ConfigFile::configPath() + QStringLiteral("fileprovider/") + accountUuid.toString(QUuid::WithoutBraces) + QLatin1Char('/')
        + QString::fromUtf8(folderId) + QLatin1Char('/');
}

void saveDefinition(Account *account, const FolderDefinition &definition)
{
    auto settings = ConfigFile::makeQSettings();
    settings.beginGroup(QStringLiteral("Accounts/%1/Folders/%2").arg(account->groupIndex(), QString::fromUtf8(definition.id())));
    FolderDefinition::save(settings, definition);
    settings.endGroup();
    settings.sync();
}

#ifdef OC_TEST_EXPECTS_FILE_PROVIDER
FileProvider::DomainController *domainControllerOf(Folder *folder)
{
    QObject *controller = nullptr;
    if (!QMetaObject::invokeMethod(&folder->vfs(), "domainController", Qt::DirectConnection, qReturnArg(controller))) {
        return nullptr;
    }
    return static_cast<FileProvider::DomainController *>(controller);
}

FileProvider::LoopbackFileProviderHost *loopbackHostOf(Folder *folder)
{
    auto *controller = domainControllerOf(folder);
    return controller ? static_cast<FileProvider::LoopbackFileProviderHost *>(controller->host()) : nullptr;
}

int evictionCalls(FileProvider::LoopbackFileProviderHost *host)
{
    const auto calls = host->calls();
    return int(std::count_if(calls.cbegin(), calls.cend(), [](const QString &call) { return call.startsWith(QLatin1String("evictItem(")); }));
}

/** Plays the extension: lists the Space's root folder. Returns the ids of the files in it; empty on failure.
 */
QStringList listSpaceFiles(Folder *folder)
{
    FileProvider::BackendService *backend = domainControllerOf(folder);
    if (!backend) {
        return {};
    }
    QString spaceRootId;
    backend->enumerateItems(FileProvider::rootContainerId(), {}, [&](const FileProvider::Error &, const QList<FileProvider::Item> &items, const QByteArray &) {
        for (const auto &item : items) {
            if (item.name == folder->displayName()) {
                spaceRootId = item.id;
            }
        }
    });
    if (spaceRootId.isEmpty()) {
        return {};
    }
    bool listed = false;
    QStringList fileIds;
    backend->enumerateItems(spaceRootId, {}, [&](const FileProvider::Error &error, const QList<FileProvider::Item> &items, const QByteArray &) {
        listed = true;
        for (const auto &item : items) {
            if (!error && !item.isDir) {
                fileIds.append(item.id);
            }
        }
    });
    // a depth-1 listing of the Space's root
    if (!QTest::qWaitFor([&] { return listed; })) {
        return {};
    }
    return fileIds;
}

/** Plays the extension: lists the Space's root folder, then reports every file in it downloaded (materialised). Returns
 * their ids; empty on failure.
 */
QStringList materializeSpaceFiles(Folder *folder)
{
    const QStringList fileIds = listSpaceFiles(folder);
    if (!fileIds.isEmpty()) {
        domainControllerOf(folder)->materializedItemsChanged(fileIds, /*isLastBatch=*/true, [] { });
    }
    return fileIds;
}

/// Plays the system asking for the working set's changes from the current anchor: what was changed so far is delivered
bool deliverChanges(Folder *folder)
{
    FileProvider::BackendService *backend = domainControllerOf(folder);
    if (!backend) {
        return false;
    }
    QByteArray anchor;
    backend->currentSyncAnchor(FileProvider::workingSetId(), [&](const FileProvider::Error &, const QByteArray &current) { anchor = current; });
    bool done = false;
    backend->enumerateChanges(FileProvider::workingSetId(), anchor, 1000,
        [&](const FileProvider::Error &error, const QList<FileProvider::Item> &, const QStringList &, const QByteArray &, bool) { done = !error; });
    return done;
}
#endif

// the plugin's report of evictions that failed, as its DomainController emits it
bool reportEvictionsFailed(Folder *folder, const QString &spaceId, const QString &relPath, int count)
{
    QObject *controller = nullptr;
    if (!QMetaObject::invokeMethod(&folder->vfs(), "domainController", Qt::DirectConnection, qReturnArg(controller)) || !controller) {
        return false;
    }
    return QMetaObject::invokeMethod(controller, "evictionsFailed", Qt::DirectConnection, Q_ARG(QString, spaceId), Q_ARG(QString, relPath), Q_ARG(int, count));
}


#ifdef OC_TEST_EXPECTS_FILE_PROVIDER
// ----------------------------------------------------------------------------------------------------------------------------
// A randomised walk through the account page: File Provider folders come and go, their backends report states, the user pauses
// them and uses the pin actions while evictions fail and succeed, and the places the system kept files are added and dismissed;
// accounts, with their pages open, go away. After each step the page must show what the model of the steps says.

QString nativePath(const QString &path)
{
    return QDir::toNativeSeparators(path);
}

class GuiScenario
{
public:
    // coverage of the fixed seeds (see testRandomisedScenariosCoverTheActions)
    static inline int staleAvailabilityShown = 0;
    static inline int refreshedAvailabilityShown = 0;
    static inline int evictionMessages = 0;
    static inline int refusalMessages = 0;
    static inline int keptByReAdd = 0;
    static inline int evictionsFailedAtOnce = 0;
    static inline int evictionsFailedLater = 0;
    static inline int removedAccountNotices = 0;
    static inline int foldersAdded = 0;
    static inline int disabledNoticesShown = 0;

    explicit GuiScenario(quint32 seed)
        : _seed(seed)
        , _rng(seed)
        , _folderMan(TestUtils::folderMan())
    {
        // the folders whose state changed, by id: the folder itself may be gone by the time the model looks
        QObject::connect(_folderMan, &FolderMan::folderSyncStateChange, &_context, [this](Folder *folder) { _changedFolders.append(folder ? folder->id() : QByteArray()); });
        // 0: never cached; else cached for the whole walk
        _cacheTime = _rng.bounded(2) == 0 ? std::chrono::milliseconds(0) : std::chrono::milliseconds(std::chrono::hours(1));
        _savedCacheTime = AccountFoldersController::availabilityCacheTime;
        AccountFoldersController::availabilityCacheTime = _cacheTime;
        _paths = {_dirs[0].path(), _dirs[1].path(), _dirs[0].path() + QStringLiteral("/gone"), QStringLiteral("/no/such/dir"),
            QStringLiteral("/no/such/dir with spaces/ü"), _dirs[1].path() + QStringLiteral("/gone2")};
        for (int i = 0; i < 3; ++i) {
            _ghosts.append(QUuid::createUuid());
        }
        for (int i = 0; i < int(_slots.size()); ++i) {
            _slots[i].index = i;
        }
    }

    ~GuiScenario()
    {
        AccountFoldersController::availabilityCacheTime = _savedCacheTime;
        // pages before their accounts, as the GUI does
        for (auto &slot : _slots) {
            slot.page.reset();
        }
        for (auto &slot : _slots) {
            removeFolders(slot);
            slot.state.reset();
        }
        settle();
        auto settings = ConfigFile::makeQSettings();
        settings.remove(QStringLiteral("FileProvider"));
    }

    QStringList journal() const { return _journal; }

    QStringList run(int steps)
    {
        for (auto &slot : _slots) {
            createSlot(slot);
        }
        if (!_failures.isEmpty()) {
            return _failures;
        }
        checkAll();
        for (int step = 0; step < steps && _failures.isEmpty(); ++step) {
            _step = step;
            doRandomStep();
            if (_failures.isEmpty()) {
                checkAll();
            }
        }
        if (!_failures.isEmpty()) {
            _failures.append(QStringLiteral("journal:\n  ") + _journal.join(QStringLiteral("\n  ")));
        }
        return _failures;
    }

private:
    enum class Cache { Invalid, Valid };

    struct Fp
    {
        bool refused = false;
        bool pinned = false;
        int downloaded = 0;
        QStringList fileIds; // what the system holds downloaded, when downloaded > 0
        bool paused = false;
        Cache cache = Cache::Invalid;
        std::optional<VfsItemAvailability> cached;
        QByteArray id;
    };

    struct Slot
    {
        // 0: a File Provider account with its Spaces, 1: an account without folders, 2: a classic account with one folder
        int index = 0;
        AccountStateRaii state{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        QUuid uuid;
        std::unique_ptr<Page> page;
        QMap<QString, Fp> fps;
        QTemporaryDir dir = TestUtils::createTempDir();
        QPointer<Folder> classic;
    };

    static inline const QStringList spaceIds = {QStringLiteral("space-a"), QStringLiteral("space-b"), QStringLiteral("space-c"), QStringLiteral("refused-d")};

    void log(const QString &line)
    {
        _journal.append(QStringLiteral("%1: %2").arg(_step).arg(line));
        if (qEnvironmentVariableIsSet("OWNCLOUD_FPGUI_VERBOSE")) {
            qInfo().noquote() << QStringLiteral("SCENARIO seed %1 %2").arg(_seed).arg(_journal.last());
        }
    }

    bool check(bool ok, const QString &what)
    {
        if (!ok) {
            _failures.append(QStringLiteral("step %1: %2").arg(_step).arg(what));
        }
        return ok;
    }

    static void settle()
    {
        for (int i = 0; i < 3; ++i) {
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            QTest::qWait(3);
        }
    }

    bool live(const QUuid &uuid) const
    {
        return std::any_of(_slots.cbegin(), _slots.cend(), [&](const Slot &s) { return s.state && s.uuid == uuid; });
    }

    // ---- accounts and folders

    void createSlot(Slot &slot)
    {
        slot.fps.clear();
        if (slot.index == 0) {
            FileInfo remote;
            for (const auto &id : spaceIds) {
                remote.mkdir(id);
                remote.insert(id + QStringLiteral("/a.txt"), quint64(10));
                remote.insert(id + QStringLiteral("/b.txt"), quint64(10));
            }
            slot.state = createDummyAccountWithFileSupport(remote);
        } else {
            slot.state = createDummyAccount();
        }
        Account *account = slot.state->account();
        slot.uuid = account->uuid();
        if (slot.index == 0) {
            auto *am = dynamic_cast<FakeAM *>(account->accessManager());
            if (!check(am, QStringLiteral("no FakeAM"))) {
                return;
            }
            // the refused Space's backend never learns its root
            am->setOverride([am](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
                if (getFilePathFromUrl(request.url()).startsWith(QLatin1String("refused"))) {
                    return new FakeErrorReply(op, request, am, 503);
                }
                return nullptr;
            });
            slot.state->setSettingUp(true);
            const bool called = QMetaObject::invokeMethod(slot.state.get(), "slotConnectionValidatorResult", Qt::DirectConnection,
                Q_ARG(OCC::ConnectionValidator::Status, ConnectionValidator::Connected), Q_ARG(QStringList, QStringList()));
            check(called && slot.state->state() == AccountState::Connected, QStringLiteral("account did not connect"));
        } else if (slot.index == 2) {
            slot.classic = _folderMan->addFolder(slot.state.get(), TestUtils::createDummyFolderDefinition(account, slot.dir.path()));
            if (check(slot.classic, QStringLiteral("no classic folder"))) {
                QTest::qWaitFor([&] { return slot.classic->isReady(); }, 5000);
            }
        }
        slot.page = std::make_unique<Page>(slot.state.get());
        log(QStringLiteral("account slot %1 created").arg(slot.index));
    }

    void removeFolders(Slot &slot)
    {
        for (Folder *f : _folderMan->foldersForAccount(slot.uuid)) {
            _folderMan->removeFolderFromGui(f);
        }
    }

    Folder *folderOf(Slot &slot, const QString &spaceId) { return _folderMan->folder(slot.uuid, spaceId); }

    void addFpFolder(Slot &slot, const QString &spaceId)
    {
        Account *account = slot.state->account();
        FolderMan::SyncConnectionDescription description;
        description.davUrl = spaceUrl(account, spaceId);
        description.spaceId = spaceId;
        description.remotePath = QStringLiteral("/");
        description.displayName = spaceId;
        description.useVirtualFiles = true;
        description.sortPriority = 0;
        _folderMan->addFolderFromGui(slot.state.get(), description);
        Folder *folder = folderOf(slot, spaceId);
        if (!check(folder, QStringLiteral("%1 was not added").arg(spaceId))) {
            return;
        }
        check(folder->definition().virtualFilesMode() == Vfs::MacFileProvider, QStringLiteral("%1 is no File Provider folder").arg(spaceId));
        Fp fp;
        fp.refused = spaceId.startsWith(QLatin1String("refused"));
        fp.id = folder->id();
        slot.fps.insert(spaceId, fp);
        ++foldersAdded;
        if (!fp.refused) {
            check(QTest::qWaitFor([&] { return folder->isReady() && folder->vfs().availability(QString()); }, 10000),
                QStringLiteral("%1's Space was never learned").arg(spaceId));
        } else {
            QTest::qWaitFor([&] { return folder->isReady(); }, 5000);
            check(!folder->vfs().availability(QString()), QStringLiteral("the refused Space %1 is known").arg(spaceId));
        }
        // A Space added again soon after its removal may find what the store still has of it (the removal has not ended): the
        // model takes what it is, and the actions must show it
        slot.fps[spaceId].pinned = [&] {
            const auto pin = folder->vfs().pinState(QString());
            return pin && *pin == PinState::AlwaysLocal;
        }();
        if (const auto availability = freshAvailability(folder)) {
            if (*availability == VfsItemAvailability::AllHydrated) {
                slot.fps[spaceId].fileIds = listSpaceFiles(folder);
                slot.fps[spaceId].downloaded = int(slot.fps[spaceId].fileIds.size());
            } else {
                check(*availability == VfsItemAvailability::AllDehydrated,
                    QStringLiteral("%1 starts with a partly downloaded state: %2").arg(spaceId, Utility::enumToDisplayName(*availability)));
            }
        }
        keptByReAdd += slot.fps[spaceId].pinned || slot.fps[spaceId].downloaded > 0 ? 1 : 0;
    }

    // ---- the steps

    void doRandomStep()
    {
        Slot &fpSlot = _slots[0];
        const int roll = _rng.bounded(100);
        if (roll < 8) {
            // a Space not there yet
            QStringList absent;
            for (const auto &id : spaceIds) {
                if (fpSlot.state && !fpSlot.fps.contains(id)) {
                    absent.append(id);
                }
            }
            if (!absent.isEmpty()) {
                const QString id = absent.at(_rng.bounded(absent.size()));
                log(QStringLiteral("add folder %1").arg(id));
                addFpFolder(fpSlot, id);
            }
        } else if (roll < 12) {
            if (const QString id = randomFolder(fpSlot); !id.isEmpty()) {
                log(QStringLiteral("remove folder %1").arg(id));
                _folderMan->removeFolderFromGui(folderOf(fpSlot, id));
                fpSlot.fps.remove(id);
            }
        } else if (roll < 24) {
            backendState(fpSlot);
        } else if (roll < 26) {
            pause(fpSlot);
        } else if (roll < 38) {
            addPreserved();
        } else if (roll < 44) {
            dismissPreserved();
        } else if (roll < 48) {
            removeOrCreateAccount();
        } else if (roll < 60) {
            materialize(fpSlot);
        } else if (roll < 88) {
            pinAction(fpSlot);
        } else if (roll < 93) {
            reportEvictions(fpSlot);
        } else if (roll < 97) {
            freeUpThenGoAway(fpSlot);
        } else {
            // the classic folder never reports a backend state
            Slot &classic = _slots[2];
            if (classic.state && classic.classic) {
                log(QStringLiteral("classic folder is told DisabledByUser"));
                Q_EMIT classic.classic->vfs().backendStateChanged(Vfs::BackendState::DisabledByUser);
            }
        }
        settle();
    }

    QString randomFolder(Slot &slot)
    {
        if (!slot.state || slot.fps.isEmpty()) {
            return {};
        }
        const auto keys = slot.fps.keys();
        return keys.at(_rng.bounded(keys.size()));
    }

    void backendState(Slot &slot)
    {
        const QString id = randomFolder(slot);
        if (id.isEmpty()) {
            return;
        }
        static const Vfs::BackendState states[] = {Vfs::BackendState::Idle, Vfs::BackendState::Offline, Vfs::BackendState::DisabledByUser,
            Vfs::BackendState::Error, Vfs::BackendState::Busy, Vfs::BackendState::DisabledByUser};
        const auto state = states[_rng.bounded(int(std::size(states)))];
        Folder *folder = folderOf(slot, id);
        log(QStringLiteral("%1 reports backend state %2").arg(id).arg(int(state)));
        Q_EMIT folder->vfs().backendStateChanged(state);
        check(folder->backendState() == state, QStringLiteral("%1: Folder::backendState() does not follow the report").arg(id));
    }

    void pause(Slot &slot)
    {
        const QString id = randomFolder(slot);
        std::optional<VfsItemAvailability> unused;
        if (id.isEmpty() || !check(selectTracked(slot, id, unused), QStringLiteral("%1 not in the list").arg(id))) {
            return;
        }
        auto *action = slot.page->action(QStringLiteral("pauseSyncAction"));
        if (!check(action && action->isEnabled(), QStringLiteral("%1: pause action unusable").arg(id))) {
            return;
        }
        log(QStringLiteral("pause toggled on %1").arg(id));
        auto &fp = slot.fps[id];
        action->trigger();
        fp.paused = !fp.paused;
        check(folderOf(slot, id)->syncPaused() == fp.paused, QStringLiteral("%1: paused state").arg(id));
    }

    QUuid randomAccountUuid()
    {
        const int n = _rng.bounded(int(_slots.size()) + int(_ghosts.size()));
        if (n < int(_slots.size())) {
            return _slots[n].uuid.isNull() ? _ghosts.first() : _slots[n].uuid;
        }
        return _ghosts.at(n - int(_slots.size()));
    }

    void addPreserved()
    {
        const QUuid uuid = randomAccountUuid();
        const QString path = _paths.at(_rng.bounded(int(_paths.size())));
        log(QStringLiteral("system keeps %1 for %2").arg(path, uuid.toString()));
        auto settings = ConfigFile::makeQSettings();
        FileProviderPreservedData::add(settings, uuid, path);
        modelAdd(uuid, path);
        if (_rng.bounded(10) == 0) {
            // empty paths are ignored
            FileProviderPreservedData::add(settings, uuid, QString());
        }
    }

    void modelAdd(const QUuid &uuid, const QString &path)
    {
        auto &list = _kept[uuid];
        list.removeAll(path);
        list.append(path);
    }

    void modelDismiss(const QUuid &uuid, const QString &path)
    {
        _kept[uuid].removeAll(path);
        if (_kept[uuid].isEmpty()) {
            _kept.remove(uuid);
        }
    }

    // what a page shows: (account, path, removed account)
    struct Expected
    {
        QUuid account;
        QString path;
        bool removed;
    };

    QList<Expected> expectedNotices(const Slot &slot) const
    {
        QList<Expected> expected;
        for (const auto &path : _kept.value(slot.uuid)) {
            expected.append({slot.uuid, path, false});
        }
        // the order of the removed accounts is FolderMan's; what each has is in the order it was kept
        for (const QUuid &uuid : _folderMan->accountsWithPreservedUserData()) {
            if (uuid != slot.uuid && !live(uuid)) {
                for (const auto &path : _kept.value(uuid)) {
                    expected.append({uuid, path, true});
                }
            }
        }
        return expected;
    }

    void dismissPreserved()
    {
        const int how = _rng.bounded(4);
        if (how == 0) {
            // a button of a page
            Slot &slot = _slots[_rng.bounded(int(_slots.size()))];
            if (!slot.state || !slot.page) {
                return;
            }
            const auto notices = slot.page->preservedNotices();
            const auto expected = expectedNotices(slot);
            if (notices.isEmpty() || notices.size() != expected.size()) {
                return; // reported by the checks
            }
            const int i = _rng.bounded(int(notices.size()));
            log(QStringLiteral("dismiss notice %1 (%2) on page %3").arg(i).arg(expected.at(i).path).arg(slot.index));
            noticeButton(notices.at(i), QStringLiteral("dismissPreservedDataButton"))->click();
            modelDismiss(expected.at(i).account, expected.at(i).path);
        } else if (how == 1) {
            const QUuid uuid = randomAccountUuid();
            const QString path = _paths.at(_rng.bounded(int(_paths.size())));
            log(QStringLiteral("FolderMan dismisses %1 of %2").arg(path, uuid.toString()));
            _folderMan->dismissPreservedUserData(uuid, path);
            modelDismiss(uuid, path);
        } else if (how == 2) {
            const QUuid uuid = randomAccountUuid();
            log(QStringLiteral("dismiss all of %1").arg(uuid.toString()));
            auto settings = ConfigFile::makeQSettings();
            FileProviderPreservedData::dismissAll(settings, uuid);
            _kept.remove(uuid);
        } else {
            // Show in Finder of a path that is gone does nothing (nothing is started: the paths below exist only as notices)
            Slot &slot = _slots[_rng.bounded(int(_slots.size()))];
            if (slot.page) {
                const QString path = QStringLiteral("/no/such/dir");
                log(QStringLiteral("show a missing path on page %1").arg(slot.index));
                Q_EMIT slot.page->view.showPreservedDataTriggered(path);
            }
        }
    }

    void removeOrCreateAccount()
    {
        Slot &slot = _slots[_rng.bounded(int(_slots.size()))];
        if (!slot.state) {
            log(QStringLiteral("create account slot %1").arg(slot.index));
            createSlot(slot);
            return;
        }
        const bool pageFirst = _rng.bounded(3) == 0;
        log(QStringLiteral("remove account slot %1 (%2)").arg(slot.index).arg(pageFirst ? "page closed first" : "page open"));
        if (pageFirst) {
            slot.page.reset();
        }
        slot.fps.clear();
        // the account goes, its folders with it, while its page may still show it
        slot.state.reset();
        if (!pageFirst) {
            settle();
            // the page of the removed account, whose folders are gone, is still safe to look at and to use
            checkPreservedNotices(slot);
            Q_EMIT slot.page->menu()->aboutToShow();
            slot.page.reset();
        }
        slot.classic = nullptr;
        // what it kept is a removed account's now
        if (!_kept.value(slot.uuid).isEmpty()) {
            ++removedAccountNotices;
        }
    }

    void materialize(Slot &slot)
    {
        const QString id = randomFolder(slot);
        // a paused Space serves no listing of its folders: nothing for the system to download
        if (id.isEmpty() || slot.fps[id].refused || slot.fps[id].paused) {
            return;
        }
        log(QStringLiteral("the system downloads the files of %1").arg(id));
        Folder *folder = folderOf(slot, id);
        const auto ids = listSpaceFiles(folder);
        if (check(ids.size() == 2, QStringLiteral("%1: %2 files listed").arg(id).arg(ids.size()))) {
            slot.fps[id].downloaded = int(ids.size());
            slot.fps[id].fileIds = ids;
            reportMaterialized(slot, folder);
        }
    }

    // The system tells the extension the complete set of what it holds downloaded (the Spaces share one store)
    void reportMaterialized(Slot &slot, Folder *via)
    {
        QStringList all;
        for (const auto &fp : std::as_const(slot.fps)) {
            if (fp.downloaded > 0) {
                all.append(fp.fileIds);
            }
        }
        if (auto *backend = domainControllerOf(via)) {
            backend->materializedItemsChanged(all, /*isLastBatch=*/true, [] { });
        }
    }

    // fresh availability of the Space, as the plugin reports it now
    static std::optional<VfsItemAvailability> freshAvailability(Folder *folder)
    {
        if (const auto result = folder->vfs().availability(QString())) {
            return *result;
        }
        return {};
    }

    // the controller's cache as the spec describes it: reused while the time allows it, dropped when the folder's state changed
    // (folderSyncStateChange), on the pin actions, for evictions that failed and when the folder goes
    void consumeStateChanges(Slot &slot)
    {
        for (const QByteArray &id : std::as_const(_changedFolders)) {
            for (auto &fp : slot.fps) {
                if (id.isEmpty() || fp.id == id) {
                    fp.cache = Cache::Invalid;
                }
            }
        }
        _changedFolders.clear();
    }

    /** Makes the folder the page's current one, which updates the actions of its menu (and so reads or refreshes the controller's
     * cached availability). Returns what the menu must show for the availability, from the model of the cache.
     */
    bool selectTracked(Slot &slot, const QString &spaceId, std::optional<VfsItemAvailability> &expectedAvailability)
    {
        Folder *folder = folderOf(slot, spaceId);
        if (!folder) {
            return false;
        }
        consumeStateChanges(slot);
        auto &fp = slot.fps[spaceId];
        const auto fresh = freshAvailability(folder);
        const bool cached = _cacheTime.count() > 0 && fp.cache == Cache::Valid;
        expectedAvailability = cached ? fp.cached : fresh;
        if (cached && fp.cached != fresh) {
            ++staleAvailabilityShown;
        } else if (!cached && _cacheTime.count() > 0 && fp.cached.has_value() && fp.cached != fresh) {
            ++refreshedAvailabilityShown;
        }
        if (!slot.page->select(folder)) {
            return false;
        }
        if (_cacheTime.count() > 0) {
            fp.cache = Cache::Valid;
            fp.cached = expectedAvailability;
        }
        _cachedUsed = cached;
        _fresh = fresh;
        return true;
    }

    /// Opens the menu of the folder as the user does and checks what it offers
    void checkActions(Slot &slot, const QString &spaceId)
    {
        Folder *folder = folderOf(slot, spaceId);
        if (!folder) {
            return;
        }
        auto &fp = slot.fps[spaceId];
        std::optional<VfsItemAvailability> expectedAvailability;
        if (!check(selectTracked(slot, spaceId, expectedAvailability), QStringLiteral("%1 not in the list").arg(spaceId))) {
            return;
        }
        const bool cached = _cachedUsed;
        const auto fresh = _fresh;
        auto *availability = slot.page->action(QStringLiteral("availabilityAction"));
        auto *keep = slot.page->action(QStringLiteral("alwaysKeepDownloadedAction"));
        auto *freeUp = slot.page->action(QStringLiteral("freeUpSpaceAction"));
        auto *settings = slot.page->action(QStringLiteral("openProviderSettingsAction"));
        auto *pauseAction = slot.page->action(QStringLiteral("pauseSyncAction"));
        auto *chooseSync = slot.page->action(QStringLiteral("selectiveSyncAction"));
        const QString what = spaceId + QLatin1String(": ");
        if (!check(availability && keep && freeUp && settings && pauseAction, what + QStringLiteral("actions are missing"))) {
            return;
        }
        check(keep->isVisible() && freeUp->isVisible(), what + QStringLiteral("pin actions are hidden for a File Provider folder"));
        check(!chooseSync || !chooseSync->isVisible(), what + QStringLiteral("subfolder sync is offered"));
        check(availability->isVisible() == expectedAvailability.has_value(),
            what + QStringLiteral("availability visible: %1, expected %2").arg(availability->isVisible()).arg(expectedAvailability.has_value()));
        if (expectedAvailability) {
            check(availability->text() == Utility::enumToDisplayName(*expectedAvailability),
                what + QStringLiteral("availability shows '%1', expected '%2' (%3, fresh '%4')")
                           .arg(availability->text(), Utility::enumToDisplayName(*expectedAvailability), cached ? "cached" : "fresh",
                               fresh ? Utility::enumToDisplayName(*fresh) : QString()));
        }
        check(!availability->isEnabled(), what + QStringLiteral("availability is clickable"));
        const auto pin = folder->vfs().pinState(QString());
        check(fp.pinned == (pin && *pin == PinState::AlwaysLocal), what + QStringLiteral("the pin state is not the model's"));
        check(keep->isEnabled() == !fp.pinned, what + QStringLiteral("keep enabled: %1, pinned: %2").arg(keep->isEnabled()).arg(fp.pinned));
        const bool nothingToFree = !fp.pinned && expectedAvailability
            && (*expectedAvailability == VfsItemAvailability::AllDehydrated || *expectedAvailability == VfsItemAvailability::OnlineOnly);
        check(freeUp->isEnabled() == !nothingToFree, what + QStringLiteral("free up enabled: %1, nothing to free: %2").arg(freeUp->isEnabled()).arg(nothingToFree));
        const bool disabledByUser = folder->backendState() == Vfs::BackendState::DisabledByUser;
        check(settings->isVisible() == disabledByUser && settings->isEnabled() == disabledByUser,
            what + QStringLiteral("Open System Settings visible %1, disabled by user %2").arg(settings->isVisible()).arg(disabledByUser));
        check(pauseAction->text() == (fp.paused ? QStringLiteral("Resume sync") : QStringLiteral("Pause sync")), what + QStringLiteral("pause action: ") + pauseAction->text());
    }

    // what the user did last, to look at the message boxes of a page
    QStringList messageNames(Page &page)
    {
        QStringList names;
        for (auto *box : page.view.findChildren<QMessageBox *>()) {
            names.append(box->objectName());
        }
        names.sort();
        return names;
    }

    void closeMessages(Page &page)
    {
        for (auto *box : page.view.findChildren<QMessageBox *>()) {
            box->close();
        }
        settle();
        check(page.view.findChildren<QMessageBox *>().isEmpty(), QStringLiteral("message boxes are left after closing them"));
    }

    void pinAction(Slot &slot)
    {
        const QString id = randomFolder(slot);
        if (id.isEmpty()) {
            return;
        }
        checkActions(slot, id);
        if (!_failures.isEmpty()) {
            return;
        }
        Folder *folder = folderOf(slot, id);
        auto &fp = slot.fps[id];
        const bool keepIt = _rng.bounded(2) == 0;
        auto *action = slot.page->action(keepIt ? QStringLiteral("alwaysKeepDownloadedAction") : QStringLiteral("freeUpSpaceAction"));
        if (!action->isEnabled()) {
            return;
        }
        check(messageNames(*slot.page).isEmpty(), QStringLiteral("a message box before the action"));
        auto *host = loopbackHostOf(folder);
        if (!check(host, QStringLiteral("no loopback host"))) {
            return;
        }
        // how removals of downloads end: they work, fail during the call, fail later
        const int mode = _rng.bounded(3);
        const FileProvider::Error inUse{FileProvider::ErrorCode::CannotSynchronize, QStringLiteral("in use")};
        host->setEvictionResult(mode == 0 ? FileProvider::Error() : inUse, mode == 2);
        const int calls = evictionCalls(host);
        const QString modeName = mode == 0 ? "evictions work" : (mode == 1 ? "evictions fail at once" : "evictions fail later");
        log(QStringLiteral("%1 on %2 (%3, %4 downloaded, %5)").arg(keepIt ? "keep downloaded" : "free up space", id, modeName).arg(fp.downloaded).arg(fp.pinned ? "pinned" : "not pinned"));
        // the pin actions drop the cached availability
        fp.cache = Cache::Invalid;
        action->trigger();
        QStringList expectedMessages;
        if (fp.refused) {
            expectedMessages << (keepIt ? QStringLiteral("keepDownloadedFailedDialog") : QStringLiteral("freeUpSpaceFailedDialog"));
            ++refusalMessages;
        } else if (keepIt) {
            fp.pinned = true;
        } else {
            fp.pinned = false;
            // the system hands the pin change to the extension, which then asks for the evictions
            check(deliverChanges(folder), QStringLiteral("the changes were not delivered"));
            if (fp.downloaded > 0 && mode != 0) {
                expectedMessages << QStringLiteral("evictionsFailedDialog");
                ++evictionMessages;
                ++(mode == 1 ? evictionsFailedAtOnce : evictionsFailedLater);
                fp.cache = Cache::Invalid;
            }
        }
        // the work of the removals is done in the event loop when they fail later
        QTest::qWait(10);
        settle();
        if (keepIt) {
            check(evictionCalls(host) == calls, QStringLiteral("keeping downloaded evicted files"));
        }
        if (!fp.refused && !keepIt) {
            check(evictionCalls(host) - calls == fp.downloaded, QStringLiteral("%1: %2 evictions tried, %3 files downloaded").arg(id).arg(evictionCalls(host) - calls).arg(fp.downloaded));
            if (mode == 0) {
                // the system tells the extension that the files are gone from this computer (the loopback host does not)
                fp.downloaded = 0;
                reportMaterialized(slot, folder);
                // what is downloaded changed behind the controller's back, as in testFreeUpSpaceEvictionFailures
            }
        }
        check(messageNames(*slot.page) == expectedMessages,
            QStringLiteral("%1 messages after %2: %3, expected %4").arg(id, keepIt ? "keep" : "free up", messageNames(*slot.page).join(","), expectedMessages.join(",")));
        for (auto *box : slot.page->view.findChildren<QMessageBox *>()) {
            check(box->text().contains(id), QStringLiteral("the message does not name %1: %2").arg(id, box->text()));
            if (box->objectName() == QLatin1String("evictionsFailedDialog")) {
                check(box->text().contains(QStringLiteral("%1 downloaded file").arg(fp.downloaded)), QStringLiteral("the count of files: %1").arg(box->text()));
            }
        }
        for (auto &other : _slots) {
            if (&other != &slot && other.page) {
                check(messageNames(*other.page).isEmpty(), QStringLiteral("a message on the page of another account"));
            }
        }
        closeMessages(*slot.page);
        host->setEvictionResult({});
    }

    void reportEvictions(Slot &slot)
    {
        const QString id = randomFolder(slot);
        if (id.isEmpty()) {
            return;
        }
        // the plugin's report names a Space of the account, maybe another's, maybe none
        QString spaceId = id;
        const int which = _rng.bounded(4);
        if (which == 1) {
            spaceId = randomFolder(slot);
        } else if (which == 2) {
            spaceId = QStringLiteral("space-other");
        }
        static const int counts[] = {-1, 0, 1, 5};
        const int count = counts[_rng.bounded(4)];
        const QString relPath = _rng.bounded(2) == 0 ? QString() : QStringLiteral("dir/file.txt");
        log(QStringLiteral("the plugin reports %1 evictions failed in %2 %3").arg(count).arg(spaceId, relPath));
        Folder *via = folderOf(slot, id);
        const bool known = slot.fps.contains(spaceId);
        check(reportEvictionsFailed(via, spaceId, relPath, count), QStringLiteral("could not report"));
        settle();
        QStringList expected;
        if (known && count > 0) {
            expected << QStringLiteral("evictionsFailedDialog");
            slot.fps[spaceId].cache = Cache::Invalid;
            ++evictionMessages;
        }
        check(messageNames(*slot.page) == expected, QStringLiteral("messages after the report: %1, expected %2").arg(messageNames(*slot.page).join(","), expected.join(",")));
        for (auto *box : slot.page->view.findChildren<QMessageBox *>()) {
            const QString name = relPath.isEmpty() ? spaceId : spaceId + QLatin1Char('/') + relPath;
            check(box->text().contains(QStringLiteral("%1 downloaded file").arg(count)) && box->text().contains(name), QStringLiteral("text: %1").arg(box->text()));
        }
        closeMessages(*slot.page);
    }

    // Free up space whose evictions fail later; the folder, or its account, goes before they do
    void freeUpThenGoAway(Slot &slot)
    {
        const QString id = randomFolder(slot);
        if (id.isEmpty() || slot.fps[id].refused || slot.fps[id].downloaded == 0) {
            return;
        }
        checkActions(slot, id);
        auto *action = slot.page->action(QStringLiteral("freeUpSpaceAction"));
        if (!_failures.isEmpty() || !action->isEnabled()) {
            return;
        }
        Folder *folder = folderOf(slot, id);
        auto *host = loopbackHostOf(folder);
        if (!check(host, QStringLiteral("no loopback host"))) {
            return;
        }
        host->setEvictionResult({FileProvider::ErrorCode::CannotSynchronize, QStringLiteral("in use")}, /*async=*/true);
        const bool wholeAccount = _rng.bounded(3) == 0;
        log(QStringLiteral("free up %1, then the %2 goes before the evictions end").arg(id, wholeAccount ? "account" : "folder"));
        action->trigger();
        deliverChanges(folder);
        if (wholeAccount) {
            slot.page.reset();
            slot.fps.clear();
            slot.state.reset();
        } else {
            _folderMan->removeFolderFromGui(folder);
            slot.fps.remove(id);
        }
        settle();
        if (slot.page) {
            // at most the one message of the evictions, never more
            check(messageNames(*slot.page).size() <= 1, QStringLiteral("more than one message after the folder went"));
            closeMessages(*slot.page);
        }
    }

    // ---- the invariants

    void checkAll()
    {
        settle();
        // what is kept: the settings are the model's
        {
            auto settings = ConfigFile::makeQSettings();
            for (const QUuid &uuid : [&] {
                     auto all = _ghosts;
                     for (const auto &s : _slots) {
                         all.append(s.uuid);
                     }
                     for (const auto &uuid : _kept.keys()) {
                         all.append(uuid);
                     }
                     return all;
                 }()) {
                QStringList paths;
                for (const auto &entry : FileProviderPreservedData::list(settings, uuid)) {
                    paths.append(entry.path);
                }
                if (!uuid.isNull()) {
                    check(paths == _kept.value(uuid), QStringLiteral("kept for %1: %2, expected %3").arg(uuid.toString(), paths.join("|"), _kept.value(uuid).join("|")));
                    check(_folderMan->preservedUserData(uuid).size() == paths.size(), QStringLiteral("FolderMan::preservedUserData"));
                }
            }
            QSet<QUuid> withEntries;
            for (auto it = _kept.cbegin(); it != _kept.cend(); ++it) {
                if (!it.value().isEmpty()) {
                    withEntries.insert(it.key());
                }
            }
            const auto reported = _folderMan->accountsWithPreservedUserData();
            check(QSet<QUuid>(reported.cbegin(), reported.cend()) == withEntries && reported.size() == withEntries.size(),
                QStringLiteral("accountsWithPreservedUserData() has %1 accounts, expected %2").arg(reported.size()).arg(withEntries.size()));
        }
        for (auto &slot : _slots) {
            if (!slot.state || !slot.page) {
                continue;
            }
            checkSettingsNotice(slot);
            checkPreservedNotices(slot);
            check(messageNames(*slot.page).isEmpty(), QStringLiteral("a message box stays on page %1: %2").arg(slot.index).arg(messageNames(*slot.page).join(",")));
        }
        Slot &fpSlot = _slots[0];
        if (fpSlot.state && fpSlot.page && !fpSlot.fps.isEmpty()) {
            for (const auto &id : fpSlot.fps.keys()) {
                if (_rng.bounded(2) == 0 || fpSlot.fps.size() == 1) {
                    checkActions(fpSlot, id);
                }
            }
        }
        Slot &classicSlot = _slots[2];
        if (classicSlot.state && classicSlot.page && classicSlot.classic) {
            check(classicSlot.page->select(classicSlot.classic), QStringLiteral("classic folder not in the list"));
            for (const char *name : {"alwaysKeepDownloadedAction", "freeUpSpaceAction", "availabilityAction", "openProviderSettingsAction"}) {
                auto *action = classicSlot.page->action(QString::fromLatin1(name));
                check(action && !action->isVisible(), QStringLiteral("%1 is offered for a classic folder").arg(name));
            }
            auto *chooseSync = classicSlot.page->action(QStringLiteral("selectiveSyncAction"));
            check(chooseSync && chooseSync->isVisible(), QStringLiteral("subfolder sync is not offered for a classic folder"));
        }
    }

    void checkSettingsNotice(Slot &slot)
    {
        bool anyDisabled = false;
        const auto folders = _folderMan->foldersForAccount(slot.uuid);
        for (Folder *f : folders) {
            anyDisabled = anyDisabled || f->backendState() == Vfs::BackendState::DisabledByUser;
        }
        if (slot.index == 0) {
            // the model of the Spaces is the folder list
            check(folders.size() == slot.fps.size(), QStringLiteral("%1 folders, the model has %2").arg(folders.size()).arg(slot.fps.size()));
        }
        auto *notice = slot.page->widget(QStringLiteral("providerSettingsNotice"));
        check(notice->isHidden() == !anyDisabled, QStringLiteral("page %1: settings notice hidden: %2, a folder is disabled by the user: %3").arg(slot.index).arg(notice->isHidden()).arg(anyDisabled));
        disabledNoticesShown += anyDisabled ? 1 : 0;
    }

    void checkPreservedNotices(Slot &slot)
    {
        const auto expected = expectedNotices(slot);
        const auto notices = slot.page->preservedNotices();
        auto *area = slot.page->widget(QStringLiteral("preservedDataNotices"));
        check(area->isHidden() == expected.isEmpty(), QStringLiteral("page %1: the notices area hidden: %2, expected %3 notices").arg(slot.index).arg(area->isHidden()).arg(expected.size()));
        if (!check(notices.size() == expected.size(), QStringLiteral("page %1 shows %2 notices, expected %3").arg(slot.index).arg(notices.size()).arg(expected.size()))) {
            return;
        }
        for (int i = 0; i < expected.size(); ++i) {
            const QString text = noticeText(notices.at(i));
            check(text.endsWith(nativePath(expected.at(i).path)), QStringLiteral("page %1 notice %2: '%3', expected path %4").arg(slot.index).arg(i).arg(text, expected.at(i).path));
            check(text.contains(QLatin1String(expected.at(i).removed ? "removed account" : "this account")) && (expected.at(i).removed || !text.contains(QLatin1String("removed account"))),
                QStringLiteral("page %1 notice %2 is for the wrong account: %3").arg(slot.index).arg(i).arg(text));
            check(noticeButton(notices.at(i), QStringLiteral("showPreservedDataButton"))->isEnabled() == QFileInfo::exists(expected.at(i).path),
                QStringLiteral("page %1 notice %2: Show in Finder for %3").arg(slot.index).arg(i).arg(expected.at(i).path));
        }
    }

    bool _cachedUsed = false;
    std::optional<VfsItemAvailability> _fresh;
    quint32 _seed;
    QRandomGenerator _rng;
    FolderMan *_folderMan;
    QObject _context;
    QList<QByteArray> _changedFolders;
    std::chrono::milliseconds _cacheTime;
    std::chrono::milliseconds _savedCacheTime;
    QTemporaryDir _dirs[2] = {TestUtils::createTempDir(), TestUtils::createTempDir()};
    QStringList _paths;
    QList<QUuid> _ghosts;
    std::array<Slot, 3> _slots;
    QMap<QUuid, QStringList> _kept;
    int _step = 0;
    QStringList _journal;
    QStringList _failures;
};

#endif

}

class TestAccountFoldersController : public QObject
{
    Q_OBJECT

    QTemporaryDir _testRoot = TestUtils::createTempDir();

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(_testRoot.isValid());
        qputenv(testRootEnv, _testRoot.path().toUtf8());
#ifdef OC_TEST_EXPECTS_FILE_PROVIDER
        // built with the File Provider: its cases must run, not skip
        QCOMPARE(preferredMode(), Vfs::MacFileProvider);
#endif
        QVERIFY(TestUtils::folderMan());
    }

    void cleanupTestCase() { qunsetenv(testRootEnv); }

    void cleanup()
    {
        // nothing a test kept for the user is left for the next one
        auto settings = ConfigFile::makeQSettings();
        settings.remove(QStringLiteral("FileProvider"));
    }

    // "Use virtual files for this account" only where the File Provider is available, and never a settings notice
    void testClassicAccount()
    {
        FolderMan *folderMan = TestUtils::folderMan();
        auto accountState = createDummyAccount();
        auto dir = TestUtils::createTempDir();
        QVERIFY(dir.isValid());
        Folder *classic = folderMan->addFolder(accountState.get(), TestUtils::createDummyFolderDefinition(accountState->account(), dir.path()));
        QVERIFY(classic);
        QTRY_VERIFY(classic->isReady());

        Page page(accountState.get());
        auto *switchButton = page.widget(QStringLiteral("virtualFilesSwitchButton"));
        if (preferredMode() == Vfs::MacFileProvider) {
            QVERIFY(!switchButton->isHidden());
            QCOMPARE(qobject_cast<QPushButton *>(switchButton)->text(), QStringLiteral("Use virtual files for this account"));
        } else {
            QVERIFY(switchButton->isHidden());
        }

        QVERIFY(page.select(classic));
        // a backend state never reaches a classic folder
        Q_EMIT classic->vfs().backendStateChanged(Vfs::BackendState::DisabledByUser);
        QVERIFY(page.widget(QStringLiteral("providerSettingsNotice"))->isHidden());
        Q_EMIT page.menu()->aboutToShow();
        QVERIFY(!page.action(QStringLiteral("openProviderSettingsAction"))->isVisible());

        // the File Provider's actions are not offered, the classic ones are
        QVERIFY(!page.action(QStringLiteral("alwaysKeepDownloadedAction"))->isVisible());
        QVERIFY(!page.action(QStringLiteral("freeUpSpaceAction"))->isVisible());
        QVERIFY(!page.action(QStringLiteral("availabilityAction"))->isVisible());
        QVERIFY(page.action(QStringLiteral("selectiveSyncAction"))->isVisible());

        folderMan->removeFolderFromGui(classic);
    }

    // the switch back, the settings notice and its action follow Folder::backendState()
    void testProviderSettingsNotice()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        FolderMan *folderMan = TestUtils::folderMan();
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeFileProviderAccount(accountState, {QStringLiteral("space-a"), QStringLiteral("space-b")});
        if (QTest::currentTestFailed()) {
            return;
        }
        const QUuid accountId = accountState->account()->uuid();
        Folder *a = folderMan->folder(accountId, QStringLiteral("space-a"));
        Folder *b = folderMan->folder(accountId, QStringLiteral("space-b"));

        Page page(accountState.get());
        auto *switchButton = qobject_cast<QPushButton *>(page.widget(QStringLiteral("virtualFilesSwitchButton")));
        QVERIFY(!switchButton->isHidden());
        QCOMPARE(switchButton->text(), QStringLiteral("Stop using virtual files"));

        auto *notice = page.widget(QStringLiteral("providerSettingsNotice"));
        QVERIFY(notice->isHidden());
        QVERIFY(page.select(a));
        QVERIFY(!page.action(QStringLiteral("openProviderSettingsAction"))->isVisible());

        // the provider is switched off for the whole account: every Space reports it
        Q_EMIT a->vfs().backendStateChanged(Vfs::BackendState::DisabledByUser);
        QVERIFY(!notice->isHidden());
        Q_EMIT b->vfs().backendStateChanged(Vfs::BackendState::DisabledByUser);
        QVERIFY(!notice->isHidden());
        Q_EMIT page.menu()->aboutToShow();
        QVERIFY(page.action(QStringLiteral("openProviderSettingsAction"))->isVisible());
        QVERIFY(page.action(QStringLiteral("openProviderSettingsAction"))->isEnabled());

        // switched on again: gone once no Space reports it
        Q_EMIT a->vfs().backendStateChanged(Vfs::BackendState::Idle);
        QVERIFY(!notice->isHidden());
        Q_EMIT b->vfs().backendStateChanged(Vfs::BackendState::Busy);
        QVERIFY(notice->isHidden());
        Q_EMIT page.menu()->aboutToShow();
        QVERIFY(!page.action(QStringLiteral("openProviderSettingsAction"))->isVisible());

        // a removed folder no longer counts
        Q_EMIT b->vfs().backendStateChanged(Vfs::BackendState::DisabledByUser);
        QVERIFY(!notice->isHidden());
        folderMan->removeFolderFromGui(b);
        QTRY_VERIFY(notice->isHidden());

        // nor does the last one
        Q_EMIT a->vfs().backendStateChanged(Vfs::BackendState::DisabledByUser);
        QVERIFY(!notice->isHidden());
        folderMan->removeFolderFromGui(a);
        QTRY_VERIFY(notice->isHidden());
    }

    /** "Show in Finder" of a File Provider folder is offered once its path is known, without a look at that path on disk: it is in
     * the File Provider domain, and on the main thread a name the system hasn't listed would make it ask the extension, which asks
     * the app on that same thread (F1). Here the Space's folder is not on disk at all: the action is offered all the same.
     */
    void testShowInFinderDoesNotLookAtTheDomainPath()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        FolderMan *folderMan = TestUtils::folderMan();
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeFileProviderAccount(accountState, {QStringLiteral("space-a")});
        if (QTest::currentTestFailed()) {
            return;
        }
        Folder *folder = folderMan->folder(accountState->account()->uuid(), QStringLiteral("space-a"));
        const QString path = folder->userVisiblePath();
        QVERIFY(!path.isEmpty());
        // the loopback host's domain is a plain directory: take the Space's folder away
        QVERIFY(QDir(path).removeRecursively());
        QVERIFY(!QFileInfo::exists(path));

        Page page(accountState.get());
        QVERIFY(page.select(folder));
        auto *show = page.action(QStringLiteral("showInFileSystemAction"));
        QVERIFY(show);
        QVERIFY(show->isEnabled());
        // nothing created it meanwhile
        QVERIFY(!QFileInfo::exists(path));

        folderMan->removeFolderFromGui(folder);
    }

    /** The same at the source: a line of the controller that names userVisiblePath looks at the file system only for a classic folder,
     * after "isFileProviderFolder ||" (F1).
     */
    void testNoFileSystemCallOnTheUserVisiblePath()
    {
        QFile source(QStringLiteral(SOURCEDIR "/src/gui/FoldersGui/accountfolderscontroller.cpp"));
        QVERIFY(source.open(QIODevice::ReadOnly | QIODevice::Text));
        const QStringList lines = QString::fromUtf8(source.readAll()).split(QLatin1Char('\n'));
        static const QRegularExpression fileSystemCall(QStringLiteral(R"(QFileInfo|QDir\b|QFile\b|::exists\(|\.exists\(|isDir\(|::l?stat\()"));
        int named = 0;
        int guarded = 0;
        for (int i = 0; i < lines.size(); ++i) {
            const QString &line = lines.at(i);
            if (!line.contains(QLatin1String("userVisiblePath"))) {
                continue;
            }
            ++named;
            const auto call = fileSystemCall.match(line);
            if (!call.hasMatch()) {
                continue;
            }
            const qsizetype guard = line.indexOf(QLatin1String("isFileProviderFolder || "));
            QVERIFY2(guard >= 0 && guard < call.capturedStart(), qPrintable(QStringLiteral("line %1: %2").arg(i + 1).arg(line.trimmed())));
            ++guarded;
        }
        // the check looks at something: updateActions() and onShowInSystemFolder() use it, each with the classic folders' look
        QVERIFY(named >= 4);
        QCOMPARE(guarded, 2);
    }

    /// A classic folder's "Show in file manager" still wants the folder on disk: a folder that is gone isn't offered.
    void testShowInFileManagerOfAClassicFolderWantsItOnDisk()
    {
        FolderMan *folderMan = TestUtils::folderMan();
        auto accountState = createDummyAccount();
        auto dir = TestUtils::createTempDir();
        QVERIFY(dir.isValid());
        Folder *classic = folderMan->addFolder(accountState.get(), TestUtils::createDummyFolderDefinition(accountState->account(), dir.path()));
        QVERIFY(classic);
        QTRY_VERIFY(classic->isReady());

        Page page(accountState.get());
        QVERIFY(page.select(classic));
        auto *show = page.action(QStringLiteral("showInFileSystemAction"));
        QVERIFY(show);
        QVERIFY(show->isEnabled());

#ifndef Q_OS_WIN // Windows doesn't delete a folder that is in use, as a synced folder is
        QVERIFY(dir.remove());
        QVERIFY(!QFileInfo::exists(classic->userVisiblePath()));
        QVERIFY(page.select(classic));
        QVERIFY(!show->isEnabled());
#endif

        folderMan->removeFolderFromGui(classic);
    }

    // "Always keep downloaded" and "Free up space" on the Space's root, with its availability
    void testPinActions()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        FolderMan *folderMan = TestUtils::folderMan();
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeFileProviderAccount(accountState, {QStringLiteral("space-a")}, /*refuseSpaces=*/false, /*connect=*/true);
        if (QTest::currentTestFailed()) {
            return;
        }
        Folder *folder = folderMan->folder(accountState->account()->uuid(), QStringLiteral("space-a"));
        // the backend learns the Space's root in the background
        QTRY_VERIFY(folder->vfs().availability(QString()));

        Page page(accountState.get());
        QVERIFY(page.select(folder));
        auto *availability = page.action(QStringLiteral("availabilityAction"));
        auto *keep = page.action(QStringLiteral("alwaysKeepDownloadedAction"));
        auto *freeUp = page.action(QStringLiteral("freeUpSpaceAction"));
        QVERIFY(keep->isVisible());
        QVERIFY(freeUp->isVisible());
        // nothing is downloaded, nothing is pinned: nothing to free up
        QCOMPARE(*folder->vfs().availability(QString()), VfsItemAvailability::AllDehydrated);
        QVERIFY(availability->isVisible());
        QVERIFY(!availability->isEnabled());
        QCOMPARE(availability->text(), Utility::enumToDisplayName(VfsItemAvailability::AllDehydrated));
        QVERIFY(keep->isEnabled());
        QVERIFY(!freeUp->isEnabled());

        keep->trigger();
        QCOMPARE(*folder->vfs().pinState(QString()), PinState::AlwaysLocal);
        Q_EMIT page.menu()->aboutToShow();
        QCOMPARE(availability->text(), Utility::enumToDisplayName(*folder->vfs().availability(QString())));
        // kept already; freeing up space unpins it, even before anything is downloaded
        QVERIFY(!keep->isEnabled());
        QVERIFY(freeUp->isEnabled());

        freeUp->trigger();
        QVERIFY(*folder->vfs().pinState(QString()) != PinState::AlwaysLocal);
        Q_EMIT page.menu()->aboutToShow();
        QVERIFY(keep->isEnabled());
        QVERIFY(!freeUp->isEnabled());
        // no message: nothing was refused, nothing failed
        QVERIFY(page.view.findChildren<QMessageBox *>().isEmpty());

        // removals of downloads that fail later are reported for the account's folder, once
        QVERIFY(reportEvictionsFailed(folder, folder->spaceId(), QString(), 3));
        auto *box = page.messageBox(QStringLiteral("evictionsFailedDialog"));
        QVERIFY(box);
        QVERIFY2(box->text().contains(QLatin1String("3 downloaded file")), qPrintable(box->text()));
        QVERIFY2(box->text().contains(folder->displayName()), qPrintable(box->text()));
        QCOMPARE(page.view.findChildren<QMessageBox *>().size(), 1);
        box->close();
        QTRY_VERIFY(page.view.findChildren<QMessageBox *>().isEmpty());
        // another Space's are not this folder's
        QVERIFY(reportEvictionsFailed(folder, QStringLiteral("space-other"), QString(), 2));
        QVERIFY(page.view.findChildren<QMessageBox *>().isEmpty());

        folderMan->removeFolderFromGui(folder);
    }

    // a refusal is reported: the Space's root is not known while its backend can't reach the server
    void testPinActionsRefused()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        FolderMan *folderMan = TestUtils::folderMan();
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeFileProviderAccount(accountState, {QStringLiteral("space-a")}, /*refuseSpaces=*/true, /*connect=*/true);
        if (QTest::currentTestFailed()) {
            return;
        }
        Folder *folder = folderMan->folder(accountState->account()->uuid(), QStringLiteral("space-a"));
        QVERIFY(!folder->vfs().availability(QString()));

        Page page(accountState.get());
        QVERIFY(page.select(folder));
        // unknown availability: offered, the attempt says why it fails
        QVERIFY(!page.action(QStringLiteral("availabilityAction"))->isVisible());
        auto *keep = page.action(QStringLiteral("alwaysKeepDownloadedAction"));
        auto *freeUp = page.action(QStringLiteral("freeUpSpaceAction"));
        QVERIFY(keep->isVisible() && keep->isEnabled());
        QVERIFY(freeUp->isVisible() && freeUp->isEnabled());

        keep->trigger();
        auto *box = page.messageBox(QStringLiteral("keepDownloadedFailedDialog"));
        QVERIFY(box);
        QVERIFY2(box->text().contains(folder->displayName()), qPrintable(box->text()));
        box->close();

        freeUp->trigger();
        box = page.messageBox(QStringLiteral("freeUpSpaceFailedDialog"));
        QVERIFY(box);
        QVERIFY2(box->text().contains(folder->displayName()), qPrintable(box->text()));
        // the refusal alone: no eviction was tried
        QVERIFY(!page.messageBox(QStringLiteral("evictionsFailedDialog")));
        box->close();

        folderMan->removeFolderFromGui(folder);
    }

    // where the system kept unsynced files: this account's, and those of removed accounts, each with "Show in Finder" and
    // "Dismiss", also when the removal ends after the folders are gone
    void testPreservedDataNotices()
    {
        auto accountState = createDummyAccount();
        auto otherAccount = createDummyAccount();
        const QUuid accountId = accountState->account()->uuid();
        auto kept = TestUtils::createTempDir();
        QVERIFY(kept.isValid());
        const QString missing = kept.path() + QStringLiteral("/gone");

        // kept from before (another start of the client)
        addPreserved(accountId, kept.path());
        Page page(accountState.get());
        auto *area = page.widget(QStringLiteral("preservedDataNotices"));
        QVERIFY(!area->isHidden());
        QCOMPARE(page.preservedNotices().size(), 1);
        auto *notice = page.preservedNotices().first();
        QVERIFY2(noticeText(notice).contains(QDir::toNativeSeparators(kept.path())), qPrintable(noticeText(notice)));
        QVERIFY2(noticeText(notice).contains(QLatin1String("this account")), qPrintable(noticeText(notice)));
        QVERIFY(noticeButton(notice, QStringLiteral("showPreservedDataButton"))->isEnabled());

        // a new one appears at once; the same path again is still one notice
        addPreserved(accountId, missing);
        addPreserved(accountId, missing);
        QCOMPARE(page.preservedNotices().size(), 2);
        notice = page.preservedNotices().last();
        QVERIFY(noticeText(notice).contains(QDir::toNativeSeparators(missing)));
        // nothing to show in Finder
        QVERIFY(!noticeButton(notice, QStringLiteral("showPreservedDataButton"))->isEnabled());

        // another account's are its own; a removed account's show with every account
        addPreserved(otherAccount->account()->uuid(), QStringLiteral("/other"));
        QCOMPARE(page.preservedNotices().size(), 2);
        const QUuid removedAccount = QUuid::createUuid();
        addPreserved(removedAccount, QStringLiteral("/removed"));
        QCOMPARE(page.preservedNotices().size(), 3);
        notice = page.preservedNotices().last();
        QVERIFY2(noticeText(notice).contains(QLatin1String("removed account")), qPrintable(noticeText(notice)));

        // dismissed: gone from the page and from the settings
        noticeButton(notice, QStringLiteral("dismissPreservedDataButton"))->click();
        QCOMPARE(page.preservedNotices().size(), 2);
        QVERIFY(TestUtils::folderMan()->preservedUserData(removedAccount).isEmpty());
        noticeButton(page.preservedNotices().last(), QStringLiteral("dismissPreservedDataButton"))->click();
        noticeButton(page.preservedNotices().first(), QStringLiteral("dismissPreservedDataButton"))->click();
        QVERIFY(page.preservedNotices().isEmpty());
        QVERIFY(area->isHidden());
        QVERIFY(TestUtils::folderMan()->preservedUserData(accountId).isEmpty());
        QCOMPARE(TestUtils::folderMan()->preservedUserData(otherAccount->account()->uuid()).size(), 1);

        // the other account is removed: what it kept now shows with this one
        const QUuid otherId = otherAccount->account()->uuid();
        otherAccount.reset();
        QCOMPARE(page.preservedNotices().size(), 1);
        QVERIFY(noticeText(page.preservedNotices().first()).contains(QLatin1String("removed account")));
        QCOMPARE(TestUtils::folderMan()->accountsWithPreservedUserData(), QList<QUuid>{otherId});
    }

    // after a switch back to classic folders, the location the system reports late (its folders are gone) is shown
    void testPreservedDataAfterSwitchToClassic()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        FolderMan *folderMan = TestUtils::folderMan();
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        auto syncRoot = TestUtils::createTempDir();
        QVERIFY(syncRoot.isValid());
        makeFileProviderAccount(accountState, {QStringLiteral("space-a")});
        if (QTest::currentTestFailed()) {
            return;
        }
        Account *account = accountState->account();
        account->setDefaultSyncRoot(syncRoot.path());
        QTRY_VERIFY(account->spacesManager()->isReady());

        Page page(accountState.get());
        QVERIFY(page.preservedNotices().isEmpty());
        const auto result = folderMan->switchAccountToClassic(accountState.get());
        QVERIFY2(result.error.isEmpty(), qPrintable(result.error));
        QVERIFY(!folderMan->accountUsesFileProvider(account->uuid()));
        QCOMPARE(qobject_cast<QPushButton *>(page.widget(QStringLiteral("virtualFilesSwitchButton")))->text(),
            QStringLiteral("Use virtual files for this account"));

        // the system's answer arrives later, with no File Provider folder left to report it
        addPreserved(account->uuid(), QStringLiteral("/kept/by/macOS"));
        QCOMPARE(page.preservedNotices().size(), 1);
        QVERIFY(noticeText(page.preservedNotices().first()).contains(QDir::toNativeSeparators(QStringLiteral("/kept/by/macOS"))));

        for (Folder *f : folderMan->foldersForAccount(account->uuid())) {
            folderMan->removeFolderFromGui(f);
        }
    }

    // "Free up space" whose evictions fail: at once during the call, later from the event loop, or once the system has the
    // pin change; each time exactly one message with the number of files, never also the refusal
    void testFreeUpSpaceEvictionFailures()
    {
#ifndef OC_TEST_EXPECTS_FILE_PROVIDER
        QSKIP("the test needs the macOS File Provider plugin's classes (BUILD_FILE_PROVIDER)");
#else
        FolderMan *folderMan = TestUtils::folderMan();
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeFileProviderAccount(accountState, {QStringLiteral("space-a")}, /*refuseSpaces=*/false, /*connect=*/true,
            {QStringLiteral("space-a/a.txt"), QStringLiteral("space-a/b.txt")});
        if (QTest::currentTestFailed()) {
            return;
        }
        Folder *folder = folderMan->folder(accountState->account()->uuid(), QStringLiteral("space-a"));
        QTRY_VERIFY(folder->vfs().availability(QString()));
        auto *host = loopbackHostOf(folder);
        QVERIFY(host);
        // listed before the availability is cached: the listing runs the event loop, where a late state change would drop the cache
        const QStringList fileIds = listSpaceFiles(folder);
        QCOMPARE(fileIds.size(), 2);

        // the availability is cached: a change behind the controller's back shows once the folder's state changes
        const auto cacheTime = AccountFoldersController::availabilityCacheTime;
        AccountFoldersController::availabilityCacheTime = std::chrono::hours(1);
        auto restoreCacheTime = qScopeGuard([cacheTime] { AccountFoldersController::availabilityCacheTime = cacheTime; });
        Page page(accountState.get());
        QVERIFY(page.select(folder));
        auto *availability = page.action(QStringLiteral("availabilityAction"));
        QCOMPARE(availability->text(), Utility::enumToDisplayName(VfsItemAvailability::AllDehydrated));
        domainControllerOf(folder)->materializedItemsChanged(fileIds, /*isLastBatch=*/true, [] { });
        Q_EMIT page.menu()->aboutToShow();
        QCOMPARE(availability->text(), Utility::enumToDisplayName(VfsItemAvailability::AllDehydrated));
        Q_EMIT folder->syncStateChange();
        Q_EMIT page.menu()->aboutToShow();
        QCOMPARE(availability->text(), Utility::enumToDisplayName(*folder->vfs().availability(QString())));
        QVERIFY(availability->text() != Utility::enumToDisplayName(VfsItemAvailability::AllDehydrated));

        auto *freeUp = page.action(QStringLiteral("freeUpSpaceAction"));
        const auto messages = [&page] { return page.view.findChildren<QMessageBox *>(); };
        const auto expectOneEvictionMessage = [&] {
            QCOMPARE(messages().size(), 1);
            QCOMPARE(messages().first()->objectName(), QStringLiteral("evictionsFailedDialog"));
            QVERIFY2(messages().first()->text().contains(QLatin1String("2 downloaded file")), qPrintable(messages().first()->text()));
            messages().first()->close();
            QTRY_VERIFY(messages().isEmpty());
        };
        const FileProvider::Error inUse{FileProvider::ErrorCode::CannotSynchronize, QStringLiteral("in use")};

        // nothing pinned: the files are evicted during the call, and fail at once
        host->setEvictionResult(inUse);
        int calls = evictionCalls(host);
        Q_EMIT page.menu()->aboutToShow();
        QVERIFY(freeUp->isEnabled());
        freeUp->trigger();
        QCOMPARE(evictionCalls(host), calls + 2);
        expectOneEvictionMessage();
        if (QTest::currentTestFailed()) {
            return;
        }

        // they fail later
        host->setEvictionResult(inUse, /*async=*/true);
        calls = evictionCalls(host);
        freeUp->trigger();
        QCOMPARE(evictionCalls(host), calls + 2);
        QVERIFY(messages().isEmpty());
        QTRY_COMPARE(messages().size(), 1);
        // and nothing more comes
        QTest::qWait(50);
        expectOneEvictionMessage();
        if (QTest::currentTestFailed()) {
            return;
        }

        // kept downloaded first: freeing up unpins, and the evictions wait until the system has that change
        page.action(QStringLiteral("alwaysKeepDownloadedAction"))->trigger();
        QVERIFY(messages().isEmpty());
        host->setEvictionResult(inUse);
        calls = evictionCalls(host);
        freeUp->trigger();
        QCOMPARE(evictionCalls(host), calls);
        QVERIFY(messages().isEmpty());
        QVERIFY(deliverChanges(folder));
        QTRY_COMPARE(evictionCalls(host), calls + 2);
        QTRY_COMPARE(messages().size(), 1);
        expectOneEvictionMessage();
        if (QTest::currentTestFailed()) {
            return;
        }

        // they succeed: no message
        host->setEvictionResult({});
        calls = evictionCalls(host);
        freeUp->trigger();
        QCOMPARE(evictionCalls(host), calls + 2);
        QTest::qWait(50);
        QVERIFY(messages().isEmpty());

        folderMan->removeFolderFromGui(folder);
#endif
    }

    // at startup, the removals a quit interrupted are finished for an account without a File Provider folder
    void testInterruptedRemovalsResumedAtStartup()
    {
        FolderMan *folderMan = TestUtils::folderMan();
        QVERIFY(folderMan->folders().isEmpty());
        auto accountState = createDummyAccount();
        const QString key = QStringLiteral("FileProvider/%1/removingSpaces").arg(accountState->account()->uuid().toString(QUuid::WithoutBraces));
        {
            auto settings = ConfigFile::makeQSettings();
            // a Space whose rows are gone already: finishing it only drops the mark
            settings.setValue(key, QStringList{QStringLiteral("space-gone")});
        }

        QVERIFY(folderMan->setupFoldersFromConfig().has_value());
        folderMan->setSyncEnabled(true);
        if (preferredMode() == Vfs::MacFileProvider) {
            QVERIFY(!ConfigFile::makeQSettings().contains(key));
        } else {
            // nothing to finish them with
            QVERIFY(ConfigFile::makeQSettings().contains(key));
        }
    }

    // not for an account with a File Provider definition this launch couldn't load: its Space is still in the domain, which
    // finishing the removals would remove
    void testInterruptedRemovalsWaitForKeptFolders()
    {
        FolderMan *folderMan = TestUtils::folderMan();
        QVERIFY(folderMan->folders().isEmpty());
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        // no journal path, as if the plugin had been missing at the last launch (as in FolderManFileProviderTest)
        FolderDefinition kept(account->davUrl(), QStringLiteral("space-kept"), QStringLiteral("Kept"));
        kept.setVirtualFilesMode(Vfs::MacFileProvider);
        kept.setLocalPath(expectedStubPath(account->uuid(), kept.id()));
        saveDefinition(account, kept);
        const QString key = QStringLiteral("FileProvider/%1/removingSpaces").arg(account->uuid().toString(QUuid::WithoutBraces));
        {
            auto settings = ConfigFile::makeQSettings();
            settings.setValue(key, QStringList{QStringLiteral("space-gone")});
        }

        QVERIFY(folderMan->setupFoldersFromConfig().has_value());
        folderMan->setSyncEnabled(true);
        QVERIFY(!folderMan->folder(account->uuid(), QStringLiteral("space-kept")));
        QVERIFY(folderMan->accountUsesFileProvider(account->uuid()));
        QVERIFY(ConfigFile::makeQSettings().contains(key));
    }

    void testRandomisedGui_data()
    {
        QTest::addColumn<quint32>("seed");

        // OWNCLOUD_FPGUI_SEED=n runs that seed alone (to reproduce a failure), OWNCLOUD_FPGUI_SEEDS=n runs n more seeds than the
        // fixed ones, OWNCLOUD_FPGUI_STEPS=n changes their length, OWNCLOUD_FPGUI_VERBOSE prints each step
        bool ok = false;
        const quint32 single = qEnvironmentVariable("OWNCLOUD_FPGUI_SEED").toUInt(&ok);
        if (ok) {
            QTest::newRow("seed from the environment") << single;
            return;
        }
        for (quint32 seed = 1; seed <= 8; ++seed) {
            QTest::addRow("seed %u", seed) << seed;
        }
        const int more = qEnvironmentVariable("OWNCLOUD_FPGUI_SEEDS").toInt();
        for (int i = 0; i < more; ++i) {
            QTest::addRow("seed %d", 1000 + i) << quint32(1000 + i);
        }
    }

    void testRandomisedGui()
    {
#ifndef OC_TEST_EXPECTS_FILE_PROVIDER
        QSKIP("the test needs the macOS File Provider plugin's classes (BUILD_FILE_PROVIDER)");
#else
        QFETCH(quint32, seed);
        bool ok = false;
        int steps = qEnvironmentVariable("OWNCLOUD_FPGUI_STEPS").toInt(&ok);
        if (!ok || steps <= 0) {
            steps = 100;
        }
        QStringList failures;
        {
            GuiScenario scenario(seed);
            failures = scenario.run(steps);
            if (qEnvironmentVariableIsSet("OWNCLOUD_FPGUI_VERBOSE")) {
                fprintf(stderr, "SCENARIO seed %u:\n%s\n", seed, qPrintable(scenario.journal().join(QLatin1Char('\n'))));
            }
        }
        QVERIFY2(failures.isEmpty(), qPrintable(QStringLiteral("seed %1 (OWNCLOUD_FPGUI_SEED=%1 reproduces the plan):\n%2").arg(seed).arg(failures.join(QLatin1Char('\n')))));
#endif
    }

    // the fixed seeds are no use unless they reach the interesting states
    void testRandomisedScenariosCoverTheActions()
    {
#ifndef OC_TEST_EXPECTS_FILE_PROVIDER
        QSKIP("the test needs the macOS File Provider plugin's classes (BUILD_FILE_PROVIDER)");
#else
        if (qEnvironmentVariableIsSet("OWNCLOUD_FPGUI_SEED") || qEnvironmentVariableIsSet("OWNCLOUD_FPGUI_STEPS")) {
            QSKIP("the randomised scenarios did not all run as planned");
        }
        const QString counts = QStringLiteral("folders added %1, disabled-by-user notices checked %2, stale availability shown %3, refreshed %4, eviction messages %5, "
                                              "refusals %6, removed accounts' notices %7, evictions failed at once %8, later %9, Spaces added again that found their old state %10")
                                   .arg(GuiScenario::foldersAdded)
                                   .arg(GuiScenario::disabledNoticesShown)
                                   .arg(GuiScenario::staleAvailabilityShown)
                                   .arg(GuiScenario::refreshedAvailabilityShown)
                                   .arg(GuiScenario::evictionMessages)
                                   .arg(GuiScenario::refusalMessages)
                                   .arg(GuiScenario::removedAccountNotices)
                                   .arg(GuiScenario::evictionsFailedAtOnce)
                                   .arg(GuiScenario::evictionsFailedLater)
                                   .arg(GuiScenario::keptByReAdd);
        qInfo().noquote() << "randomised GUI:" << counts;
        QVERIFY2(GuiScenario::foldersAdded > 20, qPrintable(counts));
        QVERIFY2(GuiScenario::disabledNoticesShown > 20, qPrintable(counts));
        QVERIFY2(GuiScenario::staleAvailabilityShown > 0, qPrintable(counts));
        QVERIFY2(GuiScenario::refreshedAvailabilityShown > 0, qPrintable(counts));
        QVERIFY2(GuiScenario::evictionMessages >= 5, qPrintable(counts));
        QVERIFY2(GuiScenario::evictionsFailedAtOnce > 0 && GuiScenario::evictionsFailedLater > 0, qPrintable(counts));
        QVERIFY2(GuiScenario::refusalMessages > 2, qPrintable(counts));
        QVERIFY2(GuiScenario::removedAccountNotices > 0, qPrintable(counts));
#endif
    }

    // Which accounts get their interrupted removals finished at startup, for every kind of account the launch can find:
    // - none: no folder at all
    // - classic: only a classic folder
    // - loaded: a File Provider folder that loaded (it finishes them itself, when its domain is set up)
    // - kept: a File Provider definition this launch couldn't load (its Space is still in the domain)
    // - loadedAndKept: both
    // The mark of a Space that is gone from the store ("removingSpaces") is dropped by finishing the removals, and by nothing else
    // that runs here: it is how the test sees that the account's removals were resumed. Without the plugin (a build without
    // BUILD_FILE_PROVIDER) nothing is.
    void testInterruptedRemovalsMatrix_data()
    {
        QTest::addColumn<QStringList>("marked");

        const QStringList kinds = {QStringLiteral("none"), QStringLiteral("classic"), QStringLiteral("loaded"), QStringLiteral("kept"),
            QStringLiteral("loadedAndKept")};
        QTest::newRow("no marks") << QStringList();
        QTest::newRow("every account marked") << kinds;
        for (const auto &kind : kinds) {
            QTest::addRow("only %s marked", qPrintable(kind)) << QStringList{kind};
        }
        QTest::newRow("loaded and kept marked") << QStringList{QStringLiteral("loaded"), QStringLiteral("loadedAndKept")};
        QTest::newRow("none and classic marked") << QStringList{QStringLiteral("none"), QStringLiteral("classic")};
    }

    void testInterruptedRemovalsMatrix()
    {
        QFETCH(QStringList, marked);
        const bool pluginAvailable = VfsPluginManager::instance().isVfsPluginAvailable(Vfs::MacFileProvider);
        FolderMan *folderMan = TestUtils::folderMan();
        QVERIFY(folderMan->folders().isEmpty());

        struct Kind
        {
            QString name;
            AccountStateRaii state{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
            bool loadedFileProvider = false;
            bool keptDefinition = false;
            QTemporaryDir dir = TestUtils::createTempDir();
        };
        std::vector<Kind> accounts;
        for (const auto &name : {QStringLiteral("none"), QStringLiteral("classic"), QStringLiteral("loaded"), QStringLiteral("kept"), QStringLiteral("loadedAndKept")}) {
            accounts.emplace_back();
            accounts.back().name = name;
            // a File Provider folder can only be made with the plugin
            if (!pluginAvailable && (name == QLatin1String("loaded") || name == QLatin1String("loadedAndKept"))) {
                accounts.pop_back();
                continue;
            }
            accounts.back().state = createDummyAccount();
            accounts.back().loadedFileProvider = name == QLatin1String("loaded") || name == QLatin1String("loadedAndKept");
            accounts.back().keptDefinition = name == QLatin1String("kept") || name == QLatin1String("loadedAndKept");
        }

        // the configuration the launch finds
        for (auto &kind : accounts) {
            Account *account = kind.state->account();
            if (kind.name == QLatin1String("classic")) {
                QVERIFY(kind.dir.isValid());
                saveDefinition(account, TestUtils::createDummyFolderDefinition(account, kind.dir.path()));
            }
            if (kind.loadedFileProvider) {
                // as the user adds it: saved with the stub as its path
                FolderMan::SyncConnectionDescription description;
                description.davUrl = account->davUrl();
                description.spaceId = QStringLiteral("space-loaded");
                description.remotePath = QStringLiteral("/");
                description.displayName = QStringLiteral("Loaded");
                description.useVirtualFiles = true;
                description.sortPriority = 0;
                folderMan->addFolderFromGui(kind.state.get(), description);
                QVERIFY(folderMan->folder(account->uuid(), QStringLiteral("space-loaded")));
            }
            if (kind.keptDefinition) {
                // no journal path, as if the plugin had been missing at the last launch
                FolderDefinition kept(account->davUrl(), QStringLiteral("space-kept"), QStringLiteral("Kept"));
                kept.setVirtualFilesMode(Vfs::MacFileProvider);
                kept.setLocalPath(expectedStubPath(account->uuid(), kept.id()));
                saveDefinition(account, kept);
            }
            if (marked.contains(kind.name)) {
                auto settings = ConfigFile::makeQSettings();
                settings.setValue(QStringLiteral("FileProvider/%1/removingSpaces").arg(account->uuid().toString(QUuid::WithoutBraces)), QStringList{QStringLiteral("space-gone")});
            }
        }

        // the launch
        folderMan->shutdown();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(folderMan->setupFoldersFromConfig().has_value());
        folderMan->setSyncEnabled(true);
        QTest::qWait(20);

        for (auto &kind : accounts) {
            const QUuid uuid = kind.state->account()->uuid();
            const QString key = QStringLiteral("FileProvider/%1/removingSpaces").arg(uuid.toString(QUuid::WithoutBraces));
            const bool hasMark = ConfigFile::makeQSettings().contains(key);
            const auto folders = folderMan->foldersForAccount(uuid);
            const bool hasFileProviderFolder = std::any_of(folders.cbegin(), folders.cend(), [](Folder *f) { return f->definition().virtualFilesMode() == Vfs::MacFileProvider; });
            // the launch loaded what it can
            QCOMPARE(hasFileProviderFolder, kind.loadedFileProvider);
            QCOMPARE(bool(folderMan->folder(uuid, QStringLiteral("space-kept"))), false);
            QCOMPARE(folderMan->accountUsesFileProvider(uuid), kind.loadedFileProvider || kind.keptDefinition);
            if (kind.name == QLatin1String("classic")) {
                QCOMPARE(folderMan->foldersForAccount(uuid).size(), 1);
            }

            if (!marked.contains(kind.name)) {
                QVERIFY2(!hasMark, qPrintable(kind.name + QStringLiteral(": a mark appeared")));
                continue;
            }
            // The launch finishes them exactly for an account with no File Provider folder, loaded or kept, and only where the
            // plugin is. A loaded folder finishes them itself, once its domain is set up (also next to a kept definition: only
            // the Spaces that are gone from the store); the mark can't tell the two apart, so the launch's part for it is
            // not told here.
            const bool resumed = pluginAvailable && (kind.loadedFileProvider || (!kind.keptDefinition));
            QVERIFY2(hasMark == !resumed, qPrintable(QStringLiteral("%1: mark %2, plugin %3").arg(kind.name, hasMark ? "kept" : "dropped", pluginAvailable ? "available" : "missing")));
        }

        for (auto &kind : accounts) {
            for (Folder *f : folderMan->foldersForAccount(kind.state->account()->uuid())) {
                folderMan->removeFolderFromGui(f);
            }
        }
        accounts.clear();
        QTest::qWait(20);
    }

    // The availability shown is reused for availabilityCacheTime, but not past the end of a "Free up space" that failed for some
    // of the files: others were removed, so what is downloaded changed (the cache time is far longer than the test)
    void testEvictionFailureRefreshesAvailability()
    {
#ifndef OC_TEST_EXPECTS_FILE_PROVIDER
        QSKIP("the test needs the macOS File Provider plugin's classes (BUILD_FILE_PROVIDER)");
#else
        FolderMan *folderMan = TestUtils::folderMan();
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeFileProviderAccount(accountState, {QStringLiteral("space-a")}, /*refuseSpaces=*/false, /*connect=*/true,
            {QStringLiteral("space-a/a.txt"), QStringLiteral("space-a/b.txt")});
        if (QTest::currentTestFailed()) {
            return;
        }
        Folder *folder = folderMan->folder(accountState->account()->uuid(), QStringLiteral("space-a"));
        QTRY_VERIFY(folder->vfs().availability(QString()));
        const auto cacheTime = AccountFoldersController::availabilityCacheTime;
        AccountFoldersController::availabilityCacheTime = std::chrono::hours(1);
        auto restoreCacheTime = qScopeGuard([cacheTime] { AccountFoldersController::availabilityCacheTime = cacheTime; });

        const QStringList files = materializeSpaceFiles(folder);
        QCOMPARE(files.size(), 2);
        Page page(accountState.get());
        QVERIFY(page.select(folder));
        auto *availability = page.action(QStringLiteral("availabilityAction"));
        const QString downloaded = Utility::enumToDisplayName(*folder->vfs().availability(QString()));
        QVERIFY(downloaded != Utility::enumToDisplayName(VfsItemAvailability::AllDehydrated));
        QCOMPARE(availability->text(), downloaded);

        // the files go from this computer (the system tells the extension) and some removal fails (the plugin reports it): the
        // text is the same until it does
        auto *backend = domainControllerOf(folder);
        QVERIFY(backend);
        backend->materializedItemsChanged({}, /*isLastBatch=*/true, [] { });
        const QString nothing = Utility::enumToDisplayName(*folder->vfs().availability(QString()));
        QVERIFY(nothing != downloaded);
        Q_EMIT page.menu()->aboutToShow();
        QCOMPARE(availability->text(), downloaded);

        QVERIFY(reportEvictionsFailed(folder, folder->spaceId(), QString(), 1));
        QCOMPARE(page.view.findChildren<QMessageBox *>().size(), 1);
        Q_EMIT page.menu()->aboutToShow();
        QCOMPARE(availability->text(), nothing);

        for (auto *box : page.view.findChildren<QMessageBox *>()) {
            box->close();
        }
        QTRY_VERIFY(page.view.findChildren<QMessageBox *>().isEmpty());
        folderMan->removeFolderFromGui(folder);
#endif
    }

    // The edges of availabilityCacheTime: not cached at 0, reused within the time, read again once it is over
    void testAvailabilityCacheTime()
    {
#ifndef OC_TEST_EXPECTS_FILE_PROVIDER
        QSKIP("the test needs the macOS File Provider plugin's classes (BUILD_FILE_PROVIDER)");
#else
        FolderMan *folderMan = TestUtils::folderMan();
        AccountStateRaii accountState{nullptr, &TestUtils::TestUtilsPrivate::accountStateDeleter};
        makeFileProviderAccount(accountState, {QStringLiteral("space-a")}, /*refuseSpaces=*/false, /*connect=*/true,
            {QStringLiteral("space-a/a.txt"), QStringLiteral("space-a/b.txt")});
        if (QTest::currentTestFailed()) {
            return;
        }
        Folder *folder = folderMan->folder(accountState->account()->uuid(), QStringLiteral("space-a"));
        QTRY_VERIFY(folder->vfs().availability(QString()));
        const auto cacheTime = AccountFoldersController::availabilityCacheTime;
        auto restoreCacheTime = qScopeGuard([cacheTime] { AccountFoldersController::availabilityCacheTime = cacheTime; });
        const auto text = [&] { return Utility::enumToDisplayName(*folder->vfs().availability(QString())); };
        auto *backend = domainControllerOf(folder);
        QVERIFY(backend);
        const QString dehydrated = text();

        // read when the menu is built: only the page's own cache is under test, the folder's states stay as they are
        const auto shown = [](Page &page) {
            Q_EMIT page.menu()->aboutToShow();
            return page.action(QStringLiteral("availabilityAction"))->text();
        };

        // 0: never reused
        AccountFoldersController::availabilityCacheTime = std::chrono::milliseconds(0);
        {
            Page page(accountState.get());
            QVERIFY(page.select(folder));
            QCOMPARE(shown(page), dehydrated);
            QCOMPARE(materializeSpaceFiles(folder).size(), 2);
            QVERIFY(text() != dehydrated);
            QCOMPARE(shown(page), text());
            backend->materializedItemsChanged({}, /*isLastBatch=*/true, [] { });
            QCOMPARE(shown(page), dehydrated);
        }

        // 300 ms: reused within it, read again after it
        AccountFoldersController::availabilityCacheTime = std::chrono::milliseconds(300);
        {
            Page page(accountState.get());
            QVERIFY(page.select(folder));
            QCOMPARE(shown(page), dehydrated);
            QCOMPARE(materializeSpaceFiles(folder).size(), 2);
            const QString downloaded = text();
            QVERIFY(downloaded != dehydrated);
            // well inside the time (the changes above take a few ms)
            QCOMPARE(shown(page), dehydrated);
            QTest::qWait(500);
            QCOMPARE(shown(page), downloaded);
            // and the new reading is cached again
            backend->materializedItemsChanged({}, /*isLastBatch=*/true, [] { });
            QCOMPARE(shown(page), downloaded);
            QTest::qWait(500);
            QCOMPARE(shown(page), dehydrated);
        }
        folderMan->removeFolderFromGui(folder);
#endif
    }
};

QTEST_MAIN(TestAccountFoldersController)
#include "testaccountfolderscontroller.moc"
