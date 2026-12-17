// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Stores this process's argv the way Application does at startup, so code that
// asks app_get_install_root() resolves the tree helix-tests was started from,
// through the invoked path when build/ is a symlink (HELIX_BUILD_ROOT).

#include "app_globals.h"

#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "catch_amalgamated.hpp"

namespace {

class ProcessArgvListener : public Catch::EventListenerBase {
  public:
    using Catch::EventListenerBase::EventListenerBase;

    void testRunStarting(Catch::TestRunInfo const& /*info*/) override {
#ifdef __linux__
        std::ifstream in("/proc/self/cmdline", std::ios::binary);
        const std::string all((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());
        std::vector<std::string> args;
        std::string::size_type start = 0;
        while (start < all.size()) {
            const auto end = all.find('\0', start);
            args.push_back(all.substr(start, end == std::string::npos ? end : end - start));
            if (end == std::string::npos)
                break;
            start = end + 1;
        }
        std::vector<char*> argv;
        for (auto& a : args)
            argv.push_back(a.data());
        argv.push_back(nullptr);
        app_store_argv(static_cast<int>(args.size()), argv.data());
#endif
    }
};

} // namespace

CATCH_REGISTER_LISTENER(ProcessArgvListener)
