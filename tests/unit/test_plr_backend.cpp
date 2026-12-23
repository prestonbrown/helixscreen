// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// include/plr_backend.h. The safety invariant: a Creality resume needs a completed probe, which
// plr_build_plan() enforces.

#include "plr_backend.h"
#include "printer_discovery.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::PlrBackendType;
using helix::PlrCapabilitySignals;
using helix::PlrDetectResult;
using helix::PlrRecoveryPlan;
using json = nlohmann::json;

namespace {

/// A probe that ran and confirmed both halves — the only state that may
/// authorize a Creality resume.
PlrDetectResult confirmed_detect() {
    PlrDetectResult r;
    r.completed = true;
    r.file_state = true;
    r.eeprom_state = true;
    return r;
}

} // namespace

TEST_CASE("plr_select_backend: the precedence table", "[plr][backend]") {
    using helix::PlrPluginBackend;
    using helix::PluginFeatureState;
    constexpr auto ready = PluginFeatureState::Ready;
    constexpr auto generic = PlrPluginBackend::Generic;
    struct Row {
        const char* name;
        PlrCapabilitySignals caps;
        PlrBackendType expected;
    };
    const Row rows[] = {
        {"no markers", {}, PlrBackendType::NONE},
        {"power_loss field", {.probe_capable = true}, PlrBackendType::CREALITY},
        {"pl_env_valid", {.snapshot_valid = true}, PlrBackendType::SNAPMAKER},
        {"snapshot beats probe",
         {.snapshot_valid = true, .probe_capable = true},
         PlrBackendType::SNAPMAKER},
        {"qidi macro and flag",
         {.resume_macro = true, .interrupted_flag = true},
         PlrBackendType::QIDI},
        // save_variables entries are user-writable on any Klipper
        {"flag without the macro", {.interrupted_flag = true}, PlrBackendType::NONE},
        {"macro without the flag", {.resume_macro = true}, PlrBackendType::NONE},
        {"snapshot beats qidi",
         {.snapshot_valid = true, .resume_macro = true, .interrupted_flag = true},
         PlrBackendType::SNAPMAKER},
        {"qidi beats probe",
         {.probe_capable = true, .resume_macro = true, .interrupted_flag = true},
         PlrBackendType::QIDI},
        {"snapshot beats the plugin",
         {.snapshot_valid = true,
          .resume_macro = true,
          .interrupted_flag = true,
          .plugin_backend = PlrPluginBackend::QidiPrintState,
          .plugin_offer_available = true,
          .plr_feature = ready},
         PlrBackendType::SNAPMAKER},
        {"print_state adapter beats the legacy macros",
         {.resume_macro = true,
          .interrupted_flag = true,
          .plugin_backend = PlrPluginBackend::QidiPrintState,
          .plr_feature = ready},
         PlrBackendType::GENERIC},
        {"legacy macros without an adapter",
         {.resume_macro = true, .interrupted_flag = true, .plr_feature = ready},
         PlrBackendType::QIDI},
        {"creality beats the plugin",
         {.probe_capable = true,
          .plugin_backend = generic,
          .plugin_offer_available = true,
          .plr_feature = ready},
         PlrBackendType::CREALITY},
        {"qidi beats the generic plugin",
         {.resume_macro = true,
          .interrupted_flag = true,
          .plugin_backend = generic,
          .plugin_offer_available = true,
          .plr_feature = ready},
         PlrBackendType::QIDI},
        {"plugin",
         {.plugin_backend = generic, .plugin_offer_available = true, .plr_feature = ready},
         PlrBackendType::GENERIC},
        {"plugin names no backend", {.plr_feature = ready}, PlrBackendType::NONE},
        {"feature absent",
         {.plugin_backend = generic, .plugin_offer_available = true},
         PlrBackendType::NONE},
        {"feature disabled",
         {.plugin_backend = generic,
          .plugin_offer_available = true,
          .plr_feature = PluginFeatureState::Disabled},
         PlrBackendType::NONE},
        {"adapter with the feature absent",
         {.resume_macro = true,
          .interrupted_flag = true,
          .plugin_backend = PlrPluginBackend::QidiPrintState,
          .plugin_offer_available = true},
         PlrBackendType::QIDI},
        // the firmware's own prompt displaces only the plugin's generic recovery
        {"firmware prompt",
         {.plugin_backend = generic,
          .plugin_offer_available = true,
          .plr_feature = ready,
          .firmware_prompts_recovery = true},
         PlrBackendType::FIRMWARE_PROMPT},
        // switched off, the firmware saves no record and never prompts
        {"firmware prompt switched off",
         {.plugin_backend = generic,
          .plugin_offer_available = true,
          .plr_feature = ready,
          .firmware_prompts_recovery = true,
          .firmware_restore_saving = false},
         PlrBackendType::GENERIC},
        {"snapshot beats the firmware prompt",
         {.snapshot_valid = true, .firmware_prompts_recovery = true},
         PlrBackendType::SNAPMAKER},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(helix::plr_select_backend(row.caps) == row.expected);
    }
}

