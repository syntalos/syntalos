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

#include <QCheckBox>
#include <QComboBox>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHeaderView>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QSpinBox>
#include <QTableWidget>
#include <QUrl>
#include <QVBoxLayout>

#include "weft_adc.h"
#include "weftdevice.h"

namespace Syntalos
{

enum PinColumn {
    COL_PIN = 0,
    COL_MODE,
    COL_DEBOUNCE,
    COL_EDGES,
    COL_EVENTS_HZ,
    COL_LABEL,
    COL_COUNT
};

static const char *modeLabel(int mode)
{
    switch (mode) {
    case WEFT_PIN_DIN:
        return "Digital In";
    case WEFT_PIN_DIN_PULLUP:
        return "Digital In (pull-up)";
    case WEFT_PIN_DIN_PULLDOWN:
        return "Digital In (pull-down)";
    case WEFT_PIN_DOUT:
        return "Digital Out";
    case WEFT_PIN_AIN:
        return "Analog In";
    case WEFT_PIN_PWM:
        return "PWM Out";
    default:
        return "Unused";
    }
}

WeftSettingsDialog::WeftSettingsDialog(QWidget *parent)
    : QDialog(parent)
{
    setWindowTitle(QStringLiteral("Weft IO Settings"));
    setWindowIcon(QIcon(":/icons/generic-config"));
    buildUi();
    rebuildPinTable();
    scanDevices();
}

WeftSettingsDialog::~WeftSettingsDialog() = default;

void WeftSettingsDialog::buildUi()
{
    auto mainLayout = new QVBoxLayout(this);

    // device selection
    auto deviceGroup = new QGroupBox(QStringLiteral("Device"), this);
    auto deviceLayout = new QVBoxLayout(deviceGroup);
    auto deviceRow = new QHBoxLayout;
    m_deviceCombo = new QComboBox(deviceGroup);
    m_deviceCombo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    m_refreshBtn = new QPushButton(QIcon::fromTheme(QStringLiteral("view-refresh")), QString(), deviceGroup);
    m_refreshBtn->setToolTip(QStringLiteral("Rescan for Weft boards"));
    m_identifyBtn = new QPushButton(QStringLiteral("Identify"), deviceGroup);
    m_identifyBtn->setToolTip(QStringLiteral("Query the selected board for its firmware version and capabilities"));
    deviceRow->addWidget(m_deviceCombo);
    deviceRow->addWidget(m_refreshBtn);
    deviceRow->addWidget(m_identifyBtn);
    deviceLayout->addLayout(deviceRow);
    m_deviceInfoLabel = new QLabel(deviceGroup);
    m_deviceInfoLabel->setWordWrap(true);
    m_deviceInfoLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    deviceLayout->addWidget(m_deviceInfoLabel);
    mainLayout->addWidget(deviceGroup);

    connect(m_refreshBtn, &QPushButton::clicked, this, &WeftSettingsDialog::scanDevices);
    connect(m_identifyBtn, &QPushButton::clicked, this, &WeftSettingsDialog::identifyDevice);
    connect(m_deviceCombo, &QComboBox::currentIndexChanged, this, [this](int idx) {
        if (idx < 0 || m_updatingTable)
            return;
        m_selectedSerial = m_deviceCombo->itemData(idx).toString();
        m_selectedPath = m_deviceCombo->itemData(idx, Qt::UserRole + 1).toString();
    });

    // pin table
    auto pinGroup = new QGroupBox(QStringLiteral("Pins"), this);
    auto pinLayout = new QVBoxLayout(pinGroup);
    m_pinTable = new QTableWidget(pinGroup);
    m_pinTable->setColumnCount(COL_COUNT);
    m_pinTable->setHorizontalHeaderLabels(
        {QStringLiteral("GPIO"),
         QStringLiteral("Mode"),
         QStringLiteral("Debounce (µs)"),
         QStringLiteral("Report"),
         QStringLiteral("Events (Hz)"),
         QStringLiteral("Label")});
    m_pinTable->horizontalHeader()->setSectionResizeMode(COL_MODE, QHeaderView::ResizeToContents);
    m_pinTable->horizontalHeader()->setSectionResizeMode(COL_LABEL, QHeaderView::Stretch);
    m_pinTable->verticalHeader()->setVisible(false);
    m_pinTable->setSelectionMode(QAbstractItemView::NoSelection);
    m_pinTable->setMinimumHeight(320);
    pinLayout->addWidget(m_pinTable);
    auto pinHint = new QLabel(
        QStringLiteral(
            "Digital edges and analog readings are timestamped on the board. \"Events (Hz)\" lets an "
            "analog input additionally emit decimated readings on the events port."),
        pinGroup);
    pinHint->setWordWrap(true);
    pinLayout->addWidget(pinHint);
    mainLayout->addWidget(pinGroup, 1);

    // global settings
    auto globalGroup = new QGroupBox(QStringLiteral("Acquisition"), this);
    auto form = new QFormLayout(globalGroup);
    m_adcRateSpin = new QDoubleSpinBox(globalGroup);
    m_adcRateSpin->setRange(0.1, 250000);
    m_adcRateSpin->setDecimals(1);
    m_adcRateSpin->setValue(1000);
    m_adcRateSpin->setSuffix(QStringLiteral(" Hz"));
    form->addRow(QStringLiteral("Analog sampling rate (per channel):"), m_adcRateSpin);
    m_adcHintLabel = new QLabel(globalGroup);
    m_adcHintLabel->setWordWrap(true);
    form->addRow(QString(), m_adcHintLabel);

    m_pwmFreqSpin = new QSpinBox(globalGroup);
    m_pwmFreqSpin->setRange(8, 1000000);
    m_pwmFreqSpin->setValue(1000);
    m_pwmFreqSpin->setSuffix(QStringLiteral(" Hz"));
    form->addRow(QStringLiteral("PWM frequency:"), m_pwmFreqSpin);

    m_pingIntervalSpin = new QSpinBox(globalGroup);
    m_pingIntervalSpin->setRange(20, 5000);
    m_pingIntervalSpin->setValue(100);
    m_pingIntervalSpin->setSuffix(QStringLiteral(" ms"));
    m_pingIntervalSpin->setToolTip(QStringLiteral("How often the clock offset between board and computer is measured"));
    form->addRow(QStringLiteral("Clock sync interval:"), m_pingIntervalSpin);

    m_reportInitialCheck = new QCheckBox(
        QStringLiteral("Report the initial level of digital inputs at run start"),
        globalGroup);
    m_reportInitialCheck->setChecked(true);
    form->addRow(QString(), m_reportInitialCheck);
    mainLayout->addWidget(globalGroup);

    connect(m_adcRateSpin, &QDoubleSpinBox::valueChanged, this, [this](double) {
        // refresh the hint about the effective rate
        for (int row = 0; row < m_pinTable->rowCount(); row++)
            updateRowState(row);
    });

    // buttons
    auto buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
    auto docsBtn = buttons->addButton(QStringLiteral("Documentation"), QDialogButtonBox::HelpRole);
    connect(docsBtn, &QPushButton::clicked, this, &WeftSettingsDialog::openDocumentation);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::close);
    mainLayout->addWidget(buttons);

