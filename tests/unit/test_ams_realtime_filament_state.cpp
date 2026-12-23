// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_realtime_filament_state.cpp
 * @brief Live per-slot filament state: the Snapmaker's answers and AmsState's per-slot subjects
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/backend_user_edit.h"
#include "ams_backend_mock.h"
#include "ams_backend_snapmaker.h"
#include "ams_state.h"
#include "ams_types.h"
#include "core/update_queue.h"

#include <functional>
#include <memory>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::printer;

using json = nlohmann::json;

namespace helix {

// Friend-class shim mirroring the one in test_ams_backend_snapmaker.cpp.
class SnapmakerRealtimeTestAccess {
  public:
    static void handle_status(AmsBackendSnapmaker& b, const json& n) {
        b.handle_status(n);
    }
};
} // namespace helix

namespace {
void drain() {
    helix::ui::UpdateQueue::instance().drain();
}

// One feeder's channel_state. The motion sensor reads filament throughout, as
// the firmware leaves it after an unload.
json channel(const char* extruder, const char* state) {
    return json{{"filament_feed left",
                 {{extruder, {{"filament_detected", true}, {"channel_state", state}}}}}};
}

// Head 0 active and loaded, slot 1 holding filament, slots 2 and 3 empty.
json head0_loaded() {
    json status = channel("extruder0", "load_finish");
    status["toolhead"] = {{"extruder", "extruder"}};
    status["print_task_config"] = {{"filament_exist", json::array({true, true, false, false})}};
    return status;
}
} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "An unloaded Snapmaker head clears while its sensor still reads",
                 "[ams][realtime][snapmaker]") {
    AmsBackendSnapmaker backend(nullptr, nullptr);
    SnapmakerRealtimeTestAccess::handle_status(backend, channel("extruder0", "load_finish"));
    SnapmakerRealtimeTestAccess::handle_status(backend, channel("extruder1", "load_finish"));
    REQUIRE(backend.slot_has_filament_at_toolhead(0));
    REQUIRE(backend.slot_has_filament_at_toolhead(1));

    SnapmakerRealtimeTestAccess::handle_status(backend, channel("extruder1", "unload_finish"));
    CHECK_FALSE(backend.slot_has_filament_at_toolhead(1));
    CHECK(backend.slot_has_filament_at_toolhead(0));
}

TEST_CASE_METHOD(LVGLTestFixture, "Lane, head and system subjects follow a load then an unload",
                 "[ams][realtime][reactive][unload]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    auto backend = std::make_unique<AmsBackendSnapmaker>(nullptr, nullptr);
    auto* backend_ptr = backend.get();
    ams.set_backend(std::move(backend));

    SnapmakerRealtimeTestAccess::handle_status(*backend_ptr, head0_loaded());
    ams.sync_from_backend();
    drain();

    CHECK(lv_subject_get_int(ams.get_filament_loaded_subject()) == 1);
    CHECK(lv_subject_get_int(ams.get_slot_toolhead_present_subject(0)) == 1);
    CHECK(lv_subject_get_int(ams.get_slot_active_loaded_subject(0)) == 1);
    CHECK(lv_subject_get_int(ams.get_slot_active_loaded_subject(1)) == 0);
    CHECK(lv_subject_get_int(ams.get_slot_active_loaded_subject(2)) == 0);
    CHECK(lv_subject_get_int(ams.get_slot_segment_subject(0)) ==
          static_cast<int>(backend_ptr->get_slot_filament_segment(0)));

    // The panel redraws a lane from its observer, so the change has to notify.
    int last_value = -1;
    lv_observer_t* obs = lv_subject_add_observer(
        ams.get_slot_active_loaded_subject(0),
        [](lv_observer_t* o, lv_subject_t* s) {
            *static_cast<int*>(lv_observer_get_user_data(o)) = lv_subject_get_int(s);
        },
        &last_value);
    REQUIRE(last_value == 1);
    const int version = lv_subject_get_int(ams.get_slots_version_subject());

    SnapmakerRealtimeTestAccess::handle_status(*backend_ptr, channel("extruder0", "unload_finish"));
    ams.sync_from_backend();
    drain();

    CHECK(lv_subject_get_int(ams.get_slots_version_subject()) > version);
    CHECK(last_value == 0);
    CHECK_FALSE(backend_ptr->is_filament_loaded());
    CHECK(lv_subject_get_int(ams.get_filament_loaded_subject()) == 0);
    CHECK(lv_subject_get_int(ams.get_slot_toolhead_present_subject(0)) == 0);
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        CHECK(lv_subject_get_int(ams.get_slot_active_loaded_subject(i)) == 0);
    }

    lv_observer_delete(obs);
    ams.clear_backends();
    ams.deinit_subjects();
}

