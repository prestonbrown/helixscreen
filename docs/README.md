# HelixScreen Documentation

Welcome to the HelixScreen documentation. Choose your path:

---

## For Users

**Installing and using HelixScreen with pre-built packages.**

| Document | Description |
|----------|-------------|
| [**Installation Guide**](user/INSTALL.md) | Get HelixScreen running on your display |
| [**Upgrading**](user/UPGRADING.md) | Update to a newer version, what an update keeps, per-printer update steps |
| [**Checking Your Installation**](user/TESTING_INSTALLATION.md) | Confirm an install or update starts and reaches your printer |
| [**Supported Printers**](user/guide/supported-printers.md) | Which printers are supported |
| [**User Guide**](user/USER_GUIDE.md) | Learn how to use the interface (includes multi-printer management) |
| [**Configuration**](user/CONFIGURATION.md) | All settings explained |
| [**Troubleshooting**](user/TROUBLESHOOTING.md) | Solutions to common problems |
| [**FAQ**](user/FAQ.md) | Quick answers to common questions |
| [**Telemetry**](user/TELEMETRY.md) | What telemetry collects, privacy controls, opt-in/out |
| [**Privacy Policy**](user/PRIVACY_POLICY.md) | What data HelixScreen handles |
| [**Feature Guides**](user/guide/) | One guide per feature (printing, calibration, filament, sensors, camera, web setup, the HelixPrint plugin, and more) and one per platform install (Creality K1 and K2, AD5M, AD5X, CC1, CC2, QIDI, U1, ZR Ultra-S, Sonic Pad, K-Touch, Android, iOS, Docker, Linux) |

---

## For Developers

**Building from source and contributing to HelixScreen.**

| Document | Description |
|----------|-------------|
| [**Development Guide**](devel/DEVELOPMENT.md) | Build system, workflow, and contributing |
| [**UI Contributor Guide**](devel/UI_CONTRIBUTOR_GUIDE.md) | **Start here for UI/layout work** — breakpoints, tokens, widgets, overrides |
| [**Your First Contribution**](devel/YOUR_FIRST_CONTRIBUTION.md) | Annotated walkthrough of a real settings overlay, plus pattern tour of a full subsystem |
| [**Contributor Gotchas**](devel/CONTRIBUTOR_GOTCHAS.md) | "If you see X, you forgot Y" — symptom-indexed troubleshooting for common traps |
| [**Plugin Development**](devel/PLUGIN_DEVELOPMENT.md) | Writing a Lua plugin: manifest, XML rules, the helix.* API, permissions, limits, debugging |
| [**Architecture**](devel/ARCHITECTURE.md) | Whole-app model + routing to the 17-chapter guide (`devel/architecture/`) |
| [**Build System**](devel/BUILD_SYSTEM.md) | Makefile, cross-compilation, patches |
| [**Sharing the Tree**](devel/SHARED_TREE.md) | Working beside other sessions: `helix-claim`, the git hooks, committing in a shared tree |
| [**Testing**](devel/TESTING.md) | Test infrastructure and Catch2 usage |
| [**Onboarding**](devel/ONBOARDING.md) | From a fresh checkout to a first change |
| [**Remote Control (helixctl)**](devel/HELIXCTL.md) | Drive a running instance: navigate, click, read values, screenshot |
| [**Review Rubric**](devel/REVIEW_RUBRIC.md) | The quality bar for changes |
| [**Threading & Lifecycle**](devel/THREADING.md) | Threading, async callback and object lifetime rules |
| [**Branching**](devel/BRANCHING.md) | The long-lived branches and how to port to 1.1 |
| [**CI/CD Guide**](devel/CI_CD_GUIDE.md) | GitHub Actions builds and quality checks |
| [**Release Process**](devel/RELEASE_PROCESS.md) | Versioning, tagging and publishing a release |
| [**Scripts Reference**](devel/SCRIPTS_REFERENCE.md) | What each script reads, writes and exits with |
| [**Changelog Style**](devel/CHANGELOG_STYLE.md) | How `CHANGELOG.md` entries are written: user-facing voice, separator, issue links, daily vs milestone shapes |

