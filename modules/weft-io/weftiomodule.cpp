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

#include "weftiomodule.h"

#include <QTimer>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <expected>
#include <limits>
#include <poll.h>
#include <sys/eventfd.h>
#include <thread>
#include <unistd.h>
#include <weft/weft.h>

#include "weftsettingsdialog.h"

SYNTALOS_MODULE(WeftIOModule)

using namespace Syntalos;
using namespace std::chrono_literals;

namespace
{

/// pings per refresh of the clock estimate right after the run started
constexpr unsigned START_CLOCK_REFRESH_PINGS = 8;

/// ping faster during the first seconds of a run, until the clock drift can be fitted
constexpr auto STARTUP_PING_INTERVAL = 10ms;
constexpr int64_t STARTUP_PING_PHASE_US = 3 * 1000 * 1000;

/// how often to try opening a port that another program (e.g. ModemManager) holds right now
constexpr int OPEN_ATTEMPTS = 10;
constexpr auto OPEN_RETRY_DELAY = 200ms;

/// how far the board's analog sampling rate may be off the requested one, which the stream metadata names
/// (the board rounds rates a little, by at most about 6e-5 near its highest rate)
constexpr double MAX_ADC_RATE_DEVIATION = 1e-4;

/// default pulse length if a LineCommand does not specify one
constexpr int64_t DEFAULT_PULSE_US = 50 * 1000;

/// LineCommands processed per notification before yielding to the device
constexpr int MAX_COMMANDS_PER_WAKE = 64;

/// command failures that are logged one by one, the ones after that are only counted
constexpr uint64_t MAX_LOGGED_FAILURES = 10;

/// how often the status shows the progress of the run and new problems are logged
constexpr int64_t STATUS_INTERVAL_US = 2 * 1000 * 1000;

/// longest wait for the board, so the status updates even if nothing arrives
constexpr int64_t MAX_POLL_WAIT_US = 250 * 1000;

/// the worker tracks pins in 64-bit masks, like the board's reserved pins
constexpr unsigned MAX_PINS = 64;

/// microseconds since the (arbitrary) epoch of the master clock
inline int64_t absUsNow()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(symaster_clock::now().time_since_epoch()).count();
}

inline int64_t absUs(const symaster_timepoint &tp)
{
    return std::chrono::duration_cast<std::chrono::microseconds>(tp.time_since_epoch()).count();
}

inline QString errnoString()
{
    return QString::fromLocal8Bit(strerror(errno));
}

inline QString errorText(const weft::Error &error)
{
    return QString::fromStdString(error.message);
}

/// read a non-blocking eventfd until it is no longer readable
void drainFd(int fd)
{
    uint64_t v;
    while (read(fd, &v, sizeof(v)) > 0) {
    }
}

/// true if setting up a pin with @p b changes nothing on a pin set up with @p a
bool sameSetup(const weft::CmdSetPinMode &a, const weft::CmdSetPinMode &b)
{
    if (a.mode != b.mode)
        return false;
    if (weft::isDigitalInput(a.mode))
        return a.edges == b.edges && a.debounceUs == b.debounceUs;
    if (a.mode == weft::PinMode::Pwm)
        return a.pwmFreqHz == b.pwmFreqHz;
    return true;
}

/// errors on the USB link; libweft counts lost messages separately, as they usually are among these as well
uint64_t linkErrorCount(const weft::SessionStats &stats)
{
    return stats.crcErrors + stats.framingErrors + stats.malformedMessages;
}

/// what the board reports for a PWM output it sets up
void logPwmTiming(QuillLogger *log, unsigned pin, const weft::PwmTiming &pwm)
{
    LOG_INFO(log, "GPIO {}: PWM at {:.3f} Hz with {} duty steps", pin, pwm.frequencyHz(), pwm.dutySteps);
}

/// PWM duty of a LineCommand, which is 16 bit on the board
uint16_t pwmDuty(const LineCommand &cmd)
{
    return static_cast<uint16_t>(std::min<uint32_t>(cmd.value, 65535));
}

/// single readings of an analog input, taken from its stream at a lower rate
struct AnalogReadingState {
    int gpio{0};
    unsigned column{0}; /// of the input in the ADC rows
    double periodUs{0};
    std::optional<double> nextDevUs{}; /// device time the next reading is due at, unset before the first
};

const auto CTL_PORT_ID = QStringLiteral("weft-ctl");
const auto EVENTS_PORT_ID = QStringLiteral("weft-events");
const auto ANALOG_PORT_ID = QStringLiteral("weft-analog-sig");
const auto ANALOG_READINGS_PORT_ID = QStringLiteral("weft-analog-ev");

} // namespace

class WeftIOModule : public AbstractModule
{
    Q_OBJECT

private:
    WeftSettingsDialog *m_dlg;

    std::shared_ptr<StreamInputPort<LineCommand>> m_ctlIn;
    std::shared_ptr<DataStream<LineReading>> m_evOut;
    std::shared_ptr<DataStream<SignalBlockU16>> m_anOut;      /// only while analog inputs are configured
    std::shared_ptr<DataStream<LineReading>> m_anReadingsOut; /// only while an analog input has readings

    int m_wakeFd{-1}; /// wakes the worker's poll() loop when the run is stopped

public:
    explicit WeftIOModule(WeftIOModuleInfo *modInfo, QObject *parent = nullptr)
        : AbstractModule(parent)
    {
        m_ctlIn = registerInputPort<LineCommand>(CTL_PORT_ID, QStringLiteral("Line Control"));
        m_evOut = registerOutputPort<LineReading>(EVENTS_PORT_ID, QStringLiteral("Line Readings"));

        m_dlg = new WeftSettingsDialog;
        m_dlg->setWindowIcon(modInfo->icon());
        addSettingsWindow(m_dlg);
        connect(m_dlg, &WeftSettingsDialog::pinsChanged, this, &WeftIOModule::updateAnalogPorts);
        updateAnalogPorts();

        m_wakeFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    }

