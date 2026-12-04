/*
 * Copyright (C) 2019-2026 Matthias Klumpp <matthias@tenstral.net>
 * Copyright (C) 2003-2019, rncbc aka Rui Nuno Capela, qjackctl
 *
 * Licensed under the GNU General Public License Version 3
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the license, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "flowgraphview.h"

#include <QGraphicsScene>

#include <QGraphicsDropShadowEffect>

#include <QStyleOptionGraphicsItem>

#include <QRubberBand>
#include <QTransform>
#include <QUndoStack>

#include <QPainter>
#include <QPalette>

#include <QGraphicsProxyWidget>
#include <QLineEdit>

#include <QKeyEvent>
#include <QMouseEvent>
#include <QWheelEvent>

#include <cmath>

#include "moduleapi.h"
#include "utils/misc.h"
#include "utils/style.h"

//----------------------------------------------------------------------------
// FlowGraphItem

FlowGraphItem::FlowGraphItem(QGraphicsItem *parent)
    : QGraphicsPathItem(parent),
      m_marked(false),
      m_hilite(false)
{
    const QPalette pal;
    m_foreground = pal.buttonText().color();
    m_background = pal.button().color();
}

void FlowGraphItem::setForeground(const QColor &color)
{
    m_foreground = color;
}

const QColor &FlowGraphItem::foreground(void) const
{
    return m_foreground;
}

void FlowGraphItem::setBackground(const QColor &color)
{
    m_background = color;
}

const QColor &FlowGraphItem::background(void) const
{
    return m_background;
}

void FlowGraphItem::setMarked(bool marked)
{
    m_marked = marked;
}

bool FlowGraphItem::isMarked(void) const
{
    return m_marked;
}

void FlowGraphItem::setHighlight(bool hilite)
{
    m_hilite = hilite;

    QGraphicsPathItem::update();
}

bool FlowGraphItem::isHighlight(void) const
{
    return m_hilite;
}

/**
 * @brief Item-type hash (static)
 */
uint FlowGraphItem::itemType(const QByteArray &type_name)
{
    return qHash(type_name);
}

/**
 * @brief Rectangular editor extents (virtual)
 */
QRectF FlowGraphItem::editorRect(void) const
{
    return QRectF();
}

//----------------------------------------------------------------------------
// FlowGraphNodePort

// Two ports are connectable if their stream data types are equal or if one
// can be implicitly converted to the other. Direction is decided by the
// caller's other checks (portMode); compatibility is queried symmetrically
// so this helper is safe to call regardless of port order.
static bool portsHaveCompatibleStreamType(FlowGraphNodePort *a, FlowGraphNodePort *b)
{
    const int ta = a->streamPort()->dataTypeId();
    const int tb = b->streamPort()->dataTypeId();
    return checkStreamTypesCompatible(ta, tb) || checkStreamTypesCompatible(tb, ta);
}

FlowGraphNodePort::FlowGraphNodePort(FlowGraphNode *node)
    : FlowGraphItem(node),
      m_node(node),
      m_id(QString()),
      m_mode(FlowGraphItem::Mode::None),
      m_title(QString()),
      m_index(0),
      m_selectx(0),
      m_hilitex(0)
{
    QGraphicsPathItem::setZValue(+1);

    const QPalette pal;
    setForeground(pal.buttonText().color());
    setBackground(pal.button().color());

    m_text = new QGraphicsTextItem(this);

    QGraphicsPathItem::setFlag(QGraphicsItem::ItemIsSelectable);
    QGraphicsPathItem::setFlag(QGraphicsItem::ItemSendsScenePositionChanges);

    QGraphicsPathItem::setAcceptHoverEvents(true);

    QGraphicsPathItem::setToolTip(m_id);
    setPortTitle(m_title);
}

FlowGraphNodePort::FlowGraphNodePort(FlowGraphNode *node, std::shared_ptr<AbstractStreamPort> port)
    : FlowGraphNodePort(node)
{
    if (port->direction() == PortDirection::OUTPUT)
        m_mode = FlowGraphNode::Mode::Output;
    else if (port->direction() == PortDirection::INPUT)
        m_mode = FlowGraphNode::Mode::Input;
    m_id = port->id();
    m_title = port->title();
    if (m_title.isEmpty())
        m_title = port->id();
    setPortTitle(m_title);
    m_streamPort = port;

    QGraphicsPathItem::setToolTip(m_id);
}

FlowGraphNodePort::~FlowGraphNodePort(void)
{
    removeConnects();
}

FlowGraphNode *FlowGraphNodePort::portNode(void) const
{
    return m_node;
}

const QString &FlowGraphNodePort::portId(void) const
{
    return m_id;
}

void FlowGraphNodePort::setPortMode(FlowGraphItem::Mode mode)
{
    m_mode = mode;
}

FlowGraphItem::Mode FlowGraphNodePort::portMode(void) const
{
    return m_mode;
}

bool FlowGraphNodePort::isInput(void) const
{
    return (m_mode & Input);
}

bool FlowGraphNodePort::isOutput(void) const
{
    return (m_mode & Output);
}

uint FlowGraphNodePort::portType(void) const
{
    if (m_streamPort.get() == nullptr)
        return 0;
    return m_streamPort->dataTypeId();
}

void FlowGraphNodePort::setPortTitle(const QString &title)
{
    m_title = (title.isEmpty() ? m_id : title);

    m_text->setPlainText(m_title);

    QPainterPath path;
    const qreal radius = 6;

    if (isInput()) {
        const QRectF &rect = m_text->boundingRect().adjusted(-4, +2, 0, -2);
        const auto x = rect.x();
        const auto y = rect.y();
        const auto w = rect.width();
        const auto h = rect.height();
        const auto rxx2 = w * radius / 100;
        const auto ryy2 = h * radius / 100;

        path.arcMoveTo(x, y, rxx2, ryy2, 180);
        path.arcTo(x, y, rxx2, ryy2, 180, -90);
        path.arcTo(x + w - rxx2, y, rxx2, ryy2, 90, -90);
        path.arcTo(x + w - rxx2, y + h - ryy2, rxx2, ryy2, 0, -90);
        path.arcTo(x, y + h - ryy2, rxx2, ryy2, 270, -90);
        path.lineTo(rect.x() + 4, rect.y() + (rect.height() / 2));
        path.closeSubpath();
    } else if (isOutput()) {
        const QRectF &rect = m_text->boundingRect().adjusted(0, +2, 0, -2);
        const auto x = rect.x();
        const auto y = rect.y();
        const auto w = rect.width();
        const auto h = rect.height();
        const auto rxx2 = w * radius / 100;
        const auto ryy2 = h * radius / 100;

        path.arcMoveTo(x, y, rxx2, ryy2, 180);
        path.arcTo(x, y, rxx2, ryy2, 180, -90);
        path.arcTo(x + w - rxx2, y, rxx2, ryy2, 90, -90);
        path.lineTo(QPointF(rect.x() + rect.width() + 4, rect.y() + (rect.height() / 2)));
        path.arcTo(x + w - rxx2, y + h - ryy2, rxx2, ryy2, 0, -90);
        path.arcTo(x, y + h - ryy2, rxx2, ryy2, 270, -90);
        path.closeSubpath();
    } else {
        const QRectF &rect = m_text->boundingRect().adjusted(0, +2, 0, -2);
        path.addRoundedRect(rect, radius, radius);
    }
    QGraphicsPathItem::setPath(path);
}

const QString &FlowGraphNodePort::portTitle(void) const
{
    return m_title;
}

void FlowGraphNodePort::setPortIndex(int index)
{
    m_index = index;
}

int FlowGraphNodePort::portIndex(void) const
{
    return m_index;
}

std::shared_ptr<AbstractStreamPort> FlowGraphNodePort::streamPort()
{
    return m_streamPort;
}

QPointF FlowGraphNodePort::portPos(void) const
{
    QPointF pos = QGraphicsPathItem::scenePos();

    const QRectF &rect = QGraphicsPathItem::boundingRect();
    if (m_mode == Output)
        pos.setX(pos.x() + rect.width());
    pos.setY(pos.y() + rect.height() / 2);

    return pos;
}

bool FlowGraphNodePort::appendConnect(FlowGraphEdge *connect)
{
    // only permit one connection per input
    if (isInput() && m_connects.size() > 0)
        return false;

    m_connects.append(connect);
    return true;
}

void FlowGraphNodePort::removeConnect(FlowGraphEdge *connect)
{
    m_connects.removeAll(connect);
}

void FlowGraphNodePort::removeConnects(void)
{
    const auto connectsCopy = m_connects;
    for (FlowGraphEdge *connect : connectsCopy) {

        // let views know that we disconnected something
        for (auto view : scene()->views()) {
            auto fgView = qobject_cast<FlowGraphView *>(view);
            if (fgView == nullptr)
                continue;

            emit fgView->disconnected(connect->port1(), connect->port2());
        }

        if (connect->port1() == this)
            connect->setPort1(nullptr);
        if (connect->port2() == this)
            connect->setPort2(nullptr);

        delete connect;
    }

    m_connects.clear();
}

QList<FlowGraphEdge *> FlowGraphNodePort::connects() const
{
    return m_connects;
}

FlowGraphEdge *FlowGraphNodePort::findConnect(FlowGraphNodePort *port) const
{
    for (FlowGraphEdge *connect : std::as_const(m_connects)) {
        if (connect->port1() == port || connect->port2() == port)
            return connect;
    }

    return nullptr;
}

void FlowGraphNodePort::paint(QPainter *painter, const QStyleOptionGraphicsItem *option, QWidget *)
{
    const QPalette &pal = option->palette;

    if (QGraphicsPathItem::isSelected()) {
        m_text->setDefaultTextColor(pal.highlightedText().color());
        painter->setPen(pal.highlightedText().color());
        painter->setBrush(pal.highlight().color());
    } else {
        const QColor &foreground = FlowGraphItem::foreground();
        const QColor &background = FlowGraphItem::background();
        const bool is_dark = (background.value() < 128);
        m_text->setDefaultTextColor(is_dark ? foreground.lighter() : foreground.darker());
        if (FlowGraphItem::isHighlight() || QGraphicsPathItem::isUnderMouse()) {
            painter->setPen(foreground.lighter());
            painter->setBrush(background.lighter());
        } else {
            painter->setPen(foreground);
            painter->setBrush(background);
        }
    }

    painter->drawPath(QGraphicsPathItem::path());
}

