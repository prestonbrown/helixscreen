// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

// This line's ESP32 firmware reads the salted PIN format but never writes it and keeps no
// miss count; the top of lock_manager.cpp says why.
#if defined(HELIX_PLATFORM_ESP32)
#define HELIX_PIN_READER_ONLY 1
#endif

// Forward declaration for test access (defined in tests/unit/test_lock_manager.cpp)
class LockManagerTestAccess;

namespace helix {

/// Where a PIN try came from. Each source keeps its own miss count and wait, so guessing
/// through a browser never locks out the owner at the touchscreen.
enum class PinSource {
    Local,  ///< The device's own touchscreen
    Remote, ///< A browser or `ctl`: screen sharing input
};

/// The answer to one PIN try (LockManager::attempt_pin).
struct PinAttempt {
    enum class Result {
        Accepted, ///< The right PIN
        Wrong,    ///< Checked and wrong; counted as a miss
        Refused,  ///< Not checked: a wait from earlier misses is still running
    };
    Result result = Result::Wrong;
    /// Seconds until the next try is taken: the wait a Wrong miss just started (0 for
    /// none), or what is left of it on Refused (at least 1).
    int wait_seconds = 0;
};

/// PBKDF2 rounds for a new PIN; each check runs this many, on the UI thread. One round is
/// two SHA-512 blocks. The stored record names its own count, so a PIN stored by one build
/// verifies on the other. `helix-screen bench-pin-kdf` times a check on the device.
#if defined(HELIX_PLATFORM_ESP32)
inline constexpr uint32_t kPinKdfIterations = 1200;
#else
inline constexpr uint32_t kPinKdfIterations = 4000;
#endif
/// The most rounds a stored PIN may name (16x the Linux count), so a corrupt or
/// hand-edited record cannot stall the UI thread.
inline constexpr uint32_t kPinKdfMaxIterations = 64000;

/**
 * PBKDF2-HMAC-SHA512 of @p pin under @p salt, @p iterations rounds, as 64 lowercase hex
 * characters (the first 32 bytes of the derived key). Monocypher on Linux, ESP-IDF's
 * mbedtls (already linked for TLS) on the ESP32; the two give the same key. Empty when
 * mbedtls cannot set up its context.
 */
std::string pin_kdf_hex(std::string_view pin, std::string_view salt, uint32_t iterations);

/**
 * The stored form of @p pin under @p salt (raw bytes) at this build's round count:
 * "pbkdf2-sha512$<rounds>$<salt hex>$<pin_kdf_hex>". main (1.2) writes the same record for
 * the same input, so either line reads a PIN the other stored. Empty when the KDF could
 * not run.
 */
std::string pin_record(std::string_view pin, std::string_view salt);

/**
 * @brief Screen lock manager — PIN storage, lock state, auto-lock flag.
 *
 * The PIN is stored in Config as "pbkdf2-sha512$<iterations>$<salt hex>$<key hex>" with
 * a random salt per stored PIN. A bare 64-hex SHA-256 digest (the older format) still
 * verifies, and the first right entry against one rewrites it in the salted format.
 *
 * Every PIN check (the lock screen, Settings) goes through attempt_pin(),
 * which counts misses per PinSource: from the kFreeMisses + 1-th miss of a source on,
 * each of its misses starts a wait (30 s, doubling per further miss, capped at 15 min)
 * during which no PIN from that source is checked. A remote wait never refuses a local
 * try. A right PIN from either source clears both counts. The counts are saved, so a
 * restart re-arms the waits they were in rather than clearing them; the cap means a
 * wait always ends.
 *
 * On this line's ESP32 firmware the class only reads the salted format: it stores a new
 * PIN as unsalted SHA-256 and keeps no miss count (why: the top of lock_manager.cpp).
 *
 * LVGL subjects (for UI binding) are initialised lazily in init_subjects()
 * and are NOT declared in this header so that the class compiles cleanly
 * in test contexts where LVGL is not fully available.
 *
 * Thread safety: main UI thread only.
 */
class LockManager {
  public:
    static LockManager& instance();

    /** Returns true if a PIN hash is stored. */
    bool has_pin() const;

    /**
     * @brief Set a new PIN (4-6 digits).
     * @return true on success, false if length is out of range.
     */
    bool set_pin(const std::string& pin);

    /** Remove the stored PIN and immediately unlock. */
    void remove_pin();

    /**
     * @brief Check a PIN against the stored one, counting a miss
     *
     * Refused, unchecked, while a wait from earlier misses runs. The comparison takes
     * time that does not depend on where a wrong PIN differs.
     */
#if defined(HELIX_PIN_READER_ONLY)
    PinAttempt attempt_pin(const std::string& pin, PinSource) const {
        return {pin_matches(pin) ? PinAttempt::Result::Accepted : PinAttempt::Result::Wrong, 0};
    }
#else
    PinAttempt attempt_pin(const std::string& pin, PinSource source);
#endif

    /** Seconds left of @p source's wait after too many misses; 0 when its PIN is taken. */
#if defined(HELIX_PIN_READER_ONLY)
    int retry_wait_seconds(PinSource) const {
        return 0;
    }
#else
    int retry_wait_seconds(PinSource source) const;
#endif

    /** Returns true when the screen is currently locked. */
    bool is_locked() const;

    /**
     * @brief Lock the screen.
     * Does nothing if no PIN is set.
     */
    void lock();

    /**
     * @brief attempt_pin(), clearing the locked state when it is Accepted
     */
#if defined(HELIX_PIN_READER_ONLY)
    PinAttempt try_unlock(const std::string& pin, PinSource source) {
        const PinAttempt attempt = attempt_pin(pin, source);
        if (attempt.result == PinAttempt::Result::Accepted) {
            locked_ = false;
        }
        return attempt;
    }
#else
    PinAttempt try_unlock(const std::string& pin, PinSource source);
#endif

    bool auto_lock_enabled() const;
    void set_auto_lock(bool enabled);

    /** Initialise LVGL subjects for UI binding (call after lv_init()). */
    void init_subjects();

  private:
    LockManager();

    // Allow test fixture to reset internal state without public test methods.
    friend class ::LockManagerTestAccess;

    using Clock = std::chrono::steady_clock;

    /// The stored form of @p pin under a fresh random salt.
    static std::string hash_pin(const std::string& pin);
    /// Whether @p pin matches the stored hash, in either format.
    bool pin_matches(const std::string& pin) const;
    /// Seconds of wait that the @p misses-th miss starts.
    static int miss_wait_seconds(int misses);
    void load_from_config();
    void save_to_config();

    std::string pin_hash_;
    bool locked_ = false;
    bool auto_lock_ = false;
    bool subjects_initialized_ = false;
    /// Per PinSource: wrong PINs since the last right one (saved), and the time before
    /// which no PIN from that source is checked.
    std::array<int, 2> misses_{};
    std::array<Clock::time_point, 2> retry_at_{};
    std::function<Clock::time_point()> now_ = [] { return Clock::now(); };

    static constexpr int kMinPinLength = 4;
    static constexpr int kMaxPinLength = 6;
    /// Misses with no wait after them.
    static constexpr int kFreeMisses = 4;
    static constexpr int kFirstWaitSeconds = 30;
    static constexpr int kMaxWaitSeconds = 15 * 60;
};

} // namespace helix
