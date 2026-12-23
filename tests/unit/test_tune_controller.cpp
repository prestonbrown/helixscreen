// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/app_globals.h"
#include "../../include/core/update_queue.h"
#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/printer_state.h"
#include "../../include/tune_controller.h"
#include "../lvgl_test_fixture.h"
#include "mock/moonraker_client_mock_impl.h"
#include "printer_temperature_state.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

class TuneFixture : public LVGLTestFixture {
  public:
    TuneFixture() : mock_client(MoonrakerClientMock::PrinterType::VORON_24) {
        state.init_subjects(false);
        state.set_klippy_state_sync(KlippyState::READY);
        mock_client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPI>(mock_client, state);
    }

    ~TuneFixture() override {
        mock_client.stop_temperature_simulation();
        mock_client.disconnect();
        api.reset();
    }

    std::string last_sent() const {
        return mock_client.last_send_script();
    }

    MoonrakerClientMock mock_client;
    PrinterState state;
    std::unique_ptr<MoonrakerAPI> api;
};

} // namespace

TEST_CASE_METHOD(TuneFixture, "set_speed_percent and set_flow_percent send their G-code",
                 "[tune_controller][mock]") {
    const struct {
        bool flow;
        int value;
        const char* sent;
    } rows[] = {
        // A value outside the step range goes as is; S0 is never sent.
        {false, 120, "M220 S120"}, {false, 5, "M220 S5"}, {false, 250, "M220 S250"},
        {false, 0, "M220 S1"},     {true, -3, "M221 S1"},
    };
    for (const auto& row : rows) {
        CAPTURE(row.flow, row.value);
        if (row.flow) {
            helix::tune::set_flow_percent(api.get(), row.value);
        } else {
            helix::tune::set_speed_percent(api.get(), row.value);
        }
        CHECK(last_sent() == row.sent);
    }
}

TEST_CASE("status_speed_flow_text shows override percentages or physical units",
          "[tune_controller][tune_units]") {
    SECTION("percent mode ignores the physical inputs") {
        auto text = helix::tune::status_speed_flow_text(false, 120, 95, 150, 500, 1.75);
        CHECK(text.speed == "120%");
        CHECK(text.flow == "95%");
    }
    SECTION("physical mode shows the measured speed as-is and the volumetric flow") {
        // The measured speed already carries the override; scaling it by
        // speed_pct again would read 216 here.
        auto text = helix::tune::status_speed_flow_text(true, 120, 95, 180, 500, 1.75);
        CHECK(text.speed == "180 mm/s");
        CHECK(text.flow == "12.0 mm\xC2\xB3/s");
        CHECK(helix::tune::status_speed_flow_text(true, 120, 95, 180, 500, 2.85).flow ==
              "31.9 mm\xC2\xB3/s");
    }
    SECTION("physical mode with the toolhead still reads zero") {
        auto text = helix::tune::status_speed_flow_text(true, 100, 100, 0, 0, 1.75);
        CHECK(text.speed == "0 mm/s");
        CHECK(text.flow == "0.0 mm\xC2\xB3/s");
    }
}

TEST_CASE_METHOD(TuneFixture, "set_pressure_advance sends a clamped SET_PRESSURE_ADVANCE",
                 "[tune_controller][pa_tune][mock]") {
    helix::tune::set_pressure_advance(api.get(), "extruder1", 0.0425f);
    REQUIRE(last_sent() == "SET_PRESSURE_ADVANCE EXTRUDER=extruder1 ADVANCE=0.0425");
    helix::tune::set_pressure_advance(api.get(), "extruder", 9.0f);
    REQUIRE(last_sent() == "SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=2.0000");
}
