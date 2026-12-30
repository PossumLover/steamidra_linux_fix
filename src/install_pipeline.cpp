#include "install_pipeline_internal.h"
#include "install_files.h"
#include "download_workers.h"

#include "online_fix_embed.h"
#include "steam_launch_internal.h"
#include "zip_local.h"

#include <depotkit.h>

#include <QCryptographicHash>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QHash>
#include <QMap>
#include <QMutex>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QSharedPointer>
#include <QStandardPaths>
#include <QTemporaryDir>

#include <algorithm>
#include <climits>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#if defined(Q_OS_WIN)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#elif defined(Q_OS_UNIX)
#  include <cerrno>
#  include <sys/stat.h>
#endif

namespace steamidra {
namespace {

void emitProgress(const std::function<void(const arachnel::core::OwnedDownloadProgress&)>& cb, int pct,
                  const QString& detail, const QString& status = QStringLiteral("downloading"),
                  qint64 downloaded = 0, qint64 total = 0, int bps = 0)
{
    if (!cb)
        return;
    arachnel::core::OwnedDownloadProgress p;
    p.percent = pct;
    p.detail = detail;
    p.status = status;
    p.bytesDownloaded = downloaded;
    p.totalBytes = total;
    p.downloadRateBps = bps;
    cb(p);
}

bool steamLooksValid(const QString& path)
{
    return QFileInfo::exists(path + QStringLiteral("/steam.exe"))
           || QFileInfo::exists(path + QStringLiteral("/steam.sh"))
           || QDir(path + QStringLiteral("/steamapps")).exists();
}

bool extractZipToDir(const QString& zipPath, const QString& destDir)
{
    QProcess p;
#if defined(Q_OS_WIN)
    p.start(QStringLiteral("tar"),
            {QStringLiteral("-xf"), zipPath, QStringLiteral("-C"), destDir});
#else
    p.start(QStringLiteral("unzip"), {QStringLiteral("-oq"), zipPath, QStringLiteral("-d"), destDir});
#endif
    return p.waitForFinished(600000) && p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0;
}

LuaParsed parseLua(const QString& text)
{
    LuaParsed out;
    static const QRegularExpression addRe(
        QStringLiteral(
            R"(addappid\(\s*(\d+)\s*(?:,\s*(\d+)\s*)?(?:,\s*["']([0-9a-fA-F]{64})["']\s*)?\))"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression manRe(
        QStringLiteral(R"(setManifestid\(\s*(\d+)\s*,\s*["']?(\d+)["']?\s*(?:,|\)))"),
        QRegularExpression::CaseInsensitiveOption);

    // Ryuu / Hubcap often leave stale setManifestid lines commented with `--`.
    // Matching those pins an old build (e.g. Meccha 3.0.0 vs 3.3.0).
    const QStringList lines = text.split(QLatin1Char('\n'));
    for (QString line : lines) {
        const int comment = line.indexOf(QStringLiteral("--"));
        if (comment >= 0)
            line = line.left(comment);
        line = line.trimmed();
        if (line.isEmpty())
            continue;

        auto it = addRe.globalMatch(line);
        while (it.hasNext()) {
            const QRegularExpressionMatch m = it.next();
            const QString depotId = m.captured(1);
            const QString key = m.captured(3).toLower();
            if (!key.isEmpty())
                out.depots.insert(depotId, key);
        }
        auto it2 = manRe.globalMatch(line);
        while (it2.hasNext()) {
            const QRegularExpressionMatch m = it2.next();
            out.manifests.insert(m.captured(1), m.captured(2));
        }
    }
    return out;
}

bool isHex64(const QString& key)
{
    if (key.size() != 64)
        return false;
    for (const QChar c : key) {
        const ushort u = c.unicode();
        if (!((u >= '0' && u <= '9') || (u >= 'a' && u <= 'f') || (u >= 'A' && u <= 'F')))
            return false;
    }
    return true;
}

bool isDepotKeyRejection(const QString& detail)
{
    static const QStringList needles{
        QStringLiteral("EVP decrypt failed"),
        QStringLiteral("BCryptDecrypt failed"),
        QStringLiteral("unknown chunk compression"),
        QStringLiteral("chunk adler mismatch"),
        QStringLiteral("chunk uncompressed size mismatch"),
    };
    for (const QString& needle : needles) {
        if (detail.contains(needle, Qt::CaseInsensitive))
            return true;
    }
    return false;
}

QString depotKeysCachePath(const PluginSettings& settings)
{
    if (settings.settingsPath.isEmpty())
        return {};
    return QFileInfo(settings.settingsPath).absolutePath()
           + QStringLiteral("/depotkeys-cache.json");
}

QByteArray readFreshDepotKeyCache(const PluginSettings& settings)
{
    const QString path = depotKeysCachePath(settings);
    if (path.isEmpty())
        return {};
    const QFileInfo info(path);
    if (!info.isFile())
        return {};
    const QDateTime modified = info.lastModified();
    if (!modified.isValid() || modified.secsTo(QDateTime::currentDateTimeUtc()) > 24 * 3600)
        return {};
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return file.readAll();
}

void writeDepotKeyCache(const PluginSettings& settings, const QByteArray& raw)
{
    const QString path = depotKeysCachePath(settings);
    if (path.isEmpty() || raw.isEmpty())
        return;
    QJsonParseError error{};
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &error);
    if (error.error != QJsonParseError::NoError || !doc.isObject())
        return;
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile file(path);
    if (file.open(QIODevice::WriteOnly) && file.write(raw) == raw.size())
        file.commit();
}

QHash<QString, QString> depotKeyOverridesFromJson(const QByteArray& raw,
                                                  const QMap<QString, QString>& depots)
{
    QHash<QString, QString> overrides;
    if (raw.isEmpty() || depots.isEmpty())
        return overrides;
    QJsonParseError error{};
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &error);
    if (error.error != QJsonParseError::NoError || !doc.isObject())
        return overrides;
    const QJsonObject object = doc.object();
    for (auto it = depots.cbegin(); it != depots.cend(); ++it) {
        const QJsonValue value = object.value(it.key());
        if (!value.isString())
            continue;
        const QString key = value.toString().trimmed().toLower();
        if (!isHex64(key) || key == it.value().toLower())
            continue;
        overrides.insert(it.key(), key);
    }
    return overrides;
}

QString learnedDepotKeyOverridesPath(const PluginSettings& settings)
{
    if (settings.settingsPath.isEmpty())
        return {};
    return QFileInfo(settings.settingsPath).absolutePath()
           + QStringLiteral("/depotkey-overrides.json");
}

QHash<QString, QString> learnedDepotKeyOverrides(const PluginSettings& settings,
                                                 const QMap<QString, QString>& depots)
{
    const QString path = learnedDepotKeyOverridesPath(settings);
    if (path.isEmpty())
        return {};
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return depotKeyOverridesFromJson(file.readAll(), depots);
}

void rememberDepotKeyOverrides(const PluginSettings& settings,
                               const QHash<QString, QString>& overrides)
{
    const QString path = learnedDepotKeyOverridesPath(settings);
    if (path.isEmpty() || overrides.isEmpty())
        return;
    QJsonObject object;
    {
        QFile existing(path);
        if (existing.open(QIODevice::ReadOnly)) {
            const QJsonDocument doc = QJsonDocument::fromJson(existing.readAll());
            if (doc.isObject())
                object = doc.object();
        }
    }
    for (auto it = overrides.cbegin(); it != overrides.cend(); ++it)
        object.insert(it.key(), it.value());
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile file(path);
    if (file.open(QIODevice::WriteOnly)
        && file.write(QJsonDocument(object).toJson(QJsonDocument::Indented)) > 0)
        file.commit();
}

QHash<QString, QString> fetchDepotKeyOverrides(const PluginSettings& settings,
                                               const QMap<QString, QString>& depots,
                                               const SteamInfoGet& get)
{
    const QString url = settings.depotKeysUrl.trimmed();
    if (url.isEmpty() || depots.isEmpty())
        return {};
    QByteArray raw = readFreshDepotKeyCache(settings);
    if (raw.isEmpty()) {
        QString error;
        raw = get(url, 120000, {}, &error);
        if (!raw.isEmpty())
            writeDepotKeyCache(settings, raw);
        else {
            // A failed refresh can still use an older copy if one is on disk.
            const QString path = depotKeysCachePath(settings);
            if (!path.isEmpty()) {
                QFile file(path);
                if (file.open(QIODevice::ReadOnly))
                    raw = file.readAll();
            }
        }
    }
    return depotKeyOverridesFromJson(raw, depots);
}

int applyDepotKeyOverrides(LuaParsed& parsed, QString& lua,
                           const QHash<QString, QString>& overrides)
{
    int changed = 0;
    for (auto it = overrides.cbegin(); it != overrides.cend(); ++it) {
        auto depot = parsed.depots.find(it.key());
        if (depot == parsed.depots.end() || depot.value().compare(it.value(), Qt::CaseInsensitive) == 0)
            continue;
        depot.value() = it.value().toLower();
        const QRegularExpression lineRe(
            QStringLiteral("(addappid\\(\\s*%1\\s*,\\s*\\d+\\s*,\\s*[\"'])[0-9a-fA-F]{64}"
                           "([\"']\\s*\\))")
                .arg(QRegularExpression::escape(it.key())));
        lua.replace(lineRe, QStringLiteral("\\1%1\\2").arg(depot.value()));
        ++changed;
        qInfo().noquote() << "[steamidra] depot" << it.key()
                          << "key replaced from fallback key store";
    }
    return changed;
}

/** Extract .lua / .manifest from a ZIP in memory (no zip on disk, Defender MalUri).
 *  Handles store (method 0); deflated entries are skipped (Ryuu packs store). */
bool extractRelayZipMemory(const QByteArray& raw, const QString& staging, QString* luaOut)
{
    if (raw.size() < 30 || raw.isEmpty())
        return false;
    QDir().mkpath(staging);
    bool wrote = false;
    size_t pos = 0;
    const auto* bytes = reinterpret_cast<const uint8_t*>(raw.constData());
    const size_t n = static_cast<size_t>(raw.size());
    while (pos < n) {
        ZipLocalView entry;
        if (!readZipLocal(bytes, n, pos, &entry))
            break;
        if (entry.nextPos <= pos)
            break;
        const int nameLen = entry.nameLen > static_cast<size_t>(INT_MAX)
                                ? 0
                                : static_cast<int>(entry.nameLen);
        const QString name = nameLen > 0
                                 ? QString::fromUtf8(raw.constData() + static_cast<qsizetype>(entry.nameOff),
                                                     nameLen)
                                 : QString();
        const QString base = QFileInfo(name).fileName().toLower();
        pos = entry.nextPos;
        if (entry.method != 0 || entry.compSize != entry.uncompSize)
            continue; // only stored entries
        if (!base.endsWith(QStringLiteral(".lua")) && !base.endsWith(QStringLiteral(".manifest")))
            continue;
        if (entry.compSize > static_cast<uint32_t>(INT_MAX))
            continue;
        const QByteArray data = raw.mid(static_cast<qsizetype>(entry.dataOff),
                                        static_cast<qsizetype>(entry.compSize));
        if (base.endsWith(QStringLiteral(".lua")) && luaOut && luaOut->isEmpty())
            *luaOut = QString::fromUtf8(data);
        const QString outName = QFileInfo(name).fileName();
        if (outName.isEmpty() || outName == QLatin1String(".") || outName == QLatin1String(".."))
            continue;
        if (base.endsWith(QStringLiteral(".manifest")) || base.endsWith(QStringLiteral(".lua"))) {
            QFile out(staging + QLatin1Char('/') + outName);
            if (out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                out.write(data);
                wrote = true;
            }
        }
    }
    return wrote || (luaOut && !luaOut->isEmpty());
}

