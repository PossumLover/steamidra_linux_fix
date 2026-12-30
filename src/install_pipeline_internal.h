#pragma once

#include "http_client.h"
#include "install_pipeline.h"

#include <QHash>
#include <QSet>

#include <functional>
#include <stdexcept>

class QDir;
class QJsonArray;

namespace steamidra {

// The downloader decrypted a chunk with the wrong key: the Lua key for that depot is bad.
class DepotKeyError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct LuaParsed {
    QMap<QString, QString> depots;
    QMap<QString, QString> manifests;
    // Steam's lowercase per-depot config.oslist; absent or empty means shared.
    QHash<QString, QString> depotOsList;
};

void filterPrimaryDepots(const QString& appid, LuaParsed& parsed, bool includeAllDlc,
                         const QSet<QString>& selectedDlcAppIds,
                         const SteamInfoGet& get = httpGetJsonBytes);
void removeOtherOsLeftovers(const QDir& root, const QJsonArray& otherOsFiles,
                            const QJsonArray& depots, const std::function<bool()>& rootStillSafe,
                            const std::function<void()>& checkCancelled);
void reconcileInventory(const QString& installPath, QJsonObject inventory,
                        const std::function<void()>& checkCancelled,
                        const std::function<bool()>& beginCleanup);
using DepotkitDownload = std::function<decltype(depotkit_download)>;
struct InstallPipelineServices {
    SteamInfoGet relayGet;
    SteamInfoGet steamInfoGet;
    DepotkitDownload download;
};

InstallPipelineResult runInstallPipeline(
    const QString& pluginRoot, const QString& appid, const QString& title, const QString& targetPath,
    const PluginSettings& settings, bool force, const QStringList& selectedAddonIds,
    const std::function<void(const arachnel::core::OwnedDownloadProgress&)>& onProgress,
    const std::function<bool()>& shouldCancel, depotkit_control* downloadCtrl,
    const std::function<bool()>& beginCleanup, const InstallPipelineServices& services);

QJsonObject runDepotkit(
    const QString& appid, const LuaParsed& parsed, const QString& dest, const QString& staging,
    const QString& depotOs, bool forceUpdate,
    const std::function<void(const arachnel::core::OwnedDownloadProgress&)>& onProgress,
    const std::function<bool()>& shouldCancel, depotkit_control* externalCtrl,
    const DepotkitDownload& download = depotkit_download);

} // namespace steamidra
