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

### Added

**Tool changers and multi-toolhead printers**

- **Print Status shows every toolhead's temperature** (#1818) - the nozzle chip on the
  printer picture keeps the active tool, and one more chip lists the others
  (`2 150° · 3 off · 4 off`). A parked head heating up leads that chip with its reading,
  target and a progress bar, so you can see the next tool pre-heating; where the chip has
  no room for every head it shows the heating one and a count of the rest. Tap it for the
  temperature graph. Lanes that share one nozzle count as one head.

**Filament systems**

- **A new spool editor, one step per page** - tap a slot and choose Edit Spool. A slot with
  a spool opens on a summary: the spool drawn in its color and filled to what is left, and
  its weight as "850 g of 1 kg · 85%" with - and + buttons, a drag bar and a keypad. An empty
  slot shows what it last held, with Same Filament, New Spool to put in a full spool of it in
  one tap. New Spool lists your spools; Use puts one in the slot, and a spool that sits in
  another slot moves over, unless that slot is feeding the print. Tapping the spool opens the
  Filament page: a brand and its product, or under Generic one list of exact materials such as
  ASA-CF, with the full filament catalog one tap away, colors, and an NFC button that puts back
  what the spool's tag says. Lane Settings sets the tool a slot feeds and its runout backup,
  and takes effect as you pick. A linked spool's price, location, lot and notes have a page of
  their own. Colors can be multi-color on systems that store them. A weight HelixScreen does
  not know reads as a full spool of the slot's size, 1 kg when the size is unknown too.
- **Clear a slot and archive its spool** - Clear Lane asks first, and where the slot holds a
  Spoolman spool it offers to archive that spool in Spoolman, ticked for you when the spool
  ran out or has under 20 g left. The spool is archived only once the slot is cleared.
- **Add a slot's spool to Spoolman in one tap** - a slot whose spool Spoolman does not track
  shows Add to Spoolman on its summary, which adds the spool as the slot describes it and
  links the slot, so Spoolman tracks its weight from then on.
- **Remaining filament reads the same everywhere** - the Active Spool widget, the external
  spool line and the spool editor with its spool list show what is left as grams and a percent
  ("850 g · 85%"), and the loaded card shows the percent alone where space is tight.

**Printing**

- **Motor sync step at print start** - AWD printers running motors-sync's `SYNC_MOTORS` in
  their start sequence now see a Syncing Motors step while the belt motors are synchronized,
  instead of the previous step's label sitting there. A `SYNC_MOTORS RESTORE_SYNC=1`, which
  only reapplies the last sync, shows no step (prestonbrown/helixscreen#1880).

- **Nozzle size warning for prints started elsewhere** - when a print started from a slicer or
  web page was sliced for another nozzle size than the printer's, the screen asks whether to
  carry on or cancel it.

**Printers**

- **Snapmaker U1: set each toolhead's nozzle** - Toolhead settings has a Nozzle size and a
  Flow type row per toolhead, so a nozzle swap is recorded on the printer without the
  printer's own screen. The rows lock while a print runs, and a refusal is shown.

**Display, sound and touch**

- **Lane tray on Print Status** - with a filament system or several toolheads, Print Status
  shows the lane tray, which follows the active lane and its colors through the print and
  opens the filament system screen on a tap. On ultrawide screens it takes the readouts
  card's column; in portrait it sits under the buttons, as tall as the preview card can
  spare, and none on a screen too short for it.

**Setup and settings**

- **Static IP address for Wi-Fi and Ethernet** (#1900) - Settings > Connection > Network
  Settings has an IPv4 row under each connection: set the IP address, subnet mask, gateway and
  DNS server, or go back to DHCP with one tap. After a change the screen asks whether to keep
  it, and puts the previous settings back on its own after 60 seconds, so an address that
  leaves the printer unreachable undoes itself. The row appears where NetworkManager manages the
  printer's network.

### Changed

**Printing**

- **The upload-and-print hold also covers nozzle size** - with the file-fits-printer hold
  turned on in Settings > Safety & Alerts (off by default), a slicer's upload-and-print is now
  also held when the file was sliced for another nozzle size. The file stays uploaded.

**Settings**

- **Pressure advance, input shaper and nozzle size change without a restart** - where the
  firmware allows it, a new value takes effect at once and is saved. Elsewhere Klipper restarts
  normally instead of through a firmware restart, and the screen asks first.

**Printer-specific**

- **Forge-X: update from Mainsail and Fluidd** (#2147) - a Forge-X install on the AD5M
  appears in Mainsail and Fluidd's update manager on the Stable channel, and an update from
  there keeps your settings. On every printer, Mainsail and Fluidd list HelixScreen only on
  Stable, except where a firmware mod owns the stanza: on Beta or Dev it updates from the screen.

### Fixed

- **The CFS drawing no longer shrinks under a long Endless Spool message** - lanes are wide
  enough to tap, and the message no longer says no lanes match when only the loaded lane has
  no backup.
- **Probe handling after switching from a K2 to a printer HelixScreen cannot name** - the
  second printer kept the K2's probe, so Calibration offered it the K2's nozzle-touch probe
  steps and the Printer Manager named the K2's sensor. It is treated as a standard probe again.
- **Sliced for a Different Setup named a toolhead the print never uses** - the nozzle check
  now looks only at the toolheads the file prints with.
- **The fit check knows which nozzle each Snapmaker U1 head really has** - it uses the size
  and flow type the printer reports, and warns when a file was sliced for High Flow on a
  standard nozzle or the reverse.
- **A print start longer than ten minutes no longer reads as failed** - on printers that run
  their whole start sequence before answering the start, a long heat soak or chamber wait
  outlasted the screen's wait for that answer. The screen said "Print did not start" and
  dropped the heater targets while the printer carried on and printed, with Stop unavailable.
  The print now stays preparing until the printer reports it, and Stop can cancel it.

### Internal

- The pluck-based belt tuner libraries (#1303, #1231: pluck detection, harmonic pitch
  estimation, the five-pluck median) stay in the tree with no UI. They have never measured a
  real belt and their thresholds come from one Voron's captures; `BELT_TUNER.md` § Validation
  status lists the hardware runs needed before any screen uses them.
