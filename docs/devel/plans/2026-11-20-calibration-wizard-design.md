# Calibration: heater wattage pre-fill

Status: one item is open. The rest is built (`docs/devel/CALIBRATION.md`).

**Pre-fill the MPC power prompt from the printer database.** `printer_database.json` carries a
sourced `heater_power` for some hotends, and nothing reads it. The rule for reading it: only a
`high` confidence value pre-fills; anything else shows as a suggestion beside the "check the
cartridge label" guidance.

- No stock vendor Klipper config sets `heater_power`, so the database is the only source.
- Beds: several AC beds use one fixed element, so power depends on mains voltage (Elegoo
  Centauri Carbon: 1000 W at 220 V, 250 W at 110 V; Sovol Zero likewise). A bed value, when
  added, carries per-voltage figures.
