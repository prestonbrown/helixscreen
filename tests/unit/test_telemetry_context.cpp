// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "ui_settings_telemetry_data.h"

#include "../helix_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/telemetry_test_fixture.h"
#include "ams_types.h"
#include "config.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "screen_locality.h"
#include "system/telemetry_manager.h"
#include "system/telemetry_outcomes.h"
#include "theme_manager.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::Config;
using helix::DisplaySettingsManager;
using helix::settings::describe_telemetry_event;
using helix::telemetry::classify_failure;
using helix::telemetry::classify_filament_op_error;
using helix::telemetry::failure_class_name;
using helix::telemetry::FailureEvidence;
using helix::telemetry::filament_op_error_name;
using nlohmann::json;

// GL renderer, render mode, on-screen and memory context in telemetry
//
// What a main_loop_hang, a memory_warning and a session event say about the
// screen, the GL renderer and memory, so a software-GL 3D preview stall, a
// page-in stall and a CPU hang can be told apart.

// GL renderer and render mode [telemetry][gl_renderer]

namespace {

/// Leaves the process-wide renderer and top overlay as a fresh process has them.
struct ScopedTelemetryScreenContext {
    ScopedTelemetryScreenContext() {
        reset();
    }
    ~ScopedTelemetryScreenContext() {
        reset();
    }
    static void reset() {
        helix::telemetry_context::set_gl_renderer(nullptr);
        helix::telemetry_context::seed_persisted_gl_renderer({});
        if (Config::get_instance()->exists("/display/gl_identity")) {
            Config::get_instance()->get_json("/display").erase("gl_identity");
        }
        helix::telemetry_context::set_top_overlay("");
        helix::telemetry_context::active_panel_int.store(-1);
    }
};

/// Restores the gcode render mode setting and the persisted 3D block.
struct ScopedRenderModeSetting {
    int saved_mode = DisplaySettingsManager::instance().get_gcode_render_mode();
    bool saved_blocked = Config::get_instance()->get<bool>("/display/gpu_3d_blocked", false);
    ~ScopedRenderModeSetting() {
        DisplaySettingsManager::instance().set_gcode_render_mode(saved_mode);
        Config::get_instance()->set<bool>("/display/gpu_3d_blocked", saved_blocked);
    }
};

} // namespace

