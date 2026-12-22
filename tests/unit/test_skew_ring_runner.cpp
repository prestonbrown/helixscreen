// SPDX-License-Identifier: GPL-3.0-or-later

// The skew ring run: print, cool, measure, result, and what survives a restart.

#include "../lvgl_test_fixture.h"
#include "../test_helpers/mock_client_subclass.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "skew_ring_runner.h"

#include <array>
#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::ui;
using Catch::Approx;
using json = nlohmann::json;

namespace {

/// Keeps the stored document and answers reads when the test says so.
class SkewApi : public MoonrakerAPIMock {
  public:
    using MoonrakerAPIMock::MoonrakerAPIMock;
    void database_get_item(const std::string&, const std::string&,
                           helix::SharedCallback<void(const json&)> on_success,
                           ErrorCallback) override {
        pending = std::move(on_success);
        if (!hold) {
            answer();
        }
    }
    void database_post_item(const std::string& ns, const std::string& key, const json& value,
                            helix::SharedCallback<void()> on_success, ErrorCallback) override {
        if (ns == "helix-screen" && key == "skew_ring") {
            stored = value;
        }
        if (on_success) {
            on_success();
        }
    }
    void answer() {
        if (pending && !stored.is_null()) {
            pending(stored);
        }
    }
    json stored;
    bool hold = false;
    helix::SharedCallback<void(const json&)> pending;
};

/// The eight spots of a ring whose back leans right: the 45 degree diameters read long and
/// the 135 degree ones short, outside and inside alike.
constexpr std::array<double, 8> kLeaning = {112.0, 112.1, 112.0, 111.9, 88.0, 88.1, 88.0, 87.9};

struct SkewFixture : LVGLTestFixture {
    SkewFixture() : client(MoonrakerClientMock::PrinterType::VORON_24) {
        state.init_subjects(false);
        state.temperature_state().init_extruders({"extruder"});
        state.set_klippy_state_sync(KlippyState::READY);
        state.set_printer_connection_state(2, "Connected");
        client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<SkewApi>(client, state);
        previous_api_ = get_moonraker_api();
        set_moonraker_api(api.get());
        AmsState::instance().init_subjects(true);
        AmsState::instance().clear_backends();
        bed_size(350);
        make_runner();
    }
    ~SkewFixture() override {
        runner.reset();
        set_moonraker_api(previous_api_);
        drain();
        client.disconnect();
        api.reset();
    }

    static void drain() {
        UpdateQueue::instance().drain_until_empty();
    }
    void make_runner() {
        runner = std::make_unique<SkewRingRunner>(state);
        runner->init_subjects();
        runner->set_on_printed([this]() { ++printed; });
    }
    void status(const json& s) {
        state.update_from_status(s);
        drain();
    }
    void bed_size(int mm) {
        status({{"toolhead",
                 {{"homed_axes", "xyz"},
                  {"axis_minimum", {0, 0, 0, 0}},
                  {"axis_maximum", {mm, mm, 300, 0}}}}});
    }
    void job(const std::string& print_state, const std::string& file) {
        status({{"print_stats", {{"state", print_state}, {"filename", file}}}});
    }
    void bed_temp(double c) {
        status({{"heater_bed", {{"temperature", c}, {"target", 0}}}});
    }
    void start_print() {
        runner->begin_print();
        REQUIRE(runner->stage() == SkewRingStage::Preparing);
        REQUIRE(wait_until(
            [this]() {
                drain();
                return !api->job_mock().started_prints().empty() ||
                       runner->stage() == SkewRingStage::Failed;
            },
            10000));
    }
    /// From setup to the first measuring page of a 112 mm ring.
    void measure_112() {
        runner->new_ring();
        REQUIRE(runner->stage() == SkewRingStage::Measuring);
        runner->choose_ring(112);
        REQUIRE(runner->current());
    }
    void twice(double mm) {
        runner->enter(mm);
        runner->enter(mm);
    }
    void fill(const std::array<double, 8>& mm) {
        for (const double v : mm) {
            twice(v);
        }
    }
    [[nodiscard]] std::string text(const char* subject) const {
        lv_subject_t* s = lv_xml_get_subject(nullptr, subject);
        REQUIRE(s);
        return lv_subject_get_string(s);
    }
    [[nodiscard]] int number(const char* subject) const {
        lv_subject_t* s = lv_xml_get_subject(nullptr, subject);
        REQUIRE(s);
        return lv_subject_get_int(s);
    }

    helix::testing::ShutdownFirst<helix::testing::MockClientSubclass> client;
    PrinterState state;
    std::unique_ptr<SkewApi> api;
    std::unique_ptr<SkewRingRunner> runner;
    int printed = 0;

  private:
    IMoonrakerAPI* previous_api_ = nullptr;
};

const std::string kFile = "helix_skew_ring.gcode";

} // namespace

TEST_CASE_METHOD(SkewFixture, "skew ring: which rings the bed takes", "[calibration][skew_ring]") {
    CHECK(runner->rings_that_fit() == std::vector<int>{112, 92});
    bed_size(120);
    CHECK(runner->rings_that_fit() == std::vector<int>{92});
    bed_size(100);
    CHECK(runner->rings_that_fit().empty());
    CHECK(runner->can_print() == SkewRingRefusal::NoRing);
}

