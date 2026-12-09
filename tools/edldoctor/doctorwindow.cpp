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

#include "doctorwindow.h"
#include "ui_doctorwindow.h"

#include <QApplication>
#include <QCloseEvent>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHeaderView>
#include <QMessageBox>
#include <QStorageInfo>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <algorithm>

namespace EdlDoctor
{

namespace
{

// item data roles of the tree: path of the collection, path of the module's dataset
// and index of the external data that an item was created for
constexpr int RoleCollection = Qt::UserRole + 1;
constexpr int RoleDataset = Qt::UserRole + 2;
constexpr int RoleDataIndex = Qt::UserRole + 3;

QString htmlEscape(const QString &s)
{
    return s.toHtmlEscaped();
}

/**
 * HTML for a file path, in monospace to set it apart from the text around it.
 */
QString pathHtml(const QString &path)
{
    return QStringLiteral("<code>%1</code>").arg(QDir::toNativeSeparators(path).toHtmlEscaped());
}

QString stateDescription(const CollectionReport &c)
{
    switch (c.state) {
    case CollectionState::Unfinished:
        if (!c.recoverable())
            return QObject::tr("Interrupted, can't be completed");
        return QObject::tr("Interrupted recording");
    case CollectionState::Recovered:
        return QObject::tr("Recovered");
    case CollectionState::Unreadable:
        return QObject::tr("Can not be read");
    case CollectionState::Complete:
        break;
    }
    if (c.needsAction())
        return QObject::tr("External data to add");
    return QObject::tr("Nothing to do");
}

/**
 * True if data was written to the recording so recently that it may still be in progress.
 */
bool maybeStillRecording(const CollectionReport &c)
{
    return c.state == CollectionState::Unfinished && c.lastDataModified.isValid()
           && c.lastDataModified.secsTo(QDateTime::currentDateTime()) < 60;
}

} // namespace

DoctorWindow::DoctorWindow(QWidget *parent)
    : QMainWindow(parent),
      ui(std::make_unique<Ui::DoctorWindow>())
{
    ui->setupUi(this);

    // headings are 1.4 times as large as normal text, the size set in the .ui file is not used
    for (auto heading :
         {ui->startHeading,
          ui->scanHeading,
          ui->findingsHeading,
          ui->reviewHeading,
          ui->workHeading,
          ui->doneHeading}) {
        auto font = heading->font();
        font.setPointSizeF(QApplication::font().pointSizeF() * 1.4);
        heading->setFont(font);
    }

    ui->recordingsTree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    ui->recordingsTree->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);

    connect(ui->backButton, &QPushButton::clicked, this, &DoctorWindow::onBackClicked);
    connect(ui->nextButton, &QPushButton::clicked, this, &DoctorWindow::onNextClicked);

    connect(ui->dirEdit, &QLineEdit::textChanged, this, [this]() {
        updateNextButton();
    });
    connect(ui->dirEdit, &QLineEdit::returnPressed, this, [this]() {
        if (ui->nextButton->isEnabled())
            onNextClicked();
    });
    connect(ui->browseButton, &QPushButton::clicked, this, [this]() {
        const auto dir = QFileDialog::getExistingDirectory(
            this,
            tr("Select a folder with experiment recordings"),
            ui->dirEdit->text());
        if (!dir.isEmpty())
            ui->dirEdit->setText(QDir::toNativeSeparators(dir));
    });

    connect(ui->recordingsTree, &QTreeWidget::itemChanged, this, &DoctorWindow::onTreeItemChanged);
    connect(ui->recordingsTree, &QTreeWidget::currentItemChanged, this, [this](QTreeWidgetItem *item) {
        showDetails(item == nullptr ? QString() : item->data(0, RoleCollection).toString());
    });

