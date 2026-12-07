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

#pragma once

#include <filesystem>
#include <syntalos-datactl>

namespace Syntalos
{

class SyntalosLink;
class FreqCounterSynchronizer;
class SecondaryClockSynchronizer;
struct OutputPortChangeRequest;
struct InputPortChangeRequest;
struct ModuleInitOptions;

namespace fs = std::filesystem;

using LoadScriptFn = std::function<void(const std::string &script, const fs::path &wdir)>;
using SaveSettingsFn = std::function<bool(ByteVector &settings, const fs::path &baseDir)>;
using LoadSettingsFn = std::function<bool(const ByteVector &settings, const fs::path &baseDir)>;
using PrepareRunFn = std::function<bool()>;
using StartFn = std::function<void()>;
using StopFn = std::function<void()>;
using ShutdownFn = std::function<void()>;
using NewDataRawFn = std::function<void(const void *data, size_t size)>;
using NewDataFn = std::function<void(BaseDataType &data)>;

using ShowSettingsFn = std::function<void(void)>;
using ShowDisplayFn = std::function<void(void)>;
using ModuleNameChangedFn = std::function<void(const std::string &name)>;

/**
 * @brief Reference for an input port
 */
class InputPortInfo
{
public:
    std::string id() const;

    /**
     * @brief The data type ID of data returned by this port.
     */
    int dataTypeId() const;

    /**
     * @brief The native data type id of the connected source output port.
     *
     * May differ from dataTypeId() when the source is a compatible (constructible-from)
     * type rather than an exact match. Returns 0 if the port is not (yet) connected,
     * in which case callers should treat the wire type as identical to dataTypeId().
     */
    int sourceTypeId() const;

    std::string title() const;
    MetaStringMap metadata() const;

    InputPortInfo(const InputPortInfo &) = delete;
    InputPortInfo &operator=(const InputPortInfo &) = delete;

    /**
     * @brief Set a low-level callback invoked with raw wire bytes on every sample.
     *
     * The memory block passed to this function is only valid during the call. The bytes
     * are in the source output port's native serialization format, which may differ from
     * this input port's declared type if the source is a compatible-but-different type -
     * the callback is responsible for deserialization and any conversion.
     *
     * Most consumers should use setNewDataCallback() instead: it has deserialization
     * already resolved. The raw callback is meant for advanced cases that need to
     * inspect the wire format directly.
     *
     * If both this and setNewDataCallback() are set, the variant callback wins.
     */
    void setNewDataRawCallback(NewDataRawFn callback);

    /**
     * @brief Set a typed-data callback that receives an already-deserialized BaseDataType.
     *
     * The value passed to the callback is always of this port's declared input type (with
     * any compatible-type conversion from the source already applied). The callback can
     * therefore `static_cast<const T&>(data)` to its known declared type without
     * per-sample type-id dispatch.
     *
     * Setting a non-null callback here causes the connect handler to install a resolved
     * raw callback at connect time, overriding any setNewDataRawCallback() set earlier.
     * Passing nullptr clears both this callback and any resolved raw callback derived
     * from it.
     */
    void setNewDataCallback(NewDataFn callback);

    /**
     * @brief Limit the rate at which data arrives on this port.
     *
     * Items that arrive faster than the given rate are dropped, 0 removes the limit.
     * The new limit applies immediately. Call SyntalosLink::updateInputPort() afterwards,
     * so Syntalos can avoid sending the dropped items in the first place from the next run on.
     */
    void setThrottleItemsPerSec(uint itemsPerSec);

    /**
     * @brief Check whether this port will receive any data in the current run.
     *
     * A port is dormant if it is not connected, or if the module it is connected
     * to will not emit any data on that connection in this run.
     * Valid from the prepare callback on, until the next run is prepared.
     */
    [[nodiscard]] bool isDormant() const;

    /**
     * @brief Retrieves the metadata value associated with a given key.
     *
     * @param key The key to look up in the metadata.
     * @return An optional MetaValue containing the value associated with the key,
     *         or std::nullopt if the key does not exist.
     */
    [[nodiscard]] std::optional<MetaValue> metadataValue(const std::string &key) const;
    [[nodiscard]] MetaValue metadataValueOr(const std::string &key, const MetaValue &defaultVal) const;

