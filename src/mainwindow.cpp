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

#include "mainwindow.h"
#include "config.h"
#include "ui_mainwindow.h"

#include <QApplication>
#include <QCloseEvent>
#include <QComboBox>
#include <QDateTime>
#include <QDesktopServices>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontDatabase>
#include <QGroupBox>
#include <QHeaderView>
#include <QInputDialog>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QStandardPaths>
#include <QSvgRenderer>
#include <QSvgWidget>
#include <QTimer>
#include <QToolButton>
#include <memory>
#include <optional>
#include <KActionCategory>
#include <KActionCollection>

#ifdef SY_PREFER_WAYLAND
#include <Winpos/WindowPositioner.h>
#include <Winpos/Manager.h>
#endif

#include "aboutdialog.h"
#include "appstyle.h"
#include "chiporderwidget.h"
#include "commentdialog.h"
#include "engine.h"
#include "globalconfig.h"
#include "globalconfigdialog.h"
#include "intervalrundialog.h"
#include "logviewdialog.h"
#include "runnoticeswidget.h"
#include "soundcueplayer.h"
#include "sysinfodialog.h"
#include "timingsdialog.h"
#include "whatsnewdialog.h"

#include "executils.h"
#include "projectfile.h"
#include "uiprompts.h"
#include "termsignalwatcher.h"
#include "utils/tomlutils.h"

// keys of the notices shown in the run info panel
static const auto NOTICE_KEY_RUN = QStringLiteral("run");
static const auto NOTICE_KEY_DISK = QStringLiteral("disk-space");
static const auto NOTICE_KEY_MEMORY = QStringLiteral("memory");
static const auto NOTICE_KEY_CPU = QStringLiteral("cpu-cores");
static const auto NOTICE_KEY_STREAMS = QStringLiteral("stream-buffers");

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent),
      ui(new Ui::MainWindow),
      m_configLoadInProgress(false),
      m_whatsNewChecked(false),
      m_runMaxDuration(0)
{
    m_log = getLogger("main");
    LOG_INFO(m_log, "This is Syntalos {} - Starting up.", syntalosVersionFull());

    // Load settings and set icon theme explicitly
    // (otherwise the application may look ugly or incomplete on GNOME)
    m_gconf = new GlobalConfig(this);
    m_soundCues = new SoundCuePlayer(this);

    // stop cleanly on SIGINT/SIGTERM instead of dying mid-run
    m_termSignalWatcher = new TermSignalWatcher(this);
    connect(m_termSignalWatcher, &TermSignalWatcher::terminationRequested, this, &MainWindow::onTerminationRequested);

    // apply our selected style early, before creating the main UI
    // (we can't update icons yet, as not all GUI elements have been created)
    applySelectedAppStyle(false);

    // create main window UI
    ui->setupUi(this);
    ui->stackedWidget->setCurrentIndex(0);
    ui->mainToolBar->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);

    // Create status bar
    m_statusBarLabel = new QLabel(QString(), statusBar());
    m_statusBarLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    statusBar()->addWidget(m_statusBarLabel, 1);
    statusBar()->setSizeGripEnabled(true);

    // Show a welcome status message (a poor replacement for the previous joke messages,
    // but we want to be more serious now (not too much though, just a tiny bit) ^^)
    QFile greetingsRc(QStringLiteral(":/texts/greetings.toml"));
    if (greetingsRc.open(QIODevice::ReadOnly)) {
        QString parseError;
        const auto greetingsVar = parseTomlData(greetingsRc.readAll(), parseError);
        if (parseError.isEmpty()) {
            const auto greetings = greetingsVar.value("greetings", QVariantList()).toList();
            if (!greetings.isEmpty()) {
                const auto myGreeting = greetings[rand() % greetings.length()].toHash();
                setStatusText(myGreeting.value("msg", "Hello World!").toString().trimmed());
                m_statusBarLabel->setToolTip(myGreeting.value("source", "Unknown").toString().trimmed());
                // reset tooltip after 24 seconds
                QTimer::singleShot(24 * 1000, this, [this]() {
                    m_statusBarLabel->setToolTip(QString());
                });
            }
        } else {
            setStatusText(QStringLiteral("I couldn't load a greeting message :-( - %1").arg(parseError));
        }
    }
    greetingsRc.close();

    // setup general page
    ui->exportBaseDirLabel->setText(QStringLiteral("[No directory selected]"));
    ui->exportDirLabel->setText(QStringLiteral("???"));

    // prepare warning labels
    ui->runNoticesWidget->clearAll();
    ui->warnNotifyLayout->setAlignment(Qt::AlignLeft | Qt::AlignBottom);

    ui->panelRunInfo->setEnabled(false);

    connect(ui->tbOpenDir, &QToolButton::clicked, this, &MainWindow::openDataExportDirectory);
    connect(ui->subjectIdEdit, &QLineEdit::textChanged, this, [=, this](const QString &subjectId) {
        if (subjectId.isEmpty()) {
            ui->subjectSelectComboBox->setEnabled(true);
            ui->subjectSelectComboBox->setCurrentIndex(0);
            auto sub = m_subjectList->subject(0);
            changeTestSubject(sub);
            return;
        }
        TestSubject sub;
        sub.id = subjectId;
        changeTestSubject(sub);

        // we shouldn't use both the subject selector and manual data entry
        ui->subjectSelectComboBox->setEnabled(false);
    });
    connect(ui->expIdEdit, &QLineEdit::textChanged, this, &MainWindow::changeExperimentId);

    connect(
        ui->subjectSelectComboBox,
        static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
        this,
        [&](int index) {
            // empty manual edit to not interfere with the subject selector
            ui->subjectIdEdit->setText(QString());

            auto sub = m_subjectList->subject(index);
            changeTestSubject(sub);
        });

    // set up test subjects listing
    m_subjectList = new TestSubjectListModel(this);
    ui->subjectListView->setModel(m_subjectList);

    connect(ui->btnSubjectRemove, &QToolButton::clicked, this, [&]() {
        if (ui->subjectListView->currentIndex().isValid())
            m_subjectList->removeRow(ui->subjectListView->currentIndex().row());
    });

    connect(ui->btnSubjectAdd, &QToolButton::clicked, this, [&]() {
        TestSubject sub;
        sub.id = ui->idLineEdit->text().trimmed();
        if (sub.id.isEmpty()) {
            QMessageBox::warning(this, "Could not add test subject", "Can not add test subject with an empty ID!");
            return;
        }

        sub.group = ui->groupLineEdit->text().trimmed();
        sub.active = ui->cbSubjectActive->isChecked();
        sub.comment = ui->remarksTextEdit->toPlainText().trimmed();
        m_subjectList->addSubject(sub);
    });

    connect(
        ui->subjectListView->selectionModel(),
        &QItemSelectionModel::currentChanged,
        this,
        [&](const QModelIndex &index, const QModelIndex &) {
            auto sub = m_subjectList->subject(index.row());

            ui->idLineEdit->setText(sub.id);
            ui->groupLineEdit->setText(sub.group);
            ui->cbSubjectActive->setChecked(sub.active);
            ui->remarksTextEdit->setPlainText(sub.comment);

            ui->btnSubjectRemove->setEnabled(true);
            ui->btnSubjectApplyEdit->setEnabled(true);
        });

    connect(ui->btnSubjectApplyEdit, &QToolButton::clicked, this, [&]() {
        auto index = ui->subjectListView->currentIndex();
        if (!index.isValid()) {
            QMessageBox::warning(this, "Could not change test subject", "No subject selected to apply changes to.");
            return;
        }

        auto row = index.row();
        auto sub = m_subjectList->subject(row);
        auto id = ui->idLineEdit->text().trimmed();
        if (id.isEmpty()) {
            QMessageBox::warning(
                this,
                "Could not change test subject",
                "Can not change test subject with an empty ID!");
            return;
        }
        sub.id = id;

        sub.group = ui->groupLineEdit->text().trimmed();
        sub.active = ui->cbSubjectActive->isChecked();
        sub.comment = ui->remarksTextEdit->toPlainText().trimmed();

        m_subjectList->removeRow(row);
        m_subjectList->insertSubject(row, sub);
        ui->subjectListView->setCurrentIndex(m_subjectList->index(row));
    });

    ui->subjectSelectComboBox->setModel(m_subjectList);

    // set up experimenter listing
    m_experimenterList = new ExperimenterListModel(this);
    ui->experimenterListView->setModel(m_experimenterList);

    connect(ui->btnExperimenterRemove, &QToolButton::clicked, this, [&]() {
        if (ui->experimenterListView->currentIndex().isValid())
            m_experimenterList->removeRow(ui->experimenterListView->currentIndex().row());
        setExperimenterSelectVisible(!m_experimenterList->isEmpty());
        changeExperimenter(EDLAuthor());
    });

    connect(ui->btnExperimenterAdd, &QToolButton::clicked, this, [&]() {
        if (m_experimenterList->isEmpty())
            changeExperimenter(EDLAuthor());
        EDLAuthor newPerson;

        newPerson.name = QInputDialog::getText(
                             this,
                             QStringLiteral("Add new experimenter"),
                             QStringLiteral("Full name of the new experimenter:"))
                             .trimmed()
                             .toStdString();
        if (newPerson.name.empty()) {
            QMessageBox::warning(
                this,
                QStringLiteral("Could not add experimenter"),
                QStringLiteral("Can not add a person with no name."));
            return;
        }

        while (true) {
            newPerson.email = QInputDialog::getText(
                                  this,
                                  QStringLiteral("Add new experimenter"),
                                  QStringLiteral("E-Mail address of the new experimenter (can be left blank):"),
                                  QLineEdit::Normal,
                                  qstr(newPerson.email))
                                  .trimmed()
                                  .toStdString();
            // very rudimental check whether the entered stuff somewhat resembles an email address
            if (!newPerson.email.empty() && (!newPerson.email.contains('@') || !newPerson.email.contains('.'))) {
                QMessageBox::information(
                    this,
                    QStringLiteral("E-Mail Invalid"),
                    QStringLiteral("The entered E-Mail address is invalid. Please try again!"));
            } else {
                break;
            }
        }

        m_experimenterList->addPerson(newPerson);
        setExperimenterSelectVisible(!m_experimenterList->isEmpty());
    });

    connect(ui->tbChooseExperimenter, &QToolButton::clicked, this, [&]() {
        showExperimenterSelector(QStringLiteral("Person conducting the current experiment:"));
    });

    // interval run config dialog
    m_intervalRunDialog = new IntervalRunDialog(this);
    m_isIntervalRun = false;

    // diagnostics panels
    m_timingsDialog = new TimingsDialog(this);
    m_logViewDialog = new LogViewDialog(this);

    // configure actions
    ui->actionRun->setEnabled(false);
    ui->actionStop->setEnabled(false);
    if (!m_gconf->netControlEnabled())
        ui->networkToolBar->hide();

    // connect actions
    connect(ui->actionRun, &QAction::triggered, this, qOverload<>(&MainWindow::runActionTriggered));
    connect(ui->actionRunTemp, &QAction::triggered, this, &MainWindow::temporaryRunActionTriggered);
    connect(ui->actionStop, &QAction::triggered, this, &MainWindow::stopActionTriggered);
    connect(ui->actionProjectNew, &QAction::triggered, this, &MainWindow::projectNewActionTriggered);
    connect(ui->actionProjectSaveAs, &QAction::triggered, this, &MainWindow::projectSaveAsActionTriggered);
    connect(ui->actionProjectSave, &QAction::triggered, this, &MainWindow::projectSaveActionTriggered);
    connect(ui->actionProjectOpen, &QAction::triggered, this, &MainWindow::projectOpenActionTriggered);
    connect(ui->menuOpenRecent, &QMenu::aboutToShow, this, &MainWindow::updateRecentProjectsMenu);

    // connect config and about dialog actions
    connect(ui->actionAbout, &QAction::triggered, this, &MainWindow::aboutActionTriggered);
    connect(ui->actionGlobalConfig, &QAction::triggered, this, &MainWindow::globalConfigActionTriggered);

    // set up the run toggle and apply the user's keyboard shortcuts
    setupActionCollection();

    // the benchmark tool is optional, only offer it if it was built
    ui->actionBenchmark->setVisible(false);
