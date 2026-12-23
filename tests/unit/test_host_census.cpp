// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "src/ui/panel_widgets/host_health_layout.h"
#include "system/host_census.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

namespace fs = std::filesystem;
using helix::diag::CensusProcess;

namespace {

/// A throwaway machine root with a fake /proc and /etc.
struct FakeRoot {
    fs::path root;

    FakeRoot() {
        root =
            fs::temp_directory_path() / ("helix_host_census_" + std::to_string(::getpid()) + "_" +
                                         std::to_string(reinterpret_cast<uintptr_t>(this)));
        fs::remove_all(root);
        fs::create_directories(root / "proc");
        fs::create_directories(root / "etc");
    }
    ~FakeRoot() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    void write(const fs::path& rel, const std::string& body) const {
        fs::create_directories((root / rel).parent_path());
        std::ofstream(root / rel, std::ios::binary) << body;
    }

    /// A process with NUL-separated @p argv and fds pointing at @p fd_targets.
    void process(long pid, const std::string& argv,
                 const std::vector<std::string>& fd_targets = {}) const {
        const fs::path dir = fs::path("proc") / std::to_string(pid);
        write(dir / "cmdline", argv);
        fs::create_directories(root / dir / "fd");
        int fd = 3;
        for (const auto& target : fd_targets) {
            fs::create_symlink(target, root / dir / "fd" / std::to_string(fd++));
        }
    }

    const CensusProcess* find(const std::vector<CensusProcess>& procs, long pid) const {
        auto it = std::find_if(procs.begin(), procs.end(),
                               [pid](const CensusProcess& p) { return p.pid == pid; });
        return it == procs.end() ? nullptr : &*it;
    }
};

const std::string NUL(1, '\0');

} // namespace

TEST_CASE("os_release_pretty_name reads PRETTY_NAME, quoted or not", "[bundle][1692]") {
    CHECK(helix::diag::os_release_pretty_name("NAME=Debian\nPRETTY_NAME=\"Debian GNU/Linux 12 "
                                              "(bookworm)\"\nID=debian\n") ==
          "Debian GNU/Linux 12 (bookworm)");
    CHECK(helix::diag::os_release_pretty_name("PRETTY_NAME='OpenWrt 21.02'\n") == "OpenWrt 21.02");
    CHECK(helix::diag::os_release_pretty_name("PRETTY_NAME=Buildroot") == "Buildroot");
    CHECK(helix::diag::os_release_pretty_name("NAME=Tina\n").empty());
}

TEST_CASE("failed units: names are kept, and a silent failure is no answer", "[bundle][1692]") {
    const auto units = helix::diag::parse_failed_units(
        "lightdm.service loaded failed failed Light Display Manager\n"
        "\n"
        "  makerbase-mac.service   loaded failed failed MAC setup\n");
    CHECK(units == std::vector<std::string>{"lightdm.service", "makerbase-mac.service"});

    CHECK_FALSE(helix::diag::failed_units_from(1, "").has_value());
    CHECK_FALSE(helix::diag::failed_units_from(127 << 8, "").has_value());
    REQUIRE(helix::diag::failed_units_from(0, "").has_value());
    CHECK(helix::diag::failed_units_from(0, "")->empty());
    CHECK(*helix::diag::failed_units_from(0, "a.service loaded failed failed A\n") ==
          std::vector<std::string>{"a.service"});
}

TEST_CASE("census_processes finds competing UIs and display holders only", "[bundle][1692]") {
    FakeRoot box;
    box.process(100, "python3" + NUL + "/home/pi/KlipperScreen/screen.py" + NUL);
    box.process(200, "/usr/bin/weston" + NUL + "--tty=1" + NUL, {"/dev/dri/card0", "/dev/null"});
    box.process(300, "/usr/sbin/sshd" + NUL + "-D" + NUL, {"/dev/null"});
    box.process(400, "/opt/app/fbview" + NUL, {"/dev/fb0", "/dev/fb0"});
    box.process(2, ""); // a kernel thread has no argv

    const auto procs = helix::diag::census_processes((box.root / "proc").string(), 32);

    REQUIRE(procs.size() == 3);
    const auto* ui = box.find(procs, 100);
    REQUIRE(ui != nullptr);
    CHECK(ui->name == "python3");
    CHECK(ui->reasons == std::vector<std::string>{"competing_ui:KlipperScreen"});

    const auto* weston = box.find(procs, 200);
    REQUIRE(weston != nullptr);
    CHECK(weston->name == "weston");
    CHECK(weston->reasons == std::vector<std::string>{"/dev/dri/card0"});

    const auto* fb = box.find(procs, 400);
    REQUIRE(fb != nullptr);
    CHECK(fb->reasons == std::vector<std::string>{"/dev/fb0"});

    CHECK(box.find(procs, 300) == nullptr);
}