    ~WeftIOModule() override
    {
        if (m_wakeFd >= 0)
            close(m_wakeFd);
    }

    ModuleFeatures features() const override
    {
        return ModuleFeature::SHOW_SETTINGS;
    }

    ModuleDriverKind driver() const override
    {
        return ModuleDriverKind::THREAD_DEDICATED;
    }

    /**
     * Have the "Analog Signals" port only while the settings have analog inputs, and the
     * "Analog Readings" port only while one of them emits readings.
     */
    void updateAnalogPorts()
    {
        const auto cfg = m_dlg->config();
        const bool hasAnalog = cfg.adcChannelMask() != 0;
        if (hasAnalog && !m_anOut) {
            m_anOut = registerOutputPort<SignalBlockU16>(ANALOG_PORT_ID, QStringLiteral("Analog Signals"));
        } else if (!hasAnalog && m_anOut) {
            removeOutPortById(ANALOG_PORT_ID);
            m_anOut.reset();
        }

        const bool hasReadings = cfg.hasAnalogReadings();
        if (hasReadings && !m_anReadingsOut) {
            m_anReadingsOut = registerOutputPort<LineReading>(
                ANALOG_READINGS_PORT_ID,
                QStringLiteral("Analog Readings"));
        } else if (!hasReadings && m_anReadingsOut) {
            removeOutPortById(ANALOG_READINGS_PORT_ID);
            m_anReadingsOut.reset();
        }
    }

    void usbHotplugEvent(UsbHotplugEventKind kind) override
    {
        if (m_running)
            return;
        m_dlg->scanDevices();

        // a new tty may not be fully set up yet (or be probed by ModemManager), so look once more later
        if (kind == UsbHotplugEventKind::DEVICE_ARRIVED || kind == UsbHotplugEventKind::DEVICES_CHANGE)
            QTimer::singleShot(1000, this, [this] {
                if (!m_running)
                    m_dlg->scanDevices();
            });
    }

    bool prepare(const RunInfo &) override
    {
        const auto cfg = m_dlg->config();

        if (cfg.deviceSerial.isEmpty() && cfg.devicePath.isEmpty()) {
            raiseError(QStringLiteral("No Weft board selected. Connect a board and choose it in the module settings."));
            return false;
        }
        if (m_wakeFd < 0) {
            raiseError(QStringLiteral("Unable to create the wake-up event for the board thread."));
            return false;
        }

        auto boardConfig = cfg.boardConfig();
        const uint16_t adcMask = cfg.adcChannelMask();

        // catch what the board would refuse before the run starts
        if (cfg.board.gpioCount > MAX_PINS) {
            raiseError(QStringLiteral("Boards with more than %1 GPIOs are not supported.").arg(MAX_PINS));
            return false;
        }
        if (auto r = weft::validate(boardConfig, cfg.board); !r) {
            raiseError(QStringLiteral("Invalid Weft IO settings: %1").arg(QString::fromStdString(r.error().message)));
            return false;
        }
        // the ports follow the settings, so this only fails if they were not updated
        if ((adcMask != 0) != (m_anOut != nullptr) || cfg.hasAnalogReadings() != (m_anReadingsOut != nullptr)) {
            raiseError(QStringLiteral("The analog output ports do not match the Weft IO settings."));
            return false;
        }

        // Lines and signals are named in GPIO order. For the analog inputs, this is the order the
        // ADC samples their channels in, i.e. the columns of a row of samples.
        MetaArray digitalLines, digitalNames, analogNames, readingLines, readingNames;
        std::vector<AnalogReadingState> analogReadings;
        for (const auto &pc : cfg.pins) {
            const auto name = pc.label.isEmpty() ? QStringLiteral("GPIO%1").arg(pc.gpio).toStdString()
                                                 : pc.label.toStdString();
            if (weft::isDigitalInput(pc.mode)) {
                digitalLines.push_back(static_cast<int64_t>(pc.gpio));
                digitalNames.push_back(name);
            } else if (pc.mode == weft::PinMode::AnalogIn) {
                if (pc.readingsHz > 0) {
                    analogReadings.push_back(
                        AnalogReadingState{
                            .gpio = pc.gpio,
                            .column = static_cast<unsigned>(analogNames.size()),
                            .periodUs = 1e6 / pc.readingsHz});
                    readingLines.push_back(static_cast<int64_t>(pc.gpio));
                    readingNames.push_back(name);
                }
                analogNames.push_back(name);
            }
        }

        m_evOut->setMetadataValue("time_unit", std::string{"microseconds"});
        m_evOut->setMetadataValue("data_unit", std::string{"ttl"});
        m_evOut->setMetadataValue("is_digital", true);
        m_evOut->setMetadataValue("lines", digitalLines);
        m_evOut->setMetadataValue("signal_names", digitalNames);
        m_evOut->setSuggestedDataName(QStringLiteral("%1/events").arg(datasetNameSuggestion()));
        m_evOut->start();

        if (m_anOut) {
            // the timestamp of a row is the time its first (lowest) channel was sampled
            m_anOut->setMetadataValue("signal_names", analogNames);
            m_anOut->setMetadataValue("time_unit", std::string{"microseconds"});
            m_anOut->setMetadataValue("data_unit", std::string{"adc-counts"});
            m_anOut->setMetadataValue("sample_rate", cfg.adcRateHz);
            m_anOut->setSuggestedDataName(QStringLiteral("%1/analog").arg(datasetNameSuggestion()));
            m_anOut->start();
        }
        if (m_anReadingsOut) {
            m_anReadingsOut->setMetadataValue("time_unit", std::string{"microseconds"});
            m_anReadingsOut->setMetadataValue("data_unit", std::string{"adc-counts"});
            m_anReadingsOut->setMetadataValue("is_digital", false);
            m_anReadingsOut->setMetadataValue("lines", readingLines);
            m_anReadingsOut->setMetadataValue("signal_names", readingNames);
            m_anReadingsOut->setSuggestedDataName(QStringLiteral("%1/analog-readings").arg(datasetNameSuggestion()));
            m_anReadingsOut->start();
        }

        // libweft converts the timestamps; the synchronizer monitors how well that works
        auto clockSync = initClockSynchronizer();
        clockSync->setCalibrationPointsCount(46);
        clockSync->setTolerance(microseconds_t(250));
        clockSync->setStrategies(TimeSyncStrategy::SHIFT_TIMESTAMPS_FWD | TimeSyncStrategy::SHIFT_TIMESTAMPS_BWD);
        if (!clockSync->start()) {
            raiseError(QStringLiteral("Unable to set up the clock synchronizer."));
            return false;
        }

        m_dlg->setRunning(true);
        setWorker(
            Worker{
                .cfg = cfg,
                .boardConfig = std::move(boardConfig),
                .ctlSub = m_ctlIn->hasSubscription() ? m_ctlIn->subscription() : nullptr,
                .evOut = m_evOut,
                .anOut = m_anOut,
                .anReadingsOut = m_anReadingsOut,
                .clockSync = std::move(clockSync),
                .onBoardInfo = mainCallback([this](const weft::BoardInfo &info) {
                    m_dlg->applyBoardInfo(info);
                }),
                .onPinModeChanged = mainCallback([this](const int &gpio, const weft::PinMode &mode) {
                    m_dlg->applyRuntimePinMode(gpio, mode);
                }),
                .wakeFd = m_wakeFd,
                .adcMask = adcMask,
                .analogReadings = std::move(analogReadings),
            });
        return true;
    }

