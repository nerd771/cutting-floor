// SPDX-License-Identifier: GPL-3.0-or-later
//
// Standalone tests for Cutting Floor state/scanning helpers (PicksStore and
// folder scanning). No QtTest dependency: plain main() returning non-zero on
// failure. All file writes go to temporary directories; the default picks path
// is only inspected, never written.

#include "folderscanner.h"
#include "picksstore.h"
#include "savedstore.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileDevice>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QSet>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>

#include <cstdio>
#include <thread>
#include <vector>

using namespace cf;

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++g_checks;                                                                      \
        if (!(cond)) {                                                                   \
            ++g_failures;                                                                \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
        }                                                                                \
    } while (0)

static void section(const char* name)
{
    std::printf("-- %s\n", name);
    std::fflush(stdout);
}

static bool writeFile(const QString& path, const QByteArray& data)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    const bool ok = f.write(data) == data.size();
    f.close();
    return ok;
}

static QStringList allEntries(const QString& dirPath)
{
    return QDir(dirPath).entryList(
        QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot, QDir::Name);
}

static void testPicksBasics()
{
    QTemporaryDir tmp;
    CHECK(tmp.isValid());

    const QString defaultPath = PicksStore::defaultFilePath();
    CHECK(defaultPath.endsWith(QStringLiteral("/cutting-floor/picks.json")));
    CHECK(QDir::isAbsolutePath(defaultPath));

    PicksStore defaultStore;
    CHECK(defaultStore.filePath() == defaultPath);
    CHECK(defaultStore.count() == 0);

    CHECK(PicksStore::normalise(QString()).isEmpty());
    CHECK(PicksStore::normalise(QStringLiteral("   ")).isEmpty());

    const QString photoDir = tmp.filePath(QStringLiteral("photos"));
    CHECK(QDir().mkpath(photoDir));
    const QString a = QDir(photoDir).filePath(QStringLiteral("a.jpg"));
    const QString b = QDir(photoDir).filePath(QStringLiteral("b.jpg"));
    const QString c = QDir(photoDir).filePath(QStringLiteral("c.jpg"));

    const QString absA = PicksStore::normalise(a);
    CHECK(QDir::isAbsolutePath(absA));
    CHECK(absA == QDir::cleanPath(QFileInfo(a).absoluteFilePath()));
    CHECK(PicksStore::normalise(a + QStringLiteral("/../a.jpg")) == absA);
    CHECK(PicksStore::normalise(a + QStringLiteral("/./")) == absA);
    CHECK(PicksStore::normalise(QDir::current().relativeFilePath(a)) == absA);
    const QString missing = tmp.filePath(QStringLiteral("not-mounted-drive/photo.jpg"));
    CHECK(PicksStore::normalise(missing) == missing);

    // Missing file: clean false result, no stale state.
    PicksStore missingStore(tmp.filePath(QStringLiteral("missing/picks.json")));
    CHECK(!missingStore.load());
    CHECK(missingStore.count() == 0);
    CHECK(missingStore.picks().isEmpty());

    PicksStore dirStore(tmp.path());
    CHECK(!dirStore.load());
    CHECK(dirStore.count() == 0);

    PicksStore store(tmp.filePath(QStringLiteral("picks.json")));
    CHECK(!store.isPicked(QString()));
    CHECK(!store.isPicked(QStringLiteral("   ")));
    CHECK(!store.setPicked(QString(), true));
    CHECK(!store.toggle(QString()));

    CHECK(store.setPicked(a, true));
    CHECK(!store.setPicked(a, true));
    CHECK(store.count() == 1);
    CHECK(store.isPicked(a));
    CHECK(store.isPicked(a + QStringLiteral("/../a.jpg")));
    CHECK(!store.isPicked(b));

    CHECK(store.setPicked(b, true));
    CHECK(store.count() == 2);
    CHECK(store.setPicked(a, false));
    CHECK(!store.setPicked(a, false));
    CHECK(store.count() == 1);
    CHECK(!store.isPicked(a));
    CHECK(store.isPicked(b));

    CHECK(store.toggle(b));
    CHECK(!store.isPicked(b));
    CHECK(store.count() == 0);
    CHECK(store.toggle(a));
    CHECK(store.isPicked(a));
    CHECK(store.count() == 1);

    QSet<QString> input;
    input.insert(a);
    input.insert(a + QStringLiteral("/../a.jpg"));
    input.insert(b);
    input.insert(QString());
    input.insert(QStringLiteral("   "));
    CHECK(store.setPicks(input));
    CHECK(store.count() == 2);
    CHECK(store.isPicked(a));
    CHECK(store.isPicked(b));
    CHECK(!store.setPicks(input)); // same normalised set: no change

    QSet<QString> input2;
    input2.insert(c);
    input2.insert(a);
    CHECK(store.setPicks(input2));
    CHECK(store.count() == 2);
    CHECK(store.isPicked(a));
    CHECK(store.isPicked(c));
    CHECK(!store.isPicked(b));

    const QStringList sorted = store.sortedPicks();
    CHECK(sorted.size() == 2);
    CHECK(sorted.at(0) < sorted.at(1));
    CHECK(sorted.contains(a));
    CHECK(sorted.contains(c));

    CHECK(store.countInPaths({a, c, b, QString(), QStringLiteral("   ")}) == 2);
    CHECK(store.countInPaths({a, a}) == 2);
    CHECK(store.countInPaths({}) == 0);

    CHECK(store.clearPaths({b, QString(), QStringLiteral("   ")}) == 0);
    CHECK(store.clearPaths({a, a + QStringLiteral("/../a.jpg"), c}) == 2);
    CHECK(store.count() == 0);

    // setPicks on an empty store with only empty/duplicate inputs.
    QSet<QString> empties;
    empties.insert(QString());
    empties.insert(QStringLiteral("   "));
    CHECK(!store.setPicks(empties));
    CHECK(store.count() == 0);
}