TEST_CASE("plr_probe_recovery_available: only a completed probe with both states",
          "[plr][backend][creality]") {
    // Without the EEPROM snapshot, ISCONTINUEPRINT=1 restarts the print from the beginning.
    struct Row {
        bool completed, file_state, eeprom_state, expected;
    };
    const Row rows[] = {{true, true, true, true},
                        {true, true, false, false},
                        {true, false, true, false},
                        {true, false, false, false},
                        {false, true, true, false}};
    for (const auto& row : rows) {
        CAPTURE(row.completed, row.file_state, row.eeprom_state);
        PlrDetectResult r;
        r.completed = row.completed;
        r.file_state = row.file_state;
        r.eeprom_state = row.eeprom_state;
        CHECK(helix::plr_probe_recovery_available(r) == row.expected);
    }
}

TEST_CASE("plr_parse_check_continue_response: only two booleans complete the probe",
          "[plr][backend][creality]") {
    struct Row {
        const char* reply;
        bool completed, file_state, eeprom_state;
    };
    const Row rows[] = {
        // a live idle K1C
        {R"({"result":{"file_state":false,"eeprom_state":false}})", true, false, false},
        {R"({"result":{"file_state":true,"eeprom_state":true}})", true, true, true},
        {R"({"error":{"message":"Unknown method"}})", false, false, false},
        {R"({"result":{"file_state":"true","eeprom_state":1}})", false, false, false},
        {R"({"result":{"file_state":true}})", false, false, false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.reply);
        PlrDetectResult r;
        CHECK(helix::plr_parse_check_continue_response(json::parse(row.reply), r) == row.completed);
        CHECK(r.completed == row.completed);
        if (row.completed) {
            CHECK(r.file_state == row.file_state);
            CHECK(r.eeprom_state == row.eeprom_state);
        }
    }
}

TEST_CASE("plr_build_plan: each passive backend's actions, with no probe", "[plr][backend]") {
    struct Row {
        PlrBackendType backend;
        std::string resume_gcode, discard_gcode, resume_rpc, discard_rpc;
        bool resume, discard;
    };
    const Row rows[] = {
        {PlrBackendType::SNAPMAKER, "SDCARD_PRINT_PL_RESTORE", "SDCARD_PRINT_PL_CLEAR_ENV", "", "",
         true, true},
        {PlrBackendType::QIDI, "RESUME_INTERRUPTED", "CLEAR_LAST_FILE", "", "", true, true},
        // the plugin's guided resume, never a gcode
        {PlrBackendType::GENERIC, "", "", std::string(helix::kPlrPlanRpc),
         std::string(helix::kPlrDiscardRpc), true, true},
        {PlrBackendType::NONE, "", "", "", "", false, false},
    };
    for (const auto& row : rows) {
        for (const char* file : {"benchy.gcode", ""}) {
            CAPTURE(static_cast<int>(row.backend), file);
            const PlrRecoveryPlan plan =
                helix::plr_build_plan(row.backend, file, PlrDetectResult{});
            CHECK(plan.backend == row.backend);
            CHECK(plan.recovery_file == file);
            CHECK(plan.resume_gcode == row.resume_gcode);
            CHECK(plan.discard_gcode == row.discard_gcode);
            CHECK(plan.resume_rpc == row.resume_rpc);
            CHECK(plan.discard_rpc_method == row.discard_rpc);
            CHECK(plan.resume_allowed() == row.resume);
            CHECK(plan.discard_available() == row.discard);
        }
    }
    CHECK(helix::plr_build_plan(PlrBackendType::CREALITY, "a.gcode", confirmed_detect())
              .resume_rpc.empty());
}

