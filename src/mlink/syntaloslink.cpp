/*
 * Copyright (C) 2020-2026 Matthias Klumpp <matthias@tenstral.net>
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

#include "syntaloslink.h"

#include "modconfig.h"
#include <glib.h>
#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstring>
#include <mutex>
#include <ranges>
#include <set>
#include <cstdio>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/prctl.h>
#include <unistd.h>
#include <iox2/iceoryx2.hpp>

#include "mlink/ipc-types-private.h"
#include "mlink/ipc-iox-private.h"
#include "datactl/datatypes.h"
#include "datactl/priv/rtkit.h"
#include "datactl/priv/cpuaffinity.h"
#include "datactl/logging.h"
#include "datactl/timesync.h"

using namespace Syntalos;
using namespace Syntalos::ipc;

namespace
{

constexpr int MAIN_CONTEXT_MAX_ITER_PER_TICK = 32;

void iterateDefaultMainContextNonBlocking()
{
    // keep timers and other GLib sources responsive without starving IPC handling
    auto *const mainContext = g_main_context_default();
    if (!mainContext)
        return;

    for (int i = 0; i < MAIN_CONTEXT_MAX_ITER_PER_TICK; ++i) {
        if (!g_main_context_iteration(mainContext, FALSE))
            break;
    }
}

constexpr int TERM_SIGNALS[] = {SIGINT, SIGTERM};

// Readable once this process was asked to terminate. A signal handler can only
// reach global state, so the descriptor is shared by all links and never closed.
std::atomic<int> g_termSignalFd{-1};
std::atomic<pid_t> g_termSignalFdOwner{0};
std::atomic<bool> g_termSignalReceived{false};
struct sigaction g_prevTermActions[std::size(TERM_SIGNALS)];

void termSignalHandler(int signum, siginfo_t *info, void *context)
{
    const int savedErrno = errno;

    g_termSignalReceived.store(true);
    // a forked child shares the descriptor with us, but its signals are not ours
    if (getpid() == g_termSignalFdOwner.load()) {
        const uint64_t one = 1;
        [[maybe_unused]] const auto ret = ::write(g_termSignalFd.load(), &one, sizeof(one));
    }

    // iceoryx2 still has to learn about the signal, to interrupt a blocking wait
    for (size_t i = 0; i < std::size(TERM_SIGNALS); i++) {
        if (TERM_SIGNALS[i] != signum)
            continue;
        const auto &prev = g_prevTermActions[i];
        if (prev.sa_flags & SA_SIGINFO) {
            if (prev.sa_sigaction)
                prev.sa_sigaction(signum, info, context);
        } else if (prev.sa_handler != SIG_DFL && prev.sa_handler != SIG_IGN) {
            prev.sa_handler(signum);
        }
    }

    errno = savedErrno;
}

} // namespace

namespace Syntalos
{

SY_DEFINE_LOG_CATEGORY(logSyLink, "sylink");

/**
 * Descriptor that becomes readable when a termination signal arrives, or -1 on failure.
 *
 * The WaitSet only reports a termination request to somebody who waits on it, which
 * an external event loop that watches SyntalosLink::eventFd() does not do.
 */
static int termSignalFd()
{
    static std::once_flag once;
    std::call_once(once, [] {
        const int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (fd < 0) {
            SY_LOG_ERROR(logSyLink, "Failed to create eventfd for termination signals: {}", strerror(errno));
            return;
        }
        g_termSignalFd.store(fd);
        g_termSignalFdOwner.store(getpid());

        // iceoryx2 would otherwise replace our handlers the first time it is used
        initIoxSignalHandlers();
        for (size_t i = 0; i < std::size(TERM_SIGNALS); i++) {
            auto &prev = g_prevTermActions[i];
            sigaction(TERM_SIGNALS[i], nullptr, &prev);

            // we only add to what the previous handler does, so we keep its settings
            struct sigaction sa = {};
            sa.sa_sigaction = termSignalHandler;
            sa.sa_mask = prev.sa_mask;
            sa.sa_flags = (prev.sa_flags & SA_RESTART) | SA_SIGINFO;
            if (sigaction(TERM_SIGNALS[i], &sa, nullptr) != 0)
                SY_LOG_ERROR(
                    logSyLink,
                    "Failed to install handler for SIG{}: {}",
                    sigabbrev_np(TERM_SIGNALS[i]),
                    strerror(errno));
        }
    });

    return g_termSignalFd.load();
}

/**
 * Safely receive from a subscriber on the client.
 * Returns the inner optional (empty = no data available) and logs a warning
 * instead of crashing when the receive itself fails.
 */
template<typename Sub>
static auto safeReceive(Sub &sub) -> std::remove_cvref_t<decltype(sub.receive().value())>
{
    auto result = sub.receive();
    if (!result.has_value()) {
        SY_LOG_ERROR(logSyLink, "Client IPC receive failed: {}", iox2::bb::into<const char *>(result.error()));
        return {};
    }
    return std::move(result).value();
}

static std::string getenvSafe(const char *name)
{
    if (const char *value = std::getenv(name))
        return value;
    return {};
}

std::unique_ptr<SyntalosLink> initSyntalosModuleLink(const ModuleInitOptions &optn)
{
    // we should obtain the PID of Syntalos here
    pid_t parentPid = getppid();

    std::string syModuleId = getenvSafe("SYNTALOS_MODULE_ID");
    if (syModuleId.empty() || syModuleId.length() < 2)
        throw std::runtime_error("This module was not run by Syntalos, can not continue!");

    // Our stdout is a pipe to Syntalos, which the C library would buffer in big blocks. Have every line
    // sent on its own, so it shows up in the log when it is written and in order with stderr.
    setvbuf(stdout, nullptr, _IOLBF, 0);

    // set the process name to the instance ID, to simplify identification in process trees
    if (optn.renameThread) {
        // PR_SET_NAME allows max 16 bytes including terminating NUL
        const auto procName = syModuleId.substr(0, 15);
        prctl(PR_SET_NAME, procName.c_str(), 0, 0, 0);
        std::ofstream("/proc/self/comm") << procName;
    }

    // set up stream data type mapping, if it hasn't been initialized yet
    registerStreamMetaTypes();

    // set IOX log level
    auto verboseLevel = getenvSafe("SY_VERBOSE");
    if (verboseLevel == "1")
        iox2::set_log_level(iox2::LogLevel::Debug);
    else
        iox2::set_log_level(iox2::LogLevel::Info);

    // ensure we (try to) die if Syntalos, our parent, dies
    prctl(PR_SET_PDEATHSIG, SIGTERM);

    // race check: parent may have died before prctl().
    if (getppid() != parentPid) {
        raise(SIGTERM);
    }

    return std::unique_ptr<SyntalosLink>(new SyntalosLink(syModuleId));
}

/**
 * Reference for a module input port
 */
class InputPortInfo::Private
{
public:
    explicit Private(const InputPortChangeRequest &pc)
        : index(0),
          connected(false),
          id(pc.id),
          title(pc.title),
          dataTypeId(pc.dataTypeId),
          sourceTypeId(0),
          metadata(pc.metadata),
          throttleItemsPerSec(0)
    {
    }

    int index;
    bool connected;
    std::optional<SySubscriber> ioxSub;
    std::optional<IoxWaitSetGuard> ioxGuard;

    std::string id;
    std::string title;
    int dataTypeId;
    int sourceTypeId;
    MetaStringMap metadata;

    NewDataRawFn newDataRawCb;
    NewDataFn newDataCb;
    uint throttleItemsPerSec;
    std::chrono::steady_clock::time_point lastItemTime{};
    bool dormant{false};

    /**
     * Check whether an item that arrives now is within the rate limit of the port.
     */
    bool acceptItemNow()
    {
        if (throttleItemsPerSec == 0)
            return true;
        const auto now = std::chrono::steady_clock::now();
        if (now - lastItemTime < std::chrono::microseconds(1000 * 1000 / throttleItemsPerSec))
            return false;
        lastItemTime = now;
        return true;
    }
};

InputPortInfo::InputPortInfo(const InputPortChangeRequest &pc)
    : d(new InputPortInfo::Private(pc))
{
}

std::string InputPortInfo::id() const
{
    return d->id;
}

int InputPortInfo::dataTypeId() const
{
    return d->dataTypeId;
}

int InputPortInfo::sourceTypeId() const
{
    return d->sourceTypeId;
}

std::string InputPortInfo::title() const
{
    return d->title;
}

/**
 * Resolve the variant (typed) callback into a per-sample raw callback once, using
 * the recorded source-on-wire type ID and the declared input type ID. Compatible
 * stream type castings are applied here.
 *
 * Port has to be connected (sourceTypeId != 0) and d.newDataCb should be set.
 */
void resolveTypedNewDataCallback(InputPortInfo *iport)
{
    const int srcId = iport->d->sourceTypeId;
    const int dstId = iport->d->dataTypeId;
    NewDataFn *varCbPtr = &iport->d->newDataCb;
    NewDataRawFn resolved;

    if (srcId == dstId) {
        forEachStreamType([&](auto tag) {
            using T = typename decltype(tag)::type;
            if (T::staticTypeId() != dstId)
                return false;
            resolved = [varCbPtr](const void *data, size_t size) {
                T value = T::fromMemory(data, size);
                (*varCbPtr)(value);
            };
            return true;
        });
    } else {
        forEachStreamType([&](auto fromTag) {
            using From = typename decltype(fromTag)::type;
            if (From::staticTypeId() != srcId)
                return false;
            return forEachStreamType([&](auto toTag) {
                using To = typename decltype(toTag)::type;
                if constexpr (!std::same_as<From, To> && std::constructible_from<To, From>) {
                    if (To::staticTypeId() != dstId)
                        return false;
                    resolved = [varCbPtr](const void *data, size_t size) {
                        To value(From::fromMemory(data, size));
                        (*varCbPtr)(value);
                    };
                    return true;
                } else {
                    return false;
                }
            });
        });
    }

    if (resolved) {
        iport->d->newDataRawCb = std::move(resolved);
    } else {
        SY_LOG_ERROR(
            logSyLink,
            "Cannot resolve conversion from wire type {} to declared input type {} on port {}",
            srcId,
            dstId,
            iport->d->id);
    }
}

void InputPortInfo::setNewDataRawCallback(NewDataRawFn callback)
{
    d->newDataRawCb = std::move(callback);
}

void InputPortInfo::setNewDataCallback(NewDataFn callback)
{
    d->newDataCb = std::move(callback);
    if (!d->newDataCb) {
        // Clearing the variant callback also invalidates any raw callback we resolved
        // from it (that closure holds a pointer to newDataCb).
        d->newDataRawCb = nullptr;
        return;
    }

    // If the port is already connected (source type known), resolve right away!
    if (d->sourceTypeId != 0)
        resolveTypedNewDataCallback(this);
}

