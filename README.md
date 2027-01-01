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
  <img src="https://img.shields.io/badge/platform-Linux%20%7C%20Android%20%7C%20iOS-lightgrey.svg" alt="Platform">
  <a href="https://github.com/prestonbrown/helixscreen/releases"><img src="https://img.shields.io/github/v/release/prestonbrown/helixscreen?label=version" alt="Version"></a>
  <a href="https://discord.gg/RZCT2StKhr"><img src="https://img.shields.io/discord/1472057991346782238?logo=discord&label=Discord&color=5865F2" alt="Discord"></a>
</p>

Your printer can do more than its touchscreen shows you. Bed mesh maps, input shaper graphs, multi-material management and print history usually live in a browser tab. HelixScreen puts them on the printer's own screen.

It runs on hardware you already own: the computer inside your printer, a Raspberry Pi from a drawer, or anything newer.

> **This page describes the newest version of HelixScreen.** Some features here may still be in beta and not yet in the stable release. [Beta releases](docs/user/guide/beta-features.md) explains how to try them and how to go back.

> ### Using OrcaSlicer? Set Printer Agent to Moonraker
> One setting lets Orca load your spools' materials and colors from HelixScreen. Most printer profiles, including Elegoo's and FlashForge's, sync nothing until you change it. [See how, and what your printer starts on](docs/user/guide/orca-filament-sync.md#set-printer-agent-to-moonraker).

Run it right on your printer, or on a separate device — a spare Pi, a mini PC, even your desktop — as a remote screen pointed at your printer's Moonraker over the network. Great for a floor-standing printer with a screen up on your desk.

---

