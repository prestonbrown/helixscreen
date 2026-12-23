// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 356C LLC

#include "../lvgl_test_fixture.h"
#include "../test_helpers/scoped_env.h"
#include "input_settings_manager.h"
#include "lvgl/src/indev/lv_indev_private.h"
#include "remote_control_server.h"
#include "remote_pointer.h"
#include "src/remote/http_transport.h"
#include "src/remote/unix_socket_transport.h"
#include "widget_resolution.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::control_socket_dir;
using helix::decide_http_bind;
using helix::http_token_matches;
using helix::HttpBindDecision;
using helix::remote::RemotePointer;
using namespace std::chrono_literals;
using helix::ClientSocketResolution;
using helix::control_socket_search_dirs;
using helix::resolve_client_socket_path;
using helix::ScopedEnv;
using helix::well_known_socket_path;

// The HTTP transport's two gates: an address reachable from off-box does not
// come up without a token, and a configured token is demanded on every
// request. The request check is a pure function; the gates are driven against a
// real listener.

namespace {

// 32 hex chars, the shape `openssl rand -hex 16` produces.
constexpr const char* kToken = "9f2c41ab7e0d6835c1a4be97f30d5e62";

/// Parallel shards run concurrently, so each process needs its own port. The
/// band sits below the kernel's ephemeral range (32768+), where any outgoing
/// connection on the host can already hold a port,, and apart from
/// teardown_port()'s band.
int test_port() {
    return 20000 + static_cast<int>(getpid() % 5000);
}

std::string pong_handler(const std::string&) {
    return R"({"jsonrpc":"2.0","result":"pong","id":1})";
}

// TEST_MIRROR_OK: post() is a raw loopback socket client; it shares only its name with
// ingest_client post()
/// POST a JSON-RPC body to loopback and return the raw response ("" if the
/// port refuses the connection).
std::string post(int port, const std::string& authorization) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return "";
    }
    struct timeval tv;
    tv.tv_sec = 5;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        close(fd);
        return "";
    }

    const std::string body = R"({"jsonrpc":"2.0","method":"ping","id":1})";
    std::string req = "POST /rpc HTTP/1.1\r\nHost: 127.0.0.1\r\n";
    if (!authorization.empty()) {
        req += "Authorization: " + authorization + "\r\n";
    }
    req += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    if (write(fd, req.c_str(), req.size()) < 0) {
        close(fd);
        return "";
    }

    std::string response;
    char chunk[1024];
    ssize_t n;
    while ((n = read(fd, chunk, sizeof(chunk))) > 0) {
        response.append(chunk, static_cast<size_t>(n));
    }
    close(fd);
    return response;
}

} // namespace

TEST_CASE("http auth: anything else is rejected", "[remote][ctl][http]") {
    REQUIRE_FALSE(http_token_matches(kToken, ""));
    REQUIRE_FALSE(http_token_matches(kToken, "Bearer wrong"));
    // A correct token with no scheme is still not a bearer credential.
    REQUIRE_FALSE(http_token_matches(kToken, kToken));
    REQUIRE_FALSE(http_token_matches(kToken, std::string("Basic ") + kToken));
    // A prefix of the token must not pass.
    REQUIRE_FALSE(http_token_matches(kToken, "Bearer 9f2c41ab"));
}

TEST_CASE("http auth: an unconfigured token fails closed", "[remote][ctl][http]") {
    // serve_client() skips the check when no token is set; if it ever stops
    // skipping, an empty expectation must not match an empty header.
    REQUIRE_FALSE(http_token_matches("", ""));
    REQUIRE_FALSE(http_token_matches("", "Bearer "));
}

TEST_CASE("http transport: an off-box bind without a token never listens", "[remote][ctl][http]") {
    const int port = test_port();
    helix::HttpTransport transport("0.0.0.0", port, "");

    const bool started = transport.start(pong_handler);
    // A transport destroyed while its accept thread runs terminates the
    // process, so a regression here has to fail the assertion rather than
    // abort the binary and take the rest of the shard with it.
    if (started) {
        transport.stop();
    }
    REQUIRE_FALSE(started);
    // Nothing is listening, so even loopback cannot reach it.
    REQUIRE(post(port, "").empty());
}

