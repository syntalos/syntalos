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

#include "scanreport.h"

#include <QDir>
#include <QJsonArray>

#include "repair.h"

namespace EdlDoctor
{

namespace
{

QString matchToString(ExternalMatch match)
{
    switch (match) {
    case ExternalMatch::DatasetName:
        return QStringLiteral("dataset-name");
    case ExternalMatch::InPlace:
        return QStringLiteral("in-place");
    }
    return {};
}

} // namespace

QString scanResultToText(const ScanResult &scan)
{
    QStringList out;
    out.append(QStringLiteral("Scanned %1: %2 recording(s), %3 directories with external data")
                   .arg(scan.rootDir)
                   .arg(scan.collections.size())
                   .arg(scan.externalData.size()));
    for (const auto &c : scan.collections) {
        out.append(QString());
        out.append(QStringLiteral("%1 [%2]").arg(c.path, collectionStateToString(c.state)));
        if (c.state == CollectionState::Unreadable) {
            out.append(QStringLiteral("  Error: %1").arg(c.loadError));
            continue;
        }
        out.append(QStringLiteral("  ID: %1, subject: %2")
                       .arg(c.collectionId, c.subjectId.isEmpty() ? QStringLiteral("-") : c.subjectId));
        if (c.state == CollectionState::Unfinished) {
            if (const auto length = c.estimatedLengthMsec())
                out.append(QStringLiteral("  Recorded for about %1 s").arg(formatSeconds(*length)));
        }
        for (const auto &issue : c.issues)
            out.append(
                QStringLiteral("  - %1 (%2): %3")
                    .arg(QDir(c.path).relativeFilePath(issue.path), issueKindToString(issue.kind), issue.message));
        for (const auto &link : c.external) {
            out.append(QStringLiteral("  %1 dataset %2: %3")
                           .arg(
                               link.source->name(),
                               QDir(c.path).relativeFilePath(link.datasetPath),
                               link.integrated        ? QStringLiteral("data was added before")
                               : !link.data.isEmpty() ? QStringLiteral("data found")
                               : link.recordingName.isEmpty()
                                   ? QStringLiteral("no data found")
                                   : QStringLiteral("no data found for the recording '%1'").arg(link.recordingName)));
            for (const auto &m : link.data) {
                const auto &data = scan.externalData[m.dataIndex];
                out.append(QStringLiteral("    %1 (%2, %3, matched by %4)")
                               .arg(
                                   data.path,
                                   formatBytes(data.totalBytes),
                                   data.complete ? QStringLiteral("complete") : QStringLiteral("INCOMPLETE"),
                                   matchToString(m.match)));
            }
        }
        if (c.needsAction()) {
            out.append(QStringLiteral("  Default plan:"));
            for (const auto &line : describePlan(defaultPlan(c, scan), scan))
                out.append(QStringLiteral("    * %1").arg(line));
        }
    }

    const auto unmatched = scan.unmatchedData();
    if (!unmatched.isEmpty()) {
        out.append(QString());
        out.append(QStringLiteral("External data that belongs to no recording:"));
        for (const auto idx : unmatched)
            out.append(
                QStringLiteral("  %1 (%2)").arg(scan.externalData[idx].path, scan.externalData[idx].source->name()));
    }
    if (!scan.notes.isEmpty()) {
        out.append(QString());
        out.append(QStringLiteral("Notes:"));
        for (const auto &n : scan.notes)
            out.append(QStringLiteral("  %1").arg(n));
    }
    return out.join(QLatin1Char('\n'));
}

QJsonObject scanResultToJson(const ScanResult &scan)
{
    QJsonArray externalData;
    for (const auto &data : scan.externalData) {
        QJsonArray files;
        for (const auto &f : data.files)
            files.append(
                QJsonObject{
                    {QStringLiteral("path"),          f.path        },
                    {QStringLiteral("label"),         f.label       },
                    {QStringLiteral("size"),          f.size        },
                    {QStringLiteral("expected_size"), f.expectedSize},
            });
        QJsonArray auxFiles;
        for (const auto &aux : data.auxFiles)
            auxFiles.append(aux.path);
        externalData.append(
            QJsonObject{
                {QStringLiteral("source"),        data.source->id()},
                {QStringLiteral("dir"),           data.path        },
                {QStringLiteral("name"),          data.name        },
                {QStringLiteral("sequence"),      data.sequence    },
                {QStringLiteral("collection_id"), data.collectionId},
                {QStringLiteral("dataset_name"),  data.datasetName },
                {QStringLiteral("complete"),      data.complete    },
                {QStringLiteral("files"),         files            },
                {QStringLiteral("aux_files"),     auxFiles         },
        });
    }

    QJsonArray collections;
    for (const auto &c : scan.collections) {
        QJsonArray issues;
        for (const auto &i : c.issues)
            issues.append(
                QJsonObject{
                    {QStringLiteral("kind"),        issueKindToString(i.kind)},
                    {QStringLiteral("path"),        i.path                   },
                    {QStringLiteral("message"),     i.message                },
                    {QStringLiteral("unlist"),      i.unlist                 },
                    {QStringLiteral("report_only"), i.reportOnly()           },
            });
        QJsonArray links;
        for (const auto &l : c.external) {
            QJsonArray matched;
            for (const auto &m : l.data)
                matched.append(
                    QJsonObject{
                        {QStringLiteral("data_index"), m.dataIndex           },
                        {QStringLiteral("match"),      matchToString(m.match)},
                });
            links.append(
                QJsonObject{
                    {QStringLiteral("source"),         l.source->id() },
                    {QStringLiteral("dataset"),        l.datasetPath  },
                    {QStringLiteral("group"),          l.groupName    },
                    {QStringLiteral("name_in_group"),  l.nameInGroup  },
                    {QStringLiteral("integrated"),     l.integrated   },
                    {QStringLiteral("recording_name"), l.recordingName},
                    {QStringLiteral("matches"),        matched        },
            });
        }
        QJsonObject obj{
            {QStringLiteral("path"),           c.path                          },
            {QStringLiteral("state"),          collectionStateToString(c.state)},
            {QStringLiteral("collection_id"),  c.collectionId                  },
            {QStringLiteral("subject_id"),     c.subjectId                     },
            {QStringLiteral("issues"),         issues                          },
            {QStringLiteral("external_links"), links                           },
        };
        if (!c.loadError.isEmpty())
            obj.insert(QStringLiteral("error"), c.loadError);
        if (const auto length = c.estimatedLengthMsec())
            obj.insert(QStringLiteral("estimated_length_msec"), *length);
        if (c.needsAction())
            obj.insert(
                QStringLiteral("default_plan"),
                QJsonArray::fromStringList(describePlan(defaultPlan(c, scan), scan)));
        collections.append(obj);
    }

    QJsonArray unmatched;
    for (const auto idx : scan.unmatchedData())
        unmatched.append(idx);

    return QJsonObject{
        {QStringLiteral("root"),           scan.rootDir                          },
        {QStringLiteral("collections"),    collections                           },
        {QStringLiteral("external_data"),  externalData                          },
        {QStringLiteral("unmatched_data"), unmatched                             },
        {QStringLiteral("notes"),          QJsonArray::fromStringList(scan.notes)},
    };
}

} // namespace EdlDoctor
