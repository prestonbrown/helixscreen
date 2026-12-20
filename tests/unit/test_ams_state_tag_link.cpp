// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// A lane whose tag names a Spoolman spool, through AmsState: the lookup, the
// link committed as a pick commits it, and the toasts.

#include "../lvgl_test_fixture.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/in_memory_spool_tag_pairings.h"
#include "../ui_test_utils.h"
#include "ams_backend_mock.h"
#include "ams_spoolman_tag_links.h"
#include "ams_state.h"
#include "ams_tag_reading.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_spoolman.h"
#include "printer_capabilities_state.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "spoolman_manager.h"
#include "spoolman_types.h"

#include <map>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

constexpr int kTaggedSpool = 4242;
constexpr int kOtherSpool = 4243;
constexpr int kMissingSpool = 98765;

/// A mock whose slots' tags name the spools a test sets.
class TaggedMock : public AmsBackendMock, public ISpoolmanTagLinks {
  public:
    using AmsBackendMock::AmsBackendMock;
    [[nodiscard]] void* capability(helix::TypeTag tag) override {
        if (tag == helix::type_tag<ISpoolmanTagLinks>()) {
            return static_cast<ISpoolmanTagLinks*>(this);
        }
        return AmsBackendMock::capability(tag);
    }

    [[nodiscard]] std::optional<ams::TagReading> tag_reading(int slot_index) const override {
        auto it = tag_ids.find(slot_index);
        if (it == tag_ids.end()) {
            return std::nullopt;
        }
        ams::TagReading reading;
        reading.spoolman_id = it->second;
        return reading;
    }

    /// A Lane Status Surface reader's tag on the lane, by UID.
    [[nodiscard]] std::optional<lane_tags::LaneTag> lane_tag(int slot_index) const override {
        auto it = lane_uids.find(slot_index);
        if (it == lane_uids.end()) {
            return std::nullopt;
        }
        return lane_tags::LaneTag{true, it->second, shared_lanes.count(slot_index) != 0};
    }

    [[nodiscard]] bool tags_name_spoolman_spools() const override {
        return true;
    }

    /// The unit as a box off the bus reports it: absent, its bays placeholders
    /// that read empty.
    [[nodiscard]] AmsSystemInfo get_system_info() const override {
        AmsSystemInfo info = AmsBackendMock::get_system_info();
        if (unit_absent && !info.units.empty()) {
            info.units[0].absent = true;
            for (auto& slot : info.units[0].slots) {
                slot.status = SlotStatus::EMPTY;
            }
        }
        return info;
    }

    std::map<int, int> tag_ids;
    std::map<int, std::string> lane_uids;
    /// Lanes whose reader serves other lanes too.
    std::set<int> shared_lanes;
    bool unit_absent = false;
};

SpoolInfo make_spool(int id, std::string vendor) {
    SpoolInfo spool;
    spool.id = id;
    spool.vendor = std::move(vendor);
    spool.filament_name = "Galaxy Black";
    spool.material = "PETG";
    spool.color_hex = "1A1A1A";
    spool.filament_id = 300 + id;
    spool.vendor_id = 400 + id;
    spool.remaining_weight_g = 850.0;
    spool.initial_weight_g = 1000.0;
    return spool;
}

int count_containing(const std::vector<std::string>& msgs, const std::string& needle) {
    int n = 0;
    for (const auto& m : msgs) {
        if (m.find(needle) != std::string::npos) {
            ++n;
        }
    }
    return n;
}

struct TagLinkFixture : LVGLTestFixture {
    MoonrakerClientMock client;
    MoonrakerAPIMock api;
    TaggedMock* backend = nullptr;
    std::vector<std::string> warnings;
    std::vector<std::string> infos;

