// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_gcode_preview_fetcher.cpp
 * @brief GcodePreviewFetcher::ensure_local: one transfer per path, every waiter
 *        told, and a copy trusted only at the server's size.
 *
 * Downloads are held by the transfer mock until the test releases them, so
 * callers can arrive before, during and after a transfer.
 */

#include "../helix_test_fixture.h"
#include "../test_helpers/planted_gcode.h"
#include "../test_helpers/print_status_preview_fixture.h"
#include "config.h"
#include "core/gcode_filename.h"
#include "core/update_queue.h"
#include "gcode_preview_cache.h"
#include "gcode_preview_fetcher.h"
#include "gcode_preview_gate.h"

#include <fstream>
#include <string>
#include <vector>

using helix::ui::GcodePreviewFetcher;

namespace {

constexpr const char* REMOTE = "pause_markers_demo.gcode";

/// File listings that park until the test delivers them.
class HeldFileListing : public MoonrakerFileAPIMock {
  public:
    using MoonrakerFileAPIMock::MoonrakerFileAPIMock;

    void list_files(const std::string&, const std::string&, bool, FileListCallback on_success,
                    ErrorCallback on_error) override {
        pending_ = std::move(on_success);
        pending_error_ = std::move(on_error);
    }

    bool pending() const {
        return static_cast<bool>(pending_);
    }

    void deliver(const std::vector<FileInfo>& files) {
        auto done = std::move(pending_);
        pending_ = nullptr;
        done(files);
    }

    void fail() {
        auto failed = std::move(pending_error_);
        pending_ = nullptr;
        MoonrakerError err;
        err.message = "root .temp not registered";
        failed(err);
    }

  private:
    FileListCallback pending_;
    ErrorCallback pending_error_;
};

class HeldListingAPIMock : public DelayedMoonrakerAPIMock {
  public:
    HeldListingAPIMock(helix::MoonrakerClient& client, helix::PrinterState& state,
                       DelayedFileTransfers& transfers, HeldFileListing& listing)
        : DelayedMoonrakerAPIMock(client, state, transfers), listing_(listing) {}

    MoonrakerFileAPI& files() override {
        return listing_;
    }

  private:
    HeldFileListing& listing_;
};

class FetcherFixture : public HelixTestFixture {
  public:
    FetcherFixture() : client_(MoonrakerClientMock::PrinterType::VORON_24) {
        state_.init_subjects(false);
        transfers_.hold_transfers = true;
        api_ = std::make_unique<DelayedMoonrakerAPIMock>(client_, state_, transfers_);
        fetcher_.set_api(api_.get());
        local_ = (cache_.dir / "copy.gcode").string();
    }

    ~FetcherFixture() override {
        drain();
        state_.deinit_subjects();
    }

    void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    void ensure(uint64_t expected, std::vector<std::string>& ready,
                std::vector<GcodePreviewFetcher::Source>& sources, int& failed,
                const char* name = REMOTE) {
        fetcher_.ensure_local(
            "gcodes", name, local_, expected,
            [&](const std::string& path, GcodePreviewFetcher::Source source) {
                ready.push_back(path);
                sources.push_back(source);
            },
            [&](GcodePreviewFetcher::Unavailable) { ++failed; });
    }

    helix::test::ScopedCacheDir cache_;
    MoonrakerClientMock client_;
    helix::PrinterState state_;
    DelayedFileTransfers transfers_{client_, ""};
    std::unique_ptr<MoonrakerAPIMock> api_;
    GcodePreviewFetcher fetcher_{"FetcherTest"};
    std::string local_;
};

} // namespace

TEST_CASE_METHOD(FetcherFixture, "Fetcher: a local copy is used only at the expected size",
                 "[gcode_preview_fetcher]") {
    {
        std::ofstream copy(local_, std::ios::binary);
        copy << "12345";
    }
    std::vector<std::string> ready;
    std::vector<GcodePreviewFetcher::Source> sources;
    int failed = 0;

    ensure(5, ready, sources, failed);
    CHECK(transfers_.held_count() == 0);
    REQUIRE(ready.size() == 1);
    CHECK(sources[0] == GcodePreviewFetcher::Source::Cache);

    ensure(999, ready, sources, failed);
    CHECK(transfers_.held_count() == 1);
    CHECK(ready.size() == 1);
}

