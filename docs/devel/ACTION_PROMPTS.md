# Action Prompts (Developer Guide)

How HelixScreen turns Klipper's `// action:prompt_*` console lines into an interactive dialog or panel, what
the parser accepts, and how to extend it.

Klipper macros raise a prompt by echoing protocol lines through `RESPOND`:

```
RESPOND TYPE=command MSG="action:prompt_begin Filament Change"
RESPOND TYPE=command MSG="action:prompt_text Please load filament"
RESPOND TYPE=command MSG="action:prompt_button Continue|RESUME|primary"
RESPOND TYPE=command MSG="action:prompt_show"
```

Moonraker forwards each echoed line to clients as `notify_gcode_response`. HelixScreen parses
them, shows an `ActionPromptModal`, and sends the tapped button's gcode back to Klipper. The
protocol itself is Klipper's: [G-Codes: action commands](https://www.klipper3d.org/G-Codes.html#action-commands).

---

## Key Files

| File | Purpose |
|------|---------|
| `include/action_prompt_manager.h` | `PromptButton`, `PromptData`, `ActionPromptManager` (parser + state machine, static cross-TU accessors) |
| `src/printer/action_prompt_manager.cpp` | Line parser, button-spec parser, command handlers, test prompt helpers |
| `include/action_prompt_modal.h` | `helix::ui::ActionPromptModal` (a `Modal` subclass), `ActionPromptOverlay`, `PromptContent` and `report_action_prompt_gcode_failure()` |
| `src/ui/notify/action_prompt_modal.cpp` | Builds text labels and buttons from `PromptData`, button layout, color mapping, click handling |
| `ui_xml/action_prompt_modal.xml` | Dialog shell: title, one scroll area holding the body, footer row |
| `ui_xml/action_prompt_overlay.xml` | Panel shell for a prompt whose card would scroll: title bar, scroll area, pinned footer |
| `ui_xml/components/action_prompt_body.xml` | The body of both: severity icon, text, AFC fault diagram, button rows |
| `ui_xml/action_prompt_button_row.xml` | One row of regular buttons: a button group, or a run of ungrouped buttons |
| `src/application/gcode_response_routing.cpp#attach` | Wiring: creates manager and modal, registers the `notify_gcode_response` handler, sends button gcode and `prompt_end` |
| `src/application/application_sdl_shortcuts.cpp` | `A` and `N` keys raise a test prompt and a test notification in `--test` |
| `src/application/demo_overlays.cpp` | `ctl demo action-prompt-worst`, `action-prompt-many`, `action-prompt-hex`, `action-prompt-zmod` and `action-prompt-afc-cal` |
| `src/printer/ams_backend_mock.cpp#execute_device_action` | Mock AFC calibration wizard that injects a full prompt sequence |
| `tests/unit/test_action_prompt.cpp` | Parser, button spec, state machine, callbacks, static accessors, line sink, `closed_on_screen()` for every close kind |
| `tests/unit/test_action_prompt_dismiss.cpp` | Empty-gcode button closes without sending; which closes reach the dismiss callback |
| `tests/unit/test_action_prompt_modal_layout.cpp` | Wrap, one-row and grid button layouts, a row per button group, scrolling with the footer on the card, color tokens |
| `tests/unit/test_action_prompt_modal_stress.cpp` | Rapid show/hide, reuse across prompt shapes (hidden tag) |

The modal mechanics (backdrop, `ModalStack`, `on_show`/`on_hide`, the chrome height budget) are
the shared ones in [MODAL_SYSTEM.md](MODAL_SYSTEM.md) and are not repeated here.

---

## Architecture

