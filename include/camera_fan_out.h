// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lvgl.h"

#if HELIX_HAS_CAMERA

#include "camera_stream.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace helix {

/// Frame buffers no image is meant to show any more, freed when the last
/// holder drops this. Any thread may free them (system allocator), but only
/// once no image shows one: see CameraFanOut::DeliverFn.
class RetiredFrameBuffers {
  public:
    RetiredFrameBuffers() = default;
    /// Frees the buffers, then runs the on_release() actions.
    ~RetiredFrameBuffers();
    RetiredFrameBuffers(const RetiredFrameBuffers&) = delete;
    RetiredFrameBuffers& operator=(const RetiredFrameBuffers&) = delete;

    void add(lv_draw_buf_t* buf);
    /// Move every buffer and action of @p other into this.
    void take(RetiredFrameBuffers& other);
    /// Run @p fn once these buffers are released, as no image then shows them.
    void on_release(std::function<void()> fn) {
        on_release_.push_back(std::move(fn));
    }
    const std::vector<lv_draw_buf_t*>& buffers() const {
        return bufs_;
    }

    /// Buffers held by every RetiredFrameBuffers alive, for tests that check
    /// retired buffers are freed in the end.
    static int live_buffers() {
        return live_.load();
    }

  private:
    std::vector<lv_draw_buf_t*> bufs_;
    std::vector<std::function<void()>> on_release_;
    static std::atomic<int> live_;
};

/**
 * @brief One camera stream's frames, handed to every view showing that camera.
 *
 * The stream decodes once, untransformed, at the largest size any unpaused
 * view asks for. Each view is a Sink with its own rotation, flips and frame
 * rate. LVGL scales its frames to the view's box.
 * - A sole untransformed view gets the stream's own buffer, no copy.
 * - Otherwise each view draws from a double buffer of its own: the frame
 *   copied, or turned its way.
 * - A sink capped below the stream's rate skips frames to keep to its cap.
 *
 * Buffers stop being used on a resize (the stream's or a view's) and on a
 * switch between the two modes. Each goes out with the next frame of the view
 * that may show it, and is freed once that frame is shown (DeliverFn). Buffers
 * the stream replaced are freed at once when no view may show one.
 *
 * Threading: add() and remove() run on the main thread, deliver() on the
 * stream thread. A sink's settings are atomics, so the main thread retunes
 * without waiting on a frame being turned. Its buffers are written, and its
 * frames handed over, only under its buffer lock: once remove() returns, the
 * stream thread neither writes them nor delivers to that sink again.
 */
class CameraFanOut {
  public:
    using RetiredPtr = std::shared_ptr<RetiredFrameBuffers>;
    /// Called on the stream thread, under the sink's buffer lock, with this
    /// view's frame. @p retired, when set, holds buffers of an earlier size:
    /// release it once every image showing this view's frames shows @p frame
    /// (or nothing) and the render thread has finished with them.
    using DeliverFn = std::function<void(lv_draw_buf_t* frame, RetiredPtr retired)>;
    /// Called with a stream status message for one view.
    using StatusFn = std::function<void(const std::string& message)>;

    CameraFanOut();

    /// For CameraStream::set_retire_handler(): buffers the stream replaced.
    CameraStream::RetireFn retire_handler() const;

    class Sink {
      public:
        Sink(DeliverFn deliver, StatusFn status, CameraStream::Transform transform, int target_w,
             int target_h, int max_fps);
        /// Frees the sink's buffers. The last holder may be the stream thread,
        /// after remove(): by then the view cleared its images and waited out
        /// the render thread, so nothing draws from them.
        ~Sink();

        Sink(const Sink&) = delete;
        Sink& operator=(const Sink&) = delete;

        /// @return whether that changed anything.
        bool set_transform(const CameraStream::Transform& transform);

        /// The size this view shows frames at. False when it is already that.
        bool set_target_size(int w, int h);

        /// Frames per second this view wants; 0 pauses it, -1 is unlimited.
        /// @return whether that changed anything.
        bool set_max_fps(int fps);

      private:
        friend class CameraFanOut;

