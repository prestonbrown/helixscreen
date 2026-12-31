// SPDX-License-Identifier: GPL-3.0-or-later
#include "tool_heads_model.h"

#include "ui_temperature_utils.h"
#include "ui_utils.h"

#include "ams_lane_faults.h"
#include "ams_state.h"
#include "core/observer_factory.h"
#include "core/static_subject_registry.h"
#include "core/temp_unit_subject.h"
#include "core/temperature_units.h"
#include "helix/ui/text_metrics.h"
#include "helix_psram_attr.h"
#include "observe_language.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/content_chrome.h"
#include "src/ui/panel_widgets/tool_switcher_layout.h"
#include "system/subject_registry.h"
#include "target_tool.h"
#include "temperature_rules.h"
#include "theme_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdlib>
#include <optional>

namespace helix::ui {

namespace {

using xml::IndexedSubjectPool;

// Per head, indexed by head: tool_switcher_seg_<i>_color and so on. The rail's
// label and second line are each tool switcher copy's own.
IndexedSubjectPool s_seg_color{"tool_switcher_seg", IndexedSubjectPool::Type::Color, 0, "_color"};
IndexedSubjectPool s_seg_has_color{"tool_switcher_seg", IndexedSubjectPool::Type::Int, 0,
                                   "_has_color"};
// A multi-color spool's colors (CSV) and the names its finish is read from, for the band.
IndexedSubjectPool s_seg_colors{"tool_switcher_seg", IndexedSubjectPool::Type::String, 96,
                                "_colors"};
IndexedSubjectPool s_seg_finish{"tool_switcher_seg", IndexedSubjectPool::Type::String, 160,
                                "_finish"};
// The head's temperature whatever the label form.
IndexedSubjectPool s_seg_temp{"tool_switcher_seg", IndexedSubjectPool::Type::String, 16, "_temp"};
// Its HeatState, and 1 where the head is known to hold no filament.
IndexedSubjectPool s_seg_heat{"tool_switcher_seg", IndexedSubjectPool::Type::Int, 0, "_heat"};
IndexedSubjectPool s_seg_empty{"tool_switcher_seg", IndexedSubjectPool::Type::Int, 0, "_empty"};
// The head strip's second line.
IndexedSubjectPool s_seg_strip_sub{"tool_switcher_seg", IndexedSubjectPool::Type::String, 24,
                                   "_strip_sub"};
// The head's label, second line and look in its picker cell.
IndexedSubjectPool s_seg_pick{"tool_switcher_seg", IndexedSubjectPool::Type::String, 48, "_pick"};
IndexedSubjectPool s_seg_pick_sub{"tool_switcher_seg", IndexedSubjectPool::Type::String, 48,
                                  "_pick_sub"};
IndexedSubjectPool s_seg_pick_state{"tool_switcher_seg", IndexedSubjectPool::Type::Int, 0,
                                    "_pick_state"};
// ToolSwitcherCellState, with the mounted head or the target tool's highlighted.
IndexedSubjectPool s_seg_state{"tool_switcher_seg", IndexedSubjectPool::Type::Int, 0, "_state"};
IndexedSubjectPool s_seg_target_state{"tool_switcher_seg", IndexedSubjectPool::Type::Int, 0,
                                      "_target_state"};
// The head's label in a target row, one pool per row surface so each fits
// its own width: the Filament panel's, the temperature graph's and the cold pull's.
IndexedSubjectPool s_seg_row{"tool_switcher_seg", IndexedSubjectPool::Type::String, 48, "_row"};
IndexedSubjectPool s_seg_row_graph{"tool_switcher_seg", IndexedSubjectPool::Type::String, 48,
                                   "_row_graph"};
IndexedSubjectPool s_seg_row_cold_pull{"tool_switcher_seg", IndexedSubjectPool::Type::String, 48,
                                       "_row_cold_pull"};

struct RowPool {
    const char* key;
    IndexedSubjectPool* pool;
};
const RowPool s_row_pools[] = {{"_row", &s_seg_row},
                               {"_row_graph", &s_seg_row_graph},
                               {"_row_cold_pull", &s_seg_row_cold_pull}};
// The material named on the band, and the text color that reads on its fill.
IndexedSubjectPool s_seg_material{"tool_switcher_seg", IndexedSubjectPool::Type::String, 24,
                                  "_material"};
IndexedSubjectPool s_seg_band_text{"tool_switcher_seg", IndexedSubjectPool::Type::Color, 0,
                                   "_band_text"};

IndexedSubjectPool* const s_pools[] = {
    &s_seg_color, &s_seg_has_color, &s_seg_colors,       &s_seg_finish,    &s_seg_temp,
    &s_seg_pick,  &s_seg_pick_sub,  &s_seg_pick_state,   &s_seg_state,     &s_seg_target_state,
    &s_seg_row,   &s_seg_row_graph, &s_seg_material,     &s_seg_band_text, &s_seg_heat,
    &s_seg_empty, &s_seg_strip_sub, &s_seg_row_cold_pull};

const HeadFilament kNoFilament{};

/// A compact row cell's height.
constexpr int kCompactRowCellPx = 40;

/// Never narrower than this, whatever the badges measure.
constexpr int kRowCellFloorPx = 16;

/// The breakpoint tier (medium) from which the head strip's tabs name the material.
constexpr int kStripTallTier = 3;

/// A head-strip tab is never narrower than this: heads past what fits drag
/// sideways, and a tab stays wide enough to tap.
constexpr int kStripCellFloorPx = 34;

void set_color_if_changed(lv_subject_t* subject, uint32_t rgb) {
    if ((lv_color_to_u32(lv_subject_get_color(subject)) & 0xFFFFFF) != rgb) {
        lv_subject_set_color(subject, lv_color_hex(rgb));
    }
}

int resolve_px_token(const char* name, int fallback) {
    const char* s = lv_xml_get_const(nullptr, name);
    return s ? std::atoi(s) : fallback;
}

/// The backend slot whose filament @p tool draws, or -1. A backend with a tool
/// table wires each tool to a slot. One with several heads and no table (the
/// Snapmaker U1, multiACE) leaves its tools unwired: they are its heads, and it
/// names the slot feeding each. A backend that knows of one head cannot say
/// which slot another head holds.
int filament_slot(const ToolInfo& tool, const AmsBackend& backend) {
    if (tool.backend_slot >= 0) // wired; only the first backend's slots are read here
        return tool.backend_index == 0 ? tool.backend_slot : -1;
    if (backend.owns_tool_mapping_table() || backend.filament_head_count() <= 1)
        return -1;
    return backend.head_source_slot(tool.index, backend.get_system_info()).value_or(-1);
}

/// A head's filament from its own slot. An empty slot keeps reporting the
/// color of whatever was in it, and the default gray is no color at all, so
/// neither counts as known: the band is omitted rather than drawn gray.
/// An empty slot says the head is empty; the gray one says nothing.
HeadFilament read_filament(const ToolInfo& tool) {
    HeadFilament out;
    const AmsBackend* backend = AmsState::instance().get_backend();
    const int slot_index = backend ? filament_slot(tool, *backend) : -1;
    if (slot_index < 0)
        return out;
    const SlotInfo slot = backend->get_slot_info(slot_index);
    if (slot.status == SlotStatus::EMPTY) {
        out.empty = true;
        return out;
    }
    out.has_color = slot.color_rgb != kAmsDefaultSlotColor;
    out.color_rgb = slot.color_rgb;
    out.colors = slot.multi_color_hexes;
    out.finish = filament_finish_name(slot.finish());
    out.material = slot.material;
    return out;
}

/// Whether @p head holds filament. A tool that is its own head carries its own
/// filament; where tools are lanes, the head holds its active or seated lane,
/// or the backend senses filament in the head its tool's lane feeds. nullopt
/// where nothing can tell.
std::optional<bool> head_holds_filament(const PhysicalHead& head, int active_tool,
                                        const ToolInfo& tool) {
    if (!ToolState::instance().tools_are_lanes() || head.holds_tool(active_tool) ||
        head.seated_tool >= 0)
        return true;
    if (tool.backend_index != 0 || tool.backend_slot < 0)
        return std::nullopt;
    const AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend)
        return std::nullopt;
    const auto backend_head = backend->head_for_slot(tool.backend_slot);
    return backend_head ? backend->head_has_filament(*backend_head) : std::nullopt;
}

/// Text that reads on a band filled with @p rgb.
uint32_t band_text_rgb(uint32_t rgb) {
    return lv_color_to_u32(theme_manager_get_readable_on(lv_color_hex(rgb))) & 0xFFFFFF;
}

} // namespace

