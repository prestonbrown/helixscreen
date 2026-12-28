// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "freeze_report.h"

#include "core/data_root_resolver.h"
#include "core/file_io.h"
#include "helix_version.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <atomic>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <thread>

// Android, and 64-bit Linux with glibc: both carry unwind tables for every function and an
// unwinder that reads them without the heap. 32-bit ARM code may have none for a frame,
// MIPS and musl targets link no unwinder, and macOS has no per-thread signal by thread id.
#if defined(__ANDROID__) ||                                                                        \
    (defined(__linux__) && defined(__GLIBC__) && (defined(__x86_64__) || defined(__aarch64__)))
#define HELIX_HAS_STACK_CAPTURE 1
#include <cerrno>
#include <csignal>
#include <dlfcn.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>
#include <unwind.h>
#endif

namespace helix::freeze_report {

namespace {

std::string describe(const ThreadPlace& place) {
    return fmt::format("state={} wchan={}", place.state.empty() ? "unknown" : place.state,
                       place.wchan.empty() ? "none" : place.wchan);
}

std::string utc_now() {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    gmtime_r(&now, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

/// There while the saved report has not been asked about.
std::string unasked_path() {
    return helix::writable_path("freeze_report.unasked");
}

} // namespace

std::string compose(const Freeze& freeze, const std::string& when) {
    std::string out = fmt::format("HelixScreen {} froze at {}: {} for {} ms\n", HELIX_VERSION, when,
                                  freeze.what, freeze.stalled_ms);
    if (!freeze.host_state.empty()) {
        out += fmt::format("host: {}\n", freeze.host_state);
    }
    out += fmt::format("main loop thread: {}\n", describe(freeze.loop_thread));
    out += fmt::format("process thread: {}\n", describe(freeze.process_thread));
    out += "stack:\n";
    if (freeze.stack.empty()) {
        out += "  (none)\n";
    }
    for (size_t i = 0; i < freeze.stack.size(); ++i) {
        out += fmt::format("  #{} {}\n", i, freeze.stack[i]);
    }
    if (!freeze.log_tail.empty()) {
        out += "log:\n" + freeze.log_tail + "\n";
    }
    return out;
}

std::string path() {
    return helix::writable_path("freeze_report.txt");
}

bool save(const Freeze& freeze) {
    const std::string file = path();
    if (!helix::text_io::write_file_atomic(file, compose(freeze, utc_now()),
                                           helix::text_io::Durability::Fsync)) {
        spdlog::warn("[FreezeReport] Could not write {}", file);
        return false;
    }
    helix::text_io::write_file_atomic(unasked_path(), "", helix::text_io::Durability::Fsync);
    spdlog::info("[FreezeReport] Saved {}", file);
    return true;
}

bool unasked() {
    std::error_code ec;
    return std::filesystem::exists(unasked_path(), ec);
}

bool mark_asked() {
    std::error_code ec;
    return std::filesystem::remove(unasked_path(), ec) && !ec;
}

std::string load() {
    return helix::text_io::read_file(path()).value_or("");
}

#ifdef HELIX_HAS_STACK_CAPTURE

namespace {

constexpr int kMaxFrames = 48;

// The handler touches only these: no heap, no locks. A capture that timed out may
// still be answered later, so the generation keeps a late answer out of the next one.
std::atomic<uintptr_t> s_frames[kMaxFrames];
std::atomic<int> s_frame_count{0};
std::atomic<uint32_t> s_requested{0};
std::atomic<uint32_t> s_answered{0};

struct Walk {
    int count = 0;
};

_Unwind_Reason_Code on_frame(_Unwind_Context* context, void* arg) {
    auto* walk = static_cast<Walk*>(arg);
    const uintptr_t pc = _Unwind_GetIP(context);
    if (pc == 0 || walk->count >= kMaxFrames) {
        return _URC_END_OF_STACK;
    }
    s_frames[walk->count++].store(pc, std::memory_order_relaxed);
    return _URC_NO_REASON;
}

/// Where the thread was when the signal arrived. The unwinder can stop at the signal
/// frame, and this frame survives that.
uintptr_t interrupted_pc(void* ucontext) {
    [[maybe_unused]] const auto& mc = static_cast<ucontext_t*>(ucontext)->uc_mcontext;
#if defined(__aarch64__)
    return static_cast<uintptr_t>(mc.pc);
#elif defined(__arm__)
    return static_cast<uintptr_t>(mc.arm_pc);
#elif defined(__x86_64__)
    return static_cast<uintptr_t>(mc.gregs[REG_RIP]);
#else
    return 0;
#endif
}

void on_capture_signal(int, siginfo_t*, void* ucontext) {
    const int saved_errno = errno;
    const uint32_t generation = s_requested.load(std::memory_order_acquire);
    if (generation != s_answered.load(std::memory_order_relaxed)) {
        Walk walk;
        if (const uintptr_t pc = interrupted_pc(ucontext)) {
            s_frames[walk.count++].store(pc, std::memory_order_relaxed);
        }
        _Unwind_Backtrace(on_frame, &walk);
        s_frame_count.store(walk.count, std::memory_order_relaxed);
        s_answered.store(generation, std::memory_order_release);
    }
    errno = saved_errno;
}

std::string name_frame(uintptr_t pc) {
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(pc), &info) == 0 || info.dli_fname == nullptr) {
        return fmt::format("0x{:x}", pc);
    }
    std::string file = info.dli_fname;
    if (const size_t slash = file.rfind('/'); slash != std::string::npos) {
        file.erase(0, slash + 1);
    }
    std::string frame =
        fmt::format("{}+0x{:x}", file, pc - reinterpret_cast<uintptr_t>(info.dli_fbase));
    if (info.dli_sname != nullptr) {
        frame += fmt::format(" ({})", info.dli_sname);
    }
    return frame;
}

} // namespace

std::vector<std::string> capture_stack(int tid) {
    static std::mutex s_one_at_a_time;
    std::lock_guard<std::mutex> lock(s_one_at_a_time);
    // vt_terminal.cpp owns SIGRTMIN and SIGRTMIN + 1.
    const int signal = SIGRTMIN + 4;
    struct sigaction action {};
    action.sa_sigaction = on_capture_signal;
    action.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&action.sa_mask);
    if (sigaction(signal, &action, nullptr) != 0) {
        return {};
    }

    const uint32_t generation = s_requested.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (syscall(SYS_tgkill, getpid(), tid, signal) != 0) {
        s_answered.store(generation, std::memory_order_release);
        return {};
    }
    constexpr int kPolls = 100;
    for (int i = 0; i < kPolls; ++i) {
        if (s_answered.load(std::memory_order_acquire) == generation) {
            std::vector<std::string> stack;
            const int count = s_frame_count.load(std::memory_order_relaxed);
            for (int f = 0; f < count; ++f) {
                stack.push_back(name_frame(s_frames[f].load(std::memory_order_relaxed)));
            }
            return stack;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return {};
}

#else

std::vector<std::string> capture_stack(int /*tid*/) {
    return {};
}

#endif

} // namespace helix::freeze_report
