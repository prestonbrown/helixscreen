// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "fan_stack_widget.h"

#include "ui_carousel.h"
#include "ui_choice_subject.h"
#include "ui_error_reporting.h"
#include "ui_event_safety.h"
#include "ui_fan_arc_resize.h"
#include "ui_fan_control_overlay.h"
#include "ui_fonts.h"
#include "ui_icon.h"
#include "ui_icon_codepoints.h"
#include "ui_icon_picker.h"
#include "ui_row_text.h"
#include "ui_utils.h"

#include "app_globals.h"
#include "core/observer_factory.h"
#include "core/subject.h"
#include "display_settings_manager.h"
#include "format_utils.h"
#include "grid_layout.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "observe_language.h"
#include "panel_widget_registry.h"
#include "panel_widget_size.h"
#include "printer_fan_state.h"
#include "printer_state.h"
#include "stacked_row_layout.h"
#include "text_measure.h"
#include "theme_manager.h"
#include "ui/fan_spin_animation.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <optional>

#include "hv/json.hpp"

namespace helix {
void register_fan_stack_widget() {
    register_widget_factory("fan_stack", [](const std::string& instance_id) {
        auto& ps = get_printer_state();
        return std::make_unique<FanStackWidget>(instance_id, ps);
    });

    // Register XML event callbacks at startup (before any XML is parsed)
    lv_xml_register_event_cb(nullptr, "on_fan_stack_clicked", FanStackWidget::on_fan_stack_clicked);
}
} // namespace helix

namespace {

static const char* const kFanIcons[] = {
    // clang-format off
    "fan",       "fan_off",    "cooldown",   "heat_wave",
    // clang-format on
};
static constexpr size_t kFanIconCount = std::size(kFanIcons);
static constexpr const char* kDefaultFanIcon = "fan";

} // namespace

namespace {
// Text font token for the stacked icon-above layout, and the token the fit is
// measured at. One name so the measurement and the applied font cannot drift.
constexpr const char* kFontStacked = "font_body";

// Side-by-side fan columns: the name under the speed, and the speed fonts tried, largest first.
constexpr const char* kFontColumnName = "font_small";
constexpr const char* kFontColumnSpeed[] = {"font_heading", "font_body"};

// Widest speed the label ever shows. Measured instead of the live value so the
// name beside it does not reflow when a fan spins up from 0% to 100%.
constexpr const char* kWidestSpeedText = "100%";

// How much of a fan's name a row has room for, longest first. Letter is the
// floor: it is used when nothing longer fits.
enum class NameForm { Resolved, Short, Letter };
} // namespace

using namespace helix;
using helix::ui::measure_text_px;

FanStackWidget::FanStackWidget(const std::string& instance_id, PrinterState& printer_state)
    : PanelWidget(instance_id), printer_state_(printer_state) {
    // Published before the manager parses the component, which drops a binding
    // whose subject is missing at parse time.
    publish_row(part_text_, "part", "P");
    publish_row(hotend_text_, "hotend", "H");
    publish_row(aux_text_, "aux", "A");
    has_aux_subject_.init_int(0);
    const std::string has_aux = std::string(id()) + "_has_aux";
    subjects_.publish(has_aux.c_str(), &has_aux_subject_);
    attr_storage_.insert(attr_storage_.end(), {"has_aux_subject", has_aux});
    shape_.publish(subjects_, std::string(id()) + "_shape", attr_storage_, false);
    value_flow_subject_.init_int(0);
    const std::string value_flow = std::string(id()) + "_value_flow";
    subjects_.publish(value_flow.c_str(), &value_flow_subject_);
    attr_storage_.insert(attr_storage_.end(), {"value_flow_subject", value_flow});
    for (const auto& a : attr_storage_) {
        attrs_.push_back(a.c_str());
    }
    attrs_.push_back(nullptr);
}

void FanStackWidget::publish_row(RowText& row, const char* role, const char* initial_name) {
    row.name.init_string(row.name_buf, nullptr, sizeof(row.name_buf), initial_name);
    const std::string name = std::string(id()) + "_" + role + "_name";
    subjects_.publish(name.c_str(), &row.name);
    row.speed.init_string(row.speed_buf, nullptr, sizeof(row.speed_buf), "");
    const std::string speed = std::string(id()) + "_" + role + "_speed";
    subjects_.publish(speed.c_str(), &row.speed);
    attr_storage_.insert(attr_storage_.end(), {std::string(role) + "_name_subject", name,
                                               std::string(role) + "_speed_subject", speed});
}

FanStackWidget::~FanStackWidget() {
    detach();
}

void FanStackWidget::set_config(const nlohmann::json& config) {
    config_ = config;
    selected_fan_ = json_util::read_field<std::string>(config, "fan").value_or(selected_fan_);
    icon_name_ = json_util::read_field<std::string>(config, "icon").value_or(icon_name_);
    spdlog::debug("[FanStackWidget] Config: {} fan={} icon={}", id(),
                  selected_fan_.empty() ? "(auto)" : selected_fan_,
                  icon_name_.empty() ? "fan (default)" : icon_name_);
}

std::string FanStackWidget::get_component_name() const {
    if (is_carousel_mode()) {
        return "panel_widget_fan_carousel";
    }
    return "panel_widget_fan_stack";
}

bool FanStackWidget::on_edit_configure() {
    spdlog::info("[FanStackWidget] {} configure requested - showing picker", id());
    show_fan_picker();
    return false;
}

bool FanStackWidget::is_carousel_mode() const {
    return json_util::read_field<std::string>(config_, "display_mode") == "carousel";
}

void FanStackWidget::attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) {
    widget_obj_ = widget_obj;
    parent_screen_ = parent_screen;

    lv_obj_set_style_opa(widget_obj_, LV_OPA_70, LV_PART_MAIN | LV_STATE_PRESSED);

    if (is_carousel_mode()) {
        attach_carousel(widget_obj);
    } else {
        attach_stack(widget_obj);
    }

    // Fan names are measured and chosen in C++, so a new language re-runs that.
    language_observer_ = helix::ui::observe_language_change(this, [](FanStackWidget* self) {
        if (self->is_carousel_mode()) {
            self->bind_carousel_fans();
        } else {
            self->relayout_for_granted_size();
        }
    });
}

