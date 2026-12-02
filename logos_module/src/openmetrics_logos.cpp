// openmetrics_logos.cpp: Logos Core C++20 module implementation for `openmetrics_module`.
//
// Shared-mode provider (`logos-sdk-cpp`) exposing:
//   - `openmetrics.start`
//   - `openmetrics.stop`
//   - `openmetrics.get_info`
//   - `openmetrics.scrape`
//
// Consumes `lcn.metrics_source` providers over least-privilege Logos Core Runtime routes
// (`RouteSet` + generated `LcnNSMetricsSourceClient`), serves `/health` and `/metrics` over
// an embedded `libmicrohttpd` server bound to a validated IPv4/IPv6 literal (`listen_host`,
// default `"127.0.0.1"`), and reuses upstream `openmetrics_format.{h,cpp}` for OpenMetrics
// 1.0.0 parsing and rendering with authoritative `module="<label>"` injection.

#include "openmetrics_module.hpp"
#include "lcn_NS_metrics_source_client.hpp"
#include "lcn_metrics_source_schema.hpp"

#include "metrics_checks.h"
#include "openmetrics_format.h"

#include <logos/sdk/consumer.hpp>

#include <arpa/inet.h>
#include <microhttpd.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace logos::sdk;
using logos::client::LcnNSMetricsSourceClient;
using logos::module::OpenmetricsModuleBase;

constexpr const char* kDefaultListenHost = "127.0.0.1";
constexpr std::uint32_t kDefaultScrapeTimeoutMs = 5000u;
constexpr std::size_t kMaxScrapeResponseBytes = 2097152u;
// How soon a scrape in progress notices that its server, or the module, is stopping.
constexpr std::chrono::milliseconds kStopPoll{50};
constexpr const char* kOpenMetricsContentType =
    "application/openmetrics-text; version=1.0.0; charset=utf-8";
constexpr const char* kPlainTextContentType = "text/plain; charset=utf-8";

struct BindAddress {
    bool is_ipv6 = false;
    sockaddr_storage storage{};
};

bool parse_listen_host(std::string_view host, std::uint16_t port, BindAddress& out) noexcept {
    std::string host_str(host);
    out = BindAddress{};

    in_addr v4{};
    if (::inet_pton(AF_INET, host_str.c_str(), &v4) == 1) {
        auto* sin = reinterpret_cast<sockaddr_in*>(&out.storage);
        sin->sin_family = AF_INET;
        sin->sin_addr = v4;
        sin->sin_port = htons(port);
        out.is_ipv6 = false;
        return true;
    }

    in6_addr v6{};
    if (::inet_pton(AF_INET6, host_str.c_str(), &v6) == 1) {
        auto* sin6 = reinterpret_cast<sockaddr_in6*>(&out.storage);
        sin6->sin6_family = AF_INET6;
        sin6->sin6_addr = v6;
        sin6->sin6_port = htons(port);
        out.is_ipv6 = true;
        return true;
    }

    return false;
}

std::uint16_t resolve_bound_port(MHD_Daemon* daemon, std::uint16_t configured_port) noexcept {
    if (configured_port != 0) return configured_port;
    if (daemon == nullptr) return 0;

    if (const union MHD_DaemonInfo* info = MHD_get_daemon_info(daemon, MHD_DAEMON_INFO_BIND_PORT);
        info != nullptr && info->port != 0) {
        return info->port;
    }

    const union MHD_DaemonInfo* fd_info = MHD_get_daemon_info(daemon, MHD_DAEMON_INFO_LISTEN_FD);
    if (fd_info == nullptr || fd_info->listen_fd == MHD_INVALID_SOCKET) return 0;

    sockaddr_storage ss{};
    socklen_t slen = sizeof(ss);
    if (::getsockname(fd_info->listen_fd, reinterpret_cast<sockaddr*>(&ss), &slen) != 0) return 0;

    if (ss.ss_family == AF_INET) {
        return ntohs(reinterpret_cast<const sockaddr_in*>(&ss)->sin_port);
    }
    if (ss.ss_family == AF_INET6) {
        return ntohs(reinterpret_cast<const sockaddr_in6*>(&ss)->sin6_port);
    }
    return 0;
}

