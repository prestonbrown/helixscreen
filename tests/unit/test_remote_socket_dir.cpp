// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Which directory holds the `helix-screen ctl` control socket.
//
// The shipped systemd unit sets ProtectSystem=strict and declares
// RuntimeDirectory=helixscreen, so /run/helixscreen is the only writable
// directory it has and /tmp is read-only. Resolving to /tmp there fails the
// bind on every systemd install (prestonbrown/helixscreen#1602), and the
// failure is non-fatal, so the app carries on looking healthy.

#include "../test_helpers/scoped_env.h"
#include "remote_control_server.h"
#include "src/remote/unix_socket_transport.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

using helix::ClientSocketResolution;
using helix::control_socket_dir;
using helix::control_socket_search_dirs;
using helix::resolve_client_socket_path;
using helix::ScopedEnv;
using helix::well_known_socket_path;

namespace {
/// Both knobs are process-global; every case sets both so none inherits one.
struct EnvSandbox {
    ScopedEnv runtime{"RUNTIME_DIRECTORY"};
    ScopedEnv xdg{"XDG_RUNTIME_DIR"};
};

/// Unique scratch directory for one test case.
class TempDir {
  public:
    explicit TempDir(const std::string& tag) {
        path_ = "/tmp/helix-clientsock-" + tag + "-" + std::to_string(getpid());
        rmdir_recursive();
        mkdir(path_.c_str(), 0700);
    }
    ~TempDir() {
        rmdir_recursive();
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    const std::string& path() const {
        return path_;
    }
    std::string well_known() const {
        return path_ + "/helixscreen-control.sock";
    }
    std::string instance(int pid) const {
        return path_ + "/helixscreen-control-" + std::to_string(pid) + ".sock";
    }

  private:
    void rmdir_recursive() const {
        std::string cmd = "rm -rf '" + path_ + "'";
        // NOLINTNEXTLINE(cert-env33-c) - fixed, self-constructed path under /tmp
        if (system(cmd.c_str()) != 0) {
            // Best effort; the directory may simply not exist yet.
        }
    }
    std::string path_;
};

/// A real listening AF_UNIX socket, closed and unlinked on destruction. What
/// `resolve_client_socket_path` calls "live" is answered only by a real
/// listener - stat() cannot tell a bound socket from a leftover file.
class Listener {
  public:
    explicit Listener(std::string path) : path_(std::move(path)) {
        fd_ = socket(AF_UNIX, SOCK_STREAM, 0);
        REQUIRE(fd_ >= 0);
        struct sockaddr_un addr {};
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, path_.c_str(), sizeof(addr.sun_path) - 1);
        REQUIRE(bind(fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0);
        REQUIRE(listen(fd_, 1) == 0);
    }
    ~Listener() {
        if (fd_ >= 0) {
            close(fd_);
        }
        unlink(path_.c_str());
    }

    Listener(const Listener&) = delete;
    Listener& operator=(const Listener&) = delete;

