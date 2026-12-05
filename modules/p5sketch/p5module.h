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

#include <QElapsedTimer>
#include <QObject>
#include <QPointer>
#include <QTimer>
#include <QWebEnginePermission>
#include <expected>
#include <functional>
#include <opencv2/core.hpp>
#include <syntalos-mlink>

#include "dataconvert.h"
#include "mediaaccess.h"
#include "sketchsettings.h"

class QDeadlineTimer;
class QMessageBox;
class QWebEngineProfile;

namespace Syntalos::P5
{

class AssetManager;
class FrameSocketServer;
class StageBridge;
class StageWindow;
class StudioBridge;
class SyP5SchemeHandler;
class WebWindow;

/**
 * @brief The p5.js Sketch module worker.
 *
 * Drives the Syntalos link and owns the user-defined ports and two windows: the Studio
 * (editor, ports, options and console) and the Stage, which runs the sketch.
 * Both pages talk to us through their bridge objects over QWebChannel (StudioBridge and
 * StageBridge). Video frames take the FrameSocketServer WebSocket instead, in both directions.
 * SyP5SchemeHandler serves the pages, the libraries the AssetManager downloads and the
 * files of the sketch. Everything runs on the Qt main thread.
 */
class P5SketchModule : public QObject, public SyntalosLinkModule
{
    Q_OBJECT
public:
    P5SketchModule(SyntalosLink *slink, const QString &moduleDir, QObject *parent = nullptr);
    ~P5SketchModule() override;

    bool prepare() override;
    void start() override;
    void stop() override;
    void shutdown() override;
    void saveSettings(ByteVector &settings, const fs::path &baseDir) override;
    bool loadSettings(const ByteVector &settings, const fs::path &baseDir) override;

    const SketchSettings &settings() const;
    AssetManager *assets() const;
    FrameSocketServer *frameSocket() const;
    StageWindow *stage() const; /// null until the Stage is needed for the first time

    void setSketch(const QString &source);
    void setOptions(const SketchOptions &options);

    /**
     * @brief Replace the ports of the module. Ports that stay keep their connections.
     */
    std::expected<void, QString> applyPorts(const QList<PortDef> &ports);

    /**
     * @brief Whether a run is being prepared or active.
     *
     * The sketch must keep running then (it may still be edited and reloaded), and the ports
     * must stay as they are.
     */
    bool runActive() const;

    /**
     * @brief Load the current sketch into the Stage and show it.
     */
    void playSketch();

    /**
     * @brief Load the current sketch into the Stage again, without showing it.
     *
     * During a run this counts as a live edit: from then on, errors of the sketch no longer
     * stop the run.
     */
    void refreshSketch();

    /**
     * @brief Reload the sketch after an edit, if one is shown in the Stage.
     *
     * A stopped sketch stays stopped, and nothing is loaded into a hidden Stage.
     */
    void autoRefreshSketch();
    void stopSketch();
    void showStage(bool fullscreen);
    void showStudio();

    /**
     * @brief Directory for the files of the sketch, empty as long as the project was never saved.
     */
    QString sketchFilesPath() const;
    void openSketchFiles();

    /**
     * @brief Whether the sketch may use camera and microphone, which the user decides for each project folder.
     */
    MediaAccess mediaAccess() const;

    /**
     * @brief Change whether the sketch may use camera and microphone, as the user did in the Studio.
     *
     * The Stage only forgets an earlier answer with a new page. During a run the sketch keeps its
     * page, the new setting applies to the next sketch that is loaded outside of a run.
     */
    void setMediaAccess(MediaAccess access);

    // data sent by the sketch
    void sendFromSketch(const QString &portId, const QVariant &value, bool withTime);
    void setColumnsFromSketch(int revision, const QString &portId, const QStringList &columns);

    // reports of the sketch page, the revision tells stale pages apart
    void onSketchReady(int revision, const QSize &size, const QSize &pixelSize);
    void onSketchError(int revision, const QString &message, int line);
    void onCanvasResized(int revision, const QSize &size, const QSize &pixelSize);

    /**
     * @brief Add a line to the Studio console and the log.
     */
    void appendConsole(const QString &level, const QString &text, int line = 0, const QString &source = {});

private:
    struct Port {
        PortDef def;
        std::shared_ptr<InputPortInfo> in;
        std::shared_ptr<OutputPortInfo> out;

