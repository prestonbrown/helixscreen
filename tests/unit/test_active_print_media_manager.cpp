// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_active_print_media_manager.cpp
 * @brief Unit tests for ActivePrintMediaManager class
 *
 * Tests the media manager that:
 * - Observes print_filename_ subject from PrinterState
 * - Processes raw filename to display name
 * - Loads thumbnails via MoonrakerAPI
 * - Updates print_display_filename_ and print_thumbnail_path_ subjects
 * - Uses generation counter for stale callback detection
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/active_print_media_manager_test_access.h"
#include "../test_helpers/moonraker_client_test_access.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/thumbnail_test_png.h"
#include "active_print_media_manager.h"
#include "app_globals.h"
#include "async_lifetime_guard.h"
#include "core/gcode_filename.h"
#include "material_z_offset_state.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "moonraker_file_api.h"
#include "moonraker_file_transfer_api.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "test_helpers/update_queue_test_access.h"
#include "three_mf_reader.h"
#include "thumbnail_cache.h"
#include "thumbnail_processor.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using json = nlohmann::json;
using namespace helix;
using namespace helix::ui;

// What the shared subject carries when the current file has no thumbnail. It is
// NEVER the empty string: ActivePrintMediaManager publishes an explicit
// placeholder so no consumer has to carry its own empty-path branch (a "" src is
// classified LV_IMAGE_SRC_VARIABLE by LVGL and dereferenced as a descriptor).
//
// This namespace-scope initializer is also LOAD-BEARING for the whole binary:
// no_thumbnail_placeholder() caches its resolution in a function-local static
// on first call, and this runs before any test body — so tests that temporarily
// set_asset_root() (test_asset_root.cpp) can never be the first caller and pin
// a non-default root into the cache. Do not inline it into the fixture.
static const std::string kNoThumb = helix::ActivePrintMediaManager::no_thumbnail_placeholder();

class ActivePrintMediaManagerTestFixture : public LVGLTestFixture {
  public:
    ActivePrintMediaManagerTestFixture() {
        restart();
    }

    ~ActivePrintMediaManagerTestFixture() override {
        // The manager observes state_, so it goes first
        manager_.reset();
        helix::ui::UpdateQueue::instance().drain();
        PrinterStateTestAccess::reset(state_);
    }

    /// A fresh manager over a fresh PrinterState.
    void restart() {
        manager_.reset();
        helix::ui::UpdateQueue::instance().drain();
        PrinterStateTestAccess::reset(state_);
        state_.init_subjects(false); // no XML registration in tests
        manager_ = std::make_unique<helix::ActivePrintMediaManager>(state_);
    }

  protected:
    PrinterState& state() {
        return state_;
    }

    helix::ActivePrintMediaManager& manager() {
        return *manager_;
    }

    // Helper to update print filename via status JSON (simulates Moonraker notification)
    void set_print_filename(const std::string& filename) {
        json status = {{"print_stats", {{"filename", filename}}}};
        state_.update_from_status(status);
        // Drain all queued UI updates, including nested queue_update calls from
        // deferred observers (observer → handler → display filename setter)
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    // Get current print_filename (raw)
    std::string get_print_filename() {
        return lv_subject_get_string(state_.print_state().get_print_filename_subject());
    }

    // Get current print_display_filename (processed for UI)
    std::string get_display_filename() {
        return lv_subject_get_string(state_.print_state().get_print_display_filename_subject());
    }

    // Get current print_thumbnail_path
    std::string get_thumbnail_path() {
        return lv_subject_get_string(state_.print_state().get_print_thumbnail_path_subject());
    }

  private:
    PrinterState state_;
    std::unique_ptr<helix::ActivePrintMediaManager> manager_;
};

TEST_CASE_METHOD(ActivePrintMediaManagerTestFixture,
                 "ActivePrintMediaManager: the display name is the file's base name, the "
                 "original's for a HelixScreen temp file",
                 "[ActivePrintMediaManager]") {
    struct Row {
        std::vector<std::string> filenames; // set in order; the last one is shown
        std::string display;                // exact, or the start of it when prefix is set
        bool prefix = false;                // a long name may be truncated
    };
    const Row rows[] = {
        {{"benchy.gcode"}, "benchy"},
        {{"my_models/benchy.gcode"}, "benchy"},
        {{"projects/2025/january/test_models/benchy_0.2mm_PLA.gcode"}, "benchy_0.2mm_PLA"},
        // A modified print runs from .helix_temp/modified_<stamp>_<original>.
        {{".helix_temp/modified_1234567890_Body1.gcode"}, "Body1"},
        {{".helix_temp/modified_9876543210_My_Cool_Print.gcode"}, "My_Cool_Print"},
        {{"My Model (v2) - Final.gcode"}, "My Model (v2) - Final"},
        {{"Model.GCODE"}, "Model"},
        {{"Model.GCode"}, "Model"},
        {{std::string(100, 'x') + ".gcode"}, "xxxx", true},
        // Rapid changes leave the last; a repeat of the same name changes nothing.
        {{"print1.gcode", "print2.gcode", "print3.gcode"}, "print3"},
        {{"same_file.gcode", "same_file.gcode"}, "same_file"},
    };
    for (const auto& row : rows) {
        CAPTURE(row.filenames.back());
        for (const auto& f : row.filenames) {
            set_print_filename(f);
        }
        CHECK(get_print_filename() == row.filenames.back());
        if (row.prefix) {
            CHECK(get_display_filename().rfind(row.display, 0) == 0);
        } else {
            CHECK(get_display_filename() == row.display);
        }
    }
}

// An empty filename preserves the finished job's name and picture (abort, then
// firmware restart); a different file replaces them. A preparing job's identity
// is recorded at commit, while print_stats still names the previous one.
TEST_CASE_METHOD(ActivePrintMediaManagerTestFixture,
                 "ActivePrintMediaManager: the name and picture follow the job through its files",
                 "[ActivePrintMediaManager][preparing][1339]") {
    enum class Op { File, Thumb, Preset, Override, ClearOverride, Begin, Confirm, Supersede };
    struct Step {
        Op op;
        const char* file = "";
        const char* path = "";
    };
    struct Row {
        const char* name;
        std::vector<Step> steps;
        const char* display;    ///< nullptr = not checked
        const char* thumb_file; ///< nullptr = not checked
        const char* thumb_path; ///< nullptr = not checked, "" = the placeholder
    };
    const char* kPic = "A:/cache/pic.bin";
    const Row rows[] = {
        {"an empty filename keeps both",
         {{Op::File, "test.gcode"}, {Op::Thumb, "test.gcode", kPic}, {Op::File, ""}},
         "test",
         "test.gcode",
         kPic},
        {"the override names a temp file",
         {{Op::Override, "original_model.gcode"},
          {Op::File, ".helix_temp/modified_12345_original_model.gcode"}},
         "original_model",
         nullptr,
         nullptr},
        {"a cleared override",
         {{Op::File, "first.gcode"},
          {Op::Override, "override.gcode"},
          {Op::ClearOverride},
          {Op::File, "second.gcode"}},
         "second",
         nullptr,
         nullptr},
        {"a pre-extracted thumbnail",
         {{Op::Preset, "usb.gcode", kPic}},
         nullptr,
         "usb.gcode",
         kPic},
        {"survives its file arriving",
         {{Op::Preset, "usb.gcode", kPic}, {Op::File, "usb.gcode"}},
         "usb",
         "usb.gcode",
         kPic},
        {"cleared by an empty one",
         {{Op::Preset, "usb.gcode", kPic}, {Op::Preset, "usb.gcode", ""}},
         nullptr,
         nullptr,
         ""},
        {"a new file after idle",
         {{Op::File, "a.gcode"},
          {Op::Thumb, "a.gcode", kPic},
          {Op::File, ""},
          {Op::File, "b.gcode"}},
         "b",
         nullptr,
         ""},
        {"a direct switch",
         {{Op::File, "a.gcode"}, {Op::Thumb, "a.gcode", kPic}, {Op::File, "b.gcode"}},
         "b",
         nullptr,
         ""},
        {"a reprint keeps its picture",
         {{Op::File, "a.gcode"}, {Op::Thumb, "a.gcode", kPic}, {Op::File, "a.gcode"}},
         "a",
         "a.gcode",
         kPic},
        {"preparing adopts its job over the previous one",
         {{Op::File, "previous.gcode"}, {Op::Begin, "next.gcode"}},
         "next",
         nullptr,
         nullptr},
        {"and keeps it while the previous one is still reported",
         {{Op::File, "previous.gcode"},
          {Op::Begin, "committed.gcode"},
          {Op::File, "previous.gcode"}},
         "committed",
         nullptr,
         nullptr},
        {"a reprint of a temp file shows the original name",
         {{Op::Begin, ".helix_temp/modified_1748_orig.gcode"}},
         "orig",
         nullptr,
         nullptr},
        {"a superseded job releases its claim",
         {{Op::Begin, "mine.gcode"}, {Op::Supersede}, {Op::File, "theirs.gcode"}},
         "theirs",
         nullptr,
         nullptr},
        {"a confirmed job keeps it for the temp file",
         {{Op::Begin, "mine.gcode"},
          {Op::Confirm},
          {Op::File, ".helix_temp/modified_1748_mine.gcode"}},
         "mine",
         nullptr,
         nullptr},
        {"and for a reprint",
         {{Op::Begin, "again.gcode"},
          {Op::Confirm},
          {Op::File, "again.gcode"},
          {Op::File, ""},
          {Op::File, "again.gcode"}},
         "again",
         "again.gcode",
         nullptr},
        {"a print started elsewhere drops it (#1339)",
         {{Op::Begin, "a.gcode"},
          {Op::Confirm},
          {Op::File, "a.gcode"},
          {Op::File, ""},
          {Op::File, "b.gcode"}},
         "b",
         "b.gcode",
         nullptr},
        {"as do back-to-back ones",
         {{Op::Begin, "a.gcode"},
          {Op::Confirm},
          {Op::File, "a.gcode"},
          {Op::File, "b.gcode"},
          {Op::File, "c.gcode"}},
         "c",
         "c.gcode",
         nullptr},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        restart();
        auto& print = state().print_state();
        for (const Step& step : row.steps) {
            switch (step.op) {
            case Op::File:
                set_print_filename(step.file);
                break;
            case Op::Thumb:
                print.set_print_thumbnail(step.file, step.path);
                break;
            case Op::Preset:
                manager().set_thumbnail_path(step.file, step.path);
                break;
            case Op::Override:
                print.set_print_identity_override(step.file);
                break;
            case Op::ClearOverride:
                print.clear_print_identity_override();
                break;
            case Op::Begin:
                print.begin_preparing(helix::PrintJobRef{step.file, "", ""});
                break;
            case Op::Confirm:
                print.retire_preparing(helix::PreparingExit::Confirmed);
                break;
            case Op::Supersede:
                print.retire_preparing(helix::PreparingExit::Superseded);
                break;
            }
            helix::ui::UpdateQueue::instance().drain_until_empty();
        }
        if (row.display) {
            CHECK(get_display_filename() == row.display);
        }
        if (row.thumb_file) {
            CHECK(print.get_print_thumbnail_file() == row.thumb_file);
        }
        if (row.thumb_path) {
            CHECK(get_thumbnail_path() == (*row.thumb_path ? row.thumb_path : kNoThumb));
        }
    }
}

TEST_CASE_METHOD(ActivePrintMediaManagerTestFixture,
                 "ActivePrintMediaManager: first print clears a leftover thumbnail path",
                 "[ActivePrintMediaManager][thumbnail]") {
    // The reported field bug (Discord, jeremytodd1): the app reconnects or
    // restarts mid-print, so THIS manager never processed the previous print —
    // last_loaded_thumbnail_filename_ is empty. The shared subject, however,
    // still carries the previous print's path. The first filename this manager
    // ever sees must clear that leftover, not adopt it.
    state().print_state().set_print_thumbnail("previous.gcode", "A:/cache/previous.bin");
    REQUIRE(get_thumbnail_path() == "A:/cache/previous.bin");

    set_print_filename("brand_new.gcode");

    REQUIRE(get_display_filename() == "brand_new");
    // The leftover must be dropped, and the identity must describe the file we
    // are now loading for — not the finished print.
    CHECK(get_thumbnail_path() == kNoThumb);
    CHECK(state().print_state().get_print_thumbnail_file() != "previous.gcode");
}

// The metadata callback arrives on the WebSocket thread, possibly after a newer
// load or after the manager is destroyed. These tests hold it and fire it late.

namespace {

/// File API that captures the metadata request instead of answering it, so the
/// test controls exactly when (and after which lifecycle event) the success
/// callback fires. get_file_metadata is virtual on MoonrakerFileAPI (parity with
/// the virtual HTTP transfer methods the transfer mock overrides).
class CapturingFileAPI : public MoonrakerFileAPI {
  public:
    using MoonrakerFileAPI::MoonrakerFileAPI;