    TagLinkFixture() : api(client, get_printer_state()) {
        auto& ams = AmsState::instance();
        ams.clear_backends();
        ams.deinit_subjects();
        get_printer_state().init_subjects(false);
        ams.init_subjects(false);
        SpoolmanManager::instance().init_subjects();
        SpoolmanManager::clear_identity_cache();
        SettingsManager::instance().init_subjects();
        SettingsManager::instance().set_ams_tag_links_spoolman(true);
        set_spoolman_available(true);

        client.spoolman_mock().get_mock_spools().push_back(make_spool(kTaggedSpool, "Prusament"));
        client.spoolman_mock().get_mock_spools().push_back(make_spool(kOtherSpool, "Sunlu"));

        auto owned = std::make_unique<TaggedMock>(4);
        backend = owned.get();
        ams.set_backend(std::move(owned));
        ams.set_moonraker_api(&api);

        SlotInfo slot = backend->get_slot_info(0);
        slot.spoolman_id = 0;
        helix::test::apply_edit(*backend, 0, slot);
        backend->force_slot_status(0, SlotStatus::AVAILABLE);

        ui::set_test_notification_warning_hook(
            [this](const std::string& msg) { warnings.push_back(msg); });
        ui::set_test_notification_info_hook(
            [this](const std::string& msg) { infos.push_back(msg); });
    }

    ~TagLinkFixture() override {
        ui::set_test_notification_warning_hook(nullptr);
        ui::set_test_notification_info_hook(nullptr);
        AmsState::instance().set_spool_tag_pairings(nullptr);
        SettingsManager::instance().set_ams_tag_links_spoolman(true);
        set_spoolman_available(false);
        auto& ams = AmsState::instance();
        ams.set_moonraker_api(nullptr);
        ams.clear_backends();
        ui::UpdateQueue::instance().drain();
        ams.deinit_subjects();
        SpoolmanManager::clear_identity_cache();
    }

    /// The capability lands through the update queue.
    static void set_spoolman_available(bool available) {
        get_printer_state().capabilities_state().set_spoolman_available(available);
        ui::UpdateQueue::instance().drain();
    }

    /// One status frame, and whatever it queued.
    void frame() {
        AmsStateTestAccess::backend_frame(AmsState::instance());
        ui::UpdateQueue::instance().drain();
    }

    /// The spool leaves slot 0, and one comes back whose tag names @p tag.
    void insert(std::optional<int> tag) {
        backend->tag_ids.erase(0);
        backend->force_slot_status(0, SlotStatus::EMPTY);
        frame();
        if (tag) {
            backend->tag_ids[0] = *tag;
        }
        backend->force_slot_status(0, SlotStatus::AVAILABLE);
        frame();
    }

    /// The spool leaves slot 0, and one comes back whose tag reads @p uid on
    /// the lane's reader and names no spool.
    void insert_uid(const std::string& uid) {
        backend->tag_ids.erase(0);
        backend->lane_uids.erase(0);
        backend->force_slot_status(0, SlotStatus::EMPTY);
        frame();
        backend->lane_uids[0] = uid;
        backend->force_slot_status(0, SlotStatus::AVAILABLE);
        frame();
        // The pairing's answer re-reads the lanes itself, with no frame after it.
        ui::UpdateQueue::instance().drain_until_empty();
    }

    /// Pairings kept in memory, handed to AmsState.
    std::shared_ptr<helix::test::InMemorySpoolTagPairings> use_pairings() {
        auto store = std::make_shared<helix::test::InMemorySpoolTagPairings>();
        AmsState::instance().set_spool_tag_pairings(store);
        return store;
    }

    /// The user links slot 0 to @p spool_id in HelixScreen.
    void pick(int spool_id) {
        REQUIRE(AmsState::instance()
                    .link_spool_to_slot(0, make_spool(spool_id, "Sunlu"), SlotEditOrigin::User)
                    .error.success());
        frame();
    }

    [[nodiscard]] int linked() const {
        return backend->get_slot_info(0).spoolman_id;
    }
};

} // namespace

