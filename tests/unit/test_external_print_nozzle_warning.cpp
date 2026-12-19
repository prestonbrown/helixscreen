// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_external_print_nozzle_warning.cpp
 * @brief The nozzle-size question asked about a print another client started:
 *        which jobs get it, and what the file and the printer must say for it.
 *
 * Run with: ./build/bin/helix-tests "[external_nozzle]"
 */

#include "../lvgl_test_fixture.h"
#include "external_print_nozzle_warning.h"

#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

FitMachine printer_with_nozzle(double mm) {
    FitMachine machine;
    machine.nozzle_diameters = {mm};
    return machine;
}

FileMetadata metadata_sliced_for(double mm) {
    FileMetadata metadata;
    metadata.nozzle_diameter = mm;
    return metadata;
}

FitFile record_sliced_for(double mm) {
    FitFile record;
    record.nozzle_diameters = {mm};
    return record;
}

} // namespace

TEST_CASE("only a job this screen did not start, and not yet asked about, gets the question",
          "[external_nozzle]") {
    CHECK(should_ask_about_external_job(false, "00A1", ""));
    CHECK(should_ask_about_external_job(false, "00A2", "00A1"));
    CHECK_FALSE(should_ask_about_external_job(true, "00A1", ""));
    CHECK_FALSE(should_ask_about_external_job(false, "00A1", "00A1"));
    CHECK_FALSE(should_ask_about_external_job(false, "", ""));
}

TEST_CASE("a file sliced for another nozzle than the printer's is a mismatch",
          "[external_nozzle]") {
    const auto finding = external_job_nozzle_finding(printer_with_nozzle(0.4), std::nullopt,
                                                     metadata_sliced_for(0.6));
    REQUIRE(finding.has_value());
    CHECK(finding->kind == FitKind::NozzleMismatch);
    CHECK(finding->value == Catch::Approx(0.6));
    CHECK(finding->limit == Catch::Approx(0.4));
}

TEST_CASE("the same nozzle, within the check's tolerance, says nothing", "[external_nozzle]") {
    CHECK_FALSE(external_job_nozzle_finding(printer_with_nozzle(0.4), std::nullopt,
                                            metadata_sliced_for(0.4)));
    CHECK_FALSE(external_job_nozzle_finding(printer_with_nozzle(0.4), std::nullopt,
                                            metadata_sliced_for(0.402)));
}

TEST_CASE("an unknown nozzle on either side says nothing", "[external_nozzle]") {
    // The file states none.
    CHECK_FALSE(external_job_nozzle_finding(printer_with_nozzle(0.4), std::nullopt,
                                            metadata_sliced_for(0.0)));
    CHECK_FALSE(external_job_nozzle_finding(printer_with_nozzle(0.4), std::nullopt, std::nullopt));
    // The printer's config is not read yet.
    CHECK_FALSE(external_job_nozzle_finding(std::nullopt, std::nullopt, metadata_sliced_for(0.6)));
    // The printer reports no nozzle.
    CHECK_FALSE(external_job_nozzle_finding(FitMachine{}, std::nullopt, metadata_sliced_for(0.6)));
}

TEST_CASE("the plugin's record answers before Moonraker's metadata", "[external_nozzle]") {
    // The record says 0.6 where the metadata says 0.4: the record decides.
    const auto mismatch = external_job_nozzle_finding(
        printer_with_nozzle(0.4), record_sliced_for(0.6), metadata_sliced_for(0.4));
    REQUIRE(mismatch.has_value());
    CHECK(mismatch->value == Catch::Approx(0.6));

    // And the other way round: a record that fits hides a metadata that does not.
    CHECK_FALSE(external_job_nozzle_finding(printer_with_nozzle(0.4), record_sliced_for(0.4),
                                            metadata_sliced_for(0.6)));
}

TEST_CASE_METHOD(LVGLTestFixture, "the warning names both sizes and where the setting is",
                 "[external_nozzle]") {
    const auto finding = external_job_nozzle_finding(printer_with_nozzle(0.4), std::nullopt,
                                                     metadata_sliced_for(0.6));
    REQUIRE(finding.has_value());
    const std::string text = fit_nozzle_mismatch_text(*finding);
    CHECK(text.find("0.6 mm") != std::string::npos);
    CHECK(text.find("0.4 mm") != std::string::npos);
    CHECK(text.find("Settings > Printing > Toolhead") != std::string::npos);
}
