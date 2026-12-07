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

#include "externaldata.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <unistd.h>

#include "sglx.h"

namespace fs = std::filesystem;

namespace EdlDoctor
{

const QList<const ExternalSource *> &externalSources()
{
    static const SglxSource sglx;
    static const QList<const ExternalSource *> sources{&sglx};
    return sources;
}

QString ExternalLink::dataDir() const
{
    return QDir(groupDir).filePath(dataDatasetName);
}

namespace
{

std::expected<void, Error> copyFileChecked(
    const QString &src,
    const QString &dst,
    qint64 expectedSize,
    const QString &expectedChecksum,
    QCryptographicHash::Algorithm checksumAlgorithm,
    qint64 &bytesDone,
    qint64 bytesTotal,
    const ProgressFn &progress)
{
    QFile in(src);
    if (!in.open(QIODevice::ReadOnly))
        return std::unexpected(QStringLiteral("Unable to read %1: %2").arg(src, in.errorString()));
    QFile out(dst);
    if (out.exists())
        return std::unexpected(QStringLiteral("%1 already exists.").arg(dst));
    if (!out.open(QIODevice::WriteOnly))
        return std::unexpected(QStringLiteral("Unable to write %1: %2").arg(dst, out.errorString()));

    QCryptographicHash hash(checksumAlgorithm);
    const bool checkHash = !expectedChecksum.isEmpty();
    QByteArray buf;
    while (!in.atEnd()) {
        buf = in.read(8 * 1024 * 1024);
        if (buf.isEmpty() && in.error() != QFileDevice::NoError)
            return std::unexpected(QStringLiteral("Unable to read %1: %2").arg(src, in.errorString()));
        if (out.write(buf) != buf.size())
            return std::unexpected(QStringLiteral("Unable to write %1: %2").arg(dst, out.errorString()));
        if (checkHash)
            hash.addData(buf);
        bytesDone += buf.size();
        if (progress && !progress(bytesDone, bytesTotal)) {
            out.close();
            out.remove();
            return cancelledError();
        }
    }
    if (!out.flush())
        return std::unexpected(QStringLiteral("Unable to write %1: %2").arg(dst, out.errorString()));
    if (::fsync(out.handle()) != 0)
        return std::unexpected(
            QStringLiteral("Unable to write %1 to disk: %2").arg(dst, QString::fromUtf8(std::strerror(errno))));
    out.close();
    if (out.error() != QFileDevice::NoError)
        return std::unexpected(QStringLiteral("Unable to write %1: %2").arg(dst, out.errorString()));

    const auto written = QFileInfo(dst).size();
    if (written != in.size() || (expectedSize >= 0 && written != expectedSize))
        return std::unexpected(QStringLiteral("The copy of %1 has the wrong size.").arg(src));
    if (checkHash && QString::fromLatin1(hash.result().toHex()) != expectedChecksum)
        return std::unexpected(QStringLiteral("The checksum of the copy of %1 does not match.").arg(src));
    return {};
}

} // namespace

std::expected<QString, Error> transferExternalData(
    const ExternalData &data,
    const QString &destDir,
    bool copy,
    bool verifyChecksums,
    const ProgressFn &progress)
{
    if (!QDir().mkpath(destDir))
        return std::unexpected(QStringLiteral("Unable to create %1.").arg(destDir));

    const auto dirName = QFileInfo(data.path).fileName();
    const auto destDataDir = QDir(destDir).filePath(dirName);
    if (QFileInfo::exists(destDataDir))
        return std::unexpected(QStringLiteral("%1 already exists.").arg(destDataDir));

    // rename the directory if it is on the same filesystem
    if (!copy) {
        std::error_code ec;
        fs::rename(data.path.toStdString(), destDataDir.toStdString(), ec);
        if (!ec) {
            for (const auto &dir : {destDir, QFileInfo(data.path).absolutePath()}) {
                if (auto r = syncToDisk(dir); !r)
                    return std::unexpected(r.error());
            }
            if (progress)
                progress(data.totalBytes, data.totalBytes);
            return QString();
        }
        if (ec != std::errc::cross_device_link)
            return std::unexpected(
                QStringLiteral("Unable to move %1: %2").arg(data.path, QString::fromStdString(ec.message())));
    }

    // copy all files, and check the data files against their recorded size and checksum
    QHash<QString, const ExternalFile *> knownFiles;
    for (const auto &f : data.files)
        knownFiles.insert(QFileInfo(f.path).absoluteFilePath(), &f);

    QStringList srcFiles;
    QDirIterator it(data.path, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while (it.hasNext())
        srcFiles.append(it.next());

    qint64 bytesTotal = 0;
    for (const auto &f : srcFiles)
        bytesTotal += QFileInfo(f).size();

    qint64 bytesDone = 0;
    const QDir srcRoot(data.path);
    // copy into a hidden directory that scanDirectory() skips, and rename it when the copy is complete
    const auto tmpDataDir = QDir(destDir).filePath(QStringLiteral(".%1.partial").arg(dirName));
    QDir(tmpDataDir).removeRecursively();
    for (const auto &src : srcFiles) {
        const auto dst = QDir(tmpDataDir).filePath(srcRoot.relativeFilePath(src));
        if (!QDir().mkpath(QFileInfo(dst).absolutePath()))
            return std::unexpected(QStringLiteral("Unable to create %1.").arg(QFileInfo(dst).absolutePath()));

        const auto knownFile = knownFiles.value(QFileInfo(src).absoluteFilePath(), nullptr);
        const auto expectedSize = knownFile != nullptr ? knownFile->expectedSize : -1;
        const auto expectedChecksum = (knownFile != nullptr && verifyChecksums) ? knownFile->checksum : QString();
        const auto algorithm = knownFile != nullptr ? knownFile->checksumAlgorithm : QCryptographicHash::Sha1;
        auto r = copyFileChecked(src, dst, expectedSize, expectedChecksum, algorithm, bytesDone, bytesTotal, progress);
        if (!r) {
            // remove the incomplete copy
            QDir(tmpDataDir).removeRecursively();
            return std::unexpected(r.error());
        }
    }

    // flush the copy to disk before renaming it
    QStringList copyDirs{tmpDataDir};
    QDirIterator dirIt(tmpDataDir, QDir::Dirs | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (dirIt.hasNext())
        copyDirs.append(dirIt.next());
    for (const auto &d : copyDirs) {
        if (auto r = syncToDisk(d); !r)
            return std::unexpected(r.error());
    }
    std::error_code renameEc;
    fs::rename(tmpDataDir.toStdString(), destDataDir.toStdString(), renameEc);
    if (renameEc)
        return std::unexpected(QStringLiteral("Unable to rename %1 to %2: %3")
                                   .arg(tmpDataDir, destDataDir, QString::fromStdString(renameEc.message())));
    if (auto r = syncToDisk(destDir); !r)
        return std::unexpected(r.error());

    // remove the original when moving, a failure to do so is only a warning
    if (!copy && !QDir(data.path).removeRecursively())
        return QStringLiteral("The data was copied, but %1 could not be removed completely.").arg(data.path);
    return QString();
}

} // namespace EdlDoctor
