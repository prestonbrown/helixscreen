// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "macro_manager.h"
#include "moonraker_api.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "signal_macro_names.h"

#include <algorithm>
#include <optional>

#include "../catch_amalgamated.hpp"

using namespace helix;

class MacroManagerTestFixture {
  public:
    MacroManagerTestFixture() : state_(), api_(client_, state_), manager_(api_, hardware_) {}

    void set_helix_macros_installed() {
        // Simulate printer with the current Helix macro pack installed
        json objects = json::array(
            {"gcode_macro HELIX_READY", "gcode_macro HELIX_ENDED", "gcode_macro HELIX_RESET",
             "gcode_macro HELIX_START_PRINT", "gcode_macro HELIX_CLEAN_NOZZLE",
             "gcode_macro HELIX_BED_MESH_IF_NEEDED", "gcode_macro HELIX_UNLOAD_FILAMENT",
             "gcode_macro _HELIX_STATE", "gcode_macro _HELIX_PLAN",
             "gcode_macro HELIX_MATERIAL_OFFSET", "gcode_macro _HELIX_MATERIAL_PA",
             "gcode_macro _HELIX_MATERIAL_PA_LANE", "bed_mesh"});
        hardware_.parse_objects(objects);
    }

  protected:
    MoonrakerClientMock client_;
    PrinterState state_;
    MoonrakerAPI api_;
    PrinterDiscovery hardware_;
    MacroManager manager_;
};

TEST_CASE_METHOD(MacroManagerTestFixture,
                 "MacroManager - the status follows the macro names found on the printer",
                 "[config][status][content]") {
    // The hidden pack of the current version, less the three macros that mark 2.3.0 to 2.5.0.
    const std::vector<const char*> base = {
        "_HELIX_STATE",       "_HELIX_READY",          "HELIX_START_PRINT",
        "HELIX_CLEAN_NOZZLE", "HELIX_UNLOAD_FILAMENT", "HELIX_BED_MESH_IF_NEEDED",
        "_HELIX_PLAN"};
    const auto with = [&](std::vector<const char*> extra) {
        extra.insert(extra.end(), base.begin(), base.end());
        return extra;
    };
    using Status = MacroInstallStatus;
    const struct {
        const char* name;
        std::vector<const char*> macros; // none: no objects list consumed yet
        Status status;
    } rows[] = {
        // Absence before any objects list is not an observation: nothing to offer.
        {"before discovery", {}, Status::UNKNOWN},
        {"a printer without the pack", {"START_PRINT", "CLEAN_NOZZLE"}, Status::NOT_INSTALLED},
        {"2.0.0, before unload",
         {"HELIX_READY", "HELIX_START_PRINT", "HELIX_CLEAN_NOZZLE", "HELIX_BED_MESH_IF_NEEDED",
          "_HELIX_STATE"},
         Status::OUTDATED},
        {"before material offsets", base, Status::OUTDATED},
        {"2.3.0", with({"HELIX_MATERIAL_OFFSET"}), Status::OUTDATED},
        {"2.4.0, without the lane table", with({"HELIX_MATERIAL_OFFSET", "_HELIX_MATERIAL_PA"}),
         Status::OUTDATED},
        {"current, hidden names",
         with({"HELIX_MATERIAL_OFFSET", "_HELIX_MATERIAL_PA", "_HELIX_MATERIAL_PA_LANE"}),
         Status::INSTALLED},
        {"current, with the forwarders",
         with({"HELIX_MATERIAL_OFFSET", "_HELIX_MATERIAL_PA", "_HELIX_MATERIAL_PA_LANE",
               "HELIX_READY"}),
         Status::INSTALLED},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        hardware_ = PrinterDiscovery{};
        if (!row.macros.empty()) {
            json objects = json::array({"bed_mesh"});
            for (const char* macro : row.macros) {
                objects.push_back(std::string("gcode_macro ") + macro);
            }
            hardware_.parse_objects(objects);
        }
        CHECK(manager_.get_status() == row.status);
        CHECK(MacroManager::evaluate_status(hardware_) == row.status);
        if (row.status == Status::INSTALLED || row.status == Status::NOT_INSTALLED) {
            CHECK(manager_.is_installed() == (row.status == Status::INSTALLED));
        }
    }
}