void FanStackWidget::attach_stack(lv_obj_t* /*widget_obj*/) {
    part_label_ = lv_obj_find_by_name(widget_obj_, "fan_stack_part_speed");
    hotend_label_ = lv_obj_find_by_name(widget_obj_, "fan_stack_hotend_speed");
    aux_label_ = lv_obj_find_by_name(widget_obj_, "fan_stack_aux_speed");
    part_icon_ = lv_obj_find_by_name(widget_obj_, "fan_stack_part_icon");
    hotend_icon_ = lv_obj_find_by_name(widget_obj_, "fan_stack_hotend_icon");
    aux_icon_ = lv_obj_find_by_name(widget_obj_, "fan_stack_aux_icon");

    // Observers update with real values on next tick.
    for (RowText* row : {&part_text_, &hotend_text_, &aux_text_}) {
        update_speed(*row, 0);
    }

    apply_icon();
    // Rotation pivots at the icon's center, as a percentage so it holds at any glyph size
    for (lv_obj_t* icon : {part_icon_.get(), hotend_icon_.get(), aux_icon_.get()})
        set_icon_pivot(icon);

    setup_common_observers([this]() { refresh_all_animations(); }, [this]() { bind_fans(); });
    bind_fans();

    spdlog::debug("[FanStackWidget] Attached stack (animations={})", animations_enabled_);
}

void FanStackWidget::attach_carousel(lv_obj_t* widget_obj) {
    lv_obj_t* carousel = lv_obj_find_by_name(widget_obj, "fan_carousel");
    if (!carousel) {
        spdlog::error("[FanStackWidget] Could not find fan_carousel in XML");
        return;
    }

    setup_common_observers(
        [this]() {
            for (auto& page : carousel_pages_)
                update_fan_animation(page.fan_icon, page.arc ? lv_arc_get_value(page.arc) : 0);
        },
        [this]() { bind_carousel_fans(); });
    bind_carousel_fans();

    spdlog::debug("[FanStackWidget] Attached carousel");
}

void FanStackWidget::detach() {
    on_screen_ = false;
    lifetime_.invalidate();
    picker_.hide();

    // Resetting each observer drops its queued callbacks, so none of them runs
    // against the pointers cleared below.
    {
        part_observer_.reset();
        hotend_observer_.reset();
        aux_observer_.reset();
        version_observer_.reset();
        anim_settings_observer_.reset();
        language_observer_.reset();
        carousel_observers_.clear();

        // Cancel running animations — just delete the anim, don't touch
        // the object's style (it's about to be destroyed by lv_obj_clean).
        for (lv_obj_t* icon : {part_icon_.get(), hotend_icon_.get(), aux_icon_.get()})
            if (icon)
                lv_anim_delete(icon, helix::ui::fan_spin_anim_cb);
        for (auto& page : carousel_pages_)
            if (page.fan_icon)
                lv_anim_delete(page.fan_icon, helix::ui::fan_spin_anim_cb);
        carousel_pages_.clear();
    }

    widget_obj_ = nullptr;
    parent_screen_ = nullptr;
    part_label_ = nullptr;
    hotend_label_ = nullptr;
    aux_label_ = nullptr;
    last_size_ = {};
    part_icon_ = nullptr;
    hotend_icon_ = nullptr;
    aux_icon_ = nullptr;

    spdlog::debug("[FanStackWidget] Detached");
}

