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
#include <QString>
#include <QWebEngineUrlSchemeHandler>

namespace Syntalos::P5
{

/**
 * @brief Serves everything the module's web pages load.
 *
 * URL layout:
 *  - sy-p5://app/<path>     files from the module directory (studio/, stage/), and
 *                           app/qtwebchannel/qwebchannel.js from the Qt WebChannel resources
 *  - sy-p5://assets/<path>  downloaded libraries
 *  - sy-p5://sketch/<path>  the Stage page (index.html), the sketch (sketch.js) and the Web Worker
 *                           for video frames (frame-socket.js), then the files of the sketch
 *
 * The sketch has a host of its own, so it can load its files with relative URLs
 * like loadImage('cat.png'). A Web Worker must come from the host of its page, which is
 * why frame-socket.js is served from there as well. These built-in names win over files
 * of the sketch with the same name.
 */
class SyP5SchemeHandler : public QWebEngineUrlSchemeHandler
{
    Q_OBJECT
public:
    static constexpr const char *SCHEME = "sy-p5";

    /**
     * @brief Register the URL scheme. Must be called before QApplication is constructed.
     */
    static void registerScheme();

    explicit SyP5SchemeHandler(const QString &moduleDir, QObject *parent = nullptr);

    /**
     * @brief Provide (or replace) what sy-p5://sketch/<path> returns, e.g. the sketch itself.
     */
    void setStageFile(const QString &path, const QByteArray &content, const QByteArray &mimeType);

    /**
     * @brief Set the directory with the files of the sketch, empty if there is none.
     *
     * Only files that are really in @p projectDir are served, a symbolic link can't lead out of it.
     */
    void setSketchFilesDir(const QString &dir, const QString &projectDir);

    void requestStarted(QWebEngineUrlRequestJob *job) override;

private:
    struct StageFile {
        QByteArray content;
        QByteArray mimeType;
    };

    QString m_moduleDir;
    QString m_sketchFilesDir;
    QString m_projectDir;
    QHash<QString, StageFile> m_stageFiles;
};

} // namespace Syntalos::P5
