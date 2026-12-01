// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

// Forward declaration for test access (defined in tests/unit/test_lock_manager.cpp)
class LockManagerTestAccess;

namespace helix {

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

/**
 * PBKDF2-HMAC-SHA512 of @p pin under @p salt, @p iterations rounds, as 64 lowercase hex
 * characters (the first 32 bytes of the derived key).
 */
std::string pin_kdf_hex(std::string_view pin, std::string_view salt, uint32_t iterations);

/**
 * The stored form of @p pin under @p salt (raw bytes) at this build's round count:
 * "pbkdf2-sha512$<rounds>$<salt hex>$<pin_kdf_hex>". release/1.1 writes the same record
 * for the same input, so either line reads a PIN the other stored.
 */
std::string pin_record(std::string_view pin, std::string_view salt);

/**
 * @brief Screen lock manager — PIN storage, lock state, auto-lock flag.
 *
 * The PIN is stored in Config as "pbkdf2-sha512$<iterations>$<salt hex>$<key hex>" with
 * a random salt per stored PIN. A bare 64-hex SHA-256 digest (the older format) still
 * verifies, and the first right entry against one rewrites it in the salted format.
 *
 * Every PIN check, from the lock screen (a local or a remote tap), Settings or Web
 * Setup, goes through attempt_pin(), so all of them share one miss count: from the
 * kFreeMisses + 1-th miss on, each miss starts a wait (30 s, doubling per further
 * miss, capped at 15 min) during which no PIN is checked. A right PIN clears the count.
 * The count is saved, so a restart re-arms the wait it was in rather than clearing it;
 * the cap means it always ends.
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
    PinAttempt attempt_pin(const std::string& pin);

    /** Seconds left of the current wait after too many misses; 0 when a PIN is taken. */
    int retry_wait_seconds() const;

    /**
     * @brief Moves on every set_pin() and remove_pin()
     *
     * Something granted on the strength of the PIN (a Web Setup unlock) records the
     * epoch and holds only while it is unchanged, so a changed or removed PIN ends it.
     */
    uint32_t pin_epoch() const {
        return pin_epoch_;
    }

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
    PinAttempt try_unlock(const std::string& pin);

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
    uint32_t pin_epoch_ = 0;
    int misses_ = 0;               ///< Wrong PINs since the last right one; saved
    Clock::time_point retry_at_{}; ///< No PIN is checked before this
    std::function<Clock::time_point()> now_ = [] { return Clock::now(); };

    static constexpr int kMinPinLength = 4;
    static constexpr int kMaxPinLength = 6;
    /// Misses with no wait after them.
    static constexpr int kFreeMisses = 4;
    static constexpr int kFirstWaitSeconds = 30;
    static constexpr int kMaxWaitSeconds = 15 * 60;
};

} // namespace helix
