# scripts/

Build, asset generation, deployment, and developer tooling for HelixScreen. One line per script:
what it is for. The full per-script notes (flags, exit codes, opt-out markers, where its tests live)
are in `docs/devel/SCRIPTS_REFERENCE.md`, and the script's own header carries the reasoning.

## Categories

### Installation & Deployment
| Script | Purpose |
|--------|---------|
| `install-dev.sh` | Modular dev installer - uses `lib/installer/` modules. Edit this one |
| `bundle-installer.sh` | Bundles `lib/installer/*` into the end-user `install.sh` (`make installer`); never committed |
| `helix-verify-pins.sh` | The helix-verify pin table install.sh carries, from the built binaries (`HELIX_VERIFY_PINS`) |
| `install.sh` | Bootstrap for the old raw-GitHub URL: fetches and runs the release-bundled installer |
| `bundle-uninstaller.sh` | Bundles uninstall modules → `uninstall.sh` (`make installer` → `build/installer/`) |
| `render-installer-logo.sh` | Regenerates the installer banner `lib/installer/logo.sh` from the app icon (needs Pillow) |
| `helix-launcher.sh` | Systemd-launched watchdog wrapper. Sources `helixscreen.env` for runtime config |
| `helix-udhcpc.sh` | udhcpc event script for the DHCP client the app starts on a Wi-Fi join; keeps a wired default route and resolver lines first. Shipped as `<install root>/bin/helix-udhcpc.sh`; tests `tests/shell/test_helix_udhcpc_script.bats` |
| `helix-moonraker-service.sh` | `check`/`restart` this host's Moonraker service, through the platform hook's `platform_moonraker_init_script` or systemd; the app's Restart Moonraker button. Shipped as `<install root>/bin/helix-moonraker-service.sh`; tests `tests/shell/test_helix_moonraker_service.bats` |
| `k1-creality-services.sh` | `on`/`off` for the servers Creality Print and Creality Cloud need on a K1, through the installer's `apply_k1_creality_backend`; run by Settings > System. Shipped as `<install root>/scripts/k1-creality-services.sh`; tests `tests/shell/test_k1_creality_backend.bats` |
| `check-deps.sh` | Validates build dependencies. `--minimal` for cross-compile environments |
| `device-env-set.sh` | Set one `KEY=VALUE` in a deployed device's `helixscreen.env` over ssh |
| `device-env-set-remote.sh` | The on-device half of `device-env-set.sh`, piped to `sh -s` (BusyBox-safe) |
| `deploy-stop-app-remote.sh` | On-device stop step of `deploy-common`: stops the units, refuses to kill a respawning one |
| `device-profile.sh` | Ask a device which platform profile the installer would choose; the deploy targets in `mk/cross.mk` use it |
| `snapmaker-u1-setup-autostart.sh` | Run on a Snapmaker U1: make HelixScreen start at boot instead of the stock UI |
| `touch-diag.sh` | Dump touch input diagnostics on a device (`[/dev/input/eventN]`) |
| `extract-panel-seed.sh` | Save a live device's home widget layout as a preset seed under `assets/config/panel_widgets/` |

### Release & Packaging
| Script | Purpose |
|--------|---------|
| `release-gate.sh` | `make release-gate`: what a tag push builds and per-push CI does not; run before tagging |
| `release-health.sh` | Newest beta vs stable in telemetry; WARN lines only, always exits 0 |
| `latest-green-sha.sh` | The commit `/release` cuts from: newest push whose required workflows all passed; a docs-only push (`gate_select.py docs-only`) is judged by the push under it |
| `dev-release.sh` | Local dev release workflow (build + package + upload) |
| `generate-manifest.sh` | Generates `manifest.json` from release zips. Used by CI and dev-release |
| `package-helix-plugin.sh` | Builds the HelixPrint plugin tarball the remote installer unpacks |
| `ci/gpu_libs_hidden_smoke.sh` | CI smoke: a packaged binary with its GPU libraries missing must still reach the framebuffer |
| `ci/homeserver_image.sh` | CI: build the home-server image (the released desktop package), start the container once with no network, and list its tags; `release.yml`'s `homeserver-image` job |
| `ci/toolchain_image.sh` | CI: build a toolchain image against the registry layer cache (`ghcr.io/prestonbrown/helixscreen-toolchain-cache`); refreshes it only for a scheduled or manual run of main |
| `ci/install_jq.sh` | CI: puts a checksum-pinned jq 1.7 first on PATH before the shell suite; ubuntu-22.04's jq 1.6 costs about 40 ms a call |
| `ci/ci_watch.py` | `ci-watch.yml`: rerun main's infrastructure failures once, track real ones in the one `ci-red` issue |
| `esp32_check_asset_hash.sh` | Fails when the K-Touch app image was not built with the asset image beside it |
| `esp32_package_release.sh` | Bundles a built K-Touch firmware (the app and its recovery app) into the release zip, and its over-the-air main and storage images |
| `esp32_recovery_font.py` | Writes the K-Touch recovery app's text font (`firmware/helixscreen-recovery/main/recovery_font.h`) from LVGL's unscii-8; `--check` fails on a stale header |
| `third_party_notices.py` | The notices file every package carries, built from COPYRIGHT; `lint` (the `license_notices` gate) checks the list, `check` fails a zip, APK or IPA without the license files |
| `distribution_partners.py` | Partner installers and the release assets each fetches; a release step fails on a missing one |
| `version-compare.sh` | Semver precedence for shell consumers (`A B` prints -1/0/1) |
| `channel-upload-guard.sh` | Which channel manifests a release may overwrite: never one backward; a following channel already ahead is skipped |
| `r2-prune-plan.sh` | Which R2 release versions a prune may delete; never one a channel manifest names |
| `android-version-code.sh` | The single definition of the Android versionCode |
| `generate-whatsnew.sh` | Writes the Play Store "What's new" file from `android/whatsnew/<version>.txt` |
| `changelog-section.sh` | Prints one version's `CHANGELOG.md` section; the one extractor every publisher uses |
| `unwrap-markdown.py` | `[FILE]`: joins soft-wrapped markdown lines (stdin to stdout), leaving fences, tables, headings and blockquotes alone. Release.yml pipes the GitHub body, Discord post and manifest notes through it. Tests: `tests/python/test_unwrap_markdown.py` |
| `sign-release-manifest.sh` | Signs each channel manifest and a release's own manifest (`.minisig` and `.pqsig`) in CI and checks every signature before upload |
| `lib/pq_sign.sh` | The `.pqsig` post-quantum signer and key-line helpers (OpenSSL 3.5); sourced by the signing scripts |
| `gen-pq-release-keys.sh` | Offline: a release or dev key's ML-DSA-87 and SLH-DSA-SHAKE-128f halves, their `.github/release-pq*.pub` and the header literal |
| `generate-upload-keystore.sh` | One-time Android upload keystore generation; output in `~/.android-keystore/`, never the tree |
| `release-channel.sh` | Which update channels a tag publishes to, from the `RELEASE_CHANNEL` file |
| `release-make-latest.sh` | Whether a release becomes GitHub's "latest": only a non-prerelease that outranks the current one |
| `check-esp32-manifest.sh` | Fail a release whose manifest does not list every ESP32 zip and image with its own sha256 |
| `verify-dry-run-release.sh` | Check that what a `release.yml` dry run published agrees with itself and stays in the dry-run prefix |
| `serve-local-update.sh` | Build, sign and serve a package over HTTP to test self-update end to end |

