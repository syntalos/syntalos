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
#include "engine.h"

// When compiled with -fsanitize=address or -fsanitize=leak, we modify behavior
// a bit. E.g. we may trigger an explicit LSan leak check after every run, so
// leaks are surfaced between runs, not only at process exit.
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SY_HAS_LSAN 1
#endif
#endif
#if !defined(SY_HAS_LSAN) && defined(__SANITIZE_ADDRESS__)
#define SY_HAS_LSAN 1
#endif
#if !defined(SY_HAS_LSAN) && defined(__SANITIZE_LEAK__)
#define SY_HAS_LSAN 1
#endif
#ifdef SY_HAS_LSAN
#include <sanitizer/lsan_interface.h>
#endif

#include <QCoreApplication>
#include <QDBusInterface>
#include <QDBusReply>
#include <QDBusUnixFileDescriptor>
#include <QDateTime>
#include <QElapsedTimer>
#include <QSet>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QVector>
#include <QWidget>
#include <algorithm>
#include <memory>
#include <functional>
#include <libusb.h>
#include <pthread.h>

#include "fabric/logging.h"
#include "datactl/syclock.h"
#include "datactl/edlstorage.h"
#include "datactl/priv/cpuaffinity.h"
#include "datactl/priv/rtkit.h"
#include "utils/misc.h"
#include "utils/tomlutils.h"
#include "utils/resourceinfo.h"

#include "globalconfig.h"
#include "moduleeventthread.h"
#include "networkcontroller.h"
#include "projectmetrics.h"
#include "fabric/runstatistics.h"
#include "modulelibrary.h"
#include "mlinkmodule.h"
#include "sysinfo.h"
#include "syscopeguard.h"
#include "uiprompts.h"
#include "symemopt.h"

static_assert(
    std::is_same<std::thread::native_handle_type, pthread_t>::value,
    "Native thread implementation for std::thread must be pthread");

using namespace Syntalos;

// Convenience macro for e.g. threads that want to access the engine logger
#define getEngineLog getLogger("engine")

// Time without new USB hotplug events before we notify modules, so device drivers can bind
// and set up device nodes, and a burst of events (e.g. from a hub) is merged into one.
static constexpr int USB_HOTPLUG_SETTLE_MSEC = 500;
// Upper limit for the time between the first pending USB hotplug event and the notification
static constexpr int USB_HOTPLUG_MAX_DELAY_MSEC = 3000;

static int engineUsbHotplugDispatchCB(
    struct libusb_context *ctx,
    struct libusb_device *dev,
    libusb_hotplug_event event,
    void *enginePtr);

class ThreadDetails
{
public:
    explicit ThreadDetails()
        : name(createRandomString(8)),
          niceness(0),
          allowedRTPriority(0),
          realtime(false)
    {
    }

    QString name;
    int niceness;
    int allowedRTPriority;
    bool realtime;
    std::vector<uint> cpuAffinity;
};

/**
 * @brief Simple pthread wrapper for module-dedicated Syntalos threads.
 */
class SyThread
{
public:
    enum Backend {
        BackendDefault,
        BackendQThread
    };

    explicit SyThread(
        ThreadDetails &details,
        AbstractModule *module,
        OptionalWaitCondition *waitCondition,
        Backend threadBackend = BackendDefault)
        : m_created(false),
          m_threadBackend(BackendDefault),
          m_pThread(0),
          m_joined(false),
          m_td(details),
          m_mod(module),
          m_waitCond(waitCondition)
    {
        if (threadBackend == BackendQThread) {
            m_threadBackend = BackendQThread;
            m_qThread = std::unique_ptr<QThread>(QThread::create(&SyThread::executeModuleThread, this));
            m_qThread->start();
        } else {
            auto r = pthread_create(&m_pThread, nullptr, &SyThread::executeModuleThread, this);
            if (r != 0)
                throw std::runtime_error{strerror(r)};
        }
        m_created = true;
    }

    ~SyThread()
    {
        if (m_created)
            join();
    }

    SyThread(const SyThread &other) = delete;
    SyThread &operator=(const SyThread &other) = delete;
    SyThread(SyThread &&other) = delete;

    void join()
    {
        if (m_joined || !m_created)
            return;

        if (m_threadBackend == BackendQThread) {
            m_qThread->quit();
            m_qThread->wait();
        } else {
            auto r = pthread_join(m_pThread, nullptr);
            if (r != 0)
                throw std::runtime_error{strerror(r)};
        }

        m_joined = true;
    }

    bool joined() const
    {
        return m_joined;
    }

    const ThreadDetails &details() const
    {
        return m_td;
    }

    /**
     * @brief True if the priority elevation requested for the thread (realtime or niceness) took effect.
     */
    bool priorityApplied() const
    {
        return m_priorityApplied;
    }

    /**
     * @brief Resource usage of this thread, recorded by the thread itself right before it exited.
     *
     * Only set after the thread was joined.
     */
    const std::optional<ThreadUsageStats> &threadUsage() const
    {
        return m_usage;
    }

    bool joinTimeout(uint seconds)
    {
        if (m_threadBackend == BackendQThread) {
            return m_qThread->wait(seconds * MS_PER_S);
        } else {
            struct timespec ts = {};

            if (clock_gettime(CLOCK_REALTIME, &ts) == -1) {
                LOG_CRITICAL(getEngineLog, "Unable to obtain absolute time since epoch!");
                join();
                return true;
            }

            ts.tv_sec += seconds;
            if (pthread_timedjoin_np(m_pThread, nullptr, &ts) == 0) {
                m_joined = true;
                return true;
            }

            return false;
        }
    }

private:
    bool m_created;
    Backend m_threadBackend;
    pthread_t m_pThread;
    std::unique_ptr<QThread> m_qThread;

    bool m_joined;
    ThreadDetails m_td;
    AbstractModule *m_mod;
    OptionalWaitCondition *m_waitCond;

    bool m_priorityApplied{false};
    std::optional<ThreadUsageStats> m_usage;

    /**
     * @brief Main entry point for engine-managed module threads.
     */
    static void *executeModuleThread(void *udata)
    {
        auto self = static_cast<SyThread *>(udata);
        pthread_setname_np(pthread_self(), qPrintable(self->m_td.name.mid(0, 15)));

        // set CPU affinity
        if (!self->m_td.cpuAffinity.empty())
            thread_set_affinity_from_vec(pthread_self(), self->m_td.cpuAffinity);

        // Apply exactly one priority elevation for this thread: realtime takes
        // precedence over niceness.
        if (self->m_td.realtime) {
            if (setCurrentThreadRealtime(self->m_td.allowedRTPriority)) {
                self->m_priorityApplied = true;
                LOG_INFO(getEngineLog, "Module thread for '{}' set to realtime mode.", self->m_mod->name());
            }
        } else if (self->m_td.niceness != 0) {
            self->m_priorityApplied = setCurrentThreadNiceness(self->m_td.niceness);
        }

        self->m_mod->runWorker(self->m_waitCond);

        // A module thread that returns without ever signalling readiness (and without
        // raising an error) would leave the engine waiting for it forever. The thread
        // is gone at this point, so flag the module as failed to let the launch abort.
        if (self->m_mod->state() == ModuleState::PREPARING)
            Engine::flagThreadExitedBeforeReady(self->m_mod);

        // record what this thread consumed, for the run statistics (read after join)
        self->m_usage = captureCurrentThreadUsage();

        if (self->m_threadBackend != BackendQThread)
            pthread_exit(nullptr);
        return nullptr;
    }
};

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpadded"

// only trust the disk rate estimate once the disk is actually being written to at a relevant pace
static constexpr double DISK_MIN_RELEVANT_RATE_BPS = 100.0 * 1000.0; // 100 kB/s
static constexpr double MEM_MIN_RELEVANT_RATE_BPS = 1024.0 * 1024.0; // 1 MiB/s

// Resource checks are cheap, but we still want to stay out of the way while everything is fine:
// poll sparingly by default, and switch to a fast cadence only once we see resource pressure.
static constexpr int MEM_CHECK_INTERVAL_MSEC = 10 * 1000;
static constexpr int MEM_CHECK_INTERVAL_FAST_MSEC = 1000;
static constexpr int DISK_CHECK_INTERVAL_MSEC = 60 * 1000;
static constexpr int DISK_CHECK_INTERVAL_FAST_MSEC = 10 * 1000;

// delay after the start of a run, before we save a provisional snapshot of the experiment metadata
static constexpr int PROVISIONAL_METADATA_SAVE_DELAY_MSEC = 10 * 1000;

// Subscription queue lengths are sampled often (only a couple of atomic loads per connection)
// to track the peak backlog for the run statistics, but the heat level with its trend logic is
// only evaluated every few samples so that its growth thresholds keep their meaning.
static constexpr int SUBBUF_PEAK_SAMPLE_INTERVAL_MSEC = 1000;
static constexpr uint SUBBUF_HEAT_EVAL_EVERY_N_SAMPLES = 5;

// How long the thread of a module may take to finish before we go on and stop the other modules first
static constexpr int MODULE_STOP_GRACE_SEC = 2;

class EngineResourceMonitorData
{
public:
    EngineResourceMonitorData()
        : diskTrend(DISK_MIN_RELEVANT_RATE_BPS),
          memTrend(MEM_MIN_RELEVANT_RATE_BPS)
    {
    }

    struct SubscriptionBufferWatchData {
        VariantStreamSubscription *sub;
        VarStreamInputPort *port;
        ConnectionHeatLevel heat;

        size_t estBytesPerItem;  // O(1) per-item memory estimate
        size_t prevPendingCount; // previous tick's queue length

        // run statistics
        size_t peakPendingCount;     // largest queue length observed during the run
        ConnectionHeatLevel maxHeat; // highest heat level reached during the run
    };

    std::vector<SubscriptionBufferWatchData> monitoredSubscriptions;
    std::vector<SubscriptionBufferWatchData> lastRunSubscriptions; // snapshot of the watch data when monitoring stopped
    QString exportDirPath;

    bool diskSpaceWarningEmitted;
    bool diskFastPolling;
    bool memoryWarningEmitted;
    bool memFastPolling;
    bool subBufferWarningEmitted;
    bool emergencyOOMStop;
    uint subBufferTick; // buffer monitor ticks since the run started

    // how fast are disk space and memory being used up?
    ResourceTrend diskTrend;
    ResourceTrend memTrend;

    QTimer diskSpaceCheckTimer;
    QTimer memCheckTimer;
    QTimer subBufferCheckTimer;
};

class Engine::Private
{
public:
    Private()
        : initialized(false),
          alwaysOverrideExportDir(false),
          monitoring(new EngineResourceMonitorData),
          usbCtx(nullptr)
    {
    }
    ~Private() {}

    QuillLogger *log;

    bool initialized;
    SysInfo *sysInfo;
    GlobalConfig *gconf;
    std::unique_ptr<ProjectMetrics> projectMetrics;
    QWidget *parentWidget;
    QList<AbstractModule *> presentModules;
    ModuleLibrary *modLibrary;
    std::shared_ptr<SyncTimer> timer;
    std::vector<uint> mainThreadCoreAffinity;

    QString exportBaseDir;
    QString exportDir;
    QString exportName;
    bool exportDirIsTempDir;
    bool exportDirIsValid;
    bool alwaysOverrideExportDir;

    EDLAuthor experimenter;
    TestSubject testSubject;
    QString experimentIdTmpl;
    QString experimentIdFinal;
    bool simpleStorageNames;
    bool useCollectionMoniker;
    bool clockTimeInExportDir;
    bool flatExportDirName;
    QList<ExportPathComponent> exportDirLayout;

    std::atomic_bool active;
    std::atomic_bool running;
    std::atomic_bool failed;
    QString runFailedReason;
    bool runIsEphemeral;

    QString lastRunExportDir;
    QString nextRunComment;

    MetaStringMap extraRunAttrs; // extra attributes injected by external components (e.g. network controller)
    NetworkController *netCtl;

    bool stopRequested{false}; // set by stop() to interrupt a blocking wait cleanly

    QList<QPair<AbstractModule *, QString>> pendingErrors;

    bool saveInternal;
    std::shared_ptr<EDLGroup> edlInternalData;
    QHash<std::string, std::shared_ptr<TimeSyncFileWriter>> internalTSyncWriters;

    std::unique_ptr<EngineResourceMonitorData> monitoring;
    int runCount;
    int runCountPadding;

    std::shared_ptr<RunStatistics> lastRunStats;
    QString runStatsOutputFile;

    libusb_context *usbCtx;
    libusb_hotplug_callback_handle usbHotplugCBHandle;
    QTimer *usbEventsTimer;

    // pending (not yet dispatched) USB hotplug events
    QTimer *usbDispatchTimer;
    QElapsedTimer usbPendingSince;
    uint usbPendingCount{0};
    bool usbArrivedPending{false};
    bool usbLeftPending{false};
};
#pragma GCC diagnostic pop

/**
 * @brief Resource usage snapshot taken right before a run starts.
 */
struct Engine::RunStatsBaseline {
    QDateTime wallTime;
    symaster_timepoint monotonicTime; // for the length of the window the usage deltas cover
    std::optional<ThreadUsageStats> process;
    std::optional<ThreadUsageStats> mainThread;
    QHash<AbstractModule *, ThreadUsageStats> workers; // out-of-process module workers (pid in tid field)
};

/**
 * @brief Everything collectRunStatistics() needs from the run that just ended.
 */
struct Engine::RunStatsCollectInput {
    const ModuleRunOrder &modOrder;
    const QList<AbstractModule *> &threadedModules;
    const std::vector<std::unique_ptr<SyThread>> &dThreads;
    const QHash<QString, std::shared_ptr<ModuleEventThread>> &evThreads;
    const QHash<QString, QList<AbstractModule *>> &eventModules;
    const QHash<VarStreamInputPort *, size_t> &pendingAtStop;
    const RunStatsBaseline &baseline;
    Uuid runId;
    QString exportDirPath;
    QDateTime attemptStarted; // when we began preparing the run
    long long finishTimestampMsec;
    std::optional<qint64> bytesWritten;
    int cpuCoreCount;
    int cpuPhysicalCoreCount;
};

Engine::Engine(QWidget *parentWidget)
    : QObject(parentWidget),
      d(new Engine::Private)
{
    d->log = getLogger("engine");

    d->gconf = new GlobalConfig(this);
    d->projectMetrics = std::make_unique<ProjectMetrics>();
    d->saveInternal = false;
    d->sysInfo = SysInfo::get();
    d->exportDirIsValid = false;
    d->alwaysOverrideExportDir = false;
    d->active = false;
    d->running = false;
    d->simpleStorageNames = true;
    d->useCollectionMoniker = false;
    d->clockTimeInExportDir = false;
    d->flatExportDirName = false;
    d->exportDirLayout = {
        ExportPathComponent::SubjectId,
        ExportPathComponent::Time,
        ExportPathComponent::ExperimentId,
    };
    d->modLibrary = new ModuleLibrary(d->gconf, this);
    d->parentWidget = parentWidget;
    d->timer = std::make_shared<SyncTimer>();
    d->runIsEphemeral = false;
    d->mainThreadCoreAffinity.clear();
    d->runCount = 0;
    d->runCountPadding = 1;
    d->monitoring->emergencyOOMStop = d->gconf->emergencyOOMStop();

#if defined(LIBUSB_API_VERSION) && (LIBUSB_API_VERSION >= 0x0100010A)
    if (libusb_init_context(&d->usbCtx, nullptr, 0) != 0)
        LOG_CRITICAL(d->log, "Unable to initialize libusb context!");
#else
    if (libusb_init(&d.usbCtx) != 0)
        LOG_CRITICAL(d->log, "Unable to initialize libusb context!");
#endif

    LOG_INFO(d->log, "Application data directory: {}", d->gconf->appDataLocation());

    // allow sending states via Qt queued connections,
    // and also register all other transmittable data types
    // with the meta object system
    registerStreamMetaTypes();

    // for time synchronizers - this metatype can not be registered in the
    // synchronizers, as they may run in arbitrary threads and some may even
    // try to register simultaneously
    qRegisterMetaType<TimeSyncStrategies>();

    // register dispatch callback for USB hotplug events
    d->usbEventsTimer = new QTimer;
    d->usbEventsTimer->setInterval(10);
    d->usbDispatchTimer = new QTimer(this);
    d->usbDispatchTimer->setSingleShot(true);
    connect(d->usbDispatchTimer, &QTimer::timeout, this, &Engine::dispatchUsbHotplugEvent);
    int rc = libusb_hotplug_register_callback(
        d->usbCtx,
        (libusb_hotplug_event)(LIBUSB_HOTPLUG_EVENT_DEVICE_ARRIVED | LIBUSB_HOTPLUG_EVENT_DEVICE_LEFT),
        LIBUSB_HOTPLUG_NO_FLAGS,
        LIBUSB_HOTPLUG_MATCH_ANY,
        LIBUSB_HOTPLUG_MATCH_ANY,
        LIBUSB_HOTPLUG_MATCH_ANY,
        engineUsbHotplugDispatchCB,
        this,
        &d->usbHotplugCBHandle);
    if (rc != LIBUSB_SUCCESS) {
        LOG_WARNING(d->log, "Unable to register USB hotplug callback: Can not notify modules of USB hotplug events.");
        d->usbHotplugCBHandle = -1;
    } else {
        connect(d->usbEventsTimer, &QTimer::timeout, this, [this]() {
            struct timeval tv{0, 0};
            libusb_handle_events_timeout_completed(d->usbCtx, &tv, nullptr);
        });
        d->usbEventsTimer->start();
    }

    d->netCtl = new NetworkController(this, this);
    connect(d->netCtl, &NetworkController::statusMessage, this, &Engine::statusMessage);
    connect(d->netCtl, &NetworkController::errorMessage, this, [this](const QString &msg) {
        onModuleError(msg);
    });
}

Engine::~Engine()
{
    delete d->usbEventsTimer;
    if (d->usbHotplugCBHandle != -1)
        libusb_hotplug_deregister_callback(d->usbCtx, d->usbHotplugCBHandle);

    // delete libusb context
    libusb_exit(d->usbCtx);
}

