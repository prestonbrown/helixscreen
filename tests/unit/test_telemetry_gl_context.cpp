// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_telemetry_gl_context.cpp
 * @brief GL renderer, render mode, on-screen and memory context in telemetry
 *
 * What a main_loop_hang, a memory_warning and a session event say about the
 * screen, the GL renderer and memory, so a software-GL 3D preview stall, a
 * page-in stall and a CPU hang can be told apart.
 */

#include "../test_helpers/telemetry_test_fixture.h"
#include "config.h"
#include "display_settings_manager.h"
#include "system/telemetry_manager.h"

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
                 "Session event carries the GL renderer once known, and the render mode",
                 "[telemetry][gl_renderer][session]") {
    ScopedTelemetryScreenContext context;
    ScopedRenderModeSetting setting;
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    DisplaySettingsManager::instance().set_gcode_render_mode(3);
    Config::get_instance()->set<bool>("/display/gpu_3d_blocked", true);
    tm.record_session();
    {
        auto snapshot = tm.get_queue_snapshot();
        REQUIRE(snapshot.size() == 1);
        const auto& app = snapshot[0]["app"];
        CHECK_FALSE(app.contains("gl_renderer"));
        CHECK_FALSE(app.contains("gl_software"));
        CHECK(app["gcode_render_mode"] == "thumbnail");
        CHECK(app["gpu_3d_blocked"] == true);
    }
    tm.clear_queue();

    DisplaySettingsManager::instance().set_gcode_render_mode(1); // also clears the block
    helix::telemetry_context::set_gl_renderer("llvmpipe (LLVM 15.0.6, 128 bits)");
    tm.record_session();
    auto snapshot = tm.get_queue_snapshot();
    REQUIRE(snapshot.size() == 1);
    const auto& app = snapshot[0]["app"];
    REQUIRE(app.contains("gl_renderer"));
    CHECK(app["gl_renderer"] == "llvmpipe");
    CHECK(app["gl_software"] == true);
    CHECK(app["gcode_render_mode"] == "3d");
    CHECK(app["gpu_3d_blocked"] == false);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "A main loop hang carries what is known of the screen, memory and main thread",
                 "[telemetry][gl_renderer][error][2163]") {
    ScopedTelemetryScreenContext context;
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    struct Row {
        const char* name;
        bool full_context; // overlay, GL renderer and memory known
        const char* thread_state;
        const char* wchan;
        nlohmann::json expected;
        std::vector<std::string> absent;
    };
    const Row rows[] = {
        {"everything known",
         true,
         "S",
         "futex_do_wait",
         {{"active_panel", 3},
          {"active_overlay", "print_file_detail"},
          {"gl_renderer", "Mali-G52"},
          {"gl_software", false},
          {"mem_available_mb", 19},
          {"pressure_level", "critical"},
          {"major_faults", 81234},
          {"main_state", "S"},
          {"main_wchan", "futex_do_wait"}},
         {}},
        {"a running main thread", false, "R", "", {{"main_state", "R"}}, {"main_wchan"}},
        {"nothing known",
         false,
         "",
         "",
         {{"active_panel", 0}, {"pressure_level", "none"}},
         {"active_overlay", "gl_renderer", "gl_software", "mem_available_mb", "major_faults",
          "main_state", "main_wchan"}},
    };
    for (const Row& row : rows) {
        DYNAMIC_SECTION(row.name) {
            helix::HangMemoryContext memory;
            helix::telemetry_context::active_panel_int.store(row.full_context ? 3 : 0);
            if (row.full_context) {
                helix::telemetry_context::set_top_overlay("print_file_detail");
                helix::telemetry_context::set_gl_renderer("Mali-G52 (Panfrost)");
                memory.mem_available_mb = 19;
                memory.pressure = helix::MemoryPressureLevel::critical;
                memory.major_faults = 81234;
            }
            helix::HangThreadState thread;
            thread.state = row.thread_state;
            thread.wchan = row.wchan;
            tm.record_main_loop_hang(92500, memory, thread);
            // The "ui" category is rate-limited like any other.
            tm.record_main_loop_hang(60000, {});

            auto snapshot = tm.get_queue_snapshot();
            REQUIRE(snapshot.size() == 1);
            const auto& e = snapshot[0];
            CHECK(e["event"] == "error_encountered");
            CHECK(e["category"] == "ui");
            CHECK(e["code"] == "main_loop_hang");
            CHECK(e["context"] == "stalled_92s");
            for (const auto& [key, value] : row.expected.items()) {
                INFO("field: " << key);
                REQUIRE(e.contains(key));
                CHECK(e[key] == value);
            }
            for (const auto& key : row.absent) {
                INFO("field: " << key);
                CHECK_FALSE(e.contains(key));
            }
        }
    }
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
