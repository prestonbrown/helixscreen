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

    const ReinstallChoice good = choose_reinstall(record("1.2.0"), "1.3.0", heads, 0);
    CHECK(good.source == ReinstallSource::GoodRecord);

    // The good record is the version that failed: take the first channel serving a newer one.
    const ReinstallChoice other =
        choose_reinstall(record("1.3.0"), "1.3.0", {{"beta", "1.3.1"}, {"stable", "1.2.0"}}, 0);
    CHECK(other.source == ReinstallSource::Channel);
    CHECK(other.channel == "beta");

    // No record, and a channel serving nothing usable is skipped.
    const ReinstallChoice skip =
        choose_reinstall(std::nullopt, "1.3.0", {{"beta", std::nullopt}, {"stable", "1.3.1"}}, 0);
    CHECK(skip.source == ReinstallSource::Channel);
    CHECK(skip.channel == "stable");
}

TEST_CASE("Recovery plan: a channel release below the last good or failed version is refused",
          "[recovery_plan]") {
    // stable's 1.2.0 is older than the good 1.3.0 that failed: only 1.3.0 again, once.
    const std::vector<ChannelHead> heads = {{"beta", "1.3.0"}, {"stable", "1.2.0"}};
    const ReinstallChoice retry = choose_reinstall(record("1.3.0"), "1.3.0", heads, 0);
    CHECK(retry.source == ReinstallSource::Channel);
    CHECK(retry.channel == "beta");
    CHECK(choose_reinstall(record("1.3.0"), "1.3.0", heads, 1).source == ReinstallSource::GiveUp);

    // No record: the failed version is the floor.
    CHECK(choose_reinstall(std::nullopt, "1.3.0", {{"stable", "1.2.0"}}, 0).source ==
          ReinstallSource::GiveUp);

    // ota_0 does not verify, so nothing failed: the good record's version is the floor.
    const ReinstallChoice newer =
        choose_reinstall(record("1.3.0"), "", {{"stable", "1.2.9"}, {"beta", "1.3.0"}}, 0);
    CHECK(newer.source == ReinstallSource::GoodRecord);
    CHECK(choose_reinstall(std::nullopt, "", {{"stable", "1.2.9"}}, 0).source ==
          ReinstallSource::Channel);

    // A served version that does not parse is below any floor.
    CHECK(choose_reinstall(std::nullopt, "1.3.0", {{"dev", "nightly"}}, 0).source ==
          ReinstallSource::GiveUp);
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

    const ReinstallChoice retry = choose_reinstall(std::nullopt, "1.3.0", only_failed, 0);
    CHECK(retry.source == ReinstallSource::Channel);
    CHECK(retry.channel == "beta");

    CHECK(choose_reinstall(std::nullopt, "1.3.0", only_failed, 1).source ==
          ReinstallSource::GiveUp);
    CHECK(choose_reinstall(std::nullopt, "1.3.0", {}, 0).source == ReinstallSource::GiveUp);

    // An empty ota_0 has no failed version: any served release will do.
    const ReinstallChoice empty = choose_reinstall(std::nullopt, "", only_failed, 0);
    CHECK(empty.source == ReinstallSource::Channel);
    CHECK(empty.channel == "beta");
}

TEST_CASE("Recovery plan: the saved channel is asked first, every channel once",
          "[recovery_plan]") {
    CHECK(reinstall_channels("beta") == std::vector<std::string>{"beta", "stable"});
    CHECK(reinstall_channels("dev") == std::vector<std::string>{"dev", "stable", "beta"});
    CHECK(reinstall_channels("") == std::vector<std::string>{"stable", "beta"});
}