---

## Technical Reference

**API documentation and implementation details.**

| Document | Description |
|----------|-------------|
| [**LVGL 9 XML Guide**](devel/LVGL9_XML_GUIDE.md) | Complete XML syntax reference |
| [**LVGL XML Fork**](devel/HELIX_XML_FORK.md) | Where `lib/helix-xml/` came from, its MIT position, and the clean-room rule |
| [**Quick Reference**](devel/DEVELOPER_QUICK_REFERENCE.md) | Common patterns and code snippets |
| [**Modal System**](devel/MODAL_SYSTEM.md) | ui_dialog, modal_button_row, Modal pattern |
| [**Environment Variables**](devel/ENVIRONMENT_VARIABLES.md) | All runtime and build env vars |
| [**Mock & Testing Env Vars**](devel/MOCK_ENVIRONMENT_VARIABLES.md) | The `HELIX_MOCK_*` matrix and test-harness variables (`--test` runs, replay, forced modals) |
| [**Moonraker Architecture**](devel/MOONRAKER_ARCHITECTURE.md) | Moonraker integration details |
| [**RPC Error Ownership**](devel/RPC_ERROR_OWNERSHIP.md) | Which surface reports a failed JSON-RPC call — caller UI, generic fallback, or the `!!` router |
| [**Theme System**](devel/THEME_SYSTEM.md) | Reactive theming, color tokens, responsive sizing |
| [**Color Swatches**](devel/COLOR_SWATCHES.md) | The one swatch painter: shape, edge, selection, multi-color split, filament finishes |
| [**Theme Contributor Guide**](devel/THEME_CONTRIBUTOR_GUIDE.md) | For people creating themes — JSON schema, palette design, no C++ needed |
| [**Layout System**](devel/LAYOUT_SYSTEM.md) | Alternative layouts, auto-detection, CLI override, home widget grid |
| [**Home Edit Mode**](devel/HOME_EDIT_MODE.md) | Rearranging the home grid: grab and click rules, gesture end, cross-page drag, page lifecycle |
| [**Page Scroll Buttons**](devel/PAGE_SCROLL_BUTTONS.md) | Chevron gutter: auto-attach policy, why it stops at a home widget tile, ESP32-only default |
| [**Translation System**](devel/TRANSLATION_SYSTEM.md) | i18n: YAML → code generation, runtime lookups |
| [**Translation Contributor Guide**](devel/TRANSLATION_CONTRIBUTOR_GUIDE.md) | For translators — improve existing languages or add a new one, no code needed |
| [**UI Testing**](devel/UI_TESTING.md) | Headless LVGL testing, UITest utilities |
| [**Logging Guidelines**](devel/LOGGING.md) | Log levels and message format |
| [**Copyright Headers**](devel/COPYRIGHT_HEADERS.md) | SPDX license requirements |
| [**Config Migration**](devel/CONFIG_MIGRATION.md) | Versioned schema migration system |
| [**Panel Widgets**](devel/PANEL_WIDGET_GUIDE.md) | Building a home widget that sizes itself |
| [**Plugin Tutorial**](devel/PLUGIN_TUTORIAL.md) | Build a first plugin, a maintenance widget |
| [**Gesture Recognition**](devel/GESTURE_RECOGNITION.md) | Pinch zoom and two-finger pan on the 3D views |
| [**GPU Acceleration**](devel/GPU_ACCELERATION.md) | What the GPU can and cannot do, measured on real boards |

### Feature Systems