TEST_CASE("http transport: an off-box bind with a token listens", "[remote][ctl][http]") {
    const int port = test_port();
    helix::HttpTransport transport("0.0.0.0", port, kToken);

    REQUIRE(transport.start(pong_handler));
    REQUIRE_THAT(post(port, std::string("Bearer ") + kToken),
                 Catch::Matchers::ContainsSubstring("pong"));
    transport.stop();
}

TEST_CASE("http transport: a configured token is demanded on every request",
          "[remote][ctl][http]") {
    const int port = test_port();
    // Loopback, which needs no token to bind - so the 401s below can only come
    // from the request check, not from the bind gate.
    helix::HttpTransport transport("127.0.0.1", port, kToken);
    REQUIRE(transport.start(pong_handler));

    SECTION("no Authorization header") {
        REQUIRE_THAT(post(port, ""), Catch::Matchers::ContainsSubstring("401"));
    }
    SECTION("wrong token") {
        REQUIRE_THAT(post(port, "Bearer deadbeefdeadbeefdeadbeef"),
                     Catch::Matchers::ContainsSubstring("401"));
    }
    SECTION("correct token") {
        REQUIRE_THAT(post(port, std::string("Bearer ") + kToken),
                     Catch::Matchers::ContainsSubstring("pong"));
    }

    transport.stop();
}

TEST_CASE("http transport: no token configured leaves loopback open", "[remote][ctl][http]") {
    const int port = test_port();
    helix::HttpTransport transport("127.0.0.1", port, "");

    REQUIRE(transport.start(pong_handler));
    REQUIRE_THAT(post(port, ""), Catch::Matchers::ContainsSubstring("pong"));
    transport.stop();
}

// The synthetic pointer lands under a LOGICAL point on a rotated display.
//
// LVGL rotates every pointer indev's reading from physical to logical
// (lv_display_rotate_point). A remote point is already logical: the screen
// server serves the upright image, and ctl names widget coordinates. So the
// pointer is fed the inverse rotation and LVGL's own rotation brings it back.

namespace {

/// Restores the shared test display's rotation however the test exits.
struct RotationScope {
    lv_display_t* disp;
    lv_display_rotation_t saved;
    RotationScope(lv_display_t* d, lv_display_rotation_t r)
        : disp(d), saved(lv_display_get_rotation(d)) {
        lv_display_set_rotation(disp, r);
    }
    ~RotationScope() {
        lv_display_set_rotation(disp, saved);
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "set_logical_state on a 90-degree display clicks the button under the point",
                 "[remote_pointer]") {
    lv_display_t* disp = lv_display_get_default();
    RotationScope scope(disp, LV_DISPLAY_ROTATION_90);

    lv_obj_t* btn = lv_button_create(lv_screen_active());
    lv_obj_set_pos(btn, 40, 40);
    lv_obj_set_size(btn, 60, 60);
    lv_obj_update_layout(btn);
    static std::atomic<int> clicks{0};
    clicks = 0;
    lv_obj_add_event_cb(btn, [](lv_event_t*) { clicks.fetch_add(1); }, LV_EVENT_CLICKED, nullptr);

    auto& ptr = RemotePointer::instance();
    REQUIRE(ptr.ensure_created());
    // The test harness runs only finite-repeat timers, so the indev read timer never
    // fires on its own: read every indev by hand, twice, as LVGL would.
    auto sample_twice = [&] {
        const uint64_t base = ptr.read_count();
        for (int pass = 0; pass < 2; ++pass) {
            for (lv_indev_t* i = lv_indev_get_next(nullptr); i; i = lv_indev_get_next(i)) {
                lv_indev_read(i);
            }
        }
        REQUIRE(ptr.read_count() >= base + 2);
    };
    ptr.set_logical_state(70, 70, true);
    sample_twice();
    ptr.set_logical_state(70, 70, false);
    sample_twice();
    CHECK(clicks.load() == 1);

    lv_obj_delete(btn);
}

TEST_CASE("wait_for_samples returns Stopped when keep_going flips", "[remote_pointer]") {
    auto& ptr = RemotePointer::instance();
    std::atomic<bool> go{true};
    std::thread stopper([&] {
        std::this_thread::sleep_for(20ms);
        go = false;
    });
    // Nothing samples the pointer here, so only keep_going can end the wait early.
    const auto start = std::chrono::steady_clock::now();
    auto r = ptr.wait_for_samples(ptr.read_count(), 5000ms, [&] { return go.load(); });
    stopper.join();
    CHECK(r == RemotePointer::WaitResult::Stopped);
    CHECK(std::chrono::steady_clock::now() - start < 2s);
}

// Which widget `helix-screen ctl <verb> <name>` lands on: the name walk (what it sees
// and where an unscoped search looks) and the pick among several matches (layer, then
// top-level ancestor index, then discovery order).

namespace {

/// Deletes exactly what the test parented onto the top layer, and nothing else.
/// LVGLTestFixture hands out a fresh screen per test but lv_layer_top() is
/// process-wide, so a leftover modal there sits above every later test's UI.
/// Cleaning the whole layer is not an option: safe_delete_deferred_raw()
/// reparents condemned subtrees there while their deletion is pending, so a
/// blanket clean would eat another test's in-flight teardown.
class TopLayerObjects {
  public:
    lv_obj_t* add(lv_obj_t* o) {
        owned_.push_back(o);
        return o;
    }
    ~TopLayerObjects() {
        for (lv_obj_t* o : owned_) {
            lv_obj_delete(o);
        }
    }

