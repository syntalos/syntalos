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

#include <QList>
#include <QObject>
#include <QString>
#include <expected>

class QNetworkAccessManager;
class QNetworkReply;
class QWidget;

namespace Syntalos::P5
{

/**
 * @brief One file of a web component (JavaScript library / stylesheet) that is fetched on demand.
 */
struct WebAsset {
    QString lib;       /// short library name, e.g. "p5"
    QString version;   /// pinned version
    QString relPath;   /// path relative to the library directory, e.g. "p5.min.js"
    QString url;       /// download location
    QString sha256Hex; /// expected SHA-256 of the file contents, in lower case
    qint64 size{0};    /// expected size in bytes, to tell the user how much will be downloaded
};

/**
 * @brief Fetches and verifies the third-party web assets (p5.js, CodeMirror) on demand.
 *
 * Nothing here blocks: the consent dialog and the downloads are asynchronous and driven by
 * the Qt event loop, so this can safely be used from within Syntalos link callbacks.
 */
class AssetManager : public QObject
{
    Q_OBJECT
public:
    enum class Status {
        READY,       /// all assets present and verified
        MISSING,     /// at least one asset is missing
        CORRUPT,     /// at least one asset failed hash verification
        DOWNLOADING, /// download in progress
    };

    /**
     * @brief Read the list of files to fetch from the assets.toml of the module.
     */
    static std::expected<QList<WebAsset>, QString> loadManifest(const QString &fname);

    explicit AssetManager(const QList<WebAsset> &assets, QObject *parent = nullptr);

    /// Root directory for all web assets (in the module cache dir, shared between module instances)
    static QString assetRootDir();

    QString filePath(const WebAsset &asset) const;

    /// Version of a library from the manifest
    QString libVersion(const QString &lib) const;

    /**
     * Unless the files are known to be fine or are being downloaded, these check (and hash)
     * them again: they may have been put in place by hand, or by another instance of the module.
     */
    Status status();
    QString statusString();
    bool isReady();

    /// Total download size of all assets in bytes
    qint64 totalSize() const;

    /**
     * @brief Instructions for placing the files manually (e.g. when offline).
     */
    QString manualInstructions() const;

    /**
     * @brief Show a consent dialog (non-modal) and start downloading if the user agrees.
     */
    void requestDownloadInteractive(QWidget *parent);

    /**
     * @brief Start downloading all missing/corrupt assets without asking.
     */
    void startDownload();

signals:
    void statusChanged(Status status);
    void downloadProgress(const QString &message);
    void downloadFinished(bool success, const QString &errorMessage);

private:
    void verifyAll();
    void downloadNext();
    void onReplyFinished(QNetworkReply *reply);
    void finishDownload(bool success, const QString &error);

    QList<WebAsset> m_assets;
    QList<WebAsset> m_queue;
    Status m_status{Status::MISSING};
    bool m_dialogOpen{false};
    QNetworkAccessManager *m_nam{nullptr};
    QNetworkReply *m_activeReply{nullptr};
};

} // namespace Syntalos::P5