    template<typename T>
    [[nodiscard]] T metadataValueOr(const std::string &key, T fallback) const
    {
        return metadata().valueOr<T>(key, std::move(fallback));
    }

private:
    friend SyntalosLink;
    explicit InputPortInfo(const InputPortChangeRequest &pc);
    friend void resolveTypedNewDataCallback(InputPortInfo *iport);

    class Private;
    std::unique_ptr<Private> d;
};

/**
 * @brief Reference for an output port
 */
class OutputPortInfo
{
public:
    OutputPortInfo(const OutputPortInfo &) = delete;
    OutputPortInfo &operator=(const OutputPortInfo &) = delete;

    std::string id() const;
    int dataTypeId() const;
    void setMetadataValue(const std::string &key, const MetaValue &value);
    void setMetadata(const MetaStringMap &metadata);

    /**
     * @brief Mark this port as dormant for the current run.
     *
     * A dormant port does not emit any data, and modules connected to it see their
     * input as dormant too. This must be done in the prepare callback, every port
     * is active again at the start of the next prepare step.
     * Like metadata, the change is sent to Syntalos with SyntalosLink::updateOutputPort(),
     * or at the latest when the prepare callback returns.
     *
     * Data submitted to a dormant port is dropped.
     */
    void setDormant(bool dormant);
    [[nodiscard]] bool isDormant() const;

private:
    friend SyntalosLink;
    explicit OutputPortInfo(const OutputPortChangeRequest &pc);

private:
    class Private;
    std::unique_ptr<Private> d;
};

/**
 * @brief Convert raw received bytes into their data type
 */
template<typename T>
    requires std::derived_from<T, BaseDataType>
T streamDataFromRawMemory(const void *data, size_t size)
{
    return T::fromMemory(data, size);
}

/**
 * @brief Information about the current test subject.
 */
struct TestSubjectInfo {
    std::string id;
    std::string group;
};

/**
 * @brief Information about the current run and its data storage location.
 *
 * All information here is only valid for the current run, and reset before
 * each prepare() step.
 * The EDL root group, like any EDL group of a module, stands in for a group that
 * Syntalos owns and saves, so attributes set on a group are never saved.
 * Datasets created in a group are saved by the module.
 */
struct LinkRunInfo {
    Uuid uuid{};                         /// Unique, machine-readable identifier of this run (EDL collection UUID)
    TestSubjectInfo subject;             /// The test subject this run is for
    std::string experimentId;            /// The (final, with placeholders expanded) experiment identifier
    bool isEphemeral = false;            /// True if this run is temporary and will store no persistent data
    std::string moduleName;              /// User-provided module name, as it was when the run was prepared
    std::shared_ptr<EDLGroup> rootGroup; /// EDL tree root for data storage for the current run
};

/**
 * @brief Connection to a Syntalos instance
 */
class SyntalosLink
{

public:
    ~SyntalosLink();
    SyntalosLink(const SyntalosLink &) = delete;
    SyntalosLink &operator=(const SyntalosLink &) = delete;

    [[nodiscard]] std::string instanceId() const;

    /**
     * @brief The user-defined name of this module.
     *
     * Empty until Syntalos has sent it, which happens right after the module was initialized.
     */
    [[nodiscard]] std::string moduleName() const;

    void raiseError(const std::string &message);
    void raiseError(const std::string &title, const std::string &message);

    void setLoadScriptCallback(LoadScriptFn callback);
    void setSaveSettingsCallback(SaveSettingsFn callback);
    void setLoadSettingsCallback(LoadSettingsFn callback);
    void setPrepareRunCallback(PrepareRunFn callback);
    void setStartCallback(StartFn callback);
    void setStopCallback(StopFn callback);
    void setShutdownCallback(ShutdownFn callback);

    void setShowSettingsCallback(ShowSettingsFn callback);
    void setShowDisplayCallback(ShowDisplayFn callback);

