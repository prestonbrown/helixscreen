// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/printer_state.h"
#include "../../include/rpc_error_correlation.h"
#include "../../src/remote/unix_socket_transport.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/gcode_error_router_test_access.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/moonraker_request_tracker_test_access.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "gcode_error_router.h"
#include "hv/TcpClient.h"
#include "moonraker_request.h"
#include "moonraker_request_tracker.h"
#include "recovery_modal_presenter.h"

#include <arpa/inet.h>
#include <atomic>
#include <cstring>
#include <memory>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::UnixSocketTransport;
using namespace helix;

// Control-socket liveness detection and multi-instance discovery
//
// Unlinking the socket path unconditionally before binding, to clear a file
// left by an unclean exit, cannot tell a stale file from one a running instance
// is serving: a second instance would silently steal the path, the first would
// keep its listener open but become unreachable, and every later client would
// talk to the newest process instead.
//
// These cover the two functions that decide instead. Real AF_UNIX sockets are created
// on disk, because the entire distinction under test — live listener versus
// leftover file — is invisible to stat() and cannot be faked.

namespace {

/// Unique scratch directory for one test case.
class TempDir {
  public:
    explicit TempDir(const std::string& tag) {
        path_ = "/tmp/helix-sockdisc-" + tag + "-" + std::to_string(getpid());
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
    std::string file(const std::string& name) const {
        return path_ + "/" + name;
    }

  private:
    void rmdir_recursive() const {
        std::string cmd = "rm -rf '" + path_ + "'";
        // NOLINTNEXTLINE(cert-env33-c) — fixed, self-constructed path under /tmp
        if (system(cmd.c_str()) != 0) {
            // Best effort; the directory may simply not exist yet.
        }
    }
    std::string path_;
};

/// A real listening AF_UNIX socket, closed and unlinked on destruction.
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
        stop();
    }

    Listener(const Listener&) = delete;
    Listener& operator=(const Listener&) = delete;

    /// Close the listener but LEAVE the socket file behind — exactly the state an
    /// unclean exit leaves, and the case the old unconditional unlink existed for.
    void abandon() {
        if (fd_ >= 0) {
            close(fd_);
            fd_ = -1;
        }
    }

    const std::string& path() const {
        return path_;
    }

    void stop() {
        abandon();
        if (!path_.empty()) {
            unlink(path_.c_str());
            path_.clear();
        }
    }

  private:
    std::string path_;
    int fd_ = -1;
};

/// A pid that is certainly not running: fork a child, let it exit, reap it.
///
/// Picking an arbitrary large number instead would be a coin flip — that pid may
/// well be in use, which would silently invert the assertion.
pid_t reaped_pid() {
    pid_t pid = fork();
    if (pid == 0) {
        _exit(0);
    }
    REQUIRE(pid > 0);
    int status = 0;
    REQUIRE(waitpid(pid, &status, 0) == pid);
    return pid;
}

/// Path of an instance socket named for @p pid.
std::string sock_for_pid(const TempDir& dir, pid_t pid) {
    return dir.file("helixscreen-control-" + std::to_string(pid) + ".sock");
}

} // namespace

TEST_CASE("Socket sweep: spares a bound-but-not-yet-listening socket",
          "[remote][socket_discovery]") {
    // The reason the sweep keys on pid rather than a connect() probe. Between
    // bind() and listen() a connect() gets ECONNREFUSED, so a probe would call
    // this dead and unlink it — stranding an instance that is starting normally.
    TempDir dir("sweepbinding");
    const std::string path = sock_for_pid(dir, getpid());

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    REQUIRE(fd >= 0);
    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    REQUIRE(bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0);
    // Deliberately no listen() yet.
    REQUIRE_FALSE(UnixSocketTransport::path_is_live(path));

    REQUIRE(UnixSocketTransport::sweep_stale_instances(dir.path()) == 0);
    REQUIRE(access(path.c_str(), F_OK) == 0);

    close(fd);
    unlink(path.c_str());
}

