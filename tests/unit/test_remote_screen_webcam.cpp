// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_remote_screen_webcam.cpp
 * @brief The webcam entry the screen server registers in Moonraker, and the round
 *        trip through the mock's registry.
 */

#include "../lvgl_test_fixture.h"
#include "host_identity.h"
#include "json_utils.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"
#include "remote_screen_webcam.h"
#include "webcam_selection.h"

#include <algorithm>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using json = nlohmann::json;

TEST_CASE("webcam item: route or LAN, control and frame size decide the entry",
          "[remote_screen][webcam]") {
    struct Row {
        const char* name;
        bool enabled, control;
        const char* route;
        const char* ip;
        int port, w, h;
        const char* service; // nullptr: no entry
        const char* stream;
        const char* snapshot;
        const char* ratio; // nullptr: none, so Moonraker keeps its own default
    };
    const char* kRoute = "/helixscreen/screen/";
    const char* kShot = "/helixscreen/screen/snapshot.jpg";
    const Row rows[] = {
        {"view behind nginx", true, false, kRoute, "10.0.0.5", 7130, 800, 480, "mjpegstreamer",
         "/helixscreen/screen/stream.mjpg", kShot, "5:3"},
        {"control behind nginx", true, true, kRoute, "", 7130, 1024, 600, "iframe", kRoute, kShot,
         "128:75"},
        {"view on the LAN", true, false, "", "192.168.1.40", 7130, 480, 800, "mjpegstreamer",
         "http://192.168.1.40:7130/stream.mjpg", "http://192.168.1.40:7130/snapshot.jpg", "3:5"},
        {"control on the LAN", true, true, "", "192.168.1.40", 7131, 1920, 1080, "iframe",
         "http://192.168.1.40:7131/", "http://192.168.1.40:7131/snapshot.jpg", "16:9"},
        {"square", true, false, kRoute, "", 7130, 480, 480, "mjpegstreamer",
         "/helixscreen/screen/stream.mjpg", kShot, "1:1"},
        {"size unknown", true, true, "", "192.168.1.40", 7130, 0, 0, "iframe",
         "http://192.168.1.40:7130/", "http://192.168.1.40:7130/snapshot.jpg", nullptr},
        {"negative width", true, true, kRoute, "", 7130, -800, 480, "iframe", kRoute, kShot,
         nullptr},
        {"sharing off", false, false, "/r/", "10.0.0.5", 7130, 800, 480, nullptr, "", "", nullptr},
        // No address a browser could reach: registering would only mislead.
        {"LAN with no address", true, false, "", "", 7130, 800, 480, nullptr, "", "", nullptr},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        auto item = remote_screen_webcam_item(kRemoteScreenWebcamName, r.enabled, r.control,
                                              r.route, r.ip, r.port, r.w, r.h);
        REQUIRE(item.has_value() == (r.service != nullptr));
        if (!item) {
            continue;
        }
        CHECK((*item)["name"] == kRemoteScreenWebcamName);
        CHECK((*item)["service"] == r.service);
        CHECK((*item)["stream_url"] == r.stream);
        CHECK((*item)["snapshot_url"] == r.snapshot);
        if (!r.control) { // only the MJPEG stream has a frame rate
            CHECK((*item)["target_fps"] == 2);
        }
        CHECK((*item)["location"] == "printer");
        CHECK((*item)["enabled"] == true);
        REQUIRE(item->contains("aspect_ratio") == (r.ratio != nullptr));
        if (r.ratio) {
            CHECK((*item)["aspect_ratio"] == r.ratio);
        }
    }
}

TEST_CASE("select_lan_ipv4 skips 127.x, 169.254.x and IPv6", "[remote_screen][webcam]") {
    CHECK(select_lan_ipv4({"127.0.0.1", "::1", "fe80::1", "169.254.3.4", "192.168.1.9",
                           "10.0.0.2"}) == "192.168.1.9");
    CHECK(select_lan_ipv4({"127.0.0.1", "fe80::1"}).empty());
    CHECK(select_lan_ipv4({}).empty());
}