std::string HeadFilament::label() const {
    return empty ? lv_tr("Empty") : material;
}

ToolHeadsModel& ToolHeadsModel::instance() {
    static ToolHeadsModel s_instance;
    return s_instance;
}

void ToolHeadsModel::init_subjects() {
    if (subjects_initialized_) {
        return;
    }
    UI_MANAGED_SUBJECT_INT(heads_subject_, 0, "tool_switcher_heads", subjects_);
    // A row cell is one touch target tall; its band is the plain strip.
    UI_MANAGED_SUBJECT_INT(row_band_h_subject_,
                           tool_switcher_strip_px(resolve_px_token("touch_target_min", 48)),
                           "tool_row_band_h", subjects_);
    // Always 0: a row cell holds one line and never disables.
    UI_MANAGED_SUBJECT_INT(row_off_subject_, 0, "tool_row_off", subjects_);
    // A row cell's size: flex shares the row's width above the minimum width;
    // the height is one touch target.
    UI_MANAGED_SUBJECT_INT(row_cell_w_subject_, 0, "tool_row_cell_w",
                           subjects_); // SUBJECT_OK: bound as ${size}_w by tool_switcher_segment
    UI_MANAGED_SUBJECT_INT(row_cell_h_subject_, resolve_px_token("touch_target_min", 48),
                           "tool_row_cell_h",
                           subjects_); // SUBJECT_OK: bound as ${size}_h by tool_switcher_segment
    // The compact cell a short portrait column uses, a little under a touch
    // target, as the Filament panel's portrait rows are.
    UI_MANAGED_SUBJECT_INT(row_compact_cell_w_subject_, 0, "tool_row_compact_cell_w",
                           subjects_); // SUBJECT_OK: bound as ${size}_w by tool_switcher_segment
    UI_MANAGED_SUBJECT_INT(row_compact_cell_h_subject_, kCompactRowCellPx,
                           "tool_row_compact_cell_h",
                           subjects_); // SUBJECT_OK: bound as ${size}_h by tool_switcher_segment
    // The head strip's tabs; fit_strip() sizes them.
    UI_MANAGED_SUBJECT_INT(strip_cell_w_subject_, kStripCellFloorPx, "tool_strip_cell_w",
                           subjects_); // SUBJECT_OK: bound as ${size}_w by tool_switcher_segment
    UI_MANAGED_SUBJECT_INT(strip_cell_h_subject_, resolve_px_token("touch_target_min", 48),
                           "tool_strip_cell_h", subjects_);
    UI_MANAGED_SUBJECT_INT(strip_band_h_subject_,
                           tool_switcher_strip_px(resolve_px_token("touch_target_min", 48)),
                           "tool_strip_band_h", subjects_);
    UI_MANAGED_SUBJECT_INT(strip_band_labelled_subject_, 0, "tool_strip_band_labelled", subjects_);
    UI_MANAGED_SUBJECT_INT(strip_two_line_subject_, 0, "tool_strip_two_line", subjects_);
    // Every slot a cell can bind exists before any XML is parsed.
    for (IndexedSubjectPool* pool : s_pools) {
        pool->ensure_size(kPoolSize);
    }
    subjects_initialized_ = true;
    lv_xml_register_event_cb(nullptr, "tool_target_row_resized", on_row_resized);
    StaticSubjectRegistry::instance().register_deinit(
        "ToolHeadsModel", []() { ToolHeadsModel::instance().deinit_subjects(); });
}

