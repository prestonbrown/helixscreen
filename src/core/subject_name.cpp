// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/subject_name.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace helix {

/// One interned name: a count of the handles on it, with its NUL-terminated
/// text stored right after the header in the same allocation. Allocated once
/// at its exact size and never moved, so the pool's string_view key into the
/// text stays valid until the node is erased and freed together with it.
struct SubjectName::Node {
    std::uint32_t refs;
    std::uint32_t length;

    char* text() noexcept {
        return reinterpret_cast<char*>(this + 1);
    }
    std::string_view view() noexcept {
        return std::string_view(text(), length);
    }
};

namespace {

struct Pool {
    std::mutex mutex;
    std::unordered_map<std::string_view, SubjectName::Node*> nodes;
};

/// Never destroyed: handles held by statics are released from the atexit chain.
Pool& pool() {
    static auto* p = new Pool();
    return *p;
}

SubjectName::Node* make_node(std::string_view name) {
    auto* node =
        static_cast<SubjectName::Node*>(std::malloc(sizeof(SubjectName::Node) + name.size() + 1));
    if (node == nullptr) {
        std::abort();
    }
    node->refs = 1;
    node->length = static_cast<std::uint32_t>(name.size());
    std::memcpy(node->text(), name.data(), name.size());
    node->text()[name.size()] = '\0';
    return node;
}

} // namespace

SubjectName::SubjectName(std::string_view name) {
    auto& p = pool();
    std::lock_guard<std::mutex> lock(p.mutex);
    auto it = p.nodes.find(name);
    if (it != p.nodes.end()) {
        ++it->second->refs;
        node_ = it->second;
        return;
    }
    node_ = make_node(name);
    p.nodes.emplace(node_->view(), node_);
}

SubjectName::SubjectName(const char* name) : SubjectName() {
    if (name != nullptr) {
        *this = SubjectName(std::string_view(name));
    }
}

SubjectName SubjectName::find(std::string_view name) {
    auto& p = pool();
    std::lock_guard<std::mutex> lock(p.mutex);
    auto it = p.nodes.find(name);
    if (it == p.nodes.end()) {
        return SubjectName();
    }
    ++it->second->refs;
    return SubjectName(it->second);
}

SubjectName::SubjectName(const SubjectName& other) noexcept : node_(other.node_) {
    if (node_ != nullptr) {
        std::lock_guard<std::mutex> lock(pool().mutex);
        ++node_->refs;
    }
}

SubjectName& SubjectName::operator=(const SubjectName& other) noexcept {
    if (node_ != other.node_) {
        SubjectName copy(other);
        release();
        node_ = copy.node_;
        copy.node_ = nullptr;
    }
    return *this;
}

SubjectName& SubjectName::operator=(SubjectName&& other) noexcept {
    if (this != &other) {
        release();
        node_ = other.node_;
        other.node_ = nullptr;
    }
    return *this;
}

SubjectName::~SubjectName() {
    release();
}

void SubjectName::release() noexcept {
    if (node_ == nullptr) {
        return;
    }
    Node* node = node_;
    node_ = nullptr;
    auto& p = pool();
    std::lock_guard<std::mutex> lock(p.mutex);
    // The count drops under the same lock find() takes, so a node at zero is
    // never handed out again between the decrement and the erase.
    if (--node->refs == 0) {
        p.nodes.erase(node->view());
        std::free(node);
    }
}

const char* SubjectName::c_str() const noexcept {
    return node_ != nullptr ? node_->text() : "";
}

std::string_view SubjectName::view() const noexcept {
    return node_ != nullptr ? node_->view() : std::string_view();
}

std::size_t SubjectName::pool_size() {
    auto& p = pool();
    std::lock_guard<std::mutex> lock(p.mutex);
    return p.nodes.size();
}

} // namespace helix
