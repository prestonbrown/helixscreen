#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Duplicate keys in translations/*.yml.

load helpers

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    PY=".venv/bin/python"
    [ -x "$PY" ] || skip "translations venv not set up (run 'make venv-setup')"
    FIX="$BATS_TEST_TMPDIR"
}

# A locale file shaped like the real ones, with the duplicate this gate exists for.
write_dup_fixture() {
    cat > "$FIX/dup.yml" <<'YAML'
locale: ja
translations:
  Alpha: あるふぁ
  Print cancelled: 印刷がキャンセルされました
  Print cancelled: ''
  Zulu: ずーるー
YAML
}

@test "the locale lint names a file that defines a key twice and fails on no locales" {
    # lint_translation_duplicate_keys (scripts/code_lint.sh) is the verdict over
    # the real translations/, run by qc_code_lint; here it reads a fixture root.
    . scripts/code_lint.sh
    mkdir -p "$FIX/root/translations"
    ln -s "$PWD/scripts" "$FIX/root/scripts"
    write_dup_fixture
    cd "$FIX/root" || return 1
    run lint_translation_duplicate_keys
    [ "$status" -eq 1 ]
    contains "no translations/*.yml" "$output"

    cp "$FIX/dup.yml" translations/ja.yml
    run lint_translation_duplicate_keys
    [ "$status" -eq 1 ]
    contains "ja.yml" "$output"
}

@test "every locale carries the same key set" {
    # A duplicate is one way a locale silently loses a key; a bare count mismatch
    # is the general form, and it is cheap to check while the files are open.
    run $PY -c "
import sys, pathlib
sys.path.insert(0, 'scripts')
from translations.yaml_manager import load_yaml_file
sizes = {}
for f in sorted(pathlib.Path('translations').glob('*.yml')):
    sizes[f.name] = len(load_yaml_file(f)['translations'])
print('MISMATCH' if len(set(sizes.values())) != 1 else 'UNIFORM', sizes)
"
    [ "$status" -eq 0 ]
    [[ "$output" == UNIFORM* ]]
}

backend_preamble() {
    cat <<PRE
import sys, pathlib
mode = '$1'
if mode == 'pure':
    class Block:
        def find_spec(self, name, path=None, target=None):
            if name.split('.')[0] == 'ruamel':
                raise ImportError('blocked for test')
            return None
    sys.meta_path.insert(0, Block())
sys.path.insert(0, 'scripts')
from translations import yaml_manager as ym
if mode not in ('fast', 'canonical'):
    ym.FAST_YAML_AVAILABLE = False
if mode == 'fast' and not ym.FAST_YAML_AVAILABLE:
    print('SKIP'); raise SystemExit(0)
if mode == 'ruamel' and not ym.RUAMEL_AVAILABLE:
    print('SKIP'); raise SystemExit(0)
if mode == 'pure':
    assert ym.RUAMEL_AVAILABLE is False, 'blocker failed; still on the ruamel path'
load = ym.load_yaml_file if mode == 'canonical' else ym.load_yaml_file_readonly
PRE
}

@test "every YAML backend rejects a duplicate, naming the key and the line" {
    write_dup_fixture
    for mode in fast ruamel pure canonical; do
        run $PY -c "$(backend_preamble "$mode")
try:
    load(pathlib.Path('$FIX/dup.yml'))
    print('LOADED')
except ym.DuplicateTranslationKey as e:
    print('REJECTED', e)
"
        [ "$status" -eq 0 ]
        if [[ "$output" == SKIP* ]]; then continue; fi
        [[ "$output" == REJECTED* ]] || fail "loader did not reject the file: $output"
        contains "Print cancelled" "$output"
        [[ "$output" == *"line 5"* ]]
    done
}
