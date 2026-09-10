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

#include <QByteArray>
#include <QList>
#include <QSize>
#include <QString>
#include <QVariant>
#include <expected>
#include <syntalos-datactl>

namespace Syntalos::P5
{

/**
 * @brief A user-defined port of the sketch module.
 */
struct PortDef {
    QString id;
    QString title;
    BaseDataType::TypeId typeId{BaseDataType::Unknown};
    bool isInput{true};

    bool operator==(const PortDef &) const = default;
};

/**
 * @brief Whether a sketch may use the camera and microphone of the computer.
 */
enum class MediaAccess {
    ASK,
    ALLOWED,
    DENIED,
};

/**
 * @brief Options that control how the sketch is displayed and connected.
 */
struct SketchOptions {
    bool autoRefresh{true};
    bool fullscreen{false};
    QString fullscreenScreen; /// QScreen::name(), empty = primary screen
    bool scaleToFit{false};   /// scale the canvas to fill the Stage instead of showing it pixel by pixel
    QString filesDir{QStringLiteral("sketch-files")}; /// directory for files of the sketch, relative to the project
    MediaAccess mediaAccess{MediaAccess::ASK};
    bool captureEnabled{false};
    QString capturePort{QStringLiteral("canvas")};
    int captureFps{30};
    int frameInMaxFps{30};
    QSize canvasSize{640, 480}; /// last canvas size reported by the sketch, in device-independent pixels

    bool operator==(const SketchOptions &) const = default;
};

/**
 * @brief All persistent settings of a p5sketch module instance.
 */
struct SketchSettings {
    static constexpr int FORMAT_VERSION = 1;

    QString sketch;
    QList<PortDef> ports;
    SketchOptions options;

    /**
     * @brief Settings for a freshly added module, using the given default sketch source.
     */
    static SketchSettings defaults(const QString &defaultSketch);

    QByteArray toJson() const;
    static std::expected<SketchSettings, QString> fromJson(const QByteArray &data);

    static bool isAllowedInputType(BaseDataType::TypeId typeId);
    static bool isAllowedOutputType(BaseDataType::TypeId typeId);
    static QStringList allowedInputTypeNames();
    static QStringList allowedOutputTypeNames();

    /**
     * @brief Validate a port list: IDs must be unique, well-formed and use permitted types.
     */
    static std::expected<void, QString> validatePorts(const QList<PortDef> &ports);

    static QVariantList portsToVariant(const QList<PortDef> &ports);
    static std::expected<QList<PortDef>, QString> portsFromVariant(const QVariantList &list);

    static QVariantMap optionsToVariant(const SketchOptions &options);
    static SketchOptions optionsFromVariant(const QVariantMap &map, const SketchOptions &base);
};

} // namespace Syntalos::P5
