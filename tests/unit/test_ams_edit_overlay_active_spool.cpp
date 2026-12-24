// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_detail.h"
#include "ui_ams_edit_follow_up.h"
#include "ui_ams_edit_overlay.h"
#include "ui_modal.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/ams_edit_overlay_view_access.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/registered_backend.h"
#include "../test_helpers/spool_op_between.h"
#include "../test_helpers/toast_log.h"
#include "ams_backend_mock.h"
#include "ams_edit_follow_up.h"
#include "ams_error.h"
#include "ams_state.h"
#include "app_constants.h"
#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "label_outcome_hold.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_spoolman.h"
#include "printer_capabilities_state.h"
#include "printer_state.h"
#include "spool_assigned_notice.h"
#include "spoolman_manager.h"
#include "spoolman_slot_saver.h"
#include "test_helpers/scoped_printer_discovery.h"
#include "test_helpers/unique_temp_dir.h"

#include <filesystem>
#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::ui;

// TestAccess helper — exposes AmsEditOverlay internals for white-box testing

class AmsEditOverlayTestAccess {
  public:
    explicit AmsEditOverlayTestAccess(AmsEditOverlay& overlay) : overlay_(overlay) {}

    void set_original_info(const SlotInfo& info) {
        overlay_.original_info_ = info;
    }
    void set_working_info(const SlotInfo& info) {
        overlay_.working_info_ = info;
    }
    void set_api(MoonrakerAPI* api) {
        overlay_.api_ = api;
    }
    void set_slot_index(int idx) {
        overlay_.slot_index_ = idx;
    }
    void call_handle_add_to_spoolman() {
        see_lane();
        overlay_.handle_add_to_spoolman();
    }
    void call_handle_link_to_spoolman() {
        see_lane();
        overlay_.handle_link_to_spoolman();
    }

    void set_target(AmsEditOverlay::SpoolTarget target) {
        overlay_.target_ = std::move(target);
    }
    void set_completion_callback(AmsEditOverlay::CompletionCallback cb) {
        overlay_.completion_callback_ = std::move(cb);
        overlay_.completion_fired_ = false;
    }

    void init_subjects() {
        overlay_.init_subjects();
    }

    void call_handle_save() {
        see_lane();
        overlay_.handle_save(
            helix::test::op_between(overlay_.original_info_, overlay_.working_info_));
    }

    bool completion_fired() const {
        return overlay_.completion_fired_;
    }

  private:
    /// The form was filled by hand: the lane as it reads now is what the user saw.
    void see_lane() {
        overlay_.lane_baseline_ =
            spool_change::read_place(overlay_.slot_index_, overlay_.target_.read)
                .value_or(overlay_.original_info_);
    }
    AmsEditOverlay& overlay_;
};

// OverlayCommitFixture — the backend/API wiring of CommitFixture
// (test_ams_state_commit_slot.cpp) plus the temp-config isolation of
// ExternalSpoolCommitFixture (test_external_spool.cpp). The completion
// consumers commit through AmsState::commit_slot_edit /
// commit_external_spool_edit now, so an overlay save in these tests must
// reach a mock backend AND a mock Spoolman API without contaminating the
// real config.

struct OverlayCommitFixture : LVGLTestFixture {
    MoonrakerClientMock client;
    MoonrakerAPIMock api;
    AmsBackendMock* backend = nullptr;
    std::string temp_dir;
    std::string config_path;

    OverlayCommitFixture() : api(client, get_printer_state()) {
        temp_dir = helix::test::unique_temp_dir("helix_overlay_commit");
        std::filesystem::create_directories(temp_dir);
        config_path = temp_dir + "/settings.json";

        // Same cross-test contamination guard as TempConfigFixture.
        std::filesystem::remove(app_constants::update::config_backup_fallback());
        std::filesystem::remove(app_constants::update::legacy_config_backup_fallback());
        std::filesystem::remove(app_constants::update::env_backup_fallback());
        Config::get_instance()->init(config_path);

        auto& ams = AmsState::instance();
        ams.clear_backends();
        ams.deinit_subjects();
        // AmsState::init_subjects observes PrinterState's print-state subject;
        // it must exist first or the observer attaches to nothing.
        get_printer_state().init_subjects(false);
        ams.init_subjects(false);

        // A previous test file's SpoolmanManager::deinit_subjects() may have
        // latched its shutdown flag — unlatch it (see CommitFixture).
        SpoolmanManager::instance().init_subjects();
        SpoolmanManager::clear_identity_cache();

        ams.set_moonraker_api(&api);
    }

