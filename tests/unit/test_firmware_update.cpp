// SPDX-License-Identifier: GPL-3.0-or-later

#include "firmware_update.h"
#include "firmware_update_runner.h"
#include "update_manager_status.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::fwupdate;
using helix::board::Board;
using json = nlohmann::json;

namespace {

HostFacts host(Board board, const char* mod = "none", const char* type = "") {
    HostFacts h;
    h.board = board;
    h.host_mod = mod;
    h.printer_type = type;
    return h;
}

std::string id_of(const HostFacts& h) {
    const Provider* p = provider_for(h);
    return p != nullptr ? provider_id(*p) : "";
}

const Provider& u1_stock() {
    return *provider_for(host(Board::SnapmakerU1));
}

std::filesystem::path fresh_dir(const char* tag) {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("helix_fwupdate_" + std::to_string(::getpid()) + "_" + tag);
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

void make_file(const std::filesystem::path& path, uint64_t size) {
    std::ofstream(path, std::ios::binary | std::ios::trunc).put('x');
    std::filesystem::resize_file(path, size);
}

constexpr uint64_t kMiB = 1024ull * 1024ull;

ApplyInputs idle_inputs() {
    ApplyInputs in;
    in.lifecycle = PrintState::Idle;
    in.print_stats_state = "standby";
    return in;
}

} // namespace

TEST_CASE("Firmware update: each host gets its firmware's row, only the stock U1 can apply",
          "[fwupdate]") {
    const struct {
        HostFacts host;
        const char* id; // "" where no row serves the host
        bool applies;   // with the unverified-apply flag; never without it
    } rows[] = {
        {host(Board::SnapmakerU1), "snapmaker_u1_stock", true},
        {host(Board::SnapmakerU1, "paxx"), "snapmaker_u1_paxx", false},
        {host(Board::K1, "simple_af"), "creality_k1", false},
        {host(Board::K2), "creality_k2", false},
        {host(Board::Ad5m, "forge_x"), "flashforge_ad5m", false},
        {host(Board::Ad5x, "zmod"), "flashforge_ad5x", false},
        {host(Board::Creator5), "flashforge_creator5", false},
        {host(Board::Creator5Pro), "flashforge_creator5_pro", false},
        {host(Board::Cc1, "cosmos"), "elegoo_cc1", false},
        {host(Board::Cc2, "cosmos"), "elegoo_cc1", false},
        {host(Board::Generic, "none", "QIDI Max 4"), "qidi", false},
        {host(Board::FlsunV400), "", false},
        {host(Board::Generic, "none", "Voron 2.4"), "", false},
    };
    for (const auto& row : rows) {
        INFO(row.id);
        CHECK(id_of(row.host) == row.id);
        const Provider* p = provider_for(row.host);
        if (p == nullptr) {
            continue;
        }
        CHECK_FALSE(apply_enabled(*p, false));
        CHECK(apply_enabled(*p, true) == row.applies);
        if (!row.applies) {
            // FIXED_TMP_OK: read-only input: apply_plan only builds the plan
            CHECK(apply_plan(*p, "/media/usb0/x", "/tmp/log").argv.empty());
        }
    }
    CHECK(provider_readiness(u1_stock()) == Readiness::NeedsDeviceVerification);
    CHECK(provider_readiness(*provider_for(host(Board::Generic, "none", "QIDI Max 4"))) ==
          Readiness::NeedsVendorCooperation);

    // The flag is exactly HELIX_FWUPDATE_UNVERIFIED_APPLY=1.
    ::unsetenv("HELIX_FWUPDATE_UNVERIFIED_APPLY");
    CHECK_FALSE(unverified_apply_allowed());
    ::setenv("HELIX_FWUPDATE_UNVERIFIED_APPLY", "0", 1);
    CHECK_FALSE(unverified_apply_allowed());
    ::setenv("HELIX_FWUPDATE_UNVERIFIED_APPLY", "1", 1);
    CHECK(unverified_apply_allowed());
    ::unsetenv("HELIX_FWUPDATE_UNVERIFIED_APPLY");
}

TEST_CASE("Firmware update: only a fitting image from a stick's root is offered", "[fwupdate]") {
    const struct {
        Board board;
        const char* name;
        uint64_t mib;
        ImageVerdict verdict;
    } rows[] = {
        {Board::SnapmakerU1, "U1_1.2.bin", 200, ImageVerdict::Ok},
        {Board::SnapmakerU1, "U1.BIN", 200, ImageVerdict::Ok},
        {Board::SnapmakerU1, "U1.bin", 49, ImageVerdict::TooSmall},
        {Board::SnapmakerU1, "U1.img", 200, ImageVerdict::WrongType},
        {Board::SnapmakerU1, "bin", 200, ImageVerdict::WrongType},
        {Board::Ad5x, "AD5X-1.1.7.tgz", 1, ImageVerdict::Ok},
        {Board::Ad5x, "Adventurer5M-3.tgz", 1, ImageVerdict::WrongModel},
        {Board::Creator5, "Creator5Pro-2.tgz", 1, ImageVerdict::WrongModel},
        {Board::Cc1, "x.swu", 1, ImageVerdict::WrongType},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const std::string path = std::string("/m/") + row.name;
        CHECK(check_image(*provider_for(host(row.board)), {path, row.name, row.mib * kMiB}) ==
              row.verdict);
    }

    const auto a = fresh_dir("usb_a");
    const auto b = fresh_dir("usb_b");
    make_file(a / "zz_U1.bin", 60 * kMiB);
    std::filesystem::create_directories(a / "sub");
    make_file(a / "sub" / "deep.bin", 60 * kMiB);
    make_file(b / "aa_U1.bin", 60 * kMiB);

    const auto found = find_images(u1_stock(), {a.string(), b.string(), "/nonexistent/usb"});
    REQUIRE(found.size() == 2);
    CHECK(found[0].name == "aa_U1.bin");
    CHECK(found[0].path == (b / "aa_U1.bin").string());
    CHECK(found[0].size == 60 * kMiB);
    CHECK(found[1].name == "zz_U1.bin");

    std::filesystem::remove_all(a);
    std::filesystem::remove_all(b);
}

TEST_CASE("Firmware update: each confirm lists what the update does to the printer", "[fwupdate]") {
    ManagedEntry system;
    system.name = system.kind = "system";
    system.package_count = 3;
    system.update_available = true;
    ManagedEntry klipper;
    klipper.name = "klipper";
    klipper.kind = "git_repo";

    using P = ConfirmPoint;
    const struct {
        const char* name;
        std::vector<ConfirmPoint> points;
        std::vector<ConfirmPoint> want;
        bool destructive;
    } rows[] = {
        {"stock U1 firmware",
         confirm_points(u1_stock()),
         {P::KeepPowerOn, P::StopsKlipper, P::PrinterReboots, P::RemovesHelixScreen},
         true},
        {"system packages",
         confirm_points(system),
         {P::UpgradesOsPackages, P::MayNeedReboot, P::StayOnUntilDone},
         true},
        {"a service", confirm_points(klipper), {P::ServicesRestart, P::StayOnUntilDone}, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(row.points == row.want);
        CHECK(confirm_is_destructive(row.points) == row.destructive);
    }
    CHECK(confirm_points(*provider_for(host(Board::Cc1))).empty());
}

TEST_CASE("Firmware update: the stock U1 plan launches systemUpgrade.sh detached", "[fwupdate]") {
    // FIXED_TMP_OK: read-only input: apply_plan only builds the plan
    const ApplyPlan plan = apply_plan(u1_stock(), "/media/usb0/U1 1.2.bin", "/tmp/run.x");
    CHECK(plan.argv ==
          std::vector<std::string>{
              "/bin/sh", "-c",
              "setsid \"$1\" upgrade all \"$2\" </dev/null >\"$3\" 2>&1 & echo $! >\"$4\"",
              "fwupdate", "/home/lava/bin/systemUpgrade.sh", "/media/usb0/U1 1.2.bin",
              "/tmp/run.x/flasher.log", "/tmp/run.x/flasher.pid"});
    CHECK(plan.lock_path == "/tmp/.system_upgrade.lock");
}

TEST_CASE("Firmware update: stock U1 script lines map to stages", "[fwupdate]") {
    const Provider& u1 = u1_stock();
    struct Case {
        const char* line;
        Stage stage;
        int percent; // -1: none
        int index;
        bool ponr;
    };
    // Lines as systemUpgrade.sh prints them.
    const Case cases[] = {
        {"[UPG] upgrade_all: Upgrade all start: 2026-11-20 10:00:00", Stage::Unpacking, 1, 0,
         false},
        {"[UPG] upgrade_all: Unpack duration: 12s", Stage::None, -1, 0, false},
        {"[UPG] upgrade_all: Shutdown klipper process.", Stage::MainBoard, 9, 0, false},
        {"[UPG] upgrade_all: The MCU0 upgrade was successful.", Stage::Toolhead, 18, 1, false},
        {"[UPG] upgrade_all: The Print head head0 upgrade was successful.", Stage::Toolhead, 37, 2,
         false},
        {"[UPG] upgrade_all: Print head head1 offline, do not upgrade.", Stage::Toolhead, 56, 3,
         false},
        {"[UPG] upgrade_all: The Print head head2 upgrade was successful.", Stage::Toolhead, 75, 4,
         false},
        {"[UPG] upgrade_all: The Print head head3 upgrade was successful.", Stage::MainSystem, 93,
         0, false},
        {"[UPG] upgrade_all: Prepare to upgrade SOC.", Stage::MainSystem, 93, 0, false},
        {"[UPG] upgrade_soc: upgrade soc finish, prepare to reboot.", Stage::Rebooting, 99, 0,
         true},
        {"[UPG] upgrade_all: Main MCU upgrade failed, revert to old version. Upgrade abort.",
         Stage::Failed, -1, 0, false},
        {"[UPG] upgrade_all: Unpack upgrade file failed. Upgrade abort.", Stage::Failed, -1, 0,
         false},
        // Printed when another run holds the lock: the run that printed it exits,
        // which the liveness check reports, so the line itself decides nothing.
        {"The upgrade is in progress.", Stage::None, -1, 0, false},
        {"sh: setsid: not found", Stage::Failed, -1, 0, false},
    };
    for (const Case& c : cases) {
        INFO(c.line);
        const ProgressEvent ev = parse_progress(u1, c.line);
        CHECK(ev.stage == c.stage);
        CHECK(ev.percent.value_or(-1) == c.percent);
        CHECK(ev.index == c.index);
        CHECK(ev.point_of_no_return == c.ponr);
    }
    // A row with no flasher reports nothing for any line.
    CHECK(parse_progress(*provider_for(host(Board::K1)), "ota: data processed: 50%").stage ==
          Stage::None);
}

namespace {
struct FakeRunner {
    std::vector<std::vector<std::string>> calls;
    helix::CommandResult answer{true, false, 0, "", ""};
    helix::ProcessRunner runner() {
        return [this](const std::vector<std::string>& argv, int) {
            calls.push_back(argv);
            return answer;
        };
    }
};

ApplyPlan test_plan(const std::filesystem::path& dir) {
    ApplyPlan plan = apply_plan(u1_stock(), "/media/usb0/U1.bin", dir.string());
    plan.lock_path = (dir / "lock").string();
    plan.unpack_dir = dir.string();
    return plan;
}
} // namespace

TEST_CASE("Firmware update: the flasher starts only when enabled and nothing blocks",
          "[fwupdate]") {
    const auto dir = fresh_dir("start");
    const ApplyPlan plan = test_plan(dir);
    REQUIRE_FALSE(plan.argv.empty());
    FakeRunner fake;
    ApplyInputs printing = idle_inputs();
    printing.print_stats_state = "printing";
    // Free space where the flasher unpacks is read and weighed.
    ApplyInputs no_room = idle_inputs();
    no_room.required_bytes = UINT64_MAX;

    const struct {
        const char* name;
        const Provider* provider;
        ApplyInputs inputs;
        bool enabled;
        bool vendor_lock;
        StartOutcome outcome;
        Blocker blocker;
    } rows[] = {
        {"flag off", &u1_stock(), idle_inputs(), false, false, StartOutcome::ApplyDisabled,
         Blocker::None},
        {"a row with no apply plan", provider_for(host(Board::K1)), idle_inputs(), true, false,
         StartOutcome::ApplyDisabled, Blocker::None},
        {"printing", &u1_stock(), printing, true, false, StartOutcome::Blocked,
         Blocker::JobRunning},
        {"no room", &u1_stock(), no_room, true, false, StartOutcome::Blocked,
         Blocker::NotEnoughSpace},
        {"the vendor's lock file", &u1_stock(), idle_inputs(), true, true, StartOutcome::Blocked,
         Blocker::UpdateRunning},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        if (row.vendor_lock) {
            make_file(plan.lock_path, 0);
        }
        const StartResult r =
            start_vendor_apply(*row.provider, plan, row.inputs, row.enabled, fake.runner());
        CHECK(r.outcome == row.outcome);
        CHECK(r.blocker == row.blocker);
        CHECK(fake.calls.empty());
    }

    std::filesystem::remove(plan.lock_path);
    ApplyInputs clear = idle_inputs();
    clear.required_bytes = 1;
    CHECK(start_vendor_apply(u1_stock(), plan, clear, true, fake.runner()).outcome ==
          StartOutcome::Started);
    REQUIRE(fake.calls.size() == 1);
    CHECK(fake.calls[0] == plan.argv);

    fake.answer = {true, false, 127, "sh: setsid: not found\n", ""};
    const StartResult failed =
        start_vendor_apply(u1_stock(), plan, idle_inputs(), true, fake.runner());
    CHECK(failed.outcome == StartOutcome::LaunchFailed);
    CHECK(failed.error == "sh: setsid: not found");
    std::filesystem::remove_all(dir);
}

TEST_CASE("Firmware update: the log tail returns whole new lines only", "[fwupdate]") {
    const auto dir = fresh_dir("tail");
    const auto path = dir / "fw.log";
    LogTail tail(path.string());
    CHECK(tail.poll().empty()); // not created yet

    std::ofstream(path, std::ios::app) << "one\ntw";
    CHECK(tail.poll() == std::vector<std::string>{"one"});
    CHECK(tail.poll().empty());
    std::ofstream(path, std::ios::app) << "o\r\nthree\n";
    CHECK(tail.poll() == std::vector<std::string>{"two", "three"});

    // Truncated and rewritten: read from the start again.
    std::ofstream(path, std::ios::trunc) << "new\n";
    CHECK(tail.poll() == std::vector<std::string>{"new"});
    std::filesystem::remove_all(dir);
}

TEST_CASE("Update manager: entries and what each has available, HelixScreen's own left out",
          "[fwupdate]") {
    const json result = json::parse(R"({
      "busy": false,
      "version_info": {
        "system": {"package_count": 2, "package_list": ["a", "b"]},
        "klipper": {"configured_type": "git_repo", "is_valid": true, "version": "v0.13.0-100",
                    "remote_version": "v0.13.0-103", "commits_behind_count": 3},
        "mainsail": {"configured_type": "web", "is_valid": true, "version": "v2.12.0",
                     "remote_version": "v2.13.0"},
        "fluidd": {"configured_type": "web", "is_valid": true, "version": "v1.30.0",
                   "remote_version": "v1.30.0"},
        "broken": {"configured_type": "git_repo", "is_valid": false, "version": "?",
                   "remote_version": "v1"},
        "oldgit": {"configured_type": "git_repo", "version": "v1.0", "remote_version": "v1.1"},
        "unknownremote": {"configured_type": "zip", "version": "v1.0", "remote_version": "?"},
        "helixscreen": {"configured_type": "web", "version": "v1.0", "remote_version": "v1.1"}
      }
    })");
    const auto status = parse_update_status(result);
    REQUIRE(status.has_value());
    CHECK_FALSE(status->busy);

    std::map<std::string, ManagedEntry> by_name;
    for (const auto& e : status->entries) {
        by_name[e.name] = e;
    }
    CHECK(by_name.count("helixscreen") == 0);
    REQUIRE(by_name.size() == 7);
    CHECK(by_name["system"].kind == "system");
    CHECK(by_name["system"].package_count == 2);
    CHECK(by_name["system"].update_available);
    CHECK(by_name["klipper"].update_available);
    CHECK(by_name["klipper"].version == "v0.13.0-100");
    CHECK(by_name["klipper"].remote_version == "v0.13.0-103");
    CHECK(by_name["mainsail"].update_available);
    CHECK_FALSE(by_name["fluidd"].update_available);
    CHECK_FALSE(by_name["broken"].valid);
    CHECK_FALSE(by_name["broken"].update_available);
    CHECK(by_name["oldgit"].update_available);
    CHECK_FALSE(by_name["unknownremote"].update_available);

    // A status without "busy" reads as busy; junk is no status at all.
    const auto silent = parse_update_status(json{{"version_info", json::object()}});
    REQUIRE(silent.has_value());
    CHECK(silent->busy);
    CHECK_FALSE(parse_update_status(json::array()).has_value());
    CHECK_FALSE(parse_update_status(json{{"busy", false}}).has_value());
}

TEST_CASE("Update manager: update progress lines, their percentage and failures", "[fwupdate]") {
    const json msg = {{"jsonrpc", "2.0"},
                      {"method", "notify_update_response"},
                      {"params",
                       {{{"application", "klipper"},
                         {"proc_id", 7},
                         {"message", "Receiving objects:  45% (12/27)"},
                         {"complete", false}}}}};
    const auto r = parse_update_response(msg);
    REQUIRE(r.has_value());
    CHECK(r->application == "klipper");
    CHECK(r->message == "Receiving objects:  45% (12/27)");
    CHECK(percent_in_message(r->message) == 45);
    CHECK_FALSE(r->complete);
    CHECK_FALSE(response_reports_failure(*r));

    json no_complete = msg;
    no_complete["params"][0].erase("complete");
    CHECK_FALSE(parse_update_response(no_complete).has_value());
    CHECK_FALSE(parse_update_response(json{{"params", json::array()}}).has_value());

    UpdateResponse failed{"klipper", "Error updating klipper: git pull failed", true};
    CHECK(response_reports_failure(failed));
    CHECK(percent_in_message("Resolving deltas: 100% (5/5), done.") == 100);
    CHECK(percent_in_message("Counting 10%, then 55%") == 55);
    CHECK_FALSE(percent_in_message("Updating Repo...").has_value());
    CHECK_FALSE(percent_in_message("1000%").has_value());
    CHECK_FALSE(percent_in_message("% done").has_value());
}

TEST_CASE("Firmware update: a vanished or silent flasher is unknown, never success or failure",
          "[fwupdate]") {
    using std::chrono::seconds;
    const seconds limit{1800};
    CHECK(check_vendor_run(true, false, seconds{10}, limit) == VendorRunCheck::Running);
    CHECK(check_vendor_run(true, true, seconds{10}, limit) == VendorRunCheck::Running);
    CHECK(check_vendor_run(true, false, seconds{1800}, limit) == VendorRunCheck::Unknown);
    CHECK(check_vendor_run(false, false, seconds{0}, limit) == VendorRunCheck::Unknown);
    CHECK(check_vendor_run(false, true, seconds{0}, limit) == VendorRunCheck::Restarting);
}

TEST_CASE("Firmware update: the pid file says whether the flasher still runs", "[fwupdate]") {
    const auto dir = fresh_dir("pid");
    const auto pid_file = (dir / "flasher.pid").string();
    CHECK_FALSE(pid_file_process_alive(pid_file)); // not written yet

    std::ofstream(pid_file, std::ios::trunc) << ::getpid() << "\n";
    CHECK(pid_file_process_alive(pid_file));

    const pid_t child = ::fork();
    if (child == 0) {
        ::_exit(0);
    }
    REQUIRE(child > 0);
    int status = 0;
    ::waitpid(child, &status, 0);
    std::ofstream(pid_file, std::ios::trunc) << child << "\n";
    CHECK_FALSE(pid_file_process_alive(pid_file));

    std::ofstream(pid_file, std::ios::trunc) << "not a pid\n";
    CHECK_FALSE(pid_file_process_alive(pid_file));
    std::filesystem::remove_all(dir);
}

TEST_CASE("Firmware update: each run gets its own private directory", "[fwupdate]") {
    const auto parent = fresh_dir("runs");
    const auto a = make_private_run_dir(parent.string());
    const auto b = make_private_run_dir(parent.string());
    REQUIRE(a.has_value());
    REQUIRE(b.has_value());
    CHECK(*a != *b);
    struct stat st {};
    REQUIRE(::stat(a->c_str(), &st) == 0);
    CHECK(S_ISDIR(st.st_mode));
    CHECK((st.st_mode & 0777) == 0700);
    CHECK_FALSE(make_private_run_dir((parent / "missing").string()).has_value());
    std::filesystem::remove_all(parent);
}

TEST_CASE("Update manager: after lost contact, only update_manager's own status ends the run",
          "[fwupdate]") {
    UpdateStatus status;
    status.busy = true;
    ManagedEntry klipper;
    klipper.name = "klipper";
    klipper.update_available = true;
    status.entries = {klipper};
    CHECK(managed_outcome_after_lost_contact(status, "klipper") == ManagedOutcome::StillRunning);

    status.busy = false;
    CHECK(managed_outcome_after_lost_contact(status, "klipper") == ManagedOutcome::Unknown);
    status.entries[0].update_available = false;
    CHECK(managed_outcome_after_lost_contact(status, "klipper") == ManagedOutcome::Done);
    CHECK(managed_outcome_after_lost_contact(status, "moonraker") == ManagedOutcome::Unknown);
}

TEST_CASE("Firmware update: a job, an unknown print state, a running update or no room blocks",
          "[fwupdate]") {
    CHECK(first_blocker(idle_inputs()) == Blocker::None);

    for (PrintState s : {PrintState::Preparing, PrintState::Printing, PrintState::Paused}) {
        ApplyInputs in = idle_inputs();
        in.lifecycle = s;
        CHECK(first_blocker(in) == Blocker::JobRunning);
    }
    for (const char* s : {"printing", "paused"}) {
        ApplyInputs in = idle_inputs();
        in.print_stats_state = s;
        CHECK(first_blocker(in) == Blocker::JobRunning);
    }
    for (const char* s : {"", "startup", "PRINTING"}) {
        ApplyInputs in = idle_inputs();
        in.print_stats_state = s;
        CHECK(first_blocker(in) == Blocker::PrintStateUnknown);
    }
    for (const char* s : {"complete", "cancelled", "error"}) {
        ApplyInputs in = idle_inputs();
        in.print_stats_state = s;
        CHECK(first_blocker(in) == Blocker::None);
    }

    ApplyInputs busy = idle_inputs();
    busy.update_running = true;
    CHECK(first_blocker(busy) == Blocker::UpdateRunning);

    ApplyInputs space = idle_inputs();
    space.required_bytes = 100;
    CHECK(first_blocker(space) == Blocker::SpaceUnknown);
    space.free_bytes = 99;
    CHECK(first_blocker(space) == Blocker::NotEnoughSpace);
    space.free_bytes = 100;
    CHECK(first_blocker(space) == Blocker::None);

    // A source that needs no local space never reads free space.
    ApplyInputs none_needed = idle_inputs();
    none_needed.free_bytes = 0;
    CHECK(first_blocker(none_needed) == Blocker::None);
}
