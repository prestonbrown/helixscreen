# ESP32 JSON layer: measured cost and plan (#1918)

Status: phase 1 (option C) is withdrawn: firmware code does parse with a callback
(`src/printer/filament_database.cpp#read_asset_types` reads only the material types out of
`filaments.json`), so the callback parser stays in the image. `scripts/esp32_json_cost.py` landed
and stays. Phase 3 is built. Constant string lists (`json::array({"a", "b"})`) in every file the
firmware compiles go through one out-of-line `helix::json_util::string_array()`
(`src/core/json_utils.cpp`): 36 sites in the firmware's own `build_subscription_objects` and 53 in
shared code, including every `required_status_objects` list. The `config.cpp` default tables
(printer, macros, display, root) are JSON text parsed by one call. Measured on K-Touch builds of main
`8f80440fed` (string lists already in) and the config tables on top of it: the image is 5,264 B
smaller (6,569,040 to 6,563,776), and the inlined json.hpp bytes drop 4,341 B (60,769 to 56,428), all of it brace-init building. The
string-list slice's own saving is not separable: reverting it on the base no longer builds. The
`esp_moonraker_client.cpp` inlined bytes fell from 6,333 (census `cfd1ca8a2`) to 1,558 with it.
Phase 4's first stage (the filament backends' status parsers) is built; see its section below.
Phase 2 (measurement only) is still open.

## Summary

The 150 to 300 KB estimate in #1918 comes from the #1917 census of main `e35f167bf7`
(2026-10-27). Two changes landed after that census: the single-parser diet (`af23988cdc`,
2026-10-28: every `std::string` parse goes through the `const char*` input adapter) and app LTO
(`3da62d6ea3`, 2026-11-08: `-flto` on the helixapp component). Measured on a current image, JSON
template code is about **101 KB**, not 209 KB plus 260 KB:

| Bucket | Bytes | Share of image text |
|---|---|---|
| Out-of-line `nlohmann::` functions (parser, lexer, dump, dtoa, iterators, compare) | 29,569 | 0.5% |
| `std::` containers instantiated over `basic_json` (map nodes, vectors) | 12,167 | 0.2% |
| json.hpp code inlined into our functions | 71,351 | 1.3% |
| (for scale) all functions with `basic_json` in their signature, whole bodies | 376,946 | 7.0% |

LTO already does what a compiled-once instantiation layer would do: one copy of each out-of-line
template, with 97 B of duplicate clones left in the whole image. What remains is code GCC chose
to inline at call sites, and two constructs account for nearly all of it: brace-init building
(`json{{"k", v}, ...}`, 42.5 KB in 262 functions) and iteration (`begin`/`end`/`items()`,
24.0 KB in 320 functions).

The realistic flash target for this issue is therefore **30 to 45 KB**, not 150 to 300 KB. The
first phase is small and nearly certain (about 4.8 KB); the bigger phases need one measured
experiment before anyone rewrites call sites.

## How it was measured

Image: the K-Touch build of `cfd1ca8a2` (31 commits behind main at the time of writing, none of
them JSON work), CI-equivalent `espressif/idf:v5.5.5` build, read from
`zeus:~/esp32-1921/results/base/` (`helixscreen_esp32.elf`, `.map`) and
`zeus:~/esp32-1917/base.nm` (`nm -S` of the same ELF). No build was run for this doc.

The map cannot attribute JSON code to translation units any more: under LTO the app's code lands
in `*.ltrans.o` partitions, one `.text` section each, so the per-object section sizes the census
used no longer exist (only the non-LTO `libhelixnet.a` still shows per-object nlohmann sections,
11.9 KB, 11.2 KB of it in `esp_moonraker_client.cpp.obj`). The DWARF line table still can:

1. `readelf -W --debug-dump=decodedline` gives, for every address, the source file and line the
   compiler attributes it to. Inlined code is attributed to the line of the inlined function, so
   bytes on `components/helixnet/shim/nlohmann/json.hpp` lines are JSON template code wherever
   they sit.
2. Every sized text symbol from `nm -S` (aliases at one address counted once) is split into byte
   counts per source file. A function's translation unit is the `.cpp` file with the most bytes in
   it; header-only functions have none (`-` below).
3. Functions are classed by mangled name: `nlohmann::` (out-of-line template code), `std::` over
   `basic_json`, our functions with `basic_json` in the signature, and the rest.
