/*
 * Copyright (C) 2019-2026 Matthias Klumpp <matthias@tenstral.net>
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

#define QT_NO_KEYWORDS
#include "config.h"
#include "pyworker.h"

#include <QDir>
#include <QCoreApplication>
#include <iostream>
#include <pybind11/embed.h>

#include "datactl/priv/rtkit.h"

using namespace Syntalos;
namespace Syntalos
{
Q_LOGGING_CATEGORY(logPyWorker, "pyworker")
}

PyWorker::PyWorker(SyntalosLink *slink, QObject *parent)
    : QObject(parent),
      m_link(slink),
      m_scriptLoaded(false),
      m_running(false)
{
    // set up callbacks
    m_link->setLoadScriptCallback([this](const std::string &script, const std::string &wdir) {
        return loadPythonScript(script, wdir);
    });
    m_link->setPrepareRunCallback([this]() {
        return prepareRun();
    });
    m_link->setStartCallback([this]() {
        start();
    });
    m_link->setStopCallback([this]() {
        return stop();
    });
    m_link->setShutdownCallback([this]() {
        shutdown();
    });

    // set up embedded Python interpreter
    initPythonInterpreter();

    // signal that we are ready and done with initialization
    m_link->setState(ModuleState::IDLE);

    // process incoming data whenever the link has some, so we can react to incoming requests
    const auto processLinkEvents = [this]() {
        // some of our link callbacks run the event loop themselves
        if (m_inLinkEvents)
            return;
        m_inLinkEvents = true;
        m_link->awaitData(0);
        m_inLinkEvents = false;

        if (m_link->isShutdownPending())
            qApp->quit();
    };
    m_linkNotifier = new QSocketNotifier(m_link->eventFd(), QSocketNotifier::Read, this);
    connect(m_linkNotifier, &QSocketNotifier::activated, this, processLinkEvents);

    // termination signals do not show up on the link's event descriptor
    m_evTimer = new QTimer(this);
    m_evTimer->setInterval(250);
    connect(m_evTimer, &QTimer::timeout, this, processLinkEvents);
    m_evTimer->start();
}

void PyWorker::setLinkServiced(bool enabled)
{
    m_linkNotifier->setEnabled(enabled);
    if (enabled)
        m_evTimer->start();
    else
        m_evTimer->stop();
}

void PyWorker::resetPyCallbacks()
{
    m_link->setShowDisplayCallback(nullptr);
    m_link->setShowSettingsCallback(nullptr);
    m_link->setModuleNameChangedCallback(nullptr);

    for (const auto &iport : m_link->inputPorts())
        iport->setNewDataRawCallback(nullptr);
}

PyWorker::~PyWorker()
{
    // Reset any callback that calls into the current Python script directly
    // before tearing down the interpreter.
    resetPyCallbacks();

    // Release all py::object members while the interpreter is still valid.
    // Without this, their destructors would decrement Python refcounts after
    // finalize_interpreter(), which is undefined behaviour in pybind11.
    m_mlinkObj = py::object{};
    m_mlinkMod = py::object{};

    py::finalize_interpreter();
}

bool PyWorker::initPythonInterpreter()
{
    m_scriptLoaded = false;

    // Reset any callback that calls into the current Python script directly
    // before tearing down the interpreter.
    resetPyCallbacks();

    if (Py_IsInitialized()) {
        m_mlinkObj = py::object{};
        m_mlinkMod = py::object{};
        py::finalize_interpreter();
    }

    PyConfig config;
    PyConfig_InitPythonConfig(&config);
    auto status = PyConfig_SetString(
        &config,
        &config.program_name,
        QCoreApplication::arguments()[0].toStdWString().c_str());
    if (PyStatus_Exception(status)) {
        QTimer::singleShot(0, this, [this, status]() {
            raiseError(std::format("Unable to set Python program name: {}", status.err_msg));
        });

        PyConfig_Clear(&config);
        return false;
    }

    // HACK: make Python think *we* are the Python interpreter, so it finds
    // all modules correctly when we are in a virtual environment.
    const auto venvDir = QString::fromUtf8(qgetenv("VIRTUAL_ENV"));
    if (!venvDir.isEmpty()) {
        qCDebug(logPyWorker).noquote() << "Using virtual environment:" << venvDir;
        status = PyConfig_SetString(
            &config,
            &config.program_name,
            QDir(venvDir).filePath("bin/python").toStdWString().c_str());
        if (PyStatus_Exception(status)) {
            QTimer::singleShot(0, this, [this, status]() {
                raiseError(std::format("Unable to set Python program name: {}", status.err_msg));
            });

            PyConfig_Clear(&config);
            return false;
        }
    }

    py::initialize_interpreter(&config);

    // Import syntalos_mlink and keep a reference alive for the interpreter lifetime.
    // Pass m_link directly - SyntalosLink is registered as an opaque pybind11 type
    // inside the extension so py::cast can wrap the pointer without exposing its API.
    m_mlinkMod = py::module_::import("syntalos_mlink");
    m_mlinkObj = m_mlinkMod.attr("_init_link_with_handle")(py::cast(m_link, py::return_value_policy::reference));

    PyConfig_Clear(&config);
    return true;
}

ModuleState PyWorker::state() const
{
    return m_link->state();
}

std::shared_ptr<SyncTimer> PyWorker::timer() const
{
    return m_link->timer();
}

bool PyWorker::isRunning() const
{
    return m_running;
}

void PyWorker::awaitData(int timeoutUsec)
{
    m_link->awaitData(timeoutUsec, []() {
        qApp->processEvents();
    });
}

void PyWorker::raiseError(const std::string &message)
{
    m_running = false;
    std::cerr << "PyWorker-ERROR: " << message << std::endl;
    m_link->raiseError(message);

    // if we were running, ensure we are processing messages again
    setLinkServiced(true);
}

bool PyWorker::loadPythonScript(const std::string &script, const fs::path &wdir)
{
    // drop callbacks that may still reference objects/functions from the previously loaded script.
    resetPyCallbacks();

    // create a clean slate to load the new script
    py::globals().clear();
    m_scriptLoaded = false;

    // the script is the main program, Python's code (e.g. the warnings filters) relies on that name
    py::globals()["__name__"] = "__main__";

    if (!wdir.empty() && !QDir::setCurrent(QString::fromStdString(wdir))) {
        raiseError(std::format("Unable to change working directory to '{}'.", wdir.c_str()));
        return false;
    }

    try {
        // execute the script
        py::exec(script, py::globals());
    } catch (py::error_already_set &e) {
        raiseError(e.what());
        return false;
    }

    m_scriptLoaded = true;
    return true;
}

bool PyWorker::prepareRun()
{
    if (!m_scriptLoaded) {
        raiseError("No Python script loaded.");
        return false;
    }

    bool success = true;
    try {
        // run prepare function if it exists for initial setup
        if (py::globals().contains("prepare")) {
            auto pyFnPrepare = py::globals()["prepare"];
            if (!pyFnPrepare.is_none()) {
                auto res = pyFnPrepare();
                success = res.cast<bool>();
            }
        }

    } catch (py::error_already_set &e) {
        raiseError(e.what());
        return false;
    }

    if (!success) {
        qApp->processEvents();
        if (m_link->state() != ModuleState::ERROR)
            raiseError("The 'prepare' function returned False (no detailed error was emitted).");
        return false;
    }

    // Get the main processing loop of this run ready and have it wait for the start signal
    // It is the "executePythonRunFn" function that will emit the READY state to master in this case.
    QTimer::singleShot(0, this, &PyWorker::executePythonRunFn);

    return true;
}

void PyWorker::start()
{
    if (state() != ModuleState::ERROR)
        setState(ModuleState::RUNNING);

    try {
        if (py::globals().contains("start")) {
            auto pyFnStart = py::globals()["start"];
            if (!pyFnStart.is_none())
                pyFnStart();
        }
    } catch (py::error_already_set &e) {
        raiseError(e.what());
        return;
    }

    m_running = true;
}

bool PyWorker::stop()
{
    m_running = false;
    QCoreApplication::processEvents();

    try {
        if (py::globals().contains("stop")) {
            auto pyFnStop = py::globals()["stop"];
            if (!pyFnStop.is_none())
                pyFnStop();
        }
    } catch (py::error_already_set &e) {
        raiseError(e.what());
        return false;
    }

    if (state() != ModuleState::ERROR)
        setState(ModuleState::IDLE);
    return true;
}

void PyWorker::shutdown()
{
    m_running = false;
    qCDebug(logPyWorker).noquote() << "Shutting down.";
    QCoreApplication::processEvents();
    awaitData(1000);
    // Use quit() instead of exit() so the Qt event loop returns from a.exec() in main(),
    // allowing the C++ stack to unwind and all destructors to run properly.
    qApp->quit();
}

static QString pyObjectToQStr(PyObject *pyObj)
{
    if (!PyList_Check(pyObj)) {
        // not a list
        auto pyStr = PyObject_Str(pyObj);
        if (pyStr == nullptr)
            return QString();
        const auto qStr = QString::fromUtf8(PyUnicode_AsUTF8(pyStr));
        Py_XDECREF(pyStr);
        return qStr;
    }

    const auto listLen = PyList_Size(pyObj);
    if (listLen < 0)
        return QString();

    QString qResStr("");
    for (Py_ssize_t i = 0; i < listLen; i++) {
        auto pyItem = PyList_GetItem(pyObj, i);
        auto pyStr = PyObject_Str(pyItem);
        if (pyStr == nullptr)
            continue;
        qResStr.append(QString::fromUtf8(PyUnicode_AsUTF8(pyStr)));
        Py_XDECREF(pyStr);
    }
    return qResStr;
}

void PyWorker::emitPyError()
{
    PyObject *excType, *excValue, *excTraceback;
    PyErr_Fetch(&excType, &excValue, &excTraceback);
    PyErr_NormalizeException(&excType, &excValue, &excTraceback);

    QString message;
    if (excType)
        message = pyObjectToQStr(excType);

    if (excValue) {
        const auto str = pyObjectToQStr(excValue);
        if (!str.isEmpty())
            message = QString::fromUtf8("%1\n%2").arg(message).arg(str);
    }

    if (excTraceback) {
        // let's try to generate a useful traceback
        auto pyTbModName = PyUnicode_FromString("traceback");
        auto pyTbMod = PyImport_Import(pyTbModName);
        Py_DECREF(pyTbModName);

        if (pyTbModName == nullptr) {
            // we can't create a good backtrace, just print the thing as string as a fallback
            const auto str = pyObjectToQStr(excTraceback);
            if (!str.isEmpty())
                message = QString::fromUtf8("%1\n%2").arg(message).arg(str);
        } else {
            const auto pyFnFormatE = PyObject_GetAttrString(pyTbMod, "format_exception");
            if (pyFnFormatE && PyCallable_Check(pyFnFormatE)) {
                auto pyTbVal = PyObject_CallFunctionObjArgs(pyFnFormatE, excType, excValue, excTraceback, nullptr);
                const auto str = pyObjectToQStr(pyTbVal);
                if (str != nullptr)
                    message = QString::fromUtf8("%1\n%2").arg(message).arg(str);
            } else {
                message = QString::fromUtf8("%1\n<<Unable to format traceback.>>").arg(message);
            }
        }
    }

    if (message.isEmpty())
        message = QStringLiteral("An unknown Python error occured.");

    raiseError("Python:\n" + message.toStdString());

    Py_XDECREF(excTraceback);
    Py_XDECREF(excType);
    Py_XDECREF(excValue);
}

void PyWorker::executePythonRunFn()
{
    // don't attempt to run if we have already failed
    if (m_link->state() == ModuleState::ERROR)
        return;

    // find the "run" function - if it does not exist, we will create
    // our own run function that does only listen for messages.
    py::object pyFnRun = py::none();
    if (py::globals().contains("run"))
        pyFnRun = py::globals()["run"];

    // signal that we are ready now, preparations are done
    m_link->setState(ModuleState::READY);

    // while we are not running, wait for the start signal
    setLinkServiced(false);
    while (!m_running) {
        m_link->awaitData(1 * 1000); // 1ms timeout
        QCoreApplication::processEvents();

        // exit promptly on SIGTERM/SIGINT so the outer exec() can process the quit.
        if (m_link->isShutdownPending()) {
            qApp->quit();
            return;
        }

        if (m_link->state() == ModuleState::ERROR) {
            // bail out if any error was raised
            setLinkServiced(true);
            return;
        }
    }

    m_link->setState(ModuleState::RUNNING);
    if (pyFnRun.is_none()) {
        // we have no run function, so we just listen for events implicitly
        while (m_running) {
            m_link->awaitData(100 * 1000); // 100ms timeout
            QCoreApplication::processEvents();
            if (m_link->isShutdownPending())
                return;
        }
    } else {
        // call the run function
        try {
            pyFnRun();
        } catch (py::error_already_set &e) {
            raiseError(e.what());
        }
    }

    // we aren't ready anymore,
    // and also stopped running the loop
    m_link->setState(ModuleState::IDLE);
    m_running = false;

    // ensure any pending emitted events are processed
    setLinkServiced(true);
    qApp->processEvents();
}

void PyWorker::setState(ModuleState state)
{
    m_link->setState(state);
}
