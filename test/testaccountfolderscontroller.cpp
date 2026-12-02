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

/** Plays the extension: lists the Space's root folder, then reports every file in it downloaded (materialised). Returns
 * their ids; empty on failure.
 */
QStringList materializeSpaceFiles(Folder *folder)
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
    backend->materializedItemsChanged(fileIds, /*isLastBatch=*/true, [] { });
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

        // the availability is cached: a change behind the controller's back shows once the folder's state changes
        const auto cacheTime = AccountFoldersController::availabilityCacheTime;
        AccountFoldersController::availabilityCacheTime = std::chrono::hours(1);
        auto restoreCacheTime = qScopeGuard([cacheTime] { AccountFoldersController::availabilityCacheTime = cacheTime; });
        Page page(accountState.get());
        QVERIFY(page.select(folder));
        auto *availability = page.action(QStringLiteral("availabilityAction"));
        QCOMPARE(availability->text(), Utility::enumToDisplayName(VfsItemAvailability::AllDehydrated));
        QCOMPARE(materializeSpaceFiles(folder).size(), 2);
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
};

QTEST_MAIN(TestAccountFoldersController)
#include "testaccountfolderscontroller.moc"
