#pragma once

#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

namespace steamidra {

inline bool insideInstall(const QString& installPath, const QString& path)
{
    if (installPath.isEmpty() || !QDir::isAbsolutePath(path))
        return false;
    const QString root = QDir(installPath).canonicalPath();
    const QString target = QFileInfo(path).canonicalFilePath();
    if (root.isEmpty() || target.isEmpty())
        return false;
    const QString relative = QDir(root).relativeFilePath(target);
    return QDir::isRelativePath(relative) && relative != QStringLiteral("..")
           && !relative.startsWith(QStringLiteral("../"));
}

inline bool safeInstallFile(const QFileInfo& info)
{
    return !info.isSymLink() && !info.isJunction() && (!info.exists() || info.isFile());
}

inline bool saveInstallMarker(const QString& path, const QJsonObject& payload)
{
    if (!safeInstallFile(QFileInfo(path)))
        return false;
    const auto bytes = QJsonDocument(payload).toJson(QJsonDocument::Indented);
    QSaveFile output(path);
    return output.open(QIODevice::WriteOnly) && output.write(bytes) == bytes.size()
           && output.commit();
}

inline bool copyInstallFile(const QString& src, const QString& dst)
{
    if (!QFileInfo(src).isFile() || !safeInstallFile(QFileInfo(dst)))
        return false;
    if (QFileInfo(src) == QFileInfo(dst))
        return true;
    QFile source(src);
    QSaveFile output(dst);
    if (!source.open(QIODevice::ReadOnly) || !output.open(QIODevice::WriteOnly))
        return false;
    while (!source.atEnd()) {
        const auto chunk = source.read(256 * 1024);
        if (chunk.isEmpty() || output.write(chunk) != chunk.size())
            return false;
    }
    return source.error() == QFileDevice::NoError && source.pos() == source.size()
           && output.commit();
}

} // namespace steamidra
