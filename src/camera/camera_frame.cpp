// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "camera_frame.h"

#include "core/http_executor.h"
#include "spdlog/spdlog.h"

#include <algorithm>
#include <cstring>
#include <optional>

#if HELIX_HAS_CAMERA
#include "camera_stream.h"
#include "hv/requests.h"
#include "json_utils.h"
#include "panel_widget_config.h"
#include "panel_widget_registry.h"
#include "webcam_selection.h"
#endif

namespace helix {

CameraFrame downscale_bgr(const uint8_t* src, int w, int h, int stride, int max_w, int max_h) {
    CameraFrame out;
    if (!src || w <= 0 || h <= 0 || max_w <= 0 || max_h <= 0)
        return out;
    const double scale =
        std::min({1.0, static_cast<double>(max_w) / w, static_cast<double>(max_h) / h});
    out.w = std::max(1, static_cast<int>(w * scale));
    out.h = std::max(1, static_cast<int>(h * scale));
    out.bgr.resize(static_cast<size_t>(out.w) * out.h * 3);
    for (int y = 0; y < out.h; y++) {
        const uint8_t* row = src + static_cast<size_t>(y * h / out.h) * stride;
        uint8_t* dst = out.bgr.data() + static_cast<size_t>(y) * out.w * 3;
        for (int x = 0; x < out.w; x++)
            std::memcpy(dst + x * 3, row + static_cast<size_t>(x * w / out.w) * 3, 3);
    }
    return out;
}

lv_draw_buf_t* to_draw_buf(const CameraFrame& f) {
    if (f.empty())
        return nullptr;
    lv_draw_buf_t* buf = lv_draw_buf_create(f.w, f.h, LV_COLOR_FORMAT_RGB888, 0);
    if (!buf)
        return nullptr;
    const size_t row = static_cast<size_t>(f.w) * 3;
    for (int y = 0; y < f.h; y++)
        std::memcpy(static_cast<uint8_t*>(buf->data) + static_cast<size_t>(y) * buf->header.stride,
                    f.bgr.data() + y * row, row);
    return buf;
}

CameraFrame acquire_camera_frame(const CameraFrameSources& src, int max_w, int max_h,
                                 LifetimeToken token,
                                 std::function<void(CameraFrame)> on_late_frame) {
    if (src.stream_frame) {
        CameraFrame f = src.stream_frame(max_w, max_h);
        if (!f.empty())
            return f;
    }
    SnapshotTarget target = src.snapshot ? src.snapshot() : SnapshotTarget{};
    if (target.url.empty() || !src.fetch || !target.decode)
        return {};
    src.fetch(target.url, [token, max_w, max_h, decode = std::move(target.decode),
                           cb = std::move(on_late_frame)](std::string body) mutable {
        if (body.empty())
            return;
        CameraFrame f = decode(body, max_w, max_h);
        if (f.empty())
            return;
        token.defer("CameraFrame::late_snapshot",
                    [cb = std::move(cb), f = std::move(f)]() mutable { cb(std::move(f)); });
    });
    return {};
}

#if HELIX_HAS_CAMERA

namespace {

/// Snapshots are a few hundred KB; anything near this is not a camera still.
constexpr size_t kMaxSnapshotBytes = 4 * 1024 * 1024;
constexpr int kSnapshotTimeoutSec = 5;

/// A Camera tile's camera: its configured source (the auto-pick when none is
/// configured) and the tile's own config for rotation/flips.
struct ConfiguredFeed {
    std::optional<WebcamInfo> feed;
    nlohmann::json config;
};

ConfiguredFeed feed_for_config(nlohmann::json config) {
    ConfiguredFeed c;
    c.config = std::move(config);
    std::string source = helix::json_util::read_field<std::string>(c.config, "source").value_or("");
    c.feed = CameraStream::resolve_from_printer(source);
    return c;
}

/// Every placed Camera tile, in page order.
std::vector<ConfiguredFeed> placed_camera_feeds() {
    std::vector<ConfiguredFeed> placed;
    const auto& wc = cached_panel_widget_config("home");
    for (size_t page = 0; page < wc.page_count(); ++page) {
        for (const auto& entry : wc.page_entries(page)) {
            if (entry.enabled && widget_type_id(entry.id) == "camera") {
                placed.push_back(feed_for_config(entry.config));
            }
        }
    }
    return placed;
}

/// The camera a still is taken of: the first Camera tile whose camera is
/// streaming, else the first placed tile, else the auto-pick.
ConfiguredFeed configured_feed() {
    auto placed = placed_camera_feeds();
    for (auto& c : placed) {
        if (c.feed && CameraStream::is_streaming(*c.feed))
            return std::move(c);
    }
    if (!placed.empty())
        return std::move(placed.front());
    return feed_for_config(cached_panel_widget_config("home").get_widget_config("camera"));
}

} // namespace

CameraFrame transform_frame(const CameraFrame& f, const CameraStream::Transform& t) {
    if (f.empty() || (t.rotation == CameraRotation::None && !t.flip_h && !t.flip_v))
        return f;
    const auto params = CameraStream::resolve_transform(t, f.w, f.h);
    CameraFrame out;
    out.w = params.out_w;
    out.h = params.out_h;
    out.bgr.resize(static_cast<size_t>(out.w) * static_cast<size_t>(out.h) * 3);
    std::unique_ptr<uint8_t[]> scratch;
    size_t scratch_size = 0;
    CameraStream::transform_pixels(f.bgr.data(), f.w, f.h, f.w * 3, false, params, out.bgr.data(),
                                   out.w * 3, scratch, scratch_size);
    return out;
}

CameraStream::Transform camera_view_transform(const WebcamInfo& cam) {
    // The first tile showing this very camera turns it its way.
    for (const auto& placed : placed_camera_feeds()) {
        if (placed.feed && placed.feed->stream_url == cam.stream_url &&
            placed.feed->snapshot_url == cam.snapshot_url)
            return CameraStream::transform_from_config(placed.config, cam);
    }
    auto c = configured_feed();
    return CameraStream::transform_from_config(webcam::view_config_for(cam.name, c.feed, c.config),
                                               cam);
}

CameraFrameSources live_camera_sources() {
    CameraFrameSources s;
    s.stream_frame = [](int max_w, int max_h) {
        auto c = configured_feed();
        if (!c.feed)
            return CameraFrame{};
        // A stream decodes untransformed; the still is turned like the camera view.
        const auto t = CameraStream::transform_from_config(c.config, *c.feed);
        const bool quarter_turn =
            t.rotation == CameraRotation::Rotate90 || t.rotation == CameraRotation::Rotate270;
        return transform_frame(CameraStream::latest_running_frame(*c.feed,
                                                                  quarter_turn ? max_h : max_w,
                                                                  quarter_turn ? max_w : max_h),
                               t);
    };
    s.snapshot = [] {
        auto c = configured_feed();
        if (!c.feed)
            return SnapshotTarget{};
        SnapshotTarget t;
        t.url = c.feed->snapshot_url;
        t.decode = [tf = CameraStream::transform_from_config(c.config, *c.feed)](
                       const std::string& jpeg, int max_w, int max_h) {
            return CameraStream::decode_snapshot(jpeg, max_w, max_h, tf);
        };
        return t;
    };
    s.fetch = [](const std::string& url, std::function<void(std::string)> done) {
        helix::http::HttpExecutor::fast().submit([url, done = std::move(done)]() {
            auto req = std::make_shared<HttpRequest>();
            req->method = HTTP_GET;
            req->url = url;
            req->timeout = kSnapshotTimeoutSec;
            auto resp = requests::request(req);
            if (resp && resp->status_code >= 200 && resp->status_code < 300 &&
                resp->body.size() <= kMaxSnapshotBytes)
                done(std::move(resp->body));
            else
                done({});
        });
    };
    return s;
}

#else

CameraFrameSources live_camera_sources() {
    return {};
}

#endif

} // namespace helix
