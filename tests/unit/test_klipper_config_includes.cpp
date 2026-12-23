// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/update_queue.h"
#include "klipper_config_includes.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"

#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::system;

TEST_CASE("extract_includes - takes every column-0 include directive", "[config][includes]") {
    const std::string content = "[include macros.cfg]\n"
                                "[printer]\n"
                                "kinematics: corexy\n"
                                "[include conf.d/*.cfg]\n"
                                "[include  spaced.cfg ]\n"
                                "  [include indented.cfg]\n"
                                "\t[include tabbed.cfg]\n"
                                "#[include commented.cfg]\n"
                                "[include real.cfg]\r\n";
    CHECK(extract_includes(content) ==
          std::vector<std::string>{"macros.cfg", "conf.d/*.cfg", "spaced.cfg", "real.cfg"});
    CHECK(extract_includes("[printer]\nkinematics: corexy\n").empty());
}

TEST_CASE("config_resolve_path joins an include to the including file's directory",
          "[config][includes]") {
    struct Row {
        const char* from;
        const char* include;
        const char* expected;
    };
    const Row rows[] = {
        {"conf.d/a.cfg", "/abs/x.cfg", "/abs/x.cfg"},
        {"printer.cfg", "macros.cfg", "macros.cfg"},
        {"printer.cfg", "conf.d/macros.cfg", "conf.d/macros.cfg"},
        {"conf.d/base.cfg", "extras/more.cfg", "conf.d/extras/more.cfg"},
        // Dot segments reduce to the path Moonraker lists.
        {"printer.cfg", "./mod/config/a.cfg", "mod/config/a.cfg"},
        {"mod/config/a.cfg", "../macros/base.cfg", "mod/macros/base.cfg"},
        {"conf.d/a.cfg", "./*.cfg", "conf.d/*.cfg"},
        // A path above the root keeps its dots, so it matches nothing.
        {"a.cfg", "../b.cfg", "../b.cfg"},
        {"conf.d/a.cfg", "../../b.cfg", "../b.cfg"},
    };
    for (const Row& row : rows) {
        INFO(row.from << " includes " << row.include);
        CHECK(config_resolve_path(row.from, row.include) == row.expected);
    }
    CHECK(config_get_directory("printer.cfg") == "");
    CHECK(config_get_directory("a/b/c.cfg") == "a/b");
}

// Klipper resolves includes with glob.glob(pattern, recursive=True) (klippy/configfile.py): `**`
// crosses directory separators, a single `*` never matches a '/'.
TEST_CASE("config_glob_match follows Python's recursive glob", "[config][includes][glob]") {
    struct Row {
        const char* pattern;
        const char* path;
        bool matches;
    };
    const Row rows[] = {
        {"macros.cfg", "macros.cfg", true},
        {"conf.d/options.cfg", "conf.d/other.cfg", false},
        {"conf.d/*.cfg", "conf.d/options.cfg", true},
        {"conf.d/*.cfg", "other/macros.cfg", false},
        {"conf.d/*.cfg", "conf.d/nested/deep.cfg", false},
        {"*.cfg", "conf.d/options.cfg", false},
        {"*.cfg", ".cfg", true},
        {"macro?.cfg", "macros.cfg", true},
        {"macro?.cfg", "macross.cfg", false},
        {"a?c.cfg", "a/c.cfg", false},
        {"conf.d/**/*.cfg", "conf.d/nested/deep.cfg", true},
        {"conf.d/**.cfg", "conf.d/nested/deep.cfg", false},
        {"conf.d/**.cfg", "conf.d/deep.cfg", true},
    };
    for (const Row& row : rows) {
        INFO(row.pattern << " against " << row.path);
        CHECK(config_glob_match(row.pattern, row.path) == row.matches);
    }
    const std::map<std::string, std::string> files = {
        {"printer.cfg", ""}, {"macros/start.cfg", ""}, {"macros/end.cfg", ""}, {"other.cfg", ""}};
    CHECK(config_match_glob(files, "printer.cfg", "macros/*.cfg") ==
          std::vector<std::string>{"macros/end.cfg", "macros/start.cfg"});
}