**Quick Links:** [Website](https://helixscreen.org) · [Features](#features) · [Screenshots](#screenshots) · [Installation](#installation) · [User Guide](docs/user/USER_GUIDE.md) · [FAQ](#faq) · [Contributing](CONTRIBUTING.md) · [Changelog](CHANGELOG.md) · [Discord](https://discord.gg/RZCT2StKhr)

---

## Why HelixScreen?

- **A home screen you lay out yourself:** several pages, more than 40 widgets you drag and resize, and three ready-made layouts (Glance, Balanced and Pro) to start from.
- **About 15MB of RAM once running, ~75MB disk:** measured on printers like the Elegoo Centauri Carbon, Flashforge AD5M and Creality K1. It uses up to about 21MB in the first minutes after it starts, and about 5MB of the total is its own data; the rest is program code the system can reclaim when it needs room. A 64-bit Pi uses several times more. Your printer's onboard SoC or an older Pi is plenty, so there is no need to buy new hardware.
- **Over 100 printers in the database:** it recognizes your printer and sets itself up, and any other Klipper printer works too.
- **Multi-material ready:** 11 filament systems: AFC, Happy Hare, ACE, AD5X IFS, CFS, Snapmaker U1, QIDI Box, OpenAMS, Bondtech INDX (early support), any system publishing the Lane Status Surface (Lane Status), and tool changers including MedusaHC hotend changers, all with Spoolman
- **Calibration from the screen:** guided runs, printed tests you judge by eye, and results you can save or throw away.
- **Exclude objects:** tap a failed part on an overhead map to skip it and finish the rest.
- **Updates you can trust:** an update installs only when its signatures check out. On many printers a failed update rolls back by itself.
- **Set up from a browser:** Web Setup changes settings and arranges the home screen from your computer.
- **Looks good on your screen:** 22 built-in themes, light and dark modes, and layouts from 480x272 up, including ultrawide and portrait.
- **Speaks your language:** English (US and UK), German, Spanish, French, Italian, Portuguese, Russian, Polish, Turkish, Dutch, Swedish, Chinese, Japanese, and Korean. Ukrainian can be chosen and is waiting for its translation.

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
| Display Layouts | Auto-detecting (480x272 to 1280x720, plus ultrawide and portrait) | Fixed | Configurable |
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

### Heater Calibration
<img src="docs/images/screenshot-pid-panel.png" alt="Heater Calibration" width="800"/>

### Settings
<img src="docs/images/screenshot-settings-panel.png" alt="Settings" width="800"/>

### First-Run Wizard
<img src="docs/images/screenshot-wizard-wifi.png" alt="Setup Wizard" width="800"/>

</details>

See [docs/devel/GALLERY.md](docs/devel/GALLERY.md) for the full gallery.

## Features

**Home screen.** Pages of widgets you place, resize and repeat: temperature graphs, fans, power switches, camera, active spool, favorite macros. The layout is kept separately for each screen size. With several printers, the Printers dashboard shows the state of each one.

**Printing.** File browser with thumbnails, a 3D G-code preview, checks for the wrong nozzle size or bed plate before a print starts, live speed, flow and Z tuning, exclude objects, timelapse, print history and a camera view. After a power cut, a print can be resumed on the [printers that support it](docs/user/guide/printing.md).

**Filament.** 11 filament systems: AFC (Box Turtle, ViViD), Happy Hare (ERCF, 3MS, Tradrack, Night Owl), ACE (Anycubic ACE Pro), AD5X IFS, Creality CFS, Snapmaker U1 (with RFID spool recognition, and with ACE Pro units through multiACE), QIDI Box, OpenAMS, Bondtech INDX (early support), any system publishing the Lane Status Surface (Lane Status), and tool changers, including MedusaHC hotend changers, whose dock sensors and filament feeder are driven on top of klipper-toolchanger. Your unit is drawn as it looks, with live spool colors. Spoolman, filament dryers, guided load, cold pull and spool labels are built in.

**Calibration.** Bed mesh, screws tilt adjust, Z offset (also per material), PID and MPC (Kalico), input shaper with frequency charts, pressure advance per filament or per lane, belt balance, rotation distance, skew and shrinkage, max flow and wall speed. [The calibration guide](docs/user/guide/calibration.md) says which one you need.

**Machine control.** Motion with per-axis homing, temperatures with per-material presets, fans, lights, power devices, macros, a G-code console, and maintenance reminders.

**Look and feel.** Layouts for landscape, portrait and ultrawide screens, rotation, 22 built-in themes with a live editor, screensavers, a screen lock, and sounds.

**Remote use.** Watch and control the screen from a browser, change settings in [Web Setup](docs/user/guide/web-setup.md), or run HelixScreen as an app on [Android](docs/user/guide/install-android.md), [iPhone and iPad](docs/user/guide/install-ios.md), or a [Linux desktop](docs/user/guide/install-linux-desktop.md).

**Add-ons.** The [HelixPrint plugin](docs/user/guide/helixprint-plugin.md) adds features to Moonraker, Lua plugins add your own [widgets](docs/devel/PLUGIN_TUTORIAL.md), and supported label printers from Brother, Phomemo, Polono, Niimbot and MakeID print spool labels.

**Upkeep.** A setup wizard, signed updates, rollback and overnight installs [where the printer allows them](docs/user/guide/settings/updates.md), and debug bundles you choose to send. Usage data is off unless you turn it on.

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
| Linux desktop or laptop, in a window ([guide](docs/user/guide/install-linux-desktop.md)) | x86_64 | Beta |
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

There are two ways to install, and both give you the same HelixScreen.

### Easy installer (no terminal)

**[Download the HelixScreen easy installer](https://helixscreen.org/installer/)**, a desktop app for Windows, macOS and Linux. It finds your printer on the network, checks it, and installs or updates HelixScreen. On some printers it only updates, and a few it doesn't handle: see [what it can do for each printer](docs/user/INSTALL.md#what-the-easy-installer-can-do-for-each-printer).

### From the command line

> **Run these commands on whatever machine will drive the display.**
> For an on-printer screen, that's your printer's host — SSH into your Raspberry Pi, BTT board, or (for all-in-one printers like Creality K1/K2, Flashforge AD5M/Pro) directly into the printer.
> For a **remote screen** on a separate device (a spare Pi, mini PC, etc.), run them there instead, then point it at your printer's Moonraker (IP + port `7125`) in the setup wizard. See [Remote screen setup](docs/user/INSTALL.md#remote-screen-setup-run-on-a-separate-device).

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
curl -sSL https://releases.helixscreen.org/install.sh | sh -s -- --version v1.1.7
```

Add `--clean` to wipe HelixScreen's settings and start fresh (it asks for confirmation first; your Klipper/Moonraker config and G-code are untouched). Combine the two to reinstall a specific version with default settings: `--clean --version v1.1.7`.

Also available through [KIAUH](https://github.com/dw-0/kiauh) as an extension.

**Flashforge AD5M/Pro:** Install the [Forge-X](https://github.com/DrA1ex/ff5m) firmware mod and then HelixScreen, or turn HelixScreen on from [ZMOD](https://github.com/ghzserg/zmod). See the [AD5M guide](docs/user/guide/install-ad5m.md).

**Docker:** see the [Docker guide](docs/user/guide/install-docker.md).

**iPhone and iPad:** a beta app, through Apple's TestFlight. See [iPhone and iPad app](docs/user/guide/install-ios.md).

**Android:** There is an Android app for watching and controlling a printer from a phone or tablet. Install it from [Google Play](https://play.google.com/store/apps/details?id=org.helixscreen.app), or download the APK from the [latest release](https://github.com/prestonbrown/helixscreen/releases/latest) and install it. `helixscreen-android-arm64-v<VERSION>.apk` covers essentially any modern phone or tablet. Nothing gets installed on the printer; the app just needs to reach Moonraker on your network. See [Android app](docs/user/guide/install-android.md).

See the [Installation Guide](docs/user/INSTALL.md) for detailed instructions, display configuration, and troubleshooting.

## Development

**Want to contribute? Start at [CONTRIBUTING.md](CONTRIBUTING.md)** — it routes you by what you want to do. New contributors follow a marked path: onboarding (environment + build + a 15-minute mental model) → an annotated first contribution → the per-subsystem architecture guide.

The short version, if you just want to see it run:

```bash
# Check/install dependencies
make check-deps && make install-deps

# Build
make

# Run with mock printer (no hardware needed) — 'S' takes a screenshot;
# -v (INFO), -vv (DEBUG), -vvv (TRACE) for logging
./build/bin/helix-screen --test -vv

# Run one area's tests, then the C++ suite and the shell suite
make t F='[tag]'
make full-test-run
```

XML layouts hot-reload by default on native builds — edit `ui_xml/*.xml`, save, watch the running UI update live.

**Test suite:** more than 12,000 test cases covering printer state, UI components, XML parsing, multi-material, and more.

For the daily-workflow reference (run flags, logging, config, IDE setup), see [docs/devel/DEVELOPMENT.md](docs/devel/DEVELOPMENT.md).

## FAQ

**How is this different from GuppyScreen/KlipperScreen?**
More features, about 15MB of RAM once running on 32-bit printers against about 50MB for KlipperScreen and its X server, and actively developed. The lighter footprint means the printer you have or a Pi you've owned for years is plenty — no need to chase new SBC hardware. See the [comparison table](#why-helixscreen).

**Can I run HelixScreen on a separate device instead of on my printer?**
Yes. Install it on any supported Linux device — a spare Pi, a mini PC, even your desktop — and enter your printer's IP in the wizard's Moonraker step. This is ideal when the printer is on the floor and you want the screen at your desk. Point it at Moonraker (port `7125`), not Mainsail/Fluidd. See [Remote screen setup](docs/user/INSTALL.md#remote-screen-setup-run-on-a-separate-device).

**Which printers are supported?**
Any Klipper + Moonraker printer. Over 100 models in the auto-detection database spanning Voron, Creality, QIDI, Anycubic, Flashforge, Sovol, RatRig, FLSUN, Elegoo, Prusa, Snapmaker, and more. The wizard auto-discovers your printer's capabilities even if it's not in the database.

**What screen sizes are supported?**
800x480 and 1024x600 are the well-tested landscape sizes. 1280x720 has its own home layouts, and 480x320 and 480x272 run but are tight in places. Display rotation (0/90/180/270) with auto-detection.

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
| [Installation](docs/user/INSTALL.md) | Which guide to follow for your printer, computer, phone or tablet |
| [User Guide](docs/user/USER_GUIDE.md) | Using HelixScreen — panels, overlays, settings |
| [Configuration](docs/user/CONFIGURATION.md) | All settings with examples |
| [Upgrading](docs/user/UPGRADING.md) | Version upgrade instructions |
| [Beta releases](docs/user/guide/beta-features.md) | Trying a beta and going back to stable |
| [FAQ](docs/user/FAQ.md) | Common questions |
| [Troubleshooting](docs/user/TROUBLESHOOTING.md) | Problem solutions |
| [Telemetry & Privacy](docs/user/TELEMETRY.md) | What data is collected (opt-in) |

### Developer Guides
| Guide | Description |
|-------|-------------|
| [Development](docs/devel/DEVELOPMENT.md) | Daily workflow: run flags, logging, config, IDE setup |
| [Architecture](docs/devel/ARCHITECTURE.md) | Whole-app model and a guide to the 17 architecture chapters |
| [LVGL9 XML Guide](docs/devel/LVGL9_XML_GUIDE.md) | XML syntax reference |
| [UI Contributor Guide](docs/devel/UI_CONTRIBUTOR_GUIDE.md) | Breakpoints, tokens, colors, widgets |
| [Plugin Tutorial](docs/devel/PLUGIN_TUTORIAL.md) | Build a Lua plugin with its own widget |
| [Translation Guide](docs/devel/TRANSLATION_CONTRIBUTOR_GUIDE.md) | Improve or add a language, no code needed |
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
