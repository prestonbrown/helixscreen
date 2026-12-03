// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "web_setup_icons.h"

#include "ui_user_icons.h"

#include "app_globals.h"
#include "config.h"
#include "core/data_root_resolver.h"
#include "core/file_io.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "json_utils.h"
#include "panel_widget_registry.h"
#include "user_icons.h"
#include "web_setup_files.h"
#include "web_setup_sounds.h"

#include <spdlog/spdlog.h>

#include <cerrno>
#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <set>
#include <sys/stat.h>
#include <unistd.h>

#include "hv/json.hpp"

namespace helix::web_setup {

namespace icons = ::helix::user_icons;

/// What tells one file from another that later took its name.
struct FileIdentity {
    uint64_t inode = 0;
    uint64_t size = 0;
    int64_t mtime_ns = 0;
    bool valid = false;

    static FileIdentity of(const std::string& path) {
        struct stat st {};
        if (::lstat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
            return {};
        }
#if defined(__APPLE__)
        const auto& m = st.st_mtimespec;
#else
        const auto& m = st.st_mtim;
#endif
        return {static_cast<uint64_t>(st.st_ino), static_cast<uint64_t>(st.st_size),
                static_cast<int64_t>(m.tv_sec) * 1000000000 + m.tv_nsec, true};
    }
    bool operator==(const FileIdentity& o) const {
        return valid && o.valid && inode == o.inode && size == o.size && mtime_ns == o.mtime_ns;
    }
};

struct IconsEndpoint::Last {
    enum class Kind { None, Upload, Delete };
    std::mutex mutex;
    Kind kind = Kind::None;
    std::string name;
    std::string filename; ///< the uploaded or deleted icon's file name
    std::string bytes;    ///< a deleted icon's file, at most kMaxSourceBytes
    /// The uploaded file as it was placed: a revert removes only that same file.
    FileIdentity placed;
};

namespace {

/// How many icons one list request converts; the rest are listed as "pending" and
/// converted by later requests or the first picker that shows them.
constexpr size_t kMaxConversionsPerList = 4;

SetupReply json_reply(int status, const nlohmann::json& j) {
    return {status, json_util::safe_dump(j)};
}

/// Writes @p bytes to @p path, which must not exist, through a temp file beside it.
bool write_new_file(const std::string& path, const std::string& bytes) {
    const std::string tmp = path + ".part";
    ::unlink(tmp.c_str());
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) {
        return false;
    }
    size_t done = 0;
    while (done < bytes.size()) {
        const ssize_t n = ::write(fd, bytes.data() + done, bytes.size() - done);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        done += static_cast<size_t>(n);
    }
    const bool written = done == bytes.size() && ::fsync(fd) == 0;
    ::close(fd);
    if (!written || !rename_no_replace(tmp, path)) {
        ::unlink(tmp.c_str());
        return false;
    }
    return true;
}

/// The icon's name from a delete or revert body, or empty.
std::string body_name(const std::string& body) {
    const auto j = nlohmann::json::parse(body, nullptr, false);
    return j.is_object() ? json_util::safe_string(j, "name") : std::string();
}

} // namespace

IconsEndpoint::IconsEndpoint(Env env) : env_(std::move(env)), last_(std::make_shared<Last>()) {}

void IconsEndpoint::forget() {
    std::lock_guard<std::mutex> lock(last_->mutex);
    last_->kind = Last::Kind::None;
    last_->bytes.clear();
}

