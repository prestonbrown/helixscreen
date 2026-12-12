// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// MdnsDiscovery on iOS. Sending multicast through a BSD socket needs an entitlement Apple
// grants by hand, so the raw-socket implementation (src/network/mdns_discovery.cpp) is
// not built here. Network.framework browses for the service and dns_sd resolves each
// instance; both go through mDNSResponder, which needs only NSBonjourServices and the
// Local Network permission.
//
// Threading: every browser handler and DNSService callback runs on one serial dispatch
// queue, which alone touches the Session's state. Results reach the main thread through
// a LifetimeToken's defer(), and stop() invalidates the token on the main thread, so a
// result already queued is dropped. stop() also tears the Session down on its queue
// with dispatch_sync, after which no handler or callback runs again.
//
// Every dns_sd query of a Session shares one connection to mDNSResponder
// (kDNSServiceFlagsShareConnection), so a crowded network costs one socket, not two per
// instance. Child refs are freed before the shared one, always on the queue.

#include "async_lifetime_guard.h"
#include "bonjour_printers.h"
#include "mdns_discovery.h"

#include <spdlog/spdlog.h>

#import <Network/Network.h>
#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <dns_sd.h>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using namespace helix;

namespace {

/// Instances a Session resolves at once; more are left unlisted.
constexpr size_t kMaxInstances = 64;

/// Wait before reconnecting to mDNSResponder, so a daemon that stays down is retried
/// once a second instead of in a busy loop.
constexpr int64_t kReconnectDelayNs = 1000LL * 1000 * 1000;

/// What the main thread reads: the published list and the caller's callback.
struct Published {
    std::mutex mutex;
    IMdnsDiscovery::DiscoveryCallback callback;
    std::vector<DiscoveredPrinter> printers;
    bool sent_once = false;
    std::atomic<bool> running{false};
};

class Session;

/// One browsed instance and its live resolve and address queries.
struct Instance {
    Session* session = nullptr;
    BonjourService service;
    std::string type;       ///< Bonjour type the browser reported, for re-resolving
    std::string domain;     ///< Bonjour domain the browser reported
    int browse_results = 0; ///< One per interface the browser reports it on
    DNSServiceRef resolve = nullptr;
    DNSServiceRef addrinfo = nullptr;

    void stop_addrinfo() {
        if (addrinfo) {
            DNSServiceRefDeallocate(addrinfo);
            addrinfo = nullptr;
        }
    }
    void stop_all() {
        stop_addrinfo();
        if (resolve) {
            DNSServiceRefDeallocate(resolve);
            resolve = nullptr;
        }
    }
};

/// One browse, from start() to stop(). Everything but the constructor runs on queue_.
class Session : public std::enable_shared_from_this<Session> {
  public:
    Session(BonjourServiceType type, dispatch_queue_t queue, LifetimeToken token,
            std::shared_ptr<Published> published)
        : type_(std::move(type)), queue_(queue), token_(std::move(token)),
          published_(std::move(published)) {}

    void begin() {
        nw_browse_descriptor_t descriptor =
            nw_browse_descriptor_create_bonjour_service(type_.type.c_str(), type_.domain.c_str());
        nw_parameters_t parameters = nw_parameters_create();
        browser_ = nw_browser_create(descriptor, parameters);
        nw_browser_set_queue(browser_, queue_);

        std::weak_ptr<Session> weak = shared_from_this();
        nw_browser_set_state_changed_handler(
            browser_, ^(nw_browser_state_t state, nw_error_t error) {
              if (auto strong = weak.lock(); strong && strong->live_)
                  strong->on_state(state, error);
            });
        nw_browser_set_browse_results_changed_handler(browser_, ^(nw_browse_result_t old_result,
                                                                  nw_browse_result_t new_result,
                                                                  bool /*batch_complete*/) {
          if (auto strong = weak.lock(); strong && strong->live_)
              strong->on_result(old_result, new_result);
        });
        if (!open_connection())
            schedule_reconnect();
        nw_browser_start(browser_);
    }

    void shutdown() {
        live_ = false;
        if (browser_) {
            nw_browser_cancel(browser_);
            browser_ = nil;
        }
        for (auto& [name, instance] : instances_)
            instance->stop_all();
        instances_.clear();
        close_connection();
    }

    /// Send the current list to the caller, changed or not.
    void republish() {
        {
            std::lock_guard<std::mutex> lock(published_->mutex);
            published_->sent_once = false;
        }
        publish();
    }