TEST_CASE("plr_build_plan: CREALITY resumes only a confirmed probe and a safe name",
          "[plr][backend][creality]") {
    // The probe sets print_stats.power_loss=1, which the stock homing macro reads to lift Z
    // clear of the part. Resuming without it homes X/Y through the part.
    PlrDetectResult half = confirmed_detect();
    half.eeprom_state = false;
    PlrDetectResult other_half = confirmed_detect();
    other_half.file_state = false;
    const PlrDetectResult never;
    struct Row {
        const char* file;
        PlrDetectResult detect;
        const char* sent_name; // nullptr: no resume offered
    };
    const Row rows[] = {
        {"benchy.gcode", never, nullptr},
        {"benchy.gcode", half, nullptr},
        {"benchy.gcode", other_half, nullptr},
        {"", confirmed_detect(), nullptr},
        {"a.gcode\nM112", confirmed_detect(), nullptr},
        {"benchy.gcode", confirmed_detect(), "benchy.gcode"},
        // Klipper splits parameters with shlex, so the name is quoted
        {"my part v2.gcode", confirmed_detect(), "my part v2.gcode"},
        // the sidecar's absolute path goes out gcodes-relative
        {"/usr/data/printer_data/gcodes/PTOP Phone Stand_Elegoo PLA Matte Slate Grey_1h55m.gcode",
         confirmed_detect(), "PTOP Phone Stand_Elegoo PLA Matte Slate Grey_1h55m.gcode"},
        // never mapped as a QIDI job copy: the name is compared back with the sidecar (#2342)
        {"/usr/data/printer_data/gcodes/.cache/benchy.gcode", confirmed_detect(),
         ".cache/benchy.gcode"},
        {".cache/benchy.gcode", confirmed_detect(), ".cache/benchy.gcode"},
    };
    for (const auto& row : rows) {
        CAPTURE(row.file, row.detect.file_state, row.detect.eeprom_state);
        const PlrRecoveryPlan plan =
            helix::plr_build_plan(PlrBackendType::CREALITY, row.file, row.detect);
        CHECK(plan.backend == PlrBackendType::CREALITY);
        CHECK(plan.recovery_file == row.file);
        // Discard touches no motion, so it is always there.
        CHECK(plan.discard_rpc_method == "printer.pause_resume.cancel_continue_print");
        CHECK(plan.discard_gcode.empty());
        CHECK(plan.resume_allowed() == (row.sent_name != nullptr));
        CHECK(plan.resume_gcode == (row.sent_name
                                        ? "SDCARD_PRINT_FILE FILENAME=\"" +
                                              std::string(row.sent_name) + "\" ISCONTINUEPRINT=1"
                                        : std::string()));
    }
}

TEST_CASE("plr_gcodes_relative_name: strips only a known data root", "[plr][backend]") {
    struct Row {
        const char* path;
        const char* expected;
    };
    const Row rows[] = {
        {"/usr/data/printer_data/gcodes/a.gcode", "a.gcode"},
        {"/mnt/UDISK/printer_data/gcodes/a.gcode", "a.gcode"},
        {"/usr/data/printer_data/gcodes/sub dir/a.gcode", "sub dir/a.gcode"},
        // the first "gcodes" segment marks the root, so a folder of that name stays
        {"/opt/printer_data/gcodes/gcodes/a.gcode", "gcodes/a.gcode"},
        {"a.gcode", "a.gcode"},
        {"sub/a.gcode", "sub/a.gcode"},
        {"", ""},
        // unchanged, so Klipper fails loudly rather than opening another job
        {"/somewhere/else/a.gcode", "/somewhere/else/a.gcode"},
    };
    for (const auto& row : rows) {
        CAPTURE(row.path);
        CHECK(helix::plr_gcodes_relative_name(row.path) == row.expected);
    }
}

