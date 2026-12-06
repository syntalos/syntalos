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

#include <iostream>
#include <syntalos-datactl>

#include "syntaloslink.h"

namespace Syntalos
{

template<typename T>
    requires std::is_base_of_v<BaseDataType, T>
class OutputPortLink;

class FreqCounterSynchronizer;
class SecondaryClockSynchronizer;

/**
 * @brief Convenience interface to write an OOP Syntalos module
 */
class SyntalosLinkModule
{
public:
    explicit SyntalosLinkModule(SyntalosLink *slink);
    virtual ~SyntalosLinkModule();

    SyntalosLinkModule(const SyntalosLinkModule &) = delete;
    SyntalosLinkModule &operator=(const SyntalosLinkModule &) = delete;

    void raiseError(const std::string &message);
    void raiseError(const std::string &title, const std::string &message);

    void awaitData(int timeoutUsec = -1);

    ModuleState state() const;
    void setState(ModuleState state);

    void setStatusMessage(const std::string &message);

    /**
     * @brief Run a function in the thread that services the link.
     *
     * Use this to submit output or change state from a thread of your own.
     * Safe to call from any thread, see SyntalosLink::postToLinkThread() for details.
     */
    void postToLinkThread(std::function<void()> fn);

    virtual bool prepare();
    virtual void start();
    virtual void stop();

    /**
     * Called when Syntalos wants this module to quit.
     */
    virtual void shutdown();

protected:
    /**
     * Convenience helper for std::expected
     */
    template<typename T>
    T unwrapOrAbort(std::expected<T, std::string> result, std::string_view context = {})
    {
        if (!result) {
            if (context.empty())
                std::cerr << "Fatal: " << context << ": " << result.error() << std::endl;
            else
                std::cerr << "Fatal: " << result.error() << std::endl;
            std::abort();
        }
        return std::move(*result);
    }

    /**
     * The global experiment timer.
     */
    [[nodiscard]] std::shared_ptr<SyncTimer> timer() const;

    /**
     * Information about the current test subject.
     * Refreshed before prepare() is called.
     */
    const TestSubjectInfo &testSubject() const;

    /**
     * Information about the current run (subject, experiment ID, UUID, EDL root group, etc.).
     * Refreshed before prepare() is called and only valid for that run.
     */
    const LinkRunInfo &runInfo() const;

    /**
     * @brief Create (or return cached) the default dataset for this module.
     *
     * Uses MUST_CREATE semantics; fails if the name is already taken in the assigned root group.
     * The result is cached for the current run: repeated calls return the same dataset.
     *
     * @param preferredName Dataset name; defaults to the module name if empty.
     */
    auto createDefaultDataset(const std::string &preferredName = {})
        -> std::expected<std::shared_ptr<EDLDataset>, std::string>;

    /**
     * @brief Create a new dataset in the given group.
     *
     * Uses MUST_CREATE semantics: fails if a dataset with that name already exists
     * in the group (both locally and on the master side).
     *
     * @param parent Group to create the dataset in.
     * @param name   Dataset name.
     */
    auto createDatasetInGroup(const std::shared_ptr<EDLGroup> &parent, const std::string &name)
        -> std::expected<std::shared_ptr<EDLDataset>, std::string>;

    /**
     * @brief Create (or open) a sub-group under the module's assigned root.
     *
     * Uses CREATE_OR_OPEN semantics: safe to call multiple times with the same name.
     *
     * @param name Group name.
     */
    auto createStorageGroup(const std::string &name) -> std::expected<std::shared_ptr<EDLGroup>, std::string>;

    /**
     * @brief Create (or open) a sub-group under an existing group.
     */
    auto createStorageGroup(const std::shared_ptr<EDLGroup> &parent, const std::string &name)
        -> std::expected<std::shared_ptr<EDLGroup>, std::string>;

    /**
     * @brief Register an output port for this module
     *
     * This function should be called in the module's constructor to publish the intent
     * to produce an output stream of type T. Other modules may subscribe to this stream.
     *
     * @returns A reference to the output port, which can be used to submit new data
     */
    template<typename T>
        requires std::is_base_of_v<BaseDataType, T>
    auto registerOutputPort(const std::string &id, const std::string &title = {}, const MetaStringMap &metadata = {})
        -> std::expected<std::shared_ptr<OutputPortLink<T>>, std::string>
    {
        auto opInfo = m_slink->registerOutputPort(
            id,
            title,
            static_cast<BaseDataType::TypeId>(syDataTypeId<T>()),
            metadata);
        if (!opInfo.has_value())
            return std::unexpected(opInfo.error());

        auto oport = std::shared_ptr<OutputPortLink<T>>(new OutputPortLink<T>(this, *opInfo));
        return oport;
    }
    template<typename T>
        requires std::is_base_of_v<BaseDataType, T>
    auto registerOutputPortOrAbort(
        const std::string &id,
        const std::string &title = {},
        const MetaStringMap &metadata = {}) -> std::shared_ptr<OutputPortLink<T>>
    {
        return unwrapOrAbort(registerOutputPort<T>(id, title, metadata));
    }