static int engineUsbHotplugDispatchCB(
    struct libusb_context *ctx,
    struct libusb_device *dev,
    libusb_hotplug_event event,
    void *enginePtr)
{
    Q_UNUSED(ctx)
    Q_UNUSED(dev)

    auto engine = static_cast<Engine *>(enginePtr);
    UsbHotplugEventKind kind = UsbHotplugEventKind::NONE;
    if (event == LIBUSB_HOTPLUG_EVENT_DEVICE_ARRIVED) {
        kind = UsbHotplugEventKind::DEVICE_ARRIVED;
    } else if (event == LIBUSB_HOTPLUG_EVENT_DEVICE_LEFT) {
        kind = UsbHotplugEventKind::DEVICE_LEFT;
    } else {
        LOG_INFO(getEngineLog, "Unhandled USB hotplug event: {}", static_cast<int>(event));
        return 0;
    }

    engine->notifyUsbHotplugEvent(kind);
    return 0;
}

bool Engine::initialize()
{
    if (d->initialized) {
        LOG_CRITICAL(d->log, "Tried to initialize engine twice! This is an error.");
        return true;
    }

    if (d->modLibrary->load()) {
        d->initialized = true;
        return true;
    }

    return false;
}

ModuleLibrary *Engine::library() const
{
    return d->modLibrary;
}

SysInfo *Engine::sysInfo() const
{
    return d->sysInfo;
}

void Engine::setProjectFileName(const QString &fname)
{
    d->projectMetrics->setProjectFile(fname);
}

QString Engine::exportBaseDir() const
{
    return d->exportBaseDir;
}

void Engine::setExportBaseDir(const QString &dataDir)
{
    d->exportBaseDir = dataDir;

    if (dataDir.isEmpty()) {
        d->exportDir.clear();
        d->exportDirIsValid = false;
        d->exportDirIsTempDir = false;
        return;
    }

    d->exportDirIsValid = QDir().exists(d->exportBaseDir);
    d->exportDirIsTempDir = isTemporaryPath(d->exportBaseDir);

    // update the actual export directory location, using the test subject data and the
    // current date
    refreshExportDirPath();
}

bool Engine::exportDirIsTempDir() const
{
    return d->exportDirIsTempDir;
}

bool Engine::exportDirIsValid() const
{
    return d->exportDirIsValid;
}

void Engine::setAlwaysOverrideExportDir(bool alwaysOverride)
{
    d->alwaysOverrideExportDir = alwaysOverride;
}

bool Engine::alwaysOverrideExportDir() const
{
    return d->alwaysOverrideExportDir;
}

TestSubject Engine::testSubject() const
{
    return d->testSubject;
}

void Engine::setTestSubject(const TestSubject &ts)
{
    d->testSubject = ts;
    d->testSubject.id = d->testSubject.id.trimmed();
    refreshExportDirPath();
}

QString Engine::experimentId() const
{
    return d->experimentIdTmpl;
}

void Engine::setExperimentId(const QString &id)
{
    d->experimentIdTmpl = id.trimmed();
    refreshExportDirPath();
}

bool Engine::hasExperimentIdReplaceables() const
{
    return d->experimentIdTmpl.contains("{n}") || d->experimentIdTmpl.contains("{time}");
}

EDLAuthor Engine::experimenter() const
{
    return d->experimenter;
}

void Engine::setExperimenter(const EDLAuthor &person)
{
    d->experimenter = person;
}

bool Engine::simpleStorageNames() const
{
    return d->simpleStorageNames;
}

void Engine::setSimpleStorageNames(bool enabled)
{
    d->simpleStorageNames = enabled;
}

bool Engine::useCollectionMoniker() const
{
    return d->useCollectionMoniker;
}

void Engine::setUseCollectionMoniker(bool enabled)
{
    d->useCollectionMoniker = enabled;
}

bool Engine::clockTimeInExportDir() const
{
    return d->clockTimeInExportDir;
}

void Engine::setClockTimeInExportDir(bool enabled)
{
    bool update = d->clockTimeInExportDir != enabled;
    d->clockTimeInExportDir = enabled;
    if (update)
        refreshExportDirPath();
}

bool Engine::flatExportDir() const
{
    return d->flatExportDirName;
}

void Engine::setFlatExportDir(bool enabled)
{
    bool update = d->flatExportDirName != enabled;
    d->flatExportDirName = enabled;
    if (update)
        refreshExportDirPath();
}

QList<ExportPathComponent> Engine::exportDirLayout() const
{
    return d->exportDirLayout;
}

void Engine::setExportDirLayout(const QList<ExportPathComponent> &layout)
{
    d->exportDirLayout = normalizeExportDirLayout(layout);
    refreshExportDirPath();
}

QString Engine::exportDir() const
{
    return d->exportDir;
}

bool Engine::isRunning() const
{
    return d->running;
}

bool Engine::isActive() const
{
    return d->active;
}

bool Engine::isStopRequested() const
{
    return d->stopRequested;
}

bool Engine::isRunEphemeral() const
{
    return d->runIsEphemeral;
}

bool Engine::hasFailed() const
{
    return d->failed;
}

milliseconds_t Engine::currentRunElapsedTime() const
{
    if (!d->running)
        return milliseconds_t(0);
    return d->timer->timeSinceStartMsec();
}

void Engine::resetSuccessRunsCounter()
{
    d->runCount = 0;
}

int Engine::successRunsCount()
{
    return d->runCount;
}

void Engine::setRunCountExpectedMax(int maxValue)
{
    // configure zero padding for "n" replaceable
    d->runCountPadding = 1;
    if (maxValue >= 10)
        d->runCountPadding = 2;
    if (maxValue >= 100)
        d->runCountPadding = 3;
}

AbstractModule *Engine::createModule(const QString &id, const QString &name)
{
    auto modInfo = d->modLibrary->moduleInfo(id);
    if (modInfo == nullptr)
        return nullptr;

    // Ensure we don't register a module twice that should only exist once
    if (modInfo->singleton()) {
        for (auto &emod : d->presentModules) {
            if (emod->id() == id)
                return nullptr;
        }
    }

    // notify others that we started to create & initialize a module
    emit moduleInitStarted();

    auto mod = modInfo->createModule();
    assert(mod);

    // Ensure the module has exactly the ID we think it should have, and also
    // assign a sequential index to distinguish it.
    mod->setIdentity(modInfo->id(), modInfo->count());

    modInfo->setCount(mod->index() + 1);
    if (name.isEmpty()) {
        if (modInfo->count() > 1)
            mod->setName(QStringLiteral("%1 %2").arg(modInfo->name()).arg(modInfo->count()));
        else
            mod->setName(simplifyStrForModuleName(modInfo->name()));
    } else {
        mod->setName(simplifyStrForModuleName(name));
    }

    d->presentModules.append(mod);
    emit moduleCreated(modInfo.get(), mod);

    // the module has been created and registered, we can
    // safely initialize it now.
    mod->setState(ModuleState::INITIALIZING);
    qApp->processEvents();

    // collect anything the module reports while it initializes, so we can show all details in case it fails
    QStringList initErrors;
    const auto initErrorConn = connect(mod, &AbstractModule::error, this, [&initErrors](const QString &message) {
        initErrors.append(message);
    });
    const auto initResult = mod->initialize();
    disconnect(initErrorConn);

    if (!initResult.has_value()) {
        if (!initResult.error().isEmpty() && !initErrors.contains(initResult.error()))
            initErrors.prepend(initResult.error());
        reportCriticalError(
            d->parentWidget,
            QStringLiteral("Module initialization failed"),
            QStringLiteral("Failed to initialize module '%1', it can not be added. %2")
                .arg(mod->id(), initErrors.join(QStringLiteral(" "))));
        removeModule(mod);
        emit moduleInitDone();
        return nullptr;
    }
    // Ensure modules are marked as initialized at this point, to make the initialize() guards
    // work. This call is inert if the module has already set it by itself.
    mod->setInitialized();

    // now listen to errors emitted by this module
    connect(mod, &AbstractModule::error, this, &Engine::onModuleError);

    // connect synchronizer details callbacks
    connect(
        mod,
        &AbstractModule::synchronizerDetailsChanged,
        this,
        &Engine::onSynchronizerDetailsChanged,
        Qt::QueuedConnection);
    connect(
        mod,
        &AbstractModule::synchronizerOffsetChanged,
        this,
        &Engine::onSynchronizerOffsetChanged,
        Qt::QueuedConnection);

    mod->setState(ModuleState::IDLE);

    // module initialization is done
    emit moduleInitDone();
    return mod;
}

bool Engine::removeModule(AbstractModule *mod)
{
    auto id = mod->id();
    if (d->presentModules.removeOne(mod)) {
        // Update module info
        auto modInfo = d->modLibrary->moduleInfo(id);
        modInfo->setCount(modInfo->count() - 1);

        emit modulePreRemove(mod);
        delete mod;
        return true;
    }

    return false;
}

void Engine::removeAllModules()
{
    if (d->running)
        stop();
    if (d->active) {
        LOG_INFO(d->log, "Requested to remove all modules, but engine is still active. Waiting for it to shut down.");
        for (int i = 0; i < 800; ++i) {
            if (!d->active)
                break;
            QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents);
            QThread::msleep(50);
        };
        if (d->active) {
            LOG_CRITICAL(
                d->log,
                "Requested to remove all modules on an active engine that did not manage to shut down in time. This "
                "must not happen.");
            d->log->flush_log();
            assert(0);
        }
    }

    // removeModule() modifies the list, so we iterate over a copy
    const auto modules = d->presentModules;
    for (auto mod : modules)
        removeModule(mod);
}

QList<AbstractModule *> Engine::presentModules() const
{
    return d->presentModules;
}

AbstractModule *Engine::moduleByName(const QString &name) const
{
    // FIXME: In case we grow projects with huge module counts, we
    // will actually want a QHash index of modules here, so speed up
    // this function (which may otherwise slow down project loading times)
    for (const auto &mod : d->presentModules) {
        if (mod->name() == name)
            return mod;
    }
    return nullptr;
}

QString Engine::lastRunExportDir() const
{
    return d->lastRunExportDir;
}

QString Engine::readRunComment(const QString &runExportDir) const
{
    if (runExportDir.isEmpty())
        return d->nextRunComment;

    QString parseError;
    auto attrs = parseTomlFile(QStringLiteral("%1/attributes.toml").arg(runExportDir), parseError);
    if (!parseError.isEmpty()) {
        reportCriticalError(
            d->parentWidget,
            QStringLiteral("Can not read comment"),
            QStringLiteral("Unable to parse EDL metadata in %1:\n%2").arg(runExportDir, parseError));
        return nullptr;
    }

    return attrs["user_comment"].toString();
}

void Engine::setRunComment(const QString &comment, const QString &runExportDir)
{
    if (runExportDir.isEmpty()) {
        d->nextRunComment = comment;
        return;
    }

    QString parseError;
    const auto attrsFname = QStringLiteral("%1/attributes.toml").arg(runExportDir);
    auto attrs = parseTomlFile(attrsFname, parseError);
    if (!parseError.isEmpty()) {
        reportCriticalError(
            d->parentWidget,
            QStringLiteral("Can not save comment"),
            QStringLiteral("Unable to parse EDL metadata in %1:\n%2").arg(runExportDir, parseError));
        return;
    }

    attrs["user_comment"] = comment;

    auto document = qVariantHashToTomlTable(attrs);
    std::ofstream file;
    file.open(attrsFname.toStdString());
    file << document << "\n";
    file.close();
}

NetworkController *Engine::netController() const
{
    return d->netCtl;
}

symaster_timepoint Engine::runStartTime() const
{
    if (d->timer)
        return d->timer->startTime();
    return symaster_timepoint{};
}

void Engine::addNextRunExtraAttrMetadata(const MetaStringMap &attrs)
{
    for (const auto &[k, v] : attrs)
        d->extraRunAttrs.insert(k, v);
}

bool Engine::saveInternalDiagnostics() const
{
    return d->saveInternal;
}

void Engine::setSaveInternalDiagnostics(bool save)
{
    d->saveInternal = save;
}

int Engine::obtainSleepShutdownIdleInhibitor()
{
    QDBusInterface iface(
        QStringLiteral("org.freedesktop.login1"),
        QStringLiteral("/org/freedesktop/login1"),
        QStringLiteral("org.freedesktop.login1.Manager"),
        QDBusConnection::systemBus());
    if (!iface.isValid()) {
        LOG_INFO(d->log, "Unable to connect to logind DBus interface");
        return -1;
    }

    QDBusReply<QDBusUnixFileDescriptor> reply;
    reply = iface.call(
        QStringLiteral("Inhibit"),
        QStringLiteral("sleep:shutdown:idle"),
        QCoreApplication::applicationName(),
        QStringLiteral("Experiment run in progress"),
        QStringLiteral("block"));
    if (!reply.isValid()) {
        LOG_INFO(d->log, "Unable to request sleep/shutdown/idle inhibitor from logind.");
        return -1;
    }

    return ::dup(reply.value().fileDescriptor());
}

bool Engine::makeDirectory(const QString &dir)
{
    if (!QDir().mkpath(dir)) {
        const auto message = QStringLiteral("Unable to create directory '%1'.").arg(dir);
        reportCriticalError(d->parentWidget, QStringLiteral("Error"), message);
        emitStatusMessage("OS error.");
        return false;
    }

    return true;
}

void Engine::makeFinalExperimentId()
{
    // replace substitution variables (create copy of template string first!)
    d->experimentIdFinal = QString(d->experimentIdTmpl)
                               .replace(
                                   "{n}",
                                   QStringLiteral("%1").arg(
                                       d->runCount + 1,
                                       d->runCountPadding > 1 ? d->runCountPadding : 1,
                                       10,
                                       QLatin1Char('0')))
                               .replace("{time}", QTime::currentTime().toString("hhmmss"));
}

void Engine::refreshExportDirPath()
{
    auto time = QDateTime::currentDateTime();
    auto currentDate = time.date().toString("yyyy-MM-dd");
    if (d->clockTimeInExportDir)
        currentDate = QStringLiteral("%1T%2").arg(currentDate, time.toString("hhmm"));
    makeFinalExperimentId();

    const auto result = arrangeExportDirName(
        d->exportDirLayout,
        d->testSubject.id,
        currentDate,
        d->experimentIdFinal,
        d->flatExportDirName);
    d->exportDir = QDir::cleanPath(QStringLiteral("%1/%2").arg(d->exportBaseDir, result.dirName));
    d->exportName = result.flatId;
}

void Engine::emitStatusMessage(const QString &message)
{
    LOG_INFO(d->log, "{}", message);
    emit statusMessage(message);
}

/**
 * @brief Core topological sort (Kahn's algorithm) shared by start and stop ordering.
 *
 * @param mods               Closed set of modules to order.
 * @param categoryPriorityFn Returns a numeric priority used only when all remaining
 *                           modules form a cycle. Lower value = placed earlier.
 *                           In the acyclic parts of the graph the standard topological
 *                           order (source-first, sink-last) is always used instead.
 * @param context            Label used in the cycle-resolution debug log ("start" / "stop").
 */
static QList<AbstractModule *> computeModuleOrder(
    const QList<AbstractModule *> &mods,
    const std::function<int(const AbstractModule *)> &categoryPriorityFn,
    const char *context)
{
    const auto modCount = mods.size();

    QList<AbstractModule *> result;
    result.reserve(modCount);

    if (modCount == 0)
        return result;

    // Build directed edges upstream->downstream, deduplicating parallel edges
    // (a module may have several input ports all fed by the same upstream).
    QHash<AbstractModule *, QSet<AbstractModule *>> downstreams;
    QHash<AbstractModule *, int> remainingInDeg;
    downstreams.reserve(modCount);
    remainingInDeg.reserve(modCount);
    for (auto mod : mods) {
        downstreams.insert(mod, {});
        remainingInDeg.insert(mod, 0);
    }

    for (auto mod : mods) {
        QSet<AbstractModule *> seenUpstream;
        for (const auto &iport : mod->inPorts()) {
            if (!iport->hasSubscription())
                continue;
            auto up = iport->outPort()->owner();
            // Skip self-loops and modules outside the active set.
            if (up == mod || !downstreams.contains(up))
                continue;
            // Count each unique upstream module only once per downstream module.
            if (seenUpstream.contains(up))
                continue;
            seenUpstream.insert(up);
            downstreams[up].insert(mod);
            remainingInDeg[mod]++;
        }
    }

    // Seed the ready queue with source modules (in-degree 0), in original list order.
    QList<AbstractModule *> queue;
    for (auto mod : mods) {
        if (remainingInDeg[mod] == 0)
            queue.append(mod);
    }

    QSet<AbstractModule *> placed;
    placed.reserve(modCount);

    while (result.size() < modCount) {
        if (queue.isEmpty()) {
            // All remaining modules are in cycle(s).
            // We break each cycle greedily by selecting the not-yet-placed module that
            // is most "source-like":
            //   1. Fewest remaining unresolved upstream edges (closest to a source).
            //   2. Category priority function.
            //   3. Most outgoing edges (unblocks the most successors).
            //   4. Alphabetical module name (for fully deterministic output).
            AbstractModule *best = nullptr;
            int bestIn = INT_MAX;
            int bestCatPri = INT_MAX;
            int bestOut = -1;
            for (auto mod : mods) {
                if (placed.contains(mod))
                    continue;
                const int inDeg = remainingInDeg[mod];
                const int catPri = categoryPriorityFn(mod);
                const int outDeg = static_cast<int>(downstreams[mod].size());
                if (!best || inDeg < bestIn || (inDeg == bestIn && catPri < bestCatPri)
                    || (inDeg == bestIn && catPri == bestCatPri && outDeg > bestOut)
                    || (inDeg == bestIn && catPri == bestCatPri && outDeg == bestOut && mod->name() < best->name())) {
                    best = mod;
                    bestIn = inDeg;
                    bestCatPri = catPri;
                    bestOut = outDeg;
                }
            }
            LOG_INFO(
                getEngineLog,
                "Resolving module graph cycle for {}-order by placing module '{}' first (remaining unresolved upstream "
                "edges: {}, category priority: {})",
                context,
                best->name(),
                bestIn,
                bestCatPri);
            queue.append(best);
        }

        auto mod = queue.takeFirst();
        // Guard: a module may be queued as a normal zero-in-degree candidate and
        // again as a cycle-breaker - place it only once.
        if (placed.contains(mod))
            continue;

        result.append(mod);
        placed.insert(mod);

        // Enqueue newly-unblocked downstreams in original list order.
        for (auto down : mods) {
            if (placed.contains(down) || !downstreams[mod].contains(down))
                continue;
            if (--remainingInDeg[down] == 0)
                queue.append(down);
        }
    }

    if (result.size() != modCount) {
        auto log = getEngineLog;
        LOG_CRITICAL(log, "Invalid count of ordered modules: {} != {}", result.size(), modCount);
        log->flush_log();
    }
    assert(result.size() == modCount);

    return result;
}

