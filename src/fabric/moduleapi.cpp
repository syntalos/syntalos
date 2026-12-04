/*
 * Copyright (C) 2016-2026 Matthias Klumpp <matthias@tenstral.net>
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

#include "config.h"
#include "moduleapi.h"

#include "config.h"
#include <array>
#include <cmath>
#include <QGuiApplication>
#include <QScreen>
#include <QDir>
#include <QMainWindow>
#include <QMessageBox>
#include <QStandardPaths>
#include <QCursor>

#ifdef SY_PREFER_WAYLAND
#include <Winpos/WindowPositioner.h>
#endif

#include "datactl/frametype.h"
#include "utils/misc.h"
#include "utils/style.h"

using namespace Syntalos;

QString Syntalos::connectionHeatToHumanString(ConnectionHeatLevel heat)
{
    switch (heat) {
    case ConnectionHeatLevel::NONE:
        return QStringLiteral("none");
    case ConnectionHeatLevel::LOW:
        return QStringLiteral("low");
    case ConnectionHeatLevel::MEDIUM:
        return QStringLiteral("medium");
    case ConnectionHeatLevel::HIGH:
        return QStringLiteral("high");
    }

    return QStringLiteral("unknown");
}

class ModuleInfo::Private
{
public:
    Private() = default;
    ~Private() = default;

    int count{};
    QString rootDir;
    QIcon icon;
};

ModuleInfo::ModuleInfo()
    : d(new ModuleInfo::Private)
{
    d->count = 0;
}

ModuleInfo::~ModuleInfo() = default;

QString ModuleInfo::id() const
{
    return QStringLiteral("unknown");
}

QString ModuleInfo::name() const
{
    return QStringLiteral("Unknown Module");
}

QString ModuleInfo::summary() const
{
    auto desc = description();
    if (desc.length() <= 80)
        return desc;
    return desc.left(80) + QStringLiteral("...");
}

QString ModuleInfo::description() const
{
    return QStringLiteral("An unknown description.");
}

QString ModuleInfo::authors() const
{
    return {};
}

QString ModuleInfo::license() const
{
    return {};
}

QIcon ModuleInfo::icon() const
{
    if (d->icon.isNull())
        return QIcon(":/module/generic");
    return d->icon;
}

void ModuleInfo::setIcon(const QIcon &icon)
{
    d->icon = icon;
}

void ModuleInfo::refreshIcon()
{
    QIcon icon = QIcon(":/module/generic");
    if (!d->rootDir.isEmpty()) {
        const auto iconExts = QStringList() << ".svg"
                                            << ".svgz"
                                            << ".png";
        for (const auto &iconExt : iconExts) {
            const auto iconFname = QDir(d->rootDir).filePath(id() + iconExt);
            if (QFileInfo::exists(iconFname)) {
                icon = QIcon(iconFname);
                break;
            }
        }
    }

    d->icon = icon;
}

/**
 * Relative luminance of a color (0 = black, 1 = white), as it is used for contrast calculations.
 */
