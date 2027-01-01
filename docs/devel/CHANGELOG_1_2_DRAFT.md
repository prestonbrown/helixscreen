# CHANGELOG draft - 1.2

Working draft of the release notes for 1.2. Lives here rather than in
`CHANGELOG.md` so the release tooling owns that file uncontested; at release,
this becomes the `## [1.2.0]` entry more or less verbatim. The heading has to be
the exact string in `VERSION.txt` at that point, because
`make release-gate` refuses a version with no section and the release workflow
looks the section up by it for the update notes and the Discord post. The Play
Store text for 1.2.0 is separate: `android/whatsnew/<version>.txt`, written in
the release commit.

Each 1.2.0 prerelease tag from the trunk gets its own short `CHANGELOG.md` entry for
what that build changed. This file is the cumulative story of the release, not a
running log of the prereleases.

**Scope:** everything on `main` that is not on `release/1.1`. A fix ported to a 1.1.x
release belongs to that release and stays out of this file.

**Keeping it current:** the trunk moves. Seeded from the 1.1 draft's entries added since the
1.1 cut (`3a389b8cc2`, `v1.1.0-rc.3`). To see what has landed since:

```bash
git log --no-merges --oneline 3a389b8cc2..main --not origin/release/1.1
```

---

## [1.2.0] - UNRELEASED

HelixScreen 1.2 is a large release: a home screen you lay out yourself, deeper filament systems with a spool registry that works without Spoolman, rebuilt calibration with pressure advance per lane, updates that look after themselves, and a faster screen on the K2 and other small boards. Over 1.1, 1.2 brings:

