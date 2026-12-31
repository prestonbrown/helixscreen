# Z Offset by Material

Keep a separate first-layer Z offset, and if you like a separate bed mesh, for each material you print. HelixScreen applies the right one at the start of every print and saves your corrections to that material only.

For calibration, baby steps and saving in general, see the [Z offset guide](z-offset.md).

---

## Why a Z Offset per Material?

A heated bed grows a little as it heats up, and the bed surface moves with it. PLA usually prints on a 60°C bed, PETG on 80°C and ABS on 100-110°C, so a first layer you tuned for PLA can come out too squished or too high on PETG or ABS. Many people fix this by hand every time they change material.

With **Z Offset by Material**, each material keeps its own offset:

- PLA prints start with PLA's offset, PETG prints with PETG's, and so on.
- When you fine-tune the first layer during a PETG print and tap **Save**, only PETG's offset changes. Your PLA and ABS first layers stay exactly as they were.
- Each material can also keep its own stored bed mesh, measured at that material's bed temperature, for prints that don't make a fresh mesh.

It works for prints started from the screen, from Mainsail or Fluidd, or uploaded straight from your slicer, because the printer's own start macro applies the offset.

**Use it when** you switch materials often and see the first layer change between them. If you print one material, or your first layer is the same across materials, you don't need it.

---

## Turning It On

1. Open **Settings > Printing > Z Offset by Material**.
2. If the screen shows the list of materials, switch on **Z offset by material**. You're done.
3. If it shows **One-time setup** or asks you to update the helper macros, follow the setup for your printer below, then come back and switch it on.

The setting is kept for each printer separately. With HelixScreen's macro, the switch also turns the macro on and off on the printer itself, so the printer only applies per-material offsets while the setting is on.

---

## Setup

There are three cases. HelixScreen picks the right one by itself; you only need to do the steps for yours.

### Creality K2 Plus with Jacobean's firmware

Jacobean's firmware already keeps an offset for each material in a macro called `_START_PRINT_VARS`, and its start macro applies it. No setup is needed: open **Settings > Printing > Z Offset by Material** and switch it on.

