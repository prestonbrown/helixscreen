// SPDX-License-Identifier: GPL-3.0-or-later

#include "camera_fan_out.h"

#if HELIX_HAS_CAMERA

#include <algorithm>
#include <utility>

namespace helix {

namespace {

constexpr uint32_t kFlipHBit = 1u << 16;
constexpr uint32_t kFlipVBit = 1u << 17;
constexpr uint32_t kRotationMask = 0xffffu;

uint32_t pack(const CameraStream::Transform& t) {
    return (static_cast<uint32_t>(t.rotation) & kRotationMask) | (t.flip_h ? kFlipHBit : 0u) |
           (t.flip_v ? kFlipVBit : 0u);
}

CameraStream::Transform unpack(uint32_t bits) {
    CameraStream::Transform t;
    t.rotation = static_cast<CameraRotation>(bits & kRotationMask);
    t.flip_h = (bits & kFlipHBit) != 0;
    t.flip_v = (bits & kFlipVBit) != 0;
    return t;
}

bool is_quarter_turn(CameraRotation r) {
    return r == CameraRotation::Rotate90 || r == CameraRotation::Rotate270;
}

/// The turn that takes a picture already turned by @p from to one turned by @p to.
/// Every turn is a quarter turn clockwise or none, then flips; a half turn is both
/// flips, and a quarter turn swaps the axis a flip made before it acts on.
CameraStream::Transform turn_between(uint32_t from, uint32_t to) {
    struct Parts {
        bool quarter, h, v;
    };
    const auto parts = [](uint32_t bits) {
        const CameraStream::Transform t = unpack(bits);
        const bool half =
            t.rotation == CameraRotation::Rotate180 || t.rotation == CameraRotation::Rotate270;
        return Parts{is_quarter_turn(t.rotation), t.flip_h != half, t.flip_v != half};
    };
    const Parts a = parts(from);
    const Parts b = parts(to);
    CameraStream::Transform t;
    if (a.quarter == b.quarter) {
        t.flip_h = a.h != b.h;
        t.flip_v = a.v != b.v;
        return t;
    }
    // Undoing a quarter turn is one more of them and a half turn.
    t.rotation = CameraRotation::Rotate90;
    t.flip_h = (b.h != a.v) != a.quarter;
    t.flip_v = (b.v != a.h) != a.quarter;
    return t;
}

/// A sink capped below the stream's rate takes a frame once its own interval
/// has nearly passed: frames arrive with jitter, and a strict interval would
/// drop every other one at a matching rate.
constexpr double kFpsGateSlack = 0.9;

} // namespace

std::atomic<int> RetiredFrameBuffers::live_{0};

RetiredFrameBuffers::~RetiredFrameBuffers() {
    for (lv_draw_buf_t* buf : bufs_) {
        CameraStream::destroy_draw_buf(buf);
    }
    live_.fetch_sub(static_cast<int>(bufs_.size()));
    for (auto& fn : on_release_) {
        fn();
    }
}

void RetiredFrameBuffers::add(lv_draw_buf_t* buf) {
    bufs_.push_back(buf);
    live_.fetch_add(1);
}

void RetiredFrameBuffers::take(RetiredFrameBuffers& other) {
    bufs_.insert(bufs_.end(), other.bufs_.begin(), other.bufs_.end());
    other.bufs_.clear();
    for (auto& fn : other.on_release_) {
        on_release_.push_back(std::move(fn));
    }
    other.on_release_.clear();
}

namespace {

/// Merge @p more into @p into, creating it when empty.
void merge_retired(CameraFanOut::RetiredPtr& into, CameraFanOut::RetiredPtr more) {
    if (!more) {
        return;
    }
    if (!into) {
        into = std::move(more);
    } else {
        into->take(*more);
    }
}

} // namespace

CameraFanOut::CameraFanOut() : ledger_(std::make_shared<StreamLedger>()) {}

CameraStream::RetireFn CameraFanOut::retire_handler() const {
    return [ledger = ledger_](lv_draw_buf_t* buf) {
        std::lock_guard<std::mutex> lock(ledger->mutex);
        if (ledger->users == 0) {
            CameraStream::destroy_draw_buf(buf);
            return;
        }
        if (!ledger->pending) {
            ledger->pending = std::make_shared<RetiredFrameBuffers>();
        }
        ledger->pending->add(buf);
    };
}

void CameraFanOut::release_stream_ref(StreamLedger& ledger) {
    RetiredPtr freed; // dropped outside the lock
    {
        std::lock_guard<std::mutex> lock(ledger.mutex);
        if (--ledger.users == 0) {
            freed = std::move(ledger.pending);
        }
    }
}

CameraFanOut::Sink::Sink(DeliverFn deliver, StatusFn status, CameraStream::Transform transform,
                         int target_w, int target_h, int max_fps)
    : deliver_(std::move(deliver)), status_(std::move(status)), transform_bits_(pack(transform)),
      target_w_(target_w), target_h_(target_h), max_fps_(max_fps) {}

CameraFanOut::Sink::~Sink() {
    CameraStream::destroy_draw_buf(front_);
    CameraStream::destroy_draw_buf(back_);
}

bool CameraFanOut::Sink::set_transform(const CameraStream::Transform& transform) {
    const uint32_t bits = pack(transform);
    return transform_bits_.exchange(bits, std::memory_order_relaxed) != bits;
}

CameraStream::Transform CameraFanOut::Sink::transform() const {
    return unpack(transform_bits_.load(std::memory_order_relaxed));
}

bool CameraFanOut::Sink::set_target_size(int w, int h) {
    const bool width_changed = target_w_.exchange(w, std::memory_order_relaxed) != w;
    const bool height_changed = target_h_.exchange(h, std::memory_order_relaxed) != h;
    return width_changed || height_changed;
}

bool CameraFanOut::Sink::set_max_fps(int fps) {
    return max_fps_.exchange(fps, std::memory_order_relaxed) != fps;
}

void CameraFanOut::Sink::retire_buffers(RetiredPtr& retired) {
    for (lv_draw_buf_t** buf : {&front_, &back_}) {
        if (*buf) {
            if (!retired) {
                retired = std::make_shared<RetiredFrameBuffers>();
            }
            retired->add(*buf);
            *buf = nullptr;
        }
    }
}

bool CameraFanOut::Sink::ensure_buffers(int w, int h, RetiredPtr& retired) {
    if (front_ && back_ && static_cast<int>(front_->header.w) == w &&
        static_cast<int>(front_->header.h) == h) {
        return true;
    }
    // The old pair goes only once a new one exists: the image may show it.
    const auto uw = static_cast<uint32_t>(w);
    const auto uh = static_cast<uint32_t>(h);
    lv_draw_buf_t* front = CameraStream::create_draw_buf(uw, uh, LV_COLOR_FORMAT_RGB888);
    lv_draw_buf_t* back = CameraStream::create_draw_buf(uw, uh, LV_COLOR_FORMAT_RGB888);
    if (!front || !back) {
        CameraStream::destroy_draw_buf(front);
        CameraStream::destroy_draw_buf(back);
        return false;
    }
    retire_buffers(retired);
    front_ = front;
    back_ = back;
    return true;
}

std::shared_ptr<CameraFanOut::Sink> CameraFanOut::add(DeliverFn deliver, StatusFn status,
                                                      const CameraStream::Transform& transform,
                                                      int target_w, int target_h, int max_fps) {
    auto sink = std::make_shared<Sink>(std::move(deliver), std::move(status), transform, target_w,
                                       target_h, max_fps);
    std::lock_guard<std::mutex> lock(mutex_);
    sinks_.push_back(sink);
    return sink;
}

void CameraFanOut::remove(const std::shared_ptr<Sink>& sink) {
    if (!sink) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        sinks_.erase(std::remove(sinks_.begin(), sinks_.end(), sink), sinks_.end());
    }
    // Waits out a frame the stream thread is turning into, or handing from,
    // this sink's buffers.
    std::lock_guard<std::mutex> lock(sink->buf_mutex_);
    sink->removed_ = true;
    // Its owner cleared its images before leaving.
    if (sink->stream_ref_) {
        sink->stream_ref_ = false;
        sink->stream_frame_ = nullptr;
        release_stream_ref(*ledger_);
    }
}

