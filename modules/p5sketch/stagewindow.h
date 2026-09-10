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

#include "webwindow.h"

class QShortcut;

namespace Syntalos::P5
{

/**
 * @brief Top-level window showing the running sketch.
 */
class StageWindow : public WebWindow
{
    Q_OBJECT
public:
    explicit StageWindow(QWebEngineProfile *profile, QWidget *parent = nullptr);

    /**
     * @brief Show the window, optionally fullscreen on the screen with the given name.
     */
    void showOnScreen(bool fullscreen, const QString &screenName);

    /**
     * @brief Set the size of the sketch canvas, the (non-fullscreen) window is resized to fit it.
     */
    void setCanvasSize(const QSize &size);

signals:
    void fullscreenChanged(bool fullscreen);

protected:
    void changeEvent(QEvent *event) override;

private:
    void fitToCanvas();

    QShortcut *m_leaveFullscreen;
    QSize m_canvasSize;
};

} // namespace Syntalos::P5
