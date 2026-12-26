// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "action_prompt_modal.h"

#include "ui_breakpoint.h"
#include "ui_callback_helpers.h"
#include "ui_error_reporting.h"
#include "ui_fault_path.h"
#include "ui_nav.h"
#include "ui_row_text.h"
#include "ui_swatch.h"

#include "color_utils.h"
#include "core/static_panel_registry.h"
#include "core/static_subject_registry.h"
#include "core/subject.h"
#include "core/text_io.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "panel_widget_size.h"
#include "sound_manager.h"
#include "subject_managed_panel.h"
#include "theme_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdlib>
#include <optional>

namespace helix::ui {

namespace {

// What action_prompt_modal.xml binds. One set for the class: one prompt is on
// screen at a time, and each show sets them afresh. The title is the printer's
// own text, so it rides a subject rather than a prop.
struct PromptSubjects {
    helix::Subject title{};
    char title_buf[512] = {};
    helix::Subject has_text{};    ///< 0 hides the text area
    helix::Subject has_buttons{}; ///< 0 hides the regular button area
    helix::Subject has_footer{};  ///< 0 hides the footer and its divider
    SubjectManager manager;
    bool initialized = false;
};

PromptSubjects& prompt_subjects() {
    static PromptSubjects s;
    return s;
}

void init_prompt_subjects() {
    auto& s = prompt_subjects();
    if (s.initialized) {
        return;
    }
    UI_MANAGED_SUBJECT_STRING(s.title, s.title_buf, "", "action_prompt_title", s.manager);
    UI_MANAGED_SUBJECT_INT(s.has_text, 0, "action_prompt_has_text", s.manager);
    UI_MANAGED_SUBJECT_INT(s.has_buttons, 0, "action_prompt_has_buttons", s.manager);
    UI_MANAGED_SUBJECT_INT(s.has_footer, 0, "action_prompt_has_footer", s.manager);
    s.initialized = true;
    lv_xml_register_event_cb(nullptr, "action_prompt_button_cb", PromptContent::on_button_cb);
    StaticSubjectRegistry::instance().register_deinit("ActionPromptModal", []() {
        auto& subjects = prompt_subjects();
        subjects.manager.deinit_all();
        subjects.initialized = false;
    });
}

/**
 * @brief The dialog's icon props for a prompt severity: an error prompt shows the
 *        danger octagon, any other the info glyph, as ModalDialogAttrs maps them.
 */
const char** severity_attrs(const std::string& severity) {
    static const char* error_attrs[] = {"icon", "alert_octagon", "icon_variant", "danger", nullptr};
    static const char* info_attrs[] = {"icon", "info", "icon_variant", "primary", nullptr};
    return severity == "error" ? error_attrs : info_attrs;
}

/**
 * @brief Width the button label needs to render in full, in pixels.
 */
int32_t label_width_px(const std::string& label, const lv_font_t* font) {
    lv_point_t size{};
    lv_text_get_size(&size, label.c_str(), font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    return size.x;
}

/**
 * @brief A color tile with no text: Z-Mod's color-picker swatch (#1806).
 */
bool is_swatch(const PromptButton& btn) {
    return btn.label.empty() && helix::parse_hex_color(btn.hex_color).has_value();
}

/**
 * @brief Measure a row for choose_button_row_layout().
 *
 * The row is width=100% of a card whose own width is a percentage of the
 * screen, so its content width is only real after a layout pass. A row that
 * cannot be measured yet reports available 0, which wraps: the one layout that
 * never clips.
 */
ButtonRowMeasure measure_button_row(lv_obj_t* row, const std::vector<PromptButton>& buttons) {
    ButtonRowMeasure m;
    m.count = static_cast<int32_t>(buttons.size());
    m.all_swatches = !buttons.empty() && std::all_of(buttons.begin(), buttons.end(), is_swatch);
    const lv_font_t* font = theme_manager_get_font("font_body");
    if (font == nullptr) {
        return m;
    }
    for (const auto& btn : buttons) {
        m.widest_label = std::max(m.widest_label, label_width_px(btn.label, font));
    }
    lv_obj_update_layout(row);
    m.available = lv_obj_get_content_width(row);
    m.gap = lv_obj_get_style_pad_column(row, LV_PART_MAIN);
    m.cell_pad = theme_manager_get_spacing("space_sm"); // per side, see create_button()
    return m;
}

/**
 * @brief Measured inputs for sizing a grid of swatch rows, in pixels.
 */
struct SwatchGridGeometry {
    int32_t card_w = 0;     ///< card width as the XML lays it out
    int32_t card_w_max = 0; ///< widest the card may grow on this screen
    int32_t row_inset = 0;  ///< card width minus a swatch row's content width
    int32_t cols = 0;       ///< most swatches sharing one row
    int32_t col_gap = 0;
    int32_t rows = 0;      ///< swatch rows
    int32_t free_h = 0;    ///< card height cap minus everything but the swatch rows
    int32_t touch_min = 0; ///< touch_target_min
    int32_t button_h = 0;  ///< swatch_floor_height(): the tile height when nothing constrains it
};

struct SwatchGridFit {
    int32_t card_w = 0;
    int32_t swatch_h = 0;
    bool scroll = false; ///< the rows need more height than the card has left
};

bool tiny_screen() {
    return widget_size::current_breakpoint() == UiBreakpoint::Tiny;
}

/// A prompt's button height: a dialog's, so a 480x272 screen keeps its buttons
/// easy to press. A 480x320 screen takes the compact one, so a color prompt
/// shows its whole swatch grid beside its text buttons and footer.
int32_t prompt_button_height() {
    return theme_manager_get_spacing(tiny_screen() ? "button_height_sm" : "modal_button_height");
}

/// The least height a swatch tile shrinks to before the grid scrolls. It sits
/// below the button height on a 480x272 screen, where three rows of swatches
/// and a footer share the card.
int32_t swatch_floor_height() {
    return theme_manager_get_spacing(tiny_screen() ? "button_height_sm" : "button_height");
}

/**
 * @brief Size the card and the swatch tiles to the room the screen has.
 *
 * The card widens only as far as it takes for every tile to be a full touch
 * target across, never past card_w_max. Tiles keep the swatch floor height,
 * raised to the touch target, while the free height holds that; otherwise they
 * take the largest height that fits. Below the floor they stop shrinking and
 * the grid scrolls instead.
 *
 * This is the one place touch_target_min yields on height: a color picker
 * that shows every color at once beats one that scrolls to reach 48px tiles,
 * so height drops toward the floor first while width still holds the
 * touch target (prestonbrown/helixscreen#1806).
 */
SwatchGridFit fit_swatch_grid(const SwatchGridGeometry& g) {
    SwatchGridFit fit;
    const int32_t need_w = g.cols * g.touch_min + (g.cols - 1) * g.col_gap + g.row_inset;
    fit.card_w = std::max(g.card_w, std::min(need_w, g.card_w_max));

    const int32_t wanted_h = std::max(g.button_h, g.touch_min);
    const int32_t room_h = g.rows > 0 ? g.free_h / g.rows : wanted_h;
    fit.swatch_h = std::min(wanted_h, room_h);
    if (fit.swatch_h < g.button_h) {
        fit.swatch_h = g.button_h;
        fit.scroll = true;
    }
    return fit;
}

/**
 * @brief Classify a close for the dismiss callback; nullopt for the owner's own hide().
 */
std::optional<PromptCloseKind> close_kind(ModalCloseReason reason, bool button_sent_gcode) {
    switch (reason) {
    case ModalCloseReason::Programmatic:
        return std::nullopt;
    case ModalCloseReason::ButtonPress:
        return button_sent_gcode ? PromptCloseKind::ButtonWithGcode
                                 : PromptCloseKind::ButtonWithoutGcode;
    case ModalCloseReason::BackdropTap:
    case ModalCloseReason::EscKey:
        return PromptCloseKind::UserDismiss;
    case ModalCloseReason::HotReload:
        return PromptCloseKind::HotReload;
    case ModalCloseReason::External:
        return PromptCloseKind::External;
    }
    return std::nullopt;
}

/**
 * @brief Split the regular (non-footer) buttons into rows.
 *
 * Each prompt_button_group gets a row of its own, and a run of ungrouped
 * buttons between groups shares one row, which is how Mainsail lays them out.
 */
std::vector<std::vector<size_t>> split_button_rows(const std::vector<PromptButton>& buttons) {
    std::vector<std::vector<size_t>> rows;
    for (size_t i = 0; i < buttons.size(); ++i) {
        const auto& btn = buttons[i];
        if (btn.is_footer) {
            continue;
        }
        if (rows.empty() || buttons[rows.back().front()].group_id != btn.group_id) {
            rows.emplace_back();
        }
        rows.back().push_back(i);
    }
    return rows;
}

} // namespace

ButtonRowLayout choose_button_row_layout(const ButtonRowMeasure& m) {
    if (m.available <= 0 || m.count <= 0) {
        return {};
    }
    const auto fits_share = [&m](int32_t cols) {
        const int32_t cell = (m.available - m.gap * (cols - 1)) / cols;
        return m.widest_label + 2 * m.cell_pad <= cell;
    };
    if (!m.all_swatches && m.count >= kPromptGridMinButtons) {
        return {ButtonRowKind::Grid, fits_share(3) ? 3 : 2};
    }
    if (m.count >= 4 && fits_share(m.count)) {
        return {ButtonRowKind::EqualRow, m.count};
    }
    return {};
}

// Content

void PromptContent::init_subjects() {
    init_prompt_subjects();
}

void PromptContent::load(const PromptData& data) {
    prompt_data_ = data;
    std::string text;
    for (const auto& line : prompt_data_.text_lines) {
        text += line;
        text += '\n';
    }
    fault_path_.publish(text);
}

bool PromptContent::build(const Surface& surface) {
    created_buttons_.clear();
    surface_ = surface;
    overflows_ = false;
    if (!surface_.root) {
        return false;
    }

    // The title binds to kModalTitleWidgetName, the canonical name ui_notification.cpp's
    // duplicate-title suppression looks up (#1389). It is set on every show, since the
    // subject outlives one.
    auto& subjects = prompt_subjects();
    // A title longer than the buffer is cut whole characters short, never mid-character.
    const std::string title(
        text_io::utf8_prefix(prompt_data_.title, sizeof(subjects.title_buf) - 1));
    lv_subject_set_string(&subjects.title, title.c_str());
    lv_subject_set_int(&subjects.has_text, prompt_data_.text_lines.empty() ? 0 : 1);

    create_text_lines();
    create_buttons();
    return overflows_;
}

void PromptContent::release() {
    created_buttons_.clear();
    fault_path_.release();
}

void PromptContent::create_text_lines() {
    lv_obj_t* content_container = lv_obj_find_by_name(surface_.root, "content_container");
    if (!content_container) {
        spdlog::warn("[ActionPromptModal] content_container not found");
        return;
    }

    for (const auto& line : prompt_data_.text_lines) {
        auto* label = static_cast<lv_obj_t*>(
            lv_xml_create(content_container, "action_prompt_text_line", nullptr));
        if (label) {
            // DECLARATIVE_OK: printer text; as a prop a leading '#' reads as a const
            lv_label_set_text(label, line.c_str());
        }
    }
}

void PromptContent::create_buttons() {
    lv_obj_t* button_container = lv_obj_find_by_name(surface_.root, "button_container");
    lv_obj_t* footer_container = lv_obj_find_by_name(surface_.root, "footer_container");

    if (!button_container) {
        spdlog::warn("[ActionPromptModal] button_container not found");
        return;
    }

    bool has_footer_buttons = false;
    int footer_button_count = 0;

    // Regular buttons go in rows inside button_container, each laid out by
    // choose_button_row_layout(). Grid cells get their width in fit_rows(),
    // once the card width is final.
    bool has_regular_buttons = false;
    RowFit rows;
    for (const auto& row_indices : split_button_rows(prompt_data_.buttons)) {
        std::vector<PromptButton> row_buttons;
        row_buttons.reserve(row_indices.size());
        for (size_t i : row_indices) {
            row_buttons.push_back(prompt_data_.buttons[i]);
        }
        auto* row = static_cast<lv_obj_t*>(
            lv_xml_create(button_container, "action_prompt_button_row", nullptr));
        if (!row) {
            // Without rows the footer still has to be built, or the prompt has no way out.
            spdlog::warn("[ActionPromptModal] action_prompt_button_row not registered");
            break;
        }
        has_regular_buttons = true;
        const ButtonRowMeasure measure = measure_button_row(row, row_buttons);
        const ButtonRowLayout layout = choose_button_row_layout(measure);
        if (layout.kind == ButtonRowKind::EqualRow) {
            lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        }
        for (size_t i : row_indices) {
            create_button(i, row, layout.kind);
        }
        if (layout.kind == ButtonRowKind::Grid) {
            rows.grid_rows.push_back({row, layout.cols});
        } else if (layout.kind == ButtonRowKind::EqualRow && measure.all_swatches) {
            rows.swatch_rows.push_back(row);
            rows.swatch_cols = std::max(rows.swatch_cols, layout.cols);
        } else if (layout.kind == ButtonRowKind::Wrap) {
            rows.wrap_rows.push_back(row);
        }
    }

    for (size_t i = 0; i < prompt_data_.buttons.size(); ++i) {
        if (prompt_data_.buttons[i].is_footer && footer_container) {
            if (footer_button_count > 0 && surface_.is_dialog) {
                lv_xml_create(footer_container, "divider_vertical", nullptr);
            }
            create_button(i, footer_container);
            has_footer_buttons = true;
            footer_button_count++;
        }
    }

    if (footer_container) {
        // A panel's footer is its page actions' height.
        lv_obj_set_height(footer_container, surface_.is_dialog
                                                ? prompt_button_height()
                                                : theme_manager_get_spacing("cal_button_h"));
    }
    // Before fit_rows(), which measures what the footer leaves of the card.
    lv_subject_set_int(&prompt_subjects().has_footer, has_footer_buttons ? 1 : 0);
    lv_subject_set_int(&prompt_subjects().has_buttons, has_regular_buttons ? 1 : 0);

    overflows_ = fit_rows(rows);
    size_swatch_discs();
}

void PromptContent::size_swatch_discs() {
    lv_obj_t* screen = surface_.root ? lv_obj_get_screen(surface_.root) : nullptr;
    if (screen == nullptr) {
        return;
    }
    lv_obj_update_layout(screen);
    for (lv_obj_t* button : created_buttons_) {
        if (!button) {
            continue;
        }
        lv_obj_t* disc = lv_obj_find_by_name(button, "color_swatch_disc");
        if (disc == nullptr) {
            continue;
        }
        const int32_t side =
            std::min(lv_obj_get_content_width(button), lv_obj_get_content_height(button));
        if (side > 0) {
            lv_obj_set_size(disc, side, side);
        }
    }
}

// DECLARATIVE_OK: measured layout. The card width, grid cells, tile heights
// and the scroll area's cap all depend on the pixels the rest of the prompt
// leaves, which only a layout pass knows.
bool PromptContent::fit_rows(const RowFit& rows) {
    lv_obj_t* scroll = surface_.scroll;
    lv_obj_t* card = surface_.root;
    lv_obj_t* screen = card ? lv_obj_get_screen(card) : nullptr;
    if (screen == nullptr || scroll == nullptr) {
        return false;
    }
    // The dialog body's own cap is a token sized for a plain dialog; this card
    // measures its room instead, so the body is measured at its full height.
    if (surface_.is_dialog) {
        lv_obj_set_style_max_height(scroll, LV_COORD_MAX, LV_PART_MAIN);
    }
    lv_obj_update_layout(screen);

    SwatchGridGeometry g;
    const bool has_swatches = !rows.swatch_rows.empty() && rows.swatch_cols > 0;
    if (has_swatches) {
        g.card_w = lv_obj_get_width(card);
        // A panel's width is the navigation's: only a dialog card widens.
        g.card_w_max = surface_.is_dialog ? lv_obj_get_content_width(screen) -
                                                2 * theme_manager_get_spacing("space_lg")
                                          : g.card_w;
        g.row_inset = g.card_w - lv_obj_get_content_width(rows.swatch_rows.front());
        g.cols = rows.swatch_cols;
        g.col_gap = lv_obj_get_style_pad_column(rows.swatch_rows.front(), LV_PART_MAIN);
        g.rows = static_cast<int32_t>(rows.swatch_rows.size());
        g.touch_min = theme_manager_get_spacing("touch_target_min");
        g.button_h = swatch_floor_height();

        const SwatchGridFit fit = fit_swatch_grid(g);
        if (fit.card_w != g.card_w) {
            lv_obj_set_style_max_width(card, fit.card_w, LV_PART_MAIN);
            lv_obj_set_width(card, fit.card_w);
            lv_obj_update_layout(screen); // text may rewrap at the new width
        }
    }

    for (const GridRow& grid : rows.grid_rows) {
        const int32_t gap = lv_obj_get_style_pad_column(grid.row, LV_PART_MAIN);
        const int32_t cell =
            (lv_obj_get_content_width(grid.row) - gap * (grid.cols - 1)) / grid.cols;
        const uint32_t n = lv_obj_get_child_count(grid.row);
        for (uint32_t i = 0; i < n; ++i) {
            lv_obj_set_width(lv_obj_get_child(grid.row, static_cast<int32_t>(i)), cell);
        }
    }
    // A content-sized button grows with its label, so one label wider than the row
    // would widen the button past the card. Such a label keeps one line and ends in
    // an ellipsis instead.
    for (lv_obj_t* row : rows.wrap_rows) {
        const int32_t row_w = lv_obj_get_content_width(row);
        const uint32_t n = lv_obj_get_child_count(row);
        for (uint32_t i = 0; i < n; ++i) {
            lv_obj_t* button = lv_obj_get_child(row, static_cast<int32_t>(i));
            lv_obj_t* label = lv_obj_get_child_by_type(button, 0, &lv_label_class);
            const int32_t cap = row_w - lv_obj_get_style_pad_left(button, LV_PART_MAIN) -
                                lv_obj_get_style_pad_right(button, LV_PART_MAIN);
            if (label == nullptr || cap <= 0 || lv_obj_get_width(label) <= cap) {
                continue;
            }
            lv_obj_set_size(
                label, cap,
                lv_font_get_line_height(lv_obj_get_style_text_font(label, LV_PART_MAIN)));
            lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_DOTS);
        }
    }
    lv_obj_update_layout(screen);