TEST_CASE_METHOD(TagLinkFixture, "a tag naming a Spoolman spool links its lane like a pick",
                 "[ams][tag_link]") {
    REQUIRE(linked() == 0);
    insert(kTaggedSpool);

    const SlotInfo slot = backend->get_slot_info(0);
    CHECK(slot.spoolman_id == kTaggedSpool);
    CHECK(slot.brand == "Prusament");
    CHECK(slot.material == "PETG");
    CHECK(count_containing(infos, "#" + std::to_string(kTaggedSpool)) == 1);
    CHECK(warnings.empty());
}

TEST_CASE_METHOD(TagLinkFixture, "a tag seen on a lane holding a registry spool leaves it",
                 "[ams][tag_link][local_spools]") {
    SlotInfo slot = backend->get_slot_info(0);
    helix::set_spool_link(slot, helix::LinkedSpool::local(7));
    REQUIRE(helix::test::apply_edit(*backend, 0, slot).success());
    REQUIRE(backend->get_slot_info(0).local_spool_id == 7);

    backend->tag_ids[0] = kTaggedSpool;
    frame();
    frame();

    CHECK(backend->get_slot_info(0).local_spool_id == 7);
    CHECK(linked() == 0);
    CHECK(infos.empty());
    CHECK(warnings.empty());
}

TEST_CASE_METHOD(TagLinkFixture, "a new insert's tag replaces the lane's link", "[ams][tag_link]") {
    insert(kTaggedSpool);
    REQUIRE(linked() == kTaggedSpool);
    insert(kOtherSpool);
    CHECK(linked() == kOtherSpool);
}

TEST_CASE_METHOD(TagLinkFixture, "a tag naming no spool warns once and leaves the lane",
                 "[ams][tag_link]") {
    insert(kMissingSpool);
    frame();
    frame();
    CHECK(linked() == 0);
    CHECK(count_containing(warnings, "#" + std::to_string(kMissingSpool)) == 1);
    CHECK(infos.empty());
}

TEST_CASE_METHOD(TagLinkFixture, "a spool picked while the tag stays seated is kept",
                 "[ams][tag_link]") {
    insert(kTaggedSpool);
    REQUIRE(linked() == kTaggedSpool);

    const auto pick = AmsState::instance().link_spool_to_slot(0, make_spool(kOtherSpool, "Sunlu"));
    REQUIRE(pick.error.success());
    frame();
    frame();
    CHECK(linked() == kOtherSpool);
    CHECK(count_containing(infos, "#" + std::to_string(kTaggedSpool)) == 1);
}

TEST_CASE_METHOD(TagLinkFixture,
                 "the setting turned off links nothing, and turning it on "
                 "later does not link a spool already seated",
                 "[ams][tag_link]") {
    SettingsManager::instance().set_ams_tag_links_spoolman(false);
    insert(kTaggedSpool);
    CHECK(linked() == 0);

    SettingsManager::instance().set_ams_tag_links_spoolman(true);
    frame();
    CHECK(linked() == 0);
    CHECK(infos.empty());
}

TEST_CASE_METHOD(TagLinkFixture, "a spool seated while Spoolman is away links when it returns",
                 "[ams][tag_link]") {
    set_spoolman_available(false);
    insert(kTaggedSpool);
    CHECK(linked() == 0);

    set_spoolman_available(true);
    frame();
    CHECK(linked() == kTaggedSpool);
}

TEST_CASE_METHOD(TagLinkFixture, "a tag naming no spool leaves the lane alone", "[ams][tag_link]") {
    insert(std::nullopt);
    CHECK(linked() == 0);
    CHECK(infos.empty());
    CHECK(warnings.empty());
}