void ToolHeadsModel::deinit_subjects() {
    if (!subjects_initialized_) {
        return;
    }
    active_tool_observer_.reset();
    tools_observer_.reset();
    slots_observer_.reset();
    extruders_observer_.reset();
    ams_action_observer_.reset();
    target_observer_.reset();
    numbering_observer_.reset();
    temp_unit_observer_.reset();
    head_temps_.clear();
    filament_.clear();
    printer_state_ = nullptr;
    for (IndexedSubjectPool* pool : s_pools) {
        pool->reclaim();
    }
    subjects_.deinit_all();
    subjects_initialized_ = false;
}

void ToolHeadsModel::attach(PrinterState& printer_state) {
    init_subjects();
    printer_state_ = &printer_state;
    printer_lifetime_ = printer_state.temperature_state().get_subjects_lifetime();
    auto& tools = ToolState::instance();
    auto republish = [](ToolHeadsModel* self, int) { self->publish(); };
    active_tool_observer_ = observe<int>(tools.get_active_tool_subject(), this, republish,
                                         tools.get_subjects_lifetime());
    tools_observer_ = observe<int>(
        tools.get_tools_version_subject(), this,
        [](ToolHeadsModel* self, int) {
            self->rebuild_head_temps();
            self->publish();
        },
        tools.get_subjects_lifetime());
    // A slot's color or material recolors its head; a changer fault marks
    // every head but the mounted one.
    slots_observer_ = observe<int>(AmsState::instance().get_slots_version_subject(), this,
                                   republish, AmsState::instance().get_subjects_lifetime());
    ams_action_observer_ = observe<int>(AmsState::instance().get_ams_action_subject(), this,
                                        republish, AmsState::instance().get_subjects_lifetime());
    // Extruders discovered after the tools hand the heads their temperatures.
    extruders_observer_ = observe<int>(
        printer_state.temperature_state().get_extruder_version_subject(), this,
        [](ToolHeadsModel* self, int) {
            self->rebuild_head_temps();
            self->publish();
        },
        printer_state.temperature_state().get_subjects_lifetime());
    auto& target = TargetTool::instance();
    target.init_subjects();
    target_observer_ = observe<int>(
        target.subject(), this, [](ToolHeadsModel* self, int) { self->publish_states(); },
        target.get_subjects_lifetime());
    // The display numbering re-renders on a language change.
    numbering_observer_ =
        observe_language_change(this, [](ToolHeadsModel* self) { self->publish(); });
    // The head readings carry the display unit.
    temp_unit_observer_ = observe_temp_unit_change(this, [](ToolHeadsModel* self) {
        for (int i = 0; i < self->head_count(); ++i) {
            self->publish_head_temp(i);
        }
    });
    rebuild_head_temps();
    publish();
}

