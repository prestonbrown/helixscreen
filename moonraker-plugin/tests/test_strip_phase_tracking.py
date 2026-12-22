# SPDX-License-Identifier: GPL-3.0-or-later
"""
Unit tests for strip_phase_tracking.py.

Run with: pytest tests/test_strip_phase_tracking.py -v
"""

import os
import re
import shutil
import stat
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).parent.parent))

import strip_phase_tracking as strip  # noqa: E402


BEGIN = "# <<< HELIX_TRACKING v2 >>>"
END = "# <<< /HELIX_TRACKING >>>"

VALID_BLOCK = f"    {BEGIN}\n    HELIX_PHASE_HOMING\n    {END}\n"
HEAD = "[gcode_macro PRINT_START]\ngcode:\n    G28\n"
INSTRUMENTED = HEAD + VALID_BLOCK
FIXTURES = Path(__file__).parent / "fixtures"


def write(path: Path, content: str):
    path.write_bytes(content.encode())


def read(path: Path) -> str:
    return path.read_bytes().decode()


# ============================================================================
# Matching contract (item 1)
# ============================================================================


@pytest.mark.parametrize("content, status", [
    pytest.param("[gcode_macro PRINT_START]\ngcode:\n    G28\n", 0, id="no_markers"),
    pytest.param(f"# See {BEGIN} and {END} in the docs\n" + HEAD, 0, id="comment_names_both"),
    pytest.param(HEAD + f"    {BEGIN}\n    HELIX_PHASE_HOMING\n", 2, id="unmatched_begin"),
    pytest.param(HEAD + f"    HELIX_PHASE_HOMING\n    {END}\n", 2, id="end_without_begin"),
    pytest.param(HEAD + f"    {BEGIN}\n" + VALID_BLOCK, 2, id="nested"),
    # Two BEGINs and two ENDs, but each block lost one of its pair.
    pytest.param(HEAD + f"    HELIX_PHASE_HOMING\n    {END}\n    QUAD_GANTRY_LEVEL\n"
                 f"    {BEGIN}\n    HELIX_PHASE_QGL\n", 2, id="balanced_hand_edit"),
    pytest.param("[printer]\nkinematics: corexy\n\n" + VALID_BLOCK
                 + "\n[extruder]\nstep_pin: PA1\n", 2, id="outside_a_gcode_body"),
    pytest.param(HEAD + f"    {BEGIN}\n    HELIX_PHASE_HOMING\n    G28\n    {END}\n", 2,
                 id="four_line_block"),
    pytest.param(HEAD + f"    {BEGIN}\n    G28\n    {END}\n", 2, id="not_a_signal_call"),
])
@pytest.mark.parametrize("flags", [[], ["--rename-hidden"]], ids=["strip", "rename"])
def test_a_broken_or_absent_block_leaves_the_file_alone(tmp_path, flags, content, status):
    cfg = tmp_path / "printer.cfg"
    write(cfg, content)

    assert strip.main(flags + [str(tmp_path)]) == status
    assert read(cfg) == content
    assert list(tmp_path.iterdir()) == [cfg]


@pytest.mark.parametrize("before, after", [
    pytest.param(f"# old marker was {BEGIN}\n" + INSTRUMENTED,
                 f"# old marker was {BEGIN}\n" + HEAD, id="comment_beside_a_block"),
    pytest.param(INSTRUMENTED.replace("\n", "\r\n") + "    M109\r\n",
                 HEAD.replace("\n", "\r\n") + "    M109\r\n", id="crlf"),
    pytest.param(INSTRUMENTED + "    M190 S{BED_TEMP}\n"
                 f"    {BEGIN}\n    HELIX_PHASE_HEATING_BED\n    {END}\n"
                 "      ; oddly indented comment\n\n    BED_MESH_CALIBRATE\n",
                 HEAD + "    M190 S{BED_TEMP}\n      ; oddly indented comment\n\n"
                 "    BED_MESH_CALIBRATE\n", id="two_blocks_rest_byte_identical"),
    # A block ending the file takes the newline before it along.
    pytest.param(INSTRUMENTED.rstrip("\n"), HEAD.rstrip("\n"), id="block_at_eof"),
    pytest.param(INSTRUMENTED.rstrip("\n").replace("\n", "\r\n"),
                 HEAD.rstrip("\n").replace("\n", "\r\n"), id="block_at_eof_crlf"),
    pytest.param(INSTRUMENTED + "    M109", HEAD + "    M109", id="no_final_newline"),
    pytest.param(HEAD + f"    {BEGIN}\n    _HELIX_READY\n    {END}\n", HEAD,
                 id="renamed_block"),
])
def test_the_strip_writes_exactly_this_and_a_second_run_nothing(tmp_path, before, after):
    cfg = tmp_path / "printer.cfg"
    write(cfg, before)

    for run in (1, 2):
        assert strip.main([str(tmp_path)]) == 0
        assert read(cfg) == after, f"run {run}"
        assert len(list(tmp_path.glob("*.bak.*"))) == 1, f"run {run}"


