// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "recovery_fault_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_modal.h"
#include "ui_nav.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <memory>
#include <utility>

namespace helix::ui {

namespace {

/// The button row's slots in the order actions fill them.
constexpr std::array<const char*, RecoveryFaultOverlay::kMaxActions> kSlots = {
    "primary", "secondary", "tertiary", "quaternary"};

/// An action with nothing to run closes the fault and sends nothing.
bool only_closes(const helix::RecoveryAction& action) {
    return action.gcode.empty() && action.guided_flow.empty();
}

} // namespace

const char* RecoveryFaultOverlay::variant_for_style(const std::string& style) {
    if (style == "primary") {
        return "primary";
    }
    if (style == "danger") {
        return "danger";
    }
    return "secondary";
}

void RecoveryFaultOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_recovery_fault_action",
         [](lv_event_t* e) {
             auto* self = from_event<RecoveryFaultOverlay>(e);
             const auto index = helix::ui::event_user_int(e);
             if (self && index && *index >= 0) {
                 self->run_action(static_cast<size_t>(*index));
             }
         }},
    });
}

std::vector<std::string>
RecoveryFaultOverlay::fault_attrs(const std::vector<helix::RecoveryAction>& actions) const {
    // An answer that sends nothing is itself the way out, so leaving is not offered twice.
    const bool has_close_answer = std::any_of(actions.begin(), actions.end(), only_closes);
    std::vector<std::string> attrs = {"title",  title_,       "message",
                                      message_, "hide_leave", has_close_answer ? "true" : "false"};
    for (size_t i = 0; i < kSlots.size(); ++i) {
        const std::string slot = kSlots[i];
        const bool used = i < actions.size();
        attrs.insert(attrs.end(),
                     {slot + "_text", used ? actions[i].label : std::string{}, slot + "_variant",
                      variant_for_style(used ? actions[i].style : std::string{})});
        if (i > 0) {
            attrs.insert(attrs.end(), {"hide_" + slot, used ? "false" : "true"});
        }
    }
    return attrs;
}

namespace {

/// @p strings as the null-terminated array the XML engine takes; they must outlive it.
std::vector<const char*> attr_pointers(const std::vector<std::string>& strings) {
    std::vector<const char*> ptrs;
    for (const auto& str : strings) {
        ptrs.push_back(str.c_str());
    }
    ptrs.push_back(nullptr);
    return ptrs;
}

} // namespace

/// Holds the actions its own buttons were built from, so a dialog on its way out can
/// never send what the fault after it offers.
class RecoveryFaultOverlay::FaultDialog : public Modal {
  public:
    FaultDialog(RecoveryFaultOverlay& owner, std::vector<helix::RecoveryAction> actions)
        : owner_(owner), actions_(std::move(actions)) {}

    HELIX_KIND_TAG(RecoveryFaultOverlay::FaultDialog)

    const char* get_name() const override {
        return "Recovery Fault Dialog";
    }
    const char* component_name() const override {
        return "recovery_fault_modal";
    }

  protected:
    void on_show() override {
        wire_ok_button("btn_primary");
        wire_cancel_button("btn_secondary");
        wire_tertiary_button("btn_tertiary");
        wire_tertiary_button("btn_upper_tertiary");
        wire_quaternary_button("btn_quaternary");
        wire_quinary_button("btn_close");
    }
    void on_hide() override {
        if (close_reason_ != ModalCloseReason::Programmatic) {
            owner_.dialog_left(close_reason_ == ModalCloseReason::ButtonPress);
        }
    }
    void on_ok() override {
        answer(0);
    }
    void on_cancel() override {
        answer(1);
    }
    void on_tertiary() override {
        answer(2);
    }
    void on_quaternary() override {
        answer(3);
    }
    /// The X leaves the fault as ESC does.
    void on_quinary() override {
        on_escape();
    }
    /// ESC decides nothing: the secondary slot holds a recovery action, not a cancel.
    void on_escape() override {
        hide(ModalCloseReason::EscKey);
    }

