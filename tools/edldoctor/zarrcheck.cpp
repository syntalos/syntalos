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

#include "zarrcheck.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <bit>
#include <cstring>

namespace EdlDoctor
{

namespace
{

// size of a shard index entry: offset and length of a chunk, as 64-bit integers
constexpr qint64 INDEX_ENTRY_SIZE = 16;

struct IndexEntry {
    quint64 offset;
    quint64 length;
};

quint64 readU64LE(const char *data)
{
    quint64 v;
    std::memcpy(&v, data, sizeof(v));
    if constexpr (std::endian::native == std::endian::big)
        v = std::byteswap(v);
    return v;
}

void appendU64LE(QByteArray &buf, quint64 v)
{
    if constexpr (std::endian::native == std::endian::big)
        v = std::byteswap(v);
    buf.append(reinterpret_cast<const char *>(&v), sizeof(v));
}

/**
 * Check whether the last n entries of the shard form a valid index, i.e. its chunks are
 * not empty and follow each other without gaps from the start of the file, up to the
 * index itself.
 */
bool isValidIndex(const QByteArray &tail, qint64 fileSize, qint64 n)
{
    const auto tailStart = tail.size() - n * INDEX_ENTRY_SIZE;
    if (n <= 0 || tailStart < 0)
        return false;
    const auto entryAt = [&](qint64 i) {
        const auto data = tail.constData() + tailStart + i * INDEX_ENTRY_SIZE;
        return IndexEntry{readU64LE(data), readU64LE(data + 8)};
    };

    // check the first and last entry before walking the whole index
    const auto indexStart = static_cast<quint64>(fileSize - n * INDEX_ENTRY_SIZE);
    const auto last = entryAt(n - 1);
    if (entryAt(0).offset != 0 || last.offset > indexStart || last.length != indexStart - last.offset)
        return false;

    quint64 expectedOffset = 0;
    for (qint64 i = 0; i < n; ++i) {
        const auto entry = entryAt(i);
        if (entry.offset != expectedOffset || entry.length == 0)
            return false;
        expectedOffset += entry.length;
    }
    return expectedOffset == indexStart;
}

QList<IndexEntry> readIndex(const QString &shardFile, qint64 n)
{
    QList<IndexEntry> entries;
    QFile f(shardFile);
    if (n <= 0 || !f.open(QIODevice::ReadOnly) || !f.seek(f.size() - n * INDEX_ENTRY_SIZE))
        return entries;
    const auto data = f.read(n * INDEX_ENTRY_SIZE);
    for (qint64 i = 0; i < n && (i + 1) * INDEX_ENTRY_SIZE <= data.size(); ++i) {
        const auto entry = data.constData() + i * INDEX_ENTRY_SIZE;
        entries.append({readU64LE(entry), readU64LE(entry + 8)});
    }
    return entries;
}

std::expected<ZarrArrayState, QString> inspectArray(const QString &arrayDir)
{
    ZarrArrayState state;
    state.arrayDir = arrayDir;

    // find the shard file: c/0 for 1-D arrays, c/0/0 for 2-D arrays
    for (const auto &candidate : {QStringLiteral("c/0/0"), QStringLiteral("c/0")}) {
        const QFileInfo fi(QDir(arrayDir).filePath(candidate));
        if (fi.isFile()) {
            state.shardFile = fi.filePath();
            state.shardFileSize = fi.size();
            break;
        }
    }

    QFile metaFile(QDir(arrayDir).filePath(QStringLiteral("zarr.json")));
    if (metaFile.open(QIODevice::ReadOnly)) {
        QJsonParseError err;
        const auto doc = QJsonDocument::fromJson(metaFile.readAll(), &err);
        if (err.error != QJsonParseError::NoError)
            return std::unexpected(
                QStringLiteral("Unable to parse %1: %2").arg(metaFile.fileName(), err.errorString()));
        const auto meta = doc.object();
        if (meta.value(QStringLiteral("node_type")).toString() != QStringLiteral("array"))
            return std::unexpected(QStringLiteral("%1 does not describe an array.").arg(metaFile.fileName()));

        const auto shape = meta.value(QStringLiteral("shape")).toArray();
        const auto outer = meta.value(QStringLiteral("chunk_grid"))
                               .toObject()
                               .value(QStringLiteral("configuration"))
                               .toObject()
                               .value(QStringLiteral("chunk_shape"))
                               .toArray();
        const auto codec = meta.value(QStringLiteral("codecs")).toArray().first().toObject();
        if (codec.value(QStringLiteral("name")).toString() != QStringLiteral("sharding_indexed"))
            return std::unexpected(QStringLiteral("%1 is not a sharded array.").arg(arrayDir));
        const auto codecCfg = codec.value(QStringLiteral("configuration")).toObject();
        if (codecCfg.value(QStringLiteral("index_location")).toString(QStringLiteral("end")) != QStringLiteral("end"))
            return std::unexpected(QStringLiteral("The shard index of %1 is not at its end.").arg(arrayDir));
        const auto inner = codecCfg.value(QStringLiteral("chunk_shape")).toArray();
        if (shape.isEmpty() || outer.isEmpty() || inner.isEmpty())
            return std::unexpected(QStringLiteral("%1 is missing shape information.").arg(metaFile.fileName()));

        state.hasMetadata = true;
        state.metaRows = shape.first().toInteger();
        state.innerRows = inner.first().toInteger();
        if (state.innerRows <= 0)
            return std::unexpected(QStringLiteral("%1 has an invalid chunk size.").arg(metaFile.fileName()));
        state.metaChunks = outer.first().toInteger() / state.innerRows;
    }

    // find the index at the end of the shard
    if (state.shardFile.isEmpty() || state.shardFileSize == 0) {
        state.shardChunks = 0;
        return state;
    }
    QFile shard(state.shardFile);
    if (!shard.open(QIODevice::ReadOnly))
        return std::unexpected(QStringLiteral("Unable to open %1: %2").arg(state.shardFile, shard.errorString()));
    const auto maxEntries = std::min<qint64>(state.shardFileSize / INDEX_ENTRY_SIZE, 1000000);
    shard.seek(state.shardFileSize - maxEntries * INDEX_ENTRY_SIZE);
    const auto tail = shard.read(maxEntries * INDEX_ENTRY_SIZE);

    // try the chunk count from zarr.json first, then every other possible count
    if (state.hasMetadata && isValidIndex(tail, state.shardFileSize, state.metaChunks)) {
        state.shardChunks = state.metaChunks;
        return state;
    }
    for (qint64 n = 1; n <= maxEntries; ++n) {
        if (isValidIndex(tail, state.shardFileSize, n)) {
            state.shardChunks = n;
            break;
        }
    }
    return state;
}

} // namespace

std::expected<QList<ZarrArrayState>, QString> inspectZarrStore(const QString &storeDir)
{
    QList<ZarrArrayState> arrays;
    const auto entries = QDir(storeDir).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const auto &entry : entries) {
        // an array is a directory with a zarr.json, or at least with chunk data
        if (!QFileInfo::exists(QDir(entry.filePath()).filePath(QStringLiteral("zarr.json")))
            && !QFileInfo(QDir(entry.filePath()).filePath(QStringLiteral("c"))).isDir())
            continue;
        auto state = inspectArray(entry.filePath());
        if (!state)
            return std::unexpected(state.error());
        arrays.append(*state);
    }
    return arrays;
}

