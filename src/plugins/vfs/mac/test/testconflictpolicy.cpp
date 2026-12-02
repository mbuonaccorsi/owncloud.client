// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "conflictpolicy.h"

#include "common/utility.h"
#include "configfile.h"
#include "csync_exclude.h"

#include <QFile>
#include <QtTest>

using namespace OCC;
using namespace OCC::FileProvider;
using namespace OCC::FileProvider::ConflictPolicy;

Q_DECLARE_METATYPE(OCC::FileProvider::ConflictPolicy::EditConflictAction)
Q_DECLARE_METATYPE(OCC::FileProvider::ConflictPolicy::CreateCollisionAction)
Q_DECLARE_METATYPE(OCC::FileProvider::ConflictPolicy::DeleteAction)
Q_DECLARE_METATYPE(OCC::FileProvider::ConflictPolicy::CollisionSide)

namespace {

CollisionSide fileSide(qint64 size, const QByteArray &checksum)
{
    return {false, size, checksum};
}

CollisionSide dirSide()
{
    return {true, 0, {}};
}

}

class TestConflictPolicy : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testConflictFileName_data()
    {
        QTest::addColumn<QString>("name");
        QTest::addColumn<QString>("expected");
        // 2023-11-14 22:13:20 UTC; the classic client formats the local time
        const auto stamp = Utility::qDateTimeFromTime_t(1700000000).toString(QStringLiteral("yyyy-MM-dd hhmmss"));
        QTest::newRow("extension") << QStringLiteral("a.txt") << QStringLiteral("a (conflicted copy %1).txt").arg(stamp);
        QTest::newRow("two dots") << QStringLiteral("a.tar.gz") << QStringLiteral("a.tar (conflicted copy %1).gz").arg(stamp);
        QTest::newRow("no extension") << QStringLiteral("Makefile") << QStringLiteral("Makefile (conflicted copy %1)").arg(stamp);
        QTest::newRow("hidden") << QStringLiteral(".profile") << QStringLiteral(".profile (conflicted copy %1)").arg(stamp);
        QTest::newRow("path") << QStringLiteral("dir.d/a.txt") << QStringLiteral("dir.d/a (conflicted copy %1).txt").arg(stamp);
        QTest::newRow("dotted dir, no extension") << QStringLiteral("dir.d/file") << QStringLiteral("dir.d/file (conflicted copy %1)").arg(stamp);
    }

    void testConflictFileName()
    {
        QFETCH(QString, name);
        QFETCH(QString, expected);
        const QString result = conflictFileName(name, 1700000000);
        QCOMPARE(result, expected);
        // the classic client's spelling, so both clients and the server agree
        QCOMPARE(result, Utility::makeConflictFileName(name, Utility::qDateTimeFromTime_t(1700000000)));
        QVERIFY(Utility::isConflictFile(result));
        QVERIFY(!Utility::isConflictFile(name));
    }

    void testExcludedNames_data()
    {
        QTest::addColumn<QString>("relPath");
        QTest::addColumn<bool>("isDir");
        QTest::addColumn<bool>("excluded");

        QTest::newRow(".DS_Store") << QStringLiteral(".DS_Store") << false << true;
        QTest::newRow(".DS_Store in a subdir") << QStringLiteral("a/b/.DS_Store") << false << true;
        QTest::newRow(".ds_store") << QStringLiteral(".ds_store") << false << true;
        QTest::newRow(".DS_STORE") << QStringLiteral("x/.DS_STORE") << false << true;
        QTest::newRow("Word lock") << QStringLiteral("~$report.docx") << false << true;
        QTest::newRow("Excel lock in a subdir") << QStringLiteral("d/~$sheet.xlsx") << false << true;
        QTest::newRow("LibreOffice lock") << QStringLiteral(".~lock.report.odt#") << false << true;
        QTest::newRow("AppleDouble") << QStringLiteral("._photo.jpg") << false << true;
        QTest::newRow("backup ~") << QStringLiteral("notes.txt~") << false << true;
        QTest::newRow("partial download") << QStringLiteral("big.iso.part") << false << true;
        QTest::newRow("crdownload") << QStringLiteral("big.iso.crdownload") << false << true;
        QTest::newRow("vim swap") << QStringLiteral(".notes.txt.swp") << false << true;
        QTest::newRow("Icon\\r") << QStringLiteral("Icon\r") << false << true;
        QTest::newRow("Thumbs.db") << QStringLiteral("pics/Thumbs.db") << false << true;
        QTest::newRow(".TemporaryItems dir") << QStringLiteral(".TemporaryItems") << true << true;
        QTest::newRow(".Trashes dir") << QStringLiteral(".Trashes") << true << true;
        QTest::newRow("desktop.ini") << QStringLiteral("desktop.ini") << false << true;
        QTest::newRow("journal") << QStringLiteral(".sync_1234567.db") << false << true;
        QTest::newRow("255 chars") << QString(255, QLatin1Char('n')) << false << true;
        QTest::newRow(".space dir") << QStringLiteral(".space") << true << true;
        QTest::newRow("leading slash") << QStringLiteral("/a/.DS_Store") << false << true;
        QTest::newRow("trailing slash dir") << QStringLiteral(".Trashes/") << true << true;

        QTest::newRow("plain file") << QStringLiteral("report.docx") << false << false;
        QTest::newRow("plain dir") << QStringLiteral("Documents") << true << false;
        QTest::newRow("254 chars") << QString(254, QLatin1Char('n')) << false << false;
        QTest::newRow("hidden file") << QStringLiteral(".gitignore") << false << false;
        QTest::newRow("hidden dir") << QStringLiteral("project/.git") << true << false;
        QTest::newRow("tilde inside") << QStringLiteral("a~b.txt") << false << false;
        QTest::newRow("dollar inside") << QStringLiteral("a~$b.txt") << false << false;
        QTest::newRow("lock in the name") << QStringLiteral("my~lock.txt") << false << false;
        // the list's "*.~*" covers a lock prefix after a dot
        QTest::newRow("lock prefix after a dot") << QStringLiteral("x.~lock.y") << false << true;
        QTest::newRow("DS_Store without dot") << QStringLiteral("DS_Store") << false << false;
        QTest::newRow("conflict copy") << QStringLiteral("a (conflicted copy 2026-12-01 101500).txt") << false << false;
        QTest::newRow("new-style conflict") << QStringLiteral("a_conflict-20261201-101500.txt") << false << false;
        QTest::newRow("conflict copy dir") << QStringLiteral("d/Photos (conflicted copy 2026-12-01 101500)") << true << false;
        // the patterns still apply to conflict copies' editor and partial files
        QTest::newRow("backup ~ of a conflict copy") << QStringLiteral("notes (conflicted copy 2026-12-01 101500).txt~") << false << true;
        QTest::newRow("vim swap of a conflict copy") << QStringLiteral(".notes (conflicted copy 2026-12-01 101500).txt.swp") << false << true;
        QTest::newRow("partial conflict copy") << QStringLiteral("big.iso (conflicted copy 2026-12-01 101500).part") << false << true;
        QTest::newRow("partial conflict copy in a subdir") << QStringLiteral("a/b/big.iso (conflicted copy 2026-12-01 101500).part") << false << true;
        QTest::newRow("backup ~ of a new-style conflict") << QStringLiteral("a_conflict-20261201-101500.txt~") << false << true;
        QTest::newRow("AppleDouble of a conflict copy") << QStringLiteral("._a (conflicted copy 2026-12-01 101500).txt") << false << true;
        QTest::newRow("Unicode") << QStringLiteral("Café 🍰.txt") << false << false;
        QTest::newRow("empty") << QString() << false << false;
    }

    void testExcludedNames()
    {
        QFETCH(QString, relPath);
        QFETCH(bool, isDir);
        QFETCH(bool, excluded);
        const auto excludes = createDefaultExcludes();
        QCOMPARE(isExcludedName(*excludes, relPath, isDir), excluded);
    }

    void testFixedNamesWithoutLists()
    {
        // no lists at all (e.g. unreadable): .DS_Store and Office lock files are still kept local
        ExcludedFiles none;
        QVERIFY(isExcludedName(none, QStringLiteral(".DS_Store"), false));
        QVERIFY(isExcludedName(none, QStringLiteral("d/~$x.docx"), false));
        QVERIFY(isExcludedName(none, QStringLiteral(".~lock.x.odt#"), false));
        // the list's patterns are not hard-wired
        QVERIFY(!isExcludedName(none, QStringLiteral("._photo.jpg"), false));
        QVERIFY(!isExcludedName(none, QStringLiteral("file.part"), false));
        // the built-in checks of ExcludedFiles still apply
        QVERIFY(isExcludedName(none, QString(255, QLatin1Char('n')), false));
        QVERIFY(!isExcludedName(none, QStringLiteral("a.txt"), false));
    }

    void testUserList()
    {
        // ConfigFile::setupDefaultExcludeFilePaths adds the user's list when it exists
        const QString userList = ConfigFile().excludeFile(ConfigFile::UserScope);
        QVERIFY(QDir().mkpath(QFileInfo(userList).path()));
        QFile file(userList);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write("*.secret\nbuild/\n");
        file.close();
        const auto excludes = createDefaultExcludes();
        QVERIFY(QFile::remove(userList));

        QVERIFY(isExcludedName(*excludes, QStringLiteral("keys.secret"), false));
        QVERIFY(isExcludedName(*excludes, QStringLiteral("a/keys.secret"), false));
        QVERIFY(isExcludedName(*excludes, QStringLiteral("build"), true));
        // "build/" matches directories only
        QVERIFY(!isExcludedName(*excludes, QStringLiteral("build"), false));
        QVERIFY(!isExcludedName(*excludes, QStringLiteral("secret"), false));
        // and the system list is still there
        QVERIFY(isExcludedName(*excludes, QStringLiteral("._x"), false));

        // without the user's list, its patterns are gone
        const auto plain = createDefaultExcludes();
        QVERIFY(!isExcludedName(*plain, QStringLiteral("keys.secret"), false));
    }

    void testManualPatterns()
    {
        ExcludedFiles excludes;
        excludes.addManualExclude(QStringLiteral("*.tmp"));
        excludes.addManualExclude(QStringLiteral("cache/"));
        excludes.reloadExcludeFiles();
        QVERIFY(isExcludedName(excludes, QStringLiteral("x.tmp"), false));
        QVERIFY(isExcludedName(excludes, QStringLiteral("a/b/cache"), true));
        QVERIFY(!isExcludedName(excludes, QStringLiteral("a/b/cache"), false));
        QVERIFY(!isExcludedName(excludes, QStringLiteral("x.txt"), false));
    }

    // plan §4.7 rows 1 and 2
    void testEditVersionConflict_data()
    {
        QTest::addColumn<quint64>("options");
        QTest::addColumn<EditConflictAction>("expected");
        QTest::newRow("no options") << quint64(0) << EditConflictAction::UploadConflictCopy;
        QTest::newRow("mayAlreadyExist") << ModifyOption::MayAlreadyExist << EditConflictAction::UploadConflictCopy;
        QTest::newRow("immediate upload") << ModifyOption::IsImmediateUploadRequestByPresentingApplication << EditConflictAction::UploadConflictCopy;
        QTest::newRow("failOnConflict") << ModifyOption::FailOnConflict << EditConflictAction::FailWithVersionConflict;
        QTest::newRow("failOnConflict + others")
            << (ModifyOption::FailOnConflict | ModifyOption::MayAlreadyExist | ModifyOption::IsImmediateUploadRequestByPresentingApplication)
            << EditConflictAction::FailWithVersionConflict;
    }

    void testEditVersionConflict()
    {
        QFETCH(quint64, options);
        QFETCH(EditConflictAction, expected);
        QCOMPARE(onEditVersionConflict(options), expected);
    }

    // plan §4.7 row 3
    void testCreateCollision_data()
    {
        QTest::addColumn<quint64>("options");
        QTest::addColumn<CollisionSide>("local");
        QTest::addColumn<CollisionSide>("server");
        QTest::addColumn<CreateCollisionAction>("expected");

        const auto adopt = CreateCollisionAction::AdoptServerItem;
        const auto collide = CreateCollisionAction::FailWithFilenameCollision;
        const quint64 mayExist = CreateOption::MayAlreadyExist;

        QTest::newRow("same content") << quint64(0) << fileSide(5, "SHA1:abc") << fileSide(5, "SHA1:abc") << adopt;
        QTest::newRow("same content, hex case") << quint64(0) << fileSide(5, "SHA1:ABC") << fileSide(5, "SHA1:abc") << adopt;
        QTest::newRow("different checksum") << quint64(0) << fileSide(5, "SHA1:abc") << fileSide(5, "SHA1:abd") << collide;
        QTest::newRow("different size") << quint64(0) << fileSide(5, "SHA1:abc") << fileSide(6, "SHA1:abc") << collide;
        QTest::newRow("different algorithm") << quint64(0) << fileSide(5, "MD5:abc") << fileSide(5, "SHA1:abc") << collide;
        QTest::newRow("server has no checksum") << quint64(0) << fileSide(5, "SHA1:abc") << fileSide(5, {}) << collide;
        QTest::newRow("local not hashed") << quint64(0) << fileSide(5, {}) << fileSide(5, "SHA1:abc") << collide;
        QTest::newRow("both unknown") << quint64(0) << fileSide(5, {}) << fileSide(5, {}) << collide;
        QTest::newRow("empty files without checksums") << quint64(0) << fileSide(0, {}) << fileSide(0, {}) << collide;
        // directories merge, as in the classic client
        QTest::newRow("two dirs") << quint64(0) << dirSide() << dirSide() << adopt;
        QTest::newRow("dir on file") << quint64(0) << dirSide() << fileSide(5, "SHA1:abc") << collide;
        QTest::newRow("file on dir") << quint64(0) << fileSide(5, "SHA1:abc") << dirSide() << collide;

        QTest::newRow("mayAlreadyExist, different content") << mayExist << fileSide(5, "SHA1:abc") << fileSide(9, "SHA1:fff") << adopt;
        QTest::newRow("mayAlreadyExist, unknown content") << mayExist << fileSide(5, {}) << fileSide(5, {}) << adopt;
        QTest::newRow("mayAlreadyExist, two dirs") << mayExist << dirSide() << dirSide() << adopt;
        QTest::newRow("mayAlreadyExist, dir on file") << mayExist << dirSide() << fileSide(5, {}) << collide;
        QTest::newRow("mayAlreadyExist, file on dir") << mayExist << fileSide(5, {}) << dirSide() << collide;
        QTest::newRow("deletionConflicted only") << CreateOption::DeletionConflicted << fileSide(5, "SHA1:abc") << fileSide(5, "SHA1:abd") << collide;
    }

    void testCreateCollision()
    {
        QFETCH(quint64, options);
        QFETCH(CollisionSide, local);
        QFETCH(CollisionSide, server);
        QFETCH(CreateCollisionAction, expected);
        QCOMPARE(onCreateCollision(options, local, server), expected);
    }

    void testChecksumTypeToCompare()
    {
        // as int: QTest finds CheckSums::toString (a string_view) by ADL
        const auto type = [](const QByteArray &header) { return static_cast<int>(checksumTypeToCompare(header)); };
        QCOMPARE(type("SHA1:abc"), static_cast<int>(CheckSums::Algorithm::SHA1));
        QCOMPARE(type("MD5:abc"), static_cast<int>(CheckSums::Algorithm::MD5));
        QCOMPARE(type("ADLER32:1a2b"), static_cast<int>(CheckSums::Algorithm::ADLER32));
        QCOMPARE(type("SHA256:abc"), static_cast<int>(CheckSums::Algorithm::SHA256));
        QCOMPARE(type(QByteArray()), static_cast<int>(CheckSums::Algorithm::NONE));
        QCOMPARE(type("SHA1:"), static_cast<int>(CheckSums::Algorithm::NONE));
        QCOMPARE(type("FOO:abc"), static_cast<int>(CheckSums::Algorithm::NONE));
        QCOMPARE(type("abc"), static_cast<int>(CheckSums::Algorithm::NONE));
    }

    void testSameContent()
    {
        QVERIFY(sameContent(3, "SHA1:abc", 3, "SHA1:abc"));
        QVERIFY(sameContent(3, "sha1:abc", 3, "SHA1:ABC"));
        QVERIFY(!sameContent(3, "SHA1:abc", 4, "SHA1:abc"));
        QVERIFY(!sameContent(3, "SHA1:abc", 3, "MD5:abc"));
        QVERIFY(!sameContent(3, "SHA1:abc", 3, "SHA1:abcd"));
        QVERIFY(!sameContent(3, {}, 3, {}));
        QVERIFY(!sameContent(3, "SHA1:", 3, "SHA1:"));
        QVERIFY(!sameContent(3, "FOO:abc", 3, "FOO:abc"));
        QVERIFY(!sameContent(3, "abc", 3, "abc"));
    }

    // plan §4.7 row 4
    void testDelete_data()
    {
        QTest::addColumn<bool>("isDir");
        QTest::addColumn<QByteArray>("base");
        QTest::addColumn<QByteArray>("current");
        QTest::addColumn<DeleteAction>("expected");
        QTest::newRow("unchanged file") << false << QByteArray("SHA1:abc") << QByteArray("SHA1:abc") << DeleteAction::Delete;
        QTest::newRow("changed file") << false << QByteArray("SHA1:abc") << QByteArray("SHA1:def") << DeleteAction::RejectDeletion;
        QTest::newRow("changed file, etag versions") << false << QByteArray("etag1") << QByteArray("etag2") << DeleteAction::RejectDeletion;
        QTest::newRow("file gained a checksum") << false << QByteArray("etag1") << QByteArray("SHA1:abc") << DeleteAction::RejectDeletion;
        QTest::newRow("unknown base") << false << QByteArray() << QByteArray("SHA1:abc") << DeleteAction::Delete;
        QTest::newRow("dir, versions differ") << true << QByteArray("d") << QByteArray("x") << DeleteAction::Delete;
        QTest::newRow("dir") << true << QByteArray("d") << QByteArray("d") << DeleteAction::Delete;
    }

    void testDelete()
    {
        QFETCH(bool, isDir);
        QFETCH(QByteArray, base);
        QFETCH(QByteArray, current);
        QFETCH(DeleteAction, expected);
        QCOMPARE(onDelete(isDir, base, current), expected);
    }

    // plan §4.7 row 5
    void testEditOfRemotelyDeleted()
    {
        QCOMPARE(onEditOfRemotelyDeleted(true), EditOfDeletedAction::RecreateUnderParent);
        QCOMPARE(onEditOfRemotelyDeleted(false), EditOfDeletedAction::FailWithNoSuchItem);
    }

    // plan §4.7 row 6
    void testNamesClash_data()
    {
        QTest::addColumn<QString>("a");
        QTest::addColumn<QString>("b");
        QTest::addColumn<bool>("clash");
        const QString nfc = QStringLiteral("Café.txt");
        const QString nfd = QStringLiteral("Café.txt");
        QTest::newRow("case") << QStringLiteral("Readme.md") << QStringLiteral("README.md") << true;
        QTest::newRow("NFC/NFD") << nfc << nfd << true;
        QTest::newRow("NFD upper/NFC lower") << QStringLiteral("CAFÉ.TXT") << nfc << true;
        QTest::newRow("Greek capital/small sigma") << QStringLiteral("Σ") << QStringLiteral("σ") << true;
        QTest::newRow("same name") << nfc << nfc << false;
        QTest::newRow("different names") << QStringLiteral("a.txt") << QStringLiteral("b.txt") << false;
        QTest::newRow("accent matters") << QStringLiteral("cafe.txt") << QStringLiteral("café.txt") << false;
        QTest::newRow("trailing space matters") << QStringLiteral("a") << QStringLiteral("a ") << false;
    }

    void testNamesClash()
    {
        QFETCH(QString, a);
        QFETCH(QString, b);
        QFETCH(bool, clash);
        QCOMPARE(namesClash(a, b), clash);
        QCOMPARE(namesClash(b, a), clash);
        QCOMPARE(clashKey(a) == clashKey(b), clash || a == b);
    }

    void testWithheldNames()
    {
        const QString nfc = QStringLiteral("Café");
        const QString nfd = QStringLiteral("Café");
        const QStringList names = {QStringLiteral("b"), QStringLiteral("README"), nfd, QStringLiteral("a"), QStringLiteral("Readme"), nfc,
            QStringLiteral("readme"), QStringLiteral("B")};

        // the first in listing order is shown, the rest withheld in listing order
        QCOMPARE(withheldNames(names), (QStringList{QStringLiteral("Readme"), nfc, QStringLiteral("readme"), QStringLiteral("B")}));

        // a name already shown keeps its place, whatever the listing order
        QCOMPARE(withheldNames(names, {QStringLiteral("readme"), nfc, QStringLiteral("B")}),
            (QStringList{QStringLiteral("b"), QStringLiteral("README"), nfd, QStringLiteral("Readme")}));

        // two shown names of one group (an older store): the first of them in listing order stays
        QCOMPARE(withheldNames(names, {QStringLiteral("readme"), QStringLiteral("Readme")}),
            (QStringList{QStringLiteral("README"), nfc, QStringLiteral("readme"), QStringLiteral("B")}));

        // shown names that aren't listed don't matter
        QCOMPARE(withheldNames(names, {QStringLiteral("gone"), QStringLiteral("REAdme")}), withheldNames(names));

        // no clashes, nothing withheld
        QCOMPARE(withheldNames({QStringLiteral("a"), QStringLiteral("b"), QStringLiteral("c")}), QStringList());
        QCOMPARE(withheldNames({}), QStringList());
    }
};

QTEST_GUILESS_MAIN(TestConflictPolicy)
#include "testconflictpolicy.moc"