QString extractLuaFromBytes(const QByteArray& raw, const QString& staging)
{
    QDir().mkpath(staging);
    if (raw.size() >= 2 && raw[0] == 'P' && raw[1] == 'K') {
        QString luaText;
        if (extractRelayZipMemory(raw, staging, &luaText))
            return luaText;
        return {};
    }
    const QString text = QString::fromUtf8(raw);
    if (text.toLower().contains(QStringLiteral("addappid")))
        return text;
    return {};
}

QString fetchLua(const QString& appid, const PluginSettings& settings, const QString& staging,
                 const std::function<void(const arachnel::core::OwnedDownloadProgress&)>& onProgress,
                 const SteamInfoGet& get)
{
    const QString relay = settings.relayBaseUrl.trimmed();
    if (relay.isEmpty())
        throw std::runtime_error("relayBaseUrl is empty");
    QMap<QString, QString> headers{{QStringLiteral("Accept"), QStringLiteral("*/*")}};
    if (!settings.relayClientToken.isEmpty())
        headers.insert(QStringLiteral("X-Arachnel-Token"), settings.relayClientToken);

    QStringList errors;
    QString luaText;

    emitProgress(onProgress, 0, QStringLiteral("Relay (lua)…"));
    {
        QString err;
        const QByteArray raw =
            get(QStringLiteral("%1/v1/download/%2?file_type=lua").arg(relay, appid), 120000,
                headers, &err);
        if (raw.isEmpty()) {
            errors.append(QStringLiteral("relay lua: %1").arg(err));
        } else {
            const QString text = QString::fromUtf8(raw);
            if (!text.toLower().contains(QStringLiteral("addappid"))) {
                errors.append(QStringLiteral("relay lua: invalid"));
            } else {
                luaText = text;
                QFile f(staging + QLatin1Char('/') + appid + QStringLiteral(".lua"));
                if (f.open(QIODevice::WriteOnly | QIODevice::Truncate))
                    f.write(text.toUtf8());
            }
        }
    }

    // Anonymous Steam CDN 401s without a local -manifestfile. Always pull the
    // relay zip (in memory — writing it triggers Defender MalUri) for *.manifest.
    emitProgress(onProgress, 0, QStringLiteral("Relay (manifest)…"));
    {
        QString err;
        const QByteArray raw =
            get(QStringLiteral("%1/v1/download/%2?file_type=manifest").arg(relay, appid),
                120000, headers, &err);
        if (raw.isEmpty()) {
            errors.append(QStringLiteral("relay manifest: %1").arg(err));
        } else {
            QString zipLua;
            if (!extractRelayZipMemory(raw, staging, &zipLua)) {
                errors.append(QStringLiteral("relay zip: extract failed"));
            } else if (luaText.isEmpty() && !zipLua.isEmpty()) {
                luaText = zipLua;
            }
        }
    }

    if (!luaText.isEmpty()) {
        const LuaParsed probe = parseLua(luaText);
        const bool hasMf =
            !QDir(staging).entryList({QStringLiteral("*.manifest")}, QDir::Files).isEmpty();
        if (hasMf || !probe.depots.isEmpty() || !probe.manifests.isEmpty())
            return luaText;
        errors.append(QStringLiteral(
            "no depot manifests yet (provider listed the game but CDN package is empty)"));
    }

    throw std::runtime_error(
        QStringLiteral("Cannot install app %1 yet: %2")
            .arg(appid, errors.join(QStringLiteral("; ")))
            .toStdString());
}

void adoptStagingManifests(const QString& staging, LuaParsed& parsed)
{
    for (const QString& name : QDir(staging).entryList({QStringLiteral("*.manifest")}, QDir::Files)) {
        const QString stem = QFileInfo(name).completeBaseName();
        const int us = stem.indexOf(QLatin1Char('_'));
        if (us <= 0)
            continue;
        const QString depotId = stem.left(us);
        const QString mid = stem.mid(us + 1);
        bool ok1 = false, ok2 = false;
        depotId.toLongLong(&ok1);
        mid.toLongLong(&ok2);
        if (!ok1 || !ok2)
            continue;
        // Staging *.manifest bytes are authoritative for anonymous -manifestfile downloads.
        // Lua setManifestid is often stale vs the zip (and useless without the file).
        parsed.manifests.insert(depotId, mid);
    }
}

QHash<QString, QString> readDepotMetadata(const QString& appid, LuaParsed& parsed,
                                         const SteamInfoGet& get)
{
    QHash<QString, QString> depotToDlc;
    QString err;
    const QByteArray raw = get(
        QStringLiteral("https://api.steamcmd.net/v1/info/%1").arg(appid), 45000, {}, &err);
    if (raw.isEmpty())
        return depotToDlc;

    const QJsonObject root = QJsonDocument::fromJson(raw).object();
    const QJsonObject app = root.value(QStringLiteral("data")).toObject().value(appid).toObject();
    const QJsonObject depots = app.value(QStringLiteral("depots")).toObject();
    for (auto it = depots.begin(); it != depots.end(); ++it) {
        if (it.key().isEmpty() || !it.key().at(0).isDigit() || !it.value().isObject())
            continue;
        const QJsonObject depot = it.value().toObject();
        const QString oslist = depot.value(QStringLiteral("config")).toObject()
                                   .value(QStringLiteral("oslist")).toString().trimmed().toLower();
        if (!oslist.isEmpty())
            parsed.depotOsList.insert(it.key(), oslist);
        const QString dlcId = depot.value(QStringLiteral("dlcappid")).toVariant().toString().trimmed();
        if (!dlcId.isEmpty() && dlcId != QStringLiteral("0"))
            depotToDlc.insert(it.key(), dlcId);
    }
    return depotToDlc;
}

bool keepPrimaryDepot(const QString& depotId, const QString& appid,
                      const QHash<QString, QString>& depotToDlc, const QSet<QString>& selectedDlc)
{
    const QString dlcId = depotToDlc.value(depotId);
    if (!dlcId.isEmpty())
        return selectedDlc.contains(dlcId);

    // Without a steamcmd mapping, use the base game's ID band: far depots can be DLC
    // (Isaac 3353471). An explicit selection can also match an unmapped depot by ID.
    bool okApp = false;
    bool okDepot = false;
    const qint64 app = appid.toLongLong(&okApp);
    const qint64 depot = depotId.toLongLong(&okDepot);
    if (!okApp || !okDepot)
        return selectedDlc.isEmpty() || selectedDlc.contains(depotId);
    return (depot >= app && depot < app + 100) || selectedDlc.contains(depotId);
}

} // namespace

void filterPrimaryDepots(const QString& appid, LuaParsed& parsed, bool includeAllDlc,
                         const QSet<QString>& selectedDlcAppIds, const SteamInfoGet& get)
{
    QMap<QString, QString> depots = parsed.depots;
    // App unlock key is not a content depot - downloading it needs no local manifest and fails.
    depots.remove(appid);
    const auto depotToDlc = readDepotMetadata(appid, parsed, get);
    parsed.manifests.remove(appid);
    if (!includeAllDlc) {
        const auto dropDepot = [&](const QMap<QString, QString>::iterator& it) {
            return !keepPrimaryDepot(it.key(), appid, depotToDlc, selectedDlcAppIds);
        };
        depots.removeIf(dropDepot);
        parsed.manifests.removeIf(dropDepot);
    }

    if (depots.isEmpty()) {
        for (auto it = parsed.manifests.begin(); it != parsed.manifests.end(); ++it)
            depots.insert(it.key(), QString());
    }
    parsed.depots = depots;
}

