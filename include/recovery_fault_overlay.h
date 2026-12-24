// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_fault_path.h"
#include "ui_widget_ref.h"

#include "core/static_panel_registry.h"
#include "error_event.h"
#include "overlay_base.h"
#include "recovery_hub_block.h"

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace helix::ui {

/**
 * @brief A filament system's fault and its recovery actions
 *
 * A message with up to kMaxDialogActions answers is a dialog (recovery_fault_modal):
 * it leaves the screen it interrupts in place and stays above any panel opened later.
 * A fourth action, or the hub card (RecoveryHubBlock, when a load was refused because
 * another lane's filament is in the hub), is a slide-in panel.
 *
 * Either way the actions are the button row: the first action takes the primary slot
 * at the right, the next ones the secondary, tertiary and quaternary slots leftward.
 * Each button takes its action's style ("primary", "danger", neutral). Both embed the
 * fault-path diagram, which shows when the fault text names a stop point.
 *
 * The presenter opens it by itself. The panel rides the navigation stack: dialogs
 * (Klipper's shutdown recovery, a confirm) stay above it, and another screen covering
 * it (Print Status) leaves it open beneath. The dialog covers no view, so the views are
 * told of the fault through IPanelLifecycle::on_fault_raised(). How it ends tells the
 * owner what to do: an action button answers the fault, the owner's own hide() is
 * silent, and anything else (Back, a tap beside the dialog, another screen's sweep of
 * the stack) leaves the fault unanswered, which the owner parks behind a way to reopen
 * it.
 *
 * Klipper's own action:prompt macros render through ActionPromptModal instead.
 */
class RecoveryFaultOverlay : public OverlayBase {
  public:
    HELIX_KIND_TAG(RecoveryFaultOverlay)

    /// Receives the action the user tapped: one with a gcode or a guided flow.
    using ActionCallback = std::function<void(const helix::RecoveryAction& action)>;
    /// Fires when the fault leaves the screen by anything but the owner's hide().
    /// @p answered is true when an action button closed it (a dismiss-only one
    /// included), false when the user or another screen did. Runs from the close,
    /// so it must not show another fault.
    using DismissCallback = std::function<void(bool answered)>;

    /// The panel's button slots, and how many of them a dialog has room for.
    static constexpr size_t kMaxActions = 4;
    static constexpr size_t kMaxDialogActions = 3;

    RecoveryFaultOverlay() = default;
    ~RecoveryFaultOverlay() override = default;

    const char* get_name() const override {
        return "Recovery Fault";
    }
    const char* xml_component() const override {
        return "recovery_fault_overlay";
    }

    /**
     * @brief Show the fault, replacing the one on screen if any
     *
     * Actions past kMaxActions are not shown. An action with neither a gcode
     * nor a guided flow closes the fault and sends nothing; with no actions,
     * an OK button does.
     *
     * With @p hub_blocked, it is a panel that also shows the card for the lane in the hub
     * (RecoveryHubBlock) and holds the primary action until the hub reads clear.
     *
     * @return true if the fault is on screen
     */
    bool show_fault(lv_obj_t* parent, const std::string& title, const std::string& detail,
                    const std::vector<helix::RecoveryAction>& actions,
                    const std::optional<helix::HubBlockedLoad>& hub_blocked = std::nullopt);

    /// Take the surface for @p owner: its callbacks replace any other owner's.
    void claim(const void* owner, ActionCallback action, DismissCallback dismissed);
    /// Close the fault silently and drop @p owner's callbacks. No-op for another owner.
    void release(const void* owner);

    /// Close it without answering the fault: neither callback runs. A fault
    /// shown before the close lands opens a new tree, which the close cannot reach.
    void hide();

    /// Bring the panel back on top when another screen buried it. A fault that comes
    /// up while one is covered would otherwise sit unseen. No panel covers a dialog.
    void ensure_on_top();

    /// Whether the fault shows: its dialog is up, or its panel is on the navigation
    /// stack, covered or not.
    [[nodiscard]] bool is_open() const;

    /// The dialog or the panel's root showing the fault; nullptr when none is open.
    [[nodiscard]] lv_obj_t* surface() const;

    /// The hub card, which the card's XML callbacks reach through from_event().
    [[nodiscard]] RecoveryHubBlock& hub_block() {
        return hub_block_;
    }

    /// The ui_button variant for a RecoveryAction::style.
    static const char* variant_for_style(const std::string& style);

    /// Run the action in slot @p index of the tree on screen, then close the panel.
    void run_action(size_t index);

    void register_callbacks() override;
    lv_obj_t* create(lv_obj_t* parent) override;
    /// The content is passed to the tree as attributes, so every opening builds its own.
    bool keep_tree_when_closed() const override {
        return false;
    }
    bool rebuild_safe() const override {
        return true;
    }
    /// The printer raised it: a calibration it covers goes on.
    bool opens_unasked() const override {
        return true;
    }
    const char* fault_title() const override {
        return title_.c_str();
    }

  protected:
    void on_dismissed() override;

  private:
    /// The dialog shape: a Modal the ModalStack owns, one per fault shown.
    class FaultDialog;
    friend class FaultDialog;

    [[nodiscard]] bool dialog_open() const;
    bool show_dialog();
    /// Close whichever shape is up, silently: the owner's say, not an answer.
    void close_surfaces();
    void close_dialog();
    /// Hand @p action to the owner, unless it is one that only closes the fault.
    void send(const helix::RecoveryAction& action);
    /// The dialog went by a button (@p answered) or by any close hide() did not make.
    void dialog_left(bool answered);

    /// How the panel is closing, set before a close this class asked for.
    enum class Leaving { Nobody, Owner, Answer };

    /// The XML attributes for title_, message_ and @p actions in @p slots button slots.
    [[nodiscard]] std::vector<std::string>
    fault_attrs(const std::vector<helix::RecoveryAction>& actions, size_t slots) const;

    /// Hand back what a fault published: the hub card and the diagram.
    void end_fault();

    /// The fault the next tree is built from.
    std::vector<helix::RecoveryAction> actions_;
    std::string title_;
    std::string message_;
    /// What the tree on screen was built from, which its buttons send.
    std::vector<helix::RecoveryAction> built_actions_;
    const void* owner_ = nullptr;
    ActionCallback action_callback_;
    DismissCallback dismiss_callback_;
    Leaving leaving_ = Leaving::Nobody;
    WidgetRef dialog_;
    FaultPathHold fault_path_;
    RecoveryHubBlock hub_block_;
};

inline RecoveryFaultOverlay& get_recovery_fault_overlay() {
    return lazy_global<RecoveryFaultOverlay>("RecoveryFaultOverlay");
}

} // namespace helix::ui
