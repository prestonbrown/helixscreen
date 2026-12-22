// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui_calibration_hub_overlay.h"
#include "ui_calibration_run_overlay.h"
#include "ui_nav_manager.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "app_globals.h"
#include "calibration_config_results.h"
#include "calibration_history_store.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"

#include <array>
#include <cstdlib>
#include <ctime>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::calibration;
using json = nlohmann::json;

namespace {

History sample_history() {
    History h;
    h["z_offset"] = {"2026-11-20", "-1.245 mm", json{{"z_offset", -1.245}, {"drag_z", 0.1}}};
    h["input_shaper"] = {"2025-02-28", "MZV 52 Hz", json::object()};
    return h;
}

/// Serves one stored document, answers each read when told to, and records writes.
class DatabaseAPI : public MoonrakerAPI {
  public:
    using MoonrakerAPI::MoonrakerAPI;
    void database_get_item(const std::string& ns, const std::string& key,
                           helix::SharedCallback<void(const json&)> on_success,
                           ErrorCallback on_error) override {
        asked = ns + "/" + key;
        pending_success = std::move(on_success);
        pending_error = std::move(on_error);
        if (answer_at_once) {
            answer();
        }
    }
    void database_post_item(const std::string& ns, const std::string& key, const json& value,
                            helix::SharedCallback<void()> on_success, ErrorCallback) override {
        posted = ns + "/" + key;
        ++posts;
        stored = value;
        if (on_success) {
            on_success();
        }
    }
    void answer() {
        if (missing || failing) {
            MoonrakerError err;
            err.code = missing ? 404 : -32603;
            err.message = missing ? "Key not found" : "Database unavailable";
            pending_error(err);
        } else {
            pending_success(stored);
        }
    }
    json stored;
    bool missing = false;
    bool failing = false;
    bool answer_at_once = true;
    std::string asked;
    std::string posted;
    int posts = 0;
    helix::SharedCallback<void(const json&)> pending_success;
    ErrorCallback pending_error;
};

void drain() {
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

} // namespace

TEST_CASE("a saved calibration history reads back as it was", "[calibration_history]") {
    const auto j = history_to_json(sample_history());
    CHECK(j["version"] == 1);
    const auto back = history_from_json(j);
    REQUIRE(back.has_value());
    REQUIRE(back->size() == 2);
    const auto& z = back->at("z_offset");
    CHECK(z.date == "2026-11-20");
    CHECK(z.summary == "-1.245 mm");
    CHECK(z.values["z_offset"].get<double>() == Catch::Approx(-1.245));
    CHECK(back->at("input_shaper").values == json::object());
    CHECK(history_from_json(history_to_json(History{}))->empty());
}

TEST_CASE("a foreign calibration history reads as none, a damaged entry as missing",
          "[calibration_history]") {
    const auto read = [](void (*damage)(json&)) {
        auto j = history_to_json(sample_history());
        damage(j);
        return history_from_json(j);
    };
    CHECK_FALSE(read([](json& j) { j["version"] = 2; }).has_value());
    CHECK_FALSE(read([](json& j) { j.erase("version"); }).has_value());
    CHECK_FALSE(read([](json& j) { j["version"] = "1"; }).has_value());
    CHECK_FALSE(read([](json& j) { j.erase("steps"); }).has_value());
    CHECK_FALSE(read([](json& j) { j["steps"] = json::array(); }).has_value());
    CHECK_FALSE(history_from_json(json::array()).has_value());
    CHECK_FALSE(history_from_json(json()).has_value());

    // Only the damaged entry goes; input_shaper survives each.
    const auto only_shaper = [&](void (*damage)(json&)) {
        const auto h = read(damage);
        return h && h->size() == 1 && h->count("input_shaper") == 1;
    };
    CHECK(only_shaper([](json& j) { j["steps"]["z_offset"] = "done"; }));
    CHECK(only_shaper([](json& j) { j["steps"]["z_offset"].erase("date"); }));
    CHECK(only_shaper([](json& j) { j["steps"]["z_offset"]["date"] = 20261120; }));
    CHECK(only_shaper([](json& j) { j["steps"]["z_offset"]["date"] = "yesterday"; }));
    CHECK(only_shaper([](json& j) { j["steps"]["z_offset"].erase("summary"); }));
    CHECK(only_shaper([](json& j) { j["steps"]["z_offset"]["summary"] = 1.2; }));
    CHECK(only_shaper([](json& j) { j["steps"]["z_offset"].erase("values"); }));
    CHECK(only_shaper([](json& j) { j["steps"]["z_offset"]["values"] = json::array({1}); }));
}

TEST_CASE("only a real calendar date in YYYY-MM-DD form is a history date",
          "[calibration_history]") {
    const auto d = parse_iso_date("2026-11-20");
    REQUIRE(d.has_value());
    CHECK(d->tm_year == 126);
    CHECK(d->tm_mon == 10);
    CHECK(d->tm_mday == 20);
    CHECK(parse_iso_date("2024-02-29").has_value());
    CHECK(parse_iso_date("2000-02-29").has_value());
    CHECK_FALSE(parse_iso_date("2026-02-29").has_value());
    CHECK_FALSE(parse_iso_date("1900-02-29").has_value());
    CHECK_FALSE(parse_iso_date("2026-13-01").has_value());
    CHECK_FALSE(parse_iso_date("2026-00-10").has_value());
    CHECK_FALSE(parse_iso_date("2026-04-31").has_value());
    CHECK_FALSE(parse_iso_date("2026-11-00").has_value());
    CHECK_FALSE(parse_iso_date("2026-1-20").has_value());
    CHECK_FALSE(parse_iso_date("2026/11/20").has_value());
    CHECK_FALSE(parse_iso_date("2026-11-2x").has_value());
    std::tm tm{};
    tm.tm_year = 126;
    tm.tm_mon = 0;
    tm.tm_mday = 5;
    tm.tm_hour = 12;
    CHECK(iso_date(std::mktime(&tm)) == "2026-01-05");
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "the history cache serves the stored results and records new ones",
                 "[calibration_history]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    helix::PrinterState state;
    state.init_subjects(false);
    DatabaseAPI api(client, state);
    CalibrationHistory history;

    api.stored = history_to_json(sample_history());
    history.load(api);
    drain();
    CHECK(api.asked == "helix-screen/calibration_history");
    REQUIRE(history.entry("z_offset") != nullptr);
    CHECK(history.entry("z_offset")->summary == "-1.245 mm");
    CHECK(history.entry("bed_mesh") == nullptr);

    history.record(api, "bed_mesh", "0.18 mm range", json{{"range", 0.18}});
    CHECK(api.posted == "helix-screen/calibration_history");
    const auto saved = history_from_json(api.stored);
    REQUIRE(saved.has_value());
    CHECK(saved->size() == 3);
    CHECK(saved->at("bed_mesh").date == iso_date(std::time(nullptr)));
    CHECK(saved->at("bed_mesh").values["range"].get<double>() == Catch::Approx(0.18));

    api.missing = true;
    history.clear();
    history.load(api);
    drain();
    CHECK(history.entries().empty());
    history.record(api, "heaters", "MPC", json::object());
    CHECK(history_from_json(api.stored)->size() == 1);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a history that will not load is never overwritten by a new result",
                 "[calibration_history]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    helix::PrinterState state;
    state.init_subjects(false);
    DatabaseAPI api(client, state);
    CalibrationHistory history;
    const json stored = history_to_json(sample_history());

    SECTION("a read error") {
        api.stored = stored;
        api.failing = true;
    }
    SECTION("a document from a newer version") {
        api.stored = stored;
        api.stored["version"] = 2;
    }
    history.load(api);
    drain();
    history.record(api, "bed_mesh", "0.18 mm range", json::object());
    CHECK(api.posts == 0);
    CHECK(history.entry("bed_mesh") != nullptr);

    // The next load that reads it merges the held result in.
    api.failing = false;
    api.stored = stored;
    history.load(api);
    drain();
    REQUIRE(api.posts == 1);
    CHECK(history_from_json(api.stored)->size() == 3);
}

TEST_CASE_METHOD(LVGLTestFixture, "a routine's resume point is kept with the history",
                 "[calibration_history]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    helix::PrinterState state;
    state.init_subjects(false);
    DatabaseAPI api(client, state);
    CalibrationHistory history;
    const ResumePoint point{"extruder_calibration", 0, 2};

    SECTION("read back from the database, and dropped with the steps kept") {
        api.stored = history_to_json(sample_history(), point);
        history.load(api);
        drain();
        REQUIRE(history.resume());
        CHECK(*history.resume() == point);
        history.set_resume(api, std::nullopt);
        REQUIRE(api.posts == 1);
        CHECK_FALSE(resume_from_json(api.stored));
        CHECK(history_from_json(api.stored)->size() == 2);
    }
    SECTION("kept before the load answers, it waits and then wins") {
        api.stored = history_to_json(sample_history());
        api.answer_at_once = false;
        history.load(api);
        history.set_resume(api, point);
        CHECK(api.posts == 0);
        api.answer();
        drain();
        REQUIRE(api.posts == 1);
        CHECK(resume_from_json(api.stored) == point);
        CHECK(history_from_json(api.stored)->size() == 2);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "a result recorded while the history loads keeps the stored ones",
                 "[calibration_history]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    helix::PrinterState state;
    state.init_subjects(false);
    DatabaseAPI api(client, state);
    CalibrationHistory history;

    api.stored = history_to_json(sample_history());
    api.answer_at_once = false;
    history.load(api);
    history.record(api, "z_offset", "-1.300 mm", json{{"z_offset", -1.3}});
    CHECK(api.posts == 0);
    CHECK(history.entry("z_offset")->summary == "-1.300 mm");

    api.answer();
    drain();
    REQUIRE(api.posts == 1);
    const auto saved = history_from_json(api.stored);
    REQUIRE(saved.has_value());
    CHECK(saved->size() == 2);
    CHECK(saved->at("z_offset").summary == "-1.300 mm");
    CHECK(saved->at("input_shaper").summary == "MZV 52 Hz");
    CHECK(history.entry("z_offset")->summary == "-1.300 mm");
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a Calibration tile says when a step last ran, else how much it matters",
                 "[calibration_history]") {
    StepInfo step;
    step.kind = StepKind::Heaters;
    step.tier = Tier::Required;
    const HistoryEntry done{"2026-11-20", "MPC 60 W", json::object()};
    auto s = helix::ui::tile_status(step, &done, nullptr);
    CHECK(s.text == "Done Nov 20 · MPC 60 W");
    CHECK(s.tone == helix::ui::TileTone::Done);
    const HistoryEntry bare{"2026-03-09", "", json::object()};
    CHECK(helix::ui::tile_status(step, &bare, nullptr).text == "Done Mar 9");
    // A step with a result per axis shows the date alone; its screen shows the result.
    StepInfo shaper;
    shaper.kind = StepKind::InputShaper;
    const HistoryEntry axes{"2026-11-20", "X: MZV 52 Hz · Y: EI 48 Hz", json::object()};
    CHECK(helix::ui::tile_status(shaper, &axes, nullptr).text == "Done Nov 20");
    CHECK(helix::ui::tile_status(shaper, &axes, nullptr).tone == helix::ui::TileTone::Done);

    using helix::ui::TileTone;
    const std::pair<Tier, std::pair<const char*, TileTone>> never[] = {
        {Tier::Required, {"Never run · required", TileTone::Due}},
        {Tier::Recommended, {"Never run", TileTone::Due}},
        {Tier::Optional, {"Never run · optional", TileTone::Idle}},
        {Tier::OnRequest, {"Run when needed", TileTone::Idle}},
    };
    for (const auto& [tier, want] : never) {
        step.tier = tier;
        s = helix::ui::tile_status(step, nullptr, nullptr);
        CHECK(s.text == want.first);
        CHECK(s.tone == want.second);
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a Calibration tile with no history shows what the printer's config holds",
                 "[calibration_history]") {
    StepInfo step;
    step.kind = StepKind::ZOffset;
    step.tier = Tier::Recommended;
    const std::string in_config = "-1.250 mm";
    auto s = helix::ui::tile_status(step, nullptr, &in_config);
    CHECK(s.text == "In config · -1.250 mm");
    CHECK(s.tone == helix::ui::TileTone::Idle);

    // HelixScreen's own record has a date and wins.
    const HistoryEntry done{"2026-11-20", "-1.300 mm", json::object()};
    s = helix::ui::tile_status(step, &done, &in_config);
    CHECK(s.text == "Done Nov 20 · -1.300 mm");

    // An input shaper's two axes fill the tile without the label.
    StepInfo shaper;
    shaper.kind = StepKind::InputShaper;
    const std::string axes = "X: MZV 50.0 · Y: MZV 50.0";
    CHECK(helix::ui::tile_status(shaper, nullptr, &axes).text == axes);
    CHECK(s.tone == helix::ui::TileTone::Done);
}

TEST_CASE("a done tile repeats its result only for a one-reading step", "[calibration_history]") {
    using helix::ui::tile_shows_reading;
    for (StepKind k :
         {StepKind::Firmware, StepKind::ZOffset, StepKind::Heaters, StepKind::BedMesh,
          StepKind::PressureAdvance, StepKind::PressureAdvanceTuning, StepKind::FirstLayerCoach}) {
        CHECK(tile_shows_reading(k));
    }
    for (StepKind k : {StepKind::InputShaper, StepKind::BeltCompare, StepKind::BedScrews,
                       StepKind::ToolOffsets, StepKind::VerticalArtifact, StepKind::VibrationCheck,
                       StepKind::TipForming, StepKind::SkewRing}) {
        CHECK_FALSE(tile_shows_reading(k));
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "every change to the calibration history moves its version",
                 "[calibration_history]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    helix::PrinterState state;
    state.init_subjects(false);
    DatabaseAPI api(client, state);
    CalibrationHistory history;
    lv_subject_t* version = history.version_subject();
    REQUIRE(version != nullptr);
    const auto at = [&] { return lv_subject_get_int(version); };

    const int start = at();
    api.stored = history_to_json(sample_history());
    history.load(api);
    drain();
    CHECK(at() == start + 1);
    history.record(api, "bed_mesh", "0.18 mm range", json::object());
    CHECK(at() == start + 2);
    history.clear();
    CHECK(at() == start + 3);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "an open Calibration screen shows a result recorded while it is open",
                 "[calibration_history]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    helix::PrinterState state;
    state.init_subjects(false);
    DatabaseAPI api(client, state);
    get_printer_state().init_subjects(false);
    auto& history = CalibrationHistory::instance();
    history.clear();
    auto& hub = helix::ui::get_calibration_hub_overlay();
    hub.ensure_subjects();
    drain();
    lv_subject_t* heaters = lv_xml_get_subject(nullptr, "cal_status_heaters");
    REQUIRE(heaters != nullptr);
    CHECK(std::string(lv_subject_get_string(heaters)).find("Nozzle PID") == std::string::npos);

    // Heaters apply on every printer, so its tile is on the screen.
    history.record(api, "heaters", "Nozzle PID", json::object());
    drain();
    CHECK(std::string(lv_subject_get_string(heaters)).find("Nozzle PID") != std::string::npos);
    history.clear();
}

namespace {

/// The step count a "N step(s) due" banner leads with, or -1.
long banner_count(const char* text) {
    char* end = nullptr;
    const long n = std::strtol(text, &end, 10);
    return end == text ? -1 : n;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "the Calibration screen offers a guided run and counts the steps due",
                 "[calibration_history][calibration_hub]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    helix::PrinterState state;
    state.init_subjects(false);
    DatabaseAPI api(client, state);
    helix::PrinterStateTestAccess::reset(get_printer_state());
    get_printer_state().init_subjects(false);
    auto& history = CalibrationHistory::instance();
    history.clear();
    auto& hub = helix::ui::get_calibration_hub_overlay();
    hub.ensure_subjects();
    drain();
    lv_subject_t* shown = lv_xml_get_subject(nullptr, "cal_run_banner_shown");
    lv_subject_t* text = lv_xml_get_subject(nullptr, "cal_run_banner_text");
    REQUIRE(shown != nullptr);
    REQUIRE(text != nullptr);
    CHECK(lv_subject_get_int(shown) == 1);
    const std::string before = lv_subject_get_string(text);
    CHECK(before.find("due") != std::string::npos);
    const long never_run = banner_count(before.c_str());
    REQUIRE(never_run >= 1);

    // Heaters is a required step on every printer, so a run picks it.
    history.record(api, "heaters", "Nozzle PID", json::object());
    drain();
    CHECK(lv_subject_get_int(shown) == 1);
    const std::string after = lv_subject_get_string(text);
    if (never_run == 1) {
        CHECK(after.find("Nothing due") == 0);
    } else {
        CHECK(banner_count(after.c_str()) == never_run - 1);
    }
    history.clear();
}

TEST_CASE_METHOD(LVGLUITestFixture, "the guided run banner's button opens the guided run",
                 "[calibration_hub]") {
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    for (auto& p : panels) {
        p = lv_obj_create(lv_screen_active());
    }
    NavigationManager::instance().set_panels(panels.data());
    helix::ui::init_calibration_hub_row_handler();
    helix::ui::get_calibration_hub_overlay().ensure_subjects();
    lv_subject_t* shown = lv_xml_get_subject(nullptr, "cal_run_banner_shown");
    REQUIRE(shown != nullptr);
    lv_subject_set_int(shown, 1);
    auto* hub = static_cast<lv_obj_t*>(
        lv_xml_create(lv_screen_active(), "calibration_hub_overlay", nullptr));
    REQUIRE(hub != nullptr);
    lv_obj_t* banner = lv_obj_find_by_name(hub, "cal_guided_banner");
    REQUIRE(banner != nullptr);
    CHECK_FALSE(lv_obj_has_flag(banner, LV_OBJ_FLAG_HIDDEN));

    auto& run = helix::ui::get_calibration_run_overlay();
    REQUIRE(run.get_root() == nullptr);
    lv_obj_send_event(banner, LV_EVENT_CLICKED, nullptr);
    drain();
    CHECK(run.get_root() != nullptr);
    NavigationManager::instance().go_back();
    drain();
    process_lvgl(50);
}

TEST_CASE("results_in_config reads each step's tuned value from configfile.settings",
          "[calibration_history]") {
    const json settings = {
        {"probe", {{"z_offset", -1.25}, {"x_offset", 0.0}}},
        {"extruder", {{"control", "pid"}, {"pid_kp", 22.0}}},
        {"bed_mesh", {{"probe_count", json::array({5, 5})}}},
        {"bed_mesh hot", {{"version", 1}}},
        {"bed_mesh default", {{"version", 1}}},
        {"input_shaper",
         {{"shaper_type", "mzv"},
          {"shaper_type_x", "mzv"},
          {"shaper_freq_x", 36.7},
          {"shaper_type_y", "ei"},
          {"shaper_freq_y", 47.6}}},
    };
    const ConfigResults r = results_in_config(settings);
    CHECK(r.at("z_offset") == "-1.250 mm");
    CHECK(r.at("heaters") == "PID");
    CHECK(r.at("bed_mesh") == "profile default");
    CHECK(r.at("input_shaper") == "X: MZV 36.7 · Y: EI 47.6");

    SECTION("a z_offset of 0 is a stock config, not a tune") {
        json s = settings;
        s["probe"]["z_offset"] = 0.0;
        CHECK(results_in_config(s).count("z_offset") == 0);
    }
    SECTION("a probe-type section without an offset does not hide the probe") {
        json s = settings;
        s["inductance_coil e0"] = {{"x_offset", 0.0}};
        CHECK(results_in_config(s).at("z_offset") == "-1.250 mm");
    }
    SECTION("Jacobean's K2 keeps z_offset in its prtouch section") {
        json s = settings;
        s.erase("probe");
        s["prtouch"] = {{"z_offset", -0.125}, {"x_offset", 0.0}};
        CHECK(results_in_config(s).at("z_offset") == "-0.125 mm");

        // Jacobean's Cartographer build keeps the prtouch section; the
        // Cartographer is the probe, so prtouch's offset never stands in.
        s["cartographer"] = {{"x_offset", 0.0}};
        CHECK(results_in_config(s).count("z_offset") == 0);
        s["cartographer touch_model default"] = {{"z_offset", 0.05}};
        CHECK(results_in_config(s).at("z_offset") == "0.050 mm");
    }
    SECTION("BTT Eddy keeps z_offset in its probe_eddy_current section") {
        json s = settings;
        s.erase("probe");
        s["probe_eddy_current btt_eddy"] = {{"z_offset", 1.5}};
        CHECK(results_in_config(s).at("z_offset") == "1.500 mm");
    }
    SECTION("Beacon's offset is its active model's model_offset") {
        json s = settings;
        s.erase("probe");
        s["beacon"] = {{"x_offset", 0.0}};
        CHECK(results_in_config(s).count("z_offset") == 0);
        s["beacon model default"] = {{"model_offset", 0.02}};
        s["beacon model hot"] = {{"model_offset", -0.04}};
        CHECK(results_in_config(s).at("z_offset") == "0.020 mm");
        s["beacon"]["default_model_name"] = "hot";
        CHECK(results_in_config(s).at("z_offset") == "-0.040 mm");
    }
    SECTION("Cartographer's offset is its touch model's, else its scan model's") {
        json s = settings;
        s.erase("probe");
        s["cartographer"] = {{"x_offset", 0.0}};
        s["cartographer scan_model default"] = {{"z_offset", 0.1}};
        CHECK(results_in_config(s).at("z_offset") == "0.100 mm");
        s["cartographer touch_model default"] = {{"z_offset", -0.06}};
        CHECK(results_in_config(s).at("z_offset") == "-0.060 mm");
    }
    SECTION("a saved Cartographer scan model is the probe scan calibration") {
        CHECK(r.count("probe_scan_calibration") == 0);
        json s = settings;
        // PRTOUCH_SCAN_CALIBRATE's model: the nozzle sets Z, so its offset is 0.
        s["cartographer scan_model default"] = {{"z_offset", 0.0}};
        CHECK(results_in_config(s).at("probe_scan_calibration") == "model default");
    }
    SECTION("MPC counts once calibrated; watermark has nothing tuned") {
        json s = settings;
        s["extruder"]["control"] = "mpc";
        s["extruder"]["heater_power"] = 50.0;
        // Kalico's model before MPC_CALIBRATE has saved it: nothing tuned yet.
        CHECK(results_in_config(s).count("heaters") == 0);
        CHECK(heater_controls_in_config(s).count("extruder") == 0);
        s["extruder"]["block_heat_capacity"] = 18.4;
        s["extruder"]["sensor_responsiveness"] = 0.12;
        s["extruder"]["ambient_transfer"] = 0.09;
        CHECK(results_in_config(s).at("heaters") == "MPC");
        CHECK(heater_controls_in_config(s).at("extruder") == "mpc");
        s["extruder"]["control"] = "watermark";
        CHECK(results_in_config(s).count("heaters") == 0);
    }
    SECTION("the [bed_mesh] section alone is not a saved profile") {
        json s = settings;
        s.erase("bed_mesh default");
        s.erase("bed_mesh hot");
        CHECK(results_in_config(s).count("bed_mesh") == 0);
        s["bed_mesh hot"] = {{"version", 1}};
        CHECK(results_in_config(s).at("bed_mesh") == "profile hot");
    }
    SECTION("an axis at the default frequency 0 is not shaped") {
        json s = settings;
        s["input_shaper"]["shaper_freq_x"] = 0.0;
        CHECK(results_in_config(s).at("input_shaper") == "Y: EI 47.6");
        s["input_shaper"]["shaper_freq_y"] = 0.0;
        CHECK(results_in_config(s).count("input_shaper") == 0);
    }
    CHECK(results_in_config(json::array()).empty());
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a wizard header shows a subtitle published before it was built",
                 "[calibration_run]") {
    // Static: the XML registry keeps the pointer after the test.
    static char buf[64];
    static helix::Subject subtitle;
    subtitle.init_string(buf, "Creality K2 Plus · Klipper firmware");
    lv_xml_register_subject(nullptr, "test_cal_header_subtitle", &subtitle);

    const char* attrs[] = {"title", "Calibrate your printer", "subtitle_subject",
                           "test_cal_header_subtitle", nullptr};
    auto* header =
        static_cast<lv_obj_t*>(lv_xml_create(lv_screen_active(), "wizard_frame_header", attrs));
    REQUIRE(header != nullptr);
    lv_obj_t* bound = lv_obj_find_by_name(header, "cal_header_subtitle_bound");
    lv_obj_t* literal = lv_obj_find_by_name(header, "cal_header_subtitle");
    REQUIRE(bound != nullptr);
    REQUIRE(literal != nullptr);
    CHECK(std::string(lv_label_get_text(bound)) == "Creality K2 Plus · Klipper firmware");
    CHECK_FALSE(lv_obj_is_hidden(bound));
    CHECK(lv_obj_is_hidden(literal));
    lv_obj_delete(header);
    drain();
}
