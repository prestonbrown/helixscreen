#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The daily telemetry run on the machine that holds the mirror: deletion requests,
# then the monthly totals. A dry run unless --apply, and a dry run writes no totals.
#
#   HELIX_TELEMETRY_TOTALS_DIR=DIR scripts/telemetry-daily.sh [--apply]
#
# The admin key comes from HELIX_TELEMETRY_ADMIN_KEY or .env.telemetry.
# Exit: the deletion job's code (0 done, 3 requests left pending), else a failure.

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PENDING=3 # telemetry-deletions.py: the mirror is whole, some request is not done

APPLY=()
case "${1:-}" in
    "") ;;
    --apply) APPLY=(--apply) ;;
    *) echo "usage: telemetry-daily.sh [--apply]" >&2; exit 1 ;;
esac
TOTALS="${HELIX_TELEMETRY_TOTALS_DIR:?set it to the folder for the monthly totals}"

if [[ -f "$ROOT/.env.telemetry" && -z "${HELIX_TELEMETRY_ADMIN_KEY:-}" ]]; then
    set -a
    # shellcheck source=/dev/null
    source "$ROOT/.env.telemetry"
    set +a
fi

# The job trims a month's files only when that month's totals are already final,
# so the trim relies on totals an earlier run wrote: it comes before them here.
status=0
python3 "$ROOT/scripts/telemetry-deletions.py" --trim-totals "$TOTALS" ${APPLY[@]+"${APPLY[@]}"} || status=$?
# Any other code means the mirror may be short of files, and a month totalled from
# it would be locked that way.
if [[ $status -ne 0 && $status -ne $PENDING ]]; then
    echo "telemetry-daily: the deletion job failed ($status); no totals written" >&2
    exit "$status"
fi

if [[ ${#APPLY[@]} -gt 0 ]]; then
    python3 "$ROOT/scripts/telemetry-totals.py" --out "$TOTALS"
else
    echo "telemetry-daily: dry run, no totals written"
fi
exit "$status"
