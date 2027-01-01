# Printing

Everything about selecting, starting, monitoring, and tuning your prints.

---

## Selecting a File

![Print Select Panel](../../images/user/print-select.png)

1. On the Home panel, tap **Print Files** on the print card. (**Reprint Last** on the same card opens your most recent file again.)
2. Browse the G-code files stored on the printer.

**File source tabs:**

When a USB stick is plugged into the printer, **Printer** and **USB** tabs appear at the top left of the panel. **Printer** lists the files on the printer's own storage and **USB** lists the files on the stick. The tabs stay hidden when the stick's files already show up in the printer's own file list, which some printers arrange themselves.

Printing (or queueing) a file from the **USB** tab first copies it to the printer's storage, into a folder named `usb_prints`, with a progress bar while it copies. The copy stays there afterwards, so the file is also listed under **Printer** and can be reprinted without the stick. If `usb_prints` already holds the same file, it is printed from there without copying again. If it holds a different file with the same name, nothing is overwritten: the new copy is saved as `name (2).gcode`, then `name (3).gcode`, and so on. HelixScreen never deletes these copies, so clear out `usb_prints` from the file list when it fills up. A file that would leave the printer with less than 100 MB free is not copied, and a message says the printer is out of space.

**USB sticks on boards that do not mount them.** Some printer boards have nothing that mounts a USB stick when you plug it in. There, HelixScreen mounts the stick itself, read-only, at `/mnt/usb/<device>` (for example `/mnt/usb/sda1`), and a stick plugged in while HelixScreen is running shows up after a few seconds. HelixScreen never touches a stick the system has already mounted, and it only does this when it runs as root. It unmounts its own mounts when a stick is removed and when HelixScreen shuts down. FAT, exFAT and NTFS sticks are supported. On a board whose kernel only mounts FAT sticks with short names, a file like `3DBenchy.gcode` appears as `3DBENC~1.GCO` and still prints. To turn this off, set `HELIX_USB_AUTOMOUNT=0` in `helixscreen.env`.

**View options:**

- **Card View** (default): Thumbnails with file info: estimated time, filament usage, slicer.
- **List View**: A compact table for browsing many files. Switch with the view button in the panel's header.

![List View](../../images/user/print-select-list.png)

List view shows the filename, print status, file size, modification date and estimated print time. Tap a column header to sort by it.

Once HelixScreen has timed at least one print start, the estimated time in both views adds how long the printer usually takes to get ready (heating, homing, leveling) to the slicer's print time.

**Sort columns** (tap a column header to sort):

- Filename (A-Z or Z-A)
- Size (largest or smallest)
- Modified (newest or oldest first)
- Time (longest or shortest)

---

## Sending Prints from OrcaSlicer

Files you slice in OrcaSlicer can be sent straight to your printer over the network and show up in the file browser above, with no USB stick or web upload needed. **OrcaSlicer 2.4.0 or newer** added a native Klipper/Moonraker connection that makes this work out of the box; HelixScreen needs nothing configured on its side.

In OrcaSlicer:

