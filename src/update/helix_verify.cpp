// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/helix_verify.h"

#include "system/release_signature.h"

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
                 "[--key <base64>]\n",
                 prog);
}

// Reads @p path whole into @p out. False when it cannot be opened or exceeds kMaxFileBytes.
bool read_file(const char* path, std::string& out) {
    std::FILE* f = std::fopen(path, "rb");
    if (!f)
        return false;
    out.clear();
    char buf[4096];
    size_t n;
    bool ok = true;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) {
        if (out.size() + n > kMaxFileBytes) {
            ok = false;
            break;
        }
        out.append(buf, n);
    }
    if (std::ferror(f))
        ok = false;
    std::fclose(f);
    return ok;
}

} // namespace

int helix_verify_main(int argc, const char* const* argv) {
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
    if (!read_file(args[2], manifest)) {
        std::fprintf(stderr, "%s: cannot read %s\n", prog, args[2]);
        return kExitUsage;
    }
    if (!read_file(args[3], minisig)) {
        std::fprintf(stderr, "%s: cannot read %s\n", prog, args[3]);
        return kExitUsage;
    }

    namespace rs = helix::release_signature;
    const rs::ChannelKeys keys = key != nullptr ? rs::ChannelKeys{key, {}} : rs::kTrustedKeys;
    const rs::Verdict verdict = rs::verify_channel_manifest(manifest, minisig, args[1], keys);
    if (verdict != rs::Verdict::Ok) {
        std::fprintf(stderr, "%s\n", rs::describe(verdict));
        return kExitRefused;
    }
    std::printf("verified\n");
    return kExitVerified;
}

} // namespace helix::verify_cli