TEST_CASE("resolve_active_files follows only what the include chain reaches",
          "[config][includes]") {
    struct Row {
        const char* name;
        std::map<std::string, std::string> files;
        std::set<std::string> active;
    };
    const Row rows[] = {
        {"plain, glob and nested includes, unlisted backups left out",
         {{"printer.cfg", "[include macros.cfg]\n[include conf.d/*.cfg]\n"},
          {"macros.cfg", "[include helpers.cfg]\n"},
          {"helpers.cfg", "[gcode_macro HELPER]\n"},
          {"conf.d/a.cfg", "[stepper_x]\n"},
          {"conf.d/b.cfg", "[fan]\n"},
          {"printer-backup.cfg", "[include macros.cfg]\n"}},
         {"printer.cfg", "macros.cfg", "helpers.cfg", "conf.d/a.cfg", "conf.d/b.cfg"}},
        {"cycle",
         {{"printer.cfg", "[include a.cfg]\n"}, {"a.cfg", "[include printer.cfg]\n"}},
         {"printer.cfg", "a.cfg"}},
        {"missing file", {{"printer.cfg", "[include gone.cfg]\n"}}, {"printer.cfg"}},
        // max_depth 5 reads depths 0 to 5.
        {"too deep",
         {{"printer.cfg", "[include f1.cfg]\n"},
          {"f1.cfg", "[include f2.cfg]\n"},
          {"f2.cfg", "[include f3.cfg]\n"},
          {"f3.cfg", "[include f4.cfg]\n"},
          {"f4.cfg", "[include f5.cfg]\n"},
          {"f5.cfg", "[include f6.cfg]\n"},
          {"f6.cfg", "# leaf\n"}},
         {"printer.cfg", "f1.cfg", "f2.cfg", "f3.cfg", "f4.cfg", "f5.cfg"}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(resolve_active_files(row.files, "printer.cfg", 5) == row.active);
    }

    // A file included from two places is read twice; one that includes itself is recursion,
    // which Klipper refuses.
    const std::map<std::string, std::string> files = {
        {"printer.cfg", "[include a.cfg]\n[include b.cfg]\n"},
        {"a.cfg", "[include common.cfg]\n"},
        {"b.cfg", "[include common.cfg]\n[include b.cfg]\n"},
        {"common.cfg", "[gcode_macro X]\ngcode: G28\n"},
    };
    std::vector<ConfigSegment> read_order;
    CHECK(resolve_active_files(files, "printer.cfg", 5, &read_order).size() == 4);
    auto reads = [&](const char* file) {
        return std::count_if(read_order.begin(), read_order.end(), [&](const ConfigSegment& s) {
            return s.file == file && s.begin == 0;
        });
    };
    CHECK(reads("common.cfg") == 2);
    CHECK(reads("b.cfg") == 1);
}

// download_include_graph

namespace {

/// Holds every download until the test answers it, so a case controls the order
/// and can read how many were outstanding at once.
struct DeferredDownloads {
    struct Pending {
        std::string path;
        helix::SharedCallback<void(std::string)> ok;
        helix::SharedCallback<void(std::string, bool)> fail;
    };

    std::map<std::string, std::string> server;
    std::vector<Pending> pending;
    std::vector<std::string> requested;
    size_t max_outstanding = 0;

    ConfigDownloadFn fn() {
        return [this](const std::string& path, helix::SharedCallback<void(std::string)> ok,
                      helix::SharedCallback<void(std::string, bool)> fail) {
            requested.push_back(path);
            pending.push_back({path, std::move(ok), std::move(fail)});
            max_outstanding = std::max(max_outstanding, pending.size());
        };
    }

    /// Answer the oldest outstanding download from `server`.
    bool answer_next() {
        if (pending.empty())
            return false;
        Pending p = std::move(pending.front());
        pending.erase(pending.begin());
        p.ok(server.at(p.path));
        return true;
    }

    void answer_all() {
        while (answer_next()) {
        }
    }

    bool fail_path(const std::string& path) {
        for (auto it = pending.begin(); it != pending.end(); ++it) {
            if (it->path == path) {
                Pending p = std::move(*it);
                pending.erase(it);
                p.fail("connection reset", false);
                return true;
            }
        }
        return false;
    }

    std::vector<std::string> listing() const {
        std::vector<std::string> out;
        for (const auto& [path, _] : server)
            out.push_back(path);
        return out;
    }
};

struct GraphResult {
    int completions = 0;
    int errors = 0;
    std::set<std::string> active;
    std::map<std::string, std::string> contents;
    std::string error;
};

void run_graph(DeferredDownloads& dl, GraphResult& r, size_t max_in_flight = 4) {
    download_include_graph(
        dl.listing(), "printer.cfg", dl.fn(),
        [&r](const std::set<std::string>& active, const std::map<std::string, std::string>& c) {
            ++r.completions;
            r.active = active;
            r.contents = c;
        },
        [&r](const std::string& err) {
            ++r.errors;
            r.error = err;
        },
        max_in_flight);
}

} // namespace

TEST_CASE("download_include_graph - fetches only files the include chain reaches",
          "[config][includes][include_graph]") {
    DeferredDownloads dl;
    dl.server = {
        {"printer.cfg", "[include macros.cfg]\n[include conf.d/*.cfg]\n[include sub/x.cfg]\n"},
        {"macros.cfg", "[gcode_macro PRINT_START]\ngcode:\n  G28\n"},
        {"conf.d/a.cfg", "[fan]\n"},
        {"conf.d/b.cfg", "[heater_bed]\n"},
        {"conf.d/nested/c.cfg", "[never]\n"},
        {"config_backups/printer-20250205_154251.cfg", "[include macros.cfg]\n"},
        {"sub/x.cfg", "[include y.cfg]\n[include ../macros.cfg]\n"},
        {"sub/y.cfg", "[include x.cfg]\n"},
        {"unrelated.cfg", "[nope]\n"},
    };
    GraphResult r;
    run_graph(dl, r);
    dl.answer_all();

    const std::set<std::string> expected = {"printer.cfg",  "macros.cfg", "conf.d/a.cfg",
                                            "conf.d/b.cfg", "sub/x.cfg",  "sub/y.cfg"};
    CHECK(std::set<std::string>(dl.requested.begin(), dl.requested.end()) == expected);
    CHECK(dl.requested.size() == expected.size()); // nothing fetched twice
    REQUIRE(r.completions == 1);
    CHECK(r.errors == 0);
    CHECK(r.active == expected);
    CHECK(r.contents.at("macros.cfg") == dl.server.at("macros.cfg"));
    CHECK(r.contents.count("config_backups/printer-20250205_154251.cfg") == 0);
}

TEST_CASE("download_include_graph - never has more than the limit outstanding",
          "[config][includes][include_graph]") {
    DeferredDownloads dl;
    for (int i = 0; i < 12; ++i) {
        const std::string name = "conf.d/f" + std::to_string(i) + ".cfg";
        dl.server[name] = "[x" + std::to_string(i) + "]\n";
    }
    dl.server["printer.cfg"] = "[include conf.d/*.cfg]\n";
    GraphResult r;
    run_graph(dl, r, 4);
    dl.answer_all();

    REQUIRE(r.completions == 1);
    CHECK(dl.requested.size() == 13);
    CHECK(dl.max_outstanding == 4);
    CHECK(r.active.size() == 13);
}

TEST_CASE("download_include_graph - a failed download reports an error, not a partial result",
          "[config][includes][include_graph]") {
    DeferredDownloads dl;
    dl.server = {
        {"printer.cfg", "[include a.cfg]\n[include b.cfg]\n[include c.cfg]\n"},
        {"a.cfg", "[a]\n"},
        {"b.cfg", "[gcode_macro PRINT_START]\ngcode:\n  G28\n"},
        {"c.cfg", "[include d.cfg]\n"},
        {"d.cfg", "[d]\n"},
    };
    GraphResult r;
    run_graph(dl, r);
    REQUIRE(dl.answer_next()); // printer.cfg
    REQUIRE(dl.fail_path("b.cfg"));
    CHECK(r.errors == 0); // a.cfg and c.cfg are still outstanding
    dl.answer_all();

    CHECK(r.completions == 0);
    REQUIRE(r.errors == 1);
    CHECK(r.error.find("b.cfg") != std::string::npos);
    // Nothing new is started once the result is known to be incomplete.
    CHECK(std::count(dl.requested.begin(), dl.requested.end(), "d.cfg") == 0);
}

TEST_CASE("download_include_graph - only a full queue is retried, before or after the call",
          "[config][includes][include_graph]") {
    struct Row {
        const char* name;
        bool before_return;
        bool queue_full;
    };
    const Row rows[] = {
        {"queue full, refused before the call returns", true, true},
        {"queue full, refused later", false, true},
        {"invalid path, refused before the call returns", true, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        DeferredDownloads dl;
        dl.server = {
            {"printer.cfg", "[include a.cfg]\n[include b.cfg]\n"},
            {"a.cfg", "[a]\n"},
            {"b.cfg", "[b]\n"},
        };
        auto deferred = dl.fn();
        helix::SharedCallback<void(std::string, bool)> refuse_later;
        bool refused = false;
        GraphResult r;
        // b.cfg is refused once, while a.cfg is still in flight.
        download_include_graph(
            dl.listing(), "printer.cfg",
            [&](const std::string& path, helix::SharedCallback<void(std::string)> ok,
                helix::SharedCallback<void(std::string, bool)> fail) {
                if (path == "b.cfg" && !refused) {
                    refused = true;
                    dl.requested.push_back(path);
                    if (row.before_return)
                        fail("refused", row.queue_full);
                    else
                        refuse_later = std::move(fail);
                    return;
                }
                deferred(path, std::move(ok), std::move(fail));
            },
            [&r](const std::set<std::string>& active, const std::map<std::string, std::string>&) {
                ++r.completions;
                r.active = active;
            },
            [&r](const std::string& err) {
                ++r.errors;
                r.error = err;
            });
        dl.answer_next(); // printer.cfg: a.cfg and b.cfg are requested
        if (refuse_later)
            refuse_later("refused", row.queue_full);
        dl.answer_all();

        REQUIRE(refused);
        CHECK(std::count(dl.requested.begin(), dl.requested.end(), "b.cfg") ==
              (row.queue_full ? 2 : 1));
        CHECK(r.completions == (row.queue_full ? 1 : 0));
        CHECK(r.errors == (row.queue_full ? 0 : 1));
        if (row.queue_full)
            CHECK(r.active == std::set<std::string>{"printer.cfg", "a.cfg", "b.cfg"});
        else
            CHECK(r.error.find("b.cfg") != std::string::npos);
    }
}

// api_config_download: the walk never reaches a destroyed API

namespace {

/// One printer whose API the test can destroy mid-walk.
struct TornDownPrinter {
    helix::PrinterState state;
    MoonrakerClientMock client;
    std::unique_ptr<MoonrakerAPIMock> api = std::make_unique<MoonrakerAPIMock>(client, state);

    TornDownPrinter() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        api->set_config_files({{"printer.cfg", "[include a.cfg]\n[printer]\n"},
                               {"a.cfg", "[include b.cfg]\n[a]\n"},
                               {"b.cfg", "[b]\n"}});
    }

    /// Runs the request queued for the walk's next download.
    static void step() {
        helix::ui::UpdateQueue::instance().drain();
    }
};

} // namespace

TEST_CASE("api_config_download issues no request once the API is destroyed",
          "[config][includes][include_walk_lifetime]") {
    TornDownPrinter printer;
    int completions = 0;
    std::string error;
    resolve_active_config_files_with_content(
        *printer.api,
        [&](const std::set<std::string>&, const std::map<std::string, std::string>&) {
            ++completions;
        },
        [&](const std::string& err) { error = err; });

    TornDownPrinter::step(); // printer.cfg arrives; a.cfg is requested
    printer.api.reset();     // printer teardown, between two downloads
    helix::ui::UpdateQueue::instance().drain_until_empty();

    CHECK(completions == 0);
    CHECK(error.find("disconnected") != std::string::npos);
}

TEST_CASE("api_config_download stops when its caller no longer wants the walk",
          "[config][includes][include_walk_lifetime]") {
    TornDownPrinter printer;
    bool wanted = true;
    int completions = 0;
    std::string error;
    download_config_include_graph(
        *printer.api, "printer.cfg", ".cfg",
        [&](const std::set<std::string>&, const std::map<std::string, std::string>&) {
            ++completions;
        },
        [&](const std::string& err) { error = err; },
        api_config_download(*printer.api, [&wanted] { return wanted; }));

    TornDownPrinter::step();
    wanted = false;
    helix::ui::UpdateQueue::instance().drain_until_empty();

    CHECK(completions == 0);
    CHECK_FALSE(error.empty());
}

namespace {

/// Answers listings from DeferredDownloads::server, recording what was asked for.
struct RecordingLister {
    const DeferredDownloads& dl;
    std::vector<std::string> dirs;
    int whole_trees = 0;

    ConfigListFn fn() {
        return [this](const std::string& dir, bool whole_tree,
                      helix::SharedCallback<void(std::vector<std::string>)> ok,
                      helix::SharedCallback<void(std::string, bool)>) {
            if (whole_tree)
                ++whole_trees;
            else
                dirs.push_back(dir);
            std::vector<std::string> out;
            for (const auto& [path, _] : dl.server) {
                if (whole_tree || config_get_directory(path) == dir)
                    out.push_back(path);
            }
            ok(std::move(out));
        };
    }
};

void run_walk(DeferredDownloads& dl, ConfigListFn list, GraphResult& r) {
    walk_include_graph(
        "printer.cfg", std::move(list), dl.fn(),
        [&r](const std::set<std::string>& active, const std::map<std::string, std::string>& c) {
            ++r.completions;
            r.active = active;
            r.contents = c;
        },
        [&r](const std::string& err) {
            ++r.errors;
            r.error = err;
        });
}

} // namespace

TEST_CASE("walk_include_graph lists only what the includes name",
          "[config][includes][include_graph]") {
    struct Row {
        const char* name;
        std::map<std::string, std::string> server;
        std::optional<std::set<std::string>> dirs; ///< nullopt: not the point of the row
        int whole_trees;
        std::set<std::string> active;
    };
    const Row rows[] = {
        {"each named directory is listed once",
         {{"printer.cfg", "[include macros.cfg]\n[include conf.d/*.cfg]\n[include conf.d/z.cfg]\n"},
          {"macros.cfg", "[m]\n"},
          {"conf.d/a.cfg", "[a]\n"},
          {"conf.d/z.cfg", "[z]\n"},
          {"mod/huge/never.cfg", "[never]\n"}},
         std::set<std::string>{"", "conf.d"},
         0,
         {"printer.cfg", "macros.cfg", "conf.d/a.cfg", "conf.d/z.cfg"}},
        {"dot segments",
         {{"printer.cfg", "[include ./mod/config/a.cfg]\n"},
          {"mod/config/a.cfg", "[include ../macros/*.cfg]\n"},
          {"mod/macros/base.cfg", "[gcode_macro PRINT_START]\n"}},
         std::nullopt,
         0,
         {"printer.cfg", "mod/config/a.cfg", "mod/macros/base.cfg"}},
        {"a wildcard directory needs the whole tree",
         {{"printer.cfg", "[include */x.cfg]\n[include deep/**/y.cfg]\n"},
          {"a/x.cfg", "[x]\n"},
          {"deep/b/c/y.cfg", "[y]\n"}},
         std::nullopt,
         1,
         {"printer.cfg", "a/x.cfg", "deep/b/c/y.cfg"}},
        {"a path no listing can name is never asked about",
         {{"printer.cfg", "[include gone/a.cfg]\n[include ../b.cfg]\n[include /c.cfg]\n"
                          "[include a..b/d.cfg]\n"}},
         std::set<std::string>{"", "gone"},
         0,
         {"printer.cfg"}},
        {"absent root file", {{"other.cfg", "[o]\n"}}, std::nullopt, 0, {}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        DeferredDownloads dl;
        dl.server = row.server;
        RecordingLister lister{dl};
        GraphResult r;
        run_walk(dl, lister.fn(), r);
        dl.answer_all();

        CHECK(r.errors == 0);
        CHECK(r.completions == 1);
        CHECK(r.active == row.active);
        CHECK(lister.whole_trees == row.whole_trees);
        CHECK(dl.requested.empty() == row.active.empty());
        if (row.dirs) {
            CHECK(std::set<std::string>(lister.dirs.begin(), lister.dirs.end()) == *row.dirs);
            CHECK(lister.dirs.size() == row.dirs->size());
        }
    }
}

TEST_CASE("walk_include_graph retries a listing refused for a full queue",
          "[config][includes][include_graph]") {
    DeferredDownloads dl;
    dl.server = {
        {"printer.cfg", "[include one/a.cfg]\n[include two/b.cfg]\n"},
        {"one/a.cfg", "[a]\n"},
        {"two/b.cfg", "[b]\n"},
    };
    using Ok = helix::SharedCallback<void(std::vector<std::string>)>;
    std::vector<std::pair<std::string, Ok>> held;
    int two_requests = 0;
    ConfigListFn list = [&](const std::string& dir, bool, Ok ok,
                            helix::SharedCallback<void(std::string, bool)> fail) {
        if (dir == "two" && ++two_requests == 1) {
            fail("queue full", true); // "one" is still outstanding
            return;
        }
        held.emplace_back(dir, std::move(ok));
    };
    GraphResult r;
    run_walk(dl, std::move(list), r);
    auto answer_held = [&] {
        while (!held.empty()) {
            auto [dir, ok] = std::move(held.front());
            held.erase(held.begin());
            std::vector<std::string> out;
            for (const auto& [path, _] : dl.server) {
                if (config_get_directory(path) == dir)
                    out.push_back(path);
            }
            ok(std::move(out));
        }
    };
    answer_held();
    dl.answer_all();
    answer_held();
    dl.answer_all();
    answer_held();
    dl.answer_all();

    CHECK(two_requests == 2);
    CHECK(r.errors == 0);
    REQUIRE(r.completions == 1);
    CHECK(r.active == std::set<std::string>{"printer.cfg", "one/a.cfg", "two/b.cfg"});
}

namespace {

/// Counts every whole-root listing the API layer is asked for.
class ListingSpyFiles : public MoonrakerFileAPIMock {
  public:
    using MoonrakerFileAPIMock::MoonrakerFileAPIMock;
    int whole_root_lists = 0;
    std::vector<std::string> dirs_listed;

    bool refuse_listings = false;

    void get_directory(const std::string& root, const std::string& path,
                       FileListCallback on_success, ErrorCallback on_error) override {
        dirs_listed.push_back(path);
        if (refuse_listings) {
            MoonrakerError err;
            err.type = MoonrakerErrorType::UNKNOWN;
            err.message = "listing refused";
            on_error(err);
            return;
        }
        inside_directory_ = true;
        MoonrakerFileAPIMock::get_directory(root, path, std::move(on_success), std::move(on_error));
        inside_directory_ = false;
    }

    int whole_root_recursive_lists = 0;

    void list_files(const std::string& root, const std::string& path, bool recursive,
                    FileListCallback on_success, ErrorCallback on_error) override {
        if (!inside_directory_) {
            ++whole_root_lists;
            whole_root_recursive_lists += recursive ? 1 : 0;
        }
        MoonrakerFileAPIMock::list_files(root, path, recursive, std::move(on_success),
                                         std::move(on_error));
    }

  private:
    bool inside_directory_ = false;
};

class ListingSpyApi : public MoonrakerAPIMock {
  public:
    ListingSpyApi(helix::MoonrakerClient& client, helix::PrinterState& state)
        : MoonrakerAPIMock(client, state), spy_(client) {}
    MoonrakerFileAPI& files() override {
        return spy_;
    }
    ListingSpyFiles spy_;
};

} // namespace

TEST_CASE("download_config_include_graph lists the whole config root only for a wildcard directory",
          "[config][includes][include_graph]") {
    MoonrakerClientMock client;
    helix::PrinterState state;
    ListingSpyApi api(client, state);
    std::map<std::string, std::string> files;
    std::set<std::string> expected;
    int whole_root_lists = 0;
    SECTION("plain includes list only the directories they name") {
        files = {
            {"printer.cfg", "[include conf.d/*.cfg]\n"},
            {"conf.d/a.cfg", "[a]\n"},
            {"conf.d/b.txt", "[not a config]\n"},
            {"mod_data/helixscreen/config/z.cfg", "[z]\n"},
        };
        expected = {"printer.cfg", "conf.d/a.cfg"};
    }
    SECTION("a wildcard directory lists the whole tree, recursively") {
        files = {{"printer.cfg", "[include */x.cfg]\n"}, {"a/x.cfg", "[x]\n"}};
        expected = {"printer.cfg", "a/x.cfg"};
        whole_root_lists = 1;
    }
    api.set_config_files(files);
    api.spy_.set_config_files(files);

    std::set<std::string> active;
    std::string error;
    download_config_include_graph(
        api, "printer.cfg", ".cfg",
        [&](const std::set<std::string>& a, const std::map<std::string, std::string>&) {
            active = a;
        },
        [&](const std::string& err) { error = err; });
    helix::ui::UpdateQueue::instance().drain_until_empty();

    CHECK(error.empty());
    CHECK(active == expected);
    CHECK(api.spy_.whole_root_lists == whole_root_lists);
    CHECK(api.spy_.whole_root_recursive_lists == whole_root_lists);
    if (whole_root_lists == 0) {
        CHECK(std::set<std::string>(api.spy_.dirs_listed.begin(), api.spy_.dirs_listed.end()) ==
              std::set<std::string>{"", "conf.d"});
    }
}

TEST_CASE("download_config_include_graph reports a refused directory listing as its error",
          "[config][includes][include_graph]") {
    MoonrakerClientMock client;
    helix::PrinterState state;
    ListingSpyApi api(client, state);
    const std::map<std::string, std::string> files = {{"printer.cfg", "[include conf.d/a.cfg]\n"},
                                                      {"conf.d/a.cfg", "[a]\n"}};
    api.set_config_files(files);
    api.spy_.set_config_files(files);
    api.spy_.refuse_listings = true;

    int completions = 0;
    std::string error;
    download_config_include_graph(
        api, "printer.cfg", ".cfg",
        [&](const std::set<std::string>&, const std::map<std::string, std::string>&) {
            ++completions;
        },
        [&](const std::string& err) { error = err; });
    helix::ui::UpdateQueue::instance().drain_until_empty();

    CHECK(completions == 0);
    CHECK(error.find("listing refused") != std::string::npos);
}
