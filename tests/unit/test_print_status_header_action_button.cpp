// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_status_header_action_button.cpp
 * @brief The print-status header's Files button.
 *
 * The header carries one action: the round Files button (folder icon,
 * on_print_status_files) in its actions slot, which opens print select during
 * an active print, where starting a print stays blocked by
 * print_select_can_print (prestonbrown/helixscreen#1395). The tests drive the
 * real panel through every print state and require the button to stay visible
 * the whole way.
 */

#include "ui_nav_manager.h"
#include "ui_panel_print_status.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/widget_in_tree.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <lvgl.h>
#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::PrintJobState;
using helix::ui::UpdateQueue;

namespace {

/// Owns a real PrintStatusPanel built from production XML.
///
/// LVGLUITestFixture registers every production XML component and the event
/// callbacks, which is what lets lv_xml_create() resolve the whole
/// print_status_panel tree (header_bar, ui_card, the gcode viewer widget).
/// XMLTestFixture cannot: register_component() loads one file and
/// resolves no dependencies.
struct PrintStatusHeaderFixture : public LVGLUITestFixture {
    PrintStatusHeaderFixture() {
        panel_ = std::make_unique<PrintStatusPanel>(state(), nullptr);
        // Subjects before lv_xml_create(), or the panel's own bindings resolve
        // to nothing and the tree we assert on is not the production one.
        panel_->init_subjects();
        root_ = panel_->create(test_screen());
    }

    ~PrintStatusHeaderFixture() override {
        // Widgets first: the XML bindings observe subjects the panel owns, and
        // ~PrintStatusPanel calls deinit_subjects().
        if (root_ && helix::test::widget_in_tree(root_)) {
            lv_obj_delete(root_);
        }
        root_ = nullptr;
        UpdateQueue::instance().drain();
        panel_.reset();
        UpdateQueue::instance().drain();
    }

    /// The Files entry: the round button in the header's actions slot.
    lv_obj_t* files_button() const {
        if (!root_) {
            return nullptr;
        }
        lv_obj_t* header = lv_obj_find_by_name(root_, "overlay_header");
        return header ? lv_obj_find_by_name(header, "btn_files") : nullptr;
    }

    void set_print_state(PrintJobState s) {
        lv_subject_set_int(state().print_state().get_print_state_enum_subject(),
                           static_cast<int>(s));
        UpdateQueue::instance().drain();
        process_lvgl(10);
    }

    std::unique_ptr<PrintStatusPanel> panel_;
    lv_obj_t* root_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(PrintStatusHeaderFixture,
                 "PrintStatusPanel: the Files button stays visible and opens print select",
                 "[print_status][header_bar][1395]") {
    REQUIRE(root_ != nullptr);
    lv_obj_t* files = files_button();
    REQUIRE(files != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(files));

    // States are entered more than once, so a show/hide pair keyed on a transition
    // cannot pass by restoring on the way out.
    for (const PrintJobState s :
         {PrintJobState::STANDBY, PrintJobState::PRINTING, PrintJobState::PAUSED,
          PrintJobState::PRINTING, PrintJobState::COMPLETE, PrintJobState::STANDBY,
          PrintJobState::PRINTING, PrintJobState::CANCELLED, PrintJobState::ERROR}) {
        set_print_state(s);
        CAPTURE(static_cast<int>(s));
        CHECK_FALSE(lv_obj_is_hidden(files));
    }

    // The handler queues the switch: an LVGL event callback must not mutate the tree inline.
    NavigationManager::instance().set_active(PanelId::Home);
    lv_obj_send_event(files, LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(NavigationManager::instance().get_active() == PanelId::PrintSelect);
}
