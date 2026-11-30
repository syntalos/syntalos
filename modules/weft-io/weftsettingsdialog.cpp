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

#include "weftsettingsdialog.h"
#include "ui_weftsettingsdialog.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QHeaderView>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QSerialPortInfo>
#include <QSpinBox>
#include <QTableWidget>
#include <QUrl>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <expected>
#include <limits>

namespace Syntalos
{

namespace
{

/// columns of the pin table, in the order of weftsettingsdialog.ui
enum PinColumn {
    COL_PIN = 0,
    COL_MODE,
    COL_DEBOUNCE,
    COL_EDGES,
    COL_READINGS_HZ,
    COL_LABEL,
};

/// slowest analog rate: the per-channel period must fit into 32 bit of nanoseconds
constexpr double MIN_ADC_RATE_HZ = 0.25;

constexpr std::array ALL_PIN_MODES = {
    weft::PinMode::Unused,
    weft::PinMode::DigitalIn,
    weft::PinMode::DigitalInPullUp,
    weft::PinMode::DigitalInPullDown,
    weft::PinMode::DigitalOut,
    weft::PinMode::AnalogIn,
    weft::PinMode::Pwm,
};

QString modeLabel(weft::PinMode mode)
{
    switch (mode) {
    case weft::PinMode::DigitalIn:
        return QStringLiteral("Digital In");
    case weft::PinMode::DigitalInPullUp:
        return QStringLiteral("Digital In (pull-up)");
    case weft::PinMode::DigitalInPullDown:
        return QStringLiteral("Digital In (pull-down)");
    case weft::PinMode::DigitalOut:
        return QStringLiteral("Digital Out");
    case weft::PinMode::AnalogIn:
        return QStringLiteral("Analog In");
    case weft::PinMode::Pwm:
        return QStringLiteral("PWM Out");
    default:
        return QStringLiteral("Unused");
    }
}

/// item data of the device list entries
enum DeviceRole {
    SERIAL_ROLE = Qt::UserRole,
    PATH_ROLE,
    CONNECTED_ROLE,
};

/**
 * Index of the board with @p serial in @p devices, or -1. A path can belong to another board
 * later, so @p path only counts for settings without a serial number.
 */
int findDevice(const std::vector<WeftPortInfo> &devices, const QString &serial, const QString &path)
{
    for (size_t i = 0; i < devices.size(); i++) {
        const bool match = serial.isEmpty() ? !path.isEmpty() && devices[i].path == path
                                            : devices[i].serial.compare(serial, Qt::CaseInsensitive) == 0;
        if (match)
            return static_cast<int>(i);
    }
    return -1;
}

/// ask the board at @p path who it is, which does not change anything on it
std::expected<weft::BoardInfo, QString> queryBoard(const QString &path)
{
    weft::SerialPort port;
    if (auto r = port.open(path.toStdString()); !r)
        return std::unexpected(QString::fromStdString(r.error().message));

    weft::SessionHandler handler;
    weft::Board board(port, handler);
    const auto info = board.identify();
    if (!info)
        return std::unexpected(QString::fromStdString(info.error().message));
    return *info;
}

/// the layout of a Raspberry Pi Pico, assumed until a board was identified
weft::BoardInfo defaultBoard()
{
    weft::BoardInfo info;
    info.chip = weft::Chip::RP2040;
    info.boardName = "pico";
    info.sysClockHz = 125000000;
    info.gpioCount = 30;
    info.reservedPinMask = (1ull << 23) | (1ull << 24) | (1ull << 29);
    info.ledPin = 25;
    info.adcBasePin = 26;
    info.adcChannelCount = 5;
    info.adcExtChannelMask = 0x7;
    info.adcMaxRate = 350000;
    info.pwmMinFreqHz = 8;
    info.pwmMaxFreqHz = 62500000;
    return info;
}

QString describeBoard(const weft::BoardInfo &info)
{
    return QStringLiteral("Firmware %1 (protocol %2.%3) on %4, %5 analog inputs, %6 MHz, ID %7")
        .arg(QString::fromStdString(info.firmwareVersion()))
        .arg(info.protoMajor)
        .arg(info.protoMinor)
        .arg(weftBoardSummary(info))
        .arg(std::popcount(info.adcExtChannelMask))
        .arg(info.sysClockHz / 1000000)
        .arg(QString::fromStdString(info.serialNumber()));
}

} // namespace

QString weftBoardSummary(const weft::BoardInfo &info)
{
    return QStringLiteral("%1 board \"%2\" with %3 GPIOs")
        .arg(QString::fromLatin1(weft::toString(info.chip)), QString::fromStdString(info.boardName))
        .arg(info.gpioCount);
}

bool weftSameLayout(const weft::BoardInfo &a, const weft::BoardInfo &b)
{
    // a configuration made for one of the boards uses the pins and ADC channels the other one has,
    // and no modes the other one's LED pin does not support
    return a.gpioCount == b.gpioCount && a.reservedPinMask == b.reservedPinMask && a.adcBasePin == b.adcBasePin
           && a.adcExtChannelMask == b.adcExtChannelMask && a.ledPin == b.ledPin;
}

std::vector<WeftPortInfo> availableWeftDevices()
{
    std::vector<WeftPortInfo> result;
    for (const auto &port : QSerialPortInfo::availablePorts()) {
        // the Pico SDK's USB IDs are shared the with other Pico projects, so the product string decides
        const auto match = weft::matchPort(
            port.description().toStdString(),
            port.hasVendorIdentifier() ? port.vendorIdentifier() : 0,
            port.hasProductIdentifier() ? port.productIdentifier() : 0);
        if (match != weft::PortMatch::Product)
            continue;
        result.push_back(WeftPortInfo{port.systemLocation(), port.serialNumber()});
    }
    return result;
}

QString findWeftDevicePath(const QString &serial, const QString &fallbackPath)
{
    const auto devices = availableWeftDevices();
    const int idx = findDevice(devices, serial, fallbackPath);
    return idx >= 0 ? devices[idx].path : QString();
}

const WeftPinConfig *WeftRunConfig::pin(int gpio) const
{
    for (const auto &pc : pins) {
        if (pc.gpio == gpio)
            return &pc;
    }
    return nullptr;
}

uint16_t WeftRunConfig::adcChannelMask() const
{
    uint16_t mask = 0;
    for (const auto &pc : pins) {
        if (pc.mode != weft::PinMode::AnalogIn)
            continue;
        if (const auto channel = board.adcChannelOfPin(pc.gpio))
            mask |= static_cast<uint16_t>(1u << *channel);
    }
    return mask;
}

bool WeftRunConfig::hasAnalogReadings() const
{
    return std::ranges::any_of(pins, [](const WeftPinConfig &pc) {
        return pc.mode == weft::PinMode::AnalogIn && pc.readingsHz > 0;
    });
}

weft::CmdSetPinMode WeftRunConfig::pinModeRequest(const WeftPinConfig &pc) const
{
    weft::CmdSetPinMode m{.pin = static_cast<uint8_t>(pc.gpio), .mode = pc.mode};
    if (weft::isDigitalInput(pc.mode)) {
        m.edges = pc.edges;
        m.reportInitial = reportInitialState;
        m.debounceUs = pc.debounceUs;
    } else if (pc.mode == weft::PinMode::Pwm) {
        m.pwmFreqHz = pwmFreqHz;
    }
    return m;
}

weft::BoardConfig WeftRunConfig::boardConfig() const
{
    weft::BoardConfig config;
    for (const auto &pc : pins)
        config.pins.push_back(pinModeRequest(pc));

    const uint16_t mask = adcChannelMask();
    if (mask == 0)
        return config;
    weft::CmdSetAdc adc{.channelMask = mask, .periodNs = static_cast<uint32_t>(std::lround(1e9 / adcRateHz))};
    if (adcBlockMs > 0) {
        // the block length is given in samples over all channels
        const int nchan = std::popcount(mask);
        const double samples = adcBlockMs / 1000.0 * adcRateHz * nchan;
        adc.blockSamples = static_cast<uint16_t>(std::clamp<double>(std::lround(samples), nchan, 65535));
    }
    config.adc = adc;
    return config;
}

WeftSettingsDialog::WeftSettingsDialog(QWidget *parent)
    : QDialog(parent),
      ui(new Ui::WeftSettingsDialog),
      m_board(defaultBoard())
{
    ui->setupUi(this);
    ui->layoutWarnLabel->setVisible(false);
    auto docsBtn = ui->buttonBox->addButton(QStringLiteral("Documentation"), QDialogButtonBox::HelpRole);

    connect(ui->refreshButton, &QPushButton::clicked, this, &WeftSettingsDialog::scanDevices);
    connect(ui->identifyButton, &QPushButton::clicked, this, [this] {
        identifyBoard(true);
    });
    connect(ui->deviceCombo, &QComboBox::currentIndexChanged, this, [this](int idx) {
        if (idx < 0 || m_updatingDevices)
            return;
        m_selectedSerial = ui->deviceCombo->itemData(idx, SERIAL_ROLE).toString();
        m_selectedPath = ui->deviceCombo->itemData(idx, PATH_ROLE).toString();
        updateDeviceInfo();
        identifyUnknownBoard();
    });
    connect(ui->adcRateSpin, &QDoubleSpinBox::valueChanged, this, &WeftSettingsDialog::updateAdcHint);
    connect(ui->adcBlockSpin, &QDoubleSpinBox::valueChanged, this, &WeftSettingsDialog::updateAdcHint);
    connect(docsBtn, &QPushButton::clicked, this, &WeftSettingsDialog::openDocumentation);
    connect(ui->buttonBox, &QDialogButtonBox::rejected, this, &QDialog::close);

    // the board's limits are set by updateBoardLimits()
    ui->adcRateSpin->setMinimum(MIN_ADC_RATE_HZ);
    rebuildPinTable();
    ui->adcRateSpin->setValue(1000);
    ui->pwmFreqSpin->setValue(weft::DEFAULT_PWM_FREQ_HZ);

    updateDeviceList();
}

WeftSettingsDialog::~WeftSettingsDialog()
{
    delete ui;
}

void WeftSettingsDialog::openDocumentation()
{
    QDesktopServices::openUrl(QUrl(QStringLiteral("https://syntalos.org/docs/modules/weft-io/")));
}

void WeftSettingsDialog::rebuildPinTable()
{
    const auto previous = pinConfigs(true);
    m_updatingTable = true;
    ui->pinTable->clearContents();
    ui->pinTable->setRowCount(static_cast<int>(m_board.gpioCount));

    for (int gpio = 0; gpio < static_cast<int>(m_board.gpioCount); gpio++) {
        const bool reserved = m_board.isReserved(gpio);
        const bool isLed = m_board.ledPin.has_value() && static_cast<int>(*m_board.ledPin) == gpio;
        const auto adcChannel = m_board.adcChannelOfPin(gpio);

        QString pinText = QString::number(gpio);
        if (isLed)
            pinText += QStringLiteral(" (LED)");
        else if (adcChannel.has_value())
            pinText += QStringLiteral(" (ADC %1)").arg(*adcChannel);
        auto pinItem = new QTableWidgetItem(pinText);
        pinItem->setFlags(Qt::ItemIsEnabled);
        if (isLed)
            pinItem->setToolTip(QStringLiteral("Drives the on-board LED, can only be an output"));
        ui->pinTable->setItem(gpio, COL_PIN, pinItem);

        auto modeCombo = new QComboBox;
        if (reserved) {
            modeCombo->addItem(QStringLiteral("Reserved"), static_cast<int>(weft::PinMode::Unused));
            modeCombo->setEnabled(false);
            modeCombo->setToolTip(QStringLiteral("Used by the board itself"));
        } else {
            for (const auto mode : ALL_PIN_MODES) {
                if (m_board.supportsMode(gpio, mode))
                    modeCombo->addItem(modeLabel(mode), static_cast<int>(mode));
            }
        }
        ui->pinTable->setCellWidget(gpio, COL_MODE, modeCombo);
        connect(modeCombo, &QComboBox::currentIndexChanged, this, [this, gpio](int) {
            if (m_updatingTable)
                return;
            updateRowState(gpio);
            updateAdcHint();
            notifyPinsChanged();
        });

        auto debounceSpin = new QSpinBox;
        debounceSpin->setRange(0, 10000000);
        debounceSpin->setSingleStep(100);
        debounceSpin->setSpecialValueText(QStringLiteral("off"));
        debounceSpin->setToolTip(QStringLiteral("Ignore further edges for this long after a reported edge"));
        ui->pinTable->setCellWidget(gpio, COL_DEBOUNCE, debounceSpin);

        auto edgesCombo = new QComboBox;
        edgesCombo->addItem(QStringLiteral("Both edges"), static_cast<int>(weft::Edges::Both));
        edgesCombo->addItem(QStringLiteral("Rising"), static_cast<int>(weft::Edges::Rising));
        edgesCombo->addItem(QStringLiteral("Falling"), static_cast<int>(weft::Edges::Falling));
        edgesCombo->setToolTip(QStringLiteral(
            "Edges to report. With only one direction, the readings of the line all have the same "
            "level, so modules that look for level changes see none."));
        ui->pinTable->setCellWidget(gpio, COL_EDGES, edgesCombo);

        auto readingsSpin = new QDoubleSpinBox;
        readingsSpin->setRange(0, 1000);
        readingsSpin->setDecimals(1);
        readingsSpin->setSpecialValueText(QStringLiteral("off"));
        readingsSpin->setToolTip(QStringLiteral(
            "Also emit single readings of this analog input at the given rate (at most the sampling "
            "rate) on the \"Analog Readings\" port"));
        ui->pinTable->setCellWidget(gpio, COL_READINGS_HZ, readingsSpin);
        connect(readingsSpin, &QDoubleSpinBox::valueChanged, this, [this](double) {
            if (!m_updatingTable)
                notifyPinsChanged();
        });

        auto labelItem = new QTableWidgetItem;
        labelItem->setFlags(reserved ? Qt::ItemIsEnabled : (Qt::ItemIsEnabled | Qt::ItemIsEditable));
        ui->pinTable->setItem(gpio, COL_LABEL, labelItem);
    }

    ui->pinTable->resizeColumnsToContents();
    ui->pinTable->horizontalHeader()->setSectionResizeMode(COL_LABEL, QHeaderView::Stretch);
    m_updatingTable = false;
    setPinConfigs(previous);
    for (int row = 0; row < ui->pinTable->rowCount(); row++)
        updateRowState(row);
    updateBoardLimits();
}

void WeftSettingsDialog::updateBoardLimits()
{
    // a limit of 0 means the board did not report one
    constexpr int NO_LIMIT = std::numeric_limits<int>::max();
    ui->adcRateSpin->setMaximum(m_board.adcMaxRate > 0 ? m_board.adcMaxRate : NO_LIMIT);
    const auto pwmRange = weft::pwmFrequencyRange(m_board);
    if (pwmRange.maxHz > 0)
        ui->pwmFreqSpin->setRange(
            static_cast<int>(pwmRange.minHz),
            static_cast<int>(std::min<uint32_t>(pwmRange.maxHz, NO_LIMIT)));
    else
        ui->pwmFreqSpin->setRange(1, NO_LIMIT);
    updateAdcHint();
}

std::optional<WeftSettingsDialog::PinRow> WeftSettingsDialog::pinRow(int row) const
{
    PinRow r{
        .mode = qobject_cast<QComboBox *>(ui->pinTable->cellWidget(row, COL_MODE)),
        .debounce = qobject_cast<QSpinBox *>(ui->pinTable->cellWidget(row, COL_DEBOUNCE)),
        .edges = qobject_cast<QComboBox *>(ui->pinTable->cellWidget(row, COL_EDGES)),
        .readings = qobject_cast<QDoubleSpinBox *>(ui->pinTable->cellWidget(row, COL_READINGS_HZ)),
        .label = ui->pinTable->item(row, COL_LABEL),
    };
    if (!r.mode || !r.debounce || !r.edges || !r.readings || !r.label)
        return std::nullopt;
    return r;
}

void WeftSettingsDialog::updateRowState(int row)
{
    const auto r = pinRow(row);
    if (!r)
        return;
    const auto mode = static_cast<weft::PinMode>(r->mode->currentData().toInt());
    r->debounce->setEnabled(weft::isDigitalInput(mode));
    r->edges->setEnabled(weft::isDigitalInput(mode));
    r->readings->setEnabled(mode == weft::PinMode::AnalogIn);
}

void WeftSettingsDialog::updateAdcHint()
{
    const auto adc = config().boardConfig().adc;
    if (!adc.has_value()) {
        ui->adcHintLabel->setText(QStringLiteral("No analog inputs configured."));
        return;
    }

    const uint16_t mask = adc->channelMask;
    const int nchan = std::popcount(mask);
    if (auto r = weft::validate(*adc, m_board); !r) {
        ui->adcHintLabel->setText(
            QStringLiteral("<b>Not possible:</b> %1.").arg(QString::fromStdString(r.error().message)));
        return;
    }
    QString hint = QStringLiteral("%1 channel(s), sampled at %2 Hz each.")
                       .arg(nchan)
                       .arg(ui->adcRateSpin->value(), 0, 'f', 2);
    if (m_board.adcMaxRate > 0)
        hint += QStringLiteral(" At most %1 Hz are possible with %2 channel(s).")
                    .arg(weft::maxAdcRateHz(m_board, mask), 0, 'f', 0)
                    .arg(nchan);
    ui->adcHintLabel->setText(hint);
}

QList<WeftPinConfig> WeftSettingsDialog::pinConfigs(bool includeUnused) const
{
    QList<WeftPinConfig> result;
    for (int row = 0; row < ui->pinTable->rowCount(); row++) {
        const auto r = pinRow(row);
        if (!r)
            continue;
        WeftPinConfig pc;
        pc.gpio = row;
        pc.mode = static_cast<weft::PinMode>(r->mode->currentData().toInt());
        pc.debounceUs = static_cast<uint32_t>(r->debounce->value());
        pc.edges = static_cast<weft::Edges>(r->edges->currentData().toInt());
        pc.readingsHz = r->readings->value();
        pc.label = r->label->text().trimmed();
        // unused pins only matter for keeping their label
        if (pc.mode == weft::PinMode::Unused && (!includeUnused || pc.label.isEmpty()))
            continue;
        result.append(pc);
    }
    return result;
}

void WeftSettingsDialog::setPinConfigs(const QList<WeftPinConfig> &pins)
{
    m_updatingTable = true;
    for (const auto &pc : pins) {
        const auto r = pinRow(pc.gpio);
        if (!r)
            continue;
        const int modeIdx = r->mode->findData(static_cast<int>(pc.mode));
        r->mode->setCurrentIndex(modeIdx >= 0 ? modeIdx : 0);
        r->debounce->setValue(static_cast<int>(pc.debounceUs));
        const int edgeIdx = r->edges->findData(static_cast<int>(pc.edges));
        r->edges->setCurrentIndex(edgeIdx >= 0 ? edgeIdx : 0);
        r->readings->setValue(pc.readingsHz);
        if (r->label->flags().testFlag(Qt::ItemIsEditable))
            r->label->setText(pc.label);
    }
    m_updatingTable = false;
}

void WeftSettingsDialog::scanDevices()
{
    updateDeviceList();
    identifyUnknownBoard();
}

void WeftSettingsDialog::updateDeviceList()
{
    const auto devices = availableWeftDevices();

    m_updatingDevices = true;
    ui->deviceCombo->clear();
    for (const auto &dev : devices) {
        ui->deviceCombo->addItem(QStringLiteral("%1  (%2)").arg(dev.serial, dev.path));
        const int i = ui->deviceCombo->count() - 1;
        ui->deviceCombo->setItemData(i, dev.serial, SERIAL_ROLE);
        ui->deviceCombo->setItemData(i, dev.path, PATH_ROLE);
        ui->deviceCombo->setItemData(i, true, CONNECTED_ROLE);
    }

    // keep the chosen board selected, or choose the first one if there is no choice yet
    int idx = findDevice(devices, m_selectedSerial, m_selectedPath);
    if (idx < 0 && m_selectedSerial.isEmpty() && !devices.empty())
        idx = 0;
    if (idx >= 0) {
        ui->deviceCombo->setCurrentIndex(idx);
        m_selectedSerial = devices[idx].serial;
        m_selectedPath = devices[idx].path;
    } else if (!m_selectedSerial.isEmpty()) {
        // the chosen board is not connected: keep the setting, but show it
        ui->deviceCombo->insertItem(0, QStringLiteral("%1  (not connected)").arg(m_selectedSerial));
        ui->deviceCombo->setItemData(0, m_selectedSerial, SERIAL_ROLE);
        ui->deviceCombo->setItemData(0, m_selectedPath, PATH_ROLE);
        ui->deviceCombo->setItemData(0, false, CONNECTED_ROLE);
        ui->deviceCombo->setCurrentIndex(0);
    }
    m_updatingDevices = false;

    updateDeviceInfo();
}

void WeftSettingsDialog::updateDeviceInfo()
{
    const bool connected = ui->deviceCombo->currentData(CONNECTED_ROLE).toBool();
    if (m_selectedSerial.isEmpty() && !connected) {
        ui->deviceInfoLabel->setText(
            QStringLiteral("No Weft board found. Connect a Raspberry Pi Pico running the Weft firmware."));
    } else if (!m_layoutSerial.isEmpty() && m_selectedSerial.compare(m_layoutSerial, Qt::CaseInsensitive) == 0) {
        ui->deviceInfoLabel->setText(
            connected ? m_boardDescription : QStringLiteral("%1 (not connected)").arg(m_boardDescription));
    } else if (m_layoutSerial.isEmpty()) {
        ui->deviceInfoLabel->setText(QStringLiteral(
            "Board not identified yet; the pin table assumes a Raspberry Pi Pico. Click \"Identify\" "
            "with the board connected to set the table up for it."));
    } else {
        ui->deviceInfoLabel->setText(
            QStringLiteral(
                "The pin table was set up for board %1. Click \"Identify\" to set it up for the "
                "selected board.")
                .arg(m_layoutSerial));
    }
}

void WeftSettingsDialog::identifyUnknownBoard()
{
    if (!m_running && !m_selectedSerial.isEmpty() && m_selectedSerial.compare(m_layoutSerial, Qt::CaseInsensitive) != 0)
        identifyBoard(false);
}

void WeftSettingsDialog::identifyBoard(bool reportErrors)
{
    const auto path = findWeftDevicePath(m_selectedSerial, m_selectedPath);
    if (path.isEmpty()) {
        if (reportErrors)
            QMessageBox::warning(
                this,
                QStringLiteral("Weft IO"),
                QStringLiteral("The selected board is not connected."));
        return;
    }

    QApplication::setOverrideCursor(Qt::WaitCursor);
    const auto info = queryBoard(path);
    QApplication::restoreOverrideCursor();
    if (!info) {
        if (reportErrors)
            QMessageBox::warning(this, QStringLiteral("Weft IO"), info.error());
        else
            // e.g. the board is in use by another program right now
            ui->deviceInfoLabel->setText(QStringLiteral("Unable to identify the selected board: %1").arg(info.error()));
        return;
    }
    applyBoardInfo(*info);
}

void WeftSettingsDialog::applyBoardInfo(const weft::BoardInfo &info)
{
    const bool layoutChanged = !weftSameLayout(info, m_board);
    const auto previous = pinConfigs();

    m_board = info;
    m_layoutSerial = QString::fromStdString(info.serialNumber());
    m_boardDescription = describeBoard(info);
    if (!layoutChanged) {
        ui->layoutWarnLabel->setVisible(false);
        updateBoardLimits();
    } else {
        rebuildPinTable();
        notifyPinsChanged();

        // tell which pins the new layout could not keep
        QStringList dropped;
        const auto current = pinConfigs();
        for (const auto &pc : previous) {
            const bool kept = std::ranges::any_of(current, [&](const WeftPinConfig &c) {
                return c.gpio == pc.gpio && c.mode == pc.mode;
            });
            if (!kept)
                dropped.append(QStringLiteral("GPIO %1 (%2)").arg(pc.gpio).arg(modeLabel(pc.mode)));
        }
        ui->layoutWarnLabel->setVisible(!dropped.isEmpty());
        if (!dropped.isEmpty())
            ui->layoutWarnLabel->setText(
                QStringLiteral(
                    "<b>This board can not use some of the configured pins, they were reset to unused:</b> "
                    "%1")
                    .arg(dropped.join(QStringLiteral(", "))));
    }
    updateDeviceInfo();
}

void WeftSettingsDialog::applyRuntimePinMode(int gpio, weft::PinMode mode)
{
    const auto r = pinRow(gpio);
    if (!r)
        return;
    const int idx = r->mode->findData(static_cast<int>(mode));
    if (idx < 0)
        return;
    m_updatingTable = true;
    r->mode->setCurrentIndex(idx);
    m_updatingTable = false;
    updateRowState(gpio);
    updateAdcHint();
    notifyPinsChanged();
}

void WeftSettingsDialog::notifyPinsChanged()
{
    // the ports of a run must stay as they are, setRunning() notifies once it has ended
    if (!m_running)
        Q_EMIT pinsChanged();
}

void WeftSettingsDialog::setRunning(bool running)
{
    m_running = running;
    if (!running)
        Q_EMIT pinsChanged();
    ui->deviceCombo->setEnabled(!running);
    ui->refreshButton->setEnabled(!running);
    ui->identifyButton->setEnabled(!running);
    ui->pinTable->setEnabled(!running);
    ui->adcRateSpin->setEnabled(!running);
    ui->adcBlockSpin->setEnabled(!running);
    ui->pwmFreqSpin->setEnabled(!running);
    ui->pingIntervalSpin->setEnabled(!running);
    ui->reportInitialCheck->setEnabled(!running);
}

WeftRunConfig WeftSettingsDialog::config() const
{
    WeftRunConfig cfg;
    cfg.deviceSerial = m_selectedSerial;
    cfg.devicePath = m_selectedPath;
    cfg.pins = pinConfigs();
    cfg.board = m_board;
    cfg.adcRateHz = ui->adcRateSpin->value();
    cfg.adcBlockMs = ui->adcBlockSpin->value();
    cfg.pwmFreqHz = static_cast<uint32_t>(ui->pwmFreqSpin->value());
    cfg.pingIntervalMs = ui->pingIntervalSpin->value();
    cfg.reportInitialState = ui->reportInitialCheck->isChecked();
    return cfg;
}

QVariantHash WeftSettingsDialog::serialize() const
{
    QVariantHash settings;
    settings.insert(QStringLiteral("device_serial"), m_selectedSerial);
    settings.insert(QStringLiteral("device_path"), m_selectedPath);
    settings.insert(QStringLiteral("adc_rate_hz"), ui->adcRateSpin->value());
    settings.insert(QStringLiteral("adc_block_ms"), ui->adcBlockSpin->value());
    settings.insert(QStringLiteral("pwm_freq_hz"), ui->pwmFreqSpin->value());
    settings.insert(QStringLiteral("ping_interval_ms"), ui->pingIntervalSpin->value());
    settings.insert(QStringLiteral("report_initial_state"), ui->reportInitialCheck->isChecked());

    // the board layout the pins were configured for
    settings.insert(QStringLiteral("layout_serial"), m_layoutSerial);
    settings.insert(QStringLiteral("board_description"), m_boardDescription);
    settings.insert(QStringLiteral("chip"), static_cast<int>(m_board.chip));
    settings.insert(QStringLiteral("board_name"), QString::fromStdString(m_board.boardName));
    settings.insert(QStringLiteral("sys_clock_hz"), static_cast<qulonglong>(m_board.sysClockHz));
    settings.insert(QStringLiteral("gpio_count"), m_board.gpioCount);
    settings.insert(QStringLiteral("reserved_pin_mask"), static_cast<qulonglong>(m_board.reservedPinMask));
    settings.insert(QStringLiteral("adc_base_pin"), m_board.adcBasePin);
    settings.insert(QStringLiteral("adc_channel_count"), m_board.adcChannelCount);
    settings.insert(QStringLiteral("adc_channel_mask"), m_board.adcExtChannelMask);
    settings.insert(QStringLiteral("led_pin"), m_board.ledPin.has_value() ? static_cast<int>(*m_board.ledPin) : -1);
    settings.insert(QStringLiteral("adc_max_rate"), m_board.adcMaxRate);
    settings.insert(QStringLiteral("pwm_min_freq_hz"), m_board.pwmMinFreqHz);
    settings.insert(QStringLiteral("pwm_max_freq_hz"), m_board.pwmMaxFreqHz);

    QVariantList pins;
    for (const auto &pc : pinConfigs(true)) {
        QVariantHash p;
        p.insert(QStringLiteral("gpio"), pc.gpio);
        p.insert(QStringLiteral("mode"), static_cast<int>(pc.mode));
        p.insert(QStringLiteral("debounce_us"), static_cast<uint>(pc.debounceUs));
        p.insert(QStringLiteral("edges"), static_cast<int>(pc.edges));
        p.insert(QStringLiteral("readings_hz"), pc.readingsHz);
        p.insert(QStringLiteral("label"), pc.label);
        pins.append(p);
    }
    settings.insert(QStringLiteral("pins"), pins);
    return settings;
}

void WeftSettingsDialog::deserialize(const QVariantHash &settings)
{
    m_selectedSerial = settings.value(QStringLiteral("device_serial")).toString();
    m_selectedPath = settings.value(QStringLiteral("device_path")).toString();
    ui->adcBlockSpin->setValue(settings.value(QStringLiteral("adc_block_ms"), 0.0).toDouble());
    ui->pingIntervalSpin->setValue(settings.value(QStringLiteral("ping_interval_ms"), 100).toInt());
    ui->reportInitialCheck->setChecked(settings.value(QStringLiteral("report_initial_state"), true).toBool());

    auto info = defaultBoard();
    m_layoutSerial = settings.value(QStringLiteral("layout_serial")).toString();
    m_boardDescription = settings.value(QStringLiteral("board_description")).toString();
    const int chip = settings.value(QStringLiteral("chip"), static_cast<int>(info.chip)).toInt();
    info.chip = chip >= 0 && chip <= static_cast<int>(weft::Chip::RP2350B) ? static_cast<weft::Chip>(chip)
                                                                           : weft::Chip::Unknown;
    info.boardName = settings.value(QStringLiteral("board_name"), QString::fromStdString(info.boardName))
                         .toString()
                         .toStdString();
    info.sysClockHz = settings.value(QStringLiteral("sys_clock_hz"), info.sysClockHz).toUInt();
    info.gpioCount = settings.value(QStringLiteral("gpio_count"), info.gpioCount).toUInt();
    info.reservedPinMask = settings
                               .value(
                                   QStringLiteral("reserved_pin_mask"),
                                   static_cast<qulonglong>(info.reservedPinMask))
                               .toULongLong();
    info.adcBasePin = settings.value(QStringLiteral("adc_base_pin"), info.adcBasePin).toUInt();
    info.adcChannelCount = settings.value(QStringLiteral("adc_channel_count"), info.adcChannelCount).toUInt();
    info.adcExtChannelMask = static_cast<uint16_t>(
        settings.value(QStringLiteral("adc_channel_mask"), info.adcExtChannelMask).toUInt());
    const int ledPin = settings.value(QStringLiteral("led_pin"), info.ledPin ? static_cast<int>(*info.ledPin) : -1)
                           .toInt();
    info.ledPin = ledPin >= 0 ? std::optional<unsigned>(ledPin) : std::nullopt;
    info.adcMaxRate = settings.value(QStringLiteral("adc_max_rate"), info.adcMaxRate).toUInt();
    info.pwmMinFreqHz = settings.value(QStringLiteral("pwm_min_freq_hz"), info.pwmMinFreqHz).toUInt();
    info.pwmMaxFreqHz = settings.value(QStringLiteral("pwm_max_freq_hz"), info.pwmMaxFreqHz).toUInt();
    // the worker tracks at most 64 pins
    if (info.gpioCount < 1 || info.gpioCount > 64)
        info.gpioCount = 30;
    m_board = info;
    ui->layoutWarnLabel->setVisible(false);
    // the table only keeps what the settings have
    ui->pinTable->setRowCount(0);
    rebuildPinTable();

    // after the table: the ranges depend on the board
    ui->adcRateSpin->setValue(settings.value(QStringLiteral("adc_rate_hz"), 1000.0).toDouble());
    ui->pwmFreqSpin->setValue(settings.value(QStringLiteral("pwm_freq_hz"), weft::DEFAULT_PWM_FREQ_HZ).toInt());

    QList<WeftPinConfig> pins;
    for (const auto &v : settings.value(QStringLiteral("pins")).toList()) {
        const auto p = v.toHash();
        const int mode = p.value(QStringLiteral("mode")).toInt();
        WeftPinConfig pc;
        pc.gpio = p.value(QStringLiteral("gpio")).toInt();
        pc.mode = mode >= 0 && mode <= static_cast<int>(weft::PinMode::Pwm) ? static_cast<weft::PinMode>(mode)
                                                                            : weft::PinMode::Unused;
        pc.debounceUs = p.value(QStringLiteral("debounce_us")).toUInt();
        const int edges = p.value(QStringLiteral("edges"), static_cast<int>(weft::Edges::Both)).toInt();
        pc.edges = edges >= 1 && edges <= static_cast<int>(weft::Edges::Both) ? static_cast<weft::Edges>(edges)
                                                                              : weft::Edges::Both;
        pc.readingsHz = p.value(QStringLiteral("readings_hz")).toDouble();
        pc.label = p.value(QStringLiteral("label")).toString();
        pins.append(pc);
    }
    setPinConfigs(pins);
    for (int row = 0; row < ui->pinTable->rowCount(); row++)
        updateRowState(row);
    updateAdcHint();
    notifyPinsChanged();

    updateDeviceList();
}

} // namespace Syntalos
