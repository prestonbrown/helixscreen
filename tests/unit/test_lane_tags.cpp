// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Live tag-reader state from the Lane Status Surface (SPEC.md §2.4): how a
// `tags` object parses, how frames from several sources fold, and what a
// backend reports for each of its lanes.

#include "../helix_test_fixture.h"
#include "../test_helpers/toolchanger_test_helper.h"
#include "ams_backend.h"
#include "ams_backend_lane_status.h"
#include "core/update_queue.h"
#include "lane_tags.h"
#include "printer_discovery.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::lane_tags::Board;
using helix::lane_tags::LaneTag;
using helix::lane_tags::parse_tags;
using json = nlohmann::json;

namespace {

/// A reader object's first status: every key present (SPEC.md §2.2).
json reader_status() {
    return {{"readers",
             {{"front", {{"type", "pn532"}, {"alive", true}, {"lanes", {"E1"}}}},
              {"rear", {{"type", "pn532"}, {"alive", true}, {"lanes", {"E2"}}}},
              {"shared", {{"type", "rc522"}, {"alive", false}, {"lanes", json::array()}}}}},
            {"lanes",
             {{"E1", {{"present", true}, {"uid", "04A1B2C3D4E580"}}},
              {"E2", {{"present", false}, {"uid", "04F1E2D3C4B580"}}},
              {"E3", {{"present", false}, {"uid", nullptr}}}}},
            {"pending", nullptr}};
}

class LaneStatusHarness : public helix::AmsBackendLaneStatus {
  public:
    LaneStatusHarness() : AmsBackendLaneStatus(nullptr, nullptr) {
        running_ = true;
    }
    ~LaneStatusHarness() override {
        helix::ui::UpdateQueue::instance().drain();
    }

    void feed(const json& status) {
        handle_status_update(
            json{{"method", "notify_status_update"}, {"params", json::array({status, 0.0})}});
    }
};

json lane_status_with_lanes(const std::vector<std::string>& lanes) {
    return {{"spec_version", "0.1"},
            {"producer", {{"name", "acme_lanes"}, {"version", "2.3"}, {"url", nullptr}}},
            {"kind", "status_only"},
            {"wraps", nullptr},
            {"capabilities", json::array()},
            {"automap", "none"},
            {"compat_profiles", json::array()},
            {"units", {"Acme"}},
            {"lanes", lanes},
            {"current_lane", nullptr},
            {"state", "Idle"},
            {"error", {{"active", false}, {"message", nullptr}, {"type", nullptr}}}};
}

} // namespace

TEST_CASE("a tags object parses every key the spec defines", "[ams][lane_tags]") {
    const auto tags = parse_tags(reader_status());

    REQUIRE(tags.readers.size() == 3);
    const auto& front = tags.readers.at("front");
    CHECK(front.type == "pn532");
    CHECK(front.alive);
    CHECK(front.lanes == std::vector<std::string>{"E1"});
    CHECK(tags.readers.at("shared").lanes.empty());
    CHECK_FALSE(tags.readers.at("shared").alive);

    REQUIRE(tags.lanes.size() == 3);
    CHECK(tags.lanes.at("E1") == LaneTag{true, "04A1B2C3D4E580"});
    CHECK(tags.lanes.at("E2") == LaneTag{false, "04F1E2D3C4B580"});
    // A null uid is a lane nothing was read on.
    CHECK(tags.lanes.at("E3") == LaneTag{false, ""});
    CHECK_FALSE(tags.pending.has_value());
}

TEST_CASE("a tags object drops what the spec does not allow", "[ams][lane_tags]") {
    const auto tags = parse_tags(
        {{"readers", {{"r", {{"type", 7}, {"lanes", {"E1", "bad lane", 3}}}}}},
         {"lanes",
          {{"E1", {{"present", "yes"}, {"uid", 1234}}}, {"bad lane", {{"present", true}}}}},
         {"pending", {{"uid", ""}, {"spool", {{"tracker", "spoolman"}, {"id", "12"}}}}}});

    CHECK(tags.readers.at("r").type.empty());
    CHECK(tags.readers.at("r").lanes == std::vector<std::string>{"E1"});
    REQUIRE(tags.lanes.size() == 1);
    CHECK(tags.lanes.at("E1") == LaneTag{false, ""});
    // A pending entry with no UID names no tag.
    CHECK_FALSE(tags.pending.has_value());

    CHECK(parse_tags(json(nullptr)) == helix::lane_tags::Tags{});
    CHECK(parse_tags(json::array()) == helix::lane_tags::Tags{});
}

