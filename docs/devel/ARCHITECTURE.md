# Architecture

The 15-minute mental model, then a routing table into the chapter series in
[`architecture/`](architecture/README.md) - one subsystem per chapter, about an
hour each.

## The whole app in one paragraph

HelixScreen follows one pattern everywhere - **XML → Subjects → C++**: layout
and styling live in `ui_xml/*.xml`, loaded and instantiated at runtime by our
`lib/helix-xml/` engine fork; printer data lives in C++ behind named reactive
slots (`lv_subject_t`); XML widgets bind to those subjects by name, so one C++
value change updates every bound widget with no widget code at all. The
contract: **data lives in C++, appearance lives in XML, subjects connect
them.** Background threads (WebSocket, HTTP, Bluetooth) never touch LVGL -
everything funnels through `UpdateQueue` to the main thread. One
`PrinterSession` owns everything that belongs to the connected printer, so a
printer switch tears that scope down and rebuilds it without restarting the
process.

```mermaid
graph TB
    subgraph External["External Services"]
        MR["Moonraker (Klipper API)"]
        SP["Spoolman (Filament DB)"]
        GH["GitHub Releases"]
        TEL["telemetry.helixscreen.org"]
        REL["releases.helixscreen.org"]
    end
    subgraph App["Application (main.cpp → Application::run)"]
        subgraph Display["Display Layer"]
            DM["DisplayManager<br/>LVGL + DRM/fbdev/SDL auto-detect"]
            TM["ThemeManager<br/>design tokens"]
            LM["LayoutManager<br/>breakpoints"]
        end
        subgraph UI["UI Layer"]
            NAV["NavigationManager<br/>helix::nav facade<br/>panel/overlay stack"]
            PANELS["6 root panels"]
            OVERLAYS["overlay classes<br/>(OverlayBase)"]
            MODALS["modals (Modal)"]
            XMLW["ui_xml/*.xml<br/>registered on first use"]
        end
        subgraph State["State Layer"]
            PS["PrinterState<br/>get_printer_state()<br/>16 domain components"]
            AS["AmsState<br/>AmsBackendRegistry +<br/>per-system backends"]
            TS["ToolState<br/>multi-tool tracking"]
            SM["SettingsManager"]
            SENSORS["8 sensor managers<br/>temp/humidity/width/probe/<br/>accel/load cell/filament/input"]
        end
        subgraph Comms["Communication Layer"]
            MC["IMoonrakerClient<br/>WebSocket + JSON-RPC"]
            MA["IMoonrakerAPI<br/>10 sub-APIs"]
            MM["MoonrakerManager<br/>owner + mock switch"]
            DISC["PrinterDiscovery +<br/>PrinterDetector (static class)"]
        end
        subgraph Periph["Peripherals & Remote"]
            BT["libhelix-bluetooth.so<br/>dlopen, BlueZ via BusThread"]
            CAM["CameraStream<br/>decode thread"]
            RCS["RemoteControlServer<br/>helix-screen ctl socket"]
            RSS["RemoteScreenService<br/>Screen Sharing + Web Setup"]
            NET["WiFiManager +<br/>EthernetManager"]
            LBL["Label printers<br/>QL/Phomemo/Niimbot/MakeID"]
        end
        subgraph System["System Layer"]
            CFG["Config"]
            UQ["UpdateQueue<br/>thread-safe bridge"]
            SND["SoundManager"]
            UC["UpdateChecker"]
            CR["CrashReporter"]
            TLM["TelemetryManager"]
            LED["LedController"]
        end
        subgraph Lifecycle["Lifecycle"]
            SSR["StaticSubjectRegistry"]
            SPR["StaticPanelRegistry<br/>lazy_global instances"]
            SI["SubjectInitializer"]
            SES["PrinterSession<br/>+ PrinterSwitchFlow"]
        end
    end
    MC <-->|"WebSocket, JSON-RPC 2.0"| MR
    MA -->|"HTTP file ops"| MR
    AS -->|"REST"| SP
    UC --> GH & REL
    TLM & CR --> TEL
    BT --> LBL
    NET -->|"status subjects"| PS
    MC --> MM --> PS
    SES -->|"owns per printer"| MM
    PS --> AS
    PS --> TS
    PS --> SENSORS
    MA --> MC
    PS -->|"subjects"| XMLW
    AS -->|"subjects"| XMLW
    SM -->|"subjects"| XMLW
    CAM -->|"frames"| XMLW
    XMLW --> PANELS
    XMLW --> OVERLAYS
    XMLW --> MODALS
    NAV --> PANELS
    NAV --> OVERLAYS
    RCS -->|"drives"| NAV
    RSS -->|"frames, touch, settings"| NAV
    MC -->|"queue_update()"| UQ
    UQ -->|"main thread"| PS
    DM --> TM & LM
    TM -->|"tokens"| XMLW
    CFG --> SM
    SND --> MC
    LED --> MA
```

