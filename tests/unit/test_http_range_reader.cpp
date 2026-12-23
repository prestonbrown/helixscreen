// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../src/api/moonraker_api_internal.h"
#include "../fake_moonraker_client.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/loopback_http_server.h"
#include "core/http_executor.h"
#include "http_range_reader.h"
#include "http_request_epoch.h"
#include "hv/requests.h"
#include "mock_http_file_server.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_error.h"
#include "moonraker_file_transfer_api.h"
#include "printer_state.h"
#include "timelapse_stream.h"

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <optional>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::http_range;
using namespace std::chrono_literals;

namespace {

std::string patterned(size_t n) {
    std::string s(n, '\0');
    for (size_t i = 0; i < n; ++i) {
        s[i] = static_cast<char>((i * 7 + i / 97) & 0xff);
    }
    return s;
}

/// A loopback server answering /v.mp4 from @c file by Range, with knobs for
/// the ways a real server departs from that.
struct RangeServer {
    test::LoopbackHttpServer http;
    std::string file = patterned(10000);
    std::mutex mutex;
    std::vector<std::string> ranges; ///< every Range header received
    bool ignore_range = false;
    size_t max_answer = 0;    ///< answer at most this many bytes per request; 0 = all asked
    int64_t shift_offset = 0; ///< answer a range this far from the one asked

    RangeServer() {
        http.service().GET("/v.mp4", [this](HttpRequest* req, HttpResponse* resp) {
            const std::string range = req->GetHeader("Range");
            std::lock_guard<std::mutex> lock(mutex);
            ranges.push_back(range);
            if (ignore_range) {
                resp->body = file;
                return 200;
            }
            const auto r = timelapse::parse_range_header(range, file.size());
            if (!r) {
                resp->SetHeader("Content-Range", "bytes */" + std::to_string(file.size()));
                return 416;
            }
            uint64_t first = r->first + static_cast<uint64_t>(shift_offset);
            uint64_t last = r->second;
            if (max_answer > 0 && last - first + 1 > max_answer) {
                last = first + max_answer - 1;
            }
            resp->SetHeader("Content-Range", "bytes " + std::to_string(first) + "-" +
                                                 std::to_string(last) + "/" +
                                                 std::to_string(file.size()));
            resp->body = file.substr(first, last - first + 1);
            return 206;
        });
        http.service().GET("/moved.mp4", [](HttpRequest*, HttpResponse* resp) {
            resp->SetHeader("Location", "/v.mp4");
            return 302;
        });
        REQUIRE(http.start());
    }

    std::vector<std::string> seen() {
        std::lock_guard<std::mutex> lock(mutex);
        return ranges;
    }
};

std::string read_string(HttpRangeReader& reader, uint64_t offset, size_t len,
                        RangeReadStatus& status) {
    std::string out(len, '\0');
    const auto r = reader.read_at(offset, reinterpret_cast<uint8_t*>(out.data()), len);
    status = r.status;
    out.resize(r.got);
    return out;
}

/// A raw TCP server that runs @c on_conn for every connection it accepts,
/// for the failures a well-formed HTTP server cannot produce.
class ScriptedServer {
  public:
    using Handler = std::function<void(int fd, int index)>;