#ifdef SY_HAVE_BENCHMARK_TOOL
    ui->actionBenchmark->setVisible(true);
#endif

    // get a reference to the current engine
    m_engine = ui->graphForm->engine();
    connect(m_engine, &Engine::runFailed, this, &MainWindow::moduleErrorReceived);
    connect(m_engine, &Engine::statusMessage, this, &MainWindow::statusMessageChanged);
    connect(m_engine, &Engine::moduleCreated, this, &MainWindow::onModuleCreated);
    connect(m_engine, &Engine::preRunPrepare, this, &MainWindow::onEnginePreRunPrepare);
    connect(m_engine, &Engine::runStarted, this, &MainWindow::onEngineRunStarted);
    connect(m_engine, &Engine::runStopped, this, &MainWindow::onEngineStopped);
    connect(m_engine, &Engine::runStopped, this, &MainWindow::onEngineRunFinishedCue);
    connect(m_engine, &Engine::moduleFailed, this, &MainWindow::onEngineModuleFailed);
    connect(m_engine, &Engine::resourceWarningUpdate, this, &MainWindow::onEngineResourceWarningUpdate);
    connect(m_engine, &Engine::connectionHeatChangedAtPort, this, &MainWindow::onEngineConnectionHeatChanged);
    connect(m_engine, &Engine::moduleInitStarted, this, [this]() {
        showBusyIndicatorProcessing();
        setConfigModifyAllowed(false);
    });
    connect(m_engine, &Engine::moduleInitDone, this, [this]() {
        // we only allow editing again if this was triggered by the user adding a module,
        // and not if this was part of the whole loading chain while we load an entire board
        if (m_configLoadInProgress)
            return;
        hideBusyIndicator();
        setConfigModifyAllowed(true);
    });

    // connect network controller component
    {
        auto netCtl = m_engine->netController();
        connect(ui->actionNetRunController, &QAction::toggled, this, &MainWindow::onActionNetControllerToggled);
        connect(ui->actionNetRunListener, &QAction::toggled, this, &MainWindow::onActionNetListenerToggled);
        connect(netCtl, &NetworkController::prepareReceived, this, &MainWindow::onNetPrepareReceived);
        connect(netCtl, &NetworkController::stopReceived, this, &MainWindow::onNetStopReceived);

        connect(ui->sbNetExpectedClients, qOverload<int>(&QSpinBox::valueChanged), this, [this](int) {
            applyNetControllerConfig();
        });
        connect(ui->sbNetTimeout, qOverload<int>(&QSpinBox::valueChanged), this, [this](int) {
            applyNetControllerConfig();
        });
    }

    // keep the export directory preview in sync with the optional hour/minute suffix setting
    m_engine->setClockTimeInExportDir(ui->cbClockTimeInExportDir->isChecked());
    connect(ui->cbClockTimeInExportDir, &QCheckBox::toggled, this, [this](bool checked) {
        m_engine->setClockTimeInExportDir(checked);
        updateExportDirDisplay();
    });

    // keep export path order in sync with draggable UI ordering
    changeExportDirLayout(DefaultExportPathComponentOrder);
    connect(ui->exportDirOrderWidget, &ChipOrderWidget::orderChanged, this, [this]() {
        m_engine->setExportDirLayout(exportDirLayoutFromUi());
        updateExportDirDisplay();
    });

    // also update if we change the export hierarchy to flat
    m_engine->setFlatExportDir(ui->cbFlatExportDirName->isChecked());
    connect(ui->cbFlatExportDirName, &QCheckBox::toggled, this, [this](bool checked) {
        m_engine->setFlatExportDir(checked);
        updateExportDirDisplay();
    });

    // create loading indicator for long loading/running tasks
    m_busyIndicator = new QSvgWidget(this);
    const auto indicatorWidgetDim = ui->mainToolBar->height() - 2;
    m_busyIndicator->setMaximumSize(QSize(indicatorWidgetDim, indicatorWidgetDim));
    m_busyIndicator->setMinimumSize(QSize(indicatorWidgetDim, indicatorWidgetDim));
    m_busyIndicator->raise();
    m_busyIndicator->hide();

    // don't show experimenter selection yet
    setExperimenterSelectVisible(false);

    // initialize engine and load modules
    if (!m_engine->initialize()) {
        reportCriticalError(
            this,
            QStringLiteral("Initialization failed"),
            QStringLiteral("Unable to initialize the Syntalos engine. Can not continue. Please report this issue!"));
        QTimer::singleShot(0, qApp, &QCoreApplication::quit);
    }

    // timer to update various time display during a run
    m_rtElapsedTimer = new QTimer(this);
    m_rtElapsedTimer->setInterval(1000);
    connect(m_rtElapsedTimer, &QTimer::timeout, this, &MainWindow::onElapsedTimeUpdate);

    // reset project filename
    setCurrentProjectFile(QString());

    // switch default focus
    ui->graphForm->setFocus();

    // update icons to adapt to the current light/dark style
    updateIconStyles();

    // configure sandbox-specific settings
    if (m_engine->sysInfo()->inFlatpakSandbox()) {
        // hide crash collector, it does not do anything useful in the sandbox
        ui->actionOpenCrashCollector->setVisible(false);
    }

    // print warning if we can't set any window positions
#ifdef SY_PREFER_WAYLAND
    if (QGuiApplication::platformName() == QLatin1String("wayland")) {
        if (!Winpos::Manager::instance()->isActive())
            LOG_WARNING(m_log, "Wayland window positioning (xx-zones-v1) is not supported by the current compositor.");
    }
#endif
}

MainWindow::~MainWindow()
{
    delete ui;
}

void MainWindow::applySelectedAppStyle(bool updateIcons)
{
    // set default style, prefer Breeze for the main application for a more
    // consistent look (we should test with more "native" styles and their dark
    // modes first before blindly enabling them by default and make UI elements
    // vanish for the user by accident)
    setDefaultStyle(true);

    // apply default color scheme
    if (m_gconf->appColorMode() != Syntalos::ColorMode::SYSTEM) {
        LOG_INFO(
            m_log,
            "Changing application color scheme to: {}",
            Syntalos::colorModeToString(m_gconf->appColorMode()));
        if (m_gconf->appColorMode() == Syntalos::ColorMode::DARK && darkColorSchemeAvailable())
            changeColorsDarkmode(true);
        else
            changeColorsDarkmode(false);
    }

    // try to enforce breeze first, then the user-defined theme name, then the system default
    switchIconTheme(QStringLiteral("breeze"));
    switchIconTheme(m_gconf->iconThemeName());

    // update icons in case we switched between a dark and light style
    if (updateIcons)
        updateIconStyles();
}

