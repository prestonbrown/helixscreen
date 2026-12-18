// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/minisign_test_key.h"
#include "system/recovery_plan.h"
#include "system/request_note.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::recovery;

namespace {

BootFacts facts(bool request, bool verifies, SlotState state, bool wifi) {
    BootFacts f;
    f.request_present = request;
    f.image_verifies = verifies;
    f.state = state;
    f.wifi_saved = wifi;
    return f;
}

InstallRecord record(const std::string& version) {
    InstallRecord r;
    r.version = version;
    r.tag = "v" + version;
    r.image.file_name = "helixscreen-esp32-ktouch-main-v" + version + ".bin";
    r.image.sha256 = std::string(64, 'c');
    r.image.size = 7340032;
    return r;
}

ReinstallChoice choose(std::optional<InstallRecord> good, std::string failed,
                       std::vector<ChannelHead> heads, int retries, int good_failures = 0,
                       std::string floor = "", int good_tries = 0) {
    ReinstallFacts f;
    f.good = std::move(good);
    f.good_failures = good_failures;
    f.good_tries = good_tries;
    f.failed_version = std::move(failed);
    f.floor_version = std::move(floor);
    f.heads = std::move(heads);
    f.same_version_retries = retries;
    return choose_reinstall(f);
}

} // namespace

TEST_CASE("Recovery plan: an install the main app asked for comes first", "[recovery_plan]") {
    for (SlotState s : {SlotState::NoEntry, SlotState::Valid, SlotState::Aborted}) {
        const Plan p = plan(facts(true, true, s, true));
        CHECK(p.action == Action::InstallRequested);
        CHECK_FALSE(p.provision_first);
    }
    // No network saved and no app to go back to: set one up before downloading.
    CHECK(plan(facts(true, false, SlotState::NoEntry, false)).provision_first);
}

TEST_CASE("Recovery plan: a missing or failed app is reinstalled", "[recovery_plan]") {
    CHECK(plan(facts(false, false, SlotState::NoEntry, true)).action == Action::Reinstall);
    CHECK(plan(facts(false, false, SlotState::Valid, true)).action == Action::Reinstall);
    CHECK(plan(facts(false, true, SlotState::Aborted, true)).action == Action::Reinstall);
    CHECK(plan(facts(false, true, SlotState::Invalid, true)).action == Action::Reinstall);
    CHECK(plan(facts(false, true, SlotState::Invalid, false)).provision_first);
    CHECK_FALSE(plan(facts(false, true, SlotState::Aborted, true)).provision_first);
}

TEST_CASE("Recovery plan: a working app is booted, and sets up its own WiFi", "[recovery_plan]") {
    // A first boot after a fresh install: the app's setup asks for WiFi and the printer together.
    const Plan first = plan(facts(false, true, SlotState::NoEntry, false));
    CHECK(first.action == Action::BootMain);
    CHECK_FALSE(first.provision_first);

    // Started by hand with the app already selected: no setup, just go back to it.
    for (SlotState s :
         {SlotState::New, SlotState::PendingVerify, SlotState::Valid, SlotState::Undefined}) {
        const Plan p = plan(facts(false, true, s, false));
        CHECK(p.action == Action::BootMain);
        CHECK_FALSE(p.provision_first);
    }
}

TEST_CASE("Recovery plan: an install record survives encoding and refuses damage",
          "[recovery_plan]") {
    const InstallRecord r = record("1.2.0");
    const std::string text = encode_record(r);
    const auto back = decode_record(text);
    REQUIRE(back);
    CHECK(back->version == "1.2.0");
    CHECK(back->tag == "v1.2.0");
    CHECK(back->image.file_name == r.image.file_name);
    CHECK(back->image.sha256 == r.image.sha256);
    CHECK(back->image.size == 7340032);

    CHECK_FALSE(decode_record(""));
    CHECK_FALSE(decode_record(text.substr(0, text.size() - 1) + "x"));
    CHECK_FALSE(decode_record(text + "\nextra"));
    CHECK_FALSE(decode_record("helix-install-0" + text.substr(15)));

    InstallRecord no_size = r;
    no_size.image.size = 0;
    CHECK(encode_record(no_size).empty());
    InstallRecord newline = r;
    newline.tag = "v1\n2";
    CHECK(encode_record(newline).empty());
}

TEST_CASE("Recovery plan: a reinstall prefers the last good release", "[recovery_plan]") {
    const std::vector<ChannelHead> heads = {{"beta", "1.3.0"}, {"stable", "1.2.0"}};

    const ReinstallChoice good = choose(record("1.2.0"), "1.3.0", heads, 0);
    CHECK(good.source == ReinstallSource::GoodRecord);

    // The good record is the version that failed: take the first channel serving a newer one.
    const ReinstallChoice other =
        choose(record("1.3.0"), "1.3.0", {{"beta", "1.3.1"}, {"stable", "1.2.0"}}, 0);
    CHECK(other.source == ReinstallSource::Channel);
    CHECK(other.channel == "beta");

    // No record, and a channel serving nothing usable is skipped.
    const ReinstallChoice skip =
        choose(std::nullopt, "1.3.0", {{"beta", std::nullopt}, {"stable", "1.3.1"}}, 0);
    CHECK(skip.source == ReinstallSource::Channel);
    CHECK(skip.channel == "stable");
}

