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

#pragma once

#include <QVariant>
#include <expected>
#include <optional>
#include <syntalos-datactl>

namespace Syntalos::P5
{

/**
 * @brief A data item in the form a sketch receives it.
 */
struct SketchData {
    QVariant value; /// null for a signal block of which no sample was kept
    int stride{1};  /// only every n-th sample of a signal block was kept
};

/**
 * @brief How the signal of a port is thinned out for the sketch.
 *
 * A sketch only draws at the refresh rate of the screen, and every value costs time to
 * pass on. So only every n-th sample is kept, continuing across blocks, to stay within
 * a budget of values per second however many channels a signal has.
 */
struct SignalThinning {
    double sampleRate{0}; /// samples per second and channel, 0 if unknown
    int stride{0};        /// 0 until the first block tells us the number of channels
    int skip{0};          /// samples to leave out at the start of the next block
};

/**
 * @brief Convert an item from an input port into its JavaScript form.
 *
 * Table rows become arrays (cells that are numbers become numbers), line readings,
 * control commands and signal blocks become objects. Times keep the unit they have
 * in Syntalos. Frames are not handled here, they have their own transport.
 *
 * @param data The item to convert.
 * @param thinning How the signal of this port is thinned, updated with every signal block.
 * @return The converted item, or nothing if sketches can not receive this data type.
 */
std::optional<SketchData> toSketchData(BaseDataType &data, SignalThinning &thinning);

/**
 * @brief Convert the metadata of a port into its JavaScript form.
 *
 * Keys and values stay what they are in Syntalos, a size becomes {width, height}.
 */
QVariantMap metadataForSketch(const MetaStringMap &metadata);

// Convert a value passed to syntalos.send() to the data type of an output port.
// The error message is meant for the author of the sketch.
std::expected<TableRow, QString> tableRowFromSketch(const QVariant &value);
std::expected<LineCommand, QString> lineCommandFromSketch(const QVariant &value);
std::expected<ControlCommand, QString> controlCommandFromSketch(const QVariant &value);

} // namespace Syntalos::P5
