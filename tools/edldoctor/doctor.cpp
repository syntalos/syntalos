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

#include "doctor.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QSet>
#include <algorithm>
#include <chrono>

#include "datactl/edlstorage.h"
#include "datactl/tsyncfile.h"
#include "rhdfile.h"
#include "zarrcheck.h"

using namespace Syntalos;

namespace EdlDoctor
{

namespace
{

// Syntalos saves the provisional metadata of a run this long after the run was started
// (PROVISIONAL_METADATA_SAVE_DELAY_MSEC in src/engine.cpp)
constexpr qint64 PROVISIONAL_SAVE_DELAY_MSEC = 10 * 1000;

} // namespace

QString issueKindToString(IssueKind kind)
{
    switch (kind) {
    case IssueKind::TsyncUnfinished:
        return QStringLiteral("tsync-unfinished");
    case IssueKind::TsyncNoTimestamps:
        return QStringLiteral("tsync-no-timestamps");
    case IssueKind::TsyncDamaged:
        return QStringLiteral("tsync-damaged");
    case IssueKind::RhdPartialBlock:
        return QStringLiteral("rhd-partial-block");
    case IssueKind::RhdUnreadable:
        return QStringLiteral("rhd-unreadable");
    case IssueKind::TextPartialLine:
        return QStringLiteral("text-partial-line");
    case IssueKind::ZarrMismatch:
        return QStringLiteral("zarr-mismatch");
    case IssueKind::ZarrUnrepairable:
        return QStringLiteral("zarr-unrepairable");
    case IssueKind::EmptyDataFile:
        return QStringLiteral("empty-data-file");
    case IssueKind::NoDataFound:
        return QStringLiteral("no-data-found");
    case IssueKind::OrphanDirectory:
        return QStringLiteral("orphan-directory");
    case IssueKind::DatasetUnreadable:
        return QStringLiteral("dataset-unreadable");
    }
    return QStringLiteral("unknown");
}

QString collectionStateToString(CollectionState state)
{
    switch (state) {
    case CollectionState::Complete:
        return QStringLiteral("complete");
    case CollectionState::Unfinished:
        return QStringLiteral("unfinished");
    case CollectionState::Recovered:
        return QStringLiteral("recovered");
    case CollectionState::Unreadable:
        return QStringLiteral("unreadable");
    }
    return QStringLiteral("unknown");
}

bool hasManifestOfType(const QString &dir, QByteArrayView type)
{
    QFile f(QDir(dir).filePath(QLatin1StringView(MANIFEST_FILE_NAME)));
    if (!f.open(QIODevice::ReadOnly))
        return false;
    // only look for the type line, the manifest is not parsed
    const auto data = f.read(64 * 1024);
    const auto name = type.toByteArray();
    return data.contains("type = '" + name + "'") || data.contains("type = \"" + name + "\"");
}

std::optional<qint64> CollectionReport::estimatedLengthMsec() const
{
    if (knownLengthMsec.has_value())
        return knownLengthMsec;
    if (recordedLengthMsec.has_value())
        return recordedLengthMsec;
    if (!timeStarted.isValid() || !lastDataModified.isValid())
        return std::nullopt;
    return std::max<qint64>(0, timeStarted.msecsTo(lastDataModified));
}

bool CollectionReport::recoverable() const
{
    if (state != CollectionState::Unfinished)
        return false;
    return std::ranges::none_of(issues, [](const Issue &issue) {
        return issue.kind == IssueKind::DatasetUnreadable;
    });
}

bool CollectionReport::needsAction() const
{
    if (recoverable())
        return true;
    return std::ranges::any_of(external, [](const ExternalLink &link) {
        return !link.integrated && !link.data.isEmpty();
    });
}

const CollectionReport *ScanResult::collection(const QString &path) const
{
    const auto it = std::ranges::find(collections, path, &CollectionReport::path);
    return it == collections.end() ? nullptr : &*it;
}

QList<int> ScanResult::unmatchedData() const
{
    QSet<int> matched;
    for (const auto &c : collections) {
        for (const auto &link : c.external) {
            for (const auto &m : link.data)
                matched.insert(m.dataIndex);
            for (const auto idx : link.integratedData)
                matched.insert(idx);
        }
    }
    QList<int> result;
    for (int i = 0; i < externalData.size(); ++i) {
        if (!matched.contains(i))
            result.append(i);
    }
    return result;
}

namespace
{

QString qstr(const fs::path &p)
{
    return QString::fromStdString(p.string());
}

QString metaString(const std::map<std::string, MetaValue> &attrs, const std::string &key)
{
    const auto it = attrs.find(key);
    if (it == attrs.end())
        return {};
    return QString::fromStdString(it->second.get<std::string>().value_or(std::string{}));
}

std::optional<int64_t> metaInt(const std::map<std::string, MetaValue> &attrs, const std::string &key)
{
    const auto it = attrs.find(key);
    if (it == attrs.end())
        return std::nullopt;
    return it->second.get<int64_t>();
}

QDateTime toQDateTime(const EdlDateTime &dt)
{
    const auto msecs = std::chrono::duration_cast<std::chrono::milliseconds>(dt.get_sys_time().time_since_epoch());
    return QDateTime::fromMSecsSinceEpoch(msecs.count());
}

void forEachUnit(EDLGroup *group, const std::function<void(EDLUnit *)> &fn)
{
    for (const auto &child : group->children()) {
        fn(child.get());
        if (auto g = dynamic_cast<EDLGroup *>(child.get()))
            forEachUnit(g, fn);
    }
}

void noteRecordedLength(CollectionReport &report, qint64 msec)
{
    if (!report.recordedLengthMsec.has_value() || msec > *report.recordedLengthMsec)
        report.recordedLengthMsec = msec;
}

std::optional<qint64> toMsec(long long value, TSyncFileTimeUnit unit)
{
    switch (unit) {
    case TSyncFileTimeUnit::NANOSECONDS:
        return value / 1000000;
    case TSyncFileTimeUnit::MICROSECONDS:
        return value / 1000;
    case TSyncFileTimeUnit::MILLISECONDS:
        return value;
    case TSyncFileTimeUnit::SECONDS:
        return value * 1000;
    default:
        return std::nullopt;
    }
}

void checkTsyncFile(const QString &fname, const QString &dsetPath, CollectionReport &report)
{
    auto &issues = report.issues;
    TimeSyncFileChecker checker;
    const auto state = checker.open(fname.toStdString());
    if (state && checker.lastEntry().has_value() && checker.timeNames().second == "master-time") {
        // the last timestamp of the master clock is the time since the run was started
        if (const auto msec = toMsec(checker.lastEntry()->second, checker.timeUnits().second))
            noteRecordedLength(report, *msec);
    }
    if (!state) {
        issues.append(
            Issue{
                .kind = IssueKind::TsyncDamaged,
                .path = fname,
                .datasetPath = dsetPath,
                .message = QStringLiteral(
                               "The timestamp file is damaged (%1). It will no longer be listed as part of the "
                               "dataset.")
                               .arg(QString::fromStdString(state.error())),
                .unlist = true,
            });
        return;
    }
    if (checker.entryCount() == 0) {
        issues.append(
            Issue{
                .kind = IssueKind::TsyncNoTimestamps,
                .path = fname,
                .datasetPath = dsetPath,
                .message = QStringLiteral(
                    "The timestamp file contains no timestamps. It will no longer be listed as part of the "
                    "dataset."),
                .unlist = true,
            });
        return;
    }
    if (!checker.isFinalized()) {
        auto msg = QStringLiteral(
                       "The timestamp file was not completed. Its last block will be closed, keeping all "
                       "%1 timestamps.")
                       .arg(checker.entryCount());
        if (checker.danglingBytes() > 0)
            msg += QStringLiteral(" An incomplete entry of %1 bytes at its end is dropped.")
                       .arg(checker.danglingBytes());
        issues.append(
            Issue{.kind = IssueKind::TsyncUnfinished, .path = fname, .datasetPath = dsetPath, .message = msg});
    }
}

void checkRhdFile(const QString &fname, const QString &dsetPath, CollectionReport &report)
{
    auto &issues = report.issues;
    const auto layout = readRhdLayout(fname);
    if (!layout) {
        issues.append(
            Issue{
                .kind = IssueKind::RhdUnreadable,
                .path = fname,
                .datasetPath = dsetPath,
                .message = QStringLiteral("The Intan data can not be checked (%1). It is left as it is.")
                               .arg(layout.error()),
            });
        return;
    }

    qint64 lengthMsec = 0;
    if (layout->sampleRate > 0) {
        lengthMsec = static_cast<qint64>(
            layout->completeBlocks * layout->samplesPerBlock * 1000.0 / layout->sampleRate);
        noteRecordedLength(report, lengthMsec);
    }
    if (layout->danglingBytes == 0)
        return;
    issues.append(
        Issue{
            .kind = IssueKind::RhdPartialBlock,
            .path = fname,
            .datasetPath = dsetPath,
            .message = QStringLiteral(
                           "The Intan data ends in an incomplete block of %1 bytes, which is cut off. %2 complete "
                           "blocks (%3 s) are kept.")
                           .arg(layout->danglingBytes)
                           .arg(layout->completeBlocks)
                           .arg(QString::number(lengthMsec / 1000.0, 'f', 1)),
            .keepBytes = layout->headerSize + layout->completeBlocks * layout->bytesPerBlock,
        });
}

void checkTextTable(const QString &fname, const QString &dsetPath, QList<Issue> &issues)
{
    QFile f(fname);
    if (!f.open(QIODevice::ReadOnly) || f.size() == 0)
        return;
    f.seek(f.size() - 1);
    if (f.read(1) == "\n")
        return;

    // find the end of the last complete line
    const qint64 chunk = 64 * 1024;
    qint64 pos = f.size();
    while (pos > 0) {
        const auto start = std::max<qint64>(0, pos - chunk);
        f.seek(start);
        const auto data = f.read(pos - start);
        const auto nl = data.lastIndexOf('\n');
        if (nl >= 0) {
            pos = start + nl + 1;
            break;
        }
        pos = start;
    }
    if (pos == 0) {
        issues.append(
            Issue{
                .kind = IssueKind::EmptyDataFile,
                .path = fname,
                .datasetPath = dsetPath,
                .message = QStringLiteral(
                    "The table contains no complete line. It will no longer be listed as part of the dataset."),
                .unlist = true,
            });
        return;
    }
    issues.append(
        Issue{
            .kind = IssueKind::TextPartialLine,
            .path = fname,
            .datasetPath = dsetPath,
            .message = QStringLiteral("The table ends in an incomplete line of %1 bytes, which is cut off.")
                           .arg(f.size() - pos),
            .keepBytes = pos,
        });
}

void checkZarrStore(const QString &storeDir, const QString &dsetPath, QList<Issue> &issues)
{
    const auto arrays = inspectZarrStore(storeDir);
    if (!arrays) {
        issues.append(
            Issue{
                .kind = IssueKind::ZarrUnrepairable,
                .path = storeDir,
                .datasetPath = dsetPath,
                .message = QStringLiteral("The Zarr store can not be checked: %1").arg(arrays.error()),
            });
        return;
    }
    const auto common = zarrStoreCommonChunks(*arrays);
    for (const auto &a : *arrays) {
        if (!a.hasMetadata || a.shardChunks < 0) {
            issues.append(
                Issue{
                    .kind = IssueKind::ZarrUnrepairable,
                    .path = a.arrayDir,
                    .datasetPath = dsetPath,
                    .message = a.hasMetadata ? QStringLiteral(
                                                   "The index of the Zarr array is unreadable, its data can not be "
                                                   "recovered automatically.")
                                             : QStringLiteral(
                                                   "The Zarr array has no metadata, its data can not be recovered "
                                                   "automatically."),
                });
            continue;
        }
        if (a.consistent() && a.shardChunks == common)
            continue;
        issues.append(
            Issue{
                .kind = IssueKind::ZarrMismatch,
                .path = a.arrayDir,
                .datasetPath = dsetPath,
                .message = QStringLiteral(
                               "The Zarr array metadata describes %1 rows, but %2 complete chunks (%3 rows) are on "
                               "disk. It will be set to %4 rows.")
                               .arg(a.metaRows)
                               .arg(a.shardChunks)
                               .arg(a.shardChunks * a.innerRows)
                               .arg(common * a.innerRows),
                .zarrChunks = common,
            });
    }
}

/**
 * Check a data file of an unfinished dataset.
 */
void checkDataFile(const QString &fname, const QString &dsetPath, CollectionReport &report)
{
    auto &issues = report.issues;
    const QFileInfo fi(fname);
    if (!fi.exists()) {
        issues.append(
            Issue{
                .kind = IssueKind::NoDataFound,
                .path = fname,
                .datasetPath = dsetPath,
                .message = QStringLiteral(
                    "The file does not exist. It will no longer be listed as part of the dataset."),
                .unlist = true,
            });
        return;
    }
    if (fi.isDir()) {
        if (fi.fileName().endsWith(QStringLiteral(".zarr")))
            checkZarrStore(fname, dsetPath, issues);
        return;
    }
    if (fi.size() == 0) {
        issues.append(
            Issue{
                .kind = IssueKind::EmptyDataFile,
                .path = fname,
                .datasetPath = dsetPath,
                .message = QStringLiteral(
                    "The file is empty, no data was written to it. It will no longer be listed as part of "
                    "the dataset."),
                .unlist = true,
            });
        return;
    }

    const auto suffix = fi.suffix().toLower();
    if (suffix == QStringLiteral("tsync"))
        checkTsyncFile(fname, dsetPath, report);
    else if (suffix == QStringLiteral("rhd"))
        checkRhdFile(fname, dsetPath, report);
    else if (suffix == QStringLiteral("csv") || suffix == QStringLiteral("tsv"))
        checkTextTable(fname, dsetPath, issues);
}

void findOrphans(EDLGroup *group, const QString &collectionPath, QList<Issue> &issues)
{
    QSet<QString> known;
    for (const auto &child : group->children())
        known.insert(QString::fromStdString(child->name()));

    const auto groupPath = qstr(group->path());
    const auto entries = QDir(groupPath).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const auto &entry : entries) {
        if (known.contains(entry.fileName()))
            continue;
        if (groupPath == collectionPath && entry.fileName() == QLatin1StringView(DOCTOR_DIR_NAME))
            continue;
        issues.append(
            Issue{
                .kind = IssueKind::OrphanDirectory,
                .path = entry.absoluteFilePath(),
                .datasetPath = {},
                .message = QStringLiteral(
                    "This directory has no EDL metadata, so readers will not see the data in it. Most "
                    "likely, the module that wrote it did not register its data properly. It is left as "
                    "it is."),
            });
    }
    for (const auto &child : group->children()) {
        if (auto g = dynamic_cast<EDLGroup *>(child.get()))
            findOrphans(g, collectionPath, issues);
    }
}

QDateTime newestDataModification(const QString &collectionPath)
{
    // start with the time the provisional metadata was written, in case there are no data files
    auto newest = QFileInfo(QDir(collectionPath).filePath(QLatin1StringView(MANIFEST_FILE_NAME))).lastModified();
    QDirIterator it(collectionPath, QDir::Files | QDir::NoSymLinks, QDirIterator::Subdirectories);
    const auto doctorDir = QDir(collectionPath).filePath(QLatin1StringView(DOCTOR_DIR_NAME)) + QLatin1Char('/');
    while (it.hasNext()) {
        const auto fi = it.nextFileInfo();
        if (fi.fileName() == QLatin1StringView(MANIFEST_FILE_NAME)
            || fi.fileName() == QStringLiteral("attributes.toml"))
            continue;
        if (fi.absoluteFilePath().startsWith(doctorDir))
            continue;
        const auto mtime = fi.lastModified();
        if (!newest.isValid() || mtime > newest)
            newest = mtime;
    }
    return newest;
}

} // namespace