    void preStop() override
    {
        // the worker may be waiting for the board in poll(), wake it so it ends right away
        const uint64_t one = 1;
        if (write(m_wakeFd, &one, sizeof(one)) < 0) {
            // nothing sensible to do, the poll() timeout ends the worker's loop as well
        }
    }

    /**
     * Talks to the Weft board, in the module's dedicated thread.
     *
     * Before the run starts, the worker connects to the board, applies the pin configuration
     * and calibrates the clock. During the run, a poll() loop waits for data from the board,
     * line commands from other modules and the wake-up event that ends the run. libweft's
     * Session decodes the data, keeps the clock estimate up to date and sends the pings for it.
     */
    struct Worker {
        WorkerContext mod{};
        WeftRunConfig cfg;
        weft::BoardConfig boardConfig;
        std::shared_ptr<StreamSubscription<LineCommand>> ctlSub;
        std::shared_ptr<DataStream<LineReading>> evOut;
        std::shared_ptr<DataStream<SignalBlockU16>> anOut;
        std::shared_ptr<DataStream<LineReading>> anReadingsOut;
        std::unique_ptr<SecondaryClockSynchronizer> clockSync;
        MainCallback<weft::BoardInfo> onBoardInfo;
        MainCallback<int, weft::PinMode> onPinModeChanged;
        int wakeFd{-1}; /// owned by the module, which signals it to end the run

        // analog acquisition, as set up by the module
        uint16_t adcMask{0};
        std::vector<AnalogReadingState> analogReadings;

        // state of the thread
        weft::Session *session{nullptr}; /// valid while run() runs
        int64_t startAbsUs{0};
        bool started{false};
        bool streaming{false};
        /// what each pin was last asked to be, unset while that is not known
        std::array<std::optional<weft::CmdSetPinMode>, MAX_PINS> pinSetup{};
        QString lastFailure{};
        uint64_t reportedLinkErrors{0};
        uint64_t reportedLostFrames{0};
        uint64_t reportedLostEvents{0};
        uint64_t reportedDroppedBlocks{0};
        uint64_t reportedPauses{0};
        uint64_t pausedPinsSinceReport{0};

        // statistics, read back by the module once the run has ended
        uint64_t eventCount{0};
        uint64_t blockCount{0};
        uint64_t inputPauses{0};
        uint64_t commandFailures{0};
        weft::SessionStats sessionStats{};
        weft::ClockStatus clockStatus{};

        /// receives everything the session decodes
        struct Handler final : weft::SessionHandler {
            Worker &w;

            explicit Handler(Worker &worker)
                : w(worker)
            {
            }

            void onDigitalEvent(const weft::DigitalEvent &event) override
            {
                if (!w.streaming)
                    return;
                // the board stops reporting an input whose edges come too fast for a moment
                if (event.kind == weft::DigitalEventKind::Paused) {
                    w.inputPauses++;
                    if (event.pin < MAX_PINS)
                        w.pausedPinsSinceReport |= 1ull << event.pin;
                }
                // Paused and Resumed carry the input's level as well, so they are readings too
                w.pushReading(*w.evOut, event.pin, event.level ? 1 : 0, event.tDevUs);
                w.eventCount++;
            }

            void onAdcBlock(const weft::AdcBlock &block) override
            {
                if (w.streaming)
                    w.handleAdcBlock(block);
            }

            void onReply(const weft::Reply &reply) override
            {
                w.handleReply(reply);
            }

            void onPingExchange(const weft::ClockSample &sample, bool accepted) override
            {
                w.feedClockMonitor(sample, accepted);
            }

