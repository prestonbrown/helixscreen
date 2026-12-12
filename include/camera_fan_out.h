// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lvgl.h"

#if HELIX_HAS_CAMERA

#include "camera_stream.h"

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace helix {

/**
 * @brief One camera stream's frames, handed to every view showing that camera.
 *
 * The stream decodes once, untransformed, at the largest size any view asks
 * for. Each view is a Sink with its own rotation, flips and frame rate:
 * - An untransformed sink gets the stream's own frame buffer, no copy.
 * - A rotated or flipped sink gets a copy turned its way, in a double buffer
 *   it owns. LVGL scales either to the view's box.
 * - A sink capped below the stream's rate skips frames to keep to its cap.
 *
 * Threading: add() and remove() run on the main thread; deliver() and status()
 * run on the stream thread. A Sink's buffers are written only under its lock,
 * so once remove() returns the stream thread never touches them again, and
 * they are freed when the last holder of the Sink drops it.
 */
class CameraFanOut {
  public:
    /// Called on the stream thread with the frame for one view.
    using DeliverFn = std::function<void(lv_draw_buf_t* frame)>;
    /// Called with a stream status message for one view.
    using StatusFn = std::function<void(const std::string& message)>;

    class Sink {
      public:
        Sink(DeliverFn deliver, StatusFn status, CameraStream::Transform transform, int target_w,
             int target_h, int max_fps);
        ~Sink();

        Sink(const Sink&) = delete;
        Sink& operator=(const Sink&) = delete;

        void set_transform(const CameraStream::Transform& transform);
        CameraStream::Transform transform() const;

        /// Frames per second this view wants; 0 pauses it, -1 is unlimited.
        void set_max_fps(int fps);
        int max_fps() const;

        /// The size this view shows frames at, as displayed (after rotation).
        void set_target_size(int w, int h);

      private:
        friend class CameraFanOut;
        friend class CameraFanOutTestAccess;

        /// Make the double buffer @p w x @p h. Buffers of another size are
        /// retired, not freed: the view's image may still show one.
        bool ensure_buffers(int w, int h);

        mutable std::mutex mutex_;
        bool removed_ = false;
        DeliverFn deliver_;
        StatusFn status_;
        CameraStream::Transform transform_;
        int target_w_ = 0;
        int target_h_ = 0;
        int max_fps_ = -1;
        std::chrono::steady_clock::time_point last_delivery_{};

        lv_draw_buf_t* front_ = nullptr;
        lv_draw_buf_t* back_ = nullptr;
        std::vector<lv_draw_buf_t*> retired_;
        std::unique_ptr<uint8_t[]> scratch_;
        size_t scratch_size_ = 0;
    };

    /// Add a view. Main thread.
    std::shared_ptr<Sink> add(DeliverFn deliver, StatusFn status,
                              const CameraStream::Transform& transform, int target_w, int target_h,
                              int max_fps);

    /// Take @p sink out. When this returns the stream thread is not writing its
    /// buffers and never will again. Main thread.
    void remove(const std::shared_ptr<Sink>& sink);

    /// Views still showing this stream.
    size_t size() const;

    /// The size to decode at, in camera orientation: on each axis the largest
    /// any view asks for, with a rotated view's box turned back. 0 x 0 when no
    /// view names a size.
    std::pair<int, int> decode_target() const;

    /// The rate the stream must decode at: the fastest view's. -1 (unlimited)
    /// when any view is unlimited, 0 when every view is paused or none is left.
    int stream_fps() const;

    /// Hand @p frame, an untransformed RGB888 frame, to every view. Stream thread.
    void deliver(lv_draw_buf_t* frame);

    /// Hand a status message to every view.
    void status(const std::string& message);

  private:
    mutable std::mutex mutex_;
    std::vector<std::shared_ptr<Sink>> sinks_;
};

} // namespace helix

#endif // HELIX_HAS_CAMERA
