// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_cache_dir.cpp
 * @brief Cache directory resolution, stale-cache reclaim and state-root migration.
 */

#include "../test_helpers/scoped_env.h"
#include "../test_helpers/unique_temp_dir.h"
#include "app_globals.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

// Helper: create a unique temp directory for test isolation
static std::string make_test_tmpdir(const std::string& label) {
    std::string path = helix::test::unique_temp_dir("helix_test_cache_" + label);
    std::filesystem::create_directories(path);
    return path;
}

// Helper: clean up a directory tree
static void cleanup_dir(const std::string& path) {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
}

TEST_CASE("get_helix_cache_dir uses HELIX_CACHE_DIR, or falls to a writable directory", "[cache]") {
    helix::ScopedEnv guard("HELIX_CACHE_DIR");
    const std::string tmpdir = make_test_tmpdir("env_override");
    setenv("HELIX_CACHE_DIR", tmpdir.c_str(), 1);
    const std::string used = get_helix_cache_dir("my_subdir");
    CHECK(used == tmpdir + "/my_subdir");
    CHECK(std::filesystem::is_directory(used));
    cleanup_dir(tmpdir);

    // Unset, and nested under a directory that cannot be created.
    for (const char* env : {static_cast<const char*>(nullptr), "/nonexistent/readonly/cache"}) {
        CAPTURE(env ? env : "(unset)");
        env ? setenv("HELIX_CACHE_DIR", env, 1) : unsetenv("HELIX_CACHE_DIR");
        // The fallback root is every shard's, so the subdirectory is this process's own.
        const std::string result =
            get_helix_cache_dir("fallthrough_test_" + helix::test::unique_suffix());
        REQUIRE_FALSE(result.empty());
        CHECK(std::filesystem::exists(result));
        cleanup_dir(result);
    }
}

// peek_helix_cache_dir() answers "where does the cache go?" without creating the answer.

// Unique per run so the /var/tmp and /tmp rungs of the cascade can be asserted
// absent without colliding with a real cache or a previous test run.
static std::string unique_subdir(const std::string& label) {
    return "peek_" + label + "_" + std::to_string(static_cast<unsigned long>(getpid())) + "_" +
           std::to_string(static_cast<unsigned long>(time(nullptr)));
}

TEST_CASE("peek agrees with get, and only get creates", "[cache]") {
    helix::ScopedEnv guard("HELIX_CACHE_DIR");
    std::string tmpdir = make_test_tmpdir("peek_agrees");
    setenv("HELIX_CACHE_DIR", tmpdir.c_str(), 1);
    const std::string sub = unique_subdir("agrees");

    std::string peeked = peek_helix_cache_dir(sub);
    REQUIRE_FALSE(peeked.empty());
    REQUIRE_FALSE(std::filesystem::exists(peeked));

    std::string got = get_helix_cache_dir(sub);
    REQUIRE(got == peeked);
    REQUIRE(std::filesystem::is_directory(got));

    // And peek still reports the same place now that it exists.
    REQUIRE(peek_helix_cache_dir(sub) == got);

    cleanup_dir(tmpdir);
}

TEST_CASE("a candidate under an unwritable parent is skipped, not created", "[cache]") {
    if (geteuid() == 0) {
        SKIP("running as root: mode bits do not deny access");
    }

    helix::ScopedEnv guard("HELIX_CACHE_DIR");
    std::string locked = make_test_tmpdir("locked_parent");
    std::filesystem::permissions(locked, std::filesystem::perms::owner_read |
                                             std::filesystem::perms::owner_exec);

    const std::string sub = unique_subdir("locked");
    std::string denied = locked + "/nested";
    setenv("HELIX_CACHE_DIR", denied.c_str(), 1);

    // Resolution must fall past the unusable override to a lower tier...
    std::string got = get_helix_cache_dir(sub);
    REQUIRE_FALSE(got.empty());
    REQUIRE(got.find(locked) == std::string::npos);
    // ...leaving nothing behind under the directory it could not use.
    REQUIRE_FALSE(std::filesystem::exists(denied));

    // peek reaches the same verdict without writing anywhere.
    REQUIRE(peek_helix_cache_dir(sub).find(locked) == std::string::npos);

    std::filesystem::permissions(locked, std::filesystem::perms::owner_all);
    cleanup_dir(locked);
    cleanup_dir(got);
}