void InputPortInfo::setThrottleItemsPerSec(uint itemsPerSec)
{
    d->throttleItemsPerSec = itemsPerSec;
}

bool InputPortInfo::isDormant() const
{
    return d->dormant;
}

std::optional<MetaValue> InputPortInfo::metadataValue(const std::string &key) const
{
    return d->metadata.value(key);
}

MetaValue InputPortInfo::metadataValueOr(const std::string &key, const MetaValue &defaultVal) const
{
    const auto val = d->metadata.value(key);
    if (val.has_value())
        return *val;
    return defaultVal;
}

MetaStringMap InputPortInfo::metadata() const
{
    return d->metadata;
}

/**
 * Reference for a module output port
 */
class OutputPortInfo::Private
{
public:
    explicit Private(const OutputPortChangeRequest &pc)
        : index(0),
          connected(false),
          id(pc.id),
          title(pc.title),
          dataTypeId(pc.dataTypeId),
          metadata(pc.metadata)
    {
    }

    int index;
    bool connected;
    std::optional<SyPublisher> ioxPub;
    std::optional<IoxWaitSetGuard> ioxGuard;

    std::string id;
    std::string title;
    int dataTypeId;
    MetaStringMap metadata;

    bool dormant{false};          // the port emits no data in the current run
    bool dormantAnnounced{false}; // the dormant state Syntalos was last told about
    bool dormantDropWarned{false};

    // utilized to reuse allocated memory when sending data, to prevent fragmentation
    ByteVector outBuffer;

    [[nodiscard]] std::string ipcChannelId() const
    {
        return "o/" + id;
    }
};

OutputPortInfo::OutputPortInfo(const OutputPortChangeRequest &pc)
    : d(new OutputPortInfo::Private(pc))
{
}

std::string OutputPortInfo::id() const
{
    return d->id;
}

int OutputPortInfo::dataTypeId() const
{
    return d->dataTypeId;
}

void OutputPortInfo::setMetadataValue(const std::string &key, const MetaValue &value)
{
    d->metadata[key] = value;
}

void OutputPortInfo::setMetadata(const MetaStringMap &metadata)
{
    d->metadata = metadata;
}

void OutputPortInfo::setDormant(bool dormant)
{
    d->dormant = dormant;
}

bool OutputPortInfo::isDormant() const
{
    return d->dormant;
}

class SyntalosLink::Private
{
public:
    Private(const std::string &instanceId)
        : modId(instanceId),
          state(ModuleState::UNKNOWN),
          maxRTPriority(0),
          syTimer(),
          shutdownPending(false)
    {
        // make a new node for this module
        node.emplace(makeIoxNode(modId));

        // interfaces
        pubError.emplace(makeTypedPublisher<ErrorEvent>(*node, svcName(ERROR_CHANNEL_ID)));
        pubState.emplace(makeTypedPublisher<StateChangeEvent>(*node, svcName(STATE_CHANNEL_ID)));
        pubStatusMsg.emplace(makeTypedPublisher<StatusMessageEvent>(*node, svcName(STATUS_MESSAGE_CHANNEL_ID)));
        pubSyncDetails.emplace(makeTypedPublisher<SyncDetailsEvent>(*node, svcName(SYNC_DETAILS_CHANNEL_ID)));
        pubSyncOffset.emplace(makeTypedPublisher<SyncOffsetEvent>(*node, svcName(SYNC_OFFSET_CHANNEL_ID)));

        cltInPortChange.emplace(makeSliceClient(*node, svcName(IN_PORT_CHANGE_CHANNEL_ID)));
        cltOutPortChange.emplace(makeSliceClient(*node, svcName(OUT_PORT_CHANGE_CHANNEL_ID)));
        cltEdlReserve.emplace(makeSliceClient<IoxByteSlice>(*node, svcName(EDL_RESERVE_CALL_ID)));

        srvApiVersion.emplace(
            makeTypedServer<ApiVersionRequest, ApiVersionResponse>(*node, svcName(API_VERSION_CALL_ID)));
        srvSetNiceness.emplace(makeTypedServer<SetNicenessRequest, DoneResponse>(*node, svcName(SET_NICENESS_CALL_ID)));
        srvSetMaxRTPriority.emplace(
            makeTypedServer<SetMaxRealtimePriority, DoneResponse>(*node, svcName(SET_MAX_RT_PRIORITY_CALL_ID)));
        srvSetCPUAffinity.emplace(
            makeTypedServer<SetCPUAffinityRequest, DoneResponse>(*node, svcName(SET_CPU_AFFINITY_CALL_ID)));
        srvConnectIPort.emplace(
            makeTypedServer<ConnectInputRequest, DoneResponse>(*node, svcName(CONNECT_INPUT_CALL_ID)));
        srvStart.emplace(makeTypedServer<StartRequest, DoneResponse>(*node, svcName(START_CALL_ID)));
        srvStop.emplace(makeTypedServer<StopRequest, DoneResponse>(*node, svcName(STOP_CALL_ID)));
        srvShutdown.emplace(makeTypedServer<ShutdownRequest, DoneResponse>(*node, svcName(SHUTDOWN_CALL_ID)));
        srvShowDisplay.emplace(makeTypedServer<ShowDisplayRequest, DoneResponse>(*node, svcName(SHOW_DISPLAY_CALL_ID)));
        srvShowSettings.emplace(
            makeTypedServer<ShowSettingsRequest, DoneResponse>(*node, svcName(SHOW_SETTINGS_CALL_ID)));
        srvLoadScript.emplace(makeSliceServer(*node, svcName(LOAD_SCRIPT_CALL_ID)));
        srvSetPortsPreset.emplace(makeSliceServer(*node, svcName(SET_PORTS_PRESET_CALL_ID)));
        srvUpdateIPortMetadata.emplace(makeSliceServer(*node, svcName(IN_PORT_UPDATE_METADATA_ID)));
        srvSaveSettings.emplace(makeSliceServer<IoxByteSlice>(*node, svcName(SAVE_SETTINGS_CALL_ID)));
        srvLoadSettings.emplace(makeSliceServer(*node, svcName(LOAD_SETTINGS_CALL_ID)));
        srvPrepareRun.emplace(makeSliceServer(*node, svcName(PREPARE_RUN_CALL_ID)));
        srvSetModuleName.emplace(makeSliceServer(*node, svcName(SET_MODULE_NAME_CALL_ID)));

        // control event notifications
        masterCtlEventListener.emplace(makeEventListener(*node, svcName(MASTER_CTL_EVENT_ID)));
        ctlEventNotifier.emplace(makeEventNotifier(*node, svcName(WORKER_CTL_EVENT_ID)));

        // wakes up the link thread when another thread posts a function for it
        const int efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (efd < 0)
            throw std::runtime_error(std::format("Failed to create eventfd for the link thread: {}", strerror(errno)));
        auto maybeFd = iox2::FileDescriptor::create_owning(efd);
        if (!maybeFd.has_value()) {
            ::close(efd);
            throw std::runtime_error("Failed to wrap eventfd for the link thread.");
        }
        postEventFdNum = efd;
        postEventFd.emplace(std::move(maybeFd).value());

        // lets an external event loop wait for everything the WaitSet waits for
        epollFd = epoll_create1(EPOLL_CLOEXEC);
        if (epollFd < 0)
            throw std::runtime_error(std::format("Failed to create epoll instance for the link: {}", strerror(errno)));
        watchFd(postEventFdNum);
        if (const int fd = termSignalFd(); fd >= 0)
            watchFd(fd);

        // what we hand out is a second epoll instance around the first one,
        // so we can hide all events at once while the link is serviced
        linkEventFd = epoll_create1(EPOLL_CLOEXEC);
        if (linkEventFd < 0)
            throw std::runtime_error(std::format("Failed to create epoll instance for the link: {}", strerror(errno)));
        epoll_event ev{};
        ev.events = EPOLLIN;
        ev.data.fd = epollFd;
        if (epoll_ctl(linkEventFd, EPOLL_CTL_ADD, epollFd, &ev) < 0)
            throw std::runtime_error(
                std::format("Failed to set up the event descriptor of the link: {}", strerror(errno)));

        // the WaitSet does not exist yet, the first awaitData() call creates it
        markWaitSetDirty();
    }

    ~Private()
    {
        if (linkEventFd >= 0)
            ::close(linkEventFd);
        if (epollFd >= 0)
            ::close(epollFd);
    }

    /**
     * Marks the link as being serviced for as long as it exists.
     */
    struct ServiceScope {
        explicit ServiceScope(Private &priv)
            : d(priv)
        {
            d.serviceDepth++;
            d.updateEventFdMask();
        }

        ~ServiceScope()
        {
            d.serviceDepth--;
            d.updateEventFdMask();
        }

        ServiceScope(const ServiceScope &) = delete;
        ServiceScope &operator=(const ServiceScope &) = delete;

    private:
        Private &d;
    };

    std::optional<iox2::Node<iox2::ServiceType::Ipc>> node;
    std::string modId;

    // Publishers: Module process -> Syntalos master
    std::optional<IoxPublisher<ErrorEvent>> pubError;
    std::optional<IoxPublisher<StateChangeEvent>> pubState;
    std::optional<IoxPublisher<StatusMessageEvent>> pubStatusMsg;
    std::optional<IoxPublisher<SyncDetailsEvent>> pubSyncDetails;
    std::optional<IoxPublisher<SyncOffsetEvent>> pubSyncOffset;

    // Clients: Module -> Syntalos master
    std::optional<IoxUntypedClient> cltInPortChange;
    std::optional<IoxUntypedClient> cltOutPortChange;
    std::optional<IoxUntypedReqResClient> cltEdlReserve;

    // Servers: Syntalos master -> Module process commands
    std::optional<IoxServer<ApiVersionRequest, ApiVersionResponse>> srvApiVersion;
    std::optional<IoxServer<SetNicenessRequest, DoneResponse>> srvSetNiceness;
    std::optional<IoxServer<SetMaxRealtimePriority, DoneResponse>> srvSetMaxRTPriority;
    std::optional<IoxServer<SetCPUAffinityRequest, DoneResponse>> srvSetCPUAffinity;
    std::optional<IoxServer<ConnectInputRequest, DoneResponse>> srvConnectIPort;
    std::optional<IoxServer<StartRequest, DoneResponse>> srvStart;
    std::optional<IoxServer<StopRequest, DoneResponse>> srvStop;
    std::optional<IoxServer<ShutdownRequest, DoneResponse>> srvShutdown;
    std::optional<IoxUntypedReqServer> srvLoadScript;
    std::optional<IoxUntypedReqServer> srvSetPortsPreset;
    std::optional<IoxUntypedReqServer> srvUpdateIPortMetadata;
    std::optional<IoxUntypedReqResServer> srvSaveSettings;
    std::optional<IoxUntypedReqServer> srvLoadSettings;
    std::optional<IoxUntypedReqServer> srvPrepareRun;
    std::optional<IoxUntypedReqServer> srvSetModuleName;

