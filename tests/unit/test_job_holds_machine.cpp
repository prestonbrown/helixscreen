// tests/unit/test_job_holds_machine.cpp
// SPDX-License-Identifier: GPL-3.0-or-later
//
// `job_holds_machine` - the lifecycle-derived answer to "does a job own the
// toolhead right now?".
//
// The subject it replaces, `print_active`, is `PRINTING || PAUSED` read off the
// wire. That cannot see a job the app has committed to but the printer has not
// reported yet, so during a host-side pre-print block - the K2's forced bed mesh
// is the motivating case - `print_active` is 0 while the toolhead homes and
// probes. Every XML binding that disables jog, motion or extrude reads that
// subject, so the controls are live during exactly the window they guard.
//
// These tests pin BOTH halves: the pure predicate over the lifecycle enum, and
// the published subject, driven through the same status/phase inputs the app
// gets. The host-side cases are the regression - each one asserts that
// job_holds_machine is 1 where print_active is 0.

#include "../lvgl_test_fixture.h"
#include "../test_helpers/sample_checks.h"
#include "core/update_queue.h"
#include "print_lifecycle_state.h"
#include "print_start_phase.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;

// The pure predicate

TEST_CASE("job_holds_machine: true for every state in which a job owns the toolhead",
          "[core][print_state][job_holds_machine]") {
    REQUIRE(job_holds_machine(PrintState::Preparing));
    REQUIRE(job_holds_machine(PrintState::Printing));
    REQUIRE(job_holds_machine(PrintState::Paused));
}

TEST_CASE("job_holds_machine: false when no job owns the toolhead",
          "[core][print_state][job_holds_machine]") {
    REQUIRE_FALSE(job_holds_machine(PrintState::Idle));
    REQUIRE_FALSE(job_holds_machine(PrintState::Complete));
    REQUIRE_FALSE(job_holds_machine(PrintState::Cancelled));
    REQUIRE_FALSE(job_holds_machine(PrintState::Error));
}

// The published subject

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

TEST_CASE_METHOD(JobHoldsMachineFixture, "job_holds_machine subject: 0 at rest",
                 "[core][printer_state][job_holds_machine]") {
    REQUIRE(holds() == 0);
}

TEST_CASE_METHOD(JobHoldsMachineFixture,
                 "job_holds_machine subject: agrees with print_active "
                 "for a plain print with no pre-print phase",
                 "[core][printer_state][job_holds_machine]") {
    report_job_state("printing");
    REQUIRE(holds() == 1);
    REQUIRE(print_active() == 1);

    report_job_state("paused");
    REQUIRE(holds() == 1);
    REQUIRE(print_active() == 1);

    report_job_state("printing");
    REQUIRE(holds() == 1);

    report_job_state("complete");
    REQUIRE(holds() == 0);
    REQUIRE(print_active() == 0);
}

TEST_CASE_METHOD(JobHoldsMachineFixture,
                 "job_holds_machine subject: 1 during a host-side pre-print block, where "
                 "print_active is 0",
                 "[core][printer_state][job_holds_machine]") {
    // The K2 shape: a forced bed mesh runs BEFORE the printer is handed the job,
    // so print_stats.state still reads standby while the toolhead is homing.
    report_job_state("standby");
    set_phase(PrintStartPhase::BED_MESH);

    REQUIRE(print_active() == 0); // the blind spot, unchanged
    REQUIRE(holds() == 1);        // the fix
}

TEST_CASE_METHOD(JobHoldsMachineFixture,
                 "job_holds_machine subject: 1 during a host-side block that follows a "
                 "finished job",
                 "[core][printer_state][job_holds_machine]") {
    // print_stats holds the PREVIOUS job's terminal state through the whole
    // host-side window. Nothing on the wire distinguishes this from idle.
    report_job_state("complete");
    set_phase(PrintStartPhase::HOMING);

    REQUIRE(print_active() == 0);
    REQUIRE(holds() == 1);
}

TEST_CASE_METHOD(JobHoldsMachineFixture,
                 "job_holds_machine subject: stays 1 across the hand-off from a host-side "
                 "block into the real print",
                 "[core][printer_state][job_holds_machine]") {
    report_job_state("standby");
    set_phase(PrintStartPhase::BED_MESH);
    REQUIRE(holds() == 1);

    // Printer accepts the job while the phase is still live (firmware-side
    // PRINT_START continues past the hand-off).
    report_job_state("printing");
    REQUIRE(holds() == 1);

    set_phase(PrintStartPhase::IDLE);
    REQUIRE(holds() == 1); // now a plain print

    report_job_state("complete");
    REQUIRE(holds() == 0);
}

TEST_CASE_METHOD(JobHoldsMachineFixture,
                 "job_holds_machine subject: falls to 0 when a pre-print block is abandoned",
                 "[core][printer_state][job_holds_machine]") {
    // The failure mode that matters: a latched-true guard blocks motion for the
    // rest of the session. Assert the FALSE edge, not just the true one.
    report_job_state("standby");
    set_phase(PrintStartPhase::BED_MESH);
    REQUIRE(holds() == 1);

    set_phase(PrintStartPhase::IDLE);
    REQUIRE(holds() == 0);
}

TEST_CASE_METHOD(JobHoldsMachineFixture, "job_holds_machine subject: 0 for every terminal outcome",
                 "[core][printer_state][job_holds_machine]") {
    for (const char* terminal : {"complete", "cancelled", "error"}) {
        report_job_state("printing");
        REQUIRE(holds() == 1);
        report_job_state(terminal);
        REQUIRE(holds() == 0);
    }
}

