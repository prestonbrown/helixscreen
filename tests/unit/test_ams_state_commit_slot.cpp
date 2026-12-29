// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_detail.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/afc_lane_feed.h"
#include "../test_helpers/backend_user_edit.h"
#include "../ui_test_utils.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_afc.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_mock.h"
#include "ams_error.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "filament_op_dispatch.h"
#include "lane_resolver.h"
#include "lane_source_store.h"
#include "macro_param_cache.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_spoolman.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "spoolman_manager.h"
#include "spoolman_types.h"
#include "test_helpers/ad5x_ifs_test_access.h"
#include "test_helpers/afc_test_access.h"
#include "test_helpers/happy_hare_test_access.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/scoped_printer_discovery.h"
#include "test_helpers/seeded_override.h"

#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// A mock that reports manages_active_spool()==true the way the real AFC
/// backend does. AmsBackendMock itself never does (it has no firmware behind
/// it), so the F2LNLQCC regression has to stage the capability here.
class ManagesActiveSpoolMock : public AmsBackendMock {
  public:
    using AmsBackendMock::AmsBackendMock;
    [[nodiscard]] bool manages_active_spool() const override {
        return true;
    }
    [[nodiscard]] BackendTraits traits() const override {
        BackendTraits t = AmsBackendMock::traits();
        t.sets_active_spool_on_link = true;
        return t;
    }
};

/// A backend whose lane records are not this app's to write, once told so.
struct RefusingMock : AmsBackendMock {
    using AmsBackendMock::AmsBackendMock;
    bool refuses = false;
    AmsError apply_user_edit(int slot_index, const SlotInfo& info) override {
        return refuses ? AmsErrorHelper::not_supported("Editing this lane")
                       : AmsBackendMock::apply_user_edit(slot_index, info);
    }
};

/// A Spoolman record the identity cache will accept (mirrors the helper in
/// test_spoolman_identity_cache.cpp — needs a name to be cacheable).
SpoolInfo make_spool(int id, std::string vendor, std::string filament_name, std::string material) {
    SpoolInfo spool;
    spool.id = id;
    spool.vendor = std::move(vendor);
    spool.filament_name = std::move(filament_name);
    spool.material = std::move(material);
    spool.color_hex = "FFB6C1";
    spool.filament_id = 300 + id;
    spool.vendor_id = 400 + id;
    spool.remaining_weight_g = 850.0;
    spool.initial_weight_g = 1000.0;
    return spool;
}

/// CommitFixture registers its backend first, so it takes the first id block.
helix::ams::LaneId lane_of(int slot) {
    return helix::ams::lane_id_for(0, slot);
}

/// A stored record for a linked lane: the spool id and the identity that came
/// with the link.
helix::ams::FilamentSlotOverride linked_record(int spoolman_id) {
    helix::ams::FilamentSlotOverride record;
    record.spoolman_id = spoolman_id;
    record.brand = "Polymaker";
    record.material = "PLA";
    return record;
}

/// One AFC_stepper lane object, through the envelope Moonraker delivers.
void feed_afc_lane(AmsBackendAfc& backend, const std::string& lane_name,
                   const nlohmann::json& data) {
    nlohmann::json params;
    params["AFC_stepper " + lane_name] = data;
    nlohmann::json notification;
    notification["params"] = nlohmann::json::array({params, 0.0});
    AfcTestAccess::handle_status_update(backend, notification);
}

struct CommitFixture : LVGLTestFixture {
    MoonrakerClientMock client;
    MoonrakerAPIMock api;
    AmsBackendMock* backend = nullptr;

    CommitFixture() : api(client, get_printer_state()) {
        auto& ams = AmsState::instance();
        ams.clear_backends();
        ams.deinit_subjects();
        // AmsState::init_subjects observes PrinterState's print-state subject;
        // it must exist first or the observer attaches to nothing.
        get_printer_state().init_subjects(false);
        ams.init_subjects(false);

        // A previous test file's SpoolmanManager::deinit_subjects() may have
        // latched its shutdown flag — every static identity entry point
        // (cache_identity / find_identity / invalidate_identity) no-ops while
        // it is set. init_subjects() unlatches it.
        SpoolmanManager::instance().init_subjects();
        SpoolmanManager::clear_identity_cache();
    }

