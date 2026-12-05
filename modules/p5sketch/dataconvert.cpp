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

static bool isNumber(const QVariant &value)
{
    switch (value.typeId()) {
    case QMetaType::Int:
    case QMetaType::UInt:
    case QMetaType::LongLong:
    case QMetaType::ULongLong:
    case QMetaType::Double:
        return true;
    default:
        return false;
    }
}

/**
 * Read a whole number from 0 to @p max from a command object. A command goes to hardware,
 * so a missing or wrong number is an error, it must not quietly become something else.
 */
static std::expected<quint64, QString> commandNumber(
    const QVariantMap &map,
    const QString &key,
    quint64 max,
    bool required = false)
{
    const auto value = map.value(key);
    if (!value.isValid() || value.isNull()) {
        if (required)
            return std::unexpected(QStringLiteral("'%1' is missing").arg(key));
        return 0;
    }

    const auto number = value.toDouble();
    if (!isNumber(value) || number < 0 || number > static_cast<double>(max) || std::trunc(number) != number)
        return std::unexpected(QStringLiteral("'%1' has to be a whole number from 0 to %2").arg(key).arg(max));
    return static_cast<quint64>(number);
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
static SketchData fromSignalBlock(const Block &block, SignalThinning &thinning)
{
    constexpr double MAX_VALUES_PER_SEC = 100'000;
    // if we don't know the sample rate, assume blocks to arrive about this often
    constexpr double BLOCKS_PER_SEC = 30;

    const auto rows = static_cast<int>(block.data.rows());
    const auto cols = static_cast<int>(block.data.cols());
    if (thinning.stride == 0 && thinning.sampleRate > 0)
        thinning.stride = std::max(static_cast<int>(std::ceil(thinning.sampleRate * cols / MAX_VALUES_PER_SEC)), 1);
    const int stride = thinning.stride > 0
                           ? thinning.stride
                           : std::max(
                                 static_cast<int>(std::ceil(rows * cols * BLOCKS_PER_SEC / MAX_VALUES_PER_SEC)),
                                 1);

    QVariantList timestamps;
    QVariantList samples;
    // a block that is shorter than the gap to the next sample is left out completely
    int r = thinning.skip;
    for (; r < rows; r += stride) {
        if (r < static_cast<int>(block.timestamps.size()))
            timestamps << static_cast<double>(block.timestamps[r]);
        QVariantList sample;
        sample.reserve(cols);
        for (int c = 0; c < cols; ++c)
            sample << static_cast<double>(block.data(r, c));
        samples << QVariant(sample);
    }
    thinning.skip = r - rows;
    if (samples.isEmpty())
        return SketchData{{}, stride};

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

std::optional<SketchData> toSketchData(BaseDataType &data, SignalThinning &thinning)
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
        result = fromSignalBlock(block, thinning);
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
    for (qsizetype i = 0; i < cells.size(); i++) {
        const auto &cell = cells[i];
        // these would end up as empty cells, which nobody notices before looking at the data
        if (cell.isNull() || cell.typeId() == QMetaType::QVariantList || cell.typeId() == QMetaType::QVariantMap)
            return std::unexpected(
                QStringLiteral("cell %1 is empty, an object or an array; it has to be a number, text or boolean")
                    .arg(i + 1));
        row.append(cell.toString().toStdString());
    }
    return row;
}

std::expected<LineCommand, QString> lineCommandFromSketch(const QVariant &value)
{
    if (value.typeId() != QMetaType::QVariantMap)
        return std::unexpected(QStringLiteral("expected an object like {kind: 'writeDigital', lineId: 2, value: 1}"));
    auto map = value.toMap();

    const auto kind = kindFromName<LineCommandKind>(LINE_KIND_NAMES, map.value(QStringLiteral("kind")).toString());
    if (!kind)
        return std::unexpected(kind.error());

    const auto lineId = commandNumber(map, QStringLiteral("lineId"), UINT16_MAX, true);
    // a digital line is often set from a condition, like {value: mouseIsPressed}
    const auto rawValue = map.value(QStringLiteral("value"));
    if (rawValue.typeId() == QMetaType::Bool)
        map.insert(QStringLiteral("value"), rawValue.toBool() ? 1 : 0);

    // the longest duration a JavaScript number holds exactly
    constexpr quint64 MAX_DURATION_USEC = (1ULL << 53) - 1;

    const auto lineValue = commandNumber(map, QStringLiteral("value"), UINT32_MAX);
    const auto duration = commandNumber(map, QStringLiteral("durationUsec"), MAX_DURATION_USEC);
    const auto flags = commandNumber(map, QStringLiteral("flags"), UINT32_MAX);
    for (const auto *field : {&lineId, &lineValue, &duration, &flags}) {
        if (!*field)
            return std::unexpected(field->error());
    }

    LineCommand cmd(*kind, static_cast<uint16_t>(*lineId), static_cast<uint32_t>(*lineValue));
    cmd.duration = microseconds_t(static_cast<int64_t>(*duration));
    cmd.flags = LineModeFlags(static_cast<uint32_t>(*flags));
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

    const auto duration = commandNumber(map, QStringLiteral("durationMsec"), INT32_MAX);
    if (!duration)
        return std::unexpected(duration.error());

    ControlCommand cmd(*kind);
    cmd.command = map.value(QStringLiteral("command")).toString().toStdString();
    cmd.setDuration(static_cast<ulong>(*duration));
    return cmd;
}

} // namespace Syntalos::P5