#include "../test_helpers/helix_cache_dir_test_access.h"

namespace {
/// Build <root>/<subdir>/marker so a reclaim has something real to remove.
std::string seed_cache(const std::string& root, const std::string& subdir) {
    const std::string dir = root + "/" + subdir;
    std::filesystem::create_directories(dir);
    std::ofstream(dir + "/marker") << "x";
    return dir;
}
} // namespace

TEST_CASE("reclaim_cache_paths removes only the named subdir, and an emptied parent", "[cache]") {
    const std::string root = make_test_tmpdir("reclaim");
    struct Row {
        const char *base, *leaf, *subdir;
        bool removed, parent_kept;
    };
    // The flattened helix_<subdir> form is how rungs 6-7 spell the leaf
    // ("/var/tmp/helix_gcode_temp"). The suffix guard is what stands between remove_all
    // and a path nobody checked.
    const Row rows[] = {
        {"/a/helix", "helix_thumbs", "helix_thumbs", true, false},
        {"/b/helix", "gcode_mod", "gcode_mod", true, true}, // has a sibling
        {"/c", "helix_helix_thumbs", "helix_thumbs", true, false},
        {"/d", "something_else", "helix_thumbs", false, true},
        {"/e", "helix_something_else", "helix_thumbs", false, true},
    };
    const std::string sibling = seed_cache(root + "/b/helix", "helix_thumbs");
    for (const Row& row : rows) {
        CAPTURE(row.base, row.leaf);
        const std::string dir = seed_cache(root + row.base, row.leaf);
        CHECK(reclaim_cache_paths({dir}, row.subdir) == (row.removed ? 1 : 0));
        CHECK(std::filesystem::exists(dir + "/marker") != row.removed);
        CHECK(std::filesystem::exists(root + row.base) == row.parent_kept);
    }
    CHECK(std::filesystem::exists(sibling + "/marker"));
    cleanup_dir(root);
}

TEST_CASE("the sweep reclaims NOTHING on a host build", "[cache]") {
    // The platform gate is the safety property: with no compile-time platform
    // rung defined, the XDG/HOME rung IS the live cache, so a sweep that ran
    // here would treat a developer's real ~/.cache/helix as stale. Seed every
    // lower rung and require all of them to survive.
    helix::ScopedEnv cache_guard("HELIX_CACHE_DIR");
    helix::ScopedEnv xdg_guard("XDG_CACHE_HOME");

    std::string root = make_test_tmpdir("sweep_noop");
    setenv("HELIX_CACHE_DIR", (root + "/pinned").c_str(), 1);
    setenv("XDG_CACHE_HOME", (root + "/xdg").c_str(), 1);

    const std::string xdg_cache = seed_cache(root + "/xdg/helix", "helix_thumbs");
    const std::string pinned = seed_cache(root + "/pinned", "helix_thumbs");

    REQUIRE(sweep_stale_helix_cache_dirs() == 0);
    REQUIRE(std::filesystem::exists(xdg_cache + "/marker"));
    REQUIRE(std::filesystem::exists(pinned + "/marker"));

    cleanup_dir(root);
}

// select_stale_paths(): candidate shapes a host build never produces.

#include "system/helix_cache_dir_internal.h"

using helix::cache::detail::CacheCandidate;
using helix::cache::detail::select_stale_paths;

