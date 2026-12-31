# Testing after the 1.2 refactors: loose ends

Status: the testing phases reported and their follow-ups are closed. Hardware checks are listed
on #2043. The items below have no issue.

- Sensor names stay English under Settings > Sensors unless Preston rules otherwise.
- Flakes to confirm: the printer-switch case in `test_remap_restore_confirmation.cpp`, and
  `[printer_manager]` failing when run after `[probe]`.
- Candidate instrumentation, each needing a real question it answers: a telemetry field for
  overlay reopen time (only if devices show a real range), and a firmware link in the landing
  gate (syntax checks alone missed a link failure once).
