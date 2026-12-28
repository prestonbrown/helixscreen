// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_detail_env_pill.h"

#include "ui_ams_detail.h"
#include "ui_ams_detail_labels.h"
#include "ui_ams_detail_tray.h"
#include "ui_ams_slot.h"
#include "ui_bypass_spool_widget.h"
#include "ui_filament_path_canvas.h"
#include "ui_unit_art.h"

#include "core/update_queue.h"
#include "theme_manager.h"

#include <cmath>
#include <memory>
#include <vector>

using helix::ui::ams_tray::s_tray;
namespace tray = helix::ui::tray;

namespace helix::ui::ams_detail_layout {

int32_t env_pill_lift(const lv_area_t& pill, const lv_area_t& keep_out, int32_t gap, int32_t top) {
    const bool beside = pill.x2 + gap < keep_out.x1 || keep_out.x2 + gap < pill.x1;
    // Only what stands below the pill pushes it up: one above it, even within the gap, is left
    // for its own layout.
    const bool above = keep_out.y1 + keep_out.y2 < pill.y1 + pill.y2;
    if (beside || above)
        return 0;
    const int32_t lift = std::max<int32_t>(0, pill.y2 - (keep_out.y1 - gap));
    return std::min(lift, std::max<int32_t>(0, pill.y1 - top));
}

namespace {
/// The topmost row the drawn unit covers in columns @p x1 to @p x2 (absolute), INT32_MAX where
/// it covers none: read from its flattened image, else the box it is drawn in.
class UnitTops {
  public:
    explicit UnitTops(lv_obj_t* art) {
        lv_obj_get_coords(art, &art_);
        lv_area_t drawn;
        if (!helix::ui::unit_art_drawn_area(art, drawn))
            drawn = {0, 0, -1, -1};
        box_ = {art_.x1 + drawn.x1, art_.y1 + drawn.y1, art_.x1 + drawn.x2, art_.y1 + drawn.y2};
        image_ = helix::ui::unit_art_column_tops(art, tops_);
    }

    int32_t top_in(int32_t x1, int32_t x2) const {
        if (!image_)
            return x1 <= box_.x2 && x2 >= box_.x1 ? box_.y1 : INT32_MAX;
        int32_t top = INT32_MAX;
        const int32_t from = std::max(x1, art_.x1);
        const int32_t to = std::min<int32_t>(x2, art_.x1 + (int32_t)tops_.size() - 1);
        for (int32_t x = from; x <= to; ++x) {
            const int32_t y = tops_[static_cast<size_t>(x - art_.x1)];
            if (y >= 0)
                top = std::min(top, art_.y1 + y);
        }
        return top;
    }

