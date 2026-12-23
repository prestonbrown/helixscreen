// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The K-Touch app hands an update to the recovery app as a request in NVS. When recovery gives
// the request up without installing it, it leaves a note for the app, which tells the user once
// and clears both. Both apps compile this; nothing here touches LVGL.

#include <optional>
#include <string>
#include <string_view>

namespace helix::recovery {

/// Why an update the user asked for did not run.
enum class UpdateNotice {
    None,       ///< nothing to report
    NoWifi,     ///< recovery could not join the saved network and started the app again
    NoRelease,  ///< recovery could not fetch the release's manifest or signatures, or they did
                ///< not verify, and started the app again
    Stopped,    ///< recovery gave the request up for another reason, or said nothing
    RolledBack, ///< the update's starts kept browning out: recovery put the last good release back
};

/// The note recovery stores for @p notice about the request for @p version.
std::string encode_request_note(UpdateNotice notice, std::string_view version);

struct UnservedRequest {
    UpdateNotice notice = UpdateNotice::None;
    std::string version;
};

/// What the app reports at its confirm: the stored @p note when it is one, else Stopped for a
/// request still stored (@p request_version) that recovery left without a note, else nothing.
/// Nothing either when the version is @p running_version, the app's own: that update did run.
UnservedRequest unserved_request(std::string_view note,
                                 const std::optional<std::string>& request_version,
                                 std::string_view running_version);

/// What the app shows for @p notice, as translation keys: pass each through lv_tr(). @c message
/// holds one `{}` for the version. Both null for UpdateNotice::None.
struct UnservedText {
    const char* message = nullptr;
    const char* detail = nullptr;
};
UnservedText unserved_text(UpdateNotice notice);

} // namespace helix::recovery