            void onDeviceLog(weft::LogLevel level, std::string_view text) override
            {
                if (level >= weft::LogLevel::Warning)
                    LOG_WARNING(w.mod.log, "Board: {}", text);
                else
                    LOG_INFO(w.mod.log, "Board: {}", text);
            }
        };

        /// the serial connection to the board and the libweft objects that talk over it
        struct Connection {
            weft::SerialPort port;
            Handler handler;
            weft::Board board;

            explicit Connection(Worker &w)
                : handler(w),
                  board(port, handler, weft::SessionOptions{.hostClock = absUsNow})
            {
            }
        };

        std::expected<void, QString> run()
        {
            Connection conn(*this);
            session = &conn.board.session();

            // connecting resets the board, which leaves the pins we do not configure unused
            for (unsigned gpio = 0; gpio < pinSetup.size(); gpio++)
                pinSetup[gpio] = weft::CmdSetPinMode{.pin = static_cast<uint8_t>(gpio)};
            for (const auto &pin : boardConfig.pins)
                pinSetup[pin.pin] = pin;

            auto res = runBoard(conn);

            sessionStats = session->stats();
            clockStatus = session->clockStatus();
            session = nullptr;
            return res;
        }

        std::expected<void, QString> runBoard(Connection &conn)
        {
            if (auto res = setupBoard(conn); !res) {
                // the pins may be set up already, and closing the port only resets a board that streams
                if (conn.port.isOpen())
                    conn.board.shutdown();
                return res;
            }

            const int ctlFd = ctlSub ? ctlSub->enableNotify() : -1;

            // a wake-up meant for an earlier run must not end this one
            drainFd(wakeFd);

            // the master clock starts right before we are released
            mod.waitForStart();
            startAbsUs = absUs(mod.timer->startTime());

            // the start may have been aborted, e.g. because another module failed
            std::expected<void, QString> res;
            if (mod.running()) {
                started = true;
                res = acquire(conn, ctlFd);
                // what went wrong since the last status update
                reportProblems(session->stats());
            }

            if (ctlSub)
                ctlSub->disableNotify();
            streaming = false;
            // returns the pins to their unused state and stops the streams
            if (conn.port.isOpen())
                conn.board.shutdown();
            return res;
        }

        /**
         * Open the port, check the board and apply the pin configuration.
         */
        std::expected<void, QString> setupBoard(Connection &conn)
        {
            auto &port = conn.port;
            auto &board = conn.board;
            const auto path = findWeftDevicePath(cfg.deviceSerial, cfg.devicePath);
            if (path.isEmpty())
                return std::unexpected(QStringLiteral("The Weft board \"%1\" is not connected.")
                                           .arg(cfg.deviceSerial.isEmpty() ? cfg.devicePath : cfg.deviceSerial));

            // a freshly plugged-in board may be probed by ModemManager for a moment
            // (running() only becomes true once the run starts, so it must not gate this pre-start setup)
            auto opened = port.open(path.toStdString());
            for (int attempt = 1; attempt < OPEN_ATTEMPTS && !opened && opened.error().kind == weft::ErrorKind::Busy;
                 attempt++) {
                std::this_thread::sleep_for(OPEN_RETRY_DELAY);
                opened = port.open(path.toStdString());
            }
            if (!opened)
                return std::unexpected(errorText(opened.error()));

            const auto info = board.connect();
            if (!info)
                return std::unexpected(QStringLiteral("%1 (%2)").arg(errorText(info.error()), path));
            // on a mismatch, the settings must stay as they are until the user had a look at them
            if (!weftSameLayout(*info, cfg.board))
                return std::unexpected(
                    QStringLiteral(
                        "The connected Weft board (%1) has a different pin layout than the board the settings were "
                        "made for (%2). Please open the Weft IO settings and check the pin configuration.")
                        .arg(weftBoardSummary(*info), weftBoardSummary(cfg.board)));
            onBoardInfo(*info);

            LOG_INFO(
                mod.log,
                "Connected to Weft board {} at {} ({}, firmware {}, {} GPIOs)",
                info->serialNumber(),
                path.toStdString(),
                weft::toString(info->chip),
                info->firmwareVersion(),
                info->gpioCount);
            mod.setStatusMessage(QStringLiteral("Connected (%1, firmware %2)")
                                     .arg(
                                         QString::fromLatin1(weft::toString(info->chip)),
                                         QString::fromStdString(info->firmwareVersion())));

            if (auto r = configureBoard(board, *info); !r)
                return r;

            // estimate the clock before the run starts, so the very first events can be converted
            if (auto r = board.calibrateClock(); !r)
                return std::unexpected(
                    QStringLiteral(
                        "%1. The USB connection to the board is too congested for precise timestamps; please connect "
                        "it directly to the computer instead of through a hub or a virtual machine.")
                        .arg(errorText(r.error())));
            // calibrateClock() only succeeds once there is an estimate
            const auto clock = session->clockStatus();
            LOG_DEBUG(
                mod.log,
                "Preliminary clock offset: {} µs (best RTT {} µs)",
                clock.estimate->offsetUs,
                clock.bestRttUs.value_or(-1));

            return {};
        }