    ~OverlayCommitFixture() override {
        // Detach the mocks BEFORE members are destroyed and while LVGL still
        // runs (base-class teardown has not happened yet).
        auto& ams = AmsState::instance();
        ams.set_moonraker_api(nullptr);
        ams.clear_backends();
        // Drain while AmsState's subjects are still alive; queued backend-event
        // syncs from this test must not leak into the next one.
        UpdateQueue::instance().drain();
        ams.deinit_subjects();
        SpoolmanManager::clear_identity_cache();
        Config::get_instance()->clear_path();
        std::error_code ec;
        std::filesystem::remove_all(temp_dir, ec);
    }

    /// Install a mock backend whose slot 0 carries spoolman_id.
    void install_backend(int slot0_spoolman_id) {
        auto owned = std::make_unique<AmsBackendMock>(4);
        backend = owned.get();
        AmsState::instance().set_backend(std::move(owned));

        SlotInfo slot = backend->get_slot_info(0);
        slot.spoolman_id = slot0_spoolman_id;
        helix::test::apply_edit(*backend, 0, slot);
    }
};

TEST_CASE_METHOD(OverlayCommitFixture, "handle_save sets active spool when spool changed (N -> M)",
                 "[ams_edit_overlay][spoolman][active_spool]") {
    client.spoolman_mock().set_active_spool_id(42);

    AmsEditOverlay overlay;
    AmsEditOverlayTestAccess access(overlay);
    access.init_subjects();

    SlotInfo original;
    original.spoolman_id = 42;

    SlotInfo working;
    working.spoolman_id = 99;

    access.set_original_info(original);
    access.set_working_info(working);
    access.set_api(&api);
    access.set_slot_index(-2);

    bool completion_fired = false;
    access.set_completion_callback([&](const AmsEditOverlay::EditResult& result) {
        completion_fired = true;
        REQUIRE(result.saved);
        AmsState::instance().commit_external_spool_edit(result.slot_info);
    });

    access.call_handle_save();
    UpdateQueue::instance().drain();

    REQUIRE(completion_fired);
    REQUIRE(client.spoolman_mock().get_mock_active_spool_id() == 99);
}

// Tests: completion is fired exactly once (covered-vs-dismissed correctness)

TEST_CASE("unlinking as a different filament drops the link and the weights not edited",
          "[ams_edit_overlay][spoolman][local_spools][identity_confirm]") {
    struct Row {
        const char* name;
        int spoolman_id;
        int local_spool_id;
        float typed_remaining; ///< -1: the weight was left alone
    };
    const Row rows[] = {
        {"Spoolman spool, weights left alone", 139, 0, -1.0f},
        {"Spoolman spool, weight typed", 139, 0, 750.0f},
        {"registry spool, weight typed", 0, 5, 600.0f},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        SlotInfo before;
        before.spoolman_id = row.spoolman_id;
        before.local_spool_id = row.local_spool_id;
        before.brand = "Likesilk";
        before.material = "ASA";
        before.remaining_weight_g = 500.0f;
        before.total_weight_g = 1000.0f;

        SlotInfo edited = before;
        edited.brand = "Generic";
        if (row.typed_remaining >= 0) {
            edited.remaining_weight_g = row.typed_remaining;
        }
        edited.unlink_as_different_filament(before);

        CHECK(edited.spoolman_id == 0);
        CHECK(edited.local_spool_id == 0);
        CHECK(edited.brand == "Generic");
        CHECK(edited.material == "ASA");
        if (row.typed_remaining >= 0) {
            CHECK(edited.remaining_weight_g == Catch::Approx(row.typed_remaining));
        } else {
            CHECK(edited.remaining_weight_g < 0.0f);
        }
        CHECK(edited.total_weight_g < 0.0f);
    }
}

