// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lvgl.h"

#if HELIX_HAS_CAMERA

#include "async_lifetime_guard.h"
#include "camera_fan_out.h"
#include "camera_stream.h"
#include "display_sleep_listener.h"
#include "moonraker_types.h"
#include "system/camera_stream_telemetry.h"

#include <atomic>
#include <functional>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

namespace helix {

/**
 * @brief One live camera feed shown in LVGL images.
 *
 * A view of a webcam: resolves the feed, hands every frame (turned by the
 * view's own rotation/flip) and status message to the owner on the UI thread,
 * and leaves so no image is left pointing at a freed frame buffer.
 *
 * Most MJPEG streamers accept a single client, so every view of one camera
 * shares one CameraStream, refcounted by the views showing it. It decodes at
 * the largest size any of them asks for and at the fastest rate any of them
 * wants (see CameraFanOut); the last view to leave stops it.
 *
 * What to show, where, and at which frame rate stays with the owner: the
 * frame callback picks the target image, and the owner sets the frame rate
 * from its own visibility rules (set_max_fps(0) pauses this view).
 *
 * Main thread only.
 */
class CameraView {
  public:
    /// A decoded frame, delivered on the UI thread. Valid until the next frame
    /// or stop(); hand it to lv_image_set_src(). Point every image that shows
    /// this view's frames at it (or at nothing): buffers of an earlier frame
    /// size are freed right after the call.
    using FrameFn = std::function<void(lv_draw_buf_t* frame)>;
    /// A stream status message, delivered on the UI thread.
    using StatusFn = std::function<void(const std::string& message)>;

    // Both out of line, so a translation unit holding a CameraView never
    // emits CameraStream's destructor itself.
    CameraView();
    ~CameraView();

    CameraView(const CameraView&) = delete;
    CameraView& operator=(const CameraView&) = delete;

    /// Resolve @p source (a webcam name; "" picks automatically) and show it
    /// turned as that camera is set (CameraStream::transform_for), joining the
    /// stream another view already runs for it. Returns false, starting
    /// nothing, when no feed resolves. A running stream is left alone; one
    /// whose worker gave up is left first, clearing @p images, the images this
    /// view shows frames in.
    bool start(const std::string& source, std::initializer_list<lv_obj_t*> images, FrameFn on_frame,
               StatusFn on_status);

    /// start() for a feed the caller already resolved, with absolute URLs: a
    /// camera on printer @p printer_id ("" = the active one), whose settings
    /// turn it. @p target_w x @p target_h is the size this view shows frames
    /// at; 0 is the display size.
    bool start_feed(const WebcamInfo& feed, std::initializer_list<lv_obj_t*> images,
                    FrameFn on_frame, StatusFn on_status, int target_w = 0, int target_h = 0,
                    const std::string& printer_id = {});

    /// Leave the stream. Every image in @p images showing a frame is cleared
    /// first, and the render thread is waited on, so freeing the frame buffers
    /// cannot race a draw. Queued frames and statuses are dropped. When this
    /// was the last view, the stream stops and its thread is joined on
    /// HttpExecutor::fast() when it runs.
    void stop(std::initializer_list<lv_obj_t*> images);

    /// Join @p stream's thread and free it, on HttpExecutor::fast() when it
    /// runs, else here. A stream whose thread had to be detached is leaked
    /// rather than freed, however the job ends: run, or dropped unrun by a
    /// stopping pool.
    static void reap_off_main_thread(std::unique_ptr<CameraStream> stream);

    /// This view shows a stream (it may still be connecting or have given up).
    bool has_stream() const {
        return sink_ != nullptr;
    }
    bool is_running() const;

    /// The feed the running stream shows; its name is "" for the auto-pick.
    const WebcamInfo& feed() const {
        return feed_;
    }
    /// The feed's configured frame rate (15 when it names none).
    int target_fps() const {
        return target_fps_;
    }

    /// The camera stopped answering: the picture still shown is stale. The
    /// status callback runs when this turns true, a frame when it ends.
    bool is_feed_down() const;