static void testPicksPersistence()
{
    QTemporaryDir tmp;
    CHECK(tmp.isValid());

    const QString photoDir = tmp.filePath(QStringLiteral("photos"));
    CHECK(QDir().mkpath(photoDir));
    const QString a = QDir(photoDir).filePath(QStringLiteral("a.jpg"));
    const QString b = QDir(photoDir).filePath(QStringLiteral("b.jpg"));
    const QString c = QDir(photoDir).filePath(QStringLiteral("c.jpg"));
    CHECK(writeFile(a, QByteArrayLiteral("fake-a")));
    CHECK(writeFile(b, QByteArrayLiteral("fake-b")));
    CHECK(writeFile(c, QByteArrayLiteral("fake-c")));
    CHECK(writeFile(QDir(photoDir).filePath(QStringLiteral("notes.txt")), QByteArrayLiteral("notes")));
    const QStringList photoEntriesBefore = allEntries(photoDir);

    const QString picksPath = tmp.filePath(QStringLiteral("state/nested/picks.json"));
    PicksStore store(picksPath);
    CHECK(store.filePath() == picksPath);
    CHECK(!QFileInfo::exists(picksPath));
    CHECK(store.setPicked(b, true));
    CHECK(store.setPicked(a, true));
    CHECK(!store.setPicked(b + QStringLiteral("/../b.jpg"), true));
    CHECK(store.save());
    CHECK(QFileInfo::exists(picksPath));
    CHECK(QFileInfo(picksPath).isFile());

    // Saving picks must never pollute the photo folder.
    CHECK(allEntries(photoDir) == photoEntriesBefore);
    CHECK(allEntries(QFileInfo(picksPath).absolutePath()) == QStringList{QStringLiteral("picks.json")});

    QFile file(picksPath);
    CHECK(file.open(QIODevice::ReadOnly));
    const QByteArray payload = file.readAll();
    file.close();
    QJsonParseError parseError{};
    const QJsonDocument doc = QJsonDocument::fromJson(payload, &parseError);
    CHECK(parseError.error == QJsonParseError::NoError);
    CHECK(doc.isObject());
    const QJsonObject root = doc.object();
    CHECK(root.value(QStringLiteral("version")).isDouble());
    CHECK(root.value(QStringLiteral("version")).toInt() == 1);
    CHECK(root.value(QStringLiteral("picks")).isArray());
    const QJsonArray arr = root.value(QStringLiteral("picks")).toArray();
    CHECK(arr.size() == 2);
    CHECK(arr.at(0).isString());
    CHECK(arr.at(1).isString());
    CHECK(arr.at(0).toString() == a);
    CHECK(arr.at(1).toString() == b);
    CHECK(arr.at(0).toString() < arr.at(1).toString());

    PicksStore reloaded(picksPath);
    CHECK(reloaded.load());
    CHECK(reloaded.count() == 2);
    CHECK(reloaded.isPicked(a));
    CHECK(reloaded.isPicked(b));
    CHECK(reloaded.picks() == store.picks());

    // Persistence across two independent instances.
    PicksStore other(picksPath);
    CHECK(other.load());
    CHECK(other.setPicked(c, true));
    CHECK(other.setPicked(a, false));
    CHECK(other.save());
    CHECK(store.load());
    CHECK(store.count() == 2);
    CHECK(!store.isPicked(a));
    CHECK(store.isPicked(b));
    CHECK(store.isPicked(c));

    // Atomic overwrite of an existing picks file.
    PicksStore overwriter(picksPath);
    CHECK(overwriter.setPicks({a, c}));
    CHECK(overwriter.save());
    CHECK(reloaded.load());
    CHECK(reloaded.count() == 2);
    CHECK(reloaded.isPicked(a));
    CHECK(reloaded.isPicked(c));
    CHECK(!reloaded.isPicked(b));
    CHECK(allEntries(QFileInfo(picksPath).absolutePath()) == QStringList{QStringLiteral("picks.json")});

    // Saving an empty set writes a valid empty array.
    PicksStore emptyStore(picksPath);
    CHECK(emptyStore.save());
    CHECK(emptyStore.load());
    CHECK(emptyStore.count() == 0);

    // No leftover temp files in the state directory after writes.
    CHECK(allEntries(QFileInfo(picksPath).absolutePath()) == QStringList{QStringLiteral("picks.json")});

    // Invalid save targets fail cleanly.
    const QString dirTarget = tmp.filePath(QStringLiteral("state/as-dir"));
    CHECK(QDir().mkpath(dirTarget));
    PicksStore badTarget(dirTarget);
    CHECK(!badTarget.save());
    CHECK(QFileInfo(dirTarget).isDir());

    const QString blocker = tmp.filePath(QStringLiteral("state/blocker"));
    CHECK(writeFile(blocker, QByteArrayLiteral("x")));
    PicksStore badParent(blocker + QStringLiteral("/picks.json"));
    CHECK(!badParent.save());

    const QString roDir = tmp.filePath(QStringLiteral("state/readonly"));
    CHECK(QDir().mkpath(roDir));
    const QString roPath = QDir(roDir).filePath(QStringLiteral("picks.json"));
    const bool chmodOk = QFile::setPermissions(roDir, QFileDevice::ReadOwner | QFileDevice::ExeOwner);
    if (chmodOk && !QFileInfo(roDir).isWritable()) {
        PicksStore roStore(roPath);
        CHECK(roStore.setPicked(a, true));
        CHECK(!roStore.save());
        CHECK(!QFileInfo::exists(roPath));
    } else {
        std::printf("   (read-only save test skipped: directory still writable)\n");
    }
    QFile::setPermissions(roDir, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner
                                   | QFileDevice::ReadGroup | QFileDevice::ExeGroup
                                   | QFileDevice::ReadOther | QFileDevice::ExeOther);
}

