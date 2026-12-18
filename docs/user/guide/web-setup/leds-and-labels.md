# Web Setup: LED Settings and the Label Printer

Two cards on the [Settings tab](settings-tab.md) cover pages that have more than switches: **LED Settings** and **Label Printer**. Both change the same settings as the printer's own pages, and both follow the tab's **Apply**, **Discard** and **Revert**.

---

## LED Settings

The **LED Settings** card is **Settings > Devices > LED Settings** in a browser: the **STARTUP**, **AUTO STATE** and **MACRO DEVICES** sections, with the same rows. [LED Settings](../settings/led-settings.md) explains what each one does.

- **LED on at Start** and **Startup Brightness**.
- **Automatic LED Control**, the devices it **Applies to**, and an action for each printer state (**Idle**, **Heating**, **Printing**, **Paused**, **Error**, **Complete**). The actions offered are the ones your lights can do.
- **Macro devices**: each device's **Name:**, **Type:** and macro fields (**On:** and **Off:**, **Toggle:**, or a list of presets), labeled as in the printer's macro editor. **Add macro device** adds one; **Remove** deletes one.

![The LED Settings card](../../../images/user/web-setup-leds.png)

### New G-code waits for you at the printer

A macro device's fields hold G-code that the printer runs when you switch that light, and an **AUTO STATE** action runs a macro device every time the printer reaches that state. So G-code typed in a browser doesn't take effect until someone at the printer agrees to it:

1. You type a macro the printer doesn't already have, for example a new **On:** command, and press **Apply**.
2. The browser shows **Waiting for someone to tap Save on the printer's screen.** Nothing has changed yet, and nothing from that **Apply** runs: no light button, no **AUTO STATE** action, no startup setting.
3. The printer's screen shows **Save LED macros from a browser?** with the exact G-code lines, one per line.
4. Tap **Save** on the printer to store everything from that **Apply**, or **Cancel** to throw all of it away. Tapping outside the dialog counts as **Cancel**.
5. The browser shows the result: **Saved: Save was tapped on the printer.** or **Not saved: the printer's screen declined it.** If the LED settings changed on the printer while the question was up, so that your change no longer fits them, it says **Not saved: the printer's settings changed before Save was tapped.**

![The confirmation on the printer's screen](../../../images/user/web-setup-led-confirm.png)

Read the lines before you tap **Save**. A macro you give a printer state runs each time the printer enters that state, so a macro that heats something, given to **Idle**, moves the printer to **Heating** and runs that state's action too.

Only new G-code asks. Renaming a device, reordering devices, changing an **AUTO STATE** action to a device you already have, or changing the startup rows goes through as soon as you press **Apply**.

While the browser is waiting, another **Apply** or **Revert** on this card says **The printer's screen is still asking about earlier G-code lines. Answer it there first.**

### While a macro device is open on the printer

If someone has a macro device open for editing on the printer's screen, the browser can't change the macro devices: the page says **A macro device is open for editing on the printer's screen. Save or close it there, then try again.** A new device that hasn't been saved on the printer yet doesn't appear in the browser.

---

## Label Printer

The **Label Printer** card holds what the printer's **Label Printer** and **Barcode Scanner** pages store. Both pages open from **Settings > Printing > Spoolman**; [Label printing](../label-printing.md) and [Barcode scanner](../barcode-scanner.md) cover setting them up.

| Row | What it changes |
|-----|-----------------|
| **Type** | **Network**, **USB**, or **Bluetooth** where the printer has Bluetooth |
| **Address** and **Port** | A network label printer's IP address or host name (for example `192.168.1.50` or `brother-ql.local`) and its port |
| **Label Size** | The sizes your label printer takes. A printer that measures its own tape shows **Auto-detect** instead |
| **Preset** | **Standard**, **Compact** or **QR Only**. A label too small for text offers **QR Only** alone |
| **Labels Per Sheet** | Only for a sheet printer found on the network |
| **Layout** | The barcode scanner's keyboard layout: **US QWERTY**, **German QWERTZ** or **French AZERTY** |

Some things stay on the printer's screen, because they need the device in your hand or a printer in front of you:

- **Choosing a USB or Bluetooth label printer, or a barcode scanner.** The card shows the one you chose, marked **(chosen on the printer's screen)**.
- Scanning for, pairing, connecting and forgetting Bluetooth devices.
- Picking a printer HelixScreen found on the network, and **Test Print**.

After you change **Type**, the card says **Apply to see the label sizes this type takes.** Press **Apply**, then pick the size.

**An address the printer can't use.** **Address** takes an IP address or a host name, nothing else: no `http://`, no port after a colon, no brackets around an IPv6 address. If an address saved earlier doesn't fit that, both the printer's page and the card show **This address is not one the printer can use. Enter an IP address or a host name.** The printer keeps the old address until you enter a new one.

**Labels print on their own.** When a label printer is set up, HelixScreen prints a label for every new spool you add to Spoolman, without asking. So changing **Address** decides where those labels go from then on. Every label print shows where it went: **Printing label on 192.168.1.50...**

---

[Back to Web Setup](../web-setup.md) | [Previous: Settings tab](settings-tab.md) | [Next: Files tab](files.md)
