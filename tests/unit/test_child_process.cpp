// SPDX-License-Identifier: GPL-3.0-or-later
#include "../test_helpers/scoped_env.h"
#include "system/child_process.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ChildWaitOutcome;
using helix::terminate_and_reap;
using namespace std::chrono_literals;

namespace {

/// Fork and exec /bin/sleep @p seconds. With @p ignore_term the child ignores
/// SIGTERM, a disposition that survives exec.
///
/// SIGTERM stays blocked across the fork: a child that has not reached exec
/// yet still carries Catch2's fatal-signal handler, which would report the
/// test's own SIGTERM as a crash and outlive the grace period.
pid_t spawn_sleep(const char* seconds, bool ignore_term = false) {
    sigset_t term, saved;
    sigemptyset(&term);
    sigaddset(&term, SIGTERM);
    ::sigprocmask(SIG_BLOCK, &term, &saved);
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::signal(SIGTERM, ignore_term ? SIG_IGN : SIG_DFL);
        ::sigprocmask(SIG_SETMASK, &saved, nullptr);
        ::execl("/bin/sleep", "sleep", seconds, static_cast<char*>(nullptr));
        _exit(127);
    }
    ::sigprocmask(SIG_SETMASK, &saved, nullptr);
    return pid;
}

pid_t spawn_exit(int code) {
    const pid_t pid = ::fork();
    if (pid == 0) {
        _exit(code);
    }
    return pid;
}

auto from_now(std::chrono::milliseconds ms) {
    return std::chrono::steady_clock::now() + ms;
}

} // namespace

TEST_CASE("terminate_and_reap ends the child when on_poll cancels", "[child_process]") {
    const pid_t pid = spawn_sleep("30");
    REQUIRE(pid > 0);
    int polls = 0;
    const auto r = terminate_and_reap(pid, from_now(30000ms), 10000ms, 5ms, [&] {
        ++polls;
        return polls < 3;
    });

    CHECK(r.outcome == ChildWaitOutcome::Cancelled);
    CHECK(r.reaped);
    CHECK_FALSE(r.killed);
    CHECK(WTERMSIG(r.status) == SIGTERM);
}

TEST_CASE("terminate_and_reap signals nothing once waitpid fails", "[child_process]") {
    // A pid this process already reaped: waitpid reports ECHILD, and the pid may
    // now name an unrelated process, so it must not be signalled.
    const pid_t pid = spawn_exit(0);
    REQUIRE(pid > 0);
    int status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);

    const auto r = terminate_and_reap(pid, from_now(0ms), 0ms, 1ms);
    CHECK(r.outcome == ChildWaitOutcome::WaitFailed);
    CHECK_FALSE(r.reaped);
    CHECK_FALSE(r.killed);
    CHECK(r.wait_errno == ECHILD);
    CHECK(r.exit_code() == -1);
}

// --- spawn_child ---

namespace {

/// Everything the child wrote to @p fd; closes it and reaps @p pid.
std::string drain_and_reap(int fd, pid_t pid) {
    std::string out;
    char buf[256];
    ssize_t n;
    while (pid > 0 && (n = ::read(fd, buf, sizeof(buf))) > 0) {
        out.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);
    if (pid > 0) {
        ::waitpid(pid, nullptr, 0);
    }
    return out;
}

/// Run @p argv through spawn_child with stdout on a pipe; its output, empty if it never
/// started. argv[0] is looked up on PATH unless @p envp is given: a PATH search runs on the
/// app's own environment. No assertions: a worker thread calls this.
std::string spawn_argv_and_read(const char* const* argv, char* const* envp = nullptr,
                                helix::ChildOptions options = {}) {
    int fds[2];
    if (::pipe(fds) != 0) {
        return {};
    }
    helix::ChildIo io;
    io.stdout_fd = fds[1];
    options.search_path = envp == nullptr;
    const pid_t pid = helix::spawn_child(argv[0], argv, envp, io, options);
    ::close(fds[1]);
    return drain_and_reap(fds[0], pid);
}

/// Run `sh -c @p script` through spawn_child; its output.
std::string spawn_and_read(const char* script) {
    const char* argv[] = {"sh", "-c", script, nullptr};
    return spawn_argv_and_read(argv);
}

std::string blocked_mask_line(const std::string& status_text) {
    const auto at = status_text.find("SigBlk:");
    if (at == std::string::npos) {
        return {};
    }
    return status_text.substr(at, status_text.find('\n', at) - at);
}

} // namespace

TEST_CASE("spawn_child closes every inherited fd above stderr", "[child_process]") {
    // A descriptor the app holds without CLOEXEC (a socket, say), numbered
    // above anything ls opens for itself.
    const int opened = ::open("/dev/null", O_RDONLY);
    REQUIRE(opened > 2);
    const int leaked = ::dup2(opened, 77);
    ::close(opened);
    REQUIRE(leaked == 77);
    const std::string fds = spawn_and_read("ls /proc/self/fd");
    ::close(leaked);
    // ls sees 0, 1, 2 and the directory it is listing, and nothing else.
    std::vector<std::string> names;
    size_t pos = 0;
    while (pos < fds.size()) {
        const auto end = fds.find('\n', pos);
        names.push_back(fds.substr(pos, end - pos));
        pos = end + 1;
    }
    CHECK(names.size() == 4);
    CHECK(std::find(names.begin(), names.end(), std::to_string(leaked)) == names.end());
}

