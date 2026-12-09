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

#include "repair.h"

#include <QDir>
#include <QRegularExpression>
#include <QFile>
#include <QFileInfo>
#include <QSet>
#include <algorithm>
#include <chrono>
#include <filesystem>

#include "config.h"
#include "datactl/edlstorage.h"
#include "datactl/tsyncfile.h"
#include "zarrcheck.h"

using namespace Syntalos;
namespace fs = std::filesystem;

namespace EdlDoctor
{

namespace
{

// text in the user comment of a collection that tells it was recovered before
const auto RECOVERY_COMMENT_MARKER = QStringLiteral("from an interrupted recording");

const ExternalLink *findLink(const CollectionReport &report, const QString &datasetPath)
{
    for (const auto &link : report.external) {
        if (link.datasetPath == datasetPath)
            return &link;
    }
    return nullptr;
}

QString relPath(const QString &root, const QString &path)
{
    return QDir(root).relativeFilePath(path);
}

bool isInDir(const QString &path, const QString &dir)
{
    return QFileInfo(path).absolutePath() == dir;
}

/**
 * Convert an error message of the datactl library into an error of ours.
 */
std::unexpected<QString> unexpectedFrom(const std::string &error)
{
    return std::unexpected(QString::fromStdString(error));
}

} // namespace

RepairPlan defaultPlan(const CollectionReport &report, const ScanResult &scan)
{
    RepairPlan plan;
    plan.collectionPath = report.path;
    plan.recover = report.recoverable();
    plan.input.subjectId = report.subjectId;
    plan.input.experimenter = report.experimenter;
    plan.input.userComment = report.userComment;
    for (const auto &link : report.external) {
        if (link.integrated)
            continue;
        ExternalChoice choice;
        choice.datasetPath = link.datasetPath;
        for (const auto &m : link.data) {
            // do not choose incomplete data by default, it may still be copied from the computer that recorded it
            if (scan.externalData.value(m.dataIndex).complete)
                choice.dataIndices.append(m.dataIndex);
        }
        if (!choice.dataIndices.isEmpty())
            plan.external.append(choice);
    }
    return plan;
}

QStringList describePlan(const RepairPlan &plan, const ScanResult &scan)
{
    QStringList lines;
    const auto report = scan.collection(plan.collectionPath);
    if (report == nullptr)
        return lines;

    if (plan.recover && report->collectionFinished) {
        lines.append(QStringLiteral(
            "Complete the datasets whose recording was interrupted, and mark them as "
            "recovered. The recording itself is complete and stays as it is."));
    } else if (plan.recover) {
        lines.append(QStringLiteral("Complete the interrupted recording, and mark it as recovered."));
        if (report->knownLengthMsec.has_value())
            lines.append(QStringLiteral("Keep its length of %1 s, which Syntalos recorded when it stopped the run.")
                             .arg(formatSeconds(*report->knownLengthMsec)));
        else if (const auto length = report->estimatedLengthMsec())
            lines.append(QStringLiteral("Record its length as about %1 s, %2.")
                             .arg(
                                 formatSeconds(*length),
                                 report->recordedLengthMsec.has_value()
                                     ? QStringLiteral("as far as the recorded data reaches")
                                     : QStringLiteral("from the time data was last written")));
        if (!plan.input.subjectId.isEmpty() && plan.input.subjectId != report->subjectId)
            lines.append(QStringLiteral("Set the subject ID to '%1'.").arg(plan.input.subjectId));
        if (!plan.input.experimenter.isEmpty() && report->experimenter.isEmpty())
            lines.append(QStringLiteral("Set the experimenter to '%1'.").arg(plan.input.experimenter));
        for (const auto &issue : report->issues) {
            const auto prefix = issue.reportOnly() ? QStringLiteral("Left as is: ") : QString();
            lines.append(QStringLiteral("%1%2: %3").arg(prefix, relPath(report->path, issue.path), issue.message));
        }
    }

    for (const auto &choice : plan.external) {
        const auto link = findLink(*report, choice.datasetPath);
        if (link == nullptr || choice.dataIndices.isEmpty())
            continue;
        const auto sourceName = link->source->name();
        for (const auto idx : choice.dataIndices) {
            const auto &data = scan.externalData[idx];
            const auto inPlace = std::ranges::any_of(link->data, [idx](const ExternalDataMatch &m) {
                return m.dataIndex == idx && m.match == ExternalMatch::InPlace;
            });
            if (inPlace) {
                lines.append(
                    QStringLiteral("Register the %1 data %2, which was moved to %3 before.")
                        .arg(sourceName, QFileInfo(data.path).fileName(), relPath(report->path, link->dataDir())));
                continue;
            }
            lines.append(
                QStringLiteral("%1 the %2 data %3 (%4) to %5.%6")
                    .arg(
                        plan.copyExternal ? QStringLiteral("Copy") : QStringLiteral("Move"),
                        sourceName,
                        data.path,
                        formatBytes(data.totalBytes),
                        relPath(report->path, link->dataDir()),
                        data.complete ? QString() : QStringLiteral(" Some of its files are incomplete or missing.")));
        }
        if (link->datasetPath != QDir(link->groupDir).filePath(link->nameInGroup))
            lines.append(QStringLiteral("Move the dataset '%1' into the group '%2'%3.")
                             .arg(
                                 link->datasetName,
                                 link->groupName,
                                 link->nameInGroup != link->datasetName
                                     ? QStringLiteral(" as '%1'").arg(link->nameInGroup)
                                     : QString()));
    }

    return lines;
}

namespace
{

/**
 * Carries out a plan, and keeps track of everything that was done.
 */
class Executor
{
public:
    Executor(const RepairPlan &plan, const ScanResult &scan, const LogFn &log, const ProgressFn &progress)
        : m_plan(plan),
          m_scan(scan),
          m_log(log),
          m_progress(progress),
          m_collPath(plan.collectionPath)
    {
        // keep the UTC offset in the start time, to have it in the report and the metadata
        const auto now = QDateTime::currentDateTime();
        m_startTime = now.toOffsetFromUtc(now.offsetFromUtc());
        m_doctorDir = QDir(m_collPath)
                          .filePath(QStringLiteral("%1/%2").arg(
                              DOCTOR_DIR_NAME,
                              m_startTime.toString(QStringLiteral("yyyyMMdd-HHmmss"))));
        m_backupDir = QDir(m_doctorDir).filePath(QStringLiteral("backup"));
    }