TEST_CASE("Recovery plan: a channel release below the last good or failed version is refused",
          "[recovery_plan]") {
    // stable's 1.2.0 is older than the good 1.3.0 that failed: only 1.3.0 again, once.
    const std::vector<ChannelHead> heads = {{"beta", "1.3.0"}, {"stable", "1.2.0"}};
    const ReinstallChoice retry = choose(record("1.3.0"), "1.3.0", heads, 0);
    CHECK(retry.source == ReinstallSource::Channel);
    CHECK(retry.channel == "beta");
    CHECK(choose(record("1.3.0"), "1.3.0", heads, 1).source == ReinstallSource::GiveUp);

    // No record: the failed version is the floor.
    CHECK(choose(std::nullopt, "1.3.0", {{"stable", "1.2.0"}}, 0).source ==
          ReinstallSource::GiveUp);

    // ota_0 does not verify, so nothing failed: the good record's version is the floor.
    const ReinstallChoice newer =
        choose(record("1.3.0"), "", {{"stable", "1.2.9"}, {"beta", "1.3.0"}}, 0);
    CHECK(newer.source == ReinstallSource::GoodRecord);
    CHECK(choose(std::nullopt, "", {{"stable", "1.2.9"}}, 0).source == ReinstallSource::Channel);

    // A served version that does not parse is below any floor.
    CHECK(choose(std::nullopt, "1.3.0", {{"dev", "nightly"}}, 0).source == ReinstallSource::GiveUp);
}

TEST_CASE("Recovery plan: only the exact image the app asked for is installed", "[recovery_plan]") {
    helix::ota::Release served;
    served.version = "1.3.0";
    served.app = record("1.3.0").image;
    const std::string sha = served.app.sha256;
    const std::uint64_t size = served.app.size;

    CHECK(served_is_requested(served, "1.3.0", sha, size));
    CHECK_FALSE(served_is_requested(served, "1.3.1", sha, size));
    CHECK_FALSE(served_is_requested(served, "1.3.0", std::string(64, 'd'), size));
    CHECK_FALSE(served_is_requested(served, "1.3.0", sha, size + 1));
    CHECK_FALSE(served_is_requested(served, "", sha, size));
}

TEST_CASE("Recovery plan: the failed version is retried once, then recovery gives up",
          "[recovery_plan]") {
    const std::vector<ChannelHead> only_failed = {{"beta", "1.3.0"}, {"stable", std::nullopt}};

    const ReinstallChoice retry = choose(std::nullopt, "1.3.0", only_failed, 0);
    CHECK(retry.source == ReinstallSource::Channel);
    CHECK(retry.channel == "beta");

    CHECK(choose(std::nullopt, "1.3.0", only_failed, 1).source == ReinstallSource::GiveUp);
    CHECK(choose(std::nullopt, "1.3.0", {}, 0).source == ReinstallSource::GiveUp);

    // An empty ota_0 has no failed version: any served release will do.
    const ReinstallChoice empty = choose(std::nullopt, "", only_failed, 0);
    CHECK(empty.source == ReinstallSource::Channel);
    CHECK(empty.channel == "beta");
}

TEST_CASE("Recovery plan: the saved channel is asked first, every channel once",
          "[recovery_plan]") {
    CHECK(reinstall_channels("beta") == std::vector<std::string>{"beta", "stable"});
    CHECK(reinstall_channels("dev") == std::vector<std::string>{"dev", "stable", "beta"});
    CHECK(reinstall_channels("") == std::vector<std::string>{"stable", "beta"});
}

TEST_CASE("Recovery plan: an app's git-describe version is the manifest's release",
          "[recovery_plan]") {
    CHECK(same_version("v1.2.0-beta.2", "1.2.0-beta.2"));
    CHECK(same_version("1.2.0", "v1.2.0"));
    CHECK_FALSE(same_version("v1.2.0-beta.2-64-ga2416a6b7a", "1.2.0-beta.2"));
    CHECK_FALSE(same_version("v1.2.0-beta.2", "1.2.0-beta.3"));
    CHECK(same_version("nightly", "nightly"));
    CHECK_FALSE(same_version("nightly", "1.2.0"));

    CHECK(release_version("v1.2.0-beta.2") == std::optional<std::string>("1.2.0-beta.2"));
    CHECK(release_version("1.2.0") == std::optional<std::string>("1.2.0"));
    CHECK_FALSE(release_version("v1.1.0-beta.10-64-ga2416a6b7a"));
    CHECK_FALSE(release_version("v1.2.0-3-g0123abc"));
    CHECK_FALSE(release_version("v1.2.0-dirty"));
    CHECK_FALSE(release_version("a2416a6"));
    CHECK_FALSE(release_version(""));

    // The app reports "v1.2.0-beta.2" and fails; the channel serves "1.2.0-beta.2". That is the
    // failed version, retried once, and then recovery gives up rather than reinstalling it forever.
    const std::vector<ChannelHead> heads = {{"beta", "1.2.0-beta.2"}};
    CHECK(choose(std::nullopt, "v1.2.0-beta.2", heads, 0).source == ReinstallSource::Channel);
    CHECK(choose(std::nullopt, "v1.2.0-beta.2", heads, 1).source == ReinstallSource::GiveUp);
    // A good record of the version that failed is not offered again.
    CHECK(choose(record("1.2.0-beta.2"), "v1.2.0-beta.2", heads, 1).source ==
          ReinstallSource::GiveUp);
}

