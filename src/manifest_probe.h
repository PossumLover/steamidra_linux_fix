#pragma once

#include "http_client.h"
#include "plugin_settings.h"

#include <QByteArray>
#include <QMap>
#include <QString>

#include <functional>

namespace steamidra {

using ManifestProbeGet = std::function<QByteArray(
    const QString&, int, const QMap<QString, QString>&, QString*)>;

/**
 * Compare the manifest IDs recorded in <installPath>/.arachnel-steamidra against the relay's
 * manifest ZIP for request.appId. Safe to call from a worker thread; network failures are
 * reported as "error" and never as "update".
 */
QByteArray probeUpdateJson(const PluginSettings& settings, const QByteArray& requestJson,
                           const ManifestProbeGet& get = httpGet);

} // namespace steamidra
