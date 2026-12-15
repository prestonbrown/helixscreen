// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_dryer_spool_menu.h"

#include "ui_ams_edit_overlay.h"
#include "ui_callback_helpers.h"
#include "ui_event_safety.h"
#include "ui_row_text.h"
#include "ui_spool_canvas.h"
#include "ui_widget_ref.h"

#include "ams_backend.h"
#include "ams_lane_state.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/error_reporting.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "filament_display_name.h"
#include "subject_managed_panel.h"
#include "theme_manager.h"
#include "widget_subjects.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <cstdlib>
#include <utility>

namespace helix::ui {

namespace {

helix::Subject s_title_subject{};
char s_title_buf[96] = {};
helix::Subject s_own_subject{};
helix::Subject s_assigned_subject{};
helix::Subject s_can_link_subject{};
helix::Subject s_link_text_subject{};
char s_link_text_buf[64] = {};
helix::WidgetSubjects s_subjects{"DryerSpoolMenuSubjects"};
bool s_callbacks_registered = false;

void set_string(lv_subject_t* subject, char* buf, size_t size, const std::string& text) {
    snprintf(buf, size, "%s", text.c_str());
    lv_subject_set_string(subject, buf);
}

void pick_action_cb(DryerSpoolMenu::PlaceAction action) {
    if (auto* self = ContextMenu::active_as<DryerSpoolMenu>()) {
        self->pick_action(action);
    }
}

/// Paint @p row's spool: the filament @p spool holds, or a bare reel.
void paint_row_spool(lv_obj_t* row, const std::optional<SlotInfo>& spool) {
    lv_obj_t* canvas = lv_obj_find_by_name(row, "row_spool");
    if (!canvas) {
        return;
    }
    if (spool && classify_lane(*spool) != LaneState::Empty) {
        spool_canvas_set_filament(canvas, *spool);
        ui_spool_canvas_set_fill_level(canvas, spool->display_fill_level().value_or(1.0f));
    } else {
        ui_spool_canvas_set_fill_level(canvas, 0.0f);
    }
}

} // namespace

// ============================================================================
// DryerSpoolMenu
// ============================================================================

void DryerSpoolMenu::init() {
    s_subjects.ensure_init([] {
        UI_MANAGED_SUBJECT_STRING(s_title_subject, s_title_buf, "", "dryer_spool_menu_title",
                                  s_subjects);
        UI_MANAGED_SUBJECT_INT(s_own_subject, 0, "dryer_spool_place_own", s_subjects);
        UI_MANAGED_SUBJECT_INT(s_assigned_subject, 0, "dryer_spool_place_assigned", s_subjects);
        UI_MANAGED_SUBJECT_INT(s_can_link_subject, 0, "dryer_spool_can_link", s_subjects);
        UI_MANAGED_SUBJECT_STRING(s_link_text_subject, s_link_text_buf, "", "dryer_spool_link_text",
                                  s_subjects);
    });
    if (s_callbacks_registered) {
        return;
    }
    s_callbacks_registered = true;
    register_xml_callbacks({
        {"dryer_spool_row_cb",
         [](lv_event_t* e) {
             LVGL_SAFE_EVENT_CB_BEGIN("[DryerSpoolMenu] row");
             auto* self = ContextMenu::active_as<DryerSpoolMenu>();
             const char* ud = static_cast<const char*>(lv_event_get_user_data(e));
             if (self && ud) {
                 self->pick_row(std::atoi(ud));
             }
             LVGL_SAFE_EVENT_CB_END();
         }},
        {"dryer_spool_choose_cb", [](lv_event_t*) { pick_action_cb(PlaceAction::Choose); }},
        {"dryer_spool_edit_cb", [](lv_event_t*) { pick_action_cb(PlaceAction::Edit); }},
        {"dryer_spool_link_cb", [](lv_event_t*) { pick_action_cb(PlaceAction::Link); }},
        {"dryer_spool_clear_cb", [](lv_event_t*) { pick_action_cb(PlaceAction::Clear); }},
    });
}

const char* DryerSpoolMenu::xml_component_name() const {
    return kind_ == Kind::List ? "dryer_spool_list_menu" : "dryer_spool_place_menu";
}

bool DryerSpoolMenu::raise(lv_obj_t* parent, lv_obj_t* anchor) {
    init();
    set_string(&s_title_subject, s_title_buf, sizeof(s_title_buf), title_);
    return show_around_widget(parent, -1, anchor);
}

bool DryerSpoolMenu::show_list(lv_obj_t* parent, lv_obj_t* anchor, std::string title,
                               std::vector<DryerSpoolRow> rows,
                               std::function<void(int row)> on_pick) {
    kind_ = Kind::List;
    title_ = std::move(title);
    rows_ = std::move(rows);
    on_pick_ = std::move(on_pick);
    on_action_ = nullptr;
    return raise(parent, anchor);
}

bool DryerSpoolMenu::show_place(lv_obj_t* parent, lv_obj_t* anchor, std::string title,
                                const PlaceOffer& offer,
                                std::function<void(PlaceAction)> on_action) {
    kind_ = Kind::Place;
    title_ = std::move(title);
    rows_.clear();
    on_pick_ = nullptr;
    on_action_ = std::move(on_action);
    init();
    lv_subject_set_int(&s_own_subject, offer.own_spool ? 1 : 0);
    lv_subject_set_int(&s_assigned_subject, offer.assigned ? 1 : 0);
    lv_subject_set_int(&s_can_link_subject, offer.can_link ? 1 : 0);
    set_string(&s_link_text_subject, s_link_text_buf, sizeof(s_link_text_buf), offer.link_text);
    return raise(parent, anchor);
}

void DryerSpoolMenu::on_created(lv_obj_t* backdrop) {
    if (kind_ != Kind::List) {
        return;
    }
    lv_obj_t* list = lv_obj_find_by_name(backdrop, "dryer_spool_rows");
    if (!list) {
        return;
    }
    lv_obj_set_style_max_height(list, lv_obj_get_height(backdrop) * 2 / 3, LV_PART_MAIN);
    for (size_t i = 0; i < rows_.size(); ++i) {
        const std::string index = std::to_string(i);
        const char* attrs[] = {"index", index.c_str(), nullptr};
        auto* row = static_cast<lv_obj_t*>(lv_xml_create(list, "dryer_spool_row", attrs));
        if (!row) {
            continue;
        }
        set_row_label_text(row, "row_name", rows_[i].name.c_str());
        set_row_label_text(row, "row_detail", rows_[i].detail.c_str());
        paint_row_spool(row, rows_[i].spool);
    }
}

void DryerSpoolMenu::pick_row(int row) {
    auto pick = on_pick_;
    hide();
    if (pick && row >= 0 && row < static_cast<int>(rows_.size())) {
        queue_update("DryerSpoolMenu::pick_row", [pick, row]() { pick(row); });
    }
}

void DryerSpoolMenu::pick_action(PlaceAction action) {
    auto act = on_action_;
    hide();
    if (act) {
        queue_update("DryerSpoolMenu::pick_action", [act, action]() { act(action); });
    }
}

// ============================================================================
// DryerSpoolPlaces
// ============================================================================

std::string dryer_place_name(int index_in_zone, int places_in_zone) {
    if (places_in_zone == 2) {
        return index_in_zone == 0 ? lv_tr("Left") : lv_tr("Right");
    }
    return fmt::format(fmt::runtime(lv_tr("Spool {}")), index_in_zone + 1);
}

int dryer_spool_at(lv_obj_t* art, lv_point_t point, int first, int count, int32_t min_target) {
    lv_area_t coords;
    lv_obj_get_coords(art, &coords);
    const lv_point_t local{point.x - coords.x1, point.y - coords.y1};
    for (int place = first; place < first + count; ++place) {
        lv_area_t spool;
        lv_point_t outlet;
        if (!unit_art_lane_place(art, place, spool, outlet)) {
            continue;
        }
        // Each spool is drawn over the one before it, so only the strip left of the next
        // spool shows.
        lv_area_t next;
        if (unit_art_lane_place(art, place + 1, next, outlet) && next.x1 <= spool.x2) {
            spool.x2 = next.x1 - 1;
        }
        if (lv_area_get_width(&spool) >= min_target && local.x >= spool.x1 && local.x <= spool.x2 &&
            local.y >= spool.y1 && local.y <= spool.y2) {
            return place;
        }
    }
    return -1;
}

std::optional<SlotInfo> read_filament_lane(int lane) {
    const AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend || lane < 0 || lane >= backend->get_system_info().total_slots) {
        return std::nullopt;
    }
    return backend->get_slot_info(lane);
}

