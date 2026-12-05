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

#include "stagewindow.h"

#include <QGuiApplication>
#include <QScreen>
#include <QShortcut>
#include <QWindow>
#include <QWindowStateChangeEvent>

using namespace Syntalos::P5;

StageWindow::StageWindow(QWebEngineProfile *profile, QWidget *parent)
    : WebWindow(profile, parent)
{
    // only for the window itself, a style sheet also applies to the dialogs it is the parent of
    setObjectName(QStringLiteral("p5Stage"));
    setStyleSheet(QStringLiteral("#p5Stage { background-color: black; }"));
    resize(800, 600);
    page()->setBackgroundColor(Qt::black);

    // The web view consumes all key events, so we need a shortcut to catch Esc before it does.
    // It is only active in fullscreen, so the sketch still receives Esc in a normal window.
    m_leaveFullscreen = new QShortcut(QKeySequence(Qt::Key_Escape), this);
    m_leaveFullscreen->setEnabled(false);
    connect(m_leaveFullscreen, &QShortcut::activated, this, &QWidget::showNormal);
}

void StageWindow::showOnScreen(bool fullscreen, const QString &screenName)
{
    QScreen *target = nullptr;
    if (!screenName.isEmpty()) {
        for (auto *screen : QGuiApplication::screens()) {
            if (screen->name() == screenName) {
                target = screen;
                break;
            }
        }
    }
    if (!target)
        target = QGuiApplication::primaryScreen();

    // we need a native window to assign a screen
    winId();
    if (target && windowHandle() && windowHandle()->screen() != target) {
        windowHandle()->setScreen(target);
        if (!fullscreen)
            move(target->availableGeometry().center() - rect().center());
    }

    if (fullscreen) {
        if (target)
            setGeometry(target->geometry());
        showFullScreen();
    } else {
        showNormal();
        fitToCanvas();
    }
    raise();
    activateWindow();
}

void StageWindow::setCanvasSize(const QSize &size)
{
    if (size.isEmpty() || size == m_canvasSize)
        return;
    m_canvasSize = size;
    if (isVisible())
        fitToCanvas();
}

void StageWindow::fitToCanvas()
{
    if (m_canvasSize.isEmpty() || isFullScreen() || isMaximized())
        return;

    // never grow beyond the usable screen area
    QSize target = m_canvasSize;
    const auto *scr = screen() ? screen() : QGuiApplication::primaryScreen();
    if (scr) {
        const auto avail = scr->availableGeometry().size() - QSize(40, 80);
        target = target.boundedTo(avail);
    }
    if (target != size())
        resize(target);
}

void StageWindow::changeEvent(QEvent *event)
{
    WebWindow::changeEvent(event);
    if (event->type() == QEvent::WindowStateChange) {
        // After leaving fullscreen, the window would keep the size of the screen. Other changes,
        // like a restore after minimizing, keep the size the user may have picked.
        const auto oldState = static_cast<QWindowStateChangeEvent *>(event)->oldState();
        if (oldState.testFlag(Qt::WindowFullScreen) && !isFullScreen())
            fitToCanvas();
        m_leaveFullscreen->setEnabled(isFullScreen());
        Q_EMIT fullscreenChanged(isFullScreen());
    }
}