void MainWindow::setupActionCollection()
{
    // add a dedicated action to toggle a run state between started/stopped
    m_toggleRunAction = new QAction(QStringLiteral("Start/Stop Run"), this);
    m_toggleRunAction->setObjectName(QStringLiteral("actionStartStop"));
    m_toggleRunAction->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_Space));
    m_toggleRunAction->setAutoRepeat(false);
    addAction(m_toggleRunAction);
    connect(m_toggleRunAction, &QAction::triggered, this, &MainWindow::runStopActionTriggered);

    // register all actions that can have user-defined shortcuts, their object
    // names serve as stable identifiers for the stored shortcuts
    m_actionCollection = new KActionCollection(this);
    const auto addCategory = [this](const QString &text, std::initializer_list<QAction *> actions) {
        auto category = new KActionCategory(text, m_actionCollection);
        for (auto action : actions)
            category->addAction(action->objectName(), action);
    };
    addCategory(QStringLiteral("Run"), {m_toggleRunAction, ui->actionRun, ui->actionStop, ui->actionRunTemp});
    addCategory(
        QStringLiteral("File"),
        {ui->actionProjectNew, ui->actionProjectOpen, ui->actionProjectSave, ui->actionProjectSaveAs, ui->actionQuit});
    addCategory(QStringLiteral("Test Subjects"), {ui->actionSubjectsLoad, ui->actionSubjectsSave});
    addCategory(QStringLiteral("Project"), {ui->actionEditComment, ui->actionProjectDetails});
    addCategory(QStringLiteral("Diagnostics"), {ui->actionShowLog});

    // apply the user preferences, overriding the defaults
    for (auto action : m_actionCollection->actions())
        KActionCollection::setDefaultShortcuts(action, action->shortcuts());
    m_actionCollection->readSettings();
}

void MainWindow::setRunPossible(bool enabled)
{
    ui->actionRun->setEnabled(enabled && m_engine->exportDirIsValid());
    ui->actionRunTemp->setEnabled(enabled);

    // override in case we are configured for a network run
    auto netCtl = m_engine->netController();
    if (netCtl->isListenerActive() && !netCtl->isControllerActive()) {
        ui->actionRun->setEnabled(false);
        ui->actionRunTemp->setEnabled(false);
    }
}

void MainWindow::updateManualRunPossible()
{
    // never touch this state if we are running
    if (m_engine->isActive())
        return;
    setRunPossible(true);
}

void MainWindow::setRunUiControlStates(bool engineRunning, bool stopPossible)
{
    ui->actionStop->setEnabled(stopPossible);
    ui->graphForm->setModifyPossible(!engineRunning);
    ui->panelRunInfo->setEnabled(engineRunning);
    ui->panelRunSettings->setEnabled(!engineRunning);
    ui->widgetProjectSettings->setEnabled(!engineRunning);
    ui->actionGlobalConfig->setEnabled(!engineRunning);
    ui->actionIntervalRunConfig->setEnabled(!engineRunning);

    // this action shows a dialog that would block the UI processing loop
    ui->actionUsbDevices->setEnabled(!engineRunning);
    // EDL Doctor must not touch the recording that is being made right now
    ui->actionEdlDoctor->setEnabled(!engineRunning);

    // do not permit save/load while we are running
    ui->actionProjectNew->setEnabled(!engineRunning);
    ui->actionProjectOpen->setEnabled(!engineRunning);
    ui->menuOpenRecent->menuAction()->setEnabled(!engineRunning);
    ui->actionProjectSave->setEnabled(!engineRunning);
    ui->actionProjectSaveAs->setEnabled(!engineRunning);
    ui->actionSubjectsLoad->setEnabled(!engineRunning);
    ui->actionSubjectsSave->setEnabled(!engineRunning);

    // display the correct busy animation for preflight/running/stopped
    if (engineRunning && !stopPossible)
        showBusyIndicatorProcessing();
    if (engineRunning && stopPossible)
        showBusyIndicatorRunning();
    if (!engineRunning)
        hideBusyIndicator();
    qApp->processEvents();
}

void MainWindow::setConfigModifyAllowed(bool allowed)
{
    ui->centralWidget->setEnabled(allowed);
    ui->menuBar->setEnabled(allowed);
    ui->mainToolBar->setEnabled(allowed);
    ui->projectToolBar->setEnabled(allowed);
}

void MainWindow::setExperimenterSelectVisible(bool visible)
{
    ui->experimenterLabel->setVisible(visible);
    ui->experimenterWidget->setVisible(visible);
}

void MainWindow::runActionTriggered(const Uuid &recordIdOverride)
{
    setRunPossible(false);
    ui->runNoticesWidget->clearNotice(NOTICE_KEY_RUN);

    // stop is only possible when we are actually running
    setRunUiControlStates(true, false);

    // start run count at 1
    m_engine->resetSuccessRunsCounter();

    // handle interval run setup
    m_isIntervalRun = m_intervalRunDialog->intervalRunEnabled();
    if (m_isIntervalRun) {
        LOG_INFO(m_log, "Running experiment multiple times in intervals");
        updateIntervalRunMessage();

        // set a hint as to how many runs we expect to do (this mainly affects number formatting)
        m_engine->setRunCountExpectedMax(m_intervalRunDialog->runsN());

        // we must have replaceables, otherwise we can't launch another run (as that would have the same name)
        if (!m_engine->hasExperimentIdReplaceables()) {
            reportCriticalError(
                this,
                QStringLiteral("Can not start interval run"),
                QStringLiteral(
                    "The interval run can not be started, as the experiment ID is missing "
                    "a time/run-based substitution variable.\n"
                    "Check out the documentation on information on this."));
            setRunUiControlStates(false, false);
            setRunPossible(true);
            return;
        }
    }

    m_engine->setSaveInternalDiagnostics(m_gconf->saveExperimentDiagnostics());
    m_engine->setClockTimeInExportDir(ui->cbClockTimeInExportDir->isChecked());
    m_engine->setFlatExportDir(ui->cbFlatExportDirName->isChecked());
    m_engine->setSimpleStorageNames(ui->cbSimpleStorageNames->isChecked());
    m_engine->setUseCollectionMoniker(ui->cbAddMoniker->isChecked());

    if (m_isIntervalRun) {
        // run multiple times at set intervals
        for (int i = 1; i <= m_intervalRunDialog->runsN(); i++) {
            // perform the experiment run
            LOG_INFO(m_log, "New run: {}/{}", m_engine->successRunsCount() + 1, m_intervalRunDialog->runsN());
            m_engine->run();

            // stop immediately if the interval mode was suspended or an error occurred
            if (!m_isIntervalRun || m_engine->hasFailed())
                break;

            // also skip the "delay block" on the last run
            if (i == m_intervalRunDialog->runsN()) {
                m_isIntervalRun = false;
                if (!m_engine->isRunning())
                    onEngineStopped();
                break;
            }

            // wait the requested delay time
            if (m_intervalRunDialog->delayMin() > 0) {
                showBusyIndicatorWaiting();
                LOG_INFO(m_log, "Delaying next run for {} min", m_intervalRunDialog->delayMin());
                auto continueTime = QTime::currentTime().addSecs(std::round(60 * m_intervalRunDialog->delayMin()));
                ui->runNoticesWidget->setNotice(
                    NOTICE_KEY_RUN,
                    RunNoticesWidget::Severity::Info,
                    QStringLiteral("Running for %1 min every %2 min. Now waiting %3 min. Next run: %4/%5")
                        .arg(m_intervalRunDialog->runDurationMin(), 0, 'f', 2)
                        .arg(m_intervalRunDialog->runDurationMin() + m_intervalRunDialog->delayMin(), 0, 'f', 2)
                        .arg(m_intervalRunDialog->delayMin(), 0, 'f', 2)
                        .arg(m_engine->successRunsCount() + 1)
                        .arg(m_intervalRunDialog->runsN()));
                while (QTime::currentTime() < continueTime) {
                    QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
                    setStatusText(QStringLiteral("Starting next run in: %1 seconds")
                                      .arg(QTime::currentTime().secsTo(continueTime)));

                    if (!m_isIntervalRun)
                        break;
                }
                if (!m_isIntervalRun)
                    break;
            }
            updateIntervalRunMessage();
        }

        ui->runNoticesWidget->clearNotice(NOTICE_KEY_RUN);
        LOG_INFO(m_log, "Finished interval run session");
    } else {
        m_engine->run(recordIdOverride);
    }

    // we are stopped now
    setRunUiControlStates(false, false);
    setRunPossible(true);
}

void MainWindow::runActionTriggered()
{
    runActionTriggered({});
}

void MainWindow::temporaryRunActionTriggered()
{
    setRunPossible(false);
    // stop is only possible when we are actually running
    setRunUiControlStates(true, false);

    ui->exportDirLabel->setText(QStringLiteral("???"));
    ui->runNoticesWidget->setNotice(
        NOTICE_KEY_RUN,
        RunNoticesWidget::Severity::Warning,
        QStringLiteral("No data of this run will be saved permanently!"));

    m_engine->resetSuccessRunsCounter();
    m_isIntervalRun = false;
    m_engine->runEphemeral();

    // we are stopped now, ephemeral run has finished
    setRunUiControlStates(false, false);
    ui->actionRunTemp->setEnabled(true);
    ui->runNoticesWidget->clearNotice(NOTICE_KEY_RUN);
    updateExportDirDisplay();
    setRunPossible(true);
}

void MainWindow::stopActionTriggered()
{
    // we need to prevent any interval timer/loop from restarting the engine
    m_isIntervalRun = false;

    // shutdown
    ui->actionStop->setEnabled(false);
    showBusyIndicatorProcessing();
    QApplication::processEvents();
    m_engine->stop();
}

void MainWindow::runStopActionTriggered()
{
    // the run action is never enabled while a run can be stopped
    if (ui->actionStop->isEnabled())
        ui->actionStop->trigger();
    else if (ui->actionRun->isEnabled())
        ui->actionRun->trigger();
}