TEST_CASE("a pending tag carries its spool only when both halves are named", "[ams][lane_tags]") {
    const auto with = parse_tags(
        {{"pending", {{"uid", "04AA"}, {"spool", {{"tracker", "spoolman"}, {"id", "12"}}}}}});
    REQUIRE(with.pending.has_value());
    CHECK(with.pending->uid == "04AA");
    REQUIRE(with.pending->spool.has_value());
    CHECK(with.pending->spool->tracker == "spoolman");
    CHECK(with.pending->spool->id == "12");

    const auto unresolved = parse_tags({{"pending", {{"uid", "04AA"}, {"spool", nullptr}}}});
    REQUIRE(unresolved.pending.has_value());
    CHECK_FALSE(unresolved.pending->spool.has_value());

    const auto half = parse_tags({{"pending", {{"uid", "04AA"}, {"spool", {{"id", "12"}}}}}});
    REQUIRE(half.pending.has_value());
    CHECK_FALSE(half.pending->spool.has_value());
}

TEST_CASE("a reader object's frame replaces only the fields it carries", "[ams][lane_tags]") {
    Board board;
    CHECK(board.apply({{"lane_tags front", reader_status()}}));
    CHECK(board.lane("E1") == LaneTag{true, "04A1B2C3D4E580"});

    // The same frame again changes nothing.
    CHECK_FALSE(board.apply({{"lane_tags front", reader_status()}}));

    // A frame carrying only `lanes` keeps the readers it sent before.
    CHECK(board.apply({{"lane_tags front",
                        {{"lanes", {{"E1", {{"present", false}, {"uid", "04A1B2C3D4E580"}}}}}}}}));
    CHECK(board.lane("E1") == LaneTag{false, "04A1B2C3D4E580"});
    CHECK_FALSE(board.lane("E2").has_value());
    CHECK(board.sources().at("lane_tags front").readers.size() == 3);

    // Objects that are not tag sources are ignored.
    CHECK_FALSE(board.apply({{"extruder", {{"temperature", 200}}}}));
}

TEST_CASE("a tag that changes on a lane tells the UI once", "[ams][lane_tags]") {
    helix::test::ToolChangerHelper changer(2);
    int changes = 0;
    changer.set_event_callback([&](const std::string& event, const std::string&) {
        changes += event == helix::AmsBackend::EVENT_STATE_CHANGED;
    });
    changer.feed(json{{"lane_tags front", reader_status()}});
    CHECK(changes == 1);
    changer.feed(json{{"lane_tags front", reader_status()}});
    CHECK(changes == 1);
}

TEST_CASE("a lane reads the source that has a tag on it", "[ams][lane_tags]") {
    Board board;
    board.apply({{"lane_tags a", {{"lanes", {{"E1", {{"present", false}, {"uid", "OLD"}}}}}}},
                 {"lane_tags b", {{"lanes", {{"E1", {{"present", true}, {"uid", "NEW"}}}}}}}});
    CHECK(board.lane("E1") == LaneTag{true, "NEW"});

    // With no tag present anywhere, the first source by name answers.
    board.apply({{"lane_tags b", {{"lanes", {{"E1", {{"present", false}, {"uid", "NEW"}}}}}}}});
    CHECK(board.lane("E1") == LaneTag{false, "OLD"});

    CHECK_FALSE(board.lane("E9").has_value());
}

TEST_CASE("a lane whose reader serves other lanes is marked shared", "[ams][lane_tags]") {
    Board board;
    board.apply({{"lane_tags desk",
                  {{"readers", {{"r", {{"lanes", {"E1", "E2"}}}}, {"own", {{"lanes", {"E3"}}}}}},
                   {"lanes",
                    {{"E1", {{"present", true}, {"uid", "04AA"}}},
                     {"E2", {{"present", true}, {"uid", "04AA"}}},
                     {"E3", {{"present", true}, {"uid", "04BB"}}}}}}}});
    CHECK(board.lane("E1")->shared_reader);
    CHECK(board.lane("E2")->shared_reader);
    CHECK_FALSE(board.lane("E3")->shared_reader);
}

