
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

    void runBenchmark()
    {
        QBENCHMARK {
            tsyncFileRWForDTypes(TSyncFileDataType::UINT32, TSyncFileDataType::UINT64, 512000);
        }
    }
};

QTEST_MAIN(TestTSyncFile)
#include "test-tsyncfile.moc"
