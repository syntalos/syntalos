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

#include <QWebEnginePage>
#include <QWidget>

class QWebEngineProfile;
class QWebEngineView;

namespace Syntalos::P5
{

/**
 * @brief Web page that forwards JavaScript console output and opens web links in the browser.
 */
class ConsolePage : public QWebEnginePage
{
    Q_OBJECT
public:
    explicit ConsolePage(QWebEngineProfile *profile, QObject *parent = nullptr);

    /**
     * @brief Open web links the user clicks in the page in their browser.
     */
    void setOpenWebLinks(bool open);

signals:
    void consoleMessage(const QString &level, const QString &message, int lineNumber, const QString &sourceId);

protected:
    void javaScriptConsoleMessage(
        JavaScriptConsoleMessageLevel level,
        const QString &message,
        int lineNumber,
        const QString &sourceID) override;
    bool acceptNavigationRequest(const QUrl &url, NavigationType type, bool isMainFrame) override;

private:
    bool m_openWebLinks{false};
};

/**
 * @brief Top-level window showing one of the module's web pages.
 *
 * The worker owns the window. Closing it is only a request, see closeRequested().
 */
class WebWindow : public QWidget
{
    Q_OBJECT
public:
    explicit WebWindow(QWebEngineProfile *profile, QWidget *parent = nullptr);

    QWebEngineView *view() const;
    ConsolePage *page() const;

    /**
     * @brief Offer a context menu with the clipboard and undo actions.
     */
    void enableEditContextMenu();

    /**
     * @brief Replace the page with a fresh one, which forgets the permissions the old one was given.
     *
     * The web channel and the background color carry over. The old page is deleted right away,
     * so this must not be called from one of its signals.
     */
    ConsolePage *replacePage();

signals:
    /**
     * @brief The user tried to close the window.
     *
     * The window stays open, whoever owns it decides whether to hide it.
     */
    void closeRequested();

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    QWebEngineView *m_view;
    ConsolePage *m_page;
};

} // namespace Syntalos::P5
