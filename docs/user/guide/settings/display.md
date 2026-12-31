# Settings: Display

**Settings > Display** controls the screen itself. Use it to turn the picture to match how the screen is mounted, make the interface bigger or smaller, set the brightness, and choose when the screen dims, sleeps or shows a screensaver.

On the Settings screen, the **Display** row shows your brightness and sleep time, for example *80% · sleep 60 min*. It reads *80% · never sleeps* when sleep is off, and just *Sleep 60 min* on a screen that can't change its brightness.

![Display settings, top of the page](../../../images/user/settings-display.png)

![Display settings, scrolled to the screensaver rows](../../../images/user/settings-display-2.png)

---

## Screen Rotation

Turns the picture to match how the screen is mounted: **Normal**, **90° Clockwise**, **180° Upside Down** or **270° Clockwise**. It's the first row on the page, so you can reach it without scrolling while the picture is sideways.

The new rotation applies the next time HelixScreen starts. When you pick one, HelixScreen offers to restart right away. Touch follows the new orientation on its own.

This row is hidden on the Linux desktop build, where you rotate the window from your operating system instead.

> If taps land in the wrong place after rotating, the screen needs touch calibration, not a different rotation. See the [Touch Calibration guide](../touch-calibration.md).

---

## Screen Orientation

In the Android and iPhone apps only, where it takes the place of Screen Rotation.

- **Auto** (the default): the screen turns with the device.
- **Landscape** or **Portrait**: the screen stays that way whichever way you hold the device.

---

## UI Scale

> Added in 1.1.

Sets how big everything is drawn: text, icons and buttons together. This is the setting to use if the text is too small to read. Choose **Automatic**, or a size up to 200%.

A bigger size fits less on each screen, so some screens switch to a more compact layout. The menu offers only the sizes that fit your screen: an 800x480 screen gets 125% and 150%, and the smallest screens, such as 480x272, have no room for a bigger size. A size saved earlier that no longer fits starts at Automatic.

**Automatic** picks a size from how densely your screen packs its pixels, so buttons and text stay the same physical size on any screen. On every supported printer this works out to 100%. It only makes the interface bigger on very sharp screens, such as an Android phone or tablet. The menu shows the size it picked, for example *Automatic (158%)*.

Pick a percentage yourself if you'd like things bigger or smaller, or if Automatic guesses wrong on a screen HelixScreen doesn't know. 100% always draws the interface at its designed size.

**The new size appears after you restart HelixScreen.** Your choice is saved straight away.

Each size keeps its own home screen layout, because a different size fits a different number of widgets. If you rearrange your home screen at one size and then switch, switching back brings your first arrangement back.

---

## Brightness

A slider from 10% to 100% (100% to start with). Only shown on screens whose backlight HelixScreen can control. Android handles brightness itself, so the slider is hidden there.

On a Creality K2 running community firmware, the bottom of the slider stays a little brighter than the number suggests. That panel turns fully off below about 20% of its range, so HelixScreen never dims it that far. A K2 on stock firmware has no such limit.

---

## Screen Dim