    /**
     * @brief Called when Syntalos sends the module name, initially and whenever the user renames the module.
     */
    void setModuleNameChangedCallback(ModuleNameChangedFn callback);

    [[nodiscard]] std::shared_ptr<SyncTimer> timer() const;

    const TestSubjectInfo &testSubject() const;
    const LinkRunInfo &runInfo() const;

    /**
     * @brief Reserve a sub-group under the given parent in the master's canonical EDL tree,
     * then mirror the reservation into the local worker tree.
     *
     * CREATE_OR_OPEN semantics: if the group already exists (in the master or locally) it is
     * returned as-is. Returns the local EDLGroup on success; an error string on failure.
     *
     * @param parent Group to create the new group under (runInfo().rootGroup, or a group reserved
     *               in the current run, other groups are refused).
     * @param name   Name for the new sub-group.
     */
    auto reserveEdlGroup(const std::shared_ptr<EDLGroup> &parent, const std::string &name)
        -> std::expected<std::shared_ptr<EDLGroup>, std::string>;

    /**
     * @brief Reserve a dataset under the given parent in the master's canonical EDL tree,
     * then mirror the reservation into the local worker tree.
     *
     * MUST_CREATE semantics: fails if a dataset with the same name already exists in the
     * group (catches cross-process duplicates via the master's single source of truth).
     * Returns the local EDLDataset on success; an error string on failure.
     *
     * @param parent Group to create the dataset in (runInfo().rootGroup, or a group reserved
     *               in the current run, other groups are refused).
     * @param name   Name for the new dataset.
     */
    auto reserveEdlDataset(const std::shared_ptr<EDLGroup> &parent, const std::string &name)
        -> std::expected<std::shared_ptr<EDLDataset>, std::string>;

    /**
     * @brief Create (or return cached) the default dataset for this module.
     *
     * Uses MUST_CREATE semantics; fails if the name is already taken.
     */
    auto createDefaultDataset(const std::string &preferredName = {})
        -> std::expected<std::shared_ptr<EDLDataset>, std::string>;

    /**
     * @brief Create (or open) a sub-group under this module's assigned root.
     *
     * Convenience shorthand for reserveEdlGroup(runInfo().rootGroup, name).
     */
    auto createStorageGroup(const std::string &name) -> std::expected<std::shared_ptr<EDLGroup>, std::string>;

    /**
     * On startup, Syntalos can request start() on all external modules in parallel.
     * This is the async-start method, and it results in start times of modules
     * being much closer aligned.
     * However, some modules have circular dependencies on metadata from other modules
     * and may modify it in start().
     * Those may want to disable async-start for themselves, so they run exclusively
     * and the engine waits for their start() call to complete.
     */
    [[nodiscard]] bool allowAsyncStart() const;
    void setAllowAsyncStart(bool allow);

    /**
     * Wait for incoming messages for the given amount of microseconds, then return.
     *
     * When messages arrive, the respective callbacks are called.
     *
     * @param timeoutUsec Timeout after which we return, or -1 to loop forever.
     * @param eventFn Callback to an external even processing function to be called occasionally.
     */
    void awaitData(int timeoutUsec = -1, const std::function<void()> &eventFn = nullptr);

    /**
     * Wait for incoming messages forever, calling callbacks in the current thread when they arrive.
     *
     * If an event function is provided, it is called at the respective interval while we loop.
     *
     * @param eventFn The event processing function to call.
     * @param intervalUsec The interval at which the function should be called.
     */
    void awaitDataForever(const std::function<void()> &eventFn = nullptr, int intervalUsec = 125 * 1000);

    /**
     * @brief File descriptor that becomes readable when the link has something to process.
     *
     * This allows servicing the link from an existing event loop (Qt, GLib, ...) instead of
     * blocking in awaitData(): Watch the descriptor for readability (e.g. with a QSocketNotifier)
     * and call awaitData(0) whenever it is readable, followed by a check of isShutdownPending().
     * Nothing else is needed, a termination signal makes the descriptor readable as well.
     *
     * The descriptor stays readable until everything was processed, but never while the link
     * is being serviced. A callback of the link can therefore run the event loop itself (a modal
     * dialog, for example) without being called again for events it has yet to return from.
     * Once a shutdown is pending the descriptor is readable for good, so the event loop is
     * also told about a shutdown that some other awaitData() call has noticed.
     *
     * The descriptor is owned by the link and is valid as long as the link exists.
     * It must only be polled, never read from or closed.
     */
    [[nodiscard]] int eventFd() const;

