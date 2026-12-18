// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The app's tag pairing store: Spoolman's tag table on a Spoolman that has one,
// a Moonraker database namespace on one that does not, and the UID shape both
// share.

#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_spoolman.h"
#include "printer_state.h"
#include "spool_tag_pairings.h"
#include "spoolman_tag_uid.h"

#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::ams::PairResult;
using helix::ams::TagPairingLookup;

namespace {

constexpr const char* kUid = "04A1B2C3D4E580";

struct StoreRig {
    helix::PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api{client, state};
    std::shared_ptr<helix::ams::ISpoolTagPairings> store =
        helix::ams::make_spool_tag_pairings(&api);

    explicit StoreRig(const char* version) {
        client.spoolman_mock().set_version(version);
    }

    TagPairingLookup lookup(const std::string& uid) {
        TagPairingLookup out;
        store->lookup(uid, [&out](const TagPairingLookup& l) { out = l; });
        return out;
    }

    PairResult pair_result(const std::string& uid, int spool) {
        PairResult out = PairResult::Failed;
        store->pair(uid, spool, [&out](PairResult r, const std::string&) { out = r; });
        return out;
    }
    bool pair(const std::string& uid, int spool) {
        return pair_result(uid, spool) == PairResult::Done;
    }

    bool unpair(const std::string& uid) {
        bool ok = false;
        store->unpair(uid, [&ok](PairResult r, const std::string&) { ok = r == PairResult::Done; });
        return ok;
    }

    /// The pairing the database namespace holds for @p uid, 0 for none.
    int db_spool(const std::string& uid) {
        const auto& db = client.mock_db();
        const auto ns = db.find(helix::ams::kSpoolTagPairingNamespace);
        if (ns == db.end() || !ns->contains(uid)) {
            return 0;
        }
        return (*ns)[uid].value("spool_id", 0);
    }
};

} // namespace

TEST_CASE("a tag UID normalizes the way Spoolman stores it", "[tag_pairing][spoolman]") {
    CHECK(helix::spoolman_tags::normalize_uid("04:a1:b2:c3") == "04A1B2C3");
    CHECK(helix::spoolman_tags::normalize_uid("04-A1-B2-C3") == "04A1B2C3");
    CHECK(helix::spoolman_tags::normalize_uid(" 04 a1_b2.c3 ") == "04A1B2C3");
    CHECK(helix::spoolman_tags::normalize_uid("0x04a1") == "04A1");
    CHECK(helix::spoolman_tags::normalize_uid("") == "");
    CHECK(helix::spoolman_tags::normalize_uid(":-") == "");
    CHECK(helix::spoolman_tags::normalize_uid("04G1") == "");
    CHECK(helix::spoolman_tags::normalize_uid(std::string(64, 'A')) == std::string(64, 'A'));
    CHECK(helix::spoolman_tags::normalize_uid(std::string(65, 'A')) == "");
}

TEST_CASE("the tag table starts at Spoolman 0.27.0", "[tag_pairing][spoolman]") {
    using helix::spoolman_tags::TagTable;
    CHECK(helix::spoolman_tags::tag_table_in("0.26.1") == TagTable::Absent);
    CHECK(helix::spoolman_tags::tag_table_in("") == TagTable::Unknown);
    CHECK(helix::spoolman_tags::tag_table_in("nightly") == TagTable::Unknown);
    CHECK(helix::spoolman_tags::has_tag_links("0.27.0"));
    CHECK(helix::spoolman_tags::has_tag_links("v0.27.1"));
    CHECK(helix::spoolman_tags::has_tag_links("0.28.0-dev"));
    CHECK(helix::spoolman_tags::has_tag_links("1.0.0"));
    CHECK_FALSE(helix::spoolman_tags::has_tag_links("0.26.1"));
    CHECK_FALSE(helix::spoolman_tags::has_tag_links(""));
    CHECK_FALSE(helix::spoolman_tags::has_tag_links("dev"));
}

