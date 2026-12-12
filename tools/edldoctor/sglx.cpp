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

#include "sglx.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QRegularExpression>
#include <algorithm>

using namespace Syntalos;

namespace EdlDoctor
{

namespace
{

// name the SpikeGLX Remote module gives its dataset by default
constexpr auto REMOTE_DEFAULT_NAME = "spikeglx-remote";

/**
 * Read the key-value pairs of a SpikeGLX .meta file.
 */
std::expected<QHash<QString, QString>, QString> readSglxMeta(const QString &fname)
{
    QFile f(fname);
    if (!f.open(QIODevice::ReadOnly))
        return std::unexpected(QStringLiteral("Unable to read %1: %2").arg(fname, f.errorString()));

    // SpikeGLX writes "key=value" lines with Windows line endings; table entries start with a '~'
    QHash<QString, QString> meta;
    while (!f.atEnd()) {
        const auto line = QString::fromUtf8(f.readLine()).trimmed();
        const auto sep = line.indexOf(QLatin1Char('='));
        if (sep <= 0)
            continue;
        meta.insert(line.left(sep), line.mid(sep + 1));
    }
    return meta;
}

} // namespace

QString SglxSource::id() const
{
    return QStringLiteral("spikeglx");
}

QString SglxSource::name() const
{
    return QStringLiteral("SpikeGLX");
}

std::expected<std::optional<ExternalData>, QString> SglxSource::readDataDir(const QString &dir) const
{
    static const QRegularExpression runDirRe(QStringLiteral("^(.+)_g(\\d+)$"));
    const QFileInfo dirInfo(dir);
    const auto match = runDirRe.match(dirInfo.fileName());
    if (!match.hasMatch())
        return std::nullopt;

    ExternalData run;
    run.source = this;
    run.path = dirInfo.absoluteFilePath();
    run.name = match.captured(1);
    run.sequence = match.captured(2).toInt();

    // data files are in the run directory itself (NI-DAQ, OneBox), or in a folder per probe
    QStringList metaFiles;
    QDirIterator it(run.path, {QStringLiteral("*.meta")}, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext())
        metaFiles.append(it.next());
    if (metaFiles.isEmpty())
        return std::nullopt;
    metaFiles.sort();

    bool filesMissing = false;
    static const QRegularExpression streamRe(QStringLiteral("_t[0-9cat]+\\.(.+)\\.meta$"));
    for (const auto &metaPath : metaFiles) {
        const auto meta = readSglxMeta(metaPath);
        if (!meta)
            return std::unexpected(meta.error());

        // the collection ID and dataset name are the same in all files of a run that Syntalos controlled
        if (run.collectionId.isEmpty()) {
            run.collectionId = meta->value(QStringLiteral("rmt_sy_collection_id")).toLower();
            run.datasetName = meta->value(QStringLiteral("rmt_sy_dataset_name"));
        }

        const auto binPath = metaPath.chopped(QLatin1StringView(".meta").size()) + QStringLiteral(".bin");
        const QFileInfo binInfo(binPath);
        if (!binInfo.isFile()) {
            filesMissing = true;
            continue;
        }
        ExternalFile file;
        file.path = binPath;
        file.size = binInfo.size();
        file.expectedSize = meta->value(QStringLiteral("fileSizeBytes"), QStringLiteral("-1")).toLongLong();
        file.checksum = meta->value(QStringLiteral("fileSHA1")).toLower();
        const auto sm = streamRe.match(QFileInfo(metaPath).fileName());
        file.label = sm.hasMatch() ? sm.captured(1) : QString();
        run.files.append(file);
        run.totalBytes += file.size;
    }
    run.complete = !run.files.isEmpty() && !filesMissing && std::ranges::all_of(run.files, [](const ExternalFile &f) {
        return f.expectedSize >= 0 && f.size == f.expectedSize;
    });

    // SpikeGLX writes the errors of a run into a file next to the run directory
    const auto errorsFile = QDir(dirInfo.absolutePath()).filePath(run.name + QStringLiteral(".errors.txt"));
    if (QFileInfo(errorsFile).isFile())
        run.auxFiles.append({errorsFile, QStringLiteral("txt"), QStringLiteral("SpikeGLX error log")});

    return run;
}

bool SglxSource::isModuleDataset(const EDLDataset &dset) const
{
    return dset.attributes().contains("spikeglx_version");
}

QString SglxSource::recordingName(const EDLDataset &dset) const
{
    const auto attrs = dset.attributes();
    const auto it = attrs.find("remote_run_name");
    if (it == attrs.end())
        return {};
    return QString::fromStdString(it->second.get<std::string>().value_or(std::string{}));
}

QString SglxSource::groupNameFor(const QString &datasetName) const
{
    if (datasetName == QLatin1StringView(REMOTE_DEFAULT_NAME))
        return QStringLiteral("spikeglx");
    return QStringLiteral("spikeglx-") + datasetName;
}

QString SglxSource::nameInGroupFor(const QString &datasetName) const
{
    if (datasetName == QLatin1StringView(REMOTE_DEFAULT_NAME))
        return QStringLiteral("sglx-remote");
    return datasetName;
}

QString SglxSource::dataDatasetNameFor(const QString &) const
{
    return QStringLiteral("sglx-data");
}

MetaStringMap SglxSource::dataAttributes(
    const ExternalLink &link,
    const QList<ExternalData> &data,
    const QString &moduleDatasetDir) const
{
    MetaStringMap attrs;
    attrs["run_name"] = data.first().name.toStdString();
    attrs["remote_ctl_dataset"] = link.nameInGroup.toStdString();

    // map the name of each stream to the sample count file the module wrote for it
    const auto syncSuffix = QStringLiteral("-samplecount.tsync");
    MetaStringMap syncFiles;
    const auto fileNames = QDir(moduleDatasetDir).entryList({QLatin1Char('*') + syncSuffix}, QDir::Files, QDir::Name);
    for (const auto &fname : fileNames)
        syncFiles[fname.chopped(syncSuffix.size()).toStdString()] = fname.toStdString();
    if (!syncFiles.empty())
        attrs["sync_files"] = syncFiles;
    return attrs;
}

} // namespace EdlDoctor