```
Klipper macro: RESPOND TYPE=command MSG="action:prompt_..."
  |
  v
Moonraker  notify_gcode_response  ["// action:prompt_begin Filament Change", ...]
  |
  v  (WebSocket thread)
GcodeResponseRouting::attach handler "action_prompt_manager"
  |  make_line_sink(): drops non-action lines, defers the rest
  v  (main thread)
ActionPromptManager::process_line()
  |  parse_action_line()  -> {command, payload}
  |  parse_button_spec()  -> PromptButton
  |  IDLE -> BUILDING -> SHOWING -> IDLE, accumulates PromptData
  |
  +-- on_show(PromptData) ---> ActionPromptModal::show_prompt(lv_screen_active(), data)
  +-- on_close()          ---> ActionPromptModal::hide()
  +-- on_notify(text)     ---> ToastManager INFO toast, 5s
                                         |
                                         v  (main thread, button tap)
                          ActionPromptModal::choose(gcode) or ActionPromptOverlay::choose(gcode)
                                         |  gcode callback, then close
                                         v
                          IMoonrakerAPI::execute_gcode(gcode, ..., kMacroTimeoutMs)
                                         |  on error
                                         v
                          report_action_prompt_gcode_failure() -> "Macro failed: ..." toast

                          any close but the manager's own (button, backdrop, ESC)
                                         |  dismiss callback
                                         v
                          ActionPromptManager::closed_on_screen(PromptCloseKind)
                          -> true: GcodeResponseRouting sends prompt_end to Klipper
```

### Protocol lines to the manager

The handler accepts both shapes Moonraker's `params` can take, an array of strings or an array
whose first element is the array of strings, and feeds every string to the callable from
`ActionPromptManager::make_line_sink()`. The sink runs `parse_action_line()` on the calling thread,
drops anything that is not an action line, and defers the rest to the main thread through a token
of the manager's own `AsyncLifetimeGuard`, so lines still queued when the manager is destroyed are
skipped. Every state change, and every `on_show`/`on_close`/`on_notify` call, happens on the main
thread.

`AmsState::set_gcode_response_callback()` is pointed at the same sink, which is how a mock AMS
backend injects prompt lines without a Moonraker connection. Both registrations are
undone by `GcodeResponseRouting::detach_handlers()`, called from
`src/application/printer_session.cpp#teardown_printer_scope`, before the manager is destroyed.
The teardown rule for `notify_gcode_response` handlers is in
[architecture/12-system-services.md](architecture/12-system-services.md).

### Parsing

`ActionPromptManager::parse_action_line()` (`src/printer/action_prompt_manager.cpp#parse_action_line`)
skips leading spaces and tabs, requires the exact prefix `// action:` (case sensitive), takes the
command up to the next space or tab, and keeps everything after exactly one separator as the
payload.

Some firmware omits the space between command and payload. FlashForge/ZMOD sends
`// action:prompt_beginResumption interrupted!!!`. The parser recovers that by matching the token
against the known commands, longest first:

```cpp
// Every command the protocol defines, LONGEST FIRST so that a prefix match can
// never pick "prompt_button" out of "prompt_button_group_start".
constexpr std::string_view kActionCommands[] = {
    "prompt_button_group_start",
    "prompt_button_group_end",
    "prompt_footer_button",
    "prompt_button",
    "prompt_begin",
    "prompt_text",
    "prompt_show",
    "prompt_end",
    "notify",
};
```

A glued remainder that starts with `_` is not split, since that looks like a command this build
does not know rather than a title. A recovered line logs a warning at `[ActionPrompt]`.

`parse_button_spec()` (`src/printer/action_prompt_manager.cpp#parse_button_spec`)
splits on `|`:

| Spec | label | gcode | color | hex_color |
|------|-------|-------|-------|-----------|
| `OK` | `OK` | `OK` | empty | empty |
| `Continue\|RESUME` | `Continue` | `RESUME` | empty | empty |
| `Cancel\|CANCEL_PRINT\|error` | `Cancel` | `CANCEL_PRINT` | `error` | empty |
| `Retry\|\|warning` | `Retry` | `Retry` | `warning` | empty |
| `Dark\|GCODE_CMD_2\|ff5722` | `Dark` | `GCODE_CMD_2` | empty | `ff5722` |
| `_ \|CHANGE_ZCOLOR SLOT=1 ...\|21cc3d` | empty | `CHANGE_ZCOLOR SLOT=1 ...` | empty | `21cc3d` |
| `_\|CHANGE_ZCOLOR SLOT=1 ...\|primary\|F72224` | empty | `CHANGE_ZCOLOR SLOT=1 ...` | `primary` | `F72224` |

