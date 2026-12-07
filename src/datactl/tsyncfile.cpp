/*
 * Copyright (C) 2019-2026 Matthias Klumpp <matthias@tenstral.net>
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

#include "tsyncfile.h"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstring>
#include <format>
#include <fstream>
#include <sstream>
#include <system_error>
#include <vector>

#include "logging.h"

using namespace Syntalos;
SY_DEFINE_LOG_CATEGORY(logTSyncFile, "tsyncfile");

// TSYNC file magic number (saved as LE, UTF-8 encoded after 0x8A guard): 8A T S N C ⏲
#define TSYNC_FILE_MAGIC         UINT64_C(0xB28FE2434E53548A)
#define TSYNC_FILE_VERSION_MAJOR 1
#define TSYNC_FILE_VERSION_MINOR 2

#define TSYNC_FILE_BLOCK_TERM UINT64_C(0x00000000009198E2)

// ============================================================
// Helpers
// ============================================================

namespace
{

/**
 * Size of a time value of the given type in bytes, or 0 if the type is unknown.
 */
size_t tsyncDataTypeSize(TSyncFileDataType dtype)
{
    switch (dtype) {
    case TSyncFileDataType::INT16:
    case TSyncFileDataType::UINT16:
        return 2;
    case TSyncFileDataType::INT32:
    case TSyncFileDataType::UINT32:
        return 4;
    case TSyncFileDataType::INT64:
    case TSyncFileDataType::UINT64:
        return 8;
    default:
        return 0;
    }
}

/**
 * Read T as little-endian from is, feed into xxh3.
 */
template<class T>
T csReadLE(std::istream &is, XXH3_state_t *state)
{
    static_assert(std::is_arithmetic_v<T>);
    T le{};
    is.read(reinterpret_cast<char *>(&le), sizeof(le));
    XXH3_64bits_update(state, &le, sizeof(le));
    if constexpr (std::endian::native == std::endian::big)
        le = std::byteswap(le);
    return le;
}

/**
 * Read checksummed byte array (quint32 length + raw)
 */
std::string csReadBytes(std::istream &is, XXH3_state_t *state)
{
    uint32_t lenLE = 0;
    is.read(reinterpret_cast<char *>(&lenLE), 4);
    XXH3_64bits_update(state, &lenLE, 4);
    if constexpr (std::endian::native == std::endian::big)
        lenLE = std::byteswap(lenLE);
    if (lenLE == 0xFFFFFFFFu)
        return {}; // null QByteArray sentinel
    std::string result(lenLE, '\0');
    if (lenLE > 0) {
        is.read(result.data(), lenLE);
        XXH3_64bits_update(state, result.data(), lenLE);
    }
    return result;
}

/**
 * Read T as little-endian from is, without checksumming it.
 */
template<class T>
T readRawLE(std::istream &is)
{
    T le{};
    is.read(reinterpret_cast<char *>(&le), sizeof(le));
    if constexpr (std::endian::native == std::endian::big)
        le = std::byteswap(le);
    return le;
}

/**
 * Read T as little-endian from buf at pos.
 */
template<class T>
T bufReadLE(const std::vector<char> &buf, uint64_t pos)
{
    T le{};
    std::memcpy(&le, buf.data() + pos, sizeof(T));
    if constexpr (std::endian::native == std::endian::big)
        le = std::byteswap(le);
    return le;
}

/**
 * Append value to buf as little-endian.
 */
void appendRawLE(std::vector<char> &buf, uint64_t value)
{
    if constexpr (std::endian::native == std::endian::big)
        value = std::byteswap(value);
    const auto bytes = reinterpret_cast<const char *>(&value);
    buf.insert(buf.end(), bytes, bytes + sizeof(value));
}

/**
 * Checksum of len bytes of buf, starting at pos.
 */
uint64_t xxh3Of(const std::vector<char> &buf, uint64_t pos, uint64_t len)
{
    return XXH3_64bits(buf.data() + pos, len);
}

/**
 * Read a time value of the given type from buf at pos.
 */
long long bufReadTimeValue(const std::vector<char> &buf, uint64_t pos, TSyncFileDataType dtype)
{
    switch (dtype) {
    case TSyncFileDataType::INT16:
        return bufReadLE<int16_t>(buf, pos);
    case TSyncFileDataType::UINT16:
        return bufReadLE<uint16_t>(buf, pos);
    case TSyncFileDataType::INT32:
        return bufReadLE<int32_t>(buf, pos);
    case TSyncFileDataType::UINT32:
        return bufReadLE<uint32_t>(buf, pos);
    case TSyncFileDataType::INT64:
        return bufReadLE<int64_t>(buf, pos);
    case TSyncFileDataType::UINT64:
        return static_cast<long long>(bufReadLE<uint64_t>(buf, pos));
    default:
        return 0;
    }
}

/**
 * Read the complete file into memory.
 */
std::expected<std::vector<char>, std::string> readWholeFile(const std::filesystem::path &fname)
{
    std::ifstream file(fname, std::ios::binary | std::ios::ate);
    if (!file)
        return std::unexpected(std::format("Unable to open '{}' for reading.", fname.string()));
    const auto size = static_cast<std::streamsize>(file.tellg());
    std::vector<char> buf(static_cast<size_t>(size));
    file.seekg(0);
    if (size > 0 && !file.read(buf.data(), size))
        return std::unexpected(std::format("Unable to read '{}'.", fname.string()));
    return buf;
}

} // namespace

