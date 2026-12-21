// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "files_widget.h"

#include "ui_event_safety.h"
#include "ui_nav.h"
#include "ui_panel_print_select.h"

#include "app_globals.h"
#include "panel_widget_registry.h"

#include <spdlog/spdlog.h>

namespace helix {

void register_files_widget() {
    register_widget_factory("files", [](const std::string& instance_id) {
        return std::make_unique<FilesWidget>(instance_id);
    });

    lv_xml_register_event_cb(nullptr, "files_tile_clicked_cb", FilesWidget::clicked_cb);
}

void open_print_files() {
    if (jump_to_full_page(kFilesFunction)) {
        return;
    }
    helix::nav::set_active(PanelId::PrintSelect);
}

FilesWidget::FilesWidget(const std::string& instance_id)
    : FullPageTileWidget(instance_id, TileSizing::Content{"", "", "Files", false}, kFilesFunction,
                         []() -> FullPageContent& {
                             return *get_print_select_panel(get_printer_state(),
                                                            get_moonraker_api());
                         }) {}

void FilesWidget::handle_click() {
    if (showing_full_page()) {
        return;
    }
    spdlog::info("[FilesWidget] Files tile clicked - opening print files");
    open_print_files();
}

void FilesWidget::clicked_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[FilesWidget] clicked_cb");
    auto* self = panel_widget_from_event<FilesWidget>(e);
    if (self) {
        self->record_interaction();
        self->handle_click();
    }
    LVGL_SAFE_EVENT_CB_END();
}

} // namespace helix