TEST_CASE("Socket sweep: spares every name that carries no pid of ours",
          "[remote][socket_discovery]") {
    // The bare well-known path is settled by create_listener's liveness check; a token
    // we did not write is not ours to delete, however dead it looks.
    TempDir dir("sweepnonnumeric");
    const char* names[] = {"helixscreen-control.sock", "helixscreen-control-debug.sock",
                           "other-control-1234.sock", "helixscreen-control-1234.socket"};
    Listener bare(dir.file(names[0])), token(dir.file(names[1])), prefix(dir.file(names[2])),
        suffix(dir.file(names[3]));
    bare.abandon();
    token.abandon();
    prefix.abandon();
    suffix.abandon();

    REQUIRE(UnixSocketTransport::sweep_stale_instances(dir.path()) == 0);
    for (const char* name : names) {
        CAPTURE(name);
        CHECK(access(dir.file(name).c_str(), F_OK) == 0);
    }
}

TEST_CASE("Socket sweep: removes only the dead among several", "[remote][socket_discovery]") {
    TempDir dir("sweepmixed");
    const std::string dead_a = sock_for_pid(dir, reaped_pid());
    const std::string dead_b = sock_for_pid(dir, reaped_pid());
    const std::string alive = sock_for_pid(dir, getpid());

    Listener la(dead_a), lb(dead_b), lc(alive);
    la.abandon();
    lb.abandon();

    REQUIRE(UnixSocketTransport::sweep_stale_instances(dir.path()) == 2);
    REQUIRE(access(dead_a.c_str(), F_OK) != 0);
    REQUIRE(access(dead_b.c_str(), F_OK) != 0);
    REQUIRE(access(alive.c_str(), F_OK) == 0);

    // The survivor is still discoverable — the sweep left the listener untouched.
    auto found = UnixSocketTransport::discover_instances(dir.path());
    REQUIRE(found.size() == 1);
    REQUIRE(found[0] == alive);
}

// The bare well-known path is resolved separately: listing it would make one ordinary
// instance look ambiguous. Several live instances come back in a stable order.
TEST_CASE("Socket discovery: lists only the live pid-suffixed instances, sorted",
          "[remote][socket_discovery]") {
    TempDir dir("many");
    Listener c(dir.file("helixscreen-control-3333.sock"));
    Listener a(dir.file("helixscreen-control-1111.sock"));
    Listener stale(dir.file("helixscreen-control-2222.sock"));
    Listener bare(dir.file("helixscreen-control.sock"));
    Listener wrong_suffix(dir.file("helixscreen-control-4444.socket"));
    Listener wrong_prefix(dir.file("other-control-5555.sock"));
    stale.abandon(); // file remains, nothing serving it

    CHECK(UnixSocketTransport::discover_instances(dir.path()) ==
          std::vector<std::string>{a.path(), c.path()});
}

// Reconnect attempts must re-resolve the hostname.
//
// hv::TcpClient resolves remote_host into remote_addr exactly once, at
// open()/createsocket() time. Every auto-reconnect retry then goes through
// createsocket(sockaddr*) — the overload that never resolves — so a hostname
// whose IP changed during a network blip (router reboot re-lease, mesh
// roaming, mDNS re-announce) is dialed at its stale address forever. That is
// the reported Android failure: mid-print WiFi drop, app never reconnected
// until the tablet itself was restarted (a fresh process re-resolves).
//
// TcpClient::refresh_remote_addr() handles it: re-run the resolution before
// each dial attempt, keep the last known address when DNS cannot answer yet,
// and never break the retry chain.
//
// TEST_MIRROR_OK: exercises TcpClient::refresh_remote_addr(), which
//                 patches/libhv-tcpclient-reconnect-resilience.patch adds to the
//                 libhv submodule - there is no include/ or src/ header to include.

