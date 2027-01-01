# The Filament System Panel

This page covers the panel that draws your slots and filament path for Happy Hare, AFC, ACE, a tool changer, the Snapmaker U1 and the other multi-material systems: the slot view, the sidebar, the slot menu, the spool editor and the management screen. For the Filament panel with the Load, Unload and Purge buttons, see [Filament Management](filament.md).

---

For multi-material systems (Happy Hare, AFC-Klipper, ACE, Tool Changer, etc.). The AMS panel has two main areas: the **slot view**, which draws your spools and the filament path, and the **sidebar**, which shows what is loaded and holds the controls.

A **gear** button at the right end of the panel header opens the [Multi-Filament System Management](#multi-filament-system-management) screen. It is there whenever your printer has a filament system.

How the two are arranged depends on the shape of your screen:

- **Landscape screens** put the slot view on the left and the sidebar on the right.
- **Portrait screens** (taller than wide) stack everything in one column. From the top: the header, with the back button, your filament system's logo and its name and the gear; the loaded-filament strip and the status line, with the **Bypass** switch at the end of the status line when your system has one; the slot view and filament path at full width; and the action buttons, or the step progress while an operation runs, across the bottom. The sidebar keeps its own height at the bottom and the unit's drawing sizes down to fit what is left, so the panel never scrolls: the toolhead and the buttons always stand whole on screen.

![AMS panel on a portrait screen](../../images/user/ams-portrait.png)

## Slot View

The slot view shows all your filament slots in a visual tray layout:

- **Spool icons**: Each slot displays a 3D spool visualization with its filament color
- **Spool labels**: Above each spool. With four slots or fewer, the label shows the spool's name (for example "Bone White") over its material (PLA, PETG, ABS, etc.). When the name already says the material, as in "PLA+ Bone White", only the name is shown, and a slot with no name shows just the material. A slot that holds filament but has no material set reads a dimmed **?**; tap it to set the material. With five or more slots there is only room for the material, shortened to its first four letters. On smaller screens five or more labels alternate between two rows, so neighbors never overlap, and a thin line leads from a raised label down to its spool.
- **What is left**: A smaller line under the material shows the measured length left or, for a Spoolman spool with no measured length, its grams (for example **412 g**). The lines show only where all of them fit side by side, so a unit with many slots has none. A unit drawn with its own printed art, such as a Box Turtle, has no line.
- **Status badge**: Slot number with a color-coded background (green = the slot has filament, gray = empty or unknown, red = blocked)
- **Slot numbers**: On AFC and Happy Hare, slots count from 0 as those systems do (an Elegoo CANVAS counts from 1, as printed on the unit), so gate 0 on Happy Hare reads as Gate 0 next to T0; on every other system they count from 1. **Number slots from 0** under **Settings > Printing** shows which applies and changes it for the printer, counting slots, lanes, gates and tools from 0 or from 1. Only the display changes; tool names stay T0, T1 and so on.
- **Tool badge**: A small badge (T0, T1, etc.) on a slot shows which tool prints from it. When every tool feeds the slot of its own number (T0 the first slot, T1 the second, and so on), the badges would only repeat the slot numbers, so they are hidden. They appear when the tools are mapped any other way, for example after you change a slot's [Assigned Tool](#assigned-tool) or when two tools share a slot. A badge in the warning color marks a mapping you set yourself rather than the one your system reports.
- **Environment pill**: On a box that reports temperature or humidity, a pill stands at the right end of the box: a thermometer with the temperature over a water drop with the humidity. The drop fills to the humidity reading, so a wet box shows a full drop at a glance; a box whose sensor gives no reading shows an empty outline. While the box dries, the temperature line shows the heat icon and the time left. Tap the pill to open that box's drying and humidity screen (see [Filament Drying and Humidity](filament-drying.md)). Boxes with no readings have no pill, and the box takes the full width.

**Units drawn as the real hardware.** Each unit HelixScreen knows is drawn as its own hardware rather than a generic tray: a Box Turtle (open or enclosed), an AMS HT or AMS 2 Pro (which OpenAMS shows by lane count), a Creality CFS, a QIDI Box, an ERCF or Tradrack and many others, with the real spool size and lane count. A unit whose system reports nothing HelixScreen recognizes is drawn as a plain tray; you can pick its drawing in [Unit Type](#multi-filament-system-management). The same drawing appears on the unit cards and on the drying page. On AFC, a Bambu AMS is drawn as the model it is (AMS, AMS 2 Pro, AMS HT or AMS lite), and a BMCU as a BMCU. A printed unit such as a Box Turtle also takes the colors you picked for it in its settings: the drawn tray is painted in them, even when the unit is drawn without its printed art. On the detail screen, the spool of the lane that is printing turns slowly, and a lane that is loading or unloading spins its spool fast, forward or back. The spool motion is off when **Animations** is off in [Appearance settings](settings/appearance.md), and both it and the drying halo below are left out on boards that run with reduced effects.

**Selector systems.** On an ERCF or Tradrack, the path screen draws the selector rail with one gate under each spool and a carriage that slides under the active gate. Units with a built-in selector draw a single line out of the unit.

**The drying halo.** While a unit is drying, a soft halo glows behind its drawing on the drying page and breathes slowly: warmer and brighter while the unit heats, muted and dimmer while it holds temperature. With **Animations** off, the halo is drawn once and holds still. A unit shown by its logo instead of a drawing has no halo. See [Filament Drying](filament-drying.md).

Below the slot grid, a **filament path diagram** shows the routing from slots through the hub or selector to the toolhead. It follows what the system is doing, so you can read the state of the filament from it:

- **Filament is drawn only as far as a sensor has read it.** A tube fills up to the last sensor that sees filament, and no further. While a load or unload runs, the tip moves from sensor to sensor at the pace your system reports it (AFC's, for example), so the drawing never runs ahead of the machine.
- **Flow arrows follow the running operation.** They point the way a load or unload is moving the filament, and stop when it stops.
- **Lanes join the hub over one shared bus**, a single line the lane tubes run into before the hub.
- **An eject draws its own lane.** The lane being ejected shows its filament leaving, while the lane that is loaded keeps its filament drawn.
- **Filament and spools move with the unit.** When AFC, the ACE or Happy Hare moves a lane's filament, the filament streams along its tube and the spool spins to match. This covers preloads, gate checks, staging and ejects, in a unit's own view, in the overview of all units and in the mixed path.
- **A unit's page opens on the lane being worked**, so the lane that is loading or ejecting is the one you see.
- **Sensors have the last word.** On Happy Hare and AFC, the filament is never drawn past a sensor that reads empty, and never short of one that reads filament, even when the system's own position says otherwise. A sensor on the path shows its state on the drawing:
  - **Amber with a "!"** marks a sensor that disagrees with where the system thinks the filament is. It appears only after the disagreement has held for 2 seconds while idle, or 15 seconds during a load or unload, so the normal lag of a move does not trigger it. Tap the "!" to open the [Path Sensors](#path-sensors) screen.
  - **Faded** marks a sensor that is switched off.
  - **A pulsing ring** marks the sensor a homing move is seeking (Happy Hare 4.3).
- **On the Anycubic ACE** the path reads the hub and toolhead sensors the driver publishes, so a strand parked partway down the tube is drawn where it actually sits, short of the hub, rather than back at the spool.

### Reading Error States

When a slot runs into trouble, HelixScreen shows it visually so you don't have to dig through logs:

- **Error dot**: A small colored dot appears at the corner of a slot's spool when that slot reports a problem. **Red** means an error (jam, runout, hardware fault); **amber** means a warning. With animations enabled, the dot gently pulses to draw your eye.
- **Buffer-health tint**: On systems with a buffer between the slots and the toolhead (an AFC buffer - a TurtleNeck, or a pressure-sensor buffer such as an `FPS_PSF` - an OpenAMS filament pressure sensor, or Happy Hare with sync feedback), the hub on the filament path diagram changes color as the buffer drifts toward a fault: gray on target, amber as it drifts, red near an end stop.
- **Filament pressure (OpenAMS)**: On OpenAMS running without AFC, each unit's filament pressure sensor appears on the filament path as a box labeled **FPS**. The sensor measures how hard the filament is pressing (compression) only: 0% is no pressure and 100% is fully compressed. The box stays gray while the pressure regulates around its target and turns amber near the top (85% and up) or red (95% and up), or amber near zero while filament is loaded because the feed is not engaging. A sensor with no target is only tinted at those ends. Tap the box to open Buffer Status: an upright gauge that fills from the bottom up to the reading with a tick at the target, the reading against its target (for example "FPS 53%" and "target 50%"), whether it is at, above or below target (within 5 points counts as at target), and the last minute as a line with the target dashed. OpenAMS has no clog detection, so only the pressure reading is shown. AFC pressure-sensor buffers and Happy Hare keep the two-ended slider with its tight and loose wording.

**To recover:**

- If a **Loading Error** dialog is open, fix what its hint describes, then tap **Close**. That clears the failed operation, and the sidebar's buttons come back: they stay hidden while an error stands. **Retry** resets the system and loads the current slot again; if no slot is current it does nothing, so load the slot from its menu instead. If the buttons do not come back, the filament system itself still reports the fault: use **Home** or **Recover** in [Multi-Filament System Management](#multi-filament-system-management).
- Use **Reset** in the sidebar (it reads **Home** on Happy Hare). Reset is not shown on the QIDI Box, the Snapmaker U1 (with or without multiACE), tool changers, units run through Lane Status, an Anycubic ACE Pro on Anycubic's native firmware, a Creality CFS on community firmware, or an OpenAMS without its UI API, where it has nothing to do. On most other systems Reset is refused while another operation is running. This clears the error message your system is holding onto and then puts the system back to a known-good state. It is the right first move for almost every jam or fault, including one reported against a single slot. On Happy Hare it runs `MMU_RECOVER` and then `MMU_HOME`, which unloads any loaded filament before homing, so the button is grayed out while a print is running. On AFC it runs `RESET_FAILURE` and `AFC_CLEAR_MESSAGE`, then `AFC_RESET`.
- If filament from one slot is stuck partway down the tube, tap that slot. When your system can pull it back, the slot menu's second button changes from **Unload** to **Recover**. Tap it to draw the filament back toward the slot without heating the nozzle.
- For a system-wide problem that Reset does not shift, use **Recover** on the Multi-Filament System Management screen (the gear in the header). On Happy Hare this is how you run `MMU_RECOVER` from the screen, and it moves nothing - see [Multi-Filament System Management](#multi-filament-system-management) for what it sends. When a Happy Hare error pops up on screen, its own **Recover** button sends plain `MMU_RECOVER` and lets Happy Hare work out the filament position from its sensors.

**On Happy Hare**, every fault the MMU reports opens a recovery popup showing Happy Hare's own reason, whether it happened during a print or during a load or home you started yourself. Happy Hare's own error prompt closes behind it. The popup offers:

- **Resume** - only when a print is paused, and first in the list there. Heats the nozzle first if it has cooled.
- **Recover** - lets Happy Hare work out where the filament is with its own sensors. First in the list when nothing is paused. Works on a cold nozzle.
- **Unload** - when filament is at the toolhead. Heats the nozzle first.
- **Unlock** - a last resort that clears Happy Hare's pause lock without moving anything.
- **Clog Settings**, only after FlowGuard stopped the print. The popup gives FlowGuard's reason on its own line (**FlowGuard tripped: ...**). **Clog Settings** opens the Accessories section on the Multi-Filament System Management screen with the **FlowGuard** switch in view.

While the print is paused, the popup also shows the [pause countdown](#pause-countdown).

**On AFC, when a load is refused because filament is still in the hub**, a paused print opens a **Filament System Error** dialog that names the lane that couldn't load and, when AFC says which, the lane whose filament is still in the hub. Below the message a card shows that lane's color and name and the hub sensor's live reading:

- **Hub: filament** (amber) - the hub sensor still sees filament.
- **Hub: clear** (green) - the strand is out. The message changes to say the lane can load now.

The card has a jog for the lane in the hub: pick **5 mm**, **10 mm** or **20 mm**, then tap **Retract** or **Feed**. The jog runs one move at a time, **Feed** is grayed out while the hub reads filament, **Retract** is grayed out once it reads clear, and the total travel in one dialog is capped. The jog row is hidden when HelixScreen can't tell which lane is in the hub. The buttons are:

- **Load T<n>** (or **Load <lane>** when the lane has no tool number) - loads the refused lane. Grayed out until the hub reads clear, and also while the hub has no reading. If the nozzle is too cold to extrude, HelixScreen heats it first, says "Heating to ... before ...", and loads once it is hot.
- **Eject <lane>** - pulls the lane that is in the hub back to its spool. Only shown when that lane is known.
- **Recover** - runs `AFC_RESET`.

When the lane reads loaded, a **Filament loaded** prompt asks "The lane is loaded. Resume the print?" and **Resume** continues the print.

## Sidebar

The sidebar shows the status of the currently loaded filament and provides quick-access controls. On a printer with more than one toolhead, a **Mounted:** line naming the tool on the carriage (for example **Mounted: Tool 2**, or **No tool mounted** when none is) tops the sidebar. On a portrait screen the loaded-filament strip and status line sit above the slot view, and the buttons sit below it.

**Currently loaded strip:**

A narrow color bar matching the loaded filament sits beside two lines of text:

- **Position and weight**: Which slot is feeding the toolhead, such as "Current: Slot 2" (or "Current: Bypass" when bypass is enabled), followed by the estimated filament remaining (e.g., "750g") when your system knows it
- **Filament name**: e.g., "Red PLA", "Prusament PETG". A long name is cut short with "..."

Tap the strip to open the loaded lane's spool. It opens the spool editor, or **My Spools** when Spoolman is connected and that lane has no linked spool. With nothing loaded, the strip does not respond to taps.

When your system has a buffer or flow sensor, its meters sit under the two lines on a landscape screen and to their right on a portrait screen. On smaller screens each meter shrinks to a small icon or arc beside its reading. The meters hide while a load or unload runs, so the step progress has the room.

- **Buffer slider**: When your system has a filament buffer with a proportional reading (a filament pressure sensor, or Happy Hare sync feedback), a small upright gauge appears in the strip, with the short reading and, on wider screens, its **FPS** or **Sync** label under it. For Happy Hare and AFC pressure-sensor buffers it is a slider: loose is up and tight is down; the block is gray on target, amber off target and red near an end. For an OpenAMS pressure sensor it is a fill that rises from the bottom with the pressure, with a tick at the target, gray until it nears the top or bottom end. It is the same reading the [Filament Buffer widget](home-panel.md#filament-buffer-widget) shows. Without a target a slider reading shows as a number only, and a fill keeps its gauge with no tick. On smaller screens a small up-and-down arrow icon stands in for the gauge, beside the reading.
- **Clog detection meter**: When your system has flow monitoring (encoder, FlowGuard, or AFC buffer), an arc meter shows the current reading, with the sensor named underneath. It is the same reading the [Clog Detection widget](home-panel.md#clog-detection-widget) draws as a bar on the dashboard. When the sensor is armed but has nothing to report, the arc is replaced by a check mark. On smaller screens the sensor name is left off.

Tap the buffer slider or the clog meter to open **Buffer Status**. On **Happy Hare 4** with sync feedback, its **Buffer** row says what the sync-feedback state is, in the same words other buffers use: **Expanded**, **Compressed**, **Neutral**, **Inactive** (sync feedback is on but not synced to the extruder) or **Off**. The row is left out when Happy Hare reports nothing. Its **Flow** row says how much of the gear's feed the extruder takes. Tap the **(i)** beside it for the explanation: below 100% means the extruder pulls less than the gear feeds, and it never means the nozzle over-extrudes.

**FlowGuard on Happy Hare.** The clog meter reads from **TANGLE** on the left to **CLOG** on the right. On the dashboard's Clog Detection bar, a tick at each end marks the furthest the level has reached toward that end since FlowGuard was last reset. The ticks are high-water marks, not the trip points. FlowGuard is switched on and off under Accessories on [Multi-Filament System Management](#multi-filament-system-management).

**Next load.** While the system is idle and a Spoolman spool is waiting for the next lane that loads, the sidebar shows **Next load: #18 PLA (4:55)** in place of the idle status: the spool number, its material when HelixScreen already knows it from Spoolman, and the time left before the assignment lapses. A small cross beside it cancels the assignment. Without a time limit, the line is **Next load: #18**. The smallest sidebars leave out the material. Set it from a spool's menu in **Advanced > My Spools** with **Use...** > **Next Load**. The choice appears on **Happy Hare** and **AFC**. It is grayed out with its reason underneath when the system cannot take it: **Happy Hare's Spoolman mode is pull** on Happy Hare, or **AFC has no Spoolman. Set it up in Moonraker, then restart Klipper** on AFC. The countdown needs Happy Hare 4.3, and AFC does not report the waiting spool, so on AFC a message says **Spool #18 goes to the next lane loaded** instead of the sidebar line.

**During load/unload operations**, the sidebar switches to a **step progress display** showing each stage of the operation. The exact steps come from your filament system, so they match what it actually does rather than a generic list.

On **AFC** (Box Turtle, OpenAMS):

- **Load into an empty toolhead:** Heat nozzle → Feed filament → Purge to bucket → Brush nozzle → Kick away → Load complete
- **Swap to a different slot:** Heat nozzle → Cut tip → Unload filament → Feed filament → Purge to bucket → Brush nozzle → Kick away → Load complete
- **Unload:** Heat nozzle → Cut tip → Retract filament

If the printer is not homed, HelixScreen homes it first without asking, so keep the bed clear. When AFC's `auto_home` is enabled in `AFC.cfg`, AFC does the homing itself.

On **Happy Hare**:

- **Load into an empty toolhead:** Heat nozzle → Select gate → Load filament → Purge → Load complete
- **Swap to a different slot:** Heat nozzle → Form tip → Cut tip → Unload → Select gate → Load filament → Purge → Load complete
- **Unload:** Heat nozzle → Form tip → Cut tip → Unload

Systems that don't publish a step list of their own get a shorter generic bar: Heat nozzle → Feed filament → Purge, with a tip step added for a swap.

Some steps only apply to how your machine is set up. A step your system never reaches stays grayed out instead of lighting up, so a bar that skips **Cut tip** or **Kick away** is normal, not a stall. Each step updates in real time so you can see exactly where the operation is. A **Cancel** button appears beside the status line when the operation can be stopped: a load on the FlashForge AD5X, a guided load or unload on the MedusaHC, and work that AFC, Happy Hare or OpenAMS started by itself. On the AD5X, Cancel frees the screen at once, but the printer finishes the command it is running before it stops. Elsewhere, a load or unload you started from this screen has no Cancel once the printer has it. Until then, while HelixScreen is still heating the nozzle, tapping the button again cancels it. When a button is grayed out, a line of text under the buttons can say why.

On small portrait screens there is room for the steps only as a row of dots, so the name of the current step is shown under them.

**Action buttons** (hidden while an operation is in progress) sit two to a row. On small portrait screens they sit in one row. Only the buttons your system supports appear. On a landscape screen the **Bypass** switch sits above them; on a portrait screen it sits at the end of the status line.

| Button | Action |
|--------|--------|
| **Bypass** (toggle) | Feed filament directly to the extruder, bypassing the AMS. Shown when your hardware supports bypass, or when you turn on **Enable Bypass Controls** - see [When Bypass Doesn't Appear](#when-bypass-doesnt-appear). The toggle is guarded: it can't be changed while a job holds the machine (a "Bypass cannot be changed while printing" warning appears), if a lane's filament is loaded it is unloaded first before bypass engages (on AFC and Happy Hare the toggle is refused instead until you unload it), and where a hardware sensor owns the bypass the toggle only reports that the sensor is in control. |
| **Load...** | Opens a picker naming each tool and the slot it loads from - the slot set as its **Assigned Tool**. Pick the tool and confirm. To load any other slot, tap that slot in the slot view and choose **Load**. While bypass is on, it loads the bypass spool instead, with no picker. On a Happy Hare with nothing loaded it can read **Load** with a gate number, and loads the gate that is selected |
| **Unload** | Retract the currently loaded filament back to its slot. It also works when filament is stuck in the toolhead and no slot claims it, on systems that can tell. If your system needs to know which slot that filament came from and cannot tell, Unload first asks **Which lane is in the toolhead?** and lists the lanes that hold filament, even when there is only one. Pick the lane, tap **Clear extruder only** to cut and clear the extruder without pulling any lane back (the rest of that strand stays in its tube, near the toolhead), or tap **Cancel**. When no lane holds filament it asks **Clear the extruder?** instead. On the FlashForge AD5X, a lane whose load failed partway is remembered and unloaded without asking. On a printer with several toolheads it reads **Unload...** and opens the picker instead - see below |
| **Pick up...** / **Park** | Tool changers. **Pick up...** picks a tool and puts it on the carriage; **Park** puts the mounted tool back in its dock. On a tool changer that cannot feed filament itself, these stand where Load and Unload would be |
| **Reset** | Reset the AMS system state (useful after jams or errors). It reads **Home** on Happy Hare. Hidden on systems that have nothing to reset |
| **Enable** | Happy Hare only: turns the MMU back on when it is switched off. Refused while a print is running or paused |
| **Check Slots** | Happy Hare only: checks every slot's sensor. The printer parks the toolhead and moves each lane's filament to test it, so the button is grayed out while a print is running |

**Load and Unload always mean filament.** They never mount or park a tool - that is what tapping a toolhead, **Pick up...** and **Park** are for. A printer that needs a tool on the carriage to feed it mounts the tool as part of the load.

**The tool picker.** Each row names a tool and, where it is not the tool's own, the slot it uses, with what that slot holds. That is the material, followed by **loaded** when its filament is at the toolhead, or **ready to load** or **empty** when a sensor in the slot says which. A slot with no sensor reading shows the material alone, because the screen does not guess. The tool you have selected, or else the one on the carriage, comes ticked when it can take the operation. A tool with no slot assigned to it is grayed out with **Assign a slot first**; set one with **Assigned Tool** in the slot's **Edit Spool** editor.

**Loading or unloading several heads at once.** On a printer with a toolhead per slot (Snapmaker U1, MedusaHC), the picker lets you tick several heads, and shows an **All** row to tick them all at once when two or more can take the operation and the printer can run them together. The prompt text the printer shows is English - every screen attached to the printer sees the same words. If a ticked head turns out not to take the operation, it is skipped with a warning naming the head and the reason, and the rest continue. A head whose own sensor reports it empty is not tickable for Unload at all: there is nothing in it for an unload to act on.

**MedusaHC.** One extruder drive serves every tool, so **Load** mounts the tool, heats it and asks you to insert the filament into that tool - the extruder grabs it, so tap **Continue** once it is in. The printer then draws it in slowly, purges and puts back whichever tool was on the carriage before (or parks, if none was). The purge is 50mm past the nozzle unless you change **Purge Length** (0-200mm) with the slider on the Multi-Filament System Management screen (the gear in the panel header). **Unload** mounts, heats, retracts until the filament is fully out, and restores the carriage the same way. Because Unload mounts the tool first and nothing senses filament in a hot end, every tool offers it, docked or mounted; it is withdrawn while the dock sensors disagree. The prompt's words are English even on a translated screen, because every client attached to the printer shows them. **Cancel** on the prompt or in the sidebar, closing the prompt without answering, or leaving it waiting for three minutes all turn the heater off and restore the carriage, with a message saying so.

Ticking several tools loads or unloads them in one run. A load asks once up front - insert a strand into every ticked tool as far as it goes - then works tool by tool, heating each next tool to its temperature while the current one runs, and puts the carriage back at the end. Stopping part way (canceling, a timeout, a failure) turns every heater off, restores the carriage, and names the tools that did finish. Neither works while a print is running or paused.

**Tool changers that cannot feed filament.** On a klipper-toolchanger with no feed command, filament goes in and out of each tool by hand. The sidebar shows **Pick up...** and **Park** instead of Load and Unload, and a slot's menu shows Load and Unload grayed out with **Load and unload filament at the tool by hand**, plus **Pick up** (or **Park**, on the mounted tool). On the Creator 5 with the afclite feed, Load feeds the tool and Unload stays a cut by hand.

## When Bypass Doesn't Appear

Some filament systems do not report a bypass position. On those, the Bypass toggle is hidden and no external spool appears on the filament path. The last column says whether **Enable Bypass Controls** can bring the controls back:

| System | Reason | Enable Bypass Controls |
|--------|--------|------------------------|
| Anycubic ACE Pro | The ACE protocol has no bypass position - unless your rig has the fifth-spool master switch (see below) | Offered |
| Happy Hare | Only when `[mmu_machine] has_bypass` is `0` | Offered |
| AD5X IFS on Forge-X | Forge-X has no bypass mode to switch (stock zMod and the lessWaste/bambufy plugins do, and show Bypass) | Offered |
| Creality CFS on fork firmware | Only when the printer has no external slot | Offered |
| Snapmaker U1 | Each toolhead has its own path, so there is nothing to bypass | Never offered |
| Tool changers (generic Klipper) | Each tool has its own path | Never offered |
| QIDI Box | HelixScreen has no bypass control for it | Never offered |
| OpenAMS, INDX, Lane Status | These systems have no bypass to switch | Never offered |

A stock Creality CFS does not appear here: it has a working external spool. See [CFS and the External Spool](filament-cfs.md#cfs-and-the-external-spool).

On the systems marked Offered, you can show the controls anyway: turn on **Enable Bypass Controls** in Settings > Printing > Multi-Filament System Management. The setting appears only on those systems, and only when your firmware reports no bypass. The other systems in the table never offer it.

With it on, the external spool appears on the filament path beside your slots. Tap it to set material, color, and brand, or to link a Spoolman spool. The bypass spool glows the way a lane's spool does while it feeds, with a dotted line to its material name and a tube running into the side of the spool.

**The ACE Pro's fifth spool is a working bypass.** The ACE protocol has no bypass position of its own, but some rigs have a master switch that turns the whole ACE path off so a fifth spool can be fed to the toolhead by hand. Where the driver publishes that switch, HelixScreen drives it as the bypass: the switch being off *is* bypass engaged. There is no firmware command for it, so the switch is thrown by macros - define `ACE_BYPASS_ON` and `ACE_BYPASS_OFF` on your printer and the Bypass toggle works, with the usual unload-first and never-during-print guards. A rig without the switch, or with only one of the two macros, reports no bypass and the table above applies.

**On Happy Hare, the bypass itself also works.** `MMU_SELECT_BYPASS` does not check `has_bypass` - it deselects the gear steppers and reports gate -2 either way. Turn the setting on if your MMU has a bypass but reports `has_bypass: 0`. That happens with `mmu_vendor: Other` (which includes a QIDI Box driven through Happy Hare) and with a type-A selector whose bypass offset is not calibrated yet.

**On an ACE Pro without the fifth-spool switch, the setting changes only what HelixScreen displays.** There is no bypass command to send, so the Bypass toggle reports that the operation is not supported. Use the external spool to record the material and color you loaded by hand: [filament tracking](filament-tracking.md), spool presets, and purge temperatures all read from it. Load and unload with your own macros or from the Extrusion panel.

**On the systems where bypass genuinely engages** (AFC, AD5X IFS, Happy Hare, Creality CFS, and an ACE Pro with its fifth-spool switch), it also quiets the pre-print filament checks. Filament fed through the bypass never passes through a slot, so a print started that way would otherwise be flagged for every tool it uses. See [Pre-Print Filament Check](print-monitoring.md#printing-from-bypass). On an ACE Pro without the fifth-spool switch nothing is suppressed, because bypass never actually engages there.

**Always Show Bypass Spool**, in the same place, keeps the external spool on the filament path while bypass is disengaged. It applies to AFC systems only (Box Turtle, OpenAMS), which report a bypass sensor whether or not one is wired, so the spool is otherwise hidden until bypass is engaged.

## Loading and Unloading the Bypass Spool

> Added in 1.1.

**Tap the external spool** on the filament path. Alongside the spool bookkeeping (**Edit Spool**, **Choose Spool**, **Scan QR Code**, **Remove**) the menu offers **Load** and **Unload**, which feed and retract the bypass spool itself, and **Purge**. It also has a button that turns bypass on or off, unless a hardware sensor controls the bypass.

Bypass load deliberately does not go through the AMS. It runs your configured **Load Filament** macro, the same one the Filament panel's Load button uses, set in Settings > Printing > Macro Buttons, or a plain feed if you have no macro configured. With bypass engaged, the normal load routine takes over. Unload does go through the AMS on systems that have a bypass unload, because that is how the filament gets back out of the toolhead.

If bypass is not engaged when you tap **Load**, it is engaged first. If a lane's filament is loaded, it is unloaded before bypass engages, and the load starts once that finishes: the same sequence the Bypass toggle performs, so nothing is fed down the lane path by mistake. AFC and Happy Hare refuse instead, and ask you to unload the filament first.

Both entries gray out for the same reasons the Filament panel's buttons do: while a filament operation is already running, while a job holds the machine, and (for Unload) when there is nothing at the toolhead to retract.

**On AFC (Box Turtle, ACE Pro under AFC, OpenAMS)**, **Unload** is available with bypass on and no lane loaded whenever the toolhead sensor sees filament. Without a toolhead sensor, an engaged bypass counts as filament at the toolhead. The filament path draws the bypass filament into the toolhead only while it is there, so a bypass left switched on after the spool comes out shows empty tubes. Heat the nozzle first: AFC hands the unload to your printer's own unload routine, and Klipper refuses to retract below its minimum extrusion temperature. Unload brings the filament back out of the extruder; pull it the rest of the way out of the tube and the combiner by hand.

> The same Load and Unload are on the **Filament panel**, which acts on the external spool whenever bypass is the current selection.

**Choosing the toolhead for a load.** Where a filament switch lets one AFC lane feed either of two toolheads (the BridgeBox filament switch), **Load** first asks **Load into which tool?** and loads into the one you tap.

## Switching Toolheads from the Filament Path

On printers with a toolhead per slot (the Snapmaker U1, tool changers, and AFC units with an extruder for each lane), the filament path draws every toolhead. **Tap a toolhead that is not mounted** to switch to it. HelixScreen asks "Switch to Tool 2 (T1)?" first, unless you turned off [Confirm tool changes](settings/printing.md#confirm-tool-changes). The same rules apply as on the home screen's [Tool Switcher](home-panel.md#switching-tools): a paused print always asks, and a running print, spools on the bed, or a filament system waiting for you refuses the change with a message.

On a printer with several extruders, each AFC lane feeds the head its own extruder drives, and each head's Load and Unload pickers act on that head's own lane. A head draws its color in the head row only while it holds filament, so an empty head shows no color. In the pickers a head is named by its badge, the same label the rest of the screen uses.

In the overview of all units, a tool changer that has no drawing of its own is shown as a plain tile with its lanes alone, and the heads stand in the tool row below it, each badge centered under its own head.

Tapping the mounted toolhead, or any slot's filament tube or spool, opens the slot menu below instead, so a tap meant for the filament never moves the toolhead.

## Slot Context Menu

**Tap any slot** to open a context menu with actions for that specific slot. It holds actions only, so it always fits the screen without scrolling. To move the selector, tap it on the filament path: its menu steps it to the next or previous gate.

| Action | Description |
|--------|-------------|
| **Load** | Feed filament from this slot to the toolhead. Disabled if the slot is empty. |
| **Load and Measure** | Bondtech INDX only. See [Bondtech INDX](filament-tool-changers.md#bondtech-indx). |
| **Unload** | Retract filament from this slot. Only available if this slot is currently loaded. Grayed out while filament sits in the toolhead that no slot claims, because the slot this menu names may not be the one holding it: use **Unload** in the filament sidebar instead. |
| **Eject** | Push filament fully out of the lane to release the spool, when the slot has filament in its lane but **not** loaded into the toolhead. Replaces the Unload button in that state. On AFC, Happy Hare, the FlashForge AD5X and the QIDI Box. A QIDI Box may need `[force_move]` enabled in the printer config, and the menu says so. On Happy Hare the loaded lane shows **Eject** beside Unload. |
| **Recover** | Pull filament that is stranded partway down the tube back toward its slot, without heating the nozzle. Takes the place of **Unload** when the system can tell that this slot's filament is stuck past the hub (AFC). On the FlashForge AD5X it appears on an empty lane and pulls back a piece that snapped off in the tube. |
| **Clear Error** | AFC only, on a lane with a fault. Clears that lane's error. |
| **Feed Filament** | An empty lane on an AFC unit with no sensor at the lane's entry, such as an HTLF or Claymore. See [Feeding an empty lane](#feeding-an-empty-lane). |
| **Calibrate PA** | On the loaded slot, where the system supports it. Starts a pressure advance calibration. |
| **Pick up** / **Park** | Tool changers. Puts this tool on the carriage, or back in its dock. |
| **Check Slot** | Happy Hare only. Check this gate's filament sensor. Grayed out while the MMU is busy. |
| **Preload** | Happy Hare only. Feed filament from the spool into its gate, ready for a later load. Grayed out during a print, while any filament is loaded, or while the MMU is busy. |
| **Mark Available** | Happy Hare only. Tell Happy Hare this gate holds filament. Shown only when Happy Hare has marked the gate empty, which usually happens after a load couldn't pick the filament up while the spool is still there. It moves nothing. Grayed out while the MMU is busy, and during a print until the print is paused. |
| **Edit Spool** | Open the spool editor to see or change what the slot holds: the material, brand, color and remaining weight, and in its Lane Settings the tool the slot feeds and its Endless Spool backup. See [Editing Filament Properties](#editing-filament-properties). |
| **Choose Spool** | Open **My Spools** to put a saved spool in this slot. Shown with Spoolman or a local spool registry. See [Putting in a different spool](#putting-in-a-different-spool). |
| **Scan QR Code** | Scan a filament QR code to auto-fill spool data. Only shown when Spoolman is configured. |
| **Scan Spool Tag** | Reads the spool's tag for this slot. See [Spool tags](filament-tracking.md#spool-tags). |
| **Remove** | Erase everything HelixScreen and the printer's firmware remember about this slot: your saved edits, the slot's spool details, and the Spoolman link, plus the printer's own record where the firmware lets it be wiped (Happy Hare's whole gate map entry, the QIDI Box's stored slot values, the CFS's stored color and material, an ACE slot on the ACEPRO driver). What is left afterwards is only what the hardware can physically read - on the Snapmaker U1 and on ACE drivers other than ACEPRO the firmware's record cannot be wiped (it is read-only), so the slot repopulates from it, and an RFID spool's tag is read again the next time it goes in. Shown whenever the slot carries an assignment, loaded or not. Refused on the lane feeding an active, paused or preparing print - the button grays out and says why. |

A lane that feeds several tools shows the one in use and a count, such as **T0 +2**. Tap the lane to list them all. Plugins can add their own items to this menu.

### Feeding an empty lane

On a unit with no sensor at the lane's entry, inserting a spool does nothing until the lane's motor turns it to the load sensor.

1. Tap the empty lane, then **Feed Filament**.
2. Push the filament into the lane.
3. Pick **10 mm**, **20 mm**, **50 mm** or **100 mm**, then tap **Feed**. **Retract** backs it out. The load sensor's reading is shown live.
4. When the sensor reads filament, tap **Load**.

While another lane is loaded, only 10 mm and 20 mm steps feed. The page stops at 600 mm of total feed. Nothing moves while you are printing.

**Remove filament (ACE units under AFC).** An ACE's feeders keep their grip on a strand after an eject. When you tap **Eject** on one of its lanes and the eject finishes with filament still in the lane, a toast says the lane "stays in" the unit "until you remove it" and offers **Remove filament**, which stays up for about ten seconds. Tapping it opens a **Remove Filament** dialog:

- The text tells you to press the lane's lever and pull the filament out.
- A pill reads **Lane: filament** (amber) until the lane reads empty, then **Lane: empty** (green).
- **Done** is grayed out until the lane reads empty.
- **Load It Back** feeds the strand back in the way the slot menu's **Load** does. It is grayed out once the lane is empty.

No toast appears while the eject runs, after a failed or aborted eject, or when the lane already reads empty.

> **Note:** On a Happy Hare printer that fills its gates from Spoolman (Spoolman pull mode), the firmware side is refused for both edits and Remove, and the reason names Spoolman: make color, material and spool changes in Spoolman itself. Remove still clears HelixScreen's own copy, so remove the spool in Spoolman to finish the job.

**Endless Spool** switches to another spool when one runs out mid-print. Creality calls it Auto-Refill, Snapmaker Auto-Replenish, zMod Infinite Spool Mode, AFC infinite spool and Happy Hare EndlessSpool; HelixScreen calls it Endless Spool everywhere except on a vendor's own toggle. On systems that support it, the spool editor's **Lane Settings** page has:

- **Runout Backup**: Choose where to switch to if this spool runs out mid-print. The backup must hold a compatible material; a slot holding something else is marked **(incompatible)** and can't be picked. A slot holding the *same* material in a different grade, PLA-CF behind PLA, say, is marked **(different grade)** and *can* be picked: the swap will work, but filled filaments print slower and wear a brass nozzle, and this one happens mid-print without you there, so the label tells you before you choose it. This picker appears on **AFC (Box Turtle)** and on **Happy Hare**, including a Happy Hare with several units. It is read-only when Happy Hare builds its groups itself from each gate's material and color (`endless_spool_auto_groups`). The [Tool Map](#tool-map) screen edits every slot's backup in one batch.

**Assigned Tool** - On systems where HelixScreen can set which tool number a slot answers to, the same page has an **Assigned Tool** dropdown: pick the tool number (the `T0` a slicer or console sends) that loads this slot. See [Assigned Tool](#assigned-tool) below.

Both are saved with the spool: pick them, go back to the summary and tap **Save**. A line under them says what a runout will do. To get there, tap a slot, choose **Edit Spool**, and tap the **Lane Settings** row on the slot's summary.

**The Creality CFS is different: there is nothing to pick.** Its **Auto-Refill** is managed entirely by the box's firmware. Stock CFS firmware never says which slot it would switch to, so the editor has no Runout Backup row and no backup arrows are drawn between the slots; the line under the slots on the filament system panel says whether Auto-Refill is on and that the firmware chooses. A community Kalico-based CFS setup that publishes its switch plan is the exception: while Auto-Refill is on, arrows between the slots mark the plan, and you can't change it from the screen. Either way, the box decides for itself which slot can stand in, and it only accepts one holding the **exact same material and the exact same color**. If nothing matches, or Auto-Refill is switched off, it does not switch at all: the print stays paused and HelixScreen tells you which of the two it was. Auto-Refill itself is turned on or off with the **Endless Spool** switch on the Multi-Filament System Management screen.

> **Clearing every backup at once:** To remove every Endless Spool backup in one step (back to "a runout just stops the print"), open the Multi-Filament System Management screen and tap **Reset Endless Spool**. See [Multi-Filament System Management](#multi-filament-system-management) below.

> **Assigning tools:** Which tool a slot feeds is set in two places. For one print, use the **Filament Mapping** card that appears when you select a multi-tool file: see [Filament Mapping](filament-mapping.md#filament-mapping). To change the printer's own standing assignment, pick the slot's **Assigned Tool** on its editor's **Lane Settings** page: see [Assigned Tool](#assigned-tool) below.

## Editing Filament Properties

The spool editor tells HelixScreen what is in a slot and how much of it is left. That matters most on systems that can't read the spool themselves. To open it, tap a slot and choose **Edit Spool**.

The editor shows one page at a time. **Back** returns to the page before, and from the first page it closes the editor. The title names the slot as your system does (for example **Lane 3** or **Gate 2**), plus the unit's name when you have more than one unit (**Lane 3 · Turtle 1**). When the slot is linked to a Spoolman spool, the Spoolman icon shows beside the title.

### A slot with a spool in it

The editor opens on the slot's summary. That includes a spool the slot has filament from but HelixScreen knows nothing about yet, such as an untagged spool: tap a field to say what it is.

![A slot's summary: filament, color and remaining, the temperatures with Reset to Tag and Use Measured, and the two settings pages](../../images/user/spool-editor.png)

The summary shows:

- **Filament, Color and Remaining** are three fields in one row. Tap **Filament** to pick the brand and product (for example **Polymaker PolyTerra**), **Color** to open the color view, and **Remaining** to type how much is left. A field you changed reads **changed** until you save. Under them are the product's nozzle and bed temperatures.
- Beside the temperatures, **Reset to Tag** appears when the slot differs from the spool's RFID or NFC tag, and **Use Measured** when a sensor has measured the spool's color (with its TD when known).
- **Lane Settings** (named for your system, such as **Gate Settings**) says which tool number loads the slot and what happens when it runs out, for example **Assigned T0 · Pauses on runout**. Tap it to change either: see [Lane Settings](#lane-settings). It only appears where one of them can be changed.
- **Spoolman Details** appears on a slot linked to a Spoolman spool.
- **Remove**, **Choose Spool** and, with a label printer set up, **Print Label** sit at the bottom. Once you change something, **Save** takes their place.

On a printer with more than one slot, a strip of slot chips sits above the fields; tap one to edit that slot. If you have unsaved changes, HelixScreen asks **Discard changes?** first.

**To change how much is left:**

1. Tap **Remaining**, then type the grams left, or tap a preset (250, 500, 750 or 1000 g).
2. Tap **Save**.

If HelixScreen doesn't know the weight, it shows a full spool: a full spool of the slot's size, or a full 1 kg spool when the size isn't known either. Set the real weight when you can, because [filament tracking](filament-tracking.md#how-remaining-weight-is-estimated) counts down from it.

A slot that has a spool assigned but whose sensor reads empty still opens on its summary, noted **Not loaded**.

### An empty slot

A slot with nothing assigned opens on its empty page. It shows the spool the slot last held, faded, for example **Lane 3 is empty** and **Last held: Polymaker PolyTerra**. A slot that senses filament but has no filament type set reads **Lane 3 has no filament type set**.

- **Same Filament, New Spool** starts a full 1 kg spool of the filament the slot last held. This is the quickest way to reload after a spool runs out. Nothing is written until you tap **Save**.
- **New Spool** starts a blank full spool for you to describe.
- **Choose Spool** opens **My Spools**: see [Putting in a different spool](#putting-in-a-different-spool).
- **Remove** appears when the empty slot still remembers its old spool: see [Clearing a slot](#clearing-a-slot).

### Putting in a different spool

**My Spools** opens to fill a slot from **Choose Spool** in the slot's menu, or from **Choose Spool** in the slot's editor (on an empty slot or a summary). The external spool's menu and a dryer place open it the same way. A chip beside the title names the place, for example **For Lane 3**.

With Spoolman, the list holds your Spoolman spools, most recently used first. With a local spool registry it holds those spools. With neither, it holds the filaments this printer's slots have held lately. Search, the location filter, **Scan** and **New Spool** work as they do when browsing.

Each row shows the spool's name, its number, how much is left and when it was last used. The spool already in this place is at the top, marked **Current**.

**To put a listed spool in the slot:**

1. Tap **Use** on its row. Or tap the row for its menu, where **Use for ...** is the first entry.
2. The spool goes in at once, with no **Save**, and the list closes. A message names the slot and the spool. Tap **Undo** on that message to put the slot back as it was, or **Print Label** where a label printer is set up.

A list built from lately held filaments has no menu: tapping a row is the same as **Use**. While the editor has unsaved changes it offers no **Choose Spool**: save or discard them first.

**A spool that is in another slot**, or is the external spool, says so on its row, for example **in Lane 2**. Tapping **Use** moves it: HelixScreen clears the other slot first, and puts the spool in this one only once that slot let go, so one spool is never in two slots at once. **Undo** on the message puts the spool back where it was. A spool feeding the current print reads **in Lane 2, feeding the print**, and its **Use** is grayed out until the print ends.

**A spool that isn't listed:**

1. Tap **New Spool** on the list. The slot's editor opens on a new full 1 kg spool.
2. The [Filament page](#the-filament-page) opens: pick what the spool is. Then tap a color on the form; the circle at the end of the row opens the color panel.
3. Set its weight if it isn't a full 1 kg. A size under **Full spool of** on the keypad sets both the size and what is left.
4. With Spoolman set up, tick **Add to Spoolman** to add the spool to Spoolman as well, or leave it unticked to keep the spool on this slot only. With a label printer set up, tick **Print label** to print the spool's label when you save: see [Labels for New Spools](label-printing.md#labels-for-new-spools).
5. Tap **Save**. **Save** stays off until the spool has a filament, a color and a material, and the line above it says which is missing.

### The Filament page

Tap **Filament** on the summary to say what the spool is.

The page has three lists side by side: material, brand and product. On a portrait screen the materials are a row above the other two, scrolling sideways.

![The Filament page with PLA picked: materials on the left, brands in the middle, that brand's products on the right](../../images/user/filament-page.png)

1. Pick the **material** on the left. It opens on **All**. A material keeps its whole family, so **PLA** also keeps PLA-CF and Silk PLA, and shows only the brands that make it. Tap **All**, or the material again, to see everything.
2. Pick the **brand**.
3. Tap the **product** on the right. The page closes and the summary takes the product's material and temperatures. The **star** at the right of a product makes it a [favorite](#favorite-filaments) without picking it.

A product names its material at the right, unless it is the one you picked. **Search brand or product...** narrows the lists further.

The brands this slot holds come first, then those on your other slots, then recent picks and [favorites](#favorite-filaments). **Generic** holds the plain material types, such as PLA or PLA-CF. A brand only your Spoolman spools have is listed too, with their filaments.

- **+ New Filament**, last under a brand: type its name, material and temperatures, then tap **Use Filament**. It starts with the material you picked.
- **+ New Brand**, last in the brand list: the same, with a new brand. While searching it carries your text over.
- **SpoolmanDB** appears in the brand list when a search finds filaments there. A pick fills color, temperatures, size and empty weight.

Back closes the page without picking. Nothing is written until you tap **Save** on the summary.

A slot with no filament picked yet reads **Not set**.

**The color panel** opens when you tap **Color** on the summary. Its header shows the color's name and hex code, with a **Grid | Sliders** switch. **Grid** is a block of filament colors, grays first, then ten hues from light to dark. **Sliders** has Hue, Saturation and Brightness, each with **-** and **+** for fine steps, and a **Hex** button to type a color code. With Spoolman, a row of **color chips** offers the colors Spoolman has for the product you picked (for example **Clear** or **Galaxy Black**); tap one to use that color, and the spool is saved under that Spoolman filament. A product with no matching records shows no chips. Under either view sits **Recent**, led by the colors on your printer's slots; to remove recent colors, press and hold one, tap each color to remove, then tap **Done**.

Tap **Confirm** to keep your pick. Back drops it. The color is written when you tap **Save** on the summary.

**Multi-color spools.** Where the slot can store several colors (the filament system keeps HelixScreen's own slot record, the slot is linked to a Spoolman spool, or it is the external spool, which any spool can use), the color panel has a dropdown above the picker that reads **Single** for a one-color spool. Choose **Gradient** (the color changes along the filament) or **Coaxial** (the colors run side by side, as in dual-color silk) to add a second color; switching between the two keeps the colors. The row then shows each color as a dot: tap a dot to edit that color in the picker below, press and hold to remove it, and tap **+** to add one, up to four. Choose **Single** to go back to one color, the one you were editing. Removing colors down to one makes the spool single-color again. On a slot that can keep only one color, a multi-color spool shows its first color, and picking a color replaces all of them. A linked Spoolman spool saves its colors and Gradient or Coaxial to its filament in Spoolman.

**Translucent and clear spools.** HelixScreen draws a translucent or clear filament in its color over a light checkerboard, the way image editors show see-through areas, so clear PETG no longer looks like plain white and a translucent red still reads as red. Every place that shows the spool uses the same look: the spool drawings, the unit pictures, the lane swatches and the small color chips. Where the same color panel offers **Single**, **Gradient** and **Coaxial**, it also has a **Translucent** checkbox on that row. Check it for a clear or see-through filament; like other changes, it is kept when you tap **Save**. A slot linked to a Spoolman spool saves it into the spool's filament color in Spoolman (as an 8-digit color code with transparency), so other Spoolman clients see it too. The Snapmaker U1 saves it in the head's own filament record; on a head holding a Snapmaker RFID spool the checkbox is disabled with a **from tag** pill, because the tag states the spool's transparency and the printer takes no edit to that record. HelixScreen also sets it by itself when the printer, a Snapmaker RFID tag, or Spoolman already reports the filament as transparent.

**From tag.** On systems that read the spool's RFID or NFC tag, a small **from tag** pill marks temperatures that came from the tag.

**Materials your printer accepts.** On printers whose firmware only accepts its own list of materials (the AD5X, for example), the editor only offers materials on that list. The slot's current material still shows if it is off the list.

### Favorite filaments

Tap the **star** on a product's row, on the [Filament page](#the-filament-page) or in the full filament catalog (press and hold a material preset button: see [Reassigning a Preset's Filament Type](temperature.md#reassigning-a-presets-filament-type)). A filled star marks a favorite; tap it again to remove it.

- **Favorites** is the first row of the Filament page's brand list, listing your starred products. A spool with nothing picked yet opens on it.
- The catalog's vendor list leads with a **Favorites** section, and favorites float to the top of their own vendor's list.
- Favorites belong to the screen, not the printer, so every printer you switch to shows the same ones.

![The Filament page with Favorites picked, its starred products on the right](../../images/user/spool-editor-favorites.png)

### Lane Settings

Tap the **Lane Settings** row on a slot's summary to set what the slot does. Your picks are saved with the spool when you tap **Save** on the summary; leaving without saving keeps the slot's settings as they were. If the printer refuses a change, HelixScreen says why, puts that setting back, and leaves your spool changes unsaved so you can tap **Save** again.

- **Assigned Tool** is the tool number that loads this slot. On a printer with several toolheads, which head the slot feeds is set by its hardware, not by this number. It appears where HelixScreen can set it, such as on AFC, Happy Hare and the QIDI Box. See [Assigned Tool](#assigned-tool).
- **Runout Backup** is the slot that takes over when this one runs out mid-print (Endless Spool). See [Endless Spool](#slot-context-menu) above for which slots can be picked.
- A line under them says what a runout of this slot will do, for example **When this spool runs out, printing continues from Lane 4.**, and why the printer won't switch spools when it can't.

If the printer refuses a setting, a message says why and the setting goes back to what it was.

### Spoolman Details

**Spoolman Details** on the summary, on a slot linked to a Spoolman spool or a spool being added to Spoolman, opens the spool's **Spool size (g)**, **Empty spool (g)**, **Price**, **Location**, **Lot/Batch Nr** and **Notes**, plus **Print Label** when a label printer is set up. **Save**, on this page or on the summary, writes them to the spool in Spoolman together with your other changes.

### Clearing a slot

**Remove** takes the spool off the slot and needs no Spoolman connection. The slot menu has the same button (see [Slot Context Menu](#slot-context-menu)).

1. Tap **Remove**. HelixScreen asks **Clear Lane 3?** and explains that the slot forgets the spool while nothing is unloaded.
2. If the slot holds a Spoolman spool, the question also offers **Spool is empty, archive it in Spoolman**. It is ticked for you when the spool ran out or has less than 20 g left. Leave it ticked to archive the spool in Spoolman, or untick it to keep the spool in your inventory.
3. Tap **Clear**.

The editor stays open on the slot's empty page, so **Same Filament, New Spool** starts a fresh spool straight away. The spool is archived only once the slot has really been cleared: if the clear is refused, nothing is archived. **Remove** is grayed out on the slot feeding the current print, with the reason beside it.

### Adding a slot's spool to Spoolman

A spool you describe by hand is added to Spoolman when you save it with **Add to Spoolman** ticked. The box starts unticked. It sits above **Save** while you edit a new spool and Spoolman is set up.

1. Start a new spool (**New Spool** or **Same Filament, New Spool**), or describe the slot's spool, and tick **Add to Spoolman**.
2. Tap **Save**. HelixScreen adds the spool to Spoolman as you described it and links the slot to it. If Spoolman already has an unused spool of that filament that no slot holds, it asks **Use an existing spool?**, naming the spool and how much is left: **Use #N** puts that spool in the slot, **New spool** adds a new one. When several match, the one with the least left is offered. If the offered spool was taken meanwhile, nothing is saved and your changes stay on the page.
3. The summary now shows the Spoolman icon in the title. From here on, Spoolman tracks the spool's weight.

With Spoolman set up, the color panel shows **color chips** for the picked product's Spoolman records; pick one and the new spool is filed under that record. With a label printer set up, tick **Print label** to print the new spool's label: see [Labels for New Spools](label-printing.md#labels-for-new-spools).

Spoolman needs a brand, a material and a color. If one is missing, a message says which, for example **Spoolman needs a brand for this filament.** Pick it and try again.

### Saving

1. **Save**, on the summary and on the Spoolman Details page, lights up once something has changed, including a change on the Lane Settings page. Everything you change stays on one draft until you tap it, except putting in a spool from the list or a scan, which goes in at once.
2. If the slot is linked to a Spoolman spool and you changed its material, brand or color, HelixScreen asks **Different filament?**: **Update in Spoolman** points the spool at the matching filament in Spoolman (creating it if needed; a filament record other spools share is never edited), and **Unlink, keep on this slot** keeps your changes on the slot only and removes the Spoolman link.
3. The editor closes once the printer has the new details, and a message names the slot and the spool, with **Undo**. The form is locked while the save runs. While the printer is busy loading or unloading, a line above the spool says the save waits for it, for example **Saves when the load on Lane 2 finishes.** A save that is still talking to Spoolman finishes even if you leave the screen. Opening the same slot again before it finishes shows **Still saving this spool…**; try again in a moment.

**Scan Label** at the top of the summary or the empty page (when Spoolman is set up) scans a spool's QR label. The scanned spool goes into the slot at once, with **Undo** in the message. **Scan** on **My Spools** opens the scanned spool's menu instead, with **Use for ...** first. It is refused while you have unsaved changes. The scan reads from a barcode scanner when one is attached, else from the camera chosen under **Camera for scanning labels** in the barcode scanner settings, else from the printer's camera; only the printer's own camera lowers the bed to bring the spool into view.

Tapping Back with unsaved changes asks **Discard changes?**. If another spool appears in the slot while you have unsaved changes, your changes are dropped and a message names both spools. Leaving the editor by going home, losing the connection or switching printers drops them too, with the message **changes not saved**.

**When a save doesn't go through**, a line above the spool says why and the editor keeps what you entered, for example **Not saved: the printer did not confirm it. Try again.** When a save is only partly done, a message says what did and didn't save:

- **Saved on this printer only: Spoolman is offline.** The slot has the new weight or color; the spool's record in Spoolman does not.
- **Saved on this printer only. Spoolman is offline, so price, location, lot and notes stay here unsaved.** The slot's own changes are saved; the Spoolman Details fields stay in the editor for when Spoolman is back.
- **The spool was added, but the lane didn't take it**, or **The spool's record was saved, but not the lane**, followed by the reason.
- **This spool's details haven't loaded from Spoolman yet. Try again.** The Spoolman Details fields have nothing to save into yet. Nothing is lost; tap Save again in a moment.
- **Saved to Spoolman, but the spool's price, location, lot and notes didn't save.** Everything else was saved.
- **Spoolman saved the price, location, lot and notes, but not the rest. Nothing else changed on this printer.**
- **Spoolman is offline, so brand and material can't be saved.** A linked spool's brand and material come from Spoolman, so they wait until it is reachable.

**Spoolman spools in more than one place.** One physical spool can't sit in two places, so a spool linked to a slot is moved, not copied, when you use it somewhere else. The external spool counts as a place too: putting its spool in a slot empties it. **Undo** puts both back. The External Spool editor treats every spool linked to a slot the same way. Linking a spool to a slot also decides which spool Spoolman charges when that slot is loaded: see [Which spool Spoolman charges](filament-tracking.md#which-spool-spoolman-charges-on-a-multi-filament-system).

> **Adding brands and products from a file.** The catalog can be extended or corrected by editing `user_filaments.json` instead of using the screen. See [Editing materials and brands by hand](settings/printing.md#editing-materials-and-brands-by-hand).

> **Characters a material may not contain.** On the Creality CFS, a material name may use only letters, digits, spaces and `+ - _ . ( ) /`. Any other character is refused before anything is sent, and the message says nothing was saved and lists the characters a material may use. On the Anycubic ACE Pro, a material name with `%` or an apostrophe is refused the same way, and the message names the character the ACE can't store. Rename the material and save again.

> **Material names with punctuation or spaces.** On AFC and Happy Hare the material is stored
> by the firmware itself, so the name has to be something Klipper accepts. Names like `PLA+`,
> `PA6-CF`, `PETG-CF` and `Silk PLA` all save correctly. If a Spoolman spool's material name
> contains something HelixScreen cannot send (a semicolon, a quote, a backslash, or a
> non-English character), the save tells you so: everything else - color, weight, Spoolman
> link - is still saved, and renaming the material in Spoolman using letters, digits, spaces
> and `+ - _ . ( ) /` fixes it.

## Where Lane Information Comes From

Every piece of information on a lane - color, material, brand, spool name, remaining weight - can arrive from more than one place: you edit it on the screen, the printer's firmware reports it, or a linked Spoolman spool carries it. HelixScreen remembers which source said what, and the more trustworthy source for each field wins, rather than whichever wrote last:

- **A color you pick yourself beats the linked spool's.** The spool record says what the vendor sells; your pick says what is actually loaded in that lane right now. The color name you chose travels with it, so a swatch is never labeled with a different color's name.
- **A spool linked from Spoolman owns its brand, material and spool name.** While Spoolman is unreachable those fields are read-only in the editor - the picker shows the spool's own values instead of letting you type over what the server will replace anyway. The spool's remaining weight also comes from the server.
- **Your edits are marked as yours in the record the printer shares with other tools**, so Mainsail, OrcaSlicer or a macro refreshing that record does not wipe what you entered.
- **A reading that leaves a field out leaves it standing.** A status frame that says nothing about, say, brand keeps whatever another source already knew.

**Swapping a spool is noticed, even with the screen off.** Each lane remembers a fingerprint of the spool it held, so a spool swapped while HelixScreen was not running clears the old spool's edits instead of painting them onto the new one. This works on the QIDI Box, on the Creality CFS (including community Kalico-based CFS setups; see [RFID Detection](filament-cfs.md#rfid-detection) for the swaps it can't see), and - by RFID tag - on the Snapmaker U1.

### AD5X with Kiln OS 1.12 or later

> Added in 1.2.

On an Adventurer 5X running Kiln OS 1.12 or later, Kiln writes the lane records itself, and HelixScreen sends your edits to it instead of writing the records. A few things follow:

- **Edits go to Kiln in one command.** Saving a lane sends its type and color together with the spool, brand, product name and, when you changed them, the bed and nozzle temperatures. Anything Kiln does not hold (a color name, a catalog pick, weights, notes) stays in a private record HelixScreen keeps for itself.
- **A lane edit waits for Kiln to answer first.** Shortly after HelixScreen connects it asks Kiln how it handles lane records. Until the answer arrives, saving a lane is refused with **Still reading the printer's lane records** on one line and **Try again in a moment.** on the next If Klipper is restarting, HelixScreen asks again once it is ready.
- **Some characters are left out when sending.** Kiln refuses an apostrophe or a percent sign, and Klipper cannot carry double quotes, backslashes, `#`, `;`, `*` or any character outside plain ASCII (accented letters, for example). These are dropped from what is sent (a brand typed as "Bob's" goes to the printer as "Bobs"). HelixScreen keeps showing your full text on the lane. A nozzle temperature outside 150 to 350 is not sent.
- **Lanes past four keep their details.** With an IFS Jacker, lanes five and beyond (up to sixteen) appear in groups of four (**IFS 1**, **IFS 2**, and so on). Kiln's spool, brand and name for those lanes are shown and kept the same as for the first four.

On Kiln before 1.12, and on the other AD5X firmwares, nothing changes: HelixScreen writes the lane records itself.

When filament goes into a lane and the printer can't tell which spool it is, HelixScreen asks whether it is the same spool as before. To stop the question and keep the lane's details, turn off **Settings > Printing > Ask if it's the same spool**.

## Assigned Tool

Separately from Filament Mapping, some filament systems keep their own table of which slot each tool prints from, and it stays in place from one print to the next. Where HelixScreen can write that table (such as AFC, Happy Hare and the QIDI Box), you set it in the spool editor:

1. Tap a slot and choose **Edit Spool**.
2. Tap the **Lane Settings** row on the slot's summary.
3. Pick the tool number in **Assigned Tool**.
4. Go back to the summary and tap **Save**.

The row is left out where the system keeps no table HelixScreen can write, such as the Snapmaker U1 and the ACE. If your system refuses the change, the row is grayed out with the reason under it. The tool badges in the slot view show the result.

Filament Mapping is chosen per print, from the file you are about to print. Assigned Tool is the printer's standing table, which a print uses when nothing maps it otherwise.

## Tool Map

The **Tool Map** screen edits the printer's standing tool-to-slot table and its Endless Spool backups together. Changes are held as a draft and sent to the printer in one batch when you tap **Apply**. Open it from **Tool Map** (**Remap tools and Endless Spool backups**) on the [Multi-Filament System Management](#multi-filament-system-management) screen. The row appears where HelixScreen can change the tool table or the Endless Spool backups: Happy Hare, AFC, the QIDI Box, a stock Creality CFS, an AD5X that has a tool table, and tool changers. It is hidden when neither can be changed.

The screen has up to two pages, switched with **Tools** and **Runout** at the top. A switch appears only when both pages can be edited; otherwise the screen opens on the one that can.

- **Tools** shows one cell per tool: the tool name (T0, T1 and so on), the color of the slot it feeds, that slot's number on the color and its material underneath. Tap a cell to open a picker titled **T3 feeds** and choose the slot. The tool loaded now has a ring in the primary color. A tool that points at an empty slot shows a warning mark. An empty slot shows only an outline and reads **Empty**; a slot that is empty but remembers its spool shows that spool dimmed, as the slot view does. The slot picker draws them the same way.
- **Runout** shows one cell per slot, with its backup on the color. Tap a cell to open its picker. The text beside the page switch says how to read it:
  - On AFC and any system that gives each slot one backup, the picker is titled with the slot's name and **backup** (for example **Lane 2 backup**), the number on each color is its backup, and **No backup** clears it.
  - On Happy Hare, slots are grouped: **Spools with the same letter take over from each other on runout.** The picker is titled with the slot's name and **runs out into** (for example **Gate 2 runs out into**); choosing a slot puts this one in that slot's group, and **On its own** takes it out of its group.

A cell with a ring in the warning color differs from what the printer would have by default. On the Tools page that means a tool pointed somewhere other than its configured slot. On the Runout page it means a slot whose backup you changed in this draft.

The buttons in the header:

- **Undo** steps back one edit.
- **Reset** stages the printer's configured defaults, so you can look at them and still **Apply** or **Undo**. See below for what it restores on Happy Hare. It is shown on Happy Hare only: the other systems keep no defaults HelixScreen can read.
- **Apply** sends everything that changed and closes the screen, with **Tool map applied**. It is grayed out until something differs. If the printer refuses, a **Tool map not applied** message says why and the draft stays open.
- **Back** closes the screen. With unsaved edits it asks **Discard changes?**

If someone else changes the tool map on the printer while the screen is open, **Apply** asks **The printer's map changed**. **Apply** replaces the printer's map with yours; **Reload** drops your draft and starts again from the printer's map.

**On Happy Hare**, a tool can point at any slot, and several tools can share one. Apply sends one `MMU_TTG_MAP` for the tools and one `MMU_ENDLESS_SPOOL` for the groups. **Reset** restores the map and groups from Happy Hare's own configuration. Happy Hare 4 keeps them as `default_ttg_map` and `default_endless_spool_groups`. Happy Hare 3 keeps them as `tool_to_gate_map` and `endless_spool_groups`, and Reset reads those. If the configuration does not list one of them, Reset uses one tool per slot and each slot on its own. Version 3 also ignores group changes while Endless Spool is off, so Apply refuses them with **Endless Spool is turned off** and **Turn Endless Spool on, then edit the backups**. Version 4 keeps the groups either way.

**On AFC**, a slot answers to exactly one tool, so pointing a tool at a slot that another tool uses hands the slot you left to that other tool. The cells show the swap as soon as you pick.

## Statistics

**Statistics** on the [Multi-Filament System Management](#multi-filament-system-management) screen shows what the filament system has counted over its lifetime and its service counters. The row shows a red badge, for example **2 over limit**, when a counter is past its limit. It appears on **Happy Hare** and **AFC** once they have statistics to show; a system that keeps none has no row. The screen groups its rows, and leaves out a group with nothing in it:

- **SERVICE COUNTERS** are wear counters, each with a **Reset** button. A count against its limit, such as **9800 / 10000**, sits in a colored pill: gray while it is fine, amber when it is close to the limit, red once it is over. The system's own advice shows under the name, for example "Inspect/replace filament cutting blade". **Reset** asks **Reset this counter to 0? Do this after servicing the part.**; use it after you have serviced the part.
- **TOTALS** are the lifetime counts the system keeps, such as **Swaps**, **Loads**, **Unloads**, **Load errors**, **Unload errors**, **Pauses**, **Time paused** and **Swaps since a problem** (with the best run in parentheses, when the system keeps it).
- **AVERAGE SWAP TIME** is the average seconds a swap spends in each phase, such as **Unload**, **Load**, **Purge** and **Total**.
- **LOADING HEALTH** has one row per slot: a grade from **Perfect** down to **Terrible**, the slip as a percentage (it needs an encoder), and the number of failed loads and unloads. A slot with only a load count shows **12 loads**.

When a counter crosses its limit while HelixScreen is running, a warning says **<counter> is over its service limit**, followed by the system's advice. A counter that was already over when HelixScreen connected does not raise it.

**On Happy Hare**, the counters are the ones Happy Hare keeps itself, such as **Cutter blade cuts**, **Servo down moves** and **MMU restarts**, plus any others it defines. A counter is over its limit when it is above the limit. Reset sends `MMU_STATS COUNTER=<name> RESET=1`. The totals, swap times and slot health come from Happy Hare's saved statistics, and slip needs an encoder.

**On AFC**, the counter is **Cutter blade cuts** for each extruder (the extruder's name is added in parentheses when there are several). The limit is AFC's `tool_cut_threshold`, 10000 by default, the pill turns amber 1000 cuts before it, and the blade counts as over at the limit itself. Reset sends `AFC_CHANGE_BLADE` for that extruder. The screen refreshes when it opens and after each print.

## Path Sensors

The **Path Sensors** screen shows the reading of every sensor on the filament path, so you can see what the drawing is based on. Open it from **Sensors** at the top of the [Multi-Filament System Management](#multi-filament-system-management) screen, or by tapping the "!" on the filament path. The row shows the sensor count and how many are disabled, for example **8 sensors · 1 disabled**, and turns amber while a disagreement is showing. It is hidden when the system publishes no path sensors. It appears on **Happy Hare** and **AFC**.

Each sensor has a row titled by where it stands, with the firmware's name for it under that: **Gate 2 entry** and **Gate 2 exit** (**Lane 2** on AFC), **Hub output**, **Extruder entry**, **Toolhead** and, on AFC, **Toolhead exit**. The state reads **Filament**, **Empty** or **Disabled**, or **Homing** while a homing move is seeking that sensor. A row in amber is the sensor that disagrees with where the system thinks the filament is, and a banner above the list says which way: **<sensor> reads empty, but the filament should be past it.** or **<sensor> sees filament the system does not expect there.**

Tap the **(i)** at the top of the screen for a short legend of those colors.

A sensor the firmware lets you turn off has a switch on its row. A disabled sensor is ignored until you switch it back on, and Happy Hare remembers the choice. The switches appear on **Happy Hare 4**. Happy Hare 3 and AFC show the readings only.

## Pause Countdown

When a **Happy Hare** pause holds the print, a line in the warning color counts down to what happens next: **Heater off in 9:59** while the hotend heater is still on, then **Idle timeout in 19:50:01** while Klipper's idle timeout runs. It shows on the paused print's status card and in the filament system's recovery popup, and takes no room when nothing is counting. It needs Happy Hare 4.3, which reports the deadlines; with 4.2 a pause shows no countdown.

## The Toolchange Line

On the print status screen, the tool-change count (for example **2 / 5**) names the lane a change is loading while the change runs: an arrow, that lane's color and its tool, such as **2 / 5** followed by an arrow, the lane's color and **T3**. On **Happy Hare** it follows the tool Happy Hare reports it is loading, so it is right even when several tools share one slot. Without a tool-change total from the slicer, the arrow and tool show on their own. A lane no tool maps to shows nothing. The smallest screens leave the line off.

## Multi-Filament System Management

Tap the **gear** in the panel header to open **Multi-Filament System Management**, the screen for advanced controls. Its top section, **Quick Actions**, has the buttons below, and **Status** and **Details** at the bottom describe the system's state:

- **Home**: Return the AMS to its home position. Sends `MMU_HOME` on Happy Hare (which unloads any loaded filament first) and `AFC_RESET` on AFC. Unlike the sidebar's Reset, it does not clear the error message first.
- **Recover**: Attempt to recover from an error state. On Happy Hare this runs `MMU_RECOVER`, which tells Happy Hare what is really selected and loaded when its tracking has gone wrong; nothing moves. A dialog asks which gate is actually selected (it starts on the current one; you can also pick **Bypass**, or **Keep current** to leave the gate alone) and whether filament is loaded (**Detect automatically**, the default, lets Happy Hare check its sensors; or choose **Loaded** / **Unloaded**). HelixScreen then sends `MMU_RECOVER` with only what you set: `GATE=` or `BYPASS=1`, plus `LOADED=1` or `LOADED=0`. On AFC, Recover sends `AFC_RESET`, the same as Home. Home and Recover are grayed out on systems that have no such command.
- **Abort**: Cancel the current operation immediately. It is available only while something can be stopped, including work the screen does not draw as an operation, such as an AFC eject queue. With nothing running it is grayed out, so nothing is sent to the printer. It is also grayed out during a load or unload you started from this screen, except on the systems listed under **Cancel** in [The sidebar](#sidebar).
- **Bypass Mode**: Toggle direct-feed mode (if supported by hardware). The toggle refuses while a filament operation is running, and on AFC and Happy Hare, while filament is still loaded - unload first. Other systems unload it for you. When a hardware sensor owns the bypass, this row becomes a read-only "Controlled by hardware sensor" indicator instead of a toggle. If your machine has no bypass according to its firmware, an **Enable Bypass Controls** toggle appears here instead - see [When Bypass Doesn't Appear](#when-bypass-doesnt-appear)
- **Auto-Heat on Load**: An information row reading **On** on systems whose firmware heats the nozzle by itself when it loads filament (AFC, the Creality CFS, the Snapmaker U1, QIDI, the AD5X IFS, INDX and tool changers that feed filament themselves). There, HelixScreen leaves the heating to the firmware. Hidden on systems without it.
- **Always Show Bypass Spool**: Keep the external spool visible on the filament path even while bypass is disengaged (AFC systems only)
- **Keep Spool Info on Eject**: When a lane is emptied, keep its spool details so reloading the same spool after maintenance needs no re-selection (on by default). Turn it off to start fresh when a lane empties. Shown only where HelixScreen's own record is all the printer knows about a lane's spool: tool changers (including MedusaHC and INDX), OpenAMS without `[openams_spoolman]`, and the ACE without the ACEPRO driver. Elsewhere the printer's firmware holds the spool and decides what an eject keeps; on AFC the same row switches AFC's own `remember_spool` for every lane.
- **Link Spools from Tags** - When a spool whose tag names a Spoolman spool is put in a slot, link the slot to that spool (on by default). Shown on systems whose tags can carry a Spoolman spool number (Creality CFS) when Spoolman is set up. See [Tags and Spoolman](filament-cfs.md#rfid-detection).
- **Sensors**: Above Quick Actions, when the system publishes path sensors (Happy Hare, AFC). Opens the [Path Sensors](#path-sensors) screen.
- **Endless Spool**: Turns the firmware's own runout switching on or off, on systems whose firmware takes the switch (Happy Hare, the ACE, the Creality CFS and the Snapmaker U1; this is the Creality CFS's Auto-Refill and the U1's Auto-Replenish).
- **Reset Endless Spool**: Clear every slot's backup at once, so a runout stops the print until you set up Endless Spool again. Only appears on systems whose Endless Spool backups you can edit here (AFC, and Happy Hare unless it builds its groups itself); hidden on the others, which manage it in firmware. Asks you to confirm before clearing. See [Endless Spool and Runout Backup](#slot-context-menu) above.
- **Tool Map**: Opens the [Tool Map](#tool-map) editor for the tool-to-slot table and the Endless Spool backups, on the systems that section lists.
- **Status** and **Details**: at the bottom. Status is what the system is doing now. Details lists facts it publishes, such as the firmware version, and is hidden when there are none.
- **Unit Type**: The drawing HelixScreen shows for a unit. **Automatic**, the default, draws what the system reports. Some setups report nothing that names their hardware, for example Happy Hare on a QIDI Box running a community config, so the unit is drawn as a plain tray; pick the real unit here (QIDI Box, Box Turtle, EMU and so on; **Box Turtle 1.1** draws the newer black-and-gold Box Turtle, which Automatic never picks) to draw it as that hardware on the unit cards and the unit's page. Only units drawn with your unit's number of slots are listed. With several units, pick which one first in **Unit**, which starts on the unit you were viewing. The choice is saved for this printer and changes only the drawing, never how HelixScreen drives the system. It follows the unit's name as your system reports it: units that share a name share a drawing, and a unit renamed in its configuration starts again from Automatic.
- **Colors**: For a printed unit, such as a Box Turtle, the colors it was printed in. Pick **Original**, a preset or **Custom**, or tap a swatch: **Frame**, **Accents** or **Panels and Corners**. Only the parts the drawing paints have a swatch. You can also press and hold the unit's drawing on its page to jump here.

Below the top-level controls, **device-specific settings appear as expandable sections** that vary by hardware. Tap a section to open it; inside you'll find buttons, on/off toggles, and sliders for that group, and changes apply immediately.

**AFC (Box Turtle and friends)** exposes the richest set, organized into sections:

| Section | What's inside |
|---------|---------------|
| **Setup** | Run Calibration Wizard, Bowden Length, LED toggles (system + per-toolhead), Quiet Mode |
| **Speed** | Forward and reverse move-speed multipliers |
| **Toolhead** | Calibrate Toolhead, then the sensor-to-nozzle, unload, and post-sensor clear distances (per tool). **Calibrate Toolhead** walks you through measuring the sensor-to-nozzle and unload distances and the cutter retract, with AFC asking each question on screen. It appears only when your AFC version has that calibration |
| **Maintenance** | Test All Lanes, Change Blade, Park, Clean Brush, Reset Motor Timer |
| **Hub & Cutter** | Cutter enable, cut distance, hub bowden length, assisted retract |
| **Tip Forming** | Ramming volume, unloading start speed, cooling-tube length and retraction |
| **Purge & Wipe** | Purge enable/length, brush-wipe enable |
| **Print Behavior** | Unload at end: unload the filament when a print finishes |

**Happy Hare** groups its controls into Setup, Speed, Toolhead, Accessories and Maintenance. A few worth knowing:

- **Load Extruder** and **Unload Extruder** (Maintenance) run only the extruder part of a load or unload, for filament that is already at the toolhead. Happy Hare heats the nozzle for them. Not available during a print.
- **Motors** (Maintenance) switches the MMU's motors on or off. Switching them on does not home the MMU.
- **Refresh Spoolman** (Accessories) asks Happy Hare to re-read its spool details from Spoolman. Grayed out when Spoolman support is off in Happy Hare.

**Happy Hare 4** adds these to Accessories:

- **Sync Feedback**: Buffer-driven gear speed control, with **Save Autotuned Rotation** and **Reset Sync Feedback** (grayed out with **Sync feedback is off** while it is off) and **Neutralize Tension** (grayed out until filament is loaded).
- **Release Buffer Spring** moves the gear until the buffer rests on its spring. It appears only when the unit has a proportional buffer with a spring, and is grayed out until filament is loaded.
- **FlowGuard**: **Pause the print on a clog or tangle.** It appears when Happy Hare reports FlowGuard. Happy Hare refuses it unless sync feedback is on or the unit has an encoder, so the row is grayed out with **Needs sync feedback on, or an encoder** otherwise.

Other systems show their own (usually smaller) set of sections, or none at all. **Statistics** sits below the sections when the system keeps statistics: see [Statistics](#statistics).

## On the K-Touch

The BigTreeTech K-Touch (ESP32) screen leaves out some of these screens to save space: Tool Map, Statistics, Path Sensors and the sensor marks on the filament path, the pause countdown, and the Happy Hare 4 controls under Accessories (FlowGuard, sync feedback and the rest), the Next load line and the Flow explanation.

## Tips

- When an AMS slot is actively loaded, its material information drives spool preset behavior: you'll see a spool preset button on the Filament and Temperature panels, and purge macros receive the correct temperature automatically. See [External Spool Configuration](filament.md#external-spool-configuration) for details.
- The filament path diagram at the bottom of the slot view is interactive: tap a slot's spool or tube to open its slot menu, and on printers with a toolhead per slot, tap another toolhead to [switch to it](#switching-toolheads-from-the-filament-path).
- During a load or unload, watch the step progress in the sidebar to track exactly where the operation is.
