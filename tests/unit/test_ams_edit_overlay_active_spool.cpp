// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_edit_overlay.h"
#include "ui_ams_lane_settings.h"
#include "ui_nav_manager.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/toast_log.h"
#include "ams_backend_mock.h"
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
#include "settings_manager.h"
#include "spoolman_manager.h"
#include "spoolman_slot_saver.h"
#include "test_helpers/scoped_printer_discovery.h"
#include "test_helpers/unique_temp_dir.h"

#include <atomic>
#include <cstdlib>
#include <filesystem>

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
    void set_save_to_spoolman_opt_in(bool) {
        // The toggle is gone: untracked slots reach Spoolman only through the
        // Add-to-Spoolman link, which sets the create intent directly.
    }
    void call_handle_add_to_spoolman() {
        overlay_.handle_add_to_spoolman();
    }
    void call_handle_link_to_spoolman() {
        overlay_.handle_link_to_spoolman();
    }
    bool call_handle_clear_spool() {
        return overlay_.handle_clear_spool();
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

    // View subject: 0 = overview/form, 1 = Spoolman picker (kView* constants).
    int get_view_mode() {
        return lv_subject_get_int(&overlay_.view_mode_subject_);
    }
    int get_mode() {
        return lv_subject_get_int(&overlay_.mode_subject_);
    }
    void call_handle_save() {
        overlay_.handle_save();
    }
    void call_handle_back() {
        overlay_.handle_back();
    }
    bool completion_fired() const {
        return overlay_.completion_fired_;
    }
    void set_lane_settings(int tool_original, int backup_original, int tool_working,
                           int backup_working) {
        overlay_.lane_original_ = {tool_original, backup_original};
        overlay_.lane_working_ = {tool_working, backup_working};
    }
    bool lane_dirty() const {
        return overlay_.lane_settings_dirty();
    }
    /// A stored More-section value; with no detail widgets built, Save reads
    /// it back as cleared, which is a logistics edit.
    void set_detail_original_location(const std::string& location) {
        overlay_.detail_original_.location = location;
    }

    // Forward the private static create-gate predicate (friend access).
    static bool should_create_new_spool(const SlotInfo& working_info, bool save_to_spoolman) {
        return AmsEditOverlay::should_create_new_spool(working_info, save_to_spoolman);
    }
    static bool is_material_identity_change(const SlotInfo& original, const SlotInfo& edited) {
        return AmsEditOverlay::is_material_identity_change(original, edited);
    }
    static bool needs_identity_confirmation(const SlotInfo& original, const SlotInfo& edited) {
        return AmsEditOverlay::needs_identity_confirmation(original, edited);
    }
    static bool may_write_spoolman_now(const SlotInfo& original, const SlotInfo& edited) {
        return AmsEditOverlay::may_write_spoolman_now(original, edited);
    }

    /// A new spool's label print in flight, as print_new_spool_label leaves it.
    std::shared_ptr<LabelOutcomeHold> hold_new_spool_label() {
        overlay_.new_spool_label_ = std::make_shared<LabelOutcomeHold>();
        return overlay_.new_spool_label_;
    }
    bool holds_new_spool_label() const {
        return overlay_.new_spool_label_ != nullptr;
    }
    void call_show_assigned_toast(const SlotInfo& before, const SlotInfo& after, bool created,
                                  bool undoable) {
        overlay_.show_assigned_toast(before, after, created, undoable);
    }
    void call_on_dismissed() {
        overlay_.on_dismissed();
    }

  private:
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

// Tests: a save syncs the active spool with Moonraker via the completion
// consumer's AmsState commit (the overlay does not pre-fire it itself)

TEST_CASE_METHOD(OverlayCommitFixture, "handle_save sets active spool when spool assigned (0 -> N)",
                 "[ams_edit_overlay][spoolman][active_spool]") {
    AmsEditOverlay overlay;
    AmsEditOverlayTestAccess access(overlay);
    access.init_subjects();

    SlotInfo original;
    original.spoolman_id = 0;

    SlotInfo working;
    working.spoolman_id = 42;

    access.set_original_info(original);
    access.set_working_info(working);
    access.set_api(&api);
    access.set_slot_index(-2);

    bool completion_fired = false;
    access.set_completion_callback([&](const AmsEditOverlay::EditResult& result) {
        completion_fired = true;
        REQUIRE(result.saved);
        // The external-spool consumers (AmsPanel / AmsOverviewPanel /
        // FilamentPanel) route the completion through the AmsState commit.
        AmsState::instance().commit_external_spool_edit(result.slot_info);
    });

    access.call_handle_save();
    UpdateQueue::instance().drain();

    REQUIRE(completion_fired);
    REQUIRE(client.spoolman_mock().get_mock_active_spool_id() == 42);
}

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

TEST_CASE_METHOD(OverlayCommitFixture,
                 "handle_save clears active spool when spool unlinked (N -> 0)",
                 "[ams_edit_overlay][spoolman][active_spool]") {
    // The pre-edit assignment was persisted (that is how production gets
    // here) — the commit's clear arm fires on the stored link, not on the
    // overlay's in-memory original.
    SlotInfo seeded;
    seeded.spoolman_id = 42;
    AmsState::instance().set_external_spool_info(seeded);

    client.spoolman_mock().set_active_spool_id(42);

    AmsEditOverlay overlay;
    AmsEditOverlayTestAccess access(overlay);
    access.init_subjects();

    SlotInfo original;
    original.spoolman_id = 42;

    SlotInfo working;
    working.spoolman_id = 0;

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
    REQUIRE(client.spoolman_mock().get_mock_active_spool_id() == 0);
}

TEST_CASE_METHOD(OverlayCommitFixture, "handle_save re-syncs active spool on unchanged linked save",
                 "[ams_edit_overlay][spoolman][active_spool]") {
    // Simulate Moonraker having lost the active-spool state (e.g. after restart).
    client.spoolman_mock().set_active_spool_id(7);

    AmsEditOverlay overlay;
    AmsEditOverlayTestAccess access(overlay);
    access.init_subjects();

    SlotInfo original;
    original.spoolman_id = 42;

    SlotInfo working;
    working.spoolman_id = 42; // Same spool — re-save, not a change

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
    // Re-save always re-syncs so Moonraker recovers lost state.
    REQUIRE(client.spoolman_mock().get_mock_active_spool_id() == 42);
}

TEST_CASE_METHOD(OverlayCommitFixture, "handle_save does NOT crash when no API available",
                 "[ams_edit_overlay][spoolman][active_spool]") {
    // Neither the overlay nor AmsState holds an API — the commit's S1 arm is
    // skipped, the local stores still update.
    AmsState::instance().set_moonraker_api(nullptr);

    AmsEditOverlay overlay;
    AmsEditOverlayTestAccess access(overlay);
    access.init_subjects();

    SlotInfo original;
    original.spoolman_id = 0;

    SlotInfo working;
    working.spoolman_id = 42;

    access.set_original_info(original);
    access.set_working_info(working);
    access.set_api(nullptr);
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
}

// The backend-slot route: an overlay save for slot 0 must land BOTH the
// backend slot info AND the server active spool through the completion
// consumer's commit_slot_edit — the overlay's old pre-fire is gone.
TEST_CASE_METHOD(OverlayCommitFixture,
                 "overlay save commits backend slot and active spool via consumer commit",
                 "[ams_edit_overlay][spoolman][active_spool][commit]") {
    install_backend(0); // slot 0 starts unlinked

    AmsEditOverlay overlay;
    AmsEditOverlayTestAccess access(overlay);
    access.init_subjects();

    SlotInfo original;
    original.spoolman_id = 0;

    SlotInfo working;
    working.spoolman_id = 169;
    working.material = "PLA";

    access.set_original_info(original);
    access.set_working_info(working);
    access.set_api(&api);
    access.set_slot_index(0);

    bool completion_fired = false;
    access.set_completion_callback([&](const AmsEditOverlay::EditResult& result) {
        completion_fired = true;
        REQUIRE(result.saved);
        REQUIRE(result.slot_index == 0);
        // Mirrors the AmsPanel / AmsOverviewPanel completion lambda: capture
        // the pre-edit slot BEFORE the commit (its unlink arm needs it), then
        // route through the single commit path.
        AmsBackend* commit_backend = AmsState::instance().get_backend();
        REQUIRE(commit_backend);
        SlotInfo pre_edit = commit_backend->get_slot_info(result.slot_index);
        AmsError err =
            AmsState::instance().commit_slot_edit(result.slot_index, pre_edit, result.slot_info);
        REQUIRE(err.success());
    });

    access.call_handle_save();
    UpdateQueue::instance().drain();

    REQUIRE(completion_fired);
    // S3 — the backend slot got the link...
    REQUIRE(backend->get_slot_info(0).spoolman_id == 169);
    // S1 — ...AND the server active spool was registered by the commit.
    REQUIRE(client.spoolman_mock().get_mock_active_spool_id() == 169);
}

// Tests: completion is fired exactly once (covered-vs-dismissed correctness)

TEST_CASE_METHOD(LVGLTestFixture, "fire_completion is idempotent via completion_fired_",
                 "[ams_edit_overlay][lifecycle]") {
    AmsEditOverlay overlay;
    AmsEditOverlayTestAccess access(overlay);
    access.init_subjects();

    SlotInfo info;
    access.set_original_info(info);
    access.set_working_info(info);
    access.set_api(nullptr);
    access.set_slot_index(0);

    int fire_count = 0;
    access.set_completion_callback([&](const AmsEditOverlay::EditResult&) { fire_count++; });

    // Save fires completion; the overlay-close safety net firing afterwards
    // (backdrop tap path) must be a no-op.
    access.call_handle_save();
    UpdateQueue::instance().drain();
    REQUIRE(fire_count == 1);
    REQUIRE(access.completion_fired());

    access.call_handle_back(); // back after completion: must not re-fire
    UpdateQueue::instance().drain();
    REQUIRE(fire_count == 1);
}

// Tests: #1071 create-gate + identity-change predicates

TEST_CASE("AmsEditOverlay::should_create_new_spool is gated by the Save-to-Spoolman toggle",
          "[ams_edit_overlay][spoolman][toggle]") {
    // Complete untracked metadata — creation now requires the EXPLICIT opt-in
    // (spec §3.3 replaces the silent auto-create / user-edit heuristic).
    SlotInfo working;
    working.spoolman_id = 0;
    working.brand = "Generic";
    working.material = "PLA";
    working.color_rgb = 0xFF0000;
    REQUIRE(helix::SpoolmanSlotSaver::is_filament_complete(working));

    // Toggle off -> never create, no matter how complete the fields are.
    CHECK_FALSE(AmsEditOverlayTestAccess::should_create_new_spool(working,
                                                                  /*save_to_spoolman=*/false));

    // Toggle on + complete + unlinked -> create.
    CHECK(AmsEditOverlayTestAccess::should_create_new_spool(working, /*save_to_spoolman=*/true));

    // Already linked -> update path, never create.
    SlotInfo linked = working;
    linked.spoolman_id = 99;
    CHECK_FALSE(AmsEditOverlayTestAccess::should_create_new_spool(linked, true));

    // Incomplete metadata never creates, even opted-in.
    SlotInfo incomplete;
    incomplete.spoolman_id = 0;
    incomplete.material = "PLA"; // no brand, default color
    REQUIRE_FALSE(helix::SpoolmanSlotSaver::is_filament_complete(incomplete));
    CHECK_FALSE(AmsEditOverlayTestAccess::should_create_new_spool(incomplete, true));
}

// Weight staging on the untracked branch of handle_spool_edit_save.
//
// The original guard skipped staging entirely when the editor was OPENED on a
// linked slot, because detail_working_.spool_weight_g is then Spoolman's
// empty-spool CORE weight (~190g), not the filament total — staging it would
// clobber a correct 1000g total_weight_g.
//
// But that guard threw out remaining_weight_g too, and remaining is NOT
// ambiguous: it means the same thing whether or not the slot arrived linked.
// Since AFC's SET_WEIGHT is gated on remaining_weight_g > 0, dropping it meant
// unlinking-and-entering-a-weight in one save emitted no SET_WEIGHT at all, and
// the user had to reopen and save a second time. Observed on the .112 BoxTurtle:
// save at 19:13:24 emitted SET_COLOR + SET_MATERIAL and no SET_WEIGHT; the
// weight only landed on the following save at 19:13:40.
TEST_CASE("AmsEditOverlay::may_write_spoolman_now withholds writes until identity is confirmed",
          "[ams][edit_overlay][spoolman]") {
    SlotInfo linked;
    linked.spoolman_id = 86;
    linked.brand = "Likesilk";
    linked.material = "ASA";
    linked.color_rgb = 0x1A1A1A;
    linked.remaining_weight_g = 509.0f;

    SECTION("materially different identity must not write before the prompt") {
        SlotInfo edited = linked;
        edited.material = "PLA";
        edited.color_rgb = 0xE53935;

        REQUIRE(AmsEditOverlayTestAccess::needs_identity_confirmation(linked, edited));
        CHECK_FALSE(AmsEditOverlayTestAccess::may_write_spoolman_now(linked, edited));
    }

    SECTION("weight-only edit on a linked spool writes immediately, no prompt") {
        SlotInfo edited = linked;
        edited.remaining_weight_g = 400.0f;

        REQUIRE_FALSE(AmsEditOverlayTestAccess::needs_identity_confirmation(linked, edited));
        CHECK(AmsEditOverlayTestAccess::may_write_spoolman_now(linked, edited));
    }

    SECTION("unlinked slot has no spool to clobber, so writes are always allowed") {
        SlotInfo untracked;
        untracked.spoolman_id = 0;
        untracked.material = "PLA";
        untracked.color_rgb = 0xE53935;

        SlotInfo edited = untracked;
        edited.material = "PETG";

        CHECK(AmsEditOverlayTestAccess::may_write_spoolman_now(untracked, edited));
    }

    SECTION("unchanged linked spool writes immediately") {
        CHECK(AmsEditOverlayTestAccess::may_write_spoolman_now(linked, linked));
    }
}

// Unlink zeroed only spoolman_id, leaving spoolman_filament_id and
// spoolman_vendor_id behind. Those stale ids then fed the repoint decision in
// SpoolmanSlotSaver (`filament_id == original_filament_id` -> skip repoint), so
// a later edit could compare against a filament belonging to a spool the lane
// is no longer linked to.
TEST_CASE("SlotInfo::clear_spoolman_link clears the whole Spoolman identity",
          "[ams][edit_overlay][spoolman]") {
    SlotInfo slot;
    slot.spoolman_id = 86;
    slot.spoolman_filament_id = 79;
    slot.spoolman_vendor_id = 22;
    slot.spool_name = "Black ASA";
    slot.brand = "Likesilk";
    slot.material = "ASA";
    slot.color_rgb = 0x1A1A1A;
    slot.remaining_weight_g = 509.0f;
    slot.catalog_id = "sunlu-pla-plus-2-0";
    slot.product_name = "PLA+ 2.0";

    slot.clear_spoolman_link();

    CHECK(slot.spoolman_id == 0);
    CHECK(slot.spoolman_filament_id == 0);
    CHECK(slot.spoolman_vendor_id == 0);
    CHECK(slot.spool_name.empty());

    // Identity the user can still see and edit locally is deliberately KEPT —
    // unlinking is "stop tracking this in Spoolman", not "forget the filament".
    CHECK(slot.brand == "Likesilk");
    CHECK(slot.material == "ASA");
    CHECK(slot.color_rgb == 0x1A1A1A);
    CHECK(slot.remaining_weight_g == Catch::Approx(509.0f));

    // The catalog pick is local identity, not a Spoolman handle — the product
    // came from assets/filaments.json and has no Spoolman record behind it.
    // Clearing it on unlink would drop the user back to the alphabetically-first
    // variant on the next open, which is the bug this field exists to fix.
    CHECK(slot.catalog_id == "sunlu-pla-plus-2-0");
    CHECK(slot.product_name == "PLA+ 2.0");
}

TEST_CASE("SlotInfo::unlink_as_different_filament forgets the old spool's weights",
          "[ams][edit_overlay][spoolman]") {
    SlotInfo before;
    before.spoolman_id = 139;
    before.brand = "Likesilk";
    before.material = "ASA";
    before.remaining_weight_g = 0.0f;
    before.total_weight_g = 1000.0f;

    SlotInfo edited = before;
    edited.brand = "Generic";

    SECTION("weights the user left alone become unknown") {
        edited.unlink_as_different_filament(before);
        CHECK(edited.spoolman_id == 0);
        CHECK(edited.brand == "Generic");
        CHECK(edited.material == "ASA");
        CHECK(edited.remaining_weight_g < 0.0f);
        CHECK(edited.total_weight_g < 0.0f);
    }

    SECTION("a weight typed in the same edit stands") {
        edited.remaining_weight_g = 750.0f;
        edited.unlink_as_different_filament(before);
        CHECK(edited.remaining_weight_g == Catch::Approx(750.0f));
        CHECK(edited.total_weight_g < 0.0f);
    }
}

TEST_CASE("AmsEditOverlay::needs_identity_confirmation applies to ALL Spoolman backends (§6)",
          "[ams_edit_overlay][spoolman][identity_confirm]") {
    SlotInfo original;
    original.spoolman_id = 42;
    original.material = "PLA";
    original.color_rgb = 0xFF0000;
    original.remaining_weight_g = 500.0f;

    // Linked + material identity change -> confirm (no AD5X gate anymore).
    SlotInfo diff_mat = original;
    diff_mat.material = "PETG";
    CHECK(AmsEditOverlayTestAccess::needs_identity_confirmation(original, diff_mat));

    // Linked + far-apart color -> confirm.
    SlotInfo diff_color = original;
    diff_color.color_rgb = 0x0000FF;
    CHECK(AmsEditOverlayTestAccess::needs_identity_confirmation(original, diff_color));

    // Linked + same identity (weight-only edit) -> no confirm.
    SlotInfo weight_only = original;
    weight_only.remaining_weight_g = 400.0f;
    CHECK_FALSE(AmsEditOverlayTestAccess::needs_identity_confirmation(original, weight_only));

    // Unlinked working slot -> no linked spool to clobber, no confirm.
    SlotInfo unlinked = diff_mat;
    unlinked.spoolman_id = 0;
    CHECK_FALSE(AmsEditOverlayTestAccess::needs_identity_confirmation(original, unlinked));

    // No changes at all -> no confirm.
    SlotInfo same = original;
    CHECK_FALSE(AmsEditOverlayTestAccess::needs_identity_confirmation(original, same));
}

TEST_CASE("a lane on a registry spool asks before another filament is written to it",
          "[ams_edit_overlay][local_spools][identity_confirm]") {
    SlotInfo original;
    original.local_spool_id = 5;
    original.material = "PLA";
    original.color_rgb = 0xFF0000;
    original.remaining_weight_g = 500.0f;

    SlotInfo diff_mat = original;
    diff_mat.material = "PETG";
    CHECK(AmsEditOverlayTestAccess::needs_identity_confirmation(original, diff_mat));

    // A weight alone is the registry's to take silently.
    SlotInfo weight_only = original;
    weight_only.remaining_weight_g = 400.0f;
    CHECK_FALSE(AmsEditOverlayTestAccess::needs_identity_confirmation(original, weight_only));

    // Linking another registry spool is a relink, not an edit of this one.
    SlotInfo other = diff_mat;
    other.local_spool_id = 6;
    CHECK_FALSE(AmsEditOverlayTestAccess::needs_identity_confirmation(original, other));

    // A lane the person has already unlinked has nothing to confirm.
    SlotInfo unlinked = diff_mat;
    unlinked.local_spool_id = 0;
    CHECK_FALSE(AmsEditOverlayTestAccess::needs_identity_confirmation(original, unlinked));
}

TEST_CASE("unlinking a lane from a registry spool as a different filament drops the link and the "
          "weights it did not edit",
          "[ams_edit_overlay][local_spools][identity_confirm]") {
    SlotInfo before;
    before.local_spool_id = 5;
    before.material = "PLA";
    before.remaining_weight_g = 750.0f;
    before.total_weight_g = 1000.0f;

    SlotInfo edited = before;
    edited.material = "PETG";
    edited.remaining_weight_g = 600.0f;
    edited.unlink_as_different_filament(before);
    CHECK(edited.local_spool_id == 0);
    CHECK(edited.spoolman_id == 0);
    // The weight the person typed stays; the one they did not is no longer known.
    CHECK(edited.remaining_weight_g == Catch::Approx(600.0f));
    CHECK(edited.total_weight_g < 0.0f);
}

TEST_CASE("AmsEditOverlay::is_material_identity_change flags different-spool edits (#1071)",
          "[ams_edit_overlay][spoolman][1071]") {
    SlotInfo original;
    original.material = "PLA";
    original.color_rgb = 0xFF0000;

    SlotInfo same = original;
    CHECK_FALSE(AmsEditOverlayTestAccess::is_material_identity_change(original, same));

    SlotInfo nudged = original;
    nudged.color_rgb = 0xFE0101;
    CHECK_FALSE(AmsEditOverlayTestAccess::is_material_identity_change(original, nudged));

    SlotInfo recased = original;
    recased.material = "pla";
    CHECK_FALSE(AmsEditOverlayTestAccess::is_material_identity_change(original, recased));

    SlotInfo diff_mat = original;
    diff_mat.material = "PETG";
    CHECK(AmsEditOverlayTestAccess::is_material_identity_change(original, diff_mat));

    SlotInfo diff_color = original;
    diff_color.color_rgb = 0x0000FF;
    CHECK(AmsEditOverlayTestAccess::is_material_identity_change(original, diff_color));
}

// Tests: #1071 initial-view routing on the singleton overlay. show_for_slot
// pushes via NavigationManager (async) — drain before asserting, and pop the
// overlay afterwards so the next test starts clean.

TEST_CASE_METHOD(LVGLUITestFixture,
                 "show_for_slot opens on Assign Spool when asked to pick a spool (#1071)",
                 "[ams_edit_overlay][spoolman][ui_integration][1071]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayTestAccess access(overlay);

    // A lane that holds a spool still opens on Assign Spool when asked to pick.
    SlotInfo info;
    info.slot_index = 0;
    info.material = "PLA";

    REQUIRE(overlay.show_for_slot(test_screen(), 0, info, api(), nullptr,
                                  /*open_on_picker=*/true));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    CHECK(access.get_view_mode() == AmsEditOverlay::kViewEditor);
    CHECK(access.get_mode() == AmsEditOverlay::kModeAssign);

    NavigationManager::instance().go_back();
    UpdateQueue::instance().drain();
    process_lvgl(10);
}

TEST_CASE_METHOD(LVGLUITestFixture, "show_for_slot opens a lane with a spool on Edit Spool (#1071)",
                 "[ams_edit_overlay][spoolman][ui_integration][1071]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayTestAccess access(overlay);

    SlotInfo info;
    info.slot_index = 0;

    info.material = "PLA";

    REQUIRE(overlay.show_for_slot(test_screen(), 0, info, api(), nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    CHECK(access.get_view_mode() == AmsEditOverlay::kViewEditor);
    CHECK(access.get_mode() == AmsEditOverlay::kModeEdit);

    NavigationManager::instance().go_back();
    UpdateQueue::instance().drain();
    process_lvgl(10);
}

// Lane settings: a write the backend refuses is not taken as saved

namespace {

/// A mock whose tool-mapping and backup writes can each be refused, the way a
/// firmware rejects the G-code.
class RefusingLaneBackend : public AmsBackendMock {
  public:
    using AmsBackendMock::AmsBackendMock;
    std::atomic<bool> refuse_tool{false};
    std::atomic<bool> refuse_backup{false};
    std::atomic<int> tool_writes{0};

    AmsError set_tool_mapping_impl(int tool_number, int slot_index) override {
        ++tool_writes;
        if (refuse_tool.load()) {
            return AmsErrorHelper::not_supported("refused for test");
        }
        return AmsBackendMock::set_tool_mapping_impl(tool_number, slot_index);
    }

  protected:
    AmsError apply_endless_spool_backup(int slot_index, int backup_slot) override {
        if (refuse_backup.load()) {
            return AmsErrorHelper::not_supported("refused for test");
        }
        return AmsBackendMock::apply_endless_spool_backup(slot_index, backup_slot);
    }
};

} // namespace

TEST_CASE_METHOD(OverlayCommitFixture,
                 "a lane write the backend refuses rolls back, and the written one stands",
                 "[ams_edit_overlay][lane_settings]") {
    auto owned = std::make_unique<RefusingLaneBackend>(4);
    RefusingLaneBackend* lanes = owned.get();
    AmsState::instance().set_backend(std::move(owned));

    AmsEditOverlay overlay;
    AmsEditOverlayTestAccess access(overlay);
    access.init_subjects();
    const SlotInfo slot = lanes->get_slot_info(1);
    access.set_original_info(slot);
    access.set_working_info(slot);
    access.set_api(&api);
    access.set_slot_index(1);
    bool completion_fired = false;
    access.set_completion_callback(
        [&](const AmsEditOverlay::EditResult&) { completion_fired = true; });

    const int backup_before = lane_settings::backup_of(*lanes, 1);
    REQUIRE(backup_before != 3);
    const int tool_before = lane_settings::assigned_tool(*lanes, 1);
    REQUIRE(tool_before != 2);
    // Stage tool 2 and backup slot 3; the backup write is refused.
    access.set_lane_settings(tool_before, backup_before, 2, 3);
    lanes->refuse_backup = true;

    access.call_handle_save();
    UpdateQueue::instance().drain();

    CHECK(lane_settings::backup_of(*lanes, 1) == backup_before);
    REQUIRE(lanes->get_tool_mapping().size() > 2);
    CHECK(lanes->get_tool_mapping()[2] == 1);
    CHECK(lanes->tool_writes == 1);
    // The refused backup goes back to what the lane holds; the tool that
    // landed is the lane's now.
    CHECK_FALSE(access.lane_dirty());
    CHECK_FALSE(completion_fired);

    // Picked again once the backend accepts it, Save writes the backup and
    // does not resend the tool.
    lanes->refuse_backup = false;
    access.set_lane_settings(2, backup_before, 2, 3);
    access.call_handle_save();
    UpdateQueue::instance().drain();

    CHECK(lane_settings::backup_of(*lanes, 1) == 3);
    CHECK(lanes->tool_writes == 1);
    CHECK_FALSE(access.lane_dirty());
    CHECK(completion_fired);
}

TEST_CASE_METHOD(OverlayCommitFixture,
                 "with Spoolman unreachable and More edits pending, Save still writes the lane",
                 "[ams_edit_overlay][lane_settings]") {
    auto owned = std::make_unique<RefusingLaneBackend>(4);
    RefusingLaneBackend* lanes = owned.get();
    AmsState::instance().set_backend(std::move(owned));

    AmsEditOverlay overlay;
    AmsEditOverlayTestAccess access(overlay);
    access.init_subjects();
    SlotInfo slot = lanes->get_slot_info(1);
    slot.spoolman_id = 7; // linked, but its record never loaded
    access.set_original_info(slot);
    access.set_working_info(slot);
    access.set_api(nullptr); // Spoolman unreachable
    access.set_slot_index(1);
    access.set_detail_original_location("Shelf A");
    access.set_completion_callback([](const AmsEditOverlay::EditResult&) {});

    const int backup_before = lane_settings::backup_of(*lanes, 1);
    REQUIRE(backup_before != 3);
    access.set_lane_settings(-1, backup_before, -1, 3);

    access.call_handle_save();
    UpdateQueue::instance().drain();

    CHECK(lane_settings::backup_of(*lanes, 1) == 3);
    CHECK_FALSE(access.lane_dirty());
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
    UpdateQueue::instance().drain();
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
                 "an external spool edit leaves the active spool alone while a lane feeds",
                 "[ams_edit_overlay][spoolman][active_spool][plugin_filament]") {
    AmsState::instance().set_backend(std::make_unique<FeedingMock>(2, /*bypass=*/false));
    client.spoolman_mock().set_active_spool_id(7);

    for (const bool server_first : {false, true}) {
        INFO("server-first form: " << server_first);
        link_external(42, server_first);
        CHECK(client.spoolman_mock().get_mock_active_spool_id() == 7);
        CHECK(AmsState::instance().get_external_spool_info().value_or(SlotInfo{}).spoolman_id ==
              42);
        INFO("and its unlink does not clear the lane's spool");
        client.spoolman_mock().set_active_spool_id(42);
        link_external(0, server_first);
        CHECK(client.spoolman_mock().get_mock_active_spool_id() == 42);
        client.spoolman_mock().set_active_spool_id(7);
    }
}

TEST_CASE_METHOD(OverlayCommitFixture,
                 "an external spool edit sets and clears the active spool while the bypass feeds",
                 "[ams_edit_overlay][spoolman][active_spool][plugin_filament]") {
    AmsState::instance().set_backend(std::make_unique<FeedingMock>(2, /*bypass=*/true));
    client.spoolman_mock().set_active_spool_id(7);

    link_external(42, /*server_first=*/false);
    CHECK(client.spoolman_mock().get_mock_active_spool_id() == 42);
    link_external(0, /*server_first=*/false);
    CHECK(client.spoolman_mock().get_mock_active_spool_id() == 0);
}

TEST_CASE_METHOD(OverlayCommitFixture,
                 "an external unlink clears only its own spool, not one made active since",
                 "[ams_edit_overlay][spoolman][active_spool][plugin_filament]") {
    // No filament system: the external spool is the feed.
    link_external(42, /*server_first=*/false);
    REQUIRE(client.spoolman_mock().get_mock_active_spool_id() == 42);
    client.spoolman_mock().set_active_spool_id(55);
    link_external(0, /*server_first=*/false);
    CHECK(client.spoolman_mock().get_mock_active_spool_id() == 55);
}

// A spool added to Spoolman prints its label at once; the save's closing toast
// reports that print, but never waits long on it, and a label whose editor
// closed without a toast still reports on its own.

namespace {
SlotInfo new_external_spool() {
    SlotInfo after;
    after.slot_index = -2;
    after.spoolman_id = 153;
    after.brand = "Generic";
    after.material = "ASA";
    return after;
}
} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "a label that answers within the grace rides in the one toast",
                 "[label_outcome][ams_edit_overlay]") {
    AmsEditOverlayTestAccess access(get_ams_edit_overlay());
    access.set_slot_index(-2);
    helix::test::ToastLog toasts;
    auto hold = access.hold_new_spool_label();
    access.call_show_assigned_toast(SlotInfo{}, new_external_spool(), true, false);
    CHECK(toasts.shown.empty());

    hold->settle(true, "");
    process_lvgl(2000);
    REQUIRE(toasts.shown.size() == 1);
    CHECK(toasts.shown[0].message.find("Added to Spoolman as #153") != std::string::npos);
    CHECK(toasts.shown[0].message.find("Label printed") != std::string::npos);
}

TEST_CASE_METHOD(LVGLTestFixture, "a slow label printer does not hold back the save's toast",
                 "[label_outcome][ams_edit_overlay]") {
    AmsEditOverlayTestAccess access(get_ams_edit_overlay());
    access.set_slot_index(-2);
    helix::test::ToastLog toasts;
    auto hold = access.hold_new_spool_label();
    access.call_show_assigned_toast(SlotInfo{}, new_external_spool(), true, false);

    process_lvgl(2000);
    REQUIRE(toasts.shown.size() == 1);
    CHECK(toasts.shown[0].message.find("Added to Spoolman as #153") != std::string::npos);
    CHECK(toasts.shown[0].message.find("Label printed") == std::string::npos);

    hold->settle(true, "");
    REQUIRE(toasts.shown.size() == 2);
    CHECK_FALSE(toasts.shown[1].message.empty());
    CHECK(toasts.shown[1].message != toasts.shown[0].message);
}

TEST_CASE_METHOD(LVGLTestFixture, "a label whose editor closed without a toast reports on its own",
                 "[label_outcome][ams_edit_overlay]") {
    AmsEditOverlayTestAccess access(get_ams_edit_overlay());
    helix::test::ToastLog toasts;
    auto hold = access.hold_new_spool_label();
    access.set_completion_callback([](const auto&) {});
    access.call_on_dismissed();
    // Nothing is left for the next editor session to report late.
    CHECK_FALSE(access.holds_new_spool_label());

    hold->settle(true, "");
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
    target.commit = [&place](const SlotInfo& spool) { place = spool; };

    AmsEditOverlay overlay;
    AmsEditOverlayTestAccess access(overlay);
    access.init_subjects();
    access.set_original_info(place);
    access.set_working_info(place);
    access.set_api(&api);
    access.set_slot_index(AmsEditOverlay::kSpoolTargetSlot);
    access.set_target(target);
    access.set_completion_callback([&target](const AmsEditOverlay::EditResult& result) {
        if (result.saved) {
            target.commit(result.slot_info);
        }
    });
    access.call_handle_link_to_spoolman();
    UpdateQueue::instance().drain_until_empty();

    CHECK(place.spoolman_id == 500);
    REQUIRE_FALSE(toasts.shown.empty());
    CHECK(toasts.shown.back().message.find("#500") != std::string::npos);
    get_printer_state().capabilities_state().set_spoolman_available(false);
    UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(OverlayCommitFixture, "Clear never reaches the backend from a dryer place",
                 "[ams_edit_overlay][dryer_spools]") {
    install_backend(0);
    helix::test::ToastLog toasts;
    SlotInfo place;
    place.status = SlotStatus::AVAILABLE;
    place.material = "PLA";
    place.color_rgb = 0xFF0000;

    AmsEditOverlay overlay;
    AmsEditOverlayTestAccess access(overlay);
    access.init_subjects();
    access.set_original_info(place);
    access.set_working_info(place);
    access.set_slot_index(AmsEditOverlay::kSpoolTargetSlot);
    CHECK_FALSE(access.call_handle_clear_spool());
    UpdateQueue::instance().drain();
    CHECK(toasts.shown.empty());
    // No lane edit was attempted under the target's slot number.
    CHECK_FALSE(
        AmsState::instance().take_slot_edit_result(AmsEditOverlay::kSpoolTargetSlot).has_value());
}
