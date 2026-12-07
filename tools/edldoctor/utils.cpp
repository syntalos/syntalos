/*
 * Copyright (C) 2026 Matthias Klumpp <matthias@tenstral.net>
 *
 * Licensed under the GNU Lesser General Public License Version 3
 *
 * This library is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published by
 * the Free Software Foundation, either version 3 of the license, or
 * (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this library.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "utils.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLocale>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <unistd.h>

namespace fs = std::filesystem;

namespace EdlDoctor
{

std::unexpected<Error> cancelledError()
{
    return std::unexpected(Error(QStringLiteral("Cancelled."), true));
}

std::expected<void, QString> syncToDisk(const QString &path)
{
    const auto fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return std::unexpected(
            QStringLiteral("Unable to open %1: %2").arg(path, QString::fromUtf8(std::strerror(errno))));
    const auto ret = ::fsync(fd);
    const auto err = errno;
    ::close(fd);
    if (ret != 0)
        return std::unexpected(
            QStringLiteral("Unable to write %1 to disk: %2").arg(path, QString::fromUtf8(std::strerror(err))));
    return {};
}

std::expected<QString, QString> transferPlainFile(const QString &src, const QString &destDir, bool copy)
{
    const auto dst = QDir(destDir).filePath(QFileInfo(src).fileName());
    if (QFileInfo::exists(dst))
        return std::unexpected(QStringLiteral("%1 already exists.").arg(dst));
    if (!copy) {
        std::error_code ec;
        fs::rename(src.toStdString(), dst.toStdString(), ec);
        if (!ec) {
            for (const auto &dir : {destDir, QFileInfo(src).absolutePath()}) {
                if (auto r = syncToDisk(dir); !r)
                    return std::unexpected(r.error());
            }
            return QString();
        }
        if (ec != std::errc::cross_device_link)
            return std::unexpected(
                QStringLiteral("Unable to move %1: %2").arg(src, QString::fromStdString(ec.message())));
    }
    if (!QFile::copy(src, dst) || QFileInfo(dst).size() != QFileInfo(src).size())
        return std::unexpected(QStringLiteral("Unable to copy %1 to %2.").arg(src, destDir));
    for (const auto &path : {dst, destDir}) {
        if (auto r = syncToDisk(path); !r)
            return std::unexpected(r.error());
    }
    if (!copy && !QFile::remove(src))
        return QStringLiteral("%1 was copied, but could not be removed.").arg(src);
    return QString();
}

QString formatBytes(qint64 bytes)
{
    return QLocale::system().formattedDataSize(bytes);
}

QString formatSeconds(qint64 msec)
{
    return QString::number(msec / 1000.0, 'f', 0);
}

} // namespace EdlDoctor
