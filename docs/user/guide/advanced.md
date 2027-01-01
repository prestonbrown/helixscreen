# Advanced Features

![Advanced Panel](../../images/user/advanced.png)

Open it with the **Advanced** button (three dots) in the navigation bar.

The panel groups its rows into sections. A row that does not apply to your printer is hidden, and a section with no rows left disappears along with its heading.

| Section | Rows |
|---------|------|
| **CONSOLE** | **Macro Browser**, **G-code Console**, the **Host Terminal** switch and, once it is on, the **Open Terminal** row |
| **MAINTENANCE** | **Calibration**, **Probe Management**, **My Spools** (it reads **Spoolman**, **Not configured** when your printer has neither a Spoolman server nor a local spool registry), **Cold Pull**, **Dry Filament** |
| **HISTORY** | **Print History**, **Notification History**, **Timelapse Videos** |
| **ADD-ONS** | **Setup Timelapse**, the **HelixPrint Plugin** rows (install, overview, uninstall), the **Helper Macros** rows |
| **POWER** | **Shutdown**, **Reboot** |

The **Calibration** screen, including its **Pressure advance** tile, is covered in [Calibration & Tuning](calibration.md); **Dry Filament** is covered in [Drying Filament on the Bed](temperature.md#drying-filament-on-the-bed).

---

## G-code Console

![G-code Console](../../images/user/advanced-console.png)

A full-featured G-code terminal for sending commands directly to your printer and viewing Klipper responses in real time.

**Opening the console:**

- Navigate to **Advanced > G-code Console**, or
- Add the **GCode Console** widget to your home panel for one-tap access

**Sending commands:**

1. Type a G-code command in the input field at the bottom (e.g., `G28`, `M104 S210`)
2. Press **Enter** on the keyboard or tap the **send button**
3. The command appears with a `>` prefix, and Klipper's response streams in below

**Reusing a command (tap to paste):**

Tap any command in the console — the lines prefixed with `>` — and it drops straight back into the input field, ready to edit and send again. This is the quickest way to re-run a macro you use often, or to fix a typo without retyping the whole line.

- Tapping **only fills the input**. Nothing is sent until you tap the send button or press Enter, so a stray tap can never re-run a command by accident.
- Only commands are tappable. Klipper's responses (green) and errors (red) do nothing when tapped.
- Commands sent from **Mainsail, Fluidd, or a terminal** appear in the console too, and they can be tapped just the same.
- Scrolling still works normally — flicking the log to scroll won't paste anything.

**Command history with a USB keyboard:**

If you have a USB keyboard attached, press the **Up/Down arrow keys** in the input field to walk back through commands you've sent, the same way a terminal works. Up to 20 recent commands are remembered within the session. Tap to paste reaches further back — the log holds up to 200 lines — so on a touchscreen it's usually the better option.

**Color coding:**

- **White**: Commands you sent (prefixed with `>`)
- **Green**: Successful responses from Klipper
- **Red**: Errors and warnings (lines starting with `!!` or `Error`)
- **Colored spans**: AFC and Happy Hare plugins send colored output that renders inline

**Other features:**

- **Auto-scroll**: The console scrolls to show new messages automatically. Scroll up to pause auto-scroll and read history — it resumes when you send a new command
- **Timestamps**: On medium and larger screens, each line shows an `HH:MM:SS` timestamp
- **Clear button**: Tap the trash icon to clear the display (with confirmation)
- **Monospace font**: Console text uses Source Code Pro for easier reading of G-code output

**Filters:**

Open the console settings (the **gear icon** next to the input field) to control which background chatter is hidden. Both filters are **on by default**, and your choices are saved:

| Filter | What it hides | Default |
|--------|---------------|---------|
| **Hide Temperature Reports** | Periodic `T:.../B:...` temperature status lines that Klipper streams continuously | On |
| **Hide Firmware Noise** | Raw debug output from printer firmware modules (the exact patterns are defined per printer model) | On |

Turn a filter **off** if you want to see that output — for example, turn off "Hide Temperature Reports" when you're watching heater behavior live, or turn off "Hide Firmware Noise" when troubleshooting a specific firmware module.

---

## Host Terminal

The Host Terminal is a command-line shell on the computer that runs HelixScreen: the Raspberry Pi, the printer's own board, or the desktop. Use it to check a log, edit a file or run a command without an ssh session. It is off until you turn it on, because anyone at the screen can then run commands there. The shell runs as the user HelixScreen runs as, which is root on most printer firmware, so it can change or break the system, including the printer's firmware.

The feature does not exist on Android, and it is missing from builds that leave it out. Where it is unavailable, neither the **Host Terminal** switch nor its row appears.

**Turning it on**

1. Open **Advanced**. The **Host Terminal** switch is under **CONSOLE**.
2. Switch it on.
3. The **Open Terminal** row, described as "A shell on the machine running this screen", now appears right below the switch.

Switch it off in the same place to hide the row again.

**Using it**

1. Tap the **Open Terminal** row below the switch.
2. The first time, a warning names the user the shell runs as. Tap **Open Terminal** to continue. It does not ask again.
3. Tap the terminal to bring up the keyboard and type. Everything you type goes straight to the shell.
4. Above the terminal, while the on-screen keyboard is up, a row of keys covers what the keyboard lacks: **Ctrl**, **Esc**, **Tab** and the four arrow keys. **Ctrl** latches for the next key you type, so tap **Ctrl** and then **c** to stop a running command. With a hardware keyboard the row is hidden and you type as usual.
5. Scroll the terminal to read lines that moved off the top.

When you leave the shell with `exit`, the screen says **The shell exited. Tap the terminal to start a new one.** Tap the terminal to start a fresh shell. If the shell cannot start at all, the message **The shell could not start** gives the reason.

![The Host Terminal switch on the Advanced screen](../../images/user/advanced-host-access.png)

![The Host Terminal with its key row](../../images/user/advanced-host-terminal.png)

---

## Cold Pull

A cold pull cleans a partly clogged nozzle. You melt filament into the nozzle, let it cool until it is firm, then pull it out by hand so the burnt residue comes out with it. **Cold Pull** in the **MAINTENANCE** section walks you through it, and so does the **Cold Pull** button on the "Nozzle clog detected" alert.

![Cold Pull setup on a printer with four heads: the nozzle, the material, and the soak and pull temperatures](../../images/user/cold-pull.png)

1. **Choose the material.** PLA, PETG, Nylon or cleaning filament. Each has a soak temperature (how hot the nozzle gets) and a pull temperature (when you pull). Adjust either in 5 °C steps; your change is remembered for that material. Do not cold pull a coated nozzle.
2. **Get the toolhead ready.** The screen can park the head if the printer is homed and has a park macro. Unload the current filament first, unless your filament system has a lane loaded in the head, in which case that filament is used.
3. **Heat and feed.** Push filament into the extruder until it stops, then tap **Extrude** until clean filament comes out. On a badly clogged nozzle nothing may come out; tap **Done** anyway.
4. **Cool.** The heater drops to the pull temperature and the part fan runs at full speed. Do not touch the filament yet.
5. **Pull.** When the screen says so, release the extruder tension and pull the filament out in one firm motion.
6. **Inspect the tip.** A clean pull is a cone with no dark specks. If the tip stretched thin, pull a little colder next time; if it snapped, a little warmer. Tap **Repeat** for another pass or **Done** to finish.

On a printer with several heads, Setup has a **Nozzle** row: pick the one to clean, then **Start**. A docked tool is picked up first, with the usual Change Tool confirmation, and heats only once the change has finished. Without that row (one head, or a head fed by several lanes) the cold pull runs on the active tool. It will not start while a print is running or paused, while another filament operation is heating the nozzle, while no tool is mounted, or while the printer is not ready; the screen tells you which. If the tool leaves the carriage during a cold pull, the pull stops and the heater goes off. **Cancel** works on every step, and any way you leave turns the heater off and puts the fan back where it was.

---

## Macro Execution

![Macro Panel](../../images/user/advanced-macros.png)

Browse and execute all of your Klipper macros.

**Opening the Macros panel:**

- Navigate to **Advanced > Macro Browser**, or
- Add the **Macros** widget to your home panel for one-tap access

**Browsing macros:**

1. All macros from your Klipper configuration are listed alphabetically
2. Names are prettified for readability: `CLEAN_NOZZLE` becomes "Clean Nozzle"
3. System macros (starting with `_`) are hidden by default — reveal them using edit mode (below)
4. Tap any macro to execute it

**Macro parameters:**

Some macros accept parameters (variables or arguments defined in your Klipper config). When you tap a macro that has parameters:

- A **parameter input form** appears showing each parameter with its default value
- Edit the values you want to change, then tap **Run** to execute
- Parameters are pre-detected when HelixScreen connects to your printer, so there's no loading delay

If HelixScreen can't determine the parameters (e.g., complex Jinja2 templates), a freeform text field lets you type raw parameters.

**Saved default values:**

If you type the same values every time, save them once:

1. Open the editor: in the Macros panel, press-and-hold to enter edit mode and tap the **tune icon** on the macro's row — or, on a home panel Macro Button, open **Customize → Options → Default Parameters**
2. Fill in the values you want remembered. For a macro whose parameters HelixScreen can't determine, type them into the single text field as `KEY=VALUE` pairs separated by spaces (for example `PURGE=1 LENGTH=50`); text that isn't in that form is refused with a warning
3. Leave **Ask for parameters** on, or switch it off
4. Tap **Save**

With **Ask for parameters** on (the default), tapping the macro still opens the form — but every field starts filled with your saved values, so you can adjust one and run. With it off, the macro runs immediately using the saved values, with no form at all.

The editor is offered for any macro that takes parameters, including commands added by Klipper plugins (AFC, Happy Hare and similar) that only accept the free-form text. Macros that take no parameters have nothing to save, so they don't show it.

> **Note:** The dangerous-macro confirmation is never skipped by saved defaults, and a Macro Button with "Require Confirmation?" off runs with the saved values directly. Saved defaults are kept per printer, like your hidden-macro choices.

**Dangerous macro protection:**

These macros show a confirmation dialog before executing:

- `SAVE_CONFIG` — writes configuration changes to disk
- `FIRMWARE_RESTART` / `RESTART` — restarts Klipper
- `SHUTDOWN` — shuts down the printer host
- `M112` / `EMERGENCY_STOP` — emergency stop
- any macro of your own that calls one of these

To be asked before every macro runs, turn on **Settings > Safety & Alerts > Confirm before running macros**.

**While a print is preparing, running or paused,** running a macro asks **Run Macro During Print?** first, since it may move the toolhead into the part. Your print's pause, resume and cancel macros don't ask. This applies to the Macros panel and to macro buttons on the Home panel.

**Hiding macros you don't use:**

<!-- Screenshot: macros panel in edit mode, showing checkboxes and the header Save button -->

If your macro list is cluttered with macros you never run, you can hide them from the list:

1. **Press and hold** any macro for about a second to enter edit mode
2. Every macro now shows a **checkbox** on the left, and a **Save** button appears at the top of the panel
   - **Checked** = the macro stays visible in the normal list
   - **Unchecked** = the macro will be hidden
3. System macros (the ones starting with `_`, normally hidden) also show up here unchecked, so you can reveal one if you need it
4. Tap a macro's checkbox to change its state — tapping the row itself no longer runs the macro while you're in edit mode
5. Tap **Save** to apply your changes. Hidden macros disappear from the normal list immediately
6. To leave edit mode without saving, tap **Back** — your checkbox changes are discarded and the list is unchanged

> **Note:** Your hidden-macro choices are saved per printer and stick around across restarts, so switching to a different printer profile shows that printer's own macro list.

---

## Interactive Prompts

Some Klipper macros can ask you questions mid-run — "Which lane should I load?", "Purge complete?", "Tip formed cleanly?" — using Klipper's standard prompt protocol. HelixScreen renders these as a native touchscreen dialog automatically. This is common with multi-material systems like Happy Hare / ERCF, and with custom confirmation macros.

You don't configure anything. Any macro that emits the prompt protocol will pop up a dialog on your screen the moment it runs.

**A prompt dialog shows:**

- A **title** at the top (for example, the name of the operation)
- One or more lines of **explanatory text**
- **Buttons** you tap to answer — each button runs a G-code command and closes the dialog

Buttons are color-coded by the macro author to signal intent:

| Color | Typical meaning |
|-------|-----------------|
| **Blue** (primary) | The main / default action |
| **Green** | A confirming or "go" action |
| **Amber** | Caution — think before tapping |
| **Red** | A stop, cancel, or destructive action |

> **Note:** Colors are chosen by whoever wrote the macro — they're a hint, not a rule. Always read the button label. Macro authors can also specify an exact custom color.

Some macros place a row of **footer buttons** across the bottom of the dialog (often used for "Cancel" or menu navigation). Five or more buttons in one row line up in a grid of two or three columns, and a prompt too long for the screen scrolls its text and buttons while the footer row stays in view. If a prompt is flagged as an error, a red warning icon appears next to the title.

> **Tip:** Tapping any button sends its command straight to the printer and dismisses the dialog. If you're not sure what a button does, check the macro that produced the prompt — HelixScreen simply displays whatever the macro defines.

---

## Probe Management

View and control your Z probe. HelixScreen reads your probe type from the printer's configuration (Cartographer, Beacon, BLTouch, BTT Eddy, Mellow Fly Eddy, Eddy NG, Klicky, or standard probe) and shows type-specific controls. A Voron Tap is configured like any other probe, so it shows as a standard probe.

1. Navigate to **Advanced > Probe Management** (only visible when a probe is detected)
2. View probe type, Z-offset, and sensor readings (coil temperature for Cartographer, sensor temperature for Beacon)
3. Use type-specific buttons (Calibrate, Touch Cal, Scan Cal, Auto-Cal, Deploy/Dock, etc.)
4. Use the buttons every probe has: **Accuracy**, **Z-Offset** and **Bed Mesh**
5. Edit probe configuration values (offsets, samples, speed, tolerance)

For full details, see [Calibration & Tuning — Probe Management](calibration.md#probe-management).

---

## Power Device Control

Control Moonraker power devices from the full power panel or the **Power** widget on the Home panel.

### Power Widget

Add the **Power** widget from the Widget Catalog (see [Edit Mode](home-edit-mode.md)):

1. Tap it the first time to choose a device, or **All Devices** to switch your **Main Power Button** selection together.
2. After that, a tap turns it on or off.
3. To change the device, icon or color, choose **Configure** in Edit Mode.

With no color picked, the tile is red while on and gray while off.

### Full Power Panel

1. Navigate to **Settings > Devices > Power Devices** (hidden when no power devices are detected)
2. Toggle individual devices on/off with switches

**Main Power Button:**

At the top of the power panel, **Main Power Button** lets you choose which devices a Power widget set to **All Devices** controls:

- Selection chips appear for each discovered power device
- Tap chips to include or exclude devices
- Your selection is saved automatically

### Auto-Discovery

HelixScreen automatically discovers power devices from Moonraker when it connects to your printer. On first discovery, all devices are selected for **Main Power Button**. The **Power Devices** row in **Settings > Devices** is hidden when no power devices are available.

### Locking During Prints

A power device can be **locked while a print is running** so you can't accidentally cut power mid-job. This is controlled by Moonraker, not HelixScreen: any device configured with `locked_while_printing` in your `moonraker.conf` is affected.

A locked device behaves as follows **for the whole time a job owns the printer** — starting the moment you tap Start Print. The preparing phase counts too (heating, homing, and leveling before the first layer): the toolhead is already moving then, so cutting power mid-preparation is just as destructive as cutting it mid-print. Printing and paused states are covered as well:

- Its toggle switch is **disabled** — tapping it does nothing
- A **lock icon** appears on the row
- The status text reads **"Locked during print"**

When no job is running, the device unlocks and toggles normally again — that includes canceling during preparation, which unlocks the device without a print ever having started. Devices without `locked_while_printing` are never locked.

---

## Helper Macros

The **ADD-ONS** section offers HelixScreen's helper macros, a file called `helix_macros.cfg` that **Install Helper Macros** puts next to your `printer.cfg` (and `helix_skips.cfg` next to it on printers that need it). The row reads **Update Helper Macros** when a newer version is waiting. There is no remove button: taking the macros out changes your Klipper config in ways only you can check, so it is done by hand.

**Removing the helper macros by hand**

1. Wait until no print is running.
2. In `printer.cfg`, delete the `[include helix_macros.cfg]` line, and `[include helix_skips.cfg]` if it is there. Keep a copy of `printer.cfg` first; HelixScreen's install saved one next to it as `printer.cfg.helixbak-<date>-<time>`, but it is from install time.
3. Search all your config files, `printer.cfg` included, for what depended on the macros. Klipper refuses to start if any of these is left behind:
   - **A section that only changes ours.** Some setups keep settings for one of our macros in `printer.cfg`, for example `[gcode_macro HELIX_CLEAN_NOZZLE]` with only `variable_brush_x: ...` lines. Without ours that section has no `gcode:`, so delete it, or give it a `gcode:` of your own. Check every `[gcode_macro HELIX_...]` and `[gcode_macro _HELIX_...]` section.
   - **`[save_variables]`.** If `helix_macros.cfg` holds it (HelixScreen adds it only to a printer that had none), a tool that stores values through it, such as Happy Hare, fails without it. Move the section into `printer.cfg` first.
   - **Another include of the files**, for example from `moonraker-timelapse`'s setup. Remove the line, or leave the files in place.
4. Delete `helix_macros.cfg` and `helix_skips.cfg` from the config folder, then restart Klipper.
5. If Klipper does not start, put the saved `printer.cfg` back and look at the message Klipper shows.

These stop working without the macros:

- **Clean Nozzle** and **Bed Mesh** slots that fall back to the helper macros when your printer has none of its own.
- **Z Offset by Material**, and **Pressure advance by material**, which use `HELIX_MATERIAL_OFFSET`. The saved values stay in `helix_variables.cfg`.
- The **Auto Bed Mesh**, **Quad gantry level** and **Z tilt** skip tiles on the print setup screen, when they depended on the macros.
- **Layer-mode timelapse**, when the timelapse setup added its include to `helix_macros.cfg`.
- Any macro of yours that calls a `HELIX_` or `_HELIX_` macro, such as `_HELIX_READY` or `_HELIX_PLAN` at the end of `PRINT_START`. Klipper reports an unknown command there, so take those lines out first.

---

## HelixPrint Plugin

When the HelixPrint plugin is installed, **Advanced > HelixPrint Plugin** shows its version and every feature it runs on your printer, each marked **Active**, **Off** or **Unavailable** with the reason. Tap a feature that has a setting to open the page where its switch lives, for example **Settings > Printing** for power-loss recovery. This page only shows status: the switches themselves are on those settings pages. **Install HelixPrint Plugin** and **Uninstall HelixPrint Plugin** are on the Advanced screen too. See [HelixPrint Plugin](helixprint-plugin.md) for what each feature does and how to install the plugin.

---

## Restarting Klipper or Moonraker

The bar at the bottom of the Advanced panel has three restart buttons. Each one asks you to confirm.

- **Restart Klipper** reloads Klipper and its configuration.
- **Firmware Restart** also restarts the printer's control boards.

During a print, the question warns that the print will be lost. When Klipper has already stopped with an error, both act at once, because there is nothing left to interrupt.

**Restart Moonraker** is for when Moonraker is misbehaving, for example when files, history or Spoolman stop updating. HelixScreen reconnects by itself once Moonraker is back, usually within a few seconds. The button is refused while a print is running or paused, and while a Klipper restart is still under way.

---

## Print History

![Print History](../../images/user/advanced-history.png)

HelixScreen keeps a record of your completed, failed, and canceled prints, sourced from Moonraker's job history. Open it from **Advanced > Print History**. You get a dashboard of statistics and trend charts, a searchable and sortable list of past jobs, and per-job details with reprint and delete.

See [Print History](print-history.md) for the full guide.

---

## Notification History

Review past system notifications:

1. Tap the **Notifications** widget on the Home screen. If you have removed that widget, open **Advanced > Notification History** instead; the row appears there only while no Notifications widget is on any home page.
2. Scroll through history
3. Tap **Clear All** to dismiss

**Color coding:**

- Blue: Info
- Green: Success
- Yellow: Warning
- Red: Error

Some notifications can be tapped to act on them, such as an update notice that opens the update dialog.

Warnings that Moonraker reports, such as a problem in its configuration, are listed here too.

### Printer Events

Notifications are what HelixScreen told you. **Printer Events** is what happened to the printer: Klipper shutting down and why, a lost connection to a controller board (MCU), Klipper disconnecting or coming back ready, a firmware restart, a print pausing and what paused it, a filament runout, error messages from the printer, and how each print ended (completed, canceled, or failed and why).

1. Open Notification History, from the **Notifications** widget or **Advanced > Notification History**
2. Tap **Printer Events** at the top
3. The newest event is at the top. Each shows its time and, when a print was running, the file name

A line under the title says where the list comes from:

- **Recorded by the [HelixPrint plugin](helixprint-plugin.md)**: the printer keeps the record itself, so it includes everything that happened while no HelixScreen was connected, and every screen connected to the printer shows the same list.
- **Recorded by this screen while connected**: without the plugin, the screen keeps its own record. When it reconnects, it fills in what it missed from what the printer still remembers (recent errors, how prints ended, and recent shutdowns). Those entries are marked **(recovered)**. Events from a long outage can be missing.

There is nothing to switch on: Printer Events is always recorded.

---

## Timelapse

Record timelapse videos of your prints automatically using the [moonraker-timelapse](https://github.com/mainsail-crew/moonraker-timelapse) plugin. Layer mode, the plugin's default, needs one line added to your slicer before it records anything: [Timelapse](timelapse.md) explains the recording modes, the slicer setup and the warning HelixScreen shows when a file would record no frames.

### Setup

If the timelapse plugin is not installed, HelixScreen detects this and offers a guided **Install Wizard**:

1. Navigate to **Advanced > Setup Timelapse** (in the **ADD-ONS** section)
2. When HelixScreen runs on the same computer as Moonraker, it downloads and links the plugin itself, with no SSH needed. When Moonraker runs on another machine, or HelixScreen cannot tell yet, the screen shows the commands to run over SSH, and you tap **Check Again** afterwards
3. HelixScreen will configure your `moonraker.conf` automatically
   Videos need `ffmpeg` on the printer. If it is missing, the screen tells you the command to install it, and recording still works without it.
4. After installation, the setup row is replaced by timelapse settings and video browser

### Settings

Navigate to **Settings > Printing > Timelapse** to configure:

- **Enable/disable** timelapse recording
- **Recording mode**: Layer (a frame at each layer change, which needs one line in your slicer) or Hyperlapse (a frame on a timer). See [Timelapse](timelapse.md) for the slicer line and what each mode trades
- **Framerate**: 15, 24, 30, or 60 fps
- **Auto-render**: Automatically create videos when prints finish

On a printer with less than 128 MB of memory, making a video can freeze it. HelixScreen
turns **Auto-render** off there once; turn it back on and it stays on. **Render Now**
(below) makes the video when you choose. Frames are cleared when the next print starts.

During a print, **Timelapse** in the print screen's **More** menu turns recording on or off. It gets its own button when it is the only item there.

### Video Browser

Navigate to **Advanced > Timelapse Videos** to browse your recorded timelapses:

- **Thumbnail grid** with responsive card sizing that adapts to your screen
- Each card shows a **video thumbnail**, filename, file size, and date
- **Tap** a card to play the video full screen, right on the printer's display. Tap the video to show the controls: play and pause, a scrub bar to jump anywhere, and replay at the end. Playback needs `ffmpeg` on the device running HelixScreen.
- Without `ffmpeg`, on very small boards (under 512 MB of memory or a single core), or while a print is running, a tap shows a **QR code** instead: scan it with your phone to watch the video there.
- **Long-press** a card to delete it (with confirmation)
- Videos are stored on your printer and managed by the timelapse plugin

### Rendering

When frames have been captured during a print, a **render section** appears above the video grid:

- Shows the number of captured frames, print filename, and capture date
- A **progress bar** appears during rendering with status text
- Tap **Render Now** to manually create a video from captured frames
- When rendering completes, the video list refreshes automatically to show the new video
- A toast notification appears at the start and end of rendering

### Notifications

| Event | Notification |
|-------|-------------|
| Rendering starts | "Rendering timelapse..." |
| Rendering completes | "Timelapse rendered successfully" |
| Rendering fails | "Timelapse render failed" with error details |

---

**Next:** [Beta Features](beta-features.md) | **Prev:** [Print History](print-history.md) | [Back to User Guide](../USER_GUIDE.md)