namespace {

helix::PrinterDiscovery qidi_q2_hw() {
    helix::PrinterDiscovery hw;
    hw.parse_objects(json::array({"gcode_macro DETECT_INTERRUPTION", "save_variables"}));
    return hw;
}

helix::PrinterDiscovery plain_hw() {
    helix::PrinterDiscovery hw;
    hw.parse_objects(json::array({"gcode_macro START_PRINT", "virtual_sdcard"}));
    return hw;
}

} // namespace

TEST_CASE("plr_resumed_job_name: a QIDI job copy names its gcodes file", "[plr][backend][2342]") {
    const std::string qidi = helix::plr_job_copy_dir(qidi_q2_hw());
    const std::string plain = helix::plr_job_copy_dir(plain_hw());
    CHECK(qidi == ".cache/");
    CHECK(plain.empty());
    struct Row {
        const char* path;
        bool on_qidi;
        const char* expected; // nullptr: unchanged
    };
    const Row rows[] = {
        // QIDI's resume reopens its copy by absolute path; older firmware names it relative
        {"/home/qidi/printer_data/.cache/Cube_PLA_4m42s.gcode.3mf", true,
         "Cube_PLA_4m42s.gcode.3mf"},
        {".cache/Disc PETG.gcode", true, "Disc PETG.gcode"},
        {"/home/qidi/printer_data/gcodes/sub/a.gcode", true, "sub/a.gcode"},
        // the copy of "sub/part.gcode" is .cache/part.gcode (POWER_LOSS_RECOVERY.md)
        {"/home/qidi/printer_data/.cache/part.gcode", true, "part.gcode"},
        {".cache/a.gcode", false, nullptr},
        {"/home/qidi/printer_data/.cache/a.gcode", false, "a.gcode"},
        {".cache/", true, nullptr},
        {".cache/x/", true, nullptr},
        {".cache/..", true, nullptr},
        {".cache/.", true, nullptr},
        {"/home/qidi/printer_data/.cache/", true, nullptr},
        {"/home/qidi/printer_data/.cache/..", true, nullptr},
    };
    for (const auto& row : rows) {
        CAPTURE(row.path, row.on_qidi);
        CHECK(helix::plr_resumed_job_name(row.path, row.on_qidi ? qidi : plain) ==
              (row.expected ? row.expected : row.path));
    }
}

TEST_CASE("plr_offer_availability: an empty saved file withdraws the offer only where it gates",
          "[plr][backend][qidi]") {
    PlrCapabilitySignals caps;
    caps.resume_macro = true;
    caps.interrupted_flag = true;
    caps.status_recovery_file = "status.gcode";

    SECTION("gated, cleared") {
        caps.saved_file_gates_offer = true;
        caps.saved_recovery_file = std::string();
        CHECK_FALSE(helix::plr_offer_availability(caps, helix::PlrProbeSession{}).available);
    }
    SECTION("gated, set: the saved name is the recovery file") {
        caps.saved_file_gates_offer = true;
        caps.saved_recovery_file = "benchy.gcode";
        const auto offer = helix::plr_offer_availability(caps, helix::PlrProbeSession{});
        CHECK(offer.available);
        CHECK(offer.recovery_file == "benchy.gcode");
    }
    SECTION("gated, firmware keeps no saved name") {
        caps.saved_file_gates_offer = true;
        const auto offer = helix::plr_offer_availability(caps, helix::PlrProbeSession{});
        CHECK(offer.available);
        CHECK(offer.recovery_file == "status.gcode");
    }
    SECTION("not gated: the saved name is ignored") {
        caps.saved_recovery_file = std::string();
        const auto offer = helix::plr_offer_availability(caps, helix::PlrProbeSession{});
        CHECK(offer.available);
        CHECK(offer.recovery_file == "status.gcode");
    }
}