TEST_CASE_METHOD(FetcherFixture,
                 "Fetcher: a cached copy too costly to preview now is kept, not handed over",
                 "[gcode_preview_fetcher][preview_gate]") {
    const auto cached =
        cache_.dir / "gcode_temp" /
        helix::gcode::preview_cache_file_name(helix::gcode::kPreviewCachePrefix, REMOTE);
    std::filesystem::create_directories(cached.parent_path());
    {
        std::ofstream copy(cached, std::ios::binary);
        copy << "G1 X10 Y10 E1\n";
    }
    // A rate this low projects any file far over budget on this board.
    helix::Config* config = helix::Config::get_instance();
    helix::ui::save_preview_rate(
        *config, {1e-6, helix::ui::preview_rate_board(), helix::ui::preview_rate_version()});

    std::vector<std::string> ready;
    std::vector<GcodePreviewFetcher::Unavailable> why;
    helix::ScopedEnv metadata_fails("HELIX_MOCK_METADATA_404", "1");
    fetcher_.fetch(
        REMOTE, [&](const std::string& path) { ready.push_back(path); },
        [&](GcodePreviewFetcher::Unavailable reason) { why.push_back(reason); });
    drain();
    config->get_json("/display").erase("gcode_preview_rate");

    CHECK(ready.empty());
    CHECK(why == std::vector<GcodePreviewFetcher::Unavailable>{
                     GcodePreviewFetcher::Unavailable::TooExpensive});
    // Affordable again once the print ends, so the copy stays on disk.
    CHECK(std::filesystem::exists(cached));
}

TEST_CASE_METHOD(FetcherFixture, "Fetcher: a .temp listing landing after cancel starts nothing",
                 "[gcode_preview_fetcher]") {
    HeldFileListing listing{client_};
    HeldListingAPIMock api{client_, state_, transfers_, listing};
    fetcher_.set_api(&api);

    int ready = 0;
    int unavailable = 0;
    fetcher_.fetch(
        "model.3mf", [&](const std::string&) { ++ready; },
        [&](GcodePreviewFetcher::Unavailable) { ++unavailable; });
    REQUIRE(listing.pending());

    fetcher_.cancel();
    FileInfo shadow;
    shadow.path = "shadow_native_plate_1.gcode";
    shadow.size = 10;
    listing.deliver({shadow});
    drain();

    CHECK(ready == 0);
    CHECK(unavailable == 0);
    CHECK(transfers_.held_count() == 0);
    CHECK_FALSE(fetcher_.owns_file());
}

namespace {

/// A .3mf fetch against a .temp listing the test answers.
struct ThreeMfFetch {
    std::vector<std::string> ready;
    std::vector<GcodePreviewFetcher::Unavailable> unavailable;

    void start(GcodePreviewFetcher& fetcher, const std::string& filename) {
        fetcher.fetch(
            filename, [this](const std::string& path) { ready.push_back(path); },
            [this](GcodePreviewFetcher::Unavailable why) { unavailable.push_back(why); });
    }
};

FileInfo temp_file(const std::string& path, double modified = 0) {
    FileInfo f;
    f.path = path;
    f.size = 10;
    f.modified = modified;
    return f;
}

} // namespace

