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

#include <QObject>
#include <QStringList>
#include <QVariant>

namespace Syntalos::P5
{

class P5SketchModule;

/**
 * @brief Base of the objects the pages talk to over QWebChannel.
 *
 * QWebChannel lets a page call deleteLater() on them by name, which slips through its own
 * guard against that. Our bridges live as long as the module, so they refuse to be deleted.
 */
class PageBridge : public QObject
{
    Q_OBJECT
public:
    explicit PageBridge(QObject *parent);

protected:
    bool event(QEvent *event) override;
};

/**
 * @brief Object exposed to the Stage page (as "syntalos") via QWebChannel.
 *
 * A sketch reaches the worker only through this object: run state, master-clock
 * anchor and all port data except frames, which go through the frame socket.
 */
class StageBridge : public PageBridge
{
    Q_OBJECT
    Q_PROPERTY(bool running READ isRunning NOTIFY runningChanged)
    Q_PROPERTY(QVariantList ports READ ports NOTIFY portsChanged)
    Q_PROPERTY(QVariantMap timeAnchor READ timeAnchor NOTIFY timeAnchorChanged)
    Q_PROPERTY(QVariantMap options READ options NOTIFY optionsChanged)
    Q_PROPERTY(QVariantMap inputMetadata READ inputMetadata NOTIFY inputMetadataChanged)
    Q_PROPERTY(QString frameSocketUrl READ frameSocketUrl CONSTANT)
public:
    explicit StageBridge(P5SketchModule *mod);

    bool isRunning() const;
    QVariantList ports() const;
    QVariantMap timeAnchor() const;
    QVariantMap options() const;
    QString frameSocketUrl() const;

    QVariantMap inputMetadata() const;

    void setRunning(bool running);

    /**
     * @brief Set the metadata of the input ports for this run, by port ID.
     */
    void setInputMetadata(const QVariantMap &metadata);

    /**
     * @brief Tell the page what the master clock shows right now.
     */
    void setTimeAnchor(double masterUsec);

public slots:
    void send(const QString &portId, const QVariant &value, bool withTime);
    void setColumns(int revision, const QString &portId, const QStringList &columns);
    void sketchReady(int revision, int width, int height, int pixelWidth, int pixelHeight);
    void sketchError(int revision, const QString &message, int line);
    void canvasResized(int revision, int width, int height, int pixelWidth, int pixelHeight);
    void log(const QString &level, const QString &message, int line);

signals:
    void runningChanged(bool running);
    void portsChanged();
    void timeAnchorChanged(const QVariantMap &anchor);
    void optionsChanged();
    void inputMetadataChanged();
    void dataReceived(const QString &portId, const QVariant &value);

private:
    P5SketchModule *m_mod;
    bool m_running{false};
    QVariantMap m_timeAnchor;
    QVariantMap m_inputMetadata;
};

/**
 * @brief Object exposed to the Studio page (as "studio") via QWebChannel.
 */
class StudioBridge : public PageBridge
{
    Q_OBJECT
    Q_PROPERTY(QString sketch READ sketch NOTIFY sketchChanged)
    Q_PROPERTY(QVariantList ports READ ports NOTIFY portsChanged)
    Q_PROPERTY(QVariantMap options READ options NOTIFY optionsChanged)
    Q_PROPERTY(QString sketchFilesPath READ sketchFilesPath NOTIFY optionsChanged)
    Q_PROPERTY(QString mediaAccess READ mediaAccess NOTIFY optionsChanged)
    Q_PROPERTY(bool runActive READ runActive NOTIFY stateChanged)
    Q_PROPERTY(QString moduleState READ moduleState NOTIFY stateChanged)
    Q_PROPERTY(QString assetsStatus READ assetsStatus NOTIFY assetsStatusChanged)
    Q_PROPERTY(QStringList inputTypes READ inputTypes CONSTANT)
    Q_PROPERTY(QStringList outputTypes READ outputTypes CONSTANT)
    Q_PROPERTY(QStringList screens READ screens NOTIFY screensChanged)
    Q_PROPERTY(bool stageFullscreen READ stageFullscreen NOTIFY stageFullscreenChanged)
    Q_PROPERTY(QString p5Version READ p5Version CONSTANT)
public:
    explicit StudioBridge(P5SketchModule *mod);

    QString sketch() const;
    QVariantList ports() const;
    QVariantMap options() const;
    QString sketchFilesPath() const;
    QString mediaAccess() const;
    bool runActive() const;
    QString moduleState() const;
    QString assetsStatus() const;
    QStringList inputTypes() const;
    QStringList outputTypes() const;
    QStringList screens() const;
    bool stageFullscreen() const;
    QString p5Version() const;

    /**
     * @brief Whether the ports panel has edits that were not applied.
     */
    bool portEditsPending() const;

    /**
     * @brief Add a line to the console. It is kept for a Studio that is opened later.
     */
    void appendConsole(const QString &level, const QString &text, int line, const QString &source);

public slots:
    void setSketch(const QString &source);
    void play();
    void autoRefresh();
    void stopSketch();
    QString applyPorts(const QVariantList &ports);
    void setPortEditsPending(bool pending);
    void setOptions(const QVariantMap &options);
    void setMediaAccess(const QString &access);
    void downloadAssets();
    void showStage();
    void setStageFullscreen(bool fullscreen);
    void openSketchFiles();
    QVariantList consoleHistory() const;

signals:
    void sketchChanged();
    void portsChanged();
    void optionsChanged();
    void stateChanged();
    void assetsStatusChanged();
    void screensChanged();
    void stageFullscreenChanged();
    void consoleMessage(const QString &level, const QString &text, int line, const QString &source);

private:
    P5SketchModule *m_mod;
    bool m_portEditsPending{false};
    QVariantList m_consoleHistory;
};

} // namespace Syntalos::P5