CollectionReport inspectCollection(const QString &path)
{
    CollectionReport report;
    report.path = QFileInfo(path).absoluteFilePath();

    auto loaded = EDLCollection::load(report.path.toStdString());
    if (!loaded) {
        report.state = CollectionState::Unreadable;
        report.loadError = QString::fromStdString(loaded.error());
        return report;
    }
    auto collection = *loaded;

    report.collectionId = QString::fromStdString(collection->collectionId().toHex());
    report.shortTag = QString::fromStdString(collection->collectionShortTag());
    const auto attrs = collection->attributes();
    report.subjectId = metaString(attrs, "subject_id");
    report.userComment = metaString(attrs, "user_comment");
    const auto authors = collection->authors();
    if (!authors.empty())
        report.experimenter = QString::fromStdString(authors.front().name);

    switch (collection->state()) {
    case EDLUnitState::RECORDING:
        report.state = CollectionState::Unfinished;
        break;
    case EDLUnitState::RECOVERED:
        report.state = CollectionState::Recovered;
        break;
    default:
        report.state = CollectionState::Complete;
    }

    // A finished run can still contain unfinished datasets, for example if the process of
    // an out-of-process module died while Syntalos itself went on.
    if (report.state != CollectionState::Unfinished) {
        bool anyRecording = false;
        forEachUnit(collection.get(), [&](EDLUnit *unit) {
            if (unit->state() == EDLUnitState::RECORDING)
                anyRecording = true;
        });
        if (anyRecording) {
            report.state = CollectionState::Unfinished;
            report.collectionFinished = true;
        }
    }

    if (report.state == CollectionState::Unfinished) {
        // If Syntalos had to give up on stopping the run, it saved the provisional metadata along with
        // the length of the run. Otherwise, it saved the metadata a fixed time after the run was started.
        report.knownLengthMsec = metaInt(attrs, "recording_length_msec");

        // A collection manifest without these attributes was not saved by the engine, but by a module
        // that created its dataset while the run was prepared.
        const auto timeCreated = collection->timeCreated();
        const bool engineSnapshot = attrs.contains("modules") || attrs.contains("collection_name");
        if (!report.collectionFinished && timeCreated.has_value()) {
            qint64 offset = 0;
            if (report.knownLengthMsec.has_value())
                offset = *report.knownLengthMsec;
            else if (engineSnapshot)
                offset = PROVISIONAL_SAVE_DELAY_MSEC;
            report.timeStarted = toQDateTime(*timeCreated).addMSecs(-offset);
        }
        report.lastDataModified = newestDataModification(report.path);

        forEachUnit(collection.get(), [&](EDLUnit *unit) {
            auto dset = dynamic_cast<EDLDataset *>(unit);
            if (dset == nullptr || dset->state() != EDLUnitState::RECORDING)
                return;
            const auto dsetPath = qstr(dset->path());
            const auto scanPattern = QString::fromStdString(dset->dataScanPattern().first);
            if (auto r = dset->resolveScanPatterns(); !r) {
                report.issues.append(
                    Issue{
                        .kind = IssueKind::DatasetUnreadable,
                        .path = dsetPath,
                        .datasetPath = dsetPath,
                        .message = QStringLiteral(
                                       "The files of this dataset can not be listed (%1). The recording can not be "
                                       "completed until this is solved.")
                                       .arg(QString::fromStdString(r.error())),
                    });
                return;
            }

            const auto dataFile = dset->dataFile();
            if (dataFile.parts.empty() && !scanPattern.isEmpty())
                report.issues.append(
                    Issue{
                        .kind = IssueKind::NoDataFound,
                        .path = dsetPath,
                        .datasetPath = dsetPath,
                        .message = QStringLiteral("No data files matching '%1' were found in this dataset.")
                                       .arg(scanPattern),
                    });
            for (const auto &part : dataFile.parts)
                checkDataFile(qstr(dset->pathForDataPart(part)), dsetPath, report);
            for (const auto &adf : dset->auxDataFiles()) {
                for (const auto &part : adf.parts)
                    checkDataFile(qstr(dset->pathForDataPart(part)), dsetPath, report);
            }
        });

        findOrphans(collection.get(), report.path, report.issues);
    }

    // find the datasets of modules that controlled an external recording, to match external data with them later
    forEachUnit(collection.get(), [&](EDLUnit *unit) {
        auto dset = dynamic_cast<EDLDataset *>(unit);
        if (dset == nullptr)
            return;
        const auto source = std::ranges::find_if(externalSources(), [&](const ExternalSource *s) {
            return s->isModuleDataset(*dset);
        });
        if (source == externalSources().end())
            return;

        ExternalLink link;
        link.source = *source;
        link.datasetPath = qstr(dset->path());
        link.datasetName = QString::fromStdString(dset->name());
        link.dataDatasetName = link.source->dataDatasetNameFor(link.datasetName);
        link.recordingName = link.source->recordingName(*dset);

        auto parent = dynamic_cast<EDLGroup *>(dset->parent());
        if (parent != nullptr && parent->objectKind() == EDLUnitKind::GROUP) {
            // the module's dataset is in a group: the external data is added to that group
            link.groupDir = qstr(parent->path());
            link.nameInGroup = link.datasetName;
            auto dataDset = parent->datasetByName(link.dataDatasetName.toStdString()).value_or(nullptr);
            link.integrated = dataDset != nullptr && dataDset->dataFile().fileType == link.source->id().toStdString()
                              && !dataDset->dataFile().parts.empty();
        } else {
            link.groupDir = QDir(report.path).filePath(link.source->groupNameFor(link.datasetName));
            link.nameInGroup = link.source->nameInGroupFor(link.datasetName);
        }
        link.groupName = QDir(report.path).relativeFilePath(link.groupDir);
        report.external.append(link);
    });

    return report;
}

