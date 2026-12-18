// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_filament_slot_picker.h"

#include "core/observer_guard.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "filament_mapper.h"
#include "overlay_base.h"
#include "subject_managed_panel.h"
#include "tool_map_draft.h"

#include <lvgl/lvgl.h>

#include <optional>
#include <string>
#include <vector>

namespace helix {
class AmsBackend;
} // namespace helix

namespace helix::ui {

/**
 * @brief The Tool Map editor: the printer's standing tool-to-gate routing and
 *        its Endless Spool backups, edited as one draft.
 *
 * Reached from AMS device operations. The draft (helix::printer::ToolMapDraft)
 * opens on the backend's live state; every tap is an undoable step, Reset
 * stages the backend's configured defaults, Apply sends the draft through
 * AmsBackend::apply_tool_map() and Back drops it. This is the printer's live
 * table, not the per-print Filament Mapping a print start offers.
 */
class AmsToolMapOverlay : public OverlayBase {
  public:
    enum class Page : int { Tools = 0, Runout = 1 };

    ~AmsToolMapOverlay() override;

    void init_subjects() override;
    void register_callbacks() override;

    const char* get_name() const override {
        return "Tool Map";
    }
    const char* xml_component() const override {
        return "ams_tool_map_overlay";
    }

    /// Whether @p backend offers anything this editor can change.
    [[nodiscard]] static bool can_edit(const helix::AmsBackend& backend);

  protected:
    void before_show() override;
    void on_activate() override;
    void on_deactivating(DeactivateReason reason) override;

  private:
    friend class AmsToolMapOverlayTestAccess;

    /// Open a fresh draft on the backend's live state.
    void load_draft();
    /// Publish the header and note subjects from the draft.
    void publish_state();
    /// Rebuild the grid's cells from the draft and size them to fit.
    void rebuild_grid();
    void size_cells(lv_obj_t* grid, int count);
    /// The grid's container, or nullptr while the overlay has no widgets.
    [[nodiscard]] lv_obj_t* grid() const;

    void on_cell_clicked(int index, lv_obj_t* cell);
    void open_tool_picker(int tool, lv_obj_t* cell);
    void open_runout_picker(int slot, lv_obj_t* cell);
    void set_page(Page page);
    void undo();
    void reset();
    void request_apply();
    void apply();
    void request_back();

    /// Whether the draft changed what @p slot runs out into.
    [[nodiscard]] bool runout_changed(int slot) const;
    /// The label a runout cell shows on its color: a group letter or a backup's number.
    [[nodiscard]] std::string runout_badge(int slot) const;

    std::optional<helix::printer::ToolMapDraft> draft_;
    std::optional<helix::printer::ToolMapState> defaults_;
    std::vector<helix::AvailableSlot> slots_;
    Page page_ = Page::Tools;
    int shown_active_tool_ = -1;

    FilamentSlotPicker picker_;
    ObserverGuard data_observer_;

    SubjectManager subjects_;
    helix::Subject mode_subject_{};
    helix::Subject dirty_subject_{};
    helix::Subject can_undo_subject_{};
    helix::Subject can_reset_subject_{};
    helix::Subject tools_editable_subject_{};
    helix::Subject runout_shown_subject_{};
    helix::Subject note_subject_{};
    char note_buf_[160] = {};
};

inline AmsToolMapOverlay& get_ams_tool_map_overlay() {
    return lazy_global<AmsToolMapOverlay>("AmsToolMapOverlay");
}

} // namespace helix::ui
