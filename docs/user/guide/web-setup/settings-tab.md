# Web Setup: Settings Tab

The **Settings** tab changes HelixScreen's settings from your computer. It shows the same settings the printer's **Settings** screen does, with the same names and choices, grouped the same way, so anything you know from the touchscreen is where you expect it.

![The Settings tab](../../../images/user/web-setup-settings.png)

---

## What's on it

**Settings from the Settings screen.** Each page of the printer's **Settings** that has switches, sliders, lists or numbers appears as a card: **Display**, **Appearance**, **Touch & Input**, **Sound**, **Printing** with **Macro Buttons** and **Print Cost**, **Devices**, **System** and the rest. A setting the printer hides on its own screen (for example one that needs hardware your printer doesn't have) is hidden here too.

**Cards for the larger settings pages:**

| Card | What you can change | On the printer |
|------|---------------------|----------------|
| **Material Temperatures** | Each material's nozzle range, bed and chamber temperature, max flow, preheat macro, and whether the macro does the heating. **Reset to Default** puts a shipped material back | **Settings > Printing > Material Temperatures** |
| **Z Offset by Material** | The Z offset for each material, and the switches above them | **Settings > Printing > Z Offset by Material**; see [Z offset by material](../z-offset-by-material.md) |
| **Fans and sensors** | Fan names, sensor roles, each sensor's **Enabled** or **Invert** switch, and the switches above each group | [Fans](../fans.md) and [Sensors](../sensors.md) |
| **LED Settings** | Startup lights, Automatic LED Control and macro devices | [LED settings and the label printer](leds-and-labels.md) |
| **Label Printer** | Connection type, address and port, label size, preset, labels per sheet, and the barcode scanner's layout | [LED settings and the label printer](leds-and-labels.md#label-printer) |
| **Theme** | Every color of a theme in **Dark** and **Light**, and its corner and border sliders. Tick **Save as a new theme** to keep the original. **Export** saves a theme as a file and **Import** loads one | **Settings > Appearance > Theme Colors** |

---

## Apply, Discard and Revert

Changes you make stay in the browser until you press **Apply**. A dot on the **Settings** tab means there are changes not sent yet.

- **Apply** sends every change on the tab. The printer checks all of them first: if one isn't something the printer's own screen would accept, nothing is changed and the page names the one it refused.
- **Discard** drops the changes you haven't sent.
- **Revert** puts back what your last **Apply** replaced. If you changed the same setting on the printer's screen since, the printer keeps what you set there and the page tells you it left it.

Some messages you may see:

| Message | What it means |
|---------|---------------|
| **Saved** | Everything went through |
| **Saved. The screen adjusted: ...** | The printer stored a slightly different value for the settings it names, for example rounded to a step its own control allows. The card shows what it stored |
| **A list on the printer changed since this page loaded, so nothing was applied. Reload the page and pick again.** | A list you picked from (screensavers, sound themes, sound outputs) changed on the printer. Reload so your choice points at the right entry |
| **Another printer is active now, so nothing was reverted.** | The screen switched to another printer since your Apply. Revert only works on the printer the change was made on |
| **The theme editor is open on the printer's screen. Close it there, then apply.** | Someone is editing a theme at the printer. Theme changes wait until it is closed there |

---

## During a print

Nothing on the **Settings** tab waits for a print to finish, the same as on the printer's screen. That includes **Z Offset by Material**: saving an offset moves nothing and restarts nothing, so it is allowed while printing.

**Z Offset by Material** saves one material at a time, so the page shows **Saving on the printer...** until the printer has stored every value. An offset stored outside today's range of -1 to 1 mm is marked; the printer still uses it, but you need to enter a value inside the range to change it.

---

## What isn't offered

These stay on the printer's own screen, because a mistake could lock you out of this page, they need someone at the printer, or they only take effect after a restart:

- **Safety & Alerts**, and **Allow cold load/unload** and **Confirm tool changes**
- **Screen Sharing** (sharing, control and pairing)
- **Screen Rotation**, **UI Scale** and **Scroll Guard**, which need a restart
- **Share Usage Data**, which you agree to on the printer next to what it sends
- **Update Channel**
- The **HelixPrint** plugin's feature switches
- The Printer Manager, **Network Settings**, the screen lock PIN and touch calibration, which are on pages the tab doesn't show

---

[Back to Web Setup](../web-setup.md) | [Previous: Layout](layout.md) | [Next: LED settings and the label printer](leds-and-labels.md)