  private:
    lv_area_t art_{};
    lv_area_t box_{};
    std::vector<int32_t> tops_;
    bool image_ = false;
};

/// The labels over the drawn unit and their leaders, as the pill keeps clear of them: @p keep
/// filled, the count returned (0 with no label shown).
int label_keep_outs(lv_area_t* keep) {
    int kept = 0;
    lv_area_t c;
    lv_obj_get_coords(s_tray.container, &c);
    for (int i = 0; i < s_tray.lane_count; ++i) {
        lv_obj_t* slot = s_tray.slot[i];
        lv_obj_t* label = slot ? ui_ams_slot_get_material_label(slot) : nullptr;
        if (!label || lv_obj_is_hidden(label) || lv_obj_get_parent(label) != s_tray.labels_layer)
            continue;
        lv_area_t la;
        lv_obj_get_coords(label, &la);
        const int32_t half = std::max(shown_text_width(label), s_tray.remaining_w) / 2;
        const int32_t mid = (la.x1 + la.x2) / 2;
        keep[kept++] = {std::max(la.x1, mid - half), la.y1, std::min(la.x2, mid + half), la.y2};
        // Its tool tag stands right of the text, on the layer with it.
        lv_obj_t* tag = ui_ams_slot_get_tool_badge(slot);
        if (tag && !lv_obj_is_hidden(tag) && lv_obj_get_parent(tag) == s_tray.labels_layer) {
            lv_area_t ta;
            lv_obj_get_coords(tag, &ta);
            keep[kept++] = ta;
        }
    }
    if (kept == 0)
        return 0;
    for (int j = 0; j < s_tray.leader_count; ++j) {
        const tray::PointF* leader = s_tray.leader[j];
        const int32_t x = c.x1 + (int32_t)std::lround(leader[0].x);
        keep[kept++] = {x - 1, c.y1 + (int32_t)std::lround(leader[0].y), x + 1,
                        c.y1 + (int32_t)std::lround(leader[2].y)};
    }
    return kept;
}

/// The room the bypass spool keeps on the path the pill shares its column with, where it keeps
/// one.
bool bypass_room(lv_obj_t* pill, lv_area_t& out) {
    lv_obj_t* canvas = s_tray.path_canvas;
    return canvas && view_column(pill) == view_column(canvas) &&
           helix::ui::filament_path_get_bypass_home(canvas, nullptr, nullptr) &&
           helix::ui::bypass_spool_area(lv_obj_get_parent(canvas),
                                        helix::ui::BypassSpoolArea::Reserved, &out);
}

bool s_env_pill_queued = false;
} // namespace

void reserve_env_pill_room(lv_obj_t* pill, bool in_row) {
    lv_obj_t* row = pill ? lv_obj_get_parent(pill) : nullptr;
    if (!row)
        return;
    int32_t room = 0;
    if (in_row && !lv_obj_is_hidden(pill)) {
        lv_obj_update_layout(pill);
        room = lv_obj_get_width(pill) + lv_obj_get_style_margin_left(pill, LV_PART_MAIN);
    }
    // DECLARATIVE_OK: measured layout; the row keeps the floating pill's width beside the unit
    if (lv_obj_get_style_pad_right(row, LV_PART_MAIN) != room)
        lv_obj_set_style_pad_right(row, room, LV_PART_MAIN);
}

void record_env_pill_plan(EnvPillPlan& plan, lv_obj_t* pill) {
    if (lv_obj_t* parent = pill ? lv_obj_get_parent(pill) : nullptr) {
        lv_area_t content;
        lv_obj_get_content_coords(parent, &content);
        plan.frame = {content.x1, content.y1};
    }
    update_env_pill();
}

void update_env_pill() {
    lv_obj_t* pill = s_tray.env_indicator;
    if (!pill)
        return;
    EnvPillPlan plan = s_tray.env_pill;
    reserve_env_pill_room(pill, plan.valid && plan.in_row);
    // A hidden pill is placed too: its binding can show it again with no size change to place
    // it then.
    if (!plan.valid)
        return;
    // DECLARATIVE_OK: measured layout; the pill's place depends on the drawn unit and labels
    lv_obj_set_height(pill, plan.height > 0 ? plan.height : LV_SIZE_CONTENT);
    clear_translate(pill);
    lv_obj_update_layout(pill);
    const int32_t w = lv_obj_get_width(pill);
    const int32_t h = lv_obj_get_height(pill);
    lv_obj_t* parent = lv_obj_get_parent(pill);
    lv_area_t content;
    lv_obj_get_content_coords(parent, &content);
    plan.left += content.x1 - plan.frame.x;
    plan.y += content.y1 - plan.frame.y;
    lv_area_t view;
    if (!shown_area(parent, view))
        lv_obj_get_coords(parent, &view);
    const int32_t gap = theme_manager_get_spacing("space_xs");

    lv_area_t keep[3 * kAmsDetailMaxSlots];
    EnvPillRoom labels{view, gap, keep, 0};
    lv_obj_t* art = s_tray.art_obj;
    const bool over_art = plan.over_unit && s_tray.art && art && s_tray.container;
    if (over_art)
        labels.keep_out_n = label_keep_outs(keep);
    std::unique_ptr<UnitTops> unit;
    if (over_art)
        unit = std::make_unique<UnitTops>(art);
    lv_area_t room;
    const bool clear_bypass = bypass_room(pill, room);
    const lv_area_t spot = env_pill_spot(
        plan, w, h, view, over_art && labels.keep_out_n > 0 ? &labels : nullptr,
        [&](int32_t x1, int32_t x2) { return unit ? unit->top_in(x1, x2) : INT32_MAX; },
        clear_bypass ? &room : nullptr, gap);
    // DECLARATIVE_OK: measured layout; one absolute place, never a nudge from the last one
    lv_obj_set_pos(pill, spot.x1 - content.x1, spot.y1 - content.y1);
}

void env_pill_resized_cb(lv_event_t* /*e*/) {
    if (s_env_pill_queued)
        return;
    s_env_pill_queued = true;
    // The request ends with the queued callback, run or dropped (a queue shut down drops it):
    // the next size change asks again either way.
    const std::shared_ptr<void> pending(nullptr, [](void*) { s_env_pill_queued = false; });
    helix::ui::queue_update("AmsDetail::env_pill", [pending] { update_env_pill(); });
}

} // namespace helix::ui::ams_detail_layout