const char* metric_kind_to_str(::lcn::metrics_source::Metric_kind kind) noexcept {
    switch (kind) {
        case ::lcn::metrics_source::Metric_kind::Counter:
            return "counter";
        case ::lcn::metrics_source::Metric_kind::Gauge:
            return "gauge";
        case ::lcn::metrics_source::Metric_kind::Histogram:
            return "histogram";
        case ::lcn::metrics_source::Metric_kind::Gaugehistogram:
            return "gaugehistogram";
        case ::lcn::metrics_source::Metric_kind::Summary:
            return "summary";
        case ::lcn::metrics_source::Metric_kind::Info:
            return "info";
        case ::lcn::metrics_source::Metric_kind::Stateset:
            return "stateset";
        case ::lcn::metrics_source::Metric_kind::Unknown:
            return "unknown";
    }
    return "unknown";
}

LogosMap structured_metrics_to_payload(const std::vector<::lcn::metrics_source::Metric>& metrics) {
    LogosMap arr = LogosMap::array();
    for (const auto& m : metrics) {
        LogosMap obj = LogosMap::object();
        obj["name"] = m.name;
        obj["type"] = metric_kind_to_str(m.kind);
        if (!m.help.empty()) obj["help"] = m.help;
        obj["value"] = m.value;

        LogosMap labels = LogosMap::object();
        for (const auto& lbl : m.labels) {
            // Drop any pre-existing `module` label so the injected target label stays authoritative.
            if (!lbl.name.empty() && lbl.name != "module") {
                labels[lbl.name] = lbl.value;
            }
        }
        if (!labels.empty()) obj["labels"] = std::move(labels);
        arr.push_back(std::move(obj));
    }
    return {{"metrics", std::move(arr)}};
}

struct TargetConfig {
    std::string name;
    std::optional<std::string> provider;
    std::string label;
    bool rendered_text = false;
};

struct ModuleConfig {
    std::string listen_host = kDefaultListenHost;
    std::uint16_t configured_port = 0;
    bool auto_start = true;
    std::uint32_t scrape_timeout_ms = kDefaultScrapeTimeoutMs;
    std::vector<TargetConfig> targets;
};

struct CachedRoute {
    Route route;
    std::shared_ptr<std::atomic<bool>> alive;
};

class OpenmetricsModule final : public OpenmetricsModuleBase {
public:
    OpenmetricsModule(ModuleConfig cfg, RouteSet route_set)
        : cfg_(std::move(cfg)),
          route_set_(std::move(route_set)),
          metrics_schema_cbor_(openmetrics_logos::kLcnMetricsSourceSchemaCbor.begin(),
                               openmetrics_logos::kLcnMetricsSourceSchemaCbor.end()) {}

    Result<void> auto_start_if_configured() {
        if (!cfg_.auto_start) return {};
        auto r = start_http_server();
        if (!r) return unexpected(std::move(r).error());
        return {};
    }

    void destroy() noexcept override {
        stopping_.store(true, std::memory_order_release);
        stop_http_server();
        clear_routes();
        route_set_.close();
    }

    Result<::openmetrics::Start_response> start(Invocation&, const ::openmetrics::Start_request&) override {
        auto r = start_http_server();
        ::openmetrics::Start_response resp;
        if (!r) {
            ::openmetrics::Start_response_AR_Failed failed;
            failed.reason = r.error().message.value_or("failed to start HTTP server");
            if (failed.reason.size() > 256u) failed.reason.resize(256u);
            resp.arm = std::move(failed);
            return resp;
        }
        ::openmetrics::Start_response_AR_Ok ok;
        ok.listen_host = cfg_.listen_host;
        ok.port = *r;
        resp.arm = std::move(ok);
        return resp;
    }

