// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui_spool_tag_prompt.h"

#include "ui_filament_slot_picker.h"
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

FilamentSlotPicker& picker() {
    // Never destroyed: its destructor deletes LVGL objects, and a static's destructor
    // runs after lv_deinit(), which already freed the screen holding them.
    static FilamentSlotPicker* p = new FilamentSlotPicker();
    return *p;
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
        if (picker().is_visible()) {
            picker().hide();
        }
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

/// The source's own slots as picker rows, for a printer with no filament system here.
std::vector<AvailableSlot> source_rows(const spool_tags::Choices& choices) {
    std::vector<AvailableSlot> rows;
    for (std::size_t i = 0; i < choices.slots.size(); ++i) {
        const auto& ch = choices.slots[i];
        AvailableSlot row{};
        row.slot_index = static_cast<int>(i);
        row.backend_index = 0;
        row.color_rgb = ch.color_rgb.value_or(0);
        row.material = ch.material;
        row.is_empty = !ch.loaded;
        row.current_tool_mapping = -1;
        row.local_slot_index = static_cast<int>(i);
        row.unit_display_name = ch.label;
        rows.push_back(std::move(row));
    }
    return rows;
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
    AmsBackend* backend = AmsState::instance().get_backend();
    std::vector<AvailableSlot> rows;
    const bool ours = backend != nullptr;
    if (ours) {
        rows = AmsState::instance().collect_available_slots();
    } else if (s.choices) {
        rows = source_rows(*s.choices);
    }
    if (rows.empty()) {
        spdlog::info("[SpoolTagPrompt] A tag was read but there is no lane to offer");
        return;
    }
    FilamentSlotPicker::Options options;
    options.title = fmt::format(fmt::runtime(lv_tr("Spool detected: {}")), read_name(*s.last));
    options.highlight_trigger = false;
    if (s.choices && s.choices->create_spool) {
        options.extra_choice = lv_tr("Add to Spoolman");
    }
    options.cancel_choice = lv_tr("Cancel");
    options.on_dismiss = [] { spool_tags::controller().cancel(); };
    // The source's slots, read when the picker opens, answer a no-backend pick.
    const spool_tags::Choices offer = s.choices.value_or(spool_tags::Choices{});
    picker().show(
        lv_screen_active(), lv_screen_active(), rows, FilamentSlotPicker::Selection{},
        [ours, offer](const FilamentSlotPicker::Selection& sel) {
            auto& ctl = spool_tags::controller();
            if (sel.is_extra) {
                ctl.create_spool();
                return;
            }
            if (sel.slot_index < 0) {
                return;
            }
            if (!ours) {
                const auto i = static_cast<std::size_t>(sel.slot_index);
                if (i < offer.slots.size()) {
                    ctl.assign_source_slot(offer.slots[i].slot);
                }
                return;
            }
            AmsBackend* b = AmsState::instance().get_backend();
            if (b != nullptr) {
                ctl.pick(sel.slot_index, b->tag_lane_name(sel.slot_index));
            }
        },
        options);
}

} // namespace helix::ui
