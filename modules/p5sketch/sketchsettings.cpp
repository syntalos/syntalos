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

#include "sketchsettings.h"

#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>

using namespace Syntalos;
using namespace Syntalos::P5;
using namespace Qt::StringLiterals;

static const QList<BaseDataType::TypeId> ALLOWED_INPUT_TYPES = {
    BaseDataType::Frame,
    BaseDataType::TableRow,
    BaseDataType::LineReading,
    BaseDataType::ControlCommand,
    BaseDataType::SignalBlockI16,
    BaseDataType::SignalBlockU16,
    BaseDataType::SignalBlockI32,
    BaseDataType::SignalBlockF32,
};

static const QList<BaseDataType::TypeId> ALLOWED_OUTPUT_TYPES = {
    BaseDataType::Frame,
    BaseDataType::TableRow,
    BaseDataType::LineCommand,
    BaseDataType::ControlCommand,
};

static QString typeName(BaseDataType::TypeId typeId)
{
    return QString::fromStdString(BaseDataType::typeIdToString(typeId));
}

SketchSettings SketchSettings::defaults(const QString &defaultSketch)
{
    SketchSettings s;
    s.sketch = defaultSketch;
    s.ports = {
        PortDef{QStringLiteral("frames-in"), QStringLiteral("Frames"), BaseDataType::Frame,    true },
        PortDef{QStringLiteral("rows-in"),   QStringLiteral("Rows"),   BaseDataType::TableRow, true },
        PortDef{QStringLiteral("events"),    QStringLiteral("Events"), BaseDataType::TableRow, false},
        PortDef{QStringLiteral("canvas"),    QStringLiteral("Canvas"), BaseDataType::Frame,    false},
    };
    return s;
}

bool SketchSettings::isAllowedInputType(BaseDataType::TypeId typeId)
{
    return ALLOWED_INPUT_TYPES.contains(typeId);
}

bool SketchSettings::isAllowedOutputType(BaseDataType::TypeId typeId)
{
    return ALLOWED_OUTPUT_TYPES.contains(typeId);
}

QStringList SketchSettings::allowedInputTypeNames()
{
    QStringList res;
    for (const auto t : ALLOWED_INPUT_TYPES)
        res << typeName(t);
    return res;
}

QStringList SketchSettings::allowedOutputTypeNames()
{
    QStringList res;
    for (const auto t : ALLOWED_OUTPUT_TYPES)
        res << typeName(t);
    return res;
}

std::expected<void, QString> SketchSettings::validatePorts(const QList<PortDef> &ports)
{
    static const QRegularExpression idRx(QStringLiteral("^[a-zA-Z][a-zA-Z0-9_-]{0,63}$"));

    QSet<QString> seen;
    for (const auto &p : ports) {
        if (!idRx.match(p.id).hasMatch())
            return std::unexpected(
                QStringLiteral(
                    "Port ID '%1' is invalid. Use letters, digits, '-' and '_' only, starting with a letter.")
                    .arg(p.id));
        if (seen.contains(p.id))
            return std::unexpected(QStringLiteral("Port ID '%1' is used more than once.").arg(p.id));
        seen.insert(p.id);

        if (p.isInput && !isAllowedInputType(p.typeId))
            return std::unexpected(
                QStringLiteral("Data type '%1' can not be used for input port '%2'.").arg(typeName(p.typeId), p.id));
        if (!p.isInput && !isAllowedOutputType(p.typeId))
            return std::unexpected(
                QStringLiteral("Data type '%1' can not be used for output port '%2'.").arg(typeName(p.typeId), p.id));
    }
    return {};
}

QVariantList SketchSettings::portsToVariant(const QList<PortDef> &ports)
{
    QVariantList res;
    for (const auto &p : ports) {
        QVariantMap m;
        m.insert(QStringLiteral("id"), p.id);
        m.insert(QStringLiteral("title"), p.title);
        m.insert(QStringLiteral("type"), typeName(p.typeId));
        m.insert(QStringLiteral("direction"), p.isInput ? QStringLiteral("in") : QStringLiteral("out"));
        res << m;
    }
    return res;
}

std::expected<QList<PortDef>, QString> SketchSettings::portsFromVariant(const QVariantList &list)
{
    QList<PortDef> ports;
    for (const auto &v : list) {
        const auto m = v.toMap();
        PortDef p;
        p.id = m.value(QStringLiteral("id")).toString().trimmed();
        p.title = m.value(QStringLiteral("title")).toString().trimmed();
        if (p.title.isEmpty())
            p.title = p.id;
        const auto typeStr = m.value(QStringLiteral("type")).toString();
        p.typeId = BaseDataType::typeIdFromString(typeStr.toStdString());
        if (!BaseDataType::typeIdIsValid(p.typeId) || p.typeId == BaseDataType::Unknown)
            return std::unexpected(QStringLiteral("Unknown data type '%1' for port '%2'.").arg(typeStr, p.id));
        const auto dir = m.value(QStringLiteral("direction")).toString();
        if (dir == QStringLiteral("in"))
            p.isInput = true;
        else if (dir == QStringLiteral("out"))
            p.isInput = false;
        else
            return std::unexpected(QStringLiteral("Unknown port direction '%1' for port '%2'.").arg(dir, p.id));
        ports << p;
    }

    const auto valid = validatePorts(ports);
    if (!valid)
        return std::unexpected(valid.error());
    return ports;
}

