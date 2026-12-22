// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/mock_bypass.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "filament_display_name.h"
#include "lane_resolver.h"
#include "lane_source_store.h"
#include "lvgl.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_spoolman.h"
#include "printer_capabilities_state.h"
#include "printer_state.h"
#include "spoolman_manager.h"
#include "spoolman_slot_saver.h"
#include "spoolman_types.h"

#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

// TestAccess — the identity cache has no public reset, and the 5s refresh
// debounce has to be defeated to poll twice inside one test (L065: friend class,
// no test-only methods on the production class).

class SpoolmanIdentityTestAccess {
  public:
    static void reset(SpoolmanManager& m) {
        // Another test file's deinit_subjects() may have latched the shutdown
        // flag; every identity entry point no-ops while it is set.
        SpoolmanManager::s_shutdown_flag.store(false, std::memory_order_release);
        std::lock_guard<std::recursive_mutex> lock(m.mutex_);
        m.identity_cache_.clear();
        m.identity_unresolvable_.clear();
        m.api_ = nullptr;
        m.last_refresh_ms_ = 0;
        m.consecutive_failures_ = 0;
        m.cb_open_ = false;
        m.cb_tripped_at_ms_ = 0;
        m.unavailable_notified_ = false;
        if (m.poll_timer_ != nullptr && lv_is_initialized()) {
            lv_timer_delete(m.poll_timer_);
        }
        m.poll_timer_ = nullptr;
        m.poll_refcount_ = 0;
    }

    /// init_subjects() is idempotent by design, so a prior test file's call
    /// leaves the availability observer bound to a stale run. Re-arm it.
    static void rewire_subjects(SpoolmanManager& m) {
        {
            std::lock_guard<std::recursive_mutex> lock(m.mutex_);
            m.print_state_observer_.reset();
            m.spoolman_availability_observer_.reset();
            m.initialized_ = false;
        }
        m.init_subjects();
    }

    /// refresh_spoolman_weights() debounces itself for 5s; tests poll twice.
    static void clear_debounce(SpoolmanManager& m) {
        std::lock_guard<std::recursive_mutex> lock(m.mutex_);
        m.last_refresh_ms_ = 0;
    }

    /// The availability observer is bound by XML name and is silently skipped
    /// when the lookup misses — assert it exists before relying on it.
    static bool observes_availability(SpoolmanManager& m) {
        return m.spoolman_availability_observer_.get() != nullptr;
    }

    static size_t cache_size(SpoolmanManager& m) {
        std::lock_guard<std::recursive_mutex> lock(m.mutex_);
        return m.identity_cache_.size();
    }
};

using IdTA = SpoolmanIdentityTestAccess;

namespace {

SpoolInfo make_spool(int id, std::string vendor, std::string filament_name, std::string material) {
    SpoolInfo spool;
    spool.id = id;
    spool.vendor = std::move(vendor);
    // parse_spool_info() puts Spoolman's filament.name in color_name — the
    // conflation the cache reads through. See identity_from_spool().
    spool.filament_name = std::move(filament_name);
    spool.material = std::move(material);
    spool.color_hex = "FFB6C1";
    spool.filament_id = 300 + id;
    spool.vendor_id = 400 + id;
    spool.remaining_weight_g = 850.0;
    spool.initial_weight_g = 1000.0;
    return spool;
}

std::string material_text() {
    return std::string(
        lv_subject_get_string(AmsState::instance().get_current_material_text_subject()));
}

} // namespace

// Fixture

