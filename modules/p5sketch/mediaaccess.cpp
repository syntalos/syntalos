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

#include "mediaaccess.h"

#include <QDir>
#include <QSettings>
#include <QUrl>
#include <algorithm>
#include <utility>

using namespace Syntalos::P5;
using namespace Qt::StringLiterals;

using MediaAccessName = std::pair<MediaAccess, QLatin1StringView>;
static constexpr MediaAccessName MEDIA_ACCESS_NAMES[] = {
    {MediaAccess::ASK,     "ask"_L1    },
    {MediaAccess::ALLOWED, "allowed"_L1},
    {MediaAccess::DENIED,  "denied"_L1 },
};

QString Syntalos::P5::mediaAccessName(MediaAccess access)
{
    const auto it = std::ranges::find(MEDIA_ACCESS_NAMES, access, &MediaAccessName::first);
    return it->second;
}

MediaAccess Syntalos::P5::mediaAccessFromName(const QString &name)
{
    const auto it = std::ranges::find(MEDIA_ACCESS_NAMES, name, &MediaAccessName::second);
    return it != std::end(MEDIA_ACCESS_NAMES) ? it->first : MediaAccess::ASK;
}

static QString settingsKey(const QString &projectDir)
{
    // encode the path, a slash would start a group in the settings file
    const auto dir = QDir(projectDir).absolutePath();
    return "MediaAccess/"_L1 + QString::fromLatin1(QUrl::toPercentEncoding(dir));
}

MediaAccess Syntalos::P5::savedMediaAccess(const QString &projectDir)
{
    return mediaAccessFromName(QSettings().value(settingsKey(projectDir)).toString());
}

void Syntalos::P5::saveMediaAccess(const QString &projectDir, MediaAccess access)
{
    QSettings settings;
    if (access == MediaAccess::ASK)
        settings.remove(settingsKey(projectDir));
    else
        settings.setValue(settingsKey(projectDir), mediaAccessName(access));
}