std::string Syntalos::tsyncFileTimeUnitToString(const TSyncFileTimeUnit &tsftunit)
{
    switch (tsftunit) {
    case TSyncFileTimeUnit::INDEX:
        return "index";
    case TSyncFileTimeUnit::MICROSECONDS:
        return "µs";
    case TSyncFileTimeUnit::MILLISECONDS:
        return "ms";
    case TSyncFileTimeUnit::SECONDS:
        return "sec";
    default:
        return "?";
    }
}

std::string Syntalos::tsyncFileDataTypeToString(const TSyncFileDataType &dtype)
{
    switch (dtype) {
    case TSyncFileDataType::INT16:
        return "int16";
    case TSyncFileDataType::INT32:
        return "int32";
    case TSyncFileDataType::INT64:
        return "int64";
    case TSyncFileDataType::UINT16:
        return "uint16";
    case TSyncFileDataType::UINT32:
        return "uint32";
    case TSyncFileDataType::UINT64:
        return "uint64";
    default:
        return "INVALID";
    }
}

std::string Syntalos::tsyncFileModeToString(const TSyncFileMode &mode)
{
    switch (mode) {
    case TSyncFileMode::CONTINUOUS:
        return "continuous";
    case TSyncFileMode::SYNCPOINTS:
        return "syncpoints";
    default:
        return "INVALID";
    }
}

// ============================================================
// TimeSyncFileWriter
// ============================================================

TimeSyncFileWriter::TimeSyncFileWriter()
    : m_bIndex(0)
{
    m_xxh3State = XXH3_createState();

    m_timeNames = {"device-time", "master-time"};
    m_timeUnits = {TSyncFileTimeUnit::MICROSECONDS, TSyncFileTimeUnit::MICROSECONDS};
    m_time1DType = TSyncFileDataType::UINT32;
    m_time2DType = TSyncFileDataType::UINT32;
    m_tsMode = TSyncFileMode::CONTINUOUS;
    m_blockSize = 2816;
    m_writeFailed = false;
}

TimeSyncFileWriter::~TimeSyncFileWriter()
{
    close();
    XXH3_freeState(m_xxh3State);
}

std::string TimeSyncFileWriter::lastError() const
{
    return m_lastError;
}

bool TimeSyncFileWriter::hasError() const
{
    return m_writeFailed;
}

/**
 * Check the state of the output stream after a write operation and record
 * an error including the OS failure reason (e.g. "No space left on device")
 * if the stream has failed. Only the first failure is recorded, all following
 * checks just report the sticky error state.
 */
bool TimeSyncFileWriter::checkStreamState(const char *what)
{
    if (m_file.good()) [[likely]]
        return true;
    if (m_writeFailed)
        return false;

    const auto err = errno;
    m_writeFailed = true;
    if (err != 0)
        m_lastError = std::format(
            "{} failed for '{}': {}",
            what,
            m_fname,
            std::error_code(err, std::generic_category()).message());
    else
        m_lastError = std::format("{} failed for '{}': Unknown I/O error.", what, m_fname);
    SY_LOG_CRITICAL(logTSyncFile, "{}", m_lastError);
    return false;
}

void TimeSyncFileWriter::setTimeNames(const std::string &time1Name, const std::string &time2Name)
{
    m_timeNames = {time1Name, time2Name};
}

void TimeSyncFileWriter::setTimeUnits(TSyncFileTimeUnit time1Unit, TSyncFileTimeUnit time2Unit)
{
    m_timeUnits = {time1Unit, time2Unit};
}

void TimeSyncFileWriter::setTimeDataTypes(TSyncFileDataType time1DType, TSyncFileDataType time2DType)
{
    m_time1DType = time1DType;
    m_time2DType = time2DType;
}

void TimeSyncFileWriter::setFileName(const std::string &fname)
{
    if (m_file.is_open())
        m_file.close();

    m_fname = fname;
    if (!m_fname.ends_with(".tsync"))
        m_fname.append(".tsync");
}

std::string TimeSyncFileWriter::fileName() const
{
    return m_file.is_open() ? m_fname : std::string{};
}

void TimeSyncFileWriter::setSyncMode(TSyncFileMode mode)
{
    m_tsMode = mode;
}

void TimeSyncFileWriter::setChunkSize(int size)
{
    m_blockSize = size;
}

void TimeSyncFileWriter::setCreationTimeOverride(const std::chrono::system_clock::time_point &tp)
{
    m_creationTimeOverride = tp;
}

template<class T>
void TimeSyncFileWriter::csWriteValue(const T &data)
{
    static_assert(std::is_arithmetic_v<T>);

    T le = data;
    if constexpr (std::endian::native == std::endian::big)
        le = std::byteswap(data);
    m_file.write(reinterpret_cast<const char *>(&le), sizeof(le));
    XXH3_64bits_update(m_xxh3State, &le, sizeof(le));
}

template<>
void TimeSyncFileWriter::csWriteValue<std::string>(const std::string &str)
{
    const auto len = static_cast<uint32_t>(str.size());
    const auto data = str.data();

    uint32_t lenLE = len;
    if constexpr (std::endian::native == std::endian::big)
        lenLE = std::byteswap(len);
    m_file.write(reinterpret_cast<const char *>(&lenLE), 4);
    XXH3_64bits_update(m_xxh3State, &lenLE, 4);
    if (len > 0) {
        m_file.write(data, static_cast<std::streamsize>(len));
        XXH3_64bits_update(m_xxh3State, data, len);
    }
}