int ToolHeadsModel::head_count() const {
    return static_cast<int>(ToolState::instance().physical_heads().size());
}

HeadIdentity ToolHeadsModel::head_identity(int i) const {
    const auto& ts = ToolState::instance();
    const auto& heads = ts.physical_heads();
    if (i < 0 || i >= static_cast<int>(heads.size()))
        return {};
    return ts.head_identity(heads[static_cast<size_t>(i)]);
}

int ToolHeadsModel::mounted_head() const {
    const auto& ts = ToolState::instance();
    const int active = ts.active_tool_index();
    if (active == -1)
        return -1;
    const int head = head_index_for_tool(ts.physical_heads(), active);
    return head >= 0 ? head : head_count();
}

const HeadFilament& ToolHeadsModel::filament(int i) const {
    return i >= 0 && i < static_cast<int>(filament_.size()) ? filament_[static_cast<size_t>(i)]
                                                            : kNoFilament;
}

std::string ToolHeadsModel::head_temp_text(int i) const {
    if (i < 0 || i >= static_cast<int>(head_temps_.size()) || !head_temps_[i].known ||
        !ToolState::instance().head_reads_heater(i))
        return {};
    char buf[16];
    return temperature::format_temperature(
        helix::temperature_rules::deci_to_degrees(head_temps_[i].deci), buf, sizeof(buf));
}

