// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_filament_slot_picker.h"

#include "core/static_panel_registry.h"
#include "filament_mapper.h"
#include "overlay_base.h"

#include <functional>
#include <string>
#include <vector>

class FilamentMappingOverlayTestAccess;

namespace helix::ui {

/**
 * @brief Slide-in page showing all tool-to-slot filament mappings
 *
 * Displays per-tool rows with color swatches, slot info, and mismatch
 * warnings. Each row is tappable to open an inline slot picker context
 * menu for reassignment. Changes are applied to the internal mappings
 * vector and reported through the callback when the user taps the header
 * action, once the page has closed. Back, Home, a printer switch or any
 * other close reverts them and answers nothing.
 */
class FilamentMappingOverlay : public OverlayBase {
  public:
    HELIX_KIND_TAG(FilamentMappingOverlay)

    FilamentMappingOverlay();

    const char* get_name() const override {
        return "Filament Mapping";
    }
    const char* xml_component() const override {
        return "filament_mapping_overlay";
    }
    /// The rows are built from the tools and lanes each open names.
    bool keep_tree_when_closed() const override {
        return false;
    }
    /// Opened from the file's own mapping card: the file view under it stays as it is.
    bool keeps_covered_view_running() const override {
        return true;
    }
    void register_callbacks() override;

    /// True while the page is up on the navigation stack: a caller leaves it as it is then.
    bool already_open() const;

    /// Open the page on @p parent. A page already open is left as it is.
    bool open(lv_obj_t* parent);

    /// Set G-code tool info (colors, materials)
    void set_tool_info(const std::vector<helix::GcodeToolInfo>& tools);

    /// Set available AMS/toolchanger slots
    void set_available_slots(const std::vector<helix::AvailableSlot>& slots);

    /// Set current mappings (copied in)
    void set_mappings(std::vector<helix::ToolMapping> mappings);

    /// Callback when the user confirms — receives updated mappings, after the page has closed
    using MappingsUpdatedCallback = std::function<void(std::vector<helix::ToolMapping>)>;
    void set_on_mappings_updated(MappingsUpdatedCallback cb);

    /// A warning shown above the rows, or empty for none. Applies to the next
    /// show() only when set before it; a caller that never sets it shows none.
    void set_start_macro_note(std::string note);

    /// Whether confirming starts a print (the mapping is applied by rewriting and printing
    /// the file) rather than storing picks. Names the header action: Print or Done.
    void set_starts_print(bool starts_print, std::function<bool()> may_start = {});

  protected:
    void before_show() override;
    void on_activate() override;
    void repopulate() override {
        before_show();
    }
    void on_deactivating(DeactivateReason reason) override;
    /// A close the header action did not answer reverts the picks.
    void on_dismissed() override;

  private:
    friend class ::FilamentMappingOverlayTestAccess;

    /// The header action: close the page, then hand the picks to the caller.
    void confirm();

    /// Undo the picks and the auto-color-map preference flipped while open.
    void revert();
    void rebuild_rows();
    lv_obj_t* create_tool_row(int tool_index);
    void on_row_tapped(int tool_index);
    static void row_clicked_cb(lv_event_t* e);
    void on_slot_selected(int tool_index, const FilamentSlotPicker::Selection& sel);
    std::string get_slot_display_text(const helix::ToolMapping& mapping) const;

    /// Find the AvailableSlot matching a mapping's (slot_index, backend_index).
    /// Returns nullptr if the mapping is auto or the slot is not found.
    const helix::AvailableSlot* find_mapped_slot(const helix::ToolMapping& mapping) const;

    static void auto_toggle_cb(lv_event_t* e);
    void on_toggle_changed(bool auto_color);
    void recalculate_mappings();

    // State
    std::vector<helix::GcodeToolInfo> tool_info_;
    std::vector<helix::AvailableSlot> available_slots_;
    std::vector<helix::ToolMapping> mappings_;
    std::vector<helix::ToolMapping> original_mappings_;
    MappingsUpdatedCallback on_updated_cb_;
    std::string start_macro_note_;
    bool auto_color_map_ = false;
    /// The persisted preference as it stood when the page opened.
    ///
    /// on_toggle_changed() writes SettingsManager straight through, because the
    /// rows have to rebuild in the new mode immediately. That makes the write a
    /// side effect of LOOKING, so a close without confirming has to undo it — the snapshot is taken
    /// in open() alongside original_mappings_, and the two are restored
    /// together.
    bool original_auto_color_map_ = false;
    bool starts_print_ = false;
    /// Asked at the header action when it starts a print; false keeps the page open.
    std::function<bool()> may_start_;
    /// The header action answered: the close that follows must not revert.
    bool confirmed_ = false;

    // UI
    lv_obj_t* tool_list_ = nullptr;
    FilamentSlotPicker slot_picker_;

    // Per-row dropdown trigger widgets (indexed by tool_index)
    std::vector<lv_obj_t*> trigger_widgets_;
};

/// The one mapping page the print file view opens.
inline FilamentMappingOverlay& get_filament_mapping_overlay() {
    return lazy_global<FilamentMappingOverlay>("FilamentMappingOverlay");
}

} // namespace helix::ui