TEST_CASE("plr discovery: what each object list means", "[plr][backend][qidi][firmware_prompt]") {
    struct Row {
        std::vector<std::string> objects;
        bool resume_macro, saved_file_gates, own_prompt;
    };
    const Row rows[] = {
        {{"gcode_macro RESUME_INTERRUPTED", "save_variables"}, true, true, false},
        {{"gcode_macro resume_interrupted"}, true, true, false},
        {{"gcode_macro RESUME_INTERRUPTED", "gcode_macro DETECT_INTERRUPTION"}, true, false, false},
        // Q2 01.01.02.03: the resume and clear commands are Python, so only this macro shows
        {{"gcode_macro DETECT_INTERRUPTION", "save_variables"}, true, false, false},
        {{"gcode_macro START_PRINT", "save_variables"}, false, false, false},
        {{"gcode_macro ZRESTORE", "gcode_macro _ZRESTORE", "gcode_macro _ZRESTORE_OK"},
         false,
         false,
         true},
        // the prompt without its Restore action, or the reverse, is a user's own macro
        {{"gcode_macro _ZRESTORE"}, false, false, false},
        {{"gcode_macro _ZRESTORE_OK"}, false, false, false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.objects);
        helix::PrinterDiscovery hw;
        hw.parse_objects(json(row.objects));
        CHECK(helix::plr_resume_macro_present(hw) == row.resume_macro);
        CHECK(helix::plr_saved_file_gates_offer(hw) == row.saved_file_gates);
        CHECK(helix::plr_firmware_prompts_recovery(hw) == row.own_prompt);
    }
}

TEST_CASE("plr_parse_saved_file reads the name and normalizes empty spellings",
          "[plr][backend][qidi]") {
    const auto frame = [](json vars) { return json{{"save_variables", {{"variables", vars}}}}; };
    std::optional<std::string> out = "untouched";

    CHECK_FALSE(helix::plr_parse_saved_file(json{{"print_stats", json::object()}}, out));
    CHECK(out == "untouched");

    REQUIRE(helix::plr_parse_saved_file(frame({{"last_file", "benchy.gcode"}}), out));
    CHECK(out == "benchy.gcode");
    for (const char* empty : {"", "''", "\"\""}) {
        CAPTURE(empty);
        REQUIRE(helix::plr_parse_saved_file(frame({{"last_file", empty}}), out));
        REQUIRE(out.has_value());
        CHECK(out->empty());
    }
    REQUIRE(helix::plr_parse_saved_file(frame({{"was_interrupted", true}}), out));
    CHECK_FALSE(out.has_value());
    REQUIRE(helix::plr_parse_saved_file(frame({{"last_file", 3}}), out));
    CHECK_FALSE(out.has_value());
}

TEST_CASE("plr_parse_interrupted_flag distinguishes interrupted, not interrupted and unknown",
          "[plr][backend][qidi]") {
    const auto frame = [](json vars) { return json{{"save_variables", {{"variables", vars}}}}; };

    CHECK(helix::plr_parse_interrupted_flag(frame({{"was_interrupted", true}})) == 1);
    CHECK(helix::plr_parse_interrupted_flag(frame({{"was_interrupted", false}})) == 0);

    // Anything that is not a stated bool is "unknown" (-1), never a clean 0: a
    // frame that says nothing must not read as "the last print finished".
    CHECK(helix::plr_parse_interrupted_flag(json::object()) == -1);
    CHECK(helix::plr_parse_interrupted_flag(json{{"save_variables", json::object()}}) == -1);
    CHECK(helix::plr_parse_interrupted_flag(json{{"save_variables", 3}}) == -1);
    CHECK(helix::plr_parse_interrupted_flag(json{{"save_variables", {{"variables", 3}}}}) == -1);
    CHECK(helix::plr_parse_interrupted_flag(frame({{"last_file", "a.gcode"}})) == -1);
    CHECK(helix::plr_parse_interrupted_flag(frame({{"was_interrupted", 1}})) == -1);
    CHECK(helix::plr_parse_interrupted_flag(frame({{"was_interrupted", "true"}})) == -1);
    CHECK(helix::plr_parse_interrupted_flag(frame({{"was_interrupted", nullptr}})) == -1);
}

