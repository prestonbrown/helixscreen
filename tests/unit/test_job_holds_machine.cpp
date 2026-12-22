// tests/unit/test_job_holds_machine.cpp
// SPDX-License-Identifier: GPL-3.0-or-later
//
// `job_holds_machine`: does a job own the toolhead right now? Unlike print_active it reads 1
// through a host-side pre-print block, and XML disables motion controls on it.

#include "../lvgl_test_fixture.h"
#include "core/update_queue.h"
#include "print_lifecycle_state.h"
#include "print_start_phase.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;

namespace {

struct JobHoldsMachineFixture : public LVGLTestFixture {
    JobHoldsMachineFixture() {
        state_.init_subjects(false);
    }

    /// set_print_start_state() defers, so drive the queue to quiescence rather
    /// than once - a handler running during a drain can queue more work.
    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    void report_job_state(const char* moonraker_state) {
        state_.update_from_status(json{{"print_stats", {{"state", moonraker_state}}}});
        drain();
    }

    void set_phase(PrintStartPhase phase) {
        state_.print_state().set_print_start_state(phase, "", 0);
        drain();
    }

    int holds() {
        return lv_subject_get_int(state_.print_state().get_job_holds_machine_subject());
    }

    int print_active() {
        return lv_subject_get_int(state_.print_state().get_print_active_subject());
    }

    PrinterState state_;
};

} // namespace

TEST_CASE_METHOD(JobHoldsMachineFixture, "job_holds_machine subject follows the job's lifecycle",
                 "[core][printer_state][job_holds_machine]") {
    REQUIRE(holds() == 0);

    // A host-side pre-print block (the K2's forced bed mesh) homes and probes before the printer
    // is handed the job, so print_active still reads 0.
    report_job_state("standby");
    set_phase(PrintStartPhase::BED_MESH);
    CHECK(print_active() == 0);
    CHECK(holds() == 1);

    // The printer accepts the job while the phase is still live, then the phase ends.
    report_job_state("printing");
    CHECK(holds() == 1);
    set_phase(PrintStartPhase::IDLE);
    CHECK(holds() == 1);
    report_job_state("paused");
    CHECK(holds() == 1);
    CHECK(print_active() == 1);

    for (const char* terminal : {"complete", "cancelled", "error"}) {
        INFO(terminal);
        report_job_state("printing");
        CHECK(holds() == 1);
        report_job_state(terminal);
        CHECK(holds() == 0);
        CHECK(print_active() == 0);
    }

    // print_stats keeps the previous job's terminal state through the next host-side window.
    set_phase(PrintStartPhase::HOMING);
    CHECK(print_active() == 0);
    CHECK(holds() == 1);

    // An abandoned block releases the controls.
    set_phase(PrintStartPhase::IDLE);
    CHECK(holds() == 0);
}

#include "../test_fixtures.h"

#include <fstream>
#include <sstream>
#include <string>

// moves_machine installs the disabled binding on the element itself.

TEST_CASE_METHOD(XMLTestFixture, "moves_machine installs the toolhead guard by construction",
                 "[ui][xml][job_holds_machine]") {
    const char* attrs[] = {"moves_machine", "true", nullptr};
    lv_obj_t* control = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "lv_obj", attrs));
    REQUIRE(control != nullptr);

    REQUIRE_FALSE(lv_obj_has_state(control, LV_STATE_DISABLED));

    // A host-side pre-print block: print_active stays 0 and only the
    // lifecycle subject moves.
    state().update_from_status(nlohmann::json{{"print_stats", {{"state", "standby"}}}});
    state().print_state().set_print_start_state(helix::PrintStartPhase::BED_MESH, "", 0);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    REQUIRE(lv_subject_get_int(state().print_state().get_print_active_subject()) == 0);
    REQUIRE(lv_obj_has_state(control, LV_STATE_DISABLED));

    // And it releases - a latched-disabled control is the failure mode.
    state().print_state().set_print_start_state(helix::PrintStartPhase::IDLE, "", 0);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE_FALSE(lv_obj_has_state(control, LV_STATE_DISABLED));

    // Spools on the bed block the same controls with no job at all
    // (prestonbrown/helixscreen#1730).
    state().print_state().set_spool_latch(true);
    REQUIRE(lv_subject_get_int(state().print_state().get_job_holds_machine_subject()) == 0);
    REQUIRE(lv_obj_has_state(control, LV_STATE_DISABLED));
    state().print_state().set_spool_latch(false);
    REQUIRE_FALSE(lv_obj_has_state(control, LV_STATE_DISABLED));

    // So does a firmware routine that moves the machine by itself; one a
    // screen steps through holds nothing.
    state().print_state().set_firmware_activity("Calibrating input shaper", true);
    REQUIRE(lv_obj_has_state(control, LV_STATE_DISABLED));
    state().print_state().set_firmware_activity("Adjusting bed screws", false);
    REQUIRE_FALSE(lv_obj_has_state(control, LV_STATE_DISABLED));
    state().print_state().set_firmware_activity(nullptr, false);
    REQUIRE_FALSE(lv_obj_has_state(control, LV_STATE_DISABLED));
}