TEST_CASE_METHOD(SkewFixture, "skew ring: refuses a print it cannot make",
                 "[calibration][skew_ring]") {
    REQUIRE(runner->can_print() == SkewRingRefusal::Ok);
    SECTION("a job holds the printer") {
        job("printing", "cube.gcode");
        CHECK(runner->can_print() == SkewRingRefusal::JobHoldsMachine);
    }
    SECTION("no toolpath for the nozzle") {
        status({{"extruder", {{"nozzle_diameter", 0.8}}}});
        CHECK(runner->can_print() == SkewRingRefusal::NoToolpath);
    }
    SECTION("filament that is not 1.75 mm") {
        PrinterDiscovery hw;
        hw.parse_extruder_dimensions({{"extruder", {{"filament_diameter", 2.85}}}});
        state.set_hardware(hw);
        drain();
        bed_size(350);
        CHECK(runner->can_print() == SkewRingRefusal::Filament);
    }
    SECTION("klipper is not ready") {
        state.set_klippy_state_sync(KlippyState::SHUTDOWN);
        CHECK(runner->can_print() == SkewRingRefusal::NotReady);
    }
}

TEST_CASE_METHOD(SkewFixture, "skew ring: print, cool, measure", "[calibration][skew_ring]") {
    // A print that finished earlier still reads "complete" until ours starts.
    job("complete", kFile);
    start_print();
    const auto& uploads = api->transfers_mock().path_uploads();
    REQUIRE(uploads.size() == 1);
    CHECK(uploads[0].dest_path == kFile);
    // The whole ring, not just its start and end blocks.
    CHECK(uploads[0].content.size() > 500000);
    CHECK(api->job_mock().started_prints() == std::vector<std::string>{kFile});
    job("complete", kFile);
    CHECK(runner->stage() == SkewRingStage::Preparing);

    job("printing", kFile);
    CHECK(runner->stage() == SkewRingStage::Printing);
    CHECK(printed == 0);
    bed_temp(60);
    job("complete", kFile);
    CHECK(runner->stage() == SkewRingStage::Cooling);
    CHECK(printed == 1);
    REQUIRE(runner->current());
    CHECK(runner->current()->session.ring_mm() == 112);
    CHECK(api->files_mock().deleted_files() == std::vector<std::string>{"gcodes/" + kFile});

    CHECK(runner->buttons().primary.label == "Skip");
    CHECK(number("skew_ring_cool") == 0);
    bed_temp(39);
    CHECK(runner->buttons().primary.label == "Measure");
    CHECK(number("skew_ring_cool") == 1);
    CHECK(runner->stage() == SkewRingStage::Cooling);
    runner->skip_cooling();
    CHECK(runner->stage() == SkewRingStage::Measuring);
}

TEST_CASE_METHOD(SkewFixture, "skew ring: a canceled or refused print says why",
                 "[calibration][skew_ring]") {
    SECTION("canceled returns to setup") {
        start_print();
        job("printing", kFile);
        job("cancelled", kFile);
        CHECK(runner->stage() == SkewRingStage::Setup);
        CHECK(text("skew_ring_error") == "The ring print was canceled.");
        CHECK_FALSE(runner->current());
    }
    SECTION("failed returns to setup") {
        start_print();
        job("printing", kFile);
        job("error", kFile);
        CHECK(runner->stage() == SkewRingStage::Setup);
        CHECK(text("skew_ring_error") == "The ring print failed.");
    }
    SECTION("an upload the printer refuses starts nothing") {
        api->transfers_mock().mock_fail_path_uploads();
        start_print();
        CHECK(runner->stage() == SkewRingStage::Failed);
        CHECK(api->job_mock().started_prints().empty());
        CHECK_FALSE(text("skew_ring_error").empty());
    }
}

TEST_CASE_METHOD(SkewFixture, "skew ring: a ring in hand asks which only when both fit",
                 "[calibration][skew_ring]") {
    SECTION("both fit") {
        runner->new_ring();
        CHECK(number("skew_ring_choosing") == 1);
        CHECK_FALSE(runner->current());
        runner->choose_ring(92);
        REQUIRE(runner->current());
        CHECK(runner->current()->session.ring_mm() == 92);
        CHECK(number("skew_ring_choosing") == 0);
        CHECK(text("skew_ring_nominal") == "About 92 mm");
    }
    SECTION("one fits") {
        bed_size(120);
        runner->new_ring();
        CHECK(number("skew_ring_choosing") == 0);
        REQUIRE(runner->current());
        CHECK(runner->current()->session.ring_mm() == 92);
    }
}

