# Print Tune redesign

Approved by Preston 2026-12-24 from pixel-size mockups. Delete this file in the change that ships it.

## Why

At 480x272 the panel holds 17 buttons, step buttons are 24 px tall, and at 272x480 it scrolls.
Current values are small, the widest control is Reset, and nothing shows what was changed.

**Goals:** see the current values at a glance; change Z, speed and flow with one tap and big
targets on the smallest screen; everything else one tap further; undo in one tap.
**Non-goals:** fans and temperatures (the printer picture opens them), the radial dial (#1842).
**Failure even if it works:** a scrollbar, a hidden live value, a Reset that surprises.

## Signals

| Value | Source | Not available |
|---|---|---|
| Speed % | `gcode_move.speed_factor`; live mm/s from `motion_report` | live rate blank without it |
| Flow % | `gcode_move.extrude_factor`; live mm3/s from extruder velocity and diameter | same |
| Z offset | live `gcode_move.homing_origin[2]`, or the babystep where heads re-apply their own | per-tool offset only on tool changers that report one |
| PA | active extruder `pressure_advance` | `--` until reported; steps disabled for a nonlinear model or a tag reader |

## Top screen: one layout at every size

Landscape: Z tile on the left at full height, Speed over Flow on the right, a slim PA row across
the bottom. Portrait: the same four stacked, Z first. No scrolling at any size.

    [<] TUNE                         [Reset]
    +--------------------+ +---------------+
    | Z offset         > | | Speed 110%    |
    | -0.030 mm          | | [-] [5% v] [+]|
    |  tape      [ up ]  | +---------------+
    |            [.01 v] | | Flow 100%     |
    |            [down]  | | [-] [1% v] [+]|
    +--------------------+ +---------------+
    | PA 0.0400        From the filament > |
    +--------------------------------------+

- Speed, Flow and Z are each minus, step size, plus. Plus and minus act at once; the middle opens
  a menu of steps. Each remembers its step per printer.
- In portrait Z's step sits beside its value, so Raise and Lower keep about 40 px at 272x480.
- Tapping the Z tile outside its buttons, or the PA row, opens its own screen. Speed and Flow have
  no second screen; a tap on their value swaps percent and physical units, as today.
- A changed value is in the warning tone. Reset sits in the header with its word (the full-height
  exception to the footer rule) and is hidden while nothing is changed.
- Z buttons are named for what moves (nozzle or bed), as `z_adjust_buttons` does.
- On a tool changer the Z tile names the target its buttons drive (Global or the head).

### Step sizes

| Pick | Speed % | Speed mm/s | Flow % | Flow mm3/s |
|---|---|---|---|---|
| Small | 1 | 5 | 1 (default) | 0.1 (default) |
| Medium | 5 (default) | 10 (default) | 5 | 0.5 |
| Large | 10 | 25 | 10 | 1 |

One stored pick serves both units (`speed_flow_physical_units`). Klipper takes only a percentage,
so a physical step converts through a reference: the highest live rate of the recent past, divided
by its own factor (the rate at 100%). The reference is taken when the screen opens and held while it
is open, so plus then minus lands where it began. A step is at least 1%. With no reference (idle,
paused before any motion) the picker shows and uses the percent steps. In physical units the
percentage stays visible as the second number, since the live rate moves with every feature.

## Second-tap screens

Each has its own Reset for that value.

- **Z offset**: tape, step chips, Raise / Lower, Global / tool selector, saved-offset line, help.
- **Pressure advance**: value, source with its help, four steps, the Tuner button during a tuner
  run, and why the steps are disabled when they are.

Entry points: the Z home widget and the Controls Z row open **Z offset** directly. The Speed & Flow
widget and Print Status open the top screen.

## Reset

`helix::tune::ChangeLog` (`include/tune_change_log.h`, `src/print/tune_change_log.cpp`): what the
user changed during this print, and what each value was before. No LVGL in the logic.

- Recorded at the user's tap (the overlays, the inline section, the home widgets), never in the
  senders: the lane PA applier and the tuners share those.
- **Speed, flow:** the value before the first change. Changed means it differs from now.
- **PA:** the same, per extruder. A value sent by the lane applier forgets that extruder's record.
- **Z, global:** the sum of the user's steps, undone as one relative step. An absolute value would
  be wrong on heads that re-apply their own offset, and the pending-save delta can carry steps from
  an earlier print.
- **Z, tool:** the same sum, per offset tool.
- A Z save accepts the change: it forgets the Z records.
- Lives until the job no longer holds the machine. Outside a print the first change also records,
  and a print start forgets it.
- Stored in settings per printer with the filename and `total_duration`, so a restart mid-print
  restores it when the same file is running and the duration has not gone backwards.
- Reset undoes only the recorded values. The Speed & Flow widget's long-press reset uses the
  record, and goes to 100% when there is none.

## Inline Tune section (tall portrait, ultrawide)

`print_status_tune` uses the same Z, Speed, Flow and PA pieces without the tape, at the section's
height. `PrintStatusLayoutFitter` keeps measuring its natural height.

## Tests

Extend `test_print_tune_zoffset_adjust.cpp`; one new file for ChangeLog, because Reset sends motion
commands (Z): first-change baseline, reset sends only changed values, Z reset is one relative step
of the opposite sum, applier PA forgets, save accepts Z, print end clears, restore accepts the same
job and refuses another. Physical steps: conversion through the reference, the 1% floor, plus then
minus returns to the start, percent fallback without a reference.

## Left to the builder

Tokens and exact heights within these rules: step targets at least 40 px tall at 480x272, all
locales fit, no page scroll at 480x272, 480x320, 272x480, 320x480, 800x480, 480x800, 1024x600 and
1920x440.