namespace {

QSet<QString> selectedDlcAppIds(const QStringList& selectedAddonIds)
{
    QSet<QString> out;
    for (QString id : selectedAddonIds) {
        id = id.trimmed();
        if (id.startsWith(QStringLiteral("steam-")))
            id = id.mid(6);
        bool ok = false;
        id.toLongLong(&ok);
        if (ok && !id.isEmpty())
            out.insert(id);
    }
    return out;
}

void ensureInjectBestEffort(const QString& steam, const QString& pluginRoot)
{
    if (steam.isEmpty() || !QDir(steam).exists())
        return;
    QDir().mkpath(steam + QStringLiteral("/config/stplug-in"));
#if !defined(Q_OS_WIN)
    const QStringList sls = {
        pluginRoot + QStringLiteral("/third_party/SLSsteam"),
        pluginRoot + QStringLiteral("/third_party/linux/SLSsteam"),
    };
    for (const QString& root : sls) {
        const QString so = root + QStringLiteral("/SLSsteam.so");
        if (QFileInfo::exists(so)) {
            QDir().mkpath(steam + QStringLiteral("/config"));
            QFile::copy(so, steam + QStringLiteral("/config/SLSsteam.so"));
            return;
        }
    }
#else
    Q_UNUSED(pluginRoot);
#endif
}

QString findStagingManifest(const QString& staging, const QString& depotId, const QString& manifestId)
{
    if (!manifestId.isEmpty()) {
        const QString exact =
            staging + QLatin1Char('/') + depotId + QLatin1Char('_') + manifestId
            + QStringLiteral(".manifest");
        if (QFileInfo::exists(exact))
            return exact;
    }
    const QStringList matches =
        QDir(staging).entryList({depotId + QStringLiteral("_*.manifest")}, QDir::Files, QDir::Name);
    if (!matches.isEmpty())
        return staging + QLatin1Char('/') + matches.first();
    return {};
}

struct DepotkitProgressBridge {
    std::function<void(const arachnel::core::OwnedDownloadProgress&)> onProgress;
    std::function<bool()> shouldCancel;
    depotkit_control* ctrl = nullptr;
    QString lastDetail;
    bool skippedDepot = false;
};

void depotkitProgressThunk(const depotkit_progress* p, void* user)
{
    auto* bridge = static_cast<DepotkitProgressBridge*>(user);
    if (!bridge || !p)
        return;
    if (bridge->shouldCancel && bridge->shouldCancel() && bridge->ctrl)
        depotkit_cancel(bridge->ctrl);
    // A partially planned download can still return DEPOTKIT_OK.
    if (p->phase == DEPOTKIT_PHASE_PLANNING && p->detail
        && QByteArrayView(p->detail).startsWith("Skipping depot "))
        bridge->skippedDepot = true;

    int pct = 0;
    if (p->bytes_total > 0)
        pct = qBound(1, 99, int((p->bytes_done * 100) / p->bytes_total));
    if (p->phase == DEPOTKIT_PHASE_DONE)
        pct = 99;
    else if (p->phase == DEPOTKIT_PHASE_ERROR || p->phase == DEPOTKIT_PHASE_CANCELLED)
        pct = qMax(1, pct);

    QString status = QStringLiteral("downloading");
    if (p->phase == DEPOTKIT_PHASE_PAUSED)
        status = QStringLiteral("paused");
    else if (p->phase == DEPOTKIT_PHASE_CONNECTING || p->phase == DEPOTKIT_PHASE_PLANNING)
        status = QStringLiteral("starting");

    const QString detail = p->detail ? QString::fromUtf8(p->detail)
                                     : (status == QStringLiteral("paused") ? QStringLiteral("Paused")
                                                                           : QStringLiteral("Downloading..."));
    if (!detail.isEmpty())
        bridge->lastDetail = detail;
    const int bps = (p->phase == DEPOTKIT_PHASE_PAUSED) ? 0 : static_cast<int>(p->rate_bps);
    emitProgress(bridge->onProgress, pct, detail, status, static_cast<qint64>(p->bytes_done),
                 static_cast<qint64>(p->bytes_total), bps);
}

bool isInventoryPath(const QString& path)
{
    if (QDir::isAbsolutePath(path) || path.contains(QLatin1Char('\\'))
        || path.contains(QLatin1Char(':')) || path.contains(QChar::Null))
        return false;
    for (const QString& part : path.split(QLatin1Char('/'))) {
        if (part.isEmpty() || part == QStringLiteral(".") || part == QStringLiteral(".."))
            return false;
#if defined(Q_OS_WIN)
        // Win32 can trim these suffixes before looking up a component.
        if (part.endsWith(QLatin1Char('.')) || part.endsWith(QLatin1Char(' ')))
            return false;
#endif
    }
    return true;
}

struct ManifestFiles {
    QJsonArray files;
    bool valid = true;
};

void collectManifestFile(const char* name, uint64_t size, const uint8_t* sha1, uint32_t flags,
                         void* user)
{
    auto& entries = *static_cast<ManifestFiles*>(user);
    QString path = QString::fromUtf8(name);
    const bool dir = flags & DEPOTKIT_FILE_DIRECTORY;
    const bool roundTrips = path.toUtf8() == name;
#if defined(Q_OS_WIN)
    // depotkit hands decrypted names back with '\' on Windows, where both are separators
    // and runDownload() writes the same file either way. Rejecting them dropped the
    // inventory for every depot on Windows ("unreadable file list for depot").
    path.replace(QLatin1Char('\\'), QLatin1Char('/'));
#endif
    if (!isInventoryPath(path) || !roundTrips
        || (!dir && (!sha1 || size > uint64_t(std::numeric_limits<qint64>::max())))) {
        entries.valid = false;
        return;
    }
    QJsonObject file{{QStringLiteral("path"), path}, {QStringLiteral("dir"), dir}};
    if (!dir) {
        file.insert(QStringLiteral("size"), static_cast<qint64>(size));
        file.insert(QStringLiteral("sha1"),
                    QString::fromLatin1(
                        QByteArray(reinterpret_cast<const char*>(sha1), 20).toHex()));
    }
    entries.files.append(file);
}

QStringList depotkitDepotIds(const QString& appid, const LuaParsed& parsed)
{
    QStringList depotIds = parsed.depots.keys();
    if (depotIds.isEmpty())
        depotIds = parsed.manifests.keys();
    depotIds.removeAll(appid);
    if (depotIds.isEmpty())
        throw std::runtime_error("No depot IDs - cannot download");
    return depotIds;
}

uint32_t depotkitPlatformFlags(const QString& depotOs)
{
    uint32_t wantFlags = 1u; // windows
    if (depotOs.compare(QStringLiteral("linux"), Qt::CaseInsensitive) == 0)
        wantFlags = 2u;
    else if (depotOs.compare(QStringLiteral("macos"), Qt::CaseInsensitive) == 0
             || depotOs.compare(QStringLiteral("osx"), Qt::CaseInsensitive) == 0)
        wantFlags = 4u;
#if !defined(Q_OS_WIN)
    if (depotOs.isEmpty() || depotOs.compare(QStringLiteral("auto"), Qt::CaseInsensitive) == 0
        || depotOs.compare(QStringLiteral("windows"), Qt::CaseInsensitive) == 0) {
        // Linux hosts still usually want Windows depots for Proton.
        wantFlags = 1u;
    }
#endif
    return wantFlags;
}

struct DepotCandidate {
    QString depotId;
    QString key;
    QString manifestPath;
    uint32_t plat = 0;
};

std::vector<DepotCandidate> findDepotCandidates(const QStringList& depotIds,
                                               const LuaParsed& parsed, const QString& staging)
{
    std::vector<DepotCandidate> cands;
    cands.reserve(static_cast<size_t>(depotIds.size()));

    for (const QString& depotId : depotIds) {
        const QString key = parsed.depots.value(depotId);
        if (key.size() != 64)
            continue; // unlock-only / incomplete
        const QString mf =
            findStagingManifest(staging, depotId, parsed.manifests.value(depotId));
        if (mf.isEmpty())
            continue; // anonymous CDN cannot fetch without local manifest
        DepotCandidate c;
        c.depotId = depotId;
        c.key = key.toLower();
        c.manifestPath = mf;
        const QByteArray mfUtf8 = QDir::toNativeSeparators(mf).toUtf8();
        const QByteArray keyUtf8 = c.key.toUtf8();
        if (mfUtf8.isEmpty() || !mfUtf8.constData() || keyUtf8.size() != 64 || !keyUtf8.constData())
            continue;
        uint32_t flags = 0;
        if (depotkit_manifest_platform_hint(mfUtf8.constData(), keyUtf8.constData(), &flags)
            == DEPOTKIT_OK)
            c.plat = flags;
        cands.push_back(std::move(c));
    }

    if (cands.empty())
        throw std::runtime_error(
            "No downloadable depots with local manifests (anonymous CDN needs them)");
    return cands;
}

bool steamSaysOtherOs(const LuaParsed& parsed, const QString& depotId, const QString& wantOsName)
{
    const QString oslist = parsed.depotOsList.value(depotId);
    if (oslist.isEmpty())
        return false;
    const QStringList oses = oslist.split(QLatin1Char(','), Qt::SkipEmptyParts);
    for (const QString& os : oses) {
        if (os.trimmed() == wantOsName)
            return false;
    }
    return true;
}

std::vector<DepotCandidate> matchDepotCandidates(const std::vector<DepotCandidate>& cands,
                                                const LuaParsed& parsed, uint32_t wantFlags,
                                                const QString& wantOsName)
{
    // Steam says which OS each depot is for; trust that over the manifest hint.
    // The hint is guessed from file contents and comes back 0 ("unknown") for a
    // plain Linux depot, which the check below then lets through. Core Keeper
    // (1621690) got its Linux depot 1621692 installed over Windows depot 1621691
    // that way: the Linux managed libraries overwrote the Windows ones, Mono took
    // the Unix code path under Proton, System.Random could not initialise, and the
    // game sat on its loading screen forever - on Windows hosts as well as Linux.
    // Depots with no oslist are shared content and are kept.
    std::vector<DepotCandidate> matched;
    for (const DepotCandidate& c : cands) {
        if (steamSaysOtherOs(parsed, c.depotId, wantOsName)) {
            qInfo().noquote() << "[steamidra] skip depot" << c.depotId << "oslist"
                              << parsed.depotOsList.value(c.depotId) << "wantOs" << wantOsName;
            continue;
        }
        if (c.plat == 0 || (c.plat & wantFlags))
            matched.push_back(c);
    }
    // If nothing matched the OS hint (weird manifests), fall back to all with files.
    if (matched.empty())
        matched = cands;
    // Do not prefer "exclusive" OS matches. That dropped Isaac DLC depots whose
    // platform hint is multi-bit or unknown while base 250902 is exclusive windows.
    return matched;
}

void requireAvailableDepots(const QStringList& depotIds, const std::vector<DepotCandidate>& cands,
                            const LuaParsed& parsed, const QString& wantOsName)
{
    // A depot this OS needs that the source has no key or manifest for. Downloading the
    // rest anyway updated the executable depot and left the shared content on the old
    // build - a game that crashes or won't start, reported as a successful update. Stop
    // before anything is written so the old build stays intact and playable.
    QStringList missing;
    for (const QString& depotId : depotIds) {
        if (steamSaysOtherOs(parsed, depotId, wantOsName))
            continue;
        const bool available = std::any_of(cands.begin(), cands.end(), [&](const DepotCandidate& c) {
            return c.depotId == depotId;
        });
        if (!available)
            missing.append(depotId);
    }
    if (!missing.isEmpty()) {
        qWarning().noquote() << "[steamidra] missing depot(s) for" << wantOsName << ":"
                             << missing.join(QLatin1Char(','));
        throw std::runtime_error(
            QStringLiteral("The source doesn't have all of this game's files yet (depot %1). "
                           "Your installed game was not changed - try again later.")
                .arg(missing.join(QStringLiteral(", ")))
                .toStdString());
    }
}

QStringList logMatchedDepots(const std::vector<DepotCandidate>& matched, const QString& depotOs,
                             size_t candidateCount)
{
    QStringList matchedIds;
    matchedIds.reserve(static_cast<int>(matched.size()));
    for (const DepotCandidate& c : matched)
        matchedIds.append(c.depotId);
    qInfo().noquote() << "[steamidra] depotkit matched" << matchedIds.join(QLatin1Char(','))
                      << "wantOs" << depotOs << "cands" << int(candidateCount);
    return matchedIds;
}

struct DepotBytes {
    uint32_t depotId = 0;
    QByteArray path;
    QByteArray key;
};

std::vector<DepotBytes> encodeDepotArguments(const std::vector<DepotCandidate>& matched)
{
    std::vector<DepotBytes> held;
    held.reserve(matched.size());
    for (const DepotCandidate& c : matched) {
        if (c.manifestPath.isEmpty() || c.key.size() != 64 || c.depotId.isEmpty())
            continue;
        bool idOk = false;
        const qulonglong depotNum = c.depotId.toULongLong(&idOk);
        if (!idOk || depotNum == 0 || depotNum > 0xffffffffu)
            continue;
        DepotBytes row;
        row.depotId = static_cast<uint32_t>(depotNum);
        row.path = QDir::toNativeSeparators(c.manifestPath).toUtf8();
        row.key = c.key.toUtf8();
        if (row.path.isEmpty() || row.key.size() != 64)
            continue;
        held.push_back(std::move(row));
    }
    if (held.empty())
        throw std::runtime_error(
            "No downloadable depots with local manifests (anonymous CDN needs them)");
    return held;
}

std::vector<depotkit_depot> borrowDepotArguments(const std::vector<DepotBytes>& held)
{
    // Take pointers only once the backing byte arrays are in their final slots.
    std::vector<depotkit_depot> depots(held.size());
    for (size_t i = 0; i < held.size(); ++i) {
        depotkit_depot d{};
        d.depot_id = held[i].depotId;
        d.manifest_path = held[i].path.constData();
        d.key_hex = held[i].key.constData();
        if (!d.manifest_path || !d.key_hex || !d.manifest_path[0] || !d.key_hex[0])
            throw std::runtime_error("depotkit handoff missing path or key");
        depots[i] = d;
    }
    return depots;
}

QByteArray encodeInstallDirectory(const QString& dest)
{
    const QString nativeDest = QDir::toNativeSeparators(dest.trimmed());
    if (nativeDest.isEmpty())
        throw std::runtime_error("Install path is empty");
    const QByteArray installDir = nativeDest.toUtf8();
    if (installDir.isEmpty() || !installDir.constData())
        throw std::runtime_error("Install path is empty");
    return installDir;
}

depotkit_request buildDepotkitRequest(const QString& appid, const std::vector<depotkit_depot>& depots,
                                    const QByteArray& installDir)
{
    depotkit_request req{};
    req.app_id = appid.toUInt();
    req.depots = depots.data();
    req.depot_count = depots.size();
    req.install_dir = installDir.constData();
    req.max_downloads = downloadWorkersForPath(installDir);
    qInfo() << "[steamidra] download workers" << req.max_downloads;
    // Always SHA1-check existing files. Size-only skip treats SetEndOfFile stubs as done.
    req.validate = 1;
    req.cell_id = 0;
    return req;
}

bool downloadAndDetectSkippedDepots(
    const depotkit_request& req,
    const std::function<void(const arachnel::core::OwnedDownloadProgress&)>& onProgress,
    const std::function<bool()>& shouldCancel, depotkit_control* externalCtrl,
    const DepotkitDownload& download)
{
    const bool ownsCtrl = externalCtrl == nullptr;
    depotkit_control* ctrl = externalCtrl ? externalCtrl : depotkit_control_create();
    if (!ctrl)
        throw std::runtime_error("depotkit_control_create failed");

    DepotkitProgressBridge bridge;
    bridge.onProgress = onProgress;
    bridge.shouldCancel = shouldCancel;
    bridge.ctrl = ctrl;

    if (shouldCancel && shouldCancel()) {
        if (ownsCtrl)
            depotkit_control_destroy(ctrl);
        throw std::runtime_error("Cancelled");
    }

    emitProgress(onProgress, 1,
                 QStringLiteral("Steam CDN · %1 depot(s)…").arg(req.depot_count));
    const depotkit_result rc = download(&req, depotkitProgressThunk, &bridge, ctrl);
    if (ownsCtrl)
        depotkit_control_destroy(ctrl);

    if (rc == DEPOTKIT_ERR_CANCELLED || (shouldCancel && shouldCancel()))
        throw std::runtime_error("Cancelled");
    if (rc != DEPOTKIT_OK) {
        const QString why = bridge.lastDetail.isEmpty()
                                ? QString::fromUtf8(depotkit_strerror(rc))
                                : bridge.lastDetail;
        qWarning().noquote() << "[steamidra] depotkit failed" << why;
        const QString message = QStringLiteral("depotkit failed: %1").arg(why);
        if (isDepotKeyRejection(why))
            throw DepotKeyError(message.toStdString());
        throw std::runtime_error(message.toStdString());
    }
    return bridge.skippedDepot;
}

bool hasCompleteDepotkitDownload(const QStringList& depotIds, const QStringList& matchedIds,
                                 const LuaParsed& parsed, const QString& wantOsName,
                                 bool skippedDepot, size_t heldCount, size_t matchedCount)
{
    // Explicitly excluded OS depots are outside the request. A missing or
    // unmatchable depot for the selected OS makes the inventory incomplete.
    for (const QString& depotId : depotIds) {
        if (!steamSaysOtherOs(parsed, depotId, wantOsName) && !matchedIds.contains(depotId)) {
            qWarning().noquote() << "[steamidra] keeping file inventory: skipped depot" << depotId;
            return false;
        }
    }
    // depotkit skips a depot whose manifest it cannot load and still returns OK once any
    // other depot loaded: the install now mixes builds, so it must not count as done.
    if (skippedDepot) {
        qWarning() << "[steamidra] depotkit skipped a depot: download incomplete";
        throw std::runtime_error(
            "Part of this game could not be downloaded (a depot's file list was unreadable). "
            "Try again later, then run Verify files.");
    }
    if (heldCount != matchedCount) {
        qWarning() << "[steamidra] keeping file inventory: incomplete depot download";
        return false;
    }
    return true;
}

bool listDownloadedDepots(const std::vector<depotkit_depot>& depots,
                          const std::function<bool()>& shouldCancel, QJsonArray& inventoryDepots)
{
    for (const depotkit_depot& depot : depots) {
        if (shouldCancel && shouldCancel())
            throw std::runtime_error("Cancelled");
        ManifestFiles entries;
        uint64_t manifestId = 0;
        uint32_t manifestDepotId = 0;
        const depotkit_result listResult =
            depotkit_manifest_list_files(depot.manifest_path, depot.key_hex, collectManifestFile,
                                         &entries, &manifestId, &manifestDepotId);
        // A manifest that names another depot (mislabelled relay data) must never stand in
        // for this depot's file list: an empty or foreign list would mark every file this
        // depot owned as obsolete.
        if (listResult != DEPOTKIT_OK || !entries.valid || !manifestId
            || manifestDepotId != depot.depot_id) {
            qWarning() << "[steamidra] keeping file inventory: unreadable file list for depot"
                       << depot.depot_id;
            return false;
        }
        inventoryDepots.append(QJsonObject{
            {QStringLiteral("depotId"), QString::number(depot.depot_id)},
            {QStringLiteral("manifestId"), QString::number(static_cast<qulonglong>(manifestId))},
            {QStringLiteral("files"), entries.files}});
    }
    return true;
}

QJsonArray listOtherOsFiles(const std::vector<DepotCandidate>& cands, const QStringList& matchedIds,
                           const LuaParsed& parsed, const QString& wantOsName)
{
    // What the depots Steam marks for another OS ship. Before the oslist check above,
    // those depots were installed over the Windows build (Core Keeper's 1621692,
    // Valheim's 892971/892973), and nothing tracked their files, so a verify never
    // removed them and Sprout kept flagging the install as holding another platform's
    // files. reconcileInventory() removes the ones the selected depots do not ship.
    QJsonArray otherOsFiles;
    for (const DepotCandidate& c : cands) {
        if (!steamSaysOtherOs(parsed, c.depotId, wantOsName) || matchedIds.contains(c.depotId))
            continue;
        bool idOk = false;
        const qulonglong depotNum = c.depotId.toULongLong(&idOk);
        const QByteArray manifestPath = QDir::toNativeSeparators(c.manifestPath).toUtf8();
        const QByteArray key = c.key.toUtf8();
        if (!idOk || depotNum == 0 || depotNum > 0xffffffffu || manifestPath.isEmpty()
            || key.size() != 64)
            continue;
        ManifestFiles entries;
        uint64_t manifestId = 0;
        uint32_t manifestDepotId = 0;
        const depotkit_result listResult =
            depotkit_manifest_list_files(manifestPath.constData(), key.constData(),
                                         collectManifestFile, &entries, &manifestId,
                                         &manifestDepotId);
        if (listResult != DEPOTKIT_OK || !entries.valid || !manifestId
            || manifestDepotId != depotNum) {
            qWarning().noquote() << "[steamidra] cannot list other-OS depot" << c.depotId;
            continue;
        }
        for (const QJsonValue& entry : entries.files)
            otherOsFiles.append(entry);
    }
    return otherOsFiles;
}

} // namespace

