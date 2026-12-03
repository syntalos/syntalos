/*
 * Copyright (C) 2025-2026 Matthias Klumpp <matthias@tenstral.net>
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

#pragma once

#include <atomic>
#include <cstdint>
#include <format>
#include <functional>
#include <string>
#include <string_view>

namespace Syntalos::datactl
{

/**
 * @brief Log severity enum
 *
 * This enum is kept intentionally directly compatible with
 * the quill::LogLevel enum.
 * We must keep both in sync, to directly convert between the two!
 */
enum class LogSeverity : uint8_t {
    TraceL3,
    TraceL2,
    TraceL1,
    Debug,
    Info,
    Notice,
    Warning,
    Error,
    Critical,
};

/**
 * @brief Describes a single log message.
 *
 * The @p message string_view is only valid for the duration of the handler callback.
 */
struct LogMessage {
    LogSeverity severity;
    const char *category; /// Static string literal, e.g. "time.clock"
    const char *file;
    int line;
    const char *function;
    std::string_view message; /// Valid only for the duration of the callback
};

using LogHandlerFn = std::function<void(const LogMessage &)>;

/**
 * @brief Install a log handler for all datactl log messages.
 *
 * Replaces any previously installed handler. Pass an empty/default-constructed
 * @p handler to stop logging. Intended to be called once during host process
 * initialization; not safe to call concurrently with active logging.
 */
void setLogHandler(LogHandlerFn handler);

/**
 * @brief Set the minimum log severity globally across all datactl categories.
 *
 * Messages below @p min are discarded before formatting.
 */
void setLogSeverity(LogSeverity min);

/**
 * @brief Set the minimum log severity for a specific category.
 */
void setLogSeverity(const char *category, LogSeverity min);

class LogCategory;

/**
 * Implementation details of the SY_LOG macros, do not use anything in here directly.
 */
namespace detail
{

/// Set to true whenever a non-empty handler is installed
extern std::atomic<bool> g_handlerActive;

void dispatchLog(
    const LogCategory &cat,
    LogSeverity sev,
    const char *file,
    int line,
    const char *function,
    const std::string &message);

} // namespace detail

/**
 * @brief A named log category with a per-instance severity threshold.
 *
 * Define one per source file with SY_DEFINE_LOG_CATEGORY() and pass it
 * to the SY_LOG_* macros below.
 */
class LogCategory
{
public:
    explicit LogCategory(const char *name, LogSeverity defaultSeverity = LogSeverity::Info) noexcept;

    LogCategory(const LogCategory &) = delete;
    LogCategory &operator=(const LogCategory &) = delete;

    /**
     * @brief The name of this category, e.g. "time.clock"
     */
    const char *name() const noexcept
    {
        return m_name;
    }

    /**
     * @brief Check whether a message of the given severity would be logged.
     *
     * Useful to skip expensive work that is only needed for a log message.
     */
    bool isEnabled(LogSeverity severity) const noexcept
    {
        return detail::g_handlerActive.load(std::memory_order_acquire)
               && int(severity) >= m_threshold.load(std::memory_order_relaxed);
    }

private:
    friend void setLogSeverity(LogSeverity min);
    friend void setLogSeverity(const char *category, LogSeverity min);

    const char *m_name;
    std::atomic<int> m_threshold; /// Minimum LogSeverity (as int) to dispatch
    LogCategory *m_next = nullptr;
};

} // namespace Syntalos::datactl

/**
 * Define a file-local log category.
 *
 * The category self-registers in the global list at static-init time.
 */
#define SY_DEFINE_LOG_CATEGORY(varname, catname) static ::Syntalos::datactl::LogCategory varname(catname)

/**
 * Forward-declare a log category for use from a header.
 */
#define SY_DECLARE_LOG_CATEGORY(varname) extern ::Syntalos::datactl::LogCategory varname

/**
 * Log a std::format-style message with the given category and severity.
 * The message is only formatted if it will actually be logged.
 */
#define SY_LOG(cat, sev, ...)                         \
    do {                                              \
        if ((cat).isEnabled((sev)))                   \
            ::Syntalos::datactl::detail::dispatchLog( \
                (cat),                                \
                (sev),                                \
                __FILE__,                             \
                __LINE__,                             \
                __func__,                             \
                std::format(__VA_ARGS__));            \
    } while (0)

#define SY_LOG_DEBUG(cat, ...)    SY_LOG((cat), ::Syntalos::datactl::LogSeverity::Debug, __VA_ARGS__)
#define SY_LOG_INFO(cat, ...)     SY_LOG((cat), ::Syntalos::datactl::LogSeverity::Info, __VA_ARGS__)
#define SY_LOG_WARNING(cat, ...)  SY_LOG((cat), ::Syntalos::datactl::LogSeverity::Warning, __VA_ARGS__)
#define SY_LOG_ERROR(cat, ...)    SY_LOG((cat), ::Syntalos::datactl::LogSeverity::Error, __VA_ARGS__)
#define SY_LOG_CRITICAL(cat, ...) SY_LOG((cat), ::Syntalos::datactl::LogSeverity::Critical, __VA_ARGS__)
