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

TEST_CASE("CFS job end: a box fault is cleared once, when its job ends", "[ams][cfs][2250]") {
    enum class Fault { None, Runout, Code };
    struct Row {
        const char* name;
        bool fork; // the Fork dialect has no clear to send
        Fault fault;
        PrintJobState end;
        long clears;
    };
    const Row row =
        GENERATE(Row{"runout, cancelled", false, Fault::Runout, PrintJobState::CANCELLED, 1},
                 Row{"no fault", false, Fault::None, PrintJobState::CANCELLED, 0},
                 Row{"fault code, completed", false, Fault::Code, PrintJobState::COMPLETE, 1},
                 Row{"Fork runout", true, Fault::Runout, PrintJobState::CANCELLED, 0});
    INFO(row.name);

    HelixTestFixture fixture;
    helix::test::StartedBackend<CfsLifecycleHelper> backend;
    if (row.fork) {
        helix::CfsTestAccess::set_macro_variant_fork(backend);
    }
    drive(backend, PrintJobState::PRINTING);
    if (row.fault == Fault::Code) {
        helix::ClassifyContext ctx;
        ctx.is_printing = true;
        (void)backend.classify_error(R"(!! {"code":"key840","msg":"box state error"})", ctx);
    } else {
        backend.fire_status(useup_frame(0));
        if (row.fault == Fault::Runout) {
            backend.fire_status(useup_frame(1));
        }
    }
    REQUIRE(clears(backend) == 0);

    drive(backend, row.end);
    CHECK(clears(backend) == row.clears);
    // The next job owes nothing.
    drive(backend, PrintJobState::PRINTING);
    drive(backend, PrintJobState::COMPLETE);
    CHECK(clears(backend) == row.clears);
}