QJsonObject runDepotkit(const QString& appid, const LuaParsed& parsed, const QString& dest,
                        const QString& staging, const QString& depotOs, bool forceUpdate,
                        const std::function<void(const arachnel::core::OwnedDownloadProgress&)>& onProgress,
                        const std::function<bool()>& shouldCancel, depotkit_control* externalCtrl,
                        const DepotkitDownload& download)
{
    const QStringList depotIds = depotkitDepotIds(appid, parsed);
    const uint32_t wantFlags = depotkitPlatformFlags(depotOs);
    const auto cands = findDepotCandidates(depotIds, parsed, staging);
    const QString wantOsName = wantFlags == 2u   ? QStringLiteral("linux")
                               : wantFlags == 4u ? QStringLiteral("macos")
                                                 : QStringLiteral("windows");
    const auto matched = matchDepotCandidates(cands, parsed, wantFlags, wantOsName);
    requireAvailableDepots(depotIds, cands, parsed, wantOsName);
    const QStringList matchedIds = logMatchedDepots(matched, depotOs, cands.size());

    const auto held = encodeDepotArguments(matched);
    const auto depots = borrowDepotArguments(held);
    const QByteArray installDir = encodeInstallDirectory(dest);
    const depotkit_request req = buildDepotkitRequest(appid, depots, installDir);
    (void)forceUpdate;
    const bool skippedDepot =
        downloadAndDetectSkippedDepots(req, onProgress, shouldCancel, externalCtrl, download);
    if (!hasCompleteDepotkitDownload(depotIds, matchedIds, parsed, wantOsName, skippedDepot,
                                     held.size(), matched.size()))
        return {};

    QJsonArray inventoryDepots;
    if (!listDownloadedDepots(depots, shouldCancel, inventoryDepots))
        return {};
    const QJsonArray otherOsFiles = listOtherOsFiles(cands, matchedIds, parsed, wantOsName);
    QJsonObject inventory{{QStringLiteral("version"), 1},
                          {QStringLiteral("appId"), appid},
                          {QStringLiteral("os"), wantOsName},
                          {QStringLiteral("depots"), inventoryDepots}};
    // Not part of the saved inventory: reconcileInventory() takes it out again.
    if (!otherOsFiles.isEmpty())
        inventory.insert(QStringLiteral("otherOsFiles"), otherOsFiles);
    return inventory;
}

namespace {

QString inventoryPathKey(const QString& path)
{
#if defined(Q_OS_WIN)
    return path.toCaseFolded();
#else
    return path;
#endif
}

#if defined(Q_OS_WIN)
QString resolvedWindowsPath(const QString& path, bool& missing)
{
    missing = false;
    const QString native = QDir::toNativeSeparators(path);
    const HANDLE handle = CreateFileW(reinterpret_cast<const wchar_t*>(native.utf16()), 0,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        missing = error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
        return {};
    }
    // The normalized name covers DOS short names and aliases through junctions.
    std::wstring resolved(512, L'\0');
    DWORD length = GetFinalPathNameByHandleW(handle, resolved.data(),
                                             static_cast<DWORD>(resolved.size()), 0);
    if (length >= resolved.size()) {
        resolved.resize(length + 1);
        length = GetFinalPathNameByHandleW(handle, resolved.data(),
                                           static_cast<DWORD>(resolved.size()), 0);
    }
    CloseHandle(handle);
    if (length == 0 || length >= resolved.size())
        return {};
    return QString::fromWCharArray(resolved.data(), length);
}
#endif

QSharedPointer<QMutex> installMutex(const QString& path)
{
    static QMutex registryMutex;
    static QHash<QString, QWeakPointer<QMutex>> registry;
    const QFileInfo dir(path);
    QString canonical = dir.canonicalFilePath();
#if defined(Q_OS_WIN)
    bool missing = false;
    const QString resolved = resolvedWindowsPath(dir.absoluteFilePath(), missing);
    if (!resolved.isEmpty())
        canonical = resolved;
#endif
    const QString key = inventoryPathKey(canonical.isEmpty() ? dir.absoluteFilePath() : canonical);
    QMutexLocker lock(&registryMutex);
    for (auto it = registry.begin(); it != registry.end();) {
        if (it.value().isNull())
            it = registry.erase(it);
        else
            ++it;
    }
    auto mutex = registry.value(key).toStrongRef();
    if (!mutex) {
        mutex = QSharedPointer<QMutex>::create();
        registry.insert(key, mutex.toWeakRef());
    }
    return mutex;
}

bool isLinkOrReparsePoint(const QFileInfo& info)
{
    if (info.isSymLink())
        return true;
#if defined(Q_OS_WIN)
    const QString native = QDir::toNativeSeparators(info.absoluteFilePath());
    const DWORD attrs = GetFileAttributesW(reinterpret_cast<const wchar_t*>(native.utf16()));
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT);
#else
    return false;
#endif
}

bool isProtectedInventoryPath(const QString& path)
{
    static const QSet<QString> protectedNames{
        QStringLiteral("steamfix64.dll"), QStringLiteral("steamfix32.dll"),
        QStringLiteral("steamfix.ini"), QStringLiteral("winmm.dll"),
        QStringLiteral("winmm.txt"), QStringLiteral("onlinefix64.dll"),
        QStringLiteral("onlinefix.dll"), QStringLiteral("onlinefix.ini"),
        QStringLiteral("dlllist.txt"), QStringLiteral("steamoverlay64.dll"),
        QStringLiteral("steamoverlay32.dll"), QStringLiteral("stubdrm64.dll"),
        QStringLiteral("stubdrm32.dll"), QStringLiteral("epicfix64.dll"),
        QStringLiteral("epicfix.ini"), QStringLiteral("steam_appid.txt"),
        QStringLiteral("unsteam.dll"), QStringLiteral("unsteam.ini")};
    const QStringList parts = path.toLower().split(QLatin1Char('/'));
    for (qsizetype i = 0; i < parts.size(); ++i) {
        const QString& part = parts.at(i);
        if (protectedNames.contains(part) || part.startsWith(QStringLiteral(".arachnel"))
            || part.endsWith(QStringLiteral(".arachnel-off"))
            || part.endsWith(QStringLiteral(".arachnel-valve")))
            return true;
        if (i + 1 < parts.size()
            && (part == QStringLiteral("userdata") || part == QStringLiteral("freetp")
                || part == QStringLiteral("saved")))
            return true;
        if ((part.startsWith(QStringLiteral("steam_api.dll."))
             || part.startsWith(QStringLiteral("steam_api64.dll.")))
            && part.endsWith(QStringLiteral("bak")))
            return true;
    }
    return false;
}