QVariant FlowGraphNodePort::itemChange(GraphicsItemChange change, const QVariant &value)
{
    if (change == QGraphicsItem::ItemScenePositionHasChanged) {
        for (FlowGraphEdge *connect : std::as_const(m_connects)) {
            connect->updatePath();
        }
    } else if (change == QGraphicsItem::ItemSelectedHasChanged && m_selectx < 1) {
        const bool is_selected = value.toBool();
        setHighlightEx(is_selected);
        for (FlowGraphEdge *connect : std::as_const(m_connects))
            connect->setSelectedEx(this, is_selected);
    }

    return value;
}

/**
 * @brief Selection propagation
 */
void FlowGraphNodePort::setSelectedEx(bool is_selected)
{
    if (!is_selected) {
        for (FlowGraphEdge *connect : std::as_const(m_connects)) {
            if (connect->isSelected()) {
                setHighlightEx(true);
                return;
            }
        }
    }

    ++m_selectx;

    setHighlightEx(is_selected);

    if (QGraphicsPathItem::isSelected() != is_selected)
        QGraphicsPathItem::setSelected(is_selected);

    --m_selectx;
}

/**
 * @brief Highlighting propagation
 */
void FlowGraphNodePort::setHighlightEx(bool is_highlight)
{
    if (m_hilitex > 0)
        return;

    ++m_hilitex;

    FlowGraphItem::setHighlight(is_highlight);

    for (FlowGraphEdge *connect : std::as_const(m_connects))
        connect->setHighlightEx(this, is_highlight);

    --m_hilitex;
}

/**
 * @brief Special port-type color business
 */
void FlowGraphNodePort::updatePortTypeColors(FlowGraphView *canvas)
{
    if (canvas) {
        const QColor &color = canvas->portTypeColor(portType());
        if (color.isValid()) {
            const bool is_dark = (color.value() < 128);
            FlowGraphItem::setForeground(is_dark ? color.lighter(180) : color.darker());
            FlowGraphItem::setBackground(color);
            if (m_mode & Output) {
                for (FlowGraphEdge *connect : std::as_const(m_connects)) {
                    connect->updatePortTypeColors();
                    connect->update();
                }
            }
        }
    }
}

// Port sorting type.
FlowGraphNodePort::SortType FlowGraphNodePort::g_sort_type = FlowGraphNodePort::PortName;

void FlowGraphNodePort::setSortType(SortType sort_type)
{
    g_sort_type = sort_type;
}

FlowGraphNodePort::SortType FlowGraphNodePort::sortType(void)
{
    return g_sort_type;
}

// Port sorting order.
FlowGraphNodePort::SortOrder FlowGraphNodePort::g_sort_order = FlowGraphNodePort::Ascending;

void FlowGraphNodePort::setSortOrder(SortOrder sort_order)
{
    g_sort_order = sort_order;
}

FlowGraphNodePort::SortOrder FlowGraphNodePort::sortOrder(void)
{
    return g_sort_order;
}

/**
 * @brief Natural decimal sorting comparator (static)
 */
bool FlowGraphNodePort::lessThan(FlowGraphNodePort *port1, FlowGraphNodePort *port2)
{
    const auto portIdComp = port1->streamPort()->id().compare(port2->streamPort()->id(), Qt::CaseInsensitive);
    if (portIdComp != 0)
        return (portIdComp < 0);

    if (g_sort_order == Descending) {
        FlowGraphNodePort *port = port1;
        port1 = port2;
        port2 = port;
    }

    if (g_sort_type == PortIndex) {
        const int port_index_diff = port1->portIndex() - port2->portIndex();
        if (port_index_diff)
            return (port_index_diff < 0);
    }

    switch (g_sort_type) {
    case PortTitle:
        return FlowGraphNodePort::lessThan(port1->portTitle(), port2->portTitle());
    case PortName:
    default:
        return FlowGraphNodePort::lessThan(port1->portId(), port2->portId());
    }
}

bool FlowGraphNodePort::lessThan(const QString &s1, const QString &s2)
{
    const int n1 = s1.length();
    const int n2 = s2.length();

    int i1, i2;

    for (i1 = i2 = 0; i1 < n1 && i2 < n2; ++i1, ++i2) {
        // Skip (white)spaces...
        while (s1.at(i1).isSpace())
            ++i1;
        while (s2.at(i2).isSpace())
            ++i2;

        // Normalize (to uppercase) the next characters...
        QChar c1 = s1.at(i1).toUpper();
        QChar c2 = s2.at(i2).toUpper();

        if (c1.isDigit() && c2.isDigit()) {
            // Find the whole length numbers...
            int j1 = i1++;
            while (i1 < n1 && s1.at(i1).isDigit())
                ++i1;
            int j2 = i2++;
            while (i2 < n2 && s2.at(i2).isDigit())
                ++i2;
            // Compare as natural decimal-numbers...
            j1 = s1.mid(j1, i1 - j1).toInt();
            j2 = s2.mid(j2, i2 - j2).toInt();
            if (j1 != j2)
                return (j1 < j2);
            // Never go out of bounds...
            if (i1 >= n1 || i2 >= n2)
                break;
            // Go on with this next char...
            c1 = s1.at(i1).toUpper();
            c2 = s2.at(i2).toUpper();
        }

        // Compare this char...
        if (c1 != c2)
            return (c1 < c2);
    }

    // Probable exact match.
    return false;
}

/**
 * @brief Rectangular editor extents.
 */
QRectF FlowGraphNodePort::editorRect(void) const
{
    return QGraphicsPathItem::sceneBoundingRect();
}

//----------------------------------------------------------------------------
// FlowGraphNode

FlowGraphNode::FlowGraphNode(AbstractModule *module, uint type)
    : FlowGraphItem(nullptr),
      m_module(module),
      m_type(type),
      m_hasDisabledMark(false)
{
    QGraphicsPathItem::setZValue(0);

    const QPalette pal;
    const int base_value = pal.base().color().value();
    const bool is_dark = (base_value < 128);

    const QColor &text_color = pal.text().color();
    QColor foreground_color(is_dark ? text_color.darker() : text_color);
    FlowGraphItem::setForeground(foreground_color);

    const QColor &window_color = pal.window().color();
    QColor background_color(is_dark ? window_color.lighter() : window_color);
    background_color.setAlpha(160);
    FlowGraphItem::setBackground(background_color);

    m_pixmap = new QGraphicsPixmapItem(this);
    m_statusPix = new QGraphicsPixmapItem(this);
    m_titleText = new QGraphicsTextItem(this);
    m_statusText = new QGraphicsTextItem(this);
    m_infoText = new QGraphicsTextItem(this);
    m_canFailPix = new QGraphicsPixmapItem(this);

    m_failureHalo = new QGraphicsPathItem(this);
    m_failureHalo->setFlag(QGraphicsItem::ItemStacksBehindParent);
    m_failureHalo->setPen(Qt::NoPen);
    m_failureHalo->setBrush(SyColorDanger);

    QGraphicsPathItem::setFlag(QGraphicsItem::ItemIsMovable);
    QGraphicsPathItem::setFlag(QGraphicsItem::ItemIsSelectable);

    QGraphicsPathItem::setToolTip(m_module->name());
    setNodeTitle(m_module->name());

    const bool is_darkest = (base_value < 24);
    m_shadowColor = (is_darkest ? Qt::white : Qt::black);
    m_shadowColor.setAlpha(180);

    QGraphicsDropShadowEffect *effect = new QGraphicsDropShadowEffect();
    effect->setColor(m_shadowColor);
    effect->setBlurRadius(is_darkest ? 8 : 16);
    effect->setOffset(is_darkest ? 0 : 2);
    QGraphicsPathItem::setGraphicsEffect(effect);

    // the node of a failed module gets a red frame and halo, which slowly fades in and out
    m_failurePulse.setDuration(2800);
    m_failurePulse.setLoopCount(-1);
    m_failurePulse.setStartValue(0.0);
    m_failurePulse.setEndValue(1.0);
    QObject::connect(
        &m_failurePulse,
        &QVariantAnimation::valueChanged,
        &m_failurePulse,
        [this](const QVariant &progress) {
            // one full, smooth swing per loop
            m_failureStrength = 0.5 + 0.5 * std::cos(progress.toReal() * 2 * M_PI);
            m_failureHalo->setOpacity(0.4 * m_failureStrength);
            update();
        });

    updateNodeState(module->state());
}

FlowGraphNode::~FlowGraphNode(void)
{
    removePorts();
}

void FlowGraphNode::setNodeName(const QString &name)
{
    m_module->setName(simplifyStrForModuleName(name));
    QGraphicsPathItem::setToolTip(m_module->name());
}

const QString FlowGraphNode::nodeName(void) const
{
    return m_module->name();
}

void FlowGraphNode::setNodeType(uint type)
{
    m_type = type;
}

uint FlowGraphNode::nodeType(void) const
{
    return m_type;
}

void FlowGraphNode::setNodeIcon(const QIcon &icon)
{
    m_icon = icon;
    m_pixmap->setPixmap(m_icon.pixmap(24, 24));
}

const QIcon &FlowGraphNode::nodeIcon(void) const
{
    return m_icon;
}

void FlowGraphNode::setNodeTitle(const QString &title)
{
    const QFont &font = m_titleText->font();
    m_titleText->setFont(QFont(font.family(), font.pointSize(), QFont::Bold));
    m_titleText->setPlainText(title.isEmpty() ? m_module->name() : title);
}

QString FlowGraphNode::nodeTitle(void) const
{
    return m_titleText->toPlainText();
}

AbstractModule *FlowGraphNode::module() const
{
    return m_module;
}

void FlowGraphNode::setShadowColor(const QColor &color)
{
    m_shadowColor = color;
    const auto effect = static_cast<QGraphicsDropShadowEffect *>(this->graphicsEffect());
    effect->setColor(m_shadowColor);
}