/**
 * @brief Compute both the start order and stop order for all active modules.
 *
 * Both lists are derived from the same topological sort (Kahn's algorithm) so
 * that in the acyclic parts of the graph sources always come first and sinks
 * last. Cycle-breaking uses different category priorities for start vs. stop:
 *
 *   Start: DEVICES > GENERATORS > others > SCRIPTING
 *          Hardware is ready before scripting modules begin to interact with it.
 *
 *   Stop:  SCRIPTING > others > GENERATORS > DEVICES
 *          Scripts stop issuing commands before the hardware they talk to shuts
 *          down; sources stop before sinks so recorders can drain their buffers.
 *
 * Inactive modules not considered for this run are collected as "inactive".
 */
Engine::ModuleRunOrder Engine::createModuleRunOrder() const
{
    auto categoryStartPriority = [this](const AbstractModule *mod) -> int {
        const auto info = d->modLibrary->moduleInfo(mod->id());
        if (!info)
            return 3;
        const auto cats = info->categories();
        if (cats.testFlag(ModuleCategory::DEVICES))
            return 1;
        if (cats.testFlag(ModuleCategory::GENERATORS))
            return 2;
        if (cats.testFlag(ModuleCategory::SCRIPTING))
            return 4;
        return 3;
    };

    // Stop priorities are the exact inverse of start priorities.
    auto categoryStopPriority = [this](const AbstractModule *mod) -> int {
        const auto info = d->modLibrary->moduleInfo(mod->id());
        if (!info)
            return 2;
        const auto cats = info->categories();
        if (cats.testFlag(ModuleCategory::SCRIPTING))
            return 1;
        if (cats.testFlag(ModuleCategory::GENERATORS))
            return 3;
        if (cats.testFlag(ModuleCategory::DEVICES))
            return 4;
        return 2;
    };

    ModuleRunOrder order;
    QList<AbstractModule *> activeMods;
    for (auto &mod : d->presentModules) {
        if (mod->modifiers().testFlag(ModuleModifier::ENABLED))
            activeMods.append(mod);
        else
            order.inactive.append(mod);
    }

    order.start = computeModuleOrder(activeMods, categoryStartPriority, "start");
    order.stop = computeModuleOrder(activeMods, categoryStopPriority, "stop");

    QStringList startNames;
    startNames.reserve(order.start.size());
    for (auto mod : order.start)
        startNames.append(mod->name());
    LOG_INFO(d->log, "Module start order: {}", startNames.join(QStringLiteral(" ⇢ ")));

    QStringList stopNames;
    stopNames.reserve(order.stop.size());
    for (auto mod : order.stop)
        stopNames.append(mod->name());
    LOG_INFO(d->log, "Module stop order:  {}", stopNames.join(QStringLiteral(" ⇢ ")));

    return order;
}

void Engine::notifyUsbHotplugEvent(UsbHotplugEventKind kind)
{
    if (kind == UsbHotplugEventKind::NONE)
        return;

    if (kind == UsbHotplugEventKind::DEVICE_ARRIVED || kind == UsbHotplugEventKind::DEVICES_CHANGE)
        d->usbArrivedPending = true;
    if (kind == UsbHotplugEventKind::DEVICE_LEFT || kind == UsbHotplugEventKind::DEVICES_CHANGE)
        d->usbLeftPending = true;
    if (d->usbPendingCount == 0)
        d->usbPendingSince.start();
    d->usbPendingCount++;

    // restart the settle time with every new event, but do not exceed the maximum delay
    const auto remainingMsec = std::max<qint64>(0, USB_HOTPLUG_MAX_DELAY_MSEC - d->usbPendingSince.elapsed());
    d->usbDispatchTimer->start(static_cast<int>(std::min<qint64>(USB_HOTPLUG_SETTLE_MSEC, remainingMsec)));
}

void Engine::dispatchUsbHotplugEvent()
{
    if (d->usbPendingCount == 0)
        return;
    if (d->active || d->running) {
        // we must not notify modules while running, the events are dispatched after the run
        return;
    }

    UsbHotplugEventKind kind;
    if (d->usbArrivedPending && d->usbLeftPending)
        kind = UsbHotplugEventKind::DEVICES_CHANGE;
    else if (d->usbArrivedPending)
        kind = UsbHotplugEventKind::DEVICE_ARRIVED;
    else
        kind = UsbHotplugEventKind::DEVICE_LEFT;

    LOG_DEBUG(
        d->log,
        "Notifying modules of USB hotplug event: {} (merged {} event(s) within {} msec)",
        kind == UsbHotplugEventKind::DEVICES_CHANGE   ? "devices changed"
        : kind == UsbHotplugEventKind::DEVICE_ARRIVED ? "device arrived"
                                                      : "device left",
        d->usbPendingCount,
        d->usbPendingSince.elapsed());
    d->usbPendingCount = 0;
    d->usbArrivedPending = false;
    d->usbLeftPending = false;

    // Notify modules via a queued invocation so this timer callback returns before
    // any module runs its handler. Without this deferral, a module could open a modal
    // dialog (e.g. QMessageBox) from within the callback, which creates a nested event
    // loop and can crash GLX context creation.
    for (auto mod : d->presentModules) {
        QMetaObject::invokeMethod(
            mod,
            [mod, kind] {
                mod->usbHotplugEvent(kind);
            },
            Qt::QueuedConnection);
    }
}

bool Engine::run(const Uuid &recordIdOverride)
{
    if (d->running)
        return false;

    d->failed = true;          // if we exit before this is reset, initialization has failed
    d->runIsEphemeral = false; // not a volatile run

    if (d->presentModules.isEmpty()) {
        reportWarning(
            d->parentWidget,
            QStringLiteral("Configuration error"),
            QStringLiteral(
                "You did not add a single module to be run.\nPlease add a module to the board to continue."));
        return false;
    }

    if (!exportDirIsValid() || d->exportBaseDir.isEmpty() || d->exportDir.isEmpty()) {
        reportCriticalError(
            d->parentWidget,
            QStringLiteral("Configuration error"),
            QStringLiteral("Data export directory was not properly set. Can not continue."));
        return false;
    }

    // persistent data recording can be initialized!
    LOG_INFO(d->log, "Initializing new persistent recording run");

    // test for available disk space and readyness of device
    const auto disk = diskSpaceInfo(d->exportBaseDir);
    if (disk.valid) {
        const qint64 available = disk.bytesAvailable;
        LOG_INFO(d->log, "{} MB available in data export location", available / 1000 / 1000);

        // We have no idea how long the run will take, so this is a rough guess at best: We require
        // at least the configured minimum, or - if we have seen this project run before - enough
        // space for the largest of its recent runs plus some headroom.
        const qint64 minFreeBytes = d->gconf->minFreeDiskSpaceBytes();
        qint64 requiredBytes = minFreeBytes;
        const qint64 historyMaxBytes = d->projectMetrics->maxRunBytes();
        const double historyRateBps = d->projectMetrics->lastRunWriteRateBps();
        if (historyMaxBytes > 0)
            requiredBytes = std::max(requiredBytes, static_cast<qint64>(historyMaxBytes * 1.5));

        if (available < requiredBytes) {
            QString details;
            if (historyMaxBytes > 0) {
                details = QStringLiteral("The largest recent run of this project produced %1 of data")
                              .arg(formatByteSize(historyMaxBytes));
                if (historyRateBps > 0)
                    details += QStringLiteral(
                                   ", and at the write rate of the previous run (%1/s) the free space would last %2")
                                   .arg(
                                       formatByteSize(qRound64(historyRateBps)),
                                       formatApproxDuration(available / historyRateBps));
                details += QStringLiteral(".");
            } else {
                details = QStringLiteral("This is less than the configured minimum of %1.")
                              .arg(formatByteSize(minFreeBytes));
            }

            const bool continueAnyway = askYesNoQuestion(
                d->parentWidget,
                QStringLiteral("Disk is almost full - Continue anyway?"),
                QStringLiteral(
                    "The disk '%1' is located on has only %2 of space available. %3\n\n"
                    "If this run generates more data than we have space for, it will fail (possibly "
                    "corrupting data). Continue anyway?")
                    .arg(d->exportBaseDir, formatByteSize(available), details));
            if (!continueAnyway)
                return false;
        }
    } else {
        reportCriticalError(
            d->parentWidget,
            QStringLiteral("Disk not ready"),
            QStringLiteral(
                "The disk device at '%1' is either invalid (not mounted) or not ready for operation. Can not continue.")
                .arg(d->exportBaseDir));
        return false;
    }

    // update paths and IDs
    makeFinalExperimentId();
    refreshExportDirPath();

    // safeguard against accidental data removals
    QDir deDir(d->exportDir);
    if (deDir.exists()) {
        // A recording that was never finished (because we crashed during the run) is marked as such
        // in its manifest. Its data can usually be recovered, so we want to be extra clear about what
        // is going to happen to it.
        QString parseError;
        const auto oldManifest = parseTomlFile(QStringLiteral("%1/manifest.toml").arg(d->exportDir), parseError);
        const bool oldRunIncomplete = parseError.isEmpty()
                                      && oldManifest.value(QStringLiteral("state")).toString()
                                             == QStringLiteral("recording");

        if (!d->alwaysOverrideExportDir) {
            bool deleteData;
            if (oldRunIncomplete)
                deleteData = askYesNoQuestion(
                    d->parentWidget,
                    QStringLiteral("Unfinished recording found - Delete it?"),
                    QStringLiteral(
                        "<html>The directory '%1' contains a recording that was never finished, most likely because "
                        "Syntalos crashed during the run. Its data can usually still be recovered.<br/>"
                        "If you continue, <b>this data will be deleted for good</b>.<br/>"
                        "Continue and delete the unfinished recording?")
                        .arg(d->exportDir));
            else
                deleteData = askYesNoQuestion(
                    d->parentWidget,
                    QStringLiteral("Existing data found - Continue anyway?"),
                    QStringLiteral(
                        "<html>The directory '%1' already contains data (likely from a previous run of this "
                        "experiment).<br/>"
                        "If you continue, <b>the existing data will be deleted</b>. Continue and delete existing data?")
                        .arg(d->exportDir));
            if (!deleteData)
                return false;
        } else {
            LOG_WARNING(
                d->log,
                "Overriding existing export directory \"{}\" without asking, because 'always override' setting is "
                "enabled.{}",
                d->exportDir,
                oldRunIncomplete ? " The directory contained a recording that was never finished." : "");
        }

        emitStatusMessage(QStringLiteral("Removing data from an old run..."));
        deDir.removeRecursively();
    }

    // perform the actual run, now that all error checking is done
    return runInternal(d->exportDir, recordIdOverride);
}

bool Engine::runEphemeral()
{
    if (d->running)
        return false;

    d->failed = true; // if we exit before this is reset, initialization has failed
    if (d->presentModules.isEmpty()) {
        reportWarning(
            d->parentWidget,
            QStringLiteral("Configuration error"),
            QStringLiteral(
                "You did not add a single module to be run.\nPlease add a module to the board to continue."));
        return false;
    }

    QTemporaryDir tempDir(QStringLiteral("%1/syntalos-tmprun-XXXXXX").arg(tempDirLargeRoot()));
    LOG_INFO(d->log, "Storing temporary data in: {}", tempDir.path());
    if (!tempDir.isValid()) {
        reportWarning(
            d->parentWidget,
            QStringLiteral("Unable to run"),
            QStringLiteral("Unable to perform ephemeral run: Temporary data storage could not be created. %s")
                .arg(tempDir.errorString()));
        return false;
    }

    LOG_INFO(d->log, "Initializing new ephemeral recording run");

    auto tempExportDir = tempDir.filePath("edl");

    // mark run as volatile
    d->runIsEphemeral = true;

    // update paths and IDs
    makeFinalExperimentId();
    refreshExportDirPath();

    // perform the actual run, in a temporary directory
    auto ret = runInternal(tempExportDir);

    LOG_INFO(d->log, "Removing temporary storage directory");
    if (!tempDir.remove())
        LOG_INFO(d->log, "Unable to remove temporary directory: %s", qPrintable(tempDir.errorString()));

    if (ret)
        LOG_INFO(d->log, "Ephemeral run completed (result: success)");
    else
        LOG_INFO(d->log, "Ephemeral run completed (result: failure)");
    return ret;
}

QHash<AbstractModule *, std::vector<uint>> Engine::setupCoreAffinityConfig(
    const QList<AbstractModule *> &threadedModules)
{
    // prepare pinning threads to CPU cores
    QHash<AbstractModule *, std::vector<uint>> modCPUMap;
    d->mainThreadCoreAffinity.clear();

    auto availableCores = get_online_cores_count() - 1; // all cores minus the one our main thread is running on

    // give modules which explicitly want to be tied to a CPU core their CPU affinity
    // setting, independent of whether the "explicitCoreAffinities" use setting is set
    for (auto &mod : threadedModules) {
        if (!mod->features().testFlag(ModuleFeature::REQUEST_CPU_AFFINITY))
            continue;
        if (availableCores > 0) {
            modCPUMap[mod] = std::vector<uint>{(uint)availableCores};
            availableCores--;
        } else
            break;
    }

    // we are done here if the "explicit core affinities" setting wasn't set by the user
    if (!d->gconf->explicitCoreAffinities())
        return modCPUMap;

    // tie main thread to first CPU by default
    d->mainThreadCoreAffinity.push_back(0);

    // we try to give each thread to a dedicated core, to (ideally) prevent
    // the scheduler from moving them around between CPUs too much once they go idle

    // all modules which explicitly requested an own core already got one, so
    // now give a CPU core to all other modules, unless they explicitly don't
    // want that and override the user's selection
    for (auto &mod : threadedModules) {
        if (mod->features().testFlag(ModuleFeature::PROHIBIT_CPU_AFFINITY))
            continue;
        if (availableCores > 0) {
            modCPUMap[mod] = std::vector<uint>{(uint)availableCores};
            availableCores--;
        } else
            break;
    }

    // give the remaining cores to other modules
    std::vector<uint> remainingCores;
    for (uint i = availableCores; i > 0; i--)
        remainingCores.push_back(i);

    if (!remainingCores.empty()) {
        // give remaining cores to main thread
        // NOTE: A lot of threads & tasks will still fork off the main thread,
        // so this is well-invested
        remainingCores.push_back(0);
        d->mainThreadCoreAffinity = remainingCores;
    }

    return modCPUMap;
}

void Engine::onDiskspaceMonitorEvent()
{
    const auto disk = diskSpaceInfo(d->monitoring->exportDirPath);
    if (!disk.valid) {
        LOG_WARNING(d->log, "Could not determine remaining free disk space for '{}'", d->monitoring->exportDirPath);
        return;
    }
    const auto available = disk.bytesAvailable;

    // Estimate how fast the disk is filling up. We look at the change in free space rather than
    // at what our own modules write, so anything else using the disk (like a still-running
    // deferred video encoder) is accounted for as well.
    auto &mon = *d->monitoring;
    mon.diskTrend.addSample(available);

    const qint64 minFreeBytes = d->gconf->minFreeDiskSpaceBytes();
    const double warnSeconds = d->gconf->diskSpaceWarnMinutes() * 60.0;
    const bool rateKnown = mon.diskTrend.hasRate();
    const double secondsLeft = mon.diskTrend.secondsUntilDepleted();

    const bool spaceLow = (available < minFreeBytes) || (rateKnown && secondsLeft < warnSeconds);
    if (spaceLow) {
        QString message;
        if (rateKnown)
            message = QStringLiteral("Disk space will last only %1 at the current write rate (%2/s). %3 remaining.")
                          .arg(
                              formatApproxDuration(secondsLeft),
                              formatByteSize(qRound64(mon.diskTrend.consumptionRate())),
                              formatByteSize(available));
        else
            message = QStringLiteral("Disk space is very low. Only %1 remaining.").arg(formatByteSize(available));
        Q_EMIT resourceWarningUpdate(StorageSpace, false, message);
        mon.diskSpaceWarningEmitted = true;
    } else if (mon.diskSpaceWarningEmitted) {
        QString message = QStringLiteral("%1 of disk space remaining").arg(formatByteSize(available));
        if (rateKnown)
            message += QStringLiteral(" (%1 at the current write rate)").arg(formatApproxDuration(secondsLeft));
        message += QStringLiteral(".");
        Q_EMIT resourceWarningUpdate(StorageSpace, true, message);
        mon.diskSpaceWarningEmitted = false;
    }

    // poll faster once the disk is getting full, so the estimate keeps up with what is happening
    const bool concerning = spaceLow || (rateKnown && secondsLeft < 2 * warnSeconds);
    if (concerning != mon.diskFastPolling) {
        mon.diskFastPolling = concerning;
        mon.diskSpaceCheckTimer.setInterval(concerning ? DISK_CHECK_INTERVAL_FAST_MSEC : DISK_CHECK_INTERVAL_MSEC);
    }
}

