#include "catalog_sync.h"
#include "download_workers.h"
#include "install_pipeline_internal.h"
#include "manifest_probe.h"
#include "online_fix_embed.h"
#include "steam_launch_internal.h"
#include "steamidra_plugin.h"

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QTemporaryDir>
#include <QLocale>
#include <QProcess>
#include <QUuid>
#include <QtTest>

#if defined(Q_OS_WIN)
#  include <windows.h>
#endif

#include <stdexcept>

using namespace steamidra;
using namespace Qt::StringLiterals;

namespace {

const auto markerName = u".arachnel-steamidra-files"_s;
const auto launchMarkerName = u".arachnel-steamidra"_s;

// Launch repair writes Steam settings on Windows; give it a disposable HKCU.
class LaunchRegistry {
public:
    LaunchRegistry()
    {
#if defined(Q_OS_WIN)
        if (RegCreateKeyExW(HKEY_CURRENT_USER, m_path.c_str(), 0, nullptr, REG_OPTION_NON_VOLATILE,
                            KEY_ALL_ACCESS, nullptr, &m_key, nullptr) == ERROR_SUCCESS)
            m_valid = RegOverridePredefKey(HKEY_CURRENT_USER, m_key) == ERROR_SUCCESS;
#endif
    }

    ~LaunchRegistry()
    {
#if defined(Q_OS_WIN)
        if (m_valid)
            RegOverridePredefKey(HKEY_CURRENT_USER, nullptr);
        if (m_key) {
            RegCloseKey(m_key);
            RegDeleteTreeW(HKEY_CURRENT_USER, m_path.c_str());
        }
#endif
    }

    bool isValid() const { return m_valid; }
    LaunchRegistry(const LaunchRegistry&) = delete;
    LaunchRegistry& operator=(const LaunchRegistry&) = delete;

private:
#if defined(Q_OS_WIN)
    const std::wstring m_path =
        (u"Software\\SteamidraPluginTests-"_s + QUuid::createUuid().toString()).toStdWString();
    HKEY m_key = nullptr;
    bool m_valid = false;
#else
    bool m_valid = true;
#endif
};

bool writeFile(const QDir& root, const QString& name, const QByteArray& bytes = "abc")
{
    const QString path = root.filePath(name);
    QFile file(path);
    return QDir().mkpath(QFileInfo(path).absolutePath()) && file.open(QIODevice::WriteOnly)
           && file.write(bytes) == bytes.size() && file.flush();
}

QByteArray readFile(const QDir& root, const QString& name)
{
    QFile file(root.filePath(name));
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

QMap<QString, QByteArray> snapshotFiles(const QDir& root)
{
    QMap<QString, QByteArray> files;
    QDirIterator it(root.path(), QDir::Files | QDir::Hidden | QDir::System,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString name = root.relativeFilePath(it.next());
        files.insert(name, readFile(root, name));
    }
    return files;
}

QByteArray minimalPe(quint16 machine, const QByteArray& tag = {})
{
    // The smoke fixtures use the same tiny MZ/PE header; these files are never loaded.
    QByteArray bytes(0x80, '\0');
    bytes.replace(0, 2, "MZ");
    bytes[0x3c] = 0x40;
    bytes.replace(0x40, 2, "PE");
    bytes[0x44] = char(machine & 0xff);
    bytes[0x45] = char(machine >> 8);
    return bytes + tag;
}

QJsonObject onlineFixSettings(const QDir& kit)
{
    return {{u"onlineFixSourceDir"_s, u" "_s + kit.path() + u" "_s}};
}

QJsonObject fileEntry(const QString& path, const QByteArray& bytes = "abc")
{
    return {{u"path"_s, path}, {u"dir"_s, false}, {u"size"_s, bytes.size()},
            {u"sha1"_s, QString::fromLatin1(QCryptographicHash::hash(
                            bytes, QCryptographicHash::Sha1).toHex())}};
}

QJsonObject dirEntry(const QString& path)
{
    return {{u"path"_s, path}, {u"dir"_s, true}};
}

QJsonObject depot(const QString& id, const QJsonArray& files)
{
    return {{u"depotId"_s, id}, {u"manifestId"_s, u"42"_s}, {u"files"_s, files}};
}

QJsonObject inventory(const QJsonArray& depots)
{
    return {{u"version"_s, 1}, {u"appId"_s, u"100"_s}, {u"os"_s, u"windows"_s},
            {u"depots"_s, depots}};
}

QByteArray steamInfo(const QJsonObject& app)
{
    return QJsonDocument(QJsonObject{{u"data"_s, QJsonObject{{u"100"_s, app}}}}).toJson();
}

QJsonObject launchEntry(const QString& exe, const QString& type = {}, const QString& os = {})
{
    return {{u"executable"_s, exe}, {u"type"_s, type},
            {u"config"_s, QJsonObject{{u"oslist"_s, os}}}};
}

void putLe16(QByteArray& out, quint16 value)
{
    out.append(char(value & 0xff));
    out.append(char((value >> 8) & 0xff));
}

void putLe32(QByteArray& out, quint32 value)
{
    putLe16(out, quint16(value & 0xffff));
    putLe16(out, quint16((value >> 16) & 0xffff));
}

// Stored ZIP local file header; enough for manifest_probe's header walk.
QByteArray localZipEntry(const QByteArray& name, const QByteArray& data = {})
{
    QByteArray out;
    putLe32(out, 0x04034b50u);
    putLe16(out, 20);
    putLe16(out, 0);
    putLe16(out, 0); // stored
    putLe16(out, 0);
    putLe16(out, 0);
    putLe32(out, 0);
    putLe32(out, quint32(data.size()));
    putLe32(out, quint32(data.size()));
    putLe16(out, quint16(name.size()));
    putLe16(out, 0);
    out.append(name);
    out.append(data);
    return out;
}

QByteArray probeManifestZip(const QList<QByteArray>& names)
{
    QByteArray zip;
    for (const QByteArray& name : names)
        zip.append(localZipEntry(name));
    // Real relay packages end with the central directory / EOCD record.
    putLe32(zip, 0x02014b50u);
    return zip;
}

void writeProbeMarker(const QDir& root, const QJsonObject& manifests,
                      const QString& appId = u"100"_s)
{
    const QJsonObject payload{{u"appid"_s, appId}, {u"manifests"_s, manifests}};
    writeFile(root, u".arachnel-steamidra"_s, QJsonDocument(payload).toJson());
}

QByteArray probeRequest(const QDir& root, const QString& appId = u"100"_s)
{
    return QJsonDocument(QJsonObject{{u"appId"_s, appId},
                                     {u"installPath"_s, root.path()}})
        .toJson(QJsonDocument::Compact);
}

QString probeResult(const QByteArray& response)
{
    return QJsonDocument::fromJson(response).object().value(u"result"_s).toString();
}

} // namespace

class PluginTests : public QObject {
    Q_OBJECT

private slots:
    void stagedAddonReplacement()
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const QDir root(temp.path());
        QVERIFY(writeFile(root, u"game/mod.dat"_s, "old"));
        // Stored ZIP containing mod.dat and bin/test.dat.
        const auto zip = QByteArray::fromBase64(
            "UEsDBBQAAAAAAPKDnV1FRONrAwAAAAMAAAAHAAAAbW9kLmRhdG5ld1BLAwQUAAAAAADyg51dwkEkNQMA"
            "AAADAAAADAAAAGJpbi90ZXN0LmRhdGFiY1BLAQIUABQAAAAAAPKDnV1FRONrAwAAAAMAAAAHAAAAAAAA"
            "AAAAAACAAQAAAABtb2QuZGF0UEsBAhQAFAAAAAAA8oOdXcJBJDUDAAAAAwAAAAwAAAAAAAAAAAAAAIAB"
            "KAAAAGJpbi90ZXN0LmRhdFBLBQYAAAAAAgACAG8AAABVAAAAAAA=");
        auto corrupt = zip;
        corrupt.replace("abc", "xyz"); // second member fails CRC after the first is extracted
        const auto install = [&] {
            return installAddonZip(root.filePath(u"mod.zip"_s), root.filePath(u"game"_s), nullptr);
        };
        QVERIFY(writeFile(root, u"mod.zip"_s, corrupt));
        QVERIFY(!install());
        QCOMPARE(readFile(root, u"game/mod.dat"_s), QByteArray("old"));
        QVERIFY(writeFile(root, u"mod.zip"_s, zip));
        QVERIFY(install());
        QCOMPARE(readFile(root, u"game/mod.dat"_s), QByteArray("new"));
        QCOMPARE(readFile(root, u"game/bin/test.dat"_s), QByteArray("abc"));
    }

    void electronLaunchKeepsUserFiles()
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const QDir root(temp.path());
        QVERIFY(writeFile(root, u"LICENSE.electron.txt"_s));
        QVERIFY(writeFile(root, u"winmm.dll"_s, "mod"));
        repairOnlineFixBeforeLaunch(root.path(), u"100"_s, {});
        QCOMPARE(readFile(root, u"winmm.dll"_s), QByteArray("mod"));
    }

    void launchStaysInsideInstall()
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const QDir root(temp.path());
        QVERIFY(root.mkdir(u"game"_s));
        QVERIFY(writeFile(root, u"outside.exe"_s));
        const auto steam = [](const QString&, int, const auto&, QString*) {
            const QJsonObject launch{{u"0"_s, launchEntry(u"../outside.exe"_s)}};
            return steamInfo({{u"config"_s, QJsonObject{{u"launch"_s, launch}}}});
        };
        const auto game = root.filePath(u"game"_s);
        QVERIFY(resolveInstallLaunch(game, u"100"_s, steam).path.isEmpty());
        QVERIFY(collectLaunchOptions(game, u"100"_s, steam).isEmpty());
    }

    void standaloneAddonReplacement()
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QDir root(temp.path());
        QVERIFY(writeFile(root, u"game/mod.dat"_s, "old"));
        const auto game = root.filePath(u"game"_s);
        const auto path = root.filePath(u"game/mod.dat"_s);
        QVERIFY(installAddonZip(path, game, nullptr));
        QVERIFY(QFileInfo::exists(path));
        QVERIFY(root.mkpath(u"broken/mod.dat"_s));
        QVERIFY(!installAddonZip(root.filePath(u"broken/mod.dat"_s), game, nullptr));
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), QByteArray("old"));
        file.close();
        QVERIFY(writeFile(root, u"mod.dat"_s, "new"));
        QVERIFY(installAddonZip(root.filePath(u"mod.dat"_s), game, nullptr));
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), QByteArray("new"));
    }

    void catalogAppIdFallbacks()
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const QDir root(temp.path());
        QVERIFY(writeFile(root, u"catalog.json"_s, R"([
            {"appid":123,"title":"Numeric"},
            {"appid":"456","title":"String"},
            {"id":"steam-789","title":"From ID"},
            {"steamAppId":4000000000,"title":"Large"},
            {"steamAppId":0,"title":"Zero"},
            {"steamAppId":-1,"title":"Negative"},
            {"steamAppId":4294967296,"title":"Overflow"},
            {"title":"Missing"}
        ])"));
        QStringList ids;
        for (const auto& entry : loadCatalogEntriesFromFile(root.filePath(u"catalog.json"_s)))
            ids.append(entry.steamAppId);
        ids.sort();
        QCOMPARE(ids, (QStringList{u"123"_s, u"4000000000"_s, u"456"_s, u"789"_s}));
    }

    void smallCatalogSurvivesOfflineRefresh()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PluginSettings settings;
        settings.manifestCatalogUrl = u"invalid://offline"_s;
        QJsonArray entries;
        for (int i = 0; i < 10; ++i)
            entries.append(QJsonObject{{u"steamAppId"_s, QString::number(i + 1)}});
        const auto cache = QJsonDocument(QJsonObject{
            {u"catalogKind"_s, u"installable-manifest"_s}, {u"count"_s, 10},
            {u"entries"_s, entries}}).toJson();
        QVERIFY(writeFile(QDir(dir.path()), u"cache.json"_s, cache));
        const auto path = dir.filePath(u"cache.json"_s);
        QCOMPARE(syncManifestCatalog(settings, path, false), path);
        QCOMPARE(syncManifestCatalog(settings, path, true), path);
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), cache);
    }

#if defined(Q_OS_LINUX)
    void workersFollowDiskType()
    {
        QTemporaryDir sys;
        QVERIFY(sys.isValid());
        const QDir disk(sys.path());
        const auto partition = disk.filePath(u"sdb1"_s);
        QVERIFY(writeFile(disk, u"sdb1/partition"_s, "1\n"));
        QCOMPARE(downloadWorkersForDevice(partition), 24);
        QVERIFY(writeFile(disk, u"queue/rotational"_s, "1\n"));
        QCOMPARE(downloadWorkersForDevice(disk.path()), 4);
        QCOMPARE(downloadWorkersForDevice(partition), 4);
        QVERIFY(writeFile(disk, u"queue/rotational"_s, "0\n"));
        QCOMPARE(downloadWorkersForDevice(partition), 24);
    }
#endif
    void otherOsCleanup();
    void otherOsStopsBeforeNextRemoval();
    void otherOsBundleKeepsShippedAndProtected();
#if defined(Q_OS_WIN)
    void cleanupNeverFollowsJunctions();
#endif
    void reconcileWritesAndMergesInventory();
    void reconcileRetriesChangedFile();
    void reconcileRejectsUnsafeInputs_data();
    void reconcileRejectsUnsafeInputs();
    void reconcileCancellation();
    void filterDepots_data();
    void filterDepots();
    void filterDepotsManifestFallback();
    void filterDepotsKeepsIndependentMaps();
    void installPipeline_data();
    void installPipeline();
    void depotKeyRetry_data();
    void depotKeyRetry();
    void ownedDownloadValidation_data();
    void ownedDownloadValidation();
    void ownedDownloadResult_data();
    void ownedDownloadResult();
    void collectLaunchMetadata();
    void missingDefaultLaunch();
    void catalogDetailAfterSearch();
    void collectLaunchHeuristic();
    void embedOnlineFixGuards();
    void embedOnlineFixRedpoint();
    void embedSteamFix_data();
    void embedSteamFix();
    void embedX86OnlineFix_data();
    void embedX86OnlineFix();
    void embedX86OnlineFixArchive();
    void applyDlcUnlocksSteamFix();
    void applyDlcUnlocksOnlineFix();
    void applyDlcUnlocksMarkerOnly();
    void pluginLaunchUsesSelectedOptionThenSteamMarker();
    void pluginLaunchResolvesThenUsesLegacyMarker();
    void pluginLaunchSteamFallback_data();
    void pluginLaunchSteamFallback();
    void pluginLaunchOptionsDiscoverAndCache();
    void pluginDetectUpdate_data();
    void pluginDetectUpdate();
    void depotkitRequestAndProgress();
    void depotkitOsFallbackAndInvalidId();
    void depotkitStopsBeforeDownload();
    void depotkitDownloadResult_data();
    void depotkitDownloadResult();
    void manifestProbeOutcomes();
    void manifestProbeMarkerFailures();
};