TEST_CASE("plr_required_status_fields: the whole object each firmware subscribes",
          "[plr][backend]") {
    helix::PrinterDiscovery plain;
    plain.parse_objects(json::array({"extruder", "heater_bed", "virtual_sdcard"}));
    CHECK(helix::plr_required_status_fields(plain) ==
          json{{"print_stats", {"power_loss"}}, {"virtual_sdcard", {"file_path"}}});

    helix::PrinterDiscovery u1;
    u1.parse_objects(json::array({"extruder", "filament_detect"}));
    CHECK(helix::plr_required_status_fields(u1) ==
          json{{"print_stats", {"power_loss"}}, {"virtual_sdcard", {"pl_env_valid", "file_path"}}});

    helix::PrinterDiscovery q2;
    q2.parse_objects(json::array({"gcode_macro DETECT_INTERRUPTION", "gcode_macro PRINT_START",
                                  "save_variables", "print_stats_manager"}));
    CHECK(helix::plr_required_status_fields(q2) == json{{"print_stats", {"power_loss"}},
                                                        {"save_variables", nullptr},
                                                        {"virtual_sdcard", {"file_path"}}});

    helix::PrinterDiscovery zmod;
    zmod.parse_objects(json::array({"gcode_macro _ZRESTORE", "gcode_macro _ZRESTORE_OK"}));
    CHECK(helix::plr_required_status_fields(zmod) == json{{"print_stats", {"power_loss"}},
                                                          {"save_variables", nullptr},
                                                          {"virtual_sdcard", {"file_path"}}});
}

TEST_CASE("plr_parse_snapshot_valid: booleans only, silence is -1", "[plr][backend]") {
    CHECK(helix::plr_parse_snapshot_valid(json{{"virtual_sdcard", {{"pl_env_valid", true}}}}) == 1);
    CHECK(helix::plr_parse_snapshot_valid(json{{"virtual_sdcard", {{"pl_env_valid", false}}}}) ==
          0);
    CHECK(helix::plr_parse_snapshot_valid(json{{"virtual_sdcard", {{"pl_env_valid", nullptr}}}}) ==
          -1);
    CHECK(helix::plr_parse_snapshot_valid(json{{"virtual_sdcard", {{"progress", 0.5}}}}) == -1);
    CHECK(helix::plr_parse_snapshot_valid(json{{"print_stats", json::object()}}) == -1);
}

TEST_CASE("plr_parse_recovery_file: strings only", "[plr][backend]") {
    const json with = {{"virtual_sdcard", {{"file_path", "gcodes/a.gcode"}}}};
    const std::string* fp = helix::plr_parse_recovery_file(with);
    REQUIRE(fp != nullptr);
    CHECK(*fp == "gcodes/a.gcode");
    CHECK(helix::plr_parse_recovery_file(json{{"virtual_sdcard", {{"file_path", nullptr}}}}) ==
          nullptr);
    CHECK(helix::plr_parse_recovery_file(json{{"print_stats", json::object()}}) == nullptr);
}

