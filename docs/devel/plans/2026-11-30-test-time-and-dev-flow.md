# Test time and development flow: what is left

Status: two infrastructure items are open.

Shipped: the test audit and the cuts that followed it, `make flake-hunt` (nightly), the fixed
`/tmp` path lint, the macOS job in its own workflow, and the test rules (`tests/CLAUDE.md`,
root `CLAUDE.md`).

## Open

1. **CI concurrency:** main's Build and esp32-build are grouped by ref, so a push replaces the
   pending run of the commit before it, and on a busy evening no Build finishes for hours. Group
   them by commit, as `release/*` is.
2. **Test time ledger:** land-gate keeps per-case durations from every sweep in
   `~/.local/state/helixscreen/test-durations.tsv`; `make test-time-report` prints the slowest
   cases, the growth since last week, and any non-`[slow]` case over 100 ms.

Not checked: whether the full sweep reached the audit's target of under 240 s on zeus.