bool isInventoryId(const QJsonValue& value)
{
    const QString text = value.toString();
    bool ok = false;
    const qulonglong id = text.toULongLong(&ok);
    return ok && id && text == QString::number(id);
}

bool validInventoryFile(const QJsonObject& file)
{
    static const QRegularExpression sha1(QStringLiteral("\\A[0-9a-f]{40}\\z"));
    return file.value(QStringLiteral("dir")).isBool()
           && isInventoryPath(file.value(QStringLiteral("path")).toString())
           && (file.value(QStringLiteral("dir")).toBool()
               || (file.value(QStringLiteral("size")).toInteger(-1) >= 0
                   && sha1.match(file.value(QStringLiteral("sha1")).toString()).hasMatch()));
}

bool validPreviousInventory(const QJsonObject& previous, const QString& appid)
{
    const QString os = previous.value(QStringLiteral("os")).toString();
    if (previous.value(QStringLiteral("version")).toInteger() != 1
        || previous.value(QStringLiteral("appId")).toString() != appid
        || (os != QStringLiteral("windows") && os != QStringLiteral("linux")
            && os != QStringLiteral("macos"))
        || !previous.value(QStringLiteral("depots")).isArray())
        return false;
    QSet<QString> depotIds;
    for (const QJsonValue& value : previous.value(QStringLiteral("depots")).toArray()) {
        const QJsonObject depot = value.toObject();
        const QJsonValue id = depot.value(QStringLiteral("depotId"));
        if (!isInventoryId(id) || depotIds.contains(id.toString())
            || !isInventoryId(depot.value(QStringLiteral("manifestId")))
            || !depot.value(QStringLiteral("files")).isArray())
            return false;
        depotIds.insert(id.toString());
        for (const QJsonValue& entry : depot.value(QStringLiteral("files")).toArray()) {
            if (!validInventoryFile(entry.toObject()))
                return false;
        }
    }
    const auto pending = previous.value(QStringLiteral("pending"));
    if (!pending.isUndefined() && !pending.isArray())
        return false;
    for (const QJsonValue& entry : pending.toArray()) {
        const QJsonObject file = entry.toObject();
        if (!validInventoryFile(file) || file.value(QStringLiteral("dir")).toBool())
            return false;
    }
    return true;
}

enum class StalePathType { Missing, Unavailable, Other, Directory, Regular };

struct StaleFileStamp {
    qint64 size = 0;
    qint64 modified = 0;
    qint64 modifiedNanos = 0;

    bool operator==(const StaleFileStamp& other) const
    {
        return size == other.size && modified == other.modified
               && modifiedNanos == other.modifiedNanos;
    }
};

StalePathType stalePathType(const QString& path, StaleFileStamp& stamp)
{
#if defined(Q_OS_WIN)
    const QString native = QDir::toNativeSeparators(path);
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(reinterpret_cast<const wchar_t*>(native.utf16()),
                              GetFileExInfoStandard, &data)) {
        const DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND
                   ? StalePathType::Missing : StalePathType::Unavailable;
    }
    if (data.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE))
        return StalePathType::Other;
    if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        return StalePathType::Directory;
    stamp.size = (quint64(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
    stamp.modified = (quint64(data.ftLastWriteTime.dwHighDateTime) << 32)
                     | data.ftLastWriteTime.dwLowDateTime;
    return StalePathType::Regular;
#elif defined(Q_OS_UNIX)
    struct stat data{};
    if (lstat(QFile::encodeName(path).constData(), &data) != 0)
        return errno == ENOENT ? StalePathType::Missing : StalePathType::Unavailable;
    if (S_ISDIR(data.st_mode))
        return StalePathType::Directory;
    if (!S_ISREG(data.st_mode))
        return StalePathType::Other;
    stamp.size = data.st_size;
#  if defined(Q_OS_DARWIN)
    stamp.modified = data.st_mtimespec.tv_sec;
    stamp.modifiedNanos = data.st_mtimespec.tv_nsec;
#  else
    stamp.modified = data.st_mtim.tv_sec;
    stamp.modifiedNanos = data.st_mtim.tv_nsec;
#  endif
    return StalePathType::Regular;
#else
    return StalePathType::Unavailable;
#endif
}

StalePathType staleFileStamp(const QDir& root, const QString& relativePath, StaleFileStamp& stamp)
{
    QString path = root.absolutePath();
    if (stalePathType(path, stamp) != StalePathType::Directory)
        return StalePathType::Unavailable;
    const QStringList parts = relativePath.split(QLatin1Char('/'));
    for (qsizetype i = 0; i < parts.size(); ++i) {
        path = QDir(path).filePath(parts.at(i));
        const auto type = stalePathType(path, stamp);
        if (i + 1 == parts.size())
            return type;
        if (type != StalePathType::Directory)
            return type == StalePathType::Regular ? StalePathType::Other : type;
    }
    return StalePathType::Other;
}

/** What one other-OS cleanup may remove, collected before anything is touched. */
struct OtherOsLeftovers {
    QSet<QString> shipped;
    QStringList files;
    QStringList dirs;
    QSet<QString> seen;
    // Different depots can ship different bytes at the same exact path.
    QHash<QString, QMultiHash<qint64, QByteArray>> listed;

    bool isNew(const QString& path, bool protectedPath)
    {
        const QString key = path.toCaseFolded();
        if (!isInventoryPath(path) || shipped.contains(key) || seen.contains(key) || protectedPath)
            return false;
        seen.insert(key);
        return true;
    }
};

QSet<QString> shippedPathKeys(const QJsonArray& depots)
{
    QSet<QString> shipped;
    for (const QJsonValue& value : depots) {
        for (const QJsonValue& entry : value.toObject().value(QStringLiteral("files")).toArray())
            shipped.insert(entry.toObject().value(QStringLiteral("path")).toString().toCaseFolded());
    }
    return shipped;
}

void collectListedLeftovers(const QJsonArray& otherOsFiles, OtherOsLeftovers& leftovers)
{
    for (const QJsonValue& value : otherOsFiles) {
        const QJsonObject entry = value.toObject();
        const QString path = entry.value(QStringLiteral("path")).toString();
        const bool dir = entry.value(QStringLiteral("dir")).toBool();
        const qint64 size = entry.value(QStringLiteral("size")).toInteger(-1);
        const auto hash = entry.value(QStringLiteral("sha1")).toString().toLatin1();
        if (!dir && leftovers.listed.contains(path)) {
            leftovers.listed[path].insert(size, hash);
            continue;
        }
        if (!leftovers.isNew(path, isProtectedInventoryPath(path)))
            continue;
        if (dir) {
            leftovers.dirs.append(path);
        } else {
            leftovers.listed[path].insert(size, hash);
            leftovers.files.append(path);
        }
    }
}

#if defined(Q_OS_WIN)
/** A DOS short name or a junction can make an other-OS path land on a shipped file. */
class ShippedAliasGuard {
public:
    bool load(const QDir& root, const QJsonArray& depots, const std::function<void()>& checkCancelled)
    {
        bool missing = false;
        m_root = QDir::fromNativeSeparators(resolvedWindowsPath(root.absolutePath(), missing));
        if (m_root.isEmpty()) {
            qWarning().noquote() << "[steamidra] cannot resolve install root for other-OS cleanup";
            return false;
        }
        if (!m_root.endsWith(QLatin1Char('/')))
            m_root += QLatin1Char('/');
        for (const QJsonValue& value : depots) {
            for (const QJsonValue& entry : value.toObject().value(QStringLiteral("files")).toArray()) {
                checkCancelled();
                const QString path = entry.toObject().value(QStringLiteral("path")).toString();
                const QString resolved = resolvedWindowsPath(root.filePath(path), missing);
                if (resolved.isEmpty() && !missing) {
                    qWarning().noquote() << "[steamidra] cannot check shipped path aliases" << path;
                    return false;
                }
                if (!resolved.isEmpty())
                    m_aliases.insert(resolved.toCaseFolded());
            }
        }
        return true;
    }

    bool allows(const QString& absolutePath) const
    {
        bool missing = false;
        const QString resolved = resolvedWindowsPath(absolutePath, missing);
        const QString normalized = QDir::fromNativeSeparators(resolved);
        const QString resolvedPath = normalized.mid(m_root.size());
        if (resolved.isEmpty() || !normalized.startsWith(m_root, Qt::CaseInsensitive)
            || m_aliases.contains(resolved.toCaseFolded()))
            return false;
        return !isProtectedInventoryPath(resolvedPath);
    }

private:
    QString m_root;
    QSet<QString> m_aliases;
};
#else
/** Paths are compared as given: no short names or junctions to resolve. */
class ShippedAliasGuard {
public:
    bool load(const QDir&, const QJsonArray&, const std::function<void()>&) { return true; }
    bool allows(const QString&) const { return true; }
};
#endif

void removeLeftoverFile(const QDir& root, const QString& path, const OtherOsLeftovers& leftovers,
                        const ShippedAliasGuard& aliases, const std::function<void()>& checkCancelled,
                        const std::function<bool()>& rootStillSafe)
{
    StaleFileStamp stamp;
    // Regular files only, reached through real directories (no links on the way).
    if (staleFileStamp(root, path, stamp) != StalePathType::Regular)
        return;
    const auto hashes = leftovers.listed.value(path).values(stamp.size);
    if (hashes.isEmpty())
        return;
    const QString absolutePath = root.filePath(path);
    if (!aliases.allows(absolutePath))
        return;
    QFile file(absolutePath);
    if (!file.open(QIODevice::ReadOnly))
        return;
    QCryptographicHash hash(QCryptographicHash::Sha1);
    while (!file.atEnd()) {
        checkCancelled();
        const auto chunk = file.read(256 * 1024);
        if (chunk.isEmpty())
            return;
        hash.addData(chunk);
    }
    StaleFileStamp checked;
    if (file.error() != QFileDevice::NoError || file.pos() != stamp.size
        || !hashes.contains(hash.result().toHex()) || !rootStillSafe()
        || staleFileStamp(root, path, checked) != StalePathType::Regular || !(checked == stamp)
        || !aliases.allows(absolutePath))
        return;
    if (file.remove())
        qInfo().noquote() << "[steamidra] removed other-OS file" << absolutePath;
    else
        qWarning().noquote() << "[steamidra] cannot remove other-OS file" << absolutePath
                             << file.errorString();
}

void removeEmptyDir(const QDir& root, const QString& path, const char* what)
{
    StaleFileStamp stamp;
    if (staleFileStamp(root, path, stamp) != StalePathType::Directory)
        return;
    // rmdir only removes an empty directory: anything else in it stays.
    if (root.rmdir(path))
        qInfo().noquote() << "[steamidra] removed" << what << root.filePath(path);
}

/** Deepest first, so subdirectories empty out before their parents. */
void sortDeepestFirst(QStringList& dirs)
{
    std::sort(dirs.begin(), dirs.end(), [](const QString& a, const QString& b) {
        return a.count(QLatin1Char('/')) > b.count(QLatin1Char('/'));
    });
}

} // namespace

/**
 * Remove what another OS's depot left in this install: files at paths only that depot
 * ships, then the directories it ships once they are empty (a macOS .app bundle).
 *
 * Keep unlisted and modified files, including inside .app bundles. Paths are compared
 * case-folded on every host, so a case-insensitive Linux mount cannot lose a shipped
 * file under another spelling.
 */
