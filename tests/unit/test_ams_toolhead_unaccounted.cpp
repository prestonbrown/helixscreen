// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// toolhead_filament_unaccounted() per backend: filament at the toolhead that no lane or
// gate claims. It feeds the print-start gate and the unclaimed-toolhead prompt.

#include "ui_unclaimed_toolhead_modal.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/ams_state_test_access.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_afc.h"
#include "ams_backend_cfs.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"
#include "ams_unclaimed_toolhead.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "notice.h"
#include "printer_state.h"
#include "test_helpers/ad5x_ifs_test_access.h"
#include "test_helpers/afc_test_access.h"
#include "test_helpers/cfs_test_access.h"
#include "test_helpers/registered_backend.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;

namespace helix {

// Not in an anonymous namespace: ams_backend_afc.h names ::AfcHelper as a friend.
class AfcHelper : public AmsBackendAfc {
  public:
    AfcHelper() : AmsBackendAfc(nullptr, nullptr) {
        AfcTestAccess::initialize_slots(
            *this, std::vector<std::string>{"lane1", "lane2", "lane3", "lane4"});
    }
    void feed(const json& params) {
        handle_status_update(json{{"params", json::array({params, 0.0})}});
    }
    void feed_extruder(const std::string& lane_loaded, bool tool_start, bool tool_end) {
        json ext{{"tool_start_status", tool_start}, {"tool_end_status", tool_end}};
        if (!lane_loaded.empty())
            ext["lane_loaded"] = lane_loaded;
        feed(json{{"AFC_extruder extruder", ext}});
    }
    void feed_afc(const json& afc) {
        feed(json{{"AFC", afc}});
    }
};
} // namespace helix

namespace {
class HhHelper : public AmsBackendHappyHare {
  public:
    HhHelper() : AmsBackendHappyHare(nullptr, nullptr) {}
    void feed(const json& params) {
        handle_status_update(json{{"params", json::array({params, 0.0})}});
    }
};

// CFS ctor needs an API handle.
struct CfsHarness {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> api;
    std::unique_ptr<helix::printer::AmsBackendCfs> cfs;
    CfsHarness() {
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPIMock>(client, state);
        cfs = std::make_unique<helix::printer::AmsBackendCfs>(api.get(), nullptr);
    }
};

json extruder(bool tool_start, bool tool_end) {
    return {{"AFC_extruder extruder",
             {{"tool_start_status", tool_start}, {"tool_end_status", tool_end}}}};
}
} // namespace

