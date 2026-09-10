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

#include "schemehandler.h"

#include <QBuffer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMimeDatabase>
#include <QUrl>
#include <QWebEngineUrlRequestJob>
#include <QWebEngineUrlScheme>
#include <syntalos-mlink>

#include "assetmanager.h"

using namespace Syntalos::P5;
using namespace Qt::StringLiterals;

SY_DEFINE_LOG_CATEGORY(logScheme, "p5sketch.web");

void SyP5SchemeHandler::registerScheme()
{
    // not a local scheme, so pages cannot read file:// URLs: a sketch somebody
    // else wrote should be able to do no more than a website
    QWebEngineUrlScheme scheme(SCHEME);
    scheme.setSyntax(QWebEngineUrlScheme::Syntax::Host);
    scheme.setFlags(
        QWebEngineUrlScheme::SecureScheme | QWebEngineUrlScheme::CorsEnabled | QWebEngineUrlScheme::FetchApiAllowed);
    QWebEngineUrlScheme::registerScheme(scheme);
}

SyP5SchemeHandler::SyP5SchemeHandler(const QString &moduleDir, QObject *parent)
    : QWebEngineUrlSchemeHandler(parent),
      m_moduleDir(moduleDir)
{
}

void SyP5SchemeHandler::setSketchFile(const QString &path, const QByteArray &content, const QByteArray &mimeType)
{
    m_sketchFiles.insert(path, SketchFile{content, mimeType});
}

void SyP5SchemeHandler::setSketchFilesDir(const QString &dir)
{
    m_sketchFilesDir = dir;
}

void SyP5SchemeHandler::requestStarted(QWebEngineUrlRequestJob *job)
{
    const auto url = job->requestUrl();
    const auto host = url.host();
    const auto path = url.path().mid(1);

    QString baseDir;
    if (host == "app"_L1) {
        baseDir = m_moduleDir;
    } else if (host == "assets"_L1) {
        baseDir = AssetManager::assetRootDir();
    } else if (host == "sketch"_L1) {
        const auto file = m_sketchFiles.constFind(path);
        if (file != m_sketchFiles.constEnd()) {
            auto *buf = new QBuffer(job);
            buf->setData(file->content);
            buf->open(QIODevice::ReadOnly);
            job->reply(file->mimeType, buf);
            return;
        }
        baseDir = m_sketchFilesDir;
    }

    // only serve files that are below the directory of the host after resolving symlinks
    const auto root = QDir(baseDir).canonicalPath();
    const auto filePath = QFileInfo(QDir(root).filePath(path)).canonicalFilePath();
    if (baseDir.isEmpty() || root.isEmpty() || !filePath.startsWith(root + QLatin1Char('/'))
        || !QFileInfo(filePath).isFile()) {
        SY_LOG_WARNING(logScheme, "Web resource not found: {}", url.toString().toStdString());
        job->fail(QWebEngineUrlRequestJob::UrlNotFound);
        return;
    }

    auto *file = new QFile(filePath, job);
    if (!file->open(QIODevice::ReadOnly)) {
        job->fail(QWebEngineUrlRequestJob::RequestFailed);
        return;
    }
    const auto mimeType = QMimeDatabase().mimeTypeForFile(filePath, QMimeDatabase::MatchExtension);
    job->reply(mimeType.name().toUtf8(), file);
}
