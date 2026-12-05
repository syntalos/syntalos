/*
 * Copyright (C) 2026 Matthias Klumpp <matthias@tenstral.net>
 *
 * Licensed under the GNU Lesser General Public License Version 3
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published by
 * the Free Software Foundation, either version 3 of the license, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <QtTest>
#include <opencv2/core.hpp>

#include "dataconvert.h"
#include "frameconvert.h"
#include "framesocket-proto.h"
#include "mediaaccess.h"
#include "sketchsettings.h"

using namespace Syntalos;
using namespace Syntalos::P5;

class TestP5Sketch : public QObject
{
    Q_OBJECT
private slots:
    void frameHeaderRoundTrip()
    {
        FrameMsgHeader hdr;
        hdr.msgType = static_cast<uint16_t>(FrameMsgType::TO_PAGE);
        hdr.portIndex = 3;
        hdr.index = 1234567890123ULL;
        hdr.timeUsec = -42;
        hdr.width = 4;
        hdr.height = 2;
        hdr.channels = 4;

        std::vector<uint8_t> buf(FRAME_MSG_HEADER_SIZE + frameMsgPayloadSize(hdr), 0x7f);
        writeFrameMsgHeader(buf.data(), hdr);

        const auto parsed = parseFrameMsgHeader(buf.data(), buf.size());
        QVERIFY(parsed.has_value());
        QCOMPARE(parsed->magic, FRAME_MSG_MAGIC);
        QCOMPARE(parsed->msgType, hdr.msgType);
        QCOMPARE(parsed->portIndex, hdr.portIndex);
        QCOMPARE(parsed->index, hdr.index);
        QCOMPARE(parsed->timeUsec, hdr.timeUsec);
        QCOMPARE(parsed->width, hdr.width);
        QCOMPARE(parsed->height, hdr.height);
        QCOMPARE(parsed->channels, hdr.channels);

        // wire layout must match what the JavaScript side reads
        QCOMPARE(buf[0], 0x53); // 'S'
        QCOMPARE(buf[1], 0x35); // '5'
        QCOMPARE(buf[2], 0x50); // 'P'
        QCOMPARE(buf[3], 0x35); // '5'
        QCOMPARE(buf[24], 4);   // width, little endian
        QCOMPARE(buf[28], 2);   // height
    }

    void frameHeaderRejectsMalformed()
    {
        FrameMsgHeader hdr;
        hdr.msgType = 1;
        hdr.width = 2;
        hdr.height = 2;
        std::vector<uint8_t> buf(FRAME_MSG_HEADER_SIZE + 16, 0);
        writeFrameMsgHeader(buf.data(), hdr);
        QVERIFY(parseFrameMsgHeader(buf.data(), buf.size()).has_value());

        // too short
        QVERIFY(!parseFrameMsgHeader(buf.data(), 10).has_value());
        // payload size mismatch
        QVERIFY(!parseFrameMsgHeader(buf.data(), buf.size() - 1).has_value());
        // bad magic
        buf[0] = 0;
        QVERIFY(!parseFrameMsgHeader(buf.data(), buf.size()).has_value());
        buf[0] = 0x53;
        // wrong channel count
        hdr.channels = 3;
        writeFrameMsgHeader(buf.data(), hdr);
        QVERIFY(!parseFrameMsgHeader(buf.data(), buf.size()).has_value());
        // zero size
        hdr.channels = 4;
        hdr.width = 0;
        writeFrameMsgHeader(buf.data(), hdr);
        QVERIFY(!parseFrameMsgHeader(buf.data(), buf.size()).has_value());
    }

    void pixelConversions()
    {
        // BGR -> RGBA
        cv::Mat bgr(2, 2, CV_8UC3, cv::Scalar(10, 20, 30)); // B=10, G=20, R=30
        cv::Mat rgba(2, 2, CV_8UC4);
        QVERIFY(convertToRgba(bgr, rgba));
        const auto px = rgba.at<cv::Vec4b>(0, 0);
        QCOMPARE(px[0], 30);
        QCOMPARE(px[1], 20);
        QCOMPARE(px[2], 10);
        QCOMPARE(px[3], 255);

        // GRAY -> RGBA
        cv::Mat gray(2, 2, CV_8UC1, cv::Scalar(77));
        QVERIFY(convertToRgba(gray, rgba));
        QCOMPARE(rgba.at<cv::Vec4b>(1, 1), cv::Vec4b(77, 77, 77, 255));

        // BGRA -> RGBA is always opaque, the 4th byte may be padding
        cv::Mat bgra(2, 2, CV_8UC4, cv::Scalar(1, 2, 3, 0));
        QVERIFY(convertToRgba(bgra, rgba));
        QCOMPARE(rgba.at<cv::Vec4b>(0, 1), cv::Vec4b(3, 2, 1, 255));

        // 16-bit gray is scaled down
        cv::Mat gray16(2, 2, CV_16UC1, cv::Scalar(65535));
        QVERIFY(convertToRgba(gray16, rgba));
        QCOMPARE(rgba.at<cv::Vec4b>(0, 0)[0], 255);

        // mismatched destination is refused
        cv::Mat wrongDst(3, 3, CV_8UC4);
        QVERIFY(!convertToRgba(bgr, wrongDst));
        cv::Mat wrongType(2, 2, CV_8UC3);
        QVERIFY(!convertToRgba(bgr, wrongType));
    }

    void settingsRoundTrip()
    {
        auto s = SketchSettings::defaults(QStringLiteral("function setup() {}\n"));
        QCOMPARE(s.ports.size(), 4);
        s.options.captureEnabled = true;
        s.options.captureFps = 12;
        s.options.fullscreenScreen = QStringLiteral("DP-2");
        s.options.canvasSize = QSize(800, 600);
        s.sketch = QStringLiteral("function draw() { background(0); } // \"quoted\" \n");

        const auto json = s.toJson();
        QVERIFY(json.contains("\"format\":1"));
        auto loaded = SketchSettings::fromJson(json);
        QVERIFY2(loaded.has_value(), qPrintable(loaded.error_or(QString())));
        QCOMPARE(loaded->sketch, s.sketch);
        QCOMPARE(loaded->ports, s.ports);
        QVERIFY(loaded->options == s.options);

        // garbage and future formats are rejected
        QVERIFY(!SketchSettings::fromJson("this is not json").has_value());
        QVERIFY(!SketchSettings::fromJson("[1,2,3]").has_value());
        QVERIFY(!SketchSettings::fromJson("{\"format\": 99}").has_value());
        // an empty object yields defaults without ports
        auto empty = SketchSettings::fromJson("{}");
        QVERIFY(empty.has_value());
        QVERIFY(empty->ports.isEmpty());
        QCOMPARE(empty->options.captureFps, 30);
    }

    void portValidation()
    {
        QVariantList list;
        list << QVariantMap{
            {"id",        "frames-in"},
            {"title",     "Frames"   },
            {"type",      "Frame"    },
            {"direction", "in"       }
        };
        list << QVariantMap{
            {"id",        "events"  },
            {"title",     ""        },
            {"type",      "TableRow"},
            {"direction", "out"     }
        };
        auto ports = SketchSettings::portsFromVariant(list);
        QVERIFY2(ports.has_value(), qPrintable(ports.error_or(QString())));
        QCOMPARE(ports->size(), 2);
        QCOMPARE(ports->at(0).typeId, BaseDataType::Frame);
        QVERIFY(ports->at(0).isInput);
        QCOMPARE(ports->at(1).title, QStringLiteral("events")); // title defaults to id
        QVERIFY(!ports->at(1).isInput);

        // round trip through the variant representation
        const auto var = SketchSettings::portsToVariant(*ports);
        QCOMPARE(var.size(), 2);
        QCOMPARE(var.at(0).toMap().value("type").toString(), QStringLiteral("Frame"));
        QCOMPARE(var.at(1).toMap().value("direction").toString(), QStringLiteral("out"));

        // LineCommand is not an input type
        list[0] = QVariantMap{
            {"id",        "x"          },
            {"type",      "LineCommand"},
            {"direction", "in"         }
        };
        QVERIFY(!SketchSettings::portsFromVariant(list).has_value());
        // LineReading is not an output type
        list[0] = QVariantMap{
            {"id",        "x"          },
            {"type",      "LineReading"},
            {"direction", "out"        }
        };
        QVERIFY(!SketchSettings::portsFromVariant(list).has_value());
        // unknown type / direction
        list[0] = QVariantMap{
            {"id",        "x"       },
            {"type",      "Nonsense"},
            {"direction", "in"      }
        };
        QVERIFY(!SketchSettings::portsFromVariant(list).has_value());
        list[0] = QVariantMap{
            {"id",        "x"       },
            {"type",      "Frame"   },
            {"direction", "sideways"}
        };
        QVERIFY(!SketchSettings::portsFromVariant(list).has_value());
        // duplicate ID
        list[0] = QVariantMap{
            {"id",        "events"},
            {"type",      "Frame" },
            {"direction", "in"    }
        };
        QVERIFY(!SketchSettings::portsFromVariant(list).has_value());
        // malformed ID
        list[0] = QVariantMap{
            {"id",        "1 bad id"},
            {"type",      "Frame"   },
            {"direction", "in"      }
        };
        QVERIFY(!SketchSettings::portsFromVariant(list).has_value());

        QVERIFY(SketchSettings::allowedInputTypeNames().contains(QStringLiteral("SignalBlockF32")));
        QVERIFY(!SketchSettings::allowedOutputTypeNames().contains(QStringLiteral("SignalBlockF32")));
    }

    void optionsFromVariantClamps()
    {
        SketchOptions base;
        QVariantMap m;
        m.insert("capture_fps", 5000);
        m.insert("frame_in_max_fps", 0);
        m.insert("canvas_size", QVariantList{-1, 10});
        m.insert("capture_port", "  video ");
        const auto o = SketchSettings::optionsFromVariant(m, base);
        QCOMPARE(o.captureFps, 120);
        QCOMPARE(o.frameInMaxFps, 1);
        QCOMPARE(o.canvasSize, base.canvasSize); // invalid size ignored
        QCOMPARE(o.capturePort, QStringLiteral("video"));
        QCOMPARE(o.autoRefresh, base.autoRefresh); // untouched keys keep their value
    }

    void sketchFilesDirStaysInProject()
    {
        const SketchOptions base;
        const auto withDir = [&](const QString &dir) {
            return SketchSettings::optionsFromVariant(
                       {
                           {QStringLiteral("files_dir"), dir}
            },
                       base)
                .filesDir;
        };
        QCOMPARE(withDir(QStringLiteral(" media/stage1 ")), QStringLiteral("media/stage1"));
        QCOMPARE(withDir(QStringLiteral("a/../b")), QStringLiteral("b"));
        QCOMPARE(withDir(QStringLiteral("../elsewhere")), base.filesDir);
        QCOMPARE(withDir(QStringLiteral("a/../..")), base.filesDir);
        QCOMPARE(withDir(QStringLiteral("/etc")), base.filesDir);
        QCOMPARE(withDir(QString()), base.filesDir);
        QCOMPARE(withDir(QStringLiteral(".")), base.filesDir);
        QCOMPARE(withDir(QStringLiteral("a/..")), base.filesDir);
    }

    void mediaAccessIsKeptPerProject()
    {
        // don't touch the settings of the user running the test
        QTemporaryDir configDir;
        QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, configDir.path());
        QCoreApplication::setOrganizationName(QStringLiteral("Syntalos"));
        QCoreApplication::setApplicationName(QStringLiteral("test-p5sketch"));

        const auto project = QStringLiteral("/data/projects/My Maze");
        QCOMPARE(savedMediaAccess(project), MediaAccess::ASK);

        saveMediaAccess(project, MediaAccess::ALLOWED);
        QCOMPARE(savedMediaAccess(project), MediaAccess::ALLOWED);
        QCOMPARE(savedMediaAccess(project + QStringLiteral("/")), MediaAccess::ALLOWED);
        QCOMPARE(savedMediaAccess(QStringLiteral("/data/projects")), MediaAccess::ASK);
        QCOMPARE(savedMediaAccess(QStringLiteral("/data/projects/My Maze 2")), MediaAccess::ASK);

        saveMediaAccess(project, MediaAccess::DENIED);
        QCOMPARE(savedMediaAccess(project), MediaAccess::DENIED);
        saveMediaAccess(project, MediaAccess::ASK);
        QCOMPARE(savedMediaAccess(project), MediaAccess::ASK);
    }

    void metadataForSketchKeepsNames()
    {
        MetaStringMap metadata;
        metadata["table_header"] = MetaArray{std::string("Time"), std::string("Value")};
        metadata["sample_rate"] = 30000.0;
        metadata["size"] = MetaSize(640, 480);
        metadata["channels"] = 16;

        const auto map = metadataForSketch(metadata);
        QCOMPARE(map.value("table_header").toStringList(), (QStringList{"Time", "Value"}));
        QCOMPARE(map.value("sample_rate").toDouble(), 30000.0);
        QCOMPARE(map.value("size").toMap().value("width").toInt(), 640);
        QCOMPARE(map.value("size").toMap().value("height").toInt(), 480);
        QCOMPARE(map.value("channels").toLongLong(), 16);
    }

    void dataForSketch()
    {
        TableRow row;
        row.append("12.5");
        row.append("left");
        row.append("");
        SignalThinning thinning;
        auto data = toSketchData(row, thinning);
        QVERIFY(data.has_value());
        QCOMPARE(data->value.toList(), (QVariantList{12.5, QStringLiteral("left"), QString()}));

        // Qt parses "nan" and "inf" as numbers, but JavaScript would get them as null
        TableRow oddRow;
        oddRow.append("nan");
        oddRow.append("-inf");
        oddRow.append("1e3");
        QCOMPARE(
            toSketchData(oddRow, thinning)->value.toList(),
            (QVariantList{QStringLiteral("nan"), QStringLiteral("-inf"), 1000.0}));

        ControlCommand cmd(ControlCommandKind::PAUSE);
        cmd.setDuration(250);
        data = toSketchData(cmd, thinning);
        QVERIFY(data.has_value());
        QCOMPARE(data->value.toMap().value("kind").toString(), QStringLiteral("pause"));
        QCOMPARE(data->value.toMap().value("durationMsec").toInt(), 250);

        // timestamps are passed on as they are, without a known sample rate big blocks are thinned out
        SignalBlockF32 block(10000, 2);
        for (int i = 0; i < 10000; i++)
            block.timestamps[i] = static_cast<uint64_t>(i) * 500;
        data = toSketchData(block, thinning);
        QVERIFY(data.has_value());
        QCOMPARE(data->stride, 6);
        const auto signal = data->value.toMap();
        QCOMPARE(signal.value("cols").toInt(), 2);
        QCOMPARE(signal.value("rows").toInt(), 1667);
        QCOMPARE(signal.value("length").toInt(), 1667);
        QCOMPARE(signal.value("data").toList().size(), 1667);
        QCOMPARE(signal.value("timestamps").toList().at(1).toDouble(), 3000.0);

        // with a sample rate, the values per second are limited, and the samples stay evenly spaced across blocks
        SignalThinning fast{.sampleRate = 200000};
        SignalBlockF32 small(10, 2);
        for (int i = 0; i < 10; i++)
            small.timestamps[i] = static_cast<uint64_t>(i);
        data = toSketchData(small, fast);
        QCOMPARE(data->stride, 4);
        QCOMPARE(data->value.toMap().value("timestamps").toList(), (QVariantList{0.0, 4.0, 8.0}));
        data = toSketchData(small, fast);
        QCOMPARE(data->value.toMap().value("timestamps").toList(), (QVariantList{2.0, 6.0}));

        // blocks shorter than the stride are thinned just the same, and the ones without a kept sample are left out
        SignalThinning probe{.sampleRate = 30000, .stride = 0};
        SignalBlockI16 single(1, 384);
        int kept = 0;
        int emptyBlocks = 0;
        for (int i = 0; i < 30000; i++) {
            data = toSketchData(single, probe);
            QVERIFY(data.has_value());
            if (data->value.isNull())
                emptyBlocks++;
            else
                kept += data->value.toMap().value("rows").toInt();
        }
        QCOMPARE(probe.stride, 116);
        QCOMPARE(kept, 259);
        QCOMPARE(emptyBlocks, 30000 - 259);

        // a slow signal is passed on completely
        SignalThinning slow{.sampleRate = 1000};
        data = toSketchData(block, slow);
        QCOMPARE(data->stride, 1);
        QCOMPARE(data->value.toMap().value("rows").toInt(), 10000);

        LineReading reading;
        reading.time = microseconds_t(1234567);
        data = toSketchData(reading, thinning);
        QVERIFY(data.has_value());
        QCOMPARE(data->value.toMap().value("timeUsec").toLongLong(), 1234567);

        // frames have their own transport
        Frame frame;
        QVERIFY(!toSketchData(frame, thinning).has_value());
    }

    void dataFromSketch()
    {
        auto row = tableRowFromSketch(QVariantList{1, QStringLiteral("a"), 2.5});
        QVERIFY(row.has_value());
        QCOMPARE(row->data, (std::vector<std::string>{"1", "a", "2.5"}));
        QCOMPARE(tableRowFromSketch(42)->data, std::vector<std::string>{"42"});
        QVERIFY(!tableRowFromSketch(
                     QVariantMap{
                         {"a", 1}
        })
                     .has_value());
        QVERIFY(!tableRowFromSketch(QVariant()).has_value());
        // cells that would silently end up empty
        QVERIFY(!tableRowFromSketch(
                     QVariantList{
                         1,
                         QVariantList{2, 3}
        })
                     .has_value());
        QVERIFY(!tableRowFromSketch(QVariantList{1, QVariantMap{{"x", 2}}}).has_value());
        QVERIFY(!tableRowFromSketch(QVariantList{1, QVariant()}).has_value());

        auto control = controlCommandFromSketch(QStringLiteral("start"));
        QVERIFY(control.has_value());
        QCOMPARE(control->kind, ControlCommandKind::START);
        control = controlCommandFromSketch(
            QVariantMap{
                {"kind",         "custom"},
                {"command",      "feed"  },
                {"durationMsec", 80      }
        });
        QVERIFY(control.has_value());
        QCOMPARE(control->kind, ControlCommandKind::CUSTOM);
        QCOMPARE(control->command, std::string("feed"));
        QCOMPARE(control->duration.count(), 80);
        QVERIFY(!controlCommandFromSketch(QStringLiteral("strat")).has_value());
        QVERIFY(!controlCommandFromSketch(QVariantMap{}).has_value());
        QVERIFY(!controlCommandFromSketch(7).has_value());
        QVERIFY(!controlCommandFromSketch(
                     QVariantMap{
                         {"kind",         "start"},
                         {"durationMsec", -5     }
        })
                     .has_value());

        const auto line = lineCommandFromSketch(
            QVariantMap{
                {"kind",         "writeDigitalPulse"},
                {"lineId",       4                  },
                {"value",        1                  },
                {"durationUsec", 2500               }
        });
        QVERIFY(line.has_value());
        QCOMPARE(line->kind, LineCommandKind::WRITE_DIGITAL_PULSE);
        QCOMPARE(line->lineId, 4);
        QCOMPARE(line->duration.count(), 2500);
        QVERIFY(!lineCommandFromSketch(
                     QVariantMap{
                         {"kind", "write_digital"}
        })
                     .has_value());
        QVERIFY(!lineCommandFromSketch(QStringLiteral("writeDigital")).has_value());

        // commands go to hardware, a wrong number must not turn into another one
        const auto writeDigital = [](const QVariantMap &fields) {
            QVariantMap map = fields;
            map.insert(QStringLiteral("kind"), QStringLiteral("writeDigital"));
            return lineCommandFromSketch(map);
        };
        QVERIFY(writeDigital({
                                 {"lineId", 3}
        })
                    .has_value());
        QVERIFY(!writeDigital({
                                  {"line", 3}
        })
                     .has_value());
        QVERIFY(!writeDigital({
                                  {"lineId", 70000}
        })
                     .has_value());
        QVERIFY(!writeDigital({
                                  {"lineId", 3 },
                                  {"value",  -1}
        })
                     .has_value());
        QVERIFY(!writeDigital({
                                  {"lineId", 3  },
                                  {"value",  1.5}
        })
                     .has_value());
        QVERIFY(!writeDigital({
                                  {"lineId", QStringLiteral("3")}
        })
                     .has_value());
        QVERIFY(!writeDigital({
                                  {"lineId",       3  },
                                  {"durationUsec", -10}
        })
                     .has_value());

        // a digital line is often set from a condition, but a line ID must be a number
        const QVariantMap pressed{
            {"lineId", 3   },
            {"value",  true}
        };
        QCOMPARE(writeDigital(pressed)->value, 1u);
        const QVariantMap released{
            {"lineId", 3    },
            {"value",  false}
        };
        QCOMPARE(writeDigital(released)->value, 0u);
        const QVariantMap boolLine{
            {"lineId", true}
        };
        QVERIFY(!writeDigital(boolLine).has_value());

        // a sketch can't fill the payload of a custom command
        const QVariantMap custom{
            {"kind",   "custom"},
            {"lineId", 3       }
        };
        QVERIFY(!lineCommandFromSketch(custom).has_value());

        // an hour-long pulse
        const QVariantMap longPulse{
            {"lineId",       3     },
            {"durationUsec", 3600e6}
        };
        QCOMPARE(writeDigital(longPulse)->duration.count(), 3600000000LL);
    }
};

QTEST_MAIN(TestP5Sketch)
#include "test-p5sketch.moc"
