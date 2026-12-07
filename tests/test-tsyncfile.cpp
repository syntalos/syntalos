
#include <QDebug>
#include <QtTest>
#include <iostream>

#include "datactl/syclock.h"
#include "datactl/timesync.h"
#include "utils/misc.h"

using namespace Syntalos;

class TestTSyncFile : public QObject
{
    Q_OBJECT
private slots:

    void tsyncFileRWForDTypes(TSyncFileDataType dt1, TSyncFileDataType dt2, int values_n = 142000)
    {
        auto tsFilename = QStringLiteral("/tmp/tstest-%1").arg(createRandomString(8)).toStdString();

        // write a timesync file
        auto tswriter = std::make_unique<TimeSyncFileWriter>();
        tswriter->setFileName(tsFilename);
        tswriter->setTimeDataTypes(dt1, dt2);
        auto ret = tswriter->open(
            "UnittestDummyModule",
            Uuid::fromHex("a12975f1-84b7-4350-8683-7a5fe9ed968f").value(),
            microseconds_t(1500));
        QVERIFY2(ret, tswriter->lastError().c_str());

        QElapsedTimer timer;
        timer.start();
        for (int i = 0; i < values_n; ++i) {
            const auto tbase = microseconds_t(i * 1000);
            tswriter->writeTimes(tbase, tbase + microseconds_t(i * 51));
        }
        tswriter->close();
        qDebug().noquote() << "TSync write operation took" << timer.elapsed() << "milliseconds";

        // read the timesync file
        auto tsreader = std::make_unique<TimeSyncFileReader>();
        timer.start();
        ret = tsreader->open(tsFilename + ".tsync");
        QVERIFY2(ret, tsreader->lastError().c_str());
        qDebug().noquote() << "TSync read operation took" << timer.elapsed() << "milliseconds";

        QCOMPARE(tsreader->moduleName(), QStringLiteral("UnittestDummyModule"));
        QCOMPARE(tsreader->collectionId(), Uuid::fromHex("a12975f1-84b7-4350-8683-7a5fe9ed968f").value());
        QCOMPARE(tsreader->tolerance().count(), 1500);
        QCOMPARE(tsreader->timeDTypes(), qMakePair(dt1, dt2));
        QCOMPARE(tsreader->syncMode(), TSyncFileMode::CONTINUOUS);

        const auto timesRead = tsreader->times();
        QCOMPARE((int)timesRead.size(), values_n);
        for (size_t i = 0; i < timesRead.size(); ++i) {
            const auto pair = timesRead[i];
            const auto tbase = (long)i * 1000;
            QCOMPARE(pair.first, tbase);
            QCOMPARE(pair.second, tbase + (long)i * 51);
        }

        // delete temporary file
        QFile file(QString::fromUtf8(tsFilename + ".tsync"));
        file.remove();
    }

    void runTestTSyncInt32_Int32()
    {
        tsyncFileRWForDTypes(TSyncFileDataType::INT32, TSyncFileDataType::INT32);
    }

    void runTestTSyncInt32_UInt32()
    {
        tsyncFileRWForDTypes(TSyncFileDataType::INT32, TSyncFileDataType::UINT32);
    }

    void runTestTSyncUInt64_UInt64()
    {
        tsyncFileRWForDTypes(TSyncFileDataType::UINT64, TSyncFileDataType::UINT64);
    }

    void runTestTSyncUInt32_UInt64()
    {
        tsyncFileRWForDTypes(TSyncFileDataType::UINT32, TSyncFileDataType::UINT64);
    }

    void runTestWriteErrorReporting()
    {
        // /dev/full accepts opening for writing, but fails every write with ENOSPC
        // (like a full disk would) - we expect this to be reported clearly.
        if (!QFile::exists(QStringLiteral("/dev/full")))
            QSKIP("/dev/full is not available on this system");

        // the writer enforces a .tsync suffix, so we need a symlink to the device
        const auto fullLink = QStringLiteral("/tmp/tstest-%1.tsync").arg(createRandomString(8));
        QVERIFY(QFile::link(QStringLiteral("/dev/full"), fullLink));

        auto tswriter = std::make_unique<TimeSyncFileWriter>();
        tswriter->setFileName(fullLink.toStdString());
        QVERIFY(!tswriter->hasError());
        const auto ret = tswriter->open(
            "UnittestDummyModule",
            Uuid::fromHex("a12975f1-84b7-4350-8683-7a5fe9ed968f").value());
        qDebug().noquote() << "Reported error:" << QString::fromStdString(tswriter->lastError());
        QVERIFY(!ret);
        QVERIFY(tswriter->hasError());
        QVERIFY(QString::fromStdString(tswriter->lastError()).contains(QStringLiteral("Writing header failed")));
        QVERIFY(!tswriter->close());
        QFile::remove(fullLink);

        // writing data to a good file must not report an error, and a failure while
        // writing the data section must be reported by close()
        auto tsFilename = QStringLiteral("/tmp/tstest-%1").arg(createRandomString(8)).toStdString();
        tswriter = std::make_unique<TimeSyncFileWriter>();
        tswriter->setFileName(tsFilename);
        QVERIFY2(
            tswriter->open("UnittestDummyModule", Uuid::fromHex("a12975f1-84b7-4350-8683-7a5fe9ed968f").value()),
            tswriter->lastError().c_str());
        QVERIFY(!tswriter->hasError());
        for (int i = 0; i < 1000; ++i)
            tswriter->writeTimes(microseconds_t(i * 1000), microseconds_t(i * 1000 + 5));
        QVERIFY(!tswriter->hasError());
        QVERIFY2(tswriter->close(), tswriter->lastError().c_str());
        QFile::remove(QString::fromStdString(tsFilename + ".tsync"));
    }