        /**
         * Apply the pin and ADC configuration, like weft::Board::configure() does, but look at
         * the timings the board picked.
         */
        std::expected<void, QString> configureBoard(weft::Board &board, const weft::BoardInfo &info)
        {
            if (auto r = weft::validate(boardConfig, info); !r)
                return std::unexpected(errorText(r.error()));

            for (const auto &pin : boardConfig.pins) {
                const auto reply = board.request(pin);
                if (!reply)
                    return std::unexpected(
                        QStringLiteral("Unable to configure the board: %1").arg(errorText(reply.error())));
                if (const auto *pwm = std::get_if<weft::PwmTiming>(&*reply))
                    logPwmTiming(mod.log, pin.pin, *pwm);
            }

            if (!boardConfig.adc.has_value())
                return {};
            const auto reply = board.request(*boardConfig.adc);
            if (!reply)
                return std::unexpected(
                    QStringLiteral("Unable to configure the board: %1").arg(errorText(reply.error())));
            const auto *timing = std::get_if<weft::AdcTiming>(&*reply);
            if (timing == nullptr)
                return std::unexpected(QStringLiteral("The board did not report the timing of its analog inputs."));

            // the stream metadata announced the requested rate, which must be what the board samples at
            const double rateHz = timing->rateHz();
            if (std::abs(rateHz / cfg.adcRateHz - 1.0) > MAX_ADC_RATE_DEVIATION)
                return std::unexpected(
                    QStringLiteral(
                        "The board can not sample the analog inputs at %1 Hz, the closest rate it can do is "
                        "%2 Hz. Please change the analog sampling rate in the Weft IO settings.")
                        .arg(cfg.adcRateHz, 0, 'f', 2)
                        .arg(rateHz, 0, 'f', 2));
            LOG_INFO(mod.log, "Sampling the analog inputs at {:.6f} Hz", rateHz);
            return {};
        }

        /**
         * Stream data from the board until the run ends.
         */
        std::expected<void, QString> acquire(Connection &conn, int ctlFd)
        {
            auto &port = conn.port;
            auto &board = conn.board;
            auto &handler = conn.handler;

            // waiting for the start may have taken a while, so refresh the clock estimate first
            if (auto r = board.calibrateClock(START_CLOCK_REFRESH_PINGS); !r)
                return std::unexpected(QStringLiteral("Lost the clock of the board: %1").arg(errorText(r.error())));

            // the initial level snapshots arrive right after the reply, the handler pushes them
            streaming = true;
            const auto streams = boardConfig.adc.has_value() ? weft::Streams::All : weft::Streams::Digital;
            if (auto r = board.request(weft::CmdStartStreams{.streams = streams}); !r)
                return std::unexpected(QStringLiteral("Unable to start data streams: %1").arg(errorText(r.error())));

            // ping faster at first, until enough time passed to fit the clock drift
            session->setPingInterval(STARTUP_PING_INTERVAL);
            bool startupPings = true;
            const int64_t acquireStartUs = absUsNow();

            std::array<std::byte, 16384> buffer;
            int64_t lastStatusUs = acquireStartUs;
            while (mod.running()) {
                if (startupPings && absUsNow() - acquireStartUs > STARTUP_PING_PHASE_US) {
                    startupPings = false;
                    session->setPingInterval(std::chrono::milliseconds(cfg.pingIntervalMs));
                    logClockFit(session->clockStatus());
                }

                const auto wait = std::min<int64_t>(session->service(handler).count(), MAX_POLL_WAIT_US);
                if (session->hasPendingOutput()) {
                    // all of it in one write, see Session::pendingOutput()
                    const auto n = port.writeSome(session->pendingOutput());
                    if (!n)
                        return std::unexpected(
                            QStringLiteral("Communication with the Weft board failed: %1").arg(errorText(n.error())));
                    session->consumeOutput(*n);
                }

                // the line commands are only watched if something is connected to their port
                struct pollfd fds[] = {
                    {port.fd(), static_cast<short>(POLLIN | (session->hasPendingOutput() ? POLLOUT : 0)), 0},
                    {wakeFd,    POLLIN,                                                                   0},
                    {ctlFd,     POLLIN,                                                                   0},
                };
                const nfds_t nfds = ctlFd >= 0 ? 3 : 2;

                // ppoll() for microsecond timeouts, so the session can spread its pings over the USB frame
                const struct timespec timeout{
                    .tv_sec = static_cast<time_t>(wait / 1000000),
                    .tv_nsec = static_cast<long>(wait % 1000000) * 1000};
                const int r = ppoll(fds, nfds, &timeout, nullptr);
                if (r < 0) {
                    if (errno == EINTR)
                        continue;
                    return std::unexpected(QStringLiteral("poll() failed: %1").arg(errnoString()));
                }

                // a board that went away only shows up here, reading from it just returns nothing
                if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL))
                    return std::unexpected(QStringLiteral("The Weft board was disconnected."));
                if (fds[0].revents & POLLIN) {
                    for (;;) {
                        // take the time first, it dates ping replies
                        const int64_t rxTime = session->hostNowUs();
                        const auto n = port.readAvailable(buffer);
                        if (!n)
                            return std::unexpected(QStringLiteral("Communication with the Weft board failed: %1")
                                                       .arg(errorText(n.error())));
                        if (*n == 0)
                            break;
                        session->receive(std::span(buffer).first(*n), handler, rxTime);
                        if (*n < buffer.size())
                            break;
                    }
                }

                // the module is about to stop the run
                if (fds[1].revents & POLLIN)
                    break;

                if (ctlFd >= 0 && (fds[2].revents & POLLIN)) {
                    ctlSub->acknowledgeNotify();
                    for (int i = 0; i < MAX_COMMANDS_PER_WAKE; i++) {
                        const auto maybeCmd = ctlSub->peekNext();
                        if (!maybeCmd.has_value())
                            break;
                        processLineCommand(maybeCmd.value());
                    }
                    ctlSub->rearmNotifyIfPending();
                }

                const int64_t nowUs = absUsNow();
                if (nowUs - lastStatusUs > STATUS_INTERVAL_US) {
                    lastStatusUs = nowUs;
                    updateStatus();
                }
            }