    std::expected<std::optional<QString>, Error> run()
    {
        const auto report = m_scan.collection(m_collPath);
        if (report == nullptr)
            return std::unexpected(QStringLiteral("%1 is not a known recording.").arg(m_collPath));

        std::expected<void, Error> r;
        if (m_plan.recover) {
            if (report->state != CollectionState::Unfinished)
                return std::unexpected(
                    QStringLiteral("The recording is not unfinished, there is nothing to complete."));
            // backups and the report are only written for a repair
            if (!QDir().mkpath(m_doctorDir))
                return std::unexpected(QStringLiteral("Unable to create %1.").arg(m_doctorDir));
            r = recover();
        }
        for (const auto &choice : m_plan.external) {
            if (!r)
                break;
            r = combineExternal(*report, choice);
        }
        if (!r)
            logChange(
                r.error().cancelled ? QStringLiteral("Stopped, because the operation was cancelled.")
                                    : QStringLiteral("Stopped because of an error: %1").arg(r.error().message));

        if (!m_plan.recover) {
            if (!r)
                return std::unexpected(r.error());
            return std::nullopt;
        }

        const auto reportFile = writeReport(r.has_value());
        if (!reportFile)
            logChange(QStringLiteral("Warning: %1").arg(reportFile.error()));
        if (!r) {
            auto error = r.error();
            if (reportFile)
                error.message = QStringLiteral("%1 What was done until then is listed in %2.")
                                    .arg(error.message, *reportFile);
            return std::unexpected(error);
        }
        if (!reportFile)
            return std::nullopt;
        return *reportFile;
    }

private:
    void logChange(const QString &msg)
    {
        // the stored text must not tell where the collection was on this computer
        m_changes.append(makePathsRelative(msg, m_collPath, m_scan.rootDir));
        if (m_log)
            m_log(msg);
    }

    QString rel(const QString &path) const
    {
        return relPath(m_collPath, path);
    }