SetupReply IconsEndpoint::handle(SetupRoute route, const std::string& body,
                                 const std::string& query) {
    switch (route) {
    case SetupRoute::GetIcons: {
        icons::Store store(env_.icons_dir, env_.cache_dir);
        if (store.scan() && env_.icons_changed) {
            env_.icons_changed(); // a replaced file's old cache went: the screen rereads
        }
        // A conversion failure shows in the status, and stays recorded beside the cache,
        // so a failing file is decoded once, not on every request.
        std::set<std::string> pending;
        size_t converted = 0;
        for (const icons::Icon& icon : store.icons()) {
            if (icon.status != icons::Status::Ok || store.is_converted(icon.name)) {
                continue;
            }
            if (converted++ < kMaxConversionsPerList) {
                store.cached_bin(icon.name);
            } else {
                pending.insert(icon.name);
            }
        }
        nlohmann::json list = nlohmann::json::array();
        for (const icons::Icon& icon : store.icons()) {
            nlohmann::json users = nlohmann::json::array();
            if (env_.used_by && icon.status != icons::Status::Duplicate) {
                for (const std::string& u : env_.used_by(icon.name)) {
                    users.push_back(u);
                }
            }
            nlohmann::json entry = {{"name", icon.name},
                                    {"file", icon.filename},
                                    {"status", pending.count(icon.name)
                                                   ? "pending"
                                                   : icons::status_reason(icon.status)},
                                    {"used_by", std::move(users)}};
            if (const auto style = store.style(icon.name)) {
                entry["style"] = icons::style_name(*style); // "mono" takes the tile's color
            }
            list.push_back(std::move(entry));
        }
        return json_reply(200, {{"icons", std::move(list)},
                                {"max_bytes", icons::kMaxSourceBytes},
                                {"max_side", icons::kMaxSourceSide},
                                {"max_icons", icons::kMaxIcons}});
    }
    case SetupRoute::UploadIcon:
        return upload(body, query);
    case SetupRoute::DownloadIcon: {
        const std::string name = query_param(query, "name");
        icons::Store store(env_.icons_dir, env_.cache_dir);
        store.scan();
        const icons::Icon* icon = icons::is_valid_name(name) ? store.find(name) : nullptr;
        if (!icon) {
            return json_reply(404, {{"reason", "no_icon"}});
        }
        const std::string path = env_.icons_dir + "/" + icon->filename;
        const icons::ImageFormat format = icons::sniff_file(path);
        SetupReply r;
        r.download = FileDownload::open(path);
        if (!r.download || format == icons::ImageFormat::Unknown) {
            return json_reply(404, {{"reason", "no_icon"}});
        }
        r.content_type = icons::mime_type_for(format);
        // The icon's name, never the folder's file name, which may hold any character.
        r.filename = icon->name + icons::extension_for(format);
        return r;
    }
    case SetupRoute::DeleteIcon:
        return remove(body);
    case SetupRoute::RevertIcons:
        return revert();
    default:
        break;
    }
    return {404};
}

