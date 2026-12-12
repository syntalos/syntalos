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

#include <QCryptographicHash>
#include <QDirIterator>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QtTest>
#include <bit>

#include "datactl/edlstorage.h"
#include "datactl/tsyncfile.h"
#include "doctor.h"
#include "repair.h"
#include "scanreport.h"
#include "zarrcheck.h"

using namespace Syntalos;
using namespace EdlDoctor;

namespace
{

void writeFile(const QString &fname, const QByteArray &data)
{
    QDir().mkpath(QFileInfo(fname).absolutePath());
    QFile f(fname);
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    f.write(data);
}

QByteArray readFile(const QString &fname)
{
    QFile f(fname);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return f.readAll();
}

void appendU64(QByteArray &buf, quint64 v)
{
    if constexpr (std::endian::native == std::endian::big)
        v = std::byteswap(v);
    buf.append(reinterpret_cast<const char *>(&v), sizeof(v));
}

/**
 * Write a tsync file with the given number of entries, and cut it off at the end
 * as if the writing process had died.
 */
void writeInterruptedTsync(const QString &fname, const Uuid &collectionId, int entries, int cutBytes)
{
    TimeSyncFileWriter writer;
    writer.setFileName(fname.toStdString());
    writer.setChunkSize(128);
    writer.setTimeDataTypes(TSyncFileDataType::UINT32, TSyncFileDataType::UINT64);
    writer.setTimeUnits(TSyncFileTimeUnit::INDEX, TSyncFileTimeUnit::MICROSECONDS);
    QVERIFY(writer.open("VR Test", collectionId));
    for (int i = 0; i < entries; ++i)
        writer.writeTimes(static_cast<uint64_t>(i), static_cast<uint64_t>(i * 40000));
    QVERIFY(writer.close());
    const auto data = readFile(fname);
    writeFile(fname, data.left(data.size() - cutBytes));
}

/**
 * Write a sharded Zarr array like the Syntalos Zarr writer does, with a zarr.json
 * that only knows about some of the chunks.
 */
void writeZarrArray(const QString &arrayDir, int chunksOnDisk, int chunksInMeta, int innerRows)
{
    QByteArray shard;
    QByteArray index;
    for (int i = 0; i < chunksOnDisk; ++i) {
        const QByteArray chunk(100 + i, static_cast<char>('a' + i));
        appendU64(index, shard.size());
        appendU64(index, chunk.size());
        shard.append(chunk);
    }
    shard.append(index);
    writeFile(arrayDir + QStringLiteral("/c/0"), shard);

    const auto meta = QStringLiteral(R"({
        "zarr_format": 3, "node_type": "array", "data_type": "uint64",
        "shape": [%1],
        "chunk_grid": {"name": "regular", "configuration": {"chunk_shape": [%2]}},
        "chunk_key_encoding": {"name": "default", "configuration": {"separator": "/"}},
        "fill_value": 0,
        "codecs": [{"name": "sharding_indexed", "configuration": {
            "chunk_shape": [%3], "codecs": [{"name": "bytes", "configuration": {"endian": "little"}}],
            "index_codecs": [{"name": "bytes", "configuration": {"endian": "little"}}], "index_location": "end"}}]
    })")
                          .arg(chunksInMeta * innerRows)
                          .arg(std::max(chunksInMeta, 1) * innerRows)
                          .arg(innerRows);
    writeFile(arrayDir + QStringLiteral("/zarr.json"), meta.toUtf8());
}

/**
 * Create a finished collection with a dataset of the SpikeGLX Remote module.
 */
std::shared_ptr<EDLCollection> makeSglxCollection(
    const QString &rootDir,
    const QString &name,
    const QStringList &remoteDatasets = {QStringLiteral("spikeglx-remote")},
    const Uuid &uuid = {})
{
    auto collection = std::make_shared<EDLCollection>(name.toStdString(), uuid);
    collection->setRootPath(rootDir.toStdString());
    for (const auto &dsName : remoteDatasets) {
        auto remote = collection->datasetByName(dsName.toStdString(), EDLCreateFlag::MUST_CREATE).value();
        const auto runName = QStringLiteral("run_%1_%2")
                                 .arg(dsName, QString::fromStdString(collection->collectionShortTag()));
        remote->insertAttribute("spikeglx_version", MetaValue{"SpikeGLX v20260115"});
        remote->insertAttribute("remote_run_name", runName.toStdString());
    }
    if (!collection->save().has_value())
        return nullptr;
    return collection;
}

/**
 * Write a minimal SpikeGLX run, as SpikeGLX does while Syntalos controls it.
 */
QString writeSglxRun(
    const QString &parentDir,
    const QString &runName,
    const QString &collectionId,
    bool complete = true,
    const QString &datasetName = QStringLiteral("spikeglx-remote"))
{
    const auto runDir = QStringLiteral("%1/%2_g0").arg(parentDir, runName);
    const auto base = QStringLiteral("%1/%2_g0_imec0/%2_g0_t0.imec0.ap").arg(runDir, runName);
    const QByteArray binData(770 * 4, 'x');
    writeFile(base + QStringLiteral(".bin"), complete ? binData : binData.left(770));
    writeFile(
        base + QStringLiteral(".meta"),
        QStringLiteral(
            "fileSizeBytes=%1\r\nrmt_sy_collection_id=%2\r\nrmt_sy_run_name=%3\r\nrmt_sy_dataset_name=%4\r\n")
            .arg(binData.size())
            .arg(collectionId, runName, datasetName)
            .toUtf8());
    return runDir;
}

QString runNameFor(const std::shared_ptr<EDLCollection> &collection, const QString &dsName)
{
    return QStringLiteral("run_%1_%2").arg(dsName, QString::fromStdString(collection->collectionShortTag()));
}

const Issue *findIssue(const CollectionReport &report, IssueKind kind)
{
    for (const auto &issue : report.issues) {
        if (issue.kind == kind)
            return &issue;
    }
    return nullptr;
}

} // namespace