void Engine::onMemoryMonitorEvent()
{
    auto &mon = *d->monitoring;
    const auto memInfo = readMemInfo();
    const auto pressure = readMemPressure();
    if (memInfo.memTotalKiB <= 0)
        return;

    const qint64 totalBytes = memInfo.memTotalKiB * 1024LL;
    const qint64 availableBytes = memInfo.memAvailableKiB * 1024LL;
    mon.memTrend.addSample(availableBytes);

    // Thresholds relative to the total memory do not scale well between small and very large
    // machines, so we combine them with absolute limits.
    constexpr qint64 MiB = 1024LL * 1024LL;
    const qint64 warnBytes = std::max(totalBytes / 20, 1024 * MiB);    // 5%
    const qint64 criticalBytes = std::max(totalBytes / 50, 512 * MiB); // 2%
    const qint64 floorBytes = std::max(totalBytes / 100, 256 * MiB);   // 1%

    // Project the consumption trend: if we will run out of memory within the next few seconds,
    // emergency-stop now to save the data we have.
    constexpr double emergencySeconds = 15.0;
    const double secondsLeft = mon.memTrend.secondsUntilDepleted();
    const bool trendCritical = mon.memTrend.hasRate() && secondsLeft >= 0 && secondsLeft < emergencySeconds;

    // sustained stalls on memory mean the system is thrashing, regardless of what MemAvailable says
    const bool stalling = pressure.available && (pressure.someAvg10 >= 20.0 || pressure.fullAvg10 >= 10.0);

    const bool memoryLow = availableBytes < warnBytes;
    const bool memoryCritical = availableBytes < floorBytes || (availableBytes < criticalBytes && trendCritical);

    QString details = QStringLiteral("%1 (%2%) of system memory remaining")
                          .arg(formatByteSize(availableBytes))
                          .arg(memInfo.memAvailablePercent, 0, 'f', 1);
    if (mon.memTrend.hasRate() && secondsLeft > 0)
        details += QStringLiteral(", exhausted in about %1 at the current rate").arg(formatApproxDuration(secondsLeft));
    details += QStringLiteral(".");
    if (memInfo.swapTotalKiB > 0)
        details += QStringLiteral(" Swap: %1 of %2 in use.")
                       .arg(
                           formatByteSize((memInfo.swapTotalKiB - memInfo.swapFreeKiB) * 1024LL),
                           formatByteSize(memInfo.swapTotalKiB * 1024LL));

    if (memoryCritical && mon.emergencyOOMStop) {
        LOG_WARNING(
            d->log,
            "Only {} MiB of system memory available and shrinking rapidly,\ncommencing emergency stop.",
            memInfo.memAvailableMiB);
        onModuleError(
            QStringLiteral(
                "Emergency stop: We are low on system memory, and it is continuing to shrink rapidly.\n"
                "To prevent Syntalos from being killed by the system and losing data, this run has been stopped.\n"
                "Please check your module setup to ensure modules are able to process incoming data fast enough.\n"
                "Slow connections are currently highlighted in red. Depending on the setup complexity, upgrading the "
                "system may also be a viable solution.\n\n")
            + details);
        d->runFailedReason = QStringLiteral("engine: Emergency stop due to low system memory.");
    } else if (memoryLow || stalling) {
        QString message;
        if (stalling)
            message = QStringLiteral(
                          "The system is under memory pressure: tasks stall waiting for memory %1% of the "
                          "time. ")
                          .arg(pressure.someAvg10, 0, 'f', 0);
        else
            message = QStringLiteral("System memory is low. ");
        Q_EMIT resourceWarningUpdate(Memory, false, message + details);
        mon.memoryWarningEmitted = true;
    } else if (mon.memoryWarningEmitted) {
        Q_EMIT resourceWarningUpdate(Memory, true, details);
        mon.memoryWarningEmitted = false;
    }

    // poll faster while things look concerning, to give the emergency stop a chance to react in time
    const bool concerning = memoryLow || stalling
                            || (mon.memTrend.hasRate() && secondsLeft >= 0 && secondsLeft < 120.0);
    if (concerning != mon.memFastPolling) {
        mon.memFastPolling = concerning;
        mon.memCheckTimer.setInterval(concerning ? MEM_CHECK_INTERVAL_FAST_MSEC : MEM_CHECK_INTERVAL_MSEC);
    }
}

size_t Engine::guessStreamItemSizeBytes(VariantStreamSubscription *sub)
{
    // prefer the slightly more accurate size of an item sampled from the stream
    const ssize_t sampledItemBytes = sub->approxItemMemSize();
    if (sampledItemBytes > 0)
        return static_cast<size_t>(sampledItemBytes);

    // otherwise fall back to a coarse guess
    switch (sub->dataTypeId()) {
    case BaseDataType::SignalBlockI16:
    case BaseDataType::SignalBlockU16:
    case BaseDataType::SignalBlockI32:
    case BaseDataType::SignalBlockF32:
        return 64 * 1024;
    default:
        return 32; // LineReading/ControlCommand/LineCommand
    }
}

void Engine::onBufferMonitorEvent()
{
    // cheap peak tracking on every tick
    for (auto &msd : d->monitoring->monitoredSubscriptions)
        msd.peakPendingCount = std::max(msd.peakPendingCount, msd.sub->approxPendingCount());

    // the (more involved) heat evaluation only runs every few ticks
    if (++d->monitoring->subBufferTick % SUBBUF_HEAT_EVAL_EVERY_N_SAMPLES != 0)
        return;

    bool issueFound = false;
    bool subBufferWarningEmitted = d->monitoring->subBufferWarningEmitted;

    // memory-pressure thresholds (estimated queued bytes for a single connection)
    constexpr size_t kLowBytes = 48ull * 1024 * 1024;
    constexpr size_t kMedBytes = 192ull * 1024 * 1024;
    constexpr size_t kHighBytes = 512ull * 1024 * 1024;
    // size-agnostic count backstop: a very long queue is a latency problem even
    // when the individual items are tiny
    constexpr size_t kCountLow = 500;     // -> at least LOW
    constexpr size_t kCountHigh = 1500;   // -> at least MEDIUM
    constexpr size_t kTrendMinCount = 50; // ignore trend on trivial backlogs

    for (auto &msd : d->monitoring->monitoredSubscriptions) {
        const auto approxPending = msd.sub->approxPendingCount();
        if (approxPending == 0) {
            // check if there is anything to do
            if (msd.heat == ConnectionHeatLevel::NONE)
                continue;
        } else {
            // only guess the size if we have some items pending and don't know it already
            if (msd.estBytesPerItem == 0)
                msd.estBytesPerItem = guessStreamItemSizeBytes(msd.sub);
        }
        const auto approxBytes = approxPending * msd.estBytesPerItem;

        // 1. go by estimated memory footprint of the backlog
        ConnectionHeatLevel heat = ConnectionHeatLevel::NONE;
        if (approxBytes >= kHighBytes)
            heat = ConnectionHeatLevel::HIGH;
        else if (approxBytes >= kMedBytes)
            heat = ConnectionHeatLevel::MEDIUM;
        else if (approxBytes >= kLowBytes)
            heat = ConnectionHeatLevel::LOW;

        // 2. backstop: a huge item count regardless of per-item size (the
        //    consumer is clearly falling far behind)
        if (approxPending >= kCountHigh)
            heat = std::max(heat, ConnectionHeatLevel::MEDIUM);
        else if (approxPending >= kCountLow)
            heat = std::max(heat, ConnectionHeatLevel::LOW);

        // 3. trend: a clearly growing backlog escalates one level.
        //    A steady or falling backlog keeps the memory-derived level, since a
        //    falling-but-still-huge queue is still a concern.
        if (approxPending >= kTrendMinCount && heat != ConnectionHeatLevel::HIGH) {
            const size_t growthThreshold = msd.prevPendingCount + std::max<size_t>(20, msd.prevPendingCount / 5);
            if (approxPending > growthThreshold)
                heat = static_cast<ConnectionHeatLevel>(static_cast<int>(heat) + 1);
        }
        msd.prevPendingCount = approxPending;
        msd.maxHeat = std::max(msd.maxHeat, heat);

        // 4. emit only on level change
        if (heat != msd.heat) {
            msd.heat = heat;
            Q_EMIT connectionHeatChangedAtPort(msd.port, heat);
            LOG_INFO(
                d->log,
                "Connection heat changed to \"{}\" for {}:{}[◁{}] (items: {}, ~{:.2f} MiB)",
                connectionHeatToHumanString(heat),
                msd.port->owner()->name(),
                msd.port->title(),
                msd.port->dataTypeName(),
                approxPending,
                (double)approxBytes / (1024 * 1024));
        }

        if (heat > ConnectionHeatLevel::LOW) {
            issueFound = true;
            if (!subBufferWarningEmitted) {
                Q_EMIT resourceWarningUpdate(
                    StreamBuffers,
                    false,
                    QStringLiteral("A module is overwhelmed with its input and not fast enough."));
                subBufferWarningEmitted = true;
            }
        }
    }

    if (!issueFound && subBufferWarningEmitted) {
        Q_EMIT resourceWarningUpdate(
            StreamBuffers,
            true,
            QStringLiteral("All modules appear to be running fast enough."));
        subBufferWarningEmitted = false;
    }

    d->monitoring->subBufferWarningEmitted = subBufferWarningEmitted;
}

void Engine::startResourceMonitoring(QList<AbstractModule *> activeModules, const QString &exportDirPath)
{
    // watcher for disk space
    d->monitoring->exportDirPath = exportDirPath;
    d->monitoring->diskSpaceWarningEmitted = false;
    d->monitoring->diskTrend.reset();
    d->monitoring->diskFastPolling = false;
    d->monitoring->diskSpaceCheckTimer.setInterval(DISK_CHECK_INTERVAL_MSEC);
    connect(&d->monitoring->diskSpaceCheckTimer, &QTimer::timeout, this, &Engine::onDiskspaceMonitorEvent);

    // watcher for remaining system memory
    d->monitoring->memTrend.reset();
    d->monitoring->emergencyOOMStop = d->gconf->emergencyOOMStop();
    d->monitoring->memoryWarningEmitted = false;
    d->monitoring->memFastPolling = false;
    d->monitoring->memCheckTimer.setInterval(MEM_CHECK_INTERVAL_MSEC);
    connect(&d->monitoring->memCheckTimer, &QTimer::timeout, this, &Engine::onMemoryMonitorEvent);

    // watcher for subscription buffer
    d->monitoring->monitoredSubscriptions.clear();
    for (auto &mod : activeModules) {
        for (auto &port : mod->inPorts()) {
            if (!port->hasSubscription())
                continue;
            EngineResourceMonitorData::SubscriptionBufferWatchData data;
            data.sub = port->subscriptionVar().get();
            data.port = port.get();
            data.heat = ConnectionHeatLevel::NONE;
            data.estBytesPerItem = 0; // once, when needed
            data.prevPendingCount = 0;
            data.peakPendingCount = 0;
            data.maxHeat = ConnectionHeatLevel::NONE;
            d->monitoring->monitoredSubscriptions.push_back(data);

            // reset all connection heat levels
            Q_EMIT connectionHeatChangedAtPort(port.get(), ConnectionHeatLevel::NONE);
        }
    }

    d->monitoring->subBufferWarningEmitted = false;
    d->monitoring->subBufferTick = 0;
    d->monitoring->subBufferCheckTimer.setInterval(SUBBUF_PEAK_SAMPLE_INTERVAL_MSEC);
    connect(&d->monitoring->subBufferCheckTimer, &QTimer::timeout, this, &Engine::onBufferMonitorEvent);

    // start resource watchers
    d->monitoring->diskSpaceCheckTimer.start();
    d->monitoring->memCheckTimer.start();
    d->monitoring->subBufferCheckTimer.start();
    LOG_INFO(d->log, "Started system resource monitoring.");
}

void Engine::stopResourceMonitoring()
{
    d->monitoring->diskSpaceCheckTimer.stop();
    d->monitoring->diskSpaceCheckTimer.disconnect(this);

    d->monitoring->memCheckTimer.stop();
    d->monitoring->memCheckTimer.disconnect(this);

    d->monitoring->subBufferCheckTimer.stop();
    d->monitoring->subBufferCheckTimer.disconnect(this);

    d->monitoring->lastRunSubscriptions = d->monitoring->monitoredSubscriptions;
    d->monitoring->monitoredSubscriptions.clear();
    d->monitoring->exportDirPath = QString();

    LOG_INFO(d->log, "Stopped monitoring system resources.");
}

/**
 * Set the metadata of an experiment that is known before any data was recorded.
 *
 * @returns The attributes describing the experiment, for the caller to extend.
 */
MetaStringMap Engine::describeExperiment(
    std::shared_ptr<EDLCollection> storageCollection,
    const QList<AbstractModule *> &activeModules)
{
    storageCollection->setTimeCreated(edlCurrentDateTime());

    storageCollection->setGeneratorId(
        QStringLiteral("%1 %2").arg(QCoreApplication::applicationName(), syntalosVersionFull()).toStdString());
    if (d->experimenter.isValid() && storageCollection->authors().empty())
        storageCollection->addAuthor(d->experimenter);

    MetaStringMap attrs;
    attrs["collection_name"] = d->exportName.toStdString();
    attrs["subject_id"] = d->testSubject.id.isEmpty() ? std::string() : d->testSubject.id.toStdString();
    attrs["subject_group"] = d->testSubject.group.isEmpty() ? std::string() : d->testSubject.group.toStdString();
    attrs["subject_comment"] = d->testSubject.comment.isEmpty() ? std::string() : d->testSubject.comment.toStdString();

    attrs["machine_node"] = QStringLiteral("%1 [%2 %3]")
                                .arg(d->sysInfo->machineHostName(), d->sysInfo->osId(), d->sysInfo->osVersion())
                                .toStdString();

    if (!d->nextRunComment.isEmpty() && !d->runIsEphemeral)
        attrs["user_comment"] = d->nextRunComment.toStdString();

    MetaArray attrModList;
    for (auto &mod : activeModules) {
        MetaStringMap info;
        info["id"] = mod->id().toStdString();
        info["name"] = mod->name().toStdString();
        attrModList.push_back(info);
    }
    attrs["modules"] = attrModList;

    return attrs;
}

/**
 * Write the metadata that we have when a run starts, marked as provisional.
 *
 * All metadata is written for good when a run has ended. If we never get there (because
 * we crashed, or the machine lost power), the recorded data would be left without any
 * description of what it is. This snapshot is what the data can be recovered with then.
 *
 * This is called from the main thread while the modules are running, and when a run
 * can't be ended properly.
 *
 * @param extraAttrs Attributes to add to the ones that describe the experiment.
 */
void Engine::saveProvisionalExperimentMetadata(
    std::shared_ptr<EDLCollection> storageCollection,
    const QList<AbstractModule *> &activeModules,
    const MetaStringMap &extraAttrs)
{
    auto attrs = describeExperiment(storageCollection, activeModules);
    for (const auto &[k, v] : d->extraRunAttrs)
        attrs.insert_or_assign(k, v);
    for (const auto &[k, v] : extraAttrs)
        attrs.insert_or_assign(k, v);
    storageCollection->setAttributes(attrs);

    const auto res = storageCollection->saveProvisional();
    if (!res.has_value())
        LOG_WARNING(d->log, "Unable to save provisional experiment metadata: {}", res.error());
}

bool Engine::finalizeExperimentMetadata(
    std::shared_ptr<EDLCollection> storageCollection,
    qint64 finishTimestamp,
    const QList<AbstractModule *> &activeModules)
{
    emitStatusMessage(QStringLiteral("Writing experiment metadata..."));

    // write collection metadata with information about this experiment
    auto extraData = describeExperiment(storageCollection, activeModules);
    extraData["recording_length_msec"] = finishTimestamp;

    extraData["success"] = !d->failed;
    if (d->failed && !d->runFailedReason.isEmpty())
        extraData["failure_reason"] = d->runFailedReason.toStdString();
    if (!d->failed && !d->pendingErrors.isEmpty()) {
        QString errorsText = QStringLiteral("Run succeeded, but the following errors have been reported:\n");
        for (const auto &errorDetail : d->pendingErrors)
            errorsText.append(QStringLiteral("* %1: %2\n").arg(errorDetail.first->name(), errorDetail.second));
        extraData["error_messages"] = errorsText.toStdString();
    }

    if (!d->nextRunComment.isEmpty() && !d->runIsEphemeral) {
        // we only remove the comment if the run was a success, as it is very likely
        // the the user will remove the comment and will try again
        if (!d->failed)
            d->nextRunComment.clear();
    }
    // update last run directory
    if (!d->runIsEphemeral)
        d->lastRunExportDir = qstr(storageCollection->path());

    // these are only cleared once the run is over, as we may be called more than once for a run
    for (const auto &[k, v] : d->extraRunAttrs)
        extraData.insert(k, v);

    storageCollection->setAttributes(extraData);

    LOG_INFO(d->log, "Saving experiment metadata in: {}", storageCollection->path().string());

    auto res = storageCollection->save();
    if (!res.has_value()) {
        reportCriticalError(
            d->parentWidget,
            QStringLiteral("Unable to finish recording"),
            QStringLiteral("Unable to save experiment metadata: %1").arg(qstr(res.error())));
        d->failed = true;
    }

    emitStatusMessage(QStringLiteral("Experiment metadata written."));
    return true;
}

/**
 * Ensure all module input ports are resumed, but suspend input to input
 * ports of any disabled modules if @param suspended is set to true.
 *
 * @param suspended Whether to suspend input to disabled modules.
 */