  private:
    std::vector<lv_obj_t*> owned_;
};

auto named(const std::string& wanted) {
    return [wanted](const char* name) { return wanted == name; };
}

lv_obj_t* named_child(lv_obj_t* parent, const char* name) {
    lv_obj_t* o = lv_obj_create(parent);
    lv_obj_set_name(o, name);
    return o;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "ctl layer: the top layer is frontmost only when it takes part",
                 "[remote][ctl][pick]") {
    TopLayerObjects top_layer;
    lv_obj_t* screen_child = lv_obj_create(lv_screen_active());

    // The toast stack's shape once its last toast has gone: visible, taking no input,
    // holding nothing.
    lv_obj_t* stack = top_layer.add(lv_obj_create(lv_layer_top()));
    lv_obj_set_clickable(stack, false);
    CHECK(helix::topmost_layer_root() == screen_child);

    lv_obj_create(stack); // holding a toast
    CHECK(helix::topmost_layer_root() == stack);

    // An empty modal backdrop that takes clicks.
    lv_obj_t* backdrop = top_layer.add(lv_obj_create(lv_layer_top()));
    lv_obj_set_clickable(backdrop, true);
    CHECK(helix::topmost_layer_root() == backdrop);
}

TEST_CASE_METHOD(LVGLTestFixture, "ctl search: hidden subtrees and the root itself are left out",
                 "[remote][ctl][search]") {
    lv_obj_t* root = named_child(lv_screen_active(), "target");
    lv_obj_t* shown = named_child(root, "target");
    lv_obj_t* hidden_parent = named_child(root, "wrapper");
    lv_obj_set_hidden(hidden_parent, true);
    lv_obj_t* inside_hidden = named_child(hidden_parent, "target");
    lv_obj_t* hidden_self = named_child(root, "target");
    lv_obj_set_hidden(hidden_self, true);

    std::vector<lv_obj_t*> visible;
    helix::collect_widgets(root, named("target"), visible);
    CHECK(visible == std::vector<lv_obj_t*>{shown});

    std::vector<lv_obj_t*> everything;
    helix::collect_widgets(root, named("target"), everything, /*include_hidden=*/true);
    CHECK(everything == std::vector<lv_obj_t*>{shown, inside_hidden, hidden_self});

    // An unnamed widget matches on the name LVGL crafts for it.
    lv_obj_t* anonymous = lv_obj_create(root);
    char crafted[128];
    lv_obj_get_name_resolved(anonymous, crafted, sizeof(crafted));
    REQUIRE(crafted[0] != '\0');
    std::vector<lv_obj_t*> found;
    helix::collect_widgets(root, named(crafted), found);
    CHECK(found == std::vector<lv_obj_t*>{anonymous});
}

TEST_CASE_METHOD(LVGLTestFixture, "ctl search: unscoped covers the screen then the top layer",
                 "[remote][ctl][search]") {
    TopLayerObjects top_layer;
    lv_obj_t* scope = lv_obj_create(lv_screen_active());
    lv_obj_t* inside = named_child(scope, "dual_target");
    lv_obj_t* in_modal = top_layer.add(named_child(lv_layer_top(), "dual_target"));

    // Screen first: the order is the discovery order topmost_visible() ties on.
    CHECK(helix::search_widgets(nullptr, named("dual_target")) ==
          std::vector<lv_obj_t*>{inside, in_modal});
    CHECK(helix::search_widgets(scope, named("dual_target")) == std::vector<lv_obj_t*>{inside});
}

// Destroying a remote-control transport that is still running.
//
// std::thread's destructor terminates the process when it holds a joinable
// thread, so a transport must shut its accept thread down on the way out
// rather than rely on every caller remembering to stop() first.

namespace {

/// Parallel shards run concurrently, so each process needs its own names. The
/// port band sits below the kernel's ephemeral range (32768+), where any outgoing
/// connection on the host can already hold a port,, and apart from
/// test_port()'s band.
int teardown_port() {
    return 25000 + static_cast<int>(getpid() % 5000);
}

std::string test_socket_path() {
    return "/tmp/helix-teardown-" + std::to_string(getpid()) + ".sock";
}

bool socket_file_exists(const std::string& path) {
    struct stat st {};
    return stat(path.c_str(), &st) == 0;
}

} // namespace

TEST_CASE("transport teardown: destroying a running listener frees its port",
          "[remote][ctl][http]") {
    const int port = teardown_port();
    {
        helix::HttpTransport transport("127.0.0.1", port, "");
        REQUIRE(transport.start(pong_handler));
    } // destroyed while running, with no stop() call

    // Rebinding proves the listener fd was closed and the accept thread joined.
    helix::HttpTransport again("127.0.0.1", port, "");
    REQUIRE(again.start(pong_handler));
    again.stop();
}

TEST_CASE("transport teardown: the subclass destructor still reaches on_stopped()",
          "[remote][ctl]") {
    // The base class can only join the thread - by the time it runs, the
    // derived object is gone and on_stopped() no longer dispatches. Unlinking
    // the socket file is UnixSocketTransport::on_stopped()'s job, so a leftover
    // file means the teardown happened one level too late.
    const std::string path = test_socket_path();
    unlink(path.c_str());

    {
        helix::UnixSocketTransport transport(path);
        REQUIRE(transport.start(pong_handler));
        REQUIRE(socket_file_exists(path));
    }

    REQUIRE_FALSE(socket_file_exists(path));
}

TEST_CASE("transport teardown: stop() before destruction stays idempotent", "[remote][ctl]") {
    const std::string path = test_socket_path();
    unlink(path.c_str());

    helix::UnixSocketTransport transport(path);
    REQUIRE(transport.start(pong_handler));
    transport.stop();
    REQUIRE_FALSE(socket_file_exists(path));
    // A second stop(), then the destructor's own teardown, must both no-op.
    transport.stop();
}

// Which directory holds the `helix-screen ctl` control socket.
//
// The shipped systemd unit sets ProtectSystem=strict and declares
// RuntimeDirectory=helixscreen, so /run/helixscreen is the only writable
// directory it has and /tmp is read-only. Resolving to /tmp there fails the
// bind on every systemd install (prestonbrown/helixscreen#1602), and the
// failure is non-fatal, so the app carries on looking healthy.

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

namespace {

// 32 hex chars - the shape `openssl rand -hex 16` produces.
constexpr const char* kStrong = "9f2c41ab7e0d6835c1a4be97f30d5e62";

} // namespace

TEST_CASE("http bind: the host and token decide whether a listener may come up",
          "[remote][ctl][http]") {
    using D = HttpBindDecision;
    struct Row {
        const char* host;
        const char* token;
        D verdict;
    };
    const Row rows[] = {
        // The whole 127/8 is loopback, not just .0.0.1.
        {"127.0.0.1", "", D::Allow},
        {"127.255.255.254", "", D::Allow},
        {"127.0.0.1", "hunter2", D::Allow},
        {"0.0.0.0", "", D::TokenRequired},
        {"192.168.1.50", "", D::TokenRequired},
        {"192.168.1.50", kStrong, D::Allow},
        {"0.0.0.0", "hunter2", D::TokenTooWeak},
        // 16 bytes is the floor.
        {"0.0.0.0", "0123456789abcde", D::TokenTooWeak},
        {"0.0.0.0", "0123456789abcdef", D::Allow},
        // create_listener() feeds the host to inet_pton, which resolves nothing.
        {"localhost", "", D::InvalidHost},
        {"", "", D::InvalidHost},
        {"999.1.1.1", "", D::InvalidHost},
        {"::1", kStrong, D::InvalidHost},
    };
    for (const auto& r : rows) {
        CAPTURE(r.host, r.token);
        CHECK(decide_http_bind(r.host, r.token) == r.verdict);
    }
}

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
