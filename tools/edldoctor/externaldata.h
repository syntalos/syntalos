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

#pragma once

#include <QCryptographicHash>
#include <QList>
#include <QString>
#include <expected>
#include <optional>

#include "datactl/edlstorage.h"
#include "utils.h"

/*
 * External data is data that other software recorded while a Syntalos module controlled it,
 * e.g. the recordings of SpikeGLX. The module writes a dataset of its own into the EDL collection,
 * and the other software stores the ID of the collection and the name of that dataset with its data.
 * EDL Doctor uses these two values to find the dataset that external data belongs to, and
 * combines both in one EDL group.
 *
 * Everything that is specific to one kind of external data is in an ExternalSource.
 * To support another kind, implement that class and add it to externalSources().
 */

namespace EdlDoctor
{

class ExternalSource;

/**
 * A data file of external data, with the size and checksum that the
 * other software recorded for it, if it recorded any.
 */
struct ExternalFile {
    QString path;
    QString label;            ///< what the file contains, e.g. the stream "imec0.ap"
    qint64 size = 0;          ///< size of the file on disk
    qint64 expectedSize = -1; ///< recorded size of the file, -1 if there is none
    QString checksum;         ///< recorded checksum of the file as lowercase hex string, empty if there is none
    QCryptographicHash::Algorithm checksumAlgorithm = QCryptographicHash::Sha1;
};

/**
 * A file outside the data directory that is kept with the data, e.g. a log.
 */
struct ExternalAuxFile {
    QString path;
    QString fileType; /// EDL file type, e.g. "txt"
    QString summary;
};

/**
 * One directory with external data.
 */
struct ExternalData {
    const ExternalSource *source = nullptr;
    QString path;
    QString name;              ///< name of the recording, e.g. the SpikeGLX run name
    int sequence = 0;          ///< position among the directories of one recording
    QString collectionId;      ///< ID of the EDL collection the data was recorded for
    QString datasetName;       ///< name of the dataset of the module that controlled the recording
    qint64 totalBytes = 0;     ///< size of the data
    bool complete = false;     ///< all data files exist and have the size that was recorded for them
    QList<ExternalFile> files; ///< data files that are checked when they are copied
    QList<ExternalAuxFile> auxFiles;
};

/**
 * How external data was found to belong to a dataset.
 */
enum class ExternalMatch {
    DatasetName, ///< the data names the collection and the dataset
    InPlace      ///< the data was moved into the collection before, but adding it was not completed
};

struct ExternalDataMatch {
    int dataIndex = -1; /// index into ScanResult::externalData
    ExternalMatch match = ExternalMatch::DatasetName;
};

/**
 * A dataset written by a module that controlled an external recording,
 * and the external data that belongs to it.
 */
struct ExternalLink {
    const ExternalSource *source = nullptr;
    QString datasetPath;
    QString datasetName;
    QString groupDir;              ///< directory of the EDL group the dataset and the external data are combined in
    QString groupName;             ///< path of that group, relative to the collection
    QString nameInGroup;           ///< name of the module's dataset within that group
    QString dataDatasetName;       ///< name of the dataset that holds the external data within that group
    QString recordingName;         ///< name of the recording as the module stored it, may be empty
    bool integrated = false;       ///< external data was added to the group before
    QList<ExternalDataMatch> data; ///< data that can be added
    QList<int> integratedData;     ///< data that is part of the collection already

    /**
     * Directory of the dataset that holds the external data.
     */
    QString dataDir() const;
};

/**
 * A kind of external data that EDL Doctor can add to a collection.
 */
class ExternalSource
{
public:
    virtual ~ExternalSource() = default;

    /**
     * Identifier of the source, e.g. "spikeglx". It is used in reports,
     * and is the EDL file type of the data.
     */
    virtual QString id() const = 0;

    /**
     * Name of the source as it is shown to the user, e.g. "SpikeGLX".
     */
    virtual QString name() const = 0;

    /**
     * Read a directory if it holds data of this source.
     * Returns an empty value for all other directories.
     *
     * The scan calls this for every directory below the scanned one, from the top down and
     * including the directories of EDL units. The first source that returns data gets the
     * directory, and the scan does not descend into it. If a source returns an error, the
     * directory is skipped and the error is shown as a note.
     */
    virtual std::expected<std::optional<ExternalData>, QString> readDataDir(const QString &dir) const = 0;

    /**
     * Check whether a dataset was written by the Syntalos module that controls this source.
     * No two sources may return true for the same dataset.
     */
    virtual bool isModuleDataset(const Syntalos::EDLDataset &dset) const = 0;

    /**
     * Name of the recording that the module stored in its dataset, if it stored one.
     */
    virtual QString recordingName(const Syntalos::EDLDataset &dset) const = 0;

    /**
     * Name of the group that is created for the module's dataset, if that dataset is in no group yet.
     */
    virtual QString groupNameFor(const QString &datasetName) const = 0;

    /**
     * Name that the dataset of the module gets when it is moved into the new group.
     */
    virtual QString nameInGroupFor(const QString &datasetName) const = 0;

    /**
     * Name of the dataset that holds the external data, within the group of the module's dataset.
     */
    virtual QString dataDatasetNameFor(const QString &datasetName) const = 0;

    /**
     * Attributes for the dataset that holds the external data.
     *
     * @param link The dataset of the module, and the group the data is combined in.
     * @param data The data that is added, sorted by its sequence.
     * @param moduleDatasetDir Directory of the module's dataset within the group.
     */
    virtual Syntalos::MetaStringMap dataAttributes(
        const ExternalLink &link,
        const QList<ExternalData> &data,
        const QString &moduleDatasetDir) const = 0;
};

/**
 * All kinds of external data we know.
 */
const QList<const ExternalSource *> &externalSources();

/**
 * Move or copy a directory with external data into a directory.
 *
 * Moving renames the directory if possible. Otherwise, and when copying, all files are
 * copied and checked against the sizes that were recorded for them (and against their
 * checksums if @p verifyChecksums is set). When moving, the originals are removed after
 * that check. If they can not be removed, the transfer still succeeds, and the returned
 * text says so.
 */
std::expected<QString, Error> transferExternalData(
    const ExternalData &data,
    const QString &destDir,
    bool copy,
    bool verifyChecksums,
    const ProgressFn &progress = {});

} // namespace EdlDoctor
