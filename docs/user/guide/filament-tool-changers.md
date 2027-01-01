# Tool Changers

Printers with one toolhead or hot end per slot: the Snapmaker U1, MedusaHC, Bondtech INDX, VRTX, the Creator 5 and the WonderMaker ZR Ultra-S. Back to [Filament Management](filament.md).

---

## Choosing and picking up a tool

Which tool the Filament panel acts on, the **Pick up** and **Park** button, and what **Confirm tool changes** does are on the Filament page: see [Choosing a tool on a multi-head printer](filament.md#choosing-a-tool-on-a-multi-head-printer). The Filament panel, the Controls Temperature card and the temperature graph share that aimed tool. The sidebar's **Mounted** line and the **Pick up...** and **Park** buttons are described under [The sidebar](filament-ams-panel.md#sidebar). The temperature screen chooses its nozzle with the same row of heads (see [Temperature Control](temperature.md)).

## Other tool changers

A klipper-toolchanger printer with no feed command has no Load and Unload: filament goes in and out of each tool by hand, and the sidebar offers **Pick up...** and **Park** instead. A Creator 5 with its own filament feed loads filament into the tool through Load, while Unload stays a cut by hand. Both are covered under [The sidebar](filament-ams-panel.md#sidebar), and the Creator 5's tool offset prompt is in [Calibration](calibration.md).

A printer running VRTX mounts a tool by sending that tool's own `T0`, `T1`, ... command, and calibrates every tool's offsets with its `VRTX_CALIBRATE` macro: see [VRTX](calibration.md#vrtx). Which nozzle is fitted on each head, and whether it is Standard or High Flow, is set under [Settings > Printing > Toolhead](settings/printing.md#toolhead).

---

## Snapmaker U1 (SnapSwap)

The Snapmaker U1 is a **4-toolhead changer**, not a shared-path AMS. Each of its four slots has its own independent toolhead, so the topology is **parallel**: every slot keeps its own spool permanently attached to its own tool. There is no hub or selector to share between slots.

That fixed slot-to-toolhead pairing is not the same thing as which toolhead prints which part of your file. When you start a print, the printer is told which head to use for each color in the file, matching on the filament that is actually loaded. So a file sliced with its first color red will print red even if your red spool sits in the third slot: you do not have to rearrange spools to match the slicing order.

The model preview on the print screen follows the same routing: each part of the model is drawn in the color of the filament that will really print it, not in the slicer's slot order. If the preview colors look swapped compared to your slicing software, that is the preview showing you what the printer is actually going to do.

### RFID Detection

Each channel has an RFID reader that reads Snapmaker filament tags automatically:

- Material type and sub-type (e.g. "PLA SnapSpeed"), manufacturer, and brand appear per slot
- Color, recommended nozzle/bed temperatures, and spool weight come from the tag
- When you physically swap a spool, the new tag is detected and any stale metadata you'd previously entered for that slot is cleared automatically

You can still edit spool info manually from the slot context menu for spools without a tag. With the Extended Firmware's SpoolLink, tags can also be tied to Spoolman spools: see [Spool tags](filament-tracking.md#spool-tags).

**Setting the material for a spool without a tag.** The U1 keeps its own record of what each head holds, and it refuses to resume a paused print while a head the print uses has no material in that record (the printer reports `e1 not edit filament`, counting heads from 0). When you set a head's material in HelixScreen, the printer's record is updated too: on stock firmware with the printer's own filament command, and on the Extended Firmware through its filament endpoint. A vendor other than Snapmaker is recorded as "Generic", and a sub-type other than one of Snapmaker's product lines as "Basic". HelixScreen only fills a blank record or writes a material you changed yourself, and it doesn't rewrite the record when the material hasn't changed, because each write resets that head's flow calibration. For the same reason, a material or color change is refused while a print is running or paused (the editor says the printer is busy with a print), except after a runout: once the printer has forgotten the head's material, setting the new spool's material goes through, since resuming has to write it anyway. A spool link or weight change still saves. With the RFID reader turned off, HelixScreen can't tell a Snapmaker spool from any other, so a material you set on such a head replaces what its tag recorded.

### Auto Loading

The U1's feeder pulls a spool in by itself when you push it into the port, unless **Auto loading** is off for that toolhead. Each toolhead has its own **Auto loading** toggle in the **Print Behavior** section of [Multi-Filament System Management](filament-ams-panel.md#multi-filament-system-management). The rows show once the printer reports the setting, and the printer keeps it across reboots. A toolhead with no feeder attached shows the row grayed out with "No feeder attached", and a toolhead that is loading or unloading is grayed out until the feed ends. A head with Auto loading off is also left out of the printer's Auto-Replenish. Tapping **Load** on it opens the manual **Load Filament** dialog described in [Filament](filament.md#load--unload--purge), which heats the nozzle and has you push the filament in yourself. If a load is refused for this reason, the message reads "Auto loading is off for this toolhead. Turn it on under Print Behavior, or load the filament by hand."

### Runout and Resume

The U1 tracks filament with a motion sensor per tool. When you resume a print that paused for something other than a runout, HelixScreen first checks the printer's filament record for every head the print uses. If a head's record is blank but HelixScreen knows its material, HelixScreen fills the record in before resuming. After a runout it doesn't, because you may have loaded a different spool. If the record stays blank, the resume is refused and HelixScreen explains that the head needs its material set.

After a runout, HelixScreen has the printer refeed the head from its feeder (heating, feeding and purging, which takes about a minute and a half) before it sends Resume, so a plain Resume actually continues the print. If the motion sensor reports a runout but filament is still physically present (a stale sensor reading), HelixScreen recovers silently without prompting you.

### Continuing on Another Toolhead

When a head runs out mid-print and its feeder has no more filament to give it, the runout dialog offers **Use Another Toolhead**. It finishes the print on a different head that is already loaded, so you don't have to reload the empty one.

1. Tap **Use Another Toolhead**. The **Continue on Another Toolhead** list shows every head, with a note on each: **Same filament**, **Different color**, or why it can't take over (a different nozzle size, not loaded by its feeder, filament not identified, a different material, and so on). A head with a different color or a different variant of the same material (PLA Silk for PLA Matte) can still be picked, with a warning.
2. Tap a head, read the confirmation, and tap **Continue**. The rest of the print keeps the temperatures it was sliced with for the original filament. If another head holds exactly the same filament, the printer may pick that one instead, and the confirmation says so. If the printer's own Auto-Replenish is off, it is turned on for this one switch and off again after.
3. The runout dialog then shows **Switching to Toolhead N** with a spinner while the printer heats, loads and purges the new head. Every button is grayed out until it finishes, which can take several minutes if the load has to retry.

How it ends:

- **The print continues on the new head.** The dialog closes.
- **The printer picked a different head.** A message names the head the print moved to.
- **The switch didn't happen.** A message says the print is still paused (or continued without switching), and the runout dialog's own options come back.
- **The print moved but didn't resume.** **Print Did Not Resume** names the new head. Check it, then tap **Resume** to continue there.
- **The new head failed to load.** The load failure dialog below appears instead, with **Load** to try again.

The offer isn't shown while the printer is already working on the pause by itself (its own resume or Auto-Replenish). The runout dialog then says "The printer is working on the paused print" and waits; **Cancel Print** still works.

### When a Load Fails

If a head fails to load or unload, HelixScreen says which head and why, in plain words (for example **Toolhead 1 didn't load**), with what to check. During a print this is a dialog:

- **Load** tries the load again on that head, exactly as the Filament screen's Load does. **Unload** appears instead when the failure was an unload, or when filament is already in the feed path and has to come out first. When the failure can't be retried in one tap (a hand feed, or the Auto loading setting), the button is **Open Filament** and takes you to the Filament screen.
- **Cancel Print** asks you to confirm, as the Stop button does.
- **Close** leaves the print paused.

While the printer is idle the same words appear as a short message. Resume stays refused until the head reports a finished load, because resuming pushes filament into whatever jammed.

A head whose load failed while its feeder still holds filament may have filament pushed partway into the head, sometimes a broken piece the toolhead switch can't see. The Filament screen offers **Unload** and **Purge** for that head so you can clear it before loading again.

If a load you started during a runout pause fails, the dialog describes that load ("Toolhead 4: Load failed"), not the runout that paused the print.

### Toolhead Offset Calibration

The U1 measures how far each toolhead's nozzle sits from the others, so every head prints in the same place. Open **Advanced > Calibration > Tool offsets**, or tap **Tool Offsets** on the Controls panel. It takes about 20 minutes and runs the printer's own calibration, the same one as the stock screen's Multi-toolhead Offset Calibration:

1. The printer preheats and homes, then for each toolhead in turn heats the nozzle, purges and wipes it, and parks it at the front.
2. For each parked toolhead, HelixScreen asks you to brush the nozzle clean with the wire brush that came with the printer, then tap **Next**. The nozzle is hot.
3. When all four are clean, take the PEI sheet off the bed and tap **Next**. The printer checks the sheet is off before probing; if it still detects the sheet, it asks again.
4. Each toolhead is probed and the offsets are saved. The final screen lists every toolhead's X, Y and Z offset. Put the PEI sheet back.

Every toolhead is purged and probed, including one with no filament loaded, exactly as on the stock screen; an empty head just turns its extruder over without pushing anything out.

Tapping **Cancel** or leaving the screen stops the calibration and turns the heaters off. If HelixScreen restarts in the middle of a calibration, it ends the printer's calibration mode and turns the heaters off when it reconnects. A step already running finishes first (a heat-up, for example), except probing, which stops straight away. If a step fails, nothing is saved and the heaters are turned off. The button is grayed out while a print is running or paused.

### ACE units through multiACE

A U1 modded with multiACE can feed its four toolheads from ACE units. HelixScreen reads the ACE units' bays, so the Filament panel shows the U1 with the ACE units feeding it, and you load and unload from the bays as well as from the heads.

![The Filament overview of a U1 with two ACE units: the four toolheads, then each ACE unit drawn as its own model](../../images/user/u1-multiace-overview.png)

*The U1 Filament overview with two ACE units feeding the toolheads.*

multiACE feeds the heads in one of two modes, and HelixScreen follows whichever the printer is in:

- **Head mode:** each ACE unit is wired to one toolhead, and all four of its bays feed that head.
- **Multi mode:** bay 1 of every unit feeds toolhead 1, bay 2 feeds toolhead 2, and so on.

What you see while multiACE feeds the U1:

- **Unit 0 is named Toolheads.** On a stock U1 it is the SnapSwap, and its positions are feeders. While multiACE feeds a head, that head is a toolhead. A head you have switched to its own side feeder still reads as a feeder.
- **The loaded header names the bay.** When a head is loaded from an ACE bay, the loaded header reads, for example, **Toolhead 1 · MMU 2 Slot 1**, and the head's column in the unit view carries a small caption with the same unit and bay.
- **Unnamed units read MMU 1, MMU 2 and so on**, by the place the unit sits in, whatever kind of ACE it is. A unit you named in multiACE keeps your name.
- **Each unit is drawn as its own model.** The drawing follows the unit's model, not its name, so an ACE 2 Pro, an ACE Pro and a Creality CFS Nano each look like the real hardware.
- **A bay can only be loaded into a head it can feed**, and not while a print is running or paused. Loading a bay into a head that already holds filament unloads the head first.

The ACE units' own Reset is not offered. The U1 keeps its own Auto-Replenish, covered in the note below.

> **Note:** Because each toolhead is independent, the U1 has no Home, Recover, Reset or Bypass controls: those apply to shared-path AMS hardware only. Its Endless Spool is the firmware's own Auto-Replenish: the **Endless Spool** switch on the Multi-Filament System Management screen turns it on or off, and the printer picks the backup head itself.

---

## MedusaHC (Hotend Changer)

MedusaHC swaps only the **hot end** (heater, thermistor and fan) rather than a whole
toolhead. HelixScreen shows it as a tool changer with **parallel** topology: each tool is
its own independent path, with no hub or selector.

You don't need to configure anything. HelixScreen recognizes a MedusaHC automatically from
its controller (`[medusahc]`) and dock sensors (`[pin_watch io]`), whether or not you also
run the optional klipper-toolchanger. Tool changes always use your printer's own `T0`, `T1`,
... macros and `DROP_TOOL`.

### Which tool is mounted

MedusaHC has a sensor at each dock, and HelixScreen trusts those sensors over what the
toolchanger *thinks* it picked up. That matters after a failed or partial pickup: the
toolchanger will still report the tool it was told to fetch, while the docks know it never
arrived.

If the sensors can't agree on what's on the head, HelixScreen shows an error rather than
guessing. That state is deliberately not shown as "no tool", because starting a tool change
from an unknown position risks driving the carriage into a dock. Seat the hot ends by hand,
and the error clears once the sensors agree.

When a tool change fails, the error names the tool and quotes the controller's own message,
for example "Tool change to Tool 2 (T1) failed: MHC_SET: sensors did not confirm T1". A
failure that HelixScreen isn't showing as an error (the docks agree again, or it happened
before the screen connected) appears once as a message instead. If the controller itself
failed to start, you see **Tool changer error:** with its message; check `klippy.log`.

### When a tool change fails during a print

The controller pauses the print. The message tells you what to do: seat the hot ends in
their docks (or the right one on the head), heat the tool it was changing to above 190°C,
then tap **Resume**. The printer then picks that tool up again, primes and cleans it, and
carries on. HelixScreen won't send Resume while that tool is still at or below 190°C, and
says so, because the printer would refuse it. This needs the PAUSE and RESUME macros from
MedusaHC's recovery guide.

### Cleaning the nozzle

**Clean nozzle**, under **Maintenance** on the Multi-Filament System Management screen, wipes the mounted tool's nozzle
on the brush with your printer's `CLEAN` macro. It needs a tool on the head, and it is not
available while a print is running.

### The filament feeder

Because only the hot end travels, the filament is held by a servo gripper on the frame
instead of by the moving toolhead. You'll find **Open feeder** and **Close feeder** under
the gear in the Filament System panel's header (the Multi-Filament System Management screen).

Use **Open feeder** to release the filament when you're clearing a jam or loading a fresh
spool by hand, then **Close feeder** to grip it again.

> **Note:** These are refused while a print is running. The gripper is the only thing
> holding your filament: releasing it mid-print drops the strand and ruins the job.

HelixScreen picks the right macro for your setup automatically.

If your setup uses different macro names (you renamed them, or you are part-way through
migrating to the Python controller), you can choose them yourself. On the same
Multi-Filament System Management screen, **Open feeder macro** and **Close feeder macro** list the macros found
on your printer. Leave them on **auto** to keep HelixScreen's automatic choice, which also
means you'll pick up the newer commands for free if you migrate later.

### Filament Mapping on MedusaHC

You can point a G-code tool number at a different physical tool, which is useful when a
slicer project expects a different tool order than your machine is loaded with. See
[Filament Mapping](filament-mapping.md#filament-mapping) for the page itself.

Your printer's own `T0`, `T1`, ... macros decide which hot end each tool number picks, and
nothing can remap them (klipper-toolchanger's mapping does not reach them either). So
HelixScreen rewrites the file instead. That needs the HelixPrint plugin, and any per-tool
temperatures you pass to `PRINT_START` stay as sliced. Read
[Printers that map filament by rewriting the file](filament-mapping.md#printers-that-map-filament-by-rewriting-the-file)
before your first print that maps filament; it has start G-code that heats the right tools.

### Tool offsets

The tool offset screens edit X, Y and Z for each tool in the controller's own store, and
saving keeps them across restarts. A change to the tool on the head applies at once; the
others apply the next time they are picked up.

### What HelixScreen remembers per tool

Your printer reports nothing about the filament in each hot end: no material, no color,
no brand. So whatever you set in HelixScreen *is* the record, and it's kept for you:
material, color, brand, spool name, and remaining weight, per tool.

That survives restarts and reconnects. It's stored on your printer via Moonraker rather
than only on the screen, and it uses the same records Mainsail writes, so spools you've
assigned there should show up here and vice versa.

One consequence worth knowing: nothing on a tool changer can detect that you physically
swapped a spool, so HelixScreen keeps showing what you last told it until you change it.
Edit the slot when you switch filament.

> **Note:** Like other tool changers, MedusaHC has no Bypass, Endless Spool or dryer
> controls: each tool is its own path, and those apply to shared-path AMS hardware.

---

## Bondtech INDX

Bondtech INDX is a tool changer with one **Smart Head** on the gantry and its **passive tools** parked in a dock. A passive tool is a nozzle and a filament path with nothing else on it: the Smart Head carries the only extruder and the only heater. Each tool holds its own filament from its own spool, so no purge is needed between tools.

HelixScreen shows it as a tool changer with one slot per tool. Because every tool prints through the same heater, only the tool on the head shows a temperature; the docked tools show their material only. The nozzle reads **Nozzle 3** while the third tool is mounted, and plain **Nozzle** with the head empty. HelixScreen shows up to 64 tools, the most the Suite counts. When they do not all fit on the screen at a readable size, swipe the spools sideways to reach the rest; the filament paths and the tools below them move with the spools.

### INDX Suite and INDX Macros

HelixScreen works with both ways of running INDX, and detects which one you have:

- **INDX Suite** (needs Kalico): the Suite tells HelixScreen what each action does and whether it can run right now, so HelixScreen sends the Suite's own commands for changing tools, parking, loading, unloading, the tool cycle, the calibrations and the speed. A refused action is grayed out with the Suite's own reason.
- **INDX Macros**, and older Suites: HelixScreen works as it always has, through the macros.

If HelixScreen reports **INDX macros not recognized**, a macro INDX needs is missing, and nothing is sent until it is fixed.

### Changing, loading and unloading

Mount a tool from the tool picker, park it with **Park**, and load or unload a tool from the Filament panel, as on any [tool changer](#choosing-and-picking-up-a-tool). A few INDX specifics:

- **No printer homing step is needed first.** INDX homes an unhomed printer itself when you change tools.
- **Load** picks the tool up, heats it, feeds the filament and primes it, and leaves the tool mounted and hot.
- **If INDX already has filament recorded for the tool**, the Suite asks before anything moves: unload it first, or load anyway. Load anyway is for filament you already pulled out by hand, or a spool that ran out.
- **Load and Measure**, in the tool's menu, loads the same way and also measures how much heat the filament takes, which INDX then uses for that tool. Use it for a filament whose preset does not match, or when INDX warns about the heater model. It needs an INDX Suite that can measure, and works on a tool that is already loaded.
- **Unload** is tracked until INDX finishes, so the screen does not go idle early. Without the Suite, Unload is manual: pick up the tool, heat it and pull the filament out.
- **A tool change is refused while a print is paused**, because resuming would print with another nozzle.
- **The nozzle heats through INDX.** On the Suite, setting a nozzle temperature uses INDX's own heat action, so its rules apply. Heating is refused with no tool on the head, and for a tool with no hotend, such as a pen or cutter.
- **Docks must be calibrated.** Changes and parks are refused when the Suite says the docks are not calibrated.

If a tool is only half seated on the head, HelixScreen shows the printer's instructions with two buttons: **Tool is seated** and **Remove tool**. Each asks you to confirm before it acts. Hold the tool fully on the head before you tap **Tool is seated**.

### Device Operations

Tap the **gear** in the Filament panel's header to open [Multi-Filament System Management](filament-ams-panel.md#multi-filament-system-management), which holds the INDX's device operations. Each section appears only when it has something to offer.

![INDX Device Operations on the INDX Suite: tool change speed, setup, calibration, maintenance and the tool offsets](../../images/user/indx-device-operations.png)

*The INDX's device operations on the Multi-Filament System Management screen.*

| Section | What it offers |
|---|---|
| **Speed** | **Tool change speed**: Stealth is quiet, Sport is fastest. The Suite may add Race, which asks its own question. Works any time, including during a print |
| **Setup** | **Run INDX setup** (Suite only): INDX's guided setup for docks, offsets and heater, in INDX's own dialogs |
| **Calibration** | **Calibrate heater** and **Calibrate part fan**, which fit the induction heater's safety model, and **Seat a tool by hand**, for a first Z home |
| **Maintenance** | **Cycle every tool**, which picks up and parks each tool in turn, and on the Suite **Save a support bundle** and **Report INDX status** |
| **Tool Offsets** | A read-only row per tool with its X, Y and Z offset, and the global Z offset |

Good to know:

- **The calibrations are plain buttons on the Suite.** HelixScreen sends INDX's own command, and INDX's dialogs ask and run the rest. A calibration may fetch a tool or drive to the purge lane, so read INDX's prompt before you confirm.
- **Calibrations, the tool cycle and Run INDX setup are refused while a print is running or paused.** **Save a support bundle** is refused while a print holds the printer. **Report INDX status** works during a print too.
- **With INDX Macros, Calibrate heater needs the nozzle heater off**, and both calibrations need a mounted tool with a hotend. On the Suite, INDX's own step fetches the tool and settles the heater.
- **Tool offsets are measured by INDX.** HelixScreen only shows them; a value INDX has not reported shows as a dash.
- Only one device action runs at a time. The others gray out until it ends.
