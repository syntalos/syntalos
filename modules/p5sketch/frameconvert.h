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

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

namespace Syntalos::P5
{

/**
 * @brief Convert an OpenCV image into an opaque 8-bit RGBA image, writing into @p dst.
 *
 * @param src Source image (1, 3 or 4 channels; 8 bit, 16 bit or float).
 * @param dst Destination, must be a CV_8UC4 matrix of the same size as @p src.
 * @return false if the source format is not supported.
 */
inline bool convertToRgba(const cv::Mat &src, cv::Mat &dst)
{
    // cvtColor() would allocate a new image for a dst that does not fit, and the
    // caller would never see the pixels it expects in its own buffer
    if (src.empty() || dst.empty() || dst.type() != CV_8UC4 || dst.size() != src.size())
        return false;

    cv::Mat src8;
    if (src.depth() == CV_8U) {
        src8 = src;
    } else if (src.depth() == CV_16U) {
        src.convertTo(src8, CV_8U, 1.0 / 256.0);
    } else if (src.depth() == CV_32F || src.depth() == CV_64F) {
        src.convertTo(src8, CV_8U, 255.0);
    } else {
        return false;
    }

    switch (src8.channels()) {
    case 1:
        cv::cvtColor(src8, dst, cv::COLOR_GRAY2RGBA);
        return true;
    case 3:
        cv::cvtColor(src8, dst, cv::COLOR_BGR2RGBA);
        return true;
    case 4:
        // the 4th byte is often just padding (BGRx), and video has no transparency anyway
        cv::cvtColor(src8, dst, cv::COLOR_BGRA2RGBA);
        cv::bitwise_or(dst, cv::Scalar(0, 0, 0, 255), dst);
        return true;
    default:
        return false;
    }
}

} // namespace Syntalos::P5