// Macro Content Tests

TEST_CASE("MacroManager - a [save_variables] section for the material offsets",
          "[config][content][material_zoffset]") {
    using M = MacroManager;
    CHECK(M::save_variables_block("/home/pi/printer_data/config/printer.cfg") ==
          "[save_variables]\nfilename: /home/pi/printer_data/config/helix_variables.cfg\n");
    CHECK(M::save_variables_block("printer.cfg").empty());
    CHECK(M::save_variables_block("").empty());

    const std::string block = M::save_variables_block("/usr/data/printer_data/config/printer.cfg");
    const std::string pack = "[gcode_macro A]\ngcode:\n  M117";
    const std::string staged = M::with_save_variables(pack, block);
    REQUIRE(staged.rfind(pack + "\n", 0) == 0);
    CHECK(staged.find(block) != std::string::npos);
    CHECK(M::with_save_variables(pack, "") == pack);

    // An update keeps the section the installed file carries, whatever its path.
    CHECK(M::find_save_variables(staged) == block);
    CHECK(M::find_save_variables("[save_variables]\nfilename = ~/vars.cfg\n[gcode_macro X]\n") ==
          "[save_variables]\nfilename: ~/vars.cfg\n");
    CHECK(M::find_save_variables(pack).empty());
    CHECK(M::find_save_variables("[gcode_macro X]\nfilename: nope\n").empty());
}

TEST_CASE_METHOD(MacroManagerTestFixture,
                 "upload_file_with_name - an empty path is the root, an empty or traversing name "
                 "is refused",
                 "[config][install][upload][validation]") {
    // No HTTP base URL is configured: anything that clears validation stops at CONNECTION_LOST.
    constexpr auto Sent = MoonrakerErrorType::CONNECTION_LOST;
    constexpr auto Refused = MoonrakerErrorType::VALIDATION_ERROR;
    const struct {
        const char *path, *file;
        MoonrakerErrorType outcome;
    } rows[] = {
        {"", "helix_macros.cfg", Sent},
        {"", "", Refused},
        {"", "../../etc/passwd", Refused}, // used verbatim in the form
        {"../../etc", "passwd", Refused},
    };
    for (const auto& row : rows) {
        CAPTURE(row.path, row.file);
        std::optional<MoonrakerError> error;
        api_.transfers().upload_file_with_name("config", row.path, row.file, "content", nullptr,
                                               [&](const MoonrakerError& err) { error = err; });
        REQUIRE(error.has_value());
        CHECK(error->method == "upload_file");
        CHECK(error->type == row.outcome);
    }
    // A download refuses a traversing path before it looks for a server
    std::optional<MoonrakerError> refused;
    api_.transfers().download_file("config", "../../etc/passwd", nullptr,
                                   [&](const MoonrakerError& err) { refused = err; });
    REQUIRE(refused.has_value());
    CHECK(refused->type == Refused);
}

// Staging Flow via the Mock File API
//
// The mock transfer API keeps an in-memory config root (set_config_files):
// downloads read it, uploads write it. install_files() chains upload ->
// printer.cfg backup -> include splice, crossing the UpdateQueue between
// steps, so these cases run on the LVGL test base (queue init + drain) and
// assert on what actually landed in the config root.

namespace {

const char* kPrinterCfg = "[stepper_x]\nstep_pin: PF0\n[extruder]\nnozzle_diameter: 0.4\n";

class MacroStageFixture : public LVGLTestFixture {
  public:
    MacroStageFixture() {
        api_.set_config_files({{"printer.cfg", kPrinterCfg}});
    }