    std::optional<IoxServer<ShowDisplayRequest, DoneResponse>> srvShowDisplay;
    std::optional<IoxServer<ShowSettingsRequest, DoneResponse>> srvShowSettings;

    // Listens for messages from the server
    std::optional<IoxListener> masterCtlEventListener;

    // Used by us to ping master if we have a message
    std::optional<IoxNotifier> ctlEventNotifier;

    // Functions posted by other threads to run in the link thread, and the eventfd that
    // wakes the link thread up for them. Must outlive the WaitSet and its guards.
    std::mutex postedFnsMutex;
    std::vector<std::function<void()>> postedFns;
    std::optional<iox2::FileDescriptor> postEventFd;
    int postEventFdNum = -1;

    // Mirrors the attachments of the WaitSet, see SyntalosLink::eventFd()
    int epollFd = -1;
    std::vector<int> watchedFds;

    // The descriptor we hand out, it reports the events of epollFd unless they are masked
    int linkEventFd = -1;
    bool eventFdMasked = false;
    // Greater than one if a callback of ours waits for data itself
    int serviceDepth = 0;

    // WaitSet to efficiently wait for messages from master
    std::optional<IoxWaitSet> waitSet;
    std::optional<IoxWaitSetGuard> waitSetCtrlGuard;
    std::optional<IoxWaitSetGuard> waitSetPostGuard;
    bool waitSetDirty = false;
    // Set to true when a Stop command has been processed but input-port subscribers have
    // not yet been dropped. The actual drop is deferred until the current WaitSet iteration
    // finishes so that data events that arrived in the same iteration as Stop are not lost.
    bool inputPortResetPending = false;

    ModuleState state;
    int maxRTPriority;
    std::vector<std::shared_ptr<InputPortInfo>> inPortInfo;
    std::vector<std::shared_ptr<OutputPortInfo>> outPortInfo;
    std::shared_ptr<SyncTimer> syTimer;
    LinkRunInfo runInfo;
    std::string moduleName;
    bool allowAsyncStart = true;

    LoadScriptFn loadScriptCb;
    SaveSettingsFn saveSettingsCb;
    LoadSettingsFn loadSettingsCb;
    PrepareRunFn prepareRunCb;
    StartFn startCb;
    StopFn stopCb;
    ShutdownFn shutdownCb;
    ShowSettingsFn showSettingsCb;
    ShowDisplayFn showDisplayCb;
    ModuleNameChangedFn moduleNameChangedCb;

    bool shutdownPending; /// Set to true if we received a shutdown request and are expected to handle no more events.
    bool stoppingRun = false; /// Set while the stop callback runs, after which the data of the run is complete.

    // the groups of the EDL tree of the current run, which are the only ones we can add units to
    std::set<std::shared_ptr<EDLGroup>> edlRunGroups;

    [[nodiscard]] std::string svcName(const std::string &channel) const
    {
        assert(!modId.empty());
        return makeModuleServiceName(modId, channel);
    }

    /**
     * Notify the master that we have sent something on a control channel.
     */
    void notifyMaster() const
    {
        if (!ctlEventNotifier.has_value()) [[unlikely]] {
            SY_LOG_ERROR(logSyLink, "notifyMaster: Notifier was not initialized, can not notify master!");
            return;
        }

        auto r = ctlEventNotifier->notify();
        if (!r.has_value())
            SY_LOG_ERROR(
                logSyLink,
                "Failed to notify master of control event: {}",
                iox2::bb::into<const char *>(r.error()));
    }

    /**
     * Send a port change to master and block until it replied.
     *
     * Returns an error if the request could not be sent, or if master refused the change.
     */
    auto sendPortChangeData(IoxUntypedClient &clt, const ByteVector &data) -> std::expected<void, std::string>
    {
        auto maybeSlice = clt.loan_slice_uninit(static_cast<uint64_t>(data.size()));
        if (!maybeSlice.has_value()) {
            return std::unexpected(
                std::format(
                    "Failed to loan memory for the request: {}",
                    iox2::bb::into<const char *>(maybeSlice.error())));
        }
        auto rawSlice = std::move(maybeSlice).value();
        std::memmove(rawSlice.payload_mut().data(), data.data(), data.size());
        auto pending = iox2::send(iox2::assume_init(std::move(rawSlice))).value();
        notifyMaster();

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (true) {
            auto response = pending.receive().value();
            if (response.has_value()) {
                if (response->payload().success)
                    return {};
                return std::unexpected(
                    "Syntalos refused the change. Ports can not be added, removed or renamed while a run "
                    "is active, the log of Syntalos has the exact reason.");
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                SY_LOG_ERROR(
                    logSyLink,
                    "Port change acknowledgment from master timed out after 60s - aborting worker.");
                std::abort();
            }
            std::this_thread::sleep_for(std::chrono::microseconds(25));
        }
    }

    /**
     * Send the current state of an input port to master.
     */
    auto sendInputPortUpdate(const std::shared_ptr<InputPortInfo> &iport) -> std::expected<void, std::string>
    {
        InputPortChangeRequest ipc(PortAction::CHANGE);
        ipc.id = iport->id();
        ipc.title = iport->d->title;
        ipc.dataTypeId = iport->d->dataTypeId;
        ipc.metadata = iport->d->metadata;
        ipc.throttleItemsPerSec = iport->d->throttleItemsPerSec;

        const auto iportData = ipc.toBytes();
        return sendPortChangeData(*cltInPortChange, iportData);
    }

    /**
     * Send the current state of an output port to master.
     */
    auto sendOutputPortUpdate(const std::shared_ptr<OutputPortInfo> &oport) -> std::expected<void, std::string>
    {
        OutputPortChangeRequest opc(PortAction::CHANGE);
        opc.id = oport->id();
        opc.title = oport->d->title;
        opc.dataTypeId = oport->dataTypeId();
        opc.metadata = oport->d->metadata;
        opc.dormant = oport->d->dormant;

        const auto oportData = opc.toBytes();
        auto res = sendPortChangeData(*cltOutPortChange, oportData);
        if (res.has_value())
            oport->d->dormantAnnounced = opc.dormant;
        return res;
    }

    /**
     * Send a typed DoneResponse from a typed active request.
     */
    template<typename Req>
    static void replyDone(iox2::ActiveRequest<iox2::ServiceType::Ipc, Req, void, DoneResponse, void> &req, bool success)
    {
        auto maybeResponse = req.loan_uninit();
        if (!maybeResponse.has_value()) {
            SY_LOG_ERROR(
                logSyLink,
                "Failed to loan response for 'done' reply: {}",
                iox2::bb::into<const char *>(maybeResponse.error()));
            return;
        }
        iox2::send(std::move(maybeResponse).value().write_payload(DoneResponse{success})).value();
    }

    /**
     * Send a DoneResponse from a slice active request.
     */
    static void replyDoneSlice(SliceActiveRequest &req, bool success)
    {
        auto maybeResponse = req.loan_uninit();
        if (!maybeResponse.has_value()) {
            SY_LOG_ERROR(
                logSyLink,
                "Failed to loan response for 'done' reply: {}",
                iox2::bb::into<const char *>(maybeResponse.error()));
            return;
        }
        iox2::send(std::move(maybeResponse).value().write_payload(DoneResponse{success})).value();
    }

    /**
     * Forward a synchronizer details-change notification to the master.
     */
    void publishSyncDetails(
        const std::string &id,
        const TimeSyncStrategies &strategies,
        const microseconds_t &tolerance)
    {
        if (!pubSyncDetails.has_value()) [[unlikely]] {
            SY_LOG_ERROR(logSyLink, "publishSyncDetails: publisher not initialized");
            return;
        }
        auto uninit = pubSyncDetails->loan_uninit().value();
        auto &ev = uninit.payload_mut();
        ev.id = iox2::bb::StaticString<64>::from_utf8_null_terminated_unchecked_truncated(id.c_str(), id.size());
        ev.strategies = static_cast<int32_t>(strategies.toInt());
        ev.toleranceUsec = tolerance.count();
        iox2::send(iox2::assume_init(std::move(uninit))).value();
        notifyMaster();
    }

    /**
     * Forward a synchronizer offset-change notification to the master.
     */
    void publishSyncOffset(const std::string &id, const microseconds_t &currentOffset)
    {
        if (!pubSyncOffset.has_value()) [[unlikely]] {
            SY_LOG_ERROR(logSyLink, "publishSyncOffset: publisher not initialized");
            return;
        }
        auto uninit = pubSyncOffset->loan_uninit().value();
        auto &ev = uninit.payload_mut();
        ev.id = iox2::bb::StaticString<64>::from_utf8_null_terminated_unchecked_truncated(id.c_str(), id.size());
        ev.offsetUsec = currentOffset.count();
        iox2::send(iox2::assume_init(std::move(uninit))).value();
        notifyMaster();
    }

    /**
     * Wake up whoever waits for the link, in awaitData() or on the event fd.
     */
    void wakeUp() const
    {
        // this can only fail if the counter would overflow, which it won't,
        // since the link thread resets it every time it wakes up
        const uint64_t one = 1;
        while (::write(postEventFdNum, &one, sizeof(one)) < 0 && errno == EINTR) {
        }
    }

    /**
     * Request a rebuild of the WaitSet before the link waits the next time.
     */
    void markWaitSetDirty()
    {
        waitSetDirty = true;

        // an external event loop only learns about new file descriptors once
        // the WaitSet was rebuilt, so it has to call into the link again
        wakeUp();
    }

    /**
     * Hide the events of the link from an external event loop while they are taken care of.
     *
     * A callback of ours may run that event loop (a modal dialog, processEvents()), which must
     * neither call into the link again nor spin on a descriptor that can not be serviced yet.
     */
    void updateEventFdMask()
    {
        // A pending shutdown is reported for as long as the link exists, no matter who noticed it,
        // so the owner of the event loop learns about it even if it was not the one who called us.
        // Nothing reads the descriptor anymore from here on.
        if (shutdownPending && serviceDepth == 0)
            wakeUp();

        const bool mask = serviceDepth > 0;
        if (mask == eventFdMasked)
            return;

        epoll_event ev{};
        ev.events = mask ? 0U : static_cast<uint32_t>(EPOLLIN);
        ev.data.fd = epollFd;
        if (epoll_ctl(linkEventFd, EPOLL_CTL_MOD, epollFd, &ev) < 0) {
            SY_LOG_ERROR(logSyLink, "Failed to update the event descriptor of the link: {}", strerror(errno));
            return;
        }
        eventFdMasked = mask;
    }

