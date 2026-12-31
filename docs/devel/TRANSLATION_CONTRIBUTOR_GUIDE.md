# Translation Contributor Guide

HelixScreen offers English, German, Spanish, French, Italian, Japanese, Korean, Polish, Portuguese, Russian, Turkish, Dutch, Swedish and Chinese, plus British English, a regional variant of English. Ukrainian is in the language list and waiting for its first translator.

This doc is for people who want to improve an existing translation, fix a bad one, or add a language that isn't there yet. You don't need to write any code. You do need to know the language you're translating into well enough to make judgment calls - especially around domain terminology (3D printing is vocabulary-heavy).

For the *implementation* of the translation system - how strings get from YAML to rendered pixels - read [TRANSLATION_SYSTEM.md](TRANSLATION_SYSTEM.md) instead.

---

## Current languages

| Locale | File | Status |
|---|---|---|
| `en` | `translations/en.yml` | Source of truth - English is the reference |
| `en-GB` | `translations/en-GB.yml` | British English: a regional variant of `en` (see below) |
| `de` | `translations/de.yml` | German |
| `es` | `translations/es.yml` | Spanish |
| `fr` | `translations/fr.yml` | French |
| `it` | `translations/it.yml` | Italian |
| `ja` | `translations/ja.yml` | Japanese |
| `ko` | `translations/ko.yml` | Korean |
| `pl` | `translations/pl.yml` | Polish |
| `pt` | `translations/pt.yml` | Portuguese |
| `ru` | `translations/ru.yml` | Russian |
| `tr` | `translations/tr.yml` | Turkish |
| `nl` | `translations/nl.yml` | Dutch |
| `sv` | `translations/sv.yml` | Swedish |
| `uk` | `translations/uk.yml` | Ukrainian (awaiting translation) |
| `zh` | `translations/zh.yml` | Chinese (Simplified) |

All files have identical keys (every key in `en.yml`, about 7,800 strings) and differ only in their translated values. If English adds a new string, `make translation-sync` propagates the key to every other language file with an empty value, which marks it as needing a translation. In a regional variant such as `en-GB.yml` an empty value means something else: the string inherits its base language's text.

---

## File format

Each file is YAML. A small sample from `en.yml`:

```yaml
locale: en
translations:
  "Retraction Settings": "Retraction Settings"
  "Retract Length": "Retract Length"
  "Speed of retraction movement": "Speed of retraction movement"
  "0.4-2mm direct drive, 4-6mm bowden": "0.4-2mm direct drive, 4-6mm bowden"
  "%u layers": "%u layers"
```

And the same keys in `de.yml`:

```yaml
locale: de
translations:
  "Retraction Settings": "Einzugeinstellungen"
  "Retract Length": "Einzugslänge"
  "Speed of retraction movement": "Geschwindigkeit der Rückzugsbewegung"
  "0.4-2mm direct drive, 4-6mm bowden": "0.4-2mm Direktantrieb, 4-6mm Bowden"
  "%u layers": "%u Schichten"
```

Rules:

- **The key is always the English source string.** Don't change it.
- **The value is the translated string** in the target language.
- **Format specifiers** (`%d`, `%u`, `%lu`, `%s`, `%.2f`, `{0}`, `{count}`) must be preserved exactly. Change their *position* to fit grammar if needed, but don't rename or remove them.
- **Trailing/leading whitespace** in the key is significant. `" elapsed · "` with the spaces is a different key than `"elapsed ·"`.
- **One line per string.** Keep each `key: value` pair on a single line, however long. The files are kept in the exact shape Weblate writes them in, and a check on every pull request names the first line that is not (`make translation-normalize` fixes it if you have the dev environment).

---

## Improving an existing translation

If a string is translated awkwardly, plainly wrong, or inconsistent with how that term is used elsewhere in HelixScreen, you can fix it. This is the most common contribution to HelixScreen and the lowest-friction one - you don't need to install anything, clone the repo, or run any commands. You can do the whole thing from your browser in a few minutes.

### On Weblate