namespace {

bool is_loopback(const sockaddr_u& addr) {
    if (addr.sa.sa_family == AF_INET) {
        return (addr.sin.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    }
    if (addr.sa.sa_family == AF_INET6) {
        const auto& v6 = addr.sin6.sin6_addr;
        static constexpr unsigned char kV6Loopback[16] = {0, 0, 0, 0, 0, 0, 0, 0,
                                                          0, 0, 0, 0, 0, 0, 0, 1};
        return std::memcmp(&v6, kV6Loopback, 16) == 0;
    }
    return false;
}

} // namespace

TEST_CASE("TcpClient re-resolves the hostname for reconnect dials", "[libhv][reconnect][dns]") {
    hv::TcpClient client;
    client.remote_host = "localhost";
    client.remote_port = 7125;
    // The stale address left over from open(): wrong IP, wrong port.
    std::memset(&client.remote_addr, 0, sizeof(client.remote_addr));
    client.remote_addr.sin.sin_family = AF_INET;
    client.remote_addr.sin.sin_addr.s_addr = htonl(0x0a000001); // 10.0.0.1
    client.remote_addr.sin.sin_port = htons(1);

    REQUIRE(client.refresh_remote_addr());
    CHECK(is_loopback(client.remote_addr));
    CHECK(ntohs(client.remote_addr.sin.sin_port) == 7125);

    // DNS is down or the record gone: keep dialing the last known address.
    client.remote_host = "helix-nonexistent-host.invalid";
    CHECK_FALSE(client.refresh_remote_addr());
    CHECK(is_loopback(client.remote_addr));
    CHECK(ntohs(client.remote_addr.sin.sin_port) == 7125);

    hv::TcpClient unnamed;
    unnamed.remote_host = "";
    unnamed.remote_port = 7125;
    std::memset(&unnamed.remote_addr, 0, sizeof(unnamed.remote_addr));
    CHECK_FALSE(unnamed.refresh_remote_addr());
    CHECK(unnamed.remote_addr.sin.sin_port == 0);
}

// Cross-channel dedup must compare both sides in the SAME normalization.
//
// One Klipper rejection reaches the UI on two transport-distinct channels:
//
//   (a) the JSON-RPC error response to printer.gcode.script -> routed by
//       MoonrakerRequestTracker, which calls record_caller_handled() with the
//       Klipper-supplied `error.message` when the caller owns the error UI;
//   (b) the broadcast `!! <text>` line on the gcode-response stream -> routed
//       by GcodeErrorRouter, which asks was_recently_handled() before toasting.
//
// Channel (b) words what it recognizes through the error_wording table, which
// REPLACES the display text ("Must home axis first" reads as a cause and a fix).
// Channel (a) records the raw text. The dedup match is exact-string by design
// (see include/rpc_error_correlation.h -- substring would mask unrelated errors
// sharing a phrase), so a reworded message must dedup on its raw text or the
// user sees TWO toasts for one rejection on real hardware.
//
// These tests drive the REAL tracker and the REAL router -- not the mock's
// inline gcode_script() dispatch -- so they exercise the production comparison.
//
// The router's toast is observed through the notification event hook
// (tests/ui_test_utils.h), counting error notifications with a title: the
// router's toast always carries one.

namespace {

nlohmann::json make_error_response(uint64_t id, const std::string& message) {
    return nlohmann::json{{"id", id}, {"error", {{"code", -32000}, {"message", message}}}};
}

struct ChannelResult {
    int router_toasts = 0;
    int suppressions = 0;
    bool caller_cb_fired = false;
    /// Generic "Printer command '...' failed" RPC_ERROR events the tracker
    /// emitted — the OTHER user-visible surface. Counted so a test can pin that
    /// exactly one surface speaks per rejection, not zero and not two.
    int generic_toasts = 0;
};

/// Fixture wrapper: run_both_channels() needs LVGLTestFixture::process_lvgl()
/// to pump present_deferred_toast()'s 150ms re-check timer.
class CorrelationFixture : public LVGLTestFixture {
  protected:
    /// Drives one Klipper rejection through BOTH production channels in the order real
    /// hardware produces them for a gcode.script rejection, and counts BOTH
    /// user-visible surfaces.
    ChannelResult run_both_channels(const std::string& klipper_message,
                                    helix::rpc_error_policy::CallerIntent intent,
                                    bool with_error_cb) {
        rpc_error_correlation::clear_for_test();

        MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::VORON_24);
        PrinterState state;
        state.init_subjects(false);
        MoonrakerAPI api(mock, state);
        helix::ui::RecoveryModalPresenter presenter(nullptr);
        helix::GcodeErrorRouter router(&api, &mock, presenter);