class TestEdlDoctor : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void runRecoverInterrupted()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());

        // a recording as Syntalos leaves it when it crashes after the provisional snapshot
        auto collection = std::make_shared<EDLCollection>("Interrupted");
        collection->setRootPath(tmp.path().toStdString());
        MetaStringMap attrs;
        attrs["subject_id"] = "Mouse-1";
        attrs["user_comment"] = "Tried the new stimulus.";
        collection->setAttributes(attrs);

        auto table = collection->datasetByName("table", EDLCreateFlag::MUST_CREATE).value();
        const auto csvPath = QString::fromStdString(table->setDataFile("values.csv").string());

        auto videos = collection->groupByName("videos", EDLCreateFlag::CREATE_OR_OPEN).value();
        auto video = videos->datasetByName("camera", EDLCreateFlag::MUST_CREATE).value();
        video->setDataScanPattern("cam*", "Video recording");
        video->addAuxDataScanPattern("cam*.tsync", "Video timestamps");

        auto sigData = collection->datasetByName("signals", EDLCreateFlag::MUST_CREATE).value();
        sigData->setDataFile("signals.zarr");
        sigData->insertAttribute("sample_rate", MetaValue{2000.0});

        QVERIFY(collection->saveProvisional().has_value());
        const auto collPath = QString::fromStdString(collection->path().string());

        // the data, as the modules wrote it until they were killed
        writeFile(csvPath, "time;value\n1;2\n3;4\n5;");
        writeFile(QString::fromStdString((video->path() / "cam.mkv").string()), {});
        const auto tsyncPath = QString::fromStdString((video->path() / "cam_timestamps.tsync").string());
        writeInterruptedTsync(tsyncPath, collection->collectionId(), 200, 20);
        const auto zarrPath = QString::fromStdString((sigData->path() / "signals.zarr").string());
        writeFile(zarrPath + QStringLiteral("/zarr.json"), R"({"zarr_format": 3, "node_type": "group"})");
        writeZarrArray(zarrPath + QStringLiteral("/data"), 3, 2, 1000);
        writeZarrArray(zarrPath + QStringLiteral("/timestamps"), 4, 4, 1000);
        writeFile(collPath + QStringLiteral("/Orphan Module/rows.tsv"), "1\t2\n");

        // looking at it changes nothing
        const auto csvBefore = readFile(csvPath);
        auto scan = scanDirectory(tmp.path());
        QVERIFY2(scan.has_value(), qPrintable(scan.error_or(QString()).message));
        QCOMPARE(readFile(csvPath), csvBefore);
        QCOMPARE(scan->collections.size(), 1);
        const auto &report = scan->collections.first();
        QCOMPARE(report.state, CollectionState::Unfinished);
        QCOMPARE(report.subjectId, QStringLiteral("Mouse-1"));
        QVERIFY(report.needsAction());
        qDebug().noquote() << scanResultToText(*scan);

        const auto csvIssue = findIssue(report, IssueKind::TextPartialLine);
        QVERIFY(csvIssue != nullptr);
        QCOMPARE(csvIssue->keepBytes, qint64(19));
        const auto mkvIssue = findIssue(report, IssueKind::EmptyDataFile);
        QVERIFY(mkvIssue != nullptr);
        QVERIFY(mkvIssue->unlist);
        QVERIFY(findIssue(report, IssueKind::TsyncUnfinished) != nullptr);
        QVERIFY(findIssue(report, IssueKind::OrphanDirectory) != nullptr);
        int zarrIssues = 0;
        for (const auto &issue : report.issues) {
            if (issue.kind == IssueKind::ZarrMismatch) {
                QCOMPARE(issue.zarrChunks, qint64(3));
                zarrIssues++;
            }
        }
        QCOMPARE(zarrIssues, 2); // data has stale metadata, timestamps are one chunk ahead

        // complete it
        auto plan = defaultPlan(report, *scan);
        QVERIFY(plan.recover);
        QVERIFY(!describePlan(plan, *scan).isEmpty());
        QStringList log;
        auto res = executePlan(plan, *scan, [&](const QString &msg) {
            log.append(msg);
        });
        QVERIFY2(res.has_value(), qPrintable(res.error_or(QString()).message));
        QVERIFY(res->has_value());
        QVERIFY(QFileInfo::exists(res->value()));
        qDebug().noquote() << readFile(res->value());

        // the data files were repaired...
        QCOMPARE(readFile(csvPath), QByteArray("time;value\n1;2\n3;4\n"));
        TimeSyncFileReader tsReader;
        QVERIFY2(tsReader.open(tsyncPath.toStdString()), tsReader.lastError().c_str());
        QCOMPARE(tsReader.times().size(), 199UL); // the cut removed the terminator and part of the last entry
        const auto arrays = inspectZarrStore(zarrPath);
        QVERIFY(arrays.has_value());
        for (const auto &a : *arrays) {
            QVERIFY(a.consistent());
            QCOMPARE(a.shardChunks, qint64(3));
            QCOMPARE(a.metaRows, qint64(3000));
        }

        // ...with backups of everything that was changed
        const auto doctorDir = QDir(collPath).filePath(QStringLiteral("edl-doctor"));
        QStringList backups;
        QDirIterator it(doctorDir, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext())
            backups.append(QDir(doctorDir).relativeFilePath(it.next()));
        qDebug() << backups;
        const auto hasBackup = [&](const QString &suffix) {
            return std::ranges::any_of(backups, [&](const QString &b) {
                return b.endsWith(suffix);
            });
        };
        QVERIFY(hasBackup(QStringLiteral("table/values.csv.tail")));
        QVERIFY(hasBackup(QStringLiteral("videos/camera/cam_timestamps.tsync")));
        QVERIFY(hasBackup(QStringLiteral("signals/signals.zarr/data/zarr.json")));
        QVERIFY(hasBackup(QStringLiteral("signals/signals.zarr/timestamps/c/0.tail")));
        QVERIFY(hasBackup(QStringLiteral("videos/camera/manifest.toml")));

        // ...and the metadata describes the result
        auto loaded = EDLCollection::load(collPath.toStdString());
        QVERIFY(loaded.has_value());
        auto lc = *loaded;
        QCOMPARE(lc->state(), EDLUnitState::RECOVERED);
        const auto lattrs = lc->attributes();
        QCOMPARE(lattrs.at("success"), MetaValue{false});
        QCOMPARE(lattrs.at("subject_id"), MetaValue{"Mouse-1"});
        const auto comment = std::get<std::string>(static_cast<const MetaValue::Base &>(lattrs.at("user_comment")));
        QVERIFY(QString::fromStdString(comment).startsWith(QStringLiteral("Tried the new stimulus.\nRecovered on")));
        QVERIFY(lattrs.contains("edl_doctor"));
        QVERIFY(lattrs.contains("recording_length_msec"));

        auto lvideo = lc->groupByName("videos").value()->datasetByName("camera").value();
        QCOMPARE(lvideo->state(), EDLUnitState::RECOVERED);
        QVERIFY(lvideo->dataFile().parts.empty());
        QCOMPARE(lvideo->auxDataFiles().size(), 1UL);
        QVERIFY(lvideo->dataScanPattern().first.empty());
        QCOMPARE(lc->groupByName("videos").value()->state(), EDLUnitState::RECOVERED);
        auto lsignals = lc->datasetByName("signals").value();
        QCOMPARE(lsignals->attributes().at("sample_rate"), MetaValue{2000.0});

        // nothing is left to do
        auto rescan = scanDirectory(tmp.path());
        QVERIFY(rescan.has_value());
        QCOMPARE(rescan->collections.first().state, CollectionState::Recovered);
        QVERIFY(!rescan->collections.first().needsAction());
    }

    void runCombineSpikeGlx_data()
    {
        QTest::addColumn<bool>("copy");
        QTest::newRow("move") << false;
        QTest::newRow("copy") << true;
    }

    void runCombineSpikeGlx()
    {
        QFETCH(bool, copy);
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());

        // a finished recording with a dataset of the SpikeGLX Remote module
        auto collection = std::make_shared<EDLCollection>("TestRun-1");
        collection->setRootPath((tmp.path() + QStringLiteral("/Mouse-1/2026-12-06")).toStdString());
        auto remote = collection->datasetByName("spikeglx-remote", EDLCreateFlag::MUST_CREATE).value();
        QVERIFY(remote->addAuxDataFile("imec0-samplecount.tsync").has_value());
        const auto runName = QStringLiteral("20261206_Mouse-1_TestRun-1_%1")
                                 .arg(QString::fromStdString(collection->collectionShortTag()));
        remote->insertAttribute("spikeglx_version", MetaValue{"SpikeGLX v20260115"});
        remote->insertAttribute("remote_run_name", runName.toStdString());
        remote->insertAttribute("remote_run_dir", (QStringLiteral("C:/SGL_DATA/") + runName + "_g0").toStdString());
        remote->insertAttribute("last_gate_index", MetaValue{int64_t{0}});
        QVERIFY(collection->save().has_value());
        writeFile(QString::fromStdString((remote->path() / "imec0-samplecount.tsync").string()), "x");
        const auto collPath = QString::fromStdString(collection->path().string());
        const auto collectionManifest = readFile(collPath + QStringLiteral("/manifest.toml"));
        const auto remoteAttrs = readFile(QString::fromStdString((remote->path() / "attributes.toml").string()));

        // the data that was copied over from the SpikeGLX computer
        const auto sglxRoot = tmp.path() + QStringLiteral("/sglx");
        const auto runDir = QStringLiteral("%1/%2_g0").arg(sglxRoot, runName);
        const auto probeBase = QStringLiteral("%1/%2_g0_imec0/%2_g0_t0.imec0.ap").arg(runDir, runName);
        const QByteArray binData(770 * 10, 'x');
        writeFile(probeBase + QStringLiteral(".bin"), binData);
        const auto sha1 = QCryptographicHash::hash(binData, QCryptographicHash::Sha1).toHex().toUpper();
        writeFile(
            probeBase + QStringLiteral(".meta"),
            QStringLiteral(
                "fileSizeBytes=%1\r\nfileSHA1=%2\r\nimSampRate=30000\r\nrmt_sy_collection_id=%3\r\n"
                "rmt_sy_run_name=%4\r\nrmt_sy_dataset_name=spikeglx-remote\r\n")
                .arg(binData.size())
                .arg(QString::fromLatin1(sha1), QString::fromStdString(collection->collectionId().toHex()), runName)
                .toUtf8());
        writeFile(QStringLiteral("%1/%2.errors.txt").arg(sglxRoot, runName), "\n[Err] FETCH: Too late.\n");
        // an unrelated run, which must be left alone
        writeFile(sglxRoot + QStringLiteral("/other_g0/other_g0_t0.nidq.bin"), QByteArray(20, 'y'));
        writeFile(sglxRoot + QStringLiteral("/other_g0/other_g0_t0.nidq.meta"), "fileSizeBytes=20\r\n");

        auto scan = scanDirectory(tmp.path());
        QVERIFY2(scan.has_value(), qPrintable(scan.error_or(QString()).message));
        qDebug().noquote() << scanResultToText(*scan);
        QCOMPARE(scan->externalData.size(), 2);
        const auto report = scan->collection(collPath);
        QVERIFY(report != nullptr);
        QCOMPARE(report->state, CollectionState::Complete);
        QCOMPARE(report->external.size(), 1);
        QCOMPARE(report->external.first().groupName, QStringLiteral("spikeglx"));
        QCOMPARE(report->external.first().nameInGroup, QStringLiteral("sglx-remote"));
        QCOMPARE(report->external.first().data.size(), 1);
        QCOMPARE(report->external.first().data.first().match, ExternalMatch::DatasetName);
        QCOMPARE(scan->unmatchedData().size(), 1);
        QVERIFY(report->needsAction());

        auto plan = defaultPlan(*report, *scan);
        QVERIFY(!plan.recover);
        QCOMPARE(plan.external.size(), 1);
        plan.copyExternal = copy;
        plan.verifyChecksums = copy;
        auto res = executePlan(plan, *scan);
        QVERIFY2(res.has_value(), qPrintable(res.error_or(QString()).message));

        // nothing that existed was changed, so there is nothing to report or back up
        QVERIFY(!res->has_value());
        QVERIFY(!QFileInfo::exists(QDir(collPath).filePath(QStringLiteral("edl-doctor"))));

        // the data is in place, under its original names
        const auto groupDir = collPath + QStringLiteral("/spikeglx");
        const auto dataDir = groupDir + QStringLiteral("/sglx-data");
        QVERIFY(QFileInfo::exists(groupDir + QStringLiteral("/manifest.toml")));
        QCOMPARE(readFile(QStringLiteral("%1/%2_g0/%2_g0_imec0/%2_g0_t0.imec0.ap.bin").arg(dataDir, runName)), binData);
        QVERIFY(QFileInfo::exists(QStringLiteral("%1/%2.errors.txt").arg(dataDir, runName)));
        QCOMPARE(QFileInfo::exists(runDir), copy);
        QVERIFY(QFileInfo::exists(sglxRoot + QStringLiteral("/other_g0/other_g0_t0.nidq.bin")));

        // the dataset of the module moved into the group, unchanged
        QVERIFY(!QFileInfo::exists(collPath + QStringLiteral("/spikeglx-remote")));
        QCOMPARE(readFile(groupDir + QStringLiteral("/sglx-remote/attributes.toml")), remoteAttrs);
        QCOMPARE(readFile(collPath + QStringLiteral("/manifest.toml")), collectionManifest);

        auto loaded = EDLCollection::load(collPath.toStdString());
        QVERIFY2(loaded.has_value(), loaded.has_value() ? "" : loaded.error().c_str());
        auto group = (*loaded)->groupByName("spikeglx").value_or(nullptr);
        QVERIFY(group != nullptr);
        auto sglxData = group->datasetByName("sglx-data").value_or(nullptr);
        QVERIFY(sglxData != nullptr);
        QCOMPARE(sglxData->dataFile().fileType, std::string("spikeglx"));
        QCOMPARE(sglxData->dataFile().parts.size(), 1UL);
        QCOMPARE(QString::fromStdString(sglxData->dataFile().parts[0].filename), runName + QStringLiteral("_g0"));
        QCOMPARE(sglxData->attributes().at("remote_ctl_dataset"), MetaValue{"sglx-remote"});
        const auto doctorInfo = std::get<MetaStringMap>(
            static_cast<const MetaValue::Base &>(sglxData->attributes().at("edl_doctor")));
        QCOMPARE(doctorInfo.at("source_dir"), MetaValue{"../../../sglx"});
        MetaStringMap syncFiles;
        syncFiles["imec0"] = "imec0-samplecount.tsync";
        QCOMPARE(sglxData->attributes().at("sync_files"), MetaValue{syncFiles});
        QCOMPARE(sglxData->auxDataFiles().size(), 1UL);
        QVERIFY(group->datasetByName("sglx-remote").has_value());

        // doing it again changes nothing
        auto rescan = scanDirectory(tmp.path());
        QVERIFY(rescan.has_value());
        const auto rreport = rescan->collection(collPath);
        QCOMPARE(rreport->external.size(), 1);
        QVERIFY(rreport->external.first().integrated);
        if (!copy)
            QVERIFY(!rreport->needsAction());
    }

    void runSglxMatching()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const auto sglxDir = tmp.path() + QStringLiteral("/sglx");

        // a recording with two SpikeGLX modules: each run goes to the dataset it names
        auto twoMods = makeSglxCollection(
            tmp.path(),
            QStringLiteral("TwoProbes"),
            {QStringLiteral("spikeglx-remote"), QStringLiteral("probe-b")});
        QVERIFY(twoMods != nullptr);
        const auto twoModsId = QString::fromStdString(twoMods->collectionId().toHex());
        const auto runA = writeSglxRun(sglxDir, runNameFor(twoMods, QStringLiteral("spikeglx-remote")), twoModsId);
        const auto runB = writeSglxRun(
            sglxDir,
            runNameFor(twoMods, QStringLiteral("probe-b")),
            twoModsId,
            true,
            QStringLiteral("probe-b"));

        // a copy of a recording that has its SpikeGLX data already: the data stays where it is
        auto orig = makeSglxCollection(tmp.path(), QStringLiteral("Original"));
        const auto origId = QString::fromStdString(orig->collectionId().toHex());
        writeSglxRun(sglxDir, runNameFor(orig, QStringLiteral("spikeglx-remote")), origId);
        {
            auto scan = scanDirectory(tmp.path());
            QVERIFY(scan.has_value());
            const auto report = scan->collection(QString::fromStdString(orig->path().string()));
            QVERIFY(executePlan(defaultPlan(*report, *scan), *scan).has_value());
        }
        auto copy = makeSglxCollection(
            tmp.path(),
            QStringLiteral("Copy"),
            {QStringLiteral("spikeglx-remote")},
            orig->collectionId());
        QVERIFY(copy != nullptr);

        // two copies of a recording that both lack their data: we can't tell where the data goes
        auto twinA = makeSglxCollection(tmp.path(), QStringLiteral("TwinA"));
        auto twinB = makeSglxCollection(
            tmp.path(),
            QStringLiteral("TwinB"),
            {QStringLiteral("spikeglx-remote")},
            twinA->collectionId());
        QVERIFY(twinB != nullptr);
        writeSglxRun(
            sglxDir,
            runNameFor(twinA, QStringLiteral("spikeglx-remote")),
            QString::fromStdString(twinA->collectionId().toHex()));

        // incomplete data is found, but not chosen by default
        auto partial = makeSglxCollection(tmp.path(), QStringLiteral("Partial"));
        writeSglxRun(
            sglxDir,
            runNameFor(partial, QStringLiteral("spikeglx-remote")),
            QString::fromStdString(partial->collectionId().toHex()),
            false);

        auto scan = scanDirectory(tmp.path());
        QVERIFY(scan.has_value());
        qDebug().noquote() << scanResultToText(*scan);

        const auto two = scan->collection(QString::fromStdString(twoMods->path().string()));
        QCOMPARE(two->external.size(), 2);
        for (const auto &link : two->external) {
            QCOMPARE(link.data.size(), 1);
            const auto &run = scan->externalData[link.data.first().dataIndex];
            QCOMPARE(run.path, link.datasetName == QStringLiteral("probe-b") ? runB : runA);
            QCOMPARE(
                link.groupName,
                link.datasetName == QStringLiteral("probe-b") ? QStringLiteral("spikeglx-probe-b")
                                                              : QStringLiteral("spikeglx"));
        }

        const auto copyReport = scan->collection(QString::fromStdString(copy->path().string()));
        QCOMPARE(copyReport->external.size(), 1);
        QVERIFY(copyReport->external.first().data.isEmpty());
        QVERIFY(!copyReport->needsAction());
        const auto origReport = scan->collection(QString::fromStdString(orig->path().string()));
        QVERIFY(origReport->external.first().integrated);
        QCOMPARE(origReport->external.first().integratedData.size(), 1);

        for (const auto &twin : {twinA, twinB}) {
            const auto twinReport = scan->collection(QString::fromStdString(twin->path().string()));
            QVERIFY(twinReport->external.first().data.isEmpty());
        }
        QVERIFY(std::ranges::any_of(scan->notes, [](const QString &n) {
            return n.contains(QStringLiteral("could belong to several datasets"));
        }));

        const auto partialReport = scan->collection(QString::fromStdString(partial->path().string()));
        QCOMPARE(partialReport->external.first().data.size(), 1);
        QVERIFY(defaultPlan(*partialReport, *scan).external.isEmpty());
        QCOMPARE(scan->unmatchedData().size(), 1); // the twins' data

        // an earlier attempt was interrupted after moving the data: it is picked up again
        const auto twoPath = QString::fromStdString(twoMods->path().string());
        const auto dataDir = twoPath + QStringLiteral("/spikeglx/sglx-data");
        QDir().mkpath(dataDir);
        QVERIFY(QDir().rename(runA, dataDir + QStringLiteral("/") + QFileInfo(runA).fileName()));
        scan = scanDirectory(tmp.path());
        QVERIFY(scan.has_value());
        const auto resumed = scan->collection(twoPath);
        const auto &resumedLink = resumed->external.first().datasetName == QStringLiteral("spikeglx-remote")
                                      ? resumed->external.first()
                                      : resumed->external.last();
        QCOMPARE(resumedLink.data.size(), 1);
        QCOMPARE(resumedLink.data.first().match, ExternalMatch::InPlace);
        QVERIFY(resumed->needsAction());
        auto res = executePlan(defaultPlan(*resumed, *scan), *scan);
        QVERIFY2(res.has_value(), qPrintable(res.error_or(QString()).message));
        QVERIFY(QFileInfo::exists(dataDir + QStringLiteral("/manifest.toml")));
        QVERIFY(QFileInfo::exists(twoPath + QStringLiteral("/spikeglx-probe-b/sglx-data/manifest.toml")));
        QVERIFY(QFileInfo::exists(twoPath + QStringLiteral("/spikeglx/sglx-remote/manifest.toml")));
        QVERIFY(QFileInfo::exists(twoPath + QStringLiteral("/spikeglx-probe-b/probe-b/manifest.toml")));

        scan = scanDirectory(tmp.path());
        QVERIFY(scan.has_value());
        QVERIFY(!scan->collection(twoPath)->needsAction());

        // interrupted after the module's dataset was moved into its group and the data was moved,
        // but before the data was listed: the data is picked up again
        auto late = makeSglxCollection(tmp.path(), QStringLiteral("Late"));
        const auto latePath = QString::fromStdString(late->path().string());
        const auto lateRun = writeSglxRun(
            sglxDir,
            runNameFor(late, QStringLiteral("spikeglx-remote")),
            QString::fromStdString(late->collectionId().toHex()));
        const auto lateGroup = latePath + QStringLiteral("/spikeglx");
        {
            EDLGroup group;
            group.setPath(lateGroup.toStdString());
            group.setCollectionId(late->collectionId());
            QVERIFY(group.saveSelf().has_value());
        }
        QVERIFY(
            QDir().rename(latePath + QStringLiteral("/spikeglx-remote"), lateGroup + QStringLiteral("/sglx-remote")));
        QDir().mkpath(lateGroup + QStringLiteral("/sglx-data"));
        QVERIFY(QDir().rename(lateRun, lateGroup + QStringLiteral("/sglx-data/") + QFileInfo(lateRun).fileName()));
        // a copy that was interrupted is never taken for data
        writeFile(lateGroup + QStringLiteral("/sglx-data/.other_g0.partial/x.bin"), "x");

        scan = scanDirectory(tmp.path());
        QVERIFY(scan.has_value());
        const auto lateReport = scan->collection(latePath);
        QVERIFY(lateReport->needsAction());
        QCOMPARE(lateReport->external.size(), 1);
        QCOMPARE(lateReport->external.first().groupName, QStringLiteral("spikeglx"));
        QCOMPARE(lateReport->external.first().data.size(), 1);
        QCOMPARE(lateReport->external.first().data.first().match, ExternalMatch::InPlace);
        res = executePlan(defaultPlan(*lateReport, *scan), *scan);
        QVERIFY2(res.has_value(), qPrintable(res.error_or(QString()).message));
        scan = scanDirectory(tmp.path());
        QVERIFY(scan.has_value());
        QVERIFY(scan->collection(latePath)->external.first().integrated);
        QVERIFY(!scan->collection(latePath)->needsAction());
    }

    void runSglxDatasetNameMatching()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const auto sglxDir = tmp.path() + QStringLiteral("/sglx");

        // the module was renamed, and the names of the runs tell nothing: only the dataset name
        // that SpikeGLX stored decides where a run belongs
        auto renamed = makeSglxCollection(
            tmp.path(),
            QStringLiteral("Renamed"),
            {QStringLiteral("left-probe"), QStringLiteral("right-probe")});
        QVERIFY(renamed != nullptr);
        const auto renamedId = QString::fromStdString(renamed->collectionId().toHex());
        const auto
            runLeft = writeSglxRun(sglxDir, QStringLiteral("aaa"), renamedId, true, QStringLiteral("left-probe"));
        const auto
            runRight = writeSglxRun(sglxDir, QStringLiteral("bbb"), renamedId, true, QStringLiteral("right-probe"));
        // runs that name no dataset, or one that does not exist, are not added anywhere
        writeSglxRun(sglxDir, QStringLiteral("ccc"), renamedId, true, QString());
        writeSglxRun(sglxDir, QStringLiteral("ddd"), renamedId, true, QStringLiteral("other-probe"));

        // the module's dataset was moved into its group under a new name, then the merge was interrupted
        auto moved = makeSglxCollection(tmp.path(), QStringLiteral("Moved"));
        QVERIFY(moved != nullptr);
        const auto movedPath = QString::fromStdString(moved->path().string());
        const auto movedRun = writeSglxRun(
            sglxDir,
            QStringLiteral("eee"),
            QString::fromStdString(moved->collectionId().toHex()));
        {
            EDLGroup group;
            group.setPath((movedPath + QStringLiteral("/spikeglx")).toStdString());
            group.setCollectionId(moved->collectionId());
            QVERIFY(group.saveSelf().has_value());
        }
        QVERIFY(
            QDir().rename(
                movedPath + QStringLiteral("/spikeglx-remote"),
                movedPath + QStringLiteral("/spikeglx/sglx-remote")));

        auto scan = scanDirectory(tmp.path());
        QVERIFY(scan.has_value());
        qDebug().noquote() << scanResultToText(*scan);

        const auto report = scan->collection(QString::fromStdString(renamed->path().string()));
        QCOMPARE(report->external.size(), 2);
        for (const auto &link : report->external) {
            QCOMPARE(link.data.size(), 1);
            QCOMPARE(link.data.first().match, ExternalMatch::DatasetName);
            QCOMPARE(
                scan->externalData[link.data.first().dataIndex].path,
                link.datasetName == QStringLiteral("left-probe") ? runLeft : runRight);
        }
        QCOMPARE(scan->unmatchedData().size(), 2);
        QVERIFY(std::ranges::any_of(scan->notes, [](const QString &n) {
            return n.contains(QStringLiteral("ccc_g0")) && n.contains(QStringLiteral("does not name the dataset"));
        }));
        QVERIFY(std::ranges::any_of(scan->notes, [](const QString &n) {
            return n.contains(QStringLiteral("ddd_g0")) && n.contains(QStringLiteral("'other-probe'"));
        }));

        const auto movedReport = scan->collection(movedPath);
        QCOMPARE(movedReport->external.size(), 1);
        QCOMPARE(movedReport->external.first().datasetName, QStringLiteral("sglx-remote"));
        QCOMPARE(movedReport->external.first().data.size(), 1);
        QCOMPARE(scan->externalData[movedReport->external.first().data.first().dataIndex].path, movedRun);
        auto res = executePlan(defaultPlan(*movedReport, *scan), *scan);
        QVERIFY2(res.has_value(), qPrintable(res.error_or(QString()).message));
        QVERIFY(QFileInfo::exists(movedPath + QStringLiteral("/spikeglx/sglx-data/eee_g0")));
    }

    void runUnfinishedDatasetInFinishedCollection()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());

        // the run finished, but an out-of-process module died and left its provisional dataset behind
        auto collection = std::make_shared<EDLCollection>("Finished");
        collection->setRootPath(tmp.path().toStdString());
        auto good = collection->datasetByName("good", EDLCreateFlag::MUST_CREATE).value();
        good->setDataFile("good.csv");
        auto worker = collection->datasetByName("worker", EDLCreateFlag::MUST_CREATE).value();
        worker->setDataScanPattern("rows*.tsv", "Rows");
        QVERIFY(worker->saveProvisional().has_value());
        worker->setDetached(true);
        QVERIFY(collection->save().has_value());
        writeFile(QString::fromStdString((good->path() / "good.csv").string()), "1;2\n");
        writeFile(QString::fromStdString((worker->path() / "rows.tsv").string()), "1\t2\n3\t");

        const auto collPath = QString::fromStdString(collection->path().string());
        const auto collManifest = readFile(collPath + QStringLiteral("/manifest.toml"));
        const auto goodManifest = readFile(QString::fromStdString((good->path() / "manifest.toml").string()));

        auto scan = scanDirectory(tmp.path());
        QVERIFY(scan.has_value());
        const auto &report = scan->collections.first();
        QCOMPARE(report.state, CollectionState::Unfinished);
        QVERIFY(report.collectionFinished);
        QVERIFY(findIssue(report, IssueKind::TextPartialLine) != nullptr);

        auto res = executePlan(defaultPlan(report, *scan), *scan);
        QVERIFY2(res.has_value(), qPrintable(res.error_or(QString()).message));

        // only the unfinished dataset was touched
        QCOMPARE(readFile(collPath + QStringLiteral("/manifest.toml")), collManifest);
        QCOMPARE(readFile(QString::fromStdString((good->path() / "manifest.toml").string())), goodManifest);
        auto loaded = EDLCollection::load(collPath.toStdString());
        QVERIFY(loaded.has_value());
        QCOMPARE((*loaded)->state(), EDLUnitState::COMPLETE);
        auto lworker = (*loaded)->datasetByName("worker").value();
        QCOMPARE(lworker->state(), EDLUnitState::RECOVERED);
        QCOMPARE(lworker->dataFile().parts.size(), 1UL);

        scan = scanDirectory(tmp.path());
        QVERIFY(scan.has_value());
        QCOMPARE(scan->collections.first().state, CollectionState::Complete);
    }

    void runUnreadableDatasetBlocksRecovery()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        auto collection = std::make_shared<EDLCollection>("Blocked");
        collection->setRootPath(tmp.path().toStdString());
        auto good = collection->datasetByName("good", EDLCreateFlag::MUST_CREATE).value();
        const auto csvPath = QString::fromStdString(good->setDataFile("values.csv").string());
        auto locked = collection->datasetByName("locked", EDLCreateFlag::MUST_CREATE).value();
        locked->setDataScanPattern("*.bin", "Data");
        QVERIFY(collection->saveProvisional().has_value());
        writeFile(csvPath, "1;2\n3;");
        const auto lockedDir = QString::fromStdString(locked->path().string());

        // the dataset can be entered, but not listed
        QFile::setPermissions(lockedDir, QFileDevice::ExeOwner | QFileDevice::WriteOwner);
        if (QDir(lockedDir).entryList(QDir::Files).contains(QStringLiteral("manifest.toml"))) {
            QFile::setPermissions(lockedDir, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
            QSKIP("Directory permissions are not enforced here (running as root?)");
        }

        auto scan = scanDirectory(tmp.path());
        QFile::setPermissions(lockedDir, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        QVERIFY(scan.has_value());
        const auto &report = scan->collections.first();
        QCOMPARE(report.state, CollectionState::Unfinished);
        QVERIFY(findIssue(report, IssueKind::DatasetUnreadable) != nullptr);
        QVERIFY(!report.recoverable());
        QVERIFY(!report.needsAction());
        QVERIFY(!defaultPlan(report, *scan).recover);

        // forcing it changes nothing
        auto plan = defaultPlan(report, *scan);
        plan.recover = true;
        QFile::setPermissions(lockedDir, QFileDevice::ExeOwner | QFileDevice::WriteOwner);
        auto res = executePlan(plan, *scan);
        QFile::setPermissions(lockedDir, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        QVERIFY(!res.has_value());
        QCOMPARE(readFile(csvPath), QByteArray("1;2\n3;"));
    }

    void runEmergencySnapshot()
    {
        // Syntalos could not stop a stalled module, and saved provisional metadata with the length of the run
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        auto collection = std::make_shared<EDLCollection>("Stalled");
        collection->setRootPath(tmp.path().toStdString());
        MetaStringMap attrs;
        attrs["recording_length_msec"] = int64_t{123456};
        attrs["success"] = false;
        attrs["failure_reason"] = "\"Camera\" stalled on shutdown.";
        collection->setAttributes(attrs);
        // the engine sets the time of the snapshot itself
        collection->setTimeCreated(edlCurrentDateTime());
        auto table = collection->datasetByName("table", EDLCreateFlag::MUST_CREATE).value();
        const auto csvPath = QString::fromStdString(table->setDataFile("values.csv").string());
        QVERIFY(collection->saveProvisional().has_value());
        writeFile(csvPath, "1;2\n");
        const auto snapshotTime = *collection->timeCreated();

        auto scan = scanDirectory(tmp.path());
        QVERIFY(scan.has_value());
        const auto &report = scan->collections.first();
        QCOMPARE(report.knownLengthMsec, std::optional<qint64>(123456));
        QCOMPARE(report.estimatedLengthMsec(), std::optional<qint64>(123456));
        QVERIFY(executePlan(defaultPlan(report, *scan), *scan).has_value());

        auto loaded = EDLCollection::load(collection->path());
        QVERIFY(loaded.has_value());
        const auto lattrs = (*loaded)->attributes();
        QCOMPARE(lattrs.at("recording_length_msec"), MetaValue{int64_t{123456}});
        const auto reason = std::get<std::string>(static_cast<const MetaValue::Base &>(lattrs.at("failure_reason")));
        QVERIFY(QString::fromStdString(reason).startsWith(QStringLiteral("\"Camera\" stalled on shutdown.\n")));
        QCOMPARE(
            std::chrono::floor<std::chrono::seconds>((*loaded)->timeCreated()->get_sys_time()),
            std::chrono::floor<std::chrono::seconds>(snapshotTime.get_sys_time()));
    }

    void runUncheckableDataFiles()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());

        auto collection = std::make_shared<EDLCollection>("Uncheckable");
        collection->setRootPath(tmp.path().toStdString());
        auto intan = collection->datasetByName("intan", EDLCreateFlag::MUST_CREATE).value();
        const auto rhdPath = QString::fromStdString(intan->setDataFile("data.rhd").string());
        auto table = collection->datasetByName("table", EDLCreateFlag::MUST_CREATE).value();
        const auto csvPath = QString::fromStdString(table->setDataFile("values.csv").string());
        auto sigData = collection->datasetByName("signals", EDLCreateFlag::MUST_CREATE).value();
        sigData->setDataFile("signals.zarr");
        QVERIFY(collection->saveProvisional().has_value());

        // an Intan file without a valid header, a table whose first line was never completed,
        // and a Zarr shard that the filesystem filled with zeros after a power loss
        writeFile(rhdPath, QByteArray(64, 'r'));
        writeFile(csvPath, "time;val");
        const auto zarrPath = QString::fromStdString((sigData->path() / "signals.zarr").string());
        writeZarrArray(zarrPath + QStringLiteral("/data"), 2, 2, 1000);
        writeFile(zarrPath + QStringLiteral("/data/c/0"), QByteArray(4 * 1024 * 1024, '\0'));

        QElapsedTimer timer;
        timer.start();
        auto scan = scanDirectory(tmp.path());
        QVERIFY2(scan.has_value(), qPrintable(scan.error_or(QString()).message));
        QVERIFY2(timer.elapsed() < 5000, "checking a zero-filled Zarr shard took too long");
        const auto &report = scan->collections.first();

        const auto rhdIssue = findIssue(report, IssueKind::RhdUnreadable);
        QVERIFY(rhdIssue != nullptr);
        QVERIFY(rhdIssue->reportOnly());
        const auto csvIssue = findIssue(report, IssueKind::EmptyDataFile);
        QVERIFY(csvIssue != nullptr);
        QCOMPARE(csvIssue->path, csvPath);
        QVERIFY(csvIssue->unlist);
        QVERIFY(findIssue(report, IssueKind::TextPartialLine) == nullptr);
        QVERIFY(findIssue(report, IssueKind::ZarrUnrepairable) != nullptr);
        QVERIFY(report.recoverable());

        auto res = executePlan(defaultPlan(report, *scan), *scan);
        QVERIFY2(res.has_value(), qPrintable(res.error_or(QString()).message));

        // the files are untouched, and only the table is no longer listed
        QCOMPARE(readFile(rhdPath), QByteArray(64, 'r'));
        QCOMPARE(readFile(csvPath), QByteArray("time;val"));
        auto loaded = EDLCollection::load(collection->path().string());
        QVERIFY(loaded.has_value());
        QCOMPARE((*loaded)->datasetByName("intan").value()->dataFile().parts.size(), 1UL);
        QVERIFY((*loaded)->datasetByName("table").value()->dataFile().parts.empty());
    }

    void runCombineSpikeGlxNestedGroup()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());

        // the dataset of the SpikeGLX Remote module was placed in a group inside another group
        auto collection = std::make_shared<EDLCollection>("Nested");
        collection->setRootPath(tmp.path().toStdString());
        auto ephys = collection->groupByName("ephys", EDLCreateFlag::CREATE_OR_OPEN).value();
        auto probes = ephys->groupByName("probes", EDLCreateFlag::CREATE_OR_OPEN).value();
        auto remote = probes->datasetByName("spikeglx-remote", EDLCreateFlag::MUST_CREATE).value();
        remote->insertAttribute("spikeglx_version", MetaValue{"SpikeGLX v20260115"});
        remote->insertAttribute("remote_run_name", "nested_run");
        QVERIFY(collection->save().has_value());
        const auto collPath = QString::fromStdString(collection->path().string());
        const auto runDir = writeSglxRun(
            tmp.path() + QStringLiteral("/sglx"),
            QStringLiteral("nested_run"),
            QString::fromStdString(collection->collectionId().toHex()));

        auto scan = scanDirectory(tmp.path());
        QVERIFY2(scan.has_value(), qPrintable(scan.error_or(QString()).message));
        const auto report = scan->collection(collPath);
        QVERIFY(report != nullptr);
        QCOMPARE(report->external.size(), 1);
        const auto &link = report->external.first();
        QCOMPARE(link.groupName, QStringLiteral("ephys/probes"));
        QCOMPARE(link.groupDir, collPath + QStringLiteral("/ephys/probes"));
        QVERIFY(!link.integrated);
        QCOMPARE(link.data.size(), 1);

        const auto plan = defaultPlan(*report, *scan);
        const auto planText = describePlan(plan, *scan).join(QLatin1Char('\n'));
        QVERIFY(planText.contains(QStringLiteral("ephys/probes/sglx-data")));
        QVERIFY(!planText.contains(QStringLiteral("Move the dataset")));
        auto res = executePlan(plan, *scan);
        QVERIFY2(res.has_value(), qPrintable(res.error_or(QString()).message));

        // the run was moved into the group of the module's dataset, and that dataset was not moved
        QVERIFY(!QFileInfo::exists(runDir));
        QVERIFY(QFileInfo::exists(collPath + QStringLiteral("/ephys/probes/sglx-data/nested_run_g0")));
        QVERIFY(QFileInfo::exists(collPath + QStringLiteral("/ephys/probes/spikeglx-remote/manifest.toml")));
        QVERIFY(!QFileInfo::exists(collPath + QStringLiteral("/probes")));

        auto rescan = scanDirectory(tmp.path());
        QVERIFY(rescan.has_value());
        const auto rreport = rescan->collection(collPath);
        QVERIFY(rreport != nullptr);
        QVERIFY(rreport->external.first().integrated);
        QVERIFY(!rreport->needsAction());
    }

    void runMakePathsRelative_data()
    {
        QTest::addColumn<QString>("text");
        QTest::addColumn<QString>("baseDir");
        QTest::addColumn<QString>("rootDir");
        QTest::addColumn<QString>("expected");

        const auto coll = QStringLiteral("/data/m1/coll");
        const auto root = QStringLiteral("/data");
        QTest::newRow("below-base") << "Unable to write /data/m1/coll/videos/cam.tsync: full" << coll << root
                                    << "Unable to write videos/cam.tsync: full";
        QTest::newRow("outside-base") << "Moved /data/sglx/run_g0 to spikeglx/sglx-data/run_g0" << coll << root
                                      << "Moved ../../sglx/run_g0 to spikeglx/sglx-data/run_g0";
        QTest::newRow("relative-untouched")
            << "intan/data/x.rhd: cut off" << coll << root << "intan/data/x.rhd: cut off";
        QTest::newRow("name-repeated") << "Moved /data/m1/data/run_g0 to x" << coll << root
                                       << "Moved ../data/run_g0 to x";
        QTest::newRow("sibling-names") << "/data/m1/coll.bak/x and /data/m1/coll2/y" << coll << root
                                       << "../coll.bak/x and ../coll2/y";
        QTest::newRow("base-quoted") << "Unable to read directory '/data/m1/coll': denied" << coll << coll
                                     << "Unable to read directory '.': denied";
        QTest::newRow("base-at-end") << "Unable to sync /data/m1" << coll << root << "Unable to sync ..";
        QTest::newRow("trailing-slashes") << "see /data/m1/coll/a" << "/data/m1/coll/" << "/data/"
                                          << "see a";
        QTest::newRow("root-is-fs-root") << "Moved /sglx/run_g0 to videos/ x" << "/rec/coll" << "/"
                                         << "Moved ../../sglx/run_g0 to videos/ x";
        QTest::newRow("outside-root") << "see /other/place" << coll << root << "see /other/place";
    }

    void runMakePathsRelative()
    {
        QFETCH(QString, text);
        QFETCH(QString, baseDir);
        QFETCH(QString, rootDir);
        QFETCH(QString, expected);
        QCOMPARE(makePathsRelative(text, baseDir, rootDir), expected);
    }

    void runCancelScan()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        QVERIFY(makeSglxCollection(tmp.path(), QStringLiteral("Cancelled")) != nullptr);

        const auto scan = scanDirectory(tmp.path(), [](const QString &) {
            return false;
        });
        QVERIFY(!scan.has_value());
        QVERIFY(scan.error().cancelled);

        // a failure is not a cancellation
        const auto failed = scanDirectory(tmp.path() + QStringLiteral("/missing"));
        QVERIFY(!failed.has_value());
        QVERIFY(!failed.error().cancelled);
    }

    void runSamples()
    {
        // Runs the scan on a directory with sample recordings, and optionally applies the default plans.
        // Applying changes the data, so it must only ever point to a copy of the samples!
        const auto samplesDir = qEnvironmentVariable("EDLDOCTOR_SAMPLES_DIR");
        if (samplesDir.isEmpty())
            QSKIP("Set EDLDOCTOR_SAMPLES_DIR to a directory with sample recordings to run this test.");
        auto scan = scanDirectory(samplesDir);
        QVERIFY2(scan.has_value(), qPrintable(scan.error_or(QString()).message));
        qDebug().noquote() << scanResultToText(*scan);

        if (qEnvironmentVariable("EDLDOCTOR_SAMPLES_APPLY") != QStringLiteral("1"))
            return;
        for (const auto &c : scan->collections) {
            if (!c.needsAction())
                continue;
            auto res = executePlan(defaultPlan(c, *scan), *scan, [](const QString &msg) {
                qDebug().noquote() << "  " << msg;
            });
            QVERIFY2(res.has_value(), qPrintable(res.error_or(QString()).message));
            qDebug().noquote() << "Report:" << *res;
        }
        auto rescan = scanDirectory(samplesDir);
        QVERIFY(rescan.has_value());
        qDebug().noquote() << scanResultToText(*rescan);
        for (const auto &c : rescan->collections)
            QVERIFY2(!c.needsAction(), qPrintable(c.path));
    }
};

QTEST_GUILESS_MAIN(TestEdlDoctor)
#include "test-edldoctor.moc"
