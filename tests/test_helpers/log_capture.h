// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

/// RAII spdlog captures, for tests that assert on what the log actually said.
///
/// No test replaces the process default logger while another thread can log.
/// `spdlog::default_logger_raw()` reads the registry pointer without the
/// registry mutex (its documented fast path), so `set_default_logger()` races
/// every worker that logs: the HttpExecutor lanes, the thumbnail pool, a
/// libhv loop. A capture therefore joins the logger that is already installed,
/// through the capture hub below. The production `logging::init()` and
/// `init_early()`, whose contract is to replace the default logger, run only
/// inside a forked child (`run_in_forked_child`), where no other thread
/// exists.
///
/// Three types rather than one with a mode, because how a capture treats the
/// default logger's other sinks is a behavioural choice the assertions depend
/// on, and naming it at the declaration is what keeps it from being made by
/// accident:
///
///   LogCapture           adds a ring-buffer sink to the default logger and
///                        holds it at a floor (trace unless the case names a
///                        lower one). Every other sink still receives records.
///   ExclusiveLogCapture  routes the default logger's records to one private
///                        ring and nowhere else while it is alive.
///   TextLogCapture       adds a sink that writes message text only ("%v" --
///                        no timestamp, level or logger name) into one
///                        unbounded string, for assertions on exact text and
///                        for proving a string appears in NO line at all.
///
/// The two ring captures format with spdlog's default pattern, so their lines
/// carry a timestamp and a level; a text capture's do not. A test cannot be
/// moved between the two without rereading what it matches on.

#include <spdlog/sinks/dist_sink.h>
#include <spdlog/sinks/ostream_sink.h>
#include <spdlog/sinks/ringbuffer_sink.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <memory>
#include <poll.h>
#include <signal.h>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace helix {

/// The one sink on the test run's baseline default logger. A sink added to the
/// default logger joins this, never logger->sinks(): that vector has no lock,
/// and the process-lifetime worker pools iterate it whenever they log.
inline const std::shared_ptr<spdlog::sinks::dist_sink_mt>& log_capture_hub() {
    static const auto hub = std::make_shared<spdlog::sinks::dist_sink_mt>();
    return hub;
}

/// Whether @p logger writes through the capture hub. Only the test thread
/// ever changes a logger's sink list, so reading it here races nothing.
inline bool writes_through_hub(spdlog::logger& logger) {
    const auto& hub = log_capture_hub();
    const auto& sinks = logger.sinks();
    return std::find(sinks.begin(), sinks.end(), hub) != sinks.end();
}

/// Adds @p sink to what @p logger writes to: into the capture hub when the
/// logger carries it, else onto the logger itself (a test-local logger no
/// other thread can reach). The hub reopens to trace, since
/// logging::set_runtime_level() sets every sink on the default logger.
inline void attach_log_sink(spdlog::logger& logger, const spdlog::sink_ptr& sink) {
    if (writes_through_hub(logger)) {
        const auto& hub = log_capture_hub();
        hub->set_level(spdlog::level::trace);
        hub->add_sink(sink);
    } else {
        logger.sinks().push_back(sink);
    }
}

/// Undoes attach_log_sink(logger, sink).
inline void detach_log_sink(spdlog::logger& logger, const spdlog::sink_ptr& sink) {
    if (writes_through_hub(logger)) {
        log_capture_hub()->remove_sink(sink);
    } else {
        auto& sinks = logger.sinks();
        sinks.erase(std::remove(sinks.begin(), sinks.end(), sink), sinks.end());
    }
}

/// Attaches one caller-owned sink to the default logger for its scope, leaving
/// the logger's level alone.
class ScopedLogSink {
  public:
    explicit ScopedLogSink(spdlog::sink_ptr sink)
        : logger_(spdlog::default_logger()), sink_(std::move(sink)) {
        attach_log_sink(*logger_, sink_);
    }
    ~ScopedLogSink() {
        detach_log_sink(*logger_, sink_);
    }
    ScopedLogSink(const ScopedLogSink&) = delete;
    ScopedLogSink& operator=(const ScopedLogSink&) = delete;

