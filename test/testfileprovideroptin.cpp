// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include <QDir>
#include <QLineEdit>
#include <QPushButton>
#include <QRadioButton>
#include <QSignalSpy>
#include <QWizardPage>
#include <QtTest>

#include "common/vfs.h"
#include "folderwizard/folderwizard.h"
#include "newaccountwizard/advancedsettingspagecontroller.h"
#include "newaccountwizard/newaccountmodel.h"
#include "theme.h"

#include "testutils/testutils.h"

using namespace OCC;

namespace {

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

}

class TestFileProviderOptIn : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        // the page suggests and validates the download location with the folder manager
        QVERIFY(TestUtils::folderMan());
    }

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

    void testFolderWizardUsesFileProvider_data()
    {
        QTest::addColumn<Vfs::Mode>("mode");
        QTest::addColumn<bool>("themeForcesVfs");
        QTest::addColumn<bool>("accountUsesFileProvider");
        QTest::addColumn<bool>("usesFileProvider");

        QTest::newRow("off") << Vfs::Off << true << true << false;
        QTest::newRow("cfapi") << Vfs::WindowsCfApi << true << true << false;
        // a classic account on macOS stays classic, with local path and selective sync pages
        QTest::newRow("file provider, classic account") << Vfs::MacFileProvider << false << false << false;
        QTest::newRow("file provider, file provider account") << Vfs::MacFileProvider << false << true << true;
        QTest::newRow("file provider, theme forces vfs") << Vfs::MacFileProvider << true << false << true;
    }

    void testFolderWizardUsesFileProvider()
    {
        QFETCH(Vfs::Mode, mode);
        QFETCH(bool, themeForcesVfs);
        QFETCH(bool, accountUsesFileProvider);

        QTEST(FolderWizard::usesFileProvider(mode, themeForcesVfs, accountUsesFileProvider), "usesFileProvider");
    }
};

QTEST_MAIN(TestFileProviderOptIn)
#include "testfileprovideroptin.moc"