static void testPicksMalformed()
{
    QTemporaryDir tmp;
    CHECK(tmp.isValid());
    const QString picksPath = tmp.filePath(QStringLiteral("picks.json"));
    const QString a = tmp.filePath(QStringLiteral("a.jpg"));

    const std::vector<QByteArray> invalidPayloads = {
        QByteArray(),
        QByteArray("{not json"),
        QByteArray("[]"),
        QByteArray("\"hello\""),
        QByteArray("123"),
        QByteArray("null"),
        QByteArray("{\"version\":1,\"picks\":\"nope\"}"),
        QByteArray("{\"version\":1,\"picks\":{}}"),
        QByteArray("{\"version\":1,\"picks\":42}"),
        QByteArray("{\"version\":1}"),
        QByteArray("{\"picks\":null}"),
        QByteArray("{\"version\":\"one\",\"picks\":[]}"),
        QByteArray("{\"version\":1,\"picks\":[\"/x/a.jpg\"]} trailing"),
    };
    for (const QByteArray& payload : invalidPayloads) {
        CHECK(writeFile(picksPath, payload));
        PicksStore store(picksPath);
        CHECK(store.setPicked(a, true));
        CHECK(!store.load());
        CHECK(store.count() == 0);
        CHECK(!store.isPicked(a));
    }

    // Valid JSON without "version"; non-string entries and empties are skipped,
    // duplicates collapse, and paths are normalised.
    CHECK(writeFile(picksPath,
                    QByteArrayLiteral("{\"picks\":[\"/x/a.jpg\",\"\",42,null,{\"k\":1},[\"z\"],"
                                      "\"/x/sub/../b.jpg\",\"/x/a.jpg\"]}")));
    {
        PicksStore store(picksPath);
        CHECK(store.load());
        CHECK(store.count() == 2);
        CHECK(store.isPicked(QStringLiteral("/x/a.jpg")));
        CHECK(store.isPicked(QStringLiteral("/x/b.jpg")));
        CHECK(store.picks() == QSet<QString>({QStringLiteral("/x/a.jpg"), QStringLiteral("/x/b.jpg")}));
    }

    CHECK(writeFile(picksPath, QByteArrayLiteral("{\"version\":1,\"picks\":[]}")));
    {
        PicksStore store(picksPath);
        CHECK(store.load());
        CHECK(store.count() == 0);
    }

    CHECK(writeFile(picksPath, QByteArrayLiteral("{\"version\":1,\"picks\":[\"/y/z.jpg\"]}")));
    {
        PicksStore store(picksPath);
        CHECK(store.load());
        CHECK(store.count() == 1);
        CHECK(store.isPicked(QStringLiteral("/y/z.jpg")));
    }
}