TEST_CASE("spawn_child: a program that cannot be run exits 127", "[child_process]") {
    const char* argv[] = {"helix-no-such-program-xyz", nullptr};
    helix::ChildOptions options;
    options.search_path = true;
    const pid_t pid = helix::spawn_child(argv[0], argv, nullptr, {}, options);
    REQUIRE(pid > 0);
    int status = 0;
    ::waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 127);
}

TEST_CASE("spawn_child: die_with_parent ends the child with its spawning thread",
          "[child_process]") {
    pid_t child = -1;
    std::thread worker([&] {
        const char* argv[] = {"sleep", "30", nullptr};
        helix::ChildOptions options;
        options.search_path = true;
        options.die_with_parent = true;
        child = helix::spawn_child(argv[0], argv, nullptr, {}, options);
        // Long enough for the child to arm the signal; a thread that exits
        // first is a process-death race the child checks with getppid().
        std::this_thread::sleep_for(300ms);
    });
    worker.join();
    REQUIRE(child > 0);
    int status = 0;
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    pid_t got = 0;
    while (got == 0 && std::chrono::steady_clock::now() < deadline) {
        got = ::waitpid(child, &status, WNOHANG);
        std::this_thread::sleep_for(10ms);
    }
    if (got == 0) {
        ::kill(child, SIGKILL);
        ::waitpid(child, &status, 0);
    }
    CHECK(got == child);
    CHECK(WIFSIGNALED(status));
    CHECK(WTERMSIG(status) == SIGKILL);
}

TEST_CASE("spawn_child: new_session starts the child in a session of its own", "[child_process]") {
    const char* argv[] = {"sleep", "5", nullptr};
    for (const bool new_session : {false, true}) {
        helix::ChildOptions options;
        options.search_path = true;
        options.new_session = new_session;
        const pid_t pid = helix::spawn_child(argv[0], argv, nullptr, {}, options);
        REQUIRE(pid > 0);
        // setsid() runs before exec, so the session id is settled once the
        // child runs the program; wait for that rather than racing it.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        std::string comm;
        while (comm != "sleep\n" && std::chrono::steady_clock::now() < deadline) {
            std::ifstream in("/proc/" + std::to_string(pid) + "/comm");
            std::getline(in, comm);
            comm += "\n";
        }
        const pid_t session = ::getsid(pid);
        ::kill(pid, SIGKILL);
        ::waitpid(pid, nullptr, 0);
        INFO("new_session " << new_session);
        CHECK((session == pid) == new_session);
    }
}

TEST_CASE("ChildEnvironment finds a program only on the child's own PATH", "[child_process]") {
    namespace fs = std::filesystem;
    const fs::path dir =
        fs::temp_directory_path() / ("helix-find-program-" + std::to_string(getpid()));
    fs::create_directories(dir / "bin");
    const fs::path tool = dir / "bin" / "helix-find-program-tool";
    { std::ofstream(tool) << "#!/bin/sh\n"; }
    fs::permissions(tool, fs::perms::owner_all);
    const fs::path cwd = fs::current_path();
    REQUIRE(::chdir((dir / "bin").c_str()) == 0);

    helix::ChildEnvironment env;
    // No PATH: the default one, never the working directory.
    env.ensure_path();
    CHECK(std::string(env.get("PATH")) == helix::kDefaultChildPath);
    CHECK(env.find_program("helix-find-program-tool").empty());
    env.set("PATH", "/nonexistent:" + (dir / "bin").string());
    CHECK(env.find_program("helix-find-program-tool") == tool.string());
    // A set PATH is left alone.
    env.ensure_path();
    CHECK(std::string(env.get("PATH")) == "/nonexistent:" + (dir / "bin").string());

    REQUIRE(::chdir(cwd.c_str()) == 0);
    fs::remove_all(dir);
}

TEST_CASE("ChildEnvironment snapshots stay whole while another thread changes the environment",
          "[child_process][threading]") {
    // The timezone path rewrites TZ at runtime, and each new variable can make libc
    // move environ to a new array and free the old one. A snapshot on another thread
    // must never copy from the freed one.
    helix::ScopedEnv tz("TZ");
    helix::ScopedEnv kept("HELIX_ENV_RACE_KEPT", "1");
    constexpr int kChanges = 400;
    std::atomic<bool> reading{false};
    std::atomic<bool> done{false};
    std::thread writer([&] {
        // The changes only race the snapshots if the reader is already copying.
        while (!reading.load()) {
            std::this_thread::yield();
        }
        for (int i = 0; i < kChanges; ++i) {
            helix::set_process_env("TZ", (i % 2) != 0 ? "UTC0" : nullptr);
            const std::string grow = "HELIX_ENV_RACE_GROW_" + std::to_string(i);
            helix::set_process_env(grow.c_str(), "x");
        }
        done.store(true);
    });
    int snapshots = 0;
    int whole = 0;
    do {
        const auto env = helix::ChildEnvironment::snapshot();
        const char* value = env.get("HELIX_ENV_RACE_KEPT");
        whole += (value != nullptr && std::string(value) == "1") ? 1 : 0;
        ++snapshots;
        reading.store(true);
    } while (!done.load());
    writer.join();
    for (int i = 0; i < kChanges; ++i) {
        helix::set_process_env(("HELIX_ENV_RACE_GROW_" + std::to_string(i)).c_str(), nullptr);
    }
    REQUIRE(snapshots > 0);
    CHECK(whole == snapshots);
}
