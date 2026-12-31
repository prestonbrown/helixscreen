# Filament Drying and Humidity

Back to [Filament Management](filament.md). No heated box? You can [dry filament on the bed](temperature.md#drying-filament-on-the-bed).

---

Many filament materials absorb moisture from the air over time. Wet filament prints poorly - you may see popping, stringing, reduced layer adhesion, or a rough surface finish. Drying the filament before or during a print removes that moisture and restores print quality. Hygroscopic materials that benefit most include Nylon, PA-CF, TPU, and PETG; PLA is less sensitive but still benefits after long storage.

HelixScreen groups all of this into **boxes**. A box is one enclosure it can measure, heat, or both. What counts as a box depends on your hardware: a box can be a whole unit, a group of slots inside a unit, or a single lane with its own heater and sensor.

The home screen can show every drying cycle at a glance with the [Filament Dryer widget](home-panel.md#filament-dryer-widget).

> **A box is not a unit.** The slot range printed under the box name is the only thing that tells you which lanes that box covers. Read it before you start a dry.

## Supported Systems

| System | What you get |
|--------|--------------|
| **Anycubic ACE Pro** | Temperature, humidity, and drying (built-in heated chamber), whether HelixScreen talks to it directly or it runs under AFC. Under AFC, drying needs AFC's development (DEV) branch |
| **Bambu AMS on AFC** | Temperature and humidity. An AMS 2 Pro (up to 65 °C) or AMS HT (up to 85 °C) also dries, for up to 24 hours. Needs the [BridgeBox build](filament.md#bambu-ams-and-bmcu-on-afc) of AFC, and has not been tried on real hardware |
| **QIDI Box** | Temperature, humidity, and drying (PTC heater; QIDI PLUS4, Q2, MAX4) |
| **Happy Hare** | Temperature and humidity wherever sensors are configured, drying wherever a filament heater is. A setup with per-lane heaters and sensors reports each lane as its own box |
| **OpenAMS** | Temperature and humidity, and drying, for each unit whose firmware reports a sensor or offers a dryer. Under AFC, an OpenAMS unit's sensor is read but the dryer is not offered |
| **Snapmaker U1 with multiACE** | Temperature, humidity and drying for each ACE unit. A dryer can't be started while filament is moving |
| **Creality CFS** | Temperature and humidity, one box per unit. The CFS has no heater, so there is nothing to start |
| **Standalone dryers** | A dryer that is not part of a filament unit, such as the Flashforge VDS. See [Standalone Dryers](#standalone-dryers) |

Other AFC units (Box Turtle and the rest), AD5X IFS, a Snapmaker U1 without multiACE, and tool changers report no environment data at all, so nothing appears for them.

> **QIDI Box note:** QIDI firmware with the `box_extras` plugin times a drying cycle itself. On firmware without it, HelixScreen needs its helper macros on the printer: they turn the heater off when the time is up, even with HelixScreen closed. If they are missing or old, **Start** offers to install or update them.

## Opening a Box

On the **Filament** panel, any box with a reading or a heater shows a small badge beside its slots: a thermometer with the temperature, and a water drop with the humidity where a sensor exists. The drop fills up to the reading: nearly empty in a dry box, nearly full in a humid one. Tap the badge. That is the whole route - there is nothing to open under Settings.

What opens depends on how many boxes that unit has:

| Boxes | What you get |
|-------|--------------|
| One | That box's screen |
| Two to four of the same kind | That box's screen, with a tab per box across the top |
| More than four, or a mix of heated and unheated boxes | A list of boxes; tap a row to open one |

Each tab carries a small icon for the box it names, so you can tell which box is heating, which is waiting and which has finished without selecting it first.

A mix always goes to the list rather than to tabs, because a tab would hide the difference between a box you can heat and one you can only watch behind a selection you have to make first.

When the screen is showing fewer boxes than the printer has, a **View all boxes** line appears above the card. Tap it for the full list across every unit, with a count of units, boxes and dryers under the title. The list itself has no controls: each row gives the box name, its slot range, its current reading and a one-word status. Tap a row to open that box, where the controls are.

## Reading a Box

![The dryer page showing a unit's drawing and readouts on the left and the drying controls on the right](../../images/user/dryer-page.png)

*The dryer page: the unit and its readouts on the left, the drying controls on the right.*

The unit's drawing stands on the left, or its logo where HelixScreen has no drawing for it, with the readings under it. The controls are on the right. The title reads "*Unit* Dryer", or "*Unit* Humidity" for a unit that can only measure and has no heater. The line under the title gives the box's slot range.

- **Temperature** is always shown.
- **Humidity** is shown only where that box has its own humidity sensor. A box without one reads `--`, and the **Material Comfort** strip is hidden rather than guessed at. That is deliberate: with no humidity reading, a comfort verdict would be a made-up all-clear.
- **While a cycle runs**, the temperature reads current then target, a countdown gives the time left, and a progress bar fills. On a box whose firmware says what the cycle is doing (OpenAMS does), the status line reads "Heating to 55°C: 3:25 left" while the box climbs to its target and "Drying: 3:25 left" once it is holding.

The same rule reaches the status column in the box list: a box with a heater but no humidity sensor reads `--` there instead of a status word, and a box with no heater at all reads **passive**.

While a cycle runs, a soft halo behind the unit's drawing breathes. It is warm and brighter while the box climbs to its target, and muted and dimmer once the box is holding. With **Animations** turned off in Settings, the halo is drawn once and holds still. A unit shown by its logo has no halo.

A box with no heater says so on its own screen, and points you at a sealed dry box with desiccant instead.

The reverse case also shows up: a heated box with no sensor of its own still gets a badge, with a dash where the temperature would be, so its controls are still one tap away.

## Starting and Stopping a Dry

The controls are on the right of the box's screen:

1. **Pick a preset** from the dropdown. Each entry names a material with its temperature and time, like "PLA · 55°C · 4h", and fills in both fields below.
2. **Or set the values yourself.** Tap the temperature field or the hours field to bring up a keypad.
3. Tap **Start Drying**.

**Rotate spools** (ACE units and Bambu AMS under AFC, and Happy Hare 4 units with an eSpooler) turns the spools while they dry. On a Bambu AMS, AFC leaves them still while a lane has filament in the feeder.

While a cycle runs, the Start button reads **Stop Drying**, and it is also the cancel - there is no separate cancel button. Stopping is safe at any point: the heater goes off and the remaining time is discarded. There is no fan control.

### Changing a Running Cycle

The temperature and time fields stay editable while a cycle runs, and the time field is labeled with the hours left. Change a value, or pick another preset, and an **Apply** button appears beside **Stop Drying**. Tap it to send the change:

- Where your dryer can change a running cycle, the cycle is adjusted in place and a notice reads "Drying updated".
- Where it can't, HelixScreen asks "Restart drying?" and names the temperature and time it would use. Tap **Restart** to stop the cycle and start a new one with those values, or cancel to leave the cycle running. If you changed only the temperature, the new cycle runs for the time that was left, not the whole session again.

Three things about the fields are worth knowing:

- **The duration field is in hours.** A preset ending in "4h" puts `4` in the field. The field takes halves and quarters, so `4.5` is four and a half hours and `0.25` is fifteen minutes. The keypad shows two decimal places at most. Your printer still receives the time in minutes.
- **The temperature range is that box's range**, and it is printed in the field's own label - "Temp °C (35-65)". The keypad won't accept anything outside it. A preset whose usual temperature sits above the ceiling is shown and sent clamped, so a 70 °C preset on a 65 °C box reads 65 °C, and 65 °C is what runs.
- **Your last values come back.** HelixScreen remembers the temperature and duration you last started a dry with, per printer, and fills them in the next time you open a box.

**Target RH (Happy Hare 4).** A Happy Hare 4 unit with a heater adds a **Target RH** field beside the temperature and time: the relative humidity Happy Hare aims to dry the box down to, sent with the cycle when you tap **Start Drying**. Tap it to type a percentage on the keypad, up to 99%. Left empty, it sends no target of its own, and the field shows in gray the default your Happy Hare configuration sets (`heater_default_dry_humidity`), so you can see what the unit will use. Entering 0 empties it again. Other dryers have no humidity target, and the field is not shown.

Left alone, HelixScreen picks the preset that suits the filament in that box - the most conservative one, meaning the lowest drying temperature among the materials loaded there, so a mixed box isn't dried at the temperature its most tolerant spool would take. Type a value yourself and that stops for the rest of the visit; pick a preset by hand and it starts again.

## Choosing Lanes to Dry (Happy Hare 4)

On a Happy Hare 4 unit that has its own heater on every lane (an EMU-style build), the box's screen shows a **Dry** row of lane chips where the lane line would be, one chip per heated lane on that unit. Every chip starts selected each time you open the screen, which dries the whole unit exactly as before.

- **Tap a chip to leave that lane out** of the next dry, and tap it again to put it back. The last selected chip can't be cleared: a dry needs at least one lane.
- **Rotate spools** appears when the unit has an eSpooler. Turn it on and the selected spools are turned while they dry. Happy Hare only rotates a spool whose filament end has been pulled back out of the gate and fixed to the spool, and it warns in the console about any lane that isn't.
- **Stop Drying with some chips cleared** stops only the selected lanes, and the notice names them ("Stopped drying Gate 2, Gate 3"); the others keep drying. With every chip selected it stops the whole cycle.

To make room for the chips, the Material Comfort strip is hidden on the smallest screens (480x272); the humidity reading stays.

Happy Hare runs one drying cycle per unit, so pick your lanes before you tap **Start Drying**. A lane can't be added to a cycle that is already running: stop it and start again with the new selection. Apply changes the temperature and time of the running cycle, not which lanes are in it. On these units the button and the time left follow the unit's cycle, so a lane that isn't drying still shows **Stop Drying** while its neighbors are.

Each lane's part in the cycle shows on its spool on the **Filament** panel, as a small badge on the spool face:

| Badge | Meaning |
|-------|---------|
| Heat waves | Drying now |
| Clock | Waiting for a heater (Happy Hare limits how many lane heaters run at once) |
| Check mark | Finished |
| Cross | Stopped before it finished |

A lane that isn't part of a cycle has no badge. Shared-heater units, Happy Hare 3 and every other filament system don't show the chips or the badges, and dry exactly as they always have.

## Standalone Dryers

A standalone dryer is a dryer that stands beside the printer instead of belonging to a filament unit. HelixScreen reads one natively: the **Flashforge VDS**, through the community [ff-vds](https://github.com/DIEHARDave/ff-vds) Klipper module. It is detected by the module's `ff_vds` object, so the module has to be installed and running on the printer. Plugins can register other dryers too.

Where they show up:

- **Filament panel.** A **Dryers** entry appears when the printer has a standalone dryer and its filament system has no box of its own. Tap it. With one dryer you land on its screen; with several you get the list of every zone first.
- **Filament Dryer widget.** The home screen widget lists standalone dryers alongside the boxes and opens them when tapped.

A dryer's screen works like a box's screen, with a few differences:

- **Chambers.** The VDS has two chambers, **Chamber A** and **Chamber B**. Each is its own tab, with its own readings, cycle and controls.
- **Temperature and time.** The VDS takes 45-85 °C and 1 to 48 hours. The presets (PLA, PETG, ABS) come from the module's own configuration.
- **Keep dry.** A **Keep dry** chip starts drying on its own when the chamber gets humid. Turning it off while a cycle is running asks "Turn off Keep dry?", because that also stops the cycle. It can't be turned on while the dryer is offline or faulted.
- **Offline.** If the module can't reach the dryer, the screen reads "The dryer is not answering" and names the ff-vds setup page.

### Which Spool Is in Which Place

No dryer reports which spool sits inside it, so you tell HelixScreen. Tap the dryer's drawing to see its places, which read **Left** and **Right** where a chamber has two, or **Spool 1**, **Spool 2** and so on. Tap a place for these choices:

- **Assign Spool** picks a spool for that place through the spool editor.
- **Edit Spool** changes the spool already there.
- **Link to a Lane** (the noun follows your system, for example "Link to a Gate") makes the place follow one of your filament system's lanes. The place then shows whatever that lane holds now, color included, and changes when the lane does. This choice appears only when the printer has a filament system with lanes.
- **Clear** empties the place.

Once you have assigned any place, the unassigned ones are drawn as bare reels. The assignments are saved per printer in Moonraker's database, so they survive a restart. If a save fails, a notice reads "The dryer's spools could not be saved".

## Material Comfort

Where a box has a humidity sensor, a **Material Comfort** strip sits under the controls, a heading over two columns. It lists the materials loaded in that box, each with a verdict - **OK**, **Marginal** or **Too humid** - and the humidity ceiling that material is judged against, written as "PLA: OK (< 50%)". Materials differ enormously in what they tolerate: nylon and the high-temperature engineering plastics want a far drier box than PLA does, so the same reading can be comfortable for one spool and too wet for the one beside it. If none of the box's slots report a material, the strip falls back to the materials on your [temperature presets](temperature.md#reassigning-a-presets-filament-type).

The one-word status in the box list is a second, more general scale, applied to the box rather than to any material in it. So a box can read **OK** in the list while a demanding material reads **Marginal** in the strip. For what you actually have loaded, the strip is the one to go by.

## Typical Drying Parameters

These are general-purpose starting points. Your filament manufacturer's guidance takes priority.

| Material | Temperature | Time |
|----------|-------------|------|
| PLA | 45 °C | 4–6 h |
| PETG | 55 °C | 4–6 h |
| ABS / ASA | 60 °C | 4 h |
| TPU / TPE | 50 °C | 4–8 h |
| Nylon (PA) | 60 °C | 8–12 h |
| PA-CF / PA-GF | 60 °C | 8–12 h |

Filament that has been stored open for a long time may need the longer end of the range.

Enter the duration in hours: `4` for 4 hours, `12` for 12.

## Several Boxes at Once

Boxes are measured independently, but they aren't always heated independently. Some hardware runs one heater at a time. Where your filament system reports that, starting a dry on a second box doesn't begin heating it - the box waits its turn, and the screen says so:

- A banner with a clock icon reads "Waiting for *box* to finish. One heater at a time." (or just "Waiting for another box to finish." when the box holding the heater can't be named)
- That box's tab shows a clock instead of the heat symbol
- No progress bar appears until the box is actually heating

Nothing has gone wrong and there's nothing to retry. When the running cycle ends, the waiting box takes the heater.

Where the hardware has no such limit, boxes heat independently and more than one cycle can run at a time.

Whichever shape you have, the readouts, the Material Comfort strip and the drying controls all belong to the box named in the title - not to the unit, and not to the first box on the printer.

