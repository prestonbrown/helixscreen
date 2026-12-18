// SPDX-License-Identifier: GPL-3.0-or-later
#include "recovery_install.h"

#include "esp_heap_caps.h"
#include "esp_http_image_source.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "nvs.h"
#include "recovery_handoff.h"
#include "sdkconfig.h"
#include "system/release_signature.h"
#include "system/sha256_util.h"
#include "trusted_release_keys.h"

#include <algorithm>
#include <memory>
#include <vector>

namespace helix::recovery_install {

namespace {

const char* const kTag = "recovery_install";

using esp::handoff::kBoardKey;
using esp::handoff::kImageKey;
constexpr std::size_t kChunkBytes = 4096;
// A manifest is parsed in internal RAM: its text, a JSON tree about as large again, and slack.
// A read that would leave less than this much free per byte, plus kHeapFloor, is refused before
// it starts, so a large reply from the network cannot exhaust the heap.
constexpr std::size_t kParseBytesPerByte = 3;
constexpr std::size_t kHeapFloor = 32 * 1024;

constexpr char kNamespace[] = "recovery";
constexpr char kKeyInstalled[] = "installed";
constexpr char kKeyGood[] = "good";
constexpr char kKeyRetryVersion[] = "retry_ver";
constexpr char kKeyRetries[] = "retries";
constexpr char kKeyWritten[] = "written";
constexpr char kKeyGoodFailures[] = "good_fail";

bool fetch_small(const std::string& url, std::size_t cap, std::string& body, std::string& error) {
    esp::EspHttpSource source;
    std::int64_t length = -1;
    if (!source.open(url, length, error))
        return false;
    // The mirror always declares a length; reading an undeclared one could not be sized first.
    if (length < 0) {
        error = url + " declared no length";
        return false;
    }
    if (length > static_cast<std::int64_t>(cap)) {
        error = url + " is larger than " + std::to_string(cap) + " bytes";
        return false;
    }
    const std::size_t want = static_cast<std::size_t>(length);
    if (heap_caps_get_free_size(MALLOC_CAP_8BIT) < want * kParseBytesPerByte + kHeapFloor ||
        heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) <= want) {
        error = "not enough memory to read " + url;
        return false;
    }
    body.clear();
    body.reserve(want);
    char buf[1024];
    while (true) {
        const int n = source.read(reinterpret_cast<std::uint8_t*>(buf), sizeof(buf));
        if (n < 0) {
            error = "reading " + url + " failed";
            return false;
        }
        if (n == 0)
            return true;
        if (body.size() + static_cast<std::size_t>(n) > want) {
            error = url + " is longer than " + std::to_string(want) + " bytes";
            return false;
        }
        body.append(buf, static_cast<std::size_t>(n));
    }
}

void set_flag(const char* key, bool on) {
    nvs_handle_t h;
    if (nvs_open(kNamespace, NVS_READWRITE, &h) != ESP_OK)
        return;
    if (on)
        nvs_set_u8(h, key, 1);
    else
        nvs_erase_key(h, key);
    nvs_commit(h);
    nvs_close(h);
}

uint8_t read_u8(const char* key) {
    nvs_handle_t h;
    uint8_t n = 0;
    if (nvs_open(kNamespace, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, key, &n);
        nvs_close(h);
    }
    return n;
}

void write_u8(const char* key, int n) {
    nvs_handle_t h;
    if (nvs_open(kNamespace, NVS_READWRITE, &h) != ESP_OK)
        return;
    nvs_set_u8(h, key, static_cast<uint8_t>(n > 255 ? 255 : n));
    nvs_commit(h);
    nvs_close(h);
}

class AppSlot final : public ota::SlotWriter {
  public:
    explicit AppSlot(const esp_partition_t* partition) : partition_(partition) {}
    ~AppSlot() override {
        abort();
    }

    bool begin(std::uint64_t image_size, std::string& error) override {
        if (image_size > partition_->size) {
            error = "the image is larger than " + std::string(partition_->label);
            return false;
        }
        const esp_err_t err = esp_ota_begin(partition_, OTA_WITH_SEQUENTIAL_WRITES, &handle_);
        if (err != ESP_OK) {
            error = std::string("esp_ota_begin: ") + esp_err_to_name(err);
            return false;
        }
        open_ = true;
        return true;
    }

