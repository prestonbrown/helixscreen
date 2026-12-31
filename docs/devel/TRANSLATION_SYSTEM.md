# Translation System

HelixScreen's translation system is built on LVGL's native XML translations. Source strings live in per-locale YAML files; a generator turns them into runtime XML translation packs that the app loads at startup, and C++ resolves strings at runtime through LVGL's `lv_translation_*` API (`lv_tr()`). This document explains how translations flow from source YAML files through generation to the running application.

## Supported Languages

| Code | Language   |
|------|------------|
| de   | German     |
| en   | English    |
| en-GB | British English (a regional variant of `en`) |
| es   | Spanish    |
| fr   | French     |
| it   | Italian    |
| ja   | Japanese   |
| ko   | Korean     |
| nl   | Dutch      |
| pl   | Polish     |
| pt   | Portuguese |
| ru   | Russian    |
| sv   | Swedish    |
| tr   | Turkish    |
| uk   | Ukrainian (awaiting translation) |
| zh   | Chinese    |

## Architecture

```
┌─────────────────────────────────────────────────────────────────────────┐
│                           translations/*.yml                            │
│                    (Master source files - one per locale)               │
└────────────────────────────────┬────────────────────────────────────────┘
                                 │
                                 ▼
                   ┌─────────────────────────────┐
                   │  generate_translations.py   │
                   │  (Python pack generator)    │
                   └─────────────┬───────────────┘
                                 │
                ┌────────────────┴────────────────┐
                ▼                                  ▼
┌───────────────────────────┐      ┌──────────────────────────────┐
│  translations.xml         │      │  <lang>.xml (per-locale)     │
│  (combined LVGL XML pack) │      │  en.xml, de.xml, zh.xml, ... │
│  committed, never loaded  │      │  committed                   │
└───────────────────────────┘      └───────────────┬──────────────┘
                                                    │ make (compact_translation_pack.py)
                                                    ▼
                                   ┌──────────────────────────────┐
                                   │  _keys.hxtr + <lang>.hxtr    │
                                   │  build output, gitignored    │
                                   └───────────────┬──────────────┘
                                                    ▼
┌─────────────────────────────────────────────────────────────────────────┐
│                          Runtime (Application)                          │
│  • App loads the active locale's compact pack via the locale loader     │
│    (compact_pack::register_language + lv_translation_set_language)      │
│  • XML parser resolves translation_tag / placeholder_tag via lv_tr()    │
│  • C++ resolves strings with lv_tr("English text") (English fallback)   │
│  • Plural rules applied per-language                                    │
└─────────────────────────────────────────────────────────────────────────┘
```

> The generator emits the XML packs, which are checked in. The build turns them
> into compact packs, the only form the app reads, on every platform.

## Source Files (YAML)

Translation source files live in `translations/` with one file per locale.

### File Format

```yaml
locale: en
translations:
  # Simple singular strings
  "Cancel": "Cancel"
  "Save": "Save"
  "Temperature": "Temperature"

  # Strings with special characters need quoting
  "Nozzle: {temp}°C": "Nozzle: {temp}°C"

  # Count strings: one key per English form, both in the C++ call
  "1 print": "1 print"
  "{} prints": "{} prints"
```

### Key Rules

