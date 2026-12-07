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

#include <QList>
#include <QString>
#include <algorithm>
#include <expected>

namespace EdlDoctor
{

/**
 * State of one array of a sharded Zarr v3 store, as written by the Syntalos Zarr writer.
 */
struct ZarrArrayState {
    QString arrayDir;
    QString shardFile;
    bool hasMetadata = false;
    qint64 metaRows = 0;     /// length of the first dimension, according to zarr.json
    qint64 metaChunks = 0;   /// chunks in the shard, according to zarr.json
    qint64 innerRows = 0;    /// rows per chunk
    qint64 shardChunks = -1; /// chunks found in the shard index, -1 if the index is unreadable
    qint64 shardFileSize = 0;

    /**
     * True if zarr.json describes exactly the chunks that are in the shard index.
     */
    bool consistent() const
    {
        return hasMetadata && shardChunks >= 0 && metaChunks == std::max<qint64>(shardChunks, 1)
               && metaRows <= shardChunks * innerRows && metaRows > (shardChunks - 1) * innerRows;
    }
};

/**
 * Inspect all arrays of a Zarr store directory.
 */
std::expected<QList<ZarrArrayState>, QString> inspectZarrStore(const QString &storeDir);

/**
 * Smallest number of complete chunks that any array of a store has, which all of its
 * arrays are reduced to. Arrays that were written in lockstep may differ by one chunk after a crash.
 */
qint64 zarrStoreCommonChunks(const QList<ZarrArrayState> &arrays);

/**
 * Byte offset in the shard file from which data is dropped when the array is reduced
 * to the given number of chunks, or -1 if nothing is dropped.
 */
qint64 zarrShardCutOffset(const ZarrArrayState &array, qint64 chunks);

/**
 * Make an array describe exactly the given number of complete chunks: Drops index entries
 * beyond them from the shard, and writes zarr.json to match.
 */
std::expected<void, QString> zarrFixArray(const ZarrArrayState &array, qint64 chunks);

} // namespace EdlDoctor