    explicit ScriptedServer(Handler on_conn) : on_conn_(std::move(on_conn)) {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(addr);
        REQUIRE(::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        REQUIRE(::listen(listen_fd_, 8) == 0);
        REQUIRE(::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
        port_ = ntohs(addr.sin_port);
        thread_ = std::thread([this] {
            for (int index = 0; !stop_.load(); ++index) {
                pollfd p{listen_fd_, POLLIN, 0};
                if (::poll(&p, 1, 20) <= 0) {
                    --index;
                    continue;
                }
                const int fd = ::accept(listen_fd_, nullptr, nullptr);
                if (fd < 0) {
                    continue;
                }
                read_head(fd);
                on_conn_(fd, index);
                ::close(fd);
            }
        });
    }
    ~ScriptedServer() {
        stop_.store(true);
        thread_.join();
        ::close(listen_fd_);
    }
    std::string url() const {
        return "http://127.0.0.1:" + std::to_string(port_) + "/v.mp4";
    }
    bool stopping() const {
        return stop_.load();
    }

  private:
    static void read_head(int fd) {
        std::string head;
        char buf[512];
        while (head.find("\r\n\r\n") == std::string::npos) {
            pollfd p{fd, POLLIN, 0};
            if (::poll(&p, 1, 1000) <= 0) {
                return;
            }
            const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) {
                return;
            }
            head.append(buf, static_cast<size_t>(n));
        }
    }

    Handler on_conn_;
    int listen_fd_ = -1;
    int port_ = 0;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

void send_text(int fd, const std::string& s) {
    (void)::send(fd, s.data(), s.size(), MSG_NOSIGNAL);
}

} // namespace

// --- Response rules ---

TEST_CASE("Range reader: Content-Range parsing", "[http_range]") {
    const auto r = parse_content_range("bytes 100-199/1000");
    REQUIRE(r);
    CHECK(r->first == 100);
    CHECK(r->last == 199);
    CHECK(r->total == 1000);
    CHECK(parse_content_range(" Bytes 0-0/1 "));
    CHECK_FALSE(parse_content_range("bytes 0-99/*"));
    CHECK_FALSE(parse_content_range("bytes */1000"));
    CHECK_FALSE(parse_content_range("bytes 200-100/1000"));
    CHECK_FALSE(parse_content_range("bytes 0-1000/1000"));
    CHECK_FALSE(parse_content_range("bytes 0-99/1000x"));
    CHECK_FALSE(parse_content_range("items 0-99/1000"));
    CHECK_FALSE(parse_content_range("bytes 0-99/99999999999999999999999"));
    CHECK_FALSE(parse_content_range(""));
}

// --- Over a loopback server ---

TEST_CASE("Range reader: a read asks for exactly its bytes", "[http_range]") {
    RangeServer server;
    HttpRangeReader reader(server.http.url("/v.mp4"));
    RangeReadStatus status{};
    CHECK(read_string(reader, 1234, 500, status) == server.file.substr(1234, 500));
    CHECK(status == RangeReadStatus::Ok);
    CHECK(reader.size() == 10000);
    CHECK(server.seen() == std::vector<std::string>{"bytes=1234-1733"});

    // Near the end the read is clipped to the file; at the end it is End.
    CHECK(read_string(reader, 9900, 500, status) == server.file.substr(9900));
    CHECK(status == RangeReadStatus::Ok);
    CHECK(read_string(reader, 10000, 10, status).empty());
    CHECK(status == RangeReadStatus::End);
}

TEST_CASE("Range reader: a server answering less than asked is asked for the rest",
          "[http_range]") {
    RangeServer server;
    server.max_answer = 1000;
    HttpRangeReader reader(server.http.url("/v.mp4"));
    RangeReadStatus status{};
    CHECK(read_string(reader, 500, 2500, status) == server.file.substr(500, 2500));
    CHECK(status == RangeReadStatus::Ok);
    CHECK(server.seen() ==
          std::vector<std::string>{"bytes=500-2999", "bytes=1500-2999", "bytes=2500-2999"});
}

TEST_CASE("Range reader: a redirect is a failure, not a hop", "[http_range]") {
    RangeServer server;
    HttpRangeReader reader(server.http.url("/moved.mp4"));
    RangeReadStatus status{};
    (void)read_string(reader, 0, 10, status);
    CHECK(status == RangeReadStatus::Failed);
    CHECK(server.seen().empty());
}

TEST_CASE("Range reader: cancel ends a read the server has stopped answering", "[http_range]") {
    ScriptedServer* self = nullptr;
    ScriptedServer server([&](int fd, int) {
        send_text(fd, "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes 0-999/1000\r\n"
                      "Content-Length: 1000\r\n\r\n");
        while (!self->stopping()) {
            std::this_thread::sleep_for(5ms);
        }
    });
    self = &server;
    ReaderTimeouts quick;
    quick.slice_ms = 20;
    HttpRangeReader reader(server.url(), quick);
    std::atomic<int> status{-1};
    std::thread t([&] {
        uint8_t buf[1000];
        status.store(static_cast<int>(reader.read_at(0, buf, sizeof(buf)).status));
    });
    std::this_thread::sleep_for(20ms);
    const auto t0 = std::chrono::steady_clock::now();
    reader.cancel();
    t.join();
    // A receive slice, not the ten-second idle timeout.
    CHECK(std::chrono::steady_clock::now() - t0 < 500ms);
    CHECK(status.load() == static_cast<int>(RangeReadStatus::Cancelled));
}

using namespace moonraker_internal;

TEST_CASE("handle_http_response reports success or the error type for the status", "[api][http]") {
    using Type = MoonrakerErrorType;
    const struct {
        const char* name;
        int status; // 0: no response at all
        int expected;
        int also_expected; // nonzero: call the list overload with both
        std::optional<Type> error;
    } rows[] = {
        {"no response", 0, 200, 0, Type::CONNECTION_LOST},
        {"no response, list", 0, 200, 206, Type::CONNECTION_LOST},
        {"200", 200, 200, 0, std::nullopt},
        {"expected 201", 201, 201, 0, std::nullopt},
        {"200 of 200 or 206", 200, 200, 206, std::nullopt},
        {"206 of 200 or 206", 206, 200, 206, std::nullopt},
        {"404 of 200 or 206", 404, 200, 206, Type::FILE_NOT_FOUND},
        {"404", 404, 200, 0, Type::FILE_NOT_FOUND},
        {"401", 401, 200, 0, Type::PERMISSION_DENIED},
        {"403", 403, 200, 0, Type::PERMISSION_DENIED},
        {"500", 500, 200, 0, Type::UNKNOWN},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        std::shared_ptr<HttpResponse> resp;
        if (row.status != 0) {
            resp = std::make_shared<HttpResponse>();
            resp->status_code = static_cast<http_status>(row.status);
        }
        auto handle = [&](const MoonrakerAPI::ErrorCallback& cb) {
            return row.also_expected != 0
                       ? handle_http_response(resp, "test_method", cb,
                                              {row.expected, row.also_expected})
                       : handle_http_response(resp, "test_method", cb, row.expected);
        };
        std::optional<MoonrakerError> captured;
        const bool ok = handle([&](const MoonrakerError& e) { captured = e; });

        CHECK(ok == !row.error);
        REQUIRE(captured.has_value() == row.error.has_value());
        if (captured) {
            CHECK(captured->type == *row.error);
            CHECK(captured->method == "test_method");
            if (row.status != 0) {
                CHECK(captured->code == row.status);
            } else {
                CHECK(captured->message.find("No response") != std::string::npos);
            }
        }
        CHECK(handle(nullptr) == ok); // no callback is safe
    }
}

// A REST reply from the previous printer never lands as the current printer's data.

namespace {

struct Outcome {
    int successes = 0;
    int lost = 0;
};

/// Downloads mock.png while the single slow worker is held, runs `while_held`, then lets it go.
template <typename F> Outcome download_with_worker_held(F while_held) {
    helix::MockHttpFileServer server;
    REQUIRE(server.start());
    helix::test::FakeMoonrakerClient client;
    const std::string base = server.base_url();
    MoonrakerFileTransferAPI transfers(client, base);

    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
    helix::http::HttpExecutor::slow().submit([released] { released.wait(); });

    Outcome outcome;
    std::promise<void> done;
    transfers.download_file(
        "gcodes", "mock.png",
        [&](const std::string&) {
            ++outcome.successes;
            done.set_value();
        },
        [&](const MoonrakerError& err) {
            if (err.type == MoonrakerErrorType::CONNECTION_LOST) {
                ++outcome.lost;
            }
            done.set_value();
        });

    while_held();
    release.set_value();
    REQUIRE(done.get_future().wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    return outcome;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "HTTP epoch: a reply under the same printer lands",
                 "[http_epoch][multi-printer]") {
    const Outcome outcome = download_with_worker_held([] {});
    CHECK(outcome.successes == 1);
    CHECK(outcome.lost == 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "HTTP epoch: a reply that finishes after a switch is lost",
                 "[http_epoch][multi-printer]") {
    const Outcome outcome = download_with_worker_held([] { helix::http_epoch::advance(); });
    CHECK(outcome.successes == 0);
    CHECK(outcome.lost == 1);
}

TEST_CASE_METHOD(LVGLTestFixture, "HTTP epoch: only a new base URL starts a new epoch",
                 "[http_epoch][multi-printer]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    helix::PrinterState state;
    state.init_subjects(false);
    MoonrakerAPIMock api(client, state);

    api.set_http_base_url("http://10.0.0.1:7125");
    const uint64_t first = helix::http_epoch::current();

    api.set_http_base_url("http://10.0.0.1:7125");
    CHECK(helix::http_epoch::current() == first);

    api.set_http_base_url("http://10.0.0.2:7125");
    CHECK(helix::http_epoch::current() != first);
}