bool CameraFanOut::draw_into(Sink& sink, const lv_draw_buf_t* src, uint32_t src_bits,
                             RetiredPtr& retired) {
    const uint32_t bits = sink.transform_bits_.load(std::memory_order_relaxed);
    const int w = static_cast<int>(src->header.w);
    const int h = static_cast<int>(src->header.h);
    const auto params = CameraStream::resolve_transform(turn_between(src_bits, bits), w, h);
    if (!sink.ensure_buffers(params.out_w, params.out_h, retired)) {
        return false;
    }
    CameraStream::transform_pixels(
        static_cast<const uint8_t*>(src->data), w, h, static_cast<int>(src->header.stride), false,
        params, static_cast<uint8_t*>(sink.back_->data),
        static_cast<int>(sink.back_->header.stride), sink.scratch_, sink.scratch_size_);
    std::swap(sink.front_, sink.back_);
    sink.front_bits_ = bits;
    if (sink.stream_ref_) {
        // The image moves off the stream's buffer once this is shown.
        sink.stream_ref_ = false;
        sink.stream_frame_ = nullptr;
        if (!retired) {
            retired = std::make_shared<RetiredFrameBuffers>();
        }
        retired->on_release([ledger = ledger_] { release_stream_ref(*ledger); });
    }
    return true;
}