    resize(720, 760);
}

void WeftSettingsDialog::openDocumentation()
{
    QDesktopServices::openUrl(QUrl(QStringLiteral("https://syntalos.org/docs/modules/weft-io/")));
}

bool WeftSettingsDialog::pinIsReserved(int gpio) const
{
    return (m_board.reservedPinMask & (1ull << gpio)) != 0;
}

bool WeftSettingsDialog::pinIsAdc(int gpio) const
{
    return gpio >= m_board.adcBasePin && gpio < m_board.adcBasePin + m_board.adcChannelCount;
}

void WeftSettingsDialog::rebuildPinTable()
{
    const auto previous = pinConfigs();
    m_updatingTable = true;
    m_pinTable->clearContents();
    m_pinTable->setRowCount(m_board.gpioCount);

    for (int gpio = 0; gpio < m_board.gpioCount; gpio++) {
        const bool reserved = pinIsReserved(gpio);
        const bool isLed = gpio == m_board.ledPin;

        auto pinItem = new QTableWidgetItem(QString::number(gpio));
        pinItem->setFlags(Qt::ItemIsEnabled);
        if (isLed)
            pinItem->setToolTip(QStringLiteral("On-board LED (output only)"));
        if (pinIsAdc(gpio))
            pinItem->setToolTip(QStringLiteral("ADC channel %1").arg(gpio - m_board.adcBasePin));
        m_pinTable->setItem(gpio, COL_PIN, pinItem);

        auto modeCombo = new QComboBox;
        modeCombo->addItem(modeLabel(WEFT_PIN_UNUSED), WEFT_PIN_UNUSED);
        if (reserved) {
            modeCombo->setEnabled(false);
            modeCombo->setToolTip(QStringLiteral("Reserved by the board"));
        } else {
            if (!isLed) {
                modeCombo->addItem(modeLabel(WEFT_PIN_DIN), WEFT_PIN_DIN);
                modeCombo->addItem(modeLabel(WEFT_PIN_DIN_PULLUP), WEFT_PIN_DIN_PULLUP);
                modeCombo->addItem(modeLabel(WEFT_PIN_DIN_PULLDOWN), WEFT_PIN_DIN_PULLDOWN);
            }
            modeCombo->addItem(modeLabel(WEFT_PIN_DOUT), WEFT_PIN_DOUT);
            if (pinIsAdc(gpio) && !isLed)
                modeCombo->addItem(modeLabel(WEFT_PIN_AIN), WEFT_PIN_AIN);
            modeCombo->addItem(modeLabel(WEFT_PIN_PWM), WEFT_PIN_PWM);
        }
        m_pinTable->setCellWidget(gpio, COL_MODE, modeCombo);
        connect(modeCombo, &QComboBox::currentIndexChanged, this, [this, gpio](int) {
            if (!m_updatingTable)
                updateRowState(gpio);
        });

        auto debounceSpin = new QSpinBox;
        debounceSpin->setRange(0, 10000000);
        debounceSpin->setSingleStep(100);
        debounceSpin->setSpecialValueText(QStringLiteral("off"));
        debounceSpin->setToolTip(QStringLiteral("Ignore further edges for this long after an accepted edge"));
        m_pinTable->setCellWidget(gpio, COL_DEBOUNCE, debounceSpin);

        auto edgesCombo = new QComboBox;
        edgesCombo->addItem(QStringLiteral("Both edges"), static_cast<int>(WeftEdgeReport::BOTH));
        edgesCombo->addItem(QStringLiteral("Rising"), static_cast<int>(WeftEdgeReport::RISING));
        edgesCombo->addItem(QStringLiteral("Falling"), static_cast<int>(WeftEdgeReport::FALLING));
        m_pinTable->setCellWidget(gpio, COL_EDGES, edgesCombo);

        auto eventsSpin = new QDoubleSpinBox;
        eventsSpin->setRange(0, 1000);
        eventsSpin->setDecimals(1);
        eventsSpin->setSpecialValueText(QStringLiteral("off"));
        eventsSpin->setToolTip(QStringLiteral("Also emit this analog input as events at the given rate"));
        m_pinTable->setCellWidget(gpio, COL_EVENTS_HZ, eventsSpin);

        auto labelItem = new QTableWidgetItem;
        labelItem->setFlags(reserved ? Qt::ItemIsEnabled : (Qt::ItemIsEnabled | Qt::ItemIsEditable));
        m_pinTable->setItem(gpio, COL_LABEL, labelItem);
    }

    m_pinTable->resizeColumnsToContents();
    m_pinTable->horizontalHeader()->setSectionResizeMode(COL_LABEL, QHeaderView::Stretch);
    m_updatingTable = false;
    setPinConfigs(previous);
    for (int row = 0; row < m_pinTable->rowCount(); row++)
        updateRowState(row);
}

