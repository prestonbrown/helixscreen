<p align="center">
  <img src="assets/images/helix-icon-256.png" alt="HelixScreen" width="128"/>
  <br>
  <h1 align="center">HelixScreen</h1>
  <p align="center"><strong>A modern touch interface for Klipper 3D printers</strong></p>
  <p align="center"><a href="https://helixscreen.org">helixscreen.org</a></p>
</p>

<p align="center">
  <a href="https://github.com/prestonbrown/helixscreen/actions/workflows/build.yml"><img src="https://github.com/prestonbrown/helixscreen/actions/workflows/build.yml/badge.svg?branch=main" alt="Build"></a>
  <a href="https://github.com/prestonbrown/helixscreen/actions/workflows/quality.yml"><img src="https://github.com/prestonbrown/helixscreen/actions/workflows/quality.yml/badge.svg?branch=main" alt="Code Quality"></a>
  <a href="https://www.gnu.org/licenses/gpl-3.0"><img src="https://img.shields.io/badge/License-GPLv3-blue.svg" alt="License: GPL v3"></a>
  <a href="https://lvgl.io/"><img src="https://img.shields.io/badge/LVGL-9.6.1-green.svg" alt="LVGL"></a>
  <img src="https://img.shields.io/badge/platform-Linux%20%7C%20macOS-lightgrey.svg" alt="Platform">
  <a href="https://github.com/prestonbrown/helixscreen/releases"><img src="https://img.shields.io/github/v/release/prestonbrown/helixscreen?label=version" alt="Version"></a>
  <a href="https://discord.gg/RZCT2StKhr"><img src="https://img.shields.io/discord/1472057991346782238?logo=discord&label=Discord&color=5865F2" alt="Discord"></a>
</p>

Your printer can do way more than your current touchscreen lets you. Bed mesh visualization, input shaper graphs, multi-material management, print history — it's all trapped in a browser tab. HelixScreen puts it at your fingertips.

Fast, beautiful, and frugal enough to run on hardware you already own — your printer's onboard SoC, a Raspberry Pi from a drawer, or anything newer.

Run it right on your printer, or on a separate device — a spare Pi, a mini PC, even your desktop — as a remote screen pointed at your printer's Moonraker over the network. Great for a floor-standing printer with a screen up on your desk.

---