    ~MacroStageFixture() override {
        helix::ui::UpdateQueue::instance().drain();
    }

    // A drained step can queue the next one; pump until quiet.
    void settle() {
        helix::ui::UpdateQueue::instance().drain_until_empty(12);
    }

    std::map<std::string, std::string> config_files() {
        return api_.transfers_mock().get_config_files();
    }

    size_t backup_count() {
        size_t n = 0;
        for (const auto& [name, _] : config_files()) {
            if (name.rfind("printer.cfg.helixbak-", 0) == 0) {
                ++n;
            }
        }
        return n;
    }

  protected:
    MoonrakerClientMock client_;
    PrinterState state_;
    MoonrakerAPIMock api_{client_, state_};
    PrinterDiscovery hardware_;
    MacroManager manager_{api_, hardware_};
};

} // namespace

// Real-transfer fixture: the REAL MoonrakerFileTransferAPI over a mock
// client with no HTTP server, on the LVGL base so the queued error
// continuation can drain. This is the fixture the CONNECTION_LOST-vs-
// VALIDATION_ERROR contract below depends on - the mock transfer API
// succeeds unconditionally and could never express it.
class MacroUploadFixture : public LVGLTestFixture {
  public:
    ~MacroUploadFixture() override {
        helix::ui::UpdateQueue::instance().drain();
    }

    void settle() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

  protected:
    MoonrakerClientMock client_;
    PrinterState state_;
    MoonrakerAPI api_{client_, state_};
    PrinterDiscovery hardware_;
    MacroManager manager_{api_, hardware_};
};

TEST_CASE_METHOD(MacroUploadFixture,
                 "MacroManager - update stops when the installed file cannot be read",
                 "[config][install][timelapse]") {
    hardware_.parse_objects(
        json::array({"gcode_macro HELIX_READY", "gcode_macro HELIX_START_PRINT",
                     "gcode_macro HELIX_CLEAN_NOZZLE", "gcode_macro HELIX_BED_MESH_IF_NEEDED",
                     "gcode_macro HELIX_UNLOAD_FILAMENT"}));

    bool success_called = false;
    std::optional<MoonrakerError> error;

    manager_.update_files([&]() { success_called = true; },
                          [&](const MoonrakerError& err) { error = err; });
    settle();

    REQUIRE_FALSE(success_called);
    REQUIRE(error.has_value());
    // It reads helix_macros.cfg first, so a regeneration never drops what that file carries.
    CHECK(error->method == "download_file");
    CHECK(error->type == MoonrakerErrorType::CONNECTION_LOST);
    CHECK_FALSE(error->message.empty());
}

TEST_CASE_METHOD(MacroUploadFixture, "MacroManager - a failed install upload reaches on_error",
                 "[config][install]") {
    hardware_.parse_objects(json::array({"gcode_macro START_PRINT", "bed_mesh"}));

    bool success_called = false;
    std::optional<MoonrakerError> error;
    manager_.install_files([&] { success_called = true; },
                           [&](const MoonrakerError& err) { error = err; });
    settle();

    REQUIRE_FALSE(success_called);
    REQUIRE(error.has_value());
    CHECK(error->method == "upload_file");
    CHECK(error->type == MoonrakerErrorType::CONNECTION_LOST);
}

TEST_CASE_METHOD(MacroStageFixture, "install_files writes no include and no backup when one exists",
                 "[config][install][1271]") {
    const std::string with_include = std::string("[include helix_macros.cfg]\n") + kPrinterCfg;
    api_.set_config_files({{"printer.cfg", with_include}});

    bool staged = false;
    std::optional<MoonrakerError> error;
    manager_.install_files([&] { staged = true; }, [&](const MoonrakerError& err) { error = err; });
    settle();

    REQUIRE_FALSE(error.has_value());
    REQUIRE(staged);
    CHECK(api_.get_uploaded_config("printer.cfg").value_or("") == with_include);
    CHECK(backup_count() == 0);
}