    const auto storeInput = [this]() {
        if (m_updatingUi || !m_plans.contains(m_detailsCollection))
            return;
        auto &input = m_plans[m_detailsCollection].input;
        input.subjectId = ui->subjectEdit->text().trimmed();
        input.experimenter = ui->experimenterEdit->text().trimmed();
        input.userComment = ui->commentEdit->toPlainText();
    };
    connect(ui->subjectEdit, &QLineEdit::textEdited, this, storeInput);
    connect(ui->experimenterEdit, &QLineEdit::textEdited, this, storeInput);
    connect(ui->commentEdit, &QPlainTextEdit::textChanged, this, storeInput);

    showPage(ui->startPage);
}

DoctorWindow::~DoctorWindow()
{
    if (m_worker) {
        m_cancel = true;
        m_worker->wait();
    }
}

void DoctorWindow::setStartDirectory(const QString &dir)
{
    ui->dirEdit->setText(QDir::toNativeSeparators(dir));
}

void DoctorWindow::closeEvent(QCloseEvent *event)
{
    if (m_worker && ui->pageStack->currentWidget() == ui->workPage) {
        QMessageBox::information(
            this,
            tr("Still working"),
            tr("Data is being changed right now. Please wait until this is finished."));
        event->ignore();
        return;
    }
    QMainWindow::closeEvent(event);
}

void DoctorWindow::showPage(QWidget *page)
{
    ui->pageStack->setCurrentWidget(page);
    ui->backButton->setVisible(page == ui->findingsPage || page == ui->reviewPage);
    ui->nextButton->setVisible(true);
    ui->nextButton->setEnabled(true);

    if (page == ui->startPage) {
        ui->nextButton->setText(tr("Check"));
        ui->nextButton->setIcon(QIcon::fromTheme(QStringLiteral("go-next")));
    } else if (page == ui->scanPage || page == ui->workPage) {
        ui->nextButton->setText(tr("Cancel"));
        ui->nextButton->setIcon(QIcon::fromTheme(QStringLiteral("dialog-cancel")));
        // The same button started the work with the previous click. Keep it disabled for a moment,
        // so the second click of a double-click does not cancel right away.
        ui->nextButton->setEnabled(false);
        QTimer::singleShot(QApplication::doubleClickInterval() + 100, this, [this]() {
            updateNextButton();
        });
        return;
    } else if (page == ui->findingsPage) {
        ui->nextButton->setText(tr("Review Changes…"));
        ui->nextButton->setIcon(QIcon::fromTheme(QStringLiteral("go-next")));
    } else if (page == ui->reviewPage) {
        ui->nextButton->setText(tr("Apply Changes"));
        ui->nextButton->setIcon(QIcon::fromTheme(QStringLiteral("dialog-ok-apply")));
    } else if (page == ui->donePage) {
        ui->nextButton->setText(tr("Check Another Folder"));
        ui->nextButton->setIcon(QIcon::fromTheme(QStringLiteral("view-refresh")));
    }
    updateNextButton();
}

void DoctorWindow::updateNextButton()
{
    const auto page = ui->pageStack->currentWidget();
    if (page == ui->startPage)
        ui->nextButton->setEnabled(QFileInfo(ui->dirEdit->text().trimmed()).isDir());
    else if (page == ui->findingsPage)
        ui->nextButton->setEnabled(!selectedPlans().isEmpty());
    else if (page == ui->scanPage || page == ui->workPage)
        ui->nextButton->setEnabled(!m_cancelRequested);
    else
        ui->nextButton->setEnabled(true);
}

void DoctorWindow::onBackClicked()
{
    const auto page = ui->pageStack->currentWidget();
    if (page == ui->reviewPage)
        showPage(ui->findingsPage);
    else if (page == ui->findingsPage)
        showPage(ui->startPage);
}

void DoctorWindow::onNextClicked()
{
    const auto page = ui->pageStack->currentWidget();
    if (page == ui->startPage) {
        startScan();
    } else if (page == ui->scanPage || page == ui->workPage) {
        m_cancel = true;
        m_cancelRequested = true;
        updateNextButton();
    } else if (page == ui->findingsPage) {
        populateReview();
        showPage(ui->reviewPage);
    } else if (page == ui->reviewPage) {
        startWork();
    } else if (page == ui->donePage) {
        showPage(ui->startPage);
    }
}

