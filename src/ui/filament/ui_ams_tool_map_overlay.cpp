// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_tool_map_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_modal.h"
#include "ui_swatch.h"
#include "ui_utils.h"

#include "ams_backend.h"
#include "ams_error.h"
#include "ams_lane_state.h"
#include "ams_state.h"
#include "core/data_root_resolver.h"
#include "core/error_reporting.h"
#include "core/observer_factory.h"
#include "display_numbering.h"
#include "external_spool_slot.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl.h"
#include "theme_manager.h"
#include "ui/ams_drawing_utils.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <map>

namespace helix::ui {

namespace {

using helix::printer::EndlessSpoolEditability;
using helix::printer::ToolMapDraft;
using helix::printer::ToolMapState;

/// A fixed column count keeps a cell the same size on a 4-gate unit as on a 16.
constexpr int kColumns = 8;

/// The slot named @p index among @p slots, or nullptr.
const helix::AvailableSlot* find_slot(const std::vector<helix::AvailableSlot>& slots, int index) {
    const auto it =
        std::find_if(slots.begin(), slots.end(),
                     [index](const helix::AvailableSlot& s) { return s.slot_index == index; });
    return it == slots.end() ? nullptr : &*it;
}

/// The gates a cell can show, without the external spool.
std::vector<helix::AvailableSlot> gate_slots() {
    auto slots = AmsState::instance().collect_available_slots();
    slots.erase(std::remove_if(slots.begin(), slots.end(),
                               [](const helix::AvailableSlot& s) {
                                   return s.slot_index == helix::ui::kExternalSpoolSlot;
                               }),
                slots.end());
    return slots;
}

/// Whether two gate lists paint the grid alike.
bool same_paint(const std::vector<helix::AvailableSlot>& a,
                const std::vector<helix::AvailableSlot>& b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(),
                      [](const helix::AvailableSlot& x, const helix::AvailableSlot& y) {
                          return x.slot_index == y.slot_index && x.color_rgb == y.color_rgb &&
                                 x.material == y.material && x.is_empty == y.is_empty &&
                                 x.multi_color_hexes == y.multi_color_hexes &&
                                 x.finish == y.finish && x.translucent == y.translucent;
                      });
}

int active_tool() {
    AmsBackend* backend = AmsState::instance().get_backend();
    return backend ? backend->get_system_info().current_tool : -1;
}

int cell_index(lv_event_t* e) {
    auto* cell = lv_event_get_current_target_obj(e);
    return cell ? static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(cell))) : -1;
}

} // namespace

AmsToolMapOverlay::~AmsToolMapOverlay() = default;

bool AmsToolMapOverlay::can_edit(const helix::AmsBackend& backend) {
    return backend.tool_map_tools_editable() || backend.get_endless_spool_capabilities().editable();
}

void AmsToolMapOverlay::init_subjects() {
    init_subjects_guarded([this]() {
        UI_MANAGED_SUBJECT_INT(mode_subject_, 0, "tool_map_mode", subjects_);
        UI_MANAGED_SUBJECT_INT(dirty_subject_, 0, "tool_map_dirty", subjects_);
        UI_MANAGED_SUBJECT_INT(can_undo_subject_, 0, "tool_map_can_undo", subjects_);
        UI_MANAGED_SUBJECT_INT(can_reset_subject_, 0, "tool_map_can_reset", subjects_);
        UI_MANAGED_SUBJECT_INT(tools_editable_subject_, 0, "tool_map_tools_editable", subjects_);
        UI_MANAGED_SUBJECT_INT(runout_shown_subject_, 0, "tool_map_runout_shown", subjects_);
        UI_MANAGED_SUBJECT_STRING(note_subject_, note_buf_, "", "tool_map_note", subjects_);
    });
}

void AmsToolMapOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_tool_map_cell_clicked",
         [](lv_event_t* e) {
             get_ams_tool_map_overlay().on_cell_clicked(cell_index(e),
                                                        lv_event_get_current_target_obj(e));
         }},
        {"on_tool_map_mode_clicked",
         [](lv_event_t* e) {
             const char* data = static_cast<const char*>(lv_event_get_user_data(e));
             get_ams_tool_map_overlay().set_page(data && data[0] == '1' ? Page::Runout
                                                                        : Page::Tools);
         }},
        {"on_tool_map_undo", [](lv_event_t*) { get_ams_tool_map_overlay().undo(); }},
        {"on_tool_map_reset", [](lv_event_t*) { get_ams_tool_map_overlay().reset(); }},
        {"on_tool_map_apply", [](lv_event_t*) { get_ams_tool_map_overlay().request_apply(); }},
        {"on_tool_map_back", [](lv_event_t*) { get_ams_tool_map_overlay().request_back(); }},
    });
    // The cell must be a known component before the overlay that hosts it is parsed.
    if (!lv_xml_component_get_scope("ams_tool_map_cell")) {
        lv_xml_register_component_from_file(
            helix::asset_component_uri("ui_xml/components/ams_tool_map_cell.xml").c_str());
    }
    if (!lv_xml_component_get_scope("ams_tool_map_overlay")) {
        lv_xml_register_component_from_file(
            helix::asset_component_uri("ui_xml/ams_tool_map_overlay.xml").c_str());
    }
}

lv_obj_t* AmsToolMapOverlay::grid() const {
    return overlay_root_ ? lv_obj_find_by_name(overlay_root_, "tool_map_grid") : nullptr;
}

void AmsToolMapOverlay::before_show() {
    load_draft();
}

void AmsToolMapOverlay::on_activate() {
    OverlayBase::on_activate();
    auto& ams = AmsState::instance();
    // A spool or tool change repaints the cells; the draft stays. The revision
    // ticks on any AMS update, so the grid rebuilds only when what it shows moved.
    data_observer_ = observe<int>(
        ams.get_ams_data_revision_subject(), this,
        [](AmsToolMapOverlay* self, int) {
            auto slots = gate_slots();
            if (same_paint(slots, self->slots_) && active_tool() == self->shown_active_tool_) {
                return;
            }
            // The open picker is anchored to a cell the rebuild would delete.
            self->picker_.hide();
            self->slots_ = std::move(slots);
            self->rebuild_grid();
        },
        ams.get_subjects_lifetime());
    rebuild_grid();
}

void AmsToolMapOverlay::on_deactivating(DeactivateReason) {
    data_observer_.reset();
    picker_.hide();
}

void AmsToolMapOverlay::load_draft() {
    draft_.reset();
    defaults_.reset();
    slots_ = gate_slots();
    AmsBackend* backend = AmsState::instance().get_backend();
    if (backend) {
        const auto caps = backend->get_endless_spool_capabilities();
        ToolMapDraft::Rules rules;
        rules.remap = backend->tool_remap_shape();
        rules.tools_editable = backend->tool_map_tools_editable();
        rules.endless_spool =
            caps.editable() ? caps.editability : EndlessSpoolEditability::ReadOnly;
        draft_.emplace(backend->tool_map_state(), static_cast<int>(slots_.size()), rules);
        defaults_ = backend->tool_map_defaults();
        page_ = rules.tools_editable ? Page::Tools : Page::Runout;
    }
    lv_subject_set_int(&mode_subject_, static_cast<int>(page_));
    publish_state();
}

void AmsToolMapOverlay::publish_state() {
    const bool have = draft_.has_value();
    const auto& rules = have ? draft_->rules() : ToolMapDraft::Rules{};
    const bool runout_editable = rules.endless_spool != EndlessSpoolEditability::ReadOnly;
    lv_subject_set_int(&dirty_subject_, have && draft_->dirty() ? 1 : 0);
    lv_subject_set_int(&can_undo_subject_, have && draft_->can_undo() ? 1 : 0);
    lv_subject_set_int(&can_reset_subject_, have && defaults_ ? 1 : 0);
    lv_subject_set_int(&tools_editable_subject_, rules.tools_editable ? 1 : 0);
    lv_subject_set_int(&runout_shown_subject_, runout_editable ? 1 : 0);

    std::string note;
    if (page_ == Page::Tools) {
        note = lv_tr("Tap a tool to pick the filament it uses.");
    } else if (rules.endless_spool == EndlessSpoolEditability::Group) {
        note = lv_tr("Spools with the same letter take over from each other on runout.");
    } else {
        note = lv_tr("The number on each color is its backup on runout.");
    }
    lv_subject_set_string(&note_subject_, note.c_str());
}

