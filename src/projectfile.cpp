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

#include "projectfile.h"

#include <KTar>
#include <QDir>
#include <QFileInfo>
#include <QTemporaryFile>
#include <utility>
#include <cerrno>
#include <cstring>
#include <sys/stat.h>

#include "engine.h"
#include "flowgraphview.h"

#include "utils/tomlutils.h"
#include "utils/misc.h"
#include "uiprompts.h"

namespace Syntalos
{

// config format API level
static const QString CONFIG_FILE_FORMAT_VERSION = QStringLiteral("1");

static void setStatusText(StatusMessageFn fn, const QString &msg)
{
    if (!fn)
        return;
    fn(msg);
}

static bool saveProjectConfigInternal(
    Engine *engine,
    TestSubjectListModel *subjectList,
    ExperimenterListModel *experimenterList,
    FlowGraphView *graphView,
    const ProjectSettings &ps,
    QFileDevice *file,
    StatusMessageFn statusFn)
{
    auto log = getLogger("board.save");

    KTar tar(file);
    if (!tar.open(QIODevice::WriteOnly)) {
        LOG_WARNING(log, "Unable to open new configuration file for writing.");
        return false;
    }
    setStatusText(statusFn, "Saving configuration to file...");

    QDir confBaseDir(QStringLiteral("%1/..").arg(file->fileName()));

    // Ensure all mtimes are the same for deterministic serialization. Store the creation timestamp explicitly,
    // at second-precision.
    const auto timeCreated = QDateTime::fromSecsSinceEpoch(QDateTime::currentSecsSinceEpoch());
    const auto writeEntry = [&](const QString &name, const QByteArray &data) {
        return tar.writeFile(name, data, 0100644, QString(), QString(), timeCreated, timeCreated, timeCreated);
    };
    const auto writeDirEntry = [&](const QString &name) {
        return tar.writeDir(name, QString(), QString(), 040755, timeCreated, timeCreated, timeCreated);
    };

    // save basic settings
    QVariantHash settings;
    settings.insert("version_format", CONFIG_FILE_FORMAT_VERSION);
    settings.insert("version_app", QCoreApplication::applicationVersion());
    settings.insert("time_created", timeCreated);

    settings.insert("export_base_dir", engine->exportBaseDir());
    settings.insert("experiment_id", engine->experimentId().isEmpty() ? ps.experimentId : engine->experimentId());

    QVariantHash storageSettings;
    QStringList exportDirOrder;
    for (const auto &part : ps.exportDirLayout)
        exportDirOrder.append(exportDirPathComponentToKey(part));
    storageSettings.insert("order", exportDirOrder);
    storageSettings.insert("clock_time_in_dir", ps.clockTimeInDir);
    storageSettings.insert("simple_names", ps.simpleNames);
    storageSettings.insert("flat_root", ps.flatRoot);
    storageSettings.insert("add_moniker", ps.addMoniker);
    settings.insert("storage", storageSettings);

    // network stuff
    QVariantHash netSettings;
    netSettings.insert("controller_enabled", ps.netControlEnabled);
    netSettings.insert("listener_enabled", ps.netListenerEnabled);
    netSettings.insert("expected_listener_count", ps.netExpectedClientCount);
    netSettings.insert("timeout_ms", ps.netControlTimeoutMs);
    settings.insert("network", netSettings);

    // interval-run settings (only when non-default to keep project files clean)
    const bool ivrNonDefault = ps.intervalRunCount != 2 || ps.intervalRunDurationMin != 5.0
                               || ps.intervalRunDelayMin != 0.05;
    if (ivrNonDefault) {
        QVariantHash ivrSettings;
        ivrSettings.insert("count", ps.intervalRunCount);
        ivrSettings.insert("duration_min", ps.intervalRunDurationMin);
        ivrSettings.insert("delay_min", ps.intervalRunDelayMin);
        settings.insert("interval_run", ivrSettings);
    }

    // basic configuration
    writeEntry("main.toml", qVariantHashToTomlData(settings));

    // save list of subjects
    writeEntry("subjects.toml", qVariantHashToTomlData(subjectList->toVariantHash()));

    // save list of experimenters
    writeEntry("experimenters.toml", qVariantHashToTomlData(experimenterList->toVariantHash()));

    // save graph settings
    graphView->saveState();
    writeEntry("graph.toml", qVariantHashToTomlData(graphView->settings()));

    // save module settings
    int modIndex = 0;
    for (auto &mod : engine->presentModules()) {
        const auto dirEntryId = QStringLiteral("%1-%2").arg(modIndex, 3, 10, QChar('0')).arg(mod->id());
        if (!writeDirEntry(dirEntryId))
            return false;

        QVariantHash modSettings;
        QByteArray modExtraData;
        setStatusText(statusFn, QStringLiteral("Saving data for '%1'...").arg(mod->name()));

        mod->serializeSettings(confBaseDir.absolutePath(), modSettings, modExtraData);
        if (!modSettings.isEmpty())
            writeEntry(
                QStringLiteral("%1/%2.toml").arg(dirEntryId).arg(mod->id()),
                qVariantHashToTomlData(modSettings));
        if (!modExtraData.isEmpty())
            writeEntry(QStringLiteral("%1/%2.dat").arg(dirEntryId).arg(mod->id()), modExtraData);

        QVariantHash modInfo;
        modInfo.insert("id", mod->id());
        modInfo.insert("name", mod->name());
        modInfo.insert("ui_display_geometry", mod->serializeDisplayUiGeometry());
        modInfo.insert("enabled", mod->modifiers().testFlag(ModuleModifier::ENABLED));
        modInfo.insert("stop_on_failure", mod->modifiers().testFlag(ModuleModifier::STOP_ON_FAILURE));

        // save info about port subscriptions in
        // the form inPortId -> sourceModuleName
        QVariantHash modSubs;
        for (const auto &iport : mod->inPorts()) {
            if (!iport->hasSubscription())
                continue;
            QVariantList srcVal = {iport->outPort()->owner()->name(), iport->outPort()->id()};
            modSubs.insert(iport->id(), srcVal);
        }

        modInfo.insert("subscriptions", modSubs);
        writeEntry(QStringLiteral("%1/info.toml").arg(dirEntryId), qVariantHashToTomlData(modInfo));

        modIndex++;
    }

    setStatusText(statusFn, "Saving configuration to file...");
    tar.close();

    setStatusText(statusFn, QStringLiteral("Board saved at %1.").arg(QTime::currentTime().toString(Qt::TextDate)));
    return true;
}

bool saveProjectConfiguration(
    Engine *engine,
    FlowGraphView *graphView,
    TestSubjectListModel *subjectList,
    ExperimenterListModel *experimenterList,
    const ProjectSettings &ps,
    const QString &fileName,
    StatusMessageFn statusFn)
{
    auto log = getLogger("board.save");
    if (fileName.isEmpty()) {
        LOG_WARNING(log, "Tried to save board, but filename was empty.");
        return false;
    }

    auto realFileName = fileName;
    if (!realFileName.endsWith(".syct"))
        realFileName = QStringLiteral("%1.syct").arg(fileName);

    LOG_INFO(log, "Saving board as: {}", realFileName);
    QTemporaryFile file(realFileName + ".XXXXXX.tmp");
    file.setAutoRemove(false);

    if (!saveProjectConfigInternal(engine, subjectList, experimenterList, graphView, ps, &file, std::move(statusFn))) {
        return false;
    }

    file.close();

    // Carry over the mode of the file we are replacing, or grant the default
    // permissions for a new file if there is none yet (otherwise we would keep
    // temporary-file defaults, which is unexpected for saves like this).
    struct ::stat sb;
    mode_t mode;
    if (::stat(qPrintable(realFileName), &sb) == 0) {
        mode = sb.st_mode & 07777;
    } else {
        const mode_t mask = ::umask(0);
        ::umask(mask);
        mode = 0666 & ~mask;
    }
    if (::chmod(qPrintable(file.fileName()), mode) != 0)
        LOG_WARNING(log, "Unable to set permissions on '{}': {}", realFileName, std::strerror(errno));

    if (::rename(qPrintable(file.fileName()), qPrintable(realFileName)) != 0) {
        QFile::remove(file.fileName());
        LOG_ERROR(log, "Failed to save '{}': Final rename failed.", realFileName);
        return false;
    }

    return true;
}

auto loadProjectConfiguration(
    Engine *engine,
    FlowGraphView *graphView,
    TestSubjectListModel *subjectList,
    ExperimenterListModel *experimenterList,
    ProjectSettings &outSettings,
    const QString &fileName,
    QWidget *parent,
    std::function<void(void)> preLoadFn,
    StatusMessageFn statusFn) -> std::expected<void, QString>
{
    auto log = getLogger("board.load");

    // we always save to a file with a .syct suffix, so refuse loading files without one
    if (!fileName.endsWith(".syct"))
        return std::unexpected(
            QStringLiteral("Refusing to load '%1': Syntalos project files must have a .syct file extension.")
                .arg(QFileInfo(fileName).fileName()));

    KTar tar(fileName);
    if (!tar.open(QIODevice::ReadOnly))
        return std::unexpected(QStringLiteral("Unable to open project file for reading: %1").arg(tar.errorString()));

    auto rootDir = tar.directory();

    // load main settings
    auto globalSettingsFile = rootDir->file("main.toml");
    if (globalSettingsFile == nullptr) {
        setStatusText(statusFn, "");
        return std::unexpected(
            QStringLiteral("The settings file is damaged or is no valid Syntalos configuration bundle."));
    }

    QString parseError;
    const auto rootObj = parseTomlData(globalSettingsFile->data(), parseError);
    if (!parseError.isEmpty()) {
        setStatusText(statusFn, "");
        return std::unexpected(
            QStringLiteral("The settings file is damaged or is no valid Syntalos configuration file. %1")
                .arg(parseError));
    }

    if (rootObj.value("version_format").toString() != CONFIG_FILE_FORMAT_VERSION) {
        const bool loadAnyway = askYesNoQuestion(
            parent,
            QStringLiteral("Incompatible configuration"),
            QStringLiteral(
                "The settings file you want to load was created with a different, possibly older version of "
                "Syntalos and may not work correctly in this version.\n"
                "Should we attempt to load it anyway? (This may result in unexpected behavior)"));
        if (!loadAnyway) {
            setStatusText(statusFn, "Aborted configuration loading.");
            return std::unexpected(
                QStringLiteral("Aborted loading of a project file created with an incompatible Syntalos version."));
        }
    }

    // from this point on, we will be making permanent changes
    if (preLoadFn)
        preLoadFn();

    auto storageObj = rootObj.value("storage").toHash();
    outSettings.clockTimeInDir = storageObj.value("clock_time_in_dir", false).toBool();
    outSettings.simpleNames = storageObj.value("simple_names", true).toBool();
    outSettings.flatRoot = storageObj.value("flat_root", false).toBool();
    outSettings.addMoniker = storageObj.value("add_moniker", false).toBool();

    QList<ExportPathComponent> exportDirLayout;
    const auto exportDirLayoutValues = storageObj.value("order").toList();
    for (const auto &value : exportDirLayoutValues) {
        const auto maybePart = exportDirPathComponentFromKey(value.toString().trimmed().toLower());
        if (maybePart.has_value() && !exportDirLayout.contains(maybePart.value()))
            exportDirLayout.append(maybePart.value());
    }
    outSettings.exportDirLayout = exportDirLayout;

    outSettings.exportBaseDir = rootObj.value("export_base_dir").toString();
    outSettings.experimentId = rootObj.value("experiment_id").toString();

    // network stuff
    auto netObj = rootObj.value("network").toHash();
    outSettings.netControlEnabled = netObj.value("controller_enabled", false).toBool();
    outSettings.netListenerEnabled = netObj.value("listener_enabled", false).toBool();
    outSettings.netExpectedClientCount = netObj.value("expected_listener_count", 0).toInt();
    outSettings.netControlTimeoutMs = netObj.value("timeout_ms", 6000).toInt();

    // interval-run settings
    auto ivrObj = rootObj.value("interval_run").toHash();
    outSettings.intervalRunCount = ivrObj.value("count", 2).toInt();
    outSettings.intervalRunDurationMin = ivrObj.value("duration_min", 5.0).toDouble();
    outSettings.intervalRunDelayMin = ivrObj.value("delay_min", 0.05).toDouble();

    // load list of subjects
    subjectList->clear();
    auto subjectsFile = rootDir->file("subjects.toml");
    if (subjectsFile != nullptr) {
        // not having a list of subjects is totally fine

        setStatusText(statusFn, "Loading subject information...");
        const auto subjData = parseTomlData(subjectsFile->data(), parseError);
        if (parseError.isEmpty())
            subjectList->fromVariantHash(subjData);
        else
            LOG_WARNING(log, "Unable to load test-subject data: {}", parseError);
    }

    // load list of experimenters
    experimenterList->clear();

    auto experimentersFile = rootDir->file("experimenters.toml");
    if (experimentersFile != nullptr) {
        // not having a list of subjects is totally fine

        setStatusText(statusFn, "Loading experimenter data...");
        const auto peopleData = parseTomlData(experimentersFile->data(), parseError);
        if (parseError.isEmpty())
            experimenterList->fromVariantHash(peopleData);
        else
            LOG_WARNING(log, "Unable to load experimenter data: {}", parseError);
    }

    setStatusText(statusFn, "Destroying old modules...");
    engine->removeAllModules();
    auto rootEntries = rootDir->entries();
    std::sort(rootEntries.begin(), rootEntries.end(), [](const QString &a, const QString &b) {
        return ::strverscmp(qPrintable(a), qPrintable(b)) < 0;
    });

    // load graph settings
    auto graphFile = rootDir->file("graph.toml");
    if (graphFile != nullptr) {
        setStatusText(statusFn, "Caching graph settings...");
        const auto graphConfig = parseTomlData(graphFile->data(), parseError);
        if (parseError.isEmpty()) {
            // the graph view will apply stored settings to new nodes automatically
            // from here on.
            graphView->setSettings(graphConfig);
            graphView->restoreState();
        } else {
            LOG_WARNING(log, "Unable to parse graph configuration: {}", parseError);
        }
    }

    // we load the modules in two passes, to ensure they can all register
    // their interdependencies correctly.
    QList<QPair<AbstractModule *, QPair<QVariantHash, QByteArray>>> modSettingsList;
    QList<QPair<AbstractModule *, QVariantHash>> modDisplayGeometryList;

    // add modules
    QList<QPair<AbstractModule *, QVariantHash>> jSubInfo;
    for (auto &ename : rootEntries) {
        auto e = rootDir->entry(ename);
        if (!e->isDirectory())
            continue;
        auto ifile = rootDir->file(QStringLiteral("%1/info.toml").arg(ename));
        if (ifile == nullptr)
            continue;

        auto iobj = parseTomlData(ifile->data(), parseError);
        if (!parseError.isEmpty())
            LOG_WARNING(log, "Issue while loading module info: {}", parseError);

        const auto modId = iobj.value("id").toString();
        const auto modName = iobj.value("name").toString();
        const auto uiDisplayGeometry = iobj.value("ui_display_geometry").toHash();
        const auto jSubs = iobj.value("subscriptions").toHash();

        setStatusText(statusFn, QStringLiteral("Instantiating module: %1(%2)").arg(modId, modName));
        auto mod = engine->createModule(modId, modName);
        if (mod == nullptr) {
            setStatusText(statusFn, "Failed to load settings.");
            const bool loadAnyway = askYesNoQuestion(
                parent,
                QStringLiteral("Ignore missing module?"),
                QStringLiteral(
                    "Unable to find module '%1' - please install the module first, then "
                    "attempt to load this configuration again.\n"
                    "While installing the missing module is the right solution to load this board, "
                    "you can also enforce loading it. Please be aware that loading may fail. Load anyway?")
                    .arg(modId));
            if (loadAnyway) {
                LOG_WARNING(log, "Module {}[{}] was missing, but trying to load board anyway.", modId, modName);
                continue;
            }
            return std::unexpected(QStringLiteral("Module '%1' is not available.").arg(modId));
        }

        // load module modifiers
        auto modModifiers = mod->modifiers();
        modModifiers.setFlag(ModuleModifier::ENABLED, iobj.value("enabled", true).toBool());
        modModifiers.setFlag(ModuleModifier::STOP_ON_FAILURE, iobj.value("stop_on_failure", true).toBool());
        mod->setModifiers(modModifiers);

        // load module-specific configuration
        auto sfile = rootDir->file(QStringLiteral("%1/%2.toml").arg(ename).arg(modId));
        QVariantHash modSettings;
        if (sfile != nullptr) {
            modSettings = parseTomlData(sfile->data(), parseError);
            if (!parseError.isEmpty())
                LOG_WARNING(log, "Issue while loading module configuration for {}: {}", mod->name(), parseError);
        }
        sfile = rootDir->file(QStringLiteral("%1/%2.dat").arg(ename).arg(modId));
        QByteArray modSettingsEx;
        if (sfile != nullptr)
            modSettingsEx = sfile->data();

        // save display geometries - we apply them after settings have been loaded,
        // as some modules do odd things in their settings loading phase which impact
        // display UI geometry loading
        if (!uiDisplayGeometry.isEmpty())
            modDisplayGeometryList.append(qMakePair(mod, uiDisplayGeometry));

        // store subscription info to connect modules later
        jSubInfo.append(qMakePair(mod, jSubs));

        // store module-owned configuration for later
        modSettingsList.append(qMakePair(mod, qMakePair(modSettings, modSettingsEx)));
    }

    QDir confBaseDir(QString("%1/..").arg(fileName));

    // load module-owned configurations
    for (auto &pair : modSettingsList) {
        const auto mod = pair.first;
        const auto settings = pair.second;
        setStatusText(statusFn, QStringLiteral("Loading settings for module: %1(%2)").arg(mod->id()).arg(mod->name()));
        if (!mod->loadSettings(confBaseDir.absolutePath(), settings.first, settings.second)) {
            setStatusText(statusFn, QStringLiteral("Failed to load settings for '%1'").arg(mod->name()));
            const bool loadAnyway = askYesNoQuestion(
                parent,
                QStringLiteral("Can not load settings"),
                QStringLiteral("Unable to load module settings for '%1'. Continue loading this project anyway?")
                    .arg(mod->name()));
            if (!loadAnyway) {
                setStatusText(statusFn, "Failed to load project settings.");
                return std::unexpected(QStringLiteral("Unable to load module settings for '%1'.").arg(mod->name()));
            }
        }
    }

    // apply module view geometries
    for (auto &pair : modDisplayGeometryList)
        pair.first->restoreDisplayUiGeometry(pair.second);

    // create module connections
    setStatusText(statusFn, "Restoring streams and subscriptions...");
    for (auto &pair : jSubInfo) {
        auto mod = pair.first;
        const auto jSubs = pair.second;
        for (const QString &iPortId : jSubs.keys()) {
            const auto modPortPair = jSubs.value(iPortId).toList();
            if (modPortPair.size() != 2) {
                LOG_WARNING(log, "Malformed project data: Invalid project port pair in {} settings.", mod->name());
                continue;
            }
            const auto srcModName = modPortPair[0].toString();
            const auto srcModOutPortId = modPortPair[1].toString();
            const auto srcMod = engine->moduleByName(srcModName);
            if (srcMod == nullptr) {
                LOG_WARNING(
                    log,
                    "Error when loading project: Source module {} plugged into {} of {} was not found. Skipped "
                    "connection.",
                    srcModName,
                    iPortId,
                    mod->name());
                continue;
            }
            auto inPort = mod->inPortById(iPortId);
            if (inPort.get() == nullptr) {
                LOG_WARNING(
                    log,
                    "Error when loading project: Module {} has no input port with ID",
                    mod->name(),
                    iPortId);
                continue;
            }
            auto outPort = srcMod->outPortById(srcModOutPortId);
            if (outPort.get() == nullptr) {
                LOG_WARNING(
                    log,
                    "Error when loading project: Module {} has no output port with ID {}",
                    srcMod->name(),
                    srcModOutPortId);
                continue;
            }
            inPort->setSubscription(outPort.get(), outPort->subscribe());
        }
    }

    // we are ready now
    setStatusText(statusFn, "Board successfully loaded from file.");
    return {};
}

} // namespace Syntalos