TEST_CASE_METHOD(FetcherFixture, "Fetcher: a .3mf with no G-code to show downloads nothing",
                 "[gcode_preview_fetcher][qidi]") {
    for (const bool listing_fails : {false, true}) {
        CAPTURE(listing_fails);
        HeldFileListing listing{client_};
        HeldListingAPIMock api{client_, state_, transfers_, listing};
        fetcher_.set_api(&api);

        ThreeMfFetch fetch;
        fetch.start(fetcher_, "Benchy.gcode.3mf");
        REQUIRE(listing.pending());
        if (listing_fails) {
            listing.fail();
        } else {
            listing.deliver({temp_file("unrelated.gcode")});
        }
        drain();

        CHECK(transfers_.held_count() == 0);
        CHECK(fetch.ready.empty());
        CHECK(fetch.unavailable == std::vector<GcodePreviewFetcher::Unavailable>{
                                       GcodePreviewFetcher::Unavailable::NoGcode});
        fetcher_.set_api(nullptr);
    }
}

TEST_CASE_METHOD(FetcherFixture, "Fetcher: a .3mf streams its extracted G-code from .temp",
                 "[gcode_preview_fetcher][qidi]") {
    HeldFileListing listing{client_};
    HeldListingAPIMock api{client_, state_, transfers_, listing};
    fetcher_.set_api(&api);

    std::string expected;
    std::vector<FileInfo> files;
    SECTION("a shadow_native_plate file, newest of several") {
        files = {temp_file("shadow_native_plate_1.gcode", 100),
                 temp_file("shadow_native_plate_2.gcode", 200)};
        expected = "shadow_native_plate_2.gcode";
    }
    SECTION("the plate extracted under the print's own name") {
        files = {temp_file("Benchy.gcode")};
        expected = "Benchy.gcode";
    }
    SECTION("the extracted name in a different case") {
        files = {temp_file("benchy.GCODE")};
        expected = "benchy.GCODE";
    }

    ThreeMfFetch fetch;
    fetch.start(fetcher_, "Benchy.gcode.3mf");
    REQUIRE(listing.pending());
    listing.deliver(files);
    drain();

    CHECK(fetch.unavailable.empty());
    REQUIRE(transfers_.held_count() == 1);
    CHECK(transfers_.release(expected));
    drain();
}

TEST_CASE_METHOD(FetcherFixture,
                 "Fetcher: a transport that keeps no local copies is not asked for one",
                 "[gcode_preview_fetcher]") {
    transfers_.local_copies = false;
    std::vector<GcodePreviewFetcher::Unavailable> reasons;
    for (int i = 0; i < 2; ++i) {
        fetcher_.ensure_local(
            "gcodes", REMOTE, local_, 0, [](const std::string&, GcodePreviewFetcher::Source) {},
            [&](GcodePreviewFetcher::Unavailable why) { reasons.push_back(why); });
    }
    drain();

    CHECK(transfers_.held_count() == 0);
    CHECK_FALSE(fetcher_.is_downloading(local_));
    CHECK(reasons == std::vector<GcodePreviewFetcher::Unavailable>(
                         2, GcodePreviewFetcher::Unavailable::NoLocalCopies));
}

TEST_CASE_METHOD(FetcherFixture,
                 "Fetcher: preview cache lease keeps a shared temp file until every owner discards",
                 "[gcode_preview_fetcher]") {
    std::string delivered;
    int unavailable = 0;
    fetcher_.fetch(
        REMOTE, [&](const std::string& path) { delivered = path; },
        [&](GcodePreviewFetcher::Unavailable) { ++unavailable; });
    drain();
    REQUIRE(transfers_.held_count() == 1);
    REQUIRE(transfers_.release(REMOTE));
    drain();

    REQUIRE(unavailable == 0);
    REQUIRE_FALSE(delivered.empty());
    REQUIRE(std::filesystem::exists(delivered));
    REQUIRE(helix::gcode::preview_cache_in_use(delivered));

    // A second view retains the same cache path: the first owner's discard must
    // leave the file intact until the second owner releases it too.
    helix::gcode::PreviewCacheLease second_owner(delivered);
    fetcher_.discard_file();
    CHECK_FALSE(fetcher_.owns_file());
    CHECK(std::filesystem::exists(delivered));
    CHECK(helix::gcode::preview_cache_in_use(delivered));

    CHECK(second_owner.release_and_try_remove());
    CHECK_FALSE(std::filesystem::exists(delivered));
    CHECK_FALSE(helix::gcode::preview_cache_in_use(delivered));
}

