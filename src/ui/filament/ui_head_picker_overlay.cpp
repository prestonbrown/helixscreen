// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui_head_picker_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_error_reporting.h"
#include "ui_nav.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "core/static_subject_registry.h"
#include "core/subject.h"
#include "core/text_io.h"
#include "display_numbering.h"
#include "filament_op_execute.h"
#include "filament_op_slot_resolver.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl.h"
#include "subject_managed_panel.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <memory>

namespace helix::ui {

namespace {

// The opening direction's copy, published before the picker's XML is created
// so the freshly bound title and primary button read the right strings.
// Process-wide rather than a member (same shape as the sidebar's gating
// subjects): the XML tree bound to these outlives the panel's exit animation,
// and an instance-owned subject would be deinit'd out from under a live
// binding.
helix::Subject s_title_text{};
helix::Subject s_action_text{};
helix::Subject s_has_selection{}; ///< 1 while any row is ticked: enables the button
std::string s_title_owned;
std::string s_action_owned;
bool s_direction_subjects_initialized = false;
SubjectManager s_subjects;

void init_direction_subjects() {
    if (s_direction_subjects_initialized) {
        return;
    }
    s_title_text.init_pointer(nullptr);
    s_action_text.init_pointer(nullptr);
    s_subjects.publish("head_picker_title_text", &s_title_text);
    s_subjects.publish("head_picker_action_text", &s_action_text);
    s_has_selection.init_int(0);
    s_subjects.publish("head_picker_has_selection", &s_has_selection);
    s_direction_subjects_initialized = true;

    StaticSubjectRegistry::instance().register_deinit("HeadPickerOverlayDirection", []() {
        if (s_direction_subjects_initialized && lv_is_initialized()) {
            s_subjects.deinit_all();
            s_direction_subjects_initialized = false;
        }
    });
}

} // namespace

// filament_op_eligibility_reason() returns runtime-chosen strings, so the
// extractor cannot see them at the lv_tr() call site in dispatch(). This never
// runs; it lists every reason as a literal key.
// clang-format off
[[maybe_unused]] static void eligibility_reason_translation_hints_() {
    (void)lv_tr("empty"); (void)lv_tr("already loaded"); (void)lv_tr("not loaded");
    (void)lv_tr("feeder not in automatic mode"); (void)lv_tr("filament sensor disabled");
    (void)lv_tr("busy"); (void)lv_tr("feeder error");
}
// clang-format on

bool HeadPickerOverlay::show_owned(HeadPickOp op, Confirm on_confirm) {
    // One picker at a time, so one instance serves every opener; a refused request
    // leaves the open picker's title and button as they are.
    HeadPickerOverlay& picker = get_head_picker_overlay();
    if (picker.is_visible()) {
        return false;
    }
    init_direction_subjects();

    // One lv_tr() per literal: the extractor cannot see keys chosen inside a
    // ternary.
    const char* title = lv_tr("Load into which tool?");
    const char* action = lv_tr("Load");
    switch (op) {
    case HeadPickOp::Load:
        break;
    case HeadPickOp::Unload:
        title = lv_tr("Unload which tool?");
        action = lv_tr("Unload");
        break;
    case HeadPickOp::Mount:
        title = lv_tr("Pick up which tool?");
        action = lv_tr("Pick up");
        break;
    case HeadPickOp::SeatByHand:
        title = lv_tr("Seat which tool by hand?");
        action = lv_tr("Seat");
        break;
    case HeadPickOp::CalibrateOffsets:
        title = lv_tr("Calibrate which tools?");
        action = lv_tr("Calibrate");
        break;
    }
    // Copy first, publish second: set_pointer fires observers synchronously,
    // and they read the buffer, so the owned strings must already hold the new
    // text when they do.
    s_title_owned = title;
    s_action_owned = action;
    lv_subject_set_pointer(&s_title_text, s_title_owned.data());
    lv_subject_set_pointer(&s_action_text, s_action_owned.data());

    picker.op_ = op;
    picker.on_confirm_ = std::move(on_confirm);
    if (!picker.show(lv_screen_active())) {
        picker.on_confirm_ = nullptr;
        return false;
    }
    return true;
}

void HeadPickerOverlay::register_callbacks() {
    register_xml_callbacks({{"head_picker_confirm_cb", [](lv_event_t* e) {
                                 if (auto* self = from_event<HeadPickerOverlay>(e))
                                     self->on_ok();
                             }}});
}

bool HeadPickerOverlay::show_select_all(size_t enabled_rows, size_t cap, bool single_select) {
    return !single_select && enabled_rows >= 2 && (cap == 0 || cap >= enabled_rows);
}

std::vector<int> HeadPickerOverlay::selected_slots(const std::vector<std::string>& keys) {
    std::vector<int> slots;
    slots.reserve(keys.size());
    for (const auto& key : keys) {
        const auto slot = helix::text_io::parse_leading<int>(key);
        if (!slot) {
            spdlog::warn("[HeadPickerOverlay] non-numeric row key '{}' - ignoring selection", key);
            return {};
        }
        slots.push_back(*slot);
    }
    return slots;
}

namespace {

/// What is in the lane and where it stands, or empty when nothing can be said.
std::string contents_suffix(const SlotInfo& info, std::optional<bool> present, bool at_toolhead) {
    if (!info.material.empty()) {
        // Readiness is the sensor's to claim: with no reading, name the
        // material alone.
        const char* where = nullptr;
        if (at_toolhead) {
            where = lv_tr("loaded");
        } else if (present) {
            where = *present ? lv_tr("ready to load") : lv_tr("empty");
        }
        if (!where) {
            return " (" + info.material + ")"; // material: no i18n
        }
        return " (" + info.material + " - " + where + ")";
    }
    if (present && !*present) {
        return std::string(" (") + lv_tr("Empty") + ")";
    }
    return {};
}

} // namespace

std::string HeadPickerOverlay::row_label(LaneNoun noun, int slot, const SlotInfo& info,
                                         std::optional<bool> present, bool at_toolhead) {
    return active_tool_lane_label(noun, slot) + contents_suffix(info, present, at_toolhead);
}

bool HeadPickerOverlay::row_at_toolhead(const AmsBackend& backend, int head, int slot) {
    if (slot < 0) {
        return false;
    }
    // One slot per head: a head known to hold filament holds this slot's.
    return backend.can_unload_from_toolhead(slot) ||
           (backend.get_topology() == PathTopology::PARALLEL &&
            backend.head_has_filament(head).value_or(false));
}

std::string HeadPickerOverlay::head_row_label(const AmsBackend& backend, const HeadRowText& text) {
    std::string label =
        active_backend_head_badge_label(backend, backend.get_system_info(), text.head);
    if (text.show_slot && text.slot >= 0) {
        label += " \u00b7 " + active_tool_lane_label(text.slot_noun, text.slot);
    }
    if (!text.reason.empty()) {
        return label + " (" + text.reason + ")";
    }
    if (text.slot < 0) {
        return label;
    }
    return label + contents_suffix(text.info, text.present, text.at_toolhead);
}

HeadPickerOverlay::EligibilitySift
HeadPickerOverlay::sift_eligible(const std::vector<int>& selected,
                                 const std::vector<AmsBackend::FilamentOpEligibility>& per_slot) {
    EligibilitySift out;
    out.eligible.reserve(selected.size());
    for (int slot : selected) {
        const auto idx = static_cast<size_t>(slot);
        // total_slots can shrink between the picker opening and the press;
        // a slot past the eligibility table has no value to read and no
        // refusal to name.
        if (idx >= per_slot.size()) {
            continue;
        }
        if (per_slot[idx] == AmsBackend::FilamentOpEligibility::Eligible) {
            out.eligible.push_back(slot);
        } else if (out.dropped < 0) {
            out.dropped = slot;
            out.drop_reason = per_slot[idx];
        }
    }
    return out;
}

void HeadPickerOverlay::before_show() {
    AmsBackend* backend = AmsState::instance().get_backend();
    lv_obj_t* container = lv_obj_find_by_name(get_root(), "batch_multiselect");
    if (!backend || !container) {
        spdlog::warn("[HeadPicker] {} — picker left empty",
                     backend ? "batch_multiselect not found" : "no backend");
        return;
    }

    const FilamentHeadView view = read_filament_head_view(backend, get_printer_state());
    rows_ = decide_head_picker_rows(view, op_);

    HeadRowText text;
    text.slot_noun = backend->lane_noun();
    std::vector<MultiSelectItem> items;
    items.reserve(rows_.size());
    for (const HeadPickRow& row : rows_) {
        text.head = row.head;
        text.slot = row.slot;
        // A slot is worth naming where several can feed the head, or where
        // the machine has one head and the slot is the whole answer.
        text.show_slot = !single_select(op_) &&
                         (row.lane_choice || view.heads.size() == 1 || row.slot != row.head);
        text.reason = row.enabled ? std::string() : row.reason;
        text.info = row.slot >= 0 ? backend->get_slot_info(row.slot) : SlotInfo{};
        text.present = row.slot >= 0 ? slot_presence(text.info) : std::nullopt;
        text.at_toolhead = row_at_toolhead(*backend, row.head, row.slot);
        items.push_back({std::to_string(items.size()), head_row_label(*backend, text),
                         row.preselected, row.enabled});
    }
    const auto enabled_rows = static_cast<size_t>(std::count_if(
        rows_.begin(), rows_.end(), [](const HeadPickRow& row) { return row.enabled; }));
    // A calibration is one run over every head it measures: the backend's
    // per-op cap is for filament moves.
    const size_t cap = single_select(op_) ? 1
                       : op_ == HeadPickOp::CalibrateOffsets
                           ? std::max<size_t>(rows_.size(), 1)
                           : static_cast<size_t>(std::max(view.max_heads_per_op, 1));
    multiselect_.set_select_all_label(
        show_select_all(enabled_rows, cap, single_select(op_)) ? lv_tr("All") : "");
    multiselect_.attach(container);
    multiselect_.set_max_selected(cap);
    multiselect_.set_items(items);
    const auto publish_selection = [this]() {
        lv_subject_set_int(&s_has_selection, multiselect_.get_selected_count() > 0 ? 1 : 0);
    };
    multiselect_.set_on_change(
        [publish_selection](const std::string&, bool) { publish_selection(); });
    publish_selection();
    spdlog::debug("[HeadPicker] {} row(s) populated", items.size());
}

void HeadPickerOverlay::on_dismissed() {
    // Leaving any way but the primary button answers nothing.
    on_confirm_ = nullptr;
    multiselect_.detach();
}

void HeadPickerOverlay::on_ui_destroyed() {
    multiselect_.detach();
}

std::vector<HeadPickRow> HeadPickerOverlay::chosen_rows(const std::vector<HeadPickRow>& rows,
                                                        const std::vector<std::string>& keys) {
    // A key is a row's index: a head offering several lanes has a row per lane.
    std::vector<HeadPickRow> chosen;
    for (int index : selected_slots(keys)) {
        if (index < 0 || index >= static_cast<int>(rows.size())) {
            continue;
        }
        const HeadPickRow& row = rows[static_cast<size_t>(index)];
        const bool head_taken = std::any_of(
            chosen.begin(), chosen.end(), [&](const HeadPickRow& c) { return c.head == row.head; });
        if (row.enabled && !head_taken) {
            chosen.push_back(row);
        }
    }
    return chosen;
}

void HeadPickerOverlay::on_ok() {
    if (!on_confirm_) {
        return; // already answered: a second tap while the panel slides out
    }
    const std::vector<HeadPickRow> chosen = chosen_rows(rows_, multiselect_.get_selected_keys());
    if (chosen.empty()) {
        return; // keep the picker open: nothing was chosen
    }
    // Moved out first, so a second tap cannot answer twice. The answer runs after the
    // pop, with the host active again, so what it starts is not undone by the host's
    // on_activate().
    Confirm confirm = std::move(on_confirm_);
    on_confirm_ = nullptr;
    helix::nav::go_back_then("HeadPickerOverlay::answer", [confirm, chosen]() {
        if (confirm) {
            confirm(chosen);
        }
    });
}

bool HeadPickerOverlay::dispatch_batch(AmsBackend& backend, const std::vector<int>& slots,
                                       bool load) {
    std::vector<AmsBackend::FilamentOpEligibility> per_slot;
    const AmsSystemInfo sys = backend.get_system_info();
    per_slot.reserve(static_cast<size_t>(sys.total_slots));
    for (int slot = 0; slot < sys.total_slots; ++slot) {
        per_slot.push_back(backend.slot_op_eligibility(slot, load));
    }
    const EligibilitySift sift = sift_eligible(slots, per_slot);
    if (sift.dropped >= 0) {
        // Name the first head we are dropping and why; a batch that silently
        // shrinks is worse than one that explains itself.
        NOTIFY_WARNING("{} {}: {}", lv_tr("Skipped"),
                       active_tool_lane_label(backend.lane_noun(), sift.dropped),
                       lv_tr(filament_op_eligibility_reason(sift.drop_reason)));
    }
    if (sift.eligible.empty()) {
        return false;
    }

    spdlog::info("[HeadPicker] {} batch on {} slot(s)", load ? "Load" : "Unload",
                 sift.eligible.size());
    AmsError error = load ? backend.load_filament_batch(sift.eligible)
                          : backend.unload_filament_batch(sift.eligible);
    if (!error.success()) {
        helix::ui::notify_ams_error(error, load ? lv_tr("Batch load failed")
                                                : lv_tr("Batch unload failed"));
        return false;
    }
    return true;
}

} // namespace helix::ui