    std::expected<void, QString> backupFile(const QString &fname)
    {
        if (!QFileInfo(fname).isFile())
            return {};
        const auto dst = QDir(m_backupDir).filePath(rel(fname));
        if (QFileInfo::exists(dst))
            return {}; // the file was backed up before it was first changed
        if (!QDir().mkpath(QFileInfo(dst).absolutePath()) || !QFile::copy(fname, dst)
            || QFileInfo(dst).size() != QFileInfo(fname).size())
            return std::unexpected(QStringLiteral("Unable to back up %1.").arg(fname));
        if (auto r = syncToDisk(dst); !r)
            return r;
        m_backups.append(
            QStringLiteral("`%1`: copy of the original file").arg(QDir(m_doctorDir).relativeFilePath(dst)));
        return {};
    }

    std::expected<void, QString> backupTail(const QString &fname, qint64 offset)
    {
        QFile in(fname);
        if (!in.open(QIODevice::ReadOnly) || !in.seek(offset))
            return std::unexpected(QStringLiteral("Unable to read %1 for a backup.").arg(fname));
        const auto dst = QDir(m_backupDir).filePath(rel(fname) + QStringLiteral(".tail"));
        if (!QDir().mkpath(QFileInfo(dst).absolutePath()))
            return std::unexpected(QStringLiteral("Unable to create %1.").arg(QFileInfo(dst).absolutePath()));
        QFile out(dst);
        if (!out.open(QIODevice::WriteOnly))
            return std::unexpected(QStringLiteral("Unable to write %1.").arg(dst));
        while (!in.atEnd()) {
            const auto buf = in.read(4 * 1024 * 1024);
            if (buf.isEmpty())
                return std::unexpected(QStringLiteral("Unable to read %1: %2").arg(fname, in.errorString()));
            if (out.write(buf) != buf.size())
                return std::unexpected(QStringLiteral("Unable to write %1: %2").arg(dst, out.errorString()));
        }
        // flush the backup to disk, and check that it is complete
        if (!out.flush())
            return std::unexpected(QStringLiteral("Unable to write %1: %2").arg(dst, out.errorString()));
        out.close();
        if (out.error() != QFileDevice::NoError || QFileInfo(dst).size() != in.size() - offset)
            return std::unexpected(QStringLiteral("Unable to write %1: %2").arg(dst, out.errorString()));
        if (auto r = syncToDisk(dst); !r)
            return r;
        m_backups.append(QStringLiteral(
                             "`%1`: data that was cut off at byte %2 of `%3`. To restore it, cut the "
                             "file to %2 bytes and append this one.")
                             .arg(QDir(m_doctorDir).relativeFilePath(dst))
                             .arg(offset)
                             .arg(rel(fname)));
        return {};
    }

    std::expected<void, QString> repairIssue(const Issue &issue)
    {
        switch (issue.kind) {
        case IssueKind::TsyncUnfinished:
        case IssueKind::TsyncNoTimestamps: {
            TimeSyncFileChecker checker;
            if (!checker.open(issue.path.toStdString()) || checker.isFinalized())
                return {};
            if (auto r = backupFile(issue.path); !r)
                return r;
            if (auto res = checker.finalize(); !res)
                return unexpectedFrom(res.error());
            if (auto r = syncToDisk(issue.path); !r)
                return r;
            logChange(QStringLiteral("%1: closed the last block, %2 timestamps")
                          .arg(rel(issue.path))
                          .arg(checker.entryCount()));
            return {};
        }
        case IssueKind::RhdPartialBlock:
        case IssueKind::TextPartialLine: {
            if (QFileInfo(issue.path).size() <= issue.keepBytes)
                return {};
            if (auto r = backupTail(issue.path, issue.keepBytes); !r)
                return r;
            std::error_code ec;
            fs::resize_file(issue.path.toStdString(), static_cast<uintmax_t>(issue.keepBytes), ec);
            if (ec)
                return std::unexpected(
                    QStringLiteral("Unable to cut %1: %2").arg(issue.path, QString::fromStdString(ec.message())));
            if (auto r = syncToDisk(issue.path); !r)
                return r;
            logChange(QStringLiteral("%1: cut off an incomplete end, %2 bytes are kept")
                          .arg(rel(issue.path))
                          .arg(issue.keepBytes));
            return {};
        }
        case IssueKind::ZarrMismatch: {
            const auto arrays = inspectZarrStore(QFileInfo(issue.path).absolutePath());
            if (!arrays)
                return std::unexpected(arrays.error());
            for (const auto &a : *arrays) {
                if (a.arrayDir != issue.path)
                    continue;
                if (auto r = backupFile(QDir(a.arrayDir).filePath(QStringLiteral("zarr.json"))); !r)
                    return r;
                const auto cut = zarrShardCutOffset(a, issue.zarrChunks);
                if (cut >= 0) {
                    if (auto r = backupTail(a.shardFile, cut); !r)
                        return r;
                }
                if (auto r = zarrFixArray(a, issue.zarrChunks); !r)
                    return r;
                if (auto r = syncToDisk(a.shardFile); !r)
                    return r;
                logChange(QStringLiteral("%1: set the array to %2 rows in %3 chunks")
                              .arg(rel(issue.path))
                              .arg(issue.zarrChunks * a.innerRows)
                              .arg(issue.zarrChunks));
                return {};
            }
            return std::unexpected(QStringLiteral("The Zarr array %1 has vanished.").arg(issue.path));
        }
        case IssueKind::TsyncDamaged:
        case IssueKind::EmptyDataFile:
        case IssueKind::NoDataFound:
            // these files are only removed from the manifest of their dataset
            return {};
        case IssueKind::RhdUnreadable:
        case IssueKind::ZarrUnrepairable:
        case IssueKind::OrphanDirectory:
        case IssueKind::DatasetUnreadable:
            return {};
        }
        return {};
    }