TEST_CASE_METHOD(TagLinkFixture, "a box dropping off the bus and back is not a new insert",
                 "[ams][tag_link]") {
    SECTION("a pick made while the tag was seated survives") {
        insert(kTaggedSpool);
        REQUIRE(linked() == kTaggedSpool);
        REQUIRE(AmsState::instance()
                    .link_spool_to_slot(0, make_spool(kOtherSpool, "Sunlu"))
                    .error.success());
        frame();
        REQUIRE(linked() == kOtherSpool);

        backend->unit_absent = true;
        frame();
        backend->unit_absent = false;
        frame();
        CHECK(linked() == kOtherSpool);
        CHECK(count_containing(infos, "#" + std::to_string(kTaggedSpool)) == 1);
    }

    SECTION("a tag naming no spool warns only once") {
        insert(kMissingSpool);
        REQUIRE(count_containing(warnings, "#" + std::to_string(kMissingSpool)) == 1);

        backend->unit_absent = true;
        frame();
        backend->unit_absent = false;
        frame();
        CHECK(count_containing(warnings, "#" + std::to_string(kMissingSpool)) == 1);
    }
}

TEST_CASE_METHOD(TagLinkFixture, "a missing spool seated across a restart does not warn again",
                 "[ams][tag_link]") {
    backend->tag_ids[0] = kMissingSpool;
    frame();
    frame();
    CHECK(linked() == 0);
    CHECK(warnings.empty());
}

TEST_CASE_METHOD(TagLinkFixture, "a new backend starts with no tag link left over from the last",
                 "[ams][tag_link]") {
    // A want for the old backend's lane 0, waiting on Spoolman.
    set_spoolman_available(false);
    insert(kTaggedSpool);
    REQUIRE(linked() == 0);

    // The new backend's lane 0 holds the same tag but is linked elsewhere: a
    // first sight there links nothing, where the old want would.
    auto owned = std::make_unique<TaggedMock>(4);
    TaggedMock* next = owned.get();
    next->tag_ids[0] = kTaggedSpool;
    SlotInfo slot = next->get_slot_info(0);
    slot.spoolman_id = kOtherSpool;
    helix::test::apply_edit(*next, 0, slot);
    next->force_slot_status(0, SlotStatus::AVAILABLE);
    AmsState::instance().set_backend(std::move(owned));
    backend = next;

    set_spoolman_available(true);
    frame();
    frame();
    CHECK(linked() == kOtherSpool);
}

TEST_CASE_METHOD(TagLinkFixture, "a tag arriving in a single-slot update links its lane",
                 "[ams][tag_link]") {
    backend->force_slot_status(0, SlotStatus::EMPTY);
    frame();
    backend->tag_ids[0] = kTaggedSpool;
    backend->force_slot_status(0, SlotStatus::AVAILABLE);
    AmsState::instance().update_slot(0);
    ui::UpdateQueue::instance().drain();
    CHECK(linked() == kTaggedSpool);
}

TEST_CASE_METHOD(TagLinkFixture, "a single-slot update from a box off the bus is not a removal",
                 "[ams][tag_link]") {
    insert(kTaggedSpool);
    REQUIRE(linked() == kTaggedSpool);
    REQUIRE(AmsState::instance()
                .link_spool_to_slot(0, make_spool(kOtherSpool, "Sunlu"))
                .error.success());
    frame();
    REQUIRE(linked() == kOtherSpool);

    backend->unit_absent = true;
    backend->force_slot_status(0, SlotStatus::EMPTY);
    frame();
    AmsState::instance().update_slot(0);
    ui::UpdateQueue::instance().drain();

    backend->unit_absent = false;
    backend->force_slot_status(0, SlotStatus::AVAILABLE);
    frame();
    CHECK(linked() == kOtherSpool);
}

// A tag that names no spool, reported by UID, and the pairings remembered for it.

constexpr const char* kUid = "04A1B2C3D4E580";

TEST_CASE_METHOD(TagLinkFixture, "a paired tag links its lane like a tag naming its spool",
                 "[ams][tag_link][tag_pairing]") {
    auto store = use_pairings();
    store->pairings[kUid] = kTaggedSpool;
    insert_uid(kUid);

    CHECK(linked() == kTaggedSpool);
    CHECK(backend->get_slot_info(0).brand == "Prusament");
    CHECK(count_containing(infos, "#" + std::to_string(kTaggedSpool)) == 1);
}

