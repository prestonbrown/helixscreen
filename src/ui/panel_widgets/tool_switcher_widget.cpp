// SPDX-License-Identifier: GPL-3.0-or-later

#include "tool_switcher_widget.h"

#include "ui_error_reporting.h"
#include "ui_event_safety.h"
#include "ui_temperature_utils.h"
#include "ui_utils.h"

#include "ams_error.h"
#include "ams_feeder_control.h"
#include "ams_lane_faults.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/observer_factory.h"
#include "core/subject.h"
#include "core/temp_unit_subject.h"
#include "helix/ui/text_metrics.h"
#include "helix/xml/indexed_subject_pool.h"
#include "panel_widget_registry.h"
#include "panel_widget_size.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/content_chrome.h"
#include "src/ui/panel_widgets/tool_switcher_model.h"
#include "system/subject_registry.h"
#include "theme_manager.h"
#include "tool_change_request.h"
#include "tool_heads_model.h"
#include "tool_picker.h"
#include "tool_state.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <utility>

namespace {

void set_int_if_changed(lv_subject_t* subject, int value) {
    if (lv_subject_get_int(subject) != value) {
        lv_subject_set_int(subject, value);
    }
}

void set_color_if_changed(lv_subject_t* subject, uint32_t rgb) {
    if ((lv_color_to_u32(lv_subject_get_color(subject)) & 0xFFFFFF) != rgb) {
        lv_subject_set_color(subject, lv_color_hex(rgb));
    }
}

/// Resolve a responsive token to pixels, with a fallback.
int resolve_px_token(const char* name, int fallback) {
    const char* s = lv_xml_get_const(nullptr, name);
    return s ? std::atoi(s) : fallback;
}

/// A head count no box can lay out as a rail: the decision then picks the
/// face, whose sheet lists every head.
constexpr int kUnrailableHeads = 1 << 20;

/// A detail line: the head, then what it is loaded with and how hot it is,
/// leaving out whichever of the two is unknown.
std::string detail_line(const std::string& head, const std::string& material,
                        const std::string& temp) {
    if (!material.empty() && !temp.empty())
        return fmt::format(lv_tr("{} · {} · {}"), head, material, temp);
    if (!material.empty() || !temp.empty())
        return fmt::format(lv_tr("{} · {}"), head, material.empty() ? temp : material);
    return head;
}

/// @p label before the lane @p head holds where it has several ("Tool 2 · T7").
std::string join_lane(const std::string& label, const helix::HeadIdentity& head) {
    return head.lane_code.empty() ? label : fmt::format(lv_tr("{} · {}"), label, head.lane_code);
}

/// @p text after the lane @p head holds where it has several ("T7 · 215°C").
std::string with_lane(const helix::HeadIdentity& head, const std::string& text) {
    if (head.lane_code.empty())
        return text;
    if (text.empty())
        return head.lane_code;
    return fmt::format(lv_tr("{} · {}"), head.lane_code, text);
}

} // namespace