    ~CommitFixture() override {
        auto& ams = AmsState::instance();
        ams.set_moonraker_api(nullptr);
        ams.clear_backends();
        // Drain while AmsState's subjects are still alive; queued backend-event
        // syncs from this test must not leak into the next one.
        helix::ui::UpdateQueue::instance().drain();
        ams.deinit_subjects();
        SpoolmanManager::clear_identity_cache();
    }

    /// Install a mock backend + the mock API into AmsState, seed slot 0 with
    /// spoolman_id, and return the mock API (mirrors the wiring shape of
    /// test_consumption_sink.cpp / test_spoolman_identity_cache.cpp).
    MoonrakerAPIMock* setup(int spoolman_id) {
        return install(std::make_unique<AmsBackendMock>(4), spoolman_id);
    }

    void setup_refusing(int spoolman_id) {
        install(std::make_unique<RefusingMock>(4), spoolman_id);
    }

    /// Same, but with a backend whose manages_active_spool() reports true.
    MoonrakerAPIMock* setup_manages_active_spool(int spoolman_id) {
        return install(std::make_unique<ManagesActiveSpoolMock>(4), spoolman_id);
    }

  private:
    MoonrakerAPIMock* install(std::unique_ptr<AmsBackendMock> owned, int spoolman_id) {
        backend = owned.get();
        auto& ams = AmsState::instance();
        ams.set_backend(std::move(owned));
        ams.set_moonraker_api(&api);

        SlotInfo slot = backend->get_slot_info(0);
        slot.spoolman_id = spoolman_id;
        helix::test::apply_edit(*backend, 0, slot);
        return &api;
    }
};

/// An AFC backend behind CommitFixture's wiring, restarted from @p stored: lane
/// 0's record in both stores, the way every backend's start leaves it.
struct AfcCommitFixture : CommitFixture {
    // Emplaced once SettingsManager's subjects exist, and torn down before
    // CommitFixture's destructor clears AmsState.
    std::optional<helix::test::RegisteredBackend<helix::test::SentAfc>> registration;
    AmsBackendAfc* afc = nullptr;

    explicit AfcCommitFixture(const helix::ams::FilamentSlotOverride& stored) {
        SettingsManager::instance().init_subjects();
        registration.emplace(nullptr, nullptr);
        afc = &**registration;
        AfcTestAccess::initialize_slots(*afc, std::vector<std::string>{"lane1", "lane2"});
        AmsState::instance().set_moonraker_api(&api);

        {
            std::lock_guard<std::mutex> lock(AfcTestAccess::mutex(*afc));
            AfcTestAccess::overrides(*afc)[0] = stored;
        }
        helix::test::file_override_as_lane_records(*afc, 0, stored);
    }

    [[nodiscard]] helix::ams::LaneId lane() const {
        return registration->lane(0);
    }

    /// The same commit, answering with its result rather than requiring success.
    template <typename Change> [[nodiscard]] AmsError try_edit(Change change) {
        const SlotInfo original = afc->get_slot_info(0);
        SlotInfo edited = original;
        change(edited);
        return AmsState::instance().commit_slot_edit(0, original, edited);
    }

    /// Lane 0's stored record as it stands.
    [[nodiscard]] helix::ams::FilamentSlotOverride stored() const {
        std::lock_guard<std::mutex> lock(AfcTestAccess::mutex(*afc));
        const auto& overrides = AfcTestAccess::overrides(*afc);
        const auto kept = overrides.find(0);
        REQUIRE(kept != overrides.end());
        return kept->second;
    }
};

/// An AFC lane linked to spool 42 the way a restart leaves it: the stored
/// record in both stores, and firmware naming the same spool. @p stored must
/// name spool 42.
struct RestartedAfcLinkFixture : AfcCommitFixture {
    explicit RestartedAfcLinkFixture(
        const helix::ams::FilamentSlotOverride& stored = linked_record(42))
        : AfcCommitFixture(stored) {
        feed_afc_lane(*afc, "lane1", {{"prep", true}, {"status", "Loaded"}, {"spool_id", 42}});
        REQUIRE(helix::ams::resolve(helix::ams::lane_sources(lane())).spoolman_id == 42);
    }
};

} // namespace

