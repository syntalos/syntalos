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

#include "p5module.h"

#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QMessageBox>
#include <QSocketNotifier>
#include <QWebChannel>
#include <QWebEngineProfile>
#include <QWebEngineSettings>
#include <QWebEngineView>
#include <algorithm>
#include <csignal>

#include "assetmanager.h"
#include "dataconvert.h"
#include "framesocket.h"
#include "schemehandler.h"
#include "stagewindow.h"
#include "webbridge.h"

using namespace Syntalos;
using namespace Syntalos::P5;

SY_DEFINE_LOG_CATEGORY(logP5, "p5sketch");

static QByteArray readModuleFile(const QString &moduleDir, const QString &relPath)
{
    QFile f(QDir(moduleDir).filePath(relPath));
    if (!f.open(QIODevice::ReadOnly)) {
        SY_LOG_ERROR(logP5, "Unable to read {}: {}", f.fileName().toStdString(), f.errorString().toStdString());
        return {};
    }
    return f.readAll();
}

P5SketchModule::P5SketchModule(SyntalosLink *slink, const QString &moduleDir, QObject *parent)
    : QObject(parent),
      SyntalosLinkModule(slink),
      m_link(slink),
      m_moduleDir(moduleDir)
{
    m_settings = SketchSettings::defaults(
        QString::fromUtf8(readModuleFile(m_moduleDir, QStringLiteral("stage/default-sketch.js"))));

    const auto manifest = AssetManager::loadManifest(QDir(m_moduleDir).filePath(QStringLiteral("assets.toml")));
    if (!manifest)
        SY_LOG_ERROR(logP5, "{}", manifest.error().toStdString());
    m_assets = new AssetManager(manifest.value_or(QList<WebAsset>{}), this);
    m_frameSocket = new FrameSocketServer(this);
    m_stageBridge = new StageBridge(this);
    m_studioBridge = new StudioBridge(this);

    connect(m_assets, &AssetManager::downloadProgress, this, &P5SketchModule::logInfo);
    connect(m_assets, &AssetManager::downloadFailed, this, [this](const QString &error) {
        logError(error);
        logInfo(m_assets->manualInstructions());
    });
    connect(m_assets, &AssetManager::statusChanged, this, [this](AssetManager::Status status) {
        if (status != AssetManager::Status::READY)
            return;

        // Downloaded by us or another instance of the module, or put in place by hand. The pages
        // failed to load their scripts before, so they have to be loaded again.
        logInfo(QStringLiteral("p5.js and the editor are available now."));
        if (m_studio)
            m_studio->view()->reload();
        if (m_stageState != StageState::BLANK)
            refreshSketch();
        else if (m_stage && m_stage->isVisible())
            loadSketch();
    });

    connect(m_frameSocket, &FrameSocketServer::frameReceived, this, &P5SketchModule::onFrameFromSketch);
    connect(m_frameSocket, &FrameSocketServer::warning, this, &P5SketchModule::logWarning);
    if (const auto started = m_frameSocket->start(); !started)
        logError(QStringLiteral("Video frames can not be exchanged with the sketch: %1").arg(started.error()));

    m_anchorTimer.setInterval(1000);
    connect(&m_anchorTimer, &QTimer::timeout, this, &P5SketchModule::sendTimeAnchor);

    // even a busy sketch answers between two frames, so this is more than enough
    m_stageWatchdog.setSingleShot(true);
    m_stageWatchdog.setInterval(2000);
    connect(&m_stageWatchdog, &QTimer::timeout, this, &P5SketchModule::onStageHung);

    m_link->setShowSettingsCallback([this]() {
        showStudio();
    });
    m_link->setShowDisplayCallback([this]() {
        showStage(m_settings.options.fullscreen);
    });
    m_link->setModuleNameChangedCallback([this](const std::string &) {
        updateWindowTitles();
    });

    if (const auto res = applyPorts(m_settings.ports); !res)
        SY_LOG_ERROR(logP5, "Failed to register default ports: {}", res.error().toStdString());

    // service the Syntalos link from the Qt event loop, whenever it has something for us
    auto *linkNotifier = new QSocketNotifier(m_link->eventFd(), QSocketNotifier::Read, this);
    connect(linkNotifier, &QSocketNotifier::activated, this, &P5SketchModule::processLinkEvents);
}

P5SketchModule::~P5SketchModule()
{
    // the pages must be gone before their profile
    delete m_stage;
    delete m_studio;
    delete m_profile;
}

void P5SketchModule::processLinkEvents()
{
    awaitData(0);
    // the state mostly changes in the link callbacks
    updateStudioState();

    if (m_link->isShutdownPending())
        shutdown();
}

void P5SketchModule::updateStudioState()
{
    if (state() == m_studioState)
        return;
    m_studioState = state();
    Q_EMIT m_studioBridge->stateChanged();
}

