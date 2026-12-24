// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_spool_tag_pick_overlay.h"

#include "ui_ams_mini_status.h"
#include "ui_callback_helpers.h"
#include "ui_nav.h"
#include "ui_row_text.h"
#include "ui_spool_canvas.h"
#include "ui_temperature_utils.h"

#include "core/static_subject_registry.h"
#include "core/subject.h"
#include "lvgl.h"
#include "spool_remaining_format.h"
#include "subject_managed_panel.h"
#include "theme_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>

namespace helix::ui {
namespace {

/// The lane spools' size in the list, before UI scaling.
constexpr int kChoiceSpoolPx = 64;
constexpr int kChoiceBadgePx = 18;
/// Each lane's label width beside a spool of the base size: room for "Silk PLA" and "1000 g".
constexpr int kChoiceTextPx = 84;

/// The spool size for @p count choices in @p list: as large as they all still fit side by
/// side, between the base size and what this screen's height has room for.
int choice_spool_px(lv_obj_t* list, std::size_t count) {
    lv_obj_update_layout(list);
    const int each = lv_obj_get_content_width(list) / std::max<int>(1, static_cast<int>(count));
    const int text = each - 3 * theme_manager_get_spacing("space_xs");
    const int base = ui_px(kChoiceSpoolPx);
    return std::clamp(text * kChoiceSpoolPx / kChoiceTextPx, base,
                      std::max<int>(base, theme_manager_get_spacing("spool_tag_choice_spool")));
}

// Process-wide: the tree outlives the panel's exit animation, so instance-owned
// subjects would die under the labels bound to them.
struct PickSubjects {
    helix::Subject name{};
    helix::Subject details{};
    helix::Subject no_create{}; ///< 1 hides "Add to Spoolman"
    char name_buf[128] = {};
    char details_buf[128] = {};
    SubjectManager manager;
    bool initialized = false;
};

PickSubjects& pick_subjects() {
    static PickSubjects s;
    return s;
}

void init_pick_subjects() {
    auto& s = pick_subjects();
    if (s.initialized) {
        return;
    }
    UI_MANAGED_SUBJECT_STRING_N(s.name, s.name_buf, sizeof(s.name_buf), "", "spool_tag_pick_name",
                                s.manager);
    UI_MANAGED_SUBJECT_STRING_N(s.details, s.details_buf, sizeof(s.details_buf), "",
                                "spool_tag_pick_details", s.manager);
    UI_MANAGED_SUBJECT_INT(s.no_create, 1, "spool_tag_pick_no_create", s.manager);
    s.initialized = true;
    StaticSubjectRegistry::instance().register_deinit("SpoolTagPickOverlay", []() {
        auto& p = pick_subjects();
        p.manager.deinit_all();
        p.initialized = false;
    });
}

/// What a read is called: its title, else its UID.
std::string read_name(const spool_tags::Scan& scan) {
    return scan.title.empty() ? scan.uid : scan.title;
}

/// @p rgb, or the muted text color for a tag or slot that states none.
lv_color_t spool_color(const std::optional<uint32_t>& rgb) {
    return rgb ? lv_color_hex(*rgb) : theme_manager_get_color("text_muted");
}

std::string str_index(int i) {
    return std::to_string(i);
}

} // namespace

std::string SpoolTagPickOverlay::details_text(const spool_tags::Scan& scan) {
    std::string out;
    const auto add = [&out](const std::string& part) {
        if (part.empty()) {
            return;
        }
        if (!out.empty()) {
            out += " \xC2\xB7 "; // middle dot
        }
        out += part;
    };
    if (!scan.filament) {
        add(scan.material);
        return out;
    }
    const spool_tags::ScanFilament& f = *scan.filament;
    if (f.weight_g) {
        add(helix::format_spool_grams(*f.weight_g));
    }
    char buf[48];
    if (f.nozzle_min_c && f.nozzle_max_c) {
        add(temperature::format_temperature_range(*f.nozzle_min_c, *f.nozzle_max_c, buf,
                                                  sizeof(buf)));
    } else if (f.nozzle_max_c) {
        add(temperature::format_temperature(*f.nozzle_max_c, buf, sizeof(buf)));
    }
    if (f.bed_c) {
        add(std::string(lv_tr("bed")) + " " +
            temperature::format_temperature(*f.bed_c, buf, sizeof(buf)));
    }
    return out;
}

void SpoolTagPickOverlay::register_callbacks() {
    register_xml_callbacks({
        {"spool_tag_lane_picked_cb",
         [](lv_event_t* e) {
             auto* self = from_event<SpoolTagPickOverlay>(e);
             if (!self) {
                 return;
             }
             auto* choice = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
             self->on_lane_picked(
                 static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(choice))));
         }},
        {"spool_tag_create_cb",
         [](lv_event_t* e) {
             if (auto* self = from_event<SpoolTagPickOverlay>(e)) {
                 self->on_create_clicked();
             }
         }},
    });
}

bool SpoolTagPickOverlay::open(spool_tags::Scan scan, std::vector<int> slots,
                               spool_tags::Choices choices, Handlers handlers) {
    // A picker still up (or sliding out) belongs to the read before: dropped silently,
    // since a close already asked for cannot reach the tree opened next.
    handlers_ = {};
    if (overlay_root_) {
        destroy_overlay_ui();
    }
    scan_ = std::move(scan);
    slots_ = std::move(slots);
    choices_ = std::move(choices);
    handlers_ = std::move(handlers);
    // The XML binds these at creation, so they exist before show().
    init_pick_subjects();
    auto& s = pick_subjects();
    lv_subject_set_string(&s.name, read_name(scan_).c_str());
    lv_subject_set_string(&s.details, details_text(scan_).c_str());
    lv_subject_set_int(&s.no_create, choices_.create_spool ? 0 : 1);
    if (!show(lv_screen_active())) {
        handlers_ = {};
        return false;
    }
    return true;
}