    void runTestFlushWhileWriting()
    {
        // entries have to reach the disk while the file is still being written,
        // otherwise all timestamps of a run are lost if the process dies
        const auto tsBasename = QStringLiteral("/tmp/tstest-%1").arg(createRandomString(8));
        const auto tsFilename = tsBasename + QStringLiteral(".tsync");

        auto tswriter = std::make_unique<TimeSyncFileWriter>();
        tswriter->setFileName(tsBasename.toStdString());
        tswriter->setChunkSize(128);
        tswriter->setTimeDataTypes(TSyncFileDataType::INT64, TSyncFileDataType::INT64);
        QVERIFY2(
            tswriter->open("UnittestDummyModule", Uuid::fromHex("a12975f1-84b7-4350-8683-7a5fe9ed968f").value()),
            tswriter->lastError().c_str());
        tswriter->flush();
        const auto headerSize = QFileInfo(tsFilename).size();
        QVERIFY(headerSize > 0);

        // a completed block is written out immediately, together with its terminator
        const qint64 entrySize = 2 * sizeof(int64_t);
        for (int i = 0; i < 128; ++i)
            tswriter->writeTimes(microseconds_t(i * 1000), microseconds_t(i * 1000 + 5));
        const auto oneBlockSize = headerSize + 128 * entrySize + 16;
        QCOMPARE(QFileInfo(tsFilename).size(), oneBlockSize);

        for (int i = 0; i < 10; ++i)
            tswriter->writeTimes(microseconds_t(i * 1000), microseconds_t(i * 1000 + 5));

        // closing terminates the open block, the result is a regular file
        QVERIFY2(tswriter->close(), tswriter->lastError().c_str());
        QCOMPARE(QFileInfo(tsFilename).size(), oneBlockSize + 10 * entrySize + 16);

        TimeSyncFileReader tsreader;
        QVERIFY2(tsreader.open(tsFilename.toStdString()), tsreader.lastError().c_str());
        QCOMPARE(tsreader.times().size(), 138LU);
        QFile::remove(tsFilename);
    }

