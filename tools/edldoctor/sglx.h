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

#include "externaldata.h"

namespace EdlDoctor
{

/**
 * Data that SpikeGLX recorded while the "SpikeGLX Remote" module controlled it.
 *
 * Every gate of a run is a directory named `<run>_g<N>`. The module sends the ID of the
 * collection and the name of its dataset to SpikeGLX, which stores them in its .meta
 * files as `rmt_sy_collection_id` and `rmt_sy_dataset_name`.
 */
class SglxSource : public ExternalSource
{
public:
    QString id() const override;
    QString name() const override;
    std::expected<std::optional<ExternalData>, QString> readDataDir(const QString &dir) const override;
    bool isModuleDataset(const Syntalos::EDLDataset &dset) const override;
    QString recordingName(const Syntalos::EDLDataset &dset) const override;
    QString groupNameFor(const QString &datasetName) const override;
    QString nameInGroupFor(const QString &datasetName) const override;
    QString dataDatasetNameFor(const QString &datasetName) const override;
    Syntalos::MetaStringMap dataAttributes(
        const ExternalLink &link,
        const QList<ExternalData> &data,
        const QString &moduleDatasetDir) const override;
};

} // namespace EdlDoctor
