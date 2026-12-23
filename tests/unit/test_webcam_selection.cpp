// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_webcam_selection.cpp
 * @brief Which webcam a camera view shows: the auto-pick and the per-widget
 *        `source` override, as pure functions over the discovered list.
 *
 * The camera widget, the fullscreen viewers and the config modal share this
 * rule (webcam_selection.h).
 */

#include "host_identity.h"
#include "webcam_selection.h"

#include <algorithm>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::webcam;

namespace {

WebcamInfo mjpeg(const std::string& name, const std::string& path = "/webcam/") {
    WebcamInfo cam;
    cam.name = name;
    cam.service = "mjpegstreamer";
    cam.stream_url = path + "?action=stream";
    cam.snapshot_url = path + "?action=snapshot";
    return cam;
}

WebcamInfo webrtc(const std::string& name, const std::string& path = "/webrtc/") {
    WebcamInfo cam;
    cam.name = name;
    cam.service = "webrtc-go2rtc";
    cam.stream_url = path + "stream.html";
    cam.snapshot_url = path + "frame.jpeg";
    return cam;
}

WebcamInfo down(WebcamInfo cam) {
    cam.unavailable_reason = "service not running: crowsnest (failed/failed)";
    return cam;
}

WebcamInfo off(WebcamInfo cam) {
    cam.enabled = false;
    return cam;
}

} // namespace

TEST_CASE("webcam selection: the named camera if usable, else the auto-pick", "[webcam][camera]") {
    const WebcamInfo nozzle = mjpeg("Nozzle", "/nozzle/");
    const WebcamInfo bed = mjpeg("Bed", "/bed/");
    const WebcamInfo chamber = webrtc("Chamber");

    WebcamInfo html_viewer;
    html_viewer.name = "K2";
    html_viewer.service = "iframe";
    html_viewer.snapshot_url = "/snapshot.html";
    CHECK_FALSE(is_usable(html_viewer));

    // Discovery appends this when a loopback streamer answered and Moonraker
    // lists nothing usable: no name, no service, snapshot only.
    WebcamInfo local;
    local.snapshot_url = "http://127.0.0.1:8080/?action=snapshot";

    struct Row {
        const char* what;
        std::vector<WebcamInfo> cams;
        const char* wanted;
        const WebcamInfo* picked; ///< nullptr: no camera
        bool streams;             ///< false: snapshot polling only
        bool honored;
    };
    const Row rows[] = {
        {"the first MJPEG entry wins", {chamber, nozzle, bed}, "", &nozzle, true, false},
        // The stream_url is an HTML page, so only polling the snapshot works.
        {"a non-MJPEG service polls its snapshot", {chamber}, "", &chamber, false, false},
        {"a down service is skipped", {down(nozzle), bed}, "", &bed, true, false},
        {"a disabled camera is skipped", {off(nozzle), bed}, "", &bed, true, false},
        {"an HTML viewer page is no camera", {html_viewer}, "", nullptr, false, false},
        {"nothing listed", {}, "", nullptr, false, false},
        {"an unnamed local-probe entry", {down(chamber), local}, "", &local, false, false},
        {"the named camera", {nozzle, bed}, "Bed", &bed, true, true},
        {"a named non-MJPEG camera", {nozzle, chamber}, "Chamber", &chamber, false, true},
        {"the named camera is absent", {nozzle, bed}, "Chamber", &nozzle, true, false},
        {"the named camera is down", {nozzle, down(bed)}, "Bed", &nozzle, true, false},
        {"the named camera is disabled", {nozzle, off(bed)}, "Bed", &nozzle, true, false},
        {"the named camera is down and was the auto-pick",
         {down(nozzle), bed},
         "Nozzle",
         &bed,
         true,
         false},
        {"nothing usable at all", {down(nozzle), down(bed)}, "Bed", nullptr, false, false},
    };
    for (const Row& row : rows) {
        INFO(row.what);
        const auto pick = select_webcam(row.cams, row.wanted);
        REQUIRE(pick.has_value() == (row.picked != nullptr));
        CHECK(source_is_honored(row.cams, row.wanted) == row.honored);
        if (std::string(row.wanted).empty()) {
            CHECK(auto_pick(row.cams).has_value() == pick.has_value());
        }
        if (pick) {
            CHECK(pick->name == row.picked->name);
            CHECK(pick->stream_url == (row.streams ? row.picked->stream_url : ""));
            CHECK(pick->snapshot_url == row.picked->snapshot_url);
        }
    }
    CHECK(auto_pick_index({chamber, nozzle, bed}) == 1);

    // The chosen camera's own Moonraker transform and fps travel with it.
    WebcamInfo flipped = bed;
    flipped.flip_horizontal = true;
    flipped.target_fps = 5;
    const auto pick = select_webcam({nozzle, flipped}, "Bed");
    REQUIRE(pick.has_value());
    CHECK(pick->flip_horizontal);
    CHECK(pick->target_fps == 5);
}