# ============================================================================
# File discovery (item 2)
# ============================================================================


class TestFileDiscovery:
    def test_links_are_followed_once_and_linked_directories_not_at_all(self, tmp_path):
        config = tmp_path / "config"
        outside = tmp_path / "outside"
        elsewhere = tmp_path / "elsewhere"
        for d in (config / "a", outside, elsewhere):
            d.mkdir(parents=True)
        linked_file = outside / "printer.cfg"
        nested = config / "a" / "real.cfg"
        behind_linked_dir = elsewhere / "other.cfg"
        for path in (linked_file, nested, behind_linked_dir):
            write(path, INSTRUMENTED)
        (config / "printer.cfg").symlink_to(linked_file)
        (config / "z_alias.cfg").symlink_to(linked_file)
        (config / "b.cfg").symlink_to(nested)
        (config / "linked").symlink_to(elsewhere)
        (config / "loop").symlink_to(config)

        # One entry per real file, under the path the pre-1.1 writer backed up
        # beside: the first in sorted glob order, a symlink's own path included.
        assert strip._discover_cfg_files(str(config)) == {
            str(linked_file.resolve()): str(config / "printer.cfg"),
            str(nested.resolve()): str(nested),
        }
        assert sorted(strip.find_cfg_files(str(config))) == sorted(
            [str(linked_file.resolve()), str(nested.resolve())])

        assert strip.main([str(config)]) == 0

        assert os.readlink(config / "printer.cfg") == str(linked_file)
        assert read(linked_file) == read(nested) == HEAD
        assert read(behind_linked_dir) == INSTRUMENTED
        assert len(list(outside.glob("*.bak.*"))) == 1
        assert len(list((config / "a").glob("*.bak.*"))) == 1

    def test_subfolders_are_edited_and_snapshots_and_backups_left_alone(self, tmp_path):
        edited = tmp_path / "macros" / "print_start.cfg"
        kept = [tmp_path / "printer-20260101_120000.cfg",
                tmp_path / "config_backups" / "macros.cfg"]
        for path in [edited] + kept:
            path.parent.mkdir(exist_ok=True)
            write(path, INSTRUMENTED)

        assert strip.main([str(tmp_path)]) == 0

        assert read(edited) == HEAD
        assert [read(p) for p in kept] == [INSTRUMENTED, INSTRUMENTED]
        assert [p.parent.name for p in tmp_path.rglob("*.bak.*")] == ["macros"]


# ============================================================================
# Safe writes (item 3)
# ============================================================================


