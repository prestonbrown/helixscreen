// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/thumbnail_cache.h"
#include "../../include/thumbnail_processor.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

/// Redirects ThumbnailCache's cache dir to a private temp tree for the life of
/// the object, then puts everything back.
///
/// Restoring HELIX_CACHE_DIR alone is NOT enough. Constructing any ThumbnailCache
/// re-points the global ThumbnailProcessor at that cache's directory, so a test
/// that builds one and then deletes its temp tree leaves the process-wide
/// processor aimed at a directory that no longer exists — and the next test to
/// touch it fails for reasons that look nothing like its own subject. Capture and
/// restore the processor's directory as well.
class ScopedCacheDir {
  public:
    explicit ScopedCacheDir(const std::string& tag) {
        const char* orig = std::getenv("HELIX_CACHE_DIR");
        had_orig_ = (orig != nullptr);
        orig_val_ = orig ? orig : "";
        orig_processor_dir_ = helix::ThumbnailProcessor::instance().get_cache_dir();

        root_ = std::filesystem::temp_directory_path() /
                ("helix_thumb_conc_" + tag + "_" + std::to_string(::getpid()));
        std::error_code ec;
        std::filesystem::remove_all(root_, ec);
        std::filesystem::create_directories(root_);
        setenv("HELIX_CACHE_DIR", root_.c_str(), 1);
    }

    ~ScopedCacheDir() {
        if (had_orig_) {
            setenv("HELIX_CACHE_DIR", orig_val_.c_str(), 1);
        } else {
            unsetenv("HELIX_CACHE_DIR");
        }
        helix::ThumbnailProcessor::instance().set_cache_dir(orig_processor_dir_);
        std::error_code ec;
        std::filesystem::remove_all(root_, ec);
    }

    const std::filesystem::path& path() const {
        return root_;
    }

  private:
    std::filesystem::path root_;
    std::string orig_val_;
    std::string orig_processor_dir_;
    bool had_orig_ = false;
};

/// Write @p count files of @p bytes each into @p dir with staggered mtimes, so
/// the oldest-first eviction order is well defined.
void seed_cache_files(const std::string& dir, int count, size_t bytes) {
    const std::string payload(bytes, 'x');
    for (int i = 0; i < count; ++i) {
        const auto path = std::filesystem::path(dir) / ("seed_" + std::to_string(i) + ".png");
        std::ofstream f(path, std::ios::binary);
        REQUIRE(f.good());
        f.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        f.close();
        std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now() +
                                                   std::chrono::seconds(i));
    }
}

/// Sum the readable regular files in @p dir without going through
/// ThumbnailCache, so an assertion about eviction cannot be satisfied by the
/// same accounting bug it is meant to catch.
size_t true_dir_size(const std::string& dir) {
    size_t total = 0;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        std::error_code e2;
        if (!std::filesystem::is_regular_file(entry.path(), e2) || e2) {
            continue;
        }
        const auto sz = std::filesystem::file_size(entry.path(), e2);
        if (!e2) {
            total += sz;
        }
    }
    return total;
}

/// Create a pair of symlinks pointing at each other. Resolving either yields
/// ELOOP, which std::filesystem reports as a filesystem_error rather than as
/// not_found — the same shape of failure a concurrent unlink causes mid-walk.
void make_unstattable_entry(const std::string& dir, const std::string& stem) {
    const auto a = std::filesystem::path(dir) / (stem + "_a.png");
    const auto b = std::filesystem::path(dir) / (stem + "_b.png");
    std::error_code ec;
    std::filesystem::remove(a, ec);
    std::filesystem::remove(b, ec);
    std::filesystem::create_symlink(b, a);
    std::filesystem::create_symlink(a, b);
}

/// Read a real PNG off disk. The repo's own assets are used rather than a
/// synthesised image so the decoder sees production-shaped input (interlacing,
/// palette, alpha) instead of the smallest thing that parses.
std::vector<uint8_t> read_file_bytes(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) {
        return {};
    }
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)),
                                std::istreambuf_iterator<char>());
}

} // namespace

