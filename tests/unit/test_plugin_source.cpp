// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_PLUGINS

#include "../lvgl_test_fixture.h"
#include "../test_helpers/plugin_test_support.h"
#include "core/update_queue.h"
#include "plugin_source.h"

#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <thread>

#include "../catch_amalgamated.hpp"

using namespace helix::plugin;
using helix::plugin::test::read_text;
using helix::plugin::test::TempDir;
namespace fs = std::filesystem;

namespace {

struct FakeRemote {
    std::map<std::string, std::pair<std::string, double>> files; ///< path -> (content, mtime)
    bool list_ok = true;
    std::set<std::string> fail_download;
    /// Paths whose listed size lies (a listing taken while the file was still being
    /// copied): the fake downloads its full content but reports this size to the source.
    std::map<std::string, uint64_t> listed_size_override;
    std::vector<std::string> downloads;
    std::vector<size_t> maxes;
    /// Answer from a worker thread, like the production deps completing on the WebSocket
    /// and transfer threads. Each call blocks until its worker has queued the continuation,
    /// so the test stays deterministic while the hop runs off the main thread.
    bool threaded = false;

    void answer(const std::function<void()>& fn) const {
        if (threaded)
            std::thread(fn).join();
        else
            fn();
    }

    uint64_t listed_size(const std::string& p) const {
        const auto it = listed_size_override.find(p);
        return it != listed_size_override.end() ? it->second : files.at(p).first.size();
    }