namespace {

/// The Fire tablet's printer: crowsnest ustreamer registered with absolute URLs.
WebcamInfo lan_ustreamer() {
    WebcamInfo cam;
    cam.name = "webcam";
    cam.service = "mjpegstreamer";
    cam.stream_url = "http://192.168.1.52:8080/stream";
    cam.snapshot_url = "http://192.168.1.52:8080/snapshot";
    return cam;
}

/// A probe answering 200 exactly for the URLs listed: a fixed table, no logic.
UrlProbe answers(std::vector<std::string> live) {
    return [live = std::move(live)](const std::string& url) {
        return std::find(live.begin(), live.end(), url) != live.end();
    };
}

} // namespace

TEST_CASE("webcam reachability: a hung snapshot never hides a stream that answers",
          "[webcam][camera][discovery]") {
    std::vector<WebcamInfo> cams = {lan_ustreamer()};
    const UrlProbe stream_live = answers({"http://192.168.1.52:8080/stream"});

    SECTION("the conventional snapshot answers: it replaces the dead one") {
        auto pick = check_auto_pick_reachable(
            cams, answers({}), stream_live, answers({"http://192.168.1.52:8080/?action=snapshot"}));
        REQUIRE(pick == std::optional<size_t>(0));
        CHECK(cams[0].unavailable_reason.empty());
        CHECK(cams[0].snapshot_url == "http://192.168.1.52:8080/?action=snapshot");
        CHECK(cams[0].stream_url == "http://192.168.1.52:8080/stream");
    }
    SECTION("no snapshot answers: stream only") {
        auto pick = check_auto_pick_reachable(cams, answers({}), stream_live, answers({}));
        REQUIRE(pick == std::optional<size_t>(0));
        CHECK(cams[0].unavailable_reason.empty());
        CHECK(cams[0].snapshot_url.empty());
        CHECK(cams[0].stream_url == "http://192.168.1.52:8080/stream");
    }
    SECTION("neither answers: unreachable, as before") {
        auto pick = check_auto_pick_reachable(cams, answers({}), answers({}), answers({}));
        CHECK_FALSE(pick.has_value());
        CHECK(cams[0].unavailable_reason == "unreachable at http://192.168.1.52:8080/snapshot");
    }
    SECTION("a conventional snapshot that answers but is no image: stream only") {
        // Mainsail's nginx answers any path with its web page and a 200.
        auto pick = check_auto_pick_reachable(
            cams, answers({"http://192.168.1.52:8080/?action=snapshot"}), stream_live, answers({}));
        REQUIRE(pick == std::optional<size_t>(0));
        CHECK(cams[0].snapshot_url.empty());
    }
    SECTION("a snapshot that answers is left alone and the stream is not asked") {
        bool stream_asked = false;
        auto pick = check_auto_pick_reachable(
            cams, answers({"http://192.168.1.52:8080/snapshot"}),
            [&](const std::string&) {
                stream_asked = true;
                return true;
            },
            answers({}));
        REQUIRE(pick == std::optional<size_t>(0));
        CHECK(cams[0].snapshot_url == "http://192.168.1.52:8080/snapshot");
        CHECK_FALSE(stream_asked);
    }
}

TEST_CASE("webcam reachability: a non-MJPEG camera has no stream to fall back on",
          "[webcam][camera][discovery]") {
    WebcamInfo cam = webrtc("Chamber", "http://192.168.1.52/webrtc/");
    std::vector<WebcamInfo> cams = {cam};
    auto pick =
        check_auto_pick_reachable(cams, answers({}), answers({cam.stream_url}), answers({}));
    CHECK_FALSE(pick.has_value());
    CHECK_FALSE(cams[0].unavailable_reason.empty());
}

TEST_CASE("webcam conventional snapshot follows the mjpg-streamer convention",
          "[webcam][camera][discovery]") {
    CHECK(conventional_snapshot_url(lan_ustreamer()) ==
          "http://192.168.1.52:8080/?action=snapshot");
    WebcamInfo crowsnest = lan_ustreamer();
    crowsnest.stream_url = "http://printer.local/webcam/?action=stream";
    CHECK(conventional_snapshot_url(crowsnest) == "http://printer.local/webcam/?action=snapshot");
    // Relative URLs resolve against Moonraker and are never probed.
    CHECK(conventional_snapshot_url(mjpeg("Nozzle")).empty());
    CHECK(conventional_snapshot_url(webrtc("Chamber", "http://192.168.1.52/webrtc/")).empty());
}
