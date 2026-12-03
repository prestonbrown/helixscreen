// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The Android backend of the timelapse player: the NDK's MediaExtractor reads
// the file (local, downloaded, or streamed by range through a custom data
// source on API 28 and up) and a hardware MediaCodec decodes it, into an
// AImageReader surface (YUV_420_888) where the decoder can allocate one, else
// into its own ByteBuffers in a planar or NV12 layout. YuvConverter turns each
// image into the display's layout. Android's CMake compiles this in place of
// src/print/timelapse_frame_source_ffmpeg.cpp.

#ifdef __ANDROID__

#include "timelapse_frame_source.h"

#if HELIX_HAS_TIMELAPSE_VIEWER

#include "timelapse_stream.h"
#include "timelapse_yuv.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <android/api-level.h>
#include <android/hardware_buffer.h>
#include <android/native_window.h>
#include <cerrno>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <map>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaExtractor.h>
#include <media/NdkMediaFormat.h>
#include <mutex>
#include <optional>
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
constexpr const char* kKeyColorFormat = "color-format";
constexpr const char* kKeyStride = "stride";
constexpr const char* kKeySliceHeight = "slice-height";
constexpr const char* kKeyCropLeft = "crop-left";
constexpr const char* kKeyCropTop = "crop-top";
constexpr const char* kKeyCropRight = "crop-right";
constexpr const char* kKeyCropBottom = "crop-bottom";
constexpr const char* kKeyImageData = "image-data";

// CodecCapabilities.COLOR_FormatYUV420Flexible: the decoder picks a 4:2:0
// layout and names it in its output format.
constexpr int32_t kColorFormatYuv420Flexible = 0x7F420888;

// The reader's buffer count is the decoder's whole output queue: OMX decoders
// ask for their reference frames plus a margin (MediaTek's AVC decoder wants
// 7 to 10), so a small reader fails at start with "allocate buffers".
constexpr int32_t kReaderImages = 16;
constexpr int32_t kReaderImagesLarge = 24;
// How long a dequeueOutputBuffer() may block while nothing else is due.
constexpr int64_t kOutputWaitUs = 5000;
// A rendered frame the reader never receives is given up on after this.
constexpr auto kImageLostAfter = std::chrono::milliseconds(500);
// A decoder that takes input but returns nothing for this long is stuck.
constexpr double kStallAfterS = 5.0;
// Input buffers queued per next_frame() pass, so one pass never starves output.
constexpr int kInputsPerPass = 4;

/// The NDK's custom data source, looked up at run time: it is API 28 and the
/// app's floor is 24. Missing on older systems, which download instead.
struct CustomSourceApi {
    using ReadAtFn = ssize_t (*)(void* userdata, off64_t offset, void* buffer, size_t size);
    using GetSizeFn = ssize_t (*)(void* userdata);
    using CloseFn = void (*)(void* userdata);

    AMediaDataSource* (*create)() = nullptr;
    void (*destroy)(AMediaDataSource*) = nullptr;
    void (*set_userdata)(AMediaDataSource*, void*) = nullptr;
    void (*set_read_at)(AMediaDataSource*, ReadAtFn) = nullptr;
    void (*set_get_size)(AMediaDataSource*, GetSizeFn) = nullptr;
    void (*set_close)(AMediaDataSource*, CloseFn) = nullptr;
    media_status_t (*attach)(AMediaExtractor*, AMediaDataSource*) = nullptr;

    [[nodiscard]] bool usable() const {
        return create && destroy && set_userdata && set_read_at && set_get_size && set_close &&
               attach;
    }
};

