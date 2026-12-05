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

#include "webwindow.h"

#include <QCloseEvent>
#include <QDesktopServices>
#include <QMenu>
#include <QVBoxLayout>
#include <QWebEngineView>

#include "schemehandler.h"

using namespace Syntalos::P5;

ConsolePage::ConsolePage(QWebEngineProfile *profile, QObject *parent)
    : QWebEnginePage(profile, parent)
{
}

void ConsolePage::setOpenWebLinks(bool open)
{
    m_openWebLinks = open;
}

void ConsolePage::javaScriptConsoleMessage(
    JavaScriptConsoleMessageLevel level,
    const QString &message,
    int lineNumber,
    const QString &sourceID)
{
    QString levelStr;
    switch (level) {
    case InfoMessageLevel:
        levelStr = QStringLiteral("info");
        break;
    case WarningMessageLevel:
        levelStr = QStringLiteral("warning");
        break;
    case ErrorMessageLevel:
        levelStr = QStringLiteral("error");
        break;
    }
    Q_EMIT consoleMessage(levelStr, message, lineNumber, sourceID);
}

bool ConsolePage::acceptNavigationRequest(const QUrl &url, NavigationType type, bool isMainFrame)
{
    if (!isMainFrame || url.scheme() == QLatin1StringView(SyP5SchemeHandler::SCHEME))
        return QWebEnginePage::acceptNavigationRequest(url, type, isMainFrame);

    // our windows only ever show our own pages, links to the web belong into the browser
    if (m_openWebLinks && type == NavigationTypeLinkClicked && (url.scheme() == u"https" || url.scheme() == u"http"))
        QDesktopServices::openUrl(url);
    return false;
}

WebWindow::WebWindow(QWebEngineProfile *profile, QWidget *parent)
    : QWidget(parent, Qt::Window)
{
    m_page = new ConsolePage(profile, this);
    m_view = new QWebEngineView(this);
    m_view->setPage(m_page);
    m_view->setContextMenuPolicy(Qt::NoContextMenu);

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(m_view);
}

ConsolePage *WebWindow::replacePage()
{
    auto *old = std::exchange(m_page, new ConsolePage(m_page->profile(), this));
    m_page->setBackgroundColor(old->backgroundColor());
    auto *channel = old->webChannel();
    old->setWebChannel(nullptr);
    m_page->setWebChannel(channel);
    m_view->setPage(m_page);

    // Not deleteLater(): a nested event loop, like the one prepare() waits in, would keep the
    // old page running, with whatever it was allowed to use.
    delete old;
    return m_page;
}

QWebEngineView *WebWindow::view() const
{
    return m_view;
}

ConsolePage *WebWindow::page() const
{
    return m_page;
}

void WebWindow::enableEditContextMenu()
{
    m_view->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_view, &QWidget::customContextMenuRequested, this, [this](const QPoint &pos) {
        QMenu menu;
        menu.addAction(m_page->action(QWebEnginePage::Undo));
        menu.addAction(m_page->action(QWebEnginePage::Redo));
        menu.addSeparator();
        menu.addAction(m_page->action(QWebEnginePage::Cut));
        menu.addAction(m_page->action(QWebEnginePage::Copy));
        menu.addAction(m_page->action(QWebEnginePage::Paste));
        menu.addSeparator();
        menu.addAction(m_page->action(QWebEnginePage::SelectAll));
        menu.exec(m_view->mapToGlobal(pos));
    });
}

void WebWindow::closeEvent(QCloseEvent *event)
{
    event->ignore();
    Q_EMIT closeRequested();
}
