# Web Setup: Arranging the Home Screen from a Browser

Web Setup lets you arrange HelixScreen's home screen from a computer, with a mouse and a big window, instead of on the printer's touchscreen. You drag widgets around, resize them, add and remove pages, and press **Apply**. The printer's screen changes a moment later, with no restart.

![Web Setup in a desktop browser](../../images/user/web-setup-editor.png)

Web Setup comes with [Screen Sharing](screen-sharing.md): when **Share Screen** is on, Web Setup is on too. There is nothing else to turn on.

> Web Setup isn't available in the Android app or on the BigTreeTech K-Touch.

---

## Opening it

Use the Screen Sharing address with `setup/` added to the end:

| Your printer | Address |
|---|---|
| Asks for a code to watch the screen | `http://<printer address>:7130/setup/` |
| Watching needs no code | `http://<printer address>/helixscreen/screen/setup/` |

`<printer address>` is the IP address or name you already use for Mainsail or Fluidd. [Screen Sharing § Two ways it works](screen-sharing.md#two-ways-it-works) explains which kind your printer is.

Web Setup asks for the pairing code the first time a browser opens it, on every printer, even if **Allow Remote Control** is off. Open **Settings > Connection > Screen Sharing** on the printer, read the **Pairing Code**, and type it in while that page is still showing: the printer only accepts the code while it is on its own screen. A browser you already paired for Screen Sharing is paired for Web Setup too.

If the printer's screen is locked with a PIN (**Settings > System > Security**), Web Setup also asks for that PIN before it shows anything. Once entered, it stays unlocked in that browser while you work: after 15 minutes without using it, or 2 hours in all, it asks again. Changing or removing the PIN on the printer, or **Forget Paired Browsers**, asks again at once. After five wrong PINs in a minute the browser has to wait before trying again, and after ten wrong PINs in a row it is signed out and has to be paired again with the code on the printer's screen. None of this affects the lock screen on the printer itself.

---

## Editing the layout

The middle of the page shows the home screen at its real shape, with the navigation bar where your printer has it.

- **Add a widget:** click it in the **Widgets** list on the left. Widgets your printer can't use right now (for example a chamber temperature without a chamber sensor) are greyed out; hover over one to see why.
- **Move a widget:** drag it.
- **Resize a widget:** drag its bottom-right corner. Each widget only grows and shrinks to sizes it can draw.
- **Remove a widget:** select it and press **Delete**, or use the button in the **Selected Widget** panel.
- **Pages:** the tabs above the grid add, remove and reorder pages. The page marked with a star is the one the printer shows first.
- **Undo and Redo** work for every change, also from the keyboard (Ctrl+Z, Ctrl+Shift+Z; Cmd on a Mac).

A widget turns red when the printer would have to move or shrink it to make it fit.

The **On the Screen Now** picture on the right is the printer's real screen. Click it to see it full size.

---

## Applying

Press **Apply**. The printer rebuilds its home screen with your layout, and the page tells you if it had to move, shrink or leave out any widget.

- **During a print** you can apply freely. Only the home screen is rebuilt; the print is not touched.
- **If someone is using the printer's screen** (a dialog, a menu or a widget's own screen is open on the home screen), the change waits and the page shows **Waiting for the screen**. It goes through as soon as they close it.
- **If the home screen editor is open on the printer**, Apply is refused until it is closed there, so two people never edit the same layout at once.

**Revert** puts back the layout your last Apply replaced.

---

## Sharing layouts

**Export** saves the current layout to a file. **Import** loads one into the editor; press **Apply** to use it. A layout made on a printer with a different screen size is fitted to this one when you apply it, the same way HelixScreen fits a layout copied from another screen.

---

## Troubleshooting

**The page asks for a pairing code and the printer shows none.**
The **Pairing Code** row appears under **Settings > Connection > Screen Sharing** on printers that use one. If your printer doesn't show it, your browser is not on Moonraker's trusted list; see [Screen Sharing § Troubleshooting](screen-sharing.md#troubleshooting).

**"Close the editor on the printer's screen first."**
Someone has the home screen editor open on the printer. Finish or cancel it there, then press **Apply** again.

**Apply says it moved or shrank widgets.**
The layout didn't fit this screen as drawn, usually after importing a layout from a different printer. Adjust the red widgets and apply again.

---

Layout editor design based on DIEHARDave's [helixscreen-layout-editor](https://github.com/DIEHARDave/helixscreen-layout-editor).

[Back to User Guide](../USER_GUIDE.md) | [Screen Sharing](screen-sharing.md) | [Home Edit Mode](home-edit-mode.md)
