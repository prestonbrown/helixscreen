// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_icon_picker.h"

#include "ui_callback_helpers.h"
#include "ui_event_safety.h"
#include "ui_fonts.h"
#include "ui_icon_codepoints.h"
#if HELIX_HAS_IMAGE_ICONS
#include "ui_icon_image.h"
#endif

#include <string>
#include <vector>

namespace helix::ui {

namespace {

/// What a grid carries: each cell and the icon it names (cell i names names[i]), and
/// what a tap does. The custom section's heading is a child but not a cell.
struct IconGrid {
    std::vector<std::string> names;
    std::vector<lv_obj_t*> cells;
    std::function<void(const char*)> on_pick;
};

#if HELIX_HAS_IMAGE_ICONS
std::function<std::vector<std::string>()>& custom_provider() {
    static auto* p = new std::function<std::vector<std::string>()>();
    return *p;
}
#endif

/// One cell naming @p name. A name with no codepoint (a custom icon) draws through its
/// image glyph font sized from the cells' 24 px face, as a tile would draw it.
void add_cell(lv_obj_t* grid, IconGrid* d, const std::string& name, std::string_view selected) {
    const std::string index = std::to_string(d->names.size());
    const char* glyph = icon::lookup_codepoint(name.c_str());
    const lv_font_t* image_font = nullptr;
#if HELIX_HAS_IMAGE_ICONS
    if (!glyph) {
        const icon::ImageIconGlyph image = icon::image_icon_glyph(name.c_str(), &mdi_icons_24);
        image_font = image.font;
        glyph = image.text;
    }
#endif
    const char* attrs[] = {"index",    index.c_str(),
                           "glyph",    glyph ? glyph : "",
                           "selected", selected == name ? "true" : "false",
                           nullptr};
    auto* cell = static_cast<lv_obj_t*>(lv_xml_create(grid, "icon_picker_cell", attrs));
    if (!cell) {
        return;
    }
    if (image_font) {
        // DECLARATIVE_OK: the face is a font built at runtime from the user's picture.
        if (lv_obj_t* face = lv_obj_find_by_name(cell, "glyph")) {
            lv_obj_set_style_text_font(face, image_font, LV_PART_MAIN);
        }
    }
    d->names.push_back(name);
    d->cells.push_back(cell);
}

IconGrid* grid_data(lv_obj_t* grid) {
    return grid ? static_cast<IconGrid*>(lv_obj_get_user_data(grid)) : nullptr;
}

void cell_clicked(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[IconPicker] cell_clicked");
    auto* d = grid_data(lv_obj_get_parent(lv_event_get_current_target_obj(e)));
    const auto index = event_user_int(e);
    if (d && d->on_pick && index && *index >= 0 && static_cast<size_t>(*index) < d->names.size()) {
        d->on_pick(d->names[*index].c_str());
    }
    LVGL_SAFE_EVENT_CB_END();
}

/// The grid's lookup record, made on first use. The DELETE hook owns the
/// allocation through its own user_data. The grid's user_data slot is only the
/// lookup the click and refresh paths use, and a closing modal nulls every slot
/// in its tree to stop dispatch.
IconGrid* ensure_grid_data(lv_obj_t* grid) {
    if (auto* d = grid_data(grid)) {
        return d;
    }
    auto* d = new IconGrid{};
    lv_obj_set_user_data(grid, d);
    lv_obj_add_event_cb(
        grid,
        [](lv_event_t* e) {
            lv_obj_set_user_data(lv_event_get_current_target_obj(e), nullptr);
            delete static_cast<IconGrid*>(lv_event_get_user_data(e));
        },
        LV_EVENT_DELETE, d);
    return d;
}

} // namespace

void populate_icon_grid(lv_obj_t* grid, const char* const* icons, size_t count,
                        std::string_view selected, std::function<void(const char*)> on_pick) {
    if (!grid) {
        return;
    }
    lv_xml_register_event_cb(nullptr, "icon_picker_cell_cb", cell_clicked);
    IconGrid* d = ensure_grid_data(grid);
    d->on_pick = std::move(on_pick);
    // A grid cleaned for a refill starts the list over.
    if (lv_obj_get_child_count(grid) == 0) {
        d->names.clear();
        d->cells.clear();
    }
    for (size_t i = 0; i < count; ++i) {
        add_cell(grid, d, icons[i], selected);
    }
#if HELIX_HAS_IMAGE_ICONS
    if (!custom_provider()) {
        return;
    }
    const std::vector<std::string> custom = custom_provider()();
    const char* heading_attrs[] = {"hide_hint", custom.empty() ? "false" : "true", nullptr};
    lv_xml_create(grid, "icon_picker_custom_heading", heading_attrs);
    for (const std::string& name : custom) {
        add_cell(grid, d, name, selected);
    }
#endif
}

void set_custom_icon_provider(std::function<std::vector<std::string>()> provider) {
#if HELIX_HAS_IMAGE_ICONS
    custom_provider() = std::move(provider);
#else
    (void)provider;
#endif
}

void refresh_icon_grid(lv_obj_t* grid, std::string_view selected) {
    const IconGrid* d = grid_data(grid);
    if (!d) {
        return;
    }
    for (size_t i = 0; i < d->cells.size(); ++i) {
        lv_obj_set_state(d->cells[i], LV_STATE_CHECKED, d->names[i] == selected);
    }
}

} // namespace helix::ui