namespace helix {

void register_tool_switcher_widget() {
    register_widget_factory("tool_switcher", [](const std::string& instance_id) {
        auto& ps = get_printer_state();
        return std::make_unique<ToolSwitcherWidget>(instance_id, ps);
    });

    // Register XML event callbacks at startup (before any XML is parsed)
    lv_xml_register_event_cb(nullptr, "tool_switcher_segment_cb",
                             ToolSwitcherWidget::tool_segment_cb);
    lv_xml_register_event_cb(nullptr, "tool_switcher_face_cb", ToolSwitcherWidget::tool_face_cb);
    lv_xml_register_event_cb(nullptr, "tool_switcher_park_cb", ToolSwitcherWidget::tool_park_cb);
    lv_xml_register_event_cb(nullptr, "tool_switcher_feeder_cb",
                             ToolSwitcherWidget::tool_feeder_cb);
}

ToolSwitcherWidget::ToolSwitcherWidget(const std::string& instance_id, PrinterState& printer_state)
    : PanelWidget(instance_id), printer_state_(printer_state) {
    // A widget built outside the panel-subject phase still publishes into live
    // subjects. A no-op once they exist.
    ui::ToolHeadsModel::instance().init_subjects();
    ui::ToolPicker::init_subjects();
    tool_switcher_model::init_subjects();

    // This copy's verdict and the per-head text it composes for its box: mode
    // and label form are the ToolSwitcherMode and ToolLabelForm values. Rows
    // read the current values the moment a <repeat> creates them.
    auto& subj = instance_subjects();
    subj_.mode = subj.add_int("mode", static_cast<int>(ToolSwitcherMode::Single));
    subj_.cols = subj.add_int("cols", 0);
    subj_.rows = subj.add_int("rows", 0);
    subj_.cell_w = subj.add_int("cell_w", 0);
    subj_.cell_h = subj.add_int("cell_h", 0);
    subj_.rail_h = subj.add_int("rail_h", 0);
    subj_.rail_w = subj.add_int("rail_w", 0);
    subj_.detail = subj.add_int("detail", 0);
    subj_.detail_rows = subj.add_int("detail_rows", 0);
    subj_.label_form = subj.add_int("label_form", 0);
    // The rail feeder cell's FeederLabelForm.
    subj_.feeder_label = subj.add_int("feeder_label", 0);
    // The mounted head as the Pair and Single faces read it.
    subj_.face_label = subj.add_string("face_label", 48, "");
    subj_.face_sub = subj.add_string("face_sub", 16, "");
    subj_.face_color = subj.add_color("face_color", lv_color_hex(0));
    subj_.face_has_color = subj.add_int("face_has_color", 0);
    subj_.face_colors = subj.add_string("face_colors", 96, "");
    subj_.face_finish = subj.add_string("face_finish", 160, "");
    subj_.face_material = subj.add_string("face_material", 24, "");
    subj_.face_band_text = subj.add_color("face_band_text", lv_color_hex(0));
    subj_.face_empty = subj.add_int("face_empty", 0);
    // The face's size: its cell along the long axis, the whole view across it.
    subj_.face_w = subj.add_int("face_w", LV_PCT(100));
    subj_.face_h = subj.add_int("face_h", LV_PCT(100));
    // The tile's filament band (rail segments and the face): its height and
    // whether it carries the material name (tool_switcher_band()).
    subj_.band_h = subj.add_int("band_h", tool_switcher_strip_px(0));
    subj_.band_labelled = subj.add_int("band_labelled", 0);
    // 1 where every cell shown holds its second line (a segment's sub, the
    // face's temperature) below its label, on both axes.
    subj_.two_line = subj.add_int("two_line", 0);
    // 1 where every segment's second line is its temperature, which then takes
    // its heater's color; a segment under its full name shows its code instead.
    subj_.sub_temp = subj.add_int("sub_temp", 0);

    // Per detail row in display order (tool_switcher_detail_order()), and per
    // segment the label and second line this copy composes for its cells:
    // <prefix>_detail_<row>_* and tool_switcher_seg_<head>_label<copy>, where
    // <copy> is what the prefix adds past the type id ("" or "_2"), so the
    // first copy keeps tool_switcher_seg_<head>_label.
    detail_stem_ = subj.prefix() + "_detail";
    const std::string copy = subj.prefix().substr(type_id().size());
    seg_label_key_ = "_label" + copy;
    seg_sub_key_ = "_sub" + copy;
    using Pool = xml::IndexedSubjectPool;
    const char* stem = detail_stem_.c_str();
    detail_text_ = std::make_unique<Pool>(stem, Pool::Type::String, 96, "_text");
    detail_color_ = std::make_unique<Pool>(stem, Pool::Type::Color, 0, "_color");
    detail_has_color_ = std::make_unique<Pool>(stem, Pool::Type::Int, 0, "_has_color");
    detail_colors_ = std::make_unique<Pool>(stem, Pool::Type::String, 96, "_colors");
    detail_main_ = std::make_unique<Pool>(stem, Pool::Type::Int, 0, "_main");
    seg_label_ =
        std::make_unique<Pool>("tool_switcher_seg", Pool::Type::String, 48, seg_label_key_.c_str());
    seg_sub_ =
        std::make_unique<Pool>("tool_switcher_seg", Pool::Type::String, 48, seg_sub_key_.c_str());
    // Every slot the shared repeat counts can reach exists before the XML is
    // parsed: kMaxRailHeads cells, and a detail row per head plus the empty
    // carriage's.
    for (Pool* pool : detail_pools()) {
        pool->ensure_size(kMaxRailHeads + 1);
    }
    seg_label_->ensure_size(kMaxRailHeads);
    seg_sub_->ensure_size(kMaxRailHeads);
    xml_attrs_ = {"seg_label_key", seg_label_key_.c_str(), "seg_sub_key", seg_sub_key_.c_str(),
                  nullptr};
}

std::array<xml::IndexedSubjectPool*, 5> ToolSwitcherWidget::detail_pools() const {
    return {detail_text_.get(), detail_color_.get(), detail_has_color_.get(), detail_colors_.get(),
            detail_main_.get()};
}

std::string ToolSwitcherWidget::tool_text(const HeadIdentity& head, ui::ToolLabelForm form) {
    return ui::active_head_label(head, form);
}

std::string ToolSwitcherWidget::name_text(const HeadIdentity& head) {
    return ui::active_head_name_label(head);
}

std::string ToolSwitcherWidget::short_text(const HeadIdentity& head) {
    return tool_text(head, ui::ToolLabelForm::Short);
}

std::string ToolSwitcherWidget::code_text(const HeadIdentity& head) {
    return tool_text(head, ui::ToolLabelForm::Code);
}

std::string ToolSwitcherWidget::segment_sub_text(const HeadIdentity& head,
                                                 const std::string& temp) const {
    if (label_form_ == ui::ToolLabelForm::Full)
        return head.lane_code.empty() ? code_text(head) : head.lane_code;
    return with_lane(head, temp);
}

ToolSwitcherWidget::~ToolSwitcherWidget() {
    hide_mount_picker();
    forget_heads_listener();
}

void ToolSwitcherWidget::attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) {
    widget_obj_ = widget_obj;
    parent_screen_ = parent_screen;
    install_delete_hook(widget_obj);

    auto token = lifetime_.token();

    // The heads' data (labels' inputs, filament, temperatures, the mounted
    // head) comes from the shared model; a change re-runs the whole size path
    // at the size the tile holds, a temperature only its head.
    auto& model = ui::ToolHeadsModel::instance();
    if (heads_listener_ != 0) {
        model.remove_listener(heads_listener_);
    }
    heads_listener_ = model.add_listener(
        [this, token]() {
            if (!token.expired())
                publish();
        },
        [this, token](int head) {
            if (!token.expired())
                publish_head_temp(head);
        });
    model.attach(printer_state_);

    // The head readings carry the display unit.
    temp_unit_observer_ =
        helix::ui::observe_temp_unit_change(this, [token](ToolSwitcherWidget* self) {
            if (token.expired())
                return;
            const int heads = ui::ToolHeadsModel::instance().head_count();
            for (int i = 0; i < heads; ++i) {
                self->publish_head_temp(i);
            }
        });

    // Re-publish the gate on every print-state transition. PanelWidget
    // instances are RECYCLED across home-panel rebuilds, so registering here
    // (rather than only reacting to on_size_changed) is what keeps a reused
    // instance from carrying the previous screen's gating. print_lifecycle
    // rather than print_state_enum: the gate refuses during Preparing, and the
    // raw enum does not move on the Idle -> Preparing edge.
    //
    // Takes the lifetime token. print_lifecycle is one of PrinterPrintState's
    // static subjects, torn down by deinit_subjects() between test cases, and an
    // ObserverGuard that outlives that cycle calls lv_observer_delete() on freed
    // memory (#705).
    print_state_observer_ = helix::ui::observe<int>(
        printer_state_.print_state().get_print_lifecycle_subject(), this,
        [token](ToolSwitcherWidget* self, int /*state*/) {
            if (token.expired())
                return;
            self->refresh_print_gating();
        },
        printer_state_.print_state().get_static_subjects_lifetime());

    // Spools laid on the bed block a head change as a print does.
    spool_latch_observer_ = helix::ui::observe<int>(
        printer_state_.print_state().get_spool_latch_subject(), this,
        [token](ToolSwitcherWidget* self, int /*latched*/) {
            if (token.expired())
                return;
            self->refresh_print_gating();
        },
        printer_state_.print_state().get_static_subjects_lifetime());

    // A recycled instance keeps the size it was last granted.
    publish();
}

