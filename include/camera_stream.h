// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lvgl.h"

// Camera features available on Pi/desktop. JPEG decoding tries libturbojpeg
// (SIMD-accelerated, loaded via dlopen) at runtime, falling back to stb_image.
#if HELIX_HAS_CAMERA

#include "async_lifetime_guard.h"
#include "camera_frame.h"
#include "moonraker_types.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

class HttpRequest;

namespace helix {

/**
 * @brief Camera image rotation (applied after decode, before LVGL delivery)
 */
enum class CameraRotation {
    None = 0,
    Rotate90 = 90,
    Rotate180 = 180,
    Rotate270 = 270,
};

/**
 * @brief MJPEG camera stream decoder with snapshot fallback
 *
 * Connects to an MJPEG stream URL, parses multipart boundaries, decodes
 * JPEG frames via libturbojpeg (SIMD-accelerated, runtime-loaded) or
 * stb_image (fallback), and delivers decoded RGB888 frames via callback.
 * Falls back to periodic snapshot polling if streaming fails.
 *
 * Threading: decode happens on a background thread. The on_frame callback is
 * called from that thread — callers must use queue_update() to marshal to
 * the LVGL thread.
 */
class CameraStream {
  public:
    using FrameCallback = std::function<void(lv_draw_buf_t* frame)>;
    using ErrorCallback = std::function<void(const char* message)>;

    CameraStream();
    ~CameraStream();

    CameraStream(const CameraStream&) = delete;
    CameraStream& operator=(const CameraStream&) = delete;

    void set_flip(bool horizontal, bool vertical) {
        flip_h_.store(horizontal);
        flip_v_.store(vertical);
    }

    /**
     * @brief Set rotation applied after decode.
     *
     * 90/270 swap output dimensions; 180 is flip_h + flip_v.
     * Thread-safe — takes effect on next decoded frame.
     */
    void set_rotation(CameraRotation rotation) {
        rotation_.store(static_cast<int>(rotation));
    }

    CameraRotation get_rotation() const {
        return static_cast<CameraRotation>(rotation_.load());
    }

    /**
     * @brief Set target display size for decode-time downscaling.
     *
     * When set, turbojpeg decodes at the smallest scaling factor that produces
     * output >= target dimensions (accounting for rotation). This avoids
     * decoding full-resolution frames (e.g. 1920x1080) when the display
     * widget is much smaller (e.g. 800x480), eliminating expensive LVGL
     * software scaling during rendering.
     *
     * Pass (0, 0) to disable downscaling (decode at full camera resolution).
     * Thread-safe — takes effect on next decoded frame.
     */
    void set_target_size(int w, int h) {
        target_size_.store(pack_size(w, h));
    }

    /// Takes ownership of a frame buffer the stream stopped using.
    using RetireFn = std::function<void(lv_draw_buf_t* buf)>;

    /**
     * @brief Hand buffers a resize replaces to @p on_retire instead of keeping
     * them until stop(): a consumer that knows when no image shows them can
     * free them sooner. Called on the stream thread. Set before start().
     */
    void set_retire_handler(RetireFn on_retire) {
        on_retire_ = std::move(on_retire);
    }

    /**
     * @brief Set maximum frame delivery rate.
     *
     * Frames arriving faster than this rate are discarded before decode.
     * 0 = paused (no frames delivered), -1 = unlimited.
     * Thread-safe — takes effect on next frame boundary.
     */
    void set_max_fps(int fps) {
        max_fps_.store(fps, std::memory_order_relaxed);
    }
    int get_max_fps() const {
        return max_fps_.load(std::memory_order_relaxed);
    }

    /**
     * @brief The feed a view with this camera preference should show.
     *
     * Runs webcam::select_webcam over PrinterState's webcam list: the camera
     * named by @p source when it is listed and usable, else the auto-pick
     * (see webcam_selection.h). URLs come back resolved against the web
     * frontend via IMoonrakerAPI. Flip/rotation are the caller's to apply.
     * Main thread only (reads PrinterState).
     *
     * @param source Webcam name from the view's config; empty = no preference
     * @return The chosen entry, or nullopt when no camera is available
     */
    static std::optional<WebcamInfo> resolve_from_printer(const std::string& source);