class TestSafeWrites:
    @pytest.mark.parametrize("mode", [0o444, 0o600])
    def test_backup_and_target_keep_the_mode(self, tmp_path, mode):
        cfg = tmp_path / "printer.cfg"
        write(cfg, INSTRUMENTED)
        cfg.chmod(mode)

        try:
            assert strip.main([str(tmp_path)]) == 0
            [backup] = tmp_path.glob("*.bak.*")
            assert stat.S_IMODE(cfg.stat().st_mode) == mode
            assert stat.S_IMODE(backup.stat().st_mode) == mode
        finally:
            cfg.chmod(0o644)  # tmp_path cleanup needs write access

    @pytest.mark.parametrize("failing, backups", [
        ("read_only_directory", 0),
        ("fsync", 1),
        ("backup_truncated", 0),
        ("backup_raises_partway", 0),
        ("temp_write_corrupted", 1),
    ])
    def test_a_failed_step_leaves_the_config_as_it_was(
        self, tmp_path, monkeypatch, failing, backups
    ):
        cfg = tmp_path / "printer.cfg"
        write(cfg, INSTRUMENTED)
        inode_before = cfg.stat().st_ino
        real_copy2, real_fdopen, real_replace = shutil.copy2, os.fdopen, os.replace
        replaced = []

        def fail_fsync(fd):
            raise OSError("simulated disk-full during fsync")

        def truncating_copy2(src, dst):
            real_copy2(src, dst)
            Path(dst).write_bytes(b"short")

        def raising_copy2(src, dst):
            Path(dst).write_bytes(Path(src).read_bytes()[:5])
            raise OSError("simulated EFBIG partway through the backup")

        def corrupting_fdopen(fd, mode="r", *args, **kwargs):
            handle = real_fdopen(fd, mode, *args, **kwargs)
            if mode != "wb":
                return handle

            class Corrupting:
                def __getattr__(self, name):
                    return getattr(handle, name)

                def write(self, data):
                    return handle.write(data + b"\x00")

                def __enter__(self):
                    return self

                def __exit__(self, *exc_info):
                    handle.close()

            return Corrupting()

        monkeypatch.setattr(os, "replace",
                            lambda src, dst: (replaced.append(dst), real_replace(src, dst)))
        if failing == "read_only_directory":
            tmp_path.chmod(0o555)
        elif failing == "fsync":
            monkeypatch.setattr(os, "fsync", fail_fsync)
        elif failing == "backup_truncated":
            monkeypatch.setattr(shutil, "copy2", truncating_copy2)
        elif failing == "backup_raises_partway":
            monkeypatch.setattr(shutil, "copy2", raising_copy2)
        else:
            monkeypatch.setattr(os, "fdopen", corrupting_fdopen)

        try:
            result = strip.main([str(tmp_path)])
        finally:
            tmp_path.chmod(0o755)
            monkeypatch.undo()

        assert result == 1
        # Nothing unverified ever replaced printer.cfg, even for an instant.
        assert replaced == []
        assert cfg.stat().st_ino == inode_before
        assert read(cfg) == INSTRUMENTED
        assert [read(p) for p in tmp_path.glob("*.bak.*")] == [INSTRUMENTED] * backups
        assert not list(tmp_path.glob(".helix-tracking-strip-*"))

    def test_a_post_write_verification_mismatch_restores_from_backup(self, tmp_path, monkeypatch):
        cfg = tmp_path / "printer.cfg"
        original = "[gcode_macro PRINT_START]\ngcode:\n    G28\n" + VALID_BLOCK
        write(cfg, original)

        real_replace = os.replace
        calls = []

        def corrupting_replace(src, dst):
            # Simulate the replace landing, but the destination's bytes not
            # matching what was verified in the temp file (e.g. another
            # process wrote in between). Only the strip's own write - not
            # its later restore-from-backup, also an os.replace - should be
            # corrupted, or the restore could never succeed either.
            calls.append((src, dst))
            if ".helix-tracking-strip-" in str(src):
                with open(src, "ab") as f:
                    f.write(b"CORRUPT")
            real_replace(src, dst)

        monkeypatch.setattr(os, "replace", corrupting_replace)
        try:
            result = strip.main([str(tmp_path)])
        finally:
            monkeypatch.setattr(os, "replace", real_replace)

        assert result == 1
        assert len(calls) == 2  # the write, then the restore
        assert read(cfg) == original  # restored from the verified backup

    def test_a_corrupted_backup_is_refused_and_removed(self, tmp_path, monkeypatch):
        cfg = tmp_path / "printer.cfg"
        original = "[gcode_macro PRINT_START]\ngcode:\n    G28\n" + VALID_BLOCK
        write(cfg, original)

        real_copy2 = shutil.copy2

        def truncating_copy2(src, dst):
            real_copy2(src, dst)
            with open(dst, "wb") as f:
                f.write(b"short")

        monkeypatch.setattr(shutil, "copy2", truncating_copy2)
        result = strip.main([str(tmp_path)])

        assert result == 1
        assert read(cfg) == original  # the edit never happened
        assert not list(tmp_path.glob("*.bak.*"))  # the bad backup was removed

    def test_a_backup_raising_partway_leaves_no_partial_file(self, tmp_path, monkeypatch):
        # Distinct from the truncated-but-successful copy above: copy2 here
        # writes part of the file and then raises (an EFBIG-shaped failure),
        # instead of returning normally with short content.
        cfg = tmp_path / "printer.cfg"
        original = "[gcode_macro PRINT_START]\ngcode:\n    G28\n" + VALID_BLOCK
        write(cfg, original)

        def raising_copy2(src, dst):
            with open(src, "rb") as f:
                partial = f.read()[:5]
            with open(dst, "wb") as f:
                f.write(partial)
            raise OSError("simulated EFBIG partway through the backup")

        monkeypatch.setattr(shutil, "copy2", raising_copy2)
        result = strip.main([str(tmp_path)])

        assert result == 1
        assert read(cfg) == original
        assert not list(tmp_path.glob("*.bak.*"))

    def test_a_corrupted_temp_write_is_caught_before_touching_the_real_file(self, tmp_path, monkeypatch):
        cfg = tmp_path / "printer.cfg"
        original = "[gcode_macro PRINT_START]\ngcode:\n    G28\n" + VALID_BLOCK
        write(cfg, original)
        inode_before = cfg.stat().st_ino

        real_fdopen = os.fdopen

        class CorruptingFile:
            def __init__(self, fd):
                self._f = real_fdopen(fd, "wb")

            def write(self, data):
                return self._f.write(data + b"\x00")

            def flush(self):
                return self._f.flush()

            def fileno(self):
                return self._f.fileno()

            def __enter__(self):
                return self

            def __exit__(self, *exc_info):
                self._f.close()

        def fake_fdopen(fd, mode="r", *args, **kwargs):
            if mode == "wb":
                return CorruptingFile(fd)
            return real_fdopen(fd, mode, *args, **kwargs)

        real_replace = os.replace
        replace_calls = []

        def spying_replace(src, dst):
            replace_calls.append((src, dst))
            return real_replace(src, dst)

        monkeypatch.setattr(os, "fdopen", fake_fdopen)
        monkeypatch.setattr(os, "replace", spying_replace)
        result = strip.main([str(tmp_path)])

        assert result == 1
        # The corrupted temp file must never reach printer.cfg at all - not
        # get replaced in and then restored, which would also leave the
        # bytes matching but would have replaced a live config file with
        # unverified content, if only for an instant.
        assert replace_calls == []
        assert cfg.stat().st_ino == inode_before
        assert read(cfg) == original
        assert not list(tmp_path.glob(".helix-tracking-strip-*"))

    def test_a_file_changed_between_read_and_write_is_skipped_not_overwritten(self, tmp_path):
        cfg = tmp_path / "printer.cfg"
        original_text = "[gcode_macro PRINT_START]\ngcode:\n    G28\n" + VALID_BLOCK
        write(cfg, original_text)
        original_bytes = cfg.read_bytes()

        # Simulate a concurrent save (a Mainsail edit, or Klipper's own
        # SAVE_CONFIG) landing after the strip decision was computed.
        edited_bytes = original_bytes + b"\n; a concurrent edit\n"
        cfg.write_bytes(edited_bytes)

        with pytest.raises(strip.StripConcurrentChangeError):
            strip.safe_replace_file(str(cfg), b"whatever the stale decision computed", original_bytes)

        assert cfg.read_bytes() == edited_bytes  # the concurrent edit survives
        assert not list(tmp_path.glob("*.bak.*"))

    def test_a_concurrent_edit_landing_just_before_the_replace_is_caught(self, tmp_path, monkeypatch):
        # Distinct from the test above: that one lands the race before the
        # backup is even made. This one lets the backup and the verified
        # temp write both complete normally, then lands the edit in the
        # narrow window safe_replace_file's own pre-replace re-check exists
        # for - os.chmod runs right before that re-check, so injecting the
        # write there lands it as late as a monkeypatch can.
        cfg = tmp_path / "printer.cfg"
        original_text = "[gcode_macro PRINT_START]\ngcode:\n    G28\n" + VALID_BLOCK
        write(cfg, original_text)
        original_bytes = cfg.read_bytes()

        real_chmod = os.chmod
        concurrent_edit = original_bytes + b"\n; a concurrent edit landing late\n"

        def chmod_then_race(path, mode, *args, **kwargs):
            if ".helix-tracking-strip-" in str(path):
                cfg.write_bytes(concurrent_edit)
            return real_chmod(path, mode, *args, **kwargs)

        monkeypatch.setattr(os, "chmod", chmod_then_race)

        result = strip.process_file(str(cfg))

        assert result["status"] == "skipped"
        assert "changed" in result["reason"]
        assert cfg.read_bytes() == concurrent_edit  # the concurrent edit survives
        assert len(list(tmp_path.glob("*.bak.*"))) == 1  # made before the race, kept intact

