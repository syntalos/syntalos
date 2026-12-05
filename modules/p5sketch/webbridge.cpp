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

#include "webbridge.h"

#include <QDateTime>
#include <QGuiApplication>
#include <QScreen>

#include "assetmanager.h"
#include "framesocket.h"
#include "p5module.h"
#include "stagewindow.h"

using namespace Syntalos;
using namespace Syntalos::P5;

PageBridge::PageBridge(QObject *parent)
    : QObject(parent)
{
}

bool PageBridge::event(QEvent *event)
{
    if (event->type() == QEvent::DeferredDelete)
        return true;
    return QObject::event(event);
}

StageBridge::StageBridge(P5SketchModule *mod)
    : PageBridge(mod),
      m_mod(mod)
{
}

bool StageBridge::isRunning() const
{
    return m_running;
}

QVariantList StageBridge::ports() const
{
    return SketchSettings::portsToVariant(m_mod->settings().ports);
}

QVariantMap StageBridge::timeAnchor() const
{
    return m_timeAnchor;
}

QVariantMap StageBridge::options() const
{
    return SketchSettings::optionsToVariant(m_mod->settings().options);
}

QString StageBridge::frameSocketUrl() const
{
    return m_mod->frameSocket()->url().toString();
}

QVariantMap StageBridge::inputMetadata() const
{
    return m_inputMetadata;
}

void StageBridge::setInputMetadata(const QVariantMap &metadata)
{
    m_inputMetadata = metadata;
    Q_EMIT inputMetadataChanged();
}

void StageBridge::setRunning(bool running)
{
    if (m_running == running)
        return;
    m_running = running;
    Q_EMIT runningChanged(running);
}

void StageBridge::setTimeAnchor(double masterUsec)
{
    // the page uses the wall-clock time to correct for the delivery delay
    m_timeAnchor = {
        {QStringLiteral("masterUsec"), masterUsec                                              },
        {QStringLiteral("sentMsec"),   static_cast<double>(QDateTime::currentMSecsSinceEpoch())},
    };
    Q_EMIT timeAnchorChanged(m_timeAnchor);
}

void StageBridge::send(const QString &portId, const QVariant &value, bool withTime)
{
    m_mod->sendFromSketch(portId, value, withTime);
}

void StageBridge::setColumns(int revision, const QString &portId, const QStringList &columns)
{
    m_mod->setColumnsFromSketch(revision, portId, columns);
}

void StageBridge::sketchReady(int revision, int width, int height, int pixelWidth, int pixelHeight)
{
    m_mod->onSketchReady(revision, QSize(width, height), QSize(pixelWidth, pixelHeight));
}

void StageBridge::sketchError(int revision, const QString &message, int line)
{
    m_mod->onSketchError(revision, message, line);
}

void StageBridge::canvasResized(int revision, int width, int height, int pixelWidth, int pixelHeight)
{
    m_mod->onCanvasResized(revision, QSize(width, height), QSize(pixelWidth, pixelHeight));
}

void StageBridge::log(const QString &level, const QString &message, int line)
{
    m_mod->appendConsole(level, message, line, QStringLiteral("sketch.js"));
}

StudioBridge::StudioBridge(P5SketchModule *mod)
    : PageBridge(mod),
      m_mod(mod)
{
    connect(qGuiApp, &QGuiApplication::screenAdded, this, &StudioBridge::screensChanged);
    connect(qGuiApp, &QGuiApplication::screenRemoved, this, &StudioBridge::screensChanged);
    connect(m_mod->assets(), &AssetManager::statusChanged, this, &StudioBridge::assetsStatusChanged);
}

QString StudioBridge::sketch() const
{
    return m_mod->settings().sketch;
}

QVariantList StudioBridge::ports() const
{
    return SketchSettings::portsToVariant(m_mod->settings().ports);
}

QVariantMap StudioBridge::options() const
{
    return SketchSettings::optionsToVariant(m_mod->settings().options);
}

QString StudioBridge::sketchFilesPath() const
{
    return m_mod->sketchFilesPath();
}

QString StudioBridge::mediaAccess() const
{
    return mediaAccessName(m_mod->mediaAccess());
}

bool StudioBridge::runActive() const
{
    return m_mod->runActive();
}

QString StudioBridge::moduleState() const
{
    return QString::fromStdString(toString(m_mod->state()));
}

QString StudioBridge::assetsStatus() const
{
    return m_mod->assets()->statusString();
}

QStringList StudioBridge::inputTypes() const
{
    return SketchSettings::allowedInputTypeNames();
}

QStringList StudioBridge::outputTypes() const
{
    return SketchSettings::allowedOutputTypeNames();
}

QStringList StudioBridge::screens() const
{
    QStringList names;
    for (const auto *screen : QGuiApplication::screens())
        names << screen->name();
    return names;
}

bool StudioBridge::stageFullscreen() const
{
    return m_mod->stage() && m_mod->stage()->isFullScreen();
}

QString StudioBridge::p5Version() const
{
    return m_mod->assets()->libVersion(QStringLiteral("p5"));
}

bool StudioBridge::portEditsPending() const
{
    return m_portEditsPending;
}

void StudioBridge::appendConsole(const QString &level, const QString &text, int line, const QString &source)
{
    constexpr qsizetype MAX_HISTORY = 500; // as many lines as the Studio console shows

    m_consoleHistory.append(QVariant(QVariantList{level, text, line, source}));
    if (m_consoleHistory.size() > MAX_HISTORY)
        m_consoleHistory.removeFirst();
    Q_EMIT consoleMessage(level, text, line, source);
}

QVariantList StudioBridge::consoleHistory() const
{
    return m_consoleHistory;
}

void StudioBridge::setSketch(const QString &source)
{
    m_mod->setSketch(source);
}

void StudioBridge::play()
{
    m_mod->playSketch();
}

void StudioBridge::autoRefresh()
{
    m_mod->autoRefreshSketch();
}

void StudioBridge::stopSketch()
{
    m_mod->stopSketch();
}

QString StudioBridge::applyPorts(const QVariantList &ports)
{
    const auto result = SketchSettings::portsFromVariant(ports).and_then([this](const QList<PortDef> &defs) {
        return m_mod->applyPorts(defs);
    });
    return result ? QString() : result.error();
}

void StudioBridge::setPortEditsPending(bool pending)
{
    m_portEditsPending = pending;
}

void StudioBridge::setOptions(const QVariantMap &options)
{
    m_mod->setOptions(SketchSettings::optionsFromVariant(options, m_mod->settings().options));
}

void StudioBridge::setMediaAccess(const QString &access)
{
    m_mod->setMediaAccess(mediaAccessFromName(access));
}

void StudioBridge::downloadAssets()
{
    m_mod->assets()->startDownload();
}

void StudioBridge::showStage()
{
    m_mod->showStage(m_mod->settings().options.fullscreen);
}

void StudioBridge::setStageFullscreen(bool fullscreen)
{
    m_mod->showStage(fullscreen);
}

void StudioBridge::openSketchFiles()
{
    m_mod->openSketchFiles();
}
