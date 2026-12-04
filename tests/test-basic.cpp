
#include <QDebug>
#include <QPainter>
#include <QtTest>
#include <iostream>
#include <limits>
#include "datactl/datatypes.h"
#include "datactl/frametype.h"
#include "moduleapi.h"
#include "streams/stream.h"

using namespace Syntalos;

class TestBasic : public QObject
{
    Q_OBJECT
private:
private slots:
    void testNumToStringIntegers()
    {
        // Signed integers
        QCOMPARE(numToString(int8_t(0)), "0");
        QCOMPARE(numToString(int8_t(42)), "42");
        QCOMPARE(numToString(int8_t(-42)), "-42");
        QCOMPARE(numToString(int8_t(127)), "127");
        QCOMPARE(numToString(int8_t(-128)), "-128");

        QCOMPARE(numToString(int16_t(1234)), "1234");
        QCOMPARE(numToString(int16_t(-1234)), "-1234");
        QCOMPARE(numToString(int16_t(32767)), "32767");
        QCOMPARE(numToString(int16_t(-32768)), "-32768");

        QCOMPARE(numToString(int32_t(123456)), "123456");
        QCOMPARE(numToString(int32_t(-123456)), "-123456");
        QCOMPARE(numToString(int32_t(2147483647)), "2147483647");
        QCOMPARE(numToString(int32_t(-2147483648)), "-2147483648");

        QCOMPARE(numToString(int64_t(9876543210)), "9876543210");
        QCOMPARE(numToString(int64_t(-9876543210)), "-9876543210");
        QCOMPARE(numToString(std::numeric_limits<int64_t>::max()), "9223372036854775807");
        QCOMPARE(numToString(std::numeric_limits<int64_t>::min()), "-9223372036854775808");

        // Unsigned integers
        QCOMPARE(numToString(uint8_t(0)), "0");
        QCOMPARE(numToString(uint8_t(255)), "255");

        QCOMPARE(numToString(uint16_t(0)), "0");
        QCOMPARE(numToString(uint16_t(65535)), "65535");

        QCOMPARE(numToString(uint32_t(0)), "0");
        QCOMPARE(numToString(uint32_t(4294967295)), "4294967295");

        QCOMPARE(numToString(uint64_t(0)), "0");
        QCOMPARE(numToString(uint64_t(18446744073709551615ULL)), "18446744073709551615");
    }

    void testNumToStringFloats()
    {
        // Basic float tests
        QCOMPARE(numToString(0.0f), "0");
        QCOMPARE(numToString(0.0), "0");
        QCOMPARE(numToString(-0.0), "0"); // canonicalized to +0

        // Simple values (should use fixed notation)
        QCOMPARE(numToString(3.14159f), "3.14159");

        QCOMPARE(numToString(2.718281828459045), "2.718281828459045");

        // Negative values
        QCOMPARE(numToString(-123.456), "-123.456");

        // Very small values (uses scientific notation)
        QCOMPARE(numToString(1.23e-10), "1.23e-10");

        // Very large values (uses scientific notation)
        QCOMPARE(numToString(1.23e15), "1.23e+15");

        // Special cases
        QCOMPARE(numToString(999999.0), "999999");
        QCOMPARE(numToString(0.0001), "0.0001");
    }

    void testNumToStringLongDouble()
    {
        // Basic long double tests
        QCOMPARE(numToString(0.0L), "0");
        QCOMPARE(numToString(-0.0L), "0"); // canonicalized to +0
        QCOMPARE(numToString(1.0L), "1");

        // to_chars uses shortest round-trippable representation, not necessarily
        // all digits from the literal. Verify it starts correctly and round-trips.
        auto result = numToString(3.14159265358979323846L);
        QVERIFY2(result.starts_with("3.1415926535897932"), qPrintable(QString::fromStdString(result)));

        // Extreme values
        result = numToString(std::numeric_limits<long double>::min());
        QVERIFY(!result.empty());
        QVERIFY(result.find("e-") != std::string::npos);

        result = numToString(std::numeric_limits<long double>::max());
        QVERIFY(!result.empty());
        QVERIFY(result.find("e+") != std::string::npos);
    }

    void testNumToStringBool()
    {
        QCOMPARE(numToString(true), "true");
        QCOMPARE(numToString(false), "false");
    }

    void testMatEnsureExclusive()
    {
        cv::Mat mat(4, 4, CV_8UC1);
        const auto *buffer = mat.data;

        // sole owner and unchanged shape: the pixel buffer has to be recycled
        matEnsureExclusive(mat, 4, 4, CV_8UC1);
        QCOMPARE(mat.data, buffer);

        // a subscriber still holds a shallow copy of the published frame, so we must
        // not hand the same buffer out again (this is what cv::Mat::create() would do)
        cv::Mat queued = mat;
        matEnsureExclusive(mat, 4, 4, CV_8UC1);
        QVERIFY(mat.data != buffer);
        QCOMPARE(queued.data, buffer);
        QCOMPARE(mat.rows, 4);
        QCOMPARE(mat.cols, 4);
        QCOMPARE(mat.type(), CV_8UC1);

        // a different shape or type always needs a new buffer
        buffer = mat.data;
        matEnsureExclusive(mat, 8, 4, CV_8UC1);
        QVERIFY(mat.data != buffer);
        QCOMPARE(mat.rows, 8);

        buffer = mat.data;
        matEnsureExclusive(mat, 8, 4, CV_16UC1);
        QVERIFY(mat.data != buffer);
        QCOMPARE(mat.type(), CV_16UC1);
    }