    /**
     * @brief Register an input port for this module
     *
     * This function should be called in the module's constructor to publish the intent
     * to accept input stream subscriptions of type T. The user may subscribe this module
     * to other modules which produce the data it accepts.
     *
     * In order to receive data, a callback function to be called when new data is available
     * must also be provided.
     */
    template<typename T, typename U>
        requires std::is_base_of_v<BaseDataType, T>
    auto registerInputPort(const std::string &id, const std::string &title, U *instance, void (U::*fn)(const T &data))
        -> std::expected<std::shared_ptr<InputPortInfo>, std::string>
    {
        auto res = m_slink->registerInputPort(id, title, static_cast<BaseDataType::TypeId>(syDataTypeId<T>()));
        if (!res.has_value())
            return res;

        auto iport = *res;
        // SyntalosLink does the source-to-target deserialization (and any compatible-type
        // conversion) at connect time, then invokes this callback with the already-typed value.
        // So a single static_cast to T is safe here.
        iport->setNewDataCallback([instance, fn](BaseDataType &data) {
            std::invoke(fn, instance, static_cast<const T &>(data));
        });

        return iport;
    }
    template<typename T, typename U>
        requires std::is_base_of_v<BaseDataType, T>
    auto registerInputPortOrAbort(
        const std::string &id,
        const std::string &title,
        U *instance,
        void (U::*fn)(const T &data)) -> std::shared_ptr<InputPortInfo>
    {
        return unwrapOrAbort(registerInputPort<T, U>(id, title, instance, fn));
    }

    /**
     * @brief Create a frequency-counter synchronizer for the current run.
     *
     * Must be called while the module is preparing or running.
     */
    std::unique_ptr<FreqCounterSynchronizer> initCounterSynchronizer(double frequencyHz, const std::string &id = {});

    /**
     * @brief Create a secondary-clock synchronizer for the current run.
     *
     * Must be called while the module is preparing or running.
     */
    std::unique_ptr<SecondaryClockSynchronizer> initClockSynchronizer(
        double expectedFrequencyHz = 0,
        const std::string &id = {});

    /**
     * Called when settings should be saved.
     *
     * @param settings The settings data.
     * @param baseDir Base directory where the settings file will be stored.
     */
    virtual void saveSettings(ByteVector &settings, const fs::path &baseDir);

    /**
     * Called when settings should be loaded.
     *
     * @param settings The settings data.
     * @param baseDir Base directory from where the settings were loaded.
     * @return Return true if loading was successful, false on error.
     */
    virtual bool loadSettings(const ByteVector &settings, const fs::path &baseDir);

protected:
    bool m_running;

private:
    template<typename T>
        requires std::is_base_of_v<BaseDataType, T>
    friend class OutputPortLink;

    class Private;
    std::unique_ptr<Private> d;
    SyntalosLink *m_slink;
};

/**
 * @brief Reference for an output port to emit new data
 */
template<typename T>
    requires std::is_base_of_v<BaseDataType, T>
class OutputPortLink
{
public:
    OutputPortLink(const OutputPortLink &) = delete;
    OutputPortLink &operator=(const OutputPortLink &) = delete;

    std::string id() const
    {
        return m_info->id();
    }

    int dataTypeId() const
    {
        return m_info->dataTypeId();
    }

    void setMetadataVar(const std::string &key, const MetaValue &value)
    {
        m_info->setMetadataValue(key, value);
        m_mod->m_slink->updateOutputPort(m_info);
    }

    /**
     * @brief Mark this port as dormant for the current run.
     *
     * Must be called in prepare(), see OutputPortInfo::setDormant() for details.
     */
    void setDormant(bool dormant)
    {
        m_info->setDormant(dormant);
        m_mod->m_slink->updateOutputPort(m_info);
    }

    [[nodiscard]] bool isDormant() const
    {
        return m_info->isDormant();
    }

    bool submit(const T &data)
    {
        return m_mod->m_slink->submitOutput(m_info, data);
    }

private:
    friend SyntalosLinkModule;
    explicit OutputPortLink(SyntalosLinkModule *mod, std::shared_ptr<OutputPortInfo> pinfo)
    {
        m_mod = mod;
        m_info = std::move(pinfo);
    }

private:
    std::shared_ptr<OutputPortInfo> m_info;
    SyntalosLinkModule *m_mod;
};

} // namespace Syntalos