    /**
     * Save the EDL subtree of the current run, and forget about it.
     *
     * Its groups belong to Syntalos, so only the datasets we created are written.
     * If the run was not stopped properly, their data may be incomplete, so their
     * metadata stays provisional and can be completed afterwards.
     */
    std::expected<void, std::string> finishRunEdl(bool runStopped)
    {
        if (!runInfo.rootGroup)
            return {};

        auto r = runStopped ? runInfo.rootGroup->save() : runInfo.rootGroup->saveProvisional();
        runInfo.rootGroup.reset();
        edlRunGroups.clear();
        if (!r)
            SY_LOG_ERROR(logSyLink, "Failed to save metadata of our data: {}", r.error());
        return r;
    }

    /**
     * Stop handling events, as we are about to exit.
     *
     * If a run was never stopped, we save the metadata of its data before, so it stays usable.
     */
    void beginShutdown()
    {
        if (runInfo.rootGroup) {
            if (stoppingRun) {
                // the run is saved for good once our stop callback returns, if it gets the chance to
                SY_LOG_WARNING(logSyLink, "Shutting down while a run is being stopped.");
                if (auto r = runInfo.rootGroup->saveProvisional(); !r)
                    SY_LOG_ERROR(logSyLink, "Failed to save metadata of our data: {}", r.error());
            } else {
                SY_LOG_WARNING(logSyLink, "Shutting down while a run was not stopped, its data may be incomplete.");
                (void)finishRunEdl(false);
            }
        }
        shutdownPending = true;
    }

    /**
     * Treat a termination signal as a shutdown request.
     */
    void checkTermSignal()
    {
        if (g_termSignalReceived.load() && !shutdownPending)
            beginShutdown();
    }

    void watchFd(int fd)
    {
        epoll_event ev{};
        ev.events = EPOLLIN;
        ev.data.fd = fd;
        if (epoll_ctl(epollFd, EPOLL_CTL_ADD, fd, &ev) < 0)
            SY_LOG_ERROR(logSyLink, "Failed to watch file descriptor {} for link events: {}", fd, strerror(errno));
    }

    /**
     * Watch a file descriptor that is attached to the current WaitSet.
     */
    template<typename T>
    void watchAttachedFd(const T &source)
    {
        const int fd = source.file_descriptor().unsafe_native_handle();
        watchFd(fd);
        watchedFds.push_back(fd);
    }

    /**
     * Reset the WaitSet to reflect current state.
     */
    void rebuildWaitSet()
    {
        // descriptors that were closed in the meantime are gone from the epoll set already
        for (const int fd : watchedFds)
            epoll_ctl(epollFd, EPOLL_CTL_DEL, fd, nullptr);
        watchedFds.clear();

        // MUST drop ALL WaitSet guards before destroying the WaitSet itself.
        // iceoryx2 contract: "WaitSetGuard must live at most as long as the WaitSet."
        // Dropping a guard after the WaitSet is destroyed is use-after-free on
        // the Rust side and causes EBADF errors and corrupted event state on the
        // next run.
        waitSetCtrlGuard.reset();
        waitSetPostGuard.reset();
        for (auto &iport : inPortInfo)
            iport->d->ioxGuard.reset();
        for (auto &oport : outPortInfo)
            oport->d->ioxGuard.reset();

        // Now safe to destroy the old WaitSet
        waitSet.reset();

        // Build a fresh WaitSet and re-attach everything
        waitSet.emplace(
            iox2::WaitSetBuilder()
                .signal_handling_mode(iox2::SignalHandlingMode::HandleTerminationRequests)
                .create<iox2::ServiceType::Ipc>()
                .value());

        // Control attachment: wakes for requests from the master
        if (masterCtlEventListener.has_value()) {
            waitSetCtrlGuard.emplace(waitSet->attach_notification(*masterCtlEventListener).value());
            watchAttachedFd(*masterCtlEventListener);
        }

        // Posted-functions attachment: wakes when another thread hands us work.
        // An eventfd stays readable until it is read, so posts made while no WaitSet
        // existed are picked up by the next wait.
        waitSetPostGuard.emplace(waitSet->attach_notification(postEventFd->as_view()).value());

        // Per-input-port attachments
        for (auto &iport : inPortInfo) {
            if (!iport->d->connected || !iport->d->ioxSub.has_value())
                continue;
            iport->d->ioxGuard.emplace(waitSet->attach_notification(*iport->d->ioxSub).value());
            watchAttachedFd(*iport->d->ioxSub);
        }

        // Per-output-port publisher attachments
        for (auto &oport : outPortInfo) {
            if (!oport->d->ioxPub.has_value())
                continue;
            // Proactively update connections for events that queued up while WaitSet was not active
            oport->d->ioxPub->handleEvents();
            oport->d->ioxGuard.emplace(waitSet->attach_notification(*oport->d->ioxPub).value());
            watchAttachedFd(*oport->d->ioxPub);
        }

        waitSetDirty = false;
    }

    /**
     * Perform the deferred input-port subscriber drop that was requested by a Stop command.
     * Must be called OUTSIDE of a WaitSet onEvent callback (i.e. after
     * wait_and_process_once_with_timeout returns) so the guards are not invalidated
     * while we are still iterating over triggered events.
     */
    void processPendingIPortReset()
    {
        if (!inputPortResetPending)
            return;
        for (auto &iport : inPortInfo) {
            iport->d->ioxGuard.reset();
            iport->d->ioxSub.reset();
            iport->d->connected = false;
        }
        inputPortResetPending = false;
        markWaitSetDirty();
    }

    /**
     * Send an EdlReserveRequest to master and return the parsed reply.
     */
    std::expected<EdlReserveReply, std::string> sendEdlReserveRequest(const EdlReserveRequest &req)
    {
        const auto bytes = req.toBytes();
        auto maybeSlice = cltEdlReserve->loan_slice_uninit(static_cast<uint64_t>(bytes.size()));
        if (!maybeSlice.has_value())
            return std::unexpected(
                std::string("Failed to loan slice for EdlReserve: ")
                + iox2::bb::into<const char *>(maybeSlice.error()));
        auto rawSlice = std::move(maybeSlice).value();
        std::memcpy(rawSlice.payload_mut().data(), bytes.data(), bytes.size());
        auto pending = iox2::send(iox2::assume_init(std::move(rawSlice))).value();
        notifyMaster();

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (true) {
            auto response = pending.receive().value();
            if (response.has_value()) {
                const auto pl = response->payload();
                return EdlReserveReply::fromMemory(pl.data(), pl.number_of_bytes());
            }
            if (std::chrono::steady_clock::now() >= deadline)
                return std::unexpected("Timeout waiting for EdlReserve response from master.");
            std::this_thread::sleep_for(std::chrono::microseconds(25));
        }
    }

    /**
     * Run all functions other threads have posted for the link thread.
     */
    void runPostedFunctions()
    {
        // The eventfd has to be reset *before* the queue is taken. The other way around,
        // a function posted in between would have its wakeup consumed here while it
        // stays in the queue, and it would only run once something else wakes us up.
        uint64_t count;
        while (::read(postEventFdNum, &count, sizeof(count)) < 0 && errno == EINTR) {
        }

        std::vector<std::function<void()>> fns;
        {
            std::lock_guard lock(postedFnsMutex);
            fns.swap(postedFns);
        }
        for (auto &fn : fns)
            fn();
    }

    /**
     * Process any incoming data on the input ports.
     */
    void processPendingData(const iox2::WaitSetAttachmentId<iox2::ServiceType::Ipc> &attachmentId)
    {
        for (auto &iport : inPortInfo) {
            if (!iport->d->connected || !iport->d->ioxSub.has_value())
                continue;
            if (!iport->d->ioxGuard.has_value() || !attachmentId.has_event_from(*iport->d->ioxGuard))
                continue;

            if (iport->d->newDataRawCb) {
                iport->d->ioxSub->handleEvents([&](const IoxImmutableByteSlice &pl) {
                    if (iport->d->acceptItemNow())
                        iport->d->newDataRawCb(pl.data(), pl.number_of_bytes());
                });
            } else {
                // Still drain to prevent the queue filling up even if there's no callback.
                iport->d->ioxSub->handleEvents([](const IoxImmutableByteSlice &) {});
            }
        }

        // Handle output-port publisher events (SubscriberConnected / SubscriberDisconnected).
        for (auto &oport : outPortInfo) {
            if (!oport->d->ioxPub.has_value() || !oport->d->ioxGuard.has_value())
                continue;
            if (!attachmentId.has_event_from(*oport->d->ioxGuard))
                continue;
            oport->d->ioxPub->handleEvents();
        }
    }
};

SyntalosLink::SyntalosLink(const std::string &instanceId)
    : d(new SyntalosLink::Private(instanceId))
{
    d->syTimer = std::make_shared<SyncTimer>();

    // we us the fast, async start() by default
    d->allowAsyncStart = true;

    // Immediately upon creation, we send a message that we are initializing.
    // A client using this interface has to set this to IDLE once it has set up the basics.
    setState(ModuleState::INITIALIZING);
}

SyntalosLink::~SyntalosLink()
{
    // Ports may outlive the link, e.g. if a Python script still holds them. An open connection
    // would keep our node alive and leave it behind as dead node once this process exits.
    for (auto &iport : d->inPortInfo) {
        iport->d->ioxGuard.reset();
        iport->d->ioxSub.reset();
        iport->d->connected = false;
    }
    for (auto &oport : d->outPortInfo) {
        oport->d->ioxGuard.reset();
        oport->d->ioxPub.reset();
        oport->d->connected = false;
    }
}

std::string SyntalosLink::instanceId() const
{
    return d->modId;
}

std::string SyntalosLink::moduleName() const
{
    return d->moduleName;
}

void SyntalosLink::raiseError(const std::string &title, const std::string &message)
{
    auto uninit = d->pubError->loan_uninit().value();
    auto &ev = uninit.payload_mut();
    ev.title = iox2::bb::StaticString<128>::from_utf8_null_terminated_unchecked_truncated(title.c_str(), title.size());
    ev.message = iox2::bb::StaticString<2048>::from_utf8_null_terminated_unchecked_truncated(
        message.c_str(),
        message.size());
    iox2::send(iox2::assume_init(std::move(uninit))).value();
    d->notifyMaster();

    setState(ModuleState::ERROR);
}

void SyntalosLink::raiseError(const std::string &message)
{
    auto uninit = d->pubError->loan_uninit().value();
    auto &ev = uninit.payload_mut();
    ev.title = iox2::bb::StaticString<128>();
    ev.message = iox2::bb::StaticString<2048>::from_utf8_null_terminated_unchecked_truncated(
        message.c_str(),
        message.size());
    iox2::send(iox2::assume_init(std::move(uninit))).value();
    d->notifyMaster();

    setState(ModuleState::ERROR);
}

SY_DEFINE_LOG_CATEGORY(logIpc, "ipc");

static void ipcLogMessageDispatch(datactl::LogSeverity severity, const std::string &msg)
{
    if (logIpc.isEnabled(severity))
        ::Syntalos::datactl::detail::dispatchLog(logIpc, severity, __FILE__, __LINE__, __func__, msg);
}