void removeOtherOsLeftovers(const QDir& root, const QJsonArray& otherOsFiles,
                            const QJsonArray& depots, const std::function<bool()>& rootStillSafe,
                            const std::function<void()>& checkCancelled)
{
    if (otherOsFiles.isEmpty())
        return;
    OtherOsLeftovers leftovers;
    leftovers.shipped = shippedPathKeys(depots);
    collectListedLeftovers(otherOsFiles, leftovers);
    if (leftovers.files.isEmpty() && leftovers.dirs.isEmpty())
        return;

    ShippedAliasGuard aliases;
    if (!aliases.load(root, depots, checkCancelled))
        return;
    for (const QString& path : std::as_const(leftovers.files)) {
        checkCancelled();
        if (!rootStillSafe())
            return;
        removeLeftoverFile(root, path, leftovers, aliases, checkCancelled, rootStillSafe);
    }

    sortDeepestFirst(leftovers.dirs);
    for (const QString& path : std::as_const(leftovers.dirs)) {
        checkCancelled();
        if (!rootStillSafe())
            return;
        removeEmptyDir(root, path, "other-OS directory");
    }
}

namespace {

bool readPreviousInventory(const QString& markerPath, const QString& appid,
                           QJsonArray& oldDepots, QJsonArray& oldPending)
{
    const QFileInfo markerInfo(markerPath);
    if (isLinkOrReparsePoint(markerInfo) || (markerInfo.exists() && !markerInfo.isFile())) {
        qWarning().noquote() << "[steamidra] unsafe file inventory" << markerPath;
        return false;
    }

    if (markerInfo.exists()) {
        QFile marker(markerPath);
        if (!marker.open(QIODevice::ReadOnly)) {
            qWarning().noquote() << "[steamidra] cannot read file inventory" << marker.errorString();
            return false;
        }
        const QJsonObject previous = QJsonDocument::fromJson(marker.readAll()).object();
        if (marker.error() != QFileDevice::NoError || !validPreviousInventory(previous, appid)) {
            qWarning().noquote() << "[steamidra] invalid file inventory" << markerPath;
            return false;
        }
        oldDepots = previous.value(QStringLiteral("depots")).toArray();
        oldPending = previous.value(QStringLiteral("pending")).toArray();
    }
    return true;
}

QJsonArray mergeInventoryDepots(QJsonArray depots, const QJsonArray& oldDepots)
{
    QSet<QString> updatedDepots;
    for (const QJsonValue& value : depots)
        updatedDepots.insert(value.toObject().value(QStringLiteral("depotId")).toString());
    // An omitted depot may be deselected DLC or missing relay data.
    for (const QJsonValue& value : oldDepots) {
        if (!updatedDepots.contains(value.toObject().value(QStringLiteral("depotId")).toString()))
            depots.append(value);
    }
    return depots;
}

QSet<QString> currentInventoryPaths(const QJsonArray& depots,
                                    const std::function<void()>& checkCancelled)
{
    QSet<QString> currentPaths;
    for (const QJsonValue& value : depots) {
        for (const QJsonValue& entry : value.toObject().value(QStringLiteral("files")).toArray()) {
            checkCancelled();
            const QString path = entry.toObject().value(QStringLiteral("path")).toString();
            currentPaths.insert(inventoryPathKey(path));
        }
    }
    return currentPaths;
}

struct StaleInventory {
    QHash<QString, QJsonObject> stale;
    QSet<QString> disputed;
};

StaleInventory collectStaleInventory(const QJsonArray& oldDepots, const QJsonArray& oldPending,
                                     const QSet<QString>& currentPaths,
                                     const std::function<void()>& checkCancelled)
{
    StaleInventory result;
    const auto collectStale = [&](const QJsonArray& files) {
        for (const QJsonValue& entry : files) {
            checkCancelled();
            const QJsonObject file = entry.toObject();
            const QString path = file.value(QStringLiteral("path")).toString();
            const QString key = inventoryPathKey(path);
            if (currentPaths.contains(key) || isProtectedInventoryPath(path))
                continue;
            const auto existing = result.stale.constFind(key);
            if (existing == result.stale.constEnd())
                result.stale.insert(key, file);
            else if (*existing != file)
                result.disputed.insert(key);
        }
    };
    for (const QJsonValue& value : oldDepots)
        collectStale(value.toObject().value(QStringLiteral("files")).toArray());
    collectStale(oldPending);
    return result;
}

struct InventoryAliases {
#if defined(Q_OS_WIN)
    QSet<QString> current;
    QHash<QString, QString> stale;
    QString resolvedRoot;
#endif
};

#if defined(Q_OS_WIN)
bool resolveInventoryAliases(const QDir& root, const QString& canonicalRoot, const QJsonArray& depots,
                             StaleInventory& files, const std::function<void()>& checkCancelled,
                             InventoryAliases& aliases)
{
    if (files.stale.isEmpty())
        return true;
    bool missing = false;
    aliases.resolvedRoot = QDir::fromNativeSeparators(resolvedWindowsPath(canonicalRoot, missing));
    if (aliases.resolvedRoot.isEmpty()) {
        qWarning().noquote() << "[steamidra] cannot resolve file inventory root" << canonicalRoot;
        return false;
    }
    if (!aliases.resolvedRoot.endsWith(QLatin1Char('/')))
        aliases.resolvedRoot += QLatin1Char('/');

    // Keep the original spelling for lookup even when the install uses case-sensitive directories.
    for (const QJsonValue& value : depots) {
        for (const QJsonValue& entry : value.toObject().value(QStringLiteral("files")).toArray()) {
            checkCancelled();
            const QString path = entry.toObject().value(QStringLiteral("path")).toString();
            const QString resolved = resolvedWindowsPath(root.filePath(path), missing);
            if (resolved.isEmpty() && !missing) {
                qWarning().noquote() << "[steamidra] cannot check current path aliases" << path;
                return false;
            }
            if (!resolved.isEmpty())
                aliases.current.insert(inventoryPathKey(resolved));
        }
    }
    // Two prior spellings may refer to the same directory entry via a DOS short name.
    for (auto it = files.stale.constBegin(); it != files.stale.constEnd(); ++it) {
        checkCancelled();
        const QString path = it.value().value(QStringLiteral("path")).toString();
        StaleFileStamp stamp;
        if (staleFileStamp(root, path, stamp) != StalePathType::Regular)
            continue;
        const QString resolved = resolvedWindowsPath(root.filePath(path), missing);
        if (resolved.isEmpty()) {
            if (!missing)
                qWarning().noquote() << "[steamidra] cannot check stale path aliases" << path;
            continue;
        }
        const QString alias = inventoryPathKey(resolved);
        const auto other = aliases.stale.constFind(alias);
        if (other == aliases.stale.constEnd()) {
            aliases.stale.insert(alias, it.key());
        } else {
            files.disputed.insert(it.key());
            files.disputed.insert(*other);
        }
    }
    return true;
}
#endif

struct PreparedRemoval {
    QJsonObject entry;
    StaleFileStamp stamp;
#if defined(Q_OS_WIN)
    QString resolved;
#endif
};

bool staleHashMatches(const QDir& root, const QString& path, QFile& file,
                      const PreparedRemoval& removal, const std::function<void()>& checkCancelled,
                      QJsonArray& pending)
{
    QCryptographicHash sha1(QCryptographicHash::Sha1);
    if (file.open(QIODevice::ReadOnly)) {
        while (!file.atEnd()) {
            checkCancelled();
            const QByteArray chunk = file.read(256 * 1024);
            if (chunk.isEmpty())
                break;
            sha1.addData(chunk);
        }
    }
    StaleFileStamp checked;
    if (!file.isOpen() || file.error() != QFileDevice::NoError || file.pos() != removal.stamp.size
        || staleFileStamp(root, path, checked) != StalePathType::Regular
        || !(checked == removal.stamp)) {
        qWarning().noquote() << "[steamidra] cannot hash stale" << file.fileName()
                             << file.errorString();
        pending.append(removal.entry);
        return false;
    }
    return sha1.result().toHex() == removal.entry.value(QStringLiteral("sha1")).toString().toLatin1();
}

QVector<PreparedRemoval> prepareStaleRemovals(const QDir& root, const StaleInventory& files,
                                             [[maybe_unused]] const InventoryAliases& aliases,
                                             const std::function<void()>& checkCancelled,
                                             QJsonArray& pending)
{
    QVector<PreparedRemoval> removals;
    for (auto it = files.stale.constBegin(); it != files.stale.constEnd(); ++it) {
        checkCancelled();
        const QJsonObject& entry = it.value();
        if (files.disputed.contains(it.key()) || entry.value(QStringLiteral("dir")).toBool())
            continue;
        PreparedRemoval removal;
        removal.entry = entry;
        const QString path = entry.value(QStringLiteral("path")).toString();
        const QString absolutePath = root.filePath(path);
        const qint64 size = entry.value(QStringLiteral("size")).toInteger();
        StaleFileStamp& stamp = removal.stamp;
        const auto type = staleFileStamp(root, path, stamp);
        if (type == StalePathType::Unavailable || type == StalePathType::Other) {
            qWarning().noquote() << "[steamidra] cannot safely inspect stale" << absolutePath;
            pending.append(entry);
            continue;
        }
        if (type != StalePathType::Regular || stamp.size != size)
            continue;
#if defined(Q_OS_WIN)
        bool missing = false;
        const QString resolved = resolvedWindowsPath(absolutePath, missing);
        if (resolved.isEmpty()) {
            qWarning().noquote() << "[steamidra] cannot check stale path aliases" << absolutePath;
            pending.append(entry);
            continue;
        }
        const QString normalized = QDir::fromNativeSeparators(resolved);
        if (!normalized.startsWith(aliases.resolvedRoot)) {
            qWarning().noquote() << "[steamidra] refusing stale path outside install" << absolutePath;
            continue;
        }
        const QString alias = inventoryPathKey(resolved);
        if (aliases.current.contains(alias)
            || isProtectedInventoryPath(normalized.mid(aliases.resolvedRoot.size())))
            continue;
        if (aliases.stale.value(alias) != it.key()) {
            qWarning().noquote() << "[steamidra] stale path alias changed" << absolutePath;
            pending.append(entry);
            continue;
        }
        removal.resolved = resolved;
#endif
        QFile file(absolutePath);
        if (staleHashMatches(root, path, file, removal, checkCancelled, pending))
            removals.append(removal);
    }
    return removals;
}

void removePreparedStaleFiles(const QDir& root, const QVector<PreparedRemoval>& removals,
                              const std::function<bool()>& rootStillSafe, QJsonArray& pending)
{
    for (const auto& removal : removals) {
        const QString path = removal.entry.value(QStringLiteral("path")).toString();
        const QString absolutePath = root.filePath(path);
#if defined(Q_OS_WIN)
        bool missing = false;
        const bool aliasUnchanged = resolvedWindowsPath(absolutePath, missing) == removal.resolved;
#else
        const bool aliasUnchanged = true;
#endif
        // Every component can have changed while other candidates were being hashed.
        StaleFileStamp checked;
        const auto type = rootStillSafe() ? staleFileStamp(root, path, checked)
                                          : StalePathType::Unavailable;
        if (type == StalePathType::Missing)
            continue;
        if (!aliasUnchanged || type != StalePathType::Regular || !(checked == removal.stamp)) {
            qWarning().noquote() << "[steamidra] stale path changed before removal" << absolutePath;
            pending.append(removal.entry);
            continue;
        }
        QFile file(absolutePath);
        if (file.remove())
            qInfo().noquote() << "[steamidra] removed stale" << absolutePath;
        else {
            qWarning().noquote() << "[steamidra] cannot remove stale" << absolutePath
                                 << file.errorString();
            pending.append(removal.entry);
        }
    }
}

/**
 * Remove the directories only a dropped depot shipped, once they are empty. A directory
 * that still holds anything (the user's files, a file kept for a retry) stays.
 */
void removeEmptyStaleDirs(const QDir& root, const StaleInventory& files,
                          const QSet<QString>& currentPaths,
                          [[maybe_unused]] const InventoryAliases& aliases,
                          const std::function<bool()>& rootStillSafe)
{
    // On a case-insensitive mount an old "Cache" is today's "cache": leave it.
    QSet<QString> current;
    for (const QString& path : currentPaths)
        current.insert(path.toCaseFolded());
    QStringList dirs;
    for (auto it = files.stale.constBegin(); it != files.stale.constEnd(); ++it) {
        const QString path = it.value().value(QStringLiteral("path")).toString();
        if (!files.disputed.contains(it.key()) && it.value().value(QStringLiteral("dir")).toBool()
            && !current.contains(path.toCaseFolded()))
            dirs.append(path);
    }
    sortDeepestFirst(dirs);
    for (const QString& path : std::as_const(dirs)) {
        if (!rootStillSafe())
            return;
#if defined(Q_OS_WIN)
        // A DOS short name can make a stale spelling land on a directory shipped today.
        bool missing = false;
        const QString resolved = resolvedWindowsPath(root.filePath(path), missing);
        const QString normalized = QDir::fromNativeSeparators(resolved);
        if (resolved.isEmpty() || !normalized.startsWith(aliases.resolvedRoot, Qt::CaseInsensitive)
            || aliases.current.contains(inventoryPathKey(resolved))
            || isProtectedInventoryPath(normalized.mid(aliases.resolvedRoot.size()) + QStringLiteral("/file")))
            continue;
#endif
        removeEmptyDir(root, path, "stale directory");
    }
}

void writeReconciledInventory(const QString& markerPath, QJsonObject& inventory, QJsonArray& depots,
                              const QJsonArray& pending, const std::function<bool()>& rootStillSafe)
{
    // Leave out the files this plugin rewrites after the download (steam_appid.txt, the
    // Online Fix / SteamFix files). Cleanup never touches them anyway, and Sprout checks
    // the size of every listed file: a rewritten steam_appid.txt ("480\n", 4 bytes
    // against Valheim's 7) showed "A game file has the wrong size" after every verify.
    for (qsizetype i = 0; i < depots.size(); ++i) {
        QJsonObject depot = depots.at(i).toObject();
        QJsonArray kept;
        for (const QJsonValue& entry : depot.value(QStringLiteral("files")).toArray()) {
            if (!isProtectedInventoryPath(entry.toObject().value(QStringLiteral("path")).toString()))
                kept.append(entry);
        }
        depot.insert(QStringLiteral("files"), kept);
        depots[i] = depot;
    }
    inventory.insert(QStringLiteral("depots"), depots);
    // Retry these hashes without treating their paths as part of any current manifest.
    if (!pending.isEmpty())
        inventory.insert(QStringLiteral("pending"), pending);
    const QByteArray bytes = QJsonDocument(inventory).toJson(QJsonDocument::Compact);
    QSaveFile marker(markerPath);
    if (!rootStillSafe() || isLinkOrReparsePoint(QFileInfo(markerPath))
        || !marker.open(QIODevice::WriteOnly)
        || marker.write(bytes) != bytes.size() || !marker.commit())
        qWarning().noquote() << "[steamidra] cannot write file inventory" << markerPath
                             << marker.errorString();
}

} // namespace