bool AmsToolMapOverlay::runout_changed(int slot) const {
    const auto& now = draft_->current().endless_spool;
    const auto& was = draft_->base().endless_spool;
    const auto n = static_cast<int>(std::min(now.size(), was.size()));
    if (slot < 0 || slot >= n) {
        return false;
    }
    const auto at = [](const std::vector<int>& v, int k) { return v[static_cast<size_t>(k)]; };
    if (draft_->rules().endless_spool != EndlessSpoolEditability::Group) {
        return at(now, slot) != at(was, slot);
    }
    // A group edit changes every gate whose company changed, not only the one
    // whose id moved.
    for (int k = 0; k < n; ++k) {
        if ((at(now, k) == at(now, slot)) != (at(was, k) == at(was, slot))) {
            return true;
        }
    }
    return false;
}

std::string AmsToolMapOverlay::runout_badge(int slot) const {
    const auto& es = draft_->current().endless_spool;
    if (slot < 0 || slot >= static_cast<int>(es.size())) {
        return {};
    }
    if (draft_->rules().endless_spool == EndlessSpoolEditability::PerSlot) {
        return lane_number_text(es[static_cast<size_t>(slot)]);
    }
    // Group: a letter per group of two or more, lettered in gate order.
    std::map<int, int> members;
    for (const int id : es) {
        ++members[id];
    }
    const int id = es[static_cast<size_t>(slot)];
    if (members[id] < 2) {
        return {};
    }
    int letter = 0;
    for (const auto& [group, count] : members) {
        if (group == id) {
            break;
        }
        letter += count >= 2 ? 1 : 0;
    }
    return std::string(1, static_cast<char>('A' + letter % 26));
}

void AmsToolMapOverlay::rebuild_grid() {
    lv_obj_t* grid = this->grid();
    if (!grid || !draft_) {
        return;
    }
    safe_clean_children(grid);
    const ToolMapState& state = draft_->current();
    const ToolMapState& base = draft_->base();
    shown_active_tool_ = active_tool();

    const bool tools = page_ == Page::Tools;
    const int count =
        tools ? static_cast<int>(state.tool_to_slot.size()) : static_cast<int>(slots_.size());
    for (int i = 0; i < count; ++i) {
        const int slot = tools ? state.tool_to_slot[static_cast<size_t>(i)] : slots_[i].slot_index;
        const helix::AvailableSlot* fed = find_slot(slots_, slot);
        bool changed = false;
        if (tools) {
            const auto& reference = defaults_ ? defaults_->tool_to_slot : base.tool_to_slot;
            changed =
                i < static_cast<int>(reference.size()) && reference[static_cast<size_t>(i)] != slot;
        } else {
            changed = runout_changed(slot);
        }
        const std::string title = tools ? tool_label(i) : active_lane_label(slot);
        const std::string badge = tools ? lane_number_text(slot) : runout_badge(slot);
        const helix::ui::LaneState lane =
            fed ? helix::ui::lane_state_of(fed->is_empty, fed->ghost) : helix::ui::LaneState::Empty;
        const bool empty = lane == helix::ui::LaneState::Empty;
        const bool ghost = lane == helix::ui::LaneState::Ghosted;
        const std::string caption = empty ? std::string(lv_tr("Empty")) : fed->material;
        const char* attrs[] = {
            "title",   title.c_str(),
            "badge",   badge.c_str(),
            "caption", caption.c_str(),
            "changed", changed ? "1" : "0",
            "active",  tools && i == shown_active_tool_ ? "1" : "0",
            "warn",    tools && lane != helix::ui::LaneState::Present ? "1" : "0",
            nullptr};
        auto* cell = static_cast<lv_obj_t*>(lv_xml_create(grid, "ams_tool_map_cell", attrs));
        if (!cell) {
            continue;
        }
        // DECLARATIVE_OK: per-item payload on a generated cell, read by on_tool_map_cell_clicked.
        lv_obj_set_user_data(cell, reinterpret_cast<void*>(static_cast<intptr_t>(i)));
        lv_obj_t* swatch = lv_obj_find_by_name(cell, "cell_swatch");
        lv_obj_t* badge_label = lv_obj_find_by_name(cell, "cell_badge");
        lv_obj_t* caption_label = lv_obj_find_by_name(cell, "cell_caption");
        if (swatch) {
            // DECLARATIVE_OK: the ghost and empty looks are the cell's user_1 / user_2 styles.
            lv_obj_set_state(swatch, LV_STATE_USER_1, ghost);
            lv_obj_set_state(swatch, LV_STATE_USER_2, empty);
        }
        if (caption_label) {
            // DECLARATIVE_OK: the ghost look is the caption's user_1 style.
            lv_obj_set_state(caption_label, LV_STATE_USER_1, ghost);
        }
        if (swatch && fed && !empty) {
            apply_swatch_color(swatch, fed->color_rgb, fed->multi_color_hexes,
                               swatch_finish(fed->finish), fed->translucent);
            if (badge_label) {
                // A ghost's swatch is drawn at kGhostOpa over the cell, so its badge
                // contrasts with that blend, not the full filament color.
                const lv_color_t fill = lv_color_hex(fed->color_rgb);
                const lv_color_t under =
                    ghost ? lv_color_mix(fill, theme_manager_get_color("elevated_bg"),
                                         ams_draw::kGhostOpa)
                          : fill;
                // DECLARATIVE_OK: contrast against this cell's own filament color.
                lv_obj_set_style_text_color(badge_label,
                                            theme_manager_get_contrast_adjusted_text(
                                                theme_manager_get_color("text"), under),
                                            0);
            }
        } else if (swatch) {
            clear_swatch_color(swatch);
        }
    }
    size_cells(grid, count);
}

