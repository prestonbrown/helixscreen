# Filament Tracking & Spoolman

HelixScreen keeps track of what filament is loaded and how much of it is left: the material, brand, color and remaining weight of each spool. It does this in two ways. A built-in tracker works on its own, and a deeper integration is available if you run a [Spoolman](https://github.com/Donkie/Spoolman) server for your filament inventory.

This page explains what is tracked in each mode, how remaining weight is kept up to date, and how to connect Spoolman. For the hands-on filament controls (load, unload, purge, AMS slots), see [Filament Management](filament.md).

---

## The Two Modes

| | Without Spoolman | With Spoolman |
|---|---|---|
| **What you set** | Material, color, brand and remaining weight per spool, entered on the touchscreen | The same details, filled in from your Spoolman inventory when you link a spool |
| **Where it is stored** | On the printer, so it survives restarts and reboots | In your Spoolman database, shared with every tool that reads it |
| **How usage is tracked** | HelixScreen estimates it from how much filament each print uses | Spoolman subtracts usage itself, through Moonraker; HelixScreen shows the result |
| **Best for** | One printer and no inventory system | Many spools, or more than one printer |

Everything works without Spoolman. Connecting it later adds the inventory and does not erase anything.

---

## Tracking Without Spoolman

Nothing needs to be turned on.

### Telling HelixScreen what is loaded

**A single spool (no multi-filament system):** tap the spool icon on the Filament panel to set up the **external spool**: material, color and brand. Once it is set, the preset heat buttons, the purge temperature and the **Active Spool** widget on the Home panel all use it. See [External Spool Configuration](filament.md#external-spool-configuration).

**A multi-filament system:** each slot has its own material, color, brand and remaining weight. Systems that read a spool's tag (Creality CFS, Snapmaker U1) fill these in when you seat a spool. On other systems, tap a slot and choose **Edit Spool** to enter them yourself. See [Editing Filament Properties](filament-ams-panel.md#editing-filament-properties).

### Where a lane's details come from

HelixScreen keeps no private copy of your lanes. A lane shows, in this order of priority:

1. **What your filament system holds.** AFC, Happy Hare, the CFS, the ACE, the QIDI Box, the AD5X and the Snapmaker U1 each remember some details of a spool themselves, at least color and material.
2. **The lane record on the printer.** Brand, spool name, weights and, where the system cannot hold it, the Spoolman link are kept in a record that OrcaSlicer, Mainsail, Fluidd and other screens read too. See [Filament Sync with OrcaSlicer](orca-filament-sync.md).
3. **Spoolman**, for the spool the lane is linked to. It fills in only what the first two leave blank. Remaining weight is the exception: for a linked spool, Spoolman's weight comes first.

Because everything lives on the printer:

- **A second screen agrees with this one.** Another HelixScreen, Mainsail or Fluidd showing the same printer sees the same lanes, and a change made on any of them shows up here within about ten seconds.
- **Saving waits for the printer.** The spool editor shows **Saving...** and closes once the printer has the new details. While the filament system is busy loading or unloading, it says the save waits for that instead, for example **Saves when the load on Lane 2 finishes.** If the printer cannot take the details, the editor stays open, keeps what you typed and shows a line above the spool, for example **Not saved: the printer did not confirm it. Try again.** Nothing is queued to retry later.
- **Editing waits for the connection.** While HelixScreen is connecting or reading the lanes for the first time, **Edit Spool** is unavailable and the editor shows **Loading lane details...**. While the printer is disconnected, edits are refused.

### How remaining weight is estimated

When a spool has a known remaining weight, HelixScreen keeps it current as you print:

- When a print starts, it takes the spool's current weight as the starting point.
- While the print runs, it follows the filament length the printer reports as used and converts it to grams using the material's density and your printer's configured filament diameter. The remaining weight on screen drops as the print goes.
- The new weight is saved to the printer about once a minute during the print, and again when the print pauses, finishes, is canceled or fails.
- If you edit the spool's weight during a print, HelixScreen starts counting again from the number you entered.

On a multi-filament system with one extruder (Happy Hare, CFS, ACE, AD5X and similar), only the loaded slot is charged. On a tool changer, each tool's own extruder charges the slot it is assigned to.

This is an **estimate**, not a scale reading, so it is only as accurate as the starting weight and material you entered. A spool is skipped, and its weight does not change, when:

- its material is not one HelixScreen knows the density of, or its remaining weight is unknown;
- it is linked to a Spoolman spool, because Spoolman does the counting for it;
- it is the external spool and the printer has a load cell set up to weigh it (the load cell is used instead).

If your filament system reports a weight itself, for example from a spool tag, the screen shows that number in place of the estimate.

---

## Tracking With Spoolman

Spoolman is a free, self-hosted filament inventory manager. With it connected, HelixScreen becomes a front end to your spool library: link real spools to the printer, browse your inventory on the touchscreen, and let Spoolman keep the record of how much each spool has left.

HelixScreen talks to Spoolman **through Moonraker**. You give HelixScreen your Spoolman address, and it configures Moonraker to relay the requests.

### Connecting Spoolman

You need a running Spoolman server on your network. Then, on the printer:

1. Open **Settings > Printing > Spoolman**.
2. Under **Server Setup**, enter your server's **IP Address / Hostname** and **Port** (the port starts as `7912`).
3. Tap **Connect**.

HelixScreen checks that the server is reachable and sets up Moonraker for you; you do not edit `moonraker.conf` by hand. Once connected, the page shows **Spoolman Server** with **Change** and **Remove** buttons. **Remove** asks you to confirm, then takes the Spoolman setting out of Moonraker and restarts that service.

Every setting on that page is described in [Settings > Printing > Spoolman](settings/printing.md#spoolman).

### Weight sync

With Spoolman connected, HelixScreen does not subtract weight itself for linked spools. Spoolman does, against the **active spool**, as the print runs. HelixScreen reads the new weight back so the screen stays current:

- **Sync with Spoolman**, under **Settings > Printing > Spoolman**, is on by default. The switch is saved but does not stop the reading: the Home, multi-filament system and Filament Management screens still read weights while they are open, and the switch only affects the reading while the Spoolman settings page itself is open.
- Weights are also read again whenever a print starts, pauses or completes.
- **Refresh Interval**, shown while **Sync with Spoolman** is on, offers 30 s, 1 min, 2 min and 5 min. The choice is saved, but the screen still checks every 30 seconds whichever you pick.
- On a printer with several tools or lanes, HelixScreen switches the active spool at each tool change, so each tool's filament is charged to that tool's spool. Nothing to turn on; see [Spool switching at each tool change](settings/printing.md#spool-switching-at-each-tool-change).

HelixScreen writes to Spoolman only when you make a change (linking a spool, editing a spool, creating one, saving a pressure advance value), and when it switches the active spool as described below.

> **What the printer holds comes first.** A lane shows what your filament system or the printer holds for it. Spoolman's details fill in only what the printer leaves blank (remaining weight excepted), and only for the spool the lane is linked to. A color set on the printer's own menu (on an AD5X, for example) therefore shows on the lane even when a Spoolman spool is linked.

![The weight sync settings on the Spoolman page](../../images/user/spoolman-settings.png)

1. Sync with Spoolman.
2. Refresh Interval.

### Browsing and linking spools

![Spoolman inventory panel](../../images/user/advanced-spoolman.png)

With Spoolman connected, **Advanced > My Spools** lists your spools:

- **The list.** Every spool in your Spoolman database, most recently used first. Each row has a color-coded spool picture, the name, then the spool number, weight and percentage left, when it was last used and where it is stored. On the right is the lane or external spool that holds it, with a check mark on the active spool. The name ends with the color: the one saved in a Spoolman extra field called `color_name` (Bambuddy's own field works too), or else one worked out from the swatch. A warning icon marks any spool that is running low. A spool nothing was taken from reads **Full**.
- **Search and filter.** Type in the search box, which says how many spools there are, to find a spool by vendor, material, filament name, color, location or ID number. When any spool has a storage location, a location dropdown appears beside the search box.
- **Header buttons.** **New Spool** (**+** on small screens) creates a spool (below), the QR button scans a spool label and opens that spool's menu, the refresh button reloads the list, and the gear opens [Spoolman settings](settings/printing.md#spoolman).
- **If the list cannot be read**, it says so; tap the message to try again.
- **The spool menu.** Tap a spool for **Use...**, **Edit**, **Print Label** (which asks you to set up a label printer first if you have none), **Duplicate**, **Archive** and **Delete**. Archive asks you to confirm and can be undone from Spoolman's own web page. It is not offered for the active spool.
- **Use...** asks where the spool goes:
    - each lane, the external spool, and **Next Load** on Happy Hare and AFC (see [Next load](filament-ams-panel.md#sidebar))
    - each place says what it holds; **here now** is where the spool already is
    - a gray place cannot take it, and says why
    - the lane feeding a print reads **printing**; fix its record from that lane's own menu
    - a printer with only an external spool does not ask
    - the message that follows has **Undo**, which also gives a moved spool's old lane or external spool its spool back
    - **External Spool** also makes it Spoolman's active spool, unless the printer does that itself
    - pick the external spool's own spool again to send it as the active one once more
- **Link a spool to a slot.** Tap a slot and choose **Choose Spool**, then tap **Use** on a spool. The slot takes that spool's brand, material, color and temperatures. A spool already in another slot moves to this one, unless it is feeding the current print. See [Putting in a different spool](filament-ams-panel.md#putting-in-a-different-spool).
- **Scan to link.** Scan a QR-coded spool label to look the spool up and link it. See [Barcode Scanner](barcode-scanner.md) and [Label Printing](label-printing.md).

### Spools without Spoolman

A printer that keeps its spools in the local spool registry (kept by the tag reader's Klipper module, `lanetag-klipper`) has no Spoolman, but **Advanced > My Spools** still opens its spools. The list, search and location filter work as above. Tap a spool for **Use...** (as above, without Next Load), **Edit**, **Archive** and **Delete**:

- **Edit** changes the remaining weight, the empty spool weight, location, lot number, notes and color. A remaining weight you type is what is left on the spool; the registry works out how much was used.
- A spool whose full weight nobody stated shows no weight. Type what is left to set it.
- **Archive** hides the spool from the list. **Delete** removes it for good, and is refused while the spool is feeding.
- There is no price, **Duplicate**, **Print Label**, scan button or Spoolman settings gear: those belong to Spoolman.

When a tag reader or another screen changes a spool, the open list updates by itself.

On a slot, the same spool controls work with local spools:

- **Choose Spool** in the slot menu, or in the slot's editor, lists the local spools. Tap **Use** to link one. A spool already in another slot moves to this one.
- Editing a slot that holds a local spool changes that spool. A new weight is written as is. A different material, brand or name asks first, and you can update the spool or unlink it and keep the slot as it is.
- **New Spool** in the editor makes a local spool from the slot's material, brand, name, color and weight. It needs a material and a color, and a full spool counts as 1000 g unless you set another weight.
- **Remove** on the slot offers to archive the spool when it is empty.

#### Copying local spools to Spoolman

When you add Spoolman to a printer that has local spools, **Settings > Printing > Spoolman** shows **Copy local spools to Spoolman** with the number of spools still to copy. Tap it, confirm, and it counts through the copy. Each spool is archived locally once it is copied, and a slot that held it switches to the Spoolman spool, unless you linked that slot to a Spoolman spool in the meantime. The row is hidden when there is nothing to copy.

### Adding a spool

Tap **New Spool** (**+** on small screens). The [Filament page](filament-ams-panel.md#the-filament-page) opens first, so you can say what the spool is:

1. Pick a brand and product, or search. A search also looks in SpoolmanDB (Spoolman's public catalog) when your Spoolman server offers it.
2. For a filament nothing lists, tap **+ New Filament** or **+ New Brand**.
3. Tap a color on the form. The circle at the end of the color row opens the full color panel.
4. For a spool that isn't a full 1 kg, tap **Remaining** and pick a size under **Full spool of**.
5. Tap **Save**.

**Spoolman Details** has the spool size, the empty spool's weight, price, location, lot and notes.

### Adding a slot's spool to Spoolman

A slot you set up by hand, or one whose spool came from a tag, isn't in Spoolman until you add it. When Spoolman is set up, the slot's spool editor offers this in one tap:

1. Tap the slot and choose **Edit Spool**, then start a new spool (**New Spool**), or change the slot's spool.
2. Tick **Add to Spoolman** and tap **Save**.
3. HelixScreen adds the spool to Spoolman with the slot's brand, material, color and weight, and links the slot to it. If Spoolman already has an unused spool of that filament, it asks **Use an existing spool?**: **Use #N** puts that spool in the slot, **New spool** adds a new one. In the color panel, the product's Spoolman colors show as chips, and the external spool offers colors and multi-color like any lane.

From then on Spoolman tracks the spool's weight. Spoolman needs a brand, a material and a color; if one is missing, a message says which, so you can pick it in the editor and try again. See [Adding a slot's spool to Spoolman](filament-ams-panel.md#adding-a-slots-spool-to-spoolman).

Putting a new spool in an empty slot adds it to Spoolman too: **Same Filament, New Spool** on the empty slot starts it in one tap, and **New Spool** does it from a blank one, in both cases when you tick **Add to Spoolman** before you tap **Save**. The brand list there leads with your recent and [favorite](filament-ams-panel.md#favorite-filaments) brands.

### Archiving a spool when you clear its slot

When a Spoolman spool runs out, clearing its slot can archive it in Spoolman at the same time:

1. Tap the slot, choose **Edit Spool**, and tap **Remove**.
2. Leave **Spool is empty, archive it in Spoolman** ticked. It is ticked for you when the spool ran out or has less than 20 g left; untick it to keep the spool in your inventory.
3. Tap **Clear**.

The spool is archived only once the slot has really been cleared, and only the spool that was in that slot. An archived spool can be brought back from Spoolman's own web page.

### Which spool Spoolman charges on a multi-filament system

Moonraker records usage against one spool at a time: Spoolman's **active spool**. If no spool is active during a print, no spool is charged. On a system with lanes (CFS, AFC, Happy Hare, QIDI Box, ACE and others), HelixScreen sets the active spool for you:

- **When a lane becomes the loaded one** and is linked to a Spoolman spool, that spool becomes active. This happens on every load, including reloading the same spool.
- **Linking a spool to the lane that is already loaded** makes it active straight away; you do not need to unload and reload.
- **Only the link counts.** Names play no part: a spool whose filament Spoolman calls "RePETG" is charged the same as one called "PETG", whatever your slicer profile is named.
- **A print started before the lane was linked is not tracked**, and neither is a print from a lane with no linked spool. Link the spool first, then print.
- **Unloading does not clear the active spool.** The last one set stays active until another is set.

Some systems set the active spool themselves, and HelixScreen leaves it to them: **AFC**, **Happy Hare** when its own Spoolman support is on, **INDX** when its tool-change macros set the spool, and a **Snapmaker U1** with SpoolLink. On the **AD5X IFS**, HelixScreen never changes the active spool on its own; it changes only when you set it.

> **Creality CFS:** a CFS lane counts as loaded once the toolhead's filament sensor sees filament from it. While a load is still feeding, the Active Spool widget shows no spool; the lane's spool is active by the time the filament reaches the toolhead.

### Spool tags

A spool can carry an RFID or NFC tag. What HelixScreen does with it depends on the reader.

**A tag reader running LaneTag** (the `lanetag-klipper` module on the printer):

- Scan a spool and a **Spool scanned** page shows it. Under **Put it in:**, tap the lane it went into. **Add to Spoolman** appears when the tag's spool can be added.
- On other screens, a message reads **Spool tag read** with a **Pick lane** button.
- To aim at one lane first, tap the slot, then **Scan Spool Tag**, and hold the tag to the reader within a minute.
- A spool Spoolman does not know keeps the weight its tag states.
- **Settings > Printing > Spoolman** shows the reader as **Spool Tag Reader**. **Pick the Lane Here** (on by default) decides whether a tag read opens the picker on this screen.

**AFC lanes with their own reader:** tap the slot, then **Scan Spool Tag**, to read that lane's tag.

**Moving a tag.** Pick a spool for a lane whose tag belongs to another spool, and HelixScreen asks **Move this tag?** (AFC, the K2 CFS and Lane Status systems). Tap **Move** or **Not now**. **Undo** puts the old pairing back.

**Snapmaker U1 with the Extended Firmware's SpoolLink** (needs Spoolman): a spool you link to a head reaches SpoolLink, and a spool SpoolLink names appears in HelixScreen. When you link a spool to a head whose tag belongs to no spool or another one, it asks **Remember this tag?**. **Not now** leaves the tag alone. This has not been tried on a U1 yet.

### Spools named by a tag

On systems that read a spool's tag, a tag that names a Spoolman spool links the slot to that spool, just as picking it by hand would. A tag naming a spool Spoolman does not have gets a short notice and leaves the slot alone. **Link Spools from Tags** in the filament system's settings turns this off.

Per-lane tag readers (systems that publish a Lane Status interface) can also hold a tag that names no spool at all. Pick a spool for that lane while the tag is seated, and HelixScreen pairs the tag with your pick. The next time that tag is seated, the lane links to that spool by itself. Your own pick always wins, and picking a different spool while the tag is seated re-pairs it. A link made any other way, such as by the firmware or another screen, never creates a pairing, and a reader that serves several lanes is never paired.

Pairings need Spoolman. With Spoolman 0.27.0 or newer they live in Spoolman's own tag table, shared by every printer and tool on that Spoolman. With an older Spoolman they live in Moonraker's database on the printer, and move into Spoolman's tag table on their own after you upgrade Spoolman.

### Pressure advance per filament

A printer can get its pressure advance from five places. When more than one has a value, the first one in this list wins:

1. **Your print file.** If your slicer's filament profile has pressure advance turned on (OrcaSlicer: **Enable pressure advance**), the file sets it, and that value is used for the whole print.
2. **The lane.** The value saved on the lane the spool is in: **Save to Spool** after a calibration, or **Edit Spool > Lane Settings > Pressure advance**.
3. **The spool's filament in Spoolman.** Saved by **Save to Spool** when you use Spoolman. Every spool of that filament shares it.
4. **The material.** Saved with **Save for PLA** (or your material) after a calibration.
5. **The printer's config.** Saved with **Save to Config**. This is the default for every filament.

HelixScreen sets the lane or Spoolman value when a spool starts feeding. With a print file that leaves pressure advance alone, it also sets it during a print:

- At the start, for the loaded lane. **Pressure advance by material** (under **Settings > Printing > Z Offset by Material**) decides only whether the material's value is used when the lane has none.
- At each filament change, including a runout or endless-spool swap to a backup lane, within about 2 seconds. This needs **Settings > Printing > Pressure advance per lane**.
- Only with the HelixPrint plugin and its pressure advance helper installed.
- Only on AFC, Happy Hare, klipper-toolchanger, Anycubic ACE, and a Creality CFS running the community box firmware. Stock CFS, IFS and ZMOD keep the start's value for the whole print.

**Why didn't my saved value apply?**

- Your print file sets pressure advance. Turn it off in the slicer's filament profile to use saved values.
- The value was saved for a different nozzle size. Calibrate again on this nozzle.
- A spool tag reader is set to control pressure advance.
- Your printer uses a nonlinear pressure advance model (Kalico). Saved values are single numbers and are not used there.
- The pressure advance helper is not installed. Then a lane value is not used during a print.
- Your filament system has no change during a print (stock CFS, IFS, ZMOD). Then each lane prints with the start's value.
- A higher entry in the list has a value. A lane value hides the Spoolman one.

**Which one is in use?** Open **Tune** while printing. The **PA** row says where the current value came from, for example "From Lane 2" or "From the print file". **Edit Spool > Lane Settings** shows what applies while a lane has no value of its own.

**Getting it into OrcaSlicer.** OrcaSlicer does not read Spoolman directly. [spoolman2slicer](https://github.com/bofh69/spoolman2slicer) turns your Spoolman filaments into OrcaSlicer profiles, and its templates already read the `pressure_advance` field. HelixScreen also keeps the latest results in Moonraker's database for slicer plugins to read.

---

## Seeing How Much Is Left

However it is tracked, remaining filament shows in the same places:

| Where | What it shows |
|---|---|
| **Active Spool** widget (Home panel) | The loaded spool's color, material, brand and, at wider sizes, what is left, for example 750 g · 75%. Works with or without Spoolman |
| **Multi-filament system screens** | What is left on the loaded slot and on each slot, as grams and a percent (850 g · 85%), or the percent alone where space is tight |
| **Edit Spool** editor | The slot's remaining weight, its spool size and the percent left, for example 850 g of 1 kg · 85% |
| **Spoolman inventory** | Weight and percentage left for every spool, with a warning icon under 100 g |

**Running out** mid-print is caught by your filament sensors and multi-filament hardware, not by the weight number. The printer's firmware pauses the print and HelixScreen guides you through reloading. On **AFC** and **Happy Hare**, a backup slot you configured can take over automatically (Endless Spool). On the **Creality CFS**, **Auto-Refill** is run by the box and always pauses first: it switches only when Auto-Refill is on and another slot holds the exact same material and color. See [Reading Error States](filament.md#reading-error-states), [Slot Context Menu](filament.md#slot-context-menu) and [Sensors](sensors.md).

> **Tip:** The remaining weight is only as good as the starting number. When you load a fresh spool, set its weight (in the Edit Spool editor, or by linking a fresh Spoolman spool) so the estimate starts from the right place. A spool whose weight HelixScreen doesn't know shows as full: a full spool of its size, or 1 kg when the size isn't known either.

---

## Which Should I Use?

- **Want the touchscreen to know what is loaded and roughly how much is left?** The built-in tracking does that with nothing to install.
- **Juggling many spools, or several printers?** Run Spoolman for a real inventory shared by everything that talks to Moonraker.

---

## See Also

- [Filament Management](filament.md): load and unload, AMS slots, drying and humidity, and the spool editors
- [Settings > Printing > Spoolman](settings/printing.md#spoolman): every Spoolman setting in one place
- [Sensors](sensors.md): filament runout and motion sensors
- [Barcode Scanner](barcode-scanner.md): scan Spoolman QR codes
- [Label Printing](label-printing.md): print spool labels that link back to Spoolman

---

**Next:** [Bluetooth Setup](bluetooth-setup.md) | **Prev:** [Filament Management](filament.md) | [Back to User Guide](../USER_GUIDE.md)
