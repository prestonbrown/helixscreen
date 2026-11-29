// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "spdlog/spdlog.h"
#include "version.h"

namespace helix::version {

bool check_version_constraint(const std::string& constraint, const std::string& version) {
    if (constraint.empty()) {
        // Empty constraint matches anything
        return true;
    }

    auto current = parse_version(version);
    if (!current) {
        spdlog::warn("[version] Failed to parse version: {}", version);
        return false;
    }

    const char* c = constraint.c_str();

    while (*c == ' ' || *c == '\t') {
        c++;
    }

    enum class Op { EQ, GT, GE, LT, LE };
    Op op = Op::EQ;

    if (c[0] == '>' && c[1] == '=') {
        op = Op::GE;
        c += 2;
    } else if (c[0] == '<' && c[1] == '=') {
        op = Op::LE;
        c += 2;
    } else if (c[0] == '>') {
        op = Op::GT;
        c += 1;
    } else if (c[0] == '<') {
        op = Op::LT;
        c += 1;
    } else if (c[0] == '=') {
        op = Op::EQ;
        c += 1;
    }
    // else: no operator means equality

    while (*c == ' ' || *c == '\t') {
        c++;
    }

    auto required = parse_version(c);
    if (!required) {
        spdlog::warn("[version] Failed to parse constraint version: {}", constraint);
        return false;
    }

    spdlog::debug("[version] Checking {} against constraint {} (op={}, required={}.{}.{})", version,
                  constraint, static_cast<int>(op), required->major, required->minor,
                  required->patch);

    // Compatibility is a question about the triple: a plugin built for 1.1.0
    // must load on 1.1.0-beta.5, which precedence would refuse.
    const Version have = current->core();
    const Version want = required->core();

    switch (op) {
    case Op::EQ:
        return have == want;
    case Op::GT:
        return have > want;
    case Op::GE:
        return have >= want;
    case Op::LT:
        return have < want;
    case Op::LE:
        return have <= want;
    }

    return false;
}

} // namespace helix::version