// Tests: a spool created from the editor becomes active only through the
// commit's rule (the loaded lane, and only where nothing else switches it)

namespace {

/// Create a Spoolman spool from the editor for @p slot (unlinked, complete
/// identity) and commit it the way the AMS panels do; the created id.
int add_new_spool_from_editor(OverlayCommitFixture& f, int slot) {
    f.client.spoolman_mock().get_mock_spools().clear();
    f.client.spoolman_mock().add_vendor(7, "Polymaker");
    f.client.spoolman_mock().next_created_filament_id = 101;
    f.client.spoolman_mock().next_created_spool_id = 500;

    AmsEditOverlay overlay;
    AmsEditOverlayTestAccess access(overlay);
    access.init_subjects();
    SlotInfo working = f.backend->get_slot_info(slot);
    working.spoolman_id = 0;
    working.brand = "Polymaker";
    working.material = "PLA";
    working.color_rgb = 0xFF0000;
    access.set_original_info(working);
    access.set_working_info(working);
    access.set_api(&f.api);
    access.set_slot_index(slot);
    int committed_id = 0;
    access.set_completion_callback([&](const AmsEditOverlay::EditResult& result) {
        REQUIRE(result.saved);
        committed_id = result.slot_info.spoolman_id;
        SlotInfo pre_edit = AmsState::instance().get_backend()->get_slot_info(result.slot_index);
        AmsState::instance().commit_slot_edit(result.slot_index, pre_edit, result.slot_info);
    });
    access.call_handle_add_to_spoolman();
    for (int i = 0; i < 4; ++i) {
        UpdateQueue::instance().drain();
    }
    return committed_id;
}

} // namespace

TEST_CASE_METHOD(OverlayCommitFixture,
                 "a spool added to a lane that is not loaded leaves the active spool alone",
                 "[ams_edit_overlay][spoolman][active_spool][plugin_filament]") {
    install_backend(9);
    backend->set_operation_delay(0);
    REQUIRE(backend->start().success());
    REQUIRE(backend->slot_is_actively_loaded(0));
    REQUIRE_FALSE(backend->slot_is_actively_loaded(2));
    client.spoolman_mock().set_active_spool_id(9);

    REQUIRE(add_new_spool_from_editor(*this, 2) == 500);
    CHECK(backend->get_slot_info(2).spoolman_id == 500);
    CHECK(client.spoolman_mock().get_mock_active_spool_id() == 9);
}

TEST_CASE_METHOD(OverlayCommitFixture, "a spool added to the loaded lane becomes the active one",
                 "[ams_edit_overlay][spoolman][active_spool][plugin_filament]") {
    install_backend(0);
    backend->set_operation_delay(0);
    REQUIRE(backend->start().success());
    REQUIRE(backend->slot_is_actively_loaded(0));
    client.spoolman_mock().set_active_spool_id(9);

    REQUIRE(add_new_spool_from_editor(*this, 0) == 500);
    CHECK(client.spoolman_mock().get_mock_active_spool_id() == 500);
}

TEST_CASE_METHOD(OverlayCommitFixture,
                 "an external spool edit leaves the active spool to SpoolLink firmware",
                 "[ams_edit_overlay][spoolman][active_spool][plugin_filament]") {
    helix::test::ScopedPrinterDiscovery printer(helix::test::spoollink_printer_objects());
    client.spoolman_mock().set_active_spool_id(5);

    SlotInfo linked;
    linked.spoolman_id = 42;
    AmsState::instance().commit_external_spool_edit(linked);
    UpdateQueue::instance().drain();
    CHECK(client.spoolman_mock().get_mock_active_spool_id() == 5);
    CHECK(AmsState::instance().get_external_spool_info().value_or(SlotInfo{}).spoolman_id == 42);

    INFO("the server-first form writes the store without the server round trip");
    bool committed = false;
    SlotInfo relinked;
    relinked.spoolman_id = 43;
    AmsState::instance().commit_external_spool_edit(
        relinked, [&] { committed = true; }, [](const MoonrakerError&) {});
    UpdateQueue::instance().drain();
    CHECK(committed);
    CHECK(client.spoolman_mock().get_mock_active_spool_id() == 5);
    CHECK(AmsState::instance().get_external_spool_info().value_or(SlotInfo{}).spoolman_id == 43);
}

