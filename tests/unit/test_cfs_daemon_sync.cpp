// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The notice Creality's local daemon gets after a CFS slot edit: the pure builders,
// the loopback transport, per-bay ordering, and the backend call site.

#include "../test_helpers/backend_harness.h"
#include "../test_helpers/cfs_box_fixtures.h"
#include "../test_helpers/loopback_ws_server.h"
#include "ams_backend_cfs.h"
#include "cfs_daemon_sync.h"
#include "core/http_executor.h"
#include "core/update_queue.h"
#include "external_spool_slot.h"

#include <chrono>
#include <functional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::cfs;
using helix::printer::AmsBackendCfs;
using json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

namespace {

int ms_elapsed_since(Clock::time_point since) {
    return static_cast<int>(std::chrono::duration_cast<milliseconds>(Clock::now() - since).count());
}

// ---------------------------------------------------------------------------
// Backend fixture
// ---------------------------------------------------------------------------

/// A CFS backend that captures the gcode and the daemon notices it would send.
class DaemonCfs : public AmsBackendCfs {
  public:
    using AmsBackendCfs::AmsBackendCfs;
    using AmsBackendCfs::daemon_endpoint_;
    using AmsBackendCfs::execute_gcode;

    AmsError execute_gcode(const std::string& gcode) override {
        captured.push_back(gcode);
        return AmsErrorHelper::success();
    }

    AmsError execute_gcode(const std::string& gcode, helix::SharedCallback<void()> on_complete,
                           helix::SharedCallback<void(const MoonrakerError&)> on_error,
                           bool /*silent*/) override {
        captured.push_back(gcode);
        if (klipper_rejects) {
            if (on_error) {
                MoonrakerError err;
                err.type = MoonrakerErrorType::JSON_RPC_ERROR;
                err.message = "rejected";
                on_error(err);
            }
        } else if (on_complete) {
            on_complete();
        }
        return AmsErrorHelper::success();
    }

    bool klipper_rejects = false;
    bool send_for_real = false;
    std::vector<std::string> captured;
    std::vector<DaemonMaterial> notices;

  protected:
    void notify_slot_daemon(const DaemonMaterial& material) override {
        notices.push_back(material);
        if (send_for_real) {
            AmsBackendCfs::notify_slot_daemon(material);
        }
    }
};

/// Bay B holds the K1 Generic PETG code; A, C and D hold nothing.
json stock_box() {
    return helix::test::make_unit_box_explicit(
        {"-1", "000003", "-1", "-1"}, {"-1", "01B04AE", "-1", "-1"},
        {"Generic", "Generic", "-1", "-1"}, {"-1", "-1", "-1", "-1"});
}

struct EditRig {
    helix::test::StartedBackend<DaemonCfs> backend;

    EditRig() {
        backend.fire_status(json{{"params", json::array({json{{"box", stock_box()}}, 0})}});
        backend.captured.clear();
    }

