// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "json_fwd.h"

#include <memory>
#include <string>
#include <string_view>

namespace helix {

class IMoonrakerClient;

namespace bundle_console {

/// What a person types in Mainsail's or Fluidd's console.
inline constexpr std::string_view kCommand = "HELIX_DEBUG_BUNDLE";
/// The line the macro of that name in helix_macros.cfg prints.
inline constexpr std::string_view kMacroLine = "// HelixScreen: debug bundle requested";

/// What to type while Klipper reports an error or is shut down. It then refuses every
/// command it does not know without naming it, but still repeats an ECHO.
inline constexpr std::string_view kEchoCommand = "ECHO HELIX_DEBUG_BUNDLE=1";

/// Whether @p line is, whole and exactly, how Klipper answers kCommand (as a command it
/// does not know, upper-cased by Klipper and Kalico, or through the macro) or
/// kEchoCommand.
bool is_request(std::string_view line);

/// Whether the newest request in Moonraker's console history (server.gcode_store's result)
/// was sent to the printer by a client: its command stands before the answer. A line of a
/// print file is answered the same way and never listed as a command.
bool was_typed(const nlohmann::json& store);

/// @p text with only what a quoted G-code parameter can carry: letters, digits, spaces
/// and plain punctuation. Everything else, line breaks above all, is dropped.
std::string plain_text(std::string_view text);

/// The G-code that prints @p text in the printer's console: RESPOND where Klipper has
/// its [respond] section, else ECHO, which every Klipper has and which repeats its own
/// command line.
std::string reply_gcode(std::string_view text, bool has_respond);

} // namespace bundle_console

/**
 * @brief Sends a debug bundle when HELIX_DEBUG_BUNDLE is typed in the printer's console
 *
 * For a screen that is frozen or black: the request arrives on the WebSocket thread, the
 * bundle is made and sent on an HttpExecutor worker, and the answers go back to the
 * console as G-code. Nothing waits for the UI thread without a bound.
 *
 * Only live console lines start one. The console history Moonraker keeps
 * (server.gcode_store) is then asked whether somebody typed it: a print file that holds
 * the line sends nothing.
 *
 * Construct and destroy on the main thread.
 */
class BundleConsoleCommand {
  public:
    explicit BundleConsoleCommand(IMoonrakerClient* client);
    ~BundleConsoleCommand();

    BundleConsoleCommand(const BundleConsoleCommand&) = delete;
    BundleConsoleCommand& operator=(const BundleConsoleCommand&) = delete;

    /// The client, as the worker reaches it: gone once this object is.
    struct Link;

  private:
    std::shared_ptr<Link> link_;
};

} // namespace helix
