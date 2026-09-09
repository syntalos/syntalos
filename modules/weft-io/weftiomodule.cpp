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

#include <QThread>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include "weft_adc.h"
#include "weftclocksync.h"
#include "weftdevice.h"
#include "weftsettingsdialog.h"

SYNTALOS_MODULE(WeftIOModule)

using namespace Syntalos;

namespace
{

/// ping spacing while the clock synchronizer is calibrating
constexpr int CALIBRATION_PING_INTERVAL_MS = 2;
/// give up on the fast calibration burst after this long
constexpr int64_t CALIBRATION_MAX_US = 4 * 1000 * 1000;
/// default pulse length if a LineCommand does not specify one
constexpr int64_t DEFAULT_PULSE_US = 50 * 1000;
constexpr int64_t MAX_PULSE_US = 60ll * 1000 * 1000;
/// LineCommands processed per notification before yielding to the device
constexpr int MAX_COMMANDS_PER_WAKE = 64;

/// microseconds since the (arbitrary) epoch of the master clock
inline int64_t absUsNow()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(symaster_clock::now().time_since_epoch()).count();
}

inline int64_t absUs(const symaster_timepoint &tp)
{
    return std::chrono::duration_cast<std::chrono::microseconds>(tp.time_since_epoch()).count();
}

struct PendingRequest {
    uint8_t type{0};
    uint16_t lineId{0};
    bool valid{false};
};

struct AnalogEventState {
    int gpio{0};
    int column{0};
    double periodUs{0};
    double nextDevUs{0};
    bool started{false};
};

} // namespace

class WeftIOModule : public AbstractModule
{
    Q_OBJECT

private:
    WeftSettingsDialog *m_dlg;

    std::shared_ptr<StreamInputPort<LineCommand>> m_ctlIn;
    std::shared_ptr<StreamSubscription<LineCommand>> m_ctlSub;
    std::shared_ptr<DataStream<LineReading>> m_evOut;
    std::shared_ptr<DataStream<SignalBlockU16>> m_anOut;

    std::unique_ptr<SecondaryClockSynchronizer> m_clockSync;
    WeftClockSync m_pingFilter; // host times: absolute master-clock microseconds
    int64_t m_startAbsUs{0};
    bool m_started{false};

    WeftRunConfig m_cfg;
    int m_wakeFd{-1};
    std::atomic_bool m_stopped{true};

