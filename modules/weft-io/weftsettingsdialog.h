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

#pragma once

#include <QDialog>
#include <QList>
#include <QVariantHash>
#include <cstdint>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QPushButton;
class QSpinBox;
class QTableWidget;

namespace Syntalos
{

/**
 * @brief Which edges of a digital input are reported.
 */
enum class WeftEdgeReport {
    BOTH = 0,
    RISING = 1,
    FALLING = 2
};

/**
 * @brief Configuration of a single GPIO pin.
 */
struct WeftPinConfig {
    int gpio{0};
    int mode{0}; /// weft_pin_mode
    uint32_t debounceUs{0};
    WeftEdgeReport edges{WeftEdgeReport::BOTH};
    double eventsHz{0}; /// analog inputs: additionally emit decimated readings as events (0 = off)
    QString label;
};

/**
 * @brief Everything the module needs to know for a run.
 */
struct WeftRunConfig {
    QString deviceSerial;
    QString devicePath;
    QList<WeftPinConfig> pins;
    int adcBasePin{26}; /// GPIO number of ADC channel 0 on the configured board
    double adcRateHz{1000};
    uint32_t pwmFreqHz{1000};
    int pingIntervalMs{100};
    bool reportInitialState{true};
};

/**
 * @brief Board capabilities, as reported by the firmware or assumed by default.
 */
struct WeftBoardInfo {
    int gpioCount{30};
    int adcBasePin{26};
    int adcChannelCount{4}; /// external ADC channels
    uint64_t reservedPinMask{(1ull << 23) | (1ull << 24) | (1ull << 29)};
    int ledPin{25};
    QString description;
};

class WeftSettingsDialog : public QDialog
{
    Q_OBJECT

public:
    explicit WeftSettingsDialog(QWidget *parent = nullptr);
    ~WeftSettingsDialog() override;

    void scanDevices();
    void setRunning(bool running);

    WeftRunConfig config() const;
    QVariantHash serialize() const;
    void deserialize(const QVariantHash &settings);

    /** Update the pin table with information reported by a board. */
    void applyBoardInfo(const WeftBoardInfo &info);

private slots:
    void identifyDevice();
    void openDocumentation();

private:
    void buildUi();
    void rebuildPinTable();
    void updateRowState(int row);
    bool pinIsReserved(int gpio) const;
    bool pinIsAdc(int gpio) const;
    QList<WeftPinConfig> pinConfigs() const;
    void setPinConfigs(const QList<WeftPinConfig> &pins);

    QComboBox *m_deviceCombo{nullptr};
    QPushButton *m_refreshBtn{nullptr};
    QPushButton *m_identifyBtn{nullptr};
    QLabel *m_deviceInfoLabel{nullptr};
    QTableWidget *m_pinTable{nullptr};
    QDoubleSpinBox *m_adcRateSpin{nullptr};
    QSpinBox *m_pwmFreqSpin{nullptr};
    QSpinBox *m_pingIntervalSpin{nullptr};
    QCheckBox *m_reportInitialCheck{nullptr};
    QLabel *m_adcHintLabel{nullptr};

    WeftBoardInfo m_board;
    QString m_selectedSerial;
    QString m_selectedPath;
    bool m_updatingTable{false};
};

} // namespace Syntalos
