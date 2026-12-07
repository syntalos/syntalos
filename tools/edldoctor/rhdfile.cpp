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

#include "rhdfile.h"

#include <QFile>
#include <QFileInfo>
#include <bit>
#include <concepts>
#include <cstring>
#include <map>

namespace EdlDoctor
{

namespace
{

constexpr quint32 RHD_MAGIC = 0xC6912702;

/**
 * Sequential little-endian reader for the RHD header.
 */
class HeaderReader
{
public:
    explicit HeaderReader(const QByteArray &data)
        : m_data(data)
    {
    }

    bool ok() const
    {
        return m_ok;
    }

    qint64 pos() const
    {
        return m_pos;
    }

    template<std::integral T>
    T read()
    {
        T value{};
        if (m_pos + static_cast<qint64>(sizeof(T)) > m_data.size()) {
            m_ok = false;
            return value;
        }
        std::memcpy(&value, m_data.constData() + m_pos, sizeof(T));
        if constexpr (std::endian::native == std::endian::big)
            value = std::byteswap(value);
        m_pos += sizeof(T);
        return value;
    }

    float readFloat()
    {
        return std::bit_cast<float>(read<quint32>());
    }

    // skip a QString as serialized by QDataStream: byte length, then UTF-16 data
    void skipString()
    {
        const auto len = read<quint32>();
        if (len == 0xFFFFFFFF || !m_ok)
            return;
        if (m_pos + len > m_data.size()) {
            m_ok = false;
            return;
        }
        m_pos += len;
    }

    void skip(qint64 n)
    {
        if (m_pos + n > m_data.size())
            m_ok = false;
        else
            m_pos += n;
    }

private:
    const QByteArray &m_data;
    qint64 m_pos = 0;
    bool m_ok = true;
};

} // namespace

std::expected<RhdLayout, QString> readRhdLayout(const QString &fname)
{
    QFile file(fname);
    if (!file.open(QIODevice::ReadOnly))
        return std::unexpected(QStringLiteral("Unable to open %1: %2").arg(fname, file.errorString()));

    // the header is usually a few kilobytes, but may grow with the number of channels
    const auto fileSize = file.size();
    const auto header = file.read(std::min<qint64>(fileSize, 16 * 1024 * 1024));
    HeaderReader r(header);

    if (r.read<quint32>() != RHD_MAGIC || !r.ok())
        return std::unexpected(QStringLiteral("%1 is no Intan RHD file.").arg(fname));
    const auto vMajor = r.read<qint16>();
    const auto vMinor = r.read<qint16>();
    const auto versionAtLeast = [&](int major, int minor) {
        return vMajor > major || (vMajor == major && vMinor >= minor);
    };

    RhdLayout layout;
    layout.sampleRate = r.readFloat();
    r.skip(2);     // DSP enabled
    r.skip(6 * 4); // actual & desired DSP cutoff and bandwidths
    r.skip(2);     // notch filter mode
    r.skip(2 * 4); // desired & actual impedance test frequency
    for (int i = 0; i < 3; ++i)
        r.skipString(); // notes

    int numTempSensors = 0;
    if (versionAtLeast(1, 1))
        numTempSensors = r.read<qint16>();
    if (versionAtLeast(1, 3))
        r.skip(2); // eval board mode
    if (versionAtLeast(2, 0))
        r.skipString(); // reference channel

    // count enabled channels per signal type
    std::map<int, int> channelsByType;
    const auto numGroups = r.read<qint16>();
    for (int g = 0; g < numGroups && r.ok(); ++g) {
        r.skipString(); // name
        r.skipString(); // prefix
        const auto groupEnabled = r.read<qint16>();
        const auto numChannels = r.read<qint16>();
        r.skip(2); // number of amplifier channels
        if (numChannels <= 0 || groupEnabled <= 0)
            continue;
        for (int c = 0; c < numChannels && r.ok(); ++c) {
            r.skipString(); // native name
            r.skipString(); // custom name
            r.skip(2 * 2);  // native & custom order
            const auto signalType = r.read<qint16>();
            const auto channelEnabled = r.read<qint16>();
            r.skip(2 * 6); // chip channel, board stream, trigger settings
            r.skip(2 * 4); // impedance magnitude & phase
            if (channelEnabled > 0)
                channelsByType[signalType]++;
        }
    }
    if (!r.ok())
        return std::unexpected(QStringLiteral("The header of %1 is incomplete.").arg(fname));

    const int n = vMajor == 1 ? 60 : 128;
    const auto count = [&](int type) {
        const auto it = channelsByType.find(type);
        return it == channelsByType.end() ? 0 : it->second;
    };
    qint64 bpb = n * 4;            // timestamps
    bpb += n * 2 * count(0);       // amplifier channels
    bpb += (n / 4) * 2 * count(1); // auxiliary inputs
    bpb += 2 * count(2);           // supply voltage
    bpb += n * 2 * count(3);       // board ADC
    if (count(4) > 0)
        bpb += n * 2; // digital inputs, as one word
    if (count(5) > 0)
        bpb += n * 2; // digital outputs, as one word
    if (numTempSensors > 0)
        bpb += 2 * numTempSensors;

    layout.headerSize = r.pos();
    layout.samplesPerBlock = n;
    layout.bytesPerBlock = bpb;
    const auto dataBytes = std::max<qint64>(0, fileSize - layout.headerSize);
    layout.completeBlocks = dataBytes / bpb;
    layout.danglingBytes = dataBytes % bpb;
    return layout;
}

} // namespace EdlDoctor