void FlowGraphNode::updateNodeState(ModuleState state)
{
    m_failed = false;

    switch (state) {
    case ModuleState::INITIALIZING:
        m_statusPix->setPixmap(QIcon(QPixmap(":/status/preparing")).pixmap(24, 24));
        m_statusText->setPlainText(QStringLiteral("Initializing..."));
        break;
    case ModuleState::IDLE:
        m_statusPix->setPixmap(QIcon(QPixmap(":/status/idle")).pixmap(24, 24));
        m_statusText->setPlainText(QStringLiteral("Idle."));
        break;
    case ModuleState::PREPARING:
        m_statusPix->setPixmap(QIcon(QPixmap(":/status/preparing")).pixmap(24, 24));
        m_statusText->setPlainText(QStringLiteral("Preparing..."));
        break;
    case ModuleState::DORMANT:
        m_statusPix->setPixmap(QIcon(QPixmap(":/status/dormant")).pixmap(24, 24));
        m_statusText->setPlainText(QStringLiteral("Dormant."));
        break;
    case ModuleState::READY:
        m_statusPix->setPixmap(QIcon(QPixmap(":/status/ready")).pixmap(24, 24));
        m_statusText->setPlainText(QStringLiteral("Ready."));
        break;
    case ModuleState::RUNNING:
        m_statusPix->setPixmap(QIcon(QPixmap(":/status/running")).pixmap(24, 24));
        m_statusText->setPlainText(QStringLiteral("Running..."));
        break;
    case ModuleState::ERROR:
        m_statusPix->setPixmap(QIcon(QPixmap(":/status/error")).pixmap(24, 24));
        m_statusText->setPlainText(QStringLiteral("Error!"));
        m_failed = true;
        break;
    default:
        m_statusPix->setPixmap(QIcon(QPixmap(":/status/preparing")).pixmap(24, 24));
        m_statusText->setPlainText(QStringLiteral("Module is in an unknown state."));
        m_failed = true;
        break;
    }

    m_failureHalo->setVisible(m_failed);
    if (!m_failed)
        m_failurePulse.stop();
    else if (m_failurePulse.state() != QAbstractAnimation::Running)
        m_failurePulse.start();

    updatePath();
}

void FlowGraphNode::setNodeInfoText(const QString &info)
{
    QString shortInfo = info;
    const int startIndex = info.indexOf("<b>") + 3;
    if (startIndex != 2) {
        const int endIndex = info.indexOf("</b>", startIndex);
        if (endIndex > 0) {
            shortInfo = info.mid(startIndex, endIndex - startIndex);
        }
    }

    // shorten the text even more
    if (shortInfo.length() > 84)
        shortInfo = shortInfo.mid(0, 82) + QStringLiteral("...");

    m_infoText->setHtml(shortInfo);
}

QString FlowGraphNode::nodeInfoText() const
{
    return m_infoText->toPlainText();
}

void FlowGraphNode::setDisabledAttribute(bool disabled)
{
    m_hasDisabledMark = disabled;
}

void FlowGraphNode::setStopOnErrorAttribute(bool moduleFailureCritical)
{
    if (moduleFailureCritical)
        m_canFailPix->setPixmap(QPixmap());
    else
        m_canFailPix->setPixmap(QIcon(QPixmap(":/status/failure-not-critical")).pixmap(24, 24));
    m_canFailPix->setEnabled(!moduleFailureCritical);
}

FlowGraphNodePort *FlowGraphNode::addPort(std::shared_ptr<AbstractStreamPort> streamPort)
{
    FlowGraphNodePort *port = new FlowGraphNodePort(this, streamPort);

    m_ports.append(port);
    m_portkeys.insert(FlowGraphNodePort::PortKey(port), port);

    updatePath();

    return port;
}

QList<FlowGraphNodePort *> FlowGraphNode::ports() const
{
    return m_ports;
}

void FlowGraphNode::removePort(FlowGraphNodePort *port)
{
    m_portkeys.remove(FlowGraphNodePort::PortKey(port));
    if (m_ports.removeAll(port) > 0)
        delete port;

    updatePath();
}

void FlowGraphNode::removePorts(void)
{
    const auto portsCopy = m_ports;
    for (FlowGraphNodePort *port : portsCopy) {
        port->removeConnects();
        delete port;
    }

    m_ports.clear();
    m_portkeys.clear();
    updatePath();
}

/**
 * @brief Port finder (by name, mode and type)
 */
FlowGraphNodePort *FlowGraphNode::findPort(const QString &name, FlowGraphItem::Mode mode, uint type)
{
    return static_cast<FlowGraphNodePort *>(m_portkeys.value(FlowGraphNodePort::ItemKey(name, mode, type), nullptr));
}

/**
 * @brief Reset port markings, destroy if unmarked.
 */
void FlowGraphNode::resetMarkedPorts(void)
{
    QList<FlowGraphNodePort *> ports;

    for (FlowGraphNodePort *port : std::as_const(m_ports)) {
        if (port->isMarked()) {
            port->setMarked(false);
        } else {
            ports.append(port);
        }
    }

    for (FlowGraphNodePort *port : std::as_const(ports)) {
        port->removeConnects();
        removePort(port);
        delete port;
    }
}

/**
 * @brief Update path/shape
 */
void FlowGraphNode::updatePath(void)
{
    const QRectF &titleRect = m_titleText->boundingRect();
    const QRectF &statusRect = m_statusText->boundingRect();
    const QRectF &infoRect = m_infoText->boundingRect();
    int width = static_cast<int>((titleRect.width() / 2) + (24 * 2));
    int wi, wo;
    wi = wo = width;
    for (FlowGraphNodePort *port : std::as_const(m_ports)) {
        const int w = port->boundingRect().width();
        if (port->isOutput()) {
            if (wo < w)
                wo = w;
        } else {
            if (wi < w)
                wi = w;
        }
    }
    width = wi + wo;

    std::sort(m_ports.begin(), m_ports.end(), FlowGraphNodePort::Compare());

    int height = titleRect.height() + statusRect.height() + infoRect.height() + 2;
    int yi, yo;
    yi = yo = height;
    for (FlowGraphNodePort *port : std::as_const(m_ports)) {
        const QRectF &port_rect = port->boundingRect();
        const int w = port_rect.width();
        const int h = port_rect.height() + 1;
        if (port->isOutput()) {
            port->setPos(+width / 2 + 6 - w, yo);
            yo += h;
            if (height < yo)
                height = yo;
        } else {
            port->setPos(-width / 2 - 6, yi);
            yi += h;
            if (height < yi)
                height = yi;
        }
    }

    m_infoText->setTextWidth(width);
    QPainterPath path;
    path.addRoundedRect(-width / 2, 0, width, height + 6, 5, 5);
    QGraphicsPathItem::setPath(path);

    // a band around the node, and nothing under it: its body is translucent
    QPainterPathStroker halo;
    halo.setWidth(14);
    m_failureHalo->setPath(halo.createStroke(path).subtracted(path));
}

void FlowGraphNode::paint(QPainter *painter, const QStyleOptionGraphicsItem *option, QWidget *)
{
    const QPalette &pal = option->palette;

    if (QGraphicsPathItem::isSelected()) {
        const QColor &hilitetext_color = pal.highlightedText().color();
        m_titleText->setDefaultTextColor(hilitetext_color);
        m_statusText->setDefaultTextColor(hilitetext_color);
        m_infoText->setDefaultTextColor(hilitetext_color);
        painter->setPen(hilitetext_color);
        QColor hilite_color(pal.highlight().color());
        hilite_color.setAlpha(180);
        painter->setBrush(hilite_color);
    } else {
        const QColor &foreground = FlowGraphItem::foreground();
        const QColor &background = FlowGraphItem::background();
        const bool is_dark = (background.value() < 192);
        const auto defaultColor = is_dark ? foreground.lighter() : foreground.darker();
        m_titleText->setDefaultTextColor(defaultColor);
        m_statusText->setDefaultTextColor(defaultColor);
        m_infoText->setDefaultTextColor(defaultColor);
        painter->setPen(foreground);
        painter->setBrush(background);
    }
    if (m_failed) {
        QColor frameColor = SyColorDanger;
        frameColor.setAlphaF(0.3 + 0.7 * m_failureStrength);
        painter->setPen(QPen(frameColor, 4));
    }

    painter->drawPath(QGraphicsPathItem::path());

    const QRectF &node_rect = QGraphicsPathItem::boundingRect();
    m_pixmap->setPos(node_rect.x() + 4, node_rect.y() + 4);
    m_statusPix->setPos(node_rect.x() + node_rect.width() - m_statusPix->pixmap().width() - 4, node_rect.y() + 4);

    // icon indicator to show this module can fail independently
    if (m_canFailPix->isEnabled())
        m_canFailPix->setPos(
            node_rect.x() + node_rect.width() - m_canFailPix->pixmap().width() - 4,
            node_rect.y() + 4 + m_statusPix->pixmap().height() + 4);

    const QRectF &title_rect = m_titleText->boundingRect();
    m_titleText->setPos(-title_rect.width() / 2, node_rect.y() + 2);

    const QRectF &status_rect = m_statusText->boundingRect();
    m_statusText->setPos(node_rect.x() + 4, title_rect.y() + title_rect.height());

    m_infoText->setPos(node_rect.x() + 4, status_rect.y() + (status_rect.height() * 2) - 4);

    if (m_hasDisabledMark) {
        QPen pen(Qt::gray, 4);
        pen.setCapStyle(Qt::RoundCap);
        painter->setPen(pen);
        painter->drawLine(node_rect.topLeft(), node_rect.bottomRight());
        painter->drawLine(node_rect.topRight(), node_rect.bottomLeft());
    }
}

QVariant FlowGraphNode::itemChange(GraphicsItemChange change, const QVariant &value)
{
    if (change == QGraphicsItem::ItemSelectedHasChanged) {
        const bool is_selected = value.toBool();
        for (FlowGraphNodePort *port : std::as_const(m_ports))
            port->setSelected(is_selected);
    }

    return value;
}

/**
 * @brief Rectangular editor extents
 */
QRectF FlowGraphNode::editorRect(void) const
{
    return m_titleText->sceneBoundingRect();
}

//----------------------------------------------------------------------------
// FlowGraphEdge

FlowGraphEdge::FlowGraphEdge(void)
    : FlowGraphItem(nullptr),
      m_port1(nullptr),
      m_port2(nullptr)
{
    QGraphicsPathItem::setZValue(-1);

    QGraphicsPathItem::setFlag(QGraphicsItem::ItemIsSelectable);

    FlowGraphItem::setBackground(FlowGraphItem::foreground());
    QGraphicsPathItem::setAcceptHoverEvents(true);

    // give resting connections a subtle drop shadow for depth and legibility
    applyRestingShadow();
}

FlowGraphEdge::~FlowGraphEdge(void)
{
    // detach from the heat-pulse animation before we are gone
    if (m_heatLevel != ConnectionHeatLevel::NONE) {
        if (auto view = graphView())
            view->unregisterHeatedEdge(this);
    }

    if (m_port1)
        m_port1->removeConnect(this);
    if (m_port2)
        m_port2->removeConnect(this);
}