void WeftSettingsDialog::updateRowState(int row)
{
    auto modeCombo = qobject_cast<QComboBox *>(m_pinTable->cellWidget(row, COL_MODE));
    auto debounceSpin = m_pinTable->cellWidget(row, COL_DEBOUNCE);
    auto edgesCombo = m_pinTable->cellWidget(row, COL_EDGES);
    auto eventsSpin = m_pinTable->cellWidget(row, COL_EVENTS_HZ);
    if (!modeCombo || !debounceSpin || !edgesCombo || !eventsSpin)
        return;
    const int mode = modeCombo->currentData().toInt();
    const bool isInput = mode == WEFT_PIN_DIN || mode == WEFT_PIN_DIN_PULLUP || mode == WEFT_PIN_DIN_PULLDOWN;
    debounceSpin->setEnabled(isInput);
    edgesCombo->setEnabled(isInput);
    eventsSpin->setEnabled(mode == WEFT_PIN_AIN);

    // ADC hint: effective rate and mode
    int nchan = 0;
    for (int r = 0; r < m_pinTable->rowCount(); r++) {
        auto mc = qobject_cast<QComboBox *>(m_pinTable->cellWidget(r, COL_MODE));
        if (mc && mc->currentData().toInt() == WEFT_PIN_AIN)
            nchan++;
    }
    if (nchan == 0) {
        m_adcHintLabel->setText(QStringLiteral("No analog inputs configured."));
        return;
    }
    const double periodNs = 1e9 / m_adcRateSpin->value();
    const auto timing = weft_adc_timing_for(static_cast<uint32_t>(periodNs + 0.5), static_cast<unsigned>(nchan));
    if (!timing.valid) {
        m_adcHintLabel->setText(
            QStringLiteral("<b>Rate too high</b> for %1 channel(s): the ADC converts at most 500 kS/s in total.")
                .arg(nchan));
        return;
    }
    const double actualHz = 1e9 / timing.period_ns;
    m_adcHintLabel->setText(QStringLiteral("%1 channel(s); effective rate %2 Hz per channel (%3).")
                                .arg(nchan)
                                .arg(actualHz, 0, 'f', 3)
                                .arg(timing.use_dma ? QStringLiteral("DMA") : QStringLiteral("timer paced")));
}