const CustomSourceApi& custom_source_api() {
    static const CustomSourceApi api = [] {
        CustomSourceApi a;
        void* lib = dlopen("libmediandk.so", RTLD_NOW | RTLD_NOLOAD);
        if (!lib) {
            lib = dlopen("libmediandk.so", RTLD_NOW);
        }
        if (!lib) {
            return a;
        }
        a.create = reinterpret_cast<decltype(a.create)>(dlsym(lib, "AMediaDataSource_new"));
        a.destroy = reinterpret_cast<decltype(a.destroy)>(dlsym(lib, "AMediaDataSource_delete"));
        a.set_userdata =
            reinterpret_cast<decltype(a.set_userdata)>(dlsym(lib, "AMediaDataSource_setUserdata"));
        a.set_read_at =
            reinterpret_cast<decltype(a.set_read_at)>(dlsym(lib, "AMediaDataSource_setReadAt"));
        a.set_get_size =
            reinterpret_cast<decltype(a.set_get_size)>(dlsym(lib, "AMediaDataSource_setGetSize"));
        a.set_close =
            reinterpret_cast<decltype(a.set_close)>(dlsym(lib, "AMediaDataSource_setClose"));
        a.attach =
            reinterpret_cast<decltype(a.attach)>(dlsym(lib, "AMediaExtractor_setDataSourceCustom"));
        return a;
    }();
    return api;
}

// The extractor calls these from its own threads (binder threads when it runs
// out of process); StreamedVideo is thread-safe and fails fast once cancelled.
ssize_t stream_read_at(void* userdata, off64_t offset, void* buffer, size_t size) {
    if (offset < 0) {
        return -1;
    }
    auto* video = static_cast<StreamedVideo*>(userdata);
    const size_t capped = std::min<size_t>(size, static_cast<size_t>(SSIZE_MAX));
    return static_cast<ssize_t>(
        video->read_at(static_cast<uint64_t>(offset), static_cast<uint8_t*>(buffer), capped));
}

ssize_t stream_get_size(void* userdata) {
    const std::optional<uint64_t> size = static_cast<StreamedVideo*>(userdata)->size();
    if (!size || *size > static_cast<uint64_t>(SSIZE_MAX)) {
        return -1;
    }
    return static_cast<ssize_t>(*size);
}

void stream_close(void* /*userdata*/) {}

/// An open file and the extractor reading it, with its first video track selected.
struct Demuxer {
    int fd = -1;
    AMediaDataSource* source = nullptr; ///< a stream's data source, deleted after the extractor
    AMediaExtractor* extractor = nullptr;
    AMediaFormat* format = nullptr; ///< the video track's format
    size_t track = 0;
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
        if (source) {
            custom_source_api().destroy(source);
            source = nullptr;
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
        return select_video_track(path);
    }

    /// Reads @p video through a custom data source; false when this system has none.
    bool open(StreamedVideo& video) {
        reset();
        const CustomSourceApi& api = custom_source_api();
        if (!api.usable()) {
            spdlog::warn("[TimelapsePlayer] No custom MediaExtractor source on this system");
            return false;
        }
        source = api.create();
        extractor = AMediaExtractor_new();
        if (!source || !extractor) {
            return false;
        }
        api.set_userdata(source, &video);
        api.set_read_at(source, stream_read_at);
        api.set_get_size(source, stream_get_size);
        api.set_close(source, stream_close);
        if (api.attach(extractor, source) != AMEDIA_OK) {
            spdlog::warn("[TimelapsePlayer] MediaExtractor cannot read the stream of {}",
                         video.name());
            return false;
        }
        return select_video_track(video.name());
    }

    bool select_video_track(const std::string& label) {
        const size_t tracks = AMediaExtractor_getTrackCount(extractor);
        for (size_t i = 0; i < tracks; ++i) {
            AMediaFormat* f = AMediaExtractor_getTrackFormat(extractor, i);
            const char* m = nullptr;
            if (f && AMediaFormat_getString(f, kKeyMime, &m) && m &&
                std::strncmp(m, "video/", 6) == 0) {
                AMediaExtractor_selectTrack(extractor, i);
                format = f;
                track = i;
                mime = m;
                return true;
            }
            if (f) {
                AMediaFormat_delete(f);
            }
        }
        spdlog::warn("[TimelapsePlayer] {} has no video track", label);
        return false;
    }
};

int32_t format_int(AMediaFormat* format, const char* key, int32_t fallback = 0) {
    int32_t value = 0;
    return AMediaFormat_getInt32(format, key, &value) ? value : fallback;
}