/**
 * Write without checksumming (for magic number etc.)
 */
template<class T>
void TimeSyncFileWriter::writeRawLE(T val)
{
    T le = val;
    if constexpr (std::endian::native == std::endian::big)
        le = std::byteswap(val);
    m_file.write(reinterpret_cast<const char *>(&le), sizeof(le));
}

bool TimeSyncFileWriter::open(const std::string &modName, const Uuid &collectionId, const MetaStringMap &userData)
{
    if (m_file.is_open())
        m_file.close();

    m_writeFailed = false;
    m_lastError.clear();
    errno = 0;
    m_file.open(m_fname, std::ios::binary | std::ios::out | std::ios::trunc);
    if (!m_file) {
        const auto err = errno;
        m_lastError = std::format(
            "Unable to open file '{}' for writing: {}",
            m_fname,
            err != 0 ? std::error_code(err, std::generic_category()).message() : std::string("Unknown error"));
        return false;
    }

    // ensure block size is not extremely small
    if (m_blockSize >= 0 && m_blockSize < 128)
        m_blockSize = 128;

    m_bIndex = 0;
    XXH3_64bits_reset(m_xxh3State);

    // serialize userData to JSON
    std::ostringstream jsonBuf;
    writeJsonObject(jsonBuf, userData);
    const auto userDataJson = jsonBuf.str();

    // compute creation time
    const auto creationTimeSecs = std::chrono::duration_cast<std::chrono::seconds>(
                                      (m_creationTimeOverride.value_or(std::chrono::system_clock::now()))
                                          .time_since_epoch())
                                      .count();
    m_creationTimeOverride.reset();

    // write file header - magic number raw (not checksummed)
    writeRawLE<uint64_t>(TSYNC_FILE_MAGIC);

    csWriteValue<uint16_t>(TSYNC_FILE_VERSION_MAJOR);
    csWriteValue<uint16_t>(TSYNC_FILE_VERSION_MINOR);
    csWriteValue<int64_t>(static_cast<int64_t>(creationTimeSecs));

    csWriteValue(modName);
    csWriteValue(collectionId.toHex()); // UUID as hex string
    csWriteValue(userDataJson);

    csWriteValue<uint16_t>(static_cast<uint16_t>(m_tsMode));
    csWriteValue<int32_t>(m_blockSize);

    csWriteValue(m_timeNames.first);
    csWriteValue<uint16_t>(static_cast<uint16_t>(m_timeUnits.first));
    csWriteValue<uint16_t>(static_cast<uint16_t>(m_time1DType));

    csWriteValue(m_timeNames.second);
    csWriteValue<uint16_t>(static_cast<uint16_t>(m_timeUnits.second));
    csWriteValue<uint16_t>(static_cast<uint16_t>(m_time2DType));

    m_file.flush();
    if (!checkStreamState("Writing header"))
        return false;
    const auto headerBytes = static_cast<int>(m_file.tellp());
    if (headerBytes <= 0) {
        m_writeFailed = true;
        m_lastError = std::format("Could not determine amount of bytes written for header of '{}'.", m_fname);
        return false;
    }
    const int padding = (headerBytes * -1) & (8 - 1); // 8-byte align header
    for (int i = 0; i < padding; i++)
        csWriteValue<uint8_t>(0);

    // write end of header and header CRC-32
    writeBlockTerminator(false);
    m_file.flush();
    return checkStreamState("Writing header");
}

bool TimeSyncFileWriter::open(
    const std::string &modName,
    const Uuid &collectionId,
    const microseconds_t &tolerance,
    const MetaStringMap &userData)
{
    auto udata = userData;
    udata["tolerance_us"] = MetaValue{static_cast<int64_t>(tolerance.count())};
    return open(modName, collectionId, udata);
}

bool TimeSyncFileWriter::flush()
{
    if (!m_file.is_open())
        return !m_writeFailed;
    m_file.flush();
    return checkStreamState("Writing data");
}

bool TimeSyncFileWriter::close()
{
    if (m_file.is_open()) {
        // terminate the last open block, if we have one
        writeBlockTerminator();
        // finish writing file to disk
        m_file.flush();
        checkStreamState("Writing data");
        m_file.close();
        checkStreamState("Closing file");
    }
    return !m_writeFailed;
}

void TimeSyncFileWriter::writeTimes(const microseconds_t &deviceTime, const microseconds_t &masterTime)
{
    writeTimeEntry(deviceTime.count(), masterTime.count());
}

void TimeSyncFileWriter::writeTimes(const long long &timeIndex, const microseconds_t &masterTime)
{
    writeTimeEntry(timeIndex, masterTime.count());
}

void TimeSyncFileWriter::writeTimes(const long &time1, const long &time2)
{
    writeTimeEntry(time1, time2);
}

void TimeSyncFileWriter::writeTimes(const uint64_t &time1, const uint64_t &time2)
{
    writeTimeEntry(time1, time2);
}

