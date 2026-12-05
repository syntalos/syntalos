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

#include "dataconvert.h"

#include <algorithm>
#include <cmath>
#include <span>

using namespace Syntalos;
using namespace Qt::StringLiterals;

namespace Syntalos::P5
{

template<typename Kind>
using KindName = std::pair<Kind, QLatin1StringView>;

// the names sketches use for the command kinds
static constexpr KindName<ControlCommandKind> CONTROL_KIND_NAMES[] = {
    {ControlCommandKind::START,  "start"_L1 },
    {ControlCommandKind::PAUSE,  "pause"_L1 },
    {ControlCommandKind::STOP,   "stop"_L1  },
    {ControlCommandKind::STEP,   "step"_L1  },
    {ControlCommandKind::CUSTOM, "custom"_L1},
};

static constexpr KindName<LineCommandKind> LINE_KIND_NAMES[] = {
    {LineCommandKind::SET_MODE,            "setMode"_L1          },
    {LineCommandKind::WRITE_DIGITAL,       "writeDigital"_L1     },
    {LineCommandKind::WRITE_ANALOG,        "writeAnalog"_L1      },
    {LineCommandKind::WRITE_DIGITAL_PULSE, "writeDigitalPulse"_L1},
    {LineCommandKind::WRITE_ANALOG_PULSE,  "writeAnalogPulse"_L1 },
    {LineCommandKind::CUSTOM,              "custom"_L1           },
};

static QString controlKindName(ControlCommandKind kind)
{
    const auto it = std::ranges::find(CONTROL_KIND_NAMES, kind, &KindName<ControlCommandKind>::first);
    return it != std::end(CONTROL_KIND_NAMES) ? QString(it->second) : QStringLiteral("unknown");
}

template<typename Kind>
static std::expected<Kind, QString> kindFromName(std::span<const KindName<Kind>> names, const QString &name)
{
    const auto it = std::ranges::find(names, name, &KindName<Kind>::second);
    if (it != names.end())
        return it->first;

    QStringList known;
    for (const auto &entry : names)
        known << entry.second;
    return std::unexpected(QStringLiteral("unknown kind '%1' (known: %2)").arg(name, known.join(QStringLiteral(", "))));
}

static QVariant fromTableRow(const TableRow &row)
{
    QVariantList cells;
    cells.reserve(static_cast<qsizetype>(row.data.size()));
    for (const auto &cell : row.data) {
        const auto text = QString::fromStdString(cell);
        // "nan" and "inf" parse as numbers too, but JavaScript would receive them as null
        bool isNumber = false;
        const double number = text.toDouble(&isNumber);
        cells << (isNumber && std::isfinite(number) ? QVariant(number) : QVariant(text));
    }
    return cells;
}

static QVariant fromLineReading(const LineReading &reading)
{
    return QVariantMap{
        {QStringLiteral("lineId"),   reading.lineId                           },
        {QStringLiteral("value"),    reading.value                            },
        {QStringLiteral("timeUsec"), static_cast<qint64>(reading.time.count())},
    };
}

static QVariant fromControlCommand(const ControlCommand &cmd)
{
    return QVariantMap{
        {QStringLiteral("kind"),         controlKindName(cmd.kind)                },
        {QStringLiteral("command"),      QString::fromStdString(cmd.command)      },
        {QStringLiteral("durationMsec"), static_cast<qint64>(cmd.duration.count())},
    };
}

template<typename Block>
static SketchData fromSignalBlock(const Block &block)
{
    // a sketch only draws at the refresh rate of the screen, more samples per block
    // would just cost time to convert
    constexpr int MAX_SAMPLES = 4096;

    const auto rows = static_cast<int>(block.data.rows());
    const auto cols = static_cast<int>(block.data.cols());
    const int stride = std::max((rows + MAX_SAMPLES - 1) / MAX_SAMPLES, 1);

    QVariantList timestamps;
    QVariantList samples;
    for (int r = 0; r < rows; r += stride) {
        if (r < static_cast<int>(block.timestamps.size()))
            timestamps << static_cast<double>(block.timestamps[r]);
        QVariantList sample;
        sample.reserve(cols);
        for (int c = 0; c < cols; ++c)
            sample << static_cast<double>(block.data(r, c));
        samples << QVariant(sample);
    }

    return SketchData{
        QVariantMap{
                    {QStringLiteral("timestamps"), timestamps},
                    {QStringLiteral("data"), samples},
                    {QStringLiteral("length"), samples.size()},
                    {QStringLiteral("rows"), samples.size()},
                    {QStringLiteral("cols"), cols},
                    {QStringLiteral("stride"), stride},
                    },
        stride
    };
}

static QVariant fromMetaValue(const MetaValue &value)
{
    return std::visit(
        [](const auto &v) -> QVariant {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::nullptr_t>) {
                return {};
            } else if constexpr (std::is_same_v<T, std::string>) {
                return QString::fromStdString(v);
            } else if constexpr (std::is_same_v<T, int64_t>) {
                return static_cast<qint64>(v);
            } else if constexpr (std::is_same_v<T, MetaSize>) {
                return QVariantMap{
                    {QStringLiteral("width"),  v.width },
                    {QStringLiteral("height"), v.height},
                };
            } else if constexpr (std::is_same_v<T, MetaArray>) {
                QVariantList list;
                for (const auto &item : v)
                    list << fromMetaValue(item);
                return list;
            } else if constexpr (std::is_same_v<T, MetaStringMap>) {
                return metadataForSketch(v);
            } else {
                return v;
            }
        },
        static_cast<const MetaValue::Base &>(value));
}