void FanStackWidget::on_size_changed(int colspan, int rowspan, int width_px, int height_px) {
    if (!widget_obj_ || is_carousel_mode())
        return;
    last_size_ = {colspan, rowspan, width_px, height_px};

    static_assert(kIconAboveMinRowspan == GridLayout::TRACKS_PER_CELL + 1,
                  "The stacked layout starts one track above a whole authored cell");
    static_assert(kColumnsMinColspan == GridLayout::TRACKS_PER_CELL + 1,
                  "The side-by-side layout starts one track above a whole authored cell");

    const char* row_names[] = {"fan_stack_part_row", "fan_stack_hotend_row", "fan_stack_aux_row"};

    // Width tiers, decided from physical pixels rather than grid span so the
    // same authored layout reads correctly on every panel:
    //   compact: xs fonts, single-letter labels (P, H, A)
    //   bigger:  sm fonts, resolved display names from PrinterFanState
    //
    // The name is a width question and only a width question: it shares a line
    // with the speed in both layouts (the fan_stack_*_value wrapper in
    // panel_widget_fan_stack.xml keeps them together), so a resolved name
    // competes for room along the width axis whichever way the row flows.
    //
    // The band is per-tier: what has to fit is text, and font_small runs
    // 10..26px across the tiers, so a width that holds "Part Cooling Fan" at
    // Small does not hold it at XXLarge.
    bool bigger = (width_px >= widget_size::w_normal());

    // Height tier: above one authored cell, and with room to draw two lines
    // per fan, the glyph moves above its name+speed pair. Same rule and same
    // arithmetic as temp_stack — see stacked_row_layout.h.
    int visible_rows = 0;
    const FanRole row_roles[] = {FanRole::Part, FanRole::Hotend, FanRole::Aux};
    const char* visible_words[std::size(row_names)] = {};
    for (size_t n = 0; n < std::size(row_names); n++) {
        lv_obj_t* row = lv_obj_find_by_name(widget_obj_, row_names[n]);
        if (row && !lv_obj_is_hidden(row)) {
            visible_words[visible_rows++] =
                lv_tr(fan_role_label(row_roles[n], FanLabelLength::Word));
        }
    }

    const int icon_gap_px = static_cast<int>(theme_manager_get_spacing("space_xxs"));
    const int row_gap_px = static_cast<int>(theme_manager_get_spacing("space_xs"));

    const lv_font_t* icon_16 = helix::theme_scaled_face("mdi_icons_16", &mdi_icons_16);
    const lv_font_t* icon_24 = helix::theme_scaled_face("mdi_icons_24", &mdi_icons_24);
    const lv_font_t* icon_32 = helix::theme_scaled_face("mdi_icons_32", &mdi_icons_32);

    // Measure the layout being considered, not the one on screen: stacking
    // buys its vertical room back as type, so ask whether the LARGER text fits.
    const lv_font_t* stacked_font = theme_manager_get_font(kFontStacked);
    const StackedRowMetrics stacked_row{
        static_cast<int>(icon_24->line_height),
        stacked_font ? static_cast<int>(stacked_font->line_height) : 0, icon_gap_px};

    // The vertical answer (or Beside) is the fallback. Side by side, each fan
    // is a column: its glyph over a large percentage over its one-word name.
    // The percentage takes the largest font and the glyph the largest size
    // whose columns fit the width and height; a box with no room for the
    // words keeps its rows, where the resolved names read better than a
    // column of single letters.
    const int pad_px = 2 * static_cast<int>(theme_manager_get_spacing("space_xs"));
    const int box_px = width_px - pad_px;
    StackLayout layout = classify_stack_layout(colspan, rowspan, box_px, height_px, visible_rows,
                                               stacked_row, row_gap_px, ColumnWidths{});

    // The big arrangements try the speed fonts largest first, each with the
    // largest glyph that suits it: a glyph more than twice the percentage's
    // height reads as a pictogram, not a fan with a speed, and 24px is the
    // floor. @p fits answers for one pairing; the first that fits wins.
    struct BigPick {
        StackLayout layout;
        const lv_font_t* speed_font = nullptr;
        const lv_font_t* icon = nullptr;
    };
    auto pick_big = [&](auto fits) -> std::optional<BigPick> {
        for (const char* token : kFontColumnSpeed) {
            const lv_font_t* speed_font = theme_manager_get_font(token);
            if (!speed_font)
                continue;
            for (const lv_font_t* icon : {icon_32, icon_24}) {
                if (icon != icon_24 && icon->line_height > 2 * speed_font->line_height)
                    continue;
                if (const std::optional<StackLayout> found = fits(speed_font, icon))
                    return BigPick{*found, speed_font, icon};
            }
        }
        return std::nullopt;
    };

    const lv_font_t* name_font = theme_manager_get_font(kFontColumnName);
    int widest_word = 0;
    if (name_font) {
        for (int i = 0; i < visible_rows; i++)
            widest_word = std::max(widest_word, measure_text_px(visible_words[i], name_font));
    }
    // Smaller than the temp stack's: a fan carries one text line under its
    // speed. margin_px counts on both sides, so this is 2*space_xs in all.
    const int big_margin_px = static_cast<int>(theme_manager_get_spacing("space_xs"));

    // Side by side, each fan a column of its glyph, its speed and its word.
    std::optional<BigPick> columns_pick;
    if (name_font) {
        columns_pick = pick_big(
            [&](const lv_font_t* speed_font, const lv_font_t* icon) -> std::optional<StackLayout> {
                const StackedRowMetrics row{static_cast<int>(icon->line_height),
                                            static_cast<int>(speed_font->line_height), icon_gap_px,
                                            static_cast<int>(name_font->line_height)};
                // The widest of the glyph, the speed at its widest and the longest
                // name. There is no nameless column to offer (plain_px stays 0).
                ColumnWidths cols;
                cols.captioned_px =
                    std::max({static_cast<int>(icon->line_height),
                              measure_text_px(kWidestSpeedText, speed_font), widest_word});
                cols.min_box_px = widget_size::w_normal() - pad_px;
                cols.margin_px = big_margin_px;
                const StackLayout candidate = classify_stack_layout(
                    colspan, rowspan, box_px, height_px, visible_rows, row, row_gap_px, cols);
                if (candidate.shape == StackShape::Columns)
                    return candidate;
                return std::nullopt;
            });
    }

    // Taller than a cell but not wide enough for columns: one fan per line
    // down the box, its glyph beside the large percentage and the one-word
    // name under the percentage.
    std::optional<BigPick> rows_pick;
    if (name_font && !columns_pick) {
        rows_pick = pick_big([&](const lv_font_t* speed_font,
                                 const lv_font_t* icon) -> std::optional<StackLayout> {
            const int icon_px = static_cast<int>(icon->line_height);
            const StackedRowMetrics row{icon_px,
                                        static_cast<int>(speed_font->line_height) + icon_gap_px +
                                            static_cast<int>(name_font->line_height),
                                        icon_gap_px};
            ColumnWidths cols;
            cols.beside_plain_px =
                icon_px + row_gap_px +
                std::max(measure_text_px(kWidestSpeedText, speed_font), widest_word);
            cols.margin_px = big_margin_px;
            return classify_rows(rowspan, box_px, height_px, visible_rows, row, row_gap_px, cols);
        });
    }
    const BigPick* big = columns_pick ? &*columns_pick : (rows_pick ? &*rows_pick : nullptr);
    if (big)
        layout = big->layout;

    const bool columns = layout.shape == StackShape::Columns;
    const bool rows_big = layout.shape == StackShape::Rows;
    // The name and speed on a line of their own under the glyph.
    const bool icon_above =
        layout.shape == StackShape::IconAbove || layout.shape == StackShape::Columns;

    const char* font_token = icon_above ? kFontStacked : (bigger ? "font_small" : "font_xs");
    const lv_font_t* text_font = big ? big->speed_font : theme_manager_get_font(font_token);
    if (!text_font)
        return;

    // Icon font: 16px beside the text of a one-cell box, 24px for the stacked
    // rows, and in columns the largest glyph (32px or 24px) that suits the
    // speed font. The spin pivot is LV_PCT(50) (set_icon_pivot), so it stays
    // centered at any glyph size.
    const lv_font_t* icon_font = big ? big->icon : ((bigger || icon_above) ? icon_24 : icon_16);

    for (lv_obj_t* label : {part_label_.get(), hotend_label_.get(), aux_label_.get()}) {
        if (label)
            lv_obj_set_style_text_font(label, text_font, 0);
    }

    // Apply icon font to fan icons. The icon widget (ui_icon_xml_create,
    // ui_icon.cpp) is itself an lv_label — there is no child glyph object to
    // reach through.
    for (lv_obj_t* icon : {part_icon_.get(), hotend_icon_.get(), aux_icon_.get()}) {
        if (icon)
            lv_obj_set_style_text_font(icon, icon_font, 0);
    }

    // Name labels: narrow = single letter, wider = resolved display name.
    struct NameMapping {
        const char* row_name;
        const char* obj_name;
        const char* compact;        // narrow: single letter
        const std::string* display; // wider: resolved fan display name
        const char* short_word;     // one word; also the fallback when unresolved
        lv_subject_t* text;         // the name the label binds
    };
    const NameMapping name_map[] = {
        {"fan_stack_part_row", "fan_stack_part_name", "P", &part_display_name_,
         fan_role_label(FanRole::Part, FanLabelLength::Word), &part_text_.name},
        {"fan_stack_hotend_row", "fan_stack_hotend_name", "H", &hotend_display_name_,
         fan_role_label(FanRole::Hotend, FanLabelLength::Word), &hotend_text_.name},
        {"fan_stack_aux_row", "fan_stack_aux_name", "A", &aux_display_name_,
         fan_role_label(FanRole::Aux, FanLabelLength::Word), &aux_text_.name},
    };

    auto name_text = [&](const NameMapping& m, NameForm f) -> const char* {
        switch (f) {
        case NameForm::Resolved:
            return lv_tr(m.display->empty() ? m.short_word : m.display->c_str());
        case NameForm::Short:
            return lv_tr(m.short_word);
        case NameForm::Letter:
            break;
        }
        return lv_tr(m.compact);
    };

    // Stacked rows can afford a longer name than the width band allows. The
    // band answers "does a resolved name fit BESIDE the glyph", but a stacked
    // row puts the name on its own line, so the glyph is no longer competing
    // for that width - the name+speed pair gets the widget's whole content
    // width. Measure what actually fits there rather than inferring it from a
    // band calibrated for the other layout.
    //
    // One form for the whole stack, not the longest each row can manage on its
    // own: a column reading "Part / Hotend / C" looks like a rendering fault
    // rather than a deliberate abbreviation. The longest form every VISIBLE
    // row can carry wins - a hidden aux fan must not hold the other two down.
    //
    // Every width below is the granted box (box_px): the laid-out content width
    // still holds the previous size while a resize is being decided.
    NameForm stacked_form = NameForm::Letter;
    if (icon_above) {
        const int content_w = box_px;
        // Side by side, each fan has its share of the width to itself, and its
        // name its own line under the speed.
        const int column_w =
            (content_w - (visible_rows - 1) * row_gap_px) / std::max(visible_rows, 1);
        const lv_font_t* measure_font = columns ? name_font : text_font;
        const int avail_px =
            columns ? column_w
                    : content_w - measure_text_px(kWidestSpeedText, text_font) - row_gap_px;

        auto fits_every_row = [&](NameForm f) {
            for (const auto& m : name_map) {
                lv_obj_t* row = lv_obj_find_by_name(widget_obj_, m.row_name);
                if (!row || lv_obj_is_hidden(row))
                    continue;
                if (measure_text_px(name_text(m, f), measure_font) > avail_px)
                    return false;
            }
            return true;
        };
        for (NameForm f : {NameForm::Resolved, NameForm::Short}) {
            if (fits_every_row(f)) {
                stacked_form = f;
                break;
            }
        }
    }

    // Beside the glyph the band only says the font may be the larger one; the
    // name still has to fit on the row beside the glyph and the widest speed, in
    // the font it is drawn in and in whatever language is showing. The longest
    // form every visible row can carry wins, as in the stacked rows.
    NameForm beside_form = NameForm::Letter;
    if (!icon_above && !rows_big && bigger) {
        const int content_w = box_px;
        // Two gaps on the row: glyph to the name+speed pair, and name to speed.
        const int avail_px = content_w - static_cast<int>(icon_font->line_height) -
                             measure_text_px(kWidestSpeedText, text_font) - 2 * row_gap_px;
        for (NameForm f : {NameForm::Resolved, NameForm::Short}) {
            bool fits = true;
            for (const auto& m : name_map) {
                lv_obj_t* row = lv_obj_find_by_name(widget_obj_, m.row_name);
                if (row && !lv_obj_is_hidden(row) &&
                    measure_text_px(name_text(m, f), text_font) > avail_px) {
                    fits = false;
                    break;
                }
            }
            if (fits) {
                beside_form = f;
                break;
            }
        }
    }

    // Rows: the name has the width beside the glyph to itself, on its own line
    // under the percentage. The decision already measured the word form there.
    NameForm rows_form = NameForm::Short;
    if (rows_big) {
        const int avail_px = box_px - static_cast<int>(icon_font->line_height) - row_gap_px;
        bool fits = true;
        for (const auto& m : name_map) {
            lv_obj_t* row = lv_obj_find_by_name(widget_obj_, m.row_name);
            if (row && !lv_obj_is_hidden(row) &&
                measure_text_px(name_text(m, NameForm::Resolved), name_font) > avail_px) {
                fits = false;
                break;
            }
        }
        if (fits)
            rows_form = NameForm::Resolved;
    }

    const NameForm name_form = rows_big ? rows_form : (icon_above ? stacked_form : beside_form);
    for (const auto& m : name_map) {
        lv_obj_t* lbl = lv_obj_find_by_name(widget_obj_, m.obj_name);
        if (!lbl)
            continue;
        lv_obj_set_style_text_font(lbl, (columns || rows_big) ? name_font : text_font, 0);

        lv_subject_set_string(m.text, name_text(m, name_form));
    }

    // The component binds the widget's and each row's flow, and the equal
    // column share, to these.
    shape_.apply(layout);
    lv_subject_set_int(&value_flow_subject_, columns ? 1 : (rows_big ? 2 : 0));

    if (icon_above) {
        // Stacked: the glyph and the name+speed pair are both centred under
        // each other, so there is no shared left edge to align to. Full-width
        // rows let the column's cross_place=center do the centring.
        for (const char* rn : row_names) {
            lv_obj_t* row = lv_obj_find_by_name(widget_obj_, rn);
            if (row) {
                lv_obj_set_width(row, LV_PCT(100));
                lv_obj_set_style_flex_main_place(row, LV_FLEX_ALIGN_START, 0);
            }
        }
        // The beside layout reserves a box per label so its columns line up;
        // stacked, each label is its own width, centered under the glyph.
        for (const char* ln :
             {"fan_stack_part_speed", "fan_stack_hotend_speed", "fan_stack_aux_speed",
              "fan_stack_part_name", "fan_stack_hotend_name", "fan_stack_aux_name"}) {
            if (lv_obj_t* lbl = lv_obj_find_by_name(widget_obj_, ln)) {
                lv_obj_set_style_min_width(lbl, 0, 0);
                lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
            }
        }
    } else {
        // Beside and Rows: line the rows up on one shared left edge.
        // Per-row centering puts no two icons at the same x once rows hold
        // different-width text ("0%" vs "100%", "P" vs "Hotend"), so level
        // all three rows to the widest line and let the flex-column parent's
        // cross_place=center (XML) center the equal-width block on the tile.
        //
        // Speed text keeps changing after layout ("0%" -> "100%"), but the
        // rows are leveled once, here. Reserve every speed label at the
        // widest string it can show so a fan ramping up later cannot outgrow
        // its row and clip - and right-align the number inside that box, so
        // every row ends at the same right edge and the leveled block reads
        // as justified across the widest line's width rather than left-packed.
        //
        // In Rows the percentage and the name under it both start at the
        // glyph's right, so the speed box reads from the left.
        for (lv_obj_t* label : {part_label_.get(), hotend_label_.get(), aux_label_.get()}) {
            if (!label)
                continue;
            lv_point_t worst = {0, 0};
            lv_text_get_size(&worst, kWidestSpeedText, text_font,
                             lv_obj_get_style_text_letter_space(label, LV_PART_MAIN), 0,
                             LV_COORD_MAX, LV_TEXT_FLAG_NONE);
            lv_obj_set_style_min_width(label, worst.x, 0);
            lv_obj_set_style_text_align(label, rows_big ? LV_TEXT_ALIGN_LEFT : LV_TEXT_ALIGN_RIGHT,
                                        0);
        }

        // Level the name column the same way: per-row names differ in
        // advance width ("P" vs "H" vs "A", "Hotend" vs "Part Cooling Fan"),
        // which would leave the speed column's right edge ragged by a pixel
        // or two even with the boxes reserved above. A shared name-box width
        // pins both column edges for every row.
        lv_obj_t* name_labels[] = {lv_obj_find_by_name(widget_obj_, "fan_stack_part_name"),
                                   lv_obj_find_by_name(widget_obj_, "fan_stack_hotend_name"),
                                   lv_obj_find_by_name(widget_obj_, "fan_stack_aux_name")};
        // int32_t, not int: it is compared with sz.x in std::max below, and
        // on the xtensa ESP32 toolchain int32_t (int32_t) is long - a
        // plain int makes the max() template deduction fail there while
        // compiling clean on desktop builds.
        // Rows draw the name on its own line, so it needs no shared box.
        int32_t name_w = 0;
        for (lv_obj_t* lbl : name_labels) {
            const char* text = (lbl && !rows_big) ? lv_label_get_text(lbl) : nullptr;
            if (!text)
                continue;
            lv_point_t sz = {0, 0};
            lv_text_get_size(&sz, text, text_font,
                             lv_obj_get_style_text_letter_space(lbl, LV_PART_MAIN), 0, LV_COORD_MAX,
                             LV_TEXT_FLAG_NONE);
            name_w = std::max(name_w, sz.x);
        }
        for (lv_obj_t* lbl : name_labels) {
            if (lbl) {
                lv_obj_set_style_min_width(lbl, name_w, 0);
                lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_AUTO, 0);
            }
        }

        // First pass: set rows to content width and measure the widest
        for (const char* rn : row_names) {
            lv_obj_t* row = lv_obj_find_by_name(widget_obj_, rn);
            if (row) {
                lv_obj_set_width(row, LV_SIZE_CONTENT);
                lv_obj_set_style_flex_main_place(row, LV_FLEX_ALIGN_START, 0);
            }
        }
        lv_obj_update_layout(widget_obj_);

        int max_w = 0;
        for (const char* rn : row_names) {
            lv_obj_t* row = lv_obj_find_by_name(widget_obj_, rn);
            if (row && !lv_obj_is_hidden(row)) {
                int w = lv_obj_get_width(row);
                if (w > max_w)
                    max_w = w;
            }
        }

        // Second pass: set all rows to the same width (widest row)
        for (const char* rn : row_names) {
            lv_obj_t* row = lv_obj_find_by_name(widget_obj_, rn);
            if (row)
                lv_obj_set_width(row, max_w);
        }
    }

    spdlog::debug("[FanStackWidget] on_size_changed {}x{} {}x{}px visible_rows={} -> font {} "
                  "layout {}",
                  colspan, rowspan, width_px, height_px, visible_rows, font_token,
                  columns ? "columns"
                          : (rows_big ? "rows" : (icon_above ? "icon-above" : "icon-beside")));
}