QList<WeftPinConfig> WeftSettingsDialog::pinConfigs() const
{
    QList<WeftPinConfig> result;
    for (int row = 0; row < m_pinTable->rowCount(); row++) {
        auto modeCombo = qobject_cast<QComboBox *>(m_pinTable->cellWidget(row, COL_MODE));
        auto debounceSpin = qobject_cast<QSpinBox *>(m_pinTable->cellWidget(row, COL_DEBOUNCE));
        auto edgesCombo = qobject_cast<QComboBox *>(m_pinTable->cellWidget(row, COL_EDGES));
        auto eventsSpin = qobject_cast<QDoubleSpinBox *>(m_pinTable->cellWidget(row, COL_EVENTS_HZ));
        auto labelItem = m_pinTable->item(row, COL_LABEL);
        if (!modeCombo || !debounceSpin || !edgesCombo || !eventsSpin)
            continue;
        const int mode = modeCombo->currentData().toInt();
        if (mode == WEFT_PIN_UNUSED)
            continue;
        WeftPinConfig pc;
        pc.gpio = row;
        pc.mode = mode;
        pc.debounceUs = static_cast<uint32_t>(debounceSpin->value());
        pc.edges = static_cast<WeftEdgeReport>(edgesCombo->currentData().toInt());
        pc.eventsHz = eventsSpin->value();
        pc.label = labelItem ? labelItem->text().trimmed() : QString();
        result.append(pc);
    }
    return result;
}