    /**
     * @brief Configure stream URLs from printer state (the auto-pick).
     *
     * resolve_from_printer(@p source); the default has no camera preference.
     *
     * @param source Webcam name; empty = the auto-pick
     * @param[out] stream_url Resolved stream URL (empty if no webcam)
     * @param[out] snapshot_url Resolved snapshot URL (empty if no webcam)
     * @return true if at least one URL is available
     */
    bool configure_from_printer(std::string& stream_url, std::string& snapshot_url,
                                const std::string& source = "");

    /**
     * @brief Copy pixels to LVGL BGR format with optional flip.
     *
     * When using stb_image (fallback), source is RGB and R↔B swap is needed.
     * When using turbojpeg, source is already BGR — only flip is applied.
     * Exposed as public static for unit testing.
     */
    static void copy_pixels_to_lvgl(const uint8_t* src, uint8_t* dst, int width, int height,
                                    int src_stride, int dst_stride, bool flip_h, bool flip_v,
                                    bool swap_rb);

    /**
     * @brief Transpose pixels (90° CW rotation) with optional R↔B swap.
     *
     * Input WxH → output HxW. Each pixel at (x,y) maps to (height-1-y, x).
     * Exposed as public static for unit testing.
     */
    static void transpose_pixels_cw(const uint8_t* src, uint8_t* dst, int src_width, int src_height,
                                    int src_stride, int dst_stride, bool swap_rb);

    // Legacy name kept for test compatibility
    static void copy_pixels_rgb_to_lvgl(const uint8_t* src, uint8_t* dst, int width, int height,
                                        int src_stride, int dst_stride, bool flip_h, bool flip_v) {
        copy_pixels_to_lvgl(src, dst, width, height, src_stride, dst_stride, flip_h, flip_v, true);
    }

    /**
     * @brief Parse a boundary string from a Content-Type header value.
     *
     * Extracts the boundary parameter, strips quotes, and prepends "--" if
     * needed. Returns empty string if no boundary found. Exposed for testing.
     */
    static std::string parse_boundary(const std::string& content_type);

    /// Rotation and flip a view applies to a feed.
    struct Transform {
        CameraRotation rotation = CameraRotation::None;
        bool flip_h = false;
        bool flip_v = false;
    };

    /// How every view of @p feed turns it: the camera's settings on
    /// @p printer_id ("" = the active printer), see camera_view_settings.h.
    /// Main thread.
    static Transform transform_for(const WebcamInfo& feed, const std::string& printer_id = {});

    /// Decode one JPEG through the stream's own decoder (turbojpeg with
    /// decode-time scaling when available), apply @p t, and fit the result to
    /// max_w x max_h as displayed. Empty when it does not decode.
    static CameraFrame decode_snapshot(const std::string& jpeg, int max_w, int max_h,
                                       const Transform& t);

    /// Rotation + flip resolved to output dimensions and the effective pixel transform.
    struct TransformParams {
        CameraRotation rotation;
        bool flip_h;
        bool flip_v;
        bool needs_transpose;
        int out_w;
        int out_h;
    };
    static TransformParams resolve_transform(const Transform& t, int src_w, int src_h);

    /// Transpose and/or flip BGR/RGB888 pixels from src into dst. @p scratch
    /// is reused across calls for the transpose-then-flip case.
    static void transform_pixels(const uint8_t* src, int src_w, int src_h, int src_stride,
                                 bool swap_rb, const TransformParams& params, uint8_t* dst,
                                 int dst_stride, std::unique_ptr<uint8_t[]>& scratch,
                                 size_t& scratch_size);

    /**
     * @brief Downscaled copy of the newest frame of the running stream showing @p feed.
     *
     * The copy is owned by the caller; nothing points into a stream's buffers.
     * Empty when that stream is not running or has not decoded a frame yet.
     */
    static CameraFrame latest_running_frame(const WebcamInfo& feed, int max_w, int max_h);

    /// Whether a stream showing @p feed is running.
    static bool is_streaming(const WebcamInfo& feed);

    /// How a stream with these URLs fetches frames.
    enum class FetchMode { Stream, Snapshot, None };