void reconcileInventory(const QString& installPath, QJsonObject inventory,
                        const std::function<void()>& checkCancelled,
                        const std::function<bool()>& beginCleanup)
{
    const QJsonArray otherOsFiles = inventory.take(QStringLiteral("otherOsFiles")).toArray();
    const QFileInfo install(QDir::cleanPath(installPath));
    const QString canonicalRoot = install.canonicalFilePath();
    if (!install.isDir() || canonicalRoot.isEmpty() || isLinkOrReparsePoint(install)) {
        qWarning().noquote() << "[steamidra] unsafe file inventory root" << installPath;
        return;
    }
    const auto rootStillSafe = [&]() {
        const QFileInfo current(install.absoluteFilePath());
        return !isLinkOrReparsePoint(current) && current.canonicalFilePath() == canonicalRoot;
    };
    const QDir root(canonicalRoot);
    const QString markerPath = root.filePath(QStringLiteral(".arachnel-steamidra-files"));
    QJsonArray oldDepots;
    QJsonArray oldPending;
    if (!readPreviousInventory(markerPath, inventory.value(QStringLiteral("appId")).toString(),
                               oldDepots, oldPending))
        return;

    QJsonArray depots =
        mergeInventoryDepots(inventory.value(QStringLiteral("depots")).toArray(), oldDepots);
    const auto currentPaths = currentInventoryPaths(depots, checkCancelled);
    auto files = collectStaleInventory(oldDepots, oldPending, currentPaths, checkCancelled);
    InventoryAliases aliases;
#if defined(Q_OS_WIN)
    if (!resolveInventoryAliases(root, canonicalRoot, depots, files, checkCancelled, aliases))
        return;
#endif
    QJsonArray pending;
    const auto removals = prepareStaleRemovals(root, files, aliases, checkCancelled, pending);

    // Cancellation can win while preparing candidates, before either files or the marker change.
    checkCancelled();
    if (!beginCleanup())
        throw std::runtime_error("Cancelled");

    removePreparedStaleFiles(root, removals, rootStillSafe, pending);
    removeOtherOsLeftovers(root, otherOsFiles, depots, rootStillSafe, checkCancelled);
    // Last, so a directory the steps above emptied goes too.
    removeEmptyStaleDirs(root, files, currentPaths, aliases, rootStillSafe);
    writeReconciledInventory(markerPath, inventory, depots, pending, rootStillSafe);
}

namespace {

QString sanitizeInstallDir(const QString& title, const QString& appid)
{
    QString s;
    for (QChar c : title) {
        if (c.isLetterOrNumber() || c == QLatin1Char('-') || c == QLatin1Char('_') || c == QLatin1Char(' '))
            s.append(c);
    }
    s = s.trimmed().remove(QLatin1Char(' '));
    if (s.isEmpty())
        s = QStringLiteral("App%1").arg(appid);
    return s.left(40);
}

} // namespace