void MainWindow::onActionNetControllerToggled(bool checked)
{
    if (checked) {
        applyNetControllerConfig();
        m_engine->netController()->startControllerMode();
    } else {
        m_engine->netController()->stopControllerMode();
    }

    updateManualRunPossible();
}

void MainWindow::onActionNetListenerToggled(bool checked)
{
    if (checked) {
        applyNetControllerConfig();
        m_engine->netController()->startListenerMode();
    } else {
        m_engine->netController()->stopListenerMode();
    }

    updateManualRunPossible();
}

void MainWindow::onNetPrepareReceived(const Uuid &runId)
{
    runActionTriggered(runId);
}

void MainWindow::onNetStopReceived(const Uuid &runId)
{
    Q_UNUSED(runId)
    stopActionTriggered();
}

bool MainWindow::saveConfiguration(const QString &fileName)
{
    setConfigModifyAllowed(false);
    showBusyIndicatorProcessing();
    auto uiInhibitCleanup = qScopeGuard([this]() {
        hideBusyIndicator();
        setConfigModifyAllowed(true);
    });

    ProjectSettings ps{
        .exportDirLayout = exportDirLayoutFromUi(),
        .clockTimeInDir = ui->cbClockTimeInExportDir->isChecked(),
        .simpleNames = ui->cbSimpleStorageNames->isChecked(),
        .flatRoot = ui->cbFlatExportDirName->isChecked(),
        .addMoniker = ui->cbAddMoniker->isChecked(),
        .exportBaseDir = m_engine->exportBaseDir(),
        .experimentId = ui->expIdEdit->text(),
        .netControlEnabled = ui->actionNetRunController->isChecked(),
        .netListenerEnabled = ui->actionNetRunListener->isChecked(),
        .netExpectedClientCount = ui->sbNetExpectedClients->value(),
        .netControlTimeoutMs = ui->sbNetTimeout->value(),
        .intervalRunCount = m_intervalRunDialog->runsN(),
        .intervalRunDurationMin = m_intervalRunDialog->runDurationMin(),
        .intervalRunDelayMin = m_intervalRunDialog->delayMin(),
    };

    const auto res = saveProjectConfiguration(
        m_engine,
        ui->graphForm->graphView(),
        m_subjectList,
        m_experimenterList,
        ps,
        fileName,
        [this](const QString &msg) {
            setStatusText(msg);
        });

    if (!res) {
        reportCriticalError(
            this,
            QStringLiteral("Error saving project"),
            QStringLiteral(
                "An error occurred while saving the project configuration. Do you have permission to write to the "
                "destination?"));
    }

    setCurrentProjectFile(fileName);

    return res;
}

auto MainWindow::loadConfiguration(const QString &fileName) -> std::expected<void, QString>
{
    // prevent any start/stop/modify action while loading the board
    setConfigModifyAllowed(false);
    showBusyIndicatorProcessing();
    m_configLoadInProgress = true;
    auto uiInhibitCleanup = qScopeGuard([this]() {
        // we should be permitted to run and modify things
        m_configLoadInProgress = false;
        hideBusyIndicator();
        setConfigModifyAllowed(true);
    });

    ProjectSettings ps;
    const auto res = loadProjectConfiguration(
        m_engine,
        ui->graphForm->graphView(),
        m_subjectList,
        m_experimenterList,
        ps,
        fileName,
        this,
        [this]() {
            // This is called just before we start making changes to the current settings,
            // so we need to make sure the user can't accidentally override the previous
            // file by hitting "Save" again if the current project fails to load.
            setCurrentProjectFile(QString());
            changeExperimenter(EDLAuthor());
        },
        [this](const QString &msg) {
            setStatusText(msg);
        });

    if (!res)
        return res;

    // project was loaded successfully!
    setCurrentProjectFile(fileName);

    ui->cbClockTimeInExportDir->setChecked(ps.clockTimeInDir);
    ui->cbSimpleStorageNames->setChecked(ps.simpleNames);
    ui->cbFlatExportDirName->setChecked(ps.flatRoot);
    ui->cbAddMoniker->setChecked(ps.addMoniker);

    changeExportDirLayout(ps.exportDirLayout);
    m_engine->setExportBaseDir(ps.exportBaseDir);
    // Apply any export-dir override that was registered before this project loaded
    // (directly, as we are still loading and the guarded setter would refuse the change)
    if (!m_exportDirOverride.isEmpty())
        m_engine->setExportBaseDir(m_exportDirOverride);
    updateExportDirDisplay();
    ui->expIdEdit->setText(ps.experimentId);

    ui->sbNetExpectedClients->setValue(ps.netExpectedClientCount);
    ui->sbNetTimeout->setValue(ps.netControlTimeoutMs);

    m_intervalRunDialog->setRunsN(ps.intervalRunCount);
    m_intervalRunDialog->setRunDurationMin(ps.intervalRunDurationMin);
    m_intervalRunDialog->setDelayMin(ps.intervalRunDelayMin);

    // Push the full network config (ports, host, instance ID, project settings)
    // before activating modes so the worker starts with the right settings.
    applyNetControllerConfig();
    ui->actionNetRunController->setChecked(ps.netControlEnabled);
    ui->actionNetRunListener->setChecked(ps.netListenerEnabled);

    setExperimenterSelectVisible(!m_experimenterList->isEmpty());

    // (ask to) select an experimenter, if this board file knows some
    if (!m_experimenterList->isEmpty()) {
        if (m_experimenterList->rowCount() == 1) {
            changeExperimenter(m_experimenterList->person(0));
        } else if (isNonInteractive()) {
            LOG_INFO(m_log, "Multiple experimenters are registered for this board, none was selected.");
        } else {
            // we have many people registered for this board, ask user to choose one!
            showExperimenterSelector(QStringLiteral(
                "Welcome to this experiment!\n"
                "Please select your name from the list - in case you can't find it,\n"
                "you may select \"[Not selected]\" to select no experimenter."));
        }

        if (m_engine->experimenter().isValid())
            setStatusText(
                QStringLiteral("Welcome %1! – Board loaded successfully.").arg(qstr(m_engine->experimenter().name)));
    }

    return {};
}

void MainWindow::setExportDirSafe(const QString &dir)
{
    if (dir.isEmpty())
        return;
    if (auto res = setExportDirectory(dir); !res)
        LOG_ERROR(m_log, "Rejected export directory change: {}", res.error());
}

void MainWindow::openDataExportDirectory()
{
    auto dir = QFileDialog::getExistingDirectory(
        this,
        "Select Directory",
        QStandardPaths::writableLocation(QStandardPaths::HomeLocation),
        QFileDialog::ShowDirsOnly);
    setExportDirSafe(dir);
}

void MainWindow::showExperimenterSelector(const QString &message)
{
    auto items = m_experimenterList->toStringList();
    items.append(QStringLiteral("[Not selected]"));
    bool ok;
    const auto selection = QInputDialog::getItem(
        this,
        QStringLiteral("Select an experimenter"),
        message,
        items,
        0,
        false,
        &ok);
    if (!ok)
        return;
    const auto idx = items.indexOf(selection);
    if ((idx < 0) || (idx >= m_experimenterList->rowCount()))
        changeExperimenter(EDLAuthor());
    else
        changeExperimenter(m_experimenterList->person(idx));
}

void MainWindow::changeExperimenter(const EDLAuthor &person)
{
    m_engine->setExperimenter(person);
    ui->currentExperimenterLabel->setText(person.isValid() ? qstr(person.name) : QStringLiteral("[Person not set]"));
}

void MainWindow::changeTestSubject(const TestSubject &subject)
{
    m_engine->setTestSubject(subject);
    updateExportDirDisplay();
}

void MainWindow::changeExperimentId(const QString &text)
{
    m_engine->setExperimentId(text);
    updateExportDirDisplay();
}

QList<ExportPathComponent> MainWindow::exportDirLayoutFromUi() const
{
    QList<ExportPathComponent> layout;
    for (const auto &chipId : ui->exportDirOrderWidget->chipIds()) {
        const auto maybePart = exportDirPathComponentFromKey(chipId.trimmed().toLower());
        if (maybePart.has_value() && !layout.contains(maybePart.value()))
            layout.append(maybePart.value());
    }

    return normalizeExportDirLayout(layout);
}

void MainWindow::changeExportDirLayout(const QList<ExportPathComponent> &layout)
{
    auto normalizedLayout = normalizeExportDirLayout(layout);

    QList<QPair<QString, QString>> chips;
    for (const auto &part : normalizedLayout)
        chips.append(qMakePair(exportDirPathComponentToKey(part), exportDirPathComponentTitle(part)));
    ui->exportDirOrderWidget->setChips(chips);

    // apply to the engine
    m_engine->setExportDirLayout(normalizedLayout);
}

void MainWindow::updateIconStyles()
{
    bool isDark = currentThemeIsDark();
    ui->graphForm->updateIconStyles();
    m_engine->library()->refreshIcons();
    setWidgetIconFromResource(ui->actionRun, "run", isDark);
    setWidgetIconFromResource(ui->actionRunTemp, "run-temp", isDark);
    setWidgetIconFromResource(ui->actionProjectDetails, "project-settings", isDark);
    setWidgetIconFromResource(ui->actionUsbDevices, "usb-device", isDark);
    setWidgetIconFromResource(ui->actionNetRunController, "net-run-controller", isDark);
    setWidgetIconFromResource(ui->actionNetRunListener, "net-run-listener", isDark);
}