void DoctorWindow::startScan()
{
    const auto dir = QDir::fromNativeSeparators(ui->dirEdit->text().trimmed());
    m_cancel = false;
    m_cancelRequested = false;
    ui->scanLabel->setText(pathHtml(dir));
    showPage(ui->scanPage);

    m_worker.reset(QThread::create([this, dir]() {
        int count = 0;
        auto result = scanDirectory(dir, [this, &count](const QString &current) {
            // only show every 20th directory, to not flood the UI with updates
            if (count++ % 20 == 0)
                QMetaObject::invokeMethod(this, [this, current]() {
                    ui->scanLabel->setText(pathHtml(current));
                });
            return !m_cancel.load();
        });
        QMetaObject::invokeMethod(this, [this, result]() {
            onScanFinished(result);
        });
    }));
    m_worker->start();
}

void DoctorWindow::onScanFinished(const std::expected<ScanResult, Error> &result)
{
    m_worker->wait();
    m_worker.reset();

    if (!result) {
        if (!result.error().cancelled)
            QMessageBox::warning(this, tr("Unable to check recordings"), result.error().message);
        showPage(ui->startPage);
        return;
    }

    m_scan = *result;
    m_plans.clear();
    m_selected.clear();
    for (const auto &c : m_scan->collections) {
        m_plans.insert(c.path, defaultPlan(c, *m_scan));
        m_selected.insert(c.path, c.needsAction() && !maybeStillRecording(c));
    }
    populateFindings();
    showPage(ui->findingsPage);
}

