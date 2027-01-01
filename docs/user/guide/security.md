# Security & Screen Lock

HelixScreen can lock the screen behind a numeric PIN to prevent unauthorized access to your printer controls. Set a 4–6 digit PIN, optionally lock automatically when the display goes to sleep, and unlock with an on-screen keypad.

Open the Security overlay from **Settings > System > Security**.

---

## Setting a PIN

![Security Settings](../../images/user/settings-security.png)

When no PIN is configured, the only option shown is **Set PIN**:

1. Tap **Set PIN**.
2. Enter a 4–6 digit numeric PIN.
3. Enter the same PIN again to confirm.

PINs must be numeric and between 4 and 6 digits — other entries are rejected. Once a PIN is set, the Change PIN, Remove PIN, and Auto-lock options appear.

---

## Changing or Removing a PIN

When a PIN is already set:

- **Change PIN** — enter your current PIN first, then enter and confirm a new one.
- **Remove PIN** — enter your current PIN to confirm, then the PIN is cleared and the lock is disabled.

Both actions require the current PIN, so someone who doesn't know it can't change or remove it.

---

## Auto-lock

The **Auto-lock** toggle (shown only when a PIN is set) ties the screen lock to the display sleep timeout. When auto-lock is on, the screen locks automatically as the display wakes from sleep or screensaver/dim — so the printer is protected whenever it's been idle. You'll need to enter your PIN to use the screen again.

> The display sleep timeout itself is configured under display settings. Auto-lock simply hooks into that same idle behavior rather than having its own separate timer — there's no separate "lock after X minutes" setting to configure.

Auto-lock only engages after the display has actually gone idle (dimmed or slept on its own). Previewing a screensaver from settings does **not** lock the screen, since you're clearly right there using it.

### Locking manually

You can also lock the screen instantly at any time using the **Lock Screen** widget on the Home dashboard. Add it from the Widget Catalog: long-press the widget grid to enter [Edit Mode](home-edit-mode.md), tap the **+** button, and pick **Lock Screen** from the **System** category. One tap locks the screen and shows the keypad.

The widget is grayed out while no PIN is set. Tapping it then opens the Security settings so you can create one.

---

## While the Screen Is Locked

![Locked Screen](../../images/user/screen-lock.png)

When locked, a full-screen overlay covers the UI with a numeric keypad:

- Tap the digits to enter your PIN; dots fill in as you type.
- Tap the **checkmark** to confirm and unlock.
- Use the **backspace** key to correct a mistake.
- If the PIN is wrong, a brief error message appears and you can try again.

**Too many wrong PINs.**

- The first four wrong PINs cost nothing.
- The fifth makes the screen wait 30 seconds before it takes another PIN. Each wrong PIN after that doubles the wait, up to 15 minutes.
- While it waits, the lock screen counts down and ignores the keypad, even for the right PIN.
- The next right PIN clears the count. Restarting HelixScreen does not: the wait starts over from the beginning.
- The count covers every place a PIN is asked for: the lock screen, **Change PIN**, **Remove PIN** and Web Setup.
- PINs typed on the printer's screen and PINs typed from a browser (Screen Sharing or Web Setup) are counted apart, so someone guessing from a browser never makes you wait at the printer. A right PIN from either place clears both counts.

Because the wait never goes past 15 minutes, you can always get back in with the right PIN.

Entering fewer than 4 digits and tapping the checkmark shows a "PIN must be at least 4 digits" reminder rather than counting it as a wrong attempt.

**Emergency Stop stays available.** While a print is preparing, running or paused, a red Emergency Stop button sits in the top-right corner of the lock screen. You can halt the printer without unlocking it.

- **Hold it for 2 seconds.** A ring fills while you hold, so a stray tap stops nothing.
- Letting go early cancels. If the print ends while you hold, nothing is stopped.
- When the printer is idle the button is hidden, unless **Settings > Safety & Alerts > Always show E-Stop** is on.

---

## Forgot Your PIN?

Both **Change PIN** and **Remove PIN** require you to enter your current PIN first, so there's no way to clear the lock from the Security screen if you don't remember it. If you're locked out, the way back in is a **Factory Reset** (see below), which wipes the PIN along with everything else.

Because of this, pick a PIN you'll remember. There's no recovery code and no "reset by email" — this is a local lock on a printer touchscreen, not an online account.

**Right PIN refused after moving back to an older HelixScreen, or after the settings file was damaged?** HelixScreen stores the PIN salted, and builds from before that change can't read a PIN stored that way; a damaged stored PIN can't be read by any build (the log then says the stored PIN is corrupt). Either way, clear the PIN by hand, then set it again:

1. Connect to the printer over SSH.
2. Open `settings.json` in HelixScreen's config folder (usually `~/helixscreen/config/`) in an editor.
3. In the `"security"` section, delete the `"pin_hash"`, `"pin_misses"` and `"pin_misses_remote"` lines (keep the JSON valid: no comma left before the closing brace).
4. Restart HelixScreen. The screen is no longer locked, and you can set a PIN again in **Security**.

---

## Storage & Factory Reset

Your PIN is never stored in plain text. HelixScreen saves a salted, deliberately slow one-way hash of it (PBKDF2-HMAC-SHA512 with a random salt), so the digits can't be read back out of your settings and working them out from the saved value takes far longer than with a plain hash. A PIN saved by an older version is moved to this form the next time you enter it correctly. **Don't try to edit this value by hand** in the settings file; set, change, or clear the PIN through the Security screen, which handles the hashing for you.

A **Factory Reset** (**Settings > System > Factory Reset**) clears all HelixScreen settings, which includes your security PIN and the auto-lock preference. After a reset, the screen lock is disabled until you set a new PIN. A factory reset only touches HelixScreen's own settings — it doesn't change anything in Klipper, Moonraker, or the files on your printer.

---

## What the Lock Does and Doesn't Do

The screen lock is a convenience feature that keeps someone from tapping through your printer controls at the machine — handy in a shared shop, classroom, or makerspace. It is **not** full device security.

While the screen is locked, the printer keeps doing whatever it was already doing. The lock only covers the touchscreen: it does not affect Moonraker, the web interface, SSH, or anything else reaching the printer over the network. Anyone with network or physical access to the underlying hardware can still get in. Treat it as a "keep hands off the screen" lock, not a way to secure the machine itself.

---

**Next:** [Camera](camera.md) | **Prev:** [Sensors](sensors.md) | [Back to User Guide](../USER_GUIDE.md)