void FanStackWidget::bind_fans() {
    part_observer_.reset();
    hotend_observer_.reset();
    aux_observer_.reset();

    part_fan_name_.clear();
    hotend_fan_name_.clear();
    aux_fan_name_.clear();

    part_speed_ = 0;
    hotend_speed_ = 0;
    aux_speed_ = 0;

    const auto& fans = printer_state_.fan_state().get_fans();
    if (fans.empty()) {
        spdlog::debug("[FanStackWidget] No fans discovered yet");
        return;
    }

    auto primary = printer_state_.fan_state().classify_primary_fans();
    part_fan_name_ = primary.part;
    hotend_fan_name_ = primary.hotend;
    aux_fan_name_ = primary.aux;

    // Resolve display names from the discovered fan list (helper picks by
    // object_name, but the widget still wants the human-readable label).
    part_display_name_.clear();
    hotend_display_name_.clear();
    aux_display_name_.clear();
    for (const auto& fan : fans) {
        if (fan.object_name == part_fan_name_)
            part_display_name_ = fan.display_name;
        else if (fan.object_name == hotend_fan_name_)
            hotend_display_name_ = fan.display_name;
        else if (fan.object_name == aux_fan_name_)
            aux_display_name_ = fan.display_name;
    }

    part_observer_ = bind_fan_observer(part_fan_name_, [this](int speed) {
        part_speed_ = speed;
        update_speed(part_text_, speed);
        update_fan_animation(part_icon_, speed);
    });

    hotend_observer_ = bind_fan_observer(hotend_fan_name_, [this](int speed) {
        hotend_speed_ = speed;
        update_speed(hotend_text_, speed);
        update_fan_animation(hotend_icon_, speed);
    });

    // The aux row shows only while an aux fan is bound.
    lv_subject_set_int(&has_aux_subject_, aux_fan_name_.empty() ? 0 : 1);

    aux_observer_ = bind_fan_observer(aux_fan_name_, [this](int speed) {
        aux_speed_ = speed;
        update_speed(aux_text_, speed);
        update_fan_animation(aux_icon_, speed);
    });

    spdlog::debug("[FanStackWidget] Bound fans: part='{}' hotend='{}' aux='{}'", part_fan_name_,
                  hotend_fan_name_, aux_fan_name_);

    // The names and the visible rows are what the layout was measured against.
    if (last_size_.width_px > 0) {
        on_size_changed(last_size_.colspan, last_size_.rowspan, last_size_.width_px,
                        last_size_.height_px);
    }
}

