// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLineEdit>
#include <QPushButton>
#include <QRadioButton>
#include <QSignalSpy>
#include <QWizardPage>
#include <QtTest>

#include "accountmanager.h"
#include "accountstate.h"
#include "common/vfs.h"
#include "configfile.h"
#include "folderman.h"
#include "folderwizard/folderwizard.h"
#include "graphapi/spacesmanager.h"
#include "newaccountwizard/advancedsettingspagecontroller.h"
#include "newaccountwizard/newaccountmodel.h"
#include "theme.h"

#include "testutils/testutils.h"

#include <syncenginetestutils.h>

using namespace OCC;

namespace {

const char testRootEnv[] = "OWNCLOUD_FILEPROVIDER_TEST_ROOT";

Vfs::Mode preferredMode()
{
    return VfsPluginManager::instance().preferredVfsModeForNewFolders();
}

// the page's widgets, found by object name
struct AdvancedSettingsPage
{
    explicit AdvancedSettingsPage(QWizardPage *page)
        : vfsButton(page->findChild<QRadioButton *>(QStringLiteral("VfsRadioButton")))
        , syncAllButton(page->findChild<QRadioButton *>(QStringLiteral("SyncAllRadioButton")))
        , selectiveSyncButton(page->findChild<QRadioButton *>(QStringLiteral("SelectiveSyncRadioButton")))
        , rootDirEdit(page->findChild<QLineEdit *>(QStringLiteral("RootDirEdit")))
        , browseButton(page->findChild<QPushButton *>(QStringLiteral("BrowseButton")))
    {
    }

    bool isValid() const { return vfsButton && syncAllButton && selectiveSyncButton && rootDirEdit && browseButton; }

    QRadioButton *vfsButton;
    QRadioButton *syncAllButton;
    QRadioButton *selectiveSyncButton;
    QLineEdit *rootDirEdit;
    QPushButton *browseButton;
};

// runs validate() and returns the result it emitted, a default result if it emitted none
std::pair<bool, AdvancedSettingsResult> validate(AdvancedSettingsPageController &controller)
{
    QSignalSpy spy(&controller, &AdvancedSettingsPageController::success);
    const bool ok = controller.validate();
    if (spy.count() != 1) {
        return {ok, {}};
    }
    return {ok, spy.first().first().value<AdvancedSettingsResult>()};
}

// a model that is complete except, maybe, for its sync info
void fillAuthInfo(NewAccountModel &model)
{
    const QUrl url(QStringLiteral("https://cloud.example.com"));
    model.setServerUrl(url);
    model.setDavUser(QStringLiteral("admin"));
    model.setAuthToken(QStringLiteral("token"));
    model.setRefreshToken(QStringLiteral("refresh"));
    model.setCapabilities(Capabilities(url, TestUtils::testCapabilities()));
}

QString accountFlagKey(const QString &groupIndex)
{
    return QStringLiteral("Accounts/%1/virtualFilesMode").arg(groupIndex);
}

QVariant accountFlag(const QString &groupIndex)
{
    return ConfigFile::makeQSettings().value(accountFlagKey(groupIndex));
}

// Serves GET /graph/v1.0/me/drives with one project drive per id, so the account's SpacesManager gets real spaces
bool serveDrives(Account *account, const QStringList &spaceIds)
{
    auto *am = dynamic_cast<FakeAM *>(account->accessManager());
    if (!am) {
        return false;
    }
    QJsonArray value;
    for (const auto &id : spaceIds) {
        const QUrl webDavUrl = Utility::concatUrlPath(account->url(), QStringLiteral("/dav/spaces/") + id);
        value.append(QJsonObject{{QStringLiteral("id"), id}, {QStringLiteral("name"), id}, {QStringLiteral("driveType"), QStringLiteral("project")},
            {QStringLiteral("root"),
                QJsonObject{{QStringLiteral("id"), id}, {QStringLiteral("eTag"), QStringLiteral("\"%1\"").arg(id)},
                    {QStringLiteral("webDavUrl"), webDavUrl.toString()}}}});
    }
    const QByteArray json = QJsonDocument(QJsonObject{{QStringLiteral("value"), value}}).toJson();
    am->setOverride([am, json](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
        if (op == QNetworkAccessManager::GetOperation && request.url().path().endsWith(QLatin1String("/graph/v1.0/me/drives"))) {
            return new FakePayloadReply(op, request, json, am);
        }
        return nullptr;
    });
    return true;
}

// what the folder wizard would hand to FolderMan for the space
FolderMan::SyncConnectionDescription wizardDescription(Account *account, const QString &spaceId, const FolderWizard::Setup &setup)
{
    FolderMan::SyncConnectionDescription description{Utility::concatUrlPath(account->url(), QStringLiteral("/dav/spaces/") + spaceId), spaceId,
        QStringLiteral("/somewhere/local"), QString(), spaceId, false, 0, {QStringLiteral("excluded/")}};
    return setup.useFileProvider ? FolderWizard::fileProviderResult(description) : description;
}

}