TEST_CASE("collect_host_census reads the distro and leaves failed units unknown off-box",
          "[bundle][1692]") {
    FakeRoot box;
    box.write("etc/os-release", "PRETTY_NAME=\"Tina Linux\"\n");

    const auto census = helix::diag::collect_host_census(box.root.string());
    CHECK(census.os_pretty_name == "Tina Linux");
    CHECK_FALSE(census.failed_units.has_value());
}

TEST_CASE("collect_host_census carries the buddy and page-type tables", "[bundle][1692][2248]") {
    FakeRoot box;
    const std::string buddy = "Node 0, zone   Normal 235778 372375 125423  42473   6299    4818\n";

    // No table to read leaves the field empty, which the bundle turns into no key.
    auto census = helix::diag::collect_host_census(box.root.string());
    CHECK(census.buddyinfo.empty());
    CHECK(census.pagetypeinfo.empty());

    box.write("proc/buddyinfo", buddy);
    // /proc/pagetypeinfo is root-only in the kernel: a box where the screen
    // cannot read it has none, and that costs nothing else.
    census = helix::diag::collect_host_census(box.root.string());
    CHECK(census.buddyinfo == buddy);
    CHECK(census.pagetypeinfo.empty());

    const std::string pagetype = "Page block order: 9\nPages per block:  512\n\nNode    0, zone   "
                                 "Normal, type    Unmovable   5844    139      1   4961\n";
    box.write("proc/pagetypeinfo", pagetype);
    census = helix::diag::collect_host_census(box.root.string());
    CHECK(census.buddyinfo == buddy);
    CHECK(census.pagetypeinfo == pagetype);
    CHECK(census.pagetypeinfo_skipped.empty());

    // While a print is active, /proc/pagetypeinfo is skipped so its IRQ-off
    // free-list walk cannot stall Klipper; /proc/buddyinfo is still read.
    census = helix::diag::collect_host_census(box.root.string(), /*printing=*/true);
    CHECK(census.buddyinfo == buddy);
    CHECK(census.pagetypeinfo.empty());
    CHECK(census.pagetypeinfo_skipped == helix::diag::kPagetypeinfoSkippedPrinting);
}

TEST_CASE("read_proc_table cuts a long table on a line end and says so", "[bundle][1692][2248]") {
    FakeRoot box;
    // 100 rows of 24 bytes each.
    std::string table;
    for (int i = 0; i < 100; ++i)
        table += "Node 0, zone Normal" + std::to_string(1000 + i) + "\n";
    REQUIRE(table.size() == 2400);
    box.write("proc/pagetypeinfo", table);
    const std::string proc = (box.root / "proc").string();

    // Seven whole rows and 9 bytes of the eighth: the eighth row goes whole.
    const std::string cut = helix::diag::read_proc_table(proc, "pagetypeinfo", 7 * 24 + 9);
    CHECK(cut == table.substr(0, 7 * 24) + "[helix] /proc/pagetypeinfo cut at 177 bytes");

    // A table that ends inside its cap is whole, with no note.
    CHECK(helix::diag::read_proc_table(proc, "pagetypeinfo", table.size()) == table);
    CHECK(helix::diag::read_proc_table(proc, "pagetypeinfo", table.size() + 1) == table);
    // One that cannot be read is empty, whatever its cap.
    CHECK(helix::diag::read_proc_table(proc, "buddyinfo", 4096).empty());
    CHECK(helix::diag::read_proc_table(proc, "pagetypeinfo", 0).empty());
}

TEST_CASE("census_processes skips an fd table it cannot read", "[bundle][1692]") {
    FakeRoot box;
    box.process(100, "/usr/bin/guppyscreen" + NUL, {"/dev/fb0"});
    box.process(200, "/usr/bin/weston" + NUL, {"/dev/dri/card0"});
    const fs::path locked = box.root / "proc" / "100" / "fd";
    fs::permissions(locked, fs::perms::none);

    const auto procs = helix::diag::census_processes((box.root / "proc").string(), 32);
    fs::permissions(locked, fs::perms::owner_all);

    // The unreadable table costs that process its holder evidence, nothing else.
    REQUIRE(box.find(procs, 100) != nullptr);
    CHECK(box.find(procs, 100)->reasons.front() == "competing_ui:guppyscreen");
    REQUIRE(box.find(procs, 200) != nullptr);
    CHECK(box.find(procs, 200)->reasons == std::vector<std::string>{"/dev/dri/card0"});
}

TEST_CASE("competing_ui_names matches the installer's COMPETING_UIS", "[bundle][1692]") {
    std::ifstream in("scripts/lib/installer/competing_uis.sh");
    REQUIRE(in.is_open());
    std::stringstream body;
    body << in.rdbuf();
    const std::string text = body.str();
    const std::string key = "\nCOMPETING_UIS=\"";
    const auto start = text.find(key);
    REQUIRE(start != std::string::npos);
    const auto open = start + key.size();
    const auto close = text.find('"', open);
    REQUIRE(close != std::string::npos);

    std::vector<std::string> installer;
    std::istringstream words(text.substr(open, close - open));
    for (std::string w; words >> w;) {
        installer.push_back(w);
    }
    auto ours = helix::diag::competing_ui_names();
    std::sort(installer.begin(), installer.end());
    std::sort(ours.begin(), ours.end());
    CHECK(ours == installer);
}

