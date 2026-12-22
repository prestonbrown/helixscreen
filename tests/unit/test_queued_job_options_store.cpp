// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_queued_job_options_store.cpp
 * @brief Wiring of the queue option store and automatic_transition through
 * the mock Moonraker: the database round trip on refresh, and add_job
 * returning the queued_jobs list.
 *
 * Run with: ./build/bin/helix-tests "[job_queue][options_store]"
 *
 * Pure rules live in test_queued_job_options.cpp; this file proves the store
 * is actually consulted on every queue refresh and written back only through
 * the Moonraker database, and that a connect-time fetch exposes Moonraker's
 * job_queue.automatic_transition on JobQueueState.
 *
 * JobQueueState subjects are deliberately never initialized:
 * a local instance registering into
 * helix-xml's process-global scope would dangle after the test.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/scoped_env.h"
#include "async_lifetime_guard.h"
#include "core/update_queue.h"
#include "i_moonraker_api.h"
#include "job_queue_state.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"
#include "queued_job_options.h"

#include <memory>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::ui;

namespace {

class QueueOptionsStoreFixture : public LVGLTestFixture {
  public:
    QueueOptionsStoreFixture() : client_(MoonrakerClientMock::PrinterType::VORON_24, 1000.0) {
        printer_state_.init_subjects(false);
        client_.connect("ws://mock/websocket", []() {}, []() {});
        api_ = std::make_unique<MoonrakerAPI>(client_, printer_state_);
        state_ = std::make_unique<JobQueueState>(api_.get(), &client_);
    }

    ~QueueOptionsStoreFixture() override {
        state_.reset();
        api_.reset();
        client_.disconnect();
        UpdateQueue::instance().drain();
    }

    /// The mock dispatches handlers inline on the calling thread, so each
    /// queued callback can queue one more round (get -> prune -> post); drain
    /// repeatedly the way JobQueueStalenessFixture does.
    void pump(int rounds = 10) {
        UpdateQueue::instance().drain_until_empty(rounds);
    }

    /// Reads the stored option map straight from the (mock) database. The
    /// mock answers synchronously, so a plain capturing lambda is safe here.
    queue::QueuedJobOptionsMap read_store() {
        queue::QueuedJobOptionsMap out;
        bool answered = false;
        api_->database_get_item(
            queue::kOptionsDbNamespace, queue::kOptionsDbKey,
            [&out, &answered](const json& value) {
                out = queue::decode_queued_job_options(value);
                answered = true;
            },
            [&answered](const MoonrakerError&) { answered = true; });
        REQUIRE(answered);
        return out;
    }

    /// Seeds the store by posting the parent object whole — the shape a
    /// database dump or an earlier run leaves behind.
    void seed_store(const queue::QueuedJobOptionsMap& entries) {
        json value = json::object();
        for (const auto& [id, entry] : entries) {
            value[id] = queue::encode_queued_job_entry(entry);
        }
        api_->database_post_item(
            queue::kOptionsDbNamespace, queue::kOptionsDbKey, value, []() {},
            [](const MoonrakerError&) { FAIL("seed post failed"); });
    }

    MoonrakerClientMock client_;
    PrinterState printer_state_;
    std::unique_ptr<MoonrakerAPI> api_;
    std::unique_ptr<JobQueueState> state_;
    /// Stands in for the panel's object_lifetime_ in load_queued_job_options calls
    AsyncLifetimeGuard guard_;
};

} // namespace

TEST_CASE_METHOD(QueueOptionsStoreFixture,
                 "queue refresh prunes stored options against the live queue",
                 "[job_queue][options_store]") {
    using namespace helix::queue;

    // Seed the database: 0001 is still in the mock's default queue, dead-job
    // is not. Assert the setup reached the store before refreshing.
    QueuedJobOptionsMap seed;
    seed["0001"] = QueuedJobOptions{"benchy_v2.gcode", {{"skip_beam", true}}};
    seed["dead-job"] = QueuedJobOptions{"gone.gcode", {{"soak", false}}};
    seed_store(seed);
    REQUIRE(read_store().size() == 2);

    state_->fetch();
    pump();

    const auto after = read_store();
    REQUIRE(after.size() == 1);
    CHECK(after.count("0001") == 1);
    CHECK(after.at("0001").filename == "benchy_v2.gcode");
    CHECK(after.at("0001").options.at("skip_beam") == true);
    CHECK(after.count("dead-job") == 0);
}