            return {};
        }

        void logClockFit(const weft::ClockStatus &clock)
        {
            const auto pings = clock.accepted + clock.rejected;
            if (!clock.estimate.has_value()) {
                LOG_WARNING(
                    mod.log,
                    "No estimate of the board's clock yet ({} of {} pings accepted)",
                    clock.accepted,
                    pings);
                return;
            }
            if (!clock.estimate->driftPpm.has_value()) {
                LOG_INFO(
                    mod.log,
                    "Clock drift of the board not fitted yet: jitter {:.1f} µs ({} of {} pings accepted)",
                    clock.estimate->jitterUs,
                    clock.accepted,
                    pings);
                return;
            }
            LOG_INFO(
                mod.log,
                "Clock of the board fitted: drift {:.2f} ppm, jitter {:.1f} µs, best RTT {} µs ({} of {} pings "
                "accepted)",
                *clock.estimate->driftPpm,
                clock.estimate->jitterUs,
                clock.bestRttUs.value_or(-1),
                clock.accepted,
                pings);
        }

        /**
         * Convert a device timestamp (µs since board boot) to master time.
         */
        microseconds_t toMaster(uint64_t tDevUs) const
        {
            // the session's host clock is the master clock, see SessionOptions::hostClock
            const auto hostUs = session != nullptr ? session->deviceToHostUs(tDevUs) : std::nullopt;
            if (!hostUs.has_value())
                return microseconds_t(0);
            return microseconds_t(std::max<int64_t>(*hostUs - startAbsUs, 0));
        }

        /**
         * Feed ping exchanges of the run to the SecondaryClockSynchronizer. The conversion itself is
         * done by libweft's fit of offset and drift; the synchronizer sees how far the actual
         * exchanges are off that fit and reports the quality of the synchronization.
         */
        void feedClockMonitor(const weft::ClockSample &sample, bool accepted)
        {
            if (!accepted || !started || session == nullptr)
                return;
            const auto fitted = session->deviceToHostUs(static_cast<uint64_t>(sample.devMidUs));
            microseconds_t master(sample.hostMidUs - startAbsUs);
            if (!fitted.has_value() || master.count() < 0)
                return;
            clockSync->processTimestamp(master, microseconds_t(*fitted - startAbsUs));
        }

        void pushReading(DataStream<LineReading> &stream, uint16_t lineId, uint32_t value, uint64_t tDevUs)
        {
            LineReading r;
            r.lineId = lineId;
            r.value = value;
            r.time = toMaster(tDevUs);
            stream.push(r);
        }

        void handleAdcBlock(const weft::AdcBlock &block)
        {
            if (block.channelMask != adcMask) {
                noteFailure(QStringLiteral("Received analog data for unexpected channel set 0x%1")
                                .arg(block.channelMask, 0, 16));
                return;
            }

            const auto rows = block.rowCount();
            const auto nchan = block.channelCount();
            SignalBlockU16 out(static_cast<uint>(rows), static_cast<uint>(nchan));
            for (size_t r = 0; r < rows; r++) {
                // a row is stamped with the time of its first (lowest) channel
                out.timestamps(static_cast<Eigen::Index>(r)) = static_cast<uint64_t>(
                    toMaster(block.rowTimeUs(r)).count());
                for (unsigned c = 0; c < nchan; c++)
                    out.data(static_cast<Eigen::Index>(r), c) = block.sample(r, c);

                // readings of single channels at a lower rate, with the exact time of their sample
                for (auto &st : analogReadings) {
                    const uint64_t tDev = block.sampleTimeUs(r, st.column);
                    const auto t = static_cast<double>(tDev);
                    if (st.nextDevUs.has_value() && t < *st.nextDevUs)
                        continue;
                    pushReading(*anReadingsOut, static_cast<uint16_t>(st.gpio), block.sample(r, st.column), tDev);
                    // step from the last due time, so the readings keep their rate exactly
                    double next = st.nextDevUs.value_or(t);
                    while (next <= t)
                        next += st.periodUs;
                    st.nextDevUs = next;
                }
            }
            anOut->push(std::move(out));
            blockCount++;
        }

        void handleReply(const weft::Reply &reply)
        {
            const auto lineId = static_cast<uint16_t>(reply.tag);
            const auto *m = std::get_if<weft::CmdSetPinMode>(&reply.command);
            if (!reply.result.has_value()) {
                noteFailure(QStringLiteral("Line %1: %2").arg(lineId).arg(errorText(reply.result.error())));
                // the board may have refused the new mode, or applied it without its answer reaching us
                if (m != nullptr)
                    pinSetup[m->pin].reset();
                return;
            }

            // a line command changed the mode of a pin; the settings follow
            if (m != nullptr) {
                onPinModeChanged(m->pin, m->mode);
                if (const auto *pwm = std::get_if<weft::PwmTiming>(&*reply.result))
                    logPwmTiming(mod.log, m->pin, *pwm);
            }
        }

        /**
         * Count a command that failed (or anything else that went wrong without ending the run),
         * and log it unless too many were logged already.
         */
        void noteFailure(const QString &message)
        {
            commandFailures++;
            lastFailure = message;
            if (commandFailures <= MAX_LOGGED_FAILURES) {
                LOG_WARNING(mod.log, "{}", message.toStdString());
                if (commandFailures == MAX_LOGGED_FAILURES)
                    LOG_WARNING(mod.log, "Further failed commands will only be counted, not logged");
            }
        }

        bool sendCommand(const weft::Command &command, uint16_t lineId)
        {
            if (const auto r = session->send(command, lineId); !r) {
                noteFailure(QStringLiteral("Line %1: %2").arg(lineId).arg(errorText(r.error())));
                return false;
            }
            return true;
        }

        static uint32_t pulseDurationUs(const LineCommand &cmd)
        {
            const int64_t us = cmd.duration.count();
            if (us <= 0)
                return DEFAULT_PULSE_US;
            return static_cast<uint32_t>(std::min<int64_t>(us, std::numeric_limits<uint32_t>::max()));
        }

        /**
         * What a runtime SET_MODE asks the board for. Nothing if the command changes nothing on
         * an analog input, or if it can not be done, which is noted as failure.
         */
        std::optional<weft::CmdSetPinMode> pinModeFor(const LineCommand &cmd)
        {
            // the pin table has what the command does not carry, e.g. the edges to report
            const auto *configured = cfg.pin(cmd.lineId);
            auto pc = configured != nullptr ? *configured : WeftPinConfig{.gpio = cmd.lineId};

            if (cmd.flags.hasFlag(LineModeFlag::IS_OUTPUT)) {
                pc.mode = cmd.flags.hasFlag(LineModeFlag::ANALOG) ? weft::PinMode::Pwm : weft::PinMode::DigitalOut;
                return cfg.pinModeRequest(pc);
            }

            if (!cmd.flags.hasFlag(LineModeFlag::IS_INPUT)) {
                noteFailure(QStringLiteral("SET_MODE for line %1 specifies neither input nor output").arg(cmd.lineId));
                return std::nullopt;
            }

            // the ADC stream is set up before the run, its inputs stay analog inputs
            if (pc.mode == weft::PinMode::AnalogIn)
                return std::nullopt;
            if (cmd.flags.hasFlag(LineModeFlag::ANALOG)) {
                noteFailure(
                    QStringLiteral(
                        "Line %1 can only be an analog input if it is configured as one in the Weft IO settings")
                        .arg(cmd.lineId));
                return std::nullopt;
            }

            // with PULL_DEFAULT, a digital input of the pin table keeps its pull resistor
            const bool keepPull = cmd.flags.hasFlag(LineModeFlag::PULL_DEFAULT) && weft::isDigitalInput(pc.mode);
            if (cmd.flags.hasFlag(LineModeFlag::PULL_UP))
                pc.mode = weft::PinMode::DigitalInPullUp;
            else if (cmd.flags.hasFlag(LineModeFlag::PULL_DOWN))
                pc.mode = weft::PinMode::DigitalInPullDown;
            else if (!keepPull)
                pc.mode = weft::PinMode::DigitalIn;
            return cfg.pinModeRequest(pc);
        }

        void processLineCommand(const LineCommand &cmd)
        {
            if (cmd.lineId >= cfg.board.gpioCount) {
                noteFailure(QStringLiteral("Line %1 does not exist on this board (it has %2 GPIOs)")
                                .arg(cmd.lineId)
                                .arg(cfg.board.gpioCount));
                return;
            }
            const auto pin = static_cast<uint8_t>(cmd.lineId);

            switch (cmd.kind) {
            case LineCommandKind::SET_MODE: {
                // the board sets a pin up anew on every request, which would e.g. drop an output to low
                const auto m = pinModeFor(cmd);
                if (!m.has_value() || (pinSetup[pin].has_value() && sameSetup(*pinSetup[pin], *m)))
                    return;
                if (sendCommand(*m, cmd.lineId))
                    pinSetup[pin] = *m;
                return;
            }

            case LineCommandKind::WRITE_DIGITAL:
                sendCommand(weft::CmdWriteDigital{.pin = pin, .level = cmd.value != 0}, cmd.lineId);
                return;

            case LineCommandKind::WRITE_ANALOG:
                sendCommand(weft::CmdWritePwm{.pin = pin, .duty = pwmDuty(cmd)}, cmd.lineId);
                return;

            case LineCommandKind::WRITE_DIGITAL_PULSE:
                sendCommand(
                    weft::CmdPulseDigital{.pin = pin, .level = cmd.value != 0, .durationUs = pulseDurationUs(cmd)},
                    cmd.lineId);
                return;

            case LineCommandKind::WRITE_ANALOG_PULSE:
                sendCommand(
                    weft::CmdPulsePwm{.pin = pin, .duty = pwmDuty(cmd), .durationUs = pulseDurationUs(cmd)},
                    cmd.lineId);
                return;

            default:
                noteFailure(QStringLiteral("Unsupported line command kind %1").arg(static_cast<int>(cmd.kind)));
                return;
            }
        }

        /// problems that were noticed since the last status update, logged once per interval
        void reportProblems(const weft::SessionStats &stats)
        {
            const uint64_t linkErrors = linkErrorCount(stats);
            if (linkErrors > reportedLinkErrors || stats.lostFrames > reportedLostFrames) {
                LOG_WARNING(
                    mod.log,
                    "Transmission errors on the USB link to the board, some data may be missing "
                    "(CRC errors: {}, framing errors: {}, malformed messages: {}, lost messages: {})",
                    stats.crcErrors,
                    stats.framingErrors,
                    stats.malformedMessages,
                    stats.lostFrames);
                reportedLinkErrors = linkErrors;
                reportedLostFrames = stats.lostFrames;
            }
            if (stats.lostDigitalEvents > reportedLostEvents) {
                LOG_WARNING(
                    mod.log,
                    "The board lost {} digital event(s): the inputs changed faster than USB could carry the events",
                    stats.lostDigitalEvents - reportedLostEvents);
                reportedLostEvents = stats.lostDigitalEvents;
            }
            if (stats.droppedAdcBlocks > reportedDroppedBlocks) {
                LOG_WARNING(
                    mod.log,
                    "The board dropped {} analog data block(s) because the computer did not read them fast enough",
                    stats.droppedAdcBlocks - reportedDroppedBlocks);
                reportedDroppedBlocks = stats.droppedAdcBlocks;
            }
            if (inputPauses > reportedPauses) {
                QStringList pins;
                for (unsigned gpio = 0; gpio < 64; gpio++) {
                    if (pausedPinsSinceReport & (1ull << gpio))
                        pins.append(QString::number(gpio));
                }
                LOG_WARNING(
                    mod.log,
                    "The edges of GPIO {} came too fast, the board stopped reporting them for a moment ({} time(s))",
                    pins.join(QStringLiteral(", ")).toStdString(),
                    inputPauses - reportedPauses);
                reportedPauses = inputPauses;
                pausedPinsSinceReport = 0;
            }
        }

        void updateStatus()
        {
            const auto &stats = session->stats();
            reportProblems(stats);

            QStringList parts;
            parts.append(QStringLiteral("%1 events").arg(eventCount));
            if (adcMask != 0)
                parts.append(QStringLiteral("%1 analog blocks").arg(blockCount));
            if (stats.lostDigitalEvents > 0)
                parts.append(QStringLiteral("%1 events lost").arg(stats.lostDigitalEvents));
            if (inputPauses > 0)
                parts.append(QStringLiteral("%1 input pauses").arg(inputPauses));
            if (stats.droppedAdcBlocks > 0)
                parts.append(QStringLiteral("%1 blocks dropped").arg(stats.droppedAdcBlocks));
            if (linkErrorCount(stats) > 0)
                parts.append(QStringLiteral("%1 link errors").arg(linkErrorCount(stats)));
            if (stats.lostFrames > 0)
                parts.append(QStringLiteral("%1 messages lost").arg(stats.lostFrames));
            if (commandFailures > 0)
                parts.append(QStringLiteral("%1 failed commands (last: %2)").arg(commandFailures).arg(lastFailure));

            const auto clock = session->clockStatus();
            QString status = parts.join(QStringLiteral(", "));
            if (clock.estimate.has_value())
                status += QStringLiteral(" (clock jitter %1 µs)").arg(clock.estimate->jitterUs, 0, 'f', 1);
            mod.setStatusMessage(status);
        }
    };

    void stop() override
    {
        if (auto worker = takeWorker<Worker>()) {
            // the thread has finished, so nothing uses the synchronizer anymore
            safeStopSynchronizer(worker->clockSync);

            const auto &link = worker->sessionStats;
            const auto &clock = worker->clockStatus;
            setRunStatistic(QStringLiteral("digital_events"), static_cast<qulonglong>(worker->eventCount));
            setRunStatistic(QStringLiteral("digital_events_lost"), static_cast<qulonglong>(link.lostDigitalEvents));
            setRunStatistic(QStringLiteral("digital_inputs_paused"), static_cast<qulonglong>(worker->inputPauses));
            setRunStatistic(QStringLiteral("analog_blocks"), static_cast<qulonglong>(worker->blockCount));
            setRunStatistic(QStringLiteral("analog_blocks_dropped"), static_cast<qulonglong>(link.droppedAdcBlocks));
            setRunStatistic(QStringLiteral("commands_failed"), static_cast<qulonglong>(worker->commandFailures));
            setRunStatistic(QStringLiteral("link_errors"), static_cast<qulonglong>(linkErrorCount(link)));
            setRunStatistic(QStringLiteral("messages_lost"), static_cast<qulonglong>(link.lostFrames));
            if (clock.estimate.has_value()) {
                setRunStatistic(QStringLiteral("clock_jitter_us"), clock.estimate->jitterUs);
                if (clock.estimate->driftPpm.has_value())
                    setRunStatistic(QStringLiteral("clock_drift_ppm"), *clock.estimate->driftPpm);
            }
            if (clock.bestRttUs.has_value())
                setRunStatistic(QStringLiteral("clock_best_rtt_us"), static_cast<qlonglong>(*clock.bestRttUs));
            setRunStatistic(QStringLiteral("clock_pings_accepted"), static_cast<qulonglong>(clock.accepted));
            setRunStatistic(QStringLiteral("clock_pings_rejected"), static_cast<qulonglong>(clock.rejected));

            // keep an error message on display, otherwise sum the run up
            if (state() != ModuleState::ERROR && worker->started) {
                QString summary = QStringLiteral("Stopped: %1 events").arg(worker->eventCount);
                if (worker->adcMask != 0)
                    summary += QStringLiteral(", %1 analog blocks").arg(worker->blockCount);
                const bool problems = link.lostDigitalEvents > 0 || worker->inputPauses > 0 || link.droppedAdcBlocks > 0
                                      || worker->commandFailures > 0 || linkErrorCount(link) > 0 || link.lostFrames > 0;
                if (problems)
                    summary += QStringLiteral(" (with problems, see the log)");
                setStatusMessage(summary);
            } else if (state() != ModuleState::ERROR) {
                setStatusMessage(QStringLiteral("Stopped before the run started"));
            }
        }

        m_dlg->setRunning(false);
        AbstractModule::stop();
    }

    void serializeSettings(const QString &, QVariantHash &settings, QByteArray &) override
    {
        settings = m_dlg->serialize();
    }

    bool loadSettings(const QString &, const QVariantHash &settings, const QByteArray &) override
    {
        m_dlg->deserialize(settings);
        return true;
    }
};

QString WeftIOModuleInfo::id() const
{
    return QStringLiteral("weft-io");
}

QString WeftIOModuleInfo::name() const
{
    return QStringLiteral("Weft IO");
}

QString WeftIOModuleInfo::description() const
{
    return QStringLiteral(
        "Low-latency digital and analog I/O with on-device timestamping, using a Raspberry Pi Pico running the Weft "
        "firmware.");
}

ModuleCategories WeftIOModuleInfo::categories() const
{
    return ModuleCategory::DEVICES;
}

AbstractModule *WeftIOModuleInfo::createModule(QObject *parent)
{
    return new WeftIOModule(this, parent);
}

#include "weftiomodule.moc"