void FanStackWidget::bind_carousel_fans() {
    if (!widget_obj_)
        return;

    // A nested bind would create widgets that the outer call then cleans,
    // leaving stale pointers in carousel_pages_.
    if (rebuilding_carousel_)
        return;
    rebuilding_carousel_ = true;
    ++carousel_gen_;

    lv_obj_t* carousel = lv_obj_find_by_name(widget_obj_, "fan_carousel");
    if (!carousel) {
        rebuilding_carousel_ = false;
        return;
    }

    // Resetting the observers drops their queued callbacks, so none reaches the
    // pages cleared below.
    {
        part_observer_.reset();
        hotend_observer_.reset();
        aux_observer_.reset();
        carousel_observers_.clear();

        for (auto& page : carousel_pages_) {
            if (page.fan_icon)
                helix::ui::fan_spin_stop(page.fan_icon);
        }
        carousel_pages_.clear();

        // Clear existing carousel pages (the carousel may have pages from a previous bind).
        auto* state_ptr = ui_carousel_get_state(carousel);
        if (state_ptr && state_ptr->scroll_container) {
            helix::ui::safe_clean_children(state_ptr->scroll_container);
            state_ptr->real_tiles.clear();
            ui_carousel_rebuild_indicators(carousel);
        }
    }

    const auto& fans = printer_state_.fan_state().get_fans();

    // When no fans are discovered yet (e.g. disconnected), use placeholder
    // entries so the carousel still shows arc widgets at 0%.
    struct FanEntry {
        std::string display_name;
        std::string object_name;
        int speed_percent;
        bool is_controllable;
    };
    std::vector<FanEntry> entries;
    if (fans.empty()) {
        entries.push_back(
            {lv_tr(fan_role_label(FanRole::Part, FanLabelLength::Word)), "", 0, false});
        entries.push_back(
            {lv_tr(fan_role_label(FanRole::Hotend, FanLabelLength::Word)), "", 0, false});
        spdlog::debug("[FanStackWidget] Carousel: no fans discovered, using placeholders");
    } else {
        for (const auto& fan : fans) {
            std::string short_name = fan.display_name;
            auto pos = short_name.find(" Fan");
            if (pos != std::string::npos && short_name.size() > 4)
                short_name.erase(pos, 4);
            entries.push_back(
                {short_name, fan.object_name, fan.speed_percent, fan.is_controllable});
        }
    }

    const lv_font_t* xs_font = theme_manager_get_font("font_xs");

    for (const auto& entry : entries) {
        char val_str[16];
        snprintf(val_str, sizeof(val_str), "%d", entry.speed_percent);
        const char* attrs[] = {"initial_value", val_str, nullptr};
        auto* page =
            static_cast<lv_obj_t*>(lv_xml_create(lv_screen_active(), "fan_carousel_page", attrs));
        lv_obj_t* arc_core = page ? lv_obj_find_by_name(page, "dial_container") : nullptr;
        if (!arc_core) {
            spdlog::error("[FanStackWidget] Failed to build a carousel page for '{}'",
                          entry.display_name);
            if (page)
                lv_obj_delete_async(page);
            continue;
        }
        helix::ui::set_row_label_text(page, "fan_carousel_name", entry.display_name.c_str());

        CarouselPage cp;
        cp.arc = helix::ui::find_required(arc_core, "dial_arc", "FanStackWidget");
        cp.speed_label = helix::ui::find_required(arc_core, "speed_label", "FanStackWidget");
        cp.fan_icon = helix::ui::find_required(arc_core, "fan_icon", "FanStackWidget");
        if (cp.fan_icon)
            helix::ui::icon::set_source(
                cp.fan_icon, helix::ui::icon::drawable_or(icon_name_.c_str(), kDefaultFanIcon));
        cp.object_name = entry.object_name;
        cp.is_controllable = entry.is_controllable;

        if (xs_font && cp.speed_label)
            lv_obj_set_style_text_font(cp.speed_label, xs_font, 0);

        set_icon_pivot(cp.fan_icon);

        // Shrink knob for compact carousel display
        if (cp.arc) {
            lv_obj_set_style_pad_all(cp.arc, theme_manager_get_spacing("space_xxs"), LV_PART_KNOB);
        }

        // Auto-controlled fans: hide knob, disable arc interaction.
        // DECLARATIVE_OK (this block and the page's speed label and arc
        // handler below): each carousel page is built here, one per discovered
        // fan, and its per-fan state lands on that page's own widgets.
        if (!entry.is_controllable && cp.arc) {
            lv_obj_set_clickable(cp.arc, false);
            lv_obj_set_style_bg_opa(cp.arc, LV_OPA_TRANSP, LV_PART_KNOB); // DECLARATIVE_OK: page
            lv_obj_set_style_shadow_width(cp.arc, 0, LV_PART_KNOB);       // DECLARATIVE_OK: page
            lv_obj_set_style_outline_width(cp.arc, 0, LV_PART_KNOB);      // DECLARATIVE_OK: page
        }

        ui_carousel_add_item(carousel, page);

        size_t page_idx = carousel_pages_.size();
        carousel_pages_.push_back(cp);

        // In-place arc control: the arc's VALUE_CHANGED does not bubble (LVGL
        // default), so dragging the knob adjusts speed without also triggering
        // the page-level overlay-open handler.
        if (entry.is_controllable && cp.arc && !entry.object_name.empty()) {
            lv_obj_set_user_data(cp.arc, this);
            // DECLARATIVE_OK: the page index rides in the handler's user data.
            lv_obj_add_event_cb(cp.arc, on_carousel_arc_value_changed, LV_EVENT_VALUE_CHANGED,
                                reinterpret_cast<void*>(static_cast<uintptr_t>(page_idx)));
        }

        // Observe fan speed → update arc value + label text + spin animation
        // (skip for placeholders with no object_name)
        if (entry.object_name.empty())
            continue;

        auto gen = carousel_gen_;
        auto obs = bind_fan_observer(entry.object_name, [this, page_idx, gen](int speed) {
            if (gen != carousel_gen_ || page_idx >= carousel_pages_.size())
                return;
            auto& cp = carousel_pages_[page_idx];

            // Don't let stale telemetry overwrite the user's optimistic value
            // during the Moonraker round-trip (mirrors FanDial).
            constexpr uint32_t kPostInputSuppressionMs = 400;
            if (cp.last_user_input_ms != 0 &&
                (lv_tick_get() - cp.last_user_input_ms) < kPostInputSuppressionMs)
                return;

            if (cp.arc) {
                cp.syncing = true;
                lv_arc_set_value(cp.arc, speed);
                cp.syncing = false;
            }
            if (cp.speed_label) {
                char buf[8];
                // DECLARATIVE_OK: a carousel page's own label, built per fan.
                lv_label_set_text(cp.speed_label,
                                  lv_tr(helix::format::format_fan_speed(speed, buf, sizeof(buf))));
            }
            update_fan_animation(cp.fan_icon, speed);
        });
        if (obs)
            carousel_observers_.push_back(std::move(obs));
    }

    // Attach auto-resize AFTER all pages are reparented into the carousel.
    // Doing it inside the loop above would trigger an initial resize before the
    // carousel layout is finalized, with 0x0 container dimensions.
    lv_obj_update_layout(carousel);
    auto* state = ui_carousel_get_state(carousel);
    if (state && state->scroll_container) {
        uint32_t child_count = lv_obj_get_child_count(state->scroll_container);
        for (uint32_t i = 0; i < child_count; i++) {
            lv_obj_t* child = lv_obj_get_child(state->scroll_container, static_cast<int32_t>(i));
            if (child) {
                helix::ui::fan_arc_attach_auto_resize(child);
            }
        }
    }

    int page_count = ui_carousel_get_page_count(carousel);
    spdlog::debug("[FanStackWidget] Carousel bound {} fan pages", page_count);

    rebuilding_carousel_ = false;
}

