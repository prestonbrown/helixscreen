# shellcheck shell=bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Sourced by scripts/quality-checks.sh, which owns the run state this reads
# (STAGED_ONLY, AUTO_FIX, FILES, QC_TMP, ...) and reads the QC_TRIGGER_<gate>
# assignment through qc_trigger_re.
# shellcheck disable=SC2034,SC2154

# The app's scrub rules are generated from the crash worker's
qc_scrub_rules() {
  echo "🔏 Checking the public scrub rules..."
  python3 scripts/gen_scrub_rules.py --check
}

QC_TRIGGER_qc_scrub_rules='^server/crash-worker/src/public-scrub-rules\.json$|^include/system/public_scrub_rules\.h$|^scripts/gen_scrub_rules\.py$'