void PluginTests::otherOsCleanup()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir parent(temp.path());
    QVERIFY(parent.mkdir(u"install"_s));
    QVERIFY(writeFile(parent, u"outside"_s));
    const QDir root(parent.filePath(u"install"_s));
    const QStringList kept{u"shared.dat"_s, u"Saved/save.dat"_s, u"custom.dat"_s,
                           u"steam_appid.txt"_s, u"nonempty/custom"_s,
                           u"Keep.app/Saved/steam_appid.txt"_s, u"case.dat"_s};
    QVERIFY(writeFile(root, u"duplicate.dat"_s));
    for (const QString& path : kept)
        QVERIFY(writeFile(root, path));
    QVERIFY(writeFile(root, u"other.dat"_s, "xyz"));
    QVERIFY(writeFile(root, u"Old.app/Contents/bin/old-build"_s));
    QVERIFY(writeFile(root, u"Old.app/Contents/steam_appid.txt"_s));
    QVERIFY(root.mkpath(u"empty/child"_s));
    const QJsonArray files{
        fileEntry(u"other.dat"_s), fileEntry(u"shared.dat"_s), fileEntry(u"Saved/save.dat"_s),
        fileEntry(u"custom.dat"_s, "other size"),
        // Two other-OS depots can ship one path at different sizes: either size goes.
        fileEntry(u"duplicate.dat"_s, "other size"), fileEntry(u"duplicate.dat"_s),
        // Another spelling is another file on a case-sensitive disk: its size does not count.
        fileEntry(u"case.dat"_s, "other size"), fileEntry(u"CASE.dat"_s),
        fileEntry(u"steam_appid.txt"_s), fileEntry(u"../outside"_s), fileEntry(u"missing"_s),
        fileEntry(u"nonempty"_s), dirEntry(u"Old.app"_s), dirEntry(u"Keep.app"_s),
        dirEntry(u"empty"_s), dirEntry(u"empty/child"_s)};
    const QJsonArray depots{depot(u"101"_s, {fileEntry(u"SHARED.dat"_s)})};
    removeOtherOsLeftovers(root, files, depots, [] { return true; }, [] {});
    for (const QString& path : kept)
        QVERIFY2(root.exists(path), qPrintable(path));
    QVERIFY(root.exists(u"other.dat"_s)); // same size, different bytes
    QVERIFY(!root.exists(u"duplicate.dat"_s));
    QVERIFY(root.exists(u"Old.app/Contents/bin/old-build"_s));
    QVERIFY(root.exists(u"Old.app/Contents/steam_appid.txt"_s));
    QVERIFY(!root.exists(u"empty"_s));
    QVERIFY(parent.exists(u"outside"_s));
}

void PluginTests::otherOsStopsBeforeNextRemoval()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir root(temp.path());
    QVERIFY(writeFile(root, u"first"_s));
    QVERIFY(writeFile(root, u"second"_s));
    int checks = 0;
    int safetyChecks = 0;
    const auto safe = [&] { return ++safetyChecks <= 2; };
    const auto cancel = [&] { ++checks; };
    removeOtherOsLeftovers(root, {}, {}, safe, cancel);
    QCOMPARE(checks, 0);
    QCOMPARE(safetyChecks, 0);
    removeOtherOsLeftovers(root, {fileEntry(u"first"_s), fileEntry(u"second"_s)}, {}, safe, cancel);
    QCOMPARE(checks, 3);
    QCOMPARE(safetyChecks, 3);
    QVERIFY(!root.exists(u"first"_s));
    QVERIFY(root.exists(u"second"_s));
    QVERIFY_EXCEPTION_THROWN(
        removeOtherOsLeftovers(root, {fileEntry(u"second"_s)}, {}, [] { return true; },
                               [] { throw std::runtime_error("Cancelled"); }),
        std::runtime_error);
    QVERIFY(root.exists(u"second"_s));
}

void PluginTests::otherOsBundleKeepsShippedAndProtected()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir root(temp.path());
    // A shipped file, a protected one, and a listed file at another size stay, even in a bundle.
    const QStringList kept{u"Mixed.app/Contents/shared.dat"_s, u"Mixed.app/Saved/user.sav"_s,
                           u"Gone.app/Contents/user-made"_s};
    for (const QString& path : kept)
        QVERIFY(writeFile(root, path));
    QVERIFY(writeFile(root, u"Mixed.app/Contents/old.dll"_s));
    QVERIFY(writeFile(root, u"Mixed.app/Contents/MacOS/game"_s));
    QVERIFY(writeFile(root, u"Plain/listed.bin"_s));
    QVERIFY(writeFile(root, u"Plain/unlisted.bin"_s));
    const QJsonArray files{dirEntry(u"Mixed.app"_s), dirEntry(u"Mixed.app/Contents"_s),
                           fileEntry(u"Gone.app/Contents/user-made"_s, "other size"),
                           dirEntry(u"Gone.app"_s), dirEntry(u"Plain"_s),
                           fileEntry(u"Plain/listed.bin"_s)};
    const QJsonArray depots{depot(u"101"_s, {fileEntry(u"mixed.app/contents/SHARED.dat"_s)})};
    removeOtherOsLeftovers(root, files, depots, [] { return true; }, [] {});
    for (const QString& path : kept)
        QVERIFY2(root.exists(path), qPrintable(path));
    QVERIFY(root.exists(u"Mixed.app/Contents/old.dll"_s));
    QVERIFY(root.exists(u"Mixed.app/Contents/MacOS/game"_s));
    QVERIFY(!root.exists(u"Plain/listed.bin"_s));
    // Only a .app is emptied whole: another listed directory keeps unlisted files.
    QVERIFY(root.exists(u"Plain/unlisted.bin"_s));
}

#if defined(Q_OS_WIN)
void PluginTests::cleanupNeverFollowsJunctions()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir parent(temp.path());
    QVERIFY(parent.mkpath(u"install"_s));
    QVERIFY(writeFile(parent, u"outside/other.dat"_s));
    QVERIFY(writeFile(parent, u"outside/stale.dat"_s));
    QVERIFY(parent.mkpath(u"outside/empty"_s));
    const QDir root(parent.filePath(u"install"_s));
    const int made = QProcess::execute(u"cmd.exe"_s,
        {u"/c"_s, u"mklink"_s, u"/J"_s, QDir::toNativeSeparators(root.filePath(u"link"_s)),
         QDir::toNativeSeparators(parent.filePath(u"outside"_s))});
    if (made != 0)
        QSKIP("cannot create a junction here");
    QVERIFY(root.exists(u"link/other.dat"_s));

    removeOtherOsLeftovers(root, {fileEntry(u"link/other.dat"_s), dirEntry(u"link/empty"_s),
                                  dirEntry(u"link"_s)},
                           {}, [] { return true; }, [] {});
    const auto old = inventory({depot(u"101"_s, {fileEntry(u"link/stale.dat"_s),
                                                 dirEntry(u"link/empty"_s), dirEntry(u"link"_s)})});
    QVERIFY(writeFile(root, markerName, QJsonDocument(old).toJson()));
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(u"cannot safely inspect stale"_s));
    reconcileInventory(root.path(), inventory({depot(u"101"_s, {})}), [] {}, [] { return true; });

    QVERIFY(parent.exists(u"outside/other.dat"_s));
    QVERIFY(parent.exists(u"outside/stale.dat"_s));
    QVERIFY(parent.exists(u"outside/empty"_s));
    QVERIFY(QFileInfo(root.filePath(u"link"_s)).isJunction());
}
#endif

void PluginTests::reconcileWritesAndMergesInventory()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir root(temp.path());
    const QStringList kept{u"shared"_s, u"dlc"_s, u"steam_appid.txt"_s, u"modified"_s,
                           u"resized"_s, u"disputed"_s, u"user-dir/mine"_s};
    for (const QString& path : kept)
        QVERIFY(writeFile(root, path));
    QVERIFY(writeFile(root, u"stale"_s));
    QVERIFY(writeFile(root, u"retry"_s));
    QVERIFY(writeFile(root, u"foreign"_s));
    QVERIFY(root.mkpath(u"old-dir/child"_s));
    const auto dlc = depot(u"102"_s, {fileEntry(u"dlc"_s), fileEntry(u"shared"_s)});
    const auto drop = depot(u"101"_s, {fileEntry(u"stale"_s), fileEntry(u"shared"_s),
                                     fileEntry(u"steam_appid.txt"_s), fileEntry(u"modified"_s, "xyz"),
                                     fileEntry(u"resized"_s, "longer"), fileEntry(u"missing"_s),
                                     fileEntry(u"disputed"_s), fileEntry(u"disputed"_s, "xyz"),
                                     dirEntry(u"old-dir"_s), dirEntry(u"old-dir/child"_s),
                                     dirEntry(u"user-dir"_s)});
    auto old = inventory({drop, dlc});
    old.insert(u"pending"_s, QJsonArray{fileEntry(u"retry"_s)});
    QVERIFY(writeFile(root, markerName, QJsonDocument(old).toJson()));
    auto next = inventory({depot(u"101"_s, {fileEntry(u"steam_appid.txt"_s)})});
    next.insert(u"otherOsFiles"_s, QJsonArray{fileEntry(u"foreign"_s)});
    bool sawUnchangedFiles = false;
    reconcileInventory(root.path(), next, [] {}, [&] {
        sawUnchangedFiles = root.exists(u"stale"_s) && root.exists(u"foreign"_s)
                            && readFile(root, markerName) == QJsonDocument(old).toJson();
        return true;
    });
    QVERIFY(sawUnchangedFiles);
    for (const QString& path : kept)
        QVERIFY2(root.exists(path), qPrintable(path));
    // A stale directory goes once empty; one still holding a file of the user's stays.
    QVERIFY(!root.exists(u"old-dir"_s));
    QVERIFY(!root.exists(u"stale"_s));
    QVERIFY(!root.exists(u"retry"_s));
    QVERIFY(!root.exists(u"foreign"_s));
    QCOMPARE(QJsonDocument::fromJson(readFile(root, markerName)).object(),
             inventory({depot(u"101"_s, {}), dlc}));
}

void PluginTests::reconcileRetriesChangedFile()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir root(temp.path());
    const auto entry = fileEntry(u"stale"_s);
    const auto next = inventory({depot(u"101"_s, {})});
    reconcileInventory(root.path(), inventory({depot(u"101"_s, {entry})}), [] {},
                       [] { return true; });
    QVERIFY(writeFile(root, u"stale"_s));
    bool replaced = false;
    reconcileInventory(root.path(), next, [] {}, [&] {
        replaced = writeFile(root, u"stale"_s, "changed after hashing");
        return true;
    });
    QVERIFY(replaced);
    QCOMPARE(readFile(root, u"stale"_s), QByteArray("changed after hashing"));
    auto pending = next;
    pending.insert(u"pending"_s, QJsonArray{entry});
    QCOMPARE(QJsonDocument::fromJson(readFile(root, markerName)).object(), pending);
    QVERIFY(writeFile(root, u"stale"_s));
    reconcileInventory(root.path(), next, [] {}, [] { return true; });
    QVERIFY(!root.exists(u"stale"_s));
    QCOMPARE(QJsonDocument::fromJson(readFile(root, markerName)).object(), next);
}

void PluginTests::reconcileRejectsUnsafeInputs_data()
{
    QTest::addColumn<QString>("input");
    QTest::newRow("missing-root") << u"root"_s;
    QTest::newRow("marker-directory") << u"directory"_s;
    QTest::newRow("invalid-json") << u"json"_s;
    QTest::newRow("unsafe-prior-path") << u"path"_s;
    QTest::newRow("foreign-app") << u"app"_s;
}

void PluginTests::reconcileRejectsUnsafeInputs()
{
    QFETCH(QString, input);
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir root(temp.path());
    QVERIFY(writeFile(root, u"stale"_s));
    QByteArray markerBytes;
    if (input == u"directory"_s) {
        QVERIFY(root.mkdir(markerName));
    } else if (input != u"root"_s) {
        auto old = inventory({depot(u"101"_s, {
            fileEntry(input == u"path"_s ? u"../stale"_s : u"stale"_s)})});
        if (input == u"app"_s)
            old.insert(u"appId"_s, u"999"_s);
        markerBytes = input == u"json"_s ? QByteArray("{bad json") : QJsonDocument(old).toJson();
        QVERIFY(writeFile(root, markerName, markerBytes));
    }
    const QString path = input == u"root"_s ? root.filePath(u"missing"_s) : root.path();
    bool began = false;
    reconcileInventory(path, inventory({}), [] {}, [&] { began = true; return true; });
    QVERIFY(!began);
    QVERIFY(root.exists(u"stale"_s));
    if (input == u"root"_s)
        QVERIFY(!root.exists(u"missing"_s));
    else if (input == u"directory"_s)
        QVERIFY(QFileInfo(root.filePath(markerName)).isDir());
    else
        QCOMPARE(readFile(root, markerName), markerBytes);
}

void PluginTests::reconcileCancellation()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir root(temp.path());
    const auto old = QJsonDocument(inventory({depot(u"101"_s, {fileEntry(u"stale"_s)})})).toJson();
    QVERIFY(writeFile(root, markerName, old));
    QVERIFY(writeFile(root, u"stale"_s));
    const auto next = inventory({depot(u"101"_s, {})});
    bool began = false;
    QVERIFY_EXCEPTION_THROWN(reconcileInventory(root.path(), next,
                                               [] { throw std::runtime_error("Cancelled"); },
                                               [&] { began = true; return true; }),
                             std::runtime_error);
    QVERIFY(!began);
    QVERIFY_EXCEPTION_THROWN(reconcileInventory(root.path(), next, [] {}, [] { return false; }),
                             std::runtime_error);
    QCOMPARE(readFile(root, markerName), old);
    QVERIFY(root.exists(u"stale"_s));
}

