# Tip Forming Tuner (#2187): implementation plan

Calibration -> Tip Forming: pick a lane, see suggested tip forming values beside a
to-scale side view of the hotend, then run passes (load, form the tip, unload, eject),
judge each tip against four pictures, adjust, and save to the firmware config. Design
direction approved in #2187; mockups on `mock/lane-recovery-designs`
(`docs/devel/mockups/lane-recovery/d2-*.png`).

## What the firmware gives us (AFC, read at `ed25cfa`)

`extras/AFC_form_tip.py`:

| Command | What it does |
|---|---|
| `SET_TIP_FORMING KEY=value ...` | Sets any of the 15 values at runtime. Never writes the config; a restart loses it. `USE_SKINNYDIP` is true only for the text "true". |
| `GET_TIP_FORMING` | Prints the values to the console (`logger.raw`). No `get_status()`, so nothing in Moonraker's object status. |
| `TEST_AFC_TIP_FORMING` | Runs `tip_form()` with no unload around it. |

`tip_form()` in order: ramming (only when `ramming_volume > 0`), a 15 mm pull at
`unloading_speed_start`, the rest of `cooling_tube_position + cooling_tube_length` at
`unloading_speed` (70/20/10% at 1.0/0.5/0.3 of it), **then** the `toolchange_temp` wait
(no wait when skinnydip is on), then `cooling_moves` pairs of `+length`/`-length` between
depth `position` and `position + length`, then the optional skinny dip, then the original
target back. So `toolchange_temp` only cools the cooling moves; the separation pull
always runs at the print temperature.

`TOOL_UNLOAD` calls `tip_form()` itself when `[AFC] form_tip: True` and
`form_tip_cmd: AFC` (`AFC.py#do_tool_cut_tip_form`, after the park). `AFC_TOGGLE_MACRO
FORM_TIP=0/1` switches that at runtime. Load and unload heat to the lane's material
temperature themselves (`AFC.py#_check_extruder_temp`), so the forming temperature is
AFC's choice, not ours.

**Persistence: AFC has no save path for tip forming.** `AFC_functions.py#ConfigRewrite`
exists and other calibrations use it, but no tip forming command calls it. It also
matches keys with `line.startswith(rawkey)`, so a rewrite of `unloading_speed` would hit
an `unloading_speed_start` line first; an upstream `SAVE=1` would need that fixed.
HelixScreen therefore writes the file itself through the AFC backend's existing
`AfcConfigManager` (`AFC/AFC.cfg`, the file it already edits for `purge_length`), and
applies the same values at runtime with `SET_TIP_FORMING`, so no restart is needed.

Reading: `configfile.settings.afc_form_tip` holds what Klipper started with, defaults
included. A `SET_TIP_FORMING` sent since by someone else is invisible there; accepted.

## Known good numbers (V0 Mini Stealthburner, TZ V6 2.0, PLA at 220 C)

`toolchange_temp 190, unloading_speed_start 80, unloading_speed 40, cooling_moves 8,
ramming_volume 0`, `cooling_tube_position 27, cooling_tube_length 12`. These cleared the
Y splitter. A faster start skipped steps; ramming 10 added a skip. TZ V6 2.0 measured:
nozzle tip to block top about 21, block top to heatsink top 24.5, heatsink 19, neck 6.

## Phases

Each phase is one commit on `feature/2187-tip-wizard`, tests first.

1. **Model** (`tip_forming.h/.cpp`, pure): values, hotend profiles, zones, `suggest()`,
   `adjust()`, `set_command()`, `config_lines()`, `values_from_settings()`.
2. **Flow** (`tip_forming_flow.h/.cpp`, pure): stages, refusals, actions, exit actions.
3. **Capability** (`tip_forming_control.h`, `AmsBackend::tip_forming()`, the AFC
   implementation): read, apply, toggle form_tip, save. Mock AFC answers
   `SET_TIP_FORMING`, `AFC_TOGGLE_MACRO` and narrates `AFC-TIP-FORM:` steps on unload.
4. **Runner** (`tip_forming_runner.h/.cpp`): applies actions, owns heat, watches the
   lifecycle and the AMS action, publishes subjects.