void AmsToolMapOverlay::size_cells(lv_obj_t* grid, int count) {
    if (count <= 0) {
        return;
    }
    lv_obj_update_layout(overlay_root_);
    const int32_t gap = lv_obj_get_style_pad_column(grid, LV_PART_MAIN);
    const int32_t width = lv_obj_get_content_width(grid);
    const int32_t height = lv_obj_get_content_height(grid);
    const int rows = (count + kColumns - 1) / kColumns;
    const auto min_side = static_cast<int32_t>(theme_manager_get_spacing("touch_target_min"));
    const int32_t cell_w = std::max(min_side, (width - gap * (kColumns - 1)) / kColumns);
    // Cells no taller than a little over square, so a short grid keeps its shape.
    const int32_t fit_h = (height - gap * (rows - 1)) / rows;
    const int32_t cell_h = std::max(min_side, std::min(fit_h, cell_w * 5 / 4));
    const uint32_t children = lv_obj_get_child_count(grid);
    for (uint32_t c = 0; c < children; ++c) {
        // DECLARATIVE_OK: measured layout; the cell size depends on the grid's measured area.
        lv_obj_set_size(lv_obj_get_child(grid, static_cast<int32_t>(c)), cell_w, cell_h);
    }
}

void AmsToolMapOverlay::on_cell_clicked(int index, lv_obj_t* cell) {
    if (!draft_ || index < 0) {
        return;
    }
    if (page_ == Page::Tools) {
        open_tool_picker(index, cell);
    } else if (index < static_cast<int>(slots_.size())) {
        open_runout_picker(slots_[static_cast<size_t>(index)].slot_index, cell);
    }
}

void AmsToolMapOverlay::open_tool_picker(int tool, lv_obj_t* cell) {
    if (!draft_->rules().tools_editable) {
        return;
    }
    FilamentSlotPicker::Options options;
    // The cell draws its own rings; the picker's trigger border would paint over them.
    options.highlight_trigger = false;
    options.title = fmt::format(fmt::runtime(lv_tr("{} feeds")), tool_label(tool));
    FilamentSlotPicker::Selection current;
    current.slot_index = draft_->current().tool_to_slot[static_cast<size_t>(tool)];
    current.backend_index = 0;
    picker_.show(
        lv_screen_active(), cell, slots_, current,
        [tool](const FilamentSlotPicker::Selection& sel) {
            auto& self = get_ams_tool_map_overlay();
            if (self.draft_ && !sel.is_auto && !sel.is_extra &&
                self.draft_->assign_tool(tool, sel.slot_index)) {
                self.publish_state();
                self.rebuild_grid();
            }
        },
        options);
}

