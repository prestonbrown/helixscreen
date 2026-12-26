# UI Cost on Real Boards

What HelixScreen costs the printer it runs on, measured: CPU at idle, while printing and with
the display asleep, plus memory, per board. On most supported printers the UI shares two
slow cores with Klipper, so every point here is a point Klipper does not get. This doc
holds the numbers, how each was taken so the next run is comparable, and the known costs
still open.

GPU and rendering-path measurements (EGL against software, Pi 3B screensaver pacing) live
in [`GPU_ACCELERATION.md`](GPU_ACCELERATION.md); the screensaver CPU gate and stored levels
in [`SCREENSAVERS.md`](SCREENSAVERS.md). They are linked here, not copied.

## Key files

| File | Role |
|------|------|
| `scripts/perf-farm-check.sh` | Pre-release CPU gate across the physical farm: idle, mock print with animations on, mock print with animations off |
| `scripts/lib/perf_measure.sh` | The measuring itself: the phases, CPU sampling and memory reads |
| `scripts/lab-farm-nightly.sh`, `scripts/lab-farm.sh --perf` | The same CPU phases, plus memory, every night on the lab printers, and `--trend [device] [N]` |
| `config/perf_budgets.json` | Per-board CPU and memory budgets, with the calibration each CPU budget came from |
| `scripts/linux_perf_check.py`, `tests/perf/linux_baseline.json` | Nightly main-thread instruction counts of scripted mock scenarios, against a baseline |
| `scripts/runtime_cost.py`, `tests/perf/runtime_cost_limits.tsv`, `tests/perf/cost_probe.c` | The landing gate for memory, instructions and drawing on the mock printer (§ "The landing gate") |
| `scripts/screensaver-perf/` | Screensaver and Pi 3B measurement harness (see `SCREENSAVERS.md`) |
| `scripts/telemetry-pull.sh`, `scripts/telemetry-analyze.py` | Field memory and frame-time data from opted-in installs |
| `include/refresh_timing.h` | Main-loop sleep caps and the timer periods that change while the display sleeps |

## Reading the UI's own counters

`helix-screen ctl perf` and the debug bundle's `ui_perf` section report frames drawn,
their mean render time and slow-frame count, peak RSS, and each overlay's open time
(request to first drawn frame) and build count, all since start. During a print the
`[PrintHealth]` line gives the same frame figures per minute. Render time runs from
`LV_EVENT_RENDER_START` to `LV_EVENT_RENDER_READY`, so it tells more drawing (frames and
flushed screens up) from slower drawing (render ms up). `src/application/ui_perf_report.cpp#ui_perf_to_json`.

Flushed screens per second is the refreshed area: the pixels each flush hands the driver,
summed and divided by the screen size. In partial and direct render modes those are the
invalidated areas after LVGL joins overlapping ones, so two invalidations of the same
region count once. In full render mode (the DRM backend when it rotates in software)
LVGL redraws the whole screen for any change, so the figure equals frames per second.

## Measuring motion

`ctl motion start`, `ctl motion flick ...`, `ctl motion stop` report how evenly the screen moves
and how late touch arrives (`src/remote/motion_probe.cpp`). Read the gaps between frames that
*moved the content* (`drag_step_gap_ms`, `glide_step_gap_ms`), not the frame rate: a frame can be
drawn with the list where it was. Gaps after steps of a pixel or less are left out of the glide
figures, since content slower than that cannot move on every frame.

On DRM boards with four or more cores the display redraws at the panel's rate while someone
touches it, and touch is read as it arrives (`include/frame_pacing.h`). Settings list, 800x480,
idle printer, mock mode, 2026-12-23. "Off" is `HELIX_TOUCH_REFR_PERIOD_MS=0`:

| | Pi 4 off | Pi 4 on (16 ms) | CB1 off | CB1 on (14 ms) |
|---|---:|---:|---:|---:|
| Drag, list moves every, median / p95 ms | 33.3 / 36.5 | 16.7 / 17.0 | 33.3 / 36.8 | 14.6 / 15.1 |
| Slow flick glide, median / p95 ms | 33.4 / 37.7 | 16.7 / 17.6 | 33.4 / 37.9 | 14.6 / 23.4 |
| Fast flick glide, median / p95 ms | 33.5 / 67.5 | 16.7 / 17.9 | 33.4 / 67.2 | 14.6 / 16.7 |
| Touch waits to be read, median ms | 16.6 | 4.7 | 17.0 | 4.0 |
| Touch age when its frame is drawn, median ms | 16.6 | 9.1 | 13.2 | 9.5 |
| CPU while dragging, % of a core | 13.4 | 17.2 | 10.7 | 24.6 |
| Idle CPU, % of a core | 1.8-2.1 | 1.4-1.8 | 2.1-2.7 | 1.9-2.3 |
| Idle main-loop wakes per second | 102-104 | 48 | 90-99 | 48 |

A Centauri Carbon forced on (`HELIX_TOUCH_REFR_PERIOD_MS=16`) draws a scrolled frame in 9.7 ms of
CPU at 480x272 and goes back to 33 ms after 64 scrolled frames (`include/frame_pacing.h#RenderBudget`).

## Nightly measurements on the lab printers

`lab-farm-nightly.sh` walks a build of main on each lab printer and, inside the same stop and
restore, measures it on fresh mock instances (`lab-farm.sh --perf`). It adds about 3 minutes a
device. `perf-farm-check.sh` stays the by-hand CPU check against installed releases.

| Measured | When |
|---|---|
| `cpu_idle` | idle instance, after 30 s |
| `rss_start`, `peak_start` | the same instance, after the CPU samples |
| `rss_tour`, `peak_tour` | the same instance, after visiting the six main screens |
| `cpu_print`, `rss_print`, `peak_print` | mock print, animations on, after its CPU samples |
| `cpu_print_anim_off` | mock print, animations off |

`rss` is `VmRSS` and `peak` is `VmHWM`, in kB. A print phase counts only while the instance
reports `printing`.

Each night appends one record per device (`"kind": "perf"`) to `results.jsonl` in the nightly
state directory, with one of these verdicts:

- `IN-BUDGET`: every metric was measured and is inside its budget
- `OVER-BUDGET`: posted on #1910 with the commits since that metric was last inside
- `NOT-MEASURED`: a metric gave no sample; posted on #1910, and not a pass
- `NO-BUDGET`: measured, but the row has no budget for something; not posted

`lab-farm-nightly.sh --trend [device] [N]` prints the last N nights, memory in MB as
resident/peak.

**Setting a memory budget.** After at least five nights with numbers for a device, read them with
`--trend`, take the highest of each metric, add 10 percent, and write it in kB into the row:

```json
"mem_budget_kb": {"rss_start": 0, "peak_start": 0, "rss_tour": 0, "peak_tour": 0,
                  "rss_print": 0, "peak_print": 0}
```

A metric that swings more than 10 percent between nights of the same code needs its cause found
before it gets a budget. When a number drops and stays down, lower the budget with it.

## Units and method

**Every CPU figure is percent of ONE core**, from `/proc/<pid>/stat` utime+stime over a
window: `(delta_jiffies / HZ) / window_seconds * 100`. On a 2-core board, 4% of one core
is 2% of the machine. Quote which one you mean when comparing with another screen's claim.

- **perf-farm phases** run a fresh `--test` instance on the device with the service
  stopped: `idle` (screen awake, no print), `print` (mock print, long overflowing filename,
  animations on), `print-off` (same, animations off). Mock prints carry no real status
  stream or Klipper load, so they are a floor.
- **Asleep** is not a perf-farm phase. Measure it by running the binary from a config copy
  with `"sleep_sec": 60` (only 0/60/300/600/1200/1800/3600 are accepted; anything else
  falls back to 1200) and `"dim_sec": 0`, waiting about 110 s, confirming the log says
  `Display sleeping`, then sampling 60 s. Run it without `--test` against the board's own
  Moonraker for the real number: the mock adds its own simulation work.
- **Wakes per second**: `voluntary_ctxt_switches` from `/proc/<pid>/status` over the same
  window. That file is the main thread, which is where LVGL runs. Per-thread CPU comes from
  `/proc/<pid>/task/*/stat`.
- **Is the screen really off?** On boards with a sysfs backlight read
  `/sys/class/backlight/*/brightness`. Otherwise dump `/dev/fb0` (check
  `/sys/class/graphics/fb0/pan` for the visible buffer) and count non-zero RGB bytes.
- **Password-only boards** (dropbear that refuses our keys): perf-farm-check uses
  `BatchMode=yes` ssh, so run it with a `PATH` shim named `ssh` that wraps `sshpass` and
  rewrites `BatchMode=yes` to `no`.

### Finding what wakes the main loop

When a board burns CPU with nothing on screen changing, count which LVGL timers and
animations actually run. A temporary, env-gated block right after `lv_timer_handler()` in
`Application::main_loop()` does it: per pass, walk `lv_timer_get_next()` and count each
timer whose `last_run` changed; every 10 s log the counts with `period`, `paused` and the
`timer_cb` address, then walk `LV_GLOBAL_DEFAULT()->anim_state.anim_ll` and log each
animation's `exec_cb` and its `var`'s name chain (`lv_obj_get_name` up the parents, with
hidden flags). Symbolize the addresses with `nm -C build/mips/bin/helix-screen.debug`.
Never commit the block. On x86, gdb against the full debug binary takes many minutes to
load; `gdb --readnever` and raw struct reads are the fast path.

## The landing gate: memory, work and drawing

`make land-gate`'s `runtime-cost` step (`scripts/runtime_cost.py`, #2464) keeps the app's cost
from growing without anyone deciding to accept it. It runs the real app headless on the mock
printer at 800x480, animations on, through one fixed script, and counts. Nothing in it is a
wall-clock time.

| Phase | What runs |
|---|---|
| `start` | launch to a settled home screen, 10 s |
| `tour` | six panels and nine overlays opened from them, each opened and closed |
| `tour_again` | the same again. The first tour fills caches, so what this one keeps is a leak |
| `idle` | the home screen, 10 s |
| `print_start` | a second app launched into a mock print at `--sim-speed 6`, 25 s: loading the file and its preview, heating, the first layers |
| `print` | 20 s more on Print Status. The file name is longer than its label, so it scrolls: that and the print animations are most of what a print costs |

Per phase: memory in use at the end and at its peak, allocations, instructions on the main thread
and on all others (LVGL draws on a thread of its own, so drawing is in the second), tenths of a
screen flushed, frames drawn. Memory is counted by `tests/perf/cost_probe.c`, preloaded into the
app, so no measuring code is in any build. LVGL allocates through malloc and is in the same number.
Five copies of each app run side by side and the median counts.

**The limits** are `tests/perf/runtime_cost_limits.tsv`:

- **Growth**, since the nearest commit of main measured on the same kind of machine with the same
  compiler. Over the limit it fails, unless a commit since then says why: `Memory: <reason>` for
  memory and allocations, `Speed: <reason>` for instructions, drawing and frames.
- **Ceilings**, one per number, 10% above what it was when set. No reason passes one, so growth
  under the limit adds up to a stop. Only Preston raises a row, in a commit with
  `Memory-ceiling:` or `Speed-ceiling: approved by Preston, <reason>`. A loose row is reported
  with the number to lower it to.
- **`tour_again/kept_kb`**, the leak check, has only its ceiling: 64 KB, against 2 KB measured.

```bash
scripts/runtime_cost.py why tour                          # which functions the phase's CPU time and
                                                          # memory go to
scripts/runtime_cost.py why tour --against ../x/build/bin/helix-screen   # only what it costs more
scripts/runtime_cost.py measure                           # this tree's numbers, on this machine
scripts/runtime_cost.py trend                             # what each gated commit cost
```

**How well the numbers repeat.** The same program measured six times (2026-12-25), each number a
median of five; the spread is largest minus smallest over the six. The test host is a 72-thread
Xeon; the desktop had a load of 40 to 80 from other builds.