/// How decoded frames leave the codec.
enum class Output {
    Surface, ///< rendered into an AImageReader
    Buffers, ///< read from the codec's own output buffers
};

/// One way of creating the image reader the decoder renders into.
struct ReaderTry {
    int32_t images;
    uint64_t usage; ///< 0: plain AImageReader_new()
};

using NewWithUsageFn = media_status_t (*)(int32_t, int32_t, int32_t, uint64_t, int32_t,
                                          AImageReader**);

/// AImageReader_newWithUsage() where the device has it (API 26 and up); the
/// app's floor is 24, so it is looked up rather than linked.
NewWithUsageFn new_with_usage() {
    static const NewWithUsageFn fn = [] {
        if (android_get_device_api_level() < 26) {
            return NewWithUsageFn{nullptr};
        }
        return reinterpret_cast<NewWithUsageFn>(dlsym(RTLD_DEFAULT, "AImageReader_newWithUsage"));
    }();
    return fn;
}

/// The readers to try, best first: CPU-readable buffers the compositor path
/// can also sample, then CPU-readable only, then a plain reader. Without
/// newWithUsage() only the plain reader, at two sizes.
std::vector<ReaderTry> reader_tries() {
    constexpr uint64_t kCpu = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN;
    constexpr uint64_t kGpu = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
    if (new_with_usage()) {
        return {{kReaderImages, kCpu | kGpu},
                {kReaderImages, kCpu},
                {kReaderImagesLarge, kCpu},
                {kReaderImages, 0}};
    }
    return {{kReaderImages, 0}, {kReaderImagesLarge, 0}};
}

/// What started for one MIME type's decoder.
struct StartedWith {
    Output output = Output::Surface;
    ReaderTry reader{};
};

/// What started, per MIME type, for the life of the process. A device's
/// decoders never change while the app runs, so every later open (a seek, the
/// next video) goes straight to what works instead of paying again for the
/// readers a vendor codec refuses.
class StartCache {
  public:
    std::optional<StartedWith> find(const std::string& mime) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = entries_.find(mime);
        return it == entries_.end() ? std::nullopt : std::optional<StartedWith>(it->second);
    }
    void remember(const std::string& mime, StartedWith how) {
        std::lock_guard<std::mutex> lock(mutex_);
        entries_[mime] = how;
    }

  private:
    std::mutex mutex_;
    std::map<std::string, StartedWith> entries_;
};