How long the screen waits with nobody touching it before it dims: **Never**, **30 seconds**, **1 minute**, **2 minutes**, **5 minutes**, **10 minutes** (the default), **20 minutes**, **30 minutes** or **1 hour**. Touch the screen to bring it back to full brightness; that touch presses nothing (see [Display Sleep](#display-sleep)).

While a screensaver is selected, this timer starts the screensaver, so the row is called **Screensaver after** and offers the same choices. Turning a screensaver on while the timer is **Never** sets it to 10 minutes, so the screensaver has a time to start. On a screen that can't change its brightness, such as a phone or tablet running the Android app, nothing can dim, so with the screensaver **Off** the row is hidden, because the timer would do nothing.

---

## Display Sleep

How long the screen waits before it turns off completely: **Never**, **1 minute**, **5 minutes**, **10 minutes**, **20 minutes**, **30 minutes** or **1 hour** (the default). Touch the screen to wake it.

Opening the HelixScreen screen page in a browser ([Screen Sharing](../screen-sharing.md)) wakes it. While someone has that page open, it dims and runs the screensaver as usual but does not go to sleep; it sleeps once they close the page. Webcam integrations that show the screen (Obico, Home Assistant, timelapse, a view-only webcam tile) never keep it awake.

Sleep never comes before the dim or screensaver stage. If a change would put it first, HelixScreen raises the sleep time to match **Screen Dim** (or **Screensaver after**) and says so. **Never** on either row is always allowed.

The touch that wakes the screen never presses anything, whether the screen was asleep, dimmed or showing a screensaver. The screen comes back as soon as your finger lands, but nothing under it is pressed, held or scrolled, however long you hold or drag. Lift your finger, then tap what you want.

Sleeping turns the backlight off. On the rare screen with no adjustable backlight, HelixScreen powers the panel down instead. If your screen stays faintly lit while asleep, or doesn't come back when you touch it, you can force the behavior in `settings.json`:

```json
"display": { "panel_power_off": 1 }
```

Use `0` if `1` made things worse.

---

## Screensaver

An animation that plays while the screen is idle. It starts when the screen would dim and stops when the screen goes to sleep. On a screen with no brightness control, the screensaver is the only sign that the screen is idle, and **Screensaver after** sets when it starts (see [Screen Dim](#screen-dim)).

The ESP32 firmware (the BigTreeTech K-Touch and other ESP32-S3 panels) has no screensavers, so this row and **Test Screensaver** don't appear there.

| Option | What you see |
|--------|--------------|
| **Off** | No screensaver. The screen just dims and sleeps |
| **Flying Toasters** | The classic flying toasters. During a print the toast browns from light to dark as the print goes; when it finishes, a toaster pops up a slice every few seconds, and a failed or canceled print burns the toast black |
| **Starfield** | Stars streaming past. During a print a planet appears ahead and grows as the print goes; the stars slow while it is paused, you arrive at the planet when it finishes, and it shrinks away if the print fails or is canceled |
| **3D Pipes** | The old Windows pipes: shiny shaded pipes in sixteen materials grow through the screen, turning at elbows and ball joints (and, once in a while, a teapot). When the screen fills it dissolves away in blocks and starts again from a slightly turned view. During a print the pipes fill one screen as the print goes and stop growing while it is paused; a finished print sets a green teapot on the full screen, and a failed or canceled one turns the pipes gray |
| **Bouncing Printer** | Your printer drifts around and bounces off the edges, changing color at every wall. Land a corner and it celebrates. During a print it starts gray and fills with color from the bottom as the print goes; when the print finishes it throws confetti on every bounce, and a failed or canceled print turns it red |
| **Fireworks** | Fireworks over hills at night. During a print the rockets go up faster and burst bigger as the print goes, and none go up while it is paused; a finished print gets a finale that keeps repeating, and a failed or canceled one a single small red burst before the sky goes quiet |
| **Bouncing Logo** | The HelixScreen logo drifts around a black screen and bounces off the edges, in its own colors. A print shows on it as on the Bouncing Printer |
| **3D Maze** | A walk through a brick maze, as in the old Windows screensaver, with its wide view, a few loops and small rooms, and halls that fade into the dark. Pictures of your own prints hang on the walls, taken from thumbnails your printer screen has already shown, along with your printer. Spinning HelixScreen icons, rocks that flip the view upside down, and a smiley at the exit |
| **Hyperspace** | A flight through glowing rainbow space: star flares stream past, a shimmering wormhole sweeps in and out, and now and then a shell of flares bursts ahead. During a print a light at the end of the tunnel grows as the print goes, and the flight slows while it is paused; a finished print drops out of hyperspace into still stars, and a failed or canceled one dims the light and closes the tunnel |
| **Flip Clock** (default) | A split-flap clock in the 12- or 24-hour format you chose under Time Format, one card per digit; only the digits that change flip. While a print runs it counts down the time left as hours, minutes and seconds, with a row of small cards underneath showing when it will finish and how far along it is. Before the printer has worked out a time it shows the percentage instead. A paused print spells PAUSE in amber with the time left underneath; at the end the cards spell DONE in green, or FAIL or STOP in red, until someone touches the screen |
| **Fireflies** | Colored swarms of glowing fireflies chase each other through the dark, trailing long tails that drift in the wind; now and then a swarm stops, circles, splits in two or joins another. During a print the fireflies gather into the percentage for a few seconds every minute; when the print finishes they spell DONE (a check mark in languages other than English) and glow, and a failed or canceled print turns them red and scatters them |
| **Aqua Surface** | Dark, glassy water sloshing in slow motion, seen through the side of a tank, with crisp highlights, bubbles rising below the surface and the odd droplet flung from a crest. A clock of three rings sits in the water: the hour, the minute, and a small ring for the seconds, with the date underneath. While a print runs, the small ring shows its progress and the date line shows when it ends and how long is left. The tank fills as the print goes, up toward the brim when it finishes, with a burst of bubbles; while a print is paused the water calms; a failed or canceled print drains back down |
| **High Fly** | A flight just above sunlit clouds under a deep blue sky, with tall clouds drifting past and, every minute or two, a flight through a cloud. A large, thin clock sits at the cloud line with the seconds and AM/PM beside it and the date on the left. While a print runs, the big numbers count down the time left and the lines on the left show when it will end and the time of day. The sky warms toward golden hour as the print goes, and every cloud warms with it, the tall clouds drifting past included. A paused print circles slowly. When the print finishes you fly through a cloud into a sunset, and DONE appears in big letters where the clock was, with the time and the day of the week on the left. A failed or canceled print turns the sky overcast and says FAIL or STOP in the same big letters, as the Flip Clock does. In a language other than English, a large symbol takes the place of the word: a check mark for done, a cross for failed and a square for canceled |
| **Nixie Clock** | The time on glowing orange nixie tubes, each with its stack of dark wire numerals, mesh and glass. A changing digit fades out as the new one warms up, and every ten minutes the tubes run through all their numerals, as real nixie clocks do to keep them healthy. It shows a print the same way the Flip Clock does: the time left on the tubes, with the finish time and percentage on a row of small tubes beneath, in amber when paused, green when done and red when it failed |
| **Analog Clock** | A watch-style clock with five faces, chosen under **Clock Face**, the row that appears below this one when Analog Clock is selected. **Chronograph** (the first choice) is a dark watch dial with glowing markers: during a print its bezel fills as the print goes and three small dials show the percentage, the time left and when it will finish, and pausing the print stops its seconds hand. **Station Clock** is a white railway-style clock whose seconds hand steps with a little bounce, with a blue arc from now to the finish time. **Neon** is drawn in glowing lines, its seconds hand trailing an afterglow, with a progress ring and the time left. **Bauhaus** is a plain dial beside the date, with a shaded slice from now to the finish time and a progress bar. **Orrery** has planets circling a sun for the hour, minute and second, and a dotted orbit that fills as the print goes. **Shuffle** shows a different face each time. A paused print turns the print display amber, a finished one green, and a failed or canceled one red |
| **Eyes** | A pair of cartoon eyes that dart about, blink and pull faces: a squint, a double-take, a slow side-eye, a look around in a circle, now and then a cross-eyed moment. They wink, roll their eyes, doze off, glare and dart a look straight at you. Every few blinks they change style mid-blink (round, lashed, sleepy, angry, worried, glossy, pill-shaped, almond, heart, dizzy, teary, suspicious and more). When a print finishes they lean happy, and worried while one is paused or has failed. A small clock sits in a corner and moves at each change of style. During a print it shows the finish time and the time left |
| **Random** | A different screensaver each time the screen goes idle, chosen from the ones your printer can run, and never the same one twice in a row while another can play. It is last in the list |

Each screensaver checks how much processor time it takes on your printer. If it would slow the printer down, it lowers its frame rate or detail, and once it has run comfortably for a while it steps back up again. A step down taken while a print runs lasts only for that print. If even its lowest setting is too much, your printer can't run it: it disappears from the list, and the Flip Clock (or the next screensaver your printer can run) plays in its place. If that happens during a print, the Flip Clock takes over for the rest of the print so you can still see its progress. The list then shows the one that plays. Your choice is still saved, so moving your settings to a faster printer brings it back. Only if no screensaver fits does the screen go black instead. The check runs again after an update.

### Print progress on the screensaver

Every screensaver shows how a print is going. The Flip Clock, Nixie Clock, Analog Clock, Aqua Surface, High Fly and Eyes show it in their own way. The others show a small card that drifts slowly around the screen: a ring that fills as the print goes, and the time left in large numbers (**1h05**, **23m**), or the percentage before the printer has worked out a time. All of them except the 3D Maze also show the print in their scene, as the table above describes.

The ring turns amber while a print is paused and shows a pause mark. When a print ends the card shows a check mark in green, or a cross (failed) or a square (canceled) in red, and it stays until someone touches the screen, even if the print finished hours ago. While a screensaver is running, the end of a print doesn't wake the screen: the screensaver shows the result, and the usual print-finished message is waiting when you touch it.

**Show Print Progress** (under the Screensaver row, **On** by default) turns the card off during a running print. A paused or finished print still shows it.

### Test Screensaver

Appears under the Screensaver row when a screensaver is selected. Tap it to see the screensaver right away instead of waiting for the screen to go idle; it plays what the idle screen would. Touch the screen to stop it; like any wake touch, that touch presses nothing.

---

## Prompts That Wake the Screen

A sleeping screen also wakes when a print starts (see [Sleep While Printing](#sleep-while-printing)). Beyond that, it wakes by itself for two things that need you: a prompt from one of your macros (a Klipper action prompt) and the recovery dialog Klipper raises when the printer shuts down or reports an error. The dialog is then on screen when you look, instead of waiting behind a dark display. A lost connection to the printer does not wake the screen, because it usually clears by itself.

---

## Sleep While Printing

Lets the screen dim and sleep during a print, on the same timers as the rest of the time. **On** by default. Turn it off to keep the screen lit for the whole print, so you can check progress at a glance without touching it.

Whichever you choose, a print that starts while the screen is asleep, dimmed or showing a screensaver wakes it, so a print you start from Mainsail, Fluidd or your slicer shows up on the screen. With **Sleep While Printing** on, the screen then dims and sleeps again on its usual timers; with it off, it stays lit until the print ends. Pausing and resuming a print does not wake the screen, and neither does the screen reconnecting to a print it already knew about.

## Light Off With Screen

Turns the chamber light off after the screen dims, shows a screensaver or sleeps, and back on when the screen is used again. **Off** by default.

- The light stays on during a print or other busy operation, and while a heater is on.
- Once the printer is idle again, the full delay starts over.
- A screensaver preview from Settings does not count.
- It only turns off a light that was on.
- **Light Off Delay** sets how long after that the light goes off: immediately, after 1, 5 (the default), 10 or 30 minutes, or after an hour.
- Both rows are hidden when the printer has no chamber light.

---

[Back to Settings](../settings.md) | [Next: Appearance](appearance.md)
