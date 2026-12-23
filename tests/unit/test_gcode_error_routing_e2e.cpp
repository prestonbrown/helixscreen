// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The whole route for a recoverable fault: a `!!` line on a paused printer is classified by
// the active AMS backend and ends as a recovery modal on screen.

#include "ui_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/gcode_error_router_test_access.h"
#include "ams_backend_afc.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "gcode_error_router.h"
#include "lvgl/lvgl.h"
#include "moonraker_api.h"    // concrete MoonrakerAPI for upcast to its interface
#include "moonraker_client.h" // concrete MoonrakerClient for upcast to its interface
#include "printer_print_state.h"
#include "printer_state.h"
#include "recovery_modal_presenter.h"

#include <cstring>
#include <string>

#include "../catch_amalgamated.hpp"

namespace {

// First label in the subtree whose text contains `needle`, or nullptr.
const char* find_text_containing(lv_obj_t* node, const char* needle) {
    if (!node)
        return nullptr;
    if (lv_obj_check_type(node, &lv_label_class)) {
        const char* txt = lv_label_get_text(node);
        if (txt && std::strstr(txt, needle))
            return txt;
    }
    uint32_t n = lv_obj_get_child_count(node);
    for (uint32_t i = 0; i < n; ++i) {
        if (const char* hit = find_text_containing(lv_obj_get_child(node, i), needle))
            return hit;
    }
    return nullptr;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "AFC jam while paused drives the recovery modal to actually show",
                 "[error-center][routing][integration][ui_integration]") {
    get_printer_state().update_from_status(nlohmann::json{{"pause_resume", {{"is_paused", true}}}});
    REQUIRE(get_printer_state().is_paused());

    // The router asks the active AMS backend to classify the line.
    helix::AmsState::instance().set_backend(
        std::make_unique<helix::AmsBackendAfc>(api(), client()));
    struct BackendGuard {
        ~BackendGuard() {
            helix::AmsState::instance().set_backend(nullptr);
        }
    } backend_guard;

    helix::ui::RecoveryModalPresenter presenter(api());
    helix::GcodeErrorRouter router(api(), client(), presenter);
    REQUIRE_NOTHROW(GcodeErrorRouterTestAccess::process_line(
        router, "!! Toolhead runout detected by tool_end sensor — possible filament jam at "
                "the toolhead. Clear the jam and resume."));
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(50);

    REQUIRE(Modal::any_visible());
    lv_obj_t* screen = lv_screen_active();
    REQUIRE(screen != nullptr);
    REQUIRE(find_text_containing(screen, "Toolhead jam") != nullptr);
    lv_obj_t* err_icon = lv_obj_find_by_name(screen, "dialog_icon");
    REQUIRE(err_icon != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(err_icon));
    REQUIRE(find_text_containing(screen, lv_tr("Resume")) != nullptr);
    process_lvgl(20);
}