class IdentityCacheFixture : public LVGLTestFixture {
  public:
    IdentityCacheFixture() {
        get_printer_state().init_subjects(false);
        // AmsState's subjects too: the identity tests assert on
        // slots_version, and bump_slots_version()'s get+set on a
        // never-initialized lv_subject_t warns and DROPS both writes — the
        // counter stays 0 while the cache still fills, and the test fails as
        // 0 > 0. In-family an earlier case's ams.init_subjects(false) hides
        // this (shard composition, not scheduling, is the flake); run alone
        // at case granularity nothing initializes the subject. Production
        // cannot hit this (subject_initializer brings AmsState up before
        // SpoolmanManager can poll), so this is test self-sufficiency, not a
        // product fix — the file asserts on AmsState state, so the file owns
        // initializing it.
        AmsState::instance().init_subjects(true);
        IdTA::reset(SpoolmanManager::instance());
        AmsState::instance().clear_external_spool_info();
        helix::ui::UpdateQueue::instance().drain();
    }

    ~IdentityCacheFixture() override {
        AmsState::instance().clear_backends();
        AmsState::instance().clear_external_spool_info();
        IdTA::reset(SpoolmanManager::instance());
        helix::ui::UpdateQueue::instance().drain();
    }

    void set_spoolman_available(bool available) {
        get_printer_state().capabilities_state().set_spoolman_available(available);
        helix::ui::UpdateQueue::instance().drain();
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain();
    }
};

TEST_CASE_METHOD(IdentityCacheFixture, "SpoolmanManager identity: an id's life in the cache",
                 "[spoolman][identity]") {
    CHECK_FALSE(SpoolmanManager::find_identity(7).has_value());
    CHECK_FALSE(SpoolmanManager::find_identity(0).has_value());
    CHECK_FALSE(SpoolmanManager::find_identity(-1).has_value());

    // Ids and a color hex cannot name a filament; caching them would block the
    // next, better record.
    SpoolInfo bare;
    bare.id = 7;
    bare.color_hex = "112233";
    bare.filament_id = 5;
    bare.vendor_id = 6;
    SpoolmanManager::cache_identity(bare);
    CHECK_FALSE(SpoolmanManager::find_identity(7).has_value());

    // Stored once: a later poll's record does not replace it.
    SpoolmanManager::cache_identity(make_spool(7, "Polymaker", "PolyTerra Ambrosia Pink", "PLA"));
    SpoolmanManager::cache_identity(make_spool(7, "eSUN", "Silk Blue", "PETG"));
    auto stored = SpoolmanManager::find_identity(7);
    REQUIRE(stored.has_value());
    CHECK(stored->vendor == "Polymaker");
    CHECK(stored->filament_name == "PolyTerra Ambrosia Pink");
    CHECK(stored->material == "PLA");
    CHECK(stored->filament_id == 307);
    CHECK(stored->vendor_id == 407);
    CHECK(IdTA::cache_size(SpoolmanManager::instance()) == 1);

    // Unresolvable until a real record proves the id came back.
    SpoolmanManager::note_identity_unresolvable(7);
    CHECK(SpoolmanManager::is_identity_unresolvable(7));
    CHECK_FALSE(SpoolmanManager::find_identity(7).has_value());
    SpoolmanManager::cache_identity(make_spool(7, "eSUN", "Silk Blue", "PETG"));
    CHECK_FALSE(SpoolmanManager::is_identity_unresolvable(7));
    REQUIRE(SpoolmanManager::find_identity(7).has_value());
    CHECK(SpoolmanManager::find_identity(7)->vendor == "eSUN");

    // Invalidating drops exactly one id, and lifts an unresolvable mark.
    SpoolmanManager::cache_identity(make_spool(2, "eSUN", "Silk Blue", "PETG"));
    SpoolmanManager::note_identity_unresolvable(3);
    SpoolmanManager::invalidate_identity(7);
    CHECK_FALSE(SpoolmanManager::find_identity(7).has_value());
    CHECK(SpoolmanManager::find_identity(2).has_value());
    CHECK(SpoolmanManager::is_identity_unresolvable(3));
    SpoolmanManager::invalidate_identity(3);
    CHECK_FALSE(SpoolmanManager::is_identity_unresolvable(3));
}

