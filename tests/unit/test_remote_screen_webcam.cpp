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

TEST_CASE("select_lan_ipv4 skips 127.x, 169.254.x and IPv6", "[remote_screen][webcam]") {
    CHECK(select_lan_ipv4({"127.0.0.1", "::1", "fe80::1", "169.254.3.4", "192.168.1.9",
                           "10.0.0.2"}) == "192.168.1.9");
    CHECK(select_lan_ipv4({"127.0.0.1", "fe80::1"}).empty());
    CHECK(select_lan_ipv4({}).empty());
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
};

} // namespace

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
