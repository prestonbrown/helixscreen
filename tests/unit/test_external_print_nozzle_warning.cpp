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
#include "../test_helpers/mock_client_subclass.h"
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

TEST_CASE("an external job is a mismatch only when both nozzles are known and differ",
          "[external_nozzle]") {
    struct Row {
        const char* name;
        std::optional<FitMachine> printer;
        std::optional<FitFile> record;
        std::optional<FileMetadata> metadata;
        double mismatch; ///< the sliced size reported, 0 for no finding
    };
    const Row rows[] = {
        {"another nozzle", printer_with_nozzle(0.4), {}, metadata_sliced_for(0.6), 0.6},
        {"same nozzle", printer_with_nozzle(0.4), {}, metadata_sliced_for(0.4), 0},
        {"within tolerance", printer_with_nozzle(0.4), {}, metadata_sliced_for(0.402), 0},
        {"file states none", printer_with_nozzle(0.4), {}, metadata_sliced_for(0.0), 0},
        {"no metadata", printer_with_nozzle(0.4), {}, {}, 0},
        {"printer config not read", {}, {}, metadata_sliced_for(0.6), 0},
        {"printer reports none", FitMachine{}, {}, metadata_sliced_for(0.6), 0},
        // The plugin's record answers before Moonraker's metadata.
        {"record over metadata", printer_with_nozzle(0.4), record_sliced_for(0.6),
         metadata_sliced_for(0.4), 0.6},
        {"record that fits", printer_with_nozzle(0.4), record_sliced_for(0.4),
         metadata_sliced_for(0.6), 0},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto found = external_job_nozzle_findings(row.printer, row.record, row.metadata);
        REQUIRE(found.size() == (row.mismatch > 0 ? 1 : 0));
        if (row.mismatch > 0) {
            CHECK(found[0].kind == FitKind::NozzleMismatch);
            CHECK(found[0].value == Catch::Approx(row.mismatch));
            CHECK(found[0].limit == Catch::Approx(0.4));
        }
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "the warning names the sizes, the tools and where to set them",
                 "[external_nozzle]") {
    struct Row {
        std::vector<double> fitted;
        std::vector<double> sliced;
        std::vector<std::string> says;
        const char* never;
    };
    const Row rows[] = {
        {{0.4},
         {0.6},
         {"Sliced for a 0.6 mm nozzle; the printer has 0.4 mm.\n\n"
          "If a 0.6 mm nozzle is fitted, set it in Settings > Printing > Toolhead."},
         "on T0"},
        // Every mismatched tool wants 0.6, so the advice can say so.
        {{0.4, 0.4}, {0.6, 0.6}, {"on T0", "on T1", "If a 0.6 mm nozzle is fitted"}, nullptr},
        {{0.4, 0.4}, {0.6, 0.8}, {"If the nozzles are fitted as the file says"}, "If a 0."},
    };
    for (const Row& row : rows) {
        CAPTURE(row.sliced.back(), row.sliced.size());
        FitFile file;
        file.nozzle_diameters = row.sliced;
        const auto found = external_job_nozzle_findings(printer_with_nozzles(row.fitted), file, {});
        REQUIRE(found.size() == row.sliced.size());
        const std::string text = fit_nozzle_mismatch_text(found);
        for (const auto& part : row.says) {
            CHECK(text.find(part) != std::string::npos);
        }
        if (row.never) {
            CHECK(text.find(row.never) == std::string::npos);
        }
    }
}

// The question itself: what each answer does to the running print.

namespace {

/// Moonraker's job history as the question reads it: the newest job, or no answer.
class HistoryClient : public helix::testing::MockClientSubclass {
  public:
    using MockClientSubclass::MockClientSubclass;

    std::string newest_id = "A";
    std::string newest_status = "in_progress";
    bool history_fails = false;
    /// Keep the reply until release() so a tap can be followed by other events.
    bool hold = false;
    int history_calls = 0;

    helix::RequestId send_jsonrpc(
        const std::string& method, const nlohmann::json& params,
        helix::SharedCallback<void(const nlohmann::json&)> success_cb,
        helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms = 0,
        bool silent = false,
        std::optional<helix::rpc_error_policy::CallerIntent> intent = std::nullopt) override {
        if (method != "server.history.list") {
            return MoonrakerClientMock::send_jsonrpc(method, params, std::move(success_cb),
                                                     std::move(error_cb), timeout_ms, silent,
                                                     intent);
        }
        ++history_calls;
        auto reply = [this, success_cb, error_cb] {
            if (history_fails) {
                if (error_cb)
                    error_cb(MoonrakerError::unknown("no answer", "server.history.list"));
                return;
            }
            if (success_cb) {
                success_cb({{"result",
                             {{"count", 1},
                              {"jobs",
                               {{{"job_id", newest_id},
                                 {"filename", "part.gcode"},
                                 {"status", newest_status},
                                 {"start_time", 1.0}}}}}}});
            }
        };
        if (hold) {
            held_ = reply;
        } else {
            reply();
        }
        return 0;
    }
    void release() {
        auto reply = std::move(held_);
        held_ = nullptr;
        if (reply)
            reply();
    }

  private:
    std::function<void()> held_;
};

/// A print_stats frame as Klipper sends it.
void status(const char* state, const char* filename = "part.gcode") {
    get_printer_state().update_from_status(
        {{"print_stats", {{"state", state}, {"filename", filename}}}});
    helix::ui::UpdateQueue::instance().drain();
}

struct Quest : LVGLUITestFixture {
    int cancels = 0;
    std::vector<FitFinding> mismatch;
    helix::testing::ShutdownFirst<HistoryClient> client;
    MoonrakerAPIMock api{client, get_printer_state()};
    std::unique_ptr<ExternalPrintNozzleWarning> warning;

    Quest() {
        FitFinding f;
        f.kind = FitKind::NozzleMismatch;
        f.value = 0.6;
        f.limit = 0.4;
        mismatch = {f};
        get_printer_state().network_state().set_printer_connection_state_internal(
            static_cast<int>(ConnectionState::CONNECTED), "");
        PrinterDiscovery hw;
        hw.parse_fit_limits(
            nlohmann::json{{"extruder", {{"max_temp", 300.0}, {"nozzle_diameter", 0.4}}}});
        get_printer_state().set_hardware(hw);
        // The real print state decides whether a job runs; only the cancel is a stand-in.
        warning = std::make_unique<ExternalPrintNozzleWarning>(&api, [this] { ++cancels; });
        status("printing");
    }
    ~Quest() override {
        warning.reset();
        ModalStack::instance().clear();
        status("standby", "");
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
    drain();
    CHECK(client.history_calls == 1);
    CHECK(cancels == 1);
    CHECK_FALSE(open());
}

TEST_CASE_METHOD(Quest, "Keep Printing and a dismissal cancel nothing", "[external_nozzle]") {
    warning->ask("A", "part.gcode", mismatch);
    helix::test::answer_top_modal("btn_secondary");
    drain();
    CHECK(cancels == 0);
    CHECK_FALSE(open());

    warning->ask("A", "part.gcode", mismatch);
    REQUIRE(open());
    helix::test::dismiss_top_modal();
    drain();
    CHECK(cancels == 0);
    CHECK(client.history_calls == 0);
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

    // The printer comes back running a later job, and that job is asked about.
    get_printer_state().network_state().set_printer_connection_state_internal(
        static_cast<int>(ConnectionState::CONNECTED), "");
    client.newest_id = "B";
    warning->ask("B", "second.gcode", mismatch);
    REQUIRE(open());
    helix::test::answer_top_modal("btn_primary");
    drain();
    CHECK(cancels == 1);
}

TEST_CASE_METHOD(Quest,
                 "a tap whose history answer arrives after the connection dropped cancels nothing",
                 "[external_nozzle]") {
    warning->ask("A", "part.gcode", mismatch);
    client.hold = true;
    helix::test::answer_top_modal("btn_primary");
    drain();
    REQUIRE(client.history_calls == 1);
    get_printer_state().network_state().set_printer_connection_state_internal(
        static_cast<int>(ConnectionState::DISCONNECTED), "");
    drain();
    client.release();
    drain();
    CHECK(cancels == 0);
}

TEST_CASE_METHOD(Quest, "Cancel Print refuses when history does not name this job as running",
                 "[external_nozzle]") {
    SECTION("another job is the newest") {
        client.newest_id = "B";
    }
    SECTION("the job has already ended") {
        client.newest_status = "completed";
    }
    SECTION("history does not answer") {
        client.history_fails = true;
    }
    SECTION("nothing runs any more") {
        status("standby", "");
    }
    SECTION("the print has completed") {
        status("complete");
    }
    warning->ask("A", "part.gcode", mismatch);
    helix::test::answer_top_modal("btn_primary");
    drain();
    CHECK(cancels == 0);
}

TEST_CASE_METHOD(Quest, "Cancel Print works for a file the app rewrote and a late first status",
                 "[external_nozzle]") {
    SECTION("the printer runs a copy under another name") {
        status("printing", ".helix_print/ab12_part.gcode");
        warning->ask("A", "part.gcode", mismatch);
        helix::test::answer_top_modal("btn_primary");
        drain();
        CHECK(cancels == 1);
    }
    SECTION("the job's first status arrives after the question") {
        status("standby", "");
        warning->ask("A", "part.gcode", mismatch);
        REQUIRE(open());
        status("printing");
        helix::test::answer_top_modal("btn_primary");
        drain();
        CHECK(cancels == 1);
    }
}

TEST_CASE_METHOD(Quest, "a second job's question replaces the first and answers for itself",
                 "[external_nozzle]") {
    warning->ask("A", "part.gcode", mismatch);
    warning->ask("B", "second.gcode", mismatch);
    REQUIRE(open());
    client.newest_id = "A"; // A, not the job B asked about, is what history says runs
    helix::test::answer_top_modal("btn_primary");
    drain();
    CHECK(cancels == 0);

    warning->ask("B", "second.gcode", mismatch);
    client.newest_id = "B";
    helix::test::answer_top_modal("btn_primary");
    drain();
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