void MainWindow::shutdown(int errorCode)
{
    // a run that was stopped because we were asked to terminate did not complete
    if (m_terminationSignal != 0 && errorCode == SY_EXIT_SUCCESS)
        errorCode = SY_EXIT_TERMINATED;

    if (errorCode != 0)
        LOG_WARNING(m_log, "Shutting down with error code: {}", errorCode);

    // The Spinnaker module crashes in an assertion in proprietary code if the application shuts down when
    // Spinnakers "System" singleton is also destroyed.
    // This does not happen on regular module destruction, for some reason. That and the fact that it  looks
    // nicer UI wise to remove modules early, is why modules are destroyed a bit earlier and explicitly here.
    m_engine->removeAllModules();

    const auto quitNow = [errorCode]() {
        if (errorCode == 0)
            qApp->quit();
        else
            qApp->exit(errorCode);
    };

    // let a cue that is still playing (e.g. "run finished") complete before we exit
    if (m_soundCues->isPlaying()) {
        LOG_DEBUG(m_log, "Waiting for sound cue to finish before quitting.");
        connect(m_soundCues, &SoundCuePlayer::playbackFinished, this, quitNow, Qt::SingleShotConnection);
        QTimer::singleShot(4000, this, quitNow);
        return;
    }

    quitNow();
}

void MainWindow::onTerminationRequested(int signum)
{
    if (m_terminationSignal != 0) {
        LOG_INFO(m_log, "Received SIG{} again, still shutting down.", sigabbrev_np(signum));
        return;
    }
    m_terminationSignal = signum;
    LOG_INFO(m_log, "Received SIG{}, stopping and shutting down.", sigabbrev_np(signum));
    closeOnTerminationRequest();
}

void MainWindow::closeOnTerminationRequest()
{
    // modules must not be torn down while a project is still being loaded
    if (m_configLoadInProgress) {
        QTimer::singleShot(100, this, &MainWindow::closeOnTerminationRequest);
        return;
    }

    // Qt would quit with exit code 0 once the window is gone, but we exit with our own code
    // after the run has stopped
    qApp->setQuitOnLastWindowClosed(false);
    close();
}

void MainWindow::showEvent(QShowEvent *event)
{
    QMainWindow::showEvent(event);
    m_busyIndicator->move(ui->stackedWidget->width() - m_busyIndicator->width() - 4, ui->menuBar->height() + 4);

    // restore main window geometry and state
#ifdef SY_PREFER_WAYLAND
    // Create a persistent WindowPositioner for the main window so that its
    // zone position is confirmed by the compositor before any module opens a
    // settings window relative to it. On the very first show (no positioner yet)
    // also restore the geometry saved by the previous session.
    if (QGuiApplication::platformName() == QStringLiteral("wayland")) {
        auto wnd = windowHandle();
        auto ph = wnd->findChild<Winpos::WindowPositioner *>();
        if (!ph) {
            ph = new Winpos::WindowPositioner(wnd, wnd);
            // Defer the restore to the next event loop iteration so the initial
            // Wayland configure exchange (which can override our resize) has
            // completed and the zone item is set up before we apply the geometry.
            const auto geomData = m_gconf->mainWinGeometry();
            QMetaObject::invokeMethod(
                ph,
                [ph, geomData, this]() {
                    if (!ph->restoreGeometry(geomData))
                        restoreGeometry(geomData); // fallback: Qt format or old data
                },
                Qt::QueuedConnection);
        }
    } else {
        restoreGeometry(m_gconf->mainWinGeometry());
    }
#else
    restoreGeometry(m_gconf->mainWinGeometry());
#endif
    restoreState(m_gconf->mainWinState());

    // On the first show after startup, check if Syntalos has been upgraded
    // since the last run and surface a "what's new" dialog if so.
    if (!m_whatsNewChecked) {
        m_whatsNewChecked = true;
        const QString current = syntalosVersion();
        QString lastSeen = m_gconf->lastSeenAppVersion();
        if (lastSeen.isEmpty() && !m_gconf->hasStoredSettings()) {
            // fresh install: just record the current version, no dialog
            m_gconf->setLastSeenAppVersion(current);
        } else {
            // an empty value means we upgraded from a pre-versioning Syntalos
            if (lastSeen.isEmpty())
                lastSeen = QStringLiteral("0.0");
            if (lastSeen != current) {
                m_gconf->setLastSeenAppVersion(current);
                if (isNonInteractive())
                    return;
                QTimer::singleShot(0, this, [this, lastSeen, current]() {
                    WhatsNewDialog dlg(lastSeen, current, this);
                    dlg.exec();
                });
            }
        }
    }
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    setStatusText("Shutting down...");
    QApplication::processEvents();

    // save main window geometry and state to global config
#ifdef SY_PREFER_WAYLAND
    {
        QByteArray geomData;
        if (QGuiApplication::platformName() == QStringLiteral("wayland")) {
            if (const auto wnd = windowHandle()) {
                if (const auto ph = wnd->findChild<Winpos::WindowPositioner *>())
                    geomData = ph->saveGeometry();
            }
        }
        m_gconf->setMainWinGeometry(geomData.isEmpty() ? saveGeometry() : geomData);
    }
#else
    m_gconf->setMainWinGeometry(saveGeometry());
#endif
    m_gconf->setMainWinState(saveState());

    // shutdown the engine and program
    if (m_engine->isActive()) {
        connect(m_engine, &Engine::runStopped, this, [this]() {
            shutdown();
        });
        stopActionTriggered();
        event->accept();
    } else {
        shutdown();
    }
}

void MainWindow::resizeEvent(QResizeEvent *event)
{
    QMainWindow::resizeEvent(event);
    m_busyIndicator->move(ui->stackedWidget->width() - m_busyIndicator->width() - 4, ui->menuBar->height() + 4);
}

void MainWindow::projectNewActionTriggered()
{
    if (m_engine->presentModules().length() > 0) {
        auto reply = QMessageBox::question(
            this,
            QStringLiteral("New project"),
            QStringLiteral(
                "Are you sure you want to start a new project? This will remove all modules and unsaved settings!"),
            QMessageBox::Yes | QMessageBox::No);
        if (reply == QMessageBox::No)
            return;
    }

    // prevent any start/stop/modify action while we are resetting
    setConfigModifyAllowed(false);
    showBusyIndicatorProcessing();
    m_configLoadInProgress = true;
    auto uiInhibitCleanup = qScopeGuard([this]() {
        // we should be permitted to run and modify things
        m_configLoadInProgress = false;
        hideBusyIndicator();
        setConfigModifyAllowed(true);
    });

    setCurrentProjectFile(QString());

    m_subjectList->clear();
    m_experimenterList->clear();
    changeExperimenter(EDLAuthor());
    setExperimenterSelectVisible(!m_experimenterList->isEmpty());

    m_engine->setExportBaseDir(QString());
    updateExportDirDisplay();

    setStatusText("Destroying old modules...");
    m_engine->removeAllModules();

    setStatusText("New project created.");
}

void MainWindow::projectSaveAsActionTriggered()
{
    QString fileName;
    fileName = QFileDialog::getSaveFileName(
        this,
        tr("Select Configuration Filename"),
        m_gconf->lastProjectDir(),
        tr("Syntalos Configuration Files (*.syct)"));

    if (fileName.isEmpty())
        return;

    if (!saveConfiguration(fileName)) {
        QMessageBox::critical(
            this,
            QStringLiteral("Can not save configuration"),
            QStringLiteral("Unable to write configuration file to disk."));
    }
    m_gconf->setLastProjectDir(QFileInfo(fileName).absoluteDir().absolutePath());
}

void MainWindow::projectSaveActionTriggered()
{
    if (m_currentProjectFname.isEmpty()) {
        // we have no project opened, so we just trigger a dialog instead for the user to pick a filename
        projectSaveAsActionTriggered();
        return;
    }

    // NOTE: We *intentionally* make a deep copy of m_currentProjectFname here,
    // to separate it from the currently in-use m_currentProjectFname that may be
    // changed to an empty string in the saveConfiguration() function (affecting
    // its reference which causes unwanted sideeffects without a full copy)

    showBusyIndicatorProcessing();
    if (!saveConfiguration(QString(m_currentProjectFname))) {
        QMessageBox::critical(
            this,
            QStringLiteral("Can not save configuration"),
            QStringLiteral("Unable to write configuration file to disk."));
    }
    hideBusyIndicator();
}

void MainWindow::openProjectFile(const QString &fileName)
{
    if (const auto res = loadProject(fileName); !res)
        reportCriticalError(this, QStringLiteral("Can not load configuration"), res.error());
}

void MainWindow::projectOpenActionTriggered()
{
    auto fileName = QFileDialog::getOpenFileName(
        this,
        QStringLiteral("Select Project Filename"),
        m_gconf->lastProjectDir(),
        QStringLiteral("Syntalos Project Files (*.syct)"));
    if (fileName.isEmpty())
        return;

    openProjectFile(fileName);
    m_gconf->setLastProjectDir(QFileInfo(fileName).absoluteDir().absolutePath());
}

