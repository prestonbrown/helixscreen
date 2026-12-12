#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# scripts/debug-bundle.sh --pretty renders kernel OOM reports, per-order free
# lists (both Mem-Info and /proc/buddyinfo), top RSS processes, and
# /proc/pagetypeinfo (including the "skipped: printing" marker), while leaving
# older bundles without those keys quiet.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers

    export FAKE_ROOT="$BATS_TEST_TMPDIR/repo"
    mkdir -p "$FAKE_ROOT/scripts"
    cp "$WORKTREE_ROOT/scripts/debug-bundle.sh" "$FAKE_ROOT/scripts/"
    git -C "$FAKE_ROOT" init -q
    git -C "$FAKE_ROOT" -c user.email=t@t -c user.name=t commit -q --allow-empty -m base

    export HELIX_ADMIN_KEY=test
    export BUNDLE_FIXTURE="$BATS_TEST_TMPDIR/bundle.json"
    mkdir -p "$BATS_TEST_TMPDIR/bin"
    cat > "$BATS_TEST_TMPDIR/bin/curl" <<'STUB'
#!/bin/sh
while [ $# -gt 0 ]; do
    case "$1" in
        -o) cp "$BUNDLE_FIXTURE" "$2"; shift 2 ;;
        *) shift ;;
    esac
done
printf 200
STUB
    chmod +x "$BATS_TEST_TMPDIR/bin/curl"
    export PATH="$BATS_TEST_TMPDIR/bin:$PATH"
}

@test "debug-bundle pretty: renders OOM report order-N fragmentation, call trace, top RSS and buddyinfo" {
    cat > "$BUNDLE_FIXTURE" <<'JSON'
{
  "version": "1.2.0",
  "timestamp": "2026-12-03T12:00:00Z",
  "printer": {"model": "Snapmaker U1"},
  "system": {
    "platform": "u1",
    "cpu_cores": 4,
    "total_ram_mb": 1024,
    "uptime_seconds": 7200,
    "buddyinfo": "Node 0, zone   Normal    100    50    10     0     0     0     0     0     0     0     0\n",
    "pagetypeinfo": "skipped: printing"
  },
  "settings": {},
  "kernel_log": {
    "source": "dmesg",
    "uptime_s": 7200.0,
    "matched": 3,
    "truncated": false,
    "reports_matched": 4,
    "reports_truncated": true,
    "lines": [
      "[ 7100.000000] kworker/u17:5 invoked oom-killer: gfp_mask=0x100cca(GFP_KERNEL|__GFP_COMP), order=3, oom_score_adj=0",
      "[ 7100.200000] Out of memory: Killed process 4086 (helix-screen) total-vm:512000kB, anon-rss:300124kB"
    ],
    "oom_reports": [[
      "[ 7100.000000] kworker/u17:5 invoked oom-killer: gfp_mask=0x100cca(GFP_KERNEL|__GFP_COMP), order=3, oom_score_adj=0",
      "[ 7100.000100] CPU: 3 PID: 65 Comm: kworker/u17:5 Tainted: G           OE     6.1.63 #1",
      "[ 7100.000200] Call trace:",
      "[ 7100.000210]  dump_backtrace+0xd8/0x130",
      "[ 7100.000220]  drm_atomic_commit+0x2a8/0x310 [rockchip_drm]",
      "[ 7100.000300] Mem-Info:",
      "[ 7100.000310] Node 0 Normal: 12*4kB (UME) 10*8kB (UM) 3*16kB (U) 0*32kB 0*64kB = 176kB",
      "[ 7100.000400] Tasks state (memory values in pages):",
      "[ 7100.000410] [  pid  ]   uid  tgid total_vm      rss pgtables_bytes swapents oom_score_adj name",
      "[ 7100.000420] [   1453]  1000  1453   100000    34250   204800        0             0 python3",
      "[ 7100.000430] [   4086]  1000  4086   128000    75031   409600        0           200 helix-screen",
      "[ 7100.000440] [helix] 42 lines of this OOM report not kept",
      "[ 7100.000500] oom-kill:constraint=CONSTRAINT_NONE,task=helix-screen,pid=4086,uid=1000",
      "[ 7100.000510] Out of memory: Killed process 4086 (helix-screen) total-vm:512000kB, anon-rss:300124kB"
    ]]
  }
}
JSON
    run "$FAKE_ROOT/scripts/debug-bundle.sh" CODE --pretty
    [ "$status" -eq 0 ]
    contains "Kernel OOM / Memory Fragmentation" "$output"
    contains "OOM Reports: 1 (matched=4, truncated=True)" "$output"
    contains "order=3" "$output"
    contains "drm_atomic_commit+0x2a8/0x310 [rockchip_drm]" "$output"
    contains "rockchip_drm" "$output"
    contains "Node 0 Normal" "$output"
    contains "176 kB" "$output"
    contains "largest block: 16 kB" "$output"
    contains "0 kB free in >=order-3" "$output"
    contains "helix-screen" "$output"
    contains "293.1 MB" "$output"
    contains "42 lines of this OOM report not kept" "$output"
    contains "Killed process 4086" "$output"
    contains "/proc/buddyinfo" "$output"
    contains "Node 0, zone Normal" "$output"
    contains "960 kB" "$output"
    contains "Pagetypeinfo: skipped: printing" "$output"
}