void ToolSwitcherWidget::detach() {
    lifetime_.invalidate();
    hide_mount_picker();
    forget_heads_listener();
    temp_unit_observer_.reset();
    print_state_observer_.reset();
    spool_latch_observer_.reset();
    uninstall_delete_hook();
    forget_tile_widgets();
}

void ToolSwitcherWidget::forget_heads_listener() {
    if (heads_listener_ != 0) {
        ui::ToolHeadsModel::instance().remove_listener(heads_listener_);
        heads_listener_ = 0;
    }
}

void ToolSwitcherWidget::hide_mount_picker() {
    if (has_overlay_open()) {
        ui::ContextMenu::active_as<ui::ToolPicker>()->hide();
    }
}

bool ToolSwitcherWidget::has_overlay_open() const {
    // The picker is shared: it is this copy's only while this copy raised it.
    auto* picker = ui::ContextMenu::active_as<ui::ToolPicker>();
    return picker && picker->mode() == ui::ToolPicker::Mode::Mount && picker->owner() == this;
}

void ToolSwitcherWidget::on_hooked_root_deleted() {
    // Runs inside LVGL's delete event: expire the pending deferred observer
    // callbacks and drop the cached pointers only. The observers themselves
    // stay registered on their (still live) subjects until detach() or the
    // destructor resets them — every callback checks its token first.
    lifetime_.invalidate();
    forget_tile_widgets();
}

void ToolSwitcherWidget::forget_tile_widgets() {
    widget_obj_ = nullptr;
    parent_screen_ = nullptr;
}

bool ToolSwitcherWidget::fits_at(int width_px, int height_px) const {
    // The smallest mode is one face, which must hold a touch target.
    const int inset = resolve_px_token("space_md", 10);
    const int min_target = resolve_px_token("touch_target_min", 48);
    return width_px - 2 * inset >= min_target && height_px - 2 * inset >= min_target;
}

void ToolSwitcherWidget::on_size_changed(int /*colspan*/, int /*rowspan*/, int width_px,
                                         int height_px) {
    current_width_px_ = width_px;
    current_height_px_ = height_px;
    publish();
}

