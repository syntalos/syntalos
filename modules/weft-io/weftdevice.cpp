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

#include "weftdevice.h"

#include <QSerialPortInfo>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

namespace Syntalos
{

static constexpr size_t TX_QUEUE_LIMIT = 256 * 1024;

WeftDevice::WeftDevice()
{
    weft_decoder_init(&m_dec);
}

WeftDevice::~WeftDevice()
{
    close();
}

std::vector<WeftDevice::PortInfo> WeftDevice::availableDevices()
{
    std::vector<PortInfo> result;
    for (const auto &port : QSerialPortInfo::availablePorts()) {
        const bool idMatch = port.hasVendorIdentifier() && port.vendorIdentifier() == WEFT_USB_VID
                             && port.hasProductIdentifier() && port.productIdentifier() == WEFT_USB_PID;
        const bool nameMatch = port.description().contains(QStringLiteral("Weft"), Qt::CaseInsensitive);
        if (!nameMatch && !idMatch)
            continue;
        // the Pico SDK's CDC product ID is shared with other Pico projects, so the
        // product string decides; udev turns spaces into underscores
        if (!nameMatch)
            continue;
        result.push_back(PortInfo{port.systemLocation(), port.serialNumber(), port.description()});
    }
    return result;
}

QString WeftDevice::findDevicePath(const QString &serial, const QString &fallbackPath)
{
    const auto devices = availableDevices();
    if (!serial.isEmpty()) {
        for (const auto &d : devices) {
            if (d.serial.compare(serial, Qt::CaseInsensitive) == 0)
                return d.path;
        }
    }
    if (!fallbackPath.isEmpty()) {
        for (const auto &d : devices) {
            if (d.path == fallbackPath)
                return d.path;
        }
    }
    return QString();
}

QString WeftDevice::errorName(uint8_t code)
{
    switch (code) {
    case WEFT_ERR_OK:
        return QStringLiteral("OK");
    case WEFT_ERR_BAD_PIN:
        return QStringLiteral("invalid or reserved pin");
    case WEFT_ERR_BAD_MODE:
        return QStringLiteral("mode not supported on this pin");
    case WEFT_ERR_PIN_NOT_OUTPUT:
        return QStringLiteral("pin is not a digital output");
    case WEFT_ERR_PIN_NOT_PWM:
        return QStringLiteral("pin is not a PWM output");
    case WEFT_ERR_PIN_NOT_ADC:
        return QStringLiteral("pin has no ADC channel");
    case WEFT_ERR_BAD_RATE:
        return QStringLiteral("sampling rate out of range");
    case WEFT_ERR_PWM_SLICE_CONFLICT:
        return QStringLiteral("PWM frequency conflicts with another pin on the same slice");
    case WEFT_ERR_NO_ALARM_SLOT:
        return QStringLiteral("too many concurrent pulses / scheduled actions");
    case WEFT_ERR_BAD_LENGTH:
        return QStringLiteral("bad message length");
    case WEFT_ERR_UNKNOWN_TYPE:
        return QStringLiteral("unknown message type");
    case WEFT_ERR_NOT_SUPPORTED:
        return QStringLiteral("not supported");
    case WEFT_ERR_BUSY:
        return QStringLiteral("device busy");
    case WEFT_ERR_BAD_VALUE:
        return QStringLiteral("bad value");
    default:
        return QStringLiteral("error %1").arg(code);
    }
}

QString WeftDevice::typeName(uint8_t type)
{
    switch (type) {
    case WEFT_MSG_IDENT_REQ:
        return QStringLiteral("IDENT_REQ");
    case WEFT_MSG_RESET:
        return QStringLiteral("RESET");
    case WEFT_MSG_SET_PIN_MODE:
        return QStringLiteral("SET_PIN_MODE");
    case WEFT_MSG_SET_ADC:
        return QStringLiteral("SET_ADC");
    case WEFT_MSG_WRITE_DIGITAL:
        return QStringLiteral("WRITE_DIGITAL");
    case WEFT_MSG_WRITE_PWM:
        return QStringLiteral("WRITE_PWM");
    case WEFT_MSG_PULSE_DIGITAL:
        return QStringLiteral("PULSE_DIGITAL");
    case WEFT_MSG_PULSE_PWM:
        return QStringLiteral("PULSE_PWM");
    case WEFT_MSG_READ_ANALOG_ONCE:
        return QStringLiteral("READ_ANALOG_ONCE");
    case WEFT_MSG_PING:
        return QStringLiteral("PING");
    case WEFT_MSG_STREAM_START:
        return QStringLiteral("STREAM_START");
    case WEFT_MSG_STREAM_STOP:
        return QStringLiteral("STREAM_STOP");
    case WEFT_MSG_READ_DIGITAL_ONCE:
        return QStringLiteral("READ_DIGITAL_ONCE");
    case WEFT_MSG_REBOOT_BOOTSEL:
        return QStringLiteral("REBOOT_BOOTSEL");
    case WEFT_MSG_IDENT_REPLY:
        return QStringLiteral("IDENT_REPLY");
    case WEFT_MSG_ACK:
        return QStringLiteral("ACK");
    case WEFT_MSG_NACK:
        return QStringLiteral("NACK");
    case WEFT_MSG_DIGITAL_EVENT:
        return QStringLiteral("DIGITAL_EVENT");
    case WEFT_MSG_ADC_BLOCK:
        return QStringLiteral("ADC_BLOCK");
    case WEFT_MSG_ADC_ONCE:
        return QStringLiteral("ADC_ONCE");
    case WEFT_MSG_PONG:
        return QStringLiteral("PONG");
    case WEFT_MSG_LOG:
        return QStringLiteral("LOG");
    case WEFT_MSG_EVENT_OVERFLOW:
        return QStringLiteral("EVENT_OVERFLOW");
    default:
        return QStringLiteral("0x%1").arg(type, 2, 16, QLatin1Char('0'));
    }
}

bool WeftDevice::open(const QString &path, QString *error)
{
    close();

    const auto pathBytes = path.toLocal8Bit();
    int fd = ::open(pathBytes.constData(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (error)
            *error = QStringLiteral("Unable to open %1: %2").arg(path, QString::fromLocal8Bit(strerror(errno)));
        return false;
    }

    // exclusive access: anybody else (e.g. ModemManager) may not have it open
    if (ioctl(fd, TIOCEXCL) != 0) {
        if (error)
            *error = QStringLiteral("Unable to get exclusive access to %1: %2")
                         .arg(path, QString::fromLocal8Bit(strerror(errno)));
        ::close(fd);
        return false;
    }

    struct termios tio;
    if (tcgetattr(fd, &tio) != 0) {
        if (error)
            *error = QStringLiteral("Unable to read terminal settings of %1: %2")
                         .arg(path, QString::fromLocal8Bit(strerror(errno)));
        ::close(fd);
        return false;
    }
    cfmakeraw(&tio);
    tio.c_cflag |= CLOCAL | CREAD | HUPCL; // HUPCL: dropping DTR on close resets the board
    tio.c_cc[VMIN] = 0;
    tio.c_cc[VTIME] = 0;
    cfsetspeed(&tio, B115200); // irrelevant for USB CDC, but keep the settings sane
    if (tcsetattr(fd, TCSANOW, &tio) != 0) {
        if (error)
            *error = QStringLiteral("Unable to configure %1: %2").arg(path, QString::fromLocal8Bit(strerror(errno)));
        ::close(fd);
        return false;
    }
    tcflush(fd, TCIOFLUSH);

    m_fd = fd;
    m_tx.clear();
    m_txOff = 0;
    weft_decoder_init(&m_dec);
    return true;
}

void WeftDevice::close()
{
    if (m_fd < 0)
        return;
    ::close(m_fd);
    m_fd = -1;
    m_tx.clear();
    m_txOff = 0;
}

uint8_t WeftDevice::nextSeq()
{
    return ++m_seq;
}

bool WeftDevice::send(uint8_t type, uint8_t seq, const void *payload, uint16_t len, QString *error)
{
    if (m_fd < 0) {
        if (error)
            *error = QStringLiteral("Device is not open");
        return false;
    }
    if (m_tx.size() - m_txOff > TX_QUEUE_LIMIT) {
        if (error)
            *error = QStringLiteral("Device is not accepting data (transmit queue full)");
        return false;
    }

    // compact the queue occasionally
    if (m_txOff > 0 && m_txOff == m_tx.size()) {
        m_tx.clear();
        m_txOff = 0;
    } else if (m_txOff > 4096) {
        m_tx.erase(m_tx.begin(), m_tx.begin() + static_cast<std::ptrdiff_t>(m_txOff));
        m_txOff = 0;
    }

    const size_t oldSize = m_tx.size();
    const size_t maxSize = WEFT_ENCODED_MAX(static_cast<size_t>(len));
    m_tx.resize(oldSize + maxSize);
    const size_t n = weft_frame_encode(m_tx.data() + oldSize, maxSize, type, seq, payload, len);
    if (n == 0) {
        m_tx.resize(oldSize);
        if (error)
            *error = QStringLiteral("Unable to encode message (payload too large)");
        return false;
    }
    m_tx.resize(oldSize + n);
    return flushTx(error);
}

bool WeftDevice::flushTx(QString *error)
{
    while (m_txOff < m_tx.size()) {
        const ssize_t w = ::write(m_fd, m_tx.data() + m_txOff, m_tx.size() - m_txOff);
        if (w < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return false;
            if (errno == EINTR)
                continue;
            if (error)
                *error = QStringLiteral("Write error: %1").arg(QString::fromLocal8Bit(strerror(errno)));
            return false;
        }
        m_txOff += static_cast<size_t>(w);
    }
    m_tx.clear();
    m_txOff = 0;
    return true;
}

void WeftDevice::collectFrame(std::vector<WeftFrame> &frames)
{
    WeftFrame f;
    f.type = m_dec.type;
    f.seq = m_dec.seq;
    f.payload.assign(m_dec.payload, m_dec.payload + m_dec.len);
    frames.push_back(std::move(f));
}

bool WeftDevice::pump(std::vector<WeftFrame> &frames, QString *error)
{
    uint8_t buf[4096];
    for (;;) {
        const ssize_t n = ::read(m_fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            if (errno == EINTR)
                continue;
            if (error)
                *error = QStringLiteral("Read error: %1").arg(QString::fromLocal8Bit(strerror(errno)));
            return false;
        }
        if (n == 0)
            break;
        for (ssize_t i = 0; i < n; i++) {
            if (weft_decoder_push(&m_dec, buf[i]))
                collectFrame(frames);
        }
        if (static_cast<size_t>(n) < sizeof(buf))
            break;
    }
    return true;
}

std::optional<WeftFrame> WeftDevice::request(
    uint8_t type,
    const void *payload,
    uint16_t len,
    std::initializer_list<uint8_t> replyTypes,
    int timeoutMs,
    QString *error,
    std::vector<WeftFrame> *others)
{
    const uint8_t seq = nextSeq();
    if (!send(type, seq, payload, len, error)) {
        if (error && error->isEmpty())
            *error = QStringLiteral("Unable to send %1").arg(typeName(type));
        if (!txPending())
            return std::nullopt;
    }

    using clock = std::chrono::steady_clock;
    const auto deadline = clock::now() + std::chrono::milliseconds(timeoutMs);
    std::vector<WeftFrame> frames;
    for (;;) {
        const auto now = clock::now();
        if (now >= deadline)
            break;
        const int remaining = static_cast<int>(
                                  std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count())
                              + 1;

        struct pollfd pfd;
        pfd.fd = m_fd;
        pfd.events = POLLIN | (txPending() ? POLLOUT : 0);
        pfd.revents = 0;
        const int r = ::poll(&pfd, 1, remaining);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            if (error)
                *error = QStringLiteral("poll() failed: %1").arg(QString::fromLocal8Bit(strerror(errno)));
            return std::nullopt;
        }
        if (r == 0)
            continue;
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            if (error)
                *error = QStringLiteral("Device disconnected");
            return std::nullopt;
        }
        if (pfd.revents & POLLOUT)
            flushTx(error);
        if (pfd.revents & POLLIN) {
            frames.clear();
            if (!pump(frames, error))
                return std::nullopt;
            for (auto &f : frames) {
                bool wanted = false;
                for (const auto rt : replyTypes) {
                    if (f.type == rt) {
                        wanted = true;
                        break;
                    }
                }
                // NACKs always refer to our request via the sequence number
                if ((wanted || f.type == WEFT_MSG_NACK) && f.seq == seq) {
                    if (error)
                        error->clear();
                    return f;
                }
                if (others)
                    others->push_back(std::move(f));
            }
        }
    }

    if (error)
        *error = QStringLiteral("No reply to %1 within %2 ms").arg(typeName(type)).arg(timeoutMs);
    return std::nullopt;
}

bool WeftDevice::requestAck(
    uint8_t type,
    const void *payload,
    uint16_t len,
    int timeoutMs,
    QString *error,
    std::vector<WeftFrame> *others)
{
    const auto reply = request(type, payload, len, {WEFT_MSG_ACK, WEFT_MSG_NACK}, timeoutMs, error, others);
    if (!reply.has_value())
        return false;
    if (reply->type == WEFT_MSG_NACK) {
        weft_msg_nack nack;
        if (error) {
            if (reply->as(nack))
                *error = QStringLiteral("%1 rejected: %2").arg(typeName(type), errorName(nack.error));
            else
                *error = QStringLiteral("%1 rejected").arg(typeName(type));
        }
        return false;
    }
    return true;
}

} // namespace Syntalos