TEST_CASE_METHOD(FetcherFixture,
                 "Fetcher: two fetchers on one cache path share one transfer even if initiator "
                 "cancels or is destroyed",
                 "[gcode_preview_fetcher]") {
    std::filesystem::create_directories(cache_.dir / "gcode_temp");
    const std::string shared_path =
        (cache_.dir / "gcode_temp" /
         helix::gcode::preview_cache_file_name(helix::gcode::kPreviewCachePrefix, REMOTE))
            .string();

    std::string second_path;
    int second_failed = 0;

    {
        GcodePreviewFetcher initiator{"DetailView"};
        initiator.set_api(api_.get());
        int first_ready = 0;
        initiator.ensure_local(
            "gcodes", REMOTE, shared_path, 0,
            [&](const std::string&, GcodePreviewFetcher::Source) { ++first_ready; },
            [](GcodePreviewFetcher::Unavailable) {});
        drain();
        REQUIRE(transfers_.held_count() == 1);
        REQUIRE(fetcher_.is_downloading(shared_path));

        // Second fetcher joins the same transfer rather than starting a second
        // HTTP download onto the same temp path.
        fetcher_.fetch(
            REMOTE, [&](const std::string& path) { second_path = path; },
            [&](GcodePreviewFetcher::Unavailable) { ++second_failed; });
        drain();
        CHECK(transfers_.held_count() == 1);

        // Initiator cancels and is destroyed while the transfer is still running.
        initiator.cancel();
    }

    REQUIRE(transfers_.release(REMOTE));
    drain();

    CHECK(second_failed == 0);
    CHECK(second_path == shared_path);
    CHECK(std::filesystem::exists(shared_path));
    CHECK(fetcher_.owns_file());
    CHECK_FALSE(fetcher_.is_downloading(shared_path));
}

TEST_CASE_METHOD(FetcherFixture,
                 "Fetcher: preview_cache_sweep_partials removes stale .part files and keeps "
                 "complete copies",
                 "[gcode_preview_fetcher]") {
    const auto dir = cache_.dir / "gcode_temp";
    std::filesystem::create_directories(dir);
    const auto complete = dir / "preview_123.gcode";
    const auto part1 = dir / "preview_123.gcode.1.part";
    const auto part2 = dir / "preview_456.gcode.part";
    {
        std::ofstream(complete, std::ios::binary) << "G1 X1\n";
        std::ofstream(part1, std::ios::binary) << "partial";
        std::ofstream(part2, std::ios::binary) << "partial";
    }

    CHECK(helix::gcode::preview_cache_sweep_partials(dir.string()) == 2);
    CHECK(std::filesystem::exists(complete));
    CHECK_FALSE(std::filesystem::exists(part1));
    CHECK_FALSE(std::filesystem::exists(part2));
}

TEST_CASE_METHOD(FetcherFixture,
                 "Fetcher: adopt_owned_file replaces and removes a different previously owned copy",
                 "[gcode_preview_fetcher]") {
    std::filesystem::create_directories(cache_.dir / "gcode_temp");
    const auto first = cache_.dir / "gcode_temp" / "preview_old.gcode";
    const auto second = cache_.dir / "gcode_temp" / "preview_new.gcode";
    {
        std::ofstream(first, std::ios::binary) << "G1 X1\n";
        std::ofstream(second, std::ios::binary) << "G1 X2\n";
    }

    fetcher_.adopt_owned_file(first.string());
    REQUIRE(helix::gcode::preview_cache_in_use(first.string()));

    fetcher_.adopt_owned_file(second.string());
    CHECK_FALSE(std::filesystem::exists(first));
    CHECK(std::filesystem::exists(second));
    CHECK(helix::gcode::preview_cache_in_use(second.string()));

    fetcher_.discard_file();
    CHECK_FALSE(std::filesystem::exists(second));
}