void Engine::setInactiveModulePortsSuspended(const Engine::ModuleRunOrder &modOrder, bool suspended)
{
    for (auto &mod : d->presentModules) {
        for (const auto &iport : mod->inPorts()) {
            if (!iport->hasSubscription())
                continue;
            auto sub = iport->subscriptionVar();
            const bool modInactive = !mod->modifiers().testFlag(ModuleModifier::ENABLED)
                                     || mod->state() == ModuleState::DORMANT;

            // At run end, the queue of an inactive module must be empty: it was cleared when the
            // run started, and a suspended subscription does not accept new data. Anything left
            // in there means a producer bypassed the suspension and the data was piling up.
            // (a single element is the end-of-stream marker the producer emplaces on stop, which is fine)
            if (!suspended && modInactive) {
                const auto pendingCount = sub->approxPendingCount();
                if (pendingCount > 1)
                    LOG_WARNING(
                        d->log,
                        "Input queue of inactive module '{}' port `{}` still held {} element(s) at run end - "
                        "data was pushed to a suspended subscription",
                        mod->name(),
                        iport->id(),
                        pendingCount);
            }

            // make sure that the input port is active, to ensure *only* inactive modules have
            // their inputs suspended (this sets all modules to a known state)
            sub->clearPending();
            sub->resume();

            // if we are only activating inputs, not suspending, we can stop here
            if (!suspended)
                continue;

            // suspend inputs on dormant or disabled modules
            if (modInactive)
                sub->suspend();
        }
    }

    if (suspended) {
        // mark output ports of all dormant modules as dormant as well
        for (auto &mod : modOrder.start) {
            if (mod->state() == ModuleState::DORMANT) {
                LOG_INFO(d->log, "Module '{}' is marked dormant, it will not be started.", mod->name());
                for (auto const &port : mod->outPorts())
                    port->setDormant(true);
            }
        }

        // NOTE: Inactive modules (modOrder.inactive) have already been marked as dormant and their output
        // ports as well, before the PREPARE step. This function is called *after* PREPARE, because modules
        // can disable themselves or specific ports in PREPARE.
        // However, it is called only once after the run, which is why we reverse the dormancy state below.
    } else {
        // mark inactive modules as idle again
        for (auto &mod : modOrder.inactive) {
            if (mod->state() != ModuleState::IDLE)
                mod->setState(ModuleState::IDLE);
            for (auto const &port : mod->outPorts())
                port->setDormant(false);
        }
        for (auto &mod : modOrder.start) {
            if (mod->state() == ModuleState::DORMANT) {
                mod->setState(ModuleState::IDLE);
                for (auto const &port : mod->outPorts())
                    port->setDormant(false);
            }
        }
    }
}

/**
 * @brief Group event-driven modules into the event threads they will share.
 *
 * Both the priority-budget allocation and the actual thread launch need to agree on which
 * shared event threads (ModuleEventThread) exist and which modules run on each, so this
 * grouping logic lives in one place. The result is keyed by the thread's group ID:
 *   - all EVENTS_SHARED modules land on a single "shared_0" thread,
 *   - EVENTS_DEDICATED modules are grouped per module ID, split across multiple threads
 *     if the module caps how many of its instances share one thread.
 */
static QHash<QString, QList<AbstractModule *>> computeEventThreadGroups(const QList<AbstractModule *> &startMods)
{
    QHash<QString, int> remainingEvModCountById;
    for (const auto &mod : startMods) {
        if ((mod->driver() == ModuleDriverKind::EVENTS_SHARED)
            || (mod->driver() == ModuleDriverKind::EVENTS_DEDICATED)) {
            if (!remainingEvModCountById.contains(mod->id()))
                remainingEvModCountById[mod->id()] = 0;
            remainingEvModCountById[mod->id()] += 1;
        }
    }

    QHash<QString, QList<AbstractModule *>> groups;
    for (const auto &mod : startMods) {
        QString evGroupId;
        if (mod->driver() == ModuleDriverKind::EVENTS_SHARED) {
            evGroupId = QStringLiteral("shared_0");
        } else if (mod->driver() == ModuleDriverKind::EVENTS_DEDICATED) {
            if (mod->eventsMaxModulesPerThread() <= 0) {
                evGroupId = QStringLiteral("m:%1").arg(mod->id());
                remainingEvModCountById[mod->id()] -= 1;
            } else {
                // reduce number first to get "0 / eventsMaxModulesPerThread" last
                remainingEvModCountById[mod->id()] -= 1;
                int evGroupPerModIdx = static_cast<int>(
                    remainingEvModCountById[mod->id()] / mod->eventsMaxModulesPerThread());
                evGroupId = QStringLiteral("m:%1_%2").arg(mod->id()).arg(evGroupPerModIdx);
            }
        } else {
            // not an event-driven module
            continue;
        }

        groups[evGroupId].append(mod);
    }

    return groups;
}

/**
 * @brief Distribute the shared RtKit elevation budget across all module threads for a run.
 *
 * RtKit enforces a per-user limit shared across ALL elevated threads of the user -
 * realtime and high-priority (niceness) threads alike count against the same counter.
 * We do not know the exact value, but guess conservatively (default 16; the daemon default is 25,
 * but other processes - PipeWire, KWin and friends - claim slots too). Niceness cannot be inherited
 * either, as RtKit sets SCHED_RESET_ON_FORK, so every elevated thread needs its own slot.
 *
 * This function pre-assigns exactly one elevation per module - realtime XOR niceness -
 * and counts every assignment against a single budget, so that:
 *   a) we try to avoid making a D-Bus call that would be rejected for exceeding the limit, and
 *   b) the most important threads are served first.
 *
 * Spend order, each tier walked in topological run order:
 *   1. modules explicitly requesting ModuleFeature::REALTIME -> realtime (SCHED_RR)
 *   2. data sources - DEVICES / GENERATORS                   -> realtime (SCHED_RR)
 *   3. WRITERS                                               -> niceness
 * Everything else is left at default priority (no elevation). One slot is reserved for the
 * main engine thread (niced separately, never realtime). Modules that do not fit the budget
 * keep the default priority.
 *
 * Only THREAD_DEDICATED and out-of-process (MLink) modules are elevated individually,
 * EVENTS_DEDICATED / EVENTS_SHARED threads are elevated if one module in them is eligible
 * for higher priority.
 *
 * @param modOrder          The pre-computed module run order for this run.
 * @param maxRtThreads      Maximum amount of concurrent elevated threads (shared budget).
 * @param defaultThreadNice The configured default thread niceness (0 = no elevation wanted).
 */
void Engine::allocatePriorityBudget(const ModuleRunOrder &modOrder, uint maxRtThreads, int defaultThreadNice)
{
    // Initialize all modules to no elevation. We then assign realtime or niceness
    // to the selected eligible modules below.
    for (auto &mod : modOrder.start) {
        mod->setDefaultThreadNiceness(0);
        mod->setRealtimeApproved(false);
    }

    // If elevation is not wanted at all, we are done.
    if (defaultThreadNice == 0 || maxRtThreads == 0)
        return;

    // What a single module wants, if anything. Realtime beats niceness.
    enum class Want {
        None,
        Niceness,
        Realtime
    };
    auto wantOf = [&](AbstractModule *mod) -> Want {
        // an explicit realtime request always wins, regardless of category
        if (mod->features().testFlag(ModuleFeature::REALTIME))
            return Want::Realtime;
        const auto info = d->modLibrary->moduleInfo(mod->id());
        const auto cats = info ? info->categories() : ModuleCategories();
        if (cats.testFlag(ModuleCategory::DEVICES) || cats.testFlag(ModuleCategory::GENERATORS))
            return Want::Realtime;
        if (cats.testFlag(ModuleCategory::WRITERS))
            return Want::Niceness;
        return Want::None;
    };

    // An elevation unit is one OS thread that draws from the shared RtKit budget: a
    // dedicated in-process thread, an out-of-process (MLink) worker, or a shared event
    // thread. An event thread is elevated as a whole if at least one of its modules is
    // eligible, so all modules on it benefit from a single slot. The unit is elevated to
    // the strongest tier any of its modules asks for.
    struct ElevUnit {
        QList<AbstractModule *> mods; // modules sharing this unit's thread
        bool realtime;                // realtime (SCHED_RR) vs. niceness
        bool explicitReq;             // a module explicitly requested REALTIME (served first)
    };
    QList<ElevUnit> units;

    // dedicated in-process threads and out-of-process workers: one module, one thread
    for (auto &mod : modOrder.start) {
        const bool isMLink = qobject_cast<MLinkModule *>(mod) != nullptr;
        const bool isDedicated = mod->driver() == ModuleDriverKind::THREAD_DEDICATED;
        if (!isMLink && !isDedicated)
            continue;

        const auto want = wantOf(mod);
        if (want == Want::None)
            continue;
        units.append(ElevUnit{{mod}, want == Want::Realtime, mod->features().testFlag(ModuleFeature::REALTIME)});
    }

    // shared event threads: one thread per group, elevated for the whole group
    const auto evGroups = computeEventThreadGroups(modOrder.start);
    for (auto it = evGroups.constBegin(); it != evGroups.constEnd(); ++it) {
        bool wantsRt = false;
        bool wantsNice = false;
        bool explicitReq = false;
        for (auto *mod : it.value()) {
            switch (wantOf(mod)) {
            case Want::Realtime:
                wantsRt = true;
                if (mod->features().testFlag(ModuleFeature::REALTIME))
                    explicitReq = true;
                break;
            case Want::Niceness:
                wantsNice = true;
                break;
            case Want::None:
                break;
            }
        }
        if (!wantsRt && !wantsNice)
            continue;
        units.append(ElevUnit{it.value(), wantsRt, explicitReq});
    }

    if (units.isEmpty())
        return;

    // Spend order: explicit realtime requests first, then the remaining realtime units
    // (devices/generators), then niceness units (writers). stable_sort keeps the
    // topological run order within each rank.
    std::stable_sort(units.begin(), units.end(), [](const ElevUnit &a, const ElevUnit &b) {
        auto rank = [](const ElevUnit &u) {
            if (u.realtime)
                return u.explicitReq ? 0 : 1;
            return 2;
        };
        return rank(a) < rank(b);
    });

    // Reserve one slot for the main engine thread (niced separately, starts first).
    size_t remaining = (maxRtThreads > 1) ? (maxRtThreads - 1) : 0;

    if (static_cast<size_t>(units.length()) > remaining)
        LOG_WARNING(
            d->log,
            "Concurrent priority-elevation limit is {} (1 main + {} requested). Only the first {} threads "
            "will be elevated; the remaining {} will run at default priority.",
            maxRtThreads,
            units.length(),
            remaining,
            (units.length() - remaining));

    for (const auto &unit : units) {
        if (remaining == 0)
            break;
        for (auto *mod : unit.mods) {
            if (unit.realtime)
                mod->setRealtimeApproved(true);
            else
                mod->setDefaultThreadNiceness(defaultThreadNice);
        }
        --remaining;
    }
}

bool Engine::validateModuleNames(const ModuleRunOrder &modOrder)
{
    QSet<QString> modNameSet;
    for (auto &mod : modOrder.start) {
        const auto expectedName = simplifyStrForModuleName(mod->name());
        if (mod->name() != expectedName) {
            LOG_WARNING(
                d->log,
                "Module {} has invalid name. Expected: {} (The module has been renamed)",
                mod->name(),
                expectedName);
            mod->setName(expectedName);
        }

        const auto uniqName = simplifyStrForFileBasename(mod->name(), true);
        if (modNameSet.contains(uniqName)) {
            reportCriticalError(
                d->parentWidget,
                QStringLiteral("Can not run this board"),
                QStringLiteral(
                    "A module with the name '%1' exists twice in this board, or another module has a "
                    "very similar name. "
                    "Please give the duplicate a unique name in order to execute this board.")
                    .arg(mod->name()));
            return false;
        }
        modNameSet.insert(uniqName);
    }
    return true;
}

void Engine::flagThreadExitedBeforeReady(AbstractModule *mod)
{
    LOG_WARNING(getEngineLog, "Thread of module '{}' exited before the module became ready.", mod->name());
    mod->raiseError(QStringLiteral(
        "The module's thread exited before the module signalled that it was ready to run. "
        "This is a bug in the module: it must either wait for the start signal or report an error."));
}

bool Engine::waitForModulesReady(const ModuleRunOrder &modOrder)
{
    // ensure all modules are in the READY state
    // (modules may take a bit of time to prepare their threads)
    // FIXME: Maybe add a timeout on this, in case a module doesn't
    // behave and never ever leaves its preparation phase?
    for (auto &mod : modOrder.start) {
        if (mod->state() == ModuleState::READY)
            continue;
        // DORMANT is also a valid state at this point, the module may not
        // have had additional setup to do
        if (mod->state() == ModuleState::DORMANT)
            continue;
        emitStatusMessage(QStringLiteral("Waiting for '%1' to get ready...").arg(mod->name()));
        while (mod->state() != ModuleState::READY) {
            QThread::msleep(250);
            qApp->processEvents();
            if (mod->state() == ModuleState::ERROR) {
                emitStatusMessage(QStringLiteral("Module '%1' failed to initialize.").arg(mod->name()));
                return false;
            }
            if (d->failed)
                return false;
        }
    }
    return true;
}

/**
 * @brief Actually run an experiment module board after initial checks succeeded.
 * @return true on success
 *
 * This function runs an experiment with the given path,
 * doing *no* error checking on the data export path anymore.
 * It may never be called from anything but internal engine functions.
 */