static void testSavedBasics()
{
    const QString defaultPath = SavedStore::defaultFilePath();
    CHECK(defaultPath.endsWith(QStringLiteral("/cutting-floor/saved.json")));
    CHECK(QDir::isAbsolutePath(defaultPath));

    SavedStore store;
    CHECK(store.filePath() == defaultPath);
    CHECK(store.count() == 0);
    CHECK(!store.isSaved(QString()));
    CHECK(store.stateFor(QString()).isEmpty());
    CHECK(SavedStore::normalise(QStringLiteral("   ")).isEmpty());
    CHECK(!store.markSaved(QString(), true));
    CHECK(!store.clearPath(QStringLiteral("   ")));

    QTemporaryDir tmp;
    CHECK(tmp.isValid());
    const QString photoDir = tmp.filePath(QStringLiteral("photos"));
    CHECK(QDir().mkpath(photoDir));
    const QString a = QDir(photoDir).filePath(QStringLiteral("a.jpg"));
    const QString b = QDir(photoDir).filePath(QStringLiteral("b.jpg"));
    const QString aAbs = SavedStore::normalise(a);

    SavedStore local(tmp.filePath(QStringLiteral("saved.json")));
    CHECK(local.markSaved(a, false));
    CHECK(local.isSaved(a));
    CHECK(local.stateFor(a) == QStringLiteral("saved"));
    CHECK(!local.markSaved(a + QStringLiteral("/../a.jpg"), false)); // unchanged
    CHECK(local.markSaved(a, true));
    CHECK(local.stateFor(a) == QStringLiteral("overwritten"));
    CHECK(local.count() == 1);
    CHECK(local.markSaved(b, false));
    CHECK(local.count() == 2);
    CHECK(local.savedPaths() == QSet<QString>({aAbs, SavedStore::normalise(b)}));
    const QStringList sorted = local.sortedPaths();
    CHECK(sorted.size() == 2);
    CHECK(sorted.at(0) < sorted.at(1));
    CHECK(local.clearPath(a));
    CHECK(!local.clearPath(a));
    CHECK(local.count() == 1);
    CHECK(local.stateFor(a).isEmpty());
    CHECK(!local.isSaved(a));

    QHash<QString, QString> states;
    states.insert(a, QStringLiteral("overwritten"));
    states.insert(QString(), QStringLiteral("saved"));
    states.insert(QStringLiteral("   "), QStringLiteral("saved"));
    CHECK(local.setStates(states));
    CHECK(!local.setStates(states));
    CHECK(local.count() == 1);
    CHECK(local.stateFor(a) == QStringLiteral("overwritten"));
    CHECK(local.clearPaths({a, a, b, QString()}) == 1);
    CHECK(local.count() == 0);
}

