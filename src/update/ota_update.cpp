// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/ota_update.h"

#include "json_utils.h"
#include "system/sha256_util.h"
#include "version.h"

#include <algorithm>
#include <charconv>
#include <string>

#include "hv/json.hpp"

namespace helix::ota {

namespace {

using json = nlohmann::json;

bool is_sha256_hex(const std::string& s) {
    if (s.size() != 64)
        return false;
    for (const char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
            return false;
    }
    return true;
}

// The last path segment of @p url when it is a plain `.bin` file name, which then lands in a
// URL path on the mirror; otherwise empty.
std::string image_file_name(const std::string& url) {
    const size_t slash = url.rfind('/');
    std::string name = slash == std::string::npos ? url : url.substr(slash + 1);
    constexpr std::string_view kSuffix = ".bin";
    if (name.size() <= kSuffix.size() || name.front() == '.' ||
        name.compare(name.size() - kSuffix.size(), kSuffix.size(), kSuffix) != 0)
        return {};
    for (const char c : name) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
        if (!ok)
            return {};
    }
    return name;
}

std::string_view trim_trailing_slash(std::string_view s) {
    while (!s.empty() && s.back() == '/')
        s.remove_suffix(1);
    return s;
}

/// Whether the signatures hold; if not, @p out says why.
bool check_signatures(std::string_view manifest, const release_signature::Signatures& sigs,
                      std::string_view channel, const release_signature::ChannelKeys& keys,
                      Selection& out) {
    if (manifest.size() > kMaxManifestBytes || sigs.minisig.size() > kMaxSignatureBytes ||
        sigs.pqsig.size() > kMaxPqSignatureBytes) {
        out.verdict = Verdict::Malformed;
        return false;
    }
    out.signature = release_signature::verify_channel_manifest(manifest, sigs, channel, keys);
    if (out.signature != release_signature::Verdict::Ok) {
        out.verdict = Verdict::BadSignature;
        return false;
    }
    return true;
}

/// Reads a manifest whose signatures hold. @p manifest is a std::string, the parser instantiation
/// the rest of the image already carries.
Selection read_release(const std::string& manifest, std::string_view installed_version,
                       std::string_view board_key, std::uint64_t slot_bytes,
                       DowngradePolicy downgrade, std::string_view image_key) {
    Selection out;
    const json j = json::parse(manifest, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        out.verdict = Verdict::Malformed;
        return out;
    }
    Release& rel = out.release;
    rel.version = json_util::safe_string(j, "version");
    rel.tag = json_util::safe_string(j, "tag");
    rel.notes = json_util::safe_string(j, "notes");
    // The tag names the release's files on the mirror, so it must be the signed version's.
    if (rel.version.empty() || rel.tag != "v" + rel.version) {
        out.verdict = Verdict::Malformed;
        return out;
    }

    const auto installed = version::parse_version(std::string(installed_version));
    const auto served = version::parse_version(rel.version);
    if (!installed || !served) {
        out.verdict = Verdict::UnknownVersion;
        return out;
    }
    if (*served == *installed) {
        out.verdict = Verdict::UpToDate;
        return out;
    }
    if (*served < *installed) {
        if (downgrade != DowngradePolicy::AllowConfirmed) {
            out.verdict = Verdict::Downgrade;
            return out;
        }
        out.downgrade = true;
    }

    const json* app = json_util::find_path(j, "assets", std::string(board_key).c_str(),
                                           std::string(image_key).c_str());
    if (!app || !app->is_object()) {
        out.verdict = Verdict::NoBuild;
        return out;
    }
    ImageEntry image;
    image.file_name = image_file_name(json_util::safe_string(*app, "url"));
    image.sha256 = json_util::safe_string(*app, "sha256");
    image.size = json_util::safe_uint64(*app, "size");
    if (image.file_name.empty() || !is_sha256_hex(image.sha256) || image.size == 0) {
        out.verdict = Verdict::BadImageEntry;
        return out;
    }
    if (image.size > slot_bytes) {
        out.verdict = Verdict::TooLarge;
        return out;
    }
    rel.app = std::move(image);
    out.verdict = Verdict::Available;
    return out;
}

} // namespace

Selection select_release(std::string_view manifest, const release_signature::Signatures& sigs,
                         std::string_view channel, const release_signature::ChannelKeys& keys,
                         std::string_view installed_version, std::string_view board_key,
                         std::uint64_t slot_bytes, DowngradePolicy downgrade,
                         std::string_view image_key) {
    Selection out;
    if (!check_signatures(manifest, sigs, channel, keys, out))
        return out;
    return read_release(std::string(manifest), installed_version, board_key, slot_bytes, downgrade,
                        image_key);
}

