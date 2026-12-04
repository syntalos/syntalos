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

#include <QApplication>
#include <QIcon>
#include <iostream>
#include <csignal>
#include <sys/prctl.h>
#include <syntalos-mlink>

#include "p5module.h"
#include "schemehandler.h"

using namespace Syntalos;
using namespace Syntalos::P5;

int main(int argc, char *argv[])
{
    // the custom URL scheme must be known before the web engine initializes
    SyP5SchemeHandler::registerScheme();
    QCoreApplication::setAttribute(Qt::AA_ShareOpenGLContexts);

    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("syntalos-p5sketch"));
    app.setOrganizationName(QStringLiteral("Syntalos"));

    // never auto-quit when the last window is closed, Syntalos controls our lifetime
    app.setQuitOnLastWindowClosed(false);

    // Initialize link to Syntalos. There can only be one.
    std::unique_ptr<SyntalosLink> slink;
    try {
        slink = initSyntalosModuleLink({.renameThread = true});
    } catch (const std::exception &e) {
        std::cerr << "Failed to initialize Syntalos module link: " << e.what() << std::endl;
        return 5;
    }

    const auto moduleDir = moduleDataDir();
    if (!moduleDir) {
        std::cerr << "Failed to determine module data directory: " << moduleDir.error() << std::endl;
        return 5;
    }

    // all our windows show the icon of the module
    app.setWindowIcon(QIcon(QString::fromStdString((*moduleDir / "p5sketch.svg").string())));

    P5SketchModule mod(slink.get(), QString::fromStdString(moduleDir->string()));

    // ensure that this process dies with its parent
    prctl(PR_SET_PDEATHSIG, SIGKILL);

    return app.exec();
}