void SyntalosLink::processPendingControl()
{
    // Drain the master control listener to keep its socket buffer clear.
    // We *must* drain at the start to immediately consume the notification that
    // triggered this call.
    // Any new notifications arriving DURING processing are left intact,  preventing
    // the race where a notification for a freshly-queued request arrives just before
    // an end-of-function drain and gets silently discarded, stranding the request.
    drainListenerEvents(*d->masterCtlEventListener);

    // ---- ApiVersion ----
    while (true) {
        auto req = safeReceive(*d->srvApiVersion);
        if (!req.has_value())
            break;

        auto maybeResponse = req->loan_uninit();
        if (!maybeResponse.has_value()) {
            SY_LOG_ERROR(
                logSyLink,
                "Failed to loan response for API version request: {}",
                iox2::bb::into<const char *>(maybeResponse.error()));
            continue;
        }

        ApiVersionResponse resp;
        resp.apiVersion = iox2::bb::StaticString<64>::from_utf8_null_terminated_unchecked_truncated(
            SY_MODULE_API_TAG,
            std::strlen(SY_MODULE_API_TAG));
        iox2::send(std::move(maybeResponse).value().write_payload(std::move(resp))).value();
    }

    // ---- SetNiceness ----
    while (true) {
        auto req = safeReceive(*d->srvSetNiceness);
        if (!req.has_value())
            break;

        // apply niceness request immediately to current thread
        const bool ok = setCurrentThreadNiceness(req->payload().nice);
        if (!ok)
            // Rtkit may have hit its per-user concurrent-thread limit.
            // The module will continue at default priority rather than failing to start entirely.
            SY_LOG_WARNING(
                logSyLink,
                "Worker thread niceness could not be set to {} - module will run at default priority.",
                req->payload().nice);
        Private::replyDone(*req, true);
    }

    // ---- SetMaxRealtimePriority ----
    while (true) {
        auto req = safeReceive(*d->srvSetMaxRTPriority);
        if (!req.has_value())
            break;
        d->maxRTPriority = req->payload().priority;
        Private::replyDone(*req, true);
    }

    // ---- SetCPUAffinity ----
    while (true) {
        auto req = safeReceive(*d->srvSetCPUAffinity);
        if (!req.has_value())
            break;
        const auto &cores = req->payload().cores;
        if (!cores.empty()) {
            std::vector<uint> coreVec;
            coreVec.reserve(cores.size());
            for (uint64_t i = 0; i < cores.size(); ++i)
                coreVec.push_back(cores.unchecked_access()[i]);
            thread_set_affinity_from_vec(pthread_self(), coreVec);
        }
        Private::replyDone(*req, true);
    }

    // ---- LoadScript ----
    // Execute the script callback BEFORE replying so that by the time the master's
    // callSliceClientSimple() returns, all port ADD/REMOVE messages that the script
    // published are already in the IPC queues.  The master can then drain them with
    // a single handleIncomingControl() call and be guaranteed to see all ports.
    while (true) {
        auto req = safeReceive(*d->srvLoadScript);
        if (!req.has_value())
            break;
        const auto pl = req->payload();
        const auto scriptReqData = LoadScriptRequest::fromMemory(pl.data(), pl.number_of_bytes());
        // If the caller requested a port reset, clear all existing port state first so
        // the script starts with a clean slate (needed when reloading persistent-mode scripts).
        if (scriptReqData.resetPorts)
            resetPorts();
        // execute script first - any registerInput/OutputPort() calls happen here
        if (d->loadScriptCb && !scriptReqData.script.empty())
            d->loadScriptCb(scriptReqData.script, scriptReqData.workingDir);
        // only then reply, so the master knows ports are settled
        Private::replyDoneSlice(*req, true);
    }

    // ---- SetPortsPreset ----
    // Add any ports not yet known; never remove existing ones (they may be in use).
    while (true) {
        auto req = safeReceive(*d->srvSetPortsPreset);
        if (!req.has_value())
            break;
        const auto pl = req->payload();
        const auto sppReq = SetPortsPresetRequest::fromMemory(pl.data(), pl.number_of_bytes());

        // We must not remove existing ports, as they might be in use. So instead, we
        // add & merge port data.
        for (const auto &ipc : sppReq.inPorts) {
            bool skip = false;
            for (const auto &ip : d->inPortInfo) {
                if (ip->id() == ipc.id)
                    skip = true;
            }
            if (skip)
                continue;
            d->inPortInfo.push_back(std::shared_ptr<InputPortInfo>(new InputPortInfo(ipc)));

            // we will have to rebuild the waitset after ports changed
            d->markWaitSetDirty();
        }

        for (const auto &opc : sppReq.outPorts) {
            std::shared_ptr<OutputPortInfo> oport;
            bool update = false;
            for (const auto &op : d->outPortInfo) {
                if (op->id() != opc.id)
                    continue;
                oport = op;
                update = true;
                break;
            }
            if (!oport)
                oport = std::shared_ptr<OutputPortInfo>(new OutputPortInfo(opc));

            // Detach old publisher from WaitSet before replacement.
            oport->d->ioxGuard.reset();
            oport->d->ioxPub.reset(); // drop the old connection first, before trying to create a new one
            oport->d->ioxPub.emplace(
                SyPublisher::create(*d->node, d->modId, oport->d->ipcChannelId(), opc.topology, ipcLogMessageDispatch));
            if (!update)
                d->outPortInfo.push_back(oport);

            // we will have to rebuild the waitset after ports changed
            d->markWaitSetDirty();
        }

        Private::replyDoneSlice(*req, true);
    }

    // ---- ConnectInputPort ----
    while (true) {
        auto req = safeReceive(*d->srvConnectIPort);
        if (!req.has_value())
            break;
        const auto &r = req->payload();
        const std::string_view portId = r.portId.unchecked_access().c_str();

        // find the port
        auto it = std::find_if(d->inPortInfo.begin(), d->inPortInfo.end(), [&](const auto &ip) {
            return ip->id() == portId;
        });
        if (it == d->inPortInfo.end()) {
            // return error if the port was not registered
            Private::replyDone(*req, false);
            continue;
        }
        auto &iport = *it;

        // connect the port
        iport->d->connected = true;
        // record the source's native (on-wire) type id. If the master sent 0, fall
        // back to the declared type (assume the wire type matches).
        iport->d->sourceTypeId = (r.sourceTypeId != 0) ? r.sourceTypeId : iport->d->dataTypeId;

        // If a typed (variant) callback was registered before connect, resolve it now!
        if (iport->d->newDataCb)
            resolveTypedNewDataCallback(iport.get());

        // MUST reset the WaitSet guard BEFORE replacing the old subscriber
        iport->d->ioxGuard.reset();
        iport->d->ioxSub.reset(); // drop the old connection first, before trying to create a new one
        iport->d->ioxSub.emplace(
            SySubscriber::create(
                *d->node,
                std::string(r.instanceId.unchecked_access().c_str()),
                std::string(r.channelId.unchecked_access().c_str()),
                r.topology,
                ipcLogMessageDispatch));

        Private::replyDone(*req, true);

        // we will have to rebuild the waitset after ports changed
        d->markWaitSetDirty();
    }

    // ---- UpdateInputPortMetadata ----
    while (true) {
        auto req = safeReceive(*d->srvUpdateIPortMetadata);
        if (!req.has_value())
            break;
        const auto pl = req->payload();
        const auto reqUpdateMD = UpdateInputPortMetadataRequest::fromMemory(pl.data(), pl.number_of_bytes());

        // update metadata
        for (const auto &ip : d->inPortInfo) {
            if (ip->id() == reqUpdateMD.id) {
                ip->d->metadata = reqUpdateMD.metadata;
                break;
            }
        }

        Private::replyDoneSlice(*req, true);
    }

    // ---- SaveSettings ----
    while (true) {
        auto req = safeReceive(*d->srvSaveSettings);
        if (!req.has_value())
            break;
        const auto pl = req->payload();
        const auto ssReq = SaveSettingsRequest::fromMemory(pl.data(), pl.number_of_bytes());
        SaveSettingsResponse ssResp;
        ssResp.success = true;
        if (d->saveSettingsCb)
            ssResp.success = d->saveSettingsCb(ssResp.data, ssReq.baseDir);

        auto ssRespData = ssResp.toBytes();
        auto maybeResponse = req->loan_slice_uninit(ssRespData.size());
        if (!maybeResponse.has_value()) {
            SY_LOG_ERROR(
                logSyLink,
                "Failed to loan response ({} bytes) for reply to SaveSettings: {}",
                ssRespData.size(),
                iox2::bb::into<const char *>(maybeResponse.error()));
            break;
        }

        auto rawResponse = std::move(maybeResponse).value();
        std::memcpy(rawResponse.payload_mut().data(), ssRespData.data(), ssRespData.size());
        iox2::send(iox2::assume_init(std::move(rawResponse))).value();
    }

    // ---- LoadSettings ----
    while (true) {
        auto req = safeReceive(*d->srvLoadSettings);
        if (!req.has_value())
            break;
        const auto pl = req->payload();
        const auto lsReq = LoadSettingsRequest::fromMemory(pl.data(), pl.number_of_bytes());
        auto success = true;
        if (d->loadSettingsCb)
            success = d->loadSettingsCb(lsReq.data, lsReq.baseDir);

        Private::replyDoneSlice(*req, success);
    }

    // ---- PrepareRun ----
    while (true) {
        auto req = safeReceive(*d->srvPrepareRun);
        if (!req.has_value())
            break;
        const auto pl = req->payload();
        const auto prepReq = PrepareRunRequest::fromMemory(pl.data(), pl.number_of_bytes());

        // our data stays described, even if we were never told that the previous run stopped,
        // but data of an earlier run must never be described in the directory of the new one
        if (d->runInfo.rootGroup) {
            if (d->runInfo.rootGroup->path() == fs::path(prepReq.edlRootPath)) {
                SY_LOG_WARNING(logSyLink, "The previous run was never stopped, and its data is replaced now.");
                d->runInfo.rootGroup.reset();
            } else {
                SY_LOG_WARNING(logSyLink, "The previous run was never stopped, its data may be incomplete.");
                (void)d->finishRunEdl(false);
            }
        }

        // set up run info and build local EDL tree root
        d->runInfo = LinkRunInfo{};
        d->runInfo.uuid = Uuid(prepReq.runUuid);
        d->runInfo.subject.id = prepReq.subjectId;
        d->runInfo.subject.group = prepReq.subjectGroup;
        d->runInfo.experimentId = prepReq.experimentId;
        d->runInfo.isEphemeral = prepReq.isEphemeral;
        d->runInfo.moduleName = d->moduleName;
        if (!prepReq.edlRootPath.empty()) {
            const fs::path rootPath(prepReq.edlRootPath);
            auto rootGroup = std::make_shared<EDLGroup>(rootPath.filename().string());
            rootGroup->setPath(rootPath);
            rootGroup->setCollectionId(prepReq.runUuid);
            // groups belong to Syntalos, which saves them, we only save the datasets we create
            rootGroup->setDetached(true);
            d->runInfo.rootGroup = std::move(rootGroup);
        }
        d->edlRunGroups.clear();
        if (d->runInfo.rootGroup)
            d->edlRunGroups.insert(d->runInfo.rootGroup);

        // Dormancy is decided anew for every run: Syntalos has reset our output ports before
        // sending this request, and tells us which of our inputs will not receive data.
        for (auto &oport : d->outPortInfo) {
            oport->d->dormant = false;
            oport->d->dormantAnnounced = false;
            oport->d->dormantDropWarned = false;
        }
        for (auto &iport : d->inPortInfo)
            iport->d->dormant = std::ranges::contains(prepReq.dormantInputPorts, iport->id());

        // prepare the run
        setState(ModuleState::PREPARING);
        auto success = true;
        if (d->prepareRunCb)
            success = d->prepareRunCb();

        // ensure Syntalos knows about all ports the module marked dormant, before we reply
        for (auto &oport : d->outPortInfo) {
            if (oport->d->dormant != oport->d->dormantAnnounced)
                updateOutputPort(oport);
        }

        Private::replyDoneSlice(*req, success);
        if (success)
            setState(ModuleState::READY);
    }

    // ---- Start ----
    while (true) {
        auto req = safeReceive(*d->srvStart);
        if (!req.has_value())
            break;

        const auto timePoint = symaster_timepoint(microseconds_t(req->payload().startTimestampUsec));
        d->syTimer = std::make_shared<SyncTimer>();
        d->syTimer->startAt(timePoint);

        // Ensure all output-port publishers know about subscribers that connected
        // during the prepare phase.
        for (auto &oport : d->outPortInfo) {
            if (oport->d->ioxPub.has_value())
                oport->d->ioxPub->handleEvents();
        }

        if (d->allowAsyncStart) {
            // reply immediately, so the master can continue starting other modules
            Private::replyDone(*req, true);
            if (d->startCb)
                d->startCb();
        } else {
            // Run the start callback BEFORE sending Done so that any port metadata
            // updates (e.g. forwarding framerate to output ports) are acknowledged
            // by the master while it is still in the callClientSimple(START) wait loop.
            // This guarantees that startStream() on the master side sees the final metadata.
            // Any errors are reported via the error channel.
            if (d->startCb)
                d->startCb();
            Private::replyDone(*req, true);
        }

        // Leave a provisional description of our local EDL subtree on disk. We save it for good
        // when we are stopped, but if we die before that, this is what our data can be recovered with.
        if (d->runInfo.rootGroup) {
            if (auto r = d->runInfo.rootGroup->saveProvisional(); !r)
                SY_LOG_WARNING(logSyLink, "Failed to save provisional metadata of our data: {}", r.error());
        }
    }

    // ---- Stop ----
    while (true) {
        auto req = safeReceive(*d->srvStop);
        if (!req.has_value())
            break;
        // we wait for the stop callback to finish before responding
        d->stoppingRun = true;
        if (d->stopCb)
            d->stopCb();
        d->stoppingRun = false;

        // Save our local EDL subtree (if any was created during the run). The EDL reference
        // should no longer be used after stop(), so it is reset as well.
        // Syntalos needs to learn about any problem before we reply, so the run is not recorded
        // as successful while the metadata of our data is missing.
        if (auto r = d->finishRunEdl(true); !r)
            raiseError("Unable to save metadata of recorded data", r.error());

        Private::replyDone(*req, true);

        // Mark input ports for deferred dropping. We do NOT drop them here because
        // this function may be called from inside a WaitSet onEvent callback
        // (awaitData / awaitDataForever). If we drop the subscriber guards while the
        // WaitSet is still iterating over triggered events, any data event that fired
        // in the same cycle as this Stop would be silently discarded.
        // By deferring the drop to the end of the WaitSet iteration, concurrent data
        // events are still delivered before the ports are torn down.
        if (!d->inPortInfo.empty())
            d->inputPortResetPending = true;
    }

    // ---- Shutdown ----
    while (true) {
        auto req = safeReceive(*d->srvShutdown);
        if (!req.has_value())
            break;
        // NOTE: We reply immediately here and defer processing of the call,
        // because otherwise the master would never get a response if we
        // tear down the process too quickly.
        Private::replyDone(*req, true);

        // Execute shutdown action after replying to master, if no callback is defined, we just exit().
        // The metadata of a run that was never stopped is saved first, as the callback may exit right away.
        d->beginShutdown();
        if (d->shutdownCb)
            d->shutdownCb();
        break;
    }

    // ---- ShowDisplay ----
    while (true) {
        auto req = safeReceive(*d->srvShowDisplay);
        if (!req.has_value())
            break;
        Private::replyDone(*req, true);
        if (d->showDisplayCb)
            d->showDisplayCb();
    }

    // ---- ShowSettings ----
    while (true) {
        auto req = safeReceive(*d->srvShowSettings);
        if (!req.has_value())
            break;
        Private::replyDone(*req, true);
        if (d->showSettingsCb)
            d->showSettingsCb();
    }

    // ---- SetModuleName ----
    while (true) {
        auto req = safeReceive(*d->srvSetModuleName);
        if (!req.has_value())
            break;
        const auto pl = req->payload();
        auto newName = SetModuleNameRequest::fromMemory(pl.data(), pl.number_of_bytes()).name;
        Private::replyDoneSlice(*req, true);

        // the name may be sent again unchanged, so only notify about actual changes
        if (newName == d->moduleName)
            continue;
        d->moduleName = std::move(newName);
        if (d->moduleNameChangedCb)
            d->moduleNameChangedCb(d->moduleName);
    }
}