### Performance Measurement
| Script | Purpose |
|--------|---------|
| `runtime_cost.py` | land-gate's `runtime-cost`: memory, instructions and drawing of the app driven through a fixed script on the mock printer, against main's last numbers and `tests/perf/runtime_cost_limits.tsv` (only Preston raises a ceiling); `why PHASE` names the functions behind a number |
| `screensaver-perf/` | Screensaver cost on real boards (CPU, presented frames, load gate); see its README |
| `esp32_json_cost.py` | What nlohmann/json costs in a firmware ELF: out-of-line, inlined by construct, per translation unit (#1918) |
| `hotcode.py` | Hot-code ordering for the armv7 and mips links: device trace to hot list, list to linker script, link coverage (warns, never fails). |
| `hotcode-device.sh` | On-printer half of hot-code ordering (piped to `sh -s`): the idle text trace, the steady-state refault check, major-fault samples |

### Build Steps
| Script | Purpose |
|--------|---------|
| `pick-fast-linker.sh` | Picks mold, lld or neither for a native build (Makefile and `check-deps.sh`) |
| `build-dir-mount.sh` | Prints the real path of a symlinked `build/`, so a container can mount it |
| `ninja-jobserver.sh` | Fetches a pinned ninja that can join the make jobserver, for idf.py builds in `pool-docker.sh` |
| `parallel-jobs-file.sh` | GNU parallel wrapper that lets `make test-shell` follow the job pool's growing job count |
| `merge_compile_commands.py` | Merges per-object compile-command fragments into `compile_commands.json` |
| `gen-git-hash.sh` | Writes the generated git hash header |
| `gen-contributors.sh` | Writes the generated contributors header from `CONTRIBUTORS.txt`, or git history |
| `gen-xml-names.sh` | Writes the list of XML widget names that telemetry keys are hashed from |
| `gen_theme_tokens.py` | `make regen-tokens`: the theme token table from `ui_xml/*.xml`; `--check` |
| `gen_scrub_rules.py` | `make regen-scrub-rules`: the crash worker's scrub rules as a C++ header; `--check` |
| `gen_lvgl_event_codes.py` | `make regen-lvgl-event-codes`: LVGL's event enum into the crash worker's name table; `--check` |
| `import_orca_filaments.py` | `make regen-filaments`: temperatures and densities from the OrcaSlicer filament library |
| `regen_zoneinfo.sh` | Regenerates the shipped timezone subset in `assets/zoneinfo/` from the timezone table |
| `gen_android_tv_banner.py` | Renders the Android TV launcher banner from the logo |
| `gen-packaging-manifest.sh` | Lists the directories a package ships (Android extractor, `mk/cross.mk`) |
| `minify_xml_tree.py` | Minifies a staged copy of `ui_xml/` for release packaging |
| `ustreamer/build-ustreamer-k2.sh` | Cross-builds the static camera server for the K2, inside its toolchain image |
| `yocto-docker.sh` | Builds the tree inside the OpenCentauri Yocto environment for the Centauri Carbon |

### ESP32 (K-Touch) Build
| Script | Purpose |
|--------|---------|
| `esp32_stage_assets.py` | Stages the asset partition tree (minified XML, config, printer images) and prints sizes |
| `esp32_pack_assets.py` | Packs the staged tree into the frogfs `storage` image and gates on the partition size |
| `esp32_printer_images.py` | Downscales and quantizes the subset of printer pictures the firmware ships |
| `esp32_check_asset_staleness.py` | Fails a firmware build whose packed asset image is older than its sources |
| `check_esp32_size.py` | Fails CI when the app image or static DRAM outgrows its budget, or links a banned library |
| `esp32_regen_compressed_fonts.sh` | Compressed copies of the LVGL fonts for the firmware (run by `make regen-fonts`) |
| `esp32_build_debug_heap.sh` | Builds the firmware with heap poisoning in its own directory and keeps the matching ELF |
| `esp32_ws_chaos_proxy.py` | TCP proxy that drops the connection on demand, to soak-test reconnect |

### Asset Generation (`make regen-*`)
| Script | Purpose |
|--------|---------|
| `regen_mdi_fonts.sh` | Regenerate MDI icon fonts from the list `mdi_icon_codepoints.py` computes. Run after adding icons |
| `regen_text_fonts.sh` | Regenerate Noto Sans text fonts for LVGL |
| `regen_hangul_fonts.sh` | Bake only the Hangul `.bin` fonts; byte-identical on a rerun |
| `regen_images.sh` | Pre-render splash screen images to LVGL binary format |
| `regen_placeholder_images.sh` | Generate placeholder/fallback images |
| `regen_printer_images.sh` | Process printer model images for the printer database |
| `trim_printer_images.py` | Crop printer images to visible content, remap `regions.json` and rebuild any filament mask from its moved spec; `--check` in quality-checks |
| `palette_png.py` | Shrink PNG art to 256 colors in place, picked and dithered in premultiplied RGBA; `regen_printer_images.sh` applies the same limit to its renders (venv python). Not for the 3D logos: `gen_splash_3d.py` reads the color of their clear pixels |
| `printer_filament_mask.py` | A printer picture's live-filament mask from its spec in `printer_filament_specs/` (the spec is also its sidecar) (venv python); the output still needs a check against a photo. Format: `assets/images/printer_filament/README.md`; tests `tests/python/test_printer_filament_mask.py` |
| `gen_layout_templates.py` | Writes the Glance and Pro home layout templates (`assets/config/layout_templates/`) from per-grid layouts; checks each covers its grid. Freshness: `tests/python/test_gen_layout_templates.py` |
| `gen_skew_ring_toolpaths.py` | Slices `tools/skew_ring/` with OpenSCAD and OrcaSlicer into the skew ring toolpaths (`assets/skew_ring/`); run by hand |
| `gen_test_cube_toolpaths.py` | Slices `tools/test_cube/model.py` with OrcaSlicer into the test cube toolpaths and its thumbnail (`assets/test_cube/`); run by hand. Shares `toolpath_assets.py` with the ring's script |
| `gen_splash_3d.py` | Composite 3D logo onto full-screen splash canvases |
| `esp32_splash_image.py` | The K-Touch boot splash PNG embedded in the app image; `--check` fails when it no longer matches the logo. Tests: `tests/python/test_esp32_splash_image.py` |
| `LVGLImage.py` | Python library for LVGL binary image format conversion |

### Icon Pipeline
| Script | Purpose |
|--------|---------|
| `build_custom_icon_font.py` | Custom SVG glyphs MDI lacks into `helix-custom-icons.ttf` (checked in) |
| `mdi_icon_codepoints.py` | The icon fonts' codepoint list, read from the icon header and `ICON_*` macros |
| `gen_icon_consts.py` | `include/ui_icon_codepoints.h` → `ui_xml/globals.xml` icon string constants |
| `generate_icon_header.py` | Embed PNG icon data into C headers |
| `build_web_icon_font.py` | The same icon set as one subset TTF for the Web Setup page (`assets/web/setup/icons.ttf`); run by `regen_mdi_fonts.sh` |
| `font_cmap_codepoints.py` | A TTF's mapped codepoints, standard library only, for `validate_icon_fonts.sh` |
| `validate_icon_fonts.sh` | Bidirectional check: codepoints ↔ fonts ↔ XML usage |

### Translation / i18n
| Script | Purpose |
|--------|---------|
| `generate_translations.py` | Main translation generator: YAML to runtime XML packs |
| `translation_packs.py` | The `ui_xml/translations/` files no locale loads (merged file, identity pack) |
| `compact_translation_pack.py` | The translation packs the app loads (built by make, Gradle and the ESP32 stager): one key table, one value table per language |
| `translation_sync.py` | Sync keys (XML/C++ → YAML); also `coverage`, `obsolete`, `glossary` (`--tbx` for Weblate) subcommands |
| `translations/cjk_filename_fonts.py` | CJK glyphs and pixel sizes a print filename can need, for the filename font bins |
| `translations/locale_variants.py` | Regional variants (`en-GB`): base language, the merged pack, inherited coverage |
| `translations/plural_forms.py` | `translations/plurals/<locale>.yml`: the plural forms beside each locale file's `other` form, out of Weblate's reach |
| `translations/yaml_manager.py` | Edits locale YAMLs by line splice, never a re-dump; refuses duplicate keys |

**Terminology:** reuse the term `translations/GLOSSARY.md` pins (`make translation-glossary`), and `grep` the locale before coining one. A changed canonical term goes into `GLOSSARY_GROUPS` (`translations/glossary.py`), then regenerate.

### Telemetry & Crash Analysis
| Script | Purpose |
|--------|---------|
| `telemetry-pull.sh` | Pull events from telemetry worker API. Needs `HELIX_TELEMETRY_ADMIN_KEY`; shares the deletion job's lock |
| `telemetry-analyze.py` | Adoption, reliability, crash metrics. Output: terminal/JSON/HTML |
| `telemetry-totals.py` | Monthly totals from the local mirror, the counts kept after raw events age out; `--check` recounts |
| `telemetry-daily.sh` | The daily run: deletion job (with the mirror trim), then monthly totals; dry unless `--apply`. Units in `scripts/systemd/` |
| `telemetry-deletions.py` | Daily job: carry out deletion requests (event files, debug bundles, mirror copies); dry run unless `--apply`. Tests: `tests/python/test_telemetry_deletions.py` |
| `telemetry-printer-profiles.py` | Printer detection analysis: model distribution, name clustering, candidate heuristics, DB validation |
| `telemetry-update-printer-db.py` | Interactive `printer_database.json` updater from a profile analysis |
| `telemetry-printer-issues.py` | Weekly Action: one GitHub issue per undetected hardware cluster of 5+ devices |
| `telemetry-crashes.py` | Resolve ASLR crash addresses to functions and group by signature |
| `resolve-backtrace.sh` | Resolve raw backtrace addresses with the R2 `.sym` files; crash-context analysis |
| `lvgl_event_name.py` | The `LV_EVENT_*` name a crash record's event code means |
| `debug-bundle.sh` | Fetch and display debug bundles from `crash.helixscreen.org` |
| `freeze-drops.sh` | Aggregate UpdateQueue `DROPPED` events across logs and bundles |

**Printer hardware profile pipeline** (`telemetry-pull.sh` → `telemetry-printer-profiles.py` → `telemetry-update-printer-db.py`): `docs/devel/SCRIPTS_REFERENCE.md` § Telemetry & Crash Analysis.

### Quality & Auditing

A gate's header explains what it prevents and why the obvious alternative is wrong. `check_<name>.py`
has its meta-test at `tests/shell/test_<name>_gate.bats`; a row cites the test only when it lives
elsewhere. Rows carry what a gate fails on and its opt-out marker.

| Script | Purpose |
|--------|---------|
| `quality-checks.sh` | Pre-commit and CI quality checks driver: one `qc/<gate>.sh` per gate, result cache. Every gate has a tier: per-file gates (`QC_PER_FILE`) run at a commit on the staged content, whole-tree gates (`QC_WHOLE_TREE`) in the full sweeps only (a push to main, `release/*` or a tag, land-gate, CI) |
| `qc_file_cache.py` | Per-file facts the registration and ESP32 gates share, cached by file content under `build/.qc-cache/` |
| `source_strip.py` | The one comment and literal blanker every pattern-matching gate imports |
| `path_scope.py` | Whether a gate skips a file by directory name, judged on its repo-relative path so a worktree is scanned |
| `ratchet.py` | The shared ratchet verdicts: under the baseline passes at every stage; `WARN_EXIT` for a warning |
| `check_test_growth.sh` | Refuses a batch bound for main that adds net test lines without a `Test-growth: <reason>`, that puts the suite or its tooling tests over `tests/ceiling.tsv`, or that leaves a test file unsorted in `tests/shell/tooling-triggers.tsv`; `land-gate` runs it first |
| `growth_gate.py` | Imported, not run: what the growth gates share. Kept numbers in git notes, the baseline where the branch left main, the limits file and its unapproved-raise check, the `<Key>: <reason>` lines |
| `package_size.py` | Each platform's package by part, its growth since main's last kept numbers and its ceiling (`package_size_limits.tsv`, only Preston raises a row); land-gate's `package-size`, `package-size.yml`, `build.yml` and `release.yml` run it; `trend` prints the history. `BUILD_SYSTEM.md` § "Package size" |
| `new_test_value.sh` + `new_test_value.py` | `make new-test-value`, weekly by hand: each test case added since a week ago, and the code breaks only it catches (switchable breaks of `mutant_switches.py`, run by `mutant_run.py` on the test host); reports, never blocks. Tests: `tests/python/test_new_test_value.py` |
| `ratchet_report.py` | Weekly trend of every count ratchet, and each new design-ratchet site with its commit and stated reason; `.github/workflows/ratchet-report.yml` |
| `design_ratchets.py` | The architecture ratchets (namespace, layering, vendor, declarative UI, swatches, LVGL 9.6, markers, comment SHAs, AmsBackend virtual count): a warning naming each new site, never a failure |
| `bats_select.py` | Which `tests/shell/*.bats` files a run needs; `--gate` narrows the product files to what a change reaches |
| `gate_select.py` | What `land-gate` runs for a change: each step's plan, and the C++ cases the build's `.d` files reach |
| `run_suite_report.sh` | The shared `--success` Catch2 report the vacuous-test and order-dependence gates read, staged in memory while the suite runs |
| `check_doc_refs.py` | Doc-reference gate: dead paths, links, `make` targets, docs/devel index, shipped counts |
| `check_doc_images.py` | Fail if a user-facing page shows an image with no `docs/images/doc-screenshots.yml` entry, an entry's file is missing, or no doc shows an entry. Gated as `qc_doc_images` |
| `check_plugin_version.py` | Fail if the HelixPrint plugin's code differs from the last release tag's under the same `PLUGIN_VERSION`, which leaves updated printers running the old plugin. Gated as `qc_plugin_version` |
| `gen_gallery.py` | Regenerates `docs/devel/GALLERY.md` from the doc-image manifest; `--check` exits 1 when stale |
| `doc_anchors.py` | Resolves `path#scope` doc citations to today's line; `--check` exits 0 unless `--strict`; `--citing FILE...` lists (over every tracked `.md` except `lib/` and the `plans/` and `printer-research/` dirs of `docs/devel/`) the docs citing those files; `--only-files FILE...` narrows `--check` to citations into them. Gated as `qc_doc_anchors`: strict, over the docs a change touches plus every doc citing a file it touches, deletions and renames included (staged at commit, where a doc that only cites a staged file is judged on its citations into it; changed since the fork point otherwise, checked whole). CI sweeps the whole tree with `--check --strict`; `make check-doc-anchors` is the same sweep, advisory |
| `check_translation_format_specifiers.py` | Fail on translated format strings whose placeholders differ from English |
| `check_translation_packs_fresh.py` | Fail if the packs in the index are not what the index's `translations/*.yml` generates (`make translations`); also run by `pre-merge-commit` |
| `check_translation_files.py` | Locale files in Weblate's shape (`--fix`), `locale:` matching the file name, plural forms only in `translations/plurals/` (`--fix` moves them). Also `tests/python/test_check_translation_files.py` |
| `check_weblate_component.py` | `translations/weblate/component.json` matches the locale files and TRANSLATION_SYSTEM.md; `--live` lists where the hosted component differs. Tests in `tests/python/test_check_weblate_component.py` |
| `check_cjk_font_staleness.sh` + `check_cjk_font_coverage.py` | Fail if the runtime CJK fonts miss a codepoint translations or filenames need |
| `check_update_queue_leaks.py` | Ratchet on cross-test UpdateQueue leaks vs a baseline |
| `check_env_leaks.py` | Fail on a case that left an environment variable or the working directory changed, from the isolation listener's `[ISOLATION-LEAK] ... did not restore` reports; no baseline. Runs after every sweep's shards (`ENV_LEAK_GATE=0` skips) and in the nightly |
| `check_asan_leaks.py` | Ratchet on LeakSanitizer at-exit leaks vs a baseline |
| `tsan_resplit_shard.sh` | `make test-tsan` retry that re-splits a shard killed by TSan's reporter abort |
| `triage_shard.sh` | Unit sweep post-mortem for a failed shard: alone, pinned, repeated |
| `flake_hunt.py` + `flake-hunt.sh` | `make flake-hunt`: the fast tier in random order for several rounds (216 shards, a logged seed per round), on the test host when one is set. Names every case that fails in some rounds and not others, and every shard that died, each with the command that runs its shard again. The nightly runs it. Tests: `tests/python/test_flake_hunt.py` |
| `shard_plan.py` | The unit sweep's shards split by measured case time (`tests/shard_weights.tsv`, `make shard-weights`), one `--input-file` each; CI's unit legs run the plan land-gate's full sweep runs. Tests: `tests/python/test_shard_plan.py` |
| `shard_budget.sh` | A sweep shard's time budget: the timeout stretched by the load other work puts on the host, at most to twice. Tests: `tests/shell/test_shard_batching.bats` |
| `check_required_names.py` | Fail if a `find_required()` name is missing from the XML its unit creates |
| `check_test_tmp_paths.py` | Fail on a `/tmp` path literal in a test that another test process can name too: no `XXXXXX` template, pid or `unique_suffix()`, and not only compared. A path a case only reads takes `// FIXED_TMP_OK: <reason>`. Per-file gate `qc_test_tmp_paths` |
| `check_orphan_callbacks.py` | Ratchet on XML callbacks nobody registers or registered twice (fail) and registrations nobody uses (warn) |
| `check_esp32_xml_bindings.py` | XML subjects, callbacks and custom widget tags the desktop registers but the ESP32 firmware does not |
| `check_esp32_stub_coverage.py` | Fail on a virtual or constructor the firmware links that only an excluded file defines; `ESP32_STUB_OK` |
| `check_overlay_boilerplate.py` | Shrink-only ratchet on overlay boilerplate `OverlayBase` replaces |
| `check_duplicate_xml_names.py` | Fail on a widget `name=` used twice in one XML file |
| `check_xml_rules.py` | One table of rules over `ui_xml/`, a run reading each file once: `footer-actions`, `header-actions`, `overlay-width`, `icon-names`, `responsive-token-scope`, `modal-chrome-budget`, `dialog-content`, `shipped-spacing-tokens`. Runs as `qc_xml_rules` on every commit: at a commit on the XML written from the index, all but `footer-actions` and `shipped-spacing-tokens`. Meta-tests: `tests/shell/test_xml_rules_gate.bats` and one file per rule (`test_<rule>_gate.bats`) |
| `check_raw_this_queue_update.py` | Ratchet on `queue_update([this, ...])` in `src/` |
| `check_head_labels.py` | Fail on a head named by a G-code tool number or mounted by a raw `T<n>` in `src/ui` and `src/printer`; `HEAD_LABEL_OK`. Gated as `qc_head_labels` |
| `check_hardcoded_pixels.py` | Ratchet on raw pixel literals where a design token belongs; over the baseline warns |
| `check_thumbnail_cache_guard.py` | Fail on calls to `ThumbnailCache`'s legacy overloads without a load context |
| `check_lfs_sites.py` | Fail if a site that needs 64-bit `off_t` on 32-bit targets loses it |
| `check_link_parity.py` | Fail if the fbdev or EGL variant link lacks an object the main link has |
| `check_static_pthread_symbols.sh` | Fail a static glibc binary whose nm map lacks a pthread function libstdc++ calls weakly (ld turns each call into nop.w); the `symbols` step runs it where `STATIC_PTHREAD_CHECK=yes`. Tests: `tests/shell/test_static_pthread_symbols_gate.bats` |
| `check_gpu_lib_callers.py` | Build-time gate: only reviewed objects may call the dlopened GPU libraries |
| `gpu_lib_return_kinds.py` | Build step: return-type table for the GPU library stand-ins |
| `check_gcode_error_ownership.py` | Hard gate: an inline `execute_gcode()` error lambda must not silently swallow errors |
| `check_installer_step_reachability.py` | Fail on an installer function with no production call site |
| `check_printer_images.py` | Fail on a printer image the database names but the disk lacks |
| `check_pytest_asyncio_deps.py` | Fail on async pytest tests that would be skipped or fail without pytest-asyncio |
| `check_source_rules.py` | One table of C++ shape rules the compiler accepts and no unit test reaches. `section-returns`, `init-list-ternary` and `getenv-setenv` run as `lint_<name>` functions of `code_lint.sh`; `xml-create-registered` as `qc_xml_create_registered`; `lvgl-subject-api` as `qc_lvgl_subject_api`, on the staged blobs at commit (`--staged-only`) |
| `check_duplicate_test_names.py` | Fail on two Catch2 TEST_CASEs sharing a name under `tests/`; an `#if`/`#else` pair is one test. Run as `lint_test_case_names_unique` (`qc_test_lint`) |
| `check_cached_widget_pointers.py` | Ratchet on raw `lv_obj_t*` data members |
| `check_ams_xml_mirror.py` | Fail if AmsState's re-entry mirror and `init_subjects()` publish different XML names |
| `apply_submodule_patch.sh` | The one apply/already-applied/refuse verdict every `mk/patches.mk` stanza uses |
| `own_git_dir.sh` | Print a directory's git dir only when it tops its own checkout |
| `check_patch_drift.py` | Fail if the patches applied into a submodule are not the ones now in `patches/` |
| `check_patch_markers.py` | Fail the build when a wired patch's marker line is absent from the checkout |
| `check_workflow_submodules.py` | Fail on a workflow running the shell suite without submodules and patches |
| `check_vendor_branches.py` | Ratchet: generic code must not branch on a vendor |
| `check_hold_ends_press.py` | Fail on a `long_pressed` handler that neither ends its press nor opts out |
| `check_hand_rolled_swatch.py` | Ratchet on color swatches drawn by hand instead of the swatch painter |
| `check_growth_ratchets.py` | A branch does not add global access or active-instance pointers, or setting rows past `tests/ceiling.tsv` |
| `check_layering.py` | The layer map; `qc_layering` fails a cleared include pair's return |
| `code_lint.sh` | The tree-wide code lints too small for a script of their own |
| `check_comment_archaeology.py` | Ratchet on commit SHAs in comments, plus history phrases at commit |
| `check_feature_gates.py` | Every `HELIX_HAS_*` gate has its one default in `include/helix_features.h` |
| `check_platform_manifest.py` | Advisory: where `platforms.json` and its derived consumers disagree |
| `platform_manifest.py` | Answers derived questions about a platform from `platforms.json` |
| `rename_observers.py` | Rewrites retired observer factory names onto `observe<V>()` |
| `rename_update_queue_drain.py` | Rewrites `UpdateQueueTestAccess` drains onto the queue's own methods |
| `lvgl96_rename.py` | Rewrites code off the names LVGL 9.6 deprecates (API map, flag calls); `--check` (the lvgl-deprecated design ratchet) reports any left |
| `rename_constants.py` | Renames `UPPER_SNAKE_CASE` C++ constants to `kCamelCase` (plan, then apply) |
| `check_constant_naming.py` | Fail on a new `UPPER_SNAKE_CASE` constant in added lines |
| `audit_codebase.sh` | Check for coding standard violations. `--strict` for CI |
| `check_no_mocks.py` | The land-gate `no-mocks` row: mock code a packaged binary would carry |
| `esp32_syntax_check.py` | `-fsyntax-only` of every firmware unit a commit range reaches, in the IDF image; by hand only, CI's `esp32-build` is the gate |
| `check_toolhead_census.py` | Every ui_xml control that moves the machine carries its lock (rows: `toolhead_census.txt`) |
| `check_android_asset_staging.py` | Fail on a tracked file in, or a build rule writing into, the Gradle-owned `android/app/src/main/assets/` |
| `check_bats_inert_assertions.py` | Ratchet on bats assertions bash 3.2 ignores (`[[ ]]` / `(( ))` before the last line) |
| `check_font_tier_coverage.py` | Fail if a platform compiles a font guard whose face its `FONT_TIERS` does not build |
| `check_imperative_ui.py` | Ratchet on C++ driving XML widgets directly; `DECLARATIVE_OK` |
| `check_l081_anti_pattern.py` | Fail on `token.expired()` then `this` access on a background thread; `L081_OK` |
| `check_namespace_compliance.py` | Ratchet on declarations outside `helix::`; `NAMESPACE_OK` |
| `check_panel_widget_scrollable.py` | Ratchet on home widget `<lv_obj>`s that do not state `scrollable` |
| `check_plugin_i18n_shadow.py` | Fail on a plugin translation entry the app catalog already has |
| `check_subscription_null_safety.py` | Fail on unguarded `.value()` / `.get<T>()` on subscribed status JSON; `JSON_CONST_OK` |
| `check_target_specific_override.py` | Fail on a target-specific flag rule without `override` |
| `check_test_mirrors.py` | Fail on a test that asserts against its own copy of production code; `TEST_MIRROR_OK` |
| `check_test_tautology.py` | Fail on an assertion that cannot fail; `TEST_TAUTOLOGY_OK` |
| `check_test_widget_registry.py` | Fail when test code registers a production XML widget name |
| `check_timer_destructor_cancel.py` | Fail on a class that cancels its `lv_timer_t*` but not from the destructor; `TIMER_DTOR_OK` |
| `check_todo_markers.py` | Count work markers in comments against a baseline |
| `check_tool_labels.sh` | Fail on a tool or lane number formatted by hand; `DISPLAY_NUMBERING_OK` |
| `check_translation_identity.py` | Fail if an English translation value differs from its key |
| `check_wifi_pii_logging.py` | Fail on SSIDs, BSSIDs or MACs logged above trace; `PII_OK` |
| `check_x11_macro_collisions.py` | Fail on an identifier that collides with an X11 macro; `X11_MACRO_OK` |
| `qc_timing.py` | Runs `quality-checks.sh` and prints each check's share of the time |
| `ci-docs-only.sh` | Whether a push may skip compile jobs: documentation only, on a base whose Build run passed |
| `check_theme_artifacts.py` | Fail if the generated theme token table or its golden is stale; `--write-table PATH` writes the table the index's tokens render, for the commit hook to stage |
| `check_old_toolchain.py` | Syntax-check `src/` against the older cross toolchains' compiler (g++-10) |
| `perf_budget_gate.py` | A raised printer budget needs Preston's approval line |
| `perf-farm-check.sh` | Pre-release CPU budget check across the physical test farm |
| `lab-smoke.sh` | Read-only `helix-screen ctl` walk of one running instance: every main panel and key overlay, an assertion set and a PNG each; refuses any ctl verb off its allowlist. Tests: `tests/shell/test_lab_smoke.bats` |
| `lab-farm.sh` | Lab smoke farm runner: stages a dev-feature build beside each lab printer's install, walks it with `lab-smoke.sh`, restores and proves the printer unchanged; quarantines a printer whose restore failed. Tests: `tests/shell/test_lab_farm.bats` |
| `lab-farm-nightly.sh` | `lab-farm.sh` unattended on helix-dev: locked, builds main's payloads, runs a frozen copy, appends results, reports failures on #1910 through the thelio gate. Tests: `tests/shell/test_lab_farm_nightly.bats` |
| `lab-farm/thelio-gate.sh` | Forced command of helix-dev's key on thelio, as installed: device claims and #1910 reports only |
| `lab-farm/install-thelio-gate.sh` | Installs the gate and helix-claim outside the tree, read-only and summed; prints the authorized_keys line |
| `lab-farm/claim-via-gate.sh` | The nightly's `HELIX_CLAIM`: lab-farm's claim calls sent to the gate |
| `lab-farm/gate-ssh.sh` | The one ssh call to the gate (host key pinned), sourced by the nightly and the claim wrapper |
| `format-xml.py` | XML formatter: 2-space indent, attribute wrapping at ~120 chars |
| `verify_mdi_codepoints.py` | Verify each icon's claimed name (from `mdi_icon_codepoints.py --table`) against MDI's own metadata cache |

### Screenshots & Testing
Doc screenshots regenerate with `make doc-screenshots [ONLY=<glob>]`. Screenshots drive a freshly booted instance with `helix-screen ctl` (`docs/devel/HELIXCTL.md`);
each screen maps to a navigation recipe in `screenshot-recipes.sh`, the single source of truth.

| Script | Purpose |
|--------|---------|
| `screenshot.sh` | Boot an instance, drive it to a screen token, capture |
| `screenshot-recipes.sh` | Token → helix-screen ctl navigation-recipe table (sourced by screenshot.sh and doc_screenshots.py) |
| `doc_screenshots.py` | The doc-image manifest (`docs/images/doc-screenshots.yml`): `app` entries a headless `--test` instance regenerates, `manual` entries naming their source. Tests: `tests/python/test_doc_screenshots.py` |
| `ad5m-screenshot.sh` | Remote screenshot capture from AD5M printer |
| `esp32_serial_snapshot.py` | Screenshot an ESP32 panel over its serial console |
| `detokenize_log.py` | Turn an ESP32 console capture's token records back into log text |
| `esp32_logtok_db.py` | Firmware build step: the token database of an ELF's tokenized log strings |
| `generate-test-data.py` | Generate mock test data for test suites |
| `test_clean_shutdown.sh` | Verify clean shutdown behavior |
| `smoke-headless.sh` | Boots the real binary headless, drives a few panels and shuts down; run by `build.yml` |
| `cov_diff.py` | `make cov-diff`: changed lines the suite never executes |
| `covmap_run.sh` | Builds with per-case coverage and runs every case once |
| `test_covmap.py` | From `covmap_run.sh` output: which cases reach code no other case does |
| `extract_mock_replay.py` | Turns a captured K1C print log into a mock replay script |
| `snapmaker-capture-filament.py` | Records a U1's per-tool filament signals across a load and unload |
| `snapmaker-capture-pause.py` | Records a U1's pause signals the moment a print pauses |
| `afc-test.sh` | AFC live smoke test against a real printer |
| `plugin-state-snapshot.sh` | Read-only record of what a plugin install or uninstall touches on a printer |
| `plugin-host-matrix.sh` | Plugin install/uninstall against real Moonrakers in containers, per printer layout |

### Developer Tools
| Script | Purpose |
|--------|---------|
| `setup-worktree.sh` | Create a worktree in `.worktrees/` with shared and private `lib/` submodules |
| `teardown-worktree.sh` | Remove a finished worktree and its branch, refusing unsafe cases |
| `helix-claim` | Cross-session claim registry and the default make `-j` (`jobs`, `hold`) |
| `pool-docker.sh` | Every docker cross build runs through it, inside the machine's job pool |
| `container-make.sh` | Mounted by `pool-docker.sh` as an idf container's `$MAKE`: hands make 4.3 the pool FIFO as descriptors for the LTO link |
| `resource-advisor.sh` | `PreToolUse` hook: suggests where a heavy command should run; never blocks |
| `subagent-brief.sh` | `SubagentStart` hook: injects the shared-machine rules into every subagent |
| `compile_command.py` | Which compile command describes a source today, for `-fsyntax-only` replays |
| `build-lock.sh` | The build lock: an exclusive flock on a file beside the tree, taken by the Phase 1 re-execs and the links (`mk/build-lock.mk`) |
| `bin-snapshot.sh` | The hard-link snapshot of a binary a run runs, so a relink never changes it under the run |
| `tree_stamp.sh` | Content stamp of sources differing from a base; the stale helix-tests warning |
| `test_link_sources.py` | The source files a link is built from, for the stale stamp |
| `sync-worktree-mtimes.py` | Give unchanged worktree files the main tree's mtime so `build/obj/` is reusable |
| `keep-unchanged-mtimes.sh` | Run a command, then restore mtimes on files it left byte-identical |
| `remote-build.sh` | Build on a remote host by sending a patch, not the working tree |
| `mutate-diff.sh` | `make mutate-diff` dispatcher: local with reflinks, else the test host |
| `test-host-run.sh` | Run sweeps, ASAN, TSAN, mutation and tag runs in the test host's container |
| `test-host-setup.sh` | Stand up a test host over ssh |
| `lib/build_hosts.sh` | The one parser for the build-hosts file |
| `ccache-shared-config.sh` | The one writer of shared-ccache settings across trees |
| `lib/stop_procs.sh` | Stops a set of processes, TERMing a make only once it has no child left: the test host's job kill and land-gate's lanes |
| `lib/mem_available.sh` | MemAvailable bounded by the cgroup cap, for sizing `-j` |
| `lib/ccache_shared.sh` | Runs this tree's `ccache-shared-config.sh` in the test container |
| `full-test-run.sh` | `make full-test-run`: unit sweep plus bats, local or on the test host |
| `land-gate.sh` | `make land-gate`: the pre-landing gate, the steps and tests a change reaches (`HELIX_GATE_FULL=1`: all) |
| `../.githooks/lib/land-gate-stamp.sh` | Writes and reads the land-gate pass stamp |
| `lib/sweep_location.sh` | Local or test host for a gate's C++ sweep |
| `benchmark_hosts.sh` | Benchmark host performance for build optimization |
| `benchmark_neon.sh` | NEON SIMD performance benchmarks |
| `add-spdx-headers.sh` | Add SPDX license headers to source files |
| `debug-ad5m-boot.sh` | AD5M boot diagnostics. `--boot` saves to persistent log |
| `helix-dev-timing.py` | Derives a build and test time ledger from session transcripts |

### Cloud Sessions
| Script | Purpose |
|--------|---------|
| `cloud/env-setup.sh` | Cloud environment setup: build deps, seed clone, Python venv |
| `cloud/session-start.sh` | `SessionStart` hook finishing the per-session cloud setup |

### Subdirectories
| Path | Purpose |
|------|---------|
| `lib/installer/` | Modular installer components sourced by `install-dev.sh` |
| `lib/lvgl_image_lib.sh` | Shared LVGL image conversion helpers |
| `lib/farm_devices.sh` | Device rows of `config/perf_budgets.json` plus the untracked `perf_budgets.local.json` overlay, and each row's ssh command; `perf-farm-check.sh` and `lab-farm.sh` |
| `lib/perf_measure.sh` | CPU and memory of a test instance on a printer; `perf-farm-check.sh` and `lab-farm.sh` |
| `lib/printer_side.sh` | BusyBox-safe printer-side helpers (`shquote`, the app's `/proc` entry, checksum fallback); `plugin-state-snapshot.sh` and `lab-farm.sh` |
| `lib/worktree_lib.sh` | Path canonicalization and shared-module pointer repair for the worktree scripts |
| `kiauh/` | KIAUH integration (Klipper installer plugin) |
| `custompios/helixscreen/` | Image-build module (CustomPiOS, or a CustoPiZer script for MainsailOS) running `install.sh --target-root /` in the chroot |
| `translations/` | Python package for translation extraction, sync, and coverage |

## Key Patterns

- **`helix-claim jobs` is make's `-j` only**: anything outside make sizes itself with `helix-claim hold` or `pool-docker.sh` (the `helix-ops` skill)
- **Generated installers**: `install.sh`/`uninstall.sh` are bundled from `lib/installer/` into `build/installer/`, not in git; edit the modules. The tracked `scripts/install.sh` is only the bootstrap
- **Telemetry credentials**: Scripts auto-load from `.env.telemetry` in project root. Set `HELIX_TELEMETRY_ADMIN_KEY` env var
- **Asset regeneration**: via Makefile targets (`make regen-fonts`, `make regen-images`), not directly
- **Python deps**: telemetry scripts need pandas; install `telemetry-requirements.txt` into the project `.venv/`