    void get_file_metadata(const std::string& filename, FileMetadataCallback on_success,
                           ErrorCallback on_error, bool silent = false) override {
        (void)silent;
        last_filename_ = filename;
        pending_.push_back(std::move(on_success));
        pending_errors_.push_back(std::move(on_error));
    }

    /// Number of captured (not-yet-fired) metadata callbacks.
    [[nodiscard]] size_t pending_count() const {
        return pending_.size();
    }
    [[nodiscard]] bool has_pending() const {
        return !pending_.empty();
    }

    /// Fire the Nth captured callback (0-based) with the given metadata, WITHOUT
    /// consuming it from the list (so callers can fire callbacks in any order).
    void fire_index(size_t index, const FileMetadata& metadata) {
        REQUIRE(index < pending_.size());
        auto cb = pending_[index];
        cb(metadata);
    }

    /// Fire the most recently captured callback.
    void fire_last(const FileMetadata& metadata) {
        REQUIRE(!pending_.empty());
        fire_index(pending_.size() - 1, metadata);
    }

    /// Fire the Nth captured ERROR callback (0-based) with the given error.
    void fire_error_index(size_t index, const MoonrakerError& err) {
        REQUIRE(index < pending_errors_.size());
        auto cb = pending_errors_[index];
        REQUIRE(cb);
        cb(err);
    }

    /// Fire the most recently captured error callback.
    void fire_error_last(const MoonrakerError& err) {
        REQUIRE(!pending_errors_.empty());
        fire_error_index(pending_errors_.size() - 1, err);
    }

    /// Filename of the most recent metadata request.
    [[nodiscard]] const std::string& last_filename() const {
        return last_filename_;
    }

  private:
    std::vector<FileMetadataCallback> pending_;
    std::vector<ErrorCallback> pending_errors_;
    std::string last_filename_;
};

/// Transfer API whose download_thumbnail synchronously "succeeds" without
/// writing a file. ThumbnailCache::process_and_callback then hands the missing
/// path to ThumbnailProcessor, whose worker reports the read failure and falls
/// back to invoking on_success with the PNG path. That fallback crosses two
/// async hops (pool task, then UpdateQueue), so tests must settle both — see
/// ActivePrintMediaAsyncFixture::drain().
class StubTransferAPI : public MoonrakerFileTransferAPI {
  public:
    explicit StubTransferAPI(helix::MoonrakerClient& client)
        : MoonrakerFileTransferAPI(client, base_url_storage()) {}

    void download_thumbnail(const std::string& thumbnail_path, const std::string& cache_path,
                            StringCallback on_success, ErrorCallback on_error) override {
        last_thumbnail_path_ = thumbnail_path;
        download_count_++;
        if (capture_downloads_) {
            captured_.push_back(Captured{cache_path, std::move(on_success)});
            return;
        }
        if (fail_downloads_) {
            MoonrakerError err;
            err.message = "stub download failure";
            if (on_error) {
                on_error(err);
            }
            return;
        }
        if (on_success) {
            on_success(cache_path);
        }
    }

    /// Holds every gcode header request open instead of sending it, so no
    /// real HTTP request outlives the test and a test can fire its error late.
    void download_file_partial(const std::string& root, const std::string& path, size_t max_bytes,
                               StringCallback on_success, ErrorCallback on_error,
                               CancelFlag = nullptr) override {
        (void)root;
        (void)path;
        (void)max_bytes;
        partial_successes_.push_back(std::move(on_success));
        partial_errors_.push_back(std::move(on_error));
    }
    [[nodiscard]] size_t partial_count() const {
        return partial_errors_.size();
    }