TEST_CASE("Renderer and device-tree strings are normalized before they are sent",
          "[telemetry][gl_renderer][hardware]") {
    using std::string_literals::operator""s;
    using helix::normalize_dt_model;
    using helix::normalize_gl_driver_tag;
    using helix::normalize_gl_renderer;
    using helix::normalize_gl_version;
    using helix::soc_from_dt_compatible;

    struct GlRow {
        const char* raw;
        const char* name;
        const char* driver;
    };
    const GlRow gl_rows[] = {
        {"llvmpipe (LLVM 15.0.6, 128 bits)", "llvmpipe", "LLVM 15.0.6"},
        {"V3D 4.2", "V3D 4.2", ""},
        {"Mali-G52 (Panfrost)", "Mali-G52", "Panfrost"},
        {"Mesa Intel(R) UHD Graphics 620 (KBL GT2)", "Mesa Intel UHD Graphics 620", "KBL GT2"},
        {"Adreno (TM) 618", "Adreno 618", ""},
        {"AMD Radeon RX 6600 (navi23, LLVM 15.0.6, DRM 3.49, 6.1.0-18-amd64)", "AMD Radeon RX 6600",
         "navi23"},
        {"SwiftShader Device (Subzero) (0x0000C0DE)", "SwiftShader Device", "Subzero"},
        {"  softpipe  ", "softpipe", ""},
        {"(no name)", "", ""},
        {"", "", ""},
        {nullptr, "", ""},
    };
    for (const GlRow& r : gl_rows) {
        INFO("raw: " << (r.raw ? r.raw : "(null)"));
        CHECK(normalize_gl_renderer(r.raw) == r.name);
        if (std::string_view(r.name) != "") {
            CHECK(normalize_gl_driver_tag(r.raw) == r.driver);
        }
    }
    // Paths and quotes are dropped, and each field has its own length cap.
    CHECK(normalize_gl_renderer("GPU /dev/dri/renderD128 \"x\"") == "GPU devdrirenderD128 x");
    CHECK(normalize_gl_renderer("A very long renderer name that goes on and on past forty") ==
          "A very long renderer name that goes on a");
    CHECK(normalize_gl_driver_tag("x (/dev/dri/renderD128)") == "devdrirenderD128");
    CHECK(normalize_gl_driver_tag("Mali (an unterminated tag that runs past the thirty-two "
                                  "character cap") == "an unterminated tag that runs pa");
    CHECK(normalize_gl_driver_tag(nullptr) == "");

    CHECK(normalize_gl_version("OpenGL ES 3.2 Mesa 24.2.8-1+rpt1") ==
          "OpenGL ES 3.2 Mesa 24.2.8-1+rpt1");
    CHECK(normalize_gl_version("  OpenGL  ES 3.0 (core) \"x\"  ") == "OpenGL ES 3.0 core x");
    CHECK(
        normalize_gl_version("OpenGL ES 3.1 Mesa 22.3.6 (git-0123456789abcdef0123456789abcdef)") ==
        "OpenGL ES 3.1 Mesa 22.3.6 git-0123456789abcdef01");
    CHECK(normalize_gl_version(nullptr) == "");

    // A device-tree model ends at its first NUL, terminated or not.
    CHECK(normalize_dt_model("Board A\0Board B\0"s) == "Board A");
    CHECK(normalize_dt_model("Board A"s) == "Board A");
    CHECK(normalize_dt_model("Pine64, \"Rock\" <64>/v2\n\0"s) == "Pine64 Rock 64v2");
    CHECK(normalize_dt_model("\0"s).empty());
    CHECK(normalize_dt_model(std::string(200, 'A') + "\0"s) == std::string(48, 'A'));

    // The SoC is the last entry of the compatible list.
    CHECK(soc_from_dt_compatible("xunlong,orangepi-4-lts\0rockchip,rk3399\0"s) ==
          "rockchip,rk3399");
    CHECK(soc_from_dt_compatible("a,board\0b,soc"s) == "b,soc");
    CHECK(soc_from_dt_compatible("a,board\0b,soc\0\0\0"s) == "b,soc");
    CHECK(soc_from_dt_compatible("a/b c\0d/e,f g\0"s) == "de,f g");
    CHECK(soc_from_dt_compatible("\0\0"s).empty());
    CHECK(soc_from_dt_compatible("a\0"s + std::string(100, 'x') + "\0"s) == std::string(32, 'x'));
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "The GL identity of the previous run fills events until this run records one",
                 "[telemetry][gl_renderer][session][hardware]") {
    ScopedTelemetryScreenContext context;
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    helix::telemetry_context::set_gl_renderer("Mali-T860 (Panfrost)", "OpenGL ES 3.1 Mesa 22.3.6",
                                              /*refused=*/true);
    helix::telemetry_context::persist_gl_renderer();
    auto* cfg = Config::get_instance();
    REQUIRE(cfg->exists("/display/gl_identity"));

    // A new process: nothing recorded, the stored identity loaded at startup.
    helix::telemetry_context::set_gl_renderer(nullptr);
    REQUIRE(helix::telemetry_context::gl_renderer().name.empty());
    helix::telemetry_context::load_persisted_gl_renderer();
    CHECK(helix::telemetry_context::gl_renderer().name.empty());
    CHECK(helix::telemetry_context::prior_run_gl_renderer().name == "Mali-T860");

    tm.record_session();
    {
        auto snapshot = tm.get_queue_snapshot();
        REQUIRE(snapshot.size() == 1);
        const auto& app = snapshot[0]["app"];
        REQUIRE(app.contains("gl_renderer"));
        REQUIRE(app.contains("gl_driver"));
        REQUIRE(app.contains("gl_version"));
        REQUIRE(app.contains("gpu_denylisted"));
        CHECK(app["gl_renderer"] == "Mali-T860");
        CHECK(app["gl_driver"] == "Panfrost");
        CHECK(app["gl_version"] == "OpenGL ES 3.1 Mesa 22.3.6");
        CHECK(app["gpu_denylisted"] == true);
        REQUIRE(app.contains("gl_identity_prior_run"));
        CHECK(app["gl_identity_prior_run"] == true);
    }
    tm.clear_queue();

    // A hang before any 3D preview this run says nothing about the GPU: the stored
    // identity may be from an older Mesa or another board.
    tm.record_main_loop_hang(92500, {});
    {
        auto snapshot = tm.get_queue_snapshot();
        REQUIRE(snapshot.size() == 1);
        CHECK_FALSE(snapshot[0].contains("gl_renderer"));
        CHECK_FALSE(snapshot[0].contains("gl_version"));
        CHECK_FALSE(snapshot[0].contains("gl_identity_prior_run"));
    }
    tm.clear_queue();

    // This run's recording wins, field for field, over the stored one.
    helix::telemetry_context::set_gl_renderer("V3D 4.2", nullptr);
    tm.record_session();
    auto snapshot = tm.get_queue_snapshot();
    REQUIRE(snapshot.size() == 1);
    const auto& app = snapshot[0]["app"];
    REQUIRE(app.contains("gl_renderer"));
    REQUIRE(app.contains("gpu_denylisted"));
    CHECK(app["gl_renderer"] == "V3D 4.2");
    CHECK_FALSE(app.contains("gl_driver"));
    CHECK_FALSE(app.contains("gl_version"));
    CHECK(app["gpu_denylisted"] == false);
    CHECK_FALSE(app.contains("gl_identity_prior_run"));
}