void AmsToolMapOverlay::open_runout_picker(int slot, lv_obj_t* cell) {
    const auto& rules = draft_->rules();
    if (rules.endless_spool == EndlessSpoolEditability::ReadOnly) {
        return;
    }
    const bool groups = rules.endless_spool == EndlessSpoolEditability::Group;
    std::vector<helix::AvailableSlot> others;
    FilamentSlotPicker::Options options;
    // The cell draws its own rings; the picker's trigger border would paint over them.
    options.highlight_trigger = false;
    options.title =
        fmt::format(fmt::runtime(groups ? lv_tr("{} runs out into") : lv_tr("{} backup")),
                    active_lane_label(slot));
    options.extra_choices = {{groups ? lv_tr("On its own") : lv_tr("No backup")}};
    for (const auto& s : slots_) {
        if (s.slot_index != slot) {
            others.push_back(s);
        }
    }
    FilamentSlotPicker::Selection current;
    const auto& es = draft_->current().endless_spool;
    if (!groups && slot < static_cast<int>(es.size())) {
        current.slot_index = es[static_cast<size_t>(slot)];
    }
    picker_.show(
        lv_screen_active(), cell, others, current,
        [slot](const FilamentSlotPicker::Selection& sel) {
            auto& self = get_ams_tool_map_overlay();
            const int partner = sel.is_extra ? -1 : sel.slot_index;
            if (self.draft_ && !sel.is_auto && self.draft_->set_runout_partner(slot, partner)) {
                self.publish_state();
                self.rebuild_grid();
            }
        },
        options);
}

void AmsToolMapOverlay::set_page(Page page) {
    if (page == page_) {
        return;
    }
    page_ = page;
    lv_subject_set_int(&mode_subject_, static_cast<int>(page_));
    publish_state();
    rebuild_grid();
}

void AmsToolMapOverlay::undo() {
    if (draft_ && draft_->undo()) {
        publish_state();
        rebuild_grid();
    }
}

void AmsToolMapOverlay::reset() {
    if (draft_ && defaults_ && draft_->stage(*defaults_)) {
        publish_state();
        rebuild_grid();
    }
}

void AmsToolMapOverlay::request_apply() {
    if (!draft_ || !draft_->dirty()) {
        return;
    }
    AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend) {
        return;
    }
    if (backend->tool_map_state() == draft_->base()) {
        apply();
        return;
    }
    // Someone else moved the map while this draft was open.
    ConfirmOptions opts;
    opts.cancel_text = lv_tr("Reload");
    opts.on_cancel = [] {
        auto& self = get_ams_tool_map_overlay();
        self.load_draft();
        self.rebuild_grid();
    };
    opts.owner_token = lifetime_.token();
    modal_confirm(
        lv_tr("The printer's map changed"),
        lv_tr("The tool map on the printer changed since you opened this. Apply "
              "replaces it with yours. Reload starts over from the printer's map."),
        ModalSeverity::Warning, lv_tr("Apply"), [] { get_ams_tool_map_overlay().apply(); }, opts);
}

void AmsToolMapOverlay::apply() {
    AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend || !draft_) {
        return;
    }
    const AmsError result = backend->apply_tool_map(draft_->current());
    if (!result.success()) {
        notify_ams_error(result, lv_tr("Tool map not applied"));
        return;
    }
    NOTIFY_INFO("{}", lv_tr("Tool map applied"));
    draft_.reset();
    close();
}

void AmsToolMapOverlay::request_back() {
    if (!draft_ || !draft_->dirty()) {
        close();
        return;
    }
    ConfirmOptions opts;
    opts.on_dismiss = [] { /* stay open */ };
    opts.owner_token = lifetime_.token();
    modal_confirm(
        lv_tr("Discard changes?"), lv_tr("Your tool map changes have not been applied."),
        ModalSeverity::Info, lv_tr("Discard"),
        [] {
            auto& self = get_ams_tool_map_overlay();
            self.draft_.reset();
            self.close();
        },
        opts);
}

} // namespace helix::ui
