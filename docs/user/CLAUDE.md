# docs/user/CLAUDE.md — User Documentation

These docs are **end-user facing**. They must be written for people who are NOT developers — clear language, no implementation details, no source code references.

## Style Rules

- Write for someone who just bought a Raspberry Pi and a touchscreen
- Use step-by-step instructions with exact commands
- Screenshots are better than descriptions
- Never reference source files, class names, or internal architecture
- Config examples should be copy-pasteable
- When mentioning settings, show the exact path in the UI (e.g., "Settings > Touch & Input > Scroll Guard")

## User Docs Index

| Doc | Contents |
|-----|----------|
| `USER_GUIDE.md` | Landing page with links to all guide sub-pages |
| `guide/getting-started.md` | Navigation, touch gestures, setup wizard, keyboard |
| `guide/supported-printers.md` | Per-printer feature detail for deeply-integrated models (AD5X IFS, K1/K2 CFS, QIDI Box, Snapmaker U1 with multiACE, Bondtech INDX, ACE), generic auto-detection baseline |
| `guide/install-k1.md` | End-to-end K1/K1C/K1 Max setup: root access, Simple AF / Guilouz firmware, HelixScreen install, updating, firmware upgrade path (`guide/creality-k1c-setup.md` is a redirect stub to it) |
| `guide/install-ad5m.md` | End-to-end Adventurer 5M / 5M Pro setup: Forge-X / ZMOD / Klipper Mod install, service control, updating, uninstall |
| `guide/install-ad5x.md` | Adventurer 5X setup: ZMOD prerequisite, chroot install, updating, uninstall |
| `guide/install-cc1.md` | Centauri Carbon setup: COSMOS firmware flash, HelixScreen install, the easy installer, gui-switcher, updating, uninstall |
| `guide/install-cc2.md` | Centauri Carbon 2 (confirmed by one user): COSMOS CC2 caution, the Centauri Carbon install steps, what was checked |
| `guide/install-k2.md` | End-to-end K2 / K2 Plus / K2 Pro setup: stock-firmware install, service control, updating, uninstall |
| `guide/install-sonicpad.md` | Sonic Pad setup: SonicPad-Debian requirement, install, updating, uninstall |
| `guide/install-u1.md` | Snapmaker U1 setup: SSH paths, install, firmware upgrades, blank-screen recovery, uninstall |
| `guide/install-zr-ultra-s.md` | WonderMaker ZR Ultra-S setup: what the stock screen does in the background, macro fixes, install, Klipper at boot, firmware updates, uninstall |
| `guide/install-linux-desktop.md` | x86_64 Linux desktop package: the app in a window, per-user install with `--desktop`, connecting to a remote printer, window size, updating, uninstall, running from the tarball |
| `guide/install-generic.md` | Raspberry Pi and other Klipper hosts: getting started, what you need, the command-line install, the easy installer (sign-in, sudo, updating), service control, display configuration (HDMI, DSI, SPI, rotation, DRM/fbdev, Pi 5), updating, uninstalling |
| `guide/install-android.md` | Android phone, tablet and TV app: Google Play vs APK, which APK, first run, Nearby devices permission, updating, kiosk mode |
| `guide/install-ios.md` | iPhone and iPad app through TestFlight: what you need, installing, the Local Network prompt, updates |
| `guide/installer-reference.md` | Every install.sh option, R2_CHANNEL and INSTALL_DIR, the installer log, installing a downloaded package, Moonraker's update manager entry, uninstalling by hand, preinstalling into SD card images |
| `guide/install-esp32.md` | BigTreeTech K-Touch (ESP32-S3) beta firmware: browser flasher, esptool install, first-boot hotspot setup, updating, recovery, other ESP32-S3 panels |
| `guide/home-panel.md` | Home dashboard, printer manager, custom images |
| `guide/home-widgets.md` | Widget catalog: every Home Panel widget by group, sizes and hardware needs |
| `guide/home-widgets-print.md` | Print widgets: Job Queue, Speed / Flow, Z-Offset, Exclude Objects, Camera |
| `guide/home-widgets-filament.md` | Filament widgets: Multi-Filament System Status strip, Clog Detection, Filament Buffer, Filament Dryer |
| `guide/home-widgets-controls.md` | Control and system widgets: Toolhead, Bed Mesh, Tool Switcher, GCode Console, power, LEDs |
| `guide/home-edit-mode.md` | Edit Mode: adding, moving and resizing widgets, pages |
| `guide/printer-manager.md` | Printer Manager: name, model, custom printer image, capability chips |
| `guide/z-offset.md` | Z offset: what it is, calibration per probe type, baby steps and the tune hint, what Save does, firmware-managed printers, per-tool offsets, the save setting, gotchas |
| `guide/printing.md` | File selection, printing, the file-fits-printer check, the door-open warning, the timelapse frames warning, pausing at a layer, tune overlay, Z-offset, recovering after a power loss (firmware recovery and the plugin's guided resume) |
| `guide/z-offset-by-material.md` | Z offset and bed mesh per material: why, setup for the K2 `_START_PRINT_VARS`, a hand-made copy and HelixScreen's macro (PRINT_START line, `[save_variables]`, slicer `MATERIAL=`), saving during a print, stored meshes, DEFAULT, gotchas and limitations |
| `guide/print-monitoring.md` | Pre-print filament checks (empty-slot block, unassigned-tool Color Mismatch, bypass exemption), camera-based failure detection (Snapmaker U1 dialog, Creality K2 AI toggle) |
| `guide/temperature.md` | Nozzle/bed temperature panels, presets, reassigning preset filament types, graphs, drying filament on the bed, chamber heater diagnostics card |
| `guide/chamber-heater.md` | Add-on chamber heater setup (BIGTREETECH Panda Breath): network step, stock vs DragonBreath firmware, the Klipper module and config each needs, the Snapmaker U1 menu shortcut, troubleshooting |
| `guide/motion.md` | Jog/Move/Bed tabs, jog pad, bed map, tap-to-move coordinates, bed position grid, lifting over a print left on the bed (Cleared), park, motors off, homing, E-stop |
| `guide/filament.md` | Extrusion, the QIDI M604 load wizard, AMS, the Elegoo CANVAS on COSMOS, CFS (and a K2 with none), Spoolman, filament drying and humidity by box |
| `guide/filament-ams-panel.md` | The multi-filament panel: slots, path, sidebar (Mounted line), slot editor, load/unload, tool picker |
| `guide/filament-mapping.md` | Slot-to-tool mapping per print and as a standing table |
| `guide/orca-filament-sync.md` | Filament sync with OrcaSlicer: which systems sync, the Printer Agent setting per printer, how to sync, the sync dialog's traps, what does not sync, the lane data fields |
| `guide/filament-tool-changers.md` | Tool Changers: MedusaHC, Snapmaker U1 (runout and resume, continuing on another toolhead, a failed load, ACE units through multiACE), Creator 5, Bondtech INDX (Suite and Macros), pick up/park and the target tool |
| `guide/filament-cfs.md` | Creality CFS (K1/K2), RFID tags, a K2 with no CFS |
| `guide/filament-drying.md` | Filament drying by box, the dryer page, presets, humidity |
| `guide/filament-tracking.md` | Filament tracking with/without Spoolman, usage estimation, connecting Spoolman, spool inventory |
| `guide/bluetooth-setup.md` | Enabling Bluetooth on Raspberry Pi and BTT Pi, UART conflicts, USB dongle setup |
| `guide/barcode-scanner.md` | USB + Bluetooth barcode scanner setup, keymaps, BT-HID bonded-only workaround |
| `guide/label-printing.md` | Label printer setup, supported printers (Brother/Phomemo/Niimbot/MakeID), Bluetooth pairing, labels printed for new Spoolman spools, troubleshooting |
| `guide/calibration.md` | The Calibration screen and its tiles, guided calibration (picking steps, before you start, running, the Z offset step, stopping, saving or discarding results, what restarts on Klipper vs Kalico), bed mesh, screws tilt, input shaper, probe/Z/tool offsets, vertical artifact compensation and check, extruder rotation distance, belt balance, pressure advance, the First-Layer Coach (the `[respond]` line it needs), PID/MPC |
| `guide/touch-calibration.md` | Touch screen calibration, forcing recalibration, config reference |
| `guide/settings.md` | Settings hub: the three groups (Screen, Printer, HelixScreen) and their pages |
| `guide/settings/display.md` | Screen rotation, UI scale, brightness, screen dim, display sleep, screensaver, sleep while printing |
| `guide/settings/appearance.md` | Dark mode, themes and the theme editor, Glass Effects, animations, widget labels, printer visuals (toolhead style, G-code preview, bed mesh render) |
| `guide/settings/touch-input.md` | Touch calibration, debug viz, scroll engage distance, long press, home screen editing, scroll guard, scroll buttons, Android keyboard and navigation bar |
| `guide/settings/sound.md` | Sounds, volume, UI sounds, sound themes, output device, custom themes, supported hardware, troubleshooting |
| `guide/settings/printing.md` | Machine limits, motion, toolhead nozzle size and flow type, retraction, enclosure, bed plate, multi-filament systems, Spoolman (with switching spools at each tool change), material temperatures, print cost, Z offset by material, cold load/unload, post-filament cooldown, tool-change confirmation, timelapse, macro buttons |
| `guide/settings/devices.md` | Hardware health, camera, print photos, fans, sensors, LEDs, power devices |
| `guide/settings/led-settings.md` | LED strip selection, auto-state, macro devices, setup guides |
| `guide/settings/safety.md` | Safety & Alerts: E-Stop confirmation, cancel escalation, macro confirmation, spaghetti detection, holding slicer prints that do not fit, print completion alert, on-screen alerts |
| `guide/settings/connection.md` | Network settings, printers, Moonraker host, screen sharing rows (details in guide/screen-sharing.md) |
| `guide/settings/language-time.md` | Language, timezone, time format |
| `guide/settings/system.md` | Security, storage (usage by kind, cleanup, automatic cleanup), firmware update, performance, telemetry, log level, restart, factory reset |
| `guide/settings/updates.md` | Update channel (and its sync with moonraker.conf), the red dot on the Settings icon, check and install (cancel, the GitHub fallback), firmware-managed and can't-update notices |
| `guide/settings/help-about.md` | Welcome tour, debug bundles, Discord, docs, About (version, system info, print hours, beta features) |
| `guide/fans.md` | Discovered fans grouped by controllable vs. automatic, live speed dials, RPM readouts, chamber air modes, per-fan renaming |
| `guide/sensors.md` | Filament and motion sensors with per-sensor role assignment, door/button inputs and the door-open warning, read-only sensor types, chamber heater/sensor mapping |
| `guide/security.md` | PIN screen lock, auto-lock tied to display sleep, lock-screen keypad, what a factory reset clears |
| `guide/install-docker.md` | Running the x86_64 desktop package in a Docker container on a home server: the published image (`ghcr.io/prestonbrown/helixscreen-homeserver`), building it yourself (`docker/Dockerfile.homeserver`), PRINTER_URL, pairing, updating |
| `guide/screen-sharing.md` | Screen sharing and remote control: enabling, pairing, opening it from a browser or Mainsail/Fluidd |
| `guide/web-setup.md` | Web Setup hub: what it is, opening it, pairing, the screen lock PIN, the three tabs, what stays on the printer, troubleshooting |
| `guide/web-setup/layout.md` | Layout tab: the home layout editor, applying (mid-print, waiting, refused while the screen editor is open), revert, export/import |
| `guide/web-setup/settings-tab.md` | Settings tab: what it shows, the cards (materials, Z offset by material, fans and sensors, LEDs, label printer, theme), Apply/Discard/Revert and its messages, during a print, what isn't offered |
| `guide/web-setup/leds-and-labels.md` | LED Settings card (with the printer-screen confirmation for browser-written G-code, the macro editor lock) and Label Printer card (what stays on the printer, invalid addresses, the **Print label** box when adding a spool) |
| `guide/web-setup/files.md` | Files tab: HelixScreen log, plugins (enable with consent, output, settings), sound themes (upload, download, delete), debug bundle, troubleshooting |
| `guide/web-setup/history.md` | Calibration results and hardware health, read only |
| `guide/camera.md` | Webcam viewing via the home widget and fullscreen viewer, rotation/flip, stream status, performance throttling |
| `guide/print-history.md` | History dashboard with time-range statistics and trend charts, searchable job list, per-job details (spools used, camera photos), reprinting |
| `guide/advanced.md` | Console, Host Terminal, macros, power, history, timelapse |
| `guide/timelapse.md` | Timelapse recording modes (Layer vs Hyperlapse), the TIMELAPSE_TAKE_FRAME slicer line per slicer, parking, the No Timelapse Frames warning and its choices, on/off controls, Snapmaker U1 setup, gotchas |
| `guide/helixprint-plugin.md` | The HelixPrint plugin: installing it, what each feature does with and without it, what its "Requires…" labels mean |
| `guide/beta-features.md` | What a beta release is, trying the beta per platform, going back to stable, update channels, the hidden beta features switch, ESP32 firmware status |
| `guide/tips.md` | Workflow tips, troubleshooting, panel reference |
| `INSTALL.md` | The install chooser: where HelixScreen will run, quick start (easy installer, one-line command), the per-printer table, remote screen setup, uninstalling |
| `CONFIGURATION.md` | All settings explained with examples |
| `configuration/*.md` | One page per config area (display, input, appearance, home panel, printer, filament, LEDs, sound, safety and alerts, label printer, network, system, environment variables, the settings file); `CONFIGURATION.md` is their index |
| `TROUBLESHOOTING.md` | Common problems and solutions |
| `troubleshooting/*.md` | Symptom-first pages: connection, display and touch, printing, filament systems, updates and install, performance, settings and config, diagnostics; `TROUBLESHOOTING.md` is their index |
| `FAQ.md` | Quick answers to common questions |
| `UPGRADING.md` | Version upgrade instructions, including what to expect coming from 1.0 and from 1.1 |
| `TESTING_INSTALLATION.md` | Post-install verification steps |
| `TELEMETRY.md` | What telemetry collects, privacy controls, opt-in/out |
| `PRIVACY_POLICY.md` | Privacy policy for telemetry data |

## When Updating User Docs

- New features: Add to the appropriate `guide/*.md` sub-page
- New settings: Add to appropriate `guide/settings/*.md` sub-page and the matching `configuration/*.md` page
- New platforms: give them their own `guide/install-*.md` and a row in `INSTALL.md` (the chooser); installer options and other details every install shares go in `guide/installer-reference.md`
- Known issues: Add to the matching `troubleshooting/*.md` page
- After every release: Review all user docs for accuracy
