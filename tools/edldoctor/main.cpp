/*
 * Copyright (C) 2026 Matthias Klumpp <matthias@tenstral.net>
 *
 * Licensed under the GNU Lesser General Public License Version 3
 *
 * This library is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published by
 * the Free Software Foundation, either version 3 of the license, or
 * (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this library.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <QApplication>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QJsonDocument>
#include <cstring>
#include <iostream>
#include <memory>

#include "appstyle.h"
#include "config.h"
#include "doctor.h"
#include "doctorwindow.h"
#include "logging.h"
#include "scanreport.h"
#include "utils/style.h"

using namespace EdlDoctor;

namespace
{

void setupParser(QCommandLineParser &parser, const QCommandLineOption &optScan, const QCommandLineOption &optJson)
{
    parser.setApplicationDescription(QStringLiteral(
        "EDL Doctor\n\nRepair broken EDL recordings and merge externally generated data into a unified EDL "
        "structure."));
    parser.addHelpOption();
    parser.addVersionOption();
    parser.addOption(optScan);
    parser.addOption(optJson);
    parser.addPositionalArgument(QStringLiteral("directory"), QStringLiteral("Folder with recordings to check."));
}

int runScan(const QString &dir, bool json)
{
    const auto scan = scanDirectory(dir);
    if (!scan) {
        std::cerr << scan.error().message.toStdString() << std::endl;
        return 1;
    }
    if (json)
        std::cout << QJsonDocument(scanResultToJson(*scan)).toJson().toStdString();
    else
        std::cout << scanResultToText(*scan).toStdString() << std::endl;
    return 0;
}

} // namespace

int main(int argc, char *argv[])
{
    // a scan prints its result to the terminal (so, no QApplication and no display needed)
    bool headless = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--scan") == 0)
            headless = true;
    }

    std::unique_ptr<QCoreApplication> app;
    if (headless)
        app = std::make_unique<QCoreApplication>(argc, argv);
    else
        app = std::make_unique<QApplication>(argc, argv);
    app->setApplicationName(QStringLiteral("syntalos-edldoctor"));
    app->setOrganizationName(QStringLiteral("Syntalos"));
    app->setOrganizationDomain(QStringLiteral("syntalos.org"));
    app->setApplicationVersion(QStringLiteral(PROJECT_VERSION));

    QCommandLineParser parser;
    QCommandLineOption optScan(
        QStringLiteral("scan"),
        QStringLiteral("Check the directory and print found data, without changing anything."));
    QCommandLineOption optJson(QStringLiteral("json"), QStringLiteral("Print the result of --scan as JSON."));
    setupParser(parser, optScan, optJson);
    parser.process(*app);

    Syntalos::initializeSyLogSystem();
    const auto args = parser.positionalArguments();
    const auto dir = args.isEmpty() ? QString() : args.first();

    int ret = 0;
    if (parser.isSet(optJson) && !parser.isSet(optScan)) {
        std::cerr << "The --json option can only be used together with --scan." << std::endl;
        ret = 2;
    } else if (parser.isSet(optScan)) {
        if (dir.isEmpty()) {
            std::cerr << "Please provide the directory to check." << std::endl;
            ret = 2;
        } else {
            ret = runScan(dir, parser.isSet(optJson));
        }
    } else {
        switchIconTheme(QStringLiteral("breeze"));
        qApp->setDesktopFileName(QStringLiteral("org.syntalos.syntalos.edldoctor"));
        qApp->setWindowIcon(QIcon(QStringLiteral(":/icons/edldoctor")));

        DoctorWindow w;
        if (!dir.isEmpty())
            w.setStartDirectory(dir);
        w.show();
        ret = app->exec();
    }

    Syntalos::shutdownSyLogSystem();
    return ret;
}
