# Web Setup

Web Setup is HelixScreen's own setup page, opened in a browser on your computer. It lets you arrange the home screen with a mouse, change settings with a keyboard, and get logs, debug bundles, plugins and sound themes on and off the printer, without standing at the touchscreen. The printer stays in charge: every change goes through the same steps a tap on its screen would, and the screen shows it a moment later, with no restart.

![Web Setup in a desktop browser](../../images/user/web-setup-editor.png)

Web Setup comes with [Screen Sharing](screen-sharing.md): when **Share Screen** is on, Web Setup is on too. There is nothing else to turn on.

> Web Setup isn't available in the Android app, on the BigTreeTech K-Touch, or where the printer's own firmware already shares the screen (such as the Snapmaker U1 with its stock screen page).

---

## Opening it

Use the Screen Sharing address with `setup/` added to the end:

| Your printer | Address |
|---|---|
| Asks for a code to watch the screen | `http://<printer address>:7130/setup/` |
| Watching needs no code | `http://<printer address>/helixscreen/screen/setup/` |

`<printer address>` is the IP address or name you already use for Mainsail or Fluidd. [Screen Sharing § Two ways it works](screen-sharing.md#two-ways-it-works) explains which kind your printer is.

### Pairing

The first time a browser opens Web Setup, it shows **Pair this browser** and asks for a six-digit code. It asks on every printer, even if **Allow Remote Control** is off.

1. On the printer, open **Settings > Connection > Screen Sharing**.
2. Read the **Pairing Code** shown there.
3. Type it into the browser and press **Pair**, while that page is still on the printer's screen. The printer only accepts the code while it is showing.

A browser you already paired for Screen Sharing is paired for Web Setup too. **Forget Paired Browsers** on the same page signs every browser out.

### The screen lock PIN

If the printer's screen is locked with a PIN (**Settings > System > Security**), Web Setup shows **Enter the screen lock PIN** before anything else. Enter the PIN and press **Unlock**.

- It stays unlocked in that browser while you work. After 15 minutes without using it, or 2 hours in all, it asks again.
- Changing or removing the PIN on the printer, or **Forget Paired Browsers**, asks again at once.
- After five wrong PINs the browser has to wait before trying again, and the wait grows with each wrong PIN after that. After ten wrong PINs in a row the browser is signed out and has to be paired again with the code on the printer's screen.
- None of this affects the lock screen on the printer itself, and wrong PINs in a browser never make you wait at the printer.

---

## The three tabs

| Tab | What it does |
|-----|--------------|
| [**Layout**](web-setup/layout.md) | Arrange the home screen: add, move, resize and remove widgets, add pages, export and import layouts |
| [**Settings**](web-setup/settings-tab.md) | Change HelixScreen's settings, material temperatures, Z offset by material, fan names and sensor roles, [LED settings and the label printer](web-setup/leds-and-labels.md), and themes |
| [**Files**](web-setup/files.md) | Read and download HelixScreen's log, turn plugins on and off, add sound themes and custom icons, see [calibration results and hardware health](web-setup/history.md), and make a debug bundle |

The **Layout** tab also shows **On the screen now**: the printer's real screen, refreshed after every change you apply. Click it to see it full size.

---

## What stays on the printer

Some things are only ever done at the printer, because a mistake in them could lock you out of this page, or because they need someone standing at the machine:

- Touch calibration, Wi-Fi and the network settings, and the Moonraker address
- The screen lock PIN, Screen Sharing itself, and pairing
- **Safety & Alerts**
- The Printer Manager (printer names, addresses and API keys)
- Anything that needs a restart to take effect, such as **Screen Rotation** and **UI Scale**
- Pairing a Bluetooth device, finding a label printer on the network, and **Test Print**

[Settings tab § What isn't offered](web-setup/settings-tab.md#what-isnt-offered) has the full list.

---

## Troubleshooting

**The page asks for a pairing code and the printer shows none.**
The **Pairing Code** row appears under **Settings > Connection > Screen Sharing** while **Share Screen** is on. If it isn't there, check that **Share Screen** is on. If your browser still can't reach the page, see [Screen Sharing § Troubleshooting](screen-sharing.md#troubleshooting).

**"The printer refused this request. Reload the page and pair again."**
This browser is no longer paired: someone pressed **Forget Paired Browsers**, or a run of wrong PINs signed it out. Reload the page and pair it again.

**"The screen did not answer in time, so nothing was changed. Try again."**
The printer's screen was busy, for example drawing a heavy page. Nothing was changed; press the button again.

**"The printer is busy. Try again in a moment."**
Another download or upload is already running. Wait for it to finish.

---

Layout editor design based on DIEHARDave's [helixscreen-layout-editor](https://github.com/DIEHARDave/helixscreen-layout-editor).

[Back to User Guide](../USER_GUIDE.md) | [Screen Sharing](screen-sharing.md) | [Next: Layout](web-setup/layout.md)