    std::expected<void, QString> backupMetadata(EDLUnit *unit)
    {
        const auto dir = QString::fromStdString(unit->path().string());
        for (const auto &fname : {QString::fromLatin1(MANIFEST_FILE_NAME), QStringLiteral("attributes.toml")}) {
            if (auto r = backupFile(QDir(dir).filePath(fname)); !r)
                return r;
        }
        return {};
    }

    /**
     * Give a unit without creation time the creation time of the closest unit above it
     * that has one, and log the change. A unit can not be saved without a creation time.
     */
    void ensureTimeCreated(EDLUnit *unit)
    {
        if (unit->timeCreated().has_value())
            return;
        auto time = edlCurrentDateTime();
        for (auto p = unit->parent(); p != nullptr; p = p->parent()) {
            if (const auto t = p->timeCreated()) {
                time = *t;
                break;
            }
        }
        unit->setTimeCreated(time);
        logChange(QStringLiteral("%1: had no creation time, and got the one of the unit it belongs to")
                      .arg(rel(QString::fromStdString(unit->path().string()))));
    }

    std::expected<void, QString> completeGroup(EDLGroup *group, const QSet<QString> &unlisted)
    {
        for (const auto &child : group->children()) {
            if (auto g = dynamic_cast<EDLGroup *>(child.get())) {
                // save the group before the units in it, in the order Syntalos saves them
                if (g->state() == EDLUnitState::RECORDING) {
                    if (auto r = backupMetadata(g); !r)
                        return r;
                    ensureTimeCreated(g);
                    g->setState(EDLUnitState::RECOVERED);
                    if (auto r = g->saveSelf(); !r)
                        return unexpectedFrom(r.error());
                }
                if (auto r = completeGroup(g, unlisted); !r)
                    return r;
                continue;
            }

            auto dset = dynamic_cast<EDLDataset *>(child.get());
            if (dset == nullptr || dset->state() != EDLUnitState::RECORDING)
                continue;
            if (auto r = backupMetadata(dset); !r)
                return r;

            if (auto r = dset->resolveScanPatterns(); !r)
                return unexpectedFrom(r.error());
            const auto isUnlisted = [&](const EDLDataPart &part) {
                return unlisted.contains(QString::fromStdString(dset->pathForDataPart(part).string()));
            };
            auto dataFile = dset->dataFile();
            std::erase_if(dataFile.parts, isUnlisted);
            if (auto r = dset->setDataFile(dataFile.parts.empty() ? EDLDataFile() : dataFile); !r)
                return unexpectedFrom(r.error());
            std::vector<EDLDataFile> auxFiles;
            for (auto adf : dset->auxDataFiles()) {
                std::erase_if(adf.parts, isUnlisted);
                if (!adf.parts.empty())
                    auxFiles.push_back(std::move(adf));
            }
            if (auto r = dset->setAuxDataFiles(auxFiles); !r)
                return unexpectedFrom(r.error());

            ensureTimeCreated(dset);
            dset->setState(EDLUnitState::RECOVERED);
            if (auto r = dset->saveSelf(); !r)
                return unexpectedFrom(r.error());
        }
        return {};
    }

