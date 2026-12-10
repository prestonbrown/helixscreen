// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_print_render_view.h"

#include "active_print_render.h"
#include "core/observer_factory.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_parser.h"
#include "helix-xml/src/xml/lv_xml_widget.h"
#include "helix-xml/src/xml/parsers/lv_xml_obj_parser.h"
#include "lvgl/lvgl.h"

#include <spdlog/spdlog.h>

namespace helix::ui {

namespace {

struct PrintRenderViewData {
    ObserverGuard version_observer;
};

void draw_cb(lv_event_t* e) {
    lv_obj_t* obj = lv_event_get_target_obj(e);
    lv_layer_t* layer = lv_event_get_layer(e);
    if (!layer) {
        return;
    }
    lv_area_t view;
    lv_obj_get_coords(obj, &view);
    lv_area_t frame;
    lv_obj_get_content_coords(obj, &frame);
    ActivePrintRender::instance().draw(layer, view, frame);
}

void delete_cb(lv_event_t* e) {
    lv_obj_t* obj = lv_event_get_target_obj(e);
    ActivePrintRender::instance().remove_view();
    delete static_cast<PrintRenderViewData*>(lv_obj_get_user_data(obj));
    lv_obj_set_user_data(obj, nullptr);
}

void* xml_create(lv_xml_parser_state_t* state, const char** /*attrs*/) {
    auto* parent = static_cast<lv_obj_t*>(lv_xml_state_get_parent(state));
    lv_obj_t* obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_scrollable(obj, false);
    lv_obj_set_clickable(obj, false);
    auto* data = new PrintRenderViewData{};
    lv_obj_set_user_data(obj, data);

    // DECLARATIVE_OK: a custom widget's own draw and teardown hooks.
    lv_obj_add_event_cb(obj, draw_cb, LV_EVENT_DRAW_MAIN, nullptr);
    lv_obj_add_event_cb(obj, delete_cb, LV_EVENT_DELETE, nullptr);

    auto& render = ActivePrintRender::instance();
    render.add_view();
    if (render.subjects_initialized()) {
        // The frame is read at draw time, so a new frame only needs a redraw.
        data->version_observer = observe<int>(
            render.version_subject(), obj, [](lv_obj_t* self, int) { lv_obj_invalidate(self); },
            render.subjects_lifetime(), Dispatch::Immediate);
    }
    return obj;
}

void xml_apply(lv_xml_parser_state_t* state, const char** attrs) {
    lv_xml_obj_apply(state, attrs);
}

} // namespace

void register_print_render_view_widget() {
    lv_xml_register_widget("print_render_view", xml_create, xml_apply);
    spdlog::trace("[PrintRenderView] Registered <print_render_view> widget");
}

} // namespace helix::ui