void P5SketchModule::waitWhile(const std::function<bool()> &condition, const QDeadlineTimer &deadline)
{
    // Whatever changes the condition comes with an event of its own. The link stays quiet
    // until its callback has returned, so only this timer gets us out at the deadline.
    // A timer may fire a bit early, it is started again for the rest of the time then.
    QTimer wakeUp;
    wakeUp.setSingleShot(true);
    wakeUp.setTimerType(Qt::PreciseTimer);
    while (condition() && !deadline.hasExpired()) {
        if (!wakeUp.isActive())
            wakeUp.start(static_cast<int>(std::max<qint64>(deadline.remainingTime(), 1)));
        QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents);
    }
}

const SketchSettings &P5SketchModule::settings() const
{
    return m_settings;
}

AssetManager *P5SketchModule::assets() const
{
    return m_assets;
}

FrameSocketServer *P5SketchModule::frameSocket() const
{
    return m_frameSocket;
}

StageWindow *P5SketchModule::stage() const
{
    return m_stage;
}

void P5SketchModule::setSketch(const QString &source)
{
    m_settings.sketch = source;
}

bool P5SketchModule::runActive() const
{
    const auto s = state();
    return s != ModuleState::IDLE && s != ModuleState::ERROR && s != ModuleState::INITIALIZING;
}

P5SketchModule::Port *P5SketchModule::findPort(const QString &id)
{
    const auto it = std::ranges::find(m_ports, id, [](const Port &port) {
        return port.def.id;
    });
    return it != m_ports.end() ? &*it : nullptr;
}

P5SketchModule::Port *P5SketchModule::outputPort(const QString &id, BaseDataType::TypeId typeId)
{
    auto *port = findPort(id);
    return port && port->out && port->def.typeId == typeId ? port : nullptr;
}

std::expected<P5SketchModule::Port, QString> P5SketchModule::registerPort(const PortDef &def)
{
    Port port;
    port.def = def;
    if (!def.isInput) {
        auto res = m_link->registerOutputPort(def.id.toStdString(), def.title.toStdString(), def.typeId);
        if (!res)
            return std::unexpected(QString::fromStdString(res.error()));
        port.out = *res;
        return port;
    }

    auto res = m_link->registerInputPort(def.id.toStdString(), def.title.toStdString(), def.typeId);
    if (!res)
        return std::unexpected(QString::fromStdString(res.error()));
    port.in = *res;
    port.in->setNewDataCallback([this, id = def.id](BaseDataType &data) {
        onInputData(id, data);
    });
    if (def.typeId == BaseDataType::Frame) {
        port.in->setThrottleItemsPerSec(static_cast<uint>(m_settings.options.frameInMaxFps));
        m_link->updateInputPort(port.in);
    }
    return port;
}

std::expected<void, QString> P5SketchModule::applyPorts(const QList<PortDef> &ports)
{
    if (const auto valid = SketchSettings::validatePorts(ports); !valid)
        return valid;
    if (runActive())
        return std::unexpected(QStringLiteral("Ports can not be changed while a run is being prepared or active."));

    // Drop the ports that are gone or changed direction or type, the others keep their connections.
    // Stop at the first change Syntalos refuses, which it does during a run.
    std::expected<void, QString> result;
    for (auto it = m_ports.begin(); it != m_ports.end();) {
        const bool unchanged = std::ranges::any_of(ports, [&](const PortDef &def) {
            return def.id == it->def.id && def.isInput == it->def.isInput && def.typeId == it->def.typeId;
        });
        if (unchanged) {
            ++it;
            continue;
        }

        const auto removed = it->in ? m_link->removeInputPort(it->in) : m_link->removeOutputPort(it->out);
        if (!removed) {
            result = std::unexpected(QString::fromStdString(removed.error()));
            break;
        }
        it = m_ports.erase(it);
    }

    // registering a port we already have updates its title and gives us the same port again
    auto previous = std::exchange(m_ports, {});
    for (const auto &def : ports) {
        if (!result)
            break;
        auto port = registerPort(def);
        if (port)
            m_ports.push_back(std::move(*port));
        else
            result = std::unexpected(port.error());
    }
    // After a failure, keep the ports we did not get to, they are still registered.
    // This way, m_ports always has what Syntalos knows about.
    for (auto &port : previous) {
        if (!findPort(port.def.id))
            m_ports.push_back(std::move(port));
    }

    // ports may be m_settings.ports itself, so replace it last
    QList<PortDef> defs;
    for (const auto &port : m_ports)
        defs.append(port.def);
    m_settings.ports = std::move(defs);

    Q_EMIT m_stageBridge->portsChanged();
    Q_EMIT m_studioBridge->portsChanged();

    // the options must not point to ports that are gone
    auto options = m_settings.options;
    if (!outputPort(options.capturePort, BaseDataType::Frame))
        options.capturePort.clear();
    if (options != m_settings.options)
        setOptions(options);

    return result;
}