| Number | Test host | Loaded desktop | Growth limit |
|---|---:|---:|---:|
| Memory in use | 0.0-0.2%, a print 1.5% | 0.0% | 2%, 400 KB |
| Peak memory | 0.0-0.8%, `print` 1.5% | 0.0-0.2% | 3%, 400 KB |
| Allocations | 0.0-2.2% | 0.1-3.2% | 6%, 2,000 |
| Main-thread instructions | 0.2-4.4% | 0.4-3.6% | 8%, 25 M |
| Other threads' instructions | 0.3-3.3% | 0.2-5.3% | 12%, 25 M |
| the same, `idle` | 25%, 14 M | 24%, 14 M | |
| the same, `print_start` | 12% | 0.2% | 20%, 25 M |
| Flushed area | 1.0-3.7% | 0.9-5.3%, `start` 14% | 15%, 1 screen |
| the same, `print_start` | 16% | 2.6% | 25%, 1 screen |
| Frames drawn | 0.7-2.4%, `start` and `idle` 2-3 frames | 0.9-3.7%, `start` and `idle` 2 frames | 10%, 10 frames |
| Resident memory | 0.6-6.6% | 0.4-2.0% | not judged |

Both parts of a limit have to be passed. The second covers the small numbers, where one timer
falling inside the window or outside it is a large share: `idle` lands 14 M instructions of
periodic work in some windows and not in others. Single runs spread far wider than the medians
(up to 40% on a small number), which is why there are five.

What the script keeps out, because it is not the app's own cost:

- **An empty cache of scaled printer pictures.** One print start nobody measures fills it first.
  Without it the first draws race the job that fills it, and a print start's drawing lands 12% apart
  on every host.
- **Settings > Connection.** It reads the machine's socket list, a megabyte on a busy desktop.

`print_start` stays the loosest phase: in two of the six test host measurements a launch into a print
drew the printer's picture once more than in the others. `print`, the phase after it, holds.

Hardware counters need `CAP_PERFMON` in a container, so `test-host-run.sh runtime-cost` starts one
of its own from the test image. GitHub's runners expose no counter; the nightly `perf` job
measures the other rows there three times and judges nothing, until those runs show how well a
hosted runner repeats.

What it misses: x86-64 is not a printer's processor, the mock is not a printer's traffic, and a
screen the tour does not open is not measured. `perf-farm-check.sh` covers the first two.

## The nightly instruction trend

