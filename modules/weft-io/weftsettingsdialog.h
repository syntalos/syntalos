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
#include <optional>
#include <vector>
#include <weft/weft.h>

class QComboBox;
class QDoubleSpinBox;
class QSpinBox;
class QTableWidgetItem;

namespace Ui
{
class WeftSettingsDialog;
}

namespace Syntalos
{

/**
 * @brief Configuration of a single GPIO pin.
 */
struct WeftPinConfig {
    int gpio{0};
    weft::PinMode mode{weft::PinMode::Unused};
    uint32_t debounceUs{0};
    weft::Edges edges{weft::Edges::Both};
    /// analog inputs: also emit single readings at this rate on the "Analog Readings" port (0 = off)
    double readingsHz{0};
    QString label{};
};

/**
 * @brief Everything the module needs to know for a run.
 */
struct WeftRunConfig {
    QString deviceSerial;
    QString devicePath;
    QList<WeftPinConfig> pins; ///< configured pins only, ascending GPIO
    weft::BoardInfo board;     ///< the board layout the pins were configured for
    double adcRateHz{1000};
    double adcBlockMs{0}; ///< length of an analog data block, 0 = chosen by the board
    uint32_t pwmFreqHz{1000};
    int pingIntervalMs{100};
    bool reportInitialState{true};

    const WeftPinConfig *pin(int gpio) const;

    /** ADC channels of the analog inputs. */
    uint16_t adcChannelMask() const;

    /** True if an analog input emits single readings as well. */
    bool hasAnalogReadings() const;

    /** The request that sets a pin up as @p pc says. */
    weft::CmdSetPinMode pinModeRequest(const WeftPinConfig &pc) const;

    /** The requests that set the board up for this configuration. */
    weft::BoardConfig boardConfig() const;
};

/**
 * @brief A serial port that belongs to a Weft board.
 */
struct WeftPortInfo {
    QString path;
    QString serial;
};

/** All connected Weft boards. */
std::vector<WeftPortInfo> availableWeftDevices();

/** Find the device path of a Weft board, by its USB serial number first, then by a stored path. */
QString findWeftDevicePath(const QString &serial, const QString &fallbackPath);

/** A short description of a board, like "RP2040 board "pico" with 30 GPIOs". */
QString weftBoardSummary(const weft::BoardInfo &info);

/** True if two boards have the same pin layout, so a pin configuration works on both. */
bool weftSameLayout(const weft::BoardInfo &a, const weft::BoardInfo &b);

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

    /**
     * Update the pin table with what a board reported about itself. The layout is remembered
     * together with the board's serial number.
     */
    void applyBoardInfo(const weft::BoardInfo &info);

    /** A line command changed the mode of a pin during the run; the table follows. */
    void applyRuntimePinMode(int gpio, weft::PinMode mode);

signals:
    /** The pin configuration changed, e.g. which pins are analog inputs. */
    void pinsChanged();

private slots:
    void openDocumentation();

private:
    /// the widgets of a row of the pin table
    struct PinRow {
        QComboBox *mode;
        QSpinBox *debounce;
        QComboBox *edges;
        QDoubleSpinBox *readings;
        QTableWidgetItem *label;
    };

    void rebuildPinTable();
    std::optional<PinRow> pinRow(int row) const;
    void updateRowState(int row);
    void updateBoardLimits();
    void updateAdcHint();
    void notifyPinsChanged();
    void updateDeviceList();
    void updateDeviceInfo();
    void identifyUnknownBoard();
    void identifyBoard(bool reportErrors);
    QList<WeftPinConfig> pinConfigs(bool includeUnused = false) const;
    void setPinConfigs(const QList<WeftPinConfig> &pins);

    Ui::WeftSettingsDialog *ui;

    weft::BoardInfo m_board;
    QString m_layoutSerial; /// serial of the board m_board was reported by, empty if assumed
    QString m_boardDescription;
    QString m_selectedSerial;
    QString m_selectedPath;
    bool m_running{false};
    bool m_updatingTable{false};
    bool m_updatingDevices{false};
};

} // namespace Syntalos