@test "debug-bundle pretty: parses ARM32 unwind frames without a Call trace header and non-NUMA free lists" {
    cat > "$BUNDLE_FIXTURE" <<'JSON'
{
  "version": "1.2.0",
  "timestamp": "2026-12-03T12:00:00Z",
  "printer": {"model": "AD5M"},
  "system": {"platform": "ad5m"},
  "settings": {},
  "kernel_log": {
    "source": "dmesg",
    "oom_reports": [[
      "[  500.000000] helix-screen invoked oom-killer: gfp_mask=0x14201ca, order=2, oom_score_adj=0",
      "[  500.000100] Hardware name: Generic DT based system",
      "[  500.000110] [<c010e8a4>] (unwind_backtrace) from [<c010ab54>] (show_stack+0x10/0x14)",
      "[  500.000120] [<c010ab54>] (show_stack) from [<bf012340>] (rtw_wx_get_scan+0x40/0x120 [8821cu])",
      "[  500.000200] Mem-Info:",
      "[  500.000210] Normal: 8*4kB (U) 2*8kB (M) 0*16kB = 48kB",
      "[  500.000300] Out of memory: Kill process 512 (helix-screen) score 700 or sacrifice child",
      "[  500.000310] Killed process 512 (helix-screen) total-vm:100000kB, anon-rss:40000kB"
    ]]
  }
}
JSON
    run "$FAKE_ROOT/scripts/debug-bundle.sh" CODE --pretty
    [ "$status" -eq 0 ]
    contains "unwind_backtrace" "$output"
    contains "modules: 8821cu" "$output"
    contains "Zone: Normal" "$output"
    contains "48 kB" "$output"
    contains "0 kB free in >=order-2" "$output"
}

@test "debug-bundle pretty: prints kernel_log.lines fallback and raw pagetypeinfo when present" {
    cat > "$BUNDLE_FIXTURE" <<'JSON'
{
  "version": "1.2.0",
  "timestamp": "2026-12-03T12:00:00Z",
  "printer": {},
  "system": {
    "platform": "pi",
    "pagetypeinfo": "Page block order: 9\nNode    0, zone   Normal, type    Unmovable   10   5   1\n"
  },
  "settings": {},
  "kernel_log": {
    "source": "dmesg",
    "lines": [
      "[ 120.000000] helix-screen[42]: segfault at 0 ip 0000 error 4"
    ],
    "oom_reports": []
  }
}
JSON
    run "$FAKE_ROOT/scripts/debug-bundle.sh" CODE --pretty
    [ "$status" -eq 0 ]
    contains "Kernel OOM / Memory Fragmentation" "$output"
    contains "segfault at 0" "$output"
    contains "/proc/pagetypeinfo" "$output"
    contains "Page block order: 9" "$output"
}

@test "debug-bundle pretty: renders the watchdog's saved OOM report when the kernel log has none (#2314)" {
    cat > "$BUNDLE_FIXTURE" <<'JSON'
{
  "version": "1.2.0",
  "timestamp": "2026-12-11T23:02:00Z",
  "printer": {},
  "system": {"platform": "pi"},
  "settings": {},
  "kill_oom_report": [
    "[ 1530.100000] kthreadd invoked oom-killer: gfp_mask=0xcc0(GFP_KERNEL), order=0, oom_score_adj=0",
    "[ 1530.100010] Call trace:",
    "[ 1530.100011]  __alloc_frozen_pages_noprof+0x1/0x2",
    "[ 1530.100020] Mem-Info:",
    "[ 1530.100022] DMA: 10*4kB (UMEC) 5*8kB (C) 0*16kB = 80kB",
    "[ 1530.100030] Tasks state (memory values in pages):",
    "[ 1530.100100] [   1708]  1000  1708   300000    43752   200000        0           100 helix-screen",
    "[ 1530.100901] Out of memory: Killed process 1708 (helix-screen) total-vm:1200000kB"
  ],
  "kernel_log": {"source": "dmesg", "lines": [], "oom_reports": []}
}
JSON
    run "$FAKE_ROOT/scripts/debug-bundle.sh" CODE --pretty
    [ "$status" -eq 0 ]
    contains "OOM report saved by the watchdog at the kill" "$output"
    contains "__alloc_frozen_pages_noprof" "$output"
    contains "Zone: DMA" "$output"
    contains "170.9 MB" "$output"
    contains "Killed process 1708" "$output"
    lacks "OOM Reports:" "$output"
}

@test "debug-bundle pretty: omits the OOM section on older bundles without kernel/buddy keys" {
    cat > "$BUNDLE_FIXTURE" <<'JSON'
{
  "version": "1.0.0",
  "timestamp": "2026-09-01T12:00:00Z",
  "printer": {"model": "Voron 2.4"},
  "system": {"platform": "pi", "cpu_cores": 4, "total_ram_mb": 2048, "uptime_seconds": 3600},
  "settings": {}
}
JSON
    run "$FAKE_ROOT/scripts/debug-bundle.sh" CODE --pretty
    [ "$status" -eq 0 ]
    contains "Debug Bundle: CODE" "$output"
    lacks "Kernel OOM / Memory Fragmentation" "$output"
}

@test "debug-bundle pretty: a stored touch range reads as calibrated without an affine (#2252)" {
    cat > "$BUNDLE_FIXTURE" <<'JSON'
{
  "version": "1.2.0",
  "timestamp": "2026-12-03T12:00:00Z",
  "printer": {"model": "FLSUN T1 Pro"},
  "system": {"platform": "armv7", "cpu_cores": 2, "total_ram_mb": 715, "uptime_seconds": 60},
  "settings": {"input": {"calibration": {"valid": false},
                         "touch_range": {"min_x": -19, "max_x": 486, "valid": true}}}
}
JSON
    run "$FAKE_ROOT/scripts/debug-bundle.sh" CODE --pretty
    [ "$status" -eq 0 ]
    contains "Touch cal:  range calibrated" "$output"
    lacks "NOT calibrated" "$output"
}
