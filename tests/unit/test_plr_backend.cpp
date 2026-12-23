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
