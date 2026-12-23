// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The hardware validation subjects: what a verdict publishes to the Settings panel.

#include "../test_helpers/fresh_printer_state.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/subject_notifications.h"
#include "hardware_validator.h"
#include "printer_hardware_validation_state.h"
#include "printer_state.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

int json_number(const char* subject) {
    return lv_subject_get_int(lv_xml_get_subject(nullptr, subject));
}

std::string text(const char* subject) {
    return lv_subject_get_string(lv_xml_get_subject(nullptr, subject));
}

HardwareValidationResult verdict(int critical, int missing, int fresh) {
    HardwareValidationResult r;
    for (int i = 0; i < critical; ++i) {
        r.critical_missing.push_back(
            HardwareIssue::critical("heater" + std::to_string(i), HardwareType::HEATER, "Missing"));
    }
    for (int i = 0; i < missing; ++i) {
        r.expected_missing.push_back(
            HardwareIssue::warning("sensor" + std::to_string(i), HardwareType::SENSOR, "Missing"));
    }
    for (int i = 0; i < fresh; ++i) {
        r.newly_discovered.push_back(
            HardwareIssue::info("fan" + std::to_string(i), HardwareType::FAN, "New"));
    }
    return r;
}

} // namespace

TEST_CASE_METHOD(FreshRegisteredPrinterState,
                 "a hardware verdict publishes its counts, badge and wording",
                 "[characterization][hardware-validation]") {
    constexpr int kInfo = static_cast<int>(HardwareStatusLevel::INFO);
    const struct {
        int critical, missing, fresh, level;
        const char *title, *detail, *label;
    } rows[] = {
        {0, 0, 0, 0, "All Healthy", "All configured hardware detected", "No Hardware Issues"},
        {2, 0, 0, 2, "2 Issues Detected", "2 critical", "2 Hardware Issues"},
        {0, 1, 0, 1, "1 Issue Detected", "1 missing", "1 Hardware Issue"},
        // New hardware is no issue: the headline counts it as new items.
        {0, 0, 3, kInfo, "3 new items", "Nothing is missing", "3 new items"},
        {1, 2, 1, 2, "4 Issues Detected", "1 critical, 2 missing, 1 new", "4 Hardware Issues"},
        {1, 0, 1, 2, "2 Issues Detected", "1 critical, 1 new", "2 Hardware Issues"},
    };
    auto& validation = state.hardware_validation_state();
    for (const auto& row : rows) {
        INFO(row.critical << " critical, " << row.missing << " missing, " << row.fresh << " new");
        validation.set_hardware_validation_result(verdict(row.critical, row.missing, row.fresh));
        CHECK(json_number("hardware_critical_count") == row.critical);
        CHECK(json_number("hardware_warning_count") == row.missing);
        CHECK(json_number("hardware_info_count") == row.fresh);
        CHECK(json_number("hardware_status_level") == row.level);
        CHECK(text("hardware_status_title") == row.title);
        CHECK(text("hardware_status_detail") == row.detail);
        CHECK(text("hardware_issues_label") == row.label);
        CHECK(validation.has_hardware_issues() == (row.critical + row.missing + row.fresh > 0));
        CHECK(validation.get_hardware_validation_result().expected_missing.size() ==
              static_cast<size_t>(row.missing));
    }
}

TEST_CASE_METHOD(FreshRegisteredPrinterState, "a new hardware verdict repaints both status labels",
                 "[characterization][hardware-validation]") {
    SubjectNotifications title(lv_xml_get_subject(nullptr, "hardware_status_title"));
    SubjectNotifications detail(lv_xml_get_subject(nullptr, "hardware_status_detail"));
    state.hardware_validation_state().set_hardware_validation_result(verdict(1, 0, 0));
    CHECK(title.count == 1);
    CHECK(detail.count == 1);
}

TEST_CASE_METHOD(FreshRegisteredPrinterState,
                 "hardware validation subjects come back clean from a reset cycle",
                 "[characterization][hardware-validation]") {
    state.hardware_validation_state().set_hardware_validation_result(verdict(1, 0, 0));
    PrinterStateTestAccess::reset(state);
    state.init_subjects(true);

    CHECK_FALSE(state.hardware_validation_state().has_hardware_issues());
    CHECK(json_number("hardware_status_level") == 0);
    CHECK(json_number("hardware_critical_count") == 0);
    CHECK(text("hardware_status_title") == "Healthy");
    CHECK(text("hardware_issues_label") == "No Hardware Issues");
}
