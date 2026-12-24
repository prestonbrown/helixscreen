// SPDX-License-Identifier: GPL-3.0-or-later
#include "system/request_note.h"

#include "translation_loader.h"
#include "version.h"

namespace helix::recovery {

namespace {

constexpr std::string_view kNotePrefix = "n1 ";

char code_of(UpdateNotice notice) {
    switch (notice) {
    case UpdateNotice::NoWifi:
        return 'w';
    case UpdateNotice::RolledBack:
        return 'r';
    case UpdateNotice::NoRelease:
        return 'n';
    default:
        return 's';
    }
}

std::optional<UnservedRequest> decode_request_note(std::string_view note) {
    if (note.size() < kNotePrefix.size() + 3 || note.substr(0, kNotePrefix.size()) != kNotePrefix)
        return std::nullopt;
    note.remove_prefix(kNotePrefix.size());
    UnservedRequest out;
    if (note[0] == 'w')
        out.notice = UpdateNotice::NoWifi;
    else if (note[0] == 's')
        out.notice = UpdateNotice::Stopped;
    else if (note[0] == 'r')
        out.notice = UpdateNotice::RolledBack;
    else if (note[0] == 'n')
        out.notice = UpdateNotice::NoRelease;
    else
        return std::nullopt;
    if (note[1] != ' ')
        return std::nullopt;
    out.version = std::string(note.substr(2));
    return out;
}

// version::parse_version reads "v1.2.0" (an app's git describe) and "1.2.0" (a request's) alike.
bool is_running(const std::string& version, std::string_view running_version) {
    const auto a = version::parse_version(version);
    const auto b = version::parse_version(std::string(running_version));
    return a && b ? *a == *b : version == running_version;
}

} // namespace

std::string encode_request_note(UpdateNotice notice, std::string_view version) {
    if (notice == UpdateNotice::None)
        return {};
    std::string out(kNotePrefix);
    out += code_of(notice);
    out += ' ';
    out += version;
    return out;
}

UnservedRequest unserved_request(std::string_view note,
                                 const std::optional<std::string>& request_version,
                                 std::string_view running_version) {
    UnservedRequest out;
    if (auto decoded = decode_request_note(note))
        out = *decoded;
    else if (request_version && !request_version->empty())
        out = {UpdateNotice::Stopped, *request_version};
    if (out.notice != UpdateNotice::None && is_running(out.version, running_version))
        return {};
    return out;
}

UnservedText unserved_text(UpdateNotice notice) {
    UnservedText out;
    if (notice == UpdateNotice::None)
        return out;
    switch (notice) {
    case UpdateNotice::RolledBack:
        out.message = TR_NOOP("Update to v{} was rolled back");
        out.detail = TR_NOOP("The screen lost power each time it started. Use a stronger power "
                             "supply before trying it again.");
        return out;
    case UpdateNotice::NoWifi:
        out.message = TR_NOOP("Update to v{} didn't run");
        out.detail = TR_NOOP("The updater couldn't join WiFi. Try again when it's back.");
        return out;
    case UpdateNotice::NoRelease:
        out.message = TR_NOOP("Update to v{} didn't run");
        out.detail = TR_NOOP("The updater couldn't download or verify the release. Try again "
                             "later.");
        return out;
    default:
        out.message = TR_NOOP("Update to v{} didn't run");
        out.detail = TR_NOOP("The updater stopped. Try the update again.");
        return out;
    }
}

} // namespace helix::recovery