namespace {
/// The shape every device presents: a platform hook exported HELIX_CACHE_DIR,
/// so rung 1 wins and the platform rung does not.
std::vector<CacheCandidate> device_shape() {
    return {
        {"/usr/data/helixscreen/cache/helix_thumbs", "HELIX_CACHE_DIR", false},
        {"/usr/data/helixscreen-state/cache/helix_thumbs", "k1", true},
        {"/root/.cache/helix/helix_thumbs", nullptr, false},
        // FIXED_TMP_OK: read-only input: a candidate select_stale_paths only compares
        {"/var/tmp/helix_helix_thumbs", nullptr, false},
        // FIXED_TMP_OK: read-only input: a candidate select_stale_paths only compares
        {"/tmp/helix_helix_thumbs", nullptr, false},
    };
}
} // namespace

TEST_CASE("select_stale_paths deletes only below the winner, on a platform build", "[cache]") {
    struct Row {
        const char* name;
        std::vector<CacheCandidate> candidates;
        const char* only_viable_under; // "" is every path
        std::vector<std::string> stale;
    };
    const char* home = "/home/dev/.cache/helix/helix_thumbs";
    const Row rows[] = {
        // Each platform hook exports HELIX_CACHE_DIR, so the platform rung need not win.
        {"env wins over a platform rung",
         device_shape(),
         "",
         {"/root/.cache/helix/helix_thumbs",
          // FIXED_TMP_OK: compared as text only
          "/var/tmp/helix_helix_thumbs", "/tmp/helix_helix_thumbs"}},
        // A config base_directory is stated intent.
        {"a configured rung below the winner",
         {{"/pinned/helix_thumbs", "HELIX_CACHE_DIR", false},
          {"/configured/helix_thumbs", "config", false},
          {"/platform/helix_thumbs", "k1", true},
          {home, nullptr, false}},
         "",
         {home}},
        {"desktop build, no platform rung",
         {{"/pinned/helix_thumbs", "HELIX_CACHE_DIR", false},
          {home, nullptr, false},
          // FIXED_TMP_OK: read-only input: a candidate select_stale_paths only compares
          {"/tmp/helix_helix_thumbs", nullptr, false}},
         "",
         {}},
        // Rungs above the winner were rejected as unusable, not ours to delete.
        {"unusable rungs above the winner",
         device_shape(),
         "/root/",
         // FIXED_TMP_OK: compared as text only
         {"/var/tmp/helix_helix_thumbs", "/tmp/helix_helix_thumbs"}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const std::string prefix = row.only_viable_under;
        CHECK(select_stale_paths(row.candidates, [&prefix](const std::string& p) {
                  return p.rfind(prefix, 0) == 0;
              }) == row.stale);
    }
}

// migrate_state_root(): the filesystem half of the state-root rename, so any two paths
// drive it.

using helix::cache::detail::migrate_state_root;

namespace {
/// <root>/<sub>/marker, so a move has real content to carry.
std::string seed_state(const std::string& root, const std::string& sub) {
    const std::string dir = root + "/" + sub;
    std::filesystem::create_directories(dir);
    std::ofstream(dir + "/marker") << "x";
    return dir;
}
} // namespace

TEST_CASE("migrate_state_root renames the whole root when the new one is absent", "[cache]") {
    std::string root = make_test_tmpdir("migrate_whole");
    const std::string legacy = root + "/helixscreen";
    const std::string current = root + "/.helixscreen";
    seed_state(legacy, "cache");
    seed_state(legacy, "logs");

    REQUIRE(migrate_state_root(legacy, current) == 1);
    REQUIRE_FALSE(std::filesystem::exists(legacy));
    REQUIRE(std::filesystem::exists(current + "/cache/marker"));
    REQUIRE(std::filesystem::exists(current + "/logs/marker"));

    cleanup_dir(root);
}

TEST_CASE("migrate_state_root merges: carries, never clobbers, drops empty leftovers", "[cache]") {
    const std::string root = make_test_tmpdir("migrate_merge");
    const std::string legacy = root + "/helixscreen";
    const std::string current = root + "/.helixscreen";
    // Both sides hold a cache, the new one EMPTY, which a bare rename() would replace.
    seed_state(legacy, "cache");
    seed_state(legacy, "logs");
    std::filesystem::create_directories(current + "/cache");

    REQUIRE(migrate_state_root(legacy, current) >= 1);
    CHECK(std::filesystem::exists(current + "/logs/marker"));
    CHECK_FALSE(std::filesystem::exists(current + "/cache/marker"));
    CHECK(std::filesystem::exists(legacy + "/cache/marker")); // stays for the operator
    CHECK_FALSE(std::filesystem::exists(legacy + "/logs"));

    // The hook's pre-start recreates <legacy>/logs; an empty one is scaffolding, not data,
    // and with nothing else left the legacy root goes.
    std::filesystem::remove_all(legacy + "/cache");
    std::filesystem::create_directories(legacy + "/logs");
    migrate_state_root(legacy, current);
    CHECK_FALSE(std::filesystem::exists(legacy));
    CHECK(std::filesystem::exists(current + "/logs/marker"));
    cleanup_dir(root);
}

// migrate_state_identity() - the telemetry identity follows a state root move

using helix::cache::detail::migrate_state_identity;

namespace {
void write_identity(const std::string& root, const std::string& uuid) {
    std::filesystem::create_directories(root);
    std::ofstream(root + "/telemetry_device.json")
        << R"({"uuid":")" << uuid << R"(","salt":"s-)" << uuid << R"("})";
}

std::string read_text(const std::string& path) {
    std::ifstream in(path);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}
} // namespace

TEST_CASE("migrate_state_identity moves the identity, never over one already there",
          "[cache][2092]") {
    const std::string root = make_test_tmpdir("identity");
    const std::string legacy = root + "/srv/helixscreen-state";
    const std::string current = root + "/mod_data/helixscreen-state";
    seed_state(legacy, "cache");

    // No legacy identity: nothing happens.
    CHECK_FALSE(migrate_state_identity(legacy, current));
    CHECK_FALSE(std::filesystem::exists(current));

    write_identity(legacy, "old-uuid");
    REQUIRE(migrate_state_identity(legacy, current));
    CHECK(read_text(current + "/telemetry_device.json").find("old-uuid") != std::string::npos);
    CHECK_FALSE(std::filesystem::exists(legacy + "/telemetry_device.json"));
    // The cache rebuilds wherever the root is: it stays behind.
    CHECK(std::filesystem::exists(legacy + "/cache/marker"));
    CHECK_FALSE(std::filesystem::exists(current + "/cache"));

    write_identity(legacy, "older-uuid");
    CHECK_FALSE(migrate_state_identity(legacy, current));
    CHECK(read_text(current + "/telemetry_device.json").find("old-uuid") != std::string::npos);
    CHECK(read_text(legacy + "/telemetry_device.json").find("older-uuid") != std::string::npos);
    cleanup_dir(root);
}

#include "board_identity.h"
#include "platform_info.h"

using helix::FlashForgeModTree;
using helix::board::Board;
using helix::cache::detail::board_cache_candidates;

#include "helix_install_roots.h"

TEST_CASE("every board's cache rung lives under a known state root", "[cache]") {
    // A state root missing from kStateRoots is logs and crash files a debug bundle cannot
    // find, and a tree the uninstaller never sweeps.
    for (int i = 0; i < helix::board::kBoardCount; ++i) {
        for (FlashForgeModTree tree :
             {FlashForgeModTree::None, FlashForgeModTree::Zmod, FlashForgeModTree::ForgeX}) {
            const Board board = static_cast<Board>(i);
            for (const auto& rung : board_cache_candidates(board, tree, "x")) {
                bool known = false;
                for (const char* root : helix::kStateRoots) {
                    known = known || rung.path.rfind(std::string(root) + "/", 0) == 0;
                }
                INFO("board " << helix::board::info(board).key << " rung " << rung.path);
                CHECK(known);
            }
        }
    }
}

TEST_CASE("only a Forge-X tree moves its identity off the Z-Mod state root", "[cache][2092]") {
    using helix::cache::detail::state_identity_migration;
    using P = std::optional<std::pair<std::string, std::string>>;
    const P forgex{{"/srv/helixscreen-state", "/opt/config/mod_data/helixscreen-state"}};

    for (const Board board : {Board::Ad5x, Board::Creator5, Board::Creator5Pro}) {
        INFO("board " << helix::board::info(board).key);
        CHECK(state_identity_migration(board, FlashForgeModTree::ForgeX) == forgex);
        CHECK(state_identity_migration(board, FlashForgeModTree::Zmod) == P{});
        CHECK(state_identity_migration(board, FlashForgeModTree::None) == P{});
    }
    for (const Board board : {Board::Ad5m, Board::K1, Board::SnapmakerU1, Board::Generic}) {
        INFO("board " << helix::board::info(board).key);
        CHECK(state_identity_migration(board, FlashForgeModTree::ForgeX) == P{});
    }
}

TEST_CASE("state_root_candidates and cache rungs name each board's roots", "[cache][2085]") {
    using helix::cache::detail::state_root_candidates;
    using V = std::vector<std::string>;
    using Tree = FlashForgeModTree;
    struct Row {
        Board board;
        Tree tree;
        V roots;
    };
    const char* user = "/user-resource/helixscreen-state";
    const char* srv = "/srv/helixscreen-state";
    // The FlashForge MIPS boards split on the mod tree: Z-Mod keeps state under /srv,
    // Forge-X under the mod's own durable config directory.
    const char* forgex = "/opt/config/mod_data/helixscreen-state";
    const Row rows[] = {
        {Board::Ad5m, Tree::None, {"/data/.helixscreen"}},
        {Board::Cc1, Tree::None, {user}},
        {Board::FlsunV400, Tree::None, {user}},
        {Board::K2, Tree::None, {"/mnt/UDISK/helixscreen-state", "/usr/data/helixscreen-state"}},
        {Board::K1, Tree::None, {"/usr/data/helixscreen-state"}},
        {Board::SnapmakerU1, Tree::None, {"/userdata/helixscreen-state"}},
        {Board::Generic, Tree::None, {}},
        {Board::Ad5x, Tree::Zmod, {srv}},
        {Board::Ad5x, Tree::None, {srv}},
        {Board::Ad5x, Tree::ForgeX, {forgex}},
        {Board::Creator5, Tree::Zmod, {srv}},
        {Board::Creator5, Tree::None, {srv}},
        {Board::Creator5, Tree::ForgeX, {forgex}},
        {Board::Creator5Pro, Tree::Zmod, {srv}},
        {Board::Creator5Pro, Tree::None, {srv}},
        {Board::Creator5Pro, Tree::ForgeX, {forgex}},
    };
    for (const Row& row : rows) {
        CAPTURE(helix::board::info(row.board).key, static_cast<int>(row.tree));
        V rungs;
        for (const auto& c : board_cache_candidates(row.board, row.tree, "x")) {
            CHECK(c.platform);
            CHECK(std::string(c.tier) == helix::board::info(row.board).key);
            rungs.push_back(c.path);
        }
        V cache;
        for (const auto& r : row.roots) {
            cache.push_back(r + "/cache/x");
        }
        if ((row.board == Board::Creator5 || row.board == Board::Creator5Pro) &&
            row.tree != Tree::ForgeX) {
            cache.push_back("/usr/data/helixscreen-state/cache/x"); // Reforge, which has no /srv
        }
        CHECK(rungs == cache);
        // The telemetry identity resolves here: the board's roots, then the host's.
        V roots = row.roots;
        roots.insert(roots.end(), {"/var/lib/hs", "/h/.hs"});
        CHECK(state_root_candidates(row.board, row.tree, "/var/lib/hs", "/h/.hs") == roots);
    }
}
