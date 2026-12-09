// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file alert_outcomes.h
 * @brief How often each system alert from a fixed list appeared, and what the
 *        user did with it, for the panel_usage report
 *
 * An alert is a warning HelixScreen raises on its own (a door open at print
 * start, a filament runout), never an info toast or a confirmation of the
 * user's own action. Each showing counts once as shown and at most once as
 * acted (a button that goes ahead with what the alert offers), declined (its
 * cancel side) or dismissed (backdrop tap, ESC, a toast timing out or being
 * pushed off the stack). A dialog the app withdraws itself counts as shown only.
 *
 * Header-only, as usage_actions.h, so every build counts without a link
 * dependency. record() is a relaxed atomic add: any thread, no LVGL.
 *
 * The keys are mirrored by ALERT_IDS in server/telemetry-worker/src/schema.ts;
 * a test holds the two equal.
 */

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>

// X(enumerator, "key"). Keys are [a-z0-9_]{1,32} and never change once sent.
#define HELIX_ALERT_IDS(X)                                                                         \
    X(DoorOpenBeforePrint, "door_open_before_print")                                               \
    X(NoTimelapseFrames, "no_timelapse_frames")                                                    \
    X(FileDoesNotFit, "file_does_not_fit")                                                         \
    X(ColorMismatch, "color_mismatch")                                                             \
    X(EmptySlotBlock, "empty_slot_block")                                                          \
    X(FilamentRunout, "filament_runout")                                                           \
    X(SpaghettiDetected, "spaghetti_detected")                                                     \
    X(PrintComplete, "print_complete")                                                             \
    X(UpdateAvailable, "update_available")                                                         \
    X(KlippyShutdown, "klippy_shutdown")                                                           \
    X(ChamberStall, "chamber_stall")

namespace helix::alerts {

enum class Alert : uint8_t {
#define HELIX_ALERT_ENUM(name, key) name,
    HELIX_ALERT_IDS(HELIX_ALERT_ENUM)
#undef HELIX_ALERT_ENUM
};

inline constexpr std::array kAlertKeys = {
#define HELIX_ALERT_KEY(name, key) std::string_view{key},
    HELIX_ALERT_IDS(HELIX_ALERT_KEY)
#undef HELIX_ALERT_KEY
};

inline constexpr size_t kAlertCount = kAlertKeys.size();

enum class Outcome : uint8_t { Shown, Acted, Declined, Dismissed };

inline constexpr std::array kOutcomeKeys = {std::string_view{"shown"}, std::string_view{"acted"},
                                            std::string_view{"declined"},
                                            std::string_view{"dismissed"}};

inline constexpr size_t kOutcomeCount = kOutcomeKeys.size();

constexpr std::string_view key(Alert a) {
    return kAlertKeys[static_cast<size_t>(a)];
}

constexpr std::string_view key(Outcome o) {
    return kOutcomeKeys[static_cast<size_t>(o)];
}

/// The alert and outcome a report key "<alert>:<outcome>" names, or nullopt for
/// a key off the lists.
constexpr std::optional<std::pair<Alert, Outcome>> parse_key(std::string_view k) {
    const size_t colon = k.find(':');
    if (colon == std::string_view::npos) {
        return std::nullopt;
    }
    const std::string_view alert = k.substr(0, colon);
    const std::string_view outcome = k.substr(colon + 1);
    for (size_t a = 0; a < kAlertCount; ++a) {
        if (kAlertKeys[a] != alert) {
            continue;
        }
        for (size_t o = 0; o < kOutcomeCount; ++o) {
            if (kOutcomeKeys[o] == outcome) {
                return std::pair{static_cast<Alert>(a), static_cast<Outcome>(o)};
            }
        }
    }
    return std::nullopt;
}

/// The counts not yet reported, by alert and outcome.
inline std::array<std::array<std::atomic<uint32_t>, kOutcomeCount>, kAlertCount>& counters() {
    static std::array<std::array<std::atomic<uint32_t>, kOutcomeCount>, kAlertCount> c{};
    return c;
}

/// Count one @p outcome of @p a. Any thread.
inline void record(Alert a, Outcome o) {
    counters()[static_cast<size_t>(a)][static_cast<size_t>(o)].fetch_add(1,
                                                                         std::memory_order_relaxed);
}

/// The unreported count of @p o for @p a.
inline uint32_t pending(Alert a, Outcome o) {
    return counters()[static_cast<size_t>(a)][static_cast<size_t>(o)].load(
        std::memory_order_relaxed);
}

/// Take @p n reported counts off; a count recorded since the report was read
/// stays for the next one.
inline void consume(Alert a, Outcome o, uint32_t n) {
    counters()[static_cast<size_t>(a)][static_cast<size_t>(o)].fetch_sub(n,
                                                                         std::memory_order_relaxed);
}

/// One showing of an alert: counts it shown, then the first outcome it is given.
class Tracker {
  public:
    void show(Alert a) {
        alert_ = a;
        resolved_ = false;
        record(a, Outcome::Shown);
    }
    void resolve(Outcome o) {
        if (alert_ && !resolved_) {
            resolved_ = true;
            record(*alert_, o);
        }
    }
    bool active() const {
        return alert_.has_value() && !resolved_;
    }

  private:
    std::optional<Alert> alert_;
    bool resolved_ = false;
};

} // namespace helix::alerts