void P5SketchModule::setOptions(const SketchOptions &options)
{
    const auto prev = std::exchange(m_settings.options, options);
    const auto &o = m_settings.options;

    if (o.frameInMaxFps != prev.frameInMaxFps) {
        for (auto &port : m_ports) {
            if (port.in && port.def.typeId == BaseDataType::Frame) {
                port.in->setThrottleItemsPerSec(static_cast<uint>(o.frameInMaxFps));
                m_link->updateInputPort(port.in);
            }
        }
    }

    if (m_stage && m_stage->isVisible()
        && (o.fullscreen != prev.fullscreen || o.fullscreenScreen != prev.fullscreenScreen))
        m_stage->showOnScreen(o.fullscreen, o.fullscreenScreen);

    updateSketchFilesDir();
    Q_EMIT m_stageBridge->optionsChanged();
    Q_EMIT m_studioBridge->optionsChanged();
}

QString P5SketchModule::sketchFilesPath() const
{
    if (m_projectDir.isEmpty())
        return {};
    return QDir(m_projectDir).filePath(m_settings.options.filesDir);
}

MediaAccess P5SketchModule::mediaAccess() const
{
    // not cached, another sketch module of the project may have changed it
    return m_projectDir.isEmpty() ? m_unsavedMediaAccess : savedMediaAccess(m_projectDir);
}

void P5SketchModule::setMediaAccess(MediaAccess access)
{
    storeMediaAccess(access);
    if (!m_stage)
        return;

    // the page keeps the answers it was given for as long as it lives
    m_stageNeedsNewPage = true;
    if (!runActive() && m_stageState != StageState::BLANK)
        loadSketch();
}

void P5SketchModule::storeMediaAccess(MediaAccess access)
{
    if (m_projectDir.isEmpty())
        m_unsavedMediaAccess = access;
    else
        saveMediaAccess(m_projectDir, access);
    Q_EMIT m_studioBridge->optionsChanged();
}

void P5SketchModule::setProjectDir(const fs::path &dir)
{
    const auto previous = std::exchange(m_projectDir, QString::fromStdString(dir.string()));

    // keep the answer given before the project was saved, unless its folder already has one
    const bool decidedBefore = previous.isEmpty() && m_unsavedMediaAccess != MediaAccess::ASK;
    if (decidedBefore && !m_projectDir.isEmpty() && savedMediaAccess(m_projectDir) == MediaAccess::ASK)
        saveMediaAccess(m_projectDir, m_unsavedMediaAccess);

    updateSketchFilesDir();
    Q_EMIT m_studioBridge->optionsChanged();
}

void P5SketchModule::updateSketchFilesDir()
{
    if (m_schemeHandler)
        m_schemeHandler->setSketchFilesDir(sketchFilesPath(), m_projectDir);
}

void P5SketchModule::openSketchFiles()
{
    const auto path = sketchFilesPath();
    if (path.isEmpty()) {
        logWarning(QStringLiteral("Save the project first: the files of a sketch are kept in a folder next to it."));
        return;
    }
    if (!QDir().mkpath(path)) {
        logError(QStringLiteral("Unable to create the folder %1").arg(path));
        return;
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(path));
}

void P5SketchModule::ensureWebProfile()
{
    if (m_profile)
        return;

    // off-the-record profile: nothing is persisted to disk, all content is local anyway
    m_profile = new QWebEngineProfile();
    auto *settings = m_profile->settings();
    settings->setAttribute(QWebEngineSettings::LocalContentCanAccessFileUrls, false);
    settings->setAttribute(QWebEngineSettings::ShowScrollBars, false);
    settings->setAttribute(QWebEngineSettings::PlaybackRequiresUserGesture, false);

    m_schemeHandler = new SyP5SchemeHandler(m_moduleDir, this);
    m_profile->installUrlSchemeHandler(SyP5SchemeHandler::SCHEME, m_schemeHandler);
    m_schemeHandler->setStageFile(
        QStringLiteral("index.html"),
        readModuleFile(m_moduleDir, QStringLiteral("stage/stage.html")),
        "text/html; charset=utf-8");
    // a page can only start a Web Worker from its own host
    m_schemeHandler->setStageFile(
        QStringLiteral("frame-socket.js"),
        readModuleFile(m_moduleDir, QStringLiteral("stage/frame-socket.js")),
        "application/javascript; charset=utf-8");
    m_schemeHandler->setStageFile(QStringLiteral("blank.html"), "<!DOCTYPE html>", "text/html; charset=utf-8");
    updateSketchFilesDir();
}

void P5SketchModule::ensureStudio()
{
    if (m_studio)
        return;
    ensureWebProfile();

    m_studio = new WebWindow(m_profile);
    m_studio->resize(1100, 760);
    m_studio->enableEditContextMenu();
    m_studio->page()->setOpenWebLinks(true);

    auto *channel = new QWebChannel(m_studio);
    channel->registerObject(QStringLiteral("studio"), m_studioBridge);
    m_studio->page()->setWebChannel(channel);

    connect(m_studio, &WebWindow::closeRequested, this, [this] {
        m_studio->hide();
        if (m_studioBridge->portEditsPending())
            logWarning(QStringLiteral("The changes in the ports panel were not applied yet. Click Apply to use them."));
    });
    connect(
        m_studio->page(),
        &ConsolePage::consoleMessage,
        this,
        [](const QString &level, const QString &message, int line, const QString &source) {
            // only problems of the editor page itself are of interest
            if (level == QLatin1String("error"))
                SY_LOG_ERROR(logP5, "Studio page: {} ({}:{})", message.toStdString(), source.toStdString(), line);
        });

    updateWindowTitles();
    m_studio->view()->load(QUrl(QStringLiteral("sy-p5://app/studio/studio.html")));
}