5. **Screens** (`ui_overlay_tip_forming.h/.cpp`, `ui_xml/tip_forming_overlay.xml`, the
   side view widget, four tip pictures, the catalog row and hub tile), all locales.
6. **Docs**: `docs/devel/CALIBRATION.md` section; user guide page; this plan deleted.

## Files and interfaces

New, under `src/printer/` (model, flow, capability) and `src/ui/calibration/` (runner,
overlay). Every header below passed a `clang++ -std=c++17 -fsyntax-only -fno-exceptions
-fno-rtti` compile (`scripts/syntax_check.py` skips headers no TU includes yet).

### `include/tip_forming.h` (namespace `helix::tip`)

```cpp
struct TipFormValues {             // firmware units; defaults = AFC's code defaults
    float ramming_volume = 0, toolchange_temp = 0, unloading_speed_start = 80,
          unloading_speed = 18, cooling_tube_position = 35, cooling_tube_length = 10,
          initial_cooling_speed = 10, final_cooling_speed = 50;
    int cooling_moves = 4;
    bool use_skinnydip = false;
    float skinnydip_distance = 4, dip_insertion_speed = 4, dip_extraction_speed = 4,
          melt_zone_pause = 4, cooling_zone_pause = 4;
};
bool same_values(const TipFormValues& a, const TipFormValues& b);

struct HotendGeometry { float nozzle_to_block_top_mm, block_top_to_sink_top_mm, heatsink_mm; };
struct HotendProfile  { const char* id; const char* name; HotendGeometry geometry; };
const std::vector<HotendProfile>& hotend_profiles();            // TZ V6 2.0 first
std::optional<HotendProfile> find_hotend_profile(std::string_view id);

struct HotendZones { float block_top_mm, sink_bottom_mm, sink_top_mm; };  // above the tip
std::optional<HotendZones> hotend_zones(const HotendGeometry& g);
struct CoolingSpan { float low_mm, high_mm; };
CoolingSpan cooling_span(const TipFormValues& v);   // {position, position + length}

inline constexpr int kToolchangeDropC = 30;
TipFormValues suggest(const HotendZones& zones, int print_temp_c, const TipFormValues& current);

enum class TipShape : int { CleanTaper = 0, LongHair = 1, FatRibbed = 2, Blob = 3 };
enum class TipKey : int { RammingVolume, ToolchangeTemp, UnloadingSpeedStart,
                          CoolingTubePosition, CoolingMoves, UseSkinnydip };
struct TipChange { TipKey key; float from, to; };
struct TipAdjustment { TipFormValues next; std::vector<TipChange> changes; bool at_limit; };
TipAdjustment adjust(const TipFormValues& v, TipShape shape, const HotendZones& zones,
                     int print_temp_c, int min_temp_c);

std::string set_command(const TipFormValues& v);    // "SET_TIP_FORMING RAMMING_VOLUME=0 ..."
std::vector<std::pair<std::string, std::string>>
config_lines(const TipFormValues& v, const TipFormValues& loaded);  // changed keys only
TipFormValues values_from_settings(const nlohmann::json& section);  // json_fwd.h
```

The values struct is the SuperSlicer tip forming model, which Happy Hare's
`_MMU_FORM_TIP` shares, so a second backend implements the same capability.

**`suggest()`**: `position = ceil(sink_bottom)`, `length = round(0.65 * heatsink)`, cut
so `position + length <= sink_top`; `toolchange_temp = print_temp - 30`;
`ramming_volume 0`, `unloading_speed_start 80`, `unloading_speed 40`, `cooling_moves 8`;
every other key keeps `current`.

**`adjust()`** (draft, to check against tip forming guidance before building; step
sizes are ours):

| Shape | Change | Limit |
|---|---|---|
| Clean taper | none | |
| Long hair | skinny dip on, `skinnydip_distance = round(position + length - block_top + 2)`, insertion 30, extraction 70 | already on: `at_limit` |
| Fat and ribbed | `ramming_volume - 5` while above 0; otherwise `cooling_tube_position + 2` | span would pass `sink_top` |
| Blob | `cooling_moves + 2` and `toolchange_temp - 5` (from `print_temp - 10` when 0) | moves 12; temp `min_temp_c` |

