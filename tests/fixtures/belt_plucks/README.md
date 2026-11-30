# Belt pluck fixtures

Raw accelerometer captures the belt-tuner unit tests run against.

## ⚠ Provenance - read before trusting a threshold these pin

**The top-level files come from one printer, on one evening.** A 300mm Voron 2.4 (CB1,
192.168.1.112), 2026-08-09, two belts, ADXL345 on the toolhead. `voron_2026_11_30/` is a
second session on the same machine; between them: **one machine, two sessions, two belts.**

Every gate constant in `include/pluck_detector.h`, `include/pluck_aggregator.h` and
`include/pitch_estimator.h` was measured against this material, and the algorithm was
then tuned against it. **That is circular**, and it has not been broken yet. A green test
run here means "still consistent with 2026-08-09", not "correct".

The `60 real captures` cited in `pluck_detector.h` is the *same session's* full pluck
count, which lives in that session's scratchpad and was never committed. It is not 60
independent conditions.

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
| `a_pluck_{1..6}.csv` | Belt A (rear-left motor). **Checked by microphone**: a phone recording of the same plucks rings longest at 78 Hz; the engine reads 79.2 |
| `b_pluck_{1..6}.csv` | Belt B (rear-right motor), about 81.4 Hz, not checked by microphone. Pluck 6 is a deliberately weak one |
| `tap_{1..4}.csv` | A knuckle tap on the toolhead body: the toolhead's own lines, no belt |
| `knock_{1..4}.csv` | A knock on the frame, a door or the bench: no belt |

A phone tuner app (Gates Carbon Drive) read these belts at 58 and 62 Hz: it took the
loudest low line, a 61 Hz frame line that decays twice as fast as the belt.

## Adding to this corpus

Do not hand-author CSVs. Run the app with `HELIX_BELT_CAPTURE_DIR` set (see
`docs/devel/ENVIRONMENT_VARIABLES.md`) - every resolved event, accepted or rejected, is
written in exactly this format and drops in with no conversion step.

What this corpus is missing, in priority order: any second machine, a belt tensioned far
from 79-86 Hz, and a fan with a line inside the belt band (this Voron's fans have none).

See `docs/devel/BELT_TUNER.md` § Validation status.