4. Bytes on json.hpp lines inside our functions are bucketed by the json.hpp construct the line
   belongs to (json_ref and the initializer-list constructors; begin/end, iter_impl and the
   items() proxy).

The analysis scripts are in phase 1 below; they run in about 5 seconds on thelio against a copied
ELF. Line attribution undercounts in one direction: code an inlined JSON call drags in from
libstdc++ (the `std::string` a key literal becomes, map node walks) is attributed to
`basic_string.h` or `stl_tree.h`, not json.hpp. The "whole bodies" row above is the upper bound
on everything JSON-shaped.

### Out-of-line nlohmann code (29.6 KB, 214 functions)

| Family | Bytes | Functions |
|---|---|---|
| Parser (`sax_parse_internal`, both SAX handlers) | 9,420 | 27 |
| Other (`json_pointer`, dtoa helpers, misc) | 7,211 | 68 |
| Serializer / `dump` | 3,345 | 14 |
| Lexer / scanner | 3,034 | 17 |
| Construction / `to_json` | 1,985 | 18 |
| Iterators | 1,844 | 32 |
| `operator[]` / find / contains | 1,007 | 14 |
| Compare, `from_json`, exceptions, `destroy`, misc | 1,723 | 24 |

Of the parser, **4,818 B in 12 functions is `json_sax_dom_callback_parser`**: `parser::parse()`
instantiates both the callback and the plain DOM handler and picks one at run time, and no
production caller passes a callback (`grep` for `parser_callback_t` and three-argument parses
with a lambda: only `src/mock/` and one `sax_parse` in `src/printer/filament_variants.cpp`).

### Inlined json.hpp code (71.4 KB)

| Construct | Inlined bytes | Functions |
|---|---|---|
| Brace-init building: `json_ref` ctor/dtor (json.hpp 15553, 15561) | 34,801 | 133 |
| `basic_json(initializer_list)`, `json::array()`, `json::object()` | 7,741 | |
| (building, together) | 42,542 | 262 |
| `begin`/`end`/`cbegin`/`cend` | 17,779 | 226 |
| `iter_impl` and the `items()` proxy | 6,235 | 94 |
| (iteration, together) | 24,014 | 320 |
| Everything else | 4,795 | |

The biggest building sites are tables written as code: `EspMoonrakerClient::discovery_subscribe`
(4,736 B of building in a 9,148 B function), `get_default_printer_config` (2,299 of 3,167),
`get_default_config` (1,184), `get_default_macros` (778), the AFC and Happy Hare
`required_status_objects` (1,420 and 810), `AmsBackendAd5xIfs::on_started` (1,330),
`KlipperConfigEditor::plugin_multi_edit` (1,060), `TempGraphWidget::attach` (987). The biggest
iteration sites are the status parsers: `handle_status` of Happy Hare, the tool changer, AD5X IFS,
Snapmaker, AFC, CFS's `handle_box_frame`, OpenAMS `parse_snapshot_locked`, each 400 to 620 B.

### Top 20 translation units

"Inlined" is json.hpp bytes inside the TU's functions; "json-signature" is the whole size of its
functions that take or return `basic_json` (the upper bound the census called "callers"). The
out-of-line pool above belongs to no TU.

| # | Translation unit | Inlined | json-signature |
|---|---|---|---|
| 1 | `src/settings/config.cpp` | 8,211 | 3,753 |
| 2 | `components/helixnet/esp_moonraker_client.cpp` (not LTO) | 6,333 | 8,073 |
| 3 | `src/printer/ams_backend_ad5x_ifs.cpp` | 2,385 | 15,485 |
| 4 | `src/settings/config_migrations.cpp` | 2,364 | 14,220 |
| 5 | `src/printer/ams_backend_afc.cpp` | 2,146 | 4,550 |
| 6 | `src/ui/panel_widgets/temp_graph_widget.cpp` | 1,827 | 589 |
| 7 | `src/api/moonraker_advanced_api.cpp` | 1,714 | 12,957 |
| 8 | `src/layout/default_layout_resolver.cpp` | 1,604 | 9,338 |
| 9 | `src/printer/ams_backend_cfs.cpp` | 1,510 | 21,163 |
| 10 | `src/printer/filament_variants.cpp` | 1,500 | 63 |
| 11 | `src/printer/ams_backend_happy_hare.cpp` | 1,469 | 7,615 |
| 12 | `src/printer/ams_backend_snapmaker.cpp` | 1,444 | 15,044 |
| 13 | `src/print/print_start_collector.cpp` | 1,393 | 9,686 |
| 14 | `src/klipper/klipper_config_editor.cpp` | 1,345 | 4,993 |
| 15 | `src/api/moonraker_file_api.cpp` | 1,115 | 4,903 |
| 16 | `src/printer/plr_profile.cpp` | 982 | 242 |
| 17 | `src/application/printer_retarget.cpp` | 958 | 0 |
| 18 | `src/printer/afc_status_parse.cpp` | 878 | 17,025 |
| 19 | `src/printer/filament_accounting.cpp` | 822 | 1,358 |
| 20 | `src/layout/panel_widget_config.cpp` | 817 | 4,028 |