### `include/tip_forming_flow.h`

```cpp
enum class TipFormStage : int { Setup = 0, Confirm, Loading, Forming, Ejecting, Judge,
                                Result, Saving, Saved, Failed };
enum class TipFormRefusal : int { Ok = 0, JobHoldsMachine, NotReady, NoTipForming,
                                  CutterInUse, OtherLaneLoaded, LaneEmpty, SystemBusy };
TipFormRefusal tip_form_refusal(PrintState lifecycle, bool klippy_ready, bool tunable,
                                bool cutter_on, int loaded_slot, int chosen_slot,
                                bool lane_has_filament, bool system_busy);

struct TipFormSetup { int slot; int print_temp_c; int min_temp_c; HotendZones zones;
                      TipFormValues loaded, first; bool form_tip_on; bool lane_loaded; };
struct TipFormActions { std::optional<TipFormValues> apply; std::optional<bool> form_tip;
                        int load_slot = -1, unload_slot = -1, eject_slot = -1;
                        bool save = false, release_heat = false; bool empty() const; };

class TipFormFlow {
  public:
    explicit TipFormFlow(TipFormSetup setup);
    TipFormStage stage() const;  const TipFormValues& values() const;  int pass() const;
    TipFormActions start_pass();    // Setup/Judge/Result -> Confirm
    TipFormActions confirmed();     // -> Loading {apply, form_tip on, load}; Forming when loaded
    TipFormActions op_finished(bool ok, const std::string& error);  // Loading->Forming->Ejecting->Judge
    TipFormActions judged(TipShape shape);   // -> Result with last_adjustment()
    TipFormActions try_again();     // Result -> Confirm with the adjusted values
    TipFormActions save();          // Result -> Saving {save}
    TipFormActions save_finished(bool ok, const std::string& error);  // -> Saved / Result
    TipFormActions interrupted();   // a print or firmware restart -> Failed
    TipFormActions exit_actions();  // loaded values and form_tip back unless Saved; release_heat
    const TipAdjustment& last_adjustment() const;  const std::string& error() const;
};
```

### `include/tip_forming_control.h` and the AMS hook

```cpp
class TipFormingControl {
  public:
    using Done = std::function<void(bool ok, const std::string& error)>;
    virtual ~TipFormingControl() = default;
    virtual std::string unavailable_reason() const = 0;  // "" when tuning can run
    virtual bool cutter_on() const = 0;
    virtual bool form_tip_on() const = 0;
    virtual TipFormValues loaded_values() const = 0;
    virtual int lane_temp_c(int slot) const = 0;         // 0 unknown
    virtual void apply(const TipFormValues& v) = 0;      // SET_TIP_FORMING
    virtual void set_form_tip(bool on) = 0;              // AFC_TOGGLE_MACRO FORM_TIP=
    virtual void save(const TipFormValues& v, bool keep_form_tip_on, Done done) = 0;
};
```

`AmsBackend` gains `virtual helix::tip::TipFormingControl* tip_forming() { return nullptr; }`.
`AmsBackendAfc` returns a member `AfcTipForming` (in `ams_backend_afc.cpp`, the one place
AFC is named). `unavailable_reason()` is non-empty without an `AFC_form_tip` object, with
`form_tip_cmd` other than `AFC`, or before AFC.cfg loads. `save()` uses `afc_config_`:
`parser().set("AFC_form_tip", key, text)` per `config_lines()` entry (missing keys are
added), plus `set("AFC", "form_tip", "True")` when asked, then `save("AFC/AFC.cfg")`. No
`[AFC_form_tip]` in AFC.cfg: `done(false, ...)` and the Result screen shows the lines to
copy by hand.

The pass's moves go through the backend's own `load_filament(slot)`,
`unload_filament(slot)` and `eject_lane(slot)`, so phases, errors and the
`AFC-TIP-FORM:` step mapping (`ams_backend_afc.cpp#form_tip` phase) come for free.
`op_finished()` is driven by the AMS action subject going idle or to error.

### `include/tip_forming_runner.h` (namespace `helix::tip`)