TEST_CASE_METHOD(IdentityCacheFixture,
                 "SpoolmanManager identity: cleared when printer_has_spoolman goes 0",
                 "[spoolman][identity]") {
    // Start from a Spoolman that is available, whatever an earlier case left
    // behind: the observer fires on attach, and a 0 delivered there would clear
    // the cache before the transition under test ever happens.
    set_spoolman_available(true);
    IdTA::rewire_subjects(SpoolmanManager::instance());
    REQUIRE(IdTA::observes_availability(SpoolmanManager::instance()));
    drain();

    SpoolmanManager::cache_identity(make_spool(1, "Polymaker", "Ambrosia Pink", "PLA"));
    SpoolmanManager::note_identity_unresolvable(2);
    REQUIRE(SpoolmanManager::find_identity(1).has_value());
    REQUIRE(SpoolmanManager::is_identity_unresolvable(2));

    // Spoolman disappeared — the same force-stop path that kills the poll timer
    // must drop the cache, or a printer switch would keep serving names from the
    // previous Spoolman.
    set_spoolman_available(false);
    drain(); // the setter defers the subject write, and observe<int>() defers the handler

    CHECK_FALSE(SpoolmanManager::find_identity(1).has_value());
    CHECK_FALSE(SpoolmanManager::is_identity_unresolvable(2));
    CHECK(IdTA::cache_size(SpoolmanManager::instance()) == 0);
}

TEST_CASE_METHOD(IdentityCacheFixture,
                 "SpoolmanManager identity: a user edit invalidates the spool",
                 "[spoolman][identity][slot_saver]") {
    MoonrakerClientMock client;
    MoonrakerAPIMock api(client, get_printer_state());

    SpoolmanManager::cache_identity(make_spool(42, "Polymaker", "Ambrosia Pink", "PLA"));
    SpoolmanManager::cache_identity(make_spool(43, "eSUN", "Silk Blue", "PETG"));
    REQUIRE(SpoolmanManager::find_identity(42).has_value());

    SlotInfo original;
    original.slot_index = 0;
    original.spoolman_id = 42;
    original.brand = "Polymaker";
    original.material = "PLA";
    original.color_rgb = 0xFFB6C1;

    SlotInfo edited = original;
    edited.brand = "Prusament";

    bool completed = false;
    SpoolmanSlotSaver saver(&api);
    // UnlinkLocalOnly completes synchronously without touching Spoolman, which
    // is the cheapest way to drive save()'s single completion funnel.
    saver.save(original, edited, SpoolmanSlotSaver::LinkIntent::UnlinkLocalOnly,
               [&completed](const SaveResult& r) { completed = r.success; });

    CHECK(completed);
    CHECK_FALSE(SpoolmanManager::find_identity(42).has_value());
    // Untouched spools keep their cached identity.
    CHECK(SpoolmanManager::find_identity(43).has_value());
}

namespace {

/// Wire a mock backend + mock API into the singletons the poll reaches through.
struct PollHarness {
    MoonrakerClientMock client;
    MoonrakerAPIMock api;
    AmsBackendMock* backend = nullptr;

    PollHarness() : api(client, get_printer_state()) {
        auto owned = std::make_unique<AmsBackendMock>(4);
        backend = owned.get();
        AmsState::instance().set_backend(std::move(owned));
        SpoolmanManager::instance().set_api(&api);
    }

    void poll() {
        IdTA::clear_debounce(SpoolmanManager::instance());
        SpoolmanManager::instance().refresh_spoolman_weights();
        helix::ui::UpdateQueue::instance().drain();
    }
};

} // namespace