// The XML seam
//
// Two ways the binding fails silently:
//   1. The subject is registered under a different name than the XML asks for.
//      LVGL logs "No subject was found" and the binding is simply inert - the
//      control stays enabled and nothing crashes.
//   2. A sweep "finishes the job" by putting the bindings on print_active,
//      reopening the hole that job_holds_machine closes.
#include "../test_fixtures.h"

#include <fstream>
#include <sstream>
#include <string>

TEST_CASE_METHOD(XMLTestFixture,
                 "job_holds_machine is registered in the XML scope under that exact name",
                 "[ui][xml][job_holds_machine]") {
    // Identity, not just non-null: a stale registry entry from another fixture
    // would still be non-null and would never move when this state publishes.
    lv_subject_t* from_xml = lv_xml_get_subject(nullptr, "job_holds_machine");
    REQUIRE(from_xml != nullptr);
    REQUIRE(from_xml == state().print_state().get_job_holds_machine_subject());
}

TEST_CASE_METHOD(XMLTestFixture, "the bypass tile is disabled during a host-side pre-print block",
                 "[ui][xml][job_holds_machine][bypass]") {
    REQUIRE(register_component("components/panel_widget_bypass"));
    lv_obj_t* tile = create_component("panel_widget_bypass");
    REQUIRE(tile != nullptr);

    REQUIRE_FALSE(lv_obj_has_state(tile, LV_STATE_DISABLED));

    // The K2 shape: print_stats still says standby while the toolhead is being
    // homed and probed by a host-side block, so print_active stays 0 through all
    // of it and cannot keep this tile from being tapped.
    state().update_from_status(nlohmann::json{{"print_stats", {{"state", "standby"}}}});
    state().print_state().set_print_start_state(helix::PrintStartPhase::BED_MESH, "", 0);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    REQUIRE(lv_subject_get_int(state().print_state().get_print_active_subject()) == 0);
    REQUIRE(lv_obj_has_state(tile, LV_STATE_DISABLED));

    // And it comes back when the block is abandoned - a latched-disabled control
    // is the failure mode that would make this fix worse than the bug.
    state().print_state().set_print_start_state(helix::PrintStartPhase::IDLE, "", 0);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE_FALSE(lv_obj_has_state(tile, LV_STATE_DISABLED));
}

// The guard arrives by construction
//
// The moves_machine attribute is what makes "did anyone forget one" answerable:
// the engine installs the machine_motion_blocked -> disabled binding for the
// element itself, so a machine-moving control is guarded the moment its XML
// says it moves the machine. This test pins that construction, not a spelling.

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
// The gate walks every .xml under ui_xml/ and asks one question per file: does
// it declare a control? A file that does must appear in exactly one of the two
// tables below - either with the number of toolhead guards its controls carry,
// or as an assertion that nothing in it commands the printer. A new panel
// therefore arrives classified or arrives red; it cannot arrive invisible.
//
// What the gate reads is the shape of the guards that exist and the
// classification a human wrote. It cannot read a callback and work out that the
// button homes the toolhead, so a control that needs a guard and sits in a file
// already classified as guarded still passes (prestonbrown/helixscreen#1518).

#include <algorithm>
#include <filesystem>
#include <set>
#include <vector>