    // The height the content may take. A dialog card is height=content and clamps
    // at its max_height without shrinking any child, so the room is that cap less
    // everything else on the card (including any overflow below it). A panel's
    // scroll area has its height already.
    int32_t scroll_h = lv_obj_get_height(scroll);
    int32_t room = scroll_h;
    if (surface_.is_dialog) {
        const int32_t cap_style = lv_obj_get_style_max_height(card, LV_PART_MAIN);
        const int32_t cap = LV_COORD_IS_PCT(cap_style)
                                ? lv_pct_to_px(cap_style, lv_obj_get_content_height(screen))
                                : cap_style;
        const int32_t card_h =
            lv_obj_get_height(card) + std::max<int32_t>(0, lv_obj_get_scroll_bottom(card));
        room = cap - (card_h - scroll_h);
    } else {
        scroll_h += lv_obj_get_scroll_bottom(scroll);
    }

    if (has_swatches) {
        int32_t rows_h = 0;
        for (lv_obj_t* row : rows.swatch_rows) {
            rows_h += lv_obj_get_height(row);
        }
        g.free_h = room - (scroll_h - rows_h);
        const SwatchGridFit fit = fit_swatch_grid(g);
        for (lv_obj_t* row : rows.swatch_rows) {
            const uint32_t n = lv_obj_get_child_count(row);
            for (uint32_t i = 0; i < n; ++i) {
                lv_obj_set_height(lv_obj_get_child(row, static_cast<int32_t>(i)), fit.swatch_h);
            }
        }
        lv_obj_update_layout(screen);
        int32_t new_rows_h = 0;
        for (lv_obj_t* row : rows.swatch_rows) {
            new_rows_h += lv_obj_get_height(row);
        }
        scroll_h += new_rows_h - rows_h;
        spdlog::debug("[ActionPrompt] Swatch grid: {} rows x {}, card {}px, tiles {}px tall",
                      g.rows, g.cols, fit.card_w, fit.swatch_h);
    }

