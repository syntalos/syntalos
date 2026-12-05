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

#include "assetmanager.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QMessageBox>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSaveFile>
#include <syntalos-mlink>
#include <toml++/toml.h>

using namespace Syntalos::P5;
using namespace Qt::StringLiterals;

SY_DEFINE_LOG_CATEGORY(logAssets, "p5sketch.assets");

static bool fileMatchesSha256(const QString &path, const QString &sha256Hex)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return false;
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!hash.addData(&f))
        return false;
    return hash.result().toHex() == sha256Hex.toLatin1();
}

std::expected<QList<WebAsset>, QString> AssetManager::loadManifest(const QString &fname)
{
    toml::table manifest;
    try {
        manifest = toml::parse_file(fname.toStdString());
    } catch (const toml::parse_error &e) {
        return std::unexpected(QStringLiteral("Unable to read %1: %2").arg(fname, QString::fromUtf8(e.what())));
    }

    QList<WebAsset> assets;
    for (const auto &[name, node] : manifest) {
        const auto *lib = node.as_table();
        const auto *files = lib ? lib->get_as<toml::array>("files") : nullptr;
        if (!files)
            continue;

        const auto version = QString::fromStdString((*lib)["version"].value_or(std::string()));
        auto baseUrl = QString::fromStdString((*lib)["base_url"].value_or(std::string()));
        baseUrl.replace(QStringLiteral("{version}"), version);

        for (const auto &entry : *files) {
            const auto *file = entry.as_table();
            if (!file)
                continue;
            WebAsset asset;
            asset.lib = QString::fromUtf8(name.str());
            asset.version = version;
            asset.relPath = QString::fromStdString((*file)["path"].value_or(std::string()));
            asset.url = baseUrl + QLatin1Char('/') + asset.relPath;
            asset.sha256Hex = QString::fromStdString((*file)["sha256"].value_or(std::string())).toLower();
            asset.size = (*file)["size"].value_or(int64_t(0));
            if (version.isEmpty() || asset.relPath.isEmpty() || asset.sha256Hex.isEmpty()
                || !baseUrl.startsWith("https://"_L1))
                return std::unexpected(
                    QStringLiteral("The entry for '%1/%2' in %3 is incomplete.").arg(asset.lib, asset.relPath, fname));
            assets << asset;
        }
    }

    if (assets.isEmpty())
        return std::unexpected(QStringLiteral("%1 does not list any files.").arg(fname));
    return assets;
}

AssetManager::AssetManager(const QList<WebAsset> &assets, QObject *parent)
    : QObject(parent),
      m_assets(assets)
{
    // from now on, a change of the status means that the files have changed
    verifyAll();
}

QString AssetManager::assetRootDir()
{
    static const QString rootDir = [] {
        const auto cacheDir = Syntalos::moduleCacheDir();
        if (!cacheDir) {
            SY_LOG_ERROR(logAssets, "{}", cacheDir.error());
            return QString();
        }
        return QDir(QString::fromStdString(cacheDir->string())).filePath(QStringLiteral("webassets"));
    }();
    return rootDir;
}

QString AssetManager::filePath(const WebAsset &asset) const
{
    return QDir(assetRootDir()).filePath(asset.lib + QLatin1Char('/') + asset.relPath);
}

QString AssetManager::libVersion(const QString &lib) const
{
    for (const auto &a : m_assets) {
        if (a.lib == lib)
            return a.version;
    }
    return {};
}

void AssetManager::verifyAll()
{
    // without a manifest, we do not know what we need
    Status newStatus = m_assets.isEmpty() ? Status::MISSING : Status::READY;
    for (const auto &a : m_assets) {
        const auto path = filePath(a);
        if (!QFile::exists(path)) {
            newStatus = Status::MISSING;
            break;
        }
        // keep looking for missing files, they matter more than damaged ones
        if (!fileMatchesSha256(path, a.sha256Hex))
            newStatus = Status::CORRUPT;
    }
    if (newStatus == m_status)
        return;

    if (newStatus == Status::CORRUPT)
        SY_LOG_WARNING(
            logAssets,
            "Downloaded files in {} do not have the expected content.",
            assetRootDir().toStdString());
    m_status = newStatus;
    Q_EMIT statusChanged(m_status);
}

AssetManager::Status AssetManager::status()
{
    if (m_status != Status::READY && m_status != Status::DOWNLOADING)
        verifyAll();
    return m_status;
}

QString AssetManager::statusString()
{
    switch (status()) {
    case Status::READY:
        return QStringLiteral("ready");
    case Status::MISSING:
        return QStringLiteral("missing");
    case Status::CORRUPT:
        return QStringLiteral("corrupt");
    case Status::DOWNLOADING:
        return QStringLiteral("downloading");
    }
    return QStringLiteral("unknown");
}