        QStringList outColumns; /// column names the sketch gave for the rows it sends

        SignalThinning thinning;
        bool strideWarned{false};

        uint64_t framesSent{0};
    };

    enum class StageState {
        BLANK,   /// no sketch loaded
        LOADING, /// page (re)loading
        LOADED,  /// done loading, m_sketchError tells whether the sketch failed
    };

    /**
     * @brief Service the link, whenever its descriptor tells us there is something to do.
     */
    void processLinkEvents();

    /**
     * @brief Tell the Studio about a new module state, if there is one.
     */
    void updateStudioState();

    /**
     * @brief Run the event loop until @p condition is false or the deadline has passed.
     *
     * For use in link callbacks, which can not return before something happened in the event loop.
     */
    void waitWhile(const std::function<bool()> &condition, const QDeadlineTimer &deadline);

    std::expected<void, QString> downloadAssetsForRun(const QDeadlineTimer &deadline);
    std::expected<void, QString> loadSketchForRun(const QDeadlineTimer &deadline);
    void announceOutputs();
    bool isCurrentPage(int revision) const;

    void logInfo(const QString &text);
    void logWarning(const QString &text);
    void logError(const QString &text);

    void ensureWebProfile();
    void ensureStudio();
    void ensureStage();
    void updateWindowTitles();
    void setProjectDir(const fs::path &dir);
    void updateSketchFilesDir();
    void connectStagePage();
    void loadSketch();
    QUrl stagePageUrl() const;
    void showStagePage(const QUrl &url);
    void onStageHung();
    void raiseSketchError(const QString &message);
    void rejectSketchOutput(const QString &message);
    void warnAboutSketchOutput(const QString &message);
    void onMediaPermissionRequested(QWebEnginePermission permission);
    void storeMediaAccess(MediaAccess access);

    std::expected<Port, QString> registerPort(const PortDef &def);
    Port *findPort(const QString &id);
    Port *outputPort(const QString &id, BaseDataType::TypeId typeId);
    void onInputData(const QString &portId, BaseDataType &data);
    void onFrameFromSketch(uint16_t portIndex, const cv::Mat &bgr);
    microseconds_t masterTimeUsec() const;
    void sendTimeAnchor();

    SyntalosLink *m_link;
    QString m_moduleDir;
    QString m_projectDir;
    MediaAccess m_unsavedMediaAccess{MediaAccess::ASK}; /// used while the project has no directory
    SketchSettings m_settings;
    /// same order as m_settings.ports, the position is the port's address on the frame socket
    std::vector<Port> m_ports;

    AssetManager *m_assets;
    FrameSocketServer *m_frameSocket;
    StageBridge *m_stageBridge;
    StudioBridge *m_studioBridge;

    QWebEngineProfile *m_profile{nullptr};
    SyP5SchemeHandler *m_schemeHandler{nullptr};
    WebWindow *m_studio{nullptr};
    StageWindow *m_stage{nullptr};

    StageState m_stageState{StageState::BLANK};
    QString m_sketchError; /// first error of the sketch since it was loaded
    QString m_loadedSketch;
    int m_sketchRevision{0};
    bool m_liveEdited{false}; /// reloaded since the run was prepared, its errors no longer fail the run
    QList<QWebEnginePermission> m_mediaRequests; /// waiting for the answer of the user
    QPointer<QMessageBox> m_mediaQuestion;

    QTimer m_anchorTimer;
    QTimer m_stageWatchdog;                          /// runs while we wait for the Stage page to answer
    QUrl m_stageNextUrl;                             /// what the Stage shows once its current page has answered
    bool m_stageKillPending{false};                  /// we ended the renderer of the Stage, it did not crash
    bool m_stageNeedsNewPage{false};                 /// the camera and microphone answers of its page are outdated
    ModuleState m_studioState{ModuleState::UNKNOWN}; /// the state the Studio was told about
    bool m_quitRequested{false};

    QSize m_canvasPixelSize;
    QSize m_runFrameSize;
    QElapsedTimer m_lastOutputWarning;
    QElapsedTimer m_sinceRunStopped;
    bool m_captureSizeWarned{false};
};

} // namespace Syntalos::P5