namespace
{

bool skipDirectory(const QFileInfo &fi)
{
    const auto name = fi.fileName();
    return fi.isSymLink() || name.startsWith(QLatin1Char('.')) || name.endsWith(QStringLiteral(".zarr"))
           || name == QLatin1StringView(DOCTOR_DIR_NAME);
}

bool isBelow(const QString &path, const QString &dir)
{
    return path.startsWith(dir + QLatin1Char('/'));
}

/**
 * Read a directory with the first source that recognises it as its data.
 * Returns an empty value if no source does.
 */
std::expected<std::optional<ExternalData>, QString> readExternalDataDir(const QString &dir)
{
    for (const auto source : externalSources()) {
        auto data = source->readDataDir(dir);
        if (!data || data->has_value())
            return data;
    }
    return std::nullopt;
}

/**
 * Find the directories of all EDL collections, and read all external data, in a directory
 * and below it.
 */
std::expected<void, Error> findCollectionsAndData(
    const QString &dir,
    const ScanProgressFn &progress,
    QStringList &collectionDirs,
    ScanResult &result)
{
    if (progress && !progress(dir))
        return cancelledError();

    if (hasManifestOfType(dir, "collection"))
        collectionDirs.append(dir);

    const auto entries = QDir(dir).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const auto &entry : entries) {
        if (skipDirectory(entry))
            continue;
        auto data = readExternalDataDir(entry.absoluteFilePath());
        if (!data) {
            result.notes.append(data.error());
            continue;
        }
        if (data->has_value()) {
            result.externalData.append(**data);
            continue;
        }
        if (auto r = findCollectionsAndData(entry.absoluteFilePath(), progress, collectionDirs, result); !r)
            return r;
    }
    return {};
}

