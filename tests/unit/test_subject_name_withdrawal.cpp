// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_subject_name_withdrawal.cpp
 * @brief Subject names must leave the XML scope when their owner is torn down.
 *
 * prestonbrown/helixscreen#1538: an object freed mid-process by
 * StaticPanelRegistry::destroy_all() that leaves its names in the global XML
 * subject scope makes the next lv_xml_create() that binds one install an
 * observer inside freed storage. Registration lives on SubjectManager (names
 * recorded at registration, withdrawn before deinit), and deinit_all() is
 * hardened against the silent variant where a subject was registered WITHOUT a
 * name while still published under one.
 */

#include "ui_spoolman_overlay.h"
#include "ui_wizard_language_chooser.h"

#include "../test_fixtures.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "subject_debug_registry.h"
#include "subject_managed_panel.h"

#include <lvgl/lvgl.h>

#include "../catch_amalgamated.hpp"

namespace helix::ui {
SpoolmanOverlay& get_spoolman_overlay();
} // namespace helix::ui

WizardLanguageChooserStep* get_wizard_language_chooser_step();

TEST_CASE_METHOD(XMLTestFixture,
                 "SubjectManager withdraws a nameless registration that is published anyway",
                 "[subject-scope][1538]") {
    constexpr const char* kName = "nameless_trap_probe";

    helix::Subject subject{};
    subject.init_int(0);

    // The silent variant: published under a name, handed to the manager
    // without it. The raw register plus the debug record model what a
    // previous caller left behind; the manager only sees the one-arg
    // registration.
    lv_xml_register_subject(nullptr, kName, &subject);
    SubjectDebugRegistry::instance().register_subject(&subject, kName, LV_SUBJECT_TYPE_INT,
                                                      __FILE__, __LINE__);

    {
        SubjectManager manager;
        manager.register_subject(&subject);
        manager.deinit_all();
    }

    // The withdrawal is what prevents the next lv_xml_create() from binding
    // freed storage; the debug registry must not answer for the pointer
    // either.
    CHECK(lv_xml_get_subject(nullptr, kName) == nullptr);
    CHECK(SubjectDebugRegistry::instance().lookup(&subject) == nullptr);
}