TEST_CASE_METHOD(TagLinkFixture,
                 "a spool picked while an unpaired tag is seated becomes its pairing, "
                 "and the next insert of that tag links it",
                 "[ams][tag_link][tag_pairing]") {
    auto store = use_pairings();
    // Readers spell a UID their own way; the pairing keys Spoolman's spelling.
    insert_uid("04:a1:b2:c3:d4:e5:80");
    REQUIRE(linked() == 0);
    REQUIRE(store->pairings.empty());

    pick(kOtherSpool);
    CHECK(store->pairings == std::map<std::string, int>{{kUid, kOtherSpool}});

    // Another spool goes in, then the paired one comes back.
    insert_uid("04FFFFFFFFFF80");
    SlotInfo slot = backend->get_slot_info(0);
    slot.spoolman_id = 0;
    helix::test::apply_edit(*backend, 0, slot);
    frame();
    REQUIRE(linked() == 0);
    insert_uid(kUid);
    CHECK(linked() == kOtherSpool);
}

TEST_CASE_METHOD(TagLinkFixture,
                 "a spool picked while a paired tag stays seated is kept and re-pairs it",
                 "[ams][tag_link][tag_pairing]") {
    auto store = use_pairings();
    store->pairings[kUid] = kTaggedSpool;
    insert_uid(kUid);
    REQUIRE(linked() == kTaggedSpool);

    pick(kOtherSpool);
    frame();
    CHECK(linked() == kOtherSpool);
    CHECK(store->pairings.at(kUid) == kOtherSpool);
}

TEST_CASE_METHOD(TagLinkFixture, "the link a lane holds when an unpaired tag appears is no pairing",
                 "[ams][tag_link][tag_pairing]") {
    auto store = use_pairings();
    SlotInfo slot = backend->get_slot_info(0);
    slot.spoolman_id = kOtherSpool;
    helix::test::apply_edit(*backend, 0, slot);
    frame();

    backend->lane_uids[0] = kUid;
    frame();
    frame();
    CHECK(store->pairings.empty());
    CHECK(linked() == kOtherSpool);
}

TEST_CASE_METHOD(TagLinkFixture, "a tag that names its spool is never paired",
                 "[ams][tag_link][tag_pairing]") {
    auto store = use_pairings();
    backend->force_slot_status(0, SlotStatus::EMPTY);
    frame();
    backend->tag_ids[0] = kTaggedSpool;
    backend->lane_uids[0] = kUid;
    backend->force_slot_status(0, SlotStatus::AVAILABLE);
    frame();
    REQUIRE(linked() == kTaggedSpool);
    pick(kOtherSpool);
    CHECK(store->pairings.empty());
    CHECK(store->lookups == 0);
}

TEST_CASE_METHOD(TagLinkFixture,
                 "the app's store pairs a tag in Spoolman's tag table and links it on the next "
                 "insert",
                 "[ams][tag_link][tag_pairing][spoolman]") {
    client.spoolman_mock().set_version("0.27.0");
    // The store set_moonraker_api() made, not a test double; a reader reports
    // the UID with separators, which Spoolman's spelling drops.
    insert_uid("04:a1:b2:c3:d4:e5:80");
    REQUIRE(linked() == 0);
    pick(kOtherSpool);
    CHECK(client.spoolman_mock().spool_tags() == std::map<std::string, int>{{kUid, kOtherSpool}});

    insert_uid("04FFFFFFFFFF80");
    SlotInfo slot = backend->get_slot_info(0);
    slot.spoolman_id = 0;
    helix::test::apply_edit(*backend, 0, slot);
    frame();
    insert_uid(kUid);
    CHECK(linked() == kOtherSpool);
}

TEST_CASE_METHOD(TagLinkFixture, "with Spoolman away a seated tag pairs nothing",
                 "[ams][tag_link][tag_pairing]") {
    auto store = use_pairings();
    store->pairings[kUid] = kTaggedSpool;
    set_spoolman_available(false);
    insert_uid(kUid);
    CHECK(store->lookups == 0);
    CHECK(linked() == 0);
}