TEST_CASE_METHOD(QueueOptionsStoreFixture,
                 "the prune decides against a queue read taken after the store read",
                 "[job_queue][options_store]") {
    using namespace helix::queue;

    // 0004 has no entry in the mock's queue yet, so the triggering fetch's
    // snapshot cannot name it; dead-job is in neither read.
    QueuedJobOptionsMap seed;
    seed["0004"] = QueuedJobOptions{"wedge.gcode", {{"soak", true}}};
    seed["dead-job"] = QueuedJobOptions{"gone.gcode", {{"soak", false}}};
    seed_store(seed);

    // The fetch answers before the add lands: its snapshot is 0001-0003.
    state_->fetch();

    // The add lands between the triggering fetch and the prune's own queue
    // read; the mock allocates 0004 for the first job added.
    bool added = false;
    api_->queue().add_job(
        "wedge.gcode", [&added](const JobQueueStatus&) { added = true; },
        [](const MoonrakerError& err) { FAIL(err.message); });
    REQUIRE(added);

    pump();

    const auto after = read_store();
    CHECK(after.count("0004") == 1);
    CHECK(after.count("dead-job") == 0);
}

TEST_CASE_METHOD(QueueOptionsStoreFixture, "a refresh after the first keeps freshly saved options",
                 "[job_queue][options_store]") {
    using namespace helix::queue;

    // The first fetch of the connection takes the prune (latches it).
    state_->fetch();
    pump();

    // A job queued and saved after that fetch: the mock's queue is still
    // 0001-0003, so "0004" is new from the queue's point of view.
    save_queued_job_options(api_.get(), "0004", QueuedJobOptions{"wedge.gcode", {{"soak", true}}});
    pump();
    REQUIRE(read_store().count("0004") == 1);

    // The next refresh's queue snapshot cannot name 0004; the saved options
    // must survive it.
    state_->fetch();
    pump();

    CHECK(read_store().count("0004") == 1);
}

TEST_CASE_METHOD(QueueOptionsStoreFixture,
                 "the first refresh after a reconnect prunes stale options again",
                 "[job_queue][options_store]") {
    using namespace helix::queue;

    const QueuedJobOptionsMap seed = {
        {"dead-job", QueuedJobOptions{"gone.gcode", {{"soak", false}}}}};

    seed_store(seed);
    state_->fetch();
    pump();
    REQUIRE(read_store().empty());

    // A reconnect re-arms the prune: a stale entry written while the socket
    // was down must still be collected on the next connect's first fetch.
    seed_store(seed);
    state_->invalidate();
    state_->fetch();
    pump();

    CHECK(read_store().empty());
}

TEST_CASE_METHOD(QueueOptionsStoreFixture,
                 "automatic_transition reads Moonraker's job_queue config at fetch",
                 "[job_queue][options_store]") {
    CHECK_FALSE(state_->automatic_transition());
    state_->fetch();
    pump();
    CHECK_FALSE(state_->automatic_transition());

    helix::ScopedEnv env("HELIX_MOCK_JOB_QUEUE_AUTOMATIC_TRANSITION", "1");
    state_->invalidate(); // the config is read once per connection
    state_->fetch();
    pump();
    CHECK(state_->automatic_transition());
}