    /// Recompute the list and send it to the main thread when it changed, and always
    /// the first time, so the caller learns an empty network is empty.
    void publish() {
        std::vector<BonjourService> services;
        services.reserve(instances_.size());
        for (const auto& [name, instance] : instances_)
            services.push_back(instance->service);
        auto printers = bonjour_printers(services);

        IMdnsDiscovery::DiscoveryCallback callback;
        {
            std::lock_guard<std::mutex> lock(published_->mutex);
            if (published_->sent_once &&
                !discovered_printers_differ(printers, published_->printers))
                return;
            published_->sent_once = true;
            published_->printers = printers;
            callback = published_->callback;
            spdlog::info("[MdnsDiscovery] Found {} services for {}", printers.size(), type_.type);
        }
        if (!callback)
            return;
        token_.defer("MdnsDiscovery::ios_update",
                     [callback, printers = std::move(printers)]() { callback(printers); });
    }

  private:
    /// Open the connection every query of this Session shares. False leaves none open.
    bool open_connection() {
        DNSServiceErrorType err = DNSServiceCreateConnection(&connection_);
        if (err != kDNSServiceErr_NoError) {
            spdlog::warn("[MdnsDiscovery] No connection to mDNSResponder: error {}", err);
            connection_ = nullptr;
            return false;
        }
        err = DNSServiceSetDispatchQueue(connection_, queue_);
        if (err != kDNSServiceErr_NoError) {
            spdlog::warn("[MdnsDiscovery] mDNSResponder connection has no queue: error {}", err);
            close_connection();
            return false;
        }
        return true;
    }

    void close_connection() {
        if (connection_) {
            DNSServiceRefDeallocate(connection_);
            connection_ = nullptr;
        }
    }