# ============================================================================
# Output contract (item 4)
# ============================================================================


class TestOutputContract:
    def test_summary_counts_edited_skipped_and_failed(self, tmp_path, capsys):
        clean = tmp_path / "clean.cfg"
        write(clean, "[printer]\nkinematics: corexy\n")

        edited = tmp_path / "edited.cfg"
        write(edited, "[gcode_macro PRINT_START]\ngcode:\n    G28\n" + VALID_BLOCK)

        anomaly = tmp_path / "anomaly.cfg"
        write(
            anomaly,
            f"[gcode_macro PRINT_START]\ngcode:\n    G28\n    {BEGIN}\n    HELIX_PHASE_HOMING\n",
        )

        result = strip.main([str(tmp_path)])
        out = capsys.readouterr().out

        assert result == strip.EXIT_NEEDS_ATTENTION
        assert "edited 1, skipped 1, failed 0" in out
        assert str(edited) in out
        assert str(anomaly) in out
        assert "Klipper restart" in out

    def test_missing_config_dir_is_not_a_failure(self, tmp_path):
        assert strip.main([str(tmp_path / "does-not-exist")]) == 0

# ============================================================================
# What the pre-1.1 writers left in printer.cfg
# ============================================================================
#
# fixtures/pre_1_1_*_instrumented.cfg are those writers' own output. The
# current one's *_stripped.cfg is its own disable output. The legacy one
# (pre-#1268) indented the body deeper on each write and, at a blank line,
# duplicated the tail after it: the strip removes the blocks and nothing else.