| Document | Description |
|----------|-------------|
| [**Label Printer System**](devel/LABEL_PRINTER_SYSTEM.md) | Brother QL and PT, Phomemo, TSPL2, Niimbot, MakeID, IPP; USB, network, Bluetooth |
| [**Filament Management**](devel/FILAMENT_MANAGEMENT.md) | Shared filament-system architecture: multi-backend, dispatch ladder, slot metadata, endless spool, dryer, device ops |
| [**Unit Art**](devel/UNIT_ART.md) | Drawn filament units and toolheads: art kit, baked layers, tray shapes, adding a unit |
| **Filament Backend Leaves** | Per-backend docs: [AFC](devel/FILAMENT_BACKEND_AFC.md), [Happy Hare](devel/FILAMENT_BACKEND_HAPPY_HARE.md), [ACE](devel/FILAMENT_BACKEND_ACE.md), [Tool Changer](devel/FILAMENT_BACKEND_TOOLCHANGER.md), [AD5X IFS](devel/FILAMENT_BACKEND_AD5X_IFS.md), [CFS](devel/FILAMENT_BACKEND_CFS.md), [OpenAMS](devel/FILAMENT_BACKEND_OPENAMS.md), [QIDI Box](devel/FILAMENT_BACKEND_QIDI_BOX.md), [Snapmaker U1](devel/FILAMENT_BACKEND_SNAPMAKER_U1.md), [multiACE](devel/FILAMENT_BACKEND_MULTIACE.md), [INDX](devel/FILAMENT_BACKEND_INDX.md), [Lane Status](devel/FILAMENT_BACKEND_LANE_STATUS.md), [MedusaHC](devel/FILAMENT_BACKEND_MEDUSAHC.md) |
| [**Filament Environment Zones**](devel/FILAMENT_ENVIRONMENT_ZONES.md) | Heated and passive spool enclosures: discovery and folding rules |
| [**Tool Abstraction**](devel/TOOL_ABSTRACTION.md) | Tool changers and IDEX: the tool model |
| [**Multi-Extruder Temperature**](devel/MULTI_EXTRUDER_TEMPERATURE.md) | Per-extruder temperature tracking |
| [**Filament Slot Metadata (internal)**](devel/FILAMENT_SLOT_METADATA.md) | `FilamentSlotOverrideStore` implementation: per-backend hooks, hardware-event clearing, cache, migration |
| [**Creality CFS Internals (K1)**](devel/printer-research/CREALITY_CFS_K1_INTERNALS.md) | K1-family CFS box-wrapper RE reference: `BOX_*` semantics, the printer-side tn_data.json userdata, deferred-failure/resume traps |
| [**Creality CFS Internals (K2)**](devel/printer-research/CREALITY_CFS_K2_INTERNALS.md) | K2 CFS module RE reference: `box` schema variants, command surface, error codes, runout, the community Kalico port |
| [**Creator 5 Stock Firmware**](devel/printer-research/FLASHFORGE_CREATOR5_FIRMWARE.md) | Creator 5 stock firmware RE: package decryption, the 2.0.0 layout and features, Klipper deltas, stock features against HelixScreen |
| [**Filament Slots Spec (public)**](specs/filament_slots.md) | Wire-format convention for the `lane_data` Moonraker DB namespace — readable by any third party |
| [**Calibration**](devel/CALIBRATION.md) | Step catalog and tiers, the Calibration screen, calibration history, the guided run with one save at the end, Kalico saves without a restart |
| [**Input Shaper & PID**](devel/INPUT_SHAPER.md) | Calibration, frequency response charts, CSV parser |
| [**Pressure Advance Tuning**](devel/PRESSURE_ADVANCE_TUNING.md) | Tune K by eye on a live test print; Spoolman and Moonraker persistence |
| [**Max Volumetric Flow**](devel/MAX_VOLUMETRIC_FLOW.md) | Max flow per material and per head; the speeds the pressure advance towers pick from it |
| [**Vertical Artifact Check**](devel/MOTOR_RIPPLE_CHECK.md) | Motor ripple speed sweep: speeds to avoid, compensation off/on compare, the outer-wall-speed print-start warning, mock knobs |
| [**Belt Balance**](devel/BELT_TENSION.md) | Resonance-sweep belt path comparison and guided tuning loop: gate, collector, settling laps, provisional verdicts, mock knobs |
| [**Belt Tuner (pluck)**](devel/BELT_TUNER.md) | Reading a hand-plucked belt's tone from the accelerometer |
| [**Wall Speed Test**](devel/WALL_SPEED_TEST.md) | The test print for outer wall speed and its stored result |
| [**Z Offset by Material**](devel/MATERIAL_Z_OFFSET.md) | One Z offset, and optionally a bed mesh, per material |
| [**Z Offset Persistence**](devel/Z_OFFSET_PERSISTENCE.md) | Where each firmware keeps the Z offset |
| [**Power-Loss Recovery**](devel/POWER_LOSS_RECOVERY.md) | Resuming an interrupted print, per firmware family |
| [**Print State Machine**](devel/PRINT_STATE_MACHINE.md) | How Klipper job states map to what the screen shows |
| [**Print Control Buttons**](devel/PRINT_CONTROL_BUTTONS.md) | Shared pause, resume and stop logic |
| [**G-code Viewer Configuration**](devel/GCODE_VIEWER_CONFIG.md) | Settings for the G-code preview |
| [**Bed Mesh Rendering**](devel/BED_MESH_RENDERING_INTERNALS.md) | How the 3D bed mesh is drawn |
| [**Macros Panel**](devel/MACROS_PANEL.md) | Macro browsing, parameters and standard macro slots |
| [**Standard Macros**](devel/STANDARD_MACROS_SPEC.md) | How standard macro slots are resolved |
| [**Multi-Printer**](devel/MULTI_PRINTER.md) | Config, switching printers, and extending it |
| [**LAN Client Authorization**](devel/LAN_CLIENT_AUTHORIZATION.md) | Firmware pairing brokers on the printer's control channel |
| [**Preprint Prediction**](devel/PREPRINT_PREDICTION.md) | ETA prediction engine, phase timing, history |
| [**Exclude Objects**](devel/EXCLUDE_OBJECTS.md) | Object exclusion, thumbnails, slicer setup |
| [**Print Start Profiles**](devel/PRINT_START_PROFILES.md) | Print start phase detection, developer guide: pipeline, signal sources, evidence kinds, profiles |
| [**Print Start Integration**](devel/PRINT_START_INTEGRATION.md) | User-facing macro setup guide |
| [**Update System**](devel/UPDATE_SYSTEM.md) | Channels, R2 CDN, downloads, Moonraker updater |
| [**Release Signing**](devel/RELEASE_SIGNING.md) | Signed channel manifests, the release key and who verifies it |
| [**Guided Cold Pull**](devel/COLD_PULL.md) | Nozzle cleaning walkthrough, the clog alert's Cold Pull button, heater safety |
| [**Maintenance Reminders**](devel/MAINTENANCE.md) | Print-hour meters, per-printer defaults, due notices |
| [**Sound System**](devel/SOUND_SYSTEM.md) | Audio architecture, JSON themes, backends |
| [**Built-in Screen Server**](devel/REMOTE_SCREEN.md) | The screen as a Mainsail/Fluidd webcam, remote touch, pairing and the nginx route |
| [**Web Setup**](devel/WEB_SETUP.md) | The browser setup page: layout, settings and files from a computer, its request rules and threat model |
| [**UI cost on real boards**](devel/PERFORMANCE.md) | Measured CPU and memory per board, how to measure, open costs |
| [**Screensavers**](devel/SCREENSAVERS.md) | Registry, shared parts, CPU gate and stored levels, adding a saver |
| [**LED Control**](devel/LED_CONTROL.md) | LED system: 5 backends, auto-state lighting, overlays |
| [**Sensor Management**](devel/SENSOR_MANAGEMENT.md) | The hardware object table and the `SensorManager` base (filament, temperature, humidity, probe, accel, width, load cell, input): discovery, subjects, Settings rows, runout handling |
| [**Action Prompts**](devel/ACTION_PROMPTS.md) | Klipper `action:prompt_*` macros: parser, state machine, modal, button gcode |
| [**Bluetooth System**](devel/BLUETOOTH_SYSTEM.md) | Runtime-loaded BT plugin: C ABI, bus thread, discovery, pairing, RFCOMM/BLE |
| [**USB Management**](devel/USB_MANAGEMENT.md) | USB drives, the fallback automounter, print-select USB source, USB label printers, HID scanners |
| [**Chamber Heaters**](devel/CHAMBER_HEATER.md) | Chamber heater backends, discovery, diagnostics, ceiling rules |
| [**Bed Drying**](devel/BED_DRYING.md) | Drying filament on the heated bed: capability, flow, the spools-on-the-bed latch, restarts |
| [**Printer Manager**](devel/PRINTER_MANAGER.md) | Printer overlay, custom images, inline editing |
| [**Timelapse**](devel/TIMELAPSE.md) | Moonraker timelapse plugin integration |
| [**Crash Reporter**](devel/CRASH_REPORTER.md) | Crash detection, delivery pipeline, CF Worker |
| [**HelixPrint Plugin**](devel/HELIXPRINT_PLUGIN.md) | The Moonraker plugin and the app: feature framework, plugin-vs-fallback decisions, settings placement, the Lua allowlist, file analysis, fit check, print hooks, server edits, filament accounting, event journal, photos, storage, config edit, vendor push |
| [**HelixPrint Plugin API**](../moonraker-plugin/README.md) | Plugin reference: install, configuration, every server/helix endpoint and record |