    std::expected<void, QString> recover()
    {
        // inspect the recording again, in case it changed since it was scanned
        const auto report = inspectCollection(m_collPath);
        if (report.state != CollectionState::Unfinished)
            return std::unexpected(QStringLiteral("The recording is no longer unfinished."));
        if (!report.recoverable())
            return std::unexpected(QStringLiteral(
                "The recording can not be completed, as the files of some of its datasets can not be listed."));

        // repair the data files before the metadata is completed
        QSet<QString> unlisted;
        for (const auto &issue : report.issues) {
            if (issue.reportOnly())
                continue;
            if (auto r = repairIssue(issue); !r)
                return r;
            if (issue.unlist) {
                unlisted.insert(issue.path);
                logChange(QStringLiteral("%1: no longer listed as data").arg(rel(issue.path)));
            }
        }

        auto loaded = EDLCollection::load(m_collPath.toStdString());
        if (!loaded)
            return unexpectedFrom(loaded.error());
        auto collection = *loaded;

        if (auto r = completeGroup(collection.get(), unlisted); !r)
            return r;

        // the metadata of the collection itself is not changed if it is final already
        if (report.collectionFinished) {
            logChange(QStringLiteral("Marked the interrupted datasets as recovered."));
            return {};
        }

        // store the experiment information the user gave
        if (auto r = backupMetadata(collection.get()); !r)
            return r;
        auto attrs = collection->attributes();
        const auto &input = m_plan.input;
        if (!input.subjectId.isEmpty())
            attrs["subject_id"] = input.subjectId.toStdString();
        if (!input.experimenter.isEmpty() && collection->authors().empty())
            collection->addAuthor(EDLAuthor(input.experimenter.toStdString(), {}));

        auto comment = input.userComment.trimmed();
        if (!comment.contains(RECOVERY_COMMENT_MARKER)) {
            if (!comment.isEmpty())
                comment += QLatin1Char('\n');
            comment += QStringLiteral("Recovered on %1 %2.")
                           .arg(m_startTime.toString(QStringLiteral("yyyy-MM-dd")), RECOVERY_COMMENT_MARKER);
        }
        attrs["user_comment"] = comment.toStdString();

        attrs["success"] = false;
        // if the length is known, Syntalos stopped the run itself, but could not finish it
        auto failureReason = report.knownLengthMsec.has_value()
                                 ? QStringLiteral(
                                       "Syntalos could not finish the run. Its metadata was completed "
                                       "afterwards with EDL Doctor.")
                                 : QStringLiteral(
                                       "The recording was interrupted, most likely because Syntalos "
                                       "crashed. Its metadata was completed afterwards with EDL Doctor.");
        if (const auto it = attrs.find("failure_reason"); it != attrs.end()) {
            if (const auto s = it->second.get<std::string>())
                failureReason = QString::fromStdString(*s) + QLatin1Char('\n') + failureReason;
        }
        attrs["failure_reason"] = failureReason.toStdString();

        MetaArray estimated;
        if (!report.knownLengthMsec.has_value()) {
            if (const auto length = report.estimatedLengthMsec()) {
                attrs["recording_length_msec"] = static_cast<int64_t>(*length);
                estimated.push_back(MetaValue{"recording_length_msec"});
            }
        }
        // Syntalos sets the creation time of a collection when the run ends. Unless it saved the
        // metadata when it stopped the run, we have to estimate that time.
        auto endTime = report.lastDataModified;
        if (report.timeStarted.isValid() && report.estimatedLengthMsec().has_value())
            endTime = report.timeStarted.addMSecs(*report.estimatedLengthMsec());
        if (endTime.isValid() && !report.knownLengthMsec.has_value()) {
            const auto msecs = std::chrono::milliseconds(endTime.toMSecsSinceEpoch());
            collection->setTimeCreated(EdlDateTime(
                std::chrono::current_zone(),
                std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::time_point(msecs))));
            estimated.push_back(MetaValue{"time_created"});
        }