  private:
    void answer(size_t index) {
        if (index < actions_.size()) {
            owner_.send(actions_[index]);
        }
        hide(ModalCloseReason::ButtonPress);
    }

    RecoveryFaultOverlay& owner_;
    std::vector<helix::RecoveryAction> actions_;
};

lv_obj_t* RecoveryFaultOverlay::create(lv_obj_t* parent) {
    // The labels and the actions a tap runs are taken from one list in one place: a tree
    // can only ever send what it says.
    built_actions_ = actions_;
    const std::vector<std::string> attrs = fault_attrs(built_actions_);
    if (!create_overlay_from_xml(parent, xml_component(), attr_pointers(attrs).data())) {
        return nullptr;
    }
    return overlay_root_;
}

bool RecoveryFaultOverlay::dialog_open() const {
    auto& stack = ModalStack::instance();
    lv_obj_t* backdrop = dialog_ ? stack.backdrop_for(dialog_.get()) : nullptr;
    return backdrop && !stack.is_exiting(backdrop);
}

bool RecoveryFaultOverlay::show_dialog() {
    std::vector<std::string> attrs = fault_attrs(actions_);
    // With four answers the third shares the upper row with the fourth. The XML engine
    // takes the first pair of a name.
    attrs.insert(attrs.begin(), {"hide_tertiary", actions_.size() == 3 ? "false" : "true"});
    auto dialog = std::make_unique<FaultDialog>(*this, actions_);
    Modal* raw = dialog.get();
    if (!Modal::show_owned(std::move(dialog), lv_screen_active(), attr_pointers(attrs).data())) {
        return false;
    }
    dialog_ = raw->dialog();
    helix::nav::tell_views_fault_raised();
    return true;
}

void RecoveryFaultOverlay::dialog_left(bool answered) {
    dialog_ = nullptr;
    end_fault();
    if (dismiss_callback_) {
        dismiss_callback_(answered);
    }
}

lv_obj_t* RecoveryFaultOverlay::surface() const {
    if (dialog_open()) {
        return dialog_.get();
    }
    return overlay_root_ && helix::nav::is_open(overlay_root_) ? overlay_root_.get() : nullptr;
}

bool RecoveryFaultOverlay::is_open() const {
    return surface() != nullptr;
}

void RecoveryFaultOverlay::claim(const void* owner, ActionCallback action,
                                 DismissCallback dismissed) {
    owner_ = owner;
    action_callback_ = std::move(action);
    dismiss_callback_ = std::move(dismissed);
}

void RecoveryFaultOverlay::release(const void* owner) {
    if (owner_ != owner) {
        return;
    }
    hide();
    owner_ = nullptr;
    action_callback_ = nullptr;
    dismiss_callback_ = nullptr;
}

void RecoveryFaultOverlay::hide() {
    if (dialog_open()) {
        end_fault();
    }
    close_surfaces();
}

void RecoveryFaultOverlay::close_surfaces() {
    close_dialog();
    if (overlay_root_ && helix::nav::is_open(overlay_root_)) {
        leaving_ = Leaving::Owner;
        close();
    }
}

void RecoveryFaultOverlay::close_dialog() {
    if (dialog_open()) {
        lv_obj_t* dialog = dialog_.get();
        dialog_ = nullptr;
        Modal::hide(dialog);
    }
}

void RecoveryFaultOverlay::ensure_on_top() {
    // A dialog is above everything, and a panel it replaced is only waiting to be popped:
    // reopening that would put a second set of buttons up.
    if (dialog_open()) {
        return;
    }
    lv_obj_t* root = get_root();
    if (!root || !helix::nav::is_in_stack(root) || helix::nav::is_on_top(root)) {
        return;
    }
    // Another screen buried it: a new tree is opened on top, and the old one goes with
    // its stack entry.
    destroy_overlay_ui();
    show(parent_screen_ ? parent_screen_ : lv_screen_active());
}