TEST_CASE_METHOD(MacroStageFixture, "update_files keeps the signal names the printer has",
                 "[config][install]") {
    SECTION("visible names keep working through forwarders") {
        hardware_.parse_objects(
            json::array({"gcode_macro HELIX_READY", "gcode_macro HELIX_START_PRINT"}));

        manager_.update_files([] {}, [](const MoonrakerError&) {});
        settle();

        auto macros = api_.get_uploaded_config("helix_macros.cfg");
        REQUIRE(macros.has_value());
        CHECK(macros->find("[gcode_macro _HELIX_READY]") != std::string::npos);
        CHECK(macros->find(signal_macros::alias_block({"HELIX_READY"})) != std::string::npos);
        // No installed pack had a timelapse include, so none is added.
        CHECK_FALSE(MacroManager::has_timelapse_include(*macros));
    }

    SECTION("hidden names stay hidden") {
        hardware_.parse_objects(
            json::array({"gcode_macro _HELIX_READY", "gcode_macro HELIX_UNLOAD_FILAMENT"}));

        manager_.update_files([] {}, [](const MoonrakerError&) {});
        settle();

        auto macros = api_.get_uploaded_config("helix_macros.cfg");
        REQUIRE(macros.has_value());
        CHECK(macros->find("[gcode_macro _HELIX_READY]") != std::string::npos);
        CHECK(macros->find("[gcode_macro HELIX_READY]") == std::string::npos);
    }
}

// The mock's transfer API completes synchronously on the calling thread, so
// the ONLY thing that can delay the continuation is the main-thread hop. If
// that hop is dropped, these callbacks run inline and the first CHECK fails.
TEST_CASE_METHOD(MacroStageFixture,
                 "staging and restart completions land via the main-thread queue",
                 "[config][install][1271][threading]") {
    hardware_.parse_objects(json::array({"gcode_macro START_PRINT", "bed_mesh"}));

    SECTION("install_files") {
        bool staged = false;
        manager_.install_files([&] { staged = true; }, [](const MoonrakerError&) {});
        CHECK_FALSE(staged); // still queued
        settle();
        CHECK(staged);
    }

    SECTION("update_files") {
        bool staged = false;
        manager_.update_files([&] { staged = true; }, [](const MoonrakerError&) {});
        CHECK_FALSE(staged);
        settle();
        CHECK(staged);
    }

    SECTION("install_files with the include already present") {
        // The fast path: download finds the include, skips backup and splice.
        // Its completion fires from the download callback, which runs INSIDE
        // the first drain (as the second hop of the chain) - so the wrap is
        // pinned by drain granularity: one pass may run the download, but the
        // completion must land on a LATER pass, not inline inside it.
        api_.set_config_files(
            {{"printer.cfg", std::string("[include helix_macros.cfg]\n") + kPrinterCfg}});
        bool staged = false;
        manager_.install_files([&] { staged = true; }, [](const MoonrakerError&) {});
        CHECK_FALSE(staged);
        helix::ui::UpdateQueue::instance().drain(); // runs the upload + download hops
        CHECK_FALSE(staged);                        // the completion itself must still be queued
        settle();
        CHECK(staged);
        CHECK(backup_count() == 0); // the fast path rewrites nothing
    }

    SECTION("request_restart") {
        bool done = false;
        manager_.request_restart([&] { done = true; }, [](const MoonrakerError&) {});
        CHECK_FALSE(done);
        settle();
        CHECK(done);
    }
}

// helix_skips.cfg staging

namespace {

using helix::skip_wrappers::Op;

const std::vector<Op> kVoronOps = {Op::BedMesh, Op::Qgl};

std::string first_line(const std::string& text) {
    return text.substr(0, text.find('\n'));
}

} // namespace

