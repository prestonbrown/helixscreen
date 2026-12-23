// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/fake_mount_ops.h"
#include "../test_helpers/log_capture.h"
#include "usb_backend_linux.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

#if defined(__linux__) && !defined(__ANDROID__)

namespace {

// A device whose /sys/block/<name> node never exists on any host, so
// is_usb_mount() reaches its filesystem+mount-point decision deterministically
// instead of depending on this machine's disks.
constexpr const char* kSysfsFreeDevice = "/dev/hxusbtest1";

} // namespace

TEST_CASE("UsbBackendLinux::is_usb_mount takes a block device's stick filesystem on a media path",
          "[usb_backend][linux]") {
    UsbBackendLinux backend;
    struct Row {
        const char* device;
        const char* mount;
        const char* fs;
        bool usb;
    };
    const Row rows[] = {
        // msdos is a FAT mount without long filenames, as printer auto-mounters make them.
        {kSysfsFreeDevice, "/media/USBDISK", "vfat", true},
        {kSysfsFreeDevice, "/media/USBDISK", "msdos", true},
        {kSysfsFreeDevice, "/media/USBDISK", "exfat", true},
        {kSysfsFreeDevice, "/media/USBDISK", "ntfs", true},
        {kSysfsFreeDevice, "/media/USBDISK", "ntfs3", true},
        {kSysfsFreeDevice, "/media/USBDISK", "ext4", true},
        {kSysfsFreeDevice, "/media/USBDISK", "ext3", true},
        {kSysfsFreeDevice, "/media/USBDISK", "fuseblk", true},
        // iso9660 would surface a loop-mounted disk image; f2fs is the boards' own flash.
        {kSysfsFreeDevice, "/media/USBDISK", "iso9660", false},
        {kSysfsFreeDevice, "/media/USBDISK", "f2fs", false},
        {kSysfsFreeDevice, "/media/USBDISK", "tmpfs", false},
        {kSysfsFreeDevice, "/media/USBDISK", "squashfs", false},
        {kSysfsFreeDevice, "/media/USBDISK", "overlay", false},
        {kSysfsFreeDevice, "/media/USBDISK", "ext2", false},
        {"tmpfs", "/media/thing", "vfat", false},
        {kSysfsFreeDevice, "/", "vfat", false},
        {kSysfsFreeDevice, "/home/user/stick", "ext4", false},
        {kSysfsFreeDevice, "/opt/data", "exfat", false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.device, row.mount, row.fs);
        CHECK(backend.is_usb_mount(row.device, row.mount, row.fs) == row.usb);
    }
}

TEST_CASE("UsbBackendLinux monitor starts in mountinfo event mode and stops promptly",
          "[usb_backend][linux]") {
    UsbBackendLinux backend;

    REQUIRE(backend.start().success());
    REQUIRE(backend.is_running());
    // start() silently falling back to content compare on a host where
    // /proc/self/mountinfo is pollable is exactly the regression this guards.
    REQUIRE(backend.using_mountinfo_events());

    std::vector<UsbDrive> drives;
    REQUIRE(backend.get_connected_drives(drives).success());

    // The monitor must honour stop_requested_ within one poll timeout, not hang
    // on an event wait; a loop that blocked indefinitely would hang this test.
    auto t0 = std::chrono::steady_clock::now();
    backend.stop();
    auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    REQUIRE_FALSE(backend.is_running());
    REQUIRE(elapsed_ms < 5000);
}

TEST_CASE("UsbBackendLinux start and stop are idempotent", "[usb_backend][linux]") {
    UsbBackendLinux backend;

    REQUIRE(backend.start().success());
    REQUIRE(backend.start().success());
    REQUIRE(backend.is_running());

    backend.stop();
    backend.stop();
    REQUIRE_FALSE(backend.is_running());

    // Restart after a stop must re-open the mountinfo fd and re-select the mode.
    REQUIRE(backend.start().success());
    REQUIRE(backend.using_mountinfo_events());
    backend.stop();
}

TEST_CASE("UsbBackendLinux set_automount after start() leaves the installed automounter in place",
          "[usb_backend][linux]") {
    // The monitor thread polls whatever is installed, so a swap under it would
    // free the one it is using. A second automounter is offered once the thread
    // runs: the first keeps seeing the drive, and the second never does.
    auto first = std::make_shared<helix::test::FakeMountOps>();
    first->candidates = {"/dev/hxwire1"};
    first->present = {"/dev/hxwire1"};
    auto second = std::make_shared<helix::test::FakeMountOps>();
    second->candidates = {"/dev/hxwire2"};
    second->present = {"/dev/hxwire2"};

    UsbBackendLinux backend;
    backend.set_automount(std::make_unique<helix::usb::UsbAutomount>(
        std::make_unique<helix::test::SharedMountOps>(first), std::chrono::milliseconds(0)));
    REQUIRE(backend.start().success());
    backend.set_automount(std::make_unique<helix::usb::UsbAutomount>(
        std::make_unique<helix::test::SharedMountOps>(second), std::chrono::milliseconds(0)));

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (first->mount_count() == 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(first->mount_count() > 0);
    CHECK(second->mount_count() == 0);

    backend.stop();
    CHECK(first->unmount_record() == std::vector<std::string>{"/mnt/usb/hxwire1|plain"});
    CHECK(second->unmount_record().empty());
}

TEST_CASE("UsbBackendLinux::scan_directory lists every printable extension",
          "[usb_backend][linux]") {
    namespace fs = std::filesystem;

    struct TempDir {
        std::string path;

        TempDir()
            : path((fs::temp_directory_path() /
                    ("usb-scan-" +
                     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())))
                       .string()) {
            fs::create_directories(path + "/sub");
        }
        ~TempDir() {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    } dir;

    auto touch = [&dir](const std::string& name) {
        std::ofstream out(dir.path + "/" + name, std::ios::trunc);
        out << ";";
    };

    touch("benchy.gcode");
    // What a no-LFN FAT mount shows for 3DBenchy.gcode
    touch("3DBENC~1.GCO");
    touch("job.g");
    touch("plate.3mf");
    touch("sub/nested.gco");
    touch("notes.txt");
    touch("firmware.bin");
    touch("package.ufp");

    UsbBackendLinux backend;
    std::vector<UsbGcodeFile> files;
    backend.scan_directory(dir.path, files, 0, 3);

    std::vector<std::string> names;
    for (const auto& f : files) {
        names.push_back(f.filename);
    }
    std::sort(names.begin(), names.end());

    std::vector<std::string> expected = {"3DBENC~1.GCO", "benchy.gcode", "job.g", "nested.gco",
                                         "plate.3mf"};
    std::sort(expected.begin(), expected.end());
    REQUIRE(names == expected);
}

#endif // __linux__ && !__ANDROID__