/**
 * Remove the "orphan directory" issues of directories that hold external data.
 */
void dropExternalDataOrphanIssues(ScanResult &result)
{
    for (auto &c : result.collections) {
        c.issues.removeIf([&](const Issue &issue) {
            if (issue.kind != IssueKind::OrphanDirectory)
                return false;
            return std::ranges::any_of(result.externalData, [&](const ExternalData &data) {
                return data.path == issue.path || isBelow(data.path, issue.path);
            });
        });
    }
}

/**
 * True if external data names the dataset of a link as the one it belongs to.
 */
bool namesDataset(const ExternalData &data, const ExternalLink &link)
{
    if (data.datasetName.isEmpty())
        return false;
    if (data.datasetName == link.datasetName)
        return true;
    // an earlier merge may have moved the dataset into its group under another name
    const bool inGroup = QFileInfo(link.datasetPath).absolutePath() == link.groupDir;
    return inGroup && data.source->nameInGroupFor(data.datasetName) == link.datasetName;
}

/**
 * Add external data to the dataset it belongs to: the one it names, in the collection
 * whose ID it has. If there is no such dataset, a note is added to the scan result instead.
 */
void matchExternalData(ScanResult &result, int dataIndex)
{
    const auto &data = result.externalData[dataIndex];
    const auto sourceName = data.source->name();

    // data inside a collection can only belong to that collection
    QString owner;
    for (const auto &c : result.collections) {
        if (isBelow(data.path, c.path)) {
            owner = c.path;
            break;
        }
    }

    QList<ExternalLink *> candidates;
    QStringList mergedBefore;
    QStringList otherDatasets;
    QStringList idCollections;
    for (auto &c : result.collections) {
        if (!owner.isEmpty() && owner != c.path)
            continue;
        const bool idMatches = !data.collectionId.isEmpty() && data.collectionId == c.collectionId;
        if (idMatches)
            idCollections.append(c.path);
        for (auto &link : c.external) {
            if (link.source != data.source)
                continue;
            // The data is in the group of this dataset already: Either it was merged before,
            // or an earlier merge was interrupted after the data was moved.
            if (isBelow(data.path, link.groupDir)) {
                if (link.integrated)
                    link.integratedData.append(dataIndex);
                else if (QFileInfo(data.path).absolutePath() == link.dataDir())
                    link.data.append({dataIndex, ExternalMatch::InPlace});
                return;
            }
            if (!idMatches)
                continue;
            if (!namesDataset(data, link)) {
                otherDatasets.append(link.datasetPath);
            } else if (link.integrated) {
                mergedBefore.append(c.path);
            } else {
                candidates.append(&link);
            }
        }
    }

    if (candidates.size() == 1) {
        candidates.first()->data.append({dataIndex, ExternalMatch::DatasetName});
        return;
    }
    if (candidates.size() > 1) {
        // several datasets match, e.g. in copies of one collection that share its ID
        QStringList paths;
        for (const auto link : candidates)
            paths.append(link->datasetPath);
        result.notes.append(QStringLiteral(
                                "The %1 data %2 could belong to several datasets (%3). Move it below the recording "
                                "it belongs to, and check again.")
                                .arg(sourceName, data.path, paths.join(QStringLiteral(", "))));
        return;
    }

    if (!mergedBefore.isEmpty())
        result.notes.append(QStringLiteral(
                                "The %1 data %2 belongs to %3, which has its %1 data already. It may be "
                                "a copy of that data, and is left as it is.")
                                .arg(sourceName, data.path, mergedBefore.join(QStringLiteral(", "))));
    else if (!otherDatasets.isEmpty() && data.datasetName.isEmpty())
        result.notes.append(QStringLiteral(
                                "The %1 data %2 has the ID of a recording that was found, but does not name the "
                                "dataset it belongs to (%3 would be possible). It is left as it is.")
                                .arg(sourceName, data.path, otherDatasets.join(QStringLiteral(", "))));
    else if (!otherDatasets.isEmpty())
        result.notes.append(
            QStringLiteral(
                "The %1 data %2 belongs to a dataset named '%3', which was not found in its "
                "recording (only %4). It is left as it is.")
                .arg(sourceName, data.path, data.datasetName, otherDatasets.join(QStringLiteral(", "))));
    else if (!idCollections.isEmpty())
        result.notes.append(
            QStringLiteral("The %1 data %2 belongs to %3, which has no dataset that %1 data can be added to.")
                .arg(sourceName, data.path, idCollections.join(QStringLiteral(", "))));
}

