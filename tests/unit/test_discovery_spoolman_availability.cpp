// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_discovery_spoolman_availability.cpp
 * @brief Discovery must not flap the Spoolman capability flag
 *
 * Rediscovery reruns on every notify_klippy_ready and reconnect. A falling edge
 * on the flag makes SpoolmanManager drop its poll timer and identity cache, and
 * nothing re-verifies afterwards, so the edges matter and not only the end state.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/failing_discovery_client.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "printer_capabilities_state.h"
#include "printer_state.h"

#include <algorithm>
#include <vector>

#include "../catch_amalgamated.hpp"

TEST_CASE_METHOD(LVGLTestFixture,
                 "Discovery drops Spoolman availability only when the component is gone",
                 "[discovery][spoolman]") {
    const bool present = GENERATE(true, false);
    CAPTURE(present);

    helix::testing::ShutdownFirst<helix::test::FailingDiscoveryClient> client;
    client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);
    client.set_mock_spoolman_enabled(present);

    // The flag lands through AsyncLifetimeGuard::defer(), a later tick.
    const auto drain = [] { helix::ui::UpdateQueue::instance().drain_until_empty(); };
    get_printer_state().init_subjects(false);
    get_printer_state().capabilities_state().set_spoolman_available(true);
    drain();
    REQUIRE(get_printer_state().is_spoolman_available());

    std::vector<int> values; // every value the subject takes, the current one first
    auto* subject =
        get_printer_state().capabilities_state().subject(helix::Capability::HasSpoolman);
    REQUIRE(subject != nullptr);
    lv_observer_t* obs = lv_subject_add_observer(
        subject,
        [](lv_observer_t* o, lv_subject_t* s) {
            static_cast<std::vector<int>*>(lv_observer_get_user_data(o))
                ->push_back(lv_subject_get_int(s));
        },
        &values);
    REQUIRE(obs != nullptr);

    client.discover([]() {});
    drain();

    CHECK(get_printer_state().is_spoolman_available() == present);
    if (present) {
        CHECK(std::find(values.begin(), values.end(), 0) == values.end());
    }
    lv_observer_delete(obs);
}