void MainWindow::updateRecentProjectsMenu()
{
    ui->menuOpenRecent->clear();

    const auto recent = m_gconf->recentProjects();
    if (recent.isEmpty()) {
        auto emptyAction = ui->menuOpenRecent->addAction(QStringLiteral("No recent projects"));
        emptyAction->setEnabled(false);
        return;
    }

    const auto projectIcon = iconFromResource(QStringLiteral("project-file"));
    for (const auto &fileName : recent) {
        const QFileInfo fi(fileName);

        auto action = ui->menuOpenRecent->addAction(fi.completeBaseName());
        if (fi.suffix() == QLatin1String("syct"))
            action->setIcon(projectIcon);
        action->setToolTip(fileName);
        action->setStatusTip(fileName);
        action->setData(fileName);
        // grey out (but keep) entries whose file is currently unavailable
        action->setEnabled(fi.exists());
        connect(action, &QAction::triggered, this, [this, fileName]() {
            openRecentProject(fileName);
        });
    }

    ui->menuOpenRecent->addSeparator();
    auto clearAction = ui->menuOpenRecent->addAction(
        QIcon::fromTheme(QStringLiteral("edit-clear-list")),
        QStringLiteral("Clear List"));
    connect(clearAction, &QAction::triggered, this, [this]() {
        m_gconf->clearRecentProjects();
    });
}

void MainWindow::openRecentProject(const QString &fileName)
{
    if (!QFileInfo::exists(fileName)) {
        QMessageBox::warning(
            this,
            QStringLiteral("Project not found"),
            QStringLiteral("The project file '%1' does not exist anymore.").arg(fileName));
        m_gconf->removeRecentProject(fileName);
        return;
    }

    openProjectFile(fileName);
    m_gconf->setLastProjectDir(QFileInfo(fileName).absoluteDir().absolutePath());
}

void MainWindow::on_actionProjectDetails_toggled(bool arg1)
{
    if (arg1)
        ui->stackedWidget->setCurrentWidget(ui->pageProject);
    else
        ui->stackedWidget->setCurrentWidget(ui->pageMain);
}

void MainWindow::globalConfigActionTriggered()
{
    GlobalConfigDialog gcDlg(m_actionCollection, this);

    // react to user color scheme changes instantly
    connect(&gcDlg, &GlobalConfigDialog::defaultColorSchemeChanged, this, [&]() {
        applySelectedAppStyle();
    });

    // show configuration dialog
    gcDlg.exec();

    // sound device or volume may have changed
    m_soundCues->reloadSettings();

    // immediately apply some visual changes
    if (m_gconf->netControlEnabled())
        ui->networkToolBar->show();
    else
        ui->networkToolBar->hide();
}

void MainWindow::setCurrentProjectFile(const QString &fileName)
{
    if (fileName.isEmpty()) {
        this->setWindowTitle(QStringLiteral("Syntalos"));
        if (!m_currentProjectFname.isEmpty())
            LOG_INFO(m_log, "Current board settings file reset.");

        m_engine->netController()->setProjectId(QStringLiteral("new-project"));
        m_currentProjectFname = fileName;
        m_engine->setProjectFileName(QString());
    } else {
        m_currentProjectFname = fileName;
        m_engine->setProjectFileName(fileName);
        QFileInfo fi(fileName);
        this->setWindowTitle(QStringLiteral("Syntalos – %2").arg(fi.completeBaseName()));
        m_gconf->addRecentProject(fileName);

        m_engine->netController()->setProjectId(fi.baseName());
        LOG_INFO(m_log, "Current board settings file: {}", m_currentProjectFname);
    }
}

void MainWindow::updateExportDirDisplay()
{
    // reset any previously applied visual style changes
    auto font = ui->exportBaseDirLabel->font();
    auto palette = QApplication::palette(ui->exportBaseDirLabel);
    font.setBold(false);
    ui->exportBaseDirLabel->setPalette(palette);
    ui->exportBaseDirLabel->setFont(font);

    // reset label on empty, do nothing more if invalid
    if (m_engine->exportBaseDir().isEmpty()) {
        ui->exportBaseDirLabel->setText(QStringLiteral("[No directory selected]"));
        ui->exportDirLabel->setText(QStringLiteral("???"));
        ui->exportDirLabel->setPalette(palette);
    }
    if (!m_engine->exportDirIsValid())
        return;

    ui->exportBaseDirLabel->setText(m_engine->exportBaseDir());
    if (m_engine->exportDirIsTempDir()) {
        // make it REALLY obvious when we are "saving" data in a temporary directory
        font.setBold(true);
        palette.setColor(QPalette::WindowText, SyColorDangerHigh);
        ui->exportBaseDirLabel->setPalette(palette);
        ui->exportBaseDirLabel->setFont(font);
    }

    // we can run as soon as we have a valid base directory, but must not
    // re-enable the run action while a run is still being prepared
    if (!m_engine->isActive())
        setRunPossible(true);

    palette = QApplication::palette(ui->exportDirLabel);
    if (m_engine->exportDirIsTempDir())
        palette.setColor(QPalette::WindowText, SyColorDangerHigh);
    ui->exportDirLabel->setPalette(palette);
    ui->exportDirLabel->setText(m_engine->exportDir());
}

void MainWindow::updateIntervalRunMessage()
{
    ui->runNoticesWidget->setNotice(
        NOTICE_KEY_RUN,
        RunNoticesWidget::Severity::Info,
        QStringLiteral("Running for %1 min every %2 min. Current run: %3/%4.")
            .arg(m_intervalRunDialog->runDurationMin(), 0, 'f', 2)
            .arg(m_intervalRunDialog->runDurationMin() + m_intervalRunDialog->delayMin(), 0, 'f', 2)
            .arg(m_engine->successRunsCount() + 1)
            .arg(m_intervalRunDialog->runsN()));
}

void MainWindow::aboutActionTriggered()
{
    auto about = new AboutDialog(this);
    about->setAttribute(Qt::WA_DeleteOnClose);

    for (auto &info : m_engine->library()->moduleInfo())
        about->addModuleLicense(info->name(), info->license());

    // we must not use exec() here to prevent blocking the GUI during a run
    about->open();
}

void MainWindow::onModuleCreated(ModuleInfo *, AbstractModule *mod)
{
    connect(
        mod,
        &AbstractModule::synchronizerDetailsChanged,
        m_timingsDialog,
        &TimingsDialog::onSynchronizerDetailsChanged,
        Qt::QueuedConnection);
    connect(
        mod,
        &AbstractModule::synchronizerOffsetChanged,
        m_timingsDialog,
        &TimingsDialog::onSynchronizerOffsetChanged,
        Qt::QueuedConnection);
}

void MainWindow::onElapsedTimeUpdate()
{
    const auto elapsedTime = m_engine->currentRunElapsedTime();
    const auto elapsedSecs = std::chrono::duration_cast<std::chrono::seconds>(elapsedTime).count();
    ui->elapsedTimeLabel->setText(QStringLiteral("%1:%2:%3")
                                      .arg(elapsedSecs / 3600, 2, 10, QLatin1Char('0'))
                                      .arg((elapsedSecs / 60) % 60, 2, 10, QLatin1Char('0'))
                                      .arg(elapsedSecs % 60, 2, 10, QLatin1Char('0')));

    if (m_isIntervalRun) {
        // stop the current run in interval mode when its maximum runtime was reached
        if (std::chrono::duration_cast<std::chrono::seconds>(elapsedTime).count()
            < (m_intervalRunDialog->runDurationMin() * 60))
            return;

        if (m_engine->successRunsCount() >= m_intervalRunDialog->runsN()) {
            m_isIntervalRun = false;
            stopActionTriggered();
            return;
        }

        // stop the current run, the interval loop will start another one unless we
        // reached the expected run count
        m_engine->stop();
    } else if (m_runMaxDuration.count() > 0) {
        // stop the current run when the maximum runtime was reached
        if (std::chrono::duration_cast<std::chrono::seconds>(elapsedTime) < m_runMaxDuration)
            return;

        stopActionTriggered();
    }
}

void MainWindow::setStatusText(const QString &msg)
{
    m_statusBarLabel->setText(msg);
    QApplication::processEvents();
}

auto MainWindow::loadProject(const QString &fname) -> std::expected<void, QString>
{
    if (m_configLoadInProgress)
        return std::unexpected(QStringLiteral("Another project is currently being loaded."));
    if (m_engine->isActive())
        return std::unexpected(QStringLiteral("A run is active, can not load a project now."));

    setStatusText("Loading settings...");
    if (const auto res = loadConfiguration(fname); !res) {
        m_engine->removeAllModules();
        return res;
    }
    return {};
}

auto MainWindow::setExportDirectory(const QString &dir) -> std::expected<void, QString>
{
    if (dir.isEmpty())
        return std::unexpected(QStringLiteral("No export directory given."));
    if (m_configLoadInProgress)
        return std::unexpected(QStringLiteral("A project is currently being loaded, can not change its settings."));
    if (m_engine->isActive())
        return std::unexpected(QStringLiteral("A run is active, can not change the export directory now."));
    if (!QDir().mkpath(dir))
        return std::unexpected(QStringLiteral("Unable to create export directory '%1'.").arg(dir));

    m_engine->setExportBaseDir(dir);
    updateExportDirDisplay();
    updateManualRunPossible();
    return {};
}

auto MainWindow::startRun(bool ephemeral, int maxDurationSec) -> std::expected<void, QString>
{
    if (m_configLoadInProgress)
        return std::unexpected(QStringLiteral("A project is currently being loaded, can not start a run."));
    if (m_engine->isActive())
        return std::unexpected(QStringLiteral("A run is already active."));
    if (m_engine->presentModules().isEmpty())
        return std::unexpected(QStringLiteral("No modules are present, there is nothing to run."));
    if (!ephemeral && !m_engine->exportDirIsValid())
        return std::unexpected(QStringLiteral("The data export directory is not valid."));

    m_runMaxDuration = seconds_t(std::max(maxDurationSec, 0));
    if (ephemeral)
        temporaryRunActionTriggered();
    else
        runActionTriggered();
    m_runMaxDuration = seconds_t(0);

    return {};
}