TEST_CASE_METHOD(MacroStageFixture,
                 "install_files stages helix_skips.cfg with its include on the first line",
                 "[config][install][skip_wrappers]") {
    hardware_.parse_objects(json::array({"gcode_macro START_PRINT", "bed_mesh"}));
    hardware_.set_skip_wrappers(kVoronOps, {});

    bool staged = false;
    std::optional<MoonrakerError> error;
    manager_.install_files([&] { staged = true; }, [&](const MoonrakerError& err) { error = err; });
    settle();

    REQUIRE_FALSE(error.has_value());
    REQUIRE(staged);
    CHECK(api_.get_uploaded_config("helix_skips.cfg").value_or("") ==
          helix::skip_wrappers::generate(kVoronOps));
    const std::string cfg = api_.get_uploaded_config("printer.cfg").value_or("");
    CHECK(first_line(cfg) == "[include helix_skips.cfg]");
    CHECK(cfg.find("[include helix_macros.cfg]") != std::string::npos);
    CHECK(cfg.find("[stepper_x]") != std::string::npos);
    CHECK(backup_count() == 1); // both includes in one edit, one backup
}

TEST_CASE_METHOD(MacroStageFixture, "update_files adds the skips to an install that predates them",
                 "[config][install][skip_wrappers]") {
    const std::string with_include = std::string("[include helix_macros.cfg]\n") + kPrinterCfg;
    api_.set_config_files({{"printer.cfg", with_include}});
    hardware_.parse_objects(json::array({"gcode_macro HELIX_READY", "bed_mesh"}));
    hardware_.set_skip_wrappers(kVoronOps, {});

    bool staged = false;
    manager_.update_files([&] { staged = true; }, [](const MoonrakerError&) {});
    settle();

    REQUIRE(staged);
    CHECK(api_.get_uploaded_config("helix_skips.cfg").value_or("") ==
          helix::skip_wrappers::generate(kVoronOps));
    const std::string cfg = api_.get_uploaded_config("printer.cfg").value_or("");
    CHECK(cfg == "[include helix_skips.cfg]\n" + with_include);
    CHECK(backup_count() == 1);
}

TEST_CASE_METHOD(MacroStageFixture, "uninstall takes our includes out and empties the files",
                 "[config][install][skip_wrappers]") {
    std::string before =
        std::string("[include helix_skips.cfg]\n[include helix_macros.cfg]\n") + kPrinterCfg;
    std::string after = kPrinterCfg;
    std::map<std::string, std::string> files = {{"helix_macros.cfg", "m"},
                                                {"helix_skips.cfg", "s"}};

    SECTION("both includes go") {}
    SECTION("only our lines go, every other byte stays") {
        // A comment glued to the bracket, a space before it, "./", a commented-out line, the
        // user's own include and a missing final newline.
        const std::string theirs =
            "# [include helix_macros.cfg]\n[include my_macros.cfg]\r\n[stepper_x]\nstep_pin: PB1";
        before = "[include helix_macros.cfg]# note\n[include helix_macros.cfg] # note\n" + theirs +
                 "\n[include ./helix_skips.cfg]\n";
        after = theirs + "\n";
    }
    SECTION("a missing helix_skips.cfg is not created") {
        before = std::string("[include helix_macros.cfg]\n") + kPrinterCfg;
        files.erase("helix_skips.cfg");
    }
    SECTION("an include left in another file still has a file to load") {
        files["extras/other.cfg"] = "[include helix_macros.cfg]\n";
    }

    files["printer.cfg"] = before;
    api_.set_config_files(files);

    bool done = false;
    std::optional<MoonrakerError> error;
    manager_.uninstall([&] { done = true; }, [&](const MoonrakerError& err) { error = err; });
    settle();

    REQUIRE_FALSE(error.has_value());
    REQUIRE(done);
    CHECK(api_.get_uploaded_config("printer.cfg").value_or("") == after);
    CHECK(backup_count() == 1);
    CHECK(api_.get_uploaded_config("helix_macros.cfg").value_or("") == helix::kRemovedFileText);
    CHECK(api_.get_uploaded_config("helix_skips.cfg").has_value() ==
          files.count("helix_skips.cfg"));
    if (files.count("helix_skips.cfg")) {
        CHECK(api_.get_uploaded_config("helix_skips.cfg").value() == helix::kRemovedFileText);
    }
    CHECK(api_.files_mock().deleted_files().empty());
    if (files.count("extras/other.cfg")) {
        CHECK(api_.get_uploaded_config("extras/other.cfg").value() ==
              "[include helix_macros.cfg]\n");
    }
}