void DryerSpoolPlaces::open(const std::string& dryer_id, int bays,
                            std::function<void()> on_changed) {
    on_changed_ = std::move(on_changed);
    if (dryer_id == dryer_id_ && bays == bays_) {
        return; // read, or its read is out
    }
    dryer_id_ = dryer_id;
    bays_ = bays;
    loaded_ = false;
    positions_.assign(static_cast<size_t>(std::max(bays, 0)), {});
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api || dryer_id.empty() || bays <= 0) {
        return;
    }
    auto tok = lifetime_.token();
    standalone_dryer::load_positions(
        *api, dryer_id, bays, [this, tok, dryer_id](standalone_dryer::SpoolPositions read) {
            tok.defer("DryerSpoolPlaces::loaded", [this, dryer_id, read = std::move(read)]() {
                if (dryer_id != dryer_id_) {
                    return; // the page moved to another dryer while the read was out
                }
                positions_ = read;
                loaded_ = true;
                spdlog::debug("[DryerSpools] {}: read {} places", dryer_id_, positions_.size());
                if (on_changed_) {
                    on_changed_();
                }
            });
        });
}

void DryerSpoolPlaces::close() {
    on_changed_ = nullptr;
    menu_.hide();
}

std::vector<UnitArtLane> DryerSpoolPlaces::drawn_lanes() const {
    return dryer_drawn_lanes(positions_, bays_, read_filament_lane);
}