std::string ToolHeadsModel::head_temp_fit(int i, int room) const {
    std::string temp = head_temp_text(i);
    if (temp.empty() || head_temps_[i].target_deci <= 0 ||
        text_width("888/888°", theme_manager_get_font("font_small")) > room)
        return temp;
    const units::TempUnit unit = units::display_temp_unit();
    const auto whole = [unit](int deci) {
        return units::celsius_to_unit_whole(temperature_rules::deci_to_degrees_f(deci), unit);
    };
    return fmt::format("{}/{}°", whole(head_temps_[i].deci), whole(head_temps_[i].target_deci));
}

bool ToolHeadsModel::changer_fault() {
    // Only a machine whose heads dock can have one out of place; a shared
    // toolhead's filament-system error says nothing about the heads.
    // Without ILaneFaults every error on such a machine is a changer error.
    const AmsBackend* backend = AmsState::instance().get_backend();
    const auto* lane_faults = backend ? backend->as<helix::ILaneFaults>() : nullptr;
    const bool carriage_fault = lane_faults ? lane_faults->fault_concerns_carriage()
                                            : backend && backend->carriage_can_be_empty();
    return carriage_fault && lv_subject_get_int(AmsState::instance().get_ams_action_subject()) ==
                                 static_cast<int>(AmsAction::ERROR);
}

std::pair<std::string, std::string> ToolHeadsModel::picker_lines(int i, ToolLabelForm form) const {
    const HeadIdentity head = head_identity(i);
    const std::string temp = head_temp_text(i);
    std::string code = active_head_label(head, ToolLabelForm::Code);
    std::string name = active_head_name_label(head);
    const bool full = form == ToolLabelForm::Full;
    if (!head.lane_code.empty()) {
        std::string sub =
            temp.empty() ? head.lane_code : fmt::format(lv_tr("{} · {}"), head.lane_code, temp);
        return {full ? std::move(name) : active_head_label(head, ToolLabelForm::Short),
                std::move(sub)};
    }
    if (!full)
        return {active_head_label(head, ToolLabelForm::Short), temp};
    // A generated name in G-code style is its code already: one line says it.
    if (name == code)
        return {std::move(code), temp};
    if (!temp.empty())
        code = fmt::format(lv_tr("{} · {}"), code, temp);
    return {std::move(name), std::move(code)};
}

std::pair<std::string, std::string> ToolHeadsModel::target_lines(int i, bool names) const {
    return {row_label(i, names), head_temp_text(i)};
}

std::string ToolHeadsModel::row_label(int i, bool names) const {
    const HeadIdentity head = head_identity(i);
    if (names)
        return active_head_name_label(head);
    // A head with no G-code name is known by its extruder ("E0"), as on the
    // filament path; a configured name stays the badge.
    return head.name.empty() ? extruder_label(head.index) : active_head_badge_label(head);
}

void ToolHeadsModel::fit_row_labels(const std::string& key, int row_w) {
    for (size_t r = 0; r < std::size(s_row_pools); ++r) {
        if (key == s_row_pools[r].key) {
            row_w_[r] = row_w;
            fit_row_pool(r);
            if (r == 0)
                fit_strip();
            return;
        }
    }
    spdlog::warn("[ToolHeadsModel] No row label pool '{}'", key);
}

