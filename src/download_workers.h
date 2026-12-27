#pragma once

#include <QFile>
#include <QFileInfo>
#include <QString>

#if defined(Q_OS_LINUX)
#  include <sys/stat.h>
#  include <sys/sysmacros.h>
#endif

namespace steamidra {

#if defined(Q_OS_LINUX)
// Each worker can write to a different file. Keep some network overlap without
// making a mechanical drive seek between dozens of simultaneous chunk writes.
inline int downloadWorkersForDevice(const QString& device)
{
    // Partitions share the parent disk's request queue.
    const QString disk = QFile::exists(device + QStringLiteral("/partition"))
        ? QFileInfo(device).canonicalPath() : device;
    QFile rotational(disk + QStringLiteral("/queue/rotational"));
    return rotational.open(QIODevice::ReadOnly) && rotational.readLine().trimmed() == "1" ? 4 : 24;
}
#endif

inline int downloadWorkersForPath(const QByteArray& path)
{
#if defined(Q_OS_LINUX)
    struct stat info {};
    if (::stat(path.constData(), &info) == 0) {
        const QString device = QStringLiteral("/sys/dev/block/%1:%2")
                                   .arg(major(info.st_dev)).arg(minor(info.st_dev));
        return downloadWorkersForDevice(device);
    }
#else
    Q_UNUSED(path)
#endif
    // Preserve the existing limit for SSDs and unknown storage.
    return 24;
}

} // namespace steamidra