static void testSavedPersistence()
{
    QTemporaryDir tmp;
    CHECK(tmp.isValid());
    const QString photoDir = tmp.filePath(QStringLiteral("photos"));
    CHECK(QDir().mkpath(photoDir));
    const QString a = QDir(photoDir).filePath(QStringLiteral("a.jpg"));
    const QString b = QDir(photoDir).filePath(QStringLiteral("b.jpg"));
    const QString c = QDir(photoDir).filePath(QStringLiteral("c.jpg"));
    CHECK(writeFile(a, QByteArrayLiteral("fake-a")));
    CHECK(writeFile(b, QByteArrayLiteral("fake-b")));
    CHECK(writeFile(c, QByteArrayLiteral("fake-c")));
    const QStringList before = allEntries(photoDir);

    const QString savedPath = tmp.filePath(QStringLiteral("state/nested/saved.json"));
    SavedStore store(savedPath);
    CHECK(!QFileInfo::exists(savedPath));
    CHECK(store.markSaved(b, true));
    CHECK(store.markSaved(a, false));
    CHECK(store.save());
    CHECK(QFileInfo::exists(savedPath));
    CHECK(allEntries(photoDir) == before);
    CHECK(allEntries(QFileInfo(savedPath).absolutePath()) == QStringList{QStringLiteral("saved.json")});

    QFile f(savedPath);
    CHECK(f.open(QIODevice::ReadOnly));
    const QByteArray payload = f.readAll();
    f.close();
    QJsonParseError pe{};
    const QJsonDocument doc = QJsonDocument::fromJson(payload, &pe);
    CHECK(pe.error == QJsonParseError::NoError);
    CHECK(doc.isObject());
    const QJsonObject root = doc.object();
    CHECK(root.value(QStringLiteral("version")).toInt() == 1);
    CHECK(root.value(QStringLiteral("saved")).isArray());
    const QJsonArray arr = root.value(QStringLiteral("saved")).toArray();
    CHECK(arr.size() == 2);
    CHECK(arr.at(0).isObject());
    CHECK(arr.at(0).toObject().value(QStringLiteral("path")).toString() == a);
    CHECK(arr.at(0).toObject().value(QStringLiteral("state")).toString() == QStringLiteral("saved"));
    CHECK(arr.at(1).toObject().value(QStringLiteral("path")).toString() == b);
    CHECK(arr.at(1).toObject().value(QStringLiteral("state")).toString() == QStringLiteral("overwritten"));

    SavedStore reloaded(savedPath);
    CHECK(reloaded.load());
    CHECK(reloaded.count() == 2);
    CHECK(reloaded.stateFor(a) == QStringLiteral("saved"));
    CHECK(reloaded.stateFor(b) == QStringLiteral("overwritten"));
    CHECK(reloaded.states() == store.states());

    // Clear on deletion and removeMissingInFolder prune stale entries only in
    // the requested folder.
    CHECK(QFile::remove(a));
    CHECK(store.markSaved(a, false) == false); // a still marked from before
    CHECK(store.removeMissingInFolder(photoDir) == 1);
    CHECK(!store.isSaved(a));
    CHECK(store.isSaved(b));
    const QString otherDir = tmp.filePath(QStringLiteral("other"));
    CHECK(QDir().mkpath(otherDir));
    const QString elsewhere = QDir(otherDir).filePath(QStringLiteral("x.jpg"));
    CHECK(store.markSaved(elsewhere, false));
    CHECK(store.removeMissingInFolder(photoDir) == 0);
    CHECK(store.isSaved(elsewhere));
    CHECK(store.clearPaths({b, c}) == 1);
    CHECK(store.save());
    CHECK(reloaded.load());
    CHECK(reloaded.isSaved(elsewhere));
    CHECK(!reloaded.isSaved(b));

    // Empty store writes a valid empty array.
    SavedStore emptyStore(savedPath);
    CHECK(emptyStore.save());
    CHECK(emptyStore.load());
    CHECK(emptyStore.count() == 0);
    CHECK(allEntries(QFileInfo(savedPath).absolutePath()) == QStringList{QStringLiteral("saved.json")});

    const QString blocker = tmp.filePath(QStringLiteral("blocker"));
    CHECK(writeFile(blocker, QByteArrayLiteral("x")));
    SavedStore badParent(blocker + QStringLiteral("/saved.json"));
    CHECK(!badParent.save());
    SavedStore dirTarget(QDir(photoDir).path());
    CHECK(!dirTarget.save());
}

static void testSavedMalformed()
{
    QTemporaryDir tmp;
    CHECK(tmp.isValid());
    const QString path = tmp.filePath(QStringLiteral("saved.json"));
    const QString a = tmp.filePath(QStringLiteral("a.jpg"));
    const std::vector<QByteArray> invalid = {
        QByteArray(), QByteArray("{bad"), QByteArray("[]"), QByteArray("42"),
        QByteArray("{\"version\":1}"), QByteArray("{\"version\":1,\"saved\":{}}"),
        QByteArray("{\"version\":1,\"saved\":\"x\"}"), QByteArray("{\"version\":\"one\",\"saved\":[]}"),
        QByteArray("{\"saved\":[\"/x/a.jpg\"]} trailing"),
    };
    for (const QByteArray& payload : invalid) {
        CHECK(writeFile(path, payload));
        SavedStore store(path);
        CHECK(!store.load());
        CHECK(store.count() == 0);
    }
    // String entries are accepted as "saved"; objects with bad entries skipped;
    // duplicates collapse and paths normalise.
    CHECK(writeFile(path, QByteArrayLiteral(
        "{\"saved\":[\"/x/a.jpg\",{\"path\":\"/x/sub/../b.jpg\",\"state\":\"overwritten\"},"
        "{\"path\":\"/x/c.jpg\",\"state\":\"weird\"},42,{\"state\":\"saved\"},\"/x/a.jpg\"]}")));
    SavedStore store(path);
    CHECK(store.load());
    CHECK(store.count() == 3);
    CHECK(store.stateFor(QStringLiteral("/x/a.jpg")) == QStringLiteral("saved"));
    CHECK(store.stateFor(QStringLiteral("/x/b.jpg")) == QStringLiteral("overwritten"));
    CHECK(store.stateFor(QStringLiteral("/x/c.jpg")) == QStringLiteral("saved"));
    CHECK(store.clearPath(a) == false);
}