        MetaArray changes;
        for (const auto &c : m_changes)
            changes.push_back(MetaValue{c.toStdString()});
        MetaStringMap doctorInfo;
        doctorInfo["version"] = std::string(PROJECT_VERSION);
        doctorInfo["time"] = m_startTime.toString(Qt::ISODate).toStdString();
        doctorInfo["estimated"] = estimated;
        doctorInfo["changes"] = changes;
        attrs["edl_doctor"] = doctorInfo;
        collection->setAttributes(attrs);

        collection->setState(EDLUnitState::RECOVERED);
        if (auto r = collection->saveSelf(); !r)
            return unexpectedFrom(r.error());
        logChange(QStringLiteral("Marked the recording as recovered."));
        return {};
    }

    /**
     * Check that nothing is in the way at the places the module's dataset
     * and the external data are moved to.
     */
    std::expected<void, QString> checkDestination(
        const ExternalLink &link,
        const QString &moduleDir,
        const QList<ExternalData> &dataList) const
    {
        const auto dataDir = link.dataDir();
        const auto manifestName = QLatin1StringView(MANIFEST_FILE_NAME);
        if (QFileInfo::exists(QDir(link.groupDir).filePath(manifestName)) && !hasManifestOfType(link.groupDir, "group"))
            return std::unexpected(
                QStringLiteral("%1 exists already, and is no EDL group. Please rename it.").arg(link.groupDir));
        if (QFileInfo::exists(QDir(dataDir).filePath(manifestName)))
            return std::unexpected(QStringLiteral("%1 exists already.").arg(dataDir));
        if (QFileInfo::exists(moduleDir) && moduleDir != link.datasetPath)
            return std::unexpected(QStringLiteral("%1 exists already.").arg(moduleDir));

        QSet<QString> destNames;
        for (const auto &data : dataList) {
            const auto name = QFileInfo(data.path).fileName();
            if (destNames.contains(name))
                return std::unexpected(
                    QStringLiteral("Two of the chosen %1 directories are named %2. Please choose only one.")
                        .arg(link.source->name(), name));
            destNames.insert(name);
            if (!isInDir(data.path, dataDir) && QFileInfo::exists(QDir(dataDir).filePath(name)))
                return std::unexpected(QStringLiteral("%1 exists already.").arg(QDir(dataDir).filePath(name)));
        }
        return {};
    }

    std::expected<void, QString> createGroup(const ExternalLink &link, const Uuid &collectionId)
    {
        if (QFileInfo::exists(QDir(link.groupDir).filePath(QLatin1StringView(MANIFEST_FILE_NAME))))
            return {};
        EDLGroup group;
        group.setPath(link.groupDir.toStdString());
        group.setCollectionId(collectionId);
        group.setTimeCreated(edlCurrentDateTime());
        if (auto r = group.saveSelf(); !r)
            return unexpectedFrom(r.error());
        if (auto r = syncToDisk(QFileInfo(link.groupDir).absolutePath()); !r)
            return r;
        logChange(QStringLiteral("Created the group %1").arg(link.groupName));
        return {};
    }

    /**
     * Move the dataset of the module into the group it shares with the external data.
     */
    std::expected<void, QString> moveModuleDataset(const ExternalLink &link, const QString &moduleDir)
    {
        if (link.datasetPath == moduleDir)
            return {};
        std::error_code ec;
        fs::rename(link.datasetPath.toStdString(), moduleDir.toStdString(), ec);
        if (ec)
            return std::unexpected(QStringLiteral("Unable to move %1 to %2: %3")
                                       .arg(link.datasetPath, moduleDir, QString::fromStdString(ec.message())));
        for (const auto &dir : {QFileInfo(link.datasetPath).absolutePath(), link.groupDir}) {
            if (auto r = syncToDisk(dir); !r)
                return r;
        }
        logChange(QStringLiteral("Moved the dataset %1 to %2").arg(rel(link.datasetPath), rel(moduleDir)));
        return {};
    }

