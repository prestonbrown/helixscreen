// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/moonraker_discovery_sequence.h"
#include "../../include/printer_state.h"
#include "../../include/webcam_service_health.h"
#include "../../lvgl/lvgl.h"
#include "../test_helpers/loopback_http_server.h"
#include "../ui_test_utils.h"
#include "host_identity.h"
#include "system/platform_tls.h"
#include "webcam_selection.h"

#include <algorithm>
#include <chrono>
#include <string>
#include <thread>
#include <utility>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::webcam;
using nlohmann::json;
using namespace helix;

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

/// Milliseconds the "slow camera" endpoint stalls before answering. Above the 2s
/// connect budget so it fails under the old single-timeout scheme, and comfortably
/// under the total budget so it must pass under the new one.
constexpr int kSlowResponseMs = 2500;

/// Smallest bytes that look like a JPEG. Content is irrelevant to the probe (it
/// only reads the status code) but a realistic body keeps the fixture honest.
const std::string kJpegBody = "\xFF\xD8\xFF\xE0 fake jpeg payload \xFF\xD9";

/// The probe fixtures, served for the life of the object.
class ProbeServer : public test::LoopbackHttpServer {
  public:
    ~ProbeServer() {
        stop();
    }
    ProbeServer() {
        service().GET("/fast.jpg", [](HttpRequest*, HttpResponse* resp) {
            resp->content_type = APPLICATION_OCTET_STREAM;
            resp->body = kJpegBody;
            return 200;
        });
        service().GET("/slow.jpg", [](HttpRequest*, HttpResponse* resp) {
            std::this_thread::sleep_for(std::chrono::milliseconds(kSlowResponseMs));
            resp->content_type = APPLICATION_OCTET_STREAM;
            resp->body = kJpegBody;
            return 200;
        });
        service().GET("/moved", [](HttpRequest*, HttpResponse* resp) {
            resp->headers["Location"] = "/fast.jpg";
            return 302;
        });
        service().GET("/loop", [](HttpRequest*, HttpResponse* resp) {
            resp->headers["Location"] = "/loop";
            return 302;
        });
        service().GET("/image.jpg", [](HttpRequest*, HttpResponse* resp) {
            resp->content_type = IMAGE_JPEG;
            resp->body = kJpegBody;
            return 200;
        });
        service().GET("/page", [](HttpRequest*, HttpResponse* resp) {
            resp->content_type = TEXT_HTML;
            resp->body = "<html>web interface</html>";
            return 200;
        });
        // An MJPEG stream: headers, then a body that never ends.
        service().GET("/stream", [](const HttpContextPtr& ctx) {
            ctx->writer->Begin();
            ctx->writer->WriteStatus(HTTP_STATUS_OK);
            ctx->writer->WriteHeader("Content-Type", "multipart/x-mixed-replace; boundary=frame");
            ctx->writer->EndHeaders();
            ctx->writer->setKeepaliveTimeout(0);
            return static_cast<int>(HTTP_STATUS_UNFINISHED);
        });
        service().GET("/missing.jpg", [](HttpRequest*, HttpResponse* resp) {
            resp->body = "no such camera";
            return 404;
        });
        start();
    }
};

/// Run fn and report how long it took, in milliseconds.
template <typename Fn> long long time_ms(Fn&& fn) {
    const auto start = std::chrono::steady_clock::now();
    fn();
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                 start)
        .count();
}

// Helper: build a MoonrakerAPI with an explicit HTTP base URL and resolve a url.
std::string resolve_with_base(const std::string& base, const std::string& url) {
    MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::VORON_24);
    PrinterState state;
    state.init_subjects(false);
    MoonrakerAPI api(mock, state);
    api.set_http_base_url(base);
    std::string out = url;
    api.resolve_webcam_url(out);
    return out;
}

} // namespace

// Which webcam a camera view shows: the auto-pick and the per-widget
// `source` override, as pure functions over the discovered list.
//
// The camera widget, the fullscreen viewers and the config modal share this
// rule (webcam_selection.h).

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
    CHECK(video_type_name("webrtc-camerastreamer") == "WebRTC");
    CHECK(video_type_name("hlsstream") == "HLS");
    CHECK(video_type_name("ipstream").empty());

    // The chosen camera's own Moonraker transform and fps travel with it.
    WebcamInfo flipped = bed;
    flipped.flip_horizontal = true;
    flipped.target_fps = 5;
    const auto pick = select_webcam({nozzle, flipped}, "Bed");
    REQUIRE(pick.has_value());
    CHECK(pick->flip_horizontal);
    CHECK(pick->target_fps == 5);
}