TEST_CASE_METHOD(LVGLTestFixture, "AmsState publishes per-slot fill subject on sync",
                 "[ams][fill][ams_state]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);

    auto mock = AmsBackend::create_mock(4);
    auto* mock_ptr = static_cast<AmsBackendMock*>(mock.get());

    // slot 0: present, real weights 500/1000 → 50%.
    mock_ptr->force_slot_status(0, SlotStatus::AVAILABLE);
    SlotInfo s0;
    s0.slot_index = 0;
    s0.material = "PLA";
    s0.color_rgb = 0x00FF00;
    s0.remaining_weight_g = 500.0f;
    s0.total_weight_g = 1000.0f;
    helix::test::apply_edit(*mock_ptr, 0, s0);

    // slot 1: empty lane with NO recorded weight → 0. The weights are cleared
    // explicitly: a real weight now outranks the empty status (an absent tool on
    // a changer took its filament with it), so inheriting the mock's default
    // weights here would be testing the other branch by accident.
    SlotInfo s1;
    s1.slot_index = 1; // remaining/total stay -1 (unknown)
    helix::test::apply_edit(*mock_ptr, 1, s1);
    mock_ptr->force_slot_status(1, SlotStatus::EMPTY);

    // slot 2: present, metadata only (no usable weights) → full fallback.
    mock_ptr->force_slot_status(2, SlotStatus::AVAILABLE);
    SlotInfo s2;
    s2.slot_index = 2;
    s2.material = "PETG";
    s2.color_rgb = 0x0000FF;
    helix::test::apply_edit(*mock_ptr, 2, s2); // remaining/total stay -1 (unknown)

    // slot 3: present but zero metadata AND no weights → no data (-1).
    mock_ptr->force_slot_status(3, SlotStatus::AVAILABLE);
    SlotInfo s3;
    s3.slot_index = 3; // material empty, default color, weights -1
    helix::test::apply_edit(*mock_ptr, 3, s3);

    ams.set_backend(std::move(mock));
    ams.sync_from_backend();
    drain();

    CHECK(lv_subject_get_int(ams.get_slot_fill_subject(0)) == 50);
    CHECK(lv_subject_get_int(ams.get_slot_fill_subject(1)) == 0);
    CHECK(lv_subject_get_int(ams.get_slot_fill_subject(2)) == 100);
    CHECK(lv_subject_get_int(ams.get_slot_fill_subject(3)) == -1);

    ams.clear_backends();
    ams.deinit_subjects();
}

TEST_CASE_METHOD(LVGLTestFixture, "A slot event refreshes the fill subject without a full sync",
                 "[ams][fill][ams_state]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);

    auto mock = AmsBackend::create_mock(2);
    auto* mock_ptr = static_cast<AmsBackendMock*>(mock.get());
    mock_ptr->force_slot_status(0, SlotStatus::AVAILABLE);
    SlotInfo s0;
    s0.slot_index = 0;
    s0.material = "PLA";
    s0.color_rgb = 0x00FF00;
    s0.remaining_weight_g = 1000.0f;
    s0.total_weight_g = 1000.0f;
    helix::test::apply_edit(*mock_ptr, 0, s0);

    ams.set_backend(std::move(mock));
    ams.sync_from_backend();
    drain();
    REQUIRE(lv_subject_get_int(ams.get_slot_fill_subject(0)) == 100);
    const int version_before = lv_subject_get_int(ams.get_slots_version_subject());

    // The mock's slot write raises SLOT_CHANGED for this slot and nothing else,
    // so the drain below runs the single-slot update alone.
    s0.remaining_weight_g = 250.0f;
    helix::test::apply_edit(*mock_ptr, 0, s0);
    REQUIRE(mock_ptr->get_slot_info(0).remaining_weight_g == 250.0f);
    drain();

    CHECK(lv_subject_get_int(ams.get_slot_fill_subject(0)) == 25);
    // A fill change moves slots_version, as it does in a full sync.
    CHECK(lv_subject_get_int(ams.get_slots_version_subject()) > version_before);

    ams.clear_backends();
    ams.deinit_subjects();
}