TEST_CASE_METHOD(QueueOptionsStoreFixture, "save_queued_job_options writes its own job's key",
                 "[job_queue][options_store]") {
    using namespace helix::queue;

    // Seed one unrelated job's entry; the save below must keep it.
    QueuedJobOptionsMap seed;
    seed["0001"] = QueuedJobOptions{"benchy_v2.gcode", {{"skip_beam", true}}};
    seed_store(seed);
    REQUIRE(read_store().size() == 1);

    save_queued_job_options(api_.get(), "0042", QueuedJobOptions{"wedge.gcode", {{"soak", false}}});
    pump();

    const auto after = read_store();
    REQUIRE(after.size() == 2);
    CHECK(after.count("0001") == 1);
    CHECK(after.at("0001").options.at("skip_beam") == true);
    REQUIRE(after.count("0042") == 1);
    CHECK(after.at("0042").filename == "wedge.gcode");
    CHECK(after.at("0042").options.at("soak") == false);

    // The dotted child key is readable on its own.
    QueuedJobOptions direct;
    api_->database_get_item(
        kOptionsDbNamespace, queued_job_option_key("0042"),
        [&direct](const json& value) { direct = decode_queued_job_entry(value); },
        [](const MoonrakerError&) {});
    CHECK(direct.filename == "wedge.gcode");
}

TEST_CASE_METHOD(QueueOptionsStoreFixture, "add_job reports the resulting queue",
                 "[job_queue][options_store]") {
    bool answered = false;
    api_->queue().add_job(
        "wedge.gcode",
        [&answered](const JobQueueStatus& status) {
            answered = true;
            CHECK(status.queue_state == "ready");
            // The new job must be identifiable as the id absent before the
            // call: the mock seeds 0001-0003, so the fresh id is something
            // else and carries the queued filename.
            REQUIRE(status.queued_jobs.size() == 4);
            const JobQueueEntry* added = nullptr;
            for (const auto& job : status.queued_jobs) {
                if (job.filename == "wedge.gcode") {
                    added = &job;
                }
            }
            REQUIRE(added != nullptr);
            CHECK(added->job_id != "0001");
            CHECK(added->job_id != "0002");
            CHECK(added->job_id != "0003");
            CHECK_FALSE(added->job_id.empty());
        },
        [](const MoonrakerError& err) { FAIL(err.message); });
    CHECK(answered);
}

TEST_CASE_METHOD(QueueOptionsStoreFixture,
                 "load_queued_job_options answers the stored entry, or empty defaults",
                 "[job_queue][options_store]") {
    using namespace helix::queue;

    auto load = [this](const char* id) {
        bool answered = false;
        QueuedJobOptions loaded{"sentinel", {{"sentinel", true}}};
        load_queued_job_options(guard_, api_.get(), id, [&](QueuedJobOptions entry) {
            answered = true;
            loaded = std::move(entry);
        });
        pump();
        REQUIRE(answered);
        return loaded;
    };

    // Nothing stored at all: the mock answers a JSON-RPC 404, as the real server does.
    CHECK(load("0042").filename.empty());

    seed_store({{"0001", {"benchy_v2.gcode", {{"skip_beam", true}, {"soak", false}}}},
                {"0099", {"other.gcode", {{"unrelated", true}}}}});
    const auto missing = load("0042");
    CHECK(missing.filename.empty());
    CHECK(missing.options.empty());

    const auto stored = load("0001");
    CHECK(stored.filename == "benchy_v2.gcode");
    REQUIRE(stored.options.size() == 2);
    CHECK(stored.options.at("skip_beam") == true);
    CHECK(stored.options.at("soak") == false);
}

TEST_CASE_METHOD(QueueOptionsStoreFixture,
                 "delete_queued_job_options removes only that job's entry",
                 "[job_queue][options_store]") {
    using namespace helix::queue;

    QueuedJobOptionsMap seed;
    seed["0001"] = QueuedJobOptions{"benchy_v2.gcode", {{"skip_beam", true}}};
    seed["0042"] = QueuedJobOptions{"wedge.gcode", {{"soak", false}}};
    seed_store(seed);
    REQUIRE(read_store().size() == 2);

    delete_queued_job_options(api_.get(), "0042");
    pump();

    auto after = read_store();
    REQUIRE(after.size() == 1);
    CHECK(after.count("0001") == 1);
    CHECK(after.count("0042") == 0);

    // Deleting an id that is not stored must not disturb what is: the 404 is
    // normalized to success before it reaches here.
    delete_queued_job_options(api_.get(), "9999");
    pump();

    after = read_store();
    REQUIRE(after.size() == 1);
    CHECK(after.count("0001") == 1);
}
