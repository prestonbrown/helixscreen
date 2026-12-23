// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "core/update_queue.h"
#include "led/led_controller.h"
#include "light_button_config.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::led;

TEST_CASE("WledBackend: with no API, every command reports an error", "[led][wled]") {
    WledBackend backend;
    using Send = void (*)(WledBackend&, NativeBackend::ErrorCallback);
    const std::pair<const char*, Send> commands[] = {
        {"on", [](WledBackend& w, auto err) { w.set_on("s", nullptr, err); }},
        {"off", [](WledBackend& w, auto err) { w.set_off("s", nullptr, err); }},
        {"brightness", [](WledBackend& w, auto err) { w.set_brightness("s", 50, nullptr, err); }},
        {"preset", [](WledBackend& w, auto err) { w.set_preset("s", 1, nullptr, err); }},
        {"toggle", [](WledBackend& w, auto err) { w.toggle("s", nullptr, err); }},
    };
    for (const auto& [name, send] : commands) {
        INFO(name);
        std::string error;
        send(backend, [&](const std::string& err) { error = err; });
        CHECK(error.find("no API") != std::string::npos);
        // With no callback either, nothing is left to report to.
        REQUIRE_NOTHROW(send(backend, nullptr));
    }
}

TEST_CASE("WledBackend: poll_status with no API calls on_complete", "[led][wled]") {
    WledBackend backend;
    bool completed = false;
    backend.poll_status([&]() { completed = true; });
    REQUIRE(completed);
}

// poll_status / discovery against the mock's real-shaped envelope (#1241)

/// LED tests that drive the controller leak a deferred connection-state
/// notification into the UpdateQueue; drain it here rather than in whichever
/// test runs next (same pattern as LedDiscoveryFixture).
struct WledMockFixture : public HelixTestFixture {
    MoonrakerClientMock mock_client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> mock_api;

    WledMockFixture() {
        state.init_subjects(false);
        state.set_klippy_state_sync(helix::KlippyState::READY);
        mock_api = std::make_unique<MoonrakerAPIMock>(mock_client, state);
    }

    ~WledMockFixture() override {
        helix::led::LedController::instance().set_on_wled_settled(nullptr);
        helix::led::LedController::instance().deinit();
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};

TEST_CASE_METHOD(WledMockFixture, "WledBackend: poll_status keys state by strip name, not wrapper",
                 "[led][wled][1241]") {
    WledBackend backend;
    backend.set_api(mock_api.get());

    // Mock defaults: printer_led on / brightness 200 / preset 2,
    //                enclosure_led off / brightness 128 / preset -1.
    bool completed = false;
    backend.poll_status([&]() { completed = true; });
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(completed);

    auto printer = backend.get_strip_state("printer_led");
    REQUIRE(printer.is_on);
    REQUIRE(printer.brightness == 200);
    REQUIRE(printer.active_preset == 2);

    auto enclosure = backend.get_strip_state("enclosure_led");
    REQUIRE(!enclosure.is_on);
    REQUIRE(enclosure.brightness == 128);
    REQUIRE(enclosure.active_preset == -1);

    // Nothing may land under the literal key "strips"; a real strip id would
    // then default to off/255/-1.
    auto bogus = backend.get_strip_state("strips");
    REQUIRE(!bogus.is_on);
    REQUIRE(bogus.brightness == 255);
    REQUIRE(bogus.active_preset == -1);
}

TEST_CASE_METHOD(
    WledMockFixture,
    "LedController: WLED discovery adds the real strip ids and makes them controllable",
    "[led][wled][discovery][1241]") {
    auto& ctrl = helix::led::LedController::instance();
    ctrl.deinit();
    ctrl.init(mock_api.get(), &mock_client);
    REQUIRE(ctrl.all_devices().empty());
    REQUIRE(lv_subject_get_int(ctrl.get_led_controllable_subject()) == 0);

    ctrl.discover_wled_strips();
    helix::ui::UpdateQueue::instance().drain_until_empty();

    std::vector<std::string> ids;
    for (const auto& s : ctrl.wled().strips()) {
        ids.push_back(s.id);
    }
    std::sort(ids.begin(), ids.end());
    CHECK(ids == std::vector<std::string>{"enclosure_led", "printer_led"});
    CHECK(lv_subject_get_int(ctrl.get_led_controllable_subject()) == 1);
}

TEST_CASE_METHOD(WledMockFixture,
                 "LedController: LED on at Start lights a WLED-only printer once, when its "
                 "strips arrive",
                 "[led][wled][startup]") {
    auto& ctrl = helix::led::LedController::instance();
    ctrl.deinit();
    ctrl.init(mock_api.get(), &mock_client);
    ctrl.set_led_on_at_start(true);
    ctrl.set_on_wled_settled(helix::settle_light_buttons); // as Application wires it

    // Discovery completes before WLED answers: nothing to light yet.
    helix::settle_light_buttons();
    REQUIRE(ctrl.chamber_light().empty());

    ctrl.discover_wled_strips();
    helix::ui::UpdateQueue::instance().drain_until_empty();
    const std::string light = ctrl.chamber_light();
    REQUIRE_FALSE(light.empty());
    CHECK(ctrl.device_state(light).power == helix::led::PowerState::On);

    // The user switches it off; a later discovery (a Klipper restart) leaves it off.
    ctrl.set_power({light}, false);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(ctrl.device_state(light).power == helix::led::PowerState::Off);
    ctrl.discover_wled_strips();
    helix::ui::UpdateQueue::instance().drain_until_empty();
    helix::settle_light_buttons();
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(ctrl.device_state(light).power == helix::led::PowerState::Off);
}