void CameraFanOut::freeze(const std::shared_ptr<Sink>& sink) {
    if (!sink) {
        return;
    }
    std::lock_guard<std::mutex> lock(sink->buf_mutex_);
    if (sink->removed_ || !sink->stream_ref_ || !sink->stream_frame_) {
        return;
    }
    // The stream buffer stays allocated while this claim on it stands (a
    // replaced one waits in the ledger), so it can be read here. Out of memory
    // keeps showing it.
    RetiredPtr retired;
    if (draw_into(*sink, sink->stream_frame_, 0, retired) && sink->deliver_) {
        sink->deliver_(sink->front_, std::move(retired));
    }
}

void CameraFanOut::redraw(const std::shared_ptr<Sink>& sink) {
    if (!sink) {
        return;
    }
    auto sources = snapshot();
    // Its own picture first: the others are only for a view that has none.
    std::stable_partition(sources.begin(), sources.end(),
                          [&sink](const std::shared_ptr<Sink>& s) { return s == sink; });
    for (const auto& source : sources) {
        std::unique_lock<std::mutex> own(sink->buf_mutex_, std::defer_lock);
        std::unique_lock<std::mutex> other;
        if (source == sink) {
            own.lock();
        } else {
            other = std::unique_lock<std::mutex>(source->buf_mutex_, std::defer_lock);
            std::lock(own, other);
        }
        const bool on_stream = source->stream_ref_ && source->stream_frame_;
        const lv_draw_buf_t* shown = on_stream ? source->stream_frame_ : source->front_;
        if (sink->removed_ || source->removed_ || !shown) {
            continue;
        }
        RetiredPtr retired;
        if (draw_into(*sink, shown, on_stream ? 0 : source->front_bits_, retired) &&
            sink->deliver_) {
            sink->deliver_(sink->front_, std::move(retired));
        }
        return;
    }
}

size_t CameraFanOut::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return sinks_.size();
}

std::vector<std::shared_ptr<CameraFanOut::Sink>> CameraFanOut::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return sinks_;
}