```cpp
class TipFormRunner {
  public:
    explicit TipFormRunner(PrinterState& state);
    ~TipFormRunner();                       // exit_actions() when live
    void init_subjects();  void before_disconnect();
    TipFormRefusal can_start(int slot) const;
    void select_slot(int slot);  void select_hotend(const char* profile_id);
    void set_geometry(const HotendGeometry& g);  void set_value(TipKey key, float value);
    TipFormRefusal start_pass();  void confirm();  void judge(TipShape shape);
    void try_again();  void save();  void discard();
    bool running() const;  const TipFormFlow* flow() const;
};
```

App-lifetime, owned by `SubjectInitializer` like `ColdPullRunner`. Holds a
`CalibrationOwnedHeat` (`let_firmware_set()`, since AFC picks the target) and drives
`calibration::StageHolds` (E-stop and awake through Loading, Forming, Ejecting; awake
through Judge). Subjects: `tip_form_stage`, `tip_form_refusal`, `tip_form_pass`,
`tip_form_value_N` / `tip_form_value_hl` (the `pa_value_row` rows), `tip_form_change_text`,
`tip_form_span_low` / `tip_form_span_high` (side view), `tip_form_error`.
The hotend choice and custom geometry persist in `SettingsManager` per printer.

### Screens

`TipFormingOverlay : OverlayBase` (`xml_component() == "tip_forming_overlay"`,
`destroy_on_close() == false`), a view over the runner like `ColdPullOverlay`. Reused:
`wizard_frame_segments` + `wizard_frame_footer` (pass bar and buttons), `pa_value_row`
(values, the changed one highlighted), `filament_slot_picker` (lane), `choice_chip`
(hotend profile), `modal_confirm` (the pass confirm). New, after the reuse check: a
`hotend_side_view` widget (block, neck, heatsink, nozzle to scale, cooling span shaded)
and four tip pictures in `assets/images/tip/` shown in a `pa_reference`-shaped card (a
`samples` variant of it if the props fit). Catalog: `StepKind::TipForming`, id
`tip_forming`, `Tier::OnRequest`, 10 min, heats and moves, needs hands,
`kPrereqToolheadUnloaded`; applies when `CatalogInputs::has_tip_forming_tuning`
(filled from a capability subject the AMS state publishes). Setup shows plain words
("Cool-down temperature", "Pull speed", "Cooling stroke") with the key names nowhere.

## Safety

- **Nothing runs during a print.** `tip_form_refusal()` refuses Printing, Paused and a
  starting job; the runner re-reads `print_stats` immediately before each `apply()` that
  heats or moves, and `interrupted()` fires on a job start or a Klipper restart mid-tune.
  AFC also refuses `LANE_UNLOAD` while printing (`cold_lane_ops_refused_during_print`).