void P5SketchModule::ensureStage()
{
    if (m_stage)
        return;
    ensureWebProfile();

    m_stage = new StageWindow(m_profile);
    m_stage->setCanvasSize(m_settings.options.canvasSize);

    auto *channel = new QWebChannel(m_stage);
    channel->registerObject(QStringLiteral("syntalos"), m_stageBridge);
    m_stage->page()->setWebChannel(channel);
    connectStagePage();

    connect(m_stage, &StageWindow::fullscreenChanged, m_studioBridge, &StudioBridge::stageFullscreenChanged);
    connect(m_stage, &WebWindow::closeRequested, this, [this] {
        if (runActive()) {
            logWarning(QStringLiteral(
                "The Stage stays open during a run: a hidden sketch is not drawn, which "
                "would stall it and its recording."));
            return;
        }
        // a hidden sketch would go on using the camera, microphone and speakers
        stopSketch();
        m_stage->hide();
    });

    updateWindowTitles();
}

void P5SketchModule::connectStagePage()
{
    auto *page = m_stage->page();
    connect(page, &ConsolePage::consoleMessage, this, &P5SketchModule::appendConsole);
    connect(page, &QWebEnginePage::permissionRequested, this, &P5SketchModule::onMediaPermissionRequested);
    connect(
        page,
        &QWebEnginePage::renderProcessTerminated,
        this,
        [this](QWebEnginePage::RenderProcessTerminationStatus status, int exitCode) {
            // the page gets a fresh renderer for what it was about to show
            if (std::exchange(m_stageKillPending, false)) {
                m_stage->view()->load(m_stageNextUrl);
                return;
            }
            if (status == QWebEnginePage::NormalTerminationStatus)
                return;
            m_stageState = StageState::LOADED;
            m_sketchError = QStringLiteral("The process that draws the sketch has crashed (exit code %1).")
                                .arg(exitCode);
            logError(m_sketchError);
            raiseSketchError(m_sketchError);
        });
}

void P5SketchModule::updateWindowTitles()
{
    auto name = QString::fromStdString(m_link->moduleName());
    if (name.isEmpty())
        name = QStringLiteral("p5.js Sketch");
    if (m_studio)
        m_studio->setWindowTitle(QStringLiteral("%1 - Studio").arg(name));
    if (m_stage)
        m_stage->setWindowTitle(QStringLiteral("%1 - Stage").arg(name));
}

void P5SketchModule::loadSketch()
{
    ensureStage();

    m_schemeHandler->setStageFile(
        QStringLiteral("sketch.js"),
        m_settings.sketch.toUtf8(),
        "application/javascript; charset=utf-8");

    m_loadedSketch = m_settings.sketch;
    m_stageState = StageState::LOADING;
    // outside of a run, the metadata of the last one is outdated, the next is known once it starts
    if (state() != ModuleState::RUNNING)
        m_stageBridge->setInputMetadata({});
    m_sketchError.clear();
    for (auto &port : m_ports)
        port.outColumns.clear();

    // the revision keeps the page from using a previous sketch it still has cached
    m_sketchRevision++;

    // a new page asks again for camera and microphone, but not in the middle of a run
    if (m_stageNeedsNewPage && state() != ModuleState::RUNNING) {
        m_stageNeedsNewPage = false;
        m_stageWatchdog.stop();
        m_stageKillPending = false;
        m_mediaRequests.clear();
        if (m_mediaQuestion)
            m_mediaQuestion->close();
        m_stage->replacePage();
        connectStagePage();
    }

    showStagePage(stagePageUrl());
}

void P5SketchModule::showStagePage(const QUrl &url)
{
    // A sketch in an endless loop keeps its renderer from ever getting to the next page, which
    // happens easily with auto-refresh and a half-typed loop. So the page has to answer first.
    m_stageNextUrl = url;
    if (m_stage->page()->renderProcessPid() <= 0) {
        m_stage->view()->load(url);
        return;
    }
    m_stageWatchdog.start();
    m_stage->page()->runJavaScript(QStringLiteral("0"), [this, url](const QVariant &) {
        if (url != m_stageNextUrl || !m_stageWatchdog.isActive())
            return;
        m_stageWatchdog.stop();
        m_stage->view()->load(url);
    });
}

QUrl P5SketchModule::stagePageUrl() const
{
    return QUrl(QStringLiteral("sy-p5://sketch/index.html?rev=%1").arg(m_sketchRevision));
}

void P5SketchModule::onStageHung()
{
    const auto pid = m_stage->page()->renderProcessPid();
    if (pid <= 0) {
        m_stage->view()->load(m_stageNextUrl);
        return;
    }

    // the only way out of an endless loop is to end the process
    logWarning(QStringLiteral("The sketch does not respond, so its process is ended."));
    m_stageKillPending = true;
    ::kill(static_cast<pid_t>(pid), SIGKILL);
}