void PluginTests::filterDepots_data()
{
    QTest::addColumn<bool>("all");
    QTest::addColumn<bool>("metadata");
    QTest::addColumn<QStringList>("selected");
    QTest::addColumn<QStringList>("kept");
    QTest::newRow("empty-selection") << false << true << QStringList{}
        << QStringList{u"101"_s, u"199"_s, u"extra"_s};
    QTest::newRow("selected-mapped-and-unmapped") << false << true
        << QStringList{u"700"_s, u"301"_s}
        << QStringList{u"101"_s, u"102"_s, u"199"_s, u"300"_s, u"301"_s};
    QTest::newRow("all") << true << true << QStringList{}
        << QStringList{u"101"_s, u"102"_s, u"199"_s, u"200"_s, u"300"_s, u"301"_s, u"extra"_s};
    // Without metadata a nonnumeric ID survives here; the download drops it as invalid.
    QTest::newRow("metadata-unavailable") << false << false << QStringList{}
        << QStringList{u"101"_s, u"102"_s, u"199"_s, u"extra"_s};
}

void PluginTests::filterDepots()
{
    QFETCH(bool, all);
    QFETCH(bool, metadata);
    QFETCH(QStringList, selected);
    QFETCH(QStringList, kept);
    LuaParsed parsed;
    for (const QString& id : {u"100"_s, u"101"_s, u"102"_s, u"199"_s, u"200"_s,
                              u"300"_s, u"301"_s, u"extra"_s}) {
        parsed.depots.insert(id, u"key"_s);
        parsed.manifests.insert(id, u"manifest"_s);
    }
    const QJsonObject depots{
        {u"101"_s, QJsonObject{{u"dlcappid"_s, 0}}},
        {u"102"_s, QJsonObject{{u"dlcappid"_s, 700}}},
        {u"300"_s, QJsonObject{{u"dlcappid"_s, u" 700 "_s},
                               {u"config"_s, QJsonObject{{u"oslist"_s, u" Linux, Windows "_s}}}}},
        {u"301"_s, u"not an object"_s},
        {u"extra"_s, QJsonObject{{u"dlcappid"_s, 800}}}};
    QString url;
    filterPrimaryDepots(u"100"_s, parsed, all, QSet<QString>(selected.begin(), selected.end()),
                        [&](const QString& request, int, const auto&, QString*) {
        url = request;
        return metadata ? steamInfo({{u"depots"_s, depots}}) : QByteArray();
    });
    QCOMPARE(url, u"https://api.steamcmd.net/v1/info/100"_s);
    QCOMPARE(parsed.depots.keys(), kept);
    QCOMPARE(parsed.manifests.keys(), kept);
    QCOMPARE(parsed.depotOsList.value(u"300"_s), metadata ? u"linux, windows"_s : QString());
}

void PluginTests::filterDepotsManifestFallback()
{
    LuaParsed parsed;
    parsed.depots.insert(u"100"_s, u"unlock"_s);
    parsed.manifests = {{u"100"_s, u"1"_s}, {u"101"_s, u"2"_s}, {u"200"_s, u"3"_s}};
    filterPrimaryDepots(u"100"_s, parsed, false, {},
                        [](const QString&, int, const auto&, QString*) { return QByteArray("{"); });
    QCOMPARE(parsed.manifests.keys(), QStringList{u"101"_s});
    QCOMPARE(parsed.depots.keys(), QStringList{u"101"_s});
    QVERIFY(parsed.depots.value(u"101"_s).isEmpty());
}

void PluginTests::filterDepotsKeepsIndependentMaps()
{
    LuaParsed parsed{{{u"101"_s, u"key"_s}},
                     {{u"102"_s, u"42"_s}, {u"300"_s, u"43"_s}},
                     {{u"101"_s, u"linux"_s}}};
    const QJsonObject depots{
        {u"101"_s, QJsonObject{{u"config"_s, QJsonObject{{u"oslist"_s, u" "_s}}}}},
        {u"300"_s, QJsonObject{{u"dlcappid"_s, 700},
                               {u"config"_s, QJsonObject{{u"oslist"_s, u" WINDOWS "_s}}}}}};
    int timeout = 0;
    filterPrimaryDepots(u"100"_s, parsed, false, {},
                        [&](const QString&, int ms, const auto&, QString*) {
        timeout = ms;
        return steamInfo({{u"depots"_s, depots}});
    });
    QCOMPARE(timeout, 45000);
    QCOMPARE(parsed.depots, (QMap<QString, QString>{{u"101"_s, u"key"_s}}));
    QCOMPARE(parsed.manifests, (QMap<QString, QString>{{u"102"_s, u"42"_s}}));
    QCOMPARE(parsed.depotOsList,
             (QHash<QString, QString>{{u"101"_s, u"linux"_s}, {u"300"_s, u"windows"_s}}));
}

void PluginTests::installPipeline_data()
{
    QTest::addColumn<bool>("force");
    QTest::addColumn<bool>("executable");
    QTest::addColumn<bool>("cancel");
    QTest::addColumn<bool>("blockedMarker");
    QTest::newRow("exe-and-library-path") << false << true << false << false;
    QTest::newRow("steam-fallback-and-explicit-path") << true << false << false << false;
    QTest::newRow("cancelled-before-download") << false << false << true << false;
    QTest::newRow("marker-cannot-be-written") << true << false << false << true;
}

void PluginTests::installPipeline()
{
    QFETCH(bool, force);
    QFETCH(bool, executable);
    QFETCH(bool, cancel);
    QFETCH(bool, blockedMarker);
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir root(temp.path());
    QVERIFY(root.mkpath(u"steam/steamapps"_s));
    PluginSettings settings;
    settings.steamPath = root.filePath(u"steam"_s);
    settings.libraryFolder = root.filePath(u"library"_s);
    settings.relayBaseUrl = u" https://relay.invalid "_s;
    settings.relayClientToken = u"fake-token"_s;
    settings.depotOs = force ? u" LiNuX "_s : u" AuTo "_s;
    settings.autoEmbedOnlineFix = false;
    settings.includeDlc = false;
    const QDir install(root.filePath(force ? u"explicit/game"_s : u"library/100-Test-Game_"_s));
    QString target = force ? u"  "_s + install.path() + u"  "_s : QString();
    target.replace(u'/', u'\\');
    if (blockedMarker) {
        QVERIFY(install.mkpath(launchMarkerName));
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression(u"cannot write install marker"_s));
    }

    const QByteArray lua = "addappid(100, 1, \"" + QByteArray(64, 'a') + "\")\n"
        "addappid(101, 1, \"" + QByteArray(64, 'b') + "\")\n"
        "addappid(300, 1, \"" + QByteArray(64, 'c') + "\")\nsetManifestid(101, \"1\")";
    QStringList requests;
    QList<int> relayTimeouts;
    QStringList relayTokens;
    // One stored ZIP entry is enough for the relay reader; depotkit itself is stubbed.
    const auto manifestZip = [] {
        const QByteArray name = "101_42.manifest";
        const QByteArray contents = "fake manifest";
        QByteArray header(30, '\0');
        header.replace(0, 4, "PK\x03\x04");
        header[18] = char(contents.size());
        header[22] = char(contents.size());
        header[26] = char(name.size());
        return header + name + contents;
    };
    const auto relay = [&](const QString& url, int ms, const auto& headers, QString*) {
        requests.append(url);
        relayTimeouts.append(ms);
        relayTokens.append(headers.value(u"X-Arachnel-Token"_s));
        if (url.endsWith(u"=lua"_s))
            return lua;
        // This row opts into DLC; the Lua key can be used with a manifest from the same ZIP.
        QByteArray zip = manifestZip();
        if (force)
            zip += manifestZip().replace("101_42.manifest", "300_77.manifest");
        return zip;
    };
    const QString gamePath = force ? u"bin/Game"_s : u"bin/Game.exe"_s;
    const auto info = [&](const QString& url, int, const auto&, QString*) {
        requests.append(url);
        QJsonObject app{{u"depots"_s, QJsonObject{
            {u"101"_s, QJsonObject{{u"config"_s, QJsonObject{{u"oslist"_s, u"windows,linux"_s}}}}},
            {u"300"_s, QJsonObject{{u"config"_s, QJsonObject{{u"oslist"_s, u"linux"_s}}}}}}}};
        if (executable) {
            auto entry = launchEntry(gamePath, u"default"_s, force ? u"linux"_s : u"windows"_s);
            entry.insert(u"arguments"_s, u"--mode test"_s);
            app.insert(u"config"_s, QJsonObject{{u"launch"_s, QJsonObject{{u"0"_s, entry}}}});
        }
        return steamInfo(app);
    };

    QList<uint32_t> depotIds;
    QStringList manifestNames;
    QString destination;
    bool madeExe = false;
    const auto download = [&](const depotkit_request* req, depotkit_progress_fn, void*,
                              depotkit_control*) {
        destination = QDir::fromNativeSeparators(QString::fromUtf8(req->install_dir));
        for (size_t i = 0; i < req->depot_count; ++i) {
            depotIds.append(req->depots[i].depot_id);
            manifestNames.append(QFileInfo(QString::fromUtf8(req->depots[i].manifest_path)).fileName());
        }
        if (executable)
            madeExe = writeFile(install, gamePath);
        return DEPOTKIT_OK;
    };
    QStringList progress;
    QString finalStatus;
    int finalPercent = -1;
    bool cleanup = false;
    const auto result = runInstallPipeline(
        root.path(), u" 100 "_s, u" Test: - Game_! "_s, target, settings, force,
        force ? QStringList{u" steam-700 "_s, u"junk"_s, u" "_s, u"700"_s} : QStringList{},
        [&](const auto& p) {
            progress.append(p.detail);
            finalStatus = p.status;
            finalPercent = p.percent;
        },
        [&] { return cancel; }, nullptr, [&] { cleanup = true; return true; },
        {relay, info, download});
    QCOMPARE(relayTimeouts, (QList<int>{120000, 120000}));
    QCOMPARE(relayTokens, (QStringList{u"fake-token"_s, u"fake-token"_s}));
    const auto steamUrl = u"https://api.steamcmd.net/v1/info/100"_s;
    QCOMPARE(requests.mid(0, 3), (QStringList{u"https://relay.invalid/v1/download/100?file_type=lua"_s,
                                             u"https://relay.invalid/v1/download/100?file_type=manifest"_s,
                                             steamUrl}));
    QCOMPARE(readFile(root, u"steam/config/stplug-in/100.lua"_s), lua);
    QCOMPARE(progress.mid(0, 4), (QStringList{u"Getting game info…"_s, u"Relay (lua)…"_s,
                                            u"Relay (manifest)…"_s,
                                            force ? u"Updating…"_s : u"Downloading..."_s}));
    QCOMPARE(cleanup, !cancel); // Finalization also commits without a usable inventory.
    QVERIFY(!install.exists(markerName));
    if (cancel) {
        QVERIFY(!result.ok);
        QCOMPARE(result.error, u"Cancelled"_s);
        QVERIFY(result.installPath.isEmpty());
        QVERIFY(depotIds.isEmpty());
        QVERIFY(!install.exists(launchMarkerName));
        QCOMPARE(requests.size(), 3);
        QCOMPARE(progress.size(), 4);
        return;
    }

    QVERIFY2(result.ok, qPrintable(result.error));
    QCOMPARE(madeExe, executable);
    QCOMPARE(result.installPath, install.path());
    QCOMPARE(destination, install.path());
    QCOMPARE(result.mode, u"depotkit"_s);
    QVERIFY(result.onlineFix.isEmpty());
    QCOMPARE(depotIds, (force ? QList<uint32_t>{101, 300} : QList<uint32_t>{101}));
    QCOMPARE(manifestNames, (force ? QStringList{u"101_42.manifest"_s, u"300_77.manifest"_s}
                                   : QStringList{u"101_42.manifest"_s}));
    QCOMPARE(requests.mid(3), QStringList{steamUrl});
    QCOMPARE(progress.mid(4), (QStringList{
        force ? u"Steam CDN · 2 depot(s)…"_s : u"Steam CDN · 1 depot(s)…"_s, u"Installed"_s}));
    QCOMPARE(finalStatus, u"completed"_s);
    QCOMPARE(finalPercent, 100);
    if (executable) {
        QCOMPARE(result.launch.value(u"type"_s).toString(), u"exe"_s);
        QCOMPARE(result.launch.value(u"path"_s).toString(), install.filePath(gamePath));
        QCOMPARE(result.launch.value(u"workingDirectory"_s).toString(), install.filePath(u"bin"_s));
        QCOMPARE(result.launch.value(u"arguments"_s).toArray(), (QJsonArray{u"--mode"_s, u"test"_s}));
        QCOMPARE(result.launch.value(u"source"_s).toString(), u"steam"_s);
    } else {
        QCOMPARE(result.launch, (QJsonObject{{u"type"_s, u"steam"_s},
                                             {u"uri"_s, u"steam://rungameid/100"_s}}));
    }
    if (blockedMarker) {
        // The files are installed, so the install still completes; the failed marker is logged.
        QVERIFY(QFileInfo(install.filePath(launchMarkerName)).isDir());
        return;
    }
    const auto marker = QJsonDocument::fromJson(readFile(install, launchMarkerName)).object();
    QCOMPARE(marker.value(u"appid"_s).toString(), u"100"_s);
    QCOMPARE(marker.value(u"mode"_s).toString(), result.mode);
    QCOMPARE(marker.value(u"launch"_s).toObject(), result.launch);
    QCOMPARE(marker.value(u"selectedDlc"_s).toArray(), (force ? QJsonArray{u"700"_s} : QJsonArray{}));
    QJsonObject manifests{{u"101"_s, u"42"_s}};
    if (force)
        manifests.insert(u"300"_s, u"77"_s);
    QCOMPARE(marker.value(u"manifests"_s).toObject(), manifests);
    QVERIFY(!marker.contains(u"onlineFix"_s));
    if (executable) {
        QCOMPARE(marker.value(u"launchOptions"_s).toArray(), (QJsonArray{QJsonObject{
            {u"id"_s, u"0"_s}, {u"title"_s, u"Game (--mode test)"_s},
            {u"path"_s, install.filePath(gamePath)},
            {u"workingDirectory"_s, install.filePath(u"bin"_s)},
            {u"arguments"_s, QJsonArray{u"--mode"_s, u"test"_s}}, {u"type"_s, u"default"_s},
            {u"isDefault"_s, true}}}));
    } else {
        QVERIFY(!marker.contains(u"launchOptions"_s));
    }
}

