#pragma once

#include "http_client.h"
#include "steam_launch.h"

namespace steamidra {

ResolvedLaunchExe resolveInstallLaunch(const QString& installPath, const QString& appid,
                                       const SteamInfoGet& get);
QVector<SteamLaunchOption> collectLaunchOptions(const QString& installPath, const QString& appid,
                                               const SteamInfoGet& get);

} // namespace steamidra
