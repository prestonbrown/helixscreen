# Standalone Dryers: Design

Branch `feature/standalone-dryers`. First native dryer: the Flashforge VDS through the
community Klipper module [ff-vds](https://github.com/DIEHARDave/ff-vds). First plugin API:
`helix.dryer`.

## 1. Intent

A standalone dryer is a filament dryer that is not part of the printer's filament system
(its `AmsBackend`). The typical rig is an AD5X with its IFS filament system and a VDS on a
USB RS-485 adapter, but any Klipper printer with `[ff_vds]` counts, including one with no
filament system at all.

Standalone dryers show and drive exactly like a filament system's heated boxes:

- on the Dryer home widget, one row per dryer zone;
- in the box list ("View all boxes"), grouped after the filament system's boxes;
- on the box screen (`AmsEnvironmentOverlay`), with readings, presets, start, stop, and a
  new **Keep dry** toggle.

A printer with no filament system reaches them from the widget only.

Two kinds of owner register standalone dryers, and nothing above the registry can tell
them apart:

1. **Native provider rows**, in the `zoffset` provider-table shape
   (`.claude/rules/vendor-abstraction.md`). `ff_vds` is the first and only row.
2. **Lua plugins**, through `helix.dryer`.

Out of v1: VDS pause (the device has no resume), port discovery and `VDS_SET_PORT` (they
stay in ff-vds), a drawing of the VDS (`unit-art` skill, follow-up).

## 2. The zone-host abstraction

Today every dryer surface holds the one `AmsBackend*` (`AmsState::get_backend()`) and asks
it `get_environment_zones()`, `dryer_info(*backend, unit)` and `as<IDryer>()`. A zone host
is whoever reports zones and takes their dryer commands. The filament system is one host
(a stateless adapter over `AmsState::get_backend()`); the standalone-dryer registry is the
other. Zones carry their host, so a surface asks the zone's own host and iterates hosts,
not backends.

### 2.1 Measured call sites

| File | Matching lines | After the change |
|---|---|---|
| `src/ui/filament/ui_ams_environment_overlay.cpp` | 32 | 21 go through the zone's host; 11 stay filament-system reads (lane noun, slot materials, unit art, gate chips, queued banner, dryer mirror) behind `zone.host == FilamentSystem` |
| `src/ui/filament/ui_ams_zone_overview_overlay.cpp` | 3 | all 3 through `all_environment_zones()` |
| `src/ui/panel_widgets/dryer_model.cpp` | 2 | `all_environment_zones()` + watch the registry's version subject |
| `src/ui/panel_widgets/dryer_widget.cpp` | 1 | the tap passes the source's host |
| `src/ui/filament/ui_ams_detail.cpp`, `ui_panel_ams_overview.cpp` | 22 | **unchanged**: they draw the filament system's own units, and a standalone dryer is not one |
| `src/printer/ams_state*.cpp` | 5 | unchanged (the dryer mirror is per filament-system unit) |

38 lines in 4 files change; 27 of them route through `IZoneHost`.

### 2.2 Type changes (syntax-checked)

Every header snippet in this section compiled with the tree's own flags
(`-fsyntax-only`, against a shadow include dir holding the modified headers).

**`include/heater_fault.h` (new).** The chamber heater's `chamber::FaultReason` becomes the
shared classification. `chamber_heater_backend.h` deletes its enum and includes this; the
alias keeps every chamber call site as it is.

```cpp
namespace helix {
/// Generic heater fault classification, shared by chamber heaters and dryers. Vendor
/// codes map to one of these at the backend border; the raw vendor string goes to the
/// log and never reaches the UI. Each surface maps a kind to its own words.
enum class HeaterFault { None, Overtemp, SensorFault, CommsLoss, Other };
namespace chamber {
using FaultReason = HeaterFault;
} // namespace chamber
} // namespace helix
```

**`include/ams_drying_types.h`: `DryerInfo` gains** (and includes `heater_fault.h`):

```cpp
    /// Shortest cycle the dryer accepts, in minutes; 0 means one duration step.
    int min_duration_min = 0;

    /// Can the dryer hold its box dry on its own, starting a cycle whenever the box's
    /// humidity passes a limit the dryer keeps? keep_dry is whether that is on now.
    bool supports_keep_dry = false;
    bool keep_dry = false;
    /// Turning keep-dry off also stops a cycle that is running, so the surface asks first.
    bool keep_dry_off_stops_cycle = false;

    /// The dryer does not answer: readings are stale and nothing can be sent.
    bool offline = false;

    /// Faults the dryer reports now, one entry per kind, empty when all is well.
    std::vector<HeaterFault> faults;

    /// Whether a start must be refused: the dryer is offline, or reports a fault that
    /// makes heating unsafe (over-temperature or a sensor it regulates on).
    [[nodiscard]] bool start_blocked() const;   // body inline, as in the scratch copy
```

`clamp_duration()` honors the new floor: `steps = (std::max(minutes, min_duration_min) + step - 1) / step;`.
Existing backends leave every new field at its default, so their behavior is unchanged.

**`include/ams_dryer.h`: `IDryer` gains**, beside `update_drying()`:

```cpp
    /// @brief Turn the dryer's own keep-dry mode on or off for @p unit
    ///
    /// Only a dryer whose get_dryer_info(unit).supports_keep_dry is true implements this.
    virtual AmsError set_keep_dry(int unit, bool on) {
        (void)unit;
        (void)on;
        return AmsErrorHelper::not_supported("Keep dry");
    }
```

**`include/ams_environment_zone.h`** gains the host kind and the standalone-only fields:

```cpp
/// Who reports a zone and takes its dryer commands: the printer's filament system,
/// or a dryer that stands on its own beside it.
enum class ZoneHostKind : int { FilamentSystem = 0, Standalone = 1 };

struct EnvironmentZone {
    // ...existing fields...
    ZoneHostKind host = ZoneHostKind::FilamentSystem;
    std::string device_id;    ///< Standalone: the dryer the zone belongs to; empty otherwise
    std::string device_label; ///< Standalone: the dryer's name, for titles and group headers
    std::string source_note;  ///< Standalone: who drives it ("Plugin: VDS Dryer"); may be empty
    std::string setup_hint;   ///< Standalone: shown while dryer.offline; may be empty
};
```

For a standalone zone, `unit_index` is the registry's **zone handle** (2.4), `gates` is
empty, `heater_name`/`sensor_name` are empty, and `id` is
`"sd/<owner>/<dryer id>/<zone id>"`, stable across a plugin reload.

**`include/zone_host.h` (new)** + `src/printer/zone_host.cpp`:

```cpp
namespace helix {

class IDryer;

class IZoneHost {
  public:
    [[nodiscard]] virtual printer::ZoneHostKind kind() const = 0;

    /// Every zone this host reports when @p unit is -1; otherwise the zones of the
    /// device @p unit belongs to (a filament-system unit, or one standalone dryer).
    [[nodiscard]] virtual std::vector<printer::EnvironmentZone>
    environment_zones(int unit = -1) const = 0;

    /// The dryer state behind @p unit; supported=false when there is none.
    [[nodiscard]] virtual DryerInfo dryer_info(int unit) const = 0;

    /// The command side, or nullptr when this host cannot drive a dryer.
    [[nodiscard]] virtual IDryer* dryer() = 0;

    /// Presets a surface offers for @p unit, before clamping to its limits.
    [[nodiscard]] virtual std::vector<DryingPreset> drying_presets(int unit) const = 0;

  protected:
    ~IZoneHost() = default;
};

/// The host of @p kind, or nullptr while there is none (no filament system).
[[nodiscard]] IZoneHost* zone_host(printer::ZoneHostKind kind);
/// The host that reported @p zone, or nullptr when it is gone.
[[nodiscard]] IZoneHost* zone_host_of(const printer::EnvironmentZone& zone);
/// Every host's zones: the filament system's first, then the native standalone dryers,
/// then plugin dryers in registration order.
[[nodiscard]] std::vector<printer::EnvironmentZone> all_environment_zones();
/// The dryer state behind @p zone from its own host, or unsupported when the host is gone.
[[nodiscard]] DryerInfo zone_dryer_info(const printer::EnvironmentZone& zone);
/// Two zones sit in one device: one filament-system unit, or one standalone dryer.
/// Group headers and "same box" checks key on this rather than unit_index alone.
[[nodiscard]] bool same_device(const printer::EnvironmentZone& a,
                               const printer::EnvironmentZone& b);

} // namespace helix
```

The filament-system adapter (`FilamentSystemZoneHost`, file-local in `zone_host.cpp`) reads
`AmsState::instance().get_backend()` on every call and holds no pointer, so a backend
swap can never leave it dangling. Its methods forward to `get_environment_zones(unit)`,
`helix::dryer_info(*backend, unit)`, `backend->as<IDryer>()` and
`as<IDryer>()->get_drying_presets()` (defaults when it has no `IDryer`).
`zone_host(FilamentSystem)` returns nullptr while there is no backend. `AmsBackend` itself
does not change.

### 2.3 Dryer summary (`include/dryer_summary.h`)

Standalone dryers are **`DryerSourceKind::Box` sources**, not a new kind. To the user a
VDS chamber is a box that dries: it sorts with the boxes, the tile's tap rule
(`tap_for_tile`) already prefers boxes, and a new kind would add a branch to every
`switch` over the kind for no difference in rendering. What differs is only who answers
the tap, so the source and the tap carry the host:

```cpp
struct DryerSource {
    // ...existing fields...
    printer::ZoneHostKind host = printer::ZoneHostKind::FilamentSystem; ///< Box: who the tap asks
};
struct DryerTap {
    DryerTapTarget target = DryerTapTarget::None;
    int unit_index = -1;
    printer::ZoneHostKind host = printer::ZoneHostKind::FilamentSystem;
};
```

`operator==` compares `host`. In `summarize_dryers`:

- the dedup key of a standalone zone is `"zone:" + zone.id` (each VDS chamber has its own
  heater and is its own row; a handle must never collide with a filament-system unit
  number);
- a standalone source's `name` is `zone.device_label` when its device has one zone, else
  `device_label + " " + label` ("Flashforge VDS Chamber A");
- `tap_for_source` of a Box returns `{Environment, unit_index, host}`.

### 2.4 The registry (`include/standalone_dryer.h` (new) + `src/printer/standalone_dryer_registry.cpp`)

```cpp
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
/// Surfaces hear about registry changes at most this often.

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
    std::optional<float> max_temp_c;  ///< narrows Limits::max_temp_c, never widens past it
    std::optional<int> max_minutes;   ///< narrows Limits::max_minutes the same way
    std::optional<std::vector<DryingPreset>> presets;
    std::vector<std::pair<std::string, ZoneReading>> zones; ///< by ZoneSpec::id
};

/// The commands behind a dryer. Each returns success once the command is handed on;
/// the dryer's next reading is what confirms it. set_keep_dry is empty unless the
/// spec claims supports_keep_dry.
struct DryerControl {
    std::function<AmsError(const std::string& zone_id, float temp_c, int minutes)> start;
    std::function<AmsError(const std::string& zone_id)> stop;
    std::function<AmsError(const std::string& zone_id, bool on)> set_keep_dry;
};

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

/// Owner string for a plugin's dryers ("plugin:<id>"); native rows use kNativeOwner.
[[nodiscard]] std::string plugin_owner(const std::string& plugin_id);
inline constexpr const char* kNativeOwner = "native";

/// The registry. Its IDryer unit numbers are zone handles: assigned once per
/// registered zone, never reused in the process, so a surface holding a handle for a
/// zone that has gone gets an error instead of driving a different one.
class StandaloneDryerRegistry final : public IZoneHost,
                                      public IDryer,
                                      public IStandaloneDryerSink {
  public:
    static StandaloneDryerRegistry& instance();

    using GcodeSender = std::function<void(const std::string& script)>;
    /// How native rows' commands leave; the app sends through IMoonrakerAPI.
    void set_gcode_sender(GcodeSender send);

    void init_subjects();
    void deinit_subjects();
    /// Bumps (coalesced) on any change a surface shows.
    [[nodiscard]] lv_subject_t* version_subject();

    /// Replace the native dryers with the rows that match @p hw.
    void on_discovery(const PrinterDiscovery& hw);
    /// Merge one status frame into the native dryers.
    void update_from_status(const nlohmann::json& status);
    /// A printer switch: drop the native dryers. Plugin dryers go with their plugins.
    void reset_printer_scope();

    [[nodiscard]] bool empty() const;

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
    AmsError start_drying(float temp_c, int duration_min, int fan_pct = -1,
                          int unit = 0) override;
    AmsError stop_drying(int unit = 0) override;
    AmsError set_keep_dry(int unit, bool on) override;

    // IStandaloneDryerSink
    [[nodiscard]] bool handled_natively(std::string_view klipper_object) const override;
    [[nodiscard]] std::string add_dryer(const std::string& owner, DryerSpec spec,
                                        DryerControl control) override;
    [[nodiscard]] std::string update_dryer(const std::string& owner,
                                           const std::string& dryer_id,
                                           const DryerReading& reading) override;
    void remove_dryer(const std::string& owner, const std::string& dryer_id) override;
    void remove_owner(const std::string& owner) override;

  private:
    StandaloneDryerRegistry();
    ~StandaloneDryerRegistry();
    struct Zone;
    struct Dryer;
    std::vector<Dryer> dryers_;
    int next_handle_ = 1;
    // + the version subject (helix::Subject via helix::WidgetSubjects, as dryer_model does)
    //   and the coalescing flag
};

} // namespace helix::standalone_dryer
```

Rules the implementation keeps:

- **Main thread only.** Status reaches it from `dispatch_status_frame` (main thread);
  commands come from surfaces; plugin calls come from Lua entries (main thread).
- **Commands are refused, never rewritten, at the last hop.** `start_drying` refuses
  (`AmsErrorHelper::invalid_parameter`) a temperature outside the zone's effective
  `[min_temp_c, max_temp_c]` or minutes outside `[min_minutes, max_minutes]`, and refuses
  any start while `start_blocked()`. Surfaces clamp first through
  `DryerInfo::clamp_temp`/`clamp_duration`, which already makes the value shown the value
  sent. `fan_pct` is ignored (no standalone dryer takes one; `supports_fan_control` false).
- **No reference into `dryers_` survives a control call.** Copy the `std::function` out,
  then call it: a plugin callback runs synchronously up to its first yield and may call
  `d:update()`, `d:remove()` or `register` from inside it.
- **Handles**: `unit_index` of each zone is a handle from `next_handle_++`. An unknown
  handle answers `DryerInfo{.supported=false}` and commands return
  `AmsErrorHelper::not_connected("dryer is gone")`. Replacing a dryer (same owner, same
  id) issues fresh handles; surfaces re-match by zone id, so they follow.
- **Progress for a dryer that reports only time left** (the VDS): the registry keeps a
  `ChamberCycle` per zone and feeds it through `next_chamber_cycle()` from
  `dryer_summary.h`, which is exactly "an appliance that reports minutes left and no
  duration". A cycle the registry saw begin gets `duration_min` from the longest
  remaining time seen; one already running when HelixScreen connected has none and draws
  no ring. A start sent through the registry also records its own `target_temp_c` and
  `duration_min` until the dryer reports otherwise.
- **Presets** (`drying_presets(unit)`): the dryer's own when it has any (spec or the latest
  reading), else `get_default_drying_presets()`. Surfaces clamp them as they do today.