// Tests: the external spool sets or clears the active spool only while it is
// what feeds (no lane loaded, or the bypass engaged)

namespace {

/// A filament system feeding from @p lane, or from its bypass.
class FeedingMock : public AmsBackendMock {
  public:
    FeedingMock(int lane, bool bypass) : AmsBackendMock(4), lane_(lane), bypass_(bypass) {}
    [[nodiscard]] bool is_bypass_active() const override {
        return bypass_;
    }
    [[nodiscard]] bool is_filament_loaded() const override {
        return true;
    }
    [[nodiscard]] int get_current_slot() const override {
        return bypass_ ? -2 : lane_;
    }

  private:
    int lane_;
    bool bypass_;
};

void link_external(int spool_id, bool server_first) {
    SlotInfo info;
    info.spoolman_id = spool_id;
    if (server_first) {
        AmsState::instance().commit_external_spool_edit(info, [] {}, [](const MoonrakerError&) {});
    } else {
        AmsState::instance().commit_external_spool_edit(info);
    }
    UpdateQueue::instance().drain();
}

} // namespace

TEST_CASE_METHOD(OverlayCommitFixture,
                 "an external spool edit moves the active spool only while it is what feeds",
                 "[ams_edit_overlay][spoolman][active_spool][plugin_filament]") {
    auto& spoolman = client.spoolman_mock();
    AmsState::instance().set_backend(std::make_unique<FeedingMock>(2, /*bypass=*/false));
    spoolman.set_active_spool_id(7);
    for (const bool server_first : {false, true}) {
        INFO("a lane feeds; server-first form: " << server_first);
        link_external(42, server_first);
        CHECK(spoolman.get_mock_active_spool_id() == 7);
        CHECK(AmsState::instance().get_external_spool_info().value_or(SlotInfo{}).spoolman_id ==
              42);
        // Its unlink does not clear the lane's spool either.
        spoolman.set_active_spool_id(42);
        link_external(0, server_first);
        CHECK(spoolman.get_mock_active_spool_id() == 42);
        spoolman.set_active_spool_id(7);
    }

    INFO("the bypass feeds");
    AmsState::instance().set_backend(std::make_unique<FeedingMock>(2, /*bypass=*/true));
    link_external(42, /*server_first=*/false);
    CHECK(spoolman.get_mock_active_spool_id() == 42);
    link_external(0, /*server_first=*/false);
    CHECK(spoolman.get_mock_active_spool_id() == 0);

    INFO("no filament system: an unlink clears only its own spool");
    AmsState::instance().clear_backends();
    link_external(42, /*server_first=*/false);
    REQUIRE(spoolman.get_mock_active_spool_id() == 42);
    spoolman.set_active_spool_id(55);
    link_external(0, /*server_first=*/false);
    CHECK(spoolman.get_mock_active_spool_id() == 55);
}

// A spool added to Spoolman prints its label at once; the save's closing toast
// reports that print, but never waits long on it, and a label whose editor
// closed without a toast still reports on its own.

