// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/kernel_log.h"

#include "core/text_io.h"

#include <spdlog/fmt/fmt.h>

#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <string_view>
#include <unistd.h>

namespace helix::kernel_log {

std::string kmsg_record_to_line(const std::string& record) {
    // Continuation lines (" SUBSYSTEM=...") carry device metadata, not events.
    if (record.empty() || record.front() == ' ')
        return {};
    const size_t semi = record.find(';');
    if (semi == std::string::npos)
        return {};
    // Prefix fields: priority, sequence, microseconds since boot, flags.
    const size_t c1 = record.find(',');
    const size_t c2 = c1 == std::string::npos ? c1 : record.find(',', c1 + 1);
    const size_t c3 = c2 == std::string::npos ? c2 : record.find(',', c2 + 1);
    std::string msg = record.substr(semi + 1);
    while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r'))
        msg.pop_back();
    if (c2 == std::string::npos || c3 == std::string::npos || c3 > semi)
        return msg;
    const auto parsed = helix::text_io::parse_leading<unsigned long long>(
        std::string_view(record).substr(c2 + 1, c3 - c2 - 1));
    if (!parsed)
        return msg;
    const unsigned long long usec = *parsed;
    return fmt::format("[{:5}.{:06}] {}", usec / 1000000ULL, usec % 1000000ULL, msg);
}

std::string read_lines(const std::function<void(std::string)>& sink,
                       const std::function<void()>& discard) {
    // dmesg first: BusyBox ships it on every SysV target and it reads the whole
    // ring without blocking. Streamed line by line.
    if (FILE* pipe = ::popen("dmesg 2>/dev/null", "r")) {
        size_t lines_read = 0;
        std::string partial;
        char buf[4096];
        while (std::fgets(buf, sizeof(buf), pipe) != nullptr) {
            partial += buf;
            if (!partial.empty() && partial.back() == '\n') {
                partial.pop_back();
                sink(std::move(partial));
                partial.clear();
                ++lines_read;
            }
        }
        if (!partial.empty()) {
            sink(std::move(partial));
            ++lines_read;
        }
        const int rc = ::pclose(pipe);
        // dmesg_restrict makes dmesg print nothing and exit non-zero; that is
        // "not readable", not "no kills".
        if (rc == 0 && lines_read > 0) {
            return "dmesg";
        }
        if (lines_read > 0) {
            discard();
        }
    }

    // O_NONBLOCK: a blocking /dev/kmsg read waits for the next kernel message
    // once the ring is drained, which could be never.
    const int fd = ::open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return {};
    }
    size_t records = 0;
    bool readable = false;
    // Each read() returns one record. The cap bounds the loop on a kernel that
    // keeps logging while we drain it.
    constexpr size_t kMaxKmsgRecords = 200000;
    char rec[8192];
    while (records < kMaxKmsgRecords) {
        const ssize_t n = ::read(fd, rec, sizeof(rec) - 1);
        if (n < 0) {
            if (errno == EPIPE)
                continue; // record overwritten while reading; next one
            break;        // EAGAIN = drained; EPERM/EINVAL = unreadable
        }
        if (n == 0)
            break;
        readable = true;
        ++records;
        sink(kmsg_record_to_line(std::string(rec, static_cast<size_t>(n))));
    }
    ::close(fd);
    return readable ? "/dev/kmsg" : std::string{};
}

} // namespace helix::kernel_log