    if (!surface_.is_dialog || scroll_h <= room) {
        return false;
    }
    // The room can be negative when the header and footer alone fill the card;
    // one button height stays visible so the area can still scroll.
    const int32_t floor_h = prompt_button_height();
    lv_obj_set_style_max_height(scroll, std::max(room, floor_h), LV_PART_MAIN);
    spdlog::debug("[ActionPrompt] Content {}px scrolls in {}px", scroll_h, std::max(room, floor_h));
    return true;
}

void PromptContent::create_button(size_t index, lv_obj_t* container, ButtonRowKind kind) {
    const PromptButton& btn = prompt_data_.buttons[index];
    const std::string idx = std::to_string(index);
    const std::string side = std::to_string(prompt_button_height());

    // The cell geometry the row's layout chose. A footer button fills the
    // footer's height and shares its width; an EqualRow or Grid cell starts at
    // width 0 (grow=1 shares an EqualRow's line, #1043; fit_rows() gives a Grid
    // cell its width); a Wrap button is content-sized and row_wrap spreads the
    // row over as many lines as the labels need.
    const char* width = "content";
    const char* height = side.c_str();
    const char* grow = "0";
    const char* pad_hor = "#space_lg";
    const char* radius = "8";
    if (btn.is_footer) {
        height = "100%";
        grow = "1";
        radius = surface_.is_dialog ? "0" : "8";
    } else if (kind != ButtonRowKind::Wrap) {
        width = "0";
        grow = kind == ButtonRowKind::EqualRow ? "1" : "0";
        pad_hor = "#space_sm";
    }

    // A hex fill takes priority over the named style.
    const std::optional<uint32_t> fill_rgb = helix::parse_hex_color(btn.hex_color);
    lv_obj_t* button = nullptr;
    if (is_swatch(btn)) {
        const char* attrs[] = {"index",     idx.c_str(),  "width", width,    "height",
                               height,      "flex_grow",  grow,    "radius", radius,
                               "disc_side", side.c_str(), nullptr};
        button = static_cast<lv_obj_t*>(lv_xml_create(container, "action_prompt_swatch", attrs));
        if (button) {
            helix::ui::apply_swatch_color(lv_obj_find_by_name(button, "color_swatch_disc"),
                                          *fill_rgb, "");
        }
    } else {
        const lv_color_t bg = fill_rgb ? lv_color_hex(*fill_rgb) : get_button_color(btn.color);
        const lv_color_t text =
            theme_manager_get_contrast_adjusted_text(theme_manager_get_color("text"), bg);
        const std::string bg_hex = fmt::format("0x{:06x}", lv_color_to_u32(bg) & 0xFFFFFF);
        const std::string text_hex = fmt::format("0x{:06x}", lv_color_to_u32(text) & 0xFFFFFF);
        const bool grid = kind == ButtonRowKind::Grid;
        const char* attrs[] = {
            "index", idx.c_str(), "width", width, "height", height, "flex_grow", grow, "pad_hor",
            pad_hor, "radius", radius, "bg_color", bg_hex.c_str(), "text_color", text_hex.c_str(),
            // A label wider than its grid cell ends in an ellipsis.
            "label_width", grid ? "100%" : "content", "long_mode", grid ? "dots" : "wrap",
            "text_align", grid ? "center" : "auto", nullptr};
        button = static_cast<lv_obj_t*>(lv_xml_create(container, "action_prompt_button", attrs));
        // The label is the printer's text: as a prop a leading '#' reads as a const.
        helix::ui::set_row_label_text(button, "prompt_button_label", btn.label.c_str());
    }
    if (!button) {
        spdlog::warn("[ActionPromptModal] Failed to build button '{}' from XML", btn.label);
        return;
    }
    // The way out of a prompt and a button the printer marks as dangerous act even on the
    // touch that stops a gliding list. A lane or color in that list does not.
    lv_obj_set_first_touch(button, btn.is_footer || btn.color == "error");
    created_buttons_.emplace_back(button);

    spdlog::debug("[ActionPromptModal] Created button: {} (gcode: {}, color: {})", btn.label,
                  btn.gcode.empty() ? "<none>" : btn.gcode,
                  !btn.hex_color.empty() ? btn.hex_color
                  : btn.color.empty()    ? std::string("primary")
                                         : btn.color);
}

lv_color_t PromptContent::get_button_color(const std::string& color_name) {
    // Map Klipper color hints to design tokens
    if (color_name == "primary" || color_name.empty()) {
        return theme_manager_get_color("primary");
    } else if (color_name == "secondary") {
        return theme_manager_get_color("secondary");
    } else if (color_name == "info") {
        return theme_manager_get_color("info");
    } else if (color_name == "warning") {
        return theme_manager_get_color("warning");
    } else if (color_name == "error") {
        return theme_manager_get_color("danger");
    }

    spdlog::debug("[ActionPromptModal] Unknown color '{}', using primary", color_name);
    return theme_manager_get_color("primary");
}

std::optional<std::string> PromptContent::gcode_of(lv_event_t* e, lv_obj_t* root) const {
    const auto index = helix::ui::event_user_int(e);
    lv_obj_t* button = lv_event_get_current_target_obj(e);
    bool inside = false;
    for (lv_obj_t* o = button; o && root; o = lv_obj_get_parent(o)) {
        if (o == root) {
            inside = true;
            break;
        }
    }
    if (!inside || !index || *index < 0 ||
        static_cast<size_t>(*index) >= prompt_data_.buttons.size()) {
        return std::nullopt;
    }
    return prompt_data_.buttons[*index].gcode;
}

void PromptContent::on_button_cb(lv_event_t* e) {
    if (auto* panel = OverlayBase::from_event<ActionPromptOverlay>(e)) {
        // A copy: choosing closes the panel, which frees the prompt.
        if (const auto gcode = panel->content().gcode_of(e, panel->get_root())) {
            SoundManager::instance().play("button_tap");
            panel->choose(*gcode);
        }
        return;
    }
    // The modal whose dialog holds the button; nullptr once it is closing, so a
    // click queued behind the close does nothing. from_event() falls back to the
    // top modal for a widget in no open modal, which a closed prompt's buttons
    // are until their deferred delete runs: gcode_of() refuses those.
    auto* modal = Modal::from_event<ActionPromptModal>(e);
    const auto gcode = modal ? modal->content().gcode_of(e, modal->dialog()) : std::nullopt;
    if (!gcode) {
        spdlog::debug("[ActionPrompt] Button click with no live prompt behind it");
        return;
    }
    SoundManager::instance().play("button_tap");
    modal->choose(*gcode);
}

// Panel

ActionPromptOverlay& get_action_prompt_overlay() {
    return lazy_global<ActionPromptOverlay>("ActionPromptOverlay");
}

void ActionPromptOverlay::init_subjects() {
    PromptContent::init_subjects();
}

void ActionPromptOverlay::register_callbacks() {
    register_xml_callbacks({{"action_prompt_button_cb", PromptContent::on_button_cb}});
}

lv_obj_t* ActionPromptOverlay::create(lv_obj_t* parent) {
    const char** attrs = severity_attrs(content_.data().severity);
    if (!create_overlay_from_xml(parent, xml_component(), attrs)) {
        return nullptr;
    }
    content_.build({overlay_root_, lv_obj_find_by_name(overlay_root_, "overlay_content"), false});
    return overlay_root_;
}

bool ActionPromptOverlay::show_prompt(const PromptData& data, const void* owner,
                                      PromptGcodeCallback gcode, PromptDismissCallback dismissed) {
    ensure_subjects();
    content_.load(data);
    owner_ = owner;
    gcode_callback_ = std::move(gcode);
    dismiss_callback_ = std::move(dismissed);
    return ask();
}

void ActionPromptOverlay::end_externally() {
    if (!is_open()) {
        return;
    }
    const PromptDismissCallback dismissed = dismiss_callback_;
    withdraw();
    if (dismissed) {
        dismissed(PromptCloseKind::External);
    }
}

void ActionPromptOverlay::withdraw_for(const void* owner) {
    if (owner == owner_) {
        withdraw();
    }
}

void ActionPromptOverlay::choose(const std::string& gcode) {
    if (!is_open()) {
        return;
    }
    // An empty gcode is a dismiss affordance: close, send nothing (#1172).
    bool sent = false;
    spdlog::info("[ActionPrompt] Button chosen, gcode: {}", gcode);
    if (!gcode.empty() && gcode_callback_) {
        gcode_callback_(gcode);
        sent = true;
    }
    answer();
    if (dismiss_callback_) {
        dismiss_callback_(sent ? PromptCloseKind::ButtonWithGcode
                               : PromptCloseKind::ButtonWithoutGcode);
    }
}

void ActionPromptOverlay::closed(bool left) {
    content_.release();
    if (left && dismiss_callback_) {
        dismiss_callback_(PromptCloseKind::UserDismiss);
    }
}

// Dialog

ActionPromptModal::ActionPromptModal() {
    PromptContent::init_subjects();
    spdlog::debug("[ActionPromptModal] Constructed");
}

ActionPromptModal::~ActionPromptModal() {
    // The panel's callbacks reach into the owner of this object. Modal's destructor
    // hides the dialog, which invalidates lifetime_.
    // Note: No spdlog here - logger may be destroyed before us during shutdown [L010]
    if (auto* panel = lazy_global_if_exists<ActionPromptOverlay>()) {
        panel->withdraw_for(this);
    }
}

void ActionPromptModal::set_gcode_callback(GcodeCallback callback) {
    gcode_callback_ = std::move(callback);
}

void ActionPromptModal::set_dismiss_callback(DismissCallback callback) {
    dismiss_callback_ = std::move(callback);
}

bool ActionPromptModal::present(bool& as_panel, const void* panel_owner) {
    as_panel = false;
    const bool other_dialog_up = ModalStack::instance().has_visible_untagged() ||
                                 !ModalStack::instance().top_visible_tag().empty();
    card_scrolls_ = false;
    if (!Modal::show(lv_screen_active(), severity_attrs(content_.data().severity))) {
        content_.release();
        return false;
    }
    if (!prompt_opens_as_panel(card_scrolls_, other_dialog_up)) {
        get_action_prompt_overlay().withdraw();
        return true;
    }
    // The card was built to be measured: it leaves without being drawn.
    as_panel = true;
    const PromptData data = content_.data();
    // DECLARATIVE_OK: a tree built only to be measured.
    lv_obj_set_hidden(backdrop(), true);
    hide();
    return get_action_prompt_overlay().show_prompt(data, panel_owner, gcode_callback_,
                                                   dismiss_callback_);
}

bool ActionPromptModal::show_prompt(lv_obj_t* /*parent*/, const PromptData& data) {
    hide();
    content_.load(data);
    // Presenting drains the update queue, which can free what @p data refers to.
    const std::string title = data.title;
    bool as_panel = false;
    if (!present(as_panel, this)) {
        return false;
    }
    spdlog::info("[ActionPromptModal] Shown as a {} with title: {}", as_panel ? "panel" : "dialog",
                 title);
    return true;
}

bool ActionPromptModal::show_owned_prompt(lv_obj_t* /*parent*/, const PromptData& data) {
    auto modal = std::make_unique<ActionPromptModal>();
    modal->content_.load(data);
    bool as_panel = false;
    // A failed show, or a panel, frees the modal, whose hold hands the diagram back.
    // Nobody owns a one-shot panel, so freeing the modal leaves it up.
    if (!modal->present(as_panel, nullptr)) {
        return false;
    }
    if (!as_panel) {
        lv_obj_t* backdrop = modal->backdrop();
        ModalStack::instance().assume_ownership(backdrop, std::move(modal));
    }
    return true;
}

void ActionPromptModal::close_prompt() {
    hide();
    get_action_prompt_overlay().withdraw_for(this);
}

lv_obj_t* ActionPromptModal::surface() const {
    if (dialog_) {
        return dialog_;
    }
    auto& panel = get_action_prompt_overlay();
    return panel.is_open() ? panel.get_root() : nullptr;
}

// Modal Hooks

void ActionPromptModal::on_show() {
    button_sent_gcode_ = false;
    card_scrolls_ = content_.build({dialog_, find_widget("dialog_body"), true});
}

void ActionPromptModal::on_hide() {
    content_.release();
    spdlog::debug("[ActionPromptModal] on_hide()");
    if (!dismiss_callback_) {
        return;
    }
    if (auto kind = close_kind(close_reason_, button_sent_gcode_)) {
        dismiss_callback_(*kind);
    }
}

void ActionPromptModal::choose(const std::string& gcode) {
    // An empty gcode is a dismiss affordance: close, send nothing (#1172).
    if (gcode.empty()) {
        spdlog::info("[ActionPromptModal] Dismiss button clicked (no gcode)");
        hide(ModalCloseReason::ButtonPress);
        return;
    }

    spdlog::info("[ActionPromptModal] Button clicked, gcode: {}", gcode);

    if (gcode_callback_) {
        gcode_callback_(gcode);
        button_sent_gcode_ = true;
    }

    hide(ModalCloseReason::ButtonPress);
}

// Failure reporting

void report_action_prompt_gcode_failure(const std::string& error_message) {
    // Same presentation as every other failed macro in the UI (ui_panel_controls,
    // ui_panel_filament). Main thread only: it shows a toast.
    //
    // Klipper's own wording is the useful part ("Extruder not hot enough"); the
    // generic string only stands in when the transport gave us nothing.
    const std::string detail =
        error_message.empty() ? std::string(lv_tr("Unknown error")) : error_message;
    NOTIFY_ERROR(lv_tr("Macro failed: {}"), detail);
}

} // namespace helix::ui
