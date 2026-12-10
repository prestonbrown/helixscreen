// SPDX-License-Identifier: GPL-3.0-or-later

// The service raises the descriptor limit to 65536, so a busy process can hand libhv a
// socket numbered past FD_SETSIZE. Every sync HTTP request connects through
// ConnectTimeout(), which must wait on such a socket without writing outside its stack.

// TEST_MIRROR_OK: the code under test is libhv as patched by patches/, linked into the app
#include "hv/hsocket.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

// Holds descriptors until the next one the process opens is numbered at least @p floor.
class FdFloor {
  public:
    explicit FdFloor(int floor) {
        REQUIRE(getrlimit(RLIMIT_NOFILE, &saved_) == 0);
        const rlim_t needed = static_cast<rlim_t>(floor) + 64;
        if (saved_.rlim_cur < needed) {
            // The test cannot reach the descriptor numbers it is about: fail, never skip.
            REQUIRE(saved_.rlim_max >= needed);
            rlimit raised = saved_;
            raised.rlim_cur = needed;
            REQUIRE(setrlimit(RLIMIT_NOFILE, &raised) == 0);
            restore_ = true;
        }
        int fd = -1;
        do {
            fd = dup(STDERR_FILENO);
            if (fd >= 0) {
                held_.push_back(fd);
            }
        } while (fd >= 0 && fd < floor - 1);
        REQUIRE(fd >= floor - 1);
    }
    ~FdFloor() {
        for (int fd : held_) {
            close(fd);
        }
        if (restore_) {
            setrlimit(RLIMIT_NOFILE, &saved_);
        }
    }

  private:
    rlimit saved_{};
    bool restore_ = false;
    std::vector<int> held_;
};

// A listener on 127.0.0.1 that accepts one connection.
class OneShotListener {
  public:
    OneShotListener() {
        listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(listen_fd_ >= 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        REQUIRE(bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        REQUIRE(listen(listen_fd_, 1) == 0);
        socklen_t len = sizeof(addr);
        REQUIRE(getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
        port_ = ntohs(addr.sin_port);
        thread_ = std::thread([this] { serve(); });
    }
    ~OneShotListener() {
        shutdown(listen_fd_, SHUT_RDWR);
        if (thread_.joinable()) {
            thread_.join();
        }
        close(listen_fd_);
    }
    int port() const {
        return port_;
    }

  private:
    void serve() {
        const int conn = accept(listen_fd_, nullptr, nullptr);
        if (conn >= 0) {
            close(conn);
        }
    }

    int listen_fd_ = -1;
    int port_ = 0;
    std::thread thread_;
};

} // namespace

TEST_CASE("libhv: ConnectTimeout returns a connected socket numbered past FD_SETSIZE",
          "[libhv][network][2283]") {
    OneShotListener server;
    // Far enough past FD_SETSIZE that a select() bitmap for it would run hundreds of
    // bytes beyond the fd_set it was given.
    FdFloor floor(FD_SETSIZE + 4096);

    const int fd = ConnectTimeout("127.0.0.1", server.port(), 2000);
    REQUIRE(fd >= FD_SETSIZE);
    // Connected: the peer address is readable.
    sockaddr_in peer{};
    socklen_t len = sizeof(peer);
    CHECK(getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &len) == 0);
    CHECK(ntohs(peer.sin_port) == server.port());
    close(fd);
}
