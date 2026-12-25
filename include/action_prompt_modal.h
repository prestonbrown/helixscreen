// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_fault_path.h"
#include "ui_modal.h"
#include "ui_pending_question_overlay.h"
#include "ui_widget_ref.h"

#include "action_prompt_manager.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

/**
 * @file action_prompt_modal.h
 * @brief Dialog or slide-in panel for Klipper action:prompt messages
 *
 * A prompt is a dialog while its text and buttons fit the card, and a slide-in
 * panel when the card would scroll. PromptContent builds both.
 *
 * Displays interactive prompts from Klipper macros with dynamic buttons.
 * Buttons can be styled with different colors; each button group gets its own row.
 *
 * ## Usage:
 * @code
 * helix::ui::ActionPromptModal modal;
 * modal.set_gcode_callback([&api](const std::string& gcode) {
 *     api.send_gcode(gcode);
 * });
 * modal.show_prompt(parent, prompt_data);
 * @endcode
 */

// Forward declaration so the modal can grant white-box layout-test access.
struct ActionPromptModalTestAccess;

namespace helix::ui {

/// How one row of regular (non-footer) prompt buttons is laid out.
enum class ButtonRowKind {
    Wrap,     ///< content-sized buttons, row_wrap takes the lines they need
    EqualRow, ///< one non-wrapping line of equal-width cells
    Grid,     ///< equal-width cells, `cols` to a line
};

struct ButtonRowLayout {
    ButtonRowKind kind = ButtonRowKind::Wrap;
    int32_t cols = 0; ///< cells per line; 0 for Wrap
};

/// Measured inputs for choose_button_row_layout(), in pixels.
struct ButtonRowMeasure {
    int32_t count = 0;
    bool all_swatches = false; ///< every button is a label-less color tile
    int32_t widest_label = 0;
    int32_t available = 0; ///< the row's content width
    int32_t gap = 0;       ///< column gap between cells
    int32_t cell_pad = 0;  ///< horizontal padding on each side of a cell's label
};

/// Rows of at least this many labelled buttons become a grid.
inline constexpr int32_t kPromptGridMinButtons = 5;

/**
 * @brief Pick the layout for one row of prompt buttons.
 *
 * Four buttons whose labels fit an even share sit on one equal-width line
 * (AFC's "Lane 1".."Lane 4"). Five or more labelled buttons become a grid of
 * three columns, or two when the widest label does not fit a third: a label
 * cut to an ellipsis can lose the suffix that tells two units apart
 * ("HTLF_claymore_1" / "_2"), so the grid gives up a column before it
 * truncates. Swatch rows never become a grid; they keep one line of tiles.
 * Everything else wraps, which never clips. An unmeasured row (available <= 0)
 * wraps.
 */
ButtonRowLayout choose_button_row_layout(const ButtonRowMeasure& m);

/// What a button tap does to the surface the prompt is on.
using PromptGcodeCallback = std::function<void(const std::string& gcode)>;
/// A close the owner did not ask for, and which kind it was.
using PromptDismissCallback = std::function<void(PromptCloseKind kind)>;

/**
 * @brief Whether a prompt opens as a panel rather than a dialog
 *
 * It does when its card would scroll, unless another dialog is up: a panel
 * would open behind that one and the question would not be seen.
 */
[[nodiscard]] constexpr bool prompt_opens_as_panel(bool card_scrolls, bool other_dialog_up) {
    return card_scrolls && !other_dialog_up;
}

/**
 * @brief The text, diagram and buttons of one prompt, built into either surface
 *
 * The surface's tree holds content_container, button_container, footer_container
 * and fault_path (action_prompt_body and the surface's footer).
 */
class PromptContent {
  public:
    /// Take @p data and point the fault-path diagram at its text. Call before the
    /// tree is built: the diagram binds its subject then.
    void load(const PromptData& data);

    /// Where the prompt lands: the whole card of a dialog, or the panel's
    /// scroll area with everything it holds.
    struct Surface {
        lv_obj_t* root = nullptr;   ///< the dialog or the panel
        lv_obj_t* scroll = nullptr; ///< dialog_body, or the panel's overlay_content
        bool is_dialog = true;
    };