bool Engine::runInternal(const QString &exportDirPath, const Uuid &recordingIdOverride)
{
    // Cleanup that must happen on every exit path. Without this, listener-side
    // state (runOriginRemote, pending ACKs) and engine-injected metadata can
    // leak into the next run. This is the only place that clears the injected
    // metadata, as finalizeExperimentMetadata() may be called more than once
    // for a run. The listener state is also reset by broadcastStop().
    auto runStateCleanup = syScopeGuard([this]() {
        d->extraRunAttrs.clear();
        d->netCtl->resetListenerRunState();
    });

    // Empty the statistics file, so nobody mistakes the statistics of an earlier run for
    // ours if this run fails before it has anything to report.
    if (!d->runStatsOutputFile.isEmpty() && QFile::exists(d->runStatsOutputFile)) {
        QFile statsFile(d->runStatsOutputFile);
        if (!statsFile.open(QIODevice::WriteOnly | QIODevice::Truncate))
            LOG_WARNING(
                d->log,
                "Unable to empty run statistics file {}: {}",
                d->runStatsOutputFile,
                statsFile.errorString());
    }

    QDir edlDir(exportDirPath);
    if (edlDir.exists()) {
        reportCriticalError(
            d->parentWidget,
            QStringLiteral("Internal Error"),
            QStringLiteral(
                "Directory '%1' was expected to be nonexistent, but the directory exists. "
                "Stopped run to prevent potential data loss. This condition should never happen.")
                .arg(exportDirPath));
        return false;
    }

    if (!makeDirectory(exportDirPath))
        return false;

    // If we abort before successfully finalizing the run, remove the export
    // directory so we don't litter the filesystem with empty/broken EDLs.
    // Dismissed once the manifest has been written below.
    auto failedRunDirCleanup = syScopeGuard([this, &edlDir]() {
        emitStatusMessage(QStringLiteral("Removing broken data..."));
        edlDir.removeRecursively();
        emitStatusMessage(QStringLiteral("Broken run cleaned up."));
    });

    // ensure error queue is clean
    d->pendingErrors.clear();

    // a fresh run starts un-stopped
    d->stopRequested = false;

    // the engine is actively doing stuff with modules now;
    // pause USB hotplug dispatch for the duration of this run
    d->active = true;
    d->usbEventsTimer->stop();
    d->usbDispatchTimer->stop();
    auto engineActiveCleanup = syScopeGuard([this]() {
        d->active = false;
        d->usbEventsTimer->start();

        // notify about events that were still pending when the run started
        if (d->usbPendingCount > 0) {
            d->usbPendingSince.start();
            d->usbDispatchTimer->start(USB_HOTPLUG_SETTLE_MSEC);
        }
    });

    // reset failure reason, in case one was set from a previous run
    d->runFailedReason = QString();

    // tell listeners that we are preparing a run
    Q_EMIT preRunPrepare();

    // cache default thread RT and niceness values
    const auto defaultThreadNice = d->gconf->defaultThreadNice();
    const auto defaultRTPriority = d->gconf->defaultRTThreadPriority();

    // cache number of online CPUs
    const auto cpuCoreCount = get_online_cores_count();

    // set main thread default niceness for the current run
    setCurrentThreadNiceness(defaultThreadNice);
    auto mainThreadNicenessCleanup = syScopeGuard([]() {
        // reset main thread niceness, we are not important anymore if no experiment is running
        setCurrentThreadNiceness(0);
    });

    // set CPU core affinities base setting
    if (d->gconf->explicitCoreAffinities())
        LOG_INFO(d->log, "Explicit CPU core affinity is enabled.");
    else
        LOG_INFO(d->log, "Explicit CPU core affinity is disabled.");

    // create new experiment directory layout (EDL) collection to store
    // all data modules generate in
    auto storageCollection = std::make_shared<EDLCollection>(d->exportName.toStdString(), recordingIdOverride);
    storageCollection->setPath(exportDirPath.toStdString());
    storageCollection->setCollectionHasMoniker(d->useCollectionMoniker);

    // notify network controller that a run is being prepared (controller mode);
    // this call may block briefly to await ACKs from network listeners
    if (!d->netCtl->broadcastPrepare(
            storageCollection->collectionId(),
            d->testSubject.id,
            d->testSubject.group,
            d->experimentIdFinal)) {
        d->failed = true;
        return false;
    }

    // if we should save internal diagnostic data, create a group for it!
    if (d->saveInternal) {
        d->edlInternalData = std::make_shared<EDLGroup>();
        // the group has no path yet, so this can not actually fail - but do not stay silent if it ever does
        const auto igNameRes = d->edlInternalData->setName("syntalos_internal");
        if (!igNameRes)
            LOG_WARNING(d->log, "Unable to name internal data group: {}", igNameRes.error());
        storageCollection->addChild(d->edlInternalData);
        LOG_INFO(d->log, "Writing some internal data to datasets for debugging and analysis");
    }
    d->internalTSyncWriters.clear();

    // compute start and stop orders for all active modules
    const auto modOrder = createModuleRunOrder();

    // create a new master timer for synchronization
    d->timer.reset(new SyncTimer);
    const auto runAttemptStarted = QDateTime::currentDateTime();

    auto lastPhaseTimepoint = currentTimePoint();
    // assume success until a module actually fails
    bool initSuccessful = true;
    d->failed = false;

    // perform module name sanity check
    if (!validateModuleNames(modOrder)) {
        d->failed = true;
        // listeners that ACKed the prepare above are now waiting for START - tell
        // them to abort, otherwise they would only unblock at the 30 s timeout.
        d->netCtl->broadcastStop(storageCollection->collectionId(), false);
        return false;
    }

    // prevent the system from sleeping or shutdown
    const int sleepInhibitorLockFd = obtainSleepShutdownIdleInhibitor();
    auto sleepInhibitorCleanup = syScopeGuard([sleepInhibitorLockFd]() {
        // release system sleep inhibitor lock when we are done
        if (sleepInhibitorLockFd >= 0)
            ::close(sleepInhibitorLockFd);
    });
    if (sleepInhibitorLockFd < 0)
        LOG_WARNING(d->log, "Could not inhibit system sleep/idle/shutdown for this run.");
    else
        LOG_INFO(d->log, "Obtained system sleep/idle/shutdown inhibitor for this run.");

    // the dedicated threads our modules run in, references owned by the vector
    std::vector<std::unique_ptr<SyThread>> dThreads;
    QList<AbstractModule *> threadedModules;

    // resource usage snapshot, to create deltas later
    RunStatsBaseline statsBaseline;

    // special event threads and their assigned modules, with a specific identifier string as hash key
    QHash<QString, QList<AbstractModule *>> eventModules;
    QHash<QString, std::shared_ptr<ModuleEventThread>> evThreads;

    // filter out dedicated-thread modules, those get special treatment
    for (auto &mod : modOrder.start) {
        mod->setDefaultRTPriority(defaultRTPriority);
        if (mod->driver() == ModuleDriverKind::THREAD_DEDICATED)
            threadedModules.append(mod);
    }
    const auto threadedModulesTotalN = threadedModules.size();

    // give modules a hint as to how many CPU cores they themselves may use additionally
    uint potentialNoaffinityCPUCount = 0;
    if (threadedModulesTotalN <= (cpuCoreCount - 1))
        potentialNoaffinityCPUCount = cpuCoreCount - threadedModulesTotalN - 1;
    LOG_INFO(
        d->log,
        "Predicted amount of CPU cores with no (explicitly known) occupation: {}",
        potentialNoaffinityCPUCount);
    for (auto &mod : modOrder.start)
        mod->setPotentialNoaffinityCPUCount(potentialNoaffinityCPUCount);

    qApp->processEvents();

    // distribute niceness slots across all module threads before preparing any module
    allocatePriorityBudget(modOrder, d->gconf->defaultRtKitThreadsMax(), defaultThreadNice);

    // mark all inactive modules and their ports as dormant *before* PREPARE, so dormancy can propagate
    for (auto &mod : modOrder.inactive) {
        mod->setState(ModuleState::DORMANT);
        for (auto const &port : mod->outPorts())
            port->setDormant(true);

        LOG_INFO(
            d->log,
            "Module '{}' is explicitly disabled. It was marked dormant and will not be started.",
            mod->name());
    }

    // prepare modules
    const RunInfo runInfo{
        .uuid = storageCollection->collectionId(),
        .subject = d->testSubject,
        .experimentId = d->experimentIdFinal,
        .isEphemeral = d->runIsEphemeral,
    };

    // a worker can only be run if it fits the way the module asked to be executed
    const auto verifyModuleWorker = [](AbstractModule *mod) {
        const auto worker = mod->workerHolder();
        if (worker == nullptr)
            return true;

        const auto driver = mod->driver();
        const bool driverMatches = worker->isThreadWorker() ? (driver == ModuleDriverKind::THREAD_DEDICATED)
                                                            : (driver == ModuleDriverKind::EVENTS_DEDICATED
                                                               || driver == ModuleDriverKind::EVENTS_SHARED);
        if (driverMatches)
            return true;

        mod->raiseError(
            QStringLiteral("The module has set a worker that %1, but its driver is '%2'. This is a bug in the module.")
                .arg(
                    worker->isThreadWorker() ? QStringLiteral("needs a dedicated thread")
                                             : QStringLiteral("is driven by events"),
                    driverKindToString(driver)));
        return false;
    };

    for (auto &mod : modOrder.start) {
        // Prepare module. At this point it should have a timer,
        // the location where data is saved and be in the PREPARING state.
        emitStatusMessage(QStringLiteral("Preparing '%1'...").arg(mod->name()));
        lastPhaseTimepoint = currentTimePoint();

        const auto modInfo = d->modLibrary->moduleInfo(mod->id());

        mod->setStatusMessage(QString());
        mod->setTimer(d->timer);
        mod->setState(ModuleState::PREPARING);

        mod->setSimpleStorageNames(d->simpleStorageNames);
        if ((modInfo != nullptr) && (!modInfo->storageGroupName().isEmpty())) {
            auto storageGroup = storageCollection->groupByName(
                modInfo->storageGroupName().toStdString(),
                EDLCreateFlag::CREATE_OR_OPEN);
            if (!storageGroup.has_value()) {
                LOG_ERROR(
                    d->log,
                    "Unable to create data storage group with name '{}': {}",
                    modInfo->storageGroupName(),
                    storageGroup.error());
                mod->setStorageGroup(storageCollection);
            } else {
                mod->setStorageGroup(storageGroup.value());
            }
        } else {
            mod->setStorageGroup(storageCollection);
        }

        // Ensure all ports are not set to dormant before the prepare step - modules must do that
        // explicitly every time, and we do not want any port to be left dormant from a previous
        // run by accident.
        for (auto const &port : mod->outPorts())
            port->setDormant(false);

        mod->clearRunStatistics();

        // The worker of a module (and with it any event callback it has registered) is run-scoped,
        // drop any that was not claimed after the last run.
        mod->setWorkerActive(false);
        mod->setWorkerHolder(nullptr);
        for (const auto &iport : mod->inPorts()) {
            if (iport->hasSubscription())
                iport->subscriptionVar()->clearInterrupt();
        }

        // prepare the module
        if (!mod->prepare(runInfo) || !verifyModuleWorker(mod)) {
            initSuccessful = false;
            d->failed = true;
            d->runFailedReason = QStringLiteral("Prepare step failed for: %1(%2)").arg(mod->id(), mod->name());
            emitStatusMessage(QStringLiteral("Module '%1' failed to prepare.").arg(mod->name()));
            break;
        }
        // If the module hasn't set itself to ready yet and is idle or preparing,
        // assume it is actually ready. Otherwise flag it as dormant.
        if (mod->state() == ModuleState::IDLE || mod->state() == ModuleState::PREPARING)
            mod->setState(ModuleState::READY);
        else if (mod->state() != ModuleState::READY)
            mod->setState(ModuleState::DORMANT);

        // If the module is READY, ensure any stream metadata that may have been set in prepare() is committed,
        // so modules lower in the chain can consume it in their PREPARE step.
        // Modules are prepared in graph order (as much as possible), so a downstream module's prepare() runs
        // after this point and will see the up-to-date metadata values.
        // The metadata commit is repeated implicitly in start() too, via startStream(), so we pick
        // up any last-minute changes as well.
        if (mod->state() == ModuleState::READY) {
            for (auto const &port : mod->outPorts()) {
                // if a stream is active, metadata is already committed - we only do this for inactive streams
                // (which otherwise would have their metadata committed only during start())
                if (!port->streamVar()->isActive())
                    port->streamVar()->commitMetadata();
            }
        }

        LOG_INFO(d->log, "Module '{}' prepared in {} msec", mod->name(), timeDiffToNowMsec(lastPhaseTimepoint).count());
    }

    // suspend input to and output from to all inactive modules
    setInactiveModulePortsSuspended(modOrder, true);
    auto inactivePortsResume = syScopeGuard([this, &modOrder]() {
        // unsuspend input/output ports on modules that were inactive this run
        setInactiveModulePortsSuspended(modOrder, false);
    });

    // exporter for streams so out-of-process mlink modules can access them
    auto streamExporter = std::make_unique<StreamExporter>();
    if (initSuccessful && streamExporter->isFailed()) {
        initSuccessful = false;
        d->failed = true;
        d->runFailedReason = QStringLiteral("Failed to initialize the stream exporter IPC interface.");
        emitStatusMessage(d->runFailedReason);
    }
    if (initSuccessful) {
        emitStatusMessage(QStringLiteral("Exporting streams for external modules..."));

        // Inactive MLink modules (persistent workers) created their IPC publishers at initialization
        // time with default topology. If an active MLink module subscribes to an inactive module's
        // output, the default topology's maxReceivers may be too small, causing a connection failure.
        // Sending port information here updates the dormant worker's publishers to use the correct
        // topology based on the actual subscriber count.
        for (auto &mod : modOrder.inactive) {
            auto mlinkMod = qobject_cast<MLinkModule *>(mod);
            if (mlinkMod != nullptr && mlinkMod->isProcessRunning())
                mlinkMod->sendPortInformation();
        }

        for (auto &mod : modOrder.start) {
            auto mlinkMod = qobject_cast<MLinkModule *>(mod);
            if (mlinkMod != nullptr)
                mlinkMod->markIncomingForExport(streamExporter.get());
        }
    }

    // wait condition for all threads to block them until we have actually started (or not block them, in case
    // the thread was really slow to initialize and we are already running)
    std::unique_ptr<OptionalWaitCondition> startWaitCondition(new OptionalWaitCondition());

    // Only actually launch if preparation didn't fail.
    // we still call stop() on all modules afterwards though,
    // as some might need a stop call to clean up resources ther were
    // set up during preparations.
    // Modules are expected to deal with multiple calls to stop().
    if (initSuccessful) {
        emitStatusMessage(QStringLiteral("Initializing launch..."));
        lastPhaseTimepoint = currentTimePoint();

        // create CPU core affinity configuration, and apply it to the main thread if feasible
        const auto modCPUMap = setupCoreAffinityConfig(threadedModules);

        // only emit a resource warning if we are using way more threads than we probably should
        if (threadedModulesTotalN > (cpuCoreCount + (cpuCoreCount / 2)))
            Q_EMIT resourceWarningUpdate(
                CpuCores,
                false,
                QStringLiteral("Likely not enough CPU cores available for optimal operation."));

        // launch threads for threaded modules, except for out out-of-process
        // modules - they get special treatment
        for (int i = 0; i < threadedModules.size(); i++) {
            auto mod = threadedModules[i];

            // we do nothing for modules that flagged themselves as dormant
            if (mod->state() == ModuleState::DORMANT) {
                dThreads.push_back(nullptr);
                continue;
            }

            // we are preparing again, this time for threading!
            // this is important, as we will only start when the module
            // signalled that it is ready now.
            mod->setState(ModuleState::PREPARING);

            ThreadDetails td;
            td.allowedRTPriority = defaultRTPriority;

            // Out-of-process (MLink) modules carry their elevation on the worker process
            // (applied via IPC in MLinkModule::prepare). The in-process thread here only
            // relays data to/from that worker, so we leave it unelevated - otherwise the
            // module would consume two shared RtKit slots while the budget counted one.
            const bool isMLink = qobject_cast<MLinkModule *>(mod) != nullptr;
            td.niceness = isMLink ? 0 : mod->defaultThreadNiceness();
            td.realtime = isMLink ? false : mod->isRealtimeApproved();

            if (modCPUMap.contains(mod)) {
                td.cpuAffinity = modCPUMap[mod];
                std::ostringstream oss;
                std::copy(td.cpuAffinity.begin(), td.cpuAffinity.end() - 1, std::ostream_iterator<uint>(oss, ","));
                oss << td.cpuAffinity.back();

                LOG_INFO(d->log, "Module '{}' thread will prefer CPU core(s) {}", mod->name(), oss.str());
            }

            // the thread name shouldn't be longer than 16 chars (inlcuding NULL)
            td.name = QStringLiteral("%1-%2").arg(QStringView{mod->id()}.mid(0, 12)).arg(i);

            // We create the dedicated module threads as QThread, as it is a bit more convenient and
            // sometimes efficients for modules to have access to an Qt event loop.
            // (SyThread can either be a pure pthread, or a QThread)
            mod->setWorkerActive(mod->workerHolder() != nullptr);
            auto modThread = std::make_unique<SyThread>(td, mod, startWaitCondition.get());
            dThreads.push_back(std::move(modThread));
        }
        assert(dThreads.size() == (size_t)threadedModules.size());

        // collect all modules which do some kind of event-based execution, grouped into
        // the event threads they share (same grouping the priority allocator counted)
        eventModules = computeEventThreadGroups(modOrder.start);

        // give modules which roll their own threads their own start-wait-conditions at this point
        // (right before the PREPARE stage is reached)
        for (auto &mod : modOrder.start)
            mod->updateStartWaitCondition(startWaitCondition.get());

        // run special threads with built-in event loops for modules that selected an event-based driver
        for (auto it = eventModules.constBegin(); it != eventModules.constEnd(); ++it) {
            const auto &evThreadKey = it.key();
            const auto &evMods = eventModules[evThreadKey];

            // elevate the whole event thread to the strongest priority the engine approved
            // for any of its modules (realtime beats niceness)
            bool evRealtime = false;
            int evRtPriority = 0;
            int evNiceness = 0;
            for (auto *mod : evMods) {
                if (mod->isRealtimeApproved()) {
                    evRealtime = true;
                    evRtPriority = std::max(evRtPriority, mod->defaultRealtimePriority());
                }
                evNiceness = std::min(evNiceness, mod->defaultThreadNiceness());

                // the event thread runs the worker's callbacks from now on
                mod->setWorkerActive(mod->workerHolder() != nullptr);
            }

            std::shared_ptr<ModuleEventThread> evThread(new ModuleEventThread(evThreadKey));
            evThread->run(evMods, startWaitCondition.get(), evRealtime, evRtPriority, evNiceness);
            evThreads[evThreadKey] = evThread;
            LOG_INFO(d->log, "Started event thread '{}' with {} participating modules", evThreadKey, evMods.length());
        }

        LOG_INFO(d->log, "Module and engine threads created in {} msec", timeDiffToNowMsec(lastPhaseTimepoint).count());
        lastPhaseTimepoint = currentTimePoint();

        if (!waitForModulesReady(modOrder))
            initSuccessful = false;

        LOG_INFO(d->log, "Waited for modules to get ready for {} msec", timeDiffToNowMsec(lastPhaseTimepoint).count());

        // Diagnostic: every non-dormant dedicated-thread module is expected to have parked on the
        // start barrier by now, as reaching READY via the barrier's wait() implies being parked.
        // Event threads and the stream exporter are not counted: they do not take part in the
        // READY handshake and may legitimately still be on their way to the barrier (they pass
        // through it if it was released already). Modules rolling their own threads may add
        // waiters. Fewer waiters than expected means a module set itself READY without waiting
        // for the start signal, so the engine can not synchronize its start.
        if (initSuccessful) {
            uint expectedWaiters = 0;
            for (const auto &thread : dThreads) {
                if (thread != nullptr)
                    expectedWaiters++;
            }
            const auto parkedThreads = startWaitCondition->waitingCount();
            if (parkedThreads < expectedWaiters)
                LOG_WARNING(
                    d->log,
                    "Only {} of {} expected module threads are parked on the start barrier. "
                    "Some module may not wait for the start signal and will start unsynchronized.",
                    parkedThreads,
                    expectedWaiters);
            else
                LOG_DEBUG(
                    d->log,
                    "{} threads parked on the start barrier ({} module threads expected).",
                    parkedThreads,
                    expectedWaiters);
        }
    }

    // Meanwhile, threaded modules may have failed, so let's check again if we are still
    // good on initialization
    if (initSuccessful) {
        d->running = false;
        emitStatusMessage(QStringLiteral("Launch setup completed."));

        // collect modules which have an explicit UI callback method
        std::vector<AbstractModule *> callUiEventModules;
        for (auto &mod : modOrder.start) {
            if (mod->features().testFlag(ModuleFeature::CALL_UI_EVENTS)) {
                // we do not call UI events for modules that have marked themselves as dormant
                if (mod->state() != ModuleState::DORMANT)
                    callUiEventModules.push_back(mod);
            }
        }

        // start monitoring resource issues during this run; the matching stop is
        // a scope guard so that an aborted start barrier (network timeout, user
        // stop, etc.) below cannot leave the monitoring timers running.
        startResourceMonitoring(modOrder.start, exportDirPath);
        auto resourceMonitoringStop = syScopeGuard([this]() {
            // stop resource watcher timers
            stopResourceMonitoring();
        });

        // snapshot resource usage now, so the run statistics only cover the acquisition phase
        statsBaseline = captureRunStatsBaseline(modOrder.start);

        // signal that all modules are prepared and we are about to start the timer;
        // in listener mode, NetworkController uses this to send the prepare ACK to
        // the controller ("I am ready to start on your command")
        Q_EMIT runReadyToStart();

        // If in network listener mode, wait for the controller's START command before
        // starting the timer - this is what synchronizes start times across the fleet.
        std::optional<std::chrono::system_clock::time_point> netStartWall;
        if (!d->netCtl->waitForStartCommand(storageCollection->collectionId(), netStartWall)) {
            LOG_WARNING(d->log, "Timed out waiting for network START command - aborting run");
            onModuleError(QStringLiteral(
                "Did not receive a start command from the controlling network instance. Run has been aborted."));
            d->failed = true;
        }
        // a stop request that arrived while we were waiting for the START command
        // (e.g. via the user pressing Stop, or a network STOP) must abort the run
        // rather than have it limp along into the running state
        if (d->stopRequested)
            d->failed = true;

        // If the start barrier was aborted (network timeout, user stop), do not
        // actually start any modules or emit runStarted. Just wake any threads
        // waiting on the start condition so they can exit, and fall through to
        // teardown - which will join them and clean up.
        if (d->failed) {
            d->timer->start();
            startWaitCondition->wakeAll();
        } else {

            // start the master timer
            if (netStartWall.has_value())
                d->timer->startAtWallTime(*netStartWall);
            else
                d->timer->start();
            d->running = true;

            // broadcast start time to network listeners
            d->netCtl->broadcastStart(
                storageCollection->collectionId(),
                std::chrono::duration_cast<microseconds_t>(d->timer->startWallTime().time_since_epoch()).count());

            // first, launch all threaded and evented modules
            for (auto &mod : modOrder.start) {
                if ((mod->driver() != ModuleDriverKind::THREAD_DEDICATED)
                    && (mod->driver() != ModuleDriverKind::EVENTS_DEDICATED)
                    && (mod->driver() != ModuleDriverKind::EVENTS_SHARED))
                    continue;

                if (mod->state() != ModuleState::DORMANT) {
                    // the workers of all modules are still waiting for the start signal,
                    // so a module may give its worker some last details in start()
                    mod->setWorkerStartPhase(true);
                    mod->start();
                    mod->setWorkerStartPhase(false);
                }

                // ensure modules are in their "running" state now, or
                // have themselves declared "dormant" (meaning they won't be used at all)
                if (mod->state() != ModuleState::ERROR) {
                    mod->m_running = true;
                    if (mod->state() != ModuleState::DORMANT)
                        mod->setState(ModuleState::RUNNING);
                }
            }

            // make stream exporter resume its work
            streamExporter->run(startWaitCondition.get());

            // wake that thundering herd and hope all threaded modules awoken by the
            // start signal behave properly
            // (Threads *must* only be unlocked after we've sent start() to the modules, as they
            // may prepare stuff in start() that the threads need, like timestamp syncs)
            startWaitCondition->wakeAll();

            LOG_DEBUG(
                d->log,
                "Threaded/evented module startup completed, took {} msec",
                d->timer->timeSinceStartMsec().count());
            lastPhaseTimepoint = d->timer->currentTimePoint();

            // tell all non-threaded modules individually now that we started
            for (auto &mod : modOrder.start) {
                // ignore threaded & evented
                if ((mod->driver() == ModuleDriverKind::THREAD_DEDICATED)
                    || (mod->driver() == ModuleDriverKind::EVENTS_DEDICATED)
                    || (mod->driver() == ModuleDriverKind::EVENTS_SHARED))
                    continue;

                if (mod->state() != ModuleState::DORMANT) {
                    // the workers of all modules are still waiting for the start signal,
                    // so a module may give its worker some last details in start()
                    mod->setWorkerStartPhase(true);
                    mod->start();
                    mod->setWorkerStartPhase(false);
                }

                // work around bad modules which don't set this on their own in start()
                if (mod->state() != ModuleState::ERROR) {
                    mod->m_running = true;
                    if (mod->state() != ModuleState::DORMANT)
                        mod->setState(ModuleState::RUNNING);
                }
            }

            LOG_INFO(
                d->log,
                "Startup phase completed, all modules are running. Took additional {} msec",
                timeDiffToNowMsec(lastPhaseTimepoint).count());

            // tell listeners that we are running now
            emit runStarted();

            emitStatusMessage(QStringLiteral("Running..."));
            qApp->processEvents();

            // apply main thread core affinity now
            // (this must not be done earlier, as otherwise external module threads may inherit
            //  the main thread's affinity settings)
            if (!d->mainThreadCoreAffinity.empty())
                thread_set_affinity_from_vec(pthread_self(), d->mainThreadCoreAffinity);

            // run the main loop and process UI events
            // modules may have injected themselves into the UI event loop
            // as well via QTimer callbacks, in case they need to modify UI elements.

            // Leave a description of this experiment on disk, in case we do not make it to the end
            // of the run. We do this a little while into the run, as many modules only set up their
            // storage once they are started or have received their first data. This leaves very
            // short runs uncovered, but there is not much data to lose in those either.
            QTimer provisionalSaveTimer;
            provisionalSaveTimer.setSingleShot(true);
            connect(&provisionalSaveTimer, &QTimer::timeout, this, [this, &storageCollection, &modOrder]() {
                if (d->running && !d->failed)
                    saveProvisionalExperimentMetadata(storageCollection, modOrder.start);
            });
            if (!d->runIsEphemeral)
                provisionalSaveTimer.start(PROVISIONAL_METADATA_SAVE_DELAY_MSEC);

            while (d->running) {
                // process modules which want to be explicitly called to process UI events
                for (auto &mod : callUiEventModules)
                    mod->processUiEvents();

                // process application GUI events
                qApp->processEvents(QEventLoop::WaitForMoreEvents);

                // bail in case something has failed
                if (d->failed)
                    break;
            }
        }
    }

    // if the run failed before the master timer was even started (e.g. during module
    // preparation), no data was acquired and the run has no length
    const auto finishTimestamp = d->timer->isStarted() ? static_cast<long long>(d->timer->timeSinceStartMsec().count())
                                                       : 0LL;
    emitStatusMessage(QStringLiteral("Run stopped, finalizing..."));

    // clear any thread affinity of the main process, so anything the stop() actions
    // of modules do isn't confined to the main UI threads
    thread_clear_affinity(pthread_self());

    // Wake all threads again if we have failed, because some module may have
    // failed so early that other modules may not even have made it through their
    // startup phase, and in this case are stuck waiting.
    // We wake threads again later shortly before joining them (just in case),
    // so you may thing this early wakeup call isn't necessary.
    // Some modules though may actually wait for the thread to go down first
    // (by setting m_running to false) and wait on that event in their stop() function.
    // And this won't ever happen in case the thread is still idling on the start wait condition.
    // So we set every module that has its own thread to "not running" and then ring the wakeup bell
    if (d->failed) {
        for (auto &mod : threadedModules)
            mod->m_running = false;
        startWaitCondition->wakeAll();
    }

    // Wait a little bit for a module to process remaining data from its
    // stream subscriptions - we don't wait too long here, simply because
    // the upstream module may still be generating data (and in that case
    // we would never be able to stop, especially if there are cycles in
    // the module graph
    const auto waitForInputsDrained = [this](AbstractModule *mod) {
        for (const auto &iport : mod->inPorts()) {
            if (!iport->hasSubscription())
                continue;

            // give the module 1.2sec to clear pending elements for this subscription
            const auto startPortWaitTS = d->timer->timeSinceStartMsec();
            size_t remainingElements = 0;
            do {
                remainingElements = iport->subscriptionVar()->approxPendingCount();
                // sometimes the approx. pending count is never 0, so we accept loosing one element in any case
                // (in many cases, the last entity will be a nullopt anyway, so we can ignore it)
                if (remainingElements <= 1)
                    break;
                // CALL_UI_EVENTS modules may drain their subscriptions via processUiEvents()
                // instead of Qt events, so we must call it explicitly here
                if (mod->features().testFlag(ModuleFeature::CALL_UI_EVENTS))
                    mod->processUiEvents();
                qApp->processEvents();
            } while ((d->timer->timeSinceStartMsec() - startPortWaitTS).count() <= 1600);

            if (remainingElements > 1)
                LOG_INFO(
                    d->log,
                    "Module '{}' subscription `{}` possibly lost {} element(s)",
                    mod->name(),
                    iport->id(),
                    remainingElements);
        }
    };

    // Wake up all threads again, just in case one is still stuck waiting for the start condition.
    // This can happen to module threads if we never started, as well as to the stream exporter.
    // We have to do this before stopping any module, as a thread has to be joined before its module is stopped.
    startWaitCondition->wakeAll();

    // Join the dedicated thread of a module, waiting for it to terminate.
    // Some modules may be stuck in their threads, so we try our absolute best to not
    // make Syntalos hang while failing to join a misbehaving thread.
    // Ultimately though we must join the thread, so we will just give up eventually.
    // If we are not patient, the thread only gets a moment to finish, and false is returned if it did not.
    const auto joinModuleThread = [&](AbstractModule *mod, bool patient) {
        const auto threadIdx = threadedModules.indexOf(mod);
        if (threadIdx < 0 || static_cast<size_t>(threadIdx) >= dThreads.size())
            return true;
        auto &thread = dThreads[threadIdx];
        if (!thread || thread->joined())
            return true;

        emitStatusMessage(QStringLiteral("Waiting for '%1'...").arg(mod->name()));
        qApp->processEvents();

        // wait ~20sec for the thread to join
        const int waitSec = patient ? 20 : MODULE_STOP_GRACE_SEC;
        bool threadJoined = false;
        for (int tc = 0; tc < waitSec; tc++) {
            qApp->processEvents();
            threadJoined = thread->joinTimeout(1);
            if (threadJoined)
                break;
        }
        if (threadJoined)
            return true;
        if (!patient)
            return false;

        // if we are here, we failed to join the thread
        LOG_WARNING(d->log, "Failed to join thread for '{}' in time, trying to break deadlock...", mod->name());
        emitStatusMessage(QStringLiteral("Waiting for '%1' (⚠️ possibly dead / unrecoverable)...").arg(mod->name()));
        qApp->processEvents();

        // make sure the thread is not just waiting for data that will never arrive
        for (const auto &inPort : mod->inPorts()) {
            if (inPort->hasSubscription())
                inPort->subscriptionVar()->interrupt();
        }

        if (!thread->joinTimeout(15)) {
            LOG_CRITICAL(d->log, "Failed to join thread for '{}'. Application may deadlock now.", mod->name());

            // perform emergency save of metadata
            const auto stallErrorMsg = QStringLiteral(
                                           "During this run, \"%1\" stalled on shutdown and all attempts to recover "
                                           "and quit gracefully failed.")
                                           .arg(mod->name());
            if (d->failed && !d->runFailedReason.isEmpty()) {
                d->runFailedReason += QStringLiteral("\n") + stallErrorMsg;
            } else {
                d->failed = true;
                d->runFailedReason = stallErrorMsg;
            }

            // We save what we know, but the data is still provisional: The stalled module may still be
            // writing, and modules we did not stop yet may still add data. If we never get past this
            // point, the recording can be repaired afterwards (we will keep it as provisional).
            if (initSuccessful) {
                MetaStringMap failureAttrs;
                failureAttrs["recording_length_msec"] = static_cast<int64_t>(finishTimestamp);
                failureAttrs["success"] = false;
                failureAttrs["failure_reason"] = d->runFailedReason.toStdString();
                saveProvisionalExperimentMetadata(storageCollection, modOrder.start, failureAttrs);
            }

            emitStatusMessage(QStringLiteral("Unable to recover stalled module '%1' (⚠️ application may deadlock now)")
                                  .arg(mod->name()));
            reportCriticalError(
                d->parentWidget,
                QStringLiteral("Critical failure"),
                QStringLiteral(
                    "While stopping this experiment, module \"%1\" stalled and any attempts to wake it up "
                    "and return the application to a safe state have failed.\n"
                    "We saved all experiment metadata in emergency mode, marked as incomplete. If the "
                    "application can't recover, the recording needs to be completed before it can be used, "
                    "but with luck no data should have been lost.\n"
                    "If this happens again, please check your hardware for defects and if there are no "
                    "issues, consider filing a bug against Syntalos so we can look into this issue.\n"
                    "We will still try to enter a safe state, but this will likely fail and the application "
                    "may lock up now and might need to be terminated forcefully by you.")
                    .arg(mod->name()));
        }

        qApp->processEvents();
        thread->join();
        return true;
    };

    // Tell a module that the run has ended and terminate its outgoing streams.
    // If the module is run by a worker in a dedicated thread, that thread must have been joined already.
    const auto finishModuleStop = [&](AbstractModule *mod) {
        // send the stop command
        mod->stop();

        // A worker only lives for one run. If the module did not claim it in stop(), we drop it now,
        // so it does not keep subscriptions, streams and datasets of this run alive.
        mod->setWorkerHolder(nullptr);
        QCoreApplication::processEvents();

        // safeguard against bad modules which don't stop running their
        // thread loops on their own
        mod->m_running = false;

        // ensure modules really have terminated all their outgoing streams,
        // because if they didn't do that, connected modules may not be able to exit
        for (auto const &port : mod->outPorts())
            port->stopStream();

        // ensure modules display the correct state after we stopped a run
        if (mod->state() != ModuleState::IDLE && mod->state() != ModuleState::ERROR)
            mod->setState(ModuleState::IDLE);

        LOG_INFO(d->log, "Module '{}' stopped in {} msec", mod->name(), timeDiffToNowMsec(lastPhaseTimepoint).count());
    };

    // Modules with a thread that did not finish shortly after it was asked to. A module must not be
    // stopped while its thread is still running, but one slow thread should not keep all modules that
    // come after it running either. So these modules are stopped last.
    QList<AbstractModule *> slowModules;

    // Stop a module.
    // If the module is run by a worker in a dedicated thread, the thread is joined before
    // the module is told to stop, so stop() never runs concurrently with the worker.
    const auto stopModule = [&](AbstractModule *mod, bool notifyAboutToStop) {
        lastPhaseTimepoint = d->timer->currentTimePoint();

        // let the module ask whatever it is attached to to stop, while its worker is still running
        if (notifyAboutToStop) {
            mod->preStop();
            QCoreApplication::processEvents();
        }

        const auto worker = mod->workerHolder();
        if (worker != nullptr && worker->isThreadWorker()) {
            // ask the worker to finish, and wake it up in case it waits for data that will not arrive
            mod->m_running = false;
            for (const auto &iport : mod->inPorts()) {
                if (iport->hasSubscription())
                    iport->subscriptionVar()->interrupt();
            }
            if (!joinModuleThread(mod, false)) {
                LOG_WARNING(
                    d->log,
                    "The thread of '{}' takes its time to finish, stopping the other modules first.",
                    mod->name());
                slowModules.append(mod);
                return;
            }
            mod->setWorkerActive(false);
        }

        finishModuleStop(mod);
    };

    // join an event thread, then stop all modules that were running on it
    QSet<QString> stoppedEvThreads;
    const auto stopEventThread = [this, &evThreads, &lastPhaseTimepoint, &stopModule, &stoppedEvThreads](
                                     const QString &evThreadKey,
                                     const QList<AbstractModule *> &evMods) {
        const auto evThread = evThreads.value(evThreadKey);
        stoppedEvThreads.insert(evThreadKey);

        for (auto evMod : evMods)
            evMod->preStop();

        if (evThread) {
            emitStatusMessage(QStringLiteral("Waiting for event thread `%1`...").arg(evThread->threadName()));
            lastPhaseTimepoint = d->timer->currentTimePoint();
            evThread->stop();
            LOG_INFO(
                d->log,
                "Event thread '{}' stopped in {} msec",
                evThreadKey,
                timeDiffToNowMsec(lastPhaseTimepoint).count());
        } else {
            LOG_WARNING(d->log, "No event thread found for module group '{}'.", evThreadKey);
        }

        for (auto evMod : evMods) {
            emitStatusMessage(QStringLiteral("Stopping '%1'...").arg(evMod->name()));
            evMod->setWorkerActive(false);
            stopModule(evMod, false);
        }
    };

    QHash<AbstractModule *, QString> modEvThreadKey;
    for (auto it = eventModules.constBegin(); it != eventModules.constEnd(); ++it) {
        for (auto evMod : it.value())
            modEvThreadKey.insert(evMod, it.key());
    }
    // event-driven modules whose inputs have been drained, but which are waiting
    // for the thread they are running on to be joined before they can be stopped
    QHash<QString, QList<AbstractModule *>> pendingEvThreadMods;

    // send stop command to all active modules in their designated stop order
    for (auto &mod : modOrder.stop) {
        emitStatusMessage(QStringLiteral("Stopping '%1'...").arg(mod->name()));
        waitForInputsDrained(mod);

        const auto evThreadKey = modEvThreadKey.value(mod);
        if (evThreadKey.isEmpty()) {
            stopModule(mod, true);
            continue;
        }

        // An event thread must be joined before any module running on it is stopped, but
        // joining it also cuts off all other modules on that thread, which may still have
        // upstream modules running. So we defer stopping event-driven modules until the last
        // module on their thread comes up in the stop order: At that point, all their
        // upstream modules have been stopped and their inputs have been drained.
        auto &pendingMods = pendingEvThreadMods[evThreadKey];
        pendingMods.append(mod);
        if (pendingMods.size() < eventModules.value(evThreadKey).size())
            continue;

        stopEventThread(evThreadKey, pendingEvThreadMods.take(evThreadKey));
    }

    // stop any event thread (and its modules) that may not have been covered by the module stop order
    for (auto it = evThreads.constBegin(); it != evThreads.constEnd(); ++it) {
        if (stoppedEvThreads.contains(it.key()))
            continue;
        LOG_WARNING(d->log, "Event thread '{}' was not stopped via module stop order.", it.key());
        stopEventThread(it.key(), pendingEvThreadMods.take(it.key()));
    }

    // All other modules are stopped, so now we can wait for the ones with a slow thread.
    // They have all been asked to finish already, so the time they take does not add up.
    for (auto mod : slowModules) {
        lastPhaseTimepoint = d->timer->currentTimePoint();
        joinModuleThread(mod, true);
        mod->setWorkerActive(false);
        finishModuleStop(mod);
    }

    // Stop the stream exporter: it shares subscription objects (and their SPSC
    // queues) with module input ports. The exporter thread acts as the sole
    // consumer of those queues, so shutdownThread() must complete (joining the
    // exporter thread) before clearPending() is called on any subscription
    // below (otherwise two threads would both dequeue from the same queue,
    // causing an assertion failure or worse).
    emitStatusMessage(QStringLiteral("Stopping IPC stream exporter..."));
    streamExporter->stop();
    streamExporter.reset();

    lastPhaseTimepoint = d->timer->currentTimePoint();

    // join all dedicated module threads which have not been joined when their module was stopped
    emitStatusMessage(QStringLiteral("Joining remaining threads."));
    for (auto mod : threadedModules) {
        joinModuleThread(mod, true);
        mod->setWorkerActive(false);
    }

    LOG_INFO(d->log, "All (non-event) engine threads joined in {} msec", timeDiffToNowMsec(lastPhaseTimepoint).count());
    lastPhaseTimepoint = d->timer->currentTimePoint();

    // All threads have joined and nothing should be using the SPSC queues in parallel
    // anymore. So, let's clear them out to save memory while IDLE, just in case many
    // elements are still stuck in the queues.
    // We remember what was left in them first, for the run statistics.
    QHash<VarStreamInputPort *, size_t> pendingAtStop;
    for (auto &mod : modOrder.stop) {
        for (const auto &iport : mod->inPorts()) {
            if (!iport->hasSubscription())
                continue;
            auto sub = iport->subscriptionVar();
            pendingAtStop.insert(iport.get(), sub->approxPendingCount());
            sub->clearPending();
        }
    }

    // All module data must be written by this point, so we "steal" its storage group,
    // so the module will trigger an error message if is still tries to access the final
    // data. We mast do this in a separate loop, as some modules may share an EDL group
    // to store data in.
    for (auto &mod : modOrder.start)
        mod->setStorageGroup(nullptr);

    // make sure no worker survives the run, even if its module was not part of the stop order
    for (auto &mod : modOrder.start)
        mod->setWorkerHolder(nullptr);

    if (d->saveInternal) {
        emitStatusMessage(QStringLiteral("Finalizing internal dataset..."));
        for (auto &tsw : d->internalTSyncWriters.values())
            tsw->close();
    }

    std::optional<qint64> bytesWritten;
    if (initSuccessful) {
        finalizeExperimentMetadata(storageCollection, finishTimestamp, modOrder.start);
        LOG_INFO(
            d->log,
            "Manifest and additional data saved in {} msec",
            timeDiffToNowMsec(lastPhaseTimepoint).count());
        // we made it: keep the export directory around (the failed-run guard
        // installed at the top of this function would otherwise wipe it).
        failedRunDirCleanup.dismiss();

        // remember how much data this run produced, so we can make a better guess about
        // disk space requirements the next time this project is run
        if (!d->runIsEphemeral && !d->projectMetrics->projectFile().isEmpty()) {
            ProjectRunMetrics metrics;
            metrics.finished = QDateTime::currentDateTime();
            metrics.bytesWritten = directoryTotalSize(exportDirPath);
            metrics.durationSec = finishTimestamp / 1000.0;
            metrics.success = !d->failed;
            d->projectMetrics->recordRun(metrics);
            LOG_INFO(
                d->log,
                "Run produced {} MB of data in {} sec",
                metrics.bytesWritten / 1000 / 1000,
                metrics.durationSec);
            bytesWritten = metrics.bytesWritten;
        }
    }

    // assemble the statistics of this run, now that all module threads are gone
    // and all data has been written
    collectRunStatistics(
        RunStatsCollectInput{
            .modOrder = modOrder,
            .threadedModules = threadedModules,
            .dThreads = dThreads,
            .evThreads = evThreads,
            .eventModules = eventModules,
            .pendingAtStop = pendingAtStop,
            .baseline = statsBaseline,
            .runId = storageCollection->collectionId(),
            .exportDirPath = exportDirPath,
            .attemptStarted = runAttemptStarted,
            .finishTimestampMsec = finishTimestamp,
            .bytesWritten = bytesWritten,
            .cpuCoreCount = cpuCoreCount,
            .cpuPhysicalCoreCount = SysInfo::get()->cpuPhysicalCoreCount(),
        });

    // ensure main thread CPU affinity is cleared
    thread_clear_affinity(pthread_self());

    // it is safe now to send any error message that we previously deferred
    // to external, possibly blocking, error handlers
    for (const auto &errorDetail : d->pendingErrors)
        emit runFailed(errorDetail.first, errorDetail.second);
    d->pendingErrors.clear();

    // increase counter of successful runs
    if (!d->failed)
        d->runCount++;

    // Run the order-sensitive cleanup guards now, before broadcastStop/runStopped
    // are emitted. Slots connected to runStopped (e.g. MainWindow::shutdown() ->
    // removeAllModules()) read d->active and expect input ports to be unsuspended,
    // so this state must be settled before any listener observes the signal.
    inactivePortsResume.commit();
    sleepInhibitorCleanup.commit();
    mainThreadNicenessCleanup.commit();
    engineActiveCleanup.commit();

#ifdef SY_HAS_LSAN
    // Trigger an explicit LSan report now that all module threads are joined and
    // all data structures have been cleaned up.  Running this here (rather than
    // relying on the at-exit check) surfaces inter-run leaks before Python / Qt
    // global state pollution makes them impossible to distinguish.
    __lsan_do_recoverable_leak_check();
#endif

    // broadcast stop to network listeners
    d->netCtl->broadcastStop(storageCollection->collectionId(), !d->failed);

    // hand memory this run freed back to the OS, so a large backlog or working set does
    // not stay resident now that the recording is over (all module threads are joined)
    releaseUnusedMemory();

    // tell listeners that we are stopped now
    Q_EMIT runStopped();

    emitStatusMessage(QStringLiteral("Ready."));
    return true;
}

