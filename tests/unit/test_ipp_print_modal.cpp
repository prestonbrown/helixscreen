// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ipp_print_modal.cpp
 * @brief The IPP sheet-label modal names the configured sheet template.
 */

#include "../lvgl_ui_test_fixture.h"
#include "ipp_print_modal.h"
#include "label_printer_settings.h"
#include "sheet_label_layout.h"

#include <algorithm>
#include <string>

#include "../catch_amalgamated.hpp"

#if HELIX_HAS_LABEL_PRINTER

TEST_CASE_METHOD(LVGLUITestFixture, "IPP print modal shows the configured sheet template's name",
                 "[label][ipp_modal]") {
    const auto& templates = helix::label::get_sheet_templates();
    REQUIRE_FALSE(templates.empty());
    const int index =
        std::clamp(helix::LabelPrinterSettingsManager::instance().get_label_size_index(), 0,
                   static_cast<int>(templates.size()) - 1);

    helix::IppPrintModal modal;
    modal.show_for_spool(SpoolInfo{}, [](bool, const std::string&) {});
    REQUIRE(modal.dialog() != nullptr);

    lv_obj_t* name = lv_obj_find_by_name(modal.dialog(), "template_name");
    REQUIRE(name != nullptr);
    CHECK(std::string(lv_label_get_text(name)) == templates[static_cast<size_t>(index)].name);
    CHECK_FALSE(templates[static_cast<size_t>(index)].name.empty());

    modal.hide();
    process_lvgl(20);
}

#endif