TEST_CASE("Recovery plan: a request that keeps failing is dropped", "[recovery_plan]") {
    BootFacts f = facts(true, true, SlotState::NoEntry, true);
    f.request_attempts = kRequestAttempts - 1;
    CHECK(plan(f).action == Action::InstallRequested);
    CHECK_FALSE(plan(f).drop_request);

    // Nothing was written over the app: boot it again.
    f.request_attempts = kRequestAttempts;
    CHECK(plan(f).action == Action::BootMain);
    CHECK(plan(f).drop_request);

    // An install had begun writing ota_0, which leaves its header erased: put a working release
    // back.
    f.image_verifies = false;
    CHECK(plan(f).action == Action::Reinstall);
    CHECK(plan(f).drop_request);

    // A failed start is no app to go back to either.
    BootFacts aborted = facts(true, true, SlotState::Aborted, true);
    aborted.request_attempts = kRequestAttempts;
    CHECK(plan(aborted).action == Action::Reinstall);
}

TEST_CASE("Recovery plan: an interrupted install is reinstalled, a USB reflash boots",
          "[recovery_plan]") {
    // A cut or refused header-last write leaves ota_0's header erased: it does not verify.
    CHECK(plan(facts(false, false, SlotState::NoEntry, true)).action == Action::Reinstall);
    // The same board flashed over USB afterwards holds a whole image again, and nothing left
    // from the interrupted install keeps recovery from booting it.
    const Plan reflashed = plan(facts(false, true, SlotState::NoEntry, true));
    CHECK(reflashed.action == Action::BootMain);
    CHECK_FALSE(reflashed.drop_request);
}

TEST_CASE("Recovery plan: recovery crashing in a row boots an intact app", "[recovery_plan]") {
    BootFacts f = facts(true, true, SlotState::NoEntry, false);
    f.crashes = kCrashLimit - 1;
    CHECK(plan(f).action == Action::InstallRequested);

    f.crashes = kCrashLimit;
    const Plan escape = plan(f);
    CHECK(escape.action == Action::BootMain);
    CHECK_FALSE(escape.drop_request);
    CHECK_FALSE(escape.provision_first);

    // With nothing intact to boot, recovery carries on.
    f.image_verifies = false;
    CHECK(plan(f).action == Action::InstallRequested);
    BootFacts broken = facts(false, false, SlotState::NoEntry, true);
    broken.crashes = kCrashLimit;
    CHECK(plan(broken).action == Action::Reinstall);
}

TEST_CASE("Recovery plan: no channel release below recovery's own version", "[recovery_plan]") {
    CHECK(choose(std::nullopt, "", {{"stable", "1.1.9"}}, 0, 0, "1.2.0").source ==
          ReinstallSource::GiveUp);
    const ReinstallChoice same = choose(std::nullopt, "", {{"stable", "1.2.0"}}, 0, 0, "1.2.0");
    CHECK(same.source == ReinstallSource::Channel);
    CHECK(same.channel == "stable");
}

TEST_CASE("Recovery plan: a good record that will not install is given up", "[recovery_plan]") {
    const std::vector<ChannelHead> heads = {{"stable", "1.3.1"}};
    CHECK(choose(record("1.2.0"), "1.3.0", heads, 0, kGoodRecordAttempts - 1).source ==
          ReinstallSource::GoodRecord);
    const ReinstallChoice next = choose(record("1.2.0"), "1.3.0", heads, 0, kGoodRecordAttempts);
    CHECK(next.source == ReinstallSource::Channel);
    CHECK(next.channel == "stable");
}

TEST_CASE("Recovery plan: a USB-flashed release is recorded before it is replaced",
          "[recovery_plan]") {
    const auto r = record_for_running("v1.2.0-beta.2", std::string(64, 'e'), 6705248);
    REQUIRE(r);
    CHECK(r->version == "1.2.0-beta.2");
    CHECK(r->tag == "v1.2.0-beta.2");
    CHECK(r->image.file_name == "helixscreen-esp32-ktouch-main-v1.2.0-beta.2.bin");
    CHECK(r->image.sha256 == std::string(64, 'e'));
    CHECK(r->image.size == 6705248);
    CHECK_FALSE(record_for_running("v1.2.0-beta.2-5-g0123abc", std::string(64, 'e'), 1));
    CHECK_FALSE(record_for_running("v1.2.0", "", 1));

    const BootFacts handed_off = facts(true, true, SlotState::NoEntry, true);
    CHECK(good_update(handed_off, "v1.2.0", std::nullopt, std::nullopt) ==
          GoodUpdate::RecordRunning);
    CHECK(good_update(handed_off, "v1.2.0-5-g0123abc", std::nullopt, std::nullopt) ==
          GoodUpdate::Keep);
    // Already recorded.
    CHECK(good_update(handed_off, "v1.2.0", std::nullopt, record("1.2.0")) == GoodUpdate::Keep);
}