Selection select_release(FetchedManifest&& fetched, std::string_view channel,
                         const release_signature::ChannelKeys& keys,
                         std::string_view installed_version, std::string_view board_key,
                         std::uint64_t slot_bytes, DowngradePolicy downgrade,
                         std::string_view image_key) {
    Selection out;
    FetchedManifest held = std::move(fetched);
    if (!check_signatures(held.manifest, {held.minisig, held.pqsig}, channel, keys, out))
        return out;
    // swap, not an assignment: assigning an empty string keeps the old buffer.
    std::string().swap(held.minisig);
    std::string().swap(held.pqsig);
    return read_release(held.manifest, installed_version, board_key, slot_bytes, downgrade,
                        image_key);
}

std::string channel_manifest_url(std::string_view mirror_base, std::string_view channel) {
    std::string url(trim_trailing_slash(mirror_base));
    url += '/';
    url += channel;
    url += "/manifest.json";
    return url;
}

std::string mirror_image_url(std::string_view mirror_base, const Release& release,
                             const ImageEntry& image) {
    std::string url(trim_trailing_slash(mirror_base));
    url += "/releases/";
    url += release.tag;
    url += '/';
    url += image.file_name;
    return url;
}

ApplyResult apply_image(const ImageEntry& image, const std::string& url, ImageSource& source,
                        SlotWriter& slot, std::uint8_t* buf, std::size_t buf_len,
                        const ProgressFn& progress, const ApplyOptions& options,
                        std::string& error) {
    std::int64_t content_length = -1;
    if (!source.open(url, content_length, error))
        return ApplyResult::OpenFailed;
    if (content_length < 0 && options.require_declared_length) {
        error = "the server declares no length";
        return ApplyResult::LengthMismatch;
    }
    if (content_length >= 0 && static_cast<std::uint64_t>(content_length) != image.size) {
        error = "the server declares " + std::to_string(content_length) + " bytes, the manifest " +
                std::to_string(image.size);
        return ApplyResult::LengthMismatch;
    }

    Sha256Hasher hasher;
    std::uint64_t done = 0;
    bool began = false;
    // Ends a begun write; one not yet begun has nothing to give up.
    const auto fail = [&](ApplyResult result) {
        if (began)
            slot.abort();
        return result;
    };
    while (true) {
        if (options.cancel && options.cancel->load()) {
            error = "cancelled";
            return fail(ApplyResult::Cancelled);
        }
        const int n = source.read(buf, buf_len);
        if (n < 0) {
            error = "the download failed after " + std::to_string(done) + " bytes";
            return fail(ApplyResult::ReadFailed);
        }
        if (n == 0)
            break;
        if (done + static_cast<std::uint64_t>(n) > image.size) {
            error =
                "the download runs past the manifest's " + std::to_string(image.size) + " bytes";
            return fail(ApplyResult::TooLong);
        }
        if (!began) {
            began = true;
            if (options.before_begin)
                options.before_begin();
            if (!slot.begin(image.size, error))
                return ApplyResult::BeginFailed;
        }
        hasher.update(buf, static_cast<std::size_t>(n));
        if (!slot.write(buf, static_cast<std::size_t>(n), error))
            return fail(ApplyResult::WriteFailed);
        done += static_cast<std::uint64_t>(n);
        if (progress)
            progress(done, image.size);
    }
    if (done != image.size) {
        error = "the download ended at " + std::to_string(done) + " of " +
                std::to_string(image.size) + " bytes";
        return fail(ApplyResult::Truncated);
    }
    const std::string digest = hasher.hex_digest();
    if (digest != image.sha256) {
        error = "the image hashes to " + digest + ", the manifest says " + image.sha256;
        return fail(ApplyResult::HashMismatch);
    }
    if (!slot.finish(error))
        return ApplyResult::FinishFailed;
    if (!slot.activate(error))
        return ApplyResult::ActivateFailed;
    return ApplyResult::Activated;
}