    Result<::openmetrics::Stop_response> stop(Invocation&, const ::openmetrics::Stop_request&) override {
        stop_http_server();
        ::openmetrics::Stop_response resp;
        resp.arm = ::openmetrics::Stop_response_AR_Ok{};
        return resp;
    }

    Result<::openmetrics::Get_info_response> get_info(Invocation&, const ::openmetrics::Get_info_request&) override {
        ::openmetrics::Get_info_response resp;
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            resp.running = (daemon_ != nullptr);
            resp.port = resp.running ? bound_port_ : cfg_.configured_port;
        }
        resp.listen_host = cfg_.listen_host;
        resp.targets.reserve(cfg_.targets.size());
        for (const auto& t : cfg_.targets) {
            ::openmetrics::Target_info ti;
            ti.name = t.name;
            ti.label = t.label;
            ti.format = t.rendered_text ? ::openmetrics::Target_format::Text : ::openmetrics::Target_format::Data;
            resp.targets.push_back(std::move(ti));
        }
        return resp;
    }

    Result<::openmetrics::Scrape_response> scrape(Invocation&, const ::openmetrics::Scrape_request&) override {
        std::string text = scrape_all([this] { return stopping_.load(std::memory_order_acquire); });
        if (text.size() > kMaxScrapeResponseBytes) {
            return unexpected(Failure(ErrorCode::Module, "scraped OpenMetrics document exceeds 2 MiB limit"));
        }
        ::openmetrics::Scrape_response resp;
        resp.text = std::move(text);
        return resp;
    }