// The census
//
// Each file whose controls carry a toolhead guard is listed with how many, so a dropped guard
// turns red. A control that needs a guard and never had one is not visible here
// (prestonbrown/helixscreen#1518).

#include <algorithm>
#include <filesystem>
#include <vector>

namespace {

constexpr const char* kSubject = "job_holds_machine";
constexpr const char* kDisabled = "state=\"disabled\"";
constexpr const char* kGuardAttribute = "moves_machine=\"true\"";
/// The attribute at any value. lv_xml_to_bool() reads everything except the literal "false" as
/// true, so any other spelling carries a guard or drops one while reading like a refusal.
constexpr const char* kGuardAttributeName = "moves_machine=\"";
constexpr const char* kSocketGuard = "moves_machine=\"$";

/// A guard published from C++ for a control whose toolhead risk depends on what a tap would do
/// now: Save Z-Offset's machine-wide save restarts Klipper, a per-material save moves nothing.
/// It counts like moves_machine, and may sit only on the controls listed here.
constexpr const char* kDerivedBinding =
    "<bind_state_if_eq subject=\"z_offset_save_motion_blocked\" state=\"disabled\" "
    "ref_value=\"1\"/>";
struct DerivedGuardUse {
    const char* file;
    const char* widget;
};
constexpr DerivedGuardUse kDerivedUses[] = {
    {"ui_xml/header_bar.xml", "header_save_z_offset"},
    {"ui_xml/controls_panel.xml", "btn_save_z_offset"},
    {"ui_xml/components/panel_widget_z_offset.xml", "z_offset_save_wide"},
    {"ui_xml/components/panel_widget_z_offset.xml", "z_offset_save_full"},
};

struct GuardedFile {
    const char* path;
    int guards;
};

/// Files whose controls carry a toolhead guard, and how many each carries.
constexpr GuardedFile kGuardedFiles[] = {
    {"ui_xml/ams_device_operations.xml", 1},
    // Load It Back loads the lane into the toolhead.
    {"ui_xml/ams_lane_pull_out_modal.xml", 1},
    // Run the pass heats, loads, forms a tip and unloads; Start and Run it again lead to it.
    {"ui_xml/tip_forming_overlay.xml", 1},
    // Start, and the primary that extrudes the measured length.
    {"ui_xml/rotation_distance_overlay.xml", 2},
    {"ui_xml/batch_filament_modal.xml", 1},
    {"ui_xml/bed_drying_modal.xml", 1},
    // Start on the intro, and the primary that answers a hand-on prompt or resumes.
    {"ui_xml/calibration_routine_overlay.xml", 2},
    {"ui_xml/calibration_run_overlay.xml", 1},
    {"ui_xml/calibration_tool_offset_panel.xml", 2},
    {"ui_xml/chamber_dryer_modal.xml", 1},
    {"ui_xml/cold_pull_overlay.xml", 4},
    {"ui_xml/wizard_calibration.xml", 1},
    {"ui_xml/cfs_chute_calibration_overlay.xml", 2},
    {"ui_xml/snapmaker_nozzle_offset_overlay.xml", 3},
    {"ui_xml/stepper_resonance_cal_modal.xml", 1},
    {"ui_xml/motor_compensation_modal.xml", 2},
    {"ui_xml/components/ams_sidebar.xml", 3},
    {"ui_xml/components/chamber_dryer_row.xml", 1},
    {"ui_xml/components/filament_operations_group.xml", 1},
    {"ui_xml/components/home_axis_bar.xml", 5},
    {"ui_xml/components/panel_widget_bed_mesh_tile.xml", 1},
    {"ui_xml/components/panel_widget_bypass.xml", 1},
    {"ui_xml/components/panel_widget_job_queue.xml", 2},
    {"ui_xml/components/panel_widget_toolhead.xml", 6},
    {"ui_xml/components/panel_widget_z_offset.xml", 2},
    {"ui_xml/calibration_pa_panel.xml", 3},
    {"ui_xml/input_shaper_panel.xml", 1},
    {"ui_xml/panel_belt_tension.xml", 2},
    // Pluck A / Pluck B settle the belts (home, a lap, park) before plucking again;
    // Show me buzzes a belt's motor.
    {"ui_xml/components/belt_pluck_view.xml", 3},
    {"ui_xml/components/bed_mesh_intro_footer.xml", 1},
    {"ui_xml/controls_panel.xml", 18},
    {"ui_xml/components/quick_action_slot.xml", 1},
    {"ui_xml/guided_load_modal.xml", 2},
    {"ui_xml/header_bar.xml", 1},
    {"ui_xml/pa_nonlinear_overlay.xml", 1},
    // Start only: the back-off controls act during the coach's own print.
    {"ui_xml/first_layer_coach_overlay.xml", 1},
    {"ui_xml/pa_tuning_overlay.xml", 1},
    {"ui_xml/plr_wizard_overlay.xml", 3},
    {"ui_xml/motion_panel.xml", 8},
    {"ui_xml/motor_ripple_panel.xml", 1},
    {"ui_xml/screws_tilt_panel.xml", 1},
    {"ui_xml/components/move_preset_grid.xml", 11},
    {"ui_xml/components/motion_bed_map.xml", 2},
    // Every layout's home key; the layouts themselves hold only components.
    {"ui_xml/components/motion_home_button.xml", 1},
    {"ui_xml/components/motion_leveling_row.xml", 2},
    // Jog keys stay live through a print, as the pad layout's Z column does;
    // the layouts' home keys carry the guards.
    {"ui_xml/components/motion_jog_button.xml", 0},
    // The Z adjuster's Raise / Lower carry the caller's moves_machine: the resume
    // wizard's jog passes true; Print Tune's babystep and the Z offset
    // calibration's manual probe stay live.
    {"ui_xml/components/z_adjust_buttons.xml", 0},
    // Recovery actions answer a fault in a paused job, so they stay live.
    {"ui_xml/recovery_fault_modal.xml", 0},
    {"ui_xml/probe_generic_panel.xml", 2},
    {"ui_xml/probe_eddy_panel.xml", 2},
    {"ui_xml/probe_cartographer_panel.xml", 2},
    {"ui_xml/probe_bltouch_panel.xml", 2},
    {"ui_xml/probe_beacon_panel.xml", 2},
    {"ui_xml/temp_graph_overlay.xml", 2},
    {"ui_xml/components/timelapse_macro_card.xml", 1},
    // Update and Install restart services or flash the printer.
    {"ui_xml/components/firmware_update_entry_row.xml", 1},
    {"ui_xml/components/firmware_update_image_row.xml", 1},
    {"ui_xml/components/tool_switcher_feeder_segment.xml", 1},
    {"ui_xml/components/tool_switcher_park_segment.xml", 1},
};

std::string read_xml(const std::string& path) {
    std::ifstream in(path);
    if (!in.good()) {
        return {};
    }
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

/// Every .xml under ui_xml/, repo-root-relative and sorted. Dot-directories
/// hold tool scratch space rather than layouts.
std::vector<std::string> walk_ui_xml() {
    namespace fs = std::filesystem;
    std::vector<std::string> paths;
    for (auto it = fs::recursive_directory_iterator("ui_xml");
         it != fs::recursive_directory_iterator(); ++it) {
        if (it->is_directory()) {
            if (it->path().filename().string().rfind('.', 0) == 0) {
                it.disable_recursion_pending();
            }
            continue;
        }
        if (it->path().extension() == ".xml") {
            paths.push_back(it->path().generic_string());
        }
    }
    std::sort(paths.begin(), paths.end());
    return paths;
}

/// Each `<bind_state_*` element in the file, as raw text.
std::vector<std::string> state_binds(const std::string& xml) {
    std::vector<std::string> binds;
    for (size_t pos = 0; (pos = xml.find("<bind_state_", pos)) != std::string::npos;) {
        const size_t end = xml.find("/>", pos);
        if (end == std::string::npos) {
            binds.push_back(xml.substr(pos));
            break;
        }
        binds.push_back(xml.substr(pos, end + 2 - pos));
        pos = end + 2;
    }
    return binds;
}

size_t count_occurrences(const std::string& haystack, const std::string& needle) {
    size_t n = 0;
    for (size_t pos = 0; (pos = haystack.find(needle, pos)) != std::string::npos;
         pos += needle.size()) {
        ++n;
    }
    return n;
}

} // namespace

TEST_CASE("every toolhead guard in ui_xml is where and how many the census pins",
          "[ui][xml][job_holds_machine]") {
    const std::vector<std::string> walked = walk_ui_xml();
    INFO("the suite runs from the repo root, where ui_xml/ is");
    REQUIRE_FALSE(walked.empty());

    for (const GuardedFile& row : kGuardedFiles) {
        const std::string xml = read_xml(row.path);
        INFO(row.path);
        REQUIRE_FALSE(xml.empty());
        const size_t spelled_true = count_occurrences(xml, kGuardAttribute);
        // A `moves_machine="$prop"` socket carries the caller's literal, counted at the call site.
        CHECK(count_occurrences(xml, kGuardAttributeName) - count_occurrences(xml, kSocketGuard) ==
              spelled_true);
        CHECK(spelled_true + count_occurrences(xml, kDerivedBinding) ==
              static_cast<size_t>(row.guards));
    }

    size_t sockets = 0;
    for (const std::string& path : walked) {
        const std::string xml = read_xml(path);
        INFO(path);

        // The guard comes from moves_machine; a layout never spells the subject by hand.
        CHECK(count_occurrences(xml, kSubject) == 0);

        // print_active reads 0 throughout a host-side pre-print block.
        for (const std::string& bind : state_binds(xml)) {
            if (bind.find(kDisabled) != std::string::npos) {
                INFO(bind);
                CHECK(bind.find("print_active") == std::string::npos);
            }
        }

        // A misspelled socket prop expands to nothing and drops every caller's guard.
        const std::string socket = kSocketGuard;
        for (size_t pos = 0; (pos = xml.find(socket, pos)) != std::string::npos;
             pos += socket.size()) {
            const size_t start = pos + socket.size();
            const size_t end = xml.find('"', start);
            REQUIRE(end != std::string::npos);
            const std::string prop = xml.substr(start, end - start);
            ++sockets;
            INFO("forwards moves_machine=\"$" << prop << "\"");
            CHECK(xml.find("<prop name=\"" + prop + "\"") != std::string::npos);
        }

        // A derived guard's control is the nearest name= before the binding.
        const std::string binding = kDerivedBinding;
        for (size_t at = 0; (at = xml.find(binding, at)) != std::string::npos;
             at += binding.size()) {
            const size_t name_at = xml.rfind("name=\"", at);
            REQUIRE(name_at != std::string::npos);
            const std::string widget =
                xml.substr(name_at + 6, xml.find('"', name_at + 6) - name_at - 6);
            bool listed = false;
            for (const DerivedGuardUse& use : kDerivedUses) {
                listed |= path == use.file && widget == use.widget;
            }
            INFO(widget << " carries the derived guard");
            CHECK(listed);
        }

        // Files outside the census carry no guard at all.
        if (std::none_of(std::begin(kGuardedFiles), std::end(kGuardedFiles),
                         [&](const GuardedFile& row) { return path == row.path; })) {
            CHECK(count_occurrences(xml, kGuardAttributeName) ==
                  count_occurrences(xml, kSocketGuard));
        }
    }
    CHECK(sockets > 0);
}