@pytest.mark.parametrize("writer", ["current", "legacy"])
def test_strips_what_an_old_writer_left(tmp_path, writer):
    cfg = tmp_path / "printer.cfg"
    cfg.write_bytes((FIXTURES / f"pre_1_1_{writer}_instrumented.cfg").read_bytes())

    assert strip.main([str(tmp_path)]) == 0

    assert cfg.read_bytes() == (FIXTURES / f"pre_1_1_{writer}_stripped.cfg").read_bytes()


# ============================================================================
# Rename to the hidden signal names (#2006)
# ============================================================================

_SIGNALS = {
    "_HELIX_PHASE_HOMING", "_HELIX_PHASE_QGL", "_HELIX_PHASE_BED_MESH",
    "_HELIX_PHASE_HEATING_NOZZLE", "_HELIX_PHASE_CLEANING", "_HELIX_READY",
}


def _instrumented_by_the_old_writer(config_dir):
    cfg = config_dir / "printer.cfg"
    cfg.write_bytes((FIXTURES / "pre_1_1_current_instrumented.cfg").read_bytes())
    return cfg


def _underscored_calls(text):
    return re.sub(r"(?m)^([ \t]*)(HELIX_PHASE_[A-Z_]+|HELIX_READY)([ \t]*)$", r"\1_\2\3", text)