void TimeSyncFileWriter::writeBlockTerminator(bool check)
{
    if (check && m_bIndex == 0)
        return;
    writeRawLE<uint64_t>(TSYNC_FILE_BLOCK_TERM);
    writeRawLE<uint64_t>(XXH3_64bits_digest(m_xxh3State));
    XXH3_64bits_reset(m_xxh3State);
    m_bIndex = 0;
}

template<class T1, class T2>
void TimeSyncFileWriter::writeTimeEntry(const T1 &time1, const T2 &time2)
{
    static_assert(std::is_arithmetic_v<T1>);
    static_assert(std::is_arithmetic_v<T2>);

    switch (m_time1DType) {
    case TSyncFileDataType::INT16:
        csWriteValue<int16_t>(time1);
        break;
    case TSyncFileDataType::INT32:
        csWriteValue<int32_t>(time1);
        break;
    case TSyncFileDataType::INT64:
        csWriteValue<int64_t>(time1);
        break;
    case TSyncFileDataType::UINT16:
        csWriteValue<uint16_t>(time1);
        break;
    case TSyncFileDataType::UINT32:
        csWriteValue<uint32_t>(time1);
        break;
    case TSyncFileDataType::UINT64:
        csWriteValue<uint64_t>(time1);
        break;
    default:
        SY_LOG_CRITICAL(
            logTSyncFile,
            "Tried to write unknown datatype to timesync file for time1: {}",
            static_cast<int>(m_time1DType));
        break;
    }

    switch (m_time2DType) {
    case TSyncFileDataType::INT16:
        csWriteValue<int16_t>(time2);
        break;
    case TSyncFileDataType::INT32:
        csWriteValue<int32_t>(time2);
        break;
    case TSyncFileDataType::INT64:
        csWriteValue<int64_t>(time2);
        break;
    case TSyncFileDataType::UINT16:
        csWriteValue<uint16_t>(time2);
        break;
    case TSyncFileDataType::UINT32:
        csWriteValue<uint32_t>(time2);
        break;
    case TSyncFileDataType::UINT64:
        csWriteValue<uint64_t>(time2);
        break;
    default:
        SY_LOG_CRITICAL(
            logTSyncFile,
            "Tried to write unknown datatype to timesync file for time2: {}",
            static_cast<int>(m_time2DType));
        break;
    }

    m_bIndex++;
    if (m_bIndex >= m_blockSize) {
        writeBlockTerminator();
        // a complete block is on its way to disk as soon as it is terminated
        m_file.flush();
    }

    // most write failures will only surface here once the stream's buffer
    // was flushed to disk (or on close())
    checkStreamState("Writing data");
}

// ============================================================
// TimeSyncFileReader
// ============================================================

TimeSyncFileReader::TimeSyncFileReader()
    : m_lastError({}),
      m_creationTime(0),
      m_tsMode(TSyncFileMode::CONTINUOUS),
      m_blockSize(0)
{
}

