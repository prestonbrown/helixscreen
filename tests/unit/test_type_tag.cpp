// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// helix::type_tag<T>() is the RTTI-free map key of PanelWidgetManager's
// shared-resource store: no two types share a tag.

#include "helix_type_tag.h"
#include "panel_widget_manager.h"

#include <cstddef>
#include <memory>
#include <set>
#include <string>

#include "../catch_amalgamated.hpp"

namespace {

struct TagA {};
struct TagB {};

/// Base/derived pair for the interface-typed registration case: production
/// registers IMoonrakerAPI, not the concrete API type.
struct ITagService {
    virtual ~ITagService() = default;
    virtual int value() const = 0;
};

struct TagServiceImpl : ITagService {
    int value() const override {
        return 7;
    }
};

/// Flips a flag on destruction so ownership (or the lack of it) is observable.
struct DeathWatch {
    bool* flag;
    explicit DeathWatch(bool* f) : flag(f) {}
    ~DeathWatch() {
        *flag = true;
    }
};

} // namespace

TEST_CASE("type_tag: distinct types get distinct tags", "[type_tag]") {
    const std::set<std::size_t> tags{
        helix::type_tag<TagA>(),          helix::type_tag<TagB>(),
        helix::type_tag<int>(),           helix::type_tag<double>(),
        helix::type_tag<std::string>(),   helix::type_tag<ITagService>(),
        helix::type_tag<TagServiceImpl>()};
    REQUIRE(tags.size() == 7);
}

TEST_CASE("PanelWidgetManager: type-tag keyed shared resources round-trip", "[type_tag]") {
    auto& mgr = helix::PanelWidgetManager::instance();
    mgr.clear_shared_resources();
    REQUIRE(mgr.shared_resource<TagA>() == nullptr);

    auto first = std::make_shared<std::string>("first");
    mgr.register_shared_resource<std::string>(first);
    REQUIRE(mgr.shared_resource<std::string>() == first.get());
    mgr.register_shared_resource<std::string>(std::make_shared<std::string>("second"));
    REQUIRE(*mgr.shared_resource<std::string>() == "second");

    // The tag is the key, so the concrete type is a different slot from the interface.
    std::shared_ptr<ITagService> svc = std::make_shared<TagServiceImpl>();
    mgr.register_shared_resource<ITagService>(svc);
    REQUIRE(mgr.shared_resource<ITagService>() == svc.get());
    REQUIRE(mgr.shared_resource<ITagService>()->value() == 7);
    REQUIRE(mgr.shared_resource<TagServiceImpl>() == nullptr);

    // shared_ptr registration keeps ownership and destroys as T.
    bool destroyed = false;
    mgr.register_shared_resource<DeathWatch>(std::make_shared<DeathWatch>(&destroyed));
    REQUIRE_FALSE(destroyed);
    mgr.clear_shared_resources();
    REQUIRE(destroyed);

    // Raw pointer registration is non-owning.
    destroyed = false;
    auto watched = std::make_unique<DeathWatch>(&destroyed);
    mgr.register_shared_resource<DeathWatch>(watched.get());
    REQUIRE(mgr.shared_resource<DeathWatch>() == watched.get());
    mgr.clear_shared_resources();
    REQUIRE_FALSE(destroyed);
}
