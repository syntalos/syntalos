/*
 * Copyright (C) 2019-2026 Matthias Klumpp <matthias@tenstral.net>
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

#ifndef VIDEOWRITER_H
#define VIDEOWRITER_H

#include <chrono>
#include <expected>
#include <memory>
#include <string>

#include "logging.h"
#include "datactl/edlstorage.h"
#include "datactl/frametype.h"

using namespace Syntalos;

/**
 * @brief The VideoContainer enum
 *
 * Video container formats that we support in VideoWriter.
 * Each container must be compatible with every codec type
 * that we also support.
 */
enum class VideoContainer {
    Unknown,
    Matroska,
    AVI,
    Last
};
Q_DECLARE_METATYPE(VideoContainer);

std::string videoContainerToString(VideoContainer container);
VideoContainer stringToVideoContainer(const std::string &str);

/**
 * @brief The VideoCodec enum
 *
 * Video codecs that we support in VideoWriter.
 * Each codec must be compatible with every container type
 * that we also support, to avoid unnecessary user confusion and
 * API errors.
 * Currently, the only permanent exception to this rule is the "Raw" encoder,
 * which only supports the AVI container.
 */
enum class VideoCodec {
    Unknown,
    Raw,
    FFV1,
    AV1,
    VP9,
    H264,
    HEVC,
    MPEG4,
    FFVHuff,
    Last
};
Q_DECLARE_METATYPE(VideoCodec);

std::string videoCodecToString(VideoCodec codec);
VideoCodec stringToVideoCodec(const std::string &str);

/**
 * @brief The CodecProperties class
 *
 * Define default properties for a codec and allow user to change
 * certain values to tune a codec to a specific application.
 */
class CodecProperties
{
public:
    explicit CodecProperties(VideoCodec codec = VideoCodec::FFV1);
    explicit CodecProperties(const QVariantHash &v);
    ~CodecProperties();

    CodecProperties(const CodecProperties &rhs);
    CodecProperties &operator=(const CodecProperties &rhs);

    enum LosslessMode {
        Option,
        Always,
        Never
    };

    enum EncoderMode {
        None,
        ConstantQuality,
        ConstantBitrate
    };
    static QString modeToString(EncoderMode mode);
    static EncoderMode stringToMode(const QString &str);

    VideoCodec codec() const;

    LosslessMode losslessMode() const;
    bool isLossless() const;
    /// Codecs that are Always/Never lossless keep their fixed value, only Option honors @p enabled.
    void setLossless(bool enabled);

    /**
     * Whether color frames should be stored in an RGB format instead of being converted
     * to subsampled YUV. This is required for bit-exact color, but produces bigger files
     * and needs noticeably more CPU time. It only applies to lossless recordings, has no
     * effect on grayscale ones, and not every codec and container combination can honor
     * it - use VideoWriter::hasExactColors() to find out what a running recording actually does.
     */
    bool exactColors() const;
    void setExactColors(bool enabled);

    bool canUseVaapi() const;
    bool useVaapi() const;
    void setUseVaapi(bool enabled);
    void setRenderNode(const QString &node);
    QString renderNode() const;

    int threadCount() const;
    void setThreadCount(int n);

    bool allowsSlicing() const;
    bool allowsAviContainer() const;

    EncoderMode mode() const;
    void setMode(EncoderMode mode);

    int qualityMin() const;
    int qualityMax() const;
    int quality() const;
    void setQuality(int q);

    /**
     * The speed presets of the software encoder for this codec, ordered from slowest
     * (best compression) to fastest. Empty if the encoder has no such setting.
     */
    QStringList speedPresets() const;
    /**
     * The preset that will be used. Empty if there is none, which is also the case while
     * VA-API is in use, as the hardware encoders have no speed presets.
     */
    QString speedPreset() const;
    void setSpeedPreset(const QString &preset);

    int bitrateKbps() const;
    void setBitrateKbps(int bitrate);

    QVariantHash toVariant() const;

private:
    class Private;
    std::unique_ptr<Private> d;
};

QMap<QString, QString> findVideoRenderNodes();

/**
 * Check whether color frames can be stored without a lossy color conversion when using
 * the given codec and container, i.e. whether CodecProperties::exactColors() has any
 * effect on the resulting recording.
 */
bool videoCodecCanStoreExactColors(VideoCodec codec, VideoContainer container);

/**
 * @brief The VideoWriter class
 *
 * A simple class to write OpenCV matrices to disk as quickly as possible,
 * with a pleasant but very simplified API and all the nasty video encoding
 * issues hidden away.
 * This class intentionally supports only few container/codec formats and options.
 */
class VideoWriter
{
public:
    explicit VideoWriter();
    ~VideoWriter();

    void setLogger(QuillLogger *logger);

    void initialize(
        const QString &fname,
        const QString &modName,
        const QString &sourceModName,
        const Uuid &collectionId,
        const QString &subjectName,
        int width,
        int height,
        double fps,
        int imgDepth,
        bool hasColor,
        bool saveTimestamps = true);
    std::expected<void, std::string> finalize();
    bool initialized() const;
    bool startNewSection(const QString &fname);

    std::chrono::microseconds captureStartTimestamp() const;
    void setCaptureStartTimestamp(const std::chrono::microseconds &startTimestamp);
    void setTsyncFileCreationTimeOverride(const EdlDateTime &dt);

    bool encodeFrame(const cv::Mat &frame, const std::chrono::microseconds &timestamp);

    /**
     * Whether the frames are actually stored without any lossy pixel format conversion,
     * i.e. whether this recording preserves the input frames bit-exactly. This may be
     * false even when CodecProperties::exactColors() was requested, if the selected
     * encoder or container can not store the frames in their original format.
     */
    bool hasExactColors() const;

    CodecProperties codecProps() const;
    void setCodec(VideoCodec codec);
    void setCodecProps(CodecProperties props);
    QString selectedEncoderName() const;

    VideoContainer container() const;
    void setContainer(VideoContainer container);

    int width() const;
    int height() const;
    double fps() const;

    uint fileSliceInterval() const;
    void setFileSliceInterval(uint minutes);

    std::string lastError() const;

private:
    class Private;
    std::unique_ptr<Private> d;
    Q_DISABLE_COPY(VideoWriter)

    void initializeHWAccell();
    void initializeInternal();
    std::expected<void, std::string> finalizeInternal(bool writeTrailer);
    bool prepareFrame(const cv::Mat &inImage);
};

#endif // VIDEOWRITER_H