bool TimeSyncFileReader::open(const std::string &fname)
{
    std::ifstream file(fname, std::ios::binary);
    if (!file) {
        m_lastError = std::format("Unable to open file '{}' for reading.", fname);
        return false;
    }

    // read magic (not checksummed)
    const auto magic = readRawLE<uint64_t>(file);
    if (magic != TSYNC_FILE_MAGIC) {
        m_lastError = "Unable to read data: This file is not a valid timesync metadata file.";
        return false;
    }

    XXH3_state_t *csState = XXH3_createState();
    XXH3_64bits_reset(csState);

    const auto formatVMajor = csReadLE<uint16_t>(file, csState);
    const auto formatVMinor = csReadLE<uint16_t>(file, csState);
    if (formatVMajor != TSYNC_FILE_VERSION_MAJOR || formatVMinor < TSYNC_FILE_VERSION_MINOR) {
        m_lastError = std::format(
            "Unable to read data: This file is using an incompatible format version: file {}.{} vs "
            "supported {}.{}",
            formatVMajor,
            formatVMinor,
            TSYNC_FILE_VERSION_MAJOR,
            TSYNC_FILE_VERSION_MINOR);
        XXH3_freeState(csState);
        return false;
    }

    m_creationTime = static_cast<time_t>(csReadLE<int64_t>(file, csState));

    const auto modNameStr = csReadBytes(file, csState);
    const auto collIdStr = csReadBytes(file, csState);
    const auto userJsonStr = csReadBytes(file, csState);

    m_moduleName = modNameStr;
    const auto parsedUuid = Uuid::fromHex(collIdStr);
    m_collectionId = parsedUuid.value_or(Uuid());

    if (!parsedUuid.has_value())
        SY_LOG_WARNING(logTSyncFile, "Failed to parse collection UUID from timesync file: '{}'", collIdStr);

    // parse basic JSON user data
    m_userData.clear();
    const auto parsedUData = stringMapFromJson(userJsonStr);
    if (!parsedUData.has_value()) {
        SY_LOG_WARNING(
            logTSyncFile,
            "Failed to parse user metadata JSON from timesync file: {} (Data was: '{}')",
            parsedUData.error(),
            userJsonStr);
    } else {
        m_userData = std::move(parsedUData.value());
    }

    // file storage mode
    m_tsMode = static_cast<TSyncFileMode>(csReadLE<uint16_t>(file, csState));
    // block size
    m_blockSize = csReadLE<int32_t>(file, csState);

    const auto timeName1 = csReadBytes(file, csState);
    const auto timeUnit1 = csReadLE<uint16_t>(file, csState);
    const auto timeDType1_i = csReadLE<uint16_t>(file, csState);

    // time info
    const auto timeName2 = csReadBytes(file, csState);
    const auto timeUnit2 = csReadLE<uint16_t>(file, csState);
    const auto timeDType2_i = csReadLE<uint16_t>(file, csState);

    m_timeNames = {timeName1, timeName2};

    // tolerance from user data
    if (auto it = m_userData.find("tolerance_us"); it != m_userData.end()) {
        if (auto v = std::get_if<int64_t>(&static_cast<MetaValue::Base &>(it->second)))
            m_tolerance = microseconds_t(*v);
    }

    m_timeUnits = {static_cast<TSyncFileTimeUnit>(timeUnit1), static_cast<TSyncFileTimeUnit>(timeUnit2)};

    const auto timeDType1 = static_cast<TSyncFileDataType>(timeDType1_i);
    const auto timeDType2 = static_cast<TSyncFileDataType>(timeDType2_i);
    m_timeDTypes = {timeDType1, timeDType2};

    // skip alignment padding
    const auto headerPos = static_cast<int>(file.tellg());
    const int padding = (headerPos * -1) & (8 - 1);
    for (int i = 0; i < padding; i++)
        csReadLE<uint8_t>(file, csState);

    // check header CRC
    const auto blockTerm = readRawLE<uint64_t>(file);
    const auto expectedHeaderCRC = readRawLE<uint64_t>(file);
    if (blockTerm != TSYNC_FILE_BLOCK_TERM) {
        m_lastError = "Header block terminator not found: The file is either invalid or its header block was damaged.";
        XXH3_freeState(csState);
        return false;
    }
    if (expectedHeaderCRC != XXH3_64bits_digest(csState)) {
        m_lastError = "Header checksum mismatch: The file is either invalid or its header block was damaged.";
        XXH3_freeState(csState);
        return false;
    }

    // read time data
    m_times.clear();
    int bIndex = 0;
    XXH3_64bits_reset(csState);

    // determine file size
    file.seekg(0, std::ios::end);
    const auto fileSize = static_cast<int64_t>(file.tellg());
    const auto dataSectionEnd = fileSize - 16;           // last 16 bytes are the final block terminator
    file.seekg(headerPos + 16 + padding, std::ios::beg); // rewind to right after header terminator

    while (!file.eof() && file.good()) {
        const auto curPos = static_cast<int64_t>(file.tellg());
        if (curPos < 0 || curPos >= dataSectionEnd) {
            if (curPos == dataSectionEnd) {
                // read last 16 bytes, which *must* be the block terminator of the final block, otherwise
                // our file was truncated or corrupted.
                const auto finalTerm = readRawLE<uint64_t>(file);
                const auto finalCRC = readRawLE<uint64_t>(file);
                if (finalTerm != TSYNC_FILE_BLOCK_TERM) {
                    m_lastError =
                        "Unable to read all tsync data: File was likely truncated (its last block is not complete).";
                    XXH3_freeState(csState);
                    return false;
                }
                if (finalCRC != XXH3_64bits_digest(csState))
                    SY_LOG_WARNING(
                        logTSyncFile,
                        "CRC check failed for last tsync data block: Data is likely corrupted.");
            }
            break;
        }

        long long timeVal1 = 0;
        long long timeVal2 = 0;

        switch (timeDType1) {
        case TSyncFileDataType::INT16:
            timeVal1 = csReadLE<int16_t>(file, csState);
            break;
        case TSyncFileDataType::INT32:
            timeVal1 = csReadLE<int32_t>(file, csState);
            break;
        case TSyncFileDataType::INT64:
            timeVal1 = csReadLE<int64_t>(file, csState);
            break;
        case TSyncFileDataType::UINT16:
            timeVal1 = csReadLE<uint16_t>(file, csState);
            break;
        case TSyncFileDataType::UINT32:
            timeVal1 = csReadLE<uint32_t>(file, csState);
            break;
        case TSyncFileDataType::UINT64:
            timeVal1 = static_cast<long long>(csReadLE<uint64_t>(file, csState));
            break;
        default:
            SY_LOG_CRITICAL(
                logTSyncFile,
                "Tried to read unknown datatype from timesync file for time1: {}",
                static_cast<int>(timeDType1));
            break;
        }

        switch (timeDType2) {
        case TSyncFileDataType::INT16:
            timeVal2 = csReadLE<int16_t>(file, csState);
            break;
        case TSyncFileDataType::INT32:
            timeVal2 = csReadLE<int32_t>(file, csState);
            break;
        case TSyncFileDataType::INT64:
            timeVal2 = csReadLE<int64_t>(file, csState);
            break;
        case TSyncFileDataType::UINT16:
            timeVal2 = csReadLE<uint16_t>(file, csState);
            break;
        case TSyncFileDataType::UINT32:
            timeVal2 = csReadLE<uint32_t>(file, csState);
            break;
        case TSyncFileDataType::UINT64:
            timeVal2 = static_cast<long long>(csReadLE<uint64_t>(file, csState));
            break;
        default:
            SY_LOG_CRITICAL(
                logTSyncFile,
                "Tried to read unknown datatype from timesync file for time2: {}",
                static_cast<int>(timeDType2));
            break;
        }

        m_times.emplace_back(timeVal1, timeVal2);

        bIndex++;
        if (bIndex == m_blockSize) {
            const auto term2 = readRawLE<uint64_t>(file);
            const auto crc2 = readRawLE<uint64_t>(file);
            if (term2 != TSYNC_FILE_BLOCK_TERM) {
                m_lastError = "Unable to read all tsync data: Block separator was invalid.";
                XXH3_freeState(csState);
                return false;
            }
            if (crc2 != XXH3_64bits_digest(csState))
                SY_LOG_WARNING(logTSyncFile, "CRC check failed for tsync data block: Data is likely corrupted.");
            XXH3_64bits_reset(csState);
            bIndex = 0;
        }
    }

    XXH3_freeState(csState);
    return true;
}