void ToolSwitcherWidget::publish() {
    refresh_action_support();
    refresh_print_gating();
    publish_layout();
    publish_heads();
}

void ToolSwitcherWidget::publish_layout() {
    const auto& heads = ToolState::instance().physical_heads();
    const int count = static_cast<int>(heads.size());
    const int inset = resolve_px_token("space_md", 10);
    const int min_target = resolve_px_token("touch_target_min", 48);
    const lv_font_t* body = theme_manager_get_font("font_body");
    const lv_font_t* small = theme_manager_get_font("font_small");
    const int body_px = line_px(body);
    const int small_px = line_px(small);
    const int content_w = current_width_px_ - 2 * inset;
    const int content_h = current_height_px_ - 2 * inset;

    // A printer with more heads than the rail draws gets the face, whose
    // picker lists every head.
    const int decided_heads = count > kMaxRailHeads ? kUnrailableHeads : count;
    // Only the action cells the backend offers are reserved.
    ToolSwitcherActions actions;
    actions.park = tool_switcher_model::park_supported();
    actions.feeder = tool_switcher_model::feeder_supported();
    layout_ = decide_tool_switcher_layout(decided_heads, content_w, content_h, min_target,
                                          kToolRailGap, body_px, small_px, actions);
    const bool rail =
        layout_.mode == ToolSwitcherMode::RailWithActions || layout_.mode == ToolSwitcherMode::Rail;

    // A segment's label has its cell less space_xs on each side. Rail
    // segments read "Tool 1" (or the configured name) over "T0" where every
    // head's two lines fit, else the Short "1"; the face reads "Tool 1 (T0)"
    // where every head's fits, else "1". Gcode-style printers read "T0" alone.
    const int label_room = layout_.cell_w - 2 * resolve_px_token("space_xs", 4);
    const auto& model = ui::ToolHeadsModel::instance();
    label_form_ = ui::pick_tool_label_form([&](ui::ToolLabelForm form) {
        for (int i = 0; i < count; ++i) {
            const HeadIdentity head = model.head_identity(i);
            int widest = 0;
            if (form == ui::ToolLabelForm::Short) {
                widest = ui::text_width(short_text(head).c_str(), body);
            } else if (rail) {
                widest = std::max(ui::text_width(name_text(head).c_str(), body),
                                  ui::text_width(code_text(head).c_str(), body));
            } else {
                widest = ui::text_width(tool_text(head, form).c_str(), body);
            }
            if (widest > label_room)
                return false;
        }
        return true;
    });

    // The detail block only where its leading line fits the width in some
    // form, and only as tall as its lines; the rail takes the rest.
    if (layout_.detail) {
        const std::vector<int> order =
            tool_switcher_detail_order(model.head_count(), model.mounted_head());
        const bool lead_fits = !order.empty() && !detail_row_text(order.front(), true).empty();
        const int lines_px =
            lead_fits ? body_px + static_cast<int>(order.size() - 1) * small_px : 0;
        fit_tool_switcher_detail(layout_, content_h, kToolRailGap, lines_px);
    }

    set_int_if_changed(subj_.mode, static_cast<int>(layout_.mode));
    set_int_if_changed(subj_.cols, layout_.cols);
    set_int_if_changed(subj_.rows, layout_.rows);
    set_int_if_changed(subj_.cell_w, layout_.cell_w);
    set_int_if_changed(subj_.cell_h, layout_.cell_h);
    set_int_if_changed(subj_.rail_h, layout_.rail_h);
    set_int_if_changed(subj_.rail_w, layout_.rail_w);
    set_int_if_changed(subj_.detail, layout_.detail ? 1 : 0);
    // The band names the material only where every name it would show fits
    // the cell, so none is cut short; the colour alone shows otherwise.
    const int band_pad = resolve_px_token("space_xxs", 2);
    const int band_room = layout_.cell_w - 2 * band_pad;
    auto name_fits = [&](int head) {
        const ui::HeadFilament& f = model.filament(head);
        return !(f.has_color || f.empty) || ui::text_width(f.label().c_str(), small) <= band_room;
    };
    bool names_fit = true;
    if (rail) {
        for (int i = 0; i < count && names_fit; ++i)
            names_fit = name_fits(i);
    } else if (model.mounted_head() >= 0 && model.mounted_head() < model.head_count()) {
        names_fit = name_fits(model.mounted_head());
    }
    const ToolSwitcherBand band = tool_switcher_band(layout_.cell_h, small_px, band_pad, names_fit);
    set_int_if_changed(subj_.band_h, band.px);
    set_int_if_changed(subj_.band_labelled, band.labelled ? 1 : 0);
    set_int_if_changed(subj_.feeder_label,
                       static_cast<int>(ui::feeder_label_form_for(layout_.cell_w)));

    // The face takes its cell along a Pair's long axis and fills the view
    // across it, so it matches Park even where the box the tile was told
    // differs from the one it lays out by a pixel.
    const bool pair = layout_.mode == ToolSwitcherMode::Pair;
    set_int_if_changed(subj_.face_w,
                       pair && layout_.pair_horizontal ? layout_.cell_w : LV_PCT(100));
    set_int_if_changed(subj_.face_h,
                       pair && !layout_.pair_horizontal ? layout_.cell_h : LV_PCT(100));
    set_int_if_changed(subj_.label_form, static_cast<int>(label_form_));

    spdlog::debug("[ToolSwitcher] {}x{} box, {} heads: mode {} {}x{} cells {}x{} rail_h {} "
                  "detail {} form {}",
                  content_w, content_h, count, static_cast<int>(layout_.mode), layout_.cols,
                  layout_.rows, layout_.cell_w, layout_.cell_h, layout_.rail_h, layout_.detail,
                  static_cast<int>(label_form_));
}