static double relativeLuminance(const QColor &color)
{
    const auto linear = [](double channel) {
        return channel <= 0.04045 ? channel / 12.92 : std::pow((channel + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * linear(color.redF()) + 0.7152 * linear(color.greenF()) + 0.0722 * linear(color.blueF());
}

QColor ModuleInfo::color() const
{
    // The color is the main hue of the icon in a moderate tone: it has to be visible on dark
    // and on white backgrounds, and should not draw more attention than the module itself.
    constexpr int HUE_BINS = 24;
    constexpr double MIN_CHROMA = 0.15;         // below this, a pixel is gray, black or white to us
    constexpr double MIN_COLORED_SHARE = 0.012; // an icon with less color than this is a gray one
    constexpr double HUE_REACH = 75;            // degrees around the main hue that add to the color
    constexpr double MIN_SATURATION = 0.30;
    constexpr double MAX_SATURATION = 0.70;
    constexpr double MIN_LUMINANCE = 0.10;
    constexpr double MAX_LUMINANCE = 0.27;
    const QColor neutral(128, 128, 128);

    const auto img = icon().pixmap(32, 32).toImage().convertToFormat(QImage::Format_ARGB32);

    // how much color the icon has of every hue, vivid pixels count more than pale or dark ones
    struct Colored {
        QColor color;
        double chroma;
    };
    std::vector<Colored> colored;
    std::array<double, HUE_BINS> hueWeights{};
    int pixelCount = 0;
    for (int y = 0; y < img.height(); y++) {
        for (int x = 0; x < img.width(); x++) {
            const auto c = img.pixelColor(x, y);
            if (c.alpha() < 100)
                continue;
            pixelCount++;

            // the hue is -1 for achromatic colors
            const double chroma = c.hsvSaturationF() * c.valueF();
            if (c.hsvHue() < 0 || chroma < MIN_CHROMA)
                continue;
            colored.push_back({c, chroma});
            hueWeights[c.hsvHue() * HUE_BINS / 360] += chroma;
        }
    }

    // The hue with the most color wins, together with its neighbors. Averaging over
    // all hues instead would give a color that the icon does not even have.
    int mainBin = 0;
    double mainWeight = 0;
    for (int i = 0; i < HUE_BINS; i++) {
        const double weight = hueWeights[(i + HUE_BINS - 1) % HUE_BINS] + 2 * hueWeights[i]
                              + hueWeights[(i + 1) % HUE_BINS];
        if (weight > mainWeight) {
            mainWeight = weight;
            mainBin = i;
        }
    }
    if (mainWeight / 2 < pixelCount * MIN_COLORED_SHARE)
        return neutral;

    // Mean of the pixels around the main hue. Related hues further away are mixed in with less
    // weight, which gives modules with similar icons colors that can still be told apart.
    const double mainHue = (mainBin + 0.5) * 360.0 / HUE_BINS;
    double hueX = 0;
    double hueY = 0;
    double saturation = 0;
    double luminance = 0;
    double totalWeight = 0;
    for (const auto &[c, chroma] : colored) {
        const double distance = std::abs(std::remainder(c.hsvHue() - mainHue, 360.0));
        const double weight = chroma * std::max(0.0, 1.0 - distance / HUE_REACH);

        // hues are angles and need a circular mean
        const double hueRad = c.hsvHue() * M_PI / 180.0;
        hueX += std::cos(hueRad) * weight;
        hueY += std::sin(hueRad) * weight;
        saturation += c.hslSaturationF() * weight;
        luminance += relativeLuminance(c) * weight;
        totalWeight += weight;
    }
    if (totalWeight == 0)
        return neutral;

    const double hue = std::fmod(std::atan2(hueY, hueX) / (2 * M_PI) + 1.0, 1.0);
    saturation = std::clamp(saturation / totalWeight, MIN_SATURATION, MAX_SATURATION);
    luminance = std::clamp(luminance / totalWeight, MIN_LUMINANCE, MAX_LUMINANCE);

    // Yellow is much brighter than blue at the same lightness, so the lightness is
    // searched for the luminance we want instead of being set directly.
    QColor color;
    double darker = 0.0;
    double lighter = 1.0;
    for (int i = 0; i < 12; i++) {
        const double lightness = (darker + lighter) / 2;
        color = QColor::fromHslF(hue, saturation, lightness);
        if (relativeLuminance(color) < luminance)
            darker = lightness;
        else
            lighter = lightness;
    }
    return color;
}

ModuleCategories ModuleInfo::categories() const
{
    return ModuleCategory::NONE;
}

QString ModuleInfo::storageGroupName() const
{
    return QString();
}

bool ModuleInfo::singleton() const
{
    return false;
}

int ModuleInfo::count() const
{
    return d->count;
}

QString ModuleInfo::rootDir() const
{
    return d->rootDir;
}

void ModuleInfo::setCount(int count)
{
    d->count = count;
}

void ModuleInfo::setRootDir(const QString &dir)
{
    d->rootDir = dir;
    refreshIcon();
}

class VarStreamInputPort::Private
{
public:
    Private() {}
    ~Private() {}

    QString id;
    QString title;
    AbstractModule *owner;
    StreamOutputPort *outPort;
};

VarStreamInputPort::VarStreamInputPort(AbstractModule *owner, const QString &id, const QString &title)
    : d(new VarStreamInputPort::Private)
{
    d->id = id;
    d->title = title;
    d->owner = owner;
    d->outPort = nullptr;
}

VarStreamInputPort::~VarStreamInputPort()
{
    resetSubscription();
}

bool VarStreamInputPort::hasSubscription() const
{
    return m_sub.has_value();
}

void VarStreamInputPort::setSubscription(StreamOutputPort *src, std::shared_ptr<VariantStreamSubscription> sub)
{
    d->outPort = src;
    if (sub && sub->dataTypeId() != dataTypeId())
        sub = wrapSubscriptionForType(sub, dataTypeId());
    m_sub = sub;
    src->addSubscriberPort(this);

    d->owner->inputPortConnected(this);

    // signal interested parties as the input module that new
    // ports were connected
    emit d->owner->portsConnected(this, src);
}

void VarStreamInputPort::resetSubscription()
{
    if (d->outPort != nullptr)
        d->outPort->removeSubscriberPort(this);
    if (m_sub.has_value())
        (*m_sub)->unsubscribe();
    m_sub.reset();
    d->outPort = nullptr;
}

StreamOutputPort *VarStreamInputPort::outPort() const
{
    if (hasSubscription())
        return d->outPort;
    return nullptr;
}

std::shared_ptr<VariantStreamSubscription> VarStreamInputPort::subscriptionVar()
{
    auto sub = m_sub.value();
    if (sub == nullptr) {
        qCritical().noquote()
            << "Tried to obtain variant subscription from a port that was not subscribed to anything.";
    }
    return sub;
}

bool VarStreamInputPort::isDormant() const
{
    if (hasSubscription())
        return d->outPort->isDormant();
    return true;
}

QString VarStreamInputPort::id() const
{
    return d->id;
}

QString VarStreamInputPort::title() const
{
    return d->title;
}

void VarStreamInputPort::setTitle(const QString &title)
{
    d->title = title;
}

PortDirection VarStreamInputPort::direction() const
{
    return PortDirection::INPUT;
}

AbstractModule *VarStreamInputPort::owner() const
{
    return d->owner;
}

class StreamOutputPort::Private
{
public:
    Private() = default;
    ~Private() = default;

    QString id;
    QString title;
    std::shared_ptr<VariantDataStream> stream;
    AbstractModule *owner;
    QList<VarStreamInputPort *> subscriberPorts;
};

StreamOutputPort::StreamOutputPort(
    AbstractModule *owner,
    const QString &id,
    const QString &title,
    std::shared_ptr<VariantDataStream> stream)
    : d(new StreamOutputPort::Private)
{
    d->id = id;
    d->title = title;
    d->owner = owner;
    d->stream = stream;
}

StreamOutputPort::~StreamOutputPort() {}

bool StreamOutputPort::canSubscribe(const QString &typeName)
{
    if (typeName == d->stream->dataTypeName())
        return true;
    const int toId = BaseDataType::typeIdFromString(typeName.toStdString());
    return checkStreamTypesCompatible(d->stream->dataTypeId(), toId);
}

int StreamOutputPort::dataTypeId() const
{
    return d->stream->dataTypeId();
}

QString StreamOutputPort::dataTypeName() const
{
    return d->stream->dataTypeName();
}

std::shared_ptr<VariantDataStream> StreamOutputPort::streamVar()
{
    return d->stream;
}

std::shared_ptr<VariantStreamSubscription> StreamOutputPort::subscribe()
{
    return d->stream->subscribeVar();
}

void StreamOutputPort::setDormant(bool dormant)
{
    d->stream->setDormant(dormant);
}

bool StreamOutputPort::isDormant() const
{
    return d->stream->isDormant();
}

void StreamOutputPort::stopStream()
{
    if (d->stream->isActive())
        d->stream->stop();
}

void StreamOutputPort::startStream()
{
    if (!d->stream->isDormant())
        d->stream->start();
}

QString StreamOutputPort::id() const
{
    return d->id;
}

QString StreamOutputPort::title() const
{
    return d->title;
}

void StreamOutputPort::setTitle(const QString &title)
{
    d->title = title;
}

PortDirection StreamOutputPort::direction() const
{
    return PortDirection::OUTPUT;
}

AbstractModule *StreamOutputPort::owner() const
{
    return d->owner;
}

QList<VarStreamInputPort *> StreamOutputPort::subscriberPorts() const
{
    return d->subscriberPorts;
}

void StreamOutputPort::addSubscriberPort(VarStreamInputPort *inPort)
{
    d->subscriberPorts.append(inPort);
}

void StreamOutputPort::removeSubscriberPort(VarStreamInputPort *inPort)
{
    d->subscriberPorts.removeOne(inPort);
}

VarStreamInputPort *Syntalos::newInputPortForType(
    int typeId,
    AbstractModule *mod,
    const QString &id,
    const QString &title = QString())
{
    VarStreamInputPort *result = nullptr;
    forEachStreamType([&](auto tag) {
        using T = typename decltype(tag)::type;
        if (T::staticTypeId() != typeId)
            return false;
        result = new StreamInputPort<T>(mod, id, title);
        return true;
    });
    if (!result)
        LOG_CRITICAL(logRoot, "Unable to create input port for unknown type ID {}", typeId);
    return result;
}

VariantDataStream *Syntalos::newStreamForType(int typeId)
{
    VariantDataStream *result = nullptr;
    forEachStreamType([&](auto tag) {
        using T = typename decltype(tag)::type;
        if (T::staticTypeId() != typeId)
            return false;
        result = new DataStream<T>();
        return true;
    });
    if (!result)
        LOG_CRITICAL(logRoot, "Unable to create data stream for unknown type ID {}", typeId);
    return result;
}

QString Syntalos::driverKindToString(ModuleDriverKind kind)
{
    switch (kind) {
    case ModuleDriverKind::NONE:
        return QStringLiteral("main-thread");
    case ModuleDriverKind::THREAD_DEDICATED:
        return QStringLiteral("thread-dedicated");
    case ModuleDriverKind::EVENTS_DEDICATED:
        return QStringLiteral("events-dedicated");
    case ModuleDriverKind::EVENTS_SHARED:
        return QStringLiteral("events-shared");
    }
    return QStringLiteral("unknown");
}

QString Syntalos::toString(ModuleCategory category)
{
    switch (category) {
    case ModuleCategory::SYNTALOS_DEV:
        return "sydevel";
    case ModuleCategory::EXAMPLES:
        return "examples";
    case ModuleCategory::DEVICES:
        return "devices";
    case ModuleCategory::GENERATORS:
        return "generators";
    case ModuleCategory::SCRIPTING:
        return "scripting";
    case ModuleCategory::DISPLAY:
        return "display";
    case ModuleCategory::WRITERS:
        return "writers";
    case ModuleCategory::PROCESSING:
        return "processing";
    default:
        return "none";
    }
}

ModuleCategory Syntalos::moduleCategoryFromString(const QString &categoryStr)
{
    static const QMap<QString, ModuleCategory> categoryMap = {
        {"none",       ModuleCategory::NONE        },
        {"sydevel",    ModuleCategory::SYNTALOS_DEV},
        {"example",    ModuleCategory::EXAMPLES    },
        {"device",     ModuleCategory::DEVICES     },
        {"generator",  ModuleCategory::GENERATORS  },
        {"scripting",  ModuleCategory::SCRIPTING   },
        {"display",    ModuleCategory::DISPLAY     },
        {"writers",    ModuleCategory::WRITERS     },
        {"processing", ModuleCategory::PROCESSING  }
    };

    return categoryMap.value(categoryStr, ModuleCategory::NONE);
}

ModuleCategories Syntalos::moduleCategoriesFromVariant(const QVariant &value)
{
    if (value.typeId() == QMetaType::QString)
        return moduleCategoryFromString(value.toString());

    if (value.canConvert<QVariantList>()) {
        ModuleCategories categories = ModuleCategory::NONE;
        for (const auto &item : value.toList())
            categories |= moduleCategoryFromString(item.toString());
        return categories;
    }

    return ModuleCategory::NONE;
}

class AbstractModule::Private
{
public:
    Private()
        : state(ModuleState::INITIALIZING),
          id(QString()),
          name(QString()),
          modIndex(-1),
          realtimeApproved(false),
          simpleStorageNames(true),
          initialized(false)
    {
    }
    ~Private() {}

    std::atomic<ModuleState> state;
    QString id;
    QString name;
    QVariantHash runStatistics;
    int modIndex;
    uint potentialNoaffinityCPUCount;
    int defaultRealtimePriority;
    int defaultThreadNiceness;
    bool realtimeApproved;

    QList<QPair<QWidget *, bool>> displayWindows;
    QList<QPair<QWidget *, bool>> settingsWindows;

    bool simpleStorageNames;
    std::shared_ptr<EDLGroup> rootDataGroup;
    std::shared_ptr<EDLDataset> defaultDataset;

    bool initialized;

    ModuleModifiers modifiers;

    // Worker thread components
    std::unique_ptr<detail::WorkerHolderBase> worker;
    std::atomic_bool workerActive{false};
    std::atomic_bool workerParked{false}; // the worker thread waits (or is about to wait) for the start signal
    bool workerStartPhase{false};         // the engine is calling start() on this module
    OptionalWaitCondition *workerStartCondition{nullptr};
};

static constexpr std::string SY_ANON_MOD_LOGGER_NAME = "mod.new";

AbstractModule::AbstractModule(const ModuleInfo *info, QObject *parent)
    : QObject(parent),
      m_running(false),
      d(new AbstractModule::Private)
{
    // Make a dummy logger immediately available
    // (we will get a proper one once the Engine has called setIdentity() on us).
    m_log = getLogger(SY_ANON_MOD_LOGGER_NAME);

    if (info != nullptr) {
        d->id = info->id();
        d->name = info->name();
    }

    d->id = d->id.isEmpty() ? QStringLiteral("unknown") : d->id;
    d->name = d->name.isEmpty() ? QStringLiteral("New Module") : d->name;

    d->modifiers = ModuleModifier::ENABLED | ModuleModifier::STOP_ON_FAILURE;
}

AbstractModule::AbstractModule(QObject *parent)
    : AbstractModule(nullptr, parent)
{
}

AbstractModule::~AbstractModule()
{
    // delete windows if we own them
    for (auto &wp : d->displayWindows) {
        if (wp.second)
            delete wp.first;
    }
    for (auto &wp : d->settingsWindows) {
        if (wp.second)
            delete wp.first;
    }

    // if we don't use a generic logger, delete our specific one
    if (d->modIndex >= 0 && m_log->get_logger_name() != SY_ANON_MOD_LOGGER_NAME)
        removeLogger(m_log);
}

ModuleState AbstractModule::state() const
{
    return d->state;
}

void AbstractModule::setStateDormant()
{
    // this may be called by any thread, so the state must not change between check and update
    auto expected = d->state.load();
    do {
        if (expected == ModuleState::RUNNING || expected == ModuleState::INITIALIZING)
            return;
    } while (!d->state.compare_exchange_weak(expected, ModuleState::DORMANT));
    Q_EMIT stateChanged(ModuleState::DORMANT);
}

void AbstractModule::setStateReady()
{
    auto expected = ModuleState::PREPARING;
    if (d->state.compare_exchange_strong(expected, ModuleState::READY))
        Q_EMIT stateChanged(ModuleState::READY);
}

QString AbstractModule::id() const
{
    return d->id;
}

int AbstractModule::index() const
{
    return d->modIndex;
}

QString AbstractModule::name() const
{
    return d->name;
}

void AbstractModule::setName(const QString &name)
{
    d->name = simplifyStrForModuleName(name);
    updateCommonStreamMetadata();
    Q_EMIT nameChanged(d->name);
}

ModuleDriverKind AbstractModule::driver() const
{
    return ModuleDriverKind::NONE;
}

ModuleFeatures AbstractModule::features() const
{
    return ModuleFeature::SHOW_DISPLAY | ModuleFeature::SHOW_SETTINGS;
}

void AbstractModule::updateCommonStreamMetadata()
{
    for (auto &oport : outPorts()) {
        oport->streamVar()->setCommonMetadata(d->id, d->name, oport->title());
    }
}

std::expected<void, QString> AbstractModule::initialize()
{
    assert(!initialized());
    setInitialized();
    return {};
}

void AbstractModule::start()
{
    m_running = true;
    setState(ModuleState::RUNNING);
}

void AbstractModule::runWorker(OptionalWaitCondition *startWaitCondition)
{
    auto worker = d->worker.get();
    if (worker == nullptr || !worker->isThreadWorker()) {
        // prevent the engine from waiting forever on a threaded module which has no work for this run
        startWaitCondition->wait(this);
        return;
    }

    d->workerStartCondition = startWaitCondition;
    d->workerParked = false;
    const auto res = worker->run();
    d->workerStartCondition = nullptr;
    if (!res.has_value())
        raiseError(res.error());
}

void AbstractModule::workerWaitForStart()
{
    if (d->workerStartCondition == nullptr)
        return;

    // from here on the worker thread does not touch the worker until it is released, which
    // is what allows the module to modify it in start()
    d->workerParked = true;
    d->workerStartCondition->wait(this);
}

detail::WorkerHolderBase *AbstractModule::workerHolder() const
{
    return d->worker.get();
}

void AbstractModule::bindWorkerContext(WorkerContext &ctx)
{
    ctx.m_mod = this;
    ctx.m_running = &m_running;
    ctx.m_modName = d->name;
    ctx.log = m_log;
    ctx.timer = m_syTimer;
}

void AbstractModule::setWorkerHolder(std::unique_ptr<detail::WorkerHolderBase> holder)
{
    if (d->workerActive) {
        LOG_CRITICAL(m_log, "Module {} tried to replace its worker while it was running. This is a bug.", name());
        return;
    }
    d->worker = std::move(holder);
    d->workerParked = false;
}

bool AbstractModule::hasWorker() const
{
    return d->worker != nullptr;
}

bool AbstractModule::workerFinished() const
{
    return !d->workerActive;
}

bool AbstractModule::workerModifiable() const
{
    // nothing runs the worker yet (or anymore)
    if (!d->workerActive)
        return true;
    if (!d->workerStartPhase || d->worker == nullptr)
        return false;

    // event callbacks only run once the start signal was given, a thread has to be waiting for it
    return !d->worker->isThreadWorker() || d->workerParked;
}

void AbstractModule::setWorkerStartPhase(bool startPhase)
{
    d->workerStartPhase = startPhase;
}

void AbstractModule::setWorkerActive(bool active)
{
    d->workerActive = active;
}

void AbstractModule::preStop()
{
    /* do nothing */
}

void AbstractModule::processUiEvents()
{
    /* do nothing */
}

void AbstractModule::stop()
{
    m_running = false;
    if (d->state != ModuleState::ERROR)
        setState(ModuleState::IDLE);
}

void AbstractModule::finalize()
{
    /* do nothing */
}

void AbstractModule::showDisplayUi()
{
    const bool onlyOne = d->displayWindows.size() == 1;
    for (auto const &wp : d->displayWindows) {
        if (onlyOne)
            wp.first->setWindowTitle(name());

        // defer via queued connection - see showSettingsUi() for the rationale
        auto w = wp.first;
        QMetaObject::invokeMethod(
            w,
            [w]() {
                w->show();
                w->raise();
                w->activateWindow();
#ifdef SY_PREFER_WAYLAND
                // Ensure a WindowPositioner exists so the window's zone position
                // is tracked and available for serializeDisplayUiGeometry().
                if (auto wnd = w->windowHandle()) {
                    if (!wnd->findChild<Winpos::WindowPositioner *>())
                        new Winpos::WindowPositioner(wnd, wnd);
                }
#endif
            },
            Qt::QueuedConnection);
    }
}

bool AbstractModule::isDisplayUiVisible()
{
    for (auto const &wp : d->displayWindows) {
        if (wp.first->isVisible())
            return true;
    }
    return false;
}

void AbstractModule::showSettingsUi()
{
    const bool onlyOne = d->settingsWindows.size() == 1;
    for (auto const &wp : d->settingsWindows) {
        if (onlyOne)
            wp.first->setWindowTitle(QStringLiteral("%1 – Settings").arg(name()));

        // The deferred show() (via Qt::QueuedConnection) avoids triggering
        // synchronous X11/GLX operations (native window + GL context creation) from
        // within xcbSourceDispatch's call chain. If show() were called directly here
        // while Qt's event dispatcher is mid-dispatch, xcb_wait_for_special_event
        // would take a poll() path on the raw XCB socket that can miss a DRI3
        // response already consumed by QXcbEventQueue, causing an indefinite stall.
        // Deferring to the next event loop iteration ensures QXcbEventQueue is
        // quiescent and the DRI3 handshake completes safely.
        auto w = wp.first;

        // Determine whether an initial position is needed. If the window has
        // been shown before and already carries a positioner with a known
        // position, we leave it where the user last placed it.
#ifdef SY_PREFER_WAYLAND
        bool needsInitialPos = true;
        if (const auto wnd = w->windowHandle()) {
            if (const auto ph = wnd->findChild<Winpos::WindowPositioner *>())
                needsInitialPos = ph->position().isNull();
        }
#else
        const bool needsInitialPos = w->pos().isNull();
#endif

        // Capture cursor position NOW while the cursor is inside the flow-graph
        // view the user just interacted with.
        // On X11: QCursor::pos() is a true global coordinate; subtract the screen
        //   origin to get zone-relative coords for WindowPositioner::move().
        // On Wayland: QCursor::pos() is surface-relative (Qt does not know the
        //   window's absolute position on Wayland).
        //   The main window creates a WindowPositioner in showEvent() so its zone
        //   position is already confirmed by the time any module double-clicks.
        QPoint cursorPos = QCursor::pos(); // global on X11, surface-relative on Wayland
#ifdef SY_PREFER_WAYLAND
        if (QGuiApplication::platformName() == QLatin1String("wayland")) {
            // Prefer the zone-aware conversion via the focused window's positioner.
            const auto refWnd = QGuiApplication::focusWindow();
            const auto refPh = refWnd ? refWnd->findChild<Winpos::WindowPositioner *>() : nullptr;
            const auto zp = refPh ? refPh->cursorPosition() : QPoint{};
            cursorPos = zp.isNull() ? QCursor::pos() : zp;
        } else {
            // X11: subtract screen origin to produce zone-relative coords.
            auto cs = QGuiApplication::screenAt(cursorPos);
            if (!cs)
                cs = QGuiApplication::primaryScreen();
            if (cs)
                cursorPos -= cs->availableGeometry().topLeft();
        }
#endif

        QMetaObject::invokeMethod(
            w,
            [w, needsInitialPos, cursorPos]() {
                w->show();
#ifdef SY_PREFER_WAYLAND
                auto wnd = w->windowHandle();
                auto posHelper = wnd ? wnd->findChild<Winpos::WindowPositioner *>() : nullptr;
                if (wnd && !posHelper)
                    posHelper = new Winpos::WindowPositioner(wnd, wnd);
                if (posHelper) {
                    if (needsInitialPos) {
                        // First show: center vertically on the cursor.
                        // cursorPos is zone-relative (screen origin subtracted above).
                        // height() is valid here; show() has triggered the layout pass.
                        auto pos = cursorPos;
                        pos.setY(pos.y() - (w->height() / 2));
                        posHelper->move(pos);
                    } else {
                        // Re-show: restore the last compositor-confirmed position.
                        // On Wayland the surface is destroyed on hide() and recreated
                        // on show(), so the compositor would otherwise reassign a new
                        // default placement. Calling move() here queues the saved
                        // position as pendingPosition; WindowPositioner applies it in
                        // initializeWayland() once the surface role is created.
                        posHelper->move(posHelper->position());
                    }
                }
#else
                if (needsInitialPos) {
                    // First show only: on X11 without Winpos, Qt retains the widget
                    // position across hide()/show() cycles so we only need to set it
                    // the very first time.  cursorPos is in global screen coordinates.
                    auto pos = cursorPos;
                    pos.setY(pos.y() - (w->height() / 2));
                    w->move(pos);
                }
#endif
                // raise() is a no-op on Wayland, but activate does bring
                // the window to the front if it was hidden on most Wayland
                // compositors... On X11, raise() is enough, but activating
                // the window too does not hurt and is what the user expects.
                w->raise();
                w->activateWindow();
            },
            Qt::QueuedConnection);
    }
}

bool AbstractModule::isSettingsUiVisible()
{
    for (auto const &wp : d->settingsWindows) {
        if (wp.first->isVisible())
            return true;
    }
    return false;
}

void AbstractModule::hideDisplayUi()
{
    for (auto const &wp : d->displayWindows)
        wp.first->hide();
}

void AbstractModule::hideSettingsUi()
{
    for (auto const &wp : d->settingsWindows)
        wp.first->hide();
}

void AbstractModule::serializeSettings(const QString &, QVariantHash &, QByteArray &)
{
    /* do nothing */
}

bool AbstractModule::loadSettings(const QString &, const QVariantHash &, const QByteArray &)
{
    return true;
}

void AbstractModule::inputPortConnected(VarStreamInputPort *)
{
    /* do nothing */
}

void AbstractModule::updateStartWaitCondition(OptionalWaitCondition *)
{
    /* do nothing */
}

QVariantHash AbstractModule::runStatistics() const
{
    return d->runStatistics;
}

void AbstractModule::clearRunStatistics()
{
    d->runStatistics.clear();
}

void AbstractModule::setRunStatistic(const QString &key, const QVariant &value)
{
    d->runStatistics.insert(key, value);
}

QString AbstractModule::moduleRootDir() const
{
    auto moduleDir = QStringLiteral("%1/../modules/%2").arg(QCoreApplication::applicationDirPath(), id());
    QFileInfo checkModDir(moduleDir);
    if (moduleDir.startsWith("/usr/") || !checkModDir.exists())
        moduleDir = QStringLiteral("%1/%2").arg(SY_MODULESDIR, id());
    const auto origModuleDir = moduleDir;
    QFileInfo fi(moduleDir);
    moduleDir = fi.canonicalFilePath();

    return moduleDir.isEmpty() ? origModuleDir : moduleDir;
}

int AbstractModule::eventsMaxModulesPerThread() const
{
    return -1;
}

void AbstractModule::clearInPorts()
{
    m_inPorts.clear();
    emit portConfigurationUpdated();
}

void AbstractModule::clearOutPorts()
{
    m_outPorts.clear();
    emit portConfigurationUpdated();
}

void AbstractModule::removeInPortById(const QString &id)
{
    m_inPorts.remove(id);
    emit portConfigurationUpdated();
}

void AbstractModule::removeOutPortById(const QString &id)
{
    m_outPorts.remove(id);
    emit portConfigurationUpdated();
}

QList<std::shared_ptr<VarStreamInputPort>> AbstractModule::inPorts() const
{
    return m_inPorts.values();
}

QList<std::shared_ptr<StreamOutputPort>> AbstractModule::outPorts() const
{
    return m_outPorts.values();
}

std::shared_ptr<VarStreamInputPort> AbstractModule::inPortById(const QString &id) const
{
    return m_inPorts.value(id);
}

std::shared_ptr<StreamOutputPort> AbstractModule::outPortById(const QString &id) const
{
    return m_outPorts.value(id);
}

bool AbstractModule::makeDirectory(const QString &dir)
{
    if (!QDir().mkpath(dir)) {
        raiseError(QStringLiteral("Unable to create directory '%1'.").arg(dir));
        return false;
    }

    return true;
}

void AbstractModule::appProcessEvents()
{
    qApp->processEvents();
}

QString AbstractModule::datasetNameSuggestion(bool lowercase) const
{
    auto rawName = name();
    if (lowercase)
        rawName = rawName.toLower();

    // lowercase the name in case the "simpleStorageNames" option is set
    const auto datasetName = simplifyStrForFileBasename(rawName, d->simpleStorageNames);

    // this check should never fail, the dataset name should never consist only
    // of unsuitable characters - but just in ase it does, we safeguard against that
    if (datasetName.isEmpty())
        return createRandomString(8);
    return datasetName;
}

QString AbstractModule::datasetNameFromSubMetadata(const MetaStringMap &subMetadata) const
{
    const auto SrcModNameKey = CommonMetadataKeyMap->value(CommonMetadataKey::SrcModName);
    const auto DataNameProposalKey = CommonMetadataKeyMap->value(CommonMetadataKey::DataNameProposal);

    const auto srcModName = QString::fromStdString(subMetadata.valueOr<std::string>(SrcModNameKey, {}));

    auto dataName = QString::fromStdString(subMetadata.valueOr<std::string>(DataNameProposalKey, {}));
    if (dataName.isEmpty()) {
        dataName = srcModName.isEmpty() ? datasetNameSuggestion() : srcModName;
    } else {
        if (dataName.contains('/')) {
            const auto parts = qStringSplitLimit(dataName, '/', 1);
            dataName = parts[0];
        } else {
            dataName = srcModName;
        }
    }

    if (dataName.isEmpty())
        dataName = datasetNameSuggestion();
    else if (d->simpleStorageNames)
        dataName = simplifyStrForFileBasename(dataName, true);

    return dataName;
}

QString AbstractModule::dataBasenameFromSubMetadata(const MetaStringMap &subMetadata, const QString &defaultName)
{
    auto dataName = qstr(
        subMetadata.valueOr<std::string>(CommonMetadataKeyMap->value(CommonMetadataKey::DataNameProposal), ""));
    if (dataName.contains('/')) {
        const auto parts = qStringSplitLimit(dataName, '/', 1);
        dataName = parts[1];
    } else {
        dataName = defaultName;
    }

    if (dataName.isEmpty())
        dataName = defaultName;
    if (d->simpleStorageNames)
        dataName = simplifyStrForFileBasename(dataName, true);

    return dataName;
}

std::string AbstractModule::dataBasenameFromSubMetadata(
    const MetaStringMap &subMetadata,
    const std::string &defaultName)
{
    return dataBasenameFromSubMetadata(subMetadata, QString::fromStdString(defaultName)).toStdString();
}

QString AbstractModule::datasetNameFromParameters(const QString &preferredName, const MetaStringMap &subMetadata) const
{
    QString datasetName;

    // if we have subscription metadata, try to use that data to determine the
    // data set name
    if (!subMetadata.empty()) {
        datasetName = datasetNameFromSubMetadata(subMetadata);
    }

    // attempt to use the preferred name (if we have one, and don't already have a dataset name from subscription
    // metadata)
    if (datasetName.isEmpty() && !preferredName.isEmpty())
        datasetName = simplifyStrForFileBasename(preferredName, d->simpleStorageNames);

    // just set our module name if we still have no data set name
    if (datasetName.isEmpty())
        datasetName = datasetNameSuggestion();

    return datasetName;
}

std::shared_ptr<EDLDataset> AbstractModule::createDefaultDataset(
    const QString &preferredName,
    const MetaStringMap &subMetadata)
{
    if (d->defaultDataset.get() != nullptr)
        return d->defaultDataset;
    if (d->rootDataGroup.get() == nullptr) {
        qCritical().noquote().nospace()
            << "Module \"" << name() << "\" "
            << "tried to obtain its default dataset, but no root storage group has been set yet.";
        raiseError(
            "Module tried to obtain its default dataset before a storage group was set. This is a programming error in "
            "the module.");
        return nullptr;
    }

    d->defaultDataset = createDatasetInGroup(d->rootDataGroup, preferredName, subMetadata);
    return d->defaultDataset;
}

std::shared_ptr<EDLDataset> AbstractModule::createDatasetInGroup(
    std::shared_ptr<EDLGroup> group,
    const QString &preferredName,
    const MetaStringMap &subMetadata)
{
    const auto datasetName = datasetNameFromParameters(preferredName, subMetadata);

    // check if the dataset already exists
    auto dset = group->datasetByName(datasetName.toStdString(), EDLCreateFlag::MUST_CREATE).value_or(nullptr);
    if (dset == nullptr || (dset != nullptr && !dset->isEmpty())) {
        const auto dsetInfo = group == d->rootDataGroup
                                  ? QStringLiteral("'%1'").arg(datasetName)
                                  : QStringLiteral("'%1' in '%2'").arg(datasetName, qstr(group->name()));
        raiseError(QStringLiteral(
                       "Tried to use dataset %1 for storage, but the dataset was already in use. "
                       "Please ensure unique names for data storage!")
                       .arg(dsetInfo));

        return nullptr;
    }

    return dset;
}

std::shared_ptr<EDLDataset> AbstractModule::createDefaultDataset(
    const std::string &preferredName,
    const MetaStringMap &subMetadata)
{
    return createDefaultDataset(QString::fromStdString(preferredName), subMetadata);
}

std::shared_ptr<EDLDataset> AbstractModule::createDatasetInGroup(
    std::shared_ptr<EDLGroup> group,
    const std::string &preferredName,
    const MetaStringMap &subMetadata)
{
    return createDatasetInGroup(group, QString::fromStdString(preferredName), subMetadata);
}

std::shared_ptr<EDLDataset> AbstractModule::getDefaultDataset()
{
    return d->defaultDataset;
}

std::shared_ptr<EDLGroup> AbstractModule::createStorageGroup(const QString &groupName)
{
    if (d->rootDataGroup.get() == nullptr) {
        qCritical().noquote() << "Module" << name()
                              << "tried to create a new storage group, but no root storage group has been set yet.";
        return nullptr;
    }

    return d->rootDataGroup->groupByName(groupName.toStdString(), EDLCreateFlag::CREATE_OR_OPEN).value_or(nullptr);
}

QWidget *AbstractModule::addDisplayWindow(QWidget *window, bool owned)
{
    d->displayWindows.append(qMakePair(window, owned));
    return window;
}

QWidget *AbstractModule::addSettingsWindow(QWidget *window, bool owned)
{
    d->settingsWindows.append(qMakePair(window, owned));
    return window;
}

std::unique_ptr<FreqCounterSynchronizer> AbstractModule::initCounterSynchronizer(double frequencyHz)
{
    if ((d->state != ModuleState::PREPARING) && (d->state != ModuleState::READY) && (d->state != ModuleState::RUNNING))
        return nullptr;
    assert(frequencyHz > 0);

    auto synchronizer = std::make_unique<FreqCounterSynchronizer>(m_syTimer, name().toStdString(), frequencyHz);
    synchronizer->setNotifyCallbacks(
        [this](const std::string &id, const TimeSyncStrategies &strategies, const microseconds_t &tolerance) {
            Q_EMIT synchronizerDetailsChanged(id, strategies, tolerance);
        },
        [this](const std::string &id, const microseconds_t &currentOffset) {
            Q_EMIT synchronizerOffsetChanged(id, currentOffset);
        });

    return synchronizer;
}

std::unique_ptr<SecondaryClockSynchronizer> AbstractModule::initClockSynchronizer(double expectedFrequencyHz)
{
    if ((d->state != ModuleState::PREPARING) && (d->state != ModuleState::READY) && (d->state != ModuleState::RUNNING))
        return nullptr;

    auto synchronizer = std::make_unique<SecondaryClockSynchronizer>(m_syTimer, name().toStdString());
    if (expectedFrequencyHz > 0)
        synchronizer->setExpectedClockFrequencyHz(expectedFrequencyHz);

    synchronizer->setNotifyCallbacks(
        [this](const std::string &id, const TimeSyncStrategies &strategies, const microseconds_t &tolerance) {
            Q_EMIT synchronizerDetailsChanged(id, strategies, tolerance);
        },
        [this](const std::string &id, const microseconds_t &currentOffset) {
            Q_EMIT synchronizerOffsetChanged(id, currentOffset);
        });

    return synchronizer;
}

uint AbstractModule::potentialNoaffinityCPUCount() const
{
    return d->potentialNoaffinityCPUCount;
}

int AbstractModule::defaultRealtimePriority() const
{
    return d->defaultRealtimePriority;
}

int AbstractModule::defaultThreadNiceness() const
{
    return d->defaultThreadNiceness;
}

bool AbstractModule::isRealtimeApproved() const
{
    return d->realtimeApproved;
}

void AbstractModule::usbHotplugEvent(UsbHotplugEventKind kind)
{
    /* do nothing */
}

void AbstractModule::setInitialized()
{
    if (d->initialized)
        return;
    d->initialized = true;
    setState(ModuleState::IDLE);
}

bool AbstractModule::initialized() const
{
    return d->initialized;
}

QVariant AbstractModule::serializeDisplayUiGeometry() const
{
    QVariantHash obj;
    for (int i = 0; i < d->displayWindows.size(); i++) {
        const auto wp = d->displayWindows.at(i);

        QVariantHash info;
        info.insert("visible", wp.first->isVisible());
#ifdef SY_PREFER_WAYLAND
        if (auto wnd = wp.first->windowHandle()) {
            auto posHelper = wnd->findChild<Winpos::WindowPositioner *>();
            if (!posHelper)
                posHelper = new Winpos::WindowPositioner(wnd, wnd);
            info.insert("geometry", QString::fromUtf8(posHelper->saveGeometry().toBase64()));
        } else {
            info.insert("geometry", QString::fromUtf8(wp.first->saveGeometry().toBase64()));
        }
#else
        info.insert("geometry", QString::fromUtf8(wp.first->saveGeometry().toBase64()));
#endif

        const auto mw = qobject_cast<QMainWindow *>(wp.first);
        if (mw != nullptr)
            info.insert("state", QString::fromUtf8(mw->saveState().toBase64()));

        obj.insert(QString::number(i), info);
    }

    return obj;
}

void AbstractModule::restoreDisplayUiGeometry(const QVariant &var)
{
    const auto info = var.toHash();
    if (info.isEmpty())
        return;
    for (int i = 0; i < d->displayWindows.size(); i++) {
        const auto wp = d->displayWindows.at(i);

        auto winfo = info.value(QString::number(i)).toHash();
        if (winfo.isEmpty())
            continue;
        if (winfo.value("visible").toBool())
            wp.first->show();
        else
            wp.first->hide();

        const auto geomData = QByteArray::fromBase64(winfo.value("geometry").toString().toUtf8());
#ifdef SY_PREFER_WAYLAND
        if (auto wnd = wp.first->windowHandle()) {
            auto posHelper = wnd->findChild<Winpos::WindowPositioner *>();
            if (!posHelper)
                posHelper = new Winpos::WindowPositioner(wnd, wnd);
            posHelper->restoreGeometry(geomData);
        } else {
            wp.first->restoreGeometry(geomData);
        }
#else
        wp.first->restoreGeometry(geomData);
#endif

        const auto mw = qobject_cast<QMainWindow *>(wp.first);
        if (mw != nullptr) {
            const auto b64State = winfo.value("state").toString();
            mw->restoreState(QByteArray::fromBase64(b64State.toUtf8()));
        }
    }
}

void AbstractModule::setIdentity(const QString &id, int index)
{
    d->id = id;
    d->modIndex = index;

    // ensure the logger name matches the ID
    const auto expectedLogName = QStringLiteral("mod.%1-%2").arg(d->id).arg(d->modIndex);
    if (QString::fromStdString(m_log->get_logger_name()) != expectedLogName)
        m_log = getLogger(expectedLogName);
}

void AbstractModule::setState(ModuleState state)
{
    d->state = state;
    Q_EMIT stateChanged(state);
}

void AbstractModule::raiseError(const QString &message)
{
    // If there is multiple errors emitted, likely caused by the first one, we only bubble up the first one.
    // Errors may be raised by multiple threads at once, so only the one that switches the state wins.
    if (d->state.exchange(ModuleState::ERROR) == ModuleState::ERROR) {
        LOG_ERROR(m_log, "Not escalating subsequent error from '{}': {}", name(), message);
        return;
    }

    Q_EMIT stateChanged(ModuleState::ERROR);
    LOG_ERROR(m_log, "Error raised by '{}': {}", name(), message);
    Q_EMIT error(message);
}

void AbstractModule::raiseError(const std::string &message)
{
    raiseError(QString::fromStdString(message));
}

void AbstractModule::raiseError(const char *message)
{
    raiseError(QString::fromUtf8(message));
}

void AbstractModule::setSimpleStorageNames(bool enabled)
{
    d->simpleStorageNames = enabled;
}

std::shared_ptr<EDLGroup> AbstractModule::storageGroup() const
{
    return d->rootDataGroup;
}

void AbstractModule::setStorageGroup(std::shared_ptr<EDLGroup> edlGroup)
{
    d->defaultDataset.reset();
    d->rootDataGroup = edlGroup;
}

void AbstractModule::setPotentialNoaffinityCPUCount(uint coreN)
{
    d->potentialNoaffinityCPUCount = coreN;
}

void AbstractModule::setDefaultRTPriority(int prio)
{
    d->defaultRealtimePriority = prio;
}

void AbstractModule::setDefaultThreadNiceness(int nice)
{
    d->defaultThreadNiceness = nice;
}

void AbstractModule::setRealtimeApproved(bool approved)
{
    d->realtimeApproved = approved;
}

void AbstractModule::setStatusMessage(const QString &message)
{
    Q_EMIT statusMessage(message);
}

void AbstractModule::setStatusMessage(const std::string &message)
{
    setStatusMessage(QString::fromStdString(message));
}

void AbstractModule::setStatusMessage(const char *message)
{
    setStatusMessage(QString::fromUtf8(message));
}

void AbstractModule::setTimer(std::shared_ptr<SyncTimer> timer)
{
    m_syTimer = timer;
}

ModuleModifiers Syntalos::AbstractModule::modifiers() const
{
    return d->modifiers;
}

void Syntalos::AbstractModule::setModifiers(ModuleModifiers modifiers)
{
    d->modifiers = modifiers;
    Q_EMIT modifiersUpdated();
}
