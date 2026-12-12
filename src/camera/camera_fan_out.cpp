// SPDX-License-Identifier: GPL-3.0-or-later

#include "camera_fan_out.h"

#if HELIX_HAS_CAMERA

#include <algorithm>
#include <utility>

namespace helix {

namespace {

bool is_identity(const CameraStream::Transform& t) {
    return t.rotation == CameraRotation::None && !t.flip_h && !t.flip_v;
}

bool is_quarter_turn(CameraRotation r) {
    return r == CameraRotation::Rotate90 || r == CameraRotation::Rotate270;
}

/// A sink capped below the stream's rate takes a frame once its own interval
/// has nearly passed: frames arrive with jitter, and a strict interval would
/// drop every other one at a matching rate.
constexpr double kFpsGateSlack = 0.9;

} // namespace

CameraFanOut::Sink::Sink(DeliverFn deliver, StatusFn status, CameraStream::Transform transform,
                         int target_w, int target_h, int max_fps)
    : deliver_(std::move(deliver)), status_(std::move(status)), transform_(transform),
      target_w_(target_w), target_h_(target_h), max_fps_(max_fps) {}

CameraFanOut::Sink::~Sink() {
    CameraStream::destroy_draw_buf(front_);
    CameraStream::destroy_draw_buf(back_);
    for (lv_draw_buf_t* buf : retired_) {
        CameraStream::destroy_draw_buf(buf);
    }
}

void CameraFanOut::Sink::set_transform(const CameraStream::Transform& transform) {
    std::lock_guard<std::mutex> lock(mutex_);
    transform_ = transform;
}

CameraStream::Transform CameraFanOut::Sink::transform() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return transform_;
}

void CameraFanOut::Sink::set_max_fps(int fps) {
    std::lock_guard<std::mutex> lock(mutex_);
    max_fps_ = fps;
}

int CameraFanOut::Sink::max_fps() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return max_fps_;
}

void CameraFanOut::Sink::set_target_size(int w, int h) {
    std::lock_guard<std::mutex> lock(mutex_);
    target_w_ = w;
    target_h_ = h;
}

bool CameraFanOut::Sink::ensure_buffers(int w, int h) {
    if (front_ && back_ && static_cast<int>(front_->header.w) == w &&
        static_cast<int>(front_->header.h) == h) {
        return true;
    }
    if (front_) {
        retired_.push_back(front_);
        front_ = nullptr;
    }
    if (back_) {
        retired_.push_back(back_);
        back_ = nullptr;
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
    // Waits out a frame the stream thread is turning into this sink's buffers.
    std::lock_guard<std::mutex> lock(sink->mutex_);
    sink->removed_ = true;
}

size_t CameraFanOut::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return sinks_.size();
}

std::pair<int, int> CameraFanOut::decode_target() const {
    std::lock_guard<std::mutex> lock(mutex_);
    int w = 0;
    int h = 0;
    for (const auto& sink : sinks_) {
        std::lock_guard<std::mutex> sink_lock(sink->mutex_);
        int sw = sink->target_w_;
        int sh = sink->target_h_;
        if (is_quarter_turn(sink->transform_.rotation)) {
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
        std::lock_guard<std::mutex> sink_lock(sink->mutex_);
        if (sink->max_fps_ < 0) {
            return -1;
        }
        fps = std::max(fps, sink->max_fps_);
    }
    return fps;
}

void CameraFanOut::deliver(lv_draw_buf_t* frame) {
    if (!frame || !frame->data) {
        return;
    }
    std::vector<std::shared_ptr<Sink>> sinks;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        sinks = sinks_;
    }
    const int top_fps = stream_fps();
    const auto now = std::chrono::steady_clock::now();
    const int src_w = static_cast<int>(frame->header.w);
    const int src_h = static_cast<int>(frame->header.h);
    const int src_stride = static_cast<int>(frame->header.stride);

    for (const auto& sink : sinks) {
        DeliverFn deliver;
        lv_draw_buf_t* out = nullptr;
        {
            std::lock_guard<std::mutex> lock(sink->mutex_);
            if (sink->removed_ || sink->max_fps_ == 0) {
                continue;
            }
            if (sink->max_fps_ > 0 && (top_fps < 0 || sink->max_fps_ < top_fps)) {
                const auto interval = std::chrono::duration<double>(1.0 / sink->max_fps_);
                if (sink->last_delivery_ != std::chrono::steady_clock::time_point{} &&
                    now - sink->last_delivery_ < interval * kFpsGateSlack) {
                    continue;
                }
            }
            if (is_identity(sink->transform_)) {
                out = frame;
            } else {
                const auto params = CameraStream::resolve_transform(sink->transform_, src_w, src_h);
                if (!sink->ensure_buffers(params.out_w, params.out_h)) {
                    continue;
                }
                CameraStream::transform_pixels(static_cast<const uint8_t*>(frame->data), src_w,
                                               src_h, src_stride, false, params,
                                               static_cast<uint8_t*>(sink->back_->data),
                                               static_cast<int>(sink->back_->header.stride),
                                               sink->scratch_, sink->scratch_size_);
                std::swap(sink->front_, sink->back_);
                out = sink->front_;
            }
            sink->last_delivery_ = now;
            deliver = sink->deliver_;
        }
        if (deliver) {
            deliver(out);
        }
    }
}

void CameraFanOut::status(const std::string& message) {
    std::vector<std::shared_ptr<Sink>> sinks;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        sinks = sinks_;
    }
    for (const auto& sink : sinks) {
        StatusFn fn;
        {
            std::lock_guard<std::mutex> lock(sink->mutex_);
            if (sink->removed_) {
                continue;
            }
            fn = sink->status_;
        }
        if (fn) {
            fn(message);
        }
    }
}

} // namespace helix

#endif // HELIX_HAS_CAMERA
