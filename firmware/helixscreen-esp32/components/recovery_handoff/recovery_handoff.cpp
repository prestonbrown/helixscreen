// SPDX-License-Identifier: GPL-3.0-or-later
#include "recovery_handoff.h"

#include "esp_log.h"
#include "esp_ota_ops.h"
#include "nvs.h"

#include <vector>

namespace helix::esp::handoff {

namespace {

const char* const kTag = "handoff";

constexpr char kNamespace[] = "recovery";
constexpr char kKeyChannel[] = "req_chan";
constexpr char kKeyVersion[] = "req_ver";
constexpr char kKeySha256[] = "req_sha";
constexpr char kKeySize[] = "req_size";
constexpr char kKeyDowngrade[] = "req_down";
constexpr char kKeyAttempts[] = "req_try";
constexpr char kKeySavedChannel[] = "channel";
constexpr char kKeyNote[] = "req_note";

bool s_write_failed = false;

// An erase of a key that is not there is no failure.
esp_err_t erased(esp_err_t err) {
    return err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
}

// Opens the namespace, runs @p change on it, commits, and logs and remembers a failure
// (write_failed()).
template <class Change> void write_nvs(const char* what, Change&& change) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = change(h);
        if (err == ESP_OK)
            err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) {
        s_write_failed = true;
        ESP_LOGE(kTag, "%s: %s", what, esp_err_to_name(err));
    }
}

} // namespace

bool write_failed() {
    return s_write_failed;
}

esp_err_t nvs_read_string(nvs_handle_t h, const char* key, std::string& out) {
    size_t len = 0;
    esp_err_t err = nvs_get_str(h, key, nullptr, &len);
    if (err != ESP_OK)
        return err;
    std::vector<char> buf(len);
    err = nvs_get_str(h, key, buf.data(), &len);
    if (err == ESP_OK)
        out.assign(buf.data());
    return err;
}

const esp_partition_t* recovery_partition() {
    return esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY,
                                    nullptr);
}

const esp_partition_t* app_partition() {
    return esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0,
                                    nullptr);
}

bool single_slot_layout() {
    return recovery_partition() && app_partition() &&
           !esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1,
                                     nullptr);
}

bool write_request(const Request& request) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "nvs_open: %s", esp_err_to_name(err));
        return false;
    }
    err = nvs_set_str(h, kKeyChannel, request.channel.c_str());
    if (err == ESP_OK)
        err = nvs_set_str(h, kKeyVersion, request.version.c_str());
    if (err == ESP_OK)
        err = nvs_set_str(h, kKeySha256, request.sha256.c_str());
    if (err == ESP_OK)
        err = nvs_set_u64(h, kKeySize, request.size);
    if (err == ESP_OK)
        err = nvs_set_u8(h, kKeyDowngrade, request.allow_downgrade ? 1 : 0);
    if (err == ESP_OK)
        err = nvs_set_str(h, kKeySavedChannel, request.channel.c_str());
    if (err == ESP_OK) {
        const esp_err_t erased = nvs_erase_key(h, kKeyAttempts);
        err = erased == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : erased;
    }
    if (err == ESP_OK)
        err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK)
        ESP_LOGE(kTag, "writing the install request: %s", esp_err_to_name(err));
    return err == ESP_OK;
}

std::optional<Request> read_request() {
    nvs_handle_t h;
    if (nvs_open(kNamespace, NVS_READONLY, &h) != ESP_OK)
        return std::nullopt;
    Request r;
    uint8_t down = 0;
    const bool ok = nvs_read_string(h, kKeyChannel, r.channel) == ESP_OK &&
                    nvs_read_string(h, kKeyVersion, r.version) == ESP_OK &&
                    nvs_read_string(h, kKeySha256, r.sha256) == ESP_OK && !r.sha256.empty() &&
                    nvs_get_u64(h, kKeySize, &r.size) == ESP_OK && r.size > 0;
    nvs_get_u8(h, kKeyDowngrade, &down);
    nvs_close(h);
    if (!ok)
        return std::nullopt;
    r.allow_downgrade = down != 0;
    return r;
}

void clear_request() {
    write_nvs("clearing the install request", [](nvs_handle_t h) {
        esp_err_t err = ESP_OK;
        for (const char* key :
             {kKeyChannel, kKeyVersion, kKeySha256, kKeySize, kKeyDowngrade, kKeyAttempts}) {
            const esp_err_t e = erased(nvs_erase_key(h, key));
            if (err == ESP_OK)
                err = e;
        }
        return err;
    });
}

void write_request_note(const std::string& note) {
    write_nvs("writing the request note",
              [&note](nvs_handle_t h) { return nvs_set_str(h, kKeyNote, note.c_str()); });
}

std::string read_request_note() {
    std::string note;
    nvs_handle_t h;
    if (nvs_open(kNamespace, NVS_READONLY, &h) == ESP_OK) {
        nvs_read_string(h, kKeyNote, note);
        nvs_close(h);
    }
    return note;
}

void clear_request_note() {
    write_nvs("clearing the request note",
              [](nvs_handle_t h) { return erased(nvs_erase_key(h, kKeyNote)); });
}

int request_attempts() {
    nvs_handle_t h;
    uint8_t n = 0;
    if (nvs_open(kNamespace, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, kKeyAttempts, &n);
        nvs_close(h);
    }
    return n;
}

void note_request_attempt() {
    const int n = request_attempts() + 1;
    write_nvs("counting a request attempt", [n](nvs_handle_t h) {
        return nvs_set_u8(h, kKeyAttempts, static_cast<uint8_t>(n > 255 ? 255 : n));
    });
}

std::string saved_channel() {
    nvs_handle_t h;
    std::string out;
    if (nvs_open(kNamespace, NVS_READONLY, &h) != ESP_OK)
        return out;
    nvs_read_string(h, kKeySavedChannel, out);
    nvs_close(h);
    return out;
}

bool select_recovery() {
    const esp_partition_t* recovery = recovery_partition();
    if (!recovery)
        return false;
    const esp_err_t err = esp_ota_set_boot_partition(recovery);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "esp_ota_set_boot_partition(%s): %s", recovery->label, esp_err_to_name(err));
        return false;
    }
    return true;
}

} // namespace helix::esp::handoff

extern "C" void recovery_handoff_clear_request(void) {
    helix::esp::handoff::clear_request();
}