    // per-run state, only touched by the acquisition thread
    WeftDevice m_dev;
    std::array<PendingRequest, 256> m_pending{};
    uint16_t m_adcMask{0};
    int m_adcNchan{0};
    uint32_t m_adcPeriodNs{0};
    std::vector<AnalogEventState> m_analogEvents;
    uint64_t m_eventCount{0};
    uint64_t m_blockCount{0};
    uint64_t m_lostEvents{0};
    uint64_t m_droppedBlocks{0};
    bool m_warnedAdcMask{false};

public:
    explicit WeftIOModule(QObject *parent = nullptr)
        : AbstractModule(parent)
    {
        m_ctlIn = registerInputPort<LineCommand>(QStringLiteral("weft-ctl"), QStringLiteral("Line Control"));
        m_evOut = registerOutputPort<LineReading>(QStringLiteral("weft-events"), QStringLiteral("Line Readings"));
        m_anOut = registerOutputPort<SignalBlockU16>(QStringLiteral("weft-analog"), QStringLiteral("Analog Signals"));

        m_dlg = new WeftSettingsDialog;
        addSettingsWindow(m_dlg);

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

    void usbHotplugEvent(UsbHotplugEventKind) override
    {
        if (!m_running)
            m_dlg->scanDevices();
    }

    bool prepare(const RunInfo &) override
    {
        m_cfg = m_dlg->config();
        m_dlg->setRunning(true);
        m_eventCount = m_blockCount = m_lostEvents = m_droppedBlocks = 0;
        m_warnedAdcMask = false;
        m_started = false;
        m_pending.fill(PendingRequest{});
        m_pingFilter.reset();

        if (m_cfg.deviceSerial.isEmpty() && m_cfg.devicePath.isEmpty()) {
            raiseError(QStringLiteral("No Weft board selected. Connect a board and choose it in the module settings."));
            return false;
        }

        // analog channel configuration
        m_adcMask = 0;
        m_adcNchan = 0;
        m_analogEvents.clear();
        MetaArray signalNames;
        std::vector<const WeftPinConfig *> analogPins;
        for (const auto &pc : m_cfg.pins) {
            if (pc.mode != WEFT_PIN_AIN)
                continue;
            const int channel = pc.gpio - m_cfg.adcBasePin;
            if (channel < 0 || channel >= 16) {
                raiseError(QStringLiteral("GPIO %1 has no ADC channel.").arg(pc.gpio));
                return false;
            }
            analogPins.push_back(&pc);
        }
        std::sort(analogPins.begin(), analogPins.end(), [](const WeftPinConfig *a, const WeftPinConfig *b) {
            return a->gpio < b->gpio;
        });
        for (const auto *pc : analogPins) {
            m_adcMask |= static_cast<uint16_t>(1u << (pc->gpio - m_cfg.adcBasePin));
            signalNames.push_back(
                pc->label.isEmpty() ? QStringLiteral("GPIO%1").arg(pc->gpio).toStdString() : pc->label.toStdString());
            if (pc->eventsHz > 0) {
                AnalogEventState st;
                st.gpio = pc->gpio;
                st.column = m_adcNchan;
                st.periodUs = 1e6 / pc->eventsHz;
                m_analogEvents.push_back(st);
            }
            m_adcNchan++;
        }

        if (m_adcNchan > 0) {
            const double periodNs = 1e9 / m_cfg.adcRateHz;
            const auto timing = weft_adc_timing_for(
                static_cast<uint32_t>(std::lround(periodNs)),
                static_cast<unsigned>(m_adcNchan));
            if (!timing.valid) {
                raiseError(QStringLiteral(
                               "The analog sampling rate of %1 Hz is too high for %2 channel(s); the ADC "
                               "converts at most 500 kS/s in total.")
                               .arg(m_cfg.adcRateHz)
                               .arg(m_adcNchan));
                return false;
            }
            m_adcPeriodNs = timing.period_ns;
            m_anOut->setDormant(false);
            m_anOut->setMetadataValue("signal_names", signalNames);
            m_anOut->setMetadataValue("time_unit", "microseconds");
            m_anOut->setMetadataValue("data_unit", "adc-counts");
            m_anOut->setMetadataValue("sample_rate", 1e9 / static_cast<double>(m_adcPeriodNs));
            m_anOut->setSuggestedDataName(QStringLiteral("%1/analog").arg(datasetNameSuggestion()));
        } else {
            m_adcPeriodNs = 0;
            m_anOut->setDormant(true);
        }
        m_evOut->setMetadataValue("time_unit", "microseconds");
        m_evOut->setSuggestedDataName(QStringLiteral("%1/events").arg(datasetNameSuggestion()));

        // streams only carry data once started
        m_evOut->start();
        if (m_adcNchan > 0)
            m_anOut->start();

        m_ctlSub = m_ctlIn->hasSubscription() ? m_ctlIn->subscription() : nullptr;

        // clock synchronizer: fed with ping/pong midpoints, drift-corrected timestamps out
        m_clockSync = initClockSynchronizer();
        m_clockSync->setCalibrationPointsCount(46);
        m_clockSync->setTolerance(microseconds_t(150));
        m_clockSync->setStrategies(TimeSyncStrategy::SHIFT_TIMESTAMPS_FWD | TimeSyncStrategy::SHIFT_TIMESTAMPS_BWD);
        if (!m_clockSync->start()) {
            raiseError(QStringLiteral("Unable to set up the clock synchronizer."));
            return false;
        }

        return true;
    }

    void runThread(OptionalWaitCondition *waitCondition) override
    {
        const weft_msg_reset resetMsg{WEFT_RESET_MAGIC};
        m_stopped = false;
        struct StoppedGuard {
            std::atomic_bool &flag;
            WeftDevice &dev;
            ~StoppedGuard()
            {
                dev.close();
                flag = true;
            }
        } guard{m_stopped, m_dev};

        QString error;
        if (!setupDevice(&error)) {
            raiseError(error);
            return;
        }

        // estimate the clock offset before the run starts, so the very first events
        // can be converted while the synchronizer is still calibrating
        preliminaryPingBurst();

        int ctlFd = -1;
        if (m_ctlSub)
            ctlFd = m_ctlSub->enableNotify();

        const int pingFd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        if (pingFd < 0) {
            raiseError(QStringLiteral("Unable to create timer: %1").arg(QString::fromLocal8Bit(strerror(errno))));
            return;
        }
        struct FdGuard {
            int fd;
            ~FdGuard()
            {
                close(fd);
            }
        } pingGuard{pingFd};

        // wait for all modules to be ready; the master clock starts right before we are released
        waitCondition->wait(this);
        m_startAbsUs = absUs(m_syTimer->startTime());
        m_started = true;

        // start streaming
        const weft_msg_stream streamMask{
            static_cast<uint8_t>(WEFT_STREAM_DIGITAL | (m_adcNchan > 0 ? WEFT_STREAM_ADC : 0))};
        if (!m_dev.requestAck(WEFT_MSG_STREAM_START, &streamMask, sizeof(streamMask), 1000, &error)) {
            raiseError(QStringLiteral("Unable to start data streams: %1").arg(error));
            return;
        }

        // fast pings until the synchronizer is calibrated, then the configured interval
        armTimer(pingFd, CALIBRATION_PING_INTERVAL_MS);
        bool calibrating = true;
        const int64_t calibrationStartUs = absUsNow();

        std::vector<WeftFrame> frames;
        frames.reserve(64);
        int64_t lastStatusUs = 0;

        while (m_running) {
            struct pollfd fds[4];
            int nfds = 0;
            const int ttyIdx = nfds;
            fds[nfds++] = {m_dev.fd(), static_cast<short>(POLLIN | (m_dev.txPending() ? POLLOUT : 0)), 0};
            const int wakeIdx = nfds;
            fds[nfds++] = {m_wakeFd, POLLIN, 0};
            const int pingIdx = nfds;
            fds[nfds++] = {pingFd, POLLIN, 0};
            int ctlIdx = -1;
            if (ctlFd >= 0) {
                ctlIdx = nfds;
                fds[nfds++] = {ctlFd, POLLIN, 0};
            }

            const int r = poll(fds, nfds, 250);
            const int64_t nowAbs = absUsNow();
            if (r < 0) {
                if (errno == EINTR)
                    continue;
                raiseError(QStringLiteral("poll() failed: %1").arg(QString::fromLocal8Bit(strerror(errno))));
                break;
            }

            if (fds[ttyIdx].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                raiseError(QStringLiteral("The Weft board was disconnected."));
                break;
            }
            if (fds[ttyIdx].revents & POLLIN) {
                frames.clear();
                if (!m_dev.pump(frames, &error)) {
                    raiseError(QStringLiteral("Communication with the Weft board failed: %1").arg(error));
                    break;
                }
                for (const auto &f : frames)
                    handleFrame(f, nowAbs);
            }
            if (fds[ttyIdx].revents & POLLOUT) {
                if (!m_dev.flushTx(&error) && !error.isEmpty()) {
                    raiseError(QStringLiteral("Communication with the Weft board failed: %1").arg(error));
                    break;
                }
            }

            if (fds[wakeIdx].revents & POLLIN) {
                uint64_t v;
                while (read(m_wakeFd, &v, sizeof(v)) > 0) {
                }
            }

            if (fds[pingIdx].revents & POLLIN) {
                uint64_t expirations;
                while (read(pingFd, &expirations, sizeof(expirations)) > 0) {
                }
                sendPing();
                if (calibrating && (m_clockSync->isCalibrated() || nowAbs - calibrationStartUs > CALIBRATION_MAX_US)) {
                    calibrating = false;
                    armTimer(pingFd, m_cfg.pingIntervalMs);
                    if (m_clockSync->isCalibrated()) {
                        LOG_INFO(
                            m_log,
                            "Clock synchronizer calibrated after {} ms (offset to master: {} µs, best RTT: {} µs)",
                            (nowAbs - calibrationStartUs) / 1000,
                            m_clockSync->expectedOffsetToMaster().count(),
                            m_pingFilter.minRttUs());
                    } else {
                        LOG_WARNING(
                            m_log,
                            "Clock synchronizer did not calibrate within the expected time (accepted {} of {} pings); "
                            "continuing at the regular interval",
                            m_pingFilter.acceptedCount(),
                            m_pingFilter.acceptedCount() + m_pingFilter.rejectedCount());
                    }
                }
            }

            if (ctlIdx >= 0 && (fds[ctlIdx].revents & POLLIN)) {
                m_ctlSub->acknowledgeNotify();
                for (int i = 0; i < MAX_COMMANDS_PER_WAKE; i++) {
                    const auto maybeCmd = m_ctlSub->peekNext();
                    if (!maybeCmd.has_value())
                        break;
                    processLineCommand(maybeCmd.value());
                }
                m_ctlSub->rearmNotifyIfPending();
            }

            if (nowAbs - lastStatusUs > 2 * 1000 * 1000) {
                lastStatusUs = nowAbs;
                updateStatus();
            }
        }

        if (m_ctlSub)
            m_ctlSub->disableNotify();

        // best effort: quiet the board (closing the port resets it anyway via DTR)
        if (m_dev.isOpen()) {
            const weft_msg_stream all{WEFT_STREAM_ALL};
            m_dev.requestAck(WEFT_MSG_STREAM_STOP, &all, sizeof(all), 200, &error);
            m_dev.requestAck(WEFT_MSG_RESET, &resetMsg, sizeof(resetMsg), 200, &error);
        }
    }

    void stop() override
    {
        m_running = false;
        if (m_wakeFd >= 0) {
            const uint64_t one = 1;
            if (write(m_wakeFd, &one, sizeof(one)) < 0) {
                // nothing sensible to do; the poll timeout will pick up m_running
            }
        }
        while (!m_stopped)
            appProcessEvents();

        safeStopSynchronizer(m_clockSync);
        m_dlg->setRunning(false);
        statusMessage(QStringLiteral("Stopped."));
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

private:
    /**
     * Open the device, identify it and apply the pin configuration.
     */
    bool setupDevice(QString *error)
    {
        const weft_msg_reset resetMsg{WEFT_RESET_MAGIC};
        const auto path = WeftDevice::findDevicePath(m_cfg.deviceSerial, m_cfg.devicePath);
        if (path.isEmpty()) {
            *error = QStringLiteral("The Weft board \"%1\" is not connected.")
                         .arg(m_cfg.deviceSerial.isEmpty() ? m_cfg.devicePath : m_cfg.deviceSerial);
            return false;
        }

        // a freshly plugged-in board may be probed by ModemManager for a moment
        // (m_running is only set once the run starts, so it must not gate this pre-start setup)
        bool opened = false;
        for (int attempt = 0; attempt < 10; attempt++) {
            if (m_dev.open(path, error)) {
                opened = true;
                break;
            }
            QThread::msleep(200);
        }
        if (!opened)
            return false;

        // the board may still hold state from a previous session; reset first (with retries,
        // in case stale bytes have to be flushed out of the link)
        bool resetOk = false;
        for (int attempt = 0; attempt < 4 && !resetOk; attempt++)
            resetOk = m_dev.requestAck(WEFT_MSG_RESET, &resetMsg, sizeof(resetMsg), 300, error);
        if (!resetOk) {
            *error = QStringLiteral("The board at %1 does not answer: %2. Is the Weft firmware installed?")
                         .arg(path, *error);
            return false;
        }

        const auto identReply = m_dev.request(WEFT_MSG_IDENT_REQ, nullptr, 0, {WEFT_MSG_IDENT_REPLY}, 1000, error);
        weft_msg_ident_reply ident;
        if (!identReply.has_value() || !identReply->as(ident)) {
            *error = QStringLiteral("The board did not identify itself: %1").arg(*error);
            return false;
        }
        if (ident.proto_major != WEFT_PROTO_VERSION_MAJOR) {
            *error = QStringLiteral(
                         "The board speaks Weft protocol version %1, but this module needs version %2. "
                         "Please update the firmware or Syntalos.")
                         .arg(ident.proto_major)
                         .arg(WEFT_PROTO_VERSION_MAJOR);
            return false;
        }
        const char *chipName = ident.chip == WEFT_CHIP_RP2040    ? "RP2040"
                               : ident.chip == WEFT_CHIP_RP2350A ? "RP2350A"
                               : ident.chip == WEFT_CHIP_RP2350B ? "RP2350B"
                                                                 : "unknown chip";
        LOG_INFO(
            m_log,
            "Connected to Weft board at {} ({}, firmware {}.{}.{}, {} GPIOs)",
            path.toStdString(),
            chipName,
            ident.fw_major,
            ident.fw_minor,
            ident.fw_patch,
            ident.gpio_count);
        statusMessage(QStringLiteral("Connected (%1, firmware %2.%3.%4)")
                          .arg(chipName)
                          .arg(ident.fw_major)
                          .arg(ident.fw_minor)
                          .arg(ident.fw_patch));

        // configure pins
        for (const auto &pc : m_cfg.pins) {
            if (pc.mode == WEFT_PIN_UNUSED || pc.mode == WEFT_PIN_AIN)
                continue;
            weft_msg_set_pin_mode m{};
            m.pin = static_cast<uint8_t>(pc.gpio);
            m.mode = static_cast<uint8_t>(pc.mode);
            if (isInputMode(pc.mode)) {
                m.flags = edgeFlags(pc.edges);
                if (m_cfg.reportInitialState)
                    m.flags |= WEFT_PINF_REPORT_INITIAL;
                m.param = pc.debounceUs;
            } else if (pc.mode == WEFT_PIN_PWM) {
                m.param = m_cfg.pwmFreqHz;
            }
            if (!m_dev.requestAck(WEFT_MSG_SET_PIN_MODE, &m, sizeof(m), 500, error)) {
                *error = QStringLiteral("Unable to configure GPIO %1: %2").arg(pc.gpio).arg(*error);
                return false;
            }
        }

        // configure analog acquisition
        if (m_adcNchan > 0) {
            weft_msg_set_adc a{};
            a.channel_mask = m_adcMask;
            a.block_samples = 0; // let the firmware pick ~10 ms blocks
            a.period_ns = static_cast<uint32_t>(std::lround(1e9 / m_cfg.adcRateHz));
            if (!m_dev.requestAck(WEFT_MSG_SET_ADC, &a, sizeof(a), 500, error)) {
                *error = QStringLiteral("Unable to configure analog inputs: %1").arg(*error);
                return false;
            }
        }

        return true;
    }

    static bool isInputMode(int mode)
    {
        return mode == WEFT_PIN_DIN || mode == WEFT_PIN_DIN_PULLUP || mode == WEFT_PIN_DIN_PULLDOWN;
    }

    static uint8_t edgeFlags(WeftEdgeReport edges)
    {
        switch (edges) {
        case WeftEdgeReport::RISING:
            return WEFT_PINF_REPORT_RISING;
        case WeftEdgeReport::FALLING:
            return WEFT_PINF_REPORT_FALLING;
        default:
            return WEFT_PINF_REPORT_RISING | WEFT_PINF_REPORT_FALLING;
        }
    }

    static void armTimer(int fd, int intervalMs)
    {
        struct itimerspec its{};
        its.it_interval.tv_sec = intervalMs / 1000;
        its.it_interval.tv_nsec = static_cast<long>(intervalMs % 1000) * 1000000L;
        its.it_value = its.it_interval;
        timerfd_settime(fd, 0, &its, nullptr);
    }

    /**
     * A short burst of ping/pong exchanges before the run starts, to seed the offset estimate.
     */
    void preliminaryPingBurst()
    {
        QString error;
        for (int i = 0; i < 48; i++) {
            const int64_t t1 = absUsNow();
            weft_msg_ping ping{static_cast<uint64_t>(t1)};
            const auto reply = m_dev.request(WEFT_MSG_PING, &ping, sizeof(ping), {WEFT_MSG_PONG}, 100, &error);
            const int64_t t4 = absUsNow();
            weft_msg_pong pong;
            if (!reply.has_value() || !reply->as(pong))
                continue;
            m_pingFilter.addExchange(t1, t4, static_cast<int64_t>(pong.t_rx_us), static_cast<int64_t>(pong.t_tx_us));
            QThread::usleep(1500);
        }
        if (m_pingFilter.hasEstimate())
            LOG_DEBUG(
                m_log,
                "Preliminary clock offset: {} µs (best RTT {} µs)",
                m_pingFilter.offsetUs(),
                m_pingFilter.minRttUs());
        else
            LOG_WARNING(m_log, "Unable to estimate the clock offset to the board before the run started");
    }

    void sendPing()
    {
        const int64_t t1 = absUsNow();
        weft_msg_ping ping{static_cast<uint64_t>(t1)};
        QString error;
        if (!m_dev.send(WEFT_MSG_PING, m_dev.nextSeq(), &ping, sizeof(ping), &error) && !error.isEmpty())
            LOG_WARNING(m_log, "Unable to send ping: {}", error.toStdString());
    }

    /**
     * Convert a device timestamp (µs since board boot) to master time.
     */
    microseconds_t toMaster(uint64_t tDevUs) const
    {
        const int64_t tDev = static_cast<int64_t>(tDevUs);
        int64_t result;
        if (m_clockSync->isCalibrated())
            result = tDev - m_clockSync->expectedOffsetToMaster().count()
                     - m_clockSync->clockCorrectionOffset().count();
        else
            result = tDev - m_pingFilter.offsetUs() - m_startAbsUs;
        return microseconds_t(result < 0 ? 0 : result);
    }

    void handleFrame(const WeftFrame &f, int64_t t4Abs)
    {
        switch (f.type) {
        case WEFT_MSG_PONG: {
            weft_msg_pong pong;
            if (!f.as(pong))
                return;
            const auto sample = m_pingFilter.addExchange(
                static_cast<int64_t>(pong.t1_host_us),
                t4Abs,
                static_cast<int64_t>(pong.t_rx_us),
                static_cast<int64_t>(pong.t_tx_us));
            if (sample.has_value() && m_started) {
                microseconds_t master(sample->hostMidUs - m_startAbsUs);
                if (master.count() >= 0)
                    m_clockSync->processTimestamp(master, microseconds_t(sample->devMidUs));
            }
            return;
        }

        case WEFT_MSG_DIGITAL_EVENT: {
            weft_msg_digital_event ev;
            if (!f.as(ev))
                return;
            LineReading r;
            r.lineId = ev.pin;
            r.value = ev.level;
            r.time = toMaster(ev.t_us);
            m_evOut->push(r);
            m_eventCount++;
            return;
        }

        case WEFT_MSG_ADC_BLOCK:
            handleAdcBlock(f);
            return;

        case WEFT_MSG_ADC_ONCE: {
            weft_msg_adc_once a;
            if (!f.as(a))
                return;
            LineReading r;
            r.lineId = static_cast<uint16_t>(m_cfg.adcBasePin + a.channel);
            r.value = a.value;
            r.time = toMaster(a.t_us);
            m_evOut->push(r);
            return;
        }

        case WEFT_MSG_ACK: {
            m_pending[f.seq].valid = false;
            return;
        }

        case WEFT_MSG_NACK: {
            weft_msg_nack nack;
            if (!f.as(nack))
                return;
            const auto &req = m_pending[f.seq];
            if (req.valid && req.type == nack.req_type) {
                LOG_WARNING(
                    m_log,
                    "Board rejected {} for line {}: {}",
                    WeftDevice::typeName(nack.req_type).toStdString(),
                    req.lineId,
                    WeftDevice::errorName(nack.error).toStdString());
            } else {
                LOG_WARNING(
                    m_log,
                    "Board rejected {}: {}",
                    WeftDevice::typeName(nack.req_type).toStdString(),
                    WeftDevice::errorName(nack.error).toStdString());
            }
            m_pending[f.seq].valid = false;
            return;
        }

        case WEFT_MSG_EVENT_OVERFLOW: {
            weft_msg_event_overflow ov;
            if (f.as(ov)) {
                m_lostEvents += ov.lost_count;
                LOG_WARNING(
                    m_log,
                    "The board lost {} digital events (input edge rate too high)",
                    static_cast<unsigned>(ov.lost_count));
            }
            return;
        }

        case WEFT_MSG_LOG: {
            if (f.payload.size() < sizeof(weft_msg_log_hdr))
                return;
            const std::string text(
                reinterpret_cast<const char *>(f.payload.data() + sizeof(weft_msg_log_hdr)),
                f.payload.size() - sizeof(weft_msg_log_hdr));
            if (f.payload[0] >= WEFT_LOG_WARNING)
                LOG_WARNING(m_log, "Board: {}", text);
            else
                LOG_INFO(m_log, "Board: {}", text);
            return;
        }

        default:
            LOG_DEBUG(m_log, "Ignoring unexpected message {} from board", WeftDevice::typeName(f.type).toStdString());
            return;
        }
    }

    void handleAdcBlock(const WeftFrame &f)
    {
        weft_msg_adc_block_hdr hdr;
        if (!f.as(hdr))
            return;
        const size_t expectedSize = sizeof(hdr) + static_cast<size_t>(hdr.sample_count) * sizeof(uint16_t);
        if (f.payload.size() < expectedSize || hdr.sample_count == 0)
            return;
        const int nchan = __builtin_popcount(hdr.channel_mask);
        if (nchan == 0 || hdr.sample_count % nchan != 0)
            return;
        if (hdr.channel_mask != m_adcMask || nchan != m_adcNchan) {
            if (!m_warnedAdcMask) {
                m_warnedAdcMask = true;
                LOG_WARNING(
                    m_log,
                    "Received analog data for unexpected channel set 0x{:x}",
                    static_cast<unsigned>(hdr.channel_mask));
            }
            return;
        }
        const size_t rows = hdr.sample_count / nchan;
        const uint16_t *samples = reinterpret_cast<const uint16_t *>(f.payload.data() + sizeof(hdr));
        const double periodUs = hdr.period_ns / 1000.0;

        SignalBlockU16 block(static_cast<uint>(rows), static_cast<uint>(nchan));
        for (size_t r = 0; r < rows; r++) {
            const uint64_t tDev = hdr.t_first_us + static_cast<uint64_t>(std::llround(r * periodUs));
            const auto tMaster = toMaster(tDev);
            block.timestamps(static_cast<Eigen::Index>(r)) = static_cast<uint64_t>(tMaster.count());
            for (int c = 0; c < nchan; c++) {
                uint16_t v;
                memcpy(&v, &samples[r * nchan + c], sizeof(v));
                block.data(static_cast<Eigen::Index>(r), c) = v;
            }

            // decimated analog readings as events
            for (auto &st : m_analogEvents) {
                const double tDevD = static_cast<double>(tDev);
                if (st.started && tDevD < st.nextDevUs)
                    continue;
                LineReading lr;
                lr.lineId = static_cast<uint16_t>(st.gpio);
                lr.value = block.data(static_cast<Eigen::Index>(r), st.column);
                lr.time = tMaster;
                m_evOut->push(lr);
                if (!st.started) {
                    st.started = true;
                    st.nextDevUs = tDevD + st.periodUs;
                } else {
                    while (st.nextDevUs <= tDevD)
                        st.nextDevUs += st.periodUs;
                }
            }
        }
        m_anOut->push(std::move(block));
        m_blockCount++;

        if (hdr.dropped_blocks > 0) {
            m_droppedBlocks += hdr.dropped_blocks;
            LOG_WARNING(
                m_log,
                "The board dropped {} analog data block(s); the host did not keep up",
                static_cast<unsigned>(hdr.dropped_blocks));
        }
    }

    void trackRequest(uint8_t seq, uint8_t type, uint16_t lineId)
    {
        m_pending[seq] = PendingRequest{type, lineId, true};
    }

    void sendCommand(uint8_t type, const void *payload, uint16_t len, uint16_t lineId)
    {
        const uint8_t seq = m_dev.nextSeq();
        trackRequest(seq, type, lineId);
        QString error;
        if (!m_dev.send(type, seq, payload, len, &error) && !error.isEmpty())
            LOG_WARNING(
                m_log,
                "Unable to send {} for line {}: {}",
                WeftDevice::typeName(type).toStdString(),
                lineId,
                error.toStdString());
    }

    uint32_t debounceForPin(int gpio) const
    {
        for (const auto &pc : m_cfg.pins) {
            if (pc.gpio == gpio)
                return pc.debounceUs;
        }
        return 0;
    }

    void processLineCommand(const LineCommand &cmd)
    {
        const uint8_t pin = static_cast<uint8_t>(cmd.lineId);

        switch (cmd.kind) {
        case LineCommandKind::SET_MODE: {
            weft_msg_set_pin_mode m{};
            m.pin = pin;
            if (cmd.flags.hasFlag(LineModeFlag::IS_OUTPUT)) {
                if (cmd.flags.hasFlag(LineModeFlag::ANALOG)) {
                    m.mode = WEFT_PIN_PWM;
                    m.param = m_cfg.pwmFreqHz;
                } else {
                    m.mode = WEFT_PIN_DOUT;
                }
            } else if (cmd.flags.hasFlag(LineModeFlag::IS_INPUT)) {
                if (cmd.flags.hasFlag(LineModeFlag::ANALOG)) {
                    LOG_WARNING(
                        m_log,
                        "Analog input on GPIO {} requested at runtime; analog inputs must be configured in the module "
                        "settings before the run starts",
                        pin);
                    return;
                }
                if (cmd.flags.hasFlag(LineModeFlag::PULL_UP))
                    m.mode = WEFT_PIN_DIN_PULLUP;
                else if (cmd.flags.hasFlag(LineModeFlag::PULL_DOWN))
                    m.mode = WEFT_PIN_DIN_PULLDOWN;
                else
                    m.mode = WEFT_PIN_DIN;
                m.flags = WEFT_PINF_REPORT_RISING | WEFT_PINF_REPORT_FALLING;
                if (m_cfg.reportInitialState)
                    m.flags |= WEFT_PINF_REPORT_INITIAL;
                m.param = debounceForPin(pin);
            } else {
                LOG_WARNING(m_log, "SET_MODE for GPIO {} specifies neither input nor output; ignored", pin);
                return;
            }
            sendCommand(WEFT_MSG_SET_PIN_MODE, &m, sizeof(m), cmd.lineId);
            return;
        }

        case LineCommandKind::WRITE_DIGITAL: {
            weft_msg_write_digital m{};
            m.pin = pin;
            m.level = cmd.value ? 1 : 0;
            sendCommand(WEFT_MSG_WRITE_DIGITAL, &m, sizeof(m), cmd.lineId);
            return;
        }

        case LineCommandKind::WRITE_ANALOG: {
            weft_msg_write_pwm m{};
            m.pin = pin;
            m.duty = static_cast<uint16_t>(std::min<uint32_t>(cmd.value, 65535));
            m.freq_hz = 0;
            sendCommand(WEFT_MSG_WRITE_PWM, &m, sizeof(m), cmd.lineId);
            return;
        }

        case LineCommandKind::WRITE_DIGITAL_PULSE: {
            weft_msg_pulse_digital m{};
            m.pin = pin;
            m.level = cmd.value ? 1 : 0;
            m.duration_us = static_cast<uint32_t>(pulseDuration(cmd));
            sendCommand(WEFT_MSG_PULSE_DIGITAL, &m, sizeof(m), cmd.lineId);
            return;
        }

        case LineCommandKind::WRITE_ANALOG_PULSE: {
            weft_msg_pulse_pwm m{};
            m.pin = pin;
            m.duty = static_cast<uint16_t>(std::min<uint32_t>(cmd.value, 65535));
            m.duration_us = static_cast<uint32_t>(pulseDuration(cmd));
            sendCommand(WEFT_MSG_PULSE_PWM, &m, sizeof(m), cmd.lineId);
            return;
        }

        case LineCommandKind::CUSTOM: {
            const std::string what(cmd.extra.begin(), cmd.extra.end());
            if (what == "read-analog") {
                const int channel = static_cast<int>(cmd.lineId) - m_cfg.adcBasePin;
                if (channel < 0 || channel > 15) {
                    LOG_WARNING(m_log, "GPIO {} has no ADC channel; cannot read analog value", cmd.lineId);
                    return;
                }
                const weft_msg_read_analog_once m{static_cast<uint8_t>(channel)};
                sendCommand(WEFT_MSG_READ_ANALOG_ONCE, &m, sizeof(m), cmd.lineId);
            } else if (what == "read-digital") {
                const weft_msg_read_digital_once m{pin};
                sendCommand(WEFT_MSG_READ_DIGITAL_ONCE, &m, sizeof(m), cmd.lineId);
            } else {
                LOG_WARNING(m_log, "Unknown custom line command \"{}\" ignored", what);
            }
            return;
        }

        default:
            LOG_WARNING(m_log, "Unsupported line command kind {} ignored", static_cast<int>(cmd.kind));
            return;
        }
    }

    static int64_t pulseDuration(const LineCommand &cmd)
    {
        int64_t us = cmd.duration.count();
        if (us <= 0)
            us = DEFAULT_PULSE_US;
        if (us > MAX_PULSE_US)
            us = MAX_PULSE_US;
        return us;
    }

    void updateStatus()
    {
        QString sync;
        if (m_clockSync->isCalibrated())
            sync = QStringLiteral("synced, RTT %1 µs").arg(m_pingFilter.minRttUs());
        else
            sync = QStringLiteral("calibrating clock");
        QString msg = QStringLiteral("%1 events").arg(m_eventCount);
        if (m_adcNchan > 0)
            msg += QStringLiteral(", %1 analog blocks").arg(m_blockCount);
        if (m_lostEvents > 0)
            msg += QStringLiteral(", %1 events lost").arg(m_lostEvents);
        if (m_droppedBlocks > 0)
            msg += QStringLiteral(", %1 blocks dropped").arg(m_droppedBlocks);
        statusMessage(QStringLiteral("%1 (%2)").arg(msg, sync));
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
    return new WeftIOModule(parent);
}

#include "weftiomodule.moc"