void SyntalosLink::awaitData(int timeoutUsec, const std::function<void()> &eventFn)
{
    const Private::ServiceScope serviceScope(*d);

    // If a shutdown request was processed, we should die ASAP and this function
    // should no longer run - otherwise we may block forever and get killed
    d->checkTermSignal();
    if (d->shutdownPending)
        return;

    // Complete any deferred input-port subscriber drop from a previous Stop command,
    // the rebuild the WaitSet if needed.
    d->processPendingIPortReset();
    if (d->waitSetDirty)
        d->rebuildWaitSet();

    auto onEvent =
        [this](const iox2::WaitSetAttachmentId<iox2::ServiceType::Ipc> &attachmentId) -> iox2::CallbackProgression {
        // handle control messages
        if (attachmentId.has_event_from(*d->waitSetCtrlGuard)) {
            processPendingControl();
            if (d->waitSetDirty)
                return iox2::CallbackProgression::Stop;
        } else if (attachmentId.has_event_from(*d->waitSetPostGuard)) {
            // run work handed over by other threads
            d->runPostedFunctions();
            if (d->waitSetDirty)
                return iox2::CallbackProgression::Stop;
        } else {
            // handle incoming data
            d->processPendingData(attachmentId);
        }

        return d->shutdownPending ? iox2::CallbackProgression::Stop : iox2::CallbackProgression::Continue;
    };

    // Helper: inspect the WaitSet run-result and trigger a clean shutdown when
    // IOX reports that SIGTERM/SIGINT was received
    auto handleRunResult = [this](const iox2::bb::Expected<iox2::WaitSetRunResult, iox2::WaitSetRunError> &res) {
        d->checkTermSignal();
        if (!res.has_value())
            return;
        const auto r = res.value();
        if ((r == iox2::WaitSetRunResult::Interrupt || r == iox2::WaitSetRunResult::TerminationRequest)
            && !d->shutdownPending)
            d->beginShutdown();
    };

    if (timeoutUsec < 0) {
        do {
            // Complete deferred input-port subscriber drop, then rebuild WaitSet if needed.
            d->processPendingIPortReset();
            if (d->waitSetDirty)
                d->rebuildWaitSet();

            handleRunResult(
                d->waitSet->wait_and_process_once_with_timeout(onEvent, iox2::bb::Duration::from_millis(250)));
            if (eventFn)
                eventFn();

            // Keep the default GLib context alive so timer/idle sources are dispatched.
            iterateDefaultMainContextNonBlocking();

            // exit if we are supposed to shutdown
            if (d->shutdownPending)
                break;
        } while (d->state == ModuleState::RUNNING);
    } else {
        handleRunResult(
            d->waitSet->wait_and_process_once_with_timeout(onEvent, iox2::bb::Duration::from_micros(timeoutUsec)));

        // An external event loop is only woken up for events, so a port drop that was deferred above
        // can not wait for the next call. It also must not happen below a WaitSet iteration that is
        // still running, which is the case if one of our callbacks called us.
        if (d->serviceDepth == 1)
            d->processPendingIPortReset();

        if (eventFn)
            eventFn();
    }
}

void SyntalosLink::awaitDataForever(const std::function<void()> &eventFn, int intervalUsec)
{
    const Private::ServiceScope serviceScope(*d);

    if (d->waitSetDirty)
        d->rebuildWaitSet();

    auto onEvent =
        [this](const iox2::WaitSetAttachmentId<iox2::ServiceType::Ipc> &attachmentId) -> iox2::CallbackProgression {
        if (attachmentId.has_event_from(*d->waitSetCtrlGuard)) {
            processPendingControl();
            if (d->waitSetDirty)
                return iox2::CallbackProgression::Stop;
        } else if (attachmentId.has_event_from(*d->waitSetPostGuard)) {
            d->runPostedFunctions();
            if (d->waitSetDirty)
                return iox2::CallbackProgression::Stop;
        } else {
            d->processPendingData(attachmentId);
        }
        return d->shutdownPending ? iox2::CallbackProgression::Stop : iox2::CallbackProgression::Continue;
    };

    iterateDefaultMainContextNonBlocking();

    while (true) {
        // Complete deferred input-port subscriber drop, then rebuild WaitSet if ports were connected/disconnected
        // since the last iteration (processPendingControl() sets waitSetDirty when that happens).
        d->processPendingIPortReset();
        if (d->waitSetDirty)
            d->rebuildWaitSet();

        const auto res = d->waitSet->wait_and_process_once_with_timeout(
            onEvent,
            iox2::bb::Duration::from_micros(intervalUsec));
        if (!res.has_value()) {
            SY_LOG_WARNING(
                logSyLink,
                "Event loop terminated unexpectedly: {}",
                iox2::bb::into<const char *>(res.error()));
            return;
        }
        // Treat SIGTERM/SIGINT as a shutdown request
        const auto r = res.value();
        if ((r == iox2::WaitSetRunResult::Interrupt || r == iox2::WaitSetRunResult::TerminationRequest)
            && !d->shutdownPending)
            d->beginShutdown();
        d->checkTermSignal();

        // call external event function
        if (eventFn)
            eventFn();

        // Dispatch GLib events periodically so external sources can run on the default context.
        iterateDefaultMainContextNonBlocking();

        // exit if we are about to shutdown
        if (d->shutdownPending)
            break;
    }
}

