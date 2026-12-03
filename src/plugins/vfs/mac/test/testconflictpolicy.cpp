// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "conflictpolicy.h"

#include "common/utility.h"
#include "configfile.h"
#include "csync_exclude.h"

#include <QFile>
#include <QRegularExpression>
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

/// A file the system found without contents (a dataless re-import).
CollisionSide datalessSide(qint64 size)
{
    return {false, size, {}, false};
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
        // never FilenameCollision (ruling 6a): the local item takes another name
        const auto conflictName = CreateCollisionAction::CreateUnderConflictName;
        const auto copy = CreateCollisionAction::UploadConflictCopy;
        const quint64 mayExist = CreateOption::MayAlreadyExist;

        QTest::newRow("same content") << quint64(0) << fileSide(5, "SHA1:abc") << fileSide(5, "SHA1:abc") << adopt;
        QTest::newRow("same content, hex case") << quint64(0) << fileSide(5, "SHA1:ABC") << fileSide(5, "SHA1:abc") << adopt;
        QTest::newRow("different checksum") << quint64(0) << fileSide(5, "SHA1:abc") << fileSide(5, "SHA1:abd") << conflictName;
        QTest::newRow("different size") << quint64(0) << fileSide(5, "SHA1:abc") << fileSide(6, "SHA1:abc") << conflictName;
        QTest::newRow("different algorithm") << quint64(0) << fileSide(5, "SHA256:abc") << fileSide(5, "SHA1:abc") << conflictName;
        QTest::newRow("server has no checksum") << quint64(0) << fileSide(5, "SHA1:abc") << fileSide(5, {}) << conflictName;
        QTest::newRow("local not hashed") << quint64(0) << fileSide(5, {}) << fileSide(5, "SHA1:abc") << conflictName;
        QTest::newRow("both unknown") << quint64(0) << fileSide(5, {}) << fileSide(5, {}) << conflictName;
        QTest::newRow("empty files without checksums") << quint64(0) << fileSide(0, {}) << fileSide(0, {}) << conflictName;
        // directories merge, as in the classic client
        QTest::newRow("two dirs") << quint64(0) << dirSide() << dirSide() << adopt;
        QTest::newRow("dir on file") << quint64(0) << dirSide() << fileSide(5, "SHA1:abc") << conflictName;
        QTest::newRow("file on dir") << quint64(0) << fileSide(5, "SHA1:abc") << dirSide() << conflictName;

        // a re-import with local contents: never taken for the server's unless they are the same
        QTest::newRow("mayAlreadyExist, different content") << mayExist << fileSide(5, "SHA1:abc") << fileSide(9, "SHA1:fff") << copy;
        QTest::newRow("mayAlreadyExist, unknown content") << mayExist << fileSide(5, {}) << fileSide(5, {}) << copy;
        QTest::newRow("mayAlreadyExist, server without checksum") << mayExist << fileSide(5, "SHA1:abc") << fileSide(5, {}) << copy;
        // a server without checksums: equal size and mtime count as the same file (classic discovery)
        const auto withMtime = [](CollisionSide side, qint64 mtime) {
            side.mtime = mtime;
            return side;
        };
        QTest::newRow("mayAlreadyExist, no checksum, same size and mtime")
            << mayExist << withMtime(fileSide(5, {}), 1700000000) << withMtime(fileSide(5, {}), 1700000000) << adopt;
        QTest::newRow("mayAlreadyExist, no checksum, other mtime")
            << mayExist << withMtime(fileSide(5, {}), 1700000000) << withMtime(fileSide(5, {}), 1700000001) << copy;
        QTest::newRow("mayAlreadyExist, no checksum, other size")
            << mayExist << withMtime(fileSide(5, {}), 1700000000) << withMtime(fileSide(6, {}), 1700000000) << copy;
        QTest::newRow("mayAlreadyExist, no checksum, mtimes unknown") << mayExist << fileSide(5, {}) << fileSide(5, {}) << copy;
        QTest::newRow("mayAlreadyExist, server checksum differs, same size and mtime")
            << mayExist << withMtime(fileSide(5, "SHA1:abc"), 1700000000) << withMtime(fileSide(5, "SHA1:abd"), 1700000000) << copy;
        // the same rule for any create: a retried create whose PUT was applied (its reply lost) finds its own upload
        QTest::newRow("no checksum, same size and mtime, not a re-import")
            << quint64(0) << withMtime(fileSide(5, {}), 1700000000) << withMtime(fileSide(5, {}), 1700000000) << adopt;
        QTest::newRow("no checksum, same size, other mtime, not a re-import")
            << quint64(0) << withMtime(fileSide(5, {}), 1700000000) << withMtime(fileSide(5, {}), 1700000001) << conflictName;
        QTest::newRow("no checksum, other size, same mtime, not a re-import")
            << quint64(0) << withMtime(fileSide(5, {}), 1700000000) << withMtime(fileSide(6, {}), 1700000000) << conflictName;
        QTest::newRow("server checksum differs, same size and mtime, not a re-import")
            << quint64(0) << withMtime(fileSide(5, "SHA1:abc"), 1700000000) << withMtime(fileSide(5, "SHA1:abd"), 1700000000) << conflictName;
        QTest::newRow("dataless, server without checksum, same size and mtime")
            << quint64(0) << withMtime(datalessSide(5), 1700000000) << withMtime(fileSide(5, {}), 1700000000) << conflictName;
        QTest::newRow("mayAlreadyExist, same content") << mayExist << fileSide(5, "SHA1:abc") << fileSide(5, "SHA1:abc") << adopt;
        // found dataless: nothing local to lose
        QTest::newRow("mayAlreadyExist, dataless") << mayExist << datalessSide(5) << fileSide(9, "SHA1:fff") << adopt;
        QTest::newRow("dataless without mayAlreadyExist") << quint64(0) << datalessSide(5) << fileSide(9, "SHA1:fff") << conflictName;
        QTest::newRow("mayAlreadyExist, dataless file on dir") << mayExist << datalessSide(5) << dirSide() << conflictName;
        QTest::newRow("mayAlreadyExist, two dirs") << mayExist << dirSide() << dirSide() << adopt;
        QTest::newRow("mayAlreadyExist, dir on file") << mayExist << dirSide() << fileSide(5, {}) << conflictName;
        QTest::newRow("mayAlreadyExist, file on dir") << mayExist << fileSide(5, {}) << dirSide() << conflictName;
        QTest::newRow("deletionConflicted only") << CreateOption::DeletionConflicted << fileSide(5, "SHA1:abc") << fileSide(5, "SHA1:abd") << conflictName;
    }

    void testCreateCollision()
    {
        QFETCH(quint64, options);
        QFETCH(CollisionSide, local);
        QFETCH(CollisionSide, server);
        QFETCH(CreateCollisionAction, expected);
        QCOMPARE(onCreateCollision(options, local, server), expected);
    }

    /** Ruling 6a over every combination: the server's item is never what gives way. A type mismatch always takes a conflict
     * name; an adoption needs the same type; nothing else is answered (there is no FilenameCollision action).
     */
    void testCreateCollisionSweep()
    {
        const QList<quint64> optionSets{
            0, CreateOption::MayAlreadyExist, CreateOption::DeletionConflicted, CreateOption::MayAlreadyExist | CreateOption::DeletionConflicted};
        auto withMtime = fileSide(5, {});
        withMtime.mtime = 1700000000;
        const QList<CollisionSide> locals{
            dirSide(), fileSide(5, "SHA1:abc"), fileSide(5, "SHA1:abd"), fileSide(6, {}), fileSide(5, {}), datalessSide(5), withMtime};
        const QList<CollisionSide> servers{dirSide(), fileSide(5, "SHA1:abc"), fileSide(5, {}), withMtime};
        int combinations = 0;
        for (const quint64 options : optionSets) {
            for (const auto &local : locals) {
                for (const auto &server : servers) {
                    const auto action = onCreateCollision(options, local, server);
                    const QString what = QStringLiteral("options %1, local %2 %3, server %4 %5")
                                             .arg(options)
                                             .arg(local.isDir ? "dir" : "file", QString::fromUtf8(local.checksumHeader))
                                             .arg(server.isDir ? "dir" : "file", QString::fromUtf8(server.checksumHeader));
                    QVERIFY2(action == CreateCollisionAction::AdoptServerItem || action == CreateCollisionAction::CreateUnderConflictName
                            || action == CreateCollisionAction::UploadConflictCopy,
                        qPrintable(what));
                    if (local.isDir != server.isDir) {
                        QVERIFY2(action == CreateCollisionAction::CreateUnderConflictName, qPrintable(what));
                    }
                    if (action == CreateCollisionAction::UploadConflictCopy) {
                        // the re-import copy replies with the server's file: only for two files
                        QVERIFY2(!local.isDir && !server.isDir && (options & CreateOption::MayAlreadyExist), qPrintable(what));
                    }
                    ++combinations;
                }
            }
        }
        QCOMPARE(combinations, 4 * 7 * 4);
    }

    void testChecksumTypeToCompare()
    {
        // as int: QTest finds CheckSums::toString (a string_view) by ADL
        const auto type = [](const QByteArray &header) { return static_cast<int>(checksumTypeToCompare(header)); };
        QCOMPARE(type("SHA1:abc"), static_cast<int>(CheckSums::Algorithm::SHA1));
        QCOMPARE(type("MD5:abc"), static_cast<int>(CheckSums::Algorithm::NONE)); // not supported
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
        QVERIFY(!sameContent(3, "SHA1:abc", 3, "SHA256:abc"));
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

    /** The clash key after the scanner took over ConflictPolicy::clashKey(): NFC, case fold, NFC again.
     *
     * The scanner used NFC then case fold (the earlier key). Only names whose folded form is no longer NFC
     * can differ: nothing else that was distinct clashes now, and everything that clashed still does.
     */
    void testClashKeyChangeOnlyMergesFoldedNormalisation_data()
    {
        QTest::addColumn<QString>("a");
        QTest::addColumn<QString>("b");
        QTest::addColumn<bool>("clash");
        QTest::addColumn<bool>("clashedBefore");

        // unchanged: every kind of name that was told apart stays apart, and what clashed still clashes
        QTest::newRow("case") << QStringLiteral("Readme.md") << QStringLiteral("README.md") << true << true;
        QTest::newRow("NFC/NFD") << QStringLiteral("Café") << QStringLiteral("Café") << true << true;
        QTest::newRow("composed capital/decomposed small") << QStringLiteral("CAFÉ") << QStringLiteral("café") << true << true;
        QTest::newRow("accent matters") << QStringLiteral("cafe") << QStringLiteral("café") << false << false;
        QTest::newRow("other accent") << QStringLiteral("café") << QStringLiteral("cafè") << false << false;
        QTest::newRow("accent on another letter") << QStringLiteral("éa") << QStringLiteral("eá") << false << false;
        QTest::newRow("two marks, other order") << QStringLiteral("ạ́") << QStringLiteral("ạ́") << true << true;
        QTest::newRow("trailing space") << QStringLiteral("a") << QStringLiteral("a ") << false << false;
        QTest::newRow("dot in the name") << QStringLiteral("a.b") << QStringLiteral("ab") << false << false;
        QTest::newRow("dotless i") << QStringLiteral("ı") << QStringLiteral("i") << false << false;
        QTest::newRow("Greek final sigma folds to sigma") << QStringLiteral("ς") << QStringLiteral("σ") << true << true;
        QTest::newRow("Greek capital/small sigma") << QStringLiteral("Σ") << QStringLiteral("σ") << true << true;
        QTest::newRow("Kelvin sign") << QStringLiteral("K") << QStringLiteral("k") << true << true;
        QTest::newRow("different letters") << QStringLiteral("a.txt") << QStringLiteral("b.txt") << false << false;
        QTest::newRow("CJK") << QStringLiteral("文件") << QStringLiteral("文价") << false << false;
        QTest::newRow("same name") << QStringLiteral("a") << QStringLiteral("a") << true << true;

        // the cases that change: the folded form of one is composed by the final normalisation to the other
        QTest::newRow("iota with dialytika and tonos") << QStringLiteral("ΐ") << QStringLiteral("Ϊ́") << true << false;
        QTest::newRow("iota with dialytika and tonos, in a name") << QStringLiteral("Ϊ́.txt") << QStringLiteral("ΐ.TXT") << true << false;
    }

    void testClashKeyChangeOnlyMergesFoldedNormalisation()
    {
        QFETCH(QString, a);
        QFETCH(QString, b);
        QFETCH(bool, clash);
        QFETCH(bool, clashedBefore);
        const auto earlierKey = [](const QString &name) { return name.normalized(QString::NormalizationForm_C).toCaseFolded(); };
        QCOMPARE(earlierKey(a) == earlierKey(b), clashedBefore);
        QCOMPARE(clashKey(a) == clashKey(b), clash);
        QCOMPARE(namesClash(a, b), clash && a != b);
        // the new key is the old one, normalised: the two can only differ where the old one is not NFC
        QCOMPARE(clashKey(a), earlierKey(a).normalized(QString::NormalizationForm_C));
        if (clashedBefore != clash) {
            QVERIFY(!clashedBefore);
            QVERIFY(earlierKey(a) != earlierKey(a).normalized(QString::NormalizationForm_C) || earlierKey(b) != earlierKey(b).normalized(QString::NormalizationForm_C));
        }
        // the key is stable
        QCOMPARE(clashKey(clashKey(a)), clashKey(a));
    }

    /** Over every BMP character alone and with a mark: the key differs from the earlier one exactly where that one is not NFC,
     * and no two names with different earlier keys that are NFC clash now.
     */
    void testClashKeyAgainstTheEarlierKeyOverTheBmp()
    {
        const auto earlierKey = [](const QString &name) { return name.normalized(QString::NormalizationForm_C).toCaseFolded(); };
        QHash<QString, QString> byNewKey;
        int changed = 0;
        for (char32_t c = 0x20; c < 0x10000; ++c) {
            if (c >= 0xD800 && c < 0xE000) {
                continue;
            }
            for (const QString &mark : {QString(), QString(QChar(0x0301)), QString(QChar(0x0323))}) {
                const QString name = QString(QChar(c)) + mark;
                const QString earlier = earlierKey(name);
                const QString now = clashKey(name);
                const bool earlierIsNfc = earlier == earlier.normalized(QString::NormalizationForm_C);
                if (earlierIsNfc) {
                    QCOMPARE(now, earlier);
                } else {
                    ++changed;
                    QCOMPARE(now, earlier.normalized(QString::NormalizationForm_C));
                }
                // two names with NFC earlier keys that are different never share a new key
                if (earlierIsNfc) {
                    const auto it = byNewKey.constFind(now);
                    if (it != byNewKey.cend()) {
                        QCOMPARE(earlierKey(it.value()), earlier);
                    }
                    byNewKey.insert(now, name);
                }
            }
        }
        // a handful of characters (Greek with dialytika and tonos, ...), not a wholesale change
        QVERIFY2(changed > 0 && changed < 100, qPrintable(QString::number(changed)));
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

    // plan §4.7 row 1: the copy's name must be recognisable, stable, unique per (name, mtime) and
    // must give the original name back when its marker is cut out
    void testConflictFileNameInvariants_data()
    {
        QTest::addColumn<QString>("name");
        QTest::newRow("extension") << QStringLiteral("a.txt");
        QTest::newRow("multi-dot") << QStringLiteral("archive.tar.gz");
        QTest::newRow("many dots") << QStringLiteral("a.b.c.d.e");
        QTest::newRow("no extension") << QStringLiteral("Makefile");
        QTest::newRow("dotfile") << QStringLiteral(".profile");
        QTest::newRow("dotfile with extension") << QStringLiteral(".config.json");
        QTest::newRow("trailing dot") << QStringLiteral("a.");
        QTest::newRow("double dot") << QStringLiteral("a..b");
        QTest::newRow("only dots") << QStringLiteral("..");
        QTest::newRow("spaces") << QStringLiteral("my file (1).txt");
        QTest::newRow("Unicode NFC") << QStringLiteral("Caf\u00e9 \U0001F370.txt");
        QTest::newRow("Unicode NFD") << QStringLiteral("Cafe\u0301.txt");
        QTest::newRow("CJK") << QStringLiteral("日本語.docx");
        QTest::newRow("path") << QStringLiteral("d/e.f/g.txt");
        QTest::newRow("path, dotted dir, no extension") << QStringLiteral("d.e/g");
        QTest::newRow("path, dotfile") << QStringLiteral("d/.hidden");
        QTest::newRow("path, dotfile with extension") << QStringLiteral("d/.hidden.txt");
        QTest::newRow("a conflict copy itself") << QStringLiteral("a (conflicted copy 2023-11-14 221320).txt");
    }

    void testConflictFileNameInvariants()
    {
        QFETCH(QString, name);
        const QRegularExpression marker(QStringLiteral(R"( \(conflicted copy \d{4}-\d{2}-\d{2} \d{6}\))"));
        // mtimes a second, a minute and an hour apart, away from a DST change
        const QList<qint64> mtimes = {1700000000, 1700000001, 1700000060, 1700003600};
        QStringList results;
        for (const qint64 mtime : mtimes) {
            const QString result = conflictFileName(name, mtime);
            QCOMPARE(conflictFileName(name, mtime), result); // stable
            QVERIFY(Utility::isConflictFile(result));

            // exactly one more marker than the name had, and cutting it out restores the name
            QCOMPARE(result.count(marker), name.count(marker) + 1);
            // the new marker is the last one: before the extension
            QRegularExpressionMatch match;
            for (auto it = marker.globalMatch(result); it.hasNext();) {
                match = it.next();
            }
            QVERIFY(match.hasMatch());
            QString restored = result;
            restored.remove(match.capturedStart(), match.capturedLength());
            QCOMPARE(restored, name);

            // the directory is untouched, no separator comes from the marker
            const int slash = name.lastIndexOf(QLatin1Char('/')) + 1;
            QCOMPARE(result.left(slash), name.left(slash));
            QVERIFY(!result.mid(slash).contains(QLatin1Char('/')));
            QVERIFY(result != name);
            QVERIFY(!results.contains(result));
            results.append(result);
        }
    }

    // two different names never get the same copy name, a copy of a copy differs from the copy
    void testConflictFileNameUniqueness()
    {
        const QStringList names = {QStringLiteral("a.txt"), QStringLiteral("a"), QStringLiteral("a."), QStringLiteral("a .txt"), QStringLiteral("a.txt "),
            QStringLiteral(".a"), QStringLiteral("A.txt"), QStringLiteral("d/a.txt"), QStringLiteral("d.a.txt"), QStringLiteral("a.b.txt"),
            QStringLiteral("Caf\u00e9.txt"), QStringLiteral("Cafe\u0301.txt")};
        QSet<QString> seen;
        for (const auto &name : names) {
            const QString copy = conflictFileName(name, 1700000000);
            QVERIFY2(!seen.contains(copy), qPrintable(copy));
            seen.insert(copy);
            // the copy of the copy
            const QString twice = conflictFileName(copy, 1700000500);
            QVERIFY(twice != copy);
            QVERIFY(!seen.contains(twice));
            seen.insert(twice);
            QVERIFY(Utility::isConflictFile(twice));
        }
    }

    // The marker adds 36 bytes and nothing shortens the name, as in the classic client
    // (OwncloudPropagator::createConflict). The server and APFS take 255 bytes: a copy of a name of
    // more than 219 bytes can't be created. Pinned as is, see the report.
    void testConflictFileNameLength()
    {
        const QString marker = conflictFileName(QStringLiteral("a"), 1700000000).mid(1);
        QCOMPARE(marker.toUtf8().size(), 36);
        QVERIFY(marker.startsWith(QLatin1String(" (conflicted copy ")));
        QCOMPARE(MaxNameBytes, 254);
        const auto bytes = [](const QString &s) { return s.toUtf8().size(); };
        const auto excludes = createDefaultExcludes();

        // up to 218 bytes: the classic client's name, unchanged
        const QString atLimit = QString(214, QLatin1Char('n')) + QStringLiteral(".txt");
        QCOMPARE(bytes(atLimit), 218);
        QCOMPARE(conflictFileName(atLimit, 1700000000), Utility::makeConflictFileName(atLimit, Utility::qDateTimeFromTime_t(1700000000)));
        QCOMPARE(bytes(conflictFileName(atLimit, 1700000000)), 254);

        // longer: the part before the extension is shortened, marker and extension stay whole
        const QString tooLong = QString(215, QLatin1Char('n')) + QStringLiteral(".txt");
        QCOMPARE(conflictFileName(tooLong, 1700000000), QString(214, QLatin1Char('n')) + marker + QStringLiteral(".txt"));
        const QString maxName = QString(251, QLatin1Char('n')) + QStringLiteral(".txt"); // 255 bytes, the APFS maximum
        const QString copy = conflictFileName(maxName, 1700000000);
        QCOMPARE(bytes(copy), 254);
        QCOMPARE(copy, QString(214, QLatin1Char('n')) + marker + QStringLiteral(".txt"));
        QVERIFY(Utility::isConflictFile(copy));
        // the original is too long for the classic client; the copy is not (nor for isExcludedName)
        QVERIFY(isExcludedName(*excludes, maxName, false));
        QVERIFY(!isExcludedName(*excludes, copy, false));
        // a copy of a name the client keeps local is local too
        QVERIFY(isExcludedName(*excludes, conflictFileName(maxName + QLatin1Char('~'), 1700000000), false));

        // only the file name counts, not its directories
        const QString dir = QString(300, QLatin1Char('d')) + QLatin1Char('/');
        QCOMPARE(conflictFileName(dir + maxName, 1700000000), dir + copy);

        // no extension: the whole name is shortened, the marker goes last
        QCOMPARE(conflictFileName(QString(255, QLatin1Char('n')), 1700000000), QString(218, QLatin1Char('n')) + marker);
        // a hidden file has no extension either
        QCOMPARE(conflictFileName(QLatin1Char('.') + QString(254, QLatin1Char('n')), 1700000000), QLatin1Char('.') + QString(217, QLatin1Char('n')) + marker);

        // an extension too long to keep with the marker: shortened with the rest, the marker last
        const QString longExtension = QStringLiteral("a.") + QString(250, QLatin1Char('e'));
        const QString longExtensionCopy = conflictFileName(longExtension, 1700000000);
        QCOMPARE(longExtensionCopy, longExtension.left(218) + marker);
        QCOMPARE(bytes(longExtensionCopy), 254);
    }

    void testConflictFileNameLengthMultibyte_data()
    {
        QTest::addColumn<QString>("unit");
        QTest::addColumn<QString>("extension");
        // 2, 3 and 4 bytes per code point; a combining sequence (3 bytes) and a ZWJ emoji family (25 bytes)
        QTest::newRow("é") << QStringLiteral("\u00e9") << QStringLiteral(".txt");
        QTest::newRow("日") << QStringLiteral("\u65e5") << QStringLiteral(".docx");
        QTest::newRow("🍰") << QStringLiteral("\U0001F370") << QStringLiteral(".png");
        QTest::newRow("e + combining acute") << QStringLiteral("e\u0301") << QStringLiteral(".md");
        QTest::newRow("family emoji") << QStringLiteral("\U0001F468\u200D\U0001F469\u200D\U0001F467\u200D\U0001F466") << QStringLiteral(".jpg");
        QTest::newRow("multibyte extension") << QStringLiteral("x") << QStringLiteral(".\u65e5\u672c");
    }

    void testConflictFileNameLengthMultibyte()
    {
        QFETCH(QString, unit);
        QFETCH(QString, extension);
        const QString marker = conflictFileName(QStringLiteral("a"), 1700000000).mid(1);
        QString name;
        while ((name + unit + extension).toUtf8().size() <= 255) { // the longest APFS name
            name += unit;
        }
        const QString copy = conflictFileName(name + extension, 1700000000);
        const QByteArray utf8 = copy.toUtf8();
        QVERIFY2(utf8.size() <= MaxNameBytes, utf8.constData());
        // valid UTF-8 that round-trips: no code point was split
        QCOMPARE(QString::fromUtf8(utf8), copy);
        QVERIFY(copy.endsWith(marker + extension));
        // whole units only (graphemes), and as many as fit
        const QString stem = copy.left(copy.size() - marker.size() - extension.size());
        QCOMPARE(stem.size() % unit.size(), 0);
        QCOMPARE(stem, QString(unit).repeated(stem.size() / unit.size()));
        QVERIFY((stem + unit + marker + extension).toUtf8().size() > MaxNameBytes);
        QVERIFY(Utility::isConflictFile(copy));
    }

    // Drift guard: isExcludedName() must agree with the classic client's ExcludedFiles
    // (isExcludedRemote(): the full-path matcher discovery uses), except for the documented cases.
    // The documented differences: .DS_Store and Office lock files are always local, and a
    // conflict copy is only judged by the patterns that match once its marker is defused.
    void testExcludedNamesAgreeWithTheClassicClient_data()
    {
        QTest::addColumn<QString>("name");
        const char *const literals[] = {
            // plain
            "a.txt", "Makefile", "a b.txt", "Café 🍰.txt", "日本語.docx", "a:b", "a<b>", "a?b", "a|b", "a\"b", "a\\b", "trailing ", "trailing.", " leading",
            // patterns of the system list and their near misses
            "x~", "~", "~x", "a~b", "~$", "~$a.docx", "~a$", "~x.tmp", "x.tmp", "~x.tmpx", "x.~y", ".~", ".~x", ".~lock.a#", "~lock", "._a", "_.a", "._",
            ".a.swp", ".a.swo", ".a.b.swp", "a.swp", ".swp", ".a.b.swo", "Icon\r", "Icon\rx", "Icon", "icon\r", ".DS_Store", ".ds_store", ".Ds_Store", ".DS_Store.bak",
            "DS_Store", "Thumbs.db", "thumbs.db", "Thumbs.db.x", ".TemporaryItems", ".temporaryitems", ".Trashes", ".Trash-1000", ".Trash", ".fseventd", ".apdisk",
            ".DocumentRevisions-V100", ".directory", "a.part", ".part", "a.filepart", "a.crdownload", "a.kate-swp", "a.gnucash.tmp-1", "a.gnucash.tmp", ".synkron.a",
            ".sync.ffs_db", ".symform", ".symform-store", ".fuse_hidden0001", "a.unison", ".nfs0001", ".space", "space", "a.psec", "My Saved Places.", "My Saved Places",
            // the client's own files
            ".sync_abc123.db", ".sync_abc123.db-wal", "._sync_abc.db", ".owncloudsync.log", ".owncloudsync.log.1", ".csync_journal.db", "foo.db.ctmp",
            // hidden files in general sync
            ".gitignore", ".git", ".env", ".htaccess", ".hidden.txt",
            // conflict copies and their editor leftovers
            "a (conflicted copy 2026-12-01 101500).txt", "a (conflicted copy 2026-12-01 101500)", "a (conflicted copy 2026-12-01 101500).txt~",
            "a (conflicted copy 2026-12-01 101500).part", ".a (conflicted copy 2026-12-01 101500).txt.swp", "._a (conflicted copy 2026-12-01 101500).txt",
            "a_conflict-20261201-101500.txt", "a_conflict-20261201-101500.txt~", "a_conflict-20261201-101500.part", "~$a (conflicted copy 2026-12-01 101500).docx",
        };
        QStringList names;
        for (const char *name : literals) {
            names.append(QString::fromUtf8(name));
        }
        // lengths: 254, 255 and 256 characters, and Unicode names of 254, 255 and 256 bytes
        names << QString(254, QLatin1Char('n')) << QString(255, QLatin1Char('n')) << QString(256, QLatin1Char('n')) << QString(127, QChar(0xe9))
              << QString(126, QChar(0xe9)) + QStringLiteral("abc") << QString(128, QChar(0xe9));
        for (const auto &name : names) {
            QTest::addRow("%d chars: %s", int(name.size()), qPrintable(QString(name.left(40)).replace(QLatin1Char('\r'), QLatin1String("\\r")))) << name;
        }
    }

    void testExcludedNamesAgreeWithTheClassicClient()
    {
        QFETCH(QString, name);
        const auto excludes = createDefaultExcludes();
        for (const bool isDir : {false, true}) {
            const ItemType type = isDir ? ItemTypeDirectory : ItemTypeFile;
            const auto classic = [&](const QString &n) { return excludes->isExcludedRemote(QString(QLatin1Char(0x2f) + n), QStringLiteral("/"), false, type); };
            const bool fixed = name.compare(QLatin1String(".DS_Store"), Qt::CaseInsensitive) == 0 || name.startsWith(QLatin1String("~$"))
                || name.startsWith(QLatin1String(".~lock."));
            bool expected = classic(name) || fixed;
            if (Utility::isConflictFile(name)) {
                // the classic client excludes every conflict copy; here only what the patterns say about the name without the marker
                QString defused = name;
                defused.replace(QLatin1String("(conflicted copy"), QLatin1String("(conflicted-copy"));
                defused.replace(QLatin1String("_conflict-"), QLatin1String("_conflict_"));
                QVERIFY2(classic(name), "the classic client no longer excludes conflict copies: revisit isExcludedName()");
                expected = classic(defused) || fixed;
            }
            QVERIFY2(isExcludedName(*excludes, name, isDir) == expected,
                qPrintable(QStringLiteral("%1 (%2): isExcludedName=%3, classic=%4")
                               .arg(name, isDir ? QStringLiteral("dir") : QStringLiteral("file"))
                               .arg(isExcludedName(*excludes, name, isDir))
                               .arg(classic(name))));
        }
    }

    // Every pattern of sync-exclude.lst, turned into a name it matches, is local: a new line in the
    // list is picked up, and a pattern the policy could not honour is found here.
    void testEverySystemPatternKeepsItsNamesLocal()
    {
        QFile list(ConfigFile::excludeFileFromSystem());
        QVERIFY2(list.open(QIODevice::ReadOnly), qPrintable(list.fileName()));
        const auto excludes = createDefaultExcludes();
        int patterns = 0;
        for (QByteArray line : list.readAll().split('\n')) {
            line = line.trimmed();
            if (line.isEmpty() || line.startsWith('#')) {
                continue;
            }
            const bool dirOnly = line.endsWith('/');
            if (line.startsWith(']')) {
                line.remove(0, 1);
            }
            if (dirOnly) {
                line.chop(1);
            }
            QString name = QString::fromUtf8(line);
            name.replace(QLatin1String("\\r"), QLatin1String("\r"));
            name.replace(QLatin1Char('*'), QLatin1String("x")).replace(QLatin1Char('?'), QLatin1String("y"));
            QVERIFY2(!name.contains(QLatin1Char('[')), qPrintable(name));
            ++patterns;
            QVERIFY2(isExcludedName(*excludes, name, true), qPrintable(QStringLiteral("dir %1 (from %2)").arg(name, QString::fromUtf8(line))));
            if (!dirOnly) {
                QVERIFY2(isExcludedName(*excludes, name, false), qPrintable(QStringLiteral("file %1 (from %2)").arg(name, QString::fromUtf8(line))));
            }
        }
        // the list shipped with the client has dozens of lines: reading nothing proves nothing
        QVERIFY2(patterns > 20, qPrintable(QString::number(patterns)));
    }

    // ExcludedFiles counts a name's length in UTF-16 units (csync_exclude.cpp), the server and
    // ext4-like file systems in bytes: a name of 128 two-byte characters is 256 bytes and is not
    // kept local. Pinned as is, see the report.
    void testNameLengthIsCountedInCharactersNotBytes()
    {
        const auto excludes = createDefaultExcludes();
        const QString accents(127, QChar(0xe9)); // 254 bytes
        const QString tooManyBytes(128, QChar(0xe9)); // 256 bytes, 128 characters
        QCOMPARE(tooManyBytes.toUtf8().size(), 256);
        QVERIFY(!isExcludedName(*excludes, accents, false));
        QVERIFY(!isExcludedName(*excludes, tooManyBytes, false));
        // 255 characters is the limit
        QVERIFY(isExcludedName(*excludes, QString(255, QChar(0xe9)), false));
    }
};

QTEST_GUILESS_MAIN(TestConflictPolicy)
#include "testconflictpolicy.moc"
