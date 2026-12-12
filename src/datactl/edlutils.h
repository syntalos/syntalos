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
 * This software is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this software.  If not, see <http://www.gnu.org/licenses/>.
 */

// Private helper utilities for the datactl EDL implementation.
// Not part of the public API.

#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>
#include <filesystem>
#include <toml++/toml.h>

#include "streammeta.h"

// EdlDateTime is defined in edlstorage.h, but we only need the underlying type here.
// We declare it manually to avoid a circular include.
#include <chrono>
namespace Syntalos
{
using EdlDateTime = std::chrono::zoned_time<std::chrono::system_clock::duration>;
}

namespace Syntalos::edl
{

namespace fs = std::filesystem;

/**
 * @brief Create a random alphanumeric string.
 */
std::string createRandomString(size_t len);

/**
 * @brief Convert an EdlDateTime to a TOML date-time with local UTC offset.
 */
toml::date_time toToml(const EdlDateTime &dt);

/**
 * @brief Convert a MetaValue map to a TOML table.
 */
toml::table toTomlTable(const std::map<std::string, MetaValue> &attrs);

/**
 * @brief Convert a TOML date-time back into an EdlDateTime.
 *
 * Values without a time zone offset are read as local time.
 * Returns an empty value if the time can not be represented, which is the case
 * for dates before 1678 or after 2261.
 */
std::optional<EdlDateTime> fromToml(const toml::date_time &tdt);

/**
 * @brief Convert a TOML table into a MetaValue map.
 *
 * Dates and times have no MetaValue representation and are converted to
 * their ISO 8601 string form.
 */
MetaStringMap fromTomlTable(const toml::table &tab);

/**
 * @brief Sort a vector of strings, with any numbers sorted numerically / "naturally" for humans.
 *
 * This sorts text alphabetically, but treats sequences of digits as numbers.
 * For example, "file2" will come before "file10".
 * A suffix that all strings end with is ignored, so a string that is the start of
 * another one comes first: "cam_timestamps.tsync" comes before "cam_sec1_timestamps.tsync",
 * like "cam.mkv" comes before "cam_sec1.mkv".
 */
void naturalNumListSort(std::vector<std::string> &list);

/**
 * @brief Guess the content type (MIME type) of a file based on its contents or extension.
 *
 * This function attempts to determine the content type of a file.
 * If the result is uncertain, it can optionally return an empty string depending
 * on the `onlyCertain` parameter.
 *
 * @param filePath The path of the file for which the content type is to be determined.
 * @param onlyCertain If true, the function returns an empty string when the content type guess is uncertain.
 * @return The guessed content type as a string, or an empty string if uncertain and `onlyCertain` is set to true.
 */
std::string guessContentType(const fs::path &filePath, bool onlyCertain = true);

/**
 * Options controlling makeCompactName().
 */
struct CompactNameOptions {
    std::size_t maxLength = 80; /// hard length cap in bytes; prefers a word boundary, never splits a UTF-8 codepoint
    std::string_view fallback = "unnamed"; /// used (normalized) when the result would otherwise be empty
    bool lowercase = false;                /// ASCII-only lowercasing (Unicode casing must be handled by the caller)
    bool asciiOnly = false;                /// drop all bytes > 0x7F
    char wordSeparator = '-';              /// inserted for whitespace runs; '\0' removes whitespace entirely
};

/**
 * Simplify a string into a filesystem-friendly identifier.
 *
 * Collapses whitespace runs (to @ref CompactNameOptions::wordSeparator or nothing),
 * maps `/`, `\`, and `:` to `_`, drops characters unwanted in filenames or URLs,
 * replaces `.` with `-` and keeps remaining punctuation. Optionally
 * drops non-ASCII bytes and/or ASCII-lowercases. The result is bounded to
 * @ref CompactNameOptions::maxLength, preferring a word boundary when truncating.
 *
 * @param input The string to simplify (any byte sequence).
 * @param opts  Behavior options; see @ref CompactNameOptions.
 */
[[nodiscard]] std::string makeCompactName(std::string_view input, const CompactNameOptions &opts = {});

} // namespace Syntalos::edl