An empty gcode field falls back to the label, which is Klipper's convention. The third field is
either a named style or a hex fill color (`RRGGBB`, `#RRGGBB` or `#RGB`, anything
`helix::parse_hex_color` accepts), the form Fluidd, Mainsail and Z-Mod send (#1806). The fourth
field is the older spelling of the same fill; when it parses as a color it wins, and when it does
not it is ignored. A hex-filled button with a label made only of `_`, `-` and spaces has the label
cleared, and the modal draws it as a swatch: the tile stays the touch target and shows a circle of
the color, sized to the tile's shorter side and painted by the swatch painter
(`helix::ui::apply_swatch_color`), which adds the contrast edge when the color blends into the card.
Text on a hex fill takes the same contrast-adjusted text color as every other button.

### State machine

`ActionPromptManager` holds one `PromptData` and a `State`:

| State | Meaning |
|-------|---------|
| `IDLE` | No prompt. Only `prompt_begin` and `notify` do anything |
| `BUILDING` | After `prompt_begin`. Text, buttons and groups accumulate |
| `SHOWING` | After `prompt_show`. `on_show` has fired |

`closed_on_screen()` is how a close on the screen reaches the manager (see below). It never fires
`on_close`, and from any state but `SHOWING` it does nothing.

Rules worth knowing before writing a macro or a test:

- `prompt_text`, `prompt_button`, `prompt_footer_button` and the group directives are ignored
  unless the state is `BUILDING`. A button sent after `prompt_show` never appears.
- `prompt_show` without a preceding `prompt_begin` is ignored.
- `prompt_begin` while `SHOWING` fires `on_close` first, then starts the new prompt. That is how a
  multi-step macro replaces one dialog with the next.
- `prompt_end` from `BUILDING` discards the half-built prompt without any callback. From `SHOWING`
  it fires `on_close`. From `IDLE` it does nothing.
- `notify` is independent of the prompt state.
- Group IDs come from a counter that is not reset between prompts, so a `group_id` is unique for
  the life of the manager, not per prompt. Buttons outside a group have `group_id == -1`.

### Modal UI

A prompt is a dialog while its card holds it without scrolling at the current screen size, and a
slide-in panel (`ActionPromptOverlay`) when it would scroll (`prompt_opens_as_panel()`). It stays a
dialog while another dialog is up, which a panel would open behind. `ActionPromptModal` is the
owner of both forms and `PromptContent` builds both. Back, Home and a navbar tab on the panel are
a `UserDismiss`, `ctl reset` is `External`, `prompt_end` closes either form, and the panel comes
back after a lost connection sweeps it off or a screen (Print Status) is pushed over it unasked.

`on_show` and `on_close` run on the main thread, so the callbacks `GcodeResponseRouting::attach` installs show and hide
the modal directly. The manager's state and the modal's visibility change together, with no queued
step between them. The show callback also wakes a sleeping display.

`ActionPromptModal::show_prompt()` loads the data into `PromptContent` and presents it, as a
dialog or as a panel. The dialog and the panel get the severity's icon props (the danger octagon
for `severity == "error"`, the info glyph otherwise). `PromptContent::build()` sets the title
through `kModalTitleWidgetName` (the name the duplicate-title toast suppression looks up), adds one
`action_prompt_text_line` per text line, and builds the buttons from the `action_prompt_button` and
`action_prompt_swatch` components. Every button's click goes to `PromptContent::on_button_cb`, which
finds the owning panel or modal from the event and takes the button's gcode by its `index` in
`PromptData::buttons`. A click from a closed prompt's tree, which outlives its stack entry by a
timer pass, is ignored.

Button layout (`src/ui/notify/action_prompt_modal.cpp#create_buttons`):

- Regular buttons are split into rows (`split_button_rows`): each button group is a row of its
  own, and a run of ungrouped buttons between groups shares one. Each row is an
  `action_prompt_button_row` stacked in `button_container`.
- `choose_button_row_layout()` picks each row's layout from its measured width (a pure
  function, tested without widgets). Three or fewer buttons are content-sized and wrap
  (`row_wrap`). Four whose labels fit an even share make one non-wrapping row of equal cells.
  Five or more labeled buttons make a grid of equal cells, three across, or two when the widest
  label does not fit a third; a label wider than its cell ends in an ellipsis. Swatch rows keep
  one line of tiles.
- Text, the AFC diagram and the button rows sit in one scroll area, the frame's `dialog_body`.
  `fit_rows()` sizes grid cells and swatch tiles, then caps `dialog_body` at the 85% card cap
  less the header and footer, so a prompt with more buttons than the screen holds scrolls and
  its footer stays on the card.