TEST_CASE("collect_host_census names each network interface's driver and USB product",
          "[bundle][oom_kill]") {
    FakeRoot box;
    // sysfs as the kernel lays it out: the class entry links into the device
    // tree, the device's driver link names the driver, and a USB interface's
    // parent directory is the USB device with its product string.
    const fs::path usb_dev = "sys/devices/platform/usb/1-1";
    box.write(usb_dev / "product", "AX88179 Gigabit Ethernet\n");
    fs::create_directories(box.root / usb_dev / "1-1:1.0" / "net" / "eth1");
    fs::create_directories(box.root / "sys/bus/usb/drivers/ax88179_178a");
    fs::create_symlink("../../../../bus/usb/drivers/ax88179_178a",
                       box.root / usb_dev / "1-1:1.0" / "driver");
    const fs::path sdio_dev = "sys/devices/platform/mmc/wlan";
    fs::create_directories(box.root / sdio_dev / "net" / "wlan0");
    fs::create_directories(box.root / "sys/bus/sdio/drivers/aic8800");
    fs::create_symlink("../../../../bus/sdio/drivers/aic8800", box.root / sdio_dev / "driver");
    fs::create_directories(box.root / "sys/class/net");
    fs::create_symlink("../../devices/platform/usb/1-1/1-1:1.0/net/eth1",
                       box.root / "sys/class/net/eth1");
    fs::create_symlink("../../devices/platform/mmc/wlan/net/wlan0",
                       box.root / "sys/class/net/wlan0");
    // The device link the kernel puts in each interface directory.
    fs::create_symlink("../../../1-1:1.0", box.root / usb_dev / "1-1:1.0/net/eth1/device");
    fs::create_symlink("../../../wlan", box.root / sdio_dev / "net/wlan0/device");
    // A virtual interface has no device at all.
    fs::create_directories(box.root / "sys/devices/virtual/net/tailscale0");
    fs::create_symlink("../../devices/virtual/net/tailscale0",
                       box.root / "sys/class/net/tailscale0");

    const auto census = helix::diag::collect_host_census(box.root.string());
    REQUIRE(census.net_interfaces.size() == 3);
    const auto& eth = census.net_interfaces[0];
    CHECK(eth.name == "eth1");
    CHECK(eth.driver == "ax88179_178a");
    CHECK(eth.usb_product == "AX88179 Gigabit Ethernet");
    const auto& ts = census.net_interfaces[1];
    CHECK(ts.name == "tailscale0");
    CHECK(ts.driver.empty());
    CHECK(ts.usb_product.empty());
    const auto& wlan = census.net_interfaces[2];
    CHECK(wlan.name == "wlan0");
    CHECK(wlan.driver == "aic8800");
    CHECK(wlan.usb_product.empty());
}

// decide_host_health_layout() at each rung boundary, idle and printing, and the
// texts the Glance rung and the readouts compose.
//
// The needs below are boxes of the shape HostHealthWidget measures at the medium tier;
// the budgets are the content boxes of the design's pixel-budget table (the widget's
// chrome at medium is 9px on each axis). The widget tests pin the real measured values.

using namespace helix;
using status::HealthCause;

TEST_CASE("host_health layout: the Glance text follows the cause", "[host_health][layout]") {
    const HostHealthReadings r{93, 812, 45, 412};
    CHECK(format_glance_text(HealthCause::None, r) == "93%");
    CHECK(format_glance_text(HealthCause::HostCpu, r) == "93%");
    CHECK(format_glance_text(HealthCause::HostTemp, r) == "81\xc2\xb0");
    CHECK(format_glance_text(HealthCause::McuLoad, r) == "45%");
    CHECK(format_glance_text(HealthCause::DiskFree, r) == "412M");
    CHECK(format_glance_text(HealthCause::Throttle, r) == "!");
    CHECK(format_glance_text(HealthCause::McuRetransmit, r) == "!");

    const HostHealthReadings big{10, 600, 0, 18841};
    CHECK(format_glance_text(HealthCause::DiskFree, big) == "18G");

    // A reported zero reads 0%. A reading the host does not report draws a dash.
    const HostHealthReadings idle{0, 500, 0, 412};
    CHECK(format_glance_text(HealthCause::HostCpu, idle) == "0%");
    CHECK(format_glance_text(HealthCause::McuLoad, idle) == "0%");
    const HostHealthReadings none;
    CHECK(format_glance_text(HealthCause::None, none) == "--");
    CHECK(format_glance_text(HealthCause::HostTemp, none) == "--");
    CHECK(format_glance_text(HealthCause::McuLoad, none) == "--");
    CHECK(format_glance_text(HealthCause::DiskFree, none) == "--");
}
