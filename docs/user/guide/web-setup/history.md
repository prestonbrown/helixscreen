# Web Setup: Calibration Results and Hardware Health

Two cards at the bottom of the [Files tab](files.md) show what the printer knows about its own state. They are read only: nothing here changes the printer.

---

## Calibration results

The **Calibration results** card lists each calibration the printer has run through [guided calibration](../calibration.md#guided-calibration), in the order guided calibration runs them: its name, what it found, and when.

It is the same history the tiles on the printer's **Calibration** screen show, for the printer the screen is connected to now. If no guided calibration has been run on this printer yet, the card says so. Right after the screen connects to the printer, it may say **The printer has not loaded its calibration history yet.**; open the tab again a moment later.

---

## Hardware health

The **Hardware health** card shows the printer's last hardware check, the same one **Settings > Devices > Hardware Health** shows on the printer ([Hardware Health](../settings/devices.md#hardware-health)):

- **Critical**: hardware the printer needs is missing, such as the nozzle heater.
- **Not found**: hardware that is in use, or that you accepted, is no longer reported.
- **New**: hardware HelixScreen hasn't seen before.
- **All hardware**: everything else, with its state: **In use**, **Accepted**, **Ignored** or **Not a tool**.

To set up, ignore or accept hardware, use **Settings > Devices > Hardware Health** on the printer. The browser only shows the list.

---

[Back to Web Setup](../web-setup.md) | [Previous: Files tab](files.md)