TEST_CASE("Recovery plan: only an app that handed off cleanly is promoted to good",
          "[recovery_plan]") {
    const auto installed = record("1.3.0");
    CHECK(good_update(facts(true, true, SlotState::NoEntry, true), "v1.3.0", installed,
                      record("1.2.0")) == GoodUpdate::PromoteInstalled);
    CHECK(good_update(facts(true, true, SlotState::Valid, true), "1.3.0", installed,
                      std::nullopt) == GoodUpdate::PromoteInstalled);
    // A start that failed is never good, nor is an image that does not verify.
    for (SlotState s : {SlotState::Aborted, SlotState::Invalid, SlotState::PendingVerify,
                        SlotState::New, SlotState::Undefined}) {
        CHECK(good_update(facts(true, true, s, true), "v1.3.0", installed, record("1.2.0")) ==
              GoodUpdate::Keep);
    }
    CHECK(good_update(facts(true, false, SlotState::NoEntry, true), "", installed,
                      record("1.2.0")) == GoodUpdate::Keep);
}

namespace {

const helix::test::MinisignTestKey& release_key() {
    static const helix::test::MinisignTestKey key(0x31);
    return key;
}

helix::release_signature::ChannelKeys test_keys() {
    static const std::string pub = release_key().pub();
    return {pub, {}};
}

std::string main_manifest(const std::string& version, const std::string& sha256,
                          std::uint64_t size) {
    return R"({"version":")" + version + R"(","tag":"v)" + version +
           R"(","assets":{"esp32-ktouch":{"url":"https://x/z.zip","sha256":"00","size":1,"main":{"url":"https://x/releases/v)" +
           version + "/helixscreen-esp32-ktouch-main-v" + version + R"(.bin","sha256":")" + sha256 +
           R"(","size":)" + std::to_string(size) + "}}}}";
}

RequestSelection select_pinned(const std::string& served_version, const RequestPin& pin) {
    const std::string sha(64, 'a');
    const std::string manifest = main_manifest(served_version, sha, 6705248);
    const std::string sig = release_key().sign(manifest, "file:manifest.json channel:beta");
    return select_requested(manifest, sig, "beta", test_keys(), "esp32-ktouch", 0xb80000, "main",
                            pin);
}

} // namespace

TEST_CASE("Recovery plan: a request installs its pinned image whatever build is running",
          "[recovery_plan]") {
    // The app that asked may be a build between releases ("v1.2.0-beta.1-12-gabc1234"), whose
    // version ranks above 1.2.0-beta.2. The pin is its decision; nothing ranks it again, so an
    // older pinned release installs too.
    const RequestPin pin{"1.2.0-beta.2", std::string(64, 'a'), 6705248};
    const RequestSelection sel = select_pinned("1.2.0-beta.2", pin);
    CHECK(sel.check == RequestCheck::Install);
    CHECK(sel.selection.release.app.sha256 == pin.sha256);
    CHECK(select_pinned("1.0.0", RequestPin{"1.0.0", std::string(64, 'a'), 6705248}).check ==
          RequestCheck::Install);

    // Anything else the channel serves voids the request.
    CHECK(select_pinned("1.2.0-beta.3", pin).check == RequestCheck::NotServed);
    CHECK(select_pinned("1.2.0-beta.2", RequestPin{"1.2.0-beta.2", std::string(64, 'b'), 6705248})
              .check == RequestCheck::NotServed);

    // A manifest that does not verify is refused, pin or no pin.
    const std::string manifest = main_manifest("1.2.0-beta.2", pin.sha256, pin.size);
    const std::string sig = release_key().sign(manifest, "file:manifest.json channel:stable");
    CHECK(
        select_requested(manifest, sig, "beta", test_keys(), "esp32-ktouch", 0xb80000, "main", pin)
            .check == RequestCheck::Refused);
}

TEST_CASE("Recovery plan: an intact app that asked for an install never waits on the portal",
          "[recovery_plan]") {
    // The saved network does not answer: count the attempt and boot the app back.
    const Plan asked = plan(facts(true, true, SlotState::NoEntry, true));
    CHECK(asked.action == Action::InstallRequested);
    CHECK_FALSE(asked.portal_allowed);
    CHECK_FALSE(plan(facts(true, true, SlotState::NoEntry, false)).provision_first);

    // With no app to go back to, the portal is the only way on.
    CHECK(plan(facts(true, false, SlotState::NoEntry, true)).portal_allowed);
    CHECK(plan(facts(true, false, SlotState::NoEntry, false)).provision_first);
    CHECK(plan(facts(false, true, SlotState::Aborted, true)).portal_allowed);
}

