// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/mock_printer.h"
#include "ams_backend_cfs.h"
#include "core/update_queue.h"
#include "moonraker_client_mock.h"
#include "test_helpers/cfs_test_access.h"
#include "test_helpers/mock_personas.h"

#include <string>

#include "../catch_amalgamated.hpp"

using helix::AmsAction;
using helix::AmsSystemInfo;

// The k2 mock answers a box script inside the same call that pushes its frames,
// so the status frame and the RPC answer reach the backend back to back. The
// backend applies frames on the main thread, so completion has to queue behind
// them and judge the toolhead switch the frame reported (#1761).
namespace {

/// The real CFS backend subscribed to the k2 mock, dispatching through the
/// real MoonrakerAPI path.
struct K2Cfs {
    helix::test::PersonaEnv env{"k2"};
    MockPrinter printer{MoonrakerClientMock::PrinterType::CREALITY_K2_PLUS};
    helix::printer::AmsBackendCfs backend{&printer.api, &printer.client};

    K2Cfs() {
        helix::CfsTestAccess::set_macro_variant_k2(backend);
        REQUIRE(backend.start().success());
        drain();
    }
    ~K2Cfs() {
        backend.stop();
        drain();
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    /// Run @p script as an @p intent action with the toolhead switch reading
    /// @p at_nozzle beforehand, and return where the action settled.
    AmsSystemInfo run(AmsAction intent, bool at_nozzle, std::string script) {
        helix::CfsTestAccess::set_filament_sensor(backend, /*seen=*/true, at_nozzle);
        helix::CfsTestAccess::force_phase_intent(backend, intent);
        REQUIRE(backend.get_system_info().filament_loaded == at_nozzle);
        REQUIRE(helix::CfsTestAccess::call_dispatch_action_script(backend, std::move(script))
                    .success());
        drain();
        return backend.get_system_info();
    }
};

} // namespace

TEST_CASE("A K2 CFS load or unload succeeds when the frame before its answer moved the filament",
          "[ams][cfs][mock][persona][k2][1761]") {
    using Cfs = helix::printer::AmsBackendCfs;
    constexpr auto kK2 = helix::printer::CfsMacroVariant::K2;
    struct Row {
        const char* name;
        AmsAction intent;
        bool loaded_before;
        std::string script;
    };
    const Row row = GENERATE_COPY(values<Row>({
        {"unload", AmsAction::UNLOADING, true, Cfs::unload_gcode(kK2)},
        {"load", AmsAction::LOADING, false, Cfs::load_gcode(0, kK2)},
    }));
    CAPTURE(row.name);
    K2Cfs k2;
    const auto info = k2.run(row.intent, row.loaded_before, row.script);
    CHECK(info.filament_loaded == !row.loaded_before);
    CHECK(info.operation_detail.empty());
    CHECK(info.action == AmsAction::IDLE);
}
