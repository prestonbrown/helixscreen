# demo-dryer

A simulated filament dryer, and the worked example for `helix.dryer`. It needs no
permissions: it registers one dryer ("Demo Dryer", one zone, 40 to 70 C, 30 to 720
minutes, keep-dry claimed) and drives a simulated chamber from a timer.

The author guide is [docs/devel/PLUGIN_DEVELOPMENT.md](../../../docs/devel/PLUGIN_DEVELOPMENT.md).

## What it demonstrates

- `helix.dryer.register`: the spec (limits, zones, presets, the keep-dry claim) and the
  three callbacks, `start`, `stop` and `set_keep_dry`. Each receives the zone's id; `start`
  also gets whole degrees and whole minutes, already inside the declared limits.
- `d:update`: the plugin reports what the hardware says. The screen shows only the
  readings, never what was asked, so each callback ends by reporting the new state.
- `false` in an update clears a reading to "not reported" (`target`, `remaining` and
  `duration` while the zone is idle).
- `if not helix.dryer`: a build without the API keeps loading the plugin.

Open the dryer from the Dryer home widget, or from the box list under "View all boxes".