void DoctorWindow::populateFindings()
{
    m_updatingUi = true;
    ui->recordingsTree->clear();

    const auto &scan = *m_scan;
    const QDir root(scan.rootDir);
    int actionable = 0;
    for (const auto &c : scan.collections) {
        auto item = new QTreeWidgetItem(ui->recordingsTree);
        auto name = root.relativeFilePath(c.path);
        if (name == QStringLiteral("."))
            name = QFileInfo(c.path).fileName();
        item->setText(0, name);
        item->setText(1, stateDescription(c));
        item->setData(0, RoleCollection, c.path);
        item->setToolTip(0, c.path);

        if (c.needsAction()) {
            actionable++;
            item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
            item->setCheckState(0, m_selected.value(c.path) ? Qt::Checked : Qt::Unchecked);
            item->setIcon(
                0,
                QIcon::fromTheme(
                    c.state == CollectionState::Unfinished ? QStringLiteral("dialog-warning")
                                                           : QStringLiteral("list-add")));
        } else if (c.state == CollectionState::Unreadable) {
            item->setIcon(0, QIcon::fromTheme(QStringLiteral("dialog-error")));
        } else {
            item->setIcon(0, QIcon::fromTheme(QStringLiteral("dialog-ok")));
        }

        const auto &plan = m_plans[c.path];
        for (const auto &link : c.external) {
            if (link.integrated)
                continue;
            for (const auto &m : link.data) {
                const auto &data = scan.externalData[m.dataIndex];
                auto child = new QTreeWidgetItem(item);
                child->setText(
                    0,
                    tr("%1 data: %2 (%3)")
                        .arg(link.source->name(), QFileInfo(data.path).fileName(), formatBytes(data.totalBytes)));
                child->setText(
                    1,
                    m.match == ExternalMatch::InPlace ? tr("Moved here before, not yet added")
                                                      : tr("Belongs to this recording"));
                child->setToolTip(0, data.path);
                child->setData(0, RoleCollection, c.path);
                child->setData(0, RoleDataset, link.datasetPath);
                child->setData(0, RoleDataIndex, m.dataIndex);
                child->setFlags(child->flags() | Qt::ItemIsUserCheckable);
                const bool chosen = std::ranges::any_of(plan.external, [&](const ExternalChoice &choice) {
                    return choice.datasetPath == link.datasetPath && choice.dataIndices.contains(m.dataIndex);
                });
                child->setCheckState(0, chosen ? Qt::Checked : Qt::Unchecked);
                if (!data.complete)
                    child->setIcon(0, QIcon::fromTheme(QStringLiteral("dialog-warning")));
            }
        }
        item->setExpanded(true);
    }

    const auto unmatched = scan.unmatchedData();
    if (!unmatched.isEmpty()) {
        auto item = new QTreeWidgetItem(ui->recordingsTree);
        item->setText(0, tr("External data without a recording"));
        item->setText(1, tr("Not changed"));
        item->setIcon(0, QIcon::fromTheme(QStringLiteral("dialog-information")));
        for (const auto idx : unmatched) {
            const auto &data = scan.externalData[idx];
            auto child = new QTreeWidgetItem(item);
            child->setText(0, root.relativeFilePath(data.path));
            child->setText(1, data.source->name());
            child->setToolTip(0, data.path);
        }
    }

    // disable the options for external data if no external data needs to be moved or copied
    const bool haveExternalData = std::ranges::any_of(scan.collections, [](const CollectionReport &c) {
        return std::ranges::any_of(c.external, [](const ExternalLink &link) {
            return !link.integrated && std::ranges::any_of(link.data, [](const ExternalDataMatch &m) {
                return m.match != ExternalMatch::InPlace;
            });
        });
    });
    ui->copyCheck->setEnabled(haveExternalData);
    ui->verifyCheck->setEnabled(haveExternalData);

    const auto numCollections = scan.collections.size();
    auto summary = (numCollections == 1 ? tr("1 recording found in %1.")
                                        : tr("%1 recordings found in %2.").arg(numCollections))
                       .arg(pathHtml(scan.rootDir));
    if (numCollections == 0)
        summary = tr("No recordings were found in %1.").arg(pathHtml(scan.rootDir));
    else if (actionable == 0)
        summary += QStringLiteral(" ") + tr("Nothing needs to be done.");
    else
        summary += QStringLiteral(" ")
                   + (actionable == 1 ? tr("One of them can be completed or extended.")
                                      : tr("%1 of them can be completed or extended.").arg(actionable))
                   + QStringLiteral(" ") + tr("Choose what should be done, and select a recording to see the details.");
    if (!scan.notes.isEmpty()) {
        summary += QStringLiteral("<ul>");
        for (const auto &note : scan.notes)
            summary += QStringLiteral("<li>%1</li>").arg(htmlEscape(note));
        summary += QStringLiteral("</ul>");
    }
    ui->findingsSummaryLabel->setText(summary);

    m_updatingUi = false;
    if (ui->recordingsTree->topLevelItemCount() > 0)
        ui->recordingsTree->setCurrentItem(ui->recordingsTree->topLevelItem(0));
    else
        showDetails(QString());
    updateNextButton();
}

void DoctorWindow::onTreeItemChanged(QTreeWidgetItem *item, int column)
{
    if (m_updatingUi || column != 0)
        return;
    const auto collPath = item->data(0, RoleCollection).toString();
    if (collPath.isEmpty() || !m_plans.contains(collPath))
        return;

    if (item->parent() == nullptr) {
        m_selected[collPath] = item->checkState(0) == Qt::Checked;
    } else {
        // the item of external data was checked or unchecked
        auto &plan = m_plans[collPath];
        const auto dsetPath = item->data(0, RoleDataset).toString();
        const auto dataIndex = item->data(0, RoleDataIndex).toInt();
        const bool checked = item->checkState(0) == Qt::Checked;
        auto it = std::ranges::find(plan.external, dsetPath, &ExternalChoice::datasetPath);
        if (it == plan.external.end()) {
            plan.external.append(ExternalChoice{dsetPath, {}});
            it = plan.external.end() - 1;
        }
        it->dataIndices.removeAll(dataIndex);
        if (checked)
            it->dataIndices.append(dataIndex);

        // also select the recording that the chosen data is added to
        if (checked && item->parent()->checkState(0) != Qt::Checked)
            item->parent()->setCheckState(0, Qt::Checked);
    }
    updateNextButton();
}