void ToolHeadsModel::publish_row_cell_floor(int heads) {
    // The narrowest a cell can be and still show its badge unclipped: the widest badge
    // plus the padding the label carries. Cells share the row's width above it, so a
    // few heads fill the row as before, and only more heads than fit at this width
    // overflow it and scroll.
    const lv_font_t* body = theme_manager_get_font("font_body");
    int widest = 0;
    for (int i = 0; i < heads; ++i) {
        widest = std::max(widest, static_cast<int>(text_width(row_label(i, false).c_str(), body)));
    }
    const int floor_px = std::max(kRowCellFloorPx, widest + 2 * resolve_px_token("space_xs", 4));
    set_int_if_changed(&row_cell_w_subject_, floor_px);
    set_int_if_changed(&row_compact_cell_w_subject_, floor_px);
    strip_floor_ = std::max(floor_px, kStripCellFloorPx);
    set_int_if_changed(&strip_cell_w_subject_, strip_floor_);
}

void ToolHeadsModel::refit_strip_sub(int i) {
    const int room = strip_text_room();
    const std::string sub = head_temp_fit(i, room);
    copy_string_if_changed(s_seg_strip_sub.at(i), sub.c_str());
    // A reading that outgrew its tab takes the second line off every tab.
    if (lv_subject_get_int(&strip_two_line_subject_) != 0 &&
        text_width(sub.c_str(), theme_manager_get_font("font_small")) > room)
        fit_strip();
}

int ToolHeadsModel::strip_text_room() const {
    return row_cell_w(0) - 2 * resolve_px_token("space_xs", 4);
}

void ToolHeadsModel::fit_strip() {
    if (!subjects_initialized_)
        return;
    const lv_font_t* small = theme_manager_get_font("font_small");
    const int body_px = line_px(theme_manager_get_font("font_body"));
    const int small_px = line_px(small);
    const int min_target = resolve_px_token("touch_target_min", 48);
    const int band_pad = resolve_px_token("space_xxs", 2);
    const int room = strip_text_room();
    const int heads = std::min(head_count(), static_cast<int>(filament_.size()));

    // Below the medium breakpoint the cards under the strip have no height to
    // give: a tab is one touch target tall and its band a plain strip.
    lv_subject_t* breakpoint = theme_manager_get_breakpoint_subject();
    const bool tall =
        subject_is_live(breakpoint) && lv_subject_get_int(breakpoint) >= kStripTallTier;
    const int labelled_px = small_px + 2 * band_pad;
    const int cell_h = tall ? std::max(min_target, body_px + small_px + labelled_px) : min_target;
    bool names_fit = true;
    bool subs_fit = true;
    for (int i = 0; i < heads; ++i) {
        const std::string sub = head_temp_fit(i, room);
        copy_string_if_changed(s_seg_strip_sub.at(i), sub.c_str());
        subs_fit = subs_fit && text_width(sub.c_str(), small) <= room;
        names_fit = names_fit &&
                    text_width(filament(i).label().c_str(), small) <= row_cell_w(0) - 2 * band_pad;
    }
    const bool labelled = tall && names_fit;
    const int band_px = labelled ? labelled_px : tall ? small_px : tool_switcher_strip_px(cell_h);
    set_int_if_changed(&strip_cell_h_subject_, cell_h);
    set_int_if_changed(&strip_band_h_subject_, band_px);
    set_int_if_changed(&strip_band_labelled_subject_, labelled ? 1 : 0);
    set_int_if_changed(&strip_two_line_subject_,
                       subs_fit && cell_h - band_px >= body_px + small_px ? 1 : 0);
}

int ToolHeadsModel::row_cell_w(size_t r) const {
    const int heads = head_count();
    if (heads < 1 || row_w_[r] <= 0)
        return 0;
    const int shared = (row_w_[r] - kToolRailGap * (heads - 1)) / heads;
    return r == 0 ? std::max(shared, strip_floor_) : shared;
}

