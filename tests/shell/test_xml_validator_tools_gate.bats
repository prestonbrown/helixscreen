#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Meta-tests for the qc_xml_tools gate, scripts/qc/xml_tools.sh.

setup() {
    load helpers
    cd "$BATS_TEST_DIRNAME/../.." || return 1
}

@test "tool-build gate is registered in QC_ALL and QC_SERIAL, and builds the attribute validator" {
    grep -q 'QC_ALL=.*qc_xml_tools' scripts/quality-checks.sh
    grep -q '^QC_SERIAL="qc_xml_tools ' scripts/quality-checks.sh
    run bash -c "sed -n '/^qc_xml_tools() {/,/^}/p' scripts/qc/xml_tools.sh"
    contains "validate-xml-attrs" "$output"
}