## Design Philosophy

HelixScreen is a **local touchscreen** UI - users are physically present at the printer. This fundamentally differs from web UIs (Mainsail/Fluidd) designed for remote monitoring.

**We prioritize:**
- Tactile controls optimized for touch
- At-a-glance information for the user standing at the machine
- Calibration workflows (PID, Z-offset, screws tilt, input shaper)
- Real-time tuning (speed, flow, firmware retraction)

**Lower priority for this form factor:**
- Job queue (requires manual print removal between jobs)
- System stats (CPU/memory) - not diagnosing remote issues
- Remote access/monitoring features

Don't copy features from web UIs just because "competitors have it" - evaluate whether it makes sense for a local touchscreen.

## Names you meet on day one

Each of these is the one sanctioned way to do its job; the chapter in brackets
explains it.

- **`register_xml_callbacks({{"on_x", handler}, ...})`** publishes a class's XML
  event callbacks as one table. An entry is a static function or a captureless
  lambda that reaches its owner through `user_data` or a `get_global_*()`
  accessor. [01]
- **`helix::ui::find_required(root, name, owner)` / `find_optional(root, name)`**
  look a widget up by name. Required names are checked against every layout
  variant by a gate; never index children. [01]
- **`get_printer_state().<domain>_state()`**: `PrinterState` is a facade over
  domain components (`temperature_state()`, `print_state()`, `fan_state()`,
  `network_state()`, ...), each owning its subjects. [02, 05]
- **`observe<int>(subject, this, handler, lifetime)`** is how C++ observes a
  subject. The `SubjectLifetime` argument is required: pass the one the
  subject's accessor handed you, so the guard learns when a dynamic subject
  dies. [02, 03]
- **`lifetime_.bg_cb()` / `tok.defer()`** carry background work back to the
  main thread behind an `AsyncLifetimeGuard`. [03]
- **`helix::lazy_global<T>(name, args...)`** is the body of every
  `get_global_*()` accessor: built on first use, destroyed by
  `StaticPanelRegistry` at shutdown and on a printer switch. [03, 08]
- **`helix::nav::push_overlay()` / `go_back()` / `register_overlay()`**
  (`ui_nav.h`) is the navigation facade; include `ui_nav_manager.h` only for
  the rest of `NavigationManager`. [08]
- **`IMoonrakerAPI` / `IMoonrakerClient` and the ten `I*API` sub-APIs** are the
  only Moonraker types consumer code names; the concretes live behind
  `MoonrakerManager`. Synthetic status goes through `make_status_notification()`
  so it travels the same path as a live frame. [04]

## Pick your subsystem