- **Keys are English text** - The translation key is the English version of the string
- **Singular translations** - Direct string-to-string mapping
- **Plural translations** - A locale file holds every value flat. For a count string that
  is the `other` form; a locale whose count words inflect beyond that adds its other CLDR
  categories in `translations/plurals/<locale>.yml` (see [Plural Rules](#plural-rules))
- **One line per entry** - `key: value` on one line, never folded, in the shape Weblate
  writes (see [Weblate](#weblate)); `make translation-normalize` fixes a file that drifted

### Example: Russian with Complex Plurals

Russian uses one/few/many categories for whole numbers. The locale file carries the
`other` form, the plural file the rest:

```yaml
# translations/ru.yml
locale: ru
translations:
  "1 print": "1 печать"            # the singular key, used for exactly 1
  "{} prints": "{} печати"         # other: the fallback for any category without a form

# translations/plurals/ru.yml
locale: ru
translations:
  "{} prints":
    one: "{} печать"                # 21, 31, 101...
    few: "{} печати"                # 2-4, 22-24...
    many: "{} печатей"              # 0, 5-20, 25-30...
```

A mapping written straight into `ru.yml` (`"{} prints": {one: ..., other: ...}`) is what
`make translation-normalize` splits into the two files; `qc_translation_files` refuses it
in the locale file, for the reason under [Weblate](#weblate).

## Regional Variants

A locale code is a language (`en`, `pt`), optionally followed by a hyphen and a region
(`en-GB`, `pt-BR`). A code with a region is a **variant** of its base language. The hyphen
form is the one canonical spelling: the YAML file name and its `locale:` line, the
generated pack (`ui_xml/translations/en-GB.xml`), the LVGL language name and the
`/language` setting all use it. `helix::locale_base_language()` (`include/core/locale_code.h`)
and `base_locale()` (`scripts/translations/locale_variants.py`) also read an underscore, so a
POSIX name (`pt_BR`) resolves the same way.

**The file.** `translations/en-GB.yml` carries every key `en.yml` has, like any locale, but
only the strings the region writes differently get a value. An empty value means "inherit
from the base language", not "untranslated". `make translation-sync` adds new keys to a
variant with an empty value, as it does for every other locale, so a variant needs no extra
upkeep: a new string inherits until someone gives it a regional spelling.

**The fallback chain.** For a key, the UI shows the first of:

1. the variant's own value;
2. the base language's value;
3. the tag, which is the English source text.

The generator resolves steps 1 and 2 when it writes the variant's pack
(`scripts/translations/locale_variants.py#merge_variant`): the pack holds the base's entries
overlaid with the variant's. Base entries equal to their own key are left out, since the tag
already says the same thing, so `en-GB.xml` holds only the strings British English respells.
A variant value replaces the base entry whole: a flat string in `pt-BR` drops `pt`'s plural
forms for that key. Step 3 is LVGL's own fallback for a key no pack holds. The runtime
therefore loads one pack per language, as for any other locale. A variant whose base has no
YAML file fails generation.

**Coverage.** The coverage report and the two coverage gates
(`tests/python/test_cpp_translation_coverage.py`, `tests/python/test_explicit_tag_coverage.py`)
count a variant's empty value as translated when its base has a value
(`scripts/translations/locale_variants.py#effective_value`). The key must still exist in the variant's file. A plain
language's empty value stays a missing translation, so the gate is as strict for `de` as it
was. `make translation-coverage` lists a variant with the number of strings it defines itself:
`en-GB ... variant: N own, rest inherited`.

**Code that branches on a language.** Plural rules, day and month names, the CJK font
switch, the screensaver's English state words and the long-date wording all read the base
language, so a variant behaves like its base without a row of its own. The region defaults
(`src/settings/region_defaults.cpp#find_language_defaults`) look up the full code first and
then the base, so a variant gets its own date order or clock only when it has its own row:
`en-GB` writes day-month-year and reads a 24-hour clock, while `en` stays month first and
12-hour.

**Adding one.** Copy `en.yml` with every value emptied (or `make translation-sync` after
creating a file holding `locale: <code>` and `translations: {}`), fill in the strings that
differ, and register the code in `SystemSettingsManager`'s language list right after its base,
named in its own words ("English (UK)"). Add the name to `kLanguageNames`
(`src/core/translation_loader.cpp`), `LANGUAGE_NAMES` (`scripts/translations/extractor.py`)
and `tests/fixtures/translation_key_cases.json` so it is never extracted as a key. If the
region writes dates or reads the clock differently from the base, give it a row in
`kLanguageDefaults`. The first-run picker (`ui_xml/wizard_language_chooser.xml`) takes a button
whose `user_data` is the Settings index, plus a flag image registered in
`src/application/asset_manager.cpp`. Packaging needs nothing: the build writes a compact pack
for every `<lang>.xml` but the merged catalog and `en.xml`, and every package ships the packs.

## Weblate

Translators can edit the locale files on the hosted Weblate project
(<https://hosted.weblate.org/projects/helixscreen/>, prestonbrown/helixscreen#1909)
instead of in git. Weblate never touches the build: it commits translation changes and opens
a pull request, and that pull request runs the same Code Quality checks as any other, so the
format-specifier, coverage, CJK font and locale-file gates still decide what lands.

**Plural forms stay out of the files Weblate reads.** Weblate's YAML format (translate-toolkit's
`YAMLFile`) reads a mapping value as one unit per category (`translations->{} prints->one`),
and its template-driven view ignores units the English file lacks. The string `{} prints`
itself then has no unit in the locale file, so Weblate shows it untranslated, and any write of
that string (an edit, a flag or state change, "Reset and reapply translations") adds it as
`''` in place of the whole mapping. Pull requests #2241 and #2247 were exactly that. So a
locale file holds only flat strings, a count string's `other` form among them, and the other
categories live in `translations/plurals/<locale>.yml`, which the file mask
`translations/*.yml` does not reach (Weblate expands it as a glob, where `*` stops at `/`).
The generator joins the two (`scripts/translations/plural_forms.py`). Translators edit the
`other` form on Weblate; `one`/`few`/`many` are edited in git. translate-toolkit's writer, run
over every locale file with every template unit set, gives each file back byte for byte.

### How our Weblate component is set up

The project has two components: `helixscreen` (the locale files) and `glossary` (a local
TBX component, no repository). `translations/weblate/component.json` records two things for
the `helixscreen` component, in the field names of Weblate's component REST API:

- `component`: what the repository needs the component to hold. `scripts/check_weblate_component.py`
  checks it against the locale files and this section (also `tests/python/test_check_weblate_component.py`).
- `live_snapshot`: what the hosted component held when it was read, anonymously, from
  `https://hosted.weblate.org/api/projects/helixscreen/components/` on 2026-12-01.

`scripts/check_weblate_component.py --live` reads that public endpoint again and prints
every setting that differs from `component`. Run it after changing anything in Weblate.

The repository needs these settings. The hosted component held every one of them on
2026-12-01 (`--live` reports a difference as a setting to change in Weblate's component
settings, Manage, Settings). The snapshot was read before the first Weblate pull request.

| Setting (REST field) | Needed | Live 2026-12-01 | Why |
|---|---|---|---|
| Version control system (`vcs`) | `github-app` | same | Hosted Weblate's GitHub app pushes translation branches and opens pull requests through the app's installation token |
| Branch (`branch`), Push branch (`push_branch`) | `main`, empty | same | Pull requests target `main` |
| File format (`file_format`) | `yaml` ("YAML file"), not `ruby-yaml` | same | Ruby YAML expects the language code as the single root key; ours has `locale:` and `translations:` |
| File mask (`filemask`) | `translations/*.yml` | same | |
| Monolingual base file (`template`) | `translations/en.yml` | same | English keys are the source strings |
| Edit base file (`edit_template`) | `false` | same | `en.yml` is written by `make translation-sync` from the code; an edit in Weblate would be overwritten |
| New base (`new_base`) | empty | same | |
| Adding new translation (`new_lang`) | `none` (Disable adding new translations) | same | A language needs a plural rule, a Settings entry and font work in git first, see below; a language file Weblate adds on its own has none of that |
| Language filter (`language_regex`) | `^(?!en-GB$)[^.]+$` | same | Regional variants stay in git, see below. A variant the filter does not hide is offered to translators with every string untranslated |
| File format parameters (`file_format_params`) | `yaml_indent` 2, `yaml_line_wrap` `65535` (no wrapping), `yaml_line_break` `unix` | same | 65535 is the shape the committed files are in; at 80 the first Weblate commit folds every long value and `qc_translation_files` fails the pull request |
| Language code style (`language_code_style`) | empty (Weblate default) | same | The names `en-GB` and `zh` need no style; `zh.yml` maps to Chinese (Simplified) through Weblate's own alias |
| Translation flags (`check_flags`) | the `placeholders:` flag below | same | Weblate highlights printf and `{}` fields and warns when a translation drops one |
| Add-ons (`addons`) | None of "Cleanup translation files" or "Remove blank strings"; optionally "Squash Git commits" by language (`weblate.git.squash`, `squash` = `language`) | none (list is public and empty) | Cleanup deletes every plural form (below); blank values are meaningful here |

Also checked live: merge style `rebase` and pull requests created (`create_merge_request`).
Read live and left as they are: `push_on_commit` and `push_on_update` on, `commit_pending_age` 24,
commit messages in the `chore(l10n): ...` form.
Set live to match the repository: license `GPL-3.0-or-later`, enforced checks `placeholders`.

The component's translation flag, so Weblate marks the format fields a translation must keep:

```text
placeholders:r"%(\d+\$)?[-+#0]*\d*(\.\d+)?(hh|h|ll|l|z|j|t)?[diouxXeEfFgGcsp]|%%|\{\}"
```

The component enforces it, so Weblate refuses to save a translation that drops or changes a
field. `scripts/check_translation_format_specifiers.py` in the pull request's checks still
fails a broken format string that reaches the repository another way.

The glossary component (`glossary`) is filled from the TBX
`scripts/translation_sync.py glossary --tbx <file>` writes, uploaded once per language with the "Add new
strings" method; the TBX names Chinese `zh_Hans`, Weblate's code for `zh.yml`.

Sources for the identifiers, all on docs.weblate.org:
[api.html](https://docs.weblate.org/en/latest/api.html) (component fields),
[formats.html](https://docs.weblate.org/en/latest/formats.html) and
[formats/yaml.html](https://docs.weblate.org/en/latest/formats/yaml.html) (`yaml`,
`yaml_indent`, `yaml_line_wrap`, `yaml_line_break`),
[admin/addons.html](https://docs.weblate.org/en/latest/admin/addons.html) (`weblate.git.squash`),
[admin/code-hosting.html](https://docs.weblate.org/en/latest/admin/code-hosting.html) (the GitHub app).
The `none` and `add` values of `new_lang` and the `github-app` value of `vcs` are read off the
live component, not from the documentation.

### Unit IDs and read-only strings

translate-toolkit flattens nested keys with `->`, so the string for `Cancel` has the ID
`translations->Cancel`, and the top-level `locale` field shows up as a string of its own
with the ID `locale` (it is not nested under `translations`).
One string needs the `read-only` flag, set on the source string (Weblate's
"Edit string flags" on the English string):

- **`locale`.** Weblate would offer it for translation. A changed value would make
  `make translation-sync` treat that file as the wrong language; `scripts/check_translation_files.py`
  fails one that no longer matches its file name.

Plural keys need no flag: their locale-file value is a flat `other` form like any other
string (see [Weblate](#weblate)). `scripts/check_translation_files.py` fails a mapping in a
locale file, a plural file entry whose key its locale file lacks or that names `other`, and,
measured against the branch's fork point, a key that is still translated but lost its plural
forms.

### The file shape Weblate writes

Weblate re-serializes a whole locale file on every commit through translate-toolkit, which
dumps with ruamel's round-trip mode: quotes preserved, block style, 2-space indent, and the
component's wrap width. With "No line wrapping" that width is 65535, so no value is folded
across lines, and a key longer than 128 characters is written in YAML's explicit form:

```yaml
  ? "The printer homes X and Y if needed, then drives the toolhead into the cutter ..."
  : "Der Drucker referenziert X und Y bei Bedarf ..."
```

The committed files are kept in exactly that shape, so a Weblate commit changes only the
lines a translator edited. `canonical_text()` (`scripts/translations/yaml_manager.py`) is
that serialization, and `_render_entry_lines()` renders each entry `make translation-sync`
splices in through the same settings, so the splicer and Weblate never reflow each other's
lines. `qc_translation_files` (`scripts/check_translation_files.py`) fails a file in any other
shape, naming the first line that differs; `make translation-normalize` rewrites it. A
hand edit in a text editor is fine as long as each entry stays on one line, as
`key: value`.

New keys reach Weblate the usual way: `make translation-sync` adds each one to every
locale file, English with its own text and the rest blank, and Weblate picks up the blank
entries as untranslated strings on its next update from `main`. Every locale file keeps
every key, so Weblate never has to add an entry itself.

### Regional variants

Weblate has no notion of a value that inherits from another language. In `en-GB.yml` a
blank means "use the `en` text", which Weblate would show as 5,000 untranslated strings,
and copying the English text into them would freeze each one against later fixes to `en`.
So the language filter leaves variants out and they are edited in git, where the blank
keeps its meaning. A future variant of a translated language (`pt-BR`) gets the same
treatment unless it is a full translation in its own right, in which case it is a plain
language and drops the region from its file name.

### New languages

A new language is added in git before anyone translates it on Weblate: it needs a
rule in `helix::ui::plural_category()` (`src/core/i18n_plural.cpp`), a Settings entry, a flag and, outside Latin and CJK scripts, font
coverage (`check_font_tier_coverage.py`); right-to-left and complex-shaping scripts are
out of scope for now. The steps are in
[TRANSLATION_CONTRIBUTOR_GUIDE.md](TRANSLATION_CONTRIBUTOR_GUIDE.md#adding-a-new-language).
Once the file exists on `main`, Weblate finds it through the file mask.

A language may be added before anyone has translated it. Its locale file holds every key
with an empty value, its plural file every count string with empty forms, and its code goes
in `AWAITING_TRANSLATION` (`scripts/translations/locale_variants.py`). An empty value is left
out of the pack, so the UI shows English, and Weblate lists it as untranslated. The coverage
gates require such a language's keys but not its values, and the glossary does not wait for
its terms. Remove the code once the file is complete.

### Glossary

`translations/GLOSSARY.md` pins the canonical rendering of recurring terms. The same
selection exports as one multilingual TBX file for Weblate's glossary:

```bash
.venv/bin/python scripts/translation_sync.py glossary --tbx /tmp/helixscreen-glossary.tbx
```

Upload it to each language of the project's `glossary` component. The prose in
`GLOSSARY.md` (the position-noun rules, the loanword policy) does not travel with the TBX
file; the glossary component's description links to it.

### What a Weblate pull request must also carry

Weblate edits `translations/*.yml` only. The XML packs the build compacts
(`ui_xml/translations/*.xml`) are generated from them and checked in, and
`qc_translation_packs_fresh` fails any pull request whose packs are behind its YAML. So a
Weblate pull request is red on that one gate until someone regenerates the packs. The step,
once per pull request, after review:

```bash
gh pr checkout <N>                      # the Weblate pull request
make translations                       # regenerates ui_xml/translations/*.xml
git commit -m "chore(i18n): regenerate packs for the Weblate update" -- ui_xml/translations
git push                                # to the pull request's branch
```

The commit changes only the packs of the languages Weblate touched, plus `translations.xml`.
Weblate rebases its branch when it has new commits (`merge_style` is `rebase`), which drops a
commit it did not make; run the same commands again after each Weblate update.

**Branch or fork.** The component uses the GitHub app backend, which Weblate's documentation
describes as cloning, pushing translation branches and creating pull requests with an
installation token on the source repository. That means the pull request's branch lives in
this repository, not in a fork, and a workflow's token can push to it. The branch name and a
real pull request have not been seen yet (none existed on 2026-11-28), so no workflow is built:
a workflow that commits packs onto a branch Weblate rebases would race it, and its push
would not rerun the pull request's checks without a personal token. Decide once the first
Weblate pull request shows its branch; until then the manual step above is the process.

Every other gate runs on the pull request as on any other, with no configuration:
`qc_translation_files` (shape, `locale:` field, plural files), `qc_translation_fmt`
(format specifiers), `qc_translation_coverage`, `qc_base_locale` and `qc_cjk_fonts` all run
in the Code Quality workflow on every pull request to `main`. Whether Weblate's own
serialization stays inside the shape gate was measured, not assumed: a one-value edit
re-serialized through `canonical_text()` passes it and changes one line
(`tests/python/test_check_weblate_component.py`). That holds at `yaml_line_wrap` 65535; see
the table above.

### Changing the component or the project

Steps that remain with the maintainer, in order. `scripts/check_weblate_component.py --live`
also fails on a cleanup add-on, a language the filter hides (`en-GB`) and a read-only string
count other than one (`locale`); run it after each step and expect only the checkmark.

1. Upload the glossary TBX to the `glossary` component (see [Glossary](#glossary)); it
   holds no strings today. Its description links to `translations/GLOSSARY.md`.
2. Put the project URL in the "On Weblate" paragraph of
   [TRANSLATION_CONTRIBUTOR_GUIDE.md](TRANSLATION_CONTRIBUTOR_GUIDE.md#on-weblate) and the README
   when the project is ready to announce.
3. Merge the first Weblate pull request only after the packs commit above and a green Code
   Quality run.

## Build Pipeline

### Generator Script

`scripts/generate_translations.py` is the main pack generator. It reads all YAML files and produces the XML translation packs, which are checked in:

| Output | Path | Purpose |
|--------|------|---------|
| `translations.xml` | `ui_xml/translations/translations.xml` | Combined LVGL XML pack (all languages) |
| `<lang>.xml` | `ui_xml/translations/<lang>.xml` | Per-locale packs (`en.xml`, `de.xml`, `zh.xml`, …), the input of the compact packs |

These are the generator's only outputs. `make` then writes the compact packs from the
per-locale XML ([Compact packs](#compact-packs)).

### Makefile Integration

Translation generation is integrated into the build via `mk/translations.mk`:

```makefile
# Regenerate the XML packs if the YAML, the script or HELIX_LANG changes
$(TRANS_XML): $(TRANS_YAML) $(TRANS_SCRIPT) $(TRANS_VARIANTS) $(TRANS_LANG_STAMP)
    $(VENV_PYTHON_TRANS) $(TRANS_SCRIPT) $(TRANS_LANG_FLAG)

# Rewrite the compact packs if a per-locale XML or the writer changes
$(TRANS_HXTR): $(TRANS_XML) $(TRANS_PACK_INPUTS)
    python3 scripts/compact_translation_pack.py write ui_xml/translations
```

`translation-packs` (the phony name for `$(TRANS_HXTR)`) is a prerequisite of every goal that
runs or ships the app: `all`, the test binary, `make install`, every `release-*`, every
asset-copying `deploy-*` and `lab-payload`. The Android build runs the same writer
(`genTranslationPacks` in `android/app/build.gradle`), and CI jobs that run a binary built in
another job write them with `.github/actions/translation-packs`. Editing a translation and
running `make` is enough.

`HELIX_LANG` limits which locales a build packs; the stamp file forces a regeneration when it
changes.

Run manually with:

```bash
make translations
```

## Generated Files

### translations.xml

LVGL's native XML translation format. Each `<translation>` element maps a tag to translations in each language:

```xml
<?xml version="1.0" encoding="UTF-8"?>
<translations languages="de en en-GB es fr it ja ko nl pl pt ru sv tr uk zh">
  <translation tag="Cancel" de="Abbrechen" en="Cancel" es="Cancelar" fr="Annuler" .../>
  <translation tag="Save" de="Speichern" en="Save" es="Guardar" fr="Enregistrer" .../>
  <translation tag="Temperature" de="Temperatur" en="Temperature" es="Temperatura" .../>
</translations>
```

### Per-locale packs (`<lang>.xml`)

Alongside the combined `translations.xml`, the generator emits one pack per
locale (`en.xml`, `de.xml`, `zh.xml`, …). The build compacts each into a `.hxtr`
pack ([Compact packs](#compact-packs)); at runtime the app loads only the active
locale's compact pack via the locale loader (`src/core/translation_loader.cpp`,
`helix::ui::ensure_translation_loaded()` → `compact_pack::register_language()`),
so it never has to read every language up front. The app never reads the XML.

**English never loads a pack.** English tags ARE the English UI text, and
`lv_translation_get()` returns the tag unchanged when no pack matches, so
`ensure_translation_loaded()` skips the identity locale entirely (heap + lookup
scan savings - see `kIdentityLocale`). The hard consequence: **every key in
`translations/en.yml` must be its own English text.** A "semantic" key whose
value differs from the key (`pre_print_option.timelapse.label: Timelapse`)
renders as the raw dotted identifier in the English UI. If the English text already
exists as a tag, point the reference (C++ / XML / `printer_database.json`) at
the existing tag instead of adding a near-duplicate key.
`scripts/check_translation_identity.py` (wired into `quality-checks.sh`) fails
the build if `en.yml` ever grows a non-identity entry.

**One English word, two meanings.** A tag has one translation per language, so
"Neutral" the buffer position and "Neutral" the LED white tone would share one.
The sense that needs its own word takes a context key: a lowercase context, a bar,
then the English text (`buffer|Neutral`). C++ looks it up with
`helix::ui::tr_context("buffer|Neutral")` (`include/translation_loader.h`), which
returns the text after the bar wherever no translation exists, English included.
The key is still identity in `en.yml`, the extractor reads `tr_context()` literals,
and Weblate shows the context in the source string; a translator writes only the
word. XML has no context form, so a two-sense word in XML text keeps the plain tag.

### Compact packs

Every XML pack repeats the English tags, about half its bytes, and the ESP32
firmware's `storage` partition cannot hold them at all. So on every platform the
app loads compact packs, which `scripts/compact_translation_pack.py` writes from
each `<lang>.xml` (all but `en.xml` and `translations.xml`):

- `ui_xml/translations/_keys.hxtr`: every tag once, sorted.
- `ui_xml/translations/<lang>.hxtr`: string i translates key i; empty where the
  language has no value.
- `ui_xml/translations/_keys.<lang>.hxtr`: the own key table of a language
  translating under half the keys (en-GB), so choosing it never loads the shared one.

Both are a 16-byte header, then exactly `count` NUL-terminated UTF-8 strings:

| Bytes | Field |
|-------|-------|
| 0-3 | magic, `HXK1` (keys) or `HXV1` (values) |
| 4-7 | `count`, u32 little-endian |
| 8-11 | FNV-1a of the key table's body: pairs a value table with its key table |
| 12-15 | FNV-1a of this file's body |

```
_keys.hxtr  HXK1 | 7 | 8230d071 | 8230d071 | "%s" failed to load\0 Cancel\0 ...
qx.hxtr     HXV1 | 7 | 8230d071 | 6ec7206d | "%s" ne se charge pas\0 Annuler\0 ...
```

- Where they live: beside the XML in `ui_xml/translations/`, gitignored. `make`
  writes them there (`translation-packs`, [Makefile Integration](#makefile-integration)),
  so the dev run and every copy of `ui_xml/` (release zips, `make install`, the
  deploys, the APK) carry them. The ESP32 stager (`scripts/esp32_stage_assets.py`)
  writes its own set, without the CJK languages, into its staging tree.
- The writer decodes every pack it writes and compares it with the XML; any
  difference fails the build or the staging.
- Packages carry the packs and no translation XML. `compact_translation_pack.py ship`
  (release staging, `make install`) fails the package when a language with a locale
  file (`translations/*.yml`) has no XML or no pack, or its pack is damaged or differs
  from its XML, then deletes the XML; the deploys and the APK exclude it. `[translation]`
  fails when a selectable language has no pack in the tree.
- Installs that only add files (tar deploys, the Android extractor) can keep an own
  key table a language has outgrown. `register_language()` then falls back to
  `_keys.hxtr`, and the Android extractor clears `ui_xml/translations/` before each
  extraction.
- `ensure_translation_loaded()` registers the pair with
  `compact_pack::register_pack()` (`src/core/compact_translation_pack.cpp`) as an
  LVGL static pack. The file bytes are the strings, so nothing is copied; the
  key table is read once and indexed again for each language registered from it.
- A missing pack, or one that fails its hash, count or pairing, registers
  nothing: the loader logs an error and the UI stays English.
- A key without a value is left out of the pack, so the lookup falls back to the
  key, exactly as with the XML pack.
- Translations do not hot-reload: the XML hot reloader skips `translations/`, a
  locale registers once, and LVGL cannot remove a pack. Edit the YAML, run
  `make`, restart.

## XML Usage

### Static Text: the literal is the tag

A literal `text=` is its own translation key. The engine reads it as if
`translation_tag=` repeated it, so there is nothing to add:

```xml
<text_heading text="Temperature"/>
<ui_button text="Cancel" variant="secondary"/>
```

The same holds for a component's `*_tag` props: `label="Fans"` on a component
that declares `label_tag` implies `label_tag="Fans"`. `X_tag` pairs with `X`,
else with `X_text` (`primary_tag` with `primary_text`).

- **Write a tag only when it differs from the text**, e.g. a shorter key for a
  long label. A tag equal to its text fails
  `tests/python/test_explicit_tag_coverage.py`.
- **`translation_tag=""` opts out.** An explicit empty tag means "do not
  translate". Untranslated strings rarely need it: a key absent from the
  catalog renders as itself.
- **Nothing is implied** from a `$prop`, `#const` or `${}` value, beside
  `bind_text`, for a literal that cannot be a key (numbers, short punctuation,
  icon glyphs, identifiers: `should_skip_text()`), or for `options_tag` and
  `placeholder_tag` anywhere. Code replaces dropdown options and input
  placeholders at runtime, and a tagged widget restores its XML value on every
  language change, so write those two tags out where the value should translate.

The rule lives in `lib/helix-xml/src/xml/lv_xml.c#implied_tag_value` and its
Python twin `scripts/translations/extractor.py#implied_tag_value`, which the
extractor and the coverage gate both use. The key verdict is
`src/core/translation_loader.cpp#is_translation_key`, the engine's key
callback; `tests/python/test_implied_tags.py` and
`tests/unit/test_translation_loader.cpp` hold the two sides to the same
answers.

### Semantic Text Widgets

Use semantic text widgets (`text_heading`, `text_body`, `text_small`, `text_muted`) rather than raw `lv_label`:

```xml
<!-- ✅ Correct -->
<text_body text="Material"/>

<!-- ❌ Avoid -->
<lv_label text="Material" style_text_font="..."/>
```

### Dynamic Text with bind_text

For text that changes at runtime based on data, use `bind_text` with subjects instead of `translation_tag`:

```xml
<!-- Subject-bound text (NOT translated) -->
<text_body bind_text="printer_status_subject"/>

<!-- Temperature display from subject -->
<text_heading bind_text="nozzle_temp_display"/>
```

**Important:** `bind_text` and `translation_tag` serve different purposes:
- `translation_tag` - Static text that varies by locale
- `bind_text` - Dynamic text that varies by application state

### Text-input Placeholders with placeholder_tag

Text inputs translate their placeholder text via `placeholder_tag`, which
mirrors `translation_tag` on labels and is resolved through `lv_tr()` at parse
time:

```xml
<text_input placeholder_text="Search vendors..." placeholder_tag="Search vendors..."/>
```

The `form_field` component forwards the same attribute, so wrap a placeholder
the same way there:

```xml
<form_field placeholder="Enter network name" placeholder_tag="Enter network name"/>
```

As with `translation_tag`, the literal `placeholder_text` / `placeholder`
attribute is the English fallback, and the `*_tag` value is the YAML key to
look up.

## C++ Runtime API

Runtime translation goes through LVGL's native `lv_translation_*` API.

### Translating a string

Wrap a user-facing string literal in `lv_tr()`. It returns the active language's
string for that key, falling back to the English literal if there's no
translation:

```cpp
// Returns the localized string for the active language ("Cancel" in English)
const char* label = lv_tr("Cancel");

// Format strings: translate the format, then fmt::format with the args
std::string msg = fmt::format(lv_tr("Nozzle: {}°C"), temp);
```

Wrapping a C++ string literal in `lv_tr(...)` (or `fmt::format(lv_tr("..{}.."), arg)`
for format strings) is exactly how a C++ string becomes translatable - the
wrapped literal is also picked up by `make translation-sync`.

### Loading a locale and changing language

The active locale's pack is loaded on demand and made active. The locale loader
registers the locale's compact pack, and `lv_translation_set_language()` switches
the active language for all `lv_tr()` lookups:

```cpp
// In system_settings_manager.cpp / application.cpp
helix::ui::ensure_translation_loaded(lang);   // registers ui_xml/translations/<lang>.hxtr
lv_translation_set_language(lang.c_str());     // switch active language
lv_obj_invalidate(lv_screen_active());         // refresh visible UI
```

See `src/core/translation_loader.cpp` for the loader, which tracks which
locales have already been registered so a pack is parsed at most once.

## Plural Rules

Plural forms follow the [CLDR standard](https://unicode-org.github.io/cldr-staging/charts/latest/supplemental/language_plural_rules.html).

### Categories

| Category | Typical Usage |
|----------|---------------|
| `zero`   | Zero items (some languages only) |
| `one`    | Singular (1 item, or special cases) |
| `two`    | Dual (exactly 2, some languages) |
| `few`    | Paucal (2-4 in Slavic languages) |
| `many`   | Large numbers (5+ in Slavic languages) |
| `other`  | General plural / fallback |

### Language Examples

**English** (simple - one/other):
- 1 → one ("1 item")
- 0, 2, 3... → other ("0 items", "2 items")

**French** (0/1 singular):
- 0, 1 → one ("0 élément", "1 élément")
- 2, 3... → other ("2 éléments")

**Russian** (complex - one/few/many/other):
- 1, 21, 31... → one ("1 элемент")
- 2-4, 22-24... → few ("2 элемента")
- 5-20, 25-30... → many ("5 элементов")
- Decimals → other

### How plurals resolve at runtime

A count string in C++ names both English forms and the count, and formats the result with
the same arguments whichever form comes back:

```cpp
#include "i18n_plural.h"

snprintf(buf, sizeof(buf), helix::ui::tr_plural("1 day ago", "%lu days ago", days), days);
fmt::format(fmt::runtime(helix::ui::tr_plural(nullptr, "{} critical issues", n)), n);
```

`helix::ui::tr_plural(one_key, other_key, n)` (`include/i18n_plural.h`) returns:

1. `lv_tr(one_key)` when `n == 1` and there is a singular key;
2. otherwise the `<other_key>_<category>` tag for `n`'s CLDR category in the active
   language, when that language's pack carries one;
3. otherwise `lv_tr(other_key)`.

The generator joins each locale file with its plural file (`plural_forms.with_plural_forms()`)
and flattens every resulting plural dictionary into those tags: `other` becomes the plain
`other_key` tag, and every other category becomes `<other_key>_<category>` (`"{} prints_few"`).
A dictionary without `other`, or with a category outside `zero one two few many other`, fails
generation. Locales with flat strings get no variant tags and keep their one/other behavior.

The category comes from `helix::ui::plural_category(lang, n)`, CLDR's integer rules for
every shipped language: `ja`/`ko`/`zh` are always `other`; `en`/`de`/`nl`/`sv`/`tr` are `one` for 1; `es`/`it`
are `one` for 1 and `many` for exact millions; `fr`/`pt` are `one` for 0 and 1 and `many` for
exact millions; `ru` and `uk` are `one` for 1, 21, 101..., `few` for 2-4, 22-24..., `many` otherwise; `pl` is `one` for exactly 1, `few` for 2-4, 22-24... (not 12-14), `many` otherwise. A
new language needs its rule there.

Both keys must be string literals: `make translation-sync` extracts them from the
`tr_plural(` call, and `scripts/check_translation_format_specifiers.py` checks every plural
form against the format it replaces.

## Developer Workflow

### Adding New Translatable Strings

1. **Add the literal to XML** (the literal is its own tag; see "Static Text" above):
   ```xml
   <text_body text="New Feature"/>
   ```

2. **Extract to YAML files:**
   ```bash
   make translation-sync
   ```
   This scans XML and C++ and adds new keys to every YAML file: the English text in `en.yml`, an empty value (needs translation) in the others.

3. **Translate in YAML files:**
   Edit each `translations/*.yml` file to add proper translations:
   ```yaml
   # translations/de.yml
   "New Feature": "Neue Funktion"

   # translations/fr.yml
   "New Feature": "Nouvelle fonctionnalité"
   ```

   When translating a recurring domain term, reuse the rendering in
   `translations/GLOSSARY.md` for that language. For terms not in the glossary,
   grep the target `translations/<lang>.yml` and reuse the dominant existing
   rendering - never coin a new word for a concept that's already translated.

4. **Regenerate the XML translation packs:**
   ```bash
   make translations
   ```

5. **Rebuild and test:**
   ```bash
   make && ./build/bin/helix-screen --test -vv
   ```

### Preview Changes Before Sync

```bash
make translation-sync-dry-run
```

This shows what keys would be added without modifying files.

## Makefile Targets

| Target | Description |
|--------|-------------|
| `make translations` | Regenerate the XML translation packs from YAML, then the compact packs |
| `make translation-packs` | Write the compact packs (`*.hxtr`) from the XML; `make` runs it when an XML changes |
| `make translation-sync` | Extract strings from XML and C++, merge new keys to YAML |
| `make translation-sync-dry-run` | Preview sync without modifying files |
| `make translation-coverage` | Show translation coverage statistics |
| `make translation-glossary` | Regenerate `translations/GLOSSARY.md` from the YAML |
| `make translation-normalize` | Rewrite `translations/*.yml` into the shape Weblate writes (see [Weblate](#weblate)) |
| `make translation-obsolete` | Find translation keys not referenced anywhere |

### How `obsolete` decides a key is unused

Extraction and obsolete-detection ask opposite questions, so they use different
oracles:

- **`sync`** asks *"should this string be translated?"* It is tuned for
  **precision** - the `lv_tr()` / `text="…"` patterns in `scripts/translations/extractor.py`
  keep junk (subject names, hex colors, numbers) out of the YAML.
- **`obsolete`** asks *"is this key mentioned at all?"* It is tuned for
  **recall** - `collect_referenced_strings()` in `scripts/translations/obsolete.py`
  scans `src/`, `include/`, `ui_xml/`, `assets/`, `config/`, and `tests/` for the
  key as a delimited literal (a complete C/JSON string, an XML attribute value,
  or an XML text node).

Using the precision-tuned extractor as the usage oracle reports live keys as
dead, because keys reached *indirectly* are invisible to it:

| Indirect pattern | Example |
|------------------|---------|
| Tag in a struct initializer, resolved via `lv_tr(var)` | tour titles/bodies in `src/ui/tour/tour_steps.cpp` |
| Tag stored as JSON data | pre-print option labels in `assets/config/printer_database.json` |
| Label text declared in a header | `include/ui_panel_controls.h` |

Matching is deliberately **delimited, not substring** - otherwise the word
`Unlink` inside a code comment would count as a use of the `Unlink` key and hide
a genuinely dead entry. The scan errs toward reporting a reference: a key that
also appears in an unrelated log message just leaves a stale entry behind,
whereas a missed reference deletes a string users see.

Two categories are reported obsolete **by design**:

- Strings that live only in a dev/test panel carrying an `<!-- i18n: skip-file -->`
  marker: the marker opts the file out, so its strings should not be keys.
- Strings containing a literal `\n` (multi-line dropdown option labels), which
  `should_skip_text()` does not extract.

The generated packs under `ui_xml/translations/` are excluded from the scan;
they list every key by definition and so can never prove usage.

If a key is being wrongly reported, prefer making the reference visible (or add
an `// i18n:` note explaining the indirection, as in `tour_steps.cpp`) over
re-adding it after a delete.

## Temperature Units, Date Order and Region Defaults

Two display settings sit beside the language: the temperature unit and the date order. Neither changes what the printer or the config stores.

### Temperature unit

Every temperature in state, settings and G-code stays in Celsius. Only what is shown and what is typed crosses `include/core/temperature_units.h`: `helix::units::to_display_temp()` and `format_display_temp()` for readings, `display_temp_to_celsius()` for a typed target, `to_display_temp_delta()` for a band or a rate (a difference scales and has no offset), and `temp_axis_ticks()` for a graph axis, whose Fahrenheit ticks fall on round values. Both directions round with `std::lround`. New temperature UI calls these and never converts by hand.

The setting is `/display/temp_unit` (0 Celsius, 1 Fahrenheit), owned by `DisplaySettingsManager` (`src/settings/display_settings_manager.cpp#set_temp_unit`) and shown as a row in Settings > Appearance. A change sets the process-wide display unit, updates the `settings_temp_unit_symbol` subject that XML labels bind for their "(°C)" suffix, refreshes the preset labels, and calls `units::publish_temp_unit()`.

A string formatted in C++ from a cached Celsius value keeps its unit until its owner formats it again. `include/core/temp_unit_subject.h` is the trigger for that: `helix::ui::observe_temp_unit_change(owner, on_change)` runs `on_change` only when the unit really changes, never on registration, and queues it so it runs on the main thread. A panel, widget or state object that caches formatted temperature text observes it and reformats (examples: `src/ui/controls/temperature_service.cpp`, `src/printer/printer_temperature_state.cpp`, `src/ui/panel_widgets/nozzle_temps_widget.cpp`). The printer's own temperature subjects are not touched by a unit switch, so their observers do not fire.

### Date order

`/display/date_format` holds 0 for day-month-year, 1 for month-day-year and 2 for year-month-day. `src/settings/locale_formats.cpp#get_date_pattern` takes the arrangement from the saved order and falls back to the language's default while none is saved; the language still supplies day and month names and the punctuation German writes. The order is kept in an atomic (`saved_date_format()` in `include/region_defaults.h`) because dates are also formatted off the main thread. The row lives in Settings > Language & Time, and `DisplaySettingsManager::on_language_changed` updates it while it still follows the language.

### Region defaults and the wizard step

`src/settings/region_defaults.cpp#region_defaults` turns a language and an IANA timezone into the defaults: a United States zone reads Fahrenheit and month-first, every other zone reads Celsius, an English speaker in a known non-US zone writes the day first, and with no zone the language alone decides the date order (Chinese and Japanese year first, US English month first, British English and the other languages day first). The same table answers the clock: `default_24h_clock_for_language()` is 12-hour for US English and 24-hour for every other offered language, British English included. `/display/time_format` follows it the way the date order follows the language: while nothing is saved, `DisplaySettingsManager` (`src/settings/display_settings_manager.cpp#follow_language_clock`) sets the clock subject to the language's format at startup and on every language change without saving it, so the Settings row and the wizard's row both show it. A pick on either row saves it and stops it following. `helix::locale::locale_default_24h()` reads the same table.

The setup wizard's Region & Units step (`src/ui/wizard/ui_wizard_region_units.cpp`, `ui_xml/wizard_region_units.xml`) follows the Appearance step (UI Scale, theme and dark mode; `ui_wizard_appearance.cpp`), which follows Language. It offers timezone, 12 or 24-hour clock, date order, speed and flow units and temperature unit. Each row reuses its Settings twin's subject and callback, so there is one copy of the state. Picking a timezone applies the region defaults to the unit rows that still follow the region, meaning rows nobody had saved when the page opened and nobody has picked on it since. A pick on a row stops that row following the region. Both steps are skipped when a printer is added after the first run, because every row is global.

## Key Files Reference

| File | Purpose |
|------|---------|
| `translations/*.yml` | Source translation files (one per language or regional variant) |
| `translations/plurals/*.yml`, `scripts/translations/plural_forms.py` | Plural forms other than `other`, kept out of Weblate's file mask |
| `scripts/translations/locale_variants.py`, `include/core/locale_code.h` | Regional variants: base language, pack merge, coverage inheritance |
| `translations/GLOSSARY.md` | Canonical per-language renderings of recurring terms (generated) |
| `scripts/check_translation_files.py` | Locale files in Weblate's shape, `locale:` matching the file name, no plural mapping in a locale file, plural files that fit their locale file |
| `scripts/generate_translations.py` | Main pack generator |
| `scripts/translation_sync.py` | String extraction, sync, and glossary tool |
| `scripts/translations/` | Support modules for sync tool |
| `mk/translations.mk` | Makefile integration |
| `ui_xml/translations/translations.xml` | Generated combined LVGL XML pack |
| `ui_xml/translations/<lang>.xml` | Generated per-locale packs, the compact packs' input |
| `scripts/compact_translation_pack.py`, `scripts/translation_packs.py` | Compact pack writer, checker and the "which files get a pack" rule |
| `ui_xml/translations/*.hxtr` | Compact packs the app loads (build output, gitignored) |
| `src/core/compact_translation_pack.cpp` | Compact pack reader |
| `src/core/translation_loader.cpp` | Per-locale pack loader (`ensure_translation_loaded()`) |
| `include/core/temperature_units.h`, `include/core/temp_unit_subject.h` | Celsius/Fahrenheit conversion and the unit-change observer |
| `include/region_defaults.h`, `src/settings/region_defaults.cpp` | Region defaults for temperature unit and date order |
| `src/application/application_startup.cpp` | Translation startup / language switching |
| `src/settings/system_settings_manager.cpp` | Locale switching (`ensure_translation_loaded()` + `lv_translation_set_language()`) |

## Troubleshooting

### Translation not appearing

1. Check the key exists in `translations/en.yml`
2. Verify `translation_tag` matches the key exactly
3. Run `make` (regenerates the XML and the compact packs) and restart the app
4. A log line `No usable translation pack` means the language's `.hxtr` is missing: `make translation-packs`

### Missing translation warning

The generator warns about keys missing in non-English locales:
```
WARNING: Missing 'New Feature' in de
WARNING: Missing 'New Feature' in fr
```

Fill in missing translations in the appropriate YAML files.

### CJK text renders as tofu

The runtime CJK fonts (`assets/fonts/cjk/*.bin`, one per pixel size, shared by every weight) are subset to the characters `scripts/translations/cjk_charset.py` finds in the translations, C++ sources, XML layouts and `assets/config/printer_database.json`; this includes Hangul in `translations/ko.yml`. `scripts/check_cjk_font_staleness.sh` (run by the commit hook) fails when that set holds a character the baked manifest lacks, and `make regen-text-fonts` fixes it. The first-run language chooser renders before any `.bin` loads, from the compiled `.c` fonts, so its characters must also be in `WIZARD_CJK` in `scripts/regen_text_fonts.sh`; the same gate enforces that (#1622).

Print filenames are user text, so they get a second, larger set whatever the UI language (#2093). `scripts/translations/cjk_filename_fonts.py` defines it from `include/core/cjk_ranges.inc`, the ranges `contains_cjk()` detects: every codepoint of an `ALL` range (CJK punctuation, kana, fullwidth ASCII, halfwidth katakana), and from a `LISTED` range only level 1 of the Table of General Standard Chinese Characters (`scripts/translations/hanzi_level1.txt`, 3,500 hanzi) and the Joyo kanji (`joyo_kanji.txt`, 2,136). Traditional-only hanzi and rarer kanji render as boxes. The bins under `assets/fonts/cjk/filename/` hold only the part of that set the translation bins lack, one per pixel size that `font_body`, `font_small` or `font_xs` (the `text_body`, `text_small` and `text_xs` widgets every filename label is) takes at any breakpoint and any UI scale. The scale steps a face up through `DisplayMetrics::scaled_font_name()`; `scripts/translations/font_scale_reach.txt` lists what each face can become, and `[display_metrics]` fails when it disagrees with that function. A scaled face is adopted only when AssetManager registers it at the breakpoint: `scripts/translations/registered_text_fonts.txt` lists those names per breakpoint, written from `AssetManager::text_font_names_for_breakpoint()` (the registration table in `src/application/asset_manager.cpp`) and pinned by `[font_tier]`. `HELIX_UPDATE_GOLDEN=1` rewrites either file. Nothing loads until a filename containing CJK is formatted for display: `strip_gcode_extension()` and `get_display_filename()` in `include/core/gcode_filename.h` call `note_displayed_filename()`, as do the sites that show a raw name (a folder, a history row), and the hook `init_cjk_fonts()` (`src/application/cjk_filename_glyphs.cpp`) registers makes `CjkFontManager::ensure_filename_glyphs()` chain each size's filename bin behind a translation bin of the same size. A load then refreshes every object's style, so a label laid out before it, measured with missing glyphs, measures and wraps its text again. `check_cjk_font_coverage.py` fails when a size has no bin, a character of the set is in neither bin, or a listed character lies outside every `LISTED` range, and `platform_manifest.py prune-assets` ships a fixed panel only the sizes its breakpoint reaches at any scale in a build of its font tier. The ESP32 build (`HELIX_HAS_CJK=0`) loads none of it.

### Hangul in user text

File names, printer names, spool and macro names can all hold Korean, in any UI language. `assets/fonts/cjk/hangul/` carries one bin per pixel size, shared by every weight: the 2,350 syllables of KS X 1001 and the compatibility jamo (`scripts/translations/hangul_fonts.py`; `scripts/regen_hangul_fonts.sh` bakes only these). Rarer syllables render as boxes. The set is separate from the filename bins, so a Chinese or Japanese name loads no Hangul and a Korean one loads no hanzi.

No caller reports its text. `CjkFontManager::enable_hangul()` puts a stub font at the end of every face's fallback chain. Its range check passes every other codepoint through. The first Hangul codepoint LVGL asks it for loads that pixel size's bin, and the stub answers for it from then on; nothing is relinked, and the parent face keeps its line height and baseline. Only the main thread loads: a lookup on a draw thread (desktop SDL and iOS builds) returns not found, queues the load and refreshes styles so the text is laid out again. The bin is opened with LVGL's on-demand glyph loading (`dynamic_glyph_load`): the glyph table stays in memory, and each bitmap is read from the open file when it is drawn. A font stays loaded until `CjkFontManager::shutdown()`.

A missing or unreadable bin leaves boxes and logs one warning. A size the package does not carry takes the nearest one below it, then above. The sizes come from the text styles that show user text at any UI scale; `platform_manifest.py prune-assets` ships a fixed panel only its own, and `check_cjk_font_coverage.py` fails when a size has no bin or a bin lacks a glyph.

macOS writes Korean file names as conjoining jamo, which nothing draws. `compose_hangul()` (`include/core/gcode_filename.h`) turns them into syllables in the display name; requests keep the file's own bytes. The ESP32 build (`HELIX_HAS_CJK=0`) has none of this.

### Plural form not working

1. Verify the call site uses `helix::ui::tr_plural()` with the plural key as a literal
2. Verify the forms sit under the plural (`other_key`) entry in `translations/plurals/<lang>.yml`
   and the locale file's value for that key (the `other` form) is not blank
3. Check the language has a rule in `helix::ui::plural_category()` (`src/core/i18n_plural.cpp`)
4. Check the regenerated `ui_xml/translations/<lang>.xml` carries the `<key>_<category>` tags