void FanStackWidget::set_icon_pivot(lv_obj_t* icon) {
    if (icon) {
        lv_obj_set_style_transform_pivot_x(icon, LV_PCT(50), 0);
        lv_obj_set_style_transform_pivot_y(icon, LV_PCT(50), 0);
    }
}

ObserverGuard FanStackWidget::bind_fan_observer(const std::string& fan_name,
                                                std::function<void(int speed)> on_update) {
    if (fan_name.empty())
        return {};

    SubjectLifetime lifetime;
    lv_subject_t* subject = printer_state_.fan_state().get_fan_speed_subject(fan_name, lifetime);
    if (!subject)
        return {};

    auto token = lifetime_.token();
    auto guard = helix::ui::observe<int>(
        subject, this,
        [token, on_update](FanStackWidget* /*self*/, int speed) {
            if (token.expired())
                return;
            on_update(speed);
        },
        lifetime);

    // Read current value immediately — the deferred observer initial fire
    // is dropped when populate_widgets() freezes the update queue.
    on_update(lv_subject_get_int(subject));
    return guard;
}

void FanStackWidget::setup_common_observers(std::function<void()> on_anim_changed,
                                            std::function<void()> on_fans_version) {
    animations_enabled_ = DisplaySettingsManager::instance().get_animations_enabled();

    auto token = lifetime_.token();
    anim_settings_observer_ = helix::ui::observe<int>(
        DisplaySettingsManager::instance().subject_animations_enabled(), this,
        [token, on_anim_changed](FanStackWidget* self, int enabled) {
            if (token.expired())
                return;
            self->animations_enabled_ = (enabled != 0);
            on_anim_changed();
        },
        DisplaySettingsManager::instance().get_subjects_lifetime());

    // Both attach paths bind right after this, against the current version.
    lv_subject_t* version_subject = printer_state_.fan_state().get_fans_version_subject();
    bound_fans_version_ = lv_subject_get_int(version_subject);
    version_observer_ = helix::ui::observe<int>(
        version_subject, this,
        [token, on_fans_version](FanStackWidget* self, int version) {
            if (token.expired() || version == self->bound_fans_version_)
                return;
            self->bound_fans_version_ = version;
            on_fans_version();
        },
        printer_state_.get_subjects_lifetime());
}