  private:
    std::string path_;
    int fd_ = -1;
};

} // namespace

TEST_CASE("control socket dir: RUNTIME_DIRECTORY, then XDG_RUNTIME_DIR, then /tmp",
          "[remote][ctl][socketdir]") {
    struct Row {
        const char* runtime; // nullptr: unset
        const char* xdg;
        const char* dir;
    };
    const Row rows[] = {
        {"/run/helixscreen", "/run/user/1000", "/run/helixscreen"},
        // systemd joins multiple RuntimeDirectory= entries with ':'.
        {"/run/helixscreen:/run/helixscreen-extra", nullptr, "/run/helixscreen"},
        {"", "/run/user/1000", "/run/user/1000"},
        {nullptr, "/run/user/1000", "/run/user/1000"},
        {nullptr, nullptr, "/tmp"},
    };
    EnvSandbox sandbox;
    for (const auto& r : rows) {
        CAPTURE(r.runtime ? r.runtime : "(unset)", r.xdg ? r.xdg : "(unset)");
        r.runtime ? setenv("RUNTIME_DIRECTORY", r.runtime, 1) : unsetenv("RUNTIME_DIRECTORY");
        r.xdg ? setenv("XDG_RUNTIME_DIR", r.xdg, 1) : unsetenv("XDG_RUNTIME_DIR");
        CHECK(control_socket_dir() == r.dir);
        CHECK(well_known_socket_path() == std::string(r.dir) + "/helixscreen-control.sock");
    }
}

TEST_CASE("resolve_socket_path: the server binds inside RUNTIME_DIRECTORY",
          "[remote][ctl][socketdir]") {
    EnvSandbox sandbox;
    // A directory that exists: resolve_socket_path() sweeps it for the sockets
    // of instances that died without teardown before it picks a path.
    const std::string dir = "/tmp/helix-rd-" + std::to_string(getpid());
    mkdir(dir.c_str(), 0700);
    setenv("RUNTIME_DIRECTORY", dir.c_str(), 1);
    unsetenv("XDG_RUNTIME_DIR");

    REQUIRE(helix::resolve_socket_path("") == dir + "/helixscreen-control.sock");
    // An explicit --remote-socket still outranks everything.
    REQUIRE(helix::resolve_socket_path("/tmp/explicit.sock") == "/tmp/explicit.sock");

    rmdir(dir.c_str());
}

// --- client-side search order --------------------------------------------

TEST_CASE("socket search: own directory first, the other contexts too, none twice",
          "[remote][ctl][socketdir]") {
    EnvSandbox sandbox;
    auto has = [](const auto& dirs, const char* dir) {
        return std::count(dirs.begin(), dirs.end(), dir);
    };
    // An ssh session: XDG is set, RUNTIME_DIRECTORY is not. The service it wants to
    // reach bound /run/helixscreen, so the search must go past the first directory.
    unsetenv("RUNTIME_DIRECTORY");
    setenv("XDG_RUNTIME_DIR", "/run/user/1000", 1);
    auto dirs = control_socket_search_dirs();
    CHECK(has(dirs, "/run/user/1000") == 1);
    CHECK(has(dirs, "/run/helixscreen") == 1);
    CHECK(has(dirs, "/tmp") == 1);

    setenv("RUNTIME_DIRECTORY", "/run/helixscreen", 1);
    dirs = control_socket_search_dirs();
    REQUIRE_FALSE(dirs.empty());
    CHECK(dirs.front() == "/run/helixscreen");

    // A systemd unit run by a logged-in user can name one place twice.
    setenv("RUNTIME_DIRECTORY", "/tmp", 1);
    setenv("XDG_RUNTIME_DIR", "/tmp", 1);
    CHECK(has(control_socket_search_dirs(), "/tmp") == 1);
}

// --- resolve_client_socket_path: what the client actually connects to -----
//
// This is the search remote_client.cpp's resolve_socket_path calls; it is
// exercised directly here because remote_client.o is excluded from the test
// link (see mk/tests.mk), so nothing else can reach it.

TEST_CASE("resolve_client_socket_path: one instance is picked, two equals are refused",
          "[remote][ctl][socketdir][slow]") {
    using S = ClientSocketResolution::Status;
    EnvSandbox sandbox;
    setenv("RUNTIME_DIRECTORY", "/run/helixscreen", 1);
    unsetenv("XDG_RUNTIME_DIR");
    TempDir a("search-a"), b("search-b");
    auto resolve = [&] { return resolve_client_socket_path({a.path(), b.path()}); };

    auto result = resolve();
    CHECK(result.status == S::NotRunning);
    CHECK(result.path == well_known_socket_path());
    CHECK(result.candidates.empty());

    // A pid-suffixed instance, with no well-known socket live.
    Listener instance(b.instance(getpid()));
    result = resolve();
    CHECK(result.status == S::Found);
    CHECK(result.path == b.instance(getpid()));

    // A well-known socket outranks it, though in another directory: the instance
    // only says its own directory's well-known name was taken.
    Listener well_known_a(a.well_known());
    result = resolve();
    CHECK(result.status == S::Found);
    CHECK(result.path == a.well_known());

    {
        // Two apps, each first in its own directory (#1602): refused, not preferred.
        Listener well_known_b(b.well_known());
        result = resolve();
        CHECK(result.status == S::Ambiguous);
        REQUIRE(result.candidates.size() == 2);
        CHECK(std::count(result.candidates.begin(), result.candidates.end(), a.well_known()) == 1);
        CHECK(std::count(result.candidates.begin(), result.candidates.end(), b.well_known()) == 1);
    }

    // Several pid-suffixed instances and no well-known socket.
    Listener second(b.instance(22222));
    result = resolve_client_socket_path({b.path()});
    CHECK(result.status == S::Ambiguous);
    CHECK(result.candidates.size() == 2);
}