  private:
    std::shared_ptr<spdlog::logger> logger_;
    spdlog::sink_ptr sink_;
};

namespace detail {

/// The ring of formatted lines and the queries over it. Both ring captures
/// install it differently and then answer exactly these questions.
class LogRing {
  public:
    LogRing(const LogRing&) = delete;
    LogRing& operator=(const LogRing&) = delete;

    /// The captured lines still in the ring, oldest first.
    [[nodiscard]] std::vector<std::string> lines() const {
        return sink_->last_formatted(capacity_);
    }

    /// The captured lines joined by newlines, oldest first: the shape of
    /// logging::tail_ring_buffer(), for assertions written against one blob.
    [[nodiscard]] std::string text() const {
        std::string out;
        for (auto line : lines()) {
            if (!line.empty() && line.back() == '\n') {
                line.pop_back();
            }
            if (!out.empty()) {
                out += '\n';
            }
            out += line;
        }
        return out;
    }

    /// How many captured lines contain @p needle.
    [[nodiscard]] int count_containing(const std::string& needle) const {
        int n = 0;
        for (const auto& line : lines()) {
            if (line.find(needle) != std::string::npos) {
                ++n;
            }
        }
        return n;
    }

    /// True when some captured line contains every one of @p needles.
    [[nodiscard]] bool has_line_with(const std::vector<std::string>& needles) const {
        for (const auto& line : lines()) {
            bool all = true;
            for (const auto& needle : needles) {
                if (line.find(needle) == std::string::npos) {
                    all = false;
                    break;
                }
            }
            if (all) {
                return true;
            }
        }
        return false;
    }

    /// Levels of every captured record whose text contains @p needle, oldest
    /// first. Reads the raw records rather than the formatted lines, so a test
    /// can assert that something is logged at debug rather than at warn.
    [[nodiscard]] std::vector<spdlog::level::level_enum>
    levels_for(const std::string& needle) const {
        std::vector<spdlog::level::level_enum> out;
        for (const auto& msg : sink_->last_raw(capacity_)) {
            const std::string text(msg.payload.data(), msg.payload.size());
            if (text.find(needle) != std::string::npos) {
                out.push_back(msg.level);
            }
        }
        return out;
    }

  protected:
    explicit LogRing(size_t capacity)
        : sink_(std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(capacity)),
          capacity_(capacity) {
        sink_->set_level(spdlog::level::trace);
    }

    /// Non-virtual: these are stack guards, never owned through a base pointer.
    ~LogRing() = default;

    std::shared_ptr<spdlog::sinks::ringbuffer_sink_mt> sink_;
    size_t capacity_;
};

} // namespace detail

/// Adds a ring-buffer sink to the default logger and holds the logger at
/// @p level while this lives, restoring its level and removing the sink on
/// scope exit. The logger's other sinks keep receiving records. Trace sees
/// every record; debug is the floor the production ring has
/// (logging_init.cpp), so it is what a case asserting on the debug bundle's
/// log_tail reads.
class LogCapture : public detail::LogRing {
  public:
    explicit LogCapture(size_t capacity = 256,
                        spdlog::level::level_enum level = spdlog::level::trace)
        : LogRing(capacity) {
        logger_ = spdlog::default_logger();
        prev_level_ = logger_->level();
        attach_log_sink(*logger_, sink_);
        logger_->set_level(level);
    }

    ~LogCapture() {
        detach_log_sink(*logger_, sink_);
        logger_->set_level(prev_level_);
    }

  private:
    std::shared_ptr<spdlog::logger> logger_;
    spdlog::level::level_enum prev_level_;
};

/// The default logger's records reach one private ring and no other sink
/// while this is alive: the hub's sinks come off for its lifetime and go back
/// when it dies, each change under the hub's mutex. The logger is raised to
/// trace and its level restored on scope exit.
class ExclusiveLogCapture : public detail::LogRing {
  public:
    explicit ExclusiveLogCapture(size_t capacity = 256) : LogRing(capacity) {
        logger_ = spdlog::default_logger();
        prev_level_ = logger_->level();
        if (writes_through_hub(*logger_)) {
            const auto& hub = log_capture_hub();
            muted_ = hub->sinks();
            for (const auto& sink : muted_) {
                hub->remove_sink(sink);
            }
        }
        attach_log_sink(*logger_, sink_);
        logger_->set_level(spdlog::level::trace);
    }

