// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "recovery_fault_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_nav.h"

#include <spdlog/spdlog.h>

#include <array>

namespace helix::ui {

namespace {

/// The button row's slots in the order actions fill them.
constexpr std::array<const char*, RecoveryFaultOverlay::kMaxActions> kSlots = {
    "primary", "secondary", "tertiary", "quaternary"};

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

lv_obj_t* RecoveryFaultOverlay::create(lv_obj_t* parent) {
    // The labels and the actions a tap runs are taken from one list in one place: a tree
    // can only ever send what it says.
    built_actions_ = actions_;
    std::vector<std::string> strings;
    auto add = [&](std::string key, std::string value) {
        strings.push_back(std::move(key));
        strings.push_back(std::move(value));
    };
    add("title", title_);
    add("message", message_);
    for (size_t i = 0; i < kMaxActions; ++i) {
        const std::string slot = kSlots[i];
        const bool used = i < built_actions_.size();
        add(slot + "_text", used ? built_actions_[i].label : std::string{});
        add(slot + "_variant", variant_for_style(used ? built_actions_[i].style : std::string{}));
        // The first action is the one to take; the rest sit unfilled beside it.
        add(slot + "_solid", i == 0 ? "true" : "false");
        add(slot + "_user_data", std::to_string(i));
        if (i > 0) {
            add("hide_" + slot, used ? "false" : "true");
        }
    }
    std::vector<const char*> ptrs;
    for (const auto& str : strings) {
        ptrs.push_back(str.c_str());
    }
    ptrs.push_back(nullptr);
    if (!create_overlay_from_xml(parent, xml_component(), ptrs.data())) {
        return nullptr;
    }
    return overlay_root_;
}

bool RecoveryFaultOverlay::is_open() const {
    return overlay_root_ && helix::nav::is_open(overlay_root_);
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
    if (is_open()) {
        schedule_close(Leaving::Owner);
    }
}

void RecoveryFaultOverlay::schedule_close(Leaving how) {
    leaving_ = how;
    // A fault shown before this runs takes the panel over and the close is void: it
    // would otherwise close the new fault, unseen.
    const uint64_t epoch = ++close_epoch_;
    object_lifetime_.defer("RecoveryFaultOverlay::close", [this, epoch] {
        if (epoch == close_epoch_) {
            close();
        }
    });
}

void RecoveryFaultOverlay::ensure_on_top() {
    lv_obj_t* root = get_root();
    if (!root || reopening_ || !helix::nav::is_in_stack(root) || helix::nav::is_on_top(root)) {
        return;
    }
    // Another screen buried it. It is closed and opened again on top, from the same
    // fault, once the navigation stack has let go of the old tree.
    reopening_ = true;
    const uint64_t epoch = ++reopen_epoch_;
    close();
    reopen_when_closed(epoch, kReopenAttempts);
}

void RecoveryFaultOverlay::reopen_when_closed(uint64_t epoch, int attempts_left) {
    object_lifetime_.defer("RecoveryFaultOverlay::reopen", [this, epoch, attempts_left] {
        if (epoch != reopen_epoch_) {
            return; // a fault shown meanwhile took the panel over
        }
        lv_obj_t* root = get_root();
        if (root && helix::nav::is_showing(root) && attempts_left > 0) {
            reopen_when_closed(epoch, attempts_left - 1);
            return;
        }
        if (root) {
            destroy_overlay_ui();
        }
        reopening_ = false;
        show(parent_screen_ ? parent_screen_ : lv_screen_active());
    });
}

void RecoveryFaultOverlay::end_fault() {
    hub_block_.end();
    fault_path_.release();
}

bool RecoveryFaultOverlay::show_fault(lv_obj_t* parent, const std::string& title,
                                      const std::string& detail,
                                      const std::vector<helix::RecoveryAction>& actions,
                                      const std::optional<helix::HubBlockedLoad>& hub_blocked) {
    // This fault takes the panel over: a close asked for before it is void, and the
    // diagram and hub card of the one before are handed back.
    ++close_epoch_;
    ++reopen_epoch_;
    reopening_ = false;
    leaving_ = Leaving::Nobody;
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

    bool shown = false;
    if (overlay_root_ && helix::nav::is_open(overlay_root_)) {
        // On the stack, covered or not: its tree is rebuilt from the new fault in place.
        shown = rebuild();
        ensure_on_top();
    } else {
        // A tree that is closing still shows the old fault; it goes before the new one
        // is built.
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
    // Raising the panel over a screen that buried it closes and opens it again; the
    // fault is still on screen.
    if (reopening_) {
        return;
    }
    end_fault();
    const Leaving how = std::exchange(leaving_, Leaving::Nobody);
    if (how != Leaving::Owner && dismiss_callback_) {
        dismiss_callback_(how == Leaving::Answer);
    }
}

void RecoveryFaultOverlay::run_action(size_t index) {
    // The tree being tapped carries the actions it was built with.
    if (index >= built_actions_.size()) {
        schedule_close(Leaving::Answer);
        return;
    }
    // A copy: the callback may replace the list.
    const helix::RecoveryAction action = built_actions_[index];
    // Nothing to run is the dismiss affordance: close, send nothing. The callback must
    // not present a new fault synchronously: it would be closed with this one.
    if ((!action.gcode.empty() || !action.guided_flow.empty()) && action_callback_) {
        action_callback_(action);
    }
    schedule_close(Leaving::Answer);
}

} // namespace helix::ui
