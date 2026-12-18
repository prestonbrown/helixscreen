// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/recovery_plan.h"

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
                       std::string floor = "") {
    ReinstallFacts f;
    f.good = std::move(good);
    f.good_failures = good_failures;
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
    // No network saved: set one up before downloading.
    CHECK(plan(facts(true, true, SlotState::NoEntry, false)).provision_first);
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
    f.request_failures = kRequestAttempts - 1;
    CHECK(plan(f).action == Action::InstallRequested);
    CHECK_FALSE(plan(f).drop_request);

    // Nothing was written over the app: boot it again.
    f.request_failures = kRequestAttempts;
    CHECK(plan(f).action == Action::BootMain);
    CHECK(plan(f).drop_request);

    // An install had begun writing ota_0: put a working release back.
    f.slot_written = true;
    CHECK(plan(f).action == Action::Reinstall);
    CHECK(plan(f).drop_request);

    // A failed start is no app to go back to either.
    BootFacts aborted = facts(true, true, SlotState::Aborted, true);
    aborted.request_failures = kRequestAttempts;
    CHECK(plan(aborted).action == Action::Reinstall);
}

TEST_CASE("Recovery plan: written-over ota_0 is reinstalled, not booted", "[recovery_plan]") {
    BootFacts f = facts(false, true, SlotState::NoEntry, true);
    CHECK(plan(f).action == Action::BootMain);
    f.slot_written = true;
    CHECK(plan(f).action == Action::Reinstall);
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
    f.slot_written = true;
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
    // A start that failed is never good, nor is an image an install has written over.
    for (SlotState s : {SlotState::Aborted, SlotState::Invalid, SlotState::PendingVerify,
                        SlotState::New, SlotState::Undefined}) {
        CHECK(good_update(facts(true, true, s, true), "v1.3.0", installed, record("1.2.0")) ==
              GoodUpdate::Keep);
    }
    BootFacts written = facts(true, true, SlotState::NoEntry, true);
    written.slot_written = true;
    CHECK(good_update(written, "v1.3.0", installed, record("1.2.0")) == GoodUpdate::Keep);
    CHECK(good_update(facts(true, false, SlotState::NoEntry, true), "", installed,
                      record("1.2.0")) == GoodUpdate::Keep);
}
