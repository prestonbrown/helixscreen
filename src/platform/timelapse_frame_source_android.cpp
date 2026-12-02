// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The Android backend of the timelapse player: the NDK's MediaExtractor reads
// the (downloaded) file, a hardware MediaCodec decodes it into an AImageReader
// surface, and each YUV_420_888 image is converted to the display's layout by
// YuvConverter. Android's CMake compiles this in place of
// src/print/timelapse_frame_source_ffmpeg.cpp.

#ifdef __ANDROID__

#include "timelapse_frame_source.h"

#if HELIX_HAS_TIMELAPSE_VIEWER

#include "timelapse_yuv.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <android/native_window.h>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <fcntl.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaExtractor.h>
#include <media/NdkMediaFormat.h>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>

namespace helix::timelapse {

namespace {

using Clock = std::chrono::steady_clock;

// MediaFormat keys by value: the NDK's named constants for the color keys
// only exist from API 28, and the app's floor is 24.
constexpr const char* kKeyMime = "mime";
constexpr const char* kKeyWidth = "width";
constexpr const char* kKeyHeight = "height";
constexpr const char* kKeyDurationUs = "durationUs";
constexpr const char* kKeyFrameRate = "frame-rate";
constexpr const char* kKeyColorStandard = "color-standard";
constexpr const char* kKeyColorRange = "color-range";

// Images the reader holds at most: the one being converted and one arriving.
constexpr int32_t kReaderImages = 3;
// How long a dequeueOutputBuffer() may block while nothing else is due.
constexpr int64_t kOutputWaitUs = 5000;
// A rendered frame the reader never receives is given up on after this.
constexpr auto kImageLostAfter = std::chrono::milliseconds(500);
// A decoder that takes input but returns nothing for this long is stuck.
constexpr auto kStallAfter = std::chrono::seconds(5);
// Input buffers queued per next_frame() pass, so one pass never starves output.
constexpr int kInputsPerPass = 4;

/// An open file and the extractor reading it, with its first video track selected.
struct Demuxer {
    int fd = -1;
    AMediaExtractor* extractor = nullptr;
    AMediaFormat* format = nullptr; ///< the video track's format
    std::string mime;

    Demuxer() = default;
    Demuxer(const Demuxer&) = delete;
    Demuxer& operator=(const Demuxer&) = delete;
    ~Demuxer() {
        reset();
    }

    void reset() {
        if (format) {
            AMediaFormat_delete(format);
            format = nullptr;
        }
        if (extractor) {
            AMediaExtractor_delete(extractor);
            extractor = nullptr;
        }
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
        mime.clear();
    }

    bool open(const std::string& path) {
        reset();
        fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        struct stat st {};
        if (fd < 0 || fstat(fd, &st) != 0) {
            spdlog::warn("[TimelapsePlayer] Cannot open {}: {}", path, strerror(errno));
            return false;
        }
        extractor = AMediaExtractor_new();
        if (!extractor ||
            AMediaExtractor_setDataSourceFd(extractor, fd, 0, st.st_size) != AMEDIA_OK) {
            spdlog::warn("[TimelapsePlayer] MediaExtractor cannot read {}", path);
            return false;
        }
        const size_t tracks = AMediaExtractor_getTrackCount(extractor);
        for (size_t i = 0; i < tracks; ++i) {
            AMediaFormat* f = AMediaExtractor_getTrackFormat(extractor, i);
            const char* m = nullptr;
            if (f && AMediaFormat_getString(f, kKeyMime, &m) && m &&
                std::strncmp(m, "video/", 6) == 0) {
                AMediaExtractor_selectTrack(extractor, i);
                format = f;
                mime = m;
                return true;
            }
            if (f) {
                AMediaFormat_delete(f);
            }
        }
        spdlog::warn("[TimelapsePlayer] {} has no video track", path);
        return false;
    }
};

int32_t format_int(AMediaFormat* format, const char* key, int32_t fallback = 0) {
    int32_t value = 0;
    return AMediaFormat_getInt32(format, key, &value) ? value : fallback;
}

bool decoder_exists(const char* mime) {
    AMediaCodec* codec = AMediaCodec_createDecoderByType(mime);
    if (!codec) {
        return false;
    }
    AMediaCodec_delete(codec);
    return true;
}

class MediaCodecFrameSource : public FrameSource {
  public:
    explicit MediaCodecFrameSource(std::string path) : path_(std::move(path)) {}
    ~MediaCodecFrameSource() override {
        close(true);
    }
    MediaCodecFrameSource(const MediaCodecFrameSource&) = delete;
    MediaCodecFrameSource& operator=(const MediaCodecFrameSource&) = delete;

