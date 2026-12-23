// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/recovery_plan.h"

#include "core/text_io.h"
#include "version.h"

#include <algorithm>

namespace helix::recovery {

namespace {

std::optional<version::Version> parse_release_version(std::string_view v) {
    return v.empty() ? std::nullopt : version::parse_version(std::string(v));
}

bool failed_start(SlotState state) {
    return state == SlotState::Aborted || state == SlotState::Invalid;
}

bool all_of(std::string_view s, bool (*pred)(char)) {
    return !s.empty() && std::all_of(s.begin(), s.end(), pred);
}

bool is_digit(char c) {
    return c >= '0' && c <= '9';
}

bool is_hex(char c) {
    return is_digit(c) || (c >= 'a' && c <= 'f');
}

// `git describe` past a tag appends "-<commits>-g<abbreviated sha>".
bool has_describe_suffix(std::string_view v) {
    const auto g = v.rfind("-g");
    if (g == std::string_view::npos || g == 0 || !all_of(v.substr(g + 2), is_hex))
        return false;
    const auto dash = v.rfind('-', g - 1);
    return dash != std::string_view::npos && dash < g &&
           all_of(v.substr(dash + 1, g - dash - 1), is_digit);
}

constexpr std::string_view kMainImagePrefix = "helixscreen-esp32-ktouch-main-v";

} // namespace

bool slot_intact(const BootFacts& facts) {
    return facts.image_verifies && !failed_start(facts.state);
}

int next_interrupted(int stored, bool attempt_was_running, bool brownout_reset) {
    return attempt_was_running || brownout_reset ? stored + 1 : stored;
}

int power_retry_delay_s(int interrupted) {
    constexpr int kHour = 60 * 60;
    switch (interrupted - kInterruptedLimit) {
    case 0:
        return kHour;
    case 1:
        return 4 * kHour;
    default:
        return 24 * kHour;
    }
}

Plan plan(const BootFacts& facts) {
    Plan out;
    const bool intact = slot_intact(facts);
    const bool confirmed = facts.state == SlotState::Valid || facts.state == SlotState::NoEntry;
    out.unconfirmed = confirmed ? 0 : facts.unconfirmed;
    // A whole app whose start a power cut or sag stopped before it confirmed did not fail: start
    // it again, with no download. Past the retries a start that browned out goes back to the last
    // good release or waits like an install that keeps dying, and one the power cut otherwise
    // counts as failed.
    const bool start_cut = !facts.request_present && facts.image_verifies &&
                           facts.state == SlotState::Aborted && facts.doing != Doing::Nothing;
    if (start_cut) {
        const bool power_cut =
            facts.reset == ResetCause::PowerOn || facts.reset == ResetCause::Brownout;
        bool retry = false;
        switch (facts.doing) {
        case Doing::StartingApp:
            retry = power_cut && facts.unconfirmed < kUnconfirmedRetries;
            break;
        // The wait ran out, or the power was cycled during it (the notice asks for a stronger
        // supply): the remedy gets one more start, not a reinstall. A brownout while recovery
        // idles dim is the same supply.
        case Doing::WaitingToStart:
            retry = facts.retry_granted || facts.reset == ResetCause::PowerOn;
            break;
        // A power cycle while the rollback ran: a stronger supply gets the update's start.
        case Doing::RollingBack:
            retry = facts.reset == ResetCause::PowerOn;
            break;
        case Doing::Nothing:
            break;
        }
        if (retry && !facts.store_failed) {
            out.action = Action::BootMain;
            out.retry_start = true;
            out.unconfirmed = facts.unconfirmed + 1;
            return out;
        }
        // An update whose own start draws more than this supply carries goes back to the release
        // that ran on it; only the last good release browning out too waits for the supply.
        if (facts.doing != Doing::RollingBack && facts.reset == ResetCause::Brownout &&
            facts.other_good_release) {
            out.action = Action::Reinstall;
            out.rollback = true;
            out.provision_first = !facts.wifi_saved;
            return out;
        }
        // A rollback that recovery gave up (no network, no mirror) left the update whole: wait a
        // while, then start it again, rather than retry the download every minute.
        if (!facts.store_failed && facts.doing == Doing::RollingBack &&
            facts.reset == ResetCause::Other) {
            out.action = Action::PowerTooWeak;
            out.retry_start = true;
            out.portal_allowed = false;
            out.wait_reason = WaitReason::Download;
            out.power_wait_s = kRollbackRetryWaitS;
            return out;
        }
        // One cut by a brownout waits like any start that browns out.
        if (!facts.store_failed &&
            (facts.doing == Doing::RollingBack || facts.reset == ResetCause::Brownout)) {
            out.action = Action::PowerTooWeak;
            out.retry_start = true;
            out.portal_allowed = false;
            out.power_wait_s =
                power_retry_delay_s(kInterruptedLimit + facts.unconfirmed - kUnconfirmedRetries);
            return out;
        }
    }
    if (facts.crashes >= kCrashLimit && intact) {
        out.action = Action::BootMain;
        return out;
    }
    // A wait ends in a grant stored in NVS; with NVS failing it would never end, so an install is
    // attempted instead.
    if (facts.interrupted >= kInterruptedLimit && !intact && !facts.retry_granted &&
        !facts.store_failed) {
        out.action = Action::PowerTooWeak;
        out.portal_allowed = false;
        out.power_wait_s = power_retry_delay_s(facts.interrupted);
        return out;
    }
    out.portal_allowed = !(facts.request_present && intact);
    // An attempt is counted in NVS; with writes failing the count never grows.
    if (facts.request_present &&
        request_attempts_left(facts.request_attempts, facts.store_failed)) {
        out.action = Action::InstallRequested;
    } else {
        out.drop_request = facts.request_present;
        out.action = intact ? Action::BootMain : Action::Reinstall;
    }
    // Only a download needs recovery's WiFi setup. Booting the app needs none: on a fresh install
    // the app runs its own setup, which asks for the printer's address as well.
    out.provision_first = !facts.wifi_saved && out.portal_allowed && out.action != Action::BootMain;
    return out;
}

bool request_attempts_left(int attempts, bool store_failed) {
    return attempts < kRequestAttempts && !store_failed;
}

RequestFailure after_failed_request(int attempts, bool app_whole, bool store_failed) {
    return app_whole && !request_attempts_left(attempts, store_failed) ? RequestFailure::GiveBack
                                                                       : RequestFailure::TryAgain;
}

bool same_version(std::string_view a, std::string_view b) {
    const auto pa = parse_release_version(a), pb = parse_release_version(b);
    if (pa && pb)
        return *pa == *pb;
    return a == b;
}

std::optional<std::string> release_version(std::string_view app_version) {
    const auto v = parse_release_version(app_version);
    if (!v || app_version.find('+') != std::string_view::npos ||
        (app_version.size() >= 6 && app_version.substr(app_version.size() - 6) == "-dirty") ||
        has_describe_suffix(app_version)) {
        return std::nullopt;
    }
    return version::to_string(*v);
}

std::string notice_version(std::string_view app_version) {
    if (auto v = release_version(app_version))
        return *v;
    if (!app_version.empty() && app_version.front() == 'v')
        app_version.remove_prefix(1);
    return std::string(app_version);
}

std::optional<InstallRecord> record_for_running(std::string_view app_version, std::string sha256,
                                                std::uint64_t size) {
    const auto v = release_version(app_version);
    if (!v || sha256.empty() || size == 0)
        return std::nullopt;
    InstallRecord r;
    r.version = *v;
    r.tag = "v" + *v;
    r.image.file_name = std::string(kMainImagePrefix) + *v + ".bin";
    r.image.sha256 = std::move(sha256);
    r.image.size = size;
    return r;
}

GoodUpdate good_update(const BootFacts& facts, std::string_view running_version,
                       const std::optional<InstallRecord>& installed,
                       const std::optional<InstallRecord>& good) {
    const bool handed_off = facts.state == SlotState::NoEntry || facts.state == SlotState::Valid;
    if (!slot_intact(facts) || !handed_off || running_version.empty())
        return GoodUpdate::Keep;
    if (installed && same_version(installed->version, running_version))
        return GoodUpdate::PromoteInstalled;
    if (good && same_version(good->version, running_version))
        return GoodUpdate::Keep;
    return release_version(running_version) ? GoodUpdate::RecordRunning : GoodUpdate::Keep;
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

bool offers_good_record(const std::optional<InstallRecord>& good, int good_failures, int good_tries,
                        std::string_view failed_version) {
    return good && !same_version(good->version, failed_version) &&
           good_failures < kGoodRecordAttempts && good_tries < kGoodRecordTries;
}

ReinstallChoice choose_reinstall(const ReinstallFacts& facts) {
    ReinstallChoice out;
    const std::string_view failed = facts.failed_version;
    if (offers_good_record(facts.good, facts.good_failures, facts.good_tries, failed)) {
        out.source = ReinstallSource::GoodRecord;
        return out;
    }
    const std::string_view good_version =
        facts.good ? std::string_view(facts.good->version) : std::string_view();
    std::optional<version::Version> floor;
    for (std::string_view v : {good_version, failed, std::string_view(facts.floor_version)}) {
        if (const auto p = parse_release_version(v); p && (!floor || *floor < *p))
            floor = p;
    }
    const auto eligible = [&](const ChannelHead& head) {
        if (!head.version)
            return false;
        if (!floor)
            return true;
        const auto v = parse_release_version(*head.version);
        return v && *v >= *floor;
    };
    for (const ChannelHead& head : facts.heads) {
        if (eligible(head) && !same_version(*head.version, failed)) {
            out.source = ReinstallSource::Channel;
            out.channel = head.channel;
            return out;
        }
    }
    if (facts.same_version_retries > 0)
        return out;
    for (const ChannelHead& head : facts.heads) {
        if (eligible(head)) {
            out.source = ReinstallSource::Channel;
            out.channel = head.channel;
            return out;
        }
    }
    return out;
}

RequestSelection select_requested(std::string_view manifest,
                                  const release_signature::Signatures& sigs,
                                  std::string_view channel,
                                  const release_signature::ChannelKeys& keys,
                                  std::string_view board_key, std::uint64_t slot_bytes,
                                  std::string_view image_key, const RequestPin& pin) {
    RequestSelection out;
    out.selection =
        ota::select_release(manifest, sigs, channel, keys, "0.0.0", board_key, slot_bytes,
                            ota::DowngradePolicy::AllowConfirmed, image_key);
    if (out.selection.verdict != ota::Verdict::Available)
        out.check = RequestCheck::Refused;
    else if (served_is_requested(out.selection.release, pin.version, pin.sha256, pin.size))
        out.check = RequestCheck::Install;
    else
        out.check = RequestCheck::NotServed;
    return out;
}

bool is_content_failure(ota::ApplyResult result, int http_status) {
    switch (result) {
    case ota::ApplyResult::OpenFailed:
        return http_status >= 400 && http_status < 500;
    case ota::ApplyResult::LengthMismatch:
    case ota::ApplyResult::TooLong:
    case ota::ApplyResult::HashMismatch:
        return true;
    default:
        return false;
    }
}

bool served_is_requested(const ota::Release& served, std::string_view version,
                         std::string_view sha256, std::uint64_t size) {
    return !version.empty() && same_version(served.version, version) &&
           served.app.sha256 == sha256 && served.app.size == size;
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