void DoctorWindow::showDetails(const QString &collectionPath)
{
    m_detailsCollection = collectionPath;
    const auto report = m_scan.has_value() ? m_scan->collection(collectionPath) : nullptr;
    if (report == nullptr) {
        ui->detailsTitleLabel->clear();
        ui->infoForm->setVisible(false);
        ui->detailsView->clear();
        return;
    }

    ui->detailsTitleLabel->setText(
        QStringLiteral("<b>%1</b><br/>%2").arg(htmlEscape(QFileInfo(report->path).fileName()), pathHtml(report->path)));

    const bool editable = report->recoverable() && !report->collectionFinished;
    ui->infoForm->setVisible(editable);
    if (editable) {
        const auto &input = m_plans[report->path].input;
        m_updatingUi = true;
        ui->subjectEdit->setText(input.subjectId);
        ui->experimenterEdit->setText(input.experimenter);
        ui->experimenterEdit->setEnabled(report->experimenter.isEmpty());
        ui->commentEdit->setPlainText(input.userComment);
        m_updatingUi = false;
    }

    QString html;
    switch (report->state) {
    case CollectionState::Unreadable:
        html += tr("<p>The metadata of this recording can not be read:</p><p>%1</p>")
                    .arg(htmlEscape(report->loadError));
        break;
    case CollectionState::Recovered:
        html += tr("<p>This recording was interrupted, and was completed before.</p>");
        break;
    case CollectionState::Unfinished: {
        if (!report->recoverable())
            html += tr(
                "<p>This recording was interrupted and never finished, but it can not be completed until "
                "the problems listed below are solved.</p>");
        else if (report->collectionFinished)
            html += tr(
                "<p>This recording is complete, but some of its datasets were never finished. This "
                "happens if a module that runs in its own process stopped unexpectedly. These datasets will "
                "be completed and marked as recovered.</p>");
        else
            html += tr(
                "<p>This recording was interrupted and never finished, most likely because Syntalos stopped "
                "unexpectedly. It will be completed and marked as recovered, and the experiment information "
                "above will be stored with it.</p>");
        if (const auto length = report->estimatedLengthMsec())
            html += tr("<p>It was recorded for about %1 seconds.</p>").arg(formatSeconds(*length));
        if (maybeStillRecording(*report))
            html += tr(
                "<p><b>Data was written to this recording less than a minute ago.</b> Make sure Syntalos is "
                "not recording into it anymore before changing it.</p>");
        QString fixes;
        QString leftAlone;
        for (const auto &issue : report->issues) {
            const auto line = QStringLiteral("<li>%1: %2</li>")
                                  .arg(
                                      pathHtml(QDir(report->path).relativeFilePath(issue.path)),
                                      htmlEscape(issue.message));
            if (issue.reportOnly())
                leftAlone += line;
            else
                fixes += line;
        }
        if (!fixes.isEmpty())
            html += tr("<p>These files need to be repaired (everything that is changed is backed up):</p><ul>%1</ul>")
                        .arg(fixes);
        else
            html += tr("<p>All data files are fine, only the metadata needs to be completed.</p>");
        if (!leftAlone.isEmpty())
            html += tr("<p>These problems can not be solved automatically, and are left as they are:</p><ul>%1</ul>")
                        .arg(leftAlone);
        break;
    }
    case CollectionState::Complete:
        html += tr("<p>This recording is complete.</p>");
        break;
    }

    for (const auto &link : report->external) {
        const auto sourceName = htmlEscape(link.source->name());
        if (link.recordingName.isEmpty())
            html += tr("<p><b>%1:</b> The dataset <i>%2</i> belongs to a %1 recording.")
                        .arg(sourceName, htmlEscape(link.datasetName));
        else
            html += tr("<p><b>%1:</b> The dataset <i>%2</i> belongs to the %1 recording <i>%3</i>.")
                        .arg(sourceName, htmlEscape(link.datasetName), htmlEscape(link.recordingName));
        if (link.integrated) {
            html += tr(" Its data was added to the recording before.</p>");
            continue;
        }
        if (link.data.isEmpty()) {
            html += tr(
                " Its data was not found. Copy it from the computer that recorded it to a place below the "
                "folder you chose, and check again.</p>");
            continue;
        }
        html += tr(" Its data will be placed in the group <i>%1</i>, together with this dataset.</p><ul>")
                    .arg(htmlEscape(link.groupName));
        for (const auto &m : link.data) {
            const auto &data = m_scan->externalData[m.dataIndex];
            auto line = QStringLiteral("%1 (%2)").arg(pathHtml(data.path), formatBytes(data.totalBytes));
            if (!data.complete)
                line += tr(" – <b>incomplete</b>: some files are smaller than %1 recorded, or are missing. "
                           "The copy may not have finished.")
                            .arg(sourceName);
            html += QStringLiteral("<li>%1</li>").arg(line);
        }
        html += QStringLiteral("</ul>");
    }

    ui->detailsView->setHtml(html);
}