    /// Rebuild every dns_sd query on a fresh connection, a moment from now. Runs on the
    /// queue outside any callback, so no ref is freed while its own callback is running.
    /// The browser keeps running throughout.
    void schedule_reconnect() {
        if (reconnect_pending_)
            return;
        reconnect_pending_ = true;
        std::weak_ptr<Session> weak = weak_from_this();
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, kReconnectDelayNs), queue_, ^{
          if (auto strong = weak.lock(); strong && strong->live_)
              strong->reconnect();
        });
    }

    void reconnect() {
        reconnect_pending_ = false;
        spdlog::info("[MdnsDiscovery] Reconnecting to mDNSResponder for {}", type_.type);
        for (auto& [name, instance] : instances_)
            instance->stop_all();
        close_connection();
        if (!open_connection()) {
            schedule_reconnect();
            return;
        }
        for (auto it = instances_.begin(); it != instances_.end();) {
            Instance& instance = *it->second;
            instance.service.hostname.clear();
            instance.service.addresses.clear();
            if (start_resolve(instance))
                ++it;
            else
                it = instances_.erase(it);
        }
        publish();
    }

    /// Start resolving @p instance on the shared connection.
    bool start_resolve(Instance& instance) {
        if (!connection_)
            return false;
        DNSServiceRef ref = connection_;
        const DNSServiceErrorType err =
            DNSServiceResolve(&ref, kDNSServiceFlagsShareConnection, kDNSServiceInterfaceIndexAny,
                              instance.service.instance_name.c_str(), instance.type.c_str(),
                              instance.domain.c_str(), &Session::on_resolved, &instance);
        if (err != kDNSServiceErr_NoError) {
            spdlog::warn("[MdnsDiscovery] Resolve of '{}' could not start: error {}",
                         instance.service.instance_name, err);
            return false;
        }
        instance.resolve = ref;
        return true;
    }

    void on_state(nw_browser_state_t state, nw_error_t error) {
        switch (state) {
        case nw_browser_state_ready:
            spdlog::debug("[MdnsDiscovery] Browsing for {} in {}", type_.type, type_.domain);
            publish();
            break;
        case nw_browser_state_waiting:
            // Local Network permission denied, or no usable interface yet. The browser
            // resumes by itself when that changes.
            spdlog::warn("[MdnsDiscovery] Browse for {} waiting: error {}", type_.type,
                         error ? nw_error_get_error_code(error) : 0);
            publish();
            break;
        case nw_browser_state_failed:
            spdlog::warn("[MdnsDiscovery] Browse for {} failed: error {}", type_.type,
                         error ? nw_error_get_error_code(error) : 0);
            published_->running.store(false);
            publish();
            break;
        default:
            break;
        }
    }

    void on_result(nw_browse_result_t old_result, nw_browse_result_t new_result) {
        if (new_result && !old_result) {
            added(nw_browse_result_copy_endpoint(new_result));
        } else if (old_result && !new_result) {
            removed(nw_browse_result_copy_endpoint(old_result));
        }
        // A change to an existing result (TXT, interfaces) arrives through the live
        // resolve instead.
    }

    void added(nw_endpoint_t endpoint) {
        const char* name = nw_endpoint_get_bonjour_service_name(endpoint);
        if (!name)
            return;
        if (auto known = instances_.find(name); known != instances_.end()) {
            ++known->second->browse_results;
            return;
        }
        if (instances_.size() >= kMaxInstances) {
            ++dropped_;
            spdlog::debug("[MdnsDiscovery] Over {} instances of {}: '{}' left out ({} so far)",
                          kMaxInstances, type_.type, name, dropped_);
            return;
        }
        auto& slot = instances_[name];
        slot = std::make_unique<Instance>();
        slot->session = this;
        slot->service.instance_name = name;
        slot->browse_results = 1;
        spdlog::debug("[MdnsDiscovery] Found instance '{}' of {}", name, type_.type);

        const char* type = nw_endpoint_get_bonjour_service_type(endpoint);
        const char* domain = nw_endpoint_get_bonjour_service_domain(endpoint);
        slot->type = type ? type : type_.type;
        slot->domain = domain ? domain : type_.domain;
        // Without a resolve the slot is dropped, so the next browse result retries it.
        if (!start_resolve(*slot))
            instances_.erase(name);
    }

    void removed(nw_endpoint_t endpoint) {
        const char* name = nw_endpoint_get_bonjour_service_name(endpoint);
        if (!name)
            return;
        auto it = instances_.find(name);
        if (it == instances_.end() || --it->second->browse_results > 0)
            return;
        spdlog::debug("[MdnsDiscovery] Lost instance '{}' of {}", name, type_.type);
        it->second->stop_all();
        instances_.erase(it);
        publish();
    }

    static void on_resolved(DNSServiceRef /*ref*/, DNSServiceFlags /*flags*/,
                            uint32_t /*interface*/, DNSServiceErrorType err,
                            const char* /*fullname*/, const char* hosttarget, uint16_t port_be,
                            uint16_t txt_len, const unsigned char* txt, void* context) {
        auto* instance = static_cast<Instance*>(context);
        Session* session = instance->session;
        if (!session->live_)
            return;
        if (err == kDNSServiceErr_ServiceNotRunning) {
            session->schedule_reconnect();
            return;
        }
        if (err != kDNSServiceErr_NoError || !hosttarget) {
            spdlog::debug("[MdnsDiscovery] Resolve of '{}' failed: error {}",
                          instance->service.instance_name, err);
            return;
        }

        BonjourService& service = instance->service;
        service.port = ntohs(port_be);
        service.txt = MdnsTxtFields{};
        const uint16_t count = TXTRecordGetCount(txt_len, txt);
        for (uint16_t i = 0; i < count; ++i) {
            char key[256];
            uint8_t value_len = 0;
            const void* value = nullptr;
            if (TXTRecordGetItemAtIndex(txt_len, txt, i, sizeof(key), key, &value_len, &value) !=
                kDNSServiceErr_NoError)
                continue;
            std::string text;
            if (value && value_len > 0)
                text.assign(static_cast<const char*>(value), value_len);
            apply_mdns_txt_entry(service.txt, key, text);
        }

        spdlog::debug("[MdnsDiscovery] Resolved '{}' -> {}:{}", service.instance_name, hosttarget,
                      service.port);

        if ((service.hostname != hosttarget || !instance->addrinfo) && session->connection_) {
            instance->stop_addrinfo();
            service.hostname = hosttarget;
            service.addresses.clear();
            DNSServiceRef ref = session->connection_;
            const DNSServiceErrorType aerr = DNSServiceGetAddrInfo(
                &ref, kDNSServiceFlagsShareConnection, kDNSServiceInterfaceIndexAny,
                kDNSServiceProtocol_IPv4 | kDNSServiceProtocol_IPv6, hosttarget,
                &Session::on_address, instance);
            if (aerr != kDNSServiceErr_NoError) {
                spdlog::warn("[MdnsDiscovery] Address lookup for {} could not start: error {}",
                             hosttarget, aerr);
            } else {
                instance->addrinfo = ref;
            }
        }
        session->publish();
    }

    static void on_address(DNSServiceRef /*ref*/, DNSServiceFlags flags, uint32_t /*interface*/,
                           DNSServiceErrorType err, const char* hostname,
                           const struct sockaddr* address, uint32_t /*ttl*/, void* context) {
        auto* instance = static_cast<Instance*>(context);
        Session* session = instance->session;
        if (!session->live_)
            return;
        if (err == kDNSServiceErr_ServiceNotRunning) {
            session->schedule_reconnect();
            return;
        }
        // A missing AAAA (or A) record is an answer too: no address of that family.
        if (err == kDNSServiceErr_NoError && address) {
            char text[INET6_ADDRSTRLEN] = {};
            const void* raw = nullptr;
            if (address->sa_family == AF_INET)
                raw = &reinterpret_cast<const sockaddr_in*>(address)->sin_addr;
            else if (address->sa_family == AF_INET6)
                raw = &reinterpret_cast<const sockaddr_in6*>(address)->sin6_addr;
            if (raw && inet_ntop(address->sa_family, raw, text, sizeof(text))) {
                auto& list = instance->service.addresses;
                auto it = std::find(list.begin(), list.end(), text);
                if (flags & kDNSServiceFlagsAdd) {
                    if (it == list.end()) {
                        list.emplace_back(text);
                        spdlog::debug("[MdnsDiscovery] {} -> {}", hostname ? hostname : "?", text);
                    }
                } else if (it != list.end()) {
                    list.erase(it);
                }
            }
        } else if (err != kDNSServiceErr_NoSuchRecord) {
            spdlog::debug("[MdnsDiscovery] Address lookup for {} failed: error {}",
                          hostname ? hostname : "?", err);
        }
        if (!(flags & kDNSServiceFlagsMoreComing))
            session->publish();
    }

    BonjourServiceType type_;
    dispatch_queue_t queue_;
    LifetimeToken token_;
    std::shared_ptr<Published> published_;
    nw_browser_t browser_ = nil;
    DNSServiceRef connection_ = nullptr; ///< Shared by every query below; freed last
    size_t dropped_ = 0;                 ///< Instances left out past kMaxInstances
    bool reconnect_pending_ = false;
    bool live_ = true;
    std::map<std::string, std::unique_ptr<Instance>> instances_;
};

} // namespace

