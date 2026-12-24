// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_multiselect.h"

#include "ams_backend.h"
#include "ams_types.h"
#include "core/static_panel_registry.h"
#include "display_numbering.h"
#include "filament_action_set.h"
#include "overlay_base.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace helix::ui {

/**
 * @brief The head picker, a slide-in panel: which heads a Load, Unload, Mount or
 * seat-by-hand acts on.
 *
 * One row per head (decide_head_picker_rows()), naming the slot the op will
 * use. A row the backend cannot serve is shown disabled with its reason. The
 * selection is capped at the backend's max_heads_per_filament_op(), one for a
 * single_select() op. The picker decides nothing itself: its primary button hands the
 * chosen rows to the caller, which dispatches.
 */
class HeadPickerOverlay : public OverlayBase {
  public:
    using Confirm = std::function<void(const std::vector<HeadPickRow>& chosen)>;

    /// Open the picker for @p op: name the title and the primary button after
    /// it and build the rows from the active backend. @p on_confirm runs once,
    /// after the panel has started closing, and only when the user taps the
    /// primary button; leaving any other way drops it. False while the picker
    /// is already open.
    static bool show_owned(HeadPickOp op, Confirm on_confirm);

    const char* get_name() const override {
        return "Head Picker";
    }
    const char* xml_component() const override {
        return "head_picker_overlay";
    }
    /// The rows are built from the backend for each open.
    bool keep_tree_when_closed() const override {
        return false;
    }
    void register_callbacks() override;
    HELIX_KIND_TAG(HeadPickerOverlay)

    /// Pure: whether the picker heads its rows with an All row. Only where a
    /// pick is a set (not single_select()), there are two or more enabled
    /// rows, and the backend's per-run cap (0 = none) takes all of them.
    static bool show_select_all(size_t enabled_rows, size_t cap, bool single_select);

    // Pure: multiselect keys are row indices as decimal strings.
    static std::vector<int> selected_slots(const std::vector<std::string>& keys);

    /// Pure: the enabled rows the picker's selected @p keys stand for.
    static std::vector<HeadPickRow> chosen_rows(const std::vector<HeadPickRow>& rows,
                                                const std::vector<std::string>& keys);

    // Pure: row text. The lane name, plus what is in the lane and where it
    // stands: a lane carrying material says loaded (at the toolhead), ready to
    // load or empty by its sensor, or the material alone with no sensor; a
    // lane with no material known empty says Empty, and an unanswerable
    // presence leaves the lane name bare. The tick state stops
    // describing the machine the moment the user changes it, so the contents
    // are named in the row.
    static std::string row_label(LaneNoun noun, int slot, const SlotInfo& info,
                                 std::optional<bool> present, bool at_toolhead);

    /// What one head row says: the head, the slot it names where that is not
    /// the head's own, then either why the row is disabled or the slot's
    /// contents (row_label()'s suffix).
    struct HeadRowText {
        LaneNoun slot_noun = LaneNoun::Slot;
        int head = -1;
        int slot = -1;
        bool show_slot = false;
        SlotInfo info;
        std::optional<bool> present;
        bool at_toolhead = false;
        std::string reason;
    };
    /// @p text's row, its head named as @p backend numbers it (active_backend_head_name_label()).
    static std::string head_row_label(const AmsBackend& backend, const HeadRowText& text);

    /// Whether @p head's row reads its @p slot as loaded rather than ready to
    /// load: the slot is at the toolhead, or, where each head has one slot, the
    /// backend knows the head holds filament (a docked hot end keeps the strand
    /// its load fed).
    static bool row_at_toolhead(const AmsBackend& backend, int head, int slot);

    // Pure: the selected slots the backend says can take this operation,
    // plus the first one it refused and why. Eligibility is
    // direction-dependent, so this runs on button press, not when the rows
    // are built. Out-of-range slots are dropped, not trusted — and there is
    // no eligibility value to read past the table's end, so no refusal to
    // name either.
    struct EligibilitySift {
        std::vector<int> eligible; ///< selected slots that can run
        int dropped = -1;          ///< first selected slot refused, -1 when none
        AmsBackend::FilamentOpEligibility drop_reason = AmsBackend::FilamentOpEligibility::Busy;
    };
    static EligibilitySift
    sift_eligible(const std::vector<int>& selected,
                  const std::vector<AmsBackend::FilamentOpEligibility>& per_slot);

    /// Run @p slots as one batch on @p backend: drop the slots it says cannot
    /// take the op (naming the first), then send the rest together.
    /// @return true when a batch was sent
    static bool dispatch_batch(AmsBackend& backend, const std::vector<int>& slots, bool load);

  protected:
    void before_show() override;
    /// An XML hot reload rebuilds the tree: fill it as a fresh open does.
    void repopulate() override {
        before_show();
    }
    void on_dismissed() override;
    void on_ui_destroyed() override;

  private:
    /// btn_primary: hands the chosen rows to the caller and closes the panel.
    void on_ok();

    HeadPickOp op_ = HeadPickOp::Load;
    Confirm on_confirm_;
    std::vector<HeadPickRow> rows_;

    UiMultiselect multiselect_;
};

/// The one picker every opener shares.
inline HeadPickerOverlay& get_head_picker_overlay() {
    return lazy_global<HeadPickerOverlay>("HeadPickerOverlay");
}

} // namespace helix::ui