    AmsError edit(int slot, const std::string& material, const std::string& brand, uint32_t color,
                  std::optional<float> pressure_advance = std::nullopt) {
        SlotInfo info;
        info.pressure_advance = pressure_advance;
        info.material = material;
        info.brand = brand;
        info.color_rgb = color;
        return backend.apply_user_edit(slot, info);
    }
};

bool any_gcode_has(const DaemonCfs& backend, const std::string& needle) {
    for (const auto& gcode : backend.captured) {
        if (gcode.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

} // namespace

// ---------------------------------------------------------------------------
// Pure functions
// ---------------------------------------------------------------------------

TEST_CASE("daemon address: a global bay index names its box and bay", "[cfs][daemon_sync]") {
    const int holder = helix::ui::kExternalSpoolSlot;

    const auto first = daemon_address(0, holder);
    REQUIRE(first);
    CHECK(first->box_id == 1);
    CHECK(first->slot_id == 0);

    const auto t2c = daemon_address(6, holder);
    REQUIRE(t2c);
    CHECK(t2c->box_id == 2);
    CHECK(t2c->slot_id == 2);

    const auto last = daemon_address(15, holder);
    REQUIRE(last);
    CHECK(last->box_id == 4);
    CHECK(last->slot_id == 3);

    const auto external = daemon_address(holder, holder);
    REQUIRE(external);
    CHECK(external->box_id == 0);
    CHECK(external->slot_id == 0);

    CHECK_FALSE(daemon_address(16, holder));
    CHECK_FALSE(daemon_address(-1, holder));
}

TEST_CASE("daemon color: 0RRGGBB in lower case, alpha never leaks", "[cfs][daemon_sync]") {
    CHECK(daemon_color(0xFFFFFF) == "#0ffffff");
    CHECK(daemon_color(0xFFF014) == "#0fff014");
    CHECK(daemon_color(0) == "#0000000");
    CHECK(daemon_color(0xAA112233) == "#0112233");
}

TEST_CASE("daemon frame: ten fields as the daemon reads them", "[cfs][daemon_sync]") {
    DaemonMaterial m;
    m.box_id = 1;
    m.slot_id = 0;
    m.rfid = "04001";
    m.type = "PLA";
    m.vendor = "Creality";
    m.name = "CR-PLA";
    m.color_rgb = 0xFFFFFF;
    m.min_temp_c = 190;
    m.max_temp_c = 240;

    const std::string text = encode_modify_material(m);
    const json frame = json::parse(text, nullptr, false);
    REQUIRE_FALSE(frame.is_discarded());
    CHECK(frame["method"] == "set");
    const json& body = frame["params"]["modifyMaterial"];
    CHECK(body.size() == 10);
    CHECK(body["boxId"] == 1);
    CHECK(body["id"] == 0);
    CHECK(body["rfid"] == "04001");
    CHECK(body["type"] == "PLA");
    CHECK(body["vendor"] == "Creality");
    CHECK(body["name"] == "CR-PLA");
    CHECK(body["color"] == "#0ffffff");
    CHECK(body["minTemp"].is_number_float());
    CHECK(body["minTemp"].get<double>() == 190.0);
    CHECK(body["maxTemp"].get<double>() == 240.0);
    CHECK(body["pressure"] == "0.04");
    CHECK(text.find("190.0") != std::string::npos);
}

// ---------------------------------------------------------------------------
// Transport
// ---------------------------------------------------------------------------

TEST_CASE("daemon send: nothing listening fails at the connect timeout",
          "[cfs][daemon_sync][slow]") {
    DaemonEndpoint endpoint;
    endpoint.port = helix::test::LoopbackWsServer::closed_port();
    REQUIRE(endpoint.port > 0);

    const auto start = Clock::now();
    CHECK(send_daemon_frame(endpoint, "{}") == DaemonSendResult::ConnectFailed);
    CHECK(ms_elapsed_since(start) <= endpoint.connect_timeout_ms + 100);
}

TEST_CASE("daemon send: a peer that never answers ends at the budget", "[cfs][daemon_sync][slow]") {
    helix::test::LoopbackWsServer server(helix::test::LoopbackWsServer::Mode::Silent);
    DaemonEndpoint endpoint;
    endpoint.port = server.port();
    endpoint.total_budget_ms = 300;

    const auto start = Clock::now();
    CHECK(send_daemon_frame(endpoint, "{}") == DaemonSendResult::TimedOut);
    const int took = ms_elapsed_since(start);
    CHECK(took >= 250);
    CHECK(took < endpoint.total_budget_ms + 150);
}

TEST_CASE("daemon send: the daemon receives the payload as one masked text frame",
          "[cfs][daemon_sync]") {
    helix::test::LoopbackWsServer server;
    DaemonEndpoint endpoint;
    endpoint.port = server.port();
    const std::string payload = R"({"method":"set","params":{}})";

    CHECK(send_daemon_frame(endpoint, payload) == DaemonSendResult::Delivered);

    const auto received = server.wait_for_text_frame(milliseconds(3000));
    REQUIRE(received);
    CHECK(*received == payload);
}

// ---------------------------------------------------------------------------
// Ordering
// ---------------------------------------------------------------------------

namespace {

/// Holds queued jobs so a test runs them in the order it chooses.
struct HeldJobs {
    std::vector<std::function<void()>> jobs;
    std::vector<std::string> sent;

    DaemonJobSubmitter submitter() {
        return [this](std::function<void()> job) { jobs.push_back(std::move(job)); };
    }
    DaemonFrameSender sender() {
        return [this](const DaemonEndpoint&, const std::string& payload) {
            sent.push_back(payload);
            return DaemonSendResult::Delivered;
        };
    }
    void post(const DaemonAddress& bay, const std::string& payload) {
        post_daemon_frame(DaemonEndpoint{}, bay, payload, submitter(), sender());
    }
};

} // namespace

TEST_CASE("daemon post: a newer notice for a bay replaces an older one", "[cfs][daemon_sync]") {
    HeldJobs held;
    held.post({2, 1}, "older");
    held.post({2, 1}, "newer");
    REQUIRE(held.jobs.size() == 2);

    SECTION("the newer job runs first") {
        held.jobs[1]();
        held.jobs[0]();
        CHECK(held.sent == std::vector<std::string>{"newer"});
    }
    SECTION("the older job runs first") {
        held.jobs[0]();
        held.jobs[1]();
        CHECK(held.sent == std::vector<std::string>{"newer"});
    }
}

TEST_CASE("daemon post: notices for different bays never replace each other",
          "[cfs][daemon_sync]") {
    HeldJobs held;
    held.post({2, 1}, "a");
    held.post({2, 2}, "b");
    held.post({0, 0}, "c");
    REQUIRE(held.jobs.size() == 3);

    for (auto it = held.jobs.rbegin(); it != held.jobs.rend(); ++it) {
        (*it)();
    }
    CHECK(held.sent == std::vector<std::string>{"c", "b", "a"});
}

// ---------------------------------------------------------------------------
// Backend call site
// ---------------------------------------------------------------------------

TEST_CASE("CFS edit: a material and color write notifies the daemon", "[cfs][daemon_sync]") {
    EditRig rig;
    REQUIRE(rig.edit(0, "PETG", "Generic", 0xFF0000).success());

    REQUIRE(rig.backend.captured.size() == 2);
    CHECK(rig.backend.captured[0].find("PART=material_type DATA=000003") != std::string::npos);
    REQUIRE(rig.backend.notices.size() == 1);
    const DaemonMaterial& notice = rig.backend.notices[0];
    CHECK(notice.box_id == 1);
    CHECK(notice.slot_id == 0);
    CHECK(notice.rfid == "00003");
    CHECK(notice.type == "PETG");
    CHECK(notice.vendor == "Generic");
    CHECK(notice.color_rgb == 0xFF0000);
    CHECK(notice.min_temp_c > 0);
    CHECK(notice.max_temp_c >= notice.min_temp_c);
}

TEST_CASE("CFS edit: a write that empties the material or the color sends no notice",
          "[cfs][daemon_sync]") {
    EditRig rig;

    SECTION("empty material") {
        REQUIRE(rig.edit(0, "", "", 0xFF0000).success());
    }
    SECTION("placeholder color") {
        REQUIRE(rig.edit(0, "PETG", "Generic", kAmsDefaultSlotColor).success());
    }

    CHECK_FALSE(rig.backend.captured.empty());
    CHECK(rig.backend.notices.empty());
}

TEST_CASE("CFS edit: a color-only write describes the material the bay keeps",
          "[cfs][daemon_sync]") {
    EditRig rig;

    SECTION("bay B holds PETG, so the notice names it and not the pick") {
        REQUIRE(rig.edit(1, "Unobtanium", "ACME", 0x00FF00).success());

        CHECK_FALSE(any_gcode_has(rig.backend, "PART=material_type"));
        REQUIRE(rig.backend.notices.size() == 1);
        const DaemonMaterial& notice = rig.backend.notices[0];
        CHECK(notice.slot_id == 1);
        CHECK(notice.rfid.empty());
        CHECK(notice.type == "PETG");
        CHECK(notice.name != "Unobtanium");
        CHECK(notice.vendor != "ACME");
        CHECK(notice.min_temp_c > 0);
        CHECK(notice.max_temp_c > 0);
        CHECK(notice.color_rgb == 0x00FF00);
    }
    SECTION("bay D holds nothing, so there is nothing to describe") {
        REQUIRE(rig.edit(3, "Unobtanium", "ACME", 0x00FF00).success());

        CHECK_FALSE(any_gcode_has(rig.backend, "PART=material_type"));
        CHECK(rig.backend.notices.empty());
    }
}

TEST_CASE("CFS edit: a tag UID is never the notice's vendor", "[cfs][daemon_sync]") {
    EditRig rig;
    const std::string uid = "04A1B2C3D4E5F6";
    REQUIRE(rig.edit(0, "PETG", uid, 0xFF0000).success());

    REQUIRE(rig.backend.notices.size() == 1);
    CHECK(rig.backend.notices[0].vendor != uid);
}

TEST_CASE("CFS edit: a write Klipper rejects sends no notice", "[cfs][daemon_sync]") {
    EditRig rig;
    rig.backend.klipper_rejects = true;
    rig.edit(0, "PETG", "Generic", 0xFF0000);

    CHECK_FALSE(rig.backend.captured.empty());
    CHECK(rig.backend.notices.empty());
}

TEST_CASE("CFS edit: an absent daemon does not slow the edit", "[cfs][daemon_sync][slow]") {
    EditRig rig;
    rig.backend.send_for_real = true;
    rig.backend.daemon_endpoint_.port = helix::test::LoopbackWsServer::closed_port();
    helix::http::HttpExecutor::fast().start();

    const auto start = Clock::now();
    REQUIRE(rig.edit(0, "PETG", "Generic", 0xFF0000).success());
    CHECK(ms_elapsed_since(start) < 50);

    REQUIRE(rig.backend.captured.size() == 2);
    CHECK(rig.backend.captured[1] == "BOX_UPDATE_SAME_MATERIAL_LIST");
    CHECK(rig.backend.notices.size() == 1);
}

TEST_CASE("CFS edit: a daemon that is there receives the bay's frame", "[cfs][daemon_sync][slow]") {
    helix::test::LoopbackWsServer server;
    EditRig rig;
    rig.backend.send_for_real = true;
    rig.backend.daemon_endpoint_.port = server.port();
    helix::http::HttpExecutor::fast().start();

    REQUIRE(rig.edit(1, "PETG", "Generic", 0x123456).success());

    const auto received = server.wait_for_text_frame(milliseconds(3000));
    REQUIRE(received);
    const json frame = json::parse(*received, nullptr, false);
    REQUIRE_FALSE(frame.is_discarded());
    const json& body = frame["params"]["modifyMaterial"];
    CHECK(body["boxId"] == 1);
    CHECK(body["id"] == 1);
    CHECK(body["color"] == "#0123456");
}

TEST_CASE("daemon frame: pressure is the lane's K, else the value for a bay with none",
          "[cfs][daemon_sync][lane_pa]") {
    DaemonMaterial m;
    m.type = "PLA";
    const auto pressure = [&m] {
        const json frame = json::parse(encode_modify_material(m), nullptr, false);
        return frame["params"]["modifyMaterial"]["pressure"];
    };

    CHECK(pressure() == "0.04");
    m.pressure_advance = 0.0425f;
    CHECK(pressure() == "0.043");
    m.pressure_advance = 0.028f;
    CHECK(pressure() == "0.028");
    m.pressure_advance = 0.0f;
    CHECK(pressure() == "0.000");
    // A K no lane may hold is not sent as one.
    m.pressure_advance = 5.0f;
    CHECK(pressure() == "0.04");
}

TEST_CASE("CFS edit: the notice carries the edited lane's K", "[cfs][daemon_sync][lane_pa]") {
    EditRig rig;

    SECTION("a lane with a K") {
        REQUIRE(rig.edit(0, "PETG", "Generic", 0xFF0000, 0.031f).success());
        REQUIRE(rig.backend.notices.size() == 1);
        REQUIRE(rig.backend.notices[0].pressure_advance.has_value());
        CHECK(*rig.backend.notices[0].pressure_advance == Catch::Approx(0.031f));
    }
    SECTION("a lane with none") {
        REQUIRE(rig.edit(0, "PETG", "Generic", 0xFF0000).success());
        REQUIRE(rig.backend.notices.size() == 1);
        CHECK_FALSE(rig.backend.notices[0].pressure_advance.has_value());
    }
    SECTION("a color-only write on a bay that keeps its material") {
        REQUIRE(rig.edit(1, "Unobtanium", "ACME", 0x00FF00, 0.05f).success());
        REQUIRE(rig.backend.notices.size() == 1);
        CHECK(rig.backend.notices[0].pressure_advance == std::optional<float>(0.05f));
    }
}