void WeftSettingsDialog::setPinConfigs(const QList<WeftPinConfig> &pins)
{
    m_updatingTable = true;
    for (const auto &pc : pins) {
        if (pc.gpio < 0 || pc.gpio >= m_pinTable->rowCount())
            continue;
        auto modeCombo = qobject_cast<QComboBox *>(m_pinTable->cellWidget(pc.gpio, COL_MODE));
        auto debounceSpin = qobject_cast<QSpinBox *>(m_pinTable->cellWidget(pc.gpio, COL_DEBOUNCE));
        auto edgesCombo = qobject_cast<QComboBox *>(m_pinTable->cellWidget(pc.gpio, COL_EDGES));
        auto eventsSpin = qobject_cast<QDoubleSpinBox *>(m_pinTable->cellWidget(pc.gpio, COL_EVENTS_HZ));
        auto labelItem = m_pinTable->item(pc.gpio, COL_LABEL);
        if (!modeCombo || !debounceSpin || !edgesCombo || !eventsSpin)
            continue;
        const int modeIdx = modeCombo->findData(pc.mode);
        modeCombo->setCurrentIndex(modeIdx >= 0 ? modeIdx : 0);
        debounceSpin->setValue(static_cast<int>(pc.debounceUs));
        const int edgeIdx = edgesCombo->findData(static_cast<int>(pc.edges));
        edgesCombo->setCurrentIndex(edgeIdx >= 0 ? edgeIdx : 0);
        eventsSpin->setValue(pc.eventsHz);
        if (labelItem)
            labelItem->setText(pc.label);
    }
    m_updatingTable = false;
}

void WeftSettingsDialog::scanDevices()
{
    m_updatingTable = true;
    m_deviceCombo->clear();
    for (const auto &dev : WeftDevice::availableDevices()) {
        m_deviceCombo->addItem(QStringLiteral("%1  (%2)").arg(dev.serial, dev.path), dev.serial);
        m_deviceCombo->setItemData(m_deviceCombo->count() - 1, dev.path, Qt::UserRole + 1);
    }
    m_updatingTable = false;

    // re-select the previously chosen board, by serial number first
    int idx = -1;
    for (int i = 0; i < m_deviceCombo->count(); i++) {
        if (!m_selectedSerial.isEmpty()
            && m_deviceCombo->itemData(i).toString().compare(m_selectedSerial, Qt::CaseInsensitive) == 0) {
            idx = i;
            break;
        }
    }
    if (idx < 0 && !m_selectedPath.isEmpty()) {
        for (int i = 0; i < m_deviceCombo->count(); i++) {
            if (m_deviceCombo->itemData(i, Qt::UserRole + 1).toString() == m_selectedPath) {
                idx = i;
                break;
            }
        }
    }
    if (idx >= 0) {
        m_deviceCombo->setCurrentIndex(idx);
    } else if (m_deviceCombo->count() > 0 && m_selectedSerial.isEmpty()) {
        m_deviceCombo->setCurrentIndex(0);
        m_selectedSerial = m_deviceCombo->currentData().toString();
        m_selectedPath = m_deviceCombo->currentData(Qt::UserRole + 1).toString();
    } else if (!m_selectedSerial.isEmpty()) {
        // remembered board is not connected: keep the setting, but show it
        m_updatingTable = true;
        m_deviceCombo->insertItem(0, QStringLiteral("%1  (not connected)").arg(m_selectedSerial), m_selectedSerial);
        m_deviceCombo->setItemData(0, m_selectedPath, Qt::UserRole + 1);
        m_deviceCombo->setCurrentIndex(0);
        m_updatingTable = false;
    }

    if (m_deviceCombo->count() == 0)
        m_deviceInfoLabel->setText(
            QStringLiteral("No Weft board found. Connect a Raspberry Pi Pico running the Weft firmware."));
}