    /// MJPEG when there is a stream URL the HTTP client can carry, else snapshot
    /// polling when there is a snapshot URL. Without client TLS an https stream
    /// cannot stream: snapshots then go through the platform's one-shot TLS
    /// bridge instead (see needs_platform_tls()).
    static FetchMode choose_fetch_mode(const std::string& stream_url,
                                       const std::string& snapshot_url, bool http_client_has_tls);

    /// Whether snapshots may be fetched at the fast pace. Slow is the default:
    /// fast needs a view that follows the active printer (and that printer
    /// proven idle) or a tile that proved its own printer idle, and every
    /// source that has spoken must agree. Nothing opted in is slow.
    static bool fast_pace(bool follows_active_printer, bool active_printer_idle, bool tile_reported,
                          bool tile_idle);

    /// Time between snapshot requests: 500 ms at the fast pace, 2000 ms otherwise.
    /// A positive @p max_fps (the fastest rate any view wants) stretches it to
    /// that rate.
    static int snapshot_interval_ms(bool fast, int max_fps);

    /// How long to wait, counted from the end of a snapshot that took @p fetch_ms,
    /// before the next one. At the fast pace requests start @p interval_ms apart
    /// and never overlap; a picture that took over half the interval waits at
    /// least as long as it took. At the slow pace the gap is the full interval
    /// after the picture ended.
    static int snapshot_wait_ms(bool fast, int interval_ms, int fetch_ms);

    /// Let this stream use the fast pace while the active printer is idle. Set
    /// by views of the active printer's camera, before start().
    void set_follow_active_printer(bool follow) {
        follow_active_printer_.store(follow, std::memory_order_relaxed);
    }
    /// A tile watching another printer says whether it has proven that printer idle.
    void set_tile_idle(bool idle) {
        tile_reported_.store(true, std::memory_order_relaxed);
        tile_idle_.store(idle, std::memory_order_relaxed);
    }

    /// The camera stopped answering, so the last picture is a stale one. A new
    /// frame ends it before that frame is delivered.
    bool is_feed_down() const {
        return feed_down_.load(std::memory_order_relaxed);
    }

    /// True while frames come from snapshot polling (the first choice, or a
    /// live stream that gave up), false for a live stream or before start().
    bool is_polling_snapshots() const {
        return polling_snapshots_.load(std::memory_order_relaxed);
    }

    /// The interval the poll loop uses right now for the printer's state.
    int current_snapshot_interval_ms() const;

    void start(const std::string& stream_url, const std::string& snapshot_url,
               FrameCallback on_frame, ErrorCallback on_error = nullptr);
    void stop();
    bool is_running() const;

    /// True if stop() timed out joining the stream thread and detached it.
    /// Callers must NOT destroy the CameraStream in this case — the detached
    /// thread still holds `this`.  Use unique_ptr::release() to intentionally
    /// leak and prevent use-after-free.
    bool was_detached() const {
        return thread_detached_;
    }

    /// How long snapshots have stood in for a failed stream, all outages added up.
    std::chrono::steady_clock::duration snapshot_fallback_time() const {
        const std::chrono::steady_clock::duration past{
            fallback_total_.load(std::memory_order_relaxed)};
        const auto since = fallback_since_.load(std::memory_order_relaxed);
        if (since == 0) {
            return past;
        }
        return past + (std::chrono::steady_clock::now().time_since_epoch() -
                       std::chrono::steady_clock::duration(since));
    }

    /// Compute scaled decode dimensions for a given source size and target.
    /// Returns the source dimensions unchanged if no scaling is beneficial.
    /// Public for unit testing.
    struct ScaledSize {
        int w;
        int h;
    };
    ScaledSize compute_scaled_size(int src_w, int src_h) const;

    /// A draw buffer from the system allocator, which any thread may call;
    /// lv_draw_buf_create() goes through lv_malloc, which is main-thread only.
    static lv_draw_buf_t* create_draw_buf(uint32_t w, uint32_t h, lv_color_format_t cf);
    static void destroy_draw_buf(lv_draw_buf_t* buf);

  private:
    friend class CameraStreamTestAccess;