`scripts/linux_perf_check.py` (#2217) watches the desktop build between farm runs. CPU percent
needs a printer and moves by a point between identical runs; instructions retired by the
main thread over a fixed window of a fixed scenario move by a few percent, so a nightly can
read them. Each scenario is a fresh headless `--test` instance with its own config dir and
socket, the AD5M preset at 800x480 and `--sim-speed 3`, checked to be on its screen before a
30 s window is counted:

| Scenario | What runs |
|---|---|
| `print-status` | `HELIX_MOCK_AUTO_PRINT=1` with 3DBenchy under a long overflowing name, on Print Status, animations off |
| `print-status-anim` | the same, animations on, so the filename scroll and the print animations are in the count |
| `home-idle` | no print, on Home, animations on |

Two counters. `perf` reads the hardware `instructions:u` counter of every thread through
`perf_event_open`, at full speed; it needs a PMU the kernel exposes and
`perf_event_paranoid` of 2 or less, which GitHub's hosted runners are not known to give.
`callgrind` runs the app under valgrind with instrumentation off until the window, then
counts it. A callgrind count is only comparable to a native one while the slowed process
keeps up with the wall-clock work (the mock's 2 Hz simulation tick, LVGL's 33 ms refresh
timer, animations), so every result records frames drawn and process CPU percent: frames
well below the native count, or CPU near 100, mean the run fell behind and counted less work.
Baselines are kept per counter, and a count is only judged against its own counter's.

Run to run, on a 32-thread desktop (2026-11-29, main-thread instructions per 30 s, three to
five runs): `perf` print-status 277-283M, print-status-anim 997-1001M, home-idle 156-157M;
`callgrind` print-status 268-271M, print-status-anim 1058-1088M, home-idle 130-144M. The
callgrind runs drew the same frames as the native ones within about 5% at 8-22% of a core,
so they kept up. Home under callgrind is bimodal: runs that drew 32 frames read 130M, runs
that drew 37-39 read 141-144M, so its tolerance is wider. What still varies is anything paced
by the wall clock rather than by work: the mock's simulation tick, LVGL's refresh timer, and
where a periodic update falls relative to the window.

Program and package sizes are `scripts/package_size.py`'s (`BUILD_SYSTEM.md` § "Package size").

```bash
scripts/linux_perf_check.py --binary build/bin/helix-screen --scenario print-status
scripts/linux_perf_check.py --binary build/bin/helix-screen --scenario all --runs 3 \
    --counter callgrind --out /tmp/perf.json
```

A debug build loads slowly under valgrind; `objcopy --strip-debug` a copy and pass
`--root <tree>` so it still finds `ui_xml/` and `assets/`.

**Updating a baseline.** `tests/perf/linux_baseline.json` holds one median per scenario and
counter, with its `tolerance_pct`. A change that costs more on purpose raises the number in the same
commit and says why in the body. `"mode": "warn"` reports an overrun as a warning and exits
0; `"enforce"` fails the nightly `perf` job naming the scenario. It is never part of a
landing gate.

## CPU, measured

### Creator 5 Pro (Z-Mod, Ingenic X2600, 2 cores), 2026-11-06

| Phase | 1.1.0-beta.16 | with the display-sleep and spinner fixes (1.1.0-beta.17) |
|---|---:|---:|
| Real app, display asleep | 3.5 (91 wakes/s) | 3.0 (41 wakes/s) |
| Real install, awake idle | 5.0 (115 wakes/s) | not measured |
| perf-farm idle (mock) | 4.5 | 3.6 |
| perf-farm print, animations on | 22.5 | 20.4 |
| perf-farm print, animations off | 11.8 | 10.3 |
| Mock, display asleep | 3.1 (119 wakes/s) | 2.1 (39 wakes/s) |

The Creator 5 presets ship animations off, and 43 of the 56 Creator 5 installs reporting
settings keep them off, so the animations-off rows are what most owners see. On this board
Klipper runs at nice -20 and the UI at +10 (the launcher's co-host rule).

### K1C and AD5X, 2026-11-04 and 2026-11-05

Mock print at `--sim-speed 3` on the print status panel, a 1.2-dev build.

| Phase | K1C | AD5X |
|---|---:|---:|
| Print, animations on, long filename, `-Os` | 16.4 | 15.8 |
| Same, LVGL draw + stdlib at `-O2` | 13.8 | 13.1 |
| Print, animations off, `-Os` | 7.2 | 6.4 |
| Print, animations off, `-O2` | 7.1 | 6.2 |
| Idle, installed release | 5.1 | 3.5 |

`-O2` on the draw code adds 116 KB and only helps with animations on. A 1.40x
AD5X-against-K1C render factor measured earlier did not show up here.

### Whole-build `-O2` against `-Os`, Aqua screensaver, AD5M and AD5X, 2026-11-22

The same main source (591285c7c3, with prestonbrown/helixscreen#2156's per-pixel paths) built
both ways for each board, the whole build including LVGL and the other submodules. Each binary
ran as the board's app with `HELIX_SCREENSAVER_LEVEL` pinned (the CPU gate off), Aqua started
through `ctl screensaver aqua`, 15 s of settling, then 30 s sampled. Resident memory is
`VmRSS`/`VmHWM` after a level 3 run and a wake. The AD5M builds came from the
`helixscreen/toolchain-ad5m` image and both MIPS builds from zeus's `helixscreen/toolchain-mips`.

| | AD5M `-Os` | AD5M `-O2` | AD5X `-Os` | AD5X `-O2` |
|---|---:|---:|---:|---:|
| Level 3 (100 ms frames), runs | 63.0, 62.6 | 45.8, 45.4, 45.8 | 84.3, 83.3, 83.0 | 45.3, 45.1 |
| Level 2 (50 ms frames) | 97.6 | 90.6 | 97.1 | 88.5 |
| Stripped binary | 16.5 MB | 21.5 MB (+30.6%) | 30.9 MB | 37.1 MB (+20.3%) |
| `VmRSS` (`VmHWM`) | 23.3 (26.3) MB | 27.7 (30.9) MB | 36.9 (40.7) MB | 41.2 (45.0) MB |

At level 3 `-O2` cuts Aqua's CPU by 27% on the AD5M (Cortex-A7) and by 46% on the AD5X
(XBurst2); why the MIPS core gains so much more is not measured. Level 2 saturates the main thread on
both boards at `-Os` and nearly so at `-O2`. The cost is about 4.4 MB of resident memory on
both, mostly the larger text.

The MIPS target (K1, AD5X, Creator 5) builds at `-O2`: the AD5X has 474 MB, about 320 MB of it
available. The AD5M (108 MB, about 46 MB available) stays at `-Os`, since 4.4 MB more resident
is too much there.

`-O2` on `src/ui/screensaver/*.cpp` alone, over an `-Os` build of the same commit, gets the AD5M
nearly all of the speed for none of the memory, so every `-Os` build compiles the screensavers at
`-O2` (`mk/rules.mk`, keyed on `-Os` in `CXXFLAGS`):

| AD5M, Aqua level 3 | `-Os` | Screensavers `-O2` | Whole build `-O2` |
|---|---:|---:|---:|
| CPU, runs | 63.0, 62.6, 63.7 | 47.9, 48.0 | 45.8, 45.4, 45.8 |
| Stripped binary | 16.47 MB | 16.57 MB (+102 KB) | 21.5 MB |
| `VmRSS` (`VmHWM`) | 23.3-23.5 (26.3-26.7) MB | 23.4 (26.4) MB | 27.7 (30.9) MB |

### LVGL style cache, K1C and AD5M, 2026-11-16

`LV_OBJ_STYLE_CACHE` 1 against 0 on the same source, mock print at `--sim-speed 3`, three
interleaved rounds of three samples each (prestonbrown/helixscreen#2109). Medians:

| Phase | K1C off | K1C on | AD5M off | AD5M on |
|---|---:|---:|---:|---:|
| Idle | 3.1 | 3.0 | 2.5 | 2.5 |
| Print, animations on | 24.6 | 24.0 | 21.2 | 20.8 |
| Print, animations off | 9.4 | 9.2 | 8.2 | 8.1 |

A small, consistent win on both boards. On the AD5M two cache-on launches read far lower
than the rest (16.9 with animations on, 4.0 with them off); they look like the mock print
in a different state and are left out of the medians. The AD5M runs in Forge-X's chroot,
which `perf-farm-check.sh` reaches through the row's `chroot` field.

### Display asleep, K1C and AD5M, 2026-11-17

Idle printer, the board's own Moonraker, a config copy with `"sleep_sec": 60` and
`"dim_sec": 0`, three 60 s windows after a 110 s settle, the original service stopped. A
temporary probe could switch each change off by environment and counted which timers ran
(prestonbrown/helixscreen#2037). Medians, percent of one core (main-loop wakes a second).
The K1C sleeps with the software overlay, the AD5M with hardware blank.

| Build | K1C | AD5M |
|---|---:|---:|
| Status applied at full rate (no telemetry hold) | 2.46 (44) | 2.20 (43) |
| Telemetry held, as on main before this work | 1.65 (40) | 1.46 (40) |
| Plus `mcu.last_stats` on the telemetry list | 1.55 (40) | 1.38 (40) |
| Plus input read on arrival instead of every 33 ms | 1.26 (14) | 1.11 (13) |
| Plus the update queue, debug-touch and memory-stats timers idle | 1.18 (11) | 1.00 (10) |
| Plus the plugin-install prompt's wait for the screen stopped while asleep | 1.15 (11) | 0.96 (9) |
| Every status frame dropped while asleep (the ceiling, on the 1.65 build) | 1.18 (39) | 1.06 (39) |
| Awake idle | 3.65 (65) | 3.45 (65) |

The widget-binding hold (`lv_subject_hold_obj_observers()`) was measured on the earlier
build with the input read still polled: it took the K1C from 1.51 to 1.35 and the AD5M from
1.35 to 1.21, with no widget written and no refresh pass asleep, and the first frame after a
wake settling in 0.3-2.5 ms.

**With the hold, 2026-11-26** (main b7a2483fbd, same procedure: a side tree of the build
beside the installed one, its own config copy, three 60 s windows after a 110 s settle,
each window within 0.02 of the others):

| Build | K1C | AD5M |
|---|---:|---:|
| Main with every change above plus the binding hold | 0.87 (6.6) | 0.84 (5.7) |

Status arrives at about 4 frames a second on both boards (`toolhead.estimated_print_time`
changes in every one), and each MCU reports `last_stats` once a second, which released the
telemetry hold every second until it joined the list. What still wakes the loop asleep is
in "Open costs".

### For comparison

GrumpyScreen, as its users quote it: about 5% at idle and 0.7% with the screen off, 5 MB
of RAM. Whether that is one core or the whole machine is not stated. Measured on a CC1,
its RAM is 7-8 MB (see "Memory, measured on the CC1").

## Does the UI cause "Timer too close"? (Creator 5 Pro, 2026-11-06)

Klipper on the Creator 5 is FlashForge's fork, which adds short-move limiters to its
`klippy/extras/gcode_move` module on the printer (moves of 0.75 mm or less take at least 2.5 ms; short extruding moves at
most 80 mm/s, from firmware 1.9.9) and a dynamic one to its `klippy/toolhead` module (scales in from 80 to
200 moves per second). Its own comment says they exist to avoid "Timer too close". Owners
who disable them for speed set `short_move_limit: False` and `short_extrude_move_limit:
False` under `[printer]`, which turns off both.

### XY-only moves

No heat, heads docked, moves sent through Moonraker's `gcode/script` at 30k accel, the UI
awake on the home screen. "Connected" means HelixScreen held a live Moonraker connection;
from the 240 mm/s row down, HelixScreen was on screen but disconnected (an oversized
console-history reply had dropped its websocket), so those rows compare the screen's own
CPU, not its load on Klipper.

| Load | No screen process | HelixScreen |
|---|---|---|
| Limiters on, 0.5-3 mm segments, 400-600 mm/s, 5 min | not run | connected: no TTC; klippy 20-39% of a core, HelixScreen 4.5-5.0% |
| Limiters off, 0.1-0.3 mm at 600 mm/s | TTC at 45, 35, 14 s | connected: TTC at 36, 11, 36 s |
| Limiters off, 0.2 mm at 240 mm/s | TTC at 54 s | not connected: TTC at 57 s |
| Limiters off, 0.2 mm at 200 mm/s, 3 min | 1 survived, 1 TTC at the same move block | not connected: 2 TTC at the same move block |
| That move block replayed alone | 4 of 4 survived | not connected: 4 of 4 survived |
| Limiters off, 0.2 mm at 170 mm/s, 3 min | survived | not connected: survived |

With the limiters off, klippy's single Python thread reaches 100% of one core near 750-900
moves per second, while the box still has a free core, and the MCU then shuts down with
"Timer too close" with or without a screen. Where both modes were connected-or-absent (the
600 mm/s row), the times to failure overlap. The seeded runs died on the same move block
in every mode, so the failure point follows the gcode.

### A 4-colour print with a tool change per quadrant

The reports that started this were 4-colour prints with tool changes and no prime tower, at
maximum speed. Test print: a 60 mm disc, 6 layers, each layer split into four quadrants
printed by the four heads (24 tool changes), perimeters as 0.4 mm arc segments, no prime
tower, Z-Mod's own `START_PRINT`/`END_PRINT`, FlashForge's PLA settings (0.42 mm lines,
0.25 mm first layer at 50 mm/s), speed set by the flow cap. HelixScreen connected and on the
print status panel unless stated. Percent of one core, 10 s windows while printing.

| Run | Limiters | Flow, speed | HelixScreen | TTC | klippy median / max | HelixScreen median / max | Box (2 cores) median / max |
|---|---|---|---|---|---:|---:|---:|
| 1 | on | 18 mm³/s, 214 mm/s | stopped | none | 20.5 / 28.1 | 0 | 14 / 22 |
| 2 | on | 18 mm³/s, 214 mm/s | connected | none | 22.4 / 32.0 | 10.3 / 51.2 | 27.5 / 51.0 |
| 3 | **off** | 24 mm³/s, 286 mm/s | connected | **none** | 24.0 / 36.3 | 9.8 / 40.5 | 29.9 / 51.9 |

Run 3 is the reported scenario with the limiters off, and it printed cleanly. HelixScreen
costs about 10% of one core while printing, about twice its idle cost, and peaks at 40-51%
for the first 10-30 s of printing while the print status panel loads the toolpath
preview. HelixScreen runs at nice +10 against klippy's -20 here. Untested: OpenCreator,
whose Klipper build and process priorities may differ.

### Repeating these tests

- The limiter override goes in `mod_data/user.cfg` (Z-Mod's empty last include) as a
  two-line `[printer]` section; restore the empty file afterwards.
- A Klipper restart on this firmware runs `/usr/prog/bin/wakeup_level` synchronously, and
  it can block on the level board for minutes; killing it lets klippy finish the restart.
- Long `gcode/script` bodies land verbatim in Moonraker's console history. Restart
  Moonraker between XY runs, or the history outgrows the client's 5 MB message cap.
- A print started through Moonraker waits at Z-Mod's "Select print materials" prompt; send
  the prompt's own `PRINT_ZCOLOR` line to start it. `LEVELING=1` there also persists Z-Mod's
  "mesh on every print" setting.
- A generated test file must re-send the layer Z after every `T<n>`: Z-Mod's tool change
  leaves the head wherever it docked.

## Memory, measured on the CC1 (2026-12-17)

These are the numbers behind the RAM figures in the README, the user FAQ and the website.
In plain terms: HelixScreen holds about 15 MB of RAM once it has been running a while on a
32-bit printer, and up to about 21 MB in its first minutes. About 5 MB of that is its own
data (heap and stacks); more of its data may sit in swap, outside these figures. The rest is
its program code, which the kernel can drop and read back from flash, so most of the difference between those figures is code the
kernel has not reclaimed yet.

**Method.** Same board, same day, one UI at a time, idle on Home with Klipper and Moonraker
up and no print running.

- Start each UI from the board's own init (`gui-switcher start`, or `start-stop-daemon` for
  GrumpyScreen) and leave it idle 5 minutes.
- **Fresh:** read `/proc/<pid>/status` (`VmRSS`, `RssAnon`, `RssFile`, `VmSwap`, `VmHWM`),
  `/proc/<pid>/smaps_rollup` (`Pss`) and `MemAvailable`.
- **Steady:** what stays resident once the kernel reclaims startup code. `MADV_PAGEOUT` the
  binary's r-x segment with `process_madvise`, idle 120 s, and read the same fields. The
  idle loop faults back the code it uses, with 64 kB fault-around.
- **Own working memory** is `RssAnon + VmSwap`: memory nothing but this process can free.

Board: Elegoo Centauri Carbon, armv7 (2 cores), 112 MB RAM with 230 MB zram swap, COSMOS
26.10.1, 480x272 at 32 bpp. Taken right after a 92-minute print finished. HelixScreen main
`3e88cf1bd1` was built release-style (`ENABLE_REMOTE_CONTROL=no`, no mocks) and run with
the installed 1.2.0-alpha.8 launcher, so its `MALLOC_ARENA_MAX` was still 2.

| kB | main, run 1 | main, run 2 | 1.2.0-alpha.8 dev build | GrumpyScreen 2.0.0 |
|---|---:|---:|---:|---:|
| `VmRSS`, fresh | 17,240 | 16,872 | 17,056 | 8,056 |
| `RssAnon` | 4,640 | 4,876 | 4,416 | 3,124 |
| `RssFile` | 12,088 | 11,484 | 12,128 | 4,420 |
| `VmSwap` | 1,644 | 1,404 | 1,880 | 0 |
| Own working memory (`RssAnon + VmSwap`) | 6,284 | 6,280 | 6,296 | 3,124 |
| `Pss` | 17,232 | 16,864 | 17,044 | 7,040 |
| `VmHWM` | 21,892 | 20,760 | 20,932 | 8,056 |
| Threads | 12 | 12 | 13 | 2 |
| System `MemAvailable` | 35,968 | 34,948 | 36,552 | 37,312 |
| `VmRSS`, steady | 15,732 | 15,720 | 15,700 | 5,252 |
| Binary text resident, steady | 11,332 | 11,284 | 10,832 | 1,656 |

- **Main and alpha.8 are the same at idle**, within 0.1 MB of own working memory.
- **GrumpyScreen uses about half:** 8 against 17 MB fresh, 3 against 6 MB of its own.
  - It links libc and libstdc++ dynamically; those pages are shared, which is why its `Pss`
    is 1 MB under its `VmRSS`. The pageout touched only its own 1.9 MB binary.
  - Ours is one static binary of 17.7 MB of text.
- **The board's state moves the fresh figure by 4 MB.** On 2026-12-16, with no print before
  it, the 1.2.0-alpha.12 release read 20.9 MB fresh and GrumpyScreen 6.9 MB. After this
  print, the page cache was already under pressure, so less startup code stayed mapped.
  Compare UIs only within one session.
- **After hours of uptime and a print** the alpha.8 build sat at 12.2 MB resident:
  4.4 MB anonymous, 7.4 MB code, 4.6 MB in swap. The telemetry medians below (CC1 13 MB,
  AD5M 15 MB) are this settled state.
- **Steady code is about 11 MB** because the idle loop touches about 3.4 MB of code spread
  across the binary, and fault-around maps each touched 64 kB window whole.

### With hot-code ordering (trial, not in main)

`feature/hot-code-grouping` links the code the idle screen uses next to each other, so the
64 kB windows around each touched page hold mostly code that is needed. No release has it:
quote the figures above for a shipped build.

Same CC1, same commit linked both ways, steady state as defined above:

| | Normal link | Hot-code link |
|---|---:|---:|
| `VmRSS` | 14.8 MB | 10.5 MB |
| Binary text resident | 10.6 MB | 6.0 MB |

- **As found after 10.7 hours up** (2026-12-18, hot-code build): `VmRSS` 10,320 kB, with
  4,836 kB anonymous, 4,972 kB code and files, 4,600 kB in swap, and `VmHWM` 19,328 kB.
  System `MemAvailable` was 29,248 kB.
- **The first minutes after a start do not improve:** startup maps nearly all of the code
  either way.
- **Not measured:** whether Klipper and Moonraker fault less, and the AD5M.

**Other boards, read-only, as found:**

| Board | Build | Uptime | `VmRSS` | Anonymous | Code and files | Notes |
|---|---|---:|---:|---:|---:|---|
| Creality K1C (MIPS, 214 MB, 800x480) | 1.1.4 release | 10 h | 31.8 MB | 7.3 MB | 24.5 MB | 137 MB available, no swap used: nothing reclaims the code. Kernel 4.4 has no `smaps_rollup`, so this sums `/proc/<pid>/smaps` |
| Raspberry Pi 4 (aarch64, 3.6 GB, 800x480) | 1.2.0-alpha.8 dev | 21 h | 94.5 MB | 29.6 MB | 64.9 MB | 64-bit, GPU driver libraries mapped |
| BTT CB1 (aarch64, 1 GB, 800x480) | 1.2.0-alpha.8 dev | 20 h | 124.1 MB | 35.3 MB | 88.9 MB | 64-bit, GPU driver libraries mapped |

On a board with free memory the kernel never reclaims the binary, so `VmRSS` there reads
close to the full text size. That is why the K1C's 31.8 MB is far over the K1 fleet median
of 17 MB below.

**KlipperScreen:** about 50 MB `VmRSS`, Python and X server together, on a FlashForge
Adventurer 5M Pro with Klipper Mod (2026-02-06, `af71b3e335`). It has not been measured on
the CC1, so compare it with the AD5M's 15 MB telemetry median below. **GuppyScreen:** use the
GrumpyScreen column, an actively developed fork of the same code.

## Memory, measured on the Creator 5 Pro (2026-12-20)

In plain terms: on a 256 MB Creator 5 Pro, starting HelixScreen lowers available memory by
8 MB, and starting GrumpyScreen lowers it by 3 MB. HelixScreen needs about 5 MB more by that
measure, or about 36 MB more if every resident page of its program code is counted.

Board: Creator 5 Pro test unit, MIPS, 228 MB `MemTotal`, no swap, stock kernel 5.10.186,
Z-Mod, 800x480. Idle on Home, no print. For each row: stop the UI, drop the page cache, wait
25 s, read the no-screen baseline, start the UI, read at 75 s (the 30 s readings agree within
0.3 MB).

| MB (kB / 1000) | GrumpyScreen 0.0.9 | 1.1.0-rc.3 | 1.2.0-beta.1, run 1 | run 2 |
|---|---:|---:|---:|---:|
| **`MemAvailable` lost to the UI** | **2.8** | **12.5** | **8.3** | **8.0** |
| `MemFree` lost to the UI | 7.8 | 55.8 | 59.4 | 58.5 |
| `VmRSS`, UI process | 7.1 | 32.3 | 38.8 | 39.0 |
| `RssAnon`, UI process | 2.9 | 9.9 | 7.0 | 7.1 |
| `RssFile`, UI process | 4.2 | 22.4 | 31.8 | 31.8 |
| `VmRSS`, watchdog and launcher | none | 4.7 | 4.0 | 4.0 |
| `VmSize`, UI process | 10.7 | 52.5 | 64.4 | 64.5 |
| `MemAvailable` with the UI up | 144.9 | 136.2 | 139.6 | 139.8 |

- **`MemFree` is the wrong figure to quote.** It counts the page cache the start filled, about
  46 MB for beta.1, as used. The kernel gives that back on demand.
- **`MemAvailable` is the optimistic figure.** It treats clean program code as free, but the
  idle loop needs some of it resident (about 11 MB on the CC1, above).
- **rc.3 after 3.7 days up** read 32.4 MB `VmRSS`, 10.0 MB anonymous: no growth over a fresh
  start.
- **Hot-code ordering is not in either build.** Its list covers armv7 only, and this kernel
  has no `/proc/<pid>/smaps` or `pagemap` to trace a MIPS one with.
- The beta.1 runs had the HelixPrint plugin prompt open over Home, so they read slightly high.
- **During a print** (a 1.2 development build, a four-color tool-changer print, sampled every
  20 s for 4.4 min of printing): `VmRSS` 45.5-45.7 MB, `MemAvailable` 133.6-133.9 MB, CPU 9.6%
  of one core (`utime` + `stime` over the window). Idle on Home just before it read 43.7 MB
  `VmRSS` and 135.6 MB `MemAvailable`.
- **Not measured here:** a long print, and OpenCreator's own kernel and services.
- The GrumpyScreen release is a legacy-NaN binary that the stock kernel refuses. The run used
  a copy with the NaN2008 bit set in its ELF header, code unchanged.

## Memory, from telemetry

`memory_snapshot` events with more than 10 minutes of uptime, 2026-10-01 to 2026-11-06.

| Board | Total RAM | helix-screen RSS, median / p90 | Available, median / worst 10% |
|---|---:|---:|---:|
| ad5x | 473 MB | 31 / 46 MB | 366 / 301 MB |
| creator5-pro | 472 MB | 32 / 58 MB | 303 / 262 MB |
| creator5 | 472 MB | 32 / 39 MB | 398 / 383 MB |
| k2 | 491 MB | 28 / 44 MB | 337 / 282 MB |
| k1 | 209 MB | 17 / 30 MB | 114 / 96 MB |
| cc1 | 114 MB | 13 / 15 MB | 36 / 30 MB |
| ad5m | 107 MB | 15 / 18 MB | 37 / 34 MB |

The AD5M and CC1 are the boards under memory pressure. The
Creator 5 ships with 512 MB or 256 MB. The fleet's Creator 5 Pro is a 256 MB unit: its U-Boot
picks the kernel's `mem=` from the DRAM it detects and boots it with `mem=236M@0x0` only, where
a 512 MB board also gets `mem=256M@0x30000000`.

**Device ids are not printers on the Creator 5.** An id lost on an update or reinstall is made
again, and 96 app runs reported under two ids. From 2026-10-01 to 2026-12-11, 86 ids carry
OpenCreator's `C5_*` macros. Shared runs link them into at most 28 printers; model, RAM,
language and the near-absence of overlapping runs suggest two to four. Do not count the 256 MB
share from ids, and leave out the fleet's own unit and mock runs (macros such as `LED_PARTY`).

Snapshots past 10 minutes of uptime in that period, releases of ours only, fleet unit left out:

| Creator 5 firmware and RAM | Device ids | RSS, median / highest | Highest `VmHWM` | Lowest available |
|---|---:|---:|---:|---:|
| OpenCreator, 256 MB | 14 | 30 / 42 MB | 45 MB | 74 MB |
| OpenCreator, 512 MB | 72 | 34 / 44 MB | 52 MB | 166 MB |
| Z-Mod, 256 MB | 1 | 37 / 44 MB | 48 MB | 109 MB |

The `creator5` platform (0.99.115, 0.99.118) is the Klipper4FlashForge fork, not ours: 34 ids,
median-device RSS 41 MB, highest `VmHWM` 118 MB.

### What the AMS views keep after closing, 2026-11-22

Desktop mock at 800x480, live heap from glibc `mallinfo2().uordblks` read on the main
thread 40 s after start (once the update check's TLS setup is done, which otherwise lands
about 0.6 MB in the window), then after the first open and close. Owners come from a
scratch `LD_PRELOAD` allocator shim that records a backtrace for every allocation made
after the first sample and dumps the ones still live, symbolized with `addr2line` against
the app binary. A second and third open and close move the heap by under 5 kB.

| Kept after the Happy Hare unit view closes | Bytes | Owner |
|---|---:|---|
| Spool render cache | 572 K | process-wide LRU in `src/ui/filament/ui_spool_canvas.cpp`: 24 new renders, 10 at 96 px and 12 at 64 px, the size a slot's spool has before layout sizes it |
| Widget tree, XML component registration, subjects, observers | about 410 K | the tree is kept between opens (below) |
| Spool canvas buffers | 175 K | each canvas's own ARGB pixels, in the kept tree |
| Current-spool glow | 99 K | the glow image, shared by its layer and the glow cache |
| Baked unit art | 70 K | `src/rendering/baked_art.cpp` |
| Total | 1.37 MB | |

The multi-unit overview (`HELIX_MOCK_AMS=multi`, AFC's Box Turtle and Night Owl) keeps 0.85 MB the same way: two flattened
unit drawings of 122 K each, four lane fill masks of 30 K, about 56 K of spool canvases, 48
K of spool renders, and its tree. The unit view frees its largest buffer, the 480 K path
canvas, on close already, and the overlay backdrop behind both views holds no frame.

The tree stays built on purpose where memory allows: building it is about 690 of 1250 ms
of a reopen on the K-Touch, and critical memory pressure drops it
(`src/ui/filament/ui_panel_ams.cpp#get_global_ams_panel`). Its buffers go with it. Below
the good RAM tier (`MemoryInfo::keeps_closed_ui_trees()`, under 448 MB usable: the AD5M,
CC1 and K1) every close drops both AMS trees and empties the spool render cache
(`src/ui/filament/ui_panel_ams_overview.cpp#release_closed_ams_trees`), and the next open
builds under the loading pill. The print status tree follows the same rule while no job
holds the machine (`print_status_destroy_on_close`). The spool render cache was bounded at 128 entries, which at 96 px
is 4.7 MB. It is now bounded by bytes (`spool_render_cache_budget`): 2 MiB where spools
turn, which holds the 24 vent phases of a turning 96 px spool (885 K) beside a screen of
still ones, and 256 KiB where `reduced_effects()` holds (the AD5M, CC1 and K1 by memory,
the K2 by board), since spools never turn there and every canvas keeps its own pixels, so
an unchanged spool needs no cache entry on reopen. With reduced effects the unit view now
keeps 0.84 MB instead of 1.33 MB. An evicted state costs one render when a spool returns
to it: 216 us at 96 px and 61 us at 64 px on the desktop, not yet measured on a board.

## Where idle CPU goes

The main loop sleeps until the next LVGL timer is due (`main_loop_sleep_ms`), so idle cost
is set by how many timers come due and how often. On the Creator 5 Pro before the fixes,
four timers near 30 ms, out of phase with each other, woke it about 115 times a second
whether the screen was on or asleep, at about 0.25-0.4 ms per wake:

| Timer | Period | Now |
|---|---|---|
| Input read (`lv_indev_read_timer_cb`) | 33 ms | paused while the display sleeps for each device whose fd the backend knows (fbdev evdev): the main loop `poll()`s those fds and reads a device the moment it turns readable (`SleepInputWait`) |
| UI update queue drain | 33 ms | paused while the display sleeps: an enqueue from another thread wakes the loop through the main-loop wake pipe, and the loop drains the queue in every pass |
| Debug-touch ripple | 30 ms, always | 500 ms while the setting is off (`debug_touch_period_ms`), paused while the display sleeps |
| LVGL animation timer | 33 ms | stops when no spinner is visible: a hidden `<spinner>` parks its animations and restarts on its next draw |

### What sleep holds back

Status keeps arriving at full rate while the display sleeps, so a frame that has to wake
the screen (a print ending, an error, a prompt) is applied as soon as it arrives. Two holds
cut the work done for values nobody can see:

- **Telemetry status.** A status frame whose every attribute is on the telemetry list in
  `src/printer/status_coalescer.cpp` is merged into a held delta, latest value per
  attribute, and applied once a second (`kAsleepStatusIntervalMs`, which keeps the
  temperature graph's 1 Hz samples). Any other attribute applies the held delta first and
  then itself, so an attribute missing from the list is applied rather than held.
- **Widget bindings.** `lv_subject_hold_obj_observers()` (`patches/lvgl_observer_obj_hold.patch`)
  skips every observer bound to a widget, which every `lv_*_bind_*` and XML `bind_*` is,
  while observers that record data still see each value. With no label changing, no layout
  pass runs on the hidden screen.

Sleep turns both on (`src/application/asleep_status_wiring.cpp#wire_asleep_status`). Before
the first frame after a wake, the held status is applied, then the held widgets are brought
to the current values, then the update queue is drained, so that frame shows current state.

## Open costs

- **About 0.87% of a core asleep on the K1C, 0.84% on the AD5M** (the table above, measured
  2026-11-26 on main, with the 1 s cap): 6.6 and 5.7 wakes a second. On the 200 ms cap build
  the loop woke about 10 times a second: about 5 for status frames and the work other threads
  queue, about 4 for the cap on its wait (`main_loop_sleep_ms`) and about 1 for the display
  refresh when a label changes on the hidden screen. Awake, the
  plugin-install prompt still looks once a second while it waits for a free screen. Status processing and the widget
  updates behind it are most of the remaining CPU: dropping every frame read 1.18 and 1.06
  on the build before the input wait. What the 1 s cap delays is what the loop still polls
  for itself, a remote screen viewer's arrival; Moonraker request timeouts are checked every
  2 s by `Application::check_timeouts` whatever the cap. Boards that read
  input through libinput or SDL, not evdev, still poll it every 33 ms asleep: the fbdev and
  DRM backends' evdev devices are wake sources. The
  Creator 5 Pro read 3.0% before this work and has not been measured since.
- **About 10% of one core while printing on the C5, 40-51% for the first 10-30 s** as the
  print status panel loads the toolpath preview. Twice the idle cost.
- **fbdev self-heal repaints the whole screen every 10 s** (`kFbSelfhealIntervalMs`): about
  29% of the pixels flushed on an idle AD5X status panel.
- **A K1C spent about 90% of a core for one 10 s window** as a mock print of a 24 MB file
  ended, attributed to `print_complete_overlay`. Cause open. Averages hide bursts like this
  on a 2-core board, so read per-window samples too.
- **The Creator 5 Pro's print phases run hotter than the K1C and AD5X** (20.4 against about
  16 with animations on). Its 90-degree software rotation is the suspect, unproven.
- **Spinners on `lv_layer_top`, and every spinner under hardware-blank or host sleep**, keep
  animating while the display is dark: only sleep paths that hide the active screen park
  them.
