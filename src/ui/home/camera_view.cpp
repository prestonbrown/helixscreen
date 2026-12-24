// SPDX-License-Identifier: GPL-3.0-or-later

#include "camera_view.h"

#if HELIX_HAS_CAMERA

#include "core/http_executor.h"
#include "system/telemetry_manager.h"
#include "webcam_service_health.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdio>
#include <utility>
#include <vector>

namespace helix {

namespace {

/// One camera, as a streamer sees a client: its stream URL, or its snapshot
/// URL when it has none.
const std::string& client_url(const WebcamInfo& feed) {
    return feed.stream_url.empty() ? feed.snapshot_url : feed.stream_url;
}

} // namespace

namespace {

/// Buffers a frame replaces, riding with that frame's deferral. Shown, they are
/// freed after it. Dropped unrun after the view left (stop() cleared its images
/// first), they are freed too. Dropped unrun while the view still shows frames,
/// as a queue shut down before the views are stopped drops it, an image may
/// still show one, so they are leaked instead.
struct FrameRetired {
    FrameRetired(CameraFanOut::RetiredPtr r, std::shared_ptr<const std::atomic<bool>> left)
        : retired(std::move(r)), view_left(std::move(left)) {}
    ~FrameRetired() {
        if (retired && !view_left->load(std::memory_order_acquire)) {
            static_cast<void>(new CameraFanOut::RetiredPtr(std::move(retired)));
        }
    }
    FrameRetired(const FrameRetired&) = delete;
    FrameRetired& operator=(const FrameRetired&) = delete;
    CameraFanOut::RetiredPtr retired;
    std::shared_ptr<const std::atomic<bool>> view_left;
};

} // namespace

std::vector<std::weak_ptr<CameraView::Shared>>& CameraView::all_shared() {
    // Never freed: a view in a static owner can leave after this file's
    // statics are destroyed.
    static auto* shared = new std::vector<std::weak_ptr<Shared>>();
    return *shared;
}

CameraView::Shared::~Shared() {
    report_session();
    auto& all = all_shared();
    all.erase(std::remove_if(all.begin(), all.end(),
                             [](const std::weak_ptr<Shared>& w) { return w.expired(); }),
              all.end());
    reap_off_main_thread(std::move(stream));
    spdlog::debug("[CameraView] Stream stopped");
}

void CameraView::Shared::report_session() {
    if (!probe || !stream) {
        return;
    }
    const auto summary = camera_telemetry::summarize(*probe, camera_telemetry::Clock::now(),
                                                     stream->snapshot_fallback_since());
    probe.reset();
    const std::string service = webcam::known_service(feed.service);
    TelemetryManager::instance().notify_camera_session(service.empty() ? "other" : service,
                                                       summary);
}

std::atomic<int> CameraView::leaked_streams_{0};

std::shared_ptr<CameraStream> CameraView::reaping_owner(std::unique_ptr<CameraStream> stream) {
    // The deleter is the only way the stream is freed, so it runs whoever
    // drops the last owner: the worker that ran the job, a pool that dropped
    // the job unrun, or the main thread. A stream whose thread was detached
    // still runs with a pointer to it, so freeing it would be a
    // use-after-free (#624): it is leaked and winds down on its own.
    return std::shared_ptr<CameraStream>(stream.release(), [](CameraStream* s) {
        s->stop();
        if (s->was_detached()) {
            spdlog::warn("[CameraView] Stream thread was detached, leaking CameraStream to avoid "
                         "UAF");
            ++leaked_streams_;
            return;
        }
        delete s;
    });
}

void CameraView::reap_off_main_thread(std::unique_ptr<CameraStream> stream) {
    if (!stream) {
        return;
    }
    // The join can take seconds on a wedged connection, so it runs on the
    // pool whenever the pool is up to take it. The job must hold the only
    // reference: a copy left here would be the last one whenever the worker
    // finishes first, and dropping it would run the join on this thread.
    auto owner = reaping_owner(std::move(stream));
    auto& pool = http::HttpExecutor::fast();
    if (pool.running()) {
        pool.submit([owner = std::move(owner)]() mutable { owner.reset(); });
    }
}

CameraView::CameraView() = default;

CameraView::~CameraView() {
    stop({});
}

bool CameraView::is_running() const {
    return sink_ && shared_ && shared_->stream && shared_->stream->is_running();
}

bool CameraView::start(const std::string& source, std::initializer_list<lv_obj_t*> images,
                       FrameFn on_frame, StatusFn on_status) {
    if (is_running()) {
        spdlog::debug("[CameraView] start: already running, skipping");
        return true;
    }

    auto feed = CameraStream::resolve_from_printer(source);
    if (!feed) {
        spdlog::debug("[CameraView] start: no feed resolves for '{}' yet", source);
        return false;
    }
    if (!start_feed(*feed, images, std::move(on_frame), std::move(on_status))) {
        return false;
    }
    // The active printer's own camera may poll fast while that printer is proven idle.
    if (shared_ && shared_->stream) {
        shared_->stream->set_follow_active_printer(true);
    }
    return true;
}

void CameraView::set_tile_idle(bool idle) {
    if (shared_ && shared_->stream) {
        shared_->stream->set_tile_idle(idle);
    }
}

bool CameraView::start_feed(const WebcamInfo& feed_in, std::initializer_list<lv_obj_t*> images,
                            FrameFn on_frame, StatusFn on_status, int target_w, int target_h,
                            const std::string& printer_id) {
    if (is_running()) {
        return true;
    }
    const WebcamInfo feed = feed_in;

    // A worker that gave up on its own leaves its stream, and the frame the
    // images still show, behind.
    stop(images);

    if (target_w <= 0 || target_h <= 0) {
        target_w = 0;
        target_h = 0;
        if (auto* disp = lv_display_get_default()) {
            target_w = lv_display_get_horizontal_resolution(disp);
            target_h = lv_display_get_vertical_resolution(disp);
        }
    }
    printer_id_ = printer_id;
    const auto transform = CameraStream::transform_for(feed, printer_id_);

    // Most MJPEG streamers serve a single client: a view of a camera another
    // view already streams shares that stream. One whose worker gave up is
    // left to the views still holding it; this view starts a fresh one.
    for (const auto& weak : all_shared()) {
        auto shared = weak.lock();
        if (shared && shared->stream && shared->stream->is_running() &&
            client_url(shared->feed) == client_url(feed)) {
            spdlog::debug("[CameraView] Sharing the running stream of '{}'", client_url(feed));
            feed_ = feed;
            join(std::move(shared), transform, target_w, target_h, std::move(on_frame),
                 std::move(on_status));
            return true;
        }
    }

    auto shared = std::make_shared<Shared>();
    shared->feed = feed;
    shared->stream = std::make_unique<CameraStream>();
    // The fan-out frees the buffers a resize replaces once no view shows one.
    shared->stream->set_retire_handler(shared->fan_out->retire_handler());
    shared->probe =
        std::make_shared<camera_telemetry::SessionProbe>(camera_telemetry::Clock::now());
    all_shared().push_back(shared);

    feed_ = feed;
    join(shared, transform, target_w, target_h, std::move(on_frame), std::move(on_status));

    // The stream decodes untransformed; each view turns its own frames. The
    // callbacks hold the fan-out and probe, never a view or Shared: a stream
    // whose thread outlives its owner (see was_detached()) reaches neither.
    shared->stream->start(
        feed.stream_url, feed.snapshot_url,
        [fan_out = shared->fan_out, probe = shared->probe](lv_draw_buf_t* frame) {
            probe->frame(camera_telemetry::Clock::now());
            fan_out->deliver(frame);
        },
        [fan_out = shared->fan_out, probe = shared->probe](const char* msg) {
            probe->error();
            fan_out->status(msg ? msg : "");
        });

    spdlog::info("[CameraView] Stream started (camera='{}', stream={}, snapshot={})",
                 feed.name.empty() ? "<auto>" : feed.name, feed.stream_url, feed.snapshot_url);
    return true;
}

void CameraView::join(std::shared_ptr<Shared> shared, const CameraStream::Transform& transform,
                      int target_w, int target_h, FrameFn on_frame, StatusFn on_status) {
    target_fps_ = feed_.target_fps > 0 ? feed_.target_fps : 15;

    // The deliveries capture copies of the owner's functions, not `this`: a
    // stream thread that outlives stop() must never reach a destroyed view.
    // The token drops anything queued after stop().
    auto token = stream_lifetime_.token();
    left_ = std::make_shared<std::atomic<bool>>(false);
    sink_ = shared->fan_out->add(
        [token, left = std::shared_ptr<const std::atomic<bool>>(left_),
         on_frame = std::move(on_frame)](lv_draw_buf_t* frame, CameraFanOut::RetiredPtr retired) {
            auto held =
                retired ? std::make_shared<FrameRetired>(std::move(retired), left) : nullptr;
            token.defer("CameraView::frame", [on_frame, frame, held]() {
                if (on_frame) {
                    on_frame(frame);
                }
                // The owner now shows this frame wherever it showed one, so the
                // buffers it replaces go once the render thread is done with them.
                if (held) {
                    if (lv_is_initialized()) {
                        lv_draw_wait_for_finish();
                    }
                    held->retired.reset();
                }
            });
        },
        [token, on_status = std::move(on_status)](const std::string& status) {
            token.defer("CameraView::status", [on_status, status]() {
                if (on_status) {
                    on_status(status);
                }
            });
        },
        transform, target_w, target_h, target_fps_);
    shared_ = std::move(shared);
    joined_views().push_back(this);
    retune(*shared_);
    // The picture another view of this camera shows is this one's until a frame comes.
    shared_->fan_out->redraw(sink_);
}

void CameraView::retune(Shared& shared) {
    if (!shared.stream) {
        return;
    }
    // With every view paused nothing decodes, so the size stays as it was.
    const auto [w, h] = shared.fan_out->decode_target();
    if (w > 0 && h > 0) {
        shared.stream->set_target_size(w, h);
    }
    shared.stream->set_max_fps(shared.fan_out->stream_fps());
}

void CameraView::stop(std::initializer_list<lv_obj_t*> images) {
    if (!sink_) {
        return;
    }

    // Leaving frees this view's frame buffers; the render thread can still be
    // blending from one it picked up before the source was cleared (#749).
    if (lv_is_initialized()) {
        for (lv_obj_t* image : images) {
            if (image) {
                lv_image_set_src(image, nullptr);
            }
        }
        lv_draw_wait_for_finish();
    }

    // Images clear: buffers a dropped deferral carries may now be freed.
    left_->store(true, std::memory_order_release);

    // Queued frame deferrals become no-ops. Only after the images are clear:
    // a deferral dropped unrun frees the retired buffers it carries, on
    // whichever thread drops it. No deferral runs in between, as both run on
    // this thread.
    stream_lifetime_.invalidate();

    auto& joined = joined_views();
    joined.erase(std::remove(joined.begin(), joined.end(), this), joined.end());

    std::shared_ptr<Shared> shared = std::move(shared_);
    shared->fan_out->remove(sink_);
    sink_.reset();
    if (shared.use_count() > 1) {
        // Others still watch: the stream drops to what they want.
        retune(*shared);
    }
    spdlog::debug("[CameraView] Left the stream of '{}'", client_url(feed_));
}

std::string CameraView::feed_label(bool polling, int interval_ms) {
    if (!polling) {
        return lv_tr("Live");
    }
    if (interval_ms <= 500) {
        return lv_tr("Snapshots, 2 per second");
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), lv_tr("Snapshots, every %d s"),
                  std::max(1, (interval_ms + 500) / 1000));
    return buf;
}

