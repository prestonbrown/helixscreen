// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "usb_backend.h"
#include "usb_backend_mock.h"
#include "usb_manager.h"

#include <atomic>
#include <chrono>
#include <thread>
#include <type_traits>

#include "../catch_amalgamated.hpp"

// Detection reports a drive's identity - mount point, device, label - and
// nothing else. Free space on a removable FAT volume costs a full FAT scan on
// the first query after mount, so UsbDrive carries no capacity members and
// detection cannot grow a dependency on them; this fails the build if one is
// reintroduced.
template <typename T, typename = void> struct HasCapacityMembers : std::false_type {};
template <typename T>
struct HasCapacityMembers<
    T, std::void_t<decltype(std::declval<T&>().total_bytes, std::declval<T&>().available_bytes)>>
    : std::true_type {};
static_assert(!HasCapacityMembers<UsbDrive>::value,
              "UsbDrive must not carry capacity fields; compute free space on demand");

// UsbManager Tests

TEST_CASE("UsbManager drive queries", "[usb_manager]") {
    UsbManager manager(true); // force mock
    manager.start();

    // Get mock backend for test setup
    auto* backend = dynamic_cast<UsbBackendMock*>(manager.get_backend());
    REQUIRE(backend != nullptr);

    SECTION("get_drives returns empty initially") {
        auto drives = manager.get_drives();
        REQUIRE(drives.empty());
    }

    SECTION("get_drives returns inserted drives") {
        backend->simulate_drive_insert(UsbDrive("/media/usb0", "/dev/sda1", "TEST"));

        auto drives = manager.get_drives();
        REQUIRE(drives.size() == 1);
        REQUIRE(drives[0].label == "TEST");
    }

    SECTION("scan_for_gcode works through manager") {
        backend->simulate_drive_insert(UsbDrive("/media/usb0", "/dev/sda1", "TEST"));
        backend->set_mock_files("/media/usb0",
                                {
                                    {"/media/usb0/test.gcode", "test.gcode", 100, 1000},
                                });

        auto files = manager.scan_for_gcode("/media/usb0");
        REQUIRE(files.size() == 1);
        REQUIRE(files[0].filename == "test.gcode");
    }
}

TEST_CASE("UsbManager event callbacks", "[usb_manager]") {
    UsbManager manager(true); // force mock

    std::atomic<int> event_count{0};
    UsbEvent last_event = UsbEvent::DRIVE_REMOVED;
    std::string last_label;

    manager.set_drive_callback([&](UsbEvent event, const UsbDrive& drive) {
        event_count++;
        last_event = event;
        last_label = drive.label;
    });

    manager.start();

    auto* backend = dynamic_cast<UsbBackendMock*>(manager.get_backend());
    REQUIRE(backend != nullptr);

    SECTION("callback fires on drive insert") {
        backend->simulate_drive_insert(UsbDrive("/media/usb0", "/dev/sda1", "CALLBACK_TEST"));

        REQUIRE(event_count == 1);
        REQUIRE(last_event == UsbEvent::DRIVE_INSERTED);
        REQUIRE(last_label == "CALLBACK_TEST");
    }

    SECTION("callback fires on drive remove") {
        backend->simulate_drive_insert(UsbDrive("/media/usb0", "/dev/sda1", "TEST"));
        backend->simulate_drive_remove("/media/usb0");

        REQUIRE(event_count == 2);
        REQUIRE(last_event == UsbEvent::DRIVE_REMOVED);
    }
}

// UsbBackend Factory Tests

#if defined(__linux__) && !defined(__ANDROID__)
TEST_CASE("UsbBackend factory returns the Linux backend unstarted", "[usb_backend][factory]") {
    // UsbManager attaches its event callback and then starts the backend; a
    // backend already running when it arrives reports drives to no one.
    auto backend = UsbBackend::create(false);
    REQUIRE(backend != nullptr);
    CHECK_FALSE(backend->is_running());
}
#endif

TEST_CASE("UsbManager stops its backend even while a scan still holds it", "[usb_manager]") {
    // A USB walk on a worker thread keeps a reference to the backend; a
    // backend still running after its manager dies reports events into
    // freed memory.
    auto manager = std::make_unique<UsbManager>(true);
    REQUIRE(manager->start());
    std::shared_ptr<UsbBackend> held = manager->backend_snapshot();
    REQUIRE(held != nullptr);
    REQUIRE(held->is_running());

    manager.reset();
    CHECK_FALSE(held->is_running());
}