- **Every pass is confirmed.** Confirm lists the heat (AFC's lane temperature, shown),
  the load, the tip forming unload (park included when `[AFC] park` is on) and the eject.
  Dismissing it (backdrop, ESC) returns to the previous stage via `on_dismiss`.
- **Trial values never outlive the tune.** Runtime values and `form_tip` go back to the
  loaded ones on Discard, Back, cancel, interruption and app exit (`exit_actions()` in
  the destructor and `before_disconnect()`). Nothing is written to AFC.cfg before Save;
  Save is refused during a print.
- **Heat.** AFC heats for the load; the runner turns the nozzle off at the end only if
  it was off when the tune started and nobody retargeted it.
- **Refused setups.** A cutter (`tool_cut`) on, a custom `form_tip_cmd`, another lane in
  the toolhead, an empty lane, the filament system busy.

## Tests (tags `[tip_forming]`, `[tip_forming_flow]`, `[tip_forming_runner]`)

TZ V6 2.0 geometry `{21, 24.5, 19}` throughout; PLA print 220, floor 180.

| Case | Expect |
|---|---|
| `hotend_zones` TZ V6 | block_top 21, sink_bottom 26.5, sink_top 45.5 |
| `hotend_zones` heatsink 30 > span 24.5 | nullopt |
| `suggest` TZ V6, 220 C, AFC defaults | position 27, length 12, toolchange 190, start 80, unloading 40, moves 8, ramming 0; initial/final cooling 10/50 kept |
| `suggest` short heatsink `{21, 20, 12}` | position 29, length 8 (round 7.8), span 29..37 <= 41 |
| `cooling_span` 27/12 | {27, 39} |
| `adjust` CleanTaper | no changes, not at limit |
| `adjust` LongHair, skinnydip off, 27/12 | skinnydip on, distance 20, insertion 30, extraction 70 |
| `adjust` LongHair, skinnydip on | at_limit, values unchanged |
| `adjust` FatRibbed, ramming 10 | ramming 5, position unchanged |
| `adjust` FatRibbed, ramming 0, 27/12 | position 29 |
| `adjust` FatRibbed, ramming 0, position 34/12 (36 + 12 = 48 > 45.5) | at_limit |
| `adjust` Blob, toolchange 190, moves 8 | moves 10, toolchange 185 |
| `adjust` Blob, toolchange 0 | toolchange 210 |
| `adjust` Blob, toolchange 182, floor 180 | toolchange 180 (clamped), moves +2 |
| `adjust` Blob, moves 12, toolchange 180 | at_limit |
| `set_command` V0 values | `SET_TIP_FORMING RAMMING_VOLUME=0 TOOLCHANGE_TEMP=190 UNLOADING_SPEED_START=80 UNLOADING_SPEED=40 COOLING_TUBE_POSITION=27 COOLING_TUBE_LENGTH=12 ... COOLING_MOVES=8 USE_SKINNYDIP=false ...` (all 15, `{:g}`) |
| `config_lines` V0 vs AFC.cfg defaults (start 40, unloading 15) | exactly toolchange_temp, unloading_speed_start, unloading_speed, cooling_tube_position, cooling_tube_length, cooling_moves |
| `values_from_settings` `{"cooling_moves": 8}` | moves 8, the rest defaults |
| refusal order | Printing beats NotReady; Paused -> JobHoldsMachine; tool_cut -> CutterInUse; loaded slot 2, chosen 0 -> OtherLaneLoaded |
| flow: one pass | confirmed -> {apply first, form_tip on (when off), load 0}; op ok -> Forming {unload 0}; ok -> Ejecting {eject 0}; ok -> Judge |
| flow: lane already loaded | confirmed skips the load |
| flow: op fails mid-Forming | Failed, error kept, exit_actions restores values |
| flow: try_again after Blob | Confirm with moves 10, toolchange 185, pass 2 |
| flow: exit unsaved, form_tip was off | {apply loaded, form_tip false, release_heat} |
| flow: exit after Saved | no apply, no form_tip change, release_heat |
| flow: interrupted in Loading | Failed; no further load/unload/eject actions |
| runner (mock AFC): one pass | gcode log holds `SET_TIP_FORMING`, `TOOL_LOAD`, `TOOL_UNLOAD`, `LANE_UNLOAD` in order; none while mock print_stats says printing |
| runner: save | AFC.cfg text holds `cooling_moves: 8` in `[AFC_form_tip]`, comments kept |
| catalog | `tip_forming` applies only with `has_tip_forming_tuning` |

## Open product questions for Preston

1. Long hair: the table turns on skinny dip first, since `toolchange_temp` cannot reach the separation pull and a faster pull skipped steps on the V0. Is skinny dip the first answer you want, or a faster `unloading_speed_start` with a cap?
2. One confirm per pass listing heat, load, form, unload and eject, or a confirm before each move?
3. Does the eject bring the strand far enough out to see on every unit (Box Turtle to the inlet, ACE?), or does the Judge step tell the user to pull it out by hand, and should it tell them to cut the formed end off before the next pass?
4. Another lane in the toolhead at the start: refuse, or offer to unload it first (with the tip values it has now)?
5. `[AFC_form_tip]` is one setting for every material. Save to AFC.cfg only, or also keep per-material sets in HelixScreen and apply them with `SET_TIP_FORMING` at each load?
6. If tip forming is off in `[AFC]`, should Save also turn `form_tip: True` on, or ask?
7. Material: the lane's own material and AFC's temperature for it, read only, or let the user pick one in Setup (which would mean changing the lane's material)?
8. More hotend profiles to ship beyond the TZ V6 2.0 (Dragon, Rapido, Revo, stock V6)? Each needs a measured side view.
