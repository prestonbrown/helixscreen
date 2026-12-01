# Pluck tuner: Chordata-style engine (#2212)

Port the ideas of [Chordata](https://github.com/HydrateFrequently/Chordata) (GPL-3.0-or-later,
`chordata_belts.py` at `70c04a0`) into the pluck libraries, so a plucked belt reads to about
0.25 Hz on a toolhead accelerometer that also hears its own ringing. The comparison and the
fixture analysis behind each stage: the #2212 notes comment.

The user plucks one belt at a time, so the engine never separates A from B in the signal.
Each pluck answers one question: what is this decaying tone, and is it a belt?

## Stages

Each stage lands with tests that read the committed fixtures (`tests/fixtures/belt_plucks/`)
and synthetic signals. Synthetic signals may only veto a change, never set a threshold.

1. **Spectrum and F + 2F scoring** (`pluck_engine.h`). A fine spectrum (about 0.1 Hz steps,
   the zero-padded DFT at arbitrary frequencies through `HannWindowedSignal`), a per-bin noise
   spectrum (from a quiet recording, or the pluck's own running median when there is none),
   and `pluck_freq`: the F in target × 0.55 to 1.5 where F and 2F together stand highest above
   the noise, 12 dB for the stronger and 6 dB for the weaker, parabolic interpolation on the
   log spectrum. Acceptance: every A fixture reads 85.5 to 87 Hz, every B fixture 80.5 to 83.5 Hz
   (the hard case reads from 2F), the weak pluck reads nothing.
2. **Background and steady lines.** A quiet recording before listening: per-bin noise as a
   percentile over overlapping windows, steady fan and motor lines masked (core only, ±1 Hz),
   a hum warning when one sits on F or 2F. Replaces `QuietSpectrum`'s single median.
3. **Toolhead taps.** Three taps learn the toolhead's lines (frequency, ring time, width) and
   guard them (2 to 8 Hz). Near a guarded line, F counts only with a clear 2F. Taps that
   ring nothing mark the toolhead stiff, and plucks are read without a fingerprint: the
   reference Voron's toolhead is one (its taps ring nothing 12 dB over the quiet recording
   past the impact). Left for later: a tap line's rise at the onset (`_rises`, stage 5, which
   has the samples before the onset), a line on a belt's last reading (stage 6), and the
   narrow 0.3 Hz guard for long-ringing lines while the tone is picked (stage 7).
4. **Ring time.** Per-line decay from the two halves of the window (`Halves::tau`): knock
   rejection (a clear tone dying within 0.2 s with no pull within 12 dB at 2F), octave choice
   (down when half the pick rings 1.4× longer, up when the pick dies faster than twice it),
   and no reading for a tone that dies faster than twice it. The reference Voron's belt tones
   ring only about 0.15 s, under the knock limit; their pull at 2F keeps them from reading as
   knocks. Left for stage 6, which has the session: the session-adaptive knock gap, and the
   tie-break by the belt's last reading, which `b_belt_82hz_2` needs at a 110 Hz target (its
   tone is too faint to time in either half).
5. **Onsets and live readings.** Done: `PluckOnsets` (Chordata's `find_plucks`, streaming,
   with biquads for its FFT band-pass) and `BeltListenSession` on the engine: 30 ms skip,
   0.6 s window, 0.45 s dead time; a window the next onset cuts short is refused, not read
   shorter (the background is learned for one length). `PluckDetector` and the HPS
   `pitch_estimator` are gone. Left: readings from 0.12 s past the pitch glide (`SETTLED`,
   off in Chordata too), and a shorter window for a pluck cut short. Replaces
   the total-RMS gate (`kMinRmsRatio`) and the envelope-shape gate in `PluckDetector`.
6. **Aggregation.** Done: `PluckAggregator` is Chordata's series rule (3 to 5 agreeing
   plucks, SPAN, SPREAD, the other-belt guard); `knock_4` is left out of belt A's reading.
   The session-adaptive knock gap and the tie-break by the belt's last reading
   (`b_belt_82hz_2` at 110 Hz) are in the session and the engine. Left for the UI stage: the
   guided A-then-B flow, which hands each belt's session the other's reading
   (`set_other_belt`) and its own last one (`set_last_reading`).
7. **Fitting toolhead lines out** (`_refine`). Only when a long-ringing line sits within 4 Hz
   of F or 2F. Measure its CPU cost on CB1 and K1 first.
8. **UI and hardware.** Settled with Preston 2026-11-30, boards at
   https://claude.ai/artifact/QMuyPvF988khZSoR7ATs3y: a mode of Belt Tension, not its own
   entry. Start offers two cards, Sweep and Pluck, each with its own button. The pluck flow is
   quiet (3 s), taps (optional, Skip), belt A, belt B, compare. Listen shows the live series
   reading, every pluck as a chip (left out and knocks marked), and the last pluck's spectrum.
   Compare shows the A/B match only: the absolute target waits for a measured span per model.
   The isometric pluck animation comes back from `8f43a70a84^`. Ships in 1.2 without a beta
   gate. Done: `BeltPluckRun` (pure flow, played the 11-30 session in tests),
   `BeltPluckController` with `belt_pluck_view.xml`, the panel's PLUCK state, a scripted mock
   session for `--test`, the restored animation, all locales. Left: the run beside Chordata
   on the Voron, which gates the release. The 2026-11-30 session
   (`tests/fixtures/belt_plucks/voron_2026_11_30/`) covers the recording half, with a phone
   memo as the microphone; the run beside Chordata is still to do. The
   `BELT_TUNER.md` matrix (fan on/off, knocks, a loose belt, a second machine) gates it.

## Retired as each stage lands

Gone at stage 5: HPS over 4 harmonics (`estimate_pitch`), `harmonic_concentration`,
`kMinRmsRatio` and the envelope-shape gate (`PluckDetector`), and the span-formula search
window (target × 0.55 to 1.5 replaces it; the span stays for tension in N). `BELT_TUNER.md`
is rewritten.

## CPU

Measured on the reference CB1 (Allwinner H616), 2026-11-30, 0.5 s windows at 3105 samples/s
and a 110 Hz target: one `read_pluck` 93 ms, `learn_background` over 3 s of quiet 0.85 s,
`learn_toolhead` from three taps 0.28 s. The spectrum is a zero-padded FFT (32768 points, 29 ms
of it); the direct DFT it replaced took 575 ms per pluck and 10 s per background. Each runs once
per event on a worker thread, never per frame. The K1's MIPS core still needs its own number
before stage 5 enables it there.
