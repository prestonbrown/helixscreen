// SPDX-License-Identifier: GPL-3.0-or-later
#include "lock_manager.h"

#include "config.h"
#include "core/secret_compare.h"
#include "static_subject_registry.h"
#include "subject_managed_panel.h"
#include "system/sha256_util.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <lvgl.h>
#include <optional>

// The ESP32 firmware (the K-Touch) on this line only READS the salted format: it has no
// screen server, so no remote taps reach its keypad, and its settings live on its own
// flash, which no Moonraker serves, so neither threat the salted format and the try limit
// answer reaches it. It must still verify a record a 1.2 K-Touch wrote, so a downgrade
// locks nobody out, but it stores a new PIN as the unsalted SHA-256 a later upgrade
// migrates, and keeps no miss count. That keeps the image inside its flash budget.
#if defined(HELIX_PIN_READER_ONLY)
#include "mbedtls/md.h"
#include "mbedtls/platform_util.h"
#else
#include "random_bytes.h"

#include <monocypher-ed25519.h>
#include <monocypher.h>
#endif

// Module-level subject storage — kept out of the header so lock_manager.h
// compiles cleanly in test contexts where LVGL is not fully available.
static lv_subject_t s_pin_set_subject;
static bool s_subjects_initialized = false;
static SubjectManager s_subjects;

