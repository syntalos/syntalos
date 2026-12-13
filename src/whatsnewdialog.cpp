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

#include "whatsnewdialog.h"
#include "ui_whatsnewdialog.h"

#include <algorithm>
#include <QDesktopServices>
#include <QFile>
#include <QIcon>
#include <QPushButton>
#include <QUrl>
#include <QVariantHash>
#include <QVariantList>
#include <QVersionNumber>

#include "utils/misc.h"
#include "utils/tomlutils.h"

constexpr const char *kBodyCss =
    "<style>"
    "h1, h2, h3 { margin-top: 0.6em; margin-bottom: 0.2em; }"
    "p { margin: 0.3em 0; }"
    "a { text-decoration: none; }"
    "</style>";

static QString changelogAnchorUrl(const QString &version)
{
    QString anchor;
    for (const QChar &c : version) {
        if (c.isDigit())
            anchor.append(c);
    }

    return QStringLiteral("https://syntalos.org/get/changes/#version-%1").arg(anchor);
}

static QIcon themeIconWithFallbacks(const QString &name, const QStringList &fallbacks)
{
    if (!name.isEmpty() && QIcon::hasThemeIcon(name))
        return QIcon::fromTheme(name);
    for (const auto &fb : fallbacks) {
        if (QIcon::hasThemeIcon(fb))
            return QIcon::fromTheme(fb);
    }

    return QIcon::fromTheme(name);
}

/**
 * Collect all entries for versions newer than @previousVersion, up to and
 * including @currentVersion, with the newest version first.
 */
static QList<QVariantHash> findEntries(const QString &previousVersion, const QString &currentVersion)
{
    QFile rc(QStringLiteral(":/texts/whatsnew.toml"));
    if (!rc.open(QIODevice::ReadOnly))
        return {};

    QString parseError;
    const auto data = parseTomlData(rc.readAll(), parseError);
    if (!parseError.isEmpty())
        return {};

    const auto prevVer = QVersionNumber::fromString(previousVersion);
    const auto curVer = QVersionNumber::fromString(currentVersion);

    QList<std::pair<QVersionNumber, QVariantHash>> found;
    const auto entries = data.value("entry", QVariantList()).toList();
    for (const auto &v : entries) {
        const auto entry = v.toHash();
        const auto entryVer = QVersionNumber::fromString(entry.value("version").toString());
        if (entryVer.isNull())
            continue;
        if (entryVer > prevVer && entryVer <= curVer)
            found.append({entryVer, entry});
    }

    std::stable_sort(found.begin(), found.end(), [](const auto &a, const auto &b) {
        return a.first > b.first;
    });

    QList<QVariantHash> result;
    result.reserve(found.size());
    for (const auto &[ver, entry] : found)
        result.append(entry);
    return result;
}

WhatsNewDialog::WhatsNewDialog(const QString &previousVersion, const QString &currentVersion, QWidget *parent)
    : QDialog(parent),
      ui(new Ui::WhatsNewDialog)
{
    ui->setupUi(this);
    setWindowTitle(QStringLiteral("Syntalos has been updated"));

    const auto entries = findEntries(previousVersion, currentVersion);
    QVariantHash currentEntry;
    if (!entries.isEmpty()
        && QVersionNumber::fromString(entries.first().value("version").toString())
               == QVersionNumber::fromString(currentVersion))
        currentEntry = entries.first();

    // Banner icon (theme-driven, with safe fallbacks)
    const QIcon bannerIcon = themeIconWithFallbacks(
        QStringLiteral("package-new"),
        {QStringLiteral("package-x-generic"), QStringLiteral("emblem-favorite")});
    ui->iconLabel->setPixmap(bannerIcon.pixmap(48, 48));
    setWindowIcon(bannerIcon);

    // Title
    const auto title = currentEntry.value("title").toString().trimmed();
    if (title.isEmpty())
        ui->titleLabel->setText(QStringLiteral("Welcome to Syntalos %1!").arg(currentVersion));
    else
        ui->titleLabel->setText(title);

    // Released versions have no VCS suffix, so a difference between the plain and the full version string
    // means we are running a development build.
    const QString fullVersion = Syntalos::syntalosVersionFull();
    const bool isDevBuild = fullVersion != currentVersion;
    QString subtitle = QStringLiteral("Updated from v%1 ➜ v%2").arg(previousVersion, currentVersion);
    if (isDevBuild)
        subtitle += QStringLiteral(" — development build %1").arg(fullVersion);
    ui->subtitleLabel->setText(subtitle);
    auto subPalette = ui->subtitleLabel->palette();
    subPalette.setColor(QPalette::WindowText, palette().color(QPalette::Disabled, QPalette::WindowText));
    ui->subtitleLabel->setPalette(subPalette);

    // Body
    auto bodyPalette = ui->bodyBrowser->palette();
    bodyPalette.setColor(QPalette::Normal, QPalette::Base, this->palette().color(QPalette::Normal, QPalette::Window));
    ui->bodyBrowser->setPalette(bodyPalette);

    QString bodyHtml;
    if (entries.size() == 1 && !currentEntry.isEmpty()) {
        bodyHtml = currentEntry.value("body").toString().trimmed();
    } else {
        // show the highlights of every release since the previous version, each in its own section
        for (const auto &entry : entries) {
            const auto entryBody = entry.value("body").toString().trimmed();
            if (entryBody.isEmpty())
                continue;
            if (!bodyHtml.isEmpty())
                bodyHtml += QStringLiteral("<hr/>");
            bodyHtml += QStringLiteral("<h2>Syntalos %1</h2>").arg(entry.value("version").toString().toHtmlEscaped());
            bodyHtml += entryBody;
        }
    }

    QString finalBody = QString::fromUtf8(kBodyCss);
    if (isDevBuild) {
        finalBody += QStringLiteral("<p><b>This is a development version that contains unreleased changes!</b></p>");
    }
    if (bodyHtml.isEmpty()) {
        finalBody += QStringLiteral(
            "<p>This release contains fixes and improvements.</p>"
            "<p>A full list of changes included in this version is available online.<br/>"
            "You can view the changelog by clicking the <em>View all changes</em> button below.</p>");
    } else {
        finalBody += bodyHtml;
    }
    ui->bodyBrowser->setHtml(finalBody);

    const QString linkUrl = changelogAnchorUrl(currentVersion);
    const QIcon linkIcon = themeIconWithFallbacks(
        QStringLiteral("globe"),
        {QStringLiteral("applications-internet"), QStringLiteral("internet-web-browser")});

    auto linkButton = ui->buttonBox->addButton(QStringLiteral("View all changes"), QDialogButtonBox::ActionRole);
    linkButton->setIcon(linkIcon);
    linkButton->setDefault(true);
    linkButton->setAutoDefault(true);
    connect(linkButton, &QPushButton::clicked, this, [linkUrl]() {
        QDesktopServices::openUrl(QUrl(linkUrl));
    });
}

WhatsNewDialog::~WhatsNewDialog()
{
    delete ui;
}