std::string ToolSwitcherWidget::head_temp_text(int i) const {
    return ui::ToolHeadsModel::instance().head_temp_text(i);
}

std::string ToolSwitcherWidget::cell_temp_text(int i) const {
    const auto& model = ui::ToolHeadsModel::instance();
    int room = layout_.cell_w - 2 * resolve_px_token("space_xs", 4);
    const HeadIdentity head = model.head_identity(i);
    if (!head.lane_code.empty())
        room -= ui::text_width(fmt::format(lv_tr("{} · {}"), head.lane_code, "").c_str(),
                               theme_manager_get_font("font_small"));
    return model.head_temp_fit(i, room);
}

std::string ToolSwitcherWidget::detail_row_text(int i, bool main) const {
    // The leading line is in the body font, the rest small. A head's line reads
    // "Tool 2 (T1) · PLA · 215°C" (the leading line only) where the row is wide
    // enough, then "Tool 1 · ...", then the Short "1 · ..." (both "T0 · ..." on
    // a printer labeled by G-code name), then the Short name and temperature
    // alone. A row too narrow for every form shows nothing.
    auto& model = ui::ToolHeadsModel::instance();
    const lv_font_t* font = theme_manager_get_font(main ? "font_body" : "font_small");
    int room = current_width_px_ - 2 * resolve_px_token("space_md", 10);
    std::vector<std::string> forms;
    if (i == kToolSwitcherEmptyCarriageRow) {
        forms = {lv_tr("Carriage empty · tap a head"), lv_tr("Carriage empty")};
    } else {
        // The row's colour dot and the gap after it share the width.
        if (model.filament(i).has_color)
            room -= resolve_px_token("space_sm", 8) + resolve_px_token("space_xs", 4);
        const HeadIdentity head = model.head_identity(i);
        const std::string material = model.filament(i).label();
        const std::string temp = model.head_temp_fit(i, room);
        const std::string short_label = join_lane(short_text(head), head);
        if (main)
            forms.push_back(detail_line(join_lane(tool_text(head, ui::ToolLabelForm::Full), head),
                                        material, temp));
        forms.push_back(detail_line(join_lane(name_text(head), head), material, temp));
        forms.push_back(detail_line(short_label, material, temp));
        if (!material.empty() && !temp.empty())
            forms.push_back(detail_line(short_label, {}, head_temp_text(i)));
    }
    return tool_switcher_first_fit(forms, room, [font](const std::string& text) {
        return ui::text_width(text.c_str(), font);
    });
}

