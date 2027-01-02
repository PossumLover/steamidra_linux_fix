#include "steamidra_plugin.h"
#include "install_files.h"

#include "catalog_sync.h"
#include "install_pipeline.h"
#include "manifest_probe.h"
#include "online_fix_embed.h"
#include "plugin_settings.h"
#include "steam_launch.h"

#include "install_analysis.h"
#include "install_kind.h"

#include <QDate>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutexLocker>
#include <QRegularExpression>
#include <QStandardPaths>

#if defined(Q_OS_WIN)
#  include <windows.h>
#endif

namespace steamidra {

namespace {

constexpr auto kSourceId = "steamidra";

QString steamExecutablePath()
{
#if defined(Q_OS_WIN)
    auto fromReg = [](HKEY hive, const wchar_t* subkey, const wchar_t* valueName) -> QString {
        HKEY key = nullptr;
        if (RegOpenKeyExW(hive, subkey, 0, KEY_READ, &key) != ERROR_SUCCESS)
            return {};
        wchar_t buf[512];
        DWORD size = sizeof(buf);
        DWORD type = 0;
        const LONG ok =
            RegQueryValueExW(key, valueName, nullptr, &type, reinterpret_cast<LPBYTE>(buf), &size);
        RegCloseKey(key);
        if (ok != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ))
            return {};
        QString path = QString::fromWCharArray(buf).trimmed();
        if (path.isEmpty())
            return {};
        path.replace(QLatin1Char('\\'), QLatin1Char('/'));
        const QFileInfo exe(path);
        if (exe.isFile())
            return exe.absoluteFilePath();
        const QFileInfo asDir(path + QStringLiteral("/steam.exe"));
        if (asDir.isFile())
            return asDir.absoluteFilePath();
        return {};
    };
    if (const QString p = fromReg(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamExe"); !p.isEmpty())
        return p;
    if (const QString p = fromReg(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath"); !p.isEmpty())
        return p;
    if (const QString p =
            fromReg(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath");
        !p.isEmpty())
        return p;
#endif
    return QStandardPaths::findExecutable(QStringLiteral("steam"));
}

} // namespace

SteamidraPlugin::SteamidraPlugin(QString rootPath)
    : SteamidraPlugin(std::move(rootPath), runInstallPipeline, {})
{
}

SteamidraPlugin::SteamidraPlugin(QString rootPath, InstallPipeline pipeline, QString settingsFilePath)
    : m_rootPath(std::move(rootPath)),
      m_installPipeline(std::move(pipeline)),
      m_settingsFilePath(std::move(settingsFilePath))
{
}

QString SteamidraPlugin::id() const
{
    return QString::fromLatin1(kSourceId);
}

QString SteamidraPlugin::name() const
{
    return QStringLiteral("Steam");
}

QString SteamidraPlugin::description() const
{
    return QStringLiteral("Steam direct download via Ryuu manifests");
}

QString SteamidraPlugin::version() const
{
    const QString manifest = m_rootPath + QStringLiteral("/plugin.json");
    QFile file(manifest);
    if (file.open(QIODevice::ReadOnly)) {
        const QJsonObject obj = QJsonDocument::fromJson(file.readAll()).object();
        const QString ver = obj.value(QStringLiteral("version")).toString().trimmed();
        if (!ver.isEmpty())
            return ver;
    }
    return QStringLiteral("0.6.22.15");
}

QStringList SteamidraPlugin::capabilities() const
{
    return {QStringLiteral("search"), QStringLiteral("install"), QStringLiteral("update"),
            QStringLiteral("launch"), QStringLiteral("owns_download")};
}

QString SteamidraPlugin::settingsPath() const
{
    if (!m_settingsFilePath.isEmpty())
        return m_settingsFilePath;
    const QString base = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    const QString dir = base + QStringLiteral("/plugins/steamidra");
    QDir().mkpath(dir);
    return dir + QStringLiteral("/settings.json");
}

QString SteamidraPlugin::catalogCachePath() const
{
    return QFileInfo(settingsPath()).absolutePath()
           + QStringLiteral("/games-manifest-catalog.json");
}

void SteamidraPlugin::resetCatalogCache()
{
    QMutexLocker lock(&m_catalogMutex);
    m_catalogLoaded = false;
    m_catalogLoadedAt = {};
    m_forceCatalogResync = true;
    m_catalog = QVector<arachnel::core::CatalogEntry>();
    // Keep the last good file available until the forced refresh commits.
}

void SteamidraPlugin::releaseCatalogMemory() const
{
    QMutexLocker lock(&m_catalogMutex);
    m_catalog = QVector<arachnel::core::CatalogEntry>();
    m_catalogLoaded = false;
    m_catalogLoadedAt = {};
}

QByteArray SteamidraPlugin::catalogJsonUtf8() const
{
    const QString localCache = catalogCachePath();
    bool forceResync = false;
    {
        QMutexLocker lock(&m_catalogMutex);
        forceResync = m_forceCatalogResync;
        m_forceCatalogResync = false;
        if (forceResync) {
            m_catalog.clear();
            m_catalog.squeeze();
            m_catalogLoaded = false;
            m_catalogLoadedAt = {};
        }
    }

    const PluginSettings settings = loadPluginSettings(settingsPath());
    const QString synced = syncManifestCatalog(settings, localCache, forceResync);
    QString path = synced;
    if (path.isEmpty() || !QFileInfo::exists(path))
        path = localCache;

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};

    // Drop the in-memory mirror after serving JSON so UI threads do not stall on
    // QVector<CatalogEntry> copies while a catalog worker is active.
    releaseCatalogMemory();
    return file.readAll();
}

QByteArray SteamidraPlugin::catalogSourceJson() const
{
    return catalogSourceDescriptorJson(loadPluginSettings(settingsPath()));
}

QByteArray SteamidraPlugin::probeUpdateJson(const QByteArray& requestJson) const
{
    return steamidra::probeUpdateJson(loadPluginSettings(settingsPath()), requestJson);
}

QVector<arachnel::core::CatalogEntry> SteamidraPlugin::catalog() const
{
    constexpr qint64 kMemoryTtlMs = 60 * 1000;
    {
        QMutexLocker lock(&m_catalogMutex);
        if (m_catalogLoaded && !m_catalog.isEmpty() && !m_forceCatalogResync
            && m_catalogLoadedAt.isValid()
            && m_catalogLoadedAt.msecsTo(QDateTime::currentDateTimeUtc()) < kMemoryTtlMs)
            return m_catalog;
    }

    const QString localCache = catalogCachePath();
    bool forceResync = false;
    {
        QMutexLocker lock(&m_catalogMutex);
        forceResync = m_forceCatalogResync;
        m_forceCatalogResync = false;
        if (forceResync) {
            m_catalog.clear();
            m_catalogLoaded = false;
            m_catalogLoadedAt = {};
        }
    }

    const PluginSettings settings = loadPluginSettings(settingsPath());
    const QString synced = syncManifestCatalog(settings, localCache, forceResync);
    QVector<arachnel::core::CatalogEntry> entries = loadCatalogEntriesFromFile(synced);
    if (entries.isEmpty())
        entries = loadCatalogEntriesFromFile(localCache);

    QMutexLocker lock(&m_catalogMutex);
    if (!entries.isEmpty()) {
        m_catalog = std::move(entries);
        m_catalogLoaded = true;
        m_catalogLoadedAt = QDateTime::currentDateTimeUtc();
    }
    return m_catalog;
}

QVector<arachnel::core::CatalogEntry> SteamidraPlugin::search(const QString& query) const
{
    const QString q = query.trimmed();
    if (q.isEmpty())
        return {};

    if (QRegularExpression(QStringLiteral("^\\d+$")).match(q).hasMatch()) {
        const auto cached = loadCatalogEntriesFromFile(catalogCachePath());
        for (const auto& entry : cached) {
            if (entry.steamAppId == q)
                return {entry};
        }
        const QJsonObject game = steamAppDetailsJson(q);
        if (!game.isEmpty())
            return {catalogEntryFromJson(game)};
        return {};
    }

    // Keep an implicitly shared snapshot even if another search releases the cache.
    const auto entries = catalog();
    QVector<arachnel::core::CatalogEntry> out;
    const QString ql = q.toLower();
    for (const auto& e : entries) {
        if (e.title.toLower().contains(ql) || e.steamAppId == q)
            out.append(e);
        if (out.size() >= 80)
            break;
    }
    releaseCatalogMemory();
    return out;
}

std::optional<arachnel::core::CatalogEntry> SteamidraPlugin::entryById(const QString& entryId) const
{
    std::optional<arachnel::core::CatalogEntry> entry;
    {
        QMutexLocker lock(&m_catalogMutex);
        for (const auto& e : m_catalog) {
            if (e.id == entryId) {
                entry = e;
                break;
            }
        }
    }
    // Search releases the in-memory catalog. Preserve its version, size and
    // upload date when opening a result, even if the store is offline.
    if (!entry) {
        const auto cached = loadCatalogEntriesFromFile(catalogCachePath());
        for (const auto& e : cached) {
            if (e.id == entryId || e.steamAppId == entryId) {
                entry = e;
                break;
            }
        }
    }
    if (!entry) {
        QString appId = entryId;
        if (appId.startsWith(QStringLiteral("steam-")))
            appId = appId.mid(6);
        if (appId.isEmpty())
            return std::nullopt;
        const QJsonObject game = steamAppDetailsJson(appId);
        if (game.isEmpty())
            return std::nullopt;
        entry = catalogEntryFromJson(game);
    }
    // List rows keep addons empty on purpose - fill from relay before Arachnel shows the picker.
    const PluginSettings settings = loadPluginSettings(settingsPath());
    enrichCatalogEntryWithRelayDlcs(*entry, settings);
    return entry;
}

arachnel::core::InstallResult SteamidraPlugin::installFromDownload(
    const arachnel::core::InstallContext& ctx) const
{
    (void)ctx;
    arachnel::core::InstallResult result;
    result.success = false;
    result.error = QStringLiteral("Use owns_download path (startOwnedDownload)");
    return result;
}

arachnel::core::InstallResult SteamidraPlugin::installAddonFromDownload(
    const arachnel::core::AddonInstallContext& ctx) const
{
    arachnel::core::InstallResult result;
    if (ctx.gameInstallPath.isEmpty() || !QDir(ctx.gameInstallPath).exists()) {
        result.error = QStringLiteral("Install the game first");
        return result;
    }
    if (ctx.downloadPath.isEmpty() || !QFileInfo::exists(ctx.downloadPath)) {
        result.error = QStringLiteral("Add-on files not found");
        return result;
    }
    QString err;
    if (!installAddonZip(ctx.downloadPath, ctx.gameInstallPath, &err)) {
        result.error = err;
        return result;
    }
    result.success = true;
    result.installPath = ctx.gameInstallPath;
    return result;
}

arachnel::core::InstallAnalysis SteamidraPlugin::analyzeDownload(
    const arachnel::core::InstallContext& ctx) const
{
    (void)ctx;
    return arachnel::core::makeInstallAnalysis(arachnel::core::InstallKind::BundledFix,
                                              QStringLiteral("steamidra-owned"), 0,
                                              QStringLiteral("Steam installs via owns_download only"),
                                              false);
}

arachnel::core::InstallAnalysis SteamidraPlugin::analyzeFileNames(const QStringList& fileNames) const
{
    (void)fileNames;
    return arachnel::core::makeInstallAnalysis(arachnel::core::InstallKind::BundledFix,
                                              QStringLiteral("steamidra-owned"), 50,
                                              QStringLiteral("SteaMidra does not install from torrents"),
                                              false);
}

namespace {

QDate versionDay(const QString& version)
{
    return QDate::fromString(version.left(10), Qt::ISODate);
}

bool isDateOnlyVersion(const QString& version)
{
    return version.size() <= 10 && versionDay(version).isValid();
}

bool hasNewCatalogVersion(const QString& local, const QString& remote)
{
    if (remote.isEmpty() || remote == local)
        return false;
    if (local.isEmpty())
        return true;
    // A changed buildId beats uploadDate. Two dates fall through.
    return !(isDateOnlyVersion(remote) && isDateOnlyVersion(local));
}

bool hasNewerUploadDate(const QString& local, const QString& remote)
{
    if (remote.isEmpty())
        return false;
    if (local.isEmpty())
        return true;

    const QDateTime remoteDt = QDateTime::fromString(remote, Qt::ISODate);
    const QDateTime localDt = QDateTime::fromString(local, Qt::ISODate);
    if (remoteDt.isValid() && localDt.isValid())
        return remoteDt > localDt;
    return remote > local;
}

bool hasNewerVersionDay(const QString& local, const QString& remote)
{
    if (local.isEmpty() || remote.isEmpty() || local == remote)
        return false;
    const QDate remoteDay = versionDay(remote);
    const QDate localDay = versionDay(local);
    return remoteDay.isValid() && localDay.isValid() && remoteDay > localDay;
}

} // namespace

std::optional<QString> SteamidraPlugin::detectUpdate(const arachnel::core::LibraryGame& local,
                                                     const arachnel::core::CatalogEntry& remote) const
{
    // Relays set version=public buildid when known. Ryuu's upload date can lag behind
    // real patches, so prefer buildId changes, then upload dates, then date-only versions.
    if (hasNewCatalogVersion(local.version, remote.version)
        || hasNewerUploadDate(local.uploadDate, remote.uploadDate)
        || hasNewerVersionDay(local.version, remote.version)) {
        return remote.version.isEmpty() ? remote.uploadDate.left(10) : remote.version;
    }
    return std::nullopt;
}

namespace {

using arachnel::core::GameLaunchOption;
using arachnel::core::LaunchInfo;

QString launchAppId(const arachnel::core::LibraryGame& local)
{
    QString appId = local.steamAppId.trimmed();
    if (appId.isEmpty() && local.id.startsWith(QStringLiteral("steam-")))
        appId = local.id.mid(6).trimmed();
    if (appId.isEmpty())
        appId = local.magnetUri.trimmed();
    if (appId.startsWith(QStringLiteral("steam://app/")))
        appId = appId.mid(QStringLiteral("steam://app/").size()).trimmed();

    static const QRegularExpression digits(QStringLiteral("\\A[0-9]+\\z"));
    return digits.match(appId).hasMatch() ? appId : QString();
}

QString launchMarkerPath(const QString& installPath)
{
    return installPath + QStringLiteral("/.arachnel-steamidra");
}

QJsonObject readLaunchMarker(QFile& marker)
{
    if (!safeInstallFile(QFileInfo(marker)) || !marker.open(QIODevice::ReadOnly))
        return {};
    const QJsonObject payload = QJsonDocument::fromJson(marker.readAll()).object();
    marker.close();
    return payload;
}

void writeLaunchMarker(QFile& marker, const QJsonObject& payload)
{
    saveInstallMarker(marker.fileName(), payload);
}

LaunchInfo executableLaunch(const QString& path, const QString& workingDirectory,
                            const QStringList& arguments)
{
    LaunchInfo info;
    info.executable = path;
    info.workingDirectory = QFileInfo(workingDirectory).isDir() ? workingDirectory
                                                                : QFileInfo(path).absolutePath();
    info.arguments = arguments;
    return info;
}

std::optional<LaunchInfo> selectedOptionLaunch(const QVector<GameLaunchOption>& options,
                                              const QString& selectedId)
{
    for (const auto& opt : options) {
        if (opt.id == selectedId && QFileInfo(opt.executable).isFile())
            return executableLaunch(opt.executable, opt.workingDirectory, opt.arguments);
    }
    return std::nullopt;
}

QStringList markerArguments(const QJsonArray& args)
{
    QStringList arguments;
    for (const QJsonValue& value : args) {
        const QString arg = value.toString().trimmed();
        if (!arg.isEmpty())
            arguments.append(arg);
    }
    return arguments;
}

std::optional<LaunchInfo> markerLaunch(const QString& markerPath, bool steamSourceOnly)
{
    QFile marker(markerPath);
    const QJsonObject launch = readLaunchMarker(marker).value(QStringLiteral("launch")).toObject();
    if (launch.value(QStringLiteral("type")).toString() != QStringLiteral("exe"))
        return std::nullopt;
    if (steamSourceOnly && launch.value(QStringLiteral("source")).toString() != QStringLiteral("steam"))
        return std::nullopt;

    const QString path = launch.value(QStringLiteral("path")).toString();
    const QFileInfo executable(path);
    if (executable.fileName().compare(QStringLiteral("cmd.exe"), Qt::CaseInsensitive) == 0
        || !executable.isFile() || !insideInstall(QFileInfo(markerPath).absolutePath(), path))
        return std::nullopt;

    const QString work = launch.value(QStringLiteral("workingDirectory")).toString();
    return executableLaunch(path, insideInstall(QFileInfo(markerPath).absolutePath(), work) ? work : QString(),
                            markerArguments(launch.value(QStringLiteral("arguments")).toArray()));
}

void cacheResolvedLaunch(const QString& markerPath, const ResolvedLaunchExe& resolved,
                         const QString& appId)
{
    QFile marker(markerPath);
    QJsonObject payload = readLaunchMarker(marker);
    QJsonObject launch;
    launch.insert(QStringLiteral("type"), QStringLiteral("exe"));
    launch.insert(QStringLiteral("path"), resolved.path);
    if (!resolved.workingDirectory.isEmpty())
        launch.insert(QStringLiteral("workingDirectory"), resolved.workingDirectory);
    if (!resolved.arguments.isEmpty())
        launch.insert(QStringLiteral("arguments"), QJsonArray::fromStringList(resolved.arguments));
    launch.insert(QStringLiteral("source"), resolved.source);
    payload.insert(QStringLiteral("launch"), launch);
    if (!appId.isEmpty())
        payload.insert(QStringLiteral("appid"), appId);
    writeLaunchMarker(marker, payload);
}

LaunchInfo steamFallbackLaunch(const QString& installPath, const QString& appId)
{
    LaunchInfo info;
    info.workingDirectory = installPath;
    if (appId.isEmpty())
        return info;

    const QString steamExe = steamExecutablePath();
    if (!steamExe.isEmpty()) {
        info.executable = steamExe;
        info.workingDirectory = QFileInfo(steamExe).absolutePath();
    } else {
        info.executable = QStringLiteral("steam");
    }
    info.arguments = {QStringLiteral("steam://rungameid/%1").arg(appId)};
    return info;
}

GameLaunchOption parseLaunchOption(const QJsonObject& obj)
{
    GameLaunchOption opt;
    opt.id = obj.value(QStringLiteral("id")).toString();
    opt.title = obj.value(QStringLiteral("title")).toString();
    opt.executable = obj.value(QStringLiteral("path")).toString();
    if (opt.executable.isEmpty())
        opt.executable = obj.value(QStringLiteral("executable")).toString();
    opt.workingDirectory = obj.value(QStringLiteral("workingDirectory")).toString();
    opt.arguments = markerArguments(obj.value(QStringLiteral("arguments")).toArray());
    opt.type = obj.value(QStringLiteral("type")).toString();
    opt.isDefault = obj.value(QStringLiteral("isDefault")).toBool(false);
    return opt;
}

QVector<GameLaunchOption> cachedLaunchOptions(const QString& markerPath)
{
    QFile marker(markerPath);
    const QJsonArray options = readLaunchMarker(marker).value(QStringLiteral("launchOptions")).toArray();
    QVector<GameLaunchOption> out;
    for (const auto& value : options) {
        if (!value.isObject())
            continue;
        auto opt = parseLaunchOption(value.toObject());
        const auto root = QFileInfo(markerPath).absolutePath();
        if (!insideInstall(root, opt.workingDirectory))
            opt.workingDirectory.clear();
        if (QFileInfo(opt.executable).isFile() && insideInstall(root, opt.executable))
            out.append(opt);
    }
    return out;
}

void cacheLaunchOptions(const QString& markerPath, const QVector<GameLaunchOption>& options)
{
    QFile marker(markerPath);
    QJsonObject payload = readLaunchMarker(marker);
    QJsonArray optionsArray;
    for (const auto& opt : options) {
        QJsonObject row;
        row.insert(QStringLiteral("id"), opt.id);
        row.insert(QStringLiteral("title"), opt.title);
        row.insert(QStringLiteral("path"), opt.executable);
        row.insert(QStringLiteral("workingDirectory"), opt.workingDirectory);
        row.insert(QStringLiteral("arguments"), QJsonArray::fromStringList(opt.arguments));
        row.insert(QStringLiteral("type"), opt.type);
        row.insert(QStringLiteral("isDefault"), opt.isDefault);
        optionsArray.append(row);
    }
    payload.insert(QStringLiteral("launchOptions"), optionsArray);
    writeLaunchMarker(marker, payload);
}

} // namespace

arachnel::core::LaunchInfo SteamidraPlugin::launchInfo(const arachnel::core::LibraryGame& local) const
{
    const QString appId = launchAppId(local);
    repairOnlineFixBeforeLaunch(local.installPath, appId, m_rootPath);

    if (!local.selectedLaunchOptionId.isEmpty()) {
        if (const auto selected = selectedOptionLaunch(launchOptions(local), local.selectedLaunchOptionId))
            return *selected;
    }

    const QString markerPath = launchMarkerPath(local.installPath);
    // Cached Steam config.launch from install/embed - skip network.
    if (const auto cached = markerLaunch(markerPath, true))
        return *cached;

    QFile marker(markerPath);
    const auto os = readLaunchMarker(marker).value(QStringLiteral("depotOs")).toString();
    const ResolvedLaunchExe resolved = resolveInstallLaunch(local.installPath, appId, os);
    if (!resolved.path.isEmpty()) {
        auto info = executableLaunch(resolved.path, resolved.workingDirectory, resolved.arguments);
        // Refresh marker so later launches skip the steamcmd round-trip.
        cacheResolvedLaunch(markerPath, resolved, appId);
        return info;
    }

    // Legacy heuristic markers (may still be wrong; last resort before steam://).
    if (const auto legacy = markerLaunch(markerPath, false))
        return *legacy;

    return steamFallbackLaunch(local.installPath, appId);
}

QVector<arachnel::core::GameLaunchOption> SteamidraPlugin::launchOptions(
    const arachnel::core::LibraryGame& local) const
{
    if (local.installPath.isEmpty() || !QDir(local.installPath).exists())
        return {};

    const QString markerPath = launchMarkerPath(local.installPath);
    auto out = cachedLaunchOptions(markerPath);
    if (!out.isEmpty())
        return out;

    QFile marker(markerPath);
    const auto os = readLaunchMarker(marker).value(QStringLiteral("depotOs")).toString();
    const auto steamOpts = collectLaunchOptions(local.installPath, launchAppId(local), os);
    for (const auto& opt : steamOpts) {
        out.append(GameLaunchOption{.id = opt.id,
                                    .title = opt.title,
                                    .executable = opt.path,
                                    .workingDirectory = opt.workingDirectory,
                                    .arguments = opt.arguments,
                                    .type = opt.type,
                                    .isDefault = opt.isDefault});
    }
    // Persist discovered options into marker for instant future lookups.
    if (!out.isEmpty())
        cacheLaunchOptions(markerPath, out);
    return out;
}

namespace {

QString ownedDownloadAppId(const QString& magnetUri, const QString& entryId)
{
    QString appId = magnetUri.trimmed();
    if (appId.startsWith(QStringLiteral("steam://app/")))
        appId = appId.mid(QStringLiteral("steam://app/").size()).trimmed();
    if (appId.startsWith(QStringLiteral("steam-")))
        appId = appId.mid(6).trimmed();
    if (appId.isEmpty() && entryId.startsWith(QStringLiteral("steam-")))
        appId = entryId.mid(6).trimmed();
    return appId;
}

QString ownedDownloadAppIdError(const QString& appId)
{
    if (appId.isEmpty())
        return QStringLiteral("Missing Steam App ID");
    bool appOk = false;
    const qulonglong appNum = appId.toULongLong(&appOk);
    if (!appOk || appNum == 0 || appNum > 0xffffffffu)
        return QStringLiteral("Steam App ID is not a valid number");
    return {};
}

arachnel::core::InstallResult ownedDownloadResult(const InstallPipelineResult& pipe,
                                                  const QString& targetPath, bool wasCancelled)
{
    arachnel::core::InstallResult result;
    if (wasCancelled) {
        result.error = QStringLiteral("Cancelled");
        return result;
    }
    if (!pipe.ok) {
        result.error = pipe.error.isEmpty() ? QStringLiteral("Install failed") : pipe.error;
        return result;
    }
    result.success = true;
    result.installPath = pipe.installPath.isEmpty() ? targetPath : pipe.installPath;
    if (result.installPath.isEmpty()) {
        result.success = false;
        result.error = QStringLiteral("Install path is empty");
    }
    return result;
}

} // namespace

arachnel::core::InstallResult SteamidraPlugin::startOwnedDownload(
    const arachnel::core::InstallContext& ctx,
    const std::function<void(const arachnel::core::OwnedDownloadProgress&)>& onProgress) const
{
    arachnel::core::InstallResult result;

    // Copy host fields up front. selectedAddonIds is only non-empty when the
    // user picked a Steam DLC (Valheim steam-1620250). A bad QString in that
    // list used to be walked later, inside depotkit, as a C string.
    const QString jobId = ctx.jobId;
    const QString entryId = ctx.entryId;
    const QString title = ctx.title;
    const QString installMode = ctx.installMode;
    QString targetPath = ctx.targetPath.trimmed();
    targetPath.replace(QLatin1Char('\\'), QLatin1Char('/'));
    const QString appId = ownedDownloadAppId(ctx.magnetUri, entryId);
    QStringList selectedAddonIds;
    selectedAddonIds.reserve(ctx.selectedAddonIds.size());
    for (const QString& rawId : ctx.selectedAddonIds) {
        const QString id = rawId.trimmed();
        if (!id.isEmpty())
            selectedAddonIds.append(id);
    }

    qInfo().noquote() << "[steamidra] owns-download start" << entryId << "app" << appId
                      << "addons" << selectedAddonIds.join(QLatin1Char(','))
                      << "target" << targetPath;

    result.error = ownedDownloadAppIdError(appId);
    if (!result.error.isEmpty())
        return result;

    {
        QMutexLocker lock(&m_cancelMutex);
        m_cancelledJobs.remove(jobId);
    }

    auto cancelled = [this, jobId]() {
        QMutexLocker lock(&m_cancelMutex);
        return m_cancelledJobs.contains(jobId);
    };
    auto beginCleanup = [this, jobId]() {
        QMutexLocker lock(&m_cancelMutex);
        if (m_cancelledJobs.contains(jobId))
            return false;
        m_cleanupJobs.insert(jobId);
        return true;
    };

    if (onProgress) {
        arachnel::core::OwnedDownloadProgress p;
        p.percent = 0;
        p.status = QStringLiteral("downloading");
        p.detail = QStringLiteral("Downloading from Steam CDN...");
        onProgress(p);
    }

    depotkit_control* ctrl = depotkit_control_create();
    if (!ctrl) {
        result.error = QStringLiteral("depotkit_control_create failed");
        return result;
    }
    {
        QMutexLocker lock(&m_downloadCtrlMutex);
        m_downloadControls.insert(jobId, ctrl);
    }

    const PluginSettings settings = loadPluginSettings(settingsPath());
    const bool forceUpdate =
        installMode.compare(QStringLiteral("update"), Qt::CaseInsensitive) == 0
        || installMode.compare(QStringLiteral("force"), Qt::CaseInsensitive) == 0;
    const InstallPipelineResult pipe =
        m_installPipeline(m_rootPath, appId, title, targetPath, settings, forceUpdate,
                          selectedAddonIds, onProgress, cancelled, ctrl, beginCleanup);

    {
        QMutexLocker lock(&m_downloadCtrlMutex);
        m_downloadControls.remove(jobId);
    }
    depotkit_control_destroy(ctrl);

    bool wasCancelled;
    {
        QMutexLocker lock(&m_cancelMutex);
        wasCancelled = m_cancelledJobs.remove(jobId);
        m_cleanupJobs.remove(jobId);
    }
    return ownedDownloadResult(pipe, targetPath, wasCancelled);
}

void SteamidraPlugin::cancelOwnedDownload(const QString& jobId) const
{
    QMutexLocker lock(&m_cancelMutex);
    // Once cleanup can change the install, let the job report its actual result.
    if (m_cleanupJobs.contains(jobId))
        return;
    m_cancelledJobs.insert(jobId);
    QMutexLocker ctrlLock(&m_downloadCtrlMutex);
    if (depotkit_control* ctrl = m_downloadControls.value(jobId, nullptr))
        depotkit_cancel(ctrl);
}

void SteamidraPlugin::setOwnedDownloadPaused(const QString& jobId, bool paused) const
{
    QMutexLocker lock(&m_downloadCtrlMutex);
    depotkit_control* ctrl = m_downloadControls.value(jobId, nullptr);
    if (!ctrl)
        return;
    if (paused)
        depotkit_pause(ctrl);
    else
        depotkit_resume(ctrl);
}

bool SteamidraPlugin::applySelectedDlc(const arachnel::core::LibraryGame& local,
                                       const QStringList& enabledAddonIds) const
{
    QString appId = local.steamAppId;
    if (appId.isEmpty() && local.id.startsWith(QStringLiteral("steam-")))
        appId = local.id.mid(6);
    if (appId.isEmpty() || local.installPath.isEmpty())
        return false;
    return applyDlcUnlocks(local.installPath, appId, enabledAddonIds);
}

} // namespace steamidra