    /**
     * Move or copy directories with external data into a directory, unless they are in it already.
     * Returns the directory the data came from, which is empty if nothing had to be transferred.
     */
    std::expected<QString, Error> transferData(const QList<ExternalData> &dataList, const QString &dataDir)
    {
        qint64 bytesTotal = 0;
        for (const auto &data : dataList)
            bytesTotal += data.totalBytes;
        qint64 bytesBefore = 0;

        QString sourceDir;
        for (const auto &data : dataList) {
            if (isInDir(data.path, dataDir)) {
                logChange(QStringLiteral("%1 is in place already").arg(rel(data.path)));
            } else {
                const auto dataProgress = [&](qint64 done, qint64) {
                    return m_progress ? m_progress(bytesBefore + done, bytesTotal) : true;
                };
                const auto warning = transferExternalData(
                    data,
                    dataDir,
                    m_plan.copyExternal,
                    m_plan.verifyChecksums,
                    dataProgress);
                if (!warning)
                    return std::unexpected(warning.error());
                if (sourceDir.isEmpty())
                    sourceDir = QFileInfo(data.path).absolutePath();
                logChange(QStringLiteral("%1 %2 to %3")
                              .arg(
                                  m_plan.copyExternal ? QStringLiteral("Copied") : QStringLiteral("Moved"),
                                  data.path,
                                  rel(QDir(dataDir).filePath(QFileInfo(data.path).fileName()))));
                if (!warning->isEmpty())
                    logChange(QStringLiteral("Warning: %1").arg(*warning));
            }
            bytesBefore += data.totalBytes;
        }
        return sourceDir;
    }

    /**
     * Save the manifest of the dataset that holds the external data,
     * and add the auxiliary files of the data to it.
     */
    std::expected<void, QString> saveDataDataset(
        const ExternalLink &link,
        const QList<ExternalData> &dataList,
        const QString &moduleDir,
        const Uuid &collectionId,
        const QString &sourceDir)
    {
        const auto dataDir = link.dataDir();

        // every data directory is one part of the data, under its original name
        EDLDataFile dataFile;
        dataFile.fileType = link.source->id().toStdString();
        dataFile.summary = QStringLiteral("%1 recording").arg(link.source->name()).toStdString();
        QList<ExternalAuxFile> auxSources;
        for (const auto &data : dataList) {
            dataFile.parts.push_back(EDLDataPart(QFileInfo(data.path).fileName().toStdString()));
            for (const auto &aux : data.auxFiles) {
                if (!std::ranges::contains(auxSources, aux.path, &ExternalAuxFile::path))
                    auxSources.append(aux);
            }
        }

        EDLDataset dset;
        dset.setPath(dataDir.toStdString());
        dset.setCollectionId(collectionId);
        dset.setTimeCreated(edlCurrentDateTime());
        if (auto r = dset.setDataFile(dataFile); !r)
            return unexpectedFrom(r.error());

        std::vector<EDLDataFile> auxFiles;
        for (const auto &aux : auxSources) {
            if (!isInDir(aux.path, dataDir)) {
                const auto warning = transferPlainFile(aux.path, dataDir, m_plan.copyExternal);
                if (!warning)
                    return std::unexpected(warning.error());
                if (!warning->isEmpty())
                    logChange(QStringLiteral("Warning: %1").arg(*warning));
            }
            EDLDataFile adf;
            adf.fileType = aux.fileType.toStdString();
            adf.summary = aux.summary.toStdString();
            adf.parts.push_back(EDLDataPart(QFileInfo(aux.path).fileName().toStdString()));
            auxFiles.push_back(adf);
        }
        if (auto r = dset.setAuxDataFiles(auxFiles); !r)
            return unexpectedFrom(r.error());

        MetaStringMap doctorInfo;
        doctorInfo["version"] = std::string(PROJECT_VERSION);
        doctorInfo["time"] = m_startTime.toString(Qt::ISODate).toStdString();
        doctorInfo["operation"] = m_plan.copyExternal ? "copied" : "moved";
        if (!sourceDir.isEmpty())
            doctorInfo["source_dir"] = rel(sourceDir).toStdString();
        auto attrs = link.source->dataAttributes(link, dataList, moduleDir);
        attrs["edl_doctor"] = doctorInfo;
        dset.setAttributes(attrs);
        if (auto r = dset.saveSelf(); !r)
            return unexpectedFrom(r.error());
        return {};
    }