// Eviction accounting and concurrency tests (prestonbrown/helixscreen#1207).
//
// evict_if_needed() is reached from the main thread and from every HttpExecutor
// worker, because MoonrakerFileTransferAPI invokes download_thumbnail's success
// callback on the pool thread. Measured on real hardware: 104 eviction events
// across 5 threads in 90 seconds, up to 4 in the same millisecond.
//
// The failure that produces is an accounting one. Both directory walks used a
// single try/catch wrapped around the whole loop, so ONE entry that cannot be
// stat'd discards the entire result:
//
//   - get_cache_size() returns the partial sum accumulated before the throw,
//     under-reporting the cache — so eviction concludes there is nothing to do.
//   - evict_if_needed()'s scan returns outright, skipping the pass entirely.
//
// A concurrent unlink is exactly what makes an entry un-stat'able mid-walk, which
// is why this only showed up under load. The tests below reproduce that
// deterministically with a symlink loop (ELOOP is a genuine stat error, unlike a
// dangling link, which reports as not_found and is skipped cleanly), then a
// threaded case pins the invariant that eviction is not best-effort.

TEST_CASE("Entries that cannot be stat'd stop neither size accounting nor eviction",
          "[assets][cache][1207]") {
    ScopedCacheDir scoped("unstattable");

    constexpr size_t kFileBytes = 16 * 1024;
    constexpr int kFileCount = 64;
    constexpr size_t LIMIT = 16 * kFileBytes; // 4x oversubscribed

    ThumbnailCache cache(4 * kFileCount * kFileBytes); // high enough that nothing evicts yet
    const std::string dir = cache.get_cache_dir();
    seed_cache_files(dir, kFileCount, kFileBytes);
    // Several interleaved bad entries: directory_iterator order is unspecified,
    // so one alone could happen to sort last and hide a truncated walk.
    make_unstattable_entry(dir, "bad0");
    make_unstattable_entry(dir, "bad1");
    make_unstattable_entry(dir, "bad2");

    // A bad entry costs only itself: a partial sum disables eviction.
    REQUIRE(cache.get_cache_size() == kFileBytes * kFileCount);

    cache.set_max_size(LIMIT);

    // Measured off the filesystem: an under-reporting get_cache_size() would
    // satisfy this for the wrong reason.
    const size_t final_size = true_dir_size(dir);
    INFO("true on-disk size: " << final_size << " limit: " << LIMIT);
    REQUIRE(final_size <= LIMIT);
}

TEST_CASE("Cache size query is safe while eviction runs on other threads",
          "[assets][cache][threading][1207][slow]") {
    ScopedCacheDir scoped("readers");

    constexpr size_t kFileBytes = 8 * 1024;
    constexpr int kFileCount = 96;
    constexpr size_t LIMIT = 24 * kFileBytes;

    ThumbnailCache cache(LIMIT);
    seed_cache_files(cache.get_cache_dir(), kFileCount, kFileBytes);

    std::atomic<bool> stop{false};
    std::atomic<int> reads{0};

    std::vector<std::thread> readers;
    for (int r = 0; r < 3; ++r) {
        readers.emplace_back([&] {
            while (!stop.load()) {
                (void)cache.get_cache_size();
                reads.fetch_add(1);
            }
        });
    }

    std::vector<std::thread> evictors;
    for (int e = 0; e < 3; ++e) {
        evictors.emplace_back([&] {
            for (int i = 0; i < 20; ++i) {
                cache.set_max_size(LIMIT);
            }
        });
    }
    for (auto& th : evictors) {
        th.join();
    }
    stop.store(true);
    for (auto& th : readers) {
        th.join();
    }

    REQUIRE(reads.load() > 0);
    REQUIRE(cache.get_cache_size() <= LIMIT);
}