using MediaAccessName = std::pair<MediaAccess, QLatin1StringView>;
static constexpr MediaAccessName MEDIA_ACCESS_NAMES[] = {
    {MediaAccess::ASK,     "ask"_L1    },
    {MediaAccess::ALLOWED, "allowed"_L1},
    {MediaAccess::DENIED,  "denied"_L1 },
};

/**
 * Read an option from the map, if it has the key.
 */
template<typename T>
static void readOption(const QVariantMap &m, const QString &key, T &field)
{
    const auto it = m.constFind(key);
    if (it != m.constEnd())
        field = it->value<T>();
}

QVariantMap SketchSettings::optionsToVariant(const SketchOptions &o)
{
    const auto mediaAccess = std::ranges::find(MEDIA_ACCESS_NAMES, o.mediaAccess, &MediaAccessName::first);
    return QVariantMap{
        {QStringLiteral("auto_refresh"),      o.autoRefresh                                            },
        {QStringLiteral("fullscreen"),        o.fullscreen                                             },
        {QStringLiteral("fullscreen_screen"), o.fullscreenScreen                                       },
        {QStringLiteral("scale_to_fit"),      o.scaleToFit                                             },
        {QStringLiteral("files_dir"),         o.filesDir                                               },
        {QStringLiteral("media_access"),      QString(mediaAccess->second)                             },
        {QStringLiteral("capture_enabled"),   o.captureEnabled                                         },
        {QStringLiteral("capture_port"),      o.capturePort                                            },
        {QStringLiteral("capture_fps"),       o.captureFps                                             },
        {QStringLiteral("frame_in_max_fps"),  o.frameInMaxFps                                          },
        {QStringLiteral("canvas_size"),       QVariantList{o.canvasSize.width(), o.canvasSize.height()}},
    };
}

SketchOptions SketchSettings::optionsFromVariant(const QVariantMap &m, const SketchOptions &base)
{
    SketchOptions o = base;

    readOption(m, QStringLiteral("auto_refresh"), o.autoRefresh);
    readOption(m, QStringLiteral("fullscreen"), o.fullscreen);
    readOption(m, QStringLiteral("fullscreen_screen"), o.fullscreenScreen);
    readOption(m, QStringLiteral("scale_to_fit"), o.scaleToFit);
    readOption(m, QStringLiteral("capture_enabled"), o.captureEnabled);
    readOption(m, QStringLiteral("capture_port"), o.capturePort);
    readOption(m, QStringLiteral("capture_fps"), o.captureFps);
    readOption(m, QStringLiteral("frame_in_max_fps"), o.frameInMaxFps);

    o.capturePort = o.capturePort.trimmed();
    o.captureFps = std::clamp(o.captureFps, 1, 120);
    o.frameInMaxFps = std::clamp(o.frameInMaxFps, 1, 120);

    // only accept a relative directory inside of the project
    QString filesDir = o.filesDir;
    readOption(m, QStringLiteral("files_dir"), filesDir);
    filesDir = QDir::cleanPath(filesDir.trimmed());
    const bool insideProject = !filesDir.isEmpty() && filesDir != "."_L1 && filesDir != ".."_L1
                               && !filesDir.startsWith("../"_L1) && QDir::isRelativePath(filesDir);
    if (insideProject)
        o.filesDir = filesDir;

    const auto mediaAccess = std::ranges::find(
        MEDIA_ACCESS_NAMES,
        m.value(QStringLiteral("media_access")).toString(),
        &MediaAccessName::second);
    if (mediaAccess != std::end(MEDIA_ACCESS_NAMES))
        o.mediaAccess = mediaAccess->first;

    const auto size = m.value(QStringLiteral("canvas_size")).toList();
    if (size.size() == 2 && size[0].toInt() > 0 && size[1].toInt() > 0)
        o.canvasSize = QSize(size[0].toInt(), size[1].toInt());

    return o;
}

QByteArray SketchSettings::toJson() const
{
    QJsonObject root;
    root.insert(QStringLiteral("format"), FORMAT_VERSION);
    root.insert(QStringLiteral("sketch"), sketch);
    root.insert(QStringLiteral("ports"), QJsonArray::fromVariantList(portsToVariant(ports)));
    root.insert(QStringLiteral("options"), QJsonObject::fromVariantMap(optionsToVariant(options)));
    return QJsonDocument(root).toJson(QJsonDocument::Compact);
}

std::expected<SketchSettings, QString> SketchSettings::fromJson(const QByteArray &data)
{
    QJsonParseError perr;
    const auto doc = QJsonDocument::fromJson(data, &perr);
    if (doc.isNull())
        return std::unexpected(QStringLiteral("Settings are not valid JSON: %1").arg(perr.errorString()));
    if (!doc.isObject())
        return std::unexpected(QStringLiteral("Settings JSON root is not an object."));
    const auto root = doc.object();

    const int format = root.value(QStringLiteral("format")).toInt(0);
    if (format > FORMAT_VERSION)
        return std::unexpected(
            QStringLiteral("Settings were written by a newer version of this module (format %1).").arg(format));

    SketchSettings s;
    s.sketch = root.value(QStringLiteral("sketch")).toString();
    auto ports = portsFromVariant(root.value(QStringLiteral("ports")).toArray().toVariantList());
    if (!ports)
        return std::unexpected(ports.error());
    s.ports = std::move(*ports);
    s.options = optionsFromVariant(root.value(QStringLiteral("options")).toObject().toVariantMap(), SketchOptions{});
    return s;
}
