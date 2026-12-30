// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_modal.h"
#include "ui_wall_speed_test_overlay.h"

#include "../test_fixtures.h"
#include "../test_helpers/modal_answer.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_history_api.h"
#include "panel_widget_manager.h"
#include "print_history_data.h"
#include "printer_temperature_state.h"
#include "toolpath_printer.h"
#include "wall_speed_test.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <memory>
#include <sstream>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

// The number on a band ends up as the outer wall speed of a slicer profile, so the band has to have
// been printed at it: on the bed, within the filament's flow limit, reached on every side, with the
// printer's own limits left as they were. The picked filament has to be the one that prints.
TEST_CASE("Wall speed test: each band's outer wall prints at its label, on the bed",
          "[wall_speed][calibration]") {
    const float side = GENERATE(120.0f, 235.0f);
    const double max_flow = GENERATE(8.0, 21.0);
    const float nozzle = GENERATE(0.4f, 1.2f);
    tuning::GeneratedPrint p;
    p.nozzle_temp = 250;
    p.nozzle_diameter_mm = nozzle;
    p.area = {0.0f, side, 0.0f, side};
    p.max_flow_mm3_s = max_flow;
    p.safe_flow_mm3_s = std::min(8.0, max_flow);
    p.max_accel_mm_s2 = 20000.0;
    p.max_velocity_mm_s = 400.0;
    p.filament_tool = 2;
    const auto speeds = wall_test::speeds_over(
        wall_test::clamped(wall_test::kDefaultRange, wall_test::speed_ceiling(p).speed));
    REQUIRE(speeds.size() == static_cast<size_t>(wall_test::kBands));
    REQUIRE(wall_test::plan(p, speeds));

    std::vector<double> bands;
    std::map<double, double> slowest;
    std::map<double, double> fastest;
    std::string last_accel;
    double band = 0.0;
    double x = 0.0, y = 0.0, f = 0.0;
    double most_flow = 0.0;
    double accel = 0.0;
    double lowest_reach = 1e9;
    bool outer = false;
    bool inside = true;
    int backward = 0; // moves over the part that lay no plastic, or turn back over the last one
    double ux = 0.0, uy = 0.0;
    bool changed_filament = false;
    bool extruded_before_change = false;
    bool touched_advance = false;
    std::istringstream in(wall_test::generate_gcode(p, speeds));
    for (std::string line; std::getline(in, line);) {
        if (line.rfind("; band ", 0) == 0) {
            band = std::atof(line.c_str() + line.find(": ") + 2);
            if (bands.empty() || bands.back() != band) {
                bands.push_back(band);
            }
        } else if (line.rfind(";TYPE:", 0) == 0) {
            outer = line == ";TYPE:Outer wall";
        } else if (line.rfind("SET_VELOCITY_LIMIT ACCEL=", 0) == 0) {
            last_accel = line;
            accel = std::atof(line.c_str() + 25);
        }
        changed_filament |= line == "T2";
        touched_advance |= line.find("PRESSURE_ADVANCE") != std::string::npos;
        if (line.rfind("G1 ", 0) != 0) {
            continue;
        }
        double nx = x, ny = y, e = 0.0;
        std::istringstream words(line);
        for (std::string w; words >> w;) {
            const double v = std::atof(w.c_str() + 1);
            switch (w[0]) {
            case 'X':
                nx = v;
                break;
            case 'Y':
                ny = v;
                break;
            case 'E':
                e = v;
                break;
            case 'F':
                f = v;
                break;
            default:
                break;
            }
        }
        extruded_before_change |= e > 0.0 && !changed_filament;
        const double length = std::hypot(nx - x, ny - y);
        const bool lays =
            line.find(" E") != std::string::npos && line.find('X') != std::string::npos;
        if (lays) {
            const double vx = (nx - x) / length, vy = (ny - y) / length;
            backward += e <= 0.0 || length <= 0.0 || ux * vx + uy * vy < -0.99 ? 1 : 0;
            ux = vx;
            uy = vy;
        } else {
            ux = uy = 0.0;
        }
        x = nx;
        y = ny;
        inside = inside && x >= 0.0 && x <= side && y >= 0.0 && y <= side;
        if (e <= 0.0 || length < 1.0) {
            continue;
        }
        most_flow = std::max(most_flow, e * M_PI * 1.75 * 1.75 / 4.0 * (f / 60.0) / length);
        if (outer && band > 0.0) {
            const double v = f / 60.0;
            slowest[band] = slowest.count(band) ? std::min(slowest[band], v) : v;
            fastest[band] = std::max(fastest[band], v);
            if (length > 20.0) {
                // From a stop to a stop, half of the side at speed (minimum_cruise_ratio).
                lowest_reach = std::min(lowest_reach, std::sqrt(accel * length / 2.0) - v);
            }
        }
    }
    CHECK(bands == speeds);
    for (const double v : speeds) {
        INFO("band " << v);
        CHECK(slowest[v] == Catch::Approx(v).epsilon(0.001));
        CHECK(fastest[v] == Catch::Approx(v).epsilon(0.001));
    }
    CHECK(most_flow <= max_flow * 1.005);
    CHECK(lowest_reach >= 0.0);
    CHECK(inside);
    CHECK(backward == 0);
    CHECK(changed_filament);
    CHECK_FALSE(extruded_before_change);
    CHECK_FALSE(touched_advance);
    CHECK(last_accel == "SET_VELOCITY_LIMIT ACCEL=20000");

    // A speed the filament cannot melt never prints under its label.
    auto too_fast = speeds;
    too_fast.back() = wall_test::speed_ceiling(p).speed + 5.0;
    CHECK(wall_test::generate_gcode(p, too_fast).empty());
}