    int process_stream_data();
    void stream_thread_func();
    /// Polls until stopped. With @p standing_in for a stream that failed, also
    /// returns true once the camera answers again after an outage and the
    /// stream may be tried again, so the caller can go back to it.
    bool snapshot_poll_loop(bool standing_in);
    /// Waits @p delay in short steps; false when the stream was stopped.
    bool wait_running(std::chrono::milliseconds delay) const;
    /// Report the feed as down, once per outage.
    void note_feed_down(const helix::LifetimeToken& token, const char* reason);
    void fetch_snapshot();
    void note_snapshot_failure(const helix::LifetimeToken& token);
    bool decode_jpeg(const uint8_t* data, size_t len);
    bool decode_jpeg_turbojpeg(const uint8_t* data, size_t len);
    bool decode_jpeg_stb(const uint8_t* data, size_t len);
    void deliver_frame();
    void ensure_buffers(int width, int height);
    void free_buffers();

    // Thread-safe error reporting: copies on_error_ under cb_mutex_, invokes outside lock.
    // Only invokes if the lifetime token is still valid.
    void report_error(const helix::LifetimeToken& token, const char* message);

    TransformParams resolve_transform(int src_w, int src_h) const;

    // Apply transpose and/or flip from decoded pixels (src) into back_buf_
    void apply_pixel_transform(const uint8_t* src, int src_w, int src_h, int src_stride,
                               bool swap_rb, const TransformParams& params);

    std::string stream_url_;
    std::string snapshot_url_;
    FrameCallback on_frame_;
    ErrorCallback on_error_;
    std::atomic<bool> flip_h_{false};
    std::atomic<bool> flip_v_{false};
    std::atomic<int> rotation_{0}; // CameraRotation cast to int
    /// Target display size (0 x 0 = no downscaling), packed so a decode never
    /// reads the width of one size with the height of another.
    std::atomic<uint64_t> target_size_{0};
    static uint64_t pack_size(int w, int h) {
        return (static_cast<uint64_t>(static_cast<uint32_t>(w)) << 32) | static_cast<uint32_t>(h);
    }
    static std::pair<int, int> unpack_size(uint64_t packed) {
        return {static_cast<int>(static_cast<uint32_t>(packed >> 32)),
                static_cast<int>(static_cast<uint32_t>(packed))};
    }
    /// See set_retire_handler(). Written before start(), read by the stream thread.
    RetireFn on_retire_;
    /// Test seam: the next this many create_draw_buf() calls fail.
    static std::atomic<int> failing_allocations_;
    std::atomic<int> max_fps_{-1}; // -1 = unlimited (default until widget configures)
    std::chrono::steady_clock::time_point last_frame_time_; // Only accessed from stream thread

    // Double buffer — decode into back, swap to front on delivery
    lv_draw_buf_t* front_buf_ = nullptr;
    lv_draw_buf_t* back_buf_ = nullptr;
    bool has_frame_ = false; // a decoded frame has swapped into front_buf_ (guarded by buf_mutex_)
    int frame_width_ = 0;
    int frame_height_ = 0;
    std::mutex buf_mutex_;
    std::mutex cb_mutex_; // Protects on_frame_ / on_error_ against TOCTOU races

    // Old buffers awaiting safe cleanup: LVGL may still reference them via
    // lv_image_set_src until the widget clears the source. Unused with a
    // retire handler, which takes them instead.
    std::vector<lv_draw_buf_t*> retired_bufs_;

    // Scratch buffers reused across frames to avoid per-frame heap allocation
    std::unique_ptr<uint8_t[]> transpose_buf_;
    size_t transpose_buf_size_ = 0;
    std::unique_ptr<uint8_t[]> decode_temp_; // temp for decode+transform path
    size_t decode_temp_size_ = 0;

    // MJPEG parser state
    std::vector<uint8_t> recv_buf_;
    std::string boundary_;

    // Active HTTP request — weak_ptr avoids refcount races between the stream
    // thread and libhv's internal thread pool.  stop() locks the weak_ptr
    // temporarily to call Cancel().
    std::weak_ptr<HttpRequest> active_req_;
    std::mutex req_mutex_;