private:
    Result<std::uint16_t> start_http_server() {
        std::lock_guard<std::mutex> life_lock(lifecycle_mu_);
        if (stopping_.load(std::memory_order_acquire)) {
            return unexpected(Failure(ErrorCode::NotReady, "module is shutting down"));
        }
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            if (daemon_ != nullptr) {
                return unexpected(Failure(ErrorCode::InvalidParams, "HTTP server is already running"));
            }
        }

        BindAddress bind_addr{};
        if (!parse_listen_host(cfg_.listen_host, cfg_.configured_port, bind_addr)) {
            return unexpected(Failure(ErrorCode::InvalidParams, "invalid listen_host IP literal"));
        }

        http_stopping_.store(false, std::memory_order_release);
        unsigned int flags = MHD_USE_INTERNAL_POLLING_THREAD;
        if (bind_addr.is_ipv6) flags |= MHD_USE_IPv6;

        MHD_Daemon* daemon = MHD_start_daemon(
            flags,
            cfg_.configured_port,
            /*apc=*/nullptr,
            /*apc_cls=*/nullptr,
            &OpenmetricsModule::on_http_request,
            this,
            MHD_OPTION_SOCK_ADDR,
            reinterpret_cast<const struct sockaddr*>(&bind_addr.storage),
            MHD_OPTION_END);
        if (daemon == nullptr) {
            return unexpected(Failure(ErrorCode::Module, "MHD_start_daemon failed to bind " + cfg_.listen_host));
        }

        const std::uint16_t actual_port = resolve_bound_port(daemon, cfg_.configured_port);
        if (actual_port == 0) {
            MHD_stop_daemon(daemon);
            return unexpected(Failure(ErrorCode::Module, "failed to determine bound HTTP port"));
        }

        {
            std::lock_guard<std::mutex> lock(state_mu_);
            daemon_ = daemon;
            bound_port_ = actual_port;
        }
        return actual_port;
    }

    void stop_http_server() noexcept {
        std::lock_guard<std::mutex> life_lock(lifecycle_mu_);
        MHD_Daemon* daemon = nullptr;
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            daemon = std::exchange(daemon_, nullptr);
            bound_port_ = 0;
        }
        // Release `state_mu_` BEFORE calling `MHD_stop_daemon`, which joins the MHD worker thread.
        // A scrape running there ends its wait, so the join does not wait for every target's timeout.
        if (daemon != nullptr) {
            http_stopping_.store(true, std::memory_order_release);
            MHD_stop_daemon(daemon);
        }
    }

    void clear_routes() noexcept {
        std::vector<Route> to_release;
        {
            std::lock_guard<std::mutex> lock(route_mu_);
            for (auto& kv : routes_by_provider_) {
                if (kv.second.route) to_release.push_back(std::move(kv.second.route));
            }
            for (auto& kv : routes_by_module_) {
                if (kv.second.route) to_release.push_back(std::move(kv.second.route));
            }
            routes_by_provider_.clear();
            routes_by_module_.clear();
        }
        for (const auto& r : to_release) r.release();
    }

    void invalidate_route(const TargetConfig& target, std::uint64_t failed_route_id) noexcept {
        std::optional<Route> to_release;
        {
            std::lock_guard<std::mutex> lock(route_mu_);
            if (target.provider.has_value()) {
                auto it = routes_by_provider_.find(*target.provider);
                if (it != routes_by_provider_.end() && it->second.route.route_id() == failed_route_id) {
                    to_release = std::move(it->second.route);
                    routes_by_provider_.erase(it);
                }
            } else {
                auto it = routes_by_module_.find(target.name);
                if (it != routes_by_module_.end() && it->second.route.route_id() == failed_route_id) {
                    to_release = std::move(it->second.route);
                    routes_by_module_.erase(it);
                }
            }
        }
        if (to_release) to_release->release();
    }

    void refresh_missing_routes() {
        if (!route_set_ || stopping_.load(std::memory_order_acquire)) return;

        std::vector<std::string> missing_providers;
        bool need_discover_all = false;
        {
            std::lock_guard<std::mutex> lock(route_mu_);
            for (const auto& t : cfg_.targets) {
                if (t.provider.has_value()) {
                    auto it = routes_by_provider_.find(*t.provider);
                    if (it == routes_by_provider_.end() || !it->second.route || !it->second.alive ||
                        !it->second.alive->load(std::memory_order_acquire)) {
                        missing_providers.push_back(*t.provider);
                    }
                } else {
                    auto it = routes_by_module_.find(t.name);
                    if (it == routes_by_module_.end() || !it->second.route || !it->second.alive ||
                        !it->second.alive->load(std::memory_order_acquire)) {
                        need_discover_all = true;
                    }
                }
            }
        }

        const auto& contract_root = ::logos::sdk::gen::doc_lcn_NS_metrics_source::document.root;

        // Open explicit provider-targeted routes.
        for (const std::string& prov : missing_providers) {
            if (stopping_.load(std::memory_order_acquire)) return;
            RouteRequest req;
            req.cardinality = RouteCardinality::Single;
            req.contract_root = contract_root;
            req.schema_cbor = metrics_schema_cbor_;
            req.provider = RouteProviderAddress{prov, std::nullopt};

            auto alive = std::make_shared<std::atomic<bool>>(true);
            auto opened = route_set_.open_route(req, [alive](ErrorCode) {
                alive->store(false, std::memory_order_release);
            });
            if (!opened) continue;

            std::vector<Route> extras;
            bool stored = false;
            for (auto& o : opened->routes) {
                if (!o.route) continue;
                if (!stored) {
                    std::optional<Route> replaced;
                    {
                        std::lock_guard<std::mutex> lock(route_mu_);
                        auto it = routes_by_provider_.find(prov);
                        if (it != routes_by_provider_.end() && it->second.route) {
                            replaced = std::move(it->second.route);
                        }
                        routes_by_provider_[prov] = CachedRoute{std::move(*o.route), alive};
                    }
                    if (replaced) replaced->release();
                    stored = true;
                } else {
                    extras.push_back(std::move(*o.route));
                }
            }
            for (const auto& r : extras) r.release();
        }

        // Open routes to all Runtime-visible providers implementing `lcn.metrics_source`.
        if (need_discover_all && !stopping_.load(std::memory_order_acquire)) {
            RouteRequest req;
            req.cardinality = RouteCardinality::AllRuntimeVisible;
            req.contract_root = contract_root;
            req.schema_cbor = metrics_schema_cbor_;

            auto opened = route_set_.open_route(req);
            if (!opened) {
                std::fprintf(stderr, "openmetrics_module: open_route(AllRuntimeVisible) failed: code=%d msg=%s\n",
                             static_cast<int>(opened.error().code),
                             opened.error().message.value_or("").c_str());
                return;
            }

            std::vector<Route> unused;
            for (auto& o : opened->routes) {
                if (!o.route) {
                    std::fprintf(stderr, "openmetrics_module: materialize(%s, module=%s) failed: code=%d msg=%s\n",
                                 o.record.route_id.c_str(), o.record.module.c_str(),
                                 static_cast<int>(o.route.error().code),
                                 o.route.error().message.value_or("").c_str());
                    continue;
                }
                const std::string& mod_name = o.record.module;

                bool wanted = false;
                for (const auto& t : cfg_.targets) {
                    if (!t.provider.has_value() && t.name == mod_name) {
                        wanted = true;
                        break;
                    }
                }
                if (!wanted) {
                    unused.push_back(std::move(*o.route));
                    continue;
                }

                auto alive = std::make_shared<std::atomic<bool>>(true);
                o.route->set_on_end([alive](ErrorCode) {
                    alive->store(false, std::memory_order_release);
                });

                std::optional<Route> replaced;
                {
                    std::lock_guard<std::mutex> lock(route_mu_);
                    auto it = routes_by_module_.find(mod_name);
                    if (it != routes_by_module_.end() && it->second.route && it->second.alive &&
                        it->second.alive->load(std::memory_order_acquire)) {
                        // Already have a live route for this module; drop the extra one.
                        unused.push_back(std::move(*o.route));
                    } else {
                        if (it != routes_by_module_.end() && it->second.route) {
                            replaced = std::move(it->second.route);
                        }
                        routes_by_module_[mod_name] = CachedRoute{std::move(*o.route), std::move(alive)};
                    }
                }
                if (replaced) replaced->release();
            }
            for (const auto& r : unused) r.release();
        }
    }

    std::optional<Route> lookup_route(const TargetConfig& target) const {
        std::lock_guard<std::mutex> lock(route_mu_);
        if (target.provider.has_value()) {
            auto it = routes_by_provider_.find(*target.provider);
            if (it != routes_by_provider_.end() && it->second.route && it->second.alive &&
                it->second.alive->load(std::memory_order_acquire)) {
                return it->second.route;
            }
            return std::nullopt;
        }
        auto it = routes_by_module_.find(target.name);
        if (it != routes_by_module_.end() && it->second.route && it->second.alive &&
            it->second.alive->load(std::memory_order_acquire)) {
            return it->second.route;
        }
        return std::nullopt;
    }

    // `stop` ends the wait early: the call is cancelled and released.
    template <class Resp, class PrepareFn, class StopFn>
    Result<Resp> call_with_timeout(PrepareFn&& prepare_fn, const StopFn& stop) const {
        struct WaitState {
            std::mutex mu;
            std::condition_variable cv;
            bool done = false;
            Result<Resp> result = unexpected(Failure(ErrorCode::Timeout, "scrape timed out"));
        };
        auto wait = std::make_shared<WaitState>();
        auto prepared = prepare_fn([wait](Result<Resp> r) {
            {
                std::lock_guard<std::mutex> lock(wait->mu);
                wait->result = std::move(r);
                wait->done = true;
            }
            wait->cv.notify_one();
        });
        if (!prepared) return unexpected(std::move(prepared).error());
        if (auto sub = prepared->submit(); !sub) {
            prepared->release();
            return unexpected(std::move(sub).error());
        }

        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(cfg_.scrape_timeout_ms + 1000u);
        std::unique_lock<std::mutex> lock(wait->mu);
        while (!wait->done) {
            const auto now = std::chrono::steady_clock::now();
            const bool stopped = stop();
            if (stopped || now >= deadline) {
                lock.unlock();
                prepared->cancel();
                prepared->release();
                return stopped ? unexpected(Failure(ErrorCode::Cancelled, "the scrape was stopped"))
                               : unexpected(Failure(ErrorCode::Timeout, "scrape wait timed out"));
            }
            wait->cv.wait_until(lock, std::min(deadline, now + kStopPoll));
        }
        Result<Resp> out = std::move(wait->result);
        lock.unlock();
        prepared->release();
        return out;
    }

    // A provider's metrics, without the malformed ones (`metrics_checks.h`).
    static openmetrics::ModuleMetrics checked(const TargetConfig& target, LogosMap payload) {
        std::size_t dropped = 0;
        openmetrics::ModuleMetrics out{target.label, openmetrics_logos::checked_payload(std::move(payload), dropped)};
        if (dropped > 0) {
            std::fprintf(stderr, "openmetrics_module: dropped %zu malformed metric(s) from %s\n", dropped,
                         target.name.c_str());
        }
        return out;
    }

    template <class StopFn>
    std::string scrape_all(const StopFn& stop) {
        if (stop()) {
            return "# EOF\n";
        }

        refresh_missing_routes();

        std::vector<openmetrics::ModuleMetrics> collected;
        collected.reserve(cfg_.targets.size());

        for (const auto& target : cfg_.targets) {
            if (stop()) break;

            auto route = lookup_route(target);
            if (!route) continue;

            const std::uint64_t rid = route->route_id();
            LcnNSMetricsSourceClient client(*route);
            const std::uint64_t timeout_ms = cfg_.scrape_timeout_ms;

            if (target.rendered_text) {
                ::lcn::metrics_source::Collect_open_metrics_text_request req;
                auto res = call_with_timeout<::lcn::metrics_source::Collect_open_metrics_text_response>(
                    [&](auto&& cb) {
                        return client.prepare_collect_open_metrics_text(req, timeout_ms, std::forward<decltype(cb)>(cb));
                    },
                    stop);
                if (!res) {
                    std::fprintf(stderr, "openmetrics_module: collect_open_metrics_text(%s) failed: code=%d msg=%s\n",
                                 target.name.c_str(), static_cast<int>(res.error().code),
                                 res.error().message.value_or("").c_str());
                    if (res.error().code == ErrorCode::NotReady || res.error().code == ErrorCode::Transport) {
                        invalidate_route(target, rid);
                    }
                    continue;
                }
                if (const auto* ok =
                        std::get_if<::lcn::metrics_source::Collect_open_metrics_text_response_AR_Map_text>(&res->arm)) {
                    collected.push_back(checked(target, openmetrics::parseOpenMetricsText(ok->text)));
                }
            } else {
                ::lcn::metrics_source::Collect_metrics_request req;
                auto res = call_with_timeout<::lcn::metrics_source::Collect_metrics_response>(
                    [&](auto&& cb) {
                        return client.prepare_collect_metrics(req, timeout_ms, std::forward<decltype(cb)>(cb));
                    },
                    stop);
                if (!res) {
                    std::fprintf(stderr, "openmetrics_module: collect_metrics(%s) failed: code=%d msg=%s\n",
                                 target.name.c_str(), static_cast<int>(res.error().code),
                                 res.error().message.value_or("").c_str());
                    if (res.error().code == ErrorCode::NotReady || res.error().code == ErrorCode::Transport) {
                        invalidate_route(target, rid);
                    }
                    continue;
                }
                if (const auto* ok =
                        std::get_if<::lcn::metrics_source::Collect_metrics_response_AR_Map_metrics>(&res->arm)) {
                    collected.push_back(checked(target, structured_metrics_to_payload(ok->metrics)));
                }
            }
        }

        return openmetrics::toOpenMetricsText(collected);
    }

    static MHD_Result on_http_request(void* cls, struct MHD_Connection* connection, const char* url,
                                      const char* method, const char* /*version*/,
                                      const char* /*upload_data*/, size_t* /*upload_data_size*/,
                                      void** /*req_cls*/) {
        auto* self = static_cast<OpenmetricsModule*>(cls);
        const std::string_view path = (url != nullptr) ? std::string_view(url) : std::string_view("/");
        const bool is_get = (method != nullptr && std::strcmp(method, "GET") == 0);

        std::string body;
        const char* content_type = kPlainTextContentType;
        unsigned int status = MHD_HTTP_OK;

        if (is_get && path == "/metrics") {
            body = self->scrape_all([self] {
                return self->stopping_.load(std::memory_order_acquire) ||
                       self->http_stopping_.load(std::memory_order_acquire);
            });
            if (body.size() > kMaxScrapeResponseBytes) {
                body = "the OpenMetrics document exceeds the 2 MiB limit\n";
                status = MHD_HTTP_INTERNAL_SERVER_ERROR;
            } else {
                content_type = kOpenMetricsContentType;
            }
        } else if (is_get && path == "/health") {
            body = "ok\n";
        } else {
            body = "not found\n";
            status = MHD_HTTP_NOT_FOUND;
        }

        MHD_Response* response = MHD_create_response_from_buffer(
            body.size(), const_cast<char*>(body.data()), MHD_RESPMEM_MUST_COPY);
        if (response == nullptr) return MHD_NO;
        MHD_add_response_header(response, "Content-Type", content_type);
        const MHD_Result ret = MHD_queue_response(connection, status, response);
        MHD_destroy_response(response);
        return ret;
    }

    const ModuleConfig cfg_;
    RouteSet route_set_;
    const std::vector<std::uint8_t> metrics_schema_cbor_;

    std::atomic<bool> stopping_{false};       // the module is being destroyed
    std::atomic<bool> http_stopping_{false};  // the HTTP server is being stopped
    std::mutex lifecycle_mu_;
    mutable std::mutex state_mu_;
    MHD_Daemon* daemon_ = nullptr;
    std::uint16_t bound_port_ = 0;

    mutable std::mutex route_mu_;
    std::unordered_map<std::string, CachedRoute> routes_by_provider_;
    std::unordered_map<std::string, CachedRoute> routes_by_module_;
};

}  // namespace