void PluginTests::depotKeyRetry_data()
{
    QTest::addColumn<QString>("fallbackDepot");
    QTest::addColumn<QString>("fallbackKey");
    QTest::addColumn<bool>("useUrl");
    QTest::addColumn<bool>("expectOk");
    QTest::addColumn<int>("downloads");
    QTest::newRow("relay-key-fails-fallback-fixes")
        << u"101"_s << QString(64, u'b') << true << true << 2;
    QTest::newRow("fallback-same-key-still-fails")
        << u"101"_s << QString(64, u'a') << true << false << 1;
    QTest::newRow("fallback-disabled")
        << u"101"_s << QString(64, u'b') << false << false << 1;
    QTest::newRow("fallback-missing-depot")
        << u"999"_s << QString(64, u'b') << true << false << 1;
}

void PluginTests::depotKeyRetry()
{
    QFETCH(QString, fallbackDepot);
    QFETCH(QString, fallbackKey);
    QFETCH(bool, useUrl);
    QFETCH(bool, expectOk);
    QFETCH(int, downloads);
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir root(temp.path());
    QVERIFY(root.mkpath(u"steam/steamapps"_s));
    PluginSettings settings;
    settings.steamPath = root.filePath(u"steam"_s);
    settings.libraryFolder = root.filePath(u"library"_s);
    settings.relayBaseUrl = u"https://relay.invalid"_s;
    settings.settingsPath = root.filePath(u"config/settings.json"_s);
    settings.depotKeysUrl = useUrl ? u"https://keys.invalid/depotkeys.json"_s : QString();
    settings.autoEmbedOnlineFix = false;
    settings.includeDlc = false;
    const QByteArray oldKey(64, 'a');
    const QByteArray goodKey = fallbackKey == QString::fromLatin1(oldKey)
                                   ? QByteArray()
                                   : fallbackKey.toLatin1();
    const QByteArray lua = "addappid(100, 1, \"" + QByteArray(64, '0') + "\")\n"
        "addappid(101, 1, \"" + oldKey + "\")\nsetManifestid(101, \"1\")";
    const QByteArray name = "101_42.manifest";
    const QByteArray contents = "fake manifest";
    QByteArray zip(30, '\0');
    zip.replace(0, 4, "PK\x03\x04");
    zip[18] = char(contents.size());
    zip[22] = char(contents.size());
    zip[26] = char(name.size());
    zip += name + contents;
    QStringList requests;
    const auto relay = [&](const QString& url, int, const auto&, QString*) {
        requests.append(url);
        if (url.endsWith(u"=lua"_s))
            return lua;
        if (url == u"https://keys.invalid/depotkeys.json"_s)
            return QJsonDocument(QJsonObject{{fallbackDepot, fallbackKey}}).toJson();
        return zip;
    };
    const auto info = [&](const QString& url, int, const auto&, QString*) {
        requests.append(url);
        const QJsonObject app{{u"depots"_s, QJsonObject{
            {u"101"_s, QJsonObject{{u"config"_s, QJsonObject{{u"oslist"_s, u"windows"_s}}}}}}}};
        return steamInfo(app);
    };
    int downloadCount = 0;
    QByteArray downloadedKey;
    const auto download = [&](const depotkit_request* req, depotkit_progress_fn report, void* user,
                              depotkit_control*) {
        ++downloadCount;
        const QByteArray key(req->depots[0].key_hex);
        if (goodKey.isEmpty() || key != goodKey) {
            depotkit_progress event{};
            event.phase = DEPOTKIT_PHASE_DOWNLOADING;
            event.detail = "chunk download failed for Game/file: EVP decrypt failed";
            report(&event, user);
            return DEPOTKIT_ERR_NETWORK;
        }
        downloadedKey = key;
        return DEPOTKIT_OK;
    };
    const auto run = [&]() {
        return runInstallPipeline(
            root.path(), u"100"_s, u"Test Game"_s, QString(), settings, false, {},
            [](const auto&) {}, [] { return false; }, nullptr, [] { return true; },
            {relay, info, download});
    };
    const auto result = run();
    QCOMPARE(result.ok, expectOk);
    QCOMPARE(downloadCount, downloads);
    if (!expectOk) {
        QVERIFY(result.error.contains(u"chunk download failed"_s));
        if (!useUrl)
            QVERIFY(!requests.contains(u"https://keys.invalid/depotkeys.json"_s));
        return;
    }
    QVERIFY(result.error.isEmpty());
    QCOMPARE(downloadedKey, fallbackKey.toLatin1());
    const QByteArray written = readFile(root, u"steam/config/stplug-in/100.lua"_s);
    QVERIFY(written.contains(fallbackKey.toLatin1()));
    QVERIFY(!written.contains(oldKey));
    const int keyRequests = requests.count(u"https://keys.invalid/depotkeys.json"_s);
    QCOMPARE(keyRequests, 1);
    // The repaired key is remembered and applied before the next download without a fetch.
    QVERIFY(QFile::remove(root.filePath(u"config/depotkeys-cache.json"_s)));
    const auto again = run();
    QVERIFY2(again.ok, qPrintable(again.error));
    QCOMPARE(downloadCount, downloads + 1);
    QCOMPARE(requests.count(u"https://keys.invalid/depotkeys.json"_s), keyRequests);
    QVERIFY(writeFile(QDir(again.installPath), launchMarkerName, R"({"appid":"999"})"));
    const auto conflict = run();
    QVERIFY(!conflict.ok);
    QVERIFY(conflict.error.contains(u"another game"_s));
    QCOMPARE(downloadCount, downloads + 1);
}

void PluginTests::ownedDownloadValidation_data()
{
    QTest::addColumn<QString>("magnet");
    QTest::addColumn<QString>("entry");
    QTest::addColumn<QString>("error");
    QTest::newRow("missing") << u" "_s << u"other-100"_s << u"Missing Steam App ID"_s;
    QTest::newRow("zero") << u"steam://app/0"_s << u"steam-100"_s
                         << u"Steam App ID is not a valid number"_s;
    QTest::newRow("outside-uint32") << u"steam-4294967296"_s << QString()
                                   << u"Steam App ID is not a valid number"_s;
    QTest::newRow("invalid-magnet-does-not-fall-back") << u"junk"_s << u"steam-100"_s
                                                     << u"Steam App ID is not a valid number"_s;
}

void PluginTests::ownedDownloadValidation()
{
    QFETCH(QString, magnet);
    QFETCH(QString, entry);
    QFETCH(QString, error);
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    int calls = 0;
    SteamidraPlugin plugin(temp.path(), [&](const auto&...) {
        ++calls;
        return InstallPipelineResult{};
    }, QDir(temp.path()).filePath(u"settings.json"_s));
    arachnel::core::InstallContext context;
    context.magnetUri = magnet;
    context.entryId = entry;
    const auto result = plugin.startOwnedDownload(context, [&](const auto&) { ++calls; });
    QVERIFY(!result.success);
    QCOMPARE(result.error, error);
    QVERIFY(result.installPath.isEmpty());
    QCOMPARE(calls, 0);
    QVERIFY(!QDir(temp.path()).exists(u"settings.json"_s));
}

void PluginTests::ownedDownloadResult_data()
{
    QTest::addColumn<QString>("mode");
    QTest::addColumn<bool>("force");
    QTest::addColumn<bool>("pipeOk");
    QTest::addColumn<QString>("pipeError");
    QTest::addColumn<QString>("error");
    QTest::newRow("update-result-path") << u"UPDATE"_s << true << true << QString() << QString();
    QTest::newRow("force-falls-back-to-target") << u"FoRcE"_s << true << true << QString() << QString();
    QTest::newRow("mode-is-not-trimmed") << u" update "_s << false << true << QString() << QString();
    QTest::newRow("missing-result-and-target") << u"install"_s << false << true << QString()
                                               << u"Install path is empty"_s;
    QTest::newRow("explicit-failure") << u"install"_s << false << false << u"Transfer failed"_s
                                     << u"Transfer failed"_s;
    QTest::newRow("generic-failure") << u"install"_s << false << false << QString() << u"Install failed"_s;
    QTest::newRow("cancel-overrides-pipeline-error") << u"cancel"_s << false << false
                                                     << u"Transfer failed"_s << u"Cancelled"_s;
    QTest::newRow("cancel-ignored-during-cleanup") << u"cleanup"_s << false << true << QString() << QString();
}

void PluginTests::ownedDownloadResult()
{
    QFETCH(QString, mode);
    QFETCH(bool, force);
    QFETCH(bool, pipeOk);
    QFETCH(QString, pipeError);
    QFETCH(QString, error);
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir root(temp.path());
    QVERIFY(writeFile(root, u"settings.json"_s, R"({"depotOs":"linux","includeDlc":true})"));
    const bool useEntry = mode == u"FoRcE"_s;
    const bool cancel = mode == u"cancel"_s;
    const bool cleanup = mode == u"cleanup"_s;
    const bool pipePath = mode == u"UPDATE"_s;
    const QString target = error == u"Install path is empty"_s ? QString() : root.filePath(u"target/game"_s);
    const QString output = root.filePath(u"result"_s);
    const QString job = u"job"_s;
    QVector<arachnel::core::OwnedDownloadProgress> progress;
    const SteamidraPlugin* running = nullptr;
    int calls = 0;
    SteamidraPlugin plugin(temp.path(),
        [&](const QString& pluginRoot, const QString& app, const QString& title, const QString& path,
            const PluginSettings& settings, bool forced, const QStringList& addons, const auto&,
            const auto& cancelled, depotkit_control* ctrl, const auto& beginCleanup) {
        ++calls;
        const bool startedClean = !cancelled() && ctrl && !depotkit_is_cancelled(ctrl);
        const bool enteredCleanup = cleanup && beginCleanup();
        if (cancel || cleanup)
            running->cancelOwnedDownload(job);
        if (pluginRoot != temp.path() || app != (useEntry ? u"4294967295"_s : u"00100"_s)
            || title != u" Title "_s || path != target || settings.depotOs != u"linux"_s
            || !settings.includeDlc || forced != force || addons != QStringList{u"steam-700"_s, u"700"_s}
            || !startedClean || progress.size() != calls || enteredCleanup != cleanup
            || cancelled() != cancel || bool(depotkit_is_cancelled(ctrl)) != cancel
            || (cancel && beginCleanup()))
            return InstallPipelineResult{.error = u"Unexpected pipeline call"_s};
        return InstallPipelineResult{.ok = pipeOk, .error = pipeError,
                                     .installPath = pipePath ? output : QString()};
    }, root.filePath(u"settings.json"_s));
    running = &plugin;
    arachnel::core::InstallContext context;
    context.jobId = job;
    context.entryId = useEntry ? u"steam- 4294967295 "_s : u"steam-42"_s;
    context.magnetUri = useEntry ? u"steam://app/ "_s : u" steam://app/ steam- 00100 "_s;
    context.title = u" Title "_s;
    context.installMode = mode;
    context.targetPath = u" "_s + QString(target).replace(u'/', u'\\') + u" "_s;
    context.selectedAddonIds = {u" steam-700 "_s, u" "_s, u" 700 "_s};
    plugin.cancelOwnedDownload(job); // A new run clears a stale cancellation for the same job.
    // Run twice with the same job ID to exercise teardown of cancellation/cleanup state.
    for (int attempt = 1; attempt <= 2; ++attempt) {
        const auto result = plugin.startOwnedDownload(context, [&](const auto& p) { progress.append(p); });
        QCOMPARE(calls, attempt);
        QCOMPARE(progress.size(), attempt);
        QCOMPARE(progress.last().percent, 0);
        QCOMPARE(progress.last().status, u"downloading"_s);
        QCOMPARE(progress.last().detail, u"Downloading from Steam CDN..."_s);
        QCOMPARE(result.error, error);
        QCOMPARE(result.success, error.isEmpty());
        QCOMPARE(result.installPath, error.isEmpty() ? (pipePath ? output : target) : QString());
    }
}

void PluginTests::catalogDetailAfterSearch()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir root(temp.path());
    QVERIFY(writeFile(root, u"settings.json"_s,
                      R"({"manifestCatalogUrl":"","relayBaseUrl":"offline:disabled"})"));
    QVERIFY(writeFile(root, u"games-manifest-catalog.json"_s,
                      R"({"games":[{"id":"steam-100","steamAppId":"100","title":"Fixture","version":"test-build","hasManifest":true}]})"));
    SteamidraPlugin plugin(root.path(), {}, root.filePath(u"settings.json"_s));
    plugin.resetCatalogCache();
    const auto hits = plugin.search(u"Fixture"_s);
    QCOMPARE(hits.size(), 1);
    const auto numeric = plugin.search(u"100"_s);
    QCOMPARE(numeric.size(), 1);
    QCOMPARE(numeric.first().version, u"test-build"_s);
    const auto entry = plugin.entryById(hits.first().id);
    QVERIFY(entry.has_value());
    QCOMPARE(entry->version, u"test-build"_s);
}

void PluginTests::missingDefaultLaunch()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir root(temp.path());
    QVERIFY(writeFile(root, u"bin/Game.exe"_s));
    auto alternative = launchEntry(u"Game.exe"_s, u"option"_s, u"windows"_s);
    alternative.insert(u"arguments"_s, u"--safe"_s);
    alternative.insert(u"workingdir"_s, u"bin"_s);
    const QJsonObject launch{{u"0"_s, launchEntry(u"missing.exe"_s, u"default"_s)},
                             {u"1"_s, alternative}};
    const auto get = [&](const QString&, int, const auto&, QString*) {
        return steamInfo({{u"config"_s, QJsonObject{{u"launch"_s, launch}}}});
    };
    const auto selected = resolveInstallLaunch(root.path(), u"100"_s, get);
    QCOMPARE(selected.source, u"steam"_s);
    QCOMPARE(selected.workingDirectory, root.filePath(u"bin"_s));
    QCOMPARE(selected.arguments, QStringList{u"--safe"_s});
    QVERIFY(resolveInstallLaunch(root.path(), u"100"_s, get, u"linux"_s).path.isEmpty());
}