// A CFS box reports 100 for a length it never measured and 255 for a failed probe (#1387).
TEST_CASE("SlotInfo remaining length and summary leave out the sentinel lengths",
          "[ams][ams_state][1387][remaining]") {
    SlotInfo s;
    CHECK(s.remaining_summary().empty());
    for (float length : {100.0f, 255.0f, 0.0f, -1.0f}) {
        CAPTURE(length);
        s.remaining_length_m = length;
        CHECK(s.remaining_length_display().empty());
    }
    s.remaining_length_m = 212.0f;
    CHECK(s.remaining_length_display() == "212m");
    CHECK(s.remaining_summary() == "212m");
    s.total_weight_g = 1000.0f;
    s.remaining_weight_g = 750.0f;
    CHECK(s.remaining_summary() == "75% \xC2\xB7 212m");
    s.remaining_length_m = 255.0f;
    CHECK(s.remaining_summary() == "75%");
    // Weight needs a known total, the loaded card's rule.
    s.total_weight_g = 0.0f;
    CHECK(s.remaining_summary().empty());
}

TEST_CASE_METHOD(LVGLTestFixture, "AmsState remaining subject carries measured length only",
                 "[ams][ams_state][1387][remaining]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);

    auto mock = AmsBackend::create_mock(2);
    auto* mock_ptr = static_cast<AmsBackendMock*>(mock.get());

    // slot 0: real measured length. The length is firmware-derived state, so
    // it is staged through force_slot_remaining - apply_user_edit does not copy
    // it (same discipline as status).
    mock_ptr->force_slot_status(0, SlotStatus::AVAILABLE);
    mock_ptr->force_slot_remaining(0, 42.0f);
    SlotInfo s0;
    s0.slot_index = 0;
    s0.material = "PLA";
    s0.color_rgb = 0x00FF00;
    helix::test::apply_edit(*mock_ptr, 0, s0);

    // slot 1: the failed-probe sentinel is not a measurement, and weight has
    // its own surfaces, so the slot shows nothing.
    mock_ptr->force_slot_status(1, SlotStatus::AVAILABLE);
    mock_ptr->force_slot_remaining(1, 255.0f);
    SlotInfo s1;
    s1.slot_index = 1;
    s1.material = "PLA";
    s1.color_rgb = 0xFF0000;
    s1.remaining_weight_g = 250.0f;
    helix::test::apply_edit(*mock_ptr, 1, s1);

    ams.set_backend(std::move(mock));
    ams.sync_from_backend();
    drain();

    CHECK(std::string(lv_subject_get_string(ams.get_slot_remaining_subject(0))) == "42m");
    CHECK(std::string(lv_subject_get_string(ams.get_slot_remaining_subject(1))).empty());

    ams.clear_backends();
    ams.deinit_subjects();
}

TEST_CASE_METHOD(LVGLTestFixture, "AMS loaded card takes the loaded slot's color and weight",
                 "[ams][realtime][opcard]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    auto mock = std::make_unique<AmsBackendMock>();
    auto* mock_ptr = mock.get();
    mock_ptr->set_operation_delay(10);
    ams.set_backend(std::move(mock));
    mock_ptr->start();

    auto edit = [&](int index, uint32_t color, float remaining) {
        auto slot = mock_ptr->get_slot_info(index);
        slot.color_rgb = color;
        slot.remaining_weight_g = remaining;
        slot.total_weight_g = 1000.0f;
        helix::test::apply_edit(*mock_ptr, index, slot);
    };
    // A different color and weight on each neighbor, so an off-by-one shows.
    edit(0, 0x111111, 900.0f);
    edit(1, 0x222222, 250.0f);
    edit(2, 0x333333, 700.0f);

    // The mock starts with slot 0 loaded, so wait on the operation thread.
    mock_ptr->load_filament(1);
    mock_ptr->wait_for_operation_thread();
    REQUIRE(mock_ptr->get_current_slot() == 1);
    ams.sync_from_backend();
    drain();
    CHECK(lv_subject_get_int(ams.get_current_color_subject()) == 0x222222);
    CHECK(lv_subject_get_int(ams.get_current_fill_pct_subject()) == 25);

    edit(1, 0x222222, 500.0f);
    ams.sync_from_backend();
    drain();
    CHECK(lv_subject_get_int(ams.get_current_fill_pct_subject()) == 50);

    mock_ptr->stop();
    ams.clear_backends();
    ams.deinit_subjects();
}