void ToolSwitcherWidget::publish_heads() {
    auto& model = ui::ToolHeadsModel::instance();
    const int heads = model.head_count();
    const int active = model.mounted_head();
    const std::vector<int> order = tool_switcher_detail_order(heads, active);
    // Every detail row and segment gets its slots before a count that reaches
    // it is published.
    for (xml::IndexedSubjectPool* pool : detail_pools()) {
        pool->ensure_size(order.size());
    }
    seg_label_->ensure_size(static_cast<size_t>(heads));
    seg_sub_->ensure_size(static_cast<size_t>(heads));

    bool subs_are_temps = true;
    for (int i = 0; i < heads; ++i) {
        const HeadIdentity head = model.head_identity(i);
        // Full: the configured name or "Tool 1", over "T0", or over the lane
        // a head of several holds. Short: "1" (or "T0" in Gcode style) over
        // the temperature, shown where the segment is tall enough.
        std::string label = short_text(head);
        const std::string temp = cell_temp_text(i);
        std::string sub = segment_sub_text(head, temp);
        bool shows_temp = label_form_ != ui::ToolLabelForm::Full;
        // A generated name in G-code style is its code already: one line says it.
        if (label_form_ == ui::ToolLabelForm::Full) {
            if (std::string name = name_text(head); name != label) {
                label = std::move(name);
            } else if (head.lane_code.empty()) {
                sub = temp;
                shows_temp = true;
            }
        }
        ui::copy_string_if_changed(seg_label_->at(i), label.c_str());
        ui::copy_string_if_changed(seg_sub_->at(i), sub.c_str());
        subs_are_temps = subs_are_temps && shows_temp;
    }
    set_int_if_changed(subj_.sub_temp, subs_are_temps ? 1 : 0);
    // The rail's share of the heads: all of them where the rail can draw
    // them, none where the tile shows the face instead; the detail rows ride
    // in the rail view.
    const bool railable = heads <= kMaxRailHeads;
    tool_switcher_model::set_slots(railable ? heads : 0,
                                   railable ? static_cast<int>(order.size()) : 0);

    // Detail rows, mounted head first.
    const int rows = static_cast<int>(order.size());
    const lv_font_t* body = theme_manager_get_font("font_body");
    const lv_font_t* small = theme_manager_get_font("font_small");
    const int body_px = line_px(body);
    const int small_px = line_px(small);
    // Rows show down to the first one too narrow for any form of its line.
    int drawable = rows;
    for (int r = 0; r < rows; ++r) {
        const int i = order[r];
        const bool main = r == 0 && (i == active || i == kToolSwitcherEmptyCarriageRow);
        const std::string text = detail_row_text(i, main);
        if (text.empty() && drawable == rows)
            drawable = r;
        const ui::HeadFilament& f = model.filament(i);
        const bool has_color = i >= 0 && f.has_color;
        ui::copy_string_if_changed(detail_text_->at(r), text.c_str());
        set_int_if_changed(detail_main_->at(r), main ? 1 : 0);
        set_int_if_changed(detail_has_color_->at(r), has_color ? 1 : 0);
        if (has_color) {
            set_color_if_changed(detail_color_->at(r), f.color_rgb);
        }
        ui::copy_string_if_changed(detail_colors_->at(r), has_color ? f.colors.c_str() : "");
    }

    int fit = 0;
    if (layout_.detail) {
        const int content_h = current_height_px_ - 2 * resolve_px_token("space_md", 10);
        fit = std::min(drawable,
                       tool_switcher_detail_rows_that_fit(
                           rows, content_h - layout_.rail_h - kToolRailGap, body_px, small_px));
    }
    set_int_if_changed(subj_.detail_rows, fit);

    // The face: the mounted head by its full name where the cell has room,
    // else its Short number. With no tools there is no head to name, and an
    // out-of-range active index names none the list holds; "?" keeps the face
    // visibly occupied.
    const int room = layout_.cell_w - 2 * resolve_px_token("space_xs", 4);
    std::string face;
    std::string face_sub;
    ui::HeadFilament face_filament;
    if (heads == 0) {
        // Nothing discovered yet: the face names nothing.
    } else if (active >= 0 && active < heads) {
        const HeadIdentity mounted = model.head_identity(active);
        face = tool_text(mounted, ui::ToolLabelForm::Full);
        if (ui::text_width(face.c_str(), body) > room)
            face = short_text(mounted);
        face_sub = with_lane(mounted, cell_temp_text(active));
        face_filament = model.filament(active);
    } else if (active == -1) {
        face = lv_tr("Choose head");
        if (ui::text_width(face.c_str(), body) > room)
            face = lv_tr("None");
    } else {
        face = "?";
    }
    ui::copy_string_if_changed(subj_.face_label, face.c_str());
    ui::copy_string_if_changed(subj_.face_sub, face_sub.c_str());
    set_int_if_changed(subj_.face_has_color, face_filament.has_color ? 1 : 0);
    if (face_filament.has_color) {
        set_color_if_changed(subj_.face_color, face_filament.color_rgb);
        set_color_if_changed(subj_.face_band_text, lv_color_to_u32(theme_manager_get_readable_on(
                                                       lv_color_hex(face_filament.color_rgb))) &
                                                       0xFFFFFF);
    }
    ui::copy_string_if_changed(subj_.face_colors, face_filament.colors.c_str());
    ui::copy_string_if_changed(subj_.face_finish, face_filament.finish.c_str());
    ui::copy_string_if_changed(subj_.face_material, face_filament.material.c_str());
    set_int_if_changed(subj_.face_empty, face_filament.empty ? 1 : 0);

    publish_two_line();
}

void ToolSwitcherWidget::publish_head_temp(int i) {
    auto& model = ui::ToolHeadsModel::instance();
    const int heads = model.head_count();
    if (i < 0 || i >= heads || static_cast<size_t>(i) >= seg_sub_->size())
        return;
    const int active = model.mounted_head();

    const std::string temp = cell_temp_text(i);
    const HeadIdentity head = model.head_identity(i);
    if (label_form_ == ui::ToolLabelForm::Short) {
        ui::copy_string_if_changed(seg_sub_->at(i), segment_sub_text(head, temp).c_str());
    }

    const std::vector<int> order = tool_switcher_detail_order(heads, active);
    const int rows = static_cast<int>(std::min(order.size(), detail_text_->size()));
    for (int r = 0; r < rows; ++r) {
        if (order[r] != i)
            continue;
        const bool main = r == 0 && i == active;
        const std::string text = detail_row_text(i, main);
        // A line that gains or loses its last form that fits changes which
        // rows show, and for the leading line whether the block shows at all.
        if (text.empty() != std::string(lv_subject_get_string(detail_text_->at(r))).empty()) {
            publish_layout();
            publish_heads();
            return;
        }
        ui::copy_string_if_changed(detail_text_->at(r), text.c_str());
        break;
    }

    if (i == active) {
        ui::copy_string_if_changed(subj_.face_sub, with_lane(head, temp).c_str());
    }

    publish_two_line();
}

