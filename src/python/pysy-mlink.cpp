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

#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include "pysy-mlink.h"

#include <glib.h>

#include <chrono>
#include <iostream>
#include <pybind11/chrono.h>
#include <pybind11/functional.h>
#include <pybind11/native_enum.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include <pybind11/stl_bind.h>
#include <pybind11/stl/filesystem.h>
#include <pybind11/eigen.h>
#include <stdexcept>

#include <syntalos-mlink>
#include "cvnp/cvnp.h"
#include "datactl/datatypes.h"
#include "datactl/frametype.h"
#include "sydatatopy.h" // needed for stream data type conversion

namespace py = pybind11;

class PySyLinkManager;
static SyntalosLink *getActiveLink();

// Global Python interface object for the Syntalos link
static PySyLinkManager *g_pslMgr = nullptr;

using PyNewDataFn = std::function<void(const py::object &obj)>;

SyntalosPyError::SyntalosPyError(const char *what_arg)
    : std::runtime_error(what_arg) {};
SyntalosPyError::SyntalosPyError(const std::string &what_arg)
    : std::runtime_error(what_arg) {};

/**
 * Handle interpreter errors properly, and forward them to the frontend if sensible.
 *
 * This helper function should be called in a catch() scope.
 * @returns True if the error was handled, False if it should be rethrown.
 */
static bool handlePyError(SyntalosLink *m_slink, const py::error_already_set &e)
{
    // always gracefully handle errors by sending them to the frontend, if we can
    if (m_slink == nullptr)
        return false;
    if (m_slink->state() != ModuleState::ERROR)
        m_slink->raiseError(e.what());

    // let Python/interpreter shutdown semantics propagate (we also treat any assertion failure as fatal)
    if (e.matches(PyExc_SystemExit) || e.matches(PyExc_KeyboardInterrupt) || e.matches(PyExc_GeneratorExit)
        || e.matches(PyExc_AssertionError)) {
        m_slink->setShutdownPending(true);
        return false;
    }

    return true;
}

/**
 * Python binding for a Syntalos input port.
 */
struct InputPort {
    InputPort(const std::shared_ptr<InputPortInfo> &iport)
        : _iport(iport)
    {
        _id = _iport->id();
        _dataTypeId = _iport->dataTypeId();
    }

    void set_on_data(PyNewDataFn fn)
    {
        _on_data_cb = std::move(fn);
        if (!_on_data_cb) {
            _iport->setNewDataCallback(nullptr);
            return;
        }

        // Resolve the typed py::cast function once, based on our declared input type.
        // SyntalosLink does the source-to-declared type conversion before invoking us, so
        // we only need to find the concrete C++ class matching dataTypeId once here.
        std::function<py::object(BaseDataType &)> caster;
        forEachStreamType([&](auto tag) {
            using T = typename decltype(tag)::type;
            if (syDataTypeId<T>() != _dataTypeId)
                return false;
            caster = [](BaseDataType &d) {
                return py::cast(std::move(static_cast<T &>(d)));
            };
            return true;
        });
        if (!caster)
            throw SyntalosPyError(std::format("Unknown declared input type on port: {}", _id));

        _iport->setNewDataCallback([this, caster = std::move(caster)](BaseDataType &data) {
            try {
                _on_data_cb(caster(data));
            } catch (py::error_already_set &e) {
                if (!handlePyError(getActiveLink(), e))
                    throw;
            }
        });
    }

    [[nodiscard]] PyNewDataFn get_on_data() const
    {
        return _on_data_cb;
    }

    [[nodiscard]] MetaStringMap metadata() const
    {
        return _iport->metadata();
    }

    void set_throttle_items_per_sec(uint itemsPerSec)
    {
        _iport->setThrottleItemsPerSec(itemsPerSec);
        getActiveLink()->updateInputPort(_iport);
    }

    [[nodiscard]] bool is_dormant() const
    {
        return _iport->isDormant();
    }

    std::string _id;
    int _dataTypeId;
    const std::shared_ptr<InputPortInfo> _iport;
    PyNewDataFn _on_data_cb;
};

/**
 * Python binding for a Syntalos output port.
 */
struct OutputPort {
    OutputPort(const std::shared_ptr<OutputPortInfo> &oport)
        : _oport(oport)
    {
        _id = _oport->id();
        _dataTypeId = _oport->dataTypeId();
    }

    bool _submit_output_private(const py::object &pyObj)
    {
        auto slink = getActiveLink();
        bool submitted = false;
        const bool handled = forEachStreamType([&](auto tag) {
            using T = typename decltype(tag)::type;
            if (syDataTypeId<T>() != _oport->dataTypeId())
                return false;
            if constexpr (std::is_same_v<T, TableRow>) {
                // value-cast for sequence-construction path from Python list-like objects
                auto row = py::cast<TableRow>(pyObj);
                submitted = slink->submitOutput(_oport, row);
            } else {
                submitted = slink->submitOutput(_oport, py::cast<const T &>(pyObj));
            }
            return true;
        });
        return handled && submitted;
    }

    [[noreturn]] static void _throw_submit_failed()
    {
        throw SyntalosPyError(
            "Data submission failed: "
            "Tried to send data via output port that can't carry it (sent data and port type are mismatched, or "
            "data can't be serialized).");
    }

    template<typename T>
    void _submit_typed_or_throw(const T &obj)
    {
        // data sent to a dormant port is dropped (and logged by the link), that is not an error
        if (!getActiveLink()->submitOutput(_oport, obj) && !_oport->isDormant())
            _throw_submit_failed();
    }

    void submit(const py::object &pyObj)
    {
        if (!_submit_output_private(pyObj) && !_oport->isDormant())
            _throw_submit_failed();
    }

    void set_dormant(bool dormant)
    {
        _oport->setDormant(dormant);
        getActiveLink()->updateOutputPort(_oport);
    }

    [[nodiscard]] bool is_dormant() const
    {
        return _oport->isDormant();
    }

    void _set_metadata_value_private(const std::string &key, const MetaValue &value)
    {
        auto slink = getActiveLink();
        _oport->setMetadataValue(key, value);
        slink->updateOutputPort(_oport);
    }

    void set_metadata_value(const std::string &key, const py::object &obj)
    {
        if (PyLong_CheckExact(obj.ptr())) {
            // we have an integer type
            _set_metadata_value_private(key, obj.cast<int64_t>());
        } else if (py::isinstance<py::float_>(obj)) {
            _set_metadata_value_private(key, obj.cast<double>());
        } else if (PyUnicode_CheckExact(obj.ptr())) {
            // we have a (unicode) string type
            _set_metadata_value_private(key, obj.cast<std::string>());
        } else if (py::isinstance<MetaSize>(obj)) {
            _set_metadata_value_private(key, obj.cast<MetaSize>());
        } else if (PyList_Check(obj.ptr())) {
            const auto pyList = obj.cast<py::list>();
            const auto pyListLen = py::len(pyList);
            if (pyListLen == 0)
                return;
            MetaArray varList;
            varList.reserve(pyListLen);
            for (size_t i = 0; i < pyListLen; i++) {
                const auto lo = pyList[i];
                if (PyLong_CheckExact(lo.ptr())) {
                    varList.push_back(lo.cast<int64_t>());
                } else if (PyUnicode_CheckExact(lo.ptr())) {
                    varList.push_back(lo.cast<std::string>());
                } else {
                    throw SyntalosPyError(
                        std::string("Invalid type found in list metadata entry: ")
                        + lo.attr("__class__").attr("__name__").cast<std::string>());
                }
            }
            _set_metadata_value_private(key, varList);
        } else {
            throw SyntalosPyError(
                std::string("Cannot set metadata value of type: ")
                + obj.attr("__class__").attr("__name__").cast<std::string>());
        }
    }

    void set_metadata_value_size(const std::string &key, const py::object &value)
    {
        // Accept a MetaSize object directly
        if (py::isinstance<MetaSize>(value)) {
            _set_metadata_value_private(key, value.cast<MetaSize>());
            return;
        }

        if (!py::isinstance<py::sequence>(value))
            throw SyntalosPyError("Expected a MetaSize or a [width, height] sequence.");
        if (py::len(value) != 2)
            throw SyntalosPyError("Size sequence must have exactly two entries: [width, height].");

        const auto seq = value.cast<py::sequence>();
        _set_metadata_value_private(key, MetaSize(seq[0].cast<int32_t>(), seq[1].cast<int32_t>()));
    }

    void set_metadata(const MetaStringMap &metadata)
    {
        auto slink = getActiveLink();
        _oport->setMetadata(metadata);
        slink->updateOutputPort(_oport);
    }

    std::string _id;
    int _dataTypeId;
    const std::shared_ptr<OutputPortInfo> _oport;
};

using PySaveSettingsFn = std::function<ByteVector(const fs::path &baseDir)>;

/**
 * Central link object for Syntalos Python modules.
 *
 * Returned by init_link() and exposed to Python as syntalos_mlink.SyntalosLink.
 * It serves as both the connection to Syntalos and the registry for all
 * lifecycle callbacks.
 */
class PySyLinkManager
{
private:
    SyntalosLink *m_slink;
    std::unique_ptr<SyntalosLink> m_ownedSLink;

    PrepareRunFn m_prepareFn;
    StartFn m_startFn;
    StopFn m_stopFn;

    PySaveSettingsFn m_saveSettingsFn;
    LoadSettingsFn m_loadSettingsFn;

    ShowSettingsFn m_showSettingsFn;
    ShowDisplayFn m_showDisplayFn;

    ModuleNameChangedFn m_moduleNameChangedFn;

public:
    /**
     * Standalone mode: creates and owns a new SyntalosLink.
     */
    PySyLinkManager(const ModuleInitOptions &optn = {})
    {
        ModuleInitOptions newOptn = optn;
        py::module_ sptMod;
        if (newOptn.renameThread) {
            // To fully rename the process, we would need access to the original
            // argv[], which Python does not provide. Rather than doing the horrendous
            // memory-scanning of setproctitle ourselves, we might as well call the real
            // thing, if it is installed.
            try {
                sptMod = py::module_::import("setproctitle");
            } catch (py::error_already_set &e) {
                if (!e.matches(PyExc_ImportError))
                    throw;
            }

            // if we have setproctitle, we prefer it over Syntalos' simple thread-renaming
            if (sptMod)
                newOptn.renameThread = false;
        }

        // connect
        m_ownedSLink = initSyntalosModuleLink(newOptn);
        m_slink = m_ownedSLink.get();

        // do the renaming, if the user wanted it
        if (optn.renameThread && sptMod)
            sptMod.attr("setproctitle")(m_slink->instanceId());
    }

