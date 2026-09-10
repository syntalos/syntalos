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

using namespace Syntalos::P5;

SY_DEFINE_LOG_CATEGORY(logAssets, "p5sketch.assets");

// Pinned third-party assets. Bumping a version requires new hashes:
//   curl -sL <url> | sha256sum
static const QList<WebAsset> ASSET_MANIFEST = {
    {"p5",
     "2.3.3",   "p5.min.js",
     "https://cdn.jsdelivr.net/npm/p5@2.3.3/lib/p5.min.js",                                         "3f8a0c739bd3c6350e239ff7187d38656ed2247e30a2b8084fd16a91e6e843ac",
     990372},
    {"codemirror",
     "5.65.21", "codemirror.min.js",
     "https://cdnjs.cloudflare.com/ajax/libs/codemirror/5.65.21/codemirror.min.js",                 "d649a8d6bd5d0ca9bb3bef8212c9de6fa5599af3e3fe2898f94861dfe87bea7d",
     173263},
    {"codemirror",
     "5.65.21", "codemirror.min.css",
     "https://cdnjs.cloudflare.com/ajax/libs/codemirror/5.65.21/codemirror.min.css",                "22f18b4dec95cc981a96f8e69f61f595314162fd102ba401abcd20b0674d9846",
     7648  },
    {"codemirror",
     "5.65.21", "mode/javascript/javascript.min.js",
     "https://cdnjs.cloudflare.com/ajax/libs/codemirror/5.65.21/mode/javascript/javascript.min.js", "27000d6767ec22d01d40653edc948837e749ff9f65f765fe7d3ca526f9943da6",
     17520 },
    {"codemirror",
     "5.65.21", "addon/edit/closebrackets.min.js",
     "https://cdnjs.cloudflare.com/ajax/libs/codemirror/5.65.21/addon/edit/closebrackets.min.js",   "d48f92696b5cd5dc27055c73d1c34c4fa4e4e1e5e7b5baea58e5c23ca9777a36",
     3565  },
    {"codemirror",
     "5.65.21", "addon/edit/matchbrackets.min.js",
     "https://cdnjs.cloudflare.com/ajax/libs/codemirror/5.65.21/addon/edit/matchbrackets.min.js",   "d0676055ec033a6f8f8f225b3fe47f8b6b2388e5beba4765d24152f106077806",
     3120  },
    {"codemirror",
     "5.65.21", "theme/material-darker.min.css",
     "https://cdnjs.cloudflare.com/ajax/libs/codemirror/5.65.21/theme/material-darker.min.css",     "d887fbedf8a98f09a7ec0af72b5160b25e1197ae421f8cadef1d8f44d25d08d1",
     2317  },
};

static bool fileMatchesSha256(const QString &path, const QString &sha256Hex)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return false;
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!hash.addData(&f))
        return false;
    return QString::fromLatin1(hash.result().toHex()).compare(sha256Hex, Qt::CaseInsensitive) == 0;
}

AssetManager::AssetManager(QObject *parent)
    : QObject(parent),
      m_assets(ASSET_MANIFEST)
{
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
    return QDir(assetRootDir()).filePath(asset.dirName() + QLatin1Char('/') + asset.relPath);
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
    Status newStatus = Status::READY;
    for (const auto &a : m_assets) {
        const auto path = filePath(a);
        if (!QFile::exists(path)) {
            newStatus = Status::MISSING;
            break;
        }
        if (!fileMatchesSha256(path, a.sha256Hex)) {
            SY_LOG_WARNING(logAssets, "Web asset failed verification: {}", path.toStdString());
            newStatus = Status::CORRUPT;
            // keep checking for missing files, as MISSING is the more actionable state
        }
    }
    if (newStatus != m_status) {
        m_status = newStatus;
        Q_EMIT statusChanged(m_status);
    }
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
        "If this computer has no internet access, download the following files on another machine "
        "and place them at the listed locations:\n\n");
    for (const auto &a : m_assets)
        text += QStringLiteral("%1\n  -> %2\n\n").arg(a.url, filePath(a));
    return text;
}

void AssetManager::requestDownloadInteractive(QWidget *parent)
{
    if (m_dialogOpen || m_status == Status::DOWNLOADING)
        return;
    m_dialogOpen = true;

    QStringList urls;
    for (const auto &a : m_assets)
        urls << a.url;

    auto *box = new QMessageBox(parent);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setWindowTitle(QStringLiteral("Download p5.js components"));
    box->setIcon(QMessageBox::Question);
    box->setText(QStringLiteral(
                     "The p5.js Sketch module needs the p5.js library (v%1) and the CodeMirror editor (v%2) "
                     "to work. These have not been downloaded yet.\n\n"
                     "Download about %3 KiB from the following locations now?")
                     .arg(libVersion(QStringLiteral("p5")), libVersion(QStringLiteral("codemirror")))
                     .arg(totalSize() / 1024));
    box->setDetailedText(urls.join(QLatin1Char('\n')) + QStringLiteral("\n\n") + manualInstructions());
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
        verifyAll();
        Q_EMIT downloadFinished(true, {});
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
        finishDownload(true, {});
        return;
    }

    const auto asset = m_queue.first();
    Q_EMIT downloadProgress(QStringLiteral("Downloading %1 ...").arg(asset.url));

    QNetworkRequest req{QUrl(asset.url)};
    req.setTransferTimeout(60 * 1000);
    req.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("Syntalos-p5sketch"));
    // CDNs may serve slightly different bytes for some compressed encodings; always fetch the canonical file
    req.setRawHeader("Accept-Encoding", "identity");
    m_activeReply = m_nam->get(req);
}

void AssetManager::onReplyFinished(QNetworkReply *reply)
{
    reply->deleteLater();
    if (reply != m_activeReply)
        return;
    m_activeReply = nullptr;

    if (m_queue.isEmpty()) {
        finishDownload(false, QStringLiteral("Internal error: download queue is empty."));
        return;
    }
    const auto asset = m_queue.takeFirst();

    if (reply->error() != QNetworkReply::NoError) {
        finishDownload(false, QStringLiteral("Failed to download %1: %2").arg(asset.url, reply->errorString()));
        return;
    }

    const auto data = reply->readAll();
    const auto hashHex = QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
    if (hashHex.compare(asset.sha256Hex, Qt::CaseInsensitive) != 0) {
        finishDownload(
            false,
            QStringLiteral("Checksum mismatch for %1 (expected %2, got %3). The download was discarded.")
                .arg(asset.url, asset.sha256Hex, hashHex));
        return;
    }

    const auto path = filePath(asset);
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) {
        finishDownload(false, QStringLiteral("Unable to create directory for %1").arg(path));
        return;
    }
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly) || f.write(data) != data.size() || !f.commit()) {
        finishDownload(false, QStringLiteral("Unable to write %1: %2").arg(path, f.errorString()));
        return;
    }

    downloadNext();
}

void AssetManager::finishDownload(bool success, const QString &error)
{
    m_queue.clear();
    // check what we have now, this also leaves the DOWNLOADING state
    verifyAll();
    Q_EMIT downloadFinished(success, error);
}
