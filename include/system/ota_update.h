// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "system/release_signature.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

/// Over-the-air update of a board that installs a whole app image into its inactive A/B slot
/// (prestonbrown/helixscreen#2221). The board has no TLS, so the image comes over plain HTTP and
/// its integrity rests on the signed channel manifest alone: the manifest's signature is checked
/// first, then every byte of the image is hashed while it streams into the slot, and the slot
/// becomes the boot slot only when that hash equals the manifest's.
///
/// Everything here is platform-free and exception-free. The board supplies the transport
/// (ImageSource) and the slot (SlotWriter).
///
/// What the signature does not cover: freshness. Anyone on the path can keep serving an older
/// manifest that still verifies, which freezes a board at its installed version (it never offers
/// an older one without the user's confirmation, so this withholds updates rather than rolling
/// back). Nothing in a manifest expires; a board that wants to notice would need a trusted clock.
namespace helix::ota {

/// The largest channel manifest and signature files a check reads.
inline constexpr std::size_t kMaxManifestBytes = 256u * 1024u;
inline constexpr std::size_t kMaxSignatureBytes = 1024;
/// A `.pqsig` is two signatures in base64, about 28 KB.
inline constexpr std::size_t kMaxPqSignatureBytes = 64u * 1024u;
/// The largest channel manifest the K-Touch's recovery app reads. It has no PSRAM and parses
/// the manifest in internal RAM, reading one only while the heap holds three times its size
/// plus 32 KB. With WiFi up about 132 KB is free, and the signatures it holds while it reads
/// the manifest take about 30 KB, so a manifest past about 23 KB would be refused on the
/// device. scripts/check-esp32-manifest.sh holds every release to this.
inline constexpr std::size_t kMaxRecoveryManifestBytes = 20u * 1024u;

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

/// What a board should do with the manifest @p manifest, signed by @p sigs, of @p channel:
/// the signature must hold for @p channel by @p keys (release_signature::verify_channel_manifest),
/// the served version must differ from @p installed_version and be newer unless @p downgrade
/// allows an older one, and the manifest's
/// `assets.<board_key>.<image_key>` entry must name a `.bin` file with a sha256 and a size no
/// larger than @p slot_bytes. @p image_key names the image a board's flash layout takes: `app` for
/// a two-slot board, `main` for the K-Touch's single app slot, so a board never selects an image
/// built for the other layout.
Selection select_release(std::string_view manifest, const release_signature::Signatures& sigs,
                         std::string_view channel, const release_signature::ChannelKeys& keys,
                         std::string_view installed_version, std::string_view board_key,
                         std::uint64_t slot_bytes, DowngradePolicy downgrade,
                         std::string_view image_key = "app");

/// A channel's manifest and its two signature files, as fetched.
struct FetchedManifest {
    std::string manifest, minisig, pqsig;
};

/// select_release() for a board short of memory: takes @p fetched over and frees its signatures
/// (about 30 KB) once they have verified, before the manifest is parsed. The K-Touch's recovery app
/// has no PSRAM, and a manifest's notes alone need a buffer of twice their size to parse.
Selection select_release(FetchedManifest&& fetched, std::string_view channel,
                         const release_signature::ChannelKeys& keys,
                         std::string_view installed_version, std::string_view board_key,
                         std::uint64_t slot_bytes, DowngradePolicy downgrade,
                         std::string_view image_key = "app");

/// `<mirror_base>/<channel>/manifest.json`; its signatures are that plus ".minisig" and
/// ".pqsig".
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
    /// Starts the GET again at byte @p offset of the same body. On true, @p total is the whole
    /// body's declared length and @p from the byte the new response starts at: @p offset when the
    /// server resumed, 0 when it answered the whole body again. The default has no resume and
    /// restarts at 0.
    virtual bool reopen(const std::string& url, std::uint64_t offset, std::int64_t& total,
                        std::uint64_t& from, std::string& error) {
        (void)offset;
        from = 0;
        return open(url, total, error);
    }
};