**Quick Links:** [Website](https://helixscreen.org) · [Features](#features) · [Screenshots](#screenshots) · [Installation](#installation) · [User Guide](docs/user/USER_GUIDE.md) · [FAQ](#faq) · [Contributing](CONTRIBUTING.md) · [Changelog](CHANGELOG.md) · [Discord](https://discord.gg/RZCT2StKhr)

---

## Why HelixScreen?

- **Customizable dashboard** — Multi-page grid with drag-to-reposition, edge resize, and 40+ widgets including temperature graphs, fan arcs, and power toggles
- **Every feature at your fingertips** — 30+ panels, 20+ overlays, 20+ modals, 300+ XML layouts
- **About 15MB of RAM once running, ~75MB disk:** measured on printers like the Elegoo Centauri Carbon, Flashforge AD5M and Creality K1. It uses up to about 21MB in the first minutes after it starts, and about 5MB of the total is its own data; the rest is program code the system can reclaim when it needs room. A 64-bit Pi uses several times more. Your printer's onboard SoC or an older Pi is plenty, so there is no need to buy new hardware.
- **Over 100 printers in the database** — Auto-detects your hardware and configures itself
- **Multi-material ready** — 11 filament systems: AFC, Happy Hare, ACE, AD5X IFS, CFS, Snapmaker U1, QIDI Box, OpenAMS, Bondtech INDX (early support), any system publishing the Lane Status Surface (Lane Status), and tool changers including MedusaHC hotend changers, all with Spoolman
- **Exclude objects** — Tap-to-exclude overhead map view with object outlines during prints
- **Looks great** — Light/dark theme presets, responsive layouts, GPU-accelerated blur
- **First-run wizard** — Guided setup discovers your printer's capabilities
- **Translated** — English (US and UK), German, Spanish, French, Italian, Portuguese, Russian, Polish, Turkish, Dutch, Swedish, Chinese, Japanese, and Korean. Ukrainian can be chosen and is waiting for its translation

<details>
<summary><strong>Technical comparison</strong></summary>

| Feature | HelixScreen | GuppyScreen | KlipperScreen |
|---------|-------------|-------------|---------------|
| UI Framework | LVGL 9 XML | LVGL 8 C | GTK 3 (Python) |
| Declarative UI | Full XML with reactive bindings | C only | Python only |
| RAM Usage | ~15MB once running, up to ~21MB at start (32-bit printers) | ~7-8MB (as GrumpyScreen) | ~50MB with X server |
| Disk Size | ~75-115MB | ~60-80MB | ~50MB |
| Multi-Material | 11 filament systems | Limited | Basic |
| Printer Database | 100+ models | — | Manual config |
| Display Layouts | Auto-detecting (480x320 to 1024x600, plus ultrawide and portrait) | Fixed | Configurable |
| Internationalization | 15 languages | — | 40+ languages |
| Status | Stable, actively developed | Inactive | Mature (maintenance) |
| Language | C++17 | C | Python 3 |

RAM is resident memory measured on an Elegoo Centauri Carbon in December 2026, plus the median our telemetry reports across the AD5M, CC1 and K1. KlipperScreen's figure includes its X server and was measured on a FlashForge Adventurer 5M Pro in February 2026. GuppyScreen's was measured on GrumpyScreen, the actively developed fork of the same code. The method and raw numbers are in [docs/devel/PERFORMANCE.md](docs/devel/PERFORMANCE.md#memory-measured-on-the-cc1-2026-12-17).

</details>

## Screenshots

<img src="docs/images/readme-themes.png" alt="The home screen mid-print in the Bamboo, Tokyo Night, Catppuccin light and Gruvbox themes" width="800"/>

The home screen mid-print in four of the built-in themes: Bamboo, Tokyo Night, Catppuccin light and Gruvbox.

### Print Status
<img src="docs/images/readme-print-status.png" alt="Print Status with a live 3D render of the model" width="800"/>

### Themes
<img src="docs/images/readme-theme-preview.png" alt="Theme preview in Material Design light" width="400"/> <img src="docs/images/readme-theme-editor.png" alt="Theme color editor in Material Design light" width="400"/>

Preview any theme in light or dark, then recolor it in the editor.

### Print File Browser
<img src="docs/images/screenshot-print-select-card.png" alt="Print Select" width="800"/>

### Bed Mesh Visualization
<img src="docs/images/screenshot-bed-mesh-panel.png" alt="Bed Mesh" width="800"/>

<details>
<summary><strong>More screenshots</strong></summary>

### Controls Panel
<img src="docs/images/screenshot-controls-panel.png" alt="Controls Panel" width="800"/>

### Motion Controls
<img src="docs/images/screenshot-motion-panel.png" alt="Motion Controls" width="800"/>

### AMS / Filament Management
<img src="docs/images/screenshot-ams-panel.png" alt="AMS Panel" width="800"/>

### Input Shaper Results
<img src="docs/images/screenshot-shaper-results.png" alt="Input Shaper Results" width="800"/>

### PID Tuning
<img src="docs/images/screenshot-pid-panel.png" alt="PID Tuning" width="800"/>

### Settings
<img src="docs/images/screenshot-settings-panel.png" alt="Settings" width="800"/>

### First-Run Wizard
<img src="docs/images/screenshot-wizard-wifi.png" alt="Setup Wizard" width="800"/>

</details>

See [docs/devel/GALLERY.md](docs/devel/GALLERY.md) for the full gallery.

## Features

**Dashboard** — Customizable multi-page grid with drag-to-reposition, edge resize, and a catalog of 40+ widgets. Temperature graphs, fan arcs, power toggles, camera feeds, active spool, favorite macros — add what matters, hide what doesn't. Per-breakpoint layout persistence.

**Printer Control** — Print management with G-code preview, motion controls, temperature presets with per-material overrides, multi-fan control, Z-offset, speed/flow tuning, live filament consumption tracking, power device management.

**Multi-Material** — 11 filament systems: AFC (Box Turtle, ViViD), Happy Hare (ERCF, 3MS, Tradrack, Night Owl), ACE (Anycubic ACE Pro), AD5X IFS, Creality CFS, Snapmaker U1 (with RFID spool recognition, and with ACE Pro units through multiACE), QIDI Box, OpenAMS, Bondtech INDX (early support), any system publishing the Lane Status Surface (Lane Status), and tool changers, including MedusaHC hotend changers, whose dock sensors and filament feeder are driven on top of klipper-toolchanger. Multi-unit and multi-backend support. Full Spoolman integration with spool creation wizard.

**Visualization** — 3D G-code layer preview with memory-aware geometry budgets, 3D bed mesh with async rendering, print thumbnails, frequency response charts, unified temperature graph.

**Calibration** — Input shaper with frequency response charts, belt balance comparison, PID tuning with live graph, MPC calibration (Kalico), bed mesh, screws tilt adjust, Z-offset, firmware retraction, probe management.

**Integrations** — HelixPrint plugin, power devices with quick-toggle, print history, timelapse (Moonraker plugin), exclude objects with tap-to-exclude map view, LED control (5 backends), sound alerts (SDL/PWM/M300), Bluetooth label printing (Brother QL/PT, Niimbot, MakeID).

**Display** — Auto-detecting layout system (480x320 through 1024x600, plus ultrawide and portrait — see below), display rotation (0/90/180/270) with auto-detection, light/dark theme presets and live theme editor, GPU-accelerated backdrop blur, screensavers.

**System** — First-run wizard with guided hardware discovery, over 100 printer models with auto-detection, translated interface, opt-in crash reporting with debug bundles, KIAUH installer, versioned config migration.

## Supported Platforms

| Platform | Architecture | Status |
|----------|-------------|--------|
| Raspberry Pi 3/4/5, CM4, Zero 2 W (64-bit) | aarch64 | Tested |
| Raspberry Pi 3/4 (32-bit) | armhf | Tested |
| BTT Pad / CB1 / CB2 / Manta | aarch64 | Tested |
| Creality K1 / K1C / K1 Max | MIPS32 | Tested |
| Creality K2 Pro / K2 Plus / K2 SE | ARM (musl) | Tested⁵ |
| Creality Sonic Pad | armhf | Tested |
| Flashforge AD5M / AD5M Pro | armv7-a | Tested |
| Flashforge AD5X | MIPS32 | Tested⁶ |
| Flashforge Creator 5 / Creator 5 Pro (four-head tool changer) | MIPS32 | Tested⁷ |
| QIDI Q2, Max 4, Plus 5 | aarch64 | Supported¹ |
| Snapmaker U1 (SnapSwap toolchanger) | aarch64 | Tested³ |
| WonderMaker ZR Ultra-S (four-head tool changer, [guide](docs/user/guide/install-zr-ultra-s.md)) | aarch64 | Community, from 1.2 |
| Sovol SV06 / SV08 | Pi build | Tested |
| Sovol M1D Essential and Advanced (fixed head plus six swappable nozzles) | Pi build | Preliminary: screen, touch and tool changes work on a real one, the rest is tested in simulation |
| Elegoo Centauri Carbon | armv7-a | Tested² |
| x86 Mini PC (Debian) | x86_64 | Tested |
| Linux desktop or laptop, in a window ([guide](docs/user/guide/install-linux-desktop.md)) | x86_64 | Beta, from the next 1.1 release |
| macOS / Linux, built from source | x86_64 / ARM64 | Development / CI |
| Android phone, tablet or TV | arm64 / armv7 / x86_64 | Supported⁴ |


¹ Only the QIDI models with a Linux framebuffer display (Q2, Max 4, Plus 5) can run HelixScreen on the printer. Their stock firmware runs standard Moonraker and works as is; the community firmwares [FreeDi](https://github.com/Phil1988/FreeDi), [Q2-Firmware](https://github.com/53Aries/Q2-Firmware) and [FreeQIDI](https://github.com/Phil1988/FreeQIDI) are optional. Older models (X-Smart 3, X-Plus 3, X-Max 3, Q1 Pro, Plus 4) use the MKS PI smart panel, a serial HMI that is the screen itself, so an on-printer install needs a screen replacement first ([display compatibility](docs/devel/printers/QIDI_SUPPORT.md#display-compatibility)). Remote-control mode works on all six QIDI models.

² Elegoo Centauri Carbon requires the community [OpenCentauri COSMOS](https://github.com/OpenCentauri/cosmos) firmware, version 26.07.0 or newer ([docs](https://docs.opencentauri.cc/klipper-conversion/cosmos/cosmos/); stock Elegoo firmware has no SSH, Klipper, or Moonraker). Ships with factory white-balance calibration for the 4.3" panel.

³ Snapmaker U1 needs SSH access. Stock firmware (1.2+) provides it via the **Root access** option in printer settings; the community [PAXX Extended Firmware](https://github.com/paxx12-snapmaker-u1/SnapmakerU1-Extended-Firmware) enables SSH by default and is the easiest path. Tested on PAXX 1.3.x/1.4.x; the stock-firmware path is unverified on a real stock device. Reinstall HelixScreen after any firmware update — it resets system files and the stock screen returns until you reinstall.

⁴ Android is a **remote** client only. It monitors and controls a printer over your network and does not replace a printer's own panel. Needs Android 7.0 or newer. Install it from [Google Play](https://play.google.com/store/apps/details?id=org.helixscreen.app), or install the APK yourself from a [GitHub release](https://github.com/prestonbrown/helixscreen/releases/latest). See [Android app](docs/user/guide/install-android.md).

⁵ The K2 series works on stock firmware. [Jacobean's firmware](https://jacob10383.github.io/k2-plus-custom-firmware/) for the K2 Plus and K2 Pro is supported too and installs HelixScreen itself. See the [K2 guide](docs/user/guide/install-k2.md).

⁶ The AD5X needs community firmware: [ZMOD](https://github.com/ghzserg/zmod) 1.7.0 or newer, or [Kiln OS](https://github.com/kilnos-labs/kiln-os), which comes with its own build of HelixScreen. See the [AD5X guide](docs/user/guide/install-ad5x.md).

⁷ The Creator 5 needs community firmware: [Z-Mod](https://wiki.zmod.link/C5PRO/) or [Reforge](https://github.com/Klipper4FlashForge/firmware). [OpenCreator](https://opencreatorcfw.github.io/) offers HelixScreen too; HelixScreen recognizes it, but the team has not tested it.

## Installation

> **Run these commands on whatever machine will drive the display.**
> For an on-printer screen, that's your printer's host — SSH into your Raspberry Pi, BTT board, or (for all-in-one printers like Creality K1/K2, Flashforge AD5M/Pro) directly into the printer.
> For a **remote screen** on a separate device (a spare Pi, mini PC, etc.), run them there instead, then point it at your printer's Moonraker (IP + port `7125`) in the setup wizard. See [Remote screen setup](docs/user/INSTALL.md#remote-screen-setup-run-on-a-separate-device).

**Without a terminal:** the [HelixScreen Installer](https://helixscreen.org/installer/) is a desktop app for Windows, macOS and Linux. It finds your printer on the network and installs or updates HelixScreen on the printers it handles. The [Installation Guide](docs/user/INSTALL.md#easy-installer-desktop-app) lists what it can do for each one.

**One-line install:**
```bash
curl -sSL https://releases.helixscreen.org/install.sh | sh
```

The installer auto-detects your platform, downloads the correct binary, sets up the service, and launches the first-run wizard. To update:
```bash
curl -sSL https://releases.helixscreen.org/install.sh | sh -s -- --update
```

To install or roll back to a specific release (e.g. a last-known-good version), pass `--version` with the tag:
```bash
curl -sSL https://releases.helixscreen.org/install.sh | sh -s -- --version v0.99.111
```

Add `--clean` to wipe HelixScreen's settings and start fresh (it asks for confirmation first; your Klipper/Moonraker config and G-code are untouched). Combine the two to reinstall a specific version with default settings: `--clean --version v0.99.111`.

Also available through [KIAUH](https://github.com/dw-0/kiauh) as an extension.

**Flashforge AD5M/Pro:** Install the [Forge-X](https://github.com/DrA1ex/ff5m) firmware mod and then HelixScreen, or turn HelixScreen on from [ZMOD](https://github.com/ghzserg/zmod). See the [AD5M guide](docs/user/guide/install-ad5m.md).

**Android:** There is an Android app for watching and controlling a printer from a phone or tablet. Install it from [Google Play](https://play.google.com/store/apps/details?id=org.helixscreen.app), or download the APK from the [latest release](https://github.com/prestonbrown/helixscreen/releases/latest) and install it. `helixscreen-android-arm64-v<VERSION>.apk` covers essentially any modern phone or tablet. Nothing gets installed on the printer; the app just needs to reach Moonraker on your network. See [Android app](docs/user/guide/install-android.md).

See the [Installation Guide](docs/user/INSTALL.md) for detailed instructions, display configuration, and troubleshooting.

## Development

**Want to contribute? Start at [CONTRIBUTING.md](CONTRIBUTING.md)** — it routes you by what you want to do. New contributors follow a marked path: onboarding (environment + build + a 15-minute mental model) → an annotated first contribution → the per-subsystem architecture guide.

The short version, if you just want to see it run:

```bash
# Check/install dependencies
make check-deps && make install-deps

# Build
make -j

# Run with mock printer (no hardware needed) — 'S' takes a screenshot;
# -v (INFO), -vv (DEBUG), -vvv (TRACE) for logging
./build/bin/helix-screen --test -vv

# Run one area's tests, then the C++ suite and the shell suite
make t F='[tag]'
make full-test-run
```

XML layouts hot-reload by default on native builds — edit `ui_xml/*.xml`, save, watch the running UI update live.

**Test suite:** 25,000+ test cases across 1,800+ test files covering printer state, UI components, XML parsing, multi-material, and more.

For the daily-workflow reference (run flags, logging, config, IDE setup), see [docs/devel/DEVELOPMENT.md](docs/devel/DEVELOPMENT.md).

## FAQ

**How is this different from GuppyScreen/KlipperScreen?**
More features, about 15MB of RAM once running on 32-bit printers against about 50MB for KlipperScreen and its X server, and actively developed. The lighter footprint means the printer you have or a Pi you've owned for years is plenty — no need to chase new SBC hardware. See the [comparison table](#why-helixscreen).

**Can I run HelixScreen on a separate device instead of on my printer?**
Yes. Install it on any supported Linux device — a spare Pi, a mini PC, even your desktop — and enter your printer's IP in the wizard's Moonraker step. This is ideal when the printer is on the floor and you want the screen at your desk. Point it at Moonraker (port `7125`), not Mainsail/Fluidd. See [Remote screen setup](docs/user/INSTALL.md#remote-screen-setup-run-on-a-separate-device).

**Which printers are supported?**
Any Klipper + Moonraker printer. Over 100 models in the auto-detection database spanning Voron, Creality, QIDI, Anycubic, Flashforge, Sovol, RatRig, FLSUN, Elegoo, Prusa, Snapmaker, and more. The wizard auto-discovers your printer's capabilities even if it's not in the database.

**What screen sizes are supported?**
800x480 and 1024x600 are the well-tested landscape sizes; 480x320 runs but is tight in places. Display rotation (0/90/180/270) with auto-detection.

**Ultrawide (e.g. 1920x440) and portrait (e.g. 480x800) both work.** The layout engine detects either orientation, sizes the grid from the screen, and gives each its own home dashboard layout. Portrait also has dedicated layouts for Print Status, Print Tune, Motion, Bed Mesh and the temperature graph, while the app shell and navigation bar are single files that adapt via `ui_is_portrait`; ultrawide has nothing beyond the dashboard. Panels without a dedicated layout use the adaptive fallback, which is why landscape is still the most polished of the three. Both keep gaining per-panel work, and both are open for contributions that need only XML, not C++ — see the [UI Contributor Guide](docs/devel/UI_CONTRIBUTOR_GUIDE.md).

**What multi-material systems work?**
HelixScreen supports 11 filament systems: AFC (Box Turtle, ViViD), Happy Hare (ERCF, 3MS, Tradrack, Night Owl), ACE (Anycubic ACE Pro), AD5X IFS, Creality CFS, Snapmaker U1 (with RFID spool recognition, and with ACE Pro units through multiACE), QIDI Box, OpenAMS, Bondtech INDX (early support), any system publishing the Lane Status Surface (Lane Status), and tool changers (viesturz/klipper-toolchanger, including MedusaHC hotend changers). Full Spoolman integration for spool management.

See [docs/user/FAQ.md](docs/user/FAQ.md) for the full FAQ.

## Troubleshooting

| Issue | Solution |
|-------|----------|
| SDL2 or build tools missing | `make install-deps` |
| Submodule empty | `git submodule update --init --recursive` |
| Can't connect to Moonraker | Check IP/port in settings.json |
| Wizard not showing | Delete settings.json to trigger it |
| Display upside down | Set rotation in settings or check `panel_orientation` in `/proc/cmdline` |

See [docs/user/TROUBLESHOOTING.md](docs/user/TROUBLESHOOTING.md) for more solutions, or open a [GitHub issue](https://github.com/prestonbrown/helixscreen/issues).

## Documentation

### User Guides
| Guide | Description |
|-------|-------------|
| [Installation](docs/user/INSTALL.md) | Setup for Pi, Sonic Pad, K1, K2, AD5M, AD5X, QIDI |
| [User Guide](docs/user/USER_GUIDE.md) | Using HelixScreen — panels, overlays, settings |
| [Configuration](docs/user/CONFIGURATION.md) | All settings with examples |
| [Upgrading](docs/user/UPGRADING.md) | Version upgrade instructions |
| [FAQ](docs/user/FAQ.md) | Common questions |
| [Troubleshooting](docs/user/TROUBLESHOOTING.md) | Problem solutions |
| [Telemetry & Privacy](docs/user/TELEMETRY.md) | What data is collected (opt-in) |

### Developer Guides
| Guide | Description |
|-------|-------------|
| [Development](docs/devel/DEVELOPMENT.md) | Daily workflow: run flags, logging, config, IDE setup |
| [Architecture](docs/devel/ARCHITECTURE.md) | Whole-app model + guide to the 15 architecture chapters |
| [LVGL9 XML Guide](docs/devel/LVGL9_XML_GUIDE.md) | XML syntax reference |
| [UI Contributor Guide](docs/devel/UI_CONTRIBUTOR_GUIDE.md) | Breakpoints, tokens, colors, widgets |
| [Changelog](CHANGELOG.md) | Release history |
| [Roadmap](https://github.com/prestonbrown/helixscreen/issues) | Feature timeline (labeled issues) |

## Community

**[Join the HelixScreen Discord](https://discord.gg/RZCT2StKhr)** — Get help, share your setup, request features, and follow development.

**Also discussed in:**
- [FuriousForging Discord](https://discord.gg/Cg4yas4V) — #mods-and-projects ([jump to HelixScreen topic](https://discord.com/channels/1323351124069191691/1444485365376352276))
- [VORONDesign Discord](https://discord.gg/voron) — #voc_works ([jump to HelixScreen topic](https://discord.com/channels/460117602945990666/1468467369407156346))

### Co-Maintainers Wanted

We're looking for co-maintainers to help grow HelixScreen! You can contribute broadly across the project or own a specific area that interests you:

- **Printer support** — Maintain builds and testing for specific platforms (Creality, QIDI, Flashforge, etc.)
- **Multi-material backends** — Own a filament system integration (AFC, Happy Hare, ACE, CFS, etc.)
- **UI/UX** — Help design and implement panels, overlays, and responsive layouts
- **Localization** — Maintain translations for your language
- **Documentation** — Keep guides accurate and help new users get started
- **Testing & CI** — Expand the test suite and maintain build infrastructure

If you're interested, join the [Discord](https://discord.gg/RZCT2StKhr) and introduce yourself, or open a [GitHub Discussion](https://github.com/prestonbrown/helixscreen/discussions).

**Bug Reports & Feature Requests:** [GitHub Issues](https://github.com/prestonbrown/helixscreen/issues) — please include your printer model and logs (`helix-screen -vv`) when reporting bugs.

## License

GPL v3 — See [LICENSE](LICENSE) for details. Third-party components and their licenses are listed
in [COPYRIGHT](COPYRIGHT).

HelixScreen also carries [additional permissions](LICENSE-EXCEPTIONS.md) under GPL section 7. They
allow distributing it through app stores such as Apple's App Store and TestFlight, and combining it
with OpenSSL and with Google's Play In-App Updates library, whose terms would otherwise conflict with
the GPL. Contributions are assigned to 356C LLC: see
[CONTRIBUTING.md](CONTRIBUTING.md#license).

One exception: **[`lib/helix-xml/`](lib/helix-xml/) is MIT**, not GPL. It is a permanent fork of the
declarative XML UI engine that shipped inside LVGL core until v9.5 removed it and moved it to the
commercial LVGL Pro. We forked from the last MIT commit (`a15dcbeb5`, 2026-01-26) and keep our own
contributions to it under MIT so the engine stays usable as a standalone library. See
[`lib/helix-xml/README.md`](lib/helix-xml/README.md).

## Acknowledgments

**Inspired by:** [GuppyScreen](https://github.com/ballaswag/guppyscreen) (general architecture, LVGL-based approach), [KlipperScreen](https://github.com/KlipperScreen/KlipperScreen) (feature inspiration)

**Built with:** [LVGL 9.6.1](https://lvgl.io/), [Klipper](https://www.klipper3d.org/), [Moonraker](https://github.com/Arksine/moonraker), [libhv](https://github.com/ithewei/libhv), [spdlog](https://github.com/gabime/spdlog), [SDL2](https://www.libsdl.org/), and `helix-xml` (our MIT fork of LVGL's XML engine)

**AI-Assisted Development:** Built with [Claude Code](https://github.com/anthropics/claude-code) by [Anthropic](https://www.anthropic.com/)
