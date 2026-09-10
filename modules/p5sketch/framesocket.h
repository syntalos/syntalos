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

#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QUrl>
#include <expected>
#include <opencv2/core.hpp>
#include <syntalos-datactl>

class QWebSocket;
class QWebSocketServer;

namespace Syntalos::P5
{

/**
 * @brief Local WebSocket server that moves pixel data between the worker and the Stage page.
 *
 * Frames pushed with pushFrame() are converted to RGBA and sent to the page right away.
 * While the previous ones are still being written, only the latest frame per port is kept
 * for later. How often frames arrive is limited by the throttle of the input ports.
 * Frames the page sends back (captured canvas) are converted to BGR and emitted via
 * frameReceived().
 */
class FrameSocketServer : public QObject
{
    Q_OBJECT
public:
    explicit FrameSocketServer(QObject *parent = nullptr);
    ~FrameSocketServer() override;

    std::expected<void, QString> start();

    /**
     * @brief Address the page connects to.
     *
     * It contains a secret, so nothing but our own page can connect.
     */
    QUrl url() const;

    /**
     * @brief Queue a frame for the page. Only the latest frame per port is kept.
     */
    void pushFrame(uint16_t portIndex, const Frame &frame);

    /**
     * @brief Drop all queued frames.
     */
    void clearPending();

signals:
    /**
     * @brief A frame captured by the page has arrived.
     * @param portIndex output port index as sent by the page
     * @param bgr the image, as CV_8UC3
     */
    void frameReceived(uint16_t portIndex, const cv::Mat &bgr);

    /**
     * @brief Something the user should know about, reported once per page connection.
     */
    void warning(const QString &message);

private:
    void onNewConnection();
    void onBinaryMessage(const QByteArray &message);
    void flush();

    QWebSocketServer *m_server{nullptr};
    QWebSocket *m_client{nullptr};
    QString m_token;
    QHash<uint16_t, QByteArray> m_pending;
    bool m_formatWarned{false};
    bool m_malformedWarned{false};
};

} // namespace Syntalos::P5
