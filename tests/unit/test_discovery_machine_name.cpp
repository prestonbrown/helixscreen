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
 * These drive the REAL discovery sequence against a mock transport that answers
 * printer.info and machine.system_info the way a stock Q2 does.
 */

#include "../lvgl_test_fixture.h"
#include "moonraker_client_mock.h"
#include "printer_detector.h"
#include "printer_discovery.h"
#include "test_helpers/mock_client_subclass.h"

#include <algorithm>
#include <cctype>
#include <functional>
#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"

using json = nlohmann::json;

namespace {

/**
 * @brief Mock transport that runs the REAL discovery sequence with scripted
 *        printer.info and machine.system_info replies
 *
 * MoonrakerClientMock overrides discover_printer() with its own shortcut, so
 * the base implementation is what exercises MoonrakerDiscoverySequence. Every
 * method other than the two being scripted falls through to the mock's own
 * handler registry, the same technique as TestDiscoveryClient in
 * test_discovery_klippy_gate.cpp.
 */
class IdentityDiscoveryClient : public helix::testing::MockClientSubclass {
  public:
    IdentityDiscoveryClient(std::string hostname, std::string machine_name)
        : hostname_(std::move(hostname)), machine_name_(std::move(machine_name)) {}

    void discover_printer_real() {
        MoonrakerClient::discover_printer([]() {}, [](const std::string&) {});
    }

    helix::RequestId send_jsonrpc(const std::string& method, const json& params,
                                  helix::SharedCallback<void(const json&)> cb) override {
        if (auto scripted = scripted_reply(method)) {
            if (cb) {
                cb(*scripted);
            }
            return 0;
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(cb));
    }

    helix::RequestId send_jsonrpc(
        const std::string& method, const json& params,
        helix::SharedCallback<void(const json&)> success_cb,
        helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms = 0,
        bool silent = false,
        std::optional<helix::rpc_error_policy::CallerIntent> intent = std::nullopt) override {
        if (auto scripted = scripted_reply(method)) {
            if (success_cb) {
                success_cb(*scripted);
            }
            return 0;
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(success_cb),
                                                 std::move(error_cb), timeout_ms, silent, intent);
    }

    /// The distribution codename the next machine.system_info reply carries.
    void set_os_codename(std::string codename) {
        os_codename_ = std::move(codename);
    }

    /// What the next printer.info reply names as its firmware and version.
    void set_firmware(std::string app, json software_version) {
        app_ = std::move(app);
        software_version_ = std::move(software_version);
    }

  private:
    std::optional<json> scripted_reply(const std::string& method) const {
        if (method == "printer.info") {
            return json{{"jsonrpc", "2.0"},
                        {"result",
                         {{"state", "ready"},
                          {"state_message", "Printer is ready"},
                          {"hostname", hostname_},
                          {"app", app_},
                          {"software_version", software_version_}}}};
        }
        if (method == "machine.system_info") {
            json system_info = {
                {"cpu_info", {{"cpu_count", 4}, {"processor", "aarch64"}}},
                {"distribution", {{"name", "Ubuntu 20.04.6 LTS"}, {"id", "ubuntu"}}}};
            if (!machine_name_.empty()) {
                system_info["machine_name"] = machine_name_;
            }
            if (!os_codename_.empty()) {
                system_info["distribution"]["codename"] = os_codename_;
            }
            return json{{"jsonrpc", "2.0"}, {"result", {{"system_info", system_info}}}};
        }
        return std::nullopt;
    }

    std::string hostname_;
    std::string machine_name_;
    std::string os_codename_;
    std::string app_ = "Klipper";
    json software_version_ = "v0.12.0-qidi";
};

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

/// The identity string detection is scored against, lowercased for comparison.
std::string discovered_identity(IdentityDiscoveryClient& client) {
    std::string identity = client.hardware().hostname();
    std::transform(identity.begin(), identity.end(), identity.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return identity;
}

} // namespace

TEST_CASE("Discovery carries the machine.system_info model string into identification",
          "[discovery][detector][qidi][q2]") {
    LVGLTestFixture fixture;

    helix::testing::ShutdownFirst<IdentityDiscoveryClient> client("linaro-alip", "QIDI@Q2");
    client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);
    client.discover_printer_real();

