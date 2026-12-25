// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_filament_mapping_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_fonts.h"
#include "ui_nav.h"
#include "ui_row_text.h"
#include "ui_swatch.h"
#include "ui_utils.h"

#include "ams_remap.h"
#include "ams_state.h"
#include "core/static_subject_registry.h"
#include "core/subject.h"
#include "display_numbering.h"
#include "lvgl.h"
#include "settings_manager.h"
#include "subject_managed_panel.h"
#include "system/usage_actions.h"
#include "theme_manager.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

namespace helix::ui {

// One tool row per tool in the file, each an XML component; the toggle row
// above them is built in C++.
namespace {
constexpr int kToolLabelMinW = 32;
constexpr lv_opa_t kSwatchBorderOpa = 30;

// Process-wide, not per-instance: the tree is deleted after the page's slide-out, so
// instance-owned subjects would die under bound labels. StaticSubjectRegistry tears them
// down before lv_deinit().
struct NoteSubjects {
    helix::Subject text{};
    helix::Subject visible{};
    helix::Subject auto_mode{}; ///< 1 while rows follow the auto color map
    helix::Subject prints{};    ///< 1 when confirming starts a print: the action reads Print

    char text_buf[512] = {};
    SubjectManager manager;
    bool initialized = false;
};

NoteSubjects& note_subjects() {
    static NoteSubjects s;
    return s;
}

void init_note_subjects() {
    auto& s = note_subjects();
    if (s.initialized) {
        return;
    }
    UI_MANAGED_SUBJECT_STRING_N(s.text, s.text_buf, sizeof(s.text_buf), "", "filament_mapping_note",
                                s.manager);
    UI_MANAGED_SUBJECT_INT(s.visible, 0, "filament_mapping_note_visible", s.manager);
    UI_MANAGED_SUBJECT_INT(s.auto_mode, 0, "filament_mapping_auto", s.manager);
    UI_MANAGED_SUBJECT_INT(s.prints, 0, "filament_mapping_prints", s.manager);
    s.initialized = true;
    StaticSubjectRegistry::instance().register_deinit("FilamentMappingOverlay", []() {
        auto& n = note_subjects();
        n.manager.deinit_all();
        n.initialized = false;
    });
}
} // namespace

// The XML binds these at creation, so they must exist before show().
FilamentMappingOverlay::FilamentMappingOverlay() {
    init_note_subjects();
}

void FilamentMappingOverlay::register_callbacks() {
    register_xml_callbacks({
        {"filament_mapping_row_cb", row_clicked_cb},
        {"filament_mapping_auto_toggle_cb", auto_toggle_cb},
        {"filament_mapping_confirm_cb",
         [](lv_event_t* e) {
             if (auto* self = from_event<FilamentMappingOverlay>(e))
                 self->confirm();
         }},
        // Leaving unconfirmed is what reverts the picks, by this button or by Back.
        {"filament_mapping_cancel_cb",
         [](lv_event_t* e) {
             if (auto* self = from_event<FilamentMappingOverlay>(e))
                 self->close();
         }},
    });
}

// Configuration

void FilamentMappingOverlay::set_tool_info(const std::vector<helix::GcodeToolInfo>& tools) {
    tool_info_ = tools;
}

void FilamentMappingOverlay::set_available_slots(const std::vector<helix::AvailableSlot>& slots) {
    available_slots_ = slots;
}

void FilamentMappingOverlay::set_mappings(std::vector<helix::ToolMapping> mappings) {
    mappings_ = std::move(mappings);
}

void FilamentMappingOverlay::set_on_mappings_updated(MappingsUpdatedCallback cb) {
    on_updated_cb_ = std::move(cb);
}

void FilamentMappingOverlay::set_start_macro_note(std::string note) {
    start_macro_note_ = std::move(note);
}

void FilamentMappingOverlay::set_starts_print(bool starts_print, std::function<bool()> may_start) {
    starts_print_ = starts_print;
    may_start_ = std::move(may_start);
}

// Page lifecycle

bool FilamentMappingOverlay::open(lv_obj_t* parent) {
    if (is_visible()) {
        if (helix::nav::is_open(get_root())) {
            return false;
        }
        // A tree the nav stack no longer holds was torn down behind the page.
        destroy_overlay_ui();
    }
    auto_color_map_ = SettingsManager::instance().get_auto_color_map();

    // Snapshot so a close without confirming can revert. BOTH halves: the toggle writes the
    // preference straight through to SettingsManager (it has to: the rows rebuild in the
    // new mode immediately), which makes changing it a side effect of merely LOOKING at
    // what the other mode would do.
    original_mappings_ = mappings_;
    original_auto_color_map_ = auto_color_map_;
    confirmed_ = false;
    return show(parent);
}

void FilamentMappingOverlay::before_show() {
    // Published on every show: the subjects are shared by every instance, so a note left
    // from one caller must not reach another's page. Visibility is published by
    // rebuild_rows(), which every change to the picks goes through.
    lv_subject_set_string(&note_subjects().text, start_macro_note_.c_str());
    lv_subject_set_int(&note_subjects().prints, starts_print_ ? 1 : 0);

    tool_list_ = lv_obj_find_by_name(get_root(), "mapping_tool_rows");
    if (!tool_list_) {
        spdlog::warn("[FilamentMappingOverlay] Could not find mapping_tool_rows widget");
        return;
    }

    rebuild_rows();

    spdlog::debug("[FilamentMappingOverlay] Shown with {} tools, {} slots, auto_color_map={}",
                  tool_info_.size(), available_slots_.size(), auto_color_map_);
}

void FilamentMappingOverlay::on_activate() {
    OverlayBase::on_activate();
    // Print Status can cover the page and hand it back; the rows follow the picks as they are.
    if (tool_list_) {
        rebuild_rows();
    }
}

void FilamentMappingOverlay::on_deactivating(DeactivateReason reason) {
    // The picker is a popup on the screen: it goes when the page does.
    slot_picker_.hide();
    // The file page re-reads the saved auto-color setting the moment it is back, so a
    // close that answered nothing restores it now, not after the slide-out.
    if (!confirmed_ &&
        (reason == DeactivateReason::NavigateAway || reason == DeactivateReason::Shutdown)) {
        revert();
    }
}

bool FilamentMappingOverlay::already_open() const {
    return is_visible() && helix::nav::is_open(get_root());
}

void FilamentMappingOverlay::confirm() {
    // A second tap while the close is out answers nothing more.
    if (confirmed_) {
        return;
    }
    if (starts_print_ && may_start_ && !may_start_()) {
        return;
    }
    confirmed_ = true;
    helix::usage::count(helix::usage::Action::FilamentMappingConfirmed);

    // The caller works on the screen beneath, which is active again once the page is gone.
    auto callback = std::move(on_updated_cb_);
    on_updated_cb_ = nullptr;
    auto answer = [callback, mappings = mappings_]() {
        if (callback) {
            callback(mappings);
        }
    };
    if (!helix::nav::go_back_then("FilamentMappingOverlay::confirmed", answer)) {
        answer();
    }
}

void FilamentMappingOverlay::on_dismissed() {
    if (!confirmed_) {
        revert();
    }
    confirmed_ = false;
    tool_list_ = nullptr;
}

void FilamentMappingOverlay::revert() {
    mappings_ = original_mappings_;

    // The persisted preference is part of what a cancel undoes: the toggle
    // writes it straight through, so a flip made only to see the other mode
    // would otherwise stick for every future print, on every backend that can
    // reach this picker. Written only when it changed, so a plain Cancel does
    // not churn the settings file.
    if (auto_color_map_ != original_auto_color_map_) {
        SettingsManager::instance().set_auto_color_map(original_auto_color_map_);
        auto_color_map_ = original_auto_color_map_;
    }
}

// Row building

void FilamentMappingOverlay::rebuild_rows() {
    lv_subject_set_int(
        &note_subjects().visible,
        helix::printer::start_macro_note_shown(!start_macro_note_.empty(), mappings_) ? 1 : 0);
    lv_subject_set_int(&note_subjects().auto_mode, auto_color_map_ ? 1 : 0);
    if (!tool_list_) {
        return;
    }

    // Hide picker before destroying trigger widgets it may reference
    slot_picker_.hide();

    helix::ui::safe_clean_children(tool_list_);

    trigger_widgets_.clear();
    trigger_widgets_.resize(mappings_.size(), nullptr);

    for (size_t i = 0; i < mappings_.size(); ++i) {
        create_tool_row(static_cast<int>(i));
    }
}

lv_obj_t* FilamentMappingOverlay::create_tool_row(int tool_index) {
    if (!tool_list_ || tool_index < 0 || tool_index >= static_cast<int>(mappings_.size()) ||
        tool_index >= static_cast<int>(tool_info_.size())) {
        return nullptr;
    }

    const auto& mapping = mappings_[static_cast<size_t>(tool_index)];
    const auto& tool = tool_info_[static_cast<size_t>(tool_index)];

    // Row layout lives in ui_xml/components/filament_mapping_tool_row.xml.
    // C++ passes the row's shape as props, sets its texts (a tool name,
    // material or lane label is data, and may begin with '#') and paints its
    // swatches; auto-color mode reaches every row through filament_mapping_auto.
    const auto* mapped = find_mapped_slot(mapping);
    const bool multi_tool = tool_info_.size() > 1;
    const bool mapped_to_empty = mapped && mapped->is_empty;
    const char* chosen = !mapped ? "none" : (mapped->is_empty ? "empty" : "filled");
    const char* attrs[] = {
        "tool_shown",     multi_tool ? "1" : "0",
        "material_shown", tool.material.empty() ? "0" : "1",
        "chosen",         chosen,
        "warn",           (mapping.material_mismatch || mapped_to_empty) ? "1" : "0",
        nullptr};
    auto* row =
        static_cast<lv_obj_t*>(lv_xml_create(tool_list_, "filament_mapping_tool_row", attrs));
    if (!row) {
        return nullptr;
    }
    // DECLARATIVE_OK: per-item payload on a generated row, read by row_clicked_cb.
    lv_obj_set_user_data(row, reinterpret_cast<void*>(static_cast<intptr_t>(tool_index)));

    if (multi_tool) {
        set_row_label_text(row, "tool_label", helix::ui::tool_label(tool.tool_index).c_str());
    }
    set_row_label_text(row, "material_label", tool.material.c_str());
    set_row_label_text(row, "slot_text", get_slot_display_text(mapping).c_str());

    lv_color_t gcode_color = lv_color_hex(tool.color_rgb);
    if (auto* expected_swatch = helix::ui::find_required(row, "expected_swatch", get_name())) {
        helix::ui::apply_swatch_color(expected_swatch, tool.color_rgb, "");
    }
    if (multi_tool) {
        if (auto* tool_label = helix::ui::find_required(row, "tool_label", get_name())) {
            // DECLARATIVE_OK: contrast against this row's own G-code color.
            lv_obj_set_style_text_color(tool_label,
                                        theme_manager_get_contrast_adjusted_text(
                                            theme_manager_get_color("text"), gcode_color),
                                        0);
        }
    }

    trigger_widgets_[static_cast<size_t>(tool_index)] =
        helix::ui::find_required(row, "trigger", get_name());

    if (mapped && !mapped->is_empty) {
        if (auto* chosen_swatch = helix::ui::find_required(row, "chosen_swatch", get_name())) {
            helix::ui::apply_swatch_color(
                chosen_swatch, mapped->color_rgb, mapped->multi_color_hexes,
                helix::ui::swatch_finish(mapped->finish), mapped->translucent);
        }
    } else if (mapped_to_empty) {
        if (auto* empty_swatch = helix::ui::find_required(row, "chosen_swatch_empty", get_name())) {
            helix::ui::clear_swatch_color(empty_swatch);
        }
    }

    return row;
}

// Display text helpers

const helix::AvailableSlot*
FilamentMappingOverlay::find_mapped_slot(const helix::ToolMapping& mapping) const {
    return helix::FilamentMapper::resolve_mapped_slot(mapping, available_slots_);
}

std::string FilamentMappingOverlay::get_slot_display_text(const helix::ToolMapping& mapping) const {
    if (mapping.is_auto) {
        return lv_tr("Auto");
    }

    if (!mapping.names_source()) {
        return lv_tr("Unmapped");
    }

    const auto* slot = find_mapped_slot(mapping);
    if (slot) {
        return helix::FilamentMapper::format_slot_label(*slot);
    }

    // No AvailableSlot here to carry a noun, so the active printer answers for
    // it. lane_label() spells the whole label, so there is no buffer here for a
    // translated noun to overrun.
    if (mapping.mapped_slot == helix::ui::kExternalSpoolSlot) {
        return helix::FilamentMapper::external_spool_name();
    }
    return helix::ui::active_tool_lane_label(helix::ui::active_lane_noun(), mapping.mapped_slot);
}

// Row tap -> slot picker

void FilamentMappingOverlay::row_clicked_cb(lv_event_t* e) {
    auto* self = from_event<FilamentMappingOverlay>(e);
    if (!self) {
        return;
    }
    auto* row = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    self->on_row_tapped(static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(row))));
}