    bool open(double start_s, FrameSize out, RawPixelFormat format) override;
    FrameRead next_frame(std::vector<uint8_t>& dst, int timeout_ms) override;
    void close(bool interrupted) override;

  private:
    static void on_image_available(void* context, AImageReader*);
    void feed_input();
    void drain_output(int64_t wait_us);
    /// Convert the reader's next image into @p dst; false when none is waiting.
    bool take_image(std::vector<uint8_t>& dst, bool& converted);
    void update_matrix(AMediaFormat* format);

    std::string path_;
    Demuxer demux_;
    AMediaCodec* codec_ = nullptr;
    AImageReader* reader_ = nullptr;
    AImageReader_ImageListener listener_{};

    std::mutex mutex_;
    std::condition_variable image_cv_;
    int images_ready_ = 0; ///< guarded by mutex_; the reader's thread adds

    FrameSize out_;
    RawPixelFormat format_ = RawPixelFormat::Xrgb8888;
    YuvMatrix matrix_ = YuvMatrix::Bt709;
    YuvConverter converter_;
    int64_t target_us_ = 0;
    bool input_eos_ = false;
    bool output_eos_ = false;
    bool in_flight_ = false; ///< a frame was rendered and its image has not arrived
    Clock::time_point in_flight_since_;
    Clock::time_point last_progress_;
    size_t frames_ = 0;
};

void MediaCodecFrameSource::on_image_available(void* context, AImageReader*) {
    auto* self = static_cast<MediaCodecFrameSource*>(context);
    {
        std::lock_guard<std::mutex> lock(self->mutex_);
        ++self->images_ready_;
    }
    self->image_cv_.notify_all();
}

void MediaCodecFrameSource::update_matrix(AMediaFormat* format) {
    const int height = format_int(format, kKeyHeight, out_.height);
    matrix_ = yuv_matrix_for(format_int(format, kKeyColorStandard),
                             format_int(format, kKeyColorRange), height);
}

bool MediaCodecFrameSource::open(double start_s, FrameSize out, RawPixelFormat format) {
    close(true);
    if (!demux_.open(path_)) {
        close(true);
        return false;
    }
    const int32_t width = format_int(demux_.format, kKeyWidth);
    const int32_t height = format_int(demux_.format, kKeyHeight);
    codec_ = AMediaCodec_createDecoderByType(demux_.mime.c_str());
    if (!codec_ || width <= 0 || height <= 0) {
        spdlog::warn("[TimelapsePlayer] No {} decoder on this device for {}", demux_.mime, path_);
        close(true);
        return false;
    }
    if (AImageReader_new(width, height, AIMAGE_FORMAT_YUV_420_888, kReaderImages, &reader_) !=
        AMEDIA_OK) {
        spdlog::warn("[TimelapsePlayer] Cannot create a {}x{} image reader", width, height);
        reader_ = nullptr;
        close(true);
        return false;
    }
    listener_.context = this;
    listener_.onImageAvailable = &MediaCodecFrameSource::on_image_available;
    AImageReader_setImageListener(reader_, &listener_);
    ANativeWindow* window = nullptr;
    if (AImageReader_getWindow(reader_, &window) != AMEDIA_OK ||
        AMediaCodec_configure(codec_, demux_.format, window, nullptr, 0) != AMEDIA_OK ||
        AMediaCodec_start(codec_) != AMEDIA_OK) {
        spdlog::warn("[TimelapsePlayer] {} decoder would not start for {}", demux_.mime, path_);
        close(true);
        return false;
    }

    out_ = out;
    format_ = format;
    update_matrix(demux_.format);
    target_us_ = static_cast<int64_t>(start_s * 1e6);
    if (target_us_ > 0) {
        // Decoding starts at the keyframe before the target; next_frame()
        // drops what lies before it.
        AMediaExtractor_seekTo(demux_.extractor, target_us_, AMEDIAEXTRACTOR_SEEK_PREVIOUS_SYNC);
    }
    input_eos_ = false;
    output_eos_ = false;
    in_flight_ = false;
    frames_ = 0;
    last_progress_ = Clock::now();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        images_ready_ = 0;
    }
    spdlog::debug("[TimelapsePlayer] {} decoding {}x{} from {:.1f}s", demux_.mime, width, height,
                  start_s);
    return true;
}

void MediaCodecFrameSource::feed_input() {
    for (int i = 0; i < kInputsPerPass && !input_eos_; ++i) {
        const ssize_t idx = AMediaCodec_dequeueInputBuffer(codec_, 0);
        if (idx < 0) {
            return;
        }
        size_t capacity = 0;
        uint8_t* buf = AMediaCodec_getInputBuffer(codec_, static_cast<size_t>(idx), &capacity);
        const ssize_t n =
            buf ? AMediaExtractor_readSampleData(demux_.extractor, buf, capacity) : -1;
        if (n < 0) {
            AMediaCodec_queueInputBuffer(codec_, static_cast<size_t>(idx), 0, 0, 0,
                                         AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
            input_eos_ = true;
            return;
        }
        const int64_t pts = AMediaExtractor_getSampleTime(demux_.extractor);
        AMediaCodec_queueInputBuffer(codec_, static_cast<size_t>(idx), 0, static_cast<size_t>(n),
                                     static_cast<uint64_t>(pts < 0 ? 0 : pts), 0);
        AMediaExtractor_advance(demux_.extractor);
    }
}

void MediaCodecFrameSource::drain_output(int64_t wait_us) {
    AMediaCodecBufferInfo info{};
    const ssize_t idx = AMediaCodec_dequeueOutputBuffer(codec_, &info, wait_us);
    if (idx >= 0) {
        last_progress_ = Clock::now();
        // Frames before the seek target decode (they are needed as references)
        // but are never shown.
        const bool show = info.size > 0 && info.presentationTimeUs + 1000 >= target_us_;
        AMediaCodec_releaseOutputBuffer(codec_, static_cast<size_t>(idx), show);
        if (show) {
            in_flight_ = true;
            in_flight_since_ = Clock::now();
        }
        if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) {
            output_eos_ = true;
        }
    } else if (idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
        if (AMediaFormat* f = AMediaCodec_getOutputFormat(codec_)) {
            update_matrix(f);
            AMediaFormat_delete(f);
        }
    }
}

bool MediaCodecFrameSource::take_image(std::vector<uint8_t>& dst, bool& converted) {
    AImage* image = nullptr;
    if (AImageReader_acquireNextImage(reader_, &image) != AMEDIA_OK || !image) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        images_ready_ = images_ready_ > 0 ? images_ready_ - 1 : 0;
    }
    in_flight_ = false;
    last_progress_ = Clock::now();

