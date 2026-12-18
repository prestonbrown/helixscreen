# Belt pluck fixtures

Raw accelerometer captures the belt-tuner unit tests run against.

## Provenance - read before trusting a threshold these pin

**The top-level files come from one printer, on one evening.** A 300mm Voron 2.4 (CB1,
192.168.1.112), 2026-08-09, two belts, ADXL345 on the toolhead. `voron_2026_11_30/` is a
second session on the same machine. `voron_v0_2026_12_01/` is a second machine, a Voron V0 with
short spans.

The pluck engine's thresholds come from Chordata, set on its own recordings, not tuned on
these. A green run here still means "consistent with these two machines", not "correct" on
any other. Only belt A of the 2026-11-30 session was checked against a microphone.

| File | What it is |
|---|---|
| `a_belt_86hz_{1,2,3}.csv` | Path A at 86 Hz. Reference machine's actual tension - loose against the 110 Hz target |
| `b_belt_82hz_{1,2,3}.csv` | Path B at 82 Hz |
| `b_belt_82hz_hard_case.csv` | Path B pluck whose 2nd harmonic dominates - the octave-error case peak-picking got wrong |
| `weak_pluck_reject.csv` | Below the strength gate; must be rejected, not measured |

## `voron_2026_11_30/`

The same Voron, 2026-11-30, steppers on, toolhead at X150 Y115 (a 150mm span), recorded with
Klipper's `ACCELEROMETER_MEASURE`. Each event
is a clip from a continuous recording: 0.25 s before the onset (`onset_s` in the header),
0.75 s after, values in mm/s² rounded to integers. Belt A had loosened since 2026-08-09.

| File | What it is |
|---|---|
| `quiet.csv` | 3 s with nothing touched and the fans off: the background |
| `fans_full.csv` | 3 s with the part fan (a CPAP blower) and the bed fans at full. Their lines sit at 649 Hz and above; the belt band only gets louder noise |

The `a_` and `b_` names are the plucker's: `a_pluck` is the rear-left motor's belt, which
the app calls B (`stepper_x`, the Voron B motor; a `STEPPER_BUZZ` on 2026-12-01 confirmed
`stepper_y` drives the rear-right belt).

| File | What it is |
|---|---|
| `a_pluck_{1..6}.csv` | Belt A (rear-left motor). **Checked by microphone**: a phone recording of the same plucks rings longest at 78 Hz; the engine reads 79.2 |
| `b_pluck_{1..6}.csv` | Belt B (rear-right motor), about 81.4 Hz, not checked by microphone. Pluck 6 is a deliberately weak one |
| `tap_{1..4}.csv` | A knuckle tap on the toolhead body: the toolhead's own lines, no belt |
| `knock_{1..4}.csv` | A knock on the frame, a door or the bench: no belt |

**Checked against Chordata itself**: its engine (`chordata_belts.analyse`, at
HydrateFrequently/Chordata 70c04a0) on these clips reads belt A 79.0 Hz and belt B 81.5 Hz,
each pluck within half a hertz of ours; `test_belt_listen_session.cpp` holds its numbers.

A phone tuner app (Gates Carbon Drive) read these belts at 58 and 62 Hz: it took the
loudest low line, a 61 Hz frame line that decays twice as fast as the belt.

## `voron_v0_2026_12_01/`

A Voron V0.2 (120 mm, Pi 4, ADXL345 on an SHT36 CAN toolhead), homed, steppers on, the
toolhead parked at X60 Y60 Z20 (its `resonance_tester` probe point), 2026-12-01. Captured by
the app itself (`HELIX_BELT_CAPTURE_DIR`), one session: the quiet, three toolhead taps, then
each belt plucked mid-span. Here `a_` is the app's belt A (rear-right motor, `stepper_y`).
Each pluck's file name carries the verdict the app gave it then; the plucks were firm.

| File | What it is |
|---|---|
| `quiet.csv` | 3 s with nothing touched |
| `tap_{1..3}.csv` | A knuckle tap on the toolhead. These ring the belts too: they read as a 71-72 Hz tone |
| `a_NN_<verdict>.csv` | Belt A, about 71.7 Hz, in the order plucked. `a_04`, `a_08` read as too soft and `a_09` at 139 Hz, twice the tone, because the taps had taught the belt's tone as a toolhead line |
| `b_NN_<verdict>.csv` | Belt B, about 71.4 Hz. `b_14` is no pluck |

What it shows: on these short spans the belt's second line runs sharp of exactly twice the
tone (142.6-143.5 Hz for 71.2 Hz), so a partner line is searched for within 1% of the
frequency (`partner_reach_hz`), and the taps teach no line at the belt's tone.
**Checked against Chordata itself**: belt A 71.6 Hz (ours 71.7).

The every-band line at 236-262 Hz in each clip, the knocks included, is the V0's own; it
is not learned as a belt.

## Adding to this corpus

Do not hand-author CSVs. Run the app with `HELIX_BELT_CAPTURE_DIR` set (see
`docs/devel/ENVIRONMENT_VARIABLES.md`) - every resolved event, accepted or rejected, is
written in exactly this format and drops in with no conversion step.

What this corpus is missing, in priority order: a third kind of machine (a bed slinger or a
large CoreXY other than a Voron), a belt tensioned far from 71-86 Hz, and a fan with a line
inside the belt band (neither Voron's fans have one).

See `docs/devel/BELT_TUNER.md` § Validation status.