    /// Build and size the content. @return true when the dialog card would scroll.
    bool build(const Surface& surface);

    /// Forget the buttons and hand back the diagram.
    void release();

    [[nodiscard]] const PromptData& data() const {
        return prompt_data_;
    }

    /// The gcode of the button a tap came from; nullopt when @p button is not one
    /// of the live buttons under @p root.
    [[nodiscard]] std::optional<std::string> gcode_of(lv_event_t* e, lv_obj_t* root) const;

    /// XML callback of every prompt button, on either surface.
    static void on_button_cb(lv_event_t* e);

    /// Register the subjects and the callback the XML binds. Idempotent.
    static void init_subjects();

  private:
    // Grants white-box access to button widgets / containers for layout tests.
    friend struct ::ActionPromptModalTestAccess;

    PromptData prompt_data_;
    FaultPathHold fault_path_;
    std::vector<helix::ui::WeakWidget> created_buttons_;
    Surface surface_;
    bool overflows_ = false;

    void create_text_lines();
    void create_buttons();

    /// A row laid out as a Grid of `cols` equal-width cells.
    struct GridRow {
        lv_obj_t* row = nullptr;
        int32_t cols = 0;
    };

    /// The rows fit_rows() sizes once every row exists.
    struct RowFit {
        std::vector<GridRow> grid_rows;
        std::vector<lv_obj_t*> swatch_rows; ///< rows holding only swatch tiles
        int32_t swatch_cols = 0;            ///< most swatches in any of them
        std::vector<lv_obj_t*> wrap_rows;   ///< content-sized rows, capped at their width
    };

    /**
     * @brief Size the grid cells and swatch tiles, and for a dialog the card
     *
     * Grid cells split their row, a wrap-row label wider than its row ends in an
     * ellipsis, and swatch tiles take the height left. A dialog card widens for
     * swatch tiles and its body is capped under the card's cap.
     *
     * @return true when a dialog's content needs more height than that cap leaves
     */
    bool fit_rows(const RowFit& rows);

    /// Fit each swatch tile's circle to the tile's shorter side.
    void size_swatch_discs();

    /**
     * @brief Create a single button inside @p container, laid out for @p kind
     *
     * @p index is the button's position in prompt_data_.buttons, which the
     * click callback reads back. Wrap buttons are content-sized; EqualRow and
     * Grid buttons are equal-width cells (a Grid cell's width is set later by
     * fit_rows()). Footer buttons ignore @p kind.
     */
    void create_button(size_t index, lv_obj_t* container, ButtonRowKind kind = ButtonRowKind::Wrap);
    lv_color_t get_button_color(const std::string& color_name);
};

/**
 * @brief The panel form of a prompt
 *
 * One per process, like the prompt on screen. It holds copies of the callbacks,
 * so the object that asked may be gone; an owner that is going calls
 * withdraw_for() first, as its callbacks reach into it.
 */
class ActionPromptOverlay : public PendingQuestionOverlay {
  public:
    HELIX_KIND_TAG(ActionPromptOverlay)

    const char* get_name() const override {
        return "Action Prompt";
    }
    const char* xml_component() const override {
        return "action_prompt_overlay";
    }

    /// Show @p data, replacing the prompt on screen.
    bool show_prompt(const PromptData& data, const void* owner, PromptGcodeCallback gcode,
                     PromptDismissCallback dismissed);
    /// Close silently when @p owner asked the prompt on screen.
    void withdraw_for(const void* owner);
    /// Close it for something that is neither the user nor its owner (ctl reset):
    /// reported as External, so nothing is sent to the printer.
    void end_externally();
    /// The prompt fills the width it is measured at.
    bool uses_full_content_width() const override {
        return true;
    }

    void init_subjects() override;
    void register_callbacks() override;
    lv_obj_t* create(lv_obj_t* parent) override;
    /// The printer raised it.
    bool opens_unasked() const override {
        return true;
    }
    /// A dialog holds an alert with its title back; so does the panel.
    const char* fault_title() const override {
        return content_.data().title.c_str();
    }

    /// Run a button's gcode and close.
    void choose(const std::string& gcode);
    PromptContent& content() {
        return content_;
    }