void ToolSwitcherWidget::publish_two_line() {
    // A second line shows only where the cell is tall enough for both lines
    // over its band, and every shown second line is narrow enough.
    const lv_font_t* body = theme_manager_get_font("font_body");
    const lv_font_t* small = theme_manager_get_font("font_small");
    const int body_px = line_px(body);
    const int small_px = line_px(small);
    const int room = layout_.cell_w - 2 * resolve_px_token("space_xs", 4);
    const int band_px = lv_subject_get_int(subj_.band_h);
    bool two_line = layout_.cell_h - band_px >= body_px + small_px;
    const bool rail =
        layout_.mode == ToolSwitcherMode::RailWithActions || layout_.mode == ToolSwitcherMode::Rail;
    auto fits = [&](const char* text) { return ui::text_width(text, small) <= room; };
    if (rail) {
        const int heads = tool_switcher_model::rail_heads();
        for (int i = 0; i < heads && two_line; ++i) {
            two_line = fits(lv_subject_get_string(seg_sub_->at(static_cast<size_t>(i))));
        }
    } else {
        two_line = two_line && fits(lv_subject_get_string(subj_.face_sub));
    }
    set_int_if_changed(subj_.two_line, two_line ? 1 : 0);
}

void ToolSwitcherWidget::on_active_tool_changed(int tool_index) {
    // A head fed by several lanes is named for the lane it has mounted, so a
    // change can re-decide the label form as well as move the highlight.
    publish_layout();
    publish_heads();
    spdlog::debug("[ToolSwitcher] Active tool changed to T{}", tool_index);
}

// The sheet: every head and Park, raised from the face or the mounted segment

void ToolSwitcherWidget::show_tool_picker() {
    if (has_overlay_open() || !parent_screen_ || !widget_obj_) {
        return;
    }

    // Refuse before opening a list in which every entry is a guaranteed-failure
    // dead end.
    const AmsError refusal = tool_change_refusal();
    if (!refusal.success()) {
        spdlog::info("[ToolSwitcher] Picker refused: {}", refusal.technical_msg);
        helix::ui::notify_ams_warning(refusal);
        return;
    }

    refresh_action_support();

    // The card hangs off the widget tile's left edge; ContextMenu keeps it on
    // screen where the grid is wider than the room to the tile's right.
    auto token = lifetime_.token();
    ui::tool_picker().open(
        parent_screen_, widget_obj_, helix::ui::ContextMenu::AnchorAlign::Left,
        ui::ToolPicker::Mode::Mount,
        [this, token](int head) {
            if (!token.expired()) {
                handle_tool_selected(head);
            }
        },
        this);
}

// Tool selection with safety gate

AmsError ToolSwitcherWidget::tool_change_refusal() const {
    // No backend means a plain Tn / macro path with no firmware macro that could
    // hide a home — the documented argument for passing false here.
    AmsBackend* backend = AmsState::instance().get_backend();
    return helix::ui::tool_change_print_refusal(printer_state_.print_state().get_print_lifecycle(),
                                                backend && backend->filament_ops_self_home());
}

void ToolSwitcherWidget::refresh_print_gating() {
    // Not moves_machine's machine_motion_blocked: that holds through PAUSED,
    // where a head change is offered behind its confirmation.
    const bool blocked =
        !tool_change_refusal().success() || printer_state_.print_state().spool_latch_active();
    tool_switcher_model::set_change_blocked(blocked);
}

ToolSwitcherActions ToolSwitcherWidget::actions_offered() {
    return ui::tool_switcher_actions_offered();
}

void ToolSwitcherWidget::refresh_action_support() {
    tool_switcher_model::refresh_action_support();
}

bool ToolSwitcherWidget::refuse_while_spools_on_bed() const {
    if (!printer_state_.print_state().spool_latch_active()) {
        return false;
    }
    spdlog::info("[ToolSwitcher] Refused: spools are on the bed");
    helix::ui::notify_ams_warning(helix::ui::spools_on_bed_refusal());
    return true;
}

bool ToolSwitcherWidget::refuse_machine_action(const char* technical,
                                               const char* while_printing) const {
    if (refuse_while_spools_on_bed()) {
        return true;
    }
    // Disabled while a job holds the machine, paused included (moves_machine).
    // A tap can still land between the job starting and the binding catching
    // up.
    if (job_holds_machine(printer_state_.print_state().get_print_lifecycle())) {
        spdlog::info("[ToolSwitcher] {}", technical);
        helix::ui::notify_ams_warning(
            AmsError(AmsResult::WRONG_STATE, technical, while_printing, ""));
        return true;
    }
    return false;
}