TEST_CASE("on Spoolman 0.27.0 pairings live in its tag table", "[tag_pairing][spoolman]") {
    StoreRig rig("0.27.0");
    const TagPairingLookup none = rig.lookup(kUid);
    CHECK(none.answered);
    CHECK_FALSE(none.spool_id.has_value());

    REQUIRE(rig.pair(kUid, 1));
    CHECK(rig.client.spoolman_mock().spool_tags() == std::map<std::string, int>{{kUid, 1}});
    CHECK(rig.lookup(kUid).spool_id == 1);
    CHECK(rig.db_spool(kUid) == 0);

    SECTION("pairing it again moves the tag, though Moonraker reports the unlink failed") {
        REQUIRE(rig.pair(kUid, 2));
        CHECK(rig.client.spoolman_mock().spool_tags() == std::map<std::string, int>{{kUid, 2}});
        CHECK(rig.lookup(kUid).spool_id == 2);
    }
    SECTION("unpairing unlinks it") {
        REQUIRE(rig.unpair(kUid));
        CHECK(rig.client.spoolman_mock().spool_tags().empty());
        CHECK_FALSE(rig.lookup(kUid).spool_id.has_value());
        CHECK(rig.unpair(kUid));
    }
}

TEST_CASE("below Spoolman 0.27.0 pairings live in Moonraker's database",
          "[tag_pairing][spoolman]") {
    StoreRig rig("0.26.1");
    const TagPairingLookup none = rig.lookup(kUid);
    CHECK(none.answered);
    CHECK_FALSE(none.spool_id.has_value());

    REQUIRE(rig.pair(kUid, 1));
    // Keyed by the UID as Spoolman would store it, so a move to the tag table
    // copies keys across unchanged.
    CHECK(rig.db_spool(kUid) == 1);
    CHECK(rig.client.spoolman_mock().spool_tags().empty());
    CHECK(rig.lookup(kUid).spool_id == 1);

    REQUIRE(rig.pair(kUid, 2));
    CHECK(rig.lookup(kUid).spool_id == 2);
    REQUIRE(rig.unpair(kUid));
    CHECK(rig.db_spool(kUid) == 0);
    CHECK_FALSE(rig.lookup(kUid).spool_id.has_value());
}

TEST_CASE("a Spoolman whose version cannot be read answers nothing", "[tag_pairing][spoolman]") {
    StoreRig rig("0.27.0");
    rig.client.set_mock_spoolman_enabled(false);
    CHECK_FALSE(rig.lookup(kUid).answered);
    CHECK_FALSE(rig.pair(kUid, 1));
    CHECK(rig.db_spool(kUid) == 0);
}

TEST_CASE("a tag Spoolman links to a filament is a conflict, not a failure",
          "[tag_pairing][spoolman]") {
    StoreRig rig("0.27.0");
    rig.client.spoolman_mock().filament_tags.insert(kUid);
    CHECK(rig.pair_result(kUid, 1) == PairResult::Conflict);
    CHECK(rig.client.spoolman_mock().spool_tags().empty());
}

TEST_CASE("after an upgrade to 0.27.0 a database pairing still answers and moves to the table",
          "[tag_pairing][spoolman]") {
    StoreRig rig("0.27.0");
    rig.client.mock_db()[helix::ams::kSpoolTagPairingNamespace][kUid] = {{"spool_id", 2}};
    CHECK(rig.lookup(kUid).spool_id == 2);
    CHECK(rig.client.spoolman_mock().spool_tags() == std::map<std::string, int>{{kUid, 2}});
    CHECK(rig.db_spool(kUid) == 0);
    CHECK(rig.lookup(kUid).spool_id == 2);
}

TEST_CASE("the Spoolman version is read once for every call waiting on it",
          "[tag_pairing][spoolman]") {
    StoreRig rig("0.27.0");
    rig.client.spoolman_mock().hold_info = true;
    int answered = 0;
    for (const char* uid : {kUid, "04BB", "04CC"}) {
        rig.store->lookup(uid, [&answered](const TagPairingLookup& l) { answered += l.answered; });
    }
    CHECK(answered == 0);
    rig.client.spoolman_mock().release_info();
    CHECK(answered == 3);
    CHECK(rig.client.spoolman_mock().info_requests == 1);
}

TEST_CASE("a version that is not a version number is read again on the next call",
          "[tag_pairing][spoolman]") {
    StoreRig rig("");
    REQUIRE(rig.pair(kUid, 1));
    // Meanwhile the database serves.
    CHECK(rig.db_spool(kUid) == 1);
    CHECK(rig.client.spoolman_mock().info_requests == 1);

    rig.client.spoolman_mock().set_version("0.27.0");
    CHECK(rig.lookup(kUid).spool_id == 1);
    CHECK(rig.client.spoolman_mock().info_requests == 2);
    // The table now holds it, moved from the database.
    CHECK(rig.client.spoolman_mock().spool_tags() == std::map<std::string, int>{{kUid, 1}});
    (void)rig.lookup(kUid);
    CHECK(rig.client.spoolman_mock().info_requests == 2);
}