TEST_CASE("context-menu clear wipes slot and clears server active spool",
          "[ams][commit][context-menu]") {
    CommitFixture f;
    f.setup(169);

    // Give the slot a material so the wipe itself is observable, not just the
    // unlink. The dispatch constructs its own cleared copy from get_slot_info.
    SlotInfo seeded = f.backend->get_slot_info(0);
    seeded.material = "PLA";
    helix::test::apply_edit(*f.backend, 0, seeded);

    // Server thinks 169 is active — the state bundle F2LNLQCC left dangling
    // when the quick-clear only wiped the backend slot.
    f.client.spoolman_mock().set_active_spool_id(169);
    REQUIRE(f.client.spoolman_mock().get_mock_active_spool_id() == 169);

    // Drive the actual context-menu dispatch the way both AMS panels do.
    REQUIRE(
        ui::ams_dispatch_backend_action(ui::AmsContextMenu::MenuAction::CLEAR_SPOOL, 0, nullptr));
    helix::ui::UpdateQueue::instance().drain();

    // REQUIRED: the backend slot was wiped...
    const SlotInfo after = f.backend->get_slot_info(0);
    REQUIRE(after.spoolman_id == 0);
    REQUIRE(after.material.empty());
    // ...AND the server-side active spool was cleared — the F2LNLQCC fix
    // (a restart must not re-assert the cleared spool).
    REQUIRE(f.client.spoolman_mock().get_mock_active_spool_id() == 0);
}

TEST_CASE("context-menu clear on the bypass sentinel names the external spool",
          "[ams][commit][context-menu][i18n]") {
    CommitFixture f;
    f.setup(169);

    // The external spool carries an assignment, and a lane carries one too, so
    // the clear has something to remove on both sides and "it was already
    // empty" cannot pass for "it was cleared".
    SlotInfo external;
    external.material = "PETG";
    external.spoolman_id = 42;
    AmsState::instance().commit_external_spool_edit(external);
    REQUIRE(AmsState::instance().get_external_spool_info().value_or(SlotInfo{}).material == "PETG");

    SlotInfo lane = f.backend->get_slot_info(0);
    lane.material = "PLA";
    helix::test::apply_edit(*f.backend, 0, lane);
    REQUIRE(f.backend->get_slot_info(0).material == "PLA");

    std::vector<std::string> notes;
    helix::ui::set_test_notification_info_hook(
        [&notes](const std::string& msg) { notes.push_back(msg); });

    REQUIRE(ui::ams_dispatch_backend_action(ui::AmsContextMenu::MenuAction::CLEAR_SPOOL,
                                            helix::ui::kExternalSpoolSlot, nullptr));
    // Said once Moonraker has answered.
    f.process_lvgl(20);
    helix::ui::UpdateQueue::instance().drain();

    helix::ui::set_test_notification_info_hook(nullptr);

    // The bypass spool has no number, so it is named rather than numbered.
    REQUIRE(notes.size() == 1);
    CHECK(notes[0] == "External spool cleared");
    CHECK(AmsState::instance().get_external_spool_info().value_or(SlotInfo{}).material.empty());
    // The sentinel is not an index into the backend: no lane was touched.
    CHECK(f.backend->get_slot_info(0).material == "PLA");
}

// The lane source model: what a commit records as the user's own declaration

TEST_CASE("an edit on a linked AFC lane shows the lane's resolved brand at once",
          "[ams][commit][lane][spoolman][afc][1653]") {
    RestartedAfcLinkFixture f;
    const AmsError err = f.try_edit([](SlotInfo& slot) {
        slot.color_rgb = 0xBCBCBC;
        slot.brand = "Sunlu";
    });
    CHECK(err.partially_applied);

    // On a linked lane the brand is the spool's, so the slot shows the spool's
    // brand as every later frame paints it.
    const helix::ams::ResolvedLane resolved =
        helix::ams::resolve(helix::ams::lane_sources(f.lane()));
    REQUIRE(resolved.brand == std::string("Polymaker"));
    CHECK(f.afc->get_slot_info(0).brand == *resolved.brand);
}