### Platform Support

| Document | Description |
|----------|-------------|
| [**Installer**](devel/INSTALLER.md) | Installation system, KIAUH, platforms, shell tests |
| [**Android Assets**](devel/ANDROID_ASSETS.md) | How assets are staged into the Android app |
| [**Android Play Store**](devel/ANDROID_PLAY_STORE.md) | Publishing to Google Play |
| [**iOS App**](devel/IOS.md) | The iPhone and iPad remote screen app |
| [**VT Switching**](devel/VT_SWITCHING.md) | Switching to a text console on DRM boards |
| [**Printer Support Index**](devel/printers/README.md) | One page per printer family; lists shipped targets that still lack one |
| [**Printer Research**](devel/printer-research/README.md) | Reverse-engineering notes and the overview matrix of every printer's target and status |
| [**FlashForge AD5M Support**](devel/printers/FLASHFORGE_AD5M_SUPPORT.md) | FlashForge Adventurer 5M / Pro (Forge-X, Klipper Mod, ZMOD; `ad5m` and buildroot `ad5m-br` targets) |
| [**Creality K1 Support**](devel/printers/CREALITY_K1_SUPPORT.md) | Creality K1 series platform guide |
| [**QIDI Support**](devel/printers/QIDI_SUPPORT.md) | QIDI 3-series / 4-series platform guide (Q2, Max 4) |
| [**Snapmaker U1 Support**](devel/printers/SNAPMAKER_U1_SUPPORT.md) | Snapmaker U1 toolchanger platform guide |
| [**Creality K2 Support**](devel/printers/CREALITY_K2_SUPPORT.md) | Creality K2 series platform guide |
| [**FlashForge AD5X Support**](devel/printers/FLASHFORGE_AD5X_SUPPORT.md) | FlashForge Adventurer 5X (MIPS, ZMOD) |
| [**FlashForge Creator 5 Support**](devel/printers/FLASHFORGE_CREATOR5_PRO_SUPPORT.md) | FlashForge Creator 5 and Creator 5 Pro (Ingenic X2600 MIPS, unified `mips` target) |
| [**Sovol M1D Support**](devel/printers/SOVOL_M1D_SUPPORT.md) | Sovol M1D platform guide |
| [**Elegoo Centauri Carbon (Yocto)**](devel/printers/ELEGOO_CENTAURI_CARBON_YOCTO.md) | Centauri Carbon `cc1` / `yocto` targets and the OpenCentauri COSMOS Yocto dev loop |
| [**ESP32 Firmware Architecture**](devel/architecture/17-esp32-firmware.md) | The BTT K-Touch (ESP32-S3) firmware: source subset, memory model, tasks, boot order, rendering, networking, storage, OTA |
| [**ESP32 Port**](devel/ESP32_PORT.md) | Building, flashing and debugging the K-Touch firmware, and the rules a shared change must follow |
| [**ESP32 Native Audit**](devel/ESP32_NATIVE_AUDIT.md) | The feasibility measurements behind the ESP32 port's feature gates |