    // State — lifetime_ tokens are captured by http_cb closures so they
    // can detect object destruction and bail out before touching members
    helix::AsyncLifetimeGuard lifetime_;
    std::atomic<bool> running_{false};
    std::atomic<bool> got_stream_data_{false}; // Set by http_cb when data arrives
    // steady_clock ticks: when the fallback under way began (0 = none), and the
    // length of the finished ones.
    std::atomic<std::chrono::steady_clock::rep> fallback_since_{0};
    std::atomic<std::chrono::steady_clock::rep> fallback_total_{0};
    std::atomic<bool> polling_snapshots_{false};
    std::atomic<bool> feed_down_{false};
    // Worker thread only: when the stream may be tried again after snapshots
    // stood in for it, and the wait after the next try.
    std::chrono::steady_clock::time_point last_rx_{}; // the stream's last bytes
    std::chrono::steady_clock::time_point next_stream_try_{};
    std::chrono::seconds stream_retry_gap_{kStreamRetryMin};
    std::atomic<bool> follow_active_printer_{false};
    std::atomic<bool> tile_reported_{false};
    std::atomic<bool> tile_idle_{false};
    bool fast_pace_now() const;
    int stream_fail_count_ = 0;
    int snapshot_fail_count_ = 0;  // consecutive; touched only by the worker thread
    bool thread_detached_ = false; // Set by stop() if thread join times out
    std::chrono::milliseconds join_timeout_{kJoinTimeout}; // stop()'s wait for the worker
    std::thread stream_thread_;

    static constexpr int kMaxStreamFailures = 3;
    static constexpr int kIdleSnapshotIntervalMs = 500;
    static constexpr int kBusySnapshotIntervalMs = 2000;
    static constexpr int kMaxSnapshotFailures = 3;
    static constexpr std::chrono::seconds kJoinTimeout{5};
    /// Under kJoinTimeout: a connect to a powered-off host cannot be canceled.
    static constexpr int kConnectTimeoutSec = 4;
    // A platform-TLS snapshot cannot be cancelled by stop(); its deadline stays
    // under the join wait so stop() never has to detach the worker for it.
    static constexpr int kPlatformSnapshotTimeoutSec = 4;
    static_assert(std::chrono::seconds(kPlatformSnapshotTimeoutSec) < kJoinTimeout);
    static constexpr int kStreamConnectTimeoutSec = 5; // Initial connection attempt
    static constexpr int kStreamTimeoutSec = 300;      // Active stream — reconnects on timeout
    static constexpr int kSnapshotTimeoutSec = 10;
    // A stream this long without a byte is dead; slow cameras send a frame every few seconds.
    static constexpr int kStreamSilenceMs = 30000;
    static constexpr std::chrono::seconds kStreamRetryMin{30};
    static constexpr std::chrono::seconds kStreamRetryMax{600};

    // libturbojpeg runtime loading (dlopen) — nullptr if unavailable
    void* tj_lib_ = nullptr; // dlopen handle
    void* tj_ = nullptr;     // tjhandle (decompressor instance)
    // Function pointers loaded via dlsym
    using TjInitDecompress_t = void* (*)();
    using TjDecompressHeader3_t = int (*)(void*, const unsigned char*, unsigned long, int*, int*,
                                          int*, int*);
    using TjDecompress2_t = int (*)(void*, const unsigned char*, unsigned long, unsigned char*, int,
                                    int, int, int, int);
    using TjDestroy_t = int (*)(void*);
    using TjGetErrorStr2_t = char* (*)(void*);
    struct TjScalingFactor {
        int num;
        int denom;
    };
    using TjGetScalingFactors_t = TjScalingFactor* (*)(int*);
    TjDecompressHeader3_t fn_decompress_header_ = nullptr;
    TjDecompress2_t fn_decompress_ = nullptr;
    TjDestroy_t fn_destroy_ = nullptr;
    TjGetErrorStr2_t fn_get_error_ = nullptr;
    TjGetScalingFactors_t fn_get_scaling_factors_ = nullptr;
};

/// @p f turned by @p t; a copy of @p f when @p t turns nothing.
CameraFrame transform_frame(const CameraFrame& f, const CameraStream::Transform& t);

} // namespace helix

#endif // HELIX_HAS_CAMERA
