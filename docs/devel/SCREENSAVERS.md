# Screensavers

A screensaver runs when the display dims (`DisplayManager::check_display_sleep`), covers the
panel with a full-screen overlay, and measures its own CPU cost so it never slows the printer.
This doc is the map: which file owns what, how the gate decides, and how to add a saver.

## Key files

| File | Owns |
|---|---|
| `include/screensaver_registry.h` | `ScreensaverType`, the `kScreensavers` rows (type, stable name, label key, color depths), clamp, the stable names and the frozen legacy type numbers, the fresh-install default, the too-heavy fallback order and the settings dropdown's choices. Always compiled |
| `include/screensaver_setting.h` | Reading the persisted choice: a name in any case, or a legacy number |
| `include/screensaver_base.h` | `SaverBase`: start, frame and stop sequence, levels, level requests; `ladder_period()` for a ladder table |
| `include/screensaver_sim_contract.h`, `include/screensaver_sim_saver.h` | The calling shape of a sim (`init_sim`, `step_sim`, with or without an rng) and `SimSaver<Sim>`, which implements every `SaverBase` hook from it |
| `include/screensaver_clock_saver.h` | `ClockSaver<Sim, State>`: a SimSaver whose sim draws a clock, with the clock state, the text cache and the redraw-over-what-changed step. The input source (`ClockInputSink`) is on `SaverBase`, so every saver reads the print |
| `include/screensaver_print_latch.h` | `PrintEndLatch`: how long an ended print stays on the savers |
| `include/screensaver_print_card.h`, `include/screensaver_print_colors.h` | The progress card savers without their own print display show, and the shared print state colors |
| `include/print_completion_alert.h` | `plan_completion_alert`: wake, modal and toast at a print's end, none of the wake while a saver runs |
| `include/screensaver_image.h` | Decoding a sprite or picture once into an owned draw buffer, reading an image header, and the printer picture a saver shows |
| `include/screensaver_overlay.h` | `SaverOverlay`: the black, clickable overlay on `lv_layer_top()`, so nothing beneath it is ever the press target |
| `include/screensaver_canvas.h` | `SaverCanvas`: stride-sized buffer, the two canvas formats (`kSaverBuildCanvasFormat`, `kLvDrawCanvasFormat`), hide-before-free, dirty areas reduced to `kSaverMaxDirtyAreas` or the whole canvas (`reduce_dirty`), the dirty-box layer session |
| `include/screensaver_frame_timer.h` | `SaverFrameTimer`: frame timer with a `MotionClock`, period changes without a motion jump |
| `include/refresh_period_hold.h` | The display refresh while a saver runs, at the saver's current period; `period()` holds `HELIX_SCREENSAVER_REFR_PERIOD_MS` |
| `include/screensaver_frame.h`, `include/screensaver_pixel_writer.h` | `DirtyRect` (`whole`, `clipped`), `reduce_dirty`, `FrameTarget`, `frame_row`, `with_pixel_type`, `scaled_extent`, `round_px`; `PixelWriter` (RGB565 and XRGB8888, ordered dither, max blend, `blend_over`, `fill_rect`, lines) and the color rules every saver shares (`mix_rgb`, `blend_cov`, `scale_rgb`, `to_u8`, `unit_to_u8`, `edge_coverage`). No LVGL |
| `include/screensaver_motion.h`, `include/screensaver_vec.h`, `include/screensaver_buffer.h` | Frame-time motion and the portable rng draws (`random_int`, `random_between`, `random_normal`, `shuffle_in_place`), `wrap_index`/`wrap_period`; `SaverVec3`; `buffer_bytes`/`release_buffers` for the buffers a saver holds only while it runs |
| `include/screensaver_gate.h`, `include/screensaver_cpu_clock.h` | Budget, decision, idle baseline, windows, environment switches, the CPU clock seam |
| `include/screensaver_level_store.h` | The stored level per saver |
| `include/board_fingerprint.h` | `BoardFacts`, `board_fingerprint()` and `current_board_facts()`: the board identity the level store keys on, shared with the glass gate (`include/glass_gate.h`) so both measure again on the same boards |
| `include/screensaver.h`, `src/ui/screensaver/screensaver_manager.cpp` | `ScreensaverManager`: factories, holds, the gate, the too-heavy fallback and the last-resort black screen |
| `include/screensaver_usage.h` | `SaverUsage`: seconds shown, starts, run endings and settled levels per saver, which the manager writes and telemetry reads (`screensaver_usage` in `docs/devel/TELEMETRY_ADMIN.md`). Always compiled |
| `include/ui_screensaver.h`, `include/screensaver_starfield.h`, `include/screensaver_pipes.h`, `include/screensaver_bounce.h`, `include/screensaver_fireworks.h`, `include/screensaver_hyperspace.h`, `include/screensaver_flip_clock.h`, `include/screensaver_fireflies.h`, `include/screensaver_aqua.h`, `include/screensaver_highfly.h`, `include/screensaver_nixie_clock.h`, `include/screensaver_analog_clock.h`, `include/screensaver_eyes.h` | The savers |
| `include/screensaver_pipes_sim.h` | 3D Pipes: the node grid and growth rules, one screen of pipes, the meshes, the z-buffered rasterizer and the dissolve. No LVGL |
| `include/screensaver_maze_sim.h`, `include/screensaver_maze.h` | The 3D maze: maze generation and opening up, the wall-following walk, the raycaster and its fog (the sim, no LVGL), and picking wall art from the thumbnail cache (the saver) |
| `include/screensaver_fireflies_sim.h` | Fireflies: the swarms, their modes and wind, and the additive drawing (`FirefliesSim`). No LVGL |
| `include/screensaver_flip_clock_sim.h` | Flip clock: the cards a reading shows (`flip_face`, `FlipClockState`), the card layout and its proportions (`CardGeometry`), and the drawing (`FlipClockSim`). No LVGL |
| `include/screensaver_nixie_clock_sim.h` | Nixie clock: the tube proportions (`kNixieTubeGeometry`), the cached tube art (`NixieTubeArt`) and the drawing (`NixieClockSim`); `NixieClockState` is the flip clock's state. No LVGL |
| `include/screensaver_analog_clock_sim.h`, `include/screensaver_analog_faces.h` | Analog clock: the faces (`AnalogStyle`), the hands' motion (`analog_hands`, `analog_spring`), the layout, the cached dial and the hands' boxes (`AnalogClockSim`), and what each face draws. No LVGL |
| `include/screensaver_analog_paint.h` | Antialiased shapes from distance fields (`APainter`): discs, ellipses, rings, arcs, wedges, tapered bars, trails, glows and soft shadows over a FrameTarget, and `field()` for any shape given by its signed distance. No LVGL |
| `include/screensaver_eyes_sim.h` (+ `src/ui/screensaver/screensaver_eyes_{sim,behavior,paint,geom}.cpp`, private `screensaver_eyes_internal.h`) | Eyes: the style table (`kEyesStyles`), the shapes (`eye_shape_distance`), where a pupil may sit (`eyes_pupil_offset`), and the gaze, blinks, expressions, swaps and drawing (`EyesSim`). No LVGL |
| `include/screensaver_clock_reading.h` | What every clock saver reads: `ClockState` (the countdown, pause and done-hold machine), `ClockReading`, `clock_time`, `clock_drift_at`. No LVGL |
| `include/screensaver_clock.h` | The app side of the clock savers: `saver_clock_now`, `clock_print_phase`, the print, date and AM/PM text, `clock_font_fitting`, and `SaverLabel`, a text line kept over a scene that repaints beneath it |
| `include/screensaver_stroke_digits.h` | Digits as strokes along lines and arcs, rasterised at any size and stroke weight: the flip clock's bold cards, Aqua's ring digits and High Fly's numerals |
| `include/screensaver_heightfield.h` | The voxel-space column renderer for a surface seen at a grazing angle (`HeightfieldRenderer`), and `upscale_frame`. No LVGL |
| `include/screensaver_workers.h` | `SaverWorkers`: a saver's own worker threads, parked between frames, that run one job across column lanes and join before the frame reaches LVGL. No LVGL |
| `include/screensaver_fast_math.h` | Table sine and e^-s, built at compile time into .rodata |
| `include/screensaver_aqua_sim.h`, `include/screensaver_aqua.h` | Aqua Surface: the water (`AquaWater`), droplets (`AquaSplashes`), the ring clock and the scene (`AquaSim`) |
| `include/screensaver_highfly_sim.h`, `include/screensaver_highfly.h` | High Fly: the cloud field, textures, the clock and the scene (`HighFlySim`) |
| `include/screensaver_card_markers.h` | `CardClockMarkers`: the AM/PM text the flip and nixie clocks keep over their cards, shared by the savers and the home clock's faces |
| `src/ui/panel_widgets/clock_face.h`, `src/ui/panel_widgets/clock_face_view.h`, `src/ui/panel_widgets/clock_face_picker.h` | The home clock's faces: which face fits a tile and how often it moves (`clock_face_shown`, `clock_face_tempo`), the canvas that hosts a clock sim in a tile (`ClockFaceView`), and the Face picker |
| `scripts/screensaver-perf/` | Measuring a saver on a real board |

## The foundation

Every saver derives from `SaverBase` and implements `canvas_format()`, `on_start()`,
`on_frame()`, `on_stop()` and its ladder (`ladder_size()`, `ladder_period_ms()`). The base
creates the overlay, the canvas when the saver has one, seeds the saver's own random sequence,
starts the frame timer at the level's period, and invalidates the dirty areas each frame
returns. A saver that writes pixels itself returns boxes; a saver drawing with `lv_draw_*`
opens `SaverCanvas::begin_layer()`, marks what it draws with `mark_dirty()` and finishes with
`finish_layer()`. Toasters use no canvas: their sprites are LVGL images.

