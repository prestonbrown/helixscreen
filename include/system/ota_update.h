// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "system/release_signature.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

/// Over-the-air update of a board that installs a whole app image into its inactive A/B slot
/// (prestonbrown/helixscreen#2221). The board has no TLS, so the image comes over plain HTTP and
/// its integrity rests on the signed channel manifest alone: the manifest's signature is checked
/// first, then every byte of the image is hashed while it streams into the slot, and the slot
/// becomes the boot slot only when that hash equals the manifest's.
///
/// Everything here is platform-free and exception-free. The board supplies the transport
/// (ImageSource) and the slot (SlotWriter).
namespace helix::ota {

/// The largest channel manifest and signature a check reads.
inline constexpr std::size_t kMaxManifestBytes = 256u * 1024u;
inline constexpr std::size_t kMaxSignatureBytes = 1024;

/// One image a release publishes for a board.
struct ImageEntry {
    std::string file_name; ///< the last path segment of the manifest's URL for it
    std::string sha256;    ///< lowercase hex
    std::uint64_t size = 0;
};

/// The release a channel manifest describes, as far as a board's update needs it.
struct Release {
    std::string version; ///< "1.2.0"
    std::string tag;     ///< "v1.2.0"
    std::string notes;
    ImageEntry app;
};

enum class Verdict {
    Available,      ///< a release with an app image this board can take (Selection::downgrade)
    UpToDate,       ///< the channel serves the installed version
    Downgrade,      ///< the channel serves an older version the user has not confirmed
    BadSignature,   ///< the signature check refused the manifest (Selection::signature says why)
    Malformed,      ///< too large, not JSON, no version, or a tag that is not v<version>
    UnknownVersion, ///< the installed or the served version does not parse
    NoBuild,        ///< the release has no app image for this board
    BadImageEntry,  ///< the app image entry lacks a usable file name, sha256 or size
    TooLarge,       ///< the app image is larger than the slot it would go into
};

/// Whether an older release than the installed one may be selected. A replayed old manifest
/// still verifies, so an older version is installed only after the user confirms it.
enum class DowngradePolicy {
    Refuse,         ///< an older release is Verdict::Downgrade
    AllowConfirmed, ///< the user confirmed installing an older release
};

struct Selection {
    Verdict verdict = Verdict::Malformed;
    release_signature::Verdict signature = release_signature::Verdict::Ok;
    /// version, tag and notes once the signature verified; app only when Available.
    Release release;
    /// The selected release is older than the installed one.
    bool downgrade = false;
};

/// What a board should do with the manifest @p manifest, signed by @p minisig, of @p channel:
/// the signature must hold for @p channel by @p keys (release_signature::verify_channel_manifest),
/// the served version must differ from @p installed_version and be newer unless @p downgrade
/// allows an older one, and the manifest's
/// `assets.<board_key>.app` entry must name a `.bin` file with a sha256 and a size no larger
/// than @p slot_bytes.
Selection select_release(std::string_view manifest, std::string_view minisig,
                         std::string_view channel, const release_signature::ChannelKeys& keys,
                         std::string_view installed_version, std::string_view board_key,
                         std::uint64_t slot_bytes, DowngradePolicy downgrade);

/// `<mirror_base>/<channel>/manifest.json`; its signature is that plus ".minisig".
std::string channel_manifest_url(std::string_view mirror_base, std::string_view channel);

/// `<mirror_base>/releases/<tag>/<file name>`: where the plain-HTTP mirror serves @p image.
/// The board builds the URL rather than taking one from the manifest, since only the hash
/// vouches for the bytes and the manifest's URLs are HTTPS.
std::string mirror_image_url(std::string_view mirror_base, const Release& release,
                             const ImageEntry& image);

/// The HTTP GET an image streams from.
class ImageSource {
  public:
    virtual ~ImageSource() = default;
    /// Starts the GET. False, with @p error, when it fails or answers other than 200.
    /// @p content_length is the declared body length, or -1 when none was declared.
    virtual bool open(const std::string& url, std::int64_t& content_length, std::string& error) = 0;
    /// Reads up to @p len bytes of the body: the count read, 0 at its end, negative on an error.
    virtual int read(std::uint8_t* buf, std::size_t len) = 0;
};

/// The inactive app slot an image is written into.
class SlotWriter {
  public:
    virtual ~SlotWriter() = default;
    virtual bool begin(std::uint64_t image_size, std::string& error) = 0;
    virtual bool write(const std::uint8_t* data, std::size_t len, std::string& error) = 0;
    /// Closes the write once the whole image hashed right; the slot checks the image as well.
    /// The write is over whatever this returns.
    virtual bool finish(std::string& error) = 0;
    /// Gives up a begun write. The slot is left unbootable.
    virtual void abort() = 0;
    /// Makes the finished slot the one the next boot starts.
    virtual bool activate(std::string& error) = 0;
};

enum class ApplyResult {
    Activated,      ///< the slot holds the image and boots next
    OpenFailed,     ///< the GET failed or was not answered with 200
    LengthMismatch, ///< the declared length is not the manifest's size; nothing written
    BeginFailed,
    ReadFailed,
    WriteFailed,
    TooLong,      ///< the body ran past the manifest's size
    Truncated,    ///< the body ended before the manifest's size
    HashMismatch, ///< the bytes do not hash to the manifest's sha256
    FinishFailed, ///< the slot refused the image
    ActivateFailed,
    Cancelled,
};

using ProgressFn = std::function<void(std::uint64_t done, std::uint64_t total)>;

/// Streams @p image from @p url through @p buf into @p slot, hashing as it goes, and activates
/// the slot only when the whole image arrived at its declared size and hashed to its sha256.
/// Every other outcome aborts a begun write, so a refused image never becomes bootable.
/// @p cancel, when given, is polled between reads.
ApplyResult apply_image(const ImageEntry& image, const std::string& url, ImageSource& source,
                        SlotWriter& slot, std::uint8_t* buf, std::size_t buf_len,
                        const ProgressFn& progress, const std::atomic<bool>* cancel,
                        std::string& error);

const char* describe(Verdict v);
const char* describe(ApplyResult r);

} // namespace helix::ota