The top 20 hold 41 KB of the 71 KB inlined; the rest is spread thin (the next twelve are 650 to
800 B each). The json-signature column is mostly the parsers' own logic, which no JSON layer
removes.

## Options

### A. Explicit instantiation in one TU, `extern template` elsewhere

What #1918's direction 1 describes. Under LTO the linker already keeps one copy of every
out-of-line instantiation (97 B of clones in the image). `extern template` would also have to
cover the member templates that make up most call sites (`operator[]<KeyType>`, `value<>`,
`get<T>`), which it cannot name in advance. **Estimated saving: about 0.** Method: duplicate
clone bytes among `nlohmann::` symbols after stripping `$lto_priv$N` and `.constprop/.isra/.part`
suffixes. Not recommended.

### B. A `json_fwd.h`-only rule for headers

Already lint-enforced (`JSON_HPP_OK` escape hatch). It saves desktop compile time; under LTO an
inline function no TU calls costs no flash. **Estimated saving: about 0 flash.** Keep it for
compile time, not as a size lever.

### C. Drop the unused callback parser (firmware vendored header only)

**Withdrawn.** The callback parser is not unused: `filament_database.cpp` parses `filaments.json`
with one, and without it the firmware has no material table. `tests/python/test_esp32_json_shim.py`
pins a callback parse through the firmware header.

A `HELIX LOCAL CHANGE` block in `components/helixnet/shim/nlohmann/json.hpp` (the precedent
block is at the `std::string` input adapter) makes `parser::parse()` construct only
`json_sax_dom_parser` when no callback can exist, or `json_util` gains one `parse_or_discard()`
that calls `json::sax_parse` with a DOM handler and the 95 call sites move to it. The vendored
copy is the firmware's only; the desktop build includes libhv's, so desktop behavior cannot
change. **Estimated saving: 4.5 to 4.8 KB** (the 4,818 B of callback-parser functions, less a few
bytes if the parse entry point grows). Method: sum of `nm -S` sizes of symbols naming
`json_sax_dom_callback_parser`.

### D. Compiled-once builder and iteration helpers (the thin wrapper API)

Direction 1 of the issue, aimed at what is actually there. Two halves:

- **Tables move to data.** Functions whose JSON is a constant table (config defaults, default
  macros, static subscription lists) keep it as a JSON text literal parsed once, or as a
  `constexpr` table of key/value rows walked by one out-of-line function. Text is roughly a third
  of the code it replaces.
- **Dynamic builders and readers call out of line.** A small `json_util` builder (`obj.add(key,
  value)` overloads for `const char*`, `std::string`, integer, double, bool and `json&&`, defined
  in `json_utils.cpp`) replaces brace-init lists with computed values, and a
  `for_each_member(j, fn)` / `for_each_element(j, fn)` pair, taking a non-owning function
  reference, replaces range-for over `items()` in the status parsers.

**Estimated saving: 25 to 40 KB** if the top 40 building and top 40 iterating functions move,
reading 60% of the building bytes and 40% of the iteration bytes as recoverable. The percentages
are the uncertain part: a call costs 10 to 16 bytes on Xtensa (literal load, argument setup,
`call8`) against an inlined `json_ref` element whose average here is not yet known per element,
and a lambda passed to `for_each_member` costs its own body plus a thunk. Option E measures it
before anyone rewrites.

### E. `noinline` on the hot constructs (firmware vendored header only)