    /**
     * PyWorker mode: borrows an existing SyntalosLink (caller retains ownership).
     */
    PySyLinkManager(SyntalosLink *borrowedLink)
        : m_slink(borrowedLink)
    {
    }

    PySyLinkManager(const PySyLinkManager &) = delete;
    PySyLinkManager &operator=(const PySyLinkManager &) = delete;
    ~PySyLinkManager()
    {
        cleanup();
    }

    /**
     * Drops all Python-capturing callbacks and (in standalone mode) destroys
     * the underlying SyntalosLink. Safe to call multiple times, but the object
     * must not be used anymore after calling this function.
     * /!\ This must only ever be called by Python when the object will be destroyed anyway!
     */
    void cleanup()
    {
        if (!m_slink)
            return;

        // Drop all C++ callbacks that capture Python objects while the interpreter
        // is still in a valid state.
        for (const auto &iport : m_slink->inputPorts()) {
            iport->setNewDataRawCallback(nullptr);
            iport->setNewDataCallback(nullptr);
        }

        m_slink->setPrepareRunCallback(nullptr);
        m_slink->setStartCallback(nullptr);
        m_slink->setStopCallback(nullptr);

        m_slink->setSaveSettingsCallback(nullptr);
        m_slink->setLoadSettingsCallback(nullptr);

        m_slink->setShowSettingsCallback(nullptr);
        m_slink->setShowDisplayCallback(nullptr);

        m_slink->setModuleNameChangedCallback(nullptr);

        // In standalone mode, destroy the SyntalosLink now (while interpreter is valid).
        // In pyworker mode m_ownedSLink is empty, so this is a no-op.
        m_ownedSLink.reset();
        m_slink = nullptr;

        if (g_pslMgr == this)
            g_pslMgr = nullptr;
    }

    [[nodiscard]] SyntalosLink *link() const
    {
        return m_slink;
    }

    void setOnPrepare(PrepareRunFn fn)
    {
        m_prepareFn = std::move(fn);
        if (!m_prepareFn) {
            m_slink->setPrepareRunCallback([this]() {
                m_slink->setState(ModuleState::READY);
                return true;
            });
            return;
        }

        m_slink->setPrepareRunCallback([this]() {
            try {
                bool result = m_prepareFn();
                if (result) {
                    m_slink->setState(ModuleState::READY);
                    return true;
                }
                if (m_slink->state() != ModuleState::ERROR)
                    m_slink->raiseError("Module preparation failed (prepare() returned False).");
            } catch (py::error_already_set &e) {
                if (!handlePyError(m_slink, e))
                    throw;
            }

            return false;
        });
    }

    auto onPrepare()
    {
        return m_prepareFn;
    }

    void setOnStart(StartFn fn)
    {
        m_startFn = std::move(fn);
        if (!m_startFn) {
            m_slink->setStartCallback(nullptr);
            return;
        }

        m_slink->setStartCallback([this]() {
            m_slink->setState(ModuleState::RUNNING);
            try {
                m_startFn();
            } catch (py::error_already_set &e) {
                if (!handlePyError(m_slink, e))
                    throw;
            }
        });
    }

    auto onStart()
    {
        return m_startFn;
    }

    void setOnStop(StopFn fn)
    {
        m_stopFn = std::move(fn);
        if (!m_stopFn) {
            m_slink->setStopCallback(nullptr);
            return;
        }

        m_slink->setStopCallback([this]() {
            try {
                m_stopFn();
            } catch (py::error_already_set &e) {
                if (!handlePyError(m_slink, e))
                    throw;
            }
            m_slink->setState(ModuleState::IDLE);
        });
    }

    auto onStop()
    {
        return m_stopFn;
    }

    void setOnShowSettings(ShowSettingsFn fn)
    {
        m_showSettingsFn = std::move(fn);
        if (!m_showSettingsFn) {
            m_slink->setShowSettingsCallback(nullptr);
            return;
        }

        m_slink->setShowSettingsCallback([this]() {
            try {
                m_showSettingsFn();
            } catch (py::error_already_set &e) {
                if (!handlePyError(m_slink, e))
                    throw;
            }
        });
    }

    auto onShowSettings()
    {
        return m_showSettingsFn;
    }

    void setOnShowDisplay(ShowDisplayFn fn)
    {
        m_showDisplayFn = std::move(fn);
        if (!m_showDisplayFn) {
            m_slink->setShowDisplayCallback(nullptr);
            return;
        }

        m_slink->setShowDisplayCallback([this]() {
            try {
                m_showDisplayFn();
            } catch (py::error_already_set &e) {
                if (!handlePyError(m_slink, e))
                    throw;
            }
        });
    }

    auto onShowDisplay()
    {
        return m_showDisplayFn;
    }

    void setOnModuleNameChanged(ModuleNameChangedFn fn)
    {
        m_moduleNameChangedFn = std::move(fn);
        if (!m_moduleNameChangedFn) {
            m_slink->setModuleNameChangedCallback(nullptr);
            return;
        }

        m_slink->setModuleNameChangedCallback([this](const std::string &name) {
            try {
                m_moduleNameChangedFn(name);
            } catch (py::error_already_set &e) {
                if (!handlePyError(m_slink, e))
                    throw;
            }
        });
    }

    auto onModuleNameChanged()
    {
        return m_moduleNameChangedFn;
    }

    std::string moduleName()
    {
        return m_slink->moduleName();
    }

    void setOnSaveSettings(PySaveSettingsFn fn)
    {
        m_saveSettingsFn = std::move(fn);
        if (!m_saveSettingsFn) {
            m_slink->setSaveSettingsCallback(nullptr);
            return;
        }

        m_slink->setSaveSettingsCallback([this](ByteVector &settings, const fs::path &baseDir) {
            try {
                settings = m_saveSettingsFn(baseDir);
                return true;
            } catch (py::error_already_set &e) {
                if (!handlePyError(m_slink, e))
                    throw;
                return false;
            }
        });
    }

    auto onSaveSettings()
    {
        return m_saveSettingsFn;
    }

    void setOnLoadSettings(LoadSettingsFn fn)
    {
        m_loadSettingsFn = std::move(fn);
        if (!m_loadSettingsFn) {
            m_slink->setLoadSettingsCallback(nullptr);
            return;
        }

        m_slink->setLoadSettingsCallback([this](const ByteVector &settings, const fs::path &baseDir) {
            try {
                return m_loadSettingsFn(settings, baseDir);
            } catch (py::error_already_set &e) {
                if (!handlePyError(m_slink, e))
                    throw;
                return false;
            }
        });
    }

    auto onLoadSettings()
    {
        return m_loadSettingsFn;
    }

    /**
     * Declare a new input port for this module.
     */
    InputPort registerInputPort(const std::string &id, const std::string &title, BaseDataType::TypeId data_type)
    {
        if (auto res = m_slink->registerInputPort(id, title, data_type); res.has_value())
            return {*res};
        else
            throw std::runtime_error(res.error());
    }

    /**
     * Declare a new output port for this module.
     */
    OutputPort registerOutputPort(const std::string &id, const std::string &title, BaseDataType::TypeId data_type)
    {
        if (auto res = m_slink->registerOutputPort(id, title, data_type); res.has_value())
            return {*res};
        else
            throw std::runtime_error(res.error());
    }

    /**
     * Signal IDLE without entering the event loop (for custom loops).
     */
    void signalIdle()
    {
        m_slink->setState(ModuleState::IDLE);
    }

    void setStatusMessage(const std::optional<std::string> &message)
    {
        m_slink->setStatusMessage(message.value_or(std::string()));
    }

    /**
     * Returns true if the experiment is currently running.
     */
    bool isRunning()
    {
        return m_slink->state() == ModuleState::RUNNING && !m_slink->isShutdownPending();
    }

    /**
     * Returns true if the module was asked to shut down.
     */
    bool isShutdownPending()
    {
        return m_slink->isShutdownPending();
    }

    /**
     * Descriptor an external event loop can watch to learn when the link has to be serviced.
     */
    int eventFd()
    {
        return m_slink->eventFd();
    }

    /**
     * Single-shot data poll (for custom event loops).
     */
    void awaitData(int timeoutUsec)
    {
        m_slink->awaitData(timeoutUsec);
    }

    /**
     * Signal IDLE (initialization complete) and run the built-in event loop.
     */
    void awaitDataForever(std::function<void()> eventFn)
    {
        signalIdle();

        std::function<void()> evtFn = nullptr;
        if (eventFn) {
            evtFn = [eventFn = std::move(eventFn), this]() {
                try {
                    eventFn();
                } catch (py::error_already_set &e) {
                    if (!handlePyError(m_slink, e))
                        throw;
                }
            };
        }

        m_slink->awaitDataForever(evtFn, 25 * 1000); // 25ms interval keeps GLib sources responsive
    }

    bool allowAsyncStart()
    {
        return m_slink->allowAsyncStart();
    }

    void setAllowAsyncStart(bool allow)
    {
        m_slink->setAllowAsyncStart(allow);
    }

    py::bytes runUuid()
    {
        const auto &uuid = m_slink->runInfo().uuid.bytes;
        return py::bytes(reinterpret_cast<const char *>(uuid.data()), uuid.size());
    }

    const LinkRunInfo &runInfo()
    {
        return m_slink->runInfo();
    }

    std::shared_ptr<EDLGroup> rootGroup()
    {
        auto g = m_slink->runInfo().rootGroup;
        if (!g)
            throw SyntalosPyError("No EDL root group available (PrepareRun not received yet).");
        return g;
    }

    std::shared_ptr<EDLDataset> createDefaultDataset(const std::string &preferredName)
    {
        auto res = m_slink->createDefaultDataset(preferredName);
        if (!res)
            throw SyntalosPyError(res.error());
        return *res;
    }

