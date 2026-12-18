// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/recovery_plan.h"

#include "core/text_io.h"
#include "version.h"

#include <algorithm>

namespace helix::recovery {

Plan plan(const BootFacts& facts) {
    Plan out;
    if (facts.request_present) {
        out.action = Action::InstallRequested;
    } else if (!facts.image_verifies || facts.state == SlotState::Invalid ||
               facts.state == SlotState::Aborted) {
        out.action = Action::Reinstall;
    } else {
        out.action = Action::BootMain;
    }
    // A download needs a network. A first boot after a flash (blank otadata, no request) sets one
    // up too, since the main app would start without any.
    const bool first_boot = out.action == Action::BootMain && facts.state == SlotState::NoEntry;
    out.provision_first = !facts.wifi_saved && (out.action != Action::BootMain || first_boot);
    return out;
}

namespace {

constexpr std::string_view kRecordMagic = "helix-install-1";

bool is_field(std::string_view s) {
    return !s.empty() && s.find('\n') == std::string_view::npos;
}

} // namespace

std::string encode_record(const InstallRecord& record) {
    if (!is_field(record.version) || !is_field(record.tag) || !is_field(record.image.file_name) ||
        !is_field(record.image.sha256) || record.image.size == 0) {
        return {};
    }
    std::string out(kRecordMagic);
    for (const std::string* f :
         {&record.version, &record.tag, &record.image.file_name, &record.image.sha256}) {
        out += '\n';
        out += *f;
    }
    out += '\n';
    out += std::to_string(record.image.size);
    return out;
}

std::optional<InstallRecord> decode_record(std::string_view text) {
    std::vector<std::string_view> lines;
    while (true) {
        const auto nl = text.find('\n');
        lines.push_back(text.substr(0, nl));
        if (nl == std::string_view::npos)
            break;
        text.remove_prefix(nl + 1);
    }
    if (lines.size() != 6 || lines[0] != kRecordMagic)
        return std::nullopt;
    for (std::size_t i = 1; i < 5; ++i) {
        if (lines[i].empty())
            return std::nullopt;
    }
    const auto size = text_io::parse_leading<unsigned long long>(std::string(lines[5]));
    if (!size || *size == 0 || std::to_string(*size) != lines[5])
        return std::nullopt;
    InstallRecord r;
    r.version = std::string(lines[1]);
    r.tag = std::string(lines[2]);
    r.image.file_name = std::string(lines[3]);
    r.image.sha256 = std::string(lines[4]);
    r.image.size = *size;
    return r;
}

namespace {

std::optional<version::Version> parsed(std::string_view v) {
    return v.empty() ? std::nullopt : version::parse_version(std::string(v));
}

} // namespace

ReinstallChoice choose_reinstall(const std::optional<InstallRecord>& good,
                                 std::string_view failed_version,
                                 const std::vector<ChannelHead>& heads, int same_version_retries) {
    ReinstallChoice out;
    if (good && good->version != failed_version) {
        out.source = ReinstallSource::GoodRecord;
        return out;
    }
    std::optional<version::Version> floor = good ? parsed(good->version) : std::nullopt;
    if (const auto failed = parsed(failed_version); failed && (!floor || *floor < *failed))
        floor = failed;
    const auto eligible = [&](const ChannelHead& head) {
        if (!head.version)
            return false;
        if (!floor)
            return true;
        const auto v = parsed(*head.version);
        return v && *v >= *floor;
    };
    for (const ChannelHead& head : heads) {
        if (eligible(head) && *head.version != failed_version) {
            out.source = ReinstallSource::Channel;
            out.channel = head.channel;
            return out;
        }
    }
    if (same_version_retries > 0)
        return out;
    for (const ChannelHead& head : heads) {
        if (eligible(head)) {
            out.source = ReinstallSource::Channel;
            out.channel = head.channel;
            return out;
        }
    }
    return out;
}

bool served_is_requested(const ota::Release& served, std::string_view version,
                         std::string_view sha256, std::uint64_t size) {
    return !version.empty() && served.version == version && served.app.sha256 == sha256 &&
           served.app.size == size;
}

std::vector<std::string> reinstall_channels(std::string_view saved) {
    std::vector<std::string> out;
    for (std::string_view c : {saved, std::string_view("stable"), std::string_view("beta")}) {
        if (!c.empty() && std::find(out.begin(), out.end(), c) == out.end())
            out.emplace_back(c);
    }
    return out;
}

} // namespace helix::recovery
