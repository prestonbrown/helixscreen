# docs/CLAUDE.md — Documentation Hub

## Quick Routing

| I need to... | Go to |
|--------------|-------|
| Look up how a system works | `devel/CLAUDE.md` — find the feature doc |
| Understand a shared convention spec | `specs/CLAUDE.md` — public, vendor-neutral specs |
| Write/update user-facing docs | `user/CLAUDE.md` — style rules for end users |
| Find XML widget docs | `devel/LVGL9_XML_GUIDE.md` |
| Understand modal patterns | `devel/MODAL_SYSTEM.md` |
| Work on a screensaver | `devel/SCREENSAVERS.md` |
| Work on calibration: the Calibration screen, the guided run, or saving calibration results | `devel/CALIBRATION.md` |
| Know or measure what the UI costs a board (CPU, RAM) | `devel/PERFORMANCE.md` |
| Work on the HelixPrint Moonraker plugin or a feature that uses it | `devel/HELIXPRINT_PLUGIN.md` (framework, decisions, per-feature); endpoints in `../moonraker-plugin/README.md` |
| Check a feature's architecture | `devel/ARCHITECTURE.md` → the right chapter in `devel/architecture/` |
| Work on one printer's support | `devel/printers/README.md` (build target, deploy, quirks); reverse-engineering and the status matrix in `devel/printer-research/README.md` |
| See what's planned/complete | [GitHub issues](https://github.com/prestonbrown/helixscreen/issues) |
| Find in-flight plans/specs | `devel/plans/` (tracked, deleted when the work ships) or the repo's `.claude/scratchpad/` (local scratch) |
| Update the doc index | `README.md` + this file + relevant `CLAUDE.md` |

## Writing Documentation

- Developer docs go in `devel/`, user docs go in `user/`
- Follow the style of existing docs (see `devel/SOUND_SYSTEM.md` or `devel/MODAL_SYSTEM.md`)
- Developer docs: include overview, key files table, architecture, real code examples, developer extension guide
- User docs: step-by-step, no source code references, copy-pasteable commands
- No SPDX headers on docs (only on source code)
- Keep code examples real — pull from actual files, don't invent
- When adding new docs, update: this file, `README.md`, and `devel/CLAUDE.md` or `user/CLAUDE.md`

## Plans and Specs

Two homes, and the difference is intent rather than formality.

**`docs/devel/plans/` is tracked.** A design or implementation plan someone else will review, or that later work gets built against (`YYYY-MM-DD-<topic>-design.md` for designs, `YYYY-MM-DD-<topic>.md` for plans). These are scaffolding, not documentation: when work ships, durable knowledge lands where it belongs - code, the feature's devel doc, an architecture chapter - and the plan file is deleted in the same change. Abandoned and superseded plans are deleted too. Git history is the archive.

**`.claude/scratchpad/` at the repo root is local working space**, gitignored: exploration, audit output, research notes, reference photos, notes written to think with rather than to be read. Never committed, never force-added.

Unsure which one it is? Start in `.claude/scratchpad/`, and promote it to `plans/` when someone else needs to read it.