void WeftSettingsDialog::identifyDevice()
{
    const auto path = WeftDevice::findDevicePath(m_selectedSerial, m_selectedPath);
    if (path.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("Weft IO"), QStringLiteral("The selected board is not connected."));
        return;
    }

    WeftDevice dev;
    QString error;
    if (!dev.open(path, &error)) {
        QMessageBox::warning(this, QStringLiteral("Weft IO"), error);
        return;
    }
    const auto reply = dev.request(WEFT_MSG_IDENT_REQ, nullptr, 0, {WEFT_MSG_IDENT_REPLY}, 1000, &error);
    weft_msg_ident_reply ident;
    if (!reply.has_value() || !reply->as(ident)) {
        QMessageBox::warning(
            this,
            QStringLiteral("Weft IO"),
            QStringLiteral("The board did not identify itself: %1").arg(error));
        return;
    }
    dev.close();

    QString chip;
    switch (ident.chip) {
    case WEFT_CHIP_RP2040:
        chip = QStringLiteral("RP2040");
        break;
    case WEFT_CHIP_RP2350A:
        chip = QStringLiteral("RP2350A");
        break;
    case WEFT_CHIP_RP2350B:
        chip = QStringLiteral("RP2350B");
        break;
    default:
        chip = QStringLiteral("unknown chip");
    }
    QString uid;
    for (const auto b : ident.unique_id)
        uid += QStringLiteral("%1").arg(b, 2, 16, QLatin1Char('0')).toUpper();
    const QString board = QString::fromLatin1(ident.board, strnlen(ident.board, sizeof(ident.board)));

    WeftBoardInfo info;
    info.gpioCount = ident.gpio_count;
    info.adcBasePin = ident.adc_base_pin;
    info.adcChannelCount = ident.adc_channel_count > 0 ? ident.adc_channel_count - 1 : 0;
    info.reservedPinMask = ident.reserved_pin_mask;
    info.ledPin = (ident.reserved_pin_mask & (1ull << 25)) ? -1 : 25;
    info.description = QStringLiteral(
                           "Firmware %1.%2.%3 (protocol %4.%5) on %6 board \"%7\", %8 GPIOs, %9 ADC channels, "
                           "%10 MHz, ID %11")
                           .arg(ident.fw_major)
                           .arg(ident.fw_minor)
                           .arg(ident.fw_patch)
                           .arg(ident.proto_major)
                           .arg(ident.proto_minor)
                           .arg(chip, board)
                           .arg(ident.gpio_count)
                           .arg(info.adcChannelCount)
                           .arg(ident.sys_clock_hz / 1000000)
                           .arg(uid);
    applyBoardInfo(info);
}

void WeftSettingsDialog::applyBoardInfo(const WeftBoardInfo &info)
{
    const bool layoutChanged = info.gpioCount != m_board.gpioCount || info.reservedPinMask != m_board.reservedPinMask
                               || info.adcBasePin != m_board.adcBasePin
                               || info.adcChannelCount != m_board.adcChannelCount || info.ledPin != m_board.ledPin;
    m_board = info;
    m_deviceInfoLabel->setText(info.description);
    if (layoutChanged)
        rebuildPinTable();
}

void WeftSettingsDialog::setRunning(bool running)
{
    m_deviceCombo->setEnabled(!running);
    m_refreshBtn->setEnabled(!running);
    m_identifyBtn->setEnabled(!running);
    m_pinTable->setEnabled(!running);
    m_adcRateSpin->setEnabled(!running);
    m_pwmFreqSpin->setEnabled(!running);
    m_pingIntervalSpin->setEnabled(!running);
    m_reportInitialCheck->setEnabled(!running);
}

WeftRunConfig WeftSettingsDialog::config() const
{
    WeftRunConfig cfg;
    cfg.deviceSerial = m_selectedSerial;
    cfg.devicePath = m_selectedPath;
    cfg.pins = pinConfigs();
    cfg.adcBasePin = m_board.adcBasePin;
    cfg.adcRateHz = m_adcRateSpin->value();
    cfg.pwmFreqHz = static_cast<uint32_t>(m_pwmFreqSpin->value());
    cfg.pingIntervalMs = m_pingIntervalSpin->value();
    cfg.reportInitialState = m_reportInitialCheck->isChecked();
    return cfg;
}