QList<RepairPlan> DoctorWindow::selectedPlans() const
{
    QList<RepairPlan> plans;
    if (!m_scan.has_value())
        return plans;
    for (const auto &c : m_scan->collections) {
        if (!m_selected.value(c.path))
            continue;
        auto plan = m_plans.value(c.path);
        plan.copyExternal = ui->copyCheck->isChecked();
        plan.verifyChecksums = ui->verifyCheck->isChecked();
        plan.external.removeIf([](const ExternalChoice &choice) {
            return choice.dataIndices.isEmpty();
        });
        if (plan.recover || !plan.external.isEmpty())
            plans.append(plan);
    }
    return plans;
}

void DoctorWindow::populateReview()
{
    const auto plans = selectedPlans();
    QString html = tr("<p>The following changes will be made.</p>");
    if (std::ranges::any_of(plans, &RepairPlan::recover))
        html += tr("<p>Data files are repaired where they are. Everything that is changed or cut off is kept in "
                   "a folder named <code>%1</code> inside each repaired recording, together with a report of all "
                   "changes.</p>")
                    .arg(QLatin1StringView(DOCTOR_DIR_NAME));

    // bytes to copy and one of the destination paths, by the device the data is copied to
    QHash<QByteArray, QPair<qint64, QString>> copyBytes;
    for (const auto &plan : plans) {
        html += QStringLiteral("<h3>%1</h3><ul>").arg(pathHtml(plan.collectionPath));
        for (const auto &line : describePlan(plan, *m_scan))
            html += QStringLiteral("<li>%1</li>").arg(htmlEscape(line));
        html += QStringLiteral("</ul>");
        const auto report = m_scan->collection(plan.collectionPath);
        for (const auto &choice : plan.external) {
            const auto link = std::ranges::find(report->external, choice.datasetPath, &ExternalLink::datasetPath);
            for (const auto idx : choice.dataIndices) {
                const auto &data = m_scan->externalData[idx];
                // data that is in its dataset already is not transferred
                if (link != report->external.end() && QFileInfo(data.path).absolutePath() == link->dataDir())
                    continue;
                // data that is moved to another disk is copied as well
                const bool sameDisk = QStorageInfo(data.path).device() == QStorageInfo(plan.collectionPath).device();
                if (plan.copyExternal || !sameDisk) {
                    auto &entry = copyBytes[QStorageInfo(plan.collectionPath).device()];
                    entry.first += data.totalBytes;
                    entry.second = plan.collectionPath;
                }
            }
        }
    }

    for (const auto &[bytes, path] : std::as_const(copyBytes)) {
        const QStorageInfo target(path);
        html += tr("<p>%1 of external data will be copied to the disk at %2, which can take a while.</p>")
                    .arg(formatBytes(bytes), pathHtml(target.rootPath()));
        if (target.bytesAvailable() < bytes)
            html += tr("<p><b>There is not enough free space on it:</b> only %1 are available.</p>")
                        .arg(formatBytes(target.bytesAvailable()));
    }
    ui->reviewView->setHtml(html);
}

