# Filament Sync with OrcaSlicer

OrcaSlicer can ask your printer which material and color is in each slot, and set up its filament list to match. Back to [Filament Management](filament.md).

This page describes OrcaSlicer 2.5.4. Releases from 2.3.2 on can read the printer's slots, but their screens may differ.

---

## Which Systems Sync

| Your setup | Who tells OrcaSlicer | Limits |
|------------|----------------------|--------|
| AFC (Box Turtle and others) | AFC itself | External spool is not sent. Newer AFC lists tools (T0, T1), so a lane with no tool is left out |
| Happy Hare | Happy Hare itself | External spool is not sent |
| Creality K2 with CFS | The CFS itself, with Orca's K2 printer profile. HelixScreen's slot records otherwise | With the K2 profile, only what the CFS holds; no external spool |
| Snapmaker U1 | The U1's firmware, with Orca's U1 printer profile | Four toolheads only. ACE slots added by multiACE are not sent |
| QIDI printer with a Box | HelixScreen with Orca's **Moonraker** agent, or the Box itself with Orca's **QIDI** agent (the Q2 profile's default) | Only the QIDI agent can pick Box slots when Orca starts the print |
| QIDI printer without a Box | HelixScreen. Change **Printer Agent** to **Moonraker** | Only the external spool, as a single filament |
| FlashForge AD5X | HelixScreen | On Kiln OS with plugin API 1.12 or later, Kiln does it, and the external spool is not sent |
| Tool changers, including MedusaHC, INDX and Creator 5 | HelixScreen | A tool shows once you set it, or the firmware reports its filament. A tool changer running AFC follows the AFC row |
| ACE | HelixScreen | A slot shows once the ACE reads its material from a tag, you set it, or you link a Spoolman spool |
| OpenAMS | HelixScreen, or `openams_spoolman` if installed | Without it, a slot shows once you set it. With it, you get one entry per tool, not per bay |
| Other systems that publish Lane Status | That system | You cannot edit these slots on HelixScreen |
| No filament system | HelixScreen | Only the [external spool](filament.md#external-spool-configuration), as a single filament |

Where each system stores its details: [supported printers](supported-printers.md#where-each-system-keeps-a-spools-details).

---

## How to Sync

**Once, to connect:**

1. In OrcaSlicer, pick your printer profile.
2. Check the profile's **Printer Agent**, which decides where Orca reads your spools:
   - Click the edit (pencil) icon next to the printer's name.
   - On the **Basic information** page, turn on **Advanced** if it is off.
   - Scroll to the **Advanced** group. **Printer Agent** is a few rows below **G-code flavor**.
   - For most Klipper printers, choose **Moonraker**. Leave the U1 and K2 profiles as they are.
   - **QIDI Q2 without a QIDI Box:** change **Qidi** to **Moonraker**. The Qidi agent does not see the spool you set on HelixScreen.
   - Save the profile.
3. Enter your printer's address in the profile's connection settings, plus the API key if your printer asks for one.

> **Host Type is not Printer Agent.** **Host Type**, in the connection settings, is how Orca sends prints. Setting it to Moonraker does not change where Orca reads your spools.

**Each time:**

1. Press the sync button in the filament list (**Synchronize filament list from AMS**). Orca says "AMS" for any filament system.
2. Choose **Overwriting** or **Mapping**.
3. Press **Synchronize now**.

| Choice | What it does | Use it when |
|--------|--------------|-------------|
| **Overwriting** | Replaces your project's filament list with the printer's slots, in order | You want the project to match the printer |
| **Mapping** | Keeps your project's list, and pairs each filament with a matching slot | The model is already colored and set up |

With a new, empty project, Orca may sync without asking.

---

## What to Watch Out For

![OrcaSlicer's sync dialog in Overwriting mode, with the project's old material above each printer slot](../../images/user/orca-sync-overwriting.png)

- **The top line of each tile is the project's old material**, not what is in the slot. Above, slot A4 holds white ASA but reads **4 PLA**. **Synchronize now** still gives ASA.
- **Mapping is selected every time the dialog opens.** It does not pair a PLA filament with an ASA slot. That filament stays as it was.
- **Pick your own preset once, after the first sync.** Later syncs keep it, as long as it was saved from the preset the sync would pick.
- **A synced filament takes the printer's color.**
- **Temperatures come from the Orca preset** you end up with, so check the preset.
- **Preferences > Filament sync mode** set to **Color only** never changes materials.
- **Precise names get shorter.** "ASA-GF" or "PLA Silk" on HelixScreen may arrive as ASA or PLA.
- **Check the preset before slicing when Orca has no family for a material, such as PEEK.** Orca 2.5.0 and older usually picks PLA; 2.5.1 and later keeps your earlier preset or picks a Generic one.
- **After you remove an ACE, Orca may still show its last spools.** They stay until another filament system writes those slots.
- **An exact preset needs a known product (Orca 2.5.0 or later).** Pick the product in HelixScreen's filament list, or name the Spoolman filament like it: brand "Elegoo", name "White Rapid PLA+". Anything else gets the material's Generic preset.

---

## Correct a Wrong Slot

1. On HelixScreen, open the [filament panel](filament-ams-panel.md), tap the slot, then **Edit Spool**.
2. Set the material and color, and save.
3. Sync again in OrcaSlicer.

If your Happy Hare fills its slots from Spoolman, or you use `openams_spoolman`, fix the spool in Spoolman instead.

---

## What Does Not Sync

- **Nothing comes back from OrcaSlicer.** Changing a filament in Orca does not change the printer's slots.
- Spool names and Spoolman links.
- Remaining weight.
- Pressure advance. See [getting it into OrcaSlicer](filament-tracking.md#pressure-advance-per-filament).
- Which slot each tool prints from. See [filament mapping](filament-mapping.md).
- Extra colors of a multi-color spool, from the slot records. Only the first color goes.

---

## For the Curious: Lane Data

Most systems keep one record per slot on the printer, called **lane data**. To see it, open this in a browser (if it does not load, add a colon and `7125` after the printer's name):

```
http://<printer>/server/database/item?namespace=lane_data
```

The agents in the U1, K2 and QIDI Q2 profiles mostly read the firmware instead. Not every system writes every field.

| Field | Meaning | OrcaSlicer 2.5.4 reads it (Moonraker agent) |
|-------|---------|------------------------|
| `lane` | Slot number, counting from 0 | Yes |
| `color` | `#RRGGBB` | Yes |
| `material` | Material type, in Orca's own name for it where it has one | Yes |
| `bed_temp`, `nozzle_temp` | Temperatures in °C | Read, but the preset you get sets the print temperatures |
| `filament_id` | Orca's ID for one filament preset | Yes, from 2.5.0 |
| `filament_type` | The precise type, such as ASA-GF | No |
| `vendor_name`, `name` | Brand and product | No |
| `spool_id`, `spool` | Linked Spoolman or printer-kept spool | No |
| `remaining_weight_g`, `total_weight_g` (AFC: `weight`, `initial_weight`) | Grams | No |
| `colors`, `color_mode` | Multi-color filament | No |
| `pressure_advance` and its `_source`, `_nozzle_mm` | Saved pressure advance | No |
| `scan_time`, `td` | When the record was made; how see-through the filament is | No |
| `extruder_index` | Which toolhead the lane feeds (AFC) | No |
| `writer`, `loaded`, `lane_name` | Who wrote it, whether a spool is in, the record's name | No |

Developers: the [full record format](../../specs/filament_slots.md).

Something wrong? See [Orca shows the wrong material after a sync](../troubleshooting/filament-systems.md#orca-shows-the-wrong-material-after-a-sync).
