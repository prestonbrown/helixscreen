// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_head_picker.h"

#include "core/observer_guard.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "i_moonraker_api.h"
#include "overlay_base.h"
#include "pa_tuning.h"
#include "subject_managed_panel.h"
#include "tool_state.h"

#include <lvgl.h>
#include <string>
#include <vector>

/**
 * @file ui_overlay_pa_tuning.h
 * @brief The setup of the nonlinear pressure advance tuner
 *
 * Opened from the pressure advance test on a printer whose firmware offers a
 * nonlinear model. The user picks the head, the material and the extruder kind;
 * Start hands them to the guided towers (ui_overlay_pa_nonlinear.h). Nothing
 * prints and nothing is sent to the printer from here.
 *
 * ## Subject bindings
 *
 * - pa_tune_multi_tool / pa_tune_tool_count / pa_tune_tool_selected_N
 * - pa_tune_preset_selected_N, pa_tune_preset_temp_N (string)
 * - pa_tune_kind (int) - ExtruderKind
 * - pa_tune_can_start (int)
 * - pa_tune_error (string), pa_tune_has_error (int): 1 while it says something
 * - pa_tune_time_line / pa_tune_time_sub (string): the footer
 * - pa_tune_material_temps (string)
 * - pa_tune_nl_pass_count, pa_tune_nl_pass_N / pa_tune_nl_look_N (string): the towers;
 *   pa_tune_nl_look_short_N, the look in a few words for the smallest screens
 * - pa_tune_nl_accel, pa_tune_flow_note (string), pa_tune_flow_state (int)
 */
namespace helix::ui {

class PaTuningOverlay : public OverlayBase {
  public:
    static constexpr int kPresetSlots = 4;

    PaTuningOverlay() = default;
    ~PaTuningOverlay() override;

    void init_subjects() override;
    void deinit_subjects();
    void register_callbacks() override;

    const char* get_name() const override {
        return "PA Tuning";
    }
    const char* xml_component() const override {
        return "pa_tuning_overlay";
    }

    void on_activate() override;
    void cleanup() override;

    void set_api(IMoonrakerAPI* api) {
        api_ = api;
    }

    /// Which extruder and tool a head choice means. Pure, for tests.
    struct HeadChoice {
        int tool;
        std::string extruder;
    };
    /// Why the towers cannot start on @p params' head, or empty when they can. A
    /// tower aimed at a tool needs the command that mounts that tool's head;
    /// without it the tower would heat one head and print through whichever
    /// is on the carriage.
    static std::string head_mount_refusal(const helix::pa::TestPrintParams& params);

    static HeadChoice choose_head(const std::vector<PhysicalHead>& heads, bool multi_extruder,
                                  int selected, int active_tool,
                                  const std::string& active_extruder);

    //
    // Test seams
    //
    void start_tuning_for_test() {
        start_tuning();
    }
    [[nodiscard]] std::string error_for_test() {
        return lv_subject_get_string(&error_);
    }
    /// A head chip.
    void select_head_for_test(int head) {
        select_head(head);
    }
    /// A material chip.
    void select_preset_for_test(int slot) {
        select_preset(slot);
    }
    int selected_preset_for_test() const {
        return selected_preset_;
    }
    int nozzle_temp_for_test() const {
        return nozzle_temp_;
    }

  private:
    void refresh_setup();
    void refresh_presets();
    void set_kind(helix::pa::ExtruderKind kind);
    /// Hand the chosen head, temperatures and extruder kind to the guided towers.
    void start_tuning();
    /// Whether the chosen head's firmware offers a nonlinear model.
    bool head_runs_model() const;
    /// The toolhead's max_accel, which the towers print at, into the acceleration note.
    void query_max_accel();
    void refresh_accel_note();
    /// How the towers' speeds meet the material's flow limit.
    void refresh_flow_note(const helix::pa::TestPrintParams& params);
    void set_error(const std::string& message);
    helix::pa::TestPrintParams build_params() const;
    /// The extruder heater and the tool to select for the chosen head.
    using ChosenHead = HeadChoice;
    ChosenHead chosen_head() const;
    /// Pick the material chip and temperatures from the chosen head's loaded
    /// spool, unless the user has tapped a chip.
    void pick_loaded_material();
    /// The head chip @p head: its own spool picks the material again.
    void select_head(int head);
    /// The material chip @p slot: it stays picked across head changes.
    void select_preset(int slot);

    IMoonrakerAPI* api_ = nullptr;

    HeadPicker heads_;
    int selected_preset_ = 0;
    /// The user tapped a material chip; until the screen closes, the loaded
    /// spool no longer picks one.
    bool preset_picked_ = false;
    int nozzle_temp_ = 210;
    int bed_temp_ = 60;
    helix::pa::ExtruderKind kind_ = helix::pa::ExtruderKind::DirectDrive;
    /// The toolhead's max_accel, mm/s²; 0 until the printer has said.
    double max_accel_ = 0.0;

    SubjectManager subjects_;

    helix::Subject preset_selected_[kPresetSlots]{};
    helix::Subject preset_temp_[kPresetSlots]{};
    char preset_temp_buf_[kPresetSlots][24] = {};
    helix::Subject kind_subject_{};
    helix::Subject nl_accel_{};
    char nl_accel_buf_[192] = {};
    /// How the towers' speeds meet the max volumetric flow; "" while it is unknown.
    helix::Subject flow_note_{};
    char flow_note_buf_[256] = {};
    /// 0 no note, 1 a note, 2 a warning: the printer's own speeds are over the limit.
    helix::Subject flow_state_{};
    helix::Subject can_start_{};

    helix::Subject error_{};
    char error_buf_[256] = {};
    helix::Subject has_error_{};

    /// Direct drive prints three towers, Bowden four.
    static constexpr int kNlPassCards = 4;
    helix::Subject nl_pass_count_{};
    helix::Subject time_line_{};
    char time_line_buf_[64] = {};
    helix::Subject time_sub_{};
    char time_sub_buf_[96] = {};
    helix::Subject material_temps_{};
    char material_temps_buf_[32] = {};
    helix::Subject nl_pass_[kNlPassCards]{};
    char nl_pass_buf_[kNlPassCards][48] = {};
    helix::Subject nl_look_[kNlPassCards]{};
    char nl_look_buf_[kNlPassCards][64] = {};
    helix::Subject nl_look_short_[kNlPassCards]{};
    char nl_look_short_buf_[kNlPassCards][64] = {};
    helix::Subject nl_thumb_[kNlPassCards]{};

    ObserverGuard active_tool_observer_;
};

inline PaTuningOverlay& get_global_pa_tuning_overlay() {
    return lazy_global<PaTuningOverlay>("PaTuningOverlay");
}

/// Open the nonlinear tuner's setup on top of @p parent_screen.
void open_pa_tuning_overlay(lv_obj_t* parent_screen, IMoonrakerAPI* api);

} // namespace helix::ui