bool read_small(ImageSource& source, const std::string& url, std::size_t cap, std::string& body,
                std::string& error, const SmallReadLimits& limits, const SmallReadHooks& hooks) {
    const std::int64_t start = hooks.now_ms();
    std::int64_t total = -1;
    int resumes = 0;
    body.clear();
    while (true) {
        std::int64_t length = -1;
        std::uint64_t from = 0;
        std::string why;
        bool ok = total < 0 ? source.open(url, length, why)
                            : source.reopen(url, body.size(), length, from, why);
        if (ok && total < 0) {
            // The mirror always declares a length; reading an undeclared one could not be sized.
            if (length < 0) {
                error = url + " declared no length";
                return false;
            }
            if (length > static_cast<std::int64_t>(cap)) {
                error = url + " is larger than " + std::to_string(cap) + " bytes";
                return false;
            }
            if (!hooks.admit(static_cast<std::size_t>(length), error))
                return false;
            total = length;
            body.reserve(static_cast<std::size_t>(total));
        } else if (ok) {
            if (length != total) {
                error = url + " changed length from " + std::to_string(total) + " to " +
                        std::to_string(length);
                return false;
            }
            if (from == 0)
                body.clear();
            else if (from != body.size()) {
                error = url + " resumed at " + std::to_string(from) + ", not " +
                        std::to_string(body.size());
                return false;
            }
        }
        if (ok) {
            std::uint8_t buf[1024];
            while (true) {
                if (hooks.now_ms() - start >= limits.total_ms) {
                    error = "reading " + url + " took longer than " +
                            std::to_string(limits.total_ms / 1000) + " s";
                    return false;
                }
                const int n = source.read(buf, sizeof(buf));
                if (n < 0) {
                    why = "read failed";
                    break;
                }
                if (n == 0) {
                    if (body.size() == static_cast<std::size_t>(total))
                        return true;
                    why = "ended at " + std::to_string(body.size()) + " of " +
                          std::to_string(total) + " bytes";
                    break;
                }
                if (body.size() + static_cast<std::size_t>(n) > static_cast<std::size_t>(total)) {
                    error = url + " is longer than " + std::to_string(total) + " bytes";
                    return false;
                }
                body.append(reinterpret_cast<const char*>(buf), static_cast<std::size_t>(n));
            }
        }
        if (resumes >= limits.max_resumes ||
            hooks.now_ms() - start + limits.pause_ms >= limits.budget_ms) {
            error = "reading " + url + " failed: " + why;
            return false;
        }
        ++resumes;
        hooks.log("retry " + std::to_string(resumes) + " of " + url + " at byte " +
                  std::to_string(body.size()) + ": " + why);
        hooks.sleep_ms(limits.pause_ms);
    }
}

HeaderLastWriter::HeaderLastWriter(PartitionIo& io, std::size_t sector_bytes)
    : io_(io), sector_bytes_(sector_bytes) {}

bool HeaderLastWriter::begin(std::uint64_t image_size, std::string& error) {
    if (image_size == 0 || image_size > io_.size()) {
        error = "a " + std::to_string(image_size) + "-byte image does not fit a " +
                std::to_string(io_.size()) + "-byte partition";
        return false;
    }
    // Erasing the header sector first makes whatever the partition held unmountable at once.
    if (!io_.erase(0, sector_bytes_, error))
        return false;
    image_size_ = image_size;
    written_ = 0;
    erased_to_ = sector_bytes_;
    header_.assign(static_cast<std::size_t>(std::min<std::uint64_t>(image_size, sector_bytes_)),
                   0xff);
    return true;
}

bool HeaderLastWriter::write(const std::uint8_t* data, std::size_t len, std::string& error) {
    if (written_ + len > image_size_) {
        error = "write past the image's size";
        return false;
    }
    if (written_ < header_.size()) {
        const std::size_t held =
            std::min<std::size_t>(len, header_.size() - static_cast<std::size_t>(written_));
        std::copy_n(data, held, header_.begin() + static_cast<std::ptrdiff_t>(written_));
        written_ += held;
        data += held;
        len -= held;
    }
    if (len == 0)
        return true;
    const std::uint64_t end = written_ + len;
    if (end > erased_to_) {
        const std::uint64_t to = (end + sector_bytes_ - 1) / sector_bytes_ * sector_bytes_;
        if (!io_.erase(erased_to_, to - erased_to_, error))
            return false;
        erased_to_ = to;
    }
    if (!io_.write(written_, data, len, error))
        return false;
    written_ = end;
    return true;
}

bool HeaderLastWriter::finish(std::string& error) {
    if (written_ != image_size_) {
        error = "finish before the whole image was written";
        return false;
    }
    return io_.write(0, header_.data(), header_.size(), error);
}

void HeaderLastWriter::abort() {
    header_.clear();
}

bool HeaderLastWriter::activate(std::string&) {
    return true;
}

void note_recovery_erase(RecoveryHistory& history) {
    ++history.erases;
    ++history.failures;
}

void note_recovery_failure(RecoveryHistory& history, ApplyResult result, bool erased) {
    if (!erased)
        ++history.failures;
    if (result == ApplyResult::HashMismatch)
        ++history.hash_failures;
}