    ~ExclusiveLogCapture() {
        detach_log_sink(*logger_, sink_);
        const auto& hub = log_capture_hub();
        for (const auto& sink : muted_) {
            hub->add_sink(sink);
        }
        logger_->set_level(prev_level_);
    }

  private:
    std::shared_ptr<spdlog::logger> logger_;
    spdlog::level::level_enum prev_level_;
    std::vector<spdlog::sink_ptr> muted_;
};

/// Adds to the default logger a sink that writes message text only into one
/// unbounded string, and removes it on scope exit. The logger runs at trace
/// while this is alive, the most permissive level a real build could ever use,
/// so "this string reaches no log line" is an assertion about every level at
/// once.
class TextLogCapture {
  public:
    TextLogCapture() {
        auto sink = std::make_shared<spdlog::sinks::ostream_sink_mt>(captured_);
        sink->set_pattern("%v");
        sink_ = std::move(sink);
        logger_ = spdlog::default_logger();
        prev_level_ = logger_->level();
        attach_log_sink(*logger_, sink_);
        logger_->set_level(spdlog::level::trace);
    }

    ~TextLogCapture() {
        detach_log_sink(*logger_, sink_);
        logger_->set_level(prev_level_);
    }

    TextLogCapture(const TextLogCapture&) = delete;
    TextLogCapture& operator=(const TextLogCapture&) = delete;

    /// Everything logged so far, as one blob.
    [[nodiscard]] std::string get_captured() const {
        return captured_.str();
    }

    /// True when @p text appears anywhere in the captured blob.
    [[nodiscard]] bool contains(const std::string& text) const {
        return captured_.str().find(text) != std::string::npos;
    }

  private:
    std::ostringstream captured_;
    spdlog::sink_ptr sink_;
    std::shared_ptr<spdlog::logger> logger_;
    spdlog::level::level_enum prev_level_;
};

/// Named text values a forked body hands back to the parent.
using ForkedValues = std::map<std::string, std::string>;

/// What came back from a forked body.
struct ForkedResult {
    /// The body returned normally and the child exited 0. Otherwise no values
    /// came back and `note` says how the child ended.
    bool ok = false;
    std::string note;
    ForkedValues values;

    /// The value stored under @p key, or empty when the body stored none.
    [[nodiscard]] std::string value(const std::string& key) const {
        const auto it = values.find(key);
        return it == values.end() ? std::string() : it->second;
    }
};

namespace detail {

/// One entry: a 4-byte little-endian key length, the key, a 4-byte
/// little-endian value length, the value.
inline void encode_forked_values(const ForkedValues& values, std::string& out) {
    const auto put_length = [&out](std::uint32_t n) {
        for (int shift = 0; shift < 32; shift += 8) {
            out.push_back(static_cast<char>((n >> shift) & 0xff));
        }
    };
    for (const auto& [key, value] : values) {
        put_length(static_cast<std::uint32_t>(key.size()));
        out += key;
        put_length(static_cast<std::uint32_t>(value.size()));
        out += value;
    }
}

inline bool decode_forked_values(const std::string& in, ForkedValues& out) {
    const auto get_length = [&in](std::size_t& pos, std::uint32_t& n) {
        if (in.size() - pos < 4) {
            return false;
        }
        n = 0;
        for (int shift = 0; shift < 32; shift += 8) {
            n |= static_cast<std::uint32_t>(static_cast<unsigned char>(in[pos])) << shift;
            ++pos;
        }
        return true;
    };
    std::size_t pos = 0;
    while (pos < in.size()) {
        std::uint32_t key_length = 0;
        std::uint32_t value_length = 0;
        if (!get_length(pos, key_length) || in.size() - pos < key_length) {
            return false;
        }
        std::string key(in, pos, key_length);
        pos += key_length;
        if (!get_length(pos, value_length) || in.size() - pos < value_length) {
            return false;
        }
        out[key].assign(in, pos, value_length);
        pos += value_length;
    }
    return true;
}

inline void write_all(int fd, const char* data, std::size_t size) {
    while (size > 0) {
        const ssize_t written = ::write(fd, data, size);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        data += written;
        size -= static_cast<std::size_t>(written);
    }
}

} // namespace detail