    /**
     * Combine the chosen external data with the dataset of the module that
     * controlled its recording, in one group.
     */
    std::expected<void, Error> combineExternal(const CollectionReport &scanReport, const ExternalChoice &choice)
    {
        const auto link = findLink(scanReport, choice.datasetPath);
        if (link == nullptr)
            return std::unexpected(
                QStringLiteral("%1 is no dataset that external data can be added to.").arg(choice.datasetPath));
        const auto sourceName = link->source->name();
        if (link->integrated)
            return std::unexpected(QStringLiteral("%1 data was already added to %2.").arg(sourceName, link->groupName));
        if (choice.dataIndices.isEmpty())
            return {};

        QList<ExternalData> dataList;
        for (const auto idx : choice.dataIndices) {
            if (idx < 0 || idx >= m_scan.externalData.size())
                return std::unexpected(QStringLiteral("The external data %1 is not known.").arg(idx));
            dataList.append(m_scan.externalData[idx]);
        }
        std::ranges::sort(dataList, {}, &ExternalData::sequence);

        const auto moduleDir = QDir(link->groupDir).filePath(link->nameInGroup);
        if (auto r = checkDestination(*link, moduleDir, dataList); !r)
            return r;

        auto collection = EDLCollection::load(m_collPath.toStdString());
        if (!collection)
            return unexpectedFrom(collection.error());
        const auto collectionId = (*collection)->collectionId();

        // the manifest of the dataset with the external data is saved last: without it,
        // the next scan treats the merge as unfinished and continues it
        if (auto r = createGroup(*link, collectionId); !r)
            return r;
        if (auto r = moveModuleDataset(*link, moduleDir); !r)
            return r;
        const auto sourceDir = transferData(dataList, link->dataDir());
        if (!sourceDir)
            return std::unexpected(sourceDir.error());
        if (auto r = saveDataDataset(*link, dataList, moduleDir, collectionId, *sourceDir); !r)
            return r;

        logChange(QStringLiteral("Added the %1 data to the group %2.").arg(sourceName, link->groupName));
        return {};
    }

    /**
     * Write a report of all changes into the collection, and return its filename.
     */
    std::expected<QString, QString> writeReport(bool success)
    {
        QStringList lines;
        lines.append(QStringLiteral("# EDL Doctor report"));
        lines.append(QString());
        lines.append(QStringLiteral("Recording: %1").arg(QFileInfo(QDir::cleanPath(m_collPath)).fileName()));
        lines.append(QStringLiteral("Date: %1").arg(m_startTime.toString(Qt::ISODate)));
        lines.append(QStringLiteral("EDL Doctor version: %1").arg(QStringLiteral(PROJECT_VERSION)));
        lines.append(QStringLiteral("Result: %1").arg(success ? QStringLiteral("success") : QStringLiteral("failed")));
        lines.append(QString());
        lines.append(QStringLiteral("## Changes"));
        lines.append(QString());
        for (const auto &c : m_changes)
            lines.append(QStringLiteral("* %1").arg(c));
        if (m_changes.isEmpty())
            lines.append(QStringLiteral("None."));
        lines.append(QString());
        lines.append(QStringLiteral("## Backups"));
        lines.append(QString());
        if (m_backups.isEmpty()) {
            lines.append(QStringLiteral("None, no existing data was changed."));
        } else {
            lines.append(QStringLiteral(
                "Everything that was changed or cut off is kept here, relative to this "
                "directory:"));
            lines.append(QString());
            for (const auto &b : m_backups)
                lines.append(QStringLiteral("* %1").arg(b));
        }
        lines.append(QString());

        const auto fname = QDir(m_doctorDir).filePath(QStringLiteral("report.md"));
        const auto data = lines.join(QLatin1Char('\n')).toUtf8();
        QFile f(fname);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate) || f.write(data) != data.size() || !f.flush())
            return std::unexpected(QStringLiteral("Unable to write %1: %2").arg(fname, f.errorString()));
        return fname;
    }

    const RepairPlan &m_plan;
    const ScanResult &m_scan;
    LogFn m_log;
    ProgressFn m_progress;
    QString m_collPath;
    QString m_doctorDir;
    QString m_backupDir;
    QDateTime m_startTime;
    QStringList m_changes;
    QStringList m_backups;
};

} // namespace

std::expected<std::optional<QString>, Error> executePlan(
    const RepairPlan &plan,
    const ScanResult &scan,
    const LogFn &log,
    const ProgressFn &progress)
{
    Executor executor(plan, scan, log, progress);
    return executor.run();
}

} // namespace EdlDoctor