void DryerSpoolPlaces::handle_tap(lv_obj_t* art, lv_point_t point, int zone_index, int zone_count,
                                  const std::string& zone_label) {
    const standalone_dryer::ZonePlaces zone =
        standalone_dryer::zone_places(zone_index, zone_count, bays_);
    if (!art || zone.count == 0 || !loaded_) {
        return;
    }
    const int hit =
        dryer_spool_at(art, point, zone.first, zone.count,
                       static_cast<int32_t>(theme_manager_get_spacing("touch_target_min")));
    if (hit >= 0) {
        open_place(art, hit, zone_label + " · " + dryer_place_name(hit - zone.first, zone.count));
        return;
    }
    std::vector<DryerSpoolRow> rows;
    for (int i = 0; i < zone.count; ++i) {
        const auto& p = positions_[static_cast<size_t>(zone.first + i)];
        rows.push_back({dryer_place_name(i, zone.count), place_detail(p),
                        standalone_dryer::position_spool(p, read_filament_lane)});
    }
    // The pick runs queued, after the menu closes: the drawing may be gone by then.
    menu_.show_list(
        lv_screen_active(), art, zone_label, std::move(rows),
        [this, tok = lifetime_.token(), weak_art = WeakWidget(art), zone, zone_label](int row) {
            lv_obj_t* anchor = weak_art.get();
            if (tok.expired() || !anchor) {
                return;
            }
            open_place(anchor, zone.first + row,
                       zone_label + " · " + dryer_place_name(row, zone.count));
        });
}

std::string DryerSpoolPlaces::place_detail(const standalone_dryer::SpoolPosition& p) const {
    using Kind = standalone_dryer::SpoolPosition::Kind;
    if (p.kind == Kind::Unassigned) {
        return lv_tr("Not set");
    }
    const auto spool = standalone_dryer::position_spool(p, read_filament_lane);
    const std::string filament =
        spool ? compose_filament_label(spool->brand, spool->spool_name, spool->material, " ")
              : std::string();
    if (p.kind == Kind::Lane) {
        const AmsBackend* backend = AmsState::instance().get_backend();
        const std::string lane =
            backend ? backend_lane_label(*backend, p.lane) : lane_label(active_lane_noun(), p.lane);
        return filament.empty() ? lane : lane + " · " + filament;
    }
    return filament;
}

void DryerSpoolPlaces::open_place(lv_obj_t* anchor, int place, const std::string& place_label) {
    if (place < 0 || place >= static_cast<int>(positions_.size())) {
        return;
    }
    using Kind = standalone_dryer::SpoolPosition::Kind;
    const auto& p = positions_[static_cast<size_t>(place)];
    const AmsBackend* backend = AmsState::instance().get_backend();
    DryerSpoolMenu::PlaceOffer offer;
    offer.own_spool = p.kind == Kind::Spool;
    offer.assigned = p.kind != Kind::Unassigned;
    offer.can_link = backend && backend->get_system_info().total_slots > 0;
    if (offer.can_link) {
        offer.link_text =
            fmt::format(fmt::runtime(lv_tr("Link to a {}")), noun_text(backend->lane_noun()));
    }
    menu_.show_place(lv_screen_active(), anchor, place_label, offer,
                     [this, tok = lifetime_.token(), weak_anchor = WeakWidget(anchor), place,
                      place_label](DryerSpoolMenu::PlaceAction action) {
                         if (tok.expired()) {
                             return;
                         }
                         switch (action) {
                         case DryerSpoolMenu::PlaceAction::Choose:
                             open_editor(place, place_label, true);
                             break;
                         case DryerSpoolMenu::PlaceAction::Edit:
                             open_editor(place, place_label, false);
                             break;
                         case DryerSpoolMenu::PlaceAction::Link:
                             if (lv_obj_t* anchor = weak_anchor.get()) {
                                 open_link_list(anchor, place, place_label);
                             }
                             break;
                         case DryerSpoolMenu::PlaceAction::Clear:
                             set_place(place, {});
                             break;
                         }
                     });
}