FlowGraphView *FlowGraphEdge::graphView(void) const
{
    if (const auto *sc = scene())
        return qobject_cast<FlowGraphView *>(sc->views().value(0));
    return nullptr;
}

QRectF FlowGraphEdge::boundingRect(void) const
{
    // Widen the default (thin-pen) bounding rect so the overload glow, which is
    // drawn well outside the path stroke, is never clipped. The margin is a
    // constant covering the widest glow at its pulse peak, so the geometry never
    // changes with heat level (no prepareGeometryChange() needed on heat change).
    constexpr qreal margin = 9.0;
    return QGraphicsPathItem::boundingRect().adjusted(-margin, -margin, margin, margin);
}

bool FlowGraphEdge::setPort1(FlowGraphNodePort *port)
{
    if (m_port1)
        m_port1->removeConnect(this);

    m_port1 = port;

    if (m_port1) {
        if (!m_port1->appendConnect(this))
            return false;
    }

    if (m_port1 && m_port1->isSelected())
        setSelectedEx(m_port1, true);
    return true;
}

FlowGraphNodePort *FlowGraphEdge::port1(void) const
{
    return m_port1;
}

bool FlowGraphEdge::setPort2(FlowGraphNodePort *port)
{
    if (m_port2)
        m_port2->removeConnect(this);

    m_port2 = port;

    if (m_port2) {
        if (!m_port2->appendConnect(this))
            return false;
    }

    if (m_port2 && m_port2->isSelected())
        setSelectedEx(m_port2, true);
    return true;
}

FlowGraphNodePort *FlowGraphEdge::port2(void) const
{
    return m_port2;
}

void FlowGraphEdge::updatePathTo(const QPointF &pos)
{
    const bool is_out0 = m_port1->isOutput();
    const QPointF pos0 = m_port1->portPos();
    const QPointF pos1 = (is_out0 ? pos0 : pos);
    const QPointF pos4 = (is_out0 ? pos : pos0);

    FlowGraphNode *node1 = m_port1->portNode();
    const QRectF &rect1 = node1->boundingRect();
    const qreal dx = pos4.x() - pos1.x();
    const qreal dy = pos0.y() - node1->scenePos().y() - 0.5 * rect1.height();
    const qreal y_max = rect1.height() + rect1.width();
    const qreal y_min = qMin(y_max, qAbs(dx));
    const qreal x_offset = (dx > 0.0 ? 0.5 : 1.0) * y_min;
    const qreal y_offset = (dx > 0.0 ? 0.0 : (dy > 0.0 ? +y_min : -y_min));

    const QPointF pos2(pos1.x() + x_offset, pos1.y() + y_offset);
    const QPointF pos3(pos4.x() - x_offset, pos4.y() + y_offset);

    QPainterPath path;
    path.moveTo(pos1);
    path.cubicTo(pos2, pos3, pos4);
    const qreal arrow_angle = path.angleAtPercent(0.5) * M_PI / 180.0;
    const QPointF arrow_pos0 = path.pointAtPercent(0.5);
    // Cache the anchor for the type-conversion indicator while the path is
    // still bezier-only - pointAtPercent() walks the polygon perimeter once
    // the arrow shape is added below.
    m_convIndicatorPos = path.pointAtPercent(0.92);
    path.cubicTo(pos3, pos2, pos1);
    const qreal arrow_size = 12.0;
    QVector<QPointF> arrow;
    arrow.append(arrow_pos0);
    arrow.append(
        arrow_pos0
        - QPointF(::sin(arrow_angle + M_PI / 2.3) * arrow_size, ::cos(arrow_angle + M_PI / 2.3) * arrow_size));
    arrow.append(
        arrow_pos0
        - QPointF(
            ::sin(arrow_angle + M_PI - M_PI / 2.3) * arrow_size,
            ::cos(arrow_angle + M_PI - M_PI / 2.3) * arrow_size));
    arrow.append(arrow_pos0);
    path.addPolygon(QPolygonF(arrow));

    QGraphicsPathItem::setPath(path);
}

void FlowGraphEdge::updatePath(void)
{
    updatePathTo(m_port2->portPos());
}

