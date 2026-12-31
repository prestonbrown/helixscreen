# Belt Tuner (pluck-based)

Developer guide for the pluck-based belt-tension libraries: a belt plucked by hand is
heard on Klipper's live accelerometer stream, and the belt's tone is read from its ringing.

**Panel**: Belt Balance's Pluck mode. Its Start screen offers two cards, Sweep
(`BELT_TENSION.md`) and Pluck; the pluck mode is `BeltPluckController`
(`ui_belt_pluck.h`) drawing `ui_xml/components/belt_pluck_view.xml`, hosted by
`BeltTensionPanel` as view state PLUCK. Both modes share `BeltStreamClient` and
`evaluate_belt_gate`.
**User guide**: `docs/user/guide/calibration.md` § Plucking the Belts.

The method follows [Chordata](https://github.com/HydrateFrequently/Chordata)
(its belt engine, chordata_belts.py, GPL-3.0-or-later), whose values were set on its own recordings and
checked against a microphone. What the port leaves out is under § Validation status.

---

## Validation status

**Read this before changing a threshold.** The Pluck mode is in 1.2. The sessions below are
what backs it.

Everything here has been measured on **two machines**: the reference Voron 2.4 (300 mm,
CB1, ADXL345 on the toolhead), in two sessions, and a Voron V0.2 (120 mm, Pi 4, ADXL345
on an SHT36 CAN toolhead), in one. The fixtures are `tests/fixtures/belt_plucks/` (that
directory's `README.md` says what each file is).

| Session | What it holds | Checked against |
|---|---|---|
| 2026-08-09 | Eight 0.5 s ring-downs, belts at 86 and 82 Hz | nothing independent |
| 2026-11-30 | A quiet recording, fans at full, six plucks per belt, four toolhead taps, four frame knocks | a phone microphone on belt A: 78 Hz, where the session reads 79.1; Chordata's own engine, within 0.2 Hz per belt |
| 2026-12-01, V0 | A quiet recording, three toolhead taps, both belts plucked, captured by the app | Chordata's own engine on belt A: 71.6 Hz, where the session reads 71.7; the belt sweep agrees the belts match |

What the 2026-11-30 session shows, end to end through `BeltListenSession`:

- every pluck of both belts accepted, belt A at 78.8 to 79.7 Hz and B at 79.9 to 81.9;
- the taps and three of the knocks refused, and the fourth, a double knock that reads as a
  clear 86 Hz tone, left out of belt A's reading by the series;
- nothing heard with the part fan (a CPAP blower) and bed fans at full: their lines sit at
  649 Hz and above, outside the band belts are read in.

**Still open:**

- A third kind of machine, a belt far from 71 to 86 Hz, and a fan with a line inside the belt band.
- Chordata's own plugin running live beside HelixScreen on the same plucks. The comparisons
  above run its engine over recorded captures.
- The rest of the matrix: fan on and off, deliberate knocks, a loose belt.

**Not ported from Chordata:**

- Fitting a long-ringing toolhead line out of the window (its `_refine`, for a line within
  4 Hz of F or 2F). Measure the CPU cost on a CB1 and a K1 before building it.
- A live reading from 0.12 s past the onset, and a shorter window for a pluck cut short by
  the next one. A cut-short window is refused.

## Architecture

`BeltPluckController` drives this chain through `BeltPluckRun`; the unit tests drive it
with recorded sessions. Before it listens, the panel settles the belts
(`BeltTensionPanel::pluck_settle_then`): bed clear and the Start gate as Sweep asks them,
then `BeltTensionCalibrator::settle` with `kPluckSettleLaps` (1) lap of `plan_belt_settle`,
which homes if needed and parks at the `[resonance_tester]` probe point, and `bp_preparing`
shows it. Compare's **Pluck A** / **Pluck B** settle the same way before
`BeltPluckRun::repluck`; Compare reads no batches, so the stream stays open meanwhile. A settle or
a Show me buzz that is canceled still runs on the printer:
`BeltTensionCalibrator::motion_in_flight()` counts each G28, settle and buzz until it
answers, and the E-stop (`stage_needs`) and the Start gate follow it, not the panel.
Two pieces have users outside it:

- `evaluate_belt_gate()` (`belt_gating.h`) is the Belt Balance panel's Start gate: one
  ordered predicate chain to one user-facing reason string.
- `BeltStreamClient` (`belt_stream_client.h`) reads Klipper's UDS webhooks endpoint
  (`dump_adxl345`), `\x03`-framed JSON, on its own libhv event loop. Klipper serves a second
  client alongside Moonraker, so this does not disturb the printer. It feeds the live sweep
  preview (`BELT_TENSION.md` § Live preview) through `IAccelBatchSource`.

```
BeltStreamClient (accelerometer batches), or MockPluckBatchSource under --test
  |   (make_pluck_batch_source, live_sweep_preview.h)
  v
BeltPluckController (ui_belt_pluck.h)    the bp_* subjects; reads on the stream's
  |                                      thread, publishes through a lifetime defer
  +-> BeltPluckRun (belt_pluck_run.h)    quiet (3 s), taps (optional), belt A,
        |                                belt B, compare (compare_pluck_belts)
        +-> BeltListenSession           belt_listen_session.h
        Learns the background from a quiet recording first, and the toolhead's
        fingerprint from taps when there is one. One window per onset, kSkipS
        past it and kWindowS long; a window the next onset cuts short, or one
        across dropped samples, is never read.
        |
        +-> PluckOnsets             pluck_onsets.h
        |     The band level (25-500 Hz) jumps 3x within 40 ms, 5x over the quiet
        |     level; 0.45 s dead time after each onset.
        |
        +-> read_pluck              pluck_engine.h
        |     The tone F where F and 2F together stand highest over the noise,
        |     judged against the background, guarded by the toolhead's lines,
        |     its octave and knocks settled by how long each line rings.
        |
        +-> PluckAggregator         pluck_aggregator.h
              The belt's reading: the mean of the latest plucks that agree within
              1 Hz (3 at least, 5 at most). A pluck 5% from the group most agree
              in, one stray, or one on the other belt's reading is left out.
```

Supporting units: `BeltCaptureWriter` (`belt_capture.h`, gated on
`HELIX_BELT_CAPTURE_DIR`: every resolved event, accepted or refused, in the fixture format),
`belt_dsp_probe` (`belt_dsp_probe.h`, the time one pluck read takes, for a hardware-speed
gate),
`KlippyFrameDecoder` (`klippy_frame_decoder.h`), and `screen_locality` (co-location
telemetry).

## Reading a pluck

`read_pluck` (`pluck_engine.h`) and its header comments are the reference. In short:

- **F and 2F, never the loudest line.** A plucked span pulls the carriage twice per swing,
  so the toolhead hears its tone F and 2F; on the reference Voron 2F is often the louder.
  The toolhead and frame ring at their own lines with nothing at twice them. The score is
  `log1p(snr F) + log1p(snr 2F)` over target × 0.55 to 1.5; the stronger must clear 12 dB
  and the weaker 6 dB.
- **Against the background.** A quiet recording gives the noise per frequency step and the
  steady lines of fans and motors (`learn_background`), so a fan at F and 2F is not a belt.
  `hum_near_tone` names a steady line loud enough on F or 2F to hide the belt.
- **The toolhead's own lines.** Taps learn them (`learn_toolhead`); near one, a tone counts
  only with a clear 2F. A toolhead whose taps ring nothing is stiff, and is read without a
  fingerprint: the reference Voron's is.
- **Ring time.** Each line is timed from the window's two halves. A clear tone dying within
  0.2 s with no pull within 12 dB at 2F is a knock; once five plucks have pulled weakly, the
  gap follows them (their median plus 8 dB). The pick moves down an octave when half of it
  rings 1.4x longer, up when it dies faster than twice it; when neither can be timed, a
  near tie goes to the octave nearer the belt's last reading (the caller's, or the session's
  own once it has one).
- **Fine spectrum.** A zero-padded FFT (0.095 Hz steps at 3105 samples/s), the peak placed
  by parabolic interpolation on the log spectrum: two belts a few Hz apart are matched to a
  fraction of a Hz.

## CPU and RAM

On the reference CB1 (Allwinner H616): one `read_pluck` 93 ms, `learn_background` over 3 s
of quiet 0.85 s, `learn_toolhead` from three taps 0.28 s. Each runs once per event, never
per frame, on the stream's thread.

Every board a release ships to, measured 2026-12-01 with the engine alone in a static binary
(peak resident memory 1.4-2.5 MB) on idle printers, whatever screen each runs: 15 reads of one
synthetic pluck per run. Each read is the thread's CPU time; "wall" is the slowest read by the
clock, which counts time the board gave to other work. Every board read the same 79.10 Hz.

| Board | Cores | Typical read | Slowest read | Slowest, wall | `learn_background` | Free RAM |
|---|---|---|---|---|---|---|
| Pi 5 | 4 | 7 ms | 7 ms | 7 ms | 0.05 s | 3.6 GB |
| Voron V0 (Pi 4) | 4 | 14 ms | 14 ms | 14 ms | 0.1 s | 3.3 GB |
| Snapmaker U1 | 4 | 27 ms | 29 ms | 29 ms | 0.2 s | 566 MB |
| CB1 (reference Voron) | 4 | 34 ms | 35 ms | 35 ms | 0.3 s | 618 MB |
| Pi 3B | 4 | 42 ms | 43 ms | 43 ms | 0.3 s | 543 MB |
| K1C (MIPS) | 2 | 49 ms | 58 ms | 65 ms | 0.4 s | 131 MB |
| AD5X (MIPS) | 2 | 58 ms | 61 ms | 82 ms | 0.5 s | 384 MB |
| Creator 5 Pro (MIPS) | 2 | 58 ms | 67 ms | 69 ms | 0.5 s | 128 MB |
| K2 Plus (ARMv7) | 2 | 69 ms | 71 ms | 71 ms | 0.6 s | 299 MB |
| AD5M (ARMv7) | 2 | 76 ms | 76 ms | 77 ms | 0.7 s | 44 MB |
| CC1 (ARMv7) | 2 | 77 ms | 86 ms | 117 ms | 0.7 s | 32 MB |

The slowest board uses about a third of the 250 ms budget. The CC1 has the least memory to
spare, twice the 16 MB floor.

**The gate** (`belt_pluck_gate.h`), measured as the screensavers are, never guessed:

- The budget for one read is the share of one core `saver_budget_share` gives a job beside
  the UI, over one pluck every `kPluckEveryS` (1.5 s), capped at `kMaxReadMs` (250 ms):
  150 ms on one core, 250 ms on two or more.
- Times are the reading thread's CPU time (`read_thread_cpu_ns`), not the wall clock: the
  budget is a share of a core, and time preempted by other work is not the read's.
- `BeltPluckController` times `kProbeReads` (3) reads (`timed_probe_read_ms`) on the
  stream's thread at the start of each session; the fastest counts, so one spike cannot
  condemn the board. Over budget, the session stops with a message.
- Every live pluck read is timed after that (`BeltListenSession::take_read_ms`): learning the
  background (0.85 s on the CB1) or the toolhead is a one-off and never counts. More than
  `kSlowReadsAllowed` (1) slow reads in a row stop the session the same way.
- The time is stored at `/calibration/belt_pluck_read` with the board fingerprint and app
  version (`MeasurementKey`). A stored time over budget disables **Pluck belts** with the
  reason on the card and a **Measure again** button that forgets it; another board or
  version measures again by itself.

**The transform**: each spectrum is the window zero-padded to n points (0.1 Hz steps, 32768
points at 3105 samples/s), but only the band's bins are used. `padded_bins` computes it as
n / n2 transforms of n2 points, n2 the power of two that holds the window (2048 for a whole
ring), one per bin residue, each on the window turned by that residue's phase; it keeps only
the band's bins. That is a third of the work of one 32768-point transform, and the butterflies
use real arithmetic, since `std::complex`'s product checks every result for inf and NaN.

**RAM**: a read holds the window and one n2-point buffer (32 KB for a whole ring): x and y
share a transform, then z takes a second. Measured on the desktop mock over two full sessions
(quiet, taps, both belts, Compare, Done), resident memory against the same instance on Start:
about 0.2 MB more while listening, and nothing still held after Done.
Pluck mode allocates nothing until **Pluck belts**, frees the stream, run and session on
every exit, and asks `NavigationManager::request_heap_trim()` to hand freed heap back. It
refuses to start with less than `kPluckMinHeadroomMb` (16 MB) free (`pluck_memory_ok`).

The spectrum pads to the next power of two past 0.1 Hz steps: 32768 points up to 3277
samples/s, 65536 above it, so a sensor delivering more than that costs about twice the
probe's figure. `learn_background` reads one spectrum per quarter window and takes
seconds over a long quiet recording: a UI runs it off the main thread.

## Things established as *not* problems

Measured on the reference machine, so these do not need re-testing first:

- **Pluck position does not matter.** Midpoint vs 1/3-along: 86.0 Hz every time.
- **Stepper energization does not matter.** Motors on vs off: identical. No homed machine
  required.
- **Z belts are not measurable** from a toolhead accelerometer - four plucks of one Z belt
  gave 228, 164, 92, 58 Hz, against 5/5 identical on an A/B belt. There is no Z path,
  and none should be added.
- **A phone tuner app is not a reference.** The Gates Carbon Drive app read the reference
  Voron's belts at 58 and 62 Hz: it took a 61 Hz frame line, which a recording of the same
  plucks shows dying twice as fast as the belt at 78 Hz.

## Known traps

- **Replaying the same capture path twice is a no-op** - LVGL does not notify a string
  subject's observers when the written value equals the current one. Set it to `""`
  between replays.
- **Motors off reads the wrong belt.** A free pulley lets the whole belt loop ring, lower
  than the plucked span: on the reference Voron the rear-right belt read 62.7 Hz with the
  motors off and 70.5 Hz homed and parked. Hence the settle before every listen.
  The motors hold until Klipper's `idle_timeout` (600 s unless the printer sets it): Pluck
  A / Pluck B settle again, homing if the timeout dropped the motors, but one belt plucked
  for longer than the timeout reads with its pulleys free.
- **Toolhead taps ring the belts.** A knock on the toolhead sets the belts fastened to it
  ringing; `tap_lines` drops a line with a partner at twice or half it, searched within
  `partner_reach_hz` because a short span's second line runs sharp.
- The absolute target is **span-dependent** (`110 * 150 / L` on a Voron). A/B *matching*
  is span-independent and is the robust reading.

## Where it is tracked

#2212 (closed; reopen it if a belt reads wrong on hardware).
