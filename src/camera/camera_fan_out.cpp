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

/// A sink capped below the stream's rate takes a frame once its own interval
/// has nearly passed: frames arrive with jitter, and a strict interval would
/// drop every other one at a matching rate.
constexpr double kFpsGateSlack = 0.9;

} // namespace

RetiredFrameBuffers::~RetiredFrameBuffers() {
    for (lv_draw_buf_t* buf : bufs_) {
        CameraStream::destroy_draw_buf(buf);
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

void CameraFanOut::Sink::set_transform(const CameraStream::Transform& transform) {
    transform_bits_.store(pack(transform), std::memory_order_relaxed);
}

CameraStream::Transform CameraFanOut::Sink::transform() const {
    return unpack(transform_bits_.load(std::memory_order_relaxed));
}

bool CameraFanOut::Sink::set_max_fps(int fps) {
    return max_fps_.exchange(fps, std::memory_order_relaxed) != fps;
}

bool CameraFanOut::Sink::ensure_buffers(int w, int h, RetiredPtr& retired) {
    if (front_ && back_ && static_cast<int>(front_->header.w) == w &&
        static_cast<int>(front_->header.h) == h) {
        return true;
    }
    for (lv_draw_buf_t** buf : {&front_, &back_}) {
        if (*buf) {
            if (!retired) {
                retired = std::make_shared<RetiredFrameBuffers>();
            }
            retired->add(*buf);
            *buf = nullptr;
        }
    }
    const auto uw = static_cast<uint32_t>(w);
    const auto uh = static_cast<uint32_t>(h);
    front_ = CameraStream::create_draw_buf(uw, uh, LV_COLOR_FORMAT_RGB888);
    back_ = CameraStream::create_draw_buf(uw, uh, LV_COLOR_FORMAT_RGB888);
    if (!front_ || !back_) {
        CameraStream::destroy_draw_buf(front_);
        CameraStream::destroy_draw_buf(back_);
        front_ = nullptr;
        back_ = nullptr;
        return false;
    }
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
    const auto now = std::chrono::steady_clock::now();
    const int src_w = static_cast<int>(frame->header.w);
    const int src_h = static_cast<int>(frame->header.h);
    const int src_stride = static_cast<int>(frame->header.stride);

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
        const auto params = CameraStream::resolve_transform(sink->transform(), src_w, src_h);
        RetiredPtr retired;
        if (!sink->ensure_buffers(params.out_w, params.out_h, retired)) {
            continue;
        }
        CameraStream::transform_pixels(
            static_cast<const uint8_t*>(frame->data), src_w, src_h, src_stride, false, params,
            static_cast<uint8_t*>(sink->back_->data), static_cast<int>(sink->back_->header.stride),
            sink->scratch_, sink->scratch_size_);
        std::swap(sink->front_, sink->back_);
        sink->last_delivery_ = now;
        if (sink->deliver_) {
            sink->deliver_(sink->front_, std::move(retired));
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