void FanStackWidget::update_speed(RowText& row, int speed_pct) {
    char buf[8];
    helix::format::format_percent(speed_pct, buf, sizeof(buf));
    lv_subject_set_string(&row.speed, buf);
}

void FanStackWidget::update_fan_animation(lv_obj_t* icon, int speed_pct) {
    if (!icon)
        return;

    if (!animations_enabled_ || !on_screen_ || speed_pct <= 0) {
        helix::ui::fan_spin_stop(icon);
    } else {
        helix::ui::fan_spin_start(icon, speed_pct);
    }
}

void FanStackWidget::on_activate() {
    set_on_screen(true);
}

void FanStackWidget::on_deactivate() {
    set_on_screen(false);
}

void FanStackWidget::set_on_screen(bool on_screen) {
    if (on_screen_ == on_screen)
        return;
    on_screen_ = on_screen;
    refresh_all_animations();
    for (auto& page : carousel_pages_)
        update_fan_animation(page.fan_icon, page.arc ? lv_arc_get_value(page.arc) : 0);
}

void FanStackWidget::refresh_all_animations() {
    update_fan_animation(part_icon_, part_speed_);
    update_fan_animation(hotend_icon_, hotend_speed_);
    update_fan_animation(aux_icon_, aux_speed_);
}

void FanStackWidget::on_carousel_arc_value_changed(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[FanStackWidget] on_carousel_arc_value_changed");
    auto* arc = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    if (!arc)
        return;
    auto* self = static_cast<FanStackWidget*>(lv_obj_get_user_data(arc));
    if (!self)
        return;
    auto page_idx = static_cast<size_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(e)));
    if (page_idx >= self->carousel_pages_.size())
        return;
    auto& cp = self->carousel_pages_[page_idx];

    // Skip events generated by our own observer-driven lv_arc_set_value().
    if (cp.syncing)
        return;

    cp.last_user_input_ms = lv_tick_get();
    int speed = lv_arc_get_value(arc);

    // Optimistic local reflection before the Moonraker echo arrives.
    if (cp.speed_label) {
        char buf[8];
        // DECLARATIVE_OK: a carousel page's own label, built per fan.
        lv_label_set_text(cp.speed_label,
                          lv_tr(helix::format::format_fan_speed(speed, buf, sizeof(buf))));
    }
    self->update_fan_animation(cp.fan_icon, speed);

    self->send_carousel_fan_speed(cp.object_name, speed);
    LVGL_SAFE_EVENT_CB_END();
}

void FanStackWidget::send_carousel_fan_speed(const std::string& object_name, int speed_percent) {
    if (object_name.empty())
        return;
    auto* api = get_moonraker_api();
    if (!api) {
        spdlog::warn("[FanStackWidget] Cannot send fan speed - no API connection");
        NOTIFY_WARNING(lv_tr("No printer connection"));
        return;
    }

    spdlog::trace("[FanStackWidget] Setting carousel fan '{}' to {}%", object_name, speed_percent);

    // Optimistic PrinterState update so sibling consumers refresh immediately;
    // mirrors FanControlOverlay::send_fan_speed.
    printer_state_.fan_state().update_fan_speed(object_name,
                                                static_cast<double>(speed_percent) / 100.0);

    api->set_fan_speed(
        object_name, static_cast<double>(speed_percent), []() {},
        [object_name](const MoonrakerError& err) {
            helix::notify_error_tr(TR_NOOP("Fan control failed: {}"), err);
        });
}

void FanStackWidget::handle_clicked() {
    spdlog::debug("[FanStackWidget] Clicked - opening fan control overlay");
    helix::open_fan_control_overlay(parent_screen_);
}

