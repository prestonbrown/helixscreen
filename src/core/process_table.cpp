// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/process_table.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>

namespace fs = std::filesystem;

namespace helix::proc {

std::string decode_proc_cmdline(const std::string& raw) {
    std::string s = raw;
    while (!s.empty() && s.back() == '\0')
        s.pop_back();
    std::replace(s.begin(), s.end(), '\0', ' ');
    return s;
}

std::vector<ProcMatch> read_process_table(const std::string& proc_root) {
    std::vector<ProcMatch> candidates;
    std::error_code ec;
    if (!fs::is_directory(proc_root, ec))
        return candidates;

    // increment(ec), never ++: a process exiting mid-walk makes the next readdir
    // fail, and operator++ reports that by throwing filesystem_error.
    for (fs::directory_iterator it(proc_root, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::directory_entry& entry = *it;
        const std::string name = entry.path().filename().string();
        if (name.empty() ||
            !std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isdigit(c); }))
            continue;

        std::ifstream cmd(entry.path() / "cmdline", std::ios::binary);
        if (!cmd.is_open())
            continue; // the process exited between the readdir and the open
        std::string raw;
        try {
            raw.assign((std::istreambuf_iterator<char>(cmd)), std::istreambuf_iterator<char>());
        } catch (const std::ios_base::failure&) {
            // The process exited between the open and the read: the dentry still
            // resolved, so is_open() succeeded, and the kernel then answered the
            // read with ESRCH. libstdc++ raises that from basic_filebuf::underflow
            // whatever the stream's exception mask says, so it has to be caught.
            continue;
        }

        ProcMatch m;
        m.cmdline = decode_proc_cmdline(raw);
        if (m.cmdline.empty())
            continue; // kernel thread: no argv to match on, and no daemon either
        m.pid = std::strtol(name.c_str(), nullptr, 10);
        // Another user's process, or one already gone, leaves exe unreadable.
        std::error_code exe_ec;
        const fs::path exe = fs::read_symlink(entry.path() / "exe", exe_ec);
        if (!exe_ec)
            m.exe = exe.string();
        candidates.push_back(std::move(m));
    }
    return candidates;
}

} // namespace helix::proc