SetupReply IconsEndpoint::upload(const std::string& length_text, const std::string& query) {
    const std::string name = query_param(query, "name");
    if (!icons::is_valid_name(name)) {
        return json_reply(400, {{"reason", "bad_name"}});
    }
    const auto length = text_io::parse_int<unsigned long long>(length_text);
    if (!length || *length == 0) {
        return json_reply(400, {{"reason", "empty"}});
    }
    if (*length > icons::kMaxSourceBytes) {
        return json_reply(413, {{"reason", "too_large"}, {"max_bytes", icons::kMaxSourceBytes}});
    }
    std::error_code ec;
    std::filesystem::create_directories(env_.icons_dir, ec);
    std::filesystem::create_directories(env_.cache_dir, ec);
    icons::Store store(env_.icons_dir, env_.cache_dir);
    store.scan();
    if (store.find(name)) {
        return json_reply(409, {{"reason", "exists"}});
    }
    if (store.usable_names().size() >= icons::kMaxIcons) {
        return json_reply(409, {{"reason", "limit"}, {"max_icons", icons::kMaxIcons}});
    }
    if (env_.free_bytes && env_.free_bytes(env_.icons_dir) < *length + kSpareDiskBytes) {
        return json_reply(507, {{"reason", "no_space"}});
    }
    // Checked and converted in full before it is placed: a file the pickers would refuse
    // never reaches the folder.
    // The key the temp file's cache was made under; the move into place changes the
    // file's change time, so the cache follows it to the placed file's key.
    auto tmp_key = std::make_shared<std::string>();
    FileUpload::Check check = [icons_dir = env_.icons_dir, cache_dir = env_.cache_dir, name,
                               tmp_key](const std::string& tmp) -> FileUpload::Verdict {
        icons::ImageFormat format = icons::ImageFormat::Unknown;
        icons::Status status = icons::check_file(tmp, &format);
        if (status == icons::Status::Ok) {
            *tmp_key = icons::cache_key(tmp);
            status = tmp_key->empty() ? icons::Status::Missing
                                      : icons::convert_once(tmp, cache_dir, name, *tmp_key);
        }
        if (status != icons::Status::Ok) {
            ::unlink(icons::failure_file(cache_dir, name, *tmp_key).c_str());
            return {
                {}, icons::status_reason(status), status == icons::Status::WriteFailed ? 507 : 400};
        }
        return {icons_dir + "/" + name + icons::extension_for(format), {}};
    };
    FileUpload::Placed placed = [last = last_, name, cache_dir = env_.cache_dir, tmp_key,
                                 changed = env_.icons_changed](const std::string& final_path) {
        ::rename(icons::cache_file(cache_dir, name, *tmp_key).c_str(),
                 icons::cache_file(cache_dir, name, icons::cache_key(final_path)).c_str());
        {
            std::lock_guard<std::mutex> lock(last->mutex);
            last->kind = Last::Kind::Upload;
            last->name = name;
            last->filename = std::filesystem::path(final_path).filename().string();
            last->placed = FileIdentity::of(final_path);
            last->bytes.clear();
        }
        if (changed) {
            changed();
        }
    };
    SetupReply r;
    r.upload = FileUpload::open_checked(env_.icons_dir + "/" + name + ".part", std::move(check),
                                        name, std::move(placed));
    if (!r.upload) {
        return json_reply(507, {{"reason", "write_failed"}});
    }
    return r;
}

SetupReply IconsEndpoint::remove(const std::string& body) {
    const std::string name = body_name(body);
    icons::Store store(env_.icons_dir, env_.cache_dir);
    store.scan();
    const icons::Icon* icon = icons::is_valid_name(name) ? store.find(name) : nullptr;
    if (!icon) {
        return json_reply(404, {{"reason", "no_icon"}});
    }
    if (env_.used_by) {
        const std::vector<std::string> users = env_.used_by(name);
        if (!users.empty()) {
            return json_reply(409, {{"reason", "in_use"}, {"used_by", users}});
        }
    }
    const std::string path = env_.icons_dir + "/" + icon->filename;
    const std::string filename = icon->filename;
    // Kept for the revert; a file over the upload limit (dropped in by hand) has none.
    std::vector<uint8_t> kept;
    std::string bytes;
    if (icons::read_icon_file(path, kept) == icons::Status::Ok) {
        bytes.assign(kept.begin(), kept.end());
    }
    if (::unlink(path.c_str()) != 0) {
        return json_reply(500, {{"reason", "delete_failed"}});
    }
    store.scan(); // drops the cache file
    spdlog::info("[WebSetup] Icon '{}' deleted by a paired browser", name);
    {
        std::lock_guard<std::mutex> lock(last_->mutex);
        last_->kind = bytes.empty() ? Last::Kind::None : Last::Kind::Delete;
        last_->name = name;
        last_->filename = filename;
        last_->bytes = std::move(bytes);
    }
    if (env_.icons_changed) {
        env_.icons_changed();
    }
    return json_reply(200, {{"deleted", name}});
}