void P5SketchModule::playSketch()
{
    if (!m_assets->isReady()) {
        logError(QStringLiteral("p5.js is not available yet, it has to be downloaded first."));
        m_assets->requestDownloadInteractive(m_studio);
        return;
    }

    refreshSketch();
    if (!m_stage->isVisible())
        m_stage->showOnScreen(m_settings.options.fullscreen, m_settings.options.fullscreenScreen);
}

void P5SketchModule::refreshSketch()
{
    if (!m_assets->isReady())
        return;

    if (state() == ModuleState::RUNNING && !m_liveEdited)
        logInfo(
            QStringLiteral("The sketch was changed during the run. From now on, its errors no longer stop the run."));

    loadSketch();
    m_liveEdited = true;
}

void P5SketchModule::autoRefreshSketch()
{
    if (m_stageState == StageState::BLANK || !m_stage || !m_stage->isVisible())
        return;
    refreshSketch();
}

void P5SketchModule::stopSketch()
{
    if (!m_stage)
        return;
    if (runActive()) {
        logWarning(QStringLiteral("The sketch can not be stopped while a run is being prepared or active."));
        return;
    }
    // An empty page also ends whatever the sketch opened itself, like the camera or sound.
    // The sketch can't just be asked to stop, it may be stuck in an endless loop.
    m_sketchRevision++; // reports of the old page are ignored from now on
    m_stageState = StageState::BLANK;
    showStagePage(QUrl(QStringLiteral("sy-p5://sketch/blank.html")));
}

void P5SketchModule::showStage(bool fullscreen)
{
    ensureStage();
    if (m_stageState == StageState::BLANK && m_assets->isReady())
        loadSketch();
    m_stage->showOnScreen(fullscreen, m_settings.options.fullscreenScreen);
    if (!m_assets->isReady())
        m_assets->requestDownloadInteractive(m_stage);
}

void P5SketchModule::showStudio()
{
    ensureStudio();
    m_studio->show();
    m_studio->raise();
    m_studio->activateWindow();
    if (!m_assets->isReady())
        m_assets->requestDownloadInteractive(m_studio);
}

void P5SketchModule::appendConsole(const QString &level, const QString &text, int line, const QString &source)
{
    // only show the file name, not the whole URL
    const auto src = QUrl(source).fileName();
    const auto origin = line > 0 ? QStringLiteral(" (%1:%2)").arg(src).arg(line) : QString();

    // log with the matching level, and repeat the level in the text:
    // the scenario tests (p5sketch-smoketest.toml) match lines like "p5sketch: error: ..."
    const auto message = QStringLiteral("%1: %2%3").arg(level, text, origin).toStdString();
    if (level == QLatin1String("error"))
        SY_LOG_ERROR(logP5, "{}", message);
    else if (level == QLatin1String("warning"))
        SY_LOG_WARNING(logP5, "{}", message);
    else
        SY_LOG_INFO(logP5, "{}", message);

    m_studioBridge->appendConsole(level, text, line, src);
}

void P5SketchModule::logInfo(const QString &text)
{
    appendConsole(QStringLiteral("info"), text);
}

void P5SketchModule::logWarning(const QString &text)
{
    appendConsole(QStringLiteral("warning"), text);
}

void P5SketchModule::logError(const QString &text)
{
    appendConsole(QStringLiteral("error"), text);
}

void P5SketchModule::raiseSketchError(const QString &message)
{
    // errors of a sketch that was edited during the run do not stop it,
    // only the sketch the run was prepared with can fail the run
    if (m_liveEdited)
        return;
    if (state() == ModuleState::READY || state() == ModuleState::RUNNING) {
        raiseError(message.toStdString());
        updateStudioState();
    }
}

bool P5SketchModule::isCurrentPage(int revision) const
{
    // a page that is being replaced may still send reports
    return revision == m_sketchRevision;
}

void P5SketchModule::onSketchReady(int revision, const QSize &size, const QSize &pixelSize)
{
    onCanvasResized(revision, size, pixelSize);

    // a sketch that has reported an error while loading stays failed
    if (!isCurrentPage(revision) || m_stageState != StageState::LOADING)
        return;
    m_stageState = StageState::LOADED;

    auto text = QStringLiteral("%1x%2").arg(size.width()).arg(size.height());
    if (pixelSize != size)
        text += QStringLiteral(", %1x%2 pixels on this screen").arg(pixelSize.width()).arg(pixelSize.height());
    logInfo(QStringLiteral("sketch ready (%1)").arg(text));
}

void P5SketchModule::onSketchError(int revision, const QString &message, int line)
{
    if (!isCurrentPage(revision))
        return;
    if (m_stageState == StageState::LOADING)
        m_stageState = StageState::LOADED;
    if (m_sketchError.isEmpty())
        m_sketchError = message;

    appendConsole(QStringLiteral("error"), message, line, QStringLiteral("sketch.js"));
    raiseSketchError(
        line > 0 ? QStringLiteral("Sketch error in line %1: %2").arg(line).arg(message)
                 : QStringLiteral("Sketch error: %1").arg(message));
}