std::string TimeSyncFileReader::lastError() const
{
    return m_lastError;
}

std::string TimeSyncFileReader::moduleName() const
{
    return m_moduleName;
}

Uuid TimeSyncFileReader::collectionId() const
{
    return m_collectionId;
}

time_t TimeSyncFileReader::creationTime() const
{
    return m_creationTime;
}

TSyncFileMode TimeSyncFileReader::syncMode() const
{
    return m_tsMode;
}

MetaStringMap TimeSyncFileReader::userData() const
{
    return m_userData;
}

microseconds_t TimeSyncFileReader::tolerance() const
{
    return m_tolerance;
}

std::pair<std::string, std::string> TimeSyncFileReader::timeNames() const
{
    return m_timeNames;
}

std::pair<TSyncFileTimeUnit, TSyncFileTimeUnit> TimeSyncFileReader::timeUnits() const
{
    return m_timeUnits;
}

std::pair<TSyncFileDataType, TSyncFileDataType> TimeSyncFileReader::timeDTypes() const
{
    return m_timeDTypes;
}

std::vector<std::pair<long long, long long>> TimeSyncFileReader::times() const
{
    return m_times;
}

// ============================================================
// TimeSyncFileChecker
// ============================================================

namespace
{

/**
 * The bytes the writer puts after the header fields, which end at @p fieldsEnd:
 * Zero padding to align the header to 8 bytes, the terminator and the header checksum.
 */
std::vector<char> tsyncHeaderTail(const std::vector<char> &buf, uint64_t fieldsEnd)
{
    const auto padding = static_cast<size_t>((static_cast<int64_t>(fieldsEnd) * -1) & 7);

    // the checksum covers everything after the magic number, including the padding
    std::vector<char> header(buf.begin() + 8, buf.begin() + static_cast<std::ptrdiff_t>(fieldsEnd));
    header.resize(header.size() + padding, 0);

    std::vector<char> tail(padding, 0);
    appendRawLE(tail, TSYNC_FILE_BLOCK_TERM);
    appendRawLE(tail, XXH3_64bits(header.data(), header.size()));
    return tail;
}

/**
 * Layout of a tsync file as found on disk.
 */
struct TSyncLayout {
    bool headerComplete = false;
    bool finalized = false;
    uint64_t fileSize = 0;
    int blockSize = 0;            /// entries per block
    size_t entrySize = 0;         /// bytes per entry
    size_t entryCount = 0;        /// all complete entries in the file
    size_t openBlockEntries = 0;  /// complete entries after the last terminator, which have no terminator themselves
    uint64_t danglingBytes = 0;   /// bytes at the end that belong to no complete entry
    uint64_t headerFieldsEnd = 0; /// end of the header fields, where the padding begins
    uint64_t openBlockOffset = 0; /// start of the entries after the last terminator

