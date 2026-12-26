// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "web_setup_plugins.h"

#include "json_utils.h"
#include "logging_init.h"
#include "system/debug_bundle_collector.h"
#include "system/text_sanitizer.h"
#include "web_setup_files.h"

#if HELIX_HAS_PLUGINS
#include "lua_bindings.h"
#include "plugin_consent.h"
#include "plugin_host.h"
#include "plugin_manifest.h"
#include "plugin_permissions.h"
#endif

#include <spdlog/spdlog.h>

#include <deque>

#include "hv/json.hpp"

namespace helix::web_setup {

namespace {

SetupReply json_reply(int status, const nlohmann::json& j) {
    return {status, json_util::safe_dump(j)};
}

#if HELIX_HAS_PLUGINS
using plugin::EnablePlan;
using plugin::Manifest;
using plugin::PluginHost;
using plugin::PluginInfo;
using plugin::PluginStatus;
using plugin::SettingType;

const char* setting_type_name(SettingType t) {
    switch (t) {
    case SettingType::Bool:
        return "bool";
    case SettingType::Int:
        return "int";
    case SettingType::Float:
        return "float";
    case SettingType::Enum:
        return "enum";
    case SettingType::String:
        return "string";
    case SettingType::Action:
    case SettingType::Info:
        break;
    }
    return nullptr; // a button or a subject readout: the browser offers neither
}

const char* plan_name(EnablePlan::Kind k) {
    switch (k) {
    case EnablePlan::Kind::Consent:
        return "consent";
    case EnablePlan::Kind::Direct:
        return "direct";
    case EnablePlan::Kind::AlreadyOn:
        return "on";
    case EnablePlan::Kind::Refused:
        break;
    }
    return "none";
}

nlohmann::json permission_names(const plugin::PermissionSet& perms) {
    nlohmann::json a = nlohmann::json::array();
    for (plugin::Permission p : perms) {
        a.push_back(plugin::permission_name(p));
    }
    return a;
}

const PluginInfo* find_info(PluginHost& host, const std::string& id) {
    for (const PluginInfo& p : host.plugins()) {
        if (p.dir_name == id) {
            return &p;
        }
    }
    return nullptr;
}

nlohmann::json describe(PluginHost& host, const PluginInfo& info) {
    nlohmann::json j = {{"id", info.dir_name},
                        {"status", plugin::plugin_status_name(info.status)},
                        {"reason", info.reason},
                        {"enabled", info.status == PluginStatus::Loaded}};
    const EnablePlan plan = host.enable_plan(info.dir_name);
    j["action"] = plan_name(plan.kind);
    if (!info.manifest) {
        j["name"] = info.dir_name;
        return j;
    }
    const Manifest& m = *info.manifest;
    j["name"] = m.name.empty() ? info.dir_name : m.name;
    j["version"] = m.version;
    j["author"] = m.author;
    j["description"] = m.description;
    j["permissions"] = permission_names(m.permissions);
    if (plan.kind == EnablePlan::Kind::Consent) {
        j["consent"] = {
            {"message", plugin::consent_message(m, plan.grown)},
            {"permissions", permission_names(plugin::approving_permissions(m, plan.grown))}};
    }
    nlohmann::json settings = nlohmann::json::array();
    if (const nlohmann::json* stored = host.loaded_settings(info.dir_name)) {
        for (const plugin::SettingDecl& d : m.settings) {
            const char* type = setting_type_name(d.type);
            if (!type) {
                continue;
            }
            nlohmann::json row = {{"key", d.key},
                                  {"label", d.label},
                                  {"type", type},
                                  {"value", plugin::effective_setting(*stored, d)}};
            if (d.type == SettingType::Int || d.type == SettingType::Float) {
                row["min"] = d.min;
                row["max"] = d.max;
            }
            if (d.type == SettingType::Enum) {
                row["options"] = d.options;
            }
            settings.push_back(std::move(row));
        }
    }
    j["settings"] = std::move(settings);
    return j;
}

/// The body's `id` when it names a plugin the host knows; else the error reply.
const PluginInfo* body_plugin(PluginHost& host, const nlohmann::json& body,
                              std::optional<SetupReply>& error) {
    const std::string id = json_util::safe_string(body, "id");
    if (!plugin::is_valid_plugin_id(id)) {
        error = json_reply(400, {{"reason", "bad_id"}});
        return nullptr;
    }
    const PluginInfo* info = find_info(host, id);
    if (!info) {
        error = json_reply(404, {{"reason", "no_plugin"}});
    }
    return info;
}

SetupReply enable(PluginHost& host, const PluginInfo& info, const nlohmann::json& body) {
    const std::string id = info.dir_name;
    const EnablePlan plan = host.enable_plan(id);
    switch (plan.kind) {
    case EnablePlan::Kind::Refused:
        return json_reply(409, {{"reason", "cannot_enable"}});
    case EnablePlan::Kind::AlreadyOn:
        return json_reply(200, describe(host, info));
    case EnablePlan::Kind::Consent: {
        // What the browser showed the user must be what enabling grants now.
        const nlohmann::json want =
            permission_names(plugin::approving_permissions(*info.manifest, plan.grown));
        const nlohmann::json* got = json_util::find_member(body, "permissions");
        nlohmann::json approved = nlohmann::json::array();
        if (got && got->is_array()) {
            plugin::PermissionSet set;
            for (const auto& name : *got) {
                const auto p = name.is_string()
                                   ? plugin::permission_from_string(json_util::as_string(name))
                                   : std::nullopt;
                if (!p) {
                    return json_reply(400, {{"reason", "bad_permissions"}});
                }
                set.insert(*p);
            }
            approved = permission_names(set);
        }
        if (!got || approved != want) {
            return json_reply(409, {{"reason", "consent_changed"}});
        }
        break;
    }
    case EnablePlan::Kind::Direct:
        break;
    }
    spdlog::info("[WebSetup] Enabling plugin {} for a paired browser", id);
    host.enable(id);
    const PluginInfo* after = find_info(host, id);
    return after ? json_reply(200, describe(host, *after)) : SetupReply{404, {}};
}

SetupReply set_setting(PluginHost& host, const PluginInfo& info, const nlohmann::json& body) {
    const std::string key = json_util::safe_string(body, "key");
    const nlohmann::json* value = json_util::find_member(body, "value");
    const nlohmann::json* stored = host.loaded_settings(info.dir_name);
    if (!stored || !info.manifest) {
        return json_reply(409, {{"reason", "not_loaded"}});
    }
    const plugin::SettingDecl* decl = nullptr;
    for (const auto& d : info.manifest->settings) {
        if (d.key == key && setting_type_name(d.type)) {
            decl = &d;
        }
    }
    if (!decl || !value) {
        return json_reply(400, {{"reason", "invalid_value"}, {"key", key}});
    }
    // Copies: set_setting runs the plugin's on_change, whose Lua may reload or unload it
    // and free the manifest @p info and @p decl point into.
    const plugin::SettingDecl d = *decl;
    const std::string id = info.dir_name;
    const nlohmann::json v = *value;
    if (!host.set_setting(id, key, v)) {
        return json_reply(400, {{"reason", "invalid_value"}, {"key", key}});
    }
    const nlohmann::json* now = host.loaded_settings(id);
    return json_reply(200, {{"key", key}, {"value", now ? plugin::effective_setting(*now, d) : v}});
}
#endif // HELIX_HAS_PLUGINS

} // namespace

std::string plugin_log_lines(const std::string& log, const std::string& id, int max_lines,
                             const std::function<std::string(const std::string&)>& redact) {
    const std::string tag = "[plugin " + id + "]";
    std::deque<std::string> kept;
    size_t pos = 0;
    while (pos < log.size()) {
        size_t nl = log.find('\n', pos);
        if (nl == std::string::npos) {
            nl = log.size();
        }
        if (std::string_view(log).substr(pos, nl - pos).find(tag) != std::string_view::npos) {
            kept.emplace_back(log, pos, nl - pos);
            if (static_cast<int>(kept.size()) > max_lines) {
                kept.pop_front();
            }
        }
        pos = nl + 1;
    }
    std::string out;
    for (const auto& line : kept) {
        out += redact ? redact(line) : line;
        out += '\n';
    }
    return out;
}

PluginsEndpoint::PluginsEndpoint(Env env) : env_(std::move(env)) {}

SetupReply PluginsEndpoint::handle(SetupRoute route, const std::string& body,
                                   const std::string& query) {
    if (route == SetupRoute::GetPluginLog) {
        const std::string id = query_param(query, "id");
#if HELIX_HAS_PLUGINS
        if (!plugin::is_valid_plugin_id(id)) {
            return json_reply(400, {{"reason", "bad_id"}});
        }
#endif
        const int lines = log_lines_from_query(query);
        SetupReply r;
        r.content_type = "text/plain; charset=utf-8";
        r.download = std::make_shared<MadeDownload>(
            [tail = env_.ring_tail, redact = env_.redact_line, id, lines] {
                // The whole ring: a plugin's lines are a few among the app's.
                return plugin_log_lines(tail ? tail(0) : std::string(), id, lines, redact);
            });
        return r;
    }
#if HELIX_HAS_PLUGINS
    PluginHost* host = env_.host ? env_.host() : nullptr;
    if (route == SetupRoute::GetPlugins) {
        nlohmann::json list = nlohmann::json::array();
        if (host) {
            for (const PluginInfo& p : host->plugins()) {
                list.push_back(describe(*host, p));
            }
        }
        return json_reply(200, {{"available", host != nullptr}, {"plugins", std::move(list)}});
    }
    if (!host) {
        return json_reply(409, {{"reason", "no_plugins"}});
    }
    const auto j = nlohmann::json::parse(body, nullptr, false);
    if (!j.is_object()) {
        return json_reply(400, {{"reason", "bad_body"}});
    }
    std::optional<SetupReply> error;
    const PluginInfo* info = body_plugin(*host, j, error);
    if (!info) {
        return std::move(*error);
    }
    switch (route) {
    case SetupRoute::EnablePlugin:
        return enable(*host, *info, j);
    case SetupRoute::DisablePlugin: {
        spdlog::info("[WebSetup] Disabling plugin {} for a paired browser", info->dir_name);
        const std::string id = info->dir_name;
        host->disable(id);
        const PluginInfo* after = find_info(*host, id);
        return after ? json_reply(200, describe(*host, *after)) : SetupReply{404, {}};
    }
    case SetupRoute::SetPluginSetting:
        return set_setting(*host, *info, j);
    default:
        break;
    }
    return {404, {}};
#else
    (void)body;
    if (route == SetupRoute::GetPlugins) {
        return json_reply(200, {{"available", false}, {"plugins", nlohmann::json::array()}});
    }
    return json_reply(404, {{"reason", "no_plugins"}});
#endif
}

PluginsEndpoint::Env app_plugins_env() {
    PluginsEndpoint::Env env;
#if HELIX_HAS_PLUGINS
    env.host = [] { return plugin::PluginHost::live(); };
#endif
    env.ring_tail = [](int lines) { return logging::tail_ring_buffer(lines); };
    env.redact_line = [](const std::string& line) { return helix::sanitize_value(line); };
    return env;
}

} // namespace helix::web_setup
