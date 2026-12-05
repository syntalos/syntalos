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

#include <QString>

namespace Syntalos::P5
{

/**
 * @brief Whether a sketch may use the camera and microphone of the computer.
 */
enum class MediaAccess {
    ASK,
    ALLOWED,
    DENIED,
};

QString mediaAccessName(MediaAccess access);

/**
 * @brief The access with the given name, MediaAccess::ASK if there is none.
 */
MediaAccess mediaAccessFromName(const QString &name);

/**
 * @brief The media access the user chose for projects in @p projectDir
 *
 * This is stored in the user's settings and not in the project file, so a project
 * received from someone else cannot grant itself access. Projects are only known
 * by their directory, so all projects in one directory share the setting.
 */
MediaAccess savedMediaAccess(const QString &projectDir);
void saveMediaAccess(const QString &projectDir, MediaAccess access);

} // namespace Syntalos::P5
