// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Filament dryers that stand beside the printer rather than inside its filament
// system. Two kinds of owner register them: native provider rows
// (standalone_dryer_providers.h, fed by Klipper status) and Lua plugins
// (helix.dryer). Above this registry nothing knows which owner, or which vendor,
// a dryer came from. Main thread only.

#include "ams_dryer.h"
#include "ams_error.h"
#include "core/observer_guard.h"
#include "json_fwd.h"
#include "zone_host.h"

#include <cstddef>
#include <functional>
#include <lvgl.h>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace helix {
class PrinterDiscovery;
} // namespace helix

namespace helix::standalone_dryer {

/// The highest temperature and longest cycle any standalone dryer may be sent,
/// whatever its owner declares.
inline constexpr float kHostMaxTempC = 120.0f;
inline constexpr int kHostMaxMinutes = 48 * 60;

inline constexpr size_t kMaxDryersPerOwner = 4;
inline constexpr size_t kMaxZonesPerDryer = 4;
inline constexpr size_t kMaxPresetsPerDryer = 8;
inline constexpr size_t kMaxFaultsPerZone = 8;
inline constexpr size_t kMaxIdBytes = 48;    ///< `[a-z0-9_-]`, 1..48
inline constexpr size_t kMaxLabelBytes = 48; ///< dryer, zone and preset names
inline constexpr size_t kMaxHintBytes = 160; ///< setup_hint

/// What a dryer accepts. Validated into [0, kHostMaxTempC] and [1, kHostMaxMinutes]
/// with min <= max before anything is stored.
struct Limits {
    float min_temp_c = 0.0f;
    float max_temp_c = 0.0f;
    int min_minutes = 1;
    int max_minutes = 0;
};

struct ZoneSpec {
    std::string id;    ///< unique within its dryer
    std::string label; ///< "Chamber A"
};

/// One dryer as its owner registers it.
struct DryerSpec {
    std::string id;          ///< unique within its owner
    std::string name;        ///< the device's name on screen
    std::string source_note; ///< who drives it, filled by the owner kind, never by a plugin
    std::string drawing;     ///< the unit drawing (a UnitShell id) that shows it; empty for none
    Limits limits;
    std::vector<DryingPreset> presets; ///< empty: the default presets, clamped to limits
    bool supports_keep_dry = false;
    bool keep_dry_off_stops_cycle = false;
    std::vector<ZoneSpec> zones; ///< 1..kMaxZonesPerDryer
};

/// What changed in one zone. A disengaged field keeps the last value; an engaged NaN
/// (or -1 for the minutes fields) clears the reading to "not reported".
struct ZoneReading {
    std::optional<float> temperature_c;
    std::optional<float> humidity_pct;
    std::optional<float> target_temp_c;
    std::optional<int> remaining_min;
    std::optional<int> duration_min;
    std::optional<bool> active;
    std::optional<DryingPhase> phase;
    std::optional<bool> keep_dry;
    std::optional<std::vector<HeaterFault>> faults;
};

/// What changed in one dryer, merged into the stored state field by field.
struct DryerReading {
    std::optional<bool> offline;
    std::optional<std::string> setup_hint;
    std::optional<float> max_temp_c; ///< narrows Limits::max_temp_c, never widens past it
    std::optional<int> max_minutes;  ///< narrows Limits::max_minutes the same way
    std::optional<std::vector<DryingPreset>> presets;
    /// Faults of the dryer as a whole (a lost link), reported on every zone beside the
    /// zone's own. Disengaged keeps the last; engaged empty clears them.
    std::optional<std::vector<HeaterFault>> dryer_faults;
    std::vector<std::pair<std::string, ZoneReading>> zones; ///< by ZoneSpec::id
};

/// The commands behind a dryer. Each returns success once the command is handed on;
/// the dryer's next reading is what confirms it. set_keep_dry is empty unless the
/// spec claims supports_keep_dry.
struct DryerControl {
    std::function<AmsError(const std::string& zone_id, int temp_c, int minutes)> start;
    std::function<AmsError(const std::string& zone_id)> stop;
    std::function<AmsError(const std::string& zone_id, bool on)> set_keep_dry;
};

/// A Klipper object name a plugin may ask about (`helix.dryer.native`, a widget's
/// `hidden_when_native`): 1 to 64 printable ASCII bytes.
inline constexpr size_t kMaxNativeObjectBytes = 64;
[[nodiscard]] inline bool is_valid_native_object(std::string_view object) {
    if (object.empty() || object.size() > kMaxNativeObjectBytes)
        return false;
    for (unsigned char c : object) {
        if (c < 0x20 || c >= 0x7f)
            return false;
    }
    return true;
}

/// Why @p spec cannot be stored, or empty when it can. The one rule every owner's
/// registration passes through.
[[nodiscard]] std::string validate_spec(const DryerSpec& spec);

/// Why @p reading cannot be merged into a dryer registered as @p spec, or empty.
[[nodiscard]] std::string validate_reading(const DryerSpec& spec, const DryerReading& reading);

/// The side of the registry a plugin binding reaches, through PluginBackend::dryers.
class IStandaloneDryerSink {
  public:
    /// Whether a native provider row reads @p klipper_object, on any printer. Answers
    /// the same before and after discovery, so a plugin may ask while it loads.
    [[nodiscard]] virtual bool handled_natively(std::string_view klipper_object) const = 0;
    /// Empty on success, else why the registration was refused (nothing is stored).
    /// A spec whose id @p owner already registered replaces that dryer.
    [[nodiscard]] virtual std::string add_dryer(const std::string& owner, DryerSpec spec,
                                                DryerControl control) = 0;
    /// Empty on success, else why the reading was refused (nothing is merged).
    [[nodiscard]] virtual std::string update_dryer(const std::string& owner,
                                                   const std::string& dryer_id,
                                                   const DryerReading& reading) = 0;
    virtual void remove_dryer(const std::string& owner, const std::string& dryer_id) = 0;
    /// Drops every dryer @p owner registered and every command closure it supplied.
    virtual void remove_owner(const std::string& owner) = 0;