void PluginTests::collectLaunchMetadata()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir root(temp.path());
    for (const QString& path : {u"bin/Game.exe"_s, u"nested/tools/Editor.exe"_s,
                                u"somewhere/Unique.exe"_s, u"redistributable/Unins000.exe"_s,
                                u"a/Ambiguous.exe"_s, u"b/Ambiguous.exe"_s,
                                u"0/deeper/Ambiguous.exe"_s})
        QVERIFY(writeFile(root, path));
    auto first = launchEntry(u" /Game.exe "_s, u"option"_s, u"LINUX,WINDOWS"_s);
    first.insert(u"workingdir"_s, u"\\bin"_s);
    first.insert(u"arguments"_s, QJsonArray{u" --mode two "_s, u" "_s, 1});
    first.insert(u"description_loc"_s, QJsonObject{{u"russian"_s, u" Russian title "_s},
                                                   {u"english"_s, u"English title"_s}});
    auto duplicate = first;
    duplicate.insert(u"type"_s, u"default"_s);
    auto editor = launchEntry(u"tools\\editor.EXE"_s, u"none"_s);
    editor.insert(u"description_loc"_s, QJsonObject{{u"russian"_s, u" "_s},
                                                    {u"english"_s, u" English editor "_s}});
    auto unique = launchEntry(u"wrong/Unique.exe"_s, u"default"_s);
    unique.insert(u"workingdir"_s, u"missing"_s);
    unique.insert(u"description"_s, u" PLAY "_s);
    unique.insert(u"arguments"_s, u"--name \"two words\""_s);
    const QJsonObject launch{
        {u"0"_s, first}, {u"1"_s, duplicate}, {u"2"_s, editor}, {u"3"_s, unique},
        {u"4"_s, launchEntry(u"Game.exe"_s, {}, u"linux"_s)},
        {u"5"_s, launchEntry(u"Unins000.exe"_s)}, {u"6"_s, launchEntry(u"Ambiguous.exe"_s)},
        {u"7"_s, launchEntry(u"missing.exe"_s)}, {u"8"_s, 1},
        {u"9"_s, launchEntry(u"wrong/Ambiguous.exe"_s)}};
    const auto steam = [&](const QString&, int, const auto&, QString*) {
        return steamInfo({{u"config"_s, QJsonObject{{u"launch"_s, launch}}}});
    };
    QLocale::setDefault(QLocale(QLocale::English));
    const auto options = collectLaunchOptions(root.path(), u" 100 "_s, steam);
    QCOMPARE(options.size(), 4);
    QCOMPARE(options[0].id, u"0"_s);
    QCOMPARE(options[0].path, root.filePath(u"bin/Game.exe"_s));
    QCOMPARE(options[0].workingDirectory, root.filePath(u"bin"_s));
    QCOMPARE(options[0].arguments, QStringList{u"--mode two"_s});
    // Titles follow the app's language (English here, see below for Russian).
    QCOMPARE(options[0].title, u"English title"_s);
    // The duplicate of option 0 is typed "default", so option 0 is the default.
    QVERIFY(options[0].isDefault);
    QCOMPARE(options[1].path, root.filePath(u"nested/tools/Editor.exe"_s));
    QCOMPARE(options[1].title, u"English editor"_s);
    QVERIFY(!options[1].isDefault);
    QCOMPARE(options[2].path, root.filePath(u"somewhere/Unique.exe"_s));
    QCOMPARE(options[2].workingDirectory, root.filePath(u"somewhere"_s));
    // A quoted string argument stays one argument.
    QCOMPARE(options[2].arguments, (QStringList{u"--name"_s, u"two words"_s}));
    QCOMPARE(options[2].title, u"Unique (--name two words)"_s);
    // It scores the same as option 0's duplicate, and the earlier option wins a tie.
    QVERIFY(!options[2].isDefault);
    // A bare basename matching several files takes the shallowest, then the first by name.
    QCOMPARE(options[3].id, u"6"_s);
    QCOMPARE(options[3].path, root.filePath(u"a/Ambiguous.exe"_s));
    QVERIFY(!options[3].isDefault);

    QLocale::setDefault(QLocale(QLocale::Russian));
    const auto russian = collectLaunchOptions(root.path(), u"100"_s, steam);
    QLocale::setDefault(QLocale(QLocale::English));
    QCOMPARE(russian[0].title, u"Russian title"_s);
    // An empty Russian title falls back to English.
    QCOMPARE(russian[1].title, u"English editor"_s);
}

void PluginTests::collectLaunchHeuristic()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir root(temp.path());
    int requests = 0;
    const auto get = [&](const QString&, int, const auto&, QString*) {
        ++requests;
        const QJsonObject launch{{u"0"_s, launchEntry(u"missing.exe"_s)}};
        return steamInfo({{u"config"_s, QJsonObject{{u"launch"_s, launch}}}});
    };
    QVERIFY(collectLaunchOptions(root.filePath(u"missing"_s), u"100"_s, get).isEmpty());
    QVERIFY(collectLaunchOptions(root.path(), u" "_s, get).isEmpty());
    QCOMPARE(requests, 0);
    QVERIFY(writeFile(root, u"Game.exe"_s));
    const auto options = collectLaunchOptions(root.path(), u"100"_s, get);
    QCOMPARE(requests, 1);
    QCOMPARE(options.size(), 1);
    QCOMPARE(options[0].id, u"default"_s);
    QCOMPARE(options[0].title, u"Game"_s);
    QCOMPARE(options[0].path, root.filePath(u"Game.exe"_s));
    QCOMPARE(options[0].workingDirectory, root.path());
    QVERIFY(options[0].isDefault);
}

void PluginTests::embedOnlineFixGuards()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir root(temp.path());
    const auto missing = root.filePath(u"missing"_s);
    const QJsonObject disabled{{u"autoEmbedOnlineFix"_s, false}};
    const auto skipped = embedOnlineFix(missing, u"123"_s, root.path(), disabled);
    QVERIFY(skipped.ok && skipped.skipped && !skipped.embedded);
    QCOMPARE(skipped.reason, u"disabled"_s);
    QVERIFY(skipped.targets.isEmpty());

    const auto invalid = embedOnlineFix(missing, u"123"_s, root.path(), disabled, true);
    QVERIFY(!invalid.ok && !invalid.skipped && !invalid.embedded);
    QCOMPARE(invalid.error, u"install path missing"_s);
    const auto noKit = embedOnlineFix(root.path(), u"123"_s, root.path(), {});
    QVERIFY(!noKit.ok && !noKit.embedded);
    QVERIFY(noKit.error.startsWith(u"Online-Fix kit missing or quarantined"_s));
    QVERIFY(!root.exists(launchMarkerName));
}

void PluginTests::embedOnlineFixRedpoint()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir root(temp.path());
    const QDir install(root.filePath(u"install"_s));
    const QDir kit(root.filePath(u"fake-kit"_s));
    const QDir target(install.filePath(u"Game/Binaries/Win64"_s));
    const auto exeName = u"Game-Win64-Shipping.exe"_s;
    QVERIFY(writeFile(target, exeName, minimalPe(0x8664)));
    QVERIFY(writeFile(target, u"RedpointEOS/EOSSDK-Win64.dll"_s));
    QVERIFY(writeFile(target, u"GameOverlayRenderer64.dll"_s, "old alias"));
    QVERIFY(writeFile(target, u"SteamFix.ini"_s, "old ini"));
    QVERIFY(writeFile(target, u"SteamFix32.dll"_s, minimalPe(0x14c)));
    QVERIFY(writeFile(target, u"OnlineFix.dll"_s, minimalPe(0x14c)));
    QVERIFY(writeFile(install, launchMarkerName, R"({"keep":42,"launch":{"type":"steam"}})"));
    QVERIFY(writeFile(kit, u"OnlineFix64.dll"_s, "online64"));
    QVERIFY(writeFile(kit, u"SteamOverlay64.dll"_s, "overlay64"));
    QVERIFY(writeFile(kit, u"StubDRM64.dll"_s, "stub64"));
    // A mixed kit is treated as Online Fix.
    QVERIFY(writeFile(kit, u"SteamFix64.dll"_s));
    QVERIFY(writeFile(kit, u"winmm.dll"_s, "kit winmm"));
    const auto settings = onlineFixSettings(kit);

    const auto before = snapshotFiles(install);
    const auto noEpic = embedOnlineFix(install.path(), u"123"_s, root.path(), settings);
    QVERIFY(!noEpic.ok && !noEpic.embedded && !noEpic.epic);
    QVERIFY(noEpic.error.startsWith(u"Game uses RedpointEOS but EpicFix64.dll is not"_s));
    QCOMPARE(snapshotFiles(install), before);

    QVERIFY(writeFile(kit, u"windows/EpicFix64.dll"_s, "epic64"));
    QVERIFY(target.mkdir(u"OnlineFix64.dll"_s));
    const auto blockedCopy = embedOnlineFix(install.path(), u"123"_s, root.path(), settings);
    QVERIFY(!blockedCopy.ok && !blockedCopy.embedded);
    QCOMPARE(blockedCopy.error, u"Online-Fix kit missing OnlineFix64.dll (kit missing/quarantined?)"_s);
    // With the x64 copy blocked, an x86 OnlineFix.dll in the kit is not a fallback.
    QVERIFY(writeFile(kit, u"OnlineFix.dll"_s, minimalPe(0x14c)));
    const auto x86Fallback = embedOnlineFix(install.path(), u"123"_s, root.path(), settings);
    QVERIFY(!x86Fallback.ok && !x86Fallback.embedded);
    QCOMPARE(x86Fallback.error, blockedCopy.error);
    QVERIFY(QFile::remove(kit.filePath(u"OnlineFix.dll"_s)));
    QVERIFY(target.rmdir(u"OnlineFix64.dll"_s));
    QCOMPARE(snapshotFiles(install), before);

    const auto result = embedOnlineFix(install.path(), u"123"_s, root.path(), settings);
    QVERIFY2(result.ok, qPrintable(result.error));
    QVERIFY(result.embedded && result.epic && !result.skipped);
    QCOMPARE(result.targets, QStringList{target.path()});
    QCOMPARE(readFile(target, u"OnlineFix64.dll"_s), QByteArray("online64"));
    QCOMPARE(readFile(target, u"dlllist.txt"_s),
             QByteArray("OnlineFix64.dll\r\nSteamOverlay64.dll\r\nStubDRM64.dll\r\nEpicFix64.dll\r\n"));
    QCOMPARE(readFile(target, u"OnlineFix.ini"_s),
             QByteArray("[Main]\r\nRealAppId=123\r\nFakeAppId=480\r\nUnlockAllDLC=true\r\n\r\n"
                        "[Misc]\r\nExtraProtection=false\r\n"));
    QCOMPARE(readFile(target, u"steam_appid.txt"_s), QByteArray("480\n"));
    QCOMPARE(readFile(target, u"RedpointEOS/EpicFix64.dll"_s), QByteArray("epic64"));
    QCOMPARE(readFile(target, u"EpicFix.ini"_s), QByteArray("[EOS]\r\nNoAuth=1\r\nDeviceAuth=true\r\n"));
    for (const auto& removed : {u"GameOverlayRenderer64.dll"_s, u"SteamFix.ini"_s,
                                u"SteamFix32.dll"_s, u"OnlineFix.dll"_s})
        QVERIFY2(!target.exists(removed), qPrintable(removed));
    QVERIFY(!target.exists(u"winmm.dll"_s));
    QVERIFY(!install.exists(u"dlllist.txt"_s));
    const auto marker = QJsonDocument::fromJson(readFile(install, launchMarkerName)).object();
    QCOMPARE(marker, (QJsonObject{
        {u"keep"_s, 42},
        {u"launch"_s, QJsonObject{{u"type"_s, u"exe"_s}, {u"path"_s, target.filePath(exeName)}}},
        {u"onlineFix"_s, QJsonObject{{u"embedded"_s, true}, {u"epic"_s, true},
                                    {u"flavor"_s, u"onlinefix-me"_s},
                                    {u"targets"_s, QJsonArray{target.path()}}}}
    }));
}

void PluginTests::embedSteamFix_data()
{
    QTest::addColumn<bool>("x86");
    QTest::addColumn<bool>("hasPair");
    QTest::newRow("x64") << false << false;
    QTest::newRow("x86") << true << true;
    QTest::newRow("missing-x86-pair") << true << false;
}

void PluginTests::embedSteamFix()
{
    QFETCH(bool, x86);
    QFETCH(bool, hasPair);
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir root(temp.path());
    const QDir install(root.filePath(u"install"_s));
    const QDir kit(root.filePath(u"fake-kit"_s));
    QVERIFY(writeFile(install, u"Game.exe"_s, minimalPe(x86 ? 0x14c : 0x8664)));
    QVERIFY(writeFile(install, u"EOSSDK-Win64.dll"_s));
    QVERIFY(writeFile(install, u"winmm.dll"_s, "old winmm"));
    QVERIFY(writeFile(install, u"winmm.txt"_s, "old loader config"));
    QVERIFY(writeFile(kit, u"SteamFix64.dll"_s, "steam64"));
    QVERIFY(writeFile(kit, u"winmm.dll"_s, "winmm64"));
    QVERIFY(writeFile(kit, u"cmd_stub.exe"_s, "fake cmd stub"));
    QVERIFY(writeFile(kit, u"EpicFix64.dll"_s));
    const auto loader32 = minimalPe(0x14c, "winmm32");
    if (hasPair) {
        QVERIFY(writeFile(kit, u"x86_optional/SteamFix32.dll"_s, minimalPe(0x14c)));
        QVERIFY(writeFile(kit, u"x86_optional/winmm32.dll"_s, loader32));
    }
    auto settings = onlineFixSettings(kit);
    settings.insert(u"autoEmbedOnlineFix"_s, !x86);
    const auto before = snapshotFiles(install);
    const auto result = embedOnlineFix(install.path(), u"123"_s, root.path(), settings, x86);
    if (x86 && !hasPair) {
        QVERIFY(!result.ok && !result.embedded && result.targets.isEmpty());
        QCOMPARE(result.error, u"32-bit Online-Fix kit missing (x86_optional.zip / SteamFix32). "
                               u"It may have been quarantined by Windows Security."_s);
        QCOMPARE(snapshotFiles(install), before);
        return;
    }
    QVERIFY2(result.ok, qPrintable(result.error));
    const auto ini = readFile(install, u"SteamFix.ini"_s);
    QVERIFY(ini.contains("RealAppId=123\r\nFakeAppId=480\r\n"));
    QVERIFY(ini.contains("UnlockAllDLC=true\r\n"));
    QVERIFY(ini.endsWith("[DLC]\r\n0=dlc\r\n"));
    QVERIFY(result.embedded && !result.epic && !result.skipped);
    QCOMPARE(result.targets, QStringList{install.path()});
    QCOMPARE(readFile(install, u"winmm.dll"_s), x86 ? loader32 : QByteArray("winmm64"));
    QCOMPARE(readFile(install, u"winmm.txt"_s), QByteArray(x86 ? "SteamFix32.dll" : "SteamFix64.dll"));
    QCOMPARE(readFile(install, u"steam_appid.txt"_s), QByteArray("480\n"));
    QCOMPARE(readFile(install, u"cmd.exe"_s), QByteArray("fake cmd stub"));
    QVERIFY(install.exists(u"FreeTP/UserData/AnonFolderSave.txt"_s));
    QVERIFY(!install.exists(u"EpicFix64.dll"_s)); // Plain EOSSDK does not require EpicFix.
    QVERIFY(!install.exists(u"OnlineFix.ini"_s));
    const auto marker = QJsonDocument::fromJson(readFile(install, launchMarkerName)).object();
    QCOMPARE(marker.value(u"onlineFix"_s).toObject().value(u"flavor"_s).toString(), u"steamfix"_s);
}