StartCache& start_cache() {
    static StartCache cache;
    return cache;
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
    MediaCodecFrameSource(std::string path, const std::atomic<bool>& cancel)
        : path_(std::move(path)), cancel_(cancel) {}
    /// Decodes @p stream, which outlives the source.
    MediaCodecFrameSource(StreamedVideo& stream, const std::atomic<bool>& cancel)
        : path_(stream.name()), stream_(&stream), cancel_(cancel) {}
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
    /// Create and start the decoder, rendering into a reader when one works
    /// and into its own buffers otherwise. Remembers what worked, so a seek
    /// reopens the same way at once.
    bool start_decoder(int32_t width, int32_t height);
    bool start_with_reader(int32_t width, int32_t height, const ReaderTry& how);
    bool start_with_buffers();
    void release_decoder();
    void feed_input();
    /// Take one output buffer, waiting up to @p wait_us. In Buffers mode a
    /// frame worth showing is converted into @p dst; true when it was.
    bool drain_output(int64_t wait_us, std::vector<uint8_t>& dst);
    void read_buffer_layout(AMediaFormat* format);

    /// Convert the reader's next image into @p dst; false when none is waiting.
    bool take_image(std::vector<uint8_t>& dst, bool& converted);
    /// The reader this run started with gave an image: later opens start with it.
    void remember_proven_reader();
    void update_matrix(AMediaFormat* format);

    std::string path_;
    StreamedVideo* stream_ = nullptr;
    Demuxer demux_;
    AMediaCodec* codec_ = nullptr;
    AImageReader* reader_ = nullptr;
    AImageReader_ImageListener listener_{};
    Output output_ = Output::Surface;
    ByteBufferLayout layout_;    ///< Buffers mode: the output format
    bool frame_failed_ = false;  ///< a frame could not be converted
    bool logged_output_ = false; ///< the first output buffer of this run was described
    size_t outputs_ = 0;         ///< output buffers this run, shown or not
    size_t empty_outputs_ = 0;   ///< of those, ones carrying no bytes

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
    StallWatch stall_{kStallAfterS};
    const std::atomic<bool>& cancel_;
    /// A reader start not yet remembered: it counts once an image has come out.
    std::optional<ReaderTry> unproven_reader_;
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
    if (!(stream_ ? demux_.open(*stream_) : demux_.open(path_))) {
        close(true);
        return false;
    }
    const int32_t width = format_int(demux_.format, kKeyWidth);
    const int32_t height = format_int(demux_.format, kKeyHeight);
    if (width <= 0 || height <= 0 || !start_decoder(width, height)) {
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
    frame_failed_ = false;
    logged_output_ = false;
    outputs_ = 0;
    empty_outputs_ = 0;
    frames_ = 0;
    stall_.reset(monotonic_seconds());
    {
        std::lock_guard<std::mutex> lock(mutex_);
        images_ready_ = 0;
    }
    spdlog::debug("[TimelapsePlayer] {} decoding {}x{} from {:.1f}s", demux_.mime, width, height,
                  start_s);
    return true;
}

bool MediaCodecFrameSource::start_with_reader(int32_t width, int32_t height, const ReaderTry& how) {
    codec_ = AMediaCodec_createDecoderByType(demux_.mime.c_str());
    if (!codec_) {
        return false;
    }
    media_status_t made = AMEDIA_ERROR_UNKNOWN;
    if (how.usage != 0 && new_with_usage()) {
        made = new_with_usage()(width, height, AIMAGE_FORMAT_YUV_420_888, how.usage, how.images,
                                &reader_);
    } else if (how.usage == 0) {
        made = AImageReader_new(width, height, AIMAGE_FORMAT_YUV_420_888, how.images, &reader_);
    }
    if (made != AMEDIA_OK) {
        reader_ = nullptr;
        spdlog::debug("[TimelapsePlayer] No {}x{} reader ({} images, usage {:#x})", width, height,
                      how.images, how.usage);
        return false;
    }
    listener_.context = this;
    listener_.onImageAvailable = &MediaCodecFrameSource::on_image_available;
    AImageReader_setImageListener(reader_, &listener_);
    ANativeWindow* window = nullptr;
    if (AImageReader_getWindow(reader_, &window) != AMEDIA_OK ||
        AMediaCodec_configure(codec_, demux_.format, window, nullptr, 0) != AMEDIA_OK ||
        AMediaCodec_start(codec_) != AMEDIA_OK) {
        spdlog::debug("[TimelapsePlayer] {} decoder would not start on a reader ({} images, "
                      "usage {:#x})",
                      demux_.mime, how.images, how.usage);
        return false;
    }
    output_ = Output::Surface;
    return true;
}

bool MediaCodecFrameSource::start_with_buffers() {
    codec_ = AMediaCodec_createDecoderByType(demux_.mime.c_str());
    if (!codec_) {
        return false;
    }
    // The color format goes on a fresh copy of the track's format: an image
    // reader tried after this one configures from demux_.format, and API 24
    // has no way to take a key back off it.
    AMediaFormat* format = AMediaExtractor_getTrackFormat(demux_.extractor, demux_.track);
    if (!format) {
        return false;
    }
    AMediaFormat_setInt32(format, kKeyColorFormat, kColorFormatYuv420Flexible);
    const bool configured = AMediaCodec_configure(codec_, format, nullptr, nullptr, 0) == AMEDIA_OK;
    AMediaFormat_delete(format);
    if (!configured || AMediaCodec_start(codec_) != AMEDIA_OK) {
        return false;
    }
    output_ = Output::Buffers;
    layout_ = {};
    layout_.width = format_int(demux_.format, kKeyWidth);
    layout_.height = format_int(demux_.format, kKeyHeight);
    layout_.picture_width = layout_.width;
    layout_.picture_height = layout_.height;
    if (AMediaFormat* f = AMediaCodec_getOutputFormat(codec_)) {
        read_buffer_layout(f);
        AMediaFormat_delete(f);
    }
    return true;
}

void MediaCodecFrameSource::release_decoder() {
    if (codec_) {
        AMediaCodec_stop(codec_);
        AMediaCodec_delete(codec_);
        codec_ = nullptr;
    }
    if (reader_) {
        AImageReader_setImageListener(reader_, nullptr);
        AImageReader_delete(reader_);
        reader_ = nullptr;
    }
}

bool MediaCodecFrameSource::start_decoder(int32_t width, int32_t height) {
    unproven_reader_.reset();
    if (const auto known = start_cache().find(demux_.mime)) {
        const bool started = known->output == Output::Buffers
                                 ? start_with_buffers()
                                 : start_with_reader(width, height, known->reader);
        if (started) {
            return true;
        }
        // What worked before does not now (the codec is busy elsewhere, or
        // out of memory): look again from the top.
        release_decoder();
    }
    for (const ReaderTry& how : reader_tries()) {
        // Each try creates a codec; a closing player stops waiting between them.
        if (cancel_.load()) {
            return false;
        }
        if (start_with_reader(width, height, how)) {
            unproven_reader_ = how;
            return true;
        }
        release_decoder();
    }
    if (cancel_.load()) {
        return false;
    }
    if (start_with_buffers()) {
        start_cache().remember(demux_.mime, {Output::Buffers, {}});
        spdlog::info("[TimelapsePlayer] {} decoding into its own buffers", demux_.mime);
        return true;
    }
    release_decoder();
    spdlog::warn("[TimelapsePlayer] No {} decoder on this device would start for {}", demux_.mime,
                 path_);
    return false;
}

void MediaCodecFrameSource::read_buffer_layout(AMediaFormat* format) {
    layout_.color_format = format_int(format, kKeyColorFormat, layout_.color_format);
    layout_.width = format_int(format, kKeyWidth, layout_.width);
    layout_.height = format_int(format, kKeyHeight, layout_.height);
    layout_.stride = format_int(format, kKeyStride, layout_.stride);
    layout_.slice_height = format_int(format, kKeySliceHeight, layout_.slice_height);
    layout_.crop_left = format_int(format, kKeyCropLeft, -1);
    layout_.crop_top = format_int(format, kKeyCropTop, -1);
    layout_.crop_right = format_int(format, kKeyCropRight, -1);
    layout_.crop_bottom = format_int(format, kKeyCropBottom, -1);
    void* image_data = nullptr;
    size_t image_data_size = 0;
    if (AMediaFormat_getBuffer(format, kKeyImageData, &image_data, &image_data_size) &&
        image_data) {
        const auto* bytes = static_cast<const uint8_t*>(image_data);
        layout_.image_data.assign(bytes, bytes + image_data_size);
    } else {
        layout_.image_data.clear();
    }
    spdlog::debug("[TimelapsePlayer] Output buffers: color format {:#x}, {}x{}, stride {}, "
                  "slice {}, crop {},{}-{},{}",
                  layout_.color_format, layout_.width, layout_.height, layout_.stride,
                  layout_.slice_height, layout_.crop_left, layout_.crop_top, layout_.crop_right,
                  layout_.crop_bottom);
}

void MediaCodecFrameSource::feed_input() {
    for (int i = 0; i < kInputsPerPass && !input_eos_; ++i) {
        const ssize_t idx = AMediaCodec_dequeueInputBuffer(codec_, 0);
        if (idx < 0) {
            return;
        }
        size_t capacity = 0;
        uint8_t* buf = AMediaCodec_getInputBuffer(codec_, static_cast<size_t>(idx), &capacity);
        if (!buf) {
            spdlog::warn("[TimelapsePlayer] {} decoder gave no input buffer for {}", demux_.mime,
                         path_);
            frame_failed_ = true;
            return;
        }
        const ssize_t n = AMediaExtractor_readSampleData(demux_.extractor, buf, capacity);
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

bool MediaCodecFrameSource::drain_output(int64_t wait_us, std::vector<uint8_t>& dst) {
    AMediaCodecBufferInfo info{};
    const ssize_t idx = AMediaCodec_dequeueOutputBuffer(codec_, &info, wait_us);
    if (idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
        if (AMediaFormat* f = AMediaCodec_getOutputFormat(codec_)) {
            update_matrix(f);
            if (output_ == Output::Buffers) {
                read_buffer_layout(f);
            }
            AMediaFormat_delete(f);
        }
        return false;
    }
    if (idx < 0) {
        return false;
    }
    stall_.progress(monotonic_seconds());
    if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) {
        output_eos_ = true;
    }
    ++outputs_;
    if (info.size <= 0) {
        ++empty_outputs_;
    }
    // Frames before the seek target decode (they are needed as references)
    // but are never shown.
    const bool show = info.size > 0 && info.presentationTimeUs + 1000 >= target_us_;
    if (output_ == Output::Surface) {
        AMediaCodec_releaseOutputBuffer(codec_, static_cast<size_t>(idx), show);
        if (show) {
            in_flight_ = true;
            in_flight_since_ = Clock::now();
        }
        return false;
    }

    bool converted = false;
    if (show) {
        size_t capacity = 0;
        const uint8_t* base =
            AMediaCodec_getOutputBuffer(codec_, static_cast<size_t>(idx), &capacity);
        const size_t offset = static_cast<size_t>(std::max<int32_t>(0, info.offset));
        std::string why = "no output buffer";
        const auto image =
            base && offset < capacity
                ? yuv_image_in_buffer(base + offset,
                                      std::min(capacity - offset, static_cast<size_t>(info.size)),
                                      layout_, &why)
                : std::nullopt;
        if (!logged_output_) {
            logged_output_ = true;
            const LumaRange luma = image ? sample_luma(*image) : LumaRange{};
            spdlog::info("[TimelapsePlayer] {} output: color format {:#x}, buffer {}x{}, stride "
                         "{}, slice {}, crop {},{}-{},{}, picture {}x{}; first buffer offset {} "
                         "size {} of {}, luma {}..{}",
                         demux_.mime, layout_.color_format, layout_.width, layout_.height,
                         layout_.stride, layout_.slice_height, layout_.crop_left, layout_.crop_top,
                         layout_.crop_right, layout_.crop_bottom, image ? image->width : 0,
                         image ? image->height : 0, info.offset, info.size, capacity, luma.min,
                         luma.max);
        }
        if (!image) {
            spdlog::warn("[TimelapsePlayer] Cannot read {} decoder output from {}: {} (color "
                         "format {:#x}, {}x{}, stride {}, slice {})",
                         demux_.mime, path_, why, layout_.color_format, layout_.width,
                         layout_.height, layout_.stride, layout_.slice_height);
            frame_failed_ = true;
        } else {
            converted = converter_.convert(*image, out_, format_, matrix_, dst);
            if (!converted) {
                spdlog::warn("[TimelapsePlayer] Cannot convert a {}x{} {} frame from {}",
                             image->width, image->height, demux_.mime, path_);
                frame_failed_ = true;
            }
        }
    }
    AMediaCodec_releaseOutputBuffer(codec_, static_cast<size_t>(idx), false);
    return converted;
}

void MediaCodecFrameSource::remember_proven_reader() {
    if (!unproven_reader_) {
        return;
    }
    const ReaderTry how = *unproven_reader_;
    unproven_reader_.reset();
    start_cache().remember(demux_.mime, {Output::Surface, how});
    spdlog::info("[TimelapsePlayer] {} decoding into an image reader ({} images, usage {:#x})",
                 demux_.mime, how.images, how.usage);
}

bool MediaCodecFrameSource::take_image(std::vector<uint8_t>& dst, bool& converted) {
    if (!reader_) {
        return false;
    }
    AImage* image = nullptr;
    if (AImageReader_acquireNextImage(reader_, &image) != AMEDIA_OK || !image) {
        // A ready image that cannot be had is spent, or the wait below would
        // return at once on every pass.
        std::lock_guard<std::mutex> lock(mutex_);
        if (images_ready_ > 0) {
            --images_ready_;
        }
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        images_ready_ = images_ready_ > 0 ? images_ready_ - 1 : 0;
    }
    in_flight_ = false;
    stall_.progress(monotonic_seconds());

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
    // Only time spent in here counts toward a stall: a paused player stops
    // calling, and the decoder is not stuck for that.
    stall_.enter(monotonic_seconds());
    struct LeaveRead {
        StallWatch& watch;
        ~LeaveRead() {
            watch.leave(monotonic_seconds());
        }
    } leave_read{stall_};
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    while (true) {
        bool converted = false;
        if (take_image(dst, converted)) {
            if (!converted) {
                return FrameRead::Failed;
            }
            remember_proven_reader();
            ++frames_;
            return FrameRead::Frame;
        }
        if (frame_failed_) {
            return FrameRead::Failed;
        }
        if (output_eos_ && !in_flight_) {
            if (frames_ == 0) {
                spdlog::warn("[TimelapsePlayer] {} decoder ended after {} output buffers ({} "
                             "empty) without a frame to show from {}",
                             demux_.mime, outputs_, empty_outputs_, path_);
            }
            return FrameRead::End;
        }

        const auto now = Clock::now();
        if (in_flight_ && now - in_flight_since_ > kImageLostAfter) {
            spdlog::debug("[TimelapsePlayer] A rendered frame never reached the reader");
            in_flight_ = false;
        }
        if (stall_.stalled(monotonic_seconds())) {
            spdlog::warn("[TimelapsePlayer] Decoder stalled on {}", path_);
            return FrameRead::Failed;
        }
        if (now >= deadline) {
            return FrameRead::Timeout;
        }

        feed_input();
        if (!in_flight_) {
            // One frame at a time: the next is rendered once this one is taken.
            if (drain_output(kOutputWaitUs, dst)) {
                ++frames_;
                return FrameRead::Frame;
            }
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
        spdlog::debug("[TimelapsePlayer] Decoder done after {} frames{}", frames_,
                      interrupted ? " (interrupted)" : "");
    }
    release_decoder();
    demux_.reset();
    in_flight_ = false;
}

} // namespace

// --- The backend ---

bool player_backend_available() {
    // A decoder found stays found; one that would not start is asked about
    // again after a while, since a busy codec or low memory pass.
    static SettledCheck available(30.0);
    return available.get(monotonic_seconds(), [] { return decoder_exists("video/avc"); });
}

std::unique_ptr<FrameSource> make_frame_source(const std::string& path,
                                               const std::atomic<bool>& cancel) {
    return std::make_unique<MediaCodecFrameSource>(path, cancel);
}

namespace {

/// The opened @p demux's size, rate and duration; @p path names it in logs.
std::optional<VideoInfo> probe_demuxer(Demuxer& demux, const std::string& path,
                                       const std::atomic<bool>& cancel) {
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

} // namespace

std::optional<VideoInfo> probe_video(const std::string& path, const std::atomic<bool>& cancel) {
    Demuxer demux;
    if (!demux.open(path)) {
        return std::nullopt;
    }
    return probe_demuxer(demux, path, cancel);
}

bool stream_backend_available() {
    return custom_source_api().usable();
}

std::unique_ptr<FrameSource> make_stream_frame_source(StreamedVideo& video,
                                                      const std::atomic<bool>& cancel) {
    if (!stream_backend_available()) {
        return nullptr;
    }
    return std::make_unique<MediaCodecFrameSource>(video, cancel);
}

std::optional<VideoInfo> probe_stream(StreamedVideo& video, const std::atomic<bool>& cancel) {
    Demuxer demux;
    if (!demux.open(video)) {
        return std::nullopt;
    }
    return probe_demuxer(demux, video.name(), cancel);
}

} // namespace helix::timelapse

#endif // HELIX_HAS_TIMELAPSE_VIEWER

#endif // __ANDROID__
