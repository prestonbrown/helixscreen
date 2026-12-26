#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A printer's CPU or memory budget in config/perf_budgets.json rises only in a batch where
some commit says `Perf-ceiling: approved by Preston, <reason>` (prestonbrown/helixscreen#2464).
The rule is growth_gate's; this reads the JSON into its "<row> <number>" form."""
import json
import sys

import growth_gate as gg

BUDGETS = "config/perf_budgets.json"


def budget_rows(text: str, name: str) -> dict[str, int]:
    """Every budget of every device; {} for a file that is not there."""
    if not text:
        return {}
    try:
        devices = json.loads(text)["devices"]
    except (ValueError, KeyError) as e:
        raise gg.CannotMeasure(f"{name}: {e}") from e
    rows = {}
    for device in devices:
        budgets = {k: v for k, v in device.items() if k.endswith("_budget_pct")}
        budgets.update({f"mem_budget_kb.{k}": v for k, v in device.get("mem_budget_kb", {}).items()})
        rows.update({f"{device['name']} {k}": v for k, v in budgets.items()})
    return rows


def main() -> int:
    gg.parse_limits = budget_rows
    try:
        return 1 if gg.Judge(BUDGETS, ("Perf",)).failed else 0
    except gg.CannotMeasure as e:
        print(f"✗ {e}")
        return 2


if __name__ == "__main__":
    sys.exit(main())
