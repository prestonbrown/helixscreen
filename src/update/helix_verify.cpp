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

constexpr size_t kMaxFileBytes = 4u << 20; // a channel manifest is a few KB

void usage(const char* prog) {
    std::fprintf(stderr,
                 "usage: %s manifest <channel> <manifest.json> <manifest.json.minisig> "
                 "[--key <base64>]\n"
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
    std::vector<const char*> args;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--key") == 0) {
            if (i + 1 >= argc || key != nullptr) {
                usage(prog);
                return kExitUsage;
            }
            key = argv[++i];
            continue;
        }
        args.push_back(argv[i]);
    }

    if (args.size() == 3 && std::strcmp(args[0], "version-compare") == 0 && key == nullptr)
        return version_compare(prog, args[1], args[2], out);

    if (args.size() != 4 || std::strcmp(args[0], "manifest") != 0 || args[1][0] == '\0') {
        usage(prog);
        return kExitUsage;
    }
    if (key != nullptr && key[0] == '\0') {
        std::fprintf(stderr, "%s: --key is empty\n", prog);
        return kExitUsage;
    }

    std::string manifest;
    std::string minisig;
    bool done = false;
    int rc = read_or_report(prog, args[2], manifest, &done);
    if (done)
        return rc;
    rc = read_or_report(prog, args[3], minisig, &done);
    if (done)
        return rc;

    namespace rs = helix::release_signature;
    const rs::ChannelKeys keys = key != nullptr ? rs::ChannelKeys{key, {}} : rs::kTrustedKeys;
    const rs::Verdict verdict = rs::verify_channel_manifest(manifest, minisig, args[1], keys);
    if (verdict != rs::Verdict::Ok) {
        std::fprintf(stderr, "%s\n", rs::describe(verdict));
        return kExitRefused;
    }
    std::fprintf(out, "verified\n");
    return kExitVerified;
}

} // namespace helix::verify_cli