    /// Answer the most recent held header request with @p content.
    void fire_partial_last(const std::string& content) {
        REQUIRE(!partial_successes_.empty());
        auto cb = partial_successes_.back();
        cb(content);
    }

    /// Serve @p bytes as the file @p path to the ranged and tail reads a .3mf
    /// archive is read with, synchronously; offsets read are recorded.
    void serve_archive(const std::string& path, std::string bytes) {
        archives_[path] = std::move(bytes);
    }
    void download_file_tail(const std::string& root, const std::string& path, size_t max_bytes,
                            StringCallback on_success, ErrorCallback on_error) override {
        (void)root;
        auto it = archives_.find(path);
        if (it == archives_.end()) {
            on_error(MoonrakerError::file_not_found("download_file_tail", path));
            return;
        }
        const std::string& f = it->second;
        on_success(f.substr(f.size() - std::min(max_bytes, f.size())));
    }
    void download_file_range(const std::string& root, const std::string& path, uint64_t offset,
                             size_t len, StringCallback on_success, ErrorCallback on_error,
                             CancelFlag = nullptr) override {
        (void)root;
        auto it = archives_.find(path);
        if (it == archives_.end()) {
            if (path.find(".gcode") != std::string::npos) {
                reads_.push_back({offset, len, std::move(on_success), std::move(on_error)});
                return;
            }
            on_error(MoonrakerError::file_not_found("download_file_range", path));
            return;
        }
        range_offsets_.push_back(offset);
        const std::string& f = it->second;
        on_success(offset < f.size() ? f.substr(static_cast<size_t>(offset), len) : "");
    }
    /// A ranged read of a G-code file, held open until the test answers it.
    struct HeldRead {
        uint64_t offset;
        size_t len;
        StringCallback on_success;
        ErrorCallback on_error;
        /// Answer as the server would for a file holding @p file.
        void serve(const std::string& file) const {
            auto cb = on_success;
            cb(offset < file.size() ? file.substr(static_cast<size_t>(offset), len) : "");
        }
        void fail(const MoonrakerError& err) const {
            auto cb = on_error;
            cb(err);
        }
    };
    /// Copied out: answering one can start another.
    [[nodiscard]] HeldRead read(size_t index) const {
        REQUIRE(index < reads_.size());
        return reads_[index];
    }
    [[nodiscard]] size_t read_count() const {
        return reads_.size();
    }
    [[nodiscard]] const std::vector<uint64_t>& range_offsets() const {
        return range_offsets_;
    }
    void fire_partial_error_last(const MoonrakerError& err) {
        REQUIRE(!partial_errors_.empty());
        auto cb = partial_errors_.back();
        REQUIRE(cb);
        cb(err);
    }

    void set_fail_downloads(bool fail) {
        fail_downloads_ = fail;
    }
    [[nodiscard]] int download_count() const {
        return download_count_;
    }
    /// Moonraker path of the most recent thumbnail download.
    [[nodiscard]] const std::string& last_thumbnail_path() const {
        return last_thumbnail_path_;
    }

    /// Hold subsequent downloads open instead of completing them inline, so a
    /// test can let a newer print supersede the load that started them.
    void set_capture_downloads(bool capture) {
        capture_downloads_ = capture;
    }
    [[nodiscard]] size_t captured_downloads() const {
        return captured_.size();
    }
    /// Complete a held download as if its PNG had just finished transferring.
    void fire_captured_download(size_t index) {
        REQUIRE(index < captured_.size());
        auto cb = captured_[index].on_success;
        REQUIRE(cb);
        cb(captured_[index].cache_path);
    }

  private:
    struct Captured {
        std::string cache_path;
        StringCallback on_success;
    };

    // Ctor stores a reference to the URL string; keep storage with static duration.
    static const std::string& base_url_storage() {
        static const std::string url = "http://stub.invalid";
        return url;
    }

    bool fail_downloads_ = false;
    bool capture_downloads_ = false;
    int download_count_ = 0;
    std::string last_thumbnail_path_;
    std::vector<Captured> captured_;
    std::vector<HeldRead> reads_;
    std::vector<StringCallback> partial_successes_;
    std::vector<ErrorCallback> partial_errors_;
    std::map<std::string, std::string> archives_;
    std::vector<uint64_t> range_offsets_;
};

/// MoonrakerAPI that installs the CapturingFileAPI in place of the real file API
/// and a StubTransferAPI in place of the real HTTP transfer API.
class CapturingMoonrakerAPI : public MoonrakerAPI {
  public:
    CapturingMoonrakerAPI(helix::MoonrakerClient& client, helix::PrinterState& state)
        : MoonrakerAPI(client, state) {
        // file_api_ / file_transfer_api_ are protected; swap in test implementations.
        file_api_ = std::make_unique<CapturingFileAPI>(client);
        file_transfer_api_ = std::make_unique<StubTransferAPI>(client);
    }

    CapturingFileAPI& capturing_files() {
        return static_cast<CapturingFileAPI&>(files());
    }

    StubTransferAPI& stub_transfers() {
        return static_cast<StubTransferAPI&>(transfers());
    }
};

/// Fixture that wires the manager to a CapturingMoonrakerAPI so metadata
/// callbacks can be fired on demand, after a lifecycle event.
class ActivePrintMediaAsyncFixture : public LVGLTestFixture {
  public:
    ActivePrintMediaAsyncFixture() : mock_client_(MoonrakerClientMock::PrinterType::VORON_24) {
        PrinterStateTestAccess::reset(state_);
        state_.init_subjects(false);
        api_ = std::make_unique<CapturingMoonrakerAPI>(mock_client_, state_);
        manager_ = std::make_unique<helix::ActivePrintMediaManager>(state_);
        manager_->set_api(api_.get());
    }

    ~ActivePrintMediaAsyncFixture() override {
        manager_.reset();
        api_.reset();
        helix::ui::UpdateQueue::instance().drain();
        PrinterStateTestAccess::reset(state_);
    }

    /// A fresh manager and PrinterState on the same API. Requests already captured stay.
    void restart() {
        // Listener names carry the manager's address, which the next manager can reuse, and
        // the client keeps the first handler registered under a name.
        const std::string owner = std::to_string(reinterpret_cast<uintptr_t>(manager_.get()));
        api_->unregister_method_callback("notify_filelist_changed", "apmm_filelist_" + owner);
        api_->unregister_method_callback("notify_klippy_ready", "apmm_klippy_ready_" + owner);
        manager_.reset();
        helix::ui::UpdateQueue::instance().drain();
        PrinterStateTestAccess::reset(state_);
        state_.init_subjects(false);
        manager_ = std::make_unique<helix::ActivePrintMediaManager>(state_);
        manager_->set_api(api_.get());
    }

  protected:
    PrinterState& state() {
        return state_;
    }
    helix::ActivePrintMediaManager& manager() {
        return *manager_;
    }
    CapturingFileAPI& files() {
        return api_->capturing_files();
    }

    StubTransferAPI& transfers_stub() {
        return api_->stub_transfers();
    }

    MoonrakerClientMock& client() {
        return mock_client_;
    }

    /// Set the print filename WITHOUT draining the queue, so deferred applies
    /// stay pending until the test decides to drain.
    void set_print_filename_no_drain(const std::string& filename) {
        json status = {{"print_stats", {{"filename", filename}}}};
        state_.update_from_status(status);
    }

    /// Settle every hop a thumbnail load takes before asserting on its result.
    ///
    /// ThumbnailCache::process_and_callback() opens the PNG inside a
    /// ThumbnailProcessor pool task, and that task reports back through
    /// UpdateQueue. Draining the queue alone races the worker: the callback that
    /// publishes print_thumbnail_path_ has usually not been queued yet, so the
    /// subject still reads empty. Join the pool first, then drain — and repeat,
    /// since a drained callback can commit further pool work.
    ///
    /// Test the settled condition BEFORE draining, never after. It is
    /// drain_until_empty() that commits the pool task (the metadata callback it runs
    /// reaches process_file_async), and pending_tasks() is HThreadPool::taskNum()
    /// — queue depth only. A worker that has already dequeued that task reports
    /// zero while still running it, so a post-drain check reads "settled" and
    /// returns before the result exists. wait_for_completion() is the accurate
    /// join: it waits for in-flight tasks too.
    void drain() {
        auto& processor = helix::ThumbnailProcessor::instance();
        auto& queue = helix::ui::UpdateQueue::instance();
        for (int pass = 0; pass < 4; ++pass) {
            processor.wait_for_completion();
            if (processor.pending_tasks() == 0 && UpdateQueueTestAccess::queue_empty(queue)) {
                break;
            }
            queue.drain_until_empty();
        }
    }