void SpoolTagPickOverlay::before_show() {
    lv_obj_t* root = get_root();
    if (lv_obj_t* spool = lv_obj_find_by_name(root, "spool_tag_scanned_spool")) {
        ui_spool_canvas_set_color(spool, spool_color(scan_.color_rgb));
    }
    lv_obj_t* list = lv_obj_find_by_name(root, "spool_tag_lane_choices");
    if (!list) {
        spdlog::error("[{}] spool_tag_lane_choices missing", get_name());
        return;
    }
    if (!slots_.empty()) {
        add_lane_choices(list);
    } else {
        add_source_choices(list);
    }
    // The list has its width only once the panel is laid out.
    lv_obj_add_event_cb(list, center_if_fits_cb, LV_EVENT_SIZE_CHANGED, nullptr);
    center_if_fits(list);
}

void SpoolTagPickOverlay::center_if_fits_cb(lv_event_t* e) {
    center_if_fits(static_cast<lv_obj_t*>(lv_event_get_current_target(e)));
}

void SpoolTagPickOverlay::center_if_fits(lv_obj_t* list) {
    // Lanes that all fit stand centered; more than fit start at the left edge and
    // scroll, since a centered row cut on both sides cannot scroll to its start.
    lv_obj_set_state(list, LV_STATE_USER_1, false);
    lv_obj_update_layout(list);
    const bool fits = lv_obj_get_width(list) > 0 && lv_obj_get_scroll_right(list) <= 0;
    lv_obj_set_state(list, LV_STATE_USER_1, fits);
}

void SpoolTagPickOverlay::withdraw() {
    handlers_ = {};
    if (!overlay_root_) {
        return;
    }
    // A page on the stack leaves through the navigation, which restores the covered view
    // and releases the backdrop; a tree the stack no longer holds is only freed.
    if (helix::nav::is_open(overlay_root_)) {
        close();
    } else {
        destroy_overlay_ui();
    }
}

void SpoolTagPickOverlay::add_lane_choices(lv_obj_t* list) {
    const int size = choice_spool_px(list, slots_.size());
    const std::string spool = str_index(size);
    const std::string badge = str_index(size * kChoiceBadgePx / kChoiceSpoolPx);
    for (std::size_t i = 0; i < slots_.size(); ++i) {
        const std::string slot = str_index(slots_[i]);
        const char* attrs[] = {"slot",       slot.c_str(),  "spool_size", spool.c_str(),
                               "badge_size", badge.c_str(), nullptr};
        auto* choice = static_cast<lv_obj_t*>(lv_xml_create(list, "spool_tag_lane_choice", attrs));
        if (!choice) {
            continue;
        }
        // DECLARATIVE_OK: per-item payload on a generated choice, read by lane_picked_cb.
        lv_obj_set_user_data(choice, reinterpret_cast<void*>(static_cast<intptr_t>(i)));
        ams_spool_cell_fill(choice, slots_[i], size * kChoiceTextPx / kChoiceSpoolPx);
    }
}

void SpoolTagPickOverlay::add_source_choices(lv_obj_t* list) {
    const std::string spool = str_index(choice_spool_px(list, choices_.slots.size()));
    const char* attrs[] = {"spool_size", spool.c_str(), nullptr};
    for (std::size_t i = 0; i < choices_.slots.size(); ++i) {
        const spool_tags::Choice& ch = choices_.slots[i];
        auto* choice =
            static_cast<lv_obj_t*>(lv_xml_create(list, "spool_tag_source_choice", attrs));
        if (!choice) {
            continue;
        }
        // DECLARATIVE_OK: per-item payload on a generated choice, read by lane_picked_cb.
        lv_obj_set_user_data(choice, reinterpret_cast<void*>(static_cast<intptr_t>(i)));
        set_row_label_text(choice, "source_label", ch.label.c_str());
        set_row_label_text(choice, "source_material",
                           ch.loaded ? ch.material.c_str() : lv_tr("Empty"));
        if (lv_obj_t* canvas = lv_obj_find_by_name(choice, "source_spool")) {
            ui_spool_canvas_set_color(canvas, spool_color(ch.color_rgb));
            ui_spool_canvas_set_fill_level(canvas, ch.loaded ? 1.0f : 0.0f);
        }
    }
}

void SpoolTagPickOverlay::answer_after_pop(std::function<void()> answer) {
    // Taken first: a second tap while the panel slides out answers nothing, and the close
    // is not read as a dismissal.
    handlers_ = {};
    helix::nav::go_back_then("SpoolTagPickOverlay::answer", std::move(answer));
}

void SpoolTagPickOverlay::on_lane_picked(int index) {
    const bool lanes = !slots_.empty();
    const std::size_t n = lanes ? slots_.size() : choices_.slots.size();
    if (index < 0 || static_cast<std::size_t>(index) >= n || !handlers_.on_pick) {
        return;
    }
    const int answer = lanes ? slots_[static_cast<std::size_t>(index)] : index;
    answer_after_pop([pick = handlers_.on_pick, answer] { pick(answer); });
}

void SpoolTagPickOverlay::on_create_clicked() {
    if (!handlers_.on_create) {
        return;
    }
    answer_after_pop([create = handlers_.on_create] { create(); });
}

void SpoolTagPickOverlay::on_dismissed() {
    // Back, or any close that answered nothing.
    auto dismiss = std::move(handlers_.on_dismiss);
    handlers_ = {};
    if (dismiss) {
        dismiss();
    }
}

} // namespace helix::ui