void note_boot(RecoveryHistory& history, bool power_on) {
    if (power_on)
        history.erases = 0;
}

bool keeps_recovery_history(bool image_pending_verify) {
    return !image_pending_verify;
}

namespace {
constexpr std::string_view kHistoryPrefix = "h1 ";

// The next space-separated non-negative count in @p rest, consumed.
bool take_count(std::string_view& rest, int& out) {
    while (!rest.empty() && rest.front() == ' ')
        rest.remove_prefix(1);
    const char* end = rest.data() + rest.size();
    const auto [ptr, ec] = std::from_chars(rest.data(), end, out);
    if (ec != std::errc() || out < 0)
        return false;
    rest.remove_prefix(static_cast<std::size_t>(ptr - rest.data()));
    return true;
}
} // namespace

std::string encode_recovery_history(const RecoveryHistory& history, std::string_view image_sha256) {
    std::string out(kHistoryPrefix);
    out += image_sha256;
    out += ' ' + std::to_string(history.failures) + ' ' + std::to_string(history.hash_failures) +
           ' ' + std::to_string(history.erases);
    return out;
}

RecoveryHistory decode_recovery_history(std::string_view record, std::string_view image_sha256) {
    if (record.substr(0, kHistoryPrefix.size()) != kHistoryPrefix)
        return {};
    record.remove_prefix(kHistoryPrefix.size());
    if (image_sha256.empty() || record.substr(0, image_sha256.size()) != image_sha256)
        return {};
    record.remove_prefix(image_sha256.size());
    RecoveryHistory history;
    if (!take_count(record, history.failures) || !take_count(record, history.hash_failures) ||
        !take_count(record, history.erases) || !record.empty())
        return {};
    return history;
}

RecoveryStep next_recovery_step(bool release_build, bool image_pending_verify,
                                const RecoveryHistory& history) {
    RecoveryStep step;
    if (!release_build) {
        step.action =
            image_pending_verify ? RecoveryAction::RollBack : RecoveryAction::ReflashOverUsb;
        return step;
    }
    if (image_pending_verify && history.failures >= kPendingImageAssetAttempts) {
        step.action = RecoveryAction::RollBack;
        return step;
    }
    if (!image_pending_verify && history.hash_failures >= kAssetHashFailureLimit) {
        step.action = RecoveryAction::ReflashOverUsb;
        return step;
    }
    if (!image_pending_verify && history.erases >= kAssetEraseLimit) {
        step.action = RecoveryAction::EraseLimit;
        return step;
    }
    if (history.failures == 0)
        return step;
    constexpr std::uint32_t kFirstRetryMs = 10'000;
    constexpr std::uint32_t kLongestRetryMs = 300'000;
    std::uint32_t delay = kFirstRetryMs;
    for (int i = 1; i < history.failures && delay < kLongestRetryMs; ++i)
        delay *= 2;
    step.retry_after_ms = std::min(delay, kLongestRetryMs);
    return step;
}

const char* describe(Verdict v) {
    switch (v) {
    case Verdict::Available:
        return "an update is available";
    case Verdict::UpToDate:
        return "up to date";
    case Verdict::Downgrade:
        return "the channel serves an older version";
    case Verdict::BadSignature:
        return "the manifest signature was refused";
    case Verdict::Malformed:
        return "the manifest is malformed";
    case Verdict::UnknownVersion:
        return "a version does not parse";
    case Verdict::NoBuild:
        return "the release has no image for this board";
    case Verdict::BadImageEntry:
        return "the release's image entry is incomplete";
    case Verdict::TooLarge:
        return "the image is larger than the app slot";
    }
    return "unknown verdict";
}

const char* describe(ApplyResult r) {
    switch (r) {
    case ApplyResult::Activated:
        return "installed; boots next";
    case ApplyResult::OpenFailed:
        return "the download could not start";
    case ApplyResult::LengthMismatch:
        return "the download's length is not the manifest's";
    case ApplyResult::BeginFailed:
        return "the app slot could not be opened";
    case ApplyResult::ReadFailed:
        return "the download failed";
    case ApplyResult::WriteFailed:
        return "writing the app slot failed";
    case ApplyResult::TooLong:
        return "the download is longer than the manifest's size";
    case ApplyResult::Truncated:
        return "the download ended early";
    case ApplyResult::HashMismatch:
        return "the image does not match the manifest's hash";
    case ApplyResult::FinishFailed:
        return "the app slot refused the image";
    case ApplyResult::ActivateFailed:
        return "the app slot could not be made the boot slot";
    case ApplyResult::Cancelled:
        return "cancelled";
    }
    return "unknown result";
}

} // namespace helix::ota
