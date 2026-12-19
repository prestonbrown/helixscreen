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
#include <vector>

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

FitMachine printer_with_nozzles(std::vector<double> mm) {
    FitMachine machine;
    machine.nozzle_diameters = std::move(mm);
    return machine;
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
    const auto found = external_job_nozzle_findings(printer_with_nozzle(0.4), std::nullopt,
                                                    metadata_sliced_for(0.6));
    REQUIRE(found.size() == 1);
    CHECK(found[0].kind == FitKind::NozzleMismatch);
    CHECK(found[0].value == Catch::Approx(0.6));
    CHECK(found[0].limit == Catch::Approx(0.4));
}

TEST_CASE("the same nozzle, within the check's tolerance, says nothing", "[external_nozzle]") {
    CHECK(external_job_nozzle_findings(printer_with_nozzle(0.4), std::nullopt,
                                       metadata_sliced_for(0.4))
              .empty());
    CHECK(external_job_nozzle_findings(printer_with_nozzle(0.4), std::nullopt,
                                       metadata_sliced_for(0.402))
              .empty());
}

TEST_CASE("an unknown nozzle on either side says nothing", "[external_nozzle]") {
    // The file states none.
    CHECK(external_job_nozzle_findings(printer_with_nozzle(0.4), std::nullopt,
                                       metadata_sliced_for(0.0))
              .empty());
    CHECK(
        external_job_nozzle_findings(printer_with_nozzle(0.4), std::nullopt, std::nullopt).empty());
    // The printer's config is not read yet.
    CHECK(
        external_job_nozzle_findings(std::nullopt, std::nullopt, metadata_sliced_for(0.6)).empty());
    // The printer reports no nozzle.
    CHECK(
        external_job_nozzle_findings(FitMachine{}, std::nullopt, metadata_sliced_for(0.6)).empty());
}

TEST_CASE("the plugin's record answers before Moonraker's metadata", "[external_nozzle]") {
    // The record says 0.6 where the metadata says 0.4: the record decides.
    const auto mismatch = external_job_nozzle_findings(
        printer_with_nozzle(0.4), record_sliced_for(0.6), metadata_sliced_for(0.4));
    REQUIRE(mismatch.size() == 1);
    CHECK(mismatch[0].value == Catch::Approx(0.6));

    // And the other way round: a record that fits hides a metadata that does not.
    CHECK(external_job_nozzle_findings(printer_with_nozzle(0.4), record_sliced_for(0.4),
                                       metadata_sliced_for(0.6))
              .empty());
}

TEST_CASE_METHOD(LVGLTestFixture, "the warning names both sizes and where the setting is",
                 "[external_nozzle]") {
    const auto found = external_job_nozzle_findings(printer_with_nozzle(0.4), std::nullopt,
                                                    metadata_sliced_for(0.6));
    REQUIRE(found.size() == 1);
    const std::string text = fit_nozzle_mismatch_text(found);
    CHECK(text == "Sliced for a 0.6 mm nozzle; the printer has 0.4 mm.\n\n"
                  "If a 0.6 mm nozzle is fitted, set it in Settings > Printing > Toolhead.");
}

TEST_CASE_METHOD(LVGLTestFixture, "the tool number is named only where the printer has several",
                 "[external_nozzle]") {
    // A toolchanger sliced for 0.6 on T0 and T1, fitted with 0.4 and 0.4.
    FitFile file;
    file.nozzle_diameters = {0.6, 0.6};
    const auto found =
        external_job_nozzle_findings(printer_with_nozzles({0.4, 0.4}), file, std::nullopt);
    REQUIRE(found.size() == 2);
    const std::string text = fit_nozzle_mismatch_text(found);
    CHECK(text.find("on T0") != std::string::npos);
    CHECK(text.find("on T1") != std::string::npos);
    // Every mismatched tool wants 0.6, so the second paragraph can say so.
    CHECK(text.find("If a 0.6 mm nozzle is fitted") != std::string::npos);
}

TEST_CASE_METHOD(LVGLTestFixture, "mismatched tools of different sizes get no size in the advice",
                 "[external_nozzle]") {
    FitFile file;
    file.nozzle_diameters = {0.6, 0.8};
    const auto found =
        external_job_nozzle_findings(printer_with_nozzles({0.4, 0.4}), file, std::nullopt);
    REQUIRE(found.size() == 2);
    const std::string text = fit_nozzle_mismatch_text(found);
    CHECK(text.find("If the nozzles are fitted as the file says") != std::string::npos);
    CHECK(text.find("If a 0.") == std::string::npos);
}