void ToolSwitcherWidget::handle_park_requested() {
    helix::ui::request_tool_park(printer_state_);
}

void ToolSwitcherWidget::handle_feeder_toggled() {
    AmsBackend* backend = AmsState::instance().get_backend();
    IFeederControl* const feeder = backend ? backend->as<IFeederControl>() : nullptr;
    if (!feeder || !feeder->supports_feeder_control()) {
        return;
    }

    // The gripper is all that holds the filament: opening it under a print
    // drops the strand.
    if (refuse_machine_action("Feeder blocked: print in progress",
                              lv_tr("Cannot open or close the feeder while a print is active"))) {
        return;
    }

    const bool open = !feeder->feeder_open();
    spdlog::info("[ToolSwitcher] {} the feeder", open ? "Opening" : "Closing");
    const AmsError err = feeder->set_feeder_open(open);
    if (!err.success()) {
        helix::ui::notify_ams_error(err);
    }
}

void ToolSwitcherWidget::handle_tool_selected(int head_index) {
    auto& tool_state = ToolState::instance();

    const auto heads = tool_state.physical_heads();
    if (head_index < 0 || head_index >= static_cast<int>(heads.size())) {
        return;
    }
    // The head's own tool: the mounted one when this head is mounted, so a
    // mounted head is never re-selected through another of its lanes.
    const int tool_index =
        heads[static_cast<size_t>(head_index)].representative_tool(tool_state.active_tool_index());

    // The buttons are greyed by refresh_print_gating(), but a tap can still land
    // in the window between a print starting and the observer firing, so the
    // shared decision refuses here too.
    helix::ui::ToolChangeHooks hooks;
    // The published heads follow ToolState's active-tool subject, so a refused
    // change never moved the highlight. Resync anyway: a backend that got
    // partway before failing leaves the subject as the only truth.
    hooks.on_failed = [this, tok = lifetime_.token()] {
        tok.defer("ToolSwitcherWidget::resync_after_error",
                  [this] { on_active_tool_changed(ToolState::instance().active_tool_index()); });
    };
    helix::ui::offer_tool_change(printer_state_, tool_index, std::move(hooks));
}

// Static XML event callbacks (registered at startup, used in XML if needed)

ToolSwitcherWidget* ToolSwitcherWidget::from_event(lv_event_t* e) {
    if (auto* self = panel_widget_from_event<ToolSwitcherWidget>(e)) {
        return self;
    }
    // A picker row: the copy that raised the picker.
    auto* picker = helix::ui::ContextMenu::active_as<ui::ToolPicker>();
    return picker && picker->mode() == ui::ToolPicker::Mode::Mount
               ? static_cast<ToolSwitcherWidget*>(picker->owner())
               : nullptr;
}

void ToolSwitcherWidget::tool_park_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[ToolSwitcher] tool_park_cb");
    auto* self = from_event(e);
    // The picker's Park row closes the picker like any other row.
    if (auto* picker = helix::ui::ContextMenu::active_as<ui::ToolPicker>()) {
        picker->hide();
    }
    if (self) {
        self->handle_park_requested();
    }
    LVGL_SAFE_EVENT_CB_END();
}

void ToolSwitcherWidget::tool_feeder_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[ToolSwitcher] tool_feeder_cb");
    // The picker stays open, so its feeder button shows the state it reaches.
    if (auto* self = from_event(e)) {
        self->handle_feeder_toggled();
    }
    LVGL_SAFE_EVENT_CB_END();
}

void ToolSwitcherWidget::handle_segment_tapped(int head_index) {
    // The mounted head's segment raises the sheet, where Park is in Rail mode.
    if (head_index == ui::ToolHeadsModel::instance().mounted_head()) {
        show_tool_picker();
        return;
    }
    handle_tool_selected(head_index);
}

void ToolSwitcherWidget::tool_segment_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[ToolSwitcher] tool_segment_cb");
    // XML event user_data is the segment's index as a string.
    const char* index = static_cast<const char*>(lv_event_get_user_data(e));
    if (index) {
        // A picker cell closes the picker like any other choice, in either
        // mode; a rail cell raises it when its head is the mounted one.
        if (auto* picker = helix::ui::ContextMenu::active_as<ui::ToolPicker>()) {
            picker->choose(std::atoi(index));
        } else if (auto* self = from_event(e)) {
            self->record_interaction();
            self->handle_segment_tapped(std::atoi(index));
        }
    }
    LVGL_SAFE_EVENT_CB_END();
}

void ToolSwitcherWidget::tool_face_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[ToolSwitcher] tool_face_cb");
    if (auto* self = from_event(e)) {
        self->record_interaction();
        self->show_tool_picker();
    }
    LVGL_SAFE_EVENT_CB_END();
}

} // namespace helix
