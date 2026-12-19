// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui_spool_tag_prompt.h"

#include "ui_spool_tag_pick_modal.h"
#include "ui_toast_manager.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "core/observer_factory.h"
#include "core/observer_guard.h"
#include "lvgl.h"
#include "spool_tag_controller.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <vector>

namespace helix::ui {
namespace {

ObserverGuard s_observer;
// The observer's owner argument; the handler uses no instance state.
int s_anchor = 0;
/// scan_key() of the read last offered, so one read is offered once.
std::string s_offered;
bool s_offered_picker = false;

/// The pick modal this prompt opened, while it is up; ModalStack owns it.
SpoolTagPickModal* s_modal = nullptr;
/// Which opening s_modal is, so a late close of an older one leaves it alone.
int s_modal_opening = 0;

void close_modal() {
    if (s_modal != nullptr) {
        s_modal->withdraw();
    }
}

/// What a read is called in a heading: its title, else its UID.
std::string read_name(const spool_tags::Scan& scan) {
    return scan.title.empty() ? scan.uid : scan.title;
}

void toast_pick_cb(void*) {
    open_spool_tag_picker();
}

void refresh() {
    auto& c = spool_tags::controller();
    const std::string key = spool_tags::scan_key(c.state());
    const TagPromptAction action = tag_prompt_action(key, s_offered, s_offered_picker,
                                                     c.available(), c.picked(), c.draws_picker());
    spdlog::debug("[SpoolTagPrompt] read '{}' (offered '{}'): action {}", key, s_offered,
                  static_cast<int>(action));
    switch (action) {
    case TagPromptAction::Close:
        // Only what this prompt opened: nothing was offered at startup.
        if (s_offered.empty()) {
            return;
        }
        if (key.empty()) {
            s_offered.clear();
        }
        close_modal();
        ToastManager::instance().hide(toast_pick_cb, nullptr);
        return;
    case TagPromptAction::Keep:
        return;
    case TagPromptAction::Picker:
        s_offered = key;
        s_offered_picker = true;
        ToastManager::instance().hide(toast_pick_cb, nullptr);
        open_spool_tag_picker();
        return;
    case TagPromptAction::Toast: {
        s_offered = key;
        s_offered_picker = false;
        const std::string message =
            fmt::format(fmt::runtime(lv_tr("Spool tag read: {}")), read_name(*c.state().last));
        ToastManager::instance().show_with_action(ToastSeverity::INFO, message.c_str(),
                                                  lv_tr("Pick lane"), toast_pick_cb, nullptr);
        return;
    }
    }
}

} // namespace

TagPromptAction tag_prompt_action(const std::string& key, const std::string& offered,
                                  bool offered_picker, bool available, bool picked,
                                  bool draws_picker) {
    if (key.empty() || !available || picked) {
        return TagPromptAction::Close;
    }
    if (key == offered && (offered_picker || !draws_picker)) {
        return TagPromptAction::Keep;
    }
    return draws_picker ? TagPromptAction::Picker : TagPromptAction::Toast;
}

void start_spool_tag_prompt(lv_subject_t* version, const SubjectLifetime& lifetime) {
    if (s_observer || version == nullptr) {
        return;
    }
    s_observer = observe<int>(version, &s_anchor, [](int*, int) { refresh(); }, lifetime);
}

void open_spool_tag_picker() {
    auto& c = spool_tags::controller();
    const spool_tags::ScanState& s = c.state();
    if (!c.available() || !s.pending || !s.last || c.picked()) {
        return;
    }
    std::vector<int> lanes;
    for (const AvailableSlot& row : AmsState::instance().collect_available_slots()) {
        lanes.push_back(row.slot_index);
    }
    const spool_tags::Choices offer = s.choices.value_or(spool_tags::Choices{});
    if (lanes.empty() && offer.slots.empty()) {
        spdlog::info("[SpoolTagPrompt] A tag was read but there is no lane to offer");
        return;
    }
    close_modal();
    SpoolTagPickModal::Handlers handlers;
    handlers.on_pick = [has_lanes = !lanes.empty(), offer](int answer) {
        auto& ctl = spool_tags::controller();
        if (!has_lanes) {
            const auto i = static_cast<std::size_t>(answer);
            if (i < offer.slots.size()) {
                ctl.assign_source_slot(offer.slots[i].slot);
            }
            return;
        }
        if (AmsBackend* b = AmsState::instance().get_backend()) {
            ctl.pick(answer, b->tag_lane_name(answer));
        }
    };
    handlers.on_create = [] { spool_tags::controller().create_spool(); };
    handlers.on_dismiss = [] { spool_tags::controller().cancel(); };
    const int opening = ++s_modal_opening;
    handlers.on_closed = [opening] {
        if (s_modal_opening == opening) {
            s_modal = nullptr;
        }
    };
    auto modal = std::make_unique<SpoolTagPickModal>(*s.last, std::move(lanes), offer, handlers);
    SpoolTagPickModal* shown = modal.get();
    if (Modal::show_owned(std::move(modal), lv_screen_active())) {
        s_modal = shown;
    }
}

} // namespace helix::ui
