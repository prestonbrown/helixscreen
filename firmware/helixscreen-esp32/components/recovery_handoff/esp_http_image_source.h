// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// A streaming plain-HTTP GET for helix::ota::apply_image(): the app image an update installs
// and the asset image a recovery fetches. Never buffers the body; the caller's chunk buffer is
// the only copy.

#include "esp_http_client.h"
#include "esp_timer.h"
#include "system/ota_update.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <strings.h>

namespace helix::esp {

inline constexpr int kImageGetTimeoutMs = 15000;
// One read waits this long; a body that delivers nothing for kImageStallMs fails.
inline constexpr int kImageReadTimeoutMs = 5000;
inline constexpr int64_t kImageStallMs = 20000;
// An ETag is copied and sent back in If-Range; a longer one is ignored and the resume goes
// unguarded.
inline constexpr std::size_t kMaxEtagBytes = 128;

class EspHttpSource final : public helix::ota::ImageSource {
  public:
    ~EspHttpSource() override {
        if (client_) {
            esp_http_client_close(client_);
            esp_http_client_cleanup(client_);
        }
    }

    bool open(const std::string& url, std::int64_t& content_length, std::string& error) override {
        etag_.clear();
        return start(url, 0, content_length, error);
    }

    /// Resumes with a Range request, guarded by If-Range on the first response's ETag so a file
    /// replaced in between comes back whole (200) and not stitched. Without an ETag the guard is
    /// the caller's signature check.
    bool reopen(const std::string& url, std::uint64_t offset, std::int64_t& total,
                std::uint64_t& from, std::string& error) override {
        if (!start(url, offset, total, error))
            return false;
        from = status_ == 206 ? offset : 0;
        return true;
    }

    int read(std::uint8_t* buf, std::size_t len) override {
        const int64_t start = esp_timer_get_time() / 1000;
        while (true) {
            const int n =
                esp_http_client_read(client_, reinterpret_cast<char*>(buf), static_cast<int>(len));
            if (n >= 0)
                return n;
            if (n != -ESP_ERR_HTTP_EAGAIN || esp_timer_get_time() / 1000 - start > kImageStallMs)
                return -1;
        }
    }

    /// The response's HTTP status, or 0 when no response came.
    int status() const {
        return status_;
    }

  private:
    static esp_err_t on_header(esp_http_client_event_t* evt) {
        auto* self = static_cast<EspHttpSource*>(evt->user_data);
        if (evt->event_id != HTTP_EVENT_ON_HEADER || !self)
            return ESP_OK;
        if (strcasecmp(evt->header_key, "ETag") == 0 && self->etag_.empty() &&
            strlen(evt->header_value) <= kMaxEtagBytes)
            self->etag_ = evt->header_value;
        else if (strcasecmp(evt->header_key, "Content-Range") == 0) {
            const char* slash = strchr(evt->header_value, '/');
            self->range_total_ = slash ? std::strtoll(slash + 1, nullptr, 10) : -1;
        }
        return ESP_OK;
    }

    bool start(const std::string& url, std::uint64_t offset, std::int64_t& content_length,
               std::string& error) {
        if (client_) {
            esp_http_client_close(client_);
            esp_http_client_cleanup(client_);
            client_ = nullptr;
        }
        range_total_ = -1;
        status_ = 0;
        esp_http_client_config_t config = {};
        config.url = url.c_str();
        config.timeout_ms = kImageGetTimeoutMs;
        config.method = HTTP_METHOD_GET;
        config.event_handler = &on_header;
        config.user_data = this;
        client_ = esp_http_client_init(&config);
        if (!client_) {
            error = "esp_http_client_init failed";
            return false;
        }
        if (offset > 0) {
            const std::string range = "bytes=" + std::to_string(offset) + "-";
            esp_http_client_set_header(client_, "Range", range.c_str());
            if (!etag_.empty())
                esp_http_client_set_header(client_, "If-Range", etag_.c_str());
        }
        const esp_err_t err = esp_http_client_open(client_, 0);
        if (err != ESP_OK) {
            error = std::string("esp_http_client_open: ") + esp_err_to_name(err);
            return false;
        }
        const int64_t length = esp_http_client_fetch_headers(client_);
        const int status = esp_http_client_get_status_code(client_);
        status_ = status;
        if (status != 200 && !(offset > 0 && status == 206)) {
            error = "HTTP " + std::to_string(status);
            return false;
        }
        if (esp_http_client_is_chunked_response(client_)) {
            content_length = -1;
        } else if (length < 0) {
            error = "no response headers";
            return false;
        } else if (status == 206) {
            // A resumed body's own length is the rest; the file's is the Content-Range total.
            if (range_total_ < 0 || length != range_total_ - static_cast<int64_t>(offset)) {
                error = "bad Content-Range";
                return false;
            }
            content_length = range_total_;
        } else {
            content_length = length;
        }
        esp_http_client_set_timeout_ms(client_, kImageReadTimeoutMs);
        return true;
    }

    esp_http_client_handle_t client_ = nullptr;
    int status_ = 0;
    std::string etag_;
    int64_t range_total_ = -1;
};

} // namespace helix::esp