/// How long and how often read_small() keeps at one file.
struct SmallReadLimits {
    /// No further retry starts once a file has taken this long, so a dead link stops retrying.
    /// A try already running can finish after it (a connect waits 15 s, a stalled read 20 s), and
    /// three files can together outlast the minute between a request's attempts.
    std::int64_t budget_ms = 45000;
    /// A hard end for one file, checked between reads, so a link that trickles a byte every few
    /// seconds still ends. At 3 minutes a link must deliver about 160 bytes a second to finish the
    /// largest file the recovery app takes, which any link that holds a connection does.
    std::int64_t total_ms = 180000;
    /// Reopens after a failed, stalled or short read.
    int max_resumes = 8;
    std::int64_t pause_ms = 1000;
};

/// The clock, the wait, the memory check and the log a read_small() call runs on.
struct SmallReadHooks {
    std::function<std::int64_t()> now_ms;
    std::function<void(std::int64_t)> sleep_ms;
    /// Called once with the declared length before any body is held; false, with @p error,
    /// refuses the read.
    std::function<bool(std::size_t want, std::string& error)> admit;
    std::function<void(const std::string&)> log;
};

/// Reads @p url whole into @p body, at most @p cap bytes. A read that fails or ends short is
/// resumed at the byte it reached (or restarted when the server answers the whole body again),
/// within @p limits. The declared length is fixed by the first response: a reopen that declares
/// another, a body past it, or one that resumes anywhere but where the read stopped is an error,
/// never a longer read. A file replaced between two tries is not told apart here; the signatures
/// the caller checks next refuse a mixed body.
bool read_small(ImageSource& source, const std::string& url, std::size_t cap, std::string& body,
                std::string& error, const SmallReadLimits& limits, const SmallReadHooks& hooks);

/// Where an image is written: the inactive app slot, or a data partition (HeaderLastWriter).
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

struct ApplyOptions {
    /// Polled between reads when given.
    const std::atomic<bool>* cancel = nullptr;
    /// Refuse a response that declares no length (a chunked one), as well as a wrong one.
    bool require_declared_length = false;
    /// Called once just before the slot's begin(), which may erase what the slot held, so a
    /// caller counting erases has counted this one even if power fails mid-erase.
    std::function<void()> before_begin;
};

/// Streams @p image from @p url through @p buf into @p slot, hashing as it goes, and activates
/// the slot only when the whole image arrived at its declared size and hashed to its sha256.
/// The slot is begun (for a data partition, erased) only after the response opened with the
/// right declared length and its first bytes arrived, so a server that answers and then sends
/// nothing costs the slot nothing. Every outcome past begin() other than Activated aborts the
/// write, so a refused image never becomes bootable.
ApplyResult apply_image(const ImageEntry& image, const std::string& url, ImageSource& source,
                        SlotWriter& slot, std::uint8_t* buf, std::size_t buf_len,
                        const ProgressFn& progress, const ApplyOptions& options,
                        std::string& error);

/// A data partition, written the way flash is: a range is erased before it is written.
class PartitionIo {
  public:
    virtual ~PartitionIo() = default;
    virtual std::uint64_t size() const = 0;
    virtual bool erase(std::uint64_t offset, std::uint64_t len, std::string& error) = 0;
    virtual bool write(std::uint64_t offset, const std::uint8_t* data, std::size_t len,
                       std::string& error) = 0;
};

/// Writes an image into a partition that has no A/B twin, such as the asset partition, so that
/// a write that never finishes leaves no mountable image: begin() erases the first sector, the
/// one the filesystem's header sits in, and the image's first sector is held in RAM and written
/// only by finish(), which apply_image() calls once the whole image hashed right. Every other
/// sector is erased just before the image reaches it. activate() has nothing left to do.
class HeaderLastWriter final : public SlotWriter {
  public:
    HeaderLastWriter(PartitionIo& io, std::size_t sector_bytes);

    bool begin(std::uint64_t image_size, std::string& error) override;
    bool write(const std::uint8_t* data, std::size_t len, std::string& error) override;
    bool finish(std::string& error) override;
    void abort() override;
    bool activate(std::string& error) override;

  private:
    PartitionIo& io_;
    std::size_t sector_bytes_;
    std::vector<std::uint8_t> header_;
    std::uint64_t image_size_ = 0;
    std::uint64_t written_ = 0;
    std::uint64_t erased_to_ = 0;
};