    bool write(const std::uint8_t* data, std::size_t len, std::string& error) override {
        const esp_err_t err = esp_ota_write(handle_, data, len);
        if (err != ESP_OK) {
            error = std::string("esp_ota_write: ") + esp_err_to_name(err);
            return false;
        }
        return true;
    }

    bool finish(std::string& error) override {
        open_ = false;
        const esp_err_t err = esp_ota_end(handle_);
        if (err != ESP_OK) {
            error = std::string("esp_ota_end: ") + esp_err_to_name(err);
            return false;
        }
        // ota_0 holds a whole image again, one that hashed right and verifies.
        set_flag(kKeyWritten, false);
        return true;
    }

    void abort() override {
        if (open_) {
            esp_ota_abort(handle_);
            open_ = false;
        }
    }

    bool activate(std::string& error) override {
        if (!select_app()) {
            error = "could not select the app slot";
            return false;
        }
        return true;
    }

  private:
    const esp_partition_t* partition_;
    esp_ota_handle_t handle_ = 0;
    bool open_ = false;
};

bool read_string(const char* key, std::string& out) {
    nvs_handle_t h;
    if (nvs_open(kNamespace, NVS_READONLY, &h) != ESP_OK)
        return false;
    const bool ok = esp::handoff::nvs_read_string(h, key, out) == ESP_OK && !out.empty();
    nvs_close(h);
    return ok;
}

void write_string(const char* key, const std::string& value) {
    nvs_handle_t h;
    if (nvs_open(kNamespace, NVS_READWRITE, &h) != ESP_OK)
        return;
    if (nvs_set_str(h, key, value.c_str()) == ESP_OK)
        nvs_commit(h);
    nvs_close(h);
}

std::optional<recovery::InstallRecord> read_record(const char* key) {
    std::string text;
    if (!read_string(key, text))
        return std::nullopt;
    return recovery::decode_record(text);
}

} // namespace

std::optional<ota::Selection> select_from_channel(const std::string& channel,
                                                  const std::string& installed_version,
                                                  ota::DowngradePolicy policy, std::string& error) {
    const esp_partition_t* slot = esp::handoff::app_partition();
    if (!slot) {
        error = "the flash has no app slot";
        return std::nullopt;
    }
    const std::string url = ota::channel_manifest_url(CONFIG_HELIX_OTA_MIRROR_URL, channel);
    std::string manifest, signature;
    if (!fetch_small(url, ota::kMaxRecoveryManifestBytes, manifest, error) ||
        !fetch_small(url + ".minisig", ota::kMaxSignatureBytes, signature, error)) {
        return std::nullopt;
    }
    const ota::Selection sel =
        ota::select_release(manifest, signature, channel, esp::trusted_release_keys(),
                            installed_version, kBoardKey, slot->size, policy, kImageKey);
    if (sel.verdict != ota::Verdict::Available) {
        error = channel + ": " + ota::describe(sel.verdict);
        if (sel.verdict == ota::Verdict::BadSignature)
            error += std::string(" (") + release_signature::describe(sel.signature) + ")";
    }
    return sel;
}

