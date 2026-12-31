# Settings: Printing

**Settings > Printing** holds the settings that change how your printer moves, heats and handles filament, and the buttons and macros HelixScreen runs for you. The page has three sections:

- **MACHINE**: Machine Limits, Motion, Toolhead, Retraction Settings, Enclosure, Bed plate and Warn about another printer's files
- **FILAMENT**: Multi-Filament System Management, Spoolman, Material Temperatures, Print Cost, Z Offset by Material, Allow cold load/unload, Cool nozzle after filament ops, Edit filament on insert, Ask if it's the same spool, Material presets heat the bed and chamber, Number slots from 0, Confirm tool changes and Nozzle offset calibration
- **EXTRAS**: Timelapse, Power-loss recovery, Resume reloads the saved bed mesh, Apply start options to prints from other apps, Pressure advance from the nozzle sensor, Pressure advance per lane, and Macro Buttons

Rows for things your printer doesn't have are hidden, so your list may be shorter than the one pictured.

Looking for how the printer is *drawn* (toolhead picture, G-code preview, bed mesh view)? That's in [Appearance](appearance.md#printer-visuals).

![Printing settings, the Machine section](../../../images/user/settings-printing.png)

![Printing settings, the Filament section](../../../images/user/settings-printing-2.png)

![Printing settings, the Extras section](../../../images/user/settings-printing-3.png)

---

## Machine Limits

Opens sliders for your printer's speed and acceleration limits. Use them to test or troubleshoot motion. A note at the top reminds you that changes are temporary and reset on printer reboot. To change the limits for good, edit `printer.cfg`.

> **Tap a value to type an exact number.** The sliders are quick but coarse. Max Acceleration covers 500 to 50000 in a few hundred pixels, so landing on exactly 3000 by dragging is luck. Tap the number next to a slider to open a keypad instead.

| Setting | Range | What it limits |
|---------|-------|----------------|
| **Max Velocity** | 50 to 1000 mm/s | The fastest the toolhead moves |
| **Max Acceleration** | 500 to 50000 mm/s² | How quickly it speeds up |
| **Accel to Decel** | 500 to 50000 mm/s² | How hard moves slow down |
| **Square Corner Velocity** | 1.0 to 20.0 mm/s | The speed carried through a sharp corner. Half steps such as 5.5 can be typed on the keypad |
| **Extrude Speed** | 1 to 50 mm/s | The speed of the manual extrude and retract buttons. The speed dropdown on the Filament panel sets it too. |

> **Extrude Speed is kept.** Unlike the limits above, it's a HelixScreen setting. It's remembered after a restart.

Under the sliders, a **Config-defined (read-only)** section shows your **Max Z Velocity** and **Max Z Accel**. They come from your Klipper config and can't be changed here.

**Reset** at the bottom puts the limits back to the values they had when you opened this screen.

---

## Motion

