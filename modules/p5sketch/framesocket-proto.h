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

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>

namespace Syntalos::P5
{

/**
 * Binary WebSocket protocol used to move pixel data between the worker and the Stage page.
 *
 * Every message consists of a fixed little-endian header followed by tightly packed
 * RGBA8 pixel data (row stride = width * 4).
 * stage/syntalos-bridge.js reads and writes the header fields at fixed byte offsets
 * (e.g. getUint32(24) for the width), the static_asserts below keep us in sync with it.
 * Frames from the page leave index and timeUsec at zero, the worker numbers and
 * timestamps them itself when they arrive.
 */

/// "S5P5" in little-endian byte order
constexpr uint32_t FRAME_MSG_MAGIC = 0x35503553;

enum class FrameMsgType : uint16_t {
    TO_PAGE = 1,   /// worker -> page (input frame for the sketch)
    FROM_PAGE = 2, /// page -> worker (captured canvas)
};

#pragma pack(push, 1)
struct FrameMsgHeader {
    uint32_t magic{FRAME_MSG_MAGIC};
    uint16_t msgType{0};   /// a FrameMsgType
    uint16_t portIndex{0}; /// position of the port in the module's port list, on both sides
    uint64_t index{0};     /// frame number, only on frames to the page
    int64_t timeUsec{0};   /// frame time, only on frames to the page
    uint32_t width{0};
    uint32_t height{0};
    uint32_t channels{4}; /// always 4 (RGBA)
};
#pragma pack(pop)

constexpr size_t FRAME_MSG_HEADER_SIZE = sizeof(FrameMsgHeader);
static_assert(FRAME_MSG_HEADER_SIZE == 36, "syntalos-bridge.js expects a 36 byte header");
static_assert(offsetof(FrameMsgHeader, magic) == 0);
static_assert(offsetof(FrameMsgHeader, msgType) == 4);
static_assert(offsetof(FrameMsgHeader, portIndex) == 6);
static_assert(offsetof(FrameMsgHeader, index) == 8);
static_assert(offsetof(FrameMsgHeader, timeUsec) == 16);
static_assert(offsetof(FrameMsgHeader, width) == 24);
static_assert(offsetof(FrameMsgHeader, height) == 28);
static_assert(offsetof(FrameMsgHeader, channels) == 32);
static_assert(std::endian::native == std::endian::little, "The frame protocol assumes a little-endian host");

/**
 * @brief Payload size in bytes described by a header.
 */
constexpr size_t frameMsgPayloadSize(const FrameMsgHeader &hdr)
{
    return static_cast<size_t>(hdr.width) * static_cast<size_t>(hdr.height) * static_cast<size_t>(hdr.channels);
}

/**
 * @brief Write a header to the start of a message buffer.
 */
inline void writeFrameMsgHeader(void *dst, const FrameMsgHeader &hdr)
{
    std::memcpy(dst, &hdr, FRAME_MSG_HEADER_SIZE);
}

/**
 * @brief Parse and validate a message header.
 *
 * @return The header, or std::nullopt if the message is malformed or its size does not match the header.
 */
inline std::optional<FrameMsgHeader> parseFrameMsgHeader(const void *data, size_t size)
{
    if (size < FRAME_MSG_HEADER_SIZE)
        return std::nullopt;

    FrameMsgHeader hdr;
    std::memcpy(&hdr, data, FRAME_MSG_HEADER_SIZE);
    if (hdr.magic != FRAME_MSG_MAGIC)
        return std::nullopt;
    if (hdr.channels != 4 || hdr.width == 0 || hdr.height == 0)
        return std::nullopt;
    if (hdr.width > 16384 || hdr.height > 16384)
        return std::nullopt;
    if (size != FRAME_MSG_HEADER_SIZE + frameMsgPayloadSize(hdr))
        return std::nullopt;

    return hdr;
}

} // namespace Syntalos::P5