TEST_CASE_METHOD(MacroStageFixture, "uninstall changes nothing when the printer.cfg backup fails",
                 "[config][install][skip_wrappers]") {
    const std::string with_include = std::string("[include helix_macros.cfg]\n") + kPrinterCfg;
    api_.set_config_files(
        {{"printer.cfg", with_include}, {"helix_macros.cfg", "m"}, {"helix_skips.cfg", "s"}});
    api_.transfers_mock().fail_uploads_named("printer.cfg.helixbak-");

    bool done = false;
    std::optional<MoonrakerError> error;
    manager_.uninstall([&] { done = true; }, [&](const MoonrakerError& err) { error = err; });
    settle();

    CHECK(error.has_value());
    CHECK_FALSE(done);
    CHECK(api_.get_uploaded_config("printer.cfg").value_or("") == with_include);
    CHECK(api_.get_uploaded_config("helix_macros.cfg").value_or("") == "m");
    CHECK(api_.get_uploaded_config("helix_skips.cfg").value_or("") == "s");
}

TEST_CASE_METHOD(MacroStageFixture, "install after an uninstall writes the full files again",
                 "[config][install][skip_wrappers]") {
    api_.set_config_files(
        {{"printer.cfg", std::string("[include helix_macros.cfg]\n") + kPrinterCfg},
         {"helix_macros.cfg", "m"}});
    hardware_.parse_objects(json::array({"gcode_macro HELIX_READY", "bed_mesh"}));

    manager_.uninstall([] {}, [](const MoonrakerError&) {});
    settle();
    REQUIRE(api_.get_uploaded_config("helix_macros.cfg").value_or("") == helix::kRemovedFileText);
    REQUIRE(api_.get_uploaded_config("printer.cfg").value_or("").find("helix_macros.cfg") ==
            std::string::npos);

    // After the restart the printer reports no macros; an update has nothing to refresh.
    hardware_.parse_objects(json::array({"bed_mesh"}));
    CHECK(manager_.get_status() == MacroInstallStatus::NOT_INSTALLED);
    std::optional<MoonrakerError> update_error;
    manager_.update_files([] {}, [&](const MoonrakerError& err) { update_error = err; });
    settle();
    CHECK(update_error.has_value());
    CHECK(api_.get_uploaded_config("helix_macros.cfg").value_or("") == helix::kRemovedFileText);

    bool installed = false;
    manager_.install_files([&] { installed = true; }, [](const MoonrakerError&) {});
    settle();
    REQUIRE(installed);
    const std::string macros = api_.get_uploaded_config("helix_macros.cfg").value_or("");
    CHECK(macros.find("[gcode_macro HELIX_CLEAN_NOZZLE]") != std::string::npos);
    CHECK(macros.find(helix::kRemovedFileText) == std::string::npos);
    CHECK(api_.get_uploaded_config("printer.cfg").value_or("").find("[include helix_macros.cfg]") !=
          std::string::npos);
}