class TestFileProviderOptIn : public QObject
{
    Q_OBJECT

private:
    // plays the File Provider domain: File Provider folders start on a plain directory below it, never on the real one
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
        // the page suggests and validates the download location with the folder manager
        QVERIFY(TestUtils::folderMan());
    }

    void cleanupTestCase() { qunsetenv(testRootEnv); }

    void testSyncOptions_data()
    {
        QTest::addColumn<Vfs::Mode>("mode");
        QTest::addColumn<bool>("themeForcesVfs");
        QTest::addColumn<bool>("vfsIsAvailable");
        QTest::addColumn<bool>("forceVfs");
        QTest::addColumn<int>("defaultSyncType");

        QTest::newRow("off") << Vfs::Off << false << false << false << int(NewAccount::SyncType::SYNC_ALL);
        QTest::newRow("off, theme forces vfs") << Vfs::Off << true << false << false << int(NewAccount::SyncType::SYNC_ALL);
        QTest::newRow("cfapi") << Vfs::WindowsCfApi << false << true << false << int(NewAccount::SyncType::USE_VFS);
        QTest::newRow("cfapi, theme forces vfs") << Vfs::WindowsCfApi << true << true << true << int(NewAccount::SyncType::USE_VFS);
        // opt-in: offered, not preselected
        QTest::newRow("file provider") << Vfs::MacFileProvider << false << true << false << int(NewAccount::SyncType::SYNC_ALL);
        QTest::newRow("file provider, theme forces vfs") << Vfs::MacFileProvider << true << true << true << int(NewAccount::SyncType::USE_VFS);
    }

    void testSyncOptions()
    {
        QFETCH(Vfs::Mode, mode);
        QFETCH(bool, themeForcesVfs);

        const auto options = AdvancedSettingsPageController::syncOptions(mode, themeForcesVfs);
        QTEST(options.vfsIsAvailable, "vfsIsAvailable");
        QTEST(options.forceVfs, "forceVfs");
        QTEST(int(options.defaultSyncType), "defaultSyncType");
    }

    // the page as built with the plugins of this build: identical to before the File Provider unless its plugin is there
    void testDefaultPage()
    {
        QWizardPage wizardPage;
        AdvancedSettingsPageController controller(&wizardPage, nullptr);
        const AdvancedSettingsPage page(&wizardPage);
        QVERIFY(page.isValid());

        const bool themeForcesVfs = Theme::instance()->forceVirtualFilesOption();
        const auto expected = AdvancedSettingsPageController::syncOptions(preferredMode(), themeForcesVfs);
        const auto defaults = controller.defaultResult();
        QCOMPARE(int(defaults.syncType), int(expected.defaultSyncType));
        QCOMPARE(page.vfsButton->isHidden(), !expected.vfsIsAvailable);

        const bool forcedFileProvider = preferredMode() == Vfs::MacFileProvider && themeForcesVfs;
        // a forced File Provider needs no download location, everything else starts with the suggested one
        QCOMPARE(defaults.syncRoot.isEmpty(), forcedFileProvider);
        QCOMPARE(page.browseButton->isEnabled(), !forcedFileProvider);
        QCOMPARE(page.rootDirEdit->isEnabled(), !forcedFileProvider);

        const auto [ok, result] = validate(controller);
        QVERIFY(ok);
        QCOMPARE(int(result.syncType), int(defaults.syncType));
        QCOMPARE(result.syncRoot, defaults.syncRoot);
    }

    void testMacDefaultIsSyncAll()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        if (Theme::instance()->forceVirtualFilesOption()) {
            QSKIP("the theme forces virtual files");
        }

        QWizardPage wizardPage;
        AdvancedSettingsPageController controller(&wizardPage, nullptr);
        const AdvancedSettingsPage page(&wizardPage);
        QVERIFY(page.isValid());

        // offered, but not preselected
        QVERIFY(!page.vfsButton->isHidden());
        QVERIFY(page.vfsButton->isEnabled());
        QVERIFY(!page.syncAllButton->isHidden());
        QVERIFY(page.syncAllButton->isChecked());
        QCOMPARE(int(controller.defaultResult().syncType), int(NewAccount::SyncType::SYNC_ALL));
        QVERIFY(!controller.defaultResult().syncRoot.isEmpty());
    }

    void testSelectingFileProviderNeedsNoSyncRoot()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        if (Theme::instance()->forceVirtualFilesOption()) {
            QSKIP("the theme forces virtual files");
        }

        QWizardPage wizardPage;
        AdvancedSettingsPageController controller(&wizardPage, nullptr);
        const AdvancedSettingsPage page(&wizardPage);
        QVERIFY(page.isValid());
        QVERIFY(page.browseButton->isEnabled());

        page.vfsButton->click();
        // no local folder to pick
        QVERIFY(!page.browseButton->isEnabled());
        QVERIFY(!page.rootDirEdit->isEnabled());

        const auto [vfsOk, vfsResult] = validate(controller);
        QVERIFY(vfsOk);
        QCOMPARE(int(vfsResult.syncType), int(NewAccount::SyncType::USE_VFS));
        QVERIFY(vfsResult.syncRoot.isEmpty());

        // and back: syncing everything needs the download location again
        page.syncAllButton->click();
        QVERIFY(page.browseButton->isEnabled());
        QVERIFY(page.rootDirEdit->isEnabled());
        const auto [syncAllOk, syncAllResult] = validate(controller);
        QVERIFY(syncAllOk);
        QCOMPARE(int(syncAllResult.syncType), int(NewAccount::SyncType::SYNC_ALL));
        QCOMPARE(syncAllResult.syncRoot, page.rootDirEdit->text());
        QVERIFY(!syncAllResult.syncRoot.isEmpty());
    }

    void testFailedRootEditOnlyBlocksWhatUsesTheRoot()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        if (Theme::instance()->forceVirtualFilesOption()) {
            QSKIP("the theme forces virtual files");
        }

        QWizardPage wizardPage;
        AdvancedSettingsPageController controller(&wizardPage, nullptr);
        const AdvancedSettingsPage page(&wizardPage);
        QVERIFY(page.isValid());

        // the user directory is never accepted as the sync root: the edit is reset, and blocks finishing once
        page.rootDirEdit->setText(QDir::homePath());
        Q_EMIT page.rootDirEdit->editingFinished();
        QVERIFY(page.rootDirEdit->text() != QDir::homePath());
        QVERIFY(!validate(controller).first);

        // virtual files of the File Provider don't use the download location
        page.vfsButton->click();
        const auto [ok, result] = validate(controller);
        QVERIFY(ok);
        QCOMPARE(int(result.syncType), int(NewAccount::SyncType::USE_VFS));
        QVERIFY(result.syncRoot.isEmpty());

        // as before for the sync types that use it
        page.syncAllButton->click();
        QVERIFY(!validate(controller).first);
    }

    void testModelSyncRootRule_data()
    {
        QTest::addColumn<int>("syncType");
        QTest::addColumn<bool>("hasSyncRoot");
        QTest::addColumn<bool>("complete");

        const bool fileProvider = preferredMode() == Vfs::MacFileProvider;
        QTest::newRow("sync all with root") << int(NewAccount::SyncType::SYNC_ALL) << true << true;
        QTest::newRow("sync all without root") << int(NewAccount::SyncType::SYNC_ALL) << false << false;
        QTest::newRow("vfs with root") << int(NewAccount::SyncType::USE_VFS) << true << true;
        // the File Provider presents the files in its own domain
        QTest::newRow("vfs without root") << int(NewAccount::SyncType::USE_VFS) << false << fileProvider;
        QTest::newRow("selective sync with root") << int(NewAccount::SyncType::SELECTIVE_SYNC) << true << false;
        QTest::newRow("selective sync without root") << int(NewAccount::SyncType::SELECTIVE_SYNC) << false << true;
        QTest::newRow("none") << int(NewAccount::SyncType::NONE) << true << false;
    }

    void testModelSyncRootRule()
    {
        QFETCH(int, syncType);
        QFETCH(bool, hasSyncRoot);

        NewAccountModel model(nullptr);
        fillAuthInfo(model);
        model.setSyncType(static_cast<NewAccount::SyncType>(syncType));
        if (hasSyncRoot) {
            model.setDefaultSyncRoot(QDir::homePath() + QStringLiteral("/ownCloud"));
        }
        QTEST(model.isComplete(), "complete");
    }

    void testFolderWizardSetup_data()
    {
        QTest::addColumn<Vfs::Mode>("mode");
        QTest::addColumn<bool>("themeForcesVfs");
        QTest::addColumn<bool>("accountUsesFileProvider");
        QTest::addColumn<bool>("useFileProvider");
        QTest::addColumn<bool>("showLocalPathPage");
        QTest::addColumn<bool>("showSelectiveSyncPage");
        QTest::addColumn<Vfs::Mode>("localVfsMode");
        QTest::addColumn<bool>("fileProviderUnavailable");

        // as before the File Provider
        QTest::newRow("off") << Vfs::Off << false << false << false << true << true << Vfs::Off << false;
        QTest::newRow("off, theme forces vfs") << Vfs::Off << true << false << false << true << true << Vfs::Off << false;
        QTest::newRow("cfapi") << Vfs::WindowsCfApi << false << false << false << true << true << Vfs::WindowsCfApi << false;
        QTest::newRow("cfapi, theme forces vfs") << Vfs::WindowsCfApi << true << false << false << true << false << Vfs::WindowsCfApi << false;
        // the account decides, never mixed
        QTest::newRow("file provider, classic account") << Vfs::MacFileProvider << false << false << false << true << true << Vfs::Off << false;
        // the theme applies when the account is created only
        QTest::newRow("file provider, classic account, theme forces vfs") << Vfs::MacFileProvider << true << false << false << true << true << Vfs::Off << false;
        QTest::newRow("file provider account") << Vfs::MacFileProvider << false << true << true << false << false << Vfs::Off << false;
        QTest::newRow("file provider account, theme forces vfs") << Vfs::MacFileProvider << true << true << true << false << false << Vfs::Off << false;
        // the File Provider plugin is gone: no classic folder in the account, no folder at all
        QTest::newRow("file provider account, plugin missing") << Vfs::Off << false << true << false << false << false << Vfs::Off << true;
        QTest::newRow("file provider account, plugin missing, theme forces vfs") << Vfs::Off << true << true << false << false << false << Vfs::Off << true;
        QTest::newRow("file provider account, cfapi only") << Vfs::WindowsCfApi << false << true << false << false << false << Vfs::Off << true;
    }

    void testFolderWizardSetup()
    {
        QFETCH(Vfs::Mode, mode);
        QFETCH(bool, themeForcesVfs);
        QFETCH(bool, accountUsesFileProvider);

        const auto setup = FolderWizard::setup(mode, themeForcesVfs, accountUsesFileProvider);
        QTEST(setup.useFileProvider, "useFileProvider");
        QTEST(setup.showLocalPathPage, "showLocalPathPage");
        QTEST(setup.showSelectiveSyncPage, "showSelectiveSyncPage");
        QTEST(setup.localVfsMode, "localVfsMode");
        QTEST(setup.fileProviderUnavailable, "fileProviderUnavailable");
    }

    void testFolderWizardFileProviderResult()
    {
        const FolderMan::SyncConnectionDescription chosen{QUrl(QStringLiteral("https://cloud.example.com/dav/spaces/space")), QStringLiteral("space"),
            QStringLiteral("/somewhere/local"), QString(), QStringLiteral("Space"), false, 7, {QStringLiteral("excluded/")}};

        const auto result = FolderWizard::fileProviderResult(chosen);
        QVERIFY(result.useVirtualFiles);
        QVERIFY(result.localPath.isEmpty());
        QVERIFY(result.selectiveSyncBlackList.isEmpty());
        // the rest is the space's
        QCOMPARE(result.davUrl, chosen.davUrl);
        QCOMPARE(result.spaceId, chosen.spaceId);
        QCOMPARE(result.displayName, chosen.displayName);
        QCOMPARE(result.sortPriority, chosen.sortPriority);
    }

    void testAccountFlagIsPersisted()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        FolderMan *folderMan = TestUtils::folderMan();

        // a new account is a classic one
        QVERIFY(!folderMan->accountUsesFileProvider(account->uuid()));
        QVERIFY(!accountFlag(account->groupIndex()).isValid());

        folderMan->setAccountUsesFileProvider(accountState.get(), true);
        QCOMPARE(accountFlag(account->groupIndex()).toString(), QStringLiteral("macfileprovider"));

        // saving the account keeps it, it's read back from the settings
        AccountManager::instance()->saveAccount(account);
        AccountManager::instance()->save();
        QCOMPARE(accountFlag(account->groupIndex()).toString(), QStringLiteral("macfileprovider"));
        QVERIFY(folderMan->accountUsesFileProvider(account->uuid()));

        folderMan->setAccountUsesFileProvider(accountState.get(), false);
        QVERIFY(!accountFlag(account->groupIndex()).isValid());
        QVERIFY(!folderMan->accountUsesFileProvider(account->uuid()));
    }

    void testDeletingTheAccountRemovesTheFlag()
    {
        auto accountState = createDummyAccount();
        const QString groupIndex = accountState->account()->groupIndex();
        AccountManager::instance()->saveAccount(accountState->account());
        TestUtils::folderMan()->setAccountUsesFileProvider(accountState.get(), true);
        QVERIFY(accountFlag(groupIndex).isValid());

        AccountManager::instance()->deleteAccount(accountState.release());
        QVERIFY(!accountFlag(groupIndex).isValid());
    }

    void testInitialFoldersPersistTheFlagAndItOutlivesTheSpaces()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }

        auto accountState = createDummyAccountWithFileSupport({});
        Account *account = accountState->account();
        FolderMan *folderMan = TestUtils::folderMan();
        QVERIFY(serveDrives(account, {QStringLiteral("space-a"), QStringLiteral("space-b")}));

        // the new account wizard's "virtual files": all spaces get File Provider folders, and the account remembers it
        folderMan->setUpInitialSyncFolders(accountState.get(), true);
        Q_EMIT account->credentialsFetched();
        QTRY_VERIFY(folderMan->folder(account->uuid(), QStringLiteral("space-a")));
        QTRY_VERIFY(folderMan->folder(account->uuid(), QStringLiteral("space-b")));
        QCOMPARE(folderMan->folder(account->uuid(), QStringLiteral("space-a"))->definition().virtualFilesMode(), Vfs::MacFileProvider);
        QCOMPARE(accountFlag(account->groupIndex()).toString(), QStringLiteral("macfileprovider"));

        // the user removes every space
        for (Folder *f : folderMan->foldersForAccount(account->uuid())) {
            QTRY_VERIFY(f->isReady());
            folderMan->removeFolderFromGui(f);
        }
        QVERIFY(folderMan->foldersForAccount(account->uuid()).isEmpty());

        // still a File Provider account: the folder wizard has no local path page, the added space is a File Provider folder
        QVERIFY(folderMan->accountUsesFileProvider(account->uuid()));
        const auto setup = FolderWizard::setup(preferredMode(), Theme::instance()->forceVirtualFilesOption(), true);
        QVERIFY(setup.useFileProvider);
        QVERIFY(!setup.showLocalPathPage);
        QVERIFY(!setup.showSelectiveSyncPage);
        folderMan->addFolderFromGui(accountState.get(), wizardDescription(account, QStringLiteral("space-a"), setup));
        Folder *added = folderMan->folder(account->uuid(), QStringLiteral("space-a"));
        QVERIFY(added);
        QCOMPARE(added->definition().virtualFilesMode(), Vfs::MacFileProvider);
        QVERIFY(!added->vfs().usesSyncEngine());
        QTRY_VERIFY(added->isReady());
        folderMan->removeFolderFromGui(added);
    }

    void testLegacyAccountGetsTheFlag()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }

        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        FolderMan *folderMan = TestUtils::folderMan();

        // a File Provider folder from before the account key
        folderMan->addFolderFromGui(accountState.get(), wizardDescription(account, QStringLiteral("space-legacy"), FolderWizard::Setup{true, false, false}));
        Folder *folder = folderMan->folder(account->uuid(), QStringLiteral("space-legacy"));
        QVERIFY(folder);
        QCOMPARE(folder->definition().virtualFilesMode(), Vfs::MacFileProvider);
        QVERIFY(!accountFlag(account->groupIndex()).isValid());

        QVERIFY(folderMan->accountUsesFileProvider(account->uuid()));
        QCOMPARE(accountFlag(account->groupIndex()).toString(), QStringLiteral("macfileprovider"));

        // and it stays when the folder goes
        QTRY_VERIFY(folder->isReady());
        folderMan->removeFolderFromGui(folder);
        QVERIFY(folderMan->accountUsesFileProvider(account->uuid()));
    }

    void testClassicAccountStaysClassic()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        FolderMan *folderMan = TestUtils::folderMan();

        // a classic folder
        auto dir = TestUtils::createTempDir();
        QVERIFY(dir.isValid());
        auto description = wizardDescription(account, QStringLiteral("space-classic"), {});
        description.localPath = dir.path() + QStringLiteral("/classic");
        folderMan->addFolderFromGui(accountState.get(), description);
        Folder *folder = folderMan->folder(account->uuid(), QStringLiteral("space-classic"));
        QVERIFY(folder);
        QCOMPARE(folder->definition().virtualFilesMode(), Vfs::Off);

        QVERIFY(!folderMan->accountUsesFileProvider(account->uuid()));
        QVERIFY(!accountFlag(account->groupIndex()).isValid());
        // a forced theme doesn't turn it into a File Provider account in the folder wizard
        const auto setup = FolderWizard::setup(preferredMode(), true, folderMan->accountUsesFileProvider(account->uuid()));
        QVERIFY(!setup.useFileProvider);
        QVERIFY(setup.showLocalPathPage);
        QVERIFY(setup.localVfsMode != Vfs::MacFileProvider);
        folderMan->removeFolderFromGui(folder);
    }

    void testKeptSpaceIsSynced()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        Account *account = accountState->account();
        FolderMan *folderMan = TestUtils::folderMan();

        // a File Provider definition the launch couldn't load (no journal path, as when the plugin is missing): kept in the settings
        FolderDefinition kept(Utility::concatUrlPath(account->url(), QStringLiteral("/dav/spaces/space-kept")), QStringLiteral("space-kept"), QStringLiteral("Kept"));
        kept.setVirtualFilesMode(Vfs::MacFileProvider);
        kept.setLocalPath(ConfigFile::configPath() + QStringLiteral("fileprovider/") + account->uuid().toString(QUuid::WithoutBraces) + QLatin1Char('/')
            + QString::fromUtf8(kept.id()) + QLatin1Char('/'));
        {
            auto settings = ConfigFile::makeQSettings();
            settings.beginGroup(QStringLiteral("Accounts/%1/Folders/%2").arg(account->groupIndex(), QString::fromUtf8(kept.id())));
            FolderDefinition::save(settings, kept);
        }
        QVERIFY(folderMan->setupFoldersFromConfig().has_value());
        QVERIFY(!folderMan->folder(account->uuid(), QStringLiteral("space-kept")));

        QVERIFY(serveDrives(account, {QStringLiteral("space-kept"), QStringLiteral("space-other")}));
        Q_EMIT account->credentialsFetched();
        QTRY_VERIFY(account->spacesManager()->space(QStringLiteral("space-kept")));
        QTRY_VERIFY(account->spacesManager()->space(QStringLiteral("space-other")));

        // the kept space is synced (the spaces list doesn't offer it), the other one isn't
        QVERIFY(folderMan->isSpaceSynced(account->spacesManager()->space(QStringLiteral("space-kept"))));
        QVERIFY(!folderMan->isSpaceSynced(account->spacesManager()->space(QStringLiteral("space-other"))));
    }

    void testFileProviderAccountGetsNoClassicFolder()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        FolderMan *folderMan = TestUtils::folderMan();
        folderMan->setAccountUsesFileProvider(accountState.get(), true);

        // what the folder wizard of a classic account would hand over
        auto dir = TestUtils::createTempDir();
        QVERIFY(dir.isValid());
        auto description = wizardDescription(account, QStringLiteral("space-classic"), {});
        description.localPath = dir.path() + QStringLiteral("/classic");
        folderMan->addFolderFromGui(accountState.get(), description);
        QVERIFY(!folderMan->folder(account->uuid(), QStringLiteral("space-classic")));
        QVERIFY(folderMan->foldersForAccount(account->uuid()).isEmpty());

        // the refusing wizard's empty result, too
        folderMan->addFolderFromGui(accountState.get(), FolderMan::SyncConnectionDescription{});
        QVERIFY(folderMan->foldersForAccount(account->uuid()).isEmpty());
    }

    // a classic account must never pick up the key: not from the spaces coming in, not from the reads that migrate legacy accounts
    void testClassicAccountNeverGetsTheKey()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        Account *account = accountState->account();
        FolderMan *folderMan = TestUtils::folderMan();

        // the launch hooks FolderMan up to the (saved) account's spaces, then a classic folder is added
        AccountManager::instance()->saveAccount(account);
        QVERIFY(folderMan->setupFoldersFromConfig().has_value());
        auto dir = TestUtils::createTempDir();
        QVERIFY(dir.isValid());
        auto description = wizardDescription(account, QStringLiteral("space-classic"), {});
        description.localPath = dir.path() + QStringLiteral("/classic");
        folderMan->addFolderFromGui(accountState.get(), description);
        QVERIFY(folderMan->folder(account->uuid(), QStringLiteral("space-classic")));

        // the account's spaces arrive, one of them synced, one new
        QVERIFY(serveDrives(account, {QStringLiteral("space-classic"), QStringLiteral("space-new")}));
        Q_EMIT account->credentialsFetched();
        QTRY_VERIFY(account->spacesManager()->space(QStringLiteral("space-new")));
        QTest::qWait(50);

        for (int i = 0; i < 2; ++i) {
            QVERIFY(!folderMan->accountUsesFileProvider(account->uuid()));
            QVERIFY(!accountFlag(account->groupIndex()).isValid());
        }
        // the new space isn't a File Provider folder
        for (Folder *f : folderMan->foldersForAccount(account->uuid())) {
            QVERIFY(f->definition().virtualFilesMode() != Vfs::MacFileProvider);
        }
        // and the folder wizard still asks for the local path
        const auto setup = FolderWizard::setup(preferredMode(), false, folderMan->accountUsesFileProvider(account->uuid()));
        QVERIFY(!setup.useFileProvider);
        QVERIFY(setup.showLocalPathPage);
        for (Folder *f : folderMan->foldersForAccount(account->uuid())) {
            QTRY_VERIFY(f->isReady());
            folderMan->removeFolderFromGui(f);
        }
    }

    // the key goes with its account only
    void testDeletingOneAccountKeepsTheOthersFlag()
    {
        auto first = createDummyAccount();
        auto second = createDummyAccount();
        const QString firstIndex = first->account()->groupIndex();
        const QString secondIndex = second->account()->groupIndex();
        QVERIFY(firstIndex != secondIndex);
        AccountManager::instance()->saveAccount(first->account());
        AccountManager::instance()->saveAccount(second->account());
        FolderMan *folderMan = TestUtils::folderMan();
        folderMan->setAccountUsesFileProvider(first.get(), true);
        folderMan->setAccountUsesFileProvider(second.get(), true);
        const QUuid secondId = second->account()->uuid();

        AccountManager::instance()->deleteAccount(first.release());
        QVERIFY(!accountFlag(firstIndex).isValid());
        QCOMPARE(accountFlag(secondIndex).toString(), QStringLiteral("macfileprovider"));
        QVERIFY(folderMan->accountUsesFileProvider(secondId));
    }

    // an account from before the key, with classic folders only: reading never writes the key, and its classic folders stay classic
    void testLegacyClassicAccountIsNotMigrated()
    {
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        FolderMan *folderMan = TestUtils::folderMan();
        auto dir = TestUtils::createTempDir();
        QVERIFY(dir.isValid());
        auto description = wizardDescription(account, QStringLiteral("space-classic"), {});
        description.localPath = dir.path() + QStringLiteral("/classic");
        folderMan->addFolderFromGui(accountState.get(), description);
        Folder *folder = folderMan->folder(account->uuid(), QStringLiteral("space-classic"));
        QVERIFY(folder);

        for (int i = 0; i < 3; ++i) {
            QVERIFY(!folderMan->accountUsesFileProvider(account->uuid()));
        }
        QVERIFY(!accountFlag(account->groupIndex()).isValid());
        // a classic account can still get classic folders
        auto second = wizardDescription(account, QStringLiteral("space-classic-2"), {});
        second.localPath = dir.path() + QStringLiteral("/classic2");
        folderMan->addFolderFromGui(accountState.get(), second);
        QVERIFY(folderMan->folder(account->uuid(), QStringLiteral("space-classic-2")));
        for (Folder *f : folderMan->foldersForAccount(account->uuid())) {
            folderMan->removeFolderFromGui(f);
        }
    }

    // the legacy migration is a one way street: the key is written by the read, and then the folders no longer matter
    void testLegacyMigrationIsStable()
    {
        if (preferredMode() != Vfs::MacFileProvider) {
            QSKIP("the macOS File Provider plugin is not available in this build");
        }
        auto accountState = createDummyAccount();
        Account *account = accountState->account();
        FolderMan *folderMan = TestUtils::folderMan();
        folderMan->addFolderFromGui(accountState.get(), wizardDescription(account, QStringLiteral("space-legacy"), FolderWizard::Setup{true, false, false}));
        Folder *folder = folderMan->folder(account->uuid(), QStringLiteral("space-legacy"));
        QVERIFY(folder);
        QVERIFY(!accountFlag(account->groupIndex()).isValid());

        QVERIFY(folderMan->accountUsesFileProvider(account->uuid()));
        QCOMPARE(accountFlag(account->groupIndex()).toString(), QStringLiteral("macfileprovider"));
        QTRY_VERIFY(folder->isReady());
        folderMan->removeFolderFromGui(folder);
        // repeated reads without any folder: same answer, same value
        for (int i = 0; i < 3; ++i) {
            QVERIFY(folderMan->accountUsesFileProvider(account->uuid()));
            QCOMPARE(accountFlag(account->groupIndex()).toString(), QStringLiteral("macfileprovider"));
        }
    }
};

QTEST_MAIN(TestFileProviderOptIn)
#include "testfileprovideroptin.moc"