1. Open **Printer Settings** (the gear next to your printer profile), then **Connection** (or the printer/network icon in the device area).
2. Set the host type to **Moonraker (Klipper)**. This sends prints only; to sync spools too, also set [Printer Agent](orca-filament-sync.md#set-printer-agent-to-moonraker).
3. Enter your printer's address, the same IP or hostname your printer's web interface (Mainsail or Fluidd) uses, for example `http://192.168.1.50` or `http://myprinter.local`.
4. **API key** (only if your Moonraker requires one): paste the key from your Moonraker config. Most home setups can leave this blank on OrcaSlicer 2.5. On 2.4, a blank key breaks filament sync even though uploads work; see [Troubleshooting](../TROUBLESHOOTING.md#orcaslicer-doesnt-pick-up-your-slot-colors-or-materials).
5. Click **Test**. OrcaSlicer confirms it can reach the printer.

Once connected, OrcaSlicer's **Print** button uploads the sliced file and, if you choose, starts it. The file appears in HelixScreen's file browser like any other, and you can also start it from the touchscreen.

> **A print that doesn't fit:** with the [HelixPrint plugin](helixprint-plugin.md) installed you can have the printer refuse to start an uploaded file that would move past its travel or heat past its limits. See [Hold slicer prints that do not fit](settings/safety.md#hold-slicer-prints-that-do-not-fit).

> **Older OrcaSlicer (2.3.x):** the native Moonraker option is not available. Upgrade to 2.4.0 or newer, use the older **Octo (Klipper)** host type, or export the G-code and copy it through Mainsail or Fluidd.

> **Filament presets come along for the ride:** if your AMS slots are configured in HelixScreen, OrcaSlicer can set up matching filament presets when you press its sync button. See [Filament Sync with OrcaSlicer](orca-filament-sync.md).

---

## File Preview

![File Preview](../../images/user/print-detail.png)

Tap a file to see the preview panel:

- **3D G-code preview**: Rotatable with touch, showing the toolpath. On slower boards, the preview shows a simplified model while you drag and sharpens a moment after you let go.
- **Sliced colors button**: The round palette button in the preview's top-left corner switches the 3D preview between the colors of the filament actually loaded and the colors the file was sliced with. It lights up while the sliced colors are showing, and appears once the 3D preview has drawn.
- **2D layer preview**: Outer walls darken where the surface folds, so overhang ledges, rims and steps read as edges while straight and evenly sloped walls keep their color. Sequential prints, objects at different layer heights and spiral vases are left unshaded.
- **Metadata**: Estimated time, filament weight, layer count, material, and layer height. The material names the filament of each tool the print actually uses, such as "ABS-GF" or "PLA, PETG". Tools the file defines but never prints with are left out.
- **FILAMENTS card**: One chip per tool the print uses, showing the file's filament over the slot that will feed it, with a colored outline when they don't match. Tap a chip to change its slot. See [Filament Mapping](filament.md#filament-mapping).
- **Print options**: The tiles described under [Pre-Print Options](#pre-print-options), including the timelapse tile when timelapse recording is available.

### Sliced 3MF files

A sliced 3MF (a `.gcode.3mf` file, as Bambu Studio, OrcaSlicer and FlashForge's slicer upload it) can hold several plates. The preview shows one plate at a time, with a plate label at the bottom of the preview:

- With one plate, the label shows that plate.
- With several, arrows appear either side of the label. Tap them to step through the plates. The preview, time and filament follow the plate shown, and **Print** prints that plate.

The label uses the name you gave the plate in the slicer, such as **Hull (1 of 2)**. A plate without a name shows its plate number instead, such as **Plate 2 (2 of 2)**. Very long names are shortened.

### With the HelixPrint plugin

When the [HelixPrint plugin](helixprint-plugin.md) is installed on your printer (the **Install** row on the **Advanced** screen; on a screen that is not attached to the printer it shows a command to run on the printer instead), it reads every G-code file once, in the background, right after you upload it. The file prints exactly as it would without the plugin. What you get:

- **A thumbnail for every file.** A file your slicer saved without a picture gets one: a top-down view of the print, colored by filament. It shows in the file list here and in Mainsail and Fluidd too.
- **Faster previews of large files.** The 2D layer preview of a big file appears as soon as the file has downloaded, instead of after HelixScreen has read through it.
- **Filament per tool, sooner.** The filament amounts and colors for each tool come straight from the plugin, so the filament checks before a print have them without HelixScreen reading the file.

A file uploaded a moment ago may not be read yet; HelixScreen then works it out itself, as it does without the plugin. Reading a file never slows a print down: on a printer with a single-core processor it waits until no print is running.

---

## Pre-Print Options

Before starting, you can switch the steps below on or off for this print. Each option is a tile under **PRINT OPTIONS**: tap it to switch it on or off. A tile that is on is filled with the accent color and shows a check in place of its icon.

Which tiles you see depends on your printer. HelixScreen shows a tile only when it knows how to switch that step for your printer, so a printer may show all of them, a few, or none (the card is hidden when there is nothing to choose).

| Tile | What it does |
|------|--------------|
| **Auto Bed Mesh** | Runs bed mesh calibration before the print. It reads **Adaptive Bed Mesh** when your printer's start macro can mesh only the area the print uses |
| **Quad gantry level** | Runs quad gantry leveling |
| **Z tilt** | Runs Z-tilt adjustment |
| **Cleaning nozzle** | Runs your nozzle cleaning macro |
| **Purge** | Draws the purge line that primes the nozzle |
| **Heat soak** | Runs your printer's heat soak macro (`HEAT_SOAK`, `CHAMBER_SOAK` or `SOAK`) before the print starts, so the enclosure can warm up. It is off by default, because a soak adds minutes to a print. The tile is hidden when your start macro already soaks by itself, when the sliced file soaks, and when `heat_soak` is turned off with a [capability override](../configuration/printer.md#capability-overrides). It runs the macro with its own default values |
| **Timelapse** or **Record Timelapse** | Records a timelapse of this print. Shown when timelapse recording is available. In Layer mode, a file with no frame calls gets a warning when you press Print ([Timelapse](timelapse.md#the-no-timelapse-frames-warning)) |
| **AI detection** | Switches the printer's camera-based failure detection on or off for this print. Shown on printers that have it |
| **Pressure Advance Calibration** | Snapmaker U1 only: measures each toolhead's pressure advance before the print (see [Snapmaker U1: flow calibration](#snapmaker-u1-flow-calibration)) |

The gantry, tilt, nozzle cleaning, purge and heat soak tiles use the same names as the steps in the checklist the print screen shows while the printer gets ready. The checklist calls the mesh step **Bed mesh**.

**How a tile takes effect.** When your slicer's file or your printer's start macro runs a step you switched off, HelixScreen skips it for this print. It does this in whichever way your printer allows: by turning the step off in the file's own start command (for example `SKIP_BED_MESH=1`), by commenting out the step's line in the file, or by telling the printer's firmware.

> **Note:** If a step lives inside your own `PRINT_START` macro and the macro has no parameter for skipping it, HelixScreen cannot switch it off. To get tiles for **Auto Bed Mesh**, **Quad gantry level** and **Z tilt** anyway, open the **Advanced** panel and tap **Install Helper Macros** (the row reads **Update Helper Macros** when an update is waiting). Then restart Klipper when prompted. With the macros installed, those tiles appear whenever skipping the step is safe: a bed mesh is loaded, or the gantry or bed has been leveled since the motors were last turned off. A skip lasts for one print.

HelixScreen prints a changed copy of the file and leaves your original untouched. The copy keeps every other line of the file, including its last command. With the [HelixPrint plugin](helixprint-plugin.md) installed, the copy is made on the printer itself, so a large file starts without first being copied to the screen and back. Without the plugin, the screen downloads the file, changes it and uploads the copy, which takes longer for big files and needs free space on the screen. Either way, a copy that would leave the printer with less than 100 MB free is not made: the print does not start and a message asks you to free some space (see [Storage](settings/system.md#storage)).

**Creality K2, K2 Plus and K2 Pro (stock firmware): Auto Bed Mesh.** Creality's start sequence has no setting HelixScreen can switch, so with **Auto Bed Mesh** on, HelixScreen sends the printer's own mesh-before-print command (`BED_MESH_CALIBRATE_START_PRINT`) just before the print starts. Auto Bed Mesh is on by default on these printers. With it off, HelixScreen sends nothing and the printer does whatever its own start sequence does. If the file's own start G-code already calls `BED_MESH_CALIBRATE_START_PRINT` itself, HelixScreen does not send it, so the bed is meshed once, not twice. Only that exact command counts: other bed mesh lines (such as `BED_MESH_PROFILE LOAD` or `BED_MESH_CLEAR`) and `START_PRINT` settings that ask for a mesh do not, and HelixScreen still sends its mesh command then. HelixScreen checks only the start of the file (the first 500 lines or 50 KB, thumbnails included, and nothing past the first extruding move); a call further in is not seen, and the mesh is sent.

This applies to every print started from the screen, including a queued job started from the screen. A print started from your slicer, Mainsail, Fluidd, or by Moonraker's queue on its own does not get the tiles you see here. It can still get your standing options, such as which toolheads unload at the end: see [Start options for prints from other apps](helixprint-plugin.md#start-options-for-prints-from-other-apps).

### Snapmaker U1: flow calibration

The U1 can measure each toolhead's pressure advance at the start of a print, using a sensor in the toolhead. Snapmaker calls this **flow calibration** (in OrcaSlicer and the Snapmaker app it is "dynamic flow calibration"). In HelixScreen it is the **Pressure Advance Calibration** tile in the pre-print options: turn it on before you tap **Print**. The tile starts off, shows the choice the printer currently holds, and the printer clears the choice when each print ends, so set it again for the next print.

**Turn off "Enable pressure advance" in your OrcaSlicer filament profile.** With it on, Orca sends its own fixed pressure advance value right after the calibration, so the measured value is thrown away even though the calibration ran.

**Prints started from the slicer or the web interface.** The tile only applies to prints started from the screen. For any other print you can switch calibration on yourself:

- **For the next print:** in the Mainsail or Fluidd console, send

  ```
  SET_PRINT_PREFERENCES FLOW_CALIBRATE=1
  ```

  before starting the print. The setting is cleared when the print ends, so send it again before the next one.

- **For every print:** add this line to your printer profile's machine start G-code in OrcaSlicer, before the `SM_PRINT_FLOW_CALIBRATE` lines:

  ```
  SET_PRINT_PREFERENCES FLOW_CALIBRATE=1 FORCE=1
  ```

  `FORCE=1` is needed because the printer refuses this setting once a print is running without it.

- **One toolhead, outside a print:** `FLOW_CALIBRATE TEMP=220` calibrates the mounted toolhead at 220 °C (use your filament's printing temperature) and saves the result. The **Pressure advance** tile under **Advanced > Calibration** and the **Pressure Adv.** button on the Controls panel run the same measurement from the touchscreen (see [Calibration](calibration.md)).

The manual commands above come from the U1 firmware and have not been tested end to end with HelixScreen yet.

---

## Starting a Print

1. Select your file
2. Review and set pre-print options
3. Tap **Print**

If the file is still being read when you tap, the button shows **Checking file…** and the print goes on by itself once the checks are in, or after a minute at most; leaving the page cancels it.

On larger screens, a line above the Print button (for example "~6 min prep time") estimates how long the printer will take to get ready before the first layer. It counts heating from the current temperatures up to the file's first-layer temperatures, plus homing and the other pre-print steps. After your first print it learns how long your own printer takes for everything except heating, and keeps separate timings for a cold bed and an already-warm one. Heating is worked out fresh for each print from the temperatures that print needs, so a hot material such as ASA gets a longer estimate than a quick PLA print, even right after one.

Changing a pre-print option updates the estimate straight away:

- Turning an option off takes that step's time off the estimate.
- Turning an option on adds time only when your recent prints skipped that step. If they ran it, its time is already in the estimate.

The line appears once the file's details have loaded. It is not shown for files on a USB stick, and small screens (480x320 and below) leave it out to make room for the options.

The UI switches to the Print Status panel automatically.

Before the print starts, HelixScreen may ask about the file and your filament. With a **Bed plate** chosen in **Settings > Printing**, a file sliced for another plate with different bed temperatures shows **Sliced for Another Plate**. It can print with the right temperatures; see [Bed plate](settings/printing.md#bed-plate). A file that mixes high- and low-temperature materials, such as PLA with ABS, shows **Mixed-Temperature Materials**; see [Print Monitoring](print-monitoring.md#the-mixed-temperature-materials-dialog) for what each dialog means.

### Does the file fit this printer?

When you open a file, HelixScreen compares it with your printer's own limits and shows anything it finds in a card above the filament card:

| Finding | What it means | When you tap Print |
|---------|---------------|----------------|
| Moves past the printer's travel (or a delta's radius) | The file was sliced for a bigger bed, or places a purge line where this printer can't reach | Blocked |
| Heats the nozzle or bed above the printer's limit | The slicer profile asks for more than the printer's heater allows | Blocked |
| Uses a tool the printer doesn't have | For example T0, T1 and T2 on a two-extruder printer with no filament system | Blocked when the file uses more tools than the printer has extruders. A warning with **Start Anyway** when the file only numbers a tool past the last (T3 alone on a two-extruder printer) or tool macros, not extruders, give the printer's tool count. A single-extruder printer prints any file that uses one tool, whatever its number, since slicers number a one-filament file by its filament slot. Tools are counted from the tool changes the file actually sends, so a multicolor file sliced with manual filament changes (the printer pauses for you to swap filament) prints on a single-extruder printer, as long as the slicer marked each change (OrcaSlicer's **Manual Filament Change** does). A file that changes tools through a macro (such as `SELECT_TOOL`), or only pauses between colors, is judged on the colors it uses. Without the HelixPrint plugin, the screen reads the whole file for its tool changes when the number of filaments alone would stop it, so such a file can take a moment longer to start |
| Sliced for a different nozzle size | The slicer assumed a 0.6 mm nozzle and the printer is set up for 0.4 mm | Warning, with **Start Anyway**. A print another app starts gets the same warning once it is running, with **Cancel Print** and **Keep Printing** |
| Sliced for a High Flow nozzle on a standard one | The slicer assumed a High Flow nozzle and the printer reports a standard one | Warning, with **Start Anyway** |
| Sliced for a standard nozzle on a High Flow one | The slicer assumed a standard nozzle and the printer reports High Flow. Not shown when the slicer profile only offers Standard | Warning, with **Start Anyway** |
| Sliced for a different printer | The slicer profile names another printer model (not your own preset name) | Shown in the card only; Print is not interrupted. **Settings > Printing > Warn about another printer's files** turns it off |

On a Creality K1, K1C or K1 Max with the CFS upgrade, the CFS takes 5 mm of the bed's Y travel, so the check allows 5 mm less in Y while the CFS is connected.

A blocked file shows **File Does Not Fit This Printer**, naming each problem; re-slice it with a profile made for this printer. A nozzle mismatch alone shows **Sliced for a Different Setup**.

Nozzle checks cover only the toolheads the file prints with. On a printer that reports the nozzle fitted to each toolhead (the Snapmaker U1), the check uses that nozzle's size and flow type instead of the printer's configuration.

How much HelixScreen can see depends on whether the [HelixPrint plugin](helixprint-plugin.md) is installed:

- **With the plugin**, the printer reads the whole file when it's uploaded, so every move, temperature and tool is checked, including the purge line and wipe tower.
- **Without it**, the screen reads the start of the file and its slicer details for temperatures, nozzle and printer model, and takes the travel from the 3D or 2D preview once that has loaded. The preview covers the part itself, not the purge line or wipe tower, and a file whose preview hasn't loaded (or a screen that shows thumbnails only) is not checked for travel.

Files you start from the print queue get the same check. To have a slicer's own upload-and-print held as well, see [Hold slicer prints that do not fit](settings/safety.md#hold-slicer-prints-that-do-not-fit).

### Door-open warning

If your printer has a door or lid switch, HelixScreen checks it when you tap **Print**, but only for materials that print best in a warm, closed enclosure, such as ABS, ASA, PC and nylon. For those, an open door cools the chamber and can cause warping or layers splitting apart. With a door open you see **Door Open**, naming each open door and the material. Close the door and tap **Print** again, or tap **Start Anyway** to print with it open.

PLA, PETG and other materials that like fresh air never trigger it, and neither does a file whose materials HelixScreen can't tell. If a door of such a print is opened while it runs, a short warning message appears.

This comes after the file and filament checks, so you may see one of those warnings first.

Which inputs count as doors, and whether the check runs at all, is set in **Settings > Devices > Sensors > Inputs**. See [Inputs (Doors and Buttons)](sensors.md#inputs-doors-and-buttons). The check is on by default for any printer with a door switch. Printers with no door switch never show this warning.

### Before the print actually begins

Some printers do a lot of work before the first layer: homing, heating a bed to
soak temperature, and on some machines a full bed mesh. Depending on the printer,
that work runs either inside its own `PRINT_START` macro or ahead of the job. On a
K2 Plus with **Auto Bed Mesh** enabled it regularly takes seven to ten minutes.

The Print Status panel shows the pre-print steps and an estimated time for this
whole period, with the new file's thumbnail - the previous job's result is
cleared the moment you tap Print. Finished steps show how long they took, the current step is amber with a countdown, and the steps still to come show an estimate. On small screens it shows the current step and a dot per step instead. A step the printer has not announced is never listed ahead of time. The heater chips show a progress bar while they warm up.

A file that has no thumbnail shows no stand-in picture while it prepares. Instead, a few seconds in, its toolpath is drawn under the checklist, with a dark backing behind each step name and time so the text stays readable. A file with a thumbnail keeps the plain checklist.

The time estimate for this period comes from how long the same steps took on your earlier prints. If your `PRINT_START` macro knows how long a step will take, it can say so, and the countdown then uses that figure. Macro authors do this with `_HELIX_PLAN`, for example `_HELIX_PLAN SOAKING=600 BED_MESH=90` (seconds per step, and `0` for a step that will not run); it needs the helper macros from the **Advanced** panel, version 2.2.0 or newer. While a step with a declared length runs, HelixScreen does not treat a quiet macro as stuck, and a step that runs past its declared length shows **Running over** on the time label.

While the pre-print steps are showing:

- **Cancel** is available and always stops the print from starting. If the printer
  is mid-way through a leveling pass it will finish that motion first, because a
  running macro cannot be interrupted - but the print will not begin, and the
  screen reports it as canceled rather than as a failure.
- **Pause** is unavailable, since there is no print to pause yet.
- **Tune** works. Speed and flow adjustments carry into the print. A Z-offset
  change made here may be overwritten by the printer's own start macro, so it is
  usually better to adjust once printing has begun.

The rest of the screen tracks this window too. The home panel's print card shows
the preparing job from the moment you tap **Print**: thumbnail, a progress
bar for the pre-print steps, and the current step. Tapping it opens the
Print Status panel rather than the file browser. Controls that would move the
toolhead (jog controls, filament load/unload, tool changes) stay unavailable
until the first layer actually begins.

> **Note:** On a multi-color print, HelixScreen checks your loaded filament before it starts and will stop with a **Check filament** dialog if a required tool maps to an empty slot. Printing from bypass skips that check, since the filament never passes through a slot. On printers with camera-based failure detection, it can also react to a print going wrong mid-job. See [Print Monitoring & Failure Detection](print-monitoring.md).

---

## During a Print

![Print Status Panel](../../images/user/print-status.png)

The Print Status panel shows:

- **A job tile** with the live preview of the print (including the exclude-object button), the filename, and the current layer and Z height
- **A printer tile** with a picture of your printer and a chip for each heater, fan, the light, and speed/flow. On printers whose picture has been mapped, each chip sits beside its part with a dotted line to it, and the part glows while it is active (the nozzle warming up, a fan spinning, the light on). The bed's plate and a heated chamber glow by how hot they are, and where the picture knows the enclosure's windows the chamber's red stays inside the glass; when the chamber is warm, its glow takes the place of the light's. A heater chip turns amber when it is off its target. The speed/flow chip shows how fast the toolhead is moving right now in mm/s, with the volumetric flow in mm³/s under it, and is highlighted when speed or flow is not 100%. The number after the speed, such as **10k**, is the acceleration limit in force (10k is 10,000 mm/s²), which changes as your slicer sets it for each feature. Tap a chip for its detail; tapping speed/flow opens Tune, and tapping the light toggles it. Chips that show an ordinary value (a fan at 0%, the light off) are the first to be left out when the screen is too small for all of them
- **A strip** along the bottom with the percentage, time remaining, finish time, time elapsed, the filament in use, the next queued job, and the buttons

Print Status shows a shortened job name: a slicer's trailing settings, such as `_0.2_1h54m` or a filament name and layer time, are trimmed so the name you recognize fits. The file browser and Print History keep the full name. On the smallest screens, time remaining and finish time sit at the right edge, and the heater duty and tool-change count are left out to make room.

**On ultrawide and portrait screens** the panel has room for more:

- **The lane tray.** On a printer with a multi-material system or several toolheads, a card shows your slots with their filament colors and follows the active slot through the print. Tap it to open the Filament System panel. On an ultrawide screen it takes the place of the readings column, since the chips on the printer picture already show those readings. On a tall portrait screen it sits as a strip under the progress strip, where the preview has height to spare. On other portrait screens your slots show as small colored bars beside the filament line instead; tap those for the same panel.
- **Tune on the screen.** While a print runs, if there is room, the Print Tuning controls (Z-Offset, Speed, Flow and pressure advance) appear right on the Print Status panel, and the **Tune** button disappears because you no longer need it. On an ultrawide screen they are a column just left of the buttons. On a tall portrait screen they are a card under the lane tray. Where they would crowd the preview, the **Tune** button stays and opens the overlay as usual. See [Print Tune Overlay](#print-tune-overlay) for what each control does.

![Print Status during a print on a 1920x440 ultrawide screen: the lane tray in place of the readings and the Tune column left of the buttons](../../images/user/print-status-ultrawide.png)

![Print Status during a print on a 480x1920 portrait screen: the lane tray strip under the progress strip and the Tune card below it](../../images/user/print-status-portrait.png)

> **Note:** Exact layer counts and the most accurate time-remaining estimate require your slicer to report layer info to Klipper via `SET_PRINT_STATS_INFO`. If the count or ETA looks off, see [Troubleshooting → Layer count is wrong, stuck at 0, or total layers missing](../TROUBLESHOOTING.md#layer-count-is-wrong-stuck-at-0-or-total-layers-missing).

> **If Klipper errors mid-print:** HelixScreen automatically shows a full-screen recovery dialog when the printer shuts down, errors, or disconnects. See [Troubleshooting → When the Printer Errors or Disconnects (Recovery Dialog)](../TROUBLESHOOTING.md#when-the-printer-errors-or-disconnects-recovery-dialog) for what each button does and when to use it.

**Print controls:**

| Button | Action |
|--------|--------|
| **More** | Opens a small menu with **Camera**, **Timelapse** and **Light**. Each appears only when it applies (see **Camera** below, timelapse support, a controllable light). When only one applies, it gets its own button in place of More; when none do, neither shows. While a print is paused it holds more: see **More while paused** below. The light can also be toggled from its chip on the printer picture. |
| **Pause** | Parks nozzle safely, pauses print |
| **Resume** | Continues from paused state |
| **Cancel** | Stops print (confirmation required). By default, waits for the printer's cancel routine to finish. If **Cancel Escalation** is enabled in **Settings > Safety & Alerts**, an emergency stop triggers automatically after the configured timeout. |
| **Tune** | Opens Print Tune overlay for real-time adjustments |

**Files button.** While a print runs, a folder icon in the print screen's header opens the file list, so you can line up the next job without leaving the print view. A second print can never start while one runs; when your printer has a job queue, the button becomes **Add to Queue** instead (see [Queueing a Print](#queueing-a-print)).

**Camera.** With a webcam, the preview card has a camera button that swaps the preview for the live feed, and **Camera** in the print controls opens it full screen. Both are offered when HelixScreen runs on a separate device from the printer, or on a Raspberry Pi 3B, 4 or 5. A printer's own built-in screen does not offer them. See [Camera](camera.md).

**More while paused.** While a print is paused, **More** also holds:

- **Load Filament**, **Unload Filament** and **Purge**, to change filament by hand without leaving the print screen. Each appears when your printer has a macro or a built-in routine for it (see [Standard Macros](settings/printing.md#standard-macros)). They heat and ask for values as the Filament panel does, and are grayed out when it would gray them out. None appear on a printer with a filament system (AMS, tool changer), which loads its own way.
- Up to two macros of your own, chosen under [Paused Print Menu](settings/printing.md#paused-print-menu).

You stay on the print screen, with **Resume** in reach. The rows are gone once the print resumes.

**Why a print paused or stopped.** When a print pauses, the preview card shows **Print Paused** with the reason under it, when the printer gave one: Klipper's own message for the pause, or the last error the printer reported just before it (for example a filament system that failed to load). A filament runout reads **Filament Runout**, with the slot when HelixScreen knows it. The reason clears when you resume. A canceled or failed print shows its reason the same way under **Print Canceled** or **Print Failed**, in the completion dialog or the "Print canceled" message, so a print canceled after a failed command (a gantry level that never converged, say) says which command failed. Canceling a paused print keeps the pause's reason.

**Pause ticks on the progress bar.** Scheduled stops in the file - filament changes (`M600`), `PAUSE`/`M601` commands, and slicer pause-at-layer markers - each draw a small tick on the progress bar where they fall, on both the print screen and the home print card. On a file sliced with `M73` progress markers, the ticks sit at the slicer's own percentages.

![The print control buttons under the print status](../../images/user/print-status-controls.png)

1. Pause, which becomes Resume while the print is paused.
2. Tune, which opens the Print Tune overlay.
3. More, which holds Camera, Timelapse and Light. With only one of these, its own button is here.
4. Cancel.

### Pausing at a Layer

You can tell a running print to pause at a layer you pick - to drop in a magnet or nut, or swap filament for a color band - even when the file has no pause in it.

**What it needs:**

- **The pause macros in your printer config.** Your config must include `SET_PAUSE_NEXT_LAYER` and `SET_PAUSE_AT_LAYER`. Mainsail's and Fluidd's standard client macros (`mainsail.cfg` / `fluidd.cfg`) have both, and so does the Snapmaker U1's stock firmware. Without them, this option does not appear.
- **Layer info from your slicer.** The pause fires when the file tells Klipper a new layer has started (`SET_PRINT_STATS_INFO CURRENT_LAYER=...`). Many slicer profiles do not add this; [Troubleshooting → Layer count is wrong, stuck at 0, or total layers missing](../TROUBLESHOOTING.md#layer-count-is-wrong-stuck-at-0-or-total-layers-missing) shows the two lines to add. Without it the option is shown but disabled, with a note saying the print does not report layers.

**Scheduling a pause:**

1. During a print, tap the **layer count** on the print screen (the row with the layers icon). A small pause symbol next to it shows it can be tapped.
2. Choose **Next Layer** to pause when the next layer starts, or **Choose Layer** and enter a layer number. Only layers still ahead of the print are accepted, and only ones the file actually reports: the pause fires on an exact layer number, so a layer the file skips would never trigger it.
3. The layer count now shows an orange pause symbol with the layer it will stop at, and a tick appears on the progress bar.

When the print reaches that layer, it pauses the way your **Pause** button does (your printer's `PAUSE` macro, or `M600` if your config sets that). Tap **Resume** to continue.

**Canceling:** tap the layer count again and choose **Cancel Scheduled Pause**. A pause you scheduled here that the print never reached is cleared when the print finishes, is canceled or fails, so it cannot catch the next print by surprise.

> **Note:** A pause scheduled from Mainsail or Fluidd shows here too, since they use the same macros.

### View Toggle (Progress / Complete)

When the G-code viewer is active during a print, a small floating button appears in the top-left corner. Tap it to switch between:

- **Progress view** (default): Shows layers printed so far in solid color with a faded "ghost" preview of unprinted layers above.
- **Complete view**: Shows the entire finished object with all layers solid, useful for seeing what the final print will look like.

In the 2D view, outer walls darken where the surface folds, so overhang ledges, rims and steps read as edges while straight and evenly sloped walls keep the filament color (#1314).

The icon shows a cube (tap to see the complete model) or stacked layers (tap to return to progress view). The toggle resets automatically when a new print starts.

If the print contains multiple objects, an **objects button** (a skip-objects icon) also appears in that corner. Tap it to open the Objects list, one of the two ways to exclude an object, see [Exclude Object](#exclude-object) below. The view toggle shifts to the right to make room.

![The viewer's top-left corner on a multi-object print: objects button (left) beside the view toggle](../../images/screenshot-objects-icon.png)

### Timelapse Toggle

If the Moonraker-Timelapse plugin is installed, a **Timelapse** item appears in the **More** menu of the print controls, or as its own button when it is the only item. Tap it to enable or disable recording for the current print. Its video camera icon is crossed out while recording is off.

During printing, frame captures happen automatically based on your timelapse settings (per-layer or time-based). When the print finishes, the video renders automatically if auto-render is enabled.

Layer mode takes a frame only when the file calls `TIMELAPSE_TAKE_FRAME`. When a file you start has no such call, HelixScreen shows **No Timelapse Frames** and offers Hyperlapse for that print, timelapse off for that print, or printing anyway. See [Timelapse](timelapse.md#the-no-timelapse-frames-warning).

---

## Queueing a Print

> Added in 1.1.

You don't have to wait for a print to end before picking the next one. While a print is running - or still preparing, before its first layer - open any file and its **Print** button becomes **Add to Queue**, marked with a clock icon. A toast confirms the job's position ("Added to queue (position 2)").

- The pre-print options you set on that screen (bed mesh, nozzle cleaning and so on) are saved with the queued job and come back when the job starts.
- A job added to the queue from somewhere else (Mainsail, Fluidd, your slicer) has no saved options. Started from the screen, it uses each option's default, so on a Creality K2 **Auto Bed Mesh** is on (see [Pre-Print Options](#pre-print-options)).
- Filament Mapping is not saved with the job: it is worked out again when the job actually starts, against the filament loaded at that moment.

**Where to see the queue:**

- the **Up next** line on the print status screen while a print runs, and on the home print card ("Up next: benchy (+2)" when more jobs follow). Tapping it while a print runs opens the Job Queue.
- the **Job Queue** itself (see [Job Queue Manager](home-widgets-print.md#job-queue-manager)).

**Starting the next job:**

- When a print finishes, the completion dialog offers a **Start next** button whenever the queue has jobs.
- When the printer is idle, tap the **Up next** line or a job in the Job Queue. The file opens in the file view with your saved options already set - check that the bed is clear, then tap **Print**. The job leaves the queue only once the print actually starts, so backing out of the file view leaves it queued for later.

> **Note:** The queue is Moonraker's `[job_queue]` component. Without it in `moonraker.conf`, the button stays a disabled **Print**. If you set `automatic_transition: True` there, Moonraker starts queued jobs itself as each print finishes - HelixScreen is not involved in that start, so the options card is hidden while queueing and your options are not applied.

---

## Print Tune Overlay

![Print Tune Overlay](../../images/user/print-tune.png)

![The Print Tune overlay with its main controls numbered](../../images/user/print-tune-callouts.png)

1. Z-Offset, with its ruler, the raise and lower buttons and the step size.
2. Speed.
3. Flow.
4. Pressure advance. Tap it to change it.
5. Reset, which appears once you have changed something.

Tap **Tune** during a print to open **Print Tuning**. On an ultrawide or tall portrait screen the same controls may already be on the Print Status panel itself, with no **Tune** button (see [During a Print](#during-a-print)); they work exactly as they do here. You can also keep the Speed / Flow and Z-Offset readings on the home screen and tap them: see the [Speed / Flow](home-widgets-print.md#speed--flow-widget) and [Z-Offset](home-widgets-print.md#z-offset-widget) widgets.

| Setting | Range | Step sizes |
|---------|-------|------------|
| **Z-Offset** | 2 mm either way each time you open it | 0.05, 0.025, 0.01, 0.005 mm |
| **Speed** | 10 to 200% | 1, 5, 10%, or 5, 10, 25 mm/s |
| **Flow** | 75 to 125% | 1, 5, 10%, or 0.1, 0.5, 1.0 mm³/s |
| **Pressure advance** | 0 to 2 | .001 and .005 |

**Changing a value.** The outer buttons change it right away. The button between them shows the step size: tap it to pick another. The sizes you pick are remembered.

**Reset.** A value you have changed is highlighted, and **Reset** appears at the top. It puts back what the print was using before you changed anything, so a print sliced to run at 90% returns to 90%, not 100%. The Z-Offset goes back too, unless you saved it. Changes made by the print file itself are left alone.

**Percent or mm/s.** Tap the speed or flow reading to switch which one leads: the percentages (default), or the live toolhead speed and volumetric flow with the percentage beside them. The step sizes follow. The choice is remembered and also applies to the Speed / Flow home widget.

- The printer takes whole percentages, so a step in mm/s is rounded to the nearest one, and is never less than 1%.
- It is worked out from the fastest the print has moved in the last half minute. Until something has printed, the steps are percentages.

> **Note:** Volumetric flow uses the filament diameter set in your printer's `[extruder]` section, and 1.75 mm when none is set.

**Pressure advance.** This line shows the pressure advance the printer reports for the active extruder and where it came from (the print file, a lane, the filament, the material, the printer default, or set by hand); see [Pressure advance per filament](filament-tracking.md#pressure-advance-per-filament). Tap it to change it. Like speed and flow, a change lasts until the printer restarts or something else sets it (many slicers set it at the start of each print). While a pressure advance tower for the [nonlinear model](calibration.md#nonlinear-pressure-advance-kalico) is printing, a **Tuner** button on that screen takes you back to the full-screen tuner.

**More Z-Offset controls.** Tap the Z-Offset tile anywhere but its buttons for a larger ruler, the saved offset and, on a tool changer, which tool to adjust (see [Z-Offset / Baby Steps](#z-offset--baby-steps)).

**When to adjust:**

- **Speed**: slow down (60 to 80%) for intricate details or if you see layer separation. Speed up for large infill areas.
- **Flow**: increase (105 to 110%) if you see gaps between extrusion lines. Decrease (95 to 98%) for blobs or over-packed lines.

> **Note:** Speed and flow adjustments are not saved to your files. They last until the printer restarts or something else sets them, so a slicer that does not reset speed and flow in its start or end G-code leaves your change in place for the next print.

> **Fan speed:** Part cooling fan speed is not adjusted from the Tune overlay. Current fan speeds are shown on the Print Status panel; tap a fan chip to open the fan controls.

---

## Z-Offset / Baby Steps

Fine-tune your first layer height, during a print or while idle. The [Z Offset guide](z-offset.md) covers calibration, firmware-managed printers, per-tool offsets and the gotchas in full.

The [Z-Offset widget](home-widgets-print.md#z-offset-widget) puts the live offset, the baby-step buttons and **Save** on the home screen.

**Getting there:**

- **During a print:** the **Tune** button on the Print Status screen, then the Z-Offset tile for all its controls.
- **Any time:** the **Z-Offset** row on the Controls panel. It shows the current offset and opens the Z-Offset screen.

**Adjusting:**

Choose a step size (0.05, 0.025, 0.01 or 0.005 mm), then tap **Raise nozzle** or **Lower nozzle**. On a printer whose bed moves in Z they read **Raise bed** and **Lower bed**: raising the bed brings it closer to the nozzle. The step size you pick is remembered: next time the controls open, they start at that size.

**On multi-tool printers** (tool changers, and printers with more than one nozzle), a selector on the Z-Offset screen chooses what the offset applies to: **Global** moves every tool together, and the tool button adjusts only that tool. Adjusting one tool's offset leaves the others alone, which helps when one nozzle sits slightly higher or lower than its siblings. The other target's offset shows in muted text beside the selector.

**Signs you need to adjust:**

| Symptom | Problem | Fix |
|---------|---------|-----|
| Lines not sticking, curling up | Nozzle too high | Move **closer** |
| Rough first layer, scratching sounds | Nozzle too low | Move **farther** |
| Gaps between lines | Nozzle too high | Move **closer** |
| Elephant foot, ridges | Nozzle too low | Move **farther** |

**Saving your Z-Offset:**

1. Get the first layer looking good with the baby steps.
2. After the print finishes or is canceled, tap **Save Z-Offset** on the Controls panel (it appears once you have an unsaved change). The button is grayed out while a print is running or paused, so your adjustment waits until then. HelixScreen asks you to confirm, because saving restarts Klipper and the printer briefly disconnects.
3. Future prints use the saved value as their starting point.

Next to the reading, the Z-Offset screen can show a line such as "Saved 0.150 mm", the offset stored in your printer config, or "Saved 0.150 mm, 0.200 mm after Save" when saving now would change it. The line does not appear on printers whose firmware keeps the Z offset itself, when saving is turned off, or on printers that keep a separate Z offset for each tool.

An adjustment made from the Tune overlay is temporary: it lasts for this print unless you save it.

The Save Z-Offset buttons can be turned off for a printer with **Save Z-Offset Buttons** in **Settings > Printing > Motion** (see [Motion](motion.md#motion-settings)). They start off on tool changers, and the switch is hidden on printers whose firmware saves the offset itself.

### A Z offset for each material

A bed heated for PETG or ABS sits at a slightly different height than one heated for PLA. **Settings > Printing > Z Offset by Material** keeps a separate offset (and optionally a bed mesh) for each material and applies the right one at every print. With it on, **Save** writes only the print's material, works during a print, and does not restart Klipper. Setup and limitations: [Z Offset by Material](z-offset-by-material.md).

**The hint under the Z-Offset controls** tells you what happens to your adjustment:

- **"Temporary adjustment for this print, unless saved on Controls panel"**: the normal case. Save it from Controls to keep it.
- **"Z-offset is auto-saved by firmware"**: your printer's firmware stores the offset itself, so there is nothing to save. What you dial in is already kept and is re-applied at the start of the next print. This is the case on the FlashForge AD5M and AD5X running ZMOD.
- **"Saved for the mounted head; other heads keep their own"**: the firmware keeps a separate offset for each toolhead and saves the one you adjust.
- **"Temporary adjustment for this print"**: nothing saves the adjustment, usually because **Save Z-Offset Buttons** is off for this printer. Turn it back on in Settings > Printing > Motion to save from Controls.
- **"Temporary for this print; a tool change resets it"**: nothing saves the adjustment. On the Snapmaker U1 each head keeps its own stored offset, which the firmware re-applies whenever that head is picked up, so a baby step lasts only until the next tool change or the end of the print.

> **AD5M / AD5X (ZMOD):** the firmware clears the *live* offset when a print ends, so other interfaces can show 0.000 while idle even though your real offset is stored and will be used. HelixScreen shows the stored value instead, so the number on the Z-Offset row is what your next print will actually use.

> **Tip:** Make small adjustments (0.01 mm) and wait for the printer to complete a few moves before judging the result.

---

## Exclude Object

On a multi-object print you can stop printing a single object and let the rest finish, which is the way to salvage a job when one part fails or detaches. Your slicer must label the objects in the G-code (OrcaSlicer and SuperSlicer do this); on a file without labels there is nothing to pick and the feature stays out of your way.

There are two ways to exclude an object during a print:

**Press and hold the object in the viewer.** In the G-code viewer (2D or 3D), press and hold your finger on the failing object for about a second, which is deliberately longer than a normal tap, so an accidental touch can't cancel a part. A confirmation appears: *"Stop printing "name"? This cannot be undone after 5 seconds."*

**Use the Objects list.** Tap the **objects button**, the skip-objects icon in the viewer's top-left corner, shown only on multi-object prints. An **Objects** list slides in beside the viewer; in thumbnail mode you also get an overhead bed map with numbered objects matching the list. Tap the object you want to skip and the same confirmation appears.

![The Objects list slides in beside the G-code viewer](../../images/screenshot-objects-side-list.png)

After you confirm:

- The object is drawn red and translucent in the viewer
- A toast offers **Undo** for 5 seconds. Tap it in that window and nothing is sent to the printer
- Once the 5 seconds pass, the exclusion is sent and is final

When the Objects list is closed, a short tap on an object in the viewer (no hold) doesn't exclude anything. It just draws corner brackets around the object so you can see which one is which. With the list open, a short tap behaves like tapping the object's row in the list and asks for confirmation.

---

## After a Print

When a print completes, a **completion modal** appears showing:

- **Total print time** and slicer estimate comparison
- **Layers printed**: the job's total layer count
- **Filament consumed** (formatted as mm, meters, or km)
- **Cost** of the print, when HelixScreen can work out a price (see [Print Cost](settings/printing.md#print-cost))
- Notification sound plays (if enabled in Sound Settings)
- Print is logged to history

Once a print has finished, whether it completed, was canceled or failed, a **Reprint** button replaces the Cancel button in the print controls. Tap it to start the same file again without browsing back to it.

---

## Recovering After a Power Loss

If the power dies mid-print, the print can often be picked back up. There are two ways this happens: some printers keep a recovery point themselves, and on every other printer that can use it, the [HelixPrint plugin](helixprint-plugin.md) keeps one and walks you through the resume step by step.

Either way, when HelixScreen connects to the printer and finds a recovery waiting, a dialog asks **Resume interrupted print?** and names the file when it knows it:

- **Resume** continues the interrupted print from where the power failed.
- **Discard** clears the recovery data so the printer starts fresh next time. It asks once more first; **Keep** goes back to the offer.

The offer appears once per connection while the printer is idle; if it went unanswered, it comes back the next time HelixScreen connects. If a guided resume fails, the offer comes back as soon as you close the message.

### Printers with their own recovery

These printers keep the recovery point in their own firmware, and **Resume** hands the print straight to it:

- Creality's Klipper firmware: K1, K1C, K1 Max and K1 SE (with or without the CFS), the K2 family, Ender-3 V3 and V3 KE, and the Hi.
- The Snapmaker U1.
- QIDI printers on their stock firmware that offers recovery, for example the Q1 Pro, Plus 4 and X-Max 3. The Q2 is the exception: with the HelixPrint plugin installed, it uses the plugin's guided resume below.

On the Creality printers, the dialog warns that the layer in progress when the power dropped may not line up perfectly: a small seam at the resume point is normal. HelixScreen first asks the printer itself to confirm that a recoverable print exists, and only then offers Resume, because resuming without that check can make the printer home straight through the part left on the bed.

The plugin never saves or offers anything on these printers, and its **Power-loss recovery** switch does not appear.

### Resuming with the HelixPrint plugin

With the plugin installed, the printer saves the print's position about once a second while it prints, whichever app started the print and whether or not HelixScreen was running at the time. After a power cut, **Resume** opens a guided resume that heats, checks and moves the printer one confirmed step at a time. Nothing moves until you tap a button.

**What it needs**

- The [HelixPrint plugin](helixprint-plugin.md) installed on the printer, and recent enough: if **Power-loss recovery** shows "Requires a newer HelixPrint plugin", update the plugin.
- A printer the plugin can resume safely. Every Klipper printer qualifies unless it is one of the following, where the **Power-loss recovery** switch does not appear and the plugin's overview page says why: a printer with its own firmware recovery (above); a delta printer, which cannot home X and Y without moving the nozzle down; a printer whose bed or gantry can tilt when the power is cut (a Voron 2.4, Micron, Sovol SV08 or SV08 Max, any other printer with a `[quad_gantry_level]` section, or one with two or more separate Z motors on belts or on screws with a lead over 4 mm, such as a Voron Trident); and a printer whose homing override moves or sets Z while homing X and Y.
- For a print that makes its objects one at a time: room to lift the nozzle over the tallest finished one. On QIDI printers such a print can't be resumed once a taller object is finished.
- Saving switched on. It is on by default only when the printer stores its data on eMMC or similar storage that tolerates constant small writes. On a printer that runs from an SD card it starts off, because saving once a second adds wear to the card. To change it, open **Settings > Printing** and use **Power-loss recovery** in the **Extras** group.

**When the offer appears**

After the power comes back and HelixScreen connects, it offers the resume when the print was cut off partway through (at layer 2 or later, or at least two minutes in when the file does not report layers) and the file has not been changed since. If the printer shut down with an error rather than losing power, there is no offer.

**Resuming step by step**

1. **Finding where the print stopped.** The printer reads the file up to the last saved position. A large file can take a minute.
2. Next, the screen shows the file and, except on the smallest screens, the layer and height it stopped at. Tick every box shown:
   - **Print is still stuck to the bed**
   - **Nozzle is clear of the print** (only when you will lower the nozzle yourself, see below)
   - **Resume without the bed mesh**, when the printer cannot reload the mesh the print started with. See the mesh setting below.
   - **Skew correction may be different**, when the plugin cannot tell which skew correction the print was using. Otherwise the print resumes with its own skew correction.
   - **Skip the rest of this layer**, when the exact stopping point could not be found. The print resumes at the start of the next layer, so nothing is printed twice.
   - **Resume on the cooled bed**, when the bed has cooled more than 10 °C below the print's temperature.

   Then tap **Heat and Home** (on QIDI printers, **Start Heating**).
3. **Preparing the printer.** The bed and the nozzle heat together with the nozzle left where it stopped, so the print grips the bed again and the nozzle lets go of the plastic before anything moves. Then the nozzle lifts clear of the print, cools to a standby temperature while you check the print, and X and Y home. On QIDI printers the nozzle heats and drops to standby but nothing moves yet. The screen names each step and shows the bed temperature. The large red **Cancel** stops everything and turns the heaters off.
4. Next comes the height check. What you see depends on the printer:
   - On most printers: *"Lower the nozzle until it just touches the print."* On a printer whose bed moves up and down, it asks you to raise the bed instead. Pick a step size (**0.05 mm**, **0.1 mm** or **1 mm**) and tap **Lower** or **Raise** until the nozzle just touches the top of the print. **Resume Print** becomes available once you have lowered the nozzle.
   - On QIDI printers: *"Check that the nozzle sits just above the print."* It hasn't moved since the power went out.
   - On a printer known to hold its height while unpowered: *"Ready. The print continues from where it stopped."*

   Tap **Resume Print**.
5. **Resuming the print.** The nozzle heats back to printing temperature, primes away from the part, moves back over the print and lowers to the right height, and the print continues. **Cancel** stays available until the print actually starts.
6. **Print resumed.** Tap **Done**. The print carries on like any other.

The resume deliberately reprints a short stretch before the stopping point, so the new plastic bonds to the old. A faint line at the resume point is normal.

**When to cancel instead.** If the part has come loose from the bed, or the bed went cold long enough that the part no longer holds, tap **Cancel** (or **Discard** at the offer) and start the print over: resuming over a loose part only makes a bigger mess. A canceled resume keeps the saved position, so you are offered it again the next time HelixScreen connects or restarts. **Discard** throws it away for good.

**The saved bed mesh.** A resume normally loads the printer's default bed mesh profile. With a recent plugin, **Settings > Printing > Resume reloads the saved bed mesh** adds one include line to the printer config so a resume reloads the mesh the print started with. Tap the row again to take the line out. See [HelixPrint plugin](helixprint-plugin.md#power-loss-recovery) for what HelixScreen asks before it changes the config.

**QIDI printers.** On newer QIDI firmware (Q2), the plugin hands the final resume to QIDI's own resume, after heating the printer with the nozzle in place. That is why nothing moves during preparation and the height check asks you to look rather than confirm a lift.

For everything else HelixScreen watches for during and around a print, see [Print Monitoring & Failure Detection](print-monitoring.md).

---

## See Also

- [Calibration & Tuning](calibration.md): Bed mesh, input shaper, and Z-offset affect print quality
- [Advanced Features](advanced.md): G-code console for manual commands during printing
- [Temperature Control](temperature.md): Detailed temperature management and presets

---

**Next:** [Print Monitoring & Failure Detection](print-monitoring.md) | **Prev:** [Home Panel](home-panel.md) | [Back to User Guide](../USER_GUIDE.md)