QVariantHash WeftSettingsDialog::serialize() const
{
    QVariantHash settings;
    settings.insert(QStringLiteral("device_serial"), m_selectedSerial);
    settings.insert(QStringLiteral("device_path"), m_selectedPath);
    settings.insert(QStringLiteral("adc_rate_hz"), m_adcRateSpin->value());
    settings.insert(QStringLiteral("pwm_freq_hz"), m_pwmFreqSpin->value());
    settings.insert(QStringLiteral("ping_interval_ms"), m_pingIntervalSpin->value());
    settings.insert(QStringLiteral("report_initial_state"), m_reportInitialCheck->isChecked());
    settings.insert(QStringLiteral("gpio_count"), m_board.gpioCount);
    settings.insert(QStringLiteral("reserved_pin_mask"), static_cast<qulonglong>(m_board.reservedPinMask));
    settings.insert(QStringLiteral("adc_base_pin"), m_board.adcBasePin);
    settings.insert(QStringLiteral("adc_channel_count"), m_board.adcChannelCount);
    settings.insert(QStringLiteral("led_pin"), m_board.ledPin);

    QVariantList pins;
    for (const auto &pc : pinConfigs()) {
        QVariantHash p;
        p.insert(QStringLiteral("gpio"), pc.gpio);
        p.insert(QStringLiteral("mode"), pc.mode);
        p.insert(QStringLiteral("debounce_us"), static_cast<uint>(pc.debounceUs));
        p.insert(QStringLiteral("edges"), static_cast<int>(pc.edges));
        p.insert(QStringLiteral("events_hz"), pc.eventsHz);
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
    m_adcRateSpin->setValue(settings.value(QStringLiteral("adc_rate_hz"), 1000.0).toDouble());
    m_pwmFreqSpin->setValue(settings.value(QStringLiteral("pwm_freq_hz"), 1000).toInt());
    m_pingIntervalSpin->setValue(settings.value(QStringLiteral("ping_interval_ms"), 100).toInt());
    m_reportInitialCheck->setChecked(settings.value(QStringLiteral("report_initial_state"), true).toBool());

    WeftBoardInfo info = m_board;
    info.gpioCount = settings.value(QStringLiteral("gpio_count"), info.gpioCount).toInt();
    info.reservedPinMask = settings
                               .value(
                                   QStringLiteral("reserved_pin_mask"),
                                   static_cast<qulonglong>(info.reservedPinMask))
                               .toULongLong();
    info.adcBasePin = settings.value(QStringLiteral("adc_base_pin"), info.adcBasePin).toInt();
    info.adcChannelCount = settings.value(QStringLiteral("adc_channel_count"), info.adcChannelCount).toInt();
    info.ledPin = settings.value(QStringLiteral("led_pin"), info.ledPin).toInt();
    if (info.gpioCount < 1 || info.gpioCount > 64)
        info.gpioCount = 30;
    m_board = info;
    rebuildPinTable();

    QList<WeftPinConfig> pins;
    for (const auto &v : settings.value(QStringLiteral("pins")).toList()) {
        const auto p = v.toHash();
        WeftPinConfig pc;
        pc.gpio = p.value(QStringLiteral("gpio")).toInt();
        pc.mode = p.value(QStringLiteral("mode")).toInt();
        pc.debounceUs = p.value(QStringLiteral("debounce_us")).toUInt();
        pc.edges = static_cast<WeftEdgeReport>(p.value(QStringLiteral("edges")).toInt());
        pc.eventsHz = p.value(QStringLiteral("events_hz")).toDouble();
        pc.label = p.value(QStringLiteral("label")).toString();
        pins.append(pc);
    }
    setPinConfigs(pins);
    for (int row = 0; row < m_pinTable->rowCount(); row++)
        updateRowState(row);

    scanDevices();
}

} // namespace Syntalos