/// Runs @p body in a forked child of the test process and returns what it
/// returned. The child of a fork has one thread, the caller (POSIX), so a body
/// that replaces the process default logger races no logging thread: this is
/// the one place `logging::init()` and `init_early()` may run in a test. The
/// body returns the values the parent asserts on, and no Catch2 macro may run
/// in it, because one evaluated in the child is reported by the child
/// (tests/CLAUDE.md). A mutex another thread held at the fork stays locked in
/// the child, so a body that hangs is killed at @p deadline and the result
/// says so instead of the shard waiting forever. The body runs as it is, after
/// a fork in a threaded process: `spdlog::set_default_logger` takes spdlog's
/// registry mutex and libhv's `hlogw` takes libhv's log mutex, so a parent
/// thread holding either at the fork leaves it locked for good in the child.
/// The deadline turns that into a red at the deadline, not a hang.
template <class Body>
ForkedResult run_in_forked_child(Body&& body,
                                 std::chrono::milliseconds deadline = std::chrono::seconds(30)) {
    int fds[2];
    if (::pipe(fds) != 0) {
        return {false, std::string("pipe() failed: ") + std::strerror(errno), {}};
    }
    // Neither end is for anything this process execs.
    for (const int fd : fds) {
        ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    // A child that writes to stdout flushes whatever the parent still holds in
    // its stdio buffers, so the parent's pending output would print twice.
    std::fflush(nullptr);
    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(fds[0]);
        ::close(fds[1]);
        return {false, std::string("fork() failed: ") + std::strerror(errno), {}};
    }
    if (pid == 0) {
        ::close(fds[0]);
        try {
            const ForkedValues values = body();
            std::string payload;
            detail::encode_forked_values(values, payload);
            detail::write_all(fds[1], payload.data(), payload.size());
        } catch (...) {
            // A throw that unwound past here would land in Catch2's runner,
            // which in the child would report it and run the rest of the
            // shard. Status 3 is a note the parent already has words for.
            ::_exit(3);
        }
        ::close(fds[1]);
        ::_exit(0);
    }
    ::close(fds[1]);

    // Set when the child has to be killed: it ran past the deadline, or the
    // pipe failed under the parent. Either way waitpid() must not follow a
    // body that can never finish.
    std::string failure;
    std::string payload;
    const auto ends = std::chrono::steady_clock::now() + deadline;
    for (;;) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                              ends - std::chrono::steady_clock::now())
                              .count();
        if (left <= 0) {
            failure = "the child was still running at the deadline and was killed";
            break;
        }
        struct pollfd pfd {};
        pfd.fd = fds[0];
        pfd.events = POLLIN;
        const int ready = ::poll(&pfd, 1, static_cast<int>(left));
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            failure = std::string("poll() on the child's pipe failed: ") + std::strerror(errno);
            break;
        }
        if (ready == 0) {
            failure = "the child was still running at the deadline and was killed";
            break;
        }
        char buf[65536];
        const ssize_t got = ::read(fds[0], buf, sizeof(buf));
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            failure = std::string("read() on the child's pipe failed: ") + std::strerror(errno);
            break;
        }
        if (got == 0) {
            break;
        }
        payload.append(buf, static_cast<std::size_t>(got));
    }
    ::close(fds[0]);

    if (!failure.empty()) {
        ::kill(pid, SIGKILL);
    }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (!failure.empty()) {
        return {false, failure, {}};
    }
    if (!WIFEXITED(status)) {
        return {false, "the child died on signal " + std::to_string(WTERMSIG(status)), {}};
    }
    if (WEXITSTATUS(status) != 0) {
        return {false, "the child exited with status " + std::to_string(WEXITSTATUS(status)), {}};
    }
    ForkedValues values;
    if (!detail::decode_forked_values(payload, values)) {
        return {false, "the child's reply was cut short", {}};
    }
    return {true, std::string(), std::move(values)};
}

} // namespace helix
