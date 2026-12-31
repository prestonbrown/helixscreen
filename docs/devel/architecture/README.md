# HelixScreen Architecture Guide

One subsystem per chapter, one hour per chapter. Start with the chapter for
the area you came to work on; read [the router](../ARCHITECTURE.md) first if
you want the 15-minute whole-app mental model.

## I want to work on...

| I want to... | Read |
|--------------|------|
| change a screen's layout/controls | [01 - Declarative UI](01-declarative-ui.md), then [UI_CONTRIBUTOR_GUIDE](../UI_CONTRIBUTOR_GUIDE.md) |
| add/observe printer data | [02 - Subjects & data flow](02-subjects-dataflow.md) |
| write background-thread code | [03 - Threading & lifetime](03-threading-lifetime.md), then [THREADING](../THREADING.md) |
| talk to Moonraker, or change the `--test` mock printer | [04 - Moonraker integration](04-moonraker.md), then [MOONRAKER_ARCHITECTURE](../MOONRAKER_ARCHITECTURE.md) |
| find which singleton owns a piece of printer state | [05 - Printer state & singletons](05-printer-state.md) |
| support a new printer model or gate UI on a capability | [06 - Discovery & capabilities](06-discovery-capabilities.md) |
| add or read a printer sensor | [06 - Discovery & capabilities](06-discovery-capabilities.md) |
| support a new filament system | [07 - Filament & AMS](07-filament-ams.md), then [FILAMENT_MANAGEMENT](../FILAMENT_MANAGEMENT.md) |
| add a screen, overlay, or modal | [08 - Panels, overlays & modals](08-panels-navigation.md), then [MODAL_SYSTEM](../MODAL_SYSTEM.md) |
| work on the Calibration screen, the guided calibration run, or how calibration results are saved | [08 - Panels, overlays & modals](08-panels-navigation.md#calibration-a-catalog-one-screen-and-a-run-that-outlives-its-view), then [CALIBRATION](../CALIBRATION.md) |
| add a home-screen widget | [09 - Home panel widgets](09-home-widgets.md) |
| change colors, spacing, or theming | [10 - Theme, tokens & layout](10-theme-tokens-layout.md), then [THEME_SYSTEM](../THEME_SYSTEM.md) |
| change boot or shutdown ordering, or what a printer switch rebuilds | [11 - Startup & shutdown](11-startup-shutdown.md) |
| work on updates, sound, LED, telemetry, or plugins | [12 - System services](12-system-services.md) |
| add a peripheral or remote-control the UI | [13 - Peripherals & remote](13-peripherals.md) |
| work on Screen Sharing or Web Setup | [13 - Peripherals & remote](13-peripherals.md#screen-sharing-and-web-setup), then [REMOTE_SCREEN](../REMOTE_SCREEN.md) and [WEB_SETUP](../WEB_SETUP.md) |
| make HelixScreen run on a new board | [14 - Build & platforms](14-build-platforms.md), then [BUILD_SYSTEM](../BUILD_SYSTEM.md) |
| pay down tech debt | [15 - Known debt](15-known-debt.md) |
| work on the G-code viewer, the print-status preview, or object picking | [16 - G-code pipeline](16-gcode-pipeline.md), then [EXCLUDE_OBJECTS](../EXCLUDE_OBJECTS.md) |
| work on the ESP32 (BTT K-Touch) firmware, or keep a shared change from breaking it | [17 - ESP32 firmware](17-esp32-firmware.md), then [ESP32_PORT](../ESP32_PORT.md) |

## The series

- Part I - The reactive core: 01, 02, 03
- Part II - Talking to the printer: 04, 05, 06, 07
- Part III - The UI layer: 08, 09, 10, 16
- Part IV - Platform & services: 11, 12, 13, 14, 17
- Appendix: 15 - Known debt

## Editing a chapter

Cite files the way the chapters already do - a backticked path naming a PLACE
inside it: `` `src/printer/printer_state.cpp#update_from_status` ``. The fragment
after the `#` is one or more `/`-separated segments naming the enclosing scopes,
so a name that appears twice in a file is disambiguated by the scope around it.
Never write a line number, and never write the markdown link yourself: both are
rendered on demand by [`doc_anchors.py`](../../../scripts/doc_anchors.py), which is
why moving code rots nothing. `make docs-pinned` writes the whole set into
`build/docs-pinned/` with real line numbers and working links, generated and never
committed.

Only one thing needs you: a citation whose named symbol was **renamed or deleted**.
The name is the whole anchor, so when it goes the thing the sentence points at is
not there any more, and no generator can decide whether the sentence around it is
still true. The `qc_doc_anchors` gate checks the citations in the docs a change
touches and in every doc that cites a file it touches (the staged files at commit,
the branch's changed files at push and in land-gate; a deleted or renamed file
counts), so a rename in code fails the commit that makes it, even when the citing
doc is untouched. The Code Quality workflow also sweeps the whole tree on every push
and pull request (`make check-doc-anchors` runs the same sweep, advisory).

The citation is also what keeps the chapters honest:
[`check_doc_refs.py`](../../../scripts/check_doc_refs.py) proves the path resolves
and every markdown link in the chapter still lands somewhere, and it fails the
commit when one does not.