SetupReply IconsEndpoint::revert() {
    std::unique_lock<std::mutex> lock(last_->mutex);
    const Last::Kind kind = last_->kind;
    const std::string name = last_->name;
    if (kind == Last::Kind::None) {
        return json_reply(404, {{"reason", "nothing_to_revert"}});
    }
    icons::Store store(env_.icons_dir, env_.cache_dir);
    store.scan();
    const icons::Icon* icon = store.find(name);
    if (kind == Last::Kind::Upload) {
        // Only the very file the upload placed: one put in by hand under that name since,
        // in any format, is not this revert's to remove.
        const std::string placed_path = env_.icons_dir + "/" + last_->filename;
        if (!icon || icon->filename != last_->filename ||
            !(FileIdentity::of(placed_path) == last_->placed)) {
            last_->kind = Last::Kind::None;
            return json_reply(409, {{"reason", "changed_on_device"}});
        }
        if (env_.used_by) {
            const std::vector<std::string> users = env_.used_by(name);
            if (!users.empty()) {
                return json_reply(409, {{"reason", "in_use"}, {"used_by", users}});
            }
        }
        if (::unlink((env_.icons_dir + "/" + icon->filename).c_str()) != 0) {
            return json_reply(500, {{"reason", "delete_failed"}});
        }
        store.scan();
    } else {
        if (icon) {
            last_->kind = Last::Kind::None;
            return json_reply(409, {{"reason", "exists"}});
        }
        if (!write_new_file(env_.icons_dir + "/" + last_->filename, last_->bytes)) {
            return json_reply(507, {{"reason", "write_failed"}});
        }
    }
    last_->kind = Last::Kind::None;
    last_->bytes.clear();
    lock.unlock();
    spdlog::info("[WebSetup] Icon change to '{}' reverted by a paired browser", name);
    if (env_.icons_changed) {
        env_.icons_changed();
    }
    return json_reply(200, {{"reverted", name}});
}

namespace {

/// Every widget entry under @p node whose config shows @p source, by widget id.
void collect_users(const nlohmann::json& node, const std::string& source,
                   std::vector<std::string>& ids) {
    if (node.is_object()) {
        const auto config = node.find("config");
        const auto id = node.find("id");
        if (config != node.end() && config->is_object() && id != node.end() && id->is_string()) {
            const auto icon = config->find("icon");
            if (icon != config->end() && icon->is_string() &&
                icon->get_ref<const std::string&>() == source) {
                ids.push_back(id->get<std::string>());
            }
        }
        for (const auto& [key, value] : node.items()) {
            collect_users(value, source, ids);
        }
    } else if (node.is_array()) {
        for (const auto& value : node) {
            collect_users(value, source, ids);
        }
    }
}

} // namespace

std::vector<std::string> widgets_showing(const nlohmann::json& panel_widgets,
                                         const std::string& source) {
    std::vector<std::string> ids;
    collect_users(panel_widgets, source, ids);
    return ids;
}

IconsEndpoint::Env app_icons_env() {
    IconsEndpoint::Env env;
    env.icons_dir = helix::writable_path("icons");
    env.cache_dir = get_helix_cache_dir("icons");
    env.free_bytes = disk_free_bytes;
    env.used_by = [](const std::string& name) {
        std::vector<std::string> users;
        Config* cfg = Config::get_instance();
        if (!cfg) {
            return users;
        }
        const std::string source = icons::icon_source(name);
        for (const std::string& printer : cfg->get_printer_ids()) {
            const auto widgets =
                cfg->get<nlohmann::json>("/printers/" + printer + "/panel_widgets", nullptr);
            for (const std::string& id : widgets_showing(widgets, source)) {
                const PanelWidgetDef* def = find_widget_def(id);
                const std::string tile = def && def->display_name ? def->display_name : id;
                users.push_back(cfg->get_printer_display_name(printer, printer) + ": " + tile);
            }
        }
        return users;
    };
    env.icons_changed = [] {
        ui::queue_update("web_setup::icons", [] { ui::user_icons::refresh(); });
    };
    return env;
}

} // namespace helix::web_setup
