// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "itemconversion.h"

#include <QtTest>

#include <limits>

using namespace OCC;
using namespace OCC::FileProvider;

namespace {

StoredItem file()
{
    StoredItem item;
    item.id = QStringLiteral("file-id");
    item.spaceId = QStringLiteral("space-id");
    item.parentId = QStringLiteral("dir-id");
    item.name = QStringLiteral("a.txt");
    item.size = 42;
    item.mtime = 1700000000;
    item.etag = QStringLiteral("etag1");
    item.perms = QStringLiteral("WDNVR");
    item.metaRev = 3;
    return item;
}

StoredItem dir()
{
    StoredItem item = file();
    item.id = QStringLiteral("dir-id");
    item.parentId = QStringLiteral("space-root-id");
    item.name = QStringLiteral("dir");
    item.isDir = true;
    item.size = 0;
    item.perms = QStringLiteral("DNVCK");
    return item;
}

StoredItem spaceRoot()
{
    StoredItem item = dir();
    item.id = QStringLiteral("space-root-id");
    item.parentId = rootContainerId();
    item.name = QStringLiteral("Personal");
    item.perms = QStringLiteral("WDNVCK");
    return item;
}

}

class TestItemConversion : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testFileVersions()
    {
        auto item = file();
        QCOMPARE(versionOf(item), (ItemVersion{QByteArrayLiteral("etag1"), QByteArrayLiteral("etag1:3")}));

        // the checksum wins for the content: a metadata-only etag change keeps the content version
        item.checksum = QByteArrayLiteral("SHA1:abc");
        QCOMPARE(versionOf(item), (ItemVersion{QByteArrayLiteral("SHA1:abc"), QByteArrayLiteral("etag1:3")}));
        item.etag = QStringLiteral("etag2");
        QCOMPARE(versionOf(item).contentVersion, QByteArrayLiteral("SHA1:abc"));
        QCOMPARE(versionOf(item).metadataVersion, QByteArrayLiteral("etag2:3"));

        item.metaRev = 4;
        QCOMPARE(versionOf(item).metadataVersion, QByteArrayLiteral("etag2:4"));
    }

    void testDirectoryVersions()
    {
        auto item = dir();
        QCOMPARE(versionOf(item), (ItemVersion{QByteArrayLiteral("d"), QByteArrayLiteral("d:3")}));
        // the directory etag is part of no version
        item.etag = QStringLiteral("other");
        item.checksum = QByteArrayLiteral("SHA1:ignored");
        QCOMPARE(versionOf(item), (ItemVersion{QByteArrayLiteral("d"), QByteArrayLiteral("d:3")}));
    }

    void testFields()
    {
        auto stored = file();
        stored.shared = true;
        const Item item = toItem(stored, true);
        QCOMPARE(item.id, stored.id);
        QCOMPARE(item.parentId, stored.parentId);
        QCOMPARE(item.name, stored.name);
        QCOMPARE(item.isDir, false);
        QCOMPARE(item.size, qint64(42));
        QCOMPARE(item.mtime, qint64(1700000000));
        QCOMPARE(item.contentVersion, versionOf(stored).contentVersion);
        QCOMPARE(item.metadataVersion, versionOf(stored).metadataVersion);
        QCOMPARE(item.shared, true);
    }

    void testFileCapabilities()
    {
        const FileProvider::Capabilities readOnly = Capability::AllowsReading | Capability::AllowsEvicting;
        QCOMPARE(toItem(file(), false).caps, readOnly);
        QCOMPARE(toItem(file(), true).caps,
            readOnly | Capability::AllowsWriting | Capability::AllowsDeleting | Capability::AllowsRenaming | Capability::AllowsReparenting);

        auto item = file();
        item.perms = QStringLiteral("D");
        QCOMPARE(toItem(item, true).caps, readOnly | Capability::AllowsDeleting);
        item.perms.clear();
        QCOMPARE(toItem(item, true).caps, readOnly);
    }

    void testDirectoryCapabilities()
    {
        const FileProvider::Capabilities readOnly = Capability::AllowsReading | Capability::AllowsContentEnumerating;
        QCOMPARE(toItem(dir(), false).caps, readOnly);
        QCOMPARE(toItem(dir(), true).caps,
            readOnly | Capability::AllowsAddingSubItems | Capability::AllowsDeleting | Capability::AllowsRenaming | Capability::AllowsReparenting);

        // W on a directory does not grant adding sub-items (AllowsWriting aliases it)
        auto item = dir();
        item.perms = QStringLiteral("W");
        QCOMPARE(toItem(item, true).caps, readOnly);
        item.perms = QStringLiteral("K");
        QCOMPARE(toItem(item, true).caps, readOnly | Capability::AllowsAddingSubItems);
        QVERIFY(!toItem(item, true).caps.testFlag(Capability::AllowsEvicting));
    }

    void testSpaceRootCapabilities()
    {
        const FileProvider::Capabilities readOnly = Capability::AllowsReading | Capability::AllowsContentEnumerating;
        QCOMPARE(toItem(spaceRoot(), false).caps, readOnly);
        // no rename, move or delete, whatever the permissions
        QCOMPARE(toItem(spaceRoot(), true).caps, readOnly | Capability::AllowsAddingSubItems);

        auto item = spaceRoot();
        item.perms = QStringLiteral("WDNV");
        QCOMPARE(toItem(item, true).caps, readOnly);
    }

    void testMetaRevChangesMetadataVersionOnly()
    {
        for (auto item : {file(), dir()}) {
            const auto before = versionOf(item);
            item.metaRev += 1;
            const auto after = versionOf(item);
            QCOMPARE(after.contentVersion, before.contentVersion);
            QVERIFY(after.metadataVersion != before.metadataVersion);
        }
    }

    void testEtagChangeOfFileChangesBothVersionsWithoutChecksum()
    {
        auto item = file();
        const auto before = versionOf(item);
        item.etag = QStringLiteral("etag2");
        QVERIFY(versionOf(item).contentVersion != before.contentVersion);
        QVERIFY(versionOf(item).metadataVersion != before.metadataVersion);
    }

    void testFileGetsNoWriteFromDirectoryLetters()
    {
        auto item = file();
        // C and K on a file grant neither writing nor adding (AllowsWriting aliases AllowsAddingSubItems)
        item.perms = QStringLiteral("DNVRCK");
        QCOMPARE(toItem(item, true).caps,
            Capability::AllowsReading | Capability::AllowsEvicting | Capability::AllowsDeleting | Capability::AllowsRenaming | Capability::AllowsReparenting);
        // W grants writing, and a file stays evictable
        item.perms = QStringLiteral("WCK");
        QCOMPARE(toItem(item, true).caps, Capability::AllowsReading | Capability::AllowsEvicting | Capability::AllowsWriting);
    }

    void testNotWritableGrantsNothingBeyondReading()
    {
        auto item = file();
        item.perms = QStringLiteral("WDNVRCK");
        QCOMPARE(toItem(item, false).caps, Capability::AllowsReading | Capability::AllowsEvicting);
        item = dir();
        item.perms = QStringLiteral("WDNVRCK");
        QCOMPARE(toItem(item, false).caps, Capability::AllowsReading | Capability::AllowsContentEnumerating);
    }

    void testSpaceRootNeverRenamesMovesOrDeletes()
    {
        auto item = spaceRoot();
        item.perms = QStringLiteral("WDNVRCK");
        const auto caps = toItem(item, true).caps;
        QVERIFY(!caps.testFlag(Capability::AllowsRenaming));
        QVERIFY(!caps.testFlag(Capability::AllowsReparenting));
        QVERIFY(!caps.testFlag(Capability::AllowsDeleting));
        QVERIFY(caps.testFlag(Capability::AllowsAddingSubItems));
    }

    void testIndividualPermissionLetters()
    {
        auto item = file();
        item.perms = QStringLiteral("N");
        QCOMPARE(toItem(item, true).caps, Capability::AllowsReading | Capability::AllowsEvicting | Capability::AllowsRenaming);
        item.perms = QStringLiteral("V");
        QCOMPARE(toItem(item, true).caps, Capability::AllowsReading | Capability::AllowsEvicting | Capability::AllowsReparenting);
        item.perms = QStringLiteral("W");
        QCOMPARE(toItem(item, true).caps, Capability::AllowsReading | Capability::AllowsEvicting | Capability::AllowsWriting);
        item = dir();
        item.perms = QStringLiteral("C");
        QCOMPARE(toItem(item, true).caps, Capability::AllowsReading | Capability::AllowsContentEnumerating | Capability::AllowsAddingSubItems);
    }

    void testPolicy()
    {
        auto item = file();
        QCOMPARE(toItem(item, true).policy, ContentPolicy::Inherited);
        QCOMPARE(toItem(item, true).pinned, false);

        item.pin = PinState::AlwaysLocal;
        QCOMPARE(toItem(item, true).policy, ContentPolicy::EagerKeep);
        QCOMPARE(toItem(item, true).pinned, true);

        item.pin = PinState::OnlineOnly;
        QCOMPARE(toItem(item, true).policy, ContentPolicy::Inherited);
        QCOMPARE(toItem(item, true).pinned, false);
    }

    void testRootContainerItem()
    {
        const Item root = rootContainerItem(QStringLiteral("ownCloud"));
        QCOMPARE(root.id, rootContainerId());
        QCOMPARE(root.parentId, rootContainerId());
        QCOMPARE(root.name, QStringLiteral("ownCloud"));
        QVERIFY(root.isDir);
        QCOMPARE(root.caps, Capability::AllowsReading | Capability::AllowsContentEnumerating);
        QCOMPARE(root.policy, ContentPolicy::Inherited);
    }

    void testDirectorySizeIsNotSent()
    {
        // a directory's size and mtime never trigger an update, so the size isn't sent; the mtime is, best-effort
        auto stored = dir();
        stored.size = 123456;
        stored.mtime = 1700000123;
        const Item item = toItem(stored, true);
        QCOMPARE(item.size, qint64(0));
        QCOMPARE(item.mtime, qint64(1700000123));
        QCOMPARE(toItem(spaceRoot(), true).size, qint64(0));
    }

    void testPageTokenRoundTrip_data()
    {
        QTest::addColumn<QByteArray>("uuid");
        QTest::addColumn<qint64>("startSeq");
        QTest::addColumn<QString>("lastId");
        QTest::newRow("plain") << QByteArrayLiteral("7c1f0e1a-0000-4000-8000-000000000001") << qint64(42) << QStringLiteral("id-1");
        QTest::newRow("seq 0") << QByteArrayLiteral("uuid") << qint64(0) << QStringLiteral("x");
        QTest::newRow("separator in the id") << QByteArrayLiteral("uuid") << qint64(7) << QStringLiteral("a|b||c|");
        QTest::newRow("unicode id") << QByteArrayLiteral("uuid") << qint64(1) << QStringLiteral("пятницы-ü");
        QTest::newRow("empty id") << QByteArrayLiteral("uuid") << qint64(3) << QString();
        QTest::newRow("large seq") << QByteArrayLiteral("uuid") << std::numeric_limits<qint64>::max() << QStringLiteral("z");
    }

    void testPageTokenRoundTrip()
    {
        QFETCH(QByteArray, uuid);
        QFETCH(qint64, startSeq);
        QFETCH(QString, lastId);

        const QByteArray token = encodePageToken(uuid, startSeq, lastId);
        QByteArray decodedUuid;
        qint64 decodedSeq = -1;
        QString decodedId;
        QVERIFY(decodePageToken(token, &decodedUuid, &decodedSeq, &decodedId));
        QCOMPARE(decodedUuid, uuid);
        QCOMPARE(decodedSeq, startSeq);
        QCOMPARE(decodedId, lastId);
    }

    void testMalformedPageToken_data()
    {
        QTest::addColumn<QByteArray>("token");
        QTest::newRow("empty") << QByteArray();
        QTest::newRow("no separator") << QByteArrayLiteral("garbage");
        QTest::newRow("one separator") << QByteArrayLiteral("uuid|12");
        QTest::newRow("no uuid") << QByteArrayLiteral("|12|id");
        QTest::newRow("no seq") << QByteArrayLiteral("uuid||id");
        QTest::newRow("seq not a number") << QByteArrayLiteral("uuid|x|id");
        QTest::newRow("negative seq") << QByteArrayLiteral("uuid|-1|id");
    }

    void testMalformedPageToken()
    {
        QFETCH(QByteArray, token);
        QByteArray uuid;
        qint64 seq = 0;
        QString lastId;
        QVERIFY(!decodePageToken(token, &uuid, &seq, &lastId));
    }
};

QTEST_GUILESS_MAIN(TestItemConversion)
#include "testitemconversion.moc"