  protected:
    void closed(bool left) override;

  private:
    PromptContent content_;
    const void* owner_ = nullptr;
    PromptGcodeCallback gcode_callback_;
    PromptDismissCallback dismiss_callback_;
};

ActionPromptOverlay& get_action_prompt_overlay();

/**
 * @brief A Klipper action:prompt on screen, as a dialog or a panel
 */
class ActionPromptModal : public Modal {
  public:
    using GcodeCallback = PromptGcodeCallback;

    ActionPromptModal();
    ~ActionPromptModal() override;

    // Non-copyable, non-movable (Modal's move operations are deleted; nothing
    // ever moved an ActionPromptModal by value - its owner holds it by
    // unique_ptr)
    ActionPromptModal(const ActionPromptModal&) = delete;
    ActionPromptModal& operator=(const ActionPromptModal&) = delete;
    ActionPromptModal(ActionPromptModal&&) = delete;
    ActionPromptModal& operator=(ActionPromptModal&&) = delete;

    /**
     * @brief Show the prompt, replacing the one on screen
     * @param parent Parent screen for the modal
     * @param data Prompt data from ActionPromptManager
     * @return true if it is on screen
     */
    bool show_prompt(lv_obj_t* parent, const PromptData& data);

    /**
     * @brief Show a one-shot prompt whose instance the modal stack owns and frees on close
     * @return true if shown; on failure the instance is freed
     */
    static bool show_owned_prompt(lv_obj_t* parent, const PromptData& data);

    /// Close whichever shape is up, silently: the printer ended the prompt.
    void close_prompt();

    /// The dialog or the panel's root showing the prompt; nullptr when none is.
    [[nodiscard]] lv_obj_t* surface() const;

    /**
     * @brief Set callback for when a button is clicked
     *
     * The callback receives the gcode string associated with the button.
     * After calling the callback, the prompt closes automatically.
     *
     * @param callback Function to send gcode to printer
     */
    void set_gcode_callback(GcodeCallback callback);

    /**
     * @brief Callback for a close the owner did not ask for
     *
     * Fires for a button tap, a backdrop tap, ESC, Back, a navigation or any
     * other close that is not the owner's own, saying which kind it was. It may
     * run inside Modal::hide(), so it must not show a modal.
     */
    using DismissCallback = PromptDismissCallback;
    void set_dismiss_callback(DismissCallback callback);

    // Modal interface
    [[nodiscard]] const char* get_name() const override {
        return "Action Prompt Modal";
    }
    [[nodiscard]] const char* component_name() const override {
        return "action_prompt_modal";
    }
    HELIX_KIND_TAG(ActionPromptModal)

    /// Run a button's gcode and close.
    void choose(const std::string& gcode);
    PromptContent& content() {
        return content_;
    }

  protected:
    void on_show() override;
    void on_hide() override;

  private:
    // Grants white-box access to button widgets / containers for layout tests.
    friend struct ::ActionPromptModalTestAccess;

    /// Show content_ as a dialog, or as the panel when the card would scroll.
    bool present(bool& as_panel, const void* panel_owner);

    PromptContent content_;
    GcodeCallback gcode_callback_;
    DismissCallback dismiss_callback_;
    bool button_sent_gcode_ = false;
    bool card_scrolls_ = false;
};

/**
 * @brief Show the user why a prompt button's gcode did not run.
 *
 * The modal closes on every button press by design and waits for the firmware
 * to push a replacement prompt, so a macro that aborts leaves the screen empty.
 * This toast fills that gap. It is also what makes the send's
 * `caller_surfaces_errors=true` claim honest: a caller that declares it reports
 * the failure records the message in rpc_error_correlation, which suppresses
 * the independent `!!` GcodeError toast for the same rejection — so dropping
 * this toast would leave the failure with no surface at all. See
 * include/rpc_error_policy.h.
 *
 * Main thread only: it shows a toast.
 *
 * @param error_message Klipper's message from the failed RPC (MoonrakerError::
 *                      localized_message()). Empty falls back to a generic string
 *                      so the toast is never blank.
 */
void report_action_prompt_gcode_failure(const std::string& error_message);

} // namespace helix::ui