qint64 zarrStoreCommonChunks(const QList<ZarrArrayState> &arrays)
{
    qint64 chunks = -1;
    for (const auto &a : arrays) {
        if (a.shardChunks < 0)
            continue;
        chunks = chunks < 0 ? a.shardChunks : std::min(chunks, a.shardChunks);
    }
    return chunks;
}

qint64 zarrShardCutOffset(const ZarrArrayState &array, qint64 chunks)
{
    if (array.shardChunks <= chunks)
        return -1;
    if (chunks <= 0)
        return 0;
    const auto index = readIndex(array.shardFile, array.shardChunks);
    if (index.size() < chunks)
        return -1;
    return static_cast<qint64>(index[chunks - 1].offset + index[chunks - 1].length);
}

std::expected<void, QString> zarrFixArray(const ZarrArrayState &array, qint64 chunks)
{
    if (!array.hasMetadata)
        return std::unexpected(QStringLiteral("%1 has no zarr.json, so it can not be repaired.").arg(array.arrayDir));
    if (array.shardChunks < 0)
        return std::unexpected(QStringLiteral("The shard index of %1 is unreadable.").arg(array.arrayDir));

    // drop index entries of chunks beyond the ones we keep
    if (array.shardChunks > chunks) {
        const auto index = readIndex(array.shardFile, array.shardChunks);
        const auto cutOffset = zarrShardCutOffset(array, chunks);
        if (cutOffset < 0 || index.size() < chunks)
            return std::unexpected(QStringLiteral("Unable to read the shard index of %1.").arg(array.arrayDir));

        QByteArray newIndex;
        for (qint64 i = 0; i < chunks; ++i) {
            appendU64LE(newIndex, index[i].offset);
            appendU64LE(newIndex, index[i].length);
        }
        QFile shard(array.shardFile);
        if (!shard.open(QIODevice::ReadWrite) || !shard.resize(cutOffset) || !shard.seek(cutOffset)
            || shard.write(newIndex) != newIndex.size() || !shard.flush())
            return std::unexpected(
                QStringLiteral("Unable to rewrite %1: %2").arg(array.shardFile, shard.errorString()));
    }

    // update the shape of the array & of its single shard
    const auto metaFname = QDir(array.arrayDir).filePath(QStringLiteral("zarr.json"));
    QFile metaFile(metaFname);
    if (!metaFile.open(QIODevice::ReadOnly))
        return std::unexpected(QStringLiteral("Unable to read %1: %2").arg(metaFname, metaFile.errorString()));
    auto meta = QJsonDocument::fromJson(metaFile.readAll()).object();
    metaFile.close();

    auto shape = meta.value(QStringLiteral("shape")).toArray();
    shape[0] = chunks * array.innerRows;
    meta[QStringLiteral("shape")] = shape;

    auto chunkGrid = meta.value(QStringLiteral("chunk_grid")).toObject();
    auto gridCfg = chunkGrid.value(QStringLiteral("configuration")).toObject();
    auto outer = gridCfg.value(QStringLiteral("chunk_shape")).toArray();
    outer[0] = std::max<qint64>(chunks, 1) * array.innerRows;
    gridCfg[QStringLiteral("chunk_shape")] = outer;
    chunkGrid[QStringLiteral("configuration")] = gridCfg;
    meta[QStringLiteral("chunk_grid")] = chunkGrid;

    QSaveFile out(metaFname);
    if (!out.open(QIODevice::WriteOnly))
        return std::unexpected(QStringLiteral("Unable to write %1: %2").arg(metaFname, out.errorString()));
    out.write(QJsonDocument(meta).toJson());
    if (!out.commit())
        return std::unexpected(QStringLiteral("Unable to write %1: %2").arg(metaFname, out.errorString()));
    return {};
}

} // namespace EdlDoctor