The cheapest experiment. A firmware-only macro (`HELIX_JSON_NOINLINE`, `__attribute__((noinline))`
under the ESP-IDF build, empty elsewhere) on `json_ref`'s constructors and destructor,
`basic_json(initializer_list_t, ...)`, `array()`, `object()`, `begin`/`end`/`cbegin`/`cend` and
`iteration_proxy`'s members. No call site changes, desktop untouched. **Estimated saving: 0 to
25 KB, possibly negative.** GCC at `-Os` inlines these because it judges the inline copy smaller
at each site; forcing calls helps only where that judgment is wrong, and `json_ref(Args&&...)` is
a template per argument type (every `const char(&)[N]` length is its own instantiation), so
forcing it out of line can mint dozens of near-identical copies. The value of E is the
measurement: one zeus build tells us per construct whether calls beat inline, which sets the
percentages in D.

### F. A lighter parser behind the same layer (cJSON or hand-written)

cJSON is not in the image today (0 symbols), so swapping in it adds its code. nlohmann's lexer and
parser together are 12.3 KB, 4.8 KB of which option C already removes. A cJSON parse plus a
cJSON-to-`basic_json` conversion (needed so callers keep the DOM) would replace about 7.5 KB with
an estimated 6 to 9 KB. **Estimated flash saving: -1.5 to +1.5 KB.** It also parses each message
twice into two trees, raising the heap peak.

A SAX or pull parser on the hot paths (websocket `notify_status_update`, file lists) is a **heap
and CPU** lever, not a flash one: the DOM parser stays for config and API responses, so the SAX
path is added code. `ESP32_NATIVE_AUDIT.md` already lists streamed parsing of large Moonraker
payloads as the RAM answer. Track it separately if heap measurements call for it.

### G. Put helixnet under LTO

`esp_moonraker_client.cpp` is the second-heaviest TU and the only heavy one outside LTO; its
11.2 KB of per-object nlohmann sections may duplicate what the ltrans partitions emit. This is a
toolchain lever and belongs with #1921; noted here so the two estimates are not counted twice.

## Risks

- **Desktop behavior must not change.** Options C and E touch only the firmware's vendored
  header. Option D changes shared code: every converted function needs a test that pins the
  JSON it produces or the members it reads, compared against the current output, before the
  conversion.
- **Number types change in a text table.** `get_default_printer_config` stores `0.1f`, which the
  brace-init list records as the double `0.100000001490116`; a text literal `0.1` parses as
  `0.1`. Equal-looking defaults can compare unequal against saved settings. A table conversion
  keeps the literal's type explicitly, or the test compares the old and new objects with `==`
  and fails on exactly this.
- **`-fno-exceptions`.** Every throw is an abort on the firmware. New helpers use the
  non-throwing forms only (`find_member`, `parse(s, nullptr, false)` or `sax_parse` with
  `allow_exceptions` off). A builder must not call `at()` or `value()`.
- **Inlining surprises.** Options D and E can grow the image where an inlined construct was
  constant-folded (a known type eliding `destroy`). Every phase is measured on a real build
  against its parent before it lands.
- **Churn.** D touches the AMS backends and status parsers, which several sessions edit at once.
  It goes per subsystem, never as one sweep.
- **Stale baseline.** These numbers are from `cfd1ca8a2`. Phase 1's script reruns them on the
  branch point so each phase is measured from where it starts.

## Phased plan

**Phase 1 (small, lands alone, about 4.8 KB).** Option C in the vendored header, plus
`scripts/esp32_json_cost.py` (the attribution above: ELF and `nm` in, the bucket table and the
top-TU table out) so every later phase reports its saving the same way. Done when a K-Touch build
on zeus shows the callback-parser symbols gone and the image smaller by roughly their size, and the
firmware's parse tests pass. Desktop is untouched by construction.

**Phase 2 (measurement only).** Option E as a throwaway branch, one zeus build per construct
group (building; iteration). The result is a per-construct verdict, call versus inline, which
decides whether phase 3 uses the attribute (if E alone recovers most of it, D shrinks to the
tables) or call-site conversion.