class TestRenameHidden:
    def test_dry_run_then_rename_then_nothing_left(self, tmp_path, capsys):
        cfg = _instrumented_by_the_old_writer(tmp_path)
        instrumented = read(cfg)
        plan = "would rename 6 call(s) in 1 file(s): printer.cfg (6)"

        report = strip.run_tree(str(tmp_path), mode="rename", dry_run=True)
        assert [r["path"] for r in report.would_edit] == [str(cfg.resolve())]
        assert report.edited == []
        assert report.names_needed() == _SIGNALS
        assert report.exit_status() == strip.EXIT_OK
        assert report.summary_line("would rename") == plan
        assert strip.main(["--rename-hidden", "--dry-run", str(tmp_path)]) == strip.EXIT_OK
        assert plan in capsys.readouterr().out
        assert read(cfg) == instrumented
        assert not list(tmp_path.glob("*.bak.*"))

        assert strip.main(["--rename-hidden", str(tmp_path)]) == strip.EXIT_OK
        out = capsys.readouterr().out
        assert "renamed 6 signal call(s) in" in out
        assert "next Klipper restart" in out
        assert read(cfg) == _underscored_calls(instrumented) != instrumented
        [backup] = tmp_path.glob("printer.cfg.bak.*")
        assert read(backup) == instrumented

        report = strip.run_tree(str(tmp_path), mode="rename")
        assert report.edited == report.skipped == report.failed == []
        assert list(tmp_path.glob("printer.cfg.bak.*")) == [backup]
        assert strip.run_tree(str(tmp_path / "absent"), mode="rename").exit_status() == 0

    def test_rename_keeps_crlf_and_tab_indentation_byte_exact(self):
        original = (
            "[gcode_macro PRINT_START]\r\n"
            "gcode:\r\n"
            "\tG28\r\n"
            f"\t{BEGIN}\r\n"
            "\tHELIX_PHASE_HOMING \r\n"
            f"\t{END}\r\n"
            "\tM109 S{EXTRUDER_TEMP}"
        ).encode()

        result = strip.compute_renamed_content(original)

        assert result.status == "renamed"
        assert result.new_bytes == original.replace(
            b"\tHELIX_PHASE_HOMING \r\n", b"\t_HELIX_PHASE_HOMING \r\n"
        )

    def test_a_second_rename_finds_its_own_output_clean_and_writes_no_backup(self, tmp_path):
        cfg = _instrumented_by_the_old_writer(tmp_path)

        first = strip.process_file(str(cfg), mode="rename")
        assert first["status"] == "edited"
        after_first = cfg.read_bytes()
        backups = list(tmp_path.glob("printer.cfg.bak.*"))
        assert len(backups) == 1

        assert strip.compute_renamed_content(after_first).status == "clean"
        second = strip.process_file(str(cfg), mode="rename")
        assert second["status"] == "clean"
        assert cfg.read_bytes() == after_first
        assert list(tmp_path.glob("printer.cfg.bak.*")) == backups

    @pytest.mark.parametrize("content", [
        f"[gcode_macro PRINT_START]\ngcode:\n    G28\n    {BEGIN}\n    HELIX_PHASE_HOMING\n",
        f"[gcode_macro PRINT_START]\ngcode:\n    G28\n    HELIX_PHASE_HOMING\n    {END}\n",
        f"[gcode_macro PRINT_START]\ngcode:\n    {BEGIN}\n    {BEGIN}\n    HELIX_PHASE_HOMING\n    {END}\n",
        f"[gcode_macro PRINT_START]\ngcode:\n    {BEGIN}\n    G28\n    {END}\n",
        "[printer]\nkinematics: corexy\n\n" + VALID_BLOCK + "\n[extruder]\nstep_pin: PA1\n",
        f"[gcode_macro PRINT_START]\ngcode:\n    {BEGIN}\n    HELIX_PHASE_HOMING\n    G28\n    {END}\n",
    ], ids=["unmatched_begin", "end_without_begin", "nested", "not_a_signal_call",
            "outside_a_gcode_body", "four_line_block"])
    def test_every_anomaly_is_left_byte_for_byte_alone(self, tmp_path, content):
        cfg = tmp_path / "printer.cfg"
        write(cfg, content)

        assert strip.compute_renamed_content(content.encode()).status == "anomaly"
        result = strip.process_file(str(cfg), mode="rename")

        assert result["status"] == "skipped"
        assert read(cfg) == content
        assert not list(tmp_path.glob("*.bak.*"))

    def test_strip_removes_a_renamed_block(self, tmp_path):
        cfg = tmp_path / "printer.cfg"
        write(cfg, "[gcode_macro PRINT_START]\ngcode:\n    G28\n"
                   f"    {BEGIN}\n    _HELIX_READY\n    {END}\n")

        assert strip.main([str(tmp_path)]) == strip.EXIT_OK

        assert read(cfg) == "[gcode_macro PRINT_START]\ngcode:\n    G28\n"

    def test_a_mix_of_renamed_and_visible_blocks_renames_only_the_visible(self):
        original = (
            "[gcode_macro PRINT_START]\ngcode:\n"
            f"    {BEGIN}\n    _HELIX_PHASE_HOMING\n    {END}\n"
            f"    {BEGIN}\n    HELIX_READY\n    {END}\n"
        ).encode()

        result = strip.compute_renamed_content(original)

        assert result.status == "renamed"
        assert result.blocks == 1
        assert result.names == {"_HELIX_READY"}

    def test_process_file_skips_a_rename_calling_names_outside_the_allowed_set(self, tmp_path):
        cfg = _instrumented_by_the_old_writer(tmp_path)
        before = cfg.read_bytes()

        result = strip.process_file(str(cfg), mode="rename", allowed_names={"_HELIX_READY"})

        assert result["status"] == "skipped"
        assert "_HELIX_PHASE_HOMING" in result["reason"]
        assert cfg.read_bytes() == before
        assert not list(tmp_path.glob("printer.cfg.bak.*"))