    YuvImage yuv;
    AImageCropRect crop{};
    int32_t fmt = 0;
    bool ok = AImage_getFormat(image, &fmt) == AMEDIA_OK && fmt == AIMAGE_FORMAT_YUV_420_888 &&
              AImage_getWidth(image, &yuv.width) == AMEDIA_OK &&
              AImage_getHeight(image, &yuv.height) == AMEDIA_OK &&
              AImage_getCropRect(image, &crop) == AMEDIA_OK;
    YuvPlane* planes[3] = {&yuv.y, &yuv.u, &yuv.v};
    for (int i = 0; ok && i < 3; ++i) {
        uint8_t* data = nullptr;
        int len = 0;
        ok = AImage_getPlaneData(image, i, &data, &len) == AMEDIA_OK &&
             AImage_getPlaneRowStride(image, i, &planes[i]->row_stride) == AMEDIA_OK &&
             AImage_getPlanePixelStride(image, i, &planes[i]->pixel_stride) == AMEDIA_OK;
        planes[i]->data = data;
    }
    converted =
        ok && converter_.convert(crop_yuv(yuv, {crop.left, crop.top, crop.right, crop.bottom}),
                                 out_, format_, matrix_, dst);
    if (!converted) {
        spdlog::warn("[TimelapsePlayer] Cannot convert a {}x{} image (format {:#x}) from {}",
                     yuv.width, yuv.height, fmt, path_);
    }
    AImage_delete(image);
    return true;
}