    /**
     * @brief Run a function in the thread that services this link.
     *
     * The link is not thread-safe: submitOutput(), setStatusMessage(), raiseError() and
     * every other call must happen in the thread that calls awaitData() or awaitDataForever().
     * Threads of a module (e.g. a worker that does heavy processing) use this function
     * to hand such calls over to the link thread.
     *
     * This function may be called from any thread. If the link thread is waiting for data,
     * it is woken up immediately and runs @p fn before it waits again. Functions run in the
     * order they were posted, and only while the link thread is in one of the awaitData functions.
     * There is no limit on the number of pending functions, so callers that produce work
     * faster than the link thread can complete it need to throttle themselves.
     *
     * Must not be called while the link is being destroyed. Pending functions that never ran
     * are dropped when the link is destroyed.
     *
     * @param fn The function to run in the link thread.
     */
    void postToLinkThread(std::function<void()> fn);

    [[nodiscard]] ModuleState state() const;
    void setState(ModuleState state);

    /**
     * @brief Returns true if a shutdown (via IPC or SIGTERM/SIGINT) has been requested.
     *
     * Callers with their own spin loops should check this flag and exit promptly.
     */
    [[nodiscard]] bool isShutdownPending() const;
    void setShutdownPending(bool pending);

    void setStatusMessage(const std::string &message);

    int maxRealtimePriority() const;

    [[nodiscard]] std::vector<std::shared_ptr<InputPortInfo>> inputPorts() const;
    [[nodiscard]] std::vector<std::shared_ptr<OutputPortInfo>> outputPorts() const;

    /**
     * Declare a new input port for this module.
     *
     * Must be called at initialization time to tell Syntalos the port topology
     * for this module. Will return an error if an invalid type is passed
     * or communication with Syntalos failed.
     * If called for an existing port with the same ID and data type, it will
     * be updated and returned instead. Trying to change the data type on an
     * existing port is an error.
     *
     * Ports can not be changed while a run is active, and an error is returned
     * in that case and nothing is changed.
     *
     * @param id     Unique port identifier string.
     * @param title  Human-readable port title shown in the flow graph.
     * @param typeId Data type ID (e.g. DataType.Frame, DataType.TableRow).
     * @returns InputPortInfo handle.
     */
    auto registerInputPort(const std::string &id, const std::string &title, BaseDataType::TypeId typeId)
        -> std::expected<std::shared_ptr<InputPortInfo>, std::string>;

    /**
     * Declare a new output port for this module.
     *
     * Must be called at initialization time to tell Syntalos the port topology
     * for this module. Will return an error if an invalid type is passed
     * or communication with Syntalos failed.
     * If called for an existing port with the same ID and data type, it will
     * be updated and returned instead. Trying to change the data type on an
     * existing port is an error.
     *
     * Ports can not be changed while a run is active, and an error is returned
     * in that case and nothing is changed.
     *
     * @param id       Unique port identifier string.
     * @param title    Human-readable port title shown in the flow graph.
     * @param typeId   Data type ID (e.g. DataType.Frame, DataType.TableRow).
     * @param metadata Metadata associated with this port.
     * @returns OutputPortInfo handle.
     */
    auto registerOutputPort(
        const std::string &id,
        const std::string &title,
        BaseDataType::TypeId typeId,
        const MetaStringMap &metadata = {}) -> std::expected<std::shared_ptr<OutputPortInfo>, std::string>;

    /**
     * Send the settings of a port to Syntalos, after they were changed.
     *
     * This covers what a module may change at any time, like the metadata and dormant
     * flag of an output port and the rate limit of an input port.
     */
    void updateInputPort(const std::shared_ptr<InputPortInfo> &iport);
    void updateOutputPort(const std::shared_ptr<OutputPortInfo> &oport);