/**
 * Add a note for all external data that names a collection which was not found.
 */
void noteUnknownCollectionIds(ScanResult &result)
{
    QSet<QString> knownIds;
    for (const auto &c : result.collections)
        knownIds.insert(c.collectionId);
    for (const auto &data : result.externalData) {
        if (!data.collectionId.isEmpty() && !knownIds.contains(data.collectionId))
            result.notes.append(
                QStringLiteral("The %1 data %2 belongs to the recording %3, which was not found below %4.")
                    .arg(data.source->name(), data.path, data.collectionId, result.rootDir));
    }
}

} // namespace

std::expected<ScanResult, Error> scanDirectory(const QString &rootDir, const ScanProgressFn &progress)
{
    const QFileInfo rootInfo(rootDir);
    if (!rootInfo.isDir())
        return std::unexpected(QStringLiteral("%1 is not a directory.").arg(rootDir));

    ScanResult result;
    result.rootDir = QDir::cleanPath(rootInfo.absoluteFilePath());

    QStringList collectionDirs;
    if (auto r = findCollectionsAndData(result.rootDir, progress, collectionDirs, result); !r)
        return std::unexpected(r.error());

    for (const auto &dir : collectionDirs) {
        if (progress && !progress(dir))
            return cancelledError();
        result.collections.append(inspectCollection(dir));
    }

    dropExternalDataOrphanIssues(result);
    for (int i = 0; i < result.externalData.size(); ++i)
        matchExternalData(result, i);
    noteUnknownCollectionIds(result);

    return result;
}

} // namespace EdlDoctor
