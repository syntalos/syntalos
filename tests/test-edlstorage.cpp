
#include <QDebug>
#include <QtTest>
#include <chrono>
#include <cstdint>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <sys/stat.h>
#include <unistd.h>

#include "datactl/edlstorage.h"
#include "datactl/edlutils.h"
#include "datactl/monikers.h"
#include "utils/misc.h"
#include "utils/tomlutils.h"

using namespace Syntalos;

class TestEDL : public QObject
{
    Q_OBJECT
private:
    const QString expectedToml = QStringLiteral(
        "boolean = true\n"
        "date = 1977-04-23T13:37:12Z\n"
        "list = [ 'spam', 8, 'eggs', true, 12.4, 'spam', false ]\n"
        "string = 'Hello World - öäß-!?'\n"
        "\n"
        "[child]\n"
        "float = 1.248\n"
        "key = 'stringvalue'");

private slots:
    void runTomlSerialize()
    {
        auto dateTime = QDateTime(QDate(1977, 4, 23), QTime(13, 37, 12));
        dateTime.setTimeZone(QTimeZone::utc());

        QVariantHash table;
        table.insert("date", dateTime);
        table.insert("boolean", true);
        table.insert("void", QVariant());
        table.insert("string", "Hello World - öäß-!?");

        QVariantHash subTable;
        subTable.insert("key", "stringvalue");
        subTable.insert("float", 1.248);
        table.insert("child", subTable);

        QVariantList list;
        list.append("spam");
        list.append(8);
        list.append("eggs");
        list.append(true);
        list.append(12.4);
        list.append("spam");
        list.append(false);
        table.insert("list", list);

        auto toml = qVariantHashToTomlTable(table);
        QCOMPARE(serializeTomlTable(toml), expectedToml);
    }

    void runTomlDeserialize()
    {
        auto dateTime = QDateTime(QDate(1977, 4, 23), QTime(13, 37, 12));
        dateTime.setTimeZone(QTimeZone::utc());

        QString errorMessage;
        const auto tab = parseTomlData(expectedToml, errorMessage);
        QVERIFY2(errorMessage.isEmpty(), qPrintable(errorMessage));

        QCOMPARE(tab["date"], dateTime);
        QCOMPARE(tab["boolean"], true);
        QCOMPARE(tab["void"], QVariant());
        QCOMPARE(tab["string"], "Hello World - öäß-!?");

        QCOMPARE(tab["child"].toHash()["key"], "stringvalue");
        QCOMPARE(tab["child"].toHash()["float"], 1.248);

        QVariantList list;
        list.append("spam");
        list.append(8);
        list.append("eggs");
        list.append(true);
        list.append(12.4);
        list.append("spam");
        list.append(false);
        QCOMPARE(tab["list"], list);
    }

    void runEDLWrite()
    {
        const QRegularExpression uuidRe(
            QStringLiteral("^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$"));

        std::unique_ptr<EDLCollection> collection(new EDLCollection("test-experiment"));
        collection->addAuthor(EDLAuthor("Rick Sanchez", "rick@c137.local"));
        collection->addAuthor(EDLAuthor("Morty Smith", "morty@c137.local"));

        collection->setGeneratorId(QCoreApplication::applicationName().toStdString());

        auto dset = collection->datasetByName("mydata", EDLCreateFlag::MUST_CREATE).value_or(nullptr);
        dset->addDataFilePart("/usr/local/share/blah.test");

        MetaStringMap attrs;
        attrs["alpha"] = MetaArray({"aaa", "bbbb", "cccc"});
        MetaStringMap subMap;
        subMap["world"] = 123;
        subMap["nnn"] = MetaArray({"spam", 1.23, "eggs"});
        MetaStringMap subSubMap;
        subSubMap["works"] = true;
        subMap["values"] = subSubMap;
        attrs["hello"] = subMap;
        dset->setAttributes(attrs);

        auto vidGroup = collection->groupByName("videos", EDLCreateFlag::CREATE_OR_OPEN).value_or(nullptr);
        auto dsCam = vidGroup->datasetByName("Top Camera", EDLCreateFlag::MUST_CREATE).value_or(nullptr);
        dsCam->addDataFilePart("camera-video.mkv");
        QVERIFY(vidGroup->groupByName("cats", EDLCreateFlag::CREATE_OR_OPEN).has_value());

        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        collection->setRootPath(dir.path().toStdString());
        qDebug() << collection->name();
        qDebug() << collection->path();
        qDebug() << collection->rootPath();

        QCOMPARE(collection->rootPath(), dir.path().toStdString());
        QCOMPARE(collection->path(), std::format("{}/{}", dir.path().toStdString(), collection->name()));

        auto res = collection->save();
        if (!res.has_value())
            QFAIL(res.error().c_str());

        const auto collectionPath = dir.path() + QStringLiteral("/") + QString::fromStdString(collection->name());
        const auto myDataPath = collectionPath + QStringLiteral("/mydata");
        const auto videosPath = collectionPath + QStringLiteral("/videos");
        const auto topCameraPath = videosPath + QStringLiteral("/Top Camera");
        const auto catsPath = videosPath + QStringLiteral("/cats");

        QVERIFY(QFileInfo::exists(collectionPath + QStringLiteral("/manifest.toml")));
        QVERIFY(QFileInfo::exists(collectionPath + QStringLiteral("/attributes.toml")));
        QVERIFY(QFileInfo::exists(myDataPath + QStringLiteral("/manifest.toml")));
        QVERIFY(QFileInfo::exists(myDataPath + QStringLiteral("/attributes.toml")));
        QVERIFY(QFileInfo::exists(videosPath + QStringLiteral("/manifest.toml")));
        QVERIFY(QFileInfo::exists(topCameraPath + QStringLiteral("/manifest.toml")));
        QVERIFY(QFileInfo::exists(catsPath + QStringLiteral("/manifest.toml")));

        // Units without explicit attributes should not emit attributes.toml.
        QVERIFY(!QFileInfo::exists(videosPath + QStringLiteral("/attributes.toml")));
        QVERIFY(!QFileInfo::exists(topCameraPath + QStringLiteral("/attributes.toml")));
        QVERIFY(!QFileInfo::exists(catsPath + QStringLiteral("/attributes.toml")));

        QString err;
        const auto collectionManifest = parseTomlFile(collectionPath + QStringLiteral("/manifest.toml"), err);
        QVERIFY2(err.isEmpty(), qPrintable(err));
        QCOMPARE(collectionManifest.value("type").toString(), QStringLiteral("collection"));
        QCOMPARE(collectionManifest.value("format_version").toString(), QStringLiteral("1"));
        QCOMPARE(
            collectionManifest.value("generator").toString(),
            QString::fromStdString(QCoreApplication::applicationName().toStdString()));
        const auto collectionId = collectionManifest.value("collection_id").toString();
        QVERIFY2(uuidRe.match(collectionId).hasMatch(), qPrintable(collectionId));
        const auto authors = collectionManifest.value("authors").toList();
        QCOMPARE(authors.size(), 2);
        QCOMPARE(authors[0].toHash().value("name").toString(), QStringLiteral("Rick Sanchez"));
        QCOMPARE(authors[1].toHash().value("name").toString(), QStringLiteral("Morty Smith"));

        const auto myDataManifest = parseTomlFile(myDataPath + QStringLiteral("/manifest.toml"), err);
        QVERIFY2(err.isEmpty(), qPrintable(err));
        QCOMPARE(myDataManifest.value("type").toString(), QStringLiteral("dataset"));
        const auto myDataParts = myDataManifest.value("data").toHash().value("parts").toList();
        QCOMPARE(myDataParts.size(), 1);
        QCOMPARE(myDataParts[0].toHash().value("fname").toString(), QStringLiteral("blah.test"));

        const auto myDataAttrs = parseTomlFile(myDataPath + QStringLiteral("/attributes.toml"), err);
        QVERIFY2(err.isEmpty(), qPrintable(err));
        QCOMPARE(myDataAttrs.value("alpha").toList().size(), 3);
        const auto helloTab = myDataAttrs.value("hello").toHash();
        QCOMPARE(helloTab.value("world").toInt(), 123);
        QCOMPARE(helloTab.value("nnn").toList().size(), 3);
        QCOMPARE(helloTab.value("values").toHash().value("works").toBool(), true);

        const auto topCameraManifest = parseTomlFile(topCameraPath + QStringLiteral("/manifest.toml"), err);
        QVERIFY2(err.isEmpty(), qPrintable(err));
        const auto topCameraParts = topCameraManifest.value("data").toHash().value("parts").toList();
        QCOMPARE(topCameraParts.size(), 1);
        QCOMPARE(topCameraParts[0].toHash().value("fname").toString(), QStringLiteral("camera-video.mkv"));
    }

    void runEDLProvisionalSave()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        auto collection = std::make_unique<EDLCollection>("crashy-experiment");
        collection->setRootPath(dir.path().toStdString());
        collection->setGeneratorId("UnitTest");
        collection->insertAttribute("subject_id", MetaValue{"Morty"});

        auto dsetFiles = collection->datasetByName("files", EDLCreateFlag::MUST_CREATE).value_or(nullptr);
        dsetFiles->setDataFile("values.csv", "Some values");
        QVERIFY(dsetFiles->addAuxDataFile("values.tsync", "Timestamps").has_value());
        dsetFiles->insertAttribute("sample_rate", MetaValue{2000});

