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
#include "panel_widget_manager.h"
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

/// Reports the acceleration limit a print left behind.
class AccelClient : public helix::testing::MockClientSubclass {
  public:
    using MockClientSubclass::MockClientSubclass;
    using MockClientSubclass::send_jsonrpc;
    RequestId send_jsonrpc(const std::string& method, const json& params,
                           SharedCallback<void(const json&)> on_success,
                           SharedCallback<void(const MoonrakerError&)> on_error,
                           uint32_t timeout_ms, bool silent,
                           std::optional<rpc_error_policy::CallerIntent> intent) override {
        if (live_accel > 0.0 && params.contains("objects") &&
            params["objects"].contains("toolhead")) {
            on_success({{"result", {{"status", {{"toolhead", {{"max_accel", live_accel}}}}}}}});
            return 1;
        }
        if (live_accel > 0.0 && params.contains("script")) {
            const std::string script = params["script"];
            if (script.rfind("SET_VELOCITY_LIMIT ACCEL=", 0) == 0) {
                live_accel = std::stod(script.substr(25));
            }
        }
        return MockClientSubclass::send_jsonrpc(method, params, std::move(on_success),
                                                std::move(on_error), timeout_ms, silent, intent);
    }
    double live_accel = 0.0;
};

/// Keeps the stored document and answers reads when the test says so.
class SkewApi : public MoonrakerAPIMock {
  public:
    using MoonrakerAPIMock::MoonrakerAPIMock;
    void database_get_item(const std::string&, const std::string& key,
                           helix::SharedCallback<void(const json&)> on_success,
                           ErrorCallback) override {
        if (key == "toolpath_prints") {
            on_success(stored_accel);
            return;
        }
        if (hold) {
            pending = std::move(on_success);
            hold = false; // one read is held: the next ones answer
            return;
        }
        on_success(stored);
    }
    void database_post_item(const std::string& ns, const std::string& key, const json& value,
                            helix::SharedCallback<void()> on_success, ErrorCallback) override {
        if (ns == "helix-screen" && key == "skew_ring") {
            stored = value;
        } else if (ns == "helix-screen" && key.rfind("skew_ring.", 0) == 0) {
            stored[key.substr(10)] = value;
        } else if (key == "toolpath_prints") {
            stored_accel = value;
        }
        if (on_success) {
            on_success();
        }
    }
    json stored;
    json stored_accel = json::object();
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
        make_accel();
    }
    ~SkewFixtureOn() override {
        runner.reset();
        PanelWidgetManager::instance().unregister_shared_resource<ToolpathAccelLimit>(accel.get());
        accel.reset();
        set_moonraker_api(previous_api_);
        drain();
        client.disconnect();
        api.reset();
    }

    static void drain() {
        UpdateQueue::instance().drain_until_empty();
    }
    void make_runner() {
        drain(); // what the last runner was still storing
        runner = std::make_unique<SkewRingRunner>(state);
        runner->init_subjects();
        runner->set_on_printed([this]() { ++printed; });
    }
    /// As a start of the app does.
    void make_accel() {
        accel = std::make_unique<ToolpathAccelLimit>(state);
        PanelWidgetManager::instance().register_shared_resource<ToolpathAccelLimit>(accel.get());
        accel->load(*api);
        drain();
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

    helix::testing::ShutdownFirst<AccelClient> client;
    PrinterState state;
    std::unique_ptr<SkewApi> api;
    std::unique_ptr<SkewRingRunner> runner;
    std::unique_ptr<ToolpathAccelLimit> accel;
    int printed = 0;

  private:
    IMoonrakerAPI* previous_api_ = nullptr;
};

using SkewFixture = SkewFixtureOn<LVGLTestFixture>;
/// With the app's components, so a dialog can be read and answered.
using SkewDialogFixture = SkewFixtureOn<XMLTestFixture>;

const std::string kFile = "helix_skew_ring.gcode";

} // namespace

