# Skew and shrinkage calibration

Status: in design. The arithmetic and the print file are built (`include/skew_ring.h`,
`include/skew_ring_print.h`). Items marked **(open)** wait for Preston.

## Intent

A Klipper owner whose parts come out of square, or the wrong size, prints one ring, measures
it with a caliper, types the readings in, and gets both fixed. Mainsail, Fluidd and
KlipperScreen offer nothing for this: Klipper's own procedure is three measurements, a
console command and a config edit. Prompted by a K2 Plus that seems out of square in XY.

## Goals

1. One print and one session give XY skew, XY shrinkage and the wall offset, each told apart.
2. The user is shown where each measurement goes, one at a time, and can trust the result:
   readings that disagree are asked for again.
3. A saved skew takes effect on every later print and never breaks a filament change.
4. Works on every bed a shipped ring fits; the print is one tap.

## Non-goals

- XZ and YZ skew and Z shrinkage: a second, upright piece. Until it exists the result says
  "Z not measured", never 100%.
- Scaling a print on the printer. Orca may have scaled the file already.
- Correcting X against Y scale. On CoreXY neither motor owns an axis; the result names it as
  mechanical.

## Anti-goals

- A saved skew that nothing loads.
- A correction that moves a cutter, brush or bin stroke, or sends the head out of range.
- A number shown with more confidence than the readings carry.

## What is measured

The ring has flats in four directions, 112 mm outside and 88 mm inside (92 and 68 on small
beds). Outside lengths grow with over-extrusion and inside ones shrink, so their sum is free
of it. The two diagonals differ only by skew; shrinkage is common to all. A shrinkage and an
axis scale common to X and Y cannot be told apart: the belts are trusted.

## Screens

One overlay on the calibration template, a view over an app-lifetime runner, as rotation
distance is (`RotationDistanceRunner`, `rotation_distance_overlay.xml`).

1. **Setup**: what it does, what is needed (caliper, clear bed, time), material, ring size
   picked for the bed. Buttons: Print the ring; I have a ring already.
2. **Printing**: the ordinary print status. The ring's end leads back here.
3. **Cool and remove**: wait for the bed to cool; which side is the front.
4. **Measure**, eight spots, one per page:

   ```
   +------------------------------------------------------+
   | Measure 3 of 8            Two dots, outside           |
   |  +----------------------+                             |
   |  | ring drawing: the    |   112.0 expected            |
   |  | two tabs lit, the    |   [ 111.62 ] [ 111.60 ] [ ] |
   |  | caliper in place     |                             |
   |  +----------------------+   Flat back against both    |
   |                             tabs, beam on the pads.   |
   |  [Back]                                    [Next]     |
   +------------------------------------------------------+
   ```

   Each spot takes two readings; two more than 0.10 mm apart ask for a third, and the
   middle one counts. A reading 3% off is refused with the likely reason (other ring, inside
   jaws). Order: all outsides, then all insides, so the caliper is turned over once. A set
   that contradicts itself asks once for the four spots of one side again (both spots of one direction when its walls are odd); if it still does,
   the print is uneven. Save is offered only for a skew more than twice its uncertainty.
5. **Result**: skew as "0.12 mm per 100 mm" with a drawing that exaggerates it, shrinkage,
   and wall offset only when it matters. Then Save.
6. **Check** (optional): print again with correction on, or turned 90 degrees, and compare.

Readings are stored as they are typed, so a restart does not lose them.

## Saving skew

- A named profile, `helixscreen`, in `[skew_correction helixscreen]`. A bare `SET_SKEW` has no
  name, and AFC restores by name.
- `[skew_correction]` is added when missing; one restart.
- On only while printing **(open)**: the start macro loads the profile, the end and cancel
  macros clear it, each edit shown first. The alternative is HelixScreen sending the load at
  print start, which does nothing when it is not running.
- The ring is printed with correction cleared, so its result is the whole skew and replaces
  the profile. A printer that loads skew once at startup has it cleared until the next
  restart: put it back when the ring ends.
- Klipper reports a profile name after `SET_SKEW CLEAR=1` too, so the name alone does not
  say that correction is on.
- Above a cutoff, square the gantry first **(open: the number, after the K2's result)**.

## Filament systems

A backend that can say how it copes with skew answers through `ISkewSupport`:

| Answer | Who | What saving does |
|---|---|---|
| Corrects its own moves | CFS with an `extended_zone_transform` object and box `api_revision` 6 or higher | nothing more |
| Turns skew off and on | AFC | sets `variable_disable_skew_correction: True` (ships False); the end and cancel lines load an all-zero `helixscreen_off` profile, since AFC restores by name |
| Needs a margin | Happy Hare's Blobifier | sets the margin from the measured skew |
| Unknown | everything else | shows the result, does not offer to turn correction on |

Before saving, the bed's corners are run through the correction and compared with the axis
limits. No filament system: only that check.

## Shrinkage

Stored with the material and shown as Orca's `filament_shrink` value. Sliced files carry the
value they were sliced with; a mismatch with the stored one is a warning before the print.
The user's own profile gives the truest number, so the ring's STL is offered as well.

## Limits of the shipped print

Toolpaths for 0.4 and 0.6 mm nozzles and 1.75 mm filament. Other nozzles get the STL. Not in
the ESP32 image; the firmware build shows the tile and leaves the screen out.

## Still to prove

1. Two sets of readings of one ring agree (Preston, K2 Plus).
2. A ring turned 90 degrees flips the skew.
3. The shipped toolpath prints as well as one sliced for the printer: a direct drive and a
   Bowden, since retraction is the setting most likely to be wrong.
4. One cut and one waste bin trip on the K2 with skew on.