Jog layout, which way the Z buttons move, jog speeds, how far each jog pad button moves, the Z clearance a move across the plate keeps (Bed tab, Move tab positions and the home Toolhead widget), and whether Save Z-Offset buttons appear. See [Motion](../motion.md#motion-settings) for what each one does, and the [Z Offset guide](../z-offset.md#the-save-z-offset-buttons-setting) for what the save setting changes.

---

## Toolhead

Tell HelixScreen which nozzle is fitted to each toolhead. It uses the answer to check print files against your printer (see [Does the file fit this printer?](../printing.md#does-the-file-fit-this-printer)) and to size pressure advance tuning. Each head can also carry a cap on how much plastic it melts (see **Setting a flow cap** below). The row's description shows the current size, for example **0.4 mm nozzle**. On a printer with several toolheads it lists each one's size.

Tap **Toolhead** to open a page with one card per toolhead. A printer with one nozzle shows one card named **Nozzle**. Where several filament slots feed one nozzle (a hub or an AMS), you still get one card, because the card is for the nozzle and not for each slot. Each card has three rows:

- **Nozzle size**: the diameter of the nozzle. The list runs from 0.2 mm to 1.2 mm.
- **Flow type**: **Standard** or **High Flow**.
- **Max flow**: the most this hotend melts, for any material, in mm³/s. It shows **Not set** until you enter a number.

**Changing the size**

1. Open **Settings > Printing > Toolhead**.
2. Tap the **Nozzle size** row on the head you changed and pick the new size.
3. Where the change restarts Klipper or needs a warning, read the question that appears and tap **Change**. Tap **Cancel** to keep the old size. Where nothing restarts, the size is saved at once.

What happens next depends on the printer:

- **Most printers** keep the size in the printer's config file. HelixScreen backs the file up, writes the new value and restarts Klipper (a plain restart, which leaves the controller boards alone), so the printer is unavailable for a short time. Do this when the printer is idle.
- **Kalico** printers need no restart. HelixScreen saves the size to the printer's config file (with a backup) and then tells Klipper the new size, so it takes effect at once and is kept for the next start. There is no question to answer. If the printer refuses the command after the save, HelixScreen says the size is saved and takes effect at the next Klipper restart; it does not restart or undo anything.
- **Creality K2 family** printers apply the size at once. Klipper's own limit on how much it extrudes follows at its next restart.
- **Snapmaker U1** stores the size in the printer. Choosing 0.2 mm asks first, because the printer clears the filament details of a head whose loaded filament cannot go through a 0.2 mm nozzle (PA, PC, TPU, and carbon- or glass-filled types).

A size can't be changed while a print is running or paused. HelixScreen tells you so and puts the old size back.

**Setting the flow type**

Most printers do not know whether a nozzle is Standard or High Flow, so the flow type is your statement about the nozzle. A head you have not set shows **Not set** until you pick one. Picking applies at once, with no restart, and HelixScreen remembers it for this printer. A file sliced for High Flow then warns on a Standard head, and the reverse. Until you pick a type, no flow warning appears. On a Snapmaker U1 the printer stores the flow type itself, and High Flow is offered only with a 0.4 mm nozzle.

**Setting a flow cap**

Tap the **Max flow** row on a head and type the cap on the keypad, from 0.5 to 100 mm³/s with one decimal. Enter 0 to clear it. The cap is saved for this printer and each head keeps its own. A nozzle swap keeps it, so change it when you fit a hotend that melts more or less. Pressure advance tuning never asks a material for more than this cap. Where a material states no limit of its own, the cap stands in for it. See [Max flow](#max-flow) under Material Temperatures.

**When a row can't be changed**

A size shown in gray with a short reason underneath is read-only on this printer:

- **The printer's firmware sets this nozzle size**: the firmware owns it, so HelixScreen shows it but does not change it.
- **The printer config has no section for this toolhead**: there is nowhere to write the size.
- **Checking what this printer supports...**: HelixScreen is still asking the printer. Reopen the page in a moment.
- **The printer reports this flow type**: the printer already says whether the nozzle is High Flow, so that row is not yours to override.

On a printer with a filament system, the same page opens from the system's **Settings** page, from the **Toolhead settings** row.

![The Toolhead page with one card per toolhead](../../../images/user/settings-toolhead.png)

---

## Retraction Settings

> Only shown when firmware retraction (`[firmware_retraction]`) is set up in Klipper.

Sets the firmware retraction that `G10`/`G11` use. **Changes apply straight away**, even mid-print, so you can tune while you watch.

As with Machine Limits, **tap a value to type an exact number**. Distances take two decimals, such as 0.85 mm.

| Setting | Range | What it does |
|---------|-------|--------------|
| **Enable Retraction** | On or off | Turns firmware retraction on or off |
| **Retract Length** | 0.00 to 6.00 mm | How much filament to pull back. 0.4 to 2 mm for direct drive, 4 to 6 mm for Bowden |
| **Retract Speed** | 10 to 80 mm/s | How fast to pull back |
| **Unretract Extra** | 0.00 to 1.00 mm | Extra filament pushed out afterwards to make up for oozing |
| **Unretract Speed** | 10 to 60 mm/s | How fast to push it back |

---

## Enclosure

Tells HelixScreen whether your printer is enclosed. **Auto** (the default) counts the printer as enclosed when its model is known to ship enclosed, or when a chamber heater is set up. Choose **Enclosed** if you've enclosed an open-frame printer yourself, or **Open frame** if HelixScreen thinks your printer is enclosed and it isn't.

It matters for [drying filament on the bed](../temperature.md#drying-filament-on-the-bed), which is only offered on an enclosed printer.

---

## Bed plate

Tells HelixScreen which build plate is on your printer, so it can warn you when a file was sliced for another one. A wrong plate usually means a wrong bed temperature: the print lets go, or it sticks too well.

It starts at **Not set**, and nothing changes until you pick a plate. Change it when you swap plates.

With a plate set, a file sliced for another plate says so on its page. If the bed temperatures are different too, tapping **Print** asks what to do:

- **Use 55 / 60°C** prints with the temperatures your slicer saved in the file for the plate on the printer. The first number is the first layer, the second is the rest. Your file is not changed.
- **Smooth PEI Is On** (it names the file's plate) changes the setting, for later prints too, and prints the file as sliced.
- **Start Anyway** prints the file as sliced.
- **Cancel** goes back.

### What it needs

- **A file from OrcaSlicer, or a slicer based on it, with a plate chosen.** In OrcaSlicer, open your printer's settings, turn on **Support multi bed types**, pick the plate next to the printer, then slice again. Many printer profiles have this off, and their files never say which plate they are for. HelixScreen stays quiet about those, and about files from PrusaSlicer and Cura.
- **The [HelixPrint plugin](../helixprint-plugin.md) to change the temperature.** Without it you still get the warning.

### When the temperature button is missing

HelixScreen offers it only when it is sure it found everything in the file that sets the bed, and can change all of it. Without the button, the last line of the message says why where it can: the macro that may set its own bed temperature, your filament mapping, filaments that need different temperatures, the bed's maximum, or the plugin. It is missing when:

- the plugin is not installed, or has not finished reading the file yet
- your filament mapping already rewrites the file
- the start macro picks its own bed temperature, or HelixScreen cannot tell
- the filaments in the file need different bed temperatures
- the other temperature is above your printer's limit, or more than 30°C from the file's own
- the file is a `.3mf`, or is on a USB stick
- the screen is a K-Touch
- the print is a reprint or a queued job

If something goes wrong after you choose the new temperature, the print does not start.

---

## Warn about another printer's files

**On** by default. When a file was sliced for a different printer model, its details say so. The note never stops a print. The setting is kept for each printer. See [Does the file fit this printer?](../printing.md#does-the-file-fit-this-printer)

---

## Multi-Filament System Management

> Only shown when HelixScreen finds a multi-filament system.

Opens quick actions (**Home**, **Recover**, **Abort**), calibration and speed settings for your filament system: AFC, Happy Hare, ACE and the other systems HelixScreen supports. Most of what's inside depends on your hardware, but these switches can appear on any system:

| Switch | When it appears | What it does |
|--------|-----------------|--------------|
| **Endless Spool** | Systems whose firmware takes an on/off switch (Creality CFS, Anycubic ACE, Snapmaker U1, Happy Hare) | Switches to a matching spool when one runs out mid-print. The firmware picks which spool |
| **Keep Spool Info on Eject** | Tool changers (including MedusaHC and INDX), OpenAMS without `[openams_spoolman]`, ACE without the ACEPRO driver; on AFC it switches AFC's own `remember_spool` | Remembers a lane's spool when it empties, so putting the same spool back after maintenance needs no new selection. On by default. Where the firmware holds the spool (Happy Hare, CFS, AD5X, QIDI Box, Snapmaker U1) the firmware decides and the switch is not shown |
| **Link Spools from Tags** | Creality CFS, with Spoolman set up | When a spool whose tag names a Spoolman spool is put in a slot, links the slot to that spool. On by default |
| **Always Show Bypass Spool** | AFC only | Keeps the external spool on the filament path even while bypass is off. AFC reports a bypass sensor whether or not one is wired, so the spool is hidden until you actually use bypass |
| **Enable Bypass Controls** | Only when your firmware reports **no** bypass, on the Anycubic ACE Pro, AD5X IFS, Happy Hare and a Creality CFS on fork firmware with no external slot | Shows the bypass controls and external spool anyway, for printers where you feed filament straight to the extruder. Never offered on the Snapmaker U1, tool changers, QIDI Box, OpenAMS, INDX or Lane Status, which have no bypass to switch |

Where Endless Spool backups can be edited (AFC, and Happy Hare unless it builds its groups itself), a **Reset Endless Spool** button clears every backup.

What **Enable Bypass Controls** gets you depends on the system:

- **Happy Hare**: `MMU_SELECT_BYPASS` works whether or not `[mmu_machine] has_bypass` is set, so the bypass becomes fully usable. This helps `mmu_vendor: Other` setups, such as a QIDI Box run through Happy Hare, and uncalibrated type-A selectors.
- **Creality CFS**: a stock CFS always has a working bypass, so the switch never appears. On fork firmware with no external slot it does appear, and turning it on shows the bypass controls.
- **AD5X IFS**: the printer never reports a bypass, so the switch appears, and turning it on gives a working Bypass switch.
- **Anycubic ACE Pro**: with a fifth spool on its bypass switch and bypass macros, the Bypass switch works. Without them there's no bypass command, so the switch says the operation isn't supported. The setting still lets you record the material and color you loaded by hand, which keeps filament tracking and temperature presets right.
- **Snapmaker U1, tool changers, QIDI Box, OpenAMS, INDX and Lane Status**: these never bypass, so the setting is not shown.

See [Filament: When Bypass Doesn't Appear](../filament.md#when-bypass-doesnt-appear).

**Unload at end** lives in the **Print Behavior** section on AFC and Snapmaker U1 systems. On AFC it records whether your end-of-print macros unload the toolhead, so an empty toolhead at the next print start is not flagged. The U1 has one switch per toolhead.

---

## Spoolman

Connects HelixScreen to your [Spoolman](https://github.com/Donkie/Spoolman) server for spool tracking, weight updates, label printing and barcode scanning. For the bigger picture, see [Filament Tracking & Spoolman](../filament-tracking.md).

Open it from **Settings > Printing > Spoolman**, in the Filament group, or from the gear in the header of the Filament Management list (**Advanced > Filament Management**). Both open the same page.

### Server Setup

If Spoolman isn't set up yet, this is what you see. Enter your Spoolman server's IP address (or host name) in **IP Address / Hostname** and its **Port** (7912 by default), then tap **Connect**, or **Cancel** to leave. HelixScreen checks the connection and sets up Moonraker for you. You don't need to edit `moonraker.conf`.

### Server Status

Once connected, the page shows your Spoolman server and two buttons: **Change** to point at a different server, and **Remove** to disconnect it.

### Sync with Spoolman

Turn this on to keep spool weights up to date. HelixScreen asks Spoolman for new weights regularly and shows the filament left on the Home and Filament screens. Weights are also updated when a print starts, pauses or finishes.

### Refresh Interval

Shown while **Sync with Spoolman** is on. How often HelixScreen asks Spoolman for new weights: **30s**, **1 min**, **2 min** or **5 min**. Shorter is more up to date but uses more network traffic.

### Spool Tags

These rows appear only when your printer has a spool tag reader, such as one run by LaneTag for Klipper.

- **Spool Tag Reader** shows the reader HelixScreen found.
- **Pick the Lane Here** (on by default): a tag read opens the lane picker on this screen. Turn it off if another screen or a web page does the picking. It is not shown for readers built into each slot.

To copy spools kept without Spoolman into it, use **Copy local spools to Spoolman** on the same page. See [Filament Tracking](../filament-tracking.md).

### Spool switching at each tool change

There is no setting for this: it is automatic once Spoolman is connected.

Spoolman takes filament off one spool at a time: whichever spool is active. On a printer with several tools or lanes, every tool change has to switch the active spool, or one spool gets charged for filament that came from another. Some printers do this themselves (AFC, Happy Hare with its Spoolman support on, a Snapmaker U1 running the extended firmware's SpoolLink, and printers whose tool-change macros set the spool), and HelixScreen leaves those alone.

Everywhere else, the active spool follows the tool or lane that is printing, using the spools you linked to each tool or lane. With the [HelixPrint plugin](../helixprint-plugin.md#spool-switching-at-each-tool-change) installed, the plugin does it for every print, whichever app started it, and records which spools each print used; the print's details in [Print History](../print-history.md#print-details--reprinting) list them. Without the plugin, HelixScreen switches the spool itself, but only while it is connected and only for tools that print from their own extruder. Not yet supported for Creality CFS and Anycubic ACE lane changes: there the active spool follows the loaded lane only while HelixScreen is connected. If your printer switches spools in a way HelixScreen does not recognize, you can [turn it off](../helixprint-plugin.md#spool-switching-at-each-tool-change).

### Label Printer

Sets up a printer for spool labels with QR codes. See [Label Printing](../label-printing.md) for setup and supported printers. Not available on the ESP32 screen.

### Barcode Scanner

Chooses the USB or Bluetooth scanner used to scan the QR codes on your spool labels. HelixScreen finds scanners with "barcode" or "scanner" in their name on its own. If yours has a generic name (such as "TMS HIDKeyBoard"), pick it from the list here. Your choice is kept after a restart. See [Barcode Scanner](../barcode-scanner.md). Not available on the ESP32 screen.

---

## Material Temperatures

Sets the preheat temperatures for each filament material (PLA, PETG, ABS, TPU and so on). The presets on the Home, Controls and Filament screens use these. The list shows each material with its nozzle and bed temperatures. Tap a material to edit it:

![Editing a material's temperatures](../../../images/user/printing-material-edit.png)

1. Nozzle Min is the lowest nozzle temperature for this material.
2. Nozzle Max is the highest; a preset heats to the middle of the two.
3. Bed is the bed temperature.
4. Reset to Default restores the built-in values.
5. Save keeps your changes.

- **Nozzle Min (°C)** and **Nozzle Max (°C)**: the nozzle's working range for this material. A preset heats the nozzle to the middle of the range.
- **Bed (°C)**: the bed target.
- **Chamber (°C)**: the chamber target. Only shown on a printer with a chamber heater.
- **Flow (mm³/s)**: the most hotend flow this material can use. See [Max flow](#max-flow).
- **Macro** or **Preheat Macro**: the Klipper macro to run when you preheat this material, or **None**. The field is named **Macro** while **Macro handles heating** is on, and **Preheat Macro** while it is off.
- **Macro handles heating** (shown once a macro is chosen): when on, only your macro runs and it sets the temperatures. When off, HelixScreen sets the temperatures first and then runs your macro.

Each field has a limit: nozzle 100 to 500 °C, bed 0 to 200 °C, chamber 0 to 120 °C, flow 0.5 to 100 mm³/s, and Nozzle Min can't be above Nozzle Max. **Reset to Default** puts a built-in material back to its shipped values, and **Save** keeps your edit.

See [Per-Material Preheat Macros](#per-material-preheat-macros) for when the macro runs.

### Max flow

A hotend melts filament at a limited rate. Past it the extruder skips or the line comes out thin, and a pressure advance test tower printed that fast judges wrong. The **Flow (mm³/s)** field holds that limit for the material. Leave it empty and HelixScreen uses the first of these that states one:

1. The branded filament you picked for the material, when its profile carries its own limit.
2. The material type's default, taken from OrcaSlicer's generic profile for that type (for example 12 for PLA and 10 for PETG).
3. The default of the material's family, such as PLA for a PLA variant.

The empty field shows the default it falls back to. A value you type replaces all of them, and typing the default itself stores nothing. A few materials, such as PEEK and PEI, have no default, so tower speeds stay as they are until you enter one. The head's cap from [Toolhead](#toolhead) lowers any of these when it is lower.

The pressure advance tuner is the only place that uses the limit today. See [Pressure Advance Tuning](../calibration.md#pressure-advance-tuning-test-tower).

### Editing materials and brands by hand

Everything on this screen and in the filament catalog (the brand and material picker) is also stored in one file, `user_filaments.json`. On most installs it's in `~/printer_data/config/helixscreen/`, so you can open it from Mainsail's or Fluidd's config file list. The copy in the install folder's `config/` folder (for example `~/helixscreen/config/`) is a link to the same file.

The file has two lists: `types` for materials (PLA, PETG and so on) and `filaments` for branded products.

```json
{
  "types": [
    {"name": "PLA", "nozzle_min": 205, "nozzle_max": 225, "bed": 65},
    {"name": "ABS", "chamber": 50, "preheat_macro": "PREHEAT_ABS", "macro_handles_heating": true},
    {"name": "PEKK", "nozzle_min": 330, "nozzle_max": 360, "bed": 120, "chamber": 80}
  ],
  "filaments": [
    {"id": "mybrand-pla-basic", "brand": "MyBrand", "name": "PLA Basic", "type": "PLA",
     "nozzle": 215, "nozzle_min": 200, "nozzle_max": 230, "bed": 60}
  ]
}
```

**Materials (`types`).** An entry with the `name` of a built-in material changes only the fields you list. Everything else keeps its built-in value. The Material Temperatures screen writes to this list too, so a change on the screen shows up in the file and the other way round. An entry with a new `name` adds a material. It then appears in the Material Temperatures list and can be used as a product's `type`.

- Fields: `nozzle_min`, `nozzle_max`, `bed`, `chamber` (0 means no chamber heat), `max_volumetric_speed` (the Max flow in mm³/s), `preheat_macro`, `macro_handles_heating`, `dry_temp`, `dry_time` (minutes), `density` (g/cm³), `category` and `compat_group`.
- Write numbers as plain numbers: `205`, not `"205"`. A field holding text or `null` is ignored (with a warning in the log) and the built-in value stays.
- A new material must set `nozzle_min` and `nozzle_max`, with `nozzle_max` at least `nozzle_min`. One without a usable nozzle range is skipped, with a warning in the log. Set `bed` too; anything else you leave out is 0. Its `compat_group` is its own name unless you set one, so Endless Spool never swaps it for a different material. Set `compat_group` to an existing group (for example `"PLA"`) only if it really can stand in for that group. A material whose `category` is `"Support"` (HIPS, PVA and BVOH are built in that way) is never swapped for another material, whatever its group: its group only sets its drying preset.
- The built-in list is the `types` section of `assets/filaments.json` in the HelixScreen install folder. Read it for names and defaults, but don't edit it: updates replace it.
- **Reset to Default** on the Material Temperatures screen removes your temperature and macro changes for a built-in material. A material you added has no default, so the button is hidden for it.

**Brands and products (`filaments`).**

- `id`, `brand`, `name` and `type` are required. The `id` must be unique. Lowercase with dashes is the convention.
- `nozzle`, `nozzle_min`, `nozzle_max`, `bed` and `density` are optional. Anything you leave out comes from the product's material, including your changes in `types`.
- To change a built-in product, use its `id` and list only the fields you want to change. Built-in products are in the `filaments` section of `assets/filaments.json`.
- Temperatures set on a product override those of its material.

Restart HelixScreen after editing so every screen picks up the change. A file that is only a list of products (`[ ... ]`) still works; HelixScreen rewrites it in the form above the next time it saves. If the file stops being valid JSON, HelixScreen ignores it until it's fixed. The next save from the screen then copies it to `user_filaments.json.bak` and starts fresh.

Which material each preset button uses is kept in `settings.json` under `preset_materials`, a list of four entries such as `{"type": "PETG"}`. Stop HelixScreen before editing `settings.json`, because it rewrites the whole file whenever it saves a setting.

If you upgraded from 1.0, your Material Temperatures changes were moved into `user_filaments.json` the first time 1.1 started. If `user_filaments.json` isn't valid JSON at that moment, they stay in `settings.json` and the move is tried again at the next start.

---

## Print Cost

HelixScreen can show what a print costs: filament, and electricity if you give it your numbers. Open **Settings > Printing > Print Cost** (described as "Filament prices and electricity") to set them up. Nothing is shown until HelixScreen can work out a price.

**Where the filament price comes from**

- A spool's own price in Spoolman is used when it has one. HelixScreen divides it by the spool's starting weight and multiplies by the grams the print uses.
- Every other spool is priced by its material, from the **FILAMENT PRICE PER KG** list: **PLA**, **PETG**, **ABS**, **ASA**, **TPU**, **PA** and **PC**, plus **Any other material**. A price you have not set reads **Not set**.

**Setting it up**

1. Pick the **Currency**. Set it to the same currency Spoolman uses if you use both, so the figures agree.
2. Tap a material under **FILAMENT PRICE PER KG** and enter the price for a kilogram.
3. To include electricity, set both **Printer power** (the average draw while printing, in watts) and **Price per kWh**. Electricity is added only when both are set.

**Where you see the cost**

- **File details**: the price of the file appears beside its weight (a cash icon), based on the spools the tools are mapped to. It updates when you change the mapping.
- **Print Status**: the cost so far, which grows with the filament the printer reports using.
- **Completion dialog**: the final cost. It can appear a moment after the dialog opens.

If another tool has already stored a cost for the file, HelixScreen shows that figure instead of working out its own.

![The Print Cost page](../../../images/user/settings-print-cost.png)

![File details with the cost beside the weight](../../../images/user/print-detail-cost.png)

---

## Z Offset by Material

Keeps a separate first-layer Z offset for each material, and optionally a stored bed mesh per material, because a bed heated for PETG or ABS sits at a slightly different height than one heated for PLA. The printer's start macro applies the right one at every print, and **Save** during a print changes only that print's material.

The screen shows one of three things:

- **One-time setup**, when your printer has no per-material storage yet: install the helper macros, add one line to your `PRINT_START`, and have your slicer pass the material.
- **Update the helper macros**, when they are installed but Klipper has no `[save_variables]` to keep the values in.
- **The list**, with the **Z offset by material** switch, **Any other material** (the default), PLA, PETG, ABS, ASA, TPU, PA and PC, then any other material your printer already stores an offset for. Tap a value to type a new one, or tap **Add material** to give another material, such as PEBA, its own offset. A grid mark means the material has a stored bed mesh.

With helper macros 2.4.0 or later, the list also has a **Pressure advance by material** switch: on, each print starts with the pressure advance saved for its material from the tuner, or the config's for a material with none. Saving a tuner result for a material turns it on; see [Saving pressure advance for a material](../calibration.md#saving-pressure-advance-for-a-material).

The setting is kept for each printer. It isn't offered on printers whose firmware stores the Z offset itself. Setup for each kind of printer, how saving works and the full list of gotchas: [Z Offset by Material](../z-offset-by-material.md).

## Allow cold load/unload

| Setting | What happens |
|---------|--------------|
| **Off** (default) | Loading and unloading are blocked while the nozzle is too cold to extrude |
| **On** | Loading and unloading run on a cold nozzle, and HelixScreen never heats it for you first |

By default HelixScreen won't load or unload filament while the nozzle is too cold, the same safety check Klipper makes. Turn this on if your load and unload macros heat the nozzle themselves, so they aren't blocked before they get the chance.

With it on, HelixScreen also skips its own preheat. Your macro runs straight away and is in charge of the temperature. This applies wherever you start a load or unload, including the Filament screen and your filament system's own screen.

You don't need it for printers whose stock macros HelixScreen already knows heat on their own (QIDI's `M604` and `M603`, for example), or for filament systems that heat as part of loading (AFC, CFS, QIDI Box, AD5X IFS, Snapmaker U1, INDX). HelixScreen detects those and skips its preheat whatever this switch says.

---

## Cool nozzle after filament ops

| Setting | What happens |
|---------|--------------|
| **On** (default) | The nozzle heater turns off two minutes after a load or unload succeeds |
| **Off** | HelixScreen leaves the nozzle at whatever temperature the load or unload left it at |

A filament change heats the nozzle to printing temperature. Left alone, it would stay hot, using power and slowly cooking the filament inside. So HelixScreen turns the heater off when you're done. It waits two minutes first, so you can do several loads and unloads in a row without the nozzle cooling in between. Each new load or unload restarts the wait. Nothing happens during a print: the print looks after its own temperatures.

This works on every filament system, whether HelixScreen or the printer heated the nozzle. If you set a new temperature during the wait, HelixScreen leaves it alone. Some systems turn the nozzle off sooner themselves, and this switch does not change that. After a load or unload that failed, the nozzle stays hot so you can try again. See [What happens to the nozzle afterward](../filament.md#what-happens-to-the-nozzle-afterward).

The setting is per printer. To change the two-minute wait, see [`cooldown_delay_seconds`](../../CONFIGURATION.md#cooldown_delay_seconds).

---

## Edit filament on insert

| Setting | What happens |
|---------|--------------|
| **Off** (default) | Putting a spool in does nothing on its own |
| **On** | The slot editor opens when you insert a new spool, so you can set its material and color |

The editor opens when the printer reports a slot that was empty now holds filament, or when a filament sensor sees filament you fed in by hand (it then opens the external spool editor). It does not open during a print, while a load, unload or tool change is running, or while the editor is already open. On a slot with a tag reader, the editor opens only when the reader found no tag on the spool, because a tag already names the spool. The first reading after HelixScreen starts or reconnects is never treated as an insert.

---

## Ask if it's the same spool

| Setting | What happens |
|---------|--------------|
| **On** (default) | When filament goes into a lane and the printer can't tell which spool it is, a notice asks. Tap **Clear** if it is a new spool |
| **Off** | No notice. The lane keeps its spool details |

With the switch off, **Clear Spool** in the lane menu still empties a lane's details. A notice that the printer now reports a different material for a lane appears either way.

---

## Material presets heat the bed and chamber

| Setting | What it does |
|---------|--------------|
| **On** (default) | A material preset sets the bed to the material's bed temperature along with the nozzle, and the chamber to the material's chamber temperature when the material has one and the printer has a chamber heater |
| **Off** | A material preset sets the nozzle only and leaves the bed's and the chamber's targets as they are |

This covers every material preset: the PLA, PETG, ABS/ASA and TPU buttons and the spool's own preset on the Filament screen, the Home screen's Preheat widget, and the nozzle presets on the temperature graph screen. The graph screen's bed and chamber presets still set the bed and the chamber. A material whose preheat macro you assigned in Material Temperatures, and marked as handling heating, runs that macro instead, and the macro sets whatever heaters it sets. Each printer keeps its own setting.

---

## Number slots from 0

| Setting | What happens |
|---------|--------------|
| **Off** (default) | Slots, lanes, gates and tools count from 1 |
| **On** | They count from 0, matching T0 in G-code |

![The Filament section on a multi-tool printer](../../../images/user/printing-filament-rows.png)

1. Edit filament on insert opens the editor when a spool is detected.
2. Number slots from 0 changes how slots are labeled.
3. Confirm tool changes asks before a tool change, on multi-tool printers only.

Only the display changes. Tool names such as T0 and T1 stay as they are. See [the filament system panel](../filament-ams-panel.md) for where the numbers appear.

---

## Confirm tool changes

| Setting | What happens |
|---------|--------------|
| **On** (default) | Tapping another tool asks "Switch to Tool 2 (T1)?" before the printer moves |
| **Off** | Tapping another tool switches to it straight away |

> Only shown on printers with more than one tool.

On a printer with more than one toolhead, three places switch tools with a tap: the tool switcher on the home screen, a toolhead on your filament system's screen, and the **Pick up** button on the Filament screen (and the pick-up that Load, Unload, Extrude, Retract or Purge do first). This setting decides whether those ask first. Choosing a head in the Filament screen's Operations card, the Controls Temperature card's tool picker or the temperature graph's row of heads never switches tools, so it never asks. Where a hub feeds several lanes into one toolhead, selecting that toolhead keeps the lane already loaded in it.

Some things happen whatever the switch says:

- A paused print always asks, because the toolhead moves while your part is still on the bed. Printers whose filament change homes the toolhead itself (such as the AD5X) refuse a tool change while paused instead.
- While a print is running or starting, or while spools are on the bed, the change is refused with a message.
- While your filament system is waiting for you to deal with a problem, the change is refused with "The filament system needs attention". Sort it out on the filament system's screen, then try again.
- While your filament system is busy loading or unloading, the tap does nothing.

Tapping a filament tube or spool on the filament system's screen never switches tools: it opens the slot menu. So does tapping the toolhead that is already mounted.

---

## Nozzle offset calibration

On a printer with two or more tools, this row picks the Klipper macro that measures the offset between nozzles. Tap the dropdown and choose one of the macros your printer defines. Until you pick one, the **Nozzle Offset** button on the Controls panel stays hidden. Pick **(Empty)**, the first entry, to hide it again. The row does not appear on a single-tool printer. See [Nozzle Offset](../calibration.md#nozzle-offset-button) for what the button does.

---

## Timelapse

> Only shown when the [Moonraker-Timelapse](https://github.com/mainsail-crew/moonraker-timelapse) plugin is installed, or on a Snapmaker U1, which records by itself. The U1 has only the **Enable Timelapse** switch, and its slicer needs three lines: see [Timelapse: Snapmaker U1](../timelapse.md#snapmaker-u1).

Sets up how HelixScreen records timelapse videos of your prints.

| Setting | Options | What it does |
|---------|---------|--------------|
| **Enable Timelapse** | On or off | Turns recording on or off |
| **Recording Mode** | Layer or Hyperlapse | **Layer** takes one frame at each layer change, but only when your slicer adds `TIMELAPSE_TAKE_FRAME` to its layer change G-code. **Hyperlapse** takes a frame on a timer and needs no slicer setup, but catches the head wherever it is. The (i) next to the row explains both. See [Timelapse](../timelapse.md) |
| **Framerate** | 15, 24, 30 or 60 fps | How fast the finished video plays. 30 fps is the default |
| **Auto-render video** | On or off | Makes the video file automatically when the print finishes |

Changes are saved straight away and sent to Moonraker. The print status screen also has a timelapse switch, so you can turn recording on or off without leaving the print.

If the plugin isn't installed yet, this row is hidden and **Advanced > Setup Timelapse** (in the **ADD-ONS** section) offers an **Install Wizard** that walks you through the commands. See [Advanced > Timelapse](../advanced.md#timelapse). To watch recorded videos, use **Advanced > Timelapse Videos**.

---

## Power-loss recovery and start options for other apps

These settings come from the **HelixPrint plugin** on your printer. See [HelixPrint Plugin](../helixprint-plugin.md) for installing it and everything else it adds.

| Setting | What it does |
|---------|--------------|
| **Power-loss recovery** | Saves the print position about once a second so a print can resume after a power cut. Shown only on a printer the plugin can resume safely; [some can't be, and some have their own recovery](../printing.md#recovering-after-a-power-loss). On by default when the printer stores its data on eMMC; off on an SD card, where it adds wear. Resuming is described in [Recovering After a Power Loss](../printing.md#resuming-with-the-helixprint-plugin) |
| **Apply start options to prints from other apps** | When a print starts from Mainsail, Fluidd, your slicer or the job queue, sends your standing print options too, such as which toolheads unload at the end. Off until you turn it on |
| **Resume reloads the saved bed mesh** | Adds `[include helix-plr/*.cfg]` to printer.cfg, so a power-loss resume reloads the mesh the print started with instead of the printer's default mesh profile. HelixScreen keeps a backup of printer.cfg beside it, asks before changing anything, and offers the firmware restart that applies the change. Tap the row again to remove the lines |

Without the plugin on the printer:

- **Power-loss recovery** is grayed out with **Requires the HelixPrint plugin** and an **Install** button (or asks for a newer plugin when yours is too old). If your printer cannot use it at all, the switch is not shown.
- **Apply start options to prints from other apps** still works: HelixScreen sends the options itself when it sees a print start, as long as the HelixScreen app is running and connected to the printer. A screen attached to the printer covers almost every print (only a print that starts while the printer is booting or HelixScreen is restarting is missed), so it shows no note. A phone, tablet or other remote screen covers prints only while it is connected, so there the switch says **Only while this app is connected** and offers **Install**: with the plugin, the printer applies the options to every print itself.

If several HelixScreens are connected to one printer, only one of them sends the options: the one attached to the printer, or a remote one when none is attached.

---

## Pressure advance switches

Both switches install a small add-on into Klipper through the [HelixPrint plugin](../helixprint-plugin.md). Without the plugin they are grayed out with **Requires the HelixPrint plugin** and an **Install** button. A switch is hidden when the plugin reports it cannot run on your printer.

| Switch | What it does | What it needs |
|--------|--------------|---------------|
| **Pressure advance from the nozzle sensor** | Measures pressure advance from the force the nozzle feels. It appears under Calibration after the next Klipper restart | A printer with a nozzle force sensor (load cell or PRTouch). The row is hidden without one |
| **Pressure advance per lane** | Applies each lane's saved pressure advance when a print changes lanes. It works after the next Klipper restart | A filament system or tool changer |

A lane's own value comes from **Save to Spool** after tuning, or from **Edit Spool > Lane Settings**. It wins over the values from its Spoolman filament, its material and the printer. A value your slicer writes into the file wins over all of them. See [Pressure Advance](../calibration.md#pressure-advance).

---

## Macro Buttons

Chooses what HelixScreen's quick buttons run, and which of your Klipper macros it uses for common jobs such as loading filament or cleaning the nozzle.

### Quick Buttons

The Controls panel's **Quick Actions** card has four quick buttons under the Home row. Each one runs one of the [standard actions](#standard-macros) below, or toggles the printer light:

| Setting | Default |
|---------|---------|
| **Quick Button 1** | Clean Nozzle |
| **Quick Button 2** | Bed Level |
| **Quick Button 3** | (Empty) |
| **Quick Button 4** | (Empty) |

- **A standard action** runs whatever macro that action is assigned to under Standard Macros. If your printer has no macro for it, the button shows grayed out.
- **Light** turns the button into an on/off switch for the chamber light, like a home screen LED Light widget left on its default. It hides while no light is controllable.
- **(Empty)** hides the button.

While a light is controllable and no Quick Button is set to **Light**, the first button you have never set that would otherwise be empty shows the light, and its dropdown reads **Light**. Picking **(Empty)** for that button turns the light off there and keeps it off.

### Paused Print Menu

While a print is paused, the print screen's **More** menu can run two macros of your own (see [During a Print](../printing.md#during-a-print)):

| Setting | Default |
|---------|---------|
| **Paused Menu Macro 1** | (Empty) |
| **Paused Menu Macro 2** | (Empty) |

The choice is kept for each printer. A macro that asks for values, or needs a confirmation, does so here too.

**Cool Down** (on the Preheat widget while a heater is on, and on the Filament panel) runs the `cooldown` G-code from `settings.json`. By default it turns off the extruder and bed heaters. Override it when cooling down should do more, such as turning off a chamber heater or bed fans:

```
SET_HEATER_TEMPERATURE HEATER=extruder TARGET=0
SET_HEATER_TEMPERATURE HEATER=heater_bed TARGET=0
SET_FAN_SPEED FAN=bed_fan SPEED=0
```

See the [default_macros reference](../../CONFIGURATION.md#default_macros) for the format.

### Standard Macros

HelixScreen looks for common macros in your Klipper config and uses them for each job below. It recognizes common spellings, such as both `CLEAN_NOZZLE` and `NOZZLE_CLEAN`. You can pick a different macro for any slot:

| Slot | Used for | Macros it looks for |
|------|----------|---------------------|
| **Load Filament** | Loading filament | LOAD_FILAMENT, LOAD_MATERIAL, M701, M604 |
| **Unload Filament** | Unloading filament | UNLOAD_FILAMENT, UNLOAD_MATERIAL, M702, HELIX_UNLOAD_FILAMENT, QUIT_MATERIAL, M603 |
| **Purge** | Purging or priming the nozzle | PURGE, PURGE_LINE, PRIME_LINE, PURGE_FILAMENT, LINE_PURGE |
| **Pause** | Pausing a print | PAUSE, M601 |
| **Resume** | Resuming a print | RESUME, M602 |
| **Cancel** | Canceling a print | CANCEL_PRINT |
| **Bed Mesh** | Bed mesh calibration | BED_MESH_CALIBRATE, G29 |
| **Bed Level** | Physical bed leveling. A macro you pick here also runs from the **QGL** and **Z-Tilt** buttons | QUAD_GANTRY_LEVEL, QGL, Z_TILT_ADJUST |
| **Clean Nozzle** | Nozzle cleaning | CLEAN_NOZZLE, NOZZLE_WIPE, WIPE_NOZZLE, CLEAR_NOZZLE, PURGE_NOZZLE, NOZZLE_CLEAN |
| **Heat Soak** | Chamber heat soak | HEAT_SOAK, CHAMBER_SOAK, SOAK |
| **Park** | Parking the toolhead (Motion screen, Move tab) | PARK, PARK_TOOLHEAD, TOOLHEAD_PARK |

If your printer has no matching macro, some slots fall back to HelixScreen's helper macros, which you install from **Advanced > Install Helper Macros**. Leave a slot empty to turn that job off.

**Load Filament and Unload Filament on a multi-filament printer.** Left on **(Auto)**, these two use your filament system directly instead of running a macro. If you pick a macro, your macro takes over and the filament system's own loading is skipped, so anything it would have done is now up to your macro. Set the slot back to **(Auto)** to hand the job back. The other slots aren't affected. See [Customizing which macro runs](../filament.md#customizing-which-macro-runs) for a step-by-step guide.

### Per-Material Preheat Macros

Each material in [Material Temperatures](#material-temperatures) can run its own Klipper macro when you preheat it. Use this when preheating needs more than temperatures, such as turning on bed fans for ABS or starting a chamber heater.

The macro runs from the **Preheat widget** on the Home or Controls screen, from the **material preset buttons on the Filament screen**, including the active-spool preset, and from the **nozzle presets on the temperature graph screen**, which carry the same script icon. A preset whose material has a macro shows a small script icon, so you can see what a tap will run: before the material's name, or on a small screen, where the name fills the button, before its temperature. On the Filament screen, tap a preset to preheat it, or long-press it to choose which material the button uses; the top row of that picker names the material's macro, or **None**, and tapping the row opens the material on this screen. No other temperature control runs a material's macro: not the graph screen's bed and chamber presets, nor **Custom**. The **ABS/ASA** preset uses the macro on the **ABS** row, or the one on the **ASA** row when ABS's row names none.

**Macro Handles Heating** doesn't turn the macro on or off: the macro runs either way. When it's on, the macro must set every temperature itself. When there's no macro, the button sets the preset temperatures. When the material names a macro this printer doesn't have, the preset doesn't run at all and a notice names the macro: heating without it would do only part of what you set up. To use the preset on that printer, add the macro to it or set the material's macro to **None**. Until the printer has finished connecting, a preset with a macro says the printer is not ready and heats nothing. A manual preheat doesn't keep a hotter nozzle target from before; loading and unloading keep their own heating.

While a print is running or paused, a preset sets its temperatures and skips the macro, and a notice says so: a macro that soaks or wipes was written for an idle printer. A macro may run for up to 20 minutes. If it is still running then, HelixScreen reports nothing and lets it finish. While the macro is still running, another tap on the preset changes nothing.

---

[Back to Settings](../settings.md) | [Prev: Sound](sound.md) | [Next: Devices](devices.md)
