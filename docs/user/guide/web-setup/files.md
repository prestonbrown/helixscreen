# Web Setup: Files Tab

The **Files** tab moves things between your computer and the printer: HelixScreen's log, Lua plugins, sound themes, custom icons and debug bundles. It also shows the printer's [calibration results and hardware health](history.md).

![The Files tab](../../../images/user/web-setup-files.png)

---

## HelixScreen log

The **HelixScreen log** card shows the newest lines of HelixScreen's log, so you can see what the screen is doing without opening a terminal.

- **Newest** picks how many lines to show: **200 lines**, **500 lines** or **2000 lines**.
- **Refresh** reads the log again.
- **Download log** saves the whole log file to your computer.

Passwords, tokens, API keys, e-mail and hardware addresses are removed on the printer before the log is sent, the same way they are removed from a debug bundle.

---

## Plugins

The **Plugins** card lists the Lua plugins installed on the printer, with each one's version, author, status and description.

- **Enable** turns a plugin on. A plugin that asks for permissions (for example to send G-code to the printer) shows **Enable plugin?** with the same explanation the printer's screen gives; it turns on only if you agree. If the plugin changed on the printer in between, the page says **The plugin changed on the printer. Check what it asks for and try again.**
- **Disable** turns it off. **Re-enable** turns on a plugin that stopped after a fault.
- **Output** shows what the plugin has written to the log since HelixScreen started.
- A plugin that is on shows its own settings under its name. A change is sent as soon as you make it.

Installing a new plugin isn't done here. Copy the plugin's folder into the printer's `config/helixscreen/plugins/` folder with Mainsail's or Fluidd's file manager, and it appears in this list.

---

## Sound themes

The **Sound themes** card lists the printer's sound themes. The ones HelixScreen ships are marked **built in**, yours are marked **uploaded**, and the one the printer plays now is marked **playing**.

To add your own theme:

1. Pick the theme's JSON file with the file picker.
2. Type a **Name**: 1 to 32 lowercase letters, digits, `-` or `_`.
3. Press **Upload theme**.

The printer checks that it can play the file before it keeps it. A theme can't take the name of one HelixScreen ships or one already on the printer, so an upload never replaces anything. Choose the new theme under **Settings > Sound** on the printer, or in the **Sound** card on the [Settings tab](settings-tab.md). [Custom Sound Themes](../settings/sound.md#custom-sound-themes) explains the file.

**Download** saves one of your themes to your computer, and **Delete** removes it from the printer. Download it first if you want to keep a copy. The theme the printer plays now can't be deleted: pick another one first.

---

## Custom icons

The **Custom icons** card lists your own icons, each with a preview and whether it is **one color** (it takes the tile's color) or **full color** (it keeps its own). An icon a Home tile shows is marked **in use** with the tile's name, and a file the printer can't use is marked **not used** with the reason.

To add an icon:

1. Pick a PNG, JPG or BMP with the file picker: at most 512 KB and 512 x 512 pixels. The **Name** fills in from the file name.
2. Change the **Name** if you like: 1 to 32 lowercase letters, digits, `-` or `_`.
3. Press **Upload icon**.

The printer reads the whole picture before it keeps it, and an upload never replaces an icon already on the printer. The printer holds up to 64 icons. Then pick it from a tile's **Configure** on the printer, under **Your icons** (see [Your own icons](../home-edit-mode.md#your-own-icons)).

**Download** saves an icon's file to your computer, and **Delete** removes it from the printer. An icon a tile shows can't be deleted: pick another icon for that tile first. **Revert** undoes the last upload or delete made from this page.

---

## Debug bundle

The **Debug bundle** card makes the same bundle **Settings > Help & About** makes on the printer: HelixScreen's log, the Klipper and Moonraker logs, settings and system details, with secrets removed.

**To send it to the developers:**

1. Press **Send bundle** and wait up to two minutes.
2. Post the share code the page shows with your report, on Discord or GitHub.

The page says how long to wait before the next one can be sent. If the screen is frozen, Web Setup can't make a bundle either: [send it from Mainsail or Fluidd](../../troubleshooting/display-touch.md#the-screen-is-frozen-or-black-send-a-debug-bundle-from-mainsail-or-fluidd).

**To save it on your computer instead:**

1. Press **Make bundle**. The page shows **Making the bundle. This takes up to a minute.**
2. When it's ready, press **Download bundle**.

Making a bundle again right away isn't allowed; the page says how long to wait. The bundle stays on the printer only until the next one is made, or until Screen Sharing is turned off.

---

## Troubleshooting

**"The printer is out of storage space."**
The printer doesn't have room for the bundle or the theme. Free some space under **Settings > System** (see [Storage](../settings/system.md#storage)), then try again.

**"The download did not finish. Try again."**
The connection dropped while the file was on its way. Nothing on the printer changed; download it again.

**"The file is not a sound theme HelixScreen can play."**
The file isn't in the form HelixScreen's own themes use, or has no sounds in it. See [Custom Sound Themes](../settings/sound.md#custom-sound-themes).

---

[Back to Web Setup](../web-setup.md) | [Previous: LED settings and the label printer](leds-and-labels.md) | [Next: Calibration results and hardware health](history.md)