TEST_CASE("an edit that moves nothing the spool owns is not a partial save",
          "[ams][commit][lane][spoolman][afc][1653]") {
    // The spool's record states fields the slot has never shown. Taking them is
    // not the user losing anything they moved, so the save is whole.
    RestartedAfcLinkFixture f;
    helix::test::spool_states(*f.afc, 0, make_spool(42, "Polymaker", "PolyLite PLA", "PLA"));
    REQUIRE(f.afc->get_slot_info(0).spool_name.empty());

    const AmsError colour_only = f.try_edit([](SlotInfo& slot) { slot.color_rgb = 0xBCBCBC; });
    CHECK(colour_only.success());
    CHECK_FALSE(colour_only.partially_applied);
    CHECK(f.stored().spool_name == "PolyLite PLA");
}

TEST_CASE("the bypass feeding asserts the spool linked to it",
          "[ams][commit][spoolman_sync][bypass]") {
    // The backend switches lane spools itself, as AFC does, and has no lane for
    // the bypass spool.
    CommitFixture f;
    f.setup_manages_active_spool(9);
    f.backend->set_operation_delay(0);
    REQUIRE(f.backend->start().success());
    auto& ams = AmsState::instance();
    if (f.backend->is_filament_loaded()) {
        REQUIRE(f.backend->unload_filament(f.backend->get_current_slot()).success());
        f.backend->wait_for_operation_thread();
    }
    ams.sync_current_loaded_from_backend();
    helix::ui::UpdateQueue::instance().drain();

    // Linked while the bypass is not feeding: nothing to set yet.
    SlotInfo external;
    external.material = "ASA";
    external.spoolman_id = 151;
    ams.commit_external_spool_edit(external);
    f.client.spoolman_mock().set_active_spool_id(0);

    REQUIRE(f.backend->enable_bypass().success());
    ams.sync_current_loaded_from_backend();
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(f.backend->get_current_slot() == helix::ui::kExternalSpoolSlot);
    CHECK(f.client.spoolman_mock().get_mock_active_spool_id() == 151);
}

namespace {

/// A printer whose firmware or T<n> macros switch the active spool, staged on
/// PrinterState's discovery and the macro cache; both reset on destruction.
struct OwnedActiveSpoolFixture : CommitFixture {
    explicit OwnedActiveSpoolFixture(const nlohmann::json& objects,
                                     const nlohmann::json& config = nlohmann::json::object())
        : printer(objects, config) {}

    helix::test::ScopedPrinterDiscovery printer;

    /// Load lane 0 (linked to spool 9) from an empty active spool; the active
    /// spool afterwards.
    int load_and_sync() {
        setup(9);
        backend->set_operation_delay(0);
        REQUIRE(backend->start().success());
        client.spoolman_mock().set_active_spool_id(0);
        AmsState::instance().sync_current_loaded_from_backend();
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(backend->get_current_slot() == 0);
        return client.spoolman_mock().get_mock_active_spool_id();
    }
};

} // namespace

TEST_CASE("a lane load leaves the active spool to T<n> macros that set it",
          "[ams][commit][spoolman_sync][plugin_filament]") {
    OwnedActiveSpoolFixture f(
        nlohmann::json::array({"toolhead", "extruder", "gcode_macro T0", "gcode_macro T1"}),
        nlohmann::json{
            {"gcode_macro T0", {{"gcode", "SET_ACTIVE_SPOOL ID=3\nACTIVATE_EXTRUDER"}}}});
    CHECK(f.load_and_sync() == 0);
}

TEST_CASE("a lane load sets the active spool when nothing else switches it",
          "[ams][commit][spoolman_sync][plugin_filament]") {
    OwnedActiveSpoolFixture f(nlohmann::json::array({"toolhead", "extruder", "gcode_macro T0"}),
                              nlohmann::json{{"gcode_macro T0", {{"gcode", "ACTIVATE_EXTRUDER"}}}});
    CHECK(f.load_and_sync() == 9);
}