    std::shared_ptr<EDLGroup> createStorageGroup(const std::string &name)
    {
        auto res = m_slink->createStorageGroup(name);
        if (!res)
            throw SyntalosPyError(res.error());
        return *res;
    }

    std::shared_ptr<EDLDataset> createDatasetInGroup(const std::shared_ptr<EDLGroup> &parent, const std::string &name)
    {
        auto res = m_slink->reserveEdlDataset(parent, name);
        if (!res)
            throw SyntalosPyError(res.error());
        return *res;
    }

    std::shared_ptr<FreqCounterSynchronizer> initCounterSynchronizer(double frequencyHz, const std::string &id)
    {
        auto sync = m_slink->initCounterSynchronizer(frequencyHz, id);
        if (!sync)
            throw SyntalosPyError(
                "Unable to create FreqCounterSynchronizer (module not in PREPARING / READY / RUNNING state).");
        return {std::move(sync)};
    }

    std::shared_ptr<SecondaryClockSynchronizer> initClockSynchronizer(double expectedFrequencyHz, const std::string &id)
    {
        auto sync = m_slink->initClockSynchronizer(expectedFrequencyHz, id);
        if (!sync)
            throw SyntalosPyError(
                "Unable to create SecondaryClockSynchronizer (module not in PREPARING / READY / RUNNING state).");
        return {std::move(sync)};
    }
};

static SyntalosLink *getActiveLink()
{
    if (g_pslMgr == nullptr)
        throw SyntalosPyError("Syntalos Module Link was not initialized. Call `syntalos_mlink.init_link()` first!");
    return g_pslMgr->link();
}

static PySyLinkManager *getActiveManager()
{
    if (g_pslMgr == nullptr)
        throw SyntalosPyError("Syntalos Module Link was not initialized. Call `syntalos_mlink.init_link()` first!");
    return g_pslMgr;
}

/**
 * Python handle for a hardware output line.
 *
 * Construction is side-effect-free; call send_mode() at the start of every
 * run to emit the SetMode command. Subsequent set_value/pulse/set_analog_value
 * calls emit the corresponding LineCommand on the captured port.
 */
struct PyHwOutputLine {
    PyHwOutputLine(OutputPort port, int lineId, bool analog)
        : _port(std::move(port)),
          _lineId(static_cast<uint16_t>(lineId)),
          _analog(analog)
    {
    }

    LineCommand send_mode()
    {
        LineCommand cmd(LineCommandKind::SET_MODE, _lineId);
        cmd.flags = LineModeFlag::IS_OUTPUT;
        if (_analog)
            cmd.flags |= LineModeFlag::ANALOG;
        _port._submit_typed_or_throw(cmd);
        return cmd;
    }

    LineCommand set_value(bool value)
    {
        if (_analog)
            throw SyntalosPyError(
                "set_value() is only valid for digital OutputLine; line " + std::to_string(_lineId)
                + " is analog (use set_analog_value()).");
        LineCommand cmd(LineCommandKind::WRITE_DIGITAL, _lineId, value ? 1u : 0u);
        _port._submit_typed_or_throw(cmd);
        return cmd;
    }

    LineCommand pulse(int duration_usec)
    {
        if (_analog)
            throw SyntalosPyError(
                "pulse() is only valid for digital OutputLine; line " + std::to_string(_lineId) + " is analog.");
        LineCommand cmd(LineCommandKind::WRITE_DIGITAL_PULSE, _lineId, 1u);
        cmd.duration = microseconds_t(duration_usec);
        _port._submit_typed_or_throw(cmd);
        return cmd;
    }

    LineCommand pulse_msec(int duration_msec)
    {
        return pulse(duration_msec * US_PER_MS);
    }

    LineCommand set_analog_value(uint32_t value)
    {
        if (!_analog)
            throw SyntalosPyError(
                "set_analog_value() is only valid for analog OutputLine; line " + std::to_string(_lineId)
                + " is digital (use set_value()).");
        LineCommand cmd(LineCommandKind::WRITE_ANALOG, _lineId, value);
        _port._submit_typed_or_throw(cmd);
        return cmd;
    }

    OutputPort _port;
    uint16_t _lineId;
    bool _analog;
};

/**
 * Pull resistor of a hardware input line.
 */
enum class LinePull {
    NONE,
    DEFAULT, // whatever the device module configured for the line
    UP,
    DOWN,
};

/**
 * Python handle for a hardware input line.
 *
 * Construction is side-effect-free; call send_mode() at the start of every run
 * to emit the SetMode command. Readings arrive as LineReading messages on the
 * consuming module's input port and are matched by line_id.
 */
struct PyHwInputLine {
    PyHwInputLine(OutputPort port, int lineId, bool pullup, bool pulldown, bool analog, std::optional<LinePull> pull)
        : _port(std::move(port)),
          _lineId(static_cast<uint16_t>(lineId)),
          _analog(analog)
    {
        if (pullup || pulldown) {
            if (pull.has_value())
                throw SyntalosPyError("Use either pull or the deprecated pullup/pulldown arguments, not both.");
            if (pullup && pulldown)
                throw SyntalosPyError("An input can not have both a pull-up and a pull-down resistor.");
            if (PyErr_WarnEx(
                    PyExc_DeprecationWarning,
                    "The pullup and pulldown arguments of HwInputLine are deprecated, use pull=LinePull.UP or "
                    "pull=LinePull.DOWN instead.",
                    1)
                < 0)
                throw py::error_already_set();
            pull = pullup ? LinePull::UP : LinePull::DOWN;
        }
        if (analog && pull.has_value())
            throw SyntalosPyError(
                "Line " + std::to_string(_lineId) + " is an analog input, which has no pull resistor to choose.");

        _pull = pull.value_or(LinePull::DEFAULT);
    }

    LineCommand send_mode()
    {
        LineCommand cmd(LineCommandKind::SET_MODE, _lineId);
        cmd.flags = LineModeFlag::IS_INPUT;
        if (_analog) {
            cmd.flags |= LineModeFlag::ANALOG;
        } else {
            switch (_pull) {
            case LinePull::DEFAULT:
                cmd.flags |= LineModeFlag::PULL_DEFAULT;
                break;
            case LinePull::NONE:
                break;
            case LinePull::UP:
                cmd.flags |= LineModeFlag::PULL_UP;
                break;
            case LinePull::DOWN:
                cmd.flags |= LineModeFlag::PULL_DOWN;
                break;
            }
        }
        _port._submit_typed_or_throw(cmd);
        return cmd;
    }

    OutputPort _port;
    uint16_t _lineId;
    bool _analog;
    LinePull _pull;
};

static uint64_t time_since_start_msec()
{
    return getActiveLink()->timer()->timeSinceStartMsec().count();
}

static uint64_t time_since_start_usec()
{
    return getActiveLink()->timer()->timeSinceStartUsec().count();
}

static void println(const std::string &text)
{
    std::cout << text << std::endl;
}

static void raise_error(const std::string &message)
{
    getActiveLink()->raiseError(message);
}

static void wait(uint msec)
{
    auto slink = getActiveLink();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(msec);
    while (std::chrono::steady_clock::now() < deadline)
        slink->awaitData(5 * 1000);
}

static void wait_sec(uint sec)
{
    auto slink = getActiveLink();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(sec);
    while (std::chrono::steady_clock::now() < deadline)
        slink->awaitData(50 * 1000);
}

static bool is_running()
{
    return getActiveManager()->isRunning();
}

static void await_data(int timeout_usec)
{
    getActiveLink()->awaitData(timeout_usec);
}

struct DelayedCallPayload {
    std::function<void()> fn;
};

static gboolean dispatch_delayed_call(gpointer userData)
{
    std::unique_ptr<DelayedCallPayload> payload(static_cast<DelayedCallPayload *>(userData));
    try {
        payload->fn();
    } catch (py::error_already_set &e) {
        if (!handlePyError(getActiveLink(), e))
            throw;
    }
    return G_SOURCE_REMOVE;
}

static void schedule_delayed_call(int delay_msec, const std::function<void()> &fn)
{
    if (delay_msec < 0)
        throw SyntalosPyError("Delay must be positive or zero.");

    auto payload = std::make_unique<DelayedCallPayload>();
    payload->fn = fn;

    g_autoptr(GSource) source = g_timeout_source_new(static_cast<guint>(delay_msec));
    g_source_set_callback(source, &dispatch_delayed_call, payload.release(), nullptr);
    g_source_attach(source, g_main_context_default());
}

static std::optional<InputPort> get_input_port(const std::string &id)
{
    std::shared_ptr<InputPortInfo> res = nullptr;
    for (auto &iport : getActiveLink()->inputPorts()) {
        if (iport->id() == id) {
            res = iport;
            break;
        }
    }
    if (!res)
        return std::nullopt;

    return InputPort(res);
}

static std::optional<OutputPort> get_output_port(const std::string &id)
{
    std::shared_ptr<OutputPortInfo> res = nullptr;
    for (auto &oport : getActiveLink()->outputPorts()) {
        if (oport->id() == id) {
            res = oport;
            break;
        }
    }
    if (!res)
        return std::nullopt;

    return OutputPort(res);
}

static LineCommand new_line_command(LineCommandKind kind, int lineId, uint32_t value = 0)
{
    return {kind, static_cast<uint16_t>(lineId), value};
}

static PySyLinkManager *init_link_impl(const ModuleInitOptions &optn, SyntalosLink *slink = nullptr)
{
    if (g_pslMgr != nullptr)
        throw SyntalosPyError(
            "Syntalos Module Link was already initialized. It is not allowed to run `init_link()` twice!");

    g_pslMgr = (slink != nullptr) ? new PySyLinkManager(slink) : new PySyLinkManager(optn);

    if (slink == nullptr) {
        // Hold a Python-side reference so the wrapper survives until atexit.
        py::object pyObj = py::cast(g_pslMgr, py::return_value_policy::reference);
        // Standalone mode: register a Python atexit handler that calls cleanup().
        // We capture pyObj (not a raw pointer) so that the lambda holds a Python reference to
        // the PySyLinkManager wrapper. Without this, Python GC could collect the wrapper before
        // atexit fires (e.g. when main() returns and the last Python-side reference is released),
        // turning rawMgr into a dangling pointer and causing a crash on cleanup.
        py::module_::import("atexit").attr("register")(py::cpp_function([pyObj]() {
            (void)pyObj; // keep a Python reference alive until atexit invocation
            if (g_pslMgr)
                g_pslMgr->cleanup();
        }));
    }

    return g_pslMgr;
}

