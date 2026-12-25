// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_preflight_check_modal.h"

#include "ui_callback_helpers.h"
#include "ui_error_reporting.h"
#include "ui_icon.h"
#include "ui_print_preparation_manager.h"
#include "ui_swatch.h"
#include "ui_utils.h"

#include "ams_backend.h"
#include "ams_remap.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/static_panel_registry.h"
#include "core/static_subject_registry.h"
#include "core/subject.h"
#include "display_numbering.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl.h"
#include "printer_state.h"
#include "subject_managed_panel.h"
#include "theme_manager.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <vector>

namespace helix::ui {

namespace {

constexpr const char* kLogName = "Preflight Check";

// Map a ToolCheck severity to the severity icon's glyph source + variant.
// The <icon> widget owns glyph + color, so a single setter pair covers both.
struct SeverityVisual {
    const char* icon_src;
    const char* variant;
};

SeverityVisual severity_visual(helix::ToolCheck::Severity sev) {
    switch (sev) {
    case helix::ToolCheck::Severity::Ok:
        return {"check", "success"};
    case helix::ToolCheck::Severity::ColorMismatch:
    case helix::ToolCheck::Severity::MaterialMismatch:
        return {"alert", "warning"};
    case helix::ToolCheck::Severity::EmptySlot:
    case helix::ToolCheck::Severity::UnknownMaterial:
        return {"close", "danger"};
    }
    return {"check", "success"};
}

// Look up the actually-seated slot for a ToolCheck by its mapped_slot index.
// Returns nullptr when the tool maps to no slot or the slot isn't present.
const helix::AvailableSlot* find_seated_slot(const std::vector<helix::AvailableSlot>& slots,
                                             const helix::ToolCheck& check) {
    if (!helix::slot_names_source(check.mapped_slot)) {
        return nullptr;
    }
    for (const auto& slot : slots) {
        if (slot.slot_index == check.mapped_slot) {
            return &slot;
        }
    }
    return nullptr;
}

// The name the mapping chip and remap modal give @p slot_index: a seated
// AvailableSlot carries its own unit and unit-local number, which the global
// index does not on a multi-unit backend.
std::string lane_text_for(const std::vector<helix::AvailableSlot>& slots, int slot_index) {
    for (const auto& slot : slots) {
        if (slot.slot_index == slot_index) {
            return helix::FilamentMapper::slot_name(slot);
        }
    }
    if (slot_index == helix::ui::kExternalSpoolSlot) {
        return helix::FilamentMapper::external_spool_name();
    }
    return helix::ui::lane_label(helix::ui::LaneNoun::Slot, slot_index);
}

// What preflight_check_body binds. One set: each show sets them afresh.
struct PreflightSubjects {
    helix::Subject fix_shown{};
    helix::Subject fix_text{};
    char fix_text_buf[96] = {};
    /// 1 when a remap can be carried out: Map Filament shows
    helix::Subject remap_shown{};
    helix::Subject explanation{};
    char explanation_buf[256] = {};
    SubjectManager manager;
    bool initialized = false;
};

PreflightSubjects& preflight_subjects() {
    static PreflightSubjects s;
    return s;
}

void on_set_material_cb(lv_event_t* e) {
    if (auto* panel = OverlayBase::from_event<PreflightCheckOverlay>(e)) {
        panel->apply_material_fix();
    } else if (auto* modal = Modal::from_event<PreflightCheckModal>(e)) {
        modal->apply_material_fix();
    }
}

} // namespace

void PreflightContent::init_subjects() {
    auto& s = preflight_subjects();
    if (s.initialized) {
        return;
    }
    UI_MANAGED_SUBJECT_INT(s.fix_shown, 0, "preflight_material_fix_shown", s.manager);
    UI_MANAGED_SUBJECT_STRING(s.fix_text, s.fix_text_buf, "", "preflight_material_fix_text",
                              s.manager);
    UI_MANAGED_SUBJECT_INT(s.remap_shown, 0, "preflight_remap_shown", s.manager);
    UI_MANAGED_SUBJECT_STRING(s.explanation, s.explanation_buf, "", "preflight_explanation",
                              s.manager);
    lv_xml_register_event_cb(nullptr, "on_preflight_set_material", on_set_material_cb);
    s.initialized = true;
    StaticSubjectRegistry::instance().register_deinit("PreflightCheck", [] {
        auto& subjects = preflight_subjects();
        subjects.manager.deinit_all();
        subjects.initialized = false;
    });
}

void PreflightContent::apply_material_fix() {
    const auto fix = result_.material_fix();
    AmsBackend* backend = AmsState::instance().get_backend();
    if (!fix || !backend) {
        return;
    }
    const SlotInfo original = backend->get_slot_info(fix->slot);
    SlotInfo edited = original;
    edited.material = fix->material;
    spdlog::info("[PreflightCheck] Setting slot {} material to '{}' from the file for T{}",
                 fix->slot, fix->material, fix->tool_index);
    const AmsError err = AmsState::instance().commit_slot_edit(fix->slot, original, edited);
    if (!err.success() && !err.partially_applied) {
        NOTIFY_ERROR(lv_tr("Could not set the material: {}"), err.user_msg);
    }
}

PreflightCheckModal::PreflightCheckModal() {
    PreflightContent::init_subjects();
}

void PreflightCheckModal::on_show() {
    // Wire the three action buttons programmatically (mirrors the spaghetti /
    // runout-guidance modals). No XML callbacks on these buttons, so there's
    // no double-wiring.
    //   btn_primary   → on_ok()       → Print Anyway
    //   btn_secondary → on_cancel()   → Cancel
    //   btn_tertiary  → on_tertiary() → Map Filament…
    wire_ok_button("btn_primary");
    wire_cancel_button("btn_secondary");
    wire_tertiary_button("btn_tertiary");
    content_.populate(dialog());
}

void PreflightContent::populate(lv_obj_t* root) {
    auto& s = preflight_subjects();
    // Remap is only offered when a remap can actually be carried out, which is
    // more than the backend's declared route: a route it has not discovered yet
    // (AD5X IFS before `_IFS_VARS`), a job with no tools, or a rewrite that
    // cannot run (no HelixPrint plugin, or a transport that keeps no local copy)
    // all end in a refusal the opener would have to deliver.
    // One tool check per tool, so checks.size() is this job's tool count.
    auto block = helix::printer::RemapBlock::NoStrategy;
    if (auto* backend = AmsState::instance().get_backend()) {
        block = helix::printer::remap_block(*backend,
                                            PrintPreparationManager::gcode_rewrite_block_for(
                                                &get_printer_state(), get_moonraker_api()),
                                            static_cast<int>(result_.checks.size()));
    }
    const bool remap_supported = block == helix::printer::RemapBlock::None;
    lv_subject_set_int(&s.remap_shown, remap_supported ? 1 : 0);

    lv_obj_t* list = root ? lv_obj_find_by_name(root, "preflight_tool_list") : nullptr;
    if (!list) {
        spdlog::warn("[PreflightCheck] preflight_tool_list widget not found");
        return;
    }
    build_rows(list);

    // Explanation line: describe the first blocking (empty-slot) check.
    {
        const auto slots = AmsState::instance().collect_available_slots();
        std::string text;
        for (const auto& check : result_.checks) {
            if (check.severity == helix::ToolCheck::Severity::UnknownMaterial) {
                char buf[192];
                const std::string lane_text = lane_text_for(slots, check.mapped_slot);
                snprintf(buf, sizeof(buf),
                         lv_tr("%s uses %s, which has filament but no material set. A "
                               "calibration this print runs needs it."),
                         helix::ui::tool_label(check.tool_index).c_str(), lane_text.c_str());
                text = buf;
                break;
            }
            if (check.severity == helix::ToolCheck::Severity::EmptySlot && !check.reason.empty()) {
                text = check.reason;
                break;
            }
            if (check.severity == helix::ToolCheck::Severity::EmptySlot) {
                char buf[160];
                if (!helix::slot_names_source(check.mapped_slot)) {
                    // No lane feeds the tool at all: the printer's table assigns
                    // it none, or auto matching found no compatible loaded lane.
                    // Either way the missing piece is the assignment.
                    snprintf(buf, sizeof(buf),
                             lv_tr("%s has no lane assigned. Pick one before printing."),
                             helix::ui::tool_label(check.tool_index).c_str());
                } else {
                    const auto* seated = find_seated_slot(slots, check);
                    // A seated AvailableSlot carries its own unit and
                    // unit-local number, which agree with the mapping chip
                    // and remap modal; the global mapped_slot does not on a
                    // multi-unit backend. No seated slot to name means no
                    // AvailableSlot at all, so lane_text_for() names it from
                    // the global index, the best answer left.
                    const std::string lane_text = seated ? helix::FilamentMapper::slot_name(*seated)
                                                         : lane_text_for(slots, check.mapped_slot);
                    snprintf(buf, sizeof(buf),
                             lv_tr("%s needs filament in %s, which is empty — "
                                   "this print will run out."),
                             helix::ui::tool_label(check.tool_index).c_str(), lane_text.c_str());
                }
                text = buf;
                break;
            }
        }
        if (text.empty()) {
            text = lv_tr("Some filaments don't match the slicer's intent.");
        }
        lv_subject_set_string(&s.explanation, text.c_str());
    }

    // A material the file names for an unset slot is one tap away; the slot's
    // name matches the explanation's.
    const auto fix = result_.material_fix();
    if (fix) {
        const std::string lane_text =
            lane_text_for(AmsState::instance().collect_available_slots(), fix->slot);
        char buf[sizeof(s.fix_text_buf)];
        snprintf(buf, sizeof(buf), lv_tr("Set %s to %s"), lane_text.c_str(), fix->material.c_str());
        lv_subject_set_string(&s.fix_text, buf);
    }
    lv_subject_set_int(&s.fix_shown, fix ? 1 : 0);

    spdlog::debug("[PreflightCheck] Shown with {} checks, remap={}", result_.checks.size(),
                  helix::printer::remap_block_name(block));
}

void PreflightContent::build_rows(lv_obj_t* list) {
    helix::ui::safe_clean_children(list);

    // Seated color/material is not on ToolCheck — fetch the live slots once and
    // pass them down so each row indexes by mapped_slot.
    const auto slots = AmsState::instance().collect_available_slots();

    for (const auto& check : result_.checks) {
        create_tool_row(list, check, slots);
    }
}

lv_obj_t* PreflightContent::create_tool_row(lv_obj_t* list, const helix::ToolCheck& check,
                                            const std::vector<helix::AvailableSlot>& slots) {
    // Component is registered under its filename (preflight_check_tool_row), not
    // its <view name>; lv_xml_create resolves by the registered name.
    // The tool label and which of swatch or EMPTY shows ride the row's props.
    const auto* seated = find_seated_slot(slots, check);
    const bool has_filament = check.slot_present && seated && !seated->is_empty;
    const std::string tool = helix::ui::tool_label(check.tool_index);
    const char* attrs[] = {"tool", tool.c_str(), "seated", has_filament ? "1" : "0", nullptr};
    auto* row = static_cast<lv_obj_t*>(lv_xml_create(list, "preflight_check_tool_row", attrs));
    if (!row) {
        return nullptr;
    }

    // Intended (slicer) color swatch.
    if (auto* intended = helix::ui::find_required(row, "intended_swatch", kLogName)) {
        helix::ui::apply_swatch_color(intended, check.intended_color, "");
    }

    // Seated swatch, painted from the live slot found by mapped_slot.
    if (has_filament) {
        if (auto* seated_swatch = helix::ui::find_required(row, "seated_swatch", kLogName)) {
            helix::ui::apply_swatch_color(
                seated_swatch, seated->color_rgb, seated->multi_color_hexes,
                helix::ui::swatch_finish(seated->finish), seated->translucent);
        }
    }

    if (auto* sev_icon = helix::ui::find_required(row, "severity_icon", kLogName)) {
        const auto vis = severity_visual(check.severity);
        helix::ui::icon::set_source(sev_icon, vis.icon_src);
        helix::ui::icon::set_variant(sev_icon, vis.variant);
    }

    return row;
}

int preflight_problem_count(const helix::PreflightResult& result) {
    return static_cast<int>(
        std::count_if(result.checks.begin(), result.checks.end(), [](const helix::ToolCheck& c) {
            return c.severity != helix::ToolCheck::Severity::Ok;
        }));
}

bool show_preflight_check(const helix::PreflightResult& result, PreflightActions actions) {
    if (preflight_problem_count(result) > 1) {
        return get_preflight_check_overlay().show_checks(result, std::move(actions));
    }
    auto modal = std::make_unique<PreflightCheckModal>();
    modal->set_checks(result);
    modal->set_on_force(std::move(actions.on_force));
    modal->set_on_remap(std::move(actions.on_remap));
    modal->set_on_closed(std::move(actions.on_closed));
    return Modal::show_owned(std::move(modal), lv_screen_active());
}

// Panel

PreflightCheckOverlay& get_preflight_check_overlay() {
    return lazy_global<PreflightCheckOverlay>("PreflightCheckOverlay");
}

void PreflightCheckOverlay::init_subjects() {
    PreflightContent::init_subjects();
}

void PreflightCheckOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_preflight_set_material", on_set_material_cb},
        {"on_preflight_print_anyway",
         [](lv_event_t* e) {
             if (auto* self = from_event<PreflightCheckOverlay>(e)) {
                 self->choose(&PreflightActions::on_force);
             }
         }},
        {"on_preflight_map_filament",
         [](lv_event_t* e) {
             if (auto* self = from_event<PreflightCheckOverlay>(e)) {
                 self->choose(&PreflightActions::on_remap);
             }
         }},
        {"on_preflight_cancel",
         [](lv_event_t* e) {
             if (auto* self = from_event<PreflightCheckOverlay>(e)) {
                 self->choose(nullptr);
             }
         }},
    });
}