TEST_CASE_METHOD(TagLinkFixture, "a pick whose pairing is not written stays on the lane",
                 "[ams][tag_link][tag_pairing]") {
    auto store = use_pairings();
    store->pairings[kUid] = kTaggedSpool;
    insert_uid(kUid);
    REQUIRE(linked() == kTaggedSpool);

    store->refuse_pairs = helix::ams::PairResult::Failed;
    pick(kOtherSpool);
    // Long enough for the pairing to be read again, and answer the old spool.
    for (int i = 0; i <= helix::ams::SpoolTagPairingTracker::kLookupRetryFrames + 2; ++i) {
        frame();
    }
    REQUIRE(store->lookups >= 2);
    CHECK(linked() == kOtherSpool);
    CHECK(store->pairings.at(kUid) == kTaggedSpool);
}

TEST_CASE_METHOD(TagLinkFixture, "a pairing Spoolman refuses for good keeps the pick",
                 "[ams][tag_link][tag_pairing]") {
    auto store = use_pairings();
    store->refuse_pairs = helix::ams::PairResult::Conflict;
    insert_uid(kUid);
    pick(kOtherSpool);
    for (int i = 0; i <= helix::ams::SpoolTagPairingTracker::kLookupRetryFrames + 2; ++i) {
        frame();
    }
    CHECK(linked() == kOtherSpool);
    CHECK(store->pair_calls == 1);
    CHECK(store->lookups == 1);
}

TEST_CASE_METHOD(TagLinkFixture, "a link made anywhere but a pick here is no pairing",
                 "[ams][tag_link][tag_pairing]") {
    auto store = use_pairings();
    insert_uid(kUid);
    // An automatic commit, as an active-spool sync or an import makes.
    REQUIRE(AmsState::instance()
                .link_spool_to_slot(0, make_spool(kOtherSpool, "Sunlu"))
                .error.success());
    frame();
    // The firmware or another client relinks the lane.
    SlotInfo slot = backend->get_slot_info(0);
    slot.spoolman_id = kTaggedSpool;
    helix::test::apply_edit(*backend, 0, slot);
    frame();
    CHECK(store->pairings.empty());
    CHECK(store->pair_calls == 0);
}

TEST_CASE_METHOD(TagLinkFixture,
                 "a tag on a reader several lanes share is neither linked nor paired",
                 "[ams][tag_link][tag_pairing]") {
    auto store = use_pairings();
    store->pairings[kUid] = kTaggedSpool;
    backend->shared_lanes.insert(0);
    insert_uid(kUid);
    CHECK(linked() == 0);
    CHECK(store->lookups == 0);
    pick(kOtherSpool);
    CHECK(store->pairings.at(kUid) == kTaggedSpool);
    CHECK(store->pair_calls == 0);
}

TEST_CASE_METHOD(TagLinkFixture, "a pick made while the tag's lookup is out stays on the lane",
                 "[ams][tag_link][tag_pairing]") {
    auto store = use_pairings();
    store->pairings[kUid] = kTaggedSpool;
    store->hold_lookups = true;
    insert_uid(kUid);
    REQUIRE(linked() == 0);
    REQUIRE(store->held.size() == 1);

    pick(kOtherSpool);
    store->release_lookups();
    ui::UpdateQueue::instance().drain_until_empty();
    frame();
    frame();
    CHECK(linked() == kOtherSpool);
    CHECK(store->pairings.at(kUid) == kOtherSpool);
}

TEST_CASE_METHOD(TagLinkFixture, "an answer from the store before a switch is dropped",
                 "[ams][tag_link][tag_pairing]") {
    auto before = use_pairings();
    before->pairings[kUid] = kTaggedSpool;
    before->hold_lookups = true;
    insert_uid(kUid);
    REQUIRE(before->held.size() == 1);

    // Another printer's store: it has no pairing for the tag.
    auto after = use_pairings();
    before->release_lookups();
    ui::UpdateQueue::instance().drain_until_empty();
    frame();
    frame();
    CHECK(linked() == 0);
    CHECK(after->lookups == 1);
}