void PluginTests::embedX86OnlineFix_data()
{
    QTest::addColumn<QString>("layout");
    QTest::newRow("named-root-pair-wins") << u"named"_s;
    QTest::newRow("plain-root-pair-after-wrong-machine") << u"plain"_s;
    QTest::newRow("optional-pair-after-incomplete-root") << u"optional"_s;
    QTest::newRow("files-from-different-dirs-do-not-form-pair") << u"missing"_s;
}

void PluginTests::embedX86OnlineFix()
{
    QFETCH(QString, layout);
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir root(temp.path());
    const QDir install(root.filePath(u"install"_s));
    const QDir kit(root.filePath(u"fake-kit"_s));
    QVERIFY(writeFile(install, u"Game.exe"_s, minimalPe(0x14c)));
    QVERIFY(writeFile(install, u"OnlineFix64.dll"_s));
    QVERIFY(writeFile(install, u"GameOverlayRenderer.dll"_s));
    QVERIFY(writeFile(kit, u"OnlineFix64.dll"_s));
    const auto namedFix = minimalPe(0x14c, "named fix");
    const auto plainFix = minimalPe(0x14c, "plain fix");
    const auto optionalFix = minimalPe(0x14c, "optional fix");
    const auto namedLoader = minimalPe(0x14c, "named loader");
    const auto plainLoader = minimalPe(0x14c, "plain loader");
    const auto optionalLoader = minimalPe(0x14c, "optional loader");
    const auto x64 = minimalPe(0x8664);
    const bool named = layout == u"named"_s;
    const bool plain = layout == u"plain"_s;
    const bool optional = layout == u"optional"_s;
    QVERIFY(writeFile(kit, u"OnlineFix32.dll"_s, plain ? x64 : namedFix));
    QVERIFY(writeFile(kit, u"OnlineFix.dll"_s, plainFix));
    QVERIFY(writeFile(kit, u"winmm32.dll"_s, named ? namedLoader : x64));
    QVERIFY(writeFile(kit, u"winmm.dll"_s, named || plain ? plainLoader : x64));
    QVERIFY(writeFile(kit, u"SteamOverlay32.dll"_s, minimalPe(0x14c)));
    QVERIFY(writeFile(kit, u"StubDRM32.dll"_s, x64));
    QVERIFY(writeFile(kit, u"x86_optional/winmm32.dll"_s, optionalLoader));
    if (named || optional) {
        QVERIFY(writeFile(kit, u"x86_optional/OnlineFix.dll"_s, optionalFix));
        QVERIFY(writeFile(kit, u"x86_optional/StubDRM32.dll"_s, minimalPe(0x14c)));
    }

    const auto before = snapshotFiles(install);
    const auto result = embedOnlineFix(install.path(), u"123"_s, root.path(), onlineFixSettings(kit));
    if (layout == u"missing"_s) {
        QVERIFY(!result.ok && !result.embedded && result.targets.isEmpty());
        QCOMPARE(result.error, u"32-bit Online-Fix kit missing (x86_optional.zip with OnlineFix.dll + "
                               u"winmm32 + SteamOverlay32). Kit may be quarantined."_s);
        QCOMPARE(snapshotFiles(install), before);
        return;
    }
    QVERIFY2(result.ok, qPrintable(result.error));
    QVERIFY(!install.exists(u"OnlineFix64.dll"_s));
    QVERIFY(result.embedded && !result.epic);
    QCOMPARE(result.targets, QStringList{install.path()});
    QCOMPARE(readFile(install, u"winmm.dll"_s), named ? namedLoader : plain ? plainLoader : optionalLoader);
    QCOMPARE(readFile(install, named ? u"OnlineFix32.dll"_s : u"OnlineFix.dll"_s),
             named ? namedFix : plain ? plainFix : optionalFix);
    QCOMPARE(install.exists(u"SteamOverlay32.dll"_s), !optional);
    QCOMPARE(install.exists(u"StubDRM32.dll"_s), optional);
    const QByteArray list = readFile(install, u"dlllist.txt"_s);
    if (named)
        QCOMPARE(list, QByteArray("SteamOverlay32.dll\r\nOnlineFix32.dll\r\n"));
    else if (plain)
        QCOMPARE(list, QByteArray("SteamOverlay32.dll\r\nOnlineFix.dll\r\n"));
    else
        QCOMPARE(list, QByteArray("OnlineFix.dll\r\nStubDRM32.dll\r\n"));
    QVERIFY(!install.exists(u"GameOverlayRenderer.dll"_s));
    QCOMPARE(readFile(install, u"steam_appid.txt"_s), QByteArray("480\n"));
}

void PluginTests::embedX86OnlineFixArchive()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir root(temp.path());
    const QDir install(root.filePath(u"install"_s));
    const QDir kit(root.filePath(u"fake-kit"_s));
    const QDir archiveFiles(root.filePath(u"archive-files"_s));
    QVERIFY(writeFile(install, u"Game.exe"_s, minimalPe(0x14c)));
    QVERIFY(writeFile(kit, u"OnlineFix64.dll"_s));
    QVERIFY(writeFile(archiveFiles, u"OnlineFix.dll"_s, minimalPe(0x14c, "incomplete root")));
    const auto fix = minimalPe(0x14c, "nested fix");
    const auto loader = minimalPe(0x14c, "nested loader");
    QVERIFY(writeFile(archiveFiles, u"nested/OnlineFix32.dll"_s, fix));
    QVERIFY(writeFile(archiveFiles, u"nested/winmm.dll"_s, loader));
    QProcess zip;
    zip.setWorkingDirectory(archiveFiles.path());
    zip.start(u"cmake"_s, {u"-E"_s, u"tar"_s, u"cf"_s, kit.filePath(u"x86_optional.zip"_s),
                          u"--format=zip"_s, u"OnlineFix.dll"_s, u"nested"_s});
    QVERIFY2(zip.waitForFinished(), qPrintable(zip.errorString()));
    QCOMPARE(zip.exitStatus(), QProcess::NormalExit);
    QCOMPARE(zip.exitCode(), 0);

    const auto result = embedOnlineFix(install.path(), u"123"_s, root.path(), onlineFixSettings(kit));
    QVERIFY2(result.ok, qPrintable(result.error));
    QVERIFY(result.embedded);
    QCOMPARE(readFile(install, u"OnlineFix32.dll"_s), fix);
    QCOMPARE(readFile(install, u"winmm.dll"_s), loader);
    QCOMPARE(readFile(install, u"dlllist.txt"_s), QByteArray("OnlineFix32.dll\r\n"));
    QVERIFY(!kit.exists(u"x86_optional"_s));
}

void PluginTests::applyDlcUnlocksSteamFix()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir root(temp.path());
    const QDir target(root.filePath(u"game/bin"_s));
    const auto steamIni = u"SteamFix.ini"_s;
    const auto onlineIni = u"OnlineFix.ini"_s;
    QVERIFY(writeFile(target, u"Game-Win64-Shipping.exe"_s));
    QVERIFY(writeFile(target, u"SteamFix32.dll"_s));
    QVERIFY(writeFile(target, steamIni, "Workshop=false\r\nOverlay=false\r\n"));
    QVERIFY(writeFile(target, onlineIni, "unrelated ini"));
    QVERIFY(writeFile(root, launchMarkerName, R"({"keep":42,"appid":"old"})"));

    const QStringList ids{u"200"_s, QString(), u" 200 "_s, u" 300 "_s, u"  "_s};
    QVERIFY(applyDlcUnlocks(root.path(), u"123"_s, ids));
    auto ini = readFile(target, steamIni);
    QVERIFY(ini.contains("RealAppId=123\r\n"));
    QVERIFY(ini.contains("Overlay=false\r\n"));
    QVERIFY(ini.contains("Workshop=false\r\n"));
    QVERIFY(ini.contains("UnlockAllDLC=true\r\n"));
    QVERIFY(ini.endsWith("[DLC]\r\n0=dlc\r\n"));
    QCOMPARE(readFile(target, onlineIni), QByteArray("unrelated ini"));
    QVERIFY(!root.exists(steamIni));
    auto marker = QJsonDocument::fromJson(readFile(root, launchMarkerName)).object();
    QCOMPARE(marker, (QJsonObject{{u"keep"_s, 42}, {u"appid"_s, u"123"_s},
                                  {u"selectedDlc"_s, QJsonArray{u"200"_s, u"300"_s}}}));

    QVERIFY(applyDlcUnlocks(root.path(), u"123"_s, {}));
    ini = readFile(target, steamIni);
    QVERIFY(ini.contains("Overlay=false\r\n"));
    QVERIFY(ini.contains("Workshop=false\r\n"));
    QVERIFY(ini.contains("UnlockAllDLC=false\r\n"));
    QVERIFY(ini.endsWith("[DLC]\r\n"));
    marker = QJsonDocument::fromJson(readFile(root, launchMarkerName)).object();
    QCOMPARE(marker.value(u"selectedDlc"_s), QJsonValue(QJsonArray{}));
}

void PluginTests::applyDlcUnlocksOnlineFix()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir root(temp.path());
    const auto onlineIni = u"OnlineFix.ini"_s;
    const auto steamIni = u"SteamFix.ini"_s;
    QVERIFY(writeFile(root, onlineIni, "[Main]\r\nUnlockAllDLC=true\r\n"));
    QVERIFY(writeFile(root, steamIni));
    QVERIFY(writeFile(root, u"winmm.dll"_s));
    QVERIFY(applyDlcUnlocks(root.path(), u"123"_s, {}));
    QVERIFY(!root.exists(steamIni));
    QVERIFY(readFile(root, onlineIni).contains("UnlockAllDLC=false\r\n"));

    const QByteArray gameIni = "\xEF\xBB\xBF[Main]\r\nRealAppId=123\r\n"
                               "  UnlockAllDLC = true ; keep comment\r\n[Hashes]\r\nsteam=abc\r\n";
    QVERIFY(writeFile(root, onlineIni, gameIni));
    QVERIFY(applyDlcUnlocks(root.path(), u"123"_s, {}));
    QByteArray disabledIni = gameIni;
    disabledIni.replace("= true", "= false");
    QCOMPARE(readFile(root, onlineIni), disabledIni);
    const auto marker = QJsonDocument::fromJson(readFile(root, launchMarkerName)).object();
    QCOMPARE(marker.value(u"selectedDlc"_s), QJsonValue(QJsonArray{}));
    QVERIFY(applyDlcUnlocks(root.path(), u"123"_s, {u"200"_s}));
    QCOMPARE(readFile(root, onlineIni), gameIni);

    QVERIFY(writeFile(root, onlineIni, "[Main]\nRealAppId=123\n[Hashes]\nsteam=abc\n"));
    QVERIFY(applyDlcUnlocks(root.path(), u"123"_s, {}));
    QCOMPARE(readFile(root, onlineIni),
             QByteArray("[Main]\nUnlockAllDLC=false\nRealAppId=123\n[Hashes]\nsteam=abc\n"));
}

void PluginTests::applyDlcUnlocksMarkerOnly()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir root(temp.path());
    QVERIFY(!applyDlcUnlocks({}, u"123"_s, {}));
    QVERIFY(!applyDlcUnlocks(root.filePath(u"missing"_s), u"123"_s, {}));
    QVERIFY(!applyDlcUnlocks(root.path(), {}, {}));
    QVERIFY(!root.exists(launchMarkerName));
    QVERIFY(root.mkdir(launchMarkerName));
    QVERIFY(!applyDlcUnlocks(root.path(), u"123"_s, {}));
    QVERIFY(root.rmdir(launchMarkerName));
    QVERIFY(writeFile(root, u"OnlineFix64.dll"_s));
    QVERIFY(applyDlcUnlocks(root.path(), u"123"_s, {u"200"_s}));
    QVERIFY(!root.exists(u"SteamFix.ini"_s));
    QVERIFY(!root.exists(u"OnlineFix.ini"_s));
    const auto marker = QJsonDocument::fromJson(readFile(root, launchMarkerName)).object();
    QCOMPARE(marker, (QJsonObject{{u"appid"_s, u"123"_s},
                                  {u"selectedDlc"_s, QJsonArray{u"200"_s}}}));

    QVERIFY(writeFile(root, u"winmm.dll"_s));
    QVERIFY(applyDlcUnlocks(root.path(), u"123"_s, {QString()}));
    const auto ini = readFile(root, u"SteamFix.ini"_s);
    QVERIFY(ini.contains("Overlay=true\r\n"));
    QVERIFY(ini.contains("Workshop=true\r\n"));
    QVERIFY(ini.contains("UnlockAllDLC=false\r\n"));
    QVERIFY(ini.endsWith("[DLC]\r\n"));
    const auto updated = QJsonDocument::fromJson(readFile(root, launchMarkerName)).object();
    QCOMPARE(updated.value(u"selectedDlc"_s), QJsonValue(QJsonArray{}));
    QVERIFY(applyDlcUnlocks(root.path(), u"123"_s, {}));
    QCOMPARE(readFile(root, u"SteamFix.ini"_s), ini);
    QCOMPARE(QJsonDocument::fromJson(readFile(root, launchMarkerName)).object(), updated);
}

