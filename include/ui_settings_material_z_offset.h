// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_settings_material_z_offset.h
 * @brief Settings > Printing > Z Offset by Material: the opt-in toggle, each
 *        common material's offset with its usual bed temperature and stored-mesh
 *        mark, and the one-time setup where the printer has no storage for it
 *        (prestonbrown/helixscreen#2142).
 */

#pragma once

#include "ui_widget_ref.h"

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "overlay_base.h"
#include "print_start_analyzer.h"
#include "subject_managed_panel.h"

#include <array>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace helix::settings {

/// The offset a per-material Z offset may be set to, in mm either side of zero, on the
/// screen's keypad and from a browser, and its decimals. A stored value outside it (saved
/// before the bound was this narrow, or by hand) is kept and applied as stored; the page
/// shows it as out of range so it is entered again. The machine-wide Z offset has bounds
/// of its own.
inline constexpr double kMaterialZOffsetMaxMm = 1.0;
inline constexpr int kZOffsetDecimals = 3;

/// @p mm in the microns a save stores, rounded half away from zero. Pure.
[[nodiscard]] int zoffset_microns(double mm);

/// Whether a stored offset lies inside kMaterialZOffsetMaxMm. Pure.
[[nodiscard]] bool zoffset_in_range(int microns);

/// A row's value as the screen shows it, translated: "+0.050 mm", "Not set", or a stored
/// value outside the bound marked "(out of range)".
[[nodiscard]] std::string zoffset_value_text(std::optional<int> microns);

/// The setup's lines of code, shown as written in every language. The material sits in
/// quotes: "PLA Silk" is one value, and an unquoted space aborts the print.
inline constexpr const char* kZOffsetMacroLine =
    "HELIX_MATERIAL_OFFSET MATERIAL=\"{params.MATERIAL|default(\"\")}\"";
inline constexpr const char* kZOffsetSlicerLine = "MATERIAL=\"{filament_type[initial_extruder]}\"";
/// Where the firmware keeps the start macro: the slicer's start G-code, after its start line.
inline constexpr const char* kZOffsetManagedLine =
    "HELIX_MATERIAL_OFFSET MATERIAL=\"{filament_type[initial_extruder]}\"";

/// The offset stored for a row's material (@p row_material "DEFAULT" is the fallback
/// entry), in microns; nullopt when the printer keeps none for it.
std::optional<int> zoffset_stored_microns(const std::string& row_material);

/// Every row the screen lists, in order: "DEFAULT", the common materials, then each
/// other material the printer stores an offset for (or has just been given one),
/// named as display_name() writes its key. Provider-neutral: the table's keys decide.
[[nodiscard]] std::vector<std::string> zoffset_row_materials();

/// @p material as part of a widget or subject name: letters and digits lower-cased, every
/// other character an underscore escape (`_` itself `__`), so no two materials share a name.
[[nodiscard]] std::string zoffset_name_part(const std::string& material);

/// The note under a row, translated: the material's usual bed temperature, or what the
/// DEFAULT entry is for.
std::string zoffset_row_note(const std::string& row_material);

/// What a row's keypad confirm runs, on the screen and from a browser: @p mm rounded to
/// microns, saved for the row's material through the state's one-at-a-time queue.
/// @p done gets the state's user-facing message on the main thread.
void save_zoffset_mm(const std::string& row_material, double mm,
                     std::function<void(bool ok, const std::string& message)> done);

class MaterialZOffsetOverlay : public OverlayBase {
  public:
    /// The common materials every printer lists first: DEFAULT, then these in order.
    static constexpr std::array<const char*, 8> kMaterials = {"DEFAULT", "PLA", "PETG", "ABS",
                                                              "ASA",     "TPU", "PA",   "PC"};

    void init_subjects() override;
    void register_callbacks() override;

    const char* get_name() const override {
        return "Z Offset by Material";
    }
    bool destroy_on_close() const override {
        return true;
    }

    lv_obj_t* create(lv_obj_t* parent) override;

    /// Open the keypad for @p material's offset ("DEFAULT" for the fallback).
    void edit_offset(const std::string& material);

    /// "Add material": ask for a name, then for its offset.
    void show_add_material();
    void confirm_add_material();
    void cancel_add_material();

    /// Whether the print start macro calls the helper, as the page last read it;
    /// nullopt until it has (setup_steps counts that as not done).
    [[nodiscard]] std::optional<bool> print_start_calls() const {
        return print_start_calls_;
    }

    /// Whether the firmware keeps PRINT_START, so the slicer's start G-code calls the helper.
    [[nodiscard]] bool start_managed() const {
        return start_case_ == 2;
    }

  protected:
    void before_show() override;
    void on_ui_destroyed() override;
    void on_activate() override;

  private:
    void refresh_values();
    /// Publish which setup steps are still to do.
    void refresh_setup_steps();
    /// Read the print start macro to see whether it calls the helper yet.
    void check_print_start();
    /// Read the config files to see how the missing call can be added.
    void check_start_macro();

    /// One row's subjects, named for its material. A deque keeps every entry at its address
    /// (the subjects and the name strings the XML keeps point into it), and an entry stays
    /// for the overlay's life so a row rebuilt later binds the same subjects.
    struct RowSubjects {
        std::string material;
        std::string value_name, note_name, mesh_name;
        helix::Subject value{}, note{}, mesh{};
        char value_buf[64]{};
        char note_buf[96]{};
    };
    RowSubjects& row_subjects(const std::string& material);
    /// Rebuild the row widgets when the printer's materials changed.
    void rebuild_rows();

    SubjectManager subjects_;
    std::deque<RowSubjects> row_subjects_;
    std::vector<std::string> shown_materials_;
    helix::ui::WidgetRef add_modal_;
    /// The setup's two lines of code, shown as written in every language.
    helix::Subject macro_line_subject_{};
    helix::Subject slicer_line_subject_{};
    char macro_line_buf_[96]{};
    char slicer_line_buf_[64]{};
    /// 1 while a setup step is still to do: adding the helper call to
    /// PRINT_START, and having the slicer pass the material.
    helix::Subject step_print_start_subject_{};
    helix::Subject step_slicer_subject_{};
    /// 1 while the firmware keeps the start macro: one step for the slicer's start G-code.
    helix::Subject step_managed_subject_{};
    /// How step 2 is done: 0 by hand, 1 by "Add It for Me", 2 by the slicer's start G-code.
    helix::Subject start_case_subject_{};
    helix::Subject start_reason_subject_{};
    helix::Subject managed_line_subject_{};
    char start_reason_buf_[160]{};
    char managed_line_buf_[96]{};
    int start_case_ = 0;
    AsyncLifetimeGuard config_lifetime_;
    /// Whether the print start macro calls the helper; nullopt until read.
    std::optional<bool> print_start_calls_;
    helix::PrintStartAnalyzer analyzer_;
    std::string editing_title_; ///< The open keypad's title
    ObserverGuard rev_observer_;
};

inline MaterialZOffsetOverlay& get_material_z_offset_overlay() {
    return lazy_global<MaterialZOffsetOverlay>("MaterialZOffsetOverlay");
}

} // namespace helix::settings