TEST_CASE("is_own_screen_webcam matches this screen's entry and another screen's",
          "[remote_screen][webcam]") {
    const std::string own = kRemoteScreenWebcamName;
    const std::pair<std::string, bool> rows[] = {
        {own, true},
        {own + " (helixpi)", true},
        {"Nozzle", false},
        {"HelixScreen Screenshots", false},
    };
    for (const auto& [name, ours] : rows) {
        CAPTURE(name);
        WebcamInfo cam;
        cam.name = name;
        CHECK(webcam::is_own_screen_webcam(cam) == ours);
    }
}

TEST_CASE("webcam name: the plain name on this host, the host name added for another's Moonraker",
          "[remote_screen][webcam]") {
    // Two screens on one Moonraker must not overwrite each other's entry.
    CHECK(remote_screen_webcam_name(true, "helixpi") == kRemoteScreenWebcamName);
    CHECK(remote_screen_webcam_name(false, "helixpi") ==
          std::string(kRemoteScreenWebcamName) + " (helixpi)");
    CHECK(remote_screen_webcam_name(false, "") == kRemoteScreenWebcamName);
}

TEST_CASE("the nginx route only applies when Moonraker is on this host",
          "[remote_screen][webcam]") {
    // The route is this host's nginx guarding this host's Moonraker; a screen pointed at
    // another printer faces the LAN with pairing instead.
    CHECK(remote_screen_effective_route(false, "/helixscreen/screen/") == "/helixscreen/screen/");
    CHECK(remote_screen_effective_route(true, "/helixscreen/screen/").empty());
    CHECK(remote_screen_effective_route(false, "").empty());
}

TEST_CASE("webcam item carries the screen marker; parse and is_own_screen_webcam read it",
          "[remote_screen][webcam]") {
    auto item =
        remote_screen_webcam_item(kRemoteScreenWebcamName, true, false, "/r/", "", 7130, 800, 480);
    REQUIRE(item.has_value());
    json renamed = *item;
    renamed["name"] = "Printer screen";
    const WebcamInfo cam = webcam::parse_webcam_entry(renamed);
    CHECK(cam.screen_server);
    CHECK(webcam::is_own_screen_webcam(cam));
    // A feed the user added has no marker, whatever it is called.
    const WebcamInfo feed = webcam::parse_webcam_entry(json{{"name", "Printer screen"}});
    CHECK_FALSE(feed.screen_server);
    CHECK_FALSE(webcam::is_own_screen_webcam(feed));
}

namespace {

/// The screen's webcam entry tracked across reconciles, against the mock's registry.
struct WebcamReconcileHarness {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    PrinterState state;
    std::unique_ptr<MoonrakerAPI> api;
    std::string uid;
    int stores = 0;

    WebcamReconcileHarness() {
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPI>(client, state);
    }

    std::optional<json> item(const std::string& lan_ip = "192.168.1.40") const {
        return remote_screen_webcam_item(kRemoteScreenWebcamName, true, false, "", lan_ip, 7130,
                                         800, 480);
    }

    void reconcile(const std::optional<json>& want) {
        reconcile_remote_screen_webcam(*api, want, kRemoteScreenWebcamName, uid,
                                       [this](const std::string& u) {
                                           uid = u;
                                           ++stores;
                                       });
    }

    std::vector<WebcamInfo> screens() {
        std::vector<WebcamInfo> out;
        api->timelapse().get_webcam_list(
            [&](const std::vector<WebcamInfo>& cams) {
                for (const auto& c : cams)
                    if (webcam::is_own_screen_webcam(c))
                        out.push_back(c);
            },
            [](const MoonrakerError&) {});
        return out;
    }