void PluginTests::pluginLaunchUsesSelectedOptionThenSteamMarker()
{
    const LaunchRegistry registry;
    QVERIFY(registry.isValid());
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir root(temp.path());
    const SteamidraPlugin plugin(root.path());
    arachnel::core::LibraryGame local;
    // No app ID: even if the cache is skipped, launch discovery stays offline.
    local.installPath = root.path();
    QVERIFY(writeFile(root, u"Game.exe"_s));
    QVERIFY(writeFile(root, u"bin/cached.bin"_s));
    QVERIFY(root.mkdir(u"directory"_s));
    const QString cached = root.filePath(u"bin/cached.bin"_s);
    const QString staleWorkDir = root.filePath(u"missing"_s);
    const QJsonObject selected{{u"id"_s, u"extra"_s}, {u"title"_s, u"Extra mode"_s},
                               {u"executable"_s, cached}, {u"workingDirectory"_s, staleWorkDir},
                               {u"arguments"_s, QJsonArray{u" --extra "_s, 7, u""_s, u" "_s}},
                               {u"type"_s, u"option"_s}, {u"isDefault"_s, true}};
    const QJsonObject noWorkDir{{u"id"_s, u"no-work-dir"_s}, {u"path"_s, cached}};
    const QJsonObject directory{{u"id"_s, u"dir"_s}, {u"path"_s, root.filePath(u"directory"_s)},
                                {u"executable"_s, cached}};
    const QJsonObject missing{{u"id"_s, u"missing"_s}, {u"path"_s, staleWorkDir},
                              {u"executable"_s, cached}};
    const QJsonObject launch{{u"type"_s, u"exe"_s}, {u"source"_s, u"steam"_s},
                             {u"path"_s, cached}, {u"workingDirectory"_s, staleWorkDir},
                             {u"arguments"_s, QJsonArray{u" --steam "_s, 7, u" "_s, u"two words"_s}}};
    const auto marker = QJsonDocument(QJsonObject{
        {u"launch"_s, launch},
        {u"launchOptions"_s, QJsonArray{7, missing, selected, directory, noWorkDir}}
    }).toJson();
    QVERIFY(writeFile(root, launchMarkerName, marker));

    const auto options = plugin.launchOptions(local);
    QCOMPARE(options.size(), 2);
    QCOMPARE(options[0].id, u"extra"_s);
    QCOMPARE(options[0].title, u"Extra mode"_s);
    QCOMPARE(options[0].type, u"option"_s);
    QVERIFY(options[0].isDefault);
    QCOMPARE(options[0].arguments, QStringList{u"--extra"_s});
    QCOMPARE(options[1].id, u"no-work-dir"_s);
    QVERIFY(!options[1].isDefault);

    local.selectedLaunchOptionId = u"extra"_s;
    const auto selectedInfo = plugin.launchInfo(local);
    QCOMPARE(selectedInfo.executable, cached);
    QCOMPARE(selectedInfo.workingDirectory, root.filePath(u"bin"_s));
    QCOMPARE(selectedInfo.arguments, options[0].arguments);

    local.selectedLaunchOptionId = u"no-work-dir"_s;
    const auto noWorkDirInfo = plugin.launchInfo(local);
    QCOMPARE(noWorkDirInfo.executable, cached);
    QCOMPARE(noWorkDirInfo.workingDirectory, root.filePath(u"bin"_s));
    QVERIFY(noWorkDirInfo.arguments.isEmpty());

    for (const QString& selection : {QString(), u"missing"_s, u"dir"_s}) {
        local.selectedLaunchOptionId = selection;
        const auto info = plugin.launchInfo(local);
        QCOMPARE(info.executable, cached);
        QCOMPARE(info.workingDirectory, root.filePath(u"bin"_s));
        QCOMPARE(info.arguments, (QStringList{u"--steam"_s, u"two words"_s}));
    }
    QCOMPARE(readFile(root, launchMarkerName), marker);
}

void PluginTests::pluginLaunchResolvesThenUsesLegacyMarker()
{
    const LaunchRegistry registry;
    QVERIFY(registry.isValid());
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir root(temp.path());
    const SteamidraPlugin plugin(root.path());
    arachnel::core::LibraryGame local;
    local.installPath = root.path();
    QVERIFY(writeFile(root, u"bin/Game.exe"_s));
    QVERIFY(writeFile(root, u"legacy.bin"_s));
    QVERIFY(writeFile(root, u"Cmd.Exe"_s));
    const QString game = root.filePath(u"bin/Game.exe"_s);
    const QString legacy = root.filePath(u"legacy.bin"_s);
    const QJsonObject launch{{u"type"_s, u"exe"_s}, {u"source"_s, u"heuristic"_s},
                             {u"path"_s, legacy}, {u"workingDirectory"_s, root.filePath(u"bin"_s)},
                             {u"arguments"_s, QJsonArray{u" --old "_s}}};
    QJsonObject marker{{u"launch"_s, launch}, {u"appid"_s, u"old"_s}, {u"unrelated"_s, 42}};
    const auto writeMarker = [&] {
        return writeFile(root, launchMarkerName, QJsonDocument(marker).toJson());
    };
    QVERIFY(writeMarker());
    const auto resolved = plugin.launchInfo(local);
    QCOMPARE(resolved.executable, game);
    QCOMPARE(resolved.workingDirectory, root.filePath(u"bin"_s));
    QVERIFY(resolved.arguments.isEmpty());
    const QJsonObject refreshedLaunch{{u"type"_s, u"exe"_s}, {u"source"_s, u"heuristic"_s},
                                      {u"path"_s, game}, {u"workingDirectory"_s, resolved.workingDirectory}};
    auto refreshed = marker;
    refreshed.insert(u"launch"_s, refreshedLaunch);
    QCOMPARE(QJsonDocument::fromJson(readFile(root, launchMarkerName)).object(), refreshed);

    QVERIFY(QFile::remove(game));
    QVERIFY(writeMarker());
    const auto fallback = plugin.launchInfo(local);
    QCOMPARE(fallback.executable, legacy);
    QCOMPARE(fallback.workingDirectory, root.filePath(u"bin"_s));
    QCOMPARE(fallback.arguments, QStringList{u"--old"_s});

    for (const QString& path : {u"Cmd.Exe"_s, u"bin"_s}) {
        auto invalidLaunch = launch;
        invalidLaunch.insert(u"path"_s, root.filePath(path));
        invalidLaunch.insert(u"source"_s, u"steam"_s);
        marker.insert(u"launch"_s, invalidLaunch);
        QVERIFY(writeMarker());
        const auto noLaunch = plugin.launchInfo(local);
        QVERIFY(noLaunch.executable.isEmpty());
        QVERIFY(noLaunch.arguments.isEmpty());
        QCOMPARE(noLaunch.workingDirectory, local.installPath);
    }
}

void PluginTests::pluginLaunchSteamFallback_data()
{
    QTest::addColumn<QString>("steamAppId");
    QTest::addColumn<QString>("id");
    QTest::addColumn<QString>("magnetUri");
    QTest::addColumn<QString>("appId");
    QTest::newRow("explicit") << u" steam://app/100 "_s << u"steam-200"_s << u"300"_s << u"100"_s;
    QTest::newRow("entry-id") << QString() << u"steam-200"_s << u"300"_s << u"200"_s;
    QTest::newRow("numeric-magnet") << QString() << u"other-200"_s << u" 300 "_s << u"300"_s;
    QTest::newRow("magnet-uri") << QString() << u"other-200"_s << u" magnet:?xt=urn:btih:abcd "_s << QString();
    QTest::newRow("mixed-app-id") << u"100x"_s << QString() << QString() << QString();
    QTest::newRow("empty") << QString() << u"other-200"_s << QString() << QString();
}

void PluginTests::pluginLaunchSteamFallback()
{
    QFETCH(QString, steamAppId);
    QFETCH(QString, id);
    QFETCH(QString, magnetUri);
    QFETCH(QString, appId);
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const SteamidraPlugin plugin(temp.path());
    arachnel::core::LibraryGame local;
    local.installPath = QDir(temp.path()).filePath(u"missing"_s);
    local.steamAppId = steamAppId;
    local.id = id;
    local.magnetUri = magnetUri;
    const auto info = plugin.launchInfo(local);
    if (appId.isEmpty()) {
        QVERIFY(info.executable.isEmpty());
        QVERIFY(info.arguments.isEmpty());
        QCOMPARE(info.workingDirectory, local.installPath);
    } else {
        QVERIFY(!info.executable.isEmpty());
        QCOMPARE(info.arguments, QStringList{u"steam://rungameid/"_s + appId});
        QCOMPARE(info.workingDirectory, info.executable == u"steam"_s
                                            ? local.installPath : QFileInfo(info.executable).absolutePath());
    }
}

void PluginTests::pluginLaunchOptionsDiscoverAndCache()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir root(temp.path());
    const SteamidraPlugin plugin(root.path());
    arachnel::core::LibraryGame local;
    QVERIFY(plugin.launchOptions(local).isEmpty());
    local.installPath = root.filePath(u"missing"_s);
    QVERIFY(plugin.launchOptions(local).isEmpty());
    local.installPath = root.path();
    QVERIFY(writeFile(root, launchMarkerName, "{invalid json"));
    QVERIFY(plugin.launchOptions(local).isEmpty());
    QCOMPARE(readFile(root, launchMarkerName), QByteArray("{invalid json"));

    QTemporaryDir original;
    QVERIFY(original.isValid());
    QVERIFY(writeFile(QDir(original.path()), u"old.exe"_s));
    const QJsonObject stale{{u"id"_s, u"old"_s}, {u"path"_s, original.filePath(u"old.exe"_s)}};
    const QJsonObject marker{{u"unrelated"_s, 42}, {u"launchOptions"_s, QJsonArray{stale}}};
    QVERIFY(writeFile(root, launchMarkerName, QJsonDocument(marker).toJson()));
    QVERIFY(writeFile(root, u"bin/Game.exe"_s));
    const QString game = root.filePath(u"bin/Game.exe"_s);
    const QString workingDirectory = root.filePath(u"bin"_s);
    const auto discovered = plugin.launchOptions(local);
    QCOMPARE(discovered.size(), 1);
    QCOMPARE(discovered[0].id, u"default"_s);
    QCOMPARE(discovered[0].title, u"Game"_s);
    QCOMPARE(discovered[0].executable, game);
    QCOMPARE(discovered[0].workingDirectory, workingDirectory);
    QVERIFY(discovered[0].arguments.isEmpty());
    QVERIFY(discovered[0].type.isEmpty());
    QVERIFY(discovered[0].isDefault);

    const QJsonObject cached{{u"id"_s, u"default"_s}, {u"title"_s, u"Game"_s}, {u"path"_s, game},
                             {u"workingDirectory"_s, workingDirectory}, {u"arguments"_s, QJsonArray()},
                             {u"type"_s, u""_s}, {u"isDefault"_s, true}};
    auto expected = marker;
    expected.insert(u"launchOptions"_s, QJsonArray{cached});
    const auto markerBytes = readFile(root, launchMarkerName);
    QCOMPARE(QJsonDocument::fromJson(markerBytes).object(), expected);
    const auto fromCache = plugin.launchOptions(local);
    QCOMPARE(fromCache.size(), 1);
    QCOMPARE(fromCache[0].executable, game);
    QCOMPARE(readFile(root, launchMarkerName), markerBytes);
}

void PluginTests::pluginDetectUpdate_data()
{
    QTest::addColumn<QString>("localVersion");
    QTest::addColumn<QString>("remoteVersion");
    QTest::addColumn<QString>("localUpload");
    QTest::addColumn<QString>("remoteUpload");
    QTest::addColumn<QString>("expected");
    const QString none;
    const auto oldDay = u"2025-02-01"_s;
    const auto newDay = u"2025-02-02"_s;
    QTest::newRow("no-metadata") << none << none << none << none << none;
    QTest::newRow("first-version") << none << u"100"_s << newDay << oldDay << u"100"_s;
    QTest::newRow("changed-build") << u"100"_s << u"101"_s << newDay << oldDay << u"101"_s;
    // Steam can roll a branch back, so any build ID change is an update to what the store serves.
    QTest::newRow("lower-build") << u"101"_s << u"100"_s << newDay << oldDay << u"100"_s;
    QTest::newRow("build-replaces-date") << newDay << u"100"_s << newDay << oldDay << u"100"_s;
    QTest::newRow("first-upload") << none << none << none << (newDay + u"T00:00:00Z"_s) << newDay;
    QTest::newRow("newer-upload-same-build") << u"100"_s << u"100"_s << oldDay << newDay << u"100"_s;
    QTest::newRow("offset-newer-instant") << none << none << u"2025-02-02T00:00:00+02:00"_s
        << u"2025-02-01T23:00:00Z"_s << oldDay;
    QTest::newRow("offset-same-instant") << none << none << u"2025-02-01T23:00:00Z"_s
        << u"2025-02-02T01:00:00+02:00"_s << none;
    // When the catalog sends an invalid upload date, compare the raw strings and show
    // the first ten characters as a best-effort date label.
    QTest::newRow("invalid-upload") << none << none << newDay << u"unknown upload"_s << u"unknown up"_s;
    QTest::newRow("older-date-version") << newDay << oldDay << none << none << none;
    QTest::newRow("upload-outranks-older-date-version") << newDay << oldDay << oldDay << newDay << oldDay;
    QTest::newRow("newer-date-version-equal-upload") << oldDay << newDay << oldDay << oldDay << newDay;
    // Catalogs label versions with dates, so a newer date version can signal an update
    // even when the upload date is older.
    QTest::newRow("newer-date-version-older-upload") << oldDay << newDay << newDay << oldDay << newDay;
    // Catalogs can also use timestamps as version labels; treat those as build IDs
    // and reserve date ordering for date-only versions.
    QTest::newRow("timestamp-version") << newDay << (oldDay + u"T00:00:00Z"_s)
        << newDay << oldDay << (oldDay + u"T00:00:00Z"_s);
}

void PluginTests::pluginDetectUpdate()
{
    QFETCH(QString, localVersion);
    QFETCH(QString, remoteVersion);
    QFETCH(QString, localUpload);
    QFETCH(QString, remoteUpload);
    QFETCH(QString, expected);
    const SteamidraPlugin plugin({});
    arachnel::core::LibraryGame local;
    arachnel::core::CatalogEntry remote;
    local.version = localVersion;
    remote.version = remoteVersion;
    local.uploadDate = localUpload;
    remote.uploadDate = remoteUpload;
    const auto result = plugin.detectUpdate(local, remote);
    QCOMPARE(result.has_value(), !expected.isEmpty());
    if (result)
        QCOMPARE(*result, expected);
}