  protected:
    ~IStandaloneDryerSink() = default;
};

/// Owner string for a plugin's dryers; native rows use kNativeOwner.
[[nodiscard]] std::string plugin_owner(const std::string& plugin_id);
inline constexpr const char* kNativeOwner = "native";

/// The registry. Its IDryer unit numbers are zone handles: assigned once per
/// registered zone, never reused in the process, so a surface holding a handle for a
/// zone that has gone gets an error instead of driving a different one.
class StandaloneDryerRegistry final : public IZoneHost, public IDryer, public IStandaloneDryerSink {
  public:
    static StandaloneDryerRegistry& instance();

    /// Returns whether the script was handed on; false when there is nowhere to send it.
    using GcodeSender = std::function<bool(const std::string& script)>;
    /// How native rows' commands leave; the app sends through IMoonrakerAPI.
    void set_gcode_sender(GcodeSender send);

    void init_subjects();
    void deinit_subjects();
    /// Bumps once per update-queue drain when anything a surface shows changed.
    [[nodiscard]] lv_subject_t* version_subject();
    /// Lifetime to hand observe<int>() for version_subject(): it ends when the subject is
    /// deinitialized.
    [[nodiscard]] SubjectLifetime subjects_lifetime() const;

    /// Replace the native dryers with the rows that match @p hw.
    void on_discovery(const PrinterDiscovery& hw);
    /// Merge one status frame into the native dryers.
    void update_from_status(const nlohmann::json& status);
    /// A printer switch: drop the native dryers. Plugin dryers go with their plugins.
    void reset_printer_scope();

    [[nodiscard]] bool empty() const;

    /// Command tokens of the native dryers registered now, for the spool latch's
    /// allowlist; empty when this printer has none.
    [[nodiscard]] std::vector<std::string> native_command_tokens() const;
    /// Told the native tokens each time the native dryers change (discovery, printer
    /// switch), so a send-layer allowlist follows the registry.
    using TokensSink = std::function<void(std::vector<std::string>)>;
    void set_native_tokens_sink(TokensSink sink);

    // IZoneHost
    [[nodiscard]] printer::ZoneHostKind kind() const override {
        return printer::ZoneHostKind::Standalone;
    }
    [[nodiscard]] std::vector<printer::EnvironmentZone>
    environment_zones(int unit = -1) const override;
    [[nodiscard]] DryerInfo dryer_info(int unit) const override;
    [[nodiscard]] IDryer* dryer() override {
        return this;
    }
    [[nodiscard]] std::vector<DryingPreset> drying_presets(int unit) const override;

    // IDryer
    [[nodiscard]] DryerInfo get_dryer_info(int unit = 0) const override;
    AmsError start_drying(float temp_c, int duration_min, int fan_pct = -1, int unit = 0) override;
    AmsError stop_drying(int unit = 0) override;
    AmsError set_keep_dry(int unit, bool on) override;

    // IStandaloneDryerSink
    [[nodiscard]] bool handled_natively(std::string_view klipper_object) const override;
    [[nodiscard]] std::string add_dryer(const std::string& owner, DryerSpec spec,
                                        DryerControl control) override;
    [[nodiscard]] std::string update_dryer(const std::string& owner, const std::string& dryer_id,
                                           const DryerReading& reading) override;
    void remove_dryer(const std::string& owner, const std::string& dryer_id) override;
    void remove_owner(const std::string& owner) override;

    /// Storage types, defined in the registry's .cpp; public so its file-local helpers
    /// can take them.
    struct Zone;
    struct Dryer;

  private:
    StandaloneDryerRegistry();
    ~StandaloneDryerRegistry();
    /// A dryer that left while it was drying.
    struct RemovedDryer {
        std::string owner;
        std::string id;
        std::string name;
    };
    /// Queues a toast for each of @p removed that is not registered again by the time the
    /// queue runs. The list rides with the callback, so a dropped callback leaves nothing behind.
    void announce_removed(std::vector<RemovedDryer> removed);
    std::vector<Dryer> dryers_;
    int next_handle_ = 1;
};

} // namespace helix::standalone_dryer