    /// What the user does in Fluidd's webcam settings: a new name and frame rate.
    void rename(const std::string& to) {
        api->timelapse().post_webcam(
            json{{"uid", uid}, {"name", to}, {"target_fps", 5}}, [](const WebcamInfo&) {},
            [](const MoonrakerError&) {});
    }
    /// What Moonraker stored for the tracked entry, aspect_ratio included.
    json stored() {
        auto& posted = client.impl().posted_webcams();
        std::lock_guard<std::mutex> lock(posted.mutex);
        for (const auto& e : posted.items) {
            if (json_util::safe_string(e, "uid", "") == uid) {
                return e;
            }
        }
        return json();
    }
    /// What the user does when the screen tile looks wrong: pick another aspect ratio.
    void set_aspect(const std::string& ratio) {
        api->timelapse().post_webcam(
            json{{"uid", uid}, {"aspect_ratio", ratio}}, [](const WebcamInfo&) {},
            [](const MoonrakerError&) {});
    }
    void remove_in_moonraker() {
        WebcamInfo cam;
        cam.uid = uid;
        api->timelapse().delete_webcam(cam, [] {}, [](const MoonrakerError&) {});
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "screen webcam: a renamed entry is refreshed, never duplicated",
                 "[remote_screen][webcam]") {
    WebcamReconcileHarness h;
    h.reconcile(h.item());
    REQUIRE_FALSE(h.uid.empty());
    REQUIRE(h.screens().size() == 1);

    h.rename("Printer screen");
    // The next connect, on a new DHCP lease.
    h.reconcile(h.item("192.168.1.77"));
    h.reconcile(h.item("192.168.1.77"));

    const auto screens = h.screens();
    REQUIRE(screens.size() == 1);
    CHECK(screens[0].name == "Printer screen");
    CHECK(screens[0].target_fps == 5);
    CHECK(screens[0].snapshot_url == "http://192.168.1.77:7130/snapshot.jpg");
    CHECK(screens[0].uid == h.uid);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "screen webcam: deleted in Moonraker stays deleted until sharing is toggled",
                 "[remote_screen][webcam]") {
    WebcamReconcileHarness h;
    h.reconcile(h.item());
    const std::string first_uid = h.uid;
    h.remove_in_moonraker();

    h.reconcile(h.item());
    CHECK(h.screens().empty());
    CHECK(h.uid == first_uid);

    // Sharing off forgets the entry; on again adds a fresh one.
    h.reconcile(std::nullopt);
    CHECK(h.uid.empty());
    h.reconcile(h.item());
    REQUIRE(h.screens().size() == 1);
    CHECK_FALSE(h.uid.empty());
    CHECK(h.uid != first_uid);
}

TEST_CASE_METHOD(LVGLTestFixture, "screen webcam: sharing off removes a renamed entry by uid",
                 "[remote_screen][webcam]") {
    WebcamReconcileHarness h;
    h.reconcile(h.item());
    h.rename("Printer screen");
    h.reconcile(std::nullopt);
    CHECK(h.screens().empty());
    CHECK(h.uid.empty());
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "screen webcam: with no uid remembered, an entry showing our snapshot is adopted",
                 "[remote_screen][webcam]") {
    WebcamReconcileHarness h;
    // An entry the user renamed and reshaped, with no uid stored for it.
    json legacy = *h.item();
    legacy["name"] = "Printer screen";
    legacy["aspect_ratio"] = "4:3";
    std::string legacy_uid;
    h.api->timelapse().post_webcam(
        legacy, [&](const WebcamInfo& cam) { legacy_uid = cam.uid; }, [](const MoonrakerError&) {});
    REQUIRE_FALSE(legacy_uid.empty());

    h.reconcile(h.item());
    const auto screens = h.screens();
    REQUIRE(screens.size() == 1);
    CHECK(screens[0].name == "Printer screen");
    CHECK(h.uid == legacy_uid);
    CHECK(json_util::safe_string(h.stored(), "aspect_ratio", "") == "4:3");
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "screen webcam: the aspect ratio is set on create and the user's choice is kept",
                 "[remote_screen][webcam]") {
    WebcamReconcileHarness h;
    h.reconcile(h.item());
    REQUIRE_FALSE(h.uid.empty());
    CHECK(json_util::safe_string(h.stored(), "aspect_ratio", "") == "5:3");

    h.set_aspect("16:9");
    // Later connects refresh the entry by uid, and a screen that reports another size
    // still leaves the user's ratio alone.
    h.reconcile(h.item("192.168.1.77"));
    h.reconcile(remote_screen_webcam_item(kRemoteScreenWebcamName, true, false, "", "192.168.1.77",
                                          7130, 1024, 600));
    CHECK(json_util::safe_string(h.stored(), "aspect_ratio", "") == "16:9");
    CHECK(json_util::safe_string(h.stored(), "snapshot_url", "") ==
          "http://192.168.1.77:7130/snapshot.jpg");
}