    void testModuleColorFromIcon()
    {
        // an icon with a large area of the first color and a smaller one of the second
        class IconInfo : public ModuleInfo
        {
        public:
            IconInfo(const QColor &large, const QColor &small)
            {
                QPixmap pixmap(32, 32);
                pixmap.fill(large);
                QPainter(&pixmap).fillRect(8, 8, 14, 14, small);
                m_icon = QIcon(pixmap);
            }
            QIcon icon() const override
            {
                return m_icon;
            }
            AbstractModule *createModule(QObject *) override
            {
                return nullptr;
            }

        private:
            QIcon m_icon;
        };

        const auto luminance = [](const QColor &c) {
            return 0.2126 * std::pow(c.redF(), 2.2) + 0.7152 * std::pow(c.greenF(), 2.2)
                   + 0.0722 * std::pow(c.blueF(), 2.2);
        };
        const auto hueDistance = [](const QColor &a, const QColor &b) {
            return std::abs(std::remainder(a.hslHue() - b.hslHue(), 360.0));
        };

        // a bright, vivid color on dark blue-gray is the color of the icon, toned down
        const QColor magenta(0xed, 0x22, 0x5d);
        auto color = IconInfo(QColor(0x1e, 0x2a, 0x38), magenta).color();
        QVERIFY2(hueDistance(color, magenta) < 8, qPrintable(color.name()));
        QVERIFY(color.hslSaturationF() < magenta.hslSaturationF());

        // two colors are not mixed into a third one
        const QColor blue(0x30, 0x60, 0xd0);
        color = IconInfo(blue, QColor(0xf0, 0xc0, 0x20)).color();
        QVERIFY2(hueDistance(color, blue) < 8, qPrintable(color.name()));

        // a related color nearby shifts the result a little towards it
        const auto mixed = IconInfo(blue, QColor(0x20, 0xb0, 0xa0)).color();
        QVERIFY2(mixed.hslHue() < color.hslHue() && mixed.hslHue() > 195, qPrintable(mixed.name()));

        // whatever the icon looks like, the color can be seen on white and on dark backgrounds
        const QList<QColor> iconColors = {
            Qt::white,
            Qt::black,
            Qt::gray,
            Qt::yellow,
            Qt::blue,
            Qt::cyan,
            QColor(0x20, 0x00, 0x30),
            QColor(0xff, 0xf0, 0xc0),
        };
        for (const auto &large : iconColors) {
            for (const auto &small : iconColors) {
                color = IconInfo(large, small).color();
                QVERIFY2(luminance(color) > 0.08 && luminance(color) < 0.30, qPrintable(color.name()));
                QVERIFY2(color.hslSaturationF() < 0.72, qPrintable(color.name()));
            }
        }

        // an icon without color gets a neutral gray
        color = IconInfo(Qt::white, Qt::darkGray).color();
        QCOMPARE(color.hslSaturation(), 0);
    }

    void testStreamTypeCompatibility()
    {
        const auto compat = [](BaseDataType::TypeId from, BaseDataType::TypeId to) {
            return checkStreamTypesCompatible(from, to);
        };
        using T = BaseDataType;

        // identity
        QVERIFY(compat(T::SignalBlockI16, T::SignalBlockI16));
        QVERIFY(compat(T::Frame, T::Frame));

        // widening casts of the 16-bit integer blocks
        QVERIFY(compat(T::SignalBlockI16, T::SignalBlockI32));
        QVERIFY(compat(T::SignalBlockI16, T::SignalBlockF32));
        QVERIFY(compat(T::SignalBlockU16, T::SignalBlockI32));
        QVERIFY(compat(T::SignalBlockU16, T::SignalBlockF32));
        QVERIFY(compat(T::SignalBlockI32, T::SignalBlockF32));
        QVERIFY(compat(T::SignalBlockF32, T::SignalBlockI32));

        // signedness must never be reinterpreted implicitly
        QVERIFY(!compat(T::SignalBlockI16, T::SignalBlockU16));
        QVERIFY(!compat(T::SignalBlockU16, T::SignalBlockI16));

        // no narrowing into the 16-bit types
        QVERIFY(!compat(T::SignalBlockI32, T::SignalBlockI16));
        QVERIFY(!compat(T::SignalBlockF32, T::SignalBlockI16));
        QVERIFY(!compat(T::SignalBlockI32, T::SignalBlockU16));
        QVERIFY(!compat(T::SignalBlockF32, T::SignalBlockU16));

        // unrelated types
        QVERIFY(!compat(T::Frame, T::SignalBlockI16));
        QVERIFY(!compat(T::SignalBlockI16, T::TableRow));

        // name round-trip of the new type
        QCOMPARE(BaseDataType::typeIdFromString("SignalBlockI16"), T::SignalBlockI16);
        QCOMPARE(
            QString::fromStdString(BaseDataType::typeIdToString(T::SignalBlockI16)),
            QStringLiteral("SignalBlockI16"));
    }
};

QTEST_MAIN(TestBasic)
#include "test-basic.moc"