static PySyLinkManager *init_link(bool rename_process = false)
{
    return init_link_impl({.renameThread = rename_process}, nullptr);
}

static PySyLinkManager *_init_link_with_handle(SyntalosLink *slink)
{
    if (slink == nullptr)
        throw SyntalosPyError("_init_link_with_handle() requires a valid Syntalos link handle.");
    return init_link_impl({}, slink);
}

#pragma GCC visibility push(default)
PYBIND11_MODULE(syntalos_mlink, m)
{
    m.doc() = "Syntalos Python Module Interface";

    pydef_cvnp(m);
    py::register_exception<SyntalosPyError>(m, "SyntalosPyError");

    /**
     ** MetaSize
     **/

    py::class_<MetaSize>(m, "MetaSize", "Two-dimensional size value used in stream metadata.")
        .def(py::init<>(), "Construct a zero-size MetaSize.")
        .def(py::init<int32_t, int32_t>(), py::arg("width"), py::arg("height"), "Construct with explicit dimensions.")
        .def_readwrite("width", &MetaSize::width, "Width in pixels (or other integer units).")
        .def_readwrite("height", &MetaSize::height, "Height in pixels (or other integer units).")
        .def(
            "__repr__",
            [](const MetaSize &s) {
                return "MetaSize(" + std::to_string(s.width) + ", " + std::to_string(s.height) + ")";
            })
        .def("__eq__", &MetaSize::operator==, py::arg("other"))
        .def("__iter__", [](const MetaSize &s) {
            // Allow unpacking: width, height = meta_size
            return py::iter(py::make_tuple(s.width, s.height));
        });

    /**
     ** Frames
     **/

    py::class_<Frame>(m, "Frame", "A video frame.")
        .def(py::init<>())
        .def_readwrite("index", &Frame::index, "Number of the frame.")
        .def_readwrite("time", &Frame::time, "Time when the frame was recorded, as a duration.")
        .def_readwrite("mat", &Frame::mat, "Frame image data as a NumPy array (OpenCV ``Mat``).")
        // Convenience helpers
        .def_property(
            "time_usec",
            [](const Frame &f) {
                return f.time.count();
            },
            [](Frame &f, uint64_t v) {
                f.time = microseconds_t(v);
            },
            "Time when the frame was recorded, as an integer in µs.");

    /**
     ** Data Type IDs
     **/

    py::enum_<BaseDataType::TypeId>(m, "DataType", "Identifies the data type of a port / stream.")
        .value("ControlCommand", BaseDataType::TypeId::ControlCommand, "Module control command.")
        .value("TableRow", BaseDataType::TypeId::TableRow, "A row of tabular data.")
        .value("Frame", BaseDataType::TypeId::Frame, "A video frame.")
        .value("LineCommand", BaseDataType::TypeId::LineCommand, "Outbound command to a hardware signal line.")
        .value("LineReading", BaseDataType::TypeId::LineReading, "Timestamped reading from a hardware signal line.")
        .value("SignalBlockI16", BaseDataType::TypeId::SignalBlockI16, "A block of 16-bit signed integer samples.")
        .value("SignalBlockU16", BaseDataType::TypeId::SignalBlockU16, "A block of 16-bit unsigned integer samples.")
        .value("SignalBlockI32", BaseDataType::TypeId::SignalBlockI32, "A block of 32-bit integer samples.")
        .value("SignalBlockF32", BaseDataType::TypeId::SignalBlockF32, "A block of 32-bit float samples.");

    /**
     ** Control Command
     **/

    py::enum_<ControlCommandKind>(
        m,
        "ControlCommandKind",
        "The type of a control command sent to controllable modules.")
        .value("UNKNOWN", ControlCommandKind::UNKNOWN)
        .value("START", ControlCommandKind::START, "Start an operation.")
        .value("PAUSE", ControlCommandKind::PAUSE, "Pause an operation; can be resumed with ``START``.")
        .value("STOP", ControlCommandKind::STOP, "Stop an operation.")
        .value("STEP", ControlCommandKind::STEP, "Advance operation by one step.")
        .value("CUSTOM", ControlCommandKind::CUSTOM, "Custom command.");

    py::class_<ControlCommand>(m, "ControlCommand", "A control command for a module.")
        .def(py::init<>())
        .def(py::init<ControlCommandKind>())
        .def_readwrite("kind", &ControlCommand::kind, "The :class:`ControlCommandKind` of this command.")
        .def_property(
            "duration",
            &ControlCommand::getDurationAsInt,
            &ControlCommand::setDuration,
            "Optional duration associated with this command, in milliseconds.")
        .def_readwrite(
            "command",
            &ControlCommand::command,
            "Custom command string (used when ``kind`` is ``CUSTOM``).");

    /**
     ** Line I/O (hardware signal lines)
     **/

    py::enum_<LineCommandKind>(m, "LineCommandKind", "Type of operation requested on a hardware signal line.")
        .value("UNKNOWN", LineCommandKind::UNKNOWN)
        .value("SET_MODE", LineCommandKind::SET_MODE, "Configure a line's direction / mode (uses ``flags``).")
        .value("WRITE_DIGITAL", LineCommandKind::WRITE_DIGITAL, "Set a digital line to a value (True/False).")
        .value("WRITE_ANALOG", LineCommandKind::WRITE_ANALOG, "Set an analog line to a value.")
        .value("WRITE_DIGITAL_PULSE", LineCommandKind::WRITE_DIGITAL_PULSE, "Pulse a digital line for ``duration``.")
        .value("WRITE_ANALOG_PULSE", LineCommandKind::WRITE_ANALOG_PULSE, "Drive an analog line for ``duration``.")
        .value("DEVICE_SPECIFIC", LineCommandKind::CUSTOM, "Device-defined payload carried in ``extra``.");

    // a Python IntFlag, so flags can be combined with | and combinations are proper values
    py::native_enum<LineModeFlag>(
        m,
        "LineModeFlags",
        "enum.IntFlag",
        "Composable mode flags for :class:`LineCommandKind.SET_MODE`, combined with ``|``.")
        .value("NONE", LineModeFlag::NONE)
        .value("IS_INPUT", LineModeFlag::IS_INPUT, "Line is an input.")
        .value("IS_OUTPUT", LineModeFlag::IS_OUTPUT, "Line is an output.")
        .value("PULL_UP", LineModeFlag::PULL_UP, "Input pull-up resistor enabled (inputs only).")
        .value("PULL_DOWN", LineModeFlag::PULL_DOWN, "Input pull-down resistor enabled (inputs only).")
        .value(
            "ANALOG",
            LineModeFlag::ANALOG,
            "Line carries an analog value (ADC input, or DAC/PWM output) instead of a digital level.")
        .value(
            "PULL_DEFAULT",
            LineModeFlag::PULL_DEFAULT,
            "Input keeps the pull resistor the device module configured for the line, or has none if there is "
            "no such configuration (inputs only).")
        .finalize();

    py::class_<LineCommand>(m, "LineCommand", "Command issued to a hardware signal line.")
        .def(py::init<>())
        .def(py::init<LineCommandKind>())
        .def_readwrite("kind", &LineCommand::kind, "The :class:`LineCommandKind` to execute.")
        .def_readwrite("line_id", &LineCommand::lineId, "Hardware line / channel / pin number.")
        .def_readwrite("value", &LineCommand::value, "Digital: 0/1; analog: DAC code.")
        .def_property(
            "duration_usec",
            [](const LineCommand &c) {
                return c.duration.count();
            },
            [](LineCommand &c, int64_t v) {
                c.duration = microseconds_t(v);
            },
            "Pulse duration for ``*_PULSE`` kinds, in microseconds.")
        .def_readwrite("flags", &LineCommand::flags, "Mode flags (used by :class:`LineCommandKind.SET_MODE`).")
        .def_readwrite("extra", &LineCommand::extra, "Optional device-specific payload (used by ``DEVICE_SPECIFIC``).");

    py::class_<LineReading>(m, "LineReading", "Timestamped scalar reading from a hardware signal line.")
        .def(py::init<>())
        .def_readwrite("line_id", &LineReading::lineId, "Hardware line / channel / pin number.")
        .def_readwrite("value", &LineReading::value, "Sampled value.")
        .def_readwrite("time", &LineReading::time, "Time when the reading was acquired, as a duration.")
        .def_property(
            "time_usec",
            [](const LineReading &r) {
                return r.time.count();
            },
            [](LineReading &r, uint64_t v) {
                r.time = microseconds_t(v);
            },
            "Time when the reading was acquired, as an integer in µs.");

    /**
     ** Signal Blocks
     **/

    py::class_<SignalBlockI16>(m, "SignalBlockI16", "A block of timestamped 16-bit signed integer signal data.")
        .def(py::init<>())
        .def_readwrite("timestamps", &SignalBlockI16::timestamps, "1-D array of sample timestamps in µs.")
        .def_readwrite("data", &SignalBlockI16::data, "2-D data matrix: rows = samples, columns = channels.")
        .def_property_readonly("length", &SignalBlockI16::length, "Number of samples (rows) in this block.")
        .def_property_readonly("rows", &SignalBlockI16::rows, "Number of rows (samples).")
        .def_property_readonly("cols", &SignalBlockI16::cols, "Number of columns (channels).");

    py::class_<SignalBlockU16>(m, "SignalBlockU16", "A block of timestamped 16-bit unsigned integer signal data.")
        .def(py::init<>())
        .def_readwrite("timestamps", &SignalBlockU16::timestamps, "1-D array of sample timestamps in µs.")
        .def_readwrite("data", &SignalBlockU16::data, "2-D data matrix: rows = samples, columns = channels.")
        .def_property_readonly("length", &SignalBlockU16::length, "Number of samples (rows) in this block.")
        .def_property_readonly("rows", &SignalBlockU16::rows, "Number of rows (samples).")
        .def_property_readonly("cols", &SignalBlockU16::cols, "Number of columns (channels).");

    py::class_<SignalBlockI32>(m, "SignalBlockI32", "A block of timestamped 32-bit integer signal data.")
        .def(py::init<>())
        .def_readwrite("timestamps", &SignalBlockI32::timestamps, "1-D array of sample timestamps in µs.")
        .def_readwrite("data", &SignalBlockI32::data, "2-D data matrix: rows = samples, columns = channels.")
        .def_property_readonly("length", &SignalBlockI32::length, "Number of samples (rows) in this block.")
        .def_property_readonly("rows", &SignalBlockI32::rows, "Number of rows (samples).")
        .def_property_readonly("cols", &SignalBlockI32::cols, "Number of columns (channels).");

    py::class_<SignalBlockF32>(m, "SignalBlockF32", "A block of timestamped 32-bit float signal data.")
        .def(py::init<>())
        .def_readwrite("timestamps", &SignalBlockF32::timestamps, "1-D array of sample timestamps in µs.")
        .def_readwrite("data", &SignalBlockF32::data, "2-D data matrix: rows = samples, columns = channels.")
        .def_property_readonly("length", &SignalBlockF32::length, "Number of samples (rows) in this block.")
        .def_property_readonly("rows", &SignalBlockF32::rows, "Number of rows (samples).")
        .def_property_readonly("cols", &SignalBlockF32::cols, "Number of columns (channels).");

    /**
     * Ports
     */

    py::class_<InputPort>(m, "InputPort", "A module input port.\n\nObtain an instance via :func:`get_input_port`.")
        .def_property(
            "on_data",
            &InputPort::get_on_data,
            &InputPort::set_on_data,
            "Callback invoked with each incoming data item.\n"
            "\n"
            "Assign a callable that accepts a single argument of the port's data type\n"
            "(e.g. :class:`Frame`, :class:`TableRow`). Set to ``None`` to remove the callback.\n"
            "\n"
            "Type: ``Callable[[object], None] | None``.")
        .def_property_readonly(
            "metadata",
            &InputPort::metadata,
            "Read-only ``dict[str, object]`` of metadata provided by the upstream module for this port.\n"
            "\n"
            "Values are native Python types: ``int``, ``float``, ``str``, ``bool``, ``None``,\n"
            ":class:`MetaSize`, or ``list`` / ``dict`` for nested structures.")
        .def(
            "set_throttle_items_per_sec",
            &InputPort::set_throttle_items_per_sec,
            "Limit the number of items delivered to ``on_data`` per second.\n"
            "\n"
            ":param items_per_sec: Maximum items per second; ``0`` disables throttling.\n"
            ":type items_per_sec: int",
            py::arg("items_per_sec"))
        .def_property_readonly(
            "is_dormant",
            &InputPort::is_dormant,
            "``True`` if this port will not receive any data in the current run.\n"
            "\n"
            "That is the case if the port is not connected, or if the module it is connected to\n"
            "marked its output dormant. Valid from ``prepare()`` on.")
        .def_readonly("name", &InputPort::_id, "The unique port ID string.");

    py::class_<OutputPort>(m, "OutputPort", "A module output port.\n\nObtain an instance via :func:`get_output_port`.")
        .def(
            "submit",
            &OutputPort::submit,
            py::arg("data"),
            "Send a data item to all modules connected to this port.\n"
            "\n"
            ":param data: Data item matching this port's type (e.g. :class:`Frame`, :class:`TableRow`).\n"
            "    Items sent to a dormant port are dropped.\n"
            ":raises SyntalosPyError: If the item type does not match the port's declared data type.")
        .def(
            "set_dormant",
            &OutputPort::set_dormant,
            py::arg("dormant"),
            "Mark this port as dormant for the current run.\n"
            "\n"
            "A dormant port emits no data, and modules connected to it see their input as dormant.\n"
            "Must be called in ``prepare()``; every port is active again when the next run is prepared.\n"
            "\n"
            ":param dormant: ``True`` to mark the port dormant.")
        .def_property_readonly(
            "is_dormant",
            &OutputPort::is_dormant,
            "``True`` if this port was marked dormant for the current run.")
        .def_readonly("name", &OutputPort::_id, "The unique port ID string.")
        .def(
            "set_metadata_value",
            &OutputPort::set_metadata_value,
            py::arg("key"),
            py::arg("value"),
            "Set a metadata entry for this port.\n"
            "\n"
            "Metadata must be set before the run starts (i.e. in ``prepare()``); it is immutable once\n"
            "acquisition begins.\n"
            "\n"
            ":param key: Metadata key string.\n"
            ":param value: Metadata value. Accepted types: ``int``, ``float``, ``str``, :class:`MetaSize`,\n"
            "    or ``list`` of ``int``/``str`` values.\n"
            ":raises SyntalosPyError: If the value type is not supported.")
        .def(
            "set_metadata_value_size",
            &OutputPort::set_metadata_value_size,
            py::arg("key"),
            py::arg("value"),
            "Set a 2-D size metadata entry for this port (e.g. ``'size'`` for video streams).\n"
            "\n"
            ":param key: Metadata key string.\n"
            ":param value: Either a :class:`MetaSize` object or a sequence of exactly two integers ``[width, "
            "height]``.\n"
            ":raises SyntalosPyError: If ``value`` does not have exactly two elements.")
        .def(
            "set_metadata",
            &OutputPort::set_metadata,
            py::arg("metadata"),
            "Set a metadata for this port, overriding all previous data.\n"
            "\n"
            "Metadata must be set before the run starts (i.e. in ``prepare()``); it is immutable once\n"
            "acquisition begins.\n"
            "This function overrides all metadata that was previously set. You usually want to use "
            ":meth:`set_metadata_value` instead."
            "\n"
            ":param metadata: Metadata to set.");

    /**
     ** Hardware lines
     **/

    py::class_<PyHwOutputLine>(
        m,
        "HwOutputLine",
        "Handle for a hardware output line (Firmata pin, DAQ channel, TTL line, ...).\n"
        "\n"
        "Construction captures the port and line identity but emits no command. Call\n"
        ":meth:`send_mode` at the start of every run to configure the line on the\n"
        "downstream device.")
        .def(
            py::init<OutputPort, int, bool>(),
            py::arg("port"),
            py::arg("line_id"),
            py::arg("analog") = false,
            "Construct an output-line handle.\n"
            "\n"
            ":param port: The :class:`OutputPort` carrying :class:`LineCommand` messages.\n"
            ":param line_id: Hardware line / channel / pin number.\n"
            ":param analog: ``True`` if this is an analog (DAC or PWM) output, ``False`` for digital (default).")
        .def_readonly("line_id", &PyHwOutputLine::_lineId, "The hardware line ID this handle refers to.")
        .def(
            "send_mode",
            &PyHwOutputLine::send_mode,
            py::return_value_policy::move,
            "Emit the SET_MODE command that configures the line as an output.\n"
            "\n"
            "Call this at the start of every run.\n"
            "\n"
            ":return: The :class:`LineCommand` that was submitted.\n"
            ":rtype: LineCommand")
        .def(
            "set_value",
            &PyHwOutputLine::set_value,
            py::return_value_policy::move,
            py::arg("value"),
            "Write a digital value to the line (digital lines only).\n"
            "\n"
            ":param value: ``True`` / ``1`` for HIGH, ``False`` / ``0`` for LOW.\n"
            ":raises SyntalosPyError: If this is an analog line.\n"
            ":return: The :class:`LineCommand` that was submitted.\n"
            ":rtype: LineCommand")
        .def(
            "pulse",
            &PyHwOutputLine::pulse,
            py::return_value_policy::move,
            py::arg("duration_usec") = 2500,
            "Emit a digital pulse on the line (digital lines only).\n"
            "\n"
            ":param duration_msec: Pulse duration in microseconds (default: 2500).\n"
            ":raises SyntalosPyError: If this is an analog line.\n"
            ":return: The :class:`LineCommand` that was submitted.\n"
            ":rtype: LineCommand")
        .def(
            "pulse_msec",
            &PyHwOutputLine::pulse_msec,
            py::return_value_policy::move,
            py::arg("duration_msec") = 50,
            "Emit a digital pulse on the line (digital lines only).\n"
            "\n"
            ":param duration_msec: Pulse duration in milliseconds (default: 50).\n"
            ":raises SyntalosPyError: If this is an analog line.\n"
            ":return: The :class:`LineCommand` that was submitted.\n"
            ":rtype: LineCommand")
        .def(
            "set_analog_value",
            &PyHwOutputLine::set_analog_value,
            py::return_value_policy::move,
            py::arg("value"),
            "Write an analog DAC value to the line (analog lines only).\n"
            "\n"
            ":param value: DAC code (interpretation is device-specific).\n"
            ":raises SyntalosPyError: If this is a digital line.\n"
            ":return: The :class:`LineCommand` that was submitted.\n"
            ":rtype: LineCommand");

    py::enum_<LinePull>(m, "LinePull", "Pull resistor of a hardware input line.")
        .value(
            "DEFAULT",
            LinePull::DEFAULT,
            "Whatever the device module configured for the line, or no pull resistor if it has no configuration "
            "of its own.")
        .value("NONE", LinePull::NONE, "No pull resistor.")
        .value("UP", LinePull::UP, "Pull-up resistor.")
        .value("DOWN", LinePull::DOWN, "Pull-down resistor.");

    py::class_<PyHwInputLine>(
        m,
        "HwInputLine",
        "Handle for a hardware input line. Use this to configure an input on the\n"
        "downstream device; subsequent readings arrive as :class:`LineReading` messages\n"
        "on the consuming module's input port, matched by ``line_id``.")
        .def(
            py::init<OutputPort, int, bool, bool, bool, std::optional<LinePull>>(),
            py::arg("port"),
            py::arg("line_id"),
            py::arg("pullup") = false,
            py::arg("pulldown") = false,
            py::arg("analog") = false,
            py::kw_only(),
            py::arg("pull") = py::none(),
            "Construct an input-line handle.\n"
            "\n"
            ":param port: The :class:`OutputPort` carrying :class:`LineCommand` messages.\n"
            ":param line_id: Hardware line / channel / pin number.\n"
            ":param pullup: Deprecated, use ``pull=LinePull.UP`` instead.\n"
            ":param pulldown: Deprecated, use ``pull=LinePull.DOWN`` instead.\n"
            ":param analog: ``True`` to configure an analog (ADC) input instead of a digital one.\n"
            ":param pull: The :class:`LinePull` resistor of a digital input. By default, the device\n"
            "    module's own configuration of the line is kept.\n"
            ":raises SyntalosPyError: If the arguments contradict each other.")
        .def_readonly("line_id", &PyHwInputLine::_lineId, "The hardware line ID this handle refers to.")
        .def(
            "send_mode",
            &PyHwInputLine::send_mode,
            py::return_value_policy::move,
            "Emit the SET_MODE command that configures the line as an input.\n"
            "\n"
            "Call this at the start of every run.\n"
            "\n"
            ":return: The :class:`LineCommand` that was submitted.\n"
            ":rtype: LineCommand");

    /**
     ** Additional Functions
     **/

    m.def(
        "module_data_dir",
        []() {
            auto res = moduleDataDir();
            if (!res)
                throw SyntalosPyError(res.error());
            return res.value();
        },
        "Return the directory the module is installed in / run from.\n"
        "\n"
        "This is the directory containing the module's ``module.toml``, and can be used to\n"
        "locate data files that are shipped with the module.\n"
        "\n"
        ":return: The absolute path of the module directory.\n"
        ":rtype: pathlib.Path");

    m.def(
        "module_cache_dir",
        [](bool create) {
            auto res = moduleCacheDir(create);
            if (!res)
                throw SyntalosPyError(res.error());
            return res.value();
        },
        py::arg("create") = true,
        "Return the persistent cache directory for this module.\n"
        "\n"
        "The directory is shared between all instances of the module and is intended for\n"
        "data that can be regenerated or re-downloaded. This only works if the module\n"
        "was launched by Syntalos.\n"
        "\n"
        ":param create: Create the directory if it does not exist yet.\n"
        ":return: The absolute path of the cache directory.\n"
        ":rtype: pathlib.Path");

    m.def(
        "println",
        println,
        py::arg("text"),
        "Print a line of text to stdout.\n"
        "\n"
        ":param text: The text to print.");

    m.def(
        "raise_error",
        raise_error,
        py::arg("message"),
        "Raise a module error, immediately stopping the current run.\n"
        "\n"
        ":param message: Human-readable error description.");

    m.def(
        "time_since_start_msec",
        time_since_start_msec,
        "Return the time elapsed since the experiment started.\n"
        "\n"
        ":return: Elapsed time in milliseconds.\n"
        ":rtype: int");

    m.def(
        "time_since_start_usec",
        time_since_start_usec,
        "Return the time elapsed since the experiment started.\n"
        "\n"
        ":return: Elapsed time in microseconds.\n"
        ":rtype: int");

    m.def(
        "wait",
        wait,
        py::arg("msec"),
        "Sleep for approximately the given number of milliseconds.\n"
        "\n"
        "Unlike a plain ``time.sleep()``, this keeps the communication channel to Syntalos\n"
        "alive so that control messages (e.g. stop requests) are still handled.\n"
        "\n"
        ":param msec: Duration to wait in milliseconds.");

    m.def(
        "wait_sec",
        wait_sec,
        py::arg("sec"),
        "Sleep for approximately the given number of seconds.\n"
        "\n"
        "Unlike a plain ``time.sleep()``, this keeps the communication channel to Syntalos\n"
        "alive so that control messages (e.g. stop requests) are still handled.\n"
        "\n"
        ":param sec: Duration to wait in seconds.");

    m.def(
        "schedule_delayed_call",
        &schedule_delayed_call,
        py::arg("delay_msec"),
        py::arg("callable_fn"),
        "Schedule a callable to be invoked after a delay.\n"
        "\n"
        "The call is executed on the module's event loop, so it is safe to interact\n"
        "with ports and other module state from the callback.\n"
        "\n"
        "Signature: ``schedule_delayed_call(delay_msec: int, callable_fn: Callable[[], None]) -> None``.\n"
        "\n"
        ":param delay_msec: Delay before the call is made, in milliseconds. Must be >= 0.\n"
        ":param callable_fn: Zero-argument callable to invoke.\n"
        ":raises SyntalosPyError: If ``delay_msec`` is negative.");

    /**
     ** Functions for the PyScript module (where ports are defined externally, in GUI)
     **/

    m.def(
        "get_input_port",
        get_input_port,
        py::arg("id"),
        "Retrieve a reference to an input port by its ID.\n"
        "\n"
        ":param id: The port ID (assigned via :meth:`SyntalosLink.register_input_port` or via the PyScript GUI "
        "editor).\n"
        ":return: An :class:`InputPort` handle, or ``None`` if no port with that ID exists.\n"
        ":rtype: InputPort or None");

    m.def(
        "get_output_port",
        get_output_port,
        py::arg("id"),
        "Retrieve a reference to an output port by its ID.\n"
        "\n"
        ":param id: The port ID (assigned via :meth:`SyntalosLink.register_output_port` or via the PyScript GUI "
        "editor).\n"
        ":return: An :class:`OutputPort` handle, or ``None`` if no port with that ID exists.\n"
        ":rtype: OutputPort or None");

    m.def(
        "is_running",
        is_running,
        "Check whether the experiment is still active.\n"
        "\n"
        ":return: ``True`` while the run is in progress, ``False`` once a stop has been requested.\n"
        ":rtype: bool");

    m.def(
        "await_data",
        await_data,
        py::arg("timeout_usec") = -1,
        "Wait for incoming data and dispatch it to registered ``on_data`` callbacks.\n"
        "\n"
        "Also services the IPC channel to the Syntalos process. Call this regularly\n"
        "inside a ``run()`` loop to keep the module responsive.\n"
        "\n"
        ":param timeout_usec: Maximum time to block in microseconds. Pass ``-1`` (default) to\n"
        "    wait until the module is no longer in ``RUNNING`` state.");

    /**
     ** Line I/O helpers
     **/

    m.def(
        "new_line_command",
        new_line_command,
        py::return_value_policy::move,
        py::arg("kind"),
        py::arg("line_id"),
        py::arg("value") = 0,
        "Create a :class:`LineCommand` for the given line.\n"
        "\n"
        ":param kind: The :class:`LineCommandKind` to execute.\n"
        ":param line_id: Hardware line / channel / pin number.\n"
        ":param value: Optional numeric value (digital: 0/1; analog: DAC code).\n"
        ":return: A new :class:`LineCommand` instance.\n"
        ":rtype: LineCommand");

    /**
     * EDL Storage (for standalone Python modules)
     */

    py::class_<EDLDataset, std::shared_ptr<EDLDataset>>(
        m,
        "EdlDataset",
        "An EDL dataset that holds data files for a modality.")
        .def_property_readonly("path", &EDLDataset::path, "Filesystem path of this dataset's directory (pathlib.Path).")
        .def_property_readonly("name", &EDLDataset::name, "Name of this dataset (str).")
        .def_property_readonly("is_empty", &EDLDataset::isEmpty, "True if no data file has been registered yet.")
        .def(
            "set_data_file",
            [](EDLDataset &ds, const std::string &fileName, const std::string &summary, bool scanPattern) {
                if (scanPattern) {
                    ds.setDataScanPattern(fileName, summary);
                    return ds.path();
                }
                return ds.setDataFile(fileName, summary);
            },
            py::arg("file_name"),
            py::arg("summary") = std::string{},
            py::arg("scan") = false,
            "Register the primary data file (or a scan pattern).\n"
            "\n"
            "Returns the path where the data should be written (pathlib.Path).\n"
            ":param scan: If True, treat ``file_name`` as a glob pattern scanned at save time.")
        .def(
            "add_data_file_part",
            &EDLDataset::addDataFilePart,
            py::arg("file_name"),
            py::arg("index") = -1,
            "Add a part to the primary data file.\n"
            "\n"
            "Returns the path where the part should be written (pathlib.Path).")
        .def(
            "add_aux_file",
            [](EDLDataset &ds,
               const std::string &fileName,
               const std::string &summary,
               const std::string &key,
               bool scanPattern) {
                if (scanPattern) {
                    ds.addAuxDataScanPattern(fileName, summary);
                    return ds.path();
                }
                auto res = ds.addAuxDataFile(fileName, summary, key);
                if (!res)
                    throw SyntalosPyError(res.error());
                return *res;
            },
            py::arg("file_name"),
            py::arg("summary") = std::string{},
            py::arg("key") = std::string{},
            py::arg("scan") = false,
            "Register an auxiliary data file (or scan pattern).\n"
            "\n"
            "Returns the path where the data should be written (pathlib.Path).\n"
            ":param key: Groups the parts of this file for add_aux_file_part(). It is not saved,\n"
            "    and is the name the file is stored as if not set.")
        .def(
            "add_aux_file_part",
            [](EDLDataset &ds, const std::string &fileName, const std::string &key, int index) {
                auto res = ds.addAuxDataFilePart(fileName, key, index);
                if (!res)
                    throw SyntalosPyError(res.error());
                return *res;
            },
            py::arg("file_name"),
            py::arg("key") = std::string{},
            py::arg("index") = -1,
            "Add a part to the auxiliary data file with the given key.\n"
            "\n"
            "A new auxiliary data file is registered if no file has this key yet.\n"
            "Returns the path where the part should be written (pathlib.Path).")
        .def(
            "path_for_basename",
            &EDLDataset::pathForDataBasename,
            py::arg("basename"),
            "Return the path for a data file with the given basename (pathlib.Path).\n"
            "\n"
            "The file is *not* registered. Use a scan pattern to include it in the manifest.")
        .def(
            "set_attribute",
            &EDLDataset::insertAttribute,
            py::arg("key"),
            py::arg("value"),
            "Set an attribute on this dataset.");

    py::class_<EDLGroup, std::shared_ptr<EDLGroup>>(
        m,
        "EdlGroup",
        "An EDL group that can contain datasets and sub-groups.")
        .def_property_readonly("path", &EDLGroup::path, "Filesystem path of this group (pathlib.Path).")
        .def_property_readonly("name", &EDLGroup::name, "Name of this group (str).")
        .def(
            "create_group",
            [](std::shared_ptr<EDLGroup> g, const std::string &name) {
                auto res = getActiveLink()->reserveEdlGroup(g, name);
                if (!res)
                    throw SyntalosPyError(res.error());
                return *res;
            },
            py::arg("name"),
            "Create (or open) a sub-group with the given name.\n"
            "\n"
            "Groups only belong to the run they were created in, and need to be created anew for every run.\n"
            ":rtype: EdlGroup")
        .def(
            "create_dataset",
            [](std::shared_ptr<EDLGroup> g, const std::string &name) {
                auto res = getActiveLink()->reserveEdlDataset(g, name);
                if (!res)
                    throw SyntalosPyError(res.error());
                return *res;
            },
            py::arg("name"),
            "Create a dataset with the given name (MUST_CREATE semantics).\n"
            ":rtype: EdlDataset")
        .def(
            "set_attribute",
            [](const std::shared_ptr<EDLGroup> &g, const std::string &key, const MetaValue &value) {
                // our groups only stand in for the groups of Syntalos, which we never save
                if (g->isDetached())
                    throw SyntalosPyError(
                        "Groups belong to Syntalos, and attributes set on them would never be saved. "
                        "Set attributes on a dataset you created instead.");
                g->insertAttribute(key, value);
            },
            py::arg("key"),
            py::arg("value"),
            "Set an attribute on this group.\n"
            "\n"
            "Attributes can not be set on groups that belong to Syntalos, which are all groups of a module\n"
            "that runs in its own process.");

    /**
     * Clock synchronization
     */

    py::native_enum<TimeSyncStrategy>(
        m,
        "TimeSyncStrategy",
        "enum.IntFlag",
        "Strategies a synchronizer may apply to keep a secondary timeline aligned with the master clock.\n"
        "\n"
        "Values are bit flags and may be combined with ``|``.")
        .value("NONE", TimeSyncStrategy::NONE, "Do nothing.")
        .value(
            "SHIFT_TIMESTAMPS_FWD",
            TimeSyncStrategy::SHIFT_TIMESTAMPS_FWD,
            "Move timestamps forward to match the master clock.")
        .value(
            "SHIFT_TIMESTAMPS_BWD",
            TimeSyncStrategy::SHIFT_TIMESTAMPS_BWD,
            "Move timestamps backward to match the master clock.")
        .value(
            "ADJUST_CLOCK",
            TimeSyncStrategy::ADJUST_CLOCK,
            "Adjust the secondary clock to match the master clock without changing timestamps.")
        .value(
            "WRITE_TSYNCFILE",
            TimeSyncStrategy::WRITE_TSYNCFILE,
            "Write a time-sync file for offline offset correction in postprocessing.")
        .finalize();

    py::class_<SecondaryClockSynchronizer, std::shared_ptr<SecondaryClockSynchronizer>>(
        m,
        "SecondaryClockSynchronizer",
        "Synchronizer for an external steady monotonic clock.\n"
        "\n"
        "Obtain an instance via :meth:`SyntalosLink.init_clock_synchronizer`.")
        .def(
            "set_strategies",
            [](SecondaryClockSynchronizer &self, int strategies) {
                self.setStrategies(TimeSyncStrategies(strategies));
            },
            py::arg("strategies"),
            "Set the bitset of :class:`TimeSyncStrategy` values the synchronizer may apply.")
        .def(
            "set_tolerance_usec",
            [](SecondaryClockSynchronizer &self, int64_t tolerance_usec) {
                self.setTolerance(microseconds_t(tolerance_usec));
            },
            py::arg("tolerance_usec"),
            "Set the tolerance for offset deviations, in microseconds.")
        .def(
            "set_calibration_points_count",
            &SecondaryClockSynchronizer::setCalibrationPointsCount,
            py::arg("count"),
            "Set the number of calibration points required to compute the initial offset.")
        .def(
            "set_expected_clock_frequency_hz",
            &SecondaryClockSynchronizer::setExpectedClockFrequencyHz,
            py::arg("frequency"),
            "Auto-tune tolerance and required calibration points based on the expected DAQ frequency.")
        .def(
            "start",
            &SecondaryClockSynchronizer::start,
            "Initialize and begin synchronization. Returns ``True`` on success.")
        .def("stop", &SecondaryClockSynchronizer::stop, "Finalize and close the time-sync file (if any).")
        .def(
            "process_timestamp",
            [](SecondaryClockSynchronizer &self, int64_t master_timestamp_usec, int64_t secondary_acq_ts_usec) {
                microseconds_t master(master_timestamp_usec);
                self.processTimestamp(master, microseconds_t(secondary_acq_ts_usec));
                return master.count();
            },
            py::arg("master_timestamp_usec"),
            py::arg("secondary_acq_timestamp_usec"),
            "Process a master/secondary timestamp pair.\n"
            "\n"
            "Returns the (possibly adjusted) master timestamp, in microseconds.")
        .def_property_readonly(
            "is_calibrated",
            &SecondaryClockSynchronizer::isCalibrated,
            "Whether the synchronizer has completed its calibration phase.")
        .def_property_readonly(
            "expected_offset_to_master_usec",
            [](const SecondaryClockSynchronizer &self) {
                return self.expectedOffsetToMaster().count();
            },
            "The expected offset from the secondary clock to the master clock, in microseconds.")
        .def_property_readonly(
            "clock_correction_offset_usec",
            [](const SecondaryClockSynchronizer &self) {
                return self.clockCorrectionOffset().count();
            },
            "The current dynamic clock-correction offset, in microseconds.\n"
            "\n"
            "Negative values indicate the secondary clock is running too slow, positive values\n"
            "indicate it is running too fast.");

    /**
     * Module registration (for standalone Python modules)
     */

    py::class_<TestSubjectInfo>(m, "TestSubject", "The test subject an experiment run is performed on.")
        .def_readonly("id", &TestSubjectInfo::id, "Identifier of the test subject.")
        .def_readonly("group", &TestSubjectInfo::group, "Group the test subject belongs to.");

    py::class_<LinkRunInfo>(
        m,
        "RunInfo",
        "Information about the current experiment run. Refreshed before ``on_prepare`` and only valid for that run.")
        .def_property_readonly(
            "uuid",
            [](const LinkRunInfo &ri) {
                return py::bytes(reinterpret_cast<const char *>(ri.uuid.bytes.data()), ri.uuid.bytes.size());
            },
            "Unique identifier of this run as 16 raw bytes (UUIDv7); also the EDL collection UUID.")
        .def_readonly("subject", &LinkRunInfo::subject, "The :class:`TestSubject` this run is for.")
        .def_readonly(
            "experiment_id",
            &LinkRunInfo::experimentId,
            "The experiment identifier of this run, with any placeholders already expanded.")
        .def_readonly(
            "is_ephemeral",
            &LinkRunInfo::isEphemeral,
            "True if this run is temporary and all of its data will be discarded afterwards.")
        .def_readonly("module_name", &LinkRunInfo::moduleName, "The user-visible name of this module.");

    py::class_<PySyLinkManager>(m, "SyntalosLink", "Manages the connection to Syntalos.")
        .def_property(
            "on_prepare",
            &PySyLinkManager::onPrepare,
            &PySyLinkManager::setOnPrepare,
            "Register a callback invoked when Syntalos prepares a new run.\n"
            "\n"
            "The callback must return ``True`` to signal that preparation succeeded,\n"
            "or ``False`` / raise an exception to abort.\n"
            "If not registered the module automatically signals readiness.\n"
            "\n"
            "Type: ``Callable[[], bool] | None``.")
        .def_property(
            "on_start",
            &PySyLinkManager::onStart,
            &PySyLinkManager::setOnStart,
            "Register a callback invoked when Syntalos starts a run.\n"
            "\n"
            "Type: ``Callable[[], None] | None``.")
        .def_property(
            "on_stop",
            &PySyLinkManager::onStop,
            &PySyLinkManager::setOnStop,
            "Register a callback invoked when Syntalos stops a run.\n"
            "\n"
            "Type: ``Callable[[], None] | None``.")
        .def_property(
            "on_show_settings",
            &PySyLinkManager::onShowSettings,
            &PySyLinkManager::setOnShowSettings,
            "Register a callback invoked when the user opens the module settings dialog.\n"
            "\n"
            "Type: ``Callable[[], None] | None``.")
        .def_property(
            "on_show_display",
            &PySyLinkManager::onShowDisplay,
            &PySyLinkManager::setOnShowDisplay,
            "Register a callback invoked when the user opens the module display window.\n"
            "\n"
            "Type: ``Callable[[], None] | None``.")
        .def_property(
            "on_module_name_changed",
            &PySyLinkManager::onModuleNameChanged,
            &PySyLinkManager::setOnModuleNameChanged,
            "Register a callback invoked when the user-defined name of this module changes.\n"
            "\n"
            "Syntalos sends the name right after the module finished initializing, and again whenever\n"
            "the user renames the module. The callback receives the new name.\n"
            "It is not invoked on registration, read :attr:`module_name` for the current name.\n"
            "\n"
            "Type: ``Callable[[str], None] | None``.")
        .def_property(
            "on_save_settings",
            &PySyLinkManager::onSaveSettings,
            &PySyLinkManager::setOnSaveSettings,
            "Register a callback invoked when Syntalos saves settings for this module.\n"
            "\n"
            "The callback receives the base project directory as a ``pathlib.Path`` and must return a\n"
            "bytes-like payload (``bytes`` or ``bytearray``). If not registered, no module settings are saved.\n"
            "\n"
            "Type: ``Callable[[pathlib.Path], bytes | bytearray] | None``.")
        .def_property(
            "on_load_settings",
            &PySyLinkManager::onLoadSettings,
            &PySyLinkManager::setOnLoadSettings,
            "Register a callback invoked when Syntalos loads settings for this module.\n"
            "\n"
            "The callback receives the loaded settings payload first (``bytes`` / ``bytearray``), followed by\n"
            "the base project directory as ``pathlib.Path``.\n"
            "The callback must return ``True`` to signal that the settings were loaded successfully, or"
            " ``False`` / use ``raise_error`` to signal a loading failure.\n"
            "If not registered, incoming settings are ignored.\n"
            "\n"
            "Type: ``Callable[[bytes | bytearray, pathlib.Path], bool] | None``.")
        .def(
            "register_input_port",
            &PySyLinkManager::registerInputPort,
            py::arg("id"),
            py::arg("title"),
            py::arg("data_type"),
            "Declare a new input port for this module.\n"
            "\n"
            "Must be called at module level so that Syntalos can discover the port topology and\n"
            "restore project connections before the first run is prepared.\n"
            "Ports can not be added or renamed while a run is active, a ``RuntimeError`` is raised\n"
            "if this is attempted.\n"
            "\n"
            ":param id: Unique port identifier used in :func:`get_input_port`.\n"
            ":param title: Human-readable port label shown in the flow-graph editor.\n"
            ":param data_type: :class:`DataType` value, e.g. ``DataType.Frame``, ``DataType.TableRow``.\n"
            ":return: An :class:`InputPort` handle.\n"
            ":rtype: InputPort")
        .def(
            "register_output_port",
            &PySyLinkManager::registerOutputPort,
            py::arg("id"),
            py::arg("title"),
            py::arg("data_type"),
            "Declare a new output port for this module.\n"
            "\n"
            "Must be called at module level (top-level script code, not inside a function)\n"
            "so that Syntalos can discover the port topology and restore project connections\n"
            "before the first run is prepared.\n"
            "Ports can not be added or renamed while a run is active, a ``RuntimeError`` is raised\n"
            "if this is attempted.\n"
            "\n"
            ":param id: Unique port identifier used in :func:`get_output_port`.\n"
            ":param title: Human-readable port label shown in the flow-graph editor.\n"
            ":param data_type: :class:`DataType` value, e.g. ``DataType.Frame``, ``DataType.TableRow``.\n"
            ":return: An :class:`OutputPort` handle.\n"
            ":rtype: OutputPort")

        .def_property_readonly(
            "module_name",
            &PySyLinkManager::moduleName,
            "The user-defined name of this module, as shown in Syntalos.\n"
            "\n"
            "Empty until Syntalos has sent it, which happens right after the module finished initializing\n"
            "(once it entered :meth:`await_data_forever` or called :meth:`signal_idle`).\n"
            "\n"
            ":rtype: str")
        .def_property_readonly(
            "is_running",
            &PySyLinkManager::isRunning,
            "Check whether the experiment is still active.\n"
            "\n"
            ":return: ``True`` while the run is in progress, ``False`` once a stop has been requested.\n"
            ":rtype: bool")
        .def_property_readonly(
            "is_shutdown_pending",
            &PySyLinkManager::isShutdownPending,
            "Check whether the module was asked to shut down.\n"
            "\n"
            "This is the case once Syntalos has requested a shutdown, or once the process has received\n"
            "a termination signal. The link does not process anything anymore from then on, so a module\n"
            "that runs its own event loop has to quit it. :meth:`await_data_forever` returns by itself.\n"
            "\n"
            ":return: ``True`` if the module should exit.\n"
            ":rtype: bool")
        .def_property_readonly(
            "event_fd",
            &PySyLinkManager::eventFd,
            "File descriptor that becomes readable when the link has something to process.\n"
            "\n"
            "Use this to service the link from an event loop the module already has (Qt, asyncio, GLib, ...)\n"
            "instead of blocking in :meth:`await_data_forever`: Watch the descriptor for readability, call\n"
            "``await_data(0)`` whenever it is readable and check :attr:`is_shutdown_pending` afterwards.\n"
            "\n"
            "The descriptor belongs to the link. It must only be polled, never read from or closed.\n"
            "\n"
            ":rtype: int")
        .def_property(
            "allow_async_start",
            &PySyLinkManager::allowAsyncStart,
            &PySyLinkManager::setAllowAsyncStart,
            "Whether start() is run in parallel with other modules for this module.\n"
            "\n"
            "On startup, Syntalos can send START to all external modules in parallel,"
            "not waiting for them to finish individual START actions.\n"
            "This is the async-start method, and it results in much better aligned start times of modules."
            "However, some modules may need to modify stream metadata in START and must ensure it is received"
            "before their streams are started.\n"
            "Those modules may want to disable async-start for themselves, so they run exclusively and the engine"
            "waits for them to complete START actions.")

        .def(
            "await_data",
            &PySyLinkManager::awaitData,
            py::arg("timeout_usec") = -1,
            "Single-shot data poll for use inside a custom event loop.\n"
            "\n"
            ":param timeout_usec: Maximum time to block in µs; ``-1`` waits indefinitely.")
        .def(
            "await_data_forever",
            &PySyLinkManager::awaitDataForever,
            py::arg("event_fn") = py::none(),
            "Signal initialization complete and run the module event loop.\n"
            "\n"
            "Signals IDLE to Syntalos then blocks until a shutdown is requested.\n"
            "\n"
            ":param event_fn: Optional zero-argument callable, invoked regularly to pump an external event loop.")
        .def(
            "signal_idle",
            &PySyLinkManager::signalIdle,
            "Signal IDLE (initialization complete) without entering the built-in event loop.\n"
            "\n"
            "Call this before starting a custom loop with :meth:`await_data`, or before running an\n"
            "event loop that services the link via :attr:`event_fd`.")
        .def(
            "set_status_message",
            &PySyLinkManager::setStatusMessage,
            py::arg("message") = py::none(),
            "Set the GUI-visible module status message.\n"
            "\n"
            "May contain limited HTML rich text if it starts with '<html>' and must be as short as possible.\n"
            "Long messages will be truncated.\n"
            "Pass ``None`` or an empty string to clear it.\n"
            "\n"
            ":param message: Human-readable status message.")

        // ---- EDL storage access ----

        .def_property_readonly(
            "run_info",
            &PySyLinkManager::runInfo,
            py::return_value_policy::reference_internal,
            "Information about the current run (:class:`RunInfo`): subject, experiment ID, UUID, ...\n"
            "Refreshed before :attr:`on_prepare` and only valid for that run.")
        .def_property_readonly(
            "run_uuid",
            &PySyLinkManager::runUuid,
            "The run's collection UUID as 16 raw bytes (UUIDv7). Available after prepare().\n"
            "Shorthand for ``run_info.uuid``.")
        .def_property_readonly(
            "root_group",
            &PySyLinkManager::rootGroup,
            "The local EDL root group (:class:`EdlGroup`). Available after prepare().\n"
            "\n"
            "Like all groups, the root group belongs to Syntalos, so attributes can not be set on it.")
        .def(
            "create_default_dataset",
            &PySyLinkManager::createDefaultDataset,
            py::arg("preferred_name") = std::string{},
            "Create the default dataset for this module under the assigned EDL root group.\n"
            "\n"
            "Uses MUST_CREATE semantics: fails if a dataset with the same name already exists.\n"
            "Must be called inside :attr:`on_prepare`.\n"
            "\n"
            ":param preferred_name: Dataset name; defaults to the module's group name.\n"
            ":return: The new :class:`EdlDataset`.\n"
            ":rtype: EdlDataset")
        .def(
            "create_storage_group",
            &PySyLinkManager::createStorageGroup,
            py::arg("name"),
            "Create (or open) a sub-group under the module's assigned EDL root group.\n"
            "\n"
            "Groups only belong to the run they were created in, and need to be created anew for every run.\n"
            "\n"
            ":param name: Group name.\n"
            ":return: The :class:`EdlGroup`.\n"
            ":rtype: EdlGroup")
        .def(
            "create_dataset_in_group",
            &PySyLinkManager::createDatasetInGroup,
            py::arg("group"),
            py::arg("name"),
            "Create a new dataset inside the given group with MUST_CREATE semantics.\n"
            "\n"
            ":param group: Parent :class:`EdlGroup`.\n"
            ":param name: Dataset name.\n"
            ":return: The new :class:`EdlDataset`.\n"
            ":rtype: EdlDataset")

        // ---- Clock synchronization ----

        .def(
            "init_clock_synchronizer",
            &PySyLinkManager::initClockSynchronizer,
            py::arg("expected_frequency_hz") = 0.0,
            py::arg("id") = std::string{},
            "Create a synchronizer for an external steady monotonic clock.\n"
            "\n"
            "Must be called while the module is preparing or running (typically inside\n"
            ":attr:`on_prepare`).\n"
            "\n"
            ":param expected_frequency_hz: Optional expected acquisition frequency in Hz; if\n"
            "    greater than zero it auto-tunes the calibration point count and tolerance.\n"
            ":param id: Optional synchronizer id; defaults to the module instance id.\n"
            ":return: A new :class:`SecondaryClockSynchronizer`.\n"
            ":rtype: SecondaryClockSynchronizer");

    m.def(
        "init_link",
        &init_link,
        py::kw_only(),
        py::arg("rename_process") = false,
        py::return_value_policy::take_ownership,
        "Initialize a connection with Syntalos.\n"
        "\n"
        "This function must be called only once at program startup, before invoking any\n"
        "other methods on this module.\n"
        "\n"
        ":param rename_process: Rename the current process to match the module identifier."
        ":return: The active :class:`SyntalosLink` registry object.\n"
        ":rtype: SyntalosLink");

    // Register SyntalosLink as an opaque handle so pyworker can pass its pointer
    // to init_link() via py::cast without exposing any of its C++ API to Python.
    py::class_<SyntalosLink>(m, "_SyntalosLinkHandle");

    // Internal entry point for the embedded PyWorker runtime.
    m.def("_init_link_with_handle", &_init_link_with_handle, py::return_value_policy::take_ownership, py::arg("slink"));
};
#pragma GCC visibility pop

void pythonRegisterSyioModule()
{
    PyImport_AppendInittab("syntalos_mlink", &PyInit_syntalos_mlink);
}
