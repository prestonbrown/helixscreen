// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_fault_path.h"

#include "core/static_panel_registry.h"
#include "error_event.h"
#include "overlay_base.h"
#include "recovery_hub_block.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace helix::ui {

/**
 * @brief The slide-in panel for a filament system's fault and its recovery actions
 *
 * The fault's recovery actions are the inset button row at the bottom: the first
 * action takes the primary slot at the right, the next ones the secondary, tertiary
 * and quaternary slots leftward. Each button takes its action's style ("primary",
 * "danger", neutral). The panel embeds the fault-path diagram, which shows when the
 * fault text names a stop point, and the hub card (RecoveryHubBlock) when a load was
 * refused because another lane's filament is in the hub.
 *
 * The presenter opens it by itself, so it rides the navigation stack like any panel:
 * dialogs (Klipper's shutdown recovery, a confirm) stay above it, and another screen
 * covering it (Print Status) leaves it open beneath. How it ends tells the owner what
 * to do: an action button answers the fault, the owner's own hide() is silent, and
 * anything else (Back, a swipe, another screen's sweep of the stack) leaves the fault
 * unanswered, which the owner parks behind a way to reopen it.
 *
 * Klipper's own action:prompt macros render through ActionPromptModal instead.
 */
class RecoveryFaultOverlay : public OverlayBase {
  public:
    HELIX_KIND_TAG(RecoveryFaultOverlay)

    /// Receives the action the user tapped: one with a gcode or a guided flow.
    using ActionCallback = std::function<void(const helix::RecoveryAction& action)>;
    /// Fires when the panel leaves the screen by anything but the owner's hide().
    /// @p answered is true when an action button closed it (a dismiss-only one
    /// included), false when the user or another screen did. Runs from the close,
    /// so it must not show another fault.
    using DismissCallback = std::function<void(bool answered)>;

    /// The button row's four slots.
    static constexpr size_t kMaxActions = 4;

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
     * nor a guided flow closes the panel and sends nothing; with no actions,
     * an OK button does.
     *
     * With @p hub_blocked, the panel also shows the card for the lane in the hub
     * (RecoveryHubBlock) and holds the primary action until the hub reads clear.
     *
     * @return true if the panel is on screen
     */
    bool show_fault(lv_obj_t* parent, const std::string& title, const std::string& detail,
                    const std::vector<helix::RecoveryAction>& actions,
                    const std::optional<helix::HubBlockedLoad>& hub_blocked = std::nullopt);

    /// Take the panel for @p owner: its callbacks replace any other owner's.
    void claim(const void* owner, ActionCallback action, DismissCallback dismissed);
    /// Close the panel silently and drop @p owner's callbacks. No-op for another owner.
    void release(const void* owner);

    /// Close the panel without answering the fault: neither callback runs. The close
    /// runs on the next queue pass and a fault shown before then cancels it.
    void hide();

    /// Bring the panel back on top when another screen buried it. A fault that comes
    /// up while one is covered would otherwise sit unseen.
    void ensure_on_top();

    /// Whether the panel is on the navigation stack, covered or not.
    [[nodiscard]] bool is_open() const;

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

  protected:
    void on_dismissed() override;

  private:
    /// How the panel is closing, set before a close this class asked for.
    enum class Leaving { Nobody, Owner, Answer };

    /// Hand back what a fault published: the hub card and the diagram.
    void end_fault();
    /// Close from the next queue pass, unless a fault is shown first.
    void schedule_close(Leaving how);
    /// Open the panel again once the tree closed by ensure_on_top() is gone.
    void reopen_when_closed(uint64_t epoch, int attempts_left);
    /// Queue passes to wait for the old tree: its slide-out takes some frames.
    static constexpr int kReopenAttempts = 600;

    /// The fault the next tree is built from.
    std::vector<helix::RecoveryAction> actions_;
    std::string title_;
    std::string message_;
    /// What the tree on screen was built from, which its buttons send.
    std::vector<helix::RecoveryAction> built_actions_;
    uint64_t close_epoch_ = 0;
    uint64_t reopen_epoch_ = 0;
    /// ensure_on_top() has closed the panel to open it again on top: the close is not
    /// the user leaving.
    bool reopening_ = false;
    const void* owner_ = nullptr;
    ActionCallback action_callback_;
    DismissCallback dismiss_callback_;
    Leaving leaving_ = Leaving::Nobody;
    FaultPathHold fault_path_;
    RecoveryHubBlock hub_block_;
};

inline RecoveryFaultOverlay& get_recovery_fault_overlay() {
    return lazy_global<RecoveryFaultOverlay>("RecoveryFaultOverlay");
}

} // namespace helix::ui
