#pragma once

#include "http_client.h"
#include "steam_launch.h"

namespace steamidra {

ResolvedLaunchExe resolveInstallLaunch(const QString& installPath, const QString& appid,
                                       const SteamInfoGet& get, const QString& depotOs = {});
ResolvedLaunchExe defaultLaunch(const QVector<SteamLaunchOption>& options);
QVector<SteamLaunchOption> collectLaunchOptions(const QString& installPath, const QString& appid,
                                               const SteamInfoGet& get, const QString& depotOs = {});

} // namespace steamidra