void P5SketchModule::onCanvasResized(int revision, const QSize &size, const QSize &pixelSize)
{
    if (!isCurrentPage(revision) || size.isEmpty() || pixelSize.isEmpty())
        return;

    // captured frames have the pixel size, which is bigger than the canvas on scaled screens
    m_canvasPixelSize = pixelSize;
    if (m_stage)
        m_stage->setCanvasSize(size);
    if (m_settings.options.canvasSize == size)
        return;
    m_settings.options.canvasSize = size;
    Q_EMIT m_studioBridge->optionsChanged();
}

void P5SketchModule::onMediaPermissionRequested(QWebEnginePermission permission)
{
    using Type = QWebEnginePermission::PermissionType;
    const auto type = permission.permissionType();
    if (type != Type::MediaAudioCapture && type != Type::MediaVideoCapture && type != Type::MediaAudioVideoCapture) {
        permission.deny();
        return;
    }

    switch (mediaAccess()) {
    case MediaAccess::ALLOWED:
        permission.grant();
        return;
    case MediaAccess::DENIED:
        permission.deny();
        logWarning(QStringLiteral(
            "The sketch asked for the camera or microphone, which is not allowed for it. "
            "This can be changed in the options of the Studio."));
        return;
    case MediaAccess::ASK:
        break;
    }

    // a sketch may ask for both at once, only ask the user once
    m_mediaRequests.append(permission);
    if (m_mediaRequests.size() > 1)
        return;

    auto *box = new QMessageBox(
        QMessageBox::Question,
        QStringLiteral("Camera and microphone"),
        QStringLiteral(
            "The sketch wants to use the camera or microphone of this computer.\n\n"
            "Allow this? The answer is remembered for the projects in this folder and can be changed in "
            "the options of the Studio."),
        QMessageBox::Yes | QMessageBox::No,
        m_stage);
    box->setAttribute(Qt::WA_DeleteOnClose);
    m_mediaQuestion = box;
    connect(box, &QMessageBox::finished, this, [this, box] {
        // nothing to answer if the page that asked has been replaced
        const auto requests = std::exchange(m_mediaRequests, {});
        if (requests.isEmpty())
            return;

        const bool allowed = box->clickedButton() == box->button(QMessageBox::Yes);
        for (auto request : requests) {
            if (allowed)
                request.grant();
            else
                request.deny();
        }

        storeMediaAccess(allowed ? MediaAccess::ALLOWED : MediaAccess::DENIED);
    });
    box->open();
}

std::expected<void, QString> P5SketchModule::downloadAssetsForRun(const QDeadlineTimer &deadline)
{
    if (m_assets->isReady())
        return {};

    // a download may also fail right away, before startDownload() returns
    QString downloadError;
    const auto failed = connect(m_assets, &AssetManager::downloadFailed, this, [&](const QString &error) {
        downloadError = error;
    });

    // for tests and unattended setups, where nobody can confirm the download
    if (qEnvironmentVariableIsSet("SY_P5SKETCH_AUTO_DOWNLOAD")) {
        logInfo(QStringLiteral("Downloading p5.js and the editor without asking."));
        m_assets->startDownload();
    }
    waitWhile(
        [this] {
            return m_assets->status() == AssetManager::Status::DOWNLOADING;
        },
        deadline);
    disconnect(failed);

    if (m_assets->isReady())
        return {};
    if (m_assets->status() == AssetManager::Status::DOWNLOADING)
        return std::unexpected(QStringLiteral("p5.js is still being downloaded, try again once that is done."));
    if (!downloadError.isEmpty())
        return std::unexpected(QStringLiteral("p5.js could not be downloaded: %1").arg(downloadError));
    return std::unexpected(
        QStringLiteral("p5.js has not been downloaded yet. Open the Studio (the settings of this module) to do so."));
}

std::expected<void, QString> P5SketchModule::loadSketchForRun(const QDeadlineTimer &deadline)
{
    const auto &o = m_settings.options;
    if (o.captureEnabled && !outputPort(o.capturePort, BaseDataType::Frame))
        return std::unexpected(
            QStringLiteral("The canvas is to be recorded as video, but no port is selected for it in the Studio."));

    // Show the Stage as it will be during the run, the sketch may size its canvas to the window.
    // A minimized window counts as visible, but its page is not drawn, so it is restored with
    // the size the user gave it.
    if (!m_stage->isVisible() || m_stage->isFullScreen() != o.fullscreen) {
        m_stage->showOnScreen(o.fullscreen, o.fullscreenScreen);
    } else if (m_stage->isMinimized()) {
        m_stage->setWindowState(m_stage->windowState() & ~Qt::WindowMinimized);
        m_stage->raise();
        m_stage->activateWindow();
    }

    // every run starts with a freshly loaded sketch
    loadSketch();
    waitWhile(
        [this] {
            return m_stageState == StageState::LOADING;
        },
        deadline);
    m_liveEdited = false;

    if (m_stageState == StageState::LOADING)
        return std::unexpected(
            QStringLiteral("The sketch took too long to load, its setup() has to be done within a few seconds."));
    if (!m_sketchError.isEmpty())
        return std::unexpected(QStringLiteral("The sketch failed to load: %1").arg(m_sketchError));
    return {};
}