- Footer buttons go in `footer_container`, full height, flex-grow 1. The dialog puts a divider
  between them, the panel does not. The footer is hidden when there are no footer buttons.
- Empty text and empty regular-button sections hide their containers.

Named colors map to theme tokens in `src/ui/notify/action_prompt_modal.cpp#get_button_color`:

| Klipper color | Theme token |
|---------------|-------------|
| `primary` or empty | `primary` |
| `secondary` | `secondary` |
| `info` | `info` |
| `warning` | `warning` |
| `error` | `danger` |
| anything else | `primary` (logged at debug) |

The label color comes from `theme_manager_get_contrast_adjusted_text()` against the final
background, so hex-colored tiles stay readable.

### Button gcode back to the printer

A tap plays `button_tap` and calls `choose()` on whichever form is showing. The dialog's is
`ActionPromptModal::choose()` in `src/ui/notify/action_prompt_modal.cpp`:

```cpp
void ActionPromptModal::choose(const std::string& gcode) {
    // An empty gcode is a dismiss affordance: close, send nothing (#1172).
    if (gcode.empty()) {
        spdlog::info("[ActionPromptModal] Dismiss button clicked (no gcode)");
        hide(ModalCloseReason::ButtonPress);
        return;
    }

    spdlog::info("[ActionPromptModal] Button clicked, gcode: {}", gcode);

    if (gcode_callback_) {
        gcode_callback_(gcode);
        button_sent_gcode_ = true;
    }

    hide(ModalCloseReason::ButtonPress);
}
```

`ActionPromptOverlay::choose()` applies the same rule and reports the close kind to the manager.

Wire prompts never reach the empty-gcode branch, because the parser already substituted the
label. Only `PromptData` built in C++ uses it.

The callback installed by `GcodeResponseRouting::attach` sends with `IMoonrakerAPI::kMacroTimeoutMs`
instead of the default request timeout, since prompt buttons routinely start long macros (heat,
cut, purge). Its error callback calls `report_action_prompt_gcode_failure()`, which raises
`Macro failed: <Klipper's message>`. That error callback is also what makes the request
caller-handled, so the `!!` GcodeError toast for the same rejection is suppressed; see
[RPC_ERROR_OWNERSHIP.md](RPC_ERROR_OWNERSHIP.md).

### Closing on the screen

The modal closes on every tap. Any close that is not the owner's own `hide()` (a button tap,
backdrop tap, ESC, a hot-reload rebuild, a `ctl reset`) calls the modal's dismiss callback from
`on_hide()` with a `PromptCloseKind`. The dismiss callback passes it to
`ActionPromptManager::closed_on_screen()`, which updates the state and returns whether to send
`prompt_end`, the way Mainsail does:

| Close | Manager | Sent to Klipper |
|-------|---------|-----------------|
| Button with a gcode (`ButtonWithGcode`) | ends | The button's gcode only |
| Button without a gcode, backdrop tap, ESC (`ButtonWithoutGcode`, `UserDismiss`) | ends | `RESPOND TYPE=command MSG="action:prompt_end"` (`ActionPromptManager::kPromptEndGcode`) |
| `ctl reset` or another sweep (`External`) | ends | nothing: the screen was cleared, the user did not answer the printer |
| Hot reload (`HotReload`, dev builds) | keeps `SHOWING`, re-shows the prompt from the rebuilt XML on a later tick | nothing |
| Firmware `prompt_end` or next `prompt_begin` | already `IDLE`/`BUILDING`; `on_close` hid the modal | nothing |

A button's macro is expected to end or replace the prompt itself, as with Mainsail. Sending
`prompt_end` after the button gcode would race that macro and could close the next prompt it
raises, so the button path only ends the prompt locally; the `prompt_end` the macro echoes then
finds the manager `IDLE` and does nothing. The `prompt_end` that HelixScreen sends is echoed back
the same way and also closes the prompt on any other connected client. Its send is log-only
(`caller_surfaces_errors=false`), so a rejection reaches the user through Klipper's `!!` line and
`GcodeErrorRouter`; see [RPC_ERROR_OWNERSHIP.md](RPC_ERROR_OWNERSHIP.md).

