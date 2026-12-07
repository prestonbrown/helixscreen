// SPDX-License-Identifier: GPL-3.0-or-later

// The session event's feature list names what the printer can do. A feature
// read through a subject looked up by its XML name goes missing whenever the
// subjects were initialized without XML registration, which tests and hosts
// without panels do.

#include "../fake_moonraker_client.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/scoped_moonraker_client.h"
#include "../test_helpers/telemetry_test_fixture.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "helix/xml/scoped_subject_registry.h"
#include "printer_capabilities_state.h"
#include "printer_state.h"
#include "system/telemetry_manager.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Session event: the spoolman feature follows the capability when no XML name "
                 "resolves",
                 "[telemetry][session]") {
    lv_init_safe();
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    // A client is what makes the event carry a feature list at all.
    helix::test::FakeMoonrakerClient client;
    ScopedMoonrakerClient installed(&client);
    auto& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    // No name is registered for the capability's subject, and none is left over.
    helix::xml::unregister_subject_in_current_scope("printer_has_spoolman");

    const auto session_lists_spoolman = [&tm] {
        tm.clear_queue();
        tm.record_session();
        const auto events = tm.get_queue_snapshot();
        REQUIRE(events.size() == 1);
        REQUIRE(events[0]["features"].is_array());
        for (const auto& feature : events[0]["features"]) {
            if (feature == "spoolman") {
                return true;
            }
        }
        return false;
    };

    state.capabilities_state().set_spoolman_available(true);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(state.is_spoolman_available());
    CHECK(session_lists_spoolman());

    state.capabilities_state().set_spoolman_available(false);
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(session_lists_spoolman());

    PrinterStateTestAccess::reset(state);
}