        ChannelResult out;
        int error_notifications = 0;
        helix::ui::set_test_notification_event_hook(
            [&error_notifications](const helix::ui::NotificationEvent& e) {
                if (e.severity == ToastSeverity::ERROR && !e.title.empty()) {
                    ++error_notifications;
                }
            });
        {
            LogCapture log(512);

            MoonrakerRequestTracker tracker;
            PendingRequest req;
            req.id = 0;
            req.method = "printer.gcode.script";
            req.timeout_ms = 5000;
            req.intent = intent;
            req.timestamp = std::chrono::steady_clock::now();
            auto err_fired = std::make_shared<std::atomic<bool>>(false);
            if (with_error_cb) {
                req.error_callback = [err_fired](const MoonrakerError&) { err_fired->store(true); };
            }
            MoonrakerRequestTrackerTestAccess::inject_request(tracker, /*id=*/701, std::move(req));

            int generic = 0;
            tracker.route_response(
                make_error_response(701, klipper_message),
                [&generic](const MoonrakerEvent& evt) {
                    if (evt.type == MoonrakerEventType::RPC_ERROR) {
                        ++generic;
                    }
                },
                nullptr);
            out.caller_cb_fired = err_fired->load();
            out.generic_toasts = generic;

            GcodeErrorRouterTestAccess::process_line(router, "!! " + klipper_message);
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(400);
            helix::ui::UpdateQueue::instance().drain();

            out.router_toasts = error_notifications;
            out.suppressions = log.count_containing("Suppressing deferred `!!` toast") +
                               log.count_containing("Suppressing duplicate (RPC-handled)");
        }

        helix::ui::set_test_notification_event_hook(nullptr);
        mock.stop_temperature_simulation();
        rpc_error_correlation::clear_for_test();
        return out;
    }
};

} // namespace

TEST_CASE_METHOD(CorrelationFixture, "a caller that surfaces errors reports exactly once",
                 "[moonraker][tracker][dedup][errors]") {
    // The caller's own contextual toast is the single report: the generic fallback and
    // the `!!` copy both stay quiet (key69). The wording table rewords the first message
    // on the router side only, so only a raw-to-raw match pairs the two channels.
    for (const char* message :
         {"Must home axis first", "PRINT_START: chamber not at temperature"}) {
        CAPTURE(message);
        const auto r =
            run_both_channels(message,
                              helix::rpc_error_policy::CallerIntent{/*silent=*/false,
                                                                    /*surfaces_errors=*/true},
                              /*with_error_cb=*/true);

        INFO("router toasts: " << r.router_toasts << " suppressions: " << r.suppressions);
        CHECK(r.caller_cb_fired);
        CHECK(r.generic_toasts == 0);
        CHECK(r.router_toasts == 0);
        CHECK(r.suppressions >= 1);
    }
}

// The invariant: ONE Klipper rejection produces exactly ONE user-visible report.

TEST_CASE_METHOD(CorrelationFixture, "a silent log-only caller still reports exactly once",
                 "[moonraker][tracker][dedup][errors]") {
    // AmsSubscriptionBackend's shape: silent, error_cb logs only. The generic
    // fallback is opted out, so the `!!` router must be the one that speaks.
    auto r = run_both_channels("AFC_UNLOAD: lane not loaded",
                               helix::rpc_error_policy::CallerIntent{/*silent=*/true,
                                                                     /*surfaces_errors=*/
                                                                     false},
                               /*with_error_cb=*/true);

    INFO("generic: " << r.generic_toasts << " router: " << r.router_toasts);
    CHECK(r.generic_toasts == 0);
    CHECK(r.router_toasts == 1);
}
