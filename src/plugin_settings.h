#pragma once

#include <QJsonObject>
#include <QString>

namespace steamidra {

inline constexpr auto kDefaultRelayBase = "https://ryuu.badkiko.ru";
inline constexpr auto kDefaultCatalogUrl = "https://ryuu.badkiko.ru/v1/catalog";
// Fresh fallback key store used only to repair a depot key that the relay Lua gets wrong.
inline constexpr auto kDefaultDepotKeysUrl = "https://api.993499094.xyz/depotkeys.json";

struct PluginSettings {
    QString relayBaseUrl = QString::fromUtf8(kDefaultRelayBase);
    QString relayClientToken;
    QString manifestCatalogUrl = QString::fromUtf8(kDefaultCatalogUrl);
    QString depotKeysUrl = QString::fromUtf8(kDefaultDepotKeysUrl);
    double manifestCatalogTtlMinutes = 5.0;
    QString steamPath;
    QString libraryFolder;
    QString depotOs = QStringLiteral("windows");
    bool includeDlc = false;
    bool autoEmbedOnlineFix = true;
    bool onlineFixOnWeakMultiplayer = false;
    QString onlineFixSourceDir;
    QString settingsPath;
};

PluginSettings loadPluginSettings(const QString& settingsFilePath);
qint64 catalogTtlSeconds(const PluginSettings& s);

} // namespace steamidra