TEST_CASE("AFC and Happy Hare: filament is unaccounted only when no lane or gate claims it",
          "[ams][toolhead-unaccounted]") {
    const json lane_loaded = {
        {"AFC_extruder extruder",
         {{"tool_start_status", true}, {"tool_end_status", true}, {"lane_loaded", "lane1"}}}};
    struct Row {
        const char* name;
        bool afc; // else Happy Hare
        std::vector<json> frames;
        bool unaccounted;
    };
    const Row rows[] = {
        {"AFC sensors tripped, no claim", true, {extruder(true, true)}, true},
        {"AFC bypass on",
         true,
         {{{"AFC", {{"bypass_state", true}}}}, extruder(true, false)},
         false},
        {"AFC lane_loaded", true, {lane_loaded}, false},
        {"AFC persisted tool_loaded, sensors silent",
         true,
         {{{"AFC_stepper lane2", {{"tool_loaded", true}}}}},
         false},
        // Absent sensors read false: AFC never answers "unknown".
        {"AFC idle", true, {}, false},
        {"HH loaded, no gate", false, {{{"mmu", {{"filament", "Loaded"}, {"gate", -1}}}}}, true},
        {"HH loaded from a gate", false, {{{"mmu", {{"filament", "Loaded"}, {"gate", 2}}}}}, false},
        {"HH unloaded", false, {{{"mmu", {{"filament", "Unloaded"}, {"gate", -1}}}}}, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        AfcHelper afc;
        HhHelper hh;
        for (const json& frame : row.frames) {
            row.afc ? afc.feed(frame) : hh.feed(frame);
        }
        const std::optional<bool> answer =
            row.afc ? afc.toolhead_filament_unaccounted() : hh.toolhead_filament_unaccounted();
        CHECK(answer == std::optional<bool>(row.unaccounted));
    }
}

TEST_CASE("CFS and AD5X IFS: unknown until the toolhead switch reads, unclaimed with no lane",
          "[ams][toolhead-unaccounted]") {
    struct Row {
        const char* name;
        bool seen;
        bool present;
        bool lane_seated;
        std::optional<bool> unaccounted;
    };
    const Row rows[] = {
        {"switch never published", false, false, false, std::nullopt},
        {"present, no lane", true, true, false, true},
        {"present, lane seated", true, true, true, false},
        {"not present", true, false, false, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CfsHarness h;
        CfsTestAccess::set_filament_sensor(*h.cfs, row.seen, row.present);
        AmsBackendAd5xIfs ifs(nullptr, nullptr);
        Ad5xIfsTestAccess::set_head_switch(ifs, row.seen, row.present);
        if (row.lane_seated) {
            CfsTestAccess::set_seated_bay(*h.cfs, 1);
            Ad5xIfsTestAccess::set_current_slot(ifs, 2);
        }
        CHECK(h.cfs->toolhead_filament_unaccounted() == row.unaccounted);
        CHECK(ifs.toolhead_filament_unaccounted() == row.unaccounted);
    }
}

namespace {
int g_afc_prompts = 0;
void count_afc_prompt(const UiRequest&) {
    ++g_afc_prompts;
}
} // namespace

// The V0 state: AFC idle, its toolhead sensor up, no lane loaded, the virtual
// bypass off. AFC's own load trips the same sensor first, while it reports
// Loading.
TEST_CASE_METHOD(LVGLTestFixture, "AFC: an unclaimed toolhead asks once, never mid-load",
                 "[ams][toolhead-unaccounted][unclaimed_toolhead]") {
    g_afc_prompts = 0;
    const UiRequestHandler previous =
        set_ui_request_handler(UiRequestKind::OfferUnclaimedToolheadAsBypass, count_afc_prompt);
    {
        test::RegisteredBackend<AfcHelper> reg;
        reg->set_discovered_sensors({"filament_switch_sensor virtual_bypass"});
        auto& ams = AmsState::instance();
        AmsStateTestAccess::end_unclaimed_toolhead_grace(ams);
        REQUIRE(reg->get_system_info().supports_bypass);

        SECTION("loading frames ask nothing") {
            reg->feed_afc(json{
                {"current_state", "Loading"}, {"current_load", nullptr}, {"bypass_state", false}});
            reg->feed_extruder("", true, false);
            ams.sync_from_backend();
            CHECK(g_afc_prompts == 0);
        }

        SECTION("idle with the sensor up and no load asks") {
            reg->feed_afc(json{
                {"current_state", "Idle"}, {"current_load", nullptr}, {"bypass_state", false}});
            reg->feed_extruder("", true, false);
            ams.sync_from_backend();
            ams.sync_from_backend();
            CHECK(g_afc_prompts == 1);
        }
        ams.unclaimed_toolhead_prompt_closed();
    }
    set_ui_request_handler(UiRequestKind::OfferUnclaimedToolheadAsBypass, previous);
}

// AFC's unload pulls only the lane it has loaded, and with none it does
// nothing; the prompt there offers no Unload and says to pull by hand.
TEST_CASE("unclaimed toolhead: Unload is offered only where the unload clears it",
          "[ams][toolhead-unaccounted][unclaimed_toolhead]") {
    AfcHelper afc;
    CHECK_FALSE(helix::ui::UnclaimedToolheadModal::offers_unload(&afc));
    CfsHarness h;
    CHECK(helix::ui::UnclaimedToolheadModal::offers_unload(h.cfs.get()));
    CHECK_FALSE(helix::ui::UnclaimedToolheadModal::offers_unload(nullptr));
}

// Filament at the toolhead that no lane claims, with bypass off: HelixScreen
// asks once whether it is the bypass spool or should come out.

using helix::ams::UnclaimedToolheadPromptGate;
using helix::ams::UnclaimedToolheadReading;
using Verdict = helix::ams::UnclaimedToolheadVerdict;

namespace {

UnclaimedToolheadReading unclaimed() {
    UnclaimedToolheadReading r;
    r.settled = true;
    r.filament_unclaimed = true;
    r.bypass_switchable = true;
    return r;
}

} // namespace

TEST_CASE("the unclaimed-toolhead prompt opens once per occurrence", "[ams][unclaimed_toolhead]") {
    UnclaimedToolheadPromptGate gate;

    SECTION("not before the backend settles, nor during a print") {
        UnclaimedToolheadReading r = unclaimed();
        r.settled = false;
        CHECK(gate.observe(r) == Verdict::None);
        r = unclaimed();
        r.printing = true;
        CHECK(gate.observe(r) == Verdict::None);
        CHECK(gate.observe(unclaimed()) == Verdict::Open);
    }

    SECTION("repeat frames ask nothing more, even after the prompt closes") {
        CHECK(gate.observe(unclaimed()) == Verdict::Open);
        CHECK(gate.observe(unclaimed()) == Verdict::None);
        gate.prompt_closed();
        CHECK(gate.observe(unclaimed()) == Verdict::None);
    }

    SECTION("it re-arms once the state clears") {
        CHECK(gate.observe(unclaimed()) == Verdict::Open);
        gate.prompt_closed();
        UnclaimedToolheadReading bypass_on = unclaimed();
        bypass_on.bypass_active = true;
        CHECK(gate.observe(bypass_on) == Verdict::None);
        CHECK(gate.observe(unclaimed()) == Verdict::Open);
    }

    SECTION("a busy backend neither asks nor counts as cleared") {
        UnclaimedToolheadReading loading = unclaimed();
        loading.busy = true;
        CHECK(gate.observe(loading) == Verdict::None);
        CHECK(gate.observe(unclaimed()) == Verdict::Open);
        gate.prompt_closed();
        UnclaimedToolheadReading busy_clear = unclaimed();
        busy_clear.busy = true;
        busy_clear.filament_unclaimed = false;
        CHECK(gate.observe(busy_clear) == Verdict::None);
        CHECK(gate.observe(unclaimed()) == Verdict::None);
    }

    SECTION("a prompt still open closes when the state clears") {
        CHECK(gate.observe(unclaimed()) == Verdict::Open);
        UnclaimedToolheadReading lane_loaded = unclaimed();
        lane_loaded.filament_unclaimed = false;
        CHECK(gate.observe(lane_loaded) == Verdict::Dismiss);
        CHECK(gate.observe(lane_loaded) == Verdict::None);
    }

    SECTION("a reset never stacks a second prompt over an open one") {
        CHECK(gate.observe(unclaimed()) == Verdict::Open);
        gate.reset();
        CHECK(gate.observe(unclaimed()) == Verdict::None);
        gate.prompt_closed();
        CHECK(gate.observe(unclaimed()) == Verdict::Open);
    }

    SECTION("a bypass the hardware sets is never asked about") {
        UnclaimedToolheadReading sensor = unclaimed();
        sensor.bypass_switchable = false;
        CHECK(gate.observe(sensor) == Verdict::None);
    }
}

namespace {

class UnclaimedHeadMock : public AmsBackendMock {
  public:
    std::optional<bool> toolhead_filament_unaccounted() const override {
        return unclaimed_;
    }
    AmsAction get_current_action() const override {
        return action_;
    }
    bool unclaimed_ = false;
    AmsAction action_ = AmsAction::IDLE;
};

int g_prompts = 0;
int g_dismissals = 0;
void count_prompt(const UiRequest&) {
    ++g_prompts;
}
void count_dismissal(const UiRequest&) {
    ++g_dismissals;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "AmsState prompts once per occurrence and closes a stale one",
                 "[ams][unclaimed_toolhead]") {
    g_prompts = 0;
    g_dismissals = 0;
    const UiRequestHandler previous_offer =
        set_ui_request_handler(UiRequestKind::OfferUnclaimedToolheadAsBypass, count_prompt);
    const UiRequestHandler previous_dismiss =
        set_ui_request_handler(UiRequestKind::DismissUnclaimedToolheadPrompt, count_dismissal);
    {
        test::RegisteredBackend<UnclaimedHeadMock> reg;
        REQUIRE(reg->get_system_info().supports_bypass);
        REQUIRE_FALSE(reg->is_bypass_active());
        auto& ams = AmsState::instance();

        reg->unclaimed_ = true;
        ams.sync_from_backend();
        CHECK(g_prompts == 0); // the startup grace is still running

        AmsStateTestAccess::end_unclaimed_toolhead_grace(ams);
        ams.sync_from_backend();
        CHECK(g_prompts == 1);
        CHECK(ams.unclaimed_toolhead_now());
        ams.sync_from_backend();
        ams.unclaimed_toolhead_prompt_closed();
        ams.sync_from_backend();
        CHECK(g_prompts == 1);

        reg->unclaimed_ = false;
        ams.sync_from_backend();
        reg->unclaimed_ = true;
        ams.sync_from_backend();
        CHECK(g_prompts == 2);

        // A lane loads while the prompt is up: it closes, and a late tap acts on nothing.
        reg->unclaimed_ = false;
        ams.sync_from_backend();
        CHECK(g_dismissals == 1);
        CHECK_FALSE(ams.unclaimed_toolhead_now());

        // Klipper restarts: the backend's first frames name no owner yet.
        const auto klippy = [](KlippyState state) {
            get_printer_state().set_klippy_state_sync(state);
            helix::ui::UpdateQueue::instance().drain_until_empty();
        };
        klippy(KlippyState::READY);
        klippy(KlippyState::SHUTDOWN);
        klippy(KlippyState::READY);
        reg->unclaimed_ = true;
        ams.sync_from_backend();
        CHECK(g_prompts == 2);
        AmsStateTestAccess::end_unclaimed_toolhead_grace(ams);
        ams.sync_from_backend();
        CHECK(g_prompts == 3);

        // Mid-load the actions refuse too.
        reg->unclaimed_ = true;
        reg->action_ = AmsAction::LOADING;
        CHECK_FALSE(ams.unclaimed_toolhead_now());
        ams.unclaimed_toolhead_prompt_closed();
    }
    set_ui_request_handler(UiRequestKind::OfferUnclaimedToolheadAsBypass, previous_offer);
    set_ui_request_handler(UiRequestKind::DismissUnclaimedToolheadPrompt, previous_dismiss);
}