        auto dsetScan = collection->datasetByName("scanned", EDLCreateFlag::MUST_CREATE).value_or(nullptr);
        dsetScan->setDataScanPattern("*.rhd", "Electrophysiology data");
        dsetScan->addAuxDataScanPattern("*.tsync", "Timestamp synchronization information");

        auto vidGroup = collection->groupByName("videos", EDLCreateFlag::CREATE_OR_OPEN).value_or(nullptr);
        auto dsetCam = vidGroup->datasetByName("camera", EDLCreateFlag::MUST_CREATE).value_or(nullptr);
        dsetCam->addDataFilePart("camera.mkv");

        const auto collectionPath = dir.path() + QStringLiteral("/crashy-experiment");
        const auto scannedPath = collectionPath + QStringLiteral("/scanned");
        const auto filesPath = collectionPath + QStringLiteral("/files");

        auto res = collection->saveProvisional();
        QVERIFY2(res.has_value(), res.has_value() ? "" : res.error().c_str());

        // every unit is marked as being recorded
        QString err;
        for (const auto &unitPath : {
                 collectionPath,
                 filesPath,
                 scannedPath,
                 collectionPath + QStringLiteral("/videos"),
                 collectionPath + QStringLiteral("/videos/camera"),
             }) {
            const auto manifest = parseTomlFile(unitPath + QStringLiteral("/manifest.toml"), err);
            QVERIFY2(err.isEmpty(), qPrintable(err));
            QCOMPARE(manifest.value("state").toString(), QStringLiteral("recording"));
        }

        const auto collectionAttrs = parseTomlFile(collectionPath + QStringLiteral("/attributes.toml"), err);
        QVERIFY2(err.isEmpty(), qPrintable(err));
        QCOMPARE(collectionAttrs.value("subject_id").toString(), QStringLiteral("Morty"));
        const auto filesAttrs = parseTomlFile(filesPath + QStringLiteral("/attributes.toml"), err);
        QVERIFY2(err.isEmpty(), qPrintable(err));
        QCOMPARE(filesAttrs.value("sample_rate").toInt(), 2000);

        // explicitly registered files are listed, even though they may not exist yet
        auto manifest = parseTomlFile(filesPath + QStringLiteral("/manifest.toml"), err);
        QVERIFY2(err.isEmpty(), qPrintable(err));
        auto parts = manifest.value("data").toHash().value("parts").toList();
        QCOMPARE(parts.size(), 1);
        QCOMPARE(parts[0].toHash().value("fname").toString(), QStringLiteral("values.csv"));
        auto auxList = manifest.value("data_aux").toList();
        QCOMPARE(auxList.size(), 1);
        QCOMPARE(
            auxList[0].toHash().value("parts").toList()[0].toHash().value("fname").toString(),
            QStringLiteral("values.tsync"));

        // scan patterns are stored as-is
        manifest = parseTomlFile(scannedPath + QStringLiteral("/manifest.toml"), err);
        QVERIFY2(err.isEmpty(), qPrintable(err));
        QCOMPARE(manifest.value("data").toHash().value("scan_pattern").toString(), QStringLiteral("*.rhd"));
        QCOMPARE(manifest.value("data").toHash().value("summary").toString(), QStringLiteral("Electrophysiology data"));
        QVERIFY(!manifest.value("data").toHash().contains("parts"));
        auxList = manifest.value("data_aux").toList();
        QCOMPARE(auxList.size(), 1);
        QCOMPARE(auxList[0].toHash().value("scan_pattern").toString(), QStringLiteral("*.tsync"));

        // the recording produces its files, and is then saved for good
        for (const auto &fname : {"a_1.rhd", "a_2.rhd", "a.tsync"}) {
            QFile f(scannedPath + QStringLiteral("/") + QString::fromUtf8(fname));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("data");
        }
        res = collection->save();
        QVERIFY2(res.has_value(), res.has_value() ? "" : res.error().c_str());

        manifest = parseTomlFile(collectionPath + QStringLiteral("/manifest.toml"), err);
        QVERIFY2(err.isEmpty(), qPrintable(err));
        QVERIFY(!manifest.contains("state"));

        manifest = parseTomlFile(scannedPath + QStringLiteral("/manifest.toml"), err);
        QVERIFY2(err.isEmpty(), qPrintable(err));
        QVERIFY(!manifest.contains("state"));
        QVERIFY(!manifest.value("data").toHash().contains("scan_pattern"));
        parts = manifest.value("data").toHash().value("parts").toList();
        QCOMPARE(parts.size(), 2);
        QCOMPARE(parts[0].toHash().value("fname").toString(), QStringLiteral("a_1.rhd"));
        auxList = manifest.value("data_aux").toList();
        QCOMPARE(auxList.size(), 1);
        QCOMPARE(
            auxList[0].toHash().value("parts").toList()[0].toHash().value("fname").toString(),
            QStringLiteral("a.tsync"));

