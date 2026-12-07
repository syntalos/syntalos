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
#include <QStringList>
#include <expected>
#include <functional>
#include <optional>

#include "doctor.h"

namespace EdlDoctor
{

/**
 * Experiment information for a recording that is completed. It is taken from the
 * metadata Syntalos saved during the run, and may be changed by the user.
 */
struct RecoveryInput {
    QString subjectId;
    QString experimenter;
    QString userComment;
};

/**
 * External data to combine with the dataset of the module that controlled its recording.
 */
struct ExternalChoice {
    QString datasetPath;
    QList<int> dataIndices; /// indices into ScanResult::externalData
};

/**
 * Everything that is to be done to one collection.
 */
struct RepairPlan {
    QString collectionPath;
    bool recover = false; /// complete the unfinished recording
    RecoveryInput input;
    QList<ExternalChoice> external;
    bool copyExternal = false;    /// copy external data instead of moving it
    bool verifyChecksums = false; /// check the checksums of external data that is copied
};

/**
 * Create a plan with the default choices for a collection: Complete it if it is
 * unfinished, and add all complete external data that was found for it.
 */
RepairPlan defaultPlan(const CollectionReport &report, const ScanResult &scan);

/**
 * Human-readable list of the changes a plan makes.
 */
QStringList describePlan(const RepairPlan &plan, const ScanResult &scan);

using LogFn = std::function<void(const QString &message)>;

/**
 * Apply a plan. Returns the path of the report that was written into the collection,
 * if the plan repairs it. No report is written if the plan only merges external data.
 */
std::expected<std::optional<QString>, Error> executePlan(
    const RepairPlan &plan,
    const ScanResult &scan,
    const LogFn &log = {},
    const ProgressFn &progress = {});

} // namespace EdlDoctor