static void testFolderScanner()
{
    QTemporaryDir tmp;
    CHECK(tmp.isValid());

    CHECK(isSupportedImageSuffix(QStringLiteral("jpg")));
    CHECK(isSupportedImageSuffix(QStringLiteral("JPG")));
    CHECK(isSupportedImageSuffix(QStringLiteral(".jpeg")));
    CHECK(isSupportedImageSuffix(QStringLiteral(".JPEG")));
    CHECK(isSupportedImageSuffix(QStringLiteral("png")));
    CHECK(isSupportedImageSuffix(QStringLiteral(".Png")));
    CHECK(isSupportedImageSuffix(QStringLiteral("webp")));
    CHECK(isSupportedImageSuffix(QStringLiteral(".WEBP")));
    CHECK(isSupportedImageSuffix(QStringLiteral("bmp")));
    CHECK(isSupportedImageSuffix(QStringLiteral(".BMP")));
    CHECK(isSupportedImageSuffix(QStringLiteral("dng")));
    CHECK(isSupportedImageSuffix(QStringLiteral(".DNG")));
    CHECK(!isSupportedImageSuffix(QString()));
    CHECK(!isSupportedImageSuffix(QStringLiteral(".")));
    CHECK(!isSupportedImageSuffix(QStringLiteral("gif")));
    CHECK(isSupportedImageSuffix(QStringLiteral("tif")));
    CHECK(isSupportedImageSuffix(QStringLiteral("tiff")));
    CHECK(isSupportedImageSuffix(QStringLiteral(".TIFF")));
    CHECK(!isSupportedImageSuffix(QStringLiteral("jpgx")));
    CHECK(!isSupportedImageSuffix(QStringLiteral("txt")));

    FolderScanCancel token;
    CHECK(!token.isCanceled());
    FolderScanCancel copy = token;
    copy.cancel();
    CHECK(copy.isCanceled());
    CHECK(token.isCanceled());

    FolderScanCancel fresh;
    CHECK(!fresh.isCanceled());
    FolderScanCancel freshCopy = fresh;
    fresh.cancel();
    CHECK(freshCopy.isCanceled());

    FolderScanCancel assigned;
    assigned = token;
    CHECK(assigned.isCanceled());

    const QString photoDir = tmp.filePath(QStringLiteral("photos"));
    CHECK(QDir().mkpath(photoDir));
    CHECK(QDir().mkpath(QDir(photoDir).filePath(QStringLiteral("sub"))));
    CHECK(QDir().mkpath(QDir(photoDir).filePath(QStringLiteral("folder.jpg"))));

    const QStringList supportedNames = {
        QStringLiteral("IMG_1.JPG"),
        QStringLiteral("img_2.jpeg"),
        QStringLiteral("IMG_3.WebP"),
        QStringLiteral("img_4.png"),
        QStringLiteral("IMG_5.bmp"),
        QStringLiteral("IMG_7.DNG"),
    };
    for (const QString& name : supportedNames)
        CHECK(writeFile(QDir(photoDir).filePath(name), QByteArrayLiteral("x")));
    CHECK(writeFile(QDir(photoDir).filePath(QStringLiteral(".hidden.jpg")), QByteArrayLiteral("x")));
    CHECK(writeFile(QDir(photoDir).filePath(QStringLiteral("notes.txt")), QByteArrayLiteral("x")));
    CHECK(writeFile(QDir(photoDir).filePath(QStringLiteral("clip.gif")), QByteArrayLiteral("x")));
    CHECK(writeFile(QDir(photoDir).filePath(QStringLiteral("scan.tiff")), QByteArrayLiteral("x")));
    CHECK(writeFile(QDir(photoDir).filePath(QStringLiteral("sub/IMG_6.jpg")), QByteArrayLiteral("x")));
    CHECK(writeFile(QDir(photoDir).filePath(QStringLiteral("folder.jpg/inside.jpg")), QByteArrayLiteral("x")));

    const QString cleanPhotoDir = QDir::cleanPath(QFileInfo(photoDir).absoluteFilePath());

    FolderScanCancel quiet;
    const FolderScanResult res = scanImageFolder(photoDir, quiet);
    CHECK(res.error.isEmpty());
    CHECK(!res.canceled);
    CHECK(res.folder == cleanPhotoDir);
    CHECK(res.files.size() == 7);
    for (const QString& name : supportedNames) {
        const QString abs = QDir(photoDir).filePath(name);
        CHECK(res.files.contains(abs));
    }
    CHECK(res.files.contains(QDir(photoDir).filePath(QStringLiteral("scan.tiff"))));
    CHECK(!res.files.contains(QDir(photoDir).filePath(QStringLiteral(".hidden.jpg"))));
    CHECK(!res.files.contains(QDir(photoDir).filePath(QStringLiteral("notes.txt"))));
    CHECK(!res.files.contains(QDir(photoDir).filePath(QStringLiteral("clip.gif"))));
    CHECK(!res.files.contains(QDir(photoDir).filePath(QStringLiteral("sub/IMG_6.jpg"))));
    CHECK(!res.files.contains(QDir(photoDir).filePath(QStringLiteral("folder.jpg"))));
    for (const QString& path : res.files) {
        CHECK(QDir::isAbsolutePath(path));
        CHECK(QFileInfo(path).isFile());
    }

    const FolderScanResult cleaned = scanImageFolder(photoDir + QStringLiteral("/sub/.."), quiet);
    CHECK(cleaned.error.isEmpty());
    CHECK(!cleaned.canceled);
    CHECK(cleaned.folder == cleanPhotoDir);
    CHECK(cleaned.files.size() == 7);

    const QString emptyDir = tmp.filePath(QStringLiteral("empty"));
    CHECK(QDir().mkpath(emptyDir));
    const FolderScanResult emptyRes = scanImageFolder(emptyDir, quiet);
    CHECK(emptyRes.error.isEmpty());
    CHECK(!emptyRes.canceled);
    CHECK(emptyRes.files.isEmpty());
    CHECK(emptyRes.folder == QDir::cleanPath(QFileInfo(emptyDir).absoluteFilePath()));

    const QString missingDir = tmp.filePath(QStringLiteral("missing"));
    const FolderScanResult missing = scanImageFolder(missingDir, quiet);
    CHECK(missing.error == QStringLiteral("Folder does not exist"));
    CHECK(!missing.canceled);
    CHECK(missing.files.isEmpty());

    const FolderScanResult notAFolder = scanImageFolder(QDir(photoDir).filePath(QStringLiteral("notes.txt")), quiet);
    CHECK(notAFolder.error == QStringLiteral("Folder does not exist"));
    CHECK(!notAFolder.canceled);
    CHECK(notAFolder.files.isEmpty());

    const FolderScanResult emptyPath = scanImageFolder(QString(), quiet);
    CHECK(emptyPath.error == QStringLiteral("Folder does not exist"));
    CHECK(!emptyPath.canceled);
    CHECK(emptyPath.files.isEmpty());
    CHECK(emptyPath.folder.isEmpty());

    FolderScanCancel preCanceled;
    preCanceled.cancel();
    const FolderScanResult canceledRes = scanImageFolder(photoDir, preCanceled);
    CHECK(canceledRes.canceled);
    CHECK(canceledRes.files.isEmpty());
    CHECK(canceledRes.error.isEmpty());

    // Unreadable folder: only assert when permissions actually deny access
    // (running as root can still read a 000 directory).
    const QString noAccessDir = tmp.filePath(QStringLiteral("noaccess"));
    CHECK(QDir().mkpath(noAccessDir));
    CHECK(writeFile(QDir(noAccessDir).filePath(QStringLiteral("inside.jpg")), QByteArrayLiteral("x")));
    const QFileDevice::Permissions originalPerms = QFileInfo(noAccessDir).permissions();
    const bool chmodOk = QFile::setPermissions(noAccessDir, QFileDevice::Permissions());
    if (chmodOk && !QFileInfo(noAccessDir).isReadable()) {
        const FolderScanResult denied = scanImageFolder(noAccessDir, quiet);
        CHECK(!denied.canceled);
        CHECK(denied.error == QStringLiteral("Folder is not readable"));
        CHECK(denied.files.isEmpty());
    } else {
        std::printf("   (unreadable-folder test skipped: directory still readable)\n");
    }
    QFile::setPermissions(noAccessDir, originalPerms | QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                           | QFileDevice::ExeOwner);
}