TEST_CASE("plr_offer_availability: each backend's availability and recovery-file rule",
          "[plr][backend]") {
    PlrCapabilitySignals caps;
    caps.status_recovery_file = "status.gcode";
    helix::PlrProbeSession probe;
    probe.recovery_file = "probe.gcode";

    SECTION("validated snapshot: the flag is availability, file from status") {
        caps.snapshot_valid = true;
        auto a = helix::plr_offer_availability(caps, probe);
        CHECK(a.backend == PlrBackendType::SNAPMAKER);
        CHECK(a.available);
        CHECK(a.recovery_file == "status.gcode");
    }

    SECTION("macro + flag: available, file from status") {
        caps.resume_macro = true;
        caps.interrupted_flag = true;
        auto a = helix::plr_offer_availability(caps, probe);
        CHECK(a.backend == PlrBackendType::QIDI);
        CHECK(a.available);
        CHECK(a.recovery_file == "status.gcode");
    }

    SECTION("probe: unavailable until a completed probe confirms both states") {
        caps.probe_capable = true;
        auto before = helix::plr_offer_availability(caps, probe);
        CHECK(before.backend == PlrBackendType::CREALITY);
        CHECK_FALSE(before.available);
        CHECK(before.recovery_file == "probe.gcode");

        probe.result = confirmed_detect();
        CHECK(helix::plr_offer_availability(caps, probe).available);
    }

    SECTION("plugin: its own verdict, and its file only when it offers") {
        caps.plr_feature = helix::PluginFeatureState::Ready;
        caps.plugin_backend = helix::PlrPluginBackend::Generic;
        caps.plugin_recovery_file = "plugin.gcode";
        auto withheld = helix::plr_offer_availability(caps, probe);
        CHECK(withheld.backend == PlrBackendType::GENERIC);
        CHECK_FALSE(withheld.available);
        CHECK(withheld.recovery_file.empty());

        caps.plugin_offer_available = true;
        auto offered = helix::plr_offer_availability(caps, probe);
        CHECK(offered.available);
        CHECK(offered.recovery_file == "plugin.gcode");
    }

    SECTION("nothing selected") {
        auto a = helix::plr_offer_availability(caps, probe);
        CHECK(a.backend == PlrBackendType::NONE);
        CHECK_FALSE(a.available);
    }
}

TEST_CASE("plr_reoffers_after_job_drop: only the plugin re-offers on a job drop",
          "[plr][backend]") {
    CHECK(helix::plr_reoffers_after_job_drop(PlrBackendType::GENERIC));
    CHECK_FALSE(helix::plr_reoffers_after_job_drop(PlrBackendType::SNAPMAKER));
    CHECK_FALSE(helix::plr_reoffers_after_job_drop(PlrBackendType::QIDI));
    CHECK_FALSE(helix::plr_reoffers_after_job_drop(PlrBackendType::CREALITY));
    CHECK_FALSE(helix::plr_reoffers_after_job_drop(PlrBackendType::NONE));
}

TEST_CASE("plr_is_safe_recovery_filename: nothing that ends or splits the command",
          "[plr][backend]") {
    for (const char* ok : {"benchy.gcode", "gcodes/sub dir/part_v2.gcode", "Häuschen.gcode"}) {
        CAPTURE(ok);
        CHECK(helix::plr_is_safe_recovery_filename(ok));
    }
    // '=' starts a new parameter; '"' and '\' escape the quotes the name goes out in
    for (const char* bad : {"", "a\nM112", "a\rM112", "a;comment", "a*checksum", "a#hash",
                            "a=b.gcode", "a\" ISCONTINUEPRINT=0 X=\"b", "a\\b.gcode"}) {
        CAPTURE(bad);
        CHECK_FALSE(helix::plr_is_safe_recovery_filename(bad));
    }
}

TEST_CASE("plr_parse_creality_sidecar: a string file_path, else empty",
          "[plr][backend][creality]") {
    struct Row {
        const char* text;
        const char* expected;
    };
    const Row rows[] = {
        {R"({"file_path":"/usr/data/printer_data/gcodes/a.gcode"})",
         "/usr/data/printer_data/gcodes/a.gcode"},
        {R"({"print_file_name":"a","file_path":"b.gcode","x":1})", "b.gcode"},
        {R"({"print_file_name":"a"})", ""},
        {R"({"file_path":123})", ""},
        {"{not json", ""},
        {"", ""},
    };
    for (const auto& row : rows) {
        CAPTURE(row.text);
        CHECK(helix::plr_parse_creality_sidecar(row.text) == row.expected);
    }
}