`closed_on_screen()` only acts from `SHOWING`, so a close that lands while the next firmware
prompt is being built leaves the manager's state alone. The `prompt_end` it sends is another
matter: Klipper echoes it after whatever the macro has already sent, so if the firmware raises a
new prompt right after the user's close, the echo can close that new prompt too. Mainsail has the
same race.

### Other code that reads prompt state

The static accessors let other translation units ask about the firmware prompt without owning the
manager. `GcodeResponseRouting::attach` registers the instance with `set_instance()`;
destroying the registered manager (`detach_handlers()`) clears it. `is_showing()` and `current_prompt_name()` read
only a title published by the registered manager, never the manager, so a reader on another thread
cannot race its destruction.

| Accessor | Used by | For |
|----------|---------|-----|
| `ActionPromptManager::is_showing()` | `src/printer/ams_backend_afc_status.cpp`, `src/ui/notify/recovery_modal_presenter.cpp#present`, `src/ui/ui_presentation_gate.cpp#dialogs_hold_off_touch_calibration` | Whether a firmware prompt is up. False once the user closed it on the screen. Holds off the touch calibration screen |
| `ActionPromptManager::current_prompt_name()` | the AFC backend and the recovery presenter | The title, e.g. AFC suppresses its toasts while a title containing `AFC` is showing |
| `ActionPromptManager::dismiss_active()` | `RecoveryModalPresenter::present` | Closes a firmware prompt the fault being shown repeats (`ErrorEvent::firmware_prompt`) or that a backend's `duplicates_firmware_prompt()` claims, once the recovery modal covers it. Main thread only |

The reverse order is handled in the show callback (`src/application/gcode_response_routing.cpp#attach`): a prompt that arrives while the recovery modal shows the fault it repeats (`RecoveryModalPresenter::stands_in_for_prompt`) is closed on this screen as an `External` close, so nothing is sent and the printer keeps it for its other clients. ZMOD's resume refusal and Creator 5 head runout are the cases today; [architecture/06-discovery-capabilities.md](architecture/06-discovery-capabilities.md) § "Error wording" has the table.

HelixScreen's own recovery faults show on a panel of their own, which shares the prompt's look:
`RecoveryModalPresenter` calls `show_fault()` with the fault's title, detail and recovery actions.
Those faults never go through the manager. The pipeline is in
[FILAMENT_MANAGEMENT.md](FILAMENT_MANAGEMENT.md) and the AFC fault diagram inside this modal is in
[FILAMENT_BACKEND_AFC.md](FILAMENT_BACKEND_AFC.md).

The AD5X IFS backend reads `action:prompt_button` lines independently, from its own gcode response
listener, to pick up slot colors from ZMOD's color menu. That is a separate consumer of the same
lines; see [FILAMENT_BACKEND_AD5X_IFS.md](FILAMENT_BACKEND_AD5X_IFS.md).

---

## Supported Directives

| Directive | Payload | Effect |
|-----------|---------|--------|
| `prompt_begin` | title | Starts a prompt, closing any prompt on screen |
| `prompt_text` | one line | Adds a wrapping text line (an empty payload gives a blank line) |
| `prompt_button` | button spec | Adds a regular button |
| `prompt_footer_button` | button spec | Adds a footer button |
| `prompt_button_group_start` | none | Following buttons get a shared `group_id` |
| `prompt_button_group_end` | none | Ends the group |
| `prompt_show` | none | Shows the modal |
| `prompt_end` | none | Closes the modal |
| `notify` | message | 5 second INFO toast, independent of any prompt |

Not supported:

- **Any other `action:` command**, including OctoPrint-style `action:pause`, `action:resume` and
  `action:cancel`, and any unrecognized `prompt_*`. These log `unknown command` at debug and are
  dropped.
- **Severity from the wire.** `PromptData::severity` (the red error icon) is only set by C++
  callers such as the recovery presenter. No directive sets it.

---

## Testing and Mock Knobs

```bash
make t F='[action_prompt]'                         # parser, state machine, layout, dismiss
./build/bin/helix-tests '[action_prompt][stress]'  # stress cases are hidden behind [.ui_integration]
```

`tests/unit/test_action_prompt.cpp` tests the manager only. Modal behavior is covered by the
layout, dismiss and stress files, which build a real modal.

In a running mock (`--test`):