namespace {
AssignedSpool new_external_spool() {
    AssignedSpool spool;
    spool.slot_index = -2;
    spool.place = "External Filament";
    spool.after.slot_index = -2;
    spool.after.spoolman_id = 153;
    spool.after.brand = "Generic";
    spool.after.material = "ASA";
    spool.created = true;
    return spool;
}
} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "a label's answer rides in the save's toast or follows it",
                 "[label_outcome][ams_edit_overlay]") {
    helix::test::ToastLog toasts;

    // Within the grace: one toast carries both.
    auto quick = std::make_shared<LabelOutcomeHold>();
    show_assigned_toast(new_external_spool(), quick);
    CHECK(toasts.shown.empty());
    quick->settle(true, "");
    process_lvgl(2000);
    REQUIRE(toasts.shown.size() == 1);
    CHECK(toasts.shown[0].message.find("Added to Spoolman as #153") != std::string::npos);
    CHECK(toasts.shown[0].message.find("Label printed") != std::string::npos);

    // A slow printer does not hold the save's toast back; its answer follows.
    toasts.shown.clear();
    auto slow = std::make_shared<LabelOutcomeHold>();
    show_assigned_toast(new_external_spool(), slow);
    process_lvgl(2000);
    REQUIRE(toasts.shown.size() == 1);
    CHECK(toasts.shown[0].message.find("Added to Spoolman as #153") != std::string::npos);
    CHECK(toasts.shown[0].message.find("Label printed") == std::string::npos);
    slow->settle(true, "");
    REQUIRE(toasts.shown.size() == 2);
    CHECK_FALSE(toasts.shown[1].message.empty());
    CHECK(toasts.shown[1].message != toasts.shown[0].message);

    // A label whose editor closed with no toast reports on its own.
    toasts.shown.clear();
    auto alone = std::make_shared<LabelOutcomeHold>();
    report_label_alone(alone);
    CHECK(toasts.shown.empty());
    alone->settle(true, "");
    REQUIRE(toasts.shown.size() == 1);
    CHECK_FALSE(toasts.shown[0].message.empty());
}

TEST_CASE_METHOD(OverlayCommitFixture,
                 "Link to Spoolman on a dryer place keeps the linked spool in the editor",
                 "[ams_edit_overlay][spoolman][dryer_spools]") {
    get_printer_state().capabilities_state().set_spoolman_available(true);
    UpdateQueue::instance().drain();
    client.spoolman_mock().get_mock_spools().clear();
    client.spoolman_mock().add_vendor(7, "Polymaker");
    client.spoolman_mock().next_created_filament_id = 101;
    client.spoolman_mock().next_created_spool_id = 500;
    helix::test::ToastLog toasts;
    // A filament system beside the dryer: its lanes are not where a dryer place saves.
    install_backend(0);

    SlotInfo place;
    place.status = SlotStatus::AVAILABLE;
    place.brand = "Polymaker";
    place.material = "PLA";
    place.color_rgb = 0xFF0000;
    AmsEditOverlay::SpoolTarget target;
    target.label = "Chamber A · Left";
    target.read = [&place]() { return place; };
    target.commit = [&place](const SlotInfo& spool) {
        place = spool;
        return true;
    };

    AmsEditOverlay overlay;
    AmsEditOverlayTestAccess access(overlay);
    access.init_subjects();
    access.set_original_info(place);
    access.set_working_info(place);
    access.set_api(&api);
    access.set_slot_index(AmsEditOverlay::kSpoolTargetSlot);
    access.set_target(target);
    access.call_handle_link_to_spoolman();
    UpdateQueue::instance().drain_until_empty();

    CHECK(place.spoolman_id == 500);
    REQUIRE_FALSE(toasts.shown.empty());
    CHECK(toasts.shown.back().message.find("#500") != std::string::npos);
    get_printer_state().capabilities_state().set_spoolman_available(false);
    UpdateQueue::instance().drain();
}

namespace {

/// A mock backend that offers a fixed follow-up, or none, and counts runs.
class FollowUpBackend : public AmsBackendMock, public IEditFollowUp {
  public:
    FollowUpBackend() : AmsBackendMock(4) {}

    [[nodiscard]] void* capability(helix::TypeTag tag) override {
        if (tag == helix::type_tag<IEditFollowUp>()) {
            return static_cast<IEditFollowUp*>(this);
        }
        return AmsBackendMock::capability(tag);
    }

    std::optional<EditFollowUp> edit_follow_up(int, const SlotInfo&,
                                               const SlotInfo&) const override {
        if (!offer) {
            return std::nullopt;
        }
        return EditFollowUp{"Update model?", "Tool 2 now holds PETG", "Update"};
    }
    AmsError run_edit_follow_up(int slot_index, const SlotInfo&, const SlotInfo&) override {
        ++runs;
        last_slot = slot_index;
        return AmsErrorHelper::success();
    }