    SourceDeps deps() {
        SourceDeps d;
        d.list = [this](std::function<void(bool, std::vector<RemoteFile>)> cb) {
            std::vector<RemoteFile> out;
            for (const auto& [p, v] : files)
                out.push_back({p, listed_size(p), v.second});
            answer([&] { cb(list_ok, list_ok ? out : std::vector<RemoteFile>{}); });
        };
        d.download = [this](const std::string& p, const std::string& dest, size_t max_bytes,
                            std::function<void(bool, std::string)> cb) {
            downloads.push_back(p); // the dep call itself runs on the main thread
            maxes.push_back(max_bytes);
            answer([&] {
                if (fail_download.count(p)) {
                    cb(false, "connection reset");
                    return;
                }
                fs::create_directories(fs::path(dest).parent_path());
                std::ofstream(dest, std::ios::binary) << files.at(p).first;
                cb(true, {});
            });
        };
        return d;
    }
};

SyncResult run_sync(PluginSource& src) {
    SyncResult out;
    bool done = false;
    src.sync([&](const SyncResult& r) {
        out = r;
        done = true;
    });
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(done);
    return out;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "a sync fetches, updates and removes plugins as the source changes",
                 "[plugin][source]") {
    TempDir cache;
    FakeRemote remote;
    remote.files["aa/manifest.json"] = {"{}", 100.0};
    remote.files["bb/manifest.json"] = {"{}", 100.0};
    remote.files["bb/main.lua"] = {"x = 1", 100.0};
    PluginSource src(remote.deps(), cache.path.string());

    SyncResult r = run_sync(src);
    CHECK(r.changed == std::vector<std::string>{"aa", "bb"});
    CHECK(read_text(cache.path / "bb" / "main.lua") == "x = 1");
    CHECK_FALSE(fs::exists(cache.path / ".staging" / "bb"));

    remote.downloads.clear();
    CHECK(run_sync(src).changed.empty());
    CHECK(remote.downloads.empty()); // unchanged: nothing downloaded again

    remote.files["bb/manifest.json"] = {"{\"v\":2}", 200.0};
    CHECK(run_sync(src).changed == std::vector<std::string>{"bb"});
    for (const auto& d : remote.downloads)
        CHECK(d.rfind("bb/", 0) == 0);
    CHECK(read_text(cache.path / "bb" / "manifest.json") == "{\"v\":2}");

    remote.list_ok = false; // a failed listing deletes nothing
    r = run_sync(src);
    CHECK(r.removed.empty());
    CHECK(r.changed.empty());
    CHECK(fs::exists(cache.path / "aa" / "manifest.json"));

    remote.list_ok = true;
    remote.files.clear(); // the printer has no plugins folder any more
    r = run_sync(src);
    CHECK(r.removed == std::vector<std::string>{"aa", "bb"});
    CHECK_FALSE(fs::exists(cache.path / "aa"));
}

TEST_CASE_METHOD(LVGLTestFixture, "a download that fails keeps the previous version",
                 "[plugin][source]") {
    TempDir cache;
    FakeRemote remote;
    remote.files["pp/manifest.json"] = {"{\"v\":1}", 100.0};
    remote.files["pp/main.lua"] = {"v = 1", 100.0};
    PluginSource src(remote.deps(), cache.path.string());
    run_sync(src);

    remote.files["pp/manifest.json"] = {"{\"v\":2}", 200.0};
    remote.files["pp/main.lua"] = {"v = 2", 200.0};
    remote.fail_download.insert("pp/main.lua");
    SyncResult r = run_sync(src);

    CHECK(r.failed == std::vector<std::string>{"pp"});
    CHECK(r.changed.empty());
    CHECK(read_text(cache.path / "pp" / "manifest.json") == "{\"v\":1}");
    CHECK(read_text(cache.path / "pp" / "main.lua") == "v = 1");

    remote.fail_download.clear(); // the next connect retries
    SyncResult r2 = run_sync(src);
    CHECK(r2.changed == std::vector<std::string>{"pp"});
    CHECK(read_text(cache.path / "pp" / "main.lua") == "v = 2");
}

TEST_CASE("split_plugin_file refuses anything outside the plugin", "[plugin][source]") {
    std::string id, rest;
    CHECK(split_plugin_file("spark/ui/spark__tile.xml", id, rest));
    CHECK(id == "spark");
    CHECK(rest == "ui/spark__tile.xml");
    CHECK_FALSE(split_plugin_file("spark/../other/main.lua", id, rest));
    CHECK_FALSE(split_plugin_file("/etc/passwd", id, rest));
    CHECK_FALSE(split_plugin_file("spark", id, rest));
    CHECK_FALSE(split_plugin_file("Spark/main.lua", id, rest));
    CHECK_FALSE(split_plugin_file("spark//main.lua", id, rest));
    CHECK_FALSE(split_plugin_file("spark\\main.lua", id, rest));
    CHECK_FALSE(split_plugin_file("bad_id/main.lua", id, rest));
}

TEST_CASE_METHOD(LVGLTestFixture, "a plugin over a limit is rejected whole", "[plugin][source]") {
    TempDir cache;
    FakeRemote remote;
    remote.files["big/manifest.json"] = {"{}", 1.0};
    remote.files["big/blob.bin"] = {std::string(kMaxBytesPerFile + 1, 'x'), 1.0};
    remote.files["ok/manifest.json"] = {"{}", 1.0};
    PluginSource src(remote.deps(), cache.path.string());

    SyncResult r = run_sync(src);

    CHECK(r.rejected == std::vector<std::string>{"big"});
    CHECK(r.changed == std::vector<std::string>{"ok"});
    CHECK_FALSE(fs::exists(cache.path / "big"));
    for (const auto& d : remote.downloads)
        CHECK(d.rfind("big/", 0) != 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "leftover .old and .staging dirs are cleaned on the next sync",
                 "[plugin][source]") {
    TempDir cache;
    FakeRemote remote;
    remote.files["pp/manifest.json"] = {"{}", 1.0};
    PluginSource src(remote.deps(), cache.path.string());
    fs::create_directories(cache.path / ".old-x");
    std::ofstream(cache.path / ".old-x" / "manifest.json", std::ios::binary) << "{}";
    fs::create_directories(cache.path / ".staging" / "y");

    SyncResult r = run_sync(src);

    CHECK_FALSE(fs::exists(cache.path / ".old-x"));
    CHECK_FALSE(fs::exists(cache.path / ".staging" / "y"));
    CHECK(r.changed == std::vector<std::string>{"pp"});
    CHECK(fs::exists(cache.path / ".index.json"));
}

TEST_CASE_METHOD(LVGLTestFixture, "an indexed plugin whose directory is missing is brought back",
                 "[plugin][source]") {
    const std::string v1 = "{\"v\":1}";
    const std::string v2 = "{\"v\":2}";
    // An interrupted swap leaves the only copy under .old-xx; a wiped cache leaves none.
    for (const bool old_copy : {true, false}) {
        CAPTURE(old_copy);
        TempDir cache;
        FakeRemote remote;
        remote.files["xx/manifest.json"] = {v2, 200.0};
        PluginSource src(remote.deps(), cache.path.string());
        // The index matches the listing, so the diff alone would skip xx.
        std::ofstream(cache.path / ".index.json", std::ios::binary)
            << "{\"xx\":{\"manifest.json\":[" << v2.size() << ",200.0]}}";
        if (old_copy) {
            fs::create_directories(cache.path / ".old-xx");
            std::ofstream(cache.path / ".old-xx" / "manifest.json", std::ios::binary) << v1;
        }

        SyncResult r = run_sync(src);

        CHECK(read_text(cache.path / "xx" / "manifest.json") == (old_copy ? v1 : v2));
        CHECK_FALSE(fs::exists(cache.path / ".old-xx"));
        CHECK(r.changed.size() == (old_copy ? 0u : 1u));
        CHECK(remote.downloads.size() == (old_copy ? 0u : 1u));
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "a download that outruns the byte cap fails the id",
                 "[plugin][source]") {
    TempDir cache;
    FakeRemote remote;
    // Listed sizes that exactly fill the plugin budget: two files at the per-file
    // limit, then 100 bytes left for the third.
    remote.files["pp/big1.bin"] = {std::string(kMaxBytesPerFile, 'x'), 1.0};
    remote.files["pp/big2.bin"] = {std::string(kMaxBytesPerFile - 100, 'x'), 1.0};
    remote.files["pp/tail.bin"] = {std::string(102, 'x'), 1.0};
    remote.listed_size_override["pp/tail.bin"] = 100;
    PluginSource src(remote.deps(), cache.path.string());

    SyncResult r = run_sync(src);

    REQUIRE(remote.maxes.size() == 3);
    CHECK(remote.maxes[0] == static_cast<size_t>(kMaxBytesPerFile) + 1); // the per-file limit
    CHECK(remote.maxes[2] == 101); // 100 bytes of budget, plus one
    CHECK(r.failed == std::vector<std::string>{"pp"});
    CHECK(r.changed.empty());
    CHECK_FALSE(fs::exists(cache.path / "pp"));
}

TEST_CASE_METHOD(LVGLTestFixture, "a download that does not match the listed size fails the id",
                 "[plugin][source]") {
    TempDir cache;
    FakeRemote remote;
    remote.files["pp/manifest.json"] = {"{}", 100.0};
    remote.listed_size_override["pp/manifest.json"] = 10; // the listing saw a longer file
    PluginSource src(remote.deps(), cache.path.string());

    SyncResult r = run_sync(src);

    CHECK(r.failed == std::vector<std::string>{"pp"});
    CHECK(r.changed.empty());
    CHECK_FALSE(fs::exists(cache.path / "pp"));
}

TEST_CASE_METHOD(LVGLTestFixture, "deps completing on worker threads sync and queue",
                 "[plugin][source]") {
    TempDir cache;
    FakeRemote remote;
    remote.threaded = true;
    remote.files["pp/manifest.json"] = {"{}", 1.0};
    int dones = 0;
    PluginSource src(remote.deps(), cache.path.string());
    src.sync([&](const SyncResult&) { ++dones; });
    src.sync([&](const SyncResult&) { ++dones; }); // queued: the first is still running
    src.sync([&](const SyncResult&) { ++dones; }); // queued: coalesced into the same run
    for (int i = 0; i < 6 && dones < 3; ++i)
        helix::ui::UpdateQueue::instance().drain();
    CHECK(dones == 3); // every caller hears back
    CHECK_FALSE(src.syncing());
    CHECK(remote.downloads.size() == 1); // the queued run found nothing new
    CHECK(read_text(cache.path / "pp" / "manifest.json") == "{}");
}

TEST_CASE_METHOD(LVGLTestFixture, "destroying the source mid-transfer never calls done",
                 "[plugin][source]") {
    TempDir cache;
    std::thread worker;
    SourceDeps d;
    d.list = [](std::function<void(bool, std::vector<RemoteFile>)> cb) {
        std::vector<RemoteFile> out;
        out.push_back({"pp/manifest.json", 2, 1.0});
        cb(true, out);
    };
    d.download = [&worker](const std::string&, const std::string&, size_t,
                           std::function<void(bool, std::string)> cb) {
        worker = std::thread([cb] { cb(true, {}); }); // completes after the scope below ends
    };
    bool done = false;
    {
        PluginSource src(d, cache.path.string());
        src.sync([&](const SyncResult&) { done = true; });
    } // printer switch: the source dies while the transfer is still in flight
    worker.join();
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(done);
}

#endif // HELIX_HAS_PLUGINS