void ToolHeadsModel::fit_row_pool(size_t r) {
    if (!subjects_initialized_)
        return;
    IndexedSubjectPool& pool = *s_row_pools[r].pool;
    const int cell_w = row_cell_w(r);
    const int heads = std::min(head_count(), static_cast<int>(pool.size()));
    const lv_font_t* body = theme_manager_get_font("font_body");
    const int room = cell_w - 2 * resolve_px_token("space_xs", 4);
    // The name where every head's fits, so the row never mixes "Tool 1" and "2".
    bool names = cell_w > 0;
    for (int i = 0; i < heads && names; ++i) {
        names = text_width(row_label(i, true).c_str(), body) <= room;
    }
    for (int i = 0; i < heads; ++i) {
        copy_string_if_changed(pool.at(i), row_label(i, names).c_str());
    }
}

void ToolHeadsModel::on_row_resized(lv_event_t* e) {
    auto* row = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    const char* key = static_cast<const char*>(lv_event_get_user_data(e));
    if (!row || !key) {
        return;
    }
    // The row's width, not a cell's: the cells take theirs in the layout this
    // event comes ahead of.
    instance().fit_row_labels(key, lv_obj_get_content_width(row));
}

IndexedSubjectPool& ToolHeadsModel::pick_pool() {
    return s_seg_pick;
}
IndexedSubjectPool& ToolHeadsModel::pick_sub_pool() {
    return s_seg_pick_sub;
}
IndexedSubjectPool& ToolHeadsModel::pick_state_pool() {
    return s_seg_pick_state;
}
IndexedSubjectPool& ToolHeadsModel::state_pool() {
    return s_seg_state;
}
IndexedSubjectPool& ToolHeadsModel::target_state_pool() {
    return s_seg_target_state;
}

int ToolHeadsModel::add_listener(std::function<void()> on_heads, std::function<void(int)> on_temp) {
    const int id = next_listener_++;
    listeners_.push_back({id, std::move(on_heads), std::move(on_temp)});
    return id;
}

void ToolHeadsModel::remove_listener(int id) {
    listeners_.erase(std::remove_if(listeners_.begin(), listeners_.end(),
                                    [id](const Listener& l) { return l.id == id; }),
                     listeners_.end());
}

void ToolHeadsModel::notify_heads() {
    // A listener may remove itself: walk a copy.
    const auto listeners = listeners_;
    for (const auto& l : listeners) {
        if (l.on_heads)
            l.on_heads();
    }
}

void ToolHeadsModel::rebuild_head_temps() {
    head_temps_.clear();
    if (!printer_state_ || !printer_lifetime_ || !*printer_lifetime_)
        return;
    const auto& all_heads = ToolState::instance().physical_heads();
    head_temps_.resize(all_heads.size());
    for (size_t i = 0; i < all_heads.size(); ++i) {
        if (!all_heads[i].extruder_name)
            continue;
        HeadTemp& head = head_temps_[i];
        lv_subject_t* subject = printer_state_->temperature_state().get_extruder_temp_subject(
            *all_heads[i].extruder_name, head.lifetime);
        if (!subject)
            continue;
        head.deci = lv_subject_get_int(subject);
        head.known = true;
        head.observer = observe<int>(
            subject, this,
            [i](ToolHeadsModel* self, int deci) {
                if (i >= self->head_temps_.size())
                    return;
                self->head_temps_[i].deci = deci;
                self->publish_head_temp(static_cast<int>(i));
            },
            head.lifetime);
        lv_subject_t* target = printer_state_->temperature_state().get_extruder_target_subject(
            *all_heads[i].extruder_name, head.target_lifetime);
        if (!target)
            continue;
        head.target_deci = lv_subject_get_int(target);
        head.target_observer = observe<int>(
            target, this,
            [i](ToolHeadsModel* self, int deci) {
                if (i >= self->head_temps_.size())
                    return;
                self->head_temps_[i].target_deci = deci;
                self->publish_head_temp(static_cast<int>(i));
                self->fit_strip();
            },
            head.target_lifetime);
    }
}