        CameraStream::Transform transform() const;
        /// Make the double buffer @p w x @p h, moving buffers of another size
        /// into @p retired: the view's image may still show one. On a failed
        /// allocation the old buffers stay and this returns false.
        bool ensure_buffers(int w, int h, RetiredPtr& retired);
        /// Move the double buffer into @p retired.
        void retire_buffers(RetiredPtr& retired);

        const DeliverFn deliver_;
        const StatusFn status_;
        /// Rotation (degrees) | flip_h << 16 | flip_v << 17.
        std::atomic<uint32_t> transform_bits_;
        std::atomic<int> target_w_;
        std::atomic<int> target_h_;
        std::atomic<int> max_fps_;

        /// Guards everything below, and the hand-over of a frame.
        std::mutex buf_mutex_;
        bool removed_ = false;
        /// Its image may show a stream buffer: its last frame was the stream's own.
        bool stream_ref_ = false;
        /// That stream buffer, while stream_ref_.
        lv_draw_buf_t* stream_frame_ = nullptr;
        std::chrono::steady_clock::time_point last_delivery_{};
        lv_draw_buf_t* front_ = nullptr;
        lv_draw_buf_t* back_ = nullptr;
        /// How the picture in front_ is turned, as transform_bits_.
        uint32_t front_bits_ = 0;
        std::unique_ptr<uint8_t[]> scratch_;
        size_t scratch_size_ = 0;
    };

    /// Add a view. Main thread.
    std::shared_ptr<Sink> add(DeliverFn deliver, StatusFn status,
                              const CameraStream::Transform& transform, int target_w, int target_h,
                              int max_fps);

    /// Take @p sink out. When this returns the stream thread is not writing its
    /// buffers or delivering to it, and never will again. Main thread.
    void remove(const std::shared_ptr<Sink>& sink);

    /// Views still showing this stream.
    size_t size() const;

    /// For a view just paused: if it shows the stream's own buffer, hand it a
    /// copy of that frame through its DeliverFn, carrying the release of its
    /// claim on stream buffers. Shown, the copy keeps the frozen frame while
    /// the stream decodes and resizes for other views. Main thread.
    void freeze(const std::shared_ptr<Sink>& sink);

    /// Hand @p sink the camera's last picture again, turned as the sink now asks,
    /// without waiting for the next frame: the one it shows, else the one another
    /// view shows. A feed of slow snapshots so answers a turn, and a view that joins
    /// it, at once. Nothing when no view has a picture yet. Main thread.
    void redraw(const std::shared_ptr<Sink>& sink);

    /// The size to decode at, in camera orientation: on each axis the largest
    /// any unpaused view asks for, with a quarter-turned view's box turned
    /// back. 0 x 0 when no unpaused view names a size.
    std::pair<int, int> decode_target() const;

    /// The rate the stream must decode at: the fastest view's. -1 (unlimited)
    /// when any view is unlimited, 0 when every view is paused or none is left.
    int stream_fps() const;

    /// Hand @p frame, an untransformed RGB888 frame, to every view. Stream thread.
    void deliver(lv_draw_buf_t* frame);

    /// Hand a status message to every view.
    void status(const std::string& message);

  private:
    /// Buffers the stream replaced, held while some view may still show one.
    struct StreamLedger {
        std::mutex mutex;
        /// Views whose image may show a stream buffer.
        int users = 0;
        RetiredPtr pending;
    };
    static void release_stream_ref(StreamLedger& ledger);

    /// Draw @p src, a picture already turned by @p src_bits, into @p sink's own
    /// buffers the way the sink asks for, and move the sink off the stream's
    /// buffer. Buffers no longer shown join @p retired. Call with the sink's buffer
    /// lock held. Returns false, changing nothing, when out of memory.
    bool draw_into(Sink& sink, const lv_draw_buf_t* src, uint32_t src_bits, RetiredPtr& retired);

    std::vector<std::shared_ptr<Sink>> snapshot() const;

    std::shared_ptr<StreamLedger> ledger_;

    mutable std::mutex mutex_;
    std::vector<std::shared_ptr<Sink>> sinks_;
};

} // namespace helix

#endif // HELIX_HAS_CAMERA