    /**
     * Remove a port from this module.
     *
     * The port can not be used afterwards. Ports can not be removed while a run is active:
     * Syntalos refuses the removal then and an error is returned, the port stays intact
     * and usable in that case.
     */
    auto removeInputPort(const std::shared_ptr<InputPortInfo> &iport) -> std::expected<void, std::string>;
    auto removeOutputPort(const std::shared_ptr<OutputPortInfo> &oport) -> std::expected<void, std::string>;

    /**
     * @brief Drop all registered ports.
     *
     * This tears down every IPC publisher/subscriber and clears the port lists,
     * so the next round of registerInputPort() / registerOutputPort() calls starts
     * from a clean slate. Ports that Syntalos refuses to remove, because a run is
     * active, are kept.
     */
    void resetPorts();

    /**
     * @brief Send data on an output port.
     *
     * @return False if the data could not be sent, or was dropped because the port is dormant.
     */
    bool submitOutput(const std::shared_ptr<OutputPortInfo> &oport, const BaseDataType &data);

    /**
     * @brief Create a synchronizer for a monotonic counter at the given frequency.
     *
     * Must be called while the module is in PREPARING, READY or RUNNING state,
     * and is only valid for the current run..
     *
     * @param frequencyHz The expected sampling frequency of the counter.
     * @param id          Optional synchronizer id; if empty, the module instance id is used.
     */
    std::unique_ptr<FreqCounterSynchronizer> initCounterSynchronizer(double frequencyHz, const std::string &id = {});

    /**
     * @brief Create a synchronizer for an external steady monotonic clock.
     *
     * Must be called while the module is in PREPARING, READY or RUNNING state,
     * and is only valid for the current run.
     *
     * @param expectedFrequencyHz Optional expected acquisition frequency in Hz; if > 0 it
     *                            auto-tunes calibration point count and tolerance.
     * @param id                  Optional synchronizer id; if empty, the module instance id is used.
     */
    std::unique_ptr<SecondaryClockSynchronizer> initClockSynchronizer(
        double expectedFrequencyHz = 0,
        const std::string &id = {});

private:
    explicit SyntalosLink(const std::string &instanceId);
    friend std::unique_ptr<SyntalosLink> initSyntalosModuleLink(const ModuleInitOptions &optn);

private:
    class Private;
    std::unique_ptr<Private> d;

    void processPendingControl();
};

struct ModuleInitOptions {
    bool renameThread{false}; // If set, adjust the thread name / process name to the Syntalos module name
};

std::unique_ptr<SyntalosLink> initSyntalosModuleLink(const ModuleInitOptions &optn = {});

/**
 * @brief Get the persistent cache directory for a module.
 *
 * Resolves to `<Syntalos data root>/cache/modules/<module-type-id>`. The directory is
 * shared between all instances of the module and is intended for data that
 * can be regenerated or re-downloaded.
 *
 * The module type ID is provided by Syntalos when it launches the module, so this
 * function will fail for modules that were not launched by Syntalos.
 *
 * @param create If true, the directory is created if it does not exist yet.
 * @return The absolute path, or an error message if the module type ID is missing
 *         or invalid, or the directory could not be created.
 */
auto moduleCacheDir(bool create = true) -> std::expected<fs::path, std::string>;

/// The module type ID comes from Syntalos, a string here would silently be read as "create"
void moduleCacheDir(const char *) = delete;

/**
 * @brief Get the directory the module is installed in / run from.
 *
 * This is the directory containing the module's module.toml, and can be used to
 * locate data files that are shipped with the module. Depending on how Syntalos
 * was run, it may be located in the build tree, a system location or a Flatpak bundle.
 *
 * The location is provided by Syntalos when it launches the module. If it is not set,
 * the directory containing the running executable is used instead.
 *
 * @return The absolute, canonical path, or an error message if the directory could
 *         not be determined or does not exist.
 */
auto moduleDataDir() -> std::expected<fs::path, std::string>;

} // namespace Syntalos
