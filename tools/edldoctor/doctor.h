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

#include <QDateTime>
#include <QList>
#include <QString>
#include <QStringList>
#include <expected>
#include <functional>
#include <optional>

#include "externaldata.h"

/*
 * EDL Doctor looks after EDL recordings that Syntalos wrote. It repairs recordings that were
 * broken by an interrupted run, and merges data that other software recorded into the recording
 * it belongs to, so all data of an experiment is in one unified EDL structure.
 *
 * See externaldata.h for how external data is found and matched.
 */

namespace EdlDoctor
{

/**
 * Name of the directory EDL Doctor keeps its reports and backups in, inside a collection.
 */
inline constexpr auto DOCTOR_DIR_NAME = "edl-doctor";

/**
 * Name of the file that holds the manifest of an EDL unit.
 */
inline constexpr auto MANIFEST_FILE_NAME = "manifest.toml";

/**
 * Kind of a problem found in an unfinished recording.
 */
enum class IssueKind {
    TsyncUnfinished,   /// tsync file was not closed: its last block is completed
    TsyncNoTimestamps, /// tsync file contains no timestamps: it is no longer listed
    TsyncDamaged,      /// tsync file is unreadable: it is no longer listed
    RhdPartialBlock,   /// Intan data ends in an incomplete block, which is cut off
    RhdUnreadable,     /// Intan data with an unreadable header: it is not checked
    TextPartialLine,   /// table ends in an incomplete line, which is cut off
    ZarrMismatch,      /// Zarr metadata does not match its shard: both are made to agree
    ZarrUnrepairable,  /// Zarr array can not be repaired automatically
    EmptyDataFile,     /// data file is empty: it is no longer listed
    NoDataFound,       /// listed file does not exist, or a scan pattern matched nothing
    OrphanDirectory,   /// directory without EDL metadata, which no reader will see
    DatasetUnreadable  /// the files of a dataset can not be listed: the recording can not be completed
};

/**
 * A problem in an unfinished recording, along with what is done about it.
 */
struct Issue {
    IssueKind kind;
    QString path;           /// affected file or directory
    QString datasetPath;    /// directory of the dataset the file belongs to
    QString message;        /// what is wrong, and what will be done
    bool unlist = false;    /// the file is removed from the manifest of its dataset
    qint64 keepBytes = -1;  /// for truncations: size of the file afterwards
    qint64 zarrChunks = -1; /// for Zarr arrays: number of chunks that are kept

    /**
     * True if the problem is only reported, and nothing is changed.
     */
    bool reportOnly() const
    {
        return kind == IssueKind::RhdUnreadable || kind == IssueKind::ZarrUnrepairable
               || kind == IssueKind::OrphanDirectory || kind == IssueKind::DatasetUnreadable;
    }
};

enum class CollectionState {
    Complete,   /// finished recording, nothing to repair
    Unfinished, /// the recording was interrupted, and needs to be completed
    Recovered,  /// an interrupted recording that was completed before
    Unreadable  /// the metadata can not be read
};

/**
 * What we know about one EDL collection.
 */
struct CollectionReport {
    QString path;
    CollectionState state = CollectionState::Complete;
    bool collectionFinished = false; /// the metadata of the collection is final, only datasets in it are unfinished
    QString loadError;
    QString collectionId;
    QString shortTag;
    QString subjectId;
    QString experimenter;
    QString userComment;
    QDateTime timeStarted;                    /// approximate start of the recording
    QDateTime lastDataModified;               /// last time data was written
    std::optional<qint64> recordedLengthMsec; /// longest time covered by the recorded data, as far as we can tell
    std::optional<qint64> knownLengthMsec;    /// length Syntalos recorded itself, if it got that far
    QList<Issue> issues;
    QList<ExternalLink> external;

    /**
     * Length of an unfinished recording: The length Syntalos recorded if it stopped the run, otherwise
     * how much time the recorded data covers if we know that, otherwise the time from the start of the
     * run to when data was last written.
     */
    std::optional<qint64> estimatedLengthMsec() const;
    bool needsAction() const;

    /**
     * True if the recording is unfinished and nothing keeps us from completing it.
     */
    bool recoverable() const;
};

struct ScanResult {
    QString rootDir;
    QList<CollectionReport> collections;
    QList<ExternalData> externalData;
    QStringList notes; /// things worth knowing that are no problem of a collection

    /**
     * External data that belongs to no collection we found.
     */
    QList<int> unmatchedData() const;

    /**
     * The report of the collection at the given path, or nullptr if there is none.
     */
    const CollectionReport *collection(const QString &path) const;
};

/**
 * Callback that is told which directory is being looked at. Returning false cancels the scan.
 */
using ScanProgressFn = std::function<bool(const QString &dir)>;

/**
 * Find all EDL collections and external data below a directory, and check them.
 * Nothing on disk is changed.
 */
std::expected<ScanResult, Error> scanDirectory(const QString &rootDir, const ScanProgressFn &progress = {});

/**
 * Check one collection.
 */
CollectionReport inspectCollection(const QString &path);

/**
 * Check whether a directory contains the manifest of an EDL unit of the given
 * type ("collection", "group" or "dataset").
 */
bool hasManifestOfType(const QString &dir, QByteArrayView type);

QString issueKindToString(IssueKind kind);
QString collectionStateToString(CollectionState state);

} // namespace EdlDoctor