TEST_CASE_METHOD(SkewFixture, "skew ring: refuses a print it cannot make",
                 "[calibration][skew_ring]") {
    REQUIRE(runner->can_print() == ToolpathRefusal::Ok);
    SECTION("a job holds the printer") {
        job("printing", "cube.gcode");
        CHECK(runner->can_print() == ToolpathRefusal::JobHoldsMachine);
    }
    SECTION("filament that is not 1.75 mm") {
        PrinterDiscovery hw;
        hw.parse_extruder_dimensions({{"extruder", {{"filament_diameter", 2.85}}}});
        state.set_hardware(hw);
        drain();
        bed_size(350);
        CHECK(runner->can_print() == ToolpathRefusal::Filament);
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

    runner->skip_cooling();
    CHECK(runner->stage() == SkewRingStage::Cooling);
    runner->ring_good();
    runner->skip_cooling();
    CHECK(runner->stage() == SkewRingStage::Measuring);
}

TEST_CASE_METHOD(SkewFixture, "skew ring: prints from the lanes of a filament system",
                 "[calibration][skew_ring]") {
    CHECK(runner->printer().lanes().empty());
    CHECK_FALSE(runner->printer().lane());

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
    CHECK(slots(runner->printer().lanes()) == std::vector<int>{0, 1, 2});

    runner->select_lane(2);
    CHECK(runner->printer().marks_lanes().empty()); // nothing here bonds to ASA
    runner->select_lane(1);
    CHECK(slots(runner->printer().marks_lanes()) == std::vector<int>{0});
    CHECK_FALSE(runner->printer().marks_lane());
    runner->select_marks_lane(0);
    REQUIRE(runner->printer().marks_lane());
    PrinterDiscovery hw;
    hw.parse_objects(json::array({"extruder", "heater_bed"}));
    state.set_hardware(hw);
    bed_size(350);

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
    SECTION("an upload the printer refuses starts nothing") {
        api->transfers_mock().mock_fail_path_uploads();
        start_print();
        CHECK(runner->stage() == SkewRingStage::Failed);
        CHECK(api->job_mock().started_prints().empty());
        CHECK_FALSE(text("skew_ring_error").empty());
    }
}

TEST_CASE_METHOD(SkewFixture, "a cut-short toolpath print leaves the printer its own acceleration",
                 "[calibration][skew_ring][test_cube]") {
    const std::string cube = "helix_test_cube.gcode";
    job("printing", cube); // from the print history
    client.live_accel = 500;
    make_accel();
    SECTION("canceled after a restart") {
        job("cancelled", cube);
        CHECK(client.last_send_script() == "SET_VELOCITY_LIMIT ACCEL=10000.0");
    }
    SECTION("the next print does not take the file's limit for the printer's") {
        job("complete", "other.gcode");
        start_print();
        const std::string& file = api->transfers_mock().path_uploads().front().content;
        CHECK(file.find("\nSET_VELOCITY_LIMIT ACCEL=10000\n") != std::string::npos);
    }
}

TEST_CASE_METHOD(SkewFixture, "the limit homing sets is not taken for the printer's own",
                 "[calibration][skew_ring][test_cube]") {
    const bool ours = GENERATE(true, false);
    if (ours) {
        start_print();
    }
    const std::string file = ours ? kFile : "helix_test_cube.gcode";
    client.live_accel = 300; // homing
    job("printing", file);
    client.live_accel = 10000; // the file's last lines
    job("complete", file);
    CHECK(client.live_accel == 10000);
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
    SECTION("a ring print under way is found again") {
        runner->load(*api);
        drain();
        runner->prepare_setup();
        start_print();
        job("printing", kFile);
        make_runner();
        runner->load(*api);
        drain();
        CHECK(runner->stage() == SkewRingStage::Printing);
        job("cancelled", kFile);
        drain();
        CHECK(client.last_send_script() == "SET_VELOCITY_LIMIT ACCEL=10000.0");
        CHECK(api->stored["printing"].is_null());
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
                 "[calibration][skew_ring][slow]") {
    start_print();
    job("printing", kFile);
    job("complete", kFile);
    helix::ui::modal_init_subjects();
    REQUIRE(register_component("modal_dialog"));
    runner->print_again();
    drain();
    CHECK(helix::test::top_modal_text().find(
              "Clear the bed, then clean the plate and the nozzle tip.") != std::string::npos);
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
        CHECK(text("skew_ring_skew_detail") == "The back leans to the right.");
        drain();
        CHECK(api->stored["last"]["session"].is_object());
        CHECK(api->stored["current"].is_null());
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

TEST_CASE_METHOD(SaveFixture, "skew save page lists its lines and writes none of them",
                 "[calibration][skew_save]") {
    open_preview();
    CHECK(runner->stage() == SkewRingStage::Save);
    CHECK(body().find("0.70 mm below the X minimum") != std::string::npos);
    CHECK(body().find("SKEW_PROFILE LOAD=helixscreen  #") != std::string::npos);
    CHECK(body().find("SET_SKEW CLEAR=1") != std::string::npos);
    CHECK(body().find("xy_skew: 0.002000") != std::string::npos);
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

TEST_CASE_METHOD(SaveFixture, "skew save refuses a filament system not known to cope",
                 "[calibration][skew_save]") {
    AmsState::instance().add_backend(std::make_unique<AmsBackendMock>(4));
    measure_112();
    fill(kLeaning);
    runner->save_skew();
    wait_page(SkewSavePage::Refused);
    CHECK(runner->buttons().primary.label == "Done");
    CHECK(writes() == 0);
    CHECK(body().find("not known to cope with skew correction") != std::string::npos);
    AmsState::instance().clear_backends();
}