    bool offer = true;
    int runs = 0;
    int last_slot = -1;
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "edit follow-up: runs once on yes, not on Not now or with no offer",
                 "[edit_follow_up]") {
    test::RegisteredBackend<FollowUpBackend> harness;
    SlotInfo before;
    SlotInfo after;
    after.material = "PETG";

    ui::offer_edit_follow_up(1, before, after);
    process_lvgl(20);
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);
    CHECK_THAT(test::top_modal_text(), Catch::Matchers::ContainsSubstring("Tool 2 now holds PETG"));
    CHECK(harness->runs == 0);
    test::answer_top_modal("btn_primary");
    process_lvgl(20);
    CHECK(harness->runs == 1);
    CHECK(harness->last_slot == 1);

    ui::offer_edit_follow_up(1, before, after);
    process_lvgl(20);
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);
    test::answer_top_modal("btn_secondary");
    process_lvgl(20);
    CHECK(harness->runs == 1);

    harness->offer = false;
    const lv_obj_t* top = ModalStack::instance().top_dialog();
    ui::offer_edit_follow_up(1, before, after);
    process_lvgl(20);
    CHECK(ModalStack::instance().top_dialog() == top);
    CHECK(harness->runs == 1);
}

TEST_CASE_METHOD(LVGLUITestFixture, "edit follow-up: a cleared slot asks the backend too",
                 "[edit_follow_up]") {
    test::RegisteredBackend<FollowUpBackend> harness;
    const lv_obj_t* before = ModalStack::instance().top_dialog();
    REQUIRE(
        ui::ams_dispatch_backend_action(ui::AmsContextMenu::MenuAction::CLEAR_SPOOL, 1, nullptr));
    process_lvgl(20);
    REQUIRE(ModalStack::instance().top_dialog() != before);
    CHECK_THAT(test::top_modal_text(), Catch::Matchers::ContainsSubstring("Tool 2 now holds PETG"));
    test::answer_top_modal("btn_secondary");
    CHECK(harness->runs == 0);
}

namespace {

struct MeasuredRowFixture : OverlayConsumerCommitFixture {
    AmsEditOverlay& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access{overlay};

    void open(int slot, const SlotInfo& info) {
        REQUIRE(overlay.show_for_slot(test_screen(), slot, info, &api, nullptr));
        UpdateQueue::instance().drain();
        process_lvgl(10);
    }

    static int subject_int(const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return lv_subject_get_int(s);
    }

    static std::string subject_text(const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return lv_subject_get_string(s);
    }
};

SlotInfo spool_lane(AmsBackendMock& backend, int slot) {
    SlotInfo info = backend.get_slot_info(slot);
    info.material = "PLA";
    info.brand = "eSUN";
    info.color_rgb = 0x2050C0;
    info.status = SlotStatus::AVAILABLE;
    return info;
}

} // namespace

TEST_CASE_METHOD(MeasuredRowFixture,
                 "The spool editor offers a lane's TD-1 scan as its color, on open and live",
                 "[ams_edit_overlay][td1]") {
    backend->force_slot_scan(1, 0x3FC9B8, 1.8f);
    open(1, spool_lane(*backend, 1));
    CHECK(subject_int("ams_edit_measured_shown") == 1);
    CHECK(static_cast<uint32_t>(subject_int("ams_edit_measured_color")) == 0x3FC9B8u);
    CHECK(subject_text("ams_edit_measured_text") == "TD 1.8");

    close_editor_overlay();
    SlotInfo plain = spool_lane(*backend, 2);
    plain.scanned_td = -1.0f;
    open(2, plain);
    CHECK(subject_int("ams_edit_measured_shown") == 0);
    CHECK(subject_text("ams_edit_measured_text").empty());

    // A scan that lands while the editor is open shows.
    backend->force_slot_scan(2, 0x3FC9B8, 1.8f);
    AmsState::instance().sync_from_backend();
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(subject_int("ams_edit_measured_shown") == 1);
    CHECK(static_cast<uint32_t>(subject_int("ams_edit_measured_color")) == 0x3FC9B8u);
    CHECK(subject_text("ams_edit_measured_text") == "TD 1.8");

    access.click("btn_use_measured");
    REQUIRE(access.draft_colors().size() == 1);
    CHECK(access.draft_colors()[0] == 0x3FC9B8u);
}
