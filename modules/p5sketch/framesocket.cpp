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

#include "framesocket.h"

#include <QHostAddress>
#include <QUuid>
#include <QWebSocket>
#include <QWebSocketServer>

#include "frameconvert.h"
#include "framesocket-proto.h"

using namespace Syntalos;
using namespace Syntalos::P5;

FrameSocketServer::FrameSocketServer(QObject *parent)
    : QObject(parent)
{
}

FrameSocketServer::~FrameSocketServer()
{
    if (m_client)
        m_client->close();
}

std::expected<void, QString> FrameSocketServer::start()
{
    if (m_server)
        return {};

    auto server = std::make_unique<QWebSocketServer>(
        QStringLiteral("syntalos-p5sketch"),
        QWebSocketServer::NonSecureMode,
        this);
    if (!server->listen(QHostAddress::LocalHost, 0))
        return std::unexpected(server->errorString());

    m_server = server.release();
    m_token = QUuid::createUuid().toString(QUuid::WithoutBraces);
    connect(m_server, &QWebSocketServer::newConnection, this, &FrameSocketServer::onNewConnection);
    return {};
}

QUrl FrameSocketServer::url() const
{
    if (!m_server)
        return {};
    return QUrl(QStringLiteral("ws://127.0.0.1:%1/%2").arg(m_server->serverPort()).arg(m_token));
}

void FrameSocketServer::onNewConnection()
{
    while (m_server->hasPendingConnections()) {
        auto *socket = m_server->nextPendingConnection();

        // other programs on this computer can reach the port, but they do not know the token
        if (socket->requestUrl().path() != QLatin1Char('/') + m_token) {
            socket->close();
            socket->deleteLater();
            continue;
        }

        // only one page at a time, a new connection replaces the old one
        if (m_client) {
            m_client->close();
            m_client->deleteLater();
            m_client = nullptr;
        }

        m_client = socket;
        m_client->setParent(this);
        connect(m_client, &QWebSocket::binaryMessageReceived, this, &FrameSocketServer::onBinaryMessage);
        connect(m_client, &QWebSocket::bytesWritten, this, &FrameSocketServer::flush);
        connect(m_client, &QWebSocket::disconnected, this, [this, socket]() {
            if (m_client == socket) {
                m_client = nullptr;
                m_pending.clear();
            }
            socket->deleteLater();
        });
        m_formatWarned = false;
        m_malformedWarned = false;
    }
}

void FrameSocketServer::pushFrame(uint16_t portIndex, const Frame &frame)
{
    if (!m_client || frame.mat.empty())
        return;

    const auto width = static_cast<uint32_t>(frame.mat.cols);
    const auto height = static_cast<uint32_t>(frame.mat.rows);

    FrameMsgHeader hdr;
    hdr.msgType = static_cast<uint16_t>(FrameMsgType::TO_PAGE);
    hdr.portIndex = portIndex;
    hdr.index = frame.index;
    hdr.timeUsec = frame.time.count();
    hdr.width = width;
    hdr.height = height;

    QByteArray msg;
    msg.resize(static_cast<qsizetype>(FRAME_MSG_HEADER_SIZE + frameMsgPayloadSize(hdr)));
    writeFrameMsgHeader(msg.data(), hdr);

    // convert directly into the message buffer
    cv::Mat dst(
        static_cast<int>(height),
        static_cast<int>(width),
        CV_8UC4,
        reinterpret_cast<uint8_t *>(msg.data()) + FRAME_MSG_HEADER_SIZE);
    if (!convertToRgba(frame.mat, dst)) {
        if (!m_formatWarned) {
            m_formatWarned = true;
            Q_EMIT warning(QStringLiteral("Unsupported image format (type %1) on frame input, frames are ignored.")
                               .arg(frame.mat.type()));
        }
        return;
    }

    m_pending.insert(portIndex, msg);
    flush();
}

void FrameSocketServer::clearPending()
{
    m_pending.clear();
}

void FrameSocketServer::flush()
{
    // Never queue more data in the socket. While the previous frames are still being written,
    // we keep the latest ones, and bytesWritten() brings us back here.
    if (!m_client || m_pending.isEmpty() || m_client->bytesToWrite() > 0)
        return;

    for (const auto &msg : std::as_const(m_pending))
        m_client->sendBinaryMessage(msg);
    m_pending.clear();
}

void FrameSocketServer::onBinaryMessage(const QByteArray &message)
{
    const auto hdr = parseFrameMsgHeader(message.constData(), static_cast<size_t>(message.size()));
    if (!hdr || hdr->msgType != static_cast<uint16_t>(FrameMsgType::FROM_PAGE)) {
        if (!m_malformedWarned) {
            m_malformedWarned = true;
            Q_EMIT warning(QStringLiteral("Received a malformed frame message from the page."));
        }
        return;
    }

    const cv::Mat rgba(
        static_cast<int>(hdr->height),
        static_cast<int>(hdr->width),
        CV_8UC4,
        const_cast<char *>(message.constData()) + FRAME_MSG_HEADER_SIZE);
    cv::Mat bgr;
    cv::cvtColor(rgba, bgr, cv::COLOR_RGBA2BGR);
    Q_EMIT frameReceived(hdr->portIndex, bgr);
}