TEST_CASE("Recovery plan: only bad bytes count against a good record", "[recovery_plan]") {
    using helix::ota::ApplyResult;
    for (ApplyResult r :
         {ApplyResult::HashMismatch, ApplyResult::LengthMismatch, ApplyResult::TooLong})
        CHECK(is_content_failure(r, 200));
    // The mirror has no such image: the release was removed or renamed.
    CHECK(is_content_failure(ApplyResult::OpenFailed, 404));
    CHECK(is_content_failure(ApplyResult::OpenFailed, 410));
    // A server error or no answer at all says nothing about the image.
    CHECK_FALSE(is_content_failure(ApplyResult::OpenFailed, 503));
    CHECK_FALSE(is_content_failure(ApplyResult::OpenFailed, 0));
    for (ApplyResult r :
         {ApplyResult::Truncated, ApplyResult::ReadFailed, ApplyResult::BeginFailed,
          ApplyResult::WriteFailed, ApplyResult::FinishFailed, ApplyResult::ActivateFailed,
          ApplyResult::Cancelled, ApplyResult::Activated})
        CHECK_FALSE(is_content_failure(r, 200));
}

TEST_CASE("Recovery plan: a good record that never installs falls through to the channels",
          "[recovery_plan]") {
    // Every attempt dies on transport (a proxy cutting at the same byte): none counts as content,
    // and the record is still given up after kGoodRecordTries.
    const std::vector<ChannelHead> heads = {{"stable", "1.3.1"}};
    CHECK(choose(record("1.2.0"), "", heads, 0, 0, "", kGoodRecordTries - 1).source ==
          ReinstallSource::GoodRecord);
    const ReinstallChoice next = choose(record("1.2.0"), "", heads, 0, 0, "", kGoodRecordTries);
    CHECK(next.source == ReinstallSource::Channel);
    CHECK(next.channel == "stable");
}

TEST_CASE("Recovery plan: the good record is offered until it failed or was tried enough",
          "[recovery_plan]") {
    const auto good = std::optional<InstallRecord>(record("1.1.0"));
    CHECK(offers_good_record(good, 0, 0, "v1.2.0"));
    CHECK(offers_good_record(good, kGoodRecordAttempts - 1, kGoodRecordTries - 1, ""));
    CHECK_FALSE(offers_good_record(good, kGoodRecordAttempts, 0, "v1.2.0"));
    CHECK_FALSE(offers_good_record(good, 0, kGoodRecordTries, "v1.2.0"));
    // The version that failed is not offered back.
    CHECK_FALSE(offers_good_record(good, 0, 0, "v1.1.0"));
    CHECK_FALSE(offers_good_record(std::nullopt, 0, 0, "v1.2.0"));
}

TEST_CASE("Recovery plan: attempts that keep dying with no app to boot stop the installs",
          "[recovery_plan]") {
    for (bool request : {false, true}) {
        BootFacts f = facts(request, false, SlotState::NoEntry, true);
        f.interrupted = kInterruptedLimit - 1;
        CHECK(plan(f).action != Action::PowerTooWeak);
        f.interrupted = kInterruptedLimit;
        const Plan stop = plan(f);
        CHECK(stop.action == Action::PowerTooWeak);
        CHECK_FALSE(stop.provision_first);
        CHECK_FALSE(stop.portal_allowed);
        // The wait ran out: one more attempt.
        f.retry_granted = true;
        CHECK(plan(f).action != Action::PowerTooWeak);
    }
    // A failed start is no app to boot either.
    BootFacts aborted = facts(false, true, SlotState::Aborted, true);
    aborted.interrupted = kInterruptedLimit;
    CHECK(plan(aborted).action == Action::PowerTooWeak);

    // An intact app boots whatever the supply did; a request on it drops after its attempts.
    BootFacts intact = facts(false, true, SlotState::NoEntry, true);
    intact.interrupted = kInterruptedLimit;
    CHECK(plan(intact).action == Action::BootMain);
    intact.request_present = true;
    intact.request_attempts = kRequestAttempts;
    CHECK(plan(intact).action == Action::BootMain);
    CHECK(plan(intact).drop_request);
}

TEST_CASE("Recovery plan: an attempt cut short counts whatever the reset reason",
          "[recovery_plan]") {
    // A supply that cuts out entirely reads as a power-on: the marker still counts it.
    CHECK(next_interrupted(0, true, false) == 1);
    CHECK(next_interrupted(2, true, false) == 3);
    CHECK(next_interrupted(2, false, true) == 3);
    CHECK(next_interrupted(2, true, true) == 3);
    // A plain restart or power cycle between attempts neither counts nor clears.
    CHECK(next_interrupted(kInterruptedLimit, false, false) == kInterruptedLimit);
}

TEST_CASE("Recovery plan: the wait before another attempt grows to a day", "[recovery_plan]") {
    CHECK(power_retry_delay_s(kInterruptedLimit) == 60 * 60);
    CHECK(power_retry_delay_s(kInterruptedLimit + 1) == 4 * 60 * 60);
    CHECK(power_retry_delay_s(kInterruptedLimit + 2) == 24 * 60 * 60);
    CHECK(power_retry_delay_s(kInterruptedLimit + 9) == 24 * 60 * 60);
}

namespace {

// A whole app whose start never confirmed: the bootloader marked it aborted at a reset.
BootFacts aborted_start(ResetCause reset, int unconfirmed) {
    BootFacts f = facts(false, true, SlotState::Aborted, true);
    f.doing = Doing::StartingApp;
    f.reset = reset;
    f.unconfirmed = unconfirmed;
    return f;
}

} // namespace

