// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_discovery_machine_name.cpp
 * @brief The vendor model string in machine.system_info must reach detection
 *
 * `printer.info.hostname` is whatever the rootfs was imaged with, and several
 * vendors ship a stock distro default there — a QIDI Q2 reports `linaro-alip`,
 * which names neither the vendor nor the model. The same printer's
 * `machine.system_info` reply carries `system_info.machine_name` = `QIDI@Q2`,
 * the strongest identification signal the machine offers.
 *
 * PrinterDetector::auto_detect() reads exactly one identity string out of
 * PrinterDiscovery — `hostname()` (printer_detector.cpp, auto_detect) — so the
 * model string has to arrive there or it cannot influence detection at all.
 *
 * These drive the REAL discovery sequence against scripted replies.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/failing_discovery_client.h"
#include "moonraker_client_mock.h"
#include "printer_detector.h"
#include "printer_discovery.h"
#include "test_helpers/mock_client_subclass.h"

#include <functional>
#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"

using json = nlohmann::json;

namespace {

using Client = helix::testing::ShutdownFirst<helix::test::FailingDiscoveryClient>;

/// Scripts the two replies that name the machine; an empty string is a key left out.
void script_identity(Client& client, const std::string& hostname,
                     const std::string& machine_name = "", const std::string& os_codename = "",
                     const std::string& app = "Klipper", const json& software_version = "v0.12.0") {
    client.replies["printer.info"] = {{"state", "ready"},
                                      {"state_message", "Printer is ready"},
                                      {"hostname", hostname},
                                      {"app", app},
                                      {"software_version", software_version}};
    json system_info = {{"cpu_info", {{"cpu_count", 4}, {"processor", "aarch64"}}},
                        {"distribution", {{"name", "Ubuntu 20.04.6 LTS"}, {"id", "ubuntu"}}}};
    if (!machine_name.empty()) {
        system_info["machine_name"] = machine_name;
    }
    if (!os_codename.empty()) {
        system_info["distribution"]["codename"] = os_codename;
    }
    client.replies["machine.system_info"] = {{"system_info", system_info}};
}

void discover(Client& client) {
    client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);
    client.discover([]() {}, [](const std::string&) {});
}

/**
 * @brief Mock transport whose machine.system_info reply arrives only when the
 *        test releases it, carrying a Z-Mod codename
 *
 * Every other method answers at once from the mock persona, so without an
 * ordering guarantee the pass would complete before the reply is released.
 */
class LateSystemInfoClient : public helix::testing::MockClientSubclass {
  public:
    explicit LateSystemInfoClient(PrinterType type) : MockClientSubclass(type) {}

    using MoonrakerClientMock::send_jsonrpc;

    void discover_printer_real(std::function<void()> on_complete) {
        MoonrakerClient::discover_printer(std::move(on_complete), [](const std::string&) {});
    }

    helix::RequestId send_jsonrpc(
        const std::string& method, const json& params,
        helix::SharedCallback<void(const json&)> success_cb,
        helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms = 0,
        bool silent = false,
        std::optional<helix::rpc_error_policy::CallerIntent> intent = std::nullopt) override {
        if (method == "machine.system_info") {
            held_ = std::move(success_cb);
            return 0;
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(success_cb),
                                                 std::move(error_cb), timeout_ms, silent, intent);
    }

    bool holding() const {
        return static_cast<bool>(held_);
    }

    void release_system_info(const std::string& codename) {
        auto cb = std::move(held_);
        held_ = nullptr;
        json system_info = {{"cpu_info", {{"cpu_count", 2}, {"processor", "mips"}}},
                            {"distribution", {{"name", "zmod 1.7.5"}, {"codename", codename}}}};
        cb(json{{"jsonrpc", "2.0"}, {"result", {{"system_info", system_info}}}});
    }

  private:
    helix::SharedCallback<void(const json&)> held_;
};

} // namespace