    int get_layer_total() {
        return lv_subject_get_int(state_.print_state().get_print_layer_total_subject());
    }

    std::string get_thumbnail_path() {
        return lv_subject_get_string(state_.print_state().get_print_thumbnail_path_subject());
    }

    static FileMetadata make_metadata(uint32_t layer_count) {
        FileMetadata m;
        m.layer_count = layer_count;
        m.estimated_time = 0; // no estimate -> exercises layer path cleanly
        return m;
    }

    /// Metadata that includes a thumbnail entry. Pass a unique relative path
    /// per test so ThumbnailCache disk-cache hits from previous runs can't
    /// short-circuit the download we want to observe.
    static FileMetadata make_metadata_with_thumb(uint32_t layer_count,
                                                 const std::string& thumb_path) {
        FileMetadata m = make_metadata(layer_count);
        m.thumbnails.push_back(ThumbnailInfo{thumb_path, 300, 300});
        return m;
    }

    /// Unique thumbnail relative path (avoids cross-run ThumbnailCache hits).
    static std::string unique_thumb_path(const char* stem) {
        static std::atomic<uint64_t> counter{0};
        auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        return std::string(".thumbs/") + stem + "_" + std::to_string(now) + "_" +
               std::to_string(counter.fetch_add(1)) + ".png";
    }

    /// Simulate a Moonraker notification arriving (fires the persistent method
    /// callbacks the manager registered on the client).
    void fire_notification(const std::string& method, const json& msg) {
        MoonrakerClientTestAccess::fire_method_callbacks(mock_client_, method, msg);
    }

    std::unique_ptr<helix::ActivePrintMediaManager>& manager_ptr() {
        return manager_;
    }