---

## Planning & Status

**Project roadmap and feature tracking.**

| Document | Description |
|----------|-------------|
| [**Roadmap**](https://github.com/prestonbrown/helixscreen/issues) | Feature timeline and milestones (labeled issues) |
| [**In-Flight Plans**](devel/plans/) | In-flight plans and specs — point-in-time, not current truth |

---

## Audits & Reports

**Point-in-time quality assessments.**

| Document | Description |
|----------|-------------|
| [**Safety Audit**](audits/SAFETY_AUDIT.md) | User-facing safety: printer damage, self-harm, misleading state (dated 2026-02-09) |
| [**Moonraker Client Security Review**](audits/MOONRAKER_SECURITY_REVIEW.md) | The Moonraker client's input handling and concurrency (dated 2025-11-30) |

---

## Documentation Map

```
docs/
├── README.md                 # This file - documentation index
├── CLAUDE.md                 # Documentation routing guide
│
├── user/                     # END-USER DOCUMENTATION
│   ├── CLAUDE.md             # Style guide for user docs
│   ├── INSTALL.md            # Installation chooser: which guide for which setup
│   ├── UPGRADING.md          # Updating to a newer version
│   ├── USER_GUIDE.md         # How to use HelixScreen
│   ├── CONFIGURATION.md      # Settings reference
│   ├── TROUBLESHOOTING.md    # Common problems
│   ├── FAQ.md                # Frequently asked questions
│   └── guide/                # Per-feature and per-platform install guides (+ settings/, web-setup/)
│
├── devel/                    # DEVELOPER DOCUMENTATION
│   ├── CLAUDE.md             # Full developer doc index
│   ├── DEVELOPMENT.md        # Developer setup, contributing
│   ├── ARCHITECTURE.md       # Architecture router (whole-app model)
│   ├── architecture/         # 17-chapter architecture guide
│   ├── BUILD_SYSTEM.md       # Build internals
│   ├── TESTING.md            # Test infrastructure
│   ├── plans/                # In-flight plans and specs (single home)
│   ├── printers/             # Per-printer support guides (index: printers/README.md)
│   ├── printer-research/     # Reverse-engineering notes + printer status matrix
│   └── ...                   # Other dev docs (full index: devel/CLAUDE.md)
│
├── specs/                    # PUBLIC, VENDOR-NEUTRAL CONVENTION SPECS
│   ├── CLAUDE.md             # Specs subtree routing
│   └── filament_slots.md     # lane_data Moonraker DB convention
│
├── audits/                   # Safety audit, security review
├── store/android/            # Play Store listing assets
└── images/                   # Screenshots (+ images/user/)

moonraker-plugin/
└── README.md                 # HelixPrint plugin docs
```

---

## Quick Start

**I want to...**

| Goal | Start Here |
|------|------------|
| Install HelixScreen | [Installation Guide](user/INSTALL.md) |
| Use HelixScreen | [User Guide](user/USER_GUIDE.md) |
| Build from source | [Development Guide](devel/DEVELOPMENT.md) |
| Contribute code | [Development Guide - Contributing](devel/DEVELOPMENT.md#contributing) |
| Set up a fresh checkout and first build | [Onboarding](devel/ONBOARDING.md) |
| Fix layouts / contribute UI | [UI Contributor Guide](devel/UI_CONTRIBUTOR_GUIDE.md) |
| Write my first contribution | [Your First Contribution](devel/YOUR_FIRST_CONTRIBUTION.md) |
| Debug "my change did nothing" | [Contributor Gotchas](devel/CONTRIBUTOR_GOTCHAS.md) |
| Create XML layouts | [LVGL 9 XML Guide](devel/LVGL9_XML_GUIDE.md) |
| Understand the architecture | [Architecture router](devel/ARCHITECTURE.md) → chapter series |
| Cross-compile for Pi | [Build System - Cross-Compilation](devel/BUILD_SYSTEM.md#cross-compilation-embedded-targets) |

---

## Community

**[Join the HelixScreen Discord](https://discord.gg/RZCT2StKhr)** — Get help, share your setup, and follow development.

**Bug Reports & Feature Requests:** [GitHub Issues](https://github.com/prestonbrown/helixscreen/issues)

---

*Back to [Project README](../README.md)*