TEST_CASE("lane_status tags arrive whole and null clears them", "[ams][lane_tags]") {
    Board board;
    CHECK(board.apply({{"lane_status", {{"tags", reader_status()}}}}));
    CHECK(board.lane("E1") == LaneTag{true, "04A1B2C3D4E580"});

    // A lane_status frame without `tags` leaves them alone.
    CHECK_FALSE(board.apply({{"lane_status", {{"state", "Loading"}}}}));
    CHECK(board.lane("E1").has_value());

    // `tags` arrives whole: a lane it no longer lists is gone.
    CHECK(board.apply(
        {{"lane_status", {{"tags", {{"lanes", {{"E2", {{"present", true}, {"uid", "X"}}}}}}}}}}));
    CHECK_FALSE(board.lane("E1").has_value());
    CHECK(board.lane("E2") == LaneTag{true, "X"});

    CHECK(board.apply({{"lane_status", {{"tags", nullptr}}}}));
    CHECK(board.sources().empty());
}

TEST_CASE("each source's pending tag is kept by source", "[ams][lane_tags]") {
    Board board;
    board.apply({{"lane_tags desk", {{"pending", {{"uid", "04AA"}, {"spool", nullptr}}}}}});
    const auto pending = board.pending();
    REQUIRE(pending.size() == 1);
    CHECK(pending.at("lane_tags desk").uid == "04AA");

    board.apply({{"lane_tags desk", {{"pending", nullptr}}}});
    CHECK(board.pending().empty());
}

TEST_CASE_METHOD(HelixTestFixture, "a backend reports each lane's tag by the lane's name",
                 "[ams][lane_tags][lane_status]") {
    LaneStatusHarness b;
    b.feed({{"lane_status", lane_status_with_lanes({"E1", "E2", "E3"})},
            {"lane_tags front", reader_status()}});

    CHECK(b.lane_tag(0) == LaneTag{true, "04A1B2C3D4E580"});
    CHECK(b.lane_tag(1) == LaneTag{false, "04F1E2D3C4B580"});
    CHECK(b.lane_tag(2) == LaneTag{false, ""});
    // An index with no lane has no name a reader could report it by.
    CHECK_FALSE(b.lane_tag(3).has_value());

    SECTION("a later frame moves the reading") {
        b.feed({{"lane_tags front", {{"lanes", {{"E2", {{"present", true}, {"uid", "04BB"}}}}}}}});
        CHECK(b.lane_tag(1) == LaneTag{true, "04BB"});
        CHECK_FALSE(b.lane_tag(0).has_value());
    }
    SECTION("the producer's own tags read the same way") {
        b.feed({{"lane_status",
                 {{"tags", {{"lanes", {{"E3", {{"present", true}, {"uid", "04CC"}}}}}}}}}});
        CHECK(b.lane_tag(2) == LaneTag{true, "04CC"});
    }
}

TEST_CASE("a filament system finds and subscribes every tag reader object",
          "[ams][lane_tags][discovery]") {
    CHECK_FALSE(helix::lane_tags::is_reader_object("lane_tags "));
    CHECK_FALSE(helix::lane_tags::is_reader_object("lane_tags"));
    CHECK_FALSE(helix::lane_tags::is_reader_object("my_lane_tags front"));
    CHECK(helix::lane_tags::reader_objects(
              {"extruder", "lane_tags a", "lane_status", "lane_tags b"}) ==
          std::vector<std::string>{"lane_tags a", "lane_tags b"});

    helix::PrinterDiscovery hw;
    hw.parse_objects(json({"extruder", "lane_status", "lane_tags front", "lane_tags desk"}));
    const json objects = helix::AmsBackend::required_status_objects(hw);
    REQUIRE(objects.contains("lane_tags front"));
    REQUIRE(objects.contains("lane_tags desk"));
    // Every field: the object is small and all of it is the reading.
    CHECK(objects["lane_tags front"].is_null());

    // With no filament system there are no lanes to report on.
    helix::PrinterDiscovery bare;
    bare.parse_objects(json({"extruder", "lane_tags front"}));
    CHECK_FALSE(helix::AmsBackend::required_status_objects(bare).contains("lane_tags front"));
}
