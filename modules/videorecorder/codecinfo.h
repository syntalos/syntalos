/*
 * Copyright (C) 2024-2026 Matthias Klumpp <matthias@tenstral.net>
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

#ifndef CODECINFO_H
#define CODECINFO_H

// This file is private to videowriter.cpp - everything else must use CodecProperties.

#include <iterator>

#include "videowriter.h"

/**
 * Everything we know about a video codec and the encoders that we use for it.
 */
struct VideoCodecInfo {
    VideoCodec codec;
    const char *swEncoder;    // FFmpeg name of the software encoder
    const char *vaapiEncoder; // FFmpeg name of the VA-API encoder, NULL if we support none
    CodecProperties::LosslessMode lossless;
    bool slicing; // false if the codec needs init frames
    bool avi;     // codec may be stored in an AVI container
    int qualityMin;
    int qualityMax;
    int quality;     // default quality
    int bitrateKbps; // default bitrate

    // Speed preset of the software encoder: the encoder option to set, our default value and all
    // values that we offer, separated by spaces and ordered from slowest to fastest.
    const char *presetOption = nullptr;
    const char *presetDefault = nullptr;
    const char *presetValues = nullptr;

    int swMaxFps = 0; // highest framerate the software encoder accepts, 0 if it has no limit
};

// libx264 and libx265 use the same preset names ("placebo" is intentionally not offered)
inline constexpr char X26X_SPEED_PRESETS[] = "veryslow slower slow medium fast faster veryfast superfast ultrafast";

// clang-format: off
/**
 * The parameter definitions of the codecs we support, their encoders and default settings.
 */
inline constexpr VideoCodecInfo VIDEO_CODEC_INFO[] = {
    {
     .codec = VideoCodec::Raw,
     .swEncoder = "rawvideo",
     .vaapiEncoder = nullptr,
     .lossless = CodecProperties::Always,
     .slicing = true,
     .avi = true,
     .qualityMin = 0,
     .qualityMax = 0,
     .quality = 0,
     .bitrateKbps = 8000,
     },
    {
     .codec = VideoCodec::FFV1,
     .swEncoder = "ffv1",
     .vaapiEncoder = nullptr,
     .lossless = CodecProperties::Always,
     .slicing = true,
     .avi = false,
     .qualityMin = 0,
     .qualityMax = 0,
     .quality = 0,
     .bitrateKbps = 8000,
     },
    // very fast lossless codec, used as intermediate format for deferred encoding
    {
     .codec = VideoCodec::FFVHuff,
     .swEncoder = "ffvhuff",
     .vaapiEncoder = nullptr,
     .lossless = CodecProperties::Always,
     .slicing = true,
     .avi = false,
     .qualityMin = 0,
     .qualityMax = 0,
     .quality = 0,
     .bitrateKbps = 8000,
     },
    // We only use SVT-AV1 for AV1 encoding, because it is much faster and even
    // produced better quality images while encoding live (aom-av1 is not really
    // suitable for live encoding tasks).
    {
     .codec = VideoCodec::AV1,
     .swEncoder = "libsvtav1",
     .vaapiEncoder = "av1_vaapi",
     .lossless = CodecProperties::Option,
     .slicing = false,
     .avi = false,
     .qualityMin = 63,
     .qualityMax = 0,
     .quality = 24,
     .bitrateKbps = 8000,
     .presetOption = "preset",
     .presetDefault = "8",
     .presetValues = "0 1 2 3 4 5 6 7 8 9 10 11 12 13",
     .swMaxFps = 240,
     },
    {
     .codec = VideoCodec::VP9,
     .swEncoder = "libvpx-vp9",
     .vaapiEncoder = "vp9_vaapi",
     .lossless = CodecProperties::Option,
     .slicing = false,
     .avi = false,
     .qualityMin = 63,
     .qualityMax = 0,
     .quality = 24,
     .bitrateKbps = 128 * 1000,
     .presetOption = "cpu-used",
     .presetDefault = "6",
     .presetValues = "0 1 2 3 4 5 6 7 8",
     },
    {
     .codec = VideoCodec::H264,
     .swEncoder = "libx264",
     .vaapiEncoder = "h264_vaapi",
     .lossless = CodecProperties::Option,
     .slicing = false,
     .avi = false,
     .qualityMin = 51,
     .qualityMax = 0,
     .quality = 24,
     .bitrateKbps = 8000,
     .presetOption = "preset",
     .presetDefault = "medium",
     .presetValues = X26X_SPEED_PRESETS,
     },
    {
     .codec = VideoCodec::HEVC,
     .swEncoder = "libx265",
     .vaapiEncoder = "hevc_vaapi",
     .lossless = CodecProperties::Option,
     .slicing = false,
     .avi = false,
     .qualityMin = 51,
     .qualityMax = 0,
     .quality = 24,
     .bitrateKbps = 8000,
     .presetOption = "preset",
     .presetDefault = "veryfast",
     .presetValues = X26X_SPEED_PRESETS,
     },
    {
     .codec = VideoCodec::MPEG4,
     .swEncoder = "mpeg4",
     .vaapiEncoder = nullptr,
     .lossless = CodecProperties::Never,
     .slicing = true,
     .avi = true,
     .qualityMin = 31,
     .qualityMax = 0,
     .quality = 3,
     .bitrateKbps = 8000,
     },
};
// clang-format: on

// every codec needs exactly one entry
static_assert(std::size(VIDEO_CODEC_INFO) == static_cast<size_t>(VideoCodec::Last) - 1);

/**
 * Find the information for a codec, returns NULL if we do not support it.
 */
inline const VideoCodecInfo *videoCodecInfo(VideoCodec codec)
{
    for (const auto &info : VIDEO_CODEC_INFO) {
        if (info.codec == codec)
            return &info;
    }
    return nullptr;
}

#endif // CODECINFO_H
