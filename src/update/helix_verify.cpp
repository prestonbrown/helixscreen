// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/helix_verify.h"

#include "system/release_signature.h"
#include "version.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// helix-verify is a standalone static binary with no logging stack: plain stdio only.
namespace helix::verify_cli {

namespace {

constexpr size_t kMaxFileBytes = 4u << 20; // a channel manifest is a few KB, a .pqsig ~28 KB

void usage(const char* prog) {
    std::fprintf(stderr,
                 "usage: %s manifest <channel> <manifest.json> <manifest.json.minisig> "
                 "<manifest.json.pqsig> [--key <base64> --pq-keys <file>]\n"
                 "       %s version-compare <A> <B>\n",
                 prog, prog);
}

enum class ReadResult { Ok, Unreadable, TooLarge };

// Reads @p path whole into @p out, at most kMaxFileBytes.
ReadResult read_file(const char* path, std::string& out) {
    std::FILE* f = std::fopen(path, "rb");
    if (!f)
        return ReadResult::Unreadable;
    out.clear();
    char buf[4096];
    size_t n;
    ReadResult result = ReadResult::Ok;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) {
        if (out.size() + n > kMaxFileBytes) {
            result = ReadResult::TooLarge;
            break;
        }
        out.append(buf, n);
    }
    if (result == ReadResult::Ok && std::ferror(f))
        result = ReadResult::Unreadable;
    std::fclose(f);
    return result;
}

// A file that cannot be opened or read judges nothing (kExitUsage). One larger than any
// manifest is the attacker's to choose, so it is a refusal: reading it as "could not check"
// would turn a padded manifest into a warning.
int read_or_report(const char* prog, const char* path, std::string& out, bool* done) {
    *done = true;
    switch (read_file(path, out)) {
    case ReadResult::Ok:
        *done = false;
        return kExitVerified;
    case ReadResult::Unreadable:
        std::fprintf(stderr, "%s: cannot read %s\n", prog, path);
        return kExitUsage;
    case ReadResult::TooLarge:
        std::fprintf(stderr, "%s is larger than %zu bytes, more than any release manifest\n", path,
                     kMaxFileBytes);
        return kExitRefused;
    }
    return kExitUsage;
}

int version_compare(const char* prog, const char* a, const char* b, std::FILE* out) {
    const auto va = helix::version::parse_version(a);
    const auto vb = helix::version::parse_version(b);
    if (!va || !vb) {
        std::fprintf(stderr, "%s: not a version: %s\n", prog, !va ? a : b);
        return kExitUsage;
    }
    std::fprintf(out, "%d\n", *va < *vb ? -1 : (*vb < *va ? 1 : 0));
    return kExitVerified;
}

} // namespace

int helix_verify_main(int argc, const char* const* argv, std::FILE* out) {
    const char* prog = argc > 0 && argv[0] ? argv[0] : "helix-verify";
    const char* key = nullptr;
    const char* pq_keys_path = nullptr;
    std::vector<const char*> args;
    for (int i = 1; i < argc; ++i) {
        const bool is_key = std::strcmp(argv[i], "--key") == 0;
        if (is_key || std::strcmp(argv[i], "--pq-keys") == 0) {
            const char*& slot = is_key ? key : pq_keys_path;
            if (i + 1 >= argc || slot != nullptr) {
                usage(prog);
                return kExitUsage;
            }
            slot = argv[++i];
            continue;
        }
        args.push_back(argv[i]);
    }
    const bool own_keys = key != nullptr || pq_keys_path != nullptr;

    if (args.size() == 3 && std::strcmp(args[0], "version-compare") == 0 && !own_keys)
        return version_compare(prog, args[1], args[2], out);

    if (args.size() != 5 || std::strcmp(args[0], "manifest") != 0 || args[1][0] == '\0') {
        usage(prog);
        return kExitUsage;
    }
    // A test key replaces every compiled-in key, so it comes as a pair or not at all.
    if (own_keys && (key == nullptr || key[0] == '\0' || pq_keys_path == nullptr)) {
        std::fprintf(stderr, "%s: --key and --pq-keys go together\n", prog);
        return kExitUsage;
    }

    std::string manifest;
    std::string minisig;
    std::string pqsig;
    std::string pq_keys;
    bool done = false;
    for (const auto& [path, dest] :
         {std::pair{args[2], &manifest}, std::pair{args[3], &minisig}, std::pair{args[4], &pqsig},
          std::pair{pq_keys_path, &pq_keys}}) {
        if (path == nullptr)
            continue;
        const int rc = read_or_report(prog, path, *dest, &done);
        if (done)
            return rc;
    }

    namespace rs = helix::release_signature;
    const rs::ChannelKeys keys =
        own_keys ? rs::ChannelKeys{key, {}, pq_keys, {}} : rs::kTrustedKeys;
    const rs::Verdict verdict =
        rs::verify_channel_manifest(manifest, {minisig, pqsig}, args[1], keys);
    if (verdict != rs::Verdict::Ok) {
        std::fprintf(stderr, "%s\n", rs::describe(verdict));
        return kExitRefused;
    }
    std::fprintf(out, "verified\n");
    return kExitVerified;
}

} // namespace helix::verify_cli