static void testSortImageFiles()
{
    CHECK(sortImageFiles(QStringList()).isEmpty());

    {
        const QStringList got = sortImageFiles({
            QStringLiteral("IMG_10.JPG"),
            QStringLiteral("img_2.JPG"),
            QStringLiteral("img_11.jpg"),
            QStringLiteral("IMG_1.jpg"),
        });
        const QStringList want = {
            QStringLiteral("IMG_1.jpg"),
            QStringLiteral("img_2.JPG"),
            QStringLiteral("IMG_10.JPG"),
            QStringLiteral("img_11.jpg"),
        };
        CHECK(got == want);
    }

    {
        const QStringList got = sortImageFiles({
            QStringLiteral("/photos/IMG_10.JPG"),
            QStringLiteral("/photos/img_2.JPG"),
            QStringLiteral("/photos/IMG_1.jpg"),
        });
        const QStringList want = {
            QStringLiteral("/photos/IMG_1.jpg"),
            QStringLiteral("/photos/img_2.JPG"),
            QStringLiteral("/photos/IMG_10.JPG"),
        };
        CHECK(got == want);
    }

    // Ordering is by file name, not by full path.
    {
        const QStringList got = sortImageFiles({
            QStringLiteral("/z/IMG_10.jpg"),
            QStringLiteral("/a/IMG_2.jpg"),
            QStringLiteral("/m/IMG_1.jpg"),
        });
        const QStringList want = {
            QStringLiteral("/m/IMG_1.jpg"),
            QStringLiteral("/a/IMG_2.jpg"),
            QStringLiteral("/z/IMG_10.jpg"),
        };
        CHECK(got == want);
    }

    // Same file names in different folders: deterministic tie-break by path.
    {
        const QStringList gotA = sortImageFiles({
            QStringLiteral("/b/same.jpg"),
            QStringLiteral("/a/same.jpg"),
            QStringLiteral("/c/other.jpg"),
        });
        const QStringList gotB = sortImageFiles({
            QStringLiteral("/a/same.jpg"),
            QStringLiteral("/c/other.jpg"),
            QStringLiteral("/b/same.jpg"),
        });
        const QStringList want = {
            QStringLiteral("/c/other.jpg"),
            QStringLiteral("/a/same.jpg"),
            QStringLiteral("/b/same.jpg"),
        };
        CHECK(gotA == gotB);
        CHECK(gotA == want);
    }

    // _edited copies group immediately after their original, never before it.
    {
        const QStringList got = sortImageFiles({
            QStringLiteral("/photos/R0010261_edited.jpg"),
            QStringLiteral("/photos/R0010262.JPG"),
            QStringLiteral("/photos/R0010260_edited.jpg"),
            QStringLiteral("/photos/R0010261.JPG"),
            QStringLiteral("/photos/R0010260.JPG"),
            QStringLiteral("/photos/R0010261_EDITED.JPG"),
        });
        const QStringList want = {
            QStringLiteral("/photos/R0010260.JPG"),
            QStringLiteral("/photos/R0010260_edited.jpg"),
            QStringLiteral("/photos/R0010261.JPG"),
            QStringLiteral("/photos/R0010261_EDITED.JPG"),
            QStringLiteral("/photos/R0010261_edited.jpg"),
            QStringLiteral("/photos/R0010262.JPG"),
        };
        CHECK(got == want);
    }
}