TEST_CASE_METHOD(
    IdentityCacheFixture,
    "SpoolmanManager identity: the weight poll fills identity and leaves the slot alone",
    "[spoolman][identity]") {
    set_spoolman_available(true);
    PollHarness h;

    SlotInfo before = h.backend->get_slot_info(0);
    before.spoolman_id = 1; // mock spool 1: Polymaker / "Jet Black" / PLA
    before.remaining_weight_g = 111.0f;
    before.total_weight_g = 111.0f;
    helix::test::apply_edit(*h.backend, 0, before);
    before = h.backend->get_slot_info(0);

    REQUIRE_FALSE(SpoolmanManager::find_identity(1).has_value());

    h.poll();

    // Identity landed, from a record the poll was already fetching.
    auto id = SpoolmanManager::find_identity(1);
    REQUIRE(id.has_value());
    CHECK(id->vendor == "Polymaker");
    CHECK(id->filament_name == "Jet Black");
    CHECK(id->material == "PLA");

    // Weight, the thing the poll is actually for, still landed. The lane's
    // Spoolman record is where: the mock keeps no cached slot to repaint, so
    // the slot struct itself is not a render of the lane.
    SlotInfo after = h.backend->get_slot_info(0);
    const auto shown = helix::ams::resolve(helix::ams::lane_sources(h.backend->lane_id(0)));
    REQUIRE(shown.remaining_weight_g.has_value());
    CHECK(*shown.remaining_weight_g == Catch::Approx(850.0f));
    CHECK(shown.total_weight_g == Catch::Approx(1000.0f));

    // ...and NOTHING Spoolman-derived reached the slot. Identity in SlotInfo
    // would re-enter the persist=false quarantine the weight poll depends on.
    CHECK(after.brand == before.brand);
    CHECK(after.spool_name == before.spool_name);
    CHECK(after.color_name == before.color_name);
    CHECK(after.material == before.material);
    CHECK(after.color_rgb == before.color_rgb);
    CHECK(after.spoolman_filament_id == before.spoolman_filament_id);
    CHECK(after.spoolman_vendor_id == before.spoolman_vendor_id);

    // A cached identity does not stop the weight polling.
    for (auto& spool : h.client.spoolman_mock().get_mock_spools()) {
        if (spool.id == 1) {
            spool.remaining_weight_g = 610.0;
        }
    }
    h.poll();
    CHECK(helix::ams::resolve(helix::ams::lane_sources(h.backend->lane_id(0))).remaining_weight_g ==
          Catch::Approx(610.0f));
}

TEST_CASE_METHOD(IdentityCacheFixture,
                 "SpoolmanManager identity: a spool Spoolman does not have is not polled again",
                 "[spoolman][identity]") {
    set_spoolman_available(true);
    PollHarness h;

    SlotInfo slot = h.backend->get_slot_info(0);
    slot.spoolman_id = 900; // no such spool in the mock inventory
    slot.remaining_weight_g = 111.0f;
    slot.total_weight_g = 111.0f;
    helix::test::apply_edit(*h.backend, 0, slot);

    h.poll();

    CHECK(SpoolmanManager::is_identity_unresolvable(900));
    CHECK_FALSE(SpoolmanManager::find_identity(900).has_value());

    // Make the id resolvable behind the manager's back. If the second poll still
    // issued a request, a Spoolman record would file. It must not, because a
    // known-dead id is skipped before the request is made.
    h.client.spoolman_mock().get_mock_spools().push_back(
        make_spool(900, "Polymaker", "Ambrosia Pink", "PLA"));

    h.poll();

    CHECK_FALSE(helix::ams::lane_sources(h.backend->lane_id(0)).spoolman.has_value());
    CHECK_FALSE(SpoolmanManager::find_identity(900).has_value());

    // The escape hatch: an explicit invalidation lets it be polled again.
    SpoolmanManager::invalidate_identity(900);
    h.poll();

    CHECK(helix::ams::resolve(helix::ams::lane_sources(h.backend->lane_id(0))).remaining_weight_g ==
          Catch::Approx(850.0f));
    CHECK(SpoolmanManager::find_identity(900).has_value());
}