void SyntalosLink::postToLinkThread(std::function<void()> fn)
{
    if (!fn)
        return;
    {
        std::lock_guard lock(d->postedFnsMutex);
        d->postedFns.push_back(std::move(fn));
    }

    d->wakeUp();
}

int SyntalosLink::eventFd() const
{
    return d->linkEventFd;
}

ModuleState SyntalosLink::state() const
{
    return d->state;
}

bool SyntalosLink::isShutdownPending() const
{
    return d->shutdownPending;
}

void SyntalosLink::setShutdownPending(bool pending)
{
    if (pending && !d->shutdownPending)
        d->beginShutdown();
    d->shutdownPending = pending;
    d->updateEventFdMask();
}

void SyntalosLink::setState(ModuleState state)
{
    auto uninit = d->pubState->loan_uninit().value();
    uninit.payload_mut().state = state;
    iox2::send(iox2::assume_init(std::move(uninit))).value();
    d->notifyMaster();

    d->state = state;
}

void SyntalosLink::setStatusMessage(const std::string &message)
{
    auto uninit = d->pubStatusMsg->loan_uninit().value();
    uninit.payload_mut().text = iox2::bb::StaticString<128>::from_utf8_null_terminated_unchecked_truncated(
        message.c_str(),
        message.size());
    iox2::send(iox2::assume_init(std::move(uninit))).value();
    d->notifyMaster();
}

int SyntalosLink::maxRealtimePriority() const
{
    return d->maxRTPriority;
}

void SyntalosLink::setLoadScriptCallback(LoadScriptFn callback)
{
    d->loadScriptCb = std::move(callback);
}

void SyntalosLink::setSaveSettingsCallback(SaveSettingsFn callback)
{
    d->saveSettingsCb = std::move(callback);
}

void SyntalosLink::setLoadSettingsCallback(LoadSettingsFn callback)
{
    d->loadSettingsCb = std::move(callback);
}

void SyntalosLink::setPrepareRunCallback(PrepareRunFn callback)
{
    d->prepareRunCb = std::move(callback);
}

void SyntalosLink::setStartCallback(StartFn callback)
{
    d->startCb = std::move(callback);
}

void SyntalosLink::setStopCallback(StopFn callback)
{
    d->stopCb = std::move(callback);
}

void SyntalosLink::setShutdownCallback(ShutdownFn callback)
{
    d->shutdownCb = std::move(callback);
}

std::shared_ptr<SyncTimer> SyntalosLink::timer() const
{
    return d->syTimer;
}

const TestSubjectInfo &SyntalosLink::testSubject() const
{
    return d->runInfo.subject;
}

const LinkRunInfo &SyntalosLink::runInfo() const
{
    return d->runInfo;
}

/**
 * Helper: compute the path of a group of the current EDL tree, relative to its root group.
 * Returns "" if target IS the root group (i.e., put at root level).
 */
static std::string edlRelPath(const std::shared_ptr<EDLGroup> &root, const std::shared_ptr<EDLGroup> &target)
{
    // the target belongs to the tree of root, so we reach root on our way up
    std::vector<std::string> names;
    for (const EDLUnit *unit = target.get(); unit != nullptr && unit != root.get(); unit = unit->parent())
        names.push_back(unit->name());

    std::string relPath;
    for (const auto &name : std::ranges::reverse_view(names))
        relPath += (relPath.empty() ? "" : "/") + name;
    return relPath;
}

/**
 * Helper: check that a group belongs to the EDL tree of the current run.
 * Groups of an earlier run still exist if a module kept them, but their data is never saved.
 * Groups that were not reserved with Syntalos would be unknown to it, and never saved either.
 */
static std::expected<void, std::string> checkEdlRunGroup(
    const std::set<std::shared_ptr<EDLGroup>> &runGroups,
    const std::shared_ptr<EDLGroup> &group)
{
    if (!group)
        return std::unexpected("No EDL group to create the new unit in was given.");
    if (!runGroups.contains(group))
        return std::unexpected(
            std::format(
                "EDL group '{}' does not belong to the current run. Groups need to be created with "
                "reserveEdlGroup() or createStorageGroup() anew for every run.",
                group->name()));
    return {};
}

auto SyntalosLink::reserveEdlGroup(const std::shared_ptr<EDLGroup> &parent, const std::string &name)
    -> std::expected<std::shared_ptr<EDLGroup>, std::string>
{
    if (!d->runInfo.rootGroup)
        return std::unexpected("No EDL root group available (prepare step has not been reached yet).");
    if (!d->cltEdlReserve.has_value())
        return std::unexpected("EDL reserve client not initialized.");

    if (auto r = checkEdlRunGroup(d->edlRunGroups, parent); !r)
        return std::unexpected(r.error());

    EdlReserveRequest req;
    req.kind = EdlReserveRequest::Kind::Group;
    req.parentRelPath = edlRelPath(d->runInfo.rootGroup, parent);
    req.name = name;

    auto rep = d->sendEdlReserveRequest(req);
    if (!rep)
        return std::unexpected(rep.error());
    if (!rep->success)
        return std::unexpected(rep->errorMessage);

    // the group belongs to Syntalos, which saves it, we only stand in for it
    auto group = parent->groupByName(name, EDLCreateFlag::CREATE_OR_OPEN);
    if (group.has_value()) {
        group.value()->setDetached(true);
        d->edlRunGroups.insert(group.value());
    }
    return group;
}

auto SyntalosLink::reserveEdlDataset(const std::shared_ptr<EDLGroup> &parent, const std::string &name)
    -> std::expected<std::shared_ptr<EDLDataset>, std::string>
{
    if (!d->runInfo.rootGroup)
        return std::unexpected("No EDL root group available (prepare step has not been reached yet).");
    if (!d->cltEdlReserve.has_value())
        return std::unexpected("EDL reserve client not initialized.");

    if (auto r = checkEdlRunGroup(d->edlRunGroups, parent); !r)
        return std::unexpected(r.error());

    EdlReserveRequest req;
    req.kind = EdlReserveRequest::Kind::Dataset;
    req.parentRelPath = edlRelPath(d->runInfo.rootGroup, parent);
    req.name = name;

    auto rep = d->sendEdlReserveRequest(req);
    if (!rep)
        return std::unexpected(rep.error());
    if (!rep->success)
        return std::unexpected(rep->errorMessage);
    return parent->datasetByName(name, EDLCreateFlag::MUST_CREATE);
}

auto SyntalosLink::createDefaultDataset(const std::string &preferredName)
    -> std::expected<std::shared_ptr<EDLDataset>, std::string>
{
    const auto root = d->runInfo.rootGroup;
    if (!root)
        return std::unexpected("No EDL root group available (prepare step has not been reached yet).");
    const auto &modName = d->runInfo.moduleName;
    const auto &name = preferredName.empty() ? modName : preferredName;
    if (name.empty())
        return std::unexpected("Unable to determine dataset name.");
    return reserveEdlDataset(root, name);
}

auto SyntalosLink::createStorageGroup(const std::string &name) -> std::expected<std::shared_ptr<EDLGroup>, std::string>
{
    const auto root = d->runInfo.rootGroup;
    if (!root)
        return std::unexpected("No EDL root group available (prepare step has not been reached yet).");
    return reserveEdlGroup(root, name);
}

bool SyntalosLink::allowAsyncStart() const
{
    return d->allowAsyncStart;
}

void SyntalosLink::setAllowAsyncStart(bool allow)
{
    d->allowAsyncStart = allow;
}

void SyntalosLink::setShowSettingsCallback(ShowSettingsFn callback)
{
    d->showSettingsCb = std::move(callback);
}

void SyntalosLink::setShowDisplayCallback(ShowDisplayFn callback)
{
    d->showDisplayCb = std::move(callback);
}

void SyntalosLink::setModuleNameChangedCallback(ModuleNameChangedFn callback)
{
    d->moduleNameChangedCb = std::move(callback);
}

std::vector<std::shared_ptr<InputPortInfo>> SyntalosLink::inputPorts() const
{
    return d->inPortInfo;
}

std::vector<std::shared_ptr<OutputPortInfo>> SyntalosLink::outputPorts() const
{
    return d->outPortInfo;
}

auto SyntalosLink::registerInputPort(const std::string &id, const std::string &title, BaseDataType::TypeId typeId)
    -> std::expected<std::shared_ptr<InputPortInfo>, std::string>
{
    // passing an invalid data type is a hard error
    if (!BaseDataType::typeIdIsValid(typeId)) {
        return std::unexpected(
            std::format("Can not register input port. Data type with ID '{}' is unknown.", static_cast<int>(typeId)));
    }

    // check for duplicates
    for (const auto &ip : d->inPortInfo) {
        if (ip->id() != id)
            continue;

        if (ip->dataTypeId() != typeId)
            return std::unexpected(
                std::format(
                    "Can not register input port. A port with ID '{}', but different data type, already exists.",
                    id));
        if (ip->title() != title) {
            const auto oldTitle = ip->d->title;
            ip->d->title = title;
            if (auto res = d->sendInputPortUpdate(ip); !res.has_value()) {
                ip->d->title = oldTitle;
                return std::unexpected(std::format("Can not rename input port '{}': {}", id, res.error()));
            }
        }
        return ip;
    }

    // construct our reference for this port
    InputPortChangeRequest ipc(PortAction::ADD);
    ipc.id = id;
    ipc.title = title;
    ipc.dataTypeId = typeId;

    // announce the new port to master
    const auto iportData = ipc.toBytes();
    if (auto res = d->sendPortChangeData(*d->cltInPortChange, iportData); !res.has_value())
        return std::unexpected(std::format("Can not register input port '{}': {}", id, res.error()));

    // we need to rebuild the waitset
    d->markWaitSetDirty();

    // construct proxy
    auto iport = std::shared_ptr<InputPortInfo>(new InputPortInfo(ipc));
    d->inPortInfo.push_back(iport);
    return iport;
}

