// SPDX-License-Identifier: GPL-3.0-or-later

// The skew ring run: print, cool, measure, result, saving and removing the skew, and what
// survives a restart.

#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/mock_client_subclass.h"
#include "../test_helpers/modal_answer.h"
#include "ams_backend_mock.h"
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
#include <tuple>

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

template <class Base> struct SkewFixtureOn : Base {
    SkewFixtureOn() : client(MoonrakerClientMock::PrinterType::VORON_24) {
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
    ~SkewFixtureOn() override {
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
        REQUIRE(this->wait_until(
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
    /// A full spot, and on to the one after it unless a contradiction already moved on.
    void spot(double mm) {
        twice(mm);
        if (runner->buttons().primary.act == SkewRingAct::Next) {
            runner->next();
        }
    }
    void fill(const std::array<double, 8>& mm) {
        for (const double v : mm) {
            spot(v);
        }
    }
    [[nodiscard]] bool offers_save() const {
        return runner->buttons().primary.act == SkewRingAct::SaveSkew;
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

using SkewFixture = SkewFixtureOn<LVGLTestFixture>;
/// With the app's components, so a dialog can be read and answered.
using SkewDialogFixture = SkewFixtureOn<XMLTestFixture>;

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

    CHECK(text("skew_ring_title") == "Did the ring come out flat and in one piece?");
    CHECK(runner->buttons().primary.label == "Yes");
    CHECK(runner->buttons().skip.label == "Print it again");
    runner->skip_cooling();
    CHECK(runner->stage() == SkewRingStage::Cooling);
    runner->ring_good();
    CHECK(text("skew_ring_title") == "Let the ring cool");

    CHECK(runner->buttons().primary.label == "Skip");
    bed_temp(39);
    CHECK(runner->buttons().primary.label == "Measure");
    CHECK(runner->stage() == SkewRingStage::Cooling);
    runner->skip_cooling();
    CHECK(runner->stage() == SkewRingStage::Measuring);
}

TEST_CASE_METHOD(SkewFixture, "skew ring: prints from the lanes of a filament system",
                 "[calibration][skew_ring]") {
    CHECK(runner->lanes().empty());
    CHECK_FALSE(runner->lane());

    // PLA, silk PLA, ASA and an empty lane; the loaded one is the silk PLA, fed by tool 6.
    auto mock = std::make_unique<AmsBackendMock>(4);
    auto* mmu = mock.get();
    REQUIRE(mmu->start().success());
    AmsState::instance().set_backend(std::move(mock));
    for (const auto& [slot, material, nozzle, bed] :
         {std::tuple{0, "PLA", 211, 61}, {1, "Silk PLA", 226, 57}, {2, "ASA", 250, 100}}) {
        SlotInfo info = mmu->get_slot_info(slot);
        info.material = material;
        info.nozzle_temp_min = info.nozzle_temp_max = info.nozzle_temp_recommended = nozzle;
        info.bed_temp = bed;
        REQUIRE(helix::test::apply_edit(*mmu, slot, info).success());
    }
    mmu->force_slot_status(3, SlotStatus::EMPTY);
    REQUIRE(mmu->set_tool_mapping(6, 1).success());
    AmsState::instance().sync_from_backend();
    drain();

    const auto slots = [](const std::vector<AvailableSlot>& lanes) {
        std::vector<int> out;
        for (const auto& l : lanes) {
            out.push_back(l.slot_index);
        }
        return out;
    };
    CHECK(slots(runner->lanes()) == std::vector<int>{0, 1, 2});

    runner->select_lane(2);
    CHECK(runner->marks_lanes().empty()); // nothing here bonds to ASA
    runner->select_lane(1);
    CHECK(slots(runner->marks_lanes()) == std::vector<int>{0});
    CHECK_FALSE(runner->marks_lane());
    runner->select_marks_lane(0);
    REQUIRE(runner->marks_lane());

    start_print();
    const std::string& file = api->transfers_mock().path_uploads().front().content;
    const auto ring = file.find("\nT6\n");
    const auto marks = file.find("\nT0\n");
    REQUIRE(ring != std::string::npos);
    REQUIRE(marks != std::string::npos);
    CHECK(ring < marks);
    CHECK(file.find("TARGET=226") != std::string::npos);
    CHECK(file.find("TEMPERATURE_WAIT SENSOR=heater_bed MINIMUM=55") != std::string::npos);

    job("printing", kFile);
    job("complete", kFile);
    REQUIRE(runner->current());
    CHECK(runner->current()->material == "Silk PLA");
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
        // The file's own restore is at its end, which a canceled print never reaches.
        CHECK(client.last_send_script() == "SET_VELOCITY_LIMIT ACCEL=10000.0");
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
    CHECK(number("skew_ring_slot") == 1);
}

TEST_CASE_METHOD(SkewFixture, "skew ring: footer follows the spot", "[calibration][skew_ring]") {
    measure_112();
    CHECK(text("skew_ring_title") == "Measure 1 of 8");
    CHECK(runner->buttons().primary.act == SkewRingAct::EnterReading);
    CHECK(runner->buttons().skip.act == SkewRingAct::None);
    runner->enter(112.0);
    CHECK(text("skew_ring_reading_2") == "Reading 2");
    runner->enter(112.02);
    // Both stay on screen until Next.
    CHECK(text("skew_ring_title") == "Measure 1 of 8");
    CHECK(text("skew_ring_reading_1") == "112.00");
    CHECK(text("skew_ring_reading_2") == "112.02");
    CHECK(number("skew_ring_slots") == 2);
    CHECK(runner->buttons().primary.act == SkewRingAct::Next);
    runner->next();
    CHECK(text("skew_ring_title") == "Measure 2 of 8");
    runner->enter(112.0);
    runner->enter(112.2);
    CHECK(number("skew_ring_slots") == 3);
    CHECK(number("skew_ring_slot") == 2);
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
    fill({112.0, 112.22, 112.0, 112.0, 88.0, 88.18, 88.0, 88.0});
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
    CHECK(offers_save());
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
    runner->next();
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
        CHECK(text("skew_ring_reading_1") == "111.80");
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

TEST_CASE_METHOD(SkewDialogFixture, "skew ring: print it again asks before printing, with advice",
                 "[calibration][skew_ring]") {
    start_print();
    job("printing", kFile);
    job("complete", kFile);
    helix::ui::modal_init_subjects();
    REQUIRE(register_component("modal_dialog"));
    runner->print_again();
    drain();
    CHECK(helix::test::top_modal_text().find(
              "Clean the plate and the nozzle tip first. Clear the bed.") != std::string::npos);
    // Nothing prints and nothing changes until the dialog is answered.
    CHECK(runner->stage() == SkewRingStage::Cooling);
    CHECK(api->job_mock().started_prints().size() == 1);
    helix::test::answer_top_modal("btn_primary");
    CHECK(runner->stage() == SkewRingStage::Preparing);
    CHECK_FALSE(runner->current());
}

TEST_CASE_METHOD(SkewFixture, "skew ring: Save is offered only for an established skew",
                 "[calibration][skew_ring][skew_save]") {
    measure_112();
    SECTION("established") {
        fill(kLeaning);
        CHECK(offers_save());
        CHECK_FALSE(runner->last()->session.uneven());
    }
    SECTION("too small to tell") {
        fill({112.0, 112.0, 112.0, 112.0, 88.0, 88.0, 88.0, 88.0});
        CHECK_FALSE(offers_save());
        runner->save_skew();
        CHECK(runner->stage() == SkewRingStage::Result);
    }
    SECTION("an uneven print") {
        fill({112.0, 112.22, 112.0, 112.0, 88.0, 88.18, 88.0, 88.0});
        REQUIRE(runner->stage() == SkewRingStage::Measuring);
        for (const double mm : {112.0, 112.22, 112.0, 112.0}) {
            spot(mm);
        }
        REQUIRE(runner->stage() == SkewRingStage::Result);
        REQUIRE(runner->last()->session.uneven());
        CHECK_FALSE(offers_save());
        CHECK(text("skew_ring_skew_detail") == "Cannot tell from these readings.");
    }
}

TEST_CASE("skew ring: only a small skew within a small error is called none",
          "[calibration][skew_ring]") {
    skew_ring::Result r;
    r.skew = 0.0002;
    r.skew_error = 0.0003;
    CHECK(skew_ring_words(r, false).skew_detail == "No skew found.");
    CHECK(skew_ring_words(r, true).skew_detail == "Cannot tell from these readings.");
    r.skew = 0.0;
    r.skew_error = 0.0006;
    CHECK(skew_ring_words(r, false).skew_detail ==
          "±0.06 mm. Too small to tell from the measuring error.");
    r.skew = 0.0005;
    r.skew_error = 0.0003;
    CHECK(skew_ring_words(r, false).skew_detail ==
          "±0.03 mm. Too small to tell from the measuring error.");
}

TEST_CASE("skew ring: a large skew is told to square the gantry", "[calibration][skew_ring]") {
    skew_ring::Result r;
    r.skew = -0.0051;
    r.skew_error = 0.0002;
    CHECK(skew_ring_words(r, false).note ==
          "This is a lot of skew. Square the gantry first, then measure again.");
    r.skew = 0.0049;
    CHECK(skew_ring_words(r, false).note.empty());
}

namespace {

const std::string kStartEnd = "[gcode_macro START_PRINT]\n"
                              "gcode:\n"
                              "  G28\n"
                              "  M109 S200\n"
                              "  G1 X200 E15 F1500\n"
                              "\n"
                              "[gcode_macro END_PRINT]\n"
                              "gcode:\n"
                              "  M84\n";
const std::string kCancel = "\n[gcode_macro CANCEL_PRINT]\ngcode:\n  END_PRINT\n";

/// The saving pages, over a printer whose config the mock serves and writes.
struct SaveFixture : SkewFixture {
    SaveFixture() {
        get_printer_state().set_klippy_state_sync(KlippyState::READY);
        client.set_simulation_speedup(1000.0);
        config(kStartEnd + kCancel);
        runner->saver().applier().set_restart_timeout_ms(3000);
        runner->saver().applier().editor().set_restart_poll_interval(std::chrono::milliseconds(1));
    }

    void config(const std::string& macros) {
        api->set_config_files(
            {{"printer.cfg", "[include gcode_macro.cfg]\n"}, {"gcode_macro.cfg", macros}});
    }
    SkewSavePage page() {
        return runner->saver().page();
    }
    void wait_page(SkewSavePage wanted) {
        CHECK(wait_until(
            [this, wanted]() {
                drain();
                return page() == wanted;
            },
            10000));
    }
    std::string body() {
        return text("skew_ring_save_body");
    }
    void open_preview() {
        measure_112();
        fill(kLeaning);
        runner->save_skew();
        wait_page(SkewSavePage::Preview);
    }
    [[nodiscard]] size_t writes() {
        return api->transfers_mock().config_uploads().size();
    }
    void wait_saved_line(bool there) {
        CHECK(wait_until(
            [this, there]() {
                drain();
                return number("skew_ring_has_saved") == (there ? 1 : 0);
            },
            10000));
    }
};

} // namespace

TEST_CASE_METHOD(SaveFixture, "skew save page lists every line and writes none of them",
                 "[calibration][skew_save]") {
    open_preview();
    CHECK(runner->stage() == SkewRingStage::Save);
    CHECK(body() == "Klipper restarts once.\n\n"
                    "The corners do not fit. Correction needs more X travel:\n"
                    "    0.70 mm below the X minimum\n"
                    "A print that reaches such a corner stops with an error.\n\n"
                    "START_PRINT, add after the line \"M109 S200\":\n"
                    "    SKEW_PROFILE LOAD=helixscreen  # HelixScreen skew correction\n\n"
                    "END_PRINT, add at the start:\n"
                    "    SET_SKEW CLEAR=1  # HelixScreen skew correction\n\n"
                    "Add to printer.cfg:\n"
                    "    #HelixScreen skew correction: begin\n"
                    "    [skew_correction]\n"
                    "    [skew_correction helixscreen]\n"
                    "    xy_skew: 0.002000\n"
                    "    xz_skew: 0.000000\n"
                    "    yz_skew: 0.000000\n"
                    "    #HelixScreen skew correction: end");
    CHECK(runner->buttons().back.label == "Cancel");
    CHECK(runner->buttons().primary.label == "Save and restart");
    CHECK(writes() == 0);

    runner->close_save();
    drain();
    CHECK(runner->stage() == SkewRingStage::Result);
    CHECK(writes() == 0);
}

TEST_CASE_METHOD(SaveFixture, "skew save writes on confirm, shows it on setup and removes it",
                 "[calibration][skew_save]") {
    open_preview();
    runner->saver().confirm();
    wait_page(SkewSavePage::Finished);
    CHECK(text("skew_ring_title") == "Saved");
    CHECK(api->get_uploaded_config("printer.cfg")->find("xy_skew: 0.002000") != std::string::npos);
    wait_saved_line(true);
    runner->close_save();
    CHECK(runner->stage() == SkewRingStage::Result);
    CHECK_FALSE(offers_save());
    CHECK(number("skew_ring_result_saved") == 1);

    runner->prepare_setup();
    wait_saved_line(true);
    CHECK(text("skew_ring_saved_text") == "Saved skew: 0.20 mm per 100 mm");

    runner->remove_skew();
    wait_page(SkewSavePage::Preview);
    CHECK(body().find("START_PRINT, remove:") != std::string::npos);
    CHECK(body().find("Remove from printer.cfg:") != std::string::npos);
    CHECK(runner->buttons().primary.label == "Remove and restart");
    const size_t before = writes();
    runner->saver().confirm();
    wait_page(SkewSavePage::Finished);
    CHECK(writes() > before);
    CHECK(text("skew_ring_title") == "Removed");
    CHECK(*api->get_uploaded_config("gcode_macro.cfg") == kStartEnd + kCancel);
    wait_saved_line(false);
}

TEST_CASE_METHOD(SaveFixture, "skew save refuses while a print runs", "[calibration][skew_save]") {
    open_preview();
    job("printing", "cube.gcode");
    runner->saver().confirm();
    drain();
    CHECK(page() == SkewSavePage::Finished);
    CHECK(body() == "A print is running. Try again when it ends.");
    CHECK(writes() == 0);
}

TEST_CASE_METHOD(SaveFixture, "a skew is saved only where a line written here loads it",
                 "[calibration][skew_save]") {
    // A profile nothing loads corrects nothing.
    config(kStartEnd + kCancel + "[skew_correction helixscreen]\nxy_skew: 0.001\n");
    runner->prepare_setup();
    drain();
    CHECK(number("skew_ring_has_saved") == 0);
    config(kStartEnd + "  SKEW_PROFILE LOAD=helixscreen  # HelixScreen skew correction\n" +
           kCancel + "[skew_correction helixscreen]\nxy_skew: -0.0015\n");
    runner->prepare_setup();
    wait_saved_line(true);
    CHECK(text("skew_ring_saved_text") == "Saved skew: 0.15 mm per 100 mm");
}

TEST_CASE_METHOD(SaveFixture, "a refused skew save says why on its page",
                 "[calibration][skew_save]") {
    SECTION("no cancel macro: the lines to add by hand") {
        config(kStartEnd);
    }
    SECTION("a filament system not known to cope") {
        AmsState::instance().add_backend(std::make_unique<AmsBackendMock>(4));
    }
    measure_112();
    fill(kLeaning);
    runner->save_skew();
    wait_page(SkewSavePage::Refused);
    CHECK(runner->buttons().primary.label == "Done");
    CHECK(writes() == 0);
    if (AmsState::instance().get_backend()) {
        CHECK(body() == "The filament system is not known to cope with skew correction, so "
                        "nothing was saved.\n\nMeasured skew: 0.20 mm per 100 mm");
    } else {
        CHECK(body() == "No cancel macro was found. Add these lines yourself.\n\n"
                        "Add to printer.cfg:\n"
                        "    [skew_correction]\n"
                        "    \n"
                        "    [skew_correction helixscreen]\n"
                        "    xy_skew: 0.002000\n"
                        "    xz_skew: 0.000000\n"
                        "    yz_skew: 0.000000\n\n"
                        "START_PRINT, add before it starts printing:\n"
                        "    SKEW_PROFILE LOAD=helixscreen\n\n"
                        "END_PRINT, add as its first line:\n"
                        "    SET_SKEW CLEAR=1\n\n"
                        "CANCEL_PRINT, add as its first line:\n"
                        "    SET_SKEW CLEAR=1");
    }
    AmsState::instance().clear_backends();
}

TEST_CASE("each refusal of a skew save has its own sentence", "[calibration][skew_save]") {
    using skew_save::Refusal;
    const auto words = [](Refusal refusal, bool removing = false) {
        skew_save::Outcome outcome;
        outcome.refusal = refusal;
        outcome.detail = "X";
        return skew_save_refusal_text(outcome, 0.002, removing);
    };
    CHECK(words(Refusal::ImplausibleSkew) ==
          "This skew is too large to be real. Measure the ring again.");
    CHECK(words(Refusal::UnsavedResults) ==
          "Calibration results are waiting to be saved, and a restart would drop them. Run "
          "SAVE_CONFIG, then try again.");
    CHECK(words(Refusal::NoConfig) ==
          "printer.cfg could not be read. Check the config folder, then try again.");
    CHECK(words(Refusal::NoStartMacro) == "No start macro was found. Add these lines yourself.");
    CHECK(words(Refusal::NoEndMacro) == "No end macro was found. Add these lines yourself.");
    CHECK(words(Refusal::NoCancelMacro) == "No cancel macro was found. Add these lines yourself.");
    CHECK(words(Refusal::NotEditable) ==
          "X cannot be changed from here. Set it by hand, then try again.");
    CHECK(words(Refusal::NotEditable, true) ==
          "X cannot be changed from here. Remove the lines marked HelixScreen yourself.");
    CHECK(words(Refusal::Conflict) ==
          "A macro already sets a skew of its own. Remove that line, then try again.\n\nX");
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