A saver whose scene is a simulation derives from `SimSaver<Sim>` instead, and writes only what is
its own: the type and the canvas format. The sim follows the contract in
`screensaver_sim_contract.h` (`init`, `step`, `request_level`, `clear`, `kLevels`), and SimSaver
clears it before every start, so a sim never depends on how the last run ended. A clock saver
derives from `ClockSaver<Sim, State>`, which adds the time-and-print input and the text drawn over
the scene (`draw_clock_text()`, `reset_clock_text()`).

Every ladder starts at 16 ms (`kSaverFastPeriod`, one refresh of a 60 Hz panel), or at
`HELIX_SCREENSAVER_REFR_PERIOD_MS` when that is set for manual testing
(`SaverBase::level_period_ms`); levels 1 and up keep their declared periods either way. Starfield
then runs at 33 ms; pipes per `kPipesLevels`: 16 ms, 33 ms, then 100 ms at half resolution (the
scale changes at the next screen); toasters at 33 ms with every sprite, then 33 ms with ten; the
bouncing printer and bouncing logo (one class; `BouncingLogoScreensaver` swaps the sprite and drops the tint and corner celebration) at 33 ms, then 33 ms with the corner flash but no confetti; fireworks per
`kFireworksLevels`; the 3D maze per `kMazeLevels`: full resolution at 16 ms, then half resolution at
33 ms, the same with flat floor and ceiling, and quarter resolution at 50 ms and at 66 ms; hyperspace per `kHyperspaceLevels`, which keeps 33 ms past level 0
and then draws its tunnel and goo in 2x2 blocks, drops the goo, draws the tunnel in 4x4 blocks, and
last drops the tunnel and flies 96 of its 160 stars; the flip clock per `kFlipClockLevels`: the folding
flip at 33 ms, then an instant digit swap checked every 250 ms; the nixie clock per `kNixieClockLevels`:
the cross-fade and cathode cycling at 33 ms, then an instant swap checked every 250 ms; the analog clock per
`kAnalogClockLevels`: each face's own motion with trails and glows at 16 and 33 ms, then every face ticking
once a second with neither, checked every 250 ms; fireflies per `kFirefliesLevels`:
33 ms past level 0, then tails one pixel wide with no glow halo, then 120 flies with 1.5 s tails
at 50 ms, and last 48 flies with 0.75 s tails at 100 ms; Aqua Surface per `kAquaLevels`: the
water at half resolution at 33 ms, then quarter resolution with fewer slices at 50 ms and
100 ms (no new splashes at 100 ms), and last a still frame that redraws only the clock every
250 ms; High Fly per `kHighflyLevels`: half resolution at 33 ms, the same without the
translucent layers, quarter resolution with fewer slices and no towers at 50 ms and at 125 ms,
and last a still frame that redraws only the clock; Eyes per `kEyesLevels`: 16, 33 and 66 ms, and last a still rung at 100 ms whose pupils rest and whose pair holds still between swaps, so only the clock, blinks, expressions and swaps repaint. While a saver runs, `helix::RefreshPeriodHold` refreshes the display at
the saver's current period (`follow`), so the display and the saver stay equal at every level. The refresh gate (`SaverBase::set_waits_for_refresh`) is on for every saver on every board: a frame due before the display showed the last one waits, so on a slow board frames merge and the measured CPU drops with them. Device measurements assume the pacing that keeps 16 ms even: EGL vsync and a 1 ms
main-loop floor, which every device run sets explicitly (`scripts/screensaver-perf/arm_measure.sh`).

## Waking

The touch that wakes the display never presses anything, whether the display is asleep,
dimmed or under a screensaver. On every embedded backend the sleep-aware read wrapper
(`src/application/display_manager_sleep.cpp#sleep_aware_read_cb`) asks
`DisplaySleepController::note_press()` whether a press is waking the display; when it is,
`helix::WakeTouchLatch` (`include/wake_touch_latch.h`) reports every read of that touch as
released, at the pointer's resting point, until the finger lifts. A lift within
`WakeTouchLatch::kRearmMs` (200 ms) of the waking press keeps the latch armed, so contact
chatter as the finger lands, or a stray contact from a panel just powered on, is swallowed
too; a tap after the window is an ordinary one. LVGL sees no press, drag or
long press, so neither the overlay nor anything under it can act. The wake itself runs on the
press: the next idle tick calls `DisplaySleepController::wake()`, which stops the saver and
restores brightness while the finger is still down.

`wake()` also runs `DisplayManager::cancel_pointer_presses()` on every pointer. A pointer the
wrapper does not cover has already handed the press to LVGL: SDL's (which carries Android's
touch), an evdev USB mouse beside the touchscreen on the DRM and fbdev backends, and the
`ctl` pointer; the cancel resets it and makes it wait for release, so it cannot click, long-press or
scroll, though the widget under it still sees PRESSED and PRESSING. Every wake counts as
activity, so the swallowed touch does not leave the display to dim again on the next tick.

## Fading into sleep and out on wake

Sleep fades the screen to dark over 350 ms and wake fades it back over 450 ms (ease-out).
`helix::select_sleep_fade` (`include/display_fade.h`) is the one place that picks the style:

| Style | When | How |
|---|---|---|
| Backlight levels | `BacklightBackend::supports_smooth_fade()` and sleep turns the backlight off (sysfs with levels, the K-Touch PWM, the mock) | Steps the backlight every 20 ms; the panel blanks or the overlay appears only once it reaches 0 |
| Overlay | No levels (or the backlight stays lit in sleep) and `DisplayBackend::full_redraw_is_cheap()` | Fades the opacity of a full-screen black overlay; wake paints the first frame under it |
| Instant | Animations off, an `fbdev` (CPU-blitted) framebuffer with no backlight levels (the AD5M and CC1 class: their vendor backlights have none), Android host sleep | Switches straight between on and off |

A touch during the fade out wakes at once and the fade reverses from its current level. The
sleep callbacks (camera stream) fire only when the fade out finishes. A K-Touch fade-in step
is far below the backlight ramp's surge threshold, so the board's own ramp never starts.

## The 3D maze

A port of the Windows 95 OpenGL "3D Maze", drawn Wolfenstein-style: one ray per column through
a tile grid, no polygons. A maze of 12 x 12 cells is a 25 x 25 tile map whose odd tiles are the
cells; corridors are a tile wide and walls a tile tall, with the eye at mid-height.

- **The view** sees 90 degrees vertically, as the original did, and at most 120 degrees across:
  `maze_focal()` takes the larger of `h / 2` and `w / 2 / tan 60`, so 800x480 sees 90 x 118
  degrees and a frame wider than 120 degrees narrows its vertical view instead. Walls, floor
  rows and sprites share that one focal length and camera plane (`MazeRenderer::set_level`).
  `kMazeHfovMaxHalfTan` is the knob if the edges bend too far.
- **The maze** starts as a perfect maze from a recursive backtracker. The walk starts in one of
  its dead ends facing out past the start sign, and the exit, a translucent smiley, is the cell
  furthest from the start in that tree. `MazeMap::open_up` then opens it: a wall out of half the
  other dead ends (toward a neighboring dead end where there is one), six more walls at random,
  and 2 or 3 rooms of 2x2, 2x3 or 3x2 cells with every tile inside open, pillars included. Start
  and exit keep their walls, and any opening that would cut one of their walls off from the
  outer ring is undone, so both stay dead ends on the wall a hand can follow to them.
- **Boundary walls**: `MazeMap::boundary_wall` marks the walls joined to the outer ring
  (4-connected, a flood fill run whenever the tiles change). A wall that is not is an island,
  which a hand on the wall would circle for ever.
- **The walk** (`MazeWalker`) keeps a hand on the wall and never stops in a cell: doorway to
  doorway at a constant speed, straight through or round a quarter arc about the inner corner,
  so the wall ahead stays at least about three quarters of a tile away. Only a dead end (or a
  turn back) walks in to the middle, spins round and walks out, the one place the view faces a
  wall. While a stop cell is set it remembers each (cell, heading) it entered since its hand
  last changed; entering one again means it is circling an island, so it walks the shortest
  way (a breadth-first search over those states) to a cell whose hand-side wall is a boundary
  wall, and follows that. It eases to a stop in the exit's doorway and holds there with the
  smiley a tile ahead, then a new maze starts. `MazeSim::step_bound()` allows each hand (the
  first and one per rock) an island lap, a way off and a boundary lap; a walk past it starts a
  new maze instead (`abandoned()` counts those, and the tests require none).
- **Items**: spinning Helix icons where the original had OpenGL logos, a start sign carrying the
  icon, gray icosahedron rocks that flip the view upside down (a squash through zero) and swap
  the walk to the other hand, and a toolhead that wanders on its own walk, which has no stop
  cell and so never tracks circling.
- **Fog**: every surface darkens with distance toward a dark tint, keeping
  `k / 32` of its color with `k = round(32 * (0.1 + 0.9 * exp(-(d - 0.5) / 5)))`
  (`maze_fog_k`, `maze_fog`): a third darker 3 tiles off, about 60% darker at 6. The renderer reads `k` from a 128-slot table, four slots a tile, and
  blends in the format's own lanes (RGB565 spread as `0x07E0F81F`), so nothing divides per
  pixel. A wall slice taller than the texture shades its 64 texels once and copies them; a
  shorter one shades per pixel. The textured floor and ceiling read 16 pre-fogged copies of
  their textures, one per row's band, built when a textured level is applied and freed at a
  flat one; flat levels bake the fog into each row's color. Sprites take the fog of their
  depth. East-west faces keep 21/32 of that on top, as Wolfenstein drew them.
