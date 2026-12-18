// SPDX-License-Identifier: GPL-3.0-or-later
#include "system/request_note.h"

namespace helix::recovery {

namespace {

constexpr std::string_view kNotePrefix = "n1 ";

char code_of(UpdateNotice notice) {
    return notice == UpdateNotice::NoWifi ? 'w' : 's';
}

std::optional<UnservedRequest> decode(std::string_view note) {
    if (note.size() < kNotePrefix.size() + 3 || note.substr(0, kNotePrefix.size()) != kNotePrefix)
        return std::nullopt;
    note.remove_prefix(kNotePrefix.size());
    UnservedRequest out;
    if (note[0] == 'w')
        out.notice = UpdateNotice::NoWifi;
    else if (note[0] == 's')
        out.notice = UpdateNotice::Stopped;
    else
        return std::nullopt;
    if (note[1] != ' ')
        return std::nullopt;
    out.version = std::string(note.substr(2));
    return out;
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
                                 const std::optional<std::string>& request_version) {
    if (auto decoded = decode(note))
        return *decoded;
    UnservedRequest out;
    if (request_version && !request_version->empty()) {
        out.notice = UpdateNotice::Stopped;
        out.version = *request_version;
    }
    return out;
}

} // namespace helix::recovery