TEST_CASE_METHOD(IdentityCacheFixture,
                 "AmsState label: an AFC slot reads the Spoolman name, not the color algorithm",
                 "[spoolman][identity][ams]") {
    enum class Cache { Cold, Holds77, Dropped, Unresolvable };
    constexpr uint32_t kPink = 0xFFB6C1;
    // The word the color algorithm would give the slot.
    const std::string algorithmic = helix::get_color_name_from_hex(kPink);
    REQUIRE_FALSE(algorithmic.empty());
    struct Row {
        const char* what;
        Cache cache;
        int spool_id;
        const char* spool_name;
        const char* brand;
        std::string label;
    };
    const Row row = GENERATE_COPY(values<Row>({
        {"cold cache: the firmware name", Cache::Cold, 77, "Ambrosia Pink", "",
         "Ambrosia Pink PLA"},
        {"Spoolman supplies the brand AFC cannot", Cache::Holds77, 77, "Ambrosia Pink", "",
         "Polymaker Ambrosia Pink PLA"},
        {"Spoolman gone again", Cache::Dropped, 77, "Ambrosia Pink", "", "Ambrosia Pink PLA"},
        {"spool deleted", Cache::Unresolvable, 77, "Ambrosia Pink", "", "Ambrosia Pink PLA"},
        {"a slot with no spool id takes nothing cached", Cache::Holds77, 0, "Ambrosia Pink", "",
         "Ambrosia Pink PLA"},
        {"no name anywhere", Cache::Cold, 77, "", "", algorithmic + " PLA"},
        {"a user override outranks Spoolman", Cache::Holds77, 77, "Shop Reload", "House Brand",
         "House Brand Shop Reload PLA"},
    }));
    INFO(row.what);
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    auto owned = std::make_unique<AmsBackendMock>(4);
    auto* backend = owned.get();
    ams.set_backend(std::move(owned));
    REQUIRE(backend->is_filament_loaded());
    REQUIRE(backend->get_current_slot() == 0);

    // AFC firmware gives a filament name and a material, never a brand or a
    // color name.
    SlotInfo slot = backend->get_slot_info(0);
    slot.spoolman_id = row.spool_id;
    slot.spool_name = row.spool_name;
    slot.brand = row.brand;
    slot.color_name.clear();
    slot.material = "PLA";
    slot.color_rgb = kPink;
    helix::test::apply_edit(*backend, 0, slot);

    if (row.cache == Cache::Unresolvable)
        SpoolmanManager::note_identity_unresolvable(77);
    if (row.cache == Cache::Holds77 || row.cache == Cache::Dropped)
        SpoolmanManager::cache_identity(make_spool(77, "Polymaker", "Ambrosia Pink", "PLA"));
    ams.sync_current_loaded_from_backend();
    if (row.cache == Cache::Dropped) {
        REQUIRE(material_text() == "Polymaker Ambrosia Pink PLA");
        SpoolmanManager::clear_identity_cache();
        ams.sync_current_loaded_from_backend();
    }
    CHECK(material_text() == row.label);

    // With nothing at all to say, still never blank.
    slot.spool_name.clear();
    slot.brand.clear();
    slot.material.clear();
    slot.color_rgb = 0;
    helix::test::apply_edit(*backend, 0, slot);
    ams.sync_current_loaded_from_backend();
    CHECK_FALSE(material_text().empty());

    ams.clear_backends();
    ams.deinit_subjects();
}