QString findSteamPath(const PluginSettings& settings)
{
    if (!settings.steamPath.isEmpty() && steamLooksValid(settings.steamPath))
        return settings.steamPath;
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
        if (ok != ERROR_SUCCESS)
            return {};
        return QString::fromWCharArray(buf).trimmed().replace(QLatin1Char('\\'), QLatin1Char('/'));
    };
    for (const QString& p :
         {fromReg(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath"),
          fromReg(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath")}) {
        if (!p.isEmpty() && steamLooksValid(p))
            return p;
    }
#endif
    const QString home = QDir::homePath();
    const QStringList cands = {
        home + QStringLiteral("/.steam/steam"),
        home + QStringLiteral("/.local/share/Steam"),
        QStringLiteral("C:/Program Files (x86)/Steam"),
        QStringLiteral("D:/Steam"),
    };
    for (const QString& c : cands) {
        if (steamLooksValid(c))
            return c;
    }
    return {};
}

namespace {

bool validAddonTarget(const QDir& root, const QString& relative)
{
    if (!isInventoryPath(relative) || relative.startsWith(QStringLiteral(".arachnel-"), Qt::CaseInsensitive))
        return false;
    QString path = root.absolutePath();
    for (const auto& part : relative.split(QLatin1Char('/'))) {
        path += QLatin1Char('/') + part;
        if (isLinkOrReparsePoint(QFileInfo(path)))
            return false;
    }
    return safeInstallFile(QFileInfo(path));
}

bool installStagedAddon(const QString& zipPath, const QDir& root)
{
    QTemporaryDir staging(root.absoluteFilePath(QStringLiteral(".arachnel-addon-XXXXXX")));
    if (!staging.isValid())
        return false;
    const QDir files(staging.filePath(QStringLiteral("files")));
    if (!files.mkpath(QStringLiteral(".")) || !extractZipToDir(QFileInfo(zipPath).absoluteFilePath(), files.path()))
        return false;
    QStringList paths;
    QDirIterator it(files.path(), QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString relative = files.relativeFilePath(it.next());
        if (isLinkOrReparsePoint(it.fileInfo()))
            return false;
        if (it.fileInfo().isDir())
            continue;
        if (!it.fileInfo().isFile() || !validAddonTarget(root, relative))
            return false;
        paths.append(relative);
    }

    // Keep backups until every replacement has succeeded.
    QVector<QPair<QString, QString>> applied;
    for (const auto& relative : paths) {
        const QString dest = root.absoluteFilePath(relative);
        const QString backup = QFileInfo::exists(dest)
            ? staging.filePath(QString::number(applied.size())) : QString();
        if (!QDir().mkpath(QFileInfo(dest).absolutePath())
            || (!backup.isEmpty() && !QFile::copy(dest, backup))
            || !copyInstallFile(files.filePath(relative), dest))
            break;
        applied.append({dest, backup});
    }
    if (applied.size() == paths.size())
        return !paths.isEmpty();
    for (auto i = applied.crbegin(); i != applied.crend(); ++i) {
        if (!(i->second.isEmpty() ? QFile::remove(i->first) : copyInstallFile(i->second, i->first)))
            staging.setAutoRemove(false);
    }
    if (!staging.autoRemove())
        qWarning() << "Add-on rollback incomplete; backups retained in" << staging.path();
    return false;
}

} // namespace

bool installAddonZip(const QString& zipPath, const QString& destPath, QString* errorOut)
{
    if (!QFileInfo::exists(zipPath)) {
        if (errorOut)
            *errorOut = QStringLiteral("Add-on archive not found");
        return false;
    }
    if (destPath.trimmed().isEmpty() || !QDir(destPath).exists()) {
        if (errorOut)
            *errorOut = QStringLiteral("Game install path missing");
        return false;
    }
    if (zipPath.endsWith(QStringLiteral(".zip"), Qt::CaseInsensitive)) {
        if (!installStagedAddon(zipPath, QDir(destPath))) {
            if (errorOut)
                *errorOut = QStringLiteral("Failed to extract add-on zip");
            return false;
        }
        return true;
    }
    const QString destFile = destPath + QLatin1Char('/') + QFileInfo(zipPath).fileName();
    if (!validAddonTarget(QDir(destPath), QFileInfo(zipPath).fileName())
        || !copyInstallFile(zipPath, destFile)) {
        if (errorOut)
            *errorOut = QStringLiteral("Failed to copy add-on file");
        return false;
    }
    return true;
}

namespace {

QStringList trimmedAddonIds(const QStringList& selectedAddonIds)
{
    QStringList addons;
    addons.reserve(selectedAddonIds.size());
    for (const QString& rawId : selectedAddonIds) {
        const QString id = rawId.trimmed();
        if (!id.isEmpty())
            addons.append(id);
    }
    return addons;
}

QString installDestination(const QString& targetPath, const PluginSettings& settings,
                           const QString& appid, const QString& title)
{
    const QString installdir = sanitizeInstallDir(title, appid);
    QString path = targetPath.trimmed();
    path.replace(QLatin1Char('\\'), QLatin1Char('/'));
    if (!path.isEmpty())
        return path;
    if (!settings.libraryFolder.isEmpty())
        return settings.libraryFolder + QStringLiteral("/%1-%2").arg(appid, installdir);
    const QString base = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation)
                         + QStringLiteral("/ArachnelGames");
    return base + QStringLiteral("/%1-%2").arg(appid, installdir);
}

void writeSteamPluginLua(const QString& steam, const QString& appid, const QString& lua)
{
    if (steam.isEmpty())
        return;
    QDir().mkpath(steam + QStringLiteral("/config/stplug-in"));
    QFile luaOut(steam + QStringLiteral("/config/stplug-in/%1.lua").arg(appid));
    if (luaOut.open(QIODevice::WriteOnly | QIODevice::Truncate))
        luaOut.write(lua.toUtf8());
}

QString installDepotOs(const PluginSettings& settings)
{
    const QString depotOs = settings.depotOs.trimmed();
    if (depotOs.isEmpty() || depotOs.compare(QStringLiteral("auto"), Qt::CaseInsensitive) == 0)
        return QStringLiteral("windows");
    return depotOs;
}

void reconcileDownloadedFiles(const QString& installPath, const QJsonObject& inventory,
                              const std::function<bool()>& shouldCancel, depotkit_control* ctrl,
                              const std::function<bool()>& beginCleanup)
{
    const auto checkCancelled = [&]() {
        if ((shouldCancel && shouldCancel()) || (ctrl && depotkit_is_cancelled(ctrl)))
            throw std::runtime_error("Cancelled");
    };
    checkCancelled();
    if (!inventory.isEmpty())
        reconcileInventory(installPath, inventory, checkCancelled, beginCleanup);
    checkCancelled();
}

OnlineFixResult embedInstallOnlineFix(
    const QString& installPath, const QString& appid, const QString& pluginRoot,
    const PluginSettings& settings, bool downloadAllDlc,
    const std::function<void(const arachnel::core::OwnedDownloadProgress&)>& onProgress)
{
    const QJsonObject settingsJson{{QStringLiteral("autoEmbedOnlineFix"), settings.autoEmbedOnlineFix},
                                   {QStringLiteral("onlineFixSourceDir"), settings.onlineFixSourceDir},
                                   {QStringLiteral("hasWorkshop"), true},
                                   {QStringLiteral("unlockAllDlc"), downloadAllDlc}};
    const OnlineFixResult fix = embedOnlineFix(installPath, appid, pluginRoot, settingsJson, false);
    if (!fix.ok && !fix.error.isEmpty()) {
        emitProgress(onProgress, 95, QStringLiteral("Online-Fix: %1").arg(fix.error),
                     QStringLiteral("warning"));
    }
    return fix;
}

QJsonObject installLaunchPayload(const ResolvedLaunchExe& resolved, const QString& appid)
{
    if (resolved.path.isEmpty()) {
        return {{QStringLiteral("type"), QStringLiteral("steam")},
                {QStringLiteral("uri"), QStringLiteral("steam://rungameid/%1").arg(appid)}};
    }
    QJsonObject launch{{QStringLiteral("type"), QStringLiteral("exe")},
                       {QStringLiteral("path"), resolved.path},
                       {QStringLiteral("source"), resolved.source}};
    if (!resolved.workingDirectory.isEmpty())
        launch.insert(QStringLiteral("workingDirectory"), resolved.workingDirectory);
    if (!resolved.arguments.isEmpty())
        launch.insert(QStringLiteral("arguments"), QJsonArray::fromStringList(resolved.arguments));
    return launch;
}

void writeInstallMarker(const QString& installPath, const QString& appid, const QJsonObject& launch,
                        const QVector<SteamLaunchOption>& options, const QSet<QString>& selectedDlc,
                        const QMap<QString, QString>& manifests, const OnlineFixResult& fix,
                        QJsonObject& onlineFix)
{
    QFile marker(installPath + QStringLiteral("/.arachnel-steamidra"));
    QJsonObject payload{{QStringLiteral("appid"), appid},
                        {QStringLiteral("mode"), QStringLiteral("depotkit")},
                        {QStringLiteral("launch"), launch}};
    if (!options.isEmpty()) {
        QJsonArray rows;
        for (const auto& opt : options) {
            rows.append(QJsonObject{{QStringLiteral("id"), opt.id},
                                    {QStringLiteral("title"), opt.title},
                                    {QStringLiteral("path"), opt.path},
                                    {QStringLiteral("workingDirectory"), opt.workingDirectory},
                                    {QStringLiteral("arguments"), QJsonArray::fromStringList(opt.arguments)},
                                    {QStringLiteral("type"), opt.type},
                                    {QStringLiteral("isDefault"), opt.isDefault}});
        }
        payload.insert(QStringLiteral("launchOptions"), rows);
    }
    QJsonArray selectedDlcArr;
    for (const QString& id : selectedDlc)
        selectedDlcArr.append(id);
    payload.insert(QStringLiteral("selectedDlc"), selectedDlcArr);
    QJsonObject manifestsObj;
    for (auto it = manifests.begin(); it != manifests.end(); ++it)
        manifestsObj.insert(it.key(), it.value());
    if (!manifestsObj.isEmpty())
        payload.insert(QStringLiteral("manifests"), manifestsObj);
    if (fix.embedded) {
        const QJsonObject of{{QStringLiteral("embedded"), true},
                             {QStringLiteral("epic"), fix.epic},
                             {QStringLiteral("targets"), QJsonArray::fromStringList(fix.targets)}};
        payload.insert(QStringLiteral("onlineFix"), of);
        onlineFix = of;
    }
    // The game files are in place either way, so a failed write does not fail the install;
    // launch falls back to resolving the executable again. Say so in the log.
    if (!saveInstallMarker(marker.fileName(), payload))
        qWarning().noquote() << "[steamidra] cannot write install marker" << marker.fileName();
}

} // namespace

InstallPipelineResult runInstallPipeline(
    const QString& pluginRoot, const QString& appid, const QString& title, const QString& targetPath,
    const PluginSettings& settings, bool force, const QStringList& selectedAddonIds,
    const std::function<void(const arachnel::core::OwnedDownloadProgress&)>& onProgress,
    const std::function<bool()>& shouldCancel, depotkit_control* downloadCtrl,
    const std::function<bool()>& beginCleanup)
{
    return runInstallPipeline(pluginRoot, appid, title, targetPath, settings, force, selectedAddonIds,
                              onProgress, shouldCancel, downloadCtrl, beginCleanup,
                              {httpGet, httpGetJsonBytes, depotkit_download});
}

InstallPipelineResult runInstallPipeline(
    const QString& pluginRoot, const QString& appid, const QString& title, const QString& targetPath,
    const PluginSettings& settings, bool force, const QStringList& selectedAddonIds,
    const std::function<void(const arachnel::core::OwnedDownloadProgress&)>& onProgress,
    const std::function<bool()>& shouldCancel, depotkit_control* downloadCtrl,
    const std::function<bool()>& beginCleanup, const InstallPipelineServices& services)
{
    InstallPipelineResult result;
    try {
        const QString app = appid.trimmed();
        if (!QRegularExpression(QStringLiteral("\\A[0-9]+\\z")).match(app).hasMatch())
            throw std::runtime_error("Invalid Steam App ID");
        const QStringList addons = trimmedAddonIds(selectedAddonIds);

        const QString steam = findSteamPath(settings);
        const QString installPath = installDestination(targetPath, settings, app, title);
        ensureInjectBestEffort(steam, pluginRoot);

        QTemporaryDir staging;
        if (!staging.isValid())
            throw std::runtime_error("Cannot create staging directory");

        emitProgress(onProgress, 0, QStringLiteral("Getting game info…"));
        QString lua = fetchLua(app, settings, staging.path(), onProgress, services.relayGet);
        LuaParsed parsed = parseLua(lua);
        // Local *.manifest from Ryuu are required: anonymous Steam returns 401 without
        // -manifestfile. Staging filenames override any lua setManifestid pins.
        adoptStagingManifests(staging.path(), parsed);
        const QSet<QString> selectedDlc = selectedDlcAppIds(addons);
        // Any selected DLC → keep all lua depots. steamcmd dlcappid maps are incomplete
        // (Isaac kept only 250902-250911 and skipped Afterbirth/etc.). Valheim's public
        // steamcmd payload has no dlcappid rows, so steam-1620250 cannot be mapped and
        // this branch is what actually starts the DLC download.
        const bool downloadAllDlc = settings.includeDlc || !selectedDlc.isEmpty();
        filterPrimaryDepots(app, parsed, downloadAllDlc, selectedDlc, services.steamInfoGet);
        if (const auto learnedKeys = learnedDepotKeyOverrides(settings, parsed.depots);
            !learnedKeys.isEmpty())
            applyDepotKeyOverrides(parsed, lua, learnedKeys);
        writeSteamPluginLua(steam, app, lua);

        qInfo().noquote() << "[steamidra] depots" << parsed.depots.keys().join(QLatin1Char(','))
                          << "selectedDlc" << selectedDlc.values().join(QLatin1Char(','))
                          << "downloadAllDlc" << downloadAllDlc;

        emitProgress(onProgress, 1,
                     force ? QStringLiteral("Updating…") : QStringLiteral("Downloading..."));
        const QString depotOs = installDepotOs(settings);
        QDir().mkpath(installPath);
        const auto mutex = installMutex(installPath);
        QMutexLocker installLock(mutex.data());
        const QDir destination(installPath);
        QJsonArray previous, pending;
        if (!readPreviousInventory(destination.filePath(QStringLiteral(".arachnel-steamidra-files")),
                                   app, previous, pending))
            throw std::runtime_error("Invalid or conflicting install inventory");
        QFile marker(destination.filePath(QStringLiteral(".arachnel-steamidra")));
        if (isLinkOrReparsePoint(QFileInfo(marker)))
            throw std::runtime_error("Unsafe install marker");
        if (QFileInfo(marker).isFile()) {
            if (!marker.open(QIODevice::ReadOnly))
                throw std::runtime_error("Cannot read install marker");
            const auto document = QJsonDocument::fromJson(marker.readAll());
            if (!document.isObject() || marker.error() != QFileDevice::NoError)
                throw std::runtime_error("Invalid install marker");
            const QString owner = document.object().value(QStringLiteral("appid")).toVariant().toString();
            marker.close();
            if (!owner.isEmpty() && owner != app)
                throw std::runtime_error("Install folder belongs to another game");
        }
        const auto runDownload = [&]() {
            return runDepotkit(app, parsed, installPath, staging.path(), depotOs, force,
                               onProgress, shouldCancel, downloadCtrl, services.download);
        };
        QJsonObject inventory;
        try {
            inventory = runDownload();
        } catch (const DepotKeyError& keyError) {
            // Relay Lua keys occasionally point at the wrong depot or a stale key
            // (Cities: Skylines II Park Adventures depot 4544310). Refresh the affected
            // keys from the fallback store and retry once; completed chunks are reused.
            const auto overrides =
                fetchDepotKeyOverrides(settings, parsed.depots, services.relayGet);
            if (applyDepotKeyOverrides(parsed, lua, overrides) == 0)
                throw;
            qWarning().noquote() << "[steamidra] depot key rejected (" << keyError.what()
                                 << "), retrying with updated key(s)";
            emitProgress(onProgress, 1, QStringLiteral("Depot key updated. Retrying download."),
                         QStringLiteral("starting"));
            writeSteamPluginLua(steam, app, lua);
            inventory = runDownload();
            rememberDepotKeyOverrides(settings, overrides);
        }
        reconcileDownloadedFiles(installPath, inventory, shouldCancel, downloadCtrl, beginCleanup);

        const OnlineFixResult fix =
            embedInstallOnlineFix(installPath, app, pluginRoot, settings, downloadAllDlc, onProgress);
        const ResolvedLaunchExe resolved = resolveInstallLaunch(installPath, app, services.steamInfoGet);
        const auto options = collectLaunchOptions(installPath, app, services.steamInfoGet);
        const QJsonObject launch = installLaunchPayload(resolved, app);
        writeInstallMarker(installPath, app, launch, options, selectedDlc, parsed.manifests, fix,
                           result.onlineFix);

        qInfo().noquote() << "[steamidra] installed" << app << "force" << force
                          << "manifests" << parsed.manifests.keys().join(QLatin1Char(','));
        emitProgress(onProgress, 100, QStringLiteral("Installed"), QStringLiteral("completed"));
        result.ok = true;
        result.installPath = installPath;
        result.mode = QStringLiteral("depotkit");
        result.launch = launch;
        return result;
    } catch (const std::exception& ex) {
        result.ok = false;
        result.error = QString::fromUtf8(ex.what());
        return result;
    }
}

} // namespace steamidra