HelixScreen's translations are on [Hosted Weblate](https://hosted.weblate.org/projects/helixscreen/), where you translate in a web form with the English text, the glossary and other languages' versions beside each string, and no YAML at all. Sign in, pick your language and start on any string. Weblate turns your work into a pull request against this repository, and a maintainer reviews and merges it like any other. A translation that drops or changes a format field such as `%d` or `{}` cannot be saved there.

Two kinds of string stay outside Weblate and are edited on GitHub instead:

- **Plural forms.** Weblate shows a count string's general (`other`) form like any other string. Its `one:` / `few:` / `many:` forms live in `translations/plurals/<lang>.yml`, which Weblate never sees; fix those in the file as described below.
- **British English** (`en-GB`) and any other regional variant. In a variant an empty value means "use the base language's text", which Weblate cannot express. See [Adding a regional variant](#adding-a-regional-variant).

### The fast path: fix one string on github.com

1. **Open the file for your language on GitHub.** Direct links:

   | Language | File |
   |---|---|
   | German | [translations/de.yml](https://github.com/prestonbrown/helixscreen/blob/main/translations/de.yml) |
   | Spanish | [translations/es.yml](https://github.com/prestonbrown/helixscreen/blob/main/translations/es.yml) |
   | French | [translations/fr.yml](https://github.com/prestonbrown/helixscreen/blob/main/translations/fr.yml) |
   | Italian | [translations/it.yml](https://github.com/prestonbrown/helixscreen/blob/main/translations/it.yml) |
   | Japanese | [translations/ja.yml](https://github.com/prestonbrown/helixscreen/blob/main/translations/ja.yml) |
   | Korean | [translations/ko.yml](https://github.com/prestonbrown/helixscreen/blob/main/translations/ko.yml) |
   | Polish | [translations/pl.yml](https://github.com/prestonbrown/helixscreen/blob/main/translations/pl.yml) |
   | Portuguese | [translations/pt.yml](https://github.com/prestonbrown/helixscreen/blob/main/translations/pt.yml) |
   | Russian | [translations/ru.yml](https://github.com/prestonbrown/helixscreen/blob/main/translations/ru.yml) |
   | Turkish | [translations/tr.yml](https://github.com/prestonbrown/helixscreen/blob/main/translations/tr.yml) |
   | Dutch | [translations/nl.yml](https://github.com/prestonbrown/helixscreen/blob/main/translations/nl.yml) |
   | Swedish | [translations/sv.yml](https://github.com/prestonbrown/helixscreen/blob/main/translations/sv.yml) |
   | Ukrainian | [translations/uk.yml](https://github.com/prestonbrown/helixscreen/blob/main/translations/uk.yml) |
   | Chinese | [translations/zh.yml](https://github.com/prestonbrown/helixscreen/blob/main/translations/zh.yml) |

2. **Click the pencil icon** ✏️ at the top-right of the file view. You'll need a GitHub account (free, takes two minutes). If you've never edited this repo before, GitHub will quietly fork it for you and drop you into an in-browser editor - there's nothing to set up.

3. **Find the string you want to fix.** Press <kbd>Ctrl</kbd>-<kbd>F</kbd> (<kbd>Cmd</kbd>-<kbd>F</kbd> on Mac) and search for the *English* version of what you saw on the screen. Each line looks like:

   ```yaml
     "Print Time": "Druckzeit"
   ```

   - **Left side** (the *key*) is the English source. **Don't change it.**
   - **Right side** (the *value*) is the current translation. **That's the only part you edit.**

4. **Edit the right-hand side only.** A few rules:
   - Keep the surrounding `"` quotes and the `:` separator.
   - Keep any format placeholders - `%d`, `%s`, `%u`, `%lu`, `%.2f`, `{count}`, `{0}` - exactly as they appear. You can *move* them in the string to fit your language's grammar, but don't rename or remove them.
   - Keep leading/trailing spaces inside the quotes if they're already there. They're usually deliberate (alignment, punctuation spacing).
   - A count string's `one:` / `few:` / `many:` forms are in `translations/plurals/<lang>.yml`, under the same key - see [TRANSLATION_SYSTEM.md § Plural Rules](TRANSLATION_SYSTEM.md#plural-rules).

5. **Scroll to the bottom** and find the "Commit changes" box. Fill it in:
   - **Commit title:** `i18n(<lang>): fix <short description>` - for example, `i18n(de): fix Print Time wording`.
   - **Extended description:** one sentence saying *why* the new wording is better, if it's not obvious. ("The old translation literally means 'pressure time'.") Skip if it's just a typo fix.

6. **Select "Create a new branch for this commit and start a pull request,"** then click **Propose changes**. GitHub walks you through opening the pull request - the defaults are fine. In the PR description, briefly mention:
   - Your relationship to the language (native speaker, fluent, professional translator).
   - Anything you weren't sure about and want a second opinion on.

7. **Submit and you're done.** A maintainer will review, rebuild locally to check the new string still fits on the screen, and merge. If something needs adjustment they'll comment on the PR - you can edit the same file again on your PR's branch and it'll update automatically.

That's it. No build, no clone, no command line.

### Fixing many strings in one pass

If you're doing a sweep - half a panel's worth of fixes, or a full re-pass over a language that feels stiff - the in-browser editor still works, but it gets tedious past a dozen edits. If you're comfortable with git:

```bash
git clone https://github.com/prestonbrown/helixscreen.git
cd helixscreen
# edit translations/<lang>.yml in your editor of choice
# commit, push to a branch on your fork, open a PR
```

Group changes into separate commits by panel or feature ("filament panel," "settings overlay," "wizard"). That makes review easier and lets a maintainer roll back one area without losing the rest if something turns out wrong.

If you don't want to set up git but still need to make a lot of edits, you can also download the file from GitHub, edit it locally in any text editor, and re-upload it through the github.com edit flow above by replacing the whole file's contents - though for very large changes a clone is genuinely easier.

---

## Adding a new language

If you want to add a language HelixScreen doesn't ship with yet:

A new language starts here in git, not on Weblate: the app needs a plural rule, a Settings entry and sometimes font coverage before the language can be selected (see [TRANSLATION_SYSTEM.md § Weblate](TRANSLATION_SYSTEM.md#new-languages)). If you would rather translate on Weblate, open an issue asking for the language; once a maintainer has added the empty file, it appears on Weblate ready to translate.

### Step 1: Copy `en.yml` to your new locale

```bash
cp translations/en.yml translations/<locale>.yml
```

Use the [ISO 639-1 code](https://en.wikipedia.org/wiki/List_of_ISO_639-1_codes) for `<locale>` - `pl` for Polish, `ko` for Korean, `nl` for Dutch, etc. For a regional variant of a language that already ships (`pt-BR` beside `pt`, `en-GB` beside `en`), follow [Adding a regional variant](#adding-a-regional-variant) instead: it is much less work.

### Step 2: Change `locale:` at the top

```yaml
locale: pl
translations:
  ...
```

### Step 3: Translate

Walk through every entry and replace the English value with the translated value - every key in the file.

This is a significant undertaking - realistically 10–20 hours for a solo translator who knows the domain well. Break it into sessions. Commit as you go so your work is never in a half-state.

### Step 4: Handle plural forms (if your language needs them)

Most entries are flat `"key": "value"` pairs. But for entries that describe a count of something, some languages need plural variants. HelixScreen asks for four of the [CLDR plural categories](https://cldr.unicode.org/index/cldr-spec/plural-rules): `one`, `few`, `many` and `other`. A `zero:` or `two:` form a language file carries is generated but never shown.

Count strings come as an English pair: a singular key (`"1 print"`) used for exactly one, and a plural key (`"{} prints"`) for every other count. In `translations/ru.yml` the plural key holds the `other` form, and `translations/plurals/ru.yml` holds the rest:

```yaml
# translations/ru.yml
"1 print": "1 печать"
"{} prints": "{} печати"   # other: used for any category you leave out

# translations/plurals/ru.yml
"{} prints":
  one: "{} печать"     # 21, 31, 101...
  few: "{} печати"     # 2-4, 22-24...
  many: "{} печатей"   # 0, 5-20, 25-30...
```

If your language has plural variation and the string is count-dependent, add the plural key with its extra forms to `translations/plurals/<lang>.yml` (start the file with `locale: <lang>` and `translations:`, like the locale file). Writing the whole `one:`/`other:` block into the locale file also works: `make translation-normalize` moves it there for you. Only keys the code passes to `helix::ui::tr_plural()` read the nested forms; ask in your PR if a count string you need is still a plain `lv_tr()`. See [TRANSLATION_SYSTEM.md § Plural Rules](TRANSLATION_SYSTEM.md#plural-rules) for which categories apply to your language.

Languages that need this most heavily: Russian, Polish, Arabic, Czech, and most Slavic languages. English, German, Spanish, French, and Italian get away with `one`/`other` only. Japanese and Chinese have no plural inflection at all - flat strings are fine.

### Step 5: Register the language in code

Registration lives in `src/settings/system_settings_manager.cpp` (the `kLanguageOptionsText` list and `language_code_to_index`) and `src/ui/wizard/ui_wizard_language_chooser.cpp` (the first-run language picker). Open a PR without these changes - we'll guide you through the small code additions during review. The YAML file is the heavy lift; the registration is a few lines.

---

## Adding a regional variant

A regional variant is a language that already ships, written the way one region writes it: British English beside English, Brazilian Portuguese beside Portuguese. The locale code is the language, a hyphen and the region's [ISO 3166 code](https://en.wikipedia.org/wiki/ISO_3166-1_alpha-2), in that case: `en-GB`, `pt-BR`.

A variant file holds every key, like any other locale, but **only the strings the region writes differently get a value. Leave every other value empty: an empty value inherits the base language's text.** That keeps the file honest (every value in it is a real regional difference) and means a new English string needs nothing from the variant until it has a regional spelling. `translations/en-GB.yml` is the worked example: about 240 values out of 7,800 keys.

1. Create `translations/<lang>-<REGION>.yml` holding every key of `en.yml` with an empty value, and set `locale: <lang>-<REGION>` at the top.
2. Fill in only the strings that differ. The same rules apply as for any translation: keep placeholders, G-code, Klipper and Moonraker names, product names, file names and units exactly as they are, and keep capitalization and punctuation the same as the base.
3. Register the code. A variant sits in `SystemSettingsManager`'s language list right after its base and is named in its own words, such as "English (UK)". [TRANSLATION_SYSTEM.md § Regional Variants](TRANSLATION_SYSTEM.md#regional-variants) lists the places, including the date order and clock defaults if the region's differ from the base language's.

The coverage report counts an inherited string as translated and shows how many the variant defines itself.

## What NOT to translate

Some strings must stay in English regardless of the target language:

- **Product names.** HelixScreen, Klipper, Moonraker, Spoolman, Mainsail, Fluidd, OrcaSlicer.
- **Material codes.** PLA, PETG, ABS, TPU, PA, ASA, PC.
- **Technical abbreviations used as standalone labels.** AMS, QGL, ADXL, PID, IFS, CFS, MCU, RPM.
- **URLs and domains.** `helixscreen.org`, `github.com/...`.
- **Universal terms.** OK, WiFi, USB.
- **G-code commands and parameter names.** `G28`, `SET_RETRACTION`, `RETRACT_LENGTH`.

If an English string is just "Klipper" or "OrcaSlicer" or "PLA", **copy it verbatim to your translation** - don't translate or transliterate.

If an English string *contains* a product name, translate the surrounding words and leave the product name as-is:

| English | Correct (German) | Wrong |
|---|---|---|
| `"Restarting HelixScreen..."` | `"HelixScreen wird neu gestartet..."` | `"Schraubenschirm wird neu gestartet..."` |
| `"Connect to Klipper"` | `"Mit Klipper verbinden"` | `"Mit Kleberer verbinden"` |

---

## Style and tone

HelixScreen's English source text aims for:

- **Short.** Touchscreen space is limited. A button label that's one word in English might be three in German - that's unavoidable, but don't add decoration.
- **Direct.** "Home printer" not "Click here to home the printer."
- **Power-user friendly.** The audience knows G-code. Don't dumb down technical terms - a 3D printing user understands "retraction," "bed mesh," "PID tune."
- **Neutral register.** No marketing voice. No "Awesome!" "Oops!" "Let's get you started!"

Match that register in your translation. If your language has a formal/informal `you` distinction (Sie/du, vous/tu), pick the register the existing translations use and stay consistent - check how other strings address the user and match them.

### Stay consistent with the glossary

`translations/GLOSSARY.md` is the canonical reference for how recurring HelixScreen terms (extruder, bed mesh, retraction, slot, …) are rendered in each language. It's generated from the YAML by `make translation-glossary` (or `python scripts/translation_sync.py glossary`).

**The rule, for every translator - human or agent:** reuse the glossary's term for a concept. For terms that aren't in the glossary, grep the target `translations/<lang>.yml` and reuse the dominant existing rendering. **Never coin a new word for a concept that's already translated somewhere in the file** - inconsistent terminology for the same thing is the most common quality problem in a large translation, and it's the easiest to avoid.

---

## Testing locally

You don't need a build setup to edit YAML. You do need a build to see your translation in action.

### Quick test (if you have the dev environment)

```bash
make                                 # rebuild with regenerated translation packs
./build/bin/helix-screen --test -vv  # run with mock printer
# Settings → Language & Time → Language → <your language>
```

### If you don't want to set up the full dev environment

Submit the PR without local testing. Note in the PR description that you didn't test-run it; a maintainer will do a rebuild-and-screenshot pass as part of review. This is a reasonable contribution shape - many of the current translations were accepted on good-faith review without local builds.

### What to look for when testing

- **Truncation.** Buttons and labels have fixed widths. If your translation is much longer than English, it may clip. Flag specific cases in the PR so we can either resize the widget or shorten the translation.
- **Wrong character set.** Chinese and Japanese need specific fonts loaded. If your text shows as tofu (□), that's a font issue - file an issue, don't try to fix it in the YAML.
- **Plurals behaving wrong.** If your language needed plural forms and a count displays wrong, double-check your CLDR category coverage.

---

## Submitting your contribution

1. **Make sure the YAML is valid.** A syntax error in one entry breaks the whole file. If you have `yamllint` available: `yamllint translations/<lang>.yml`.
2. **Commit with a clear message:**
   - For existing language improvements: `i18n(<lang>): improve <area> translations`
   - For a new language: `i18n: add <language> translation`
3. **Open a PR** on `prestonbrown/helixscreen`. In the description, mention:
   - What language / what area
   - Your qualifications (native speaker? professional translator? just fluent?)
   - Anything you were uncertain about and want a second opinion on
4. **Commit the regenerated artifacts too.** The source `translations/*.yml` plus the runtime XML packs (`ui_xml/translations/*.xml`) belong in the same PR - they're not gitignored because the running app loads them directly. If you changed any Chinese or Japanese strings, also commit the regenerated CJK runtime fonts (`assets/fonts/cjk/*.bin`) - that font is subset to exactly the characters used, so new glyphs need `make regen-fonts`. If you didn't run the build, note that and we'll regenerate during review.

Translations don't need to be complete in a single PR. If you want to translate a panel's worth of strings and submit, then do another panel next week, that's welcome. Partial translations are better than no translation.

---

## When you're stuck

- **Can't find a string in the YAML.** Confirm the key spelling is exact, including leading/trailing spaces and punctuation. Grep in English first to be sure the key exists.
- **Unsure about domain terminology.** Look at [Slic3r's translations](https://github.com/slic3r/Slic3r), [OrcaSlicer's](https://github.com/SoftFever/OrcaSlicer/tree/main/localization), or [Klipper3d.org](https://klipper3d.org) in your language to see how the community translates things. Consistency across the ecosystem is more important than individual stylistic preference.
- **Not sure if something should be translated.** Default to leaving product-sounding names in English and asking in the PR. It's easier to translate later than to un-translate.

---

## Related docs

- [translations/GLOSSARY.md](../../translations/GLOSSARY.md) - canonical per-language renderings of recurring terms; reuse these for consistency
- [TRANSLATION_SYSTEM.md](TRANSLATION_SYSTEM.md) - implementation internals (for developers modifying the translation system itself)
- [CONTRIBUTOR_GOTCHAS.md § Translations](CONTRIBUTOR_GOTCHAS.md#translations) - silent-failure traps when working with translations in code
- [CONTRIBUTING.md](../../CONTRIBUTING.md) - general contribution guide