namespace logos {
namespace module LOGOS_SDK_HIDDEN {

::logos::sdk::Result<std::unique_ptr<OpenmetricsModuleBase>> create_openmetrics_module(
    const ::logos::sdk::ModuleInit& init, const ::openmetrics::config::Configuration& config) {
    ModuleConfig cfg;
    cfg.listen_host = config.listen_host.value_or(kDefaultListenHost);
    cfg.configured_port = config.port;
    cfg.auto_start = config.auto_start.value_or(true);
    cfg.scrape_timeout_ms = config.scrape_timeout_ms.value_or(kDefaultScrapeTimeoutMs);
    if (cfg.scrape_timeout_ms == 0u) cfg.scrape_timeout_ms = kDefaultScrapeTimeoutMs;

    BindAddress check_addr{};
    if (!parse_listen_host(cfg.listen_host, cfg.configured_port, check_addr)) {
        return ::logos::sdk::unexpected(::logos::sdk::Failure(
            ::logos::sdk::ErrorCode::InvalidParams, "listen_host must be a valid IPv4 or IPv6 address literal"));
    }

    cfg.targets.reserve(config.targets.size());
    for (const auto& t : config.targets) {
        TargetConfig tc;
        tc.name = t.name;
        tc.provider = t.provider;
        tc.label = t.label.value_or(t.name);
        // Generated config enum order follows CDDL choice arms: Arm_0 = "data", Arm_1 = "text".
        tc.rendered_text =
            (t.format.has_value() && *t.format == ::openmetrics::config::Scrape_format::Arm_1);
        cfg.targets.push_back(std::move(tc));
    }

    auto route_set = ::logos::sdk::RouteSet::create(init.services);
    auto mod = std::make_unique<OpenmetricsModule>(std::move(cfg), std::move(route_set));
    if (auto started = mod->auto_start_if_configured(); !started) {
        mod->destroy();
        return ::logos::sdk::unexpected(std::move(started).error());
    }
    return std::unique_ptr<OpenmetricsModuleBase>(std::move(mod));
}

}  // namespace module
}  // namespace logos