void Engine::stop()
{
    d->running = false;
    d->stopRequested = true;
}

std::shared_ptr<const RunStatistics> Engine::lastRunStatistics() const
{
    return d->lastRunStats;
}

void Engine::setRunStatisticsOutputFile(const QString &path)
{
    d->runStatsOutputFile = path;
}

QString Engine::runStatisticsOutputFile() const
{
    return d->runStatsOutputFile;
}

Engine::RunStatsBaseline Engine::captureRunStatsBaseline(const QList<AbstractModule *> &activeModules) const
{
    RunStatsBaseline b;
    b.wallTime = QDateTime::currentDateTime();
    b.monotonicTime = currentTimePoint();
    b.process = captureProcessUsage();
    b.mainThread = captureCurrentThreadUsage();

    for (auto mod : activeModules) {
        auto mlinkMod = qobject_cast<MLinkModule *>(mod);
        if (mlinkMod == nullptr)
            continue;
        const auto pid = mlinkMod->workerProcessId();
        if (pid <= 0)
            continue;
        if (const auto usage = readProcessUsage(pid))
            b.workers.insert(mod, *usage);
    }

    return b;
}

void Engine::collectRunStatistics(const RunStatsCollectInput &in)
{
    auto stats = std::make_shared<RunStatistics>();

    // the baseline is only taken once preparation succeeded (otherwise usage deltas don't mean anything)
    const bool haveBaseline = in.baseline.process.has_value();
    if (d->timer->isStarted())
        stats->started = QDateTime::fromStdTimePoint(
                             std::chrono::time_point_cast<std::chrono::milliseconds>(d->timer->startWallTime()))
                             .toLocalTime();
    else
        stats->started = in.attemptStarted;
    stats->runId = QString::fromStdString(in.runId.toHex());
    stats->experimentId = d->experimentIdFinal;
    stats->exportDir = in.exportDirPath;
    stats->ephemeral = d->runIsEphemeral;
    stats->failed = d->failed;
    stats->failReason = d->runFailedReason;
    stats->durationSec = static_cast<double>(in.finishTimestampMsec) / 1000.0;
    if (haveBaseline)
        stats->usageWindowSec = static_cast<double>(timeDiffToNowMsec(in.baseline.monotonicTime).count()) / 1000.0;
    stats->cpuCoreCount = in.cpuCoreCount;
    stats->cpuPhysicalCoreCount = in.cpuPhysicalCoreCount;
    stats->priorityBudget = d->gconf->defaultRtKitThreadsMax();
    if (in.bytesWritten.has_value())
        stats->bytesWritten = in.bytesWritten.value();
    else
        stats->bytesWritten = directoryTotalSize(in.exportDirPath);

    // process-level usage
    if (const auto now = captureProcessUsage()) {
        stats->peakRssKiB = now->peakRssKiB;
        if (haveBaseline)
            stats->process = now->diff(*in.baseline.process);
    }
    if (const auto now = captureCurrentThreadUsage(); now && in.baseline.mainThread)
        stats->mainThread = now->diff(*in.baseline.mainThread);

    // per-module error messages, as far as we know them
    QHash<AbstractModule *, QString> modErrors;
    for (const auto &err : d->pendingErrors) {
        if (err.first != nullptr)
            modErrors.insert(err.first, err.second);
    }

    // a raised priority is either realtime scheduling or a negative nice value
    const auto elevationRequested = [](bool realtime, int niceness) {
        return realtime || niceness < 0;
    };

    // event threads and which module ran on which
    QHash<AbstractModule *, QString> modEventThreadKey;
    for (auto it = in.eventModules.constBegin(); it != in.eventModules.constEnd(); ++it) {
        EventThreadRunStats ets;
        ets.key = it.key();
        for (auto mod : it.value()) {
            ets.moduleNames << mod->name();
            modEventThreadKey.insert(mod, it.key());
        }
        const auto evThread = in.evThreads.value(it.key());
        if (evThread) {
            ets.realtimeRequested = evThread->realtimeRequested();
            ets.niceness = evThread->niceness();
            ets.priorityApplied = evThread->priorityApplied();
            ets.thread = evThread->threadUsage();
            stats->threadsTotal++;
            if (ets.priorityApplied && elevationRequested(ets.realtimeRequested, ets.niceness))
                stats->threadsElevated++;
        }
        stats->eventThreads.append(ets);
    }

    // modules
    for (auto mod : in.modOrder.start) {
        ModuleRunStats ms;
        ms.id = mod->id();
        ms.name = mod->name();
        ms.driver = mod->driver();
        ms.finalState = mod->state();
        ms.eventThreadKey = modEventThreadKey.value(mod);
        ms.errorMessage = modErrors.value(mod);
        ms.moduleStats = mod->runStatistics();
        ms.realtimeRequested = mod->isRealtimeApproved();
        ms.niceness = mod->defaultThreadNiceness();
        const bool priorityRequested = ms.realtimeRequested || ms.niceness != 0;

        auto mlinkMod = qobject_cast<MLinkModule *>(mod);

        // modules on an event thread share the fate of that thread
        if (const auto evThread = in.evThreads.value(ms.eventThreadKey); evThread && priorityRequested)
            ms.priorityApplied = evThread->priorityApplied();

        const auto tIdx = in.threadedModules.indexOf(mod);
        if (tIdx >= 0 && static_cast<size_t>(tIdx) < in.dThreads.size() && in.dThreads[tIdx] != nullptr) {
            const auto &thread = in.dThreads[tIdx];
            ms.cpuAffinity = thread->details().cpuAffinity;
            if (thread->joined())
                ms.thread = thread->threadUsage();
            stats->threadsTotal++;

            // the in-process thread of an out-of-process module only relays data and is never elevated
            if (mlinkMod == nullptr && priorityRequested) {
                ms.priorityApplied = thread->priorityApplied();
                if (thread->priorityApplied() && elevationRequested(ms.realtimeRequested, ms.niceness))
                    stats->threadsElevated++;
            }
        }

        if (mlinkMod != nullptr) {
            ms.outOfProcess = true;

            // The worker elevates itself, so we look at how it was actually scheduled. If we could
            // not find that out, we assume the request worked, as it still used up priority budget.
            auto schedInfo = mlinkMod->lastWorkerSchedInfo();
            if (!schedInfo && mlinkMod->workerProcessId() > 0)
                schedInfo = readProcessSchedInfo(mlinkMod->workerProcessId());
            if (schedInfo && priorityRequested)
                ms.priorityApplied = ms.realtimeRequested ? schedInfo->realtime : schedInfo->minNiceness <= ms.niceness;
            if (elevationRequested(ms.realtimeRequested, ms.niceness) && ms.priorityApplied.value_or(true))
                stats->threadsElevated++;

            // the module recorded its worker's usage when it was stopped (transient workers
            // are gone by now); fall back to a live read if that did not happen for some reason
            auto usage = mlinkMod->lastWorkerUsage();
            if (!usage && mlinkMod->workerProcessId() > 0)
                usage = readProcessUsage(mlinkMod->workerProcessId());
            if (usage) {
                ms.workerPid = usage->tid;
                const auto baseline = in.baseline.workers.constFind(mod);
                if (baseline != in.baseline.workers.constEnd() && baseline->tid == usage->tid)
                    ms.worker = usage->diff(*baseline);
                else if (haveBaseline)
                    ms.worker = usage; // worker was (re)started during the run, all its usage belongs to it
                // without any baseline the run never started, and the totals would be meaningless
            }
        }

        stats->modules.append(ms);
    }

    // connections
    // monitoring has been stopped by the time we get here, use its final snapshot
    QHash<VariantStreamSubscription *, const EngineResourceMonitorData::SubscriptionBufferWatchData *> monitored;
    for (const auto &msd : d->monitoring->lastRunSubscriptions)
        monitored.insert(msd.sub, &msd);
    for (auto mod : in.modOrder.start) {
        const auto mlinkMod = qobject_cast<MLinkModule *>(mod);
        for (const auto &iport : mod->inPorts()) {
            if (!iport->hasSubscription())
                continue;
            const auto sub = iport->subscriptionVar();
            const auto outPort = iport->outPort();

            ConnectionRunStats cs;
            cs.dstModule = mod->name();
            cs.dstPort = iport->id();
            cs.dataType = iport->dataTypeName();
            if (outPort != nullptr) {
                cs.srcModule = outPort->owner() != nullptr ? outPort->owner()->name() : QString();
                cs.srcPort = outPort->id();
            }
            // data between two out-of-process modules flows worker-to-worker,
            // the in-process subscription is drained and suspended and never sees it
            cs.directIpc = mlinkMod != nullptr && outPort != nullptr
                           && qobject_cast<MLinkModule *>(outPort->owner()) != nullptr;
            cs.itemsReceived = sub->receivedCount();
            // the end-of-stream marker the producer emplaces on stop is not lost data
            const auto pending = in.pendingAtStop.value(iport.get(), 0);
            cs.pendingAtStop = pending > 0 ? pending - 1 : 0;
            const auto msd = monitored.value(sub.get(), nullptr);
            if (msd != nullptr) {
                cs.peakPending = std::max<size_t>(msd->peakPendingCount, cs.pendingAtStop);
                cs.maxHeat = msd->maxHeat;
            } else {
                cs.peakPending = cs.pendingAtStop;
            }
            stats->connections.append(cs);
        }
    }

    // system context
    stats->system.insert(QStringLiteral("CPU"), d->sysInfo->cpu0ModelName());
    stats->system.insert(
        QStringLiteral("CPU cores"),
        QStringLiteral("%1 logical, %2 physical").arg(d->sysInfo->cpuCount()).arg(d->sysInfo->cpuPhysicalCoreCount()));
    stats->system.insert(QStringLiteral("CPU governor"), d->sysInfo->cpuGovernorInfo());
    stats->system.insert(QStringLiteral("Clocksource"), d->sysInfo->currentClocksource());
    stats->system.insert(QStringLiteral("Kernel"), d->sysInfo->kernelInfo());
    stats->system.insert(QStringLiteral("OS"), d->sysInfo->prettyOSName());
    stats->system.insert(
        QStringLiteral("Sandbox"),
        d->sysInfo->inFlatpakSandbox() ? QStringLiteral("Flatpak") : QStringLiteral("none"));
    stats->system.insert(
        QStringLiteral("RtKit max. RT priority"),
        QString::number(d->sysInfo->rtkitMaxRealtimePriority()));
    stats->system.insert(QStringLiteral("Syntalos"), d->sysInfo->syntalosVersion());

    d->lastRunStats = stats;

    if (!d->runStatsOutputFile.isEmpty()) {
        if (const auto res = stats->saveJson(d->runStatsOutputFile); res)
            LOG_INFO(d->log, "Run statistics written to {}", d->runStatsOutputFile);
        else
            LOG_ERROR(d->log, "Unable to write run statistics to {}: {}", d->runStatsOutputFile, res.error());
    }
}