namespace helix {

namespace {

constexpr std::string_view kKdfTag = "pbkdf2-sha512";
constexpr size_t kSaltBytes = 16;
constexpr size_t kKeyBytes = 32;
/// Misses a saved count may claim; beyond this it is corrupt, and the wait is capped
/// long before anyway.
constexpr int kMaxSavedMisses = 1000;
#if !defined(HELIX_PIN_READER_ONLY)
/// Where each PinSource's miss count is saved, in PinSource order.
constexpr const char* kMissesKeys[] = {"/security/pin_misses", "/security/pin_misses_remote"};
#endif

std::string to_hex(const uint8_t* data, size_t n) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out(n * 2, '0');
    for (size_t i = 0; i < n; ++i) {
        out[2 * i] = kDigits[data[i] >> 4];
        out[2 * i + 1] = kDigits[data[i] & 0x0f];
    }
    return out;
}

bool is_lower_hex(std::string_view s) {
    for (const char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

/// A digest of the older format: unsalted SHA-256, lowercase hex.
bool is_legacy_hash(std::string_view stored) {
    return stored.size() == 64 && is_lower_hex(stored);
}

struct KdfRecord {
    uint32_t iterations = 0;
    char salt[kSaltBytes] = {}; ///< Raw bytes
    std::string_view key_hex;
};

/// "pbkdf2-sha512$<iterations>$<salt hex>$<key hex>", or nothing for any other text.
std::optional<KdfRecord> parse_kdf_record(std::string_view stored) {
    // Splits at '$' without substr(), whose range check the firmware would carry.
    const auto field = [&stored]() -> std::string_view {
        const size_t end = stored.find('$');
        if (end == std::string_view::npos) {
            const std::string_view f = stored;
            stored = {};
            return f;
        }
        const std::string_view f(stored.data(), end);
        stored = std::string_view(stored.data() + end + 1, stored.size() - end - 1);
        return f;
    };
    if (field() != kKdfTag) {
        return std::nullopt;
    }
    const std::string_view iters = field();
    const std::string_view salt_hex = field();
    const std::string_view key_hex = stored;
    if (iters.empty() || iters.size() > 7 ||
        iters.find_first_not_of("0123456789") != std::string_view::npos ||
        salt_hex.size() != kSaltBytes * 2 || !is_lower_hex(salt_hex) ||
        key_hex.size() != kKeyBytes * 2 || !is_lower_hex(key_hex)) {
        return std::nullopt;
    }
    KdfRecord r;
    for (char c : iters) {
        r.iterations = r.iterations * 10 + static_cast<uint32_t>(c - '0');
    }
    if (r.iterations == 0 || r.iterations > kPinKdfMaxIterations) {
        return std::nullopt;
    }
    const auto nibble = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
    for (size_t i = 0; i < kSaltBytes; ++i) {
        r.salt[i] = static_cast<char>(nibble(salt_hex[2 * i]) << 4 | nibble(salt_hex[2 * i + 1]));
    }
    r.key_hex = key_hex;
    return r;
}

} // namespace

#if defined(HELIX_PIN_READER_ONLY)
std::string pin_kdf_hex(std::string_view pin, std::string_view salt, uint32_t iterations) {
    // PBKDF2 (RFC 8018) for one block, as the Linux build computes it: U1 = HMAC(pin,
    // salt || INT(1)), Un = HMAC(pin, Un-1), key = U1 ^ ... ^ Uc. mbedtls keeps the keyed
    // pads in the context, and hmac_reset() starts the next round from them.
    const mbedtls_md_info_t* info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA512);
    mbedtls_md_context_t ctx;
    mbedtls_md_init(&ctx);
    if (info == nullptr || mbedtls_md_setup(&ctx, info, 1) != 0) {
        mbedtls_md_free(&ctx);
        return {};
    }
    uint8_t u[64];
    uint8_t acc[64];
    static constexpr uint8_t kBlockIndex[4] = {0, 0, 0, 1};
    mbedtls_md_hmac_starts(&ctx, reinterpret_cast<const uint8_t*>(pin.data()), pin.size());
    mbedtls_md_hmac_update(&ctx, reinterpret_cast<const uint8_t*>(salt.data()), salt.size());
    mbedtls_md_hmac_update(&ctx, kBlockIndex, sizeof(kBlockIndex));
    mbedtls_md_hmac_finish(&ctx, u);
    std::copy(std::begin(u), std::end(u), std::begin(acc));
    for (uint32_t i = 1; i < iterations; ++i) {
        mbedtls_md_hmac_reset(&ctx);
        mbedtls_md_hmac_update(&ctx, u, sizeof(u));
        mbedtls_md_hmac_finish(&ctx, u);
        for (size_t b = 0; b < sizeof(acc); ++b) {
            acc[b] ^= u[b];
        }
    }
    mbedtls_md_free(&ctx);
    std::string out = to_hex(acc, kKeyBytes);
    mbedtls_platform_zeroize(u, sizeof(u));
    mbedtls_platform_zeroize(acc, sizeof(acc));
    return out;
}
#else
std::string pin_kdf_hex(std::string_view pin, std::string_view salt, uint32_t iterations) {
    // PBKDF2 (RFC 8018) for one block: U1 = HMAC(pin, salt || INT(1)), Un = HMAC(pin,
    // Un-1), key = U1 ^ ... ^ Uc. HMAC's inner and outer hashes start from the padded key
    // blocks, hashed once here, so a round costs two SHA-512 blocks.
    uint8_t key[128] = {};
    if (pin.size() > sizeof(key)) {
        crypto_sha512(key, reinterpret_cast<const uint8_t*>(pin.data()), pin.size());
    } else {
        std::copy(pin.begin(), pin.end(), key);
    }
    uint8_t pad[128];
    crypto_sha512_ctx inner;
    crypto_sha512_ctx outer;
    for (size_t i = 0; i < sizeof(pad); ++i) {
        pad[i] = key[i] ^ 0x36;
    }
    crypto_sha512_init(&inner);
    crypto_sha512_update(&inner, pad, sizeof(pad));
    for (size_t i = 0; i < sizeof(pad); ++i) {
        pad[i] = key[i] ^ 0x5c;
    }
    crypto_sha512_init(&outer);
    crypto_sha512_update(&outer, pad, sizeof(pad));

    uint8_t h[64];
    uint8_t u[64];
    uint8_t acc[64];
    const auto finish_round = [&](crypto_sha512_ctx& ctx) {
        crypto_sha512_final(&ctx, h);
        ctx = outer;
        crypto_sha512_update(&ctx, h, sizeof(h));
        crypto_sha512_final(&ctx, u);
    };
    crypto_sha512_ctx ctx = inner;
    crypto_sha512_update(&ctx, reinterpret_cast<const uint8_t*>(salt.data()), salt.size());
    static constexpr uint8_t kBlockIndex[4] = {0, 0, 0, 1};
    crypto_sha512_update(&ctx, kBlockIndex, sizeof(kBlockIndex));
    finish_round(ctx);
    std::copy(std::begin(u), std::end(u), std::begin(acc));
    for (uint32_t i = 1; i < iterations; ++i) {
        ctx = inner;
        crypto_sha512_update(&ctx, u, sizeof(u));
        finish_round(ctx);
        for (size_t b = 0; b < sizeof(acc); ++b) {
            acc[b] ^= u[b];
        }
    }
    std::string out = to_hex(acc, kKeyBytes);
    crypto_wipe(key, sizeof(key));
    crypto_wipe(pad, sizeof(pad));
    crypto_wipe(&inner, sizeof(inner));
    crypto_wipe(&outer, sizeof(outer));
    crypto_wipe(&ctx, sizeof(ctx));
    crypto_wipe(h, sizeof(h));
    crypto_wipe(u, sizeof(u));
    crypto_wipe(acc, sizeof(acc));
    return out;
}
#endif

#if !defined(HELIX_PIN_READER_ONLY)
std::string pin_record(std::string_view pin, std::string_view salt) {
    const std::string key = pin_kdf_hex(pin, salt, kPinKdfIterations);
    if (key.empty()) {
        return {};
    }
    return std::string(kKdfTag) + "$" + std::to_string(kPinKdfIterations) + "$" +
           to_hex(reinterpret_cast<const uint8_t*>(salt.data()), salt.size()) + "$" + key;
}
#endif

LockManager& LockManager::instance() {
    static LockManager inst;
    return inst;
}

LockManager::LockManager() {
    load_from_config();
}

bool LockManager::has_pin() const {
    return !pin_hash_.empty();
}

bool LockManager::set_pin(const std::string& pin) {
    if (static_cast<int>(pin.length()) < kMinPinLength ||
        static_cast<int>(pin.length()) > kMaxPinLength) {
        return false;
    }
    if (!std::all_of(pin.begin(), pin.end(), ::isdigit)) {
        return false;
    }
    std::string record = hash_pin(pin);
#if !defined(HELIX_PIN_READER_ONLY)
    if (record.empty()) {
        spdlog::error("[LockManager] PIN not set: the key derivation could not run");
        return false;
    }
#endif
    pin_hash_ = std::move(record);
    misses_ = {};
    retry_at_ = {};
    save_to_config();
    spdlog::info("[LockManager] PIN set");
    if (s_subjects_initialized) {
        lv_subject_set_int(&s_pin_set_subject, 1);
    }
    return true;
}

void LockManager::remove_pin() {
    pin_hash_.clear();
    locked_ = false;
    misses_ = {};
    retry_at_ = {};
    save_to_config();
    spdlog::info("[LockManager] PIN removed, lock disabled");
    if (s_subjects_initialized) {
        lv_subject_set_int(&s_pin_set_subject, 0);
    }
}

bool LockManager::pin_matches(const std::string& pin) const {
    if (pin_hash_.empty() || pin.empty()) {
        return false;
    }
    if (is_legacy_hash(pin_hash_)) {
        return secret_equal(sha256_hex(pin), pin_hash_);
    }
    const auto record = parse_kdf_record(pin_hash_);
    if (!record) {
        // No PIN can match; the owner clears it by deleting security.pin_hash from
        // settings.json (docs/user/guide/security.md, "Forgot Your PIN?").
        spdlog::error("[LockManager] Stored PIN unreadable: clear security.pin_hash");
        return false;
    }
    return secret_equal(
        pin_kdf_hex(pin, std::string_view(record->salt, kSaltBytes), record->iterations),
        record->key_hex);
}

#if defined(HELIX_PIN_READER_ONLY)
int LockManager::miss_wait_seconds(int) {
    return 0;
}
#else
int LockManager::miss_wait_seconds(int misses) {
    if (misses <= kFreeMisses) {
        return 0;
    }
    int wait = kFirstWaitSeconds;
    for (int m = kFreeMisses + 1; m < misses && wait < kMaxWaitSeconds; ++m) {
        wait *= 2;
    }
    return std::min(wait, kMaxWaitSeconds);
}

int LockManager::retry_wait_seconds(PinSource source) const {
    const auto left = retry_at_[static_cast<size_t>(source)] - now_();
    if (left <= Clock::duration::zero()) {
        return 0;
    }
    // Rounded up, so a wait still running never reads 0.
    return static_cast<int>(std::chrono::ceil<std::chrono::seconds>(left).count());
}

PinAttempt LockManager::attempt_pin(const std::string& pin, PinSource source) {
    const size_t at = static_cast<size_t>(source);
    const char* from = source == PinSource::Remote ? "remote" : "local";
    if (const int wait = retry_wait_seconds(source); wait > 0) {
        spdlog::info("[LockManager] {} PIN refused unchecked: {} s left of a wait after {} misses",
                     from, wait, misses_[at]);
        return {PinAttempt::Result::Refused, wait};
    }
    if (!pin_matches(pin)) {
        misses_[at] = std::min(misses_[at] + 1, kMaxSavedMisses);
        const int wait = miss_wait_seconds(misses_[at]);
        retry_at_[at] = now_() + std::chrono::seconds(wait);
        save_to_config();
        if (wait > 0) {
            spdlog::warn("[LockManager] Wrong {} PIN, miss {}: no {} PIN is taken for {} s", from,
                         misses_[at], from, wait);
        } else {
            spdlog::info("[LockManager] Wrong {} PIN, miss {}", from, misses_[at]);
        }
        return {PinAttempt::Result::Wrong, wait};
    }
    std::string moved = is_legacy_hash(pin_hash_) ? hash_pin(pin) : std::string();
    const bool rewrite = !moved.empty();
    if (rewrite) {
        pin_hash_ = std::move(moved);
        spdlog::info("[LockManager] Stored PIN moved to the salted format");
    }
    const bool had_misses = misses_ != std::array<int, 2>{};
    misses_ = {};
    retry_at_ = {};
    if (rewrite || had_misses) {
        save_to_config();
    }
    return {PinAttempt::Result::Accepted, 0};
}
#endif

bool LockManager::is_locked() const {
    return locked_;
}

void LockManager::lock() {
    if (!has_pin())
        return;
    locked_ = true;
    spdlog::info("[LockManager] Screen locked");
}

#if !defined(HELIX_PIN_READER_ONLY)
PinAttempt LockManager::try_unlock(const std::string& pin, PinSource source) {
    const PinAttempt attempt = attempt_pin(pin, source);
    if (attempt.result == PinAttempt::Result::Accepted) {
        locked_ = false;
        spdlog::info("[LockManager] Screen unlocked");
    }
    return attempt;
}
#endif

bool LockManager::auto_lock_enabled() const {
    return auto_lock_;
}

void LockManager::set_auto_lock(bool enabled) {
    auto_lock_ = enabled;
    save_to_config();
}

std::string LockManager::hash_pin(const std::string& pin) {
#if defined(HELIX_PIN_READER_ONLY)
    return sha256_hex(pin);
#else
    uint8_t salt[kSaltBytes];
    fill_random_bytes(salt, sizeof(salt));
    return pin_record(pin, std::string_view(reinterpret_cast<const char*>(salt), sizeof(salt)));
#endif
}

void LockManager::load_from_config() {
    auto* config = Config::get_instance();
    pin_hash_ = config->get<std::string>("/security/pin_hash", "");
    auto_lock_ = config->get<bool>("/security/auto_lock", false);
#if !defined(HELIX_PIN_READER_ONLY)
    // A restart starts the wait each count is in over, so forcing one never shortens it.
    for (size_t at = 0; at < misses_.size(); ++at) {
        misses_[at] = std::clamp(config->get<int>(kMissesKeys[at], 0), 0, kMaxSavedMisses);
        retry_at_[at] = now_() + std::chrono::seconds(miss_wait_seconds(misses_[at]));
    }
#endif
}

void LockManager::save_to_config() {
    auto* config = Config::get_instance();
    config->set<std::string>("/security/pin_hash", pin_hash_);
    config->set<bool>("/security/auto_lock", auto_lock_);
#if !defined(HELIX_PIN_READER_ONLY)
    for (size_t at = 0; at < misses_.size(); ++at) {
        config->set<int>(kMissesKeys[at], misses_[at]);
    }
#endif
    config->save();
}

void LockManager::init_subjects() {
    if (s_subjects_initialized)
        return;

    lv_subject_init_int(&s_pin_set_subject, has_pin() ? 1 : 0);
    s_subjects.publish("lock_pin_set", &s_pin_set_subject);

    s_subjects_initialized = true;
    subjects_initialized_ = true;

    // Self-register cleanup — co-located with init to prevent forgotten registrations.
    // Runs before lv_deinit() in StaticSubjectRegistry::deinit_all().
    StaticSubjectRegistry::instance().register_deinit("LockManager", []() {
        if (s_subjects_initialized && lv_is_initialized()) {
            s_subjects.deinit_all();
            s_subjects_initialized = false;
            spdlog::trace("[LockManager] Subjects deinitialized");
        }
        LockManager::instance().subjects_initialized_ = false;
    });

    spdlog::debug("[LockManager] Subjects initialized (pin_set={})", has_pin() ? 1 : 0);
}

} // namespace helix