TEST_CASE("webcam switching: flip between two, list three or more", "[webcam][camera]") {
    const WebcamInfo nozzle = mjpeg("Nozzle", "/nozzle/");
    const WebcamInfo bed = mjpeg("Bed", "/bed/");
    const WebcamInfo dead = down(mjpeg("Dead", "/dead/"));

    // Only cameras that can be shown count: one plus an unavailable one has no button.
    CHECK(next_camera({nozzle, dead}, "Nozzle").kind == CameraStep::Kind::None);

    const auto there = next_camera({nozzle, dead, bed}, "Nozzle");
    CHECK(there.kind == CameraStep::Kind::Flip);
    CHECK(there.to == "Bed");
    CHECK(next_camera({nozzle, dead, bed}, "Bed").to == "Nozzle");

    CHECK(next_camera({nozzle, bed, mjpeg("Top", "/top/")}, "Bed").kind == CameraStep::Kind::List);
}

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

TEST_CASE("a list change keeps the cameras that work, and checks only a new default", "[webcam]") {
    // "Main" worked, without the snapshot that did not answer; "Side" never did.
    webcam::WebcamDetection before;
    before.listed = {mjpeg("Main", "/main/"), mjpeg("Side", "/side/")};
    before.published = before.listed;
    before.published[0].snapshot_url.clear();
    before.published[1] = down(before.published[1]);

    // Its server restarts just as another camera is added.
    std::vector<WebcamInfo> cams = {down(mjpeg("Main", "/main/")), down(mjpeg("Side", "/side/")),
                                    mjpeg("New", "/new/")};
    CHECK(webcam::keep_working(cams, before));
    CHECK(webcam::is_usable(cams[0]));
    CHECK(cams[0].snapshot_url.empty());
    CHECK_FALSE(webcam::is_usable(cams[1]));

    // A new address, or a new camera ahead of it, is one to check.
    cams = {mjpeg("Main", "/moved/")};
    CHECK_FALSE(webcam::keep_working(cams, before));
    cams = {mjpeg("New", "/new/"), mjpeg("Main", "/main/")};
    CHECK_FALSE(webcam::keep_working(cams, before));

    // The camera port found by probing stays while nothing is listed.
    WebcamInfo local;
    local.snapshot_url = "http://127.0.0.1:8080/?action=snapshot";
    before = {{}, {local}};
    cams.clear();
    CHECK(webcam::keep_working(cams, before));
    REQUIRE(cams.size() == 1);
    CHECK(cams[0].snapshot_url == local.snapshot_url);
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

// Unit tests for helix::webcam service-state cross-checking.
//
// A crowsnest in `service_state: failed` still leaves its entry in the webcam
// database, and a relative snapshot_url is never probed, so systemd is the only
// sign the stream is dead (#1351).
//
// The rule is asymmetric: it hides a camera ONLY on a positive "this service is
// down" from systemd. An unknown service, an absent service_state and every
// transient systemd state read as available, because hiding a working camera is
// worse than offering a dead one.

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

// Unit tests for helix::probe_snapshot_reachable().
//
// Discovery guards against a stale ABSOLUTE webcam snapshot URL (an install-time
// LAN IP since changed by DHCP) by probing it once at startup. The probe must
// separate two answers that a single timeout conflates:
//
//   - "nothing is listening"      → reject, and reject fast
//   - "listening, but slow"       → accept
//
// A go2rtc endpoint transcoding H.264 waits for the next keyframe before it can
// emit a JPEG — measured at up to ~2.9s on a Pi 5. libhv clamps the connect phase
// to MIN(connect_timeout, timeout), so the old single 2s budget covered both
// phases and rejected that live camera exactly like a dead host
// (prestonbrown/helixscreen#1205).
//
// These tests run against a real local HTTP server, not a mock: the behavior under
// test lives entirely in libhv's timeout handling, which a mock would not exercise.

TEST_CASE("https goes to the platform TLS stack only when libhv has none",
          "[webcam][discovery][probe][1891]") {
    // libhv is built without SSL on Android: an https probe through it fails
    // without reaching the camera, so it has to take the platform bridge.
    REQUIRE(needs_platform_tls("https://cam.example/snapshot", false));
    REQUIRE(needs_platform_tls("HTTPS://cam.example/snapshot", false));

    // Plain http works through libhv everywhere and keeps its two budgets.
    REQUIRE_FALSE(needs_platform_tls("http://192.168.1.5/snapshot", false));
    REQUIRE_FALSE(needs_platform_tls("http://httpsproxy.local/snapshot", false));

    // With SSL compiled in, libhv handles https itself.
    REQUIRE_FALSE(needs_platform_tls("https://cam.example/snapshot", true));
}

TEST_CASE("Stream probe answers from the status line of a body that never ends",
          "[webcam][discovery][probe]") {
    ProbeServer server;
    REQUIRE(server.started());

    bool reachable = false;
    const long long elapsed_ms =
        time_ms([&] { reachable = probe_stream_reachable(server.url("/stream")); });
    REQUIRE(reachable);
    // Reading the body would run out the whole response budget.
    CHECK(elapsed_ms < kSnapshotProbeConnectTimeoutSec * 1000);
}

TEST_CASE("Each probe answers for what the server holds at the URL",
          "[webcam][discovery][probe][1205]") {
    ProbeServer server;
    REQUIRE(server.started());

    const auto snapshot = +[](const std::string& url) { return probe_snapshot_reachable(url); };
    const auto status = +[](const std::string& url) { return probe_status_is_ok(url); };
    const auto image = +[](const std::string& url) { return probe_image_reachable(url); };
    struct Row {
        const char* path;
        bool (*probe)(const std::string&);
        bool answers;
    };
    const Row rows[] = {
        {"/fast.jpg", snapshot, true},
        // Something listens, but the URL is stale.
        {"/missing.jpg", snapshot, false},
        {"/moved", status, true},
        // A redirect loop ends after a few hops.
        {"/loop", status, false},
        // An image probe wants an image, not any 200.
        {"/image.jpg", image, true},
        {"/page", image, false},
        {"/missing.jpg", image, false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.path, row.answers);
        CHECK(row.probe(server.url(row.path)) == row.answers);
    }
}

// Unit tests for webcam URL resolution and snapshot-endpoint usability.
//
// Two discovery rules:
//  1. MoonrakerAPI::resolve_webcam_url() port handling — strip the port only for
//     the Moonraker-direct case (:7125, webcam lives on the :80 reverse proxy);
//     keep the port for reverse-proxy connections (e.g. a Creality K2 on :4408).
//  2. helix::is_usable_snapshot_url() — reject HTML viewer pages (/snapshot.html,
//     /camera.html) so the discovery snapshot fallback never enters a never-decodes
//     snapshot-only mode.

TEST_CASE("resolve_webcam_url resolves a relative URL against the HTTP base", "[api][webcam]") {
    struct Row {
        const char* base;
        const char* url;
        const char* resolved;
    };
    const Row rows[] = {
        // Direct to Moonraker: the reverse proxy on :80 serves the webcam.
        {"http://192.168.1.112:7125", "/webcam/?action=stream",
         "http://192.168.1.112/webcam/?action=stream"},
        // Through a reverse proxy (a K2 on :4408) the webcam shares its port.
        {"http://192.168.1.74:4408", "/snapshot.html", "http://192.168.1.74:4408/snapshot.html"},
        {"http://192.168.1.74:4408", "/webcam/?action=snapshot",
         "http://192.168.1.74:4408/webcam/?action=snapshot"},
        {"http://camera.local", "/webcam/?action=stream",
         "http://camera.local/webcam/?action=stream"},
        {"http://192.168.1.74:4408", "http://10.0.0.5:8080/?action=stream",
         "http://10.0.0.5:8080/?action=stream"},
        {"http://192.168.1.112:7125", "https://cam.example.com/stream.mjpg",
         "https://cam.example.com/stream.mjpg"},
        {"http://192.168.1.74:4408", "", ""},
        {"", "/webcam/?action=stream", "/webcam/?action=stream"},
        // A base with no scheme separator is prepended as-is.
        {"garbage-no-scheme", "/webcam", "garbage-no-scheme/webcam"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.base, row.url);
        CHECK(resolve_with_base(row.base, row.url) == row.resolved);
    }
}

TEST_CASE("label scan source: scanner, default camera, chosen camera", "[webcam][camera][scan]") {
    const WebcamInfo nozzle = mjpeg("Nozzle", "/nozzle/");
    const WebcamInfo bed = mjpeg("Bed", "/bed/");
    using Kind = ScanSource::Kind;

    struct Row {
        const char* what;
        bool scanner;
        const char* setting;
        std::vector<WebcamInfo> cams;
        Kind kind;
        const char* camera;
        bool move_bed;
    };
    const Row rows[] = {
        {"a scanner wins over any camera", true, "Bed", {nozzle, bed}, Kind::Scanner, "", false},
        {"Auto is the default camera and moves the bed",
         false,
         "",
         {nozzle, bed},
         Kind::Camera,
         "Nozzle",
         true},
        {"a chosen other camera keeps the bed still",
         false,
         "Bed",
         {nozzle, bed},
         Kind::Camera,
         "Bed",
         false},
        {"naming the default camera still moves the bed",
         false,
         "Nozzle",
         {nozzle, bed},
         Kind::Camera,
         "Nozzle",
         true},
        {"a camera missing from the list falls back to Auto",
         false,
         "Gone",
         {nozzle, bed},
         Kind::Camera,
         "Nozzle",
         true},
        {"a chosen camera that is down falls back to Auto",
         false,
         "Bed",
         {nozzle, down(bed)},
         Kind::Camera,
         "Nozzle",
         true},
        {"no usable camera and no scanner", false, "", {down(nozzle)}, Kind::None, "", false},
    };
    for (const Row& row : rows) {
        INFO(row.what);
        const ScanSource got = pick_scan_source(row.scanner, row.setting, row.cams);
        CHECK(got.kind == row.kind);
        CHECK(got.camera == row.camera);
        CHECK(got.move_bed == row.move_bed);
    }
}