    /// "Live" for a stream, "Connecting Camera..." while it is down, "Snapshots, ..." with the pace
    /// for polled stills; the stream's real mode, a fallback included. Empty without a stream.
    std::string feed_label() const;

    /// The label for a feed that is @p polling snapshots @p interval_ms apart.
    static std::string feed_label(bool polling, int interval_ms);

    /// A dashboard tile of another printer says whether it has proven that
    /// printer idle; only then may its snapshots poll fast. No-op without a stream.
    void set_tile_idle(bool idle);

    /// Cap this view's frames at @p fps; 0 pauses it. The stream decodes at
    /// the fastest rate its views want. No-op without a stream.
    void set_max_fps(int fps);

    /// Show frames at @p w x @p h from now on: the stream decodes larger for a
    /// view that asks more. No-op without a stream.
    void set_target_size(int w, int h);

    /// Whether @p source, a webcam name or "" for the automatic pick, no longer
    /// resolves to the feed this view shows.
    bool feed_changed(const std::string& source) const;

    /// Hand the last picture to the frame callback again, for an owner whose image is
    /// new. Nothing without a stream or a picture.
    void redraw();

    /// Re-read every running view's camera settings. A picture on screen turns
    /// at once; nothing is fetched for it.
    static void refresh_all_transforms();

    /// The token the running stream's callbacks are guarded by. stop()
    /// expires it; nothing else does.
    LifetimeToken stream_token() const {
        return stream_lifetime_.token();
    }

    /// Call @p on_change with true when the display goes to sleep and false
    /// when it wakes, for as long as this view lives. Registers once; a later
    /// call replaces the handler.
    void on_display_sleep(std::function<void(bool sleeping)> on_change);

  private:
    friend class CameraViewTestAccess;

    /// One camera's stream, alive while any view holds it. The views reach it
    /// through shared_ptr, so the last view to leave frees it, which stops the
    /// stream and reaps its thread off the main thread.
    struct Shared {
        WebcamInfo feed;
        std::unique_ptr<CameraStream> stream;
        /// Shared with the stream's callbacks, so a stream thread that outlives
        /// this object never reaches a freed fan-out or probe.
        std::shared_ptr<CameraFanOut> fan_out = std::make_shared<CameraFanOut>();
        std::shared_ptr<camera_telemetry::SessionProbe> probe;

        ~Shared();
        /// Hands the session's summary to telemetry.
        void report_session();
    };
    /// Every live stream; views of one camera look theirs up here. Main thread.
    static std::vector<std::weak_ptr<Shared>>& all_shared();

    /// An owner of @p stream whose last release joins it and frees it, or
    /// leaks it when its thread was detached.
    static std::shared_ptr<CameraStream> reaping_owner(std::unique_ptr<CameraStream> stream);
    /// Streams leaked because their thread was detached.
    static std::atomic<int> leaked_streams_;
    /// Every view showing a stream. Main thread.
    static std::vector<CameraView*>& joined_views();
    void refresh_transform();

    /// Join @p shared as a view with @p transform, at @p target_w x @p target_h.
    void join(std::shared_ptr<Shared> shared, const CameraStream::Transform& transform,
              int target_w, int target_h, FrameFn on_frame, StatusFn on_status);
    /// Set @p shared's stream to the size and rate its views now want.
    static void retune(Shared& shared);

    std::shared_ptr<Shared> shared_;
    std::shared_ptr<CameraFanOut::Sink> sink_;
    /// Set by stop() once this view's images are clear; read by frame deferrals
    /// dropped unrun, on whichever thread drops them.
    std::shared_ptr<std::atomic<bool>> left_;
    WebcamInfo feed_;
    std::string printer_id_; ///< Whose settings turn the feed; "" = the active one
    int target_fps_ = 15;

    /// Guards the frame and status deferrals of this view; stop() bumps it.
    AsyncLifetimeGuard stream_lifetime_;
    DisplaySleepListener sleep_listener_;
};

} // namespace helix

#endif // HELIX_HAS_CAMERA