    std::pair<std::string, std::string> timeNames;
    std::pair<TSyncFileTimeUnit, TSyncFileTimeUnit> timeUnits;
    std::pair<TSyncFileDataType, TSyncFileDataType> timeDTypes;
    std::optional<std::pair<long long, long long>> lastEntry; /// the last complete entry, if there is one
};

/**
 * Note the entry at the given offset as the last one of the file.
 */
void setLastEntry(TSyncLayout &layout, const std::vector<char> &buf, uint64_t entryPos)
{
    const auto size1 = tsyncDataTypeSize(layout.timeDTypes.first);
    layout.lastEntry = std::make_pair(
        bufReadTimeValue(buf, entryPos, layout.timeDTypes.first),
        bufReadTimeValue(buf, entryPos + size1, layout.timeDTypes.second));
}

std::expected<TSyncLayout, std::string> tsyncReadLayout(const std::vector<char> &buf, const std::string &fname)
{
    TSyncLayout layout;
    layout.fileSize = buf.size();

    uint64_t pos = 0;
    const auto need = [&](uint64_t n) {
        return pos + n <= buf.size();
    };
    const auto truncatedHeaderError = [&]() {
        return std::unexpected(
            std::format("The header of '{}' is incomplete, the file contains no usable information.", fname));
    };

    if (!need(8) || bufReadLE<uint64_t>(buf, 0) != TSYNC_FILE_MAGIC)
        return std::unexpected(std::format("'{}' is not a tsync file.", fname));
    pos = 8;

    if (!need(4))
        return truncatedHeaderError();
    const auto vMajor = bufReadLE<uint16_t>(buf, pos);
    const auto vMinor = bufReadLE<uint16_t>(buf, pos + 2);
    pos += 4;
    if (vMajor != TSYNC_FILE_VERSION_MAJOR || vMinor < TSYNC_FILE_VERSION_MINOR)
        return std::unexpected(std::format("'{}' uses the unsupported tsync format {}.{}.", fname, vMajor, vMinor));

    // creation time
    if (!need(8))
        return truncatedHeaderError();
    pos += 8;

    const auto readString = [&](std::string *out) {
        if (!need(4))
            return false;
        const auto len = bufReadLE<uint32_t>(buf, pos);
        pos += 4;
        if (len == 0xFFFFFFFFu)
            return true; // null string sentinel
        if (!need(len))
            return false;
        if (out != nullptr)
            out->assign(buf.data() + pos, len);
        pos += len;
        return true;
    };

    // module name, collection ID, user data
    for (int i = 0; i < 3; ++i) {
        if (!readString(nullptr))
            return truncatedHeaderError();
    }

    // mode & block size
    if (!need(2 + 4))
        return truncatedHeaderError();
    pos += 2;
    layout.blockSize = bufReadLE<int32_t>(buf, pos);
    pos += 4;

    // names, units and data types of both time values
    std::string timeNames[2];
    TSyncFileTimeUnit timeUnits[2];
    TSyncFileDataType timeDTypes[2];
    size_t entrySize = 0;
    for (int i = 0; i < 2; ++i) {
        if (!readString(&timeNames[i]) || !need(4))
            return truncatedHeaderError();
        timeUnits[i] = static_cast<TSyncFileTimeUnit>(bufReadLE<uint16_t>(buf, pos));
        timeDTypes[i] = static_cast<TSyncFileDataType>(bufReadLE<uint16_t>(buf, pos + 2));
        pos += 4;
        const auto dsize = tsyncDataTypeSize(timeDTypes[i]);
        if (dsize == 0)
            return std::unexpected(
                std::format("'{}' uses the unknown time data type {}.", fname, std::to_underlying(timeDTypes[i])));
        entrySize += dsize;
    }
    layout.timeNames = {timeNames[0], timeNames[1]};
    layout.timeUnits = {timeUnits[0], timeUnits[1]};
    layout.timeDTypes = {timeDTypes[0], timeDTypes[1]};
    layout.entrySize = entrySize;
    layout.headerFieldsEnd = pos;

    // the writer aligns the header to 8 bytes, then adds a terminator and the header checksum
    const auto headerTail = tsyncHeaderTail(buf, pos);
    const auto headerEnd = pos + headerTail.size();
    if (buf.size() < headerEnd) {
        // An interrupted header is only plausible if what was written of its end
        // is exactly what the writer would have written, and nothing follows it
        if (!std::equal(buf.begin() + static_cast<std::ptrdiff_t>(pos), buf.end(), headerTail.begin()))
            return std::unexpected(std::format("The header of '{}' is damaged.", fname));
        layout.headerComplete = false;
        layout.openBlockOffset = headerEnd;
        return layout;
    }

    const auto headerTermPos = headerEnd - 16;
    if (bufReadLE<uint64_t>(buf, headerTermPos) != TSYNC_FILE_BLOCK_TERM)
        return std::unexpected(std::format("The header terminator of '{}' is missing.", fname));
    if (bufReadLE<uint64_t>(buf, headerTermPos + 8) != xxh3Of(buf, 8, headerTermPos - 8))
        return std::unexpected(std::format("The header checksum of '{}' does not match, the file is damaged.", fname));
    layout.headerComplete = true;

    // walk all complete blocks
    pos = headerEnd;
    const uint64_t blockBytes = layout.blockSize > 0 ? static_cast<uint64_t>(layout.blockSize) * entrySize : 0;
    while (blockBytes > 0 && buf.size() - pos >= blockBytes + 16) {
        if (bufReadLE<uint64_t>(buf, pos + blockBytes) != TSYNC_FILE_BLOCK_TERM)
            return std::unexpected(
                std::format("Block terminator at offset {} of '{}' is missing, the file is damaged.", pos, fname));
        if (bufReadLE<uint64_t>(buf, pos + blockBytes + 8) != xxh3Of(buf, pos, blockBytes))
            return std::unexpected(
                std::format("Checksum of block at offset {} of '{}' does not match, the file is damaged.", pos, fname));
        layout.entryCount += static_cast<size_t>(layout.blockSize);
        setLastEntry(layout, buf, pos + blockBytes - entrySize);
        pos += blockBytes + 16;
    }
    layout.openBlockOffset = pos;

    // what follows is either nothing, a final block closed by the writer, or the entries
    // of a block that never got its terminator
    const auto remaining = buf.size() - pos;
    if (remaining == 0) {
        layout.finalized = true;
        return layout;
    }
    if (remaining >= 16 && (remaining - 16) % entrySize == 0 && (blockBytes == 0 || remaining - 16 < blockBytes)) {
        const auto dataLen = remaining - 16;
        if (bufReadLE<uint64_t>(buf, pos + dataLen) == TSYNC_FILE_BLOCK_TERM
            && bufReadLE<uint64_t>(buf, pos + dataLen + 8) == xxh3Of(buf, pos, dataLen)) {
            layout.finalized = true;
            layout.entryCount += dataLen / entrySize;
            if (dataLen > 0)
                setLastEntry(layout, buf, pos + dataLen - entrySize);
            return layout;
        }
    }

    auto entries = remaining / entrySize;
    if (blockBytes > 0 && entries > static_cast<uint64_t>(layout.blockSize))
        entries = static_cast<uint64_t>(layout.blockSize); // a full block whose terminator is incomplete

    // The writer may have been interrupted while terminating the last block. If the bytes after
    // some entry are the start of the terminator and checksum it would have written there, they
    // are what is left of it, and no entry of their own.
    for (auto k = entries; k > 1 && remaining - (k - 1) * entrySize < 16; --k) {
        const auto dataLen = (k - 1) * entrySize;
        std::vector<char> blockTail;
        appendRawLE(blockTail, TSYNC_FILE_BLOCK_TERM);
        appendRawLE(blockTail, xxh3Of(buf, pos, dataLen));
        if (std::equal(buf.begin() + static_cast<std::ptrdiff_t>(pos + dataLen), buf.end(), blockTail.begin())) {
            entries = k - 1;
            break;
        }
    }

    layout.openBlockEntries = entries;
    layout.entryCount += entries;
    layout.danglingBytes = remaining - entries * entrySize;
    if (entries > 0)
        setLastEntry(layout, buf, pos + (entries - 1) * entrySize);
    return layout;
}

} // namespace