  private:
    MoonrakerClientMock mock_client_;
    PrinterState state_;
    std::unique_ptr<CapturingMoonrakerAPI> api_;
    std::unique_ptr<helix::ActivePrintMediaManager> manager_;
};

} // namespace

TEST_CASE_METHOD(ActivePrintMediaAsyncFixture,
                 "ActivePrintMediaManager: metadata callback after manager destroy does not apply",
                 "[ActivePrintMediaManager][async][lifetime]") {
    // Start a load; the capturing API holds the metadata callback.
    set_print_filename_no_drain("doomed.gcode");
    drain(); // flush display-name update so only the layer apply is in flight later
    REQUIRE(files().has_pending());

    // The metadata arrives (bg thread) and the manager applies layer_total via
    // the lifetime-guarded defer path.
    files().fire_last(make_metadata(/*layer_count=*/137));

    // Owner is destroyed BEFORE the deferred apply runs (soft restart / reconnect).
    // AsyncLifetimeGuard destructor invalidates all outstanding tokens.
    manager_ptr().reset();

    // Now the deferred apply runs. It must be skipped — applying it would be a
    // use-after-free against the destroyed manager's captured state.
    drain();

    REQUIRE(get_layer_total() == 0);
}

TEST_CASE_METHOD(ActivePrintMediaAsyncFixture,
                 "ActivePrintMediaManager: gcode header error after manager destroy is skipped",
                 "[ActivePrintMediaManager][async][lifetime]") {
    set_print_filename_no_drain("doomed_header.gcode");
    drain();
    REQUIRE(files().has_pending());

    // A metadata error self-serves from the gcode header; the stub holds that
    // download open.
    MoonrakerError metadata_err;
    metadata_err.message = "Metadata not available";
    files().fire_error_last(metadata_err);
    drain();
    REQUIRE(transfers_stub().partial_count() == 1);

    (void)helix::async_lifetime::take_snapshot();
    manager_ptr().reset();

    // The download fails after the manager is gone (soft restart). Its error
    // body touches members, so it must be dropped rather than run.
    MoonrakerError download_err;
    download_err.message = "connection reset";
    transfers_stub().fire_partial_error_last(download_err);
    drain();

    auto snapshot = helix::async_lifetime::take_snapshot();
    bool skipped = false;
    for (const auto& entry : snapshot.entries) {
        if (entry.tag == "ActivePrintMediaManager::on_extract_error") {
            skipped = entry.count > 0;
        }
    }
    REQUIRE(skipped);
}

TEST_CASE_METHOD(ActivePrintMediaAsyncFixture,
                 "ActivePrintMediaManager: stale metadata callback (superseded gen) does not apply",
                 "[ActivePrintMediaManager][async][lifetime]") {
    // Load A starts; capture its metadata callback (index 0).
    set_print_filename_no_drain("print_a.gcode");
    drain();
    REQUIRE(files().pending_count() == 1);

    // Load B supersedes A (bumps generation) and captures a second callback (index 1).
    set_print_filename_no_drain("print_b.gcode");
    REQUIRE(files().pending_count() == 2);

    // B's metadata arrives FIRST and is applied (layer=222).
    files().fire_index(1, make_metadata(/*layer_count=*/222));
    drain();
    REQUIRE(get_layer_total() == 222);

    // A's (stale) metadata arrives LATE — its generation was superseded by B.
    // It must not clobber B's value: the apply side re-checks the generation.
    files().fire_index(0, make_metadata(/*layer_count=*/111));
    drain();

    REQUIRE(get_layer_total() == 222);
}

TEST_CASE_METHOD(ActivePrintMediaAsyncFixture,
                 "ActivePrintMediaManager: a superseded load cannot publish its thumbnail",
                 "[ActivePrintMediaManager][async][thumbnail]") {
    // The metadata callback's generation check is not enough on its own: a load
    // can clear metadata while it is still current and only lose the race later,
    // during the thumbnail download. Hold the download open so print B starts in
    // that window, then let A's image arrive.
    transfers_stub().set_capture_downloads(true);

    set_print_filename_no_drain("print_a.gcode");
    drain();
    REQUIRE(files().pending_count() == 1);

    // A's metadata resolves while A is still the current print, so the fetch
    // starts. The download is held, so nothing is published yet.
    files().fire_last(make_metadata_with_thumb(10, unique_thumb_path("superseded_publish")));
    drain();
    REQUIRE(transfers_stub().captured_downloads() == 1);
    REQUIRE(get_thumbnail_path() == kNoThumb);

    // Print B starts. process_filename() runs synchronously off the filename
    // subject write, so the load generation is bumped here — before A's
    // in-flight download completes. B's own metadata stays pending.
    transfers_stub().set_capture_downloads(false);
    set_print_filename_no_drain("print_b.gcode");
    drain();
    REQUIRE(files().pending_count() == 2);
    REQUIRE(get_thumbnail_path() == kNoThumb);

    // A's download finally lands and its PNG is pre-scaled. The result belongs
    // to a superseded load: publishing it would put print A's image on print B.
    transfers_stub().fire_captured_download(0);
    drain();

    CHECK(get_thumbnail_path() == kNoThumb);
    // Publishing also disarms recovery, so a leaked publish would additionally
    // stop B's own thumbnail from ever being retried.
    CHECK_FALSE(helix::ActivePrintMediaManagerTestAccess::thumbnail_loaded(manager()));
}

namespace {

/// The target ActivePrintMediaManager builds its request from. Planting under
/// any other target would produce a .bin the manager never looks for, and the
/// "not served" assertion below would then hold for the wrong reason.
helix::ThumbnailTarget active_print_target() {
    return helix::ThumbnailProcessor::get_target_for_display(helix::ThumbnailSize::Detail);
}

/// Metadata carrying both a thumbnail and the source mtime Moonraker reports.
FileMetadata metadata_with_thumb_modified(uint32_t layer_count, const std::string& thumb_path,
                                          double modified) {
    FileMetadata m;
    m.layer_count = layer_count;
    m.estimated_time = 0;
    m.modified = modified;
    m.thumbnails.push_back(ThumbnailInfo{thumb_path, 300, 300});
    return m;
}

} // namespace

TEST_CASE_METHOD(ActivePrintMediaAsyncFixture,
                 "ActivePrintMediaManager: a cached thumbnail is served only while the source is "
                 "no newer",
                 "[ActivePrintMediaManager][async][thumbnail]") {
    struct Row {
        const char* name;
        double source_modified;
        bool served;
    };
    const Row rows[] = {
        {"source last modified in 2001", 1000000000.0, true},
        {"re-sliced in 2100", 4102444800.0, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const std::string key = unique_thumb_path("freshness");
        const auto planted = helix::ThumbnailProcessor::instance().process_sync(
            kTinyPng, key, active_print_target());
        REQUIRE(planted.success);
        REQUIRE(ThumbnailCache::is_lvgl_path(planted.output_path));

        restart();
        set_print_filename_no_drain(row.served ? "reprint_control.gcode" : "reprint_stale.gcode");
        drain();
        const int downloads = transfers_stub().download_count();
        files().fire_last(metadata_with_thumb_modified(5, key, row.source_modified));
        drain();

        // A fresh hit downloads nothing; a stale one is dropped and fetched again.
        CHECK(transfers_stub().download_count() == downloads + (row.served ? 0 : 1));
        CHECK((get_thumbnail_path() == planted.output_path) == row.served);
        get_thumbnail_cache().invalidate(key);
    }
}

using TestAccess = helix::ActivePrintMediaManagerTestAccess;

namespace {
MoonrakerError make_error(const std::string& message) {
    MoonrakerError err;
    err.code = -32601;
    err.message = message;
    return err;
}
} // namespace

TEST_CASE_METHOD(ActivePrintMediaAsyncFixture,
                 "ActivePrintMediaManager: each kind of failed load retries, to its own cap",
                 "[ActivePrintMediaManager][retry]") {
    auto start = [this](const char* file) {
        set_print_filename_no_drain(file);
        drain();
    };
    auto fail = [this]() {
        files().fire_error_last(make_error("Metadata not available"));
        drain();
    };
    auto answer = [this](const FileMetadata& metadata) {
        files().fire_last(metadata);
        drain();
    };
    auto klippy_ready = [this]() {
        fire_notification("notify_klippy_ready", json{{"method", "notify_klippy_ready"}});
        drain();
    };
    auto pending = [this]() { return TestAccess::has_pending_retry(manager()); };
    auto count = [this]() { return TestAccess::retry_count(manager()); };

    // Moonraker has not scanned the just-uploaded file yet.
    start("just_uploaded.gcode");
    REQUIRE_FALSE(pending());
    fail();
    REQUIRE(pending());
    CHECK(count() == 1);
    CHECK(TestAccess::retry_filename(manager()) == "just_uploaded.gcode");
    REQUIRE(TestAccess::fire_pending_retry(manager()));
    REQUIRE(files().pending_count() == 2);
    answer(make_metadata_with_thumb(42, unique_thumb_path("retry_success")));
    CHECK(get_thumbnail_path() != kNoThumb);
    CHECK(TestAccess::thumbnail_loaded(manager()));
    CHECK(count() == 0);
    CHECK_FALSE(pending());
    CHECK(get_layer_total() == 42);
    klippy_ready(); // nothing to recover
    CHECK(files().pending_count() == 2);

    // Another file drops the pending retry and its state.
    start("first.gcode");
    fail();
    REQUIRE(pending());
    start("second.gcode");
    CHECK_FALSE(pending());
    CHECK(count() == 0);
    CHECK(TestAccess::retry_filename(manager()).empty());

    // A failed download retries too, and klippy ready reloads at once: after a
    // reconnect mid-print the filename never changes.
    transfers_stub().set_fail_downloads(true);
    answer(make_metadata_with_thumb(3, unique_thumb_path("dl_fail")));
    REQUIRE(pending());
    CHECK(count() == 1);
    CHECK_FALSE(TestAccess::thumbnail_loaded(manager()));
    transfers_stub().set_fail_downloads(false);
    size_t before = files().pending_count();
    klippy_ready();
    CHECK(files().pending_count() == before + 1);
    CHECK_FALSE(pending());
    CHECK(count() == 0);
    answer(make_metadata_with_thumb(3, unique_thumb_path("dl_recover")));
    CHECK(TestAccess::thumbnail_loaded(manager()));

    // No thumbnails is usually permanent, so it gets 2 retries, but a later
    // filelist notice for the file still reloads.
    start("no_thumbs.gcode");
    before = files().pending_count();
    for (int retry = 1; retry <= 2; retry++) {
        CAPTURE(retry);
        answer(make_metadata(/*layer_count=*/7));
        CHECK(get_layer_total() == 7);
        REQUIRE(pending());
        CHECK(count() == retry);
        REQUIRE(TestAccess::fire_pending_retry(manager()));
    }
    answer(make_metadata(7));
    CHECK_FALSE(pending());
    CHECK(files().pending_count() == before + 2);
    fire_notification("notify_filelist_changed",
                      json::parse(R"({"method":"notify_filelist_changed","params":
                          [{"action":"modify_file","item":{"path":"no_thumbs.gcode"}}]})"));
    drain();
    CHECK(files().pending_count() == before + 3);

    // A transport failure gets the whole ladder and then stops.
    start("never_scans.gcode");
    before = files().pending_count();
    int requests = 1;
    while (requests < TestAccess::max_attempts() + 3) {
        fail();
        if (!pending()) {
            break;
        }
        REQUIRE(TestAccess::fire_pending_retry(manager()));
        requests++;
    }
    CHECK(requests == TestAccess::max_attempts());
    fail();
    CHECK_FALSE(pending());
    CHECK(files().pending_count() == before + TestAccess::max_attempts() - 1);
}

TEST_CASE_METHOD(ActivePrintMediaAsyncFixture,
                 "ActivePrintMediaManager: subfolder print downloads its thumbnail from that "
                 "subfolder",
                 "[ActivePrintMediaManager][thumbnail]") {
    set_print_filename_no_drain("sub/dir/subfolder_thumb.gcode");
    drain();
    REQUIRE(files().pending_count() == 1);

    // Moonraker gives a thumbnail's relative_path relative to the gcode's own
    // directory, so the download has to prepend that directory.
    const std::string rel = unique_thumb_path("subfolder_thumb");
    files().fire_last(make_metadata_with_thumb(4, rel));
    drain();

    REQUIRE(transfers_stub().download_count() == 1);
    REQUIRE(transfers_stub().last_thumbnail_path() == "sub/dir/" + rel);
}

// Moonraker rewrites a file's thumbnails on a re-upload and the cache drops the
// copy the published path points at, so the loaded file must fetch again.
TEST_CASE_METHOD(ActivePrintMediaAsyncFixture,
                 "ActivePrintMediaManager: which filelist notices reload the current file",
                 "[ActivePrintMediaManager][retry]") {
    struct Row {
        const char* name;
        bool loaded;        ///< thumbnail on screen, else a retry is pending
        const char* notice; ///< the params entry; nullptr = no params at all
        const char* reload; ///< name fetched again, nullptr = left alone
    };
    const Row rows[] = {
        {"the current file is scanned", false,
         R"({"action":"create_file","item":{"path":"cur.gcode","root":"gcodes"}})", "cur.gcode"},
        {"re-uploaded in place", true, R"({"action":"create_file","item":{"path":"cur.gcode"}})",
         "cur.gcode"},
        {"moved into place", true,
         R"({"action":"move_file","source_item":{"path":".helix_temp/x.partial"},
             "item":{"path":"cur.gcode"}})",
         "cur.gcode"},
        {"renamed", false,
         R"({"action":"move_file","source_item":{"path":"cur.gcode"},
             "item":{"path":"archive/cur_v2.gcode"}})",
         "archive/cur_v2.gcode"},
        {"a move with no destination", false,
         R"({"action":"move_file","source_item":{"path":"cur.gcode"}})", nullptr},
        {"deleted while loading", false, R"({"action":"delete_file","item":{"path":"cur.gcode"}})",
         nullptr},
        {"deleted once loaded", true, R"({"action":"delete_file","item":{"path":"cur.gcode"}})",
         nullptr},
        {"another file, loading", false,
         R"({"action":"create_file","item":{"path":"other.gcode"}})", nullptr},
        {"another file, loaded", true, R"({"action":"create_file","item":{"path":"other.gcode"}})",
         nullptr},
        {"null fields", false, R"({"action":null,"item":null})", nullptr},
        {"no params", false, nullptr, nullptr},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        restart();
        set_print_filename_no_drain("cur.gcode");
        drain();
        if (row.loaded) {
            files().fire_last(make_metadata_with_thumb(5, unique_thumb_path("notice_old")));
        } else {
            files().fire_error_last(make_error("Metadata not available"));
        }
        drain();
        REQUIRE(TestAccess::thumbnail_loaded(manager()) == row.loaded);
        const std::string path = get_thumbnail_path();
        const size_t before = files().pending_count();

        json msg = {{"method", "notify_filelist_changed"}};
        if (row.notice) {
            msg["params"] = json::array({json::parse(row.notice)});
        }
        REQUIRE_NOTHROW(fire_notification("notify_filelist_changed", msg));
        drain();

        REQUIRE(files().pending_count() == before + (row.reload ? 1 : 0));
        if (!row.reload) {
            CHECK(get_thumbnail_path() == path);
            CHECK(TestAccess::thumbnail_loaded(manager()) == row.loaded);
            CHECK(TestAccess::has_pending_retry(manager()) != row.loaded);
            CHECK(TestAccess::retry_count(manager()) == (row.loaded ? 0 : 1));
            continue;
        }
        CHECK(files().last_filename() == row.reload);
        CHECK(get_thumbnail_path() == kNoThumb);
        CHECK_FALSE(TestAccess::thumbnail_loaded(manager()));
        CHECK_FALSE(TestAccess::has_pending_retry(manager()));
        CHECK(TestAccess::retry_count(manager()) == 0);

        files().fire_last(make_metadata_with_thumb(6, unique_thumb_path("notice_new")));
        drain();
        CHECK(TestAccess::thumbnail_loaded(manager()));
        CHECK(get_thumbnail_path() != kNoThumb);
        CHECK(get_thumbnail_path() != path);
        CHECK(get_layer_total() == 6);
    }
}