void FanStackWidget::on_fan_stack_clicked(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[FanStackWidget] on_fan_stack_clicked");
    if (auto* self = panel_widget_from_event<FanStackWidget>(e)) {
        self->record_interaction();
        self->handle_clicked();
    } else {
        spdlog::warn("[FanStackWidget] on_fan_stack_clicked: could not recover widget instance");
    }
    LVGL_SAFE_EVENT_CB_END();
}

void FanStackWidget::show_fan_picker() {
    if (picker_.is_visible() || !parent_screen_ || !widget_obj_) {
        return;
    }

    // The card hangs under the widget tile, centred on it, flipping above when the
    // tile sits low on the screen.
    picker_.show_below_widget(parent_screen_, widget_obj_,
                              helix::ui::ContextMenu::AnchorAlign::Center);
}

void FanStackWidget::ConfigurePicker::on_created(lv_obj_t* backdrop) {
    // Display mode rows
    lv_obj_t* mode_list = lv_obj_find_by_name(backdrop, "mode_list");
    if (!mode_list) {
        spdlog::error("[FanStackWidget] mode_list not found in picker XML");
        return;
    }

    bool is_carousel = owner_.is_carousel_mode();
    const char* mode_labels[] = {"Stack", "Carousel"};
    const char* mode_values[] = {"stack", "carousel"};
    constexpr const char* kModeChoice = "fan_stack_mode_choice";
    helix::ui::set_choice(kModeChoice, is_carousel ? 1 : 0);
    for (int i = 0; i < 2; ++i) {
        const std::string index = std::to_string(i);
        const char* attrs[] = {
            "selected_subject", kModeChoice, "selected_value", index.c_str(), nullptr,
        };
        lv_obj_t* row =
            static_cast<lv_obj_t*>(lv_xml_create(mode_list, "picker_option_row", attrs));
        if (!row) {
            continue;
        }
        helix::ui::set_row_label_text(row, "option_label", lv_tr(mode_labels[i]));

        lv_obj_set_user_data(row, new RowPayload{this, mode_values[i]});

        lv_obj_add_event_cb(
            row,
            [](lv_event_t* ev) {
                LVGL_SAFE_EVENT_CB_BEGIN("[FanStackWidget] mode_row_cb");
                auto* target = lv_event_get_current_target_obj(ev);
                auto* payload = static_cast<RowPayload*>(lv_obj_get_user_data(target));
                if (!payload)
                    return;

                // Copy the mode: hide() takes the row - and this payload - with it.
                std::string mode = payload->value;
                ConfigurePicker* picker = payload->picker;
                FanStackWidget& owner = picker->owner_;
                const bool changed = (mode == "carousel") != owner.is_carousel_mode();
                if (mode == "carousel") {
                    owner.config_["display_mode"] = "carousel";
                } else {
                    owner.config_.erase("display_mode");
                }
                spdlog::info("[FanStackWidget] {} display_mode -> {}", owner.id(), mode);
                owner.save_fan_config();
                picker->hide();
                // The two modes are different components, so the tile is re-created.
                if (changed) {
                    owner.request_rebuild();
                }
                LVGL_SAFE_EVENT_CB_END();
            },
            LV_EVENT_CLICKED, nullptr);

        lv_obj_add_event_cb(
            row,
            [](lv_event_t* ev) {
                LVGL_SAFE_EVENT_CB_BEGIN("[FanStackWidget] mode_row_delete_cb");
                auto* target = lv_event_get_current_target_obj(ev);
                delete static_cast<RowPayload*>(lv_obj_get_user_data(target));
                lv_obj_set_user_data(target, nullptr);
                LVGL_SAFE_EVENT_CB_END();
            },
            LV_EVENT_DELETE, nullptr);
    }

    // Icon grid
    lv_obj_t* icon_grid = lv_obj_find_by_name(backdrop, "icon_grid");
    if (!icon_grid) {
        spdlog::error("[FanStackWidget] icon_grid not found in picker XML");
        return;
    }

    std::string effective_icon = owner_.icon_name_.empty() ? kDefaultFanIcon : owner_.icon_name_;

    helix::ui::populate_icon_grid(icon_grid, kFanIcons, kFanIconCount, effective_icon,
                                  [this](const char* name) { owner_.select_icon(name); });

    spdlog::debug("[FanStackWidget] Picker built with {} icons", kFanIconCount);
}

// DECLARATIVE_OK: the grid cells are created in C++, so their selection border has
// no XML layer to bind to.
void FanStackWidget::ConfigurePicker::refresh_icon_highlights() {
    lv_obj_t* backdrop = menu();
    if (!backdrop) {
        return;
    }
    lv_obj_t* icon_grid = lv_obj_find_by_name(backdrop, "icon_grid");
    if (!icon_grid) {
        return;
    }

    std::string effective = owner_.icon_name_.empty() ? kDefaultFanIcon : owner_.icon_name_;
    helix::ui::refresh_icon_grid(icon_grid, effective);
}

void FanStackWidget::select_fan(const std::string& object_name) {
    selected_fan_ = object_name;
    save_fan_config();
    picker_.hide();
    spdlog::info("[FanStackWidget] {} selected fan: {}", id(), object_name);
}

void FanStackWidget::apply_icon() {
    const char* src = helix::ui::icon::drawable_or(icon_name_.c_str(), kDefaultFanIcon);
    for (lv_obj_t* icon : {part_icon_.get(), hotend_icon_.get(), aux_icon_.get()})
        if (icon)
            helix::ui::icon::set_source(icon, src);
    for (auto& page : carousel_pages_)
        if (page.fan_icon)
            helix::ui::icon::set_source(page.fan_icon, src);
}

void FanStackWidget::select_icon(const std::string& name) {
    icon_name_ = (name == kDefaultFanIcon) ? "" : name;
    apply_icon();
    save_fan_config();
    picker_.refresh_icon_highlights();

    spdlog::info("[FanStackWidget] {} selected icon: {}", id(),
                 icon_name_.empty() ? "fan (default)" : icon_name_);
}

void FanStackWidget::save_fan_config() {
    nlohmann::json config = config_;
    if (!selected_fan_.empty())
        config["fan"] = selected_fan_;
    if (!icon_name_.empty())
        config["icon"] = icon_name_;
    save_widget_config(config);
    spdlog::debug("[FanStackWidget] Saved config: {} fan={} icon={}", id(),
                  selected_fan_.empty() ? "(auto)" : selected_fan_,
                  icon_name_.empty() ? kDefaultFanIcon : icon_name_);
}