TEST_CASE("Recovery plan: a start cut by the power is tried again, a crash is not",
          "[recovery_plan]") {
    for (ResetCause reset : {ResetCause::PowerOn, ResetCause::Brownout}) {
        const Plan p = plan(aborted_start(reset, 0));
        CHECK(p.action == Action::BootMain);
        CHECK(p.retry_start);
        CHECK(p.unconfirmed == 1);
    }
    // The app's own panic or watchdog: it failed, and the failed path reinstalls.
    const Plan crash = plan(aborted_start(ResetCause::Other, 0));
    CHECK(crash.action == Action::Reinstall);
    CHECK_FALSE(crash.retry_start);
    CHECK(crash.unconfirmed == 0);

    // An image that does not verify has nothing to start.
    BootFacts broken = aborted_start(ResetCause::PowerOn, 0);
    broken.image_verifies = false;
    CHECK(plan(broken).action == Action::Reinstall);
}

TEST_CASE("Recovery plan: recovery's own cut attempt is never taken for a cut start",
          "[recovery_plan]") {
    // The app crashed, recovery began a reinstall, and the supply cut it before anything was
    // erased: ota_0 still verifies and is still aborted, but no start was cut.
    for (ResetCause reset : {ResetCause::PowerOn, ResetCause::Brownout}) {
        BootFacts f = aborted_start(reset, 0);
        f.doing = Doing::Nothing;
        f.interrupted = 1;
        const Plan p = plan(f);
        CHECK(p.action == Action::Reinstall);
        CHECK_FALSE(p.retry_start);
        // Attempts that keep dying stop on their own count.
        f.interrupted = kInterruptedLimit;
        const Plan stop = plan(f);
        CHECK(stop.action == Action::PowerTooWeak);
        CHECK_FALSE(stop.retry_start);
    }
}

TEST_CASE("Recovery plan: a start cut by the power is tried twice, then it failed",
          "[recovery_plan]") {
    const Plan second = plan(aborted_start(ResetCause::PowerOn, kUnconfirmedRetries - 1));
    CHECK(second.action == Action::BootMain);
    CHECK(second.unconfirmed == kUnconfirmedRetries);

    const Plan third = plan(aborted_start(ResetCause::PowerOn, kUnconfirmedRetries));
    CHECK(third.action == Action::Reinstall);
    CHECK_FALSE(third.retry_start);
}

TEST_CASE("Recovery plan: a start that keeps browning out waits, then starts again",
          "[recovery_plan]") {
    const Plan wait = plan(aborted_start(ResetCause::Brownout, kUnconfirmedRetries));
    CHECK(wait.action == Action::PowerTooWeak);
    CHECK(wait.retry_start);
    CHECK_FALSE(wait.portal_allowed);
    CHECK(wait.power_wait_s == 60 * 60);

    // The wait ran out (the restart after it is a software reset): start the app once more.
    BootFacts granted = aborted_start(ResetCause::Other, kUnconfirmedRetries + 1);
    granted.doing = Doing::WaitingToStart;
    granted.retry_granted = true;
    const Plan again = plan(granted);
    CHECK(again.action == Action::BootMain);
    CHECK(again.retry_start);
    CHECK(again.unconfirmed == kUnconfirmedRetries + 2);

    // Each later brownout waits longer.
    CHECK(plan(aborted_start(ResetCause::Brownout, kUnconfirmedRetries + 1)).power_wait_s ==
          4 * 60 * 60);
    CHECK(plan(aborted_start(ResetCause::Brownout, kUnconfirmedRetries + 5)).power_wait_s ==
          24 * 60 * 60);

    // Installs that keep dying wait by their own count.
    BootFacts installs = facts(false, false, SlotState::NoEntry, true);
    installs.interrupted = kInterruptedLimit + 1;
    CHECK(plan(installs).power_wait_s == 4 * 60 * 60);
}

TEST_CASE("Recovery plan: an update whose own start browns out goes back to the last good release",
          "[recovery_plan]") {
    BootFacts f = aborted_start(ResetCause::Brownout, kUnconfirmedRetries);
    f.other_good_release = true;
    const Plan back = plan(f);
    CHECK(back.action == Action::Reinstall);
    CHECK(back.rollback);
    CHECK_FALSE(back.retry_start);
    f.wifi_saved = false;
    CHECK(plan(f).provision_first);
    f.wifi_saved = true;

    // Within the retries the update is still started again first.
    f.unconfirmed = 0;
    CHECK(plan(f).action == Action::BootMain);

    // The last good release browning out too has nothing better to go back to: it waits.
    f.unconfirmed = kUnconfirmedRetries;
    f.other_good_release = false;
    CHECK(plan(f).action == Action::PowerTooWeak);
}