TEST_CASE_METHOD(ActivePrintMediaAsyncFixture,
                 "ActivePrintMediaManager: a job with no file behind it fetches no metadata",
                 "[ActivePrintMediaManager][retry]") {
    // Kalico's PRINT_PA_TOWER runs as a print named "PA tower": Moonraker has no
    // file of that name, so every fetch fails and the retry ladder ran its ten
    // attempts for nothing.
    set_print_filename_no_drain("PA tower");
    drain();
    CHECK(files().pending_count() == 0);
    CHECK_FALSE(TestAccess::has_pending_retry(manager()));
    CHECK(get_thumbnail_path() == kNoThumb);

    fire_notification("notify_klippy_ready", json{{"method", "notify_klippy_ready"}});
    drain();
    CHECK(files().pending_count() == 0);
}

TEST_CASE_METHOD(ActivePrintMediaAsyncFixture,
                 "ActivePrintMediaManager: a new file, or a job with none, drops the last media",
                 "[ActivePrintMediaManager][retry][door]") {
    auto abs_job = [this](const char* file) {
        set_print_filename_no_drain(file);
        drain();
        FileMetadata abs = make_metadata(/*layer_count=*/10);
        abs.filament_type = "ABS";
        files().fire_last(abs);
        drain();
        REQUIRE(state().print_state().print_materials() == std::vector<std::string>{"ABS"});
    };

    // A different file: its materials are unknown until its own metadata says.
    abs_job("abs_part.gcode");
    set_print_filename_no_drain("next_part.gcode");
    drain();
    CHECK(state().print_state().print_materials().empty());

    // The next file's fetch is still out when a job with no file starts.
    abs_job("abs_again.gcode");
    set_print_filename_no_drain("still_loading.gcode");
    drain();
    set_print_filename_no_drain("PA tower");
    drain();
    CHECK(state().print_state().print_materials().empty());

    FileMetadata late = make_metadata_with_thumb(42, unique_thumb_path("late_reply"));
    late.filament_type = "PETG";
    files().fire_last(late);
    drain();
    CHECK(get_thumbnail_path() == kNoThumb);
    CHECK(get_layer_total() != 42);
    CHECK(state().print_state().print_materials().empty());
}

TEST_CASE_METHOD(ActivePrintMediaAsyncFixture,
                 "ActivePrintMediaManager: a pre-set thumbnail still allows retry re-triggers",
                 "[ActivePrintMediaManager][thumbnail][retry]") {
    // PrintStartController pre-sets a USB / embedded-gcode thumbnail for the
    // file that is about to print. That is a legitimate reason to skip the
    // thumbnail FETCH — it is never a reason to disarm RECOVERY. Conflating the
    // two is what makes a wrong path permanent instead of transient.
    manager().set_thumbnail_path("usb_model.gcode", "A:/cache/usb_preset.bin");
    set_print_filename_no_drain("usb_model.gcode");
    drain();

    // The pre-set path belongs to this print, so it survives and no thumbnail
    // fetch is issued — but metadata is still requested.
    CHECK(get_thumbnail_path() == "A:/cache/usb_preset.bin");
    CHECK(TestAccess::thumbnail_origin(manager()) == helix::ThumbnailOrigin::PreSet);
    CHECK_FALSE(TestAccess::thumbnail_loaded(manager()));
    REQUIRE(files().pending_count() == 1);

    // Leg 1: the backoff ladder. A metadata failure schedules a retry, and the
    // retry body must actually re-issue the request.
    files().fire_error_last(make_error("Metadata not available"));
    drain();
    REQUIRE(TestAccess::has_pending_retry(manager()));
    REQUIRE(TestAccess::fire_pending_retry(manager()));
    CHECK(files().pending_count() == 2);

    // Leg 2: notify_klippy_ready (WebSocket reconnect mid-print).
    fire_notification("notify_klippy_ready", json{{"method", "notify_klippy_ready"}});
    drain();
    CHECK(files().pending_count() == 3);

    // Leg 3: notify_filelist_changed for the file being printed.
    json msg = {{"method", "notify_filelist_changed"},
                {"params", json::array({{{"action", "modify_file"},
                                         {"item", {{"path", "usb_model.gcode"}}}}})}};
    fire_notification("notify_filelist_changed", msg);
    drain();
    CHECK(files().pending_count() == 4);

    // Recovery stayed armed without ever clobbering the pre-set image.
    CHECK(get_thumbnail_path() == "A:/cache/usb_preset.bin");
}

TEST_CASE_METHOD(ActivePrintMediaAsyncFixture,
                 "ActivePrintMediaManager: notification after manager destroy is safe (expired "
                 "token no-ops)",
                 "[ActivePrintMediaManager][retry][lifetime]") {
    // Regression guard for the registration-lifetime story: unregistration is
    // skipped during teardown (get_moonraker_manager() is null by then), so the
    // method callbacks stay registered on the client. Safety relies on the
    // lifetime token captured at registration: bg-side parsing touches locals
    // only, and the token.defer() apply must no-op once the manager is gone.
    set_print_filename_no_drain("teardown.gcode");
    drain();
    REQUIRE(files().pending_count() == 1);

    manager_ptr().reset(); // destroy the manager (lifetime invalidated)

    json msg = {{"method", "notify_filelist_changed"},
                {"params", json::array({{{"action", "create_file"},
                                         {"item", {{"path", "teardown.gcode"}}}}})}};
    REQUIRE_NOTHROW(fire_notification("notify_filelist_changed", msg));
    REQUIRE_NOTHROW(
        fire_notification("notify_klippy_ready", json{{"method", "notify_klippy_ready"}}));
    drain(); // expired-token defers must no-op, not UAF

    REQUIRE(files().pending_count() == 1); // no reload fired against the dead manager
}

