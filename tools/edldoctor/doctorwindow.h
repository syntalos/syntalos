/*
 * Copyright (C) 2026 Matthias Klumpp <matthias@tenstral.net>
 *
 * Licensed under the GNU Lesser General Public License Version 3
 *
 * This library is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published by
 * the Free Software Foundation, either version 3 of the license, or
 * (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this library.  If not, see <http://www.gnu.org/licenses/>.
 */

#pragma once

#include <QHash>
#include <QMainWindow>
#include <atomic>
#include <memory>
#include <optional>

#include "doctor.h"
#include "repair.h"

class QTreeWidgetItem;
class QThread;

namespace Ui
{
class DoctorWindow;
}

namespace EdlDoctor
{

/**
 * Main window of EDL Doctor, which guides through checking a directory,
 * choosing what to do, and doing it.
 */
class DoctorWindow : public QMainWindow
{
    Q_OBJECT

public:
    explicit DoctorWindow(QWidget *parent = nullptr);
    ~DoctorWindow() override;

    void setStartDirectory(const QString &dir);

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    void showPage(QWidget *page);
    void onBackClicked();
    void onNextClicked();

    void startScan();
    void onScanFinished(const std::expected<ScanResult, Error> &result);
    void populateFindings();
    void onTreeItemChanged(QTreeWidgetItem *item, int column);
    void showDetails(const QString &collectionPath);
    QList<RepairPlan> selectedPlans() const;
    void updateNextButton();

    void populateReview();
    void startWork();
    void appendLog(const QString &message);
    void onWorkFinished(const QStringList &reports, const QStringList &errors);

    std::unique_ptr<Ui::DoctorWindow> ui;

    std::optional<ScanResult> m_scan;
    QHash<QString, RepairPlan> m_plans; /// all possible plans, by collection path
    QHash<QString, bool> m_selected;    /// collections the user chose to work on
    QString m_detailsCollection;
    bool m_updatingUi = false; /// set while widgets are filled by us, to ignore their change signals

    std::unique_ptr<QThread> m_worker;
    std::atomic_bool m_cancel = false;
    bool m_cancelRequested = false;
};

} // namespace EdlDoctor
