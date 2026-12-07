// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Sends this screen's own view of the print (the PRINT_START phase, the
// progress and the ETA it shows) to the HelixPrint plugin's companion_status
// feature, which rebroadcasts it as notify_helix_companion_status for small
// displays on the same printer, such as helix-knomi. Plugin side:
// docs/devel/HELIXPRINT_PLUGIN.md, Companion Status.

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "core/timer_guard.h"
#include "helix_plugin_features.h"
#include "json_fwd.h"
#include "vendor_state_push.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace helix {

enum class ConnectionState;
class IMoonrakerAPI;

inline constexpr const char* kCompanionStatusFeature = "companion_status";
inline constexpr int kCompanionStatusMinVersion = 1;
inline constexpr const char* kCompanionStatusMethod = "server.helix.companion_status";
inline constexpr int kCompanionStatusVersion = 1;

/// A change goes out at most this often.
inline constexpr uint32_t kCompanionMinIntervalMs = 1000;
/// While a print or PRINT_START is in progress the status is sent again this
/// often even when unchanged, so a plugin that restarted holds it again.
inline constexpr uint32_t kCompanionKeepaliveMs = 15000;

/// The plugin's answer for companion_status.
struct CompanionFeatureProbe {
    PluginFeatureProbe probe;
};

/// What the screen shows, as the subjects hold it.
struct CompanionStatusInputs {
    int phase = 0;                ///< PrintStartPhase; 0 is IDLE
    int phase_progress = 0;       ///< PRINT_START progress, 0-100
    std::string phase_message;    ///< PRINT_START status line
    int preprint_remaining_s = 0; ///< predicted PRINT_START time left; 0 when unknown
    int progress = 0;             ///< the percent the screen displays, 0-100
    int time_left_s = 0;          ///< the ETA the screen shows; 0 when unknown
    int layer = 0;
    int layers = 0;      ///< 0 when the file reports none
    bool active = false; ///< a print or PRINT_START is in progress
};

/// The v1 message. phase is the PRINT_START phase name, null while IDLE;
/// preprint_remaining_s, eta_s and layers are null when unknown (zero or
/// less); layer is null whenever layers is.
nlohmann::json companion_status_message(const CompanionStatusInputs& in);

/// Whether a status may be sent: only on a live connection to a plugin whose
/// companion_status feature is Ready.
bool companion_status_may_send(PluginFeatureState feature, bool connected);

/// When a status is due. Time is the caller's, in milliseconds on any clock
/// that does not run backward.
class CompanionStatusPacer {
  public:
    /// True when a status should go out at @p now_ms: the first one, a change
    /// once kCompanionMinIntervalMs has passed since the last, or (while
    /// @p active) kCompanionKeepaliveMs since the last.
    bool due(uint32_t now_ms, bool changed, bool active) const;
    void sent(uint32_t now_ms);
    /// Forget the last send: the next status goes out at once.
    void reset();

  private:
    std::optional<uint32_t> last_sent_ms_;
};

/// Observes the print state subjects and sends the status while the plugin
/// feature is Ready. Owned per printer connection like ThemePalettePublisher.
/// Main thread; the reply arrives on the client thread and reaches its state
/// only through a deferred hop.
class CompanionStatusPublisher {
  public:
    using InputsSource = std::function<CompanionStatusInputs()>;
    using FeatureSource = std::function<CompanionFeatureProbe()>;
    /// Sends @p status; calls @p on_failure when it did not arrive.
    using Sender =
        std::function<void(const nlohmann::json& status, std::function<void()> on_failure)>;

    /// Empty sources read PrinterState; an empty sender calls
    /// server.helix.companion_status through @p api.
    explicit CompanionStatusPublisher(IMoonrakerAPI* api, InputsSource inputs = {},
                                      FeatureSource feature = {}, Sender sender = {});
    ~CompanionStatusPublisher();

    CompanionStatusPublisher(const CompanionStatusPublisher&) = delete;
    CompanionStatusPublisher& operator=(const CompanionStatusPublisher&) = delete;

    /// Observe the print state, the printer connection and the plugin status,
    /// and start the timer that sends a change held back by the interval and
    /// the keepalive.
    void start();

    /// A connection change forgets what was sent; the next evaluate() sends.
    void on_connection_state(ConnectionState state);

    /// Send the status if one is due at @p now_ms.
    void evaluate(uint32_t now_ms);

  private:
    void on_subject_changed();

    IMoonrakerAPI* api_;
    InputsSource inputs_;
    FeatureSource feature_;
    Sender sender_;
    bool connected_ = false;
    /// Ready counts only from a probe of the current connection.
    VendorStateTracker feature_tracker_;
    /// Counts the connected transitions seen; a probe counts as current only when first
    /// seen at the current count.
    uint64_t connection_epoch_ = 0;
    CompanionStatusPacer pacer_;
    /// The last status sent on this connection, serialized; empty when none.
    std::string last_sent_;
    std::vector<ObserverGuard> observers_;
    ui::LvglTimerGuard timer_;
    AsyncLifetimeGuard lifetime_;
};

} // namespace helix
