// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_webcam_service_health.cpp
 * @brief Unit tests for helix::webcam service-state cross-checking.
 *
 * A crowsnest in `service_state: failed` still leaves its entry in the webcam
 * database, and a relative snapshot_url is never probed, so systemd is the only
 * sign the stream is dead (#1351).
 *
 * The rule is asymmetric: it hides a camera ONLY on a positive "this service is
 * down" from systemd. An unknown service, an absent service_state and every
 * transient systemd state read as available, because hiding a working camera is
 * worse than offering a dead one.
 */

#include "../../include/webcam_service_health.h"

#include <string>
#include <utility>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::webcam;
using nlohmann::json;

namespace {

// A stock crowsnest webcam entry: MJPEG service, RELATIVE urls — the exact
// shape the absolute-URL reachability probe skips.
json crowsnest_cam() {
    return json{{"name", "webcam"},
                {"service", "mjpegstreamer"},
                {"enabled", true},
                {"stream_url", "/webcam/?action=stream"},
                {"snapshot_url", "/webcam/?action=snapshot"}};
}

json svc(const std::string& active, const std::string& sub) {
    return json{{"active_state", active}, {"sub_state", sub}};
}

// The always-present entries Moonraker reports beside the camera service.
json base_services() {
    return json{{"klipper", svc("active", "running")}, {"moonraker", svc("active", "running")}};
}

} // namespace

TEST_CASE("a webcam is hidden only when systemd says its server is down", "[1351][webcam]") {
    json protocol = crowsnest_cam();
    protocol["service"] = "some-future-streamer";
    json no_service = crowsnest_cam();
    no_service.erase("service");
    json camera_streamer = crowsnest_cam();
    camera_streamer["service"] = "webrtc-camerastreamer";
    json go2rtc = crowsnest_cam();
    go2rtc["service"] = "go2rtc";

    const auto with = [](const char* unit, json state) {
        json services = base_services();
        services[unit] = std::move(state);
        return services;
    };
    const json failed = svc("failed", "failed");
    const json running = svc("active", "running");
    const json stopped = svc("inactive", "dead");
    json healthy_beside_failed = with("ustreamer", running);
    healthy_beside_failed["crowsnest"] = failed;
    json all_down = with("ustreamer", stopped);
    all_down["crowsnest"] = failed;

    struct Row {
        const char* what;
        json cam;
        json services;
        bool down;
        const char* unit; ///< nullptr: not part of the row
    };
    const json cam = crowsnest_cam();
    const Row rows[] = {
        {"failed", cam, with("crowsnest", failed), true, "crowsnest"},
        {"running", cam, with("crowsnest", running), false, "crowsnest"},
        {"stopped", cam, with("crowsnest", stopped), true, nullptr},
        {"no service_state", cam, json::object(), false, ""},
        {"nothing reports on the streamer", cam, base_services(), false, nullptr},
        {"an unrecognized service", protocol, with("crowsnest", failed), false, nullptr},
        {"activating", cam, with("crowsnest", svc("activating", "start")), false, nullptr},
        {"reloading", cam, with("crowsnest", svc("reloading", "running")), false, nullptr},
        {"unknown state", cam, with("crowsnest", svc("unknown", "unknown")), false, nullptr},
        {"null entry", cam, with("crowsnest", nullptr), false, nullptr},
        {"non-string states", cam,
         with("crowsnest", json{{"active_state", 3}, {"sub_state", nullptr}}), false, nullptr},
        {"no service field", no_service, with("crowsnest", failed), false, nullptr},
        {"webcam entry is not an object", json("webcam"), with("crowsnest", failed), false,
         nullptr},
        {"a healthy streamer beside a failed supervisor", cam, healthy_beside_failed, false,
         "ustreamer"},
        {"every candidate down", cam, all_down, true, nullptr},
        {".service and separator spellings", camera_streamer,
         with("camera-streamer.service", failed), true, "camera-streamer.service"},
        {"a service named like its unit", go2rtc, with("go2rtc", failed), true, nullptr},
    };
    for (const Row& row : rows) {
        INFO(row.what);
        CHECK(owning_service_is_down(row.cam, row.services) == row.down);
        if (row.unit) {
            CHECK(owning_service_unit(row.cam, row.services) == row.unit);
        }
    }

    // The reason names the unit and its systemd state, so a field log says why.
    std::string reason;
    REQUIRE(owning_service_is_down(cam, with("crowsnest", failed), &reason));
    CHECK(reason.find("crowsnest") != std::string::npos);
    CHECK(reason.find("failed") != std::string::npos);
}

TEST_CASE("extract_service_state finds service_state at any layer, or yields an empty object",
          "[1351][webcam]") {
    json services = base_services();
    services["crowsnest"] = svc("failed", "failed");
    const json none = json::object();

    const std::pair<json, json> rows[] = {
        {json{{"result", {{"system_info", {{"service_state", services}}}}}}, services},
        {json{{"system_info", {{"service_state", services}}}}, services},
        {json{{"service_state", services}}, services},
        // A non-systemd host: distribution, no services.
        {json{{"result", {{"system_info", {{"distribution", {{"name", "Debian"}}}}}}}}, none},
        {json::array(), none},
        {json("nope"), none},
        {json{{"service_state", "failed"}}, none},
    };
    for (const auto& [response, expected] : rows) {
        INFO(response.dump());
        CHECK(extract_service_state(response) == expected);
    }
}