TEST_CASE_METHOD(IdentityCacheFixture,
                 "AmsState label: the bypass card uses the same resolver and keeps its wording",
                 "[spoolman][identity][ams]") {
    constexpr uint32_t kPink = 0xFFB6C1;
    struct Row {
        const char* what;
        bool external_spool;
        int spool_id; // 55 is cached below
        std::string label;
    };
    const Row row = GENERATE_COPY(values<Row>({
        {"a color alone", true, 0, helix::get_color_name_from_hex(kPink) + " PLA"},
        {"no external spool: the card's own wording", false, 0, std::string(lv_tr("External"))},
        {"the cached identity", true, 55, "Polymaker Ambrosia Pink PLA"},
    }));
    INFO(row.what);
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    auto owned = std::make_unique<AmsBackendMock>(4);
    auto* backend = owned.get();
    ams.set_backend(std::move(owned));
    // enable_bypass() needs a started backend; the default "idle" scenario
    // spawns no thread.
    REQUIRE(backend->start().success());
    REQUIRE(helix::test::unload_for_bypass(*backend));
    REQUIRE(backend->enable_bypass().success());
    REQUIRE(backend->is_bypass_active());

    SpoolmanManager::cache_identity(make_spool(55, "Polymaker", "Ambrosia Pink", "PLA"));
    if (row.external_spool) {
        SlotInfo ext;
        ext.slot_index = -2;
        ext.global_index = -2;
        ext.spoolman_id = row.spool_id;
        ext.color_rgb = kPink;
        ext.material = "PLA";
        helix::AmsStateTestAccess::seed_external_spool(ext);
    } else {
        ams.clear_external_spool_info();
    }
    ams.sync_current_loaded_from_backend();
    CHECK(material_text() == row.label);

    ams.clear_backends();
    ams.deinit_subjects();
}

TEST_CASE_METHOD(IdentityCacheFixture,
                 "SpoolmanManager identity: only a newly learned identity refreshes labels",
                 "[spoolman][identity][1264]") {
    set_spoolman_available(true);
    PollHarness h;

    SlotInfo slot = h.backend->get_slot_info(0);
    slot.spoolman_id = 1;
    // Exactly what mock spool 1 reports: the weights-unchanged early return fires.
    slot.remaining_weight_g = 850.0f;
    slot.total_weight_g = 1000.0f;
    helix::test::apply_edit(*h.backend, 0, slot);

    lv_subject_t* version = AmsState::instance().get_slots_version_subject();
    const int before = lv_subject_get_int(version);
    // cache_size(), not find_identity(): that one is lookup-or-fetch, and its
    // deferred fill would land inside the poll's drain (#1403).
    REQUIRE(IdTA::cache_size(SpoolmanManager::instance()) == 0);

    h.poll();
    REQUIRE(SpoolmanManager::find_identity(1).has_value());
    const int settled = lv_subject_get_int(version);
    CHECK(settled > before);

    h.poll(); // nothing new
    CHECK(lv_subject_get_int(version) == settled);
}

TEST_CASE_METHOD(IdentityCacheFixture,
                 "SpoolmanManager identity: an identity relearned for an unchanged lane renames "
                 "the slot card",
                 "[spoolman][identity][slot_name]") {
    // Spoolman drops out and comes back: the identity cache empties, but the
    // lane's filed record is the one the next poll returns, so no slot write
    // carries the name back. Only the identity arriving can.
    set_spoolman_available(true);
    PollHarness h;

    SlotInfo slot = h.backend->get_slot_info(0);
    slot.spoolman_id = 1;
    slot.spool_name.clear();
    slot.brand.clear();
    slot.color_name.clear();
    slot.remaining_weight_g = 850.0f;
    slot.total_weight_g = 1000.0f;
    helix::test::apply_edit(*h.backend, 0, slot);
    AmsState::instance().sync_from_backend();
    lv_subject_t* name = AmsState::instance().get_slot_name_subject(0);
    REQUIRE(name != nullptr);
    REQUIRE(std::string(lv_subject_get_string(name)).empty());

    // A lane only Spoolman can name picks the vendor up when the identity
    // lands, with no slot change to carry it.
    h.poll();
    const auto identity = SpoolmanManager::find_identity(1);
    REQUIRE(identity.has_value());
    REQUIRE_FALSE(identity->vendor.empty());
    const std::string learned(lv_subject_get_string(name));
    REQUIRE(learned == identity->vendor);

    SpoolmanManager::clear_identity_cache();
    AmsState::instance().sync_from_backend();
    // The slot itself carries no name: only the identity can supply one.
    REQUIRE(std::string(lv_subject_get_string(name)).empty());

    h.poll();
    CHECK(std::string(lv_subject_get_string(name)) == learned);
}
