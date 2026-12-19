// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_external_print_nozzle_warning.cpp
 * @brief The nozzle-size question asked about a print another client started:
 *        which jobs get it, and what the file and the printer must say for it.
 *
 * Run with: ./build/bin/helix-tests "[external_nozzle]"
 */

#include "ui_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/modal_answer.h"
#include "app_globals.h"
#include "external_print_nozzle_warning.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_state.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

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

TEST_CASE_METHOD(LVGLUITestFixture, "the warning names both sizes and where the setting is",
                 "[external_nozzle]") {
    const auto found = external_job_nozzle_findings(printer_with_nozzle(0.4), std::nullopt,
                                                    metadata_sliced_for(0.6));
    REQUIRE(found.size() == 1);
    const std::string text = fit_nozzle_mismatch_text(found);
    CHECK(text == "Sliced for a 0.6 mm nozzle; the printer has 0.4 mm.\n\n"
                  "If a 0.6 mm nozzle is fitted, set it in Settings > Printing > Toolhead.");
}

TEST_CASE_METHOD(LVGLUITestFixture, "the tool number is named only where the printer has several",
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

TEST_CASE_METHOD(LVGLUITestFixture, "mismatched tools of different sizes get no size in the advice",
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

// The question itself: what each answer does to the running print.

namespace {

struct Quest : LVGLUITestFixture {
    int cancels = 0;
    RunningJob running;
    std::vector<FitFinding> mismatch;
    MoonrakerClientMock client;
    MoonrakerAPIMock api{client, get_printer_state()};
    std::unique_ptr<ExternalPrintNozzleWarning> warning;

    Quest() {
        FitFinding f;
        f.kind = FitKind::NozzleMismatch;
        f.value = 0.6;
        f.limit = 0.4;
        mismatch = {f};
        running.in_progress = true;
        running.filename = "part.gcode";
        running.elapsed_s = 0;
        get_printer_state().network_state().set_printer_connection_state_internal(
            static_cast<int>(ConnectionState::CONNECTED), "");
        PrinterDiscovery hw;
        hw.parse_fit_limits(
            nlohmann::json{{"extruder", {{"max_temp", 300.0}, {"nozzle_diameter", 0.4}}}});
        get_printer_state().set_hardware(hw);
        warning = std::make_unique<ExternalPrintNozzleWarning>(
            &api, [this] { ++cancels; }, [this] { return running; });
    }
    ~Quest() override {
        warning.reset();
        ModalStack::instance().clear();
        get_printer_state().set_hardware(PrinterDiscovery{});
        helix::ui::UpdateQueue::instance().drain();
    }
    bool open() const {
        return ModalStack::instance().top_dialog() != nullptr;
    }
    void drain() {
        helix::ui::UpdateQueue::instance().drain();
    }
};

} // namespace

TEST_CASE_METHOD(Quest, "the question's Cancel Print stops the job it was asked about",
                 "[external_nozzle]") {
    warning->ask("A", "part.gcode", mismatch);
    REQUIRE(open());
    helix::test::answer_top_modal("btn_primary");
    CHECK(cancels == 1);
    CHECK_FALSE(open());
}

TEST_CASE_METHOD(Quest, "Keep Printing and a dismissal cancel nothing", "[external_nozzle]") {
    warning->ask("A", "part.gcode", mismatch);
    helix::test::answer_top_modal("btn_secondary");
    CHECK(cancels == 0);
    CHECK_FALSE(open());

    warning->ask("A", "part.gcode", mismatch);
    REQUIRE(open());
    helix::test::dismiss_top_modal();
    CHECK(cancels == 0);
    CHECK_FALSE(open());
}

TEST_CASE_METHOD(Quest, "a finished job takes its question away", "[external_nozzle]") {
    warning->ask("A", "part.gcode", mismatch);
    REQUIRE(open());
    warning->on_job_finished("B"); // another job's end changes nothing
    CHECK(open());
    warning->on_job_finished("A");
    drain();
    CHECK_FALSE(open());
    CHECK(cancels == 0);
}

TEST_CASE_METHOD(Quest, "a lost connection closes the question; a later job is not cancelled by it",
                 "[external_nozzle]") {
    warning->ask("A", "part.gcode", mismatch);
    REQUIRE(open());
    get_printer_state().network_state().set_printer_connection_state_internal(
        static_cast<int>(ConnectionState::DISCONNECTED), "");
    drain();
    CHECK_FALSE(open());
    CHECK(cancels == 0);
}

TEST_CASE_METHOD(Quest, "Cancel Print refuses a different job that now runs", "[external_nozzle]") {
    SECTION("another file") {
        warning->ask("A", "part.gcode", mismatch);
        running.filename = "other.gcode";
        helix::test::answer_top_modal("btn_primary");
        CHECK(cancels == 0);
    }
    SECTION("the same file started again") {
        running.elapsed_s = 900;
        warning->ask("A", "part.gcode", mismatch);
        running.elapsed_s = 4; // a new run of the file: its clock is near zero
        helix::test::answer_top_modal("btn_primary");
        CHECK(cancels == 0);
    }
    SECTION("nothing runs any more") {
        warning->ask("A", "part.gcode", mismatch);
        running.in_progress = false;
        helix::test::answer_top_modal("btn_primary");
        CHECK(cancels == 0);
    }
    SECTION("a question with no file to compare") {
        warning->ask("A", "", mismatch);
        helix::test::answer_top_modal("btn_primary");
        CHECK(cancels == 0);
    }
}

TEST_CASE_METHOD(Quest, "a second job's question replaces the first and answers for itself",
                 "[external_nozzle]") {
    warning->ask("A", "part.gcode", mismatch);
    warning->ask("B", "second.gcode", mismatch);
    REQUIRE(open());
    running.filename = "part.gcode"; // A, not the job B asked about, is what runs
    helix::test::answer_top_modal("btn_primary");
    CHECK(cancels == 0);

    warning->ask("B", "second.gcode", mismatch);
    running.filename = "second.gcode";
    helix::test::answer_top_modal("btn_primary");
    CHECK(cancels == 1);
}

TEST_CASE_METHOD(Quest, "facts that arrive after their job is gone raise no question",
                 "[external_nozzle]") {
    FileMetadata metadata;
    metadata.nozzle_diameter = 0.6;
    // B is the job being asked about; A's late file read belongs to a job that ended.
    warning->ask("B", "second.gcode", mismatch);
    helix::test::answer_top_modal("btn_secondary");
    REQUIRE_FALSE(open());
    warning->on_facts("A", "part.gcode", std::nullopt, metadata);
    CHECK_FALSE(open());
    // The same facts for the live job do raise it.
    warning->on_facts("B", "second.gcode", std::nullopt, metadata);
    CHECK(open());
}

TEST_CASE("how long a question has stood open moves the job's expected age", "[external_nozzle]") {
    RunningJob job;
    job.in_progress = true;
    job.filename = "part.gcode";
    job.elapsed_s = 100;
    CHECK(same_job_still_running(job, "part.gcode", 100, 0));
    CHECK(same_job_still_running(job, "part.gcode", 70, 60)); // 70 + 60 = 130, within 30 of 100
    CHECK_FALSE(same_job_still_running(job, "part.gcode", 10, 20));
    CHECK_FALSE(same_job_still_running(job, "part.gcode", 100, 200));
}