    void runTestFinalizeInterrupted()
    {
        // A file cut off at any point (as the writing process died) must be repairable,
        // keeping every complete entry. We write a complete file, and cut copies of it.
        const auto tsBasename = QStringLiteral("/tmp/tstest-%1").arg(createRandomString(8));
        const auto tsFilename = tsBasename + QStringLiteral(".tsync");
        const int blockSize = 128;
        const int nEntries = 300;
        const qint64 entrySize = sizeof(uint32_t) + sizeof(uint64_t);

        TimeSyncFileWriter tswriter;
        tswriter.setFileName(tsBasename.toStdString());
        tswriter.setChunkSize(blockSize);
        tswriter.setTimeDataTypes(TSyncFileDataType::UINT32, TSyncFileDataType::UINT64);
        tswriter.setTimeUnits(TSyncFileTimeUnit::INDEX, TSyncFileTimeUnit::MICROSECONDS);
        QVERIFY2(
            tswriter.open("UnittestDummyModule", Uuid::fromHex("a12975f1-84b7-4350-8683-7a5fe9ed968f").value()),
            tswriter.lastError().c_str());
        for (int i = 0; i < nEntries; ++i)
            tswriter.writeTimes(static_cast<uint64_t>(i), static_cast<uint64_t>(i * 1000 + 5));
        QVERIFY(tswriter.close());

        QFile full(tsFilename);
        QVERIFY(full.open(QIODevice::ReadOnly));
        const auto fullData = full.readAll();
        full.close();

        TimeSyncFileChecker checker;
        auto res = checker.open(tsFilename.toStdString());
        QVERIFY2(res.has_value(), res.has_value() ? "" : res.error().c_str());
        QVERIFY(checker.isFinalized());
        QVERIFY(checker.isHeaderComplete());
        QCOMPARE(checker.entryCount(), static_cast<size_t>(nEntries));
        QCOMPARE(checker.fileSize(), static_cast<uint64_t>(fullData.size()));
        QCOMPARE(checker.danglingBytes(), static_cast<uint64_t>(0));

        // the file holds two full blocks, and a final block with the remaining entries
        const auto blockBytes = blockSize * entrySize + 16;
        const auto lastBlockBytes = (nEntries - 2 * blockSize) * entrySize + 16;
        const auto headerEnd = fullData.size() - 2 * blockBytes - lastBlockBytes;

        // cut position -> expected number of entries after the repair
        const std::vector<std::pair<qint64, size_t>> cuts = {
            {headerEnd - 16,                                   0       }, // header without terminator
            {headerEnd - 11,                                   0       }, // inside the header terminator
            {headerEnd - 3,                                    0       }, // inside the header checksum
            {headerEnd,                                        0       }, // header only
            {headerEnd + 10 * entrySize + 5,                   10      }, // inside the 11th entry
            {headerEnd + blockSize * entrySize,                128     }, // block without terminator
            {headerEnd + blockSize * entrySize + 7,            128     }, // inside the block terminator
            {headerEnd + blockBytes,                           128     }, // right after a complete block
            {headerEnd + 2 * blockBytes + 44 * entrySize,      nEntries}, // last block without terminator
            {headerEnd + 2 * blockBytes + 44 * entrySize + 9,  nEntries}, // inside the final terminator
            {headerEnd + 2 * blockBytes + 44 * entrySize + 13,
             nEntries                                                  }  // inside the final checksum, longer than an entry
        };
        for (const auto &[cutPos, expectedEntries] : cuts) {
            const auto cutFname = tsBasename + QStringLiteral("-cut.tsync");
            QFile cutFile(cutFname);
            QVERIFY(cutFile.open(QIODevice::WriteOnly | QIODevice::Truncate));
            cutFile.write(fullData.left(cutPos));
            cutFile.close();

            TimeSyncFileChecker cutChecker;
            auto state = cutChecker.open(cutFname.toStdString());
            QVERIFY2(state.has_value(), state.has_value() ? "" : state.error().c_str());
            QCOMPARE(cutChecker.entryCount(), expectedEntries);
            QCOMPARE(cutChecker.timeUnits().second, TSyncFileTimeUnit::MICROSECONDS);
            QCOMPARE(cutChecker.lastEntry().has_value(), expectedEntries > 0);
            if (expectedEntries > 0) {
                QCOMPARE(cutChecker.lastEntry()->first, static_cast<long long>(expectedEntries - 1));
                QCOMPARE(cutChecker.lastEntry()->second, static_cast<long long>((expectedEntries - 1) * 1000 + 5));
            }

            auto fixed = cutChecker.finalize();
            QVERIFY2(fixed.has_value(), fixed.has_value() ? "" : fixed.error().c_str());
            QVERIFY(cutChecker.isFinalized());
            QVERIFY(cutChecker.isHeaderComplete());
            QCOMPARE(cutChecker.entryCount(), expectedEntries);
            QCOMPARE(cutChecker.danglingBytes(), static_cast<uint64_t>(0));

            TimeSyncFileReader tsreader;
            QVERIFY2(tsreader.open(cutFname.toStdString()), tsreader.lastError().c_str());
            QCOMPARE(cutChecker.timeNames(), tsreader.timeNames());
            const auto times = tsreader.times();
            QCOMPARE(times.size(), expectedEntries);
            for (size_t i = 0; i < times.size(); ++i) {
                QCOMPARE(times[i].first, static_cast<long long>(i));
                QCOMPARE(times[i].second, static_cast<long long>(i * 1000 + 5));
            }
            QFile::remove(cutFname);
        }

        // the header must be complete for a file to be of any use
        {
            const auto cutFname = tsBasename + QStringLiteral("-cut.tsync");
            QFile cutFile(cutFname);
            QVERIFY(cutFile.open(QIODevice::WriteOnly | QIODevice::Truncate));
            cutFile.write(fullData.left(30));
            cutFile.close();
            TimeSyncFileChecker cutChecker;
            QVERIFY(!cutChecker.open(cutFname.toStdString()).has_value());
            QVERIFY(!cutChecker.finalize().has_value());
            QFile::remove(cutFname);
        }

        // an incomplete header terminator must still be what the writer would have written
        {
            const auto cutFname = tsBasename + QStringLiteral("-cut.tsync");
            auto damaged = fullData.left(headerEnd - 11);
            damaged[damaged.size() - 1] = static_cast<char>(damaged.back() ^ 0x5A);
            QFile cutFile(cutFname);
            QVERIFY(cutFile.open(QIODevice::WriteOnly | QIODevice::Truncate));
            cutFile.write(damaged);
            cutFile.close();
            TimeSyncFileChecker cutChecker;
            QVERIFY(!cutChecker.open(cutFname.toStdString()).has_value());
            QVERIFY(!cutChecker.finalize().has_value());
            QFile::remove(cutFname);
        }

        // a complete file stays untouched
        QVERIFY(checker.finalize().has_value());
        QVERIFY(checker.isFinalized());
        QCOMPARE(checker.entryCount(), static_cast<size_t>(nEntries));
        QVERIFY(full.open(QIODevice::ReadOnly));
        QCOMPARE(full.readAll(), fullData);
        full.close();
        QFile::remove(tsFilename);
    }

    void runBenchmark()
    {
        QBENCHMARK {
            tsyncFileRWForDTypes(TSyncFileDataType::UINT32, TSyncFileDataType::UINT64, 512000);
        }
    }
};

QTEST_MAIN(TestTSyncFile)
#include "test-tsyncfile.moc"