TEST_CASE("Wall speed test: the stored result says which speeds to avoid",
          "[wall_speed][calibration]") {
    const auto r =
        wall_test::judge({100, 130, 160, 190, 220, 250}, {true, false, false, true, false, true});
    const auto doc = wall_test::to_json(r);
    CHECK(doc["best"] == 250);
    CHECK(doc["avoid"] ==
          nlohmann::json::parse(R"([{"lo":130,"hi":160},{"lo":220,"hi":220}])", nullptr, false));

    const auto none = wall_test::to_json(
        wall_test::judge({100, 130, 160, 190, 220, 250}, std::vector<bool>(6, false)));
    CHECK_FALSE(none.contains("best"));
    CHECK(none["avoid"] == nlohmann::json::parse(R"([{"lo":100,"hi":250}])", nullptr, false));
}

// Any program on the network can write the stored result.
TEST_CASE("Wall speed test: a stored result is read with care", "[wall_speed][calibration]") {
    const auto read = [](const char* text) {
        return wall_test::from_json(nlohmann::json::parse(text, nullptr, false));
    };
    const auto by_hand = read(R"({"version":1,"best":200,"avoid":[{"lo":140,"hi":170}]})");
    REQUIRE(by_hand);
    CHECK(by_hand->best == 200.0);
    REQUIRE(by_hand->avoid.size() == 1);
    CHECK(by_hand->avoid[0].low == 140.0);
    CHECK(by_hand->avoid[0].high == 170.0);

    CHECK_FALSE(read(R"([1,2])"));
    CHECK_FALSE(read(R"({"version":2,"best":200})"));
    CHECK_FALSE(read(R"({"version":1,"best":"200","avoid":7})"));
    CHECK_FALSE(
        read(R"({"version":1,"best":1e9,"avoid":[{"lo":170,"hi":140},{"lo":-5,"hi":3},4]})"));
    std::string many = R"({"version":1,"best":200,"avoid":[)";
    for (int i = 0; i < 1000; ++i) {
        many += std::string(i ? "," : "") + R"({"lo":140,"hi":170})";
    }
    const auto bounded = read((many + "]}").c_str());
    CHECK((!bounded || bounded->avoid.size() <= 32));
}

namespace {

using json = nlohmann::json;

class JobHistory : public MoonrakerHistoryAPI {
  public:
    using MoonrakerHistoryAPI::MoonrakerHistoryAPI;
    void get_history_list(int, int, double, double, HistoryListCallback on_success,
                          ErrorCallback) override {
        on_success(jobs, jobs.size());
    }
    std::vector<PrintHistoryJob> jobs;
};

/// The printer's database entry of the run, and its job history.
class RunApi : public MoonrakerAPIMock {
  public:
    RunApi(MoonrakerClientMock& client, PrinterState& state)
        : MoonrakerAPIMock(client, state), jobs(client) {}
    void database_get_item(const std::string&, const std::string& key,
                           helix::SharedCallback<void(const json&)> on_success,
                           ErrorCallback) override {
        if (key == "wall_speed_run") {
            on_success(run);
        }
    }
    void database_post_item(const std::string&, const std::string& key, const json& value,
                            helix::SharedCallback<void()>, ErrorCallback) override {
        if (key == "wall_speed_run") {
            run = value;
        }
    }
    void database_delete_item(const std::string&, const std::string& key,
                              helix::SharedCallback<void()>, ErrorCallback) override {
        if (key == "wall_speed_run") {
            run = nullptr;
        }
    }
    MoonrakerHistoryAPI& history() override {
        return jobs;
    }
    json run;
    JobHistory jobs;
};

const std::string kFile = "helix_wall_speed_test.gcode";

struct RunFixture : XMLTestFixture {
    struct Screen : helix::ui::WallSpeedTestOverlay {
        ~Screen() override {
            deinit_subjects();
        }
    };