void FilamentMappingOverlay::on_row_tapped(int tool_index) {
    if (tool_index < 0 || tool_index >= static_cast<int>(tool_info_.size())) {
        return;
    }

    const auto& tool = tool_info_[static_cast<size_t>(tool_index)];
    const auto& mapping = mappings_[static_cast<size_t>(tool_index)];

    spdlog::debug("[FilamentMappingOverlay] Row tapped: T{}", tool.tool_index);

    FilamentSlotPicker::Selection current{mapping.mapped_slot, mapping.mapped_backend,
                                          mapping.is_auto};

    lv_obj_t* trigger = trigger_widgets_[static_cast<size_t>(tool_index)];

    slot_picker_.show(lv_screen_active(), trigger, tool_index, tool.material, available_slots_,
                      current, [this, tool_index](const FilamentSlotPicker::Selection& sel) {
                          on_slot_selected(tool_index, sel);
                      });
}

void FilamentMappingOverlay::on_slot_selected(int tool_index,
                                              const FilamentSlotPicker::Selection& selection) {
    if (tool_index < 0 || tool_index >= static_cast<int>(mappings_.size())) {
        return;
    }

    helix::FilamentMapper::pick_slot(
        mappings_[static_cast<size_t>(tool_index)], tool_info_[static_cast<size_t>(tool_index)],
        available_slots_, selection.slot_index, selection.backend_index, selection.is_auto);

    spdlog::info("[FilamentMappingOverlay] T{} mapped to: auto={}, slot={}, backend={}",
                 tool_info_[static_cast<size_t>(tool_index)].tool_index, selection.is_auto,
                 selection.slot_index, selection.backend_index);

    // Rebuild UI to reflect changes
    rebuild_rows();
}

// Toggle: keep current assignments

void FilamentMappingOverlay::auto_toggle_cb(lv_event_t* e) {
    auto* self = from_event<FilamentMappingOverlay>(e);
    if (!self) {
        return;
    }
    self->on_toggle_changed(helix::ui::event_checked(e));
}

void FilamentMappingOverlay::on_toggle_changed(bool auto_color) {
    auto_color_map_ = auto_color;
    SettingsManager::instance().set_auto_color_map(auto_color);
    recalculate_mappings();
    rebuild_rows();
}

void FilamentMappingOverlay::recalculate_mappings() {
    // The page owns a live toggle the user can flip before committing, so it
    // supplies its own answer rather than the persisted one.
    mappings_ =
        AmsState::instance().seed_tool_mappings(tool_info_, available_slots_, auto_color_map_);
}

} // namespace helix::ui