void PluginTests::depotkitRequestAndProgress()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir staging(temp.path());
    for (const QString& name : {u"101_1.manifest"_s, u"101_2.manifest"_s, u"102_1.manifest"_s,
                                u"102_2.manifest"_s, u"103_1.manifest"_s})
        QVERIFY(writeFile(staging, name, "not a manifest"));
    const QString key(64, u'A');
    LuaParsed parsed{
        {{u"100"_s, key}, {u"101"_s, key}, {u"102"_s, key}, {u"103"_s, key}, {u"104"_s, key}},
        {{u"101"_s, u"2"_s}, {u"102"_s, u"missing"_s}},
        {{u"101"_s, u"windows, linux"_s}, {u"103"_s, u"windows"_s}, {u"104"_s, u"windows"_s}}};
    QVector<arachnel::core::OwnedDownloadProgress> progress;
    QList<uint32_t> ids;
    QStringList paths;
    QStringList keys;
    QByteArray installDir;
    uint32_t app = 0;
    uint32_t maxDownloads = 0;
    uint32_t cell = 1;
    int validate = 0;
    const auto download = [&](const depotkit_request* req, depotkit_progress_fn report, void* user,
                              depotkit_control*) {
        app = req->app_id;
        installDir = req->install_dir;
        validate = req->validate;
        maxDownloads = req->max_downloads;
        cell = req->cell_id;
        for (size_t i = 0; i < req->depot_count; ++i) {
            ids.append(req->depots[i].depot_id);
            paths.append(QDir::fromNativeSeparators(QString::fromUtf8(req->depots[i].manifest_path)));
            keys.append(QString::fromLatin1(req->depots[i].key_hex));
        }
        depotkit_progress event{};
        event.phase = DEPOTKIT_PHASE_PLANNING;
        event.detail = "Skipping depot 102";
        report(&event, user);
        event.phase = DEPOTKIT_PHASE_PAUSED;
        event.detail = nullptr;
        event.bytes_done = 50;
        event.bytes_total = 100;
        event.rate_bps = 500;
        report(&event, user);
        event.phase = DEPOTKIT_PHASE_DONE;
        event.detail = "";
        report(&event, user);
        return DEPOTKIT_OK;
    };
    // A skip in planning turns even DEPOTKIT_OK into an incomplete-download error.
    QTest::ignoreMessage(QtWarningMsg, "[steamidra] depotkit skipped a depot: download incomplete");
    QVERIFY_EXCEPTION_THROWN(
        runDepotkit(u"100"_s, parsed, u"  "_s + staging.filePath(u"dest"_s) + u"  "_s,
                    staging.path(), u"LiNuX"_s, false, [&](const auto& p) { progress.append(p); },
                    {}, nullptr, download),
        std::runtime_error);
    QCOMPARE(app, 100u);
    QCOMPARE(ids, (QList<uint32_t>{101, 102}));
    QCOMPARE(paths, (QStringList{staging.filePath(u"101_2.manifest"_s),
                                 staging.filePath(u"102_1.manifest"_s)}));
    QCOMPARE(keys, (QStringList{key.toLower(), key.toLower()}));
    QCOMPARE(installDir, QDir::toNativeSeparators(staging.filePath(u"dest"_s)).toUtf8());
    QCOMPARE(maxDownloads, 24u);
    QCOMPARE(validate, 1);
    QCOMPARE(cell, 0u);
    QCOMPARE(progress.size(), 4);
    QCOMPARE(progress[0].percent, 1);
    QCOMPARE(progress[0].detail, u"Steam CDN · 2 depot(s)…"_s);
    QCOMPARE(progress[1].status, u"starting"_s);
    QCOMPARE(progress[1].percent, 0);
    QCOMPARE(progress[2].status, u"paused"_s);
    QCOMPARE(progress[2].detail, u"Paused"_s);
    QCOMPARE(progress[2].percent, 50);
    QCOMPARE(progress[2].bytesDownloaded, 50);
    QCOMPARE(progress[2].totalBytes, 100);
    QCOMPARE(progress[2].downloadRateBps, 0);
    QCOMPARE(progress[3].percent, 99);
}

void PluginTests::depotkitOsFallbackAndInvalidId()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir staging(temp.path());
    QVERIFY(writeFile(staging, u"101_1.manifest"_s, "not a manifest"));
    QVERIFY(writeFile(staging, u"4294967296_1.manifest"_s, "not a manifest"));
    const QString key(64, u'a');
    const LuaParsed parsed{{{u"101"_s, key}, {u"4294967296"_s, key}}, {},
                           {{u"101"_s, u"windows"_s}, {u"4294967296"_s, u"windows"_s}}};
    QList<uint32_t> ids;
    const auto download = [&](const depotkit_request* req, depotkit_progress_fn, void*,
                              depotkit_control*) {
        for (size_t i = 0; i < req->depot_count; ++i)
            ids.append(req->depots[i].depot_id);
        return DEPOTKIT_OK;
    };
    // Neither an incompatible build nor a partially encodable request may start.
    for (const auto& os : {u"osx"_s, u"windows"_s}) {
        QVERIFY_EXCEPTION_THROWN(runDepotkit(u"100"_s, parsed, staging.path(), staging.path(),
                                            os, true, {}, {}, nullptr, download), std::runtime_error);
        QVERIFY(ids.isEmpty());
    }
}

void PluginTests::depotkitStopsBeforeDownload()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir staging(temp.path());
    QVERIFY(writeFile(staging, u"101_1.manifest"_s, "not a manifest"));
    const QString key(64, u'a');
    int downloads = 0;
    int progress = 0;
    const auto download = [&](const depotkit_request*, depotkit_progress_fn, void*, depotkit_control*) {
        ++downloads;
        return DEPOTKIT_OK;
    };
    const auto run = [&](const LuaParsed& parsed, const QString& dest, bool cancelled = false) {
        return runDepotkit(u"100"_s, parsed, dest, staging.path(), u"auto"_s, false,
                           [&](const auto&) { ++progress; }, [&] { return cancelled; },
                           nullptr, download);
    };
    QVERIFY_EXCEPTION_THROWN(run({}, staging.path()), std::runtime_error);
    QVERIFY_EXCEPTION_THROWN(run({{}, {{u"101"_s, u"1"_s}}, {}}, staging.path()),
                             std::runtime_error);
    const LuaParsed complete{{{u"101"_s, key}}, {}, {}};
    auto missing = complete;
    missing.depots.insert(u"102"_s, key);
    QTest::ignoreMessage(QtWarningMsg, "[steamidra] missing depot(s) for windows : 102");
    QVERIFY_EXCEPTION_THROWN(run(missing, staging.path()), std::runtime_error);
    QVERIFY_EXCEPTION_THROWN(run(complete, u" "_s), std::runtime_error);
    QVERIFY_EXCEPTION_THROWN(run(complete, staging.path(), true), std::runtime_error);
    QCOMPARE(downloads, 0);
    QCOMPARE(progress, 0);
}

void PluginTests::depotkitDownloadResult_data()
{
    QTest::addColumn<int>("result");
    QTest::addColumn<QByteArray>("detail");
    QTest::addColumn<QString>("error");
    QTest::newRow("unreadable-file-list") << int(DEPOTKIT_OK)
        << QByteArray("Skipping depot 101") << QString();
    QTest::newRow("last-reported-detail") << int(DEPOTKIT_ERR_NETWORK)
        << QByteArray("Transfer failed") << u"depotkit failed: Transfer failed"_s;
    QTest::newRow("error-without-progress") << int(DEPOTKIT_ERR_NETWORK) << QByteArray()
        << u"depotkit failed: "_s + QString::fromUtf8(depotkit_strerror(DEPOTKIT_ERR_NETWORK));
    QTest::newRow("cancelled-by-downloader") << int(DEPOTKIT_ERR_CANCELLED) << QByteArray()
        << u"Cancelled"_s;
}

void PluginTests::depotkitDownloadResult()
{
    QFETCH(int, result);
    QFETCH(QByteArray, detail);
    QFETCH(QString, error);
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir staging(temp.path());
    QVERIFY(writeFile(staging, u"101_1.manifest"_s, "not a manifest"));
    const LuaParsed parsed{{{u"101"_s, QString(64, u'a')}}, {}, {}};
    const auto download = [&](const depotkit_request*, depotkit_progress_fn report, void* user,
                              depotkit_control*) {
        if (!detail.isEmpty()) {
            depotkit_progress event{};
            // The skip prefix is only special in planning.
            event.phase = DEPOTKIT_PHASE_DOWNLOADING;
            event.detail = detail.constData();
            report(&event, user);
            event.detail = "";
            report(&event, user);
        }
        return static_cast<depotkit_result>(result);
    };
    if (result == DEPOTKIT_OK)
        QTest::ignoreMessage(QtWarningMsg,
                             "[steamidra] keeping file inventory: unreadable file list for depot 101");
    QString actualError;
    QJsonObject inventory;
    try {
        inventory = runDepotkit(u"100"_s, parsed, staging.path(), staging.path(), u"windows"_s,
                                false, {}, {}, nullptr, download);
    } catch (const std::runtime_error& e) {
        actualError = QString::fromUtf8(e.what());
    }
    QCOMPARE(actualError, error);
    QVERIFY(inventory.isEmpty());
}

void PluginTests::manifestProbeOutcomes()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir root(temp.path());
    writeProbeMarker(root, QJsonObject{{u"1203621"_s, u"111"_s},
                                       {u"2815512"_s, u"222"_s},
                                       {u"4951850"_s, u"555"_s}});

    PluginSettings settings;
    settings.relayBaseUrl = u"https://relay.example"_s;
    settings.relayClientToken = u"secret"_s;
    const QByteArray request = probeRequest(root);

    QString fetchedUrl;
    QMap<QString, QString> fetchedHeaders;
    int fetches = 0;
    auto getWith = [&](const QByteArray& body, const QString& error = {}) -> ManifestProbeGet {
        return ManifestProbeGet([&, body, error](const QString& url, int,
                                                 const QMap<QString, QString>& headers,
                                                 QString* errorOut) {
            ++fetches;
            fetchedUrl = url;
            fetchedHeaders = headers;
            if (errorOut)
                *errorOut = error;
            return body;
        });
    };

    const QByteArray newer = probeManifestZip({"manifests/1203621_999.manifest",
                                              "2815512_222.manifest",
                                              "4951850_555.manifest",
                                              "999999_1.manifest"});
    QJsonObject result =
        QJsonDocument::fromJson(probeUpdateJson(settings, request, getWith(newer))).object();
    QCOMPARE(result.value(u"result"_s).toString(), u"update"_s);
    QCOMPARE(result.value(u"changedDepots"_s).toArray(), QJsonArray{u"1203621"_s});
    QCOMPARE(result.value(u"installed"_s).toObject().value(u"1203621"_s).toString(), u"111"_s);
    QCOMPARE(result.value(u"remote"_s).toObject().value(u"1203621"_s).toString(), u"999"_s);
    QCOMPARE(fetchedUrl, u"https://relay.example/v1/download/100?file_type=manifest"_s);
    QCOMPARE(fetchedHeaders.value(u"Accept"_s), u"*/*"_s);
    QCOMPARE(fetchedHeaders.value(u"X-Arachnel-Token"_s), u"secret"_s);
    QCOMPARE(fetches, 1);

    // A failed fetch is an error, never an update.
    result = QJsonDocument::fromJson(
                 probeUpdateJson(settings, request, getWith({}, u"network down"_s)))
                 .object();
    QCOMPARE(result.value(u"result"_s).toString(), u"error"_s);
    QVERIFY(result.value(u"reason"_s).toString().contains(u"network down"_s));

    // Malformed ZIP and conflicting duplicate depots are errors.
    QCOMPARE(probeResult(probeUpdateJson(settings, request, getWith("not a zip"))), u"error"_s);
    QByteArray duplicate = localZipEntry("1203621_1.manifest")
                           + localZipEntry("1203621_2.manifest");
    QCOMPARE(probeResult(probeUpdateJson(settings, request, getWith(duplicate))), u"error"_s);
    QByteArray garbage = localZipEntry("1203621_999.manifest") + "garbage";
    QCOMPARE(probeResult(probeUpdateJson(settings, request, getWith(garbage))), u"error"_s);

    // Same manifests are up to date, including when the remote has extra depots.
    const QByteArray same = probeManifestZip({"1203621_111.manifest",
                                              "2815512_222.manifest",
                                              "4951850_555.manifest",
                                              "999999_1.manifest"});
    QCOMPARE(probeResult(probeUpdateJson(settings, request, getWith(same))), u"up_to_date"_s);

    // No depot in common is not evidence of either outcome.
    const QByteArray disjoint = probeManifestZip({"999999_1.manifest"});
    QCOMPARE(probeResult(probeUpdateJson(settings, request, getWith(disjoint))), u"unknown"_s);

    // Missing relay configuration is an error before any HTTP request.
    PluginSettings noRelay = settings;
    noRelay.relayBaseUrl.clear();
    const int before = fetches;
    QCOMPARE(probeResult(probeUpdateJson(noRelay, request, getWith(same))), u"error"_s);
    QCOMPARE(fetches, before);
}

void PluginTests::manifestProbeMarkerFailures()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QDir root(temp.path());
    PluginSettings settings;
    settings.relayBaseUrl = u"https://relay.example"_s;
    int fetches = 0;
    const ManifestProbeGet get = [&](const QString&, int, const QMap<QString, QString>&, QString*) {
        ++fetches;
        return probeManifestZip({"1203621_111.manifest"});
    };

    // Missing marker: unknown, without contacting the network.
    QCOMPARE(probeResult(probeUpdateJson(settings, probeRequest(root), get)), u"unknown"_s);
    QCOMPARE(fetches, 0);

    writeFile(root, u".arachnel-steamidra"_s, "not json");
    QCOMPARE(probeResult(probeUpdateJson(settings, probeRequest(root), get)), u"unknown"_s);

    writeProbeMarker(root, QJsonObject{{u"1203621"_s, u"111"_s}}, u"999"_s);
    QCOMPARE(probeResult(probeUpdateJson(settings, probeRequest(root), get)), u"unknown"_s);

    writeProbeMarker(root, QJsonObject{{u"1203621"_s, u"not-a-number"_s}});
    QCOMPARE(probeResult(probeUpdateJson(settings, probeRequest(root), get)), u"unknown"_s);

    writeProbeMarker(root, QJsonObject{{u"not-a-depot"_s, u"111"_s}});
    QCOMPARE(probeResult(probeUpdateJson(settings, probeRequest(root), get)), u"unknown"_s);

    writeProbeMarker(root, QJsonObject{});
    QCOMPARE(probeResult(probeUpdateJson(settings, probeRequest(root), get)), u"unknown"_s);
    QCOMPARE(fetches, 0);

    // The request itself must be well formed.
    QCOMPARE(probeResult(probeUpdateJson(settings, "not json", get)), u"error"_s);
    QCOMPARE(probeResult(probeUpdateJson(
                             settings,
                             QJsonDocument(QJsonObject{{u"appId"_s, u"abc"_s},
                                                       {u"installPath"_s, root.path()}})
                                 .toJson(),
                             get)),
             u"error"_s);
    QCOMPARE(fetches, 0);
}

QTEST_GUILESS_MAIN(PluginTests)
#include "plugin_tests.moc"