TEST_CASE_METHOD(TelemetryTestFixture, "A stored GL identity is sanitized when loaded",
                 "[telemetry][gl_renderer][hardware]") {
    ScopedTelemetryScreenContext context;
    auto* cfg = Config::get_instance();
    cfg->set<nlohmann::json>("/display/gl_identity", {{"renderer", "Mali-G52 (host-a.lan)"},
                                                      {"driver", "<script>alert(1)</script>"},
                                                      {"version", std::string(200, 'v')},
                                                      {"denylisted", "yes"}});
    helix::telemetry_context::load_persisted_gl_renderer();
    const auto gl = helix::telemetry_context::prior_run_gl_renderer();
    CHECK(gl.name == "Mali-G52");
    CHECK(gl.driver == "scriptalert1script");
    CHECK(gl.version.size() == 48);
    CHECK_FALSE(gl.denylisted);

    cfg->set<nlohmann::json>("/display/gl_identity", "not an object");
    helix::telemetry_context::load_persisted_gl_renderer();
    CHECK(helix::telemetry_context::prior_run_gl_renderer().name.empty());
}

namespace {

/// A scratch device tree and DRM class dir, removed on destruction.
struct ScratchHardwareTree {
    std::filesystem::path root =
        std::filesystem::temp_directory_path() / ("helix_hw_tree_" + std::to_string(::getpid()));
    ScratchHardwareTree() {
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root / "dt");
        std::filesystem::create_directories(root / "drm" / "renderD128" / "device");
        std::filesystem::create_directories(root / "drivers" / "panfrost");
        std::filesystem::create_symlink(root / "drivers" / "panfrost",
                                        root / "drm" / "renderD128" / "device" / "driver");
    }
    ~ScratchHardwareTree() {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
    void write_dt(const std::filesystem::path& dir, const char* name, const std::string& bytes) {
        std::filesystem::create_directories(dir);
        std::ofstream(dir / name, std::ios::binary) << bytes;
    }
};

} // namespace

TEST_CASE("add_host_hardware_identity reads the device tree and the DRM render node",
          "[telemetry][session][hardware]") {
    using std::string_literals::operator""s;
    ScratchHardwareTree tree;
    tree.write_dt(tree.root / "dt", "model", "Xunlong Orange Pi 4 LTS\0"s);
    tree.write_dt(tree.root / "dt", "compatible", "xunlong,orangepi-4-lts\0rockchip,rk3399\0"s);

    nlohmann::json host;
    helix::add_host_hardware_identity(host, {(tree.root / "dt").string()},
                                      (tree.root / "drm").string());
    REQUIRE(host.contains("board_model"));
    REQUIRE(host.contains("soc"));
    REQUIRE(host.contains("gpu_driver"));
    CHECK(host["board_model"] == "Xunlong Orange Pi 4 LTS");
    CHECK(host["soc"] == "rockchip,rk3399");
    CHECK(host["gpu_driver"] == "panfrost");

    // The second root serves when the first has no tree.
    nlohmann::json fallback;
    helix::add_host_hardware_identity(
        fallback, {(tree.root / "missing").string(), (tree.root / "dt").string()},
        (tree.root / "nodrm").string());
    CHECK(fallback["board_model"] == "Xunlong Orange Pi 4 LTS");
    CHECK(fallback["soc"] == "rockchip,rk3399");
    CHECK_FALSE(fallback.contains("gpu_driver"));

    // A host with neither source reports no field.
    nlohmann::json none;
    helix::add_host_hardware_identity(none, {(tree.root / "missing").string()},
                                      (tree.root / "nodrm").string());
    CHECK(none.empty());

    // A property longer than the read limit is left out, not cut.
    tree.write_dt(tree.root / "dt", "compatible", std::string(5000, 'a'));
    nlohmann::json longer;
    helix::add_host_hardware_identity(longer, {(tree.root / "dt").string()},
                                      (tree.root / "drm").string());
    CHECK_FALSE(longer.contains("soc"));
    CHECK(longer.contains("board_model"));
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "A memory warning at warning or critical names the largest processes",
                 "[telemetry][memory_warning]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    helix::MemoryWarningEvent warning;
    warning.reason = "system_low";
    for (auto level : {helix::MemoryPressureLevel::elevated, helix::MemoryPressureLevel::warning,
                       helix::MemoryPressureLevel::critical}) {
        warning.level = level;
        tm.record_memory_warning(warning);
    }

    auto snapshot = tm.get_queue_snapshot();
    REQUIRE(snapshot.size() == 3);
    CHECK_FALSE(snapshot[0].contains("top_processes"));
    for (size_t i = 1; i < 3; ++i) {
        INFO("level: " << snapshot[i]["level"]);
        // This test process holds resident memory, so there is at least one.
        REQUIRE(snapshot[i].contains("top_processes"));
        const auto& top = snapshot[i]["top_processes"];
        REQUIRE(top.is_array());
        REQUIRE_FALSE(top.empty());
        CHECK(top.size() <= 3);
        for (size_t j = 0; j < top.size(); ++j) {
            CHECK(top[j]["name"].is_string());
            CHECK(top[j]["rss_mb"].is_number_integer());
            if (j > 0) {
                CHECK(top[j - 1]["rss_mb"].get<int64_t>() >= top[j]["rss_mb"].get<int64_t>());
            }
        }
    }
}

