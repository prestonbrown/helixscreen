// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/ota_update.h"

#include "json_utils.h"
#include "system/sha256_util.h"
#include "version.h"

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

} // namespace

Selection select_release(std::string_view manifest, std::string_view minisig,
                         std::string_view channel, const release_signature::ChannelKeys& keys,
                         std::string_view installed_version, std::string_view board_key,
                         std::uint64_t slot_bytes, DowngradePolicy downgrade) {
    Selection out;
    if (manifest.size() > kMaxManifestBytes || minisig.size() > kMaxSignatureBytes) {
        out.verdict = Verdict::Malformed;
        return out;
    }
    out.signature = release_signature::verify_channel_manifest(manifest, minisig, channel, keys);
    if (out.signature != release_signature::Verdict::Ok) {
        out.verdict = Verdict::BadSignature;
        return out;
    }

    // From a std::string, the parser instantiation the rest of the image already carries.
    const json j = json::parse(std::string(manifest), nullptr, false);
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

    const json* app = json_util::find_path(j, "assets", std::string(board_key).c_str(), "app");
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
                        const ProgressFn& progress, const std::atomic<bool>* cancel,
                        std::string& error) {
    std::int64_t content_length = -1;
    if (!source.open(url, content_length, error))
        return ApplyResult::OpenFailed;
    if (content_length >= 0 && static_cast<std::uint64_t>(content_length) != image.size) {
        error = "the server declares " + std::to_string(content_length) + " bytes, the manifest " +
                std::to_string(image.size);
        return ApplyResult::LengthMismatch;
    }
    if (!slot.begin(image.size, error))
        return ApplyResult::BeginFailed;

    Sha256Hasher hasher;
    std::uint64_t done = 0;
    while (true) {
        if (cancel && cancel->load()) {
            slot.abort();
            error = "cancelled";
            return ApplyResult::Cancelled;
        }
        const int n = source.read(buf, buf_len);
        if (n < 0) {
            slot.abort();
            error = "the download failed after " + std::to_string(done) + " bytes";
            return ApplyResult::ReadFailed;
        }
        if (n == 0)
            break;
        if (done + static_cast<std::uint64_t>(n) > image.size) {
            slot.abort();
            error =
                "the download runs past the manifest's " + std::to_string(image.size) + " bytes";
            return ApplyResult::TooLong;
        }
        hasher.update(buf, static_cast<std::size_t>(n));
        if (!slot.write(buf, static_cast<std::size_t>(n), error)) {
            slot.abort();
            return ApplyResult::WriteFailed;
        }
        done += static_cast<std::uint64_t>(n);
        if (progress)
            progress(done, image.size);
    }
    if (done != image.size) {
        slot.abort();
        error = "the download ended at " + std::to_string(done) + " of " +
                std::to_string(image.size) + " bytes";
        return ApplyResult::Truncated;
    }
    const std::string digest = hasher.hex_digest();
    if (digest != image.sha256) {
        slot.abort();
        error = "the image hashes to " + digest + ", the manifest says " + image.sha256;
        return ApplyResult::HashMismatch;
    }
    if (!slot.finish(error))
        return ApplyResult::FinishFailed;
    if (!slot.activate(error))
        return ApplyResult::ActivateFailed;
    return ApplyResult::Activated;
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