void P5SketchModule::announceOutputs()
{
    const auto &o = m_settings.options;
    for (auto &port : m_ports) {
        if (!port.out)
            continue;

        // start from scratch, so column names the previous sketch set don't stick around
        MetaStringMap metadata;
        if (port.def.typeId == BaseDataType::Frame) {
            metadata["size"] = MetaSize(m_runFrameSize.width(), m_runFrameSize.height());
            metadata["framerate"] = static_cast<double>(o.captureFps);
        } else if (!port.outColumns.isEmpty()) {
            MetaArray header;
            for (const auto &column : port.outColumns)
                header.push_back(column.toStdString());
            metadata["table_header"] = header;
        }
        port.out->setMetadata(metadata);
        m_link->updateOutputPort(port.out);
    }
}

bool P5SketchModule::prepare()
{
    ensureStage();
    // the Studio shows that we are preparing, which can take a few seconds
    updateStudioState();
    if (m_studioBridge->portEditsPending())
        logWarning(QStringLiteral("The changes in the ports panel were not applied, this run does not use them."));

    // Syntalos waits 15 seconds for us, and showing the Stage takes a moment as well
    const QDeadlineTimer deadline(12 * 1000);
    const auto prepared = downloadAssetsForRun(deadline).and_then([&] {
        return loadSketchForRun(deadline);
    });
    if (!prepared) {
        raiseError(prepared.error().toStdString());
        return false;
    }

    // the outputs are announced with the canvas size of the sketch we just loaded
    m_runFrameSize = m_canvasPixelSize;
    announceOutputs();

    for (auto &port : m_ports) {
        port.strideWarned = false;
        port.framesSent = 0;
    }
    m_captureSizeWarned = false;
    m_frameSocket->clearPending();
    return true;
}

microseconds_t P5SketchModule::masterTimeUsec() const
{
    const auto t = timer();
    return t ? t->timeSinceStartUsec() : microseconds_t(0);
}

void P5SketchModule::sendTimeAnchor()
{
    m_stageBridge->setTimeAnchor(static_cast<double>(masterTimeUsec().count()));
}

void P5SketchModule::start()
{
    // the sketch may have failed since prepare() without Syntalos noticing
    if (!m_liveEdited && !m_sketchError.isEmpty()) {
        raiseError(QStringLiteral("The sketch failed before the run started: %1").arg(m_sketchError).toStdString());
        return;
    }

    SyntalosLinkModule::start();
    sendTimeAnchor();
    m_anchorTimer.start();

    // Syntalos has sent us the metadata of all input ports by now
    QVariantMap inputMetadata;
    for (auto &port : m_ports) {
        if (!port.in)
            continue;
        inputMetadata.insert(port.def.id, metadataForSketch(port.in->metadata()));
        port.thinning = SignalThinning{.sampleRate = port.in->metadataValueOr("sample_rate", 0.0)};
    }
    m_stageBridge->setInputMetadata(inputMetadata);
    m_stageBridge->setRunning(true);
}

void P5SketchModule::stop()
{
    m_anchorTimer.stop();
    m_stageBridge->setRunning(false);
    m_frameSocket->clearPending();
    m_sinceRunStopped.start();

    SyntalosLinkModule::stop();
}

void P5SketchModule::shutdown()
{
    if (m_quitRequested)
        return;
    m_quitRequested = true;

    m_anchorTimer.stop();
    if (m_stage)
        m_stage->hide();
    if (m_studio)
        m_studio->hide();
    QTimer::singleShot(0, qApp, &QCoreApplication::quit);
}

void P5SketchModule::saveSettings(ByteVector &settings, const fs::path &baseDir)
{
    setProjectDir(baseDir);

    const auto json = m_settings.toJson();
    const auto bytes = std::as_bytes(std::span(json.constData(), static_cast<size_t>(json.size())));
    settings.assign(bytes.begin(), bytes.end());
}

bool P5SketchModule::loadSettings(const ByteVector &settings, const fs::path &baseDir)
{
    setProjectDir(baseDir);
    if (settings.empty())
        return true;

    const auto loaded = SketchSettings::fromJson(
        QByteArray::fromRawData(
            reinterpret_cast<const char *>(settings.data()),
            static_cast<qsizetype>(settings.size())));
    if (!loaded) {
        raiseError(QStringLiteral("Unable to load settings: %1").arg(loaded.error()).toStdString());
        return false;
    }

    m_settings.sketch = loaded->sketch;
    Q_EMIT m_studioBridge->sketchChanged();

    // options first, so the ports registered below get the right frame rate limit
    setOptions(loaded->options);
    if (const auto res = applyPorts(loaded->ports); !res) {
        raiseError(QStringLiteral("Unable to restore ports: %1").arg(res.error()).toStdString());
        return false;
    }

    // a sketch that is already displayed is stale now
    if (m_stageState != StageState::BLANK && m_loadedSketch != m_settings.sketch)
        refreshSketch();

    return true;
}

