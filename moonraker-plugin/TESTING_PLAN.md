# helix_print Testing and Integration Plan

## Overview

This document outlines the testing strategy for the helix_print Moonraker plugin and its integration with HelixScreen.

---

## 1. Unit Tests

### 1.1 C++ Unit Tests (`tests/unit/test_helix_print_api.cpp`)

They cover the app's side of the plugin API: path and input validation, which plugin replies fall
back to `printer.print.start`, and the plugin overview rows.

```bash
make t F='HelixPrint*'
```

### 1.2 Python Unit Tests (`moonraker-plugin/tests/`)

One file per plugin module (`test_helix_print.py`, `test_helix_plr.py`, ...). `test_helix_print.py`
covers loading and config, the endpoints, the temp file and link, the start, and the history
filename patch.

```bash
pip install pytest pytest-asyncio
pytest moonraker-plugin/tests/ -v
```

---

## 2. Integration Tests

### 2.1 Mock Integration (HelixScreen)

Test the full flow using HelixScreen's mock Moonraker client:

```bash
export HELIX_SOCK=/tmp/helix-plugin-test.sock HELIX_CONFIG_DIR=/tmp/helix-config-plugin-test
mkdir -p "$HELIX_CONFIG_DIR"
./build/bin/helix-screen --test -vv --remote-socket "$HELIX_SOCK" &
./build/bin/helix-screen ctl -s "$HELIX_SOCK" navigate print-select
```

The mock reports no plugin unless `HELIX_MOCK_HELIX_PLUGIN=1` is set. See
[HELIXCTL.md](../docs/devel/HELIXCTL.md) for `ctl`.

**Manual Test Steps:**
1. Navigate to print-select panel
2. Select a G-code file with bed leveling
3. Turn off the bed mesh option in the pre-print options
4. Click "Print"
5. **Expected**: the print starts through the standard Moonraker flow, without the plugin
6. **Verify**: Print starts, thumbnail shows correctly

### 2.2 Full Integration (Real Moonraker)

**Prerequisites:**
- A Moonraker instance
- helix_print plugin installed

**Setup:**
```bash
# On the Moonraker host, from a copy of moonraker-plugin/.
# --auto links the plugin, adds [helix_print] to moonraker.conf and restarts Moonraker.
./install.sh --auto
```

**Test Steps:**

| # | Test | Command / Action | Expected Result |
|---|------|------------------|-----------------|
| 1 | Plugin Detection | `curl http://moonraker:7125/server/helix/status` | JSON with `enabled: true` |
| 2 | Plugin in HelixScreen | Start HelixScreen, check logs | "helix_print plugin '<version>' detected" |
| 3 | Modified Print | Select file, disable bed leveling, print | Print starts with symlink path |
| 4 | Klipper print_stats | Query `printer.print_stats` during print | filename = `.helix_print/full/original.gcode` |
| 5 | History Entry | After print, check history | filename = `original.gcode` (patched) |
| 6 | Symlink Cleanup | After print completes | Link removed |
| 7 | Temp Cleanup | Wait cleanup_delay | Temp file deleted |

---

## 3. Test Environments

### 3.1 Local Development (macOS)

```
HelixScreen (SDL) ──mock──> MoonrakerClientMock
```
- Tests UI flow and fallback path
- No real Moonraker needed
- Fast iteration

### 3.2 Real Pi Environment

```
HelixScreen (Pi) ──websocket──> Moonraker (same Pi or remote)
                                      │
                               helix_print plugin
                                      │
                                    Klipper
```

**Deploy steps:**
```bash
# From dev machine:
make remote-pi           # Build on build server
make deploy-pi           # Deploy to Pi

# On the Pi: install the plugin from Advanced > Install HelixPrint Plugin,
# or run ./install.sh --auto from a copy of moonraker-plugin/
```

---

## 4. Test Matrix

| Scenario | Mock | Real Pi |
|----------|------|---------|
| Plugin not installed (fallback) | ✅ | ✅ |
| Plugin installed, enabled | ❌ | ✅ |
| Plugin installed, disabled | ❌ | ✅ |
| Unmodified print (direct) | ✅ | ✅ |
| Modified print (plugin) | ❌ | ✅ |
| Modified print (fallback) | ✅ | ✅ |
| Print cancellation | ❌ | ✅ |
| History patching | ❌ | ✅ |
| Symlink cleanup | ❌ | ✅ |
| Temp file cleanup | ❌ | ✅ |
| Concurrent prints | ❌ | ✅ |
| Moonraker restart | ❌ | ✅ |

---

## 5. Regression Tests

After each change, verify:

1. **Fallback still works**: Uninstall plugin, start modified print
2. **Direct print works**: Print unmodified file (no checkboxes unchecked)
3. **Plugin detection**: Check logs on startup
4. **No breaking changes**: Run full test suite

---

## 6. Manual QA Checklist

### Pre-Release Checklist

- [ ] Unit tests pass (C++ and Python)
- [ ] Fallback flow works without plugin
- [ ] Plugin installs correctly
- [ ] Plugin enables/disables correctly
- [ ] Modified print works via plugin
- [ ] `print_stats.filename` shows symlink path during print
- [ ] History shows original filename after print
- [ ] Thumbnails load correctly
- [ ] Symlink deleted after print
- [ ] Temp file deleted after delay
- [ ] Multiple consecutive prints work
- [ ] Moonraker restart doesn't break in-progress state
- [ ] Error handling shows user-friendly messages

---

## 7. Known Limitations

1. **Symlink filesystem**: Requires POSIX-compliant filesystem
2. **History patching**: Depends on Moonraker history API (may need adjustment)
3. **Same file**: the link is named after the original, so starting it again replaces the link
4. **Cleanup on crash**: a print cut off by a crash can leave its copy and link; the plugin releases them at the next Klipper ready

---

## 8. Performance Benchmarks

| Operation | Target | Notes |
|-----------|--------|-------|
| Plugin detection | <100ms | Async, non-blocking |
| start_modified_print | <500ms | Includes file write + symlink |
| History patching | <100ms | On print completion |
| Symlink cleanup | <10ms | Immediate on completion |

---

## 9. Security Considerations

- [x] Path traversal validation in C++ client
- [x] Path validation in Python plugin (uses existing file)
- [ ] Consider rate limiting for print_modified endpoint
- [ ] Audit temp file permissions (should be readable by Klipper)
