// SPDX-License-Identifier: GPL-3.0-or-later
#include "lock_manager.h"

#include "config.h"
#include "core/secret_compare.h"
#include "random_bytes.h"
#include "static_subject_registry.h"
#include "subject_managed_panel.h"
#include "system/sha256_util.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <lvgl.h>
#include <monocypher-ed25519.h>
#include <monocypher.h>
#include <optional>

// Module-level subject storage — kept out of the header so lock_manager.h
// compiles cleanly in test contexts where LVGL is not fully available.
static lv_subject_t s_pin_set_subject;
static bool s_subjects_initialized = false;
static SubjectManager s_subjects;

namespace helix {

namespace {

constexpr std::string_view kKdfTag = "pbkdf2-sha512";
/// PBKDF2 rounds for a new PIN; each verify runs this many, on the UI thread. One round
/// is three SHA-512 blocks, 0.63 us on a desktop x86-64. Software SHA-512 runs near 100
/// cycles a byte on the ESP32-S3 (240 MHz, 32-bit) and near 70 on the MIPS boards (about
/// 1.2 GHz, 32-bit), so a verify is about 190 ms on the S3 at 1200 rounds and about 90 ms
/// on MIPS at 4000. The stored record names its own count, so the two builds read each
/// other's PINs.
#if defined(HELIX_PLATFORM_ESP32)
constexpr uint32_t kKdfIterations = 1200;
#else
constexpr uint32_t kKdfIterations = 4000;
#endif
/// Rounds a stored PIN may name, so a corrupt or hand-edited one cannot stall a check.
constexpr uint32_t kKdfMaxIterations = 1000000;
constexpr size_t kSaltBytes = 16;
constexpr size_t kKeyBytes = 32;
/// Misses a saved count may claim; beyond this it is corrupt, and the wait is capped
/// long before anyway.
constexpr int kMaxSavedMisses = 1000;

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
    return std::all_of(s.begin(), s.end(),
                       [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

/// A digest of the older format: unsalted SHA-256, lowercase hex.
bool is_legacy_hash(std::string_view stored) {
    return stored.size() == 64 && is_lower_hex(stored);
}

struct KdfRecord {
    uint32_t iterations = 0;
    std::string salt; ///< Raw bytes
    std::string_view key_hex;
};

/// "pbkdf2-sha512$<iterations>$<salt hex>$<key hex>", or nothing for any other text.
std::optional<KdfRecord> parse_kdf_record(std::string_view stored) {
    const auto field = [&stored]() -> std::string_view {
        const size_t end = stored.find('$');
        const std::string_view f = stored.substr(0, end);
        stored = end == std::string_view::npos ? std::string_view{} : stored.substr(end + 1);
        return f;
    };
    if (field() != kKdfTag) {
        return std::nullopt;
    }
    const std::string_view iters = field();
    const std::string_view salt_hex = field();
    const std::string_view key_hex = stored;
    if (iters.empty() || iters.size() > 7 ||
        !std::all_of(iters.begin(), iters.end(), [](char c) { return c >= '0' && c <= '9'; }) ||
        salt_hex.empty() || salt_hex.size() % 2 != 0 || !is_lower_hex(salt_hex) ||
        key_hex.size() != kKeyBytes * 2 || !is_lower_hex(key_hex)) {
        return std::nullopt;
    }
    KdfRecord r;
    for (char c : iters) {
        r.iterations = r.iterations * 10 + static_cast<uint32_t>(c - '0');
    }
    if (r.iterations == 0 || r.iterations > kKdfMaxIterations) {
        return std::nullopt;
    }
    const auto nibble = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
    for (size_t i = 0; i < salt_hex.size(); i += 2) {
        r.salt.push_back(static_cast<char>(nibble(salt_hex[i]) << 4 | nibble(salt_hex[i + 1])));
    }
    r.key_hex = key_hex;
    return r;
}

} // namespace

std::string pin_kdf_hex(std::string_view pin, std::string_view salt, uint32_t iterations) {
    // PBKDF2 (RFC 8018) for one block: U1 = HMAC(pin, salt || INT(1)), Un = HMAC(pin,
    // Un-1), key = U1 ^ ... ^ Uc. The keyed context is set up once and copied per round.
    crypto_sha512_hmac_ctx keyed;
    crypto_sha512_hmac_init(&keyed, reinterpret_cast<const uint8_t*>(pin.data()), pin.size());
    uint8_t u[64];
    uint8_t acc[64];
    crypto_sha512_hmac_ctx ctx = keyed;
    crypto_sha512_hmac_update(&ctx, reinterpret_cast<const uint8_t*>(salt.data()), salt.size());
    static constexpr uint8_t kBlockIndex[4] = {0, 0, 0, 1};
    crypto_sha512_hmac_update(&ctx, kBlockIndex, sizeof(kBlockIndex));
    crypto_sha512_hmac_final(&ctx, u);
    std::copy(std::begin(u), std::end(u), std::begin(acc));
    for (uint32_t i = 1; i < iterations; ++i) {
        ctx = keyed;
        crypto_sha512_hmac_update(&ctx, u, sizeof(u));
        crypto_sha512_hmac_final(&ctx, u);
        for (size_t b = 0; b < sizeof(acc); ++b) {
            acc[b] ^= u[b];
        }
    }
    crypto_wipe(&keyed, sizeof(keyed));
    crypto_wipe(u, sizeof(u));
    std::string out = to_hex(acc, kKeyBytes);
    crypto_wipe(acc, sizeof(acc));
    return out;
}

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
    pin_hash_ = hash_pin(pin);
    misses_ = 0;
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
    misses_ = 0;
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
        spdlog::warn("[LockManager] The stored PIN is in no format this build reads");
        return false;
    }
    return secret_equal(pin_kdf_hex(pin, record->salt, record->iterations), record->key_hex);
}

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

int LockManager::retry_wait_seconds() const {
    const auto left = retry_at_ - now_();
    if (left <= Clock::duration::zero()) {
        return 0;
    }
    // Rounded up, so a wait still running never reads 0.
    return static_cast<int>(std::chrono::ceil<std::chrono::seconds>(left).count());
}

PinAttempt LockManager::attempt_pin(const std::string& pin) {
    if (const int wait = retry_wait_seconds(); wait > 0) {
        spdlog::info("[LockManager] PIN refused unchecked: {} s left of a wait after {} misses",
                     wait, misses_);
        return {PinAttempt::Result::Refused, wait};
    }
    if (!pin_matches(pin)) {
        misses_ = std::min(misses_ + 1, kMaxSavedMisses);
        const int wait = miss_wait_seconds(misses_);
        retry_at_ = now_() + std::chrono::seconds(wait);
        save_to_config();
        if (wait > 0) {
            spdlog::warn("[LockManager] Wrong PIN, miss {}: no PIN is taken for {} s", misses_,
                         wait);
        } else {
            spdlog::info("[LockManager] Wrong PIN, miss {}", misses_);
        }
        return {PinAttempt::Result::Wrong, wait};
    }
    const bool rewrite = is_legacy_hash(pin_hash_);
    if (rewrite) {
        pin_hash_ = hash_pin(pin);
        spdlog::info("[LockManager] Stored PIN moved to the salted format");
    }
    if (rewrite || misses_ != 0) {
        misses_ = 0;
        save_to_config();
    }
    return {PinAttempt::Result::Accepted, 0};
}

bool LockManager::is_locked() const {
    return locked_;
}

void LockManager::lock() {
    if (!has_pin())
        return;
    locked_ = true;
    spdlog::info("[LockManager] Screen locked");
}

PinAttempt LockManager::try_unlock(const std::string& pin) {
    const PinAttempt attempt = attempt_pin(pin);
    if (attempt.result == PinAttempt::Result::Accepted) {
        locked_ = false;
        spdlog::info("[LockManager] Screen unlocked");
    }
    return attempt;
}

bool LockManager::auto_lock_enabled() const {
    return auto_lock_;
}

void LockManager::set_auto_lock(bool enabled) {
    auto_lock_ = enabled;
    save_to_config();
}

std::string pin_record(std::string_view pin, std::string_view salt) {
    return std::string(kKdfTag) + "$" + std::to_string(kKdfIterations) + "$" +
           to_hex(reinterpret_cast<const uint8_t*>(salt.data()), salt.size()) + "$" +
           pin_kdf_hex(pin, salt, kKdfIterations);
}

std::string LockManager::hash_pin(const std::string& pin) {
    uint8_t salt[kSaltBytes];
    fill_random_bytes(salt, sizeof(salt));
    return pin_record(pin, std::string_view(reinterpret_cast<const char*>(salt), sizeof(salt)));
}

void LockManager::load_from_config() {
    auto* config = Config::get_instance();
    pin_hash_ = config->get<std::string>("/security/pin_hash", "");
    auto_lock_ = config->get<bool>("/security/auto_lock", false);
    misses_ = std::clamp(config->get<int>("/security/pin_misses", 0), 0, kMaxSavedMisses);
    // A restart starts the wait the count is in over, so forcing one never shortens it.
    retry_at_ = now_() + std::chrono::seconds(miss_wait_seconds(misses_));
}

void LockManager::save_to_config() {
    auto* config = Config::get_instance();
    config->set<std::string>("/security/pin_hash", pin_hash_);
    config->set<bool>("/security/auto_lock", auto_lock_);
    config->set<int>("/security/pin_misses", misses_);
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