bool AssetManager::isReady()
{
    return status() == Status::READY;
}

qint64 AssetManager::totalSize() const
{
    qint64 total = 0;
    for (const auto &a : m_assets)
        total += a.size;
    return total;
}

QString AssetManager::manualInstructions() const
{
    QString text = QStringLiteral(
        "On a computer without internet access, download these files elsewhere and put them "
        "at the given place:\n\n");
    for (const auto &a : m_assets)
        text += QStringLiteral("%1\n  -> %2\n\n").arg(a.url, filePath(a));
    return text;
}

void AssetManager::requestDownloadInteractive(QWidget *parent)
{
    if (m_dialogOpen || m_status == Status::DOWNLOADING)
        return;
    m_dialogOpen = true;

    QStringList libs;
    for (const auto &a : m_assets) {
        const auto lib = QStringLiteral("%1 %2").arg(a.lib, a.version);
        if (!libs.contains(lib))
            libs << lib;
    }

    auto *box = new QMessageBox(parent);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setWindowTitle(QStringLiteral("Download p5.js"));
    box->setIcon(QMessageBox::Question);
    box->setText(QStringLiteral(
                     "Sketches need p5.js and an editor component (%1), which are not part of Syntalos.\n\n"
                     "Download them now? This is about %2 KiB and only needed once.")
                     .arg(libs.join(QStringLiteral(", ")))
                     .arg(totalSize() / 1024));
    box->setDetailedText(manualInstructions());
    box->setStandardButtons(QMessageBox::Yes | QMessageBox::No);
    box->setDefaultButton(QMessageBox::Yes);
    connect(box, &QMessageBox::finished, this, [this, box](int) {
        m_dialogOpen = false;
        if (box->clickedButton() == box->button(QMessageBox::Yes))
            startDownload();
    });
    box->open();
}

void AssetManager::startDownload()
{
    if (m_status == Status::DOWNLOADING)
        return;

    m_queue.clear();
    for (const auto &a : m_assets) {
        if (!fileMatchesSha256(filePath(a), a.sha256Hex))
            m_queue << a;
    }
    if (m_queue.isEmpty()) {
        finishDownload({});
        return;
    }

    if (!m_nam) {
        m_nam = new QNetworkAccessManager(this);
        connect(m_nam, &QNetworkAccessManager::finished, this, &AssetManager::onReplyFinished);
    }

    m_status = Status::DOWNLOADING;
    Q_EMIT statusChanged(m_status);
    downloadNext();
}

void AssetManager::downloadNext()
{
    if (m_queue.isEmpty()) {
        finishDownload({});
        return;
    }

    const auto asset = m_queue.first();
    Q_EMIT downloadProgress(QStringLiteral("Downloading %1 ...").arg(asset.url));

    QNetworkRequest req{QUrl(asset.url)};
    req.setTransferTimeout(60 * 1000);
    req.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("Syntalos-p5sketch"));
    // CDNs may serve slightly different bytes for some compressed encodings; always fetch the canonical file
    req.setRawHeader("Accept-Encoding", "identity");
    m_nam->get(req);
}

void AssetManager::onReplyFinished(QNetworkReply *reply)
{
    reply->deleteLater();
    const auto asset = m_queue.takeFirst();

    if (reply->error() != QNetworkReply::NoError) {
        finishDownload(
            std::unexpected(QStringLiteral("Failed to download %1: %2").arg(asset.url, reply->errorString())));
        return;
    }

    const auto data = reply->readAll();
    const auto hashHex = QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
    if (hashHex != asset.sha256Hex) {
        finishDownload(
            std::unexpected(
                QStringLiteral("Checksum mismatch for %1 (expected %2, got %3). The download was discarded.")
                    .arg(asset.url, asset.sha256Hex, hashHex)));
        return;
    }

    const auto path = filePath(asset);
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) {
        finishDownload(std::unexpected(QStringLiteral("Unable to create directory for %1").arg(path)));
        return;
    }
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly) || f.write(data) != data.size() || !f.commit()) {
        finishDownload(std::unexpected(QStringLiteral("Unable to write %1: %2").arg(path, f.errorString())));
        return;
    }

    downloadNext();
}

void AssetManager::finishDownload(const std::expected<void, QString> &result)
{
    m_queue.clear();
    // check what we have now, this also leaves the DOWNLOADING state
    verifyAll();

    if (!result)
        Q_EMIT downloadFailed(result.error());
    else if (m_status != Status::READY)
        Q_EMIT downloadFailed(
            QStringLiteral("Syntalos does not know which files to download, its installation is incomplete."));
}