**Phase 3 (tables to data; the config tables measure 5.3 KB).** The constant tables: `config.cpp` defaults and
macros as JSON text plus one `parse_builtin()` call each, with computed values (host, port, version,
cooldown gcode) assigned after the parse; the static subscription and `required_status_objects`
lists and `discovery_subscribe`'s payload skeleton through `string_array()`. Each config table
conversion is pinned by an equality test against the object it replaced
(`tests/unit/test_config.cpp`, tag `[golden]`). `config.cpp`'s inlined json.hpp bytes fall from
7,168 to 2,827 (the remainder is `ensure` and migration code, not tables). The `0.1f` motion
step is written as the double it widens to, `0.10000000149011612`, so the document compares equal.
Parsed positive integers are `number_unsigned` where brace-init made them `number_integer`;
`==`, `dump()` and `get<int>()` agree, which the test checks.

**Phase 4 (builder and iteration helpers, about 15 to 25 KB), per subsystem.** The filament
backends' status parsers first (AFC, CFS, Happy Hare, Snapmaker, AD5X IFS, OpenAMS: the hot path
#1918 names, and the heaviest iteration sites), then the Moonraker API files, then the rest of the
top 40. One landing per subsystem, each measured.

**Phase 4, stage 1: the filament backends (built; the image is 8,240 B smaller).** Measured on
K-Touch builds of main `39111ede41` (6,572,992 B) and the branch (6,564,752 B); the inlined json.hpp
bytes fall 4,913 (56,707 to 51,794) and the out-of-line pool 159 (35,882 to 35,723). `json_util` gains out-of-line `for_each_member` / `for_each_element` (a non-owning
`FunctionRef`, so a lambda costs no `std::function` thunk), `null_object` and `objects_params` for
Moonraker `objects` maps, `configfile_params`, an `ObjectBuilder` for dynamic objects, `has_member`,
and `find_member` itself moves out of line. Inlined json.hpp bytes per translation unit, baseline to
branch (the LTO map cannot separate a `.cpp` from the parser it inlines, so a backend and its status
parse are one row):

| Translation unit | Before | After | Saved |
|---|---|---|---|
| `ams_backend_ad5x_ifs.cpp` (with `ad5x_status_parse.cpp`, 151 to 82) | 2,325 | 323 | 2,002 |
| `ams_backend_snapmaker.cpp` (with `snapmaker_status_parse.cpp`) | 1,410 | 556 | 854 |
| `afc_status_parse.cpp` | 805 | 247 | 558 |
| `openams_status_parse.cpp` | 656 | 110 | 546 |
| `ams_backend_cfs.cpp` (`cfs_status_parse.cpp` 108 to 118) | 1,270 | 805 | 465 |
| `ams_backend_afc.cpp` | 715 | 462 | 253 |
| `lane_status_parse.cpp` | 157 | 65 | 92 |
| `ams_backend_openams.cpp` | 182 | 164 | 18 |
| `happy_hare_status_parse.cpp` (no edit: `find_member` and `read_array` now out of line) | 739 | 632 | 107 |

Image bytes by lever, from three builds of the same tree: everything except the final two small
edits 6,565,184; the same with `find_member` inline again 6,565,344, so `find_member` out of line
saves 160 B of image (107 of them in untouched files); the rest, 7,648 B, is the call-site
conversions. `AD5X on_started`'s 20-name `objects` map held 1,221 B of inlined json_ref code before
`null_object`. The remaining inlined bytes in these files are under 90 B per site, each
loop with a `return` or `break` in its body (a lambda cannot express those without a flag) or a
single `find`; they stay. Happy Hare is untouched here: its files are in
`fix/hh-external-dry-cycle`, so its parsers move after that lands. Qidi's `on_started` (409 B) and
the Moonraker API files (ten `configfile_params` sites among them) are the next stage.

**Phase 4, stage 3: `moonraker_advanced_api.cpp` (built; the image measurement is pending CI's
esp32-build).** The file's `configfile_params`, `objects_params`, `null_object`, `find_*` and
`string_array` sites moved in stage 2. This stage converts the five iteration sites left: the bed mesh
profile walk (`items()` loop to `for_each_member`), the two matrix parsers (one `append_float_rows`
helper over `for_each_element`, replacing two copies of a nested double loop), and the
`excluded_objects` and `objects` array walks (`for_each_element`). Eight loop sites become five calls
to out-of-line walks; no loop with a `return` or `break` in its body remains, and the single
`find_member` reads stay inline. The helper is local to the file, since no other file parses this
matrix shape. A characterization test pins the non-numeric-cell and empty-row skips on both matrices.

**Not planned:** options A, B (as a size lever) and F's flash variant. F's SAX variant waits for a
heap measurement that asks for it. G moves to #1921.