TEST_CASE_METHOD(MacroManagerTestFixture,
                 "MacroManager - a wrappable step without its wrapper reads as OUTDATED",
                 "[config][status][skip_wrappers]") {
    set_helix_macros_installed();
    REQUIRE(manager_.get_status() == MacroInstallStatus::INSTALLED);

    hardware_.set_skip_wrappers(kVoronOps, {});
    CHECK(manager_.get_status() == MacroInstallStatus::OUTDATED);

    hardware_.set_skip_wrappers(kVoronOps, {Op::BedMesh});
    CHECK(manager_.get_status() == MacroInstallStatus::OUTDATED);

    hardware_.set_skip_wrappers(kVoronOps, kVoronOps);
    CHECK(manager_.get_status() == MacroInstallStatus::INSTALLED);
}

// moonraker-timelapse's macros through helix_macros.cfg

namespace {
constexpr const char* kTimelapseRepo = "/home/biqu/moonraker-timelapse";
constexpr const char* kTimelapseLine =
    "[include /home/biqu/moonraker-timelapse/klipper_macro/timelapse.cf[g]]";
} // namespace

TEST_CASE_METHOD(MacroStageFixture,
                 "include_timelapse_macros adds the line to helix_macros.cfg only",
                 "[config][install][timelapse]") {
    const std::string pack = "# helix_macros v2.0.0\n[gcode_macro HELIX_READY]\ngcode:\n";
    const std::string printer_cfg = std::string("[include helix_macros.cfg]\n") + kPrinterCfg;
    api_.set_config_files({{"printer.cfg", printer_cfg}, {"helix_macros.cfg", pack}});

    bool done = false;
    std::optional<MoonrakerError> error;
    manager_.include_timelapse_macros(
        kTimelapseRepo, [&] { done = true; }, [&](const MoonrakerError& err) { error = err; });
    settle();

    REQUIRE_FALSE(error.has_value());
    REQUIRE(done);
    const std::string staged = api_.get_uploaded_config("helix_macros.cfg").value_or("");
    CHECK(staged == MacroManager::with_timelapse_include(pack, kTimelapseLine));
    CHECK(api_.get_uploaded_config("printer.cfg").value_or("") == printer_cfg);
    CHECK(backup_count() == 0);

    SECTION("a second run writes nothing new") {
        done = false;
        manager_.include_timelapse_macros(
            kTimelapseRepo, [&] { done = true; }, [](const MoonrakerError&) {});
        settle();
        CHECK(done);
        CHECK(api_.get_uploaded_config("helix_macros.cfg").value_or("") == staged);
    }
    SECTION("update_files keeps it in the regenerated pack") {
        hardware_.parse_objects(json::array({"gcode_macro HELIX_READY", "bed_mesh"}));
        bool updated = false;
        manager_.update_files([&] { updated = true; }, [](const MoonrakerError&) {});
        settle();
        REQUIRE(updated);
        const std::string regenerated = api_.get_uploaded_config("helix_macros.cfg").value_or("");
        CHECK(regenerated.find("[gcode_macro HELIX_CLEAN_NOZZLE]") != std::string::npos);
        CHECK(MacroManager::find_timelapse_include(regenerated) == kTimelapseLine);
    }
    SECTION("uninstall empties the file, include and all") {
        manager_.uninstall([] {}, [](const MoonrakerError&) {});
        settle();
        const std::string left = api_.get_uploaded_config("helix_macros.cfg").value_or("");
        CHECK(left == helix::kRemovedFileText);
        CHECK(MacroManager::find_timelapse_include(left).empty());
    }
}

TEST_CASE_METHOD(MacroStageFixture, "include_timelapse_macros fails without a helix_macros.cfg",
                 "[config][install][timelapse]") {
    bool done = false;
    std::optional<MoonrakerError> error;
    manager_.include_timelapse_macros(
        kTimelapseRepo, [&] { done = true; }, [&](const MoonrakerError& err) { error = err; });
    settle();
    CHECK_FALSE(done);
    REQUIRE(error.has_value());
    CHECK(error->type == MoonrakerErrorType::FILE_NOT_FOUND);
    CHECK_FALSE(api_.get_uploaded_config("helix_macros.cfg").has_value());
}