void Engine::onModuleError(const QString &message)
{
    auto mod = qobject_cast<AbstractModule *>(sender());
    bool stopOnFailure = true;
    if (mod != nullptr) {
        mod->setState(ModuleState::ERROR);
        d->runFailedReason = QStringLiteral("%1(%2): %3").arg(mod->id(), mod->name(), message);
        stopOnFailure = mod->modifiers().testFlag(ModuleModifier::STOP_ON_FAILURE);
    } else {
        d->runFailedReason = message;
    }

    // notify listeners immediately, this must never block or show modal UI
    Q_EMIT moduleFailed(mod, message, stopOnFailure);

    const bool wasRunning = d->running;
    if (stopOnFailure) {
        d->failed = true;
        d->running = false;
    }

    // If we were running, defer message emission: We first need to terminate all modules
    // to ensure that a modal error message (which may be created when this event is received)
    // doesn't lock up the main thread and any other module's drawing buffers run full.
    // If we are not supposed to stop on this module failing, we also just add the error
    // to the pending errors list.
    if (wasRunning || !stopOnFailure)
        d->pendingErrors.append(qMakePair(mod, message));
    else
        Q_EMIT runFailed(mod, message);
}

void Engine::onSynchronizerDetailsChanged(const std::string &id, const TimeSyncStrategies &, const microseconds_t &)
{
    if (!d->saveInternal)
        return;
    if (d->internalTSyncWriters.value(id).get() != nullptr)
        return;
    QString modId;
    auto mod = qobject_cast<AbstractModule *>(sender());
    if (mod != nullptr)
        modId = mod->id();

    auto ds = std::make_shared<EDLDataset>();
    // the dataset has no path yet, so this can not actually fail - but do not stay silent if it ever does
    const auto dsNameRes = ds->setName(std::format("{}-{}", modId.toStdString(), id));
    if (!dsNameRes)
        LOG_WARNING(d->log, "Unable to name internal timesync dataset: {}", dsNameRes.error());
    d->edlInternalData->addChild(ds);

    auto tsw = std::make_shared<TimeSyncFileWriter>();
    tsw->setFileName(ds->setDataFile("offsets.tsync"));
    tsw->setTimeUnits(TSyncFileTimeUnit::MICROSECONDS, TSyncFileTimeUnit::MICROSECONDS);
    tsw->setTimeDataTypes(TSyncFileDataType::INT64, TSyncFileDataType::INT64);
    tsw->setTimeNames("approx-master-time", "sync-offset");
    tsw->open(
        QStringLiteral("SyntalosInternal::%1_%2").arg(modId, mod->name().simplified()).toStdString(),
        ds->collectionId());
    d->internalTSyncWriters[id] = tsw;
}

void Engine::onSynchronizerOffsetChanged(const std::string &id, const microseconds_t &currentOffset)
{
    if (!d->saveInternal)
        return;

    auto tsw = d->internalTSyncWriters.value(id);
    if (tsw == nullptr)
        return;

    tsw->writeTimes(d->timer->timeSinceStartUsec(), currentOffset);
}