- **Notifications**: any change sets a dirty flag; one `ui::queue_update` per update-queue
  drain bumps the version subject, however many changes landed before it ran. Surfaces observe that one subject.
- **Removal of a running dryer**: when `remove_owner`/`remove_dryer` drops a dryer with an
  active zone, the registry shows one warning toast:
  `"%s stopped. Drying continues on the dryer itself."` with the dryer's name. It sends
  nothing; it has nothing to send with.
- `remove_owner` and `update_from_status` are safe before `init_subjects` and after
  `deinit_subjects` (no subject touch), since a plugin runtime can close during shutdown.

DryerInfo for a standalone zone: `supported=true`, `allows_during_print=true`,
`supports_live_temp=false`, `supports_live_duration=false`, `supports_humidity_target=false`,
`supports_gate_selection=false`, `supports_rotation=false`, limits from the spec narrowed by
the latest reading, `min_duration_min = limits.min_minutes`, plus the readings.

## 3. Native provider table

`include/standalone_dryer_providers.h` + `src/printer/standalone_dryer_providers.cpp`. The
`.cpp` is the **only** file under `src/` and `include/` that names `ff_vds` or a `VDS_*`
command (mock and tests aside).

```cpp
namespace helix::standalone_dryer {

/// {object: [fields]} for every row this printer matches; empty on the rest.
[[nodiscard]] nlohmann::json required_status_objects(const PrinterDiscovery& hw);
/// Whether any row reads @p klipper_object, whatever printer is connected.
[[nodiscard]] bool handles_object(std::string_view klipper_object);
/// The dryers this printer's matched rows provide, ready to register.
[[nodiscard]] std::vector<DryerSpec> native_dryers(const PrinterDiscovery& hw);
/// The commands for native dryer @p dryer_id, sent through @p send.
[[nodiscard]] DryerControl native_control(const std::string& dryer_id,
                                          StandaloneDryerRegistry::GcodeSender send);
/// What @p status says about native dryer @p dryer_id, or nullopt when the frame does
/// not mention its object. Delta-safe: fields the frame leaves out stay disengaged.
[[nodiscard]] std::optional<DryerReading> read_status(const std::string& dryer_id,
                                                      const nlohmann::json& status);

} // namespace helix::standalone_dryer
```