void RecoveryFaultOverlay::end_fault() {
    hub_block_.end();
    fault_path_.release();
}

bool RecoveryFaultOverlay::show_fault(lv_obj_t* parent, const std::string& title,
                                      const std::string& detail,
                                      const std::vector<helix::RecoveryAction>& actions,
                                      const std::optional<helix::HubBlockedLoad>& hub_blocked) {
    // The diagram and hub card of the fault before are handed back.
    end_fault();

    actions_ = actions;
    // A fault the backend offers nothing for still needs a way to close it.
    if (actions_.empty()) {
        actions_.push_back({lv_tr("OK"), "", "recovery_fault::dismiss", "primary"});
    }
    if (actions_.size() > kMaxActions) {
        spdlog::warn("[{}] {} recovery actions, showing the first {}", get_name(), actions_.size(),
                     kMaxActions);
        actions_.resize(kMaxActions);
    }

    // Some firmware welds a monospace position diagram onto its lane faults,
    // which our proportional font renders as noise (#1184). Publish the stop point to the
    // <fault_path> graphic and drop the art rows from the text. An
    // unrecognised detail sets the subject to 0 (graphic hidden) and comes back
    // unchanged.
    title_ = title;
    message_ = fault_path_.apply(detail);
    // Published before the panel is built, so it opens in the hub's current state.
    if (hub_blocked) {
        // The hold is on the load itself: a set the load has left (the print is no
        // longer paused) has another action in the primary slot.
        hub_block_.begin(*hub_blocked, &fault_path_, actions_.front().waits_for_clear_hub);
    }

    if (!hub_blocked) {
        // Closes the fault before, whichever shape it had; its panel's host wakes.
        close_surfaces();
        const bool shown = show_dialog();
        if (!shown) {
            end_fault();
        }
        return shown;
    }
    close_dialog();

    // Only a panel that is on top and not on its way out is rebuilt in place. Any other
    // tree (closing, covered by another screen) is dropped and a new one opened on top:
    // a close already asked for belongs to the old tree and cannot reach the new one.
    const bool in_place =
        overlay_root_ && leaving_ == Leaving::Nobody && helix::nav::is_on_top(overlay_root_);
    leaving_ = Leaving::Nobody;
    bool shown = false;
    if (in_place) {
        shown = rebuild();
    } else {
        if (overlay_root_) {
            destroy_overlay_ui();
        }
        shown = show(parent);
    }
    if (!shown) {
        end_fault();
    }
    return shown;
}

void RecoveryFaultOverlay::on_dismissed() {
    // A tree that leaves the stack on its own account ends the fault it showed; one
    // dropped by show_fault() or ensure_on_top() never reaches here. A dialog that took
    // over holds the diagram now.
    if (!dialog_open()) {
        end_fault();
    }
    const Leaving how = std::exchange(leaving_, Leaving::Nobody);
    if (how != Leaving::Owner && dismiss_callback_) {
        dismiss_callback_(how == Leaving::Answer);
    }
}

void RecoveryFaultOverlay::send(const helix::RecoveryAction& action) {
    // Nothing to run is the dismiss affordance: close, send nothing. The callback must
    // not present a new fault synchronously: it would be closed with this one.
    if (!only_closes(action) && action_callback_) {
        action_callback_(action);
    }
}

void RecoveryFaultOverlay::run_action(size_t index) {
    // The tree being tapped carries the actions it was built with.
    if (index >= built_actions_.size()) {
        leaving_ = Leaving::Answer;
        close();
        return;
    }
    // A copy: the callback may replace the list.
    const helix::RecoveryAction action = built_actions_[index];
    send(action);
    leaving_ = Leaving::Answer;
    close();
}

} // namespace helix::ui
