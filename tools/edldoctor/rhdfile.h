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

#pragma once

#include <QString>
#include <expected>

namespace EdlDoctor
{

/**
 * Layout of an Intan RHD data file.
 */
struct RhdLayout {
    qint64 headerSize = 0;
    qint64 bytesPerBlock = 0;
    int samplesPerBlock = 0;
    double sampleRate = 0;
    qint64 completeBlocks = 0;
    qint64 danglingBytes = 0; /// bytes at the end of the file that are no complete data block
};

/**
 * Read the header of an Intan RHD file, to find out how its data is laid out.
 */
std::expected<RhdLayout, QString> readRhdLayout(const QString &fname);

} // namespace EdlDoctor