void P5SketchModule::onInputData(const QString &portId, BaseDataType &data)
{
    auto *port = findPort(portId);
    if (!port)
        return;

    if (data.typeId() == BaseDataType::Frame) {
        m_frameSocket->pushFrame(static_cast<uint16_t>(port - m_ports.data()), static_cast<Frame &>(data));
        return;
    }

    const auto converted = toSketchData(data, port->thinning);
    if (!converted) {
        logWarning(QStringLiteral("Received data on '%1' that sketches can not use.").arg(portId));
        return;
    }
    if (converted->stride > 1 && !port->strideWarned) {
        port->strideWarned = true;
        logWarning(QStringLiteral(
                       "The signal on '%1' has more values than a sketch can draw, only one in %2 samples is "
                       "passed on.")
                       .arg(portId)
                       .arg(converted->stride));
    }
    if (converted->value.isNull())
        return;

    Q_EMIT m_stageBridge->dataReceived(portId, converted->value);
}

void P5SketchModule::warnAboutSketchOutput(const QString &message)
{
    // the sketch usually sends continuously, don't flood the console
    if (m_lastOutputWarning.isValid() && m_lastOutputWarning.elapsed() < 5000)
        return;
    m_lastOutputWarning.restart();
    logWarning(message);
}

void P5SketchModule::rejectSketchOutput(const QString &message)
{
    // data that can not be delivered is lost, so this is an error of the sketch
    warnAboutSketchOutput(message);
    raiseSketchError(message);
}

void P5SketchModule::sendFromSketch(const QString &portId, const QVariant &value, bool withTime)
{
    auto *port = findPort(portId);
    if (!port || !port->out) {
        rejectSketchOutput(QStringLiteral("syntalos.send(): '%1' is not an output port.").arg(portId));
        return;
    }
    if (state() != ModuleState::RUNNING) {
        // the page only learns a moment after us that the run has stopped, that's no mistake of the sketch
        if (!m_sinceRunStopped.isValid() || m_sinceRunStopped.elapsed() > 1000)
            warnAboutSketchOutput(QStringLiteral("syntalos.send(): data is only passed on while a run is active."));
        return;
    }

    if (withTime && port->def.typeId != BaseDataType::TableRow) {
        rejectSketchOutput(
            QStringLiteral("syntalos.send() to '%1': only table rows can get the time added.").arg(portId));
        return;
    }

    const auto submit = [&](const BaseDataType &data) {
        m_link->submitOutput(port->out, data);
    };
    std::expected<void, QString> sent;
    switch (port->def.typeId) {
    case BaseDataType::TableRow:
        sent = tableRowFromSketch(value).transform([&](TableRow row) {
            // the master clock at arrival, the clock of the page is only an estimate
            if (withTime)
                row.data.insert(row.data.begin(), std::to_string(masterTimeUsec().count()));
            submit(row);
        });
        break;
    case BaseDataType::LineCommand:
        sent = lineCommandFromSketch(value).transform(submit);
        break;
    case BaseDataType::ControlCommand:
        sent = controlCommandFromSketch(value).transform(submit);
        break;
    default:
        sent = std::unexpected(QStringLiteral("images are sent with syntalos.sendCanvas()"));
        break;
    }
    if (!sent)
        rejectSketchOutput(QStringLiteral("syntalos.send() to '%1': %2.").arg(portId, sent.error()));
}

void P5SketchModule::setColumnsFromSketch(int revision, const QString &portId, const QStringList &columns)
{
    if (!isCurrentPage(revision))
        return;
    auto *port = outputPort(portId, BaseDataType::TableRow);
    if (!port) {
        rejectSketchOutput(QStringLiteral("syntalos.setColumns(): '%1' is not a TableRow output port.").arg(portId));
        return;
    }

    // announced when the next run is prepared, which loads the sketch first
    port->outColumns = columns;
}

void P5SketchModule::onFrameFromSketch(uint16_t portIndex, const cv::Mat &bgr)
{
    if (state() != ModuleState::RUNNING || portIndex >= m_ports.size())
        return;
    auto &port = m_ports[portIndex];
    if (!port.out || port.def.typeId != BaseDataType::Frame)
        return;

    if (QSize(bgr.cols, bgr.rows) != m_runFrameSize) {
        if (!m_captureSizeWarned) {
            m_captureSizeWarned = true;
            logWarning(QStringLiteral(
                           "A frame for '%1' is %2x%3, but this run records the canvas as %4x%5. Frames of "
                           "another size are left out.")
                           .arg(port.def.id)
                           .arg(bgr.cols)
                           .arg(bgr.rows)
                           .arg(m_runFrameSize.width())
                           .arg(m_runFrameSize.height()));
        }
        return;
    }

    m_link->submitOutput(port.out, Frame(bgr, port.framesSent++, masterTimeUsec()));
}