FrameRead MediaCodecFrameSource::next_frame(std::vector<uint8_t>& dst, int timeout_ms) {
    if (!codec_) {
        return FrameRead::End;
    }
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    while (true) {
        bool converted = false;
        if (take_image(dst, converted)) {
            if (!converted) {
                return FrameRead::End;
            }
            ++frames_;
            return FrameRead::Frame;
        }
        if (output_eos_ && !in_flight_) {
            return FrameRead::End;
        }

        const auto now = Clock::now();
        if (in_flight_ && now - in_flight_since_ > kImageLostAfter) {
            spdlog::debug("[TimelapsePlayer] A rendered frame never reached the reader");
            in_flight_ = false;
        }
        if (now - last_progress_ > kStallAfter) {
            spdlog::warn("[TimelapsePlayer] Decoder stalled on {}", path_);
            return FrameRead::End;
        }
        if (now >= deadline) {
            return FrameRead::Timeout;
        }

        feed_input();
        if (!in_flight_) {
            // One frame at a time: the next is rendered once this one is taken.
            drain_output(kOutputWaitUs);
        }
        if (in_flight_) {
            std::unique_lock<std::mutex> lock(mutex_);
            image_cv_.wait_until(lock, std::min(deadline, now + kImageLostAfter),
                                 [this] { return images_ready_ > 0; });
        }
    }
}

void MediaCodecFrameSource::close(bool interrupted) {
    if (codec_) {
        AMediaCodec_stop(codec_);
        AMediaCodec_delete(codec_);
        codec_ = nullptr;
        spdlog::debug("[TimelapsePlayer] Decoder done after {} frames{}", frames_,
                      interrupted ? " (interrupted)" : "");
    }
    if (reader_) {
        AImageReader_setImageListener(reader_, nullptr);
        AImageReader_delete(reader_);
        reader_ = nullptr;
    }
    demux_.reset();
    in_flight_ = false;
}

} // namespace

// --- The backend ---

bool player_backend_available() {
    // The decoders a device has never change while the app runs.
    static const bool available = decoder_exists("video/avc");
    return available;
}

std::unique_ptr<FrameSource> make_frame_source(const std::string& path) {
    return std::make_unique<MediaCodecFrameSource>(path);
}

std::optional<VideoInfo> probe_video(const std::string& path, const std::atomic<bool>& cancel) {
    Demuxer demux;
    if (!demux.open(path)) {
        return std::nullopt;
    }
    VideoInfo info;
    info.width = format_int(demux.format, kKeyWidth);
    info.height = format_int(demux.format, kKeyHeight);
    if (info.width <= 0 || info.height <= 0) {
        return std::nullopt;
    }
    int64_t duration_us = 0;
    if (AMediaFormat_getInt64(demux.format, kKeyDurationUs, &duration_us) && duration_us > 0) {
        info.duration_s = static_cast<double>(duration_us) / 1e6;
    }
    int32_t rate_i = 0;
    float rate_f = 0.0F;
    if (AMediaFormat_getInt32(demux.format, kKeyFrameRate, &rate_i) && rate_i > 0) {
        info.fps = rate_i;
    } else if (AMediaFormat_getFloat(demux.format, kKeyFrameRate, &rate_f) && rate_f > 0) {
        info.fps = rate_f;
    } else if (info.duration_s > 0) {
        // No rate in the container: count the track's samples. Walking the
        // sample table reads no frame data.
        int64_t samples = 0;
        while (!cancel.load() && AMediaExtractor_getSampleTime(demux.extractor) >= 0) {
            ++samples;
            if (!AMediaExtractor_advance(demux.extractor)) {
                break;
            }
        }
        if (samples > 0) {
            info.fps = static_cast<double>(samples) / info.duration_s;
        }
    }
    spdlog::debug("[TimelapsePlayer] {} probed: {} {}x{} {:.2f} fps {:.1f}s", path, demux.mime,
                  info.width, info.height, info.fps, info.duration_s);
    return info;
}

} // namespace helix::timelapse

#endif // HELIX_HAS_TIMELAPSE_VIEWER

#endif // __ANDROID__