void FlowGraphEdge::paint(QPainter *painter, const QStyleOptionGraphicsItem *option, QWidget *)
{
    const QPainterPath path = QGraphicsPathItem::path();

    if (m_heatLevel != ConnectionHeatLevel::NONE) {
        // Overloaded connection: paint the line itself in the heat color with a
        // translucent, pulsing halo so it is impossible to miss. Higher heat is
        // thicker and pulses faster/stronger.
        QColor base;
        qreal coreWidth, glowWidth, pulseSpeed;
        switch (m_heatLevel) {
        case ConnectionHeatLevel::LOW:
            base = SyColorWarning;
            coreWidth = 2.5;
            glowWidth = 7.0;
            pulseSpeed = 3.0;
            break;
        case ConnectionHeatLevel::MEDIUM:
            base = SyColorDanger;
            coreWidth = 3.5;
            glowWidth = 10.0;
            pulseSpeed = 5.0;
            break;
        case ConnectionHeatLevel::HIGH:
        default:
            base = SyColorDangerHigh;
            coreWidth = 4.5;
            glowWidth = 13.0;
            pulseSpeed = 8.0;
            break;
        }

        // pulse in [0, 1], oscillating over time at the per-level speed
        const auto view = graphView();
        const qreal phase = view ? view->heatPhase() : 0.0;
        const qreal pulse = 0.5 + 0.5 * std::sin(phase * pulseSpeed);

        QColor glow = base;
        glow.setAlphaF(0.18 + 0.34 * pulse);
        painter->setBrush(Qt::NoBrush);
        painter->setPen(QPen(glow, glowWidth * (0.7 + 0.3 * pulse), Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        painter->drawPath(path); // translucent pulsing halo

        if (QGraphicsPathItem::isSelected()) {
            // standard selection look on top, so the edge clearly reads as selected
            const QColor &color = option->palette.highlight().color();
            painter->setPen(QPen(color, 2));
            painter->setBrush(color);
        } else {
            painter->setBrush(base); // fill the arrow polygon with the heat colour
            painter->setPen(QPen(base, coreWidth, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        }
        painter->drawPath(path); // solid core

    } else {
        // draw normal, non-overloaded connection
        if (QGraphicsPathItem::isSelected()) {
            const QPalette &pal = option->palette;
            const QColor &color = pal.highlight().color();
            painter->setPen(QPen(color, 2));
            painter->setBrush(color);
        } else {
            const QColor &color = FlowGraphItem::foreground();
            if (FlowGraphItem::isHighlight() || QGraphicsPathItem::isUnderMouse())
                painter->setPen(color.lighter());
            else
                painter->setPen(color);
            painter->setBrush(FlowGraphItem::background());
        }

        painter->drawPath(path);
    }

    if (m_hasTypeConversion && m_port1 && m_port2) {
        constexpr qreal radius = 5.0;
        const QRectF ringRect(
            m_convIndicatorPos.x() - radius,
            m_convIndicatorPos.y() - radius,
            radius * 2.0,
            radius * 2.0);
        painter->setRenderHint(QPainter::Antialiasing, true);
        // Draw a bicolour split disc - left half = source-type colour,
        // right half = destination-type colour (thin outline so the
        // glyph stays legible against any background).
        painter->setPen(Qt::NoPen);
        painter->setBrush(m_port1->background());
        painter->drawPie(ringRect, 90 * 16, 180 * 16); // top -> left -> bottom
        painter->setBrush(m_port2->background());
        painter->drawPie(ringRect, -90 * 16, 180 * 16); // bottom -> right -> top
        const QPalette pal;
        QColor outline = pal.windowText().color();
        outline.setAlpha(180);
        painter->setPen(QPen(outline, 1.0));
        painter->setBrush(Qt::NoBrush);
        painter->drawEllipse(ringRect);
    }
}

QVariant FlowGraphEdge::itemChange(GraphicsItemChange change, const QVariant &value)
{
    if (change == QGraphicsItem::ItemSelectedHasChanged) {
        const bool is_selected = value.toBool();
        FlowGraphItem::setHighlight(is_selected);
        if (m_port1)
            m_port1->setSelectedEx(is_selected);
        if (m_port2)
            m_port2->setSelectedEx(is_selected);
    }

    return value;
}

/**
 * @brief Selection propagation
 */
void FlowGraphEdge::setSelectedEx(FlowGraphNodePort *port, bool is_selected)
{
    setHighlightEx(port, is_selected);

    if (QGraphicsPathItem::isSelected() != is_selected) {
        if (!is_selected || (m_port1 && m_port2 && m_port1->isSelected() && m_port2->isSelected())) {
            QGraphicsPathItem::setSelected(is_selected);
        }
    }
}

/**
 * @brief Highlighting propagation
 */
void FlowGraphEdge::setHighlightEx(FlowGraphNodePort *port, bool is_highlight)
{
    FlowGraphItem::setHighlight(is_highlight);

    if (m_port1 && m_port1 != port)
        m_port1->setHighlight(is_highlight);
    if (m_port2 && m_port2 != port)
        m_port2->setHighlight(is_highlight);
}

/**
 * @brief Special port-type color business
 */
void FlowGraphEdge::updatePortTypeColors(void)
{
    if (m_port1) {
        const QColor &color = m_port1->foreground().lighter();
        FlowGraphItem::setForeground(color);
        FlowGraphItem::setBackground(color);
    }

    // Detect a type-converted connection and surface it via a small bicolour
    // indicator near the input end plus a descriptive tooltip.
    if (m_port1 && m_port2 && m_port1->portType() != m_port2->portType()) {
        m_hasTypeConversion = true;
        const auto srcName = BaseDataType::typeIdToString(m_port1->portType());
        const auto dstName = BaseDataType::typeIdToString(m_port2->portType());
        setToolTip(QStringLiteral("%1 → %2").arg(QString::fromStdString(srcName), QString::fromStdString(dstName)));
    } else {
        m_hasTypeConversion = false;
        setToolTip(QString());
    }
    update();
}

void FlowGraphEdge::applyRestingShadow()
{
    // Subtle neutral drop shadow that gives resting connections some depth and
    // makes the thin line easier to spot (and aim a click at).
    const QPalette pal;
    const bool isDarkest = pal.base().color().value() < 24;
    QColor shadowColor = isDarkest ? Qt::white : Qt::black;
    shadowColor.setAlpha(220);

    auto effect = new QGraphicsDropShadowEffect();
    effect->setColor(shadowColor);
    effect->setBlurRadius(isDarkest ? 4 : 8);
    effect->setOffset(isDarkest ? 0 : 1);
    QGraphicsPathItem::setGraphicsEffect(effect);
}

void FlowGraphEdge::setHeatLevel(ConnectionHeatLevel hlevel)
{
    if (m_heatLevel == hlevel)
        return;
    m_heatLevel = hlevel;

    // Register/unregister with the view's pulse animation so overloaded edges
    // breathe while idle ones cost nothing.
    if (auto view = graphView()) {
        if (hlevel == ConnectionHeatLevel::NONE)
            view->unregisterHeatedEdge(this);
        else
            view->registerHeatedEdge(this);
    }

    if (hlevel == ConnectionHeatLevel::NONE)
        applyRestingShadow();
    else
        QGraphicsPathItem::setGraphicsEffect(nullptr);

    update();
}

//----------------------------------------------------------------------------
// FlowGraphView

FlowGraphView::FlowGraphView(QWidget *parent)
    : QGraphicsView(parent),
      m_state(DragNone),
      m_item(nullptr),
      m_connect(nullptr),
      m_rubberband(nullptr),
      m_zoom(1.0),
      m_zoomrange(false),
      m_selected_nodes(0),
      m_allowEdit(true),
      m_edit_item(nullptr),
      m_editor(nullptr),
      m_edited(0)
{
    m_scene = new QGraphicsScene;
    QGraphicsView::setScene(m_scene);

    QGraphicsView::setRenderHint(QPainter::Antialiasing);
    QGraphicsView::setRenderHint(QPainter::SmoothPixmapTransform);

    QGraphicsView::setResizeAnchor(QGraphicsView::NoAnchor);
    QGraphicsView::setDragMode(QGraphicsView::NoDrag);

    m_editor = new QLineEdit(this);
    m_editor->setFrame(false);

    QObject::connect(m_editor, SIGNAL(textChanged(const QString &)), SLOT(textChanged(const QString &)));
    QObject::connect(m_editor, SIGNAL(editingFinished()), SLOT(editingFinished()));

    m_editor->setEnabled(false);
    m_editor->hide();

    // Drive the connection-overload ("heat") pulse animation. The timer only
    // runs while at least one edge is overloaded (see register/unregister).
    m_heatTimer.setInterval(50); // ~20 fps
    connect(&m_heatTimer, &QTimer::timeout, this, [this] {
        m_heatPhase += 0.05;
        for (FlowGraphEdge *edge : std::as_const(m_heatedEdges))
            edge->update();
    });
}

FlowGraphView::~FlowGraphView(void)
{
    delete m_editor;
    delete m_scene;
}

qreal FlowGraphView::heatPhase(void) const
{
    return m_heatPhase;
}

void FlowGraphView::registerHeatedEdge(FlowGraphEdge *edge)
{
    if (m_heatedEdges.contains(edge))
        return;
    const bool wasEmpty = m_heatedEdges.isEmpty();
    m_heatedEdges.insert(edge);
    if (wasEmpty)
        m_heatTimer.start();
}

void FlowGraphView::unregisterHeatedEdge(FlowGraphEdge *edge)
{
    if (m_heatedEdges.remove(edge) && m_heatedEdges.isEmpty()) {
        m_heatTimer.stop();
        m_heatPhase = 0.0;
    }
}

QGraphicsScene *FlowGraphView::scene(void) const
{
    return m_scene;
}

bool FlowGraphView::allowEdit() const
{
    return m_allowEdit;
}

void FlowGraphView::setAllowEdit(bool allowed)
{
    m_allowEdit = allowed;
}

void FlowGraphView::addItem(FlowGraphItem *item)
{
    m_scene->addItem(item);

    if (item->type() == FlowGraphNode::Type) {
        auto node = static_cast<FlowGraphNode *>(item);

        if (node) {
            m_nodes.append(node);
            m_nodekeys.insert(FlowGraphNode::NodeKey(node), node);

            // Use smart positioning to avoid overlaps
            const QPointF optimalPos = findOptimalNodePosition(node);
            node->setPos(optimalPos);

            // Try to restore saved position if available
            if (!restoreNodePos(node)) {
                // If no saved position, keep the optimal position
                node->setPos(optimalPos);
            }

            emit added(node);
        }

        updatePortTypeColors();
        tightenSceneRect();
        // Make sure the just-added item is actually in view - otherwise the
        // symmetric margin from tightenSceneRect() can leave the viewport
        // scrolled to the rect's top-left and the user has to scroll to find
        // it. ensureVisible is a no-op when the item is already on-screen.
        QGraphicsView::ensureVisible(m_scene->itemsBoundingRect(), 16, 16);
    }
}

void FlowGraphView::removeItem(FlowGraphItem *item)
{
    clearSelection();

    if (item->type() == FlowGraphNode::Type) {
        FlowGraphNode *node = static_cast<FlowGraphNode *>(item);
        if (node != nullptr) {
            emit removed(node);
            node->removePorts();
            m_nodekeys.remove(FlowGraphNode::NodeKey(node));
            m_nodes.removeAll(node);
        }
    }

    tightenSceneRect();
    if (!m_nodes.isEmpty())
        QGraphicsView::ensureVisible(m_scene->itemsBoundingRect(), 16, 16);
}

FlowGraphItem *FlowGraphView::currentItem(void) const
{
    FlowGraphItem *item = m_item;

    if (item == nullptr) {
        const QList<QGraphicsItem *> &list = m_scene->selectedItems();
        if (!list.isEmpty())
            item = static_cast<FlowGraphItem *>(list.first());
    }

    return item;
}

bool FlowGraphView::canConnect(void) const
{
    if (!m_allowEdit)
        return false;

    int nins = 0;
    int nouts = 0;

    for (QGraphicsItem *item : m_scene->selectedItems()) {
        if (item->type() == FlowGraphNodePort::Type) {
            FlowGraphNodePort *port = static_cast<FlowGraphNodePort *>(item);
            if (port) {
                if (port->isInput())
                    ++nins;
                else if (port->isOutput())
                    ++nouts;
            }
        }
        if (nins > 0 && nouts > 0)
            return true;
    }

    return false;
}

bool FlowGraphView::canDisconnect(void) const
{
    if (!m_allowEdit)
        return false;

    for (QGraphicsItem *item : m_scene->selectedItems()) {
        if (item->type() == FlowGraphEdge::Type)
            return true;
    }

    return false;
}

bool FlowGraphView::canRenameItem(void) const
{
    if (!m_allowEdit)
        return false;

    FlowGraphItem *item = currentItem();
    return (item && (item->type() == FlowGraphNode::Type || item->type() == FlowGraphNodePort::Type));
}

void FlowGraphView::setZoom(qreal zoom)
{
    if (zoom < 0.1)
        zoom = 0.1;
    else if (zoom > 2.0)
        zoom = 2.0;

    const qreal scale = zoom / m_zoom;
    QGraphicsView::scale(scale, scale);

    QFont font = m_editor->font();
    font.setPointSizeF(scale * font.pointSizeF());
    m_editor->setFont(font);
    updateEditorGeometry();

    m_zoom = zoom;

    emit changed();
}

qreal FlowGraphView::zoom(void) const
{
    return m_zoom;
}

void FlowGraphView::setZoomRange(bool zoomrange)
{
    m_zoomrange = zoomrange;
}

bool FlowGraphView::isZoomRange(void) const
{
    return m_zoomrange;
}

/**
 * @brief Clean-up all un-marked nodes
 */
void FlowGraphView::resetNodes(uint node_type)
{
    QList<FlowGraphNode *> nodes;

    const auto nodesCopy = m_nodes;
    for (FlowGraphNode *node : nodesCopy) {
        if (node->nodeType() == node_type) {
            if (node->isMarked()) {
                node->resetMarkedPorts();
                node->setMarked(false);
            } else {
                removeItem(node);
                nodes.append(node);
            }
        }
    }

    qDeleteAll(nodes);
}

void FlowGraphView::clearNodes(uint node_type)
{
    QList<FlowGraphNode *> nodes;

    const auto nodesCopy = m_nodes;
    for (FlowGraphNode *node : nodesCopy) {
        if (node->nodeType() == node_type) {
            m_nodekeys.remove(FlowGraphNode::NodeKey(node));
            m_nodes.removeAll(node);
            nodes.append(node);
        }
    }

    qDeleteAll(nodes);
}

/**
 * @brief Special node finder
 */
FlowGraphNode *FlowGraphView::findNode(const QString &name, FlowGraphItem::Mode mode, uint type) const
{
    return static_cast<FlowGraphNode *>(m_nodekeys.value(FlowGraphNode::ItemKey(name, mode, type), nullptr));
}

/**
 * @brief Item finder (internal)
 */
FlowGraphItem *FlowGraphView::itemAt(const QPointF &pos) const
{
    const QList<QGraphicsItem *> &items = m_scene->items(QRectF(pos - QPointF(2, 2), QSizeF(5, 5)));

    for (QGraphicsItem *item : std::as_const(items)) {
        if (item->type() >= QGraphicsItem::UserType)
            return static_cast<FlowGraphItem *>(item);
    }

    return nullptr;
}

/**
 * @brief Port connection command
 */
void FlowGraphView::connectPorts(FlowGraphNodePort *port1, FlowGraphNodePort *port2)
{
    if (!m_allowEdit)
        return;

    const bool isConnected // already connected?
        = (port1->findConnect(port2) != nullptr);
    if (isConnected)
        return;

    FlowGraphNode *node1 = findNode(
        port1->portNode()->nodeName(),
        FlowGraphItem::Duplex,
        port1->portNode()->nodeType());
    if (node1 == nullptr)
        node1 = findNode(port1->portNode()->nodeName(), FlowGraphItem::Output, port1->portNode()->nodeType());
    if (node1 == nullptr)
        return;

    FlowGraphNode *node2 = findNode(
        port2->portNode()->nodeName(),
        FlowGraphItem::Duplex,
        port2->portNode()->nodeType());
    if (node2 == nullptr)
        node2 = findNode(port2->portNode()->nodeName(), FlowGraphItem::Input, port2->portNode()->nodeType());
    if (node2 == nullptr)
        return;

    auto edge = new FlowGraphEdge();
    if (!edge->setPort1(port1)) {
        delete edge;
        return;
    }
    if (!edge->setPort2(port2)) {
        delete edge;
        return;
    }

    if (!checkStreamTypesCompatible(port1->streamPort()->dataTypeId(), port2->streamPort()->dataTypeId())) {
        // we have two incompatible ports, don't permit a connection
        delete edge;
        return;
    }

    edge->updatePath();
    addItem(edge);
    edge->updatePortTypeColors();
    edge->setMarked(true);

    emit connected(port1, port2);
}

void FlowGraphView::mousePressEvent(QMouseEvent *event)
{
    m_state = DragNone;
    m_item = nullptr;
    m_pos = QGraphicsView::mapToScene(event->pos());

    if (event->button() == Qt::MiddleButton) {
        // Pan the view by holding middle-mouse and dragging. ScrollHandDrag
        // only reacts to the left button internally, so synthesize a left-button
        // press at the same position.
        QGraphicsView::setDragMode(QGraphicsView::ScrollHandDrag);
        QMouseEvent fake(
            QEvent::MouseButtonPress,
            event->position(),
            event->globalPosition(),
            Qt::LeftButton,
            Qt::LeftButton,
            event->modifiers());
        QGraphicsView::mousePressEvent(&fake);
        m_state = DragScroll;
        event->accept();
        return;
    }

    if (event->button() == Qt::LeftButton) {
        FlowGraphItem *item = itemAt(m_pos);
        if (item && item->type() >= QGraphicsItem::UserType)
            m_item = static_cast<FlowGraphItem *>(item);

        if (event->button() == Qt::LeftButton)
            m_state = DragStart;

        if (m_state == DragStart && m_item == nullptr && (event->modifiers() & Qt::ControlModifier)
            && m_scene->selectedItems().isEmpty()) {
            QGraphicsView::setDragMode(QGraphicsView::ScrollHandDrag);
            QGraphicsView::mousePressEvent(event);
            m_state = DragScroll;
        }
    } else if (event->button() == Qt::RightButton) {
        m_item = itemAt(m_pos);
        if (m_item && canRenameItem()) {
            QGraphicsView::centerOn(m_pos);
            renameItem();
        }
    }
}

void FlowGraphView::mouseMoveEvent(QMouseEvent *event)
{
    int nchanged = 0;

    const QPointF &pos = QGraphicsView::mapToScene(event->pos());

    switch (m_state) {
    case DragStart:
        if ((pos - m_pos).manhattanLength() > 8.0) {
            m_state = DragMove;
            if (m_item) {
                // Start new connection line...
                if (m_item->type() == FlowGraphNodePort::Type) {
                    FlowGraphNodePort *port = static_cast<FlowGraphNodePort *>(m_item);
                    if (port) {
                        QGraphicsView::setCursor(Qt::DragLinkCursor);
                        m_selected_nodes = 0;
                        m_scene->clearSelection();
                        m_connect = new FlowGraphEdge();
                        if (!m_connect->setPort1(port)) {
                            delete m_connect;
                            m_connect = nullptr;
                        } else {
                            m_connect->setSelected(true);
                            m_scene->addItem(m_connect);
                            m_connect->updatePortTypeColors();
                            m_item = nullptr;
                            ++m_selected_nodes;
                            ++nchanged;
                        }
                    }
                } else
                    // Start moving nodes around...
                    if (m_item->type() == FlowGraphNode::Type) {
                        QGraphicsView::setCursor(Qt::SizeAllCursor);
                        if (!m_item->isSelected()) {
                            if ((event->modifiers() & (Qt::ShiftModifier | Qt::ControlModifier)) == 0) {
                                m_selected_nodes = 0;
                                m_scene->clearSelection();
                            }
                            m_item->setSelected(true);
                            ++nchanged;
                        }
                    } else
                        m_item = nullptr;
            }
            // Otherwise start lasso rubber-banding...
            if (m_rubberband == nullptr && m_item == nullptr && m_connect == nullptr) {
                QGraphicsView::setCursor(Qt::CrossCursor);
                m_rubberband = new QRubberBand(QRubberBand::Rectangle, this);
            }
        }
        break;
    case DragMove:
        // Move new connection line...
        if (m_connect)
            m_connect->updatePathTo(pos);
        // Move rubber-band lasso...
        if (m_rubberband) {
            const QRect rect(QGraphicsView::mapFromScene(m_pos), QGraphicsView::mapFromScene(pos));
            m_rubberband->setGeometry(rect.normalized());
            m_rubberband->show();
            if (!m_zoomrange) {
                if (event->modifiers() & (Qt::ControlModifier | Qt::ShiftModifier)) {
                    for (QGraphicsItem *item : std::as_const(m_selected)) {
                        item->setSelected(!item->isSelected());
                        ++nchanged;
                    }
                    m_selected.clear();
                } else {
                    m_selected_nodes = 0;
                    m_scene->clearSelection();
                    ++nchanged;
                }
                const QRectF range_rect(m_pos, pos);
                for (QGraphicsItem *item : m_scene->items(range_rect.normalized())) {
                    if (item->type() >= QGraphicsItem::UserType) {
                        if (item->type() != FlowGraphNode::Type)
                            ++m_selected_nodes;
                        else if (m_selected_nodes > 0)
                            continue;
                        const bool is_selected = item->isSelected();
                        if (event->modifiers() & Qt::ControlModifier) {
                            m_selected.append(item);
                            item->setSelected(!is_selected);
                        } else if (!is_selected) {
                            if (event->modifiers() & Qt::ShiftModifier)
                                m_selected.append(item);
                            item->setSelected(true);
                        }
                        ++nchanged;
                    }
                }
            }
        }
        // Move current selected nodes...
        if (m_item && m_item->type() == FlowGraphNode::Type) {
            QPointF pos2 = pos;
            pos2.setX(4.0 * ::round(0.25 * pos2.x()));
            pos2.setY(4.0 * ::round(0.25 * pos2.y()));
            const QPointF delta = (pos2 - m_pos);
            for (QGraphicsItem *item : m_scene->selectedItems()) {
                if (item->type() == FlowGraphNode::Type) {
                    FlowGraphNode *node = static_cast<FlowGraphNode *>(item);
                    if (node)
                        node->setPos(node->pos() + delta);
                }
            }
            m_pos = pos2;
            // Grow the canvas to include the items, but never shrink it
            // mid-drag. Shrinking would happen the moment the dragged node
            // stops being the extremum on a side - items.right (or .left
            // etc.) would snap to the next-furthest node, collapsing the
            // scene rect on that side and jumping the visible area. The
            // small margin keeps the dragged node from sitting flush against
            // the scene edge so ensureVisible() has slack to pan into. The
            // release handler tightens the rect properly once the drag ends.
            const qreal dragMargin = 40.0;
            const QRectF itemsExt = m_scene->itemsBoundingRect()
                                        .adjusted(-dragMargin, -dragMargin, dragMargin, dragMargin);
            const QRectF grown = m_scene->sceneRect().united(itemsExt);
            if (grown != m_scene->sceneRect())
                m_scene->setSceneRect(grown);
            const QRectF itemRect = m_item->mapToScene(m_item->boundingRect()).boundingRect();
            QGraphicsView::ensureVisible(itemRect, 16, 16);
        } else if (m_connect) {
            // Hovering ports high-lighting...
            QGraphicsItem *item = itemAt(pos);
            if (item && item->type() == FlowGraphNodePort::Type) {
                FlowGraphNodePort *port1 = m_connect->port1();
                FlowGraphNodePort *port2 = static_cast<FlowGraphNodePort *>(item);
                if (port1 && port2 && port1->portMode() != port2->portMode()
                    && portsHaveCompatibleStreamType(port1, port2)) {
                    port2->update();
                }
            }
        }
        break;
    case DragScroll:
    default:
        QGraphicsView::mouseMoveEvent(event);
        break;
    }

    if (nchanged > 0)
        emit changed();
}

void FlowGraphView::tightenSceneRect(qreal margin)
{
    // Recompute the scene rect to fit the current items. With margin == 0
    // (the default, used at rest), the rect equals itemsBoundingRect - no
    // dead space around the items. During a drag the caller passes a small
    // margin so the dragged node doesn't sit flush against the viewport
    // edge and ensureVisible() has a few pixels of slack to pan into.
    if (m_nodes.isEmpty()) {
        m_scene->setSceneRect(QRectF());
        return;
    }

    const QRectF items = m_scene->itemsBoundingRect();
    const QRectF target = margin > 0.0 ? items.adjusted(-margin, -margin, margin, margin) : items;
    if (target != m_scene->sceneRect())
        m_scene->setSceneRect(target);
}

void FlowGraphView::mouseReleaseEvent(QMouseEvent *event)
{
    int nchanged = 0;

    switch (m_state) {
    case DragStart:
        // Make individual item (de)selections...
        if ((event->modifiers() & (Qt::ShiftModifier | Qt::ControlModifier)) == 0) {
            m_selected_nodes = 0;
            m_scene->clearSelection();
            ++nchanged;
        }
        if (m_item) {
            bool is_selected = true;
            if (event->modifiers() & Qt::ControlModifier)
                is_selected = !m_item->isSelected();
            m_item->setSelected(is_selected);
            if (m_item->type() != FlowGraphNode::Type && is_selected)
                ++m_selected_nodes;
            m_item = nullptr; // Not needed anymore!
            ++nchanged;
        }

        /* fall through */
    case DragMove:
        // Close new connection line...
        if (m_connect) {
            const QPointF &pos = QGraphicsView::mapToScene(event->pos());
            FlowGraphItem *item = itemAt(pos);
            if (item && item->type() == FlowGraphNodePort::Type) {
                FlowGraphNodePort *port1 = m_connect->port1();
                FlowGraphNodePort *port2 = static_cast<FlowGraphNodePort *>(item);
                if (port1 && port2 && port1->portNode() != port2->portNode() && port1->portMode() != port2->portMode()
                    && portsHaveCompatibleStreamType(port1, port2) && port1->findConnect(port2) == nullptr) {
                    port2->setSelected(true);

                    if (m_connect->setPort2(port2) && m_allowEdit) {
                        // check if the ports have compatible data types
                        // (the convertible direction is output → input)
                        const auto outPort = (port1->portMode() == FlowGraphNodePort::Output) ? port1 : port2;
                        const auto inPort = (outPort == port1) ? port2 : port1;
                        if (checkStreamTypesCompatible(
                                outPort->streamPort()->dataTypeId(),
                                inPort->streamPort()->dataTypeId())) {
                            m_connect->updatePathTo(port2->portPos());
                            // Refresh visual state now that both ports are
                            // known - picks up the type-conversion indicator
                            // and tooltip for cross-type links.
                            m_connect->updatePortTypeColors();
                            m_connect = nullptr;
                            ++m_selected_nodes;
                            ++nchanged;

                            // Announce the new connection
                            emit connected(port1, port2);
                        }
                    }
                }
            }
            if (m_connect) {
                delete m_connect;
                m_connect = nullptr;
            }
        }
        // Maybe some node(s) were moved...
        if (m_item && m_item->type() == FlowGraphNode::Type) {
            for (QGraphicsItem *item : m_scene->selectedItems()) {
                if (item->type() == FlowGraphNode::Type) {
                    FlowGraphNode *node = static_cast<FlowGraphNode *>(item);
                    if (node)
                        saveNodePos(node);
                }
            }
            // Re-balance the scene rect once the user lets go, so any
            // one-sided slack from the grow-only drag logic is reclaimed.
            // Only tighten here - not on plain clicks or rubber-band
            // releases - because those operations never grow the scene rect,
            // and calling setSceneRect() on a click causes the viewport to
            // jump even when the rect value is nominally unchanged.
            tightenSceneRect();
        }
        // Close rubber-band lasso...
        if (m_rubberband) {
            delete m_rubberband;
            m_rubberband = nullptr;
            m_selected.clear();
            // Zooming in range?...
            if (m_zoomrange) {
                const QRectF range_rect(m_pos, QGraphicsView::mapToScene(event->pos()));
                zoomFitRange(range_rect);
                nchanged = 0;
            }
        }
        break;
    case DragScroll:
    default:
        if (event->button() == Qt::MiddleButton) {
            QMouseEvent fake(
                QEvent::MouseButtonRelease,
                event->position(),
                event->globalPosition(),
                Qt::LeftButton,
                event->buttons() & ~Qt::MiddleButton,
                event->modifiers());
            QGraphicsView::mouseReleaseEvent(&fake);
        } else {
            QGraphicsView::mouseReleaseEvent(event);
        }
        QGraphicsView::setDragMode(QGraphicsView::NoDrag);
        break;
    }

    m_state = DragNone;
    m_item = nullptr;

    // Reset cursor...
    QGraphicsView::setCursor(Qt::ArrowCursor);

    if (nchanged > 0)
        emit changed();
}

void FlowGraphView::mouseDoubleClickEvent(QMouseEvent *event)
{
    m_pos = QGraphicsView::mapToScene(event->pos());
    FlowGraphItem *item = itemAt(m_pos);

    if (item && item->type() >= QGraphicsItem::UserType)
        m_item = static_cast<FlowGraphItem *>(item);
    if (m_item == nullptr)
        return;
    if (m_item->type() != FlowGraphNode::Type)
        return;
    auto node = static_cast<FlowGraphNode *>(m_item);

    if (node->module()->features().testFlag(ModuleFeature::SHOW_DISPLAY))
        node->module()->showDisplayUi();
    else if (node->module()->features().testFlag(ModuleFeature::SHOW_SETTINGS))
        node->module()->showSettingsUi();
}

void FlowGraphView::wheelEvent(QWheelEvent *event)
{
    if (event->modifiers() & Qt::ControlModifier) {
        const int delta = event->angleDelta().y();
        const qreal zoomFactor = std::pow(1.1, delta / 120.0);
        const qreal newZoom = zoom() * zoomFactor;
        setZoom(newZoom);

        // Accept the event to prevent it from being passed to parent
        event->accept();
    } else {
        QGraphicsView::wheelEvent(event);
    }
}

void FlowGraphView::keyPressEvent(QKeyEvent *event)
{
    if (event->key() == Qt::Key_Escape) {
        m_selected_nodes = 0;
        m_scene->clearSelection();
        if (m_rubberband) {
            delete m_rubberband;
            m_rubberband = nullptr;
            m_selected.clear();
        }
        if (m_connect) {
            delete m_connect;
            m_connect = nullptr;
        }
        if (m_state == DragScroll)
            QGraphicsView::setDragMode(QGraphicsView::NoDrag);
        m_state = DragNone;
        m_item = nullptr;
        m_edit_item = nullptr;
        m_editor->setEnabled(false);
        m_editor->hide();
        m_edited = 0;
        emit changed();
        // Reset cursor...
        QGraphicsView::setCursor(Qt::ArrowCursor);
    }
}

/**
 * @brief Connect two ports explicitly
 */
void FlowGraphView::connectItems(FlowGraphNodePort *port1, FlowGraphNodePort *port2)
{
    if (!m_allowEdit)
        return;
    if (port1 == nullptr)
        return;
    if (port2 == nullptr)
        return;
    if (port1->isOutput() == port2->isOutput())
        return;
    if (!portsHaveCompatibleStreamType(port1, port2))
        return;
    connectPorts(port1, port2);
}

/**
 * @brief Connect selected items
 */
void FlowGraphView::connectItems(void)
{
    if (!m_allowEdit)
        return;

    QList<FlowGraphNodePort *> outs;
    QList<FlowGraphNodePort *> ins;

    for (QGraphicsItem *item : m_scene->selectedItems()) {
        if (item->type() == FlowGraphNodePort::Type) {
            FlowGraphNodePort *port = static_cast<FlowGraphNodePort *>(item);
            if (port) {
                if (port->isOutput())
                    outs.append(port);
                else
                    ins.append(port);
            }
        }
    }

    if (outs.isEmpty() || ins.isEmpty())
        return;

    //	m_selected_nodes = 0;
    //	m_scene->clearSelection();

    std::sort(outs.begin(), outs.end(), FlowGraphNodePort::ComparePos());
    std::sort(ins.begin(), ins.end(), FlowGraphNodePort::ComparePos());

    const auto nports = qMax(outs.count(), ins.count());
    for (qsizetype n = 0; n < nports; ++n) {
        // Connect ports, wrapping around the shorter list; notify eventual observers...
        FlowGraphNodePort *port1 = outs.at(n % outs.count());
        FlowGraphNodePort *port2 = ins.at(n % ins.count());
        if (port1 && port2 && portsHaveCompatibleStreamType(port1, port2))
            connectPorts(port1, port2);
    }
}

void FlowGraphView::disconnectItems(FlowGraphNodePort *port1, FlowGraphNodePort *port2)
{
    if (!m_allowEdit)
        return;

    auto connect = port1->findConnect(port2);
    if (connect == nullptr)
        connect = port2->findConnect(port1);
    if (connect == nullptr)
        return;

    emit disconnected(port1, port2);
    delete connect;
}

/**
 * @brief Disconnect selected items
 */
void FlowGraphView::disconnectItems(void)
{
    if (!m_allowEdit)
        return;

    QList<FlowGraphEdge *> connects;

    for (QGraphicsItem *item : m_scene->selectedItems()) {
        if (item->type() == FlowGraphEdge::Type) {
            FlowGraphEdge *connect = static_cast<FlowGraphEdge *>(item);
            if (connect)
                connects.append(connect);
        }
    }

    //	m_selected_nodes = 0;
    //	m_scene->clearSelection();

    for (FlowGraphEdge *connect : std::as_const(connects)) {
        // Disconnect; notify eventual observers...
        FlowGraphNodePort *port1 = connect->port1();
        FlowGraphNodePort *port2 = connect->port2();

        emit disconnected(port1, port2);
        delete connect;
    }
}

void FlowGraphView::selectAll(void)
{
    for (QGraphicsItem *item : m_scene->items()) {
        if (item->type() == FlowGraphNode::Type)
            item->setSelected(true);
        else
            ++m_selected_nodes;
    }

    emit changed();
}

void FlowGraphView::selectNone(void)
{
    m_selected_nodes = 0;
    m_scene->clearSelection();

    emit changed();
}

void FlowGraphView::selectInvert(void)
{
    for (QGraphicsItem *item : m_scene->items()) {
        if (item->type() == FlowGraphNode::Type)
            item->setSelected(!item->isSelected());
        else
            ++m_selected_nodes;
    }

    emit changed();
}

void FlowGraphView::renameItem(FlowGraphItem *item)
{
    if (!m_allowEdit)
        return;

    if (item == nullptr)
        item = currentItem();

    if (item && item->type() == FlowGraphNode::Type) {
        FlowGraphNode *node = static_cast<FlowGraphNode *>(item);
        if (node) {
            QPalette pal;
            const QColor &foreground = node->foreground();
            QColor background = node->background();
            const bool is_dark = (background.value() < 192);
            pal.setColor(QPalette::Text, is_dark ? foreground.lighter() : foreground.darker());
            background.setAlpha(255);
            pal.setColor(QPalette::Base, background);
            m_editor->setPalette(pal);
            QFont font = m_editor->font();
            font.setBold(true);
            m_editor->setFont(font);
            m_editor->setPlaceholderText(node->nodeName());
            m_editor->setText(node->nodeTitle());
        }
    } else
        return;

    m_editor->show();
    m_editor->setEnabled(true);
    m_editor->selectAll();
    m_editor->setFocus();
    m_edited = 0;

    m_edit_item = item;

    updateEditorGeometry();
}

/**
 * @brief Renaming editor position and size updater
 */
void FlowGraphView::updateEditorGeometry(void)
{
    if (m_edit_item && m_editor->isEnabled() && m_editor->isVisible()) {
        const QRectF &rect = m_edit_item->editorRect().adjusted(+2.0, +2.0, -2.0, -2.0);
        const QPoint &pos1 = QGraphicsView::mapFromScene(rect.topLeft());
        const QPoint &pos2 = QGraphicsView::mapFromScene(rect.bottomRight());
        m_editor->setGeometry(pos1.x(), pos1.y(), pos2.x() - pos1.x(), pos2.y() - pos1.y());
    }
}

void FlowGraphView::zoomIn(void)
{
    setZoom(zoom() + 0.1);
}

void FlowGraphView::zoomOut(void)
{
    setZoom(zoom() - 0.1);
}

void FlowGraphView::zoomFit(void)
{
    zoomFitRange(m_scene->itemsBoundingRect());
}

void FlowGraphView::zoomReset(void)
{
    setZoom(1.0);
}

/**
 * @brief Update all nodes
 */
void FlowGraphView::updateNodes(void)
{
    for (QGraphicsItem *item : m_scene->items()) {
        if (item->type() == FlowGraphNode::Type) {
            FlowGraphNode *node = static_cast<FlowGraphNode *>(item);
            if (node)
                node->updatePath();
        }
    }
}

/**
 * @brief Zoom in rectangle range
 */
void FlowGraphView::zoomFitRange(const QRectF &range_rect)
{
    QGraphicsView::fitInView(range_rect, Qt::KeepAspectRatio);

    const QTransform &transform = QGraphicsView::transform();
    if (transform.isScaling()) {
        qreal zoom = transform.m11();
        if (zoom < 0.1) {
            const qreal scale = 0.1 / zoom;
            QGraphicsView::scale(scale, scale);
            zoom = 0.1;
        } else if (zoom > 2.0) {
            const qreal scale = 2.0 / zoom;
            QGraphicsView::scale(scale, scale);
            zoom = 2.0;
        }
        m_zoom = zoom;
    }

    emit changed();
}

static QVariantList qrectfToVarList(const QRectF &rect)
{
    QVariantList rRect = {rect.x(), rect.y(), rect.width(), rect.height()};
    return rRect;
}

static QRectF qrectfFromVarList(const QVariant &val)
{
    const auto arr = val.toList();
    if (arr.size() != 4)
        return QRectF();
    QRectF rect(arr[0].toDouble(), arr[1].toDouble(), arr[2].toDouble(), arr[3].toDouble());
    return rect;
}

static QVariantList qpointfToVarList(const QPointF &point)
{
    QVariantList pl = {point.x(), point.y()};
    return pl;
}

static QPointF qpointfFromVarList(const QVariant &val)
{
    const auto arr = val.toList();
    if (arr.size() != 2)
        return QPointF();
    QPointF point(arr[0].toDouble(), arr[1].toDouble());
    return point;
}

static const char *CanvasGroup = "Canvas";
static const char *CanvasRectKey = "Rect";
static const char *CanvasZoomKey = "Zoom";

static const char *NodePosGroup = "NodePositions";

static const char *ColorsGroup = "Colors";

bool FlowGraphView::restoreNodePos(FlowGraphNode *node)
{
    if (node == nullptr)
        return false;

    const auto vNodePos = m_settings.value(NodePosGroup).toHash();
    const QPointF &node_pos = qpointfFromVarList(vNodePos.value(nodeKey(node)));

    if (node_pos.isNull())
        return false;

    node->setPos(node_pos);
    return true;
}

bool FlowGraphView::saveNodePos(FlowGraphNode *node)
{
    if (node == nullptr)
        return false;

    auto vNodePos = m_settings.value(NodePosGroup).toHash();
    vNodePos.insert(nodeKey(node), qpointfToVarList(node->pos()));
    m_settings.insert(NodePosGroup, vNodePos);

    return true;
}

QVariantHash FlowGraphView::settings() const
{
    return m_settings;
}

void FlowGraphView::setSettings(const QVariantHash &settings)
{
    m_settings = settings;
}

bool FlowGraphView::saveState()
{
    QVariantHash vNodePos;
    const QList<QGraphicsItem *> items(m_scene->items());
    for (QGraphicsItem *item : std::as_const(items)) {
        if (item->type() == FlowGraphNode::Type) {
            FlowGraphNode *node = static_cast<FlowGraphNode *>(item);
            if (node)
                vNodePos.insert(nodeKey(node), qpointfToVarList(node->pos()));
        }
    }
    m_settings.insert(NodePosGroup, vNodePos);

    QVariantHash varCanvas;
    varCanvas.insert(CanvasZoomKey, zoom());
    varCanvas.insert(CanvasRectKey, qrectfToVarList(mapToScene(viewport()->rect()).boundingRect()));
    m_settings.insert(CanvasGroup, varCanvas);

    QVariantHash varColors;
    QHash<uint, QColor>::ConstIterator iter = m_port_colors.constBegin();
    const QHash<uint, QColor>::ConstIterator &iter_end = m_port_colors.constEnd();
    for (; iter != iter_end; ++iter) {
        const uint port_type = iter.key();
        const QColor &color = iter.value();
        varColors.insert("0x" + QString::number(port_type, 16), color.name());
    }

    // FIXME: We don't save colors for now
    // m_settings.insert(ColorsGroup, varColors);

    return true;
}

bool FlowGraphView::restoreState()
{
    auto varColors = m_settings.value(ColorsGroup).toHash();
    const QRegularExpression rx("^0x");
    for (const QString &key : varColors.keys()) {
        const QColor &color = QString(varColors.value(key).toString());
        if (color.isValid()) {
            QString sx(key);
            bool ok = false;
            const uint port_type = sx.remove(rx).toUInt(&ok, 16);
            if (ok)
                m_port_colors.insert(port_type, color);
        }
    }

    auto varCanvas = m_settings.value(CanvasGroup).toHash();
    const QRectF &rect = qrectfFromVarList(varCanvas.value(CanvasRectKey));
    const qreal zoom = varCanvas.value(CanvasZoomKey, 1.0).toDouble();

    if (rect.isValid())
        centerOn(rect.center());

    setZoom(zoom);

    return true;
}

/**
 * @brief Graph node key mangler
 */
QString FlowGraphView::nodeKey(FlowGraphNode *node) const
{
    return node->nodeName();
}

void FlowGraphView::setPortTypeColor(uint port_type, const QColor &port_color)
{
    m_port_colors.insert(port_type, port_color);
}

const QColor &FlowGraphView::portTypeColor(uint port_type)
{
    return m_port_colors[port_type];
}

void FlowGraphView::updatePortTypeColors(uint port_type)
{
    for (QGraphicsItem *item : m_scene->items()) {
        if (item->type() == FlowGraphNodePort::Type) {
            FlowGraphNodePort *port = static_cast<FlowGraphNodePort *>(item);
            if (port && (0 >= port_type || port->portType() == port_type)) {
                port->updatePortTypeColors(this);
                port->update();
            }
        }
    }
}

void FlowGraphView::clearPortTypeColors(void)
{
    m_port_colors.clear();
}

/**
 * @brief Clear all selection
 */
void FlowGraphView::clearSelection(void)
{
    m_item = nullptr;
    m_selected_nodes = 0;
    m_scene->clearSelection();

    m_edit_item = nullptr;
    m_editor->setEnabled(false);
    m_editor->hide();
    m_edited = 0;
}

QList<FlowGraphNode *> FlowGraphView::selectedNodes() const
{
    QList<FlowGraphNode *> nodes;
    for (auto item : m_scene->selectedItems()) {
        if (item->type() == FlowGraphNode::Type) {
            auto node = static_cast<FlowGraphNode *>(item);
            nodes.append(node);
        }
    }

    return nodes;
}

void FlowGraphView::textChanged(const QString & /* text */)
{
    if (m_edit_item && m_editor->isEnabled() && m_editor->isVisible())
        ++m_edited;
}

void FlowGraphView::editingFinished(void)
{
    if (m_edit_item && m_editor->isEnabled() && m_editor->isVisible()) {
        emit renamed(m_edit_item, m_editor->text());
        // Reset all renaming stuff...
        m_edit_item = nullptr;
        m_editor->setEnabled(false);
        m_editor->hide();
        m_edited = 0;
    }
}

/**
 * @brief Find optimal position for a new node to avoid overlaps
 */
QPointF FlowGraphView::findOptimalNodePosition(FlowGraphNode *node)
{
    if (!node)
        return {};

    // Get the current viewport bounds in scene coordinates
    const QRectF viewportRect = mapToScene(viewport()->rect()).boundingRect();
    const QPointF centerPoint = viewportRect.center();
    const QSizeF nodeSize = node->boundingRect().size();

    // Ensure we have some margin from the viewport edges
    const qreal viewportMargin = 30.0;
    const QRectF constrainedArea = viewportRect
                                       .adjusted(viewportMargin, viewportMargin, -viewportMargin, -viewportMargin);

    // If this is the first node or no existing nodes, place at center
    if (m_nodes.size() <= 1)
        return centerPoint - QPointF(nodeSize.width() / 2, nodeSize.height() / 2);

    // Try the center first
    const QPointF centerPos = centerPoint - QPointF(nodeSize.width() / 2, nodeSize.height() / 2);
    if (!isPositionOccupied(centerPos, nodeSize, node) && constrainedArea.contains(QRectF(centerPos, nodeSize)))
        return centerPos;

    // Spiral outward from center to find free space within viewport
    const qreal spacing = 50.0; // Minimum spacing between nodes
    const qreal step = spacing;

    for (int radius = 1; radius <= 15; ++radius) {
        const qreal distance = radius * step;
        const int numPositions = qMax(8, radius * 8); // More positions for larger radii

        for (int i = 0; i < numPositions; ++i) {
            const qreal angle = (2.0 * M_PI * i) / numPositions;
            const QPointF candidate = centerPoint
                                      + QPointF(
                                          distance * std::cos(angle) - nodeSize.width() / 2,
                                          distance * std::sin(angle) - nodeSize.height() / 2);

            // Check if candidate is within viewport bounds
            const QRectF candidateRect(candidate, nodeSize);
            if (constrainedArea.contains(candidateRect) && !isPositionOccupied(candidate, nodeSize, node))
                return candidate;
        }
    }

    // Fallback: try to find any free space within the current viewport
    const qreal gridStep = spacing;
    for (qreal y = constrainedArea.top(); y <= constrainedArea.bottom() - nodeSize.height(); y += gridStep) {
        for (qreal x = constrainedArea.left(); x <= constrainedArea.right() - nodeSize.width(); x += gridStep) {
            const QPointF candidate(x, y);
            const QRectF candidateRect(candidate, nodeSize);

            if (constrainedArea.contains(candidateRect) && !isPositionOccupied(candidate, nodeSize, node))
                return candidate;
        }
    }

    // Final fallback: place at center even if it overlaps, but ensure it's visible
    const QPointF fallbackPos = centerPoint - QPointF(nodeSize.width() / 2, nodeSize.height() / 2);

    // If the fallback position would be outside the viewport, adjust it
    if (!constrainedArea.contains(QRectF(fallbackPos, nodeSize))) {
        // Place it in the top-left corner of the constrained area
        return constrainedArea.topLeft();
    }

    return fallbackPos;
}

/**
 * @brief Check if a position would cause the node to overlap with existing nodes
 */
bool FlowGraphView::isPositionOccupied(const QPointF &pos, const QSizeF &size, FlowGraphNode *excludeNode)
{
    const QRectF testRect(pos, size);
    const qreal margin = 20.0; // Minimum spacing between nodes
    const QRectF expandedRect = testRect.adjusted(-margin, -margin, margin, margin);

    for (const auto *existingNode : m_nodes) {
        if (existingNode == excludeNode)
            continue;

        const QRectF existingRect(existingNode->pos(), existingNode->boundingRect().size());
        if (expandedRect.intersects(existingRect))
            return true;
    }

    return false;
}