// Concurrent decode/rescale/write against live eviction (#960, #1239).
//
// One debug bundle aborted with `malloc(): unsorted double linked list
// corrupted` 347 ms after a print started. The file being printed was a fresh
// upload with no cached thumbnail, and the cache was already over its 20 MB
// limit — so the cold-fetch pipeline ran three concurrent decode+rescale jobs
// on a two-worker pool while eviction unlinked files out from under them.
//
// test_thumbnail_cache_concurrency.cpp already pins eviction's *accounting*
// under threads (#1207). What it does not do is run the decoder at the same
// time. This file covers that half: real PNG bytes through
// ThumbnailProcessor::process_sync() — stb_image decode, stbir resize, the
// RGBA→BGRA swap, and the .bin write — on several threads at once, at mixed
// target sizes, while other threads evict against a limit small enough to keep
// unlinking continuously.
//
// It asserts nothing about eviction arithmetic. Its job is to give ASAN a wide
// window on the exact allocation traffic the bundle points at; a clean run is
// evidence, not proof, and a dirty one is the bug.
//
// Tagged [slow] — it is a stress loop, not a unit assertion.

TEST_CASE("Concurrent thumbnail decode survives eviction unlinking beneath it",
          "[assets][processor][cache][threading][960][slow]") {
    const std::vector<uint8_t> png = read_file_bytes("assets/images/benchy_thumbnail_white.png");
    REQUIRE_FALSE(png.empty()); // run from the repo root

    ScopedCacheDir scoped("decode_evict");

    // Small enough that eviction fires on essentially every pass, which is the
    // state the reporter's device was in (22 MB against a 20 MB limit).
    constexpr size_t kCacheLimitBytes = 256 * 1024;
    ThumbnailCache cache(kCacheLimitBytes);

    auto& processor = helix::ThumbnailProcessor::instance();
    processor.set_cache_dir(scoped.path().string());

    constexpr int kDecoderThreads = 4;
    constexpr int kEvictorThreads = 2;
    constexpr int kRounds = 40;

    // Mixed targets on purpose: the crash window had 164/200/300 in flight at
    // once, so every worker writes a differently-sized .bin into one directory.
    constexpr uint8_t kArgb8888 = 0x10;
    const std::vector<helix::ThumbnailTarget> targets = {
        {164, 164, kArgb8888}, {200, 200, kArgb8888}, {300, 300, kArgb8888}, {120, 120, kArgb8888}};

    std::atomic<bool> stop{false};
    std::atomic<int> decodes{0};

    std::vector<std::thread> evictors;
    evictors.reserve(kEvictorThreads);
    for (int e = 0; e < kEvictorThreads; ++e) {
        evictors.emplace_back([&] {
            // set_max_size() is the public entry point that runs an eviction
            // pass; same idiom as test_thumbnail_cache_concurrency.cpp. The
            // value never changes, so all churn comes from the pass itself.
            while (!stop.load(std::memory_order_relaxed)) {
                cache.set_max_size(kCacheLimitBytes);
            }
        });
    }

    std::vector<std::thread> decoders;
    decoders.reserve(kDecoderThreads);
    for (int t = 0; t < kDecoderThreads; ++t) {
        decoders.emplace_back([&, t] {
            for (int r = 0; r < kRounds; ++r) {
                const auto& target = targets[static_cast<size_t>((t + r) % targets.size())];
                // Distinct source identifiers so each thread hashes to its own
                // output filename most of the time, and collides sometimes —
                // both paths matter, the colliding one exercises the shared
                // "<path>.tmp" staging name in write_lvgl_bin().
                const std::string source =
                    "stress_" + std::to_string((t + r) % 3) + "_" + std::to_string(r % 5) + ".png";
                auto result = processor.process_sync(png, source, target);
                if (result.success) {
                    decodes.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }

    for (auto& th : decoders) {
        th.join();
    }
    stop.store(true, std::memory_order_relaxed);
    for (auto& th : evictors) {
        th.join();
    }

    // The pipeline must actually have run — a run where every decode failed
    // would pass ASAN trivially and prove nothing.
    REQUIRE(decodes.load() > 0);
}
