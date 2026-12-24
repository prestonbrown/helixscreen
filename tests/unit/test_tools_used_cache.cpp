// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/scoped_cache_dir.h"
#include "tools_used_cache.h"
#include "versioned_lru.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::VersionedLru;
using CacheDirGuard = helix::test::ScopedCacheDir;

TEST_CASE("ToolsUsedCache keeps what a file sends beside the tools it uses",
          "[tools_used_cache][2236]") {
    CacheDirGuard guard;
    helix::ToolsUsedCache a;
    helix::gcode::ToolsSent swap;
    swap.manual_change_tools = {1, 2};
    helix::gcode::ToolsSent macro;
    macro.tools = {0};
    macro.tool_select_macros = true;

    SECTION("a read that saw no lines leaves it unknown") {
        a.store("swap.gcode", {10, 20}, {0, 1});
        CHECK(a.lookup_sent("swap.gcode", {10, 20}) == std::nullopt);
    }
    SECTION("it persists, and a later store of the tools used alone keeps it") {
        a.store("swap.gcode", {10, 20}, {0, 1});
        a.store_sent("swap.gcode", {10, 20}, swap);
        a.store("swap.gcode", {10, 20}, {0, 1});
        a.store("macro.gcode", {10, 20}, {0, 1}, macro);
        helix::ToolsUsedCache b;
        CHECK(b.lookup("swap.gcode", {10, 20}) == std::set<int>{0, 1});
        CHECK(b.lookup_sent("swap.gcode", {10, 20}) == swap);
        CHECK(b.lookup_sent("macro.gcode", {10, 20}) == macro);
    }
    SECTION("it belongs to the file version it was read from") {
        a.store("swap.gcode", {10, 20}, {0, 1}, swap);
        a.store("swap.gcode", {11, 20}, {0, 1});
        CHECK(a.lookup_sent("swap.gcode", {11, 20}) == std::nullopt);
        a.store_sent("other.gcode", {10, 20}, swap);
        CHECK(a.lookup("other.gcode", {10, 20}) == std::nullopt);
    }
}

TEST_CASE("ToolsUsedCache evicts the least recently looked up, not the first by name",
          "[tools_used_cache]") {
    CacheDirGuard guard;
    helix::ToolsUsedCache a;
    const size_t n = helix::ToolsUsedCache::MAX_ENTRIES;
    // Stored in reverse name order, so name order and age disagree.
    auto name = [](size_t i) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "f%03zu.gcode", i);
        return std::string(buf);
    };
    for (size_t i = n; i-- > 0;) {
        a.store(name(i), {i, static_cast<time_t>(i)}, {static_cast<int>(i % 4)});
    }
    // The oldest store, looked up, becomes the most recent.
    const size_t oldest = n - 1;
    REQUIRE(a.lookup(name(oldest), {oldest, static_cast<time_t>(oldest)}).has_value());

    a.store("overflow.gcode", {1, 1}, {0});

    CHECK(a.lookup(name(oldest), {oldest, static_cast<time_t>(oldest)}).has_value());
    CHECK_FALSE(a.lookup(name(n - 2), {n - 2, static_cast<time_t>(n - 2)}).has_value());
    CHECK(a.lookup(name(0), {0, 0}).has_value()); // first by name, stored last: kept
}

TEST_CASE("the shared tools-used cache reads the directory it is pointed at",
          "[tools_used_cache]") {
    {
        CacheDirGuard guard;
        helix::tools_used_cache().store("shared.gcode", {7, 7}, {1});
        REQUIRE(helix::tools_used_cache().lookup("shared.gcode", {7, 7}).has_value());
    }
    CacheDirGuard fresh_dir;
    // Nothing carries over from the last directory...
    CHECK_FALSE(helix::tools_used_cache().lookup("shared.gcode", {7, 7}).has_value());
    // ...and what lands in this one on disk is read, not a stale empty copy.
    helix::tools_used_cache().invalidate();
    helix::ToolsUsedCache writer;
    writer.store("written.gcode", {3, 3}, {2});
    CHECK(helix::tools_used_cache().lookup("written.gcode", {3, 3}).has_value());
}

TEST_CASE("ToolsUsedCache drops a malformed file entry and keeps the rest",
          "[tools_used_cache][json]") {
    CacheDirGuard guard;
    const std::filesystem::path file = guard.dir / "tools_used" / "cache.json";

    helix::ToolsUsedCache().store("a.gcode", {10, 20}, {0, 1}); // creates the file

    // A malformed entry is dropped and the rest are kept.
    {
        std::ofstream out(file, std::ios::trunc);
        out << R"({"v":2,"entries":{
            "bad.gcode":{"size":1,"mtime":2,"tools":[-1]},
            "nosize.gcode":{"mtime":2,"tools":[0]},
            "good.gcode":{"size":5,"mtime":6,"tools":[3,1],
                          "sent":{"tools":[1],"manual_change_tools":[3],"tool_select_macros":false}}}})";
    }
    helix::ToolsUsedCache reader;
    CHECK(reader.lookup("bad.gcode", {1, 2}) == std::nullopt);
    CHECK(reader.lookup("nosize.gcode", {0, 2}) == std::nullopt);
    CHECK(reader.lookup("good.gcode", {5, 6}) == std::set<int>{1, 3});
    helix::gcode::ToolsSent expected;
    expected.tools = {1};
    expected.manual_change_tools = {3};
    CHECK(reader.lookup_sent("good.gcode", {5, 6}) == expected);
}

TEST_CASE("VersionedLru evicts the least recently used, never a pinned key", "[versioned_lru]") {
    VersionedLru<int> lru;
    lru.put("a", {}, 1);
    lru.put("b", {}, 2);
    lru.put("c", {}, 3);

    SECTION("a lookup keeps an entry") {
        REQUIRE(lru.lookup("a", {}) != nullptr);
        lru.evict(2);
        CHECK(lru.find("a") != nullptr);
        CHECK(lru.find("b") == nullptr);
        CHECK(lru.find("c") != nullptr);
    }
    SECTION("mark_used keeps an entry") {
        lru.mark_used("a");
        lru.evict(2);
        CHECK(lru.find("a") != nullptr);
        CHECK(lru.find("b") == nullptr);
    }
    SECTION("a pinned key survives even as the oldest") {
        lru.evict(1, [](const std::string& k) { return k == "a"; });
        CHECK(lru.size() == 1);
        CHECK(lru.find("a") != nullptr);
    }
    SECTION("only pinned keys left: the bound gives way") {
        lru.evict(0, [](const std::string& k) { return k == "a" || k == "c"; });
        CHECK(lru.size() == 2);
        CHECK(lru.find("b") == nullptr);
    }
}
