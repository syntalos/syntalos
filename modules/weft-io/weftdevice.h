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
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <optional>
#include <vector>

#include "weft_frame.h"
#include "weft_protocol.h"

namespace Syntalos
{

/**
 * @brief One decoded Weft frame.
 */
struct WeftFrame {
    uint8_t type{0};
    uint8_t seq{0};
    std::vector<uint8_t> payload;

    /** Copy the payload into a fixed-layout message struct; false if it is too short. */
    template<typename T>
    bool as(T &out) const
    {
        if (payload.size() < sizeof(T))
            return false;
        std::memcpy(&out, payload.data(), sizeof(T));
        return true;
    }
};

/**
 * @brief Serial (USB CDC) connection to a Weft board, using raw POSIX I/O.
 *
 * The file descriptor is non-blocking and meant to be driven from a poll() loop:
 * pump() reads and decodes whatever is available, flushTx() pushes queued output.
 * request() is a convenience for the setup phase, where waiting for a reply is fine.
 */
class WeftDevice
{
public:
    struct PortInfo {
        QString path;
        QString serial;
        QString description;
    };

    WeftDevice();
    ~WeftDevice();
    WeftDevice(const WeftDevice &) = delete;
    WeftDevice &operator=(const WeftDevice &) = delete;

    /** All connected Weft boards. */
    static std::vector<PortInfo> availableDevices();

    /** Resolve a device path by USB serial number, falling back to a stored path. */
    static QString findDevicePath(const QString &serial, const QString &fallbackPath);

    static QString errorName(uint8_t code);
    static QString typeName(uint8_t type);

    bool open(const QString &path, QString *error);
    void close();
    bool isOpen() const
    {
        return m_fd >= 0;
    }
    int fd() const
    {
        return m_fd;
    }

    uint8_t nextSeq();

    /** Queue a frame and try to write it immediately. */
    bool send(uint8_t type, uint8_t seq, const void *payload, uint16_t len, QString *error = nullptr);

    /** Write queued output; returns true once the queue is empty. */
    bool flushTx(QString *error = nullptr);
    bool txPending() const
    {
        return m_txOff < m_tx.size();
    }

    /** Read available bytes and append decoded frames; false on a fatal I/O error. */
    bool pump(std::vector<WeftFrame> &frames, QString *error = nullptr);

    /**
     * Send a request and wait for a reply of one of the given types with the same
     * sequence number. Unrelated frames received meanwhile are appended to @p others.
     */
    std::optional<WeftFrame> request(
        uint8_t type,
        const void *payload,
        uint16_t len,
        std::initializer_list<uint8_t> replyTypes,
        int timeoutMs,
        QString *error,
        std::vector<WeftFrame> *others = nullptr);

    /** request() expecting ACK; a NACK or timeout yields false and a descriptive error. */
    bool requestAck(
        uint8_t type,
        const void *payload,
        uint16_t len,
        int timeoutMs,
        QString *error,
        std::vector<WeftFrame> *others = nullptr);

    uint32_t crcErrors() const
    {
        return m_dec.crc_errors;
    }

private:
    void collectFrame(std::vector<WeftFrame> &frames);

    int m_fd{-1};
    uint8_t m_seq{0};
    weft_decoder m_dec;
    std::vector<uint8_t> m_tx;
    size_t m_txOff{0};
};

} // namespace Syntalos