- **A home screen you lay out yourself** - Glance, Balanced and Pro layouts, widgets placed more than once, full-page widgets, a Print Status tile with a live render, clock faces, and layouts for 1024x600, 1280x720 and 480x272 screens.
- **A Printers dashboard** - every printer you use on one screen, with a state on each tile.
- **Printer pictures that show what is happening** - drawn toolheads that look like yours, live spool colors, a glow where the heat is, and the lane tray on Print Status.
- **Filament systems, drawn and deeper** - drawn units, path sensors you can trust, a Tool Map editor, statistics, guided load and cold pull, and much more for AFC, Happy Hare, the K2 CFS, ACE, IFS, INDX and the Elegoo CANVAS.
- **A new spool editor and spools without Spoolman** - everything about a spool on one page, brands and products side by side, nothing written until you tap Save, and a spool registry on printers running LaneTag.
- **Pressure advance per lane** - a tuned K saved on the lane wins over the spool's, the material's and the printer's, and Gauge PA measures K on printers with a nozzle force sensor.
- **Calibration rebuilt** - routines on their own screen, pressure advance towers, the First-Layer Coach, rotation distance, max flow and wall speed tests, a test cube, a printed ring that measures and corrects skew, and results that wait for your decision. Pressure advance, input shaper and nozzle size apply without a restart where the firmware allows.
- **Filament dryers** - redesigned dryer screens, standalone dryers, the Flashforge VDS, and custom bed drying.
- **Updates that look after themselves** - overnight installs with automatic rollback, recovery from a power loss mid-install, and a fallback to GitHub.
- **Updates you can trust** - every release is signed three independent ways, including two signature schemes built to resist attacks from quantum computers, and the screen, the installer and the K-Touch refuse an update unless all three check out.
- **Web Setup** - change settings, arrange the home screen and manage files from a browser.
- **Network** - static IP addresses for Wi-Fi and Ethernet, and failed Wi-Fi joins that retry and say why.
- **Faster on small boards** - screens open faster, covered screens stop drawing, and images are decoded once.
- **New printers and firmware** - the Elegoo Centauri Carbon 2, the Sovol M1D, WonderMaker ZR Ultra and ZR Ultra S, QIDI Plus 5, Creator 5 Reforge and the community K2 image.
- **Android and iPhone** - Android TV, kiosk mode, printer power from Android, and the iPhone and iPad app through TestFlight.
- **New languages** - Turkish, Dutch, Korean, Swedish (#2480) and English (UK). Ukrainian can be chosen too, and reads in English until its translation arrives (#2475).
- **A new default look** - brighter blue, tinted buttons and clearer card edges, and four new themes: Petrol, Bamboo, Blueprint and Ember.
- **K-Touch** - Wi-Fi setup from your phone, a boot splash, and a recovery program that installs updates and brings the screen back when one fails.
- **Light and safety** - hold-to-fire E-Stop on the lock screen, an E-Stop button that can stay on screen all the time, Z jogs that never go below Z 0, a light that follows the screen's sleep or stays on after a failed print, and a Service Mode for working inside the printer.

**Upgrading a K-Touch from 1.1?** The first install of 1.2 has to be done over USB, because 1.2 lays out the panel's memory differently. Use the browser flasher, the easy installer or the `@flash_args` command in [Moving from 1.1 to 1.2](https://github.com/prestonbrown/helixscreen/blob/main/docs/user/guide/install-esp32.md#moving-from-11-to-12). The recovery program installs every update after that.

**Using the power-loss mesh include?** Builds before 1.2.0-beta.2 could place it after Klipper's SAVE_CONFIG block, where Klipper ignores every saved value. Open **Settings > Printing** and press **Add**: it moves the include, backs printer.cfg up first, and asks you to restart Klipper.

### Added

**Filament and spools**

- **Clear a slot and archive its spool** - Clear Lane offers to archive the slot's Spoolman spool when it ran out or has under 20 g left.
- **Add a slot's spool to Spoolman in one tap** - Spoolman then tracks its weight.
- **Spool tags with LaneTag** (#1861) - scan a tagged spool and pick its lane on the screen.
- **Remaining filament reads the same everywhere** - grams and a percent, such as "850 g · 85%".
- **Filament always has a material you chose** - an undescribed slot shows "Not set", not an assumed PLA.
- **Happy Hare FlowGuard** - a switch, the reason a clog trip fired, and the buffer's state in plain words.
- **ACE PRO units** - each unit shows its own slots, dryer and readings.
- **CFS slot edits reach Creality Print** (#2048), and the CFS step bar follows what the box is doing.
- **Spool tags ask before they move** - a pick that would replace a tag's pairing asks "Move this tag?" first, on AFC, CFS and Lane Status.
- **Bambu AMS, ACE and BMCU units on AFC** - drawn as the unit they are, with drying from the screen. Bambu AMS has not been tried on real hardware yet.
- **Find a spool faster** - the Filament panel searches, filters by material and picks in one tap, and lists show Spoolman's color names.
- **What's left on each spool** - the filament picture shows the grams or length left when there is room.
- **OrcaSlicer sync** - OrcaSlicer sees ACE and QIDI Box slots nobody edited, materials its library does not have, and the exact product when a Spoolman spool is named after it.

**Tool changers**

- **Print Status shows every toolhead's temperature** (#1818) - and which parked head is preheating.
- **Heads across the top of the Filament panel** - each with its target temperature or "Empty", and the same on Home's Tool Switcher.
- **Every head on Home** - a printer with five or more tools gets a wide Tool Switcher by default, with each head's number, temperature and material, beside the bed and chamber temperatures.
- **Snapmaker U1: set each toolhead's nozzle** - size and flow type per head, without the printer's own screen.
- **Snapmaker U1 motor vibration compensation** - firmware 2.2.0's calibration, with a before and after check.
- **Snapmaker U1 detection settings and SpoolLink** - bed and print detection levels (#2432), and SpoolLink tags read and written both ways with "Remember this tag?" (#2246).

**Printing**

- **Nozzle size checks** - a print sliced for another nozzle asks first, including one started from a slicer or web page, and an opted-in upload hold also covers nozzle size.
- **Motor sync step at print start** (#1880) - AWD printers running `SYNC_MOTORS` see a Syncing Motors step.
- **Bed plate setting** (#2383) - warns when a file was sliced for another plate, and can print at your plate's bed temperature with the HelixPrint plugin.
- **Max flow test** - prints eight numbered patches, each faster than the last, over a range you can set; tap the best one to save how much your hotend can melt of that filament.
- **Wall speed test** - prints one part with six labeled bands, each with its outer wall at another speed; tap the ones without fine vertical lines, and your printer remembers which speeds are clean and which to avoid.
- **Skew and shrinkage** - print a ring, measure it with a caliper, and the screen shows how far the printer is out of square and how much the material shrinks. It can save the skew to Klipper.
- **Test cube** - a 25 mm cube with your printer's own start macro and temperatures.
- **Z offset by material** - the page can add its line to your start macro, after showing you the change.

**Screens**

- **Why is this locked?** - tap a grayed-out button and it tells you.
- **Always show E-Stop**, and an **Emergency Stop tile** (#2456) for the Home screen.
- **Fullscreen camera** - tap the picture beside a print, pinch to zoom, and switch cameras from there.
- **Original sounds** - Midnight Toolpath, Glass, Deep Sea and Precision, with a Preview Sounds page.
- **Debug bundle from the console** - type `HELIX_DEBUG_BUNDLE` in Mainsail or Fluidd to send a report when the screen is frozen.

**Printers**

- **Sovol M1D Essential and Advanced** - recognized with their fixed head and six swappable nozzles. Screen, touch and tool changes work on a real one; the rest has only been tested in simulation.
- **More toolhead pictures** (#1873) - EVA 2.4, the Qidi X-3 series head and the Dragon Burner.
- **Elegoo Centauri Carbon preset**, a K1 purge-chute X jog, and Z offset calibration on eddy probes.
- **Forge-X: update from Mainsail and Fluidd** (#2147) - on the Stable channel, keeping your settings.

### Changed

- **New default colors.** Any other theme you picked stays.
- **Pages instead of crowded dialogs** (#2448) - forms, pickers and tile settings slide in as full pages.
- **Print Tuning** - Z, speed and flow each have minus, plus and a step size, and Reset goes back to the print's own values.
- **Shorter Settings pages** - no more headers over a single row.
- **Three old songs are gone** - we had no license to ship them. A sound theme that used one plays its replacement.
- **Updates carry post-quantum signatures** (#2434) - an update installs only when its Ed25519, ML-DSA-87 and SLH-DSA signatures all verify.
- **Belt Balance** - the belt check has a new name.
- **My Spools** - the spool list has a new name, one-line rows showing where each spool is loaded, and a Scan button.
- **Config edits restart Klipper with RESTART** instead of FIRMWARE_RESTART, so the printer's boards are not reset, and a running print refuses a restart.
- **Install guide** - a short chooser with its own page per platform, plus pages on beta releases and going back to stable.
- **Lower memory use**, and the K1 and other MIPS printers page in less of the program from flash.
- **Smoother scrolling and faster touch** on Raspberry Pi class boards and the Snapmaker U1.

### Fixed

- **Cancel and long operations during print start** - a print start longer than ten minutes no longer reads as failed, a cancel waits for the start macro, and long loads and unloads no longer time out early.
- **A spool is never lost when a move is refused.**
- **Lane edits and colors** - edits keep their colors until the printer confirms them, and Blue and Teal are named right.
- **Tool numbers follow the printer** (#2297) - remapped or out-of-order tools no longer show "Tool is not assigned".
- **AFC** - lanes keep their own spool when tools move, and a carriage machine no longer picks a wrong current lane (#2359).
- **Happy Hare** - weights, dryer time, path position, endless spool groups and the tool map read correctly.
- **QIDI** - the chamber light turns off when the screen sleeps (#2344), the Q2 and Plus 4 are told apart (#2351), and a power-loss resume shows its thumbnail (#2342).
- **Settings after an update** (#2350) - an install no longer adopts another install's settings folder.
- **Klipper starts after a reboot on the WonderMaker ZR Ultra S** (#2336).
- **Remote screen on 24-bit displays** (#2334), and the wake tap no longer clicks what is under it.
- **Android** - Display Sleep works on tablets that stay awake, and a lost graphics context recovers (#2370).
- **Probe after switching from a K2** to a printer HelixScreen cannot name.
- **Eddy NG probes** (#2297) show as Eddy NG, and the screen names the console command that calibrates them instead of sending one that does not fit.
- **Debug bundles** no longer stall on hosts with a huge system log.

Every change, with the details, is in the 1.2.0-beta entries of the [changelog](https://github.com/prestonbrown/helixscreen/blob/main/CHANGELOG.md).