TEST_CASE("plr_parse_power_loss_signal: numeric presence only", "[plr][backend]") {
    using json = nlohmann::json;
    REQUIRE(helix::plr_parse_power_loss_signal(json{{"print_stats", {{"power_loss", 0}}}}));
    REQUIRE(helix::plr_parse_power_loss_signal(json{{"print_stats", {{"power_loss", 1.0}}}}));
    REQUIRE_FALSE(
        helix::plr_parse_power_loss_signal(json{{"print_stats", {{"power_loss", nullptr}}}}));
    REQUIRE_FALSE(helix::plr_parse_power_loss_signal(json{{"print_stats", {{"power_loss", "1"}}}}));
    REQUIRE_FALSE(
        helix::plr_parse_power_loss_signal(json{{"print_stats", {{"state", "standby"}}}}));
    REQUIRE_FALSE(helix::plr_parse_power_loss_signal(json{{"print_stats", 5}}));
    REQUIRE_FALSE(helix::plr_parse_power_loss_signal(json::object()));
}

TEST_CASE("plr_offer_availability: the firmware's own recovery prompt displaces the plugin's",
          "[plr][backend][firmware_prompt]") {
    // The plugin has a resumable snapshot of the same interrupted job.
    PlrCapabilitySignals caps;
    caps.plr_feature = helix::PluginFeatureState::Ready;
    caps.plugin_backend = helix::PlrPluginBackend::Generic;
    caps.plugin_offer_available = true;
    caps.plugin_recovery_file = "part.gcode";
    REQUIRE(helix::plr_select_backend(caps) == PlrBackendType::GENERIC);

    // The firmware raises its own prompt at boot: that prompt is the one offer.
    caps.firmware_prompts_recovery = true;
    CHECK(helix::plr_select_backend(caps) == PlrBackendType::FIRMWARE_PROMPT);
    const auto offer = helix::plr_offer_availability(caps, helix::PlrProbeSession{});
    CHECK(offer.backend == PlrBackendType::FIRMWARE_PROMPT);
    CHECK_FALSE(offer.available);

    const PlrRecoveryPlan plan =
        helix::plr_build_plan(PlrBackendType::FIRMWARE_PROMPT, "part.gcode", PlrDetectResult{});
    CHECK_FALSE(plan.resume_allowed());
    CHECK_FALSE(plan.discard_available());
    CHECK_FALSE(helix::plr_reoffers_after_job_drop(PlrBackendType::FIRMWARE_PROMPT));
}

TEST_CASE("plr_parse_firmware_restore_switch: one rule with the plugin's restore_switch_on",
          "[plr][backend][firmware_prompt]") {
    // The plugin's RESTORE_SWITCH_CASES table: an int that is not a bool counts
    // as its value; anything else counts as on.
    struct Case {
        const char* name;
        json value; // a discarded value stands for "unset"
        int expected;
    };
    const Case cases[] = {
        {"string \"0\"", "0", 1},
        {"0.5", 0.5, 1},
        {"false", false, 1},
        {"null", nullptr, 1},
        {"0", 0, 0},
        {"1", 1, 1},
        {"unset", json(json::value_t::discarded), 1},
    };
    for (const auto& c : cases) {
        CAPTURE(c.name);
        json vars = json::object();
        if (!c.value.is_discarded()) {
            vars["save_restore"] = c.value;
        }
        CHECK(helix::plr_parse_firmware_restore_switch(
                  json{{"save_variables", {{"variables", vars}}}}) == c.expected);
    }
    // a frame without save_variables says nothing
    CHECK(helix::plr_parse_firmware_restore_switch(json::object()) == -1);
    CHECK(helix::plr_parse_firmware_restore_switch(json{{"print_stats", {{"state", "standby"}}}}) ==
          -1);
}
