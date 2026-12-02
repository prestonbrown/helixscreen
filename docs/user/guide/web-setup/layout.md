# Web Setup: Layout

The **Layout** tab arranges HelixScreen's home screen from your computer, with a mouse and a big window, instead of on the printer's touchscreen. You drag widgets around, resize them, add and remove pages, and press **Apply**. The printer's screen changes a moment later, with no restart.

![The Layout tab in a desktop browser](../../../images/user/web-setup-editor.png)

---

## Editing the layout

The middle of the page shows the home screen at its real shape, with the navigation bar where your printer has it.

- **Add a widget:** click it in the **Widgets** list on the left. Widgets your printer can't use right now (for example a chamber temperature without a chamber sensor) are greyed out; hover over one to see why.
- **Move a widget:** drag it.
- **Resize a widget:** drag its bottom-right corner. Each widget only grows and shrinks to sizes it can draw.
- **Remove a widget:** select it and press the Delete or Backspace key, or click **Remove** in the panel under **On the screen now**.
- **Pages:** the tabs above the grid add, remove and reorder pages. The page marked with a star is the one the printer shows first.
- **Undo** and **Redo** work for every change, also from the keyboard (Ctrl+Z, Ctrl+Shift+Z; Cmd on a Mac).

A widget turns red when the printer would have to move or shrink it to make it fit.

**On the screen now** on the right is the printer's real screen. Click it to see it full size.

---

## Applying

Press **Apply**. The printer rebuilds its home screen with your layout, and the page tells you if it had to move, shrink or leave out any widget.

- **During a print** you can apply freely. Only the home screen is rebuilt; the print is not touched.
- **If someone is using the printer's screen** (a dialog, a menu or a widget's own screen is open on the home screen), the change waits and the page shows **Waiting for the screen**. It goes through as soon as they close it.
- **If the home screen editor is open on the printer**, the page says **The layout editor is open on the printer's screen. Close it there before applying.** Apply works again once it is closed there, so two people never edit the same layout at once.

**Revert** puts back the layout your last Apply replaced.

---

## Sharing layouts

**Export** saves the current layout to a file. **Import** loads one into the editor; press **Apply** to use it. A layout made on a printer with a different screen size is fitted to this one when you apply it, the same way HelixScreen fits a layout copied from another screen.

---

## Troubleshooting

**"The layout editor is open on the printer's screen."**
Someone has the home screen editor open on the printer. Finish or cancel it there, then press **Apply** again.

**Apply says it moved or shrank widgets.**
The layout didn't fit this screen as drawn, usually after importing a layout from a different printer. Adjust the red widgets and apply again.

---

Layout editor design based on DIEHARDave's [helixscreen-layout-editor](https://github.com/DIEHARDave/helixscreen-layout-editor).

[Back to Web Setup](../web-setup.md) | [Home Edit Mode](../home-edit-mode.md) | [Next: Settings tab](settings-tab.md)
