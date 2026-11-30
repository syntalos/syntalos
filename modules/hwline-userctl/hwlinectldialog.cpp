/*
 * Copyright (C) 2018-2026 Matthias Klumpp <matthias@tenstral.net>
 *
 * Licensed under the GNU Lesser General Public License Version 3
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published by
 * the Free Software Foundation, either version 3 of the license, or
 * (at your option) any later version.
 *
 * This software is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this software.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "hwlinectldialog.h"
#include "ui_hwlinectldialog.h"

#include <QComboBox>
#include <QInputDialog>
#include <QLabel>
#include <QPushButton>
#include <QSpinBox>

HWLineOutputWidget::HWLineOutputWidget(
    std::shared_ptr<DataStream<LineCommand>> fmCtlStream,
    bool analog,
    int pinId,
    QWidget *parent)
    : QWidget(parent),
      m_isAnalog(analog),
      m_fmCtlStream(fmCtlStream)
{
    m_btnRemove = new QPushButton(this);
    m_btnRemove->setFlat(true);
    m_btnRemove->setIcon(QIcon::fromTheme(QStringLiteral("edit-delete")));
    m_btnRemove->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Preferred);
    connect(m_btnRemove, &QPushButton::clicked, this, [&] {
        deleteLater();
    });

    m_sbPinId = new QSpinBox(this);
    m_sbPinId->setPrefix(QStringLiteral("Pin: "));
    m_sbPinId->setRange(0, 255);
    m_sbPinId->setValue(pinId);
    m_sbPinId->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Preferred);
    connect(m_sbPinId, SIGNAL(valueChanged(int)), this, SLOT(onPinIdChange(int)));

    m_btnSend = new QPushButton(this);
    m_btnSend->setText(analog ? QStringLiteral("Send") : QStringLiteral("Off"));
    m_btnSend->setCheckable(!analog);

    m_sbValue = new QSpinBox(this);
    m_sbValue->setVisible(analog);
    m_sbValue->setPrefix(QStringLiteral("Value: "));
    m_sbValue->setRange(0, 65535);
    m_sbValue->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Preferred);

    m_btnPulse = new QPushButton(this);
    m_btnPulse->setText(QStringLiteral("Pulse"));
    m_btnPulse->setVisible(!analog);
    m_btnPulse->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Preferred);

    const auto vLine1 = new QFrame(this);
    vLine1->setFrameShape(QFrame::VLine);
    const auto vLine2 = new QFrame(this);
    vLine2->setFrameShape(QFrame::VLine);

    auto layout = new QHBoxLayout;
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(2);

    layout->addWidget(m_btnRemove);
    layout->addWidget(vLine1);

    layout->addWidget(m_sbPinId);
    layout->addWidget(vLine2);
    if (analog) {
        const auto vLine3 = new QFrame(this);
        vLine3->setFrameShape(QFrame::VLine);

        layout->addWidget(m_sbValue);
        layout->addWidget(vLine3);
    } else {
        layout->addWidget(m_btnPulse);
    }

    layout->addWidget(m_btnSend);

    setLayout(layout);
    setSizePolicy(QSizePolicy::MinimumExpanding, QSizePolicy::Minimum);

    connect(m_btnSend, &QPushButton::clicked, this, [&] {
        LineCommand ctl;
        ctl.lineId = static_cast<uint16_t>(m_sbPinId->value());

        if (m_isAnalog) {
            ctl.kind = LineCommandKind::WRITE_ANALOG;
            ctl.value = m_sbValue->value();
        } else {
            ctl.kind = LineCommandKind::WRITE_DIGITAL;
            ctl.value = m_btnSend->isChecked() ? 1 : 0;
            m_btnSend->setText(m_btnSend->isChecked() ? QStringLiteral("On") : QStringLiteral("Off"));
        }

        m_fmCtlStream->push(ctl);
    });

    connect(m_btnPulse, &QPushButton::clicked, this, [&] {
        m_btnSend->setChecked(false);
        m_btnSend->setText(QStringLiteral("Off"));
        LineCommand ctl;
        ctl.lineId = static_cast<uint16_t>(m_sbPinId->value());
        ctl.kind = LineCommandKind::WRITE_DIGITAL_PULSE;
        ctl.value = 1;
        ctl.duration = std::chrono::duration_cast<microseconds_t>(milliseconds_t(50));
        m_fmCtlStream->push(ctl);
    });
}

bool HWLineOutputWidget::isAnalog() const
{
    return m_isAnalog;
}

int HWLineOutputWidget::pinId() const
{
    return m_sbPinId->value();
}

void HWLineOutputWidget::submitNewPinCommand()
{
    // Configure pin as output
    LineCommand pinModeCmd(LineCommandKind::SET_MODE, static_cast<uint16_t>(m_sbPinId->value()));
    pinModeCmd.flags = LineModeFlag::IS_OUTPUT;
    if (m_isAnalog)
        pinModeCmd.flags |= LineModeFlag::ANALOG;
    m_fmCtlStream->push(pinModeCmd);
}

int HWLineOutputWidget::value() const
{
    return m_sbValue->value();
}

void HWLineOutputWidget::setValue(int value)
{
    m_sbValue->setValue(value);
}

void HWLineOutputWidget::onPinIdChange(int)
{
    submitNewPinCommand();
}

HWLineInputWidget::HWLineInputWidget(
    std::shared_ptr<DataStream<LineCommand>> fmCtlStream,
    bool analog,
    int pinId,
    QWidget *parent)
    : QWidget(parent),
      m_isAnalog(analog),
      m_fmCtlStream(fmCtlStream)
{
    m_btnRemove = new QPushButton(this);
    m_btnRemove->setFlat(true);
    m_btnRemove->setIcon(QIcon::fromTheme(QStringLiteral("edit-delete")));
    m_btnRemove->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Preferred);
    connect(m_btnRemove, &QPushButton::clicked, this, [&] {
        deleteLater();
    });

    m_lblType = new QLabel(this);
    auto font = m_lblType->font();
    font.setBold(true);
    font.setPointSize(10);
    m_lblType->setFont(font);
    m_lblType->setText(analog ? QStringLiteral("A") : QStringLiteral("D"));
    m_lblType->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Preferred);

    m_sbPinId = new QSpinBox(this);
    m_sbPinId->setPrefix(QStringLiteral("Pin: "));
    m_sbPinId->setRange(0, 255);
    m_sbPinId->setValue(pinId);
    m_sbPinId->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Preferred);
    connect(m_sbPinId, SIGNAL(valueChanged(int)), this, SLOT(onPinIdChange(int)));

    // analog inputs have no pull resistor to choose
    m_cbPull = new QComboBox(this);
    m_cbPull->addItem(QStringLiteral("Device default"), QStringLiteral("device"));
    m_cbPull->addItem(QStringLiteral("No pull"), QStringLiteral("none"));
    m_cbPull->addItem(QStringLiteral("Pull-up"), QStringLiteral("up"));
    m_cbPull->addItem(QStringLiteral("Pull-down"), QStringLiteral("down"));
    m_cbPull->setToolTip(QStringLiteral(
        "Pull resistor of the input. \"Device default\" keeps what the device module configured for the "
        "line, or uses none if it has no configuration of its own. Not every device has every pull resistor."));
    m_cbPull->setVisible(!analog);
    m_cbPull->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Preferred);
    connect(m_cbPull, &QComboBox::currentIndexChanged, this, [this](int) {
        submitNewPinCommand();
    });

    m_lblValue = new QLabel(this);
    m_lblValue->setText(analog ? QStringLiteral("0") : QStringLiteral("false"));

    const auto vLine1 = new QFrame(this);
    vLine1->setFrameShape(QFrame::VLine);
    const auto vLine2 = new QFrame(this);
    vLine2->setFrameShape(QFrame::VLine);

    auto layout = new QHBoxLayout;
    layout->setContentsMargins(0, 0, 0, 0);

    layout->addWidget(m_btnRemove);
    layout->addWidget(vLine1);

    layout->addWidget(m_lblType);
    layout->addWidget(m_sbPinId);
    layout->addWidget(m_cbPull);
    layout->addWidget(vLine2);

    layout->addWidget(m_lblValue);

    setLayout(layout);
    setSizePolicy(QSizePolicy::MinimumExpanding, QSizePolicy::Minimum);
}

bool HWLineInputWidget::isAnalog() const
{
    return m_isAnalog;
}

int HWLineInputWidget::pinId() const
{
    return m_sbPinId->value();
}

QString HWLineInputWidget::pull() const
{
    return m_cbPull->currentData().toString();
}

void HWLineInputWidget::setPull(const QString &pull)
{
    const int idx = m_cbPull->findData(pull);
    m_cbPull->setCurrentIndex(idx >= 0 ? idx : 0);
}

void HWLineInputWidget::setValue(int value)
{
    if (m_isAnalog)
        m_lblValue->setText(QString::number(value));
    else
        m_lblValue->setText((value > 0) ? QStringLiteral("true") : QStringLiteral("false"));
}

void HWLineInputWidget::submitNewPinCommand()
{
    // Configure pin as input
    LineCommand pinModeCmd(LineCommandKind::SET_MODE, static_cast<uint16_t>(m_sbPinId->value()));
    pinModeCmd.flags = LineModeFlag::IS_INPUT;
    if (m_isAnalog) {
        pinModeCmd.flags |= LineModeFlag::ANALOG;
    } else {
        const auto pull = m_cbPull->currentData().toString();
        if (pull == QStringLiteral("device"))
            pinModeCmd.flags |= LineModeFlag::PULL_DEFAULT;
        else if (pull == QStringLiteral("up"))
            pinModeCmd.flags |= LineModeFlag::PULL_UP;
        else if (pull == QStringLiteral("down"))
            pinModeCmd.flags |= LineModeFlag::PULL_DOWN;
    }
    m_fmCtlStream->push(pinModeCmd);
}

void HWLineInputWidget::onPinIdChange(int)
{
    submitNewPinCommand();
}

HWLineCtlDialog::HWLineCtlDialog(std::shared_ptr<DataStream<LineCommand>> fmCtlStream, QWidget *parent)
    : QDialog(parent),
      ui(new Ui::HWLineCtlDialog),
      m_lastPinId(0),
      m_fmCtlStream(fmCtlStream)
{
    ui->setupUi(this);
    setWindowIcon(QIcon(":/icons/generic-view"));
}

HWLineCtlDialog::~HWLineCtlDialog()
{
    delete ui;
}

void HWLineCtlDialog::initializeAllPins()
{
    for (const auto w : ui->saOutputContents->children()) {
        const auto ow = qobject_cast<HWLineOutputWidget *>(w);
        if (ow == nullptr)
            continue;
        ow->submitNewPinCommand();
    }

    for (const auto w : ui->saInputContents->children()) {
        const auto iw = qobject_cast<HWLineInputWidget *>(w);
        if (iw == nullptr)
            continue;
        iw->submitNewPinCommand();
    }
}

void HWLineCtlDialog::pinValueChanged(const LineReading &data)
{
    for (const auto w : ui->saInputContents->children()) {
        const auto iw = qobject_cast<HWLineInputWidget *>(w);
        if (iw == nullptr)
            continue;
        if (iw->pinId() == data.lineId) {
            iw->setValue(static_cast<int>(data.value));
            return;
        }
    }
}

QVariantHash HWLineCtlDialog::serializeSettings()
{
    QVariantList outputCtls;
    QVariantList inputViews;

    for (const auto w : ui->saOutputContents->children()) {
        const auto ow = qobject_cast<HWLineOutputWidget *>(w);
        if (ow == nullptr)
            continue;
        QVariantHash var;
        var.insert("pin_id", ow->pinId());
        var.insert("is_analog", ow->isAnalog());
        if (ow->isAnalog())
            var.insert("value", ow->value());
        outputCtls.append(var);
    }

    for (const auto w : ui->saInputContents->children()) {
        const auto iw = qobject_cast<HWLineInputWidget *>(w);
        if (iw == nullptr)
            continue;
        QVariantHash var;
        var.insert("pin_id", iw->pinId());
        var.insert("is_analog", iw->isAnalog());
        if (!iw->isAnalog())
            var.insert("pull", iw->pull());
        inputViews.append(var);
    }

    QVariantHash settings;
    settings.insert("output_ctls", outputCtls);
    settings.insert("input_views", inputViews);
    return settings;
}

void HWLineCtlDialog::restoreFromSettings(const QVariantHash &settings)
{
    // findChildren() returns a copy, so deleting the widgets does not invalidate it
    qDeleteAll(ui->saOutputContents->findChildren<HWLineOutputWidget *>(Qt::FindDirectChildrenOnly));
    qDeleteAll(ui->saInputContents->findChildren<HWLineInputWidget *>(Qt::FindDirectChildrenOnly));

    QVariantList outputCtls;
    QVariantList inputViews;

    outputCtls = settings.value("output_ctls").toList();
    inputViews = settings.value("input_views").toList();

    for (const auto &varRaw : outputCtls) {
        const auto var = varRaw.toHash();
        auto w = new HWLineOutputWidget(
            m_fmCtlStream,
            var.value("is_analog", false).toBool(),
            var.value("pin_id", 0).toInt(),
            ui->saOutputContents);
        const auto layout = qobject_cast<QVBoxLayout *>(ui->saOutputContents->layout());
        layout->insertWidget(layout->count() - 1, w);
        if (w->isAnalog())
            w->setValue(var.value("value", 0).toInt());
    }

    for (const auto &varRaw : inputViews) {
        const auto var = varRaw.toHash();
        auto w = new HWLineInputWidget(
            m_fmCtlStream,
            var.value("is_analog", false).toBool(),
            var.value("pin_id", 0).toInt(),
            ui->saInputContents);
        const auto layout = qobject_cast<QVBoxLayout *>(ui->saInputContents->layout());
        layout->insertWidget(layout->count() - 1, w);
        w->setPull(var.value("pull", QStringLiteral("device")).toString());
    }
}

void HWLineCtlDialog::on_btnAddOutputControl_clicked()
{
    bool ok;
    auto item = QInputDialog::getItem(
        this,
        QStringLiteral("Select Data Type"),
        QStringLiteral("Data modality to add output control for:"),
        QStringList() << "Digital"
                      << "Analog",
        0,
        false,
        &ok);
    if (!ok || item.isEmpty())
        return;

    auto w = new HWLineOutputWidget(
        m_fmCtlStream,
        item.startsWith(QStringLiteral("Analog")),
        m_lastPinId,
        ui->saOutputContents);
    const auto layout = qobject_cast<QVBoxLayout *>(ui->saOutputContents->layout());
    layout->insertWidget(layout->count() - 1, w);

    // configure the new pin, in case we are already running
    w->submitNewPinCommand();
    m_lastPinId++;
    if (m_lastPinId > 255)
        m_lastPinId = 0;
}

void HWLineCtlDialog::on_btnAddInputWatch_clicked()
{
    bool ok;
    auto item = QInputDialog::getItem(
        this,
        QStringLiteral("Select Data Type"),
        QStringLiteral("Data modality to add input watcher for:"),
        QStringList() << "Digital"
                      << "Analog",
        0,
        false,
        &ok);
    if (!ok || item.isEmpty())
        return;

    auto w = new HWLineInputWidget(
        m_fmCtlStream,
        item.startsWith(QStringLiteral("Analog")),
        m_lastPinId,
        ui->saInputContents);
    const auto layout = qobject_cast<QVBoxLayout *>(ui->saInputContents->layout());
    layout->insertWidget(layout->count() - 1, w);

    // configure the new pin, in case we are already running
    w->submitNewPinCommand();
    m_lastPinId++;
    if (m_lastPinId > 255)
        m_lastPinId = 0;
}