void MainWindow::stopRun()
{
    if (m_engine->isActive())
        stopActionTriggered();
}

void MainWindow::requestQuit()
{
    closeOnTerminationRequest();
}

bool MainWindow::isProjectLoadInProgress() const
{
    return m_configLoadInProgress;
}

Engine *MainWindow::engine() const
{
    return m_engine;
}

void MainWindow::setNetPortOverrides(int controlPort, int feedbackPort)
{
    if (controlPort >= 0)
        m_netCtlPortOverride = controlPort;
    if (feedbackPort >= 0)
        m_netFbPortOverride = feedbackPort;
}

void MainWindow::setExportDirOverride(const QString &dir)
{
    m_exportDirOverride = dir;
}

void MainWindow::setRunStatisticsOutputFile(const QString &path)
{
    m_engine->setRunStatisticsOutputFile(path);
}

NetworkControlConfig MainWindow::buildNetControlConfig() const
{
    NetworkControlConfig cfg;
    cfg.controlPort = (m_netCtlPortOverride >= 0) ? m_netCtlPortOverride : m_gconf->netControlPort();
    cfg.feedbackPort = (m_netFbPortOverride >= 0) ? m_netFbPortOverride : m_gconf->netFeedbackPort();
    cfg.controlHost = m_gconf->netControlHost();
    cfg.instanceId = m_gconf->instanceId();
    cfg.expectedClientCount = ui->sbNetExpectedClients->value();
    cfg.controlTimeoutMs = ui->sbNetTimeout->value();
    return cfg;
}

void MainWindow::applyNetControllerConfig()
{
    m_engine->netController()->applyConfig(buildNetControlConfig());
}

void MainWindow::scheduleProjectAutorun(const QString &projectFname, bool ephemeral, int runDurationSec)
{
    // set run time limit
    const bool quitAfterRun = runDurationSec > 0;
    if (quitAfterRun)
        m_runMaxDuration = seconds_t(runDurationSec);

    // defer until the main application has loaded.
    QTimer::singleShot(0, this, [this, projectFname, ephemeral, quitAfterRun]() {
        // load requested project file
        if (const auto res = loadConfiguration(projectFname); !res) {
            LOG_ERROR(m_log, "Failed to load project '{}': {}", projectFname, res.error());
            shutdown(SY_EXIT_LOAD_ERROR);
            return;
        }
        qApp->processEvents();

        // check if we can actually run
        if (!m_engine->exportDirIsValid() && isNonInteractive()) {
            LOG_ERROR(m_log, "Export directory is not valid, cannot start run.");
            shutdown(SY_EXIT_NOT_FOUND);
            return;
        }

        // quit cleanly once the run has finished
        connect(
            m_engine,
            &Engine::runStopped,
            this,
            [this, quitAfterRun]() {
                if (quitAfterRun) {
                    QTimer::singleShot(0, this, [this]() {
                        shutdown(m_engine->hasFailed() ? SY_EXIT_RUN_FAILED : SY_EXIT_SUCCESS);
                    });
                }

                m_engine->setAlwaysOverrideExportDir(false);
            },
            Qt::SingleShotConnection);

        // override existing data if we run in non-interactive mode, to avoid asking the user about it
        // (This is dangerous, which is why this option should only be used for testing, or in well-designed automation)
        if (isNonInteractive())
            m_engine->setAlwaysOverrideExportDir(true);

        // trigger the actual run
        qApp->processEvents();
        if (ephemeral)
            temporaryRunActionTriggered();
        else
            runActionTriggered();

        // If the run failed before it could start (e.g. network prepare timeout), the
        // runStopped signal is never emitted, so the SingleShotConnection above will not
        // fire and the process would hang.  Detect this and shut down explicitly.
        if (!m_engine->isRunning() && !m_engine->isActive() && m_engine->hasFailed() && quitAfterRun) {
            QTimer::singleShot(0, this, [this]() {
                shutdown(SY_EXIT_RUN_FAILED);
            });
            return;
        }
    });
}

void MainWindow::moduleErrorReceived(AbstractModule *mod, const QString &message)
{
    auto errorTitle = QStringLiteral("Run Failed");
    if (mod != nullptr)
        errorTitle = QStringLiteral("Error in: %1").arg(mod->name());
    reportCriticalError(this, errorTitle, message);
}

void MainWindow::onEnginePreRunPrepare()
{
    m_rtElapsedTimer->start();
    showBusyIndicatorProcessing();
    m_timingsDialog->clear();

    ui->runNoticesWidget->clearNotice(NOTICE_KEY_DISK);
    ui->runNoticesWidget->clearNotice(NOTICE_KEY_MEMORY);
    ui->runNoticesWidget->clearNotice(NOTICE_KEY_CPU);
    ui->runNoticesWidget->clearNotice(NOTICE_KEY_STREAMS);
    ui->actionNetRunController->setEnabled(false);
    ui->actionNetRunListener->setEnabled(false);

    // Tf we include the clock time, we need to update the export dir display
    // on every run, since the current time has changed.
    // (Technically, we would also have to do that for day changes at 00:00, but
    // we just pretend like PhD students don't run experiments that late...
    // Optimism is bliss, and simpler code in this case.)
    if (ui->cbClockTimeInExportDir->isChecked())
        updateExportDirDisplay();
}

void MainWindow::onEngineRunStarted()
{
    // a library we loaded may have replaced our signal handlers, in which case a
    // termination request would no longer stop the run cleanly
    m_termSignalWatcher->ensureHandlersInstalled();

    // we passed preflight and are actually running now,
    // therefore the user is permitted to cancel a run
    setRunUiControlStates(true, true);
    showBusyIndicatorRunning();

    m_soundCues->play(SoundCue::RunStarted);
}

void MainWindow::onEngineRunFinishedCue()
{
    // This is deliberately not part of onEngineStopped(), as that one is also
    // called manually after interval runs and returns early while in interval mode.
    // The engine's failure state is still valid here, as it is only reset by the next run.
    m_soundCues->play(m_engine->hasFailed() ? SoundCue::RunFinishedFailure : SoundCue::RunFinishedSuccess);
}

void MainWindow::onEngineModuleFailed(AbstractModule *, const QString &, bool runStopping)
{
    // if the run is stopping because of this failure, the run-failure cue
    // will be played once the run has been torn down, so we stay silent here
    if (!runStopping)
        m_soundCues->play(SoundCue::ModuleFailed);
}

void MainWindow::onEngineStopped()
{
    // make the statistics of the run that just ended available in the log dialog
    m_logViewDialog->setRunStatistics(m_engine->lastRunStatistics());

    // do nothing if we are still in interval mode and will launch again
    if (m_isIntervalRun)
        return;

    // reset everything so we can start again
    m_rtElapsedTimer->stop();
    m_runMaxDuration = seconds_t(0);
    hideBusyIndicator();
    setRunPossible(true);
    setRunUiControlStates(false, false);

    ui->runNoticesWidget->clearNotice(NOTICE_KEY_DISK);
    ui->runNoticesWidget->clearNotice(NOTICE_KEY_MEMORY);
    ui->runNoticesWidget->clearNotice(NOTICE_KEY_CPU);
    ui->runNoticesWidget->clearNotice(NOTICE_KEY_STREAMS);
    ui->actionNetRunController->setEnabled(true);
    ui->actionNetRunListener->setEnabled(true);

    // reset connection heat so no edge keeps pulsing after the run ends
    ui->graphForm->resetAllConnectionHeat();
}

void MainWindow::onEngineResourceWarningUpdate(Engine::SystemResource kind, bool resolved, const QString &message)
{
    QString key;
    auto severity = RunNoticesWidget::Severity::Warning;
    switch (kind) {
    case Engine::StorageSpace:
        key = NOTICE_KEY_DISK;
        break;
    case Engine::Memory:
        key = NOTICE_KEY_MEMORY;
        break;
    case Engine::CpuCores:
        key = NOTICE_KEY_CPU;
        severity = RunNoticesWidget::Severity::Info;
        break;
    case Engine::StreamBuffers:
        key = NOTICE_KEY_STREAMS;
        break;
    }

    if (resolved) {
        ui->runNoticesWidget->resolveNotice(key, message);
    } else {
        ui->runNoticesWidget->setNotice(key, severity, message);
        // the engine only emits a warning once until it is resolved, so this won't spam
        if (severity != RunNoticesWidget::Severity::Info)
            m_soundCues->play(SoundCue::ResourceWarning);
    }
}

void MainWindow::onEngineConnectionHeatChanged(VarStreamInputPort *iport, ConnectionHeatLevel hlevel)
{
    ui->graphForm->setConnectionHeat(iport, hlevel);
}

void MainWindow::statusMessageChanged(const QString &message)
{
    setStatusText(message);
}

QByteArray MainWindow::loadBusyAnimation(const QString &name) const
{
    bool isDark = currentThemeIsDark();

    QFile f(QStringLiteral(":/animations/") + name);
    if (!f.open(QFile::ReadOnly | QFile::Text)) {
        LOG_WARNING(m_log, "Failed to load busy animation {}: {}", name, f.errorString());
        return QByteArray();
    }

    QTextStream in(&f);
    auto svgData = in.readAll();
    if (!isDark)
        return svgData.toLocal8Bit();

    // adjust for dark theme
    return svgData.replace(QStringLiteral("#232629"), QStringLiteral("#eff0f1")).toLocal8Bit();
}

void MainWindow::showBusyIndicatorProcessing()
{
    m_busyIndicator->load(loadBusyAnimation(QStringLiteral("busy.svg")));
    m_busyIndicator->show();
    QApplication::processEvents();
}