void ToolHeadsModel::publish() {
    if (!subjects_initialized_)
        return;
    const int heads = head_count();
    for (IndexedSubjectPool* pool : s_pools) {
        pool->ensure_size(static_cast<size_t>(heads));
    }
    filament_.assign(static_cast<size_t>(heads), HeadFilament{});
    const auto& ts = ToolState::instance();
    const auto& all_heads = ts.physical_heads();
    for (int i = 0; i < heads; ++i) {
        // What the head is loaded with is what the tool it stands for draws, and
        // only while it holds filament: nothing in the toolhead, no color.
        const PhysicalHead& head = all_heads[static_cast<size_t>(i)];
        const int active = ts.active_tool_index();
        const ToolInfo& tool = ts.tools()[static_cast<size_t>(head.representative_tool(active))];
        HeadFilament& f = filament_[static_cast<size_t>(i)];
        if (const std::optional<bool> holds = head_holds_filament(head, active, tool);
            holds.value_or(false)) {
            f = read_filament(tool);
        } else {
            f.empty = holds.has_value();
        }
        set_int_if_changed(s_seg_empty.at(i), f.empty ? 1 : 0);
        copy_string_if_changed(s_seg_temp.at(i), head_temp_text(i).c_str());
        publish_heat(i);
        set_int_if_changed(s_seg_has_color.at(i), f.has_color ? 1 : 0);
        if (f.has_color) {
            set_color_if_changed(s_seg_color.at(i), f.color_rgb);
            set_color_if_changed(s_seg_band_text.at(i), band_text_rgb(f.color_rgb));
        }
        copy_string_if_changed(s_seg_colors.at(i), f.colors.c_str());
        copy_string_if_changed(s_seg_finish.at(i), f.finish.c_str());
        copy_string_if_changed(s_seg_material.at(i), f.material.c_str());
    }
    publish_row_cell_floor(heads);
    for (size_t r = 0; r < std::size(s_row_pools); ++r) {
        fit_row_pool(r);
    }
    fit_strip();
    publish_states();
    set_int_if_changed(&heads_subject_, heads);
    notify_heads();
}

void ToolHeadsModel::publish_heat(int i) {
    temperature::HeatState heat = temperature::HeatState::Off;
    if (i < static_cast<int>(head_temps_.size()) && head_temps_[i].known)
        heat = temperature::heater_display(head_temps_[i].deci, head_temps_[i].target_deci).state;
    set_int_if_changed(s_seg_heat.at(i), static_cast<int>(heat));
}

void ToolHeadsModel::publish_states() {
    if (!subjects_initialized_)
        return;
    const int heads = std::min(head_count(), static_cast<int>(s_seg_state.size()));
    const int active = mounted_head();
    const int target = TargetTool::instance().head();
    const bool fault = changer_fault();
    for (int i = 0; i < heads; ++i) {
        set_int_if_changed(s_seg_state.at(i),
                           static_cast<int>(tool_switcher_cell_state(i, active, fault)));
        set_int_if_changed(s_seg_target_state.at(i),
                           static_cast<int>(tool_switcher_cell_state(i, target, fault)));
    }
}

void ToolHeadsModel::publish_head_temp(int i) {
    if (!subjects_initialized_ || i < 0 || i >= head_count() ||
        static_cast<size_t>(i) >= s_seg_temp.size())
        return;
    copy_string_if_changed(s_seg_temp.at(i), head_temp_text(i).c_str());
    publish_heat(i);
    refit_strip_sub(i);
    const auto listeners = listeners_;
    for (const auto& l : listeners) {
        if (l.on_temp)
            l.on_temp(i);
    }
}

} // namespace helix::ui
