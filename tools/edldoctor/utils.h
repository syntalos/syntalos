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
#include <functional>

namespace EdlDoctor
{

/**
 * Callback for progress of long file operations: bytes done, bytes in total.
 * Returning false cancels the operation.
 */
using ProgressFn = std::function<bool(qint64 done, qint64 total)>;

/**
 * Error of an operation that the user can cancel.
 */
struct Error {
    QString message;
    bool cancelled = false; /// the operation did not fail, the user cancelled it

    /**
     * Create an error from a message. This is not explicit, to convert the
     * QString errors of functions that can not be cancelled.
     */
    Error(const QString &msg, bool wasCancelled = false)
        : message(msg),
          cancelled(wasCancelled)
    {
    }
};

/**
 * Error returned by an operation that the user cancelled.
 */
std::unexpected<Error> cancelledError();

/**
 * Flush the contents of a file or directory to disk.
 */
std::expected<void, QString> syncToDisk(const QString &path);

/**
 * Move or copy a small file into a directory.
 *
 * If the file was copied but the original could not be removed when moving,
 * the transfer still succeeds, and the returned text says so.
 */
std::expected<QString, QString> transferPlainFile(const QString &src, const QString &destDir, bool copy);

/**
 * Human-readable size of some data.
 */
QString formatBytes(qint64 bytes);

/**
 * Format a duration in milliseconds as whole seconds.
 */
QString formatSeconds(qint64 msec);

/**
 * Rewrite all absolute paths in a text that are below rootDir to be relative to baseDir.
 * baseDir has to be rootDir or a directory below it.
 */
QString makePathsRelative(const QString &text, const QString &baseDir, const QString &rootDir);

} // namespace EdlDoctor
