#include "manifest_probe.h"

#include "http_client.h"
#include "install_files.h"
#include "zip_local.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QRegularExpression>

#include <algorithm>

namespace steamidra {

namespace {

constexpr qint64 kMaxMarkerBytes = 1024 * 1024;

QJsonObject installedManifests(const QString& installPath, const QString& appId, QString* reason)
{
    const QDir root(installPath);
    if (installPath.trimmed().isEmpty() || !root.exists()) {
        *reason = QStringLiteral("install path does not exist");
        return {};
    }
    const QString markerPath = root.filePath(QStringLiteral(".arachnel-steamidra"));
    const QFileInfo info(markerPath);
    if (!safeInstallFile(info) || !info.isFile() || info.size() > kMaxMarkerBytes) {
        *reason = QStringLiteral("install marker is missing or invalid");
        return {};
    }
    QFile marker(markerPath);
    if (!marker.open(QIODevice::ReadOnly)) {
        *reason = QStringLiteral("install marker is unreadable");
        return {};
    }
    QJsonParseError parseError{};
    const QJsonDocument doc = QJsonDocument::fromJson(marker.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        *reason = QStringLiteral("install marker is not valid JSON");
        return {};
    }
    const QJsonObject payload = doc.object();
    const QJsonValue owner = payload.value(QStringLiteral("appid"));
    if (!owner.isString() || owner.toString().trimmed() != appId) {
        *reason = QStringLiteral("install marker belongs to another app");
        return {};
    }
    const QJsonValue manifestsValue = payload.value(QStringLiteral("manifests"));
    if (!manifestsValue.isObject()) {
        *reason = QStringLiteral("install marker has no manifest IDs");
        return {};
    }
    const QJsonObject raw = manifestsValue.toObject();
    QJsonObject out;
    static const QRegularExpression digits(QStringLiteral("^\\d+$"));
    for (auto it = raw.begin(); it != raw.end(); ++it) {
        const QJsonValue value = it.value();
        if (!digits.match(it.key()).hasMatch() || !value.isString()
            || !digits.match(value.toString()).hasMatch()) {
            *reason = QStringLiteral("install marker has an invalid manifest ID");
            return {};
        }
        out.insert(it.key(), value.toString());
    }
    if (out.isEmpty()) {
        *reason = QStringLiteral("install marker has no manifest IDs");
        return {};
    }
    return out;
}

bool isZipDirectoryTail(const uint8_t* bytes, size_t size, size_t pos)
{
    if (pos >= size)
        return true;
    if (size - pos < 4)
        return false;
    const uint32_t magic = uint32_t(bytes[pos]) | (uint32_t(bytes[pos + 1]) << 8)
                           | (uint32_t(bytes[pos + 2]) << 16)
                           | (uint32_t(bytes[pos + 3]) << 24);
    // Central directory or end-of-central-directory record.
    return magic == 0x02014b50u || magic == 0x06054b50u;
}

QJsonObject remoteManifests(const QByteArray& raw, QString* reason)
{
    if (raw.isEmpty()) {
        *reason = QStringLiteral("manifest package is empty");
        return {};
    }
    static const QRegularExpression namePattern(
        QStringLiteral("^(\\d+)_(\\d+)\\.manifest$"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression digits(QStringLiteral("^\\d+$"));

    const auto* bytes = reinterpret_cast<const uint8_t*>(raw.constData());
    const size_t size = static_cast<size_t>(raw.size());
    size_t pos = 0;
    int sawLocal = 0;
    QJsonObject out;
    bool ok = true;
    while (pos < size) {
        ZipLocalView entry;
        if (!readZipLocal(bytes, size, pos, &entry)) {
            ok = isZipDirectoryTail(bytes, size, pos);
            break;
        }
        if (entry.nextPos <= pos) {
            ok = false;
            break;
        }
        ++sawLocal;
        const QString name = QString::fromUtf8(raw.constData() + static_cast<qsizetype>(entry.nameOff),
                                               static_cast<qsizetype>(entry.nameLen));
        const QString base = name.section(QLatin1Char('/'), -1);
        const QRegularExpressionMatch match = namePattern.match(base);
        if (match.hasMatch()) {
            const QString depot = match.captured(1);
            const QString manifest = match.captured(2);
            if (!digits.match(depot).hasMatch() || !digits.match(manifest).hasMatch()) {
                ok = false;
                break;
            }
            const auto existing = out.constFind(depot);
            if (existing != out.constEnd() && existing.value().toString() != manifest) {
                ok = false;
                break;
            }
            out.insert(depot, manifest);
        }
        pos = entry.nextPos;
    }
    if (!ok || sawLocal == 0 || out.isEmpty()) {
        *reason = QStringLiteral("manifest package could not be parsed");
        return {};
    }
    return out;
}

QByteArray packResult(const QString& result, const QJsonObject& installed,
                      const QJsonObject& remote, const QStringList& changed,
                      const QString& reason)
{
    QJsonObject out{{QStringLiteral("result"), result}};
    if (result == QStringLiteral("update"))
        out.insert(QStringLiteral("changedDepots"), QJsonArray::fromStringList(changed));
    out.insert(QStringLiteral("installed"), installed);
    out.insert(QStringLiteral("remote"), remote);
    if (!reason.isEmpty())
        out.insert(QStringLiteral("reason"), reason);
    return QJsonDocument(out).toJson(QJsonDocument::Compact);
}

} // namespace

QByteArray probeUpdateJson(const PluginSettings& settings, const QByteArray& requestJson,
                           const ManifestProbeGet& get)
{
    QJsonParseError parseError{};
    const QJsonDocument doc = QJsonDocument::fromJson(requestJson, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject())
        return packResult(QStringLiteral("error"), {}, {}, {}, QStringLiteral("invalid request JSON"));
    const QJsonObject request = doc.object();
    const QJsonValue appIdValue = request.value(QStringLiteral("appId"));
    const QJsonValue installPathValue = request.value(QStringLiteral("installPath"));
    static const QRegularExpression digits(QStringLiteral("^\\d+$"));
    const QString appId = appIdValue.isString() ? appIdValue.toString().trimmed() : QString();
    const QString installPath =
        installPathValue.isString() ? installPathValue.toString().trimmed() : QString();
    if (!digits.match(appId).hasMatch() || installPath.isEmpty())
        return packResult(QStringLiteral("error"), {}, {}, {},
                          QStringLiteral("request needs numeric appId and installPath"));

    QString reason;
    const QJsonObject installed = installedManifests(installPath, appId, &reason);
    if (installed.isEmpty())
        return packResult(QStringLiteral("unknown"), installed, {}, {}, reason);

    const QString relay = settings.relayBaseUrl.trimmed();
    if (relay.isEmpty())
        return packResult(QStringLiteral("error"), installed, {}, {},
                          QStringLiteral("relayBaseUrl is empty"));
    QMap<QString, QString> headers{{QStringLiteral("Accept"), QStringLiteral("*/*")}};
    if (!settings.relayClientToken.isEmpty())
        headers.insert(QStringLiteral("X-Arachnel-Token"), settings.relayClientToken);
    QString fetchError;
    const QString url = QStringLiteral("%1/v1/download/%2?file_type=manifest").arg(relay, appId);
    const QByteArray raw = get(url, 120000, headers, &fetchError);
    if (raw.isEmpty()) {
        return packResult(QStringLiteral("error"), installed, {}, {},
                          fetchError.isEmpty() ? QStringLiteral("manifest fetch failed") : fetchError);
    }
    reason.clear();
    const QJsonObject remote = remoteManifests(raw, &reason);
    if (remote.isEmpty())
        return packResult(QStringLiteral("error"), installed, {}, {}, reason);

    QStringList overlap;
    QStringList changed;
    for (auto it = installed.begin(); it != installed.end(); ++it) {
        const auto remoteIt = remote.constFind(it.key());
        if (remoteIt == remote.constEnd())
            continue;
        overlap.append(it.key());
        if (remoteIt.value().toString() != it.value().toString())
            changed.append(it.key());
    }
    if (overlap.isEmpty())
        return packResult(QStringLiteral("unknown"), installed, remote, {},
                          QStringLiteral("no overlapping depots"));
    std::sort(overlap.begin(), overlap.end());
    std::sort(changed.begin(), changed.end());
    if (!changed.isEmpty())
        return packResult(QStringLiteral("update"), installed, remote, changed, {});
    return packResult(QStringLiteral("up_to_date"), installed, remote, {}, {});
}

} // namespace steamidra