- **Wall art**: 16 picture walls per maze, each with its own index, show up to 12 pictures
  (index modulo the count; brick when there are none). `MazeScreensaver::on_start` gathers them
  from three pools and interleaves them: cached thumbnails of recent prints (print history, 5),
  of other files in the print-select list (6, shuffled; none before print select has been
  opened), and the printer picture. It only reads the local cache through
  `ThumbnailCache::peek` (the pre-scaled card `.bin`, then the full PNG), never
  `get_if_cached` (which deletes a stale entry and ages it) or `fetch`, so a saver start causes
  no network traffic. Cache ids carry the connected printer, so after a printer switch the
  previous printer's thumbnails never match. Any picture over 512 px a side is skipped, the
  printer picture included (its prerendered variants are 150 or 300 px); each decode is reduced
  to 64 px (`reduce_maze_image`) before the next starts, and no decode starts after 120 ms, so
  start-up is bounded by 120 ms plus one decode of at most 512 x 512. The pool-picking logic
  is pure (`history_art_candidates`, `cached_art_paths`, `mix_maze_art`) and tested without the
  app.
- **Cost**: it repaints every pixel every frame, so it is the costliest saver per frame and the
  one the gate is likeliest to mark too heavy on a small board. `kMazeLevels` pulls the
  internal resolution (each pixel replicated `scale x scale`), swaps textured floor and ceiling
  for flat fogged rows, and slows to 66 ms at the bottom. The wide view puts more of each frame
  on the dearer floor and ceiling, which the 66 ms rung pays for. It renders into its own
  column-major frame, then copies that into the canvas row by row. Frame, textures and sprites
  are packed at the display's own pixel width (2 bytes on RGB565), so the inner loops copy
  pixels and never convert color. Resident art is `(3 + pictures) x 64 x 64` texture pixels
  plus the fog bands (`2 x 16 x 64 x 64` pixels) on textured levels.

Motion is a function of elapsed time (`include/screensaver_motion.h`), so a level that changes
the frame period changes nothing on screen but the frame rate, and at the toasters' lowest rung
the sprite count.

## 3D Pipes

A port of the Windows NT OpenGL "3D Pipes", with the original's numbers. The grid has 15
nodes along the long screen axis, the short axis by aspect, and 15 deep (15 x 9 x 15 at
800x480), nodes 7 apart, pipes of radius 1, seen from 75 back with a 90 degree vertical field
of view. One pipe grows at a time, the original's default single-pipe mode, and a screen
draws 5; a pipe that gets stuck ends with a ball cap and the next starts at a random empty node
until the 5 are used, or the nodes run out. Each step goes straight with the pipe's own weight (1-4, now and then 25-100) against one
per empty turn; a turn takes the direction with the longest empty run, looking two nodes
ahead. A turn's joint is a ball a third of the time, otherwise an elbow, and a teapot one
time in a thousand.

