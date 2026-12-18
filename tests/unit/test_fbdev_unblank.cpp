// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if defined(__linux__)

// unblank() works on a descriptor its caller opened and still owns.

#include "fbdev_unblank.h"
#include "test_helpers/unique_temp_dir.h"

#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <string>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

namespace fs = std::filesystem;

TEST_CASE("fbdev unblank leaves its descriptor open when the pan reset fails",
          "[platform][fbdev_unblank]") {
    // A regular file answers every framebuffer ioctl with ENOTTY, so the
    // unblank and the pan reset both fail.
    const std::string path = helix::test::unique_temp_file("helix_fbdev_unblank", "bin");
    std::FILE* made = std::fopen(path.c_str(), "w");
    REQUIRE(made != nullptr);
    std::fclose(made);
    const int fd = ::open(path.c_str(), O_RDWR);
    REQUIRE(fd >= 0);

    helix::fbdev::unblank(fd);

    // Closed here, it would be closed a second time by the caller, and by then
    // its number could be another thread's descriptor.
    CHECK(::fcntl(fd, F_GETFD) >= 0);

    ::close(fd);
    fs::remove(path);
}

#endif // __linux__