| How | What you get |
|-----|--------------|
| `A` key (SDL window, test mode) | `trigger_test_prompt()`: all five colors, a Yes/No group on its own row and a Cancel footer button. Each button sends `RESPOND msg="..."` |
| `N` key (SDL window, test mode) | `trigger_test_notify()`: an `action:notify` toast |
| `HELIX_MOCK_AMS=afc`, then the AFC device action "Run Calibration Wizard" | The mock backend replays an `AFC Calibration` prompt through `AmsState`'s gcode response callback, with four grouped lane buttons, a "Calibrate All" button and a Cancel footer |
| `helix-screen ctl -s "$HELIX_SOCK" demo action-prompt-worst` | Tallest shape: AFC diagram, three wrapping text lines, three buttons and a footer, error severity. Used for the chrome budget in `ui_xml/action_prompt_modal.xml` |
| `helix-screen ctl -s "$HELIX_SOCK" demo action-prompt-many` | Seven material presets, laid out as a grid |
| `helix-screen ctl -s "$HELIX_SOCK" demo action-prompt-afc-cal` | `AFC_CALIBRATION`'s unit picker on a six-unit AFC, fed through `ActionPromptManager::process_line`: a grid of unit buttons and a two-button footer, the shape that overflows the card at 800x480 |
| `helix-screen ctl -s "$HELIX_SOCK" demo action-prompt-hex` | Third-field hex buttons and a Z-Mod swatch grid, built through `parse_button_spec` |
| `helix-screen ctl -s "$HELIX_SOCK" demo action-prompt-zmod` | Z-Mod's real color picker (#1806): its `// action:` lines, verbatim, fed through `ActionPromptManager::process_line` |

The `ctl demo` screens construct `PromptData` directly and skip the manager. `HELIX_MOCK_AMS` is
documented in [MOCK_ENVIRONMENT_VARIABLES.md](MOCK_ENVIRONMENT_VARIABLES.md); `ctl` in
[HELIXCTL.md](HELIXCTL.md).

Logs to grep with `-vv`: `[ActionPrompt]` (wiring, sends, `Closed on screen, sending prompt_end`, failures), `[ActionPromptModal]`
(show, buttons, clicks), `ActionPromptManager: command=` (every parsed line, debug).

---

## Extending

### Adding a directive

1. Add the command to `kActionCommands` in `src/printer/action_prompt_manager.cpp`, keeping the list
   longest first, or glued-command recovery can match the shorter prefix.
2. Add a branch in `ActionPromptManager::process_line()` and a private `handle_*` method. Decide
   which states it is valid in and ignore it elsewhere, like the existing handlers.
3. If it carries data the modal needs, add a field to `PromptData` or `PromptButton` and read it in
   `PromptContent::build()` or `create_button()`. `PromptButton` is built with
   positional aggregate initialization in tests and `demo_overlays.cpp`, so add new fields at the
   end.
4. Test the parse and the state rules in `tests/unit/test_action_prompt.cpp`, and anything visible
   in `test_action_prompt_modal_layout.cpp`, which builds a real modal.

### Adding a button color

Add the name to `get_button_color()` in `src/ui/notify/action_prompt_modal.cpp` and map it to an existing theme token. Do
not hardcode a color; the hex field already covers firmware-specified colors.

### Showing a prompt from C++

Do not feed fake `// action:` lines into the shared manager. That puts a HelixScreen dialog into
the firmware's prompt state, where `prompt_end` from Klipper would close it. Own an
`ActionPromptModal` and call `show_prompt()` with your own `PromptData`, as
`RecoveryModalPresenter` does. Give it a gcode callback, use an empty gcode for a pure dismiss
button, and pass `severity = "error"` for the error icon.

### Reacting to a firmware prompt

Use `ActionPromptManager::is_showing()` and `current_prompt_name()`. They are safe to call from
any thread: they read a title the main thread publishes with `std::atomic_store` on each state
change. A reader on another thread can see a value one transition old, so treat them as hints. If your feature replaces a backend's
own firmware dialog, implement `IFirmwarePromptDedup` (`include/ams_firmware_prompt_dedup.h`) rather than calling
`dismiss_active()` yourself. A firmware's console error with a dialog of its own names it on its wording row instead
(`Row::firmware_prompt`).
