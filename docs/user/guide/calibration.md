# Calibration & Tuning

HelixScreen provides built-in tools for the most common Klipper calibration tasks. The [Calibration screen](#the-calibration-screen) gathers them in one place, and a [guided calibration](#guided-calibration) runs the main ones in one sitting.

> **Looking for touchscreen calibration?** See the [Touch Calibration Guide](touch-calibration.md).

## Which One Do I Need?

| What you see or want | Use |
|----------------------|-----|
| First layer too high or too squished | [Z offset](#z-offset-calibration), then the [First-layer coach](#first-layer-coach) |
| First layer good in one spot, bad in another | [Bed screws](#screws-tilt-adjust), then a [Bed mesh](#bed-mesh) |
| Ringing (ripples after sharp corners) | [Input shaper](#input-shaper) |
| Fine, even vertical lines on walls | [Vertical artifact check](#vertical-artifact-check) or [Wall speed](#wall-speed); on some printers [Vertical artifact compensation](#vertical-artifact-compensation) |
| Bulging or thin corners | [Pressure advance](#pressure-advance), or the [test tower](#pressure-advance-tuning-test-tower) |
| Too much or too little plastic with every filament | [Rotation distance](#rotation-distance) |
| Gaps or thin lines only when printing fast | [Max flow](#max-flow) |
| Squares come out as diamonds, or parts are the wrong size | [Skew and shrinkage](#skew-and-shrinkage) |
| A quick check after a change | [Test cube](#test-cube) |
| Temperature swings | [Heaters](#heater-calibration-pid--mpc) |
| CoreXY belts unevenly tensioned | [Belt balance](#belt-balance) |
| Tool changer tools printing shifted | [Tool offsets](#tool-offsets) |
| Stringy or blobby filament tips on unload (AFC) | [Tip forming](#tip-forming) |
| Motor, belt tensioner or cutter setup (K2 on Jacobean's firmware) | [Firmware calibrations](#firmware-calibrations-on-the-creality-k2) |
| Check or edit your probe | [Probe Management](#probe-management) |

[Guided calibration](#guided-calibration) runs Z offset, heaters, bed mesh and input shaper in one go.

Calibrations that move the toolhead check whether your last print may still be on the bed:

- **Most ask first** (bed mesh, screws tilt, Z offset, probe accuracy, leveling, pressure advance, input shaper, belt balance, nozzle offset, vertical artifact check, cold pull). If the print may still be there, HelixScreen asks **Is the bed clear?** Remove the print and tap **Cleared**. When the bed is already known clear, they start straight away.
- **Tool offsets and vertical artifact compensation** always show one confirmation that tells you to clear the bed.

---

## The Calibration Screen

Open **Advanced > Calibration**. The screen has one tile for each calibration your printer can run, in the order they are best run in. A calibration your printer cannot run has no tile: no **Input shaper** without an accelerometer, no **Bed mesh** without a probe or bed mesh setup, no **Tool offsets** on a single-tool printer.

![The Calibration screen: the Guided calibration banner with its Start button, then one tile per calibration with where it stands](../../images/user/calibration-hub.png)

Tap a tile to open that calibration's own screen, described in the sections below.

Each tile also says where that calibration stands:

| The tile says | What it means |
|---------------|---------------|
| **Done** and a date, sometimes with a short value | You ran this calibration and kept its result on that date. The value is a short summary, such as the Z offset or the bed mesh range. Results with one value per axis, belt, screw or tool, such as the input shaper, show the date alone |
| **In config** with a value | Your printer's Klipper configuration already holds a tuned value, from before HelixScreen or from another tool. The Input shaper tile shows its two axes without the **In config** label |
| **Never run · required** | Nothing found, and this printer's profile marks the calibration as required |
| **Never run** | Nothing found, and the calibration is recommended for this printer |
| **Never run · optional** | Nothing found; worth doing, but not needed for good prints |
| **Run when needed** | A calibration to run only when you have a reason to, such as a specific print problem |

A calibration you run from its own tile records its date too, once you save or keep the result. The two Vertical Artifact tiles record no date.

The calibration history lives on the printer, so every screen connected to the same printer sees the same dates.

---

## Guided Calibration

A guided calibration runs several calibrations one after another and saves all their results together at the end. You can keep everything, or throw all of it away and leave the printer exactly as it was.

It can run these four calibrations, where your printer has them:

1. **Z offset**: the nozzle-to-bed distance
2. **Heaters**: PID tuning (or MPC on Kalico, when the heater already uses MPC) for the nozzle, and the bed when you pick it
3. **Bed mesh**: a new mesh in the `default` profile
4. **Input shaper**: both axes, with the accelerometer

The Z offset runs first because it is the one that may need you at the printer. After it, the rest run on their own.

### Starting

Start a guided calibration from either place:

- The **Guided calibration** button at the top of the Calibration screen. It says how many of its calibrations have never run and how long the whole thing takes.
- **Calibrate now** on the setup wizard's last page, **Calibrate your printer**. Setup finishes first, then the guided calibration opens. **Skip for now** finishes setup without calibrating.

![The setup wizard's Calibrate your printer page: the calibrations this printer needs, how long they take, and Calibrate now](../../images/user/wizard-calibration.png)

### Picking the Calibrations

The first page lists the calibrations the guided run offers on your printer, one row each, with its time and what it involves: whether it needs you, uses the paper test, heats or is loud. The right end of each row says what that calibration last measured, or that it never ran.

![Picking the calibrations: Z offset with Warm the bed first on, Heaters marked optional with its Bed option, Bed mesh and Input shaper, all ticked, with the total time and how long you are needed at the bottom](../../images/user/calibration-guided-pick.png)

- Recommended calibrations start ticked. Optional ones start unticked.
- A calibration your printer's profile marks as required stays ticked and cannot be unticked.
- The total time, and how much of it needs you, update as you tick and untick.
- **Heaters** starts unticked when your printer's configuration already has tuning for its heaters (PID values or MPC): working tuning does not need redoing. A heater with no tuning makes it start ticked again, and the printer's profile decides whether it can be unticked.
- The **Heaters** row has a **Bed** option, shown while Heaters is ticked. By default only the nozzle is tuned; tap **Bed** to tune the bed as well, and the row's time grows by the bed's share, which can be most of an hour on a large bed. A bed with no tuning yet is always tuned: the option shows on, with a lock.
- The **Z offset** row has **Warm the bed first**. Tap it to heat the bed before the printer probes, so the offset is measured with the bed expanded the way it is when you print. Tap it again to turn it off.

Tap **Start** when the list is right, or **Skip for now** to close the guided calibration without running anything.

### Before You Start

The next page lists what the picked calibrations need, such as a clear bed, the build plate in place, or a sheet of paper for the paper test. Each line says which calibrations need it. Tick each line once it is done. A line HelixScreen can check by itself, like the accelerometer, is already ticked. The right side says which part of the run needs you and when you can walk away.

![Before you start: three lines still to tick and the accelerometer already detected, with what happens next on the right](../../images/user/calibration-guided-prereqs.png)

The button that starts the run (**Everything's ready**) becomes available when every line is ticked. Going back to the first page and returning clears the ticks, so check them again.

### While It Runs

The running page shows the current calibration, what it is doing, a progress bar, and roughly how long the whole run has left. The list on the left shows each calibration's result as it finishes. It also says what to watch out for: do not touch the nozzle or the bed while the heaters calibrate, keep hands clear while the bed mesh probes, and expect noise during input shaping.

![A guided run in progress: the list of calibrations on the left with their results so far, and the current one's live view on the right](../../images/user/calibration-guided-running.png)

You can leave this screen while the run continues. Open **Guided calibration** again to come back to where it is.

A calibration that fails does not stop the run: the next one starts, and the results say what went wrong.

**The Z offset step.** The run opens the Z offset screen and the printer starts homing and probing straight away: there is no intro page, and no question about whether the bed is clear (you already ticked that). With **Warm the bed first** on, the bed heats first. When the nozzle is in place, do the paper test:

1. Slide the paper back and forth under the nozzle.
2. Tap **Lower nozzle** until the paper just drags lightly. Big steps first, then 0.01 mm. Never force the nozzle into the bed.
3. Tap **Paper drags: done**. The result is kept for the end of the run instead of being saved now, and the screen says so.
4. Tap **Continue** to go back to the run.

![The Z offset step in a guided run: step 1 of 3, the nozzle position, Raise and Lower nozzle, the step sizes, and Paper drags: done](../../images/user/calibration-guided-zoffset.png)

**Skip this step** moves on to the next calibration without a Z offset.

If you tap **Back**, including in the middle of the paper test, the paper test is canceled and HelixScreen asks **Z offset not set**:

![Z offset not set: Stop calibration or Continue](../../images/user/calibration-guided-z-not-set.png)

- **Continue** skips the Z offset and goes on with the other calibrations.
- **Stop calibration** ends the run. Closing the question any other way also stops the run, because the next calibrations heat and move the printer and should only start when you chose them.

On printers whose firmware keeps the Z offset itself (FlashForge with ZMOD, for example), the new offset takes effect and is stored by the firmware as soon as you accept it. **Discard all** puts the old offset back.

**The heaters step.** The nozzle is tuned at 210 °C, then the bed at 60 °C when the run tunes it. The progress line shows which heater is tuning and, for PID, each heating cycle as it finishes.

**Heater calibration on Kalico takes several cycles.** Klipper runs a fixed five heating cycles. Kalico keeps cycling until the last cycles agree closely enough, so it can take more cycles, and each bed cycle can take several minutes. HelixScreen asks Kalico for a looser fit on the bed than on the nozzle, so a bed does not keep cycling for most of an hour. The progress line shows the cycle number, how close the last cycles agree, and what they need to reach, for example "cycle 4, 0.70 (needs 0.15)"; the bar fills as the number comes down.

### Stopping

Tap **Stop calibration** to end the run. HelixScreen asks first.

How much stopping undoes depends on what the printer is doing at that moment:

- If the current calibration has not started measuring yet (the bed mesh is still preheating or homing, the input shaper is homing or checking the accelerometer, or the Z offset screen is waiting for you), it stops without restarting anything, and the heaters the calibration turned on go off. A Z offset paper test in progress is canceled the normal way.
- If the printer is in the middle of a heater, bed mesh or input shaper measurement, the only way to stop it is an emergency stop followed by a firmware restart. That restart also throws away the results of the calibrations that already finished, and the results page says nothing can be saved.

If the printer shuts down or restarts during a run for any other reason, the finished results are lost the same way, and each one is marked **Dropped when the printer restarted**.

### Results: Save or Discard All

When every calibration has ended, or after a stop, tap **See results**. Each calibration shows the value from before the run beside what the run measured, or why it failed, was skipped or was not run. A result with one value per axis, like the input shaper's, shows each axis on its own line.

![Results: each calibration's value before the run and after it, with Discard all and Save and restart Klipper at the bottom](../../images/user/calibration-guided-results.png)

A run saves all of its results or none of them, so there is nothing to tick or untick line by line. The line at the bottom says how many results will be saved and whether Klipper restarts.

- **Save and restart Klipper** writes every result to your printer's configuration with one save. On Kalico the button reads **Save** when the save needs no restart (see below). A calibration that failed partway, for example after tuning the nozzle but not the bed, still saves the part it finished, and its line says what will be saved. The Calibration screen's tiles then show **Done** with today's date.
- **Discard all** throws every result away and leaves your printer's configuration as it was. If a firmware-stored Z offset changed, it is set back first, and its line says what it was restored to. **Discard all** also appears when that Z offset is the only thing to undo, even though nothing else needs saving.
- When there is nothing to save, the button reads **Done** and just closes the run.

If the save fails, the reason is shown and you can try saving again or choose **Discard all**.

**If the printer is unreachable** (disconnected, or Klipper not ready), **See results** and **Done** still work, so you can read the results and close the run. Saving waits until the printer is back.

### What Restarts Klipper

**On Klipper**, saving the configuration always restarts Klipper, so saving the results restarts it once at the end. This is normal and takes a few seconds to a minute. Your new values take effect when it is back.

**On Kalico**, a save can skip the restart when everything it writes is already in effect. The guided run's heater PID values and bed mesh take effect the moment they are measured, and so do input shaper settings when your configuration already has an `[input_shaper]` section. A run of just those saves without a restart. A run that includes a probe Z offset, or MPC heater values, still restarts Klipper, because those only take effect after a restart. The same rule applies to the Save button on the Z offset screen: its confirmation tells you whether Klipper will restart.

**Discard all** restarts Klipper only when there is something to throw away. A restart is how Klipper forgets results that were measured but not saved. If nothing was measured, nothing restarts.

---

## Firmware Calibrations on the Creality K2

On a Creality K2 running [Jacobean's firmware](https://github.com/Jacob10383/k2-plus-custom-firmware), the firmware has its own calibrations. HelixScreen shows a tile for each one your config supports. Other printers do not have these tiles.

| Tile | What it does | What you do |
|------|--------------|-------------|
| **Motor calibration** | Calibrates a motor the firmware reports as uncalibrated (X, Y, and on two-Z-motor machines Z and Z1) | Pick the motor. When asked, move the printhead to the middle and the bed to the bottom by hand |
| **Extruder motor calibration** | Calibrates the extruder motor's encoder and offset | Unload the filament. Turn the printer off and on again when asked |
| **Belt tension** | The printer's tensioners set the belts | Pick **Both belts**, **X belt** or **Y belt** |
| **Cutter position** | Finds the filament cutter | Unload the filament first |
| **Probe scan calibration** | Calibrates the scanning probe against the nozzle's Z zero (printers with PRTouch and Cartographer) | Clear the bed and keep the build plate on |

1. Open **Advanced > Calibration** and tap the tile.
2. Read what it does, pick a variant if there is one, and tap **Start**.
3. Follow each prompt.

**Stop** while a command is running is an emergency stop followed by a firmware restart, so HelixScreen asks first.

**After a power cycle** (extruder motor calibration), HelixScreen remembers where you were. The tile reads **Waiting to continue**. Tap it, then **Continue**.

These calibrations are not part of a guided calibration.

---

## Bed Mesh

![Bed Mesh Panel](../../images/user/controls-bed-mesh.png)

The panel opens on your current mesh, the bed temperature choices and **Probe the bed**. **Profiles** shows your saved meshes.

The **Profiles** view of the Bed Mesh panel has two parts: a 3D visualization of your bed surface on the left, and information cards on the right.

The [Bed Mesh widget](home-panel.md#bed-mesh-widget) shows the active mesh and how flat it is on the home screen, and opens this panel when tapped.

**Visualization (left):**

- **Color gradient**: purple (low) through blue, cyan and yellow to red (high)
- **Touch to rotate** the 3D view
- **Pinch** to zoom in on the spot, **two-finger drag** to move a zoomed view around; pinching all the way out returns to the full view
- When no mesh is loaded, the panel shows a "No mesh loaded" placeholder

**Current Mesh card (right):** shows the active profile name, mesh size (probe-point grid), highest and lowest points, and the overall Z range (variance).

**Probe a new mesh:**

1. Open the Bed Mesh panel. It starts on a page showing the current mesh.
2. Pick the bed temperature: **Cold** (no heat), **PLA**, **PETG** or **ABS / ASA**. HelixScreen also warms the nozzle to 150 °C, except with **Cold** on a printer whose probe never touches the bed with the nozzle, such as one mounted beside it (an X or Y offset). A probe it cannot tell apart counts as touching. A heater already on stays as it is.
3. Tap **Probe the bed**. HelixScreen asks which profile to store the new mesh in. The name starts as `default`, the profile Klipper loads at startup; type another name to keep the new mesh separate.
4. Tap **Start** to probe. When probing finishes, HelixScreen asks whether to save the printer configuration so the mesh survives a restart.

**Profiles** opens the list of saved meshes, where **Probe** in the header starts a new one.

If you keep a [mesh per material](z-offset-by-material.md#stored-meshes-per-material), HelixScreen may first ask to save the new mesh for that material too.

The visualization mode (3D, 2D, or Auto) can be changed in **Settings > Appearance > Bed Mesh Render**.

### Profile Management

The **Profiles** card on the right lists your saved mesh profiles. Each row shows the profile name and its Z range, with action icons on the right:

| Icon | Appears on | What It Does |
|------|-----------|--------------|
| **Load** (up arrow) | Inactive profiles | Loads that saved mesh, making it the active profile |
| **Rename** (pencil) | The active profile | Opens the rename dialog (see below) |
| **Delete** (trash) | Every profile | Removes that saved profile |

Tapping a row (or its Load icon) loads that profile.

**Renaming a profile:**

1. Tap the **pencil** icon on the active profile
2. The rename dialog shows the current name and a field for the new name
3. Enter a new profile name and tap **Rename**. Klipper reserves `default` for new calibrations, so a profile cannot be renamed to it.

**After renaming or deleting**, HelixScreen asks **"Save changes to persist them across restarts?"** Profile changes only live in memory until saved:

- Tap **Save** to write the change to your printer's saved configuration. This persists the change across restarts but **restarts Klipper**.
- Tap **Don't Save** to keep the change for the current session only — it will be lost when the printer reboots.

---

## Screws Tilt Adjust

![Screws Tilt Panel](../../images/user/advanced-screws.png)

Assisted manual bed leveling:

1. Navigate to **Advanced > Calibration > Bed screws**. On a Snapmaker U1, take the build plate off first
2. Tap **Probe the screws**. The printer homes, then probes every bed screw position. It homes Z again before every probe, Re-probe included, because turning a screw moves the bed under a Z position that still reads as homed. X and Y are homed again unless the printer is already homed and its configuration says where Z homes (`safe_z_home` or `homing_override`)
3. Read each screw's instruction, e.g. "Tighten 1/4 turn" or "Loosen 1/8 turn"
4. Turn the screws, tap **Re-probe**, and repeat until the bed reads level

When the other screws already agree with each other, the screen also offers **Or instead of turning the others**: one turn of a single screw that does the same job.

**Which way to turn:**

- **Tighten or Loosen** comes from the probed heights: a corner higher than the reference screw tightens down to it, a lower one loosens up to it. This is true of any spring-mounted bed, whatever thread your screws use
- **The arrow** on each screw is Klipper's own clockwise or counterclockwise direction, the same one the console prints (`adjust CW 00:15`). The legend above the list says which arrow is which

**The bed diagram** is shaded by height across the bed, using the same colors as the bed mesh view: red is high, purple is low. A twisted bed shows as a saddle. The line under it gives how far apart the highest and lowest corners are.

**Screw colors:**

- **Green**: Level (within tolerance), or the reference screw
- **Highlighted**: The screw furthest off; start with this one
- **Yellow**: Minor adjustment needed
- **Red**: Significant adjustment needed

### Sharing the Results

Next to **Done** and **Re-probe** in the results view, a **share button** (QR icon) opens a card with every screw's name, probed height, and adjustment spelled out, plus a QR code alongside. The QR encodes exactly the same results as plain text — scan it with any phone camera and the numbers appear there, ready to paste into your notes or a forum post. A printer has no clipboard to copy from, so the QR is how the values leave the screen.

The reference screw is labeled **base** (it is the one everything else is measured against), and a screw needing no adjustment shows `--`.

---

## Input Shaper

![Input Shaper results: the X axis chart with its legend and the shaper chips](../../images/user/advanced-shaper.png)

Tune vibration compensation for smoother, faster prints:

1. Navigate to **Advanced > Calibration > Input shaper**
2. **Now** shows the shaper for each axis in your configuration, and whether an accelerometer is ready
3. Choose **Both axes**, **X only** or **Y only**
4. Tap **Measure resonances**. **Help** explains the screen
5. While the printer sweeps, a compact header shows a progress bar and the **Stop** button, and below it a chart draws the measured vibration live (see [The live chart](#the-live-chart) below). The sweep covers the frequency range your printer's own resonance-tester config specifies. Once the sweep finishes, the progress bar gives way to a spinner with an "Analyzing data... Ns" counter while the printer's host crunches the samples, and the chart stays on screen with the full curve. On slower printers the analysis alone can take a few minutes per axis
   **Stop** (the red button with an octagon icon) ends a running test. It is an emergency stop followed by a firmware restart, because the printer cannot cancel a resonance test partway through. Use it only when something is wrong.
6. View the **frequency response chart**; tap a shaper's chip to select it - the chart highlights what that shaper would leave behind
7. Review the **comparison table**: each shaper's peak frequency, remaining vibration, maximum acceleration and smoothing (lower keeps more detail; `-` when the firmware reports none). The starred row is the firmware's own pick
8. Check the lines under the table: the shaper active **Before** the run and the one **After** it, each with its name, frequency and the vibration it leaves on today's measurement, so lower is better. The percentages are missing when there is no chart data or HelixScreen cannot model the old shaper type
9. Tap **Save**. It writes your selected shaper for each axis to the Klipper config and applies it at once, without restarting. If the config had no input shaper section yet, Klipper restarts once to load it. Where the printer's firmware manages its own configuration there is no **Save**: the screen tells you to set the values there.

On a printer with less than 200 MB of memory the screen warns you before the sweep, and with less than 64 MB free it refuses to start.

**Sovol M1D:** its heads ride separate carriages, so the tile runs the printer's own routine instead. It tests each head with its own accelerometer, saves the result and restarts Klipper. Guided calibration leaves input shaper out on this printer.

![Mid-sweep: the compact header shows progress and Stop, and the live chart draws the vibration as the frequencies climb (step 5)](../../images/screenshot-shaper-sweep.png)
![After the sweep: the header counts analysis seconds while the finished live chart stays on screen (step 5)](../../images/screenshot-shaper-analysis.png)
![The before and after lines under the comparison table (step 8)](../../images/screenshot-shaper-delta.png)

**Chart features:**
- The chart plots **relative vibration** (see the caption above each chart): lower is less residual vibration
- The legend keys all three curve kinds: **Measured (shaper off)** is the raw vibration your printer produced during the test, the shaper chips show the vibration each shaper would leave behind, and **Previous** shows what your old setting would have left behind (only shown when a previous setting existed)
- The shaper chips act as a selector, not a stack of switches: one shaper per axis is selected, the selected chip is what **Save** writes, and tapping the selected chip again keeps it selected
- Platform-adaptive: full interactive charts on desktop, simplified on embedded hardware
- Per-axis results shown independently
- The chart needs HelixScreen running on the printer's own computer, because Klipper saves the measured curve there. On a phone, tablet or separate Pi, a line in the chart's place says so, and the recommendation and comparison table still appear

### The live chart

While a test runs, the Input Shaper screen draws the axis's response as the accelerometer measures it, so you can watch the peaks appear instead of waiting minutes for a result. When the test finishes, Klipper's own analysis replaces the live curve. The live curve is only a preview: the recommended shaper, the comparison table and everything you save come from Klipper's analysis.

The live chart needs HelixScreen to reach Klipper's accelerometer stream, which works when HelixScreen runs on the printer's own computer. Without it, or on the smallest screens (480x272), the test shows the progress bar alone and the results arrive as usual.

> **Creality K1/K2 note:** some Creality firmware versions overwrite the saved X-axis result with the Y-axis values when you calibrate both axes. HelixScreen detects this and shows a warning on the X results card. The X values it measured were correct, but the printer's saved config discards them. (On a Y-only run the warning appears on the Y card instead, since there is no X card to carry it.) Run **X only** again and save if you want the measured X values kept.

![Input Shaper Results](../../images/screenshot-shaper-results.png)

> **Requirement:** Accelerometer must be configured in Klipper for measurements. If no accelerometer is detected, the pre-flight check will show a warning.

---

## Probe Management

View and control your Z probe from **Advanced > Probe Management**. HelixScreen auto-detects your probe type and shows the appropriate controls.

**Supported probe types:**

| Probe | Detected As | Type-Specific Controls |
|-------|-------------|----------------------|
| **Cartographer** | Cartographer | Scan Cal, Touch Cal |
| **Beacon** | Beacon | Calibrate, Auto Cal |
| **BTT Eddy / Mellow Fly Eddy** | Eddy Current | Calibrate, Drive Cal |
| **Eddy NG** add-on | Eddy NG | None: the panel names the console command |
| **BLTouch** | BLTouch | Deploy, Stow, Reset, Self-Test |
| **Klicky** | Klicky | Deploy, Dock |
| **Standard probe** (including Voron Tap) | Probe | — |

A Voron Tap, on one toolhead or on a tool changer such as StealthChanger, is configured like any other probe, so HelixScreen cannot tell it apart. Calibrate it as a standard probe.

**Universal actions** (all probe types):

| Button | What It Does |
|--------|--------------|
| **Accuracy** | Runs `PROBE_ACCURACY` to check probe repeatability (not offered for Eddy NG where the printer lacks the command, as on Kalico) |
| **Z-Offset** | Opens the interactive Z-offset calibration panel |
| **Bed Mesh** | Opens the bed mesh calibration panel |

**Configuration:** Tap any config row (X/Y offset, samples, speed, retract distance, tolerance) to edit probe settings directly — changes are saved to your Klipper config and Klipper restarts.

---

## Z-Offset Calibration

![Z-Offset Panel](../../images/user/advanced-zoffset.png)

Interactive panel for dialing in your Z-offset when not printing. The [Z Offset guide](z-offset.md) covers every probe type, what Save does, and the gotchas. Works with all probe types — Cartographer, Beacon, BLTouch, eddy current probes, and standard probes.

1. Navigate to **Advanced > Calibration > Z offset**, or tap **Z-Offset** in Probe Management
2. Optionally enable **Warm Bed** to heat the bed before calibrating (accounts for thermal expansion)
3. Tap **Start Calibration**. The printer homes and begins the calibration sequence
4. Use **Raise nozzle** and **Lower nozzle** until a sheet of paper drags slightly. Pick the step size below the buttons
5. Tap **Paper drags: done** when satisfied, or **Abort** to cancel
6. On a printer with a probe or Z endstop, a result page follows. See [The result page](#the-result-page) below: nothing is saved until you choose **Save to Config**

On printers whose firmware keeps the Z-offset itself (FlashForge with ZMOD, for example) there is no result page: HelixScreen applies the offset and the firmware stores it. On the Snapmaker U1 nothing stores it: the firmware re-applies each head's own stored offset whenever that head is picked up, so the result lasts only until the next tool change. With **Save Z-Offset Buttons** off in [Settings > Printing > Motion](motion.md#motion-settings), HelixScreen sends nothing to save: Klipper holds the offset until the next config save, and the completion screen says so.

HelixScreen picks the right calibration command for your setup (`PROBE_CALIBRATE`, `Z_ENDSTOP_CALIBRATE`, or `SET_GCODE_OFFSET`) based on your printer's detected probe configuration.

> **Optional macro `_ZOFFSET_CAL_PREPARE`:** on printers that keep the offset with `SET_GCODE_OFFSET`, HelixScreen runs this macro, if you define it, after moving over the plate center and before lowering to Z0.1. Use it if Z=0 after homing is not at the bed, for example to load a bed mesh. The macro must not move X or Y or set the G-code offset itself.

> **Quick access:** A **Z Calibration** button is also available on the Controls panel for one-tap access.

> **No Z offset to calibrate?** Some printers set the nozzle height themselves on every home and print, by touching the bed with the nozzle. That covers the Creality K1 and K2 pressure sensors (PRTouch), a Cartographer once its touch calibration has run, and a Beacon set to `home_method: contact`. HelixScreen then hides the **Z offset** tile and the guided run leaves it out. To adjust the first layer, use the Z offset in [Print Tune](printing.md#print-tune-overlay) while a print runs. A Cartographer or Beacon used only as a scanner keeps the paper test.

> **In a guided calibration**, **Paper drags: done** keeps the offset for the run's single save instead of saving it straight away. See [The Z offset step](#while-it-runs).

> **Tool changer?** Some printers can also measure Z automatically for every tool, including the reference one, as part of [automatic Tool Offsets calibration](#tool-offsets) — on those, this paper-test flow is hidden. Most tool changers only measure the *other* tools' offsets relative to the reference tool, so the paper test stays available to set the reference tool's own Z.

---

## Tool Offsets

> Added in 1.1.

![Tool Offsets Panel](../../images/user/advanced-tool-offsets.png)

For tool-changer printers that can measure their own tool positions: one tap calibrates every tool's X, Y, and Z offset in a single automated pass, instead of adjusting each tool by hand.

### Requirements

This screen only appears on a tool changer whose firmware exposes the calibration macro. If your printer doesn't have it, use the regular [Z-Offset Calibration](#z-offset-calibration) flow instead — it still works per-tool.

On a Snapmaker U1, the same **Tool Offsets** entry runs the printer's own guided calibration instead of the screen below: see [Toolhead Offset Calibration](filament.md#toolhead-offset-calibration).

Every tool your printer reports gets its own row, however many there are:

![Tool Offsets Panel with many tools](../../images/user/advanced-tool-offsets-many-tools.png)

A tool that has never been calibrated shows `--` on each axis instead of a number, so it's never mistaken for a tool that measured exactly zero.

### Running a Calibration

1. Navigate to **Advanced > Calibration** and tap the **Tool offsets** tile (it appears only on a printer with more than one tool), or tap **Tool Offsets** on the Controls panel:

   ![Tool Offsets button on the Controls panel](../../images/user/controls-tool-offsets.png)

2. Clean every nozzle first — the confirmation dialog reminds you:

   ![Tool Offsets confirmation dialog](../../images/user/advanced-tool-offsets-confirm.png)

3. Tap **Calibrate All Tools**, then confirm. The printer measures each tool in turn against its sensor; the row for whichever tool is currently being probed gets a highlighted border so it's clear which one is changing, while the rest keep showing their last known values

![Tool Offsets mid-run: the tool being probed has a highlighted border, and the red Stop button ends the run](../../images/user/advanced-tool-offsets-running.png)

4. When the status line reads **Calibration complete**, tap **Save Offsets** to write the results to your Klipper config (this briefly restarts Klipper, same as any other offset save)

![Tool Offsets Panel after a completed run](../../images/user/advanced-tool-offsets-complete.png)

5. If the run fails partway through, the status line explains why and the run stops there — clean the affected tool's nozzle and try again

Tapping **Stop** during a run performs an emergency stop, since the calibration macro can't be paused partway through, only canceled outright.

### Nozzle Offset button

On a printer with more than one tool, the **Calibration & Tools** card on the Controls panel can also carry a **Nozzle Offset** button. It runs a Klipper macro of your choice, for example one that measures how far one nozzle sits from another. The button stays hidden until you pick the macro under **Settings > Printing > Nozzle offset calibration** (see [Nozzle offset calibration](settings/printing.md#nozzle-offset-calibration)). Tapping it starts the macro, the toolhead moves, and the button is unavailable while another operation runs.

### FlashForge Creator 5 and 5 Pro (Reforge)

On Reforge, the Tool Offsets screen above runs Reforge's own `CALIBRATE_TOOL_OFFSETS`. The confirmation shows Reforge's instruction to remove the build plate first. It measures the station, then every head in turn at 200 °C. When it finishes, **Save offsets** writes the measured results to your Klipper config with `SAVE_CONFIG`, which briefly restarts Klipper.

Reforge derives each head's offsets from its measurements, so HelixScreen doesn't adjust them one tool at a time. While printing, the Z-offset buttons move the machine-wide offset, the same as on a single-head printer. This has not been tested on a printer yet.

### FlashForge Creator 5 Pro (Z-Mod)

On a Creator 5 Pro running Z-Mod, the printer runs its own tool offset calibration, and the Tool Offsets screen above does not open. Instead:

1. Navigate to **Advanced > Calibration > Tool offsets**, or tap **Tool Offsets** on the Controls panel.
2. HelixScreen asks **Calibrate which tools?** with every tool ticked. Untick any tool you want to leave as it is, then tap **Calibrate**.
3. The printer shows its own dialog, **CALIBRATE EXTRUDERS**, asking you to remove the build plate first. It lists each tool as `T0=1` (measured) or `T0=0` (skipped), counting from `T0`, so `T0` is Tool 1 and `T3` is Tool 4.
4. Remove the build plate, then tap **OK** to start, or **Cancel** to back out.

The printer measures the chosen tools and keeps the results itself; a tool left out keeps its previous offsets. HelixScreen shows each step of the run as a notification, and when the run finishes it shows every tool's offset from the first tool in X, Y and Z. The first tool is marked *(reference)*, and a tool that was left out is marked *(previous measurement)*: its numbers are the offsets it keeps from an earlier run. The entry appears only when Z-Mod's `CALIBRATE_EXTRUDERS` macro is present, and it is refused while a print is running.

### WonderMaker ZR Ultra and ZR Ultra-S

> Added in 1.2.

On a ZR whose config has the `ZR_CALIBRATE_TOOL_OFFSETS` macro from [wondermaker-zr-ultra-s-fixes](https://github.com/GHswitt/wondermaker-zr-ultra-s-fixes), the printer runs its own tool offset calibration, and the Tool Offsets screen above does not open. Instead:

1. Navigate to **Advanced > Calibration > Tool offsets**, or tap **Tool Offsets** on the Controls panel.
2. The printer shows its own dialog, **Tool offsets**. Clear the bed, then tap **Start**, or **Cancel** to back out.
3. The printer homes, heats each nozzle to 200 °C, wipes it, and measures it on the bed and the sensor post. This takes about 20 minutes.
4. A second dialog lists the new X, Y and Z offsets of every tool from T0, with the change from the saved ones in brackets. Tap **Save** to keep them, or **Discard** to leave the saved offsets as they are.

If the measurement stops with an error, the saved offsets stay unchanged. The printer's stock calibration macros do not bring up this entry.

### VRTX

> Added in 1.2.

On a printer running [VRTX](https://github.com/Slimohan/VRTX) (a tool changer whose config provides the `VRTX_CALIBRATE` macro), the **Tool offsets** tile and the Controls panel button open the Tool Offsets screen above and run `VRTX_CALIBRATE`, which measures every tool.

- **Home the printer first.** VRTX needs X, Y and Z homed and no print running. HelixScreen checks both before it asks you to confirm: it tells you to home the printer, or that tool offsets cannot be calibrated during a print.
- **VRTX saves the results itself.** When the run finishes, the status line reads **Calibration complete - the printer saved the offsets**. There is nothing left to save, so unlike other tool changers HelixScreen does not ask you to **Save offsets** or restart Klipper.
- **A refused run fails and saves nothing.** When VRTX declines to run, it says why in the console and does nothing. HelixScreen shows **Calibration failed** with VRTX's own reason, and no offsets change.
- **Tools mount through `T0`, `T1` and so on.** When you pick up a tool from HelixScreen (the **Mount** button, a tap on a lane), it sends VRTX's own `T<n>` command for that tool instead of selecting the tool directly, so VRTX's offsets, standby handling and its guard after a failed change all apply. Unmounting still uses `UNSELECT_TOOL`.

![Tool Offsets after a VRTX run: the status line reads Calibration complete, and only Calibrate All Tools is offered](../../images/user/advanced-tool-offsets-vrtx.png)

---

## Vertical Artifact Compensation

Some printers can tune their X and Y motors to remove the fine, evenly spaced vertical lines a motor's own vibration leaves on walls printed at constant speed. This is different from [Input Shaper](#input-shaper), which removes ringing after corners.

### Requirements

The **Vertical artifact compensation** tile appears only on printers whose firmware provides this calibration:

- **FlashForge Creator 5 / 5 Pro running Z-Mod**: uses Z-Mod's `CALIBRATE_VFA` macro and runs with one head you choose.
- **FlashForge printers on their stock Klipper with the motor resonance tester** (the `[stepper_resonance_tester]` section FlashForge ships in `printer.vibration.cfg`): calibrates the whole machine at once.
- **FlashForge Creator 5 on OpenCreator firmware**: uses its `VFA_COMPENSATION` macro.
- **Snapmaker U1 on firmware 2.2.0 or later**: runs the stock screen's **Motor Vibration Compensation** calibration. It takes about 8 minutes, uses toolhead 1 and turns the compensation on when it finishes.

The printer measures with its own built-in accelerometer; you do not need to add one.

### Running It

1. Make sure no print is running.
2. Navigate to **Advanced > Calibration > Vertical artifact compensation**.
3. On a Creator 5 with several heads, choose the **Tool** to run it with, then tap **Start**. Otherwise, confirm the dialog.
4. If the printer is not homed, it homes first. It then measures its X and Y motors.
5. When it finishes, the printer saves the result. On FlashForge printers it then restarts Klipper, and the screen briefly shows the printer reconnecting; this is expected. The Snapmaker U1 needs no restart.

On most Snapmaker U1 printers, once the calibration has run, tapping the tile opens a dialog instead: the **Compensation** switch turns it on or off (the printer keeps the setting), and **Calibrate again** runs the calibration again. Some U1 boards have no switch, and the tile runs the calibration again.

On printers without the calibration, the tile never appears.

Afterwards, run the **Vertical Artifact Check** below to see how much the compensation helped.

---

## Vertical Artifact Check

The check finds the print speeds at which your printer's X and Y motors shake it hardest. Each motor's pull wobbles slightly as it turns. At the speed where that wobble matches a natural shake of the frame or toolhead, walls printed at that speed show fine, evenly spaced vertical lines. The cure on most printers is simple: keep your outer walls away from those speeds.

### Requirements

The **Vertical artifact check** tile appears when the printer has an accelerometer (the same one Input Shaper uses), is a CoreXY or Cartesian (bed-slinger) printer, and HelixScreen runs on the printer's own screen. On a bed-slinger the Y motor is measured only if an accelerometer is configured for the bed (`accel_chip_y` in `[resonance_tester]`).

### Running It

1. Make sure no print is running and the bed is clear.
2. Navigate to **Advanced > Calibration > Vertical artifact check**.
3. Tap **Start**. If the last print may still be on the bed, remove it and tap **Cleared** when asked.
4. The printer homes if it needs to, lifts the nozzle and runs the toolhead back and forth at speeds from 20 to 300 mm/s (less if your printer's top speed is lower), one motor at a time. It is loud. The screen says how long it takes, and the chart fills in as each speed is measured.

### Reading the Results

The chart shows how hard each motor shakes at each speed, for its three kinds of wobble (1x, 2x and 4x). Shaded stretches are the speeds to avoid, and the list under the chart names each one, for example "77-97 mm/s: the 2x ripple meets a 216 Hz resonance". Switch between **X motor** and **Y motor** at the top.

Set your slicer's outer wall speed outside those stretches:

| Slicer | Setting |
|--------|---------|
| OrcaSlicer, Bambu Studio | Speed > **Outer wall** |
| PrusaSlicer, SuperSlicer | Speed > **External perimeters** |

Walls along X or Y print at the speed you set. Angled walls turn one motor faster and the other slower, so they can still meet a shaky speed.

HelixScreen remembers the last result. When you start a print whose outer walls land in a shaky stretch, it warns you before the print starts and suggests a speed just below and just above. You can start the print anyway.

Some accelerometers sample slowly. If yours does, the results say how high it can measure, and faster wobbles are not shown.

### Printers with Motor Compensation

Where the printer's motor compensation can be switched on and off (FlashForge printers with **Vertical Artifact Compensation**, and a calibrated Snapmaker U1), the check runs twice: once with the compensation off and once with it on. Faint lines on the chart are without it, bright lines with it, and the results say how much each wobble dropped. On stock FlashForge firmware the compensation uses the printer's factory settings, and the results say so.


---

## Tip Forming

When a filament system unloads without a cutter, it forms the end of the filament into a tip before pulling it back: a quick pull out of the hot zone, then a few short strokes up and down in the cool part of the hotend. A clean, tapered tip slides back through the lane and into the next load. A fat, stringy or blobby one can jam at a splitter or hub. The best settings depend on your hotend and filament, and the defaults are written for other hotends, so Tip Forming helps you tune them by looking at the tip.

### Requirements

The **Tip forming** tile appears with AFC (Box Turtle, ACE and the other AFC units). **Start** works only when AFC forms tips with its own routine (`form_tip_cmd: AFC`). With a custom tip forming macro, or when unloads cut the filament, the screen says why it cannot run.

### Setup

1. Make sure no print is running.
2. Navigate to **Advanced > Calibration > Tip forming**.
3. Pick the lane with the arrows. AFC heats it to the temperature it uses for that lane's filament, shown below the lane.
4. Pick your hotend: **TZ V6 2.0**, or **Measure your own** and enter three measurements in 0.5 mm steps: nozzle tip to the top of the heater block, top of the heater block to the top of the heatsink, and the heatsink's height.
5. The drawing shows your hotend to scale, with the blue band where the cooling strokes run. It belongs inside the heatsink. The card beside it shows the suggested values.

### Running a Pass

Tap **Start**. The next screen lists everything the pass will do: unload another lane first if one is in the toolhead (with its own tip settings), heat the nozzle, load the lane, form the tip and unload, and eject the filament back out of the unit. The toolhead may home and park. Tap **Run the pass** to go ahead, and keep your hands clear until the filament is out.

### Judging the Tip

Pull the filament out of the unit if it is not out already and look at its end, then tap the picture it matches:

| Tip | What it means | What the next pass changes |
|-----|---------------|----------------------------|
| **Clean taper** | Good | Nothing. Save these values |
| **Long hair** | The filament was pulled out while still soft | Turns on a skinny dip, which pushes the tip briefly back into the hot zone to melt the hair off |
| **Fat and ribbed** | The cooling strokes run too low, or too much was pushed in first | Less ramming, or the cooling band 2 mm higher |
| **Blob** | The tip was still molten | Two more cooling strokes, and a cooler cool-down |

Cut the formed end off, then push the filament back into its lane so the unit loads it again; the next pass needs it there. The result screen marks the changed values. Tap **Try again** to run a pass with them, or **Save** to keep the values the last pass ran.

### Saving

**Save** writes the values to the `[AFC_form_tip]` section of `AFC.cfg`, and AFC uses them from the next unload with no restart. If tip forming is turned off in AFC, HelixScreen asks whether to turn it on too. If `AFC.cfg` has no `[AFC_form_tip]` section, HelixScreen shows the lines to add by hand.

Leaving without saving puts AFC's own values back. If you leave while the filament is moving, that happens once the move ends.
---

## Rotation Distance

Rotation distance tells Klipper how much filament the extruder moves for each turn. When it is off, every print gets too much or too little plastic. This calibration measures it with a caliper. Run it when you build a printer, change the extruder or its gears, or see over- or under-extrusion on every filament.

### What You Need

- A caliper. A ruler is too coarse: being 1 mm off is already 1%
- A marker
- A loose piece of filament you can feed by hand, about 60 cm, enough for two runs. If a filament system has a lane loaded, unload it first

The **Rotation distance** tile appears when your Klipper configuration sets a rotation distance for the extruder.

### Measuring

1. Navigate to **Advanced > Calibration > Rotation distance**.
2. Pick the filament and tap **Start**. The nozzle heats.
3. Push the filament in by hand. Tap **Load 25 mm** until plastic comes out of the nozzle.
4. Pick a fixed point where the filament goes in, such as the inlet, the collet or the end of the Bowden tube. Mark the filament about 120 mm from it.
5. Measure from that point to the mark, tap **Enter distance to mark** and type what the caliper shows. It does not have to be exactly 120.
6. Tap **Extrude 100 mm**. The printer feeds it slowly, which takes just under two minutes, and the drawing follows the mark. A mark closer than 110 mm feeds less, down to 50 mm, which is less exact. Do not touch the filament.
7. Measure from the same point to the mark again, tap **Enter remaining distance** and type it. If the mark disappeared into the extruder, tap **The mark went in**.

The nozzle turns off as soon as the filament has been fed, or when you tap **Stop** or go back.

### The Result

The drawing shows where the mark stopped and where it should have stopped, with the gap in red. The gap is drawn larger than it is.

| It says | What to do |
|---------|------------|
| **Already accurate** | Nothing. The difference is smaller than a caliper can tell |
| **Extrudes 1.8% too little** (or too much) | Tap **Save**, or **Run again** first to see whether the result repeats. A save takes effect right away and stays after a restart. On an older Klipper it takes effect at the next Klipper restart, and the screen says so |
| **Far off: check both distances** | Check the two numbers you typed first. If they are right, the gear ratio in your configuration probably belongs to another extruder. Tap **Fix the gears** and pick your extruder. This restarts Klipper. Then run it again to check it. If your extruder is not listed, tap **None of these** and run it again. When the second run agrees with the first, **Save anyway** appears. It saves the new rotation distance and leaves the gear ratio alone |
| **The filament hardly moved** | Check that the extruder grips the filament, the nozzle is not clogged, and the motor turns the right way |
| **Far too much came out** | Tap **Run again**. The next try feeds only 20 mm |

Typed a wrong number? Tap **First distance** or **Remaining** to correct it. There is no need to extrude again.

After you save, check the flow ratios in your slicer. They were tuned with the old value.

---

## Skew and Shrinkage

> Added in 1.2.

A printer whose X and Y are not square makes parts that lean: a square comes out as a slight diamond. This calibration prints a flat ring, walks you through measuring it with a caliper, and corrects the lean in every later print. The same readings show how much your filament shrinks.

### What You Need

- A caliper that reads to 0.01 mm and opens to about 140 mm. The smaller ring needs about 120 mm
- A 0.4 or 0.6 mm nozzle and 1.75 mm filament
- A clear bed at least as large as the ring and its tabs, and about an hour and a half for the print

The tile appears when one of the two rings, 112 mm or 92 mm, fits your bed.

### Printing the Ring

1. Navigate to **Advanced > Calibration > Skew and shrinkage**.
2. Pick the filament. With a filament system you can pick a second color for the letters and dots, which makes them easier to read. **Flow** works as on the [test cube](#test-cube) screen.
3. Tap **Print the ring**. The screen comes back when the print ends.
4. Let the ring cool, then take it off. The side with the letter **F** is the front.

Already have a ring? Tap **I have a ring** and pick its size, which is printed beside the **F**.

### Measuring

There are eight places to measure: four outside, then four inside. The drawing shows where the caliper goes, and the dots on the ring tell you which side you are on.

![Measuring the ring: the drawing with the caliper in place, and the two readings to enter](../../images/user/skew-ring-measure.png)

- **Outside:** drop each jaw into the slot between the tabs, and rest the beam on the two tall posts
- **Inside:** turn the caliper over, drop each small jaw into its slot, and rest the beam on the two low bars
- Take two readings at each place, and lift the caliper off between them. When they differ by more than 0.10 mm, the screen asks for a third
- When one direction does not match the others, the screen asks for it again. Look for a string or a blob there first

Your readings are kept if you leave the screen or the printer restarts. Tap **Continue measuring** to go on.

### The Result

| It shows | What it means |
|----------|---------------|
| **Skew** | How far the back leans over 100 mm, and to which side. A skew smaller than the measuring error is not offered for saving |
| **OrcaSlicer filament shrinkage** | The value for your filament's **Shrinkage (XY)** setting in OrcaSlicer. HelixScreen does not change it for you. See [Before You Correct for Shrinkage](#before-you-correct-for-shrinkage) |
| **Wall offset** | Outsides print large and insides small, or the other way round. This comes from flow, not from skew |

Z is not measured.

### Before You Correct for Shrinkage

Check the model you are about to print. **Shrinkage (XY)** scales every part you slice with that filament profile.

- **Models that already allow for shrinkage**: leave the setting at 100%, or the parts come out too large. Voron parts are made this way, for ABS and ASA.
- **Models drawn at their exact size**: use the measured value when the fit matters.
- **Not sure?** Read the model's print instructions, or print one small part and test the fit.

If you print both kinds, keep two filament profiles in your slicer, one with the correction and one without.

### Saving the Skew

Tap **Save skew**. The screen lists every change to your Klipper configuration before it makes one, then restarts Klipper once. It adds:

- the measured skew, as a profile named `helixscreen`
- one line in your start macro that turns the correction on
- one line each in your end and cancel macros that turns it off

When a macro cannot be changed from the screen, it shows the lines to add yourself. This happens with a cancel macro that comes with Mainsail or Fluidd, because that file is read-only. To undo it all, tap **Remove** on the first page.

**On COSMOS (Elegoo Centauri Carbon)** the firmware's own macros turn the correction on and off, using a profile named `my_skew_profile`. Saving there writes only that profile and changes no macro. It replaces the skew in a `my_skew_profile` you made yourself, and **Remove** sets that one to zero. Saving is not offered there together with AFC.

**With a filament system**, saving is only offered where its cutter and waste moves are known to work with skew correction. Otherwise you still get the measurements, but nothing is saved.

If the screen says there is a lot of skew, square the gantry first and measure again. Correction is for what is left after that.

---

## Test Cube

> Added in 1.2.

Prints a 25 mm cube with your printer's own start macro and temperatures. Use it to check sizes and print quality, or as a first print after a change. It changes no settings.

### What You Need

- A 0.2, 0.4, 0.6 or 0.8 mm nozzle
- 1.75 mm filament and a clear bed

### Printing the Cube

1. Open **Advanced > Calibration** and tap **Test cube**.
2. Pick the filament. The screen shows the time and how much filament it takes.
3. Check **Flow**. It starts at the usual value for the material. If your slicer profile for this filament has its own flow ratio, tap **-** or **+** to match it. HelixScreen remembers it for that material (ABS and ASA share one value) and uses it for every test print.
4. Tap **Print the cube**. The question names the start and end macros it uses, or says that HelixScreen homes and heats by itself.
5. Clear the bed and tap **Start**.

To print it with your own profile instead, tap **Slice it yourself** and scan the code for the [cube's STL file](../../images/user/test-cube.stl) (0.8 MB).

If the screen says a macro needs a value, give that parameter a default in your start or end macro.

### Reading the Cube

- **X, Y and Z**: let the cube cool, then measure each direction with a caliper. The cube is drawn at 25.00 mm. Filament shrinks as it cools, so ABS and ASA usually come out 0.1 to 0.2 mm short.
- **Sharp edge to the left of the name**: shows [pressure advance](#pressure-advance). A bulge at the edge means the value is too low, and a rounded or thin edge means it is too high. The sharp edge at the back is where each layer starts, so expect a line there.
- **Marks on the Z side**: they sit 5, 10, 15 and 20 mm above the bed. Use them to tell at what height a flaw starts.
- **X or Y off by the same amount**: usually shrinkage or too much filament. Lower **Flow** if the top or the first layers look overfilled. [Skew and Shrinkage](#skew-and-shrinkage) tells the two apart. [Check your models](#before-you-correct-for-shrinkage) before you correct for shrinkage in the slicer.

---

## Max Flow

> Added in 1.2.

Finds how fast your hotend can melt a filament, in mm³/s. HelixScreen prints patches, each at a higher flow, and you tap the best one. The setup screen shows about how long the print takes.

**What you need:** 1.75 mm filament loaded, a clear bed large enough for the patches, and no print running. The tile appears when the test fits your bed.

1. Open **Advanced > Calibration > Max flow**.

   ![Max flow setup: the filament, the lowest and highest flow, the estimated time and Print the test](../../images/user/calibration-max-flow.png)
2. Pick the filament (or a lane, on a filament system).
3. Set **Lowest** and **Highest** if you want a different range. Tap **-** or **+**, or tap the number to type it.
4. Tap **Print the test**, then confirm and clear the bed.
5. When the print ends, tap the highest number whose patch has no gaps. Good patches are even, with lines that touch. Ignore the first lines on the left.
6. Tap **Save**. The value becomes that material's **Max Flow** in [Material Temperatures](settings/printing.md#max-flow). If your toolhead has its own lower limit, that still applies.

- **Finer steps** prints again between your pick and the next patch up.
- **Print again** repeats the test.
- The extruder may click on the last patches. You can cancel then and still pick.
- The pick can wait, even across a restart of HelixScreen.
- If you change the speed or flow factor while the patches print, the result is not offered.
- Pressure advance is not changed.
- It has been printed on a Voron V0. Printing from a filament system lane has not been tried.
- Canceling very early in the print can replace your last stored result.

---

## Wall Speed

> Added in 1.2.

Finds outer wall speeds that print without fine vertical lines. HelixScreen prints one part with six labeled bands, each with its outer wall at another speed. The setup screen shows about how long the print takes.

**What you need:** filament loaded, a clear bed and no print running. The tile appears when the part fits your bed.

1. Open **Advanced > Calibration > Wall speed**.

   ![Wall speed setup: the filament, the lowest and highest speed, the estimated time and Print the test](../../images/user/calibration-wall-speed.png)
2. Pick the filament, and set **Lowest** and **Highest** if you like. The screen says what caps the range, such as the filament's [max flow](#max-flow) or the printer's top speed.
3. Tap **Print the test**, then confirm and clear the bed.
4. When the print finishes, look at the sides without numbers. Turn the part and try different light: the lines show only at some angles.
5. Tap every band that looks clean. Ripples right after a corner do not count. The numbers are in mm/s.
6. Tap **Save**, or **None look clean**.

HelixScreen keeps the best speed and the speeds to avoid with your printer. Set your slicer's outer wall speed from them. Only a finished print can be judged, and not one whose speed or flow factor you changed while the bands printed.

---

## Belt Balance

> Added in 1.1.

For CoreXY printers: compares the tension of the two belt paths. It balances the belts against each other and gives no tension figure. The screen offers two ways to do it:

- **Sweep** drives each belt path with the motors and measures how it responds, so both paths get the same excitation every run. It runs on its own and takes about 5 minutes. See [Running a Sweep](#running-a-sweep).
- **Pluck** listens while you pluck each front belt by hand and compares the two tones. It homes the printer and runs the belts once around first, then stays quiet while you pluck, and takes about 2 minutes. See [Plucking the Belts](#plucking-the-belts).

### Requirements

The **Belt balance** tile appears under **Advanced > Calibration** on a CoreXY printer whose Klipper config has an accelerometer. **Sweep belts** and **Pluck belts** stay disabled until all of these hold:

- A **CoreXY** printer. The check compares the two diagonals only a CoreXY has, so it is unavailable on other kinematics
- An **accelerometer** configured in Klipper, and exactly one. When more than one accelerometer reports during the sweep, the check stops with a message rather than guess which one to compare
- **HelixScreen running on the printer's own computer.** Both ways read the accelerometer live from Klipper on the same machine. A remote session from another computer cannot run them
- On a printer with **less than 200 MB of memory**, the check warns you first, and with less than 64 MB free it refuses. Klipper analyzes each sweep on the printer itself, and on a small board that analysis can run out of memory and leave Klipper stuck until it is restarted
- Klipper ready, and **no print running**. The toolhead has to be free to move

### Running a Sweep

1. Navigate to **Advanced > Calibration > Belt balance**
2. The screen shows two cards, **Sweep** and **Pluck**. The Sweep card shows the frequency range the sweep will cover. If a requirement is not met, the reason appears above the cards

   ![Belt Balance before a check: the Sweep and Pluck cards](../../images/user/calibration-belt-compare.png)

3. Tap **Sweep belts**. The printer homes first if it needs to, runs three quick laps to settle the belts, then sweeps each belt path in turn: the toolhead moves back and forth along one diagonal while the accelerometer listens, then the other. Two full sweeps take about 5 minutes at Klipper's default settings - keep clear of the printer while it moves. Each path's curve draws live on the chart while it sweeps, as on the [Input Shaper live chart](#the-live-chart), and Klipper's analysis replaces it when the sweep ends
4. Both curves appear on one chart, each path in its own color

The sweeps stay inside the frequency range set in your printer's `[resonance_tester]` section; nothing goes past its `max_freq`. On a printer with less than 512 MB of memory or a single-core processor, the panel shows the results without a chart.

The check always uses Klipper's plain pulse test, even on printers set up for the newer sweeping test: the sweeping test smooths over exactly the kind of mechanical difference a belt comparison looks for.

**Stop** ends the run with an emergency stop followed by a firmware restart: a sweep cannot be paused or canceled partway. Use it only when something is actually wrong.

### Reading the Results

- **Similarity**, the large number in the middle: how closely the two response curves match in shape, from 0 to 100%. Balanced belts give curves of the same shape
- A verdict of **Good match** (90% and up), **Fair match** (75% and up) or **Poor match**. The verdict is provisional: the thresholds come from a handful of printers so far, so treat it as a starting point and read the curves yourself
- **Peaks both paths share**, listed under the chart as pairs of frequencies, Path A first ("Peaks 35/36 · 133/132 Hz"), strongest first. Each pair carries the same number on both curves
- **Peaks only one path has** ("Only on Path A: 120, 129 Hz"), shown as hollow rings on the chart. A strong peak one path has and the other lacks is usually the clearest sign the two belts differ
- The chart's height is **relative**: both curves are scaled to the taller one, so the highest point reads 100%

The check measures **paths**: Path A is the 1,-1 diagonal and Path B the 1,1 diagonal, the same naming Shake&Tune and the Voron documentation use. Which physical belt each path is depends on your printer, so name them before you turn anything:

1. Tap **Which belt is which?** on the start screen, a path name above the results chart, or the pencil while tuning
2. Tap **Identify** next to Path A. Path A's motor buzzes back and forth for about 10 seconds; watch which motor and belt move. Do the same for Path B. Identify is unavailable while a check runs or a print is active
3. Pick the layout that matches: A left and B right, A right and B left, A upper and B lower, or A lower and B upper

From then on every screen and instruction uses those names ("Tighten the left belt one full turn"). The choice is saved for each printer separately; **Not set** goes back to Path A and Path B.

HelixScreen's similarity reads lower than Shake&Tune's for the same printer. Shake&Tune compares the curves up to 200 Hz, where both are nearly flat and so agree; HelixScreen compares only the range the printer actually swept.

### Adjusting and Re-testing

After adjusting a belt, you do not need to re-run both paths:

- **Re-test A** / **Re-test B** sweeps just that one path and keeps the other's previous result. The path's old curve stays on the chart as a faint line, so you can see which way, and how far, your adjustment moved it
- **Test Both** discards both and starts a fresh run of the full check

### Tuning Your Belts

When the results show the paths differ, **Tune Belts** (**Fine-tune** if they already match well) walks you through closing the gap one belt at a time. Instead of repeating the full check after every adjustment, it re-measures only the stretch of the spectrum where the two paths disagree, which takes a fraction of the time. The same requirements as the full check apply, and every Measure, Re-measure, Next Zone and Confirm checks them again: if a print has started or Klipper has dropped out, the sweep is refused with the reason. Tuning needs to know your printer's sweep range, so Tune Belts stays disabled until the printer has reported its `[resonance_tester]` settings.

Before every sweep that can follow a belt adjustment, the toolhead runs three quick laps around the bed. A turned tensioner first changes only the stretch of belt next to it; the laps spread the change around the whole belt so the reading reflects it. On a printer with several toolheads the laps stay in the middle of the bed, clear of the parked tools.

The laps stay inside the printer's travel and over the area your bed mesh probes. The cog at the top of the Belt Balance screen opens **Settling laps**:

- **Run settling laps**: turn off if the toolhead cannot lap your bed safely. Settle the belts another way first, for example with motors-sync.
- **Front clearance**: how far the laps keep from the front of the travel. **Auto** keeps 50 mm clear on an all-wheel-drive printer (one with `[stepper_x1]` or `[stepper_y1]`), whose front motors sit by the front frame, and adds nothing otherwise.

Both choices are saved for each printer.

**If your belts already match.** Tune Belts tells you so ("Belts already match", with how close they are) and asks nothing of you. **Good Enough** goes back to your results; **Calibrate Anyway** carries on to the calibration turn below if you want to tune further.

**The calibration turn.** Your printer may show several peaks, and the tallest one is not always the belt: it can be a frame resonance that tension hardly moves. So HelixScreen first asks you to tighten the looser belt one full turn ("Tighten B one full turn"; on printers it does not recognize, "Tighten B noticeably"), then tap **Measure**. It sweeps both paths in full and looks for the peaks that moved with your turn; those are the ones it tunes.

- "That turn didn't register yet": the readings did not move enough to tell. Tighten the same belt one more full turn and Measure again. On some printers this is normal for the first turn
- "Nothing followed 2 turns of B. Turn B back 2 turns, then check the mechanics": nothing moved with your turns. Undo them and look for a mechanical problem (see below) before tuning further

Once a turn registers, HelixScreen measures the chosen zone twice straight away, to check that the readings repeat, and then shows its first advice.

What the screen shows:

- **The instruction** at the top: which path to adjust and which way ("Tighten A", "Loosen B"). A higher frequency means a tighter belt, and clockwise tightens
- **The amount**, on printers HelixScreen knows have screw tensioners (the Voron 2.4 and Trident): how far to turn, in quarter turns, from half a turn up to two, or a quarter turn once the belts are nearly matched. The calibration turn gives a first idea of how many Hz a turn moves on your machine, and later rounds refine it
- **The gap gauge**: the distance between the two paths. The middle band is "matched". The solid marker is this round's gap and the hollow one is last round's, so you can see which way it moved. The color tells you how far off you are
- **The chart**: the zone being tuned, with the adjusted path's earlier rounds fading behind it

To work through it:

1. Follow the instruction: turn the named tensioner by the amount shown, use the plus and minus buttons to set what you actually turned, then tap **Re-measure**. The printer settles the belts and sweeps both paths over the zone only. Leaving the stepper at "Not turned" makes the round a repeat check: it shows how much the reading wanders on its own, and nothing is counted as a turn
2. Read the note under the gauge:
   - "last turn: N Hz closer": keep going
   - "No turn: the gap moved N Hz": a repeat check; that is how far a reading wanders by itself
   - "Went past X": the turn was too big, back it off a little
   - "The gap didn't close": try a bigger turn
   - "The gap grew after tightening": the other belt, or the other direction, probably moved. Check which tensioner you turned
   - "Path X's peak left the zone": the belt you were not adjusting moved. Check that only the named tensioner was turned
   - "That reading jumped too far to trust": a measurement glitch. Re-measure without turning anything; your last turn still counts
   - "No clear peak in this zone": the sweep found nothing to compare there. Try again, or see below
   - "peak moved out of the zone. Widening it.": nothing to do, the next sweep covers the wider range
3. When the gap is inside the matched band, the zone is **matched**. Three things can follow:
   - **Keep Tuning** goes back to the same zone if you want to close the gap further. The turn counter starts again at "Not turned"
   - **Next Zone**, if another zone moved with your calibration turn, moves on to it and measures it at once (twice, as above); on larger screens the button shows how long that takes
   - **Confirm**, when there is no other zone, runs a full two-path check and shows the result against the one you started from, with the rounds taken and the total turns per belt, calibration turns included. The round count only counts the rounds where you adjusted a belt. If the belts already matched when the zone was first measured, no count is shown
4. **Adjust X instead** switches which belt you are tuning, if the other one is easier to reach or you turned the wrong one. During the calibration turn it is offered only before your first Measure, and it turns the instruction into loosening the tighter belt instead. **Good Enough** leaves tuning with your starting results

The screen can dim or show the screensaver while you are at the tensioner; waking it returns you to the same round. On printers with little memory the low-memory warning is asked once, at the first sweep of a tuning session.

**"These readings aren't repeatable"** means two sweeps of the same zone, with nothing turned in between, disagreed. Tuning advice would only chase noise, so none is given. Check the mechanics (below), then **Re-measure** for a fresh pair, or leave with **Good Enough**.

**"Curves differ in shape"** means the tallest peak on one path has no partner on the other. Tuning still follows the zone that moved with your turn, but something besides tension may be shaping the response. **"Path B resonates much more than A"** means the tuned zone is far stronger on one path than the other, which also points at a mechanical difference rather than tension. Tap either warning for the list of things to check:

- a worn, frayed or mis-tracking belt
- a loose or slipping pulley grub screw
- an idler or bearing that binds
- debris in the belt teeth, or a belt rubbing a flange
- a loose accelerometer mount

The shape warning also appears if the gap is not closing after many rounds.

**Spring-tensioned and unrecognized printers** get direction-only advice, with no amount in turns, since HelixScreen cannot know what your tensioner does per turn. A spring-tensioned printer skips the calibration turn and starts measuring at once; its instruction is to release the tensioner, let the spring settle and lock it again, which resets the belt to whatever the spring gives. If two re-seats in a row do not improve things, the mechanical hint appears.

**On small, tall and very wide screens.** The same steps apply, laid out to fit. On a small or tall (portrait) screen the instruction, amount and gap gauge collapse into one line: tap the thin gauge to adjust the other path instead, and the two Re-test buttons share one **Re-test** menu. Buttons wrap onto their own lines in portrait so every label stays readable. On a very wide screen the chart takes the left side and the buttons and status sit in a column on the right.

The matched band and the other limits are provisional while they are being checked against more printers, so treat a "matched" result as a good sign and the final full check as the verdict.

### Plucking the Belts

Each belt rings at its own pitch when plucked, like a guitar string: a tighter belt rings higher. Matched belts ring at the same pitch. The accelerometer on the toolhead hears that tone, so HelixScreen can compare the two front belts without a sweep.

1. Navigate to **Advanced > Calibration > Belt balance** and tap **Pluck belts**. Confirm the bed is clear if asked
2. **Settling the belts.** The printer homes if it needs to, runs the belts once around, and parks the toolhead at the spot it measures resonances from (`[resonance_tester]`'s probe point). The motors stay on: a motor left free lets the whole belt loop ring at a lower pitch than the stretch you pluck, so readings with the motors off are wrong
3. **Listening to the room.** Keep your hands off the printer for 3 seconds. HelixScreen records the quiet first, so that a fan's steady hum is never read as a belt. If a fan hums close to the belts' note, a warning suggests turning fans off
4. **Tap the toolhead three times** with a knuckle, lightly. This teaches HelixScreen the toolhead's own ringing, so it is never mistaken for a belt. A dot fills for each tap it hears. You can tap **Skip taps**: on many printers the toolhead rings nothing anyway
5. **Belt A.** Pluck belt A (**Which belt is which?** at the top of the start screen shows which one that is on your printer): hook the top edge of the outer run with a finger, pull it toward you and let go. Pluck it again every few seconds. The belt's title carries the name you gave it under **Which belt is which?**, so name the belts first. If you cannot tell which belt is meant, tap **Show me** (offered until the belt's first pluck is heard): the belt's motor buzzes back and forth for a moment, then the belt starts over so the buzz is never read as a pluck. Cancel, an error or Back silences it. Each pluck appears as a chip with its reading, and the chart shows the last pluck's tone and twice its tone. Once three plucks agree, the reading appears in large type. A pluck far from the others (a double knock, or a pluck on another stretch of belt) is struck through and left out. A knock on the toolhead or frame shows as **knock** and does not count
6. Tap **Next: belt B** and pluck the other front belt the same way, at the same spot along the belt
7. Tap **Compare**. The screen shows both readings, how far apart they are, and which belt to tighten: the lower one. Matched belts are within 1 Hz of each other. When the belts read more than 8 Hz apart, it asks you to pluck both again before turning anything: a gap that wide is more often a pluck in the wrong place than a belt that far off

Use **Pluck A** or **Pluck B** to measure one belt again after turning its tensioner; the other belt's reading stays. The belts run once around first, so the change spreads along the whole belt, and the toolhead parks at the same spot. **Start over** forgets the belt you are plucking. **Done** returns to the start.

**On a slow display.** The first time you tap **Pluck belts**, HelixScreen times one reading on your printer's computer. If it is too slow to keep up with your plucks, it says so and stops; from then on **Pluck belts** stays disabled with the reason on its card, and **Sweep belts** still works. If the printer was busy with something else that time, tap **Measure again** on the card and then **Pluck belts** to measure afresh. A display with one processor core gets less time than one with several, so the screen stays responsive. The measurement is kept in `calibration.belt_pluck_read` and is redone after an update or on different hardware. Pluck mode also needs 16 MB of free memory to start.

Pluck each belt at the same spot every time, and pluck firmly enough that it rings. The reading compares the two belts with each other; it does not tell you an absolute tension.

---

## Pressure Advance

> Added in 1.1.

Some printers can measure pressure advance themselves instead of printing a tuning tower you judge by eye: the **Snapmaker U1**, the **FlashForge Creator 5 Pro**, and a printer with a nozzle force sensor once you turn on [Pressure advance from the nozzle sensor](helixprint-plugin.md#pressure-advance-from-the-nozzle-sensor). On those, a **Pressure Adv.** button appears in the Controls panel's **Calibration & Tools** card.

The **Pressure advance** tile under **Advanced > Calibration** appears on every printer. Where the printer can measure, it opens the screen below; elsewhere it opens the [test tower](#pressure-advance-tuning-test-tower).

1. Tap the button or the tile and pick the tool to measure. Picking a tool mounts it.
2. Set the nozzle temperature for the filament that's loaded, or tap a material preset.
3. Tap **Start** and confirm. Filament must be loaded: the printer heats the nozzle and extrudes a series of short test moves, which takes a few minutes (about 3 on the U1, up to 5 on the Creator 5 Pro).
4. Read the result. A value outside the usual range for the extruder is flagged so you can measure again.

Where the result goes depends on the printer:

- **Snapmaker U1:** the printer applies the value and keeps it for that tool.
- **Creator 5 Pro:** the printer keeps nothing. Copy the value into the filament's slicer profile.
- **Nozzle force sensor:** the printer uses the value until Klipper restarts. To keep it, add it as `pressure_advance` in the extruder section of `printer.cfg`. **Save to Spool** records it for the loaded spool or filament lane. This measurement takes about 6 minutes on a K2 Plus.

Leaving the screen while it is still heating stops the run. Once measuring has started, **Stop** ends the run on the screen, but the printer finishes that measurement on its own and the nozzle stays hot.

---

## Pressure Advance Tuning (test tower)

> Added in 1.1. Rebuilt around the tower picture in 1.2.

Works on any Klipper printer. HelixScreen prints a small test tower, raises pressure advance as the tower grows, and lets you take over while you watch the corners. You pick the height that looked best, and that value is applied.

A picture of the tower stays on the left of every stage, so you always see where you are in the print:

| Stage | What the tower shows |
|-------|----------------------|
| Setup | The plan: the tower dimmed, divided into bands, each labeled with the pressure advance it will print at |
| Starting | An outline only, because nothing has printed. The printer homes and heats, and the right side shows its temperatures |
| Printing | The tower fills in from the bottom as layers print, with the value at the nozzle beside the layer line |
| Picking | The finished tower, with the bands you can pick |

1. Open **Advanced > Calibration > Pressure advance**. On a printer that measures pressure advance, tap **Print a test tower instead** on the screen that opens.

   ![Pressure Advance Tuning: the planned tower on the left, material presets, Direct drive or Bowden, the Start K and End K range, and Print Tower](../../images/user/calibration-pa-tuning.png)
2. On a printer with more than one extruder (a tool changer or IDEX), pick which one to tune; filament lanes feeding one nozzle count as one. Tap the material preset that matches what's loaded; it sets the nozzle and bed temperature, shown beside the **Material** heading. The preset also sets the tower's speed limit: the material's **Flow** limit from [Material Temperatures](settings/printing.md#max-flow), lowered by the head's cap from [Toolhead](settings/printing.md#toolhead).
3. Choose **Direct drive** or **Bowden**. That sets a sensible range (0 to 0.1 for direct drive, 0 to 1.0 for Bowden); adjust **Start K** and **End K** with **-** and **+** if you want a different range. A line under the choices says how many bands the tower has, how far apart their values are, and the size of the tower, a 40 mm square about 31 mm tall. It also says whether the tower starts with your printer's own start macro (PRINT_START or similar, with the bed and nozzle temperatures, so homing, leveling and purging happen the way they do for a sliced file) or homes and heats on its own because no start macro was found. The footer says how long the print runs without you. Where the limit is known, the tower fits it: the fast sections run at the speed that flow allows, and the classic tower's walls slow down to fit. A line under the choices warns when your printer's own speeds are over the limit, for example that the tower needs more flow than the material allows, and says what speed it prints at instead.
4. Clear the plate, tap **Print Tower** and confirm **Print the test tower?**. If the toolhead has no filament, HelixScreen refuses first and offers the Filament panel. HelixScreen uploads the tower and starts it. It ends with your end macro.
5. While the printer homes and heats, the tower shows its outline, the status reads **Heating and homing**, and the temperatures and progress of the start sit beside it. No pressure advance is sent until the first layer starts.
6. When layers print, the tower fills in. The status line reads **Layer 12 of 155 · 2.40 mm**, and a pill reads **Ramp: band 3 of 10**. The pressure advance in effect is large, with a line under it such as **Next 0.0400 in 1.5 mm**. The value steps up every 3 mm. Print progress and time left sit under it.
7. Watch the corners. Tap **-** or **+** at any time (pick the step size under **Step**: 0.001, 0.005, 0.01 or 0.05). The automatic steps stop, the pill turns to **Manual: the ramp has stopped at your value**, the number changes color, and your value holds to the top of the tower. Each tap sets a new value from the current layer up, so you can judge it.
8. When the print finishes, or you tap **End Test** (and confirm **End the test print?**), the tower gets a short flourish: a light wash over it that fades, with a bright line across its top. A test ended early leaves you the bands that printed so far.
9. Pick a height. Measure up from the plate to find where the corners are sharpest (no bulge, no gap). Then either **tap** the tower at that height or **press and drag** along it. A drag keeps picking as your finger moves, and it stays on the face where the press started, so a vertical drag that drifts sideways keeps its place. The right side shows the picked band, its height range and its pressure advance next to the value the printer had **Before the test**. Reference pictures show what sharp, too little and too much look like (they are left out on the smallest screens).
10. Tap **Use <value>** to apply it. **Keep <value>** keeps the value the test ended on instead, without picking a band. **Discard** (top right) puts back the value you started with. A tower that is stopped any other way never leaves a test value behind: the end of the tower's own G-code puts the original value back.

The values come from what the printer reported while each band printed, so if you changed the value from the console or a macro during the test, the bands show that too.

**The result screen** shows the value you chose, with the value from before. A warning card reminds you to clear pressure advance in your slicer's filament profile, because a slicer that sets it overwrites this value at every print. The buttons are:

- **Save to Config** writes **Pressure advance** into the extruder's section of `printer.cfg` (with a backup) and applies it at once. Klipper does not restart.
- **Save for <material>** stores it for that material only (see below).
- **Save to Spool** appears when a filament system lane feeds the tool, or Spoolman has an active spool. The screen says where it saves. See [Pressure advance per filament](filament-tracking.md#pressure-advance-per-filament). It is not offered where a tag reader sets pressure advance.
- **Keep for Now** leaves the value live until Klipper restarts. Klipper forgets an applied value at the next restart unless you save it or enter it as **Pressure advance** in your slicer's filament profile.
- **Discard** puts back the value you started with.

You can leave the tuner during the print; the steps keep going. Open it again from **Tuner** in the print's **Tune** overlay.

### Saving pressure advance for a material

Both tuners' result screens have **Save for <material>**, named after the material you picked at setup. It stores the result for that material only, and from then on every print of that material starts with it, the same way [Z Offset by Material](z-offset-by-material.md) applies a first-layer offset. A material you have not saved anything for prints with the values in your printer's config. Saving does not restart Klipper.

It needs HelixScreen's helper macros, version 2.4.0 or later, with `HELIX_MATERIAL_OFFSET` in your `PRINT_START` and your slicer passing `MATERIAL=`. The setup is the same as for [Z Offset by Material](z-offset-by-material.md#any-other-printer-helixscreens-macro); the two features share that one macro line, and each has its own switch. The button stays grayed out until the macros are installed and up to date.

**Turn pressure advance off in your slicer's filament profile** (in OrcaSlicer, untick **Enable pressure advance** in the filament settings). A slicer that sets it sends its own value after your start macro has run, and that value wins for the whole print. Under a nonlinear model it is worse: the slicer's value replaces only the linear advance and keeps the tuned offset, so the print runs a mix nobody tuned.

**Printers with more than one extruder** (tool changers, IDEX) don't offer it: the button stays grayed out and the setting is hidden. The material your slicer names is the first tool's, and `PRINT_START` usually runs before that tool is picked up, so one value per material would land on whichever tool happened to be active.

A material whose saved entry the firmware can't run (a nonlinear model after you switch from Kalico to mainline Klipper, for example) prints with your config's values, and the console says so.

Saving for a material turns the feature on. To turn it off, switch off **Pressure advance by material** under **Settings > Printing > Z Offset by Material**; prints then keep whatever pressure advance the printer already has.

### Nonlinear pressure advance (Kalico)

Kalico builds with the nonlinear model can run a nonlinear pressure advance model instead of a single K: the advance rises steeply at slow speeds and settles into a linear slope at fast ones. When your printer runs that firmware, the tuner's setup shows **Linear K** and **Nonlinear**. Other firmware, including Kalico's main branch and mainline Klipper, shows neither. On a printer already running the nonlinear model, the classic tower is refused: it would overwrite part of the model, so the setup points you to the Nonlinear tuner.

Choose **Nonlinear** and tap **Start Tuning**. HelixScreen follows Kalico's own procedure, using the firmware's test tower, which prints slow and fast segments on every layer. The setup shows a card for each tower, with a small picture, what you will judge on it and how long it prints. The towers print at your printer's `max_accel`, so the setup reminds you to set it to the highest acceleration you print with. If the printer's config has no `[pa_test]` section, the firmware has no test tower yet: **Add Tower to Config** adds one and restarts Klipper first (you confirm **Add the test tower to the config?**).

- **Direct drive, three towers:** the nonlinear offset (judge the left side), then the linear advance (the left and front sides should converge at the same height), then the time offset (the front side; light it from the far left or right, the differences are very small).
- **Bowden, four towers:** the linear advance first, then the offset, the time offset, and the offset again.

A row of segments above the tower shows which pass you are on and the value each finished pass found. If you leave partway, the tuner offers to **Continue the earlier tuning?** next time: passes already judged are kept.

While a tower prints, the tower on the left fills in and the screen shows **Pass 2 of 3**, the layer, the value at the nozzle and the time left. **Stop Tower** ends it early, and you judge what has printed so far (a tower needs at least two layers to judge). You do not need to stay while it prints.

**Judging a tower.** Light the tower from the side. Then set the height where the side you are judging looks best, measured up from the plate: tap or drag on the tower to put the height under your finger, or use the **-5**, **-0.5**, **+0.5** and **+5** buttons. The value at that height is shown beside it. Reference pictures show what to look for, and the screen says which side to look at and how the light should fall.

**The pass with two heights: left and front.** Linear advance and the offset interact, so this pass has you set **two** heights, one for the **Left side** and one for the **Front**, and the screen shows the tower with both faces. If the left side is clean all the way up, its best height is 0.

- If the two heights are within 1 mm of each other, they agree: **Use** takes their average.
- If they are further apart, the other value of the pair is a little off. The screen says which side was lower and by how much, and the button changes to **Correct and Reprint**. HelixScreen moves the other value by about 10% and prints that tower again. This is why a pass can print more than once.
- After four reprints without the sides agreeing, HelixScreen stops correcting and takes the middle of your last two heights.

The tuner switches the extruder to the nonlinear model for the session; nothing is written to `printer.cfg` until the end, where the result screen lists each tuned value with what it was, and you choose:

- **Save to Config** writes the values to the extruder's section of `printer.cfg` (with a backup), comments out `pressure_advance`, and applies them at once. Klipper does not restart.
- **Save for <material>** stores them for that material only (above).
- **Keep for Now** keeps them until the next restart.
- **Discard** puts back the model and values the extruder had before.

While a nonlinear model runs, the print's **Tune** overlay labels its value **Lin. adv.**: the steps there change the linear advance. A value saved to a spool is a classic K, so it is not applied to an extruder running the nonlinear model.

---

## First-Layer Coach

Works on any Klipper printer. HelixScreen prints a row of flat test strips, each a little lower than the one before, and changes the Z offset itself as each strip starts. You watch, back off the moment one looks too low, and afterwards pick the best strip by feel. The chosen offset is applied and saved the way every other Z-offset change is saved.

This one is hands-on: stay at the printer for the whole print, about a quarter of an hour after it has heated and homed.

### Before you start

The coach does not run on a FlashForge Creator 5 or 5 Pro with Z-Mod, because that firmware saves every height change for the mounted head. Use its [tool offset calibration](#flashforge-creator-5-pro-z-mod) instead.

The coach needs Klipper's `[respond]` module, which lets the printer tell HelixScreen when each strip starts. Mainsail's and Fluidd's standard configs already include it. If the coach says your printer doesn't have it, add this line to `printer.cfg`, then restart Klipper:

```ini
[respond]
```

Load the filament you print with most, and clear the bed.

### Running it

1. Open **Advanced > Calibration > First-layer coach**.

   ![First-Layer Coach setup: the Z offset now, and the four answers](../../images/user/calibration-first-layer-coach.png)
2. Answer **Your first layer today**:
   - **About right**: six strips in small 0.025 mm steps around your current offset.
   - **Too high: lines not sticking**: six strips stepping down 0.05 mm at a time, from your current offset to 0.25 mm lower.
   - **Too low: scraped, see-through**: six strips stepping down from 0.25 mm higher to your current offset.
   - **Not sure**: six strips from 0.15 mm higher to 0.15 mm lower.

   Under your current offset, the screen says how many strips that answer prints and how far apart. Those are the steps for a 0.4 mm nozzle. With a smaller nozzle the strips are thinner, so the passes that go lower than your current offset go less far, in smaller steps (with a 0.2 mm nozzle, **Too high** reaches 0.125 mm lower). No strip ever goes more than 0.25 mm below where you started, or past what your printer's Z axis allows, so a pass can print fewer than six strips.
3. Tap **Start** and confirm **Print the first-layer test?**. The printer heats, homes and runs your start macro on its own (a few minutes).
4. While the strips print, the screen shows a map of the strips with the one printing lit, the Z offset in effect, and what the next strip does (**Next strip: 0.05 lower**). The first strip is the highest, so the lowest prints last, nearest you.

   ![First-Layer Coach printing: the strip map, the offset, Back up one step and Back to start height](../../images/user/calibration-first-layer-coach-printing.png)
   The two arrow buttons beside the offset move the nozzle 0.01 mm up or down while the strips print. After the first tap the rest of the strips stay at your height instead of stepping down on their own. The strip you adjusted can still be picked, and the buttons stop at the lowest offset the coach allows.
5. Watch each strip go down. If one looks too low (the nozzle scraping, the plastic thin or see-through), tap:
   - **Back up one step**: back to the previous strip's height, and the descent stops there.
   - **Back to start height**: back to where you started, and the descent stops there.

   The big number is the offset the printer reports. If the printer hasn't confirmed a change after a few seconds, a red warning says so: use your printer's emergency stop if the nozzle is too low.

   Either button acts at once and the print keeps going: the rest of the strips print at that height, and the map marks them **Held at** it. Klipper has already queued a second or two of moves, so the change lands just after that. Your printer's emergency stop is still there for a real emergency.
6. When the print ends, the coach walks you through the strips one at a time. Run a fingernail across each and look closely, then compare it with the drawings:
   - **Too high**: round lines with gaps between them; it peels off.
   - **Right**: flat, the lines fused together, smooth.
   - **Too low**: ridges, rough, thin or see-through.

   ![First-Layer Coach judging: one strip at a time beside the three drawings](../../images/user/calibration-first-layer-coach-judging.png)

   Use the arrows, or tap a strip in the list, to move between strips, and tap **This one is best** on the one you like. A strip you backed off on can't be picked: it is the too-low one, and the strip before it is the lowest you can pick.
7. The chosen offset is applied at once. Then:
   - **Fine-tune it** (after a coarse pass) prints six strips in 0.025 mm steps around your pick. **Try higher** or **Try lower** appears when the best strip was at the end of the pass.
   - **Save** keeps the offset after a restart, the same way **Save** does on the Z-offset screen. Where that saves into `printer.cfg`, Klipper restarts, so it waits until no print is running and asks first. A printer that keeps its Z offset on its own has nothing to save.
   - **Done** leaves it applied until Klipper restarts.

Until you pick a strip, the printer has the offset you started with: the coach puts it back when the print ends, and **Discard** keeps it that way. Leaving the coach while the strips print holds the start height for the rest of the print.

---

## Heater Calibration (PID / MPC)

![Heater Calibration Panel](../../images/user/controls-pid.png)

Calibrate temperature controllers for stable heating. HelixScreen supports two calibration methods:

- **PID** — Classic proportional-integral-derivative tuning. Works on all Klipper firmware.
- **MPC**: Model Predictive Control. A physics-based thermal model that can provide more stable temperatures. Requires [Kalico](https://github.com/KalicoCrew/kalico) firmware (a Klipper fork with MPC support).

### PID Calibration

1. Navigate to **Advanced > Calibration > Heaters**
2. Tap the **Nozzle** or **Bed** card. Each shows what the heater runs today and what will happen to it
3. Choose a material preset. **Advanced** sets another temperature and, for PID, the part fan speed. Calibrating with the fan on gives results closer to printing
4. Tap **Calibrate nozzle** or **Calibrate bed**

**During calibration:**
- **Live temperature graph** shows the heater cycling in real time
- **Progress** updates as calibration proceeds
- **Stop** ends the run early. It is an emergency stop followed by a firmware restart, because the heater test cannot be paused partway through, so use it only when something is wrong
- If a run takes much longer than expected, the screen says **Still working... taking longer than usual**

**When complete:** the [result page](#the-result-page) shows each value with its old value beside the new one (**Response (Kp)**, **Correction (Ki)**, **Damping (Kd)**). Nothing is saved until you choose **Save to Config**.

If the run also switched the heater from PID to MPC or back, there is no choice to make: the printer's config already names the new control, which has no tuning until the result is saved, so HelixScreen saves it at once and restarts Klipper.

**On Kalico**, PID calibration repeats heating cycles until the last ones agree closely enough, instead of Klipper's fixed five, so it can take longer, especially on the bed. HelixScreen asks for a looser fit on the bed (0.15) than on the nozzle (0.02, Kalico's own default).

> **Tip:** Run PID tuning after any hardware change (new heater, thermistor, or hotend).

### MPC Calibration (Kalico Only)

MPC predicts how the heater, block and fan move heat, so the nozzle holds steady when the fan or flow changes. It is offered on Kalico firmware.

On Kalico, the **Nozzle** card starts on MPC. The **Bed** card keeps what the bed runs today. **Advanced > Method** picks MPC or PID for the selected heater.

**Switching a PID nozzle to MPC:**

1. On the **Nozzle** card, tap **Next**.
2. Pick the heater power: **40 W**, **50 W**, **60 W** or **Other**. It is printed on the cartridge or its wires.
3. Tap **Switch and calibrate**, or **Keep PID** to stay on PID.

HelixScreen changes `printer.cfg` and restarts Klipper before it calibrates.

**Other options:**
- **Also measure part-fan cooling** appears for an MPC nozzle with no fan named in its config. It adds about 3 minutes and restarts Klipper first.
- **Advanced > Fan points** sets how many fan speeds are measured: **Quick** (3), **Detailed** (5) or **Thorough** (7).
- **Advanced > Heater power** sets the bed heater's power for bed MPC.

**When complete:** the [result page](#the-result-page) lists the model's Heat Capacity, Sensor Response, Ambient Transfer and Fan Transfer (nozzle only). They are new values with nothing to compare against, so the Before column is blank. Nothing is saved until you choose **Save to Config**.

---

## The Result Page

Heater calibration (PID and MPC) and the stand-alone Z offset calibration on a printer with a probe or Z endstop end on a result page instead of saving on their own. Nothing is saved until you choose.

The page names what was measured (**Z offset found**, **Nozzle heater tuned**, **Bed heater tuned**) and lists each value in a table with three columns: **Value**, **Before** and **After**. Before is what the printer used until now; After is what the run measured. MPC results have no Before, so that column is blank. The smallest screens show only the table and the buttons.

Under the table, two lines say what each choice does:

- **Keep for Now** keeps the result in use (or, for a result that is not live until Klipper restarts, holds it) until the next restart. **In use now. A restart forgets it unless you save it.** or **Not in use yet. Klipper holds it until a save or a restart.**
- **Save to Config** writes it to `printer.cfg`. The line says whether it restarts Klipper: **Save to Config keeps Klipper running. Discard restarts it.** or **Save to Config and Discard both restart Klipper.**
- **Discard** throws the result away. When something is waiting to be saved, that is a Klipper restart, since a restart is what drops it.

If other calibration results were already waiting to be saved when this run finished, the page lists them (**Also waiting to be saved: ...**) because **Save to Config** and **Discard** apply to everything waiting, not only this run. When nothing is waiting, the page says so and **Save to Config** is hidden.

**Save to Config** and **Discard** are refused while the printer is printing, since both can restart Klipper. **Keep for Now** still works. If Klipper restarts while the page is open, the staged result is gone: the screen says so and you run the calibration again.

A heater that was switched between PID and MPC as part of the run skips the choice: the printer's config already names the new control, which has no tuning until it is saved, so HelixScreen saves at once.

---

## Calibration Run Screens

The calibration screens that move or heat the printer on their own (heater calibration, Z offset, tool offsets, belt balance, input shaper, motor ripple, screws tilt and the nozzle-offset and chute calibrations on printers that have them) share a few behaviors:

- **The emergency stop button is shown** for as long as the printer is moving or heating on its own, including a start that only waits for the machine to answer. It disappears when the step finishes, fails or is canceled.
- **The screen stays awake** while your hands are on the printer, such as the paper test of the Z offset, a belt adjustment, or a nozzle-cleaning prompt, so the screensaver or dimming does not hide the instructions. Screens that run unattended do not hold it.
- **The intro tells you the time.** A screen that runs by itself says **Runs on its own, about N min** (a tower print says **Prints on its own, about N min**). A part that needs you says **Needs you, about N min** with what you will do.
- **Long times read in hours.** Past one hour, times read as **1 h 30 min**, or **2 h** on the hour, instead of a large number of minutes.

---

## See Also

- [Motion & Positioning](motion.md) — Jog controls used during manual calibration
- [Settings: Printing](settings/printing.md) — Machine limits, and which way the Z buttons move (under Motion)
- [Printing](printing.md) — Z-offset fine-tuning during active prints

---

**Next:** [Settings](settings.md) | **Prev:** [Barcode Scanner](barcode-scanner.md) | [Back to User Guide](../USER_GUIDE.md)