Make sure your slicer passes the material to `START_PRINT` (see [The slicer's start G-code](#the-slicers-start-g-code) below), as the firmware's own setup notes ask. Without it, every print uses the default offset.

HelixScreen writes your saved values to the file that holds `_START_PRINT_VARS` (on this firmware, `overrides.cfg`).

### Your own `_START_PRINT_VARS` macro

If you made your own copy of this pattern, it works the same way. HelixScreen recognizes it when:

- a section `[gcode_macro _START_PRINT_VARS]` holds lines like `variable_offset_PLA: 0.02` and `variable_offset_DEFAULT: 0`, and
- your start macro applies the value for the print's material with `SET_GCODE_OFFSET Z=`, for example:

  ```
  {% set vars = printer["gcode_macro _START_PRINT_VARS"] %}
  {% set offset = vars.get("offset_" ~ params.MATERIAL|lower, vars.offset_default) %}
  SET_GCODE_OFFSET Z={offset}
  ```

The section must appear in exactly one file that your `printer.cfg` loads, directly or through `[include ...]` lines. HelixScreen finds that file itself.

### Any other printer: HelixScreen's macro

1. **Install or update the helper macros.** Tap **Install Helper Macros** on the setup screen, or use **Helper Macros** on the **Advanced** panel. They add a macro called `HELIX_MATERIAL_OFFSET`. Restart Klipper when asked.

   The offsets are stored in Klipper's `[save_variables]`. If your printer doesn't have a `[save_variables]` section, the helper macros add one, which stores its values in `helix_variables.cfg` next to your `printer.cfg`. If you already have your own `[save_variables]`, HelixScreen uses yours.

2. **Call the macro in your `PRINT_START`.** Put it after homing and probing, and before your own bed mesh step:

   ```
   [gcode_macro PRINT_START]
   gcode:
       G28
       # heat the bed, level the gantry, and so on
       HELIX_MATERIAL_OFFSET MATERIAL="{params.MATERIAL|default("")}"
       BED_MESH_CALIBRATE ADAPTIVE=1    ; optional, see "Stored meshes" below
       _HELIX_READY
   ```

   The setup screen reads your config and does one of three things:

   - **Add It for Me.** When `PRINT_START` is in a file you own, tap **Add It for Me**. A panel shows the file and the macro with the new line between its neighbors. **Add the Line** saves a backup, adds the line, restarts Klipper and checks that it came back. If it did not, the file is put back and the panel shows the line to add yourself. Step 2 disappears once the macro calls the helper. It is refused while a print runs or calibration results wait for `SAVE_CONFIG`, and if the file changed since the preview.
   - **Slicer line instead.** When your firmware keeps `PRINT_START` in a file it replaces at each update (a folder named `klipper-readonly`, or a header saying not to edit the file), HelixScreen never edits it. Steps 2 and 3 become one step: add `HELIX_MATERIAL_OFFSET MATERIAL="{filament_type[initial_extruder]}"` to the slicer's start G-code right after the `PRINT_START` line, then tap **Done**. Two things differ on such a printer. The offset stays until the next print sets one, so a file sliced before you added the line prints with the last material's offset: slice it again, or add `SET_GCODE_OFFSET Z=0` before the `PRINT_START` line. And the line runs after the printer's own start, so a mesh stored for a material replaces the printer's fresh mesh (for example its adaptive mesh).
   - **By hand.** When the macro cannot be found, is defined outside the config folder, is in a read-only file, sets a Z offset of its own, or has no spot the app can be sure of, the step shows the line to add and says why. The app is sure of a spot only when nothing after it homes, probes, touches the bed, changes tools or restores a saved state.

3. **Pass the material from your slicer.** See the next section.

### The slicer's start G-code

Your slicer has to tell the printer which material it's printing. Add `MATERIAL=` to the `PRINT_START` (or `START_PRINT`) line of the printer's start G-code:

| Slicer | Add to the start line |
|---|---|
| OrcaSlicer | `MATERIAL="{filament_type[initial_extruder]}"` |
| PrusaSlicer, SuperSlicer | `MATERIAL="{filament_type[initial_extruder]}"` |
| Bambu Studio | `MATERIAL="{filament_type[initial_extruder]}"` |
| Cura | `MATERIAL="{material_type}"` |

A full OrcaSlicer start line looks like this:

```
PRINT_START BED_TEMP=[first_layer_bed_temperature] EXTRUDER_TEMP=[first_layer_temperature] MATERIAL="{filament_type[initial_extruder]}"
```

The name the slicer sends is the material type of your filament profile (`PLA`, `PETG`, `ABS`, `PETG-CF`...). Upper and lower case don't matter.

---

## The Settings Screen

**Settings > Printing > Z Offset by Material** lists:

- **Any other material**: the default offset, used for a material without its own entry and for prints where the slicer passed no material.
- **PLA, PETG, ABS, ASA, TPU, PA and PC**, each with its usual bed temperature to remind you why its offset differs.
- Any other material your printer already stores an offset for, such as PETG-CF.
- A grid mark beside a material that has a stored bed mesh.

To give another material its own offset, tap **Add material**, type the name your slicer sends (for example PEBA), tap **Next** and enter the offset.

Tap an offset to type a new value in millimeters, with up to three decimals (for example 0.035). Negative values move the nozzle closer to the bed. The new value is saved straight away and used from the next print of that material.

An offset can be set between -1 and 1 mm. A material's offset is a small correction on top of your probe's Z offset, so a value past that is almost always a typo (-15 typed for -0.15).

**Offsets saved before this limit.** Earlier versions allowed up to 5 mm either way. An offset already stored outside -1 to 1 mm is left exactly as it is, and the printer keeps applying it, but Settings marks it "(out of range)" (and the browser setup page shows it in red) so you can check it and enter a value inside the range. HelixScreen never changes a stored offset on its own.

---

## Saving During a Print

1. Start the print and watch the first layer.
2. Adjust it with the baby steps in **Tune** (see [Z-Offset / Baby Steps](printing.md#z-offset--baby-steps)).
3. Tap **Save** (the check mark in the top bar, or **Save Z-Offset** on the Controls panel).
4. HelixScreen asks, for example, **"Save +0.040 mm for PETG? Other materials keep their own offsets."** Tap **Save**.

The saved value is the whole offset for that material, not just your last adjustment. Saving does not restart Klipper and does not move the printer, so you can save in the middle of a print. You can also save after the print ends; the value goes to the material of the print that just ran.

On a tool changer, this Save writes only the material's offset. Unsaved tool offsets keep their own **Save** on the tool offset calibration screen, because saving those can restart Klipper.

**Which material is "the print's material"?**

- A print you start **from the screen** uses the material the file prints the most of, by weight. On a multi-color print that is usually the main color's material, not the first one. (With HelixScreen's macro, the screen tells the printer which one; see the gotchas for the K2.)
- A print started **anywhere else** uses the first filament your slicer names in `MATERIAL=`.

---

## Stored Meshes per Material

This needs HelixScreen's macro; the K2 firmware handles its meshes its own way.

1. Heat the bed to the temperature you print the material at.
2. Calibrate a bed mesh on the **Bed Mesh** screen.
3. When it finishes, HelixScreen offers **"Save as PETG mesh?"**, picking the material whose usual bed temperature is closest to your bed's. Tap **Save**.
4. Accept the usual prompt to save the configuration. Klipper keeps bed meshes in `printer.cfg`, so this one restarts Klipper. Do it while the printer is idle.

From then on, `HELIX_MATERIAL_OFFSET` loads that mesh at the start of each print of that material. If your `PRINT_START` makes its own mesh afterwards, that fresh mesh is used instead.

---

## Pressure Advance per Material

The same `HELIX_MATERIAL_OFFSET` line also applies a pressure advance for each material, once you save one from the pressure advance tuner's result screen with **Save for <material>**. See [Saving pressure advance for a material](calibration.md#saving-pressure-advance-for-a-material). It has its own switch, **Pressure advance by material**, on this settings screen, so you can use either feature without the other. A material with no saved pressure advance prints with the values in your printer's config. It isn't offered on printers with more than one extruder.

Turn pressure advance off in your slicer's filament profile, or the slicer's value replaces the material's.

---

## The Default Offset

**Any other material** (DEFAULT) is used when:

- the print's material has no entry of its own, or
- the slicer didn't pass a material at all.

If you never set it, it is 0, which means no offset beyond your probe's own.

---

## Gotchas and Limitations

- **The offset is on top of your probe's Z offset.** The per-material value is a G-code offset added to whatever your probe's `z_offset` already gives. It is never written into the probe's own setting. Tune the probe once with the normal Z calibration, then use the per-material values for the small differences between materials.
- **Turning it on changes what Save does.** With the setting on, **Save** always writes one material's value and never changes the probe's offset.
- **Turning it off depends on the printer.** With HelixScreen's macro, switching the setting off also switches the macro off on the printer, so prints stop applying the per-material values and **Save** goes back to the normal machine-wide save. On a printer whose own start macro keeps the table (`_START_PRINT_VARS`, such as the K2), that macro applies its offsets on every print whatever HelixScreen's setting says. There, **Save** with the setting off is refused with a message, because saving the offset into the probe as well would apply it twice. Turn the setting on to save for the print's material, or remove the offsets from your start macro to go back to a single offset.
- **Screen starts and other starts can pick different materials.** A screen start uses the material printed most by weight; a start from Mainsail, Fluidd or the slicer uses the first filament the slicer names. On a single-material print they are the same.
- **K2 (`_START_PRINT_VARS`) prints always use the slicer's material.** The K2's start macro reads only the slicer's `MATERIAL=`, so a multi-material print started from the screen still uses the material the slicer passed, and Save writes to that material. If the slicer passes none, both use DEFAULT.
- **No `MATERIAL=`, no per-material offset.** If the slicer doesn't pass a material, the default offset is used, and Save writes the default.
- **Not offered when your firmware stores the Z offset itself.** On the FlashForge AD5M and AD5X with ZMOD or Forge-X, Creality printers with the Helper Script's Z-offset saving, and tool changers whose firmware keeps an offset per head, the firmware re-applies its own value at every print and would fight a second one. The setting isn't shown there.
- **Something that sets the offset after `HELIX_MATERIAL_OFFSET` wins.** The last `SET_GCODE_OFFSET Z=` in your start sequence decides. If a later macro sets its own offset (a tool pickup on a tool changer, a probe "touch" routine, or another offset macro), the per-material value is replaced. Call `HELIX_MATERIAL_OFFSET` after anything like that, or remove the other one.
- **An adaptive mesh replaces the stored one.** A `BED_MESH_CALIBRATE` after `HELIX_MATERIAL_OFFSET` in your `PRINT_START` makes a fresh mesh, so the stored per-material mesh is only used by prints that don't mesh.
- **The macro must have run since Klipper last started.** With HelixScreen's macro, the screen learns the print's material from the macro itself. Until the first print after a Klipper restart has run it, no Save is offered. If Save never appears, check that your `PRINT_START` calls `HELIX_MATERIAL_OFFSET`.
- **A `_START_PRINT_VARS` file HelixScreen can't find: changes don't survive a restart.** If the section is in more than one loaded file, or in none that `printer.cfg` loads (for example only in a file included by an absolute path), or your `printer.cfg` loads more than 64 config files or one larger than 1 MB, the screen still reads the values and Save still changes the running value, but it can't write the file. You'll see **"Applied for this session only"** with the reason. Keep the section in one loaded file.
- **A new material on a K2 waits for a restart.** If you save for a material that `_START_PRINT_VARS` doesn't list yet, HelixScreen adds its line to the file, and the value starts working after the next Klipper restart.
- **Material names.** With HelixScreen's macro, `-`, spaces, `+` and `.` in a material name become `_`, so `PETG-CF` and `PETG CF` share one entry. Quotes, backslashes, `#` and `;` are dropped (the console says so), so a filament type like `PLA "Silk"` is used as `PLA SILK` instead of stopping the print. A name with other symbols (such as `/`) can't be stored, and that print uses the default.
- **Saving a mesh restarts Klipper.** Unlike the offsets, a stored mesh is written by Klipper's `SAVE_CONFIG`. A mesh calibrated on a cold bed isn't offered for any material.
- **Prints started from the Job Queue widget** use the slicer's first filament rather than the most-by-weight material.
- **A rewritten copy uses the slicer's material.** When HelixScreen prints a modified copy of your file (for example to skip a step you turned off), the copy has a different name, so the printer uses the slicer's `MATERIAL=` for it instead of the most-by-weight pick.

---

## Related

- [Printing](printing.md): starting a print and the Tune overlay
- [Z offset guide](z-offset.md)
- [Settings: Printing](settings/printing.md#z-offset-by-material)
- [Advanced](advanced.md): installing the helper macros
