// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// A job that ends after a box fault clears the error the stock firmware keeps
// latched, so the next print's runout re-arms the toolhead sensor (#2250).

#include "../helix_test_fixture.h"
#include "ams_backend_cfs.h"
#include "core/update_queue.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/cfs_test_access.h"
#include "test_helpers/cfs_test_fixtures.h"
#include "test_helpers/print_state_test_drivers.h"

#include <algorithm>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix::printer;
using namespace helix;
using helix::test::CfsLifecycleHelper;
using nlohmann::json;

namespace {

json useup_frame(int useup) {
    return helix::test::make_cfs_notification(helix::test::make_runout_box(useup));
}

long clears(const CfsLifecycleHelper& b) {
    return std::count(b.captured.begin(), b.captured.end(), std::string("BOX_ERROR_CLEAR"));
}

void drive(CfsLifecycleHelper& b, PrintJobState s) {
    helix::test::set_wire_state(b.state, s);
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

} // namespace

TEST_CASE("CFS job end: only a job that ended after a box fault clears it", "[ams][cfs][2250]") {
    using B = AmsBackendCfs;
    CHECK(B::job_end_clears_box_error(PrintState::Printing, PrintState::Cancelled, true));
    CHECK(B::job_end_clears_box_error(PrintState::Paused, PrintState::Cancelled, true));
    CHECK(B::job_end_clears_box_error(PrintState::Printing, PrintState::Complete, true));
    CHECK(B::job_end_clears_box_error(PrintState::Printing, PrintState::Error, true));
    // A cancel macro that resets print_stats straight to standby still ends the job.
    CHECK(B::job_end_clears_box_error(PrintState::Paused, PrintState::Idle, true));

    CHECK_FALSE(B::job_end_clears_box_error(PrintState::Printing, PrintState::Cancelled, false));
    CHECK_FALSE(B::job_end_clears_box_error(PrintState::Printing, PrintState::Paused, true));
    CHECK_FALSE(B::job_end_clears_box_error(PrintState::Idle, PrintState::Cancelled, true));
    CHECK_FALSE(B::job_end_clears_box_error(PrintState::Complete, PrintState::Idle, true));
}

TEST_CASE("CFS job end: a key8xx `!!` line is a box fault", "[ams][cfs][2250]") {
    CHECK(AmsBackendCfs::is_box_fault_line(R"(!! {"code":"key840","msg":"box state error"})"));
    CHECK(AmsBackendCfs::is_box_fault_line(R"(!! {"code":"key899","values":[1,"B"]})"));
    // A Klipper-layer code from the same table is not the box's.
    CHECK_FALSE(AmsBackendCfs::is_box_fault_line(R"(!! {"code":"key111","msg":"preheat"})"));
    CHECK_FALSE(AmsBackendCfs::is_box_fault_line(R"(// {"code":"key840","msg":"echo"})"));
    CHECK_FALSE(AmsBackendCfs::is_box_fault_line("!! Move out of range: 0.000 0.000 -5.000"));
}

TEST_CASE("CFS job end: a runout during a cancelled job clears the box error once",
          "[ams][cfs][2250]") {
    HelixTestFixture fixture;
    helix::test::StartedBackend<CfsLifecycleHelper> backend;
    drive(backend, PrintJobState::PRINTING);
    backend.fire_status(useup_frame(0));
    backend.fire_status(useup_frame(1));
    REQUIRE(clears(backend) == 0);

    drive(backend, PrintJobState::CANCELLED);
    CHECK(clears(backend) == 1);

    // The next job saw no fault, so its end sends nothing.
    drive(backend, PrintJobState::PRINTING);
    drive(backend, PrintJobState::COMPLETE);
    CHECK(clears(backend) == 1);
}

TEST_CASE("CFS job end: a job with no box fault sends no clear", "[ams][cfs][2250]") {
    HelixTestFixture fixture;
    helix::test::StartedBackend<CfsLifecycleHelper> backend;
    drive(backend, PrintJobState::PRINTING);
    backend.fire_status(useup_frame(0));
    drive(backend, PrintJobState::CANCELLED);
    CHECK(clears(backend) == 0);
}

TEST_CASE("CFS job end: a box fault code mid-print clears at completion", "[ams][cfs][2250]") {
    HelixTestFixture fixture;
    helix::test::StartedBackend<CfsLifecycleHelper> backend;
    drive(backend, PrintJobState::PRINTING);
    helix::ClassifyContext ctx;
    ctx.is_printing = true;
    (void)backend.classify_error(R"(!! {"code":"key840","msg":"box state error"})", ctx);
    drive(backend, PrintJobState::COMPLETE);
    CHECK(clears(backend) == 1);
}

TEST_CASE("CFS job end: the Fork dialect has no clear to send", "[ams][cfs][2250]") {
    HelixTestFixture fixture;
    helix::test::StartedBackend<CfsLifecycleHelper> backend;
    helix::CfsTestAccess::set_macro_variant_fork(backend);
    drive(backend, PrintJobState::PRINTING);
    backend.fire_status(useup_frame(0));
    backend.fire_status(useup_frame(1));
    drive(backend, PrintJobState::CANCELLED);
    CHECK(clears(backend) == 0);
}