TEST_CASE("linking the loaded lane leaves the active spool to SpoolLink firmware",
          "[ams][commit][spoolman_sync][plugin_filament]") {
    OwnedActiveSpoolFixture f(helix::test::spoollink_printer_objects());
    f.setup(0);
    f.backend->set_operation_delay(0);
    REQUIRE(f.backend->start().success());
    REQUIRE(f.backend->slot_is_actively_loaded(0));
    f.client.spoolman_mock().set_active_spool_id(5);

    SlotInfo original = f.backend->get_slot_info(0);
    SlotInfo linked = original;
    linked.spoolman_id = 147;
    REQUIRE(AmsState::instance().commit_slot_edit(0, original, linked).success());
    CHECK(f.backend->get_slot_info(0).spoolman_id == 147);
    CHECK(f.client.spoolman_mock().get_mock_active_spool_id() == 5);

    INFO("an unlink still clears: no firmware drops a link Moonraker holds");
    f.client.spoolman_mock().set_active_spool_id(147);
    SlotInfo unlinked = linked;
    unlinked.spoolman_id = 0;
    REQUIRE(AmsState::instance().commit_slot_edit(0, linked, unlinked).success());
    helix::ui::UpdateQueue::instance().drain();
    CHECK(f.client.spoolman_mock().get_mock_active_spool_id() == 0);
}

TEST_CASE("a refused edit of the loaded lane leaves the active spool alone",
          "[ams][commit][spoolman_sync]") {
    CommitFixture f;
    f.setup_refusing(9);
    f.backend->set_operation_delay(0);
    REQUIRE(f.backend->start().success());
    REQUIRE(f.backend->slot_is_actively_loaded(0));
    f.client.spoolman_mock().set_active_spool_id(5);

    static_cast<RefusingMock*>(f.backend)->refuses = true;
    const SlotInfo original = f.backend->get_slot_info(0);
    SlotInfo linked = original;
    linked.spoolman_id = 147;
    REQUIRE_FALSE(AmsState::instance().commit_slot_edit(0, original, linked).success());
    CHECK(f.client.spoolman_mock().get_mock_active_spool_id() == 5);
}

TEST_CASE("tearing down the backends empties the lane store", "[ams][commit][lane]") {
    CommitFixture f;
    f.setup(0);
    const SlotInfo original = f.backend->get_slot_info(0);
    SlotInfo edited = original;
    edited.color_rgb = 0xBCBCBC;
    REQUIRE(AmsState::instance().commit_slot_edit(0, original, edited).success());
    REQUIRE_FALSE(helix::ams::known_lanes().empty());

    // The next printer's first backend takes this one's index, so a lane that
    // outlived its backend would be read as a statement about other hardware.
    AmsState::instance().clear_backends();
    CHECK(helix::ams::known_lanes().empty());
}

TEST_CASE("a relink drops the previous spool's catalog pick and Spoolman details",
          "[ams][commit][lane][spoolman][1653]") {
    CommitFixture f;
    f.setup(42);
    SlotInfo linked = f.backend->get_slot_info(0);
    linked.catalog_id = "sunlu-pla-plus-2-0";
    linked.product_name = "PLA+ 2.0";
    helix::test::apply_edit(*f.backend, 0, linked);
    helix::ams::Observation spoolman(helix::ams::ObservationSource::Spoolman);
    spoolman.spoolman_id = 42;
    spoolman.brand = "Polymaker";
    helix::ams::ingest(lane_of(0), spoolman);

    const SlotInfo original = f.backend->get_slot_info(0);
    REQUIRE(original.catalog_id == "sunlu-pla-plus-2-0");
    SlotInfo relinked = original;
    relinked.spoolman_id = 99;
    REQUIRE(AmsState::instance().commit_slot_edit(0, original, relinked).success());

    const SlotInfo after = f.backend->get_slot_info(0);
    CHECK(after.spoolman_id == 99);
    CHECK(after.catalog_id.empty());
    CHECK(after.product_name.empty());
    CHECK_FALSE(helix::ams::lane_sources(lane_of(0)).spoolman.has_value());
}