TEST_CASE("Recovery plan: a rollback that cannot finish waits, then starts the update again",
          "[recovery_plan]") {
    BootFacts f = aborted_start(ResetCause::Brownout, kUnconfirmedRetries);
    f.other_good_release = true;
    REQUIRE(plan(f).rollback);

    // The rollback stopped short (no WiFi, the mirror down) with the update still whole: no
    // reinstall every minute, but the weak-supply wait, then one more start.
    f.doing = Doing::RollingBack;
    for (ResetCause reset : {ResetCause::Other, ResetCause::Brownout}) {
        f.reset = reset;
        const Plan wait = plan(f);
        CHECK(wait.action == Action::PowerTooWeak);
        CHECK(wait.retry_start);
        CHECK_FALSE(wait.rollback);
    }
    // Recovery itself gave the download up (no network, no mirror): it says so, and waits
    // minutes, not the supply's hours.
    f.reset = ResetCause::Other;
    const Plan unreachable = plan(f);
    CHECK(unreachable.wait_reason == WaitReason::Download);
    CHECK(unreachable.power_wait_s == kRollbackRetryWaitS);
    // A brownout during the rollback is the supply.
    f.reset = ResetCause::Brownout;
    const Plan sag = plan(f);
    CHECK(sag.wait_reason == WaitReason::Power);
    CHECK(sag.power_wait_s == 60 * 60);
    // A stronger supply plugged in meanwhile: start the update.
    f.reset = ResetCause::PowerOn;
    const Plan start = plan(f);
    CHECK(start.action == Action::BootMain);
    CHECK(start.retry_start);

    // A rollback that erased the update has nothing to start: install as usual.
    f.image_verifies = false;
    f.reset = ResetCause::Other;
    CHECK(plan(f).action == Action::Reinstall);
}

TEST_CASE("Recovery plan: a power cycle during the weak-supply wait starts the app once more",
          "[recovery_plan]") {
    // The notice asks for a stronger supply; plugging one in is a power-on mid-wait.
    BootFacts f = aborted_start(ResetCause::PowerOn, kUnconfirmedRetries + 1);
    f.doing = Doing::WaitingToStart;
    const Plan p = plan(f);
    CHECK(p.action == Action::BootMain);
    CHECK(p.retry_start);
    CHECK(p.unconfirmed == kUnconfirmedRetries + 2);

    // Past the retries, a power-on with no wait running is a start that failed.
    f.doing = Doing::StartingApp;
    CHECK(plan(f).action == Action::Reinstall);

    // A supply that browns out even while recovery idles dim waits again; it is no remedy.
    f.doing = Doing::WaitingToStart;
    f.reset = ResetCause::Brownout;
    const Plan again = plan(f);
    CHECK(again.action == Action::PowerTooWeak);
    CHECK(again.retry_start);
}

TEST_CASE("Recovery plan: a cut start is not retried when NVS will not store the count",
          "[recovery_plan]") {
    // The count would never grow: every retry would look like the first.
    BootFacts f = aborted_start(ResetCause::PowerOn, 0);
    f.store_failed = true;
    const Plan cut = plan(f);
    CHECK(cut.action == Action::Reinstall);
    CHECK_FALSE(cut.retry_start);
    // A grant that cannot be cleared would grant every start.
    f.reset = ResetCause::Other;
    f.doing = Doing::WaitingToStart;
    f.retry_granted = true;
    CHECK(plan(f).action != Action::BootMain);
}

TEST_CASE("Recovery plan: with NVS failing nothing waits: an intact app starts, else an install",
          "[recovery_plan]") {
    // A wait ends in a grant NVS cannot store, so it would come round forever.
    BootFacts f = aborted_start(ResetCause::Brownout, kUnconfirmedRetries);
    f.store_failed = true;
    CHECK(plan(f).action == Action::Reinstall);
    f.doing = Doing::RollingBack;
    f.reset = ResetCause::Other;
    CHECK(plan(f).action == Action::Reinstall);

    BootFacts installs = facts(false, false, SlotState::NoEntry, true);
    installs.interrupted = kInterruptedLimit;
    installs.store_failed = true;
    CHECK(plan(installs).action == Action::Reinstall);

    BootFacts intact = facts(false, true, SlotState::Valid, true);
    intact.interrupted = kInterruptedLimit;
    intact.store_failed = true;
    CHECK(plan(intact).action == Action::BootMain);

    // A request whose attempts cannot be counted would be tried every minute: the intact app
    // that asked starts instead.
    intact.request_present = true;
    intact.request_attempts = 0;
    const Plan asked = plan(intact);
    CHECK(asked.action == Action::BootMain);
    CHECK(asked.drop_request);
}

TEST_CASE("Recovery plan: a start that confirmed clears the retries", "[recovery_plan]") {
    for (SlotState s : {SlotState::Valid, SlotState::NoEntry}) {
        BootFacts f = facts(false, true, s, true);
        f.reset = ResetCause::PowerOn;
        f.unconfirmed = kUnconfirmedRetries;
        const Plan p = plan(f);
        CHECK(p.unconfirmed == 0);
        CHECK_FALSE(p.retry_start);
    }
}