bool install(const ota::Release& release, const std::function<void(int)>& progress,
             std::string& error) {
    const esp_partition_t* slot = esp::handoff::app_partition();
    if (!slot) {
        error = "the flash has no app slot";
        return false;
    }
    const std::string url =
        ota::mirror_image_url(CONFIG_HELIX_OTA_MIRROR_URL, release, release.app);
    ESP_LOGI(kTag, "installing %s from %s (%llu bytes)", release.version.c_str(), url.c_str(),
             static_cast<unsigned long long>(release.app.size));
    std::unique_ptr<std::uint8_t[]> buf(new std::uint8_t[kChunkBytes]);
    // The record goes in before the slot is selected: a cut after the selection boots the new app,
    // and recovery must then know which release that is.
    recovery::InstallRecord record;
    record.version = release.version;
    record.tag = release.tag;
    record.image = release.app;
    const ota::ApplyOptions options = [&] {
        ota::ApplyOptions o;
        o.require_declared_length = true;
        // From the first erase until finish() the app in ota_0 is not the one that was there.
        o.before_begin = [] { set_flag(kKeyWritten, true); };
        return o;
    }();
    esp::EspHttpSource source;
    AppSlot writer(slot);
    int last = -1;
    const ota::ProgressFn on_progress = [&](std::uint64_t done, std::uint64_t total) {
        const int pct = static_cast<int>(done * 100 / total);
        if (pct != last) {
            last = pct;
            progress(pct);
        }
    };
    write_string(kKeyInstalled, recovery::encode_record(record));
    const ota::ApplyResult result = ota::apply_image(release.app, url, source, writer, buf.get(),
                                                     kChunkBytes, on_progress, options, error);
    if (result != ota::ApplyResult::Activated) {
        error = ota::describe(result) + (error.empty() ? "" : ": " + error);
        return false;
    }
    return true;
}

bool select_app() {
    const esp_partition_t* recovery = esp::handoff::recovery_partition();
    const esp_partition_t* app = esp::handoff::app_partition();
    if (!recovery || !app)
        return false;
    // Selecting factory erases otadata; ota_0 is then its only entry, and an abort or an invalid
    // mark has no other slot to fall back to but recovery.
    esp_err_t err = esp_ota_set_boot_partition(recovery);
    if (err == ESP_OK)
        err = esp_ota_set_boot_partition(app);
    if (err != ESP_OK)
        ESP_LOGE(kTag, "selecting %s: %s", app->label, esp_err_to_name(err));
    return err == ESP_OK;
}

std::optional<recovery::InstallRecord> installed_record() {
    return read_record(kKeyInstalled);
}

std::optional<recovery::InstallRecord> good_record() {
    return read_record(kKeyGood);
}

void promote_installed() {
    std::string text;
    if (read_string(kKeyInstalled, text)) {
        write_string(kKeyGood, text);
        write_u8(kKeyGoodFailures, 0);
    }
}

bool record_running(const std::string& running_version) {
    const esp_partition_t* app = esp::handoff::app_partition();
    if (!app)
        return false;
    const esp_partition_pos_t pos = {app->address, app->size};
    esp_image_metadata_t data = {};
    if (esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &pos, &data) != ESP_OK)
        return false;
    Sha256Hasher hasher;
    std::unique_ptr<std::uint8_t[]> buf(new std::uint8_t[kChunkBytes]);
    for (std::uint32_t off = 0; off < data.image_len;) {
        const std::uint32_t n = std::min<std::uint32_t>(kChunkBytes, data.image_len - off);
        if (esp_partition_read(app, off, buf.get(), n) != ESP_OK)
            return false;
        hasher.update(buf.get(), n);
        off += n;
    }
    const auto record =
        recovery::record_for_running(running_version, hasher.hex_digest(), data.image_len);
    if (!record)
        return false;
    ESP_LOGI(kTag, "recorded the running app %s (%lu bytes) as the last good release",
             record->version.c_str(), static_cast<unsigned long>(data.image_len));
    write_string(kKeyGood, recovery::encode_record(*record));
    write_u8(kKeyGoodFailures, 0);
    return true;
}

int good_failures() {
    return read_u8(kKeyGoodFailures);
}

void note_good_failure() {
    write_u8(kKeyGoodFailures, good_failures() + 1);
}

bool slot_written() {
    return read_u8(kKeyWritten) != 0;
}

int retries_for(const std::string& version) {
    std::string v;
    if (!read_string(kKeyRetryVersion, v) || !recovery::same_version(v, version))
        return 0;
    return read_u8(kKeyRetries);
}

void note_retry(const std::string& version) {
    const int n = retries_for(version) + 1;
    write_string(kKeyRetryVersion, version);
    write_u8(kKeyRetries, n);
}

void clear_retries() {
    nvs_handle_t h;
    if (nvs_open(kNamespace, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, kKeyRetryVersion);
        nvs_erase_key(h, kKeyRetries);
        nvs_commit(h);
        nvs_close(h);
    }
}

} // namespace helix::recovery_install