// The fetch at commit can run before the file is uploaded or scanned, and the
// filename does not change when the printer takes the job, so nothing else asks
// again (#526).
TEST_CASE_METHOD(ActivePrintMediaAsyncFixture,
                 "ActivePrintMediaManager: only a confirmed job missing its media asks again",
                 "[active_print_media][preparing][metadata]") {
    struct Row {
        const char* name;
        bool loaded_at_commit;
        helix::PreparingExit exit;
        bool asks_again;
    };
    const Row rows[] = {
        {"confirmed, load failed", false, helix::PreparingExit::Confirmed, true},
        {"confirmed, already loaded", true, helix::PreparingExit::Confirmed, false},
        {"never reached the printer", false, helix::PreparingExit::Cancelled, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        restart();
        const size_t start = files().pending_count();
        state().print_state().begin_preparing(helix::PrintJobRef{"job.gcode", "", ""});
        drain();
        REQUIRE(files().pending_count() == start + 1);
        if (row.loaded_at_commit) {
            files().fire_last(make_metadata_with_thumb(17, unique_thumb_path("at_commit")));
        } else {
            files().fire_error_last(make_error("file not found"));
        }
        drain();

        state().print_state().retire_preparing(row.exit);
        drain();
        REQUIRE(files().pending_count() == start + (row.asks_again ? 2 : 1));
        if (row.asks_again) {
            files().fire_last(make_metadata(42));
            drain();
            CHECK(get_layer_total() == 42);
        }
    }
}

namespace {

std::string three_mf_fixture(const char* name) {
    std::string dir = __FILE__;
    const auto pos = dir.rfind("/tests/unit/");
    dir = pos != std::string::npos ? dir.substr(0, pos) + "/tests/fixtures/three_mf/"
                                   : "tests/fixtures/three_mf/";
    std::ifstream in(dir + name, std::ios::binary);
    std::string bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    REQUIRE(!bytes.empty());
    return bytes;
}

/// Where @p entry_name's local header sits in @p archive.
uint64_t entry_offset(const std::string& archive, const std::string& entry_name) {
    std::vector<helix::zip::ZipEntry> entries;
    helix::zip::ZipError err = helix::zip::ZipError::None;
    REQUIRE(helix::zip::parse_central_directory(reinterpret_cast<const uint8_t*>(archive.data()),
                                                archive.size(), archive.size(), entries, err));
    const auto* e = helix::three_mf::find_archive_entry(entries, entry_name);
    REQUIRE(e != nullptr);
    return e->lh_offset;
}

} // namespace

TEST_CASE_METHOD(ActivePrintMediaAsyncFixture,
                 "ActivePrintMediaManager: a .3mf print's thumbnail comes out of its archive",
                 "[ActivePrintMediaManager][async][three_mf]") {
    const std::string bytes = three_mf_fixture("multi_plate.gcode.3mf");
    const std::string archive = "Set_" + std::to_string(::getpid()) + ".gcode.3mf";
    transfers_stub().serve_archive(archive, bytes);

    std::string expect_entry;
    SECTION("the plate a staged extract names, without asking the printer") {
        set_print_filename_no_drain(helix::gcode::make_extracted_plate_path(archive, 5));
        expect_entry = "Metadata/plate_5.png";
        drain();
        CHECK_FALSE(files().has_pending());
    }
    SECTION("a .3mf the printer runs itself: its first plate") {
        set_print_filename_no_drain(archive);
        expect_entry = "Metadata/plate_2.png";
        drain();
        REQUIRE(files().has_pending());
        MoonrakerError metadata_err;
        metadata_err.message = "Metadata not available";
        files().fire_error_last(metadata_err);
    }
    drain();

    // No G-code header read: the render is an entry of the archive.
    CHECK(transfers_stub().partial_count() == 0);
    const auto& offsets = transfers_stub().range_offsets();
    CHECK(std::find(offsets.begin(), offsets.end(), entry_offset(bytes, expect_entry)) !=
          offsets.end());
    const std::string thumb = get_thumbnail_path();
    INFO(thumb);
    CHECK(thumb.find(".bin") != std::string::npos);
}

TEST_CASE_METHOD(ActivePrintMediaAsyncFixture,
                 "ActivePrintMediaManager: a plate this screen started natively is described "
                 "from the archive",
                 "[ActivePrintMediaManager][async][three_mf][2063]") {
    const std::string bytes = three_mf_fixture("multi_plate.gcode.3mf");
    const std::string archive = "Native_" + std::to_string(::getpid()) + ".gcode.3mf";
    transfers_stub().serve_archive(archive, bytes);
    const std::string printer_id = PrinterPrintState::start_record_printer_id();

    // The commit-time load runs before the start names its plate.
    state().print_state().begin_preparing(PrintJobRef{archive, "", ""});
    drain();
    REQUIRE(files().has_pending());
    state().print_state().note_start_plate(printer_id, archive, 5);
    state().update_from_status(
        json{{"print_stats", {{"state", "printing"}, {"filename", archive}}}});
    drain();
    REQUIRE(state().print_state().confirmed_start_plate(printer_id, archive) == 5);
    CHECK(files().pending_count() == 1); // the archive answers, not a second metadata ask

    // The printer's metadata describes its default plate, 2, and arrives late.
    FileMetadata default_plate = make_metadata_with_thumb(200, unique_thumb_path("default"));
    default_plate.estimated_time = 5238;
    default_plate.filament_type = "ABS";
    files().fire_index(0, default_plate);
    drain();

    const auto& offsets = transfers_stub().range_offsets();
    CHECK(std::find(offsets.begin(), offsets.end(), entry_offset(bytes, "Metadata/plate_5.png")) !=
          offsets.end());
    CHECK(get_thumbnail_path().find(".bin") != std::string::npos);
    CHECK(state().print_state().get_estimated_print_time() == 1800);
    CHECK(state().print_state().print_materials() == std::vector<std::string>{"ABS", "PLA"});
}

TEST_CASE_METHOD(ActivePrintMediaAsyncFixture,
                 "ActivePrintMediaManager: a .3mf started elsewhere is described by its metadata",
                 "[ActivePrintMediaManager][async][three_mf][2063]") {
    const std::string bytes = three_mf_fixture("multi_plate.gcode.3mf");
    const std::string archive = "Elsewhere_" + std::to_string(::getpid()) + ".gcode.3mf";
    transfers_stub().serve_archive(archive, bytes);

    state().update_from_status(
        json{{"print_stats", {{"state", "printing"}, {"filename", archive}}}});
    drain();
    REQUIRE(files().has_pending());
    const std::string thumb = unique_thumb_path("elsewhere");
    FileMetadata default_plate = make_metadata_with_thumb(200, thumb);
    default_plate.estimated_time = 5238;
    default_plate.filament_type = "ABS";
    files().fire_last(default_plate);
    drain();

    CHECK(transfers_stub().range_offsets().empty());
    CHECK(transfers_stub().last_thumbnail_path() == thumb);
    CHECK(state().print_state().get_estimated_print_time() == 5238);
    CHECK(state().print_state().print_materials() == std::vector<std::string>{"ABS"});
}

// print_stats still names the previous job while another app's start runs, and
// the new file has no name anywhere before it opens.
TEST_CASE_METHOD(ActivePrintMediaManagerTestFixture,
                 "ActivePrintMediaManager: a printer-announced start names no file until the "
                 "printer does",
                 "[ActivePrintMediaManager][2054]") {
    auto pre_start = [this](bool on) {
        state().print_state().set_printer_side_pre_start(on);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    };
    auto report = [this](const json& print_stats) {
        state().update_from_status(json{{"print_stats", print_stats}});
        helix::ui::UpdateQueue::instance().drain_until_empty();
    };
    report({{"state", "cancelled"}, {"filename", "benchy.gcode"}});
    REQUIRE(get_display_filename() == "benchy");

    pre_start(true);
    CHECK(get_display_filename().empty());
    CHECK(get_thumbnail_path() == kNoThumb);
    pre_start(false); // abandoned: the previous job gets its name back
    CHECK(get_display_filename() == "benchy");

    pre_start(true); // a reprint of the same file is named once it opens
    report({{"state", "printing"}});
    CHECK(get_display_filename() == "benchy");
    pre_start(false);

    // A Klipper restart reports an empty filename and the name is kept; a new
    // start must still drop it.
    set_print_filename("");
    REQUIRE(get_display_filename() == "benchy");
    pre_start(true);
    CHECK(get_display_filename().empty());
    CHECK(get_thumbnail_path() == kNoThumb);
    pre_start(false);
}

TEST_CASE_METHOD(ActivePrintMediaAsyncFixture,
                 "ActivePrintMediaManager: a plate named after the commit-time load reloads it",
                 "[ActivePrintMediaManager][async][three_mf][2063]") {
    const std::string bytes = three_mf_fixture("multi_plate.gcode.3mf");
    const std::string archive = "Late_" + std::to_string(::getpid()) + ".gcode.3mf";
    transfers_stub().serve_archive(archive, bytes);
    const std::string printer_id = PrinterPrintState::start_record_printer_id();

    // The commit-time load finishes on the printer's default plate first.
    state().print_state().begin_preparing(PrintJobRef{archive, "", ""});
    drain();
    REQUIRE(files().has_pending());
    FileMetadata default_plate = make_metadata_with_thumb(200, unique_thumb_path("late"));
    default_plate.estimated_time = 5238;
    default_plate.filament_type = "ABS";
    files().fire_index(0, default_plate);
    drain();
    const auto& offsets = transfers_stub().range_offsets();
    REQUIRE(std::find(offsets.begin(), offsets.end(),
                      entry_offset(bytes, "Metadata/plate_5.png")) == offsets.end());

    // The start names plate 5, and the printer confirms it.
    state().print_state().note_start_plate(printer_id, archive, 5);
    state().update_from_status(
        json{{"print_stats", {{"state", "printing"}, {"filename", archive}}}});
    drain();
    INFO("metadata asks: " << files().pending_count());
    files().fire_last(default_plate);
    drain();
    CHECK(std::find(offsets.begin(), offsets.end(), entry_offset(bytes, "Metadata/plate_5.png")) !=
          offsets.end());
}

namespace {

using helix::material_zoffset::MaterialZOffsetState;

/// A printer whose own start macro keeps the per-material table, with Z offset
/// by material on.
class StartMaterialFixture : public ActivePrintMediaAsyncFixture {
  public:
    StartMaterialFixture() {
        discover(json::array({"gcode_macro START_PRINT", "gcode_macro _START_PRINT_VARS"}));
        offsets().set_enabled(nullptr, true);
    }
    ~StartMaterialFixture() {
        offsets().set_enabled(nullptr, false);
        discover(json::array());
    }

  protected:
    static MaterialZOffsetState& offsets() {
        return MaterialZOffsetState::instance();
    }
    static void discover(const json& objects) {
        helix::PrinterDiscovery hw;
        hw.parse_objects(objects);
        get_printer_state().set_hardware(hw);
        offsets().on_discovery(get_printer_state().get_discovery());
    }
    /// Moonraker's answer for a file whose project lists PLA first and whose
    /// first G or M line is at @p start_byte (0 = it did not say).
    static FileMetadata project(uint64_t start_byte) {
        FileMetadata metadata = make_metadata(10);
        metadata.filament_type = "PLA;PLA;ASA;ASA";
        metadata.gcode_start_byte = start_byte;
        return metadata;
    }
    void name(const std::string& file) {
        set_print_filename_no_drain(file);
        drain();
    }
    void start(const std::string& file, uint64_t start_byte = 1) {
        name(file);
        files().fire_last(project(start_byte));
        drain();
    }
    void serve(size_t read, const std::string& file) {
        transfers_stub().read(read).serve(file);
        drain();
    }
    void fail(size_t read) {
        transfers_stub().read(read).fail(make_error("read failed"));
        drain();
    }
    size_t reads() {
        return transfers_stub().read_count();
    }
    /// @p bytes of the comment lines an embedded thumbnail takes.
    static std::string thumbnails(size_t bytes) {
        std::string out;
        while (out.size() < bytes) {
            out += "; " + std::string(77, 'A') + "\n";
        }
        return out;
    }
    static std::string save_material() {
        const auto target = offsets().save_target();
        return target ? target->material : "(withheld)";
    }
};

} // namespace

TEST_CASE_METHOD(StartMaterialFixture,
                 "ActivePrintMediaManager: a Z offset save goes to the material the file gives "
                 "its start macro",
                 "[ActivePrintMediaManager][material_zoffset]") {
    start("asa_part.gcode");
    REQUIRE(reads() == 1);
    CHECK(save_material() == "(withheld)");

    SECTION("a later filament of the project") {
        serve(0, "START_PRINT BED_TEMP=100 MATERIAL=\"ASA\"\nT2\n");
        CHECK(save_material() == "ASA");
    }
    SECTION("no material passed: the default the macro applied") {
        serve(0, "START_PRINT BED_TEMP=100\nT2\n");
        CHECK(save_material() == "DEFAULT");
    }
    SECTION("no start call: the first filament") {
        serve(0, "G28\n");
        CHECK(save_material() == "PLA");
    }
    SECTION("a failed read is tried once more") {
        fail(0);
        REQUIRE(reads() == 2);
        CHECK_FALSE(offsets().material_unreadable());

        SECTION("and answers") {
            serve(1, "START_PRINT MATERIAL=ASA\n");
            CHECK(save_material() == "ASA");
        }
        SECTION("and fails: no material is guessed, until the next print") {
            fail(1);
            CHECK(reads() == 2);
            CHECK(save_material() == "(withheld)");
            CHECK(offsets().material_unreadable());
            start("petg_part.gcode");
            CHECK_FALSE(offsets().material_unreadable());
        }
    }
    SECTION("the next print: nothing is saved under the last one's, late answers included") {
        serve(0, "START_PRINT MATERIAL=ASA\n");
        REQUIRE(save_material() == "ASA");
        start("petg_part.gcode");
        REQUIRE(reads() == 2);
        CHECK(save_material() == "(withheld)");
        serve(0, "START_PRINT MATERIAL=ASA\n");
        CHECK(save_material() == "(withheld)");
        serve(1, "START_PRINT MATERIAL=PETG\n");
        CHECK(save_material() == "PETG");
    }
}

TEST_CASE_METHOD(StartMaterialFixture,
                 "ActivePrintMediaManager: the start call is found past any size of thumbnails",
                 "[ActivePrintMediaManager][material_zoffset]") {
    const std::string images = thumbnails(600 * 1024);
    // The call comes before the first G or M line, which is what Moonraker reports.
    const std::string call = "START_PRINT MATERIAL=ASA\n";
    const std::string file = images + call + "G28\n";

    SECTION("Moonraker says where the commands start") {
        start("big.gcode", images.size() + call.size());
        REQUIRE(reads() == 1);
        CHECK(transfers_stub().read(0).len <= 64 * 1024);
        serve(0, file);
        CHECK(save_material() == "ASA");
    }
    SECTION("it does not: a read that stops inside the thumbnails guesses nothing") {
        start("big.gcode", 0);
        REQUIRE(reads() == 1);
        serve(0, file);
        CHECK(save_material() == "(withheld)");
        CHECK(offsets().material_unreadable());
    }
    SECTION("it does not, and the whole file was read: the first filament") {
        start("small.gcode", 0);
        serve(0, "G28\nG1 X5\n");
        CHECK(save_material() == "PLA");
    }
}

TEST_CASE_METHOD(StartMaterialFixture,
                 "ActivePrintMediaManager: a print with no metadata never saves a Z offset under "
                 "the last print's material",
                 "[ActivePrintMediaManager][material_zoffset]") {
    start("pla_part.gcode");
    serve(0, "START_PRINT MATERIAL=PLA\n");
    REQUIRE(save_material() == "PLA");

    name("petg_part.gcode");
    CHECK(save_material() == "(withheld)");
    files().fire_error_last(make_error("Metadata not available"));
    drain();
    CHECK(save_material() == "(withheld)");
    REQUIRE(reads() == 2);

    SECTION("the file itself names it") {
        serve(1, "START_PRINT MATERIAL=PETG\n");
        CHECK(save_material() == "PETG");
    }
    SECTION("a file with no start call has no filament list to guess from") {
        serve(1, "G28\n");
        CHECK(offsets().material_unreadable());
    }
    SECTION("the file cannot be read either") {
        fail(1);
        fail(2);
        CHECK(offsets().material_unreadable());
    }
}

TEST_CASE_METHOD(StartMaterialFixture,
                 "ActivePrintMediaManager: giving up on a thumbnail keeps the start call's answer",
                 "[ActivePrintMediaManager][material_zoffset]") {
    // No thumbnail in the metadata, and the file's header is known to hold none
    // before the last attempt: that attempt starts a load of its own on giving up.
    start("plain.gcode");
    REQUIRE(transfers_stub().partial_count() == 1);
    transfers_stub().fire_partial_last("G28\n");
    drain();
    while (TestAccess::fire_pending_retry(manager())) {
        drain();
        files().fire_last(project(1));
        drain();
    }
    REQUIRE(transfers_stub().partial_count() == 1);
    REQUIRE(reads() > 1);
    serve(reads() - 1, "START_PRINT MATERIAL=ASA\n");
    CHECK(save_material() == "ASA");
}
