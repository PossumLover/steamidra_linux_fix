#pragma once

#include "http_client.h"
#include "steam_launch.h"

namespace steamidra {

QVector<SteamLaunchOption> collectLaunchOptions(const QString& installPath, const QString& appid,
                                               const SteamInfoGet& get);

} // namespace steamidra
