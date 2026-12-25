// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "webcam_selection.h"

#include "core/text_io.h"
#include "host_identity.h"
#include "json_utils.h"
#include "utils/network_validation.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <utility>

namespace helix {

namespace {

bool ends_with(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool is_absolute_http(const std::string& url) {
    return url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0;
}

// The path component of a URL (everything before '?' or '#').
std::string url_path(const std::string& url) {
    auto cut = url.find_first_of("?#");
    return cut == std::string::npos ? url : url.substr(0, cut);
}
} // namespace

bool is_usable_snapshot_url(const std::string& snapshot_url) {
    if (snapshot_url.empty())
        return false;
    std::string lower = helix::text_io::to_lower(snapshot_url);
    // Reject HTML pages (e.g. /snapshot.html, /camera.html) — never a JPEG.
    if (ends_with(url_path(lower), ".html"))
        return false;
    // Accept obvious image/snapshot endpoints.
    if (lower.find("action=snapshot") != std::string::npos)
        return true;
    std::string path = url_path(lower);
    if (ends_with(path, ".jpg") || ends_with(path, ".jpeg") || ends_with(path, ".png"))
        return true;
    // No HTML marker and no explicit image marker: treat conservatively as usable
    // so atypical-but-real endpoints (bare host, query-only) are not dropped.
    return true;
}

namespace webcam {

bool is_own_screen_webcam(const WebcamInfo& cam) {
    if (cam.screen_server) {
        return true;
    }
    // Ours, or another screen's on the same Moonraker ("HelixScreen Screen (host)").
    const std::string own = kRemoteScreenWebcamName;
    return cam.name == own || cam.name.rfind(own + " (", 0) == 0;
}

WebcamInfo parse_webcam_entry(const nlohmann::json& entry) {
    WebcamInfo cam;
    if (!entry.is_object())
        return cam;
    cam.name = json_util::safe_string(entry, "name", "");
    cam.service = json_util::safe_string(entry, "service", "");
    cam.snapshot_url = json_util::safe_string(entry, "snapshot_url", "");
    cam.stream_url = json_util::safe_string(entry, "stream_url", "");
    cam.uid = json_util::safe_string(entry, "uid", "");
    cam.enabled = json_util::safe_bool(entry, "enabled", true);
    cam.flip_horizontal = json_util::safe_bool(entry, "flip_horizontal", false);
    cam.flip_vertical = json_util::safe_bool(entry, "flip_vertical", false);
    const int rotation = json_util::safe_int(entry, "rotation", 0);
    cam.rotation = (rotation == 90 || rotation == 180 || rotation == 270) ? rotation : 0;
    cam.target_fps = json_util::safe_int(entry, "target_fps", 15);
    const auto* extra = json_util::find_object(entry, "extra_data");
    cam.screen_server =
        extra != nullptr && json_util::safe_bool(*extra, kRemoteScreenWebcamMarker, false);
    return cam;
}

void resolve_webcam_url_against(const std::string& base, std::string& url) {
    if (url.empty() || url[0] != '/' || base.empty()) {
        return;
    }
    const auto scheme_end = base.find("://");
    if (scheme_end == std::string::npos) {
        url = base + url;
        return;
    }
    const auto port_pos = base.find(':', scheme_end + 3);
    if (port_pos == std::string::npos) {
        url = base + url;
        return;
    }
    int base_port = 0;
    for (size_t i = port_pos + 1; i < base.size(); ++i) {
        const char c = base[i];
        if (c < '0' || c > '9') {
            break;
        }
        base_port = base_port * 10 + (c - '0');
    }
    url = (base_port == kDefaultMoonrakerPort ? base.substr(0, port_pos) : base) + url;
}

bool is_mjpeg_service(const std::string& service) {
    if (service.empty())
        return false;
    return service.find("mjpeg") != std::string::npos ||
           service.find("ustreamer") != std::string::npos;
}

std::string video_type_name(const std::string& service) {
    static const std::pair<const char*, const char*> kTypes[] = {
        {"webrtc", "WebRTC"}, {"hls", "HLS"}, {"rtsp", "RTSP"}};
    for (const auto& [key, name] : kTypes) {
        if (service.find(key) != std::string::npos) {
            return name;
        }
    }
    return {};
}

bool is_usable(const WebcamInfo& cam) {
    if (!cam.enabled || !cam.unavailable_reason.empty())
        return false;
    if (is_mjpeg_service(cam.service) && !cam.stream_url.empty())
        return true;
    return is_usable_snapshot_url(cam.snapshot_url);
}

WebcamInfo feed_for(const WebcamInfo& cam) {
    WebcamInfo feed = cam;
    if (!is_mjpeg_service(feed.service)) {
        feed.stream_url.clear();
    }
    if (!is_usable_snapshot_url(feed.snapshot_url)) {
        feed.snapshot_url.clear();
    }
    return feed;
}

std::optional<size_t> auto_pick_index(const std::vector<WebcamInfo>& cams) {
    // First pass: an MJPEG entry gives a real live stream.
    for (size_t i = 0; i < cams.size(); ++i) {
        const auto& cam = cams[i];
        if (cam.enabled && cam.unavailable_reason.empty() && is_mjpeg_service(cam.service) &&
            !cam.stream_url.empty()) {
            return i;
        }
    }
    // Second pass: anything with a snapshot image endpoint, polled.
    for (size_t i = 0; i < cams.size(); ++i) {
        if (is_usable(cams[i])) {
            return i;
        }
    }
    return std::nullopt;
}

bool keep_working(std::vector<WebcamInfo>& cams, const WebcamDetection& before) {
    const auto checked = auto_pick_index(before.published);
    std::optional<size_t> checked_now;
    const size_t known = std::min(before.listed.size(), before.published.size());
    for (size_t i = 0; i < known; ++i) {
        const WebcamInfo& was = before.listed[i];
        const WebcamInfo& worked = before.published[i];
        if (!is_usable(worked)) {
            continue;
        }
        const auto it = std::find_if(cams.begin(), cams.end(), [&was](const WebcamInfo& cam) {
            return cam.name == was.name && cam.service == was.service &&
                   cam.stream_url == was.stream_url && cam.snapshot_url == was.snapshot_url;
        });
        if (it == cams.end()) {
            continue;
        }
        it->snapshot_url = worked.snapshot_url;
        it->unavailable_reason.clear();
        if (checked == i) {
            checked_now = static_cast<size_t>(it - cams.begin());
        }
    }
    if (!auto_pick_index(cams) && checked && *checked >= before.listed.size()) {
        cams.push_back(before.published[*checked]);
        return true;
    }
    return checked_now && auto_pick_index(cams) == checked_now;
}

std::optional<WebcamInfo> auto_pick(const std::vector<WebcamInfo>& cams) {
    auto idx = auto_pick_index(cams);
    if (!idx)
        return std::nullopt;
    return feed_for(cams[*idx]);
}

std::optional<WebcamInfo> photo_pick(const std::vector<WebcamInfo>& cams) {
    const WebcamInfo* first = nullptr;
    for (const auto& cam : cams) {
        if (!cam.enabled || !cam.unavailable_reason.empty() || is_own_screen_webcam(cam) ||
            !is_usable_snapshot_url(cam.snapshot_url)) {
            continue;
        }
        if (is_mjpeg_service(cam.service) && !cam.stream_url.empty()) {
            return cam;
        }
        if (first == nullptr) {
            first = &cam;
        }
    }
    if (first == nullptr) {
        return std::nullopt;
    }
    return *first;
}

namespace {
const WebcamInfo* find_named_usable(const std::vector<WebcamInfo>& cams,
                                    const std::string& source) {
    if (source.empty())
        return nullptr;
    auto it = std::find_if(cams.begin(), cams.end(), [&source](const WebcamInfo& cam) {
        return cam.name == source && is_usable(cam);
    });
    return it == cams.end() ? nullptr : &*it;
}
} // namespace

std::optional<WebcamInfo> select_webcam(const std::vector<WebcamInfo>& cams,
                                        const std::string& source) {
    if (const auto* named = find_named_usable(cams, source)) {
        return feed_for(*named);
    }
    return auto_pick(cams);
}

ScanSource pick_scan_source(bool scanner_present, const std::string& setting,
                            const std::vector<WebcamInfo>& cams) {
    ScanSource source;
    if (scanner_present) {
        source.kind = ScanSource::Kind::Scanner;
        return source;
    }
    const auto feed = select_webcam(cams, setting);
    if (!feed) {
        return source;
    }
    const auto own = auto_pick(cams);
    source.kind = ScanSource::Kind::Camera;
    source.camera = feed->name;
    source.move_bed = own && own->name == feed->name;
    return source;
}

std::vector<CameraChoice> camera_choices(const std::vector<WebcamInfo>& cams) {
    std::vector<CameraChoice> choices;
    for (const auto& cam : cams) {
        if (cam.name.empty()) {
            continue; // The local-probe entry has no name; nothing to pick
        }
        CameraNote note = CameraNote::None;
        if (!cam.unavailable_reason.empty()) {
            note = CameraNote::Unavailable;
        } else if (!is_mjpeg_service(cam.service)) {
            note = CameraNote::SnapshotOnly;
        }
        choices.push_back({cam.name, note});
    }
    return choices;
}

CameraStep next_camera(const std::vector<WebcamInfo>& cams, const std::string& shown) {
    std::vector<std::string> showable;
    for (const auto& cam : cams) {
        if (!cam.name.empty() && is_usable(cam)) {
            showable.push_back(cam.name);
        }
    }
    if (showable.size() < 2) {
        return {};
    }
    if (showable.size() > 2) {
        return {CameraStep::Kind::List, {}};
    }
    return {CameraStep::Kind::Flip, showable[0] == shown ? showable[1] : showable[0]};
}

bool source_is_honored(const std::vector<WebcamInfo>& cams, const std::string& source) {
    return find_named_usable(cams, source) != nullptr;
}

std::string conventional_snapshot_url(const WebcamInfo& cam) {
    if (!is_mjpeg_service(cam.service) || !is_absolute_http(cam.stream_url)) {
        return {};
    }
    const std::string& stream = cam.stream_url;
    if (const auto at = stream.find("action=stream"); at != std::string::npos) {
        return stream.substr(0, at) + "action=snapshot" + stream.substr(at + 13);
    }
    const auto authority = stream.find("://") + 3;
    const auto path = stream.find_first_of("/?#", authority);
    return stream.substr(0, path) + "/?action=snapshot";
}

std::optional<size_t> check_auto_pick_reachable(std::vector<WebcamInfo>& cams,
                                                const UrlProbe& snapshot_answers,
                                                const UrlProbe& stream_answers,
                                                const UrlProbe& image_answers) {
    const auto chosen = auto_pick_index(cams);
    if (!chosen) {
        return chosen;
    }
    WebcamInfo& cam = cams[*chosen];
    const std::string snapshot = cam.snapshot_url;
    if (!is_absolute_http(snapshot) || snapshot_answers(snapshot)) {
        return chosen;
    }
    const char* name = cam.name.empty() ? "<unnamed>" : cam.name.c_str();
    if (is_mjpeg_service(cam.service) && is_absolute_http(cam.stream_url) &&
        stream_answers(cam.stream_url)) {
        const std::string alternative = conventional_snapshot_url(cam);
        if (!alternative.empty() && alternative != snapshot && image_answers(alternative)) {
            spdlog::info("[Discovery] Webcam '{}': snapshot {} does not answer, {} does; using it",
                         name, snapshot, alternative);
            cam.snapshot_url = alternative;
        } else {
            spdlog::warn("[Discovery] Webcam '{}': snapshot {} does not answer but stream {} "
                         "does; stream only",
                         name, snapshot, cam.stream_url);
            cam.snapshot_url.clear();
        }
        return chosen;
    }
    spdlog::warn("[Discovery] Configured webcam '{}' unreachable at {}", name, snapshot);
    cam.unavailable_reason = "unreachable at " + snapshot;
    return auto_pick_index(cams);
}

bool should_probe_local_cameras(bool board_allows, const std::string& moonraker_host) {
    if (!board_allows) {
        return false;
    }
    if (is_moonraker_on_same_host(moonraker_host)) {
        return true;
    }
    // This machine's mDNS name, by string compare so nothing waits on a lookup.
    // Kept to this decision: after an avahi rename (<name>-2.local) the plain
    // name is another machine, and the cost here is only a few refused
    // loopback connects, where the shared locality verdict drives installs.
    const std::string own = text_io::to_lower(local_hostname());
    return !own.empty() && text_io::to_lower(moonraker_host) == own + ".local";
}

} // namespace webcam
} // namespace helix