| I want to... | Read |
|--------------|------|
| change a screen's layout/controls | [ch. 01 - Declarative UI](architecture/01-declarative-ui.md) |
| add or observe printer data | [ch. 02 - Subjects & data flow](architecture/02-subjects-dataflow.md) |
| write background-thread code | [ch. 03 - Threading & lifetime](architecture/03-threading-lifetime.md) |
| talk to Moonraker, or change the `--test` mock printer | [ch. 04 - Moonraker integration](architecture/04-moonraker.md) |
| find which singleton owns some state | [ch. 05 - Printer state & singletons](architecture/05-printer-state.md) |
| support a printer model or gate on a capability | [ch. 06 - Discovery & capabilities](architecture/06-discovery-capabilities.md) |
| add or read a printer sensor (temperature, humidity, width, probe, load cell) | [ch. 06 - Discovery & capabilities](architecture/06-discovery-capabilities.md) |
| support a filament system | [ch. 07 - Filament & AMS](architecture/07-filament-ams.md) |
| add a screen, overlay, or modal | [ch. 08 - Panels, overlays & modals](architecture/08-panels-navigation.md) |
| work on the Calibration screen or how calibration results are saved | [ch. 08 - Panels, overlays & modals](architecture/08-panels-navigation.md#calibration-a-catalog-one-screen-and-a-run-that-outlives-its-view), then [CALIBRATION](CALIBRATION.md) |
| work on multiple printers or the Printers dashboard | [MULTI_PRINTER](MULTI_PRINTER.md#printers-dashboard) |
| add a home-screen widget | [ch. 09 - Home panel widgets](architecture/09-home-widgets.md) |
| change colors, spacing, or theming | [ch. 10 - Theme, tokens & layout](architecture/10-theme-tokens-layout.md) |
| change boot or shutdown ordering, or what a printer switch rebuilds | [ch. 11 - Startup & shutdown](architecture/11-startup-shutdown.md) |
| work on updates, sound, LED, telemetry, plugins | [ch. 12 - System services](architecture/12-system-services.md) |
| add a peripheral or remote-control the UI | [ch. 13 - Peripherals & remote](architecture/13-peripherals.md) |
| work on Screen Sharing (the built-in screen server) | [REMOTE_SCREEN](REMOTE_SCREEN.md) |
| work on Web Setup, the browser setup page | [WEB_SETUP](WEB_SETUP.md) |
| make HelixScreen run on a new board | [ch. 14 - Build & platforms](architecture/14-build-platforms.md) |
| work on the iPhone and iPad app | [IOS](IOS.md) |
| pay down tech debt | [ch. 15 - Known debt](architecture/15-known-debt.md) |
| work on the G-code viewer, the print-status preview, or object picking | [ch. 16 - G-code pipeline](architecture/16-gcode-pipeline.md) |
| work on the ESP32 (BTT K-Touch) firmware | [ch. 17 - ESP32 firmware](architecture/17-esp32-firmware.md) |

## The layer map

Every `src/<dir>` sits in one layer, and an include may point down the stack or
sideways, never up: lower layers emit data and events, the UI presents them. The
table is `LAYERS` in [`scripts/check_layering.py`](../../scripts/check_layering.py),
which `--report` prints as a directory-to-directory include matrix.

| Layer, low to high | Directories | Holds |
|---|---|---|
| core | `core`, `util`, `utils`, `config`, `generated` | text, logging, thread-to-main and registry plumbing every layer uses |
| platform | `network`, `bluetooth`, `input`, `platform` | the OS and the hardware, never printer state |
| moonraker | `api`, `mock` | the Moonraker client, its API façade and the mock printer |
| state | `printer`, `temperature`, `spoolman`, `print`, `calibration`, `sensors`, `led`, `plugin`, `system` | subjects, backends and services |
| rendering | `rendering` | G-code geometry and thumbnails |
| ui | `ui` | LVGL widgets, panels, overlays, modals |
| app | `application`, `abort`, `remote`, `tools` | wiring and lifecycle |

A header belongs to the directory holding the `.cpp` of the same stem; one with no
`.cpp` belongs to the layer its name or `include/` subdirectory serves (`include/core/`
is core's; `ui_*.h`, `include/ui/` and `include/helix/ui/` are ui's; `include/led/`,
`include/system/` and `include/state/` are led's, system's and printer's), and one matching neither is
header-only and belongs to nobody until it is moved under a layer. A commit and
every full sweep name each new upward include through the layering design ratchet
(`scripts/design_ratchets.py`, `qc_design_ratchets`), which warns and asks for the
design that does not need it; when there is none, the commit body says why with
`Ratchet: layering: <reason>`. `scripts/check_layering.py --base REV` measures a
branch by hand: a file may lose upward includes and may not gain one. A refactor that
empties a directory-to-header pair bans it tree-wide through `CLEARED_PAIRS`, and
`qc_layering` fails that pair's return at every push and landing. The
upward includes the tree still carries are tracked in #1952.

To tell the user something, a layer below the UI publishes a plain `helix::Notice`
(`include/notice.h`, implemented in `src/core/notice.cpp`) with `publish_notice()`,
which delivers on the calling thread. The `NOTIFY_*` macros (`core/error_reporting.h`)
and `publish_notification()`, `publish_detail_notification()`,
`publish_history_entry()` and `publish_alert()` build one; its `NoticeDelivery` says
how much attention it asks for (a toast, a toast with a history row, a history row
alone, a dialog). `src/ui/notify/ui_toast_manager.cpp` subscribes during static
initialization and presents it, handing every delivery but a plain toast to the
`ui_notification_*` paths; both marshal their widget work to the main thread. The
`ui_notification_*` functions themselves are UI API (`include/ui_notification.h`).
What is more than a toast (a prompt, a navigation, a recovery window) is a
`helix::UiRequest` of a typed `UiRequestKind`, published with `publish_ui_request()`.
The UI file that owns the action installs that kind's handler with a
`UiRequestRegistration`. Delivery is synchronous and returns nothing, so a request
keeps its caller's thread and order, and each kind states the thread it needs.

## The rules with teeth

New UI code is declarative, class-based, and token-styled: no
`lv_obj_add_event_cb()` in panels (XML `<event_cb>` instead), no imperative
show/hide or `lv_label_set_text()` (subject bindings instead), no C++ styling
with hex literals (design tokens instead), and vendor knowledge stays behind
one capability module instead of leaking into generic code. The rules with
their sanctioned exceptions live in
[`.claude/rules/declarative-ui.md`](../../.claude/rules/declarative-ui.md) and
[`.claude/rules/vendor-abstraction.md`](../../.claude/rules/vendor-abstraction.md),
summarized in the root [`CLAUDE.md`](../../CLAUDE.md); chapter 01
explains why the engine makes these rules cheap to follow, and chapter 15 maps
the remaining imperative-UI debt and the ratchet that names new sites.

## Deep dives that are not chapters

- [THREADING.md](THREADING.md) - the single source of truth for cross-thread
  rules, object lifetime, and the symptom index
- [MOONRAKER_ARCHITECTURE.md](MOONRAKER_ARCHITECTURE.md) - wire-level client
  internals, HTTP execution lanes, mock design
- [LVGL9_XML_GUIDE.md](LVGL9_XML_GUIDE.md) - complete XML syntax and binding
  reference
- [DEVELOPER_QUICK_REFERENCE.md](DEVELOPER_QUICK_REFERENCE.md) - copy-paste
  code patterns ("how", where the chapters are "why")
- [REVIEW_RUBRIC.md](REVIEW_RUBRIC.md) - what to check in review, and which
  crash families the gates already cover
- [CHAMBER_HEATER.md](CHAMBER_HEATER.md) - the chamber-heater backend
  registry: how integrated (K2-style) and external-appliance (Panda Breath /
  DragonBreath) heaters are discovered, diagnosed, and ceiling-capped behind
  one interface