        // saving again finds the same files, and lists them only once
        res = collection->save();
        QVERIFY2(res.has_value(), res.has_value() ? "" : res.error().c_str());
        manifest = parseTomlFile(scannedPath + QStringLiteral("/manifest.toml"), err);
        QVERIFY2(err.isEmpty(), qPrintable(err));
        QCOMPARE(manifest.value("data").toHash().value("parts").toList().size(), 2);
        QCOMPARE(manifest.value("data_aux").toList().size(), 1);
    }

    void runEDLScanDuplicates()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        auto collection = std::make_unique<EDLCollection>("dups");
        collection->setRootPath(dir.path().toStdString());

        const auto writeFiles = [](const fs::path &dsetDir, std::initializer_list<const char *> fnames) {
            fs::create_directories(dsetDir);
            for (const auto &fname : fnames) {
                std::ofstream f(dsetDir / fname);
                f << "data";
            }
        };
        const auto partNames = [](const QVariant &section) {
            QStringList names;
            for (const auto &part : section.toHash().value("parts").toList())
                names.append(part.toHash().value("fname").toString());
            return names;
        };

        // a file is never listed twice, no matter how many ways it was registered by
        auto dset = collection->datasetByName("mixed", EDLCreateFlag::MUST_CREATE).value_or(nullptr);
        dset->setDataFile("video.mkv");
        QVERIFY(dset->addAuxDataFile("cam.tsync", "Explicit").has_value());
        dset->addAuxDataScanPattern("*.mkv", "Matches only the primary data");
        dset->addAuxDataScanPattern("*.tsync", "Scanned");
        dset->addAuxDataScanPattern("cam*", "Overlapping");
        writeFiles(dset->path(), {"video.mkv", "cam.tsync", "cam_2.tsync", "other.tsync", "cam.json"});
        QVERIFY(dset->save().has_value());

        QString err;
        auto manifest = parseTomlFile(QString::fromStdString((dset->path() / "manifest.toml").string()), err);
        QVERIFY2(err.isEmpty(), qPrintable(err));
        QCOMPARE(partNames(manifest.value("data")), QStringList{"video.mkv"});
        const auto auxList = manifest.value("data_aux").toList();
        QCOMPARE(auxList.size(), 3);
        QCOMPARE(partNames(auxList[0]), QStringList{"cam.tsync"});
        QCOMPARE(partNames(auxList[1]), (QStringList{"cam_2.tsync", "other.tsync"}));
        QCOMPARE(auxList[1].toHash().value("summary").toString(), QStringLiteral("Scanned"));
        QCOMPARE(partNames(auxList[2]), QStringList{"cam.json"});
        // parts are numbered among the files that were kept
        QCOMPARE(auxList[1].toHash().value("parts").toList()[0].toHash().value("index").toInt(), 0);
        QCOMPARE(auxList[1].toHash().value("parts").toList()[1].toHash().value("index").toInt(), 1);

        // explicitly registered aux data is no primary data found by scanning
        auto scanned = collection->datasetByName("scanned", EDLCreateFlag::MUST_CREATE).value_or(nullptr);
        scanned->setDataScanPattern("*");
        QVERIFY(scanned->addAuxDataFile("meta.json").has_value());
        writeFiles(scanned->path(), {"a.bin", "b.bin", "meta.json"});
        QVERIFY(scanned->save().has_value());
        manifest = parseTomlFile(QString::fromStdString((scanned->path() / "manifest.toml").string()), err);
        QVERIFY2(err.isEmpty(), qPrintable(err));
        QCOMPARE(partNames(manifest.value("data")), (QStringList{"a.bin", "b.bin"}));
        QCOMPARE(manifest.value("data_aux").toList().size(), 1);

        // a video that was stopped and started again lists its timestamp files in the same order
        // as its sections, also if the data pattern matches the timestamp files as well
        auto video = collection->datasetByName("video", EDLCreateFlag::MUST_CREATE).value_or(nullptr);
        video->setDataScanPattern("cam*", "Video");
        video->addAuxDataScanPattern("cam*.tsync", "Video timestamps");
        writeFiles(
            video->path(),
            {"cam_1.mkv",
             "cam_1_timestamps.tsync",
             "cam_2.mkv",
             "cam_2_timestamps.tsync",
             "cam_10.mkv",
             "cam_10_timestamps.tsync",
             "cam_sec1_1.mkv",
             "cam_sec1_1_timestamps.tsync"});
        auto sections = collection->datasetByName("sections", EDLCreateFlag::MUST_CREATE).value_or(nullptr);
        sections->setDataScanPattern("cam*", "Video");
        sections->addAuxDataScanPattern("cam*.tsync", "Video timestamps");
        writeFiles(
            sections->path(),
            {"cam.mkv",
             "cam_timestamps.tsync",
             "cam_sec1.mkv",
             "cam_sec1_timestamps.tsync",
             "cam_sec2.mkv",
             "cam_sec2_timestamps.tsync"});
        QVERIFY(video->save().has_value());
        QVERIFY(sections->save().has_value());

        manifest = parseTomlFile(QString::fromStdString((video->path() / "manifest.toml").string()), err);
        QVERIFY2(err.isEmpty(), qPrintable(err));
        QCOMPARE(
            partNames(manifest.value("data")),
            (QStringList{"cam_1.mkv", "cam_2.mkv", "cam_10.mkv", "cam_sec1_1.mkv"}));
        QCOMPARE(
            partNames(manifest.value("data_aux").toList().value(0)),
            (QStringList{
                "cam_1_timestamps.tsync",
                "cam_2_timestamps.tsync",
                "cam_10_timestamps.tsync",
                "cam_sec1_1_timestamps.tsync"}));

        manifest = parseTomlFile(QString::fromStdString((sections->path() / "manifest.toml").string()), err);
        QVERIFY2(err.isEmpty(), qPrintable(err));
        QCOMPARE(partNames(manifest.value("data")), (QStringList{"cam.mkv", "cam_sec1.mkv", "cam_sec2.mkv"}));
        QCOMPARE(
            partNames(manifest.value("data_aux").toList().value(0)),
            (QStringList{"cam_timestamps.tsync", "cam_sec1_timestamps.tsync", "cam_sec2_timestamps.tsync"}));
    }

    void runEDLLoad()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        // write a collection the way a run does, interrupted after the provisional snapshot
        auto collection = std::make_unique<EDLCollection>("interrupted");
        collection->setRootPath(dir.path().toStdString());
        collection->setGeneratorId("UnitTest 1.0");
        collection->setCollectionHasMoniker(true);
        // a zone with an offset that is not a whole hour, so a lost offset can not go unnoticed
        const auto testZone = [] {
            try {
                return std::chrono::locate_zone("Asia/Kolkata");
            } catch (const std::runtime_error &) {
                return std::chrono::current_zone();
            }
        }();
        const EdlDateTime timeCreated(testZone, std::chrono::sys_seconds{std::chrono::seconds{1764000000}});
        collection->setTimeCreated(timeCreated);
        collection->addAuthor(EDLAuthor("Rick Sanchez", "rick@c137.local"));
        MetaStringMap attrs;
        attrs["subject_id"] = "Morty";
        attrs["recording_length_msec"] = int64_t{1234};
        attrs["ratio"] = 0.5;
        attrs["success"] = true;
        MetaStringMap modInfo;
        modInfo["id"] = "table";
        modInfo["name"] = "Raw Table";
        attrs["modules"] = MetaArray{modInfo};
        collection->setAttributes(attrs);

        auto dsetFiles = collection->datasetByName("files", EDLCreateFlag::MUST_CREATE).value_or(nullptr);
        dsetFiles->setDataFile("values.csv", "Some values");
        QVERIFY(dsetFiles->addAuxDataFile("values.tsync", "Timestamps").has_value());
        dsetFiles->insertAttribute("sample_rate", MetaValue{2000.0});

        auto vidGroup = collection->groupByName("videos", EDLCreateFlag::CREATE_OR_OPEN).value_or(nullptr);
        auto dsetCam = vidGroup->datasetByName("camera", EDLCreateFlag::MUST_CREATE).value_or(nullptr);
        dsetCam->setDataScanPattern("cam*.mkv", "Video");
        dsetCam->addAuxDataScanPattern("cam*.tsync", "Video timestamps");

        QVERIFY(collection->saveProvisional().has_value());
        const auto collectionPath = fs::path(dir.path().toStdString()) / "interrupted";

        // a directory without manifest is no part of the tree
        fs::create_directories(collectionPath / "not-a-dataset");

        auto loaded = EDLCollection::load(collectionPath);
        QVERIFY2(loaded.has_value(), loaded.has_value() ? "" : loaded.error().c_str());
        auto lc = *loaded;
        QCOMPARE(lc->path(), collectionPath);
        QCOMPARE(lc->name(), std::string("interrupted"));
        QCOMPARE(lc->collectionId(), collection->collectionId());
        QCOMPARE(lc->collectionMoniker(), collection->collectionMoniker());
        QCOMPARE(lc->generatorId(), std::string("UnitTest 1.0"));
        QCOMPARE(lc->state(), EDLUnitState::RECORDING);
        QCOMPARE(lc->authors().size(), 1UL);
        QCOMPARE(lc->authors()[0].email, std::string("rick@c137.local"));
        QVERIFY(lc->timeCreated().has_value());
        QCOMPARE(lc->timeCreated()->get_sys_time(), timeCreated.get_sys_time());

        const auto lattrs = lc->attributes();
        QCOMPARE(lattrs.at("subject_id"), MetaValue{"Morty"});
        QCOMPARE(lattrs.at("recording_length_msec"), MetaValue{int64_t{1234}});
        QCOMPARE(lattrs.at("ratio"), MetaValue{0.5});
        QCOMPARE(lattrs.at("success"), MetaValue{true});
        QCOMPARE(lattrs.at("modules"), MetaValue{MetaArray{modInfo}});

        QCOMPARE(lc->children().size(), 2UL);
        auto lfiles = lc->datasetByName("files").value_or(nullptr);
        QVERIFY(lfiles != nullptr);
        QCOMPARE(lfiles->state(), EDLUnitState::RECORDING);
        QCOMPARE(lfiles->dataFile().parts.size(), 1UL);
        QCOMPARE(lfiles->dataFile().parts[0].filename, std::string("values.csv"));
        QCOMPARE(lfiles->dataFile().summary, std::string("Some values"));
        QCOMPARE(lfiles->auxDataFiles().size(), 1UL);
        QCOMPARE(lfiles->auxDataFiles()[0].summary, std::string("Timestamps"));
        QCOMPARE(lfiles->attributes().at("sample_rate"), MetaValue{2000.0});

        auto lvideos = lc->groupByName("videos").value_or(nullptr);
        QVERIFY(lvideos != nullptr);
        auto lcam = lvideos->datasetByName("camera").value_or(nullptr);
        QVERIFY(lcam != nullptr);
        QCOMPARE(lcam->path(), collectionPath / "videos" / "camera");
        QCOMPARE(lcam->dataScanPattern().first, std::string("cam*.mkv"));
        QCOMPARE(lcam->dataScanPattern().second, std::string("Video"));
        QCOMPARE(lcam->auxDataScanPatterns().at("cam*.tsync"), std::string("Video timestamps"));

        // complete the loaded tree, as a repair would do
        for (const auto &fname : {"cam_2.mkv", "cam_10.mkv", "cam.tsync"}) {
            std::ofstream f(lcam->path() / fname);
            f << "data";
        }
        QVERIFY(lcam->resolveScanPatterns().has_value());
        QVERIFY(lcam->dataScanPattern().first.empty());
        QCOMPARE(lcam->dataFile().parts.size(), 2UL);
        QCOMPARE(lcam->dataFile().parts[0].filename, std::string("cam_2.mkv"));
        QCOMPARE(lcam->dataFile().summary, std::string("Video"));
        QCOMPARE(lcam->auxDataFiles()[0].parts[0].filename, std::string("cam.tsync"));
        QCOMPARE(lcam->auxDataFiles().size(), 1UL);
        QVERIFY(lcam->auxDataScanPatterns().empty());

        // a directory as data part, with an explicit file type
        EDLDataFile sglxData;
        sglxData.fileType = "spikeglx";
        sglxData.parts.push_back(EDLDataPart(std::string("run_g0")));
        QVERIFY(lfiles->setDataFile(sglxData).has_value());

        const std::function<void(EDLGroup *)> markRecovered = [&](EDLGroup *group) {
            group->setState(EDLUnitState::RECOVERED);
            for (const auto &child : group->children()) {
                child->setState(EDLUnitState::RECOVERED);
                if (auto g = std::dynamic_pointer_cast<EDLGroup>(child))
                    markRecovered(g.get());
            }
        };
        markRecovered(lc.get());
        QVERIFY(lc->save().has_value());

        auto reloaded = EDLCollection::load(collectionPath);
        QVERIFY2(reloaded.has_value(), reloaded.has_value() ? "" : reloaded.error().c_str());
        QCOMPARE((*reloaded)->state(), EDLUnitState::RECOVERED);
        QCOMPARE((*reloaded)->collectionMoniker(), collection->collectionMoniker());
        auto rfiles = (*reloaded)->datasetByName("files").value_or(nullptr);
        QCOMPARE(rfiles->dataFile().fileType, std::string("spikeglx"));
        QCOMPARE(rfiles->dataFile().parts[0].filename, std::string("run_g0"));
        auto rcam = (*reloaded)->groupByName("videos").value_or(nullptr)->datasetByName("camera").value_or(nullptr);
        QCOMPARE(rcam->state(), EDLUnitState::RECOVERED);
        QCOMPARE(rcam->dataFile().parts.size(), 2UL);
        QCOMPARE(rcam->dataFile().fileType, std::string("mkv"));
        QVERIFY(rcam->dataScanPattern().first.empty());
        QCOMPARE(rcam->auxDataFiles().size(), 1UL);
        QVERIFY(rcam->auxDataScanPatterns().empty());

        // saving a group by itself leaves its children alone
        const auto camManifest = rcam->path() / "manifest.toml";
        const auto camMTime = fs::last_write_time(camManifest);
        auto rvideos = (*reloaded)->groupByName("videos").value_or(nullptr);
        rvideos->setState(EDLUnitState::COMPLETE);
        QVERIFY(rvideos->saveSelf().has_value());
        QCOMPARE(fs::last_write_time(camManifest), camMTime);
        QString err;
        const auto videosManifest = parseTomlFile(
            QString::fromStdString((rvideos->path() / "manifest.toml").string()),
            err);
        QVERIFY(!videosManifest.contains("state"));

        // things that are no EDL collection can not be loaded
        QVERIFY(!EDLCollection::load(collectionPath / "videos").has_value());
        QVERIFY(!EDLCollection::load(collectionPath / "not-a-dataset").has_value());
    }

    void runEDLLoadErrors()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        // the loader keeps links in the path, so we compare with the real path
        const auto rootPath = fs::canonical(dir.path().toStdString());

        auto collection = std::make_unique<EDLCollection>("coll");
        collection->setRootPath(rootPath);
        auto dset = collection->datasetByName("data", EDLCreateFlag::MUST_CREATE).value_or(nullptr);
        dset->setDataFile("values.csv");
        QVERIFY(collection->saveProvisional().has_value());

        // registering an aux file again replaces its entry, and keeps the order
        QVERIFY(dset->addAuxDataFile("values.tsync", "Timestamps").has_value());
        QVERIFY(dset->addAuxDataFile("values.idx", "Index").has_value());
        QVERIFY(dset->addAuxDataFile("values.tsync", "Timestamps v2").has_value());
        QCOMPARE(dset->auxDataFiles().size(), 2UL);
        QCOMPARE(dset->auxDataFiles()[0].summary, std::string("Timestamps v2"));
        QCOMPARE(dset->auxDataFiles()[1].parts[0].filename, std::string("values.idx"));

        // the parts of an aux file are grouped by a key, which is not saved
        QVERIFY(dset->addAuxDataFile("events_1.json", "Events", "events").has_value());
        QVERIFY(dset->addAuxDataFilePart("events_2.json", "events", 1).has_value());
        QCOMPARE(dset->auxDataFiles().size(), 3UL);
        QCOMPARE(dset->auxDataFiles()[2].parts.size(), 2UL);
        QCOMPARE(dset->auxDataFiles()[2].summary, std::string("Events"));
        QVERIFY(collection->saveProvisional().has_value());
        QVERIFY(!dset->serializeManifest().contains("events'"));

        // a loaded aux file has the name of its first part as key
        auto withAuxParts = EDLCollection::load(rootPath / "coll");
        QVERIFY(withAuxParts.has_value());
        auto laux = (*withAuxParts)->datasetByName("data").value_or(nullptr);
        QCOMPARE(laux->auxDataFiles().size(), 3UL);
        QCOMPARE(laux->auxDataFiles()[2].parts.size(), 2UL);
        QCOMPARE(laux->auxDataFiles()[2].parts[1].filename, std::string("events_2.json"));
        QVERIFY(laux->addAuxDataFilePart("events_3.json", "events_1.json", 2).has_value());
        QCOMPARE(laux->auxDataFiles().size(), 3UL);
        QCOMPARE(laux->auxDataFiles()[2].parts.size(), 3UL);
        const auto collectionPath = rootPath / "coll";
        const auto ownIdLine = std::format("collection_id = '{}'", collection->collectionId().toHex());

        const auto loadError = [&](const fs::path &path = {}) -> std::string {
            auto r = EDLCollection::load(path.empty() ? collectionPath : path);
            return r.has_value() ? std::string{} : r.error();
        };
        QCOMPARE(loadError(), std::string{});

        // relative paths and trailing separators do not change the name of the collection
        const auto prevCwd = fs::current_path();
        auto restoreCwd = qScopeGuard([&] {
            std::error_code ec;
            fs::current_path(prevCwd, ec);
        });
        fs::current_path(rootPath);
        for (const auto &relPath : {"coll", "./coll", "coll/"}) {
            auto rel = EDLCollection::load(relPath);
            QVERIFY2(rel.has_value(), relPath);
            QCOMPARE((*rel)->name(), std::string("coll"));
            QCOMPARE((*rel)->path(), collectionPath);
        }
        fs::current_path(collectionPath);
        auto dotLoaded = EDLCollection::load(".");
        fs::current_path(prevCwd);
        QVERIFY(dotLoaded.has_value());
        QCOMPARE((*dotLoaded)->name(), std::string("coll"));

        // ".." after a link leads to where the link points to, like it does for the OS
        auto dotDotLoaded = EDLCollection::load(collectionPath / ".." / "coll");
        QVERIFY(dotDotLoaded.has_value());
        QCOMPARE((*dotDotLoaded)->path(), collectionPath);
        fs::create_directories(rootPath / "real" / "sub");
        fs::create_directory_symlink(rootPath / "real" / "sub", rootPath / "sublink");
        QVERIFY(loadError(rootPath / "sublink" / ".." / "coll").contains("does not exist"));

        // datasets written by other tools
        const auto foreignDir = collectionPath / "foreign";
        fs::create_directories(foreignDir);
        const auto writeForeign = [&](const std::string &manifest) {
            std::ofstream f(foreignDir / "manifest.toml", std::ios::trunc);
            f << manifest;
        };
        const auto foreignWithPart = [&](const std::string &collectionIdLine, const std::string &fname) {
            writeForeign(
                std::format(
                    "format_version = '1'\ntype = 'dataset'\n{}\n[data]\nparts = [{{ fname = '{}' }}]\n",
                    collectionIdLine,
                    fname));
        };

        // parts in subdirectories are kept, and a missing collection ID or creation time is fine
        foreignWithPart("", "sub/run_g1/");
        auto withSubdir = EDLCollection::load(collectionPath);
        QVERIFY2(withSubdir.has_value(), withSubdir.has_value() ? "" : withSubdir.error().c_str());
        auto lforeign = (*withSubdir)->datasetByName("foreign").value_or(nullptr);
        QVERIFY(lforeign != nullptr);
        QCOMPARE(lforeign->collectionId(), collection->collectionId());
        QCOMPARE(lforeign->dataFile().parts[0].filename, std::string("sub/run_g1"));
        QVERIFY(!lforeign->timeCreated().has_value());
        QVERIFY(lforeign->serializeManifest().contains("collection_id"));

        // existing data never gets a made-up creation time
        auto noTimeSave = lforeign->save();
        QVERIFY(!noTimeSave.has_value());
        QVERIFY(noTimeSave.error().contains("without a creation time"));
        QVERIFY(!lforeign->saveProvisional().has_value());
        lforeign->setTimeCreated(edlCurrentDateTime());
        QVERIFY(lforeign->save().has_value());

        // parts must stay within their dataset
        foreignWithPart(ownIdLine, "sub/file.bin");
        QCOMPARE(loadError(), std::string{});
        foreignWithPart(ownIdLine, "sub/../../escape");
        QVERIFY(loadError().contains("within its dataset directory"));
        foreignWithPart(ownIdLine, "/abs/path");
        QVERIFY(loadError().contains("must be relative"));

        // units of another collection do not belong into this one
        foreignWithPart(std::format("collection_id = '{}'", newUuid7().toHex()), "data.bin");
        QVERIFY(loadError().contains("different collection"));
        foreignWithPart("collection_id = 5", "data.bin");
        QVERIFY(loadError().contains("not a string"));
        foreignWithPart(std::format("collection_id = '{{{}}}'", collection->collectionId().toHex()), "data.bin");
        QVERIFY(loadError().contains("invalid collection ID"));
        foreignWithPart("collection_id = '00000000-0000-0000-0000-000000000000'", "data.bin");
        QVERIFY(loadError().contains("empty collection ID"));

        // values only a unit itself can set are kept as well
        writeForeign("format_version = '1'\ntype = 'dataset'\ngenerator = 'OtherTool 2.0'\n");
        auto withGenerator = EDLCollection::load(collectionPath);
        QVERIFY(withGenerator.has_value());
        QVERIFY((*withGenerator)
                    ->datasetByName("foreign")
                    .value_or(nullptr)
                    ->serializeManifest()
                    .contains("OtherTool 2.0"));

        // times with an explicit offset are exact
        writeForeign("format_version = '1'\ntype = 'dataset'\ntime_created = 2025-11-24T17:00:00+05:30\n");
        auto withOffset = EDLCollection::load(collectionPath);
        QVERIFY(withOffset.has_value());
        QCOMPARE(
            (*withOffset)->datasetByName("foreign").value_or(nullptr)->timeCreated()->get_sys_time(),
            std::chrono::sys_days{std::chrono::year{2025} / 11 / 24} + std::chrono::hours{11}
                + std::chrono::minutes{30});

        // parts are sorted by their index, which must fit
        writeForeign(
            "format_version = '1'\ntype = 'dataset'\n[data]\n"
            "parts = [{ fname = 'c', index = 2 }, { fname = 'a', index = 0 }, { fname = 'b', index = 1 }]\n");
        auto sorted = EDLCollection::load(collectionPath);
        QVERIFY(sorted.has_value());
        const auto sortedParts = (*sorted)->datasetByName("foreign").value_or(nullptr)->dataFile().parts;
        QCOMPARE(sortedParts.size(), 3UL);
        QCOMPARE(sortedParts[0].filename, std::string("a"));
        QCOMPARE(sortedParts[2].filename, std::string("c"));
        writeForeign(
            "format_version = '1'\ntype = 'dataset'\n[data]\n"
            "parts = [{ fname = 'a', index = 0 }, { fname = 'b' }]\n");
        QVERIFY(loadError().contains("has no index"));
        writeForeign(
            "format_version = '1'\ntype = 'dataset'\n[data]\n"
            "parts = [{ fname = 'a', index = 1 }, { fname = 'b', index = 1 }]\n");
        QVERIFY(loadError().contains("more than one data part"));
        for (const auto &badIndex : {"5000000000", "-2", "'1'"}) {
            writeForeign(
                std::format(
                    "format_version = '1'\ntype = 'dataset'\n[data]\nparts = [{{ fname = 'a', index = {} }}]\n",
                    badIndex));
            QVERIFY2(loadError().contains("invalid index"), badIndex);
        }

        // aux data used to be a single table, and keeps its order otherwise
        writeForeign(
            "format_version = '1'\ntype = 'dataset'\n"
            "[data_aux]\nsummary = 'Legacy'\nparts = [{ fname = 'legacy.tsync' }]\n");
        auto legacyAux = EDLCollection::load(collectionPath);
        QVERIFY(legacyAux.has_value());
        const auto legacyAuxFiles = (*legacyAux)->datasetByName("foreign").value_or(nullptr)->auxDataFiles();
        QCOMPARE(legacyAuxFiles.size(), 1UL);
        QCOMPARE(legacyAuxFiles[0].summary, std::string("Legacy"));
        writeForeign(
            "format_version = '1'\ntype = 'dataset'\n"
            "[[data_aux]]\nparts = [{ fname = 'z.tsync' }]\n"
            "[[data_aux]]\nparts = [{ fname = 'a.tsync' }]\n");
        auto orderedAux = EDLCollection::load(collectionPath);
        QVERIFY(orderedAux.has_value());
        const auto orderedAuxFiles = (*orderedAux)->datasetByName("foreign").value_or(nullptr)->auxDataFiles();
        QCOMPARE(orderedAuxFiles.size(), 2UL);
        QCOMPARE(orderedAuxFiles[0].parts[0].filename, std::string("z.tsync"));

        // broken or incomplete metadata is never loaded silently
        writeForeign("");
        QVERIFY(loadError().contains("no EDL format version"));
        writeForeign("format_version = '2'\ntype = 'dataset'\n");
        QVERIFY(loadError().contains("unsupported EDL format version"));
        writeForeign("format_version = '1'\ntype = 'dataset'\nstate = 'bogus'\n");
        QVERIFY(loadError().contains("unknown state"));
        writeForeign("format_version = '1'\ntype = 'dataset'\nstate = 'complete'\n");
        auto explicitComplete = EDLCollection::load(collectionPath);
        QVERIFY(explicitComplete.has_value());
        QCOMPARE((*explicitComplete)->datasetByName("foreign").value_or(nullptr)->state(), EDLUnitState::COMPLETE);
        writeForeign("format_version = '1'\ntype = 'dataset'\ntime_created = 5\n");
        QVERIFY(loadError().contains("invalid creation time"));
        writeForeign("format_version = '1'\ntype = 'dataset'\ntime_created = 9999-12-31T23:59:59Z\n");
        QVERIFY(loadError().contains("can not convert"));
        writeForeign("format_version = '1'\ntype = 'dataset'\nauthors = [{ name = 'A', email = 5 }]\n");
        QVERIFY(loadError().contains("is not a string"));
        writeForeign("format_version = '1'\ntype = 'dataset'\nauthors = 'A'\n");
        QVERIFY(loadError().contains("are not a list"));
        writeForeign("format_version = '1'\ntype = 'dataset'\nauthors = [5]\n");
        QVERIFY(loadError().contains("invalid author entry"));
        writeForeign(
            "format_version = '1'\ntype = 'dataset'\nstate = 'recording'\n"
            "[data]\nscan_pattern = '*.bin'\nparts = []\n");
        QVERIFY(loadError().contains("scan pattern and other data details"));

        // scan patterns are only allowed while recording
        writeForeign(
            "format_version = '1'\ntype = 'dataset'\nstate = 'recording'\n"
            "[data]\nscan_pattern = '*.bin'\n[[data_aux]]\nscan_pattern = '*.tsync'\n");
        QCOMPARE(loadError(), std::string{});
        for (const auto &finalState : {"", "state = 'complete'\n", "state = 'recovered'\n"}) {
            writeForeign(
                std::format("format_version = '1'\ntype = 'dataset'\n{}[data]\nscan_pattern = '*.bin'\n", finalState));
            QVERIFY(loadError().contains("not being recorded anymore"));
            writeForeign(
                std::format(
                    "format_version = '1'\ntype = 'dataset'\n{}[[data_aux]]\nscan_pattern = '*.tsync'\n",
                    finalState));
            QVERIFY(loadError().contains("not being recorded anymore"));
        }
        writeForeign("format_version = '1'\n");
        QVERIFY(loadError().contains("has no type"));
        writeForeign("format_version = '1'\ntype = 'collection'\n");
        QVERIFY(loadError().contains("can not be part of another unit"));

        // metadata files that are missing behind a link, or are no files, are not silently ignored
        writeForeign("format_version = '1'\ntype = 'dataset'\n");
        fs::create_symlink(foreignDir / "missing.toml", foreignDir / "attributes.toml");
        QVERIFY(loadError().contains("broken symbolic link"));
        fs::remove(foreignDir / "attributes.toml");
        QCOMPARE(::mkfifo((foreignDir / "attributes.toml").c_str(), 0600), 0);
        QVERIFY(loadError().contains("not a regular file"));
        fs::remove(foreignDir / "attributes.toml");
        fs::remove(foreignDir / "manifest.toml");
        fs::create_symlink(foreignDir / "missing.toml", foreignDir / "manifest.toml");
        QVERIFY(loadError().contains("broken symbolic link"));
        fs::remove_all(foreignDir);
        QCOMPARE(loadError(), std::string{});

        // a directory that just happens to be called like a manifest is no unit
        fs::create_directories(collectionPath / "odd" / "manifest.toml");
        QCOMPARE(loadError(), std::string{});

        // links to units are not allowed, links to anything else are no part of the tree
        fs::create_directory_symlink(collectionPath / "data", collectionPath / "data-link");
        QVERIFY(loadError().contains("symbolic link"));
        fs::remove(collectionPath / "data-link");
        fs::create_directory_symlink(collectionPath, collectionPath / "loop");
        QVERIFY(loadError().contains("symbolic link"));
        fs::remove(collectionPath / "loop");
        fs::create_directory_symlink(collectionPath / "odd", collectionPath / "odd-link");
        QCOMPARE(loadError(), std::string{});
        fs::create_directory_symlink(collectionPath / "gone", collectionPath / "dangling-link");
        QCOMPARE(loadError(), std::string{});
        fs::create_symlink("selfloop", collectionPath / "selfloop");
        QVERIFY(loadError().contains("can not be resolved"));
        fs::remove(collectionPath / "selfloop");

        // a directory we can not look into may contain a unit
        const auto lockedDir = collectionPath / "locked";
        fs::create_directories(lockedDir);
        fs::permissions(lockedDir, fs::perms::none);
        std::error_code probeEc;
        fs::directory_iterator probe(lockedDir, probeEc);
        // root, or a filesystem without permissions, can look into it anyway
        if (probeEc)
            QVERIFY(loadError().contains("Unable to access"));
        fs::permissions(lockedDir, fs::perms::owner_all);

        // a collection must have an ID
        const auto noIdPath = rootPath / "no-id";
        fs::create_directories(noIdPath);
        {
            std::ofstream f(noIdPath / "manifest.toml");
            f << "format_version = '1'\ntype = 'collection'\n";
        }
        QVERIFY(loadError(noIdPath).contains("has no collection ID"));

        // things that are no EDL collection can not be loaded
        QVERIFY(loadError(collectionPath / "data").contains("does not contain an EDL collection"));
        QVERIFY(loadError(collectionPath / "odd").contains("contains no EDL collection"));
        QVERIFY(loadError(rootPath / "nonexistent").contains("does not exist"));
        QVERIFY(loadError(collectionPath / "manifest.toml").contains("is not a directory"));
    }

    void runEDLDataPartChecks()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        auto collection = std::make_unique<EDLCollection>("parts");
        collection->setRootPath(dir.path().toStdString());
        auto dset = collection->datasetByName("data", EDLCreateFlag::MUST_CREATE).value_or(nullptr);
        QVERIFY(dset != nullptr);

        // complete data files are only accepted if all of their parts are within the dataset
        EDLDataFile goodData;
        goodData.fileType = "spikeglx";
        goodData.parts.push_back(EDLDataPart(std::string("run_g0")));
        goodData.parts.push_back(EDLDataPart(std::string("sub/./run_g1/")));
        goodData.parts[0].index = 0;
        goodData.parts[1].index = 1;
        QVERIFY(dset->setDataFile(goodData).has_value());
        QCOMPARE(dset->dataFile().parts[1].filename, std::string("sub/run_g1"));

        for (const auto &badName : {"../escape", "sub/../../escape", "/abs/path", "", "."}) {
            EDLDataFile badData;
            EDLDataPart badPart;
            badPart.filename = badName;
            badData.parts.push_back(badPart);
            QVERIFY2(!dset->setDataFile(badData).has_value(), badName);
            QVERIFY2(!dset->setAuxDataFiles({badData}).has_value(), badName);
        }
        // nothing was changed by the rejected data
        QCOMPARE(dset->dataFile().fileType, std::string("spikeglx"));
        QVERIFY(dset->auxDataFiles().empty());
        QVERIFY(collection->save().has_value());

        // the simple functions only keep the last part of a path, made safe to use as file name,
        // so the manifest always lists the file that is actually written
        auto dataPath = dset->setDataFile("store.zarr/");
        QCOMPARE(dset->dataFile().parts[0].filename, std::string("store.zarr"));
        QCOMPARE(dataPath, dset->path() / "store.zarr");
        dataPath = dset->setDataFile("sub/rec 12:30.csv ");
        QCOMPARE(dset->dataFile().parts[0].filename, std::string("rec 1230.csv"));
        QCOMPARE(dataPath, dset->path() / "rec 1230.csv");

        // names that can't be used at all are replaced, so the data is still described
        QCOMPARE(dset->setDataFile(".."), dset->path() / "data");
        QCOMPARE(dset->addDataFilePart(".", 1), dset->path() / "data-1");
        QCOMPARE(dset->dataFile().parts.size(), 2UL);

        // replacement names never collide with other parts
        QCOMPARE(dset->addDataFilePart("..", 1), dset->path() / "data-2");
        QCOMPARE(dset->addDataFilePart("data-3"), dset->path() / "data-3");
        QCOMPARE(dset->addDataFilePart(".."), dset->path() / "data-4");

        // data never takes the place of the metadata that describes it
        for (const auto &metaName : {"manifest.toml", "attributes.toml", "manifest.toml.123-4.tmp"}) {
            QVERIFY2(dset->setDataFile(metaName) == dset->path() / "data", metaName);
            QVERIFY2(!dset->addAuxDataFile(metaName).has_value(), metaName);
        }
        QCOMPARE(dset->setDataFile("manifest.toml.csv"), dset->path() / "manifest.toml.csv");
        dset->setDataFile("..");
        QVERIFY(dset->addDataFilePart(".", 1) == dset->path() / "data-1");

        // auxiliary data reports names it can't use
        auto auxPath = dset->addAuxDataFile("dir/");
        QVERIFY(auxPath.has_value());
        QCOMPARE(*auxPath, dset->path() / "dir");
        QVERIFY(!dset->addAuxDataFile("..").has_value());
        QVERIFY(!dset->addAuxDataFilePart("", "events").has_value());
        QCOMPARE(dset->auxDataFiles().size(), 1UL);

        QVERIFY(collection->validate().has_value());
        auto r = collection->save();
        QVERIFY2(r.has_value(), r.has_value() ? "" : r.error().c_str());
    }

    void runEDLMetadataWrites()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        auto collection = std::make_unique<EDLCollection>("writes");
        collection->setRootPath(dir.path().toStdString());
        auto dset = collection->datasetByName("data", EDLCreateFlag::MUST_CREATE).value_or(nullptr);
        QVERIFY(dset != nullptr);
        dset->setDataScanPattern("*", "Everything");
        dset->insertAttribute("rate", MetaValue{int64_t{100}});
        const auto dsetPath = dset->path();
        fs::create_directories(dsetPath);
        std::ofstream(dsetPath / "a.bin") << "data";

        // temporary files of writers that died, also of older Syntalos versions, are never data
        for (const auto &stale : {"manifest.toml.4242-0.tmp", "attributes.toml.4242-1.tmp", "manifest.toml.tmp"})
            std::ofstream(dsetPath / stale) << "stale";

        for (int i = 0; i < 2; ++i) {
            auto r = collection->save();
            QVERIFY2(r.has_value(), r.has_value() ? "" : r.error().c_str());
        }
        QCOMPARE(dset->dataFile().parts.size(), 1UL);
        QCOMPARE(dset->dataFile().parts[0].filename, std::string("a.bin"));

        // our own temporary files are gone once the metadata is in place
        size_t tmpFileCount = 0;
        for (const auto &entry : fs::directory_iterator(dsetPath)) {
            if (entry.path().string().ends_with(".tmp"))
                ++tmpFileCount;
        }
        QCOMPARE(tmpFileCount, 3UL);
        auto loaded = EDLCollection::load(collection->path());
        QVERIFY(loaded.has_value());
        const auto ldset = (*loaded)->datasetByName("data").value_or(nullptr);
        QVERIFY(ldset != nullptr);
        QCOMPARE(ldset->attributes().at("rate"), MetaValue{int64_t{100}});

        // a directory we may write to, but not read, can't be flushed, which is no reason to fail
        auto plain = collection->datasetByName("plain", EDLCreateFlag::MUST_CREATE).value_or(nullptr);
        QVERIFY(plain != nullptr);
        plain->setDataFile("p.bin");
        QVERIFY(plain->save().has_value());
        fs::permissions(plain->path(), fs::perms::owner_write | fs::perms::owner_exec);
        const auto unflushedSave = plain->save();
        fs::permissions(plain->path(), fs::perms::owner_all);
        QVERIFY2(unflushedSave.has_value(), unflushedSave.has_value() ? "" : unflushedSave.error().c_str());

        // a file that can't be replaced tells why
        fs::remove(plain->path() / "manifest.toml");
        fs::create_directory(plain->path() / "manifest.toml");
        const auto blockedSave = plain->save();
        QVERIFY(!blockedSave.has_value());
        QVERIFY2(
            blockedSave.error().contains(std::make_error_code(std::errc::is_a_directory).message()),
            blockedSave.error().c_str());
        fs::remove(plain->path() / "manifest.toml");

        // attributes that were removed don't stay behind on disk
        ldset->setAttributes({});
        auto r = ldset->save();
        QVERIFY2(r.has_value(), r.has_value() ? "" : r.error().c_str());
        QVERIFY(!fs::exists(dsetPath / "attributes.toml"));
        auto reloaded = EDLCollection::load(collection->path());
        QVERIFY(reloaded.has_value());
        QVERIFY((*reloaded)->datasetByName("data").value_or(nullptr)->attributes().empty());

        // when two processes save the same group, the one without attributes leaves the other's alone
        const auto sharedPath = fs::path(dir.path().toStdString()) / "shared";
        auto withAttrs = std::make_shared<EDLGroup>();
        withAttrs->setPath(sharedPath);
        withAttrs->insertAttribute("rig", MetaValue{"B"});
        auto withoutAttrs = std::make_shared<EDLGroup>();
        withoutAttrs->setPath(sharedPath);
        QVERIFY(withAttrs->saveSelf().has_value());
        QVERIFY(withoutAttrs->saveSelf().has_value());
        QVERIFY(fs::exists(sharedPath / "attributes.toml"));

        // but attributes it wrote itself are gone once it has none anymore
        withAttrs->setAttributes({});
        QVERIFY(withAttrs->saveSelf().has_value());
        QVERIFY(!fs::exists(sharedPath / "attributes.toml"));
    }

    void runEDLDetachedSave()
    {
        // groups always belong to us, but a dataset in them may be saved by another process
        for (const bool provisional : {true, false}) {
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            auto collection = std::make_shared<EDLCollection>("detached");
            collection->setRootPath(dir.path().toStdString());
            auto videos = collection->groupByName("videos", EDLCreateFlag::MUST_CREATE).value_or(nullptr);
            auto ours = videos->datasetByName("ours", EDLCreateFlag::MUST_CREATE).value_or(nullptr);
            auto theirs = videos->datasetByName("theirs", EDLCreateFlag::MUST_CREATE).value_or(nullptr);
            ours->setDataFile("ours.bin");
            theirs->setDataFile("theirs.bin");
            theirs->setDetached(true);

            const auto res = provisional ? collection->saveProvisional() : collection->save();
            QVERIFY2(res.has_value(), res.has_value() ? "" : res.error().c_str());
            QVERIFY(fs::exists(collection->path() / "manifest.toml"));
            QVERIFY(fs::exists(videos->path() / "manifest.toml"));
            QVERIFY(fs::exists(ours->path() / "manifest.toml"));
            QVERIFY(!fs::exists(theirs->path() / "manifest.toml"));

            QString err;
            const auto oursManifest = parseTomlFile(
                QString::fromStdString((ours->path() / "manifest.toml").string()),
                err);
            QCOMPARE(oursManifest.contains("state"), provisional);

            auto loaded = EDLCollection::load(collection->path());
            QVERIFY2(loaded.has_value(), loaded.has_value() ? "" : loaded.error().c_str());
            auto lvideos = (*loaded)->groupByName("videos").value_or(nullptr);
            QVERIFY(lvideos != nullptr);
            QVERIFY(lvideos->datasetByName("ours").has_value());
        }

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        auto collection = std::make_shared<EDLCollection>("worker");
        collection->setRootPath(dir.path().toStdString());
        auto videos = collection->groupByName("videos", EDLCreateFlag::MUST_CREATE).value_or(nullptr);
        QVERIFY(collection->saveProvisional().has_value());

        // another process only stands in for our groups, and only saves its own datasets in them
        auto workerRoot = std::make_shared<EDLGroup>();
        workerRoot->setPath(videos->path());
        workerRoot->setDetached(true);
        auto workerSub = workerRoot->groupByName("sub", EDLCreateFlag::CREATE_OR_OPEN).value_or(nullptr);
        workerSub->setDetached(true);
        auto workerDset = workerSub->datasetByName("data", EDLCreateFlag::MUST_CREATE).value_or(nullptr);
        workerDset->setDataFile("data.bin");

        // nothing is written into a group we did not save yet, so it would never be found
        auto res = workerRoot->save();
        QVERIFY(!res.has_value());
        QVERIFY2(res.error().contains("did not save it yet"), res.error().c_str());
        QVERIFY(!fs::exists(workerSub->path() / "manifest.toml"));
        QVERIFY(!fs::exists(workerDset->path() / "manifest.toml"));

        // once we saved the group, the other process can save its data in it, but never the group itself
        auto sub = videos->groupByName("sub", EDLCreateFlag::CREATE_OR_OPEN).value_or(nullptr);
        QVERIFY(sub->ensureParentSaved().has_value());
        const auto subManifestTime = fs::last_write_time(sub->path() / "manifest.toml");
        const auto videosManifestTime = fs::last_write_time(videos->path() / "manifest.toml");
        workerRoot->insertAttribute("lost", MetaValue{"never saved"});
        res = workerRoot->save();
        QVERIFY2(res.has_value(), res.has_value() ? "" : res.error().c_str());
        QVERIFY(fs::exists(workerDset->path() / "manifest.toml"));
        QCOMPARE(fs::last_write_time(sub->path() / "manifest.toml"), subManifestTime);
        QCOMPARE(fs::last_write_time(videos->path() / "manifest.toml"), videosManifestTime);
        QVERIFY(!fs::exists(videos->path() / "attributes.toml"));

        // saving a dataset of ours first saves the units above it, if they are not saved yet
        QTemporaryDir freshDir;
        QVERIFY(freshDir.isValid());
        auto fresh = std::make_shared<EDLCollection>("fresh");
        fresh->setRootPath(freshDir.path().toStdString());
        auto freshGroup = fresh->groupByName("group", EDLCreateFlag::MUST_CREATE).value_or(nullptr);
        auto freshDset = freshGroup->datasetByName("data", EDLCreateFlag::MUST_CREATE).value_or(nullptr);
        freshDset->setDataFile("data.bin");
        res = freshDset->save();
        QVERIFY2(res.has_value(), res.has_value() ? "" : res.error().c_str());
        QString err;
        for (const auto &unitPath : {fresh->path(), freshGroup->path()}) {
            const auto manifest = parseTomlFile(QString::fromStdString((unitPath / "manifest.toml").string()), err);
            QVERIFY2(err.isEmpty(), qPrintable(err));
            QCOMPARE(manifest.value("state").toString(), QStringLiteral("recording"));
        }
        QVERIFY(EDLCollection::load(fresh->path()).has_value());
    }

    void runEDLSaveRobustness()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto rootPath = fs::path(dir.path().toStdString());

        auto collection = std::make_shared<EDLCollection>("robust");
        collection->setRootPath(rootPath);
        const auto collectionPath = rootPath / "robust";

        // a file where a dataset directory should be makes saving that dataset fail
        fs::create_directories(collectionPath / "group");
        std::ofstream(collectionPath / "group" / "b-broken") << "in the way";
        QVERIFY(fs::is_regular_file(collectionPath / "group" / "b-broken"));

        auto group = collection->groupByName("group", EDLCreateFlag::MUST_CREATE).value_or(nullptr);
        for (const auto &dsetName : {"a-good", "b-broken", "c-good"}) {
            auto dset = group->datasetByName(dsetName, EDLCreateFlag::MUST_CREATE).value_or(nullptr);
            dset->setDataFile("data.bin");
        }

        // two units with the same name would write into the same directory
        group->addChild(std::make_shared<EDLDataset>("a-good"));

        for (const bool provisional : {true, false}) {
            const auto res = provisional ? collection->saveProvisional() : collection->save();
            QVERIFY(!res.has_value());
            QVERIFY2(res.error().contains("b-broken"), res.error().c_str());
            QVERIFY2(res.error().contains("same name"), res.error().c_str());

            // everything else was saved anyway
            QVERIFY(fs::exists(collectionPath / "manifest.toml"));
            QVERIFY(fs::exists(collectionPath / "group" / "manifest.toml"));
            QVERIFY(fs::exists(collectionPath / "group" / "a-good" / "manifest.toml"));
            QVERIFY(fs::exists(collectionPath / "group" / "c-good" / "manifest.toml"));
            for (const auto &entry : fs::directory_iterator(collectionPath / "group" / "a-good"))
                QVERIFY2(!entry.path().string().ends_with(".tmp"), entry.path().c_str());
        }

        // the first of two units with the same name is the one that was saved
        QString err;
        const auto manifest = parseTomlFile(
            QString::fromStdString((collectionPath / "group" / "a-good" / "manifest.toml").string()),
            err);
        QVERIFY2(err.isEmpty(), qPrintable(err));
        QVERIFY(manifest.contains("data"));

        // a dataset directory we can't look into keeps nothing else from being saved
        auto scanCollection = std::make_shared<EDLCollection>("scans");
        scanCollection->setRootPath(rootPath);
        auto unreadable = scanCollection->datasetByName("unreadable", EDLCreateFlag::MUST_CREATE).value_or(nullptr);
        auto readable = scanCollection->datasetByName("readable", EDLCreateFlag::MUST_CREATE).value_or(nullptr);
        for (const auto &dset : {unreadable, readable}) {
            dset->setDataScanPattern("*.bin");
            fs::create_directories(dset->path());
            std::ofstream(dset->path() / "a.bin") << "data";
        }
        fs::permissions(unreadable->path(), fs::perms::owner_write | fs::perms::owner_exec);
        std::error_code probeEc;
        fs::directory_iterator probe(unreadable->path(), probeEc);
        // root, or a filesystem without permissions, can look into it anyway
        if (probeEc) {
            const auto res = scanCollection->save();
            QVERIFY(!res.has_value());
            QVERIFY2(res.error().contains("unreadable"), res.error().c_str());
            QVERIFY(fs::exists(scanCollection->path() / "manifest.toml"));
            QVERIFY(fs::exists(readable->path() / "manifest.toml"));
            QCOMPARE(readable->dataFile().parts.size(), 1UL);

            // the patterns are kept, so they can still be resolved later
            QVERIFY(!unreadable->resolveScanPatterns().has_value());
            QCOMPARE(unreadable->dataScanPattern().first, std::string("*.bin"));
        }
        fs::permissions(unreadable->path(), fs::perms::owner_all);
        QVERIFY(unreadable->resolveScanPatterns().has_value());
        QCOMPARE(unreadable->dataFile().parts.size(), 1UL);
    }

    void runUtilsSortTest()
    {
        std::vector<std::string>
            files{"test_1.mkv", "test_2.mkv", "test_9.mkv", "test_07.mkv", "test_10.mkv", "test_11.mkv", "test_8.mkv"};
        edl::naturalNumListSort(files);
        QCOMPARE(files[0], "test_07.mkv");
        QCOMPARE(files[1], "test_1.mkv");
        QCOMPARE(files[2], "test_2.mkv");
        QCOMPARE(files[3], "test_8.mkv");
        QCOMPARE(files[4], "test_9.mkv");
        QCOMPARE(files[5], "test_10.mkv");
        QCOMPARE(files[6], "test_11.mkv");

        // video sections and their timestamps must end up in the same order
        using StrList = std::vector<std::string>;
        StrList videos{"cam_sec2.mkv", "cam_sec10.mkv", "cam.mkv", "cam_sec1.mkv"};
        edl::naturalNumListSort(videos);
        QCOMPARE(videos, (StrList{"cam.mkv", "cam_sec1.mkv", "cam_sec2.mkv", "cam_sec10.mkv"}));
        StrList tsyncs{
            "cam_sec2_timestamps.tsync",
            "cam_sec10_timestamps.tsync",
            "cam_timestamps.tsync",
            "cam_sec1_timestamps.tsync"};
        edl::naturalNumListSort(tsyncs);
        QCOMPARE(
            tsyncs,
            (StrList{
                "cam_timestamps.tsync",
                "cam_sec1_timestamps.tsync",
                "cam_sec2_timestamps.tsync",
                "cam_sec10_timestamps.tsync"}));

        // sections of sliced videos
        StrList slices{"cam_sec1_1.mkv", "cam_2.mkv", "cam_10.mkv", "cam_1.mkv", "cam_sec1_2.mkv"};
        edl::naturalNumListSort(slices);
        QCOMPARE(slices, (StrList{"cam_1.mkv", "cam_2.mkv", "cam_10.mkv", "cam_sec1_1.mkv", "cam_sec1_2.mkv"}));

        // a shared suffix does not cut numbers in two
        StrList numbers{"rows_21.tsv", "rows_101.tsv", "rows_1.tsv", "rows_11.tsv"};
        edl::naturalNumListSort(numbers);
        QCOMPARE(numbers, (StrList{"rows_1.tsv", "rows_11.tsv", "rows_21.tsv", "rows_101.tsv"}));
        StrList single{"cam.mkv"};
        edl::naturalNumListSort(single);
        QCOMPARE(single, StrList{"cam.mkv"});
    }

    void runUuidTest()
    {
        const QRegularExpression uuidRe(
            QStringLiteral("^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$"));

        const auto beforeMs = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
                .count());
        const auto uuid = newUuid7();
        const auto afterMs = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
                .count());

        const auto uuidStr = QString::fromStdString(uuid.toHex());
        qDebug() << "Generated sample UUIDv7:" << uuidStr;
        QVERIFY2(uuidRe.match(uuidStr).hasMatch(), qPrintable(uuidStr));
        QCOMPARE(uuidStr.size(), 36);
        QCOMPARE(uuidStr[8], '-');
        QCOMPARE(uuidStr[13], '-');
        QCOMPARE(uuidStr[18], '-');
        QCOMPARE(uuidStr[23], '-');

        QCOMPARE((uuid[6] >> 4), 0x7);
        QCOMPARE((uuid[8] >> 6), 0x2);

        const auto tsMs = (static_cast<uint64_t>(uuid[0]) << 40) | (static_cast<uint64_t>(uuid[1]) << 32)
                          | (static_cast<uint64_t>(uuid[2]) << 24) | (static_cast<uint64_t>(uuid[3]) << 16)
                          | (static_cast<uint64_t>(uuid[4]) << 8) | static_cast<uint64_t>(uuid[5]);
        QVERIFY(tsMs >= beforeMs);
        QVERIFY(tsMs <= (afterMs + 1));

        QCOMPARE(Uuid::fromHex(uuidStr.toStdString()).value(), uuid);
        QCOMPARE(Uuid::fromHex(uuidStr.toUpper().toStdString()).value(), uuid);

        // only the canonical form is accepted
        QVERIFY(!Uuid::fromHex("").has_value());
        QVERIFY(!Uuid::fromHex("12345678123412341234123456789abc").has_value());
        QVERIFY(!Uuid::fromHex("{12345678-1234-1234-1234-123456789abc}").has_value());
        QVERIFY(!Uuid::fromHex("12345678-1234-1234-1234-123456789abx").has_value());
        QVERIFY(!Uuid::fromHex("1234567-81234-1234-1234-123456789abc").has_value());
        QVERIFY(!Uuid::fromHex("123456781234123412341234123456789abc").has_value());
        QVERIFY(!Uuid::fromHex("12345678_1234-1234-1234-123456789abc").has_value());
        QVERIFY(!Uuid::fromHex("12345678-1234-1234-1234-123456789abc ").has_value());
    }

    void runMonikerTest()
    {
        // makeAnimalMoniker is random - verify only the shape.
        const QRegularExpression animalRe(QStringLiteral("^[a-z0-9]+(-[a-z0-9]+)+$"));
        for (int i = 0; i < 16; ++i) {
            const auto m = QString::fromStdString(makeAnimalMoniker());
            QVERIFY2(animalRe.match(m).hasMatch(), qPrintable(m));
        }

        // The deterministic moniker functions are stable across runs
        const auto u1 = Uuid::fromHex("12345678-1234-7abc-8def-0123456789ab").value();
        const auto u2 = Uuid::fromHex("fedcba98-7654-7321-8fed-cba987654321").value();
        QCOMPARE(makeMonikerForUuid(u1), std::string("inter-chuck-tar"));
        QCOMPARE(makeMonikerForUuid(u2), std::string("functioning-navigator"));

        QCOMPARE(makeMonikerForString("hello world"), std::string("insulting-eggs"));
        QCOMPARE(makeMonikerForString("hello worle"), std::string("remedial-rehash"));
        QCOMPARE(makeMonikerForString(""), std::string("merry-potato"));
    }

    void runCollectionMonikerTest()
    {
        const auto fixedUuid = Uuid::fromHex("12345678-1234-7abc-8def-0123456789ab").value();
        std::unique_ptr<EDLCollection> collection(new EDLCollection("moniker-experiment", fixedUuid));

        // No moniker by default.
        QVERIFY(collection->collectionMoniker().empty());

        collection->setCollectionHasMoniker(true);
        QCOMPARE(collection->collectionMoniker(), std::string("inter-chuck-tar"));

        // Disabling clears it again.
        collection->setCollectionHasMoniker(false);
        QVERIFY(collection->collectionMoniker().empty());

        // Re-enable and verify it round-trips into the manifest.
        collection->setCollectionHasMoniker(true);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        collection->setRootPath(dir.path().toStdString());

        auto res = collection->save();
        if (!res.has_value())
            QFAIL(res.error().c_str());

        const auto manifestPath = QString::fromStdString(collection->path()) + QStringLiteral("/manifest.toml");
        QString err;
        const auto manifest = parseTomlFile(manifestPath, err);
        QVERIFY2(err.isEmpty(), qPrintable(err));
        QCOMPARE(manifest.value("collection_moniker").toString(), QStringLiteral("inter-chuck-tar"));
    }

    void runCompactNameTest()
    {
        using edl::makeCompactName;

        // lowercase + ASCII-only, dash-separated
        const edl::CompactNameOptions slug{.fallback = "unnamed", .lowercase = true, .asciiOnly = true};

        QCOMPARE(makeCompactName("Hello World", slug), "hello-world");
        QCOMPARE(makeCompactName("  Multiple   Spaces\tand_Tabs  ", slug), "multiple-spaces-and_tabs");
        QCOMPARE(makeCompactName("Größenwahn & Übermut!", slug), "grenwahn-bermut!");
        QCOMPARE(makeCompactName("C++23 is great", slug), "c++23-is-great");
        QCOMPARE(makeCompactName("a+b#c?d", slug), "a+bcd");

        // length capping prefers the last word boundary that still fits
        QCOMPARE(makeCompactName("The quick brown fox jumps", {.maxLength = 14, .lowercase = true}), "the-quick");
        // an overlong single word has no boundary, so it is hard-cut
        QCOMPARE(makeCompactName("Supercalifragilistic", {.maxLength = 8, .lowercase = true}), "supercal");
        // maxLength is a byte count; a hard cut backs up to a UTF-8 codepoint boundary
        // (each "ß" is 2 bytes, so a limit of 5 keeps two of them, not 2.5)
        QCOMPARE(makeCompactName("ßßßß", {.maxLength = 5}), "ßß");

        // `: / \` map to underscore; the `_-` artifact is cleaned up
        QCOMPARE(makeCompactName("a: b", {.lowercase = true}), "a-b");
        // dots map to dashes so they cannot be mistaken for a file extension
        QCOMPARE(makeCompactName("v1.2.mkv", slug), "v1-2-mkv");

        // case-preserving, spaces removed (simplifyStrForFileBasename non-lower behavior)
        QCOMPARE(makeCompactName("Hello World", {.wordSeparator = '\0'}), "HelloWorld");
        QCOMPARE(makeCompactName("a: b", {.wordSeparator = '\0'}), "a_b");

        // fallback is normalized through the same rules; if it survives it is used
        QCOMPARE(
            makeCompactName("•••", {.maxLength = 16, .fallback = "Unnamed Item", .lowercase = true, .asciiOnly = true}),
            "unnamed-item");
        // empty input falls back, and the fallback is length-capped too
        QCOMPARE(makeCompactName("", {.maxLength = 4, .fallback = "placeholder"}), "plac");
    }

    void runFileBasenameTest()
    {
        // lowercase variant (default): whitespace -> dash, lowercased
        QCOMPARE(simplifyStrForFileBasename(QStringLiteral("Hello World")), QStringLiteral("hello-world"));
        // case-preserving variant: whitespace removed (camelCase-joined)
        QCOMPARE(simplifyStrForFileBasename(QStringLiteral("Hello World"), false), QStringLiteral("HelloWorld"));

        // path/drive separators map to underscore (both variants)
        QCOMPARE(simplifyStrForFileBasename(QStringLiteral("a/b:c"), true), QStringLiteral("a_b_c"));
        QCOMPARE(simplifyStrForFileBasename(QStringLiteral("exp.1 trial"), true), QStringLiteral("exp-1-trial"));

        // Unicode is preserved and Unicode-aware lowercased by the wrapper
        QCOMPARE(simplifyStrForFileBasename(QStringLiteral("Über Mut & Spaß"), true), QStringLiteral("über-mut-spaß"));
        QCOMPARE(simplifyStrForFileBasename(QStringLiteral("Über Mut & Spaß"), false), QStringLiteral("ÜberMutSpaß"));

        QCOMPARE(simplifyStrForFileBasename(QStringLiteral("a#b?c*"), true), QStringLiteral("abc"));

        // length cap
        QCOMPARE(
            simplifyStrForFileBasename(QStringLiteral("The quick brown fox"), true, 9),
            QStringLiteral("the-quick"));

        // empty input falls back to "unnamed"
        QCOMPARE(simplifyStrForFileBasename(QString(), true), QStringLiteral("unnamed"));
        QCOMPARE(simplifyStrForFileBasename(QString(), false), QStringLiteral("unnamed"));

        // std::string overload mirrors the QString one
        QCOMPARE(simplifyStrForFileBasename(std::string("Hello World"), true), std::string("hello-world"));
    }
};

QTEST_MAIN(TestEDL)
#include "test-edlstorage.moc"