TEST_CASE_METHOD(SkewFixture, "skew ring: a refused reading says why and is not kept",
                 "[calibration][skew_ring]") {
    measure_112();
    const auto refused = [this](double mm, const std::string& words) {
        runner->enter(mm);
        CHECK(text("skew_ring_message") == words);
        CHECK(runner->current()->session.readings().empty());
    };
    refused(4.41, "That looks like inches. Set the caliper to mm.");
    refused(88.0, "That is an inside size. Use the outside jaws.");
    refused(92.0, "That fits the 92 mm ring. Check which ring you have.");
    refused(140.0, "Not close to 112 mm. Check it and zero the caliper.");
    runner->enter(112.0);
    CHECK(text("skew_ring_message").empty());
    CHECK(text("skew_ring_why") == "Take a second reading.");
}

TEST_CASE_METHOD(SkewFixture, "skew ring: footer follows the spot", "[calibration][skew_ring]") {
    measure_112();
    CHECK(text("skew_ring_title") == "Measure 1 of 8");
    CHECK(runner->buttons().primary.act == SkewRingAct::EnterReading);
    CHECK(runner->buttons().skip.act == SkewRingAct::None);
    twice(112.0);
    CHECK(text("skew_ring_title") == "Measure 2 of 8");
    runner->back();
    CHECK(runner->buttons().primary.act == SkewRingAct::Next);
    CHECK(runner->buttons().skip.act == SkewRingAct::Clear);
    runner->clear();
    CHECK(runner->buttons().primary.act == SkewRingAct::EnterReading);
    runner->back();
    CHECK(runner->stage() == SkewRingStage::Setup);
}

TEST_CASE_METHOD(SkewFixture, "skew ring: a contradiction is said once",
                 "[calibration][skew_ring]") {
    measure_112();
    fill({112.0, 112.4, 112.0, 112.0, 88.0, 88.0, 88.0, 88.0});
    CHECK(runner->stage() == SkewRingStage::Measuring);
    CHECK(text("skew_ring_message") ==
          "The readings contradict each other. Measure the four outside spots again.");
    CHECK(text("skew_ring_why") == "Measuring again. Before: 112.00   112.00");
    runner->enter(112.0);
    CHECK(text("skew_ring_message").empty());
}

TEST_CASE_METHOD(SkewFixture, "skew ring: the eighth spot gives the result",
                 "[calibration][skew_ring]") {
    measure_112();
    fill(kLeaning);
    CHECK(runner->stage() == SkewRingStage::Result);
    CHECK_FALSE(runner->current());
    REQUIRE(runner->last());
    CHECK(text("skew_ring_skew_detail") == "The back leans to the right.");
    CHECK(text("skew_ring_size") == "100.00%");
    CHECK(number("skew_ring_can_save") == 0);
    CHECK(number("skew_ring_has_walls") == 0);
    CHECK(api->stored["last"]["session"].is_object());
    CHECK(api->stored["current"].is_null());

    runner->measure_again();
    CHECK(runner->stage() == SkewRingStage::Measuring);
    REQUIRE(runner->current());
    CHECK(runner->current()->session.readings().empty());
    CHECK(runner->last());
}

TEST_CASE_METHOD(SkewFixture, "skew ring: a restart loses nothing", "[calibration][skew_ring]") {
    measure_112();
    twice(111.9);
    runner->enter(111.8);
    make_runner();
    REQUIRE_FALSE(runner->current());
    SECTION("the readings come back") {
        runner->load(*api);
        drain();
        REQUIRE(runner->current());
        runner->prepare_setup();
        CHECK(number("skew_ring_has_session") == 1);
        runner->continue_measuring();
        CHECK(text("skew_ring_title") == "Measure 2 of 8");
        CHECK(text("skew_ring_readings") == "111.80");
    }
    SECTION("a ring started while the read was out is kept") {
        api->hold = true;
        runner->load(*api);
        runner->new_ring();
        runner->choose_ring(92);
        api->pending(json{{"version", 1}, {"current", nullptr}, {"last", nullptr}});
        drain();
        REQUIRE(runner->current());
        CHECK(runner->current()->session.ring_mm() == 92);
    }
}

TEST_CASE("skew ring: the result in words", "[calibration][skew_ring]") {
    skew_ring::Result r;
    r.skew = -0.0015;
    r.skew_error = 0.0002;
    r.scale_x = 0.996;
    r.scale_y = 0.996;
    r.wall_offset_mm = 0.04;
    SECTION("an established skew") {
        const SkewRingWords w = skew_ring_words(r, false);
        CHECK(w.skew == "0.15 mm per 100 mm");
        CHECK(w.skew_detail == "The back leans to the left.");
        CHECK(w.size == "99.60%");
        CHECK(w.size_detail == "OrcaSlicer filament shrinkage: 99.60%");
        CHECK(w.walls.empty());
        CHECK(w.note.empty());
    }
    SECTION("a skew inside the measuring error") {
        r.skew_error = 0.001;
        CHECK(skew_ring_words(r, false).skew_detail ==
              "±0.10 mm. Too small to tell from the measuring error.");
    }
    SECTION("a wall offset worth saying, and an uneven print") {
        r.wall_offset_mm = -0.12;
        const SkewRingWords w = skew_ring_words(r, true);
        CHECK(w.walls == "0.12 mm");
        CHECK(w.walls_detail == "Outsides print small, insides large.");
        CHECK(w.note == "The print is uneven, so treat these numbers as rough.");
    }
}