TEST_CASE_METHOD(LVGLTestFixture, "AmsState publishes per-slot error state and severity",
                 "[1527][ams][ams_state]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    auto backend = std::make_unique<AmsBackendMock>(4);
    auto* backend_ptr = backend.get();
    ams.set_backend(std::move(backend));

    auto sync = [&] {
        ams.sync_from_backend();
        drain();
    };
    auto check = [&](int slot, bool has_error, SlotError::Severity severity) {
        CAPTURE(slot);
        CHECK(lv_subject_get_int(ams.get_slot_has_error_subject(slot)) == (has_error ? 1 : 0));
        CHECK(lv_subject_get_int(ams.get_slot_error_severity_subject(slot)) ==
              static_cast<int>(severity));
    };

    backend_ptr->set_slot_error(0, SlotError{"lane jammed", SlotError::Severity::ERROR});
    sync();
    check(0, true, SlotError::Severity::ERROR);
    check(1, false, SlotError::Severity::INFO);

    backend_ptr->set_slot_error(0, std::nullopt);
    sync();
    check(0, false, SlotError::Severity::INFO);

    // A BLOCKED lane with no error object is an error all the same.
    backend_ptr->force_slot_status(0, SlotStatus::BLOCKED);
    sync();
    check(0, true, SlotError::Severity::ERROR);

    // The single-slot update publishes the same state.
    backend_ptr->set_slot_error(1, SlotError{"gate jam", SlotError::Severity::WARNING});
    ams.update_slot(1);
    drain();
    check(1, true, SlotError::Severity::WARNING);

    backend_ptr->set_slot_error(3, SlotError{"tail jam", SlotError::Severity::ERROR});
    sync();
    check(3, true, SlotError::Severity::ERROR);
    // The next backend has two slots: slot 3 clears.
    ams.set_backend(std::make_unique<AmsBackendMock>(2));
    sync();
    check(3, false, SlotError::Severity::INFO);

    ams.clear_backends();
    ams.deinit_subjects();
}

// deinit_subjects() frees the observers of every per-slot subject, so the
// token'd accessors must hand out a token that dies there, or an ObserverGuard
// removes a freed observer node on reset (#1700).
TEST_CASE_METHOD(LVGLTestFixture, "Per-slot token'd accessors hand out a token deinit kills",
                 "[ams][lifetime]") {
    auto& ams = AmsState::instance();

    using Accessor = std::function<lv_subject_t*(SubjectLifetime&)>;
    const std::vector<std::pair<const char*, Accessor>> accessors = {
        {"segment", [&](SubjectLifetime& lt) { return ams.get_slot_segment_subject(0, lt); }},
        {"toolhead_present",
         [&](SubjectLifetime& lt) { return ams.get_slot_toolhead_present_subject(0, lt); }},
        {"active_loaded",
         [&](SubjectLifetime& lt) { return ams.get_slot_active_loaded_subject(0, lt); }},
        {"color", [&](SubjectLifetime& lt) { return ams.get_slot_color_subject(0, lt); }},
        {"status", [&](SubjectLifetime& lt) { return ams.get_slot_status_subject(0, lt); }},
        {"fill", [&](SubjectLifetime& lt) { return ams.get_slot_fill_subject(0, lt); }},
        {"lane_state", [&](SubjectLifetime& lt) { return ams.get_slot_lane_state_subject(0, lt); }},
        {"has_error", [&](SubjectLifetime& lt) { return ams.get_slot_has_error_subject(0, lt); }},
        {"error_severity",
         [&](SubjectLifetime& lt) { return ams.get_slot_error_severity_subject(0, lt); }},
    };

    for (const auto& [name, get] : accessors) {
        INFO(name);
        ams.init_subjects(false);
        SubjectLifetime lt;
        REQUIRE(get(lt) != nullptr);
        REQUIRE(lt);
        REQUIRE(*lt);
        ams.deinit_subjects();
        CHECK_FALSE(*lt);
    }

    // No subject, no token.
    ams.init_subjects(false);
    SubjectLifetime lt = std::make_shared<bool>(true);
    CHECK(ams.get_slot_segment_subject(AmsState::kMaxSlots, lt) == nullptr);
    CHECK_FALSE(lt);
    lt = std::make_shared<bool>(true);
    CHECK(ams.get_slot_color_subject(AmsState::kMaxSlots, lt) == nullptr);
    CHECK_FALSE(lt);
    ams.deinit_subjects();
}