class TimeSyncFileChecker::Private
{
public:
    std::filesystem::path fname;
    std::optional<TSyncLayout> layout;
};

TimeSyncFileChecker::TimeSyncFileChecker()
    : d(std::make_unique<Private>())
{
}

TimeSyncFileChecker::~TimeSyncFileChecker() = default;

std::expected<void, std::string> TimeSyncFileChecker::open(const std::filesystem::path &fname)
{
    d->fname = fname;
    d->layout.reset();

    auto buf = readWholeFile(fname);
    if (!buf)
        return std::unexpected(buf.error());
    auto layout = tsyncReadLayout(*buf, fname.string());
    if (!layout)
        return std::unexpected(layout.error());

    d->layout = std::move(*layout);
    return {};
}

std::expected<void, std::string> TimeSyncFileChecker::finalize()
{
    if (!d->layout.has_value())
        return std::unexpected(std::string("No tsync file was opened successfully, nothing to finalize."));

    // the file may have changed since it was opened, so we look at it again
    const auto fname = d->fname;
    d->layout.reset();
    auto buf = readWholeFile(fname);
    if (!buf)
        return std::unexpected(buf.error());
    auto layout = tsyncReadLayout(*buf, fname.string());
    if (!layout)
        return std::unexpected(layout.error());
    const auto &ti = *layout;
    if (ti.finalized) {
        d->layout = std::move(*layout);
        return {};
    }

    // everything up to the last complete entry is kept as it is
    std::vector<char> tail;
    uint64_t keepBytes = 0;
    if (!ti.headerComplete) {
        // the header fields are all there, we only add what is missing of their end
        keepBytes = buf->size();
        const auto headerTail = tsyncHeaderTail(*buf, ti.headerFieldsEnd);
        tail.assign(headerTail.begin() + static_cast<std::ptrdiff_t>(keepBytes - ti.headerFieldsEnd), headerTail.end());
    } else {
        const auto openBlockBytes = ti.openBlockEntries * ti.entrySize;
        keepBytes = ti.openBlockOffset + openBlockBytes;
        if (ti.openBlockEntries > 0) {
            appendRawLE(tail, TSYNC_FILE_BLOCK_TERM);
            appendRawLE(tail, xxh3Of(*buf, ti.openBlockOffset, openBlockBytes));
        }
    }

    std::error_code ec;
    std::filesystem::resize_file(fname, keepBytes, ec);
    if (ec)
        return std::unexpected(std::format("Unable to truncate '{}': {}", fname.string(), ec.message()));
    if (!tail.empty()) {
        std::ofstream file(fname, std::ios::binary | std::ios::app);
        file.write(tail.data(), static_cast<std::streamsize>(tail.size()));
        file.close();
        if (!file)
            return std::unexpected(std::format("Unable to write to '{}'.", fname.string()));
    }

    return open(fname);
}

std::filesystem::path TimeSyncFileChecker::fileName() const
{
    return d->fname;
}

bool TimeSyncFileChecker::isHeaderComplete() const
{
    return d->layout.has_value() && d->layout->headerComplete;
}

bool TimeSyncFileChecker::isFinalized() const
{
    return d->layout.has_value() && d->layout->finalized;
}

uint64_t TimeSyncFileChecker::fileSize() const
{
    return d->layout.has_value() ? d->layout->fileSize : 0;
}

size_t TimeSyncFileChecker::entryCount() const
{
    return d->layout.has_value() ? d->layout->entryCount : 0;
}

uint64_t TimeSyncFileChecker::danglingBytes() const
{
    return d->layout.has_value() ? d->layout->danglingBytes : 0;
}

std::pair<std::string, std::string> TimeSyncFileChecker::timeNames() const
{
    return d->layout.has_value() ? d->layout->timeNames : std::pair<std::string, std::string>{};
}

std::pair<TSyncFileTimeUnit, TSyncFileTimeUnit> TimeSyncFileChecker::timeUnits() const
{
    return d->layout.has_value() ? d->layout->timeUnits : std::pair<TSyncFileTimeUnit, TSyncFileTimeUnit>{};
}

std::optional<std::pair<long long, long long>> TimeSyncFileChecker::lastEntry() const
{
    return d->layout.has_value() ? d->layout->lastEntry : std::nullopt;
}