    RunFixture() : mock(MoonrakerClientMock::PrinterType::VORON_24) {
        state().temperature_state().init_extruders({"extruder"});
        state().set_klippy_state_sync(KlippyState::READY);
        state().set_printer_connection_state(2, "Connected");
        mock.connect("ws://mock/websocket", []() {}, []() {});
        api_mock = std::make_unique<RunApi>(mock, state());
        previous = get_moonraker_api();
        set_moonraker_api(api_mock.get());
        AmsState::instance().init_subjects(true);
        AmsState::instance().clear_backends();
        status({{"toolhead",
                 {{"homed_axes", "xyz"},
                  {"axis_minimum", {0, 0, 0, 0}},
                  {"axis_maximum", {250, 250, 250, 0}}}}});
        accel = std::make_unique<helix::ui::ToolpathAccelLimit>(state());
        PanelWidgetManager::instance().register_shared_resource<helix::ui::ToolpathAccelLimit>(
            accel.get());
        app_start();
    }
    ~RunFixture() override {
        screen.reset();
        PanelWidgetManager::instance().unregister_shared_resource<helix::ui::ToolpathAccelLimit>(
            accel.get());
        accel.reset();
        drain();
        set_moonraker_api(previous);
        mock.disconnect();
        drain();
    }
    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
    void app_start() {
        screen.reset();
        drain();
        screen = std::make_unique<Screen>();
        screen->resume_print();
        drain();
    }
    void status(const json& s) {
        state().update_from_status(s);
        drain();
    }
    void job(const char* now, int percent = 0, double speed = 1.0) {
        status({{"print_stats", {{"state", now}, {"filename", kFile}, {"print_duration", percent}}},
                {"virtual_sdcard", {{"progress", percent / 100.0}}},
                {"gcode_move", {{"speed_factor", speed}, {"extrude_factor", 1.0}}}});
    }
    void ended_in_history(PrintJobStatus how, double start) {
        PrintHistoryJob done;
        done.filename = kFile;
        done.status = how;
        done.start_time = start;
        api_mock->jobs.jobs = {done};
    }
    /// Whether the bands of the run stored as @p speed's can be judged.
    [[nodiscard]] bool offers(const char* speed) const {
        lv_subject_t* has = lv_xml_get_subject(nullptr, "wall_test_has_run");
        lv_subject_t* first = lv_xml_get_subject(nullptr, "wall_test_band_0");
        REQUIRE(has);
        REQUIRE(first);
        return lv_subject_get_int(has) == 1 && std::string(lv_subject_get_string(first)) == speed;
    }
    [[nodiscard]] static bool offers_none() {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, "wall_test_has_run")) == 0;
    }

    MoonrakerClientMock mock;
    std::unique_ptr<RunApi> api_mock;
    std::unique_ptr<helix::ui::ToolpathAccelLimit> accel;
    std::unique_ptr<Screen> screen;
    IMoonrakerAPI* previous = nullptr;
};

} // namespace

// The picked bands become slicer speeds, so the numbers shown have to be those of the part in the
// user's hand, printed at the speeds it says.
TEST_CASE_METHOD(RunFixture, "Wall speed test: only the part that printed as labeled is judged",
                 "[wall_speed][calibration]") {
    const json waiting = {{"speeds", {50, 60, 70, 80, 90, 100}}, {"material", "PLA"}};
    json printing = {{"speeds", {40, 50, 60, 70, 80, 90}}, {"material", "PLA"}};
    printing["printing"] = {{"job_start", 5000.0}, {"pieces_from", 5}, {"judgeable", false}};

    SECTION("a new print takes the waiting run's place, leftover factors and a restart included") {
        api_mock->run = waiting;
        app_start();
        REQUIRE(offers("50"));
        helix::ui::modal_init_subjects();
        REQUIRE(register_component("modal_dialog"));
        screen->print_range();
        drain();
        CHECK(offers("50")); // nothing printed yet
        helix::test::answer_top_modal("btn_primary");
        REQUIRE(wait_until(
            [this]() {
                drain();
                return !api_mock->job_mock().started_prints().empty();
            },
            10000));
        REQUIRE(api_mock->run.contains("printing"));
        CHECK(api_mock->run["speeds"][0] != 50);
        job("printing", 0, 0.8);
        job("printing", 1, 0.8);
        CHECK(offers_none());
        job("printing", 50);
        app_start();
        CHECK(offers_none());
        job("complete", 100);
        CHECK_FALSE(offers_none());
        CHECK_FALSE(api_mock->run.contains("printing"));
    }
    SECTION("a speed changed while the bands print") {
        api_mock->run = printing;
        job("printing", 1, 0.8);
        app_start();
        job("printing", 40);
        job("printing", 50, 1.2);
        job("printing", 60);
        job("complete", 100);
        CHECK(offers_none());
        CHECK(api_mock->run.is_null());
    }
    SECTION("a print that ended while the app was away") {
        api_mock->run = printing;
        const auto [how, start, offered] = GENERATE(
            table<PrintJobStatus, double, bool>({{PrintJobStatus::COMPLETED, 5000.0, true},
                                                 {PrintJobStatus::CANCELLED, 5000.0, false},
                                                 {PrintJobStatus::COMPLETED, 9000.0, false}}));
        ended_in_history(how, start);
        app_start();
        CHECK(offers_none() != offered);
        CHECK(api_mock->run.is_null() != offered);
    }
}