lv_obj_t* PreflightCheckOverlay::create(lv_obj_t* parent) {
    if (!create_overlay_from_xml(parent, xml_component())) {
        return nullptr;
    }
    content_.populate(overlay_root_);
    return overlay_root_;
}

bool PreflightCheckOverlay::show_checks(const helix::PreflightResult& result,
                                        PreflightActions actions) {
    ensure_subjects();
    // A question this one replaces closes as a dismissal would close it.
    if (auto replaced = std::exchange(actions_.on_closed, nullptr); replaced && is_open()) {
        replaced();
    }
    content_.set_checks(result);
    actions_ = std::move(actions);
    return ask();
}

void PreflightCheckOverlay::choose(std::function<void()> PreflightActions::*action) {
    if (!is_open()) {
        return; // answered already
    }
    // Closed before the action, which may navigate. A copy: it may ask again.
    answer();
    if (auto run = action ? actions_.*action : std::function<void()>{}) {
        run();
    }
}

void PreflightCheckOverlay::apply_material_fix() {
    if (is_open()) {
        answer();
        content_.apply_material_fix();
    }
}

void PreflightCheckOverlay::closed(bool /*left*/) {
    if (auto done = std::exchange(actions_.on_closed, nullptr)) {
        done();
    }
}

} // namespace helix::ui
