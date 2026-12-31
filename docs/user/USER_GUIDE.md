# HelixScreen User Guide

This guide covers everything you can do from HelixScreen's touchscreen. New to it? Start with [Getting Started](guide/getting-started.md), which tours the five navigation bar buttons and walks through the setup wizard. Looking for one thing? Find it in the table below or in the [Guide Contents](#guide-contents).

![The Home panel, with the five navigation bar buttons marked](../images/user/nav-bar.png)

---

## I Want To...

| I want to... | Where on the screen | Read more |
|--------------|---------------------|-----------|
| Start a print | **Home**, then **Print Files** on the print card | [Printing](guide/printing.md) |
| Reprint my last file | **Home**, then **Reprint** on the print card | [Printing](guide/printing.md) |
| Pause or cancel a print | The buttons along the bottom of the print screen | [During a Print](guide/printing.md#during-a-print) |
| Change speed or flow mid-print | **Tune** on the print screen | [Print Tune Overlay](guide/printing.md#print-tune-overlay) |
| Fix my first layer | **Tune** on the print screen, or **Z-Offset** on **Controls** | [Z Offset](guide/z-offset.md) |
| Stop printing one failed part | Press and hold the part in the print preview | [Exclude Object](guide/printing.md#exclude-object) |
| Watch the print on camera | A **Camera** widget, or **Settings > Devices > Camera** | [Camera](guide/camera.md) |
| Load or unload filament | **Filament** | [Filament Management](guide/filament.md#load--unload--purge) |
| Load a different slot or tool | **Filament**, then tap the slot | [The Filament System Panel](guide/filament-ams-panel.md) |
| Dry filament | **Filament**, then the temperature badge on a box, or **Advanced > Dry Filament** | [Filament Drying](guide/filament-drying.md) |
| Heat the nozzle or bed | **Controls**, or tap a heater on the Home screen | [Temperature Control](guide/temperature.md) |
| Move or home the print head | **Controls > Motion** | [Motion & Positioning](guide/motion.md) |
| Level my bed | **Controls > Bed Mesh**, or **Advanced > Calibration > Bed mesh** | [Calibration](guide/calibration.md#bed-mesh) |
| Tune input shaper | **Advanced > Calibration > Input shaper** | [Calibration](guide/calibration.md#input-shaper) |
| Run the main calibrations in one go | **Advanced > Calibration > Guided calibration** | [Calibration](guide/calibration.md#guided-calibration) |
| PID-tune a heater | **Advanced > Calibration > Heaters** | [Calibration](guide/calibration.md#heater-calibration-pid--mpc) |
| Run a macro | **Advanced > Macro Browser**, or a **Macros** widget | [Advanced Features](guide/advanced.md#macro-execution) |
| See past prints | **Advanced > Print History** | [Print History](guide/print-history.md) |
| Record a timelapse | **Settings > Printing > Timelapse** | [Timelapse](guide/timelapse.md) |
| Rearrange the home screen | Long-press the widget grid | [Edit Mode](guide/home-edit-mode.md) |
| Rearrange the home screen from a computer | Turn on Screen Sharing, open `setup/` in a browser | [Web Setup: Layout](guide/web-setup/layout.md) |
| Change settings, get logs or add a sound theme from a computer | Turn on Screen Sharing, open `setup/` in a browser | [Web Setup](guide/web-setup.md) |
| Change the theme | **Settings > Appearance > Theme Colors** | [Appearance](guide/settings/appearance.md) |
| Join a Wi-Fi network | **Settings > Connection** | [Connection](guide/settings/connection.md) |
| Lock the screen with a PIN | **Settings > System > Security** | [Security & Screen Lock](guide/security.md) |
| Fix taps that land in the wrong spot | **Settings > Touch & Input > Touch Calibration** | [Touch Calibration](guide/touch-calibration.md) |
| Update HelixScreen | **Settings > Updates** | [Updates](guide/settings/updates.md) |

Something not working? See [Troubleshooting](TROUBLESHOOTING.md) and the [FAQ](FAQ.md).

---

## Guide Contents

The guide follows how you use a printer day to day: your home screen, starting a job, watching it, and handling filament come first, then tuning and the things you set up once.

### Getting Started

- **[Getting Started](guide/getting-started.md)**: navigation, touch gestures, connection status, the first-run setup wizard, WiFi, and the on-screen keyboard.
- **[Supported Printers](guide/supported-printers.md)**: which printers get model-specific integration and what works on each.
- **[Installation](INSTALL.md)**: installing HelixScreen on your printer, a Klipper host, an Android or iPhone app, a K-Touch or a home server. To try it without touching the printer, [run it in a window on a Linux desktop](guide/install-linux-desktop.md).
  - Printer guides: [AD5M](guide/install-ad5m.md), [Adventurer 5X](guide/install-ad5x.md), [Creality K1](guide/install-k1.md), [K2](guide/install-k2.md), [Sonic Pad](guide/install-sonicpad.md), [QIDI](guide/install-qidi.md), [Centauri Carbon](guide/install-cc1.md), [Centauri Carbon 2](guide/install-cc2.md), [Snapmaker U1](guide/install-u1.md), [ZR Ultra-S](guide/install-zr-ultra-s.md).
  - Other hosts and devices: [Raspberry Pi and other Klipper hosts](guide/install-generic.md), [Docker](guide/install-docker.md), [BTT K-Touch](guide/install-esp32.md), [Android](guide/install-android.md), [iPhone and iPad](guide/install-ios.md).
  - Extra help: [printers the easy installer doesn't handle yet](guide/easy-installer-unsupported.md) and the [installer reference](guide/installer-reference.md).

![Setup Wizard](../images/user/wizard-wifi.png)

### Your Home Screen

The home screen is yours to build: pick the widgets, size them, and spread them across pages.

- **[Home Panel](guide/home-panel.md)**: the status area, the widget grid, multiple pages, and emergency stop.
- **[Edit Mode](guide/home-edit-mode.md)**: adding, moving, resizing and configuring widgets, and adding pages.
- **[Widget Catalog](guide/home-widgets.md)**: every widget, with details on the [print](guide/home-widgets-print.md), [filament](guide/home-widgets-filament.md), and [control and system](guide/home-widgets-controls.md) widgets.
- **[Printer Manager](guide/printer-manager.md)**: your printer's name, model and picture, its software versions, and the hardware HelixScreen found.

### Starting a Print

- **[Choosing and starting a print](guide/printing.md)**: browsing files, the preview, pre-print options, checking the file fits the printer, queueing, and sending prints from OrcaSlicer.
- **[Filament Mapping](guide/filament-mapping.md)**: matching each color in a multi-color file to a slot before the print starts.
- **[Filament Sync with OrcaSlicer](guide/orca-filament-sync.md)**: getting your slots' materials and colors into the slicer.
- **[Print History](guide/print-history.md)**: past jobs with statistics and trend charts, and reprinting a previous job.

![Print File Detail](../images/user/print-detail.png)

### Watching the Current Print

- **[During a print](guide/printing.md#during-a-print)**: progress, pausing at a layer, the tune overlay, Z-offset baby steps, excluding a failed object, the post-print summary, and resuming after a power loss.
- **[Z Offset by Material](guide/z-offset-by-material.md)**: a separate first-layer offset and bed mesh for each material, applied at every print start and saved per material.
- **[Print Monitoring & Failure Detection](guide/print-monitoring.md)**: the pre-print filament check and the response to camera-based failure detection.
- **[Camera](guide/camera.md)**: the camera widget and the fullscreen viewer.
- **[Screen Sharing and Remote Control](guide/screen-sharing.md)**: seeing and using the printer's screen from any browser, or as a webcam in Mainsail and Fluidd.
- **[Web Setup](guide/web-setup.md)**: HelixScreen's setup page in a computer's browser: [the home screen layout](guide/web-setup/layout.md), [settings](guide/web-setup/settings-tab.md) (with [LED settings and the label printer](guide/web-setup/leds-and-labels.md)), [logs, plugins, sound themes and debug bundles](guide/web-setup/files.md), and [calibration results and hardware health](guide/web-setup/history.md).

### Filament

- **[Filament Management](guide/filament.md)**: load, unload and purge, extrusion controls, the external spool, and running more than one filament system.
- **[The Filament System Panel](guide/filament-ams-panel.md)**: slots, lanes, and per-unit controls for AMS-style systems (AFC, Happy Hare, ACE, IFS, QIDI Box, OpenAMS, and more).
- **[Creality Filament System (CFS)](guide/filament-cfs.md)** and **[Tool Changers](guide/filament-tool-changers.md)**: what is specific to those systems, the Snapmaker U1 (with multiACE), MedusaHC, Creator 5 and Bondtech INDX.
- **[Filament Drying and Humidity](guide/filament-drying.md)**: per-unit drying controls, the dryer page and humidity monitoring.
- **[Filament Tracking & Spoolman](guide/filament-tracking.md)**: how material, color and remaining weight are tracked, with the built-in tracker or a Spoolman server.

![AMS Panel](../images/user/ams.png)

### Printer Control

- **[Temperature Control](guide/temperature.md)**: nozzle, bed and chamber targets, material presets, multiple extruders, and live graphs.
- **[Motion & Positioning](guide/motion.md)**: jogging, homing, tap-to-move, the bed map, parking, and emergency stop.
- **[Fans](guide/fans.md)**: speed control, RPM readouts, and renaming fans.
- **[Advanced Features](guide/advanced.md)**: the G-code console, macros, interactive prompts, power devices, notification history, and timelapse.
- **[Timelapse](guide/timelapse.md)**: Layer and Hyperlapse modes, the slicer line Layer mode needs, parking, and the No Timelapse Frames warning.

![Motion Controls](../images/screenshot-motion-panel.png)

### Tuning & Calibration

- **[Calibration & Tuning](guide/calibration.md)**: bed mesh, screws tilt adjust, input shaper, Z-offset, tool offsets, belt balance, pressure advance, rotation distance, skew and shrinkage, the test cube, max flow, the First-Layer Coach, and PID tuning.
- **[Z Offset](guide/z-offset.md)**: what it is, calibrating it for each probe type, baby steps, what Save does, firmware-managed printers, per-tool offsets, and the gotchas.

![Bed Mesh](../images/screenshot-bed-mesh-panel.png)

### Settings & Setup

- **[Settings](guide/settings.md)**: display, appearance and themes, touch, sound, printing, devices, safety, connection, language, updates, and more.
  - One page per section: [Display](guide/settings/display.md), [Appearance](guide/settings/appearance.md), [Touch & Input](guide/settings/touch-input.md), [Sound](guide/settings/sound.md), [LED](guide/settings/led-settings.md), [Printing](guide/settings/printing.md), [Devices](guide/settings/devices.md), [Safety & Alerts](guide/settings/safety.md), [Connection](guide/settings/connection.md), [Language & Time](guide/settings/language-time.md), [System](guide/settings/system.md), [Updates](guide/settings/updates.md), [Help & About](guide/settings/help-about.md).
- **[Sensors](guide/sensors.md)**: filament runout and motion sensors, door and button inputs, and read-only sensors.
- **[Security & Screen Lock](guide/security.md)**: PIN lock, auto-lock, and what a factory reset clears.
- **[Touch Calibration](guide/touch-calibration.md)**: fixing taps that land in the wrong spot.
- **[HelixPrint Plugin](guide/helixprint-plugin.md)**: the optional Moonraker add-on, what it adds, and what works without it.
- **[Add-On Chamber Heater Setup](guide/chamber-heater.md)**: getting a BIGTREETECH Panda Breath working with Klipper.
- **[Bluetooth Setup](guide/bluetooth-setup.md)**: enabling Bluetooth on a Pi or BTT Pi, or adding a USB dongle.
- **[Barcode Scanner](guide/barcode-scanner.md)**: reading Spoolman QR codes with a USB or Bluetooth scanner.
- **[Label Printing](guide/label-printing.md)**: printing spool labels on Brother QL, Phomemo, Polono, Niimbot, or MakeID printers.

### More

- **[Tips & Best Practices](guide/tips.md)**: shortcuts, quick troubleshooting, and which panel to use for what.
- **[Beta Releases and Beta Features](guide/beta-features.md)**: what a beta is, trying one, going back to stable, and the hidden beta features switch.
- **[Troubleshooting](TROUBLESHOOTING.md)**, **[FAQ](FAQ.md)**, **[Configuration](CONFIGURATION.md)**, and **[Upgrading](UPGRADING.md)**.
- **[Creality K1C Setup](guide/creality-k1c-setup.md)**: rooting, community firmware, and installing HelixScreen on a K1, K1C or K1 Max.

---

*HelixScreen — Making Klipper accessible through touch*