TEST_CASE("Discovery carries the model string and codename into detection's hardware",
          "[discovery][detector][qidi][q2][creator5][1881]") {
    LVGLTestFixture fixture;
    struct Row {
        const char* name;
        const char* hostname;
        const char* machine_name;
        const char* os_codename;
        const char* identity; // what PrinterDetector scores as hostname()
    };
    const Row rows[] = {
        // A stock Q2's hostname names neither the vendor nor the model.
        {"vendor model string", "linaro-alip", "QIDI@Q2", "", "QIDI@Q2"},
        {"no model string", "voron-trident-300", "", "", "voron-trident-300"},
        // Z-Mod writes the stock model there, all that separates a Creator 5 from a Pro.
        {"distribution codename", "flashforge", "", "Creator5 2.0.0", "flashforge"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        Client client;
        script_identity(client, row.hostname, row.machine_name, row.os_codename);
        discover(client);

        CHECK(client.hardware().hostname().find(row.identity) != std::string::npos);
        CHECK(client.hardware().os_codename() == row.os_codename);
    }
}

TEST_CASE("Discovery waits for a late machine.system_info before it completes",
          "[discovery][detector][creator5][1881]") {
    // Detection runs on the pass's completed snapshot. A codename that lands
    // after completion names nothing, and a rooted non-Pro is called a Pro.
    LVGLTestFixture fixture;

    helix::testing::ShutdownFirst<LateSystemInfoClient> client(
        helix::mock::PrinterType::FLASHFORGE_CREATOR5_ZMOD);
    client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);

    bool completed = false;
    std::string detected_at_completion;
    client.discover_printer_real([&]() {
        completed = true;
        detected_at_completion = PrinterDetector::auto_detect(client.hardware()).type_name;
    });

    REQUIRE(client.holding());
    CHECK_FALSE(completed);

    client.release_system_info("Creator5 2.0.0");

    REQUIRE(completed);
    CHECK(detected_at_completion == "FlashForge Creator 5");
}

TEST_CASE("Discovery reads the firmware, its version and [respond]",
          "[discovery][printer_discovery][versions][first_layer_coach]") {
    LVGLTestFixture fixture;
    Client client;
    script_identity(client, "voron-trident-300", "", "", "Kalico", "v2026.07.00-0-g30c65e09");
    discover(client);

    CHECK(client.hardware().software_version() == "v2026.07.00-0-g30c65e09");
    CHECK(client.hardware().is_kalico());
    CHECK(std::string(client.hardware().firmware_name()) == "Kalico");
    // The mock printer loads [respond], as Mainsail's and Fluidd's configs do.
    REQUIRE(client.hardware().has_respond());
    CHECK(*client.hardware().has_respond());

    SECTION("a later discovery of a Klipper printer drops the Kalico marker") {
        script_identity(client, "voron-trident-300", "", "", "Klipper", "v0.13.0-100-gabcdef12");
        discover(client);

        CHECK(client.hardware().software_version() == "v0.13.0-100-gabcdef12");
        CHECK_FALSE(client.hardware().is_kalico());
        CHECK(std::string(client.hardware().firmware_name()) == "Klipper");
    }

    SECTION("a version that is not a string reads as unknown") {
        script_identity(client, "voron-trident-300", "", "", "Klipper", 42);
        discover(client);

        CHECK(client.hardware().software_version() == "unknown");
        CHECK_FALSE(client.hardware().is_kalico());
    }

    SECTION("[respond] is false without the section, and forgotten on clear") {
        helix::PrinterDiscovery hw;
        hw.parse_respond(json{{"printer", json::object()}});
        REQUIRE(hw.has_respond());
        CHECK_FALSE(*hw.has_respond());
        hw.parse_respond(json{{"respond", json::object()}});
        CHECK(*hw.has_respond());
        hw.clear();
        CHECK_FALSE(hw.has_respond());
    }
}