QVariantMap metadataForSketch(const MetaStringMap &metadata)
{
    QVariantMap map;
    for (const auto &[key, value] : metadata)
        map.insert(QString::fromStdString(key), fromMetaValue(value));
    return map;
}

std::optional<SketchData> toSketchData(BaseDataType &data)
{
    switch (data.typeId()) {
    case BaseDataType::TableRow:
        return SketchData{fromTableRow(static_cast<TableRow &>(data))};
    case BaseDataType::LineReading:
        return SketchData{fromLineReading(static_cast<LineReading &>(data))};
    case BaseDataType::ControlCommand:
        return SketchData{fromControlCommand(static_cast<ControlCommand &>(data))};
    default:
        break;
    }

    std::optional<SketchData> result;
    visitSignalBlock(data, [&](auto &block) {
        result = fromSignalBlock(block);
    });
    return result;
}

std::expected<TableRow, QString> tableRowFromSketch(const QVariant &value)
{
    if (value.isNull() || value.typeId() == QMetaType::QVariantMap)
        return std::unexpected(QStringLiteral("expected an array of values or a single value"));

    // a single value is a row with one column
    const auto cells = value.typeId() == QMetaType::QVariantList ? value.toList() : QVariantList{value};
    TableRow row;
    row.reserve(static_cast<int>(cells.size()));
    for (const auto &cell : cells)
        row.append(cell.toString().toStdString());
    return row;
}

std::expected<LineCommand, QString> lineCommandFromSketch(const QVariant &value)
{
    if (value.typeId() != QMetaType::QVariantMap)
        return std::unexpected(QStringLiteral("expected an object like {kind: 'writeDigital', lineId: 2, value: 1}"));
    const auto map = value.toMap();

    const auto kind = kindFromName<LineCommandKind>(LINE_KIND_NAMES, map.value(QStringLiteral("kind")).toString());
    if (!kind)
        return std::unexpected(kind.error());

    LineCommand cmd(
        *kind,
        static_cast<uint16_t>(map.value(QStringLiteral("lineId")).toUInt()),
        map.value(QStringLiteral("value")).toUInt());
    cmd.duration = microseconds_t(std::max(map.value(QStringLiteral("durationUsec")).toLongLong(), 0LL));
    cmd.flags = LineModeFlags(map.value(QStringLiteral("flags")).toUInt());
    return cmd;
}

std::expected<ControlCommand, QString> controlCommandFromSketch(const QVariant &value)
{
    // a plain string is short for {kind: <string>}
    QVariantMap map;
    if (value.typeId() == QMetaType::QString)
        map.insert(QStringLiteral("kind"), value);
    else if (value.typeId() == QMetaType::QVariantMap)
        map = value.toMap();
    else
        return std::unexpected(QStringLiteral("expected a kind like 'start', or an object like {kind: 'start'}"));

    const auto kind = kindFromName<ControlCommandKind>(
        CONTROL_KIND_NAMES,
        map.value(QStringLiteral("kind")).toString());
    if (!kind)
        return std::unexpected(kind.error());

    ControlCommand cmd(*kind);
    cmd.command = map.value(QStringLiteral("command")).toString().toStdString();
    cmd.setDuration(static_cast<ulong>(std::max(map.value(QStringLiteral("durationMsec")).toDouble(), 0.0)));
    return cmd;
}

} // namespace Syntalos::P5