void DoctorWindow::startWork()
{
    const auto plans = selectedPlans();
    if (plans.isEmpty())
        return;

    m_cancel = false;
    m_cancelRequested = false;
    ui->logView->clear();
    ui->workProgress->setRange(0, 0);
    showPage(ui->workPage);

    const auto scan = *m_scan;
    m_worker.reset(QThread::create([this, plans, scan]() {
        QStringList reports;
        QStringList errors;
        for (int i = 0; i < plans.size(); ++i) {
            if (m_cancel.load()) {
                errors.append(tr("%1: not changed, because you cancelled.").arg(pathHtml(plans[i].collectionPath)));
                continue;
            }
            const auto collPath = plans[i].collectionPath;
            QMetaObject::invokeMethod(this, [this, collPath, i, n = plans.size()]() {
                ui->workLabel->setText(tr("Recording %1 of %2: %3").arg(i + 1).arg(n).arg(pathHtml(collPath)));
                ui->workProgress->setRange(0, 0);
                appendLog(QStringLiteral("== %1").arg(collPath));
            });

            qint64 lastPercent = -1;
            auto res = executePlan(
                plans[i],
                scan,
                [this](const QString &msg) {
                    QMetaObject::invokeMethod(this, [this, msg]() {
                        appendLog(msg);
                    });
                },
                [this, &lastPercent](qint64 done, qint64 total) {
                    const auto percent = total > 0 ? done * 100 / total : 0;
                    if (percent != lastPercent) {
                        lastPercent = percent;
                        QMetaObject::invokeMethod(this, [this, percent]() {
                            ui->workProgress->setRange(0, 100);
                            ui->workProgress->setValue(static_cast<int>(percent));
                        });
                    }
                    return !m_cancel.load();
                });
            if (res && res->has_value())
                reports.append(res->value());
            else if (!res)
                errors.append(QStringLiteral("%1: %2").arg(pathHtml(collPath), htmlEscape(res.error().message)));
        }
        QMetaObject::invokeMethod(this, [this, reports, errors]() {
            onWorkFinished(reports, errors);
        });
    }));
    m_worker->start();
}

void DoctorWindow::appendLog(const QString &message)
{
    ui->logView->appendPlainText(message);
}

void DoctorWindow::onWorkFinished(const QStringList &reports, const QStringList &errors)
{
    m_worker->wait();
    m_worker.reset();

    QString html;
    if (errors.isEmpty()) {
        html += tr("<p>All changes were made.</p>");
    } else {
        html += tr("<p><b>Not everything could be done:</b></p><ul>");
        for (const auto &error : errors)
            html += QStringLiteral("<li>%1</li>").arg(error);
        html += QStringLiteral("</ul>");
    }
    if (!reports.isEmpty()) {
        html += tr("<p>A report of the changes was written into each repaired recording:</p><ul>");
        for (const auto &r : reports)
            html += QStringLiteral("<li><a href=\"%1\">%2</a></li>")
                        .arg(QUrl::fromLocalFile(r).toString(), pathHtml(r));
        html += QStringLiteral("</ul>");
    }
    html += tr("<p>The log of everything that was done:</p><pre>%1</pre>").arg(htmlEscape(ui->logView->toPlainText()));
    ui->doneView->setHtml(html);
    showPage(ui->donePage);
}

} // namespace EdlDoctor