// Each row: an event, lines its card must show, and line prefixes a missing or
// wrong-typed field must leave off.
TEST_CASE_METHOD(HelixTestFixture, "Telemetry event cards show only well-typed fields",
                 "[telemetry_data]") {
    struct Row {
        json event;
        std::vector<std::string> shown;
        std::vector<std::string> absent;
    };
    const std::vector<Row> rows = {
        {{{"event", "crash"}, {"timestamp", "T0"}, {"device_id", "abc"}},
         {"Crash Report", "T0", "Device: abc"},
         {}},
        {{{"event", 5}, {"timestamp", 7}, {"device_id", nullptr}}, {"Unknown Event"}, {"Device"}},
        {{{"event", "print_outcome"},
          {"outcome", "ok"},
          {"filament_type", 3},
          {"duration_sec", 42},
          {"nozzle_temp", 215.25},
          {"bed_temp", "60"}},
         {"Outcome: ok", "Duration: 42s",
          "Nozzle: 215.2\xC2\xB0"
          "C"},
         {"Filament", "Bed"}},
        {{{"event", "session"},
          {"app", {{"version", "1.2"}, {"platform", "pi"}, {"display", ""}, {"theme", true}}},
          {"printer", {{"mcu", "stm32"}, {"mcu_count", 2.0}, {"extruder_count", 2}}},
          {"features", json::array({"a", 1, "b"})},
          {"host", {{"arch", "arm"}, {"cpu_cores", 4.0}, {"ram_total_mb", 1024}}}},
         {"Version: 1.2", "Platform: pi | Display: ", "MCU: stm32 | 2 extruders", "Features: a, b",
          "Host: arm, 1024 MB RAM"},
         {"Theme", "Printer:"}},
        {{{"event", "hardware_profile"},
          {"mcus", {{"primary", "rp"}, {"count", 3.0}}},
          {"build_volume", {{"x_mm", 250.9}, {"y_mm", 250}, {"z_mm", "300"}}},
          {"extruders", {{"count", 1}, {"has_heater_bed", true}, {"has_chamber_heater", 1}}},
          {"fans", {{"total", 4.5}}},
          {"steppers", {{"count", "5"}}},
          {"capabilities", {{"has_probe", true}, {"has_x", 1}}},
          {"tools", {{"count", 2.0}}}},
         {"MCU: rp", "Build Volume: 250x250 mm", "1 extruder(s), heated bed", "4 fans",
          "Capabilities: probe"},
         {"Tools"}},
        {{{"event", "panel_usage"},
          {"panel_time_sec", {{"home", 12.7}, {"bad", "x"}}},
          {"panel_visits", {{"bad", nullptr}}}},
         {"Time: home: 12s"},
         {"Visits"}},
        {{{"event", "filament_op"},
          {"backend", "afc"},
          {"op", "tool_change"},
          {"outcome", "failed"},
          {"error_class", "hub"},
          {"duration_bucket", "30-60s"},
          {"during_print", true},
          {"count", 12}},
         {"Filament Operation", "System: afc", "Operation: tool_change", "Outcome: failed",
          "Failure Reason: hub", "Duration: 30-60s", "Times: 12", "During Print: Yes"},
         {}},
        {{{"event", "filament_op"}, {"during_print", 1}}, {"Filament Operation"}, {"During Print"}},
    };
    for (const auto& row : rows) {
        std::vector<std::string> lines;
        for (const auto& line : describe_telemetry_event(row.event)) {
            lines.push_back(line.text);
        }
        CAPTURE(row.event.dump(), lines);
        for (const auto& want : row.shown) {
            CHECK(std::count(lines.begin(), lines.end(), want) == 1);
        }
        for (const auto& prefix : row.absent) {
            CHECK(std::none_of(lines.begin(), lines.end(),
                               [&](const std::string& l) { return l.rfind(prefix, 0) == 0; }));
        }
    }
}