class MdnsDiscovery::Impl {
  public:
    explicit Impl(std::string service_type)
        : type_(split_bonjour_service_type(std::move(service_type))),
          queue_(dispatch_queue_create("org.helixscreen.mdns", DISPATCH_QUEUE_SERIAL)),
          published_(std::make_shared<Published>()) {}

    ~Impl() {
        stop();
    }

    void start(DiscoveryCallback callback) {
        {
            std::lock_guard<std::mutex> lock(published_->mutex);
            published_->callback = std::move(callback);
        }
        if (session_ && published_->running.load()) {
            // Already browsing: the new callback hears the current list now.
            std::shared_ptr<Session> session = session_;
            dispatch_async(queue_, ^{
              session->republish();
            });
            return;
        }
        // A browse that failed by itself is torn down before the next one starts.
        teardown();

        {
            std::lock_guard<std::mutex> lock(published_->mutex);
            published_->sent_once = false;
            published_->printers.clear();
        }
        published_->running.store(true);
        session_ = std::make_shared<Session>(type_, queue_, lifetime_.token(), published_);
        std::shared_ptr<Session> session = session_;
        dispatch_async(queue_, ^{
          session->begin();
        });
        spdlog::info("[MdnsDiscovery] Started discovery for {}", type_.type);
    }

    void stop() {
        lifetime_.invalidate();
        {
            std::lock_guard<std::mutex> lock(published_->mutex);
            published_->callback = nullptr;
        }
        const bool was_running = published_->running.exchange(false);
        teardown();
        if (was_running)
            spdlog::info("[MdnsDiscovery] Stopped discovery");
    }

    bool is_running() const {
        return published_->running.load();
    }

    std::vector<DiscoveredPrinter> get_printers() const {
        std::lock_guard<std::mutex> lock(published_->mutex);
        return published_->printers;
    }

  private:
    void teardown() {
        if (!session_)
            return;
        lifetime_.invalidate();
        std::shared_ptr<Session> session = std::move(session_);
        dispatch_sync(queue_, ^{
          session->shutdown();
        });
    }

    BonjourServiceType type_;
    dispatch_queue_t queue_;
    std::shared_ptr<Published> published_;
    std::shared_ptr<Session> session_;
    AsyncLifetimeGuard lifetime_;
};

MdnsDiscovery::MdnsDiscovery(std::string service_type)
    : impl_(std::make_unique<Impl>(std::move(service_type))) {}

MdnsDiscovery::~MdnsDiscovery() = default;

void MdnsDiscovery::start_discovery(DiscoveryCallback on_update) {
    impl_->start(std::move(on_update));
}

void MdnsDiscovery::stop_discovery() {
    impl_->stop();
}

bool MdnsDiscovery::is_discovering() const {
    return impl_->is_running();
}

std::vector<DiscoveredPrinter> MdnsDiscovery::get_discovered_printers() const {
    return impl_->get_printers();
}