    const std::string identity = discovered_identity(client);
    INFO("identity string detection runs on: '" << identity << "'");

    // The vendor and the model are separate signals in the database - "qidi"
    // narrows to the range, "q2" picks the machine - so both have to survive.
    CHECK(identity.find("qidi") != std::string::npos);
    CHECK(identity.find("q2") != std::string::npos);
}

TEST_CASE("Discovery keeps the printer.info hostname when no model string is reported",
          "[discovery][detector]") {
    // Most printers report no machine_name at all. Nothing may be invented for
    // them: the hostname stays exactly what printer.info said.
    LVGLTestFixture fixture;

    helix::testing::ShutdownFirst<IdentityDiscoveryClient> client("voron-trident-300",
                                                                  /*machine_name=*/"");
    client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);
    client.discover_printer_real();

    CHECK(client.hardware().hostname() == "voron-trident-300");
}

TEST_CASE("Discovery carries the distribution codename into detection's hardware",
          "[discovery][detector][creator5][1881]") {
    // Z-Mod writes the stock firmware's model there, the one signal that
    // separates a Creator 5 from a Creator 5 Pro (#1881).
    LVGLTestFixture fixture;

    helix::testing::ShutdownFirst<IdentityDiscoveryClient> client("flashforge",
                                                                  /*machine_name=*/"");
    client.set_os_codename("Creator5 2.0.0");
    client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);
    client.discover_printer_real();

    CHECK(client.hardware().os_codename() == "Creator5 2.0.0");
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

TEST_CASE("Discovery reads the firmware and its version from printer.info",
          "[discovery][printer_discovery][versions]") {
    LVGLTestFixture fixture;

    helix::testing::ShutdownFirst<IdentityDiscoveryClient> client("voron-trident-300",
                                                                  /*machine_name=*/"");
    client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);
    client.set_firmware("Kalico", "v2026.07.00-0-g30c65e09");
    client.discover_printer_real();

    CHECK(client.hardware().software_version() == "v2026.07.00-0-g30c65e09");
    CHECK(client.hardware().is_kalico());
    CHECK(std::string(client.hardware().firmware_name()) == "Kalico");

    SECTION("a later discovery of a Klipper printer drops the Kalico marker") {
        client.set_firmware("Klipper", "v0.13.0-100-gabcdef12");
        client.discover_printer_real();

        CHECK(client.hardware().software_version() == "v0.13.0-100-gabcdef12");
        CHECK_FALSE(client.hardware().is_kalico());
        CHECK(std::string(client.hardware().firmware_name()) == "Klipper");
    }

    SECTION("a version that is not a string reads as unknown") {
        client.set_firmware("Klipper", 42);
        client.discover_printer_real();

        CHECK(client.hardware().software_version() == "unknown");
        CHECK_FALSE(client.hardware().is_kalico());
    }
}

TEST_CASE("Discovery records whether the config loads [respond], and forgets it on clear",
          "[discovery][first_layer_coach]") {
    LVGLTestFixture fixture;

    // The mock printer loads [respond], as Mainsail's and Fluidd's configs do.
    helix::testing::ShutdownFirst<IdentityDiscoveryClient> client("voron-trident-300",
                                                                  /*machine_name=*/"");
    client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);
    client.discover_printer_real();
    REQUIRE(client.hardware().has_respond());
    CHECK(*client.hardware().has_respond());

    helix::PrinterDiscovery hw;
    hw.parse_respond(json{{"printer", json::object()}});
    REQUIRE(hw.has_respond());
    CHECK_FALSE(*hw.has_respond());
    hw.parse_respond(json{{"respond", json::object()}});
    CHECK(*hw.has_respond());
    hw.clear();
    CHECK_FALSE(hw.has_respond());
}
