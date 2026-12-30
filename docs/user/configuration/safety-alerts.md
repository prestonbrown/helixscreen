# Safety, Alerts and Screen Lock

Confirmation dialogs, cancel behaviour, print-failure detection, notifications and the optional PIN lock. All of these are **per screen** unless a row says otherwise. See [Settings: Safety & Alerts](../guide/settings/safety.md) and [Security](../guide/security.md) for the walkthroughs.

[Back to the Configuration Reference](../CONFIGURATION.md)

---

## Confirmations and cancel

These are in the `safety` section.

![The confirmation rows](../../images/user/config-safety-confirmations.png)

1. E-Stop Confirmation.
2. Cancel Escalation.
3. Confirm before running macros.

**Always show E-Stop** sits above E-Stop Confirmation.

![The motor and power confirmation rows](../../images/user/config-safety-power-confirmations.png)

1. Confirm disabling motors.
2. Confirm shutdown and reboot.
3. Shutdown/reboot target, shown only when the printer is a different computer and the screen can power itself (never on Android or the K-Touch).

| Key | Default | Values | What it does |
|-----|---------|--------|--------------|
| `estop_always_visible` | `false` | `true` or `false` | Keeps the E-Stop button up when nothing is printing. With `false` it shows only while a job runs. Added in 1.2. **Settings > Safety & Alerts > Always show E-Stop**. |
| `estop_require_confirmation` | `true` | `true` or `false` | Asks for confirmation before an emergency stop. With `false` the E-Stop acts immediately. The default protects against accidental stops. **Settings > Safety & Alerts > E-Stop Confirmation**. |
| `macro_require_confirmation` | `true` | `true` or `false` | Asks before running a macro from a button that has no confirmation of its own. **Confirm before running macros**. |
| `cancel_escalation_enabled` | `false` | `true` or `false` | When on, a cancel that does not finish within the timeout escalates to an emergency stop (M112). When off, cancel waits as long as the printer needs to finish its cancel routine. Leave it off if your printer has a long cancel macro, for example a tool changer that must park its tools. **Cancel Escalation**. |
| `cancel_escalation_timeout_seconds` | `30` | `15`, `30`, `60`, `120` | How long to wait after sending a cancel before escalating. It applies only while `cancel_escalation_enabled` is `true`. **Escalation Timeout**. Other values round up to the next of these four, and anything above 60 becomes 120. |
| `tool_change_require_confirmation` | `true` | `true` or `false` | Asks before switching to another tool from the Home screen's tool switcher, from a toolhead on the filament system's screen, or from the Filament screen's tool list on printers where that list switches tools. With `false` those taps switch straight away. A tool change during a paused print always asks. **Settings > Printing > Confirm tool changes**, shown only on printers with more than one tool. |
| `test_print_require_confirmation` | `true` | `true` or `false` | Says whose macros a test print (test cube, skew ring, pressure advance tower, first-layer test) follows, and asks before it starts. With `false` it starts straight away, unless the last print may still be on the bed. A printer's own entry can start it off until you change it. Added in 1.2. **Settings > Safety & Alerts > Confirm test prints**. |
| `motors_off_require_confirmation` | `true` | `true` or `false` | Asks before Disable Motors releases the stepper motors. With `false` the motors are released straight away. While a print is running the motors stay on either way. **Settings > Safety & Alerts > Confirm disabling motors**. |
| `power_require_confirmation` | `true` | `true` or `false` | Asks before the **Shutdown** and **Reboot** rows on the Advanced panel act. With `false` they act straight away on a screen that runs on the printer's own computer, or on the `power_target` of a screen on a different computer. The Home screen's power button, `power_target` set to ask, and any request made during a print still open the dialog. **Settings > Safety & Alerts > Confirm shutdown and reboot**. |
| `power_target` | `0` | `0`, `1`, `2` | For a screen on a different computer from the printer: what the Advanced panel's **Shutdown** and **Reboot** rows act on. `0` asks every time, `1` is the printer, `2` is this screen. With `power_require_confirmation` off the rows act on the target straight away; with it on, the dialog opens with the target selected. **Settings > Safety & Alerts > Shutdown/reboot target**, shown only on a screen whose printer is another computer and that can power itself. On Android and the K-Touch `0` and `1` act on the printer straight away; a stored `2` opens the printer-only dialog. |
| `allow_cold_extrude` | `false` | `true` or `false` | Lets filament loading and unloading run with a cold nozzle. **Settings > Printing > Allow cold load/unload**. |

---

## Print-failure detection

These are in the `detection` section.

| Key | Default | Values | What it does |
|-----|---------|--------|--------------|
| `detection.enabled` | `true` | `true` or `false` | Whether failure detection is used where the printer offers it. **Settings > Safety & Alerts > Spaghetti Detection**. The row appears only when a detector is available. |
| `detection.pause_on_detect` | `true` | `true` or `false` | When off, HelixScreen only warns about prints it pauses itself. A print the firmware paused always shows its response dialog. **Pause on Detection**. |
| `printers.<id>.detection.policy_u1` | `2` | `0` Off, `1` Notify only, `2` Defer to source | **Per printer.** What HelixScreen does with the Snapmaker U1's built-in detector: `0` shows nothing, `1` warns without pausing, `2` (the default) leaves the response to the detector together with the two settings above. See [Print monitoring](../guide/print-monitoring.md). |

---

## Notifications and print completion

| Key | Default | Values | What it does |
|-----|---------|--------|--------------|
| `completion_alert` (top level) | `2` | `0` Off, `1` Notification, `2` Alert | How HelixScreen tells you a print has finished or been canceled while you are on a different screen. `0` shows nothing (a sound still plays if sounds are on). `1` shows a brief message at the top of the screen. `2` shows a full-screen dialog with the print's duration, layers and filament used, with confetti for a successful print. Errors always show the full alert. **Settings > Safety & Alerts > Print Completion Alert**. |
| `notifications.min_toast_severity` | `0` | `0` all, `1` warnings and errors, `2` errors only | The lowest level of notification allowed to pop up as a toast. Quieter ones still land in the notification history, and full-screen error dialogs always show. **On-screen Alerts**. |

---

## Screen lock

These are in the `security` section. Manage them at **Settings > System > Security**.

| Key | Default | What it does |
|-----|---------|--------------|
| `security.pin_hash` | `""` | A salted, slow one-way hash of your PIN (PBKDF2-HMAC-SHA512). HelixScreen never stores the PIN itself. Empty means no PIN and no lock screen. **Do not edit it by hand.** Set, change or remove the PIN from **Security**, which writes the value for you. |
| `security.auto_lock` | `false` | Locks the screen every time the display sleeps and wakes, so your PIN is needed to get back in. It does nothing without a PIN. **Auto-lock**. |
| `security.pin_misses` | `0` | Wrong PINs typed on the printer's own screen since the last right one. From the fifth on, each starts a wait (30 seconds, doubling, at most 15 minutes) before another PIN is taken there. HelixScreen keeps it so a restart does not clear the wait. Do not edit it by hand. |
| `security.pin_misses_remote` | `0` | The same count for PINs typed from a browser (Screen Sharing, Web Setup), with its own wait, so guessing from a browser never holds up the owner at the printer. Do not edit it by hand. |