// The fixed classes the outcome events send in place of the printer's words.

namespace {

std::string class_of(const char* text, bool failed, bool ams_fault, bool klippy_down) {
    FailureEvidence e;
    e.text = text;
    e.failed = failed;
    e.filament_system_fault = ams_fault;
    e.klippy_down = klippy_down;
    return failure_class_name(classify_failure(e));
}

} // namespace

TEST_CASE("Failure class: worded faults, then the filament system, keywords and Klipper's state",
          "[telemetry][outcomes]") {
    struct Row {
        const char* text;
        const char* want;
        bool ams_fault = false;
        bool klippy_down = false;
        bool failed = true;
    };
    const Row rows[] = {
        {"Heater extruder not heating at expected rate", "thermal_runaway"},
        {"ADC out of range", "heater"},
        {"MCU 'mcu' shutdown: Timer too close", "mcu_shutdown"},
        {"Lost communication with MCU 'ebb36'", "mcu_shutdown"},
        {"Shutdown due to M112 command", "emergency_stop"},
        {"TMC 'stepper_x' reports error: GSTAT:      00000001 reset=1", "driver"},
        {"No trigger on z after full movement", "homing_probe"},
        {"Move out of range: 251.000 100.000 0.300 [12.400]", "move"},
        {"Unknown command:\"FOO\"", "gcode_error"},
        {"Filament runout", "runout"},
        // The macro error a stuck lane raises is the filament system's; a heater
        // fault during an AMS error is still the heater.
        {"Unknown command:\"AFC_FOO\"", "filament_system", true},
        {"", "filament_system", true},
        {"Heater extruder not heating at expected rate", "thermal_runaway", true},
        // Unworded text falls back to keywords, then Klipper's state.
        {"Filament Sensor runout_sensor: Runout Detected", "runout"},
        {"Probe timed out waiting for response", "timeout"},
        {"Something odd", "klippy_shutdown", false, true},
        {"Something odd", "other"},
        {"", "klippy_shutdown", false, true},
        {"", "unknown"},
        {"", "none", false, false, false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.text, row.ams_fault, row.klippy_down, row.failed);
        CHECK(class_of(row.text, row.failed, row.ams_fault, row.klippy_down) == row.want);
    }
}

// filament_op [telemetry][filament_op]

namespace {} // namespace

TEST_CASE("Filament op error class: the fault's text picks a fixed class",
          "[telemetry][filament_op]") {
    auto cls = [](const char* text) {
        return std::string(filament_op_error_name(classify_filament_op_error(text)));
    };
    CHECK(cls("Lane 2 jammed while loading") == "jam");
    CHECK(cls("Filament stuck at the hub") == "jam");
    CHECK(cls("Hub sensor did not trigger") == "hub");
    CHECK(cls("tool_start sensor not triggered after load") == "toolhead_sensor");
    CHECK(cls("Load timed out waiting for the gate sensor") == "sensor_timeout");
    CHECK(cls("Unit 1 is not responding") == "backend_error");
    CHECK(cls("") == "other");
}

TEST_CASE("screen_locality_for_host reports local only for loopback", "[telemetry][locality]") {
    struct Row {
        const char* host;
        const char* locality;
    };
    const Row rows[] = {
        {"localhost", "local"},
        {"127.0.0.1", "local"},
        {"::1", "local"},
        // TEST-NET-1 (RFC 5737): never assigned to a real interface.
        {"192.0.2.1", "remote"},
        // An unconfigured host is no evidence of co-location; "local" would inflate
        // the statistic this field measures.
        {"", "remote"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.host);
        CHECK(std::strcmp(helix::screen_locality_for_host(row.host), row.locality) == 0);
    }
}