namespace {

constexpr const char* kSubject = "job_holds_machine";
constexpr const char* kDisabled = "state=\"disabled\"";
constexpr const char* kGuardAttribute = "moves_machine=\"true\"";
/// The attribute at any value. lv_xml_to_bool() reads everything except the
/// literal "false" as true, so `moves_machine="false"` is an attribute that
/// carries no guard while reading like a deliberate one.
constexpr const char* kGuardAttributeName = "moves_machine=\"";
constexpr const char* kSocketGuard = "moves_machine=\"$";
/// A guard published from C++ for a control whose toolhead risk depends on what
/// a tap would do now: its subject reads 1 only while machine_motion_blocked
/// does AND the tap would command the machine, so the binding is the same guard
/// as moves_machine for exactly those taps, and is counted like it.
///
/// An explicit allowlist, never a pattern: each entry is one exact binding of
/// one named subject, the TEST_CASE that proves the subject follows
/// machine_motion_blocked, and the exact controls (file and widget name) that
/// may carry it. The census fails an entry whose proof is missing and a binding
/// anywhere else, so neither a new subject nor a new control (a jog or home
/// button) can take the derived form without being written down here.
struct DerivedGuardUse {
    const char* file;
    const char* widget;
};
struct DerivedGuard {
    const char* binding;
    const char* proof; ///< The proving TEST_CASE name, as written under tests/unit/
    const DerivedGuardUse* uses;
    size_t use_count;
};
/// Save Z-Offset: the machine-wide save restarts Klipper and waits for the
/// print; a per-material save moves nothing and goes through.
constexpr DerivedGuardUse kZOffsetSaveUses[] = {
    {"ui_xml/header_bar.xml", "header_save_z_offset"},
    {"ui_xml/controls_panel.xml", "btn_save_z_offset"},
    {"ui_xml/components/panel_widget_z_offset.xml", "z_offset_save_wide"},
    {"ui_xml/components/panel_widget_z_offset.xml", "z_offset_save_full"},
};
constexpr DerivedGuard kDerivedGuards[] = {
    {"<bind_state_if_eq subject=\"z_offset_save_motion_blocked\" state=\"disabled\" "
     "ref_value=\"1\"/>",
     "material zoffset state: a Save while a print holds the machine", kZOffsetSaveUses,
     std::size(kZOffsetSaveUses)},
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

/// Control-bearing files that command nothing on the printer. A guard appearing
/// in one of these is a stale classification, not a bonus.
constexpr const char* kNoMachineControlFiles[] = {
    "ui_xml/abort_progress_modal.xml",
    "ui_xml/about_settings_overlay.xml",
    "ui_xml/advanced_panel.xml",
    "ui_xml/ams_clear_lane_modal.xml",
    // A service counter's Reset zeroes a count the firmware keeps; nothing moves.
    "ui_xml/ams_counter_row.xml",
    // Describing the spool in a lane: the Filament panel picks a brand and product, the strip
    // moves the editor to another lane. Nothing they save heats or moves the printer.
    "ui_xml/ams_edit_filament_panel.xml",
    "ui_xml/components/ams_edit_lane_chip.xml",
    "ui_xml/components/ams_edit_multi_color.xml",
    "ui_xml/components/ams_edit_pick_row.xml",
    "ui_xml/ams_context_menu.xml",
    "ui_xml/ams_current_tool.xml",
    "ui_xml/ams_edit_overlay.xml",
    "ui_xml/ams_environment_overlay.xml",
    // The (i) that shows the readout's help; each sensor's switch is a sensor_row toggle.
    "ui_xml/ams_path_sensors_overlay.xml",
    // What a dryer's spool places hold: a label the user keeps, nothing sent to the printer.
    "ui_xml/components/dryer_spool_row.xml",
    // A strip row picks which printed strip the First-Layer Coach judges; nothing is sent.
    "ui_xml/components/first_layer_strip_map.xml",
    "ui_xml/dryer_spool_place_menu.xml",
    "ui_xml/ams_loading_error_modal.xml",
    "ui_xml/ams_overview_panel.xml",
    "ui_xml/ams_panel.xml",
    "ui_xml/ams_recover_state_modal.xml",
    "ui_xml/ams_selector_menu.xml",
    "ui_xml/ams_slot_view.xml",
    // The tool map routes later tool changes; it moves nothing itself.
    "ui_xml/ams_tool_map_overlay.xml",
    "ui_xml/components/ams_tool_map_cell.xml",
    "ui_xml/ams_unit_card.xml",
    "ui_xml/ams_unit_tile.xml",
    "ui_xml/barcode_scanner_settings.xml",
    // A nozzle size moves nothing; the change plan refuses it while a job runs.
    "ui_xml/toolhead_flow_row.xml",
    "ui_xml/toolhead_size_row.xml",
    // A head's card: its rows above, and a max flow cap kept in the settings.
    "ui_xml/toolhead_card.xml",
    "ui_xml/bed_mesh_calibrate_modal.xml",
    "ui_xml/bed_mesh_panel.xml",
    "ui_xml/components/bed_mesh_intro_settings.xml",
    "ui_xml/bed_mesh_rename_modal.xml",
    "ui_xml/bed_mesh_save_config_modal.xml",
    "ui_xml/belt_names_modal.xml",
    "ui_xml/belt_settle_modal.xml",
    "ui_xml/belt_retest_menu.xml",
    "ui_xml/components/cal_intro_chip.xml",
    "ui_xml/components/calibration_intro.xml",
    "ui_xml/components/calibration_result.xml",
    "ui_xml/calibration_hub_overlay.xml",
    "ui_xml/components/calibration_run_option_chip.xml",
    "ui_xml/components/calibration_run_pick_row.xml",
    "ui_xml/components/calibration_run_prereq_row.xml",
    "ui_xml/calibration_hub_tile.xml",
    "ui_xml/calibration_pid_panel.xml",
    "ui_xml/calibration_zoffset_panel.xml",
    "ui_xml/wizard_frame_footer.xml",
    "ui_xml/wizard_frame_header.xml",
    "ui_xml/chamber_air_target_row.xml",
    "ui_xml/change_host_modal.xml",
    "ui_xml/color_picker_modal.xml",
    "ui_xml/color_picker_page.xml",
    "ui_xml/common_spool_tile.xml",
    "ui_xml/components/action_prompt_button.xml",
    "ui_xml/components/action_prompt_swatch.xml",
    "ui_xml/components/activity_chip.xml",
    "ui_xml/components/ams_edit_color_dots.xml",
    "ui_xml/components/ams_env_pill.xml",
    "ui_xml/components/ams_unit_detail.xml",
    "ui_xml/components/ams_loaded_card.xml",
    "ui_xml/components/ams_environment_indicator.xml",
    "ui_xml/components/ams_mini_status_frame.xml",
    "ui_xml/components/api_key_field.xml",
    "ui_xml/components/barcode_scanner_device_row.xml",
    "ui_xml/components/bed_check_modal.xml",
    "ui_xml/components/bed_drying_banner.xml",
    "ui_xml/components/bed_mesh_canvas_band.xml",
    "ui_xml/components/bed_mesh_profiles_card.xml",
    "ui_xml/components/buffer_status_modal.xml",
    "ui_xml/components/calib_tile.xml",
    "ui_xml/components/camera_config_modal.xml",
    "ui_xml/components/camera_fullscreen.xml",
    "ui_xml/components/capability_chip.xml",
    "ui_xml/components/carousel_arrow.xml",
    "ui_xml/components/chamber_fault_banner.xml",
    "ui_xml/components/chamber_stall_modal.xml",
    "ui_xml/components/check_option_row.xml",
    "ui_xml/components/choice_chip.xml",
    "ui_xml/components/clog_detection_config_modal.xml",
    "ui_xml/components/color_picker_cell.xml",
    "ui_xml/components/color_picker_chip.xml",
    "ui_xml/components/color_picker_keypad.xml",
    "ui_xml/components/color_picker_tabs.xml",
    "ui_xml/components/color_picker_view.xml",
    "ui_xml/components/color_swatch.xml",
    "ui_xml/components/context_menu_backdrop.xml",
    "ui_xml/components/context_menu_card.xml",
    "ui_xml/components/custom_color_swatch.xml",
    "ui_xml/components/dashboard_row.xml",
    "ui_xml/components/dashboard_tile.xml",
    "ui_xml/components/dialog_frame.xml",
    "ui_xml/components/exclude_object_map.xml",
    "ui_xml/components/exclude_object_rect.xml",
    "ui_xml/components/exclude_object_row.xml",
    "ui_xml/components/exclude_object_side_list.xml",
    "ui_xml/components/exclude_objects_button.xml",
    "ui_xml/components/fan_carousel_page.xml",
    "ui_xml/components/filament_catalog_add_row.xml",
    "ui_xml/components/filament_catalog_picker.xml",
    "ui_xml/components/filament_catalog_row.xml",
    "ui_xml/components/filament_catalog_selector.xml",
    "ui_xml/components/filament_mapping_tool_row.xml",
    "ui_xml/components/filament_material_group.xml",
    "ui_xml/components/filament_preset_button.xml",
    "ui_xml/components/heater_preset_button.xml",
    "ui_xml/components/heater_preset_strip.xml",
    "ui_xml/components/filament_slot_picker.xml",
    "ui_xml/components/filament_slot_picker_choice.xml",
    "ui_xml/components/filament_slot_picker_row.xml",
    "ui_xml/components/filament_source_row.xml",
    "ui_xml/components/filament_spool_card.xml",
    "ui_xml/components/filament_spool_preset_button.xml",
    "ui_xml/components/choice_button.xml",
    "ui_xml/components/filament_swatch.xml",
    "ui_xml/components/grid_edit_shield.xml",
    "ui_xml/components/heater_row.xml",
    "ui_xml/components/heater_rows.xml",
    "ui_xml/components/home_action_tile.xml",
    "ui_xml/components/home_layout_card.xml",
    "ui_xml/components/home_next_page_slot.xml",
    "ui_xml/components/home_page_container.xml",
    "ui_xml/components/icon_picker_cell.xml",
    "ui_xml/components/ipp_print_modal.xml",
    "ui_xml/components/job_queue_row.xml",
    "ui_xml/components/lock_screen.xml",
    "ui_xml/components/material_temps_row.xml",
    "ui_xml/components/motion_jog_arrows.xml",
    "ui_xml/components/motion_jog_arrows_home.xml",
    "ui_xml/components/motion_jog_modes.xml",
    "ui_xml/components/motion_jog_rows.xml",
    "ui_xml/components/motion_step_bar.xml",
    "ui_xml/components/multiselect_row.xml",
    "ui_xml/components/navbar_drying.xml",
    "ui_xml/components/navbar_estop.xml",
    "ui_xml/components/nozzle_temp_bed_row.xml",
    "ui_xml/components/nozzle_temp_row.xml",
    "ui_xml/components/option_tile.xml",
    "ui_xml/components/page_scroll_gutter.xml",
    "ui_xml/components/panel_widget_active_spool.xml",
    "ui_xml/components/panel_widget_bed_temperature.xml",
    "ui_xml/components/panel_widget_camera.xml",
    "ui_xml/components/panel_widget_chamber_temperature.xml",
    "ui_xml/components/panel_widget_clog_detection.xml",
    "ui_xml/components/panel_widget_control_buttons.xml",
    "ui_xml/components/panel_widget_dryer.xml",
    "ui_xml/components/panel_widget_exclude_map.xml",
    "ui_xml/components/panel_widget_fan.xml",
    "ui_xml/components/panel_widget_fan_stack.xml",
    "ui_xml/components/panel_widget_favorite_macro.xml",
    "ui_xml/components/panel_widget_filament.xml",
    "ui_xml/components/panel_widget_filament_buffer.xml",
    "ui_xml/components/panel_widget_filament_ops.xml",
    "ui_xml/components/panel_widget_files.xml",
    "ui_xml/components/panel_widget_firmware_restart.xml",
    "ui_xml/components/panel_widget_gcode_console.xml",
    "ui_xml/components/panel_widget_host_health.xml",
    "ui_xml/components/panel_widget_led.xml",
    "ui_xml/components/panel_widget_led_controls.xml",
    "ui_xml/components/panel_widget_lock.xml",
    "ui_xml/components/panel_widget_macros.xml",
    "ui_xml/components/panel_widget_maintenance.xml",
    "ui_xml/components/panel_widget_motion.xml",
    "ui_xml/components/panel_widget_network.xml",
    "ui_xml/components/panel_widget_notifications.xml",
    "ui_xml/components/panel_widget_power_device.xml",
    "ui_xml/components/panel_widget_preheat.xml",
    "ui_xml/components/panel_widget_print_stats.xml",
    "ui_xml/components/panel_widget_print_status.xml",
    "ui_xml/components/panel_widget_printer_image.xml",
    "ui_xml/components/panel_widget_printer_state.xml",
    "ui_xml/components/panel_widget_shutdown.xml",
    "ui_xml/components/panel_widget_speed_flow.xml",
    "ui_xml/components/panel_widget_temp_graph.xml",
    "ui_xml/components/panel_widget_temp_stack.xml",
    "ui_xml/components/panel_widget_temperature.xml",
    "ui_xml/components/panel_widget_thermistor.xml",
    "ui_xml/components/panel_widget_tips.xml",
    "ui_xml/components/panel_widget_tool_switcher.xml",
    "ui_xml/components/picker_option_row.xml",
    "ui_xml/components/pin_entry_modal.xml",
    "ui_xml/components/plugin_menu_column_row.xml",
    "ui_xml/components/plugin_menu_row.xml",
    "ui_xml/components/preflight_check_modal.xml",
    "ui_xml/components/preview_icon_button.xml",
    "ui_xml/components/preview_stack.xml",
    "ui_xml/components/print_gate_choice_modal.xml",
    "ui_xml/components/print_status_actions.xml",
    "ui_xml/components/print_status_job_stats.xml",
    "ui_xml/components/print_status_preview_card.xml",
    "ui_xml/components/print_status_printer_tile.xml",
    "ui_xml/components/print_status_readouts.xml",
    "ui_xml/components/print_status_tune.xml",
    "ui_xml/components/print_status_up_next.xml",
    "ui_xml/components/printer_switch_row.xml",
    "ui_xml/components/printer_type_row.xml",
    "ui_xml/components/progress_bar_estimate.xml",
    "ui_xml/components/spaghetti_detection_modal.xml",
    "ui_xml/components/speed_flow_part.xml",
    "ui_xml/components/spool_tag_lane_choice.xml",
    "ui_xml/components/spool_tag_source_choice.xml",
    "ui_xml/components/storage_consumer_row.xml",
    "ui_xml/components/temp_carousel_page.xml",
    "ui_xml/components/temp_graph_config_modal.xml",
    "ui_xml/components/temp_graph_series_row.xml",
    "ui_xml/components/theme_role_bar.xml",
    "ui_xml/components/thermistor_carousel_page.xml",
    "ui_xml/components/thermistor_picker_row.xml",
    "ui_xml/components/tile_color_grid.xml",
    "ui_xml/components/tool_switcher_face.xml",
    "ui_xml/components/tool_switcher_segment.xml",
    "ui_xml/components/tool_target_row.xml",
    "ui_xml/components/tune_pa_row.xml",
    "ui_xml/components/unclaimed_toolhead_modal.xml",
    "ui_xml/components/tune_speed_flow.xml",
    "ui_xml/components/tune_z_offset.xml",
    "ui_xml/components/tune_z_target_row.xml",
    "ui_xml/components/z_adjust_steps.xml",
    "ui_xml/components/unit_text_row.xml",
    "ui_xml/components/upgrade_banner.xml",
    "ui_xml/components/vendor_tile.xml",
    "ui_xml/components/widget_catalog_row.xml",
    "ui_xml/components/zone_row.xml",
    "ui_xml/components/zone_tab.xml",
    "ui_xml/console_panel.xml",
    "ui_xml/console_settings_overlay.xml",
    "ui_xml/crash_report_modal.xml",
    "ui_xml/create_filament_modal.xml",
    "ui_xml/create_vendor_modal.xml",
    "ui_xml/debug_bundle_modal.xml",
    "ui_xml/device_action_button.xml",
    "ui_xml/display_brightness_row.xml",
    "ui_xml/display_dim_row.xml",
    "ui_xml/display_screensaver_after_row.xml",
    "ui_xml/display_screensaver_row.xml",
    "ui_xml/display_sleep_row.xml",
    "ui_xml/estop_confirmation_dialog.xml",
    "ui_xml/exclude_object_modal.xml",
    // Chamber air modes only set fan speeds; fan_arc_core carries the dial's arc and icon.
    "ui_xml/fan_arc_core.xml",
    "ui_xml/fan_control_overlay.xml",
    "ui_xml/fan_dial.xml",
    "ui_xml/fan_rename_modal.xml",
    "ui_xml/fan_settings_row.xml",
    "ui_xml/fan_status_card.xml",
    "ui_xml/favorite_macro_config_modal.xml",
    "ui_xml/filament_mapping_modal.xml",
    "ui_xml/filament_panel.xml",
    "ui_xml/filament_product_edit_modal.xml",
    "ui_xml/form_field.xml",
    "ui_xml/hardware_issue_row.xml",
    "ui_xml/header_action.xml",
    "ui_xml/hidden_network_modal.xml",
    "ui_xml/history_dashboard_panel.xml",
    "ui_xml/history_detail_overlay.xml",
    "ui_xml/history_list_panel.xml",
    "ui_xml/history_list_row.xml",
    "ui_xml/home_layout_picker_modal.xml",
    "ui_xml/home_panel.xml",
    // A shell on the host: nothing here commands the printer through Klipper.
    "ui_xml/host_terminal_panel.xml",
    "ui_xml/info_qr_modal.xml",
    "ui_xml/ipv4_keep_modal.xml",
    // A print greys Apply and Use DHCP through the screen's own ipv4_job_held,
    // which a lost printer connection releases once stale.
    "ui_xml/ipv4_settings_overlay.xml",
    "ui_xml/job_queue_modal.xml",
    "ui_xml/klipper_recovery_dialog.xml",
    "ui_xml/label_printer_settings.xml",
    "ui_xml/layer_pause_modal.xml",
    "ui_xml/led_auto_color_swatches.xml",
    "ui_xml/led_control_overlay.xml",
    "ui_xml/led_list_chip.xml",
    "ui_xml/led_auto_state_row.xml",
    "ui_xml/led_macro_edit_form.xml",
    "ui_xml/led_macro_preset_row.xml",
    "ui_xml/led_picker.xml",
    "ui_xml/clock_face_picker.xml",
    "ui_xml/led_settings_overlay.xml",
    "ui_xml/led_white_tone.xml",
    "ui_xml/machine_limits_overlay.xml",
    "ui_xml/macro_buttons_overlay.xml",
    "ui_xml/maintenance_intervals_overlay.xml",
    "ui_xml/maintenance_task_overlay.xml",
    "ui_xml/macro_card.xml",
    "ui_xml/macro_panel.xml",
    "ui_xml/macro_param_modal.xml",
    "ui_xml/maintenance_overlay.xml",
    "ui_xml/material_temps_overlay.xml",
    "ui_xml/material_z_offset_overlay.xml",
    "ui_xml/material_zoffset_add_modal.xml",
    "ui_xml/modal_button_row.xml",
    "ui_xml/modal_dialog.xml",
    "ui_xml/modal_header.xml",
    "ui_xml/motion_settings_overlay.xml",
    "ui_xml/navigation_bar.xml",
    "ui_xml/network_settings_overlay.xml",
    "ui_xml/network_test_modal.xml",
    "ui_xml/notification_history_item.xml",
    "ui_xml/notification_history_panel.xml",
    "ui_xml/numeric_keypad_panel.xml",
    "ui_xml/overlay_backdrop.xml",
    "ui_xml/overlay_panel.xml",
    "ui_xml/plugin_feature_toggle_row.xml",
    "ui_xml/plugin_install_modal.xml",
    "ui_xml/power_device_picker.xml",
    "ui_xml/power_device_row.xml",
    "ui_xml/print_cancel_confirm_modal.xml",
    "ui_xml/print_completion_modal.xml",
    "ui_xml/print_cost_overlay.xml",
    "ui_xml/print_file_card.xml",
    "ui_xml/print_file_detail.xml",
    "ui_xml/print_file_list_row.xml",
    "ui_xml/print_select_panel.xml",
    "ui_xml/print_status_more_menu.xml",
    "ui_xml/print_status_panel.xml",
    "ui_xml/print_tune_panel.xml",
    "ui_xml/printer_dashboard_overlay.xml",
    "ui_xml/printer_image_list_item.xml",
    "ui_xml/printer_image_overlay.xml",
    "ui_xml/printer_image_tagger_overlay.xml",
    "ui_xml/printer_list_item.xml",
    "ui_xml/printer_list_overlay.xml",
    "ui_xml/printer_manager_overlay.xml",
    "ui_xml/printer_switch_interstitial.xml",
    "ui_xml/printer_switch_menu.xml",
    "ui_xml/probe_accuracy_modal.xml",
    "ui_xml/probe_config_edit_modal.xml",
    "ui_xml/probe_overlay.xml",
    "ui_xml/qr_scanner_overlay.xml",
    "ui_xml/restart_prompt_dialog.xml",
    "ui_xml/retraction_settings_overlay.xml",
    "ui_xml/runout_guidance_modal.xml",
    "ui_xml/runout_other_head_modal.xml",
    "ui_xml/screws_tilt_share_modal.xml",
    "ui_xml/security_settings_overlay.xml",
    "ui_xml/sensor_row.xml",
    "ui_xml/sensors_overlay.xml",
    "ui_xml/setting_action_row.xml",
    "ui_xml/setting_dropdown_row.xml",
    "ui_xml/setting_form_dropdown.xml",
    "ui_xml/setting_form_input.xml",
    "ui_xml/setting_form_macro_field.xml",
    "ui_xml/setting_macro_card.xml",
    "ui_xml/setting_row.xml",
    "ui_xml/setting_section_header.xml",
    "ui_xml/setting_slider_row.xml",
    "ui_xml/setting_state_row.xml",
    "ui_xml/setting_text_row.xml",
    "ui_xml/setting_toggle_row.xml",
    "ui_xml/setting_value_field.xml",
    "ui_xml/setting_value_row.xml",
    "ui_xml/settings_appearance_overlay.xml",
    "ui_xml/settings_connection_overlay.xml",
    "ui_xml/settings_display_overlay.xml",
    "ui_xml/settings_firmware_update_overlay.xml",
    "ui_xml/settings_hardware_overlay.xml",
    "ui_xml/settings_help_overlay.xml",
    "ui_xml/settings_language_time_overlay.xml",
    "ui_xml/settings_panel.xml",
    "ui_xml/settings_printing_overlay.xml",
    "ui_xml/settings_safety_overlay.xml",
    "ui_xml/settings_screen_sharing_overlay.xml",
    "ui_xml/settings_sound_overlay.xml",
    "ui_xml/settings_storage_overlay.xml",
    "ui_xml/settings_system_overlay.xml",
    "ui_xml/settings_touch_overlay.xml",
    "ui_xml/settings_updates_overlay.xml",
    "ui_xml/shutdown_modal.xml",
    "ui_xml/spool_assign_row.xml",
    "ui_xml/spool_tag_pick_modal.xml",
    "ui_xml/spool_wizard.xml",
    "ui_xml/spoolman_context_menu.xml",
    "ui_xml/spoolman_edit_modal.xml",
    "ui_xml/spoolman_panel.xml",
    "ui_xml/spoolman_settings.xml",
    "ui_xml/spoolman_spool_row.xml",
    "ui_xml/telemetry_data_overlay.xml",
    "ui_xml/telemetry_info_modal.xml",
    "ui_xml/telemetry_opt_in_row.xml",
    "ui_xml/text_edit_menu.xml",
    "ui_xml/text_entry_modal.xml",
    "ui_xml/theme_editor_menu.xml",
    "ui_xml/theme_editor_overlay.xml",
    "ui_xml/theme_preview_overlay.xml",
    "ui_xml/theme_save_as_modal.xml",
    "ui_xml/thermistor_configure_picker.xml",
    "ui_xml/unit_tile_configure_card.xml",
    "ui_xml/tile_edit_callout.xml",
    "ui_xml/timelapse_install_overlay.xml",
    "ui_xml/timelapse_player_overlay.xml",
    "ui_xml/timelapse_settings_overlay.xml",
    "ui_xml/timelapse_video_card.xml",
    "ui_xml/timelapse_videos_overlay.xml",
    "ui_xml/toast_notification.xml",
    "ui_xml/tool_switcher_picker.xml",
    "ui_xml/toolhead_preset_config_modal.xml",
    "ui_xml/touch_calibration_overlay.xml",
    "ui_xml/tour_overlay.xml",
    "ui_xml/tour_tooltip_card.xml",
    "ui_xml/update_channel_rows.xml",
    "ui_xml/update_download_modal.xml",
    "ui_xml/update_notify_modal.xml",
    "ui_xml/widget_catalog_overlay.xml",
    "ui_xml/wifi_network_item.xml",
    "ui_xml/wifi_password_modal.xml",
    "ui_xml/wizard_appearance.xml",
    "ui_xml/wizard_catalog_row.xml",
    "ui_xml/wizard_connection.xml",
    "ui_xml/wizard_container.xml",
    "ui_xml/wizard_fan_select.xml",
    "ui_xml/wizard_filament_row.xml",
    "ui_xml/wizard_filament_sensor_select.xml",
    "ui_xml/wizard_heater_select.xml",
    "ui_xml/wizard_language_chooser.xml",
    "ui_xml/wizard_led_select.xml",
    "ui_xml/wizard_preferences.xml",
    "ui_xml/wizard_printer_identify.xml",
    "ui_xml/wizard_screen_power.xml",
    "ui_xml/wizard_touch_calibration.xml",
    "ui_xml/wizard_vendor_row.xml",
    "ui_xml/wizard_wifi_setup.xml",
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

/// A control the user can operate. Component rows and event_cb elements both
/// spell their handler `callback="..."`; the rest are containers made clickable
/// and the primitive widgets that are clickable by nature.
bool declares_a_control(const std::string& xml) {
    for (const char* marker :
         {"callback=\"", "clickable=\"true\"", "<ui_button", "<lv_button", "<ui_switch",
          "<lv_switch", "<lv_slider", "<lv_dropdown", "<lv_checkbox", "<lv_roller", "<text_input",
          "<lv_textarea", "<modal_button_row"}) {
        if (xml.find(marker) != std::string::npos) {
            return true;
        }
    }
    return false;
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

struct GuardScan {
    size_t recognized = 0;   ///< moves_machine="true" attributes plus derived guards
    size_t spelled_true = 0; ///< moves_machine="true" attributes
    size_t attributes = 0;   ///< moves_machine attributes at any value
};

GuardScan scan_guards(const std::string& xml) {
    GuardScan scan;
    scan.spelled_true = count_occurrences(xml, kGuardAttribute);
    scan.recognized = scan.spelled_true;
    for (const DerivedGuard& derived : kDerivedGuards) {
        scan.recognized += count_occurrences(xml, derived.binding);
    }
    // A `moves_machine="$prop"` socket is the component plumbing that carries
    // a caller's decision, not a guard decision itself: the caller's literal
    // is what the census row at the call site counts, so subtract the socket
    // here or the template reads as carrying its own guard.
    scan.attributes =
        count_occurrences(xml, kGuardAttributeName) - count_occurrences(xml, kSocketGuard);
    return scan;
}

} // namespace

TEST_CASE("every control-bearing XML file is classified for toolhead safety",
          "[ui][xml][job_holds_machine]") {
    const std::vector<std::string> walked = walk_ui_xml();
    INFO("the suite runs from the repo root, where ui_xml/ is");
    REQUIRE_FALSE(walked.empty());

    std::set<std::string> classified;
    for (const GuardedFile& row : kGuardedFiles) {
        INFO(row.path << " appears twice in the census");
        REQUIRE(classified.insert(row.path).second);
    }
    for (const char* path : kNoMachineControlFiles) {
        INFO(path << " appears in both census tables");
        REQUIRE(classified.insert(path).second);
    }

    std::set<std::string> bears_controls;
    std::string unclassified;
    for (const std::string& path : walked) {
        if (!declares_a_control(read_xml(path))) {
            continue;
        }
        bears_controls.insert(path);
        if (classified.count(path) == 0) {
            unclassified += "\n  " + path;
        }
    }
    {
        INFO("These files declare a control and are in neither census table:"
             << unclassified
             << "\nAdd each to kGuardedFiles with the number of toolhead guards its controls "
                "carry, or to kNoMachineControlFiles to state that none of them commands the "
                "printer.");
        REQUIRE(unclassified.empty());
    }

    std::string stale;
    for (const std::string& path : classified) {
        if (bears_controls.count(path) == 0) {
            stale += "\n  " + path;
        }
    }
    INFO("These census rows name a file that is gone or no longer declares a control:"
         << stale << "\nDrop the row.");
    REQUIRE(stale.empty());
}

TEST_CASE("no XML disables a control on the raw print_active subject",
          "[ui][xml][job_holds_machine]") {
    for (const std::string& path : walk_ui_xml()) {
        for (const std::string& bind : state_binds(read_xml(path))) {
            if (bind.find(kDisabled) == std::string::npos) {
                continue;
            }
            INFO(path << " disables a control on print_active, which reads 0 throughout a "
                         "host-side pre-print block while the toolhead homes and probes: "
                      << bind);
            REQUIRE(bind.find("print_active") == std::string::npos);
        }
    }
}

TEST_CASE("each guarded file carries exactly the toolhead guards its census row pins",
          "[ui][xml][job_holds_machine]") {
    for (const GuardedFile& row : kGuardedFiles) {
        const std::string xml = read_xml(row.path);
        INFO("reading " << row.path);
        REQUIRE_FALSE(xml.empty());

        const GuardScan scan = scan_guards(xml);
        {
            INFO(row.path << " carries " << scan.attributes << " moves_machine attributes but "
                          << scan.spelled_true
                          << " spelled \"true\". Every other value installs no guard, or "
                             "installs one while reading as a refusal - the engine treats "
                             "everything but the literal \"false\" as true. Spell it "
                             "\"true\" or drop the attribute.");
            REQUIRE(scan.attributes == scan.spelled_true);
        }
        INFO(row.path << " pins " << row.guards << " toolhead guards and carries "
                      << scan.recognized
                      << ". If a control was legitimately added or removed, update the row - the "
                         "number being written down is what makes a silent drop visible.");
        REQUIRE(scan.recognized == static_cast<size_t>(row.guards));
    }
}

TEST_CASE("a file classified as commanding nothing carries no toolhead guard",
          "[ui][xml][job_holds_machine]") {
    helix::test::SampleChecks samples;
    size_t files = 0;
    for (const char* path : kNoMachineControlFiles) {
        const std::string xml = read_xml(path);
        ++files;
        SAMPLE_REQUIRE(samples, !xml.empty(), std::string("reading ") + path);
        const GuardScan scan = scan_guards(xml);
        const std::string label =
            std::string(path) + " carries " + std::to_string(scan.attributes) +
            " moves_machine attributes and " + std::to_string(scan.recognized - scan.spelled_true) +
            " derived guards, so a control in it does command the printer. "
            "Move its row to kGuardedFiles with that count.";
        SAMPLE_REQUIRE(samples, scan.attributes == 0, label);
        SAMPLE_REQUIRE(samples, scan.recognized == 0, label);
    }
    samples.done(files * 3);
}

TEST_CASE("every forwarded toolhead guard names a prop its component declares",
          "[ui][xml][job_holds_machine]") {
    // A `moves_machine="$prop"` socket installs the caller's guard only while
    // the name matches a declared prop: a misspelt one expands to nothing and
    // every caller's guard drops without a count changing anywhere.
    size_t sockets = 0;
    for (const std::string& path : walk_ui_xml()) {
        const std::string xml = read_xml(path);
        const std::string socket = kSocketGuard;
        for (size_t pos = 0; (pos = xml.find(socket, pos)) != std::string::npos;
             pos += socket.size()) {
            const size_t start = pos + socket.size();
            const size_t end = xml.find('"', start);
            REQUIRE(end != std::string::npos);
            const std::string prop = xml.substr(start, end - start);
            ++sockets;
            INFO(path << " forwards moves_machine=\"$" << prop << "\" but declares no <prop name=\""
                      << prop << "\">");
            CHECK(xml.find("<prop name=\"" + prop + "\"") != std::string::npos);
        }
    }
    CHECK(sockets > 0);
}

TEST_CASE("every derived toolhead guard names the test that proves its subject",
          "[ui][xml][job_holds_machine]") {
    namespace fs = std::filesystem;
    std::string tests;
    for (const auto& entry : fs::directory_iterator("tests/unit")) {
        // This file names every proof in the allowlist itself.
        if (entry.path().extension() == ".cpp" &&
            entry.path().filename() != "test_job_holds_machine.cpp") {
            tests += read_xml(entry.path().generic_string());
        }
    }
    REQUIRE_FALSE(tests.empty());
    for (const DerivedGuard& derived : kDerivedGuards) {
        INFO(derived.binding << " is allowlisted as a toolhead guard, but no test under "
                                "tests/unit/ is named \""
                             << derived.proof << "\"");
        CHECK(tests.find(std::string("\"") + derived.proof + "\"") != std::string::npos);
    }
}

TEST_CASE("a derived toolhead guard sits only on the controls its entry names",
          "[ui][xml][job_holds_machine]") {
    for (const std::string& path : walk_ui_xml()) {
        const std::string xml = read_xml(path);
        for (const DerivedGuard& derived : kDerivedGuards) {
            const std::string binding = derived.binding;
            for (size_t at = 0; (at = xml.find(binding, at)) != std::string::npos;
                 at += binding.size()) {
                // The control is the nearest name= before the binding.
                const size_t name_at = xml.rfind("name=\"", at);
                std::string widget;
                if (name_at != std::string::npos) {
                    const size_t start = name_at + 6;
                    widget = xml.substr(start, xml.find('"', start) - start);
                }
                bool listed = false;
                for (size_t i = 0; i < derived.use_count; ++i) {
                    listed |= path == derived.uses[i].file && widget == derived.uses[i].widget;
                }
                INFO(path << ": " << widget << " carries " << binding
                          << ", which is allowlisted only for the controls its kDerivedGuards "
                             "entry names. A control that moves the machine carries "
                             "moves_machine=\"true\".");
                CHECK(listed);
            }
        }
    }
}

TEST_CASE("no XML names the job_holds_machine subject", "[ui][xml][job_holds_machine]") {
    // The guard arrives by construction from moves_machine, on the element
    // itself and composed with whatever else drives its state. A layout that
    // spells the subject is either binding it by hand - which rots, and which
    // no census row counts - or claiming a guard in prose without carrying one.
    // Counting occurrences over the whole file rather than inspecting
    // <bind_state_* elements is what makes a
    // <bind_flag_if_eq subject="job_holds_machine"/> visible.
    for (const std::string& path : walk_ui_xml()) {
        const size_t mentions = count_occurrences(read_xml(path), kSubject);
        INFO(path << " names job_holds_machine " << mentions
                  << " times. Carry the guard as moves_machine=\"true\" on the control, and "
                     "say the rest in words that are not the subject name.");
        REQUIRE(mentions == 0);
    }
}