static void testConcurrency()
{
    QTemporaryDir tmp;
    CHECK(tmp.isValid());
    const QString dirPath = tmp.filePath(QStringLiteral("many"));
    CHECK(QDir().mkpath(dirPath));

    constexpr int kFiles = 200;
    const QByteArray content = QByteArrayLiteral("x");
    for (int i = 0; i < kFiles; ++i) {
        const QString name = QStringLiteral("IMG_%1.jpg").arg(i, 3, 10, QLatin1Char('0'));
        CHECK(writeFile(QDir(dirPath).filePath(name), content));
    }

    FolderScanCancel quiet;
    const FolderScanResult all = scanImageFolder(dirPath, quiet);
    CHECK(all.error.isEmpty());
    CHECK(!all.canceled);
    CHECK(all.files.size() == kFiles);

    // Scan in a worker while the main thread cancels through a shared token.
    for (int iter = 0; iter < 4; ++iter) {
        FolderScanCancel token;
        FolderScanCancel workerToken = token;
        FolderScanResult result;
        std::thread worker([&dirPath, workerToken, &result]() {
            result = scanImageFolder(dirPath, workerToken);
        });
        if (iter % 2 == 0)
            std::this_thread::yield();
        token.cancel();
        worker.join();
        CHECK(result.error.isEmpty());
        if (result.canceled)
            CHECK(result.files.isEmpty());
        else
            CHECK(result.files.size() == kFiles);
    }

    // Scan in the main thread while another thread cancels a copied token.
    for (int iter = 0; iter < 4; ++iter) {
        FolderScanCancel token;
        FolderScanCancel cancellerToken = token;
        std::thread canceller([&cancellerToken]() { cancellerToken.cancel(); });
        const FolderScanResult res = scanImageFolder(dirPath, token);
        canceller.join();
        CHECK(res.error.isEmpty());
        if (res.canceled)
            CHECK(res.files.isEmpty());
        else
            CHECK(res.files.size() == kFiles);
    }
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    QStandardPaths::setTestModeEnabled(true);

    section(QStringLiteral("PicksStore basics").toUtf8().constData());
    testPicksBasics();
    section(QStringLiteral("PicksStore persistence").toUtf8().constData());
    testPicksPersistence();
    section(QStringLiteral("PicksStore malformed input").toUtf8().constData());
    testPicksMalformed();
    section(QStringLiteral("SavedStore basics").toUtf8().constData());
    testSavedBasics();
    section(QStringLiteral("SavedStore persistence").toUtf8().constData());
    testSavedPersistence();
    section(QStringLiteral("SavedStore malformed input").toUtf8().constData());
    testSavedMalformed();
    section(QStringLiteral("Folder scanning").toUtf8().constData());
    testFolderScanner();
    section(QStringLiteral("Natural sorting").toUtf8().constData());
    testSortImageFiles();
    section(QStringLiteral("Scan cancellation concurrency").toUtf8().constData());
    testConcurrency();

    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