/// How many asset fetches an app image that has not confirmed its first boot gets before it
/// gives up and rolls back to the previous slot.
inline constexpr int kPendingImageAssetAttempts = 3;

/// How many complete downloads that hash wrong a confirmed release build takes before it stops.
/// A hash that fails every time means the published asset image is wrong, and erasing the
/// partition again for it only wears the flash.
inline constexpr int kAssetHashFailureLimit = 3;

/// How many asset fetches that got as far as erasing the partition a confirmed release build
/// makes before it stops. Each one erases every sector of the image once, against an endurance of
/// about 100,000 cycles, so the cap is there for a link that drops every download, not for wear
/// on a flaky one. It counts across restarts, so a brownout or watchdog loop is bounded; a
/// power-on starts it over (note_boot()).
inline constexpr int kAssetEraseLimit = 200;

/// The failed asset fetches for one asset image so far.
struct RecoveryHistory {
    int failures = 0;      ///< every failed attempt, the network's included
    int hash_failures = 0; ///< complete downloads that did not hash to the built-in sha256
    int erases = 0;        ///< attempts that began writing, and so erased, the partition
};

/// Counts an attempt about to erase the partition, as an erase and as a failure: success clears
/// the whole history, and an attempt a reset kills never reaches note_recovery_failure(), so
/// only counting it here keeps the backoff growing on a board whose supply drops it mid-write.
/// Called before the erase (as ApplyOptions::before_begin), so a reset during the erase counts.
void note_recovery_erase(RecoveryHistory& history);

/// Counts the failed attempt that ended in @p result. @p erased: note_recovery_erase() already
/// counted it as a failure.
void note_recovery_failure(RecoveryHistory& history, ApplyResult result, bool erased);

/// The start of a run with @p history read back from the last one: a power-on (someone unplugged
/// the board, perhaps after fixing the network) starts the erase count over; any other reset
/// (brownout, watchdog, crash) keeps it.
void note_boot(RecoveryHistory& history, bool power_on);

/// Whether the history is kept across restarts. Only a confirmed image's is: a pending image
/// never outlives a restart (the bootloader aborts it), and a count it left behind would refuse
/// the same release before it fetched anything when it is offered again after the rollback.
bool keeps_recovery_history(bool image_pending_verify);

/// @p history as a short text record for @p image_sha256's asset image.
std::string encode_recovery_history(const RecoveryHistory& history, std::string_view image_sha256);

/// The history @p record keeps for @p image_sha256, or a fresh one when the record is for
/// another image (a new app) or does not parse.
RecoveryHistory decode_recovery_history(std::string_view record, std::string_view image_sha256);

enum class RecoveryAction {
    Fetch,          ///< fetch the asset image after retry_after_ms
    RollBack,       ///< mark this pending image invalid and boot the previous slot
    ReflashOverUsb, ///< stop; only a USB flash brings the right assets
    EraseLimit,     ///< stop; kAssetEraseLimit downloads failed after erasing the partition
};

struct RecoveryStep {
    RecoveryAction action = RecoveryAction::Fetch;
    std::uint32_t retry_after_ms = 0;
};

/// What an app whose asset partition does not hold its built-in image does next, after
/// @p history. Only a @p release_build fetches: its version names a published asset image,
/// where a dev build's assets are published nowhere, so a dev build never fetches or erases:
/// a pending one rolls back at once (its predecessor's assets are untouched), a confirmed one
/// asks for a USB reflash. A release build fetches at once, then backs off from 10 s to 5 min.
/// A pending one rolls back after kPendingImageAssetAttempts failures of any kind; a confirmed
/// one, with no slot to go back to, asks for a USB reflash after kAssetHashFailureLimit
/// downloads that hashed wrong, stops at EraseLimit after kAssetEraseLimit attempts that erased
/// the partition, and otherwise keeps retrying.
RecoveryStep next_recovery_step(bool release_build, bool image_pending_verify,
                                const RecoveryHistory& history);

const char* describe(Verdict v);
const char* describe(ApplyResult r);

} // namespace helix::ota