bool CameraView::is_feed_down() const {
    return shared_ && shared_->stream && shared_->stream->is_feed_down();
}

std::string CameraView::feed_label() const {
    if (!shared_ || !shared_->stream) {
        return {};
    }
    if (is_feed_down()) {
        return lv_tr("Connecting Camera...");
    }
    return feed_label(shared_->stream->is_polling_snapshots(),
                      shared_->stream->current_snapshot_interval_ms());
}

void CameraView::set_target_size(int w, int h) {
    if (sink_ && sink_->set_target_size(w, h)) {
        retune(*shared_);
    }
}

void CameraView::set_max_fps(int fps) {
    // Called on every frame by some owners: no change, no retune.
    if (sink_ && sink_->set_max_fps(fps)) {
        if (fps == 0) {
            // A paused view keeps a copy of its frame rather than a stream buffer.
            shared_->fan_out->freeze(sink_);
        }
        retune(*shared_);
    }
}

bool CameraView::feed_changed(const std::string& source) const {
    const auto feed = CameraStream::resolve_from_printer(source);
    return !feed || feed->stream_url != feed_.stream_url ||
           feed->snapshot_url != feed_.snapshot_url ||
           feed->flip_horizontal != feed_.flip_horizontal ||
           feed->flip_vertical != feed_.flip_vertical || feed->rotation != feed_.rotation;
}

void CameraView::redraw() {
    if (sink_) {
        shared_->fan_out->redraw(sink_);
    }
}

std::vector<CameraView*>& CameraView::joined_views() {
    // Never freed, for the same reason as all_shared().
    static auto* views = new std::vector<CameraView*>();
    return *views;
}

void CameraView::refresh_all_transforms() {
    for (CameraView* view : joined_views()) {
        view->refresh_transform();
    }
}

void CameraView::refresh_transform() {
    if (!sink_) {
        return;
    }
    const auto t = CameraStream::transform_for(feed_, printer_id_);
    if (!sink_->set_transform(t)) {
        return;
    }
    retune(*shared_);
    shared_->fan_out->redraw(sink_);
    spdlog::debug("[CameraView] Transform: rotation={}, flip_h={}, flip_v={}",
                  static_cast<int>(t.rotation), t.flip_h, t.flip_v);
}

void CameraView::on_display_sleep(std::function<void(bool sleeping)> on_change) {
    sleep_listener_.listen(std::move(on_change));
}

} // namespace helix

#endif // HELIX_HAS_CAMERA
