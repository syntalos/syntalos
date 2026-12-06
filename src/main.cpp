/*
 * Copyright (C) 2016-2026 Matthias Klumpp <matthias@tenstral.net>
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

#include "config.h"

#ifdef SY_SHARED_MIMALLOC
// prefer mimalloc for standard new/delete
#include <mimalloc-new-delete.h>
#endif

#include <QApplication>
#include <QCommandLineParser>
#include <QDBusConnection>
#include <QDir>
#include <QSurfaceFormat>
#include <QTimer>
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wzero-as-null-pointer-constant"
#include <gst/gst.h>
#include <pipewire/pipewire.h>
#pragma GCC diagnostic pop

#include <unordered_map>

#include "symemopt.h"
#include "qmeta.h"
#include "logging.h"
#include "mainwindow.h"
#include "dbuscontrol.h"
#include "uiprompts.h"
#include "utils/misc.h"
#include "utils/resourceinfo.h"

#include <random>

int main(int argc, char *argv[])
{
#ifndef SY_PREFER_WAYLAND
    qputenv("QT_QPA_PLATFORM", "xcb");
#endif

    // set random seed
    std::random_device rd;
    srand(static_cast<uint>(rd()));

    // raise the file descriptor limit before anything allocates descriptors
    const auto fdLimitRes = raiseFdLimit();

    // initialize PipeWire
    pw_init(&argc, &argv);

    // initialize GStreamer so modules can use it if they need to
    gst_init(&argc, &argv);

    // use mimalloc as allocator for PMR and OpenCV Mats
    configureMimallocDefaultAllocator();

    // Debugging: Tune the Glibc allocator parameters
    //! configureGlibcAllocator();

#if !QT_CONFIG(opengles2)
    // the shaders need OpenGL 4.1 in core profile, which some platforms only provide if requested
    // explicitly. This must be set before QApplication exists, so context sharing keeps working.
    QSurfaceFormat glFormat;
    glFormat.setVersion(4, 1);
    glFormat.setProfile(QSurfaceFormat::CoreProfile);
    QSurfaceFormat::setDefaultFormat(glFormat);
#endif

    // set up GUI application and application details
    QApplication app(argc, argv);
    app.setApplicationName("Syntalos");
    app.setApplicationVersion(syntalosVersionFull());
    app.setWindowIcon(QIcon(QStringLiteral(":/icons/appicon")));

    // we deliberately do not set an organization, so QSettings
    // and other will use the app name only
    app.setOrganizationName(QString());
    app.setOrganizationDomain(QString());

    // register some datatypes with the Qt type system
    registerSyMetaTypes();

    // parse command-line arguments
    QCommandLineParser parser;
    parser.setApplicationDescription("Syntalos");
    parser.addHelpOption();
    parser.addVersionOption();

    parser.addPositionalArgument("project", QStringLiteral("Syntalos project file to open on startup."), "[project]");

    QCommandLineOption optnVerbose(QStringList() << "verbose", QStringLiteral("Increase console logging output."));
    parser.addOption(optnVerbose);

    QCommandLineOption optnExportDir(
        QStringList() << "o" << "export-dir",
        QStringLiteral("Override the data export base directory set in the project file."),
        "directory");
    parser.addOption(optnExportDir);

    QCommandLineOption optnAutoRun(
        QStringList() << "r" << "run",
        QStringLiteral("Automatically start a run immediately after the project has been loaded."));
    parser.addOption(optnAutoRun);

    QCommandLineOption optnRunFor(
        QStringList() << "t" << "run-for",
        QStringLiteral(
            "Automatically start a run and stop it after the given number of seconds, "
            "then quit the application. Implies --run."),
        "seconds");
    parser.addOption(optnRunFor);

    QCommandLineOption optnEphemeralRun(
        QStringList() << "ephemeral",
        QStringLiteral("If --run* is passed, run the project file without saving any experiment data."));
    parser.addOption(optnEphemeralRun);

    QCommandLineOption optnNonInteractive(
        QStringList() << "n" << "non-interactive",
        QStringLiteral(
            "Do not show modal dialogs that require user interaction, log errors instead and answer "
            "questions conservatively. Useful when auto-running a project file or when remote-controlling Syntalos."));
    parser.addOption(optnNonInteractive);

    QCommandLineOption optnStatsOut(
        QStringList() << "stats-out",
        QStringLiteral("Write statistics of every completed run as JSON to the given file (replacing it)."),
        "file");
    parser.addOption(optnStatsOut);

    QCommandLineOption optnNetControlPort(
        QStringList() << "net-control-port",
        QStringLiteral("Override the ZMQ controller/command port for this run (does not persist)."),
        "port");
    parser.addOption(optnNetControlPort);

    QCommandLineOption optnNetFeedbackPort(
        QStringList() << "net-feedback-port",
        QStringLiteral("Override the ZMQ feedback/ACK port for this run (does not persist)."),
        "port");
    parser.addOption(optnNetFeedbackPort);

    parser.process(app);
    Syntalos::setNonInteractiveMode(parser.isSet(optnNonInteractive));

    // fetch project filename to open
    const auto positionalArgs = parser.positionalArguments();
    const auto projectFname = positionalArgs.isEmpty() ? QString() : positionalArgs.last();

    // fetch automation / testing options
    const int runForSecs = parser.isSet(optnRunFor) ? parser.value(optnRunFor).toInt() : -1;
    const bool autoRun = parser.isSet(optnAutoRun) || runForSecs > 0;

    // ensure we only ever run one instance of the application, by claiming our
    // well-known D-Bus name (which also hosts the D-Bus control interface)
    {
        auto bus = QDBusConnection::sessionBus();
        if (bus.isConnected() && !bus.registerService(QString::fromLatin1(SY_DBUS_SERVICE_NAME))) {
            qCritical().noquote() << "Another instance of Syntalos is already running. "
                                     "Only one instance may run at a time, please close it first.";
            return SY_EXIT_ALREADY_RUNNING;
        }
    }

    // at this point, we have all startup information and can launch the logging system
    // before anything tries to log using it.
    initializeSyLogSystem(
        parser.isSet(optnVerbose) ? quill::LogLevel::Debug : quill::LogLevel::Info,
        QDir(appDataRootDir()).filePath(QStringLiteral("logs")));
    if (!currentLogFilePath().isEmpty())
        LOG_DEBUG(logRoot, "Logging to file: {}", currentLogFilePath());
    if (!fdLimitRes)
        LOG_WARNING(logRoot, "Unable to raise the file descriptor limit: {}", fdLimitRes.error());
    else if (fdLimitRes->first != fdLimitRes->second)
        LOG_DEBUG(logRoot, "Raised file descriptor limit from {} to {}", fdLimitRes->first, fdLimitRes->second);

    // launch Syntalos with the provided options
    auto w = std::make_unique<MainWindow>();

    // apply transient network port overrides before show(), so that
    // restoreState() in showEvent does not start the network worker
    // with stale default ports (by setting the net action states)
    {
        const int netCtlPort = parser.isSet(optnNetControlPort) ? parser.value(optnNetControlPort).toInt() : -1;
        const int netFbPort = parser.isSet(optnNetFeedbackPort) ? parser.value(optnNetFeedbackPort).toInt() : -1;
        if (netCtlPort >= 0 || netFbPort >= 0)
            w->setNetPortOverrides(netCtlPort, netFbPort);
    }

    if (parser.isSet(optnStatsOut))
        w->setRunStatisticsOutputFile(parser.value(optnStatsOut));

    // allow other local applications to control this instance
    Syntalos::DBusControlAdaptor::registerOnSessionBus(w.get());

    // we can show the main window now
    w->show();

    if (autoRun) {
        // automation-specific options
        const auto overrideExportDir = parser.value(optnExportDir);
        const bool ephemeralRun = parser.isSet(optnEphemeralRun);

        if (projectFname.isEmpty()) {
            qCritical().noquote()
                << "No project filename specified, despite requesting autorun. Please specify a project file to run.";
            return SY_EXIT_LOAD_ERROR;
        }
        if (!overrideExportDir.isEmpty())
            w->setExportDirOverride(overrideExportDir);
        w->scheduleProjectAutorun(projectFname, ephemeralRun, runForSecs);
    } else {
        if (!projectFname.isEmpty()) {
            const auto overrideExportDir = parser.value(optnExportDir);
            if (!overrideExportDir.isEmpty())
                w->setExportDirOverride(overrideExportDir);

            QTimer::singleShot(0, w.get(), [win = w.get(), projectFname]() {
                win->openProjectFile(projectFname);
            });
        }
    }

    // run application
    auto rc = app.exec();

    // cleanup
    gst_deinit();
    pw_deinit();
    shutdownSyLogSystem();

    return rc;
}