std::pair<int, int> CameraFanOut::decode_target() const {
    std::lock_guard<std::mutex> lock(mutex_);
    int w = 0;
    int h = 0;
    for (const auto& sink : sinks_) {
        if (sink->max_fps_.load(std::memory_order_relaxed) == 0) {
            continue;
        }
        int sw = sink->target_w_.load(std::memory_order_relaxed);
        int sh = sink->target_h_.load(std::memory_order_relaxed);
        if (is_quarter_turn(sink->transform().rotation)) {
            std::swap(sw, sh);
        }
        w = std::max(w, sw);
        h = std::max(h, sh);
    }
    return {w, h};
}

int CameraFanOut::stream_fps() const {
    std::lock_guard<std::mutex> lock(mutex_);
    int fps = 0;
    for (const auto& sink : sinks_) {
        const int sink_fps = sink->max_fps_.load(std::memory_order_relaxed);
        if (sink_fps < 0) {
            return -1;
        }
        fps = std::max(fps, sink_fps);
    }
    return fps;
}

void CameraFanOut::deliver(lv_draw_buf_t* frame) {
    if (!frame || !frame->data) {
        return;
    }
    const auto sinks = snapshot();
    int top_fps = 0;
    for (const auto& sink : sinks) {
        const int sink_fps = sink->max_fps_.load(std::memory_order_relaxed);
        top_fps = (top_fps < 0 || sink_fps < 0) ? -1 : std::max(top_fps, sink_fps);
    }
    // A sole active view needs no copy of its own unless it turns the frame.
    const bool sole =
        std::count_if(sinks.begin(), sinks.end(), [](const std::shared_ptr<Sink>& sink) {
            return sink->max_fps_.load(std::memory_order_relaxed) != 0;
        }) == 1;
    const auto now = std::chrono::steady_clock::now();

    for (const auto& sink : sinks) {
        const int fps = sink->max_fps_.load(std::memory_order_relaxed);
        if (fps == 0) {
            continue;
        }
        std::lock_guard<std::mutex> lock(sink->buf_mutex_);
        if (sink->removed_) {
            continue;
        }
        if (fps > 0 && (top_fps < 0 || fps < top_fps) &&
            sink->last_delivery_ != std::chrono::steady_clock::time_point{}) {
            const auto interval = std::chrono::duration<double>(1.0 / fps);
            if (now - sink->last_delivery_ < interval * kFpsGateSlack) {
                continue;
            }
        }
        const CameraStream::Transform t = sink->transform();
        RetiredPtr retired;
        lv_draw_buf_t* out = nullptr;
        if (sole && t.rotation == CameraRotation::None && !t.flip_h && !t.flip_v) {
            // The stream's own buffer. Once it is shown, the view's copies and
            // the stream buffers replaced since its last frame are not.
            sink->retire_buffers(retired);
            std::lock_guard<std::mutex> ledger_lock(ledger_->mutex);
            if (!sink->stream_ref_) {
                sink->stream_ref_ = true;
                ++ledger_->users;
            }
            // Only when no other view may show a replaced stream buffer.
            if (ledger_->users == 1) {
                merge_retired(retired, std::move(ledger_->pending));
            }
            sink->stream_frame_ = frame;
            out = frame;
        } else {
            if (!draw_into(*sink, frame, 0, retired)) {
                continue;
            }
            out = sink->front_;
        }
        sink->last_delivery_ = now;
        if (sink->deliver_) {
            sink->deliver_(out, std::move(retired));
        }
    }
}

void CameraFanOut::status(const std::string& message) {
    for (const auto& sink : snapshot()) {
        std::lock_guard<std::mutex> lock(sink->buf_mutex_);
        if (!sink->removed_ && sink->status_) {
            sink->status_(message);
        }
    }
}

} // namespace helix

#endif // HELIX_HAS_CAMERA