- **Drawing** (`PipesRenderer`): triangle meshes (16-sided cylinders, quarter-torus elbows,
  balls, freeglut's Newell teapot data) rasterized straight into the canvas through
  `PixelWriter` with a float inverse-depth z-buffer, so a near piece always covers a far one
  whatever order they were drawn in. Each pixel interpolates the eye-space normal and reads
  per-material lookup tables for one fixed directional light: GL fixed-function ambient,
  diffuse and specular with the 16 SGI materials of the original (emerald to white rubber),
  so the highlight sits up-right on every piece.
- **Pacing**: one growth step per 100 ms of frame time, at most three per frame; a frame with
  no step due draws nothing. A finished screen clears in a blocky dissolve (blocks of 1/32 of
  the short side, in random order) over 2 s of frame time, then the next screen starts with
  the view turned a further 9.73156 degrees about the vertical.
- **Cost**: only the pieces of each step and the dissolve's blocks are written and dirtied.
  Rasterizing is a small part of the cost, so the bottom rung saves mostly by its 100 ms
  period; it also rasterizes at half resolution, and the z-buffer is sized for it, so a level's
  scale waits for the next screen.

## The gate

`ScreensaverManager::on_idle_check_tick` runs on the display manager's idle-check tick and
samples `CLOCK_PROCESS_CPUTIME_ID` (every thread, LVGL's draw thread included) at most every
250 ms.

- While no saver runs, samples feed `IdleBaseline`: the CPU rate over the last idle stretch of
  up to 10 s, and 0 under 3 s of samples.
- A run ignores its first second, then closes a 5 s window after another for as long as it runs:
  `(cpu delta - baseline * wall) / wall` as a share of one core.
- The budget and the threads a saver draws with come from `saver_cpu_plan`. Idle on 4 or more
  fast cores, not all of them efficiency cores, a saver that can split its frame
  (`SaverBase::max_threads` above 1, so far only Aqua Surface) draws with `kSaverMaxThreads` (2)
  threads and a budget of one core per thread, 200%. Fast cores (`saver_fast_cores`) are every
  core on a board of one design and the big cores of a big.LITTLE board
  (`PlatformCapabilities::fast_cpus`, the cores whose Arm part is not an in-order efficiency
  design); a board that mixes designs it cannot rank has none, and the manager and the saver
  read them from one place, `PlatformCapabilities::cached`. On a big.LITTLE board the saver's
  worker threads (`SaverWorkers`) keep to the big cores, since the scheduler otherwise settles
  two half-loaded threads on the little cores. The LVGL thread keeps its own cores, so a thread
  it starts while the saver runs does not inherit a narrowed mask. A drop to one thread, as
  when a print starts mid-run, ends the workers at once; a worker the system refuses to start
  lowers `max_threads`, and the threads and budget with it. Everything else draws on the LVGL
  thread alone with `saver_budget_share`, as a share of one core: 4 or more cores 100% (50% when every
  core is an in-order efficiency design, `PlatformCapabilities::efficiency_cores_only`), 3 cores
  75%, 2 cores 50%, 1 core 10%. While `SaverHost::is_printing` says a print holds the machine:
  25%, 18.5%, 12.5% and 5%, on one thread. The manager sets the threads (`SaverBase::set_threads`)
  before a saver starts and again at every sample, gated or not, so a print starting mid-run
  takes the saver back to one thread from its next frame. A change of threads restarts the
  window, so a window measured on two threads is never judged against one thread's budget.
  A stored level keeps the threads it was earned with; a run with fewer starts a rung lower.
- `decide_saver_level`: over budget for `kStepDownWindows` (2) windows in a row the saver steps
  down one level at its next natural break; over budget at the bottom level for
  `kTooHeavyWindows` (3) in a row the saver is too heavy for the board, and its fallback takes
  over at once. The samples are the whole process's CPU, so a single window can hold a burst of
  other work (a thumbnail decode, an update check) that is not the saver's. While a print runs
  either verdict takes one window: neither is stored, and klippy is relieved at the first
  (`saver_windows_to_act`). Within budget the level stays, and a window at or under `kStepUpComfort` (60%)
  of the budget counts toward a raise: after `kStepUpWindows` (3) such windows in a row
  (`SaverComfortStreak`), `decide_saver_level_up` raises one level, never into a rung that
  stepped down earlier in the same run. Only an idle raise is stored.

Each step down and each too-heavy mark is stored at `/display/screensaver_levels/<name>` as
`{"level", "too_heavy", "version", "board"}`, except one taken while printing: the halved
budget says nothing about the idle board, so that step down lasts for the run only, and a saver
too heavy at its bottom level while printing gives way, unmarked, to the flip clock
(`kDefaultScreensaverType`), which shows the print and costs least. The flip clock itself is
never judged too heavy: its bottom rung redraws only the cards whose digit changes, so what is
over budget there is other work, and a black screen would cost no less. The next run of that saver starts there, unless
`helix_version_full()` or the board fingerprint (display path, cores, bogomips to the nearest
100, resolution, color depth) differs, which starts again at level 0.

**A too-heavy saver never shows a black screen while another saver fits.**
`ScreensaverManager::runnable_type` (`runnable_screensaver` in the registry) picks what runs in
its place: `kDefaultScreensaverType`, then the registry order, skipping every saver marked too
heavy for this board and version. `start()` resolves through it, so the idle timeout, the
settings Test button and `HELIX_SCREENSAVER_NOW` all run the same fallback, and the gate starts
it the moment a running saver is marked. A static black `SaverOverlay` with no frame timer is
the last resort, when every saver is too heavy: a build or color depth without the flip clock. The stored `/display/screensaver_type` is never
rewritten, so a config moved to a faster board runs the saver it names.

The settings dropdown (`row_screensaver` in `ui_xml/display_screensaver_row.xml`) binds
`settings_screensaver_options` and `settings_screensaver_index`, which
`src/ui/settings/ui_settings_display.cpp#publish_screensaver_choices` publishes: Off, every saver
this build has, then Random, translated, so the index is not the type, and
`apply_screensaver_pick()` maps a picked index back to its type. `ScreensaverManager::settings_dropdown()`
(`screensaver_dropdown` in the registry) classifies each saver once (`SaverFit`: runs, too slow,
not built), and the dropdown always selects the stored choice. A saver marked too heavy stays
listed as "(too slow)"; when it is the stored one, the closed field shows its plain label, the
one part set in C++, while its fallback runs. A pick and a language change publish the list
again; Web Setup offers the same row.

A marked saver gets a second chance on request. Choosing it from the dropdown, or pressing Test
while it is the stored choice, calls `ScreensaverManager::retry_too_heavy()`, which clears the
mark and keeps its bottom level, so the gate measures it again from there. A re-pick of the row
already selected sends no event, which is why Test is the retry for the stored saver; with Random
stored, Test clears every saver's mark, since Random draws from all of them. When the gate marks
a saver while idle, `DisplaySleepController::wake()` calls
`ScreensaverManager::announce_too_heavy()`, which raises one warning naming the saver and what
shows in its place now. A fallback marked before the wake leaves the notice naming the first
saver; a retry before the wake cancels it.

Random (`ScreensaverType::RANDOM`, stored as `"random"`) is a choice, not a saver: it has no
`kScreensavers` row, and its value sits outside the row range so savers added later never
collide with it. Each `ScreensaverManager::start(RANDOM)` draws one saver with
`helix::ui::random_screensaver`: any registered saver the board can run, other than the one the
previous Random run drew while another is runnable. A start while a saver is up keeps it, and a
drawn saver that later proves too heavy falls back as any other would. Random stays listed while
any saver can run, and when every saver is too heavy only if it is the stored choice.

`HELIX_SCREENSAVER_BUDGET_PCT` replaces the budget and `HELIX_SCREENSAVER_LEVEL` forces a level
with the gate off (`docs/devel/ENVIRONMENT_VARIABLES.md`). A forced level runs a saver stored as
too heavy, with no fallback, and the dropdown offers it.

## Names, not numbers

Everything outside the app names a saver by its stable `kScreensavers` name (`"maze"`, `"off"`
for none): `/display/screensaver_type` in settings.json, `HELIX_SCREENSAVER_NOW`, `helix-screen
ctl screensaver <name>`, and the level store key. `ScreensaverType` is in-app identity only, so
reordering the registry, adding a saver or compiling one out never changes what a stored value
means. The setting is read leniently (`screensaver_from_setting`): a name in any case, or a
legacy integer through the frozen `kLegacyScreensaverTypeNames` table, which config migration
v28 also uses to rewrite old numbers as names. An unknown name, an out-of-range number or another
JSON type reads as the default. Writes always store the name.

## Color depth and builds

The registry row lists the depths a saver draws at. Every saver draws both RGB565 and
XRGB8888 through `PixelWriter`, with `kSaverBuildCanvasFormat` picking the display's depth
at compile time, so a 16 bpp build compiles all of them (Makefile `SCREENSAVER_16BPP_TARGETS`
is the depth-16 target list; `SCREENSAVER_32BPP_ONLY_SRCS` is the exclusion list a saver that
cannot draw 16 bpp would land on, currently empty). The two lists and the registry's depth
bits must agree.

The fresh-install default is depth-aware (`default_screensaver_type`): Flip Clock when the
build draws at its depth, otherwise the first registered saver that does, and Off when none do.

`HELIX_ENABLE_SCREENSAVER` decides whether a build has savers at all, and every guard tests
its value: `#if HELIX_ENABLE_SCREENSAVER` / `#if !HELIX_ENABLE_SCREENSAVER`, never `#ifdef`.
The Makefile (with `ENABLE_SCREENSAVER=yes`, the default) and the Android CMake build pass a
bare `-D`, which reads as 1; `ENABLE_SCREENSAVER=no` leaves it undefined, which reads as 0. The ESP32
firmware defines it as 0 (`firmware/helixscreen-esp32/components/helixapp/CMakeLists.txt`),
which an `#ifdef` would read as on. A build without savers still registers
`settings_screensaver_type` (always Off) and `settings_has_screensaver` (0), so the XML
bindings on them resolve: `row_screensaver` and `container_test_screensaver` start
`hidden="true"` in `ui_xml/settings_display_overlay.xml` and their bindings decide from
there, with no C++ hiding them.

## The idle timeout and the dim row

The saver starts at the dim timeout (`/display/dim_sec`). Display settings offers that
timeout in one of three forms, picked by `DisplaySettingsManager::dim_row_kind()` from whether
the display has a dimmable backlight and whether a saver is enabled (type not Off), and
published as `settings_dim_row_kind`:

| Dimmable backlight | Saver enabled | Row shown |
|---|---|---|
| either | yes | Screensaver after |
| yes | no | Screen Dim |
| no | no | none |

With a saver enabled the timeout starts it (`decide_idle` prefers StartSaver over Dim), so
the row is named for the saver even on a dimmable backlight. Turning a saver on while the
timeout is Never sets it to `DisplaySettingsManager::kDefaultDimSec`, since a saver with no
timeout never starts; a Never chosen while a saver is already on stays.

Both rows edit the same setting. The rule that sleep may not come before the dim stage
(`should_couple_sleep_to_dim()`) holds exactly when a row is shown, so the two cannot
disagree, and `set_screensaver_type()` republishes the row kind when the saver changes.

## Adding a saver

1. Add the type to `ScreensaverType` and a row to `kScreensavers` with a stable name and depths.
   The name is what configs store, so it never changes once shipped.
   `kLegacyScreensaverTypeNames` stays as it is: a new saver has no legacy number.
2. Wrap the row's label in `TR_NOOP()` (the translation source for the dropdown), run
   `make translation-sync`, translate the new key in every
   `translations/*.yml`, then `make translations` (and `make regen-text-fonts` for new CJK text).
3. Derive from `SaverBase` in `include/screensaver_<name>.h` and `src/ui/screensaver/screensaver_<name>.cpp`;
   keep the scene in a pure simulation class when it writes pixels, so it is testable without a
   display, and derive from `SimSaver<Sim>` (or `ClockSaver`) to run it. Register the factory in
   `ScreensaverManager::ScreensaverManager`.
4. Add the new sources to `firmware/helixscreen-esp32/components/helixapp/app_srcs_excluded.txt`
   (the Makefile screensaver filter picks up `src/ui/screensaver/*.cpp` by itself).
5. Add the saver and its sim to the contract tests (step 8), test what is particular to it with
   the sim kit (`tests/test_helpers/screensaver_sim_kit.h`: `TestFrame`, `SimRun`, `diff_against`,
   `check_replays`), and record the saver's pixel fingerprint in
   `tests/unit/test_screensaver_fingerprint.cpp` (`HELIX_SCREENSAVER_FINGERPRINT_WRITE=1` records
   it). Then measure the saver on a board with `scripts/screensaver-perf/`.
6. A saver costs no RAM while it is not running. Nothing sizable goes in `.data` or `.bss`: no
   static or global textures, frames, sprite sheets or lookup tables (small `constexpr` tables in
   `.rodata` are fine). Everything is allocated in `on_start()` and released, capacity included,
   in `on_stop()`; `clear()` on a vector keeps its capacity, so swap it with an empty one. Check
   with `size build/obj/ui/screensaver/screensaver_<name>*.o`.
7. Size for the largest need of any rung from the start level down; never grow on a step down;
   free what the still rung doesn't need after its paint. Init sizes for the start rung and
   every rung below it (a ladder whose still
   rung is finer than the rung above, as Aqua's and High Fly's are, counts that rung too), a step
   down allocates nothing, and a board that starts at a low rung never holds the top rung's
   memory. A buffer only some rungs use (maze's fogged floor and ceiling bands) is freed on a
   rung that drops it, and a still rung frees the scene behind its clock once it has painted it.
   A request for a finer level mid-run (the gate's comfort raise, a test, or a forced level)
   reallocates then; that is the rare path.
8. Two test files check every saver and sim, so a new one only adds itself to their type lists:
   `tests/unit/test_screensaver_contract.cpp` (level 0's period and refresh, registration, the
   canvas format, the sim's ladder, a level request reaching the frame period, a stopped saver
   holding no sim buffers, the stride-derived canvas extent, the X byte) and
   `tests/unit/test_screensaver_sim_contract.cpp` (dirty boxes cover every change, rows stay in
   bounds, XRGB8888 stays opaque, a seed replays and another differs, the heap never rises above
   its init value from any starting rung, a still rung frees its scene, `clear()` frees it all;
   and `[.][saver_bench]`, ms per frame at every rung). Every sim implements `heap_bytes()`.

## Fireflies

A clean reimplementation of Matt Perry's Fireflies from its described behavior and published
numbers only: the original is GPL-2.0-only, so nothing of its source is used. On black, 2 to 5
invisible baits wander a box 80 units tall, aspect-scaled wide and 50 deep, seen through a fixed
perspective camera, and 100 to 175 flies chase them in colored swarms. Seven modes break up the
wandering every 8 to 15 s: stop, loop, glow, hyperspeed, split, merge and a wind gust.

- **Fixed steps.** `FirefliesSim` advances the world in 10 ms steps and reads its random
  sequence only inside a step, so the motion is the same at every frame period and level. A
  level changes only what is drawn: the first `max_flies` of the whole population, tails cut at
  the level's `tail_ms`.
- **Tails.** Each fly records a point every 50 ms. A tail is drawn head to oldest as Bresenham
  lines widened along the minor axis, brightest in the middle (`fireflies_tail_brightness`), with
  each point blown downwind by its age.
- **Dirty tiles.** The loops of one swarm span most of the screen, so a box per swarm would
  redraw it all. The sim marks the 16 px tiles each frame draws in, blacks out the tiles the
  last frame drew, and reports both frames' tiles joined into at most
  `kFirefliesMaxDirtyAreas` boxes.
- **Cost.** The ladder test holds the bottom rung to a 1-core board's 10% with the K1C
  redraw model (`tests/test_helpers/screensaver_cost_model.h`), which does not count the sim's
  own drawing (about 1 ms a frame on a desktop at level 0). Only a device run of
  `scripts/screensaver-perf/` measures the whole cost.
- **RGB565.** Light adds through `add_light` with a `kBayer4x4` threshold, so a faint tail end
  shows as a sparse pattern instead of rounding to nothing.

## Eyes

A pair of cartoon eyes on a dark background, about two thirds of the screen wide, after a sheet
of stock cartoon eyes (drawn procedurally, nothing traced), with a small clock in a corner. The
eyes are all `EyesSim`; `EyesScreensaver` is a `ClockSaver` that draws the clock there.

- **Styles are data.** `kEyesStyles` has 24 rows: shape (`EyeShape`: oval, pill, almond, cup,
  or a glyph, the closed smiling arc or the X, which has no pupil or lids), size and spacing, iris
  color and size, pupil and its kind (`EyesPupil`: a disc, a heart, a turning spiral, each a signed distance in `eyes_pupil_distance` that stays within the pupil radius),
  highlight, glossy or not, lashes, brows, the resting lid and brow pose (`EyesPose`), a gaze
  bias (a side glance, a pill's pupil at one end, a cup looking up), a right-eye offset for a
  skeptical raised brow, teary (a third highlight, a wobbling lower lid and a tear rolling down
  the cheek now and then), the print mood it suits (`EyesMood`) and rare (the X). Lengths are in units of
  the style's scale (`eyes_scale`), which fits the pair, brows and lashes included, into 66% of
  the width and 62% of the height.
- **One field per style.** Every shape is a signed distance (`eye_shape_distance`), symmetric left
  to right, so one per-pixel field, in eighths of a px, serves both eyes; it is built at each swap
  into a buffer `init()` sized for the largest style. Sclera, iris and pupil clipping, the lids and
  the outline all read it through `APainter::field_in_runs()`, which visits only the runs of each
  row the shape or its outline can cover; a pass clipped to the shape works out its own distance
  only where the field says the pixel is inside.
- **Gaze.** A queue of moves: a saccade (30 to 110 ms, eased out) to a point and a hold with a
  microsaccade or two; a rest near the middle; a slow side-eye with a squint; a double-take with
  surprise; a sweep around a circle; and, rarely, a cross-eyed beat. Both eyes look the same way.
  A quarter of the plans are a beat (`EyesBeat`): a wink of one eye; an eye roll up and around
  that ends with the lids half dropped; a doze, lids drooping, snapping open, drooping again and
  closing in a full blink; a glare, brows snapping down with the pupils locked center; or a dart
  left, right and back to center, a little wide-eyed.
  `eyes_pupil_offset` keeps the pupil (most of the iris, or a glossy eye's highlights) and the
  outline's inner edge inside the shape at any gaze.
- **Blinks.** A blink group starts 2 to 6 s after the last (`kEyesBlinkMinMs`, `kEyesBlinkMaxMs`),
  one in five a double blink. Both lids close in 150 ms on a crease 40% of the way from the middle to the bottom.
- **Expressions.** Every 3 to 8 s the lids and brows ease into a squint, surprise, anger, worry,
  sleepiness or a happy cheek for 1.5 to 3 s on top of the style's own pose.
- **Swaps.** The first blink group 20 to 40 s after the last swap (`kEyesSwapMinMs`,
  `kEyesSwapMaxMs`) holds shut for 140 ms and swaps in the middle: a different style, a new place
  for the pair. `eyes_next_style` picks it: under a done print's HAPPY mood or a
  paused or failed print's WORRIED one (`eyes_mood_for`), 60% of the picks come from that mood's
  styles (heart, happy closed; worried, surprised, teary) and the rest from all of them.
  The rare X is kept one pick in three, and the next blink group 2 to 2.6 s later swaps it out.
- **Burn-in.** Between swaps the pair drifts at 2% of its scale a second, bouncing inside the range
  that keeps it on screen and clear of the clock.
- **Clock.** `eyes_clock_box` keeps 34% by 14% of the frame in one corner (`EyesCorner`) clear:
  the pair's range stops short of that band, and at each swap the box moves to one of the other three corners. The saver draws the time (Time
  Format setting) over the date, or over the print's ETA and time left while one runs, dim and
  aligned to the corner's side. The sim repaints the old box when it moves, and `restore()` puts
  the scene back under text that changes in place. The still rung redraws only the clock and
  blinks.
- **Cost.** The behavior runs in 10 ms steps and reads the random sequence only there, so a level
  changes only what is drawn. A frame repaints the iris while the gaze moves or a spiral turns,
  the rows a lid sweeps between its old line and its new one, a brow or a tear where it moved, and
  nothing of a glyph's lids; a hold repaints nothing but a teary eye's wobbling lid. A drifting
  pair moves its drawn pixels by the step and fills what it left with the background (on a
  16 bpp frame only for steps of whole 4 px dither tiles, so in practice it repaints there); a
  swap repaints both eyes. The lid lines are worked out once per column of the eye, not at every
  pixel. The allocations, sized at `init()` for the largest style and the same at every rung, are
  the field (one byte a pixel), its row runs and the lid columns: 74 KB at 800x480, 177 KB at
  1280x720.

## Flip clock

The clock savers (the flip clock, the nixie clock, the analog clock, Aqua Surface, High Fly and
Eyes) are built around app state: the time and the print.
`SaverHost::print_status` hands them the print lifecycle, the remaining time the print status panel shows (`print_time_left`, smoothed
by `PrintEtaEstimator`) and the displayed progress; `saver_clock_now()` adds the local time,
the date and the Time Format setting. `ClockState` (shared with Aqua Surface and High Fly)
decides what the clock reads, and `flip_face` turns that reading into a row of cards and, while
a print runs, a row of small cards under them (`kSubCardScale` of the main size):

| Reading | Cards | Small cards |
|---|---|---|
| No print | HH:MM, AM/PM on the first hour card in 12-hour mode (blank before 10) | none |
| Running, no estimate yet (PROGRESS) | the percent, `63%` | the time of day, with its AM/PM in 12-hour mode |
| Counting down | H:MM:SS (as many hour cards as the hours need, up to `kClockMaxCountdownS`) | the finish time with its AM/PM in 12-hour mode, then the percent |
| Paused | `PAUSE` | the time left as H:MM when there is an estimate, then the percent |
| Done, failed, canceled | `DONE`, `FAIL`, `STOP` | the percent the print reached |

The words are English. In any other UI language (`SaverHost::spell_states`, false when
`locale_current_language()` is not `en`) the main row is one card with the state's symbol
instead: two bars paused, a check mark done, a cross failed, a solid square canceled
(`kGlyphPause`, `kGlyphCheck`, `kGlyphCross`, `kGlyphSquare`). Words and symbols come from
`clock_state_word`, which High Fly and the fireflies spell from too. The small row is the same in
every language.

The cards draw in the state color (`print_state_color`): white while running, amber paused,
green done, red failed or canceled. Letters, symbols and `%` are stroke glyphs like the digits
(`stroke_glyph_distance`); `StrokeGlyphSet` rasterises each character the first time a face
shows it. An estimate within `kClockCountdownResyncS` of the running count is ignored, so
estimator jitter never flips the seconds backwards. An ended print holds for as long as the
latch holds the end (Print progress, below).

Every digit has its own card, grouped by a `FlipShape` (hours, minutes, seconds).
`layout_flip_cards` puts every group in one row with a colon between groups, or, when that
gives larger cards (portrait), one group per row. `FlipClockSim` draws the digits from
strokes (lines and arcs, `build_stroke_digits` at a stroke of 0.2) into a coverage cache
sized to the layout, so they scale to any screen and draw at both depths. Only the cards (small ones too) whose character changes flip, each with its own
fold and dirty box, all at once when several change (09:59 to 10:00 flips four, 10:59 to
11:00 three); nothing is written between changes. While a flip stays on one side of the split
line only that half of the card is drawn and dirtied (`changed_part`), and a row's flat color is
filled once, outside the glyph and the rounded corners. A card more than one step from its new value runs
forward through its drum, a station board's run: digits turn through 0 to 9 and wrap
(`flip_drum_next`), each value between in a quick flip of at most `kFlipRunStepMs` and the
last in a full `kFlipDurationMs`, the whole run within `kFlipRunMaxMs`; one step back (a
countdown's tick) and letters flip straight to the value. A value that changes mid-run is run
on to from where the drum stands. When the saver starts, every digit card spins up from blank
(`FlipClockSim::spin_up`). A level that does not animate swaps at once. A new shape (the clock becoming a
countdown, the hours gaining a digit) and the drift every `kClockDriftStepMs` repaint the
layout whole. The AM/PM markers are `lv_draw_label` text on the canvas (`SaverLabel`), which is
why its canvas uses `kLvDrawCanvasFormat`. The small row's marker (`FlipFace::sub_meridiem`)
takes a slot of its own after the time (`CardGeometry::sub_marker`,
`FlipLayout::sub_meridiem_box`) and is part of the layout, so AM turning to PM repaints it.

## Nixie clock

The nixie clock shows exactly what the flip clock shows: `NixieClockState` is `FlipClockState`,
so `flip_face` decides every card, the small row included, and each card is a tube. The layout
is the flip clock's too: `layout_flip_cards` takes a `CardGeometry`, and `kNixieTubeGeometry`
gives a tube its proportions (thin wire numerals, a glass dome above them, a socket below).
Letters and symbols glow as stroke glyphs like the digits. The neon is orange while the clock
or a running print shows, and `print_state_color` otherwise. The AM/PM marker is a `SaverLabel`
on the first tube's socket (`NixieClockSim::meridiem_box`), below the reach of any glow, so a
fade never redraws it; the small row's marker sits in its slot after the time, as on the flip
clock.

- **Cached art.** `NixieTubeArt` is built once per tube size: the unlit tube in `Rgb` (a
  straight glass cylinder whose shoulders slope in to a narrow flat crown with the sealed exhaust tip, its
  highlights; inside, the top and bottom mica discs, the posts, the support rods, the terminal
  pins, a honeycomb anode mesh wrapped round the stack, the ten unlit numerals stacked as dark
  wire, and the leads; the socket) and a byte glow map per character over the numeral's box
  widened by the halo. The digits' maps are built with the art; letters on first use. A frame
  composes the base and one or two glow maps through a 256-entry ramp of the ink, additively,
  over the numeral's box only.
- **Colon tubes.** The gap between groups holds a narrow IN-3 style tube (`NixieColonArt`): two
  lit bulbs, its own tip, a socket level with the digit tubes'. It never changes, so it is
  composed only when the layout is drawn.
- **Fade.** A changed character takes `kNixieFadeMs` (250 ms): the new numeral reaches full
  brightness by `kNixieWarmShare` of it, and the old one's afterglow dies across the whole of it
  (`nixie_fade_amounts`). Only that tube's glow box is written and dirtied; the 33 ms rung shows
  seven frames between. Between changes nothing is written.
- **Cathode cycling.** Every `kNixieCycleEveryMs` (10 minutes) of the time of day the main
  tubes flash through all ten numerals, `kNixieCycleStepMs` each, then fade back. Never on the
  instant rung, and never while a print shows.
- **Memory.** About 418 KB at 800x480 for the four tubes and colon of the time of day (271 KB for
  a countdown's smaller tubes with the small row), about 150 KB at 480x272. The firmware builds
  no savers, so the K-Touch carries none of it.
- **No flicker.** A flickering tube would redraw every frame.

## Analog clock

One saver, five faces, picked by the Clock Face setting (`/display/screensaver_clock_face`: 0 to 4
in `AnalogStyle` order, 5 Shuffle, a different face each run). The Random saver shuffles the face
too (`analog_style_for_run`). The Clock Face row in Settings > Display shows only while Analog Clock
is the chosen saver.

| Face | Motion | A running print |
|---|---|---|
| Chronograph (default) | Smooth sweep | The bezel fills; subdials show progress, time left and the finish time. Paused, the seconds hand stops where it stands |
| Station Clock | Sprung: each step overshoots and settles (`analog_spring`, `kAnalogSpringMs`); the minute hand holds all minute and springs over at :00 | An arc on the rim from the hour hand to a dot at the finish time |
| Neon | Sweep with a magenta afterglow behind the seconds hand | A ring outside the dial, and the time left in words |
| Bauhaus | Ticks once a second | A wedge from the hour hand to the finish time, and a side column (under the clock on a portrait screen) with the date, the state and a progress bar |
| Orrery | Planets on orbits, each trailing a short comet tail | A dotted outer orbit fills |

With no print the chronograph's subdials show a 24-hour hand and the weekday. A paused or ended
print takes `print_state_color` wherever the face shows the print.

- **The dial is cached.** `AnalogClockSim` draws everything but the hands (dial, print display,
  subdial hands) into its own frame-sized buffer, and only when what that shows changes
  (`DialKey`: the minute, the print's state, progress and countdown minute, the date). A burn-in
  drift step waits for the next such redraw, so a redraw paints the whole frame about once a
  minute. Time left is shown in whole minutes rounded up (`analog_countdown_minutes`), so its
  words change only with the dial. Every other frame restores the dial under the
  boxes the moving hands left and draws all the hands clipped to those boxes, so a still minute
  hand costs nothing and a ticking face writes nothing between ticks.
- **Text goes into the dial.** The sim places each text (`AnalogText`, a role and a box); the
  saver words it in the user's language and draws it into the dial through a hidden LVGL canvas
  over the sim's buffer (`AnalogClockScreensaver::write_texts`), so the hands pass over the text
  and a subdial's own hand passes under its number.
- **Shapes.** Every shape is a signed distance evaluated per pixel over its box (`APainter`), with
  one coverage rule (`edge_cover`): a crisp edge, a glow (the shape grown and softened at low
  alpha) and a drop shadow (offset and softened) are the same call. The afterglow and comet tails
  are a ring band whose alpha falls with the angle behind the head (`APainter::trail`), drawn
  analytically, so there is no history buffer.
- **Smallest screens.** At a short side of 390 px or less the chronograph leaves out its subdial
  captions and keeps the numbers.
- **Memory.** One frame-sized dial buffer: 1.5 MB at 800x480 on a 32 bpp build, 750 KB at 16 bpp.

## The home clock's faces

The home clock widget (`src/ui/panel_widgets/clock_widget.cpp`) shows the time as text or as one
of the clock savers' faces: the five analog faces, the flip clock and the nixie clock. Each
instance (`clock`, `clock:N`) keeps its own choice at its config's `"face"`, picked from the
gear in home edit mode (`ClockFacePicker`, a still preview of each face). The faces are the
savers' own sims on a canvas the size of the tile (`ClockFaceView`), never a saver object, so a
face is drawn by one copy of its code. The tile asks the sims for what a saver does not want:

- **Held still.** `AnalogClockOptions::drift`, `FlipClockSim::set_drift` and
  `NixieClockSim::set_drift` are off; the face never moves against burn-in.
- **A plain clock.** No print reaches the face: its input's print is always none.
- **On the card.** No square: the sims paint round the dial or cards in the home card's
  `card_bg` color (`AnalogClockOptions::backdrop`, `FlipClockSim::set_backdrop`,
  `NixieClockSim::set_backdrop`, which also builds the tube art over it), in dark and light
  themes alike. The faces keep their own inks: the chronograph, station clock and Bauhaus have a
  dial disc of their own, the flip cards and nixie glass are dark, and Neon and Orrery, whose
  light inks assume a dark sky, sit on a disc of their own background color. On a canvas with
  alpha (32 bpp) the surround is then made transparent (`ClockFaceView::clear_surround`): the
  sims paint it in a key, the card's color with its lowest blue bit flipped, so antialiased
  edges blend toward the card with no dark fringe, and every key pixel's alpha goes to 0, so the
  card shows through, Glass's gradient included. A 16 bpp build has no alpha and keeps the
  opaque `card_bg` surround. The savers paint as before. A theme change rebuilds the face on the
  next activation.
- **No Bauhaus column** (`AnalogClockOptions::side_column`): the dial is centered like the others.
- **No text that cannot fit.** A dial text or AM/PM marker the smallest font overflows is left
  out (`analog_write_dial_texts(..., drop_unfit)`, `CardClockMarkers::set_drop_unfit`), and a
  box shorter than the smallest font is not drawn at all, frame included
  (`AnalogClockOptions::min_text_px`: the chronograph's date window, and each subdial text).
- **A plain chronograph on a small tile.** Under a 110 px dial (`kClockMinChronoSubdialPx`,
  `AnalogClockOptions::min_subdial_dial_px`) a tile's chronograph draws no subdials. The
  picker's previews keep them at any size (`ClockFaceHost::PREVIEW`), to tell the face apart.

**Size.** Each face has a minimum in pixels of the tile's content box (`clock_face_min_px`): a
dial diameter of 72 px, a flip card 18 px wide or a nixie tube 16 px wide with HH:MM in one row
(`flip_row_card_px`). Below it the tile shows Text, so a one-cell tile shows a dial at 800x480 and
Text at 480x320. The Face picker computes the same fit for the tile's current size
(`ClockWidget::face_on_tile`) and notes each face that would show Text; those rows stay pickable. A dial's canvas is square, centered in
the tile; cards and tubes take the whole box.

**Seconds.** A face reuses what its saver measured on this board and app version
(`ScreensaverManager::standing_here`), through `clock_face_tempo`:

| The saver here | The face |
|---|---|
| Too heavy | Its bottom rung: no seconds hand, cards swap without animating; it repaints once a minute |
| Settled at a rung | That rung, never faster than 33 ms (`kClockTileFastestLevel`): the seconds hand moves as the rung moves it; cards flip or fade where the rung animates |
| Never measured | The bottom rung: a seconds hand ticking once a second on 2 or more cores, none on 1; cards swap |

Without seconds the analog sim holds the minute hand for the whole minute
(`AnalogClockOptions::seconds`), so nothing changes between minutes. The tile's timer runs at
the rung's period while something moves (a seconds hand, a flip, a fade) and otherwise sleeps
to the next whole minute (`clock_ms_to_next_minute`).

**Visibility.** A face paints nothing unless it is on screen: `on_deactivate()` (another panel,
an overlay, or a screensaver, which suspends the active panel before it starts) and display
sleep (`DisplaySleepListener`, the signal the camera tile stops on) pause its timer, so a tile
never adds to a saver's measured CPU. Paused, it keeps its canvas; back on screen at the same
size, face and card color it repaints to the time and runs on with no rebuild.

**Memory and lifetime.** `detach()` and a fall back to Text free the canvas and the sim's caches
and stop the timer, and a recycled widget puts its face back from `attach()`. A low-RAM board
caps each face's canvas (`clock_face_area_budget_px`, by `PlatformCapabilities` tier): EMBEDDED
128x128 px, BASIC 192x192 px, STANDARD no cap; a capped canvas below the face's minimum shows
Text. The picker's previews are freed on every path that hides it (`ContextMenu::on_hide`), and
by an `LV_EVENT_DELETE` handler when a screen swap deletes the menu without hiding it. A dial
holds two square buffers (the canvas and the sim's dial): about 365 KB for a 216 px dial on a
32 bpp build, 75 KB at 98 px. Flip and nixie hold the canvas and their glyph or tube art: 39 to
223 KB from a one-cell to a 2x2 tile at 800x480.

## Long runs

A saver can run for days. The sims keep time as a double and reduce every periodic phase from
it before it reaches float maths: High Fly's deck scroll to one field tile, the band drift to
one texture width and the wisp scroll to one table turn; Aqua's wave and mode phases to one
turn and the wrinkle scroll to one table turn. Tests start both sims thirty days in.

## The shared clock face

`ClockState::step` takes the time, the date and the print each frame and keeps one reading:
the time of day, PROGRESS for a running print before it has an estimate, or a countdown
anchored to the print's remaining time (jitter under `kClockCountdownResyncS` ignored), frozen
while paused, and DONE, FAILED or CANCELLED for as long as the input reports the end. The flip clock replaces the time with the countdown; Aqua
Surface keeps the time as the main readout and High Fly the countdown, both showing the print
as secondary text from `clock_print_text`: "ETA 9:41 PM" and "1h 12m left". High Fly spells an
ended print as DONE, FAIL or STOP in its numerals (§ "High Fly"). With no print they show
`clock_date_text`, the long date and weekday from `locale_formats`
(`format_localized_long_date`, `format_localized_weekday`). All three drift by
`clock_drift_at` every `kClockDriftStepMs` against burn-in.

Text on a canvas that repaints beneath it is a `SaverLabel`: it redraws its line when the text
or box changes, or when a box the frame repainted crosses it. The scene puts the pixels back
first; the label never erases.

## Print progress

Every saver reads the print: `SaverBase` is the `ClockInputSink`, and the manager points each
one at `ScreensaverManager::clock_input`, which fills it from `SaverHost::print_status`. The
host reports an idle printer's last end from the persisted print outcome
(`clock_print_phase`), so a printer that drops to standby right after a print still reads it.
How long an ended print stays is `PrintEndLatch`'s decision
(`src/ui/screensaver/screensaver_print_latch.cpp#step`), stepped every time a saver reads its
input and on every sampled idle-check tick, so it sees the end whether or not a saver runs:

- The step from PREPARING, PRINTING or PAUSED to COMPLETE, FAILED or CANCELLED latches that
  end, with the progress the print last reported while running. An end never seen running
  reads as no print, so an app that connects to a finished printer shows nothing stale.
- It clears on user input after the end (`SaverHost::inactive_ms` against the `lv_tick` stamp
  it latched at), a new print, and a change of `SaverHost::printer_epoch` (the active
  printer's id with the client's connection generation). Display sleep is not input: a print
  finished overnight is still on the saver when the screen next dims. Any wake the app asks
  for counts as input, since it shows the UI.

While a saver that shows the end runs (`ScreensaverManager::shows_print_end`, never the black
screen), the end of a print does not wake the display: `plan_completion_alert`
(`src/print/print_completion_alert.cpp`) drops the wake and the toast and keeps the modal,
which waits behind the saver. Sounds and the heater shutdown on an error are unchanged. With no
saver running, completion behaves as it always did.

A print starting is the other way round: a job taking the machine (the lifecycle stepping from
a state without a job into PREPARING, PRINTING or PAUSED) wakes a sleeping, dimmed or
screensaver display once, whatever sleep-while-printing says. `DisplaySleepController::tick()`
compares the lifecycle with the one its previous tick read and passes the edge to
`decide_idle()` as `IdleInputs::print_started`. The lifecycle keeps its value through a
dropped connection, so a reconnect into a print the screen already knew of is no edge; a job
the controller first hears of mid-print (its starting value is Idle) counts as a start.

A pause that waits on the user wakes the display when its dialog appears: the runout guidance
(`src/ui/filament/ui_filament_runout_handler.cpp#show_runout_guidance_modal`), a detection's
pause and the bed check (`src/ui/modals/ui_spaghetti_detection_modal.cpp`) each call
`DisplayManager::wake_display()` before showing it (the runout handler through the wake its
owner, `PrintStatusPanel`, gives it). Every fault dialog with recovery actions does the same
through `request_display_wake()` (`include/display_wake_request.h`), from
`src/ui/notify/recovery_modal_presenter.cpp#present`: a U1 head's failed load is one.

Each `kScreensavers` row says where its saver shows a print (`PrintDisplay`). SCENE savers
(the flip clock, the nixie clock, the analog clock, Aqua Surface, High Fly, Eyes) draw it
themselves. For CARD savers `SaverBase`
creates a card on its own canvas above the scene (`start_print_card`): a ring that fills in
the state color beside stroke-drawn text, 1h05 or 23m left, or 63% before an estimate, with a
mark in the ring when paused or ended (`PrintCardPainter`). Its home is centered at the bottom
of the screen (`print_card_home`), its top edge in the bottom third at every drift offset, so
the middle of the screen, where the planet, the tunnel's light and the fireflies' text tell the
print, stays clear. It drifts like the clocks and
repaints only when `PrintCardFace` changes, which the text's whole minutes bound to once a
minute. `print_card_visible` shows it for paused and ended prints always and for a running
print with Settings > Display > Show Print Progress on (`settings_screensaver_print_progress`,
on by default, reaching savers as `ClockInput::show_print_progress`). The state colors,
amber paused, green done and red failed or canceled, live in `screensaver_print_colors.h`.

### The scenes behind the card

Pipes, fireworks, starfield, hyperspace, fireflies, the bouncing printer and logo, and the
toasters also tell the print in their own scene. All eight keep the card (their registry rows
stay `CARD`): the card carries the exact time, the scene the feel. The maze has the card only.
Every effect is a function of the one `ClockReading` `SaverBase` steps before `on_frame`
(`SaverBase::print_reading`, passed by `SimSaver` to any sim whose `init` or `step` takes it),
eased from `dt_ms`. With no print each scene draws and reads the random sequence exactly as
it does idle, which the plain fingerprint lines pin; each `<saver>_print` line pins a run at
COUNTDOWN 40%. A saver started on a latched end opens in its end state rather than animating
toward it.

The DONE end scenes of pipes, starfield and hyperspace keep moving slowly until the display's
sleep timeout, the only timeout a finished print has, with the card drifting over them.

#### Pipes

A print gets one screen that fills as it goes (`src/ui/screensaver/screensaver_pipes_sim.cpp#step_print`):
there is no pipe limit and no dissolve, and growth runs, at most `kPipesMaxStepsPerTick` steps
a call, only while the grid's taken share is below the progress (carried between whole percents
at the countdown's rate). Paused stops the carry and grows only up to the reported progress.
Done fills the rest of the grid, then sets one teapot in `kPipesDoneTeapotMaterial` (emerald) on
the node reserved for it, nearest the camera in the middle of the view; the full screen holds
for `kPipesDoneHoldMs` (30 s), then dissolves and regrows at the idle pace. Failed or canceled
stops growing and grays the frame once. A screen begun on a paused or ended print catches up at
`kPipesFastForwardSteps` steps a call, then shows the end, so no single frame grows the whole
grid. A new print, or no print after an end, dissolves the screen first. A level's raster scale
waits for the next screen, so a print keeps one scale for its whole screen.

#### Fireworks

A running print shortens the longest launch gap from the pacing value toward
`kFireworksPrintEndMaxGapMs` (900 ms) at 100% and grows each shell from half the level's sparks
to all of them, with no periodic finale (`src/ui/screensaver/screensaver_fireworks_sim.cpp#follow_print`).
Paused launches nothing and stops the show's clocks, so hours of pause queue nothing. Done
runs the finale and re-arms it each time its shells burn out, until the reading changes. Failed
or canceled sends up one small red (`kPrintFailed`) willow, then nothing.

#### Starfield

A planet at the center grows from `kStarfieldPlanetStartShare` to `kStarfieldPlanetEndShare` of
the shorter side as the print goes, redrawn only when its center or whole-pixel radius changes,
with one dirty box over its old and new discs; a star never draws or erases a planet pixel. A
disc larger than a running print's, during the arrival or a new print's shrink back, repaints
at most every `kStarfieldLargePlanetRepaintMs` (100 ms).
Paused stars fly at `kStarfieldPausedSpeed`. Done arrives at the planet over
`kStarfieldArriveMs`, its radius ending at `kStarfieldDoneShare` of the shorter side with the
stars drifting past at `kStarfieldDoneSpeed`; failed or canceled shrinks it and drifts it off
over `kStarfieldDepartMs`. With no print there is no planet.

#### Hyperspace

A light at the vanishing point, the end of the tunnel, grows from `kHyperspaceLightStartPx` to
`kHyperspaceLightEndShare` of the shorter side (`kHyperspaceCheapLightEndShare` on the rung
without a tunnel, which draws it per pixel). Paused flies at `kHyperspacePausedSpeed`. Done
drops out over `kHyperspaceDropOutMs`: the camera eases to `kHyperspaceDoneDriftSpeed`, the
tunnel fades and there are no starbursts. Failed or canceled
dims the light out and closes the tunnel.

#### Fireflies

During a running print the swarm gathers for `kFirefliesGatherMs` (6 s) every
`kFirefliesGatherEveryMs` (60 s) into the percent, stroke glyphs at `kFirefliesTextStroke`
spanning 70% of the width (`fireflies_text_layout`), the targets sampled from the glyph grid
without the rng and handed to the drawn flies first so the cheapest rung's 48 flies still read
(`src/ui/screensaver/screensaver_fireflies_sim.cpp#update_gather`). Done gathers
and holds, glowing: "DONE" where the reading's `spell_states` is set, the shared `kGlyphCheck`
otherwise, as the flip clock decides. Failed or canceled turns the flies `kPrintFailed` and
sends the baits to new waypoints once.

#### Bouncing printer and logo

While a print runs the sprite fills with color from the bottom: an owned copy of the art has
its top `grey_rows_for(src_h, pct)` rows rewritten to gray, only when that line moves
(`src/ui/screensaver/screensaver_bounce.cpp#apply_fill`), and the
wall tints pause. Done shows full color and celebrates every bounce, the logo included: on
every rung the backdrop flashes `kPrintDone` green, and above the cheapest rung, on boards that
animate, a confetti burst flies too, at most one alive at a time and behind the card. With no
print every corner hit still throws its own burst. Failed or canceled holds a steady
`kPrintFailed` recolor.

#### Flying toasters

Six tinted toast buffers, light to dark (`FlyingToasterScreensaver::kToastShadeCount`), and a
burnt one are built at start; the toast switches buffer by progress band and turns burnt for a
failed or canceled print. Done has a visible toaster pop a toast every `kToastPopPeriodMs`
(3 s), one reused image rising and falling over `kToastPopMs`.

## The heightfield renderer

Aqua Surface and High Fly are both a surface seen at a grazing angle from just above it, drawn
by `HeightfieldRenderer`, a voxel-space column renderer. Depth slices run front to back, each
`dz_grow` thicker than the last; for each slice the scene fills one row of heights and colors
(`HeightfieldScene::sample_slice`), the renderer projects each height to a screen row, and
where that row rises above the column's current top it fills the span and raises the top. The
cost is columns x slices samples plus the fills, whatever the scene shows; per-slice constants
are tables built once per view, so the inner loop has no divide.

- A span shades from this slice's color at its top to the previous slice's at its bottom,
  only where the previous slice also drew the column. Elsewhere it is flat, or near colors
  would smear upward as icicles.
- `FEATHERED_SILHOUETTE` (water) draws hard spans, then gives the final silhouette pixel its
  fractional coverage and a [1 2 1] smoothing across columns.
- `SOFT_UNDER` (clouds) composites the top `feather_px` rows of each new span under what is
  already there and raises the column's top only to the span's top plus the feather, so
  farther clouds show through soft edges.
- `sink_depth` scales near heights down so near clouds pass under the camera instead of being
  cut into a wall by the near plane.

`render()` leaves premultiplied color, coverage and the slice where coverage reached half
(for depth-testing billboards); `resolve()` composes that over a background into a row-major
frame; `upscale_frame()` writes rows and columns of it to the canvas at 2x (bilinear) or any
other scale (replicated), dithered at 16 bpp. It decides the output format once per call, sums
the three channels in 16-bit lanes of one word, and at 32 bpp copies a replicated row from the
row above. Both savers render at half the canvas and upscale.

Every column of a render is independent, so `render(scene, workers)` runs it in lanes, one
per `SaverWorkers` thread, when the scene's `max_lanes()` allows (Aqua's does; High Fly's is 1).
Lanes pull chunks of `kRenderChunkColumns` columns until none are left, so a lane on a slower
core draws fewer. A lane runs every slice over one chunk at a time (`HeightfieldColumns`) and
keeps its own scratch, the scene takes the column past a lane's end from the grid rather than from the
neighboring lane, and `render()` returns once every lane has, before the silhouette pass that
reads across columns. The output is the same, byte for byte, for any number of lanes.

## Aqua Surface

Calm, dark, glassy water sloshing in slow motion behind a tank wall (`AquaSim`). The height is
an analytic sum evaluated each frame into a grid indexed by screen column and depth: three
tank sloshing modes, four steep Gerstner waves with a one-pass inversion (crests stay peaked),
and impulse pulses that split and travel apart, all on sim time at a quarter of real time.
The shading is fresnel reflection (floored at `kAquaFresnelFloor`) of four soft "softbox"
bands, read from an environment table pre-blurred at six levels and picked per pixel by how
fast the reflection changes across neighbors, plus a sun glint, light through thin crests,
and one octave of wrinkle; then a near-neutral cool tint.

- The near edge always carries a lit meniscus (`kAquaRimFloor`); below it are near-black
  water, a faint downward smear of the edge's light, and rising bubbles.
- Droplets fly from fast-rising crests near the front on a 50 ms emission step. A droplet
  lives until it is below the surface at its own position, never on a timer, and lands with
  a brief glint. `kAquaMaxDroplets` caps what is emitted; nothing in flight is culled.
- The ring clock: the hour ring fills through the 12 or 24 hours, the minute ring through the
  hour, and the small top ring through the minute, or the print's progress while one runs.
  The date or print line under the rings is a `SaverLabel`, and so is AM/PM inside the top ring
  in 12-hour mode (`AquaClockLayout::meridiem`).
- A frame repaints the water band (from the highest silhouette down, the clock included) and
  the boxes of droplets above it. The last rung keeps the scene still and redraws only the
  clock, from a copy of the pixels under it; a drift step puts back the old place and copies
  the new one, without rendering the water again.

### Aqua Surface during a print

The water stands higher as the print goes: `aqua_level_target` rises from today's rest level
to `kAquaBrimRise` at 100% and at DONE, and falls back to rest for a failed or canceled print,
eased at `kAquaLevelRate`. The level lowers the camera (`AquaSim::cam_h`) rather than lifting
the heights, so crest scoring and splashing are unchanged; with no print the level is 0 and the
water is exactly the idle scene. Paused water calms: the waves, the slosh and the wrinkle
texture scale toward `kAquaCalm`, and sim time and the bubbles slow by the same factor (flatter
water alone only sharpens the reflections sliding across it); no crest throws spray. The step
into DONE sends `kAquaDoneBurst` of the existing bubbles up from the bottom. The still rung
paints the water again only when the level crosses a `kAquaStillLevelStep`.

## High Fly

A flight just above sunlit cloud tops (`HighFlySim`). Back to front: a static sky with a sun
glow and four soft shafts, built once; a far billow band, a tileable texture drifting sideways
so the skyline is never flat; the deck, the column renderer over a baked 256 x 256 tileable
cloud heightfield (puffs at three scales, noise, a talus pass and a blur; shaded by Lambert
light and two scales of ambient occlusion) scrolling toward the camera, with near clouds
pushed to white and far ones fogged toward the horizon blue; translucent full-width layers
and towering cumulus billboards, each depth-tested per pixel against the deck; and a static
white haze over the bottom rows.

- Towers: three shapes baked at start, lit from above with sunlit crowns; one enters every
  13 to 14 s on alternating sides, comes on at the deck's speed, keeps its world x so it
  slides out to the side as it nears (with a little wind drift), and leaves once off screen.
- A fly-through every one to two minutes: the cloud ahead grows from the center, the screen
  eases toward a blue-gray interior capped at `kHighflyWhiteoutMax`, wisps stream outward
  from a polar lookup sampled bilinearly, and it clears. Over the clock the two together cover
  at most `kHighflyClockCoverMax` of the scene, so the numerals stay readable.
- The clock: stroke numerals at the cloud line with superscript seconds, AM/PM under
  them and a two-line date (or the print's ETA and time left) on the left. Every part has a
  soft deep-blue shadow so it reads over white cloud: under the numerals a halo baked once per
  glyph size (`build_stroke_halo`, at least 10 px so it holds the lower strokes' outline on a
  small screen), under the text lines a `SaverLabelHalo`. Over sky the shadow is close to the
  sky's own blue and barely shows. The date block's two lines share one face and AM/PM takes its
  own (`highfly_text_font`): the largest that fits, from the breakpoint fonts and the regular
  faces between them.
- The numerals and their shadows are baked once per digit change into a layer per group
  (hours and minutes, seconds): per pixel, the color they leave over black and how much of the
  scene shows through. A frame composes those layers over whatever it repainted, so the
  stroke and halo blends run only when a digit changes, and the drift only moves the layers.
- A frame repaints the band of rows from the far billows or the deck down, plus boxes above it
  for the clock, towers and the approaching cloud; a fly-through repaints the whole screen. The
  last rung keeps the scene still and redraws only the clock.
- During a print (`highfly_numerals`): the big numerals count the time left (H:MM big, seconds
  small, hours to 99 with no leading zero) while the left lines show the finish time and the
  time of day, AM/PM blank, in the state color. A pause slows flight time to 25% and sways the
  view sideways in a slow holding pattern.
- The palette (`highfly_palette`): the sky, the deck's light and the haze blend from the day
  palette toward golden hour with progress in `kHighflyPaletteSteps` steps; DONE's is the sunset
  and FAILED's and CANCELLED's overcast. With no print every one of these is the idle scene. A
  palette change rebakes the existing sky buffer and the deck's per-slice table, then recolors
  the band, layer and tower textures (`tint_billboards`), so every cloud follows the sky, the
  near towers included. Each texture keeps a shade byte per 2 x 2 texels beside its RGBA
  (`HighFlyTexture::shade`, `highfly_pack_shade`): the coverage-weighted mean of its texels,
  with empty cells filled from their covered neighbors so a cloud's edge never pulls toward
  the shadow end. A recolor upsamples it bilinearly (`HighFlyTexture::shade_at`) through the
  palette's ramp and keeps each texel's coverage, at full resolution. Half resolution costs
  nothing visible: where a billboard shows it never draws larger than about a pixel a texel
  (towers at most about 0.7, the layers 0.8, the band 0.3), and a 100% print frame stays within
  2/255 of full-resolution shade. The shade bytes total 129,792 (the band 23,040, each layer
  16,384, each tower 19,200), counted in `heap_bytes()` and freed with the scene; 800 x 480's
  init heap is 4,753,678 B against its test cap of 4736 KB. The band and layers use the deck's
  ramp; a tower's shadow and midtone stops are its day stops regraded per channel through the
  palette's shadow, midtone and lit (`highfly_tower_rgb`), so the day palette gives today's
  tower exactly. Nothing per pixel changes: `draw_billboard` still samples the premultiplied
  RGBA.
- The end of a print: the step into DONE flies through a cloud and comes out into the sunset
  palette; FAILED and CANCELLED turn it overcast. An ended print spells its state
  (`highfly_word`: DONE, FAIL or STOP from `clock_state_word`, the flip clock's words) in place
  of the hours and minutes, in the numerals' stroke glyphs (`StrokeGlyphSet`), size, color and
  halo, centered where the numerals stand (`highfly_word_boxes`), with no seconds. Four glyphs
  fit the hours-and-minutes span at every screen. Where the reading spells no states
  (`spell_states` off) it shows the flip clock's symbol instead, a check mark, a cross or a solid square, drawn at
  `kStrokeSymbolMinStroke` so its parallel lines fill solid. The left lines then show the time
  of day (with its AM/PM) and the weekday in the state color, and the AM/PM slot under the
  seconds stays blank. The word bakes into the hours-and-minutes layer once, like a digit
  change, from glyphs built for that bake and freed after it, so a frame pays only the layer
  composite it always pays.
- Its per-pixel work is fixed point: the deck is stored as 16-bit heights and byte shades (half
  the floats' cache footprint), billboards sample with two channels per multiply and depth-test
  through a per-slice visibility table, and the renderer's span gradient and feather step in
  16.16 and 1/255ths.