Row shape (file-local):

```cpp
struct Provider {
    const char* id;                                  // dryer id, e.g. "ff_vds"
    const char* object;                              // Klipper status object it reads
    std::vector<std::string> fields;                 // fields subscribed on that object
    bool (*detect)(const PrinterDiscovery& hw);      // object in hw.printer_objects()
    DryerSpec (*spec)();                             // name, zones, base limits, keep-dry
    DryerReading (*read)(const nlohmann::json& object_delta);
    std::string (*start_gcode)(const std::string& zone_id, int temp_c, int minutes);
    std::string (*stop_gcode)(const std::string& zone_id);
    std::string (*keep_dry_gcode)(const std::string& zone_id, bool on); // nullptr: none
};
```

### 3.1 The `ff_vds` row

From ff-vds `README.md` § Commands and § Status, and `python/ffvds/vds.py#chamber_from_values`.

| Item | Value |
|---|---|
| detect | `ff_vds` in `hw.printer_objects()` |
| fields | `connected`, `error`, `bootloader`, `comm_fault`, `max_temp`, `max_minutes`, `config`, `chamber_a`, `chamber_b` (not `raw_status`, `last_update`, `probe`: they change every 2 s poll and would wake the UI for nothing) |
| spec | id `ff_vds`; name `lv_tr("Flashforge VDS")`; zones `a` = `lv_tr("Chamber A")`, `b` = `lv_tr("Chamber B")`; limits 45..85 C, 60..2880 min; `supports_keep_dry=true`; `keep_dry_off_stops_cycle=true` (`ENABLE=0` also stops a running chamber) |
| start | `VDS_DRY CHAMBER=A TEMP=55 MINUTES=480` (zone id upper-cased; any other id refused, nothing sent) |
| stop | `VDS_STOP CHAMBER=A` |
| keep dry | `VDS_AUTO_DEHUMIDIFY CHAMBER=A ENABLE=1` / `ENABLE=0` |

Status mapping (`read`), every read through `json_util` safe accessors, a wrong type reads
as absent:

| ff_vds field | Reading |
|---|---|
| `connected: false` or `bootloader: true` | `offline=true`, `setup_hint` = `lv_tr("The dryer is not answering. Set up ff-vds: %s")` with `github.com/DIEHARDave/ff-vds`; the `error` string goes to the log only |
| `connected: true` and `bootloader: false` | `offline=false` |
| `comm_fault: true` | every zone gets `CommsLoss` |
| `max_temp`, `max_minutes` | `max_temp_c`, `max_minutes` (narrowing only) |
| `config` with `E..J` | presets `PLA` E/F, `PETG` G/H, `ABS` I/J (the VDS's stored preset names); `config: null` leaves presets disengaged, so defaults apply |
| `chamber_x: null` | no zone reading (empty until the first reading after a start) |
| `chamber_x.temperature`, `.humidity` | `temperature_c`, `humidity_pct` |
| `.state == "drying"` | `active=true`, `phase=Unknown`, `remaining_min = remaining_minutes` |
| `.state == "dehumidifying"` | `active=true`, `remaining_min=-1` (keep-dry started it; the VDS gives no end) |
| `.state == "paused"` or `"idle"` | `active=false`, `remaining_min=-1` (paused time keeps counting on the VDS and means nothing) |
| `.humidity_mode` | `keep_dry` |
| `.faults` | `thermistor` and `humidity_sensor` to `SensorFault`, `over_temperature` to `Overtemp`, `fan` to `Other`, unknown names to `Other`; de-duplicated |

`required_status_objects` returns a field list, so the subscription builder merges it the
way it merges `enclosure_top::required_status_objects` (not a `kSubscriptionContributors`
row, which subscribes whole objects).

## 4. Surfaces

### 4.1 Box screen (`AmsEnvironmentOverlay`)

- `show_zone(...)` gains `printer::ZoneHostKind scope_host = FilamentSystem` after
  `scope_unit`; a new member `scope_host_` keeps it, so an empty refresh asks the right host.
- `open_environment_for_unit(int unit_index, printer::ZoneHostKind host = FilamentSystem)`:
  for `Standalone`, the zones are `registry.environment_zones(unit)` (that dryer's zones),
  the selected index is the zone whose `unit_index == unit`, and the presentation rule is
  the existing `select_zone_presentation` (the VDS's two equal chambers get tabs).
- `update_from_backend()` re-matches `zones_` by id against `all_environment_zones()`. A
  **standalone** zone that is no longer there is marked `dryer.offline = true` with
  `setup_hint = lv_tr("The plugin that drives this dryer stopped. A cycle already running continues on the dryer.")`;
  a filament-system zone keeps today's behavior (last values).
- Every `helix::dryer_info(*backend, unit)` / `backend->as<IDryer>()` /
  `get_drying_presets()` in `populate_presets`, `apply_preset`, `handle_start_stop`,
  `handle_apply`, `restart_cycle` and `publish_selected_zone` goes through
  `zone_host_of(zones_[selected_zone_])`.
- Filament-system-only blocks run only when the shown zone's host is `FilamentSystem`:
  `set_dryer_mirror_unit`, the AMS per-unit observers in `on_activate` (a handle must
  never index `AmsState`'s per-unit subjects), unit logo and art, `zone_slot_text`, the
  queued banner, gate chips (`publish_dry_gates`), slot-material comfort rows and
  `auto_select_preset` (a standalone zone has no slots to take a material from, so its
  fields follow the preset the dropdown shows: the first until the user picks another).
- Title: a standalone zone shows `device_label` (tabs carry the zone labels); one chamber shown alone
  of a dryer with several reads `device_label + " " + label`. The
  `slots_text` line shows `source_note` ("Plugin: VDS Dryer"); empty for native dryers.
- `on_activate` also observes the registry's version subject; `on_deactivating` resets it.
- "View all boxes" counts and opens `all_environment_zones()` (no longer gated on a
  backend existing).
- **New subjects and XML** in `ui_xml/ams_environment_overlay.xml`, inside the dryer
  section:
  - `ams_env_overlay_keep_dry_visible` / `ams_env_overlay_keep_dry_on` bound to a reused
    `<setting_toggle_row>` ("Keep dry", description "Starts drying on its own when the box
    gets humid"), callback `on_ams_env_keep_dry_toggled`;
  - `ams_env_overlay_notice_text` / `_visible`: the offline `setup_hint`, or the fault line;
  - `ams_env_overlay_controls_enabled`: 0 while `start_blocked()` (Start, presets, the
    keypad fields disabled); Stop stays enabled unless `offline`.
- Fault words are this surface's own (share the decision, not the pixels):
  `SensorFault` "Sensor fault", `Overtemp` "Over-temperature", `CommsLoss`
  "Connection lost", `Other` "Dryer fault", joined with ", ".
- `handle_keep_dry(bool on)`: off while `dryer.active && dryer.keep_dry_off_stops_cycle`
  asks first through `modal_confirm` ("Turn off Keep dry?", "This also stops the running
  cycle.", Warning, "Turn off") with `on_dismiss` putting the toggle back; then
  `host->dryer()->set_keep_dry(unit, on)`, `notify_ams_error` on failure, `refresh()`.

### 4.2 Box list (`AmsZoneOverviewOverlay`)

- `on_activate` re-matches against `all_environment_zones()`.
- Grouping keys on `same_device()` (`zones_span_units` and the `last_unit` tracking in
  `rebuild_rows`); a standalone group header is `zone.device_label`.
- `overview_subtitle` counts devices (filament-system units plus standalone dryers) as
  Units.
- Row taps already pass the zone itself to `show_zone`; they pass `zone.host` as the scope
  host too.

### 4.3 Dryer home widget

- `dryer_model.cpp#read_sources`: `in.zones = all_environment_zones()`.
- `attach_sources` also watches `StandaloneDryerRegistry::instance().version_subject()`.
- `dryer_widget.cpp#open_source`: `open_environment_for_unit(tap.unit_index, tap.host)`.

The AMS panel, AMS overview cards and AMS detail are unchanged.

## 5. Wiring

| Where | What |
|---|---|
| `src/application/subject_initializer.cpp` | `StandaloneDryerRegistry::instance().init_subjects()` and `set_gcode_sender(...)`: the sender calls `get_moonraker_api()->execute_gcode(script, nullptr, on_error)` at send time; `on_error` marshals with `ui::queue_update` to `NOTIFY_ERROR("{}", lv_tr("Dryer command failed"))` plus the Klipper message |
| `src/application/discovery_steps_core.cpp` | a `standalone_dryers` step (before `status_dispatch`) calling `on_discovery(ctx.hw)`, beside `material_zoffset_step` |
| `src/printer/status_dispatch.cpp#dispatch_status_frame` | `StandaloneDryerRegistry::instance().update_from_status(status)` |
| `src/application/printer_session.cpp` | `reset_printer_scope()` beside `MaterialZOffsetState::reset_printer_scope()` |
| `src/api/moonraker_discovery_sequence.cpp#build_subscription_objects` | `merge_subscription_objects(subscription_objects, helix::standalone_dryer::required_status_objects(hw))` |
| shutdown | `deinit_subjects()` where the other `WidgetSubjects` owners deinit |

## 6. `helix.dryer` Lua API

Binding: `src/plugin/lua_bind_dryer.cpp`, `install_dryer_bindings(PluginContext&)`,
declared in `include/lua_bindings.h`, added to the installer list in
`src/ui/plugin/plugin_host.cpp#load`, all under `#if HELIX_HAS_PLUGINS`. It reaches the
registry only through a new `PluginBackend` member
`standalone_dryer::IStandaloneDryerSink* dryers = nullptr;` (`include/plugin_backend.h`),
set by `make_app_backend()` to `&StandaloneDryerRegistry::instance()`; tests pass a fake.
With `dryers == nullptr` every call raises "helix.dryer is not available".

| Call | Returns | Notes |
|---|---|---|
| `helix.dryer.native(object)` | boolean | true when HelixScreen reads that Klipper object natively (any printer, any time, before or after discovery). `object` is 1-64 bytes of printable ASCII |
| `helix.dryer.register(spec)` | handle | raises with the refusal reason; re-registering an id replaces that dryer; at most 4 per plugin |
| `d:update(t)` | | merges a reading; raises on an invalid one, merging nothing |
| `d:remove()` | | the dryer leaves every surface; its callbacks are released |

`spec` (every key below; an unknown key is an error):

```lua
local d = helix.dryer.register({
    id = "vds",                       -- [a-z0-9_-], 1-48 bytes, unique in this plugin
    name = "VDS Dryer",               -- 1-48 bytes, shown as the device name
    limits = { min_temp = 45, max_temp = 85, min_minutes = 60, max_minutes = 2880 },
    zones = { { id = "a", label = "Chamber A" }, { id = "b", label = "Chamber B" } }, -- 1-4
    presets = { { name = "PLA", temp = 55, minutes = 480 } },   -- optional, at most 8
    keep_dry = { off_stops_cycle = true },                      -- optional: claims keep-dry
    start = function(zone, temp_c, minutes) end,                -- required
    stop = function(zone) end,                                  -- required
    set_keep_dry = function(zone, on) end,                      -- required with keep_dry
})
```

`t` for `d:update` (all optional; `false` clears a reading to "not reported"):

```lua
d:update({
    offline = false, hint = "Check the USB adapter",     -- hint: at most 160 bytes
    max_temp = 80, max_minutes = 1440,                   -- narrow the limits, never widen
    presets = { { name = "PETG", temp = 65, minutes = 480 } },
    zones = {
        a = { temperature = 52.1, humidity = 18, target = 55, remaining = 300,
              duration = 480, state = "drying", keep_dry = true, faults = { "sensor" } },
    },
})
```

`state` is `"idle"`, `"heating"` (drying, climbing), `"holding"` (drying, at target) or
`"drying"` (drying, phase unknown). `faults` names are `"overtemp"`, `"sensor"`,
`"comms"`, `"other"`. Readings: temperature -40..150, humidity 0..100, target within the
limits, minutes 0..2880; anything else raises.

Callbacks: the host calls `start(zone, temp_c, minutes)` with the zone's id, a whole
number of degrees and whole minutes, after it has refused anything outside the limits.
Each runs as its own entry (`LuaRuntime::invoke`) under the plugin's time budget and its
own permissions, so it may yield (`helix.gcode`). The return value is ignored: the host
reports "Drying started" when the call is handed on, and the plugin's next `d:update` is
what the screen shows. A callback that raises counts toward the plugin's error limit. A
plugin that wants to say a command failed calls `helix.ui.toast` itself.

The plugin's dryers are registered under owner `plugin:<id>`, and the host sets
`source_note` to `"Plugin: <manifest name>"`; a plugin cannot set or clear it.

ff-vds's own plugin skips registering with:

```lua
if not (helix.dryer and helix.dryer.native("ff_vds")) then register_vds() end
```

Docs: a `helix.dryer` subsection in `docs/devel/PLUGIN_DEVELOPMENT.md` § 8, its limits in
§ 10, and the `examples/plugins/demo-dryer` worked example in § 12.

## 7. Threat check: `helix.dryer`

Plugin code can reach heaters through this API, so it gets the network-facing check.

**Who may call what.** Registering, updating and removing a dryer, and `native()`, need no
permission: they put rows on HelixScreen's own screens and command nothing. Commands
reach hardware only through the plugin's own callbacks, which run under the plugin's own
permissions: `helix.gcode` needs `gcode`, `helix.http` needs `http`, and the printer's own
host is refused to `helix.http` (`include/plugin_backend.h#plan_http_target`). A plugin
without those permissions can register a dryer whose Start does nothing. So no new
permission and no new consent line: `helix.dryer` adds no reach a plugin does not already
have, and the user's grant of `gcode` already reads as full control of the printer.

**Impersonation.** A plugin could name its dryer like a native one. Every plugin dryer
shows the host-set `source_note` ("Plugin: <manifest name>") on the box screen, and
plugin dryers sort after native ones in `all_environment_zones()`.

**Bounds.** The host validates, and the host refuses. Three layers, outermost first:

1. `validate_spec` rejects declared limits outside the absolute host ceiling,
   **120 C and 48 h** (`kHostMaxTempC`, `kHostMaxMinutes`). 120 C is above every desktop
   filament dryer we know of (the VDS stops at 85 C, PA and PC dry at 80 to 90 C), so it
   never constrains real hardware, and it stops a plugin bug (a Fahrenheit value, a
   decidegree) from reaching a heater as 250. 48 h is the VDS's own maximum and two days
   past any drying schedule.
2. Surfaces clamp to the zone's limits (declared, narrowed by readings) through
   `DryerInfo::clamp_temp`/`clamp_duration`, so what the user sees is what is sent.
3. `StandaloneDryerRegistry::start_drying` refuses, without calling the callback,
   anything outside those limits, and any start while `start_blocked()`.

A plugin can still send anything it likes through `helix.gcode` on its own; the bounds
protect against HelixScreen's UI sending something the dryer's owner did not declare,
not against the plugin itself, which the `gcode` grant already trusts.

**Fault, disable, unload, hot reload.** All four go through `PluginHost::unload`, which
destroys the runtime; the binding's `rt.on_close` closer calls
`sink->remove_owner("plugin:<id>")`. The registry then drops the dryers and every
`DryerControl` closure, bumps its version, and surfaces refresh:

- the widget and the box list lose the rows;
- an open box screen keeps the zone it was showing, marked offline with "The plugin that
  drives this dryer stopped. A cycle already running continues on the dryer.", and its
  controls disabled. No control is left that calls into the dead runtime: the closures
  are gone, and each closure also checks the runtime's `LifetimeToken` and `faulted()`
  before `invoke`, which covers the window between a fault and the deferred unload.
- HelixScreen sends nothing to the dryer: it has no command of its own, only the plugin's.
  The dryer keeps running on its own. The user learns it from the registry's warning
  toast when an active dryer leaves ("<name> stopped. Drying continues on the dryer
  itself.") beside PluginHost's existing "Plugin disabled" toast on a fault, and from the
  box screen's notice.
- A hot reload is unload then load: the new runtime registers the same ids, the zone ids
  (`sd/plugin:<id>/<dryer>/<zone>`) match again, and an open box screen picks the dryer
  back up on its next refresh with fresh handles.

**Rates.** No hard rate limit on `d:update`. Each update is validated and merged in
O(zones x fields) inside the plugin's own entry, so its CPU cost is bounded by the
plugin's 50 ms entry budget; the version bump that wakes surfaces is coalesced to one per
update-queue drain, so a plugin updating in a loop costs one surface refresh per main-loop
pass, and its updates run inside its own budgeted entries. The registry shows a toast only on removal of an active dryer, never
on a reading, so a plugin cannot use readings to flood toasts.

**Size and count.** 4 dryers per plugin, 4 zones per dryer, 8 presets, 8 faults per zone;
ids 1-48 bytes of `[a-z0-9_-]`; names and labels 1-48 bytes of valid UTF-8 with no
control characters; hint at most 160 bytes. A plugin's registry footprint is therefore
under 8 KB of C++ heap, which is why it is not charged to `memory_mb`.

**Validation before storage.** `validate_spec` and `validate_reading` run before anything
is stored or merged; a refusal stores nothing and raises in Lua with the reason. Numbers
must be finite; NaN only through `false` (clear).

**Threads.** Every binding entry and every callback runs on the main thread; the registry
is main-thread only; `forbid_in_check` refuses `register`, `update` and `remove` inside a
menu check.

**Revert.** Revert the branch's commits. Nothing is persisted: the registry is in memory,
no settings key or config migration is added, and keep-dry state lives on the dryer.
Plugins that use `helix.dryer` guard on `if helix.dryer then`, so they keep loading on a
build without it.

## 8. Mock

`src/mock/moonraker_client_mock_ff_vds.cpp` (new), in the purifier mock's shape
(`src/mock/moonraker_client_mock_purifier.cpp`):

- `HELIX_MOCK_FF_VDS=1` adds `ff_vds` to discovery's objects
  (`moonraker_client_mock_discovery.cpp`), and its status to both object-query paths in
  `moonraker_client_mock_objects.cpp`. `=offline` reports `connected: false` with
  `error: "no answer on /dev/ttyUSB0"`. `=fault` reports chamber B with
  `faults: ["thermistor"]`. Unset: no `ff_vds`, so every existing persona and the
  subscription-parity goldens stay as they are.
- State: per chamber `state`, `temperature` (room 24 C, climbing 1 C per simulated 10 s
  toward the target while drying), `humidity` (40, falling 1 per simulated minute while
  drying), `remaining_minutes` (counting down under `--sim-speed`), `humidity_mode`;
  `config` `{A:50, B:30, C:true, D:true, E:50, F:480, G:60, H:480, I:80, J:480}` (the VDS
  factory defaults); `max_temp: 85`, `max_minutes: 2880`.
- G-code (`moonraker_client_mock_gcode.cpp` dispatch): `VDS_DRY`, `VDS_STOP`,
  `VDS_AUTO_DEHUMIDIFY` with ff-vds's own range errors (`!! ff_vds: TEMP must be 45..85`)
  and `CHAMBER=BOTH`. A chamber reaching 0 goes idle.
- Documented in `docs/devel/MOCK_ENVIRONMENT_VARIABLES.md`.
- `HELIX_MOCK_AMS=none HELIX_MOCK_FF_VDS=1 ./build/bin/helix-screen --test` is the
  no-filament-system rig; with the AD5X persona and IFS it is the typical rig.

`examples/plugins/demo-dryer/` (new): `manifest.json` (no permissions), `main.lua`
registering one simulated dryer ("Demo Dryer", one zone, limits 40..70 C, 30..720 min,
keep-dry claimed) whose callbacks run a timer that updates the reading, and a README. It
is the API's worked example and the fixture for the end-to-end test.

## 9. Files

| File | Change |
|---|---|
| `include/heater_fault.h` | new: `HeaterFault` + `chamber::FaultReason` alias |
| `include/chamber_heater_backend.h` | enum removed, includes `heater_fault.h` |
| `include/ams_drying_types.h` | `DryerInfo` fields 2.2; `clamp_duration` floor |
| `include/ams_dryer.h` | `IDryer::set_keep_dry` |
| `include/ams_environment_zone.h` | `ZoneHostKind`; zone host fields |
| `include/zone_host.h`, `src/printer/zone_host.cpp` | new: `IZoneHost`, adapter, free functions |
| `include/standalone_dryer.h`, `src/printer/standalone_dryer_registry.cpp` | new: registry, validation |
| `include/standalone_dryer_providers.h`, `src/printer/standalone_dryer_providers.cpp` | new: provider table, `ff_vds` row |
| `include/dryer_summary.h` | `host` on source and tap; standalone key and name |
| `include/ui_zone_presentation.h`, `src/ui/filament/ui_zone_presentation.cpp` | `zones_span_units` on `same_device` |
| `include/ui_ams_environment_overlay.h`, `src/ui/filament/ui_ams_environment_overlay.cpp` | 4.1 |
| `ui_xml/ams_environment_overlay.xml` | keep-dry row, notice line, controls-enabled bindings |
| `src/ui/filament/ui_ams_zone_overview_overlay.cpp` | 4.2 |
| `src/ui/panel_widgets/dryer_model.cpp`, `dryer_widget.cpp` | 4.3 |
| `src/printer/status_dispatch.cpp`, `src/application/discovery_steps_core.cpp`, `printer_session.cpp`, `subject_initializer.cpp` | wiring, 5 |
| `src/api/moonraker_discovery_sequence.cpp` | subscription merge |
| `include/plugin_backend.h`, `src/plugin/plugin_backend_app.cpp` | `dryers` sink member |
| `include/lua_bindings.h`, `src/plugin/lua_bind_dryer.cpp`, `src/ui/plugin/plugin_host.cpp` | binding + installer |
| `src/mock/moonraker_client_mock_ff_vds.cpp`, `include/mock/moonraker_client_mock_impl.h`, `src/mock/moonraker_client_mock_{discovery,objects,gcode}.cpp` | mock 8 |
| `examples/plugins/demo-dryer/*` | example plugin |
| `firmware/helixscreen-esp32/components/helixapp/app_srcs.txt` | `zone_host.cpp`, `standalone_dryer_registry.cpp`, `standalone_dryer_providers.cpp` |
| `firmware/helixscreen-esp32/components/helixapp/app_srcs_excluded.txt` | `lua_bind_dryer.cpp`, `moonraker_client_mock_ff_vds.cpp` |
| `ui_xml/translations/*.xml` | every new string, all locales (`scripts/translation_sync.py`) |
| `docs/devel/FILAMENT_ENVIRONMENT_ZONES.md` | a "Zone hosts and standalone dryers" section |
| `docs/devel/FILAMENT_MANAGEMENT.md` § Dryer | keep-dry, faults, offline, `min_duration_min` |
| `docs/devel/PLUGIN_DEVELOPMENT.md` | `helix.dryer` (§ 8, § 10, § 12) |
| `docs/devel/MOCK_ENVIRONMENT_VARIABLES.md` | `HELIX_MOCK_FF_VDS` |
| `.claude/rules/vendor-abstraction.md` | `helix::standalone_dryer` in the provider-table list |
| tests | section 10 |

**ESP32.** The dryer surfaces, `status_dispatch.cpp`, `discovery_steps_core.cpp` and
`ams_backend.cpp` are in the firmware's source manifest, so the three new `src/printer`
files must join `app_srcs.txt` (`scripts/check_esp32_app_srcs.py` fails a file in
neither list). The firmware builds with `HELIX_HAS_PLUGINS=0` and excludes every
`lua_bind_*.cpp`, so `helix.dryer` does not exist there and `lua_bind_dryer.cpp` goes to
`app_srcs_excluded.txt`; the native VDS path works on ESP32 like any other status object.
The new code uses no exceptions (`json_util` safe accessors, `parse_leading` for numbers),
no RTTI and no `std::regex`. ESP32 compiles are CI's.

## 10. Test plan

Tests pin behavior, not copy. Every case stays under 100 ms. Each new case is seen red once
by breaking the line it pins, on the merged tree.

**`tests/unit/test_standalone_dryer_registry.cpp` `[standalone_dryer]`** (new)
- `validate_spec` refuses, each with a non-empty reason: id `"VDS"`; a 49-byte id; 0 zones;
  5 zones; zone ids `a`,`a`; `max_temp_c` 121; `min_temp_c` 90 over `max_temp_c` 85;
  `max_minutes` 2881; 9 presets; a 49-byte preset name; `keep_dry_off_stops_cycle` without
  `supports_keep_dry`. A VDS-shaped spec (45..85, 60..2880, zones a/b) passes.
- A fifth dryer from one owner is refused; another owner's first is stored.
- `start_drying(86, 480, handle)` and `start_drying(55, 59, handle)` return
  `INVALID_PARAMETER` and never call `control.start`; `start_drying(55, 480, handle_b)` calls
  it once with `("b", 55, 480)`.
- A start while the zone reports `SensorFault` or `offline` is refused without a call; a zone
  reporting only `Other` starts.
- Handles: register, take zone b's handle, `remove_owner`, register again: the new handles
  differ, and `start_drying(old handle)` errors without calling anything.
- Merge: a reading with `temperature_c` 41.5, then one with only `humidity_pct` 23, leaves
  both; an engaged NaN temperature clears it (`has_temperature()` false).
- `max_temp_c` 70 narrows (`clamp_temp(85)` is 70); 100 leaves 85.
- `set_keep_dry` on a dryer without the capability is `NOT_SUPPORTED` and calls nothing.
- A callback that calls `remove_owner` from inside `start` does not crash (copy-out rule).
- Progress: remaining 300 then 290 on a cycle seen to start gives `duration_min` 300 and
  progress 3 %; a first reading already active gives no duration.
- Version subject (`LVGLTestFixture`): ten updates inside one tick bump it once.
- `remove_owner` before `init_subjects` and after `deinit_subjects` is a no-op.

**`tests/unit/test_standalone_dryer_providers.cpp` `[standalone_dryer][providers]`** (new)
- `required_status_objects` on discovery with `ff_vds` returns exactly the nine fields of
  3.1; without it, an empty object. `handles_object("ff_vds")` true, `"ff_vds2"` false.
- `native_dryers` gives one spec, zones `a`/`b`, limits 45..85 and 60..2880, keep-dry with
  off-stops.
- `read_status` on `{"ff_vds":{"chamber_a":{"state":"drying","temperature":52,"humidity":18,"remaining_minutes":300,"humidity_mode":true,"faults":[]}}}`:
  zone a active, remaining 300, keep_dry true; no zone b entry.
- Faults `["thermistor","fan","over_temperature","humidity_sensor"]` give
  `{SensorFault, Other, Overtemp}`; `comm_fault: true` gives every zone `CommsLoss`.
- `connected: false` and `bootloader: true` each give `offline` and a non-empty hint.
- `dehumidifying` is active with remaining -1; `paused` is inactive.
- `config` E..J 55/480, 65/480, 80/480 give three presets with those values; `config: null`
  leaves presets disengaged.
- `chamber_a: "x"` and `temperature: "hot"` read as absent, no crash; a frame without
  `ff_vds` is nullopt.
- `native_control`: `start("b",55,480)` sends exactly `VDS_DRY CHAMBER=B TEMP=55 MINUTES=480`;
  `stop("a")` `VDS_STOP CHAMBER=A`; keep-dry off `VDS_AUTO_DEHUMIDIFY CHAMBER=A ENABLE=0`;
  zone `"c"` sends nothing and errors.

**`tests/unit/test_zone_host.cpp` `[zone_host]`** (new): `all_environment_zones()` lists the
mock backend's zones then a registered dryer's; with no backend, only the dryer's;
`zone_host_of` picks each zone's host; `same_device` true for VDS a/b, false for VDS a and
AMS unit 0 even when the handle equals 0; `zone_dryer_info` of a removed zone is
unsupported.

**Extended**
- `tests/unit/test_dryer_summary.cpp` `[dryer][summary]`: two standalone zones are two Box
  sources with host `Standalone` (not deduped); a standalone handle equal to an AMS unit
  index does not dedup against it; `tap_for_source` carries host and handle.
- `tests/unit/test_dryer_model.cpp` `[dryer][model]`: with no filament system, a registered
  dryer makes the model available; a registry update moves the model's version.
- `tests/unit/test_ams_environment_overlay_zones.cpp` `[ams][zones][overlay]`:
  `open_environment_for_unit(handle_b, Standalone)` shows two tabs with chamber b selected;
  Start sends `("b", clamped temp, minutes)` to the registry's control; the keep-dry row is
  visible only with `supports_keep_dry`; turning it off while active with off-stops opens a
  confirm and sends nothing until it is confirmed, and a dismiss puts the toggle back;
  `offline` sets controls-enabled 0 and shows the notice; removing the owner while the
  screen is open disables controls and keeps the zone; a standalone zone never moves the
  AMS dryer mirror unit.
- Zone overview (same file or its own): AMS two zones plus VDS two: four rows, headers on
  rows 0 and 2, row 2's header is the device label.
- `tests/unit/test_moonraker_subscription_fields.cpp`: discovery with `ff_vds` subscribes it
  with the field list.
- `tests/unit/test_chamber_heater_backend.cpp`: unchanged and still green through the alias.

**Lua** `tests/unit/test_lua_bindings_dryer.cpp` `[plugin][lua_bindings_dryer]` (new),
`BoundRuntime({&install_dryer_bindings})` with a fake sink: `register` hands the sink owner
`plugin:<id>`, the spec, and `source_note` from the manifest name; a spec with an unknown
key, a missing `stop`, or `keep_dry` without `set_keep_dry` raises naming it; `update`
converts `false` to a clear and raises on `humidity = 140`; the sink invoking
`control.start` runs the Lua `start` with `("a", 55, 480)`; a `start` that raises three
times faults the runtime; after the runtime closes, the sink saw `remove_owner` and the
held `control.start` returns an error without invoking; `register` inside a menu check
raises; `native` returns the sink's answer.

**End to end** `tests/unit/test_example_plugin_demo_dryer.cpp` `[plugin][demo_dryer]`: the
host loads `examples/plugins`, the registry holds one dryer with one zone; a start through
the registry turns the zone active after `process_lvgl`; unload empties the registry.

**Mock** `[mock][ff_vds]`: with `HELIX_MOCK_FF_VDS=1`, discovery lists `ff_vds`;
`VDS_DRY CHAMBER=A TEMP=55 MINUTES=480` makes `chamber_a` drying with 480 left; `VDS_STOP`
idles it; `TEMP=90` answers an error line and changes nothing.

Finish (once, on the merged tree): `make t F='[standalone_dryer],[zone_host],[dryer],[ams][zones],[plugin][lua_bindings_dryer],[plugin][demo_dryer],[mock][ff_vds]'`
(helix-tests takes several specs as one comma-joined argument), one screenshot each of the
box screen with the VDS (tabs, keep-dry row), the offline notice, the box list with IFS
plus VDS, and the widget with no filament system, then one `make land-gate`.

## 11. Lanes

Four Sonnet agents, each in its own worktree from `feature/standalone-dryers`. Per the
verification cadence, lanes B to D only syntax-check (`scripts/syntax_check.py`) and
commit; tags run once on the merged tree. Every brief carries the cadence table, forbids
editing the session progress file, and names all locales for new strings.

| Lane | Owns | Starts from |
|---|---|---|
| **A: core** | `heater_fault.h`, `chamber_heater_backend.h`, `ams_drying_types.h`, `ams_dryer.h`, `ams_environment_zone.h`, `zone_host.*`, `standalone_dryer*.{h,cpp}`, the wiring rows of section 5, ESP32 manifest, registry/provider/zone-host tests, `FILAMENT_*` docs, vendor-abstraction rule | the branch. **First commit: the headers of 2.2, 2.4 and 3 exactly as written, `.cpp` files with empty bodies that compile.** Lanes C and D branch from that commit |
| **B: mock** | `moonraker_client_mock_ff_vds.cpp` and the mock files of section 8, `MOCK_ENVIRONMENT_VARIABLES.md`, the `[mock][ff_vds]` test | the branch (needs only ff-vds's object shape) |
| **C: surfaces** | `dryer_summary.h`, `ui_zone_presentation.*`, both environment overlays, the overlay XML, `dryer_model.cpp`, `dryer_widget.cpp`, translations, the extended surface tests | lane A's header commit |
| **D: plugin API** | `plugin_backend.h`, `plugin_backend_app.cpp`, `lua_bindings.h`, `lua_bind_dryer.cpp`, `plugin_host.cpp` installer line, `examples/plugins/demo-dryer/`, `PLUGIN_DEVELOPMENT.md`, the Lua and end-to-end tests | lane A's header commit |

Overlaps: none on files. C and D both read the lane A headers and change none of them; a
header change C or D needs goes back to lane A. Translations are C's alone (D's demo
plugin is English).

Merge order: **A, B, D, C**. A first (everything depends on it); B next (independent, and
it gives the merged tree a runnable `--test` VDS for C's screenshots); D before C because
it is smaller and touches only the plugin layer; C last. Then the finish of section 10.

## 12. Decisions and open risks

Decisions this design makes:

1. Standalone dryers are `DryerSourceKind::Box` sources with a host tag, not a new kind.
2. A standalone zone's `unit_index` is a never-reused registry handle, so a stale view errors
   instead of driving another dryer.
3. `FaultReason` becomes the shared `helix::HeaterFault` (alias kept); a fan fault maps to
   `Other`, since the enum has no fan kind and the decision says reuse.
4. Start is refused while a dryer reports an over-temperature or sensor fault, or is offline.
5. `helix.dryer.native()` answers from the provider table alone, independent of discovery,
   because plugins load before discovery finishes.
6. Absolute host ceiling 120 C / 48 h; the host refuses rather than clamps at the last hop.
7. No new plugin permission.

Open risks:

- **G-code guards.** While spools lie on the bed (the bed-drying latch) the app's G-code path
  refuses commands the latch does not allow; whether `VDS_DRY` passes needs a check against
  `src/api/moonraker_gcode_guards.cpp` before lane A finishes. A dryer beside the printer
  should not be blocked by the bed latch.
- **Translated labels go stale.** The native row's zone labels are translated when discovery
  registers them; a language change shows the old words until the next discovery.
- **No art.** The box screen shows no picture for a standalone dryer in v1; the halo stays
  off with it.
- **ff-vds plugin overlap.** Until ff-vds's plugin checks `helix.dryer.native("ff_vds")`, a
  user with both sees the VDS twice (our rows and the plugin's tile). The check is one line
  in their `main.lua`.
- **A VDS reconnect mid-cycle** reads as a cycle already running: no progress ring until the
  next cycle HelixScreen sees start.