void DryerSpoolPlaces::open_link_list(lv_obj_t* anchor, int place, const std::string& place_label) {
    const AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend) {
        return;
    }
    const AmsSystemInfo info = backend->get_system_info();
    std::vector<DryerSpoolRow> rows;
    std::vector<int> lanes;
    for (int lane = 0; lane < info.total_slots; ++lane) {
        const SlotInfo slot = backend->get_slot_info(lane);
        const bool empty = classify_lane(slot) == LaneState::Empty;
        rows.push_back(
            {backend_lane_label(*backend, lane),
             empty ? std::string(lv_tr("Empty"))
                   : compose_filament_label(slot.brand, slot.spool_name, slot.material, " "),
             slot});
        lanes.push_back(lane);
    }
    menu_.show_list(lv_screen_active(), anchor, place_label, std::move(rows),
                    [this, tok = lifetime_.token(), place, lanes](int row) {
                        if (tok.expired()) {
                            return;
                        }
                        standalone_dryer::SpoolPosition p;
                        p.kind = standalone_dryer::SpoolPosition::Kind::Lane;
                        p.lane = lanes[static_cast<size_t>(row)];
                        set_place(place, p);
                    });
}

void DryerSpoolPlaces::open_editor(int place, const std::string& place_label, bool open_on_picker) {
    get_ams_edit_overlay().show_for_target(lv_screen_active(), editor_target(place, place_label),
                                           get_moonraker_api(), open_on_picker);
}

AmsEditOverlay::SpoolTarget DryerSpoolPlaces::editor_target(int place,
                                                            const std::string& place_label) {
    AmsEditOverlay::SpoolTarget target;
    target.label = place_label;
    auto tok = lifetime_.token();
    const std::string dryer = dryer_id_;
    target.read = [this, tok, place, dryer]() {
        if (tok.expired() || dryer != dryer_id_ || place >= static_cast<int>(positions_.size())) {
            return SlotInfo{};
        }
        return standalone_dryer::position_spool(positions_[static_cast<size_t>(place)],
                                                read_filament_lane)
            .value_or(SlotInfo{});
    };
    // What the last commit replaced, whole: Undo restores a lane link as a link.
    auto replaced = std::make_shared<std::optional<standalone_dryer::SpoolPosition>>();
    target.commit = [this, tok, place, dryer, replaced](const SlotInfo& spool) {
        if (tok.expired() || dryer != dryer_id_ || place >= static_cast<int>(positions_.size())) {
            return;
        }
        *replaced = positions_[static_cast<size_t>(place)];
        standalone_dryer::SpoolPosition p;
        if (spool.spoolman_id > 0 || !spool.material.empty()) {
            p.kind = standalone_dryer::SpoolPosition::Kind::Spool;
            p.spool = spool;
        }
        set_place(place, p);
    };
    target.undo = [this, tok, place, dryer, replaced]() {
        if (tok.expired() || dryer != dryer_id_ || !replaced->has_value()) {
            return;
        }
        set_place(place, **replaced);
        replaced->reset();
    };
    return target;
}

void DryerSpoolPlaces::set_place(int place, standalone_dryer::SpoolPosition position) {
    if (place < 0 || place >= static_cast<int>(positions_.size())) {
        return;
    }
    positions_[static_cast<size_t>(place)] = std::move(position);
    if (on_changed_) {
        on_changed_();
    }
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        return;
    }
    standalone_dryer::save_positions(*api, dryer_id_, positions_, [](bool ok) {
        if (!ok) {
            queue_update("DryerSpoolPlaces::save_failed",
                         []() { NOTIFY_WARNING(lv_tr("The dryer's spools could not be saved")); });
        }
    });
}

} // namespace helix::ui