void MainWindow::showBusyIndicatorRunning()
{
    m_busyIndicator->load(loadBusyAnimation(QStringLiteral("running.svg")));
    m_busyIndicator->show();
    QApplication::processEvents();
}

void MainWindow::showBusyIndicatorWaiting()
{
    m_busyIndicator->load(loadBusyAnimation(QStringLiteral("waiting.svg")));
    m_busyIndicator->show();
    QApplication::processEvents();
}

void MainWindow::hideBusyIndicator()
{
    m_busyIndicator->load(QByteArray());
    m_busyIndicator->hide();
    QApplication::processEvents();
}

void MainWindow::on_actionEditComment_triggered()
{
    auto dlg = new CommentDialog(m_engine, this);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    // we must not use dlg.exec() here to prevent blocking the GUI during a run
    dlg->open();
}

void MainWindow::on_actionSubjectsLoad_triggered()
{
    QString fileName;
    fileName = QFileDialog::getOpenFileName(
        this,
        QStringLiteral("Open Animal List"),
        QStandardPaths::writableLocation(QStandardPaths::HomeLocation),
        QStringLiteral("TOML Markup Files (*.toml)\nAll Files (*)"));
    if (fileName.isEmpty())
        return;

    QFile f(fileName);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return;

    const auto bytes = f.readAll();
    if (bytes != nullptr) {
        QString parseError;
        const auto var = parseTomlData(bytes, parseError);
        if (parseError.isEmpty())
            m_subjectList->fromVariantHash(var);
        else
            QMessageBox::critical(
                this,
                QStringLiteral("Unable to parse subjects list"),
                QStringLiteral("Unable to load subjects list: %1").arg(parseError));
    }
}

void MainWindow::on_actionSubjectsSave_triggered()
{
    QString fileName;
    fileName = QFileDialog::getSaveFileName(
        this,
        tr("Save Animal List"),
        QStandardPaths::writableLocation(QStandardPaths::HomeLocation),
        tr("TOML Markup Files (*.toml)"));

    if (fileName.isEmpty())
        return;
    if (!fileName.endsWith(".toml"))
        fileName = QStringLiteral("%1.toml").arg(fileName);

    QFile f(fileName);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text))
        return;

    QTextStream out(&f);
    out << qVariantHashToTomlData(m_subjectList->toVariantHash());
}

void MainWindow::on_actionTimings_triggered()
{
    m_timingsDialog->show();
}

void MainWindow::on_actionShowLog_triggered()
{
    m_logViewDialog->setModuleLoaderLogHtml(m_engine->library()->issueLogHtml());

    // non-modal, so the log can be watched during a run
    m_logViewDialog->show();
    m_logViewDialog->raise();
    m_logViewDialog->activateWindow();
}

void MainWindow::on_actionSystemInfo_triggered()
{
    auto sysInfoDlg = new SysInfoDialog(m_engine->sysInfo(), this);
    sysInfoDlg->setAttribute(Qt::WA_DeleteOnClose);
    // we must not use exec() here to prevent blocking the GUI during a run
    sysInfoDlg->open();
}

/**
 * @brief Get output of lsusb as tree.
 */
static QString fetchLsUsbOutputHtml()
{
    QProcess lsusbProc;
    lsusbProc.start("lsusb", QStringList() << "-t");
    lsusbProc.waitForFinished();
    QString lsusbOut(lsusbProc.readAllStandardError());
    lsusbOut += lsusbProc.readAllStandardOutput();

    QString lsusbHtml;
    QTextStream htmlOut(&lsusbHtml);
    htmlOut << "<html>\n";
    for (auto &line : lsusbOut.split('\n')) {
        if (line.startsWith("/:"))
            htmlOut << "<b>" << line << "</b><br/>\n";
        else
            htmlOut << line << "<br/>\n";
    }

    return lsusbHtml;
}

void MainWindow::on_actionUsbDevices_triggered()
{
    QDialog dlg;
    QVBoxLayout layout;
    QTextEdit lsusbBox;
    layout.addWidget(&lsusbBox);
    dlg.setLayout(&layout);
    layout.setContentsMargins(4, 4, 4, 4);

    lsusbBox.setWordWrapMode(QTextOption::NoWrap);
    lsusbBox.setReadOnly(true);
    lsusbBox.setText(fetchLsUsbOutputHtml());

    QWidget buttonBox;
    QHBoxLayout btnLayout;
    btnLayout.setContentsMargins(2, 2, 2, 2);
    buttonBox.setLayout(&btnLayout);

    QPushButton btnRefresh("Refresh", &dlg);
    btnLayout.addWidget(&btnRefresh);
    connect(&btnRefresh, &QPushButton::clicked, &btnRefresh, [&]() {
        lsusbBox.setText(fetchLsUsbOutputHtml());
    });

    QPushButton btnOpenUsbView(&dlg);
    btnLayout.addWidget(&btnOpenUsbView);
    bool usbViewFound = !findHostExecutable("usbview").isEmpty();
    btnOpenUsbView.setText(usbViewFound ? "Open USBView" : "Install USBView");

    connect(&btnOpenUsbView, &QPushButton::clicked, &btnOpenUsbView, [&]() {
        if (usbViewFound)
            runHostExecutable("usbview", QStringList(), false);
        else
            QProcess::startDetached("xdg-open", QStringList() << "appstream:com.kroah.usbview");
        QTimer::singleShot(0, &dlg, &QDialog::close);
    });

    layout.addWidget(&buttonBox);

    dlg.setWindowTitle(QStringLiteral("USB Device Tree"));
    dlg.resize(600, 400);
    dlg.exec();
}

void MainWindow::on_actionIntervalRunConfig_triggered()
{
    m_intervalRunDialog->exec();
}

void MainWindow::on_actionOnlineDocs_triggered()
{
    QDesktopServices::openUrl(QUrl("https://syntalos.org/docs/", QUrl::TolerantMode));
}

void MainWindow::on_actionReportIssue_triggered()
{
    QMessageBox::information(
        this,
        QStringLiteral("Info on reporting issues"),
        QStringLiteral(
            "You will be redirected to GitHub where you can file an issue (you may need to register an "
            "account there first).\n"
            "To file an actionable issue report, please think about these things:\n"
            "  • What did you want or expect to happen?\n"
            "  • What happened instead?\n"
            "  • What kind of configuration were you trying to run?\n"
            "  • Are there any warnings listed on the system diagnostics page of Syntalos?\n"
            "Happy issue reporting!"));
    QDesktopServices::openUrl(QUrl(SY_BUG_REPORT_URL, QUrl::TolerantMode));
}

void MainWindow::on_actionHelpDiscuss_triggered()
{
    QDesktopServices::openUrl(QUrl("https://github.com/syntalos/syntalos/discussions", QUrl::TolerantMode));
}

void MainWindow::on_actionBenchmark_triggered()
{
    const auto benchExe = findToolExecutable(
        QStringLiteral("tools/sybench/syntalos-benchmark"),
        QStringLiteral(BINDIR "/syntalos-benchmark"));
    if (benchExe.isEmpty()) {
        QMessageBox::warning(
            this,
            QStringLiteral("Benchmark unavailable"),
            QStringLiteral("The system benchmark tool was not found. Syntalos may have been built without it."));
        return;
    }

    // only one Syntalos instance is allowed simultaneously
    const auto reply = QMessageBox::question(
        this,
        QStringLiteral("Run System Benchmark"),
        QStringLiteral(
            "The benchmark launches Syntalos repeatedly on generated projects, so this "
            "instance has to close first.\n\nClose Syntalos and start the benchmark now?"),
        QMessageBox::Yes | QMessageBox::No,
        QMessageBox::No);
    if (reply != QMessageBox::Yes)
        return;

    QProcess proc;
    proc.setProgram(benchExe);
    proc.setArguments({QStringLiteral("--syntalos-bin"), QCoreApplication::applicationFilePath()});
    if (!proc.startDetached()) {
        QMessageBox::critical(
            this,
            QStringLiteral("Benchmark unavailable"),
            QStringLiteral("Unable to start %1").arg(benchExe));
        return;
    }
    close();
}

void MainWindow::on_actionEdlDoctor_triggered()
{
    const auto doctorExe = findToolExecutable(
        QStringLiteral("tools/edldoctor/syntalos-edldoctor"),
        QStringLiteral(BINDIR "/syntalos-edldoctor"));
    if (doctorExe.isEmpty()) {
        QMessageBox::warning(
            this,
            QStringLiteral("EDL Doctor unavailable"),
            QStringLiteral("The EDL Doctor tool was not found. Your Syntalos installation may be incomplete."));
        return;
    }

    // start in the folder this project stores its recordings in
    QStringList args;
    if (!m_engine->exportBaseDir().isEmpty())
        args.append(m_engine->exportBaseDir());

    QProcess proc;
    proc.setProgram(doctorExe);
    proc.setArguments(args);
    if (!proc.startDetached())
        QMessageBox::critical(
            this,
            QStringLiteral("EDL Doctor unavailable"),
            QStringLiteral("Unable to start %1").arg(doctorExe));
}

void MainWindow::on_actionOpenCrashCollector_triggered()
{
    auto crashReportExe = findToolExecutable(
        QStringLiteral("tools/crashreport/syntalos-crashreport"),
        QStringLiteral(LIBEXECDIR "/syntalos-crashreport"));
    if (crashReportExe.isEmpty())
        crashReportExe = QStringLiteral(LIBEXECDIR "/syntalos-crashreport");

    QProcess proc;
    proc.setProgram(crashReportExe);
    proc.startDetached();
}