TEST_CASE("Recovery plan: an update recovery gave back is reported once, with its reason",
          "[recovery_plan]") {
    const std::optional<std::string> none;
    const std::string note = encode_request_note(UpdateNotice::NoWifi, "1.2.0-beta.2");

    // Recovery could not join WiFi and started the app again with the request still stored.
    UnservedRequest r = unserved_request(note, std::string("1.2.0-beta.2"), "1.1.9");
    CHECK(r.notice == UpdateNotice::NoWifi);
    CHECK(r.version == "1.2.0-beta.2");
    // A request it dropped is gone; the note alone still names it.
    r = unserved_request(note, none, "1.1.9");
    CHECK(r.notice == UpdateNotice::NoWifi);
    CHECK(r.version == "1.2.0-beta.2");
    r = unserved_request(encode_request_note(UpdateNotice::Stopped, "1.2.0"), none, "1.1.9");
    CHECK(r.notice == UpdateNotice::Stopped);
    CHECK(r.version == "1.2.0");

    r = unserved_request(encode_request_note(UpdateNotice::RolledBack, "1.2.0"), none, "1.1.9");
    CHECK(r.notice == UpdateNotice::RolledBack);
    CHECK(r.version == "1.2.0");

    // A request still there with no note: recovery stopped without saying why.
    r = unserved_request("", std::string("1.2.0"), "1.1.9");
    CHECK(r.notice == UpdateNotice::Stopped);
    CHECK(r.version == "1.2.0");
    r = unserved_request("garbage", std::string("1.2.0"), "1.1.9");
    CHECK(r.notice == UpdateNotice::Stopped);
    CHECK(r.version == "1.2.0");

    // Nothing to report.
    CHECK(unserved_request("", none, "1.1.9").notice == UpdateNotice::None);
    CHECK(unserved_request("garbage", none, "1.1.9").notice == UpdateNotice::None);
    CHECK(unserved_request(encode_request_note(UpdateNotice::NoWifi, ""), none, "1.1.9").notice ==
          UpdateNotice::None);
}

TEST_CASE("Recovery plan: an update that did install is never reported as unserved",
          "[recovery_plan]") {
    // The power cut between the install and recovery clearing the request: the new app starts
    // with its own request still stored.
    CHECK(unserved_request("", std::string("1.2.0"), "v1.2.0").notice == UpdateNotice::None);
    CHECK(unserved_request(encode_request_note(UpdateNotice::NoWifi, "1.2.0-beta.2"), std::nullopt,
                           "v1.2.0-beta.2")
              .notice == UpdateNotice::None);
    // A build between releases is not the release it asked for.
    CHECK(unserved_request("", std::string("1.2.0"), "v1.1.9-4-gabc1234").notice ==
          UpdateNotice::Stopped);
}

TEST_CASE("Recovery plan: a notice names an app's version without its git-describe v",
          "[recovery_plan]") {
    // The notice reads "Update to v{}": the version must not bring its own v.
    CHECK(notice_version("v1.2.0") == "1.2.0");
    CHECK(notice_version("v1.2.0-beta.1-5-gabc1234") == "1.2.0-beta.1-5-gabc1234");
    CHECK(notice_version("v1.2.0-dirty") == "1.2.0-dirty");
    CHECK(notice_version("b864c75") == "b864c75");
}

TEST_CASE("Recovery plan: a rollback's note reaches the release put back, not the update",
          "[recovery_plan]") {
    // Recovery leaves the note before the rollback's download starts.
    const std::string note = encode_request_note(UpdateNotice::RolledBack, "1.2.0");
    // The rollback finished (now or on a later start): the good release reports it.
    const UnservedRequest done = unserved_request(note, std::nullopt, "v1.1.0");
    CHECK(done.notice == UpdateNotice::RolledBack);
    CHECK(done.version == "1.2.0");
    // It never got that far and the update itself started again: nothing to say.
    CHECK(unserved_request(note, std::nullopt, "v1.2.0").notice == UpdateNotice::None);
}

TEST_CASE("Recovery plan: each reason for an unserved update has its own explanation",
          "[recovery_plan]") {
    const UnservedText none = unserved_text(UpdateNotice::None);
    CHECK(none.message == nullptr);
    CHECK(none.detail == nullptr);

    const UnservedText wifi = unserved_text(UpdateNotice::NoWifi);
    const UnservedText stopped = unserved_text(UpdateNotice::Stopped);
    REQUIRE(wifi.message != nullptr);
    REQUIRE(stopped.message != nullptr);
    REQUIRE(wifi.detail != nullptr);
    REQUIRE(stopped.detail != nullptr);
    // One headline naming the version; the reason is the detail.
    CHECK(std::string(wifi.message) == stopped.message);
    CHECK(std::string(wifi.message).find("{}") != std::string::npos);
    // The WiFi reason names the network; the generic one does not blame it.
    CHECK(std::string(wifi.detail).find("WiFi") != std::string::npos);
    CHECK(std::string(stopped.detail).find("WiFi") == std::string::npos);

    // A rollback says the update was taken back, and that the supply is why.
    const UnservedText rolled = unserved_text(UpdateNotice::RolledBack);
    REQUIRE(rolled.message != nullptr);
    REQUIRE(rolled.detail != nullptr);
    CHECK(std::string(rolled.message) != wifi.message);
    CHECK(std::string(rolled.message).find("{}") != std::string::npos);
    CHECK(std::string(rolled.detail).find("power") != std::string::npos);
}