auto SyntalosLink::registerOutputPort(
    const std::string &id,
    const std::string &title,
    BaseDataType::TypeId typeId,
    const MetaStringMap &metadata) -> std::expected<std::shared_ptr<OutputPortInfo>, std::string>
{
    // passing an invalid data type is a hard error
    if (!BaseDataType::typeIdIsValid(typeId)) {
        return std::unexpected(
            std::format("Can not register output port. Data type with ID '{}' is unknown.", static_cast<int>(typeId)));
    }

    // check for duplicates
    for (const auto &op : d->outPortInfo) {
        if (op->id() != id)
            continue;

        if (op->dataTypeId() != typeId)
            return std::unexpected(
                std::format(
                    "Can not register output port. A port with ID '{}', but different data type, already exists.",
                    id));
        // the title is sent first: if Syntalos refuses it, the metadata must stay as it is as well
        if (op->d->title != title) {
            const auto oldTitle = op->d->title;
            op->d->title = title;
            if (auto res = d->sendOutputPortUpdate(op); !res.has_value()) {
                op->d->title = oldTitle;
                return std::unexpected(std::format("Can not rename output port '{}': {}", id, res.error()));
            }
        }
        op->d->metadata = metadata;
        updateOutputPort(op);
        return op;
    }

    // construct our reference for this port
    OutputPortChangeRequest opc(PortAction::ADD);
    opc.id = id;
    opc.title = title;
    opc.dataTypeId = typeId;
    opc.metadata = metadata;

    // announce the new port to master
    const auto oportData = opc.toBytes();
    if (auto res = d->sendPortChangeData(*d->cltOutPortChange, oportData); !res.has_value())
        return std::unexpected(std::format("Can not register output port '{}': {}", id, res.error()));

    // we need to rebuild the waitset
    d->markWaitSetDirty();

    // construct proxy
    auto oport = std::shared_ptr<OutputPortInfo>(new OutputPortInfo(opc));
    oport->d->ioxPub.reset();
    oport->d->ioxPub.emplace(
        SyPublisher::create(*d->node, d->modId, oport->d->ipcChannelId(), opc.topology, ipcLogMessageDispatch));
    d->outPortInfo.push_back(oport);

    return oport;
}

void SyntalosLink::updateInputPort(const std::shared_ptr<InputPortInfo> &iport)
{
    if (auto res = d->sendInputPortUpdate(iport); !res.has_value())
        SY_LOG_ERROR(logSyLink, "Failed to update input port '{}': {}", iport->id(), res.error());
}

void SyntalosLink::updateOutputPort(const std::shared_ptr<OutputPortInfo> &oport)
{
    if (auto res = d->sendOutputPortUpdate(oport); !res.has_value())
        SY_LOG_ERROR(logSyLink, "Failed to update output port '{}': {}", oport->id(), res.error());
}

auto SyntalosLink::removeInputPort(const std::shared_ptr<InputPortInfo> &iport) -> std::expected<void, std::string>
{
    InputPortChangeRequest ipc(PortAction::REMOVE);
    ipc.id = iport->id();

    // notify master, the port stays as it is if it does not let it go
    const auto iportData = ipc.toBytes();
    if (auto res = d->sendPortChangeData(*d->cltInPortChange, iportData); !res.has_value())
        return std::unexpected(std::format("Can not remove input port '{}': {}", iport->id(), res.error()));

    // reset our reference (it will not be usable afterwards)
    iport->d->ioxGuard.reset();
    iport->d->ioxSub.reset();
    iport->d->connected = false;
    d->markWaitSetDirty();

    // forget the port, so a port with the same ID can be registered again later
    std::erase(d->inPortInfo, iport);
    return {};
}

auto SyntalosLink::removeOutputPort(const std::shared_ptr<OutputPortInfo> &oport) -> std::expected<void, std::string>
{
    OutputPortChangeRequest opc(PortAction::REMOVE);
    opc.id = oport->id();

    // notify master, the port stays as it is if it does not let it go
    const auto oportData = opc.toBytes();
    if (auto res = d->sendPortChangeData(*d->cltOutPortChange, oportData); !res.has_value())
        return std::unexpected(std::format("Can not remove output port '{}': {}", oport->id(), res.error()));

    // reset
    oport->d->ioxGuard.reset();
    oport->d->ioxPub.reset();
    d->markWaitSetDirty();

    // forget the port, so a port with the same ID can be registered again later
    std::erase(d->outPortInfo, oport);
    return {};
}

void SyntalosLink::resetPorts()
{
    // Tear down every IPC publisher and subscriber.
    // WaitSet guards must be dropped before the publishers/subscribers they
    // guard are destroyed (iceoryx2 contract: guard must not outlive the WaitSet).
    // iterate over copies, as removing a port erases it from the list
    // A port that Syntalos does not let go is kept, so both sides still agree on what exists.
    const auto outPorts = d->outPortInfo;
    for (const auto &op : outPorts) {
        if (auto res = removeOutputPort(op); !res.has_value())
            SY_LOG_WARNING(logSyLink, "{}", res.error());
    }
    const auto inPorts = d->inPortInfo;
    for (const auto &ip : inPorts) {
        if (auto res = removeInputPort(ip); !res.has_value())
            SY_LOG_WARNING(logSyLink, "{}", res.error());
    }

    // request a WaitSet rebuild (already done by the port removal calls, this is just to be explicit)
    d->markWaitSetDirty();
}

bool SyntalosLink::submitOutput(const std::shared_ptr<OutputPortInfo> &oport, const BaseDataType &data)
{
    if (oport->d->dormant) {
        // a dormant stream does not publish data, same as for in-process modules
        if (!oport->d->dormantDropWarned) {
            SY_LOG_WARNING(
                logSyLink,
                "Dropping data submitted to output port '{}', which was marked dormant for this run.",
                oport->id());
            oport->d->dormantDropWarned = true;
        }
        return false;
    }

    if (!oport->d->ioxPub.has_value()) {
        raiseError(std::format("Failed to send data on output port '{}': Publisher was not initialized!", oport->id()));
        return false;
    }
    auto &pub = *oport->d->ioxPub;

    try {
        const auto memSize = data.memorySize();
        if (memSize < 0) {
            // we do not know the required memory size in advance, so we need to
            // perform a serialization and extra copy operation
            data.toBytes(oport->d->outBuffer);
            auto slice = pub.loanSlice(static_cast<size_t>(oport->d->outBuffer.size()));
            std::memcpy(
                slice.payload_mut().data(),
                oport->d->outBuffer.data(),
                static_cast<size_t>(oport->d->outBuffer.size()));
            pub.sendSlice(std::move(slice));
        } else {
            // Higher efficiency code-path since the size is known in advance
            auto loan = pub.loanSlice(static_cast<size_t>(memSize));
            if (!data.writeToMemory(loan.payload_mut().data(), static_cast<ssize_t>(memSize))) {
                raiseError(std::format("Failed to serialize data for output port '{}'.", oport->id()));
                return false;
            }
            pub.sendSlice(std::move(loan));
        }
    } catch (std::exception &e) {
        raiseError(std::format("Failed to send data on output port '{}': {}", oport->id(), e.what()));
        return false;
    }

    return true;
}

std::unique_ptr<FreqCounterSynchronizer> SyntalosLink::initCounterSynchronizer(
    double frequencyHz,
    const std::string &id)
{
    if ((d->state != ModuleState::PREPARING) && (d->state != ModuleState::READY)
        && (d->state != ModuleState::RUNNING)) {
        SY_LOG_ERROR(
            logSyLink,
            "initCounterSynchronizer called in invalid module state ({}).",
            static_cast<int>(d->state));
        return nullptr;
    }
    assert(frequencyHz > 0);

    const std::string syncId = id.empty() ? d->modId : id;
    auto sync = std::make_unique<FreqCounterSynchronizer>(d->syTimer, d->modId, frequencyHz, syncId);

    auto pd = d.get();
    sync->setNotifyCallbacks(
        [pd](const std::string &cbId, const TimeSyncStrategies &strategies, const microseconds_t &tolerance) {
            pd->publishSyncDetails(cbId, strategies, tolerance);
        },
        [pd](const std::string &cbId, const microseconds_t &currentOffset) {
            pd->publishSyncOffset(cbId, currentOffset);
        });

    return sync;
}

std::unique_ptr<SecondaryClockSynchronizer> SyntalosLink::initClockSynchronizer(
    double expectedFrequencyHz,
    const std::string &id)
{
    if ((d->state != ModuleState::PREPARING) && (d->state != ModuleState::READY)
        && (d->state != ModuleState::RUNNING)) {
        SY_LOG_ERROR(
            logSyLink,
            "initClockSynchronizer called in invalid module state ({}).",
            static_cast<int>(d->state));
        return nullptr;
    }

    const std::string syncId = id.empty() ? d->modId : id;
    auto sync = std::make_unique<SecondaryClockSynchronizer>(d->syTimer, d->modId, syncId);
    if (expectedFrequencyHz > 0)
        sync->setExpectedClockFrequencyHz(expectedFrequencyHz);

    auto pd = d.get();
    sync->setNotifyCallbacks(
        [pd](const std::string &cbId, const TimeSyncStrategies &strategies, const microseconds_t &tolerance) {
            pd->publishSyncDetails(cbId, strategies, tolerance);
        },
        [pd](const std::string &cbId, const microseconds_t &currentOffset) {
            pd->publishSyncOffset(cbId, currentOffset);
        });

    return sync;
}

static bool isInFlatpakSandbox()
{
    if (getenvSafe("container") == "flatpak")
        return true;

    // Older Flatpak versions do not set "container", check FLATPAK_ID as well
    return getenvSafe("FLATPAK_ID").rfind("org.syntalos", 0) == 0;
}

static fs::path appDataRootDir()
{
    // This mirrors appDataRootDir() from the Syntalos fabric library, which
    // is not available to out-of-process modules.
    if (isInFlatpakSandbox())
        return fs::path(g_get_home_dir()) / ".var/app/org.syntalos.syntalos/data";
    return fs::path(g_get_user_data_dir()) / "Syntalos";
}

auto moduleCacheDir(bool create) -> std::expected<fs::path, std::string>
{
    const auto id = getenvSafe("SYNTALOS_MODULE_TYPE_ID");
    if (id.empty())
        return std::unexpected(
            "Unable to determine module cache directory: No module type ID set. Was this module launched by Syntalos?");
    if (id == "." || id == ".." || id.find_first_of("/\\") != std::string::npos)
        return std::unexpected(std::format("Invalid module ID '{}' requested for cache directory.", id));

    const auto dir = appDataRootDir() / "cache" / "modules" / id;
    if (create) {
        std::error_code ec;
        fs::create_directories(dir, ec);
        if (ec)
            return std::unexpected(
                std::format("Unable to create module cache directory '{}': {}", dir.string(), ec.message()));
    }

    return dir;
}

auto moduleDataDir() -> std::expected<fs::path, std::string>
{
    std::error_code ec;
    fs::path dir = getenvSafe("SYNTALOS_MODULE_DIR");
    if (dir.empty()) {
        // not launched by Syntalos, assume the module data lives next to the executable
        const auto exePath = fs::read_symlink("/proc/self/exe", ec);
        if (ec)
            return std::unexpected(std::format("Unable to determine module executable location: {}", ec.message()));
        dir = exePath.parent_path();
    }

    auto canonicalDir = fs::canonical(dir, ec);
    if (ec)
        return std::unexpected(
            std::format("Module data directory '{}' is not accessible: {}", dir.string(), ec.message()));
    if (!fs::is_directory(canonicalDir, ec))
        return std::unexpected(std::format("Module data location '{}' is not a directory.", canonicalDir.string()));

    return canonicalDir;
}

} // namespace Syntalos
